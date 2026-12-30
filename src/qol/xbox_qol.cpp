#include "qol/xbox_qol.h"
#include "qol/factory_paints.h"
#include "qol/paint_studio.h"
#include "input/game_input.h"
#include "app/graphics_settings.h"
#include "app/package_paths.h"
#include "render/ui_layout.h"
#include "render/ui_text.h"
#include "xbox/career_state.h"
#include "xbox/memory.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <numeric>
#include <ostream>
#include <random>
#include <sstream>
#include <string_view>
#ifdef _WIN32
#include <windows.h>
#endif

namespace host = sgt::host;
namespace fs = std::filesystem;

namespace
{
constexpr float k_tau = 6.28318530718f;
constexpr float k_idle_threshold_s = 10.f;
constexpr float k_idle_fade_out_s = 1.2f;
constexpr float k_idle_fade_in_s = 0.25f;
constexpr float k_turntable_rad_per_s = k_tau / 60.f;
constexpr float k_manual_rotate_rad_per_s = 1.35f;
constexpr float k_zoom_speed_per_s = 0.75f;
constexpr float k_zoom_min = 0.76f;
constexpr float k_zoom_max = 1.48f;
constexpr uint64_t k_active_window_ms = 500;
constexpr uint64_t k_turntable_window_ms = 3000;

bool report_has_activity(const std::array<uint8_t, 18>& r)
{
    if (r[0] != 0) return true;
    for (unsigned i = 2; i < 10; ++i)
        if (r[i] > 32) return true;
    for (unsigned i = 0; i < 4; ++i)
    {
        int16_t axis = 0;
        std::memcpy(&axis, r.data() + 10 + i * 2, 2);
        if (std::abs(int(axis)) > 7000) return true;
    }
    return false;
}

bool report_has_wake_button(const std::array<uint8_t, 18>& r)
{
    if (r[0] != 0) return true;
    for (unsigned i = 2; i < 8; ++i)
        if (r[i] > 32) return true;
    return false;
}

float smoothstep(float t)
{
    t = std::clamp(t, 0.f, 1.f);
    return t * t * (3.f - 2.f * t);
}

int16_t read_axis(const std::array<uint8_t, 18>& r, unsigned idx)
{
    int16_t v = 0;
    std::memcpy(&v, r.data() + 10 + idx * 2, 2);
    return v;
}
}

void XboxQol::Preferences::load()
{
    if (loaded) return;
    loaded = true;
    file = host::cache_directory() / "userdata" / "quality-of-life.ini";
    std::ifstream in(file);
    if (!in) return;
    std::string header;
    if (!std::getline(in, header) || header != "SGTQOL1") return;
    std::string line;
    while (std::getline(in, line))
    {
        if (line.empty()) continue;
        std::istringstream ss(line);
        std::string key;
        ss >> key;
        if (key == "brand")
        {
            uint32_t v = 0;
            if (ss >> v) shop_brand = v;
        }
        else if (key == "garage")
        {
            uint32_t v = 0;
            if (ss >> v) garage_menu = v;
        }
        else if (key == "shop")
        {
            uint32_t maker = 0, model = 0, paint = 0;
            if (ss >> maker >> model >> paint)
                shop_cars[maker] = {uint16_t(model), uint8_t(paint)};
        }
        else if (key == "favourite")
        {
            uint32_t model = 0;
            if (ss >> model && model < 0xffff)
                favourites.insert(uint16_t(model));
        }
        else if (key == "recent")
        {
            uint32_t model = 0;
            if (ss >> model && model < 0xffff &&
                std::find(recent.begin(), recent.end(), uint16_t(model)) == recent.end())
                recent.push_back(uint16_t(model));
        }
    }
}

void XboxQol::Preferences::save() const
{
    if (file.empty()) return;
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    const fs::path temp = file.wstring() + L".writing";
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) return;
    out << "SGTQOL1\n";
    out << "brand " << shop_brand << "\n";
    out << "garage " << garage_menu << "\n";
    for (const auto& [maker, choice] : shop_cars)
        out << "shop " << maker << " " << choice.model << " " << unsigned(choice.paint) << "\n";
    for (uint16_t model : favourites)
        out << "favourite " << model << "\n";
    for (uint16_t model : recent)
        out << "recent " << model << "\n";
    out.close();
    if (!out) return;
#ifdef _WIN32
    MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
#else
    fs::rename(temp, file, ec);
#endif
}

bool XboxQol::Preferences::is_favourite(uint16_t model) const
{
    return favourites.find(model) != favourites.end();
}

bool XboxQol::Preferences::toggle_favourite(uint16_t model)
{
    auto it = favourites.find(model);
    if (it != favourites.end())
    {
        favourites.erase(it);
        save();
        return false;
    }
    favourites.insert(model);
    save();
    return true;
}

void XboxQol::Preferences::mark_recent(uint16_t model)
{
    if (model >= 0xffff) return;
    recent.erase(std::remove(recent.begin(), recent.end(), model), recent.end());
    recent.insert(recent.begin(), model);
    if (recent.size() > 64) recent.resize(64);
    save();
}

unsigned XboxQol::Preferences::recent_rank(uint16_t model) const
{
    const auto it = std::find(recent.begin(), recent.end(), model);
    return it == recent.end() ? 0xffffu : unsigned(it - recent.begin());
}

XboxQol::XboxQol(SDL_Renderer* renderer, bool automated)
    : renderer(renderer), automated(automated)
{
    model_makers.fill(0xff);
    // The headless Career verifier runs without SDL or a player profile.
    if (renderer)
    {
        prefs.load();
        last_activity_ms = SDL_GetTicks();
        last_sample_ms = last_activity_ms;
        settings.custom_single_race_opponents = host::renderer_qol(renderer, "custom_single_race_opponents");
        settings.enable_online_prize_cars = host::renderer_enable_online_prize_cars(renderer);
        settings.enable_online_upgrade_parts = host::renderer_enable_online_upgrade_parts(renderer);
        settings.unrestricted_upgrades = host::renderer_unrestricted_upgrades(renderer);
        settings.remove_speed_limit = host::renderer_remove_speed_limit(renderer);
        settings.disable_parts_degradation = host::renderer_disable_parts_degradation(renderer);
        speed_limit_requested.store(settings.remove_speed_limit, std::memory_order_relaxed);
        settings.custom_paint_studio = host::renderer_custom_paint_studio(renderer);
        settings.randomize_car_prices = host::renderer_randomize_car_prices(renderer);
        settings.randomize_prize_cars = host::renderer_randomize_prize_cars(renderer);
        settings.randomize_official_events = host::renderer_randomize_official_events(renderer);
        settings.enable_unused_cars = host::renderer_enable_unused_cars(renderer);
        settings.randomize_career_rivals = host::renderer_randomize_career_rivals(renderer);
        settings.random_starter_car = host::renderer_random_starter_car(renderer);
        settings.starting_cash = host::renderer_starting_cash(renderer);
        settings.career_grid_size = host::renderer_career_grid_size(renderer);
        settings.career_prize_multiplier = host::renderer_career_prize_multiplier(renderer);
        settings.randomizer_seed = host::renderer_randomizer_seed(renderer);
    }
}

