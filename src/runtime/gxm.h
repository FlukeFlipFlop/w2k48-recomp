// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* GXM: the console's graphics API, answered by the runtime.
 *
 * This file is the *bookkeeping* half of the renderer, and it is deliberately separate from
 * whatever eventually draws the picture. The reason is that the two halves have completely
 * different lifetimes: the game's use of the API - create a context, register a shader
 * program, set state, submit draws, present a buffer - is fixed and has to be answered
 * exactly once, whether the pixels come from a port of an existing renderer or from one
 * written here. Starting with the bookkeeping means the game's own logic runs end to end and
 * the run itself says what a backend has to produce.
 *
 * Three things are worth knowing before reading gxm.c:
 *
 *   - the API is *pointer* shaped. The guest allocates surfaces, textures and precomputed
 *     state in its own memory and hands us the address; contexts, render targets, patchers,
 *     programs and sync objects are opaque and we allocate them (in guest memory, so the
 *     guest can hold them). Everything is looked up by the address the guest passed, in
 *     small per-kind tables - no handle translation, and a lookup that fails is reported
 *     rather than guessed at;
 *   - the structs the guest *reads back* (a colour surface's format, a texture's width) are
 *     decoded into those tables at the point they are set, so the `Get*` accessors answer
 *     from state rather than from a bit-packed struct whose encoding is not in the public
 *     headers;
 *   - the draw path records what it was asked to draw, and the display queue runs its
 *     callback as a *guest thread*, because that callback blocks on the display services
 *     the runtime already implements - that is what makes the engine's frame pacing work
 *     with no GPU at all.
 */
#ifndef GXM_H
#define GXM_H

#include <stdio.h>

#include "guest.h"
#include "gxm_capture.h"

/* SceGxmErrorCode (vita-headers psp2/gxm.h, Vita3K gxm/types.h): the 0x805B.... range. The game
 * compares sceGxmDrawPrecomputed's result with SCE_GXM_ERROR_UNIFORM_BUFFER_NOT_RESERVED (0x805B0011)
 * and retries (FUN_812f30ba), so the values are an ABI. ANOM-048: these were 0x805F.... until
 * 2026-11-09; tests/test_gxm_error_codes.c pins every value to the header. */
#define GXM_ERROR_UNINITIALIZED 0x805B0000u
#define GXM_ERROR_ALREADY_INITIALIZED 0x805B0001u
#define GXM_ERROR_OUT_OF_MEMORY 0x805B0002u
#define GXM_ERROR_INVALID_VALUE 0x805B0003u
#define GXM_ERROR_INVALID_POINTER 0x805B0004u
#define GXM_ERROR_INVALID_ALIGNMENT 0x805B0005u
#define GXM_ERROR_NULL_PROGRAM 0x805B0008u
#define GXM_ERROR_UNSUPPORTED 0x805B0009u
#define GXM_ERROR_UNIFORM_BUFFER_NOT_RESERVED 0x805B0011u

void gxm_init(u8* memory);
void gxm_report(FILE* out);

/* Every entry point the game imports, in the order they appear in the SDK's headers
 * (gxm/init.h, context.h, surface.h, render_target.h, shader_patcher.h, texture.h,
 * display_queue.h, sync_object.h, uniforms.h, memory.h, precomputation.h). Each takes the
 * guest's raw argument values, because reading them is the HLE layer's job, not this one's;
 * the return value is what goes back in r0. */
u32 gxm_initialize(u32 params);
u32 gxm_terminate(void);
u32 gxm_get_parameter_buffer_threshold(u32 out);
u32 gxm_is_debug_version(void);
u32 gxm_set_warning_enabled(u32 warning, u32 enable);
u32 gxm_wait_event(void);
u32 gxm_notification_wait(u32 notification);
u32 gxm_get_notification_region(void);

