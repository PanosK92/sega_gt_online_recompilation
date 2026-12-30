#include "app/package_paths.h"
#include "app/launcher_adapter.h"
#include "app/launcher_gamepad.h"
#include "app/frontend_shortcuts.h"
#include "app_version.h"
#include "audio/music_folder.h"
#include "render/frame_generation.h"
#include "render/hd_textures.h"
#include "render/render_resolution.h"
#include "settings_defaults.h"
#include "recompilation_launcher.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <utility>
#ifdef _WIN32
#include <shellapi.h>
#else
#include <chrono>
#include <fcntl.h>
#include <unistd.h>
#endif
#include <stdexcept>

namespace sgt::host
{
namespace
{
using namespace recompilation_launcher;

unsigned long current_process_id()
{
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<unsigned long>(getpid());
#endif
}

unsigned long long current_tick_ms()
{
#ifdef _WIN32
    return GetTickCount64();
#else
    return static_cast<unsigned long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}

#ifndef _WIN32
std::vector<std::wstring> split_command_line(const std::wstring& cmd)
{
    std::vector<std::wstring> out;
    size_t i = 0;
    const size_t n = cmd.size();
    while (i < n)
    {
        while (i < n && (cmd[i] == L' ' || cmd[i] == L'\t')) ++i;
        if (i >= n) break;
        std::wstring arg;
        bool in_quotes = false;
        while (i < n)
        {
            if (cmd[i] == L'\\')
            {
                size_t bs = 0;
                while (i < n && cmd[i] == L'\\') { ++bs; ++i; }
                if (i < n && cmd[i] == L'"')
                {
                    arg.append(bs / 2, L'\\');
                    if (bs % 2 == 1) { arg.push_back(L'"'); ++i; }
                    else { in_quotes = !in_quotes; ++i; }
                }
                else
                {
                    arg.append(bs, L'\\');
                }
            }
            else if (cmd[i] == L'"')
            {
                in_quotes = !in_quotes;
                ++i;
            }
            else if (!in_quotes && (cmd[i] == L' ' || cmd[i] == L'\t'))
            {
                break;
            }
            else
            {
                arg.push_back(cmd[i++]);
            }
        }
        out.push_back(std::move(arg));
    }
    return out;
}
#endif

enum Section
{
    display_section,
    graphics_section,
    camera_section,
    gameplay_section,
    mods_section,
    cheats_section,
    interface_section,
    sound_section,
    online_section,
    wheel_section,
    maintenance_section,
    section_count
};

const wchar_t* section_names[section_count]{L"Display", L"Graphics", L"Camera",   L"Gameplay", L"Mods", L"Cheats",
                                            L"Interface", L"Sound", L"Online", L"Wheel", L"Maintenance"};
const wchar_t* section_notes[section_count]{L"Display mode, frame rate and upscaling",
                                            L"Visual upgrades are in development. Press Ctrl+G to compare in game.",
                                            L"Field of view, chase camera and driving views",
                                            L"Driving, rivals and quality of life",
                                            L"Optional rule changes that alter original Xbox gameplay",
                                            L"Unlocks, Career money and race shortcuts",
                                            L"Language, fonts and menus",
                                            L"Play your own music in the game",
                                            L"LAN and multiplayer",
                                            L"Steering wheel, pedals and shifter",
                                            L"Package cleanup"};
const wchar_t* section_icons[section_count]{L"\xE7F4", L"\xE790", L"\xE722", L"\xE7FC", L"\xEA86", L"\xE785",
                                            L"\xE771", L"\xE8D6", L"\xE774", L"\xE804", L"\xE90F"};

const wchar_t* wheel_setup_hint = L"Wheel > Calibrate controls";

std::filesystem::path preferences()
{
    return cache_directory() / "userdata/launcher.ini";
}

struct Presentation
{
    const char* section;
    const char* key;
    int category;
    const wchar_t* label;
    const char* summary;
};

const Presentation presentation[]{
    {"graphics", "backend", display_section, L"Graphics API", "Auto prefers Direct3D 12 and falls back to Vulkan"},
    {"graphics", "window_mode", display_section, L"Display mode", "Windowed, borderless windowed, or fullscreen (Alt+Enter)"},
    {"graphics", "race_frame_limit", display_section, L"Frame limit", "0 = uncapped, or 30-1000 FPS"},
    {"graphics", "vsync", display_section, L"VSync", "Sync to display refresh rate"},
    {"game", "aspect_ratio", display_section, L"Aspect ratio", "4:3 original, 16:10, 16:9 or 21:9 ultrawide"},
    {"graphics", "resolution_multiplier", graphics_section, L"Render resolution", nullptr},
    {"graphics", "upscaler", display_section, L"Upscaler", "Auto uses DLSS on NVIDIA, XeSS on Intel and FSR on AMD"},
    {"graphics", "upscaler_mode", display_section, L"Upscaler quality", "Render scale before upscaling"},
    {"graphics", "frame_generation", display_section, L"Frame generation", "Uses your upscaler's own: DLSS (RTX 40 and 50), XeSS or FSR"},
    {"graphics", "hdr", display_section, L"HDR", "High dynamic range output"},
    {"graphics", "graphics_upgrades", graphics_section, L"Enhanced graphics", "Toggle all effects without losing your settings"},
    {"graphics", "mirror_resolution_multiplier", graphics_section, L"Mirror resolution", nullptr},
    {"graphics", "pbr", graphics_section, L"PBR materials (WIP)", "More realistic paint, metal and headlights"},
    {"graphics", "ibl", graphics_section, L"Image-based lighting (IBL)", "Light cars using the surrounding scenery"},
    {"graphics", "per_pixel_lighting", graphics_section, L"Per-pixel lighting & normals", "Smooth lighting across curved surfaces"},
    {"graphics", "factory_paints", graphics_section, L"OEM car paints", "Factory colors, finishes and paint names"},
    {"graphics", "hd_textures", graphics_section, L"HD PBR textures", "High-resolution car and track textures"},
    {"graphics", "shadows", graphics_section, L"Shadows (WIP)", "Dynamic car, headlight and track shadows"},
    {"graphics", "gtao", graphics_section, L"Ambient occlusion", "CORTAO darkens creases and contact points"},
    {"graphics", "path_traced_gi", graphics_section, L"Aether GI (WIP)", "Multi-bounce global illumination and ray-traced reflections (Direct3D 12, DXR 1.1)"},
    {"graphics", "ray_reconstruction", graphics_section, L"DLSS Ray Reconstruction", "Cleaner, sharper Aether GI on NVIDIA RTX GPUs. Needs the DLSS upscaler"},
    {"graphics", "ssr", graphics_section, L"Screen-space reflections (WIP)", "Aether GI replaces these with ray-traced reflections"},
    {"graphics", "volumetric_lighting", graphics_section, L"Volumetric lighting", "Sun shafts during races"},
    {"graphics", "gran_turismo_7_tonemapping", graphics_section, L"Tone mapping", "GT7 highlight curve and auto exposure"},
    {"graphics", "bloom", graphics_section, L"Bloom", "Soft glow on lights and highlights"},
    {"graphics", "motion_blur", graphics_section, L"Motion blur", "Camera, car and wheel motion blur"},
    {"graphics", "depth_of_field", graphics_section, L"Depth of field (WIP)", "Keep your car in focus and blur the background"},
    {"graphics", "fidelityfx_cas", graphics_section, L"Sharpening", "Sharpen fine detail without affecting the HUD"},
    {"graphics", "anisotropic_filtering", graphics_section, L"Texture filtering", "Sharper road textures and smoother menus"},
    {"game", "camera_fov", camera_section, L"Field of view", "Vertical FOV in degrees for driving views (56\xC2\xB0 original)"},
    {"game", "camera_speed_fov", camera_section, L"Dynamic speed FOV", "Extra FOV smoothly added at high speed"},
    {"game", "camera_chase_distance", camera_section, L"Chase distance", "Move chase camera closer or further from the car"},
    {"game", "camera_chase_height", camera_section, L"Chase height", "Raise or lower the chase camera"},
    {"game", "camera_chase_stiffness", camera_section, L"Chase stiffness", "How tightly the chase camera follows the car (0 = original, 10 = rigid)"},
    {"game", "camera_look_to_apex", camera_section, L"Look to apex", "Smoothly anticipate corners into the turn"},
    {"game", "driving_camera_orbit", camera_section, L"Camera orbit", "Look around with the right stick"},
    {"game", "hood_camera", camera_section, L"Hood camera", "Add hood view to camera cycle"},
    {"game", "skip_intro", gameplay_section, L"Skip intro", "Jump straight to the title screen"},
    {"game", "ai_difficulty", gameplay_section, L"AI difficulty", "Auto per event, or 1 (easy) to 5 (hard)"},
    {"game", "enable_online_prize_cars", gameplay_section, L"Online prize cars", "Unlock 9 Xbox Live prize cars at their original dealers. Likely placeholder prices are rebalanced to fit the Career economy."},
    {"game", "enable_online_upgrade_parts", gameplay_section, L"Online upgrade parts", "Rebalance 7 Xbox Live parts into Career Races with clearer names and descriptions"},
    {"game", "quick_race_retry", gameplay_section, L"Quick retry", "Retry offline races from results"},
    {"game", "modern_controls", gameplay_section, L"Modern controls", "GT7 gamepad layout (RT gas, LT brake/reverse)"},
    {"game", "automatic_controller_prompts", gameplay_section, L"Automatic button prompts", "Match buttons to the active Xbox, PlayStation or Switch controller"},
    {"game", "ps5_controller", gameplay_section, L"DualSense haptics", "Adaptive triggers and enhanced rumble"},
    {"game", "save_backup_rotation", gameplay_section, L"Save backups", "Keep 3 rotating backups per save slot"},
    {"game", "show_exit_to_desktop", mods_section, L"Exit to desktop", "Show a shortcut to close the game and launcher on the main menu and in the Sega GT 2002 garage"},
    {"game", "race_extra_laps", mods_section, L"Extra race laps", "Add extra laps to offline circuit races (Quick Battle, Chronicle, Career)"},
    {"game", "career_grid_size", mods_section, L"Career grid size", "More cars increase CPU and GPU load and can lower FPS. Excludes Drag Racing, Circuit Battle and Winding Road."},
    {"game", "career_prize_multiplier", mods_section, L"Career prize multiplier", "Multiply Career Official and Event race cash prizes (1x-3x)"},
    {"game", "custom_single_race_opponents", mods_section, L"Handpick opponents", "Choose all six cars in Single Race. At any maker screen, press Y (Triangle, Switch X or keyboard I) to load a Garage car."},
    {"game", "enable_unused_cars", mods_section, L"Unreleased cars", "Unlock 11 cars under Opel and X. Likely placeholder prices are rebalanced to fit the Career economy. Six cars also join shuffled grids."},
    {"game", "christmas_mode", mods_section, L"Christmas mode", nullptr},
    {"game", "unlock_everything", cheats_section, L"Unlock everything", "Open all car catalogs, upgrade tiers, Chronicle cars and Career stages"},
    {"game", "unlimited_money", cheats_section, L"Unlimited money", "Keep Career funds at $9,999,999. Saving keeps the balance."},
    {"game", "unlocked_season", cheats_section, L"Career season", "Choose the season for Official and Event races"},
    {"game", "unrestricted_upgrades", cheats_section, L"Unrestricted upgrades", "Remove per-car Parts Shop locks (Weight Reduction, Bolt-on Turbo, Bugatti Veyron)"},
    {"game", "remove_speed_limit", cheats_section, L"Remove speed limit", "Remove the original 268 MPH (432 km/h) hard-coded top speed cap"},
    {"game", "disable_parts_degradation", cheats_section, L"No parts & tire wear", "Disable parts/tire wear and in-race failures to keep peak 100% performance"},
    {"game", "custom_paint_studio", mods_section, L"Custom paint studio", "Repaint owned cars in the Garage with custom colors and PBR finishes ($1,500 per respray)"},
    {"game", "all_cars_buyable", cheats_section, L"All cars buyable", "Make prize-only, stage-locked, Chronicle and Live cars buyable in their retail showrooms"},
    {"game", "randomize_car_prices", mods_section, L"Randomize car prices", "Vary showroom and sell prices realistically (-35% to +40%) using the seed"},
    {"game", "randomize_prize_cars", mods_section, L"Randomize prize cars", "Shuffle the 31 Career prize cars across Official & Event races, or pick any retail car"},
    {"game", "randomize_official_events", mods_section, L"Randomize official events", "Randomize Career Official & circuit Event Race tracks (and optionally lap counts)"},
    {"game", "randomize_career_rivals", mods_section, L"Randomize career rivals", "Shuffle Career grids within event rules. Winding Road is open. Any + S also allows the Veyron and A.K.I.O. as rivals."},
    {"game", "random_starter_car", mods_section, L"Random starter car", "Start a new Career already owning a random car (Starter tier <= $20k or Any car)"},
    {"game", "starting_cash", mods_section, L"Starting cash", "Whole dollars for a new Career ($0–$9,999,999). Original amount $13,000."},
    {"game", "randomizer_seed", mods_section, L"Randomizer seed", "Shared seed for price, prize, rival and starter car randomizers (blank = default)"},
    {"game", "developer_cheats", cheats_section, L"Race cheats", "F9 to finish, F10 to win after GO"},
    {"game", "language", interface_section, L"Language", "Menu and audio language"},
    {"game", "high_quality_fonts", interface_section, L"HD fonts", "4x crisp UI text"},
    {"game", "speedometer_mph", interface_section, L"MPH speedometer", "Display speed in MPH instead of km/h"},
    {"game", "hide_car_scene_ui_on_idle", interface_section, L"Hide idle UI", "Hide menus after 10s idle in car views"},
    {"game", "garage_sorting_favourites", interface_section, L"Garage & menus", "Sorting, favourites and remembered selections"},
    {"game", "showroom_inspection_controls", interface_section, L"Car showroom", "Turntable, manual inspect and car spec compare"},
    {"game", "goods_preview_360_rotation", interface_section, L"360\u00B0 garage goods", "Full 360\xC2\xB0 two-sided preview in Used Parts Shop"},
    {"game", "system_link_peer", online_section, L"System Link", "auto finds players on your local network. Or list the other PCs' IP addresses, or enter off"},
    {"game", "online_name", online_section, L"Player name", "Name shown in online rankings"},
    {"game", "online_directory", online_section, L"Room directory", "Optional room server URL"},
    {"game", "online_directory_key", online_section, L"Directory key", "Optional private server key"},
    {"wheel", "enabled", wheel_section, L"Steering wheel", "Enable wheel, pedals and shifter"},
    {"wheel", "force_feedback", wheel_section, L"Force feedback", "Wheel rumble and haptic feedback"},
    {"wheel", "feedback_gain", wheel_section, L"Feedback strength", "Force feedback gain"},
    {"wheel", "steering_deadzone", wheel_section, L"Steering deadzone", "Center deadzone"},
    {"wheel", "steering_linearity", wheel_section, L"Steering linearity", "Response curve (1.0 = linear)"},
};

void present(Field& f, int index)
{
    std::string label = f.key;
    std::replace(label.begin(), label.end(), '_', ' ');
    label[0] = char(std::toupper(static_cast<unsigned char>(label[0])));
    f.label = wide(label);
    f.rank = 1000 + index;
    f.restart = f.help.find("restart required") != std::string::npos || f.help.find("Restart after changing") != std::string::npos;
    f.live = has_word(f.help, "live") || f.help.find("Updates during play") != std::string::npos;
    f.summary = wide(strip_timing(f.help));
    f.category = f.section == "wheel"         ? wheel_section
                 : f.section == "graphics"    ? graphics_section
                 : f.key.find("online_") == 0 ? online_section
                                              : gameplay_section;
    for (size_t i = 0; i < std::size(presentation); ++i)
    {
        const auto& p = presentation[i];
        if (f.section != p.section || f.key != p.key)
            continue;
        f.category = p.category;
        f.label = p.label;
        f.rank = int(i) * 2;
        if (p.summary)
            f.summary = wide(p.summary);
        break;
    }
    if (f.key == "backend")
    {
#ifdef _WIN32
        f.choices = {"auto", "direct3d12", "vulkan"};
#else
        f.choices = {"auto", "vulkan"};
        f.summary = L"Vulkan (native Linux renderer)";
        if (f.initial == "direct3d12") f.initial = "vulkan";
        if (f.value == "direct3d12") f.value = "vulkan";
#endif
    }
    if (f.key == "window_mode")
        f.choices = {"windowed", "borderless", "fullscreen"};
    if (f.key == "aspect_ratio")
        f.choices = {"0", "3", "1", "2"};
    if (f.key == "upscaler")
    {
        f.choices = {"auto", "off", "dlss", "fsr", "xess"};
#ifndef _WIN32
        f.unavailable = true;
        f.summary = L"Unavailable on Linux (requires Direct3D 12)";
        f.initial = "off";
        f.value = "off";
#endif
    }
    if (f.key == "upscaler_mode")
    {
        f.choices = {"quality", "balanced", "performance", "ultra_performance", "native"};
        f.depends_on = "upscaler";
        f.depends_off = "off";
#ifndef _WIN32
        f.unavailable = true;
        f.summary = L"Unavailable on Linux (requires Direct3D 12)";
#endif
    }
    if (f.key == "frame_generation")
    {
        f.choices = {"off", "auto", "2", "3", "4", "5", "6"};
        f.depends_on = "upscaler";
        f.depends_off = "off";
    }
#ifndef _WIN32
    if (f.key == "frame_generation")
    {
        f.unavailable = true;
        f.summary = L"Unavailable on Linux (requires Direct3D 12)";
        f.initial = "off";
        f.value = "off";
    }
    if (f.key == "path_traced_gi")
    {
        f.unavailable = true;
        f.summary = L"Unavailable on Linux (requires Direct3D 12 / DXR 1.1)";
        f.initial = "false";
        f.value = "false";
    }
    if (f.key == "ray_reconstruction")
    {
        f.unavailable = true;
        f.summary = L"Unavailable on Linux (requires Direct3D 12 and DLSS)";
        f.initial = "false";
        f.value = "false";
    }
#endif
    if (f.key == "ray_reconstruction")
        f.depends_on = "path_traced_gi";
    if (f.key == "hd_textures")
    {
        const size_t count = hd_texture_pack_count();
        if (count == 0)
        {
            f.unavailable = true;
            f.summary = L"Pack not installed — extract textures/ next to the executable";
            f.initial = "false";
            f.value = "false";
        }
        else
        {
            f.summary = L"High-resolution car and track textures (" + std::to_wstring(count) + L" installed)";
        }
    }
    if (f.key == "ibl")
        f.depends_on = "pbr";
    if (f.key == "ps5_controller")
        f.depends_on = "modern_controls";
    if (f.key == "force_feedback" || f.key == "steering_deadzone" || f.key == "steering_linearity")
        f.depends_on = "enabled";
    if (f.key == "feedback_gain")
        f.depends_on = "force_feedback";
    if (f.key == "ai_difficulty")
        f.choices = {"auto", "1", "2", "3", "4", "5"};
    if (f.key == "unlocked_season")
    {
        f.depends_on = "unlock_everything";
        f.choices = {"current", "first", "champion"};
    }
    if (f.key == "randomize_prize_cars")
        f.choices = {"off", "shuffle", "any"};
    if (f.key == "randomize_official_events")
        f.choices = {"off", "tracks", "tracks_laps"};
    if (f.key == "randomize_career_rivals")
        f.choices = {"off", "class", "any", "any_s"};
    if (f.key == "random_starter_car")
        f.choices = {"off", "starter", "any"};
    if (f.key == "career_grid_size")
        f.choices = {"6", "8", "10", "12", "14", "16"};
    if (f.key == "career_prize_multiplier")
        f.choices = {"1x", "1.5x", "2x", "2.5x", "3x"};
    if (f.key == "language")
        f.choices.assign(xbox_languages.begin(), xbox_languages.end());
    if (f.key == "mirror_resolution_multiplier")
        f.choices = {"1", "2", "4", "8"};
    if (f.key == "resolution_multiplier")
    {
        f.choices = {"auto"};
        for (unsigned scale = 1; scale <= max_resolution_multiplier; ++scale)
            f.choices.push_back(std::to_string(scale));
    }
    if (f.key == "iso")
        f.kind = Kind::disc;
    else if (f.section == "wheel" && f.rank >= 1000)
        f.kind = Kind::binding;
    else if (f.value == "true" || f.value == "false")
        f.kind = Kind::toggle;
    else if (!f.choices.empty())
    {
        f.kind = Kind::choice;
        f.dropdown = f.choices.size() >= 3;
    }
    else if (f.key == "steering_deadzone" || f.key == "steering_linearity" ||
             f.key == "feedback_gain" || f.key == "race_extra_laps" ||
             f.key == "camera_fov" || f.key == "camera_speed_fov" ||
             f.key == "camera_chase_distance" || f.key == "camera_chase_height" ||
             f.key == "camera_chase_stiffness" || f.key == "camera_look_to_apex")
        f.kind = Kind::slider;
    if (f.key == "race_extra_laps")
    {
        f.minimum = 0;
        f.maximum = 20;
        f.step = 1;
        f.whole = true;
    }
    if (f.key == "camera_fov")
    {
        f.minimum = 40;
        f.maximum = 85;
        f.step = 1;
        f.whole = true;
    }
    if (f.key == "camera_speed_fov" || f.key == "camera_look_to_apex")
    {
        f.minimum = 0;
        f.maximum = 15;
        f.step = 1;
        f.whole = true;
    }
    if (f.key == "camera_chase_distance")
    {
        f.minimum = -2.0f;
        f.maximum = 3.0f;
        f.step = 0.25f;
    }
    if (f.key == "camera_chase_height")
    {
        f.minimum = -0.4f;
        f.maximum = 1.2f;
        f.step = 0.1f;
    }
    if (f.key == "camera_chase_stiffness")
    {
        f.minimum = 0;
        f.maximum = 10;
        f.step = 1;
        f.whole = true;
    }
    if (f.key == "steering_deadzone")
        f.maximum = .25f;
    if (f.key == "steering_linearity")
    {
        f.minimum = .25f;
        f.maximum = 4;
        f.step = .05f;
    }
    if (f.key == "feedback_gain")
        f.step = .05f;
    f.secret = f.key == "online_directory_key";
    if (f.key == "online_name")
        f.text_limit = 16;
    if (f.key == "randomizer_seed")
    {
        f.text_limit = 16;
        f.placeholder = L"Default (or enter seed)";
    }
    if (f.key == "starting_cash")
    {
        f.text_limit = 7;
        f.placeholder = L"13000";
    }
    if (f.key == "race_frame_limit")
    {
        f.text_limit = 4;
        f.placeholder = L"60";
    }
    if (f.key == "system_link_peer")
    {
        f.text_limit = 255;
        f.placeholder = L"auto, off, or 192.168.1.2, 192.168.1.3";
    }
    if (f.key == "online_directory")
        f.placeholder = L"http://server-ip:27986";
    if (f.secret)
        f.placeholder = L"Shared key";
    if (f.kind == Kind::binding && f.help.empty())
        f.help = "Assigned in Wheel > Calibrate controls.";
}

std::vector<Field> schema()
{
    std::vector<Field> fields;
    std::istringstream in(settings_defaults);
    std::string line, section, help;
    bool after_key = false;
    while (std::getline(in, line))
    {
        line = trim(line);
        if (line.empty())
        {
            help.clear();
            continue;
        }
        if (line.front() == ';')
        {
            if (after_key)
                help.clear();
            after_key = false;
            if (!help.empty())
                help += " ";
            help += trim(line.substr(1));
            continue;
        }
        if (line.front() == '[')
        {
            section = line.substr(1, line.size() - 2);
            help.clear();
            continue;
        }
        auto eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        Field f;
        f.section = section;
        f.key = trim(line.substr(0, eq));
        f.initial = f.value = trim(line.substr(eq + 1));
        f.help = help;
        after_key = true;
        if (f.section != "wheel")
            help.clear();
        present(f, int(fields.size()));
        fields.push_back(std::move(f));
    }
    return fields;
}

void save(const std::vector<Field>& fields,
          const std::filesystem::path& destination = preferences())
{
    // Do not lock an optional uninstalled pack to false in saved preferences so
    // it auto-enables cleanly the moment the user drops textures/ next to the exe.
    std::vector<Field> persistable;
    persistable.reserve(fields.size());
    for (const auto& f : fields)
    {
        if (f.key == "hd_textures" && f.unavailable)
            continue;
        persistable.push_back(f);
    }
    auto text = serialize(persistable);
    std::istringstream input(text);
    parse_pc_settings(input, destination);
    std::filesystem::create_directories(destination.parent_path());
#ifdef _WIN32
    const auto staging = destination.wstring() + L"." + std::to_wstring(current_process_id()) +
                         L"." + std::to_wstring(current_tick_ms()) + L".tmp";
    HANDLE file = CreateFileW(staging.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        throw std::runtime_error("Cannot save launcher choices; check folder permissions");
    DWORD written = 0;
    bool ok = WriteFile(file, text.data(), DWORD(text.size()), &written, nullptr) &&
              written == text.size() && FlushFileBuffers(file);
    CloseHandle(file);
    if (!ok || !MoveFileExW(staging.c_str(), destination.c_str(),
                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        DeleteFileW(staging.c_str());
        throw std::runtime_error("Cannot publish launcher choices; previous choices preserved");
    }
#else
    const std::string staging = destination.string() + "." + std::to_string(current_process_id()) +
                                "." + std::to_string(current_tick_ms()) + ".tmp";
    const int fd = open(staging.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0)
        throw std::runtime_error("Cannot save launcher choices; check folder permissions");
    size_t total = 0;
    bool ok = true;
    while (total < text.size())
    {
        const ssize_t n = write(fd, text.data() + total, text.size() - total);
        if (n <= 0) { ok = false; break; }
        total += static_cast<size_t>(n);
    }
    if (ok) ok = (fsync(fd) == 0);
    close(fd);
    if (!ok || rename(staging.c_str(), destination.c_str()) != 0)
    {
        unlink(staging.c_str());
        throw std::runtime_error("Cannot publish launcher choices; previous choices preserved");
    }
#endif
    // A successful import/save completes migration away from the old player-facing INI.
    std::error_code error;
    if (destination == preferences())
        std::filesystem::remove(cache_directory() / "settings.ini", error);
}

std::vector<Field> restore()
{
    auto fields = schema();
    Values values;
    auto path = preferences();
    if (!std::filesystem::exists(path) && std::filesystem::exists(cache_directory() / "settings.ini"))
    {
        auto legacy = cache_directory() / "settings.ini";
        // Migrate aliases using the existing parser, on a private destination only.
        std::filesystem::create_directories(path.parent_path());
        auto imported = path.parent_path() / "launcher-import.ini";
        std::filesystem::copy_file(legacy, imported,
                                   std::filesystem::copy_options::overwrite_existing);
        try
        {
            load_pc_settings(imported, true);
            std::ifstream file(imported);
            values = read_values(file);
            file.close();
            std::ifstream original(legacy);
            auto source = read_values(original);
            if (source.count("files.iso"))
                values["files.iso"] = source["files.iso"];
            else if (source.count("game.iso"))
                values["files.iso"] = source["game.iso"];
            std::filesystem::remove(imported);
        }
        catch (...)
        {
            std::filesystem::remove(imported);
            throw;
        }
    }
    else if (std::filesystem::exists(path))
    {
        std::ifstream file(path);
        if (!file)
            throw std::runtime_error("Cannot read saved launcher choices");
        values = read_values(file);
    }
    for (auto& f : fields)
    {
        if (auto it = values.find(f.section + "." + f.key); it != values.end())
        {
            f.value = it->second;
            // Frame generation used to be a toggle.
            if (f.key == "frame_generation" && (f.value == "true" || f.value == "false"))
                f.value = f.value == "true" ? "auto" : "off";
        }
        else if (f.section == "graphics" && f.key == "gtao")
        {
            if (auto old = values.find("graphics.screen_space_lighting"); old != values.end())
                f.value = old->second;
        }
        else if (f.section == "game" && f.key == "goods_preview_360_rotation")
        {
            if (auto it_showroom = values.find("game.showroom_inspection_controls"); it_showroom != values.end())
                f.value = it_showroom->second;
        }
#ifndef _WIN32
        if (f.key == "backend" && f.value == "direct3d12") f.value = "auto";
#endif
        if (f.unavailable)
            f.value = f.initial;
    }
    return fields;
}

std::wstring segment_label(const Field& f, const std::string& value)
{
    if (f.key == "backend")
        return value == "direct3d12" ? L"Direct3D 12" : value == "vulkan" ? L"Vulkan" : L"Auto";
    if (f.key == "quality_preset")
        return value == "original" ? L"Original: fastest" : value == "medium" ? L"Medium: strong PC" : value == "high" ? L"High: stronger PC" : value == "ultra" ? L"Ultra: strongest PC" : L"Custom";
    if (f.key == "window_mode")
        return value == "borderless" ? L"Borderless Windowed" : value == "fullscreen" ? L"Fullscreen" : L"Windowed";
    if (f.key == "ai_difficulty")
        return value == "auto" ? L"Auto" : value == "1" ? L"1 (Easy)" : value == "5" ? L"5 (Hard)" : wide(value);
    if (f.key == "aspect_ratio")
        return value == "0" ? L"4:3" : value == "3" ? L"16:10" : value == "1" ? L"16:9" : L"21:9";
    if (value == "auto" && f.section == "graphics") return L"Auto";
    if (f.key == "resolution_multiplier" || f.key == "mirror_resolution_multiplier" || (f.key == "frame_generation" && value != "off"))
        return wide(value) + L"\u00D7";
    if (value == "dlss")
        return L"DLSS";
    if (value == "fsr")
        return L"FSR";
    if (value == "xess")
        return L"XeSS";
    if (f.key == "randomize_prize_cars")
        return value == "shuffle" ? L"Shuffle" : value == "any" ? L"Any car" : L"Off";
    if (f.key == "randomize_official_events")
        return value == "tracks" ? L"Tracks only" : value == "tracks_laps" ? L"Tracks & laps" : L"Off";
    if (f.key == "randomize_career_rivals")
        return value == "class" ? L"Class-matched" : value == "any_s" ? L"Any + S" : value == "any" ? L"Any car" : L"Off";
    if (f.key == "random_starter_car")
        return value == "starter" ? L"Starter tier" : value == "any" ? L"Any car" : L"Off";
    if (f.key == "career_grid_size")
    {
        if (value == "6") return L"Original (6 cars)";
        return wide(value) + L" cars";
    }
    if (f.key == "career_prize_multiplier")
    {
        if (value == "1x") return L"Original (1\u00D7)";
        if (value == "1.5x") return L"1.5\u00D7";
        if (value == "2x") return L"2\u00D7";
        if (value == "2.5x") return L"2.5\u00D7";
        if (value == "3x") return L"3\u00D7";
    }
    if (value == "ultra_performance")
        return L"Ultra Performance";
    auto label = wide(value);
    if (!label.empty())
        label[0] = towupper(label[0]);
    return label;
}

// Counts the player's songs, looking again at most every two seconds so files added while the launcher is open show up.
std::wstring music_summary()
{
    static unsigned long long next_scan = 0;
    static std::wstring text;
    if (current_tick_ms() < next_scan) return text;
    size_t songs = 0;
    const auto albums = scan_music_folder();
    for (const auto& album : albums) songs += album.songs.size();
    text = !songs ? L"No songs yet. Add MP3, FLAC, OGG, WAV or WMA files"
                  : std::to_wstring(songs) + (songs == 1 ? L" song in " : L" songs in ") + std::to_wstring(albums.size()) +
                        (albums.size() == 1 ? L" album" : L" albums") + L", ready for your next game start";
    next_scan = current_tick_ms() + 2000;
    return text;
}

std::wstring summary_of(const Field& f)
{
    if (f.key == "music_folder") return music_summary();
    if (f.key == "mirror_resolution_multiplier")
    {
        const int n = std::atoi(f.value.c_str());
        return L"Rear-view mirror (" + std::to_wstring(220 * n) + L"\u00D7" + std::to_wstring(64 * n) + L")";
    }
    if (f.key == "resolution_multiplier")
    {
        const std::wstring advice = L". Slow? Lower this first.";
        if (f.value == "auto") return L"Match display height up to 5\u00D7" + advice;
        if (std::find(f.choices.begin(), f.choices.end(), f.value) == f.choices.end())
            return L"Select Auto or a scale from 1\u00D7 to 12\u00D7";
        const auto size = render_resolution(parse_resolution_multiplier(f.value));
        return std::to_wstring(size[0]) + L"\u00D7" + std::to_wstring(size[1]) + (f.value == "1" ? L". Original Xbox resolution, fastest." : advice);
    }
    return f.summary;
}

std::wstring slider_text(const Field& f)
{
    float v = float(std::atof(f.value.c_str()));
    wchar_t buffer[32];
    if (f.key == "race_extra_laps")
    {
        const int n = int(std::lround(v));
        if (n <= 0)
            return L"Off";
        swprintf(buffer, 32, L"+%d", n);
    }
    else if (f.key == "camera_fov")
    {
        const int n = int(std::lround(v));
        swprintf(buffer, 32, L"%d\u00B0", n);
    }
    else if (f.key == "camera_speed_fov")
    {
        const int n = int(std::lround(v));
        if (n <= 0)
            return L"Off";
        swprintf(buffer, 32, L"+%d\u00B0", n);
    }
    else if (f.key == "camera_chase_distance")
    {
        if (std::abs(v) < 0.005f)
            return L"Default";
        swprintf(buffer, 32, L"%+.2f m", v);
    }
    else if (f.key == "camera_chase_height")
    {
        if (std::abs(v) < 0.005f)
            return L"Default";
        swprintf(buffer, 32, L"%+.1f m", v);
    }
    else if (f.key == "camera_chase_stiffness")
    {
        const int n = int(std::lround(v));
        if (n <= 0)
            return L"Original";
        if (n >= 10)
            return L"Rigid";
        swprintf(buffer, 32, L"%d", n);
    }
    else if (f.key == "camera_look_to_apex")
    {
        const int n = int(std::lround(v));
        if (n <= 0)
            return L"Off";
        swprintf(buffer, 32, L"%d\u00B0", n);
    }
    else if (f.key == "feedback_gain")
        swprintf(buffer, 32, L"%d%%", int(std::lround(v * 100)));
    else
        swprintf(buffer, 32, L"%.2f", v);
    return buffer;
}

std::wstring binding_text(const Field& f)
{
    if (f.value == "none")
        return L"Unassigned";
    const bool is_axis = std::find(std::begin(wheel_axes), std::end(wheel_axes), f.key) != std::end(wheel_axes);
    try
    {
        const auto b = WheelBinding::decode(f.value, is_axis);
        if (b.index < 0)
            return L"Unassigned";
        if (b.hat)
        {
            std::wstring dir;
            if (b.low & SDL_HAT_UP) dir += L"\u2191";
            if (b.low & SDL_HAT_DOWN) dir += L"\u2193";
            if (b.low & SDL_HAT_LEFT) dir += L"\u2190";
            if (b.low & SDL_HAT_RIGHT) dir += L"\u2192";
            return L"Hat " + std::to_wstring(b.index + 1) + (dir.empty() ? L"" : L" " + dir);
        }
        if (is_axis)
            return L"Axis " + std::to_wstring(b.index + 1) + (b.high < b.low ? L" (inv)" : L"");
        return L"Btn " + std::to_wstring(b.index + 1);
    }
    catch (...)
    {
        return wide(f.value);
    }
}

// Presets change live effects only. Display choices, motion blur, texture packs
// and manufacturer paints are independent preferences.
struct Effect
{
    const char* key;
    int minimum;
};

constexpr Effect effects[] = {
    {"pbr", 1}, {"per_pixel_lighting", 1}, {"anisotropic_filtering", 1},
    {"gran_turismo_7_tonemapping", 1}, {"fidelityfx_cas", 1},
    {"ibl", 2}, {"shadows", 2}, {"bloom", 2},
    {"gtao", 2}, {"ssr", 3}, {"volumetric_lighting", 3}, {"depth_of_field", 3},
    {"path_traced_gi", 4}, // RTGI is opt-in and supplies its own reflections.
};

void refresh_settings(std::vector<Field>& fields, const Field* changed)
{
    auto find = [&](const std::string& key) -> Field&
    {
        for (auto& f : fields)
            if (f.key == key) return f;
        throw std::runtime_error("Missing launcher setting " + key);
    };
    auto& preset = find("quality_preset");
    auto& master = find("graphics_upgrades");
    if (changed == &preset)
    {
        const int level = int(std::find(preset.choices.begin(), preset.choices.end(), preset.value) - preset.choices.begin());
        master.value = level ? "true" : "false";
        if (level)
            for (const auto& effect : effects)
                find(effect.key).value = level >= effect.minimum ? "true" : "false";
    }

    const bool original = master.value == "false";
    preset.value = original ? "original" : "custom";
    for (int level = 1; !original && level <= 3; ++level)
    {
        if (std::all_of(std::begin(effects), std::end(effects), [&](const Effect& effect)
            { return (find(effect.key).value == "true") == (level >= effect.minimum); }))
            preset.value = preset.choices[level];
    }
    master.summary = original ? L"Off is smoothest. On looks better but is much heavier."
                              : L"On and heavy to run. If the game feels slow, turn it off.";
    if (original) preset.summary = L"The original look and the best speed. Right for most PCs.";
    else if (preset.value == "medium") preset.summary = L"The lightest upgrade: better materials, lighting and sharpness.";
    else if (preset.value == "high") preset.summary = L"Heavier: adds environment lighting, shadows, ambient occlusion and bloom.";
    else if (preset.value == "ultra") preset.summary = L"Heaviest: adds screen-space reflections, sun shafts and depth of field.";
    else preset.summary = L"Choose a preset to replace your current mix of effects.";

    const bool vulkan = find("backend").value == "vulkan";
    const bool wheel = find("enabled").value == "true";
    const auto& upscaler = find("upscaler").value;
    const bool dlss = !vulkan && (upscaler == "auto" || upscaler == "dlss");
    const bool ray_tracing = !vulkan && find("path_traced_gi").value == "true";
#ifdef _WIN32
    const unsigned most_frames = frame_generation::maximum_multiplier(upscaler);
    auto& generation = find("frame_generation");
    generation.unavailable = false;
    generation.summary = most_frames > 1 ? L"Auto fits your display. Up to " + std::to_wstring(most_frames) + L"\u00D7 with this upscaler"
                                         : L"DLSS frame generation needs an RTX 40 or 50. Choose FSR or XeSS as the upscaler instead";
    // The setting is hidden without an upscaler, so keep the choice for when one returns.
    if (upscaler != "off")
    {
        generation.choices = {"off"};
        if (most_frames > 1)
        {
            generation.choices.push_back("auto");
        }
        for (unsigned frames = 2; frames <= most_frames; ++frames)
        {
            generation.choices.push_back(std::to_string(frames));
        }
        if (std::find(generation.choices.begin(), generation.choices.end(), generation.value) == generation.choices.end())
        {
            generation.value = generation.choices.back();
        }
    }
#endif
    for (auto& f : fields)
    {
        f.hidden = false;
        if (f.category == graphics_section && &f != &master && &f != &preset && !f.ignores_master)
            f.hidden = original;
        if (f.category == wheel_section && f.key != "enabled")
            f.hidden = !wheel;
        // Nothing reads the room directory or player name yet, so do not offer them.
        if (f.key == "online_name" || f.key == "online_directory" || f.key == "online_directory_key")
            f.hidden = true;
        if (f.key == "upscaler" || f.key == "upscaler_mode" || f.key == "frame_generation" || f.key == "path_traced_gi")
            f.hidden |= vulkan || f.unavailable;
        if (f.key == "ray_reconstruction")
            f.hidden |= !dlss || f.unavailable;
        // Preserve the preferred SSR setting when temporarily using ray tracing.
        if (f.key == "ssr" && ray_tracing)
            f.hidden = true;
        if (!f.depends_on.empty())
            f.hidden |= find(f.depends_on).value == (f.depends_off.empty() ? "false" : f.depends_off);
    }
#ifdef _WIN32
    // Gray it out rather than hide it, so its summary can say what to choose.
    generation.unavailable = most_frames < 2;
#endif
}

void organize_settings(std::vector<Field>& fields)
{
    Field preset;
    preset.section = "launcher";
    preset.key = "quality_preset";
    preset.category = graphics_section;
    preset.kind = Kind::choice;
    preset.label = L"Graphics preset";
    preset.help = "Choose an effects preset or adjust individual effects below. Original keeps your previous settings. Resolution and upscaling are independent.";
    preset.choices = {"original", "medium", "high", "ultra"};
    preset.transient = preset.live = preset.dropdown = true;
    preset.rank = -1;
    fields.push_back(std::move(preset));

    int rank = 2000;
    auto group = [&](int category, const char* key, const wchar_t* label, const wchar_t* summary,
                     std::initializer_list<const char*> members)
    {
        Field header;
        header.kind = Kind::action;
        header.section = "launcher";
        header.category = category;
        header.key = key;
        header.label = label;
        header.summary = summary;
        header.help = "Show or hide " + utf8(label) + ". Search also finds settings inside closed groups.";
        header.disclosure = header.live = header.wide = true;
        header.rank = rank++;
        for (const auto* member : members)
        {
            auto it = std::find_if(fields.begin(), fields.end(), [&](const Field& f) { return f.key == member; });
            if (it == fields.end()) throw std::runtime_error(std::string("Unknown grouped setting ") + member);
            it->category = category;
            it->rank = rank++;
            it->group = key;
        }
        fields.push_back(std::move(header));
    };

    group(display_section, "advanced_display", L"Advanced display", L"Graphics API, HDR, sync and upscaling",
          {"backend", "vsync", "hdr", "upscaler", "upscaler_mode", "frame_generation"});
    group(graphics_section, "materials_lighting", L"Materials and lighting", L"Paint, shading, shadows, reflections and ray tracing",
          {"pbr", "ibl", "per_pixel_lighting", "factory_paints", "shadows", "gtao", "ssr", "path_traced_gi", "ray_reconstruction"});
    group(graphics_section, "image_effects", L"Image and effects", L"Mirrors, filtering, sun shafts, tone mapping and focus",
          {"mirror_resolution_multiplier", "anisotropic_filtering", "volumetric_lighting", "gran_turismo_7_tonemapping", "bloom", "depth_of_field", "fidelityfx_cas"});
    group(camera_section, "camera_tuning", L"Camera tuning", L"Speed FOV, chase position, stiffness and cornering",
          {"camera_speed_fov", "camera_chase_distance", "camera_chase_height", "camera_chase_stiffness", "camera_look_to_apex"});
    group(gameplay_section, "preferences", L"Driving preferences", L"Quick retry, button prompts, DualSense and save backups",
          {"quick_race_retry", "automatic_controller_prompts", "ps5_controller", "save_backup_rotation"});
    group(mods_section, "race_rules", L"Race rules", L"Laps, grid size, winnings and opponent selection",
          {"race_extra_laps", "career_grid_size", "career_prize_multiplier", "custom_single_race_opponents"});
    group(mods_section, "restored_content", L"Cars and parts", L"Xbox Live rewards, unreleased cars, Christmas mode and custom paint",
          {"enable_online_prize_cars", "enable_online_upgrade_parts", "enable_unused_cars", "christmas_mode", "custom_paint_studio"});
    group(mods_section, "career_randomizer", L"Career randomizer", L"Prices, prizes, events, rivals, starting cash and seed",
          {"randomize_car_prices", "randomize_prize_cars", "randomize_official_events", "randomize_career_rivals", "random_starter_car", "starting_cash", "randomizer_seed"});
    group(interface_section, "menus", L"Menus and showroom", L"Idle UI, garage sorting, inspection and previews",
          {"hide_car_scene_ui_on_idle", "garage_sorting_favourites", "showroom_inspection_controls", "goods_preview_360_rotation"});
    group(online_section, "network", L"Network settings", L"System Link multiplayer",
          {"system_link_peer", "online_directory", "online_directory_key"});
    group(wheel_section, "wheel_tuning", L"Wheel tuning", L"Force feedback, deadzone and steering response",
          {"force_feedback", "feedback_gain", "steering_deadzone", "steering_linearity"});
    group(wheel_section, "bindings", L"Control bindings", L"Steering, pedals, buttons and gears", {});
    for (auto& f : fields)
        if (f.kind == Kind::binding)
        {
            f.group = "bindings";
            f.rank = rank++;
        }
    for (auto& f : fields)
        if (f.key == "graphics_upgrades")
        {
            f.rank = -2;
        }
        else if (f.key == "resolution_multiplier")
        {
            f.ignores_master = true;
            f.rank = 0; // After the preset.
        }

    Field notice;
    notice.kind = Kind::notice;
    notice.section = "launcher";
    notice.key = "hardware_notice";
    notice.category = graphics_section;
    notice.rank = -3; // First row, so the settings it covers sit under it.
    notice.label = L"Enhanced graphics are off by default for a reason";
    notice.summary = L"Only touch this section if you know about computers and how strong yours is. Old PC or onboard graphics? Leave it alone.";
    notice.caution = notice.wide = notice.transient = notice.live = notice.ignores_master = true;
    fields.push_back(std::move(notice));

    Field music;
    music.kind = Kind::notice;
    music.section = "launcher";
    music.key = "music_notice";
    music.category = sound_section;
    music.rank = 0;
    music.label = L"Race to your own music";
    music.summary = L"1. Put songs in the music folder next to the game. Each folder inside it becomes an album.  2. Start the game and pause a race.  3. Press Y (Triangle, or I on a keyboard) for Change BGM and pick your album under Change Soundtrack.";
    music.wide = music.transient = music.live = true;
    fields.push_back(std::move(music));

    Field folder;
    folder.kind = Kind::action;
    folder.opens_window = true;
    folder.section = "launcher";
    folder.key = "music_folder";
    folder.category = sound_section;
    folder.rank = 1;
    folder.label = L"Music folder";
    folder.help = "Open the music folder next to the game and add MP3, FLAC, OGG, WAV or WMA songs. Folders become albums. The game reads new songs when it starts.";
    folder.live = folder.transient = true;
    fields.push_back(std::move(folder));

    auto shortcut = [&](const char* key, const wchar_t* label, const wchar_t* button, const wchar_t* summary, const char* help)
    {
        Field f;
        f.kind = Kind::action;
        f.section = "launcher";
        f.category = interface_section;
        f.key = key;
        f.label = label;
        f.summary = summary;
        f.help = help;
        f.opens_window = f.transient = true;
        f.action_label = button;
        f.rank = rank++;
        fields.push_back(std::move(f));
    };
    shortcut("add_to_steam", L"Add to Steam", L"Add", L"Exit Steam first. Adds the game to your last Steam account.",
             "Start Sega GT Online from your Steam library with your saved settings. Your game stays in this folder.");
    shortcut("direct_play", L"Create Play executable", L"Create", L"Start the game directly from LaunchBox or another frontend.",
             "Create a small executable next to the game. Select it in your frontend to skip the launcher. Keep both files together.");
    refresh_settings(fields, nullptr);
}

Config configuration()
{
    Config config;
    config.title = L"Sega GT Online v" SGT_VERSION_WIDE;
    config.wordmark = L"SEGA GT";
    config.subtitle = L"ONLINE";
    config.close_launcher_code = exit_to_desktop_code;
    config.disc_prompt = L"Choose your Sega GT Online disc image or extracted default.xbe";
    config.disc_filter = L"Xbox disc images or extracted default.xbe\0*.iso;*.xiso;default.xbe\0All files\0*.*\0";
    config.binding_hint = wheel_setup_hint;
    config.cleanup_warning = L"Delete the entire cache, including saved games, replays, photos and settings? This cannot be undone.";
    config.cleanup_detail = L"The next launch restores support files and prepares assets from your disc.";
    config.cleanup_summary = L"Delete cached assets, settings and all player saves";
    config.graphics_master = "graphics_upgrades";
    config.hero_resource = 40;
    for (int i = 0; i < section_count; ++i)
        config.sections.push_back({section_names[i], section_notes[i], section_icons[i]});
    config.refresh = refresh_settings;
    config.restore = [] {
        auto fields = restore();
        int enabled_rank = 0;
        for (const auto& f : fields)
            if (f.section == "wheel" && f.key == "enabled")
                enabled_rank = f.rank;
        Field setup;
        setup.kind = Kind::action;
        setup.opens_window = true;
        setup.section = "wheel";
        setup.key = "calibrate";
        setup.category = wheel_section;
        setup.rank = enabled_rank + 1;
        setup.label = L"Calibrate controls";
        setup.summary = L"Bind steering, pedals, shifter and buttons";
        setup.help = "Open the wheel calibration tool to bind steering, pedals, paddles, handbrake and H-pattern gears. Updates during play.";
        setup.restart = false;
        setup.live = true;
        fields.push_back(std::move(setup));
        organize_settings(fields);
        return fields;
    };
    const auto game = quote(wide(executable().u8string()));
    config.action_command = [game](const std::string& key, const std::vector<Field>&) {
        if (key == "music_folder") return game + L" --open-music-folder";
        if (key == "add_to_steam") return game + L" --add-to-steam --show-result";
        if (key == "direct_play") return game + L" --create-play-shortcut --show-result";
        if (key != "calibrate") throw std::runtime_error("Unknown launcher action " + key);
        return game + L" --wheel-setup";
    };
    config.binding_command = [game](const Field& field, const std::vector<Field>&) {
        if (field.section != "wheel") throw std::runtime_error("Unknown binding section");
        return game + L" --wheel-setup --control " + quote(wide(field.key));
    };
    config.binding_text = binding_text;
    config.save = [](const std::vector<Field>& fields)
    {
        save(fields);
    };
    config.segment_label = segment_label;
    config.summary = summary_of;
    config.slider_text = slider_text;
    config.launch_command = [game](const std::vector<Field>& fields)
    {
        std::istringstream input(serialize(fields));
        auto config = parse_pc_settings(input, preferences());
        if (!std::filesystem::is_regular_file(config.iso))
            throw std::runtime_error("Choose a Sega GT Online ISO, XISO or extracted default.xbe first.");
        std::wstring command = game + L" --play --launcher-child";
        for (const auto& f : fields)
            if (f.kind != Kind::action && !f.transient) command += L" --set " + quote(wide(f.section + "." + f.key + "=" + f.value));
        if (command.size() >= 32767)
            throw std::runtime_error("The launch arguments are too long");
        return command;
    };
    return config;
}
} // namespace

PcSettings launch_settings(const std::vector<std::string>& overrides)
{
    auto fields = restore();
    std::set<std::string> seen;
    for (const auto& option : overrides)
    {
        auto equal = option.find('=');
        if (equal == std::string::npos)
            throw std::runtime_error("--set expects section.key=value");
        auto key = option.substr(0, equal);
        if (key == "graphics.screen_space_lighting") key = "graphics.gtao";
        if (!seen.insert(key).second)
            throw std::runtime_error("Duplicate launch setting: " + key);
        auto field = std::find_if(fields.begin(), fields.end(),
                                  [&](auto& f)
                                  {
                                      return f.section + "." + f.key == key;
                                  });
        if (field == fields.end())
            throw std::runtime_error("Unknown launch setting: " + key);
        field->value = option.substr(equal + 1);
    }
    std::istringstream input(serialize(fields));
    return parse_pc_settings(input, preferences());
}

void save_wheel_settings(const WheelSettings& wheel)
{
    auto fields = restore();
    for (auto& f : fields)
    {
        if (f.section != "wheel") continue;
        if (f.key == "enabled") f.value = wheel.enabled ? "true" : "false";
        if (f.key == "force_feedback") f.value = wheel.force_feedback ? "true" : "false";
        if (f.key == "feedback_gain") f.value = std::to_string(wheel.feedback_gain);
        if (f.key == "steering_linearity") f.value = std::to_string(wheel.linearity);
        if (f.key == "steering_deadzone") f.value = std::to_string(wheel.deadzone);
        for (size_t i = 0; i < wheel.axes.size(); ++i)
            if (f.key == wheel_axes[i]) f.value = wheel.axes[i].encode();
        for (size_t i = 0; i < wheel.buttons.size(); ++i)
            if (f.key == wheel_buttons[i]) f.value = wheel.buttons[i].encode();
    }
    save(fields);
}

int run_launcher()
{
    LauncherGamepads pads;
    auto ui = configuration();
    ui.gamepad = [&](bool active) { return pads.poll(active); };
    return recompilation_launcher::run(ui);
}

int verify_launcher()
{
    const auto ui = configuration();
    auto view = ui.restore();
    recompilation_launcher::validate(ui, view);
    LauncherGamepads{}.verify();
    auto control_by_key = [&](const char* key) -> Field&
    {
        for (auto& f : view)
            if (f.key == key) return f;
        throw std::runtime_error(std::string("Missing launcher control ") + key);
    };
    for (const auto& item : view)
        if (!item.group.empty() && !control_by_key(item.group.c_str()).disclosure)
            throw std::runtime_error("Launcher control has no group");
    if (serialize(view) != serialize(restore()))
        throw std::runtime_error("Launcher presentation changed saved game settings");
    auto resolution = control_by_key("resolution_multiplier");
    if (!resolution.dropdown || resolution.choices.size() != 13 || resolution.choices.front() != "auto")
        throw std::runtime_error("Render resolution must offer Auto and 1x through 12x");
    for (unsigned n = 1; n <= 12; ++n)
    {
        resolution.value = resolution.choices[n];
        if (resolution.value != std::to_string(n) ||
            ui.summary(resolution).find(std::to_wstring(640 * n) + L"\u00D7" + std::to_wstring(480 * n) + L".") != 0 ||
            launch_settings({"graphics.resolution_multiplier=" + resolution.value}).graphics.resolution_multiplier != n)
            throw std::runtime_error("Render resolution dropdown does not match the renderer");
    }
    const auto& aspect = control_by_key("aspect_ratio");
    const auto [width, height] = logical_size(launch_settings({"game.aspect_ratio=3"}).graphics.aspect_ratio);
    if (!aspect.dropdown || !aspect.live || aspect.restart || aspect.initial != "1" ||
        aspect.choices != std::vector<std::string>{"0", "3", "1", "2"} ||
        ui.segment_label(aspect, "3") != L"16:10" || width * 10 != height * 16)
        throw std::runtime_error("Unexpected aspect ratio choices or live display settings");
    const auto& difficulty = control_by_key("ai_difficulty");
    const auto& language = control_by_key("language");
    if (!difficulty.dropdown || difficulty.choices != std::vector<std::string>{"auto", "1", "2", "3", "4", "5"} ||
        !language.dropdown || !std::equal(language.choices.begin(), language.choices.end(),
                                         xbox_languages.begin(), xbox_languages.end()))
        throw std::runtime_error("AI difficulty or language dropdown lost an option");
    const auto& music = control_by_key("music_folder");
    if (music.category != sound_section || !music.opens_window || control_by_key("music_notice").category != sound_section ||
        ui.summary(music).empty() || ui.action_command("music_folder", view).find(L" --open-music-folder") == std::wstring::npos)
        throw std::runtime_error("The Sound section must explain and open the music folder");
    const auto& exit_option = control_by_key("show_exit_to_desktop");
    if (exit_option.kind != Kind::toggle || exit_option.initial != "true" || !exit_option.live ||
        exit_option.category != mods_section || launch_settings({"game.show_exit_to_desktop=false"}).graphics.gameplay.show_exit_to_desktop)
        throw std::runtime_error("Exit to desktop must be a live, default-on mod");
    for (const auto* key : {"unlock_everything", "unlimited_money", "all_cars_buyable", "unrestricted_upgrades",
                            "remove_speed_limit", "disable_parts_degradation", "developer_cheats"})
    {
        const auto& cheat = control_by_key(key);
        if (cheat.category != cheats_section || cheat.kind != Kind::toggle || cheat.initial != "false" ||
            !cheat.group.empty() || !visible_setting(view, cheat, false))
            throw std::runtime_error(std::string("Missing opt-in Cheats toggle for ") + key);
    }
    const auto& season = control_by_key("unlocked_season");
    if (season.category != cheats_section || season.initial != "current" || season.depends_on != "unlock_everything")
        throw std::runtime_error("Career season must follow Unlock everything");
    const auto& christmas = control_by_key("christmas_mode");
    if (christmas.kind != Kind::toggle || christmas.initial != "false" || !christmas.restart ||
        christmas.live || christmas.category != mods_section || christmas.group != "restored_content")
        throw std::runtime_error("Christmas mode must be an opt-in, restart-only Cars and parts mod");
    auto& rivals = control_by_key("randomize_career_rivals");
    if (visible_setting(view, rivals, false) || !visible_setting(view, rivals, true))
        throw std::runtime_error("Collapsed rival settings must remain searchable");
    control_by_key("career_randomizer").expanded = true;
    if (!visible_setting(view, rivals, false))
        throw std::runtime_error("Career randomizer did not expand");
    auto& preset = control_by_key("quality_preset");
    for (const std::string name : {"medium", "high", "ultra"})
    {
        preset.value = name;
        ui.refresh(view, &preset);
        if (preset.value != name || control_by_key("graphics_upgrades").value != "true" ||
            control_by_key("shadows").value != (name == "medium" ? "false" : "true") ||
            control_by_key("ssr").value != (name == "ultra" ? "true" : "false") ||
            control_by_key("path_traced_gi").value != "false")
            throw std::runtime_error("Graphics preset did not apply consistently");
    }
#ifdef _WIN32
    control_by_key("backend").value = "auto";
    control_by_key("path_traced_gi").value = "true";
    ui.refresh(view, nullptr);
    if (!control_by_key("ssr").hidden || control_by_key("gtao").hidden)
        throw std::runtime_error("Aether GI should only replace screen-space reflections");
    auto& upscaler_choice = control_by_key("upscaler");
    const auto previous_upscaler = upscaler_choice.value;
    upscaler_choice.value = "dlss";
    ui.refresh(view, nullptr);
    const bool offered = !control_by_key("ray_reconstruction").hidden;
    upscaler_choice.value = "fsr";
    ui.refresh(view, nullptr);
    if (!offered || !control_by_key("ray_reconstruction").hidden)
        throw std::runtime_error("Ray Reconstruction must follow Aether GI and the DLSS upscaler");
    const struct
    {
        const char* upscaler;
        uint32_t vendor;
        const wchar_t* adapter;
        unsigned most;
    } limits[]{
        {"dlss", 0x10de, L"NVIDIA GeForce RTX 5070 Ti", 6}, {"auto", 0x10de, L"NVIDIA GeForce RTX 5090 Laptop GPU", 6},
        {"dlss", 0x10de, L"NVIDIA GeForce RTX 4070", 2}, {"dlss", 0x10de, L"NVIDIA RTX 2000 Ada Generation", 2},
        {"dlss", 0x10de, L"NVIDIA GeForce RTX 3080", 1}, {"dlss", 0x1002, L"AMD Radeon RX 9070", 1},
        {"fsr", 0x10de, L"NVIDIA GeForce RTX 5070 Ti", 2}, {"auto", 0x1002, L"AMD Radeon RX 9070", 2},
        {"xess", 0x10de, L"NVIDIA GeForce RTX 5070 Ti", 2}, {"auto", 0x8086, L"Intel(R) Arc(TM) B580 Graphics", 4}};
    for (const auto& limit : limits)
    {
        if (frame_generation::maximum_multiplier(limit.upscaler, limit.vendor, limit.adapter) != limit.most)
            throw std::runtime_error(std::string("Wrong frame generation limit for ") + limit.upscaler);
    }
    auto& generation_choice = control_by_key("frame_generation");
    generation_choice.value = "6";
    upscaler_choice.value = "fsr";
    ui.refresh(view, &upscaler_choice);
    if (generation_choice.hidden || generation_choice.value != "2" || generation_choice.choices != std::vector<std::string>{"off", "auto", "2"})
        throw std::runtime_error("The frame generation choices did not follow the upscaler");
    generation_choice.value = "off";
    upscaler_choice.value = previous_upscaler;
    control_by_key("path_traced_gi").value = "false";
    ui.refresh(view, nullptr);
    if (control_by_key("ssr").hidden || control_by_key("ssr").value != "true")
        throw std::runtime_error("Aether GI did not restore the preferred reflection setting");
#endif
    control_by_key("shadows").value = "false";
    ui.refresh(view, nullptr);
    if (preset.value != "custom") throw std::runtime_error("Custom graphics were not recognized");
    preset.value = "original";
    ui.refresh(view, &preset);
    if (!control_by_key("pbr").hidden || control_by_key("graphics_upgrades").value != "false")
        throw std::runtime_error("Original graphics did not hide inactive controls");
    if (!visible_setting(view, control_by_key("resolution_multiplier"), false) || !control_by_key("resolution_multiplier").ignores_master)
        throw std::runtime_error("Render resolution must stay usable with original graphics");
    control_by_key("graphics_upgrades").value = "true";
    ui.refresh(view, nullptr);
    if (preset.value != "custom" || control_by_key("shadows").value != "false")
        throw std::runtime_error("Original mode lost customized effects");
    control_by_key("enabled").value = "false";
    ui.refresh(view, nullptr);
    if (!control_by_key("calibrate").hidden || !control_by_key("steering").hidden)
        throw std::runtime_error("Inactive wheel controls are visible");
    control_by_key("enabled").value = "true";
    control_by_key("bindings").expanded = true;
    ui.refresh(view, nullptr);
    if (!visible_setting(view, control_by_key("steering"), false))
        throw std::runtime_error("Wheel bindings did not expand");
    const auto test_directory = std::filesystem::temp_directory_path() /
                                ("sgt-launcher-check-" + std::to_string(current_process_id()) +
                                 "-" + std::to_string(current_tick_ms()));
    if (!std::filesystem::create_directory(test_directory))
        throw std::runtime_error("Cannot create launcher verification directory");

    struct Cleanup
    {
        std::filesystem::path directory;

        ~Cleanup()
        {
            std::error_code error;
            std::filesystem::remove_all(directory, error);
        }
    } cleanup{test_directory};
    for (const auto* key : {"add_to_steam", "direct_play"})
    {
        const auto& action = control_by_key(key);
        if (action.kind != Kind::action || !action.transient || !action.opens_window ||
            ui.action_command(key, view).find(L" --show-result") == std::wstring::npos)
            throw std::runtime_error("Invalid frontend action");
    }
    verify_frontend_shortcuts(test_directory);

    auto defaults = schema();
    organize_settings(defaults);
    for (const auto& item : defaults)
        if ((item.key == "quality_preset" && item.value != "original") ||
            (item.key == "graphics_upgrades" && item.value != "false") ||
            (item.key == "backend" && item.value != "auto") ||
            (item.key == "starting_cash" && (item.kind != Kind::text || item.value != "13000" || item.text_limit != 7)) ||
            (item.key == "resolution_multiplier" && item.value != "1") ||
            (item.key == "upscaler" && !item.unavailable && item.value != "auto"))
            throw std::runtime_error("Unexpected startup default for " + item.key);

    auto saved_fields = schema();
    for (auto& field : saved_fields)
        if (field.key == "online_name")
            field.value = "Panos";
        else if (field.key == "starting_cash")
            field.value = "9999";
        else if (field.key == "mirror_resolution_multiplier")
            field.value = "8";
        else if (field.key == "aspect_ratio")
            field.value = "3";
        else if (field.key == "race_frame_limit")
            field.value = "143";
        else if (field.key == "vsync")
            field.value = "true";
        else if (field.key == "window_mode")
            field.value = "borderless";
        else if (field.key == "upscaler_mode")
            field.value = "ultra_performance";
        else if (field.key == "frame_generation")
            field.value = "4";
        else if (field.key == "race_extra_laps")
            field.value = "5";
        else if (field.key == "camera_fov")
            field.value = "72";
        else if (field.key == "camera_speed_fov")
            field.value = "8";
        else if (field.key == "camera_chase_distance")
            field.value = "1.25";
        else if (field.key == "camera_chase_height")
            field.value = "0.4";
        else if (field.key == "camera_chase_stiffness")
            field.value = "6";
        else if (field.key == "camera_look_to_apex")
            field.value = "9";
    // Exercise the same command line the launcher passes to CreateProcessW.
    // The adapter only checks that the chosen disc exists before launch.
    const auto test_disc = test_directory / "disc with spaces.iso";
    std::ofstream(test_disc).close();
    auto profile = schema();
    for (auto& field : profile)
    {
        if (field.kind == Kind::disc) field.value = test_disc.u8string();
        else if (field.kind == Kind::toggle) field.value = field.initial == "true" ? "false" : "true";
        else if (field.key == "frame_generation") field.value = "2"; // Higher values depend on the upscaler and GPU.
        else if (field.kind == Kind::choice)
            field.value = field.initial == field.choices.back() ? field.choices.front() : field.choices.back();
        else if (field.kind == Kind::slider)
            field.value = field.whole ? std::to_string(int(std::lround(field.maximum))) : std::to_string(field.maximum);
        else if (field.kind == Kind::binding) field.value = field.key + "/control/1/-32768/32767";
        else if (field.key == "system_link_peer") field.value = "127.0.0.1:37681, 127.0.0.1:37682";
        else if (field.key == "online_name") field.value = "Test Driver";
        else if (field.key == "online_directory") field.value = "http://localhost:27986";
        else if (field.key == "online_directory_key") field.value = "key with spaces";
        else if (field.key == "starting_cash") field.value = "49123";
        else if (field.key == "randomizer_seed") field.value = "SEGA_2002";
        else if (field.key == "race_frame_limit") field.value = "144";
        if (field.value == field.initial)
            throw std::runtime_error("Launcher command check needs a second value for " + field.key);
    }
    const auto command = configuration().launch_command(profile);
    auto organized_profile = profile;
    organize_settings(organized_profile);
    if (ui.launch_command(organized_profile) != command)
        throw std::runtime_error("Launcher groups changed the game command");
    std::vector<std::wstring> parsed_args;
#ifdef _WIN32
    int argc = 0;
    const std::unique_ptr<wchar_t*, decltype(&LocalFree)> args(CommandLineToArgvW(command.c_str(), &argc), LocalFree);
    if (args)
    {
        for (int i = 0; i < argc; ++i) parsed_args.emplace_back(args.get()[i]);
    }
#else
    parsed_args = split_command_line(command);
#endif
    if (parsed_args.size() != 3 + 2 * profile.size() || parsed_args[1] != L"--play" || parsed_args[2] != L"--launcher-child")
        throw std::runtime_error("Launcher failed to build the complete Play command");
    std::vector<std::string> overrides;
    for (size_t i = 0; i < profile.size(); ++i)
    {
        const auto& field = profile[i];
        overrides.push_back(utf8(parsed_args[4 + 2 * i]));
        if (parsed_args[3 + 2 * i] != L"--set" ||
            overrides.back() != field.section + "." + field.key + "=" + field.value)
            throw std::runtime_error("Play command changed launcher field " + field.key);
    }
    const auto parsed = launch_settings(overrides);
    if (parsed.graphics.gameplay.ai_difficulty != 4) throw std::runtime_error("Launcher lost the selected AI difficulty");
    if (parsed.console_language != 7) throw std::runtime_error("Launcher lost the selected game language");
    if (!parsed.graphics.gameplay.speedometer_mph) throw std::runtime_error("Launcher lost the MPH speedometer setting");
    if (!parsed.graphics.gameplay.unlock_everything || !parsed.graphics.gameplay.unlimited_money ||
        parsed.graphics.gameplay.unlocked_season != "champion")
        throw std::runtime_error("Launcher lost the Career cheats");
    if (!parsed.graphics.gameplay.christmas_mode) throw std::runtime_error("Launcher lost Christmas mode");
    if (parsed.graphics.gameplay.race_extra_laps != 20) throw std::runtime_error("Launcher lost the extra race laps setting");
    if (parsed.graphics.gameplay.camera_fov != 85 || parsed.graphics.gameplay.camera_speed_fov != 15 ||
        std::abs(parsed.graphics.gameplay.camera_chase_distance - 3.0f) > 0.01f ||
        std::abs(parsed.graphics.gameplay.camera_chase_height - 1.2f) > 0.01f ||
        parsed.graphics.gameplay.camera_chase_stiffness != 10 ||
        parsed.graphics.gameplay.camera_look_to_apex != 15)
        throw std::runtime_error("Launcher lost the camera tuning settings");
    if (parsed.system_link_peer != "127.0.0.1:37681, 127.0.0.1:37682") throw std::runtime_error("Launcher lost the System Link peers");
    if (!parsed.graphics.gameplay.custom_paint_studio ||
        !parsed.graphics.gameplay.all_cars_buyable || !parsed.graphics.gameplay.randomize_car_prices ||
        parsed.graphics.gameplay.randomize_prize_cars != "any" ||
        parsed.graphics.gameplay.randomize_official_events != "tracks_laps" ||
        parsed.graphics.gameplay.randomize_career_rivals != "any_s" ||
        parsed.graphics.gameplay.random_starter_car != "any" ||
        parsed.graphics.gameplay.starting_cash != 49123 ||
        parsed.graphics.gameplay.career_grid_size != 16 ||
        parsed.graphics.gameplay.career_prize_multiplier != "3x" ||
        parsed.graphics.gameplay.randomizer_seed != "SEGA_2002")
        throw std::runtime_error("Launcher lost the career randomizer settings");
    for (const auto& field : profile)
    {
        if (field.section == "graphics" && (field.key == "vsync" || field.key == "race_frame_limit" || field.key == "window_mode") &&
            (field.restart || !field.live))
            throw std::runtime_error("Launcher prevents live edits to " + field.key);
    }
    // Look up the decoded bindings by their guest control. Distinct values catch swapped rows.
    for (size_t i = 0; i < parsed.graphics.wheel.axes.size(); ++i)
        if (parsed.graphics.wheel.axes[i].encode() != wheel_axes[i] + std::string("/control/1/-32768/32767"))
            throw std::runtime_error("Launcher axis mapping mismatch: " + std::string(wheel_axes[i]));
    for (size_t i = 0; i < parsed.graphics.wheel.buttons.size(); ++i)
        if (parsed.graphics.wheel.buttons[i].encode() != wheel_buttons[i] + std::string("/control/1/-32768/32767"))
            throw std::runtime_error("Launcher button mapping mismatch: " + std::string(wheel_buttons[i]));
    std::printf("Windows Play command passed all %zu launcher choices with non-default values.\n", profile.size());

    const auto saved_path = test_directory / "launcher.ini";
    std::ofstream(saved_path) << "[game]\nrealistic_car_physics = true\n[graphics]\ninferred_pbr_materials = false\nfxaa = true\ndynamic_reflections = false\nframe_generation = true\nframe_generation_multiplier = auto\n";
    save(saved_fields, saved_path);
    std::ifstream imported(saved_path);
    const auto stored = read_values(imported);
    if (stored.count("graphics.inferred_pbr_materials") || stored.count("graphics.fxaa") ||
        stored.count("graphics.dynamic_reflections") ||
        stored.at("graphics.pbr") != "true" ||
        stored.count("game.realistic_car_physics") || stored.at("graphics.frame_generation") != "4" || stored.count("graphics.frame_generation_multiplier"))
        throw std::runtime_error("Legacy settings migration failed");
    auto saved = load_pc_settings(saved_path, true, false);
    if (saved.online_name != "Panos" || saved.graphics.aspect_ratio != AspectRatio::wide_16_10 ||
        saved.graphics.gameplay.starting_cash != 9999 ||
        saved.graphics.mirror_resolution_multiplier != 8 || saved.graphics.race_frame_limit != 143 ||
        !saved.graphics.vsync || saved.graphics.window_mode != "borderless" ||
        saved.graphics.upscaler_mode != "ultra_performance" || !saved.graphics.frame_generation || saved.graphics.frame_generation_multiplier != 4 ||
        saved.graphics.gameplay.race_extra_laps != 5 || saved.graphics.fxaa ||
        !saved.graphics.dynamic_reflections ||
        saved.graphics.gameplay.camera_fov != 72 || saved.graphics.gameplay.camera_speed_fov != 8 ||
        std::abs(saved.graphics.gameplay.camera_chase_distance - 1.25f) > 0.01f ||
        std::abs(saved.graphics.gameplay.camera_chase_height - 0.4f) > 0.01f ||
        saved.graphics.gameplay.camera_chase_stiffness != 6 ||
        saved.graphics.gameplay.camera_look_to_apex != 9)
        throw std::runtime_error("Launcher persistence failed");
    for (const auto& field : profile)
    {
        if (field.key == "fxaa")
            throw std::runtime_error("Retired FXAA option remains in launcher");
        if (field.key == "upscaler" &&
            field.choices != std::vector<std::string>{"auto", "off", "dlss", "fsr", "xess"})
            throw std::runtime_error("Unexpected upscaler choices in launcher");
    }
    if (launch_settings({"game.starting_cash=0"}).graphics.gameplay.starting_cash != 0 ||
        launch_settings({"game.starting_cash=9999999"}).graphics.gameplay.starting_cash != 9999999)
        throw std::runtime_error("Starting cash limits failed");
    const auto automatic = launch_settings({"graphics.backend=auto", "graphics.upscaler=auto", "graphics.resolution_multiplier=auto"});
    if (automatic.graphics.backend != "auto" || automatic.graphics.upscaler != "auto" ||
        automatic.graphics.resolution_multiplier != 0 ||
#ifdef _WIN32
        std::string(automatic.graphics.driver()) != "direct3d12" ||
#else
        std::string(automatic.graphics.driver()) != "vulkan" ||
#endif
        std::string(GraphicsSettings::automatic_upscaler(0x10de)) != "dlss" ||
        std::string(GraphicsSettings::automatic_upscaler(0x8086)) != "xess" ||
        std::string(GraphicsSettings::automatic_upscaler(0x1002)) != "fsr" ||
        GraphicsSettings::automatic_scale(1080, 8192) != 2 ||
        GraphicsSettings::automatic_scale(1440, 8192) != 3 ||
        GraphicsSettings::automatic_scale(2160, 4096) != 2)
        throw std::runtime_error("Automatic display defaults failed");
    const auto old_toggle = launch_settings({"graphics.frame_generation=true"});
    if (!old_toggle.graphics.frame_generation || old_toggle.graphics.frame_generation_multiplier != 0)
        throw std::runtime_error("The old frame generation toggle did not become automatic");
    const auto occlusion = launch_settings({"graphics.shadows=false", "graphics.gtao=true"});
    if (!occlusion.graphics.gtao || occlusion.graphics.shadows)
        throw std::runtime_error("Shadows and ambient occlusion must remain independent");
    const auto merged = launch_settings({"graphics.pbr=false", "graphics.screen_space_lighting=false", "graphics.path_traced_gi=false", "graphics.ssr=false", "graphics.gran_turismo_7_tonemapping=false"});
    if (merged.graphics.track_lighting || merged.graphics.headlight_illumination ||
        merged.graphics.gtao || merged.graphics.path_traced_gi ||
        !merged.graphics.dynamic_reflections || merged.graphics.auto_exposure || merged.graphics.fxaa)
        throw std::runtime_error("Merged graphics toggles did not propagate");
    const auto rtgi_mutex = launch_settings({"graphics.backend=auto", "graphics.path_traced_gi=true", "graphics.ssr=true", "graphics.screen_space_lighting=true"});
    if (!rtgi_mutex.graphics.path_traced_gi || rtgi_mutex.graphics.ssr ||
        !rtgi_mutex.graphics.gtao ||
        !rtgi_mutex.graphics.dynamic_reflections)
        throw std::runtime_error("Aether GI must disable SSR and preserve ambient occlusion");
    imported.close();
    std::ifstream baseline(saved_path, std::ios::binary);
    const std::string valid_text{std::istreambuf_iterator<char>(baseline), std::istreambuf_iterator<char>()};
    baseline.close();
    saved_fields.front().value = "invalid\nvalue";
    bool failed_save = false;
    try
    {
        save(saved_fields, saved_path);
    }
    catch (...)
    {
        failed_save = true;
    }
    std::ifstream saved_file(saved_path, std::ios::binary);
    const std::string retained{std::istreambuf_iterator<char>(saved_file),
                               std::istreambuf_iterator<char>()};
    saved_file.close();
    if (!failed_save || retained != valid_text)
        throw std::runtime_error("Failed edits changed saved launcher choices");
    auto settings = launch_settings({"files.iso=disc with spaces.iso", "graphics.backend=vulkan", "graphics.window_mode=fullscreen",
                                     "graphics.resolution_multiplier=5", "graphics.mirror_resolution_multiplier=4", "game.aspect_ratio=2",
                                     "game.skip_intro=false"});
    if (settings.graphics.backend != "vulkan" || settings.graphics.window_mode != "fullscreen" ||
        settings.graphics.resolution_multiplier != 5 ||
        settings.graphics.mirror_resolution_multiplier != 4 ||
        settings.graphics.aspect_ratio != AspectRatio::ultrawide_21_9 || settings.skip_intro ||
        settings.iso != (package() / "disc with spaces.iso").lexically_normal())
        throw std::runtime_error("Launch settings round-trip failed");
    for (const auto& options :
         std::vector<std::vector<std::string>>{{"graphics.backend=wrong"},
                                               {"graphics.window_mode=exclusive"},
                                               {"graphics.window_mode=borderless", "graphics.window_mode=fullscreen"},
                                               {"game.skip_intro=yes"},
                                               {"game.aspect_ratio=4"},
                                               {"graphics.race_frame_limit=29"},
                                               {"graphics.race_frame_limit=1001"},
                                               {"graphics.race_frame_limit=-1"},
                                               {"graphics.race_frame_limit=144hz"},
                                               {"graphics.race_frame_limit=60.5"},
                                               {"graphics.vsync=yes"},
                                               {"graphics.resolution_multiplier=0"},
                                               {"graphics.resolution_multiplier=13"},
                                               {"graphics.resolution_multiplier=2.5"},
                                               {"graphics.mirror_resolution_multiplier=0"},
                                               {"graphics.mirror_resolution_multiplier=3"},
                                               {"graphics.mirror_resolution_multiplier=16"},
                                               {"graphics.mirror_resolution_multiplier=2junk"},
                                               {"graphics.mirror_resolution_multiplier=2", "graphics.mirror_resolution_multiplier=4"},
                                               {"files.iso=a\nb"},
                                               {"unknown.key=1"},
                                               {"game.race_extra_laps=-1"},
                                               {"game.race_extra_laps=21"},
                                               {"game.race_extra_laps=3.5"},
                                               {"game.race_extra_laps=2laps"},
                                               {"game.race_extra_laps=2", "game.race_extra_laps=3"},
                                               {"game.unlocked_season=invalid"},
                                               {"game.unlock_everything=maybe"},
                                               {"game.unlimited_money=1"},
                                               {"game.randomize_prize_cars=invalid"},
                                               {"game.randomize_official_events=invalid"},
                                               {"game.randomize_career_rivals=invalid"},
                                               {"game.random_starter_car=invalid"},
                                               {"game.starting_cash="},
                                               {"game.starting_cash=-1"},
                                               {"game.starting_cash=1.5"},
                                               {"game.starting_cash=12abc"},
                                               {"game.starting_cash=10000000"},
                                               {"game.career_grid_size=7"},
                                               {"game.career_grid_size=20"},
                                               {"game.career_prize_multiplier=4x"},
                                               {"game.career_prize_multiplier=invalid"},
                                               {"game.randomizer_seed=bad!seed"},
                                               {"game.randomizer_seed=this_seed_is_way_too_long"},
                                               {"game.skip_intro=true", "game.skip_intro=false"}})
    {
        bool rejected = false;
        try
        {
            launch_settings(options);
        }
        catch (...)
        {
            rejected = true;
        }
        if (!rejected)
            throw std::runtime_error("Invalid launch setting accepted");
    }
    if (quote(L"C:\\folder with spaces\\") != L"\"C:\\folder with spaces\\\\\"")
        throw std::runtime_error("Windows argument quoting failed");
    const auto cfg = configuration();
    for (const auto& field : profile)
    {
        if (field.kind != Kind::binding) continue;
        const auto cmd = cfg.binding_command(field, profile);
        if (cmd.find(L"--wheel-setup --control ") == std::wstring::npos ||
            cmd.find(wide(field.key)) == std::wstring::npos)
            throw std::runtime_error("Binding command failed for " + field.key);
        const auto label = cfg.binding_text(field);
        if (label.empty() || label == L"Unassigned")
            throw std::runtime_error("Binding display label failed for " + field.key);
    }
    std::puts("Launcher verification passed: every default parsed, CLI overrides, relative disc "
              "paths, validation, wheel binding chips and Windows quoting.");
    return 0;
}

int clear_release_assets()
{
    const auto root = cache_directory();
    check_cache_tree(root);
    std::filesystem::remove_all(root);
    std::puts("Removed the game cache.");
    return 0;
}
} // namespace sgt::host
