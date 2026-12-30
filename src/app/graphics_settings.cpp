#include "app/graphics_settings.h"
#include "app/crash_report.h"
#include "input/game_input.h"
#include "render/frame_generation.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace sgt::host
{
namespace
{
Uint64 graphics_toggle_serial = 0;

struct GameplayBoolProp
{
    const char* key;
    bool GameplaySettings::* member;
};

constexpr GameplayBoolProp gameplay_bool_props[]{
    {"sgt.hood_camera", &GameplaySettings::hood_camera},
    {"sgt.speedometer_mph", &GameplaySettings::speedometer_mph},
    {"sgt.modern_controls", &GameplaySettings::modern_controls},
    {"sgt.shop_car_comparison", &GameplaySettings::shop_car_comparison},
    {"sgt.garage_sorting_favourites", &GameplaySettings::garage_sorting_favourites},
    {"sgt.quick_race_retry", &GameplaySettings::quick_race_retry},
    {"sgt.show_exit_to_desktop", &GameplaySettings::show_exit_to_desktop},
    {"sgt.custom_single_race_opponents", &GameplaySettings::custom_single_race_opponents},
    {"sgt.unrestricted_upgrades", &GameplaySettings::unrestricted_upgrades},
    {"sgt.remove_speed_limit", &GameplaySettings::remove_speed_limit},
    {"sgt.disable_parts_degradation", &GameplaySettings::disable_parts_degradation},
    {"sgt.custom_paint_studio", &GameplaySettings::custom_paint_studio},
    {"sgt.all_cars_buyable", &GameplaySettings::all_cars_buyable},
    {"sgt.randomize_car_prices", &GameplaySettings::randomize_car_prices},
    {"sgt.remember_menu_selections", &GameplaySettings::remember_menu_selections},
    {"sgt.automatic_controller_prompts", &GameplaySettings::automatic_controller_prompts},
    {"sgt.showroom_inspection_controls", &GameplaySettings::showroom_inspection_controls},
    {"sgt.grounded_road_markings", &GameplaySettings::grounded_road_markings},
    {"sgt.save_backup_rotation", &GameplaySettings::save_backup_rotation},
    {"sgt.goods_preview_360_rotation", &GameplaySettings::goods_preview_360_rotation},
    {"sgt.driving_camera_orbit", &GameplaySettings::driving_camera_orbit},
    {"sgt.ps5_haptics", &GameplaySettings::ps5_haptics},
    {"sgt.car_shop_turntable", &GameplaySettings::car_shop_turntable},
    {"sgt.hide_car_scene_ui_on_idle", &GameplaySettings::hide_car_scene_ui_on_idle},
    {"sgt.enable_unused_cars", &GameplaySettings::enable_unused_cars},
    {"sgt.enable_online_prize_cars", &GameplaySettings::enable_online_prize_cars},
    {"sgt.enable_online_upgrade_parts", &GameplaySettings::enable_online_upgrade_parts},
};

struct OcclusionFloatProp
{
    const char* key;
    float OcclusionSettings::* member;
};

constexpr OcclusionFloatProp occlusion_float_props[]{
    {"sgt.gtao_radius", &OcclusionSettings::gtao_radius},
    {"sgt.gtao_intensity", &OcclusionSettings::gtao_intensity},
    {"sgt.screen_space_shadows_intensity", &OcclusionSettings::screen_space_shadows_intensity},
    {"sgt.screen_space_shadows_surface_thickness", &OcclusionSettings::screen_space_shadows_surface_thickness},
    {"sgt.screen_space_shadows_bilinear_threshold", &OcclusionSettings::screen_space_shadows_bilinear_threshold},
    {"sgt.screen_space_shadows_contrast", &OcclusionSettings::screen_space_shadows_contrast},
};

struct OcclusionIntProp
{
    const char* key;
    unsigned OcclusionSettings::* member;
};

constexpr OcclusionIntProp occlusion_int_props[]{
    {"sgt.screen_space_shadows_samples", &OcclusionSettings::screen_space_shadows_samples},
    {"sgt.screen_space_shadows_hard_samples", &OcclusionSettings::screen_space_shadows_hard_samples},
    {"sgt.screen_space_shadows_fade_samples", &OcclusionSettings::screen_space_shadows_fade_samples},
};

struct OcclusionBoolProp
{
    const char* key;
    bool OcclusionSettings::* member;
};

constexpr OcclusionBoolProp occlusion_bool_props[]{
    {"sgt.gtao_bent_normals", &OcclusionSettings::gtao_bent_normals},
    {"sgt.screen_space_shadows_ignore_edge_pixels", &OcclusionSettings::screen_space_shadows_ignore_edge_pixels},
    {"sgt.screen_space_shadows_bilinear_sampling_offset", &OcclusionSettings::screen_space_shadows_bilinear_sampling_offset},
    {"sgt.screen_space_shadows_precision_offset", &OcclusionSettings::screen_space_shadows_precision_offset},
};

bool read_bool(SDL_Renderer* renderer, const char* key, bool fallback)
{
    return SDL_GetBooleanProperty(SDL_GetRendererProperties(renderer), key, fallback);
}

bool read_upgraded_bool(SDL_Renderer* renderer, const char* key, bool fallback)
{
    return renderer_graphics_upgrades(renderer) && read_bool(renderer, key, fallback);
}

Sint64 read_int(SDL_Renderer* renderer, const char* key, Sint64 fallback)
{
    return SDL_GetNumberProperty(SDL_GetRendererProperties(renderer), key, fallback);
}

float read_float(SDL_Renderer* renderer, const char* key, float fallback)
{
    return SDL_GetFloatProperty(SDL_GetRendererProperties(renderer), key, fallback);
}

std::string read_string(SDL_Renderer* renderer, const char* key, const char* fallback)
{
    const char* value = SDL_GetStringProperty(SDL_GetRendererProperties(renderer), key, fallback);
    return value ? std::string(value) : std::string(fallback);
}

bool apply_gameplay_bools(SDL_PropertiesID props, const GameplaySettings& game)
{
    // Unlock everything is fixed at launch. Preserve individual overrides in the player's settings.
    const bool unlock = SDL_GetBooleanProperty(props, "sgt.unlock_everything", false);
    for (const auto& entry : gameplay_bool_props)
    {
        const bool included = entry.member == &GameplaySettings::enable_unused_cars ||
                              entry.member == &GameplaySettings::enable_online_prize_cars ||
                              entry.member == &GameplaySettings::enable_online_upgrade_parts ||
                              entry.member == &GameplaySettings::all_cars_buyable ||
                              entry.member == &GameplaySettings::unrestricted_upgrades;
        if (!SDL_SetBooleanProperty(props, entry.key, (unlock && included) || game.*entry.member))
            return false;
    }
    return true;
}

bool apply_camera_tuning(SDL_PropertiesID props, const GameplaySettings& game)
{
    return SDL_SetNumberProperty(props, "sgt.camera_fov", game.camera_fov) &&
           SDL_SetNumberProperty(props, "sgt.camera_speed_fov", game.camera_speed_fov) &&
           SDL_SetFloatProperty(props, "sgt.camera_chase_distance", game.camera_chase_distance) &&
           SDL_SetFloatProperty(props, "sgt.camera_chase_height", game.camera_chase_height) &&
           SDL_SetNumberProperty(props, "sgt.camera_chase_stiffness", game.camera_chase_stiffness) &&
           SDL_SetNumberProperty(props, "sgt.camera_look_to_apex", game.camera_look_to_apex);
}

bool apply_randomizer_settings(SDL_PropertiesID props, const GameplaySettings& game)
{
    return SDL_SetStringProperty(props, "sgt.randomize_prize_cars", game.randomize_prize_cars.c_str()) &&
           SDL_SetStringProperty(props, "sgt.randomize_official_events", game.randomize_official_events.c_str()) &&
           SDL_SetStringProperty(props, "sgt.randomize_career_rivals", game.randomize_career_rivals.c_str()) &&
           SDL_SetStringProperty(props, "sgt.random_starter_car", game.random_starter_car.c_str()) &&
           SDL_SetNumberProperty(props, "sgt.starting_cash", game.starting_cash) &&
           SDL_SetNumberProperty(props, "sgt.career_grid_size", game.career_grid_size) &&
           SDL_SetStringProperty(props, "sgt.career_prize_multiplier", game.career_prize_multiplier.c_str()) &&
           SDL_SetStringProperty(props, "sgt.randomizer_seed", game.randomizer_seed.c_str());
}

bool apply_effect_switches(SDL_Renderer* renderer, const GraphicsSettings& settings)
{
    const auto props = SDL_GetRendererProperties(renderer);
    // Font atlases are rebuilt during asset loading, never during a race frame.
    if (!SDL_HasProperty(props, "sgt.high_quality_fonts") &&
        !SDL_SetBooleanProperty(props, "sgt.high_quality_fonts", settings.high_quality_fonts))
        return false;
    return SDL_SetBooleanProperty(props, "sgt.fxaa", settings.fxaa) &&
           SDL_SetBooleanProperty(props, "sgt.anisotropic_filtering", settings.anisotropic_filtering) &&
           SDL_SetBooleanProperty(props, "sgt.gran_turismo_7_tonemapping", settings.gran_turismo_7_tonemapping) &&
           SDL_SetBooleanProperty(props, "sgt.motion_blur", settings.motion_blur) &&
           SDL_SetBooleanProperty(props, "sgt.depth_of_field", settings.depth_of_field) &&
           SDL_SetBooleanProperty(props, "sgt.hd_textures", settings.hd_textures) &&
           SDL_SetBooleanProperty(props, "sgt.track_lighting", settings.track_lighting) &&
           SDL_SetBooleanProperty(props, "sgt.headlight_illumination", settings.headlight_illumination) &&
           SDL_SetBooleanProperty(props, "sgt.dynamic_reflections", settings.dynamic_reflections) &&
           SDL_SetBooleanProperty(props, "sgt.auto_exposure", settings.auto_exposure) &&
           SDL_SetBooleanProperty(props, "sgt.pbr", settings.pbr) &&
           SDL_SetBooleanProperty(props, "sgt.ibl", settings.ibl) &&
           SDL_SetBooleanProperty(props, "sgt.per_pixel_lighting", settings.per_pixel_lighting) &&
           SDL_SetBooleanProperty(props, "sgt.factory_paints", settings.factory_paints) &&
           SDL_SetBooleanProperty(props, "sgt.gtao", settings.gtao) &&
           SDL_SetBooleanProperty(props, "sgt.ssr", settings.ssr) &&
           SDL_SetBooleanProperty(props, "sgt.path_traced_gi", settings.path_traced_gi) &&
           SDL_SetBooleanProperty(props, "sgt.ray_reconstruction", settings.ray_reconstruction) &&
           SDL_SetBooleanProperty(props, "sgt.volumetric_lighting", settings.volumetric_lighting) &&
           SDL_SetBooleanProperty(props, "sgt.bloom", settings.bloom) &&
           SDL_SetBooleanProperty(props, "sgt.fidelityfx_cas", settings.fidelityfx_cas) &&
           SDL_SetBooleanProperty(props, "sgt.shadows", settings.shadows);
}

bool apply_occlusion_settings(SDL_Renderer* renderer, const OcclusionSettings& settings)
{
    const auto props = SDL_GetRendererProperties(renderer);
    for (const auto& entry : occlusion_float_props)
        if (!SDL_SetFloatProperty(props, entry.key, settings.*entry.member))
            return false;
    for (const auto& entry : occlusion_int_props)
        if (!SDL_SetNumberProperty(props, entry.key, settings.*entry.member))
            return false;
    for (const auto& entry : occlusion_bool_props)
        if (!SDL_SetBooleanProperty(props, entry.key, settings.*entry.member))
            return false;
    return true;
}

bool apply_aspect_ratio(SDL_Renderer* renderer, SDL_Window* window, AspectRatio aspect, bool resize_window)
{
    auto [logical_width, logical_height] = logical_size(aspect);
    if (aspect == AspectRatio::ultrawide_21_9 && window)
    {
        if (const auto* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
            mode && mode->h > 0 && float(mode->w) / mode->h >= 2.25f && float(mode->w) / mode->h <= 2.6f)
        {
            logical_width = mode->w;
            logical_height = mode->h;
        }
    }
    if (resize_window && window && !(SDL_GetWindowFlags(window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED)))
    {
        int width = 0, height = 0;
        if (!SDL_GetWindowSize(window, &width, &height))
            return false;
        int target_width = width;
        int target_height = std::max(1, int(std::lround(double(width) * logical_height / logical_width)));
        SDL_Rect usable{};
        if (SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(window), &usable) && usable.h > 0 && target_height > usable.h)
        {
            target_height = usable.h;
            target_width = std::max(1, int(std::lround(double(target_height) * logical_width / logical_height)));
        }
        if (!SDL_SetWindowSize(window, target_width, target_height))
            return false;
    }
    const auto props = SDL_GetRendererProperties(renderer);
    // Keep the Xbox canvas at 640x480 and use the same aspect for projection and presentation.
    return SDL_SetNumberProperty(props, "sgt.aspect_ratio", static_cast<Sint64>(aspect)) &&
           SDL_SetFloatProperty(props, "sgt.camera_aspect", float(logical_width) / logical_height) &&
           SDL_SetRenderLogicalPresentation(renderer, logical_width, logical_height, SDL_LOGICAL_PRESENTATION_LETTERBOX) &&
           SDL_SetRenderScale(renderer, logical_width / 640.f, logical_height / 480.f);
}

struct FileStamp
{
    std::filesystem::file_time_type modified{};
    std::uintmax_t size = 0;

    bool operator==(const FileStamp& other) const
    {
        return modified == other.modified && size == other.size;
    }
};

bool read_file_stamp(const std::filesystem::path& path, FileStamp& result)
{
    std::error_code error;
    result.modified = std::filesystem::last_write_time(path, error);
    if (error)
        return false;
    result.size = std::filesystem::file_size(path, error);
    return !error;
}

struct SettingsWatcher
{
    GraphicsSettings applied;
    FileStamp observed{};
    Uint64 next_poll = 0;
    Uint64 stable_since = 0;
    bool pending = false;
};

constexpr const char* watcher_property = "sgt.settings_watcher";

void attach_settings_watcher(SDL_Renderer* renderer, const GraphicsSettings& graphics)
{
    if (graphics.settings_file.empty())
        return;
    auto watcher = std::make_unique<SettingsWatcher>();
    watcher->applied = graphics;
    read_file_stamp(graphics.settings_file, watcher->observed);
    auto cleanup = [](void*, void* value)
    {
        delete static_cast<SettingsWatcher*>(value);
    };
    if (!SDL_SetPointerPropertyWithCleanup(SDL_GetRendererProperties(renderer), watcher_property,
                                           watcher.release(), cleanup, nullptr))
        throw std::runtime_error("Cannot attach settings watcher: " + std::string(SDL_GetError()));
    std::printf("Watching settings: %s\n", graphics.settings_file.u8string().c_str());
}

void apply_graphics_shortcut(SDL_Renderer* renderer)
{
    const auto props = SDL_GetRendererProperties(renderer);
    const auto seen = Uint64(SDL_GetNumberProperty(props, "sgt.graphics_toggle_serial", 0));
    if (seen != graphics_toggle_serial)
    {
        SDL_SetNumberProperty(props, "sgt.graphics_toggle_serial", Sint64(graphics_toggle_serial));
        if ((graphics_toggle_serial - seen) & 1)
        {
            const bool enabled = !SDL_GetBooleanProperty(props, "sgt.graphics_upgrades", true);
            SDL_SetBooleanProperty(props, "sgt.graphics_upgrades", enabled);
            std::printf("Graphics comparison: upgrades %s (Ctrl+G); individual choices preserved.\n",
                        enabled ? "ON" : "OFF");
        }
    }
}

bool effect_switches_changed(const GraphicsSettings& a, const GraphicsSettings& b)
{
    return std::tie(a.fxaa, a.anisotropic_filtering, a.gran_turismo_7_tonemapping, a.motion_blur,
                    a.depth_of_field, a.hd_textures, a.pbr, a.ibl, a.per_pixel_lighting, a.factory_paints, a.gtao, a.shadows, a.ssr,
                    a.track_lighting, a.headlight_illumination, a.dynamic_reflections,
                    a.auto_exposure, a.fidelityfx_cas, a.path_traced_gi, a.ray_reconstruction, a.bloom,
                    a.volumetric_lighting) !=
           std::tie(b.fxaa, b.anisotropic_filtering, b.gran_turismo_7_tonemapping, b.motion_blur,
                    b.depth_of_field, b.hd_textures, b.pbr, b.ibl, b.per_pixel_lighting, b.factory_paints, b.gtao, b.shadows, b.ssr,
                    b.track_lighting, b.headlight_illumination, b.dynamic_reflections,
                    b.auto_exposure, b.fidelityfx_cas, b.path_traced_gi, b.ray_reconstruction, b.bloom,
                    b.volumetric_lighting);
}
} // namespace