void XboxQol::sample_host(const std::array<uint8_t, 18>& port0_report, bool window_focused)
{
    std::lock_guard guard(lock);
    const uint64_t now = SDL_GetTicks();
    const float dt = last_sample_ms ? std::clamp(float(now - last_sample_ms) / 1000.f, 0.f, 0.1f) : 0.f;
    last_sample_ms = now;
    focused = window_focused;
    prev_report = raw_report;
    raw_report = port0_report;

    if (renderer)
    {
        settings.hide_idle_ui = host::renderer_hide_car_scene_ui_on_idle(renderer);
        settings.showroom_inspect = host::renderer_qol(renderer, "showroom_inspection_controls");
        settings.car_shop_turntable = host::renderer_car_shop_turntable(renderer);
        settings.shop_comparison = host::renderer_qol(renderer, "shop_car_comparison");
        settings.goods_360 = host::renderer_goods_preview_360_rotation(renderer);
        settings.garage_sort = host::renderer_qol(renderer, "garage_sorting_favourites");
        settings.show_exit_to_desktop = host::renderer_qol(renderer, "show_exit_to_desktop");
        settings.remember_menus = host::renderer_qol(renderer, "remember_menu_selections");
        settings.custom_single_race_opponents = host::renderer_qol(renderer, "custom_single_race_opponents");
        settings.enable_online_prize_cars = host::renderer_enable_online_prize_cars(renderer);
        settings.enable_online_upgrade_parts = host::renderer_enable_online_upgrade_parts(renderer);
        settings.unrestricted_upgrades = host::renderer_unrestricted_upgrades(renderer);
        settings.remove_speed_limit = host::renderer_remove_speed_limit(renderer);
        settings.disable_parts_degradation = host::renderer_disable_parts_degradation(renderer);
        speed_limit_requested.store(settings.remove_speed_limit, std::memory_order_relaxed);
        settings.custom_paint_studio = host::renderer_custom_paint_studio(renderer);
        settings.randomize_car_prices = host::renderer_randomize_car_prices(renderer);
        settings.randomize_prize_cars = host::renderer_randomize_prize_cars(renderer);
        settings.randomize_official_events = host::renderer_randomize_official_events(renderer);
        settings.enable_unused_cars = host::renderer_enable_unused_cars(renderer);
        settings.randomize_career_rivals = host::renderer_randomize_career_rivals(renderer);
        settings.random_starter_car = host::renderer_random_starter_car(renderer);
        settings.starting_cash = host::renderer_starting_cash(renderer);
        settings.career_grid_size = host::renderer_career_grid_size(renderer);
        settings.career_prize_multiplier = host::renderer_career_prize_multiplier(renderer);
        settings.randomizer_seed = host::renderer_randomizer_seed(renderer);
        if (paint_studio)
        {
            paint_studio->set_enabled(settings.custom_paint_studio);
        }
    }

    const bool active_input = report_has_activity(port0_report);
    const bool wake_btn = report_has_wake_button(port0_report);
    if (active_input || (paint_studio && paint_studio->is_open())) last_activity_ms = now;

    // 1. Car-scene Idle UI fade (Main Menu, Career Garage, My Garage, New Car Shop, Dealer Sell).
    const bool idle_screen = !automated && !confirm_exit && settings.hide_idle_ui && focused &&
                             idle_eligible_ms && (now - idle_eligible_ms <= k_active_window_ms);
    if (!idle_screen)
    {
        idle_alpha = 1.f;
        idle_wake_latch = false;
        idle_was_active = false;
        last_activity_ms = now;
    }
    else
    {
        if (!idle_was_active)
        {
            idle_was_active = true;
            last_activity_ms = now;
        }
        const float idle_s = float(now - last_activity_ms) / 1000.f;
        if (idle_s >= k_idle_threshold_s)
        {
            const float target = 1.f - smoothstep((idle_s - k_idle_threshold_s) / k_idle_fade_out_s);
            idle_alpha = (std::min)(idle_alpha, target);
        }
        else
        {
            if (idle_alpha < 0.99f)
            {
                if (active_input) idle_wake_latch = true;
                idle_alpha = (std::min)(1.f, idle_alpha + dt / k_idle_fade_in_s);
            }
        }
        if (idle_wake_latch && !active_input && idle_alpha >= 0.99f)
            idle_wake_latch = false;
    }

    // 2. Showroom inspection / turntable controls (circular turntable showroom scenes only;
    // My Garage stays on its native fixed interior cameras so it never clips through garage walls).
    const bool in_showroom = showroom_active_ms && (now - showroom_active_ms <= k_turntable_window_ms);
    const bool in_showroom_room = showroom_room_ms && (now - showroom_room_ms <= k_turntable_window_ms);
    const bool in_turntable_scene = in_showroom || in_showroom_room;
    const bool in_sell = sell_active_ms && (now - sell_active_ms <= k_active_window_ms);
    const bool in_change_car = change_car_active_ms && (now - change_car_active_ms <= k_active_window_ms);
    const bool in_showroom_controls =
        !in_sell &&
        ((showroom_controls_ms && (now - showroom_controls_ms <= k_active_window_ms)) ||
         (in_showroom_room && !in_showroom));
    const bool in_sell_turntable = in_sell && in_showroom_room;
    const bool inspect_active =
        in_turntable_scene && (settings.showroom_inspect || settings.car_shop_turntable);

    const bool x_down = port0_report[4] > 32;
    const bool y_down = port0_report[5] > 32;
    const bool lb_down = port0_report[7] > 32;
    const bool rb_down = port0_report[6] > 32;

    if (!inspect_active)
    {
        showroom_ui_hidden = false;
        showroom_wake_latch = false;
        turntable_world_active = false;
        turntable_world_yaw = 0.f;
    }
    else
    {
        const bool interactive_controls = settings.showroom_inspect && (in_showroom_controls || in_sell_turntable);
        if (interactive_controls)
        {
            if (x_down && !prev_x_down)
                turntable_paused = !turntable_paused;

            if (in_showroom_controls)
            {
                const int16_t lsx = read_axis(port0_report, 0);
                const int16_t lsy = read_axis(port0_report, 1);
                const bool lstick_active = std::abs(int(lsx)) > 7000 || std::abs(int(lsy)) > 7000;
                if (y_down && !prev_y_down)
                {
                    showroom_ui_hidden = !showroom_ui_hidden;
                    if (!showroom_ui_hidden) showroom_wake_latch = true;
                }
                else if (showroom_ui_hidden &&
                         (port0_report[0] || port0_report[2] > 32 || port0_report[3] > 32 || lstick_active))
                {
                    showroom_ui_hidden = false;
                    showroom_wake_latch = true;
                }
            }
            else
            {
                showroom_ui_hidden = false;
            }
            if (showroom_wake_latch && !wake_btn && !active_input)
                showroom_wake_latch = false;

            // Rotation: Right Stick X (always) + LB/RB where garage sort does not claim LB/RB.
            float rot_input = 0.f;
            const float rsx = float(read_axis(port0_report, 2)) / 32767.f;
            if (std::abs(rsx) > 0.18f) rot_input += (rsx - std::copysign(0.18f, rsx)) / 0.82f;
            const bool sort_claims_shoulders = in_sell && settings.garage_sort;
            if (!sort_claims_shoulders)
            {
                if (lb_down) rot_input -= 1.f;
                if (rb_down) rot_input += 1.f;
            }
            if (std::abs(rot_input) > 0.01f)
            {
                const float delta = rot_input * k_manual_rotate_rad_per_s * dt;
                turntable_phase = std::remainder(turntable_phase + delta, k_tau);
            }
            else if (!turntable_paused)
            {
                turntable_phase = std::remainder(turntable_phase + k_turntable_rad_per_s * dt, k_tau);
            }

            // Zoom: LT zooms out, RT zooms in.
            const float lt = float(port0_report[8]) / 255.f;
            const float rt = float(port0_report[9]) / 255.f;
            const float zoom_delta = (lt > 0.12f ? lt : 0.f) - (rt > 0.12f ? rt : 0.f);
            if (std::abs(zoom_delta) > 0.01f)
                showroom_zoom = std::clamp(showroom_zoom + zoom_delta * k_zoom_speed_per_s * dt, k_zoom_min, k_zoom_max);
        }
        else if (in_turntable_scene && (settings.car_shop_turntable || settings.showroom_inspect))
        {
            // Keep turntable rotating smoothly behind confirmation/info dialogs (or when inspect is off).
            showroom_ui_hidden = false;
            if (!turntable_paused || !settings.showroom_inspect)
                turntable_phase = std::remainder(turntable_phase + k_turntable_rad_per_s * dt, k_tau);
            if (!settings.showroom_inspect)
                showroom_zoom = 1.f;
        }
    }

    // 3. Queue rising edges for garage sort & favourite (consumed race-free on guest thread).
    if ((in_change_car || in_sell) && settings.garage_sort)
    {
        if (lb_down && !prev_lb_down) --pending_sort_delta;
        if (rb_down && !prev_rb_down) ++pending_sort_delta;
        if (y_down && !prev_y_down) pending_toggle_fav = true;
    }
    else
    {
        pending_sort_delta = 0;
        pending_toggle_fav = false;
    }

    prev_x_down = x_down;
    prev_y_down = y_down;
    prev_lb_down = lb_down;
    prev_rb_down = rb_down;

    refresh_overlay_locked(now);
}

