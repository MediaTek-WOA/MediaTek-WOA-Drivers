#include "compiler/nir/nir_builder.h"
#include "nir/tgsi_to_nir.h"
#include "tgsi/tgsi_scan.h"
#include "tgsi/tgsi_parse.h"
#include "compiler/glsl_types.h"
#include "ShaderNir.h"

extern void __cdecl yunluo_umd_trace(const char *fmt, ...);

static bool
lower_dual_src_blend_output(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)b;
   (void)data;
   if (intr->intrinsic != nir_intrinsic_store_output)
      return false;

   nir_io_semantics io = nir_intrinsic_io_semantics(intr);
   if (io.location == FRAG_RESULT_DATA1 && io.dual_source_blend_index == 0) {
      io.location = FRAG_RESULT_DATA0;
      io.dual_source_blend_index = 1;
      nir_intrinsic_set_io_semantics(intr, io);
      return true;
   }
   return false;
}

bool
yunluo_tgsi_has_color1_output(const struct tgsi_token *tokens)
{
   if (!tokens)
      return false;

   struct tgsi_shader_info info;
   tgsi_scan_shader(tokens, &info);
   for (unsigned i = 0; i < info.num_outputs; ++i) {
      if (info.output_semantic_name[i] == TGSI_SEMANTIC_COLOR &&
          info.output_semantic_index[i] == 1)
         return true;
   }
   return false;
}

static bool
lower_sv_vertex_id(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_vertex_id_zero_base)
      return false;

   b->cursor = nir_before_instr(&intr->instr);
   nir_def *vertex = nir_load_vertex_id(b);
   nir_def *first_vertex = nir_load_draw_id(b);
   nir_def_replace(&intr->def, nir_isub(b, vertex, first_vertex));
   return true;
}

/* D3D10 vertex input registers are untyped 32-bit values whose interpretation
 * comes from the DXGI format of the bound input layout. tgsi_to_nir declares
 * every VS input as vec4 float and captures that type in each input deref;
 * nir_lower_io then derives load_input's dest_type from deref->type. For
 * SINT/UINT elements, retype the variable, its derefs, and any already lowered
 * load_input so Panfrost emits an integer LD_ATTR fetch instead of converting
 * the attribute to float (which breaks shaders that use ITOF or keep raw
 * integer bits, e.g. DirectWrite/D2D glyph vertex data). */
static void
yunluo_apply_vs_input_types(nir_shader *nir, const unsigned char *classes,
                            unsigned num_classes)
{
   if (!classes || !num_classes)
      return;

   nir_foreach_shader_in_variable(var, nir) {
      unsigned loc = var->data.location;
      if (loc < VERT_ATTRIB_GENERIC0)
         continue;
      unsigned idx = loc - VERT_ATTRIB_GENERIC0;
      if (idx >= num_classes || idx >= 32)
         continue;
      if (classes[idx] == 1)
         var->type = glsl_ivec4_type();
      else if (classes[idx] == 2)
         var->type = glsl_uvec4_type();
   }

   nir_foreach_block(block, nir_shader_get_entrypoint(nir)) {
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_deref) {
            nir_deref_instr *deref = nir_instr_as_deref(instr);
            if (deref->deref_type != nir_deref_type_var || !deref->var ||
                deref->var->data.mode != nir_var_shader_in)
               continue;
            unsigned loc = deref->var->data.location;
            if (loc < VERT_ATTRIB_GENERIC0)
               continue;
            unsigned idx = loc - VERT_ATTRIB_GENERIC0;
            if (idx >= num_classes || idx >= 32)
               continue;
            if (classes[idx] == 1)
               deref->type = glsl_ivec4_type();
            else if (classes[idx] == 2)
               deref->type = glsl_uvec4_type();
         } else if (instr->type == nir_instr_type_intrinsic) {
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_load_input)
               continue;
            unsigned loc = nir_intrinsic_io_semantics(intr).location;
            if (loc < VERT_ATTRIB_GENERIC0)
               continue;
            unsigned idx = loc - VERT_ATTRIB_GENERIC0;
            if (idx >= num_classes || idx >= 32)
               continue;
            if (classes[idx] == 1)
               nir_intrinsic_set_dest_type(intr, nir_type_int32);
            else if (classes[idx] == 2)
               nir_intrinsic_set_dest_type(intr, nir_type_uint32);
         }
      }
   }
}

static void *
yunluo_make_vs_state(struct pipe_context *pipe, const struct pipe_shader_state *state,
                     const unsigned char *classes, unsigned num_classes)
{
   if (state->type != PIPE_SHADER_IR_TGSI)
      return pipe->create_vs_state(pipe, state);
   if (!state->tokens)
      return NULL;

   nir_shader *nir = tgsi_to_nir(state->tokens, pipe->screen, false);
   if (!nir)
      return NULL;

   yunluo_apply_vs_input_types(nir, classes, num_classes);

   bool lowered = nir_shader_intrinsics_pass(nir, lower_sv_vertex_id,
                                              nir_metadata_control_flow, NULL);
   if (lowered) {
      nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
      yunluo_umd_trace("D3D VS: SV_VertexID = vertex_id - first_vertex (draw_id)");
   }

   struct pipe_shader_state vs = *state;
   vs.type = PIPE_SHADER_IR_NIR;
   vs.tokens = NULL;
   vs.ir.nir = nir;
   void *handle = pipe->create_vs_state(pipe, &vs);
   if (lowered)
      yunluo_umd_trace("D3D VS: SV_VertexID create_vs_state %s", handle ? "OK" : "FAILED");
   return handle;
}

