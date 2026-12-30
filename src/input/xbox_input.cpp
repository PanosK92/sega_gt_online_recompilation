#include "input/xbox_input.h"
#include "input/game_input.h"
#include "qol/paint_studio.h"
#include "qol/photo_mode.h"
#include "qol/xbox_qol.h"
#include "xbox/save.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <ostream>

bool XboxInput::port_uses_modern_gamepad_locked(unsigned port) const
{
    if (!modern_controls_enabled || port >= ports.size() || !ports[port].has_gamepad) return false;
    if (port == 0 && wheel_pedals) return false;
    if (port == 0 && sgt::host::active_prompt_style == sgt::host::PromptStyle::keyboard) return false;
    return true;
}

void XboxInput::driving_controls(Cpu& c)
{
    if (c.eip == 0x34140)
    {
        const uint32_t port = c.rd32(c.r[4] + 4);
        if (port >= ports.size()) return;
        bool use_modern = false;
        bool use_wheel = false;
        {
            std::lock_guard guard(lock);
            use_wheel = port == 0 && latest_wheel.any_bound;
            use_modern = !use_wheel && port_uses_modern_gamepad_locked(port);
        }
        // 0x5240d0 + 0x40 holds the live 8-byte per-port driving binding table (slots 0..7:
        // accelerate, reverse, brake, handbrake, rear view, camera, shift up, shift down).
        // Keep the saved Xbox profile table at 0x5231f4 intact so toggling is live and lossless.
        const uint32_t live = 0x5240d0u + 0x40u + port * 8u;
        if (use_wheel)
        {
            // Wheel table: RT gas (7), Y reverse (3), LT brake (6), X handbrake (2),
            // White rear view (5), Black camera (4), Y shift up (3), B shift down (1).
            // Precision axes, reverse routing and sequential paddles are finalized at 0x343ea.
            static constexpr uint8_t wheel_table[8]{7, 3, 6, 2, 5, 4, 3, 1};
            for (unsigned i = 0; i < 8; ++i) c.wr8(live + i, wheel_table[i]);
        }
        else if (use_modern)
        {
            // Gran Turismo 7 layout: RT gas, Y reverse (+ LT auto-reverse), LT brake,
            // B/Circle handbrake, LB/L1 rear view, RB/R1 camera, A/Cross shift up, X/Square shift down.
            static constexpr uint8_t gt7[8]{7, 3, 6, 1, 5, 4, 0, 2};
            for (unsigned i = 0; i < 8; ++i) c.wr8(live + i, gt7[i]);
        }
        else
        {
            const uint32_t saved = 0x5231f4u + port * 8u;
            for (unsigned i = 0; i < 8; ++i) c.wr8(live + i, c.rd8(saved + i));
        }
        return;
    }
    if (c.eip == 0x343ea)
    {
        const uint32_t body = c.r[6], port = c.r[7];
        if (!body || port >= ports.size()) return;
        bool use_modern = false;
        sgt::host::WheelInput::State wheel{};
        {
            std::lock_guard guard(lock);
            if (port == 0) wheel = latest_wheel;
            use_modern = !wheel.any_bound && port_uses_modern_gamepad_locked(port);
        }
        if (port == 0 && wheel.any_bound)
        {
            uint8_t flags = c.rd8(body + 0x84b);
            if (wheel.present[0])
            {
                const auto raw = static_cast<int16_t>(
                    std::lround(std::clamp(wheel.axes[0], -1.f, 1.f) * 32767.f));
                c.wr16(body + 0x844, static_cast<uint16_t>(raw));
                // Set native Xbox steering-wheel mode bit (0x40) so 0x39230 uses direct wheel filtering.
                flags |= 0x40u;
            }
            if (wheel.present[1])
            {
                const auto gas = static_cast<uint8_t>(
                    std::lround(std::clamp(wheel.axes[1], 0.f, 1.f) * 255.f));
                flags |= 1u;
                if (wheel.gear == -1)
                {
                    c.wr8(body + 0x846, 0);
                    c.wr8(body + 0x847, gas);
                    flags |= 4u;
                }
                else
                {
                    c.wr8(body + 0x846, gas);
                    if (wheel.gear != -2 || wheel.shift_up_bound)
                        c.wr8(body + 0x847, 0);
                }
            }
            else if (wheel.shift_up_bound || wheel.gear != -2)
            {
                c.wr8(body + 0x847, 0);
            }
            if (wheel.present[2])
            {
                const auto brk = static_cast<uint8_t>(
                    std::lround(std::clamp(wheel.axes[2], 0.f, 1.f) * 255.f));
                c.wr8(body + 0x848, brk);
                flags |= 2u;
                // Without an H-pattern shifter, brake-at-stop smoothly engages reverse.
                if (wheel.gear == -2 && (c.rd32(body + 0xf0) & 4u) && brk >= 15 &&
                    c.rd8(body + 0x846) == 0 && c.rd8(body + 0x847) == 0)
                {
                    const float hz = float((std::max)(1u, c.rd32(0x4e4320)));
                    const float speed = std::abs(c.rdf32(body + 0x424)) * hz * (1.f / 60.f);
                    const float reverse_threshold = (60.f / hz) * 0.15f;
                    if (c.rd32(body + 0xa0) == 1u || speed < reverse_threshold)
                    {
                        c.wr8(body + 0x847, brk);
                        c.wr8(body + 0x848, 0);
                        flags |= 4u;
                    }
                }
            }
            if (wheel.present[4] || wheel.handbrake_button_bound)
            {
                uint8_t hb = 0;
                if (wheel.present[4])
                {
                    hb = static_cast<uint8_t>(
                        std::lround(std::clamp(wheel.axes[4], 0.f, 1.f) * 229.f));
                    flags |= 8u;
                }
                if (wheel.handbrake_button) hb = 229;
                c.wr8(body + 0x849, hb);
                if (hb) c.wr32(body + 0xf0, c.rd32(body + 0xf0) | 0x40u);
            }
            if (wheel.gear != -2)
            {
                c.wr8(body + 0x84a, 0);
                prev_wheel_shift_up = wheel.shift_up;
                prev_wheel_shift_down = wheel.shift_down;
            }
            else if (wheel.shift_up_bound || wheel.shift_down_bound)
            {
                const bool up_edge = wheel.shift_up && !prev_wheel_shift_up;
                const bool down_edge = wheel.shift_down && !prev_wheel_shift_down;
                prev_wheel_shift_up = wheel.shift_up;
                prev_wheel_shift_down = wheel.shift_down;
                c.wr8(body + 0x84a, up_edge ? 1u : down_edge ? 2u : 0u);
            }
            c.wr8(body + 0x84b, flags);
            return;
        }
        if (!use_modern) return;
        // After GO (flag 4), holding LT brakes while moving forward and smoothly shifts into
        // reverse once stopped (or while already in reverse), matching Gran Turismo 7.
        const uint8_t gas = c.rd8(body + 0x846);
        const uint8_t rev = c.rd8(body + 0x847);
        const uint8_t brk = c.rd8(body + 0x848);
        if ((c.rd32(body + 0xf0) & 4u) && brk >= 30 && gas == 0 && rev == 0)
        {
            const float hz = float((std::max)(1u, c.rd32(0x4e4320)));
            const float speed = std::abs(c.rdf32(body + 0x424)) * hz * (1.f / 60.f);
            const float reverse_threshold = (60.f / hz) * 0.15f;
            if (c.rd32(body + 0xa0) == 1u || speed < reverse_threshold)
            {
                c.wr8(body + 0x847, brk);
                c.wr8(body + 0x848, 0);
                c.wr8(body + 0x84b, uint8_t(c.rd8(body + 0x84b) | 4u));
            }
        }
    }
}

