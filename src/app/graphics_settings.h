#pragma once
#include <SDL3/SDL.h>
#include <array>
#include <filesystem>
#include <istream>
#include <string>
#include <tuple>
#include "input/wheel_input.h"

namespace sgt::host
{
struct OcclusionSettings
{
    bool gtao_bent_normals = true;
    float gtao_radius = 1.5f;
    float gtao_intensity = 1.f;
    float screen_space_shadows_intensity = 1.f;
    float screen_space_shadows_surface_thickness = .005f;
    float screen_space_shadows_bilinear_threshold = .04f;
    float screen_space_shadows_contrast = 4.f;
    unsigned screen_space_shadows_samples = 16;
    unsigned screen_space_shadows_hard_samples = 0;
    unsigned screen_space_shadows_fade_samples = 8;
    bool screen_space_shadows_ignore_edge_pixels = true;
    bool screen_space_shadows_bilinear_sampling_offset = true;
    bool screen_space_shadows_precision_offset = false;

    bool operator==(const OcclusionSettings& o) const
    {
        return std::tie(gtao_bent_normals, gtao_radius, gtao_intensity, screen_space_shadows_intensity, screen_space_shadows_surface_thickness, screen_space_shadows_bilinear_threshold, screen_space_shadows_contrast, screen_space_shadows_samples, screen_space_shadows_hard_samples, screen_space_shadows_fade_samples, screen_space_shadows_ignore_edge_pixels, screen_space_shadows_bilinear_sampling_offset, screen_space_shadows_precision_offset) ==
               std::tie(o.gtao_bent_normals, o.gtao_radius, o.gtao_intensity, o.screen_space_shadows_intensity, o.screen_space_shadows_surface_thickness, o.screen_space_shadows_bilinear_threshold, o.screen_space_shadows_contrast, o.screen_space_shadows_samples, o.screen_space_shadows_hard_samples, o.screen_space_shadows_fade_samples, o.screen_space_shadows_ignore_edge_pixels, o.screen_space_shadows_bilinear_sampling_offset, o.screen_space_shadows_precision_offset);
    }