u32 gxm_create_context(u32 params, u32 context_out);
u32 gxm_destroy_context(u32 context);
u32 gxm_map_memory(u32 base, u32 size, u32 attributes);
/* Declares this runtime's own guest zones (heap, scratch, TLS, GXM objects) as GPU-visible to the
 * renderer. Idempotent; called from the first `sceGxmBeginScene`, and by the tests. */
void gxm_declare_runtime_zones(void);
/* Is [base, base+size) inside a range the guest (or this runtime) declared GPU-visible? */
int gxm_gpu_region_covers(u32 base, u32 size);
u32 gxm_unmap_memory(u32 base);
u32 gxm_map_vertex_usse_memory(u32 base, u32 size, u32 offset_out);
u32 gxm_unmap_vertex_usse_memory(u32 base);
u32 gxm_map_fragment_usse_memory(u32 base, u32 size, u32 offset_out);
u32 gxm_unmap_fragment_usse_memory(u32 base);
u32 gxm_set_vertex_program(u32 context, u32 vertex_program);
u32 gxm_set_fragment_program(u32 context, u32 fragment_program);
u32 gxm_reserve_vertex_default_uniform_buffer(u32 context, u32 out);
u32 gxm_reserve_fragment_default_uniform_buffer(u32 context, u32 out);
u32 gxm_set_vertex_default_uniform_buffer(u32 context, u32 buffer);
u32 gxm_set_fragment_default_uniform_buffer(u32 context, u32 buffer);
u32 gxm_set_vertex_stream(u32 context, u32 index, u32 data);
u32 gxm_set_vertex_texture(u32 context, u32 index, u32 texture);
u32 gxm_set_fragment_texture(u32 context, u32 index, u32 texture);
u32 gxm_set_vertex_uniform_buffer(u32 context, u32 index, u32 data);
u32 gxm_set_fragment_uniform_buffer(u32 context, u32 index, u32 data);
u32 gxm_begin_scene(u32 context, u32 flags, u32 render_target, u32 valid_region, u32 vertex_sync,
                   u32 fragment_sync, u32 color_surface, u32 depth_surface);
u32 gxm_end_scene(u32 context, u32 vertex_sync, u32 fragment_sync);
u32 gxm_draw(u32 context, u32 primitive_type, u32 index_type, u32 index_data, u32 index_count);
u32 gxm_draw_instanced(u32 context, u32 primitive_type, u32 index_type, u32 index_data,
                       u32 index_count, u32 index_wrap);
u32 gxm_draw_precomputed(u32 context, u32 precomputed_draw);
/* Draws recorded so far. Only the tests use it: it is how a "this call records the geometry its
 * handle describes" claim is checked rather than assumed (see tests/test_gxm_draw_program.c). */
u32 gxm_draw_recorded_count(void);
u32 gxm_get_display_callbacks(void);
u32 gxm_finish(u32 context);
void gxm_census_frame(unsigned frame);   /* W2048_TRACE_GXM_CENSUS */
void gxm_census_report(void);
u32 gxm_set_viewport(u32 context, u32 x_fixed, u32 y_fixed, u32 w_fixed, u32 h_fixed,
                     u32 near_fixed, u32 far_fixed);
u32 gxm_set_region_clip(u32 context, u32 mode, u32 x_min, u32 y_min, u32 x_max, u32 y_max);
u32 gxm_set_visibility_buffer(u32 context, u32 buffer, u32 stride);
u32 gxm_set_yuv_profile(u32 context, u32 profile);

u32 gxm_color_surface_init(u32 surface, u32 format, u32 type, u32 scale_mode,
                           u32 output_register_size, u32 width, u32 height, u32 stride,
                           u32 data);
