// Xbox GPU core device lifecycle, display/HDR presentation, render targets,
// surface clearing, swizzled readbacks, and write-barrier tracking.
#include "render/xbox_graphics.h"
#include "render/xbox_graphics_internal.h"
#include "render/dlss.h"
#include "render/xbox_shaders.h"
#include "qol/photo_mode.h"
#include "qol/factory_paints.h"
#include "qol/xbox_qol.h"
#include "render/road_markings.h"
#include "render/controller_icons.h"
#include "app/frame_capture.h"
#include "xbox/runtime.h"
#include "xbox/memory.h"
#include "x86_ops.h"
#ifdef _WIN32
#include <intrin.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif
#include <DirectXPackedVector.h>
#include <algorithm>
#include <exception>
#include <fstream>
#include <memory>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>

using namespace sgt::render::detail;

namespace
{
enum class HostPageProt
{
    ReadWrite,
    ReadOnly,
    NoAccess
};

bool protect_host_pages(void* ptr, size_t bytes, HostPageProt prot)
{
    if (!ptr || !bytes) return true;
#ifdef _WIN32
    DWORD flags = PAGE_READWRITE;
    if (prot == HostPageProt::ReadOnly) flags = PAGE_READONLY;
    else if (prot == HostPageProt::NoAccess) flags = PAGE_NOACCESS;
    DWORD old_protect = 0;
    return VirtualProtect(ptr, bytes, flags, &old_protect) != 0;
#else
    const size_t page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    const uintptr_t start = addr & ~(page_size - 1);
    const uintptr_t end = (addr + bytes + page_size - 1) & ~(page_size - 1);
    int flags = PROT_READ | PROT_WRITE;
    if (prot == HostPageProt::ReadOnly) flags = PROT_READ;
    else if (prot == HostPageProt::NoAccess) flags = PROT_NONE;
    return mprotect(reinterpret_cast<void*>(start), end - start, flags) == 0;
#endif
}

constexpr SDL_Rect garage_car_region{160, 145, 390, 165};
} // namespace

bool XboxGraphics::apply_combiner_cache(unsigned slot, const CombinerCacheKey& key, uint32_t& dev_flags, uint32_t& dirty)
{
    const auto& e = combiner_cache[slot];
    if (!e.valid || !(e.key == key)) return false;
    for (unsigned s = 0; s < 8; ++s)
    {
        set_combiner_word(combiners[s].rgb_inputs, e.rgb_in[s]);
        set_combiner_word(combiners[s].alpha_inputs, e.alpha_in[s]);
        set_combiner_word(combiners[s].rgb_outputs, e.rgb_out[s]);
        set_combiner_word(combiners[s].alpha_outputs, e.alpha_out[s]);
    }
    set_combiner_word(combiner_control, e.out_combiner_control);
    if (e.touched_final)
    {
        set_combiner_word(final_abcd, e.out_final_abcd);
        set_combiner_word(final_efg, e.out_final_efg);
    }
    dev_flags = e.out_dev_flags;
    dirty = (dirty & ~e.out_dirty_clear) | e.out_dirty_or;
    return true;
}

void XboxGraphics::begin_combiner_capture(unsigned slot, const CombinerCacheKey& key, uint32_t in_dirty)
{
    pending_combiner_capture = true;
    pending_combiner_slot = slot;
    pending_combiner_key = key;
    pending_combiner_in_dirty = in_dirty;
    pending_combiner_prev_abcd = final_abcd;
    pending_combiner_prev_efg = final_efg;
}

void XboxGraphics::finish_combiner_capture(uint32_t out_dev_flags, uint32_t out_dirty)
{
    if (!pending_combiner_capture) return;
    pending_combiner_capture = false;
    auto& e = combiner_cache[pending_combiner_slot];
    e.valid = true;
    e.key = pending_combiner_key;
    for (unsigned s = 0; s < 8; ++s)
    {
        e.rgb_in[s] = combiners[s].rgb_inputs;
        e.alpha_in[s] = combiners[s].alpha_inputs;
        e.rgb_out[s] = combiners[s].rgb_outputs;
        e.alpha_out[s] = combiners[s].alpha_outputs;
    }
    e.out_combiner_control = combiner_control;
    e.touched_final = (final_abcd != pending_combiner_prev_abcd) || (final_efg != pending_combiner_prev_efg);
    e.out_final_abcd = final_abcd;
    e.out_final_efg = final_efg;
    e.out_dev_flags = out_dev_flags;
    e.out_dirty_or = out_dirty & ~pending_combiner_in_dirty;
    e.out_dirty_clear = pending_combiner_in_dirty & ~out_dirty;
}

XboxGraphics::XboxGraphics(SDL_Renderer* host)
    : renderer(host), device(SDL_GetGPURendererDevice(host)), frame_stats(host),
      hdr_output(sgt::host::renderer_hdr(host)),
      float_scene(hdr_output || SDL_GPUTextureSupportsFormat(
          device, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTURETYPE_2D,
          SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER)),
      rgba_target_format(float_scene ? SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT : SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM),
      render_scale(sgt::host::renderer_resolution_multiplier(host)),
      anisotropic_filtering(sgt::host::renderer_anisotropic_filtering(host)), use_mirror(sgt::host::renderer_graphics_upgrades(host)),
      use_exposure(sgt::host::renderer_auto_exposure(host)), use_fxaa(sgt::host::renderer_fxaa(host)), use_tonemap(sgt::host::renderer_gt7_tonemapping(host)),
      use_cas(sgt::host::renderer_cas(host)), use_bloom(sgt::host::renderer_bloom(host)), use_motion_blur(sgt::host::renderer_motion_blur(host)), use_dof(sgt::host::renderer_depth_of_field(host)),
      mirror_scale(unsigned(SDL_GetNumberProperty(SDL_GetRendererProperties(host), "sgt.mirror_resolution_multiplier", 1)))
{
    update_hdr_display();
    active_camera_aspect.store(sgt::host::renderer_camera_aspect(host), std::memory_order_relaxed);
    active_speedometer_mph.store(sgt::host::renderer_speedometer_mph(host), std::memory_order_relaxed);
    const auto settings = SDL_GetRendererProperties(host);
    high_quality_fonts = SDL_GetBooleanProperty(settings, "sgt.high_quality_fonts", true);
    use_factory_paints = sgt::host::renderer_factory_paints(host);
    use_ibl = sgt::host::renderer_ibl(host);
    use_per_pixel_lighting = sgt::host::renderer_per_pixel_lighting(host);
    use_hd_textures = sgt::host::renderer_hd_textures(host);
    if (const char* env_hd = SDL_getenv("SGT_HD_TEXTURES"); env_hd && *env_hd)
        use_hd_textures = env_hd[0] != '0';
    hd_texture_pack.initialize();
    temporal_provider = SDL_GetStringProperty(settings, "sgt.upscaler", "off");
    temporal_mode = SDL_GetStringProperty(settings, ("sgt." + temporal_provider + ".mode").c_str(), "quality");
    const auto properties = SDL_GetGPUDeviceProperties(device);
    begin_occlusion = reinterpret_cast<BeginOcclusion>(SDL_GetPointerProperty(properties, "sgt.d3d12.begin_occlusion", nullptr));
    resolve_occlusion = reinterpret_cast<ResolveOcclusion>(SDL_GetPointerProperty(properties, "sgt.d3d12.resolve_occlusion", nullptr));
    if (!resolve_occlusion || SDL_getenv("SGT_REFERENCE_VISIBILITY")) begin_occlusion = nullptr;
    mark_submission = reinterpret_cast<MarkSubmission>(SDL_GetPointerProperty(properties, "sgt.d3d12.mark_submission", nullptr));
    signal_queue = reinterpret_cast<SignalQueue>(SDL_GetPointerProperty(properties, "sgt.d3d12.signal_queue", nullptr));
    share_vertex_uniform = reinterpret_cast<ShareVertexUniform>(SDL_GetPointerProperty(properties, "sgt.d3d12.share_vertex_uniform", nullptr));
    // Only use persistently-mapped draw/static buffers when the GPU supports D3D12_HEAP_TYPE_GPU_UPLOAD (ReBAR).
    // Without it, SGT_CreateMappedDrawBuffer falls back to D3D12_HEAP_TYPE_UPLOAD (system RAM over PCIe),
    // which forces every vertex fetch, index fetch, and draw_table/draw_lights shader read across the PCIe bus.
    const bool has_gpu_upload_heap = SDL_GetBooleanProperty(properties, "sgt.d3d12.gpu_upload_heap", false) &&
        !SDL_getenv("SGT_FORCE_NO_GPU_UPLOAD_HEAP");
    if (has_gpu_upload_heap)
    {
        create_mapped_draw = reinterpret_cast<CreateDrawBuffer>(SDL_GetPointerProperty(properties, "sgt.d3d12.create_draw_buffer", nullptr));
        map_mapped_draw = reinterpret_cast<MapDrawBuffer>(SDL_GetPointerProperty(properties, "sgt.d3d12.map_draw_buffer", nullptr));
    }
    dedicated_vram_mb = sgt::host::d3d12_dedicated_vram_mb();
    low_vram = (dedicated_vram_mb > 0 && dedicated_vram_mb <= 4096) || SDL_getenv("SGT_LOW_VRAM") != nullptr;
    if (low_vram)
    {
        static_packed_capacity = 786432;             // 24 MiB of 32B StaticVertex
        static_expanded_capacity = 16u * 1024u * 1024u; // 16 MiB of packed DrawVertex
        static_ib_capacity = 3u * 1024u * 1024u;     // 6 MiB of uint16_t indices
        sun_cascade_size = 1024;                     // 2048x2048 atlas (16 MB vs 64 MB)
        player_shadow_size = 1024;                   // 1024x1024 (4 MB vs 16 MB)
        point_shadow_size = 768;                     // 2304x1536 atlas (13.5 MB vs 54 MB)
    }
    prev_use_mirror = use_mirror;
    start_pipeline_warmup();
}

void XboxGraphics::request_race_capture()
{
    race_capture = SDL_getenv("SGT_CAPTURE_RACE_PNG");
    hdr_capture = SDL_getenv("SGT_CAPTURE_RACE_HDR_PFM");
    const char* frame = SDL_getenv("SGT_CAPTURE_RACE_FRAME");
    race_capture_frame = frame ? std::max(1, SDL_atoi(frame)) : 1;
}

unsigned XboxGraphics::target_scale(SDL_GPUTexture* target) const
{
    if (target == bound_color_texture) return bound_color_scale;
    const auto it = target_scales.find(target);
    return it == target_scales.end() ? 1 : it->second;
}

void XboxGraphics::cache_color_binding()
{
    if (color_target == bound_color_texture) return;
    bound_color_scale = target_scale(color_target);
    bound_color_texture = color_target;
    bound_color_revision = &texture_revisions[color_target];
}

SDL_Rect XboxGraphics::raster_rect(SDL_Rect guest, SDL_GPUTexture* target) const
{
    if (target && (target == active_dlss_scene_color || target == active_dlss_scene_depth) &&
        active_dlss_guest_w && active_dlss_guest_h && active_dlss_scene_w && active_dlss_scene_h)
    {
        const double sx = double(active_dlss_scene_w) / double(active_dlss_guest_w);
        const double sy = double(active_dlss_scene_h) / double(active_dlss_guest_h);
        const int x0 = std::clamp(int(std::floor(double(guest.x) * sx)), 0, int(active_dlss_scene_w));
        const int y0 = std::clamp(int(std::floor(double(guest.y) * sy)), 0, int(active_dlss_scene_h));
        const int x1 = std::clamp(int(std::ceil(double(guest.x + guest.w) * sx)), x0, int(active_dlss_scene_w));
        const int y1 = std::clamp(int(std::ceil(double(guest.y + guest.h) * sy)), y0, int(active_dlss_scene_h));
        return {x0, y0, x1 - x0, y1 - y0};
    }
    const int scale = int(target_scale(target));
    return {guest.x * scale, guest.y * scale, guest.w * scale, guest.h * scale};
}

std::vector<uint32_t> XboxGraphics::read_target(SDL_GPUTexture* texture, int width, int height, bool physical_bgra, unsigned words_per_pixel, unsigned x, unsigned y)
{
    // Screenshots and Xbox reference hashes use guest pixel coordinates.
    const unsigned scale = physical_bgra ? 1 : target_scale(texture);
    if (physical_bgra || scale > 1 || hdr_surfaces.count(texture))
    {
        SDL_GPUTextureCreateInfo desc{};
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
        desc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        desc.width = width;
        desc.height = height;
        desc.layer_count_or_depth = desc.num_levels = 1;
        const auto release = [this](SDL_GPUTexture* p) { SDL_ReleaseGPUTexture(device, p); };
        std::unique_ptr<SDL_GPUTexture, decltype(release)> snapshot(SDL_CreateGPUTexture(device, &desc), release);
        if (!snapshot) throw std::runtime_error(SDL_GetError());
        if (!copy_pipeline)
        {
            auto vs = sgt::render::load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
            auto fs = sgt::render::load_shader(device, "xbox_copy", SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);
            SDL_GPUColorTargetDescription target{};
            target.format = desc.format;
            SDL_GPUGraphicsPipelineCreateInfo info{};
            info.vertex_shader = vs.get();
            info.fragment_shader = fs.get();
            info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
            info.target_info.color_target_descriptions = &target;
            info.target_info.num_color_targets = 1;
            copy_pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
            if (!copy_pipeline) throw std::runtime_error(SDL_GetError());
        }
        auto* command = draw_commands();
        SDL_GPUColorTargetInfo target{};
        target.texture = snapshot.get();
        target.load_op = SDL_GPU_LOADOP_DONT_CARE;
        target.store_op = SDL_GPU_STOREOP_STORE;
        auto* pass = SDL_BeginGPURenderPass(command, &target, 1, nullptr);
        if (!pass) throw std::runtime_error(SDL_GetError());
        SDL_BindGPUGraphicsPipeline(pass, copy_pipeline);
        const SDL_GPUTextureSamplerBinding binding{texture, point_sampler()};
        SDL_BindGPUFragmentSamplers(pass, 0, &binding, 1);
        const float rect[4]{float(x * scale), float(y * scale), float(desc.width * scale), float(desc.height * scale)};
        SDL_PushGPUFragmentUniformData(command, 0, rect, sizeof(rect));
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
        SDL_EndGPURenderPass(pass);
        // Record the conversion and its download on the same ordered GPU list.
        return read_target(snapshot.get(), width, height);
    }
    SDL_GPUTransferBufferCreateInfo info{};
    info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    info.size = uint32_t(width * height * 4) * words_per_pixel;
    const auto release = [this](SDL_GPUTransferBuffer* p) { SDL_ReleaseGPUTransferBuffer(device, p); };
    std::unique_ptr<SDL_GPUTransferBuffer, decltype(release)> buffer(SDL_CreateGPUTransferBuffer(device, &info), release);
    if (!buffer) throw std::runtime_error(SDL_GetError());
    auto* command = draw_commands();
    auto* pass = SDL_BeginGPUCopyPass(command);
    if (!pass) throw std::runtime_error(SDL_GetError());
    SDL_GPUTextureRegion region{};
    region.texture = texture;
    region.x = x;
    region.y = y;
    region.w = width;
    region.h = height;
    region.d = 1;
    SDL_GPUTextureTransferInfo destination{};
    destination.transfer_buffer = buffer.get();
    SDL_DownloadFromGPUTexture(pass, &region, &destination);
    SDL_EndGPUCopyPass(pass);
    auto fence = submit_draws(true, SubmitPurpose::target_readback);
    const bool ready = SDL_WaitForGPUFences(device, true, &fence->fence, 1);
    if (!ready) throw std::runtime_error(SDL_GetError());
    const auto* pixels = static_cast<const uint32_t*>(SDL_MapGPUTransferBuffer(device, buffer.get(), false));
    if (!pixels) throw std::runtime_error(SDL_GetError());
    std::vector<uint32_t> result(pixels, pixels + size_t(width) * height * words_per_pixel);
    SDL_UnmapGPUTransferBuffer(device, buffer.get());
    return result;
}

void XboxGraphics::verify_target_color(SDL_GPUTexture* texture, int width, int height, uint32_t expected)
{
    const auto pixels = read_target(texture, width, height);
    if (!std::all_of(pixels.begin(), pixels.end(), [expected](uint32_t p) { return p == expected; }))
        throw std::runtime_error("GPU target pixels differ from the expected Xbox output");
}

void XboxGraphics::observe_logo_draw(Cpu& cpu)
{
    const auto object = cpu.r[1];
    if (cpu.rd32(0x5230d0) != 14 || cpu.rd32(object + 0x18) != 3) return;
    const auto stage = cpu.rd32(object + 0x1c);
    if (stage < checked_logos.size() && !checked_logos[stage]) pending_logo = int(stage);
}

void XboxGraphics::observe_menu_draw(Cpu& cpu)
{
    const auto menu = cpu.r[1];
    if (!verified_menu_frame && cpu.rd32(0x5230d0) == 14 &&
        cpu.rd32(menu + 0x10) == 5 && cpu.rd32(menu + 0x1c) == 1)
        pending_menu_frame = true;
}

void XboxGraphics::inspect_garage_scanout(std::vector<uint32_t> current, std::ostream& log)
{
    // A single bad game frame may appear in several successive scanouts.
    // Compare neighboring distinct images of the car and workshop.
    if (current != garage_middle)
    {
        if (!garage_previous.empty())
        {
            unsigned changed = 0;
            for (size_t i = 0; i < current.size(); ++i)
            {
                const auto a = garage_previous[i], b = garage_middle[i], c = current[i];
                if (a == b || b == c) continue;
                for (unsigned shift : {0u, 8u, 16u})
                {
                    const int first = (a >> shift) & 255, middle = (b >> shift) & 255, last = (c >> shift) & 255;
                    if (std::abs(middle - first) > 64 && std::abs(middle - last) > 64 && std::abs(first - last) < 16)
                    {
                        ++changed;
                        break;
                    }
                }
            }
            if (!garage_peak_frame || changed > garage_peak_pixels)
            {
                garage_peak_pixels = changed;
                garage_peak_frame = garage_middle_frame;
            }
        }
        garage_previous.swap(garage_middle);
        garage_middle.swap(current);
        garage_middle_frame = garage_scanouts;
        ++garage_distinct_frames;
    }
    if (garage_scanouts == 600)
        log << "My Garage inspected consecutive scanouts 30-600 (" << garage_distinct_frames
            << " distinct images): peak transient " << garage_peak_pixels << " of " << garage_car_region.w * garage_car_region.h
            << " pixels at frame " << garage_peak_frame << ".\n" << std::flush;
}

void XboxGraphics::set_display_mode(uint32_t mode, uint32_t format, uint32_t pitch, uint32_t address)
{
    // SDK mode table (EU 0x213348, US 0x211a68), 640x480 component output.
    constexpr uint32_t pal60 = 0x08010119, ntsc_m = 0x0801010d;
    const auto raster = mode & ~0x10000000u;
    for (size_t i = 0; i < display_textures.size(); ++i)
    {
        if ((raster == pal60 || raster == ntsc_m) && format == 0x12 && display_textures[i] &&
            surface_addresses[i] == address && surface_pitches[i] == pitch &&
            (surface_extents[i] & 0xffffff) == (479u << 12 | 639u))
        {
            programmed_scanout = display_textures[i];
            display_refresh_hz = 60;
            return;
        }
    }
    std::ostringstream message;
    message << "Unsupported Xbox display mode 0x" << std::hex << mode << ", format 0x" << format
            << ", pitch " << std::dec << pitch << ", buffer 0x" << std::hex << address;
    throw std::runtime_error(message.str());
}