    bool operator!=(const OcclusionSettings& o) const
    {
        return !(*this == o);
    }
};

struct GameplaySettings
{
    int ai_difficulty = -1; // -1 follows event progression; 0..4 are authored skill tiers.
    int race_extra_laps = 0; // 0..20 extra laps added to offline circuit races.
    bool goods_preview_360_rotation = true;
    bool driving_camera_orbit = true;
    bool hood_camera = true;
    int camera_fov = 56; // 40..85 vertical FOV degrees (56 = original Xbox).
    int camera_speed_fov = 0; // 0..15 extra vertical FOV degrees at high speed.
    float camera_chase_distance = 0.0f; // -2.0..+3.0 meters added to chase camera distance.
    float camera_chase_height = 0.0f; // -0.4..+1.2 meters added to chase camera height.
    int camera_chase_stiffness = 0; // 0 (original loose 0.04) .. 10 (rigid locked).
    int camera_look_to_apex = 0; // 0..15 degrees max corner yaw anticipation.
    bool speedometer_mph = false;
    bool modern_controls = true;
    bool ps5_haptics = true;
    bool car_shop_turntable = true;
    bool hide_car_scene_ui_on_idle = true;
    bool enable_unused_cars = false;
    bool christmas_mode = false;
    bool unlock_everything = false;
    bool unlimited_money = false;
    std::string unlocked_season = "current";
    bool enable_online_prize_cars = true;
    bool enable_online_upgrade_parts = true;
    bool shop_car_comparison = true;
    bool garage_sorting_favourites = true;
    bool quick_race_retry = true;
    bool show_exit_to_desktop = true;
    bool custom_single_race_opponents = false;
    bool unrestricted_upgrades = false;
    bool remove_speed_limit = false;
    bool disable_parts_degradation = false;
    bool custom_paint_studio = false;
    bool all_cars_buyable = false;
    bool randomize_car_prices = false;
    std::string randomize_prize_cars = "off";
    std::string randomize_official_events = "off";
    std::string randomize_career_rivals = "off";
    std::string random_starter_car = "off";
    int starting_cash = 13000;
    int career_grid_size = 6; // 6 (original), 8, 10, 12, 14 or 16 cars in Career circuit races.
    std::string career_prize_multiplier = "1x"; // 1x (original), 1.5x, 2x, 2.5x or 3x Career cash prizes.
    std::string randomizer_seed;
    bool remember_menu_selections = true;
    bool automatic_controller_prompts = true;
    bool showroom_inspection_controls = true;
    bool grounded_road_markings = true;
    bool save_backup_rotation = true;
};

// These values are stored in launcher.ini. Keep existing choices stable.
enum class AspectRatio
{
    standard_4_3 = 0,
    wide_16_9 = 1,
    ultrawide_21_9 = 2,
    wide_16_10 = 3
};

constexpr SDL_Point logical_size(AspectRatio aspect)
{
    switch (aspect)
    {
    case AspectRatio::wide_16_10: return {640, 400};
    case AspectRatio::wide_16_9: return {640, 360};
    case AspectRatio::ultrawide_21_9: return {1120, 480};
    default: return {640, 480};
    }
}

struct GraphicsSettings
{
    bool graphics_upgrades = false;
    bool high_quality_fonts = true;
    GameplaySettings gameplay;
    WheelSettings wheel;
    OcclusionSettings occlusion;
    std::string backend = "auto";
    std::string window_mode = "windowed";
    std::filesystem::path settings_file;
    unsigned resolution_multiplier = 1; // Original Xbox resolution. 0 is Auto, which uses the current display height.
    unsigned mirror_resolution_multiplier = 1;
    unsigned race_frame_limit = 60; // Global display cap; legacy key. Zero uncaps; logic stays at 60 Hz.
    bool vsync = false;
    AspectRatio aspect_ratio = AspectRatio::standard_4_3;
    bool xbox_hd = false;
    bool anisotropic_filtering = true;
    bool hdr = true;
    bool fxaa = false;
    bool motion_blur = true;
    bool depth_of_field = false;
    bool dlss_enabled = true;
    std::string dlss_mode = "quality";
    std::string upscaler = "auto";
    std::string upscaler_mode = "quality";
    std::string fsr_mode = "quality";
    std::string xess_mode = "quality";
    bool frame_generation = false;
    unsigned frame_generation_multiplier = 0; // Zero lets the vendor or the display rate decide.
    bool pbr = true;
    bool ibl = true;
    bool per_pixel_lighting = true;
    bool factory_paints = true;
    bool hd_textures = true;
    bool gtao = true;
    bool shadows = true;
    bool ssr = false;
    bool path_traced_gi = false;
    bool ray_reconstruction = false;
    bool volumetric_lighting = false;
    bool bloom = true;
    bool gran_turismo_7_tonemapping = true;
    bool fidelityfx_cas = true;
    bool track_lighting = true;
    bool headlight_illumination = true;
    bool dynamic_reflections = true;
    bool auto_exposure = true;

    static const char* automatic_upscaler(uint32_t vendor)
    {
        if (vendor == 0x10de) return "dlss";
        if (vendor == 0x8086) return "xess";
        return "fsr";
    }

    static unsigned automatic_scale(int height, uint64_t vram_mb)
    {
        const unsigned limit = vram_mb && vram_mb <= 4096 ? 2u : 5u;
        const unsigned scale = height > 0 ? (unsigned(height) + 240u) / 480u : 2u;
        return scale < 1 ? 1 : scale > limit ? limit : scale;
    }

    const char* driver() const
    {
#ifdef _WIN32
        return backend == "auto" ? "direct3d12" : backend.c_str();
#else
        return "vulkan";
#endif
    }