void XboxInput::drivetrain(Cpu& c)
{
    const uint32_t body = c.eip == 0x35f00 ? c.r[1] : c.r[6];
    if (!body || body != c.rd32(0x4e3f38) || !(c.rd32(body + 0xf0) & 4u) ||
        !c.rd32(0x523270) || c.rd32(0x52326c) == 5)
        return;
    sgt::host::WheelInput::State wheel{};
    {
        std::lock_guard guard(lock);
        wheel = latest_wheel;
    }
    if (!wheel.present[3] && wheel.gear == -2)
        return;

    const float hz = float((std::max)(1u, c.rd32(0x4e4320)));
    const float speed = std::abs(c.rdf32(body + 0x424)) * hz / 60.f;
    const bool rolling_back = c.rd32(body + 0x524) != 0;
    const bool unsafe_reverse = wheel.gear == -1 && !rolling_back && speed > 0.25f;
    const bool unsafe_forward = wheel.gear >= 1 && rolling_back && speed > 0.25f;

    if (c.eip == 0x35f00)
    {
        if (wheel.gear != -2)
        {
            const uint32_t profile = c.rd32(body + 0x6c);
            if (!profile) return;
            const int max_gears = int(std::clamp<uint16_t>(c.rd16(profile + 0xf0), 1u, 6u));
            // Keep transmission in manual mode while an H-pattern shifter is active.
            c.wr32(body + 0x68, 1u);
            if (wheel.gear >= 1 && !unsafe_forward)
            {
                const int target = (std::min)(wheel.gear, max_gears) - 1;
                const bool changed = c.rd32(body + 0xa0) != 0u || int(c.rd32(body + 0x9c)) != target;
                c.wr32(body + 0xa0, 0u);
                c.wr32(body + 0x9c, uint32_t(target));
                c.wr32(body + 0xa8, 0u);
                if (changed) c.wr32(body + 0xf0, c.rd32(body + 0xf0) | 0x80u);
            }
            else if (wheel.gear == -1 && !unsafe_reverse)
            {
                const bool changed = c.rd32(body + 0xa0) != 1u || c.rd32(body + 0x9c) != 7u;
                c.wr32(body + 0xa0, 1u);
                c.wr32(body + 0x9c, 7u);
                c.wr32(body + 0xa8, 0u);
                if (changed) c.wr32(body + 0xf0, c.rd32(body + 0xf0) | 0x80u);
            }
            else
            {
                // Neutral or rejected direction change: uncouple clutch so engine can rev freely.
                c.wr8(body + 0xa4, 0u);
            }
        }
        if (wheel.present[3] && wheel.axes[3] >= 0.85f)
            c.wr8(body + 0xa4, 0u);
        return;
    }

    if (c.eip == 0x39f8f)
    {
        float engage = 1.f;
        if (wheel.gear == 0 || unsafe_reverse || unsafe_forward)
            engage = 0.f;
        if (wheel.present[3])
            engage *= std::clamp((0.85f - wheel.axes[3]) / 0.70f, 0.f, 1.f);
        if (engage < 1.f)
        {
            c.wrf32(body + 0x5e0, c.rdf32(body + 0x5e0) * engage);
            if (engage <= 0.01f)
                c.wr8(body + 0xa4, 0u);
        }
    }
}