void *
yunluo_create_vs_state(struct pipe_context *pipe, const struct pipe_shader_state *state)
{
   return yunluo_make_vs_state(pipe, state, NULL, 0);
}

/* Cached VS variants keyed by (TGSI token stream hash, input class mask). */
#define YUNLUO_MAX_VS_VARIANTS 64
struct yunluo_vs_variant {
   uint64_t key;
   uint64_t mask;
   void *handle;
};
static struct yunluo_vs_variant g_vs_variants[YUNLUO_MAX_VS_VARIANTS];
static unsigned g_vs_variant_count;
static unsigned g_vs_variant_next;

static uint64_t
yunluo_tgsi_hash(const struct tgsi_token *tokens)
{
   const uint32_t *t = (const uint32_t *)tokens;
   unsigned n = tgsi_num_tokens(tokens);
   if (n > 2048)
      n = 2048;
   uint64_t h = 1469598103934665603ull;
   for (unsigned i = 0; i < n; i++) {
      h ^= t[i];
      h *= 1099511628211ull;
   }
   return h;
}

void *
yunluo_vs_get_variant(struct pipe_context *pipe, const struct pipe_shader_state *state,
                      const unsigned char *classes, unsigned num_classes,
                      void *base_handle)
{
   if (!state || state->type != PIPE_SHADER_IR_TGSI || !state->tokens)
      return base_handle;

   unsigned n = num_classes < 32 ? num_classes : 32;
   uint64_t mask = 0;
   for (unsigned i = 0; i < n; i++)
      mask |= (uint64_t)(classes[i] & 3u) << (2u * i);
   if (mask == 0)
      return base_handle;

   static const struct tgsi_token *last_tokens;
   static uint64_t last_key;
   uint64_t key = (state->tokens == last_tokens) ? last_key : yunluo_tgsi_hash(state->tokens);
   last_tokens = state->tokens;
   last_key = key;

   for (unsigned i = 0; i < g_vs_variant_count; i++) {
      if (g_vs_variants[i].key == key && g_vs_variants[i].mask == mask)
         return g_vs_variants[i].handle;
   }

   void *handle = yunluo_make_vs_state(pipe, state, classes, num_classes);
   if (!handle)
      return base_handle;

   unsigned slot;
   if (g_vs_variant_count < YUNLUO_MAX_VS_VARIANTS) {
      slot = g_vs_variant_count++;
   } else {
      slot = g_vs_variant_next % YUNLUO_MAX_VS_VARIANTS;
      g_vs_variant_next++;
      if (g_vs_variants[slot].handle)
         pipe->delete_vs_state(pipe, g_vs_variants[slot].handle);
   }
   g_vs_variants[slot].key = key;
   g_vs_variants[slot].mask = mask;
   g_vs_variants[slot].handle = handle;
   yunluo_umd_trace("D3D VS: typed input variant mask=0x%llx handle=%p",
                    (unsigned long long)mask, handle);
   return handle;
}

void *
yunluo_create_fs_state(struct pipe_context *pipe, const struct pipe_shader_state *state,
                       bool dual_src)
{
   if (state->type != PIPE_SHADER_IR_TGSI)
      return pipe->create_fs_state(pipe, state);
   if (!state->tokens)
      return NULL;

   nir_shader *nir = tgsi_to_nir(state->tokens, pipe->screen, false);
   if (!nir)
      return NULL;

   /* D3D10 TGSI expects upper-left, half-integer SV_Position. Valhall
    * provides integer pixel coordinates. */
   if (nir->info.stage == MESA_SHADER_FRAGMENT &&
       nir->info.fs.origin_upper_left && !nir->info.fs.pixel_center_integer &&
       pipe->screen->caps.fs_coord_pixel_center_integer &&
       !pipe->screen->caps.fs_coord_pixel_center_half_integer) {
      if (nir_lower_wpos_center(nir)) {
         nir->info.fs.pixel_center_integer = true;
         static int wpos_logs;
         if (__atomic_add_fetch(&wpos_logs, 1, __ATOMIC_RELAXED) <= 12)
            yunluo_umd_trace("D3D PS: wpos_center lowered dual_src=%d", (int)dual_src);
      }
   }

   bool has_data1 = (nir->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_DATA1)) != 0;
   bool lowered_dual = false;
   if (dual_src && has_data1) {
      nir_foreach_shader_out_variable(var, nir) {
         if (var->data.location == FRAG_RESULT_DATA1 && var->data.index == 0) {
            var->data.location = FRAG_RESULT_DATA0;
            var->data.index = 1;
            lowered_dual = true;
         }
      }
      if (nir->info.io_lowered) {
         lowered_dual |= nir_shader_intrinsics_pass(nir, lower_dual_src_blend_output,
                                                    nir_metadata_control_flow, NULL);
      }
      if (lowered_dual) {
         nir->info.outputs_written &= ~BITFIELD64_BIT(FRAG_RESULT_DATA1);
         nir->info.outputs_written |= BITFIELD64_BIT(FRAG_RESULT_DATA0);
         nir->info.fs.color_is_dual_source = true;
      }
   }

   struct pipe_shader_state fs = *state;
   fs.type = PIPE_SHADER_IR_NIR;
   fs.tokens = NULL;
   fs.ir.nir = nir;
   void *handle = pipe->create_fs_state(pipe, &fs);
   if (lowered_dual)
      yunluo_umd_trace("D3D PS: dual-source blend create_fs_state %s", handle ? "OK" : "FAILED");
   return handle;
}
