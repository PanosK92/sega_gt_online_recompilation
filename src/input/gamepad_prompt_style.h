#pragma once
#include <SDL3/SDL.h>

namespace sgt::host
{
enum class PromptStyle
{
    keyboard,
    playstation,
    xbox,
    nintendo
};

inline PromptStyle gamepad_prompt_style(SDL_Gamepad* pad)
{
    // SDL's type includes Steam Input's physical controller when available.
    // Generic and third-party pads can still advertise their face legends.
    switch (SDL_GetGamepadType(pad))
    {
    case SDL_GAMEPAD_TYPE_PS3:
    case SDL_GAMEPAD_TYPE_PS4:
    case SDL_GAMEPAD_TYPE_PS5:
        return PromptStyle::playstation;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
        return PromptStyle::nintendo;
    default:
        switch (SDL_GetGamepadButtonLabel(pad, SDL_GAMEPAD_BUTTON_SOUTH))
        {
        case SDL_GAMEPAD_BUTTON_LABEL_CROSS: return PromptStyle::playstation;
        case SDL_GAMEPAD_BUTTON_LABEL_B: return PromptStyle::nintendo;
        default: return PromptStyle::xbox;
        }
    }
}
} // namespace sgt::host