void XboxQol::mask_guest_input(unsigned port, std::array<uint8_t, 18>& report)
{
    if (port != 0) return;
    std::lock_guard guard(lock);
    const uint64_t now = SDL_GetTicks();

    // Swallow inputs that wake hidden/idle UI so they never trigger confirm/buy/back or move cursors.
    if (idle_alpha < 0.99f || idle_wake_latch || showroom_ui_hidden || showroom_wake_latch)
    {
        report[0] = 0;
        for (unsigned i = 2; i < 18; ++i)
            report[i] = 0;
        return;
    }

    const bool in_showroom = showroom_active_ms && (now - showroom_active_ms <= k_active_window_ms);
    const bool in_showroom_room = showroom_room_ms && (now - showroom_room_ms <= k_active_window_ms);
    const bool in_sell = sell_active_ms && (now - sell_active_ms <= k_active_window_ms);
    const bool in_change_car = change_car_active_ms && (now - change_car_active_ms <= k_active_window_ms);
    const bool in_showroom_controls =
        !in_sell &&
        ((showroom_controls_ms && (now - showroom_controls_ms <= k_active_window_ms)) ||
         (in_showroom_room && !in_showroom));
    const bool in_sell_turntable = in_sell && in_showroom_room;

    if (in_showroom_controls && settings.showroom_inspect)
    {
        report[4] = 0; // X (pause turntable)
        report[5] = 0; // Y (hide UI)
        report[6] = 0; // RB (rotate)
        report[7] = 0; // LB (rotate)
        report[8] = 0; // LT (zoom out — prevents opening original detail sheet at 0x4e4e7)
        report[9] = 0; // RT (zoom in)
    }

    if ((in_change_car || in_sell) && settings.garage_sort)
    {
        report[5] = 0; // Y (toggle favourite)
        report[6] = 0; // RB (cycle sort mode)
        report[7] = 0; // LB (cycle sort mode)
    }

    if (in_sell_turntable && settings.showroom_inspect)
    {
        report[4] = 0; // X (pause turntable)
        report[8] = 0; // LT (zoom out)
        report[9] = 0; // RT (zoom in)
        if (!settings.garage_sort)
        {
            report[6] = 0; // RB (rotate)
            report[7] = 0; // LB (rotate)
        }
    }
}

bool XboxQol::confirming_exit() const
{
    std::lock_guard guard(lock);
    return confirm_exit;
}

// Both menus leave Y free. Keep their original indexed choices and Paint Studio's X intact.
void XboxQol::update_exit(Cpu& c, ExitMenu menu)
{
    std::lock_guard guard(lock);
    const auto port = c.rd32(0x5240e0);
    if (port >= 4 || c.rd32(0x62ed70) || (paint_studio && paint_studio->is_open()))
        menu = ExitMenu::hidden;
    if (menu != exit_menu)
        confirm_exit = false;
    exit_menu = menu;
    if (menu == ExitMenu::hidden) return;

    // 0x176660 reads the mapped player's new presses. Consume the confirm
    // and back edges so 0x98cf0 and 0x98d50 cannot also change menus.
    const uint32_t address = 0x62ed50 + 4 * port;
    const auto pressed = c.rd32(address);
    constexpr uint32_t y = 0x10, back = 0x802, accept = 0x401;
    if (!settings.show_exit_to_desktop)
    {
        // Closing the prompt via the launcher must not also select a menu item.
        if (confirm_exit) c.wr32(address, pressed & ~(accept | back));
        confirm_exit = false;
        exit_menu = ExitMenu::hidden;
        return;
    }
    if (!confirm_exit && !(pressed & y)) return;

    c.wr32(address, pressed & ~(accept | back));
    if (pressed & back)
        confirm_exit = false;
    else if (pressed & y)
        confirm_exit = !confirm_exit;
    else if (pressed & accept)
        exit_to_desktop = true;
}

void XboxQol::draw_exit() const
{
    ExitMenu menu;
    bool confirming;
    float alpha;
    {
        std::lock_guard guard(lock);
        if (exit_menu == ExitMenu::hidden || overlay.ui_alpha <= 0.01f) return;
        menu = exit_menu;
        confirming = confirm_exit;
        alpha = overlay.ui_alpha;
    }

    const auto button = [&](float x, float y, unsigned bit, const char16_t* key, const char16_t* text, float anchor)
    {
        const auto style = host::controller_prompt_style(renderer);
        if (style == host::PromptStyle::keyboard)
        {
            const SDL_FRect cap{x, y, 18.f, 18.f};
            SDL_SetRenderDrawColor(renderer, 255, 190, 53, Uint8(alpha * 255));
            host::render_ui_fill(renderer, &cap, anchor);
            const float width = host::modern_text_width(renderer, key, 13.f);
            host::modern_text(renderer, key, x + (18.f - width) / 2.f, y, 13.f, 0x14191f, alpha, anchor);
        }
        else
        {
            host::draw_controller_icon(renderer, {x - 1.f, y - 1.f, 20.f, 20.f}, bit, alpha, anchor, style);
        }
        host::modern_text(renderer, text, x + 25.f, y, 13.f, 0xffffff, alpha, anchor);
    };

    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    if (!confirming)
    {
        // The original Career EXIT row goes back to mode selection. Keep the
        // desktop action separate, above the menu and opposite Paint Studio.
        host::modern_panel(renderer, {12, 3, 156, 26}, false, alpha, 0);
        button(18, 7, 16, u"I", u"EXIT TO DESKTOP", 0);
        return;
    }

    SDL_SetRenderDrawColor(renderer, 0, 0, 0, Uint8(alpha * 145));
    SDL_RenderFillRect(renderer, nullptr);
    host::modern_panel(renderer, {176, 181, 288, 118}, false, alpha);
    host::modern_text(renderer, u"Exit to desktop?", 194, 194, 19, 0xffffff, alpha);
    const auto message = menu == ExitMenu::career ? u"Unsaved career progress will be lost." : u"The game and launcher will close.";
    host::modern_text(renderer, message, 194, 225, 13, 0xdbe5ee, alpha);
    button(194, 263, 1, u"J", u"Exit", 320);
    button(320, 263, 2, u"K", u"Cancel", 320);
}

