#pragma once
// XboxGraphics — NV2A GPU emulator & modern PBR/post-processing renderer.
// Implementation is split by subsystem across src/render/:
//   xbox_graphics.cpp           Device lifecycle, display/HDR/present, render targets, readbacks, write barriers
//   xbox_command_submission.cpp Command buffer submission, draw stream uploads, strip/polygon indices, fences
//   xbox_geometry_cache.cpp     Vertex attribute fetch, packed strip expansion, static GPU cache, draw entry points
//   xbox_pushbuffer.cpp         NV2A pushbuffer command decoder, render/texture/combiner state, locks & tiles
//   xbox_draw.cpp               Draw pipeline resolution, PBR material inference, textured mesh rendering
//   xbox_textures.cpp           Swizzled/DXT/palette texture decoding, mipmaps, HD texture pack lookup
//   xbox_stage_env.cpp          Visibility queries, stage/sky IBL lighting, camera sampling, upscaler & warmup
//   xbox_shadows.cpp            Shadow map pipelines, course static shadow cache, CSM, dynamic headlights
//   xbox_postprocess.cpp        Exposure metering, bloom, DoF, FidelityFX SSR, AO/RTGI/shafts, tone map, FG
//   xbox_interpolation.cpp      60 Hz -> high-FPS frame recording & matrix/vertex interpolation replay
//   xbox_photo_session.cpp      Photo Mode session lifecycle, guest camera hook, clean PNG capture
#include "cpu.h"
#include "app/crash_report.h"
#include "app/frame_stats.h"
#include "render/controller_icons.h"
#include "render/inferred_materials.h"
#include "render/temporal_upscaler.h"
#include "render/frame_generation.h"
#include "render/contact_shadows.h"
#include "render/cortao.h"
#include "render/rtgi.h"
#include "render/screen_space_reflections.h"
#include "render/hd_textures.h"
#include "render/xbox_interpolation.h"
#include "render/xbox_stage_lighting.h"
#include "qol/paint_studio.h"
#include <SDL3/SDL.h>
#include <array>
#include <atomic>
#include <cfloat>
#include <condition_variable>
#include <deque>
#include <future>
#include <iosfwd>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>
class XboxVirtualMemory;
class XboxQol;
class XboxAudio;
namespace sgt::host
{
class PhotoMode;
}

// Identity of the original mesh submission, retained across the guest's sorted queue.
struct XboxCarMesh
{
    uint32_t model = UINT32_MAX, owner = UINT32_MAX, wheel = UINT32_MAX;
    uint32_t caller = 0, corner = UINT32_MAX;
    float spin = 0;
    bool rotating_wheel() const { return owner < 16 && wheel < 4; }
};

