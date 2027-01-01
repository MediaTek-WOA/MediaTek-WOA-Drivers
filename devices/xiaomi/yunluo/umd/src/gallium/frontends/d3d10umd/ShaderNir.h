#pragma once

#include "pipe/p_context.h"
#include "pipe/p_state.h"
#include "util/u_draw.h"

#ifdef __cplusplus
extern "C" {
#endif
void *yunluo_create_vs_state(struct pipe_context *pipe,
                             const struct pipe_shader_state *state);
void *yunluo_vs_get_variant(struct pipe_context *pipe,
                            const struct pipe_shader_state *state,
                            const unsigned char *classes, unsigned num_classes,
                            void *base_handle);
bool yunluo_tgsi_has_color1_output(const struct tgsi_token *tokens);
void *yunluo_create_fs_state(struct pipe_context *pipe,
                             const struct pipe_shader_state *state,
                             bool dual_src);
#ifdef __cplusplus
}
#endif

static inline void
yunluo_draw_direct(struct pipe_context *pipe, const struct pipe_draw_info *info,
                   const struct pipe_draw_start_count_bias *draw)
{
   unsigned first_vertex = info->index_size ? (unsigned)draw->index_bias : draw->start;
   pipe->draw_vbo(pipe, info, first_vertex, NULL, draw, 1);
}

static inline void
yunluo_draw_arrays(struct pipe_context *pipe, enum mesa_prim mode,
                   unsigned start, unsigned count,
                   unsigned start_instance, unsigned instance_count)
{
   struct pipe_draw_info info;
   util_draw_init_info_with_mode(&info, mode);
   info.start_instance = start_instance;
   info.instance_count = instance_count;
   info.index_bounds_valid = true;
   info.min_index = start;
   info.max_index = start + count - 1;

   struct pipe_draw_start_count_bias draw = {start, count, 0};
   yunluo_draw_direct(pipe, &info, &draw);
}