void XboxQol::set_action_prompt(const char* action_tag, bool active, uint64_t now_ms)
{
    std::lock_guard guard(lock);
    if (std::strcmp(action_tag, "unused_cars") == 0)
        unused_prompt_ms = active ? now_ms : 0;
    else if (std::strcmp(action_tag, "quick_retry") == 0)
        retry_prompt_ms = active ? now_ms : 0;
    refresh_overlay_locked(now_ms);
}

float XboxQol::ui_alpha() const
{
    std::lock_guard guard(lock);
    return overlay.ui_alpha;
}

XboxQolOverlay XboxQol::overlay_snapshot() const
{
    std::lock_guard guard(lock);
    return overlay;
}

void XboxQol::refresh_overlay_locked(uint64_t now)
{
    const bool in_showroom = showroom_active_ms && (now - showroom_active_ms <= k_active_window_ms);
    const bool in_showroom_room = showroom_room_ms && (now - showroom_room_ms <= k_active_window_ms);
    const bool in_sell = sell_active_ms && (now - sell_active_ms <= k_active_window_ms);
    const bool in_change_car = change_car_active_ms && (now - change_car_active_ms <= k_active_window_ms);
    const bool in_showroom_controls =
        !in_sell &&
        ((showroom_controls_ms && (now - showroom_controls_ms <= k_active_window_ms)) ||
         (in_showroom_room && !in_showroom));
    const bool in_sell_turntable = in_sell && in_showroom_room;
    const bool in_unused_prompt = unused_prompt_ms && (now - unused_prompt_ms <= k_active_window_ms);
    const bool in_retry_prompt = retry_prompt_ms && (now - retry_prompt_ms <= k_active_window_ms);

    const float manual_alpha = (in_showroom_controls && showroom_ui_hidden) ? 0.f : 1.f;
    overlay.ui_alpha = (std::min)(idle_alpha, manual_alpha);

    if (!in_showroom || !settings.shop_comparison || overlay.ui_alpha <= 0.01f)
        overlay.comparison.visible = false;

    const bool in_parts_preview = parts_preview_ms && (now - parts_preview_ms <= 200u);
    if (!in_parts_preview || overlay.ui_alpha <= 0.01f || (paint_studio && paint_studio->is_open()))
    {
        overlay.parts_preview.visible = false;
    }

    const bool in_shop_paint = shop_paint_ms && (now - shop_paint_ms <= 200u);
    const bool enhanced_paints = !renderer || host::renderer_factory_paints(renderer);
    if (!in_shop_paint || !enhanced_paints || overlay.ui_alpha <= 0.01f || (paint_studio && paint_studio->is_open()))
    {
        overlay.shop_paint.visible = false;
    }

    if (!in_change_car && !in_sell)
    {
        overlay.garage_bar.clear();
        overlay.garage_favourite = false;
    }

    overlay.hint.clear();
    if (overlay.ui_alpha <= 0.01f) return;
    if (paint_studio && paint_studio->is_open())
    {
        overlay.garage_bar.clear();
        overlay.garage_favourite = false;
        overlay.comparison.visible = false;
        return;
    }

    const auto labels = host::controller_labels(host::controller_prompt_style(renderer));
    const std::string btn_x = labels.west;
    const std::string btn_y = labels.north;
    const std::string btn_lbrb = std::string(labels.left_shoulder) + "/" + labels.right_shoulder;
    const std::string btn_ltrt = std::string(labels.left_trigger) + "/" + labels.right_trigger;

    if (confirm_exit) return;
    if (in_showroom_controls && settings.showroom_inspect)
    {
        overlay.hint = "[" + btn_x + "] " + (turntable_paused ? "Resume" : "Pause") +
                       "   [" + btn_y + "] Hide UI   [" + btn_lbrb + "] Rotate   [" + btn_ltrt + "] Zoom";
    }
    else if (in_sell && (settings.garage_sort || (in_sell_turntable && settings.showroom_inspect)))
    {
        std::string h;
        if (settings.garage_sort)
            h += "[" + btn_lbrb + "] Sort   [" + btn_y + "] Favourite";
        if (in_sell_turntable && settings.showroom_inspect)
        {
            if (!h.empty()) h += "   ";
            h += "[" + btn_x + "] " + (turntable_paused ? "Resume" : "Pause");
            if (!settings.garage_sort) h += "   [" + btn_lbrb + "] Rotate";
            h += "   [" + btn_ltrt + "] Zoom";
        }
        overlay.hint = std::move(h);
    }
    else if (in_change_car && settings.garage_sort)
    {
        overlay.hint = "[" + btn_lbrb + "] Sort   [" + btn_y + "] Favourite";
    }
    else if (in_unused_prompt)
    {
        overlay.hint = "[" + btn_x + "] Unreleased & unfinished";
    }
    else if (in_retry_prompt)
    {
        overlay.hint = "[" + btn_x + "] Quick retry";
    }
    else if (quick_garage_prompt_ms && now - quick_garage_prompt_ms <= k_active_window_ms)
    {
        overlay.hint = "[" + btn_y + "] Garage";
    }

    if (paint_studio && settings.custom_paint_studio && !in_showroom_controls && !in_sell)
    {
        const std::string paint_hint = paint_studio->garage_hint();
        if (!paint_hint.empty())
        {
            if (!overlay.hint.empty())
            {
                overlay.hint += "   ";
            }
            overlay.hint += paint_hint;
        }
    }
}