class XboxGraphics
{
    void process_commands(Cpu& cpu, std::ostream& log, uint32_t put);
    SDL_Renderer* renderer;
    SDL_GPUDevice* device;
    using CreateDrawBuffer = SDL_GPUBuffer* (SDLCALL *)(SDL_GPUDevice*, SDL_GPUBufferUsageFlags, Uint32);
    using MapDrawBuffer = void* (SDLCALL *)(SDL_GPUDevice*, SDL_GPUBuffer*, bool);
    using MarkSubmission = void (SDLCALL *)(SDL_GPUCommandBuffer*, Uint32);
    MarkSubmission mark_submission = nullptr;
    using SignalQueue = SDL_GPUFence* (SDLCALL *)(SDL_GPUDevice*);
    SignalQueue signal_queue = nullptr;
    using ShareVertexUniform = bool (SDLCALL *)(SDL_GPUCommandBuffer*, Uint32, Uint32);
    ShareVertexUniform share_vertex_uniform = nullptr;
    CreateDrawBuffer create_mapped_draw = nullptr;
    MapDrawBuffer map_mapped_draw = nullptr;
    bool mapped_draw_writes = false;
    void create_draw_stream(SDL_GPUBuffer*& buffer, SDL_GPUTransferBuffer*& upload, SDL_GPUBufferUsageFlags usage, Uint32 size);
    void* map_draw_stream(SDL_GPUBuffer* buffer, SDL_GPUTransferBuffer* upload, bool cycle);
    void finish_draw_stream(SDL_GPUBuffer* buffer, SDL_GPUTransferBuffer* upload, Uint32 offset, Uint32 bytes, bool cycle);
    SDL_GPUCommandBuffer* pending_draws = nullptr;
    static constexpr unsigned max_draws_per_submission = 4096;
    unsigned pending_draw_count = 0;
    static constexpr unsigned plain_words = sizeof(SDL_GPUIndirectDrawCommand) / sizeof(uint32_t);
    static constexpr unsigned indexed_words = sizeof(SDL_GPUIndexedIndirectDrawCommand) / sizeof(uint32_t);
    std::array<uint32_t, max_draws_per_submission * indexed_words> draw_arguments{};
    static constexpr unsigned argument_capacity = 32768 * indexed_words;
    bool group_indexed = false;
    uint32_t argument_base = 0, argument_count = 0, group_start = 0, uploaded_arguments = 0;
    bool cull_batch_active = false;
    bool cull_batch_indexed = false;
    bool cull_batch_is_table = false;
    std::array<uint32_t, 7> cull_batch_key{};
    std::array<SDL_GPUGraphicsPipeline*, 4> cull_batch_pipelines{};
    std::array<std::vector<uint32_t>, 4> cull_batch_cmds{};
    SDL_GPUBuffer* argument_buffer = nullptr;
    SDL_GPUTransferBuffer* argument_upload = nullptr;
    struct DrawTableEntry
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
    static_assert(sizeof(DrawTableEntry) == 704, "DrawTableEntry must match HLSL layout");
    DrawTableEntry staged_draw_entry{};
    static constexpr unsigned draw_table_capacity = 32768;
    static constexpr unsigned draw_lights_capacity = 65536;
    // xbox_lighting.hlsli places the normal map, ORM map and environment cube
    // before the storage buffers, even when using fallback textures.
    static constexpr unsigned reflection_extra_samplers = 3;
    static constexpr unsigned reflection_table_samplers = 3 + reflection_extra_samplers;
    static constexpr unsigned masked_reflection_table_samplers = reflection_table_samplers + 1;
    SDL_GPUBuffer* draw_table_buffer = nullptr;
    SDL_GPUTransferBuffer* draw_table_upload = nullptr;
    SDL_GPUBuffer* draw_lights_buffer = nullptr;
    SDL_GPUTransferBuffer* draw_lights_upload = nullptr;
    std::vector<DrawTableEntry> draw_table_cpu;
    uint32_t draw_table_base = 0, draw_table_count = 0, uploaded_draw_table = 0;
    uint32_t draw_lights_base = 0, draw_lights_count = 0, uploaded_draw_lights = 0;
    bool draw_table_cycle_pending = false, draw_lights_cycle_pending = false;
    DrawTableEntry* draw_table_mapped = nullptr;
    void* draw_lights_mapped = nullptr;
    uint64_t shader_lights_revision = 1, draw_lights_last_revision = 0;
    uint32_t draw_lights_last_offset = 0;
    int mesh_draw_table_mode = 0;
    bool mesh_texture_slots_bound = false;
    SDL_GPUTexture* dummy_table_texture = nullptr;
    SDL_GPUSampler* dummy_table_sampler = nullptr;
    void ensure_draw_table_buffers();
    void upload_draw_table();
    void upload_draw_lights();
    void flush_mesh_group();
    void upload_draw_arguments(bool cycle);
    void begin_mesh_copy();
    SDL_GPURenderPass* mesh_pass = nullptr;
    SDL_GPUTexture* mesh_color = nullptr;
    SDL_GPUTexture* hud_background = nullptr;
    SDL_GPUGraphicsPipeline* hud_limit = nullptr;
    SDL_Rect hud_area{};
    bool limit_hud = false;
    void remember_hud_background(SDL_GPUCommandBuffer* command, SDL_GPUTexture* target, SDL_Rect area);
    void finish_hud();
    SDL_GPUTexture* mesh_baseline = nullptr;
    SDL_GPUTexture* mesh_velocity = nullptr;
    SDL_GPUTexture* mesh_ssr_surface = nullptr;
    SDL_GPUTexture* mesh_depth = nullptr;
    SDL_GPUGraphicsPipeline* mesh_pipeline = nullptr;
    SDL_GPUBuffer* mesh_vertex_binding = nullptr;
    uint32_t mesh_binding_offset = 0;
    SDL_GPUBuffer* mesh_index_binding = nullptr;
    SDL_Rect mesh_bounds{}, mesh_scissor{};
    std::array<SDL_GPUTextureSamplerBinding, 16> mesh_samplers{};
    unsigned mesh_sampler_count = 0;
    float mesh_blend_alpha = -1.0f;
    std::array<uint8_t, 2048> mesh_vertex_constants{};
    std::array<uint8_t, 256> mesh_fragment_constants{};
    size_t mesh_vertex_constants_size = 0, mesh_fragment_constants_size = 0;
    bool mesh_lighting_constants_current = false;
    struct SharedFence
    {
        SDL_GPUDevice* device = nullptr;
        SDL_GPUFence* fence = nullptr;
        SharedFence(SDL_GPUDevice* d, SDL_GPUFence* f) : device(d), fence(f) {}
        ~SharedFence() { if (fence) SDL_ReleaseGPUFence(device, fence); }
        SharedFence(const SharedFence&) = delete;
        SharedFence& operator=(const SharedFence&) = delete;
    };
    struct SemaphoreWrite
    {
        uint32_t address = 0, value = 0;
    };
    struct SemaphoreBatch
    {
        std::shared_ptr<SharedFence> fence;
        std::vector<SemaphoreWrite> writes;
    };
    std::vector<SemaphoreWrite> pending_semaphores;
    std::deque<SemaphoreBatch> semaphore_releases;
    unsigned semaphore_poll = 0;
    unsigned pending_idle_polls = 0, last_pending_draw_count = 0;
    void release_gpu_semaphore(Cpu&, uint32_t value);
    void retire_semaphores(Cpu& cpu, std::ostream& log, bool wait);
    void end_mesh_pass();
    void order_gpu_work();
    SDL_GPUCommandBuffer* mesh_upload_commands = nullptr;
    SDL_GPUCopyPass* mesh_copy_pass = nullptr;
    static constexpr unsigned polygon_vertices = 65532;
    static constexpr unsigned fan_index_offset = polygon_vertices / 4 * 6;
    SDL_GPUBuffer* texture_slots = nullptr;
    std::array<SDL_GPUTextureSamplerBinding, 15> group_textures{};
    unsigned group_texture_count = 0;
    SDL_GPUBuffer* polygon_indices = nullptr;
    std::vector<uint16_t> strip_indices;
    SDL_GPUBuffer* strip_index_buffer = nullptr;
    SDL_GPUTransferBuffer* strip_index_upload = nullptr;
    uint16_t* strip_index_mapped = nullptr;
    uint32_t strip_index_cursor = 0, strip_index_start = 0, strip_first_index = 0;
    void stage_strip_indices();
    void record_strip_indices(bool cycle);
    void prepare_polygon_indices();
    SDL_GPUBuffer* mesh_buffer = nullptr;
    SDL_GPUTransferBuffer* mesh_upload = nullptr;
    uint8_t* mesh_mapped = nullptr;
    uint32_t mesh_upload_start = 0;
    void record_mesh_upload(bool cycle);
    struct ResidentStrip
    {
        uint32_t offset = 0, size = 0;
        uint64_t generation = 0;
    };
    uint64_t mesh_generation = 0, strip_index_generation = 1;
    std::vector<ResidentStrip> resident_indices = std::vector<ResidentStrip>(8192);
    std::unique_ptr<uint16_t[]> strip_index_shadow;
    using StripBucket = std::array<ResidentStrip, 2>;
    std::vector<StripBucket> resident_strips = std::vector<StripBucket>(8192);
    std::unique_ptr<uint8_t[]> mesh_shadow;
    uint32_t mesh_capacity = 0, mesh_cursor = 0;
    SDL_GPUCommandBuffer* acquire_commands();
    SDL_GPUCommandBuffer* draw_commands();
    XboxVirtualMemory* guest_memory = nullptr;
    sgt::host::FrameStats frame_stats;
    Uint64 next_present = 0;
    uint64_t profile_start_cycles = 0, profile_command_cycles = 0, profile_end_ms = 0;
    uint64_t profile_material_copies = 0, profile_factor_packets = 0;
    uint64_t profile_sdk_fences = 0, profile_texgen_packets = 0, profile_material_stages = 0;
    uint64_t profile_sdk_texture_binds = 0;
    uint64_t profile_clean_draws = 0, profile_direct_reservations = 0;
    uint32_t prepare_indexed_draw(Cpu&, std::ostream&);
    uint32_t reserve_indexed_span(Cpu&, uint32_t words, uint32_t caller, std::ostream&);
    uint32_t end_indexed_draw(Cpu&, uint32_t cursor, std::ostream&);
    Sint64 profile_root_reuses_start = 0, profile_skipped_fence_polls_start = 0, profile_shared_signals_start = 0;
    uint32_t profile_surface_resources = 0, profile_surface_depth = 0, profile_surface_publications = 0;
    uint32_t profile_multisample_targets = 0, profile_target_viewports = 0;
    uint64_t profile_surface_bindings = 0, profile_surface_readbacks = 0, profile_surface_readback_ns = 0;
    uint64_t profile_surface_open_passes = 0, profile_surface_same_targets = 0;
    uint64_t profile_rendered_cubes = 0;
    uint64_t profile_comparisons = 0, profile_equal_bytes = 0, profile_compare_ns = 0;
    uint64_t profile_direct_bytes = 0, profile_direct_ranges = 0;
    uint64_t profile_frames = 0, profile_completed_draws = 0;
    uint64_t profile_draws = 0, profile_vertices = 0, profile_uploads = 0, profile_vertex_bytes = 0;
    uint64_t completed_draw_count = 0;
    uint64_t car_submission_count = 0;
    bool profiling_grid = false;
    uint64_t profile_sdk_arrays = 0, profile_sdk_user = 0, profile_sdk_immediate = 0;
    bool reported_user_layout = false;
    uint64_t profile_mesh_selections = 0, profile_cull_packets = 0, profile_material_draws = 0, profile_reused_materials = 0, profile_fixed_declarations = 0;
    std::array<uint64_t, 2> profile_mesh_pass_requests{};
    uint64_t profile_material_blends = 0, profile_material_blend_writes = 0;
    uint64_t profile_sdk_states = 0, profile_sdk_streams = 0;
    std::map<uint32_t, uint64_t> profile_state_callers;
    uint64_t profile_sampler_packets = 0, profile_texture_stages = 0, profile_texture_matrices = 0;
    uint64_t profile_transform_products = 0, profile_transform_packets = 0, profile_inverse_transforms = 0, profile_matrix_uploads = 0, profile_transform_upload_rows = 0;
    uint64_t profile_sdk_draws = 0, profile_sdk_expanded = 0, profile_sdk_long = 0;
    std::array<std::array<uint32_t, 5>, 2> profile_submission_sizes{};
    uint32_t profile_split_uploads = 0;
    uint64_t profile_sampler_binding_reuses = 0, profile_lighting_uniform_reuses = 0, profile_shared_lighting_bytes = 0, profile_queue_signals = 0, profile_uniform_group_breaks = 0;
    std::array<uint32_t, 256> profile_group_state_changes{};
    std::array<uint32_t, 8> profile_sampler_group_changes{};
    uint32_t profile_multitexture_groups = 0, profile_multitexture_draws = 0;
    uint32_t profile_group_pass_ends = 0;
    uint64_t profile_vertex_uniform_reuses = 0, profile_indirect_groups = 0, profile_indirect_draws = 0;
    uint64_t profile_vertex_binding_reuses = 0, profile_pipeline_reuses = 0;
    uint64_t profile_sampler_reuses = 0;
    bool verified_vertex_binding = false;
    bool verified_texture_table = false;
    std::array<bool, 2> verified_indirect_group{};
    std::map<std::array<uint32_t, 16>, uint64_t> profile_indexed_layouts;
    std::map<uint32_t, uint64_t> profile_nv2a_methods;
    uint64_t profile_static_expanded_hits = 0, profile_static_expanded_misses = 0;
    std::map<std::array<uint32_t, 4>, uint64_t> profile_expanded_states;
    std::map<uint32_t, uint64_t> profile_draw_producers;
    struct FenceCost { uint64_t releases = 0, draws = 0, cycles = 0; };
    std::map<uint32_t, FenceCost> profile_fence_callers;
    std::map<std::array<uint32_t, 3>, FenceCost> profile_kick_callers;
    const bool separate_indexed_kick = SDL_getenv("SGT_SEPARATE_INDEXED_KICK") != nullptr;
    uint64_t profile_combined_indexed_kicks = 0;
    struct FenceProfile
    {
        uint64_t pass_ns = 0, upload_ns = 0, submit_ns = 0, signal_ns = 0;
        uint64_t reads = 0, polls = 0, not_ready = 0, retired = 0, max_pending = 0;
    } profile_fences;
    uint64_t profile_fence_kicks = 0;
    const bool translated_fence_tail = SDL_getenv("SGT_TRANSLATED_FENCE_TAIL") != nullptr;
    void publish_dma_cursor(Cpu&, uint32_t device_address);
    uint64_t profile_idle_methods = 0, profile_semaphores = 0, profile_host_idle = 0, profile_kicks = 0;
    uint64_t profile_idle_ns = 0, profile_semaphore_ns = 0, profile_fence_reads = 0, profile_fence_wait_ns = 0;
    unsigned previous_frame_limit = UINT32_MAX;
    int observed_vsync = -1;
    const bool hdr_output;
    const bool float_scene;
    const SDL_GPUTextureFormat rgba_target_format;
    bool extended_scene_active() const
    {
        return float_scene && (hdr_output || use_pbr || use_tonemap || use_bloom || use_exposure);
    }
    float paper_white_nits = 80.f, display_headroom = 1.f;
    void update_hdr_display();
    // Xbox color math and HUD blending use sRGB code values. FP16 retains
    // values above white until SDL decodes the composed image for scRGB output.
    std::set<SDL_GPUTexture*> hdr_surfaces;
    const unsigned render_scale;
    bool anisotropic_filtering, use_mirror, use_pbr = false, use_ibl = false, use_per_pixel_lighting = false, use_factory_paints = true, use_track_lighting = false, use_hd_textures = false;
    sgt::host::HdTexturePack hd_texture_pack;
    struct LitMaterialInputs
    {
        uint32_t texture, model, flags, shininess;
        std::array<uint32_t, 3> specular;
    };
    struct LitMaterial
    {
        LitMaterialInputs inputs{};
        sgt::host::PbrSurface authored = sgt::host::PbrSurface::Unknown;
        sgt::host::InferredMaterial inferred{};
        bool valid = false;
    };
    std::vector<LitMaterial> lit_materials = std::vector<LitMaterial>(1024);
    uint32_t profile_lit_material_hits = 0, profile_lit_material_misses = 0;
    const LitMaterial& lit_material(Cpu& cpu);
    struct UnlitMaterial
    {
        uint32_t texture = 0;
        uint32_t flags = 0;
        sgt::host::InferredMaterial inferred{};
        bool valid = false;
    };
    std::vector<UnlitMaterial> unlit_materials = std::vector<UnlitMaterial>(1024);
    const UnlitMaterial& unlit_material(uint32_t texture, bool blended);
    std::array<float, 4> last_course_key_light{};
    std::array<float, 4> last_course_sun_radiance{};
    uint32_t indexed_material = 0, indexed_material_thread = 0;
    const bool check_geometry = SDL_getenv("SGT_VERIFY_GEOMETRY") != nullptr;
    const bool check_gpu_clear = SDL_getenv("SGT_VERIFY_GPU_CLEAR") != nullptr;
    const bool check_scenes = SDL_getenv("SGT_VERIFY_SCENES") != nullptr;
    const bool check_watch = SDL_getenv("SGT_VERIFY_WATCH_RACE") != nullptr;
    const bool check_purchase = SDL_getenv("SGT_VERIFY_CAREER_PURCHASE") != nullptr;
    const bool check_pbr = SDL_getenv("SGT_VERIFY_PBR") != nullptr;
    bool showroom_ao_probe = false, verified_parked_ao = false, verified_parked_bypass = false;
    const char* race_capture = nullptr;
    const char* hdr_capture = nullptr;
    int race_capture_frame = 1;
    bool awaiting_garage_probe = SDL_getenv("SGT_CAPTURE_GARAGE_PREFIX") != nullptr;
    const bool check_road_paint = SDL_getenv("SGT_VERIFY_ROAD_PAINT") != nullptr;
    std::set<unsigned> observed_paint;
    XboxCarMesh indexed_mesh;
    bool indexed_motion_car = false;
    XboxCarMesh indexed_motion_mesh;
    struct DeferredCarMesh
    {
        bool active = false;
        uint32_t material = 0;
        XboxCarMesh mesh{};
        uint64_t effect = 0;
    };
    uint64_t active_effect = 0, deferred_effect = 0;
    uint32_t effect_stack = 0, effect_thread = 0;
    XboxCarMesh active_car_mesh;
    uint32_t active_car_stack = 0, active_car_thread = 0;
    std::array<DeferredCarMesh, 1500> deferred_car_meshes{};
    XboxCarMesh deferred_motion_mesh;
    uint32_t deferred_motion_stack = 0, deferred_motion_thread = 0, deferred_motion_material = 0;
    struct WheelFrame
    {
        uint64_t frame = 0;
        uint32_t model = UINT32_MAX;
        float spin = 0, delta = 0;
        bool history = false;
        bool has_prev_delta = false;
    };
    std::array<WheelFrame, 64> wheel_frames{};
    struct RadialBlurWheel
    {
        bool active = false;
        bool has_bounds = false;
        bool has_prev_uv = false;
        uint32_t motion_layer = 0;
        float delta_spin = 0.f;
        std::array<float, 16> model_view{};
        std::array<float, 4> curr_uv_row0{}, curr_uv_row1{}, curr_w_row{};
        std::array<float, 4> prev_uv_row0{}, prev_uv_row1{}, prev_w_row{};
        std::array<float, 3> local_min{FLT_MAX, FLT_MAX, FLT_MAX};
        std::array<float, 3> local_max{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    };
    std::array<RadialBlurWheel, 64> frame_wheel_hubs{};
    void record_radial_wheel_hub(unsigned slot, uint32_t motion_layer, float delta_spin,
                                 const std::array<float, 16>& mv,
                                 const std::array<float, 4>& curr_uv0, const std::array<float, 4>& curr_uv1,
                                 const std::array<float, 4>& curr_w,
                                 bool has_prev_uv,
                                 const std::array<float, 4>& prev_uv0, const std::array<float, 4>& prev_uv1,
                                 const std::array<float, 4>& prev_w,
                                 bool has_bounds,
                                 const std::array<float, 3>& local_min, const std::array<float, 3>& local_max);
    uint64_t guest_frame = 1;
    bool verified_wheel = false;
    bool reported_car_role = false;
    int previous_mesh_pbr = -1, previous_paint = -1;
    bool indexed_car = false, reported_pbr = false, reported_inference = false, verified_pbr = false, verified_track_lighting = false;
    bool count_visibility = false, reported_visibility = false, reported_visible_samples = false;
    unsigned visibility_draws = 0;
    double visibility_samples = 0;
    SDL_GPUTexture* visibility_target = nullptr;
    SDL_GPUComputePipeline* visibility_reduce = nullptr;
    SDL_GPUComputePipeline* visibility_total = nullptr;
    SDL_GPUBuffer* visibility_groups = nullptr;
    SDL_GPUBuffer* visibility_count = nullptr;
    std::vector<SDL_GPUTransferBuffer*> available_visibility_buffers;
    unsigned visibility_width = 0, visibility_height = 0, visibility_scale = 0;
    using BeginOcclusion = bool (SDLCALL *)(SDL_GPUCommandBuffer*);
    using ResolveOcclusion = void (SDLCALL *)(SDL_GPUCommandBuffer*, SDL_GPUTransferBuffer*);
    BeginOcclusion begin_occlusion = nullptr;
    ResolveOcclusion resolve_occlusion = nullptr;
    SDL_GPUTransferBuffer* active_query = nullptr;
    std::vector<SDL_GPUTransferBuffer*> visibility_queries;
    SDL_GPUTransferBuffer* reduce_visibility(uint32_t pixels);
    SDL_Rect visibility_bounds{};
    static constexpr uint32_t visibility_mask_offset = 512;
    struct VisibilityReadback
    {
        std::shared_ptr<SharedFence> fence;
        SDL_GPUTransferBuffer* buffer = nullptr;
        std::optional<uint32_t> address;
        uint64_t epoch = 0;
        unsigned scale = 1, draws = 0;
        uint32_t reference_pixels = 0;
        std::vector<SDL_GPUTransferBuffer*> queries;
    };
    std::vector<VisibilityReadback> pending_visibility_reports;
    std::deque<VisibilityReadback> visibility_reports;
    uint64_t visibility_epoch = 0, completed_visibility_epoch = 0;
    uint64_t profile_async_reports = 0, profile_busy_reports = 0;
    uint64_t profile_hardware_reports = 0;
    size_t profile_visibility_depth = 0, profile_visibility_shared_submissions = 0;
    void finish_visibility(Cpu&, std::ostream&, std::optional<uint32_t> address = {});
    void publish_visibility(Cpu&, std::ostream&, uint32_t address, double total, unsigned draws);
    std::map<SDL_GPUTexture*, unsigned> target_scales;
    unsigned target_scale(SDL_GPUTexture* target) const;
    SDL_Rect raster_rect(SDL_Rect guest, SDL_GPUTexture* target) const;
    std::array<SDL_Texture*, 3> display_textures{};
    bool flip_pending = false, logged_present = false;
    unsigned pending_flip_interval = 0;
    unsigned display_refresh_hz = 0;
    bool scanout_blanked = false;
    uint64_t presented_frame_count = 0;
    SDL_Texture* programmed_scanout = nullptr;
    unsigned local_grid_players = 0, local_grid_frames = 0;
    unsigned flip_read = 0, flip_write = 1, flip_modulo = 0;
    bool verified_visible_scanout = false;
    bool pending_movie_frame = false, verified_movie_frame = false;
    bool ending_ramp_pending = false;
    bool verified_replay_focus = false;
    bool pending_font_frame = false, captured_font_frame = false;
    bool pending_menu_frame = false, verified_menu_frame = false;
    bool verified_fixed_draw = false, verified_point_draw = false, verified_projected_draw = false;
    bool verified_lit_draw = false, verified_showroom_draw = false, verified_showroom_reflected_base = false;
    bool verified_three_planar = false, verified_planar_pair_before_texture = false;
    bool verified_cube_pair_alpha = false, verified_late_cube_pair = false, verified_late_planar_pair = false;
    bool verified_detail_reflections = false;
    bool verified_detail_modulate = false;
    bool verified_double_detail = false;
    bool verified_spot_cone = false;
    bool use_projector = true, verified_projector = false, verified_projector_detail = false;
    bool verified_double_rgb = false;
    bool verified_reflections = false, verified_planar_pair = false, reported_mip_chain = false;
    bool verified_race_cube_baseline = false;
    unsigned verified_mip_chain = 0;
    bool course_renderer_entered = false, verified_race_draw = false;
    bool reported_three_cube_material = false;
    unsigned preview_scanouts = 0, garage_scanouts = 0;
    const char* garage_capture = nullptr;
    std::vector<uint32_t> garage_previous, garage_middle;
    unsigned garage_peak_pixels = 0, garage_peak_frame = 0;
    unsigned garage_middle_frame = 0, garage_distinct_frames = 0;
    void inspect_garage_scanout(std::vector<uint32_t> region, std::ostream& log);
    const char* career_hub_capture = nullptr;
    unsigned career_hub_scanouts = 0;
    bool pending_result_frame = false, verified_result_frame = false, local_result_frame = false;
    int pending_logo = -1;
    std::array<bool, 3> checked_logos{};
    void present(Cpu& cpu, uint32_t address, std::ostream& log);
    int point_program_light_count(Cpu& cpu) const;
    bool screen_vertex_program(Cpu& cpu) const;
    SDL_GPUColorTargetBlendState blend{};
    float blend_constant_alpha = 0;
    SDL_GPURasterizerState rasterizer{};
    SDL_GPUCullMode cull_face = SDL_GPU_CULLMODE_BACK;
    bool cull_enabled = false;
    bool alpha_test = false;
    uint8_t alpha_reference = 0;
    SDL_GPUCompareOp alpha_compare = SDL_GPU_COMPAREOP_ALWAYS;
    uint32_t zmin_max_control = 0, viewport_start = 0;
    bool normalize_normals = false;
    bool lighting = false, specular = false;
    uint32_t light_control = 0, light_mask = 0, color_material = 0;
    std::array<std::array<float, 29>, 8> light_parameters{};
    struct ShaderLight
    {
        std::array<float, 4> ambient, diffuse, specular, direction, half_vector, position, attenuation;
    };
    std::array<ShaderLight, 8> shader_lights{};
    std::vector<ShaderLight> draw_lights_cpu;
    unsigned shader_light_count = 0;
    bool shader_lights_dirty = true;
    bool shader_lights_suppressed_spots = false;
    uint64_t profile_light_rebuilds = 0, profile_light_reuses = 0, profile_light_bank_scans = 0, profile_light_color_calls = 0;
    uint64_t profile_light_control_entries = 0, profile_color_material_requests = 0, profile_front_material_packets = 0;
    std::array<uint64_t, 2> profile_specular_packets{};
    void prepare_shader_lights(bool suppress_spots = false);
    static void pack_shader_light(const std::array<float, 29>& source, unsigned type, ShaderLight& light);
    std::array<float, 16> projection_matrix{}, composite_matrix{};
    std::array<std::array<float, 16>, 4> model_view{}, inverse_model_view{};
    bool dither_enabled = false;
    SDL_GPUDepthStencilState depth_stencil{};
    std::array<SDL_GPUTexture*, 4> surfaces{};
    std::array<uint32_t, 4> surface_addresses{}, surface_pitches{}, surface_extents{};
    uint32_t color_pitch = 0, depth_pitch = 0;
    SDL_GPUTexture* color_target = nullptr;
    SDL_GPUTexture* cached_color_target = nullptr;
    unsigned cached_color_target_scale = 1;
    bool cached_color_target_scene = false;
    bool cached_color_target_depth_ready = false;
    SDL_GPUTexture* depth_target = nullptr;
    SDL_GPUTextureFormat color_format = rgba_target_format;
    bool zero_target_alpha = false;
    uint32_t color_shape = 0;
    uint32_t swizzled_color_offset = 0, swizzled_color_descriptor = 0;
    uint64_t swizzled_bind_revision = 0;
    SDL_FColor unpack_clear_color() const;
    SDL_GPUTextureFormat depth_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUTextureFormat display_depth_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    bool reversed_depth() const { return depth_format == SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT; }
    bool display_reversed_depth() const { return display_depth_format == SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT; }
    float unpack_clear_depth() const;
    std::map<uint32_t, SDL_GPUGraphicsPipeline*> clear_pipelines;
    void clear_region(uint32_t mask, int aux_target = 0);
    struct TextureUnit
    {
        uint32_t offset = 0, format = 0, pitch = 0, width = 0, height = 0, control = 0;
        uint32_t address_mode = 0, filter = 0, border_color = 0;
        bool matrix_enabled = false;
        std::array<uint32_t, 4> texgen{};
        std::array<float, 4> bump_matrix{};
        float bump_scale = 0, bump_offset = 0;
        std::array<float, 16> matrix{};
        SDL_GPUTexture* texture = nullptr;
    };
    std::array<TextureUnit, 4> texture_units{};
    using Vertex = std::array<std::array<float, 4>, 16>;
    struct PaintStrip
    {
        std::array<float, 16> world{};
        struct Sample { unsigned triangle; float a, b, lift; };
        std::vector<std::array<float, 4>> positions;
        std::vector<Sample> samples;
        std::vector<Vertex> grounded;
        std::vector<std::pair<unsigned, uint32_t>> objects;
        float displacement = 0;
    };
    std::map<std::array<unsigned, 3>, PaintStrip> paint_strips;
    const PaintStrip* ground_paint(Cpu&, unsigned key, std::ostream& log);
    bool use_road_paint = false, verified_road_paint = false;
    bool verified_color_strip = false, verified_fragmented_color = false;
    Vertex vertex_attributes{};
    std::array<uint32_t, 16> vertex_formats{}, vertex_sizes{};
    std::array<uint32_t, 16> vertex_offsets{};
    uint32_t active_vertex_slots = 0;
    struct VertexPage { uint32_t physical = UINT32_MAX; const uint8_t* data = nullptr; };
    std::array<VertexPage, 256> vertex_pages{};
    const uint8_t* vertex_page(Cpu& cpu, uint32_t page_base);
    struct VertexSpan { uint32_t base = 0, size = 0; const uint8_t* data = nullptr; };
    VertexSpan packed_vertex_span;
    uint64_t vertex_page_revision = 0;
    std::vector<uint32_t> inline_data;
    void unpack_inline_vertices(Cpu& cpu);
    template<bool reference = false> void fetch_array_vertex(Cpu& cpu, uint32_t index);
    uint32_t primitive = 0;
    std::vector<Vertex> vertices;
    struct ColorVertex
    {
        // gather_packed_strip overwrites each record with the complete DMA payload.
        ColorVertex() noexcept {}
        std::array<float, 3> position;
        uint32_t color, secondary;
        std::array<float, 2> uv;
    };
    struct NormalVertex
    {
        // gather_packed_strip overwrites each record with the complete DMA payload.
        NormalVertex() noexcept {}
        std::array<float, 3> position;
        uint32_t normal;
        std::array<float, 2> uv;
    };
    struct StaticVertex
    {
        std::array<float, 3> position;
        uint32_t normal;
        uint32_t color;
        uint32_t secondary;
        std::array<float, 2> uv;
    };
    static_assert(sizeof(StaticVertex) == 32, "StaticVertex must be 32 bytes");
    std::vector<NormalVertex> normal_vertices;
    template<class Record> void latch_packed_vertex(const Record& vertex);
    void expand_packed_prefix();
    bool fragmented_strip = false, verified_fragmented_normals = false;
    bool verified_normal_strip = false;
    std::array<bool, 2> verified_gpu_indices{}, verified_dense_indices{};
    std::vector<Vertex> reference_vertices;
    uint64_t profile_dense_strip_vertices = 0, profile_normal_vertices = 0, profile_contiguous_vertices = 0, profile_mapped_vertices = 0, profile_indexed_polygons = 0, profile_gpu_strips = 0, profile_index_reuses = 0;
    uint64_t profile_interleaved_vertices = 0;
    std::vector<ColorVertex> color_vertices;
    struct StaticDrawEntry;
    struct PackedSpan
    {
        const uint8_t* data = nullptr;
        unsigned count = 0;
        bool normal = false;
        bool static_vb = false;
        bool static_ib = false;
        bool deferred_array = false;
        uint32_t array_start = 0;
        uint32_t static_vb_first = 0;
        uint32_t static_ib_first = 0;
        uint32_t static_vb_lowest = 0;
        const uint16_t* static_ib_guest = nullptr;
        uint32_t indexed_source = 0;
        std::array<float, 3> pos_first{}, pos_mid{}, pos_last{};
        std::array<float, 3> pos_min{}, pos_max{};
        bool pos_varies = false;
        bool has_bounds = false;
        StaticDrawEntry* entry = nullptr;
        const std::vector<std::array<float, 3>>* rt_positions = nullptr;
        const std::vector<uint32_t>* rt_indices = nullptr;
    };
    struct StaticDrawEntry
    {
        // Hot lookup + write-barrier validation keys packed into the first 64-byte cache line.
        uint32_t source = 0, count = 0, vb_base = 0, generation = 0;
        uint64_t dma_revision = 0;
        uint32_t vb_first_page = 0, vb_last_page = 0;
        uint64_t vb_validated_write = 0;
        uint32_t ib_first_page = 0, ib_last_page = 0;
        uint64_t ib_validated_write = 0;
        bool normal = false, ib_protected = false, indexed = false;
        bool pos_varies = false, has_bounds = false;
        uint32_t vb_first_vertex = 0, ib_first_index = 0, vb_lowest = 0;
        const uint8_t* guest_vb_data = nullptr;
        const uint16_t* guest_ib_data = nullptr;
        std::array<float, 3> pos_first{}, pos_mid{}, pos_last{};
        std::array<float, 3> pos_min{}, pos_max{};
        std::array<float, 4> last_pos{}, last_attr1{}, last_attr2{}, last_uv{};
        uint64_t serial = 0; // changes whenever the entry is rebuilt
        std::vector<uint16_t> ib_shadow;
        std::vector<std::array<float, 3>> rt_positions;
        std::vector<uint32_t> rt_indices;
    };
    __forceinline void latch_static_entry(const StaticDrawEntry& e)
    {
        vertex_attributes[0] = e.last_pos;
        if (e.normal)
        {
            vertex_attributes[2] = e.last_attr1;
        }
        else
        {
            vertex_attributes[3] = e.last_attr1;
            vertex_attributes[4] = e.last_attr2;
        }
        vertex_attributes[9] = e.last_uv;
        for (unsigned slot = 10; slot <= 12; ++slot)
            if (active_vertex_slots & (1u << slot)) vertex_attributes[slot] = e.last_uv;
    }
    struct StaticExpandedDrawEntry
    {
        uint32_t generation = 0;
        uint32_t source = 0, count = 0, primitive = 0, stride = 0;
        uint64_t dma_revision = 0;
        uint64_t pack_key = 0;
        uint32_t used_defaults_mask = 0, active_slots = 0;
        std::array<uint32_t, 16> vertex_formats{};
        std::array<uint32_t, 16> vertex_offsets{};
        std::array<uint32_t, 4> preview_color{};
        std::array<uint32_t, 4> preview_secondary{};
        Vertex used_defaults{};
        uint32_t ib_first_page = 0, ib_last_page = 0;
        uint64_t ib_validated_write = 0;
        bool ib_protected = false, indexed = false;
        struct PageRange { uint32_t first_page = 0, last_page = 0; uint64_t validated_write = 0; };
        uint8_t vb_range_count = 0;
        std::array<PageRange, 8> vb_ranges{};
        uint32_t vb_first_vertex = 0, ib_first_index = 0;
        std::array<float, 4> pos_first{}, pos_mid{}, pos_last{};
        bool pos_varies = false;
        float pos_min_x = 0, pos_max_x = 0, pos_min_y = 0, pos_max_y = 0, pos_min_z = 0, pos_max_z = 0;
        bool pos_w_one = true;
        float uv_min_x = 0, uv_max_x = 0, uv_min_y = 0, uv_max_y = 0;
        Vertex last_vertex{};
        uint64_t serial = 0; // changes whenever the entry is rebuilt
        std::vector<uint16_t> ib_shadow;
        std::vector<std::array<float, 3>> rt_positions;
        std::vector<uint32_t> rt_indices;
    };
    uint32_t static_packed_capacity = 2097152;   // 64 MiB of unified 32B StaticVertex (24 MiB on <=4 GB VRAM)
    uint32_t static_expanded_capacity = 48u * 1024u * 1024u; // 48 MiB of packed DrawVertex (16 MiB on <=4 GB VRAM)
    uint32_t static_ib_capacity = 8u * 1024u * 1024u; // 16 MiB of uint16_t (6 MiB on <=4 GB VRAM)
    bool low_vram = false;
    uint64_t dedicated_vram_mb = 0;
    SDL_GPUBuffer* static_packed_vb = nullptr;
    SDL_GPUBuffer* static_expanded_vb = nullptr;
    SDL_GPUBuffer* static_ib = nullptr;
    void* static_packed_mapped = nullptr;
    void* static_expanded_mapped = nullptr;
    void* static_ib_mapped = nullptr;
    SDL_GPUTransferBuffer* static_upload = nullptr;
    uint32_t static_upload_capacity = 0, static_upload_cursor = 0;
    uint32_t static_packed_cursor = 0, static_expanded_cursor = 0, static_ib_cursor = 0;
    uint32_t static_cache_generation = 1;
    uint64_t static_entry_serial = 0;
    uint32_t static_draw_victim = 0;
    uint32_t static_expanded_victim = 0;
    std::vector<StaticDrawEntry> static_draws;
    std::vector<StaticExpandedDrawEntry> static_expanded_draws;
    std::vector<StaticVertex> static_packed_scratch;
    std::vector<uint16_t> static_ib_scratch;
    std::vector<uint8_t> static_expanded_scratch;
    void ensure_static_buffers();
    void reset_static_cache();
    bool try_static_packed_draw(Cpu& cpu, uint32_t source, unsigned count, PackedSpan& out);
    bool try_static_array_draw(Cpu& cpu, uint32_t start, unsigned count, PackedSpan& out);
    void upload_static_buffer(SDL_GPUBuffer* dst, uint32_t dst_offset, const void* src, uint32_t bytes);
    void fetch_array_vertex_into(Cpu& cpu, uint32_t index, Vertex& out);
    const bool snapshot_vertex_dma = SDL_getenv("SGT_SNAPSHOT_VERTEX_DMA") != nullptr;
    const bool compare_vertex_dma = SDL_getenv("SGT_COMPARE_VERTEX_DMA") != nullptr;
    struct PackedCost { uint64_t cycles = 0, draws = 0, records = 0; };
    std::array<PackedCost, 2> profile_packed_cost{};
    std::array<bool, 1024> profile_snapshot_next{};
    void record_packed_cost(const PackedSpan&, uint64_t cycles);
    uint64_t profile_direct_vertex_bytes = 0;
    bool read_packed_strip(Cpu&, unsigned words, uint32_t end);
    template<class Indices> bool gather_packed_strip(Cpu&, unsigned count, bool partial, Indices indices,
                                                     uint32_t first_index = UINT32_MAX, const uint8_t* index_data = nullptr, PackedSpan* immediate = nullptr);
    void finish_primitive(Cpu&, std::ostream&, const PackedSpan* direct = nullptr);
    void refresh_vertex_pages();
    uint64_t profile_color_vertices = 0;
    SDL_GPUGraphicsPipeline* screen_pipeline = nullptr;
    SDL_GPUGraphicsPipeline* replay_depth_pipeline = nullptr;
    std::map<std::array<uint32_t, 7>, SDL_GPUGraphicsPipeline*> textured_pipelines;
    const decltype(textured_pipelines)::value_type* last_textured_pipeline = nullptr;
    std::array<decltype(last_textured_pipeline), 512> recent_textured_pipelines{};
    struct SampledTexture
    {
        SDL_GPUTexture* texture = nullptr;
        SDL_GPUTexture* glyph = nullptr;
        SDL_GPUTexture* hd_sprite = nullptr;
        unsigned hd_sprite_id = 0;
        bool hd_sprite_greek = false;
        std::vector<uint8_t> pixels;
        const uint8_t* source = nullptr;
        uint64_t mapping_revision = 0, validated_write = 0;
        uint32_t first_page = 0, last_page = 0;
        bool write_protected = false;
        uint64_t mip0_hash = 0;
        bool mip0_hash_valid = false;
        sgt::host::HdPbrMaps hd_pbr_cached{};
        bool hd_pbr_resolved = false;
        uint32_t hd_sprite_gen = 0;
        unsigned hd_sprite_lookup = 0;
        std::array<float, 3> avg_linear_rgb{0.42f, 0.42f, 0.42f};
        bool avg_linear_valid = false;
    };
    static constexpr uint32_t phys_base = 0x80000000u;
    static constexpr uint32_t phys_pages = 16384; // 64 MiB Xbox physical RAM / 4 KiB
    uint8_t* phys_host_base = nullptr;
    // 0 = writable, 1 = PAGE_READONLY (clean), 2 = hot (left writable after repeated faults)
    std::array<uint8_t, phys_pages> page_prot{};
    std::array<uint64_t, phys_pages> page_write_epoch{};
    std::array<uint16_t, phys_pages> page_fault_count{};
    uint64_t texture_write_epoch = 1, profile_watched_bytes = 0, profile_watched_images = 0;
    bool watch_texture_writes = SDL_getenv("SGT_BYTE_COMPARE_TEXTURES") == nullptr;
    bool arm_write_barrier(Cpu& cpu, uint32_t guest_address, uint32_t bytes, uint32_t& first_page, uint32_t& last_page);
    bool range_pages_clean_slow(uint32_t first_page, uint32_t last_page, uint64_t& validated_epoch) const;
    __forceinline bool range_pages_clean(uint32_t first_page, uint32_t last_page, uint64_t& validated_epoch) const
    {
        if (validated_epoch == texture_write_epoch) return true;
        return range_pages_clean_slow(first_page, last_page, validated_epoch);
    }
    void unprotect_write_barrier(uint32_t address, uint32_t bytes, bool discard);
    SDL_GPUTransferBuffer* texture_upload = nullptr;
    uint32_t texture_upload_capacity = 0;
    uint64_t profile_texture_uploads = 0, profile_texture_buffer_creates = 0;
    std::map<std::array<uint32_t, 5>, SampledTexture> sampled_textures;
    std::unordered_map<SDL_GPUTexture*, std::array<float, 3>> texture_avg_albedo;
    std::array<decltype(sampled_textures)::value_type*, 2048> recent_textures{};
    uint64_t profile_texture_lookup_hits = 0;
    uint64_t reflection_frame = 0;
    bool live_reflections = true, compared_garage_reflections = false, checked_reflection_refresh = false;
    const bool check_car_reflections = SDL_getenv("SGT_VERIFY_CAR_REFLECTIONS") != nullptr;
    struct PreviewCube
    {
        uint64_t updated_at = 0;
        SDL_GPUTexture* texture = nullptr;
        std::array<std::pair<SDL_GPUTexture*, uint64_t>, 6> faces{};
        std::array<const uint64_t*, 6> rendered_revisions{};
    };
    std::map<std::array<uint32_t, 3>, PreviewCube> preview_cubes;
    std::map<SDL_GPUTexture*, uint64_t> texture_revisions;
    SDL_GPUTexture* bound_color_texture = nullptr;
    unsigned bound_color_scale = 1;
    uint64_t* bound_color_revision = nullptr;
    void cache_color_binding();
    std::set<SDL_GPUTexture*> scene_images;
    SDL_GPUTexture* ghost_target = nullptr;
    XboxReplayTarget ghost_depth{};
    SDL_GPUGraphicsPipeline* copy_depth_pipeline = nullptr;
    bool ghost_depth_ready = false;
    void copy_ghost_depth(SDL_GPUTexture* source, unsigned width, unsigned height);
    SDL_GPUTexture* filtered_scene_source = nullptr;
    SDL_GPUTexture* filtered_scene_output = nullptr;
    uint64_t filtered_scene_revision = 0;
    uint64_t filtered_scene_frame = 0;
    unsigned filtered_scene_width = 0, filtered_scene_height = 0;
    bool filtered_scene_dof = false;
    float filtered_scene_dof_near = 0.f, filtered_scene_dof_far = 0.f;
    float filtered_scene_dof_near_scale = 1.f, filtered_scene_dof_radius_scale = 1.f;
    static bool is_course_scene(uint32_t scene) { return scene >= 3u && scene <= 5u; }
    static bool uses_time_attack_ghost(Cpu& cpu)
    {
        // 0x6e340 updates ghost opacity in Time Attack and its replay mode.
        const auto mode = cpu.rd32(0x5235bc);
        return (mode == 10 && !cpu.rd8(0x59cf81)) || (mode == 16 && (cpu.rd32(0x4e4300) & 0x2000));
    }
    std::map<std::array<uint32_t, 3>, SDL_GPUTexture*> feedback_copies;
    struct SceneFilter
    {
        SDL_GPUGraphicsPipeline* pipeline = nullptr;
        SDL_GPUTexture* output = nullptr;
        unsigned width = 0, height = 0;
        bool verified = false;
    };
    SceneFilter fxaa, bloom_extract, bloom_filter, bloom_composite, tonemap, cas, photo_grade;
    SDL_GPUTexture* apply_photo_grade(SDL_GPUTexture* input, unsigned width, unsigned height);
    std::array<SDL_GPUTexture*, 6> bloom_down{};
    std::array<SDL_GPUTexture*, 5> bloom_up{};
    unsigned bloom_width = 0, bloom_height = 0;
    SDL_GPUTexture* build_bloom_pyramid(SDL_GPUTexture* source, unsigned width, unsigned height, SDL_GPUTexture* exposure = nullptr);
    std::string temporal_provider, temporal_mode;
    std::unique_ptr<sgt::host::TemporalUpscaler> temporal;
    struct AsyncTemporalResult
    {
        unsigned width = 0, height = 0;
        std::string provider, mode;
        bool reversed_depth = false;
        std::unique_ptr<sgt::host::TemporalUpscaler> upscaler;
    };
    struct PendingTemporal
    {
        unsigned width = 0, height = 0;
        std::string provider, mode;
        bool reversed_depth = false, ray_reconstruction = false;
        std::future<AsyncTemporalResult> future;
    };
    std::optional<PendingTemporal> pending_temporal;
    std::vector<std::future<AsyncTemporalResult>> retired_temporal_tasks;
    std::mutex warmup_mutex;
    std::atomic_bool warmup_cancel{false};
    std::vector<std::thread> warmup_threads;
    std::unordered_map<std::string, SDL_GPUComputePipeline*> prewarmed_compute;
    std::unordered_map<std::string, SDL_GPUGraphicsPipeline*> prewarmed_graphics;
    std::vector<SDL_GPUGraphicsPipeline*> driver_warm_pipelines;
    void start_temporal_async(unsigned width, unsigned height);
    void reap_retired_temporal();
    void start_pipeline_warmup();
    void stop_background_warmup();
    SDL_GPUComputePipeline* take_prewarmed_compute(const std::string& key);
    SDL_GPUGraphicsPipeline* take_prewarmed_graphics(const std::string& key);
    // Color, depth, motion, reactive mask and output, then the four Ray Reconstruction guides.
    std::array<SDL_GPUTexture*, 9> temporal_textures{};
    SDL_GPUGraphicsPipeline* temporal_prepare = nullptr;
    SDL_GPUGraphicsPipeline* rr_guides_pipeline = nullptr;
    bool temporal_wants_rr = false, ray_reconstruction_failed = false;
    bool wants_ray_reconstruction() const;
    struct RayReconstructionInputs
    {
        SDL_GPUTexture* scene = nullptr;       // before ray-traced light
        SDL_GPUTexture* geometry = nullptr;
        SDL_GPUTexture* pbr_spec = nullptr;
        SDL_GPUTexture* surface = nullptr;
        SDL_GPUTexture* reflections = nullptr; // alpha holds the hit distance
        std::array<float, 4> clip_zw{}, sun{};
    };
    void write_ray_reconstruction_guides(SDL_GPUTexture* depth, const RayReconstructionInputs& inputs,
        sgt::host::RayReconstructionGuides& guides);
    SceneFilter temporal_output;
    unsigned temporal_width = 0, temporal_height = 0;
    uint64_t temporal_frame = 0;
    std::array<float, 2> current_jitter{};
    std::array<float, 2> current_jitter_ndc{}, previous_jitter_ndc{};
    uint64_t jitter_frame = 0;
    bool ensure_temporal(unsigned width, unsigned height, std::ostream& log);
    SDL_GPUTexture* reconstruct_scene(SDL_GPUTexture* color, SDL_GPUTexture* depth,
        unsigned width, unsigned height, const std::array<float, 4>& mirror_rect, std::ostream& log,
        const sgt::host::ScreenSpaceReflections::PassCheckpoint& checkpoint = {},
        const RayReconstructionInputs* ray_inputs = nullptr);
    // Frame generation (HUD-less snapshot + depth/motion preparation)
    SDL_GPUGraphicsPipeline* fg_prepare_pipeline = nullptr;
    SDL_GPUTexture* fg_depth = nullptr;
    SDL_GPUTexture* fg_motion = nullptr;
    unsigned fg_prepare_w = 0, fg_prepare_h = 0;
    SDL_GPUTexture* fg_hudless_scene = nullptr;
    SDL_GPUTexture* fg_hudless_display_src = nullptr;
    SDL_Texture* fg_hudless_display = nullptr;
    std::vector<SDL_GPUTexture*> fg_retired_scenes;
    unsigned fg_hudless_w = 0, fg_hudless_h = 0;
    SDL_Texture* fg_hudless_target = nullptr;
    int fg_target_w = 0, fg_target_h = 0;
    bool fg_target_hdr = false;
    float fg_target_white = 0.f;
    bool fg_prepared_frame = false;
    Uint64 fg_last_prepare_ns = 0;
    void prepare_frame_generation(SDL_GPUTexture* hudless_input, SDL_GPUTexture* depth_tex,
        unsigned width, unsigned height, bool has_scene_velocity,
        const std::array<float, 4>& mirror_rect, bool reused_temporal, bool camera_cut);
    // The final frame whose alpha holds HUD coverage: zeroed by the scene copy, raised by each HUD draw.
    SDL_GPUTexture* fg_hud_frame = nullptr;
    SDL_GPUGraphicsPipeline* fg_hud_pipeline = nullptr;
    SDL_GPUTexture* fg_hud_mask = nullptr;
    int fg_hud_mask_w = 0, fg_hud_mask_h = 0;
    SDL_GPUTexture* extract_hud_mask(const SDL_FRect& area, int width, int height);
    void configure_frame_generation_for_present(SDL_Texture* final_frame);
    struct SceneDepth
    {
        SDL_GPUTexture* texture;
        std::array<float, 4> projection;
        bool parked;
        std::array<float, 4> sun_radiance{};
        std::array<float, 4> key_light{}; // Eye-space direction and share of incident light.
    };
    std::map<SDL_GPUTexture*, SceneDepth> scene_depths;
    struct RaceCamera
    {
        std::array<float, 16> view, projection, proj980;
        uint32_t actor, mode, slot;
        int width, height;
        unsigned tick_rate;
        float view_det = 1.f;
        bool valid = false;
    };
    static float matrix_det3(const std::array<float, 16>& m)
    {
        return m[0] * (m[5] * m[10] - m[6] * m[9]) -
               m[1] * (m[4] * m[10] - m[6] * m[8]) +
               m[2] * (m[4] * m[9]  - m[5] * m[8]);
    }
    RaceCamera current_camera{}, previous_camera{};
    std::array<float, 16> previous_clip{};
    bool camera_moved = false;
    void sample_scene_camera(Cpu& cpu, bool race);
    // Authoritative per-stage lighting read from guest RAM (0x447eac / 0x523960 / device+0x7ac)
    // plus persistent 8xfloat4 GPU StageIbl buffer (see xbox_stage_lighting.h & shaders/xbox_stage_ibl.hlsli).
    // NOTE FOR AGENTS: Prefer `stage_lighting` (CPU) and `stage_ibl_buffer` (GPU) over scraping
    // `shader_lights` (which are premultiplied by mesh material.Diffuse on Xbox NV2A).
    XboxStageLighting stage_lighting{};
    SDL_GPUBuffer* stage_ibl_buffer = nullptr;
    SDL_GPUBuffer* stage_ibl_zero_buffer = nullptr;
    SDL_GPUTransferBuffer* stage_ibl_upload = nullptr;
    SDL_GPUComputePipeline* sky_ibl_pipeline = nullptr;
    SDL_GPUComputePipeline* ibl_prefilter_pipeline = nullptr;
    SDL_GPUTexture* dummy_ibl_cube = nullptr;
    SDL_GPUTexture* prefilter_src_cube = nullptr;
    SDL_GPUTexture* prefiltered_env_cube = nullptr;
    SDL_GPUSampler* stage_env_sampler = nullptr;
    SDL_GPUTexture* active_stage_env_cube = nullptr;
    uint64_t active_stage_env_cube_frame = 0;
    bool prefiltered_env_ready = false;
    static constexpr uint32_t prefilter_cube_size = 128u;
    static constexpr uint32_t prefilter_mip_count = 6u;
    bool has_live_stage_env_cube() const
    {
        const uint64_t f = interp.replaying ? interp.replay_guest_frame : guest_frame;
        const uint64_t age = f >= active_stage_env_cube_frame
            ? (f - active_stage_env_cube_frame)
            : (active_stage_env_cube_frame - f);
        return active_stage_env_cube != nullptr && age <= 30;
    }
    SDL_GPUTextureSamplerBinding stage_env_cube_binding(SDL_GPUTexture* current_target = nullptr) const
    {
        if (prefiltered_env_ready && prefiltered_env_cube && prefiltered_env_cube != current_target)
            return {prefiltered_env_cube, stage_env_sampler};
        const bool ok = has_live_stage_env_cube() && active_stage_env_cube != current_target;
        return {ok ? active_stage_env_cube : dummy_ibl_cube, stage_env_sampler};
    }
    uint32_t stage_ibl_last_scene = UINT32_MAX, stage_ibl_last_course = UINT32_MAX;
    uint64_t stage_ibl_last_update_ns = 0;
    bool stage_ibl_seeded = false;
    bool stage_ibl_reset_pending = true;
    bool stage_ibl_cube_seeded = false;
    void ensure_stage_ibl_resources();
    void upload_stage_lighting(bool seed_sky);
    void update_stage_sky_ibl(SDL_GPUTexture* scene_color, SDL_GPUTexture* depth_tex, bool race_depth,
                              const std::array<float, 4>& clip_zw, unsigned motion_w, unsigned motion_h);
    SceneFilter ao_geometry, ao_apply;
    SceneFilter rtgi_apply, shafts_trace, shafts_apply;
    SceneFilter old_ao_geometry;
    std::unique_ptr<sgt::host::Cortao> cortao;
    std::unique_ptr<sgt::host::RtgiSystem> rtgi;
    bool rtgi_logged_status = false;
    uint64_t rtgi_uploaded_course_revision = 0;
    uint64_t rtgi_course_revision_seq = 0;
    uint32_t rtgi_last_scene_id = UINT32_MAX;
    uint32_t rtgi_last_course_id = UINT32_MAX;
    uint64_t rtgi_frame = 0;
    bool rtgi_history_valid = false;
    sgt::host::RtDynamicMesh rt_dynamic_mesh;
    SDL_GPUTexture* rt_dynamic_target = nullptr;
    SceneFilter visible_reflection, ssr_apply;
    SDL_GPUTexture* race_baseline = nullptr;
    SDL_GPUTexture* baseline_source = nullptr;
    SDL_GPUTexture* baseline_depth = nullptr;
    unsigned baseline_width = 0, baseline_height = 0;
    SDL_GPUTexture* pbr_spec_target = nullptr;
    SDL_GPUTexture* pbr_spec_source = nullptr;
    SDL_GPUTexture* pbr_spec_depth = nullptr;
    unsigned pbr_spec_width = 0, pbr_spec_height = 0;
    SDL_GPUTexture* ssr_surface_target = nullptr;
    SDL_GPUTexture* ssr_surface_source = nullptr;
    SDL_GPUTexture* ssr_surface_depth = nullptr;
    unsigned ssr_surface_width = 0, ssr_surface_height = 0;
    std::unique_ptr<sgt::host::ScreenSpaceReflections> xbox_ssr;
    unsigned xbox_ssr_width = 0, xbox_ssr_height = 0;
    uint64_t ssr_history_frame = 0;
    SDL_GPUComputePipeline* ssr_prepare_pipeline = nullptr;
    SDL_GPUTexture* ssr_prep_depth = nullptr;
    SDL_GPUTexture* ssr_prep_normals[2]{};
    SDL_GPUTexture* ssr_prep_material[2]{};
    unsigned ssr_prep_index = 0;
    SDL_GPUTexture* ssr_prep_baseline = nullptr;
    SDL_GPUTexture* ssr_zero_velocity = nullptr;
    SDL_GPUTexture* scene_velocity = nullptr;
    SDL_GPUTexture* velocity_source = nullptr;
    SDL_GPUTexture* velocity_depth = nullptr;
    unsigned velocity_width = 0, velocity_height = 0;
    // Active temporal-upscaler render-resolution 3D scene override (during replay when DLSS/FSR/XeSS < full res).
    SDL_GPUTexture* active_dlss_scene_color = nullptr;
    SDL_GPUTexture* active_dlss_scene_depth = nullptr;
    unsigned active_dlss_guest_w = 0, active_dlss_guest_h = 0;
    unsigned active_dlss_scene_w = 0, active_dlss_scene_h = 0;
    struct DrawMotionKey
    {
        uint64_t a = 0, b = 0;
        bool operator==(const DrawMotionKey& o) const { return a == o.a && b == o.b; }
    };
    struct SavedDrawMotion
    {
        DrawMotionKey key{};
        uint64_t epoch = 0;
        std::array<float, 4> uv_row0{}, uv_row1{}, w_row{};
        std::array<float, 3> world_pos{};
        bool has_world_pos = false;
        bool has_mv = false;
    };
    struct SavedDrawExtra
    {
        std::array<float, 16> model_view{};
        std::array<float, 16> composite{};
    };
    static constexpr size_t draw_motion_slots = 8192;
    std::vector<SavedDrawMotion> prev_draw_transforms = std::vector<SavedDrawMotion>(draw_motion_slots);
    std::vector<SavedDrawMotion> curr_draw_transforms = std::vector<SavedDrawMotion>(draw_motion_slots);
    std::vector<SavedDrawExtra> prev_draw_extra = std::vector<SavedDrawExtra>(draw_motion_slots);
    std::vector<SavedDrawExtra> curr_draw_extra = std::vector<SavedDrawExtra>(draw_motion_slots);
    std::array<DrawMotionKey, 4096> draw_motion_occ_key{};
    std::array<uint64_t, 4096> draw_motion_occ_epoch{};
    std::array<uint16_t, 4096> draw_motion_occ_count{};
    uint64_t curr_motion_epoch = 1, prev_motion_epoch = 0;
    std::array<float, 16> current_vp980{}, previous_vp980{}, static_prev_clip{}, current_inv_view{}, current_view_t{};
    uint64_t cached_static_motion_epoch = 0;
    std::array<float, 16> cached_static_motion_comp{};
    std::array<float, 4> cached_static_motion_vp_off{};
    std::array<float, 2> cached_static_motion_sz{}, cached_static_motion_orig{};
    std::array<float, 4> cached_static_prev_uv0{}, cached_static_prev_uv1{}, cached_static_prev_w{};
    std::array<float, 4> current_viewport_offset{}, previous_viewport_offset{};
    std::array<float, 2> current_size_scale{640.f, 480.f}, previous_size_scale{640.f, 480.f};
    std::array<float, 2> current_raster_origin{}, previous_raster_origin{};
    bool current_vp980_valid = false, previous_vp980_valid = false, static_prev_clip_valid = false;
    bool prev_use_rtgi = false;
    struct CarWorldHistory
    {
        std::array<float, 16> world{};
        bool valid = false;
    };
    std::array<CarWorldHistory, 16> curr_car_worlds{}, prev_car_worlds{};
    bool use_ssr = false;
    uint64_t geom_frame = 0, ao_frame = 0, ssr_frame = 0;
    float previous_ao_radius = 0;
    bool ao_history_valid = false, camera_continuous = false;
    bool verified_ao_history = false, verified_ao_cut = false, verified_ao_bypass = false;
    bool use_shafts = false, use_rtgi = false, use_gtao = false, use_shadows = false;
    bool ao_bent_normals = true;
    sgt::host::OcclusionSettings shadow_settings;
    Uint64 next_shadow_settings = 0;
    SceneFilter contact_apply;
    SceneFilter headlights_apply;
    SDL_GPUComputePipeline* contact_pipeline = nullptr;
    SDL_GPUTexture* contact_mask = nullptr;
    unsigned contact_width = 0, contact_height = 0;
    bool verified_contact_bypass = false;
    struct ShadowCasterDraw
    {
        SDL_GPUBuffer* vb = nullptr;
        uint32_t vb_offset = 0;
        uint32_t vb_stride = 0;
        uint32_t uv_offset = 0;
        uint64_t vb_generation = 0;
        uint32_t static_generation = 0;
        SDL_GPUBuffer* ib = nullptr;
        uint64_t ib_generation = 0;
        uint32_t count = 0;
        uint32_t first_index = 0;
        int32_t first_vertex = 0;
        bool indexed = false;
        bool strip = false;
        bool is_car = false;
        bool is_player_car = false;
        uint32_t car_owner = UINT32_MAX;
        bool has_bounds = false;
        bool alpha_tested = false;
        float alpha_ref = 0;
        uint32_t alpha_compare = 0;
        SDL_GPUTexture* alpha_texture = nullptr;
        SDL_GPUSampler* alpha_sampler = nullptr;
        std::array<float, 16> model_view{};
        std::array<float, 3> local_min{};
        std::array<float, 3> local_max{};
    };
    struct FrameShadows
    {
        bool has_csm = false;
        bool has_player = false;
        bool has_point = false;
        std::array<float, 4> sun_right{};
        std::array<float, 4> sun_up{};
        std::array<float, 4> sun_forward{};
        std::array<std::array<float, 4>, 4> sun_origins{};
        std::array<std::array<float, 4>, 4> sun_depth_ranges{};
        std::array<float, 4> player_origin{};
        std::array<float, 4> player_depth_range{};
        std::array<float, 4> point_pos{};    // xyz = world position, w = range
        std::array<float, 4> point_color{};  // xyz = linear diffuse, w = shadow weight
        std::array<float, 4> point_atten{};  // x = att0, y = att1, z = att2, w = 1 / point_tile_size
        std::array<float, 4> point_proj{};   // x = zNear, y = zFar, z = physical light radius (m), w = dir shadow weight
    };
    struct HeadlightSource
    {
        uint32_t car_slot = UINT32_MAX;
        std::array<float, 3> eye{};
        std::array<float, 3> forward{};
        std::array<float, 3> right{};
        std::array<float, 3> up{};
        float half_sep = 0.58f;
        float intensity = 1.0f;
    };
    struct FrameHeadlights
    {
        bool active = false;
        bool has_shadows = false;
        float beam_scale = 0.0f;
        unsigned count = 0;
        std::array<HeadlightSource, 6> lamps{};
    };
    unsigned sun_cascade_size = 2048;
    static constexpr unsigned sun_cascade_count = 4;
    static constexpr unsigned sun_atlas_cols = 2;
    static constexpr unsigned sun_atlas_rows = 2;
    unsigned player_shadow_size = 2048;
    unsigned point_shadow_size = 1536;
    static constexpr unsigned point_atlas_cols = 3;
    static constexpr unsigned point_atlas_rows = 2;
    static constexpr unsigned max_headlight_cars = 6;
    static constexpr unsigned headlight_shadow_size = 1024;
    static constexpr unsigned headlight_atlas_cols = 3;
    static constexpr unsigned headlight_atlas_rows = 2;
    SDL_GPUBuffer* shadow_arguments = nullptr;
    SDL_GPUTransferBuffer* shadow_argument_upload = nullptr;
    SDL_GPUTexture* sun_shadow_atlas = nullptr;
    SDL_GPUTexture* player_shadow_map = nullptr;
    SDL_GPUTexture* point_shadow_atlas = nullptr;
    SDL_GPUTexture* headlight_shadow_atlas = nullptr;
    SDL_GPUSampler* shadow_compare_sampler = nullptr;
    SDL_GPUSampler* ensure_shadow_compare_sampler();
    const char* last_gpu_pass = "init";
    std::map<uint32_t, SDL_GPUGraphicsPipeline*> shadow_depth_pipelines;
    uint32_t shadow_depth_last_key = UINT32_MAX;
    SDL_GPUGraphicsPipeline* shadow_depth_last_pipeline = nullptr;
    std::vector<ShadowCasterDraw> shadow_casters;
    SDL_GPUTexture* shadow_casters_target = nullptr;
    struct SplitShadowViewport
    {
        uint32_t slot = 0;
        SDL_Rect clip{};
        SDL_GPUTexture* color_target = nullptr;
        SDL_GPUTexture* depth_target = nullptr;
        RaceCamera camera{};
        std::array<float, 16> inv_view{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        std::array<float, 4> depth_projection{};
        std::array<float, 4> key_light{};
        std::array<float, 4> sun_radiance{};
        std::array<float, 4> viewport_offset{};
        std::array<float, 2> size_scale{};
        std::vector<ShadowCasterDraw> shadow_casters;
    };
    std::vector<SplitShadowViewport> split_shadow_viewports;
    uint32_t last_split_stage_slot = 0;
    std::array<std::array<float, sun_cascade_count>, 6> split_stable_cascade_radius{};
    std::array<float, 6> split_stable_player_radius{};
    uint64_t car_lighting_frame = 0;
    FrameShadows frame_shadows{};
    std::array<float, sun_cascade_count> stable_cascade_radius{};
    float stable_player_radius = 0.f;
    FrameHeadlights sampled_headlights{};
    FrameHeadlights previous_headlights{};
    FrameHeadlights frame_headlights{};
    struct CourseShadowChunk
    {
        uint32_t first_index = 0;
        uint32_t index_count = 0;
        std::array<float, 3> wmin{};
        std::array<float, 3> wmax{};
        bool alpha_tested = false;
        SDL_GPUTexture* alpha_texture = nullptr;
        SDL_GPUSampler* alpha_sampler = nullptr;
    };
    struct CourseShadowCache
    {
        bool valid = false;
        uint32_t course_id = UINT32_MAX;
        uint32_t course_desc = 0;
        uint8_t night_flag = 0;
        uint64_t fingerprint = 0;
        uint32_t pvs_range_array = 0;
        uint32_t pvs_grid = 0;
        uint32_t pvs_lists = 0;
        uint32_t sample_count = 0;
        std::array<std::pair<uint32_t, uint32_t>, 64> sample_slots{};
        SDL_GPUBuffer* opaque_vb = nullptr;
        SDL_GPUBuffer* opaque_ib = nullptr;
        SDL_GPUBuffer* alpha_vb = nullptr;
        SDL_GPUBuffer* alpha_ib = nullptr;
        std::vector<CourseShadowChunk> opaque_chunks;
        std::vector<CourseShadowChunk> alpha_chunks;
        std::unordered_set<uint32_t> baked_materials;
        std::vector<uint32_t> baked_material_table;
        uint32_t baked_material_mask = 0;
        sgt::host::RtStaticCourseMesh rt_mesh;
        uint64_t rt_revision = 0;
        bool has_baked_material(uint32_t addr) const
        {
            if (!addr || !baked_material_mask) return false;
            uint32_t slot = (addr * 2654435761u) & baked_material_mask;
            while (const uint32_t key = baked_material_table[slot])
            {
                if (key == addr) return true;
                slot = (slot + 1u) & baked_material_mask;
            }
            return false;
        }
        void rebuild_baked_material_table()
        {
            baked_material_table.clear();
            baked_material_mask = 0;
            if (baked_materials.empty()) return;
            uint32_t cap = 64u;
            while (cap < baked_materials.size() * 2u) cap <<= 1u;
            baked_material_table.assign(cap, 0u);
            baked_material_mask = cap - 1u;
            for (const uint32_t addr : baked_materials)
            {
                if (!addr) continue;
                uint32_t slot = (addr * 2654435761u) & baked_material_mask;
                while (baked_material_table[slot]) slot = (slot + 1u) & baked_material_mask;
                baked_material_table[slot] = addr;
            }
        }
    };
    struct RevZCache
    {
        bool valid = false;
        std::array<float, 8> comp_rows23{};
        std::array<float, 8> mv_rows23{};
        float depth_scale = 0.f;
        float m10 = 0.f, m11 = 0.f, m14 = 0.f, m15 = 0.f;
        bool built_from_mv = false;
        float w_scale = 1.f;
        std::array<float, 4> row2{};
    };
    RevZCache rev_z_cache{};
    struct ReversedDepth
    {
        bool from_model_view = false;
        float m10 = 0.f, m11 = 0.f, m14 = 0.f;
        float w_scale = 1.f, depth_scale = 1.f;
    };
    ReversedDepth reverse_depth_row(const Cpu& cpu, std::array<float, 16>& draw_composite);
    struct DrawMotionInput
    {
        uint64_t effect = 0;
        bool is_car = false;
        uint32_t effect_material = 0, material = 0;
        uint32_t input_count = 0, vertex_base = 0;
        bool depth_write = false;
        std::array<float, 2> size_scale{}, origin{};
    };
    struct DrawMotion
    {
        bool resolved = false, has_prev_mv = false, is_static_world = false;
        float layer = 0.f;
        std::array<float, 4> curr_uv_row0{}, curr_uv_row1{}, curr_w_row{};
        std::array<float, 4> prev_uv_row0{}, prev_uv_row1{}, prev_w_row{};
        std::array<float, 16> prev_mv{}, prev_comp{};
    };
    DrawMotion resolve_draw_motion(const DrawMotionInput& in);
    void advance_wheel(WheelFrame& wheel, const XboxCarMesh& mesh) const;