u32 gxm_color_surface_init_disabled(u32 surface);
u32 gxm_color_surface_get_data(u32 surface);
u32 gxm_color_surface_get_format(u32 surface);
u32 gxm_color_surface_get_type(u32 surface);
u32 gxm_color_surface_get_scale_mode(u32 surface);
u32 gxm_color_surface_get_stride_in_pixels(u32 surface);
u32 gxm_color_surface_set_data(u32 surface, u32 data);
u32 gxm_color_surface_set_scale_mode(u32 surface, u32 scale_mode);
u32 gxm_color_surface_set_gamma_mode(u32 surface, u32 gamma_mode);
u32 gxm_depth_stencil_surface_init(u32 surface, u32 format, u32 type, u32 stride,
                                   u32 depth_data, u32 stencil_data);
u32 gxm_depth_stencil_surface_init_disabled(u32 surface);
u32 gxm_depth_stencil_surface_set_background_depth(u32 surface, u32 depth_bits);
u32 gxm_depth_stencil_surface_set_background_stencil(u32 surface, u32 stencil);
u32 gxm_depth_stencil_surface_set_force_load_mode(u32 surface, u32 mode);
u32 gxm_depth_stencil_surface_set_force_store_mode(u32 surface, u32 mode);
u32 gxm_depth_stencil_surface_get_background_depth(u32 surface);
u32 gxm_depth_stencil_surface_get_background_stencil(u32 surface);

u32 gxm_get_render_target_mem_size(u32 params, u32 out);
u32 gxm_create_render_target(u32 params, u32 render_target_out);
u32 gxm_destroy_render_target(u32 render_target);
u32 gxm_render_target_get_driver_mem_block(u32 render_target, u32 out);

u32 gxm_shader_patcher_create(u32 params, u32 patcher_out);
u32 gxm_shader_patcher_destroy(u32 patcher);
int gxp_program_check(u32 program, char* why, size_t why_size);
u32 gxm_shader_patcher_register_program(u32 patcher, u32 program, u32 id_out);
u32 gxm_shader_patcher_unregister_program(u32 patcher, u32 id);
u32 gxm_shader_patcher_create_vertex_program(u32 patcher, u32 id, u32 attributes,
                                             u32 attribute_count, u32 streams, u32 stream_count,
                                             u32 program_out);
u32 gxm_shader_patcher_create_fragment_program(u32 patcher, u32 id, u32 output_format,
                                               u32 multisample_mode, u32 blend_info,
                                               u32 vertex_program, u32 program_out);
u32 gxm_shader_patcher_get_vertex_program_outputs(u32 vertex_program, u32 out);
u32 gxm_shader_patcher_set_vertex_program_outputs(u32 vertex_program, u32 outputs);
u32 gxm_shader_patcher_get_uniform_buffer_base(u32 program, u32 out);
u32 gxm_shader_patcher_get_texture_unit(u32 program, u32 resource_index, u32 out);
u32 gxm_shader_patcher_release_vertex_program(u32 patcher, u32 vertex_program);
u32 gxm_shader_patcher_release_fragment_program(u32 patcher, u32 fragment_program);

/* GXM object zone (ANOM-067): occupancy, for the census and the tests. */
u32 gxm_object_zone_used(void);
u32 gxm_object_zone_free_blocks(void);
void gxm_object_set_quarantine(u32 frames);
void gxm_object_zone_reset(void);

/* sceGxmSetUniformDataF is the one setter that *writes* guest data: a parameter, a component
 * offset and a count, into the buffer the game reserved. */
u32 gxm_set_uniform_data_f(u32 buffer, u32 parameter, u32 component_offset, u32 component_count,
                           u32 source);

/* Render state that this layer records by doing nothing at all: the calls return nothing to
 * the guest, and what they configure only matters to a backend that draws. They are listed
 * here rather than dropped so that the run reports them as answered. */
