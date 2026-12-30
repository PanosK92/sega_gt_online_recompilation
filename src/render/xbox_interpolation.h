#pragma once
#include "render/rtgi.h"
#include "render/xbox_stage_lighting.h"
#include <SDL3/SDL.h>
#include <array>
#include <cstdint>
#include <deque>
#include <iosfwd>
#include <memory>
#include <unordered_map>
#include <vector>

struct XboxInterpCamera
{
    std::array<float, 16> view{};
    std::array<float, 16> projection{};
    std::array<float, 16> proj980{};
    uint32_t actor = 0, mode = 0, slot = 0;
    int width = 0, height = 0;
    unsigned tick_rate = 60;
    bool valid = false;
};

struct XboxInterpHeadlight
{
    uint32_t car_slot = UINT32_MAX;
    std::array<float, 3> eye{};
    std::array<float, 3> forward{};
    std::array<float, 3> right{};
    std::array<float, 3> up{};
    float half_sep = 0.58f;
    float intensity = 1.0f;
};

struct XboxInterpHeadlights
{
    bool active = false;
    bool has_shadows = false;
    float beam_scale = 0.0f;
    unsigned count = 0;
    std::array<XboxInterpHeadlight, 6> lamps{};
};

struct XboxInterpDrawTableEntry
{
    std::array<float, 4> size_scale, bias;
    std::array<float, 16> composite;
    std::array<float, 4> viewport_offset, fixed_transform;
    std::array<float, 16> model, inverse_model, texmat0;
    std::array<float, 12> texmat1;
    std::array<float, 4> fog;
    std::array<float, 4> current_color, current_secondary, current_uv, current_tap;
    std::array<uint32_t, 4> array_enabled;
    std::array<float, 4> uv_transform;
    std::array<uint32_t, 4> lighting_options;
    std::array<float, 4> material, scene_ambient, eye_position, specular_power, pbr;
    std::array<float, 4> alpha_test, dot_factor, fog_color;
    std::array<uint32_t, 4> draw_meta;
    std::array<float, 4> prev_uv_row0, prev_uv_row1, prev_w_row, motion_jitter;
};
static_assert(sizeof(XboxInterpDrawTableEntry) == 704, "XboxInterpDrawTableEntry must match DrawTableEntry");

struct XboxInterpShaderLight
{
    std::array<float, 4> ambient, diffuse, specular, direction, half_vector, position, attenuation;
};

struct XboxInterpShadowCaster
{
    SDL_GPUBuffer* static_vb = nullptr;
    uint32_t vb_offset = 0;
    uint32_t vb_stride = 0;
    uint32_t uv_offset = 0;
    uint32_t static_generation = 0;
    SDL_GPUBuffer* static_ib = nullptr;
    uint32_t count = 0;
    uint32_t first_index = 0;
    int32_t first_vertex = 0;
    bool indexed = false;
    bool strip = false;
    bool dynamic_vb = false;
    bool dynamic_ib = false;
    bool is_car = false;
    bool is_player_car = false;
    uint32_t car_owner = UINT32_MAX;
    bool has_bounds = false;
    bool alpha_tested = false;
    float alpha_ref = 0.0f;
    uint32_t alpha_compare = 0;
    SDL_GPUTexture* alpha_texture = nullptr;
    SDL_GPUSampler* alpha_sampler = nullptr;
    std::array<float, 16> curr_mv{};
    std::array<float, 16> prev_mv{};
    bool has_prev_mv = false;
    bool is_static_world = false;
    bool is_wheel = false;
    float wheel_delta_spin = 0.0f;
    std::array<float, 3> local_min{};
    std::array<float, 3> local_max{};
};

struct XboxInterpRtChunk
{
    uint32_t first_vert = 0;
    uint32_t vert_count = 0;
    uint32_t first_tri = 0;
    uint32_t tri_count = 0;
    bool is_car = false;
    bool has_prev_mv = false;
    bool is_static_world = false;
    uint32_t car_owner = UINT32_MAX;
    std::array<float, 16> curr_mv{};
    std::array<float, 16> prev_mv{};
    std::array<float, 16> world{}; // recorded pose of the matching GPU range
};