void XboxGraphics::blank_scanout(bool blank)
{
    if (blank != scanout_blanked)
    {
        struct Blank { SDL_Renderer* renderer; SDL_Texture* image; bool ok = false; } request{renderer, blank ? nullptr : programmed_scanout};
        const auto clear = [](void* data) {
            auto& r = *static_cast<Blank*>(data);
            r.ok = SDL_SetRenderDrawColor(r.renderer, 0, 0, 0, 255) &&
                   SDL_RenderClear(r.renderer) && (!r.image || SDL_RenderTexture(r.renderer, r.image, nullptr, nullptr)) &&
                   SDL_RenderPresent(r.renderer);
        };
        if (!SDL_RunOnMainThread(clear, &request, true) || !request.ok)
            throw std::runtime_error("Unable to blank the Xbox video output");
    }
    scanout_blanked = blank;
}

void XboxGraphics::update_hdr_display()
{
    if (!hdr_output) return;
    const auto properties = SDL_GetRendererProperties(renderer);
    paper_white_nits = 80.f * (std::max)(1.f, SDL_GetFloatProperty(properties, SDL_PROP_RENDERER_SDR_WHITE_POINT_FLOAT, 1.f));
    display_headroom = (std::max)(1.f, SDL_GetFloatProperty(properties, SDL_PROP_RENDERER_HDR_HEADROOM_FLOAT, 1.f));
}

SDL_GPUTexture* XboxGraphics::extract_hud_mask(const SDL_FRect& area, int width, int height)
{
    if (!fg_hud_pipeline)
    {
        const auto vertex = sgt::render::load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
        const auto fragment = sgt::render::load_shader(device, "xbox_fg_hud", SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 0);
        SDL_GPUColorTargetDescription target{};
        target.format = SDL_GPU_TEXTUREFORMAT_R8_UNORM;
        SDL_GPUGraphicsPipelineCreateInfo info{};
        info.vertex_shader = vertex.get();
        info.fragment_shader = fragment.get();
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        info.target_info.color_target_descriptions = &target;
        info.target_info.num_color_targets = 1;
        fg_hud_pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
    }
    if (!fg_hud_mask || fg_hud_mask_w != width || fg_hud_mask_h != height)
    {
        if (fg_hud_mask) SDL_ReleaseGPUTexture(device, fg_hud_mask);
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8_UNORM;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        info.width = fg_hud_mask_w = width;
        info.height = fg_hud_mask_h = height;
        info.layer_count_or_depth = info.num_levels = 1;
        fg_hud_mask = SDL_CreateGPUTexture(device, &info);
    }
    auto* command = fg_hud_pipeline && fg_hud_mask && screen_sampler ? SDL_AcquireGPUCommandBuffer(device) : nullptr;
    if (!command)
    {
        return nullptr;
    }
    SDL_GPUColorTargetInfo target{};
    target.texture = fg_hud_mask;
    target.load_op = SDL_GPU_LOADOP_CLEAR;
    target.store_op = SDL_GPU_STOREOP_STORE;
    auto* pass = SDL_BeginGPURenderPass(command, &target, 1, nullptr);
    if (!pass)
    {
        SDL_CancelGPUCommandBuffer(command);
        return nullptr;
    }
    const SDL_GPUViewport viewport{area.x, area.y, area.w, area.h, 0.f, 1.f};
    const SDL_GPUTextureSamplerBinding binding{fg_hud_frame, screen_sampler};
    SDL_SetGPUViewport(pass, &viewport);
    SDL_BindGPUGraphicsPipeline(pass, fg_hud_pipeline);
    SDL_BindGPUFragmentSamplers(pass, 0, &binding, 1);
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    return SDL_SubmitGPUCommandBuffer(command) ? fg_hud_mask : nullptr;
}

void XboxGraphics::configure_frame_generation_for_present(SDL_Texture* final_frame)
{
    if (!sgt::host::frame_generation::active())
    {
        fg_prepared_frame = false;
        fg_hud_frame = nullptr;
        return;
    }

    int sw = 0, sh = 0;
    bool hdr = false;
    int out_w = 0, out_h = 0;
    if (!final_frame || !fg_prepared_frame || !fg_hudless_scene ||
        !sgt::host::frame_generation::swapchain_info(sw, sh, hdr) ||
        !SDL_GetRenderOutputSize(renderer, &out_w, &out_h) ||
        sw <= 0 || sh <= 0 || out_w != sw || out_h != sh)
    {
        sgt::host::frame_generation::end_frame(nullptr, nullptr, SDL_Rect{0, 0, 0, 0}, false, 0.f);
        fg_prepared_frame = false;
        fg_hud_frame = nullptr;
        return;
    }

    // Lazily wrap the HUD-less 3D GPU texture into an SDL_Texture on the main thread.
    if (fg_hudless_display_src != fg_hudless_scene)
    {
        if (fg_hudless_display)
        {
            SDL_DestroyTexture(fg_hudless_display);
            fg_hudless_display = nullptr;
        }
        const auto props = SDL_CreateProperties();
        if (props &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB) &&
            SDL_SetPointerProperty(props, SDL_PROP_TEXTURE_CREATE_GPU_TEXTURE_POINTER, fg_hudless_scene) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, float_scene ? SDL_PIXELFORMAT_RGBA64_FLOAT : SDL_PIXELFORMAT_BGRA32) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, fg_hudless_w) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, fg_hudless_h))
        {
            fg_hudless_display = SDL_CreateTextureWithProperties(renderer, props);
        }
        if (props) SDL_DestroyProperties(props);
        if (fg_hudless_display)
        {
            SDL_SetTextureBlendMode(fg_hudless_display, SDL_BLENDMODE_NONE);
            fg_hudless_display_src = fg_hudless_scene;
        }
    }

    // SDL scales draws into a texture by that texture's white point, not the window's. Without this the
    // HUD-less image is darker than the HDR frame and the generator mistakes the whole scene for HUD.
    const float target_white = hdr ? SDL_GetFloatProperty(SDL_GetRendererProperties(renderer), SDL_PROP_RENDERER_SDR_WHITE_POINT_FLOAT, 1.f) : 1.f;

    // Ensure swapchain-matched HUD-less render target (exact format & colorspace of swapchain).
    if (!fg_hudless_target || fg_target_w != sw || fg_target_h != sh || fg_target_hdr != hdr || fg_target_white != target_white)
    {
        if (fg_hudless_target)
        {
            SDL_DestroyTexture(fg_hudless_target);
            fg_hudless_target = nullptr;
        }
        const auto props = SDL_CreateProperties();
        if (props &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_TARGET) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, hdr ? SDL_PIXELFORMAT_RGBA64_FLOAT : SDL_PIXELFORMAT_BGRA32) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, hdr ? SDL_COLORSPACE_SRGB_LINEAR : SDL_COLORSPACE_SRGB) &&
            SDL_SetFloatProperty(props, SDL_PROP_TEXTURE_CREATE_SDR_WHITE_POINT_FLOAT, target_white) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, sw) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, sh))
        {
            fg_hudless_target = SDL_CreateTextureWithProperties(renderer, props);
        }
        if (props) SDL_DestroyProperties(props);
        if (fg_hudless_target)
        {
            SDL_SetTextureBlendMode(fg_hudless_target, SDL_BLENDMODE_NONE);
            fg_target_w = sw;
            fg_target_h = sh;
            fg_target_hdr = hdr;
            fg_target_white = target_white;
        }
    }

    if (!fg_hudless_display || !fg_hudless_target)
    {
        sgt::host::frame_generation::end_frame(nullptr, nullptr, SDL_Rect{0, 0, 0, 0}, false, 0.f);
        fg_prepared_frame = false;
        fg_hud_frame = nullptr;
        return;
    }

    SDL_FRect frect{0.f, 0.f, float(sw), float(sh)};
    SDL_GetRenderLogicalPresentationRect(renderer, &frect);
    if (frect.w <= 0.f || frect.h <= 0.f)
    {
        frect = {0.f, 0.f, float(sw), float(sh)};
    }

    SDL_SetRenderTarget(renderer, fg_hudless_target);
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);
    SDL_RenderTexture(renderer, fg_hudless_display, nullptr, &frect);
    SDL_SetRenderTarget(renderer, nullptr);

    SDL_Rect gen_rect{};
    gen_rect.x = std::clamp(int(std::lround(frect.x)), 0, sw);
    gen_rect.y = std::clamp(int(std::lround(frect.y)), 0, sh);
    gen_rect.w = std::clamp(int(std::lround(frect.w)), 0, sw - gen_rect.x);
    gen_rect.h = std::clamp(int(std::lround(frect.h)), 0, sh - gen_rect.y);

    const auto props = SDL_GetRendererProperties(renderer);
    const float sdr_white = SDL_GetFloatProperty(props, SDL_PROP_RENDERER_SDR_WHITE_POINT_FLOAT, 1.f);
    const float headroom = SDL_GetFloatProperty(props, SDL_PROP_RENDERER_HDR_HEADROOM_FLOAT, 1.f);
    const float max_nits = hdr ? (sdr_white * 80.f * headroom) : 250.f;

    auto* hudless_gpu = static_cast<SDL_GPUTexture*>(
        SDL_GetPointerProperty(SDL_GetTextureProperties(fg_hudless_target), SDL_PROP_TEXTURE_GPU_TEXTURE_POINTER, nullptr));
    const bool has_mask = fg_hud_frame && fg_hud_frame ==
        SDL_GetPointerProperty(SDL_GetTextureProperties(final_frame), SDL_PROP_TEXTURE_GPU_TEXTURE_POINTER, nullptr);
    auto* hud_mask = has_mask ? extract_hud_mask(frect, sw, sh) : nullptr;
    sgt::host::frame_generation::end_frame(hudless_gpu, hud_mask, gen_rect, true, max_nits);
    fg_prepared_frame = false;
    fg_hud_frame = nullptr;
}