void XboxInput::player_feedback(Cpu& c)
{
    const auto body = c.r[1];
    if (!body || body != c.rd32(0x4e3f38) || !(c.rd32(body + 0xf0) & 4) ||
        !c.rd32(0x523270) || c.rd32(0x52326c) == 5) return;
    std::lock_guard guard(lock);
    if (!ps5_available && !wheel_ffb_available) return;
    const auto profile = c.rd32(body + 0x6c);
    if (!profile) return;
    const float hz = float((std::max)(1u, c.rd32(0x4e4320)));
    rpm_fraction = sgt::host::feedback_unit(c.rdf32(body + 0x7c) / (std::max)(1.f, c.rdf32(profile + 0x100)));
    wheel_speed_mps = std::abs(c.rdf32(body + 0x424)) * hz;
    speed_fraction = sgt::host::feedback_unit(wheel_speed_mps / 60.f);
    const float front_slip = std::abs(c.rdf32(body + 0x414));
    const float rear_slip = std::abs(c.rdf32(body + 0x418));
    const float flag_slip = (c.rd32(body + 0xf0) & 0x200) ? 1.f : 0.f;
    tire_slip = sgt::host::feedback_unit((std::max)(flag_slip, (std::max)(front_slip, rear_slip)));
    current_gear = c.rd32(body + 0x9c);
    const float vx = c.rdf32(body + 0x3c8), vz = c.rdf32(body + 0x3d0);
    if (feedback_body == body)
    {
        const float dv = std::hypot(vx - prev_vx, vz - prev_vz) * hz / 60.f;
        if (dv > 0.08f && dv < 4.f)
            impact_pulse = (std::max)(impact_pulse, sgt::host::feedback_unit((dv - 0.08f) * 2.5f));
    }
    feedback_body = body;
    prev_vx = vx;
    prev_vz = vz;
    vehicle_tick = SDL_GetTicks();
}