    // Finished car draws, reused while their inputs match. See xbox_car_cache.cpp.
    struct CarMaterialInputs
    {
        std::array<uint8_t, 3072> bytes;
        uint32_t size = 0;
        bool operator==(const CarMaterialInputs& o) const { return size == o.size && !std::memcmp(bytes.data(), o.bytes.data(), size); }
    };
    struct CarTexture
    {
        TextureUnit unit;
        SDL_GPUTexture* texture = nullptr;
        bool cube = false, rendered_cube = false, stage_cube = false;
    };
    struct CarDraw
    {
        XboxInterpDrawOp op;
        XboxInterpDrawTableEntry entry{}, extra{};
        XboxInterpShadowCaster caster;
        bool has_caster = false, has_rt = false, lit = false, depth_write = false, focus_candidate = false;
        bool uses_model = false, uses_inverse = false, guest_indices = false;
        uint32_t input_count = 0, vertex_base = 0, vertex_slots = 0;
        uint32_t light_sources = 0;
        std::array<float, 12> light_material{};
        StaticDrawEntry* packed = nullptr;
        StaticExpandedDrawEntry* expanded = nullptr;
        uint64_t geometry_serial = 0;
        const std::vector<std::array<float, 3>>* rt_positions = nullptr;
        const std::vector<uint32_t>* rt_indices = nullptr;
        uint32_t rt_albedo = 0, rt_material = 0;
        unsigned texture_count = 0;
        std::array<CarTexture, 6> textures{};
    };
    struct SavedCarMaterial
    {
        CarMaterialInputs inputs;
        std::vector<CarDraw> draws;
        uint64_t refreshed = 0;
    };
    struct CarMaterialSlot
    {
        std::array<uint32_t, 6> key{};
        uint64_t frame = 0;
        size_t repeats = 0;
        std::vector<SavedCarMaterial> materials;
    };
    struct CarCapture
    {
        SavedCarMaterial* saved = nullptr;
        uint32_t first_draw = 0;
        bool reusable = false, compare = false;
    };
    struct CarTransform
    {
        bool valid = false;
        std::array<float, 48> source{};
        std::array<float, 16> model_view{}, composite{};
        std::array<float, 12> inverse{};
    };
    struct CarLightGeometry
    {
        struct Source
        {
            uint32_t mask;
            std::array<uint32_t, 8> slots;
            std::array<float, 16> view;
            std::array<std::array<float, 35>, 8> lights;
        };
        bool valid = false;
        uint64_t revision = 0;
        Source source{};
        std::array<std::array<float, 29>, 8> banks{};
    };
    struct CarLightOutput
    {
        uint64_t frame = 0, revision = 0;
        const XboxFrameRecording* recording = nullptr;
        bool suppress = false;
        uint32_t sources = 0, offset = 0, count = 0;
        std::array<float, 12> material{};
    };
    struct PosedCarDraw
    {
        XboxInterpDrawOp op;
        XboxInterpDrawTableEntry entry;
        XboxInterpShadowCaster caster;
    };
    struct CarCheck
    {
        uint64_t frame = 0;
        unsigned frames = 0;
        uint64_t materials = 0, matches = 0, unsupported = 0, different = 0;
        std::map<std::string, uint64_t> differences;
    };
    const bool use_car_cache = SDL_getenv("SGT_CAR_CACHE") != nullptr;
    const bool check_car_cache = SDL_getenv("SGT_CHECK_CAR_CACHE") != nullptr;
    std::vector<CarMaterialSlot> car_materials;
    size_t car_material_count = 0;
    uint32_t car_material_generation = 0;
    CarCapture car_capture;
    CarTransform car_transform;
    CarLightGeometry car_lights;
    CarLightOutput car_light_output;
    std::vector<CarDraw> car_check_draws;
    CarCheck car_check;
    bool read_car_material_inputs(Cpu& cpu, uint32_t material, const XboxCarMesh& mesh, CarMaterialInputs& out);
    void update_car_transform(Cpu& cpu);
    void update_car_light_geometry(Cpu& cpu);
    unsigned write_car_lights(const CarDraw& draw, bool suppress_spots, std::array<ShaderLight, 8>& out) const;
    bool car_draw_current(Cpu& cpu, CarDraw& draw);
    void pose_car_draw(const Cpu& cpu, const CarDraw& draw, const DrawMotion& motion, float wheel_delta, PosedCarDraw& out);
    void append_car_rt(const CarDraw& draw, const XboxInterpDrawOp& op);
    void emit_car_draw(Cpu& cpu, const CarDraw& draw, uint32_t material);
    void check_car_material(Cpu& cpu, const CarCapture& capture, size_t recorded, std::ostream& log);
    CourseShadowCache course_shadow_cache{};
    void build_course_shadow_cache(Cpu& cpu);
    void release_course_shadow_cache();
    bool use_modern_headlights() const { return use_mirror && use_projector; }
    static SDL_GPUGraphicsPipeline* create_shadow_depth_pipeline(SDL_GPUDevice* gpu, uint32_t stride, uint32_t uv_offset, bool strip, bool alpha_tested);
    SDL_GPUGraphicsPipeline* shadow_depth_pipeline(uint32_t stride, uint32_t uv_offset, bool strip, bool alpha_tested);
    void sample_race_headlights(Cpu& cpu);
    void render_shadow_maps(SDL_GPUTexture* source, const SceneDepth& depth_info, bool parked, bool csm_only = false);
    void render_headlight_shadow_maps(SDL_GPUTexture* source);
    float ao_radius = 1, ao_intensity = 1;
    SceneFilter scene_depth, camera_velocity, race_velocity, motion_tiles, motion_neighbors, camera_blur;
    SceneFilter dof_prefilter, dof_prefilter_far, dof_dilate_h, dof_dilate_v, dof_bokeh, dof_bokeh_far, dof_postfilter, dof_postfilter_far, dof_composite;
    SDL_GPUTexture* dof_near_pre = nullptr, *dof_near_bokeh = nullptr, *dof_near_smooth = nullptr;
    unsigned dof_near_width = 0, dof_near_height = 0;
    struct DofState
    {
        bool active = false;
        float near_focus = 0.f;
        float far_focus = 0.f;
        float near_scale = 1.f;
        float radius_scale = 1.f;
    };
    DofState pending_dof{};
    bool modern_dof_applied = false;
    float player_car_dof_z = 0.f;
    SDL_GPUTexture* player_car_dof_target = nullptr;
    DofState resolve_scene_dof(SDL_GPUTexture* source, bool parked) const;
    SDL_GPUComputePipeline* motion_tile_compute = nullptr;
    SDL_GPUComputePipeline* gt7_cas_fused_compute = nullptr;
    std::array<SDL_GPUTexture*, 3> filter_color_pool{};
    unsigned filter_color_pool_w = 0, filter_color_pool_h = 0;
    std::array<SDL_GPUTexture*, 3> pre_dlss_color_pool{};
    unsigned pre_dlss_color_pool_w = 0, pre_dlss_color_pool_h = 0;
    std::array<float, 4> sample_wheel_mask(SDL_GPUGraphicsPipeline* pipeline, const SDL_GPUDepthStencilTargetInfo& depth,
        const SDL_Rect& bounds, const SDL_Rect& clip, const void* constants, Uint32 uniform_bytes,
        unsigned vertex_offset, unsigned count, unsigned wheel_id, float delta, unsigned x, unsigned y);
    SDL_GPUSampler* point_sampler();
    SceneFilter percentile, adapt, exposure_output;
    SDL_GPUTexture* previous_exposure = nullptr;
    SDL_GPUGraphicsPipeline* copy_pipeline = nullptr;
    SDL_GPUBuffer* histogram = nullptr;
    SDL_GPUComputePipeline* clear_histogram = nullptr;
    SDL_GPUComputePipeline* build_histogram = nullptr;
    Uint64 exposure_update = 0;
    bool exposure_cut_pending = false;
    bool use_exposure;
    void meter_scene(SDL_GPUTexture* source, unsigned width, unsigned height, bool extended_srgb);
    bool use_fxaa, use_tonemap, use_cas, use_bloom, use_motion_blur, use_dof;
    int last_verified_filters = -1, last_anisotropic_sample = -1;
    bool verified_race_anisotropy = false;
    SDL_GPUTexture* filter_scene(SDL_GPUTexture* source, unsigned width, unsigned height, std::ostream& log,
                                 const sgt::host::RtDynamicMesh* replay_mesh = nullptr);
    SDL_GPUTexture* apply_depth_of_field(SDL_GPUTexture* input, SDL_GPUTexture* depth,
                                         const std::array<float, 4>& depth_proj,
                                         const std::array<float, 4>& jitter_uv,
                                         const DofState& dof,
                                         unsigned width, unsigned height,
                                         SDL_GPUTexture* out_target);
    SDL_GPUTexture* apply_fidelityfx_ssr(SDL_GPUTexture* input, SDL_GPUTexture* source, SDL_GPUTexture* depth,
                                         const std::array<float, 4>& depth_proj,
                                         unsigned ssr_w, unsigned ssr_h, unsigned out_w, unsigned out_h,
                                         SDL_GPUTexture* out_target,
                                         bool parked, bool ssr_pbr_ready, bool resolve_baseline,
                                         bool has_scene_velocity, const std::array<float, 4>& mirror_rect,
                                         std::ostream& log,
                                         const sgt::host::ScreenSpaceReflections::PassCheckpoint& checkpoint = {});
    SDL_GPUTexture* preview_cube(Cpu& cpu, const TextureUnit& unit, bool periodic = false, bool* refreshed = nullptr, bool* is_rendered_cube = nullptr);
    std::map<std::array<uint32_t, 3>, SDL_GPUSampler*> texture_samplers;
    std::array<const decltype(texture_samplers)::value_type*, 256> recent_samplers{};
    std::array<uint32_t, 7> mesh_pipeline_key{};
    std::array<uint64_t, 12> profile_pipeline_break_bits{};
    std::array<uint64_t, 8> profile_pass_end_reasons{};
    uint8_t next_pass_end_reason = 7;
    SDL_GPUTexture* feedback_snapshot_target = nullptr;
    std::vector<SDL_Rect> feedback_dirty_rects;
    uint64_t profile_feedback_copies = 0, profile_feedback_reuses = 0;
    std::map<std::string, uint64_t> profile_nontable_shaders;
    bool automatic_controller_prompts = true, prompt_reported = false;
    sgt::host::PromptStyle sprite_prompt_style = sgt::host::PromptStyle::keyboard;
    unsigned prompt_asset_id = 0;
    struct PromptImage { SDL_Texture* owner{}; SDL_GPUTexture* gpu{}; };
    std::map<std::tuple<sgt::host::PromptStyle, unsigned, bool, bool>, PromptImage> prompt_images;
    std::map<uint32_t, unsigned> prompt_offsets;
    std::atomic<float> active_camera_aspect{4.f / 3.f};
    std::atomic<bool> active_speedometer_mph{false};
    bool high_quality_fonts = false;
    std::map<uint32_t, unsigned> glyph_offsets;
    bool greek_language = false;
    bool sprite_offsets_refreshed = false;
    std::map<uint32_t, unsigned> hd_sprite_offsets;
    uint32_t hd_sprite_offsets_gen = 1;
    struct GreekFontAtlas
    {
        uint32_t width = 0, height = 0;
        std::vector<uint8_t> bgra;
        SDL_GPUTexture* gpu = nullptr;
    };
    std::map<uint32_t, GreekFontAtlas> greek_font_atlases;
    std::map<uint32_t, GreekFontAtlas> custom_sprite_textures;
    void refresh_sprite_offsets(Cpu& cpu);
    SDL_GPUTexture* upload_bgra_texture(const uint8_t* bgra, unsigned width, unsigned height);
    std::vector<uint32_t> ui_pixels(const SampledTexture& image, unsigned width, unsigned height, unsigned format);
    SDL_GPUTexture* rasterized_glyph(SampledTexture& image, unsigned width, unsigned height, unsigned format);
    SDL_GPUTexture* hd_sprite_texture(SampledTexture& image, unsigned id, unsigned width, unsigned height, unsigned format);
    SDL_GPUTexture* prompt_texture(unsigned id);
    SDL_GPUTexture* upload_guest_texture(Cpu& cpu, const TextureUnit& unit, bool glyph = false, sgt::host::HdPbrMaps* out_hd_pbr = nullptr);
    bool logged_textured_draw = false;
    bool verified_linear_texture = false;
    void draw_textured_vertices(Cpu& cpu, std::ostream& log, const PackedSpan* direct = nullptr);
    SDL_GPUSampler* screen_sampler = nullptr;
    bool logged_screen_draw = false, logged_scene_extent = false;
    int logged_ui_filter = -1;
    SDL_GPUTexture* last_cleared_color = nullptr;
    uint32_t last_color_value = 0;
    void verify_target_color(SDL_GPUTexture* texture, int width, int height, uint32_t expected);
    std::vector<uint32_t> read_target(SDL_GPUTexture* texture, int width, int height, bool physical_bgra = false, unsigned words_per_pixel = 1, unsigned x = 0, unsigned y = 0);
    void draw_quad_strip(Cpu& cpu, std::ostream& log);
    void create_screen_pipeline(bool replay_depth = false);
    std::array<std::array<uint32_t, 4>, 136> vertex_program{};
    std::array<std::array<uint32_t, 4>, 192> vertex_constants{};
    uint32_t program_load = 0, constant_load = 0, program_start = 0, transform_mode = 0;
    bool context_write = false;
    struct CombinerStage
    {
        uint32_t rgb_inputs = 0, alpha_inputs = 0, rgb_outputs = 0, alpha_outputs = 0;
        uint32_t factor0 = 0, factor1 = 0;
    };
    struct MaterialProgram
    {
        struct Stage { uint32_t rgb_inputs, alpha_inputs, rgb_outputs, alpha_outputs; };
        std::array<Stage, 8> stages;
        uint32_t control, texture_stages, flags;
    };
    MaterialProgram material_program(bool fixed, bool points) const;
    struct MaterialState
    {
        bool squared_color{}, diffuse{}, vertex_alpha{}, modulate{}, texture_rgb{};
        bool texture_rgb_modulated_alpha{}, four_tap{}, preview_color{}, negative_filter{};
        bool print_filter{}, emboss_filter{}, edge_filter{}, glare_sum{}, glare_extract{};
        bool point_sprite{}, double_rgb{}, constant_alpha{}, texture_rgba{}, add_primary_texture{};
        bool single_add{}, interpolate_texture{}, single{}, repeat_diffuse{}, texture_then_diffuse{};
        bool blend_first{}, blend_second{}, add_secondary_alpha{}, projector_detail{};
        bool dual_projector_detail{}, dual_projector{}, projector_only{}, projector{};
        bool pair_then_primary{}, reflection_pair{}, mix_raw_base{}, cube_before_base{};
        bool textured_three_reflections{}, textured_three_planar{}, detail_reflections{};
        bool single_cube{}, triple_cube{}, planar_pair{}, reflection_only{}, decal{};
        bool detail_then_primary{}, detail_modulate{}, double_detail{}, mix_modulated_base{};
        bool blended_base_cube{}, two_texture_blend{}, texture_mix{}, pair_before_texture{};
        bool planar_pair_before_texture{}, reflected_base{}, repeated_primary{};
        bool late_reflection_pair{}, biased_base{}, added_base{}, squared_reflection_base{};
        bool reflections_then_primary{}, unlit_reflection_base{}, reflective_texture{}, cube_primary_cube{};
        bool masked_highlight_alpha{}, masked_texture{}, additive_base{}, skip_unused_t1{};
        bool single_reflection{}, planar_detail{}, reflection_before_texture{};
        bool reflection_then_texture{}, planar_detail_reflections{}, planar_masked_plain{};
        bool planar_masked_texture{}, planar_blended_base{}, planar_reflections{};
        bool three_planar{}, reflection_texture_reflection{}, reflections{};
        struct TextureSlots
        {
            unsigned first_reflection{}, base_unit{}, detail_unit{}, second_uv{};
            std::array<unsigned, 4> matrix_units{}, texgen_modes{}, texgen_units{}, reflection_units{};
        } slots;
        std::array<float, 4> fragment_modes{};
        std::array<std::array<float, 4>, 2> fragment_blend{};
        unsigned shader_index{}, sampler_count{};
        const char* shader_name{};
        bool is_textured{}, is_reflections{};
        void decode(const MaterialProgram&);
    };
    struct MaterialEntry { MaterialProgram program{}; MaterialState state{}; };
    std::vector<MaterialEntry> material_programs = std::vector<MaterialEntry>(128);
    const MaterialState* current_material = nullptr;
    bool material_dirty = true, material_fixed = false, material_points = false;
    uint32_t profile_material_decodes = 0, profile_material_reuses = 0, profile_material_rebinds = 0;
    void set_combiner_word(uint32_t& current, uint32_t value);
    std::array<CombinerStage, 8> combiners{};
    uint32_t combiner_control = 0, final_abcd = 0, final_efg = 0;
    std::array<uint32_t, 2> final_factors{};
    uint32_t fog_color = 0, fog_mode = 0x800, fog_coordinate = 0;
    bool fog_enabled = false;
    std::array<float, 3> fog_parameters{};
    std::array<float, 4> fog_plane{};
    std::array<float, 6> specular_parameters{};
    std::array<float, 3> scene_ambient{};
    std::array<float, 4> material_emission_alpha{};
    uint32_t shader_stages = 0, shader_inputs = 0, dot_mapping = 0;
    void set_vertex_format(unsigned slot, uint32_t value);
    bool apply_render_state(Cpu&, uint32_t method, uint32_t value);
    void set_texture_register(Cpu& cpu, uint32_t method, uint32_t value, bool resolve_target = true);
    void resolve_texture_target(TextureUnit& unit);
    std::map<std::array<uint32_t, 3>, SDL_GPUTexture*> offscreen_surfaces;
    uint32_t push_base = 0, push_bytes = 0;
    static constexpr uint32_t push_capacity = 2u << 20; // Title's D3D_SetPushBufferSize request.
    uint32_t get = 0;
    uint32_t pattern_color = 0, semaphore_offset = 0;
    SDL_Rect surface_clip{}, window_clip{}, mirror_view{}, frame_mirror_view{};
    const unsigned mirror_scale;
    const bool check_mirror = SDL_getenv("SGT_VERIFY_MIRROR") != nullptr;
    bool mirror_active = false;
    SDL_GPUTexture* mirror_color = nullptr;
    SDL_GPUTexture* mirror_depth = nullptr;
    SDL_GPUTexture* mirror_destination = nullptr;
    SDL_GPUTexture* mirror_destination_depth = nullptr;
    bool mirror_drew = false, verified_mirror_resolve = false;
    SDL_GPUGraphicsPipeline* mirror_resolve = nullptr;
    SDL_GPUSampler* mirror_point = nullptr;
    SDL_GPUTextureFormat mirror_color_format{}, mirror_depth_format{};
    unsigned mirror_width = 0, mirror_height = 0;
    void begin_mirror(uint32_t mask);
    void finish_mirror();
    bool logged_mirror_view = false, verified_mirror_pixels = false;
    SDL_GPUTexture* mirror_cleared_surface = nullptr;
    uint32_t mirror_clear_rgb = 0;
    unsigned mirror_guest_draws = 0, mirror_scaled_draws = 0;
    SDL_Rect clear_rect{};
    uint32_t clear_color = 0, clear_zstencil = 0;
    bool logged_clear = false;
    void clear_surface(Cpu& cpu, uint32_t mask, std::ostream& log);
    std::array<float, 4> viewport_offset{}, viewport_scale{};
    std::array<float, 3> eye_vector{};
    std::array<float, 4> eye_position{0, 0, 0, 1};
    bool infinite_texgen_viewer = false;
    std::array<float, 2> depth_clip{};
    bool perspective_depth = false, perspective_texture = false;
    float line_width = 1.0f;
    std::array<float, 8> point_parameters{};
    bool point_attenuation = false, point_smoothing = false;
    float point_size = 1.0f;
    uint16_t sample_mask = 0xffff;
    SDL_GPUTransferBuffer* surface_download = nullptr;
    unsigned surface_download_size = 0;
    bool verified_surface_download = false;
    struct PendingSwizzledDownload
    {
        uint32_t address = 0, bytes = 0, offset = 0, descriptor = 0;
        unsigned width = 0, height = 0;
        SDL_GPUTexture* texture = nullptr;
        uint8_t* host_ptr = nullptr;
    };
    std::vector<PendingSwizzledDownload> pending_swizzled_downloads;
    void download_swizzled_texture(Cpu&, SDL_GPUTexture* texture, uint32_t address, unsigned width, unsigned height, std::ostream* log);
    void download_swizzled_surface(Cpu&, std::ostream&);
    SDL_GPUTexture* find_pending_swizzled_texture(uint32_t offset, uint32_t format, unsigned levels) const;
    void bind_surface(Cpu& cpu, uint32_t address, bool depth, std::ostream& log);
    bool logged_viewport = false;
public:
    enum class SubmitPurpose : Uint32 { general, semaphore, surface_readback, visibility, target_readback };
    std::shared_ptr<SharedFence> submit_draws(bool acquire_fence = false, SubmitPurpose purpose = SubmitPurpose::general);
    bool handle_swizzled_fault(Cpu& cpu, uint32_t address, std::ostream* log = nullptr);
    bool handle_write_fault(uint32_t address);
    void prepare_guest_memory(Cpu& cpu, uint32_t address, uint32_t bytes, bool write, std::ostream* log = nullptr);
    void discard_guest_memory(uint32_t address, uint32_t bytes);
    void cancel_draws();
    void observe_logo_draw(Cpu& cpu);
    void observe_menu_draw(Cpu& cpu);
    void entered_showroom() { showroom_ao_probe = true; }
    void observe_owned_career_hub(const char* prefix) { career_hub_capture = prefix; }
    void entered_my_garage(const char* capture_prefix)
    {
        garage_capture = capture_prefix;
        contact_apply.verified = verified_contact_bypass = false;
        awaiting_garage_probe = showroom_ao_probe = verified_parked_ao = false;
    }
    void observe_new_movie() { verified_movie_frame = pending_movie_frame = false; }
    void observe_ending_ramp() { ending_ramp_pending = true; }
    void observe_result_row(bool local = false) { pending_result_frame = !verified_result_frame; local_result_frame = local; }
    void set_scene_viewport(Cpu& cpu, std::ostream& log);
    void observe_course_draw(Cpu& cpu);
    void reserve_push_buffer(Cpu& cpu, XboxVirtualMemory& memory);
    void reset_course_paint() { paint_strips.clear(); }
    void begin_indexed_material(Cpu& cpu, bool car, const XboxCarMesh& mesh);
    void set_active_car_context(uint32_t stack, uint32_t thread, const XboxCarMesh& mesh)
    {
        active_car_stack = stack;
        active_car_thread = thread;
        active_car_mesh = mesh;
    }
    void clear_active_car_context()
    {
        active_car_stack = 0;
        active_car_thread = 0;
        active_car_mesh = {};
    }
    void set_active_car_mesh(const XboxCarMesh& mesh)
    {
        active_car_mesh = mesh;
    }
    void begin_car_effect(const Cpu& cpu, uint32_t caller, uint32_t source)
    {
        active_effect = (uint64_t(caller) << 32) | source;
        effect_stack = cpu.r[4];
        effect_thread = cpu.fs_base;
    }
    void finish_car_effect(const Cpu& cpu)
    {
        if (active_effect && cpu.eip == (active_effect >> 32) &&
            cpu.fs_base == effect_thread && cpu.r[4] > effect_stack)
            active_effect = 0;
    }
    uint64_t car_effect_key(const Cpu& cpu) const
    {
        if (active_effect && cpu.fs_base == effect_thread && cpu.r[4] <= effect_stack)
            return active_effect;
        if (deferred_effect && cpu.fs_base == deferred_motion_thread && cpu.r[4] <= deferred_motion_stack)
            return deferred_effect;
        return 0;
    }
    void record_deferred_car_mesh(const Cpu& cpu, uint32_t slot, uint32_t material)
    {
        if (slot == 0) deferred_car_meshes = {};
        if (slot >= deferred_car_meshes.size()) return;
        const bool in_car = active_car_stack && cpu.fs_base == active_car_thread && cpu.r[4] < active_car_stack;
        auto& entry = deferred_car_meshes[slot];
        if (const auto effect = car_effect_key(cpu))
            entry = {false, material, {}, effect};
        else
            entry = in_car ? DeferredCarMesh{true, material, active_car_mesh} : DeferredCarMesh{};
    }
    void begin_deferred_car_material(const Cpu& cpu, uint32_t slot, uint32_t material)
    {
        end_deferred_car_material();
        if (slot >= deferred_car_meshes.size()) return;
        auto& entry = deferred_car_meshes[slot];
        if ((entry.active || entry.effect) && entry.material == material)
        {
            deferred_motion_stack = cpu.r[4];
            deferred_motion_thread = cpu.fs_base;
            deferred_effect = entry.effect;
            deferred_motion_material = entry.active ? material : 0;
            deferred_motion_mesh = entry.mesh;
        }
        entry = {};
    }
    void end_deferred_car_material()
    {
        deferred_effect = 0;
        deferred_motion_stack = 0;
        deferred_motion_thread = 0;
        deferred_motion_material = 0;
        deferred_motion_mesh = {};
    }
    bool factory_paints_enabled() const
    {
        return use_factory_paints;
    }
    sgt::host::ResolvedPaint resolve_custom_car_paint(const Cpu& cpu, uint32_t material) const
    {
        if (!paint_studio || !paint_studio->enabled() || !material)
        {
            return {};
        }
        if ((cpu.rd8(material + 0xe0u) & 1u) == 0u)
        {
            return {};
        }
        bool is_car = false;
        XboxCarMesh mesh{};
        if (deferred_motion_stack && cpu.fs_base == deferred_motion_thread && deferred_motion_material == material)
        {
            is_car = true;
            mesh = deferred_motion_mesh;
        }
        else if (active_car_stack && cpu.fs_base == active_car_thread && cpu.r[4] < active_car_stack)
        {
            is_car = true;
            mesh = active_car_mesh;
        }
        if (!is_car || mesh.rotating_wheel() || mesh.corner != UINT32_MAX)
        {
            return {};
        }
        const uint32_t scene_id = cpu.rd32(0x51fc60u);
        const uint32_t race_model_id = (scene_id >= 3u && mesh.owner < 16u) ? cpu.rd32(0x523338u + mesh.owner * 4u) : 0xffffu;
        return paint_studio->resolve_paint_for_draw(scene_id, mesh.owner, race_model_id);
    }
    uint32_t read_completion(Cpu& cpu, std::ostream& log);
    void retire_visibility(Cpu&, std::ostream&, bool wait);
    void record_busy_visibility() { if (profile_end_ms) ++profile_busy_reports; }
    // True when the material's draws were recorded and the title's own path can be skipped.
    bool reuse_car_material(Cpu& cpu, uint32_t material, std::ostream& log);
    void finish_car_material(Cpu& cpu, bool returned, std::ostream& log);
    uint32_t set_vertex_streams(Cpu&);
    uint32_t write_surface_bindings(Cpu&);
    uint32_t bind_texture(Cpu&, std::ostream&);
    uint32_t write_fence(Cpu&, std::ostream&);
    uint32_t begin_fence(Cpu&, std::ostream&);
    uint32_t write_texture_states(Cpu&);
    uint32_t write_texture_matrices(Cpu&);
    uint32_t set_material_blend(Cpu&, std::ostream&);
    uint32_t set_simple_render_state(Cpu&, std::ostream&);
    bool try_simple_render_state(Cpu& cpu, uint32_t packet, uint32_t value);
    bool try_color_write_mask(Cpu& cpu, uint32_t value);
    bool can_fast_simple_states(const Cpu& cpu, unsigned count) const;
    uint32_t draw_vertices(Cpu&, std::ostream&);
    uint32_t draw_user_vertices(Cpu&, std::ostream&);
    uint32_t end_primitive(Cpu&, std::ostream&);
    uint32_t draw_indexed_vertices(Cpu& cpu, std::ostream& log);
    void consume_texture_factor(Cpu&, std::ostream&, uint32_t ring, uint32_t factor);
    void consume_texture_coordinates(Cpu&, std::ostream&, uint32_t stage, bool generated, uint32_t generator, uint32_t ring);
    __forceinline void consume_commands_inline(Cpu& cpu, std::ostream& log)
    {
        if (get)
        {
            uint32_t put;
            std::memcpy(&put, cpu.mem + 0x214f90, sizeof(put));
            if (get != put) process_commands(cpu, log, put);
        }
    }
    void poll_semaphores(Cpu& cpu, std::ostream& log)
    {
        if (!pending_semaphores.empty() || !pending_visibility_reports.empty())
        {
            if (pending_draw_count == last_pending_draw_count)
            {
                if (++pending_idle_polls >= 512)
                {
                    pending_idle_polls = 0;
                    submit_draws(true, SubmitPurpose::semaphore);
                }
            }
            else
            {
                last_pending_draw_count = pending_draw_count;
                pending_idle_polls = 0;
            }
        }
        if ((!visibility_reports.empty() || !semaphore_releases.empty()) && (++semaphore_poll & 63) == 0)
            retire_semaphores(cpu, log, false);
    }
    void consume_commands(Cpu& cpu, std::ostream& log)
    {
        if ((!visibility_reports.empty() || !semaphore_releases.empty()) && (++semaphore_poll & 63) == 0)
            retire_semaphores(cpu, log, false);
        consume_commands_inline(cpu, log);
    }
    void request_race_capture();
    bool flip_wait_pending() const { return pending_flip_interval != 0; }
    unsigned refresh_hz() const { return display_refresh_hz; }
    unsigned take_flip_interval()
    {
        const unsigned interval = pending_flip_interval;
        pending_flip_interval = 0;
        return interval;
    }
    void begin_race_profile();
    void profile_starting_grid(std::ostream& log) { profiling_grid = true; frame_stats.begin_cpu_profile(log, true); }
    void record_material_copy() { if (profile_end_ms) ++profile_material_copies; }
    void record_material_stage() { if (profile_end_ms) ++profile_material_stages; }
    void record_material_draw() { if (profile_end_ms) ++profile_material_draws; }
    void record_fixed_declaration() { if (profile_end_ms) ++profile_fixed_declarations; }
    void record_surface_depth() { if (profile_end_ms) ++profile_surface_depth; }
    void record_multisample_target() { if (profile_end_ms) ++profile_multisample_targets; }
    void record_target_viewport() { if (profile_end_ms) ++profile_target_viewports; }
    void record_surface_resources() { if (profile_end_ms) ++profile_surface_resources; }
    void record_mesh_selection() { if (profile_end_ms) ++profile_mesh_selections; }
    void record_mesh_pass_request(bool second_pass) { if (profile_end_ms) ++profile_mesh_pass_requests[second_pass]; }
    void record_cull_packet() { if (profile_end_ms) ++profile_cull_packets; }
    void record_light_bank_scan() { if (profile_end_ms) ++profile_light_bank_scans; }
    void record_specular_packet(bool back) { if (profile_end_ms) ++profile_specular_packets[back]; }
    void record_light_control(uint32_t entry, uint32_t next)
    {
        if (profile_end_ms)
        {
            profile_light_control_entries += entry == 0x20fa40;
            profile_color_material_requests += next == 0x20e930;
        }
    }
    // Fast callback into the host loop's submit_indexed_material lambda, avoiding
    // a bounce back through run_fast_batch_body on every mesh record draw.
    void (*on_indexed_material)(void*) = nullptr;
    void* on_indexed_material_ctx = nullptr;
    bool shadows_enabled() const { return use_shadows; }
    bool is_checking_geometry() const { return check_geometry; }
    bool is_fragmented_strip() const { return fragmented_strip; }
    void set_shader_stages_direct(uint32_t value) { set_combiner_word(shader_stages, value); }
    void set_fog_disabled_direct(bool update_final, uint32_t new_final_abcd)
    {
        fog_enabled = false;
        if (update_final)
        {
            set_combiner_word(final_abcd, new_final_abcd);
            set_combiner_word(final_efg, 0x1c80);
        }
    }
    void set_fog_enabled_direct(uint32_t coord, uint32_t mode, float p0, float p1, float p2,
                                bool update_final, uint32_t new_final_abcd)
    {
        fog_coordinate = coord;
        fog_enabled = true;
        fog_mode = mode;
        fog_parameters = {p0, p1, p2};
        if (update_final)
        {
            set_combiner_word(final_abcd, new_final_abcd);
            set_combiner_word(final_efg, 0x1c80);
        }
    }
    void set_vertex_shader_defaults(uint32_t flags)
    {
        if (!(flags & 0x400)) vertex_attributes[3] = {1.f, 1.f, 1.f, 1.f};
        if (!(flags & 0x800)) vertex_attributes[4] = {0.f, 0.f, 0.f, 0.f};
        if (!(flags & 0x1000)) vertex_attributes[7] = {1.f, 1.f, 1.f, 1.f};
        if (!(flags & 0x2000)) vertex_attributes[8] = {0.f, 0.f, 0.f, 0.f};
    }
    void set_fixed_transforms_direct(const float* mv_transposed, const float* inv12, const float* comp_transposed)
    {
        std::memcpy(model_view[0].data(), mv_transposed, 64);
        if (inv12) std::memcpy(inverse_model_view[0].data(), inv12, 48);
        std::memcpy(composite_matrix.data(), comp_transposed, 64);
        if (profile_end_ms)
        {
            profile_transform_products += 2;
            profile_transform_packets += 2;
            profile_matrix_uploads += inv12 ? 3 : 2;
            if (inv12) ++profile_inverse_transforms;
        }
    }
    void set_lighting_off_direct(bool specular_on)
    {
        lighting = false;
        specular = specular_on;
        light_control = 0x20001;
        if (profile_end_ms) ++profile_light_control_entries;
    }
    void set_specular_parameters_direct(const std::array<float, 6>& params)
    {
        specular_parameters = params;
        if (profile_end_ms) ++profile_specular_packets[0];
    }
    void set_cull_mode_direct(bool enabled, uint32_t face)
    {
        cull_enabled = enabled;
        if (enabled)
            cull_face = face == 0x404 ? SDL_GPU_CULLMODE_FRONT : SDL_GPU_CULLMODE_BACK;
        rasterizer.cull_mode = cull_enabled ? cull_face : SDL_GPU_CULLMODE_NONE;
        if (profile_end_ms) ++profile_cull_packets;
    }
    void set_texture_factor_direct(uint32_t factor)
    {
        for (auto& stage : combiners)
        {
            set_combiner_word(stage.factor0, factor);
            stage.factor1 = factor;
        }
        if (profile_end_ms) ++profile_factor_packets;
    }
    void set_texture_state_direct(unsigned stage, uint32_t address, uint32_t control, uint32_t filter)
    {
        auto& unit = texture_units[stage];
        unit.address_mode = address;
        unit.control = control;
        unit.filter = filter;
        if (unit.texture || ((control & (1u << 30)) && unit.pitch && unit.width && unit.height))
            resolve_texture_target(unit);
        if (profile_end_ms) ++profile_sampler_packets;
    }
    void set_texture_matrix_direct(unsigned stage, bool enabled, const float* matrix)
    {
        auto& unit = texture_units[stage];
        if (enabled)
        {
            std::memcpy(unit.matrix.data(), matrix, sizeof(unit.matrix));
            if (profile_end_ms) ++profile_texture_matrices;
        }
        unit.matrix_enabled = enabled;
        if (profile_end_ms) ++profile_texture_stages;
    }
    void set_front_material_direct(uint32_t new_light_control, bool lighting_on, bool specular_on,
                                   uint32_t new_color_material, const std::array<float, 3>& new_ambient,
                                   const std::array<float, 4>& new_emission_alpha)
    {
        light_control = new_light_control;
        lighting = lighting_on;
        specular = specular_on;
        color_material = new_color_material;
        scene_ambient = new_ambient;
        material_emission_alpha = new_emission_alpha;
        if (profile_end_ms)
        {
            ++profile_light_control_entries;
            ++profile_color_material_requests;
            ++profile_front_material_packets;
        }
    }
    void set_light_mask_direct(uint32_t mask)
    {
        shader_lights_dirty |= light_mask != mask;
        light_mask = mask;
        if (profile_end_ms) ++profile_light_bank_scans;
    }
    void set_light_bank_fields_direct(unsigned bank, unsigned start_field, const float* data, unsigned count)
    {
        auto& light = light_parameters[bank];
        const auto bytes = count * sizeof(float);
        if (!shader_lights_dirty && ((light_mask >> (2 * bank)) & 3))
            shader_lights_dirty = std::memcmp(light.data() + start_field, data, bytes) != 0;
        std::memcpy(light.data() + start_field, data, bytes);
    }
    struct CombinerCacheKey
    {
        std::array<uint32_t, 45> words{};
        bool operator==(const CombinerCacheKey& o) const { return words == o.words; }
    };
    struct CombinerCacheEntry
    {
        bool valid = false;
        CombinerCacheKey key{};
        std::array<uint32_t, 8> rgb_in{}, alpha_in{}, rgb_out{}, alpha_out{};
        uint32_t out_combiner_control = 0;
        uint32_t out_final_abcd = 0, out_final_efg = 0;
        bool touched_final = false;
        uint32_t out_dev_flags = 0;
        uint32_t out_dirty_or = 0;
        uint32_t out_dirty_clear = 0;
    };
    std::array<CombinerCacheEntry, 256> combiner_cache{};
    bool pending_combiner_capture = false;
    unsigned pending_combiner_slot = 0;
    CombinerCacheKey pending_combiner_key{};
    uint32_t pending_combiner_in_dirty = 0;
    uint32_t pending_combiner_prev_abcd = 0, pending_combiner_prev_efg = 0;
    bool apply_combiner_cache(unsigned slot, const CombinerCacheKey& key, uint32_t& dev_flags, uint32_t& dirty);
    void begin_combiner_capture(unsigned slot, const CombinerCacheKey& key, uint32_t in_dirty);
    void finish_combiner_capture(uint32_t out_dev_flags, uint32_t out_dirty);
    void record_light_color_call() { if (profile_end_ms) ++profile_light_color_calls; }
    void record_inverse_transform() { if (profile_end_ms) ++profile_inverse_transforms; }
    void record_transform(bool product)
    {
        if (profile_end_ms) ++(product ? profile_transform_products : profile_transform_packets);
    }
    explicit XboxGraphics(SDL_Renderer* host);
    bool prev_use_mirror = true;
    void release_enhanced_resources();
    XboxInterpolationState interp{};
    float interp_blur_scale = 1.0f;
    bool interp_recording_active() const { return (interp.enabled || interp.photo_recording_frame) && interp.scene_active && !interp.replaying && interp.current != nullptr; }
    bool is_interp_active() const { return !interp.photo_active && interp.enabled && interp.scene_active && !interp.ready.empty(); }
    bool is_photo_active() const { return interp.photo_active; }
    bool is_photo_rerender_in_flight() const { return interp.photo_active && interp.photo_rerender_in_flight; }
    void note_photo_guest_camera_applied() { interp.photo_guest_cam_applied = true; }
    bool is_guest_surface_recordable(SDL_GPUTexture* target) const;
    void update_interpolation_policy(bool from_main_thread, std::ostream* log = nullptr);
    void begin_interp_recording();
    void populate_interp_frame_metadata(XboxFrameRecording& rec, SDL_GPUTexture* present_surface);
    bool interp_recording_writes_target(const XboxFrameRecording& rec, SDL_GPUTexture* target) const;
    SDL_GPUTexture* materialize_interp_surface(SDL_GPUTexture* guest_target, bool prefer_filtered, unsigned width, unsigned height, std::ostream& log);
    void finish_interp_recording(SDL_GPUTexture* present_surface, std::ostream& log, bool keep_active);
    void defer_or_release_texture(SDL_GPUTexture* texture);
    void flush_deferred_textures(bool force);
    void invalidate_interpolation();
    void release_interpolation_resources();
    void note_guest_vblank(uint64_t now_ns, uint64_t period_ns);
    uint64_t next_interp_present_ns() const;
    void poll_interpolation(std::ostream& log, bool idle_wait = false);
    void sleep_until_ns(uint64_t target_ns);
    SDL_GPUTexture* replay_target_for(SDL_GPUTexture* guest_tex, bool is_depth, SDL_GPUTextureFormat fmt, unsigned w, unsigned h, unsigned scale);
    void ensure_interp_display_surface(SDL_GPUTexture* guest_present);
    void ensure_interp_depth_surface(SDL_GPUTexture* guest_depth);
    void replay_recording(XboxFrameRecording& rec, float t, std::ostream& log, XboxInterpSnapshotRequest* snapshot = nullptr);
    void present_interp_display(bool blank, std::ostream& log);
    void record_interp_clear(const XboxInterpClearOp& op);
    void record_interp_mirror_begin(const XboxInterpMirrorBeginOp& op);
    void record_interp_mirror_end(const XboxInterpMirrorEndOp& op);
    void record_interp_filter(const XboxInterpFilterOp& op);
    void record_interp_quad_strip(const XboxInterpQuadStripOp& op, const void* quads_data, uint32_t quad_count);