void XboxGraphics::present(Cpu& cpu, uint32_t address, std::ostream& log)
{
    finish_mirror();
    submit_draws();
    if (!semaphore_releases.empty() || !visibility_reports.empty())
        retire_semaphores(cpu, log, false);
    size_t slot = 0;
    while (slot < display_textures.size() && surface_addresses[slot] != address) ++slot;
    if (flip_pending || slot == display_textures.size() || !display_textures[slot])
        cpu.stop(cpu.eip, "Unknown Xbox scanout surface");
    programmed_scanout = display_textures[slot];
    const bool previous_motion_blur = use_motion_blur;
    const bool frame_is_3d = current_camera.valid && !scanout_blanked;
    const bool was_interp_recording = interp_recording_active();
    const bool skip_invalidated_frame = !was_interp_recording && interp.enabled && interp.skip_until_present;
    bool presented = false;
    if (was_interp_recording)
    {
        if (interp.photo_recording_frame)
        {
            std::unique_ptr<XboxFrameRecording> photo_rec = std::move(interp.current);
            interp.photo_recording_frame = false;
            if (interp.photo_active && interp.photo_rerender_in_flight)
            {
                interp.photo_rerender_in_flight = false;
                if (photo_rec)
                {
                    if (frame_is_3d)
                    {
                        populate_interp_frame_metadata(*photo_rec, surfaces[slot]);
                        photo_rec->photo_guest_cam_applied = interp.photo_guest_cam_applied;
                        if (interp.photo_rec)
                        {
                            interp.pool.push_back(std::move(interp.photo_rec));
                        }
                        interp.photo_rec = std::move(photo_rec);
                        interp.photo_rec->uploaded = false;
                    }
                    else
                    {
                        interp.pool.push_back(std::move(photo_rec));
                    }
                }
                interp.photo_has_rendered_cam = true;
                interp.photo_rendered_view = interp.photo_requested_view;
                interp.photo_rendered_proj = interp.photo_requested_proj;
                drive_photo_mode_loop(cpu, log, true);
                if (!interp.photo_active)
                {
                    interp.scene_active = interp.enabled && frame_is_3d;
                    if (interp.enabled && interp.scene_active && !interp.current)
                    {
                        begin_interp_recording();
                    }
                }
            }
            else
            {
                interp.scene_active = interp.enabled && frame_is_3d;
                if (photo_rec)
                {
                    if (frame_is_3d && photo_mode)
                    {
                        populate_interp_frame_metadata(*photo_rec, surfaces[slot]);
                        begin_photo_mode_session(cpu, std::move(photo_rec), log);
                    }
                    else
                    {
                        interp.pool.push_back(std::move(photo_rec));
                    }
                }
                if (!interp.photo_active && interp.enabled && interp.scene_active && !interp.current)
                {
                    begin_interp_recording();
                }
            }
        }
        else
        {
            finish_interp_recording(surfaces[slot], log, frame_is_3d);
            if (photo_mode && photo_mode->consume_enter_request() && frame_is_3d && !interp.ready.empty())
            {
                std::unique_ptr<XboxFrameRecording> photo_rec = std::move(interp.ready.back());
                interp.ready.pop_back();
                begin_photo_mode_session(cpu, std::move(photo_rec), log);
            }
            if (!interp.photo_active && interp.enabled && interp.scene_active && !interp.current)
            {
                begin_interp_recording();
            }
        }
        draw_unused_catalog_name = false;
        refresh_sprite_offsets(cpu);
        presented = true;
    }
    else if (skip_invalidated_frame)
    {
        interp.skip_until_present = false;
        interp.scene_active = frame_is_3d;
        if (interp.scene_active)
            begin_interp_recording();
        draw_unused_catalog_name = false;
        refresh_sprite_offsets(cpu);
        presented = true;
    }
    else
    {
    struct Frame
    {
        SDL_Renderer* renderer;
        SDL_Texture* texture;
        sgt::host::FrameStats& stats;
        Uint64 guest_cpu;
        Uint64& next_present;
        unsigned& previous_limit;
        int& observed_vsync;
        std::ostream& log;
        bool& anisotropic_filtering;
        bool& mirror;
        bool& road_paint;
        bool& pbr;
        bool& hd_textures;
        bool& headlight;
        bool& live_reflections;
        bool& track_lighting;
        bool& fxaa;
        bool& tonemap;
        bool& cas;
        bool& bloom;
        bool& exposure;
        bool& motion_blur;
        bool& dof;
        bool& ssr;
        bool& rtgi;
        bool& shafts;
        bool& gtao;
        bool& ao_bent_normals;
        float& ao_radius;
        float& ao_intensity;
        bool& shadows;
        sgt::host::OcclusionSettings& shadow_settings;
        Uint64& next_shadow_settings;
        XboxGraphics& graphics;
        const char* hdr_capture;
        bool probe_pixels = false;
        uint64_t probe_frame_index = 0;
        int xbox_probe_non_black = -1;
        int xbox_probe_total = 0;
        uint32_t xbox_probe_sample = 0;
        bool presented = false;
        std::string error;
    } frame{renderer, scanout_blanked ? nullptr : display_textures[slot], frame_stats, sgt::host::FrameStats::cpu_time(),
            next_present, previous_frame_limit, observed_vsync, log, anisotropic_filtering, use_mirror, use_road_paint, use_pbr, use_hd_textures, use_projector, live_reflections, use_track_lighting, use_fxaa, use_tonemap, use_cas, use_bloom, use_exposure, use_motion_blur, use_dof, use_ssr, use_rtgi, use_shafts, use_gtao, ao_bent_normals, ao_radius, ao_intensity, use_shadows, shadow_settings, next_shadow_settings, *this, race_capture_frame == 1 ? hdr_capture : nullptr};
    if (!scanout_blanked && surfaces[slot] &&
        (presented_frame_count == 60 || presented_frame_count == 180 || presented_frame_count == 360))
    {
        const auto extent = surface_extents[slot];
        const int sw = int((extent & 4095) + 1);
        const int sh = int(((extent >> 12) & 4095) + 1);
        if (sw > 0 && sh > 0)
        {
            const auto patch = read_target(surfaces[slot], sw, sh, false, 1, 0, 0);
            int non_black = 0;
            uint32_t sample_px = 0;
            for (uint32_t px : patch)
            {
                if ((px & 0x00ffffffu) != 0)
                {
                    ++non_black;
                    if (!sample_px) sample_px = px;
                }
            }
            frame.probe_pixels = true;
            frame.probe_frame_index = presented_frame_count;
            frame.xbox_probe_non_black = non_black;
            frame.xbox_probe_total = int(patch.size());
            frame.xbox_probe_sample = sample_px;
        }
    }
    const auto display = [](void* data)
    {
        auto& f = *static_cast<Frame*>(data);
        static const bool verify_display = SDL_getenv("SGT_VERIFY_DISPLAY") != nullptr;
        static const bool verify_gameplay_camera = SDL_getenv("SGT_VERIFY_GAMEPLAY_CAMERA") != nullptr;
        const auto settings_time = SDL_GetTicksNS();
        if (f.next_shadow_settings == 0 || settings_time >= f.next_shadow_settings)
        {
            f.next_shadow_settings = settings_time + 100000000;
            f.graphics.update_hdr_display();
            sgt::host::poll_graphics_settings(f.renderer);
            f.graphics.active_camera_aspect.store(sgt::host::renderer_camera_aspect(f.renderer), std::memory_order_relaxed);
            f.graphics.active_speedometer_mph.store(sgt::host::renderer_speedometer_mph(f.renderer), std::memory_order_relaxed);
            f.mirror = sgt::host::renderer_graphics_upgrades(f.renderer);
            f.graphics.high_quality_fonts = SDL_GetBooleanProperty(SDL_GetRendererProperties(f.renderer), "sgt.high_quality_fonts", true);
            f.anisotropic_filtering = sgt::host::renderer_anisotropic_filtering(f.renderer);
            f.graphics.automatic_controller_prompts = sgt::host::renderer_qol(f.renderer, "automatic_controller_prompts");
            f.road_paint = sgt::host::renderer_qol(f.renderer, "grounded_road_markings");
            f.pbr = sgt::host::renderer_pbr(f.renderer);
            f.graphics.use_ibl = sgt::host::renderer_ibl(f.renderer);
            f.graphics.use_per_pixel_lighting = sgt::host::renderer_per_pixel_lighting(f.renderer);
            f.graphics.use_factory_paints = sgt::host::renderer_factory_paints(f.renderer);
            {
                bool hd_on = sgt::host::renderer_hd_textures(f.renderer);
                if (const char* env_hd = SDL_getenv("SGT_HD_TEXTURES"); env_hd && *env_hd)
                    hd_on = env_hd[0] != '0';
                f.hd_textures = hd_on;
            }
            f.ssr = sgt::host::renderer_ssr(f.renderer);
            {
                bool rtgi_on = sgt::host::renderer_path_traced_gi(f.renderer);
                if (const char* env_rtgi = SDL_getenv("SGT_PATH_TRACED_GI"); env_rtgi && *env_rtgi)
                    rtgi_on = env_rtgi[0] != '0';
                f.rtgi = rtgi_on;
                if (rtgi_on) f.ssr = false;
            }
            f.shafts = sgt::host::renderer_volumetric_lighting(f.renderer);
            f.gtao = sgt::host::renderer_gtao(f.renderer);
            f.shadows = sgt::host::renderer_shadows(f.renderer);
            if (f.shadows)
                f.shadow_settings = sgt::host::renderer_occlusion_settings(f.renderer);
            if (f.gtao)
            {
                const auto props = SDL_GetRendererProperties(f.renderer);
                const sgt::host::OcclusionSettings defaults;
                f.ao_bent_normals = SDL_GetBooleanProperty(props, "sgt.gtao_bent_normals", defaults.gtao_bent_normals);
                f.ao_radius = SDL_GetFloatProperty(props, "sgt.gtao_radius", defaults.gtao_radius);
                f.ao_intensity = SDL_GetFloatProperty(props, "sgt.gtao_intensity", defaults.gtao_intensity);
            }
            f.live_reflections = !f.mirror || sgt::host::renderer_dynamic_reflections(f.renderer);
            f.headlight = !f.mirror || sgt::host::renderer_headlight_illumination(f.renderer);
            f.track_lighting = sgt::host::renderer_track_lighting(f.renderer);
            f.fxaa = sgt::host::renderer_fxaa(f.renderer);
            f.tonemap = sgt::host::renderer_gt7_tonemapping(f.renderer);
            f.cas = sgt::host::renderer_cas(f.renderer);
            f.motion_blur = sgt::host::renderer_motion_blur(f.renderer);
            f.dof = sgt::host::renderer_depth_of_field(f.renderer);
            f.bloom = sgt::host::renderer_bloom(f.renderer);
            f.exposure = sgt::host::renderer_auto_exposure(f.renderer);
            const auto limit = sgt::host::renderer_race_frame_limit(f.renderer);
            if (limit != f.previous_limit)
            {
                f.next_present = 0;
                f.previous_limit = limit;
            }
            f.graphics.update_interpolation_policy(true, &f.log);
        }
        if (f.graphics.prompt_asset_id)
        {
            if (verify_gameplay_camera)
            {
                const auto style = f.graphics.sprite_prompt_style;
                const char* name = style == sgt::host::PromptStyle::playstation ? "PlayStation"
                                 : style == sgt::host::PromptStyle::nintendo ? "Switch" : "Xbox";
                f.log << "Original Xbox sprite " << f.graphics.prompt_asset_id << " bound the native "
                      << name << " button texture.\n" << std::flush;
            }
            f.graphics.prompt_asset_id = 0;
        }
        const auto limit = f.previous_limit;
        if (verify_display)
        {
            int interval;
            if (!SDL_GetRenderVSync(f.renderer, &interval))
            {
                f.error = SDL_GetError();
                return;
            }
            if (interval != f.observed_vsync)
            {
                if (sgt::host::renderer_hdr(f.renderer) && SDL_GetBooleanProperty(
                        SDL_GetRendererProperties(f.renderer), SDL_PROP_RENDERER_HDR_ENABLED_BOOLEAN, false))
                    f.log << "SDL active HDR display output.\n";
                else if (!sgt::host::renderer_hdr(f.renderer))
                    f.log << "SDL active SDR display output.\n";
                f.log << "SDL presentation VSync interval " << interval << ".\n" << std::flush;
                f.observed_vsync = interval;
            }
        }
        const auto now = settings_time;
        // Allow small scheduling jitter so exact divisors of 60 Hz (30, 45, 60) do not drop frames.
        constexpr Uint64 jitter_ns = 2000000ull;
        if (limit && now + jitter_ns < f.next_present) return;
        if (limit)
        {
            const auto interval = Uint64(1000000000) / limit;
            if (!f.next_present || now >= f.next_present + interval)
                f.next_present = now + interval;
            else
                f.next_present += interval;
        }
        if (f.texture)
        {
            if (!SDL_RenderTexture(f.renderer, f.texture, nullptr, nullptr))
            {
                f.error = SDL_GetError();
                return;
            }
        }
        else if (!SDL_SetRenderDrawColor(f.renderer, 0, 0, 0, 255) || !SDL_RenderClear(f.renderer))
        {
            f.error = SDL_GetError();
            return;
        }
        const XboxQolOverlay qol_ov = f.graphics.qol ? f.graphics.qol->overlay_snapshot() : XboxQolOverlay{};
        const uint8_t ov_alpha = static_cast<uint8_t>(std::clamp(std::lround(qol_ov.ui_alpha * 255.f), 0l, 255l));
        const std::string_view caption = f.graphics.draw_unused_catalog_name ? "Unreleased & unfinished" :
                                         !f.graphics.backup_hint.empty() ? std::string_view(f.graphics.backup_hint) :
                                         std::string_view(qol_ov.hint);
        if (ov_alpha > 2 && (!caption.empty() || !qol_ov.garage_bar.empty() || qol_ov.comparison.visible || qol_ov.parts_preview.visible || qol_ov.shop_paint.visible))
        {
            SDL_Rect safe{};
            SDL_GetRenderSafeArea(f.renderer, &safe);
            SDL_SetRenderDrawBlendMode(f.renderer, SDL_BLENDMODE_BLEND);
            const auto fill_alpha = [&](uint8_t a) -> uint8_t {
                return static_cast<uint8_t>((unsigned(a) * ov_alpha) / 255u);
            };
            float qol_hint_left = 1e9f;
            if (!caption.empty())
            {
                const bool is_qol_hint = !f.graphics.draw_unused_catalog_name && f.graphics.backup_hint.empty();
                const float w = float(caption.size() * 8 + 14);
                const float x = is_qol_hint ? (std::max)(float(safe.x) + 12.f, float(safe.x + safe.w) - w - 12.f)
                                            : float(safe.x) + 12.f;
                const float y = is_qol_hint ? float(safe.y) + 15.f : float(safe.y + safe.h) - 28.f;
                if (is_qol_hint) qol_hint_left = x;
                SDL_FRect backing{x, y - 5.f, w, 20.f};
                SDL_SetRenderDrawColor(f.renderer, 12, 16, 24, fill_alpha(215));
                SDL_RenderFillRect(f.renderer, &backing);
                SDL_SetRenderDrawColor(f.renderer, 72, 92, 124, fill_alpha(180));
                SDL_RenderRect(f.renderer, &backing);
                SDL_SetRenderDrawColor(f.renderer, 255, 255, 255, ov_alpha);
                SDL_RenderDebugText(f.renderer, x + 7.f, y, caption.data());
            }
            if (!qol_ov.garage_bar.empty())
            {
                const float x = float(safe.x) + 12.f;
                const float bar_w = float(qol_ov.garage_bar.size() * 8 + 16);
                const float y = (x + bar_w + 8.f > qol_hint_left) ? (float(safe.y) + 36.f) : (float(safe.y) + 12.f);
                SDL_FRect bar{x, y, bar_w, 22.f};
                SDL_SetRenderDrawColor(f.renderer, 12, 16, 24, fill_alpha(220));
                SDL_RenderFillRect(f.renderer, &bar);
                if (qol_ov.garage_favourite)
                    SDL_SetRenderDrawColor(f.renderer, 245, 200, 70, fill_alpha(220));
                else
                    SDL_SetRenderDrawColor(f.renderer, 80, 115, 165, fill_alpha(190));
                SDL_RenderRect(f.renderer, &bar);
                SDL_SetRenderDrawColor(f.renderer, 255, 255, 255, ov_alpha);
                SDL_RenderDebugText(f.renderer, x + 8.f, y + 7.f, qol_ov.garage_bar.c_str());
            }
            if (qol_ov.comparison.visible)
            {
                const auto& cmp = qol_ov.comparison;
                const auto drive_str = [](uint8_t d) -> const char* {
                    switch (d)
                    {
                    case 0: return "FF";
                    case 1: return "FR";
                    case 2: return "MR";
                    case 3: return "4WD";
                    case 4: return "RR";
                    default: return "---";
                    }
                };
                const float w = 276.f, h = 98.f;
                const float x = float(safe.x + safe.w) - w - 14.f;
                const float y = float(safe.y) + 102.f;
                SDL_FRect card{x, y, w, h};
                SDL_SetRenderDrawColor(f.renderer, 12, 16, 24, fill_alpha(220));
                SDL_RenderFillRect(f.renderer, &card);
                SDL_SetRenderDrawColor(f.renderer, 86, 124, 178, fill_alpha(200));
                SDL_RenderRect(f.renderer, &card);
                SDL_SetRenderDrawColor(f.renderer, 160, 198, 255, ov_alpha);
                SDL_RenderDebugText(f.renderer, x + 10.f, y + 8.f, "VS ACTIVE CAR");

                const auto draw_row = [&](float ry, const char* label, const std::string& val, const std::string& delta, int sign) {
                    SDL_SetRenderDrawColor(f.renderer, 190, 200, 215, ov_alpha);
                    SDL_RenderDebugText(f.renderer, x + 10.f, ry, label);
                    SDL_SetRenderDrawColor(f.renderer, 255, 255, 255, ov_alpha);
                    SDL_RenderDebugText(f.renderer, x + 76.f, ry, val.c_str());
                    if (sign > 0) SDL_SetRenderDrawColor(f.renderer, 110, 235, 130, ov_alpha);
                    else if (sign < 0) SDL_SetRenderDrawColor(f.renderer, 245, 110, 110, ov_alpha);
                    else SDL_SetRenderDrawColor(f.renderer, 175, 185, 200, ov_alpha);
                    SDL_RenderDebugText(f.renderer, x + 180.f, ry, delta.c_str());
                };

                const int dp = cmp.shop_power - cmp.active_power;
                const int dt = cmp.shop_torque_tenths - cmp.active_torque_tenths;
                const int dw = cmp.shop_weight - cmp.active_weight;
                const auto fmt_signed = [](int v) -> std::string {
                    if (v > 0) return "+" + std::to_string(v);
                    if (v < 0) return std::to_string(v);
                    return "0";
                };
                const auto fmt_tenths = [](int t, bool force_plus) -> std::string {
                    const int a = std::abs(t);
                    std::string s = std::to_string(a / 10) + "." + std::to_string(a % 10);
                    if (t < 0) return "-" + s;
                    if (force_plus && t > 0) return "+" + s;
                    return s;
                };
                draw_row(y + 26.f, "POWER", std::to_string(cmp.shop_power) + (cmp.is_ps_unit ? " PS" : " HP"),
                         "(" + fmt_signed(dp) + ")", dp > 0 ? 1 : dp < 0 ? -1 : 0);
                draw_row(y + 44.f, "TORQUE", fmt_tenths(cmp.shop_torque_tenths, false) + (cmp.is_lbft_unit ? " lb-ft" : " kgm"),
                         "(" + fmt_tenths(dt, true) + ")", dt > 0 ? 1 : dt < 0 ? -1 : 0);
                draw_row(y + 62.f, "WEIGHT", std::to_string(cmp.shop_weight) + " kg",
                         "(" + fmt_signed(dw) + ")", dw < 0 ? 1 : dw > 0 ? -1 : 0);
                draw_row(y + 80.f, "DRIVE", drive_str(cmp.shop_drive),
                         std::string("vs ") + drive_str(cmp.active_drive), 0);
            }
            if (qol_ov.parts_preview.visible)
            {
                draw_parts_shop_overlay(f.renderer, qol_ov, ov_alpha);
            }
            if (qol_ov.shop_paint.visible)
            {
                sgt::host::draw_shop_paint_overlay(f.renderer, qol_ov, ov_alpha);
            }
        }
        if (f.graphics.qol && !f.graphics.is_photo_active())
            f.graphics.qol->draw_exit();
        if (f.graphics.paint_studio)
        {
            f.graphics.paint_studio->draw_overlay(f.renderer, f.graphics.is_photo_active());
        }
        const auto renderer_backbuffer_readable = [](SDL_Renderer* renderer, int& out_w, int& out_h) -> bool
        {
            out_w = 0;
            out_h = 0;
            if (!renderer) return false;
            SDL_Window* win = SDL_GetRenderWindow(renderer);
            int pw = 0, ph = 0;
            if (win)
            {
                if (SDL_GetWindowFlags(win) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) return false;
                if (!SDL_GetWindowSizeInPixels(win, &pw, &ph) || pw < 2 || ph < 2) return false;
            }
            if (!SDL_GetCurrentRenderOutputSize(renderer, &out_w, &out_h) || out_w < 2 || out_h < 2) return false;
            if (win)
            {
                out_w = (std::min)(out_w, pw);
                out_h = (std::min)(out_h, ph);
            }
            return out_w >= 2 && out_h >= 2;
        };
        if (f.hdr_capture && f.texture)
        {
            int hdr_w = 0, hdr_h = 0;
            if (!renderer_backbuffer_readable(f.renderer, hdr_w, hdr_h))
            {
                f.error = "HDR capture requires a visible non-minimized window";
                return;
            }
            // Read the composed floating-point SDL backbuffer, including the HUD.
            // PFM stores bottom-up, little-endian linear RGB relative to SDR white.
            std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> pixels(
                SDL_RenderReadPixels(f.renderer, nullptr), SDL_DestroySurface);
            if (!pixels || pixels->format != SDL_PIXELFORMAT_RGBA64_FLOAT)
            {
                f.error = "HDR capture requires an RGBA16F backbuffer";
                return;
            }
            const auto props = SDL_GetRendererProperties(f.renderer);
            const float white = SDL_GetFloatProperty(props, SDL_PROP_RENDERER_SDR_WHITE_POINT_FLOAT, 1);
            std::ofstream file(std::filesystem::u8path(f.hdr_capture), std::ios::binary);
            file << "PF\n" << pixels->w << " " << pixels->h << "\n-1.0\n";
            std::vector<float> row(size_t(pixels->w) * 3);
            unsigned highlights = 0;
            float peak = 0;
            for (int y = pixels->h - 1; y >= 0; --y)
            {
                const auto* src = reinterpret_cast<const uint16_t*>(
                    static_cast<const uint8_t*>(pixels->pixels) + size_t(y) * pixels->pitch);
                for (int x = 0; x < pixels->w; ++x)
                {
                    auto* rgb = row.data() + 3*x;
                    for (int c = 0; c < 3; ++c)
                        rgb[c] = DirectX::PackedVector::XMConvertHalfToFloat(src[4*x+c]) / white;
                    const float luma = .2126f*rgb[0] + .7152f*rgb[1] + .0722f*rgb[2];
                    peak = (std::max)(peak, luma);
                    highlights += luma > 1.01f;
                }
                file.write(reinterpret_cast<const char*>(row.data()), row.size() * sizeof(float));
            }
            file.close();
            if (!file) { f.error = "Cannot save HDR race capture"; return; }
            f.log << "HDR race backbuffer: " << highlights << " pixels above SDR white, peak "
                  << peak << " x SDR white (" << white * 80 << " nits), display headroom "
                  << SDL_GetFloatProperty(props, SDL_PROP_RENDERER_HDR_HEADROOM_FLOAT, 1) << ".\n" << std::flush;

        }
        if (f.probe_pixels && f.texture)
        {
            int out_w = 0, out_h = 0;
            if (renderer_backbuffer_readable(f.renderer, out_w, out_h))
            {
                const int rw = (std::min)(512, out_w) & ~63;
                const int rh = (std::min)(256, out_h);
                const auto dev_props = SDL_GetGPUDeviceProperties(f.graphics.device);
                if (rw > 0 && rh > 0)
                {
                    const SDL_Rect rect{(out_w - rw) / 2, (out_h - rh) / 2, rw, rh};
                    std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> snap(
                        SDL_RenderReadPixels(f.renderer, &rect), SDL_DestroySurface);
                    if (!snap)
                    {
                        f.log << "Frame " << f.probe_frame_index << " pixel probe: xbox_surface="
                              << f.xbox_probe_non_black << "/" << f.xbox_probe_total
                              << " (sample=0x" << std::hex << f.xbox_probe_sample << std::dec
                              << "), sdl_backbuffer=READ_FAILED (" << SDL_GetError()
                              << "), out=" << out_w << "x" << out_h
                              << ", present_ok=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.present_ok", 0)
                              << ", present_fail=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.present_fail", 0)
                              << ", last_hr=0x" << std::hex << SDL_GetNumberProperty(dev_props, "sgt.d3d12.last_present_hr", 0) << std::dec
                              << ", upload_realigns=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.upload_realigns", 0)
                              << ", upload_directs=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.upload_directs", 0)
                              << ".\n" << std::flush;
                    }
                    else
                    {
                        int non_black = 0;
                        const int total = snap->w * snap->h;
                        if (snap->format == SDL_PIXELFORMAT_RGBA64_FLOAT)
                        {
                            for (int y = 0; y < snap->h; ++y)
                            {
                                const auto* row = reinterpret_cast<const uint16_t*>(
                                    static_cast<const uint8_t*>(snap->pixels) + size_t(y) * snap->pitch);
                                for (int x = 0; x < snap->w; ++x)
                                {
                                    if (((row[4 * x] | row[4 * x + 1] | row[4 * x + 2]) & 0x7fffu) != 0)
                                        ++non_black;
                                }
                            }
                        }
                        else if (SDL_BYTESPERPIXEL(snap->format) == 4)
                        {
                            for (int y = 0; y < snap->h; ++y)
                            {
                                const auto* row = reinterpret_cast<const uint32_t*>(
                                    static_cast<const uint8_t*>(snap->pixels) + size_t(y) * snap->pitch);
                                for (int x = 0; x < snap->w; ++x)
                                {
                                    if ((row[x] & 0x00ffffffu) != 0)
                                        ++non_black;
                                }
                            }
                        }
                        f.log << "Frame " << f.probe_frame_index << " pixel probe: xbox_surface="
                              << f.xbox_probe_non_black << "/" << f.xbox_probe_total
                              << " (sample=0x" << std::hex << f.xbox_probe_sample << std::dec
                              << "), sdl_backbuffer=" << non_black << "/" << total
                              << " (fmt=" << SDL_GetPixelFormatName(snap->format)
                              << ", out=" << out_w << "x" << out_h
                              << ", present_ok=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.present_ok", 0)
                              << ", present_fail=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.present_fail", 0)
                              << ", last_hr=0x" << std::hex << SDL_GetNumberProperty(dev_props, "sgt.d3d12.last_present_hr", 0) << std::dec
                              << ", upload_realigns=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.upload_realigns", 0)
                              << ", upload_directs=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.upload_directs", 0)
                              << ").\n" << std::flush;
                    }
                }
            }
        }
        sgt::host::capture_requested_photo(f.renderer);
        f.graphics.configure_frame_generation_for_present(f.texture);
        if (!SDL_RenderPresent(f.renderer))
            f.error = SDL_GetError();
        else
        {
            f.presented = true;
            f.stats.presented(f.guest_cpu, f.graphics.completed_draw_count, f.graphics.car_submission_count);
        }
    };
    if (!SDL_RunOnMainThread(display, &frame, true)) throw std::runtime_error(SDL_GetError());
    // The next frame starts here: let Reflex or XeLL delay it before input is read.
    sgt::host::frame_generation::begin_frame();
    if (use_mirror != prev_use_mirror)
    {
        prev_use_mirror = use_mirror;
        if (!use_mirror)
        {
            release_enhanced_resources();
        }
    }
    draw_unused_catalog_name = false;
    refresh_sprite_offsets(cpu);
    if (!frame.error.empty()) throw std::runtime_error("Presenting Xbox scanout: " + frame.error);
    presented = frame.presented;
    if (presented) ++presented_frame_count;
    if (interp.enabled && !interp.direct_race && frame_is_3d && presented)
    {
        interp.scene_active = true;
        begin_interp_recording();
    }
    else if (photo_mode && photo_mode->consume_enter_request())
    {
        if (frame_is_3d && presented && !local_grid_players)
        {
            interp.photo_recording_frame = true;
            interp.scene_active = true;
            begin_interp_recording();
        }
    }
    if (local_grid_players && presented)
    {
        if (scanout_blanked) throw std::runtime_error("Split-screen race scanout is blanked");
        const int columns = local_grid_players == 2 ? 1 : 2;
        const auto extent = surface_extents[slot];
        const int width = int((extent & 4095) + 1) / columns;
        const int height = int(((extent >> 12) & 4095) + 1) / 2;
        bool visible = true;
        for (int i = 0; i < columns * 2; ++i)
        {
            const auto region = read_target(surfaces[slot], width / 2, height / 2, false, 1,
                width * (i % columns) + width / 4, height * (i / columns) + height / 4);
            const auto different = std::count_if(region.begin(), region.end(), [&](uint32_t p) {
                return ((p ^ region.front()) & 0xffffff) != 0;
            });
            visible &= different > int(region.size() / 8);
        }
        local_grid_frames = visible ? local_grid_frames + 1 : 0;
        if (local_grid_frames == 2)
        {
            log << "Split-screen scanout showed " << columns * 2 << " populated views after GO.\n" << std::flush;
            local_grid_players = 0;
        }
    }
    }
    // The ten-second timer can expire mid-frame. Average only completed Xbox frames.
    if (profile_end_ms)
    {
        ++profile_frames;
        profile_completed_draws = profile_draws;
    }
    if (profiling_grid && frame_stats.profile_finished())
    {
        profiling_grid = false;
        begin_race_profile();
    }

    // When replays fall behind the Xbox clock, one presentation can cost
    // several full recordings plus the replay. Draw each guest frame directly
    // until a half-second sample leaves room for an extra view again.
    static const bool force_interp = SDL_getenv("SGT_FORCE_INTERPOLATION") != nullptr;
    const auto sample = frame_stats.take_render_sample();
    if (!interp.enabled || !frame_is_3d || !is_course_scene(cpu.rd32(0x51fc60)))
    {
        interp.direct_race = false;
        interp.late_race_sample = false;
    }
    else if (sample.interval && !force_interp && !interp.photo_active && !interp.photo_recording_frame && !interp.photo_rec)
    {
        // Require two consecutive late windows so loading the track or
        // compiling a pipeline cannot switch paths on its own.
        const auto budget = interp.guest_period_ns;
        // The direct path can shade more pixels with an upscaler. Keep
        // recording when the GPU is already using the full frame budget.
        const bool late = sample.interval > budget * 105 / 100 && sample.cpu > budget && sample.gpu < budget;
        if (was_interp_recording && !interp.direct_race && late && interp.late_race_sample)
        {
            interp.direct_race = true;
            interp.scene_active = false;
            // A queued pose may never have reached the display.
            current_camera.valid = false;
            invalidate_interpolation();
            interp.next_present_ns = 0;
            next_present = 0;
            if (SDL_getenv("SGT_LOG_TELEMETRY")) log << "Race frame budget exceeded, drawing directly.\n" << std::flush;
        }
        else if (interp.direct_race && sample.cpu && sample.cpu < budget * 65 / 100 &&
                 sample.interval < budget * 105 / 100)
        {
            interp.direct_race = false;
            if (SDL_getenv("SGT_LOG_TELEMETRY")) log << "Race frame budget recovered, resuming interpolation.\n" << std::flush;
        }
        interp.late_race_sample = late;
    }
    if (!use_gtao)
    {
        ao_frame = 0;
        ao_apply.verified = verified_parked_ao = false;
    }
    if (!use_rtgi)
    {
        rtgi_apply.verified = false;
        rtgi_frame = 0;
        rtgi_history_valid = false;
    }
    else if (!prev_use_rtgi)
    {
        ++static_cache_generation;
    }
    prev_use_rtgi = use_rtgi;
    if (!use_ssr)
    {
        ssr_frame = 0;
        ssr_history_frame = 0;
        if (xbox_ssr) xbox_ssr->reset();
    }
    if (check_geometry && previous_motion_blur != use_motion_blur)
    {
        camera_blur.verified = false;
        log << "Race camera motion blur switched " << (use_motion_blur ? "on" : "off") << ".\n" << std::flush;
    }
    ++guest_frame;
    scene_depths.clear();
    ghost_target = nullptr;
    ghost_depth_ready = false;
    filtered_scene_source = nullptr;
    filtered_scene_output = nullptr;
    shadow_casters.clear();
    shadow_casters_target = nullptr;
    rt_dynamic_mesh.clear();
    rt_dynamic_target = nullptr;
    split_shadow_viewports.clear();
    last_split_stage_slot = 0;
    // Wrap dynamic vertex/index ring buffers cleanly between frames before they cross
    // half capacity so shadow casters recorded early in a frame are never invalidated mid-frame.
    if (!mesh_mapped && mesh_capacity && mesh_cursor > mesh_capacity / 2u)
    {
        mesh_cursor = 0;
        ++mesh_generation;
    }
    if (!strip_index_mapped && strip_index_cursor > 256u * 1024u)
    {
        strip_index_cursor = 0;
        ++strip_index_generation;
    }
    frame_mirror_view = {};
    pending_dof = {};
    modern_dof_applied = false;
    player_car_dof_z = 0.f;
    player_car_dof_target = nullptr;
    cached_color_target = nullptr;
    cached_color_target_depth_ready = false;
    baseline_source = baseline_depth = nullptr;
    ssr_surface_source = ssr_surface_depth = nullptr;
    velocity_source = velocity_depth = nullptr;
    previous_camera = current_camera;
    current_camera.valid = camera_moved = camera_continuous = false;
    previous_jitter_ndc = current_jitter_ndc;
    current_jitter = {};
    current_jitter_ndc = {};
    previous_vp980 = current_vp980;
    previous_viewport_offset = current_viewport_offset;
    previous_size_scale = current_size_scale;
    previous_raster_origin = current_raster_origin;
    previous_vp980_valid = current_vp980_valid;
    current_vp980_valid = static_prev_clip_valid = false;
    std::swap(prev_draw_transforms, curr_draw_transforms);
    std::swap(prev_draw_extra, curr_draw_extra);
    cached_static_motion_epoch = 0;
    prev_motion_epoch = curr_motion_epoch;
    ++curr_motion_epoch;
    prev_car_worlds = curr_car_worlds;
    curr_car_worlds = {};
    frame_wheel_hubs = {};
    deferred_car_meshes = {};
    end_deferred_car_material();
    previous_headlights = sampled_headlights;
    sampled_headlights = {};
    frame_headlights = {};
    flush_deferred_textures(false);
    const char* preview_capture = nullptr;
    if (verified_reflections && preview_scanouts < 16 && ++preview_scanouts == 16)
        preview_capture = SDL_getenv("SGT_CAPTURE_PREVIEW_PPM");
    if (presented) ++reflection_frame;
    if (garage_capture && presented) ++garage_scanouts;
    const bool capture_hub = career_hub_capture && presented && ++career_hub_scanouts >= 30;
    const bool capture_garage = garage_capture && presented &&
        (garage_scanouts % 30 == 0 || (garage_scanouts > 30 && garage_scanouts < 60) ||
         (garage_scanouts > 360 && garage_scanouts < 390));
    const bool inspect_garage = garage_capture && presented && garage_scanouts >= 30;
    const auto read_garage_region = [&] {
        const auto& r = garage_car_region;
        return read_target(surfaces[slot], r.w, r.h, false, 1, r.x, r.y);
    };
    if (inspect_garage && !capture_garage) inspect_garage_scanout(read_garage_region(), log);
    const bool capture_due = (race_capture || hdr_capture) && presented && !scanout_blanked &&
        (race_capture_frame > 1 ? (--race_capture_frame, false) : true);
    const bool capture_race = capture_due && race_capture;
    if (capture_due) hdr_capture = nullptr;
    if (capture_race || capture_hub || capture_garage || pending_logo >= 0 || pending_movie_frame || pending_font_frame || pending_menu_frame || (pending_result_frame && presented) || preview_capture ||
        (logged_textured_draw && !verified_visible_scanout && check_gpu_clear))
    {
        const auto header = cpu.rd32(0x214f90 + 0x1a18);
        const auto extent = cpu.rd32(header + 16);
        const int width = (extent & 0xfff) + 1, height = ((extent >> 12) & 0xfff) + 1;
        auto pixels = read_target(surfaces[slot], width, height);
        if (capture_race)
        {
            std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> image(
                SDL_CreateSurfaceFrom(width, height, SDL_PIXELFORMAT_XRGB8888,
                                      pixels.data(), width * 4), SDL_DestroySurface);
            if (!image || !SDL_SavePNG(image.get(), race_capture))
                throw std::runtime_error(std::string("Cannot save race scanout: ") + SDL_GetError());
            race_capture = nullptr;
            log << "Saved race scanout.\n" << std::flush;
        }
        if (capture_garage)
        {
            if (width != 640 || height != 480) throw std::runtime_error("Unexpected My Garage scanout extent");
            const auto& r = garage_car_region;
            std::vector<uint32_t> region(r.w * r.h);
            for (int y = 0; y < r.h; ++y)
                std::copy_n(&pixels[(r.y + y) * width + r.x], r.w, &region[y * r.w]);
            if (garage_scanouts == 30 && read_garage_region() != region)
                throw std::runtime_error("Garage subregion differs from full scanout");
            inspect_garage_scanout(std::move(region), log);
        }
        const auto different = std::count_if(pixels.begin(), pixels.end(), [&](uint32_t p) {
            return ((p ^ pixels.front()) & 0xffffff) != 0;
        });
        if (pending_logo >= 0)
        {
            if (different <= width) throw std::runtime_error("Original logo hold phase presented an empty image");
            const auto* data = reinterpret_cast<const uint8_t*>(pixels.data());
            log << "Xbox logo stage " << pending_logo << " hold-frame SHA-256 "
                << sha256({data, data + pixels.size() * 4}) << '\n' << std::flush;
            checked_logos[pending_logo] = true;
            pending_logo = -1;
        }
        const char* capture = nullptr;
        // Exclude the near-black first frames of the opening fade from captures.
        if (pending_movie_frame && different > width &&
            std::count_if(pixels.begin(), pixels.end(), [](uint32_t p) {
                return ((p >> 16) & 255) >= 128 || ((p >> 8) & 255) >= 128 || (p & 255) >= 128;
            }) > width * height / 20)
        {
            log << "Xbox presented a nonuniform movie frame: " << different << " pixels differ from the corner.\n" << std::flush;
            verified_movie_frame = true;
            capture = SDL_getenv("SGT_CAPTURE_MOVIE_PPM");
        }
        pending_movie_frame = false;
        if (pending_font_frame && different > width)
        {
            captured_font_frame = true;
            capture = SDL_getenv("SGT_CAPTURE_FONT_PPM");
        }
        pending_font_frame = false;
        if (!verified_visible_scanout && different > width)
        {
            log << "Xbox presented a nonuniform boot image: " << different << " pixels differ from the corner.\n" << std::flush;
            if (!capture) capture = SDL_getenv("SGT_CAPTURE_BOOT_PPM");
            verified_visible_scanout = true;
        }
        if (pending_menu_frame && different > width)
        {
            log << "Xbox presented the interactive main menu at selection 1: "
                << different << " pixels differ from the corner.\n" << std::flush;
            verified_menu_frame = true;
            capture = SDL_getenv("SGT_CAPTURE_MENU_PPM");
        }
        if (pending_result_frame && presented && different > width)
        {
            log << (local_result_frame ? "Original local result rows presented: " : "Original Watch result row presented: ")
                << different << " RGB pixels differ from the corner.\n" << std::flush;
            verified_result_frame = true;
            pending_result_frame = false;
            capture = SDL_getenv("SGT_CAPTURE_RESULT_PPM");
        }
        pending_menu_frame = false;
        if (preview_capture) capture = preview_capture;
        std::string garage_file;
        if (capture_hub)
        {
            garage_file = std::string(career_hub_capture) + "hub-" + std::to_string(career_hub_scanouts) + ".ppm";
            capture = garage_file.c_str();
        }
        if (capture_garage)
        {
            garage_file = std::string(garage_capture) + std::to_string(garage_scanouts) + ".ppm";
            capture = garage_file.c_str();
        }
        if (capture)
        {
            std::ofstream out(capture, std::ios::binary);
            out << "P6\n" << width << ' ' << height << "\n255\n";
            for (const auto p : pixels)
            {
                const char rgb[] = {char(p >> 16), char(p >> 8), char(p)};
                out.write(rgb, sizeof(rgb));
            }
            if (!out) throw std::runtime_error("Cannot write Xbox frame capture");
            if (capture_hub && career_hub_scanouts == 59)
            {
                career_hub_capture = nullptr;
                log << "Owned career hub capture sequence finished.\n" << std::flush;
            }
            if (capture_garage && garage_scanouts == 600)
            {
                garage_capture = nullptr;
                log << "Main menu garage capture sequence finished.\n" << std::flush;
            }
        }
    }
    flip_pending = true;
    flip_read = (flip_read + 1) % flip_modulo;
    if (!logged_present)
    {
        log << "SDL presented Xbox scanout at 0x" << std::hex << address << std::dec << std::endl;
        logged_present = true;
    }
}