void request_graphics_toggle()
{
    ++graphics_toggle_serial;
}

bool apply_window_mode(SDL_Window* window, const std::string& mode)
{
    if (!window)
        return false;
    if (mode == "windowed")
    {
        if (!SDL_SetWindowFullscreen(window, false) || !SDL_SetWindowFullscreenMode(window, nullptr))
            return false;
        SDL_SyncWindow(window);
        SDL_ShowCursor();
        return true;
    }
    if (mode == "borderless")
    {
        if (!SDL_SetWindowFullscreenMode(window, nullptr) || !SDL_SetWindowFullscreen(window, true))
            return false;
        SDL_SyncWindow(window);
        SDL_HideCursor();
        return true;
    }
    if (mode == "fullscreen")
    {
        SDL_DisplayID display = SDL_GetDisplayForWindow(window);
        if (!display)
            display = SDL_GetPrimaryDisplay();
        SDL_DisplayMode exclusive{};
        const SDL_DisplayMode* target_mode = nullptr;
        if (const SDL_DisplayMode* desktop = display ? SDL_GetDesktopDisplayMode(display) : nullptr)
        {
            if (SDL_GetClosestFullscreenDisplayMode(display, desktop->w, desktop->h, desktop->refresh_rate, true, &exclusive))
                target_mode = &exclusive;
        }
        if (!target_mode && display)
        {
            int count = 0;
            if (SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(display, &count))
            {
                if (count > 0 && modes[0])
                {
                    exclusive = *modes[0];
                    target_mode = &exclusive;
                }
                SDL_free(modes);
            }
        }
        if (!SDL_SetWindowFullscreenMode(window, target_mode) || !SDL_SetWindowFullscreen(window, true))
            return false;
        SDL_SyncWindow(window);
        SDL_HideCursor();
        return true;
    }
    SDL_SetError("Unknown window mode: %s", mode.c_str());
    return false;
}

