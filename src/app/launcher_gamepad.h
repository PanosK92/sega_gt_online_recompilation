#pragma once
#include "app/package_paths.h"
#include "app/runtime_bundle.h"
#include "input/gamepad_prompt_style.h"
#include "recompilation_launcher.h"
#include <SDL3/SDL.h>
#ifdef _WIN32
#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>
#include <delayimp.h>
#endif
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

namespace sgt::host
{
// The native Windows launcher has no SDL window or event loop. Poll SDL devices
// directly on both platforms and release them before the child takes ownership.
class LauncherGamepads
{
    using Button = recompilation_launcher::PadButton;
    using Input = recompilation_launcher::PadInput;
    struct Device
    {
        SDL_Gamepad* pad = nullptr;
        Button held = Button::none;
        Uint64 repeat_at = 0;
        bool ready = false;
    };
    std::array<Device, 4> devices{};
    SDL_Gamepad* current = nullptr;
    bool initialized = false, failed = false;
#ifdef _WIN32
    HMODULE runtime = nullptr;
#endif

    static Button read(SDL_Gamepad* pad)
    {
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_SOUTH)) return Button::confirm;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_EAST)) return Button::back;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_START)) return Button::play;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) return Button::previous;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) return Button::next;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_UP)) return Button::up;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_DOWN)) return Button::down;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT)) return Button::left;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) return Button::right;
        const int x = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX);
        const int y = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
        if (std::abs(x) > 18000 && std::abs(x) > std::abs(y)) return x < 0 ? Button::left : Button::right;
        if (std::abs(y) > 18000) return y < 0 ? Button::up : Button::down;
        return Button::none;
    }

    void open()
    {
#ifdef _WIN32
        ensure_runtime_bundle(true);
        runtime = LoadLibraryExW((cache_directory() / "SDL3.dll").c_str(), nullptr,
                                 LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!runtime)
            throw std::runtime_error("Cannot load SDL3 for launcher gamepads");
        SDL_SetMainReady();
#endif
        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD))
            throw std::runtime_error(SDL_GetError());
        initialized = true;
    }

    void close()
    {
        for (auto& device : devices)
            if (device.pad)
            {
                SDL_CloseGamepad(device.pad);
                device = {};
            }
        current = nullptr;
#ifdef _WIN32
        if (runtime)
        {
            SDL_Quit();
            // Release both the delay import and our explicit LoadLibrary handle for Clear.
            __FUnloadDelayLoadedDLL2("SDL3.dll");
            FreeLibrary(runtime);
            runtime = nullptr;
        }
#else
        if (initialized)
            SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
#endif
        initialized = false;
    }

public:
    ~LauncherGamepads() { close(); }

    Input poll(bool active, SDL_JoystickID only = 0)
    {
        if (!active)
        {
            close();
            return {};
        }
        if (failed) return {};
        if (!initialized)
        {
            try
            {
                open();
            }
            catch (const std::exception& e)
            {
                std::fprintf(stderr, "Launcher gamepads unavailable: %s\n", e.what());
                failed = true;
                close();
                return {};
            }
        }
        SDL_UpdateGamepads();
#ifdef _WIN32
        // SDL processes device additions and remaps during the update. The Win32
        // window has no SDL_PollEvent loop to consume the queued notifications.
        SDL_FlushEvents(SDL_EVENT_JOYSTICK_AXIS_MOTION, SDL_EVENT_GAMEPAD_STEAM_HANDLE_UPDATED);
#endif
        for (auto& d : devices)
            if (d.pad && !SDL_GamepadConnected(d.pad))
            {
                if (current == d.pad) current = nullptr;
                SDL_CloseGamepad(d.pad);
                d = {};
            }
        int count = 0;
        auto* ids = SDL_GetGamepads(&count);
        for (int i = 0; i < count; ++i)
        {
            if ((only && ids[i] != only) || SDL_GetGamepadFromID(ids[i]) ||
                SDL_GetJoystickTypeForID(ids[i]) == SDL_JOYSTICK_TYPE_WHEEL)
                continue;
            const auto slot = std::find_if(devices.begin(), devices.end(), [](const Device& d) { return !d.pad; });
            if (slot == devices.end()) break;
            slot->pad = SDL_OpenGamepad(ids[i]);
        }
        SDL_free(ids);

        Input result;
        const auto now = SDL_GetTicks();
        for (auto& d : devices)
        {
            if (!d.pad) continue;
            if (!current) current = d.pad;
            const auto button = read(d.pad);
            // Require a release after hotplug or returning from the game. Never auto-repeat Play.
            if (button == Button::none) d.ready = true;
            const bool repeat = button >= Button::up && now >= d.repeat_at;
            if (d.ready && button != Button::none && (button != d.held || repeat))
            {
                current = d.pad;
                result.pressed = button;
                d.repeat_at = now + (button == d.held ? 100 : 400);
            }
            d.held = button;
        }
        if (current)
        {
            const auto style = gamepad_prompt_style(current);
            result.confirm = style == PromptStyle::playstation ? L'\u00d7' : style == PromptStyle::nintendo ? L'B' : L'A';
        }
        return result;
    }

    void verify()
    {
        open();
        SDL_VirtualJoystickDesc desc{};
        SDL_INIT_INTERFACE(&desc);
        desc.name = "Launcher input test";
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        const auto id = SDL_AttachVirtualJoystick(&desc);
        if (!id) throw std::runtime_error(SDL_GetError());
        poll(true, id);
        auto* stick = SDL_GetJoystickFromID(id);
        if (!stick || !SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_SOUTH, true) ||
            poll(true, id).pressed != Button::confirm || poll(true, id).pressed != Button::none ||
            !SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_SOUTH, false) ||
            poll(true, id).pressed != Button::none ||
            !SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, true) ||
            poll(true, id).pressed != Button::next || !SDL_DetachVirtualJoystick(id) || poll(true, id).confirm)
            throw std::runtime_error("Launcher gamepad button or hotplug check failed");
        poll(false);
#ifdef _WIN32
        if (GetModuleHandleW(L"SDL3.dll"))
            throw std::runtime_error("Launcher retained the cached SDL library");
#endif
        std::puts("Launcher gamepad verification passed.");
    }
};
} // namespace sgt::host