void XboxInput::sample()
{
    const bool exit_prompt = qol && qol->confirming_exit();
    std::unique_lock guard(lock);
    if (renderer)
    {
        retry_enabled = sgt::host::renderer_qol(renderer, "quick_race_retry");
        backups_enabled = sgt::host::renderer_qol(renderer, "save_backup_rotation");
        unused_cars = sgt::host::renderer_enable_unused_cars(renderer);
        online_prize_cars = sgt::host::renderer_enable_online_prize_cars(renderer);
        all_cars_buyable = sgt::host::renderer_all_cars_buyable(renderer);
        hood_enabled = sgt::host::renderer_qol(renderer, "hood_camera");
        orbit_enabled = sgt::host::renderer_driving_camera_orbit(renderer);
        camera_fov = sgt::host::renderer_camera_fov(renderer);
        camera_speed_fov = sgt::host::renderer_camera_speed_fov(renderer);
        camera_chase_distance = sgt::host::renderer_camera_chase_distance(renderer);
        camera_chase_height = sgt::host::renderer_camera_chase_height(renderer);
        camera_chase_stiffness = sgt::host::renderer_camera_chase_stiffness(renderer);
        camera_look_to_apex = sgt::host::renderer_camera_look_to_apex(renderer);
        modern_controls_enabled = sgt::host::renderer_qol(renderer, "modern_controls");
    }
    input.wheel().refresh_xbox_motors();
    const auto wheel_state = input.wheel().state();
    latest_wheel = wheel_state;
    wheel_pedals = wheel_state.present[0] || wheel_state.present[1] || wheel_state.present[2];
    const auto& ws = sgt::host::wheel_settings();
    wheel_ffb_available = wheel_state.present[0] && ws.enabled && ws.force_feedback && ws.feedback_gain > 0.f;
    SDL_Window* win = renderer ? SDL_GetRenderWindow(renderer) : nullptr;
    const bool focused = !win || (SDL_GetWindowFlags(win) & SDL_WINDOW_INPUT_FOCUS) != 0;
    for (unsigned i = 0; i < ports.size(); ++i)
    {
        auto& pad = ports[i];
        auto* gamepad = input.gamepad(i);
        pad.has_gamepad = gamepad != nullptr;
        const bool connected = i == 0 || gamepad; // Keyboard also owns port 1.
        const uint32_t bit = 1u << i;
        if (pad.connected != connected)
        {
            (connected ? inserted : removed) |= bit;
            if (connected) mask |= bit;
            else mask &= ~bit;
            pad.connected = connected;
            if (!connected)
                for (auto it = handles.begin(); it != handles.end();)
                    if (it->second == i) it = handles.erase(it); else ++it;
        }
        pad.vibration = (i == 0 && input.wheel().rumble_wheel()) || (gamepad && SDL_GetBooleanProperty(SDL_GetGamepadProperties(gamepad),
            SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false));
        const auto held = input.held(i);
        std::array<uint8_t, 18> report{};
        const unsigned digital[]{32768, 16384, 4096, 8192, 1024, 2048, 256, 512};
        for (unsigned j = 0; j < 8; ++j)
            if (held & digital[j]) report[0] |= uint8_t(1u << j);
        const unsigned analog[]{1, 2, 8, 16, 4, 32};
        for (unsigned j = 0; j < 6; ++j) report[2 + j] = held & analog[j] ? 255 : 0;
        auto axes = input.sticks[i];
        for (unsigned j = 0; j < 2; ++j)
        {
            report[8 + j] = input.triggers[i][j];
            if (!report[8 + j] && (held & (64u << j))) report[8 + j] = 255;
        }
        if (i == 0)
        {
            if (wheel_state.present[0]) axes[0] = static_cast<int16_t>(wheel_state.axes[0] * 32767);
            if (wheel_state.present[1]) report[9] = static_cast<uint8_t>(wheel_state.axes[1] * 255);
            if (wheel_state.present[2]) report[8] = static_cast<uint8_t>(wheel_state.axes[2] * 255);
            // Use the same Xbox X control as the wheel handbrake button.
            if (wheel_state.present[4])
                report[4] = (std::max)(report[4], static_cast<uint8_t>(wheel_state.axes[4] * 255));
        }
        for (unsigned j = 0; j < 4; ++j)
        {
            // SDL Y increases down; Xbox thumbstick Y increases up.
            int16_t axis = axes[j];
            if (j & 1) axis = static_cast<int16_t>((std::min)(32767, -int(axis)));
            std::memcpy(report.data() + 10 + j * 2, &axis, 2);
        }
        if (i == 0)
        {
            const auto now = SDL_GetTicks();
            const bool ps5_haptics = renderer && sgt::host::renderer_ps5_haptics(renderer);
            ps5_available = gamepad && SDL_GetGamepadType(gamepad) == SDL_GAMEPAD_TYPE_PS5 &&
                            ps5_haptics && !input.wheel().rumble_wheel();
            const bool photo_active = photo_mode && photo_mode->is_active();
            const bool active_drive = !photo_active && vehicle_tick && now - vehicle_tick < 120;
            if (ps5_available && (focused || verify_camera) && active_drive)
            {
                if (!ps5_driving || now - feedback_tick >= 16)
                {
                    input.gamepad_feedback(0, true, original_low / 65535.f, original_high / 65535.f,
                        report[9] / 255.f, report[8] / 255.f, rpm_fraction, speed_fraction, tire_slip,
                        impact_pulse, current_gear, ps5_driving ? (now - feedback_tick) * .001f : .016f);
                    impact_pulse = 0;
                    feedback_tick = now;
                    ps5_driving = true;
                }
            }
            else if (ps5_driving)
            {
                input.release_ps5_feedback(0);
                if (gamepad && SDL_GetGamepadType(gamepad) == SDL_GAMEPAD_TYPE_PS5)
                {
                    if ((focused || verify_camera) && !ps5_haptics && active_drive)
                        SDL_RumbleGamepad(gamepad, original_low, original_high, SDL_HAPTIC_INFINITY);
                    else
                        SDL_RumbleGamepad(gamepad, 0, 0, 0);
                }
                ps5_driving = false;
            }
            if (wheel_ffb_available && (focused || verify_camera) && active_drive)
            {
                input.wheel().feedback(wheel_state.axes[0], wheel_speed_mps, tire_slip, impact_pulse);
                if (!ps5_available) impact_pulse = 0;
                wheel_ffb_active = true;
            }
            else if (wheel_ffb_active)
            {
                input.wheel().stop_constant_feedback();
                wheel_ffb_active = false;
            }
        }
        if (i == 0 && photo_mode)
        {
            photo_mode->sample_gamepad(report, focused && !exit_prompt);
            photo_mode->mask_guest_input(report);
        }
        if (i == 0 && paint_studio)
        {
            const bool photo_active = photo_mode && photo_mode->is_active();
            paint_studio->sample_gamepad(report, focused && !exit_prompt, photo_active);
            paint_studio->mask_guest_input(report, photo_active);
        }
        if (exit_prompt)
        {
            // Only Start, Back, A, B and Y belong to the desktop confirmation.
            report[0] &= 0x30;
            report[4] = 0;
            std::fill(report.begin() + 6, report.end(), 0);
        }
        if (report != pad.report) { pad.report = report; ++pad.packet; }
    }
    const auto port0_report = ports[0].report;
    auto* host_qol = qol;
    guard.unlock();
    if (host_qol) host_qol->sample_host(port0_report, focused);
}