struct XboxInterpClearOp
{
    SDL_GPUTexture* color_target = nullptr;
    SDL_GPUTexture* depth_target = nullptr;
    SDL_GPUTextureFormat color_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUTextureFormat depth_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    uint32_t mask = 0;
    SDL_FColor clear_color{};
    float clear_depth = 1.0f;
    uint8_t clear_stencil = 0;
    bool partial = false;
    bool is_mirror = false;
    SDL_Rect clear_rect{};
    bool clears_scene = false;
    bool clears_baseline = false;
    bool clears_pbr_spec = false;
    bool clears_velocity = false;
    bool clears_ssr_surface = false;
};

struct XboxInterpMirrorBeginOp
{
    SDL_GPUTexture* dest_color = nullptr;
    SDL_GPUTexture* dest_depth = nullptr;
    SDL_GPUTextureFormat color_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUTextureFormat depth_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_Rect mirror_view{};
    unsigned mirror_width = 0, mirror_height = 0;
    uint32_t mask = 0;
    SDL_FColor clear_color{};
    float clear_depth = 1.0f;
    uint8_t clear_stencil = 0;
};

struct XboxInterpMirrorEndOp
{
    SDL_GPUTexture* dest_color = nullptr;
    SDL_GPUTexture* dest_depth = nullptr;
    SDL_Rect mirror_view{};
    unsigned mirror_width = 0, mirror_height = 0;
};

struct XboxInterpDrawOp
{
    SDL_GPUTexture* color_target = nullptr;
    SDL_GPUTexture* depth_target = nullptr;
    SDL_GPUTextureFormat color_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    bool is_mirror = false;
    bool is_ghost_target = false;
    bool capture_baseline = false;
    bool capture_pbr_spec = false;
    bool capture_velocity = false;
    bool capture_ssr_surface = false;
    bool additive_hud = false;
    SDL_Rect hud_bounds{};
    bool feedback_copy = false;
    unsigned feedback_width = 0, feedback_height = 0;
    SDL_GPUTexture* feedback_source = nullptr;
    unsigned target_scale = 1;

    SDL_GPUGraphicsPipeline* pipeline = nullptr;
    SDL_Rect bounds{}, scissor{};
    bool blend_constants = false;
    float blend_alpha = 0.0f;

    bool uses_draw_table = false;
    bool refl_table = false;
    bool table_mix = false;
    bool material_diffuse = false;
    bool track_lighting = false;
    std::array<SDL_GPUTextureSamplerBinding, 4> samplers{};
    SDL_GPUTexture* hd_normal = nullptr;
    SDL_GPUTexture* hd_orm = nullptr;
    uint8_t sampler_count = 0;
    uint8_t filtered_sampler_mask = 0;
    uint8_t feedback_sampler_mask = 0;

    SDL_GPUBuffer* static_vb = nullptr;
    uint32_t vb_offset = 0;
    uint32_t vb_stride = 0;
    uint32_t first_vertex = 0;
    SDL_GPUBuffer* static_ib = nullptr;
    uint32_t ib_offset = 0;
    uint32_t count = 0;
    bool indexed = false;
    bool dynamic_vb = false;
    bool dynamic_ib = false;

    uint32_t draw_entry_index = UINT32_MAX;
    uint32_t light_offset = 0;
    uint32_t light_count = 0;
    uint32_t vc_offset = 0;
    uint32_t vc_bytes = 0;
    uint32_t fc_index = UINT32_MAX;

    bool is_3d = false;
    bool is_hud = false;
    bool is_fixed = false;
    bool is_points = false;
    bool is_projected = false;
    bool has_prev_mv = false;
    bool is_static_world = false;
    bool is_car = false;
    bool is_wheel = false;
    uint8_t car_owner = 0xff;
    uint8_t wheel_slot = 0xff;
    float wheel_delta_spin = 0.0f;
    bool has_wheel_bounds = false;
    std::array<float, 3> wheel_local_min{};
    std::array<float, 3> wheel_local_max{};
    bool rev_z = false;
    bool has_proj_z = false;
    float depth_scale = 1.0f;
    float proj_m10 = 0.0f, proj_m11 = 0.0f, proj_m14 = 0.0f;
    float proj_w_scale = 1.0f;
    bool has_mv_lighting = false;
    bool has_unlit_pbr = false;
    bool want_velocity = false;
    mutable int8_t proj980_match = -1; // -1 = unchecked, 0 = custom proj, 1 = matches curr_proj980
    float motion_layer = 0.0f;
    std::array<float, 16> curr_mv{};
    std::array<float, 16> prev_mv{};
    std::array<float, 16> curr_comp{};
    std::array<float, 16> prev_comp{};
    std::array<float, 4> viewport_offset{};
    std::array<float, 2> size_scale{};
    std::array<float, 2> raster_origin{};
    uint32_t shadow_caster_index = UINT32_MAX;
};