void toggle_window_fullscreen(SDL_Window* window, SDL_Renderer* renderer)
{
    if (!window)
        return;
    const bool is_fullscreen = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
    if (is_fullscreen)
    {
        if (!apply_window_mode(window, "windowed"))
            std::fprintf(stderr, "Cannot switch to windowed mode: %s\n", SDL_GetError());
        else if (renderer)
            apply_aspect_ratio(renderer, window, renderer_aspect_ratio(renderer), true);
        return;
    }
    const char* configured = renderer
        ? SDL_GetStringProperty(SDL_GetRendererProperties(renderer), "sgt.window_mode", "borderless")
        : "borderless";
    const std::string target = (configured && std::strcmp(configured, "fullscreen") == 0) ? "fullscreen" : "borderless";
    if (!apply_window_mode(window, target))
        std::fprintf(stderr, "Cannot switch to %s mode: %s\n", target.c_str(), SDL_GetError());
}

void poll_graphics_settings(SDL_Renderer* renderer)
{
    apply_graphics_shortcut(renderer);
    const auto props = SDL_GetRendererProperties(renderer);
    auto* watcher = static_cast<SettingsWatcher*>(SDL_GetPointerProperty(props, watcher_property, nullptr));
    if (!watcher)
        return;
    const Uint64 now = SDL_GetTicksNS();
    if (now < watcher->next_poll)
        return;
    watcher->next_poll = now + 100000000; // 10 Hz; no background thread touches GPU state.

    FileStamp current;
    if (!read_file_stamp(watcher->applied.settings_file, current))
        return;
    if (!(current == watcher->observed))
    {
        watcher->observed = current;
        watcher->stable_since = now;
        watcher->pending = true;
        return;
    }
    if (!watcher->pending || now - watcher->stable_since < 200000000)
        return;
    watcher->pending = false;

    try
    {
        if (!current.size)
            throw std::runtime_error("Settings file is empty; waiting for a complete edit");
        // Hot reload validates but never rewrites the file or migrates incomplete saves.
        const auto parsed = load_pc_settings(watcher->applied.settings_file, true, false);
        FileStamp after;
        if (!read_file_stamp(watcher->applied.settings_file, after) || !(after == current))
        {
            watcher->pending = true;
            watcher->stable_since = now;
            watcher->observed = after;
            return;
        }

        const auto& next = parsed.graphics;
        auto& previous = watcher->applied;
        if (next.graphics_upgrades != previous.graphics_upgrades)
            SDL_SetBooleanProperty(props, "sgt.graphics_upgrades", next.graphics_upgrades);
        if (next.vsync != previous.vsync && !SDL_SetRenderVSync(renderer, next.vsync ? 1 : 0))
            throw std::runtime_error(SDL_GetError());
        if (next.race_frame_limit != previous.race_frame_limit &&
            !SDL_SetNumberProperty(props, "sgt.race_frame_limit", next.race_frame_limit))
            throw std::runtime_error(SDL_GetError());
        if (std::tie(next.frame_generation_multiplier, next.race_frame_limit) !=
            std::tie(previous.frame_generation_multiplier, previous.race_frame_limit))
            frame_generation::tune(next.frame_generation_multiplier, next.race_frame_limit);
        if (next.high_quality_fonts != previous.high_quality_fonts)
        {
            if (!SDL_SetBooleanProperty(props, "sgt.high_quality_fonts", next.high_quality_fonts))
                throw std::runtime_error(SDL_GetError());
            std::puts("Settings: HD fonts updated.");
        }
        if (next.aspect_ratio != previous.aspect_ratio)
        {
            if (!apply_aspect_ratio(renderer, SDL_GetRenderWindow(renderer), next.aspect_ratio, true))
                throw std::runtime_error(SDL_GetError());
            std::puts("Settings: aspect ratio updated.");
        }
        if (next.window_mode != previous.window_mode)
        {
            SDL_Window* window = SDL_GetRenderWindow(renderer);
            if (!apply_window_mode(window, next.window_mode))
                throw std::runtime_error(SDL_GetError());
            SDL_SetStringProperty(props, "sgt.window_mode", next.window_mode.c_str());
            if (next.window_mode == "windowed")
                apply_aspect_ratio(renderer, window, next.aspect_ratio, true);
            std::printf("Settings: display mode updated (%s).\n", next.window_mode.c_str());
        }
        const bool restart_needed =
            std::tie(next.backend, next.hdr, next.resolution_multiplier, next.mirror_resolution_multiplier,
                     next.dlss_enabled, next.dlss_mode, next.upscaler, next.fsr_mode, next.xess_mode,
                     next.upscaler_mode, next.frame_generation) !=
            std::tie(previous.backend, previous.hdr, previous.resolution_multiplier, previous.mirror_resolution_multiplier,
                     previous.dlss_enabled, previous.dlss_mode, previous.upscaler, previous.fsr_mode, previous.xess_mode,
                     previous.upscaler_mode, previous.frame_generation);
        if (restart_needed)
            std::puts("Settings: backend, HDR, resolution, temporal upscalers and frame generation apply after restarting the game.");
        if (effect_switches_changed(next, previous))
        {
            // Every scene owns resident effect resources; switches only choose passes.
            if (!apply_effect_switches(renderer, next))
                throw std::runtime_error(SDL_GetError());
            std::puts("Settings: effect switches updated without rebuilding GPU resources.");
        }
        if (next.gameplay.ai_difficulty != previous.gameplay.ai_difficulty)
        {
            if (!SDL_SetNumberProperty(props, "sgt.ai_difficulty", next.gameplay.ai_difficulty))
                throw std::runtime_error(SDL_GetError());
            std::puts("Settings: opponent difficulty updated.");
        }
        if (next.gameplay.race_extra_laps != previous.gameplay.race_extra_laps)
        {
            if (!SDL_SetNumberProperty(props, "sgt.race_extra_laps", next.gameplay.race_extra_laps))
                throw std::runtime_error(SDL_GetError());
            std::puts("Settings: extra race laps updated.");
        }
        if (std::tie(next.gameplay.camera_fov, next.gameplay.camera_speed_fov, next.gameplay.camera_chase_distance,
                     next.gameplay.camera_chase_height, next.gameplay.camera_chase_stiffness, next.gameplay.camera_look_to_apex) !=
            std::tie(previous.gameplay.camera_fov, previous.gameplay.camera_speed_fov, previous.gameplay.camera_chase_distance,
                     previous.gameplay.camera_chase_height, previous.gameplay.camera_chase_stiffness, previous.gameplay.camera_look_to_apex))
        {
            if (!apply_camera_tuning(props, next.gameplay))
                throw std::runtime_error(SDL_GetError());
            std::puts("Settings: camera tuning updated.");
        }
        if (!apply_gameplay_bools(props, next.gameplay))
            throw std::runtime_error(SDL_GetError());
        if (std::tie(next.gameplay.randomize_prize_cars, next.gameplay.randomize_official_events, next.gameplay.randomize_career_rivals, next.gameplay.random_starter_car,
                     next.gameplay.starting_cash, next.gameplay.career_grid_size, next.gameplay.career_prize_multiplier,
                     next.gameplay.randomizer_seed) !=
            std::tie(previous.gameplay.randomize_prize_cars, previous.gameplay.randomize_official_events, previous.gameplay.randomize_career_rivals, previous.gameplay.random_starter_car,
                     previous.gameplay.starting_cash, previous.gameplay.career_grid_size, previous.gameplay.career_prize_multiplier,
                     previous.gameplay.randomizer_seed))
        {
            if (!apply_randomizer_settings(props, next.gameplay))
                throw std::runtime_error(SDL_GetError());
            std::puts("Settings: career randomizer updated.");
        }
        if (next.gameplay.speedometer_mph != previous.gameplay.speedometer_mph)
            std::printf("Settings: speedometer units updated (%s).\n", next.gameplay.speedometer_mph ? "MPH" : "km/h");
        apply_wheel_settings(next.wheel);
        previous = next;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "Settings reload rejected; keeping current rendering: %s\n", error.what());
    }
}