XboxGraphics::~XboxGraphics()
{
    stop_background_warmup();
    if (phys_host_base)
    {
        for (uint32_t p = 0; p < phys_pages; ++p)
        {
            if (page_prot[p] == 1)
            {
                protect_host_pages(phys_host_base + (size_t(p) << 12), 4096, HostPageProt::ReadWrite);
                page_prot[p] = 0;
            }
        }
    }
    for (const auto& entry : pending_swizzled_downloads)
    {
        if (entry.host_ptr && entry.bytes) protect_host_pages(entry.host_ptr, entry.bytes, HostPageProt::ReadWrite);
    }
    pending_swizzled_downloads.clear();
    for (const auto& entry : prompt_images) SDL_DestroyTexture(entry.second.owner);
    hd_texture_pack.release(device);
    semaphore_releases.clear();
    if (mirror_color) SDL_ReleaseGPUTexture(device, mirror_color);
    if (mirror_depth) SDL_ReleaseGPUTexture(device, mirror_depth);
    if (ghost_depth.texture) SDL_ReleaseGPUTexture(device, ghost_depth.texture);
    if (copy_depth_pipeline) SDL_ReleaseGPUGraphicsPipeline(device, copy_depth_pipeline);
    if (hud_background) SDL_ReleaseGPUTexture(device, hud_background);
    if (hud_limit) SDL_ReleaseGPUGraphicsPipeline(device, hud_limit);
    if (mirror_resolve) SDL_ReleaseGPUGraphicsPipeline(device, mirror_resolve);
    if (mirror_point) SDL_ReleaseGPUSampler(device, mirror_point);
    if (strip_index_buffer) SDL_ReleaseGPUBuffer(device, strip_index_buffer);
    if (strip_index_upload) SDL_ReleaseGPUTransferBuffer(device, strip_index_upload);
    if (texture_slots) SDL_ReleaseGPUBuffer(device, texture_slots);
    if (dummy_table_texture) SDL_ReleaseGPUTexture(device, dummy_table_texture);
    if (dummy_table_sampler) SDL_ReleaseGPUSampler(device, dummy_table_sampler);
    if (polygon_indices) SDL_ReleaseGPUBuffer(device, polygon_indices);
    if (mesh_buffer) SDL_ReleaseGPUBuffer(device, mesh_buffer);
    if (static_packed_vb) SDL_ReleaseGPUBuffer(device, static_packed_vb);
    if (static_expanded_vb) SDL_ReleaseGPUBuffer(device, static_expanded_vb);
    if (static_ib) SDL_ReleaseGPUBuffer(device, static_ib);
    if (static_upload) SDL_ReleaseGPUTransferBuffer(device, static_upload);
    if (shadow_argument_upload) SDL_ReleaseGPUTransferBuffer(device, shadow_argument_upload);
    if (shadow_arguments) SDL_ReleaseGPUBuffer(device, shadow_arguments);
    if (argument_upload) SDL_ReleaseGPUTransferBuffer(device, argument_upload);
    if (argument_buffer) SDL_ReleaseGPUBuffer(device, argument_buffer);
    if (draw_table_upload) SDL_ReleaseGPUTransferBuffer(device, draw_table_upload);
    if (draw_table_buffer) SDL_ReleaseGPUBuffer(device, draw_table_buffer);
    if (draw_lights_upload) SDL_ReleaseGPUTransferBuffer(device, draw_lights_upload);
    if (draw_lights_buffer) SDL_ReleaseGPUBuffer(device, draw_lights_buffer);
    if (mesh_upload) SDL_ReleaseGPUTransferBuffer(device, mesh_upload);
    if (surface_download) SDL_ReleaseGPUTransferBuffer(device, surface_download);
    if (texture_upload) SDL_ReleaseGPUTransferBuffer(device, texture_upload);
    if (visibility_target) SDL_ReleaseGPUTexture(device, visibility_target);
    if (visibility_reduce) SDL_ReleaseGPUComputePipeline(device, visibility_reduce);
    if (visibility_total) SDL_ReleaseGPUComputePipeline(device, visibility_total);
    if (visibility_groups) SDL_ReleaseGPUBuffer(device, visibility_groups);
    if (visibility_count) SDL_ReleaseGPUBuffer(device, visibility_count);
    for (const auto& report : pending_visibility_reports)
    {
        if (report.buffer) SDL_ReleaseGPUTransferBuffer(device, report.buffer);
        for (auto* query : report.queries) SDL_ReleaseGPUTransferBuffer(device, query);
    }
    pending_visibility_reports.clear();
    for (const auto& report : visibility_reports)
    {
        if (report.buffer) SDL_ReleaseGPUTransferBuffer(device, report.buffer);
        for (auto* query : report.queries) SDL_ReleaseGPUTransferBuffer(device, query);
    }
    visibility_reports.clear();
    if (active_query) SDL_ReleaseGPUTransferBuffer(device, active_query);
    for (auto* query : visibility_queries) SDL_ReleaseGPUTransferBuffer(device, query);
    for (auto* buffer : available_visibility_buffers) SDL_ReleaseGPUTransferBuffer(device, buffer);
    sgt::host::frame_generation::release_textures();
    temporal.reset();
    sgt::host::Dlss::shutdown_device(device);
    xbox_ssr.reset();
    cortao.reset();
    rtgi.reset();
    if (ssr_prepare_pipeline) SDL_ReleaseGPUComputePipeline(device, ssr_prepare_pipeline);
    for (auto* texture : {ssr_prep_depth, ssr_prep_normals[0], ssr_prep_normals[1], ssr_prep_material[0], ssr_prep_material[1], ssr_prep_baseline, ssr_zero_velocity})
        if (texture) SDL_ReleaseGPUTexture(device, texture);
    for (auto* texture : temporal_textures)
        if (texture) SDL_ReleaseGPUTexture(device, texture);
    if (temporal_prepare) SDL_ReleaseGPUGraphicsPipeline(device, temporal_prepare);
    if (rr_guides_pipeline) SDL_ReleaseGPUGraphicsPipeline(device, rr_guides_pipeline);
    if (copy_pipeline) SDL_ReleaseGPUGraphicsPipeline(device, copy_pipeline);
    if (histogram) SDL_ReleaseGPUBuffer(device, histogram);
    if (previous_exposure) SDL_ReleaseGPUTexture(device, previous_exposure);
    if (contact_pipeline) SDL_ReleaseGPUComputePipeline(device, contact_pipeline);
    if (contact_mask) SDL_ReleaseGPUTexture(device, contact_mask);
    if (sky_ibl_pipeline) SDL_ReleaseGPUComputePipeline(device, sky_ibl_pipeline);
    if (ibl_prefilter_pipeline) SDL_ReleaseGPUComputePipeline(device, ibl_prefilter_pipeline);
    if (stage_ibl_buffer) SDL_ReleaseGPUBuffer(device, stage_ibl_buffer);
    if (stage_ibl_zero_buffer) SDL_ReleaseGPUBuffer(device, stage_ibl_zero_buffer);
    if (stage_ibl_upload) SDL_ReleaseGPUTransferBuffer(device, stage_ibl_upload);
    if (dummy_ibl_cube) SDL_ReleaseGPUTexture(device, dummy_ibl_cube);
    if (prefilter_src_cube) SDL_ReleaseGPUTexture(device, prefilter_src_cube);
    if (prefiltered_env_cube) SDL_ReleaseGPUTexture(device, prefiltered_env_cube);
    if (stage_env_sampler) SDL_ReleaseGPUSampler(device, stage_env_sampler);
    if (sun_shadow_atlas) SDL_ReleaseGPUTexture(device, sun_shadow_atlas);
    if (player_shadow_map) SDL_ReleaseGPUTexture(device, player_shadow_map);
    if (point_shadow_atlas) SDL_ReleaseGPUTexture(device, point_shadow_atlas);
    if (headlight_shadow_atlas) SDL_ReleaseGPUTexture(device, headlight_shadow_atlas);
    if (shadow_compare_sampler) SDL_ReleaseGPUSampler(device, shadow_compare_sampler);
    release_course_shadow_cache();
    for (const auto& entry : shadow_depth_pipelines) if (entry.second) SDL_ReleaseGPUGraphicsPipeline(device, entry.second);
    if (clear_histogram) SDL_ReleaseGPUComputePipeline(device, clear_histogram);
    if (build_histogram) SDL_ReleaseGPUComputePipeline(device, build_histogram);
    if (race_baseline) SDL_ReleaseGPUTexture(device, race_baseline);
    if (pbr_spec_target) SDL_ReleaseGPUTexture(device, pbr_spec_target);
    if (ssr_surface_target) SDL_ReleaseGPUTexture(device, ssr_surface_target);
    if (scene_velocity) SDL_ReleaseGPUTexture(device, scene_velocity);
    if (dof_near_pre) SDL_ReleaseGPUTexture(device, dof_near_pre);
    if (dof_near_bokeh) SDL_ReleaseGPUTexture(device, dof_near_bokeh);
    if (dof_near_smooth) SDL_ReleaseGPUTexture(device, dof_near_smooth);
    if (motion_tile_compute) SDL_ReleaseGPUComputePipeline(device, motion_tile_compute);
    if (gt7_cas_fused_compute) SDL_ReleaseGPUComputePipeline(device, gt7_cas_fused_compute);
    for (auto* texture : filter_color_pool) if (texture) SDL_ReleaseGPUTexture(device, texture);
    for (auto* texture : pre_dlss_color_pool) if (texture) SDL_ReleaseGPUTexture(device, texture);
    for (auto* texture : bloom_down) if (texture) SDL_ReleaseGPUTexture(device, texture);
    for (auto* texture : bloom_up) if (texture) SDL_ReleaseGPUTexture(device, texture);
    for (auto* filter : {&temporal_output, &ssr_apply, &visible_reflection, &shafts_trace, &shafts_apply, &rtgi_apply, &headlights_apply, &contact_apply, &old_ao_geometry, &ao_apply, &ao_geometry, &camera_blur, &motion_neighbors, &motion_tiles, &race_velocity, &camera_velocity, &scene_depth, &dof_prefilter, &dof_prefilter_far, &dof_dilate_h, &dof_dilate_v, &dof_bokeh, &dof_bokeh_far, &dof_postfilter, &dof_postfilter_far, &dof_composite, &percentile, &adapt, &exposure_output, &fxaa, &bloom_extract, &bloom_filter, &bloom_composite, &tonemap, &cas, &photo_grade})
    {
        if (filter->output) SDL_ReleaseGPUTexture(device, filter->output);
        if (filter->pipeline) SDL_ReleaseGPUGraphicsPipeline(device, filter->pipeline);
    }
    for (auto* texture : display_textures) if (texture) SDL_DestroyTexture(texture);
    if (fg_hudless_target) SDL_DestroyTexture(fg_hudless_target);
    if (fg_hudless_display) SDL_DestroyTexture(fg_hudless_display);
    if (fg_hudless_scene) SDL_ReleaseGPUTexture(device, fg_hudless_scene);
    for (auto* texture : fg_retired_scenes) if (texture) SDL_ReleaseGPUTexture(device, texture);
    if (fg_depth) SDL_ReleaseGPUTexture(device, fg_depth);
    if (fg_motion) SDL_ReleaseGPUTexture(device, fg_motion);
    if (fg_prepare_pipeline) SDL_ReleaseGPUGraphicsPipeline(device, fg_prepare_pipeline);
    if (fg_hud_mask) SDL_ReleaseGPUTexture(device, fg_hud_mask);
    if (fg_hud_pipeline) SDL_ReleaseGPUGraphicsPipeline(device, fg_hud_pipeline);
    for (const auto& entry : clear_pipelines) if (entry.second) SDL_ReleaseGPUGraphicsPipeline(device, entry.second);
    if (screen_pipeline) SDL_ReleaseGPUGraphicsPipeline(device, screen_pipeline);
    if (replay_depth_pipeline) SDL_ReleaseGPUGraphicsPipeline(device, replay_depth_pipeline);
    for (const auto& entry : textured_pipelines) if (entry.second) SDL_ReleaseGPUGraphicsPipeline(device, entry.second);
    for (const auto& entry : texture_samplers) if (entry.second) SDL_ReleaseGPUSampler(device, entry.second);
    for (const auto& entry : sampled_textures)
    {
        if (entry.second.texture) SDL_ReleaseGPUTexture(device, entry.second.texture);
        if (entry.second.glyph) SDL_ReleaseGPUTexture(device, entry.second.glyph);
        if (entry.second.hd_sprite) SDL_ReleaseGPUTexture(device, entry.second.hd_sprite);
    }
    for (const auto& entry : greek_font_atlases)
    {
        if (entry.second.gpu) SDL_ReleaseGPUTexture(device, entry.second.gpu);
    }
    for (const auto& entry : custom_sprite_textures)
    {
        if (entry.second.gpu) SDL_ReleaseGPUTexture(device, entry.second.gpu);
    }
    for (const auto& entry : preview_cubes) if (entry.second.texture) SDL_ReleaseGPUTexture(device, entry.second.texture);
    if (screen_sampler) SDL_ReleaseGPUSampler(device, screen_sampler);
    for (const auto& entry : feedback_copies) if (entry.second) SDL_ReleaseGPUTexture(device, entry.second);
    for (auto* surface : surfaces) if (surface) SDL_ReleaseGPUTexture(device, surface);
    for (const auto& entry : offscreen_surfaces) SDL_ReleaseGPUTexture(device, entry.second);
    release_interpolation_resources();
}