struct XboxInterpFilterOp
{
    SDL_GPUTexture* source = nullptr;
    unsigned width = 0, height = 0;
    bool has_depth = false;
    SDL_GPUTexture* depth_texture = nullptr;
    std::array<float, 4> depth_projection{};
    bool parked = false;
    std::array<float, 4> sun_radiance{};
    std::array<float, 4> key_light{};
    SDL_Rect frame_mirror_view{};
    bool exposure_cut = false;
    bool dof_active = false;
    float dof_near_focus = 0.f, dof_far_focus = 0.f;
    float dof_near_scale = 1.f, dof_radius_scale = 1.f;
    float dof_car_z = 0.f;
    uint32_t shadow_caster_count = 0;
    SDL_GPUTexture* shadow_casters_target = nullptr;
};

struct XboxInterpQuad
{
    std::array<std::array<float, 4>, 4> positions, texcoords, secondary;
    std::array<float, 4> target, scale_bias;
};

struct XboxInterpQuadStripOp
{
    SDL_GPUTexture* color_target = nullptr;
    SDL_GPUGraphicsPipeline* pipeline = nullptr;
    bool focus = false;
    bool scene_is_filtered = false;
    bool sharp_is_filtered = false;
    std::array<SDL_GPUTextureSamplerBinding, 3> samplers{};
    std::array<float, 20> fragment_data{};
    uint32_t fragment_bytes = 0;
    SDL_Rect bounds{}, scissor{};
    uint32_t quad_first = 0, quad_count = 0;
};

enum class XboxInterpOpKind : uint8_t
{
    Clear,
    MirrorBegin,
    MirrorEnd,
    Draw,
    FilterScene,
    QuadStrip
};

struct XboxInterpOpRef
{
    XboxInterpOpKind kind;
    uint32_t index;
};

struct XboxFrameRecording
{
    std::vector<XboxInterpOpRef> ops;
    std::vector<XboxInterpClearOp> clears;
    std::vector<XboxInterpMirrorBeginOp> mirror_begins;
    std::vector<XboxInterpMirrorEndOp> mirror_ends;
    std::vector<XboxInterpDrawOp> draws;
    std::vector<XboxInterpFilterOp> filters;
    std::vector<XboxInterpQuadStripOp> quad_strips;
    std::vector<XboxInterpQuad> quads;

    std::vector<XboxInterpDrawTableEntry> draw_entries;
    std::vector<XboxInterpShaderLight> lights;
    uint64_t light_revision = 0;
    uint32_t light_offset = 0;
    std::vector<uint8_t> vertex_uniforms;
    std::vector<std::array<std::array<float, 4>, 10>> fragment_uniforms;
    std::vector<uint8_t> dynamic_vb;
    std::vector<uint16_t> dynamic_ib;
    std::vector<XboxInterpShadowCaster> shadow_casters;
    sgt::host::RtDynamicMesh rt_dynamic_mesh;
    std::vector<XboxInterpRtChunk> rt_dynamic_chunks;

    XboxInterpCamera curr_camera{};
    XboxInterpCamera prev_camera{};
    bool camera_continuous = false;
    bool camera_moved = false;
    bool has_moving_3d = false;
    bool scanout_blanked = false;
    XboxStageLighting stage_lighting{};
    XboxInterpHeadlights curr_headlights{};
    XboxInterpHeadlights prev_headlights{};
    struct CarWorld
    {
        std::array<float, 16> world{};
        bool valid = false;
    };
    std::array<CarWorld, 16> curr_car_worlds{};
    std::array<CarWorld, 16> prev_car_worlds{};