SDL_Renderer* GraphicsSettings::create_renderer(SDL_Window* window) const
{
    const auto props = SDL_CreateProperties();
    if (!props)
        throw std::runtime_error(SDL_GetError());
    SDL_SetStringProperty(props, SDL_PROP_RENDERER_CREATE_NAME_STRING, "gpu");
    SDL_SetNumberProperty(props, SDL_PROP_RENDERER_CREATE_PRESENT_VSYNC_NUMBER, vsync ? 1 : 0);
    SDL_SetPointerProperty(props, SDL_PROP_RENDERER_CREATE_WINDOW_POINTER, window);
    SDL_SetStringProperty(props, SDL_PROP_GPU_DEVICE_CREATE_NAME_STRING, driver());
    if (SDL_getenv("SGT_GPU_DEBUG") != nullptr)
    {
        SDL_SetLogPriority(SDL_LOG_CATEGORY_GPU, SDL_LOG_PRIORITY_VERBOSE);
        SDL_SetLogPriority(SDL_LOG_CATEGORY_RENDER, SDL_LOG_PRIORITY_VERBOSE);
        SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, true);
    }
    SDL_SetBooleanProperty(props, SDL_PROP_RENDERER_CREATE_GPU_SHADERS_DXIL_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_RENDERER_CREATE_GPU_SHADERS_SPIRV_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_ANISOTROPY_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_DEPTH_CLAMPING_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_INDIRECT_DRAW_FIRST_INSTANCE_BOOLEAN, true);
    // The compute shaders use SPIR-V 1.3. SDL defaults to Vulkan 1.0.
    SDL_GPUVulkanOptions vulkan_options{};
    vulkan_options.vulkan_api_version = (1u << 22) | (1u << 12); // VK_MAKE_VERSION(1, 1, 0)
    SDL_SetPointerProperty(props, SDL_PROP_GPU_DEVICE_CREATE_VULKAN_OPTIONS_POINTER, &vulkan_options);
    SDL_SetNumberProperty(props, SDL_PROP_RENDERER_CREATE_OUTPUT_COLORSPACE_NUMBER,
                          hdr ? SDL_COLORSPACE_SRGB_LINEAR : SDL_COLORSPACE_SRGB);

    const auto window_props = SDL_GetWindowProperties(window);
    std::printf("Window display %u (%s): HDR=%s, white=%.2f, headroom=%.2f; SDL %d.\n",
                SDL_GetDisplayForWindow(window), SDL_GetDisplayName(SDL_GetDisplayForWindow(window)),
                SDL_GetBooleanProperty(window_props, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, false) ? "on" : "off",
                SDL_GetFloatProperty(window_props, SDL_PROP_WINDOW_SDR_WHITE_LEVEL_FLOAT, 1),
                SDL_GetFloatProperty(window_props, SDL_PROP_WINDOW_HDR_HEADROOM_FLOAT, 1),
                SDL_GetVersion());
