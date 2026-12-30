#include "app/graphics_settings.h"
#include "render/render_resolution.h"
#include "settings_defaults.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <initializer_list>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>

namespace sgt::host
{
namespace
{
struct BoolGameplayKey
{
    const char* key;
    bool GameplaySettings::* member;
};

constexpr BoolGameplayKey gameplay_bool_keys[]{
    {"hood_camera", &GameplaySettings::hood_camera},
    {"speedometer_mph", &GameplaySettings::speedometer_mph},
    {"modern_controls", &GameplaySettings::modern_controls},
    {"shop_car_comparison", &GameplaySettings::shop_car_comparison},
    {"garage_sorting_favourites", &GameplaySettings::garage_sorting_favourites},
    {"quick_race_retry", &GameplaySettings::quick_race_retry},
    {"show_exit_to_desktop", &GameplaySettings::show_exit_to_desktop},
    {"custom_single_race_opponents", &GameplaySettings::custom_single_race_opponents},
    {"unrestricted_upgrades", &GameplaySettings::unrestricted_upgrades},
    {"remove_speed_limit", &GameplaySettings::remove_speed_limit},
    {"disable_parts_degradation", &GameplaySettings::disable_parts_degradation},
    {"custom_paint_studio", &GameplaySettings::custom_paint_studio},
    {"all_cars_buyable", &GameplaySettings::all_cars_buyable},
    {"randomize_car_prices", &GameplaySettings::randomize_car_prices},
    {"remember_menu_selections", &GameplaySettings::remember_menu_selections},
    {"automatic_controller_prompts", &GameplaySettings::automatic_controller_prompts},
    {"showroom_inspection_controls", &GameplaySettings::showroom_inspection_controls},
    {"grounded_road_markings", &GameplaySettings::grounded_road_markings},
    {"save_backup_rotation", &GameplaySettings::save_backup_rotation},
    {"enable_unused_cars", &GameplaySettings::enable_unused_cars},
    {"christmas_mode", &GameplaySettings::christmas_mode},
    {"unlock_everything", &GameplaySettings::unlock_everything},
    {"unlimited_money", &GameplaySettings::unlimited_money},
    {"enable_online_prize_cars", &GameplaySettings::enable_online_prize_cars},
    {"enable_online_upgrade_parts", &GameplaySettings::enable_online_upgrade_parts},
    {"hide_car_scene_ui_on_idle", &GameplaySettings::hide_car_scene_ui_on_idle},
    {"car_shop_turntable", &GameplaySettings::car_shop_turntable},
    {"ps5_haptics", &GameplaySettings::ps5_haptics},
};

struct BoolGraphicsKey
{
    const char* key;
    bool GraphicsSettings::* member;
};

constexpr BoolGraphicsKey graphics_bool_keys[]{
    {"graphics_upgrades", &GraphicsSettings::graphics_upgrades},
    {"pbr", &GraphicsSettings::pbr},
    {"ibl", &GraphicsSettings::ibl},
    {"per_pixel_lighting", &GraphicsSettings::per_pixel_lighting},
    {"factory_paints", &GraphicsSettings::factory_paints},
    {"gtao", &GraphicsSettings::gtao},
    {"shadows", &GraphicsSettings::shadows},
    {"ssr", &GraphicsSettings::ssr},
    {"path_traced_gi", &GraphicsSettings::path_traced_gi},
    {"ray_reconstruction", &GraphicsSettings::ray_reconstruction},
    {"volumetric_lighting", &GraphicsSettings::volumetric_lighting},
    {"bloom", &GraphicsSettings::bloom},
    {"gran_turismo_7_tonemapping", &GraphicsSettings::gran_turismo_7_tonemapping},
    {"track_lighting", &GraphicsSettings::track_lighting},
    {"headlight_illumination", &GraphicsSettings::headlight_illumination},
    {"auto_exposure", &GraphicsSettings::auto_exposure},
    {"fidelityfx_cas", &GraphicsSettings::fidelityfx_cas},
    {"motion_blur", &GraphicsSettings::motion_blur},
    {"depth_of_field", &GraphicsSettings::depth_of_field},
    {"hd_textures", &GraphicsSettings::hd_textures},
    {"vsync", &GraphicsSettings::vsync},
    {"hdr", &GraphicsSettings::hdr},
    {"anisotropic_filtering", &GraphicsSettings::anisotropic_filtering},
};

constexpr const char* retired_occlusion_keys[]{
    "gtao_radius",
    "gtao_intensity",
    "gtao_bent_normals",
    "screen_space_shadows_intensity",
    "screen_space_shadows_surface_thickness",
    "screen_space_shadows_bilinear_threshold",
    "screen_space_shadows_contrast",
    "screen_space_shadows_samples",
    "screen_space_shadows_hard_samples",
    "screen_space_shadows_fade_samples",
    "screen_space_shadows_ignore_edge_pixels",
    "screen_space_shadows_bilinear_sampling_offset",
    "screen_space_shadows_precision_offset",
};

constexpr const char* retired_graphics_bool_keys[]{
    "ssgi",
    "fxaa",
    "soft_shadows",
    "material_detail",
    "specular_antialiasing",
    "ggx_multiscattering",
    "environment_lighting",
    "reflection_parallax",
    "histogram_exposure",
    "temporal_gtao",
    "headlight_projector",
    "headlight_shadows",
    "distributed_reflection_filtering",
    "screen_space_shadows",
    "dynamic_reflections",
};

std::string trim(std::string s)
{
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}

std::string lower(std::string s)
{
    for (char& c : s)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool contains_key(const char* const* list, size_t count, std::string_view key)
{
    for (size_t i = 0; i < count; ++i)
        if (key == list[i])
            return true;
    return false;
}

bool one_of(std::string_view value, std::initializer_list<const char*> allowed)
{
    for (const char* item : allowed)
        if (value == item)
            return true;
    return false;
}

bool is_safe_label(std::string_view value)
{
    return std::all_of(value.begin(), value.end(), [](unsigned char c)
    {
        return std::isalnum(c) || c == ' ' || c == '-' || c == '_';
    });
}

bool is_digits(std::string_view value)
{
    return !value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char c)
    {
        return c >= '0' && c <= '9';
    });
}

struct ParseState
{
    PcSettings result;
    std::filesystem::path path;
    std::filesystem::path base;
    unsigned line_number = 0;
    bool seen_backend = false;
    bool seen_multiplier = false;
    bool seen_skip_intro = false;
    bool seen_iso = false;
    bool seen_quality_of_life = false;
    bool seen_goods_rotation = false;
    bool seen_camera_orbit = false;
    bool seen_ai_difficulty = false;
    bool legacy_widescreen = false;
    bool legacy_ultrawide = false;
    int ps5_controller = -1;
    std::set<std::string> seen_flags;