void XboxQol::observe(Cpu& c, uint32_t custom_brand_slot, uint32_t opel_showroom, uint32_t unused_showroom, std::ostream& log)
{
    const uint64_t now = renderer ? SDL_GetTicks() : 0;

    if (c.eip == 0x71b40) // Main menu accepts input only in phase 5.
    {
        update_exit(c, c.rd32(c.r[1] + 0x10) == 5 ? ExitMenu::main : ExitMenu::hidden);
        return;
    }

    // 1. Goods 360-degree continuous preview rotation.
    if (c.eip == 0x97ca0)
    {
        goods_deferred_material_count = 0;
        const uint32_t obj = c.r[1];
        const uint32_t item = c.rd32(obj + 0x14u);
        const float hz = float((std::max)(1u, c.rd32(0x4e4320)));
        if (item != last_goods_item)
        {
            last_goods_item = item;
            goods_degrees = 0.f;
        }
        else
        {
            goods_degrees = std::fmod(goods_degrees + 360.f / (6.f * hz), 360.f);
        }
        last_goods_ms = now;
        return;
    }
    if (c.eip == 0x9852b)
    {
        bool enabled = false;
        {
            std::lock_guard guard(lock);
            enabled = settings.goods_360;
        }
        if (enabled)
        {
            const float scale = c.rdf32(0x29ac4c) * c.rdf32(0x29ac5c);
            if (std::abs(scale) > 0.001f)
                c.st(0) = double(goods_degrees / scale);
        }
        return;
    }
    if (c.eip == 0x97fc0)
    {
        bool enabled = false;
        {
            std::lock_guard guard(lock);
            enabled = settings.goods_360;
        }
        if (enabled)
        {
            const uint32_t flags = c.rd32(0x5ee23cu);
            goods_cull_saved_flags = flags;
            goods_cull_override_active = true;
            c.wr32(0x5ee23cu, (flags & ~6u) | 2u);
        }
        return;
    }
    if (c.eip == 0x98552)
    {
        if (goods_cull_override_active)
        {
            const uint32_t flags = c.rd32(0x5ee23cu);
            c.wr32(0x5ee23cu, (flags & ~6u) | (goods_cull_saved_flags & 6u));
            goods_cull_override_active = false;
        }
        return;
    }

    // 2. Showroom & Dealer Sell camera hook (0x2fa90).
    if (c.eip == 0x2fa90)
    {
        if (paint_studio)
        {
            const uint32_t debit = paint_studio->consume_pending_debit_units();
            if (debit > 0u)
            {
                const uint32_t cur = c.rd32(0x4e4328u);
                c.wr32(0x4e4328u, cur >= debit ? (cur - debit) : 0u);
            }
        }
        update_showroom_camera(c);
        return;
    }

    // 2b. Online upgrade parts campaign rebalance & Parts Shop retroactive unlock sync.
    if (c.eip == 0x1151b0 || c.eip == 0x116ba0 || c.eip == 0x117e66 || c.eip == 0x128e40)
    {
        observe_online_upgrade_parts(c, log);
        if (c.eip == 0x128e40)
        {
            sync_career_prize_multiplier(c, log);
        }
        return;
    }

    // 2c. Unrestricted upgrades mod: mask per-car Parts Shop restriction flags (bits 0..2 at slot+0x0b)
    // across parts_shop_category_catalog (0x1149d0) and restore cleanly on return.
    if (c.eip == 0x1149d0 || c.eip == 0x114c90 || c.eip == 0x114cf9 ||
        c.eip == 0x1192a1 || c.eip == 0x1195bf)
    {
        observe_unrestricted_upgrades(c);
        return;
    }

    // 2f. Parts Shop live dyno & stat comparison card (0x4bab0 / 0x4bb98 / 0x4bbcd),
    // Garage Tuning live dyno & Car Spec overlay (0x91dc0), and no-wear / part-failure bypass
    // (0x33710 post-race wear, 0x2ee50 blown turbine, 0x2ef40 blown muffler).
    if (c.eip == 0x2ee50 || c.eip == 0x2ef40 || c.eip == 0x33710)
    {
        observe_parts_degradation(c);
        return;
    }
    if (c.eip == 0x91dc0)
    {
        bool no_wear = false;
        {
            std::lock_guard guard(lock);
            no_wear = settings.disable_parts_degradation;
        }
        if (no_wear)
        {
            restore_active_car_parts_condition(c);
        }
        observe_garage_tuning(c);
        return;
    }
    if (c.eip == 0x4bab0 || c.eip == 0x4bb98 || c.eip == 0x4bbcd)
    {
        observe_parts_shop_preview(c);
        return;
    }

    // 2d. Career expanded grid size (0x128004 Official non-license; Event circuit races at the
    // non-rival_mode==2 ijmp switch targets of 0x133c00), DirectSound voice pool cap (0x1563a0),
    // and non-crowded car LOD budget widening (0x416ba) for >6-car Career grids.
    if (c.eip == 0x416ba)
    {
        if (c.r[7] == 0u && (c.r[0] & 0xffu) == 0u && c.rd32(0x523274u) > 6u)
        {
            const uint32_t esp = c.r[4];
            c.wr32(esp + 0x54u, 16u);
            c.wr32(esp + 0x58u, 16u);
            c.wr32(esp + 0x5cu, 16u);
            c.wr32(esp + 0x60u, 16u);
        }
        return;
    }
    if (c.eip == 0x128004 || c.eip == 0x133dac || c.eip == 0x133dd6 || c.eip == 0x133e23 ||
        c.eip == 0x133e35 || c.eip == 0x133e40 || c.eip == 0x133e4b)
    {
        sync_career_prize_multiplier(c, log);
        apply_career_grid_size(c, log);
        return;
    }
    if (c.eip == 0x1563a0)
    {
        cap_career_race_audio_voices(c, log);
        return;
    }
    if (c.eip == 0x135230)
    {
        sync_career_prize_multiplier(c, log);
        return;
    }

    // 2e. Career Randomizer: sync car prices (0x42ede0), prize cars (0x43adf4), Winding Road
    // eligibility (0x439e6e) and prize multiplier on shop/garage/event/prize screens, and
    // randomize Career Official/Event AI rivals right after 0x127f10 / 0x133c00.
    if (c.eip == 0x129c30)
    {
        sync_career_randomizer(c, log);
        return;
    }
    if (c.eip == 0x136eab || c.eip == 0x137e18)
    {
        sync_career_randomizer(c, log);
        observe_career_rivals(c, log);
        return;
    }
    if (c.eip == 0x112ee0 || c.eip == 0x1284f0 || c.eip == 0x1354a0)
    {
        sync_career_randomizer(c, log);
        sync_career_prize_multiplier(c, log);
        return;
    }
    if (c.eip == 0x4bf80 || c.eip == 0x4c7c0 || c.eip == 0x4dd80 || c.eip == 0x50650 || c.eip == 0xc40f0)
    {
        sync_career_randomizer(c, log);
        sync_career_prize_multiplier(c, log);
    }

    // 3. Track recent driven car when starting a race (0x1252b0 phase 0) and reset cached expanded grid state.
    if (c.eip == 0x1252b0)
    {
        sync_speed_limit(c);
        const uint32_t task = c.r[1];
        if (c.rd32(task + 4u) == 0)
        {
            bool no_wear = false;
            {
                std::lock_guard guard(lock);
                no_wear = settings.disable_parts_degradation;
            }
            if (no_wear)
            {
                restore_active_car_parts_condition(c);
            }
            sync_career_prize_multiplier(c, log);
            expanded_grid_course = UINT32_MAX;
            expanded_grid_cars = 0;
            if (c.rd16(0x4e4488) > 0)
            {
                const uint16_t slot = c.rd16(0x4e448a);
                if (slot < c.rd16(0x4e4488))
                {
                    const uint16_t model = c.rd16(0x4e4712u + uint32_t(slot) * 0x2a0u);
                    std::lock_guard guard(lock);
                    if (settings.garage_sort) prefs.mark_recent(model);
                }
            }
        }
        return;
    }

    // 4. Car Shop Maker Grid (0x50650): remember brand selection.
    if (c.eip == 0x50650)
    {
        const uint32_t shop = c.r[1];
        const uint32_t state = c.rd32(shop + 4u);
        bool remember = false;
        uint32_t saved_brand = 0;
        {
            std::lock_guard guard(lock);
            remember = settings.remember_menus;
            saved_brand = prefs.shop_brand;
        }
        if (shop != last_shop_grid_obj)
        {
            last_shop_grid_obj = shop;
            shop_brand_saved_for_obj = false;
            shop_brand_restore_slot = (remember && (saved_brand == 29u || saved_brand == 30u) && state <= 2) ? saved_brand : 0u;
            if (remember && saved_brand < 29 && state <= 2)
                c.wr32(shop + 0x1cu, saved_brand);
        }
        if (state == 3)
        {
            {
                std::lock_guard guard(lock);
                turntable_world_active = false;
                turntable_world_yaw = 0.f;
                showroom_active_ms = 0;
                showroom_room_ms = 0;
            }
            const uint32_t grid = c.rd32(shop + 0x24u);
            if (grid && shop_brand_restore_slot && c.rd32(grid + 0xccu) <= 2)
            {
                const uint32_t target_slot = shop_brand_restore_slot;
                shop_brand_restore_slot = 0u;
                if (c.rd32(grid + 0xb8u) > target_slot)
                {
                    c.wr32(grid + 0x38u, target_slot);
                    c.wr32(grid + 0x3cu, target_slot);
                    c.wr32(grid + 0x40u, 4u);
                }
            }
            if (grid && c.rd32(grid + 0xccu) == 4 && !shop_brand_saved_for_obj)
            {
                const uint32_t chosen = custom_brand_slot ? custom_brand_slot : c.rd32(grid + 0xd0u);
                shop_brand_saved_for_obj = true;
                if (remember && chosen <= 30u)
                {
                    std::lock_guard guard(lock);
                    if (prefs.shop_brand != chosen)
                    {
                        prefs.shop_brand = chosen;
                        prefs.save();
                    }
                }
            }
        }
        else if (state == 4)
        {
            shop_brand_saved_for_obj = false;
        }
        return;
    }

    // 5. New Car Shop initial load (0x4bf80 called from 0x5038c): restore per-maker model & paint.
    if (c.eip == 0x4bf80 && c.rd32(c.r[4]) == 0x5038cu)
    {
        if (paint_studio)
        {
            paint_studio->update_shop_suppression(now);
        }
        const uint32_t shop = c.r[1];
        if (unused_showroom == shop) return;
        bool remember = false;
        ShopCarChoice saved{};
        bool found = false;
        const uint32_t maker = (opel_showroom == shop) ? 29u : c.rd32(shop + 0x2e0u);
        {
            std::lock_guard guard(lock);
            remember = settings.remember_menus;
            auto it = prefs.shop_cars.find(maker);
            if (it != prefs.shop_cars.end())
            {
                saved = it->second;
                found = true;
            }
        }
        if (!remember || !found) return;
        const uint32_t catalog = c.rd32(shop + 0x324u);
        if (!catalog) return;
        for (uint32_t i = 0; i < 351; ++i)
        {
            const uint16_t model = c.rd16(catalog + 6u + i * 2u);
            if (model == 0xffffu) break;
            if (model == saved.model)
            {
                c.wr32(shop + 0x2e4u, i);
                c.wr32(shop + 0x2ecu, i);
                const uint32_t vis = (std::min)(i, 2u);
                c.wr32(shop + 0x2e8u, vis);
                c.wr32(shop + 0x2f0u, vis);
                uint32_t paint = saved.paint;
                const uint32_t paint_count = c.rd8(0x40c648u + uint32_t(model));
                if (paint_count > 0 && paint >= paint_count) paint = 0;
                c.wr32(shop + 0x2f4u, paint);
                c.wr32(shop + 0x2f8u, paint);
                log << "Restored Car Shop selection for maker " << maker << ": model " << model << ", paint " << paint << ".\n" << std::flush;
                break;
            }
        }
        return;
    }

    // 6. New Car Shop interactive showroom (0x4dd80).
    if (c.eip == 0x4dd80)
    {
        if (paint_studio)
        {
            paint_studio->update_shop_suppression(now);
        }
        const uint32_t shop = c.r[1];
        const uint32_t phase = c.rd32(shop + 0x498u);
        if (phase >= 1 && phase <= 7)
        {
            const uint32_t maker = (opel_showroom == shop) ? 29u : c.rd32(shop + 0x2e0u);
            const uint32_t catalog = c.rd32(shop + 0x324u);
            const uint32_t idx = c.rd32(shop + 0x2e4u);
            const uint16_t model = (catalog && idx < 351) ? c.rd16(catalog + 6u + idx * 2u) : 0xffffu;
            const uint8_t paint = uint8_t(c.rd32(shop + 0x2f4u) & 0xffu);
            bool remember = false, do_compare = false;
            {
                std::lock_guard guard(lock);
                showroom_active_ms = now;
                if (phase == 2)
                {
                    idle_eligible_ms = now;
                    showroom_controls_ms = now;
                    if (model < 175u)
                    {
                        const uint8_t paint_count = c.rd8(0x40c648u + uint32_t(model));
                        if (const auto* spec = host::factory_paint_for_car(c, model, paint))
                        {
                            shop_paint_ms = now;
                            overlay.shop_paint.visible = !renderer || host::renderer_factory_paints(renderer);
                            overlay.shop_paint.name = spec->name;
                            overlay.shop_paint.finish = host::factory_finish_label(spec->finish);
                            overlay.shop_paint.r = spec->r;
                            overlay.shop_paint.g = spec->g;
                            overlay.shop_paint.b = spec->b;
                            overlay.shop_paint.index = static_cast<uint8_t>(paint + 1u);
                            overlay.shop_paint.count = paint_count;
                        }
                    }
                }
                else
                {
                    shop_paint_ms = 0;
                    overlay.shop_paint.visible = false;
                }
                showroom_is_unused = (unused_showroom == shop);
                if (shop != last_showroom_obj)
                {
                    last_showroom_obj = shop;
                    turntable_phase = 0.f;
                    turntable_world_yaw = 0.f;
                    showroom_zoom = 1.f;
                    turntable_paused = false;
                    showroom_ui_hidden = false;
                }
                if (model != last_showroom_model)
                {
                    last_showroom_model = model;
                    showroom_zoom = 1.f;
                }
                remember = settings.remember_menus;
                do_compare = (phase == 2) && settings.shop_comparison;
                if (phase == 2 && remember && !showroom_is_unused && model != 0xffffu &&
                    (maker != last_saved_shop_maker || model != last_saved_shop_model || paint != last_saved_shop_paint))
                {
                    last_saved_shop_maker = maker;
                    last_saved_shop_model = model;
                    last_saved_shop_paint = paint;
                    prefs.shop_cars[maker] = {model, paint};
                    prefs.save();
                }
            }
            if (do_compare) update_showroom_comparison(c, shop);
        }
        return;
    }

    // 7. Dealer Sell showroom (0x4c7c0): idle UI + inspection + garage sort & favourites.
    if (c.eip == 0x4c7c0)
    {
        const uint32_t sell = c.r[1];
        const uint32_t phase = c.rd32(sell + 0x304u);
        if (phase == 2)
        {
            const uint32_t order_addr = sell + 0x3au;
            const uint32_t row_addr = sell + 0x24u;
            bool sort_on = false;
            int sort_delta = 0;
            bool toggle_fav = false;
            {
                std::lock_guard guard(lock);
                idle_eligible_ms = now;
                sell_active_ms = now;
                sort_on = settings.garage_sort;
                if (sort_on)
                {
                    sort_delta = pending_sort_delta;
                    pending_sort_delta = 0;
                    toggle_fav = pending_toggle_fav;
                    pending_toggle_fav = false;
                }
            }
            if (sort_on)
            {
                if (sort_delta != 0)
                {
                    const int n = int(SortMode::count);
                    const int next = ((int(sort_mode) + sort_delta) % n + n) % n;
                    sort_mode = SortMode(next);
                }
                if (toggle_fav)
                {
                    const uint32_t count = c.rd16(0x4e4488);
                    const uint32_t row = count ? (std::min)(c.rd32(row_addr), count - 1u) : 0;
                    const uint16_t slot = count ? c.rd16(order_addr + row * 2u) : 0xffffu;
                    if (slot < count)
                    {
                        const uint16_t model = c.rd16(0x4e4712u + uint32_t(slot) * 0x2a0u);
                        std::lock_guard guard(lock);
                        prefs.toggle_favourite(model);
                        ++favourites_version;
                    }
                }
                const uint32_t count = c.rd16(0x4e4488);
                if (sell != last_sorted_obj || count != last_sorted_count ||
                    sort_mode != last_sorted_mode || favourites_version != last_sorted_fav_version)
                    apply_garage_sort(c, order_addr, row_addr, sell);
                update_garage_hud(c, order_addr, row_addr, true);
            }
            if (paint_studio)
            {
                const uint16_t count = c.rd16(0x4e4488u);
                if (count > 0u)
                {
                    const uint32_t row = (std::min)(c.rd32(row_addr), uint32_t(count - 1u));
                    const uint16_t hl_slot = c.rd16(order_addr + row * 2u);
                    if (hl_slot < count)
                    {
                        const uint16_t model = c.rd16(0x4e4712u + uint32_t(hl_slot) * 0x2a0u);
                        paint_studio->update_garage_context(false, hl_slot, model, c.rd32(0x4e4328u), now);
                    }
                }
            }
        }
        return;
    }

    // 8. My Garage (0xc0fc0): hub idle UI + remembered row + Change Car sorting & favourites.
    if (c.eip == 0xc0fc0)
    {
        bool no_wear = false;
        {
            std::lock_guard guard(lock);
            no_wear = settings.disable_parts_degradation;
        }
        if (no_wear)
        {
            restore_active_car_parts_condition(c);
        }
        const uint32_t garage = c.r[1];
        const uint32_t phase = c.rd32(garage + 0x10u);

        // Track active car slot changes to update Recent list.
        const uint16_t count = c.rd16(0x4e4488);
        const uint16_t active_slot = c.rd16(0x4e448a);
        if (count > 0 && active_slot < count)
        {
            if (last_active_slot != UINT16_MAX && active_slot != last_active_slot)
            {
                const uint16_t model = c.rd16(0x4e4712u + uint32_t(active_slot) * 0x2a0u);
                std::lock_guard guard(lock);
                if (settings.garage_sort) prefs.mark_recent(model);
            }
            last_active_slot = active_slot;
        }

        if (phase == 3)
        {
            bool remember = false;
            uint32_t saved_row = 0;
            {
                std::lock_guard guard(lock);
                idle_eligible_ms = now;
                remember = settings.remember_menus;
                saved_row = prefs.garage_menu;
            }
            if (garage != last_garage_hub_obj)
            {
                last_garage_hub_obj = garage;
                last_garage_hub_row = UINT32_MAX;
                if (remember && saved_row < 5)
                    c.wr32(garage + 0x14u, saved_row);
            }
            if (paint_studio && count > 0u && active_slot < count)
            {
                const uint32_t debit = paint_studio->consume_pending_debit_units();
                if (debit > 0u)
                {
                    const uint32_t cur = c.rd32(0x4e4328u);
                    c.wr32(0x4e4328u, cur >= debit ? (cur - debit) : 0u);
                }
                const uint16_t model = c.rd16(0x4e4712u + uint32_t(active_slot) * 0x2a0u);
                paint_studio->update_garage_context(true, active_slot, model, c.rd32(0x4e4328u), now);
            }
            const uint32_t row = c.rd32(garage + 0x14u);
            if (remember && row < 5 && row != last_garage_hub_row)
            {
                last_garage_hub_row = row;
                std::lock_guard guard(lock);
                if (prefs.garage_menu != row)
                {
                    prefs.garage_menu = row;
                    prefs.save();
                }
            }
        }
        else if (phase == 6)
        {
            const uint32_t order_addr = garage + 0x14cu;
            const uint32_t row_addr = garage + 0x130u;
            bool sort_on = false;
            int sort_delta = 0;
            bool toggle_fav = false;
            {
                std::lock_guard guard(lock);
                idle_eligible_ms = now;
                change_car_active_ms = now;
                sort_on = settings.garage_sort;
                if (sort_on)
                {
                    sort_delta = pending_sort_delta;
                    pending_sort_delta = 0;
                    toggle_fav = pending_toggle_fav;
                    pending_toggle_fav = false;
                }
            }
            if (sort_on)
            {
                if (sort_delta != 0)
                {
                    const int n = int(SortMode::count);
                    const int next = ((int(sort_mode) + sort_delta) % n + n) % n;
                    sort_mode = SortMode(next);
                }
                if (toggle_fav)
                {
                    const uint32_t row = count ? (std::min)(c.rd32(row_addr), uint32_t(count - 1u)) : 0;
                    const uint16_t slot = count ? c.rd16(order_addr + row * 2u) : 0xffffu;
                    if (slot < count)
                    {
                        const uint16_t model = c.rd16(0x4e4712u + uint32_t(slot) * 0x2a0u);
                        std::lock_guard guard(lock);
                        prefs.toggle_favourite(model);
                        ++favourites_version;
                    }
                }
                if (garage != last_sorted_obj || count != last_sorted_count ||
                    sort_mode != last_sorted_mode || favourites_version != last_sorted_fav_version)
                    apply_garage_sort(c, order_addr, row_addr, garage);
                update_garage_hud(c, order_addr, row_addr, false);
            }
            if (paint_studio && count > 0u)
            {
                const uint32_t debit = paint_studio->consume_pending_debit_units();
                if (debit > 0u)
                {
                    const uint32_t cur = c.rd32(0x4e4328u);
                    c.wr32(0x4e4328u, cur >= debit ? (cur - debit) : 0u);
                }
                const uint32_t row = (std::min)(c.rd32(row_addr), uint32_t(count - 1u));
                const uint16_t hl_slot = c.rd16(order_addr + row * 2u);
                const uint16_t use_slot = (hl_slot < count) ? hl_slot : active_slot;
                if (use_slot < count)
                {
                    const uint16_t model = c.rd16(0x4e4712u + uint32_t(use_slot) * 0x2a0u);
                    paint_studio->update_garage_context(true, use_slot, model, c.rd32(0x4e4328u), now);
                }
            }
        }
        return;
    }

    // 8b. My Garage Change Car class badge (0xc62d8): original Xbox code reads [esi + 0x130]
    // (list row) directly into career_cars[row * 0x2a0] without resolving order[row] via 0xbd4b0,
    // which mixes up the Class badge whenever Garage Sorting reorders the list at garage + 0x14c.
    if (c.eip == 0xc62d8u)
    {
        const uint32_t garage = c.r[6];
        const uint32_t count = c.rd16(0x4e4488u);
        const uint32_t row = c.rd32(garage + 0x130u);
        uint32_t slot = row;
        if (count > 0u && count <= 351u && row < count)
        {
            const uint16_t mapped = c.rd16(garage + 0x14cu + row * 2u);
            slot = (mapped < count) ? uint32_t(mapped) : 0u;
        }
        c.r[6] = slot;
        c.eip = 0xc62deu;
        return;
    }

    // 9. Career Garage hub (0xc40f0): idle UI (car parked in 3D garage).
    if (c.eip == 0xc40f0)
    {
        bool no_wear = false;
        {
            std::lock_guard guard(lock);
            no_wear = settings.disable_parts_degradation;
        }
        if (no_wear)
        {
            restore_active_car_parts_condition(c);
        }
        const uint32_t hub = c.r[1];
        const bool hub_ready = (c.rd32(hub + 0x20u) == 17 && !c.rd8(hub + 0x12u));
        update_exit(c, hub_ready ? ExitMenu::career : ExitMenu::hidden);
        if (hub_ready)
        {
            std::lock_guard guard(lock);
            idle_eligible_ms = now;
        }
        if (paint_studio)
        {
            const uint32_t debit = paint_studio->consume_pending_debit_units();
            if (debit > 0u)
            {
                const uint32_t cur = c.rd32(0x4e4328u);
                c.wr32(0x4e4328u, cur >= debit ? (cur - debit) : 0u);
            }
            const uint16_t count = c.rd16(0x4e4488u);
            const uint16_t active_slot = c.rd16(0x4e448au);
            if (count > 0u && active_slot < count)
            {
                const uint16_t model = c.rd16(0x4e4712u + uint32_t(active_slot) * 0x2a0u);
                paint_studio->update_garage_context(hub_ready, active_slot, model, c.rd32(0x4e4328u), now);
            }
        }
        return;
    }

    // 9b. Career Garage Test Run setup (0xbcfe0): binds slot 0 directly from active garage car without calling 0x376c0.
    if (c.eip == 0xbcfe0)
    {
        sync_speed_limit(c);
        bool no_wear = false;
        {
            std::lock_guard guard(lock);
            no_wear = settings.disable_parts_degradation;
        }
        if (no_wear)
        {
            restore_active_car_parts_condition(c);
        }
        if (paint_studio)
        {
            paint_studio->clear_race_slots();
            const uint16_t count = c.rd16(0x4e4488u);
            const uint16_t slot = c.rd16(0x4e448au);
            if (count > 0u && count <= 351u && slot < count)
            {
                const uint16_t model = c.rd16(0x4e4712u + uint32_t(slot) * 0x2a0u);
                paint_studio->set_race_slot_car(0u, model < 175u, slot, model);
            }
        }
        return;
    }

    // 10. Car profile assignment (0x376c0) & Quick Battle Single Race custom opponents handpicker (Issue #18).
    if (c.eip == 0x376c0)
    {
        sync_speed_limit(c);
        bool no_wear = false;
        {
            std::lock_guard guard(lock);
            no_wear = settings.disable_parts_degradation;
        }
        if (no_wear)
        {
            restore_active_car_parts_condition(c);
        }
        if (paint_studio)
        {
            const uint32_t race_slot = c.rd32(c.r[4] + 4u);
            const uint32_t param2 = c.rd32(c.r[4] + 8u);
            const uint32_t kind = c.rd32(c.r[4] + 12u);
            const uint32_t src_ptr = c.rd32(c.r[4] + 16u);
            if (kind != 4u && race_slot < 16u)
            {
                if (kind == 2u)
                {
                    const uint16_t count = c.rd16(0x4e4488u);
                    if (count > 0u && count <= 351u && param2 < uint32_t(count))
                    {
                        const uint16_t model = c.rd16(0x4e4712u + param2 * 0x2a0u);
                        paint_studio->set_race_slot_car(race_slot, model < 175u, uint16_t(param2), model);
                    }
                    else
                    {
                        paint_studio->set_race_slot_car(race_slot, false, 0u, 0xffffu);
                    }
                }
                else if (kind == 3u)
                {
                    bool bound = false;
                    const uint16_t count = c.rd16(0x4e4488u);
                    if (count > 0u && count <= 351u && src_ptr >= 0x4e448cu &&
                        src_ptr < 0x4e448cu + uint32_t(count) * 0x2a0u &&
                        (src_ptr - 0x4e448cu) % 0x2a0u == 0u)
                    {
                        const uint16_t gslot = uint16_t((src_ptr - 0x4e448cu) / 0x2a0u);
                        const uint16_t model = c.rd16(src_ptr + 0x286u);
                        paint_studio->set_race_slot_car(race_slot, model < 175u, gslot, model);
                        bound = true;
                    }
                    else
                    {
                        for (uint32_t s = 0; s < 4u; ++s)
                        {
                            const uint32_t save_obj = c.rd32(0x55c5c8u + s * 4u);
                            if (save_obj < 0x10000u || save_obj >= 0x70000000u)
                                continue;
                            const uint32_t garage_base = c.rd32(save_obj + 0x76f4u);
                            if (garage_base < 0x10000u || garage_base >= 0x70000000u)
                                continue;
                            const uint16_t gcount = c.rd16(garage_base + 0x160u);
                            const uint32_t arr = garage_base + 0x164u;
                            if (gcount > 0u && gcount <= 351u && src_ptr >= arr &&
                                src_ptr < arr + uint32_t(gcount) * 0x2a0u &&
                                (src_ptr - arr) % 0x2a0u == 0u)
                            {
                                const uint16_t gslot = uint16_t((src_ptr - arr) / 0x2a0u);
                                const uint16_t model = c.rd16(src_ptr + 0x286u);
                                paint_studio->set_race_slot_car(race_slot, model < 175u, gslot, model);
                                bound = true;
                                break;
                            }
                        }
                    }
                    if (!bound)
                    {
                        paint_studio->set_race_slot_car(race_slot, false, 0u, 0xffffu);
                    }
                }
                else
                {
                    paint_studio->set_race_slot_car(race_slot, false, 0u, 0xffffu);
                }
            }
        }
        observe_custom_single_race(c, log);
        return;
    }
    if (c.eip == 0x7d230 || c.eip == 0x7d706 || c.eip == 0x880b8 || c.eip == 0x895dd || c.eip == 0x8b5d1 ||
        c.eip == 0x8b631 || c.eip == 0x8b6c6 || c.eip == 0x8cd60 || c.eip == 0x8d120 ||
        c.eip == 0x8d4c5 || c.eip == 0x8d6eb || c.eip == 0x8e6fa)
    {
        observe_custom_single_race(c, log);
        return;
    }
}