u32 gxm_set_cull_mode(u32 context, u32 mode);
u32 gxm_set_front_depth_func(u32 context, u32 func);
u32 gxm_set_back_depth_func(u32 context, u32 func);
u32 gxm_set_front_depth_write_enable(u32 context, u32 mode);
u32 gxm_set_back_depth_write_enable(u32 context, u32 mode);
u32 gxm_set_front_fragment_program_enable(u32 context, u32 mode);
u32 gxm_set_front_polygon_mode(u32 context, u32 mode);
u32 gxm_set_back_polygon_mode(u32 context, u32 mode);
u32 gxm_set_front_visibility_test_enable(u32 context, u32 mode);
u32 gxm_set_front_visibility_test_index(u32 context, u32 index);
u32 gxm_set_front_visibility_test_op(u32 context, u32 op);

u32 gxm_program_find_parameter_by_name(u32 program, u32 name);
u32 gxm_program_find_parameter_by_semantic(u32 program, u32 semantic, u32 index);
u32 gxm_program_get_type(u32 program);
u32 gxm_program_get_default_uniform_buffer_size(u32 program);
u32 gxm_program_parameter_get_resource_index(u32 parameter);

u32 gxm_texture_init_linear(u32 texture, u32 data, u32 format, u32 width, u32 height, u32 mip_count);
u32 gxm_texture_init_linear_strided(u32 texture, u32 data, u32 format, u32 width, u32 height,
                                    u32 stride_in_bytes);
u32 gxm_texture_init_swizzled(u32 texture, u32 data, u32 format, u32 width, u32 height,
                              u32 mip_count);
u32 gxm_texture_init_swizzled_arbitrary(u32 texture, u32 data, u32 format, u32 width,
                                        u32 height, u32 mip_count, u32 swizzle);
u32 gxm_texture_init_cube(u32 texture, u32 data, u32 format, u32 width, u32 mip_count);
u32 gxm_texture_init_cube_arbitrary(u32 texture, u32 data, u32 format, u32 width, u32 mip_count,
                                    u32 swizzle);
u32 gxm_texture_init_tiled(u32 texture, u32 data, u32 format, u32 width, u32 height,
                           u32 mip_count);
u32 gxm_texture_get_data(u32 texture);
/* Number of host texture-table entries in use (ANOM-069; entries die with the heap block holding the descriptor). */
u32 gxm_texture_entry_count(void);
u32 gxm_texture_get_format(u32 texture);
u32 gxm_texture_get_width(u32 texture);
u32 gxm_texture_get_height(u32 texture);
u32 gxm_texture_get_mip_count(u32 texture);
u32 gxm_texture_set_data(u32 texture, u32 data);
u32 gxm_texture_set_format(u32 texture, u32 format);
u32 gxm_texture_set_width(u32 texture, u32 width);
u32 gxm_texture_set_height(u32 texture, u32 height);
u32 gxm_texture_set_mip_count(u32 texture, u32 mip_count);
u32 gxm_texture_set_min_filter(u32 texture, u32 filter);
u32 gxm_texture_set_mag_filter(u32 texture, u32 filter);
u32 gxm_texture_set_mip_filter(u32 texture, u32 filter);
u32 gxm_texture_set_u_address_mode(u32 texture, u32 mode);
u32 gxm_texture_set_v_address_mode(u32 texture, u32 mode);
u32 gxm_texture_set_u_wrap(u32 texture, u32 wrap);
u32 gxm_texture_set_v_wrap(u32 texture, u32 wrap);
u32 gxm_texture_set_aniso_filter(u32 texture, u32 filter);
u32 gxm_texture_set_lod_bias(u32 texture, u32 bias_bits);
u32 gxm_texture_set_unnormalized_coords(u32 texture, u32 enable);
u32 gxm_texture_get_type(u32 texture);
void gxm_texture_trace_get_type(u32 texture, u32 lr, u32 answer); /* W2048_TRACE_TEXTYPE */
u32 gxm_texture_set_u_addr_mode_safe(u32 texture, u32 mode);
u32 gxm_texture_set_v_addr_mode_safe(u32 texture, u32 mode);
u32 gxm_texture_set_palette(u32 texture, u32 palette);
u32 gxm_texture_set_gamma_mode(u32 texture, u32 mode);
u32 gxm_texture_get_gamma_mode(u32 texture);
/* `sceGxmTextureSetNormalizeMode`/`GetNormalizeMode`: bit 31 of the mode word (0 = the texture takes
 * texel coordinates). The flag lives in the guest's own descriptor, which is what the ported renderer
 * reads when it builds the sampler. */