    [[noreturn]] void fail(const std::string& message) const
    {
        throw std::runtime_error(path.u8string() + ":" + std::to_string(line_number) + ": " + message);
    }

    void require_unique(const std::string& flag_id, const std::string& label)
    {
        if (!seen_flags.insert(flag_id).second)
            fail("Duplicate " + label);
    }

    bool parse_bool(const std::string& key, const std::string& value) const
    {
        if (value != "true" && value != "false")
            fail(key + " must be true or false");
        return value == "true";
    }
};

bool parse_choice_setting(ParseState& s, const std::string& key, const std::string& value,
                          std::initializer_list<const char*> allowed, std::string& target,
                          const char* error_message)
{
    s.require_unique("game." + key, key);
    if (!one_of(value, allowed))
        s.fail(error_message);
    target = value;
    return true;
}

bool parse_game_only_setting(ParseState& s, std::string key, const std::string& raw_value,
                             const std::string& value)
{
    auto& game = s.result.graphics.gameplay;
    if (key == "online_directory" || key == "online_directory_key")
    {
        s.require_unique(key, key);
        if (raw_value.size() > (key == "online_directory" ? 512u : 128u))
            s.fail("Online directory setting is too long");
        (key == "online_directory" ? s.result.online_directory : s.result.online_directory_key) = raw_value;
        return true;
    }
    if (key == "system_link_peer")
    {
        s.require_unique(key, key);
        s.result.system_link_peer = raw_value;
        return true;
    }
    if (key == "language")
    {
        s.require_unique(key, key);
        const auto found = std::find(xbox_languages.begin(), xbox_languages.end(), value);
        if (found == xbox_languages.end())
            s.fail("Unknown Xbox language: " + value);
        s.result.console_language = unsigned(found - xbox_languages.begin()) + 1;
        return true;
    }
    if (key == "online_name")
    {
        s.require_unique(key, key);
        if (raw_value.empty() || raw_value.size() > 16 || !is_safe_label(raw_value))
            s.fail("online_name must be 1 to 16 letters, digits, spaces, - or _");
        s.result.online_name = raw_value;
        return true;
    }
    if (key == "unlocked_season")
        return parse_choice_setting(s, key, value, {"current", "first", "champion"}, game.unlocked_season,
                                    "unlocked_season must be current, first or champion");
    if (key == "randomize_prize_cars")
        return parse_choice_setting(s, key, value, {"off", "shuffle", "any"}, game.randomize_prize_cars, "randomize_prize_cars must be off, shuffle or any");
    if (key == "randomize_official_events")
        return parse_choice_setting(s, key, value, {"off", "tracks", "tracks_laps"}, game.randomize_official_events, "randomize_official_events must be off, tracks or tracks_laps");
    if (key == "randomize_career_rivals")
        return parse_choice_setting(s, key, value, {"off", "class", "any", "any_s"}, game.randomize_career_rivals, "randomize_career_rivals must be off, class, any or any_s");
    if (key == "random_starter_car")
        return parse_choice_setting(s, key, value, {"off", "starter", "any"}, game.random_starter_car, "random_starter_car must be off, starter or any");
    if (key == "career_prize_multiplier")
        return parse_choice_setting(s, key, value, {"1x", "1.5x", "2x", "2.5x", "3x"}, game.career_prize_multiplier, "career_prize_multiplier must be 1x, 1.5x, 2x, 2.5x or 3x");
    if (key == "starting_cash")
    {
        s.require_unique("game.starting_cash", key);
        // Adjust_career_balance (0x6ff40) caps funds at 999,999,999 hundredths.
        if (!is_digits(value) || value.size() > 7)
            s.fail("Starting cash must be a whole dollar amount from 0 to 9999999");
        game.starting_cash = std::stoi(value);
        return true;
    }
    if (key == "career_grid_size")
    {
        s.require_unique("game.career_grid_size", key);
        if (!one_of(value, {"6", "8", "10", "12", "14", "16"}))
            s.fail("career_grid_size must be 6, 8, 10, 12, 14 or 16");
        game.career_grid_size = std::stoi(value);
        return true;
    }
    if (key == "randomizer_seed")
    {
        s.require_unique("game.randomizer_seed", key);
        if (raw_value.size() > 16 || !is_safe_label(raw_value))
            s.fail("randomizer_seed must be up to 16 letters, digits, spaces, - or _");
        game.randomizer_seed = raw_value;
        return true;
    }
    if (key == "aspect_ratio")
    {
        s.require_unique(key, key);
        if (!one_of(value, {"0", "1", "2", "3"}))
            s.fail("aspect_ratio must be 0 (4:3), 1 (16:9), 2 (21:9) or 3 (16:10)");
        s.result.graphics.aspect_ratio = static_cast<AspectRatio>(value[0] - '0');
        return true;
    }
    if (key == "ps5_controller")
    {
        if (s.ps5_controller >= 0)
            s.fail("Duplicate ps5_controller");
        s.ps5_controller = s.parse_bool(key, value);
        return true;
    }
    if (key == "ultrawide")
    {
        s.require_unique(key, key);
        s.legacy_ultrawide = s.parse_bool(key, value);
        return true;
    }
    if (key == "high_quality_fonts")
    {
        s.require_unique(key, key);
        s.result.graphics.high_quality_fonts = s.parse_bool(key, value);
        return true;
    }
    if (key == "high_quality_ui")
    {
        s.require_unique(key, key);
        (void)s.parse_bool(key, value);
        return true;
    }
    if (key == "developer_cheats")
    {
        s.require_unique("game.developer_cheats", key);
        s.result.developer_cheats = s.parse_bool(key, value);
        return true;
    }
    if (key == "realistic_car_physics" || key == "better_car_simulation")
        return true;
    if (key == "ai_upscaled_ui" || key == "remove_car_shop_shadow" ||
        key == "widescreen_ui_layout" || key == "extra_rival_braking")
    {
        s.require_unique("game." + key, key);
        (void)s.parse_bool(key, value);
        return true;
    }
    if (key == "ai_difficulty")
    {
        if (s.seen_ai_difficulty)
            s.fail("Duplicate ai_difficulty");
        s.seen_ai_difficulty = true;
        if (value == "auto")
            game.ai_difficulty = -1;
        else if (value.size() == 1 && value[0] >= '1' && value[0] <= '5')
            game.ai_difficulty = value[0] - '1';
        else
            s.fail("ai_difficulty must be auto or an integer from 1 to 5");
        return true;
    }
    if (key == "race_extra_laps")
    {
        s.require_unique("game.race_extra_laps", key);
        unsigned parsed_laps = 0;
        if (!is_digits(value) || value.size() > 2 || (parsed_laps = unsigned(std::stoi(value))) > 20u)
            s.fail("race_extra_laps must be an integer from 0 to 20");
        game.race_extra_laps = int(parsed_laps);
        return true;
    }
    if (key == "camera_fov" || key == "camera_speed_fov" ||
        key == "camera_chase_stiffness" || key == "camera_look_to_apex")
    {
        s.require_unique("game." + key, key);
        const int min_val = key == "camera_fov" ? 40 : 0;
        const int max_val = key == "camera_fov" ? 85 : key == "camera_chase_stiffness" ? 10 : 15;
        int parsed = -1;
        if (!is_digits(value) || value.size() > 3 || (parsed = std::stoi(value)) < min_val || parsed > max_val)
            s.fail(key + " must be an integer from " + std::to_string(min_val) + " to " + std::to_string(max_val));
        if (key == "camera_fov") game.camera_fov = parsed;
        else if (key == "camera_speed_fov") game.camera_speed_fov = parsed;
        else if (key == "camera_chase_stiffness") game.camera_chase_stiffness = parsed;
        else game.camera_look_to_apex = parsed;
        return true;
    }
    if (key == "camera_chase_distance" || key == "camera_chase_height")
    {
        s.require_unique("game." + key, key);
        const float min_val = key == "camera_chase_distance" ? -2.0f : -0.4f;
        const float max_val = key == "camera_chase_distance" ? 3.0f : 1.2f;
        float parsed = 0.f;
        size_t end = 0;
        try
        {
            parsed = std::stof(value, &end);
        }
        catch (...)
        {
            s.fail("Invalid " + key);
        }
        if (end != value.size() || !std::isfinite(parsed) || parsed < min_val - 0.001f || parsed > max_val + 0.001f)
            s.fail(key + " out of range");
        parsed = std::clamp(parsed, min_val, max_val);
        if (std::abs(parsed) < 0.0005f)
            parsed = 0.f;
        (key == "camera_chase_distance" ? game.camera_chase_distance : game.camera_chase_height) = parsed;
        return true;
    }

    // Legacy key aliases.
    if (key == "garage_idle_hide_ui")
        key = "hide_car_scene_ui_on_idle";
    else if (key == "ps5_controller_prompts")
        key = "automatic_controller_prompts";

    for (const auto& entry : gameplay_bool_keys)
    {
        if (key == entry.key)
        {
            s.require_unique("game." + key, key);
            game.*entry.member = s.parse_bool(key, value);
            return true;
        }
    }
    return false;
}

void parse_game_or_files_setting(ParseState& s, const std::string& section, const std::string& key,
                                 const std::string& raw_value, const std::string& value)
{
    if (section == "game" && parse_game_only_setting(s, key, raw_value, value))
        return;

    if (key == "driving_camera_orbit")
    {
        if (s.seen_camera_orbit)
            s.fail("Duplicate driving_camera_orbit");
        s.seen_camera_orbit = true;
        s.result.graphics.gameplay.driving_camera_orbit = s.parse_bool(key, value);
        return;
    }
    if (key == "goods_preview_360_rotation")
    {
        if (s.seen_goods_rotation)
            s.fail("Duplicate goods_preview_360_rotation");
        s.seen_goods_rotation = true;
        s.result.graphics.gameplay.goods_preview_360_rotation = s.parse_bool(key, value);
        return;
    }
    if (key == "quality_of_life_improvements")
    {
        if (s.seen_quality_of_life)
            s.fail("Duplicate quality_of_life_improvements");
        s.seen_quality_of_life = true;
        (void)s.parse_bool(key, value);
        return;
    }
    if (key != "iso")
        s.fail("Unknown game setting: " + key);
    if (s.seen_iso)
        s.fail("Duplicate iso");
    s.seen_iso = true;
    if (raw_value.empty())
        s.fail("iso must contain a path");
    s.result.iso = std::filesystem::u8path(raw_value);
    if (s.result.iso.is_relative())
        s.result.iso = s.base / s.result.iso;
    s.result.iso = s.result.iso.lexically_normal();
}

void parse_graphics_setting(ParseState& s, const std::string& section, const std::string& key,
                            const std::string& value)
{
    if (section != "graphics" && !(section == "anti_aliasing" && key == "fxaa"))
        s.fail("Setting outside [graphics]: " + key);

    if (key == "inferred_pbr_materials" || key == "temporal_refinement" ||
        key == "geometry_reflections" || key == "geometry_indirect_lighting")
    {
        (void)s.parse_bool(key, value);
        return;
    }
    if (key == "modern_lighting" || key == "texture_delighting" || key == "frame_generation_multiplier" ||
        contains_key(retired_occlusion_keys, std::size(retired_occlusion_keys), key))
        return;
    if (contains_key(retired_graphics_bool_keys, std::size(retired_graphics_bool_keys), key))
    {
        s.require_unique(key, key);
        (void)s.parse_bool(key, value);
        return;
    }
    if (key == "screen_space_lighting")
    {
        s.require_unique(key, key);
        const bool enabled = s.parse_bool(key, value);
        if (!s.seen_flags.count("gtao")) s.result.graphics.gtao = enabled;
        return;
    }
    for (const auto& entry : graphics_bool_keys)
    {
        if (key != entry.key && !(key == "sun_shadows" && std::string_view(entry.key) == "shadows"))
            continue;
        s.require_unique(entry.key, key);
        s.result.graphics.*entry.member = s.parse_bool(key, value);
        return;
    }
    if (key == "window_mode")
    {
        s.require_unique(key, key);
        if (!one_of(value, {"windowed", "borderless", "fullscreen"}))
            s.fail("window_mode must be windowed, borderless or fullscreen");
        s.result.graphics.window_mode = value;
        return;
    }
    if (key == "race_frame_limit")
    {
        s.require_unique(key, key);
        if (!is_digits(value) || value.size() > 4)
            s.fail("race_frame_limit must be 0 (uncapped) or 30 to 1000");
        const unsigned limit = unsigned(std::stoul(value));
        if (limit != 0 && (limit < 30 || limit > 1000))
            s.fail("race_frame_limit must be 0 (uncapped) or 30 to 1000");
        s.result.graphics.race_frame_limit = limit;
        return;
    }
    if (key == "frame_generation")
    {
        s.require_unique(key, key);
        // Older files stored a toggle here.
        if (!one_of(value, {"off", "auto", "2", "3", "4", "5", "6", "true", "false"}))
            s.fail("frame_generation must be off, auto or 2 to 6");
        s.result.graphics.frame_generation = value != "off" && value != "false";
        s.result.graphics.frame_generation_multiplier = value.size() == 1 ? unsigned(value[0] - '0') : 0u;
        return;
    }
    if (key == "mirror_resolution_multiplier")
    {
        s.require_unique(key, key);
        if (!one_of(value, {"1", "2", "4", "8"}))
            s.fail("mirror_resolution_multiplier must be 1, 2, 4 or 8");
        s.result.graphics.mirror_resolution_multiplier = unsigned(value[0] - '0');
        return;
    }
    if (key == "resolution_multiplier")
    {
        if (s.seen_multiplier)
            s.fail("Duplicate resolution_multiplier");
        s.seen_multiplier = true;
        try
        {
            if (value == "auto")
            {
                s.result.graphics.resolution_multiplier = 0;
                return;
            }
            s.result.graphics.resolution_multiplier = parse_resolution_multiplier(value);
            render_resolution(s.result.graphics.resolution_multiplier);
        }
        catch (const std::exception& error)
        {
            s.fail(error.what());
        }
        return;
    }
    if (key != "backend")
        s.fail("Unknown setting: " + key);
    if (s.seen_backend)
        s.fail("Duplicate graphics backend");
    s.seen_backend = true;
    if (!one_of(value, {"direct3d12", "vulkan", "auto"}))
        s.fail("backend must be direct3d12, vulkan or auto");
    s.result.graphics.backend = value;
}

void finalize_settings(ParseState& s, bool migrate)
{
    auto& gfx = s.result.graphics;
    auto& game = gfx.gameplay;
    if (!s.seen_flags.count("aspect_ratio"))
        gfx.aspect_ratio = s.legacy_ultrawide ? AspectRatio::ultrawide_21_9
                         : s.legacy_widescreen ? AspectRatio::wide_16_9 : AspectRatio::standard_4_3;
    if (s.ps5_controller >= 0)
        game.ps5_haptics = (s.ps5_controller == 1);

    // Merged controls drive their grouped passes unless a legacy file sets a sub-key explicitly.
    gfx.fxaa = false;
    gfx.dynamic_reflections = true;
    if (!s.seen_flags.count("track_lighting"))
        gfx.track_lighting = gfx.pbr;
    if (!s.seen_flags.count("ibl"))
        gfx.ibl = gfx.pbr;
    if (!s.seen_flags.count("per_pixel_lighting"))
        gfx.per_pixel_lighting = gfx.pbr;
    if (!s.seen_flags.count("headlight_illumination"))
        gfx.headlight_illumination = gfx.pbr;
    if (gfx.backend == "vulkan")
        gfx.path_traced_gi = false;
    if (gfx.path_traced_gi)
        gfx.ssr = false;
    if (!s.seen_flags.count("auto_exposure"))
        gfx.auto_exposure = gfx.gran_turismo_7_tonemapping;
    if (!s.seen_flags.count("game.car_shop_turntable"))
        game.car_shop_turntable = game.showroom_inspection_controls;
    if (!s.seen_flags.count("game.shop_car_comparison"))
        game.shop_car_comparison = game.showroom_inspection_controls;
    if (!s.seen_goods_rotation)
        game.goods_preview_360_rotation = game.showroom_inspection_controls;
    if (!s.seen_flags.count("game.remember_menu_selections"))
        game.remember_menu_selections = game.garage_sorting_favourites;
    if (!migrate && !s.seen_backend)
        throw std::runtime_error("Incomplete settings edit: graphics backend is missing");
    if (!s.seen_flags.count("upscaler_mode"))
    {
        const auto& old_mode = gfx.upscaler == "fsr" ? gfx.fsr_mode
                             : gfx.upscaler == "xess" ? gfx.xess_mode
                                                      : gfx.dlss_mode;
        gfx.upscaler_mode = old_mode == "dlaa" ? "native" : old_mode;
    }
    if (gfx.upscaler == "auto" && !gfx.dlss_enabled)
        gfx.upscaler = "off";
}

void log_parsed_settings(const std::filesystem::path& path, const GraphicsSettings& gfx)
{
    std::printf("Graphics settings: %s; requested backend=%s, window_mode=%s, resolution multiplier=%s, anisotropic filtering=%s.\n",
                path.u8string().c_str(), gfx.backend.c_str(), gfx.window_mode.c_str(),
                gfx.resolution_multiplier ? std::to_string(gfx.resolution_multiplier).c_str() : "auto", gfx.anisotropic_filtering ? "16x" : "off");
    std::printf("Presentation: %s.\n",
                gfx.aspect_ratio == AspectRatio::ultrawide_21_9 ? "21:9 ultrawide" :
                gfx.aspect_ratio == AspectRatio::wide_16_10 ? "16:10 widescreen" :
                gfx.aspect_ratio == AspectRatio::wide_16_9 ? "16:9 widescreen" : "4:3 standard");
    std::printf("Lighting passes: pbr=%s, ibl=%s, per_pixel=%s, gtao=%s, screen_space_shadows=%s.\n",
                gfx.pbr ? "on" : "off", gfx.ibl ? "on" : "off", gfx.per_pixel_lighting ? "on" : "off",
                gfx.gtao ? "on" : "off", gfx.shadows ? "on" : "off");
    std::printf("Volumetric sunlight (races): %s.\n", gfx.volumetric_lighting ? "on" : "off");
    std::printf("Graphics quality: GT7 tone mapping=%s, material detail=%s, FidelityFX CAS=%s, temporal refinement=automatic.\n",
                gfx.gran_turismo_7_tonemapping ? "on" : "off", gfx.pbr ? "on" : "off",
                gfx.fidelityfx_cas ? "on" : "off");
    std::printf("Bloom: %s.\n", gfx.bloom ? "on" : "off");
    std::printf("HDR requested: %s.\n", gfx.hdr ? "true" : "false");
    std::printf("Temporal upscaler: %s; mode=%s; frame generation=%s.\n",
                gfx.upscaler.c_str(), gfx.upscaler_mode.c_str(), gfx.frame_generation ? "on" : "off");
}

void migrate_settings_file(const std::filesystem::path& path, const PcSettings& result)
{
    std::ifstream input(path, std::ios::binary);
    const std::string original{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    if (input.bad())
        throw std::runtime_error("Cannot read settings for migration");
    input.close();

    // Reuse the documented template, preserving only options still exposed to players.
    std::map<std::string, std::string> values;
    std::istringstream existing(original);
    std::string line, section;
    while (std::getline(existing, line))
    {
        const auto entry = trim(line.substr(0, line.find_first_of(";#")));
        if (!entry.empty() && entry.front() == '[' && entry.back() == ']')
        {
            section = lower(trim(entry.substr(1, entry.size() - 2)));
            continue;
        }
        const auto equal = entry.find('=');
        if (equal != std::string::npos)
            values[section + "." + lower(trim(entry.substr(0, equal)))] = trim(entry.substr(equal + 1));
    }

    if (values.count("game.iso") && !values.count("files.iso"))
        values["files.iso"] = values["game.iso"];
    values["graphics.upscaler"] = result.graphics.upscaler;
    values["graphics.gtao"] = result.graphics.gtao ? "true" : "false";
    values["graphics.upscaler_mode"] = result.graphics.upscaler_mode;
    values["graphics.shadows"] = result.graphics.shadows ? "true" : "false";
    values["game.aspect_ratio"] = std::to_string(static_cast<int>(result.graphics.aspect_ratio));
    values["game.skip_intro"] = result.skip_intro ? "true" : "false";
    values["game.developer_cheats"] = result.developer_cheats ? "true" : "false";
    values["game.ps5_controller"] = result.graphics.gameplay.ps5_haptics ? "true" : "false";
    values["game.automatic_controller_prompts"] = result.graphics.gameplay.automatic_controller_prompts ? "true" : "false";

    std::istringstream defaults(settings_defaults);
    std::string updated;
    section.clear();
    while (std::getline(defaults, line))
    {
        line = trim(line);
        if (!line.empty() && line.front() == '[' && line.back() == ']')
            section = lower(trim(line.substr(1, line.size() - 2)));
        else if (!line.empty() && line.front() != ';' && line.front() != '#')
        {
            const auto equal = line.find('=');
            if (equal != std::string::npos)
            {
                const auto key = lower(trim(line.substr(0, equal)));
                const auto saved = values.find(section + "." + key);
                if (saved != values.end())
                    line = key + " = " + saved->second;
            }
        }
        updated += line + "\n";
    }
    if (updated == original)
        return;

    std::ofstream output(path, std::ios::binary);
    if (!(output << updated))
        throw std::runtime_error("Cannot migrate settings.ini");
}
} // namespace

PcSettings load_pc_settings(const std::filesystem::path& path, bool required, bool migrate)
{
    if (!std::filesystem::exists(path) && !required)
    {
        std::ofstream defaults(path);
        if (!(defaults << settings_defaults))
            throw std::runtime_error("Cannot create settings.ini beside the executable; game folder must be writable");
        std::printf("Created settings.ini beside the executable.\n");
        defaults.close();
        return load_pc_settings(path, true);
    }

    std::ifstream file(path);
    if (!file)
        throw std::runtime_error("Cannot read settings: " + path.u8string());
    auto result = parse_pc_settings(file, path, migrate);
    file.close();
    if (migrate)
        migrate_settings_file(path, result);
    return result;
}

PcSettings parse_pc_settings(std::istream& file, const std::filesystem::path& path, bool migrate)
{
    ParseState s;
    s.path = path;
    s.result.graphics.settings_file = std::filesystem::absolute(path).lexically_normal();
    s.base = path.filename() == "launcher.ini"
        ? std::filesystem::absolute(path).parent_path().parent_path()
        : std::filesystem::absolute(path).parent_path();
    if (s.base.filename() == "cache")
        s.base = s.base.parent_path();
    s.result.iso = s.base / "sega_gt_online.iso";

    std::string line, section;
    while (std::getline(file, line))
    {
        ++s.line_number;
        if (s.line_number == 1 && line.compare(0, 3, "\xef\xbb\xbf") == 0)
            line.erase(0, 3);
        line = trim(line.substr(0, line.find_first_of(";#")));
        if (line.empty())
            continue;

        if (line.front() == '[' && line.back() == ']')
        {
            section = lower(trim(line.substr(1, line.size() - 2)));
            if (!one_of(section, {"files", "graphics", "startup", "game", "dlss", "anti_aliasing", "wheel"}))
                s.fail("Unknown section [" + section + "]");
            continue;
        }

        const auto equal = line.find('=');
        if (equal == std::string::npos)
            s.fail("Expected key = value");
        const auto key = lower(trim(line.substr(0, equal)));
        const auto raw_value = trim(line.substr(equal + 1));
        const auto value = lower(raw_value);

        if (section == "wheel")
        {
            s.require_unique("wheel." + key, "wheel " + key);
            try
            {
                parse_wheel_setting(s.result.graphics.wheel, key, raw_value);
            }
            catch (const std::exception& error)
            {
                s.fail(error.what());
            }
            continue;
        }
        if ((section == "game" || section == "graphics") && (key == "minimal_ui" || key == "modern_ui"))
        {
            s.require_unique("minimal_ui", "minimal_ui");
            (void)s.parse_bool(key, value);
            continue;
        }
        if ((section == "game" || section == "graphics") && key == "widescreen")
        {
            s.require_unique("widescreen", "widescreen");
            s.legacy_widescreen = s.parse_bool(key, value);
            continue;
        }
        if ((section == "graphics" || section == "anti_aliasing") && key == "upscaler")
        {
            s.require_unique("upscaler", "upscaler");
            if (!one_of(value, {"auto", "off", "dlss", "fsr", "xess"}))
                s.fail("upscaler must be auto, off, dlss, fsr or xess");
            s.result.graphics.upscaler = value;
            continue;
        }
        if ((section == "graphics" || section == "anti_aliasing" || section == "dlss") &&
            one_of(key, {"upscaler_mode", "mode", "dlss_mode", "fsr_mode", "xess_mode"}))
        {
            const std::string mode_key = key == "mode" ? (section == "graphics" ? "upscaler_mode" : "dlss_mode") : key;
            s.require_unique(mode_key, key);
            if (!one_of(value, {"quality", "balanced", "performance", "ultra_performance", "native", "dlaa"}))
                s.fail(key + " must be quality, balanced, performance, ultra_performance or native");
            if (mode_key == "upscaler_mode")
                s.result.graphics.upscaler_mode = (value == "dlaa") ? "native" : value;
            else if (key == "fsr_mode")
                s.result.graphics.fsr_mode = value;
            else if (key == "xess_mode")
                s.result.graphics.xess_mode = value;
            else
                s.result.graphics.dlss_mode = value;
            continue;
        }
        if ((section == "graphics" || section == "anti_aliasing" || section == "dlss") &&
            (key == "dlss" || key == "enabled"))
        {
            s.require_unique("dlss.enabled", "DLSS enabled");
            s.result.graphics.dlss_enabled = s.parse_bool(key, value);
            continue;
        }
        if ((section == "game" || section == "startup") && key == "skip_intro")
        {
            if (s.seen_skip_intro)
                s.fail("Duplicate skip_intro");
            s.seen_skip_intro = true;
            s.result.skip_intro = s.parse_bool(key, value);
            continue;
        }
        if (section == "game" || section == "files")
        {
            parse_game_or_files_setting(s, section, key, raw_value, value);
            continue;
        }
        if (section == "startup")
            s.fail("Unknown startup setting: " + key);

        parse_graphics_setting(s, section, key, value);
    }

    finalize_settings(s, migrate);
    if (file.bad())
        throw std::runtime_error("Failed reading settings: " + path.u8string());
    log_parsed_settings(path, s.result.graphics);
    return s.result;
}
} // namespace sgt::host