void XboxGraphics::release_enhanced_resources()
{
    invalidate_interpolation();
    submit_draws();
    SDL_WaitForGPUIdle(device);
    temporal.reset();
    xbox_ssr.reset();
    cortao.reset();
    rtgi.reset();
    xbox_ssr_width = xbox_ssr_height = 0;
    ssr_history_frame = 0;
    for (auto** tex : {&ssr_prep_depth, &ssr_prep_normals[0], &ssr_prep_normals[1], &ssr_prep_material[0], &ssr_prep_material[1], &ssr_prep_baseline, &ssr_zero_velocity})
    {
        if (*tex)
        {
            SDL_ReleaseGPUTexture(device, *tex);
            *tex = nullptr;
        }
    }
    ssr_prep_index = 0;
    for (auto*& tex : temporal_textures)
    {
        if (tex)
        {
            SDL_ReleaseGPUTexture(device, tex);
            tex = nullptr;
        }
    }
    temporal_width = temporal_height = 0;
    for (auto** tex : {&sun_shadow_atlas, &player_shadow_map, &point_shadow_atlas, &headlight_shadow_atlas,
                       &contact_mask, &race_baseline, &pbr_spec_target, &ssr_surface_target, &scene_velocity,
                       &dof_near_pre, &dof_near_bokeh, &dof_near_smooth})
    {
        if (*tex)
        {
            SDL_ReleaseGPUTexture(device, *tex);
            *tex = nullptr;
        }
    }
    contact_width = contact_height = 0;
    baseline_width = baseline_height = 0;
    pbr_spec_width = pbr_spec_height = 0;
    ssr_surface_width = ssr_surface_height = 0;
    velocity_width = velocity_height = 0;
    dof_near_width = dof_near_height = 0;
    release_course_shadow_cache();
    for (auto*& tex : filter_color_pool)
    {
        if (tex)
        {
            SDL_ReleaseGPUTexture(device, tex);
            tex = nullptr;
        }
    }
    filter_color_pool_w = filter_color_pool_h = 0;
    for (auto*& tex : pre_dlss_color_pool)
    {
        if (tex)
        {
            SDL_ReleaseGPUTexture(device, tex);
            tex = nullptr;
        }
    }
    pre_dlss_color_pool_w = pre_dlss_color_pool_h = 0;
    for (auto*& tex : bloom_down)
    {
        if (tex)
        {
            SDL_ReleaseGPUTexture(device, tex);
            tex = nullptr;
        }
    }
    for (auto*& tex : bloom_up)
    {
        if (tex)
        {
            SDL_ReleaseGPUTexture(device, tex);
            tex = nullptr;
        }
    }
    bloom_width = bloom_height = 0;
    for (auto* filter : {&temporal_output, &ssr_apply, &visible_reflection, &shafts_trace, &shafts_apply,
                         &rtgi_apply,
                         &headlights_apply, &contact_apply, &old_ao_geometry,
                         &ao_apply, &ao_geometry, &camera_blur, &motion_neighbors,
                         &motion_tiles, &race_velocity, &camera_velocity, &scene_depth, &dof_prefilter,
                         &dof_prefilter_far, &dof_dilate_h, &dof_dilate_v, &dof_bokeh, &dof_bokeh_far,
                         &dof_postfilter, &dof_postfilter_far, &dof_composite, &percentile, &adapt,
                         &exposure_output, &fxaa, &bloom_extract, &bloom_filter, &bloom_composite,
                         &tonemap, &cas, &photo_grade})
    {
        if (filter->output)
        {
            SDL_ReleaseGPUTexture(device, filter->output);
            filter->output = nullptr;
        }
        filter->width = filter->height = 0;
    }
    filtered_scene_source = filtered_scene_output = nullptr;
    filtered_scene_revision = filtered_scene_frame = 0;
    geom_frame = ao_frame = 0;
    ao_history_valid = false;
}

void XboxGraphics::reserve_push_buffer(Cpu& cpu, XboxVirtualMemory& memory)
{
    guest_memory = &memory;
    vertex_pages.fill({});
    vertex_page_revision = memory.dma_mapping_revision();
    // Reserve the GPU command arena at the top of the virtual retail RAM.
    const auto base = memory.allocate_contiguous(cpu, push_capacity + 4096, (64u << 20) - push_capacity - 4096, 0x03ffffff, 4096);
    if (!base) throw std::runtime_error("Cannot reserve Xbox GPU command arena");
    push_base = base;
}