#ifdef _WIN32
    const bool want_d3d12 = std::strcmp(driver(), "direct3d12") == 0;
    if (want_d3d12)
        enable_d3d12_dred();
    if (frame_generation)
    {
        if (want_d3d12)
            frame_generation::install_hooks({upscaler, frame_generation_multiplier, race_frame_limit, hdr});
        else
            std::printf("Frame generation requires Direct3D 12; skipped on backend '%s'.\n", backend.c_str());
    }
#endif

    auto* renderer = SDL_CreateRendererWithProperties(props);
    if (hdr && renderer)
    {
        auto* device = SDL_GetGPURendererDevice(renderer);
        const auto format = device ? SDL_GetGPUSwapchainTextureFormat(device, window) : SDL_GPU_TEXTUREFORMAT_INVALID;
        // DLSS and XeSS frame generation present HDR10; the renderer itself stays in floating point.
        if (format != SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT && format != SDL_GPU_TEXTUREFORMAT_R10G10B10A2_UNORM)
        {
            SDL_DestroyRenderer(renderer);
            renderer = nullptr;
            SDL_SetError("16-bit floating-point swapchain unavailable");
        }
    }
    if (hdr && !renderer)
    {
        std::printf("HDR unavailable: %s. Using SDR on the requested backend.\n", SDL_GetError());
        frame_generation::disable_hdr10_output();
        SDL_SetNumberProperty(props, SDL_PROP_RENDERER_CREATE_OUTPUT_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB);
        renderer = SDL_CreateRendererWithProperties(props);
    }
