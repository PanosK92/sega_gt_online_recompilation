#pragma once
#include <SDL3/SDL.h>
#include <array>
#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <cmath>
#include <set>
#include "input/ps5_feedback.h"
#include "app/graphics_settings.h"
#include "render/controller_icons.h"
#include "input/wheel_input.h"

namespace sgt::host
{
// Game bits from 0x1761c0. SDL uses positional face buttons on DualSense.
inline std::uint32_t game_button(SDL_GamepadButton button)
{
    switch (button)
    {
    case SDL_GAMEPAD_BUTTON_SOUTH:
        return 1; // Xbox A / PS Cross
    case SDL_GAMEPAD_BUTTON_EAST:
        return 2; // B / Circle
    case SDL_GAMEPAD_BUTTON_WEST:
        return 8; // X / Square
    case SDL_GAMEPAD_BUTTON_NORTH:
        return 16; // Y / Triangle
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER:
        return 32; // White / L1
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER:
        return 4; // Black / R1
    case SDL_GAMEPAD_BUTTON_LEFT_STICK:
        return 256;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK:
        return 512;
    case SDL_GAMEPAD_BUTTON_START:
        return 1024; // Options
    case SDL_GAMEPAD_BUTTON_BACK:
        return 2048; // Create
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT:
        return 4096;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:
        return 8192;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN:
        return 16384;
    case SDL_GAMEPAD_BUTTON_DPAD_UP:
        return 32768;
    default:
        return 0;
    }
}

inline std::uint32_t keyboard_button(SDL_Keycode key)
{
    switch (key)
    {
    case SDLK_RETURN:
    case SDLK_SPACE:
        return 1024;
    case SDLK_BACKSPACE:
        return 2048;
    case SDLK_J:
        return 1;
    case SDLK_K:
        return 2;
    case SDLK_U:
        return 8;
    case SDLK_I:
        return 16;
    case SDLK_Q:
        return 32;
    case SDLK_E:
        return 4;
    case SDLK_Z:
        return 64;
    case SDLK_C:
        return 128;
    case SDLK_F:
        return 256;
    case SDLK_G:
        return 512;
    case SDLK_A:
    case SDLK_LEFT:
        return 4096;
    case SDLK_D:
    case SDLK_RIGHT:
        return 8192;
    case SDLK_S:
    case SDLK_DOWN:
        return 16384;
    case SDLK_W:
    case SDLK_UP:
        return 32768;
    default:
        return 0;
    }
}

// Native input storage; title Start and first-run A/Start confirm are connected.
class GameInput
{
    WheelInput wheel_;
    unsigned wheel_bits_ = 0;
    std::array<SDL_Gamepad*, 4> pads_{};
    SDL_Gamepad* prompt_pad_ = nullptr;
    std::array<std::uint32_t, 4> pad_bits_{};
    std::set<SDL_Keycode> keys_;
    std::uint32_t keyboard_ = 0;
    std::array<Ps5FeedbackState, 4> ps5_feedback_{};
    std::array<Ps5EffectPacket, 4> ps5_packets_{};
    std::array<std::array<Uint8, 2>, 4> ps5_rumble_{};
    std::array<Uint64, 4> ps5_next_packet_{}, ps5_next_rumble_{}, ps5_rumble_lease_{};
    std::array<bool, 4> ps5_active_{}, ps5_rumble_sent_{}, ps5_warned_{};

    bool raw_wheel_binding(SDL_JoystickID id) const
    {
        const auto& settings = wheel_settings();
        if (!settings.enabled)
            return false;
        const auto key = wheel_.device_key(id);
        if (key.empty())
            return false;
        for (const auto& binding : settings.axes)
            if (binding.index >= 0 && binding.device == key)
                return true;
        for (const auto& binding : settings.buttons)
            if (binding.index >= 0 && binding.device == key)
                return true;
        return false;
    }

    void stop_ps5(unsigned port)
    {
        if (pads_[port] && ps5_active_[port])
        {
            const auto off = ps5_trigger_packet(0, 0, 0, 0, 0);
            if (!SDL_SendGamepadEffect(pads_[port], off.data(), int(off.size())))
                return; // Retry release on the next stop call.
        }
        ps5_active_[port] = false;
        ps5_rumble_sent_[port] = false;
        ps5_feedback_[port] = {};
        ps5_packets_[port] = {};
        ps5_rumble_[port] = {};
        ps5_next_packet_[port] = 0;
        ps5_next_rumble_[port] = 0;
        ps5_rumble_lease_[port] = 0;
    }