uint32_t XboxGraphics::create_device(Cpu& cpu, std::ostream& log)
{
    const auto object = cpu.r[1], pp = cpu.rd32(cpu.r[4] + 4);
    const auto buffers = cpu.rd32(pp + 12);
    if (object != 0x214f90 || !buffers || buffers > 2 || surfaces[0])
        return cpu.stop(cpu.eip, "Unsupported Xbox D3D presentation configuration");
    const uint32_t colors = buffers + 1;
    flip_modulo = colors;
    struct Request
    {
        XboxGraphics& graphics;
        std::array<SDL_GPUTextureCreateInfo, 4> desc{};
        std::string error;
    } request{*this};
    std::array<uint32_t, 4> headers{};
    for (unsigned i = 0; i < 4; ++i)
    {
        const bool depth = i == 3;
        if (!depth && i >= colors) continue;
        const auto header = cpu.rd32(pp + 0x34 + i * 4);
        if (!header && depth && !cpu.rd32(pp + 0x20)) continue;
        if (!header || (cpu.rd32(header) & 0x70000) != 0x50000)
            return cpu.stop(cpu.eip, "Xbox presentation surface header");
        const auto format = (cpu.rd32(header + 12) >> 8) & 255;
        if (format != (depth ? 0x2eu : 0x12u))
            throw std::runtime_error("Unhandled Xbox presentation surface format " + std::to_string(format));
        headers[i] = header;
        const auto extent = cpu.rd32(header + 16);
        surface_addresses[i] = cpu.rd32(header + 4);
        surface_extents[i] = extent;
        surface_pitches[i] = ((extent >> 24) + 1) * 64;
        auto& desc = request.desc[i];
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = depth ? SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT : rgba_target_format;
        desc.usage = depth ? SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER :
            SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        desc.width = (extent & 0xfff) + 1;
        desc.height = ((extent >> 12) & 0xfff) + 1;
        desc.layer_count_or_depth = 1;
        desc.num_levels = 1;
        desc.sample_count = SDL_GPU_SAMPLECOUNT_1;
    }
    if (!device) throw std::runtime_error("Xbox D3D presentation requires an SDL GPU renderer");
    const auto allocate = [](void* data)
    {
        auto& r = *static_cast<Request*>(data);
        auto& g = r.graphics;
        for (size_t i = 0; i < r.desc.size(); ++i)
        {
            auto desc = r.desc[i];
            if (!desc.width) continue;
            if (i == 3 && !SDL_GPUTextureSupportsFormat(g.device, desc.format, desc.type, desc.usage))
                desc.format = SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
            r.desc[i].format = desc.format;
            const auto limit = SDL_GetNumberProperty(SDL_GetRendererProperties(g.renderer),
                                                      SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER, 0);
            if (limit > 0 && uint64_t((std::max)(desc.width, desc.height)) * g.render_scale > uint64_t(limit))
            {
                r.error = "Selected render resolution exceeds the GPU texture size limit";
                break;
            }
            desc.width *= g.render_scale;
            desc.height *= g.render_scale;
            g.surfaces[i] = SDL_CreateGPUTexture(g.device, &desc);
            if (!g.surfaces[i])
            {
                r.error = SDL_GetError();
                break;
            }
            g.target_scales.emplace(g.surfaces[i], g.render_scale);
            if (i == 3) continue;
            if (g.float_scene) g.hdr_surfaces.insert(g.surfaces[i]);
            const auto props = SDL_CreateProperties();
            if (props && SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB) &&
                SDL_SetPointerProperty(props, SDL_PROP_TEXTURE_CREATE_GPU_TEXTURE_POINTER, g.surfaces[i]) &&
                SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, g.float_scene ? SDL_PIXELFORMAT_RGBA64_FLOAT : SDL_PIXELFORMAT_BGRA32) &&
                SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, desc.width) &&
                SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, desc.height))
                g.display_textures[i] = SDL_CreateTextureWithProperties(g.renderer, props);
            if (props) SDL_DestroyProperties(props);
            if (!g.display_textures[i] || !SDL_SetTextureBlendMode(g.display_textures[i], SDL_BLENDMODE_NONE))
            {
                r.error = SDL_GetError();
                break;
            }
        }
    };
    if (!SDL_RunOnMainThread(allocate, &request, true))
        throw std::runtime_error(SDL_GetError());
    if (!request.error.empty()) throw std::runtime_error("Creating Xbox GPU surface: " + request.error);
    color_target = surfaces[0];
    cache_color_binding();
    depth_target = surfaces[3];
    display_depth_format = depth_format = request.desc[3].format;
    // 0x20a580 copies the supplied headers into the D3D device, takes a
    // resource reference and binds the first color and depth surfaces.
    cpu.wr32(object + 0x1a10, colors);
    for (unsigned i = 0; i < 4; ++i)
    {
        if (!headers[i]) continue;
        const auto copy = object + 0x1a24 + i * 24;
        std::memcpy(cpu.host(copy), cpu.host(headers[i]), 24);
        cpu.wr32(copy, cpu.rd32(copy) + 1);
        cpu.wr32(object + 0x1a14 + i * 4, copy);
    }
    cpu.wr32(object + 0x1a04, cpu.rd32(object + 0x1a14));
    cpu.wr32(object + 0x1a08, cpu.rd32(object + 0x1a20));
    // Device creation reaches SDK helper 0x20b260 after setting the total and segment sizes.
    push_bytes = cpu.rd32(0x217740);
    const auto segment = cpu.rd32(0x21773c);
    if (!push_bytes || push_bytes > push_capacity || segment < 0x400 || segment > push_bytes || (segment & 3))
    {
        log << "Xbox push-buffer bytes " << push_bytes << ", segment " << segment << '\n';
        cpu.stop(cpu.eip, "Xbox push-buffer dimensions");
    }
    get = push_base;
    const auto dma = push_base + push_capacity;
    cpu.wr32(object + 0x1c20, dma);
    cpu.wr32(dma + 0x40, get & 0x0fffffff);
    cpu.wr32(dma + 0x44, get & 0x0fffffff);
    // 0x20ab20 allocates three adjacent 32-byte semaphore/notification areas.
    const auto notifications = dma + 0x100;
    cpu.wr32(object + 0x2488, notifications);
    cpu.wr32(object + 0x30, notifications);
    cpu.wr32(object + 0x248c, notifications + 0x40);
    cpu.wr32(object + 0x2490, notifications + 0x20);
    cpu.wr32(object, get);
    cpu.wr32(object + 4, push_base + segment - 0x204);
    cpu.wr32(object + 0x24, push_base);
    cpu.wr32(object + 0x28, push_base + push_bytes);
    cpu.wr32(object + 0x2c, 5);
    cpu.wr32(notifications, 3);
    uint32_t fence_slots = 2;
    while (uint64_t(fence_slots) * segment < push_bytes) fence_slots *= 2;
    if (fence_slots * 8 > 0xe00) cpu.stop(cpu.eip, "Xbox push-buffer fence table size");
    cpu.wr32(object + 0x38, fence_slots - 1);
    cpu.wr32(object + 0x48, dma + 0x200);
    cpu.wr32(object + 0x954, request.desc[0].width);
    cpu.wr32(object + 0x958, request.desc[0].height);
    cpu.wrf32(object + 0x95c, 1.0f);
    cpu.wrf32(object + 0x960, 1.0f);
    const auto sample_mode = cpu.rd32(pp + 16) ? cpu.rd32(pp + 16) : 0x11u;
    if (sample_mode != 0x11) cpu.stop(cpu.eip, "Xbox multisampled presentation surface");
    cpu.wr32(object + 0x196c, sample_mode);
    cpu.wrf32(object + 0x96c, float((sample_mode >> 4) & 15));
    cpu.wrf32(object + 0x970, float(sample_mode & 15));
    // 0x20a380 supplies the retail identity matrix to transform slots 0 through 9
    // and sets both screen-space offsets to the SDK's rasterization bias.
    auto dirty = cpu.rd32(0x214ae8);
    for (unsigned i = 0; i < 10; ++i)
    {
        std::memcpy(cpu.host(object + 0xc60 + 64 * i), cpu.host(0x212c88), 64);
        dirty |= cpu.rd32(0x212c50 + 4 * i);
    }
    cpu.wr32(0x214ae8, dirty | 0x200);
    // Deferred texture-stage constants are a table of bytes in this XBE.
    // The original default combiner modulates stage 0 and disables stages 1 through 3.
    for (unsigned stage = 0; stage < 4; ++stage)
        for (unsigned state = 0; state < 0x16; ++state)
            cpu.wr32(0x214af0 + stage * 128 + state * 4, cpu.rd8(0x213068 + state));
    cpu.wr32(0x214b20, 4);
    cpu.wr32(0x214b30, 2);
    cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | 0x480f);
    // 0x20a380 initializes these cached D3D states from the retail default
    // table. The checking dialog restores front/back fill and two-sided
    // lighting through 0x204940. 0x205140 uses the line and sample states.
    // D3DRS_FRONTFACE (0x92 -> 0x900 CW) and D3DRS_CULLMODE (0x93 -> 0x901 CCW)
    // must match 0x20a380 so D3DDevice_SetRenderState_CullMode(0x901) (used by
    // 0x1794f0 for fontpack.afs text quads) keeps clockwise quads instead of culling them.
    for (const unsigned state : {0x8bu, 0x8cu, 0x8du, 0x92u, 0x93u, 0x98u, 0x99u, 0x9du, 0x9eu})
        cpu.wr32(0x214cf0 + state * 4, cpu.rd32(0x213088 + (state - 0x39) * 4));
    const auto default_front = cpu.rd32(0x214f38);
    const auto default_cull = cpu.rd32(0x214f3c);
    rasterizer.front_face = default_front == 0x900 ? SDL_GPU_FRONTFACE_CLOCKWISE : SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    cull_enabled = default_cull != 0;
    cull_face = default_cull != default_front ? SDL_GPU_CULLMODE_BACK : SDL_GPU_CULLMODE_FRONT;
    rasterizer.cull_mode = cull_enabled ? cull_face : SDL_GPU_CULLMODE_NONE;
    // SetRenderStateNotInline caches the simple states too. The game saves
    // and restores COLORWRITEENABLE across its inline draws.
    for (unsigned state = 0x39; state <= 0x52; ++state)
        cpu.wr32(0x214cf0 + state * 4, cpu.rd32(0x213088 + (state - 0x39) * 4));
    depth_stencil.compare_op = comparison(cpu.rd32(0x213088)); // Default D3DRS_ZFUNC.
    blend.color_blend_op = blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    // Deferred point state is consumed together by D3D_LazySetPointParams.
    for (unsigned state = 0x74; state <= 0x7b; ++state)
    {
        cpu.wr32(0x214cf0 + state * 4, cpu.rd32(0x213088 + (state - 0x39) * 4));
        cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | cpu.rd32(0x29a828 + state * 4));
    }
    cpu.wr32(object + 8, cpu.rd32(object + 8) | 2);
    cpu.wrf32(object + 0x93c, 1.0f);
    cpu.wrf32(object + 0x940, 1.0f);
    cpu.wrf32(object + 0x944, 1.0f);
    cpu.wr32(object + 0xef8, cpu.rd32(0x212bd4));
    cpu.wr32(object + 0xefc, cpu.rd32(0x212bd4));
    if (headers[3]) cpu.wr32(object + 0x948, 0x4b7fffff); // D24S8: 0x20c77f.
    // The SDK ends device creation with SetVertexShader(D3DFVF_XYZ).
    constexpr uint32_t fvf = 0x217620;
    cpu.wr32(object + 0x794, fvf);
    cpu.wr32(object + 0x798, 2);
    for (int i = 0; i < 16; ++i) cpu.wr32(fvf + 0x1c + 16 * i, i ? 2 : 0x32);
    cpu.wr32(object + 0x1970, cpu.rd32(pp + 0x14));
    cpu.wr32(0x214eec, cpu.rd32(pp + 0x30));
    const auto requested_hz = cpu.rd32(pp + 0x2c);
    display_refresh_hz = requested_hz == 50 ? 50u : 60u;
    // The last Clear in 0x20ab20 initializes depth to 1 (0 in reversed-Z) and stencil to 0.
    if (surfaces[3])
    {
        SDL_GPUDepthStencilTargetInfo target{};
        target.texture = surfaces[3];
        target.clear_depth = display_reversed_depth() ? 0.0f : 1.0f;
        target.load_op = target.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
        target.store_op = target.stencil_store_op = SDL_GPU_STOREOP_STORE;
        auto* commands = acquire_commands();
        if (!commands) throw std::runtime_error(SDL_GetError());
        auto* pass = SDL_BeginGPURenderPass(commands, nullptr, 0, &target);
        if (!pass)
        {
            const std::string error = SDL_GetError();
            SDL_CancelGPUCommandBuffer(commands);
            throw std::runtime_error(error);
        }
        SDL_EndGPURenderPass(pass);
        if (!SDL_SubmitGPUCommandBuffer(commands)) throw std::runtime_error(SDL_GetError());
    }
    log << "SDL scanout render target " << request.desc[0].width * render_scale << "x"
        << request.desc[0].height * render_scale << " (" << render_scale << "x).\n";
    log << "Xbox D3D created " << colors << " SDL color surfaces at " << request.desc[0].width
        << "x" << request.desc[0].height << ", depth " << request.desc[3].width << "x"
        << request.desc[3].height << " on " << SDL_GetGPUDeviceDriver(device) << ".\n";
    {
        const auto dev_props = SDL_GetGPUDeviceProperties(device);
        const auto ren_props = SDL_GetRendererProperties(renderer);
        auto* win = SDL_GetRenderWindow(renderer);
        const int sc_fmt = win ? int(SDL_GetGPUSwapchainTextureFormat(device, win)) : -1;
        const int out_cs = int(SDL_GetNumberProperty(ren_props, SDL_PROP_RENDERER_OUTPUT_COLORSPACE_NUMBER, 0));
        log << "Xbox GPU caps: float_scene=" << int(float_scene)
            << ", hdr_output=" << int(hdr_output)
            << ", swapchain_fmt=" << sc_fmt
            << ", output_colorspace=" << out_cs
            << ", gpu_upload_heap=" << int(SDL_GetBooleanProperty(dev_props, "sgt.d3d12.gpu_upload_heap", false))
            << ", mapped_draw=" << int(create_mapped_draw != nullptr)
            << ", driver=" << SDL_GetGPUDeviceDriver(device)
            << ", scale=" << render_scale << ", upscaler=" << temporal_provider << "/" << temporal_mode
            << ", vram_mb=" << dedicated_vram_mb
            << ", low_vram=" << int(low_vram)
            << ", unrestricted_copy_pitch=" << int(SDL_GetBooleanProperty(dev_props, "sgt.d3d12.unrestricted_copy_pitch", false))
            << ", blit_shaders_ok=" << int(SDL_GetBooleanProperty(dev_props, "sgt.d3d12.blit_shaders_ok", false))
            << ", tearing=" << int(SDL_GetBooleanProperty(dev_props, "sgt.d3d12.supports_tearing", false))
            << ", sc=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.sc_width", 0)
            << "x" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.sc_height", 0)
            << " dxgi_fmt=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.sc_dxgi_fmt", -1)
            << " bufs=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.sc_buffers", 0)
            << " effect=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.sc_effect", -1)
            << " flags=0x" << std::hex << SDL_GetNumberProperty(dev_props, "sgt.d3d12.sc_flags", 0) << std::dec
            << " pmode=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.sc_present_mode", -1)
            << ".\n" << std::flush;
    }
    const unsigned warm_w = (std::max)(request.desc[0].width, request.desc[3].width) * render_scale;
    const unsigned warm_h = (std::max)(request.desc[0].height, request.desc[3].height) * render_scale;
    if (warm_w && warm_h && use_mirror && temporal_provider != "off")
        start_temporal_async(warm_w, warm_h);
    cpu.r[0] = 0;
    const auto caller = cpu.pop32();
    cpu.r[4] += 4;
    return caller;
}

uint32_t XboxGraphics::wait_for_idle(Cpu& cpu, std::ostream& log)
{
    if (profile_end_ms) ++profile_host_idle;
    submit_draws();
    if (!SDL_WaitForGPUIdle(device)) throw std::runtime_error(SDL_GetError());
    retire_semaphores(cpu, log, true);
    return cpu.pop32();
}

uint32_t XboxGraphics::kick_off(Cpu& cpu, std::ostream& log)
{
    if (profile_end_ms) ++profile_kicks;
    const auto object = cpu.r[1];
    if (object != 0x214f90 || (cpu.rd32(object + 8) & 0x2004) || cpu.rd32(0x214ae0))
        return cpu.stop(cpu.eip, "Xbox deferred or debug GPU kick-off");
    consume_commands(cpu, log);
    const auto sp = cpu.r[4], caller = cpu.rd32(sp);
    // MakeRequestedSpace sets the indexed-fence bit and kicks the ring before
    // returning through BeginStateBig. Both return sequences only restore
    // registers. The indexed SDK continuation can append to the same GPU list.
    const auto allocator = caller == 0x20b9c9 ? cpu.rd32(sp + 16) : 0;
    const auto resume = allocator == 0x20ba40 ? cpu.rd32(sp + 32) :
                        allocator == 0x20b9fe ? cpu.rd32(sp + 28) : 0;
    if (!separate_indexed_kick && pending_draws && allocator == 0x20ba40 &&
        (resume == 0x207923 || resume == 0x207aae) && cpu.r[6] == object &&
        (cpu.rd32(object + 8) & 0x1000) && !fragmented_strip)
    {
        publish_dma_cursor(cpu, object);
        cpu.r[0] = cpu.rd32(object); // MOV EAX,[ESI] at 0x20b9c9
        cpu.r[7] = cpu.rd32(sp + 4);
        cpu.r[1] = cpu.rd32(sp + 12);
        cpu.r[6] = cpu.rd32(sp + 28); // POP ESI at 0x20ba40
        cpu.r[4] = sp + 40;
        cpu.eip = resume;
        auto next = draw_indexed_vertices(cpu, log);
        // A bulk copy can reserve its final short tail directly. Consume only
        // that tail here; another ring refill returns to the regular dispatcher.
        if (next == 0x207aae && cpu.rd32(cpu.r[5] + 12) < 1022)
        {
            cpu.eip = next;
            next = draw_indexed_vertices(cpu, log);
        }
        if (profile_end_ms) ++profile_combined_indexed_kicks;
        return next;
    }
    publish_dma_cursor(cpu, object);
    return cpu.pop32();
}

void XboxGraphics::publish_dma_cursor(Cpu& cpu, uint32_t object)
{
    // Retail KickOff publishes PUT after the write-combined command memory.
    // GET records what the SDL consumer fetched. The semaphore tracks completion.
    cpu.wr32(cpu.r[4] - 4, cpu.r[6]); // PUSH ESI, restored before RET.
    cpu.r[1] = cpu.rd32(object + 0x1c20);
    cpu.r[2] = cpu.rd32(object) & 0x0fffffff;
    cpu.wr32(cpu.r[1] + 0x40, cpu.r[2]);
    cpu.wr32(cpu.r[1] + 0x44, get & 0x0fffffff);
    cpu.r[0] = 0; // The admitted non-debug path ends with TEST EAX,EAX.
    x86_compare_flags<4>(cpu, 0, 0);
}

void XboxGraphics::consume_texture_factor(Cpu& cpu, std::ostream& log, uint32_t ring, uint32_t factor)
{
    if (cpu.rd32(0x214f88) == 0x214f90 && get == ring && !fragmented_strip && push_bytes &&
        ring >= push_base && !(ring & 3) && uint64_t(ring) + 68 <= uint64_t(push_base) + push_bytes &&
        cpu.rd32(0x214f90) == ring + 68)
    {
        // The SDK broadcasts the same constant to both inputs of all eight combiners.
        for (auto& stage : combiners)
        {
            set_combiner_word(stage.factor0, factor);
            stage.factor1 = factor;
        }
        get += 68;
        if (profile_end_ms) ++profile_factor_packets;
    }
    consume_commands(cpu, log);
}

void XboxGraphics::consume_texture_coordinates(Cpu& cpu, std::ostream& log, uint32_t stage,
                                              bool generated, uint32_t generator, uint32_t ring)
{
    const uint32_t bytes = generated ? 24 : 16;
    if (cpu.rd32(0x214f88) == 0x214f90 && stage < texture_units.size() && !fragmented_strip &&
        get == ring && push_bytes && ring >= push_base && !(ring & 3) &&
        uint64_t(ring) + bytes <= uint64_t(push_base) + push_bytes && cpu.rd32(0x214f90) == ring + bytes)
    {
        // The optional packed attribute is (0, 0, 0, 1). The SDK then sets
        // S, T and R generation together, leaving the Q register untouched.
        if (generated) vertex_attributes[9 + stage] = {0, 0, 0, 1};
        std::fill_n(texture_units[stage].texgen.begin(), 3, generator);
        get += bytes;
        if (profile_end_ms) ++profile_texgen_packets;
    }
    consume_commands(cpu, log);
}

uint32_t XboxGraphics::bind_texture(Cpu& cpu, std::ostream& log)
{
    const auto sp = cpu.r[4], stage = cpu.rd32(sp + 4), texture = cpu.rd32(sp + 8);
    const auto device_address = cpu.rd32(0x214f88);
    cpu.r[4] -= 8;
    x86_compare_flags<4>(cpu, sp, 8);
    if (device_address != 0x214f90 || stage >= texture_units.size() || !push_bytes || fragmented_strip)
        return 0x206753;

    const auto ring = cpu.rd32(device_address), slot = device_address + stage * 4;
    const auto previous = cpu.rd32(slot + 0xf88);
    // Resource destruction and ring wrap can run callbacks before the packet is written.
    if (ring != get || ring >= cpu.rd32(device_address + 4) || ring < push_base || (ring & 3) ||
        uint64_t(ring) + 36 > uint64_t(push_base) + push_bytes ||
        (previous && !((cpu.rd32(previous) - 0x80000) & 0x78ffff)))
        return 0x206753;

    cpu.wr32(sp - 12, cpu.r[3]);
    cpu.wr32(sp - 16, cpu.r[5]);
    cpu.wr32(sp - 20, cpu.r[6]);
    cpu.wr32(sp - 8, device_address);
    cpu.wr32(sp - 4, previous);
    if (previous)
    {
        const auto references = cpu.rd32(previous) - 0x80000;
        cpu.wr32(previous + 8, cpu.rd32(device_address + 0x2c));
        cpu.wr32(previous, references);
        cpu.r[1] = references;
    }
    cpu.wr32(slot + 0xf88, texture);
    const auto base = 0x1b00u + stage * 64;
    auto cursor = ring;
    const auto word = [&](uint32_t value) { cpu.wr32(cursor, value); cursor += 4; };
    const auto reg = [&](uint32_t offset, uint32_t value) {
        word(0x40000 + base + offset);
        word(value);
        set_texture_register(cpu, base + offset, value, false);
    };
    if (!texture)
    {
        reg(12, 0);
        cpu.r[2] = 0x40000 + base + 12;
        cpu.wr32(slot + 12, 0x80000000);
        cpu.r[0] = cpu.rd32(0x214ae8) | 0x4800;
        cpu.wr32(0x214ae8, cpu.r[0]);
    }
    else
    {
        cpu.wr32(texture, cpu.rd32(texture) + 0x80000);
        cpu.wr32(sp - 24, cpu.r[7]);
        const auto address = cpu.rd32(texture + 4), format = cpu.rd32(texture + 12);
        word(0x80000 + base);
        word(address);
        word(format);
        set_texture_register(cpu, base, address, false);
        set_texture_register(cpu, base + 4, format, false);
        cpu.r[2] = address;
        if (const auto extent = cpu.rd32(texture + 16))
        {
            const auto height = ((extent >> 12) & 4095) + 1;
            cpu.wr32(sp + 4, height);
            cpu.r[2] = ((extent >> 24) + 1) << 22;
            reg(16, cpu.r[2]);
            reg(28, (((extent & 4095) + 1) << 16) | height);
        }
        cpu.r[0] = format & 0x20f4;
        cpu.r[1] = cpu.rd32(slot + 12);
        if (cpu.r[1] != cpu.r[0])
        {
            if (cpu.r[0] & 0x2000)
            {
                cpu.r[0] &= ~0x2000u;
                const auto type = format & 0xff00;
                if (type >= 0x2a00 && type <= 0x3100) cpu.r[0] |= 0x40000000;
            }
            cpu.wr32(slot + 12, cpu.r[0]);
            cpu.r[1] = cpu.rd32(0x214ae8) | 0x4000;
            cpu.wr32(0x214ae8, cpu.r[1]);
            cpu.r[0] = previous;
            if (!previous)
            {
                reg(12, cpu.rd32(slot + 0x774));
                cpu.r[0] = cpu.r[1] | 0x800;
                cpu.wr32(0x214ae8, cpu.r[0]);
            }
        }
    }
    // No draw can observe an intermediate register in this SDK binding.
    resolve_texture_target(texture_units[stage]);
    get = cursor;
    cpu.wr32(device_address, cursor);
    if (profile_end_ms) ++profile_sdk_texture_binds;
    // Both successful SDK paths restore ESP with ADD ESP, 8 and return two arguments.
    const auto locals = cpu.r[4];
    cpu.r[4] = sp;
    x86_compare_flags<4>(cpu, sp, 0u);
    cpu.cf = sp < locals;
    cpu.af = ((locals ^ 8u ^ sp) >> 4) & 1;
    cpu.of = ((locals ^ sp) & (8u ^ sp)) >> 31;
    const auto caller = cpu.pop32();
    cpu.r[4] += 8;
    consume_commands(cpu, log);
    return caller;
}