#ifdef _WIN32
    if (!renderer && backend == "auto")
    {
        std::printf("Direct3D 12 unavailable: %s. Trying Vulkan in SDR.\n", SDL_GetError());
        SDL_SetStringProperty(props, SDL_PROP_GPU_DEVICE_CREATE_NAME_STRING, "vulkan");
        SDL_SetNumberProperty(props, SDL_PROP_RENDERER_CREATE_OUTPUT_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB);
        renderer = SDL_CreateRendererWithProperties(props);
    }
#endif
    SDL_DestroyProperties(props);
    if (!renderer)
        throw std::runtime_error("Cannot create renderer backend '" + backend + "' (settings.ini): " + SDL_GetError());

    const auto rprops = SDL_GetRendererProperties(renderer);
    const bool init_ok =
        SDL_SetNumberProperty(rprops, "sgt.race_frame_limit", race_frame_limit) &&
        SDL_SetNumberProperty(rprops, "sgt.mirror_resolution_multiplier", mirror_resolution_multiplier) &&
        SDL_SetBooleanProperty(rprops, "sgt.hd", xbox_hd) &&
        apply_aspect_ratio(renderer, window, aspect_ratio, aspect_ratio == AspectRatio::ultrawide_21_9) &&
        SDL_SetBooleanProperty(rprops, "sgt.unlock_everything", gameplay.unlock_everything) &&
        apply_gameplay_bools(rprops, gameplay) &&
        apply_camera_tuning(rprops, gameplay) &&
        SDL_SetNumberProperty(rprops, "sgt.ai_difficulty", gameplay.ai_difficulty) &&
        SDL_SetNumberProperty(rprops, "sgt.race_extra_laps", gameplay.race_extra_laps) &&
        apply_randomizer_settings(rprops, gameplay) &&
        SDL_SetStringProperty(rprops, "sgt.window_mode", window_mode.c_str()) &&
        SDL_SetBooleanProperty(rprops, "sgt.upscaler.auto", upscaler == "auto") &&
        SDL_SetStringProperty(rprops, "sgt.fsr.mode", upscaler_mode.c_str()) &&
        SDL_SetStringProperty(rprops, "sgt.xess.mode", upscaler_mode.c_str()) &&
        SDL_SetStringProperty(rprops, "sgt.dlss.mode", upscaler_mode == "native" ? "dlaa" : upscaler_mode.c_str()) &&
        SDL_SetBooleanProperty(rprops, "sgt.frame_generation", frame_generation && frame_generation::active()) &&
        SDL_SetBooleanProperty(rprops, "sgt.graphics_upgrades", graphics_upgrades) &&
        SDL_SetNumberProperty(rprops, "sgt.graphics_toggle_serial", Sint64(graphics_toggle_serial)) &&
        apply_effect_switches(renderer, *this) &&
        apply_occlusion_settings(renderer, occlusion);
    if (!init_ok)
    {
        const std::string message = SDL_GetError();
        SDL_DestroyRenderer(renderer);
        throw std::runtime_error("Cannot initialize renderer properties: " + message);
    }

    std::printf("Display output: %s; HDR output=%s; SDR white=%.2f, HDR headroom=%.2fx.\n",
                renderer_hdr(renderer) ? "linear scRGB / RGBA16F" : "sRGB / 8-bit",
                SDL_GetBooleanProperty(rprops, SDL_PROP_RENDERER_HDR_ENABLED_BOOLEAN, false) ? "enabled" : "disabled",
                SDL_GetFloatProperty(rprops, SDL_PROP_RENDERER_SDR_WHITE_POINT_FLOAT, 1),
                SDL_GetFloatProperty(rprops, SDL_PROP_RENDERER_HDR_HEADROOM_FLOAT, 1));
    try
    {
        attach_settings_watcher(renderer, *this);
        apply_wheel_settings(wheel);
    }
    catch (...)
    {
        SDL_DestroyRenderer(renderer);
        throw;
    }

    if (auto* gpu_device = SDL_GetGPURendererDevice(renderer))
    {
        frame_generation::attach_device(gpu_device);
        const char* active_driver = SDL_GetGPUDeviceDriver(gpu_device);
#ifdef _WIN32
        if (active_driver && std::strcmp(active_driver, "direct3d12") == 0)
        {
            using NativeDevice = void*(SDLCALL*)(SDL_GPUDevice*);
            if (auto* sdl_mod = GetModuleHandleW(L"SDL3.dll"))
            {
                if (auto get_device = reinterpret_cast<NativeDevice>(GetProcAddress(sdl_mod, "SDL_SGT_GetD3D12Device_v1")))
                    set_crash_d3d12_device(get_device(gpu_device));
            }
        }
#endif
        const auto* display = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
        const unsigned scale = resolution_multiplier ? resolution_multiplier :
            automatic_scale(display ? display->h : 0, d3d12_dedicated_vram_mb());
        const bool dx12 = active_driver && std::strcmp(active_driver, "direct3d12") == 0;
        const char* selected = !dx12 ? "off" : upscaler == "auto" ? automatic_upscaler(d3d12_vendor_id()) : upscaler.c_str();
        if (!SDL_SetNumberProperty(rprops, "sgt.resolution_multiplier", scale) ||
            !SDL_SetStringProperty(rprops, "sgt.upscaler", selected))
        {
            const std::string message = SDL_GetError();
            set_crash_d3d12_device(nullptr);
            SDL_DestroyRenderer(renderer);
            throw std::runtime_error("Cannot configure GPU defaults: " + message);
        }
        char milestone[192]{};
        std::snprintf(milestone, sizeof(milestone),
                      "GPU ready: %s %dx (mirror %dx) hdr=%d upscaler=%s/%s fg=%s upgrades=%d",
                      active_driver ? active_driver : "unknown", scale,
                      mirror_resolution_multiplier, renderer_hdr(renderer) ? 1 : 0,
                      selected, upscaler_mode.c_str(), frame_generation::active_name(),
                      graphics_upgrades ? 1 : 0);
        crash_context(milestone);
        std::puts(milestone);
    }
    return renderer;
}