    void select_prompts(SDL_Gamepad* pad)
    {
        prompt_pad_ = pad;
        active_prompt_style = pad ? gamepad_prompt_style(pad) : PromptStyle::keyboard;
    }

    void add(SDL_JoystickID id)
    {
        if (SDL_GetJoystickTypeForID(id) == SDL_JOYSTICK_TYPE_WHEEL || raw_wheel_binding(id))
            return;
        for (auto* p : pads_)
            if (p && SDL_GetGamepadID(p) == id)
                return;
        for (auto& p : pads_)
            if (!p)
            {
                p = SDL_OpenGamepad(id);
                if (p)
                {
                    // Prefer the first port until another pad is actually used.
                    if (!prompt_pad_)
                        select_prompts(p);
                    std::printf(
                        "Controller connected: %s (Start and positional face buttons mapped).\n",
                        SDL_GetGamepadName(p));
                }
                return;
            }
    }

public:
    // Raw SDL stick axes (positive Y down); the driving adapter applies its deadzone.
    std::array<std::array<Sint16, 4>, 4> sticks{};
    std::array<std::array<std::uint8_t, 2>, 4> triggers{};

    explicit GameInput(const std::array<SDL_JoystickID, 4>& preferred_ports = {})
    {
        for (auto id : preferred_ports)
            if (id) add(id);
        int n = 0;
        auto* ids = SDL_GetGamepads(&n);
        if (ids)
        {
            for (int i = 0; i < n; ++i)
                add(ids[i]);
            SDL_free(ids);
        }
    }

    explicit GameInput(SDL_JoystickID only) : wheel_(false, only)
    {
        add(only);
    }

    ~GameInput()
    {
        stop_rumble();

        for (auto* p : pads_)
            if (p)
                SDL_CloseGamepad(p);
    }

    GameInput(const GameInput&) = delete;
    GameInput& operator=(const GameInput&) = delete;

    SDL_Gamepad* gamepad(unsigned port) const { return pads_.at(port); }

    std::uint32_t held(unsigned port) const
    {
        return pad_bits_[port] | (port == 0 ? keyboard_ | wheel_bits_ : 0);
    }

    bool key_held(SDL_Keycode key) const
    {
        return keys_.count(key) != 0;
    }

    bool user_input_active(unsigned port) const
    {
        if (!port)
        {
            const auto state = wheel_.state();
            for (float axis : state.axes)
                if (std::abs(axis) > .05f)
                    return true;
        }
        if (held(port) || (port == 0 && !keys_.empty()))
            return true;
        for (const auto axis : sticks[port])
            if (std::abs(int(axis)) > 6000)
                return true;
        return triggers[port][0] > 30 || triggers[port][1] > 30;
    }

    bool rumble(unsigned port, float low, float high)
    {
        if (port >= pads_.size() || !pads_[port])
            return false;
        const auto motor = [](float v)
        {
            return Uint16((std::isfinite(v) ? std::clamp(v, 0.f, 1.f) : 0.f) * 65535);
        };
        // Short leases stop vibration even if the simulation stalls. SDL's
        // DualSense HID driver handles USB and Bluetooth output reports.
        return SDL_RumbleGamepad(pads_[port], motor(low), motor(high), 100);
    }

    void driving_feedback(unsigned port, bool enhanced, float low, float high, float throttle,
                          float brake, float rpm, float speed, float slip, float impact,
                          unsigned gear, float seconds)
    {
        if (!port)
            wheel_.feedback(wheel_.state().axes[0], speed * 60.f, slip, impact);
        gamepad_feedback(port, enhanced, low, high, throttle, brake, rpm, speed, slip, impact, gear, seconds);
    }

    void release_ps5_feedback(unsigned port) { stop_ps5(port); }