uint32_t XboxGraphics::write_surface_bindings(Cpu& cpu)
{
    const auto sp = cpu.r[4], ring = cpu.r[2], device_address = cpu.r[7];
    const auto header = cpu.rd32(sp + 0x20);
    cpu.r[0] = header;
    if (device_address != 0x214f90 || cpu.r[6] || cpu.r[5] != 0x40100 || cpu.r[3] != 0x40110 ||
        cpu.rd32(sp + 0x14) != 2 || !push_bytes || ring != cpu.rd32(device_address) ||
        ring < push_base || (ring & 3) || uint64_t(ring) + 192 > uint64_t(push_base) + push_bytes)
        return 0x205ea4;

    const auto extent = cpu.rd32(header + 0x10);
    uint32_t pitch = ((extent >> 24) + 1) * 64;
    if (!extent)
    {
        const auto descriptor = cpu.rd32(header + 12);
        const unsigned width = 1u << ((descriptor >> 20) & 15);
        const unsigned format = (descriptor >> 8) & 255;
        if (format == 12) pitch = width * 2;
        else if (format == 14 || format == 15) pitch = width * 4;
        else pitch = (cpu.rd8(0x212ae0 + format) & 0x3c) * width / 8;
    }
    const auto words = surface_binding((cpu.rd32(device_address + 0x94c) << 16) | (pitch & 0xffff),
                                       cpu.rd32(sp + 0x18), cpu.rd32(sp + 0x10));
    std::memcpy(cpu.host(ring), words.data(), sizeof(words));
    std::memcpy(cpu.host(ring + sizeof(words)), words.data(), sizeof(words));
    cpu.r[2] += 2 * sizeof(words);
    cpu.wr32(sp + 0x14, 0);
    cpu.r[0] = 0;
    cpu.r[1] = device_address;
    // DEC 1 leaves a zero result. The preceding ring increment cannot wrap.
    x86_compare_flags<4>(cpu, 1, 1);
    // 0x205010 appends the raster control word to this reservation. The SDK
    // then publishes depth and stencil enable, and optionally a flip stall.
    const auto control_ring = cpu.r[2];
    if (uint64_t(control_ring) + 32 > uint64_t(push_base) + push_bytes ||
        (uint64_t(control_ring) < uint64_t(sp) + 40 && uint64_t(control_ring) + 32 > sp - 12u))
        return 0x205f85;
    cpu.wr32(sp - 4, 0x205f8a);
    cpu.wr32(sp - 8, cpu.r[6]);
    uint32_t control = cpu.rd32(0x214f70) ? 0x10100001 : 0x100001;
    if (cpu.rd32(0x214f2c) == 2) control |= 0x10000;
    const auto depth_header = cpu.rd32(device_address + 0x1a08);
    if (depth_header)
    {
        const auto format = cpu.rd8(depth_header + 13);
        if (format >= 0x2b && format <= 0x31 && (format & 1)) control |= 0x1000;
    }
    cpu.wr32(control_ring, 0x40290);
    cpu.wr32(control_ring + 4, control);
    const auto depth_test = cpu.rd32(0x214f2c) && cpu.rd32(device_address + 0x1a08);
    cpu.wr32(control_ring + 8, 0x4030c);
    cpu.wr32(control_ring + 12, depth_test);
    const auto stencil_test = cpu.rd32(0x214f30) && cpu.rd32(device_address + 0x1a08);
    cpu.wr32(control_ring + 16, 0x4032c);
    cpu.wr32(control_ring + 20, stencil_test);

    auto cursor = control_ring + 24;
    cpu.r[1] = cpu.rd32(device_address + 8);
    x86_compare_flags<1>(cpu, (cpu.r[1] >> 8) & 1u, 0);
    if (!cpu.zf)
    {
        cpu.r[2] = cpu.rd32(sp + 0x20);
        x86_compare_flags<4>(cpu, cpu.r[2], cpu.rd32(device_address + 0x1a14));
        if (cpu.zf)
        {
            cpu.wr32(device_address + 8, cpu.r[1] & ~0x100u);
            cpu.wr32(cursor, 0x40130);
            cpu.wr32(cursor + 4, 0);
            const auto previous = cursor;
            cursor += 8;
            x86_compare_flags<4>(cpu, cursor, 0);
            cpu.cf = cursor < previous;
            cpu.of = ((previous ^ cursor) & (8u ^ cursor)) >> 31;
            cpu.af = ((previous ^ 8u ^ cursor) >> 4) & 1;
        }
    }
    cpu.r[1] = cpu.rd32(sp + 0x20);
    cpu.wr32(device_address, cursor);
    cpu.r[0] = cpu.rd32(sp + 0x24);
    cpu.push32(cpu.r[0]);
    cpu.push32(cpu.r[1]);
    cpu.push32(0x20600c);
    if (profile_end_ms) ++profile_surface_publications;
    // Resolve the SDK's surface-format tables before entering multisample setup.
    const uint32_t surface_format_id = cpu.rd8(cpu.r[1] + 13);
    const auto color_case = cpu.rd8(0x20c725 + surface_format_id);
    const auto entry = cpu.rd32(0x20c6fc + 4u * color_case);
    uint32_t format;
    bool swizzled = false;
    switch (entry)
    {
    case 0x20c656: format = 8; swizzled = true; break;
    case 0x20c6a9: format = 4; swizzled = true; break;
    case 0x20c6b7: format = 3; swizzled = true; break;
    case 0x20c6c5: format = 1; swizzled = true; break;
    case 0x20c67d: format = 8; break;
    case 0x20c6b0: format = 4; break;
    case 0x20c6be: format = 3; break;
    case 0x20c6cc: format = 1; break;
    case 0x20c6d3: format = 9; break;
    case 0x20c6da: format = 10; break;
    default: return 0x20c640;
    }
    if (swizzled)
    {
        const auto descriptor = cpu.rd32(cpu.r[1] + 12);
        cpu.wr32(cpu.r[4] - 4, cpu.r[6]);
        format |= 0x200 | ((descriptor & 0xf00000) >> 4) | (descriptor & 0xf000000);
    }
    else format |= 0x100;

    const auto depth = cpu.rd32(cpu.r[4] + 8);
    uint32_t depth_bits = 0;
    if (depth)
    {
        const uint32_t depth_index = uint32_t(cpu.rd8(depth + 13)) - 0x2a;
        x86_compare_flags<4>(cpu, depth_index, 7);
        if (depth_index <= 7)
        {
            const auto depth_case = cpu.rd8(0x20c74c + depth_index);
            const auto target = cpu.rd32(0x20c744 + 4u * depth_case);
            if (target == 0x20c6e1) depth_bits = 0x20;
            else if (target == 0x20c6f5) depth_bits = 0x10;
            else
            {
                cpu.r[0] = format;
                cpu.r[1] = depth_case;
                cpu.r[2] = surface_format_id;
                return target;
            }
        }
    }
    else depth_bits = (cpu.rd8(0x212ae0 + surface_format_id) & 0x3c) == 0x20 ? 0x20 : 0x10;
    format |= depth_bits;
    if (depth_bits) x86_compare_flags<4>(cpu, format, 0);
    cpu.r[4] += 12;
    cpu.r[0] = format;
    cpu.r[1] = device_address;
    cpu.r[2] = 0x212bbc;
    cpu.wr32(device_address + 0x1a0c, format);
    cpu.push32(0x20601e);
    return 0x205140;
}

void XboxGraphics::download_swizzled_texture(Cpu& cpu, SDL_GPUTexture* texture, uint32_t address, unsigned width, unsigned height, std::ostream* log)
{
    const Uint64 start = profile_end_ms ? SDL_GetTicksNS() : 0;
    const unsigned pitch = (width * 2 + 255) & ~255u;
    const unsigned bytes = pitch * height;
    if (bytes > surface_download_size)
    {
        SDL_GPUTransferBufferCreateInfo info{};
        info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        info.size = bytes;
        auto* buffer = SDL_CreateGPUTransferBuffer(device, &info);
        if (!buffer) throw std::runtime_error(SDL_GetError());
        if (surface_download) SDL_ReleaseGPUTransferBuffer(device, surface_download);
        surface_download = buffer;
        surface_download_size = bytes;
    }

    auto* commands = draw_commands();
    auto* pass = SDL_BeginGPUCopyPass(commands);
    if (!pass) throw std::runtime_error(SDL_GetError());
    SDL_GPUTextureRegion region{};
    region.texture = texture;
    region.w = width;
    region.h = height;
    region.d = 1;
    SDL_GPUTextureTransferInfo transfer{};
    transfer.transfer_buffer = surface_download;
    transfer.pixels_per_row = pitch / 2;
    transfer.rows_per_layer = height;
    SDL_DownloadFromGPUTexture(pass, &region, &transfer);
    SDL_EndGPUCopyPass(pass);
    auto fence = submit_draws(true, SubmitPurpose::surface_readback);
    const bool ready = SDL_WaitForGPUFences(device, true, &fence->fence, 1);
    if (!ready) throw std::runtime_error(SDL_GetError());

    const auto* pixels = static_cast<const uint16_t*>(SDL_MapGPUTransferBuffer(device, surface_download, false));
    if (!pixels) throw std::runtime_error(SDL_GetError());
    unsigned mask_x = 0, mask_y = 0, next = 1;
    for (unsigned bit = 1; bit < width || bit < height; bit <<= 1)
    {
        if (bit < width) { mask_x |= next; next <<= 1; }
        if (bit < height) { mask_y |= next; next <<= 1; }
    }
    auto* destination = cpu.host(address);
    // Each four-by-two tile is contiguous in the Xbox RGB565 layout.
    // Interleave two pairs from each row into one 16-byte destination store.
    if (width >= 4 && height >= 2)
    {
        const unsigned tile_x = mask_x & ~5u, tile_y = mask_y & ~2u;
        for (unsigned y = 0, sy = 0; y < height; y += 2, sy = (sy - tile_y) & tile_y)
        {
            const auto* top = pixels + y * (pitch / 2);
            const auto* bottom = top + pitch / 2;
            for (unsigned x = 0, sx = 0; x < width; x += 4, sx = (sx - tile_x) & tile_x)
            {
                const auto a = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(top + x));
                const auto b = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(bottom + x));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(destination + 2 * (sx | sy)), _mm_unpacklo_epi32(a, b));
            }
        }
    }
    else
    {
        for (unsigned y = 0, sy = 0; y < height; ++y, sy = (sy - mask_y) & mask_y)
            for (unsigned x = 0, sx = 0; x < width; ++x, sx = (sx - mask_x) & mask_x)
                std::memcpy(destination + 2 * (sx | sy), pixels + y * (pitch / 2) + x, 2);
    }
    SDL_UnmapGPUTransferBuffer(device, surface_download);
    if (start)
    {
        ++profile_surface_readbacks;
        profile_surface_readback_ns += SDL_GetTicksNS() - start;
    }

    if (check_geometry && !verified_surface_download && log)
    {
        const auto reference = read_target(texture, width, height);
        const auto* linear = reinterpret_cast<const uint8_t*>(reference.data());
        bool colored = false;
        for (unsigned y = 0, sy = 0; y < height; ++y, sy = (sy - mask_y) & mask_y)
            for (unsigned x = 0, sx = 0; x < width; ++x, sx = (sx - mask_x) & mask_x)
            {
                if (std::memcmp(destination + 2 * (sx | sy), linear, 2))
                    cpu.stop(cpu.eip, "SDL RGB565 surface download differs from reference");
                colored |= linear[0] != 0 || linear[1] != 0;
                linear += 2;
            }
        if (colored)
        {
            verified_surface_download = true;
            *log << "Swizzled RGB565 download matched " << width * height << " reference pixels.\n" << std::flush;
        }
    }
}

void XboxGraphics::download_swizzled_surface(Cpu& cpu, std::ostream& log)
{
    // The Xbox photo manager can read these RGB565 bytes without LockRect.
    const unsigned width = 1u << ((swizzled_color_descriptor >> 20) & 15);
    const unsigned height = 1u << ((swizzled_color_descriptor >> 24) & 15);
    const uint32_t bytes = width * height * 2;
    const auto address = guest_memory->dma_address(cpu, swizzled_color_offset, bytes);
    if ((check_geometry && !verified_surface_download) || (address & 4095) || (bytes & 4095))
    {
        prepare_guest_memory(cpu, address, bytes, true, &log);
        download_swizzled_texture(cpu, color_target, address, width, height, &log);
        return;
    }
    for (auto it = pending_swizzled_downloads.begin(); it != pending_swizzled_downloads.end(); )
    {
        if (it->address == address && it->bytes == bytes)
        {
            it->offset = swizzled_color_offset;
            it->descriptor = swizzled_color_descriptor;
            it->width = width;
            it->height = height;
            it->texture = color_target;
            return;
        }
        const uint64_t a0 = it->address, a1 = a0 + it->bytes;
        const uint64_t b0 = address, b1 = b0 + bytes;
        if (a0 < b1 && b0 < a1)
        {
            protect_host_pages(it->host_ptr, it->bytes, HostPageProt::ReadWrite);
            it = pending_swizzled_downloads.erase(it);
        }
        else ++it;
    }
    auto* host_ptr = cpu.host(address);
    unprotect_write_barrier(address, bytes, false);
    if (!protect_host_pages(host_ptr, bytes, HostPageProt::NoAccess))
    {
        download_swizzled_texture(cpu, color_target, address, width, height, &log);
        return;
    }
    pending_swizzled_downloads.push_back({address, bytes, swizzled_color_offset, swizzled_color_descriptor,
                                          width, height, color_target, host_ptr});
}

bool XboxGraphics::handle_write_fault(uint32_t address)
{
    if (!phys_host_base || address < phys_base || address >= phys_base + (phys_pages << 12))
        return false;
    const uint32_t page = (address - phys_base) >> 12;
    if (page_prot[page] != 1) return false;
    protect_host_pages(phys_host_base + (size_t(page) << 12), 4096, HostPageProt::ReadWrite);
    ++texture_write_epoch;
    page_write_epoch[page] = texture_write_epoch;
    if (++page_fault_count[page] >= 4) page_prot[page] = 2;
    else page_prot[page] = 0;
    return true;
}

bool XboxGraphics::arm_write_barrier(Cpu& cpu, uint32_t guest_address, uint32_t bytes, uint32_t& first_page, uint32_t& last_page)
{
    if (!watch_texture_writes || !bytes || guest_address < phys_base) return false;
    const uint64_t end = uint64_t(guest_address) + bytes;
    if (end > uint64_t(phys_base) + (uint64_t(phys_pages) << 12)) return false;
    if (!phys_host_base) phys_host_base = cpu.host(phys_base);
    first_page = (guest_address - phys_base) >> 12;
    last_page = uint32_t((end - 1 - phys_base) >> 12);
    for (uint32_t p = first_page; p <= last_page; ++p)
        if (page_prot[p] == 2) return false;
    uint32_t p = first_page;
    while (p <= last_page)
    {
        if (page_prot[p] == 1) { ++p; continue; }
        const uint32_t run_start = p;
        while (p <= last_page && page_prot[p] == 0) ++p;
        if (!protect_host_pages(phys_host_base + (size_t(run_start) << 12), size_t(p - run_start) << 12, HostPageProt::ReadOnly))
            return false;
        for (uint32_t q = run_start; q < p; ++q) page_prot[q] = 1;
    }
    return true;
}

bool XboxGraphics::range_pages_clean_slow(uint32_t first_page, uint32_t last_page, uint64_t& validated_epoch) const
{
    for (uint32_t p = first_page; p <= last_page; ++p)
        if (page_prot[p] != 1 || page_write_epoch[p] > validated_epoch) return false;
    validated_epoch = texture_write_epoch;
    return true;
}

void XboxGraphics::unprotect_write_barrier(uint32_t address, uint32_t bytes, bool discard)
{
    if (!phys_host_base || !bytes) return;
    const uint64_t start = address, end = start + bytes;
    const uint64_t p_lo = phys_base, p_hi = p_lo + (uint64_t(phys_pages) << 12);
    if (end <= p_lo || start >= p_hi) return;
    const uint32_t first_page = uint32_t(((std::max)(start, p_lo) - p_lo) >> 12);
    const uint32_t last_page = uint32_t(((std::min)(end, p_hi) - 1 - p_lo) >> 12);
    bool changed = false;
    uint32_t p = first_page;
    while (p <= last_page)
    {
        if (page_prot[p] == 1)
        {
            const uint32_t run_start = p;
            while (p <= last_page && page_prot[p] == 1) ++p;
            if (!discard)
            {
                protect_host_pages(phys_host_base + (size_t(run_start) << 12), size_t(p - run_start) << 12, HostPageProt::ReadWrite);
            }
            for (uint32_t q = run_start; q < p; ++q) page_prot[q] = 0;
            changed = true;
        }
        else
        {
            if (discard) { page_prot[p] = 0; page_fault_count[p] = 0; }
            ++p;
        }
    }
    if (changed || discard)
    {
        ++texture_write_epoch;
        for (uint32_t q = first_page; q <= last_page; ++q)
        {
            page_write_epoch[q] = texture_write_epoch;
            if (discard) page_fault_count[q] = 0;
        }
    }
}

SDL_GPUTexture* XboxGraphics::find_pending_swizzled_texture(uint32_t offset, uint32_t format, unsigned levels) const
{
    if (levels != 1 || pending_swizzled_downloads.empty()) return nullptr;
    for (const auto& entry : pending_swizzled_downloads)
    {
        if (entry.offset == offset && (entry.descriptor & ~0xf0000u) == (format & ~0xf0000u))
            return entry.texture;
    }
    return nullptr;
}

bool XboxGraphics::handle_swizzled_fault(Cpu& cpu, uint32_t address, std::ostream* log)
{
    if (pending_swizzled_downloads.empty()) return false;
    for (size_t i = 0; i < pending_swizzled_downloads.size(); ++i)
    {
        const auto entry = pending_swizzled_downloads[i];
        if (address >= entry.address && uint64_t(address) < uint64_t(entry.address) + entry.bytes)
        {
            pending_swizzled_downloads.erase(pending_swizzled_downloads.begin() + ptrdiff_t(i));
            protect_host_pages(entry.host_ptr, entry.bytes, HostPageProt::ReadWrite);
            download_swizzled_texture(cpu, entry.texture, entry.address, entry.width, entry.height, log);
            return true;
        }
    }
    return false;
}

void XboxGraphics::prepare_guest_memory(Cpu& cpu, uint32_t address, uint32_t bytes, bool write, std::ostream* log)
{
    if (!bytes) return;
    if (write) unprotect_write_barrier(address, bytes, false);
    if (pending_swizzled_downloads.empty()) return;
    const uint64_t b0 = address, b1 = b0 + bytes;
    for (size_t i = 0; i < pending_swizzled_downloads.size(); )
    {
        const auto entry = pending_swizzled_downloads[i];
        const uint64_t a0 = entry.address, a1 = a0 + entry.bytes;
        if (a0 < b1 && b0 < a1)
        {
            pending_swizzled_downloads.erase(pending_swizzled_downloads.begin() + ptrdiff_t(i));
            protect_host_pages(entry.host_ptr, entry.bytes, HostPageProt::ReadWrite);
            if (!(write && b0 <= a0 && b1 >= a1))
                download_swizzled_texture(cpu, entry.texture, entry.address, entry.width, entry.height, log);
        }
        else ++i;
    }
}

