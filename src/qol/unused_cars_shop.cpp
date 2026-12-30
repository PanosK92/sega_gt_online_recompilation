#include "input/xbox_input.h"
#include "qol/greek_localization.h"
#include "qol/xbox_qol.h"
#include "render/xbox_graphics.h"
#include "xbox/memory.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <ostream>

namespace
{
uint32_t f32_bits(float v)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

float rd_f32(const Cpu& c, uint32_t addr)
{
    const uint32_t bits = c.rd32(addr);
    float v = 0.f;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

void enqueue_2d_sprite(Cpu& c, uint32_t tex_handle, float x, float y, float z,
                       float sx, float sy, float alpha, uint32_t flags, uint32_t rgb = 0xffffffffu)
{
    if (!tex_handle || c.rd32(0x498c30u) == 0)
        return;
    const uint32_t slot = c.rd32(0x6206f8u);
    if (slot > 0x5dbu)
        return;
    const uint32_t words[15]{
        tex_handle, f32_bits(x), f32_bits(y), f32_bits(z),
        f32_bits(sx), f32_bits(sy), 0u, 0u,
        f32_bits(1.f), f32_bits(1.f), 0u, f32_bits(alpha),
        flags, rgb, 0u
    };
    c.wr32(0x6206f8u, slot + 1u);
    const uint32_t off = slot * 0x74u;
    c.wr32(0x5f5f4cu + off, 0x5ee200u + c.rd32(0x5f5f44u) * 0x40u);
    c.wr32(0x5f5f50u + off, 0x5ee240u + c.rd32(0x620700u) * 0x40u);
    c.wr32(0x5f5f54u + off, 0x5ee240u + c.rd32(0x6206fcu) * 0x40u);
    c.wr32(0x5f5fb4u + off, 0u);
    std::memcpy(c.host(0x5f5f78u + off), words, sizeof(words));
    c.wr32(0x5f5f68u + off, 1u);
    const uint32_t zbits = words[3];
    c.wr32(0x5f5f48u + off, zbits);
    const uint32_t bucket = zbits & 0xffu;
    const uint32_t table = c.rd32(0x6288f8u);
    if (table)
    {
        c.wr32(0x5f5fb8u + off, c.rd32(table + bucket * 4u));
        c.wr32(table + bucket * 4u, 0x5f5f48u + off);
    }
}

void blend_pixel_bgra(std::vector<uint8_t>& canvas, unsigned w, unsigned h, int x, int y,
                      float r, float g, float b, float a)
{
    if (x < 0 || y < 0 || x >= int(w) || y >= int(h) || a <= 0.001f)
        return;
    a = std::clamp(a, 0.f, 1.f);
    uint8_t* dst = canvas.data() + (size_t(y) * w + size_t(x)) * 4u;
    const float da = float(dst[3]) / 255.f;
    const float out_a = a + da * (1.f - a);
    if (out_a <= 0.001f)
        return;
    const float inv = 1.f / out_a;
    const float ob = (b * a + float(dst[0]) * da * (1.f - a)) * inv;
    const float og = (g * a + float(dst[1]) * da * (1.f - a)) * inv;
    const float or_ = (r * a + float(dst[2]) * da * (1.f - a)) * inv;
    dst[0] = uint8_t(std::clamp(int(std::lround(ob)), 0, 255));
    dst[1] = uint8_t(std::clamp(int(std::lround(og)), 0, 255));
    dst[2] = uint8_t(std::clamp(int(std::lround(or_)), 0, 255));
    dst[3] = uint8_t(std::clamp(int(std::lround(out_a * 255.f)), 0, 255));
}

// Crisp razor-edged motorsport "X" emblem used for both the white maker tile badge and dark hero card.
void draw_racing_x_emblem(std::vector<uint8_t>& canvas, unsigned w, unsigned h,
                          float cx, float cy, float half_w, float half_h, bool on_white)
{
    const float thick1 = (std::max)(2.4f, half_h * 0.27f);
    const float thick2 = (std::max)(2.2f, half_h * 0.24f);
    const float gap = (std::max)(2.0f, half_h * 0.15f);
    // Sharp parallelogram blades cropped cleanly at top/bottom y = cy +/- half_h.
    const float slope1 = (half_w * 0.92f) / (std::max)(1.f, half_h);
    const float slope2 = -(half_w * 1.00f) / (std::max)(1.f, half_h);
    const float inv_n1 = 1.f / std::sqrt(1.f + slope1 * slope1);
    const float inv_n2 = 1.f / std::sqrt(1.f + slope2 * slope2);

    const auto blade_sd = [&](float px, float py, float slope, float inv_n, float thick) -> float
    {
        const float dx = px - cx;
        const float dy = py - cy;
        const float d_perp = std::abs(dx - dy * slope) * inv_n - thick;
        const float d_cap = std::abs(dy) - half_h;
        return (std::max)(d_perp, d_cap);
    };

    const int x0 = (std::max)(0, int(std::floor(cx - half_w * 1.5f)));
    const int x1 = (std::min)(int(w) - 1, int(std::ceil(cx + half_w * 1.5f)));
    const int y0 = (std::max)(0, int(std::floor(cy - half_h * 1.35f)));
    const int y1 = (std::min)(int(h) - 1, int(std::ceil(cy + half_h * 1.35f)));

    for (int y = y0; y <= y1; ++y)
    {
        for (int x = x0; x <= x1; ++x)
        {
            const float px = float(x) + 0.5f;
            const float py = float(y) + 0.5f;
            const float v = std::clamp((py - (cy - half_h)) / (2.f * half_h), 0.f, 1.f);

            // Soft studio drop shadow under emblem on the dark hero card.
            if (!on_white)
            {
                const float s1 = blade_sd(px - 5.f, py - 7.f, slope1, inv_n1, thick1);
                const float s2 = blade_sd(px - 5.f, py - 7.f, slope2, inv_n2, thick2);
                const float sh_d = (std::min)(s1, s2);
                if (sh_d < 12.f)
                {
                    const float sh = std::clamp((12.f - sh_d) / 16.f, 0.f, 1.f);
                    blend_pixel_bgra(canvas, w, h, x, y, 0.f, 0.f, 0.f, sh * 0.48f);
                }
            }

            // Primary diagonal blade (top-left -> bottom-right), clipped cleanly across the crimson slash.
            const float sd1 = blade_sd(px, py, slope1, inv_n1, thick1);
            const float d2_perp = std::abs((px - cx) - (py - cy) * slope2) * inv_n2;
            const float a1 = std::clamp((0.75f - sd1) / 1.5f, 0.f, 1.f);
            const float cut = std::clamp((d2_perp - (thick2 + gap - 0.75f)) / 1.5f, 0.f, 1.f);
            const float stroke1 = a1 * cut;
            if (stroke1 > 0.001f)
            {
                if (on_white)
                {
                    const float sheen = 1.f - v * 0.22f;
                    blend_pixel_bgra(canvas, w, h, x, y, 26.f * sheen, 32.f * sheen, 44.f * sheen, stroke1);
                }
                else
                {
                    // Brushed metallic vertical sheen with subtle specular ridge.
                    const float metal = 0.68f + 0.32f * (1.f - v) + 0.10f * std::exp(-std::pow((v - 0.25f) * 5.f, 2.f));
                    blend_pixel_bgra(canvas, w, h, x, y, 218.f * metal, 228.f * metal, 242.f * metal, stroke1);
                }
            }

            // Secondary high-speed crimson racing slash (bottom-left -> top-right).
            const float sd2 = blade_sd(px, py, slope2, inv_n2, thick2);
            const float stroke2 = std::clamp((0.75f - sd2) / 1.5f, 0.f, 1.f);
            if (stroke2 > 0.001f)
            {
                const float hi = std::exp(-std::pow((v - 0.22f) * 4.5f, 2.f)) * 24.f;
                const float r = 232.f - v * 32.f + hi;
                const float g = 62.f - v * 28.f + hi * 0.6f;
                const float b = 34.f - v * 6.f + hi * 0.3f;
                blend_pixel_bgra(canvas, w, h, x, y, r, g, b, stroke2);
            }
        }
    }
}

void blit_centered_text(std::vector<uint8_t>& canvas, unsigned w, unsigned h,
                        const char16_t* text, float cx, float cy, float max_w, float max_h,
                        uint8_t cr, uint8_t cg, uint8_t cb, float alpha,
                        bool extra_bold, bool drop_shadow)
{
    int mw = 0, mh = 0;
    std::vector<uint8_t> mask;
    if (!sgt::greek::rasterize_text_mask(text, (std::max)(24.f, max_h * 1.35f), extra_bold, mw, mh, mask))
        return;
    int mx0 = mw, my0 = mh, mx1 = -1, my1 = -1;
    for (int y = 0; y < mh; ++y)
    {
        for (int x = 0; x < mw; ++x)
        {
            if (mask[size_t(y) * mw + size_t(x)] >= 8u)
            {
                if (x < mx0) mx0 = x;
                if (y < my0) my0 = y;
                if (x > mx1) mx1 = x;
                if (y > my1) my1 = y;
            }
        }
    }
    if (mx0 > mx1 || my0 > my1)
        return;
    const float tw = float(mx1 - mx0 + 1);
    const float th = float(my1 - my0 + 1);
    const float scale = (std::min)(max_w / tw, max_h / th);
    const float dw = tw * scale;
    const float dh = th * scale;
    const float dst_x0 = cx - dw * 0.5f;
    const float dst_y0 = cy - dh * 0.5f;

    auto sample_mask = [&](float sx, float sy) -> float
    {
        if (sx < 0.f || sy < 0.f || sx > float(mw - 1) || sy > float(mh - 1))
            return 0.f;
        const int x0 = int(sx), y0 = int(sy);
        const int x1 = (std::min)(x0 + 1, mw - 1);
        const int y1 = (std::min)(y0 + 1, mh - 1);
        const float fx = sx - float(x0), fy = sy - float(y0);
        const float v00 = float(mask[size_t(y0) * mw + size_t(x0)]);
        const float v10 = float(mask[size_t(y0) * mw + size_t(x1)]);
        const float v01 = float(mask[size_t(y1) * mw + size_t(x0)]);
        const float v11 = float(mask[size_t(y1) * mw + size_t(x1)]);
        return ((v00 * (1.f - fx) + v10 * fx) * (1.f - fy) + (v01 * (1.f - fx) + v11 * fx) * fy) / 255.f;
    };

    const float sh_dx = (std::max)(1.5f, dh * 0.06f);
    const float sh_dy = (std::max)(1.5f, dh * 0.07f);
    const int ix0 = (std::max)(0, int(std::floor(dst_x0 - 2.f)));
    const int iy0 = (std::max)(0, int(std::floor(dst_y0 - 2.f)));
    const int ix1 = (std::min)(int(w) - 1, int(std::ceil(dst_x0 + dw + sh_dx + 2.f)));
    const int iy1 = (std::min)(int(h) - 1, int(std::ceil(dst_y0 + dh + sh_dy + 2.f)));

    for (int y = iy0; y <= iy1; ++y)
    {
        for (int x = ix0; x <= ix1; ++x)
        {
            if (drop_shadow)
            {
                const float ssx = float(mx0) + (float(x) - sh_dx - dst_x0) / scale;
                const float ssy = float(my0) + (float(y) - sh_dy - dst_y0) / scale;
                const float sa = sample_mask(ssx, ssy);
                if (sa > 0.005f)
                    blend_pixel_bgra(canvas, w, h, x, y, 8.f, 12.f, 18.f, sa * alpha * 0.45f);
            }
            const float sx = float(mx0) + (float(x) - dst_x0) / scale;
            const float sy = float(my0) + (float(y) - dst_y0) / scale;
            const float fa = sample_mask(sx, sy);
            if (fa > 0.005f)
                blend_pixel_bgra(canvas, w, h, x, y, float(cr), float(cg), float(cb), fa * alpha);
        }
    }
}

std::vector<uint8_t> flip_vertical_bgra(const std::vector<uint8_t>& top_down, unsigned w, unsigned h)
{
    std::vector<uint8_t> out(top_down.size());
    const size_t row_bytes = size_t(w) * 4u;
    for (unsigned y = 0; y < h; ++y)
        std::memcpy(out.data() + size_t(h - 1u - y) * row_bytes, top_down.data() + size_t(y) * row_bytes, row_bytes);
    return out;
}

std::vector<uint8_t> build_unused_badge_bgra(unsigned w, unsigned h)
{
    // Retail maker tile textures (64x32) have transparent horizontal padding outside
    // the ~45x32 white card so the red cursor bracket and drop shadow align cleanly.
    std::vector<uint8_t> canvas(size_t(w) * h * 4u, 0u);
    const unsigned x0 = (w * 15u + 50u) / 100u;
    const unsigned x1 = w - x0;
    const unsigned y0 = 0u;
    const unsigned y1 = h;
    for (unsigned y = y0; y < y1; ++y)
    {
        for (unsigned x = x0; x < x1; ++x)
        {
            uint8_t* p = canvas.data() + (size_t(y) * w + size_t(x)) * 4u;
            const bool edge = x < x0 + 2u || x + 2u >= x1 || y < y0 + 2u || y + 2u >= y1;
            const uint8_t shade = edge ? 236u : 255u;
            p[0] = shade;
            p[1] = shade;
            p[2] = shade;
            p[3] = 255u;
        }
    }
    const float card_w = float(x1 - x0);
    const float card_h = float(y1 - y0);
    draw_racing_x_emblem(canvas, w, h, float(w) * 0.5f, float(h) * 0.5f, card_w * 0.28f, card_h * 0.34f, true);
    return flip_vertical_bgra(canvas, w, h);
}

std::vector<uint8_t> build_unused_banner_bgra(unsigned w, unsigned h, bool greek)
{
    std::vector<uint8_t> canvas(size_t(w) * h * 4u, 0u);
    const char16_t* title = greek ? u"Α Κ Υ Κ Λ Ο Φ Ο Ρ Η Τ Α" : u"U N R E L E A S E D";
    blit_centered_text(canvas, w, h, title, float(w) * 0.5f, float(h) * 0.5f,
                       float(w) * 0.78f, float(h) * 0.58f, 255, 255, 255, 1.f, false, true);
    return flip_vertical_bgra(canvas, w, h);
}

std::vector<uint8_t> build_unused_hero_bgra(unsigned w, unsigned h, bool greek)
{
    std::vector<uint8_t> canvas(size_t(w) * h * 4u, 0u);
    // Hero quad is centered at x=460 (extending past x=640 on the right and tucked behind
    // the slanted metal panel on the left); u=0.525 sits dead-center in the visible right half.
    const float cx = float(w) * 0.525f;
    const float cy = float(h) * 0.44f;
    for (unsigned y = 0; y < h; ++y)
    {
        for (unsigned x = 0; x < w; ++x)
        {
            const float nx = (float(x) - cx) / float(w);
            const float ny = (float(y) - cy) / float(h);
            const float radial = std::clamp(1.f - std::sqrt(nx * nx * 1.6f + ny * ny * 1.7f), 0.f, 1.f);
            float r = 14.f + radial * 28.f;
            float g = 19.f + radial * 36.f;
            float b = 29.f + radial * 50.f;

            // Subtle diagonal studio spotlight band.
            const float diag = std::abs((float(x) / float(w)) * 0.75f + (float(y) / float(h)) * 0.65f - 0.76f);
            const float sheen = std::clamp(1.f - diag * 3.8f, 0.f, 1.f);
            r += sheen * 18.f;
            g += sheen * 24.f;
            b += sheen * 32.f;

            // Faint brushed scanlines and blueprint grid.
            if ((y % 4u) == 0u)
            {
                r += 4.f;
                g += 5.f;
                b += 6.f;
            }
            if ((x % 36u) == 0u || (y % 36u) == 0u)
            {
                r += 10.f;
                g += 15.f;
                b += 22.f;
            }

            uint8_t* p = canvas.data() + (size_t(y) * w + size_t(x)) * 4u;
            p[0] = uint8_t(std::clamp(int(std::lround(b)), 0, 255));
            p[1] = uint8_t(std::clamp(int(std::lround(g)), 0, 255));
            p[2] = uint8_t(std::clamp(int(std::lround(r)), 0, 255));
            p[3] = 255u;
        }
    }

    draw_racing_x_emblem(canvas, w, h, cx, cy, float(w) * 0.145f, float(h) * 0.145f, false);

    // Subtle crimson-silver accent divider bar below the title.
    const int bar_y0 = int(std::lround(float(h) * 0.715f));
    const int bar_y1 = (std::min)(int(h) - 1, bar_y0 + (std::max)(2, int(h / 160u)));
    const int bar_x0 = int(std::lround(cx - float(w) * 0.21f));
    const int bar_x1 = int(std::lround(cx + float(w) * 0.21f));
    for (int y = bar_y0; y <= bar_y1; ++y)
    {
        for (int x = bar_x0; x <= bar_x1; ++x)
        {
            const float t = float(x - bar_x0) / float((std::max)(1, bar_x1 - bar_x0));
            const float fade = std::sin(t * 3.14159265f);
            blend_pixel_bgra(canvas, w, h, x, y, 232.f, 70.f, 44.f, fade * 0.9f);
        }
    }

    const char16_t* heading = greek ? u"ΑΚΥΚΛΟΦΟΡΗΤΑ & ΗΜΙΤΕΛΗ" : u"UNRELEASED & UNFINISHED";
    const char16_t* subhead = greek ? u"9 ΚΟΜΜΕΝΑ ΑΥΘΕΝΤΙΚΑ ΜΟΝΤΕΛΑ" : u"9 CUT ORIGINAL MODELS";
    blit_centered_text(canvas, w, h, heading, cx, float(h) * 0.665f,
                       float(w) * 0.50f, float(h) * 0.056f, 244, 248, 255, 0.98f, true, true);
    blit_centered_text(canvas, w, h, subhead, cx, float(h) * 0.770f,
                       float(w) * 0.46f, float(h) * 0.040f, 174, 192, 218, 0.95f, false, true);
    return flip_vertical_bgra(canvas, w, h);
}

uint32_t resolve_loaded_sprite(const Cpu& c, uint32_t sprite_id)
{
    if ((c.rd32(0x5c351cu + sprite_id * 8u) & 7u) != 2u)
        return 0u;
    return c.rd32(0x5c3518u + sprite_id * 8u);
}

constexpr uint32_t k_opel_slot = 29u;
constexpr uint32_t k_unused_slot = 30u;
constexpr uint32_t k_expanded_maker_count = 31u;
// Retail Sega GT Online pic_spr_maker.zip still ships all 3 Opel dealership sprites pre-registered in default.xbe:
// 0x3b7d = new_cm_en_ope.dds (tile badge), 0x3ba7 = new_cm_ro_ope.dds (top banner), 0x3bca = pan_opel.dds (hero panel).
constexpr uint32_t k_opel_badge_sprite_id = 0x3b7du;
constexpr uint32_t k_opel_banner_sprite_id = 0x3ba7u;
constexpr uint32_t k_opel_hero_sprite_id = 0x3bcau;
constexpr uint16_t opel_models[]{91, 92};
constexpr uint16_t unused_models[]{100, 110, 131, 137, 138, 139, 140, 172, 173};

bool restored_maker(uint32_t maker)
{
    return maker == k_opel_slot || maker == k_unused_slot;
}

void restored_catalog(Cpu& c, uint32_t list, uint32_t maker, uint32_t showroom, std::ostream& log)
{
    const bool opel = maker == k_opel_slot;
    const auto* models = opel ? opel_models : unused_models;
    const auto count = opel ? std::size(opel_models) : std::size(unused_models);
    if (opel)
        c.wr16(list + 4, k_opel_badge_sprite_id);
    for (unsigned i = 0; i < 351; ++i)
    {
        const uint16_t model = i < count ? models[i] : 0xffff;
        c.wr16(list + 6 + 2 * i, model);
        c.wr16(list + 0x2c4 + 2 * i, i < count ? 1 : 0);
        if (!showroom) continue;
        unsigned owned = 0;
        if (i < count)
            for (unsigned j = 0; j < c.rd16(0x4e4488); ++j)
                owned += c.rd16(0x4e4712 + 0x2a0 * j) == model;
        c.wr8(showroom + 0x328 + i, uint8_t(owned));
    }
    if (opel)
        log << "Opened restored Opel dealership with Astra Coupe Turbo and Speedster.\n" << std::flush;
    else
        log << "Opened Unreleased & unfinished with 9 unused original models.\n" << std::flush;
}
} // namespace

void XboxInput::quick_battle_makers(Cpu& c, std::ostream& log)
{
    if (c.rd32(0x5235bc) != 6) return;

    // The factory and Chronicle tables end at maker 29 (Chronicle). Use the
    // selector's own private list, never index those tables with Opel or X.
    if (c.eip == 0x79ab0)
    {
        const uint32_t maker = c.rd32(c.r[4] + 4);
        if (!restored_maker(maker)) return;
        const uint32_t list = c.rd32(c.r[4] + 8);
        c.wr32(list, 0);
        c.wr16(list + 4, 0);
        restored_catalog(c, list, maker, 0, log);
        c.eip = c.pop32();
        return;
    }

    if (c.eip == 0x8b840)
    {
        // The single-player controller consumes the full grid's result in step 2.
        const auto ctrl = c.r[1];
        if (c.rd32(c.r[4] + 4) || c.rd32(ctrl + 0x10) != 2) return;
        const auto grid = c.rd32(ctrl + 0xc0);
        if (grid && c.rd32(grid + 0xb8) == k_expanded_maker_count && c.rd32(grid + 0xcc) == 4 &&
            restored_maker(c.rd32(grid + 0x38)))
            c.wr32(grid + 0xd0, c.rd32(grid + 0x38));
        return;
    }

    bool enabled;
    {
        std::lock_guard guard(lock);
        enabled = unused_cars;
    }
    if (c.eip == 0x7bed0 || c.eip == 0x7d230)
    {
        const bool compact = c.eip == 0x7d230;
        const auto grid = c.r[1];
        const auto count = grid + (compact ? 0xc4 : 0xb8);
        const auto cursor = grid + (compact ? 0x30 : 0x38);
        const auto phase = c.rd32(grid + (compact ? 0xc8 : 0xcc));
        if (compact && phase == 4 && c.rd32(count) == k_expanded_maker_count && restored_maker(c.rd32(cursor)))
        {
            // The compact grid confirms for five ticks before Watch, Handpick
            // or a local player reads the chosen maker in phase 3.
            c.wr32(grid + 0xcc, c.rd32(cursor));
        }
        if (phase > 2) return; // Finish a confirmation already in progress.
        if (enabled && c.rd32(count) == 29)
        {
            c.wr32(count, k_expanded_maker_count);
            if (!compact) car_shop_grid = grid;
        }
        else if (!enabled && (c.rd32(count) == k_expanded_maker_count || restored_maker(c.rd32(cursor))))
        {
            // Live disable can happen while hovering a new maker, or while
            // Garage/Exit holds the previous cursor for the Up action.
            c.wr32(count, 29);
            for (auto pos : {cursor, cursor + 4})
                if (restored_maker(c.rd32(pos))) c.wr32(pos, 28);
            if (compact)
            {
                if (restored_maker(c.rd16(grid + 0x3c))) c.wr16(grid + 0x3c, 28);
                if (c.rd32(grid + 0x38) > 12) c.wr32(grid + 0x38, 12);
            }
            else if (restored_maker(c.rd32(grid + 0xd4)))
                c.wr32(grid + 0xd4, 28);
        }
    }
    else if (c.eip == 0x8713b)
    {
        // 0x86e80 matches its third argument against the 29 retail makers.
        // Restore the new makers' cursor and column when backing out of a car.
        const auto grid = c.r[6];
        if (int32_t(c.rd32(grid + 0x1c)) < 0 || c.rd32(grid + 0xc4) != 29) return;
        if (enabled) c.wr32(grid + 0xc4, k_expanded_maker_count);
        const auto maker = c.rd32(c.r[4] + 0x30);
        if (restored_maker(maker))
        {
            c.wr32(grid + 0x30, enabled ? maker : 0);
            c.wr32(grid + 0x34, enabled ? maker : 0);
            c.wr32(grid + 0x38, enabled ? (maker - 4) / 2 : 0);
        }
    }
    else if (c.eip == 0x8d280 && c.rd32(c.r[6] + 0x34) == UINT32_MAX)
    {
        // On return from a race 0x8d120 searches only the retail models.
        const auto model = c.rd32(0x523338);
        if (std::find(std::begin(opel_models), std::end(opel_models), model) != std::end(opel_models))
            c.wr32(c.r[6] + 0x34, enabled ? k_opel_slot : 0);
        else if (std::find(std::begin(unused_models), std::end(unused_models), model) != std::end(unused_models))
            c.wr32(c.r[6] + 0x34, enabled ? k_unused_slot : 0);
    }
}

// The translated shop owns loading, paint selection, price, payment and ownership.
void XboxInput::car_shop(Cpu& c, std::ostream& log)
{
    if (c.eip == 0x50650)
    {
        const auto shop = c.r[1];
        const auto state = c.rd32(shop + 4u);
        const auto grid = c.rd32(shop + 0x24u);
        if (state == 0)
        {
            custom_shop_slot = 0u;
            custom_return_slot = 0u;
        }
        if (!grid)
        {
            car_shop_grid = 0;
            shop_shortcut_down = false;
            return;
        }
        const bool new_grid = (grid != car_shop_grid);
        car_shop_grid = grid;
        if (state != 3)
        {
            shop_shortcut_down = false;
            return;
        }
        bool enabled = false;
        {
            std::lock_guard guard(lock);
            enabled = unused_cars;
        }
        const uint32_t grid_state = c.rd32(grid + 0xccu);
        if (enabled)
        {
            // Expose two extra maker tiles on Row 7 beside VEMAC (slot 28):
            //   slot 29 (Col 1) = restored Opel dealership (Astra Coupe Turbo & Speedster)
            //   slot 30 (Col 2) = X / Unreleased & unfinished (remaining 9 cut original models)
            if (grid_state >= 1u && grid_state <= 3u)
            {
                if (c.rd32(grid + 0xb8u) != k_expanded_maker_count)
                    c.wr32(grid + 0xb8u, k_expanded_maker_count);
                if (new_grid && custom_return_slot != 0u && grid_state <= 2u)
                {
                    c.wr32(grid + 0x38u, custom_return_slot);
                    c.wr32(grid + 0x3cu, custom_return_slot);
                    c.wr32(grid + 0x40u, 4u);
                    custom_return_slot = 0u;
                }
            }
            const uint32_t selected = c.rd32(grid + 0x38u);
            if (grid_state == 4u && (selected == k_opel_slot || selected == k_unused_slot))
            {
                // Maker zero supplies the ordinary showroom and purchase interface;
                // 0x4bf80 replaces its private catalog with either Opel or the 9 remaining cut models.
                c.wr32(grid + 0xd0u, 0u);
                custom_shop_slot = selected;
                custom_return_slot = selected;
            }
        }
        else
        {
            custom_shop_slot = 0u;
            custom_return_slot = 0u;
            if (c.rd32(grid + 0xb8u) > 29u)
                c.wr32(grid + 0xb8u, 29u);
            const uint32_t sel = c.rd32(grid + 0x38u);
            if (sel >= 29u && sel < 98u)
            {
                c.wr32(grid + 0x38u, 28u);
                c.wr32(grid + 0x3cu, 28u);
            }
            const uint32_t prev = c.rd32(grid + 0x3cu);
            if (prev >= 29u && prev < 98u)
                c.wr32(grid + 0x3cu, 28u);
            const uint32_t saved_row = c.rd32(grid + 0xd4u);
            if (saved_row >= 29u && saved_row < 98u)
                c.wr32(grid + 0xd4u, 28u);
        }
        shop_shortcut_down = false;
    }
    else if (c.rd32(c.r[4]) == 0x5038c)
    {
        const uint32_t active_custom = custom_shop_slot;
        opel_showroom = (active_custom == k_opel_slot) ? c.r[1] : 0u;
        unused_showroom = (active_custom == k_unused_slot) ? c.r[1] : 0u;
        if (active_custom == 0u)
        {
            bool unlock_online = true;
            bool unlock_all = false;
            {
                std::lock_guard guard(lock);
                unlock_online = online_prize_cars;
                unlock_all = all_cars_buyable;
            }
            if (unlock_all)
            {
                // Rebuild the private showroom catalog copy from the full retail manufacturer table
                // (0x416920) so prize-only (0x0020), hidden prize (0x0040), stage-locked (0x0010),
                // Chronicle (0x0080) and Xbox Live (0x0100) cars are all buyable without mutating
                // retail tables or save data.
                const auto shop = c.r[1], list = c.rd32(shop + 0x324u);
                const uint32_t maker = c.rd32(shop + 0x2e0u);
                if (list && maker < 29u)
                {
                    const uint32_t src_base = 0x416920u + maker * 0x584u;
                    const uint16_t owned_total = c.rd16(0x4e4488u);
                    unsigned out = 0;
                    unsigned unlocked = 0;
                    for (unsigned i = 0; i < 351u; ++i)
                    {
                        const uint16_t model = c.rd16(src_base + 6u + 2u * i);
                        if (model == 0xffffu)
                            break;
                        const uint16_t orig_flags = c.rd16(src_base + 0x2c4u + 2u * i);
                        if (orig_flags & 0x01f0u)
                            ++unlocked;
                        const uint16_t buyable_flags = uint16_t((orig_flags & ~0x01f0u) | 0x0001u);
                        c.wr16(list + 6u + 2u * out, model);
                        c.wr16(list + 0x2c4u + 2u * out, buyable_flags);
                        unsigned count = 0;
                        for (unsigned j = 0; j < owned_total; ++j)
                            count += c.rd16(0x4e4712u + 0x2a0u * j) == model;
                        c.wr8(shop + 0x328u + out, uint8_t(count));
                        ++out;
                    }
                    for (unsigned i = out; i < 351u; ++i)
                    {
                        c.wr16(list + 6u + 2u * i, 0xffffu);
                        c.wr16(list + 0x2c4u + 2u * i, 0u);
                        c.wr8(shop + 0x328u + i, 0u);
                    }
                    if (unlocked)
                        log << "All cars buyable unlocked " << unlocked << " special/prize car(s) in maker " << maker << " showroom.\n" << std::flush;
                }
            }
            else if (unlock_online)
            {
                // Clear flag 0x0100 (Xbox Live competition download lock, 0x4c217/0x56d70) on the
                // private showroom catalog copy so the 9 Live prize cars are buyable inside their
                // original retail manufacturers without mutating retail tables or save data.
                const auto shop = c.r[1], list = c.rd32(shop + 0x324);
                unsigned unlocked = 0;
                if (list)
                {
                    for (unsigned i = 0; i < 351; ++i)
                    {
                        if (c.rd16(list + 6 + 2 * i) == 0xffffu)
                            break;
                        const uint16_t flags = c.rd16(list + 0x2c4 + 2 * i);
                        if (flags & 0x0100u)
                        {
                            c.wr16(list + 0x2c4 + 2 * i, uint16_t((flags & ~0x0100u) | 0x0001u));
                            ++unlocked;
                        }
                    }
                }
                if (unlocked)
                    log << "Unlocked " << unlocked << " Xbox Live prize car(s) in retail showroom.\n" << std::flush;
            }
            return;
        }
        // 0x4ffe0 built a private showroom catalog. Replace it before 0x4bf80
        // loads the first car, leaving every retail manufacturer table intact.
        const auto shop = c.r[1], list = c.rd32(shop + 0x324);
        restored_catalog(c, list, active_custom, shop, log);
        custom_shop_slot = 0u;
    }
}

void XboxInput::compact_maker_sprite(Cpu& c)
{
    const auto sprite = c.rd32(c.r[4] + 4);
    const auto texture = c.rd32(sprite);
    for (auto [source, replacement] : compact_maker_sprites)
    {
        if (source && source == texture)
        {
            c.wr32(sprite, replacement);
            return;
        }
    }
}

void XboxInput::car_shop_grid_draw(Cpu& c, XboxGraphics* graphics)
{
    if (c.eip == 0x85ef0u)
    {
        if (car_shop_grid != 0 && c.r[1] == car_shop_grid && c.rd32(0x5230d0u) == 0xeu &&
            c.rd32(car_shop_grid + 0xb8u) == k_expanded_maker_count)
        {
            // Keep both 0x85ef0 (banner/hero panel) and its trailing 0x7c6d0 call (4x4 tile grid)
            // within the 29 retail manufacturer slots:
            // 0x85ef0 checks `selected < count` and `prev_selected < count` before indexing maker_ids[],
            // so clamping count (+0xb8) to 29 prevents OOB reads on maker_ids[29] and maker_ids[30]
            // (which would otherwise read garage_btn_state == 0 and draw Ford's banner & hero under X).
            c.wr32(car_shop_grid + 0xb8u, 29u);
            unused_grid_clamped = true;
        }
        return;
    }
    const bool compact = c.eip == 0x87170;
    const uint32_t grid = compact ? c.r[1] : car_shop_grid;
    if (compact)
    {
        compact_maker_sprites = {};
        if (c.rd32(0x5235bc) != 6 || c.rd32(grid + 0xc4) != k_expanded_maker_count ||
            c.rd32(grid + 0x38) < 12)
            return;
    }
    else
    {
        if (!unused_grid_clamped || !grid) return;
        unused_grid_clamped = false;
        c.wr32(grid + 0xb8u, k_expanded_maker_count);
    }
    if (!graphics || !graphics->memory())
        return;

    // Allocate persistent guest space for X's 3 cloned sprite objects + D3DTexture headers + unique DMA offsets.
    if (!unused_sprite_pool)
    {
        unused_sprite_pool = graphics->memory()->allocate_contiguous(c, 4096u, 0u, 0xffffffffu, 4096u);
        if (!unused_sprite_pool)
            return;
        std::memset(c.host(unused_sprite_pool), 0, 4096u);
    }

    const bool greek = graphics->is_greek_language();
    const uint32_t vemac_badge_id = uint16_t(c.rd16(0x416924u + 28u * 0x584u));
    const uint32_t template_ids[3]{vemac_badge_id, 0x3bafu, 0x3bd3u};
    uint32_t cloned_sprites[3]{};

    for (unsigned slot = 0; slot < 3u; ++slot)
    {
        const uint32_t orig_sprite = resolve_loaded_sprite(c, template_ids[slot]);
        if (!orig_sprite)
            continue;
        const uint32_t hdr_off = ((c.rd32(orig_sprite + 12u) & 3u) == 1u) ? 0x114u : 0x38u;
        const uint32_t orig_hdr = c.rd32(orig_sprite + hdr_off);
        if (!orig_hdr)
            continue;

        const uint32_t clone_sprite = unused_sprite_pool + slot * 0x200u;
        const uint32_t clone_hdr = clone_sprite + 0x180u;
        const uint32_t sentinel_addr = unused_sprite_pool + 0x600u + slot * 0x40u;
        const uint32_t dma_offset = graphics->memory()->physical_address(c, sentinel_addr);

        if (unused_template_sprite[slot] != orig_sprite || unused_template_header[slot] != orig_hdr)
        {
            std::memcpy(c.host(clone_sprite), c.host(orig_sprite), 0x140u);
            std::memcpy(c.host(clone_hdr), c.host(orig_hdr), 0x20u);
            c.wr32(clone_hdr + 4u, dma_offset);
            c.wr32(clone_sprite + hdr_off, clone_hdr);
            unused_template_sprite[slot] = orig_sprite;
            unused_template_header[slot] = orig_hdr;
        }

        const uint32_t src_w = (std::max)(1u, c.rd32(orig_sprite + 0x24u));
        const uint32_t src_h = (std::max)(1u, c.rd32(orig_sprite + 0x28u));
        const int lang_key = greek ? 1 : 0;
        if (unused_art_w[slot] != src_w || unused_art_h[slot] != src_h || unused_art_lang[slot] != lang_key)
        {
            const uint32_t max_dim = slot == 2u ? 1024u : 512u;
            const uint32_t scale = (std::min)({4u, (std::max)(1u, max_dim / src_w), (std::max)(1u, max_dim / src_h)});
            const uint32_t out_w = src_w * scale;
            const uint32_t out_h = src_h * scale;
            std::vector<uint8_t> bgra = slot == 0u ? build_unused_badge_bgra(out_w, out_h)
                                      : slot == 1u ? build_unused_banner_bgra(out_w, out_h, greek)
                                                   : build_unused_hero_bgra(out_w, out_h, greek);
            graphics->register_custom_sprite_texture(dma_offset, out_w, out_h, std::move(bgra));
            unused_art_w[slot] = src_w;
            unused_art_h[slot] = src_h;
            unused_art_lang[slot] = lang_key;
        }
        cloned_sprites[slot] = clone_sprite;
    }

    const uint32_t opel_sprites[3]{
        resolve_loaded_sprite(c, k_opel_badge_sprite_id),
        resolve_loaded_sprite(c, k_opel_banner_sprite_id),
        resolve_loaded_sprite(c, k_opel_hero_sprite_id)
    };

    if (compact)
    {
        // The compact grid holds 29 maker IDs followed by the count and phase.
        // Once the last columns are visible, give its original draw routines
        // a view without the first two offscreen columns. Keep cursor movement,
        // button IDs 98/99, arrows and split-screen layout in the game.
        const auto view = unused_sprite_pool + 0x800;
        std::memcpy(c.host(view), c.host(grid), 0x118);
        std::memcpy(c.host(view + 0x50), c.host(grid + 0x60), 25 * 4);
        c.wr32(view + 0xc4, k_expanded_maker_count - 4);
        c.wr32(view + 0x38, c.rd32(grid + 0x38) - 2);
        for (auto offset : {0x30, 0x34})
        {
            const auto slot = c.rd32(grid + offset);
            if (slot >= 4 && slot < k_expanded_maker_count)
                c.wr32(view + offset, slot - 4);
        }

        // 0x7d9d0, 0x7dfa0 and 0x7e7c0 have fixed hero, banner and
        // badge tables. Borrow the offscreen Ford and Dodge layout entries
        // and redirect only this draw's sprites, leaving the tables untouched.
        c.wr32(view + 0x50 + 25 * 4, 0);
        c.wr32(view + 0x50 + 26 * 4, 2);
        constexpr uint32_t ford[]{0x3b71, 0x3b9b, 0x3bbf};
        constexpr uint32_t dodge[]{0x3b6e, 0x3b97, 0x3bbc};
        for (unsigned i = 0; i < 3; ++i)
        {
            compact_maker_sprites[i] = {resolve_loaded_sprite(c, ford[i]), opel_sprites[i]};
            compact_maker_sprites[i + 3] = {resolve_loaded_sprite(c, dodge[i]), cloned_sprites[i]};
        }
        c.r[1] = view;
        return;
    }

    const int32_t scroll_row = int32_t(c.rd32(grid + 0x40u));
    const int32_t selected = int32_t(c.rd32(grid + 0x38u));
    const int32_t prev_selected = int32_t(c.rd32(grid + 0x3cu));
    const int32_t grid_state = int32_t(c.rd32(grid + 0xccu));
    const int16_t anim = int16_t(c.rd16(grid + 0x12u));
    const int16_t pulse = int16_t(c.rd16(grid + 0x14u));
    const int32_t pulse_tri = pulse < 30 ? pulse : 60 - pulse;
    const float scale_x = rd_f32(c, 0x59cf7cu);
    const bool has_shadow = (c.rd32(0x5e10c4u) & 7u) == 2u;
    const bool has_glow = (c.rd32(0x5e10dcu) & 7u) == 2u;
    const bool has_cursor = (c.rd32(0x5e117cu) & 7u) == 2u;

    float scale_unselected = 1.f;
    float scale_selected = 1.f;
    if (grid_state == 3)
    {
        scale_unselected = float(10 - anim) * 0.1f;
        scale_selected = float(anim) * 0.1f;
    }
    else if (grid_state == 4 || grid_state == 5)
    {
        scale_unselected = 0.f;
    }

    // 1. Draw extra tiles (29 = Opel, 30 = X) in the 4x4 maker grid (matches 0x7c6d0 coordinates, Z order, shadow, glow & cursor).
    const auto draw_extra_tile = [&](int32_t extra_slot, uint32_t badge_sprite)
    {
        if (extra_slot < scroll_row * 4 || extra_slot >= scroll_row * 4 + 16)
            return;

        const int32_t local_slot = extra_slot - scroll_row * 4;
        const int32_t row = local_slot / 4;
        const int32_t col = local_slot % 4;
        const float tile_x = float((col * 5 - row) * 12 + 112);
        const float tile_y = float(row * 42 + 164);

        if (selected == extra_slot)
        {
            if (badge_sprite)
                enqueue_2d_sprite(c, badge_sprite, tile_x - 1.f, tile_y - 1.f, 0.11f,
                                  scale_x, scale_selected, 1.f, 0x100au);
            if (has_shadow)
                enqueue_2d_sprite(c, c.rd32(0x5e10c0u), tile_x + 4.f, tile_y + 4.f, 0.12f,
                                  scale_x, scale_selected, 0.8f, 0x100au);
            if (has_glow)
                enqueue_2d_sprite(c, c.rd32(0x5e10d8u), tile_x, tile_y, 0.11f,
                                  scale_x, scale_selected, float(pulse_tri) * (1.f / 150.f), 0x100au);

            float cursor_x = tile_x;
            float cursor_y = tile_y;
            if (prev_selected != 0x62 && prev_selected != 99)
            {
                const int32_t prev_local = prev_selected - scroll_row * 4;
                const int32_t prow = prev_local >= 0 ? prev_local / 4 : (prev_local - 3) / 4;
                const int32_t pcol = prev_local - prow * 4;
                const float prev_x = float((pcol * 5 - prow) * 12 + 112);
                const float prev_y = float(prow * 42 + 164);
                const float lerp = std::clamp(rd_f32(c, grid + 0x28u), 0.f, 1.f);
                const float s = std::sin(lerp * 1.5707963268f);
                cursor_x = s * tile_x + (1.f - s) * prev_x;
                cursor_y = s * tile_y + (1.f - s) * prev_y;
            }
            if (has_cursor)
                enqueue_2d_sprite(c, c.rd32(0x5e1178u), cursor_x, cursor_y, 0.10f,
                                  scale_x, scale_selected, float(pulse_tri) * 0.01f + 0.7f, 0x100au);
        }
        else
        {
            if (has_shadow)
                enqueue_2d_sprite(c, c.rd32(0x5e10c0u), tile_x + 3.f, tile_y + 3.f, 0.12f,
                                  scale_x, scale_unselected, 0.8f, 0x100au);
            if (badge_sprite)
                enqueue_2d_sprite(c, badge_sprite, tile_x, tile_y, 0.11f,
                                  scale_x, scale_unselected, 1.f, 0x100au);
        }
    };

    draw_extra_tile(int32_t(k_opel_slot), opel_sprites[0]);
    draw_extra_tile(int32_t(k_unused_slot), cloned_sprites[0]);

    // 2 & 3. Top brushed-metal banner title (0x85ef0 case 2) and right-side hero panel (0x85ef0 case 0xfe).
    const auto draw_extra_banner_and_hero = [&](int32_t extra_slot, uint32_t banner_sprite, uint32_t hero_sprite)
    {
        const bool is_cur = (selected == extra_slot);
        const bool is_prev = (prev_selected == extra_slot);
        if (!is_cur && !is_prev)
            return;

        if (banner_sprite)
        {
            const float cursor_lerp = rd_f32(c, grid + 0x28u);
            if (cursor_lerp == 0.f)
            {
                if (is_cur)
                    enqueue_2d_sprite(c, banner_sprite, 320.f, 114.f, 0.19f, 1.f, 1.f, 1.f, 10u);
            }
            else
            {
                if (is_cur)
                    enqueue_2d_sprite(c, banner_sprite, 320.f + (1.f - cursor_lerp) * 200.f, 114.f,
                                      0.19f, 1.f, 1.f, cursor_lerp, 10u);
                if (is_prev)
                    enqueue_2d_sprite(c, banner_sprite, 320.f - cursor_lerp * 200.f, 114.f,
                                      0.19f, 1.f, 1.f, 1.f - cursor_lerp, 10u);
            }
        }

        if (hero_sprite)
        {
            const float t = rd_f32(c, grid + 0x24u);
            const int32_t dir = int32_t(c.rd32(grid + 0x34u));
            if (is_cur)
            {
                float hx = 460.f, hy = 280.f;
                bool valid_dir = true;
                if (dir == 0x2000)      hx = (460.f - 488.f) + t * 488.f;
                else if (dir == -1)     {}
                else if (dir == 0x1000) hx = (460.f + 488.f) - t * 488.f;
                else if (dir == 0x4000) hy = (280.f + 528.f) - t * 528.f;
                else if (dir == 0x8000) hy = (280.f - 528.f) + t * 528.f;
                else valid_dir = false;
                if (valid_dir && t > 0.f)
                {
                    const float hscale = 5.f - t * 4.f;
                    enqueue_2d_sprite(c, hero_sprite, hx, hy, 0.25f, hscale, hscale, t, 10u);
                }
            }
            if (is_prev)
            {
                float alpha = 0.f;
                float streak_alpha = 0.f;
                float streak_x = 460.f, streak_y = 280.f;
                int streak_id = -1;
                if (dir == -1)
                {
                    if (t == 0.f)
                        alpha = 1.f;
                    if (selected == 0x62 || selected == 99)
                        alpha = 1.f - t;
                }
                else if (dir == 0x2000 || dir == 0x1000 || dir == 0x4000 || dir == 0x8000)
                {
                    alpha = 1.f - t;
                    streak_alpha = t > 0.75f ? (1.f - t) * 4.f : 1.f;
                    if (dir == 0x2000)
                    {
                        streak_x = (460.f - 244.f) + t * (5.f / 6.f) * 488.f;
                        if (t != 0.f) streak_id = 0x3b63;
                    }
                    else if (dir == 0x1000)
                    {
                        streak_x = (460.f + 244.f) - t * (5.f / 6.f) * 488.f;
                        if (t != 0.f) streak_id = 0x3b63;
                    }
                    else if (dir == 0x4000)
                    {
                        streak_y = (280.f + 264.f) - t * (5.f / 6.f) * 528.f;
                        if (t != 0.f) streak_id = 0x3b64;
                    }
                    else if (dir == 0x8000)
                    {
                        streak_y = (280.f - 264.f) + t * (5.f / 6.f) * 528.f;
                        if (t != 0.f) streak_id = 0x3b64;
                    }
                }
                if (alpha > 0.f)
                    enqueue_2d_sprite(c, hero_sprite, 460.f, 280.f, 0.25f, 1.f, 1.f, alpha, 10u);
                if (streak_id >= 0 && (c.rd32(0x5c351cu + uint32_t(streak_id) * 8u) & 7u) == 2u)
                {
                    const float sx = streak_id == 0x3b63 ? 0.5f : 1.25f;
                    const float sy = streak_id == 0x3b63 ? 1.875f : 1.f;
                    enqueue_2d_sprite(c, c.rd32(0x5c3518u + uint32_t(streak_id) * 8u),
                                      streak_x, streak_y, 0.24f, sx, sy, streak_alpha * 0.5f, 10u);
                }
            }
        }
    };

    draw_extra_banner_and_hero(int32_t(k_opel_slot), opel_sprites[1], opel_sprites[2]);
    draw_extra_banner_and_hero(int32_t(k_unused_slot), cloned_sprites[1], cloned_sprites[2]);
}