    void gamepad_feedback(unsigned port, bool enhanced, float low, float high, float throttle,
                          float brake, float rpm, float speed, float slip, float impact,
                          unsigned gear, float seconds)
    {
        if (port >= pads_.size() || !pads_[port])
            return;
        if (!enhanced || SDL_GetGamepadType(pads_[port]) != SDL_GAMEPAD_TYPE_PS5)
        {
            stop_ps5(port);
            rumble(port, low, high);
            return;
        }
        const auto motors = ps5_feedback_[port].update(low, high, throttle, rpm, speed, slip,
                                                       impact, gear, seconds);
        const auto now = SDL_GetTicks();
        const auto level_byte = [](float v)
        {
            return Uint8(std::lround((std::isfinite(v) ? std::clamp(v, 0.f, 1.f) : 0.f) * 255.f));
        };
        const std::array<Uint8, 2> level{level_byte(motors[0]), level_byte(motors[1])};
        const bool send_rumble = !ps5_rumble_sent_[port] ||
                                 (level != ps5_rumble_[port] && now >= ps5_next_rumble_[port]) ||
                                 ((level[0] || level[1]) && now >= ps5_rumble_lease_[port]);
        if (send_rumble)
        {
            // Keep combined rumble + trigger HID output well below SDL's 10 ms HIDAPI rumble thread ceiling.
            SDL_RumbleGamepad(pads_[port], Uint16(level[0]) * 0x101u, Uint16(level[1]) * 0x101u,
                              (level[0] || level[1]) ? 250 : 0);
            ps5_rumble_[port] = level;
            ps5_rumble_sent_[port] = true;
            ps5_next_rumble_[port] = now + 33;
            ps5_rumble_lease_[port] = now + 100;
        }
        const auto packet = ps5_trigger_packet(throttle, brake, rpm, speed, slip);
        if (now < ps5_next_packet_[port] || (ps5_active_[port] && packet == ps5_packets_[port]))
            return;
        ps5_next_packet_[port] = now + 33; // At most 30 trigger writes per second.
        // Track attempted effects too, so teardown always attempts a release.
        ps5_active_[port] = true;
        if (SDL_SendGamepadEffect(pads_[port], packet.data(), int(packet.size())))
            ps5_packets_[port] = packet;
        else
        {
            ps5_next_packet_[port] = now + 1000;
            if (!ps5_warned_[port])
            {
                ps5_warned_[port] = true;
                std::fprintf(stderr, "DualSense adaptive triggers unavailable: %s\n",
                             SDL_GetError());
            }
        }
    }

    void stop_rumble()
    {
        wheel_.stop_feedback();
        for (unsigned i = 0; i < pads_.size(); ++i)
            if (pads_[i])
            {
                stop_ps5(i);
                SDL_RumbleGamepad(pads_[i], 0, 0, 0);
            }
    }

    void event(const SDL_Event& e, std::array<std::uint32_t, 4>& edges)
    {
        if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_F12)
        {
            if (!e.key.repeat)
                if (auto* window = SDL_GetWindowFromID(e.key.windowID))
                    if (auto* renderer = SDL_GetRenderer(window))
                        SDL_SetBooleanProperty(SDL_GetRendererProperties(renderer), "sgt.photo_requested", true);
            return;
        }
        if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_G && (e.key.mod & SDL_KMOD_CTRL) &&
            !(e.key.mod & (SDL_KMOD_SHIFT | SDL_KMOD_ALT | SDL_KMOD_GUI)))
        {
            if (!e.key.repeat)
                request_graphics_toggle();
            return; // Do not send the shortcut's G press to gameplay as a stick click.
        }
        if (e.type == SDL_EVENT_KEY_DOWN && keyboard_button(e.key.key))
            select_prompts(nullptr);
        if (e.type == SDL_EVENT_GAMEPAD_REMAPPED || e.type == SDL_EVENT_GAMEPAD_STEAM_HANDLE_UPDATED)
        {
            if (prompt_pad_ && SDL_GetGamepadID(prompt_pad_) == e.gdevice.which &&
                active_prompt_style != PromptStyle::keyboard)
                select_prompts(prompt_pad_);
        }
        std::array<std::uint32_t, 4> before{};