uint32_t XboxInput::dispatch(Cpu& c, std::ostream& log)
{
    std::unique_lock guard(lock);
    const auto sp = c.r[4], first = c.rd32(sp + 4);
    unsigned cleanup = 0;
    constexpr uint32_t gamepad_type = 0x2915dc;
    switch (c.eip)
    {
    case 0x29273e: // XInitDevices
        log << "Xbox XInitDevices: SDL controller port mask " << mask << ".\n";
        cleanup = 8;
        break;
    case 0x292743: // XGetDevices
        c.r[0] = first == gamepad_type ? mask : 0;
        if (first == gamepad_type) inserted = removed = 0;
        cleanup = 4;
        break;
    case 0x292765: // XGetDeviceChanges
        c.wr32(c.rd32(sp + 8), first == gamepad_type ? inserted : 0);
        c.wr32(c.rd32(sp + 12), first == gamepad_type ? removed : 0);
        c.r[0] = first == gamepad_type && (inserted || removed);
        if (first == gamepad_type) inserted = removed = 0;
        cleanup = 12;
        break;
    case 0x2927d2: // XInputOpen
    {
        const auto port = c.rd32(sp + 8);
        if (c.rd32(sp + 16)) return c.stop(c.eip, "Custom Xbox input polling parameters");
        c.r[0] = 0;
        if (first == gamepad_type && port < ports.size() && c.rd32(sp + 12) == 0 && ports[port].connected)
        {
            handles.emplace(next_handle, port);
            c.r[0] = next_handle++;
        }
        cleanup = 16;
        break;
    }
    case 0x292828: // XInputClose
        handles.erase(first);
        cleanup = 4;
        break;
    default:
    {
        const auto found = handles.find(first);
        const auto out = c.rd32(sp + 8);
        cleanup = 8;
        c.r[0] = 1167; // ERROR_DEVICE_NOT_CONNECTED
        if (found == handles.end()) break;
        const auto port = found->second;
        const auto& pad = ports[port];
        c.r[0] = 0;
        if (c.eip == 0x292834) // XInputGetCapabilities, packed SDK 5659 layout
        {
            std::memset(c.host(out), 0, 25);
            c.wr8(out, 1); // standard gamepad
            c.wr16(out + 3, 0xff);
            std::memset(c.host(out + 5), 0xff, 16);
            if (pad.vibration) c.wr32(out + 21, UINT32_MAX);
        }
        else if (c.eip == 0x292a0c) // XInputGetState
        {
            uint32_t packet = pad.packet;
            auto report = pad.report;
            auto* host_qol = qol;
            guard.unlock();
            if (host_qol) host_qol->mask_guest_input(port, report);
            c.wr32(out, packet);
            std::memcpy(c.host(out + 4), report.data(), report.size());
        }
        else // XInputSetState
        {
            if (c.rd32(out + 4)) return c.stop(c.eip, "Xbox feedback completion event");
            struct Motors { sgt::host::GameInput& input; unsigned port; uint16_t low, high; bool ok; };
            Motors motors{input, port, c.rd16(out + 66), c.rd16(out + 68), false};
            if (port == 0)
            {
                original_low = motors.low;
                original_high = motors.high;
                if (ps5_driving) { c.wr32(out, 0); break; }
            }
            const auto rumble = [](void* data) {
                auto& m = *static_cast<Motors*>(data);
                if (!m.port && m.input.wheel().set_xbox_motors(m.low, m.high))
                    m.ok = true;
                else if (auto* pad = m.input.gamepad(m.port))
                    m.ok = SDL_RumbleGamepad(pad, m.low, m.high, SDL_HAPTIC_INFINITY);
            };
            guard.unlock();
            if (!SDL_RunOnMainThread(rumble, &motors, true) || !motors.ok) c.r[0] = 50;
            c.wr32(out, c.r[0]);
        }
        break;
    }
    }
    const auto caller = c.pop32();
    c.r[4] += cleanup;
    return caller;
}

