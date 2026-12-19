#pragma once
#include "app/graphics_settings.h"
#include "render/ui_text.h"
#include "render/controller_icons.h"
#include <array>
#include <cmath>

namespace sgt::host
{
// Joined menu artwork must stretch as one original canvas. Scope this to drawing
// so nested menus and races keep their own layout and the 3D camera stays wide.
class OriginalUiLayout
{
    SDL_PropertiesID props_;
    bool previous_;
    bool active_ = true;

public:
    explicit OriginalUiLayout(SDL_Renderer* renderer)
        : props_(SDL_GetRendererProperties(renderer)),
          previous_(SDL_GetBooleanProperty(props_, "sgt.ui_original_layout", false))
    {
        SDL_SetBooleanProperty(props_, "sgt.ui_original_layout",
                               renderer_aspect_ratio(renderer) != AspectRatio::ultrawide_21_9);
    }

    ~OriginalUiLayout()
    {
        restore();
    }

    void restore()
    {
        if (active_)
        {
            SDL_SetBooleanProperty(props_, "sgt.ui_original_layout", previous_);
            active_ = false;
        }
    }

    OriginalUiLayout(const OriginalUiLayout&) = delete;
    OriginalUiLayout& operator=(const OriginalUiLayout&) = delete;
};

// The world uses the original anamorphic 640x480 canvas. Compensate only UI
// geometry: compensate for the actual camera aspect so physical X/Y sizes match.
// Anchors 0/320/640 retain left/center/right margins and grouped text spacing.
inline SDL_FPoint ui_point(SDL_Renderer* renderer, SDL_FPoint point, float anchor = 320)
{
    if (renderer_widescreen_ui_layout(renderer))
        point.x = anchor + (point.x - anchor) * ((4.f / 3.f) / renderer_camera_aspect(renderer));
    return point;
}

inline SDL_FRect ui_rect(SDL_Renderer* renderer, SDL_FRect rect, float anchor = 320)
{
    const auto point = ui_point(renderer, {rect.x, rect.y}, anchor);
    rect.x = point.x;
    if (renderer_widescreen_ui_layout(renderer))
        rect.w *= (4.f / 3.f) / renderer_camera_aspect(renderer);
    return rect;
}

inline bool render_ui_fill(SDL_Renderer* renderer, const SDL_FRect* rectangle, float anchor = 320)
{
    if (!rectangle)
        return SDL_RenderFillRect(renderer, nullptr);
    const auto rect = ui_rect(renderer, *rectangle, anchor);
    return SDL_RenderFillRect(renderer, &rect);
}

// Bars and panels spanning columns keep their outer margins while their
// contents retain native proportions and use their own column anchors.
inline SDL_FRect ui_span_rect(SDL_Renderer* renderer, SDL_FRect rect)
{
    const float right = ui_point(renderer, {rect.x + rect.w, rect.y}, 640).x;
    rect.x = ui_point(renderer, {rect.x, rect.y}, 0).x;
    rect.w = right - rect.x;
    return rect;
}

inline bool render_ui_span_fill(SDL_Renderer* renderer, const SDL_FRect* rectangle)
{
    if (!rectangle)
        return SDL_RenderFillRect(renderer, nullptr);
    const auto rect = ui_span_rect(renderer, *rectangle);
    return SDL_RenderFillRect(renderer, &rect);
}

inline SDL_Rect ui_clip_rect(SDL_Renderer* renderer, SDL_FRect rect, float anchor = 320)
{
    rect = ui_rect(renderer, rect, anchor);
    const int left = int(std::floor(rect.x)), top = int(std::floor(rect.y));
    return {left, top, int(std::ceil(rect.x + rect.w)) - left,
            int(std::ceil(rect.y + rect.h)) - top};
}

inline bool render_ui_texture(SDL_Renderer* renderer, SDL_Texture* texture, const SDL_FRect* source,
                              const SDL_FRect* destination, double angle = 0,
                              SDL_FlipMode flip = SDL_FLIP_NONE, float anchor = 320)
{
    if (replace_controller_art(renderer, texture, destination, angle, anchor))
        return true;
    SDL_FRect scaled_source{};
    if (source)
    {
        const float scale =
            SDL_GetFloatProperty(SDL_GetTextureProperties(texture), "sgt.ui_source_scale", 1);
        scaled_source = {source->x * scale, source->y * scale, source->w * scale,
                         source->h * scale};
        source = &scaled_source;
    }
    // Fullscreen backdrops/movie frames fill the canvas; UI content retains its
    // aspect. Null destinations are world frames and never enter the UI mapping.
    if (!destination || !renderer_widescreen_ui_layout(renderer) ||
        (destination->w >= 600 && destination->h >= 360))
        return SDL_RenderTextureRotated(renderer, texture, source, destination, angle, nullptr,
                                        flip);

    float width, height;
    SDL_FColor color;
    if (!SDL_GetTextureSize(texture, &width, &height) ||
        !SDL_GetTextureColorModFloat(texture, &color.r, &color.g, &color.b) ||
        !SDL_GetTextureAlphaModFloat(texture, &color.a))
        return false;
    const SDL_FRect src = source ? *source : SDL_FRect{0, 0, width, height};
    const auto& dst = *destination;
    const float c = float(std::cos(angle * .017453292519943295));
    const float s = float(std::sin(angle * .017453292519943295));
    const SDL_FPoint center{dst.x + dst.w * .5f, dst.y + dst.h * .5f};
    constexpr std::array<SDL_FPoint, 4> corners{{{0, 0}, {1, 0}, {1, 1}, {0, 1}}};
    std::array<SDL_Vertex, 4> vertices;
    for (unsigned i = 0; i < vertices.size(); ++i)
    {
        const auto corner = corners[i];
        const float x = (corner.x - .5f) * dst.w, y = (corner.y - .5f) * dst.h;
        const auto position =
            ui_point(renderer, {center.x + x * c - y * s, center.y + x * s + y * c}, anchor);
        const float u = (flip & SDL_FLIP_HORIZONTAL) ? 1 - corner.x : corner.x;
        const float v = (flip & SDL_FLIP_VERTICAL) ? 1 - corner.y : corner.y;
        vertices[i] = {
            position, color, {(src.x + src.w * u) / width, (src.y + src.h * v) / height}};
    }
    constexpr int indices[]{0, 1, 2, 0, 2, 3};
    return SDL_RenderGeometry(renderer, texture, vertices.data(), 4, indices, 6);
}
} // namespace sgt::host