u32 gxm_texture_set_normalize_mode(u32 texture, u32 mode);
u32 gxm_texture_get_normalize_mode(u32 texture);
/* The same two calls the SDK exports under a private name. */
u32 gxm_set_vertex_texture(u32 context, u32 index, u32 texture);

u32 gxm_display_queue_add_entry(u32 old_buffer, u32 new_buffer, u32 callback_data);
u32 gxm_display_queue_finish(void);
/* The driver reports every non-main guest-thread exit here; the display queue uses it to
 * start the entry waiting behind a callback that has just returned. */
void gxm_display_thread_exited(u32 thread_id);
u32 gxm_sync_object_create(u32 out);
u32 gxm_sync_object_destroy(u32 sync);
u32 gxm_pad_heartbeat(u32 display_surface, u32 display_sync);

u32 gxm_get_precomputed_vertex_state_size(u32 vertex_program);
u32 gxm_get_precomputed_fragment_state_size(u32 fragment_program);
u32 gxm_get_precomputed_draw_size(u32 vertex_program);
u32 gxm_precomputed_vertex_state_init(u32 state, u32 vertex_program, u32 mem);
u32 gxm_precomputed_fragment_state_init(u32 state, u32 fragment_program, u32 mem);
u32 gxm_precomputed_draw_init(u32 draw, u32 vertex_program, u32 mem);
u32 gxm_precomputed_draw_set_all_vertex_streams(u32 draw, u32 streams);
u32 gxm_precomputed_draw_set_params(u32 draw, u32 primitive_type, u32 index_type, u32 index_data,
                                    u32 index_count);
u32 gxm_precomputed_vertex_state_set_all_uniform_buffers(u32 state, u32 buffers);
u32 gxm_precomputed_fragment_state_set_all_uniform_buffers(u32 state, u32 buffers);
u32 gxm_precomputed_vertex_state_set_default_uniform_buffer(u32 state, u32 buffer);
u32 gxm_precomputed_fragment_state_set_default_uniform_buffer(u32 state, u32 buffer);
u32 gxm_precomputed_vertex_state_get_default_uniform_buffer(u32 state);
u32 gxm_precomputed_fragment_state_get_default_uniform_buffer(u32 state);
u32 gxm_precomputed_vertex_state_set_uniform_buffer(u32 state, u32 index, u32 buffer);
u32 gxm_precomputed_fragment_state_set_uniform_buffer(u32 state, u32 index, u32 buffer);
u32 gxm_precomputed_fragment_state_set_all_textures(u32 state, u32 textures);
u32 gxm_set_precomputed_vertex_state(u32 context, u32 state);
u32 gxm_set_precomputed_fragment_state(u32 context, u32 state);
u32 gxm_context_get_vertex_uniform(u32 context, u32 index);
u32 gxm_context_get_fragment_uniform(u32 context, u32 index);
/* Tests only. One 32-bit word of the `SceGxmTexture` snapshot a binding holds (`fragment` 0 = the
 * context's vertex units, 1 = its fragment units), or 0 when the unit is unbound. A draw hands the
 * renderer these bytes rather than re-reading guest memory, so this is what a "the binding is not
 * re-read from the caller's frame" check has to look at. */
u32 gxm_test_texture_snapshot_word(u32 context, u32 fragment, u32 unit, u32 word);
u32 gxm_test_precomputed_texture_word(u32 state, u32 unit, u32 word);

int gxm_frame_has_scene_3d(void);
void gxm_frame_reset_scene_3d(void);

#endif