OcclusionSettings renderer_occlusion_settings(SDL_Renderer* renderer)
{
    OcclusionSettings settings;
    const auto props = SDL_GetRendererProperties(renderer);
    for (const auto& entry : occlusion_float_props)
        settings.*entry.member = SDL_GetFloatProperty(props, entry.key, settings.*entry.member);
    for (const auto& entry : occlusion_int_props)
        settings.*entry.member = unsigned(SDL_GetNumberProperty(props, entry.key, settings.*entry.member));
    for (const auto& entry : occlusion_bool_props)
        settings.*entry.member = SDL_GetBooleanProperty(props, entry.key, settings.*entry.member);
    return settings;
}

bool renderer_graphics_upgrades(SDL_Renderer* r)
{
    apply_graphics_shortcut(r);
    return read_bool(r, "sgt.graphics_upgrades", true);
}

unsigned renderer_resolution_multiplier(SDL_Renderer* r)
{
    return unsigned(read_int(r, "sgt.resolution_multiplier", 4));
}

unsigned renderer_race_frame_limit(SDL_Renderer* r)
{
    return unsigned(read_int(r, "sgt.race_frame_limit", 60));
}

bool renderer_anisotropic_filtering(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.anisotropic_filtering", true);
}

bool renderer_hdr(SDL_Renderer* r)
{
    return read_int(r, SDL_PROP_RENDERER_OUTPUT_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB) == SDL_COLORSPACE_SRGB_LINEAR;
}

bool renderer_fxaa(SDL_Renderer*)
{
    return false;
}

bool renderer_motion_blur(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.motion_blur", true);
}

bool renderer_depth_of_field(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.depth_of_field", true);
}

bool renderer_hd_textures(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.hd_textures", true);
}

bool renderer_pbr(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.pbr", false);
}

bool renderer_ibl(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.ibl", true);
}

bool renderer_per_pixel_lighting(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.per_pixel_lighting", true);
}

bool renderer_factory_paints(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.factory_paints", true);
}

bool renderer_gtao(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.gtao", true);
}

bool renderer_shadows(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.shadows", true);
}

bool renderer_ssr(SDL_Renderer* r)
{
    return !renderer_path_traced_gi(r) && read_upgraded_bool(r, "sgt.ssr", true);
}

bool renderer_path_traced_gi(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.path_traced_gi", false);
}

bool renderer_ray_reconstruction(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.ray_reconstruction", false);
}

bool renderer_volumetric_lighting(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.volumetric_lighting", true);
}

bool renderer_bloom(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.bloom", true);
}

bool renderer_gt7_tonemapping(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.gran_turismo_7_tonemapping", true);
}