void XboxInput::race_results(Cpu& c, std::ostream& log)
{
    const auto task = c.r[1], phase = c.rd32(task + 4);
    if (phase == 0)
    {
        retry_task = 0;
        retry_button_down = false;
        if ((c.rd32(0x4e4300) & 0x200) || c.rd32(0x52326c) == 5 || !c.rd32(0x523270)) return;
        retry_task = task;
        const auto* career = c.host(0x4e4328);
        career_before_race.assign(career, career + sgt::host::xbox_career_payload_size);
        return;
    }
    if (task != retry_task || phase != 9) return;
    const auto reason = c.rd32(task + 0x1c), remaining = c.rd32(task + 8), hz = c.rd32(0x4e4320);
    if ((reason != 1 && reason != 7 && reason != 11) || remaining > 30 * hz || remaining <= hz) return;
    bool enabled, pressed;
    {
        std::lock_guard guard(lock);
        enabled = retry_enabled;
        pressed = enabled && ports[0].report[4];
    }
    if (qol && enabled) qol->set_action_prompt("quick_retry", true, SDL_GetTicks());
    if (pressed && !retry_button_down)
    {
        std::memcpy(c.host(0x4e4328), career_before_race.data(), career_before_race.size());
        // 0x1252b0 handles reason 4 by tearing down the race and returning
        // this same coordinator to phase zero, before its parent pays prizes.
        c.wr32(task + 0x1c, 4);
        c.wr32(task + 8, hz + 1);
        retried_results = true;
        log << "Results retry discarded the attempt and requested the original race restart.\n" << std::flush;
    }
    retry_button_down = pressed;
}

std::pair<bool, bool> XboxInput::backup_controls()
{
    std::lock_guard guard(lock);
    return {backups_enabled, ports[0].report[5] != 0};
}