    SDL_GPUTexture* present_surface = nullptr;
    uint32_t static_cache_generation = 0;
    uint64_t guest_frame = 0;
    uint64_t t_start_ns = 0;
    uint64_t time_ns = 0;
    uint64_t length_ns = 16666667ull;
    bool mirror_drawn = false;
    bool uploaded = false;
    bool presented_once = false;
    float last_shown_t = -1.0f;
    bool photo_guest_cam_applied = false;

    // Last recorded filter_scene source for mapping subsequent draw/quad samplers.
    SDL_GPUTexture* recorded_filter_source = nullptr;
    uint64_t recorded_filter_rev = 0;

    void reset()
    {
        ops.clear();
        clears.clear();
        mirror_begins.clear();
        mirror_ends.clear();
        draws.clear();
        filters.clear();
        quad_strips.clear();
        quads.clear();
        draw_entries.clear();
        lights.clear();
        light_revision = 0;
        light_offset = 0;
        vertex_uniforms.clear();
        fragment_uniforms.clear();
        dynamic_vb.clear();
        dynamic_ib.clear();
        shadow_casters.clear();
        rt_dynamic_mesh.clear();
        rt_dynamic_chunks.clear();
        curr_camera = {};
        prev_camera = {};
        camera_continuous = false;
        camera_moved = false;
        has_moving_3d = false;
        scanout_blanked = false;
        stage_lighting = {};
        curr_headlights = {};
        prev_headlights = {};
        curr_car_worlds = {};
        prev_car_worlds = {};
        present_surface = nullptr;
        static_cache_generation = 0;
        guest_frame = 0;
        t_start_ns = 0;
        time_ns = 0;
        length_ns = 16666667ull;
        mirror_drawn = false;
        uploaded = false;
        presented_once = false;
        last_shown_t = -1.0f;
        photo_guest_cam_applied = false;
        recorded_filter_source = nullptr;
        recorded_filter_rev = 0;
    }
};

struct XboxReplayTarget
{
    SDL_GPUTexture* texture = nullptr;
    SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_INVALID;
    unsigned width = 0, height = 0, scale = 1;
    bool depth = false;
};

struct XboxInterpSnapshotRequest
{
    SDL_GPUTexture* guest_target = nullptr;
    bool prefer_filtered = false;
    SDL_GPUTexture* out_texture = nullptr;
};

struct XboxInterpolationState
{
    bool enabled = false;
    bool scene_active = false;
    bool direct_race = false;
    bool late_race_sample = false;
    bool replaying = false;
    bool snapshot_replaying = false;
    uint64_t snapshot_counter = 0;
    uint64_t replay_guest_frame = 0;
    bool logged_mode = false;
    bool need_guest_depth = false;
    bool draw_guest_depth = false; // fixed for the whole recorded frame
    bool seen_visibility_this_frame = false;
    unsigned visibility_depth_frames = 0;
    bool skip_until_present = false;
    unsigned last_limit = UINT32_MAX;
    int last_vsync = -1;
    float display_refresh = 0.0f;
    uint64_t present_interval_ns = 0;
    uint64_t next_present_ns = 0;

    // Guest frame pacing telemetry so extra pictures never delay the 60 Hz vblank.
    uint64_t guest_vblank_ns = 0;
    uint64_t guest_period_ns = 16666667ull;
    uint64_t guest_frame_start_ns = 0;
    uint64_t guest_frame_replay_ns = 0;
    uint64_t last_guest_frame_ns = 0;
    uint64_t last_render_clock_ns = 0;
    double smooth_period_ns = 16666667.0;
    bool guest_frame_waiting = false;
    double guest_frame_work_ns = 3000000.0;
    double replay_cost_ns = 2000000.0;

    // Deferred releases for replaced dynamic textures (glyphs/HD sprites) so live recordings stay valid.
    std::vector<std::pair<SDL_GPUTexture*, uint64_t>> deferred_texture_releases;

    // Double/ring recordings: current is being recorded by guest; ready queue is replayed.
    std::unique_ptr<XboxFrameRecording> current;
    std::deque<std::unique_ptr<XboxFrameRecording>> ready;
    std::vector<std::unique_ptr<XboxFrameRecording>> pool;