bool renderer_cas(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.fidelityfx_cas", true);
}

bool renderer_track_lighting(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.track_lighting", true);
}

bool renderer_headlight_illumination(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.headlight_illumination", true);
}

bool renderer_dynamic_reflections(SDL_Renderer*)
{
    return true;
}

bool renderer_auto_exposure(SDL_Renderer* r)
{
    return read_upgraded_bool(r, "sgt.auto_exposure", true);
}

AspectRatio renderer_aspect_ratio(SDL_Renderer* r)
{
    return static_cast<AspectRatio>(read_int(r, "sgt.aspect_ratio", 0));
}

bool renderer_widescreen_ui_layout(SDL_Renderer* r)
{
    return renderer_aspect_ratio(r) != AspectRatio::standard_4_3 && !read_bool(r, "sgt.ui_original_layout", false);
}

float renderer_camera_aspect(SDL_Renderer* r)
{
    return read_float(r, "sgt.camera_aspect", 4.f / 3.f);
}

bool renderer_driving_camera_orbit(SDL_Renderer* r)
{
    return read_bool(r, "sgt.driving_camera_orbit", true);
}

int renderer_camera_fov(SDL_Renderer* r)
{
    return int(std::clamp(read_int(r, "sgt.camera_fov", 56), Sint64(40), Sint64(85)));
}

int renderer_camera_speed_fov(SDL_Renderer* r)
{
    return int(std::clamp(read_int(r, "sgt.camera_speed_fov", 0), Sint64(0), Sint64(15)));
}

float renderer_camera_chase_distance(SDL_Renderer* r)
{
    return std::clamp(read_float(r, "sgt.camera_chase_distance", 0.0f), -2.0f, 3.0f);
}

float renderer_camera_chase_height(SDL_Renderer* r)
{
    return std::clamp(read_float(r, "sgt.camera_chase_height", 0.0f), -0.4f, 1.2f);
}

int renderer_camera_chase_stiffness(SDL_Renderer* r)
{
    return int(std::clamp(read_int(r, "sgt.camera_chase_stiffness", 0), Sint64(0), Sint64(10)));
}

int renderer_camera_look_to_apex(SDL_Renderer* r)
{
    return int(std::clamp(read_int(r, "sgt.camera_look_to_apex", 0), Sint64(0), Sint64(15)));
}

bool renderer_ps5_haptics(SDL_Renderer* r)
{
    return renderer_qol(r, "modern_controls") && read_bool(r, "sgt.ps5_haptics", true);
}

bool renderer_qol(SDL_Renderer* r, const char* key)
{
    return read_bool(r, (std::string("sgt.") + key).c_str(), true);
}

bool renderer_car_shop_turntable(SDL_Renderer* r)
{
    return read_bool(r, "sgt.car_shop_turntable", false);
}

bool renderer_enable_unused_cars(SDL_Renderer* r)
{
    return read_bool(r, "sgt.enable_unused_cars", false);
}

bool renderer_enable_online_prize_cars(SDL_Renderer* r)
{
    return read_bool(r, "sgt.enable_online_prize_cars", true);
}

bool renderer_enable_online_upgrade_parts(SDL_Renderer* r)
{
    return read_bool(r, "sgt.enable_online_upgrade_parts", true);
}

bool renderer_unrestricted_upgrades(SDL_Renderer* r)
{
    return read_bool(r, "sgt.unrestricted_upgrades", false);
}

bool renderer_remove_speed_limit(SDL_Renderer* r)
{
    return read_bool(r, "sgt.remove_speed_limit", false);
}

bool renderer_disable_parts_degradation(SDL_Renderer* r)
{
    return read_bool(r, "sgt.disable_parts_degradation", false);
}

bool renderer_custom_paint_studio(SDL_Renderer* r)
{
    return read_bool(r, "sgt.custom_paint_studio", false);
}

bool renderer_all_cars_buyable(SDL_Renderer* r)
{
    return read_bool(r, "sgt.all_cars_buyable", false);
}

bool renderer_randomize_car_prices(SDL_Renderer* r)
{
    return read_bool(r, "sgt.randomize_car_prices", false);
}

std::string renderer_randomize_prize_cars(SDL_Renderer* r)
{
    return read_string(r, "sgt.randomize_prize_cars", "off");
}

std::string renderer_randomize_official_events(SDL_Renderer* r)
{
    return read_string(r, "sgt.randomize_official_events", "off");
}

std::string renderer_randomize_career_rivals(SDL_Renderer* r)
{
    return read_string(r, "sgt.randomize_career_rivals", "off");
}

std::string renderer_random_starter_car(SDL_Renderer* r)
{
    return read_string(r, "sgt.random_starter_car", "off");
}

int renderer_starting_cash(SDL_Renderer* r)
{
    return int(read_int(r, "sgt.starting_cash", 13000));
}

int renderer_career_grid_size(SDL_Renderer* r)
{
    return int(read_int(r, "sgt.career_grid_size", 6));
}

std::string renderer_career_prize_multiplier(SDL_Renderer* r)
{
    return read_string(r, "sgt.career_prize_multiplier", "1x");
}

std::string renderer_randomizer_seed(SDL_Renderer* r)
{
    return read_string(r, "sgt.randomizer_seed", "");
}

bool renderer_speedometer_mph(SDL_Renderer* r)
{
    return read_bool(r, "sgt.speedometer_mph", false);
}

bool renderer_hide_car_scene_ui_on_idle(SDL_Renderer* r)
{
    return read_bool(r, "sgt.hide_car_scene_ui_on_idle", true);
}

bool renderer_goods_preview_360_rotation(SDL_Renderer* r)
{
    return read_bool(r, "sgt.goods_preview_360_rotation", true);
}
} // namespace sgt::host