        for (unsigned i = 0; i < 4; ++i)
            before[i] = held(i);
        wheel_.event(e);
        wheel_bits_ = wheel_.state().bits;
        if (e.type == SDL_EVENT_GAMEPAD_ADDED)
            add(e.gdevice.which);
        if (e.type == SDL_EVENT_GAMEPAD_REMOVED)
            for (unsigned i = 0; i < 4; ++i)
                if (pads_[i] && SDL_GetGamepadID(pads_[i]) == e.gdevice.which)
                {
                    const bool replace_prompts = pads_[i] == prompt_pad_;
                    stop_ps5(i);
                    SDL_RumbleGamepad(pads_[i], 0, 0, 0);
                    SDL_CloseGamepad(pads_[i]);
                    pads_[i] = nullptr;
                    if (replace_prompts)
                    {
                        prompt_pad_ = nullptr;
                        if (active_prompt_style != PromptStyle::keyboard)
                        {
                            const auto next = std::find_if(pads_.begin(), pads_.end(),
                                [](SDL_Gamepad* pad) { return pad && SDL_GamepadConnected(pad); });
                            select_prompts(next == pads_.end() ? nullptr : *next);
                        }
                    }
                    pad_bits_[i] = 0;
                    sticks[i] = {};
                    triggers[i] = {};
                    ps5_active_[i] = ps5_rumble_sent_[i] = ps5_warned_[i] = false;
                    ps5_feedback_[i] = {};
                    ps5_packets_[i] = {};
                    ps5_rumble_[i] = {};
                    ps5_next_packet_[i] = 0;
                    ps5_next_rumble_[i] = 0;
                    ps5_rumble_lease_[i] = 0;
                }
        if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST)
        {
            stop_rumble();
            keys_.clear();
            keyboard_ = 0;
        }
        if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat)
            keys_.insert(e.key.key);
        if (e.type == SDL_EVENT_KEY_UP)
            keys_.erase(e.key.key);
        if (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP)
        {
            keyboard_ = 0;

            for (auto key : keys_)
                keyboard_ |= keyboard_button(key);
        }
        if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP)
            for (unsigned i = 0; i < 4; ++i)
                if (pads_[i] && SDL_GetGamepadID(pads_[i]) == e.gbutton.which &&
                    !raw_wheel_binding(e.gbutton.which))
                {
                    if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)
                        select_prompts(pads_[i]);
                    auto bit = game_button(SDL_GamepadButton(e.gbutton.button));
                    if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)
                        pad_bits_[i] |= bit;
                    else
                        pad_bits_[i] &= ~bit;
                }
        if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION)
            for (unsigned i = 0; i < 4; ++i)
                if (pads_[i] && SDL_GetGamepadID(pads_[i]) == e.gaxis.which &&
                    !raw_wheel_binding(e.gaxis.which))
                {
                    if ((prompt_pad_ != pads_[i] || active_prompt_style == PromptStyle::keyboard) &&
                        (e.gaxis.axis >= 4 ? e.gaxis.value > 3000 : std::abs(int(e.gaxis.value)) > 12000))
                        select_prompts(pads_[i]);
                    if (e.gaxis.axis < 4)
                        sticks[i][e.gaxis.axis] = e.gaxis.value;
                    else if (e.gaxis.axis < 6)
                    {
                        const unsigned index = e.gaxis.axis - 4;
                        const auto value = std::uint8_t(
                            e.gaxis.value <= 0 ? 0 : std::uint32_t(e.gaxis.value) * 255 / 32767);
                        triggers[i][index] = value;
                        const unsigned bit = 64u << index;
                        if (value > 30)
                            pad_bits_[i] |= bit;
                        else
                            pad_bits_[i] &= ~bit;
                    }
                }
        for (unsigned i = 0; i < 4; ++i)
            edges[i] |= held(i) & ~before[i];
    }

    WheelInput& wheel()
    {
        return wheel_;
    }

    const WheelInput& wheel() const
    {
        return wheel_;
    }

    void refresh_wheel(std::array<std::uint32_t, 4>& edges)
    {
        const auto before = held(0);
        wheel_bits_ = wheel_.state().bits;
        for (unsigned i = 0; i < pads_.size(); ++i)
            if (pads_[i] && raw_wheel_binding(SDL_GetGamepadID(pads_[i])))
            {
                pad_bits_[i] = 0;
                sticks[i] = {};
                triggers[i] = {};
                stop_ps5(i);
            }
        if (!wheel_settings().enabled || !wheel_settings().force_feedback)
            wheel_.stop_feedback();
        edges[0] |= held(0) & ~before;
    }
};
} // namespace sgt::host