    sgt::host::PhotoMode* photo_mode = nullptr;
    sgt::host::PaintStudio* paint_studio = nullptr;
    XboxAudio* photo_audio = nullptr;
    const std::atomic_bool* quit_flag = nullptr;
    void begin_photo_mode_session(Cpu& cpu, std::unique_ptr<XboxFrameRecording> rec, std::ostream& log);
    void drive_photo_mode_loop(Cpu& cpu, std::ostream& log, bool present_immediately);
    void end_photo_mode_session(Cpu* cpu);
    void apply_photo_guest_hook(Cpu& cpu);
    void present_photo_display(bool capture_clean_photo, std::ostream& log);

    XboxQol* qol = nullptr;
    bool draw_unused_catalog_name = false;
    std::string backup_hint;
    ~XboxGraphics();
    uint32_t finish_surface_lock(Cpu& cpu);
    uint32_t lock_vertex_buffer(Cpu& cpu);
    uint32_t wait_for_idle(Cpu& cpu, std::ostream& log);
    uint32_t kick_off(Cpu& cpu, std::ostream& log);
    uint32_t configure_tile(Cpu& cpu, std::ostream& log);
    uint32_t create_device(Cpu& cpu, std::ostream& log);
    void blank_scanout(bool blank);
    void check_local_grid(unsigned players) { local_grid_players = players; }
    void set_display_mode(uint32_t mode, uint32_t format, uint32_t pitch, uint32_t address);
    float camera_aspect() const { return active_camera_aspect.load(std::memory_order_relaxed); }
    bool speedometer_mph() const { return active_speedometer_mph.load(std::memory_order_relaxed); }
    XboxVirtualMemory* memory() const { return guest_memory; }
    void set_greek_language(bool enabled) { greek_language = enabled; }
    bool is_greek_language() const { return greek_language; }
    void register_greek_font_atlas(uint32_t dma_offset, uint32_t width, uint32_t height, std::vector<uint8_t> bgra);
    void register_custom_sprite_texture(uint32_t dma_offset, uint32_t width, uint32_t height, std::vector<uint8_t> bgra);
};
