#pragma once
#include "input/gamepad_prompt_style.h"
#include <atomic>

namespace sgt::host
{
// Input runs on the main thread while the game thread records sprite bindings.
inline std::atomic<PromptStyle> active_prompt_style{PromptStyle::keyboard};

struct ControllerLabels
{
    const char *south, *east, *west, *north;
    const char *left_shoulder, *right_shoulder, *left_trigger, *right_trigger;
    const char *left_stick, *right_stick, *start, *back;
};

ControllerLabels controller_labels(PromptStyle style);
PromptStyle controller_prompt_style(SDL_Renderer* renderer);

// Compact in-memory icon markers used by existing feature hints, never written to files.
inline unsigned controller_icon_bit(char16_t c)
{
    constexpr unsigned bits[]{1, 2, 8, 16, 32, 4, 256, 512, 1024, 2048, 4096, 8192};
    return c >= 17 && c <= 28 ? bits[c - 17] : 0;
}

void draw_controller_icon(SDL_Renderer*, SDL_FRect, unsigned bit, float alpha, float anchor, PromptStyle style);
unsigned controller_art_bit(unsigned id);
bool replace_controller_art(SDL_Renderer*, SDL_Texture*, const SDL_FRect*, double angle,
                            float anchor);
} // namespace sgt::host
