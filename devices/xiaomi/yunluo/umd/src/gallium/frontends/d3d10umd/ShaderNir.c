#include "compiler/nir/nir_builder.h"
#include "nir/tgsi_to_nir.h"
#include "tgsi/tgsi_scan.h"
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

void *
yunluo_create_vs_state(struct pipe_context *pipe, const struct pipe_shader_state *state)
{
   if (state->type != PIPE_SHADER_IR_TGSI)
      return pipe->create_vs_state(pipe, state);
   if (!state->tokens)
      return NULL;

   nir_shader *nir = tgsi_to_nir(state->tokens, pipe->screen, false);
   if (!nir)
      return NULL;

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
