#include "render/controller_icons.h"
#include "render/ui_layout.h"
#include "render/ui_text.h"
#include <array>
#include <cmath>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace sgt::host
{
ControllerLabels controller_labels(PromptStyle style)
{
    switch (style)
    {
    case PromptStyle::keyboard:
        return {"J", "K", "U", "I", "Q", "E", "Z", "C", "F", "G", "Enter", "Backspace"};
    case PromptStyle::nintendo:
        return {"B", "A", "Y", "X", "L", "R", "ZL", "ZR", "LS", "RS", "+", "-"};
    case PromptStyle::playstation:
        return {"Cross", "Circle", "Square", "Triangle", "L1", "R1", "L2", "R2", "L3", "R3", "Options", "Share"};
    default:
        return {"A", "B", "X", "Y", "LB", "RB", "LT", "RT", "LS", "RS", "Menu", "View"};
    }
}

PromptStyle controller_prompt_style(SDL_Renderer* renderer)
{
    const auto style = active_prompt_style.load();
    if (style == PromptStyle::keyboard || !renderer || renderer_qol(renderer, "automatic_controller_prompts"))
        return style;
    return PromptStyle::xbox;
}

void draw_controller_icon(SDL_Renderer* r, SDL_FRect rect, unsigned bit, float alpha, float anchor, PromptStyle style)
{
    SDL_BlendMode previous = SDL_BLENDMODE_NONE;
    SDL_GetRenderDrawBlendMode(r, &previous);

    struct RestoreBlend
    {
        SDL_Renderer* renderer;
        SDL_BlendMode blend;

        ~RestoreBlend()
        {
            SDL_SetRenderDrawBlendMode(renderer, blend);
        }
    } restore{r, previous};

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    const float size = std::min(rect.w, rect.h);
    const float cx = rect.x + rect.w * .5f, cy = rect.y + rect.h * .5f;
    const bool playstation = style == PromptStyle::playstation;
    std::vector<SDL_Vertex> vertices;
    std::vector<int> triangles;
    const auto vertex = [&](float x, float y, SDL_FColor color)
    {
        color.a *= alpha;
        vertices.push_back({ui_point(r, {cx + x * size, cy + y * size}, anchor), color, {}});
        return int(vertices.size() - 1);
    };
    const auto flush = [&]
    {
        if (!vertices.empty() &&
            !SDL_RenderGeometry(r, nullptr, vertices.data(), int(vertices.size()), triangles.data(),
                                int(triangles.size())))
            throw std::runtime_error(SDL_GetError());
        vertices.clear();
        triangles.clear();
    };
    // Concentric gradient rings describe the clear cap, bevel and soft reflection.
    // Batch them with the symbol: no image assets or per-segment draw submissions.
    const auto ellipse =
        [&](float x, float y, float rx, float ry, SDL_FColor top, SDL_FColor bottom, float feather)
    {
        const auto shade = [&](float t)
        {
            return SDL_FColor{top.r + (bottom.r - top.r) * t, top.g + (bottom.g - top.g) * t,
                              top.b + (bottom.b - top.b) * t, top.a + (bottom.a - top.a) * t};
        };
        const int center = vertex(x, y, shade(.5f));
        const int start = int(vertices.size());
        constexpr int segments = 64;
        for (int i = 0; i <= segments; ++i)
        {
            const float angle = i * 6.2831853f / segments;
            const float dx = std::cos(angle), dy = std::sin(angle);
            auto color = shade((dy + 1) * .5f);
            vertex(x + rx * dx, y + ry * dy, color);
            color.a = 0;
            vertex(x + (rx + feather) * dx, y + (ry + feather) * dy, color);
            if (i)
            {
                const int a = start + (i - 1) * 2, b = start + i * 2;
                triangles.insert(triangles.end(), {center, a, b, a, a + 1, b + 1, a, b + 1, b});
            }
        }
    };
    const SDL_FColor white{.93f, .95f, 1, 1};
    const SDL_FColor symbol = !playstation ? white
                              : bit == 1   ? SDL_FColor{.36f, .68f, 1, 1}
                              : bit == 2   ? SDL_FColor{1, .36f, .42f, 1}
                              : bit == 8   ? SDL_FColor{1, .54f, .82f, 1}
                              : bit == 16  ? SDL_FColor{.32f, .92f, .70f, 1}
                                           : white;
    if (playstation)
    {
        // Crystal-glass dome matching Sega GT's glossy jewel button aesthetic:
        // soft drop shadow, chrome-glass outer bevel, dark translucent crystal body,
        // subtle symbol-tinted internal caustic glow, and dual upper glass reflections.
        ellipse(0, .03f, .455f, .455f, {.01f, .015f, .025f, .82f}, {.01f, .015f, .025f, .82f},
                .028f);
        ellipse(0, 0, .452f, .452f, {.86f, .91f, .98f, 1}, {.16f, .20f, .27f, 1}, .008f);
        ellipse(0, -.008f, .426f, .426f, {.07f, .09f, .13f, 1}, {.38f, .45f, .54f, 1}, .006f);
        ellipse(0, -.016f, .398f, .398f, {.29f, .35f, .44f, 1}, {.03f, .04f, .07f, 1}, .006f);
        // Subtle inner crystal-glass bounce tinted toward the PlayStation symbol color.
        const SDL_FColor caustic_top{symbol.r * .45f + .18f, symbol.g * .45f + .22f,
                                     symbol.b * .45f + .26f, 0.f};
        const SDL_FColor caustic_bot{symbol.r * .55f + .30f, symbol.g * .55f + .34f,
                                     symbol.b * .55f + .40f, .56f};
        ellipse(0, .255f, .28f, .105f, caustic_top, caustic_bot, .028f);
    }
    const auto stroke = [&](float ax, float ay, float bx, float by, SDL_FColor color)
    {
        if (playstation)
        {
            const float direction = std::atan2(by - ay, bx - ax);
            const int center = vertex((ax + bx) * .5f, (ay + by) * .5f, color);
            const int start = int(vertices.size());
            // Rounded, feathered ink edges remain clean on enlarged UI prompts.
            for (int i = 0; i <= 18; ++i)
            {
                const int point = i % 18;
                const float angle = direction + (point < 9 ? -.5f : .5f) * 3.14159265f +
                                    (point % 9) * 3.14159265f / 8;
                const float x = point < 9 ? bx : ax, y = point < 9 ? by : ay;
                const float dx = std::cos(angle), dy = std::sin(angle);
                vertex(x + dx * .031f, y + dy * .031f, color);
                auto edge = color;
                edge.a = 0;
                vertex(x + dx * .041f, y + dy * .041f, edge);
                if (i)
                {
                    const int a = start + (i - 1) * 2, b = start + i * 2;
                    triangles.insert(triangles.end(), {center, a, b, a, a + 1, b + 1, a, b + 1, b});
                }
            }
            return;
        }
        ax = cx + ax * size;
        ay = cy + ay * size;
        bx = cx + bx * size;
        by = cy + by * size;
        const float length = std::hypot(bx - ax, by - ay);
        if (length == 0)
            return;
        const float dx = -(by - ay) / length * size * .045f, dy = (bx - ax) / length * size * .045f;
        color.a *= alpha;
        SDL_Vertex v[]{{ui_point(r, {ax + dx, ay + dy}, anchor), color, {}},
                       {ui_point(r, {bx + dx, by + dy}, anchor), color, {}},
                       {ui_point(r, {bx - dx, by - dy}, anchor), color, {}},
                       {ui_point(r, {ax - dx, ay - dy}, anchor), color, {}}};
        constexpr int indices[]{0, 1, 2, 0, 2, 3};
        const int first = int(vertices.size());
        vertices.insert(vertices.end(), std::begin(v), std::end(v));
        for (int index : indices)
            triangles.push_back(first + index);
    };
    const auto circle = [&](float radius, SDL_FColor color)
    {
        if (playstation)
        {
            const int start = int(vertices.size());
            constexpr float offsets[]{-.041f, -.031f, .031f, .041f};
            for (int i = 0; i <= 64; ++i)
            {
                const float angle = i * 6.2831853f / 64;
                for (int ring = 0; ring < 4; ++ring)
                {
                    auto edge = color;
                    if (ring == 0 || ring == 3)
                        edge.a = 0;
                    vertex(std::cos(angle) * (radius + offsets[ring]),
                           std::sin(angle) * (radius + offsets[ring]), edge);
                    if (i && ring)
                    {
                        const int a = start + (i - 1) * 4 + ring - 1;
                        const int b = start + i * 4 + ring - 1;
                        triangles.insert(triangles.end(), {a, a + 1, b + 1, a, b + 1, b});
                    }
                }
            }
            return;
        }
        for (unsigned i = 0; i < 48; ++i)
        {
            const float a = i * 6.2831853f / 48, b = (i + 1) * 6.2831853f / 48;
            stroke(std::cos(a) * radius, std::sin(a) * radius, std::cos(b) * radius,
                   std::sin(b) * radius, color);
        }
    };
    if (!playstation)
    {
        // A dark cap keeps white Switch legends legible over bright menu artwork.
        ellipse(0, 0, .44f, .44f, {.16f, .19f, .24f, 1}, {.025f, .03f, .05f, 1}, .01f);
        circle(.44f, white);
        flush();
        const auto labels = controller_labels(style);
        const char* text = bit == 1      ? labels.south
                         : bit == 2      ? labels.east
                         : bit == 8      ? labels.west
                         : bit == 16     ? labels.north
                         : bit == 32     ? labels.left_shoulder
                         : bit == 4      ? labels.right_shoulder
                         : bit == 256    ? labels.left_stick
                         : bit == 512    ? labels.right_stick
                         : bit == 1024   ? labels.start
                         : bit == 2048   ? labels.back
                         : bit == 4096   ? labels.left_trigger
                                         : labels.right_trigger;
        const unsigned color = style != PromptStyle::xbox ? 0xeef2ff
                             : bit == 1                  ? 0x69c54b
                             : bit == 2                  ? 0xe95858
                             : bit == 8                  ? 0x62b5ed
                             : bit == 16                 ? 0xf2d458
                                                         : 0xeef2ff;
        const std::string_view value(text);
        const std::u16string label(value.begin(), value.end());
        const float font_size = size * (label.size() == 1 ? .68f : label.size() == 2 ? .38f : .24f);
        modern_text(r, label, cx - modern_text_width(r, label, font_size) * .5f,
                    cy - font_size * .7f, font_size, color, alpha, anchor);
        return;
    }
    if (bit == 1)
    {
        stroke(-.19f, -.19f, .19f, .19f, symbol);
        stroke(-.19f, .19f, .19f, -.19f, symbol);
    }
    else if (bit == 2)
        circle(.235f, symbol);
    else if (bit == 8)
    {
        stroke(-.20f, -.20f, .20f, -.20f, symbol);
        stroke(.20f, -.20f, .20f, .20f, symbol);
        stroke(.20f, .20f, -.20f, .20f, symbol);
        stroke(-.20f, .20f, -.20f, -.20f, symbol);
    }
    else if (bit == 16)
    {
        stroke(0, -.25f, .25f, .20f, symbol);
        stroke(.25f, .20f, -.25f, .20f, symbol);
        stroke(-.25f, .20f, 0, -.25f, symbol);
    }
    else if (bit == 1024 || bit == 2048)
    {
        for (unsigned i = 0; i < 3; ++i)
            stroke(-.19f, -.16f + i * .16f, .19f, -.16f + i * .16f, white);
        if (bit == 2048)
            stroke(-.08f, -.32f, -.08f, -.23f, white);
    }
    else
    {
        flush();
        const auto label = bit == 32     ? u"L1"
                           : bit == 4    ? u"R1"
                           : bit == 256  ? u"L3"
                           : bit == 512  ? u"R3"
                           : bit == 4096 ? u"L2"
                                         : u"R2";
        const float font_size = size * .38f;
        modern_text(r, label, cx - modern_text_width(r, label, font_size) * .5f,
                    cy - font_size * .7f, font_size, 0xeef2ff, alpha, anchor);
    }
    if (playstation)
    {
        // Glossy curved glass dome reflection + crisp jewel specular highlight over the symbol.
        ellipse(-.025f, -.215f, .335f, .155f, {.97f, .99f, 1, .64f}, {.76f, .87f, 1, .03f}, .010f);
        ellipse(-.185f, -.275f, .085f, .034f, {1, 1, 1, .90f}, {1, 1, 1, .16f}, .014f);
    }
    flush();
}

unsigned controller_art_bit(unsigned id)
{
    unsigned bit = 0;
    switch (id)
    {
    case 14532:
    case 14580:
    case 14581:
        bit = 1;
        break;
    case 14533:
    case 14582:
    case 14583:
        bit = 2;
        break;
    case 14536:
    case 14602:
    case 14603:
        bit = 8;
        break;
    case 14537:
    case 14604:
    case 14605:
        bit = 16;
        break;
    case 14534:
    case 14586:
    case 14587:
        bit = 4;
        break;
    case 14535:
    case 14598:
    case 14599:
        bit = 32;
        break;
    case 14584:
    case 14585:
        bit = 2048;
        break;
    case 14600:
    case 14601:
        bit = 1024;
        break;
    case 14588:
    case 14589:
    case 14590:
    case 14591:
    case 14592:
        bit = 4096;
        break;
    case 14593:
    case 14594:
    case 14595:
    case 14596:
    case 14597:
        bit = 8192;
        break;
    default:
        return 0;
    }
    return bit;
}

bool replace_controller_art(SDL_Renderer* r, SDL_Texture* texture, const SDL_FRect* rect,
                            double angle, float anchor)
{
    const auto style = active_prompt_style.load();
    if (!rect || angle != 0 || style == PromptStyle::keyboard)
        return false;
    const auto id =
        unsigned(SDL_GetNumberProperty(SDL_GetTextureProperties(texture), "sgt.ui_asset_id", 0));
    const auto bit = controller_art_bit(id);
    if (!bit || !renderer_qol(r, "automatic_controller_prompts")) return false;
    float alpha = 1;
    SDL_GetTextureAlphaModFloat(texture, &alpha);
    auto bounds = *rect;
    if (id >= 14532 && id <= 14537)
    {
        // These original 32x32 prompt textures have five transparent pixels on
        // every edge. Preserve that inset: replay's white/black buttons are
        // only 21 pixels apart, so filling the texture canvas overlaps them.
        bounds.x += bounds.w * (5.f / 32);
        bounds.y += bounds.h * (5.f / 32);
        bounds.w *= 22.f / 32;
        bounds.h *= 22.f / 32;
    }
    draw_controller_icon(r, bounds, bit, alpha, anchor, style);
    return true;
}
} // namespace sgt::host