void XboxQol::sync_speed_limit(Cpu& c)
{
    const bool want = speed_limit_requested.load(std::memory_order_relaxed);
    if (want == speed_limit_removed_applied)
    {
        return;
    }
    // DAT_002a28d8: 60 Hz velocity clamp in m/frame inside Physical_car_tick_and_post_contact_motion_caches (0x3be60 @ 0x3d00a).
    // Original 1.999f = 268.3 MPH (431.8 km/h); 6.0f (~805 MPH) removes the cap so fast cars exceed 300 MPH naturally.
    c.wr32(0x2a28d8u, want ? 0x40c00000u : 0x3ffffbe7u);
    speed_limit_removed_applied = want;
}

void XboxQol::restore_active_car_parts_condition(Cpu& c)
{
    const uint16_t count = c.rd16(0x4e4488u);
    const uint16_t slot = c.rd16(0x4e448au);
    if (count == 0u || count > 351u || slot >= count)
    {
        return;
    }
    const uint32_t car = 0x4e448cu + uint32_t(slot) * 0x2a0u;
    constexpr uint32_t k_one_f = 0x3f800000u; // 1.0f
    // Clear blown turbine / muffler flags and restore peak 1.0x condition multipliers.
    c.wr8(car + 0x136u, 0u);
    c.wr8(car + 0x137u, 0u);
    c.wr32(car + 0x138u, k_one_f); // engine
    c.wr32(car + 0x13cu, k_one_f); // suspension
    c.wr32(car + 0x140u, k_one_f); // tires
    c.wr32(car + 0x144u, k_one_f); // brakes
    // Reset engine wear counter and condition to 100%.
    c.wr8(car + 0x228u, 0u);
    c.wr8(car + 0x22bu, 100u);
    // Reset installed tires, suspension and brakes wear counters and conditions to 100%.
    const uint32_t tire_tier = (std::min)(uint32_t(c.rd8(car + 0x22cu)), 6u);
    const uint32_t susp_tier = (std::min)(uint32_t(c.rd8(car + 0x22du)), 7u);
    const uint32_t brake_tier = (std::min)(uint32_t(c.rd8(car + 0x22eu)), 6u);
    c.wr8(car + 0x154u + tire_tier * 4u, 0u);
    c.wr8(car + 0x154u + tire_tier * 4u + 3u, 100u);
    c.wr8(car + 0x170u + susp_tier * 4u, 0u);
    c.wr8(car + 0x170u + susp_tier * 4u + 3u, 100u);
    c.wr8(car + 0x190u + brake_tier * 4u, 0u);
    c.wr8(car + 0x190u + brake_tier * 4u + 3u, 100u);
}

void XboxQol::observe_parts_degradation(Cpu& c)
{
    bool enabled = false;
    {
        std::lock_guard guard(lock);
        enabled = settings.disable_parts_degradation;
    }
    if (!enabled)
    {
        return;
    }
    if (c.eip == 0x33710u)
    {
        restore_active_car_parts_condition(c);
    }
    // Skip post-race wear (0x33710) or in-race blown turbine (0x2ee50) / blown muffler (0x2ef40).
    // All three take zero stack arguments (void / __fastcall with ecx) and return with plain ret.
    c.eip = c.pop32();
}
