#pragma once
#include "xbox/native_services.h"

namespace xbox_services
{
// Shared D3D8 state-frame helper.
uint32_t finish_state_frame(Cpu& cpu, uint32_t locals, uint32_t arguments);

// D3D8 lighting, specular, texture-state & device-state flush services.
uint32_t write_light_colors(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t set_directional_light(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t specular_coefficients(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t write_specular_parameters(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t emit_material_colors(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t color_material_sources(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t write_dirty_light_banks(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t write_texture_states(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t flush_device_state(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);

// D3D8 device, transform, surface, viewport, stream & culling services.
uint32_t draw_indexed_vertices(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t set_vertex_streams(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t multiply_transform(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t write_transform_packet(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t inverse_transform(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t bind_texture(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t bind_surface_resources(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t write_surface_bindings(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t set_dxt1_noise(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t set_multisample_target(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t viewport_transform_packet(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t update_viewport_projection(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t set_target_viewport(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t write_fence(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t get_visibility_result(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t set_material(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t set_texture_factor(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t set_texture_coordinates(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t set_device_transform(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t describe_fixed_vertices(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t set_vertex_shader(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t bind_mesh_stream(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t bind_mesh_indices(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t mesh_vertex_state(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t mesh_culling(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);

// Sega GT material pipeline & scene-graph draw services.
uint32_t prepare_material_mesh_draw(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t material_coordinates(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t prepare_material_sampler(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t begin_material_stage(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t set_material_textures(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t prepare_material_flags(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t begin_material_draw(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t prepare_mesh_record(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t finish_material_draw(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t mesh_shading(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
template<uint32_t cache, uint32_t packet, uint32_t resume, uint32_t sdk_state>
uint32_t set_cached_render_flag(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_reset_material_cache(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t transparent_material_draw(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_draw_material_list(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);

// Sega GT math, matrix stack, raycast, sort, frustum & D3DX fast-path services.
uint32_t sega_sin(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_prepare_scene_light(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_enable_scene_light(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_cos(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_atan(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_atan2(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_asin(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_acos(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_transform_vec4(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_rotate_x(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_rotate_y(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_rotate_z(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_translate(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t bind_2d_texture(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t init_xpr_font(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t crt_strncmp(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_store_matrix(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_load_matrix(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_pop_matrix(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_pop_load_matrix(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_push_matrix(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_reset_matrix(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_find_prefix(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_course_raycast(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_radix_sort(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_transform_course_sphere(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_test_camera_sphere_frustum(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_test_course_sphere(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t sega_invert_matrix4x4(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t d3dx_vec3_transform(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
uint32_t d3dx_matrix_multiply(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
} // namespace xbox_services