void XboxGraphics::discard_guest_memory(uint32_t address, uint32_t bytes)
{
    if (!bytes) return;
    unprotect_write_barrier(address, bytes, true);
    if (pending_swizzled_downloads.empty()) return;
    const uint64_t b0 = address, b1 = b0 + bytes;
    for (auto it = pending_swizzled_downloads.begin(); it != pending_swizzled_downloads.end(); )
    {
        const uint64_t a0 = it->address, a1 = a0 + it->bytes;
        if (a0 < b1 && b0 < a1) it = pending_swizzled_downloads.erase(it);
        else ++it;
    }
}

void XboxGraphics::bind_surface(Cpu& cpu, uint32_t value, bool depth, std::ostream& log)
{
    if (!depth && swizzled_color_descriptor && texture_revisions[color_target] != swizzled_bind_revision)
    {
        download_swizzled_surface(cpu, log);
    }
    auto& target = depth ? depth_target : color_target;
    target = nullptr;
    if (!depth)
    {
        swizzled_color_descriptor = 0;
        color_format = rgba_target_format;
        color_shape = 0;
    }
    else depth_format = display_depth_format;
    if (depth && !value)
    {
        if (mirror_active) finish_mirror();
        return;
    }
    for (unsigned slot = depth ? 3 : 0; slot < (depth ? 4u : 3u); ++slot)
    {
        if (surfaces[slot] && surface_addresses[slot] == value &&
            surface_pitches[slot] == (depth ? depth_pitch : color_pitch))
        {
            target = surfaces[slot];
            break;
        }
    }
    if (!target)
    {
        const auto header = cpu.rd32(0x214f90 + (depth ? 0x1a08 : 0x1a04));
        const auto extent = header ? cpu.rd32(header + 16) : 0;
        const auto descriptor = header ? cpu.rd32(header + 12) : 0;
        const auto format = (descriptor >> 8) & 255;
        const bool swizzled = !depth && (descriptor & 0xfffb) == 0x0529 && !extent;
        const unsigned width = swizzled ? 1u << ((descriptor >> 20) & 15) : (extent & 0xfff) + 1;
        const unsigned height = swizzled ? 1u << ((descriptor >> 24) & 15) : ((extent >> 12) & 0xfff) + 1;
        if (header && (cpu.rd32(header) & 0x70000) == 0x50000 && cpu.rd32(header + 4) == value &&
            (((depth ? format == 0x30 : (format == 0x11 || format == 0x12 || format == 0x1e)) && extent &&
              ((extent >> 24) + 1) * 64 == (depth ? depth_pitch : color_pitch)) ||
             (swizzled && width * 2 == color_pitch)))
        {
            if (format == 0x11 || swizzled) color_format = SDL_GPU_TEXTUREFORMAT_B5G6R5_UNORM;
            if (swizzled)
            {
                color_shape = (((descriptor >> 20) & 15) << 16) | (descriptor & 0x0f000000);
                if (!(descriptor & 4))
                {
                    swizzled_color_offset = value;
                    swizzled_color_descriptor = descriptor;
                }
            }
            if (depth) depth_format = SDL_GPU_TEXTUREFORMAT_D16_UNORM;
            // Linear ARGB and XRGB views share the same four bytes per pixel.
            const std::array<uint32_t, 3> key{value, format == 0x1e ? 0x12u : format,
                                              swizzled ? descriptor : extent};
            auto& texture = offscreen_surfaces[key];
            if (!texture)
            {
                SDL_GPUTextureCreateInfo desc{};
                desc.type = SDL_GPU_TEXTURETYPE_2D;
                desc.format = depth ? depth_format : color_format;
                desc.usage = depth ? SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER :
                                     SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
                // A separate full-sized scene image can be sampled by the PAL
                // display copy. Reflection cube faces retain their Xbox dimensions.
                unsigned scale = 1;
                for (size_t i = 0; !swizzled && i < surfaces.size(); ++i)
                    if (surfaces[i] && (surface_extents[i] & 0xffffff) == (extent & 0xffffff))
                        scale = render_scale;
                desc.width = width * scale;
                desc.height = height * scale;
                desc.layer_count_or_depth = desc.num_levels = 1;
                desc.sample_count = SDL_GPU_SAMPLECOUNT_1;
                texture = SDL_CreateGPUTexture(device, &desc);
                if (!texture) throw std::runtime_error(SDL_GetError());
                target_scales.emplace(texture, scale);
                if (float_scene && desc.format == rgba_target_format) hdr_surfaces.insert(texture);
            }
            target = texture;
            if (!depth && swizzled_color_descriptor) swizzled_bind_revision = texture_revisions[target];
        }
    }
    if (mirror_active && target != (depth ? mirror_destination_depth : mirror_destination)) finish_mirror();
    if (!target)
    {
        std::ostringstream message;
        message << "Xbox " << (depth ? "depth" : "color") << " target at 0x"
                << std::hex << value << " with pitch " << std::dec << (depth ? depth_pitch : color_pitch);
        const auto header = cpu.rd32(0x214f90 + (depth ? 0x1a08 : 0x1a04));
        if (header) message << ", resource 0x" << std::hex << cpu.rd32(header)
            << ", data 0x" << cpu.rd32(header + 4) << ", format 0x" << cpu.rd32(header + 12)
            << ", extent 0x" << cpu.rd32(header + 16);
        cpu.stop(cpu.eip, message.str().c_str());
    }
    if (!depth)
    {
        cache_color_binding();
        // 0x69e30 copies the current view to this texture before drawing the ghost.
        // Match the actual surface, since the showroom uses the same draw modes.
        if (!ghost_target && is_course_scene(cpu.rd32(0x51fc60)) && uses_time_attack_ghost(cpu))
        {
            const auto image = cpu.rd32(0x5e7f58);
            const auto header = image ? cpu.rd32(image + ((cpu.rd32(image + 12) & 1) ? 0x114 : 0x38)) : 0u;
            if (header && cpu.rd32(header + 4) == value)
                ghost_target = target;
        }
    }
}

SDL_FColor XboxGraphics::unpack_clear_color() const
{
    if (color_format == SDL_GPU_TEXTUREFORMAT_B5G6R5_UNORM)
        return {((clear_color >> 11) & 31) / 31.f, ((clear_color >> 5) & 63) / 63.f,
                (clear_color & 31) / 31.f, 1.f};
    return {((clear_color >> 16) & 255) / 255.f, ((clear_color >> 8) & 255) / 255.f,
            (clear_color & 255) / 255.f, zero_target_alpha ? 0.f : (clear_color >> 24) / 255.f};
}

float XboxGraphics::unpack_clear_depth() const
{
    const float z = depth_format == SDL_GPU_TEXTUREFORMAT_D16_UNORM ? (clear_zstencil & 65535) / 65535.f :
                                                                      (clear_zstencil >> 8) / 16777215.f;
    return reversed_depth() ? 1.f - z : z;
}

void XboxGraphics::set_scene_viewport(Cpu& cpu, std::ostream& log)
{
    const auto sp = cpu.r[4];
    SDL_Rect view{int(cpu.rd32(sp + 4)), int(cpu.rd32(sp + 8)), int(cpu.rd32(sp + 12)), int(cpu.rd32(sp + 16))};
    const auto slot = cpu.rd32(0x4e42f4);
    if (mirror_active && !SDL_RectsEqual(&view, &mirror_view)) finish_mirror();
    if (cpu.rd32(sp) == 0x67abf && slot >= 7 && slot <= 13)
    {
        if (!SDL_RectsEqual(&view, &mirror_view)) verified_mirror_resolve = false;
        mirror_view = view;
        frame_mirror_view = view;
        if (check_mirror && !logged_mirror_view)
        {
            logged_mirror_view = true;
            log << "Original mirror viewport " << slot << " at " << view.x << ',' << view.y
                << ' ' << view.w << 'x' << view.h << ".\n" << std::flush;
        }
    }
    else if (!SDL_RectsEqual(&view, &mirror_view))
    {
        if (mirror_cleared_surface && !verified_mirror_pixels && mirror_view.x >= 0 && mirror_view.y >= 0)
        {
            const int width = mirror_view.x + mirror_view.w, height = mirror_view.y + mirror_view.h;
            const auto pixels = read_target(mirror_cleared_surface, width, height);
            unsigned left = 0, right = 0;
            for (int y = mirror_view.y; y < height; ++y)
                for (int x = 0; x < mirror_view.w; ++x)
                    if (((pixels[y * width + mirror_view.x + x] ^ mirror_clear_rgb) & 0xffffff) != 0)
                        ++(x < mirror_view.w / 2 ? left : right);
            if (left && right)
            {
                verified_mirror_pixels = true;
                log << "Rear-view mesh draws at the requested resolution: " << mirror_scaled_draws << '/' << mirror_guest_draws << ".\n";
                if (verified_mirror_resolve && mirror_scaled_draws && mirror_scaled_draws == mirror_guest_draws)
                    log << "Resolved rear-view target " << mirror_width << 'x' << mirror_height << " at "
                        << mirror_scale << "x to the original viewport.\n";
                log << "Original rear-view geometry changed " << left << " left and " << right
                    << " right pixels before HUD composition.\n" << std::flush;
            }
        }
        mirror_cleared_surface = nullptr;
        mirror_view = {};
    }
}

void XboxGraphics::clear_surface(Cpu& cpu, uint32_t mask, std::ostream& log)
{
    const auto channels = mask & 0xf0;
    if (mask & ~0xf3u) cpu.stop(cpu.eip, "Xbox GPU surface clear mask");
    if (check_mirror && mirror_view.w && channels == 0xf0 && SDL_RectsEqual(&clear_rect, &mirror_view) &&
        color_format == rgba_target_format)
    {
        mirror_cleared_surface = color_target;
        mirror_clear_rgb = clear_color;
        mirror_guest_draws = mirror_scaled_draws = 0;
    }
    if (!mask) return;
    if (mirror_active) finish_mirror();
    SDL_GPUColorTargetInfo color{};
    SDL_GPUDepthStencilTargetInfo depth{};
    const auto full = [&](uint32_t binding)
    {
        const auto header = cpu.rd32(0x214f90 + binding);
        if (!header) return false;
        const auto extent = cpu.rd32(header + 16);
        if (binding == 0x1a04 && !extent && color_format == SDL_GPU_TEXTUREFORMAT_B5G6R5_UNORM)
        {
            const auto descriptor = cpu.rd32(header + 12);
            return clear_rect.x == 0 && clear_rect.y == 0 &&
                   clear_rect.w == (1 << ((descriptor >> 20) & 15)) &&
                   clear_rect.h == (1 << ((descriptor >> 24) & 15));
        }
        return clear_rect.x == 0 && clear_rect.y == 0 &&
               clear_rect.w == int((extent & 0xfff) + 1) && clear_rect.h == int(((extent >> 12) & 0xfff) + 1);
    };
    if ((channels && !color_target) || ((mask & 3) && !depth_target))
        cpu.stop(cpu.eip, "Xbox clear without a bound target");
    const bool clear_baseline_color = baseline_source && baseline_source == color_target && (channels & 0x70);
    const bool clear_baseline_depth = baseline_depth && baseline_depth == depth_target && (mask & 1);
    if (clear_baseline_color || clear_baseline_depth)
    {
        if ((clear_baseline_color && full(0x1a04)) || (clear_baseline_depth && full(0x1a08)))
            baseline_source = baseline_depth = nullptr;
        else if (!interp_recording_active()) clear_region(0xf0, 1);
    }
    const bool clear_pbr_spec_color = pbr_spec_source && pbr_spec_source == color_target && (channels & 0x70);
    const bool clear_pbr_spec_depth = pbr_spec_depth && pbr_spec_depth == depth_target && (mask & 1);
    if (clear_pbr_spec_color || clear_pbr_spec_depth)
    {
        if ((clear_pbr_spec_color && full(0x1a04)) || (clear_pbr_spec_depth && full(0x1a08)))
            pbr_spec_source = pbr_spec_depth = nullptr;
    }
    const bool clear_ssr_surface_color = ssr_surface_source && ssr_surface_source == color_target && (channels & 0x70);
    const bool clear_ssr_surface_depth = ssr_surface_depth && ssr_surface_depth == depth_target && (mask & 1);
    if (clear_ssr_surface_color || clear_ssr_surface_depth)
    {
        if ((clear_ssr_surface_color && full(0x1a04)) || (clear_ssr_surface_depth && full(0x1a08)))
            ssr_surface_source = ssr_surface_depth = nullptr;
        else if (!interp_recording_active()) clear_region(0xf0, 4);
    }
    const bool clear_velocity_color = velocity_source && velocity_source == color_target && (channels & 0x70);
    const bool clear_velocity_depth = velocity_depth && velocity_depth == depth_target && (mask & 1);
    if (clear_velocity_color || clear_velocity_depth)
    {
        if ((clear_velocity_color && full(0x1a04)) || (clear_velocity_depth && full(0x1a08)))
            velocity_source = velocity_depth = nullptr;
        else if (!interp_recording_active()) clear_region(0xf0, 3);
    }
    if ((channels && (channels != 0xf0 || !full(0x1a04))) || ((mask & 3) && !full(0x1a08)))
    {
        clear_region(mask);
        if (use_mirror && mirror_view.w && channels == 0xf0 && (mask & 1) && depth_target &&
            SDL_RectsEqual(&clear_rect, &mirror_view))
            begin_mirror(mask);
        if (channels) last_cleared_color = nullptr;
        return;
    }
    if (interp_recording_active() && is_guest_surface_recordable(channels ? color_target : depth_target))
    {
        XboxInterpClearOp cop{};
        cop.color_target = channels ? color_target : nullptr;
        cop.depth_target = (mask & 3) ? depth_target : nullptr;
        cop.color_format = color_format;
        cop.depth_format = depth_format;
        cop.mask = mask;
        if (channels) cop.clear_color = unpack_clear_color();
        if (mask & 3)
        {
            cop.clear_depth = unpack_clear_depth();
            cop.clear_stencil = uint8_t(clear_zstencil);
        }
        cop.partial = false;
        cop.clears_scene = clear_baseline_color || clear_baseline_depth || clear_pbr_spec_color || clear_pbr_spec_depth ||
                           clear_ssr_surface_color || clear_ssr_surface_depth || clear_velocity_color || clear_velocity_depth ||
                           (channels && (color_target == surfaces[0] || color_target == surfaces[1] || color_target == surfaces[2])) ||
                           ((mask & 1) && depth_target == surfaces[3]);
        record_interp_clear(cop);
    }
    if (channels)
    {
        color.texture = color_target;
        color.clear_color = unpack_clear_color();
        color.load_op = SDL_GPU_LOADOP_CLEAR;
        color.store_op = SDL_GPU_STOREOP_STORE;
    }
    if (mask & 3)
    {
        depth.texture = depth_target;
        depth.clear_depth = unpack_clear_depth();
        depth.clear_stencil = uint8_t(clear_zstencil);
        depth.load_op = mask & 1 ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        depth.stencil_load_op = mask & 2 ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        depth.store_op = depth.stencil_store_op = SDL_GPU_STOREOP_STORE;
    }
    auto* commands = draw_commands();
    auto* pass = SDL_BeginGPURenderPass(commands, channels ? &color : nullptr, channels ? 1 : 0,
                                        depth.texture ? &depth : nullptr);
    if (!pass)
    {
        const std::string error = SDL_GetError();
        cancel_draws();
        throw std::runtime_error(error);
    }
    SDL_EndGPURenderPass(pass);
    if (++pending_draw_count >= max_draws_per_submission) submit_draws();
    if (channels)
    {
        scene_images.erase(color.texture);
        scene_depths.erase(color.texture);
        if (color.texture == shadow_casters_target)
        {
            shadow_casters.clear();
            shadow_casters_target = nullptr;
        }
        split_shadow_viewports.erase(
            std::remove_if(split_shadow_viewports.begin(), split_shadow_viewports.end(),
                           [&](const SplitShadowViewport& vp) { return vp.color_target == color.texture; }),
            split_shadow_viewports.end());
        if (color.texture == cached_color_target)
        {
            cached_color_target_scene = false;
            cached_color_target_depth_ready = false;
        }
        ++texture_revisions[color.texture];
        last_cleared_color = color.texture;
        last_color_value = clear_color;
    }
    if (!logged_clear)
    {
        if (channels && check_gpu_clear)
        {
            verify_target_color(color.texture, clear_rect.w, clear_rect.h, clear_color);
            log << "Xbox GPU clear readback matched " << clear_rect.w * clear_rect.h << " pixels.\n";
        }
        log << "Xbox GPU submitted surface clear " << clear_rect.w << "x" << clear_rect.h
            << ", mask " << mask << ".\n";
        logged_clear = true;
    }
}

void XboxGraphics::set_texture_register(Cpu& cpu, uint32_t method, uint32_t value, bool resolve_target)
{
    auto& unit = texture_units[(method - 0x1b00) / 64];
    switch (method & 63)
    {
    case 0x00: unit.offset = value; break;
    case 0x04: unit.format = value; break;
    case 0x08: unit.address_mode = value; break;
    case 0x0c: unit.control = value; break;
    case 0x10: unit.pitch = value >> 16; break;
    case 0x14: unit.filter = value; break;
    case 0x1c: unit.width = value >> 16; unit.height = value & 0xffff; break;
    case 0x24: unit.border_color = value; return;
    case 0x28: case 0x2c: case 0x30: case 0x34:
        std::memcpy(&unit.bump_matrix[((method & 63) - 0x28) / 4], &value, sizeof(value));
        return;
    case 0x38: std::memcpy(&unit.bump_scale, &value, sizeof(value)); return;
    case 0x3c: std::memcpy(&unit.bump_offset, &value, sizeof(value)); return;
    default:
    {
        std::ostringstream message;
        message << "Xbox texture method 0x" << std::hex << method << " value 0x" << value;
        cpu.stop(cpu.eip, message.str().c_str());
    }
    }
    if (resolve_target) resolve_texture_target(unit);
}

void XboxGraphics::resolve_texture_target(TextureUnit& unit)
{
    unit.texture = nullptr;
    if (!(unit.control & (1u << 30)) || !unit.pitch || !unit.width || !unit.height) return;
    const auto format = (unit.format >> 8) & 255;
    if (format != 0x11 && format != 0x12 && format != 0x1e && format != 0x3f) return;
    const auto extent = (unit.width - 1) | ((unit.height - 1) << 12) | ((unit.pitch / 64 - 1) << 24);
    if (format == 0x3f && surfaces[3] &&
        surface_addresses[3] == unit.offset && surface_extents[3] == extent)
        unit.texture = surfaces[3];
    const auto found = offscreen_surfaces.find({unit.offset, format == 0x1e ? 0x12u : format, extent});
    if (found != offscreen_surfaces.end()) unit.texture = found->second;
    if (format == 0x12 || format == 0x1e)
        for (unsigned i = 0; i < 3; ++i)
            if (surface_addresses[i] == unit.offset && surface_extents[i] == extent) unit.texture = surfaces[i];
}