    SDL_Renderer* create_renderer(SDL_Window*) const;
};

// Ctrl+G is a temporary comparison override; individual settings are retained.
void request_graphics_toggle();

// Graphics & display renderer property queries.
bool renderer_graphics_upgrades(SDL_Renderer*);
unsigned renderer_resolution_multiplier(SDL_Renderer*);
unsigned renderer_race_frame_limit(SDL_Renderer*);
bool renderer_anisotropic_filtering(SDL_Renderer*);
AspectRatio renderer_aspect_ratio(SDL_Renderer*);
bool renderer_widescreen_ui_layout(SDL_Renderer*);
float renderer_camera_aspect(SDL_Renderer*);
bool renderer_hdr(SDL_Renderer*);
bool renderer_fxaa(SDL_Renderer*);
bool renderer_motion_blur(SDL_Renderer*);
bool renderer_depth_of_field(SDL_Renderer*);
bool renderer_hd_textures(SDL_Renderer*);
bool renderer_pbr(SDL_Renderer*);
bool renderer_ibl(SDL_Renderer*);
bool renderer_per_pixel_lighting(SDL_Renderer*);
bool renderer_factory_paints(SDL_Renderer*);
bool renderer_gtao(SDL_Renderer*);
bool renderer_shadows(SDL_Renderer*);
bool renderer_ssr(SDL_Renderer*);
bool renderer_path_traced_gi(SDL_Renderer*);
bool renderer_ray_reconstruction(SDL_Renderer*);
bool renderer_volumetric_lighting(SDL_Renderer*);
bool renderer_bloom(SDL_Renderer*);
bool renderer_gt7_tonemapping(SDL_Renderer*);
bool renderer_cas(SDL_Renderer*);
bool renderer_track_lighting(SDL_Renderer*);
bool renderer_headlight_illumination(SDL_Renderer*);
bool renderer_dynamic_reflections(SDL_Renderer*);
bool renderer_auto_exposure(SDL_Renderer*);
OcclusionSettings renderer_occlusion_settings(SDL_Renderer*);

// Camera, QoL & mod renderer property queries.
bool renderer_goods_preview_360_rotation(SDL_Renderer*);
bool renderer_driving_camera_orbit(SDL_Renderer*);
int renderer_camera_fov(SDL_Renderer*);
int renderer_camera_speed_fov(SDL_Renderer*);
float renderer_camera_chase_distance(SDL_Renderer*);
float renderer_camera_chase_height(SDL_Renderer*);
int renderer_camera_chase_stiffness(SDL_Renderer*);
int renderer_camera_look_to_apex(SDL_Renderer*);
bool renderer_ps5_haptics(SDL_Renderer*);
bool renderer_car_shop_turntable(SDL_Renderer*);
bool renderer_qol(SDL_Renderer*, const char* key);
bool renderer_hide_car_scene_ui_on_idle(SDL_Renderer*);
bool renderer_enable_unused_cars(SDL_Renderer*);
bool renderer_enable_online_prize_cars(SDL_Renderer*);
bool renderer_enable_online_upgrade_parts(SDL_Renderer*);
bool renderer_unrestricted_upgrades(SDL_Renderer*);
bool renderer_remove_speed_limit(SDL_Renderer*);
bool renderer_disable_parts_degradation(SDL_Renderer*);
bool renderer_custom_paint_studio(SDL_Renderer*);
bool renderer_all_cars_buyable(SDL_Renderer*);
bool renderer_randomize_car_prices(SDL_Renderer*);
std::string renderer_randomize_prize_cars(SDL_Renderer*);
std::string renderer_randomize_official_events(SDL_Renderer*);
std::string renderer_randomize_career_rivals(SDL_Renderer*);
std::string renderer_random_starter_car(SDL_Renderer*);
int renderer_starting_cash(SDL_Renderer*);
int renderer_career_grid_size(SDL_Renderer*);
std::string renderer_career_prize_multiplier(SDL_Renderer*);
std::string renderer_randomizer_seed(SDL_Renderer*);
bool renderer_speedometer_mph(SDL_Renderer*);

// Missing default file uses defaults; an explicitly requested path must exist.
inline constexpr std::array<const char*, 7> xbox_languages{
    "english", "japanese", "german", "french", "spanish", "italian", "greek"};

struct PcSettings
{
    GraphicsSettings graphics;
    bool skip_intro = true;
    bool developer_cheats = false;
    unsigned console_language = 1;
    std::filesystem::path iso;
    std::string system_link_peer = "auto";
    std::string online_directory;
    std::string online_directory_key;
    std::string online_name = "Player";
};

PcSettings load_pc_settings(const std::filesystem::path&, bool required, bool migrate = true);
PcSettings parse_pc_settings(std::istream&, const std::filesystem::path&, bool migrate = false);

// Poll/debounce the per-renderer settings watcher at safe frame boundaries.
void poll_graphics_settings(SDL_Renderer*);
bool apply_window_mode(SDL_Window* window, const std::string& mode);
void toggle_window_fullscreen(SDL_Window* window, SDL_Renderer* renderer);
} // namespace sgt::host