    // Scratch for intermediate poses. Whole frames use the recording directly.
    sgt::host::RtDynamicMesh replay_rt_mesh;

    // Dedicated GPU buffers & targets owned exclusively by replay.
    SDL_GPUBuffer* replay_vb = nullptr;
    SDL_GPUTransferBuffer* replay_vb_upload = nullptr;
    uint32_t replay_vb_capacity = 0;
    SDL_GPUBuffer* replay_ib = nullptr;
    SDL_GPUTransferBuffer* replay_ib_upload = nullptr;
    uint32_t replay_ib_capacity = 0;

    SDL_GPUTexture* display_surface = nullptr;
    SDL_Texture* display_texture = nullptr;
    unsigned display_width = 0, display_height = 0;
    SDL_GPUTextureFormat display_format = SDL_GPU_TEXTUREFORMAT_INVALID;

    SDL_GPUTexture* depth_surface = nullptr;
    unsigned depth_width = 0, depth_height = 0;
    SDL_GPUTextureFormat depth_format = SDL_GPU_TEXTUREFORMAT_INVALID;

    // Render-resolution 3D scene color & depth targets for temporal upscalers (DLSS/FSR/XeSS).
    SDL_GPUTexture* dlss_scene_color = nullptr;
    SDL_GPUTexture* dlss_scene_depth = nullptr;
    unsigned dlss_scene_w = 0, dlss_scene_h = 0;
    SDL_GPUTextureFormat dlss_color_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUTextureFormat dlss_depth_format = SDL_GPU_TEXTUREFORMAT_INVALID;

    std::unordered_map<SDL_GPUTexture*, XboxReplayTarget> mirror_targets;

    // Sub-frame temporal continuity tracking for DLSS/FSR/XeSS/AO/RTGI/SSR/motion blur.
    uint64_t render_frame_counter = 1;
    bool has_last_rendered_cam = false;
    std::array<float, 16> last_rendered_view{};
    std::array<float, 16> last_rendered_proj{};
    std::array<float, 16> last_rendered_proj980{};
    std::array<float, 2> last_rendered_jitter_ndc{};
    uint64_t last_rendered_game_time_ns = 0;
    uint64_t last_rendered_guest_frame = 0;
    float last_rendered_t = 1.0f;
    std::vector<std::array<float, 4>> last_subframe_uv0;
    std::vector<std::array<float, 4>> last_subframe_uv1;
    std::vector<std::array<float, 4>> last_subframe_w;
    std::vector<std::array<float, 16>> last_subframe_mv;
    std::vector<uint8_t> last_subframe_valid;
    uint64_t last_subframe_recording_frame = 0;

    // High-resolution waitable timer handle (Windows HANDLE as void*).
    void* wait_timer = nullptr;

    // Settings poll timer during replay.
    Uint64 next_settings_poll = 0;

    // Photo Mode state (persists across frozen guest re-render passes for live culling).
    struct PhotoGuestSavedState
    {
        bool saved = false;
        uint32_t actor_addr = 0;
        std::array<uint32_t, 56> actor_dwords{};
        std::array<uint32_t, 3> cam_pos_dwords{};
        std::array<uint32_t, 3> cam_ang_dwords{};
        uint32_t active_override_actor = 0;
        uint32_t saved_idle_timer = 0;
        uint32_t saved_state_counter = 0;
        uint32_t car_vis_actor = 0;
        uint32_t car_vis_orig_mode = 0;
    };

    bool photo_recording_frame = false;
    bool photo_active = false;
    bool photo_grade_applied = false;
    bool photo_rerender_in_flight = false;
    bool photo_guest_cam_applied = false;
    bool photo_has_rendered_cam = false;
    bool photo_pending_capture = false;
    uint64_t photo_last_present_ns = 0;
    std::array<float, 16> photo_rendered_view{};
    std::array<float, 16> photo_rendered_proj{};
    std::array<float, 16> photo_requested_view{};
    std::array<float, 16> photo_requested_proj{};
    std::array<XboxFrameRecording::CarWorld, 16> photo_saved_car_worlds{};
    std::unique_ptr<XboxFrameRecording> photo_rec;
    PhotoGuestSavedState photo_saved{};
};
