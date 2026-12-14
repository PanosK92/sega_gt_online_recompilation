#define NOMINMAX
#include "xbox/native_services_internal.h"
#include "x86_ops.h"
#include "render/xbox_graphics.h"
#include "input/xbox_input.h"
#include "qol/xbox_qol.h"
#include "qol/greek_localization.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <immintrin.h>

namespace xbox_services
{
inline float sega_rcp_nr(float x)
{
    const float r = _mm_cvtss_f32(_mm_rcp_ss(_mm_set_ss(x)));
    return (r + r) - x * r * r;
}

inline uint32_t sega_atan_impl(Cpu& cpu, float x)
{
    const float one = cpu.rdf32(0x29ac34);
    const float neg_one = cpu.rdf32(0x29ac10);
    const float f2 = (std::fabs(x) > one) ? (one / x) : x;
    const float f3 = f2 * f2;
    const auto* a = reinterpret_cast<const float*>(cpu.host(0x29a8d0));
    const auto* d = reinterpret_cast<const float*>(cpu.host(0x29a900));
    float v = (a[0] * f3) * d[0] + d[1];
    v = sega_rcp_nr(v) * (a[1] * f3) + d[2];
    v = sega_rcp_nr(v) * (a[2] * f3) + d[3];
    v = sega_rcp_nr(v) * (a[3] * f3) + d[4];
    v = sega_rcp_nr(v) * (a[4] * f3) + d[5];
    v = sega_rcp_nr(v) * (a[5] * f3) + d[6];
    v = sega_rcp_nr(v) * (a[6] * f3) + d[7];
    v = sega_rcp_nr(v) * (a[7] * f3) + d[8];
    v = sega_rcp_nr(v) * (a[8] * f3) + d[9];
    v = sega_rcp_nr(v) * (a[9] * f3) + d[10];
    v = sega_rcp_nr(v) * (a[10] * f3) + d[11];
    v = sega_rcp_nr(v) * (a[11] * f3) + d[12];
    v = sega_rcp_nr(v) * f3 + d[13];
    const float rad = f2 * sega_rcp_nr(v);
    double angle = cpu.fround(static_cast<double>(rad) + static_cast<double>(cpu.rdf32(0x29ac30)));
    angle = cpu.fround(angle * cpu.rdf64(0x29ac28));
    angle = cpu.fround(angle * cpu.rdf64(0x29ac20));
    angle = cpu.fround(angle + cpu.rdf64(0x29ac18));
    const uint32_t ecx = std::isfinite(angle)
        ? (static_cast<uint32_t>(static_cast<int32_t>(static_cast<int64_t>(angle))) & 0xffffu)
        : 0u;
    if (x > one) return (0x4000u - ecx) & 0xffffu;
    if (x < neg_one) return (0xffffc000u - ecx) & 0xffffu;
    return ecx;
}

inline float sega_sin_impl(Cpu& cpu, uint32_t a)
{
    a &= 0xffffu;
    if (a < 0x4000u) return cpu.rdf32(0x2d33a0u + a * 4u);
    if (a < 0x8000u) return cpu.rdf32(0x2f33a0u - a * 4u);
    if (a < 0xc000u) return -cpu.rdf32(0x2b33a0u + a * 4u);
    return -cpu.rdf32(0x3133a0u - a * 4u);
}

uint32_t sega_sin(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    cpu.fpush(sega_sin_impl(cpu, cpu.rd32(cpu.r[4] + 4)));
    return cpu.pop32();
}

inline float sega_cos_impl(Cpu& cpu, uint32_t a)
{
    a &= 0xffffu;
    if (a > 0x8000u) a = 0x10000u - a;
    return sega_sin_impl(cpu, 0x4000u - a);
}

uint32_t sega_cos(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    cpu.fpush(sega_cos_impl(cpu, cpu.rd32(cpu.r[4] + 4)));
    return cpu.pop32();
}

// D3DDevice_SetLight normalizes the negated light direction at 0x20bdf0.
// Its reciprocal square root (0x20bd60) rounds to float between refinements.
static void normalize_light_direction(Cpu& cpu, uint32_t light)
{
    const double x = -cpu.rdf32(light + 0x40);
    const double y = -cpu.rdf32(light + 0x44);
    const double z = -cpu.rdf32(light + 0x48);
    const auto mul = [&](double a, double b) { return cpu.fround(a * b); };
    const float length2 = float(cpu.fround(mul(x, x) + mul(y, y)) + mul(z, z));
    uint32_t bits;
    std::memcpy(&bits, &length2, sizeof(bits));
    const auto seed = int32_t(0xbe800000u - bits) >> 1;
    float a;
    std::memcpy(&a, &seed, sizeof(a));
    const double term = mul(mul(cpu.rdf32(0x4a2bf0), length2), mul(a, a));
    const double b = std::fabs(float(mul(a, cpu.fround(cpu.rdf32(0x4a2bf4) - term))));
    const double error = cpu.fround(cpu.rdf32(0x29ac58) - mul(mul(b, b), length2));
    const double inv = mul(mul(error, b), cpu.rdf32(0x29ac44));
    cpu.wrf32(light + 0x6c, float(inv * x));
    cpu.wrf32(light + 0x70, float(inv * y));
    cpu.wrf32(light + 0x74, float(inv * z));
}

// 0x206300 submits a light directly when restoring transparent materials.
uint32_t set_directional_light(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t slot = cpu.r[0] = cpu.rd32(cpu.r[4] + 4);
    const uint32_t dev = cpu.rd32(0x214f88);
    if (cpu.df || slot >= cpu.rd32(dev + 0x7a8)) return 0x206304;
    const uint32_t light = cpu.rd32(dev + 0x7a4) + slot * 0x90;
    const uint32_t bank = cpu.rd32(light + 0x8c);
    const uint32_t src = cpu.rd32(cpu.r[4] + 8);
    if (cpu.rd32(src) != 3 || (bank != 0xffffffffu && bank >= 8) ||
        (src < light + 0x68 && light < src + 0x68)) return 0x206304;

    std::memcpy(cpu.host(light), cpu.host(src), 0x68);
    cpu.wr32(light + 0x68, cpu.rd32(light + 0x68) | 3);
    normalize_light_direction(cpu, light);
    cpu.r[0] = 0;
    cpu.r[1] = bank;
    cpu.r[2] = light + 0x6c;
    if (bank != 0xffffffffu)
    {
        const uint32_t shift = bank * 2;
        const uint32_t dirty = 0x10000u << bank;
        cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | dirty);
        cpu.wr32(dev + 0x7cc, (cpu.rd32(dev + 0x7cc) & ~(3u << shift)) | (1u << shift));
        cpu.r[1] = shift;
        cpu.r[2] = dirty;
    }
    cpu.r[4] -= 8;
    return finish_state_frame(cpu, 8, 8);
}

// 0x16fd40 records directional lights for transparent draws. 0x16fda0
// also runs independently when restoring the saved lights for these draws.
// Leave allocation, default lights and full tables to the original code.
static bool apply_scene_light(Cpu& cpu, uint32_t slot, uint32_t enable, uint32_t directional = 0)
{
    const uint32_t dev = cpu.rd32(0x214f88);
    if (slot >= 8 || slot >= cpu.rd32(dev + 0x7a8)) return false;
    const uint32_t light = cpu.rd32(dev + 0x7a4) + slot * 0x90;
    const uint32_t flags = cpu.rd32(light + 0x68);
    if (!directional && !(flags & 1)) return false;
    const uint32_t bank = cpu.rd32(light + 0x8c);
    const uint32_t mask = cpu.rd32(dev + 0x7cc);
    const bool active = bank != 0xffffffffu;
    uint32_t index = bank;
    if (!active && enable)
    {
        index = 0;
        while (index < 8 && (mask & (3u << (index * 2)))) ++index;
    }
    if ((active || enable) && index >= 8) return false;

    const uint32_t saved = 0x6280e8 + slot * 2;
    if (directional)
    {
        const uint32_t count = cpu.rd32(0x6280e4);
        if (count >= 300) return false;
        std::memcpy(cpu.host(0x620704 + count * 0x68), cpu.host(directional), 0x68);
        cpu.wr16(saved, uint16_t(-count));
        cpu.wr32(0x6280e4, count + 1);
        std::memcpy(cpu.host(light), cpu.host(directional), 0x68);
        normalize_light_direction(cpu, light);
    }
    cpu.wr32(light + 0x68, flags | (directional ? 7u : 4u));
    cpu.r[1] = bank;
    cpu.r[2] = enable;
    const bool change = active != (enable != 0);
    if (change || (directional && active))
    {
        const uint32_t shift = index * 2;
        const uint32_t dirty = 0x10000u << index;
        const uint32_t clear = ~(3u << shift);
        const uint32_t type = cpu.rd32(light);
        const uint32_t mode = type == 3 ? 1 : type + 1;
        cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | dirty);
        cpu.wr32(dev + 0x7cc, (mask & clear) | (enable ? mode << shift : 0));
        if (change)
        {
            cpu.wr32(light + 0x8c, enable ? index : 0xffffffffu);
            cpu.wr32(dev + 0x7ac + index * 4, enable ? light : 0);
            cpu.r[1] = shift;
            cpu.r[2] = enable ? dirty : clear;
        }
    }

    // The sign of the deferred light index tracks whether the slot is on.
    const uint32_t id = cpu.rd16(saved);
    const bool negate = enable ? int16_t(id) < 0 : int16_t(id) > 0;
    if (negate)
    {
        x86_compare_flags<4>(cpu, 0, id);
        cpu.wr16(saved, uint16_t(-id));
    }
    else x86_compare_flags<2>(cpu, id, 0);
    cpu.r[0] = ((negate ? -id : id) & ~255u) | 1;
    return true;
}

// 0x16fda0 also handles slot changes without a fresh scene light.
uint32_t sega_enable_scene_light(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    if (apply_scene_light(cpu, cpu.rd32(cpu.r[4] + 4), cpu.rd8(cpu.r[4] + 8)))
        return cpu.pop32();
    cpu.push32(cpu.r[3]);
    return 0x16fda1;
}

// 0x9df50 builds a D3DLIGHT8 for each object light. Keep the title's angle
// tables, signed colour channels and order of single-precision operations.
uint32_t sega_prepare_scene_light(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t sp = cpu.r[4];
    const uint32_t scene = cpu.r[1];
    const uint32_t bank = scene + cpu.rd32(scene + 0x578) * 4 * 0x50;
    const uint32_t source = bank + cpu.rd32(sp + 4) * 0x50;
    const uint32_t slot = cpu.rd8(source + 0x4c);
    const uint32_t type = cpu.rd32(source);
    if (cpu.df || slot >= 4 || (type != 0 && type != 3))
    {
        cpu.r[4] -= 8;
        return 0x9df53; // Original point/spot setup, after sub esp,8.
    }

    const uint32_t rgb = cpu.rd32(sp + 8);
    const float scale = cpu.rdf32(0x2a3b78);
    const float r = cpu.rdf32(rgb), g = cpu.rdf32(rgb + 4);
    const float peak = g > r ? g : r;
    const float red = r * scale, green = g * scale, blue = cpu.rdf32(rgb + 8) * scale;
    const float specular = (peak - cpu.rdf32(0x29b0fc)) * cpu.rdf32(0x29b200) * scale;
    const uint32_t light = 0x628948 + slot * 0x68;
    std::memset(cpu.host(light), 0, 0x68);
    cpu.wr32(light, type);
    if (type == 3)
    {
        // 0x9db00 writes by hardware slot, then 0x9dfd4 reads by source index.
        const uint32_t target = bank + slot * 0x50;
        const uint32_t pitch = cpu.rd16(source + 0x30), yaw = cpu.rd16(source + 0x34);
        cpu.wr32(target + 0x30, pitch);
        cpu.wr32(target + 0x34, yaw);
        const float c = sega_cos_impl(cpu, pitch);
        cpu.wrf32(target + 0x10, -(sega_sin_impl(cpu, yaw) * c));
        cpu.wrf32(target + 0x14, sega_sin_impl(cpu, pitch));
        cpu.wrf32(target + 0x18, -(sega_cos_impl(cpu, yaw) * c));
        std::memcpy(cpu.host(light + 0x40), cpu.host(source + 0x10), 12);
    }

    const auto channel = [&](uint32_t offset) { return static_cast<int16_t>(cpu.rd16(source + offset)); };
    const float alpha = cpu.rdf32(0x29ac34);
    const auto colour = [&](uint32_t dest, uint32_t offset, float x, float y, float z)
    {
        cpu.wrf32(light + dest, channel(offset) * x);
        cpu.wrf32(light + dest + 4, channel(offset + 2) * y);
        cpu.wrf32(light + dest + 8, channel(offset + 4) * z);
        cpu.wrf32(light + dest + 12, alpha);
    };
    colour(0x24, 0x1c, red, green, blue);
    colour(0x04, 0x22, red, green, blue);
    colour(0x14, 0x28, specular, specular, specular);

    cpu.wrf32(sp + 4, peak);
    cpu.wrf32(sp + 8, green);
    cpu.xmm[0] = _mm_set_ss(cpu.rdf32(light + 0x1c));
    cpu.xmm[1] = _mm_set_ss(cpu.rdf32(light + 0x14));
    cpu.xmm[2] = _mm_set_ss(cpu.rdf32(light + 0x28));
    cpu.xmm[3] = _mm_set_ss(blue);
    const bool enabled = type && cpu.rd8(source + 0x4d);
    if (apply_scene_light(cpu, slot, enabled, type ? light : 0))
    {
        cpu.r[4] = sp - 8;
        return finish_state_frame(cpu, 8, 8);
    }

    // Resume after the last colour setter for uncommon device states.
    cpu.wr32(sp - 32, slot);
    std::memcpy(cpu.host(sp - 28), cpu.host(light + 0x14), 12);
    cpu.wr32(sp - 16, cpu.r[7]);
    cpu.wr32(sp - 12, cpu.r[6]);
    cpu.wrf32(sp - 8, red);
    cpu.wrf32(sp - 4, blue);
    cpu.r[4] = sp - 32;
    cpu.r[7] = scene;
    cpu.r[6] = source;
    cpu.r[0] = ((slot * 0x68) & ~255u) | 1;
    cpu.r[1] = slot;
    cpu.r[2] = channel(0x2a);
    x86_compare_flags<4>(cpu, slot * 0x68, 0);
    return 0x9e209;
}

uint32_t sega_atan(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const float x = cpu.rdf32(cpu.r[4] + 4);
    cpu.r[0] = sega_atan_impl(cpu, x);
    return cpu.pop32();
}

uint32_t sega_atan2(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const float y = cpu.rdf32(cpu.r[4] + 4);
    const float x = cpu.rdf32(cpu.r[4] + 8);
    uint32_t res;
    if (x < y)
    {
        if (x < -y)
            res = (x == 0.0f) ? 0x8000u : ((sega_atan_impl(cpu, y / x) - 0x8000u) & 0xffffu);
        else
            res = (y == 0.0f) ? 0x4000u : ((0x4000u - sega_atan_impl(cpu, x / y)) & 0xffffu);
    }
    else if (x < -y)
    {
        res = (y == 0.0f) ? 0xc000u : ((0xffffc000u - sega_atan_impl(cpu, x / y)) & 0xffffu);
    }
    else
    {
        res = (x == 0.0f) ? 0u : sega_atan_impl(cpu, y / x);
    }
    cpu.r[0] = res;
    return cpu.pop32();
}

inline uint32_t sega_asin_impl(Cpu& cpu, float x)
{
    const float one = cpu.rdf32(0x29ac34);
    if (std::fabs(x) <= one)
    {
        const float r = static_cast<float>(std::sqrt(cpu.fround(
            static_cast<double>(one) - cpu.fround(static_cast<double>(x) * static_cast<double>(x)))));
        if (r != 0.0f) return sega_atan_impl(cpu, x / r);
        return (x > 0.0f) ? 0x4000u : 0xc000u;
    }
    return (x > 0.0f) ? 0x4000u : 0xffffc000u;
}

uint32_t sega_asin(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    cpu.r[0] = sega_asin_impl(cpu, cpu.rdf32(cpu.r[4] + 4));
    return cpu.pop32();
}

uint32_t sega_acos(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const float x = cpu.rdf32(cpu.r[4] + 4);
    const float one = cpu.rdf32(0x29ac34);
    if (std::fabs(x) <= one)
        cpu.r[0] = (0x4000u - sega_asin_impl(cpu, x)) & 0xffffu;
    else
        cpu.r[0] = (x > 0.0f) ? 0u : 0x8000u;
    return cpu.pop32();
}

uint32_t sega_transform_vec4(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t idx = cpu.rd32(cpu.r[4] + 4);
    const uint32_t off = ((idx >> 2) & 3u) * 16u;
    const auto* m = reinterpret_cast<const float*>(cpu.host(0x4aa7a0));
    auto* v = reinterpret_cast<float*>(cpu.host(0x4aa8a0 + off));
    const __m128 vec = _mm_loadu_ps(v);
    const __m128 r0 = _mm_mul_ps(_mm_loadu_ps(m), _mm_shuffle_ps(vec, vec, 0x00));
    const __m128 r1 = _mm_mul_ps(_mm_loadu_ps(m + 4), _mm_shuffle_ps(vec, vec, 0x55));
    const __m128 r2 = _mm_mul_ps(_mm_loadu_ps(m + 8), _mm_shuffle_ps(vec, vec, 0xaa));
    const __m128 r3 = _mm_mul_ps(_mm_loadu_ps(m + 12), _mm_shuffle_ps(vec, vec, 0xff));
    _mm_storeu_ps(v, _mm_add_ps(_mm_add_ps(r0, r1), _mm_add_ps(r2, r3)));
    return cpu.pop32();
}

uint32_t sega_rotate_x(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const float s = cpu.rdf32(cpu.r[4] + 4), c = cpu.rdf32(cpu.r[4] + 8);
    auto* m = reinterpret_cast<float*>(cpu.host(0x4aa7a0));
    auto* scratch = reinterpret_cast<float*>(cpu.host(0x4aa8a0));
    const __m128 m1 = _mm_loadu_ps(m + 4), m2 = _mm_loadu_ps(m + 8);
    const __m128 vs = _mm_set1_ps(s), vc = _mm_set1_ps(c), vns = _mm_set1_ps(0.0f - s);
    const __m128 r0 = _mm_add_ps(_mm_mul_ps(m1, vc), _mm_mul_ps(m2, vs));
    const __m128 r1 = _mm_add_ps(_mm_mul_ps(m1, vns), _mm_mul_ps(m2, vc));
    _mm_storeu_ps(scratch, r0);
    _mm_storeu_ps(scratch + 4, r1);
    _mm_storeu_ps(m + 4, r0);
    _mm_storeu_ps(m + 8, r1);
    return cpu.pop32();
}

uint32_t sega_rotate_y(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const float s = cpu.rdf32(cpu.r[4] + 4), c = cpu.rdf32(cpu.r[4] + 8);
    auto* m = reinterpret_cast<float*>(cpu.host(0x4aa7a0));
    auto* scratch = reinterpret_cast<float*>(cpu.host(0x4aa8a0));
    const __m128 m0 = _mm_loadu_ps(m), m2 = _mm_loadu_ps(m + 8);
    const __m128 vs = _mm_set1_ps(s), vc = _mm_set1_ps(c), vns = _mm_set1_ps(0.0f - s);
    const __m128 r0 = _mm_add_ps(_mm_mul_ps(m0, vc), _mm_mul_ps(m2, vns));
    const __m128 r1 = _mm_add_ps(_mm_mul_ps(m0, vs), _mm_mul_ps(m2, vc));
    _mm_storeu_ps(scratch, r0);
    _mm_storeu_ps(scratch + 4, r1);
    _mm_storeu_ps(m, r0);
    _mm_storeu_ps(m + 8, r1);
    return cpu.pop32();
}

uint32_t sega_rotate_z(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const float s = cpu.rdf32(cpu.r[4] + 4), c = cpu.rdf32(cpu.r[4] + 8);
    auto* m = reinterpret_cast<float*>(cpu.host(0x4aa7a0));
    auto* scratch = reinterpret_cast<float*>(cpu.host(0x4aa8a0));
    const __m128 m0 = _mm_loadu_ps(m), m1 = _mm_loadu_ps(m + 4);
    const __m128 vs = _mm_set1_ps(s), vc = _mm_set1_ps(c), vns = _mm_set1_ps(0.0f - s);
    const __m128 r0 = _mm_add_ps(_mm_mul_ps(m0, vc), _mm_mul_ps(m1, vs));
    const __m128 r1 = _mm_add_ps(_mm_mul_ps(m0, vns), _mm_mul_ps(m1, vc));
    _mm_storeu_ps(scratch, r0);
    _mm_storeu_ps(scratch + 4, r1);
    _mm_storeu_ps(m, r0);
    _mm_storeu_ps(m + 4, r1);
    return cpu.pop32();
}

uint32_t sega_translate(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const float x = cpu.rdf32(cpu.r[4] + 4), y = cpu.rdf32(cpu.r[4] + 8), z = cpu.rdf32(cpu.r[4] + 12);
    const float w = cpu.rdf32(0x29ac34);
    auto* m = reinterpret_cast<float*>(cpu.host(0x4aa7a0));
    auto* scratch = reinterpret_cast<float*>(cpu.host(0x4aa8b0));
    const __m128 r0 = _mm_mul_ps(_mm_loadu_ps(m), _mm_set1_ps(x));
    const __m128 r1 = _mm_mul_ps(_mm_loadu_ps(m + 4), _mm_set1_ps(y));
    const __m128 r2 = _mm_mul_ps(_mm_loadu_ps(m + 8), _mm_set1_ps(z));
    const __m128 r3 = _mm_mul_ps(_mm_loadu_ps(m + 12), _mm_set1_ps(w));
    const __m128 res = _mm_add_ps(_mm_add_ps(r0, r1), _mm_add_ps(r2, r3));
    _mm_storeu_ps(scratch, res);
    _mm_storeu_ps(m + 12, res);
    return cpu.pop32();
}

uint32_t bind_2d_texture(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input, XboxAudio& audio, std::ostream& log)
{
    const int32_t stage = static_cast<int32_t>(cpu.rd32(0x628c98));
    const uint32_t tex = cpu.rd32(cpu.r[4] + 4);
    if (stage < 0 || !tex)
    {
        cpu.r[0] &= ~0xffu;
        return cpu.pop32();
    }
    const uint32_t flags = cpu.rd32(tex + 0xc);
    const bool mip = ((flags & 2) == 0) && ((flags & 1) != 0);
    const uint32_t handle = cpu.rd32(tex + (mip ? 0x114u : 0x38u));
    const uint32_t cache_addr = 0x631d80u + uint32_t(stage) * 4u;
    if (cpu.rd32(cache_addr) != handle)
    {
        cpu.push32(cpu.r[6]);
        cpu.r[6] = 0;
        cpu.wr32(cache_addr, handle);
        cpu.push32(handle);
        cpu.push32(uint32_t(stage));
        const uint32_t ret_addr = mip ? 0x173693u : 0x1736d9u;
        cpu.push32(ret_addr);
        cpu.eip = 0x206750;
        const auto next = bind_texture(cpu, files, graphics, input, audio, log);
        if (next != ret_addr) return next;
        cpu.r[6] = cpu.pop32();
    }
    const uint32_t st = cpu.rd32(0x628c98);
    const uint32_t off = st << 7;
    const uint32_t mip_filter = mip ? 2u : 0u;
    if (cpu.rd32(off + 0x6318f4u) != mip_filter)
    {
        cpu.wr32(off + 0x6318f4u, mip_filter);
        cpu.wr32(off + 0x214b04u, mip_filter);
        cpu.wr32(0x214ae8u, cpu.rd32(0x214ae8u) | (1u << (st & 31u)));
    }
    cpu.r[0] = (cpu.r[0] & ~0xffu) | 1u;
    return cpu.pop32();
}

uint32_t init_xpr_font(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    return sgt::greek::init_font_hook(cpu, graphics, log);
}

uint32_t crt_strncmp(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t n = cpu.rd32(cpu.r[4] + 12);
    if (!n)
    {
        cpu.r[0] = 0;
        return cpu.pop32();
    }
    const auto* s1 = reinterpret_cast<const unsigned char*>(cpu.host(cpu.rd32(cpu.r[4] + 4)));
    const auto* s2 = reinterpret_cast<const unsigned char*>(cpu.host(cpu.rd32(cpu.r[4] + 8)));
    for (uint32_t i = 0; i < n; ++i)
    {
        const unsigned char a = s1[i], b = s2[i];
        if (a != b)
        {
            cpu.r[0] = a < b ? 0xffffffffu : 1u;
            return cpu.pop32();
        }
        if (a == 0) break;
    }
    cpu.r[0] = 0;
    return cpu.pop32();
}

uint32_t sega_store_matrix(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    uint32_t dst = cpu.rd32(cpu.r[4] + 4);
    if (!dst) dst = cpu.rd32(0xa54ea8);
    std::memcpy(cpu.host(dst), cpu.host(0x4aa7a0), 64);
    cpu.r[0] = dst;
    return cpu.pop32();
}

uint32_t sega_load_matrix(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    uint32_t src = cpu.rd32(cpu.r[4] + 4);
    if (!src) src = cpu.rd32(0xa54ea8);
    std::memcpy(cpu.host(0x4aa7a0), cpu.host(src), 64);
    cpu.r[0] = src;
    return cpu.pop32();
}

inline bool sega_pop_matrix_impl(Cpu& cpu, int32_t n)
{
    if (n < 1) n = 1;
    const int32_t cur = static_cast<int16_t>(cpu.rd16(0xa54ea0));
    const int32_t cap = static_cast<int16_t>(cpu.rd16(0xa54ea2));
    const int32_t dec = (n > cur) ? cur : n;
    const int32_t ptr_dec = (cap < cur) ? ((cap - cur) + dec) : dec;
    cpu.wr16(0xa54ea0, static_cast<uint16_t>(cur - dec));
    cpu.wr32(0xa54ea8, cpu.rd32(0xa54ea8) - static_cast<uint32_t>(ptr_dec) * 0x40u);
    return n <= cur;
}

uint32_t sega_pop_matrix(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const int32_t n = static_cast<int32_t>(cpu.rd32(cpu.r[4] + 4));
    cpu.r[0] = sega_pop_matrix_impl(cpu, n) ? 1u : 0u;
    return cpu.pop32();
}

uint32_t sega_pop_load_matrix(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const int32_t n = static_cast<int32_t>(cpu.rd32(cpu.r[4] + 4));
    const bool ok = sega_pop_matrix_impl(cpu, n);
    std::memcpy(cpu.host(0x4aa7a0), cpu.host(cpu.rd32(0xa54ea8)), 64);
    cpu.r[0] = ok ? 1u : 0u;
    return cpu.pop32();
}

static void push_matrix(Cpu& cpu, uint32_t src)
{
    const uint32_t top = cpu.rd32(0xa54ea8);
    std::memcpy(cpu.host(top), cpu.host(0x4aa7a0), 64);
    if (src) std::memcpy(cpu.host(0x4aa7a0), cpu.host(src), 64);
    const int16_t cur = static_cast<int16_t>(static_cast<int16_t>(cpu.rd16(0xa54ea0)) + 1);
    const int16_t cap = static_cast<int16_t>(cpu.rd16(0xa54ea2));
    cpu.wr16(0xa54ea0, static_cast<uint16_t>(cur));
    if (cur < cap)
    {
        cpu.wr32(0xa54ea8, top + 0x40u);
        cpu.r[0] = 1;
    }
    else
    {
        cpu.r[0] = 0;
    }
}

uint32_t sega_push_matrix(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    push_matrix(cpu, cpu.rd32(cpu.r[4] + 4));
    return cpu.pop32();
}

// 0x14020 pushes the current matrix with a null replacement before falling
// through to the same reset as 0x13bc0, including on stack overflow.
uint32_t sega_reset_matrix(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const bool push = cpu.eip == 0x14020;
    if (push) push_matrix(cpu, 0);
    std::memcpy(cpu.host(0x4aa7a0), cpu.host(0x2e33b0), 64);
    cpu.xmm[0] = _mm_loadu_ps(reinterpret_cast<const float*>(cpu.host(0x2e33e0)));
    cpu.r[1] = cpu.r[2] = 0x4aa7a0;
    if (!push) return cpu.pop32();
    cpu.r[4] -= 4;
    return finish_state_frame(cpu, 4, 0);
}

// Wheel contacts and glare both use the first matching 11-byte prefix.
// The table has twelve one-based entries and a zero result for no match.
uint32_t sega_find_prefix(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const auto* name = reinterpret_cast<const char*>(cpu.host(cpu.rd32(cpu.r[4] + 4)));
    cpu.r[0] = 0;
    for (uint32_t i = 1; i < 13; ++i)
    {
        const auto* prefix = reinterpret_cast<const char*>(cpu.host(cpu.rd32(0x4483e8 + i * 4)));
        if (std::strncmp(name, prefix, 11) != 0) continue;
        cpu.r[0] = i;
        break;
    }
    // Both TEST EAX,EAX on a match and the terminal CMP set ZF.
    x86_compare_flags<4>(cpu, 0, 0);
    return cpu.pop32();
}

uint32_t sega_course_raycast(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t sp = cpu.r[4];
    const uint32_t mesh = cpu.rd32(sp + 4);
    const float x0 = cpu.rdf32(sp + 8), y0 = cpu.rdf32(sp + 12), z0 = cpu.rdf32(sp + 16);
    const float x1 = cpu.rdf32(sp + 20), y1 = cpu.rdf32(sp + 24), z1 = cpu.rdf32(sp + 28);
    const float min_x = x1 < x0 ? x1 : x0, max_x = x1 < x0 ? x0 : x1;
    const float min_y = y1 < y0 ? y1 : y0, max_y = y1 < y0 ? y0 : y1;
    const float min_z = z1 < z0 ? z1 : z0, max_z = z1 < z0 ? z0 : z1;
    int32_t hit = 0;
    float best_dist2 = 0.0f;
    cpu.wr32(0x5ec7e4, 0);
    const int32_t count = static_cast<int32_t>(cpu.rd32(mesh + 0x8c));
    if (count > 0)
    {
        const uint32_t parts_addr = cpu.rd32(mesh + 0x90);
        const auto* parts_base = cpu.host(parts_addr);
        const float nscale = cpu.rdf32(0x2b7b2c);
        const float one = cpu.rdf32(0x29ac34);
        const bool two_sided = cpu.rd32(0x5ec888) != 0;
        for (int32_t p = 0; p < count; ++p)
        {
            const uint8_t* part = parts_base + size_t(p) * 0xa8;
            const auto* box = reinterpret_cast<const float*>(part + 0x80);
            if (min_y <= box[1] && box[4] <= max_y && min_x <= box[0] &&
                min_z <= box[2] && box[3] <= max_x && box[5] <= max_z)
            {
                int32_t idx_count = 0;
                std::memcpy(&idx_count, part + 0xa0, 4);
                const int32_t tri_count = idx_count / 3;
                if (tri_count > 0)
                {
                    uint32_t vtx_addr = 0, idx_addr = 0;
                    std::memcpy(&vtx_addr, part + 0x9c, 4);
                    std::memcpy(&idx_addr, part + 0xa4, 4);
                    const uint8_t* vtx_base = cpu.host(vtx_addr);
                    const auto* indices = reinterpret_cast<const uint16_t*>(cpu.host(idx_addr));
                    for (int32_t t = 0; t < tri_count; ++t)
                    {
                        const uint16_t i0 = indices[t * 3 + 0];
                        const uint16_t i1 = indices[t * 3 + 1];
                        const uint16_t i2 = indices[t * 3 + 2];
                        const uint8_t* v0b = vtx_base + size_t(i0) * 0x14;
                        const auto* v0 = reinterpret_cast<const float*>(v0b);
                        const auto* n0 = reinterpret_cast<const int16_t*>(v0b + 12);
                        const float nx = float(n0[0]) * nscale;
                        const float ny = float(n0[1]) * nscale;
                        const float nz = float(n0[2]) * nscale;
                        const float d = -(v0[0] * nx + v0[2] * nz + v0[1] * ny);
                        const float d1 = nx * x1 + ny * y1 + nz * z1 + d;
                        float t0, t1;
                        if (d1 <= 0.0f)
                        {
                            const float d0 = nx * x0 + ny * y0 + nz * z0 + d;
                            if (!(d0 > 0.0f)) continue;
                            t1 = -d1;
                            t0 = d0;
                        }
                        else if (two_sided)
                        {
                            const float d0 = nx * x0 + ny * y0 + nz * z0 + d;
                            if (!(d0 < 0.0f)) continue;
                            t1 = d1;
                            t0 = -d0;
                        }
                        else continue;
                        const float inv = one / (t0 + t1);
                        const float ix = (t1 * x0 + t0 * x1) * inv;
                        const float iy = (t1 * y0 + t0 * y1) * inv;
                        const float iz = (t1 * z0 + t0 * z1) * inv;
                        const auto* v1 = reinterpret_cast<const float*>(vtx_base + size_t(i1) * 0x14);
                        const auto* v2 = reinterpret_cast<const float*>(vtx_base + size_t(i2) * 0x14);
                        const float ax = std::fabs(nx), ay = std::fabs(ny), az = std::fabs(nz);
                        bool inside = false;
                        if (ax >= ay && ax >= az)
                        {
                            inside =
                                (((v1[2] - v0[2]) * (v0[1] - iy) - (v0[2] - iz) * (v1[1] - v0[1])) * nx >= 0.0f) &&
                                (((v1[1] - iy) * (v2[2] - v1[2]) - (v1[2] - iz) * (v2[1] - v1[1])) * nx >= 0.0f) &&
                                (((v0[2] - v2[2]) * (v2[1] - iy) - (v2[2] - iz) * (v0[1] - v2[1])) * nx >= 0.0f);
                        }
                        else if (ay >= ax && ay >= az)
                        {
                            inside =
                                (((v0[2] - iz) * (v1[0] - v0[0]) - (v0[0] - ix) * (v1[2] - v0[2])) * ny >= 0.0f) &&
                                (((v1[2] - iz) * (v2[0] - v1[0]) - (v1[0] - ix) * (v2[2] - v1[2])) * ny >= 0.0f) &&
                                (((v0[0] - v2[0]) * (v2[2] - iz) - (v0[2] - v2[2]) * (v2[0] - ix)) * ny >= 0.0f);
                        }
                        else
                        {
                            inside =
                                (((v0[0] - ix) * (v1[1] - v0[1]) - (v0[1] - iy) * (v1[0] - v0[0])) * nz >= 0.0f) &&
                                (((v2[1] - v1[1]) * (v1[0] - ix) - (v2[0] - v1[0]) * (v1[1] - iy)) * nz >= 0.0f) &&
                                (((v2[0] - ix) * (v0[1] - v2[1]) - (v0[0] - v2[0]) * (v2[1] - iy)) * nz >= 0.0f);
                        }
                        if (!inside) continue;
                        const float dist2 = (x0 - ix) * (x0 - ix) + (y0 - iy) * (y0 - iy) + (z0 - iz) * (z0 - iz);
                        if (!hit || dist2 < best_dist2)
                        {
                            hit = 1;
                            best_dist2 = dist2;
                            cpu.wr32(0x5ec7f0, idx_addr + uint32_t(t) * 6u);
                            cpu.wrf32(0x5ec7e0, iz);
                            cpu.wrf32(0x5ec7e8, dist2);
                            cpu.wrf32(0x5ec7ec, d);
                            cpu.wrf32(0x5ec7f4, nx);
                            cpu.wrf32(0x5ec7f8, iy);
                            cpu.wrf32(0x5ec7fc, ny);
                            cpu.wrf32(0x5ec880, ix);
                            cpu.wrf32(0x5ec884, nz);
                            auto* dst_name = reinterpret_cast<char*>(cpu.host(0x5ec800));
                            const auto* src_name = reinterpret_cast<const char*>(part);
                            for (size_t k = 0; k < 0x80; ++k)
                            {
                                dst_name[k] = src_name[k];
                                if (src_name[k] == '\0') break;
                            }
                        }
                    }
                }
            }
            cpu.wr32(0x5ec7e4, static_cast<uint32_t>(hit));
        }
    }
    cpu.r[0] = hit != 0 ? 1u : 0u;
    return cpu.pop32();
}

uint32_t sega_radix_sort(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t param = cpu.rd32(cpu.r[4] + 4);
    const int32_t count = static_cast<int32_t>(cpu.rd32(0x6206f8));
    if (count > 0)
    {
        uint32_t src_addr = cpu.rd32(0x6288f8);
        uint32_t dst_addr = cpu.rd32(0x6288fc);
        if (param != 0)
        {
            src_addr = param;
            dst_addr = param + 0x400u;
        }
        auto* src = reinterpret_cast<uint32_t*>(cpu.host(src_addr));
        auto* dst = reinterpret_cast<uint32_t*>(cpu.host(dst_addr));
        uint8_t* mem = cpu.host(0);
        for (int b = 0; b < 256; ++b)
        {
            uint32_t node = src[b];
            src[b] = 0;
            while (node)
            {
                uint32_t next;
                std::memcpy(&next, mem + node + 0x70, 4);
                const uint32_t bucket = mem[node + 1];
                std::memcpy(mem + node + 0x70, &dst[bucket], 4);
                dst[bucket] = node;
                node = next;
            }
        }
        for (int b = 255; b >= 0; --b)
        {
            uint32_t node = dst[b];
            dst[b] = 0;
            while (node)
            {
                uint32_t next;
                std::memcpy(&next, mem + node + 0x70, 4);
                const uint32_t bucket = mem[node + 2];
                std::memcpy(mem + node + 0x70, &src[bucket], 4);
                src[bucket] = node;
                node = next;
            }
        }
        for (int b = 0; b < 256; ++b)
        {
            uint32_t node = src[b];
            src[b] = 0;
            while (node)
            {
                uint32_t key, next;
                std::memcpy(&key, mem + node, 4);
                std::memcpy(&next, mem + node + 0x70, 4);
                const uint32_t bucket = (key + 0x80000000u) >> 24;
                std::memcpy(mem + node + 0x70, &dst[bucket], 4);
                dst[bucket] = node;
                node = next;
            }
        }
    }
    cpu.r[0] = 1;
    return cpu.pop32();
}

static void transform_course_sphere_impl(Cpu& cpu, float* pt)
{
    const uint32_t device = cpu.rd32(0x214f88);
    const auto* view = reinterpret_cast<const float*>(cpu.host(device + 0xc60));
    const auto* cur = reinterpret_cast<const float*>(cpu.host(0x4aa7a0));
    const __m128 vx = _mm_set1_ps(pt[0]);
    const __m128 vy = _mm_set1_ps(pt[1]);
    const __m128 vz = _mm_set1_ps(pt[2]);
    const __m128 p1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vx, _mm_loadu_ps(cur)), _mm_mul_ps(vy, _mm_loadu_ps(cur + 4))),
                                 _mm_add_ps(_mm_mul_ps(vz, _mm_loadu_ps(cur + 8)), _mm_loadu_ps(cur + 12)));
    const __m128 p2 = _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(p1, p1, 0x00), _mm_loadu_ps(view)),
                   _mm_mul_ps(_mm_shuffle_ps(p1, p1, 0x55), _mm_loadu_ps(view + 4))),
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(p1, p1, 0xaa), _mm_loadu_ps(view + 8)),
                   _mm_mul_ps(_mm_shuffle_ps(p1, p1, 0xff), _mm_loadu_ps(view + 12))));
    alignas(16) float out[4];
    _mm_store_ps(out, p2);
    auto* scratch = reinterpret_cast<float*>(cpu.host(0x4aa8b0));
    scratch[0] = out[0];
    scratch[1] = out[1];
    scratch[2] = -out[2];
    scratch[3] = out[3];
    pt[0] = out[0];
    pt[1] = out[1];
    pt[2] = out[2];
}

uint32_t sega_transform_course_sphere(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t pt_addr = cpu.rd32(cpu.r[4] + 4);
    transform_course_sphere_impl(cpu, reinterpret_cast<float*>(cpu.host(pt_addr)));
    return cpu.pop32();
}

static bool test_camera_sphere_frustum_impl(Cpu& cpu, const float* pt, float r)
{
    const uint32_t ecx = cpu.rd32(0x6206fc);
    if (ecx == 0xffffffffu || cpu.rd32(0x620700) == 0xffffffffu) return false;
    if (0.0f > pt[2] + r) return false;
    const uint32_t off = ecx << 6;
    const float p00 = cpu.rdf32(0x5ee240 + off);
    const float p20 = cpu.rdf32(0x5ee260 + off);
    const float one = cpu.rdf32(0x29ac34);
    const float mone = cpu.rdf32(0x29ac10);
    const float zero = cpu.rdf32(0x29ac3c);
    const float p00_sq = p00 * p00;

    const float a = one - p20;
    const float len1 = std::sqrt(a * a + p00_sq);
    const float pz1 = pt[2] + (a / len1) * r;
    const float px1 = pt[0] + ((mone / len1) * p00) * r;
    if (0.0f > (pz1 - p00) * a - (px1 - a) * p00) return false;

    const float b = p20 + one;
    const float nb = 0.0f - b;
    const float len2 = std::sqrt(b * b + p00_sq);
    const float inv2 = one / len2;
    const float pz2 = pt[2] + (b * inv2) * r;
    const float px2 = pt[0] + (inv2 * p00) * r;
    if ((pz2 - p00) * nb - (px2 - nb) * p00 > zero) return false;

    const float p21 = cpu.rdf32(0x5ee264 + off);
    const float p11 = cpu.rdf32(0x5ee254 + off);
    const float c = one - p21;
    const float len3 = std::sqrt(c * c + p00_sq);
    const float pz3 = pt[2] + (a / len3) * r;
    const float py3 = pt[1] + ((mone / len3) * p00) * r;
    if (0.0f > (pz3 - p11) * c - (py3 - c) * p11) return false;

    const float d = p21 + one;
    const float nd = 0.0f - d;
    const float len4 = std::sqrt(d * d + p00_sq);
    const float inv4 = one / len4;
    const float pz4 = pt[2] + (d * inv4) * r;
    const float py4 = pt[1] + (inv4 * p00) * r;
    if ((pz4 - p11) * nd - (py4 - nd) * p11 > 0.0f) return false;

    return true;
}

uint32_t sega_test_camera_sphere_frustum(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t pt_addr = cpu.rd32(cpu.r[4] + 4);
    const float r = cpu.rdf32(cpu.r[4] + 8);
    const bool visible = test_camera_sphere_frustum_impl(cpu, reinterpret_cast<const float*>(cpu.host(pt_addr)), r);
    cpu.r[0] = (cpu.r[0] & ~0xffu) | (visible ? 1u : 0u);
    return cpu.pop32();
}

uint32_t sega_test_course_sphere(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t ecx = cpu.rd32(0x6206fc);
    if (ecx == 0xffffffffu || cpu.rd32(0x620700) == 0xffffffffu)
    {
        cpu.r[0] &= ~0xffu;
        return cpu.pop32();
    }
    const uint32_t sp = cpu.r[4];
    float pt[3] = {cpu.rdf32(sp + 4), cpu.rdf32(sp + 8), cpu.rdf32(sp + 12)};
    const float r = cpu.rdf32(sp + 16);
    const uint32_t out_proj = cpu.rd32(sp + 20);
    transform_course_sphere_impl(cpu, pt);
    const uint32_t cam = cpu.rd32(0x6206fc);
    const float p11 = cpu.rdf32(0x5ee254 + (cam << 6));
    cpu.wrf32(0x5e7f68, pt[2]);
    if (cpu.rdf32(0x2a6be8) > pt[2])
        cpu.wrf32(out_proj, r * cpu.rdf32(0x2c0b40));
    else
        cpu.wrf32(out_proj, (p11 / pt[2]) * r);
    const bool visible = test_camera_sphere_frustum_impl(cpu, pt, r);
    cpu.r[0] = (cpu.r[0] & ~0xffu) | (visible ? 1u : 0u);
    return cpu.pop32();
}

uint32_t sega_invert_matrix4x4(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t arg = cpu.rd32(cpu.r[4] + 4);
    const bool use_current = (arg == 0);
    const uint32_t dst_addr = use_current ? cpu.rd32(0xa54ea8) : arg;
    auto* dst = reinterpret_cast<float*>(cpu.host(dst_addr));
    if (use_current) std::memcpy(dst, cpu.host(0x4aa7a0), 64);
    double m[16];
    for (int i = 0; i < 16; ++i) m[i] = dst[i];
    double inv[16];
    inv[0] = m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4] = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8] = m[4]*m[9]*m[15] - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14] + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    inv[1] = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5] = m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9] = -m[0]*m[9]*m[15] + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] = m[0]*m[9]*m[14] - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    inv[2] = m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
    inv[6] = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
    inv[10] = m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];
    inv[3] = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
    inv[7] = m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9] + m[4]*m[1]*m[11] - m[4]*m[3]*m[9] - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
    inv[15] = m[0]*m[5]*m[10] - m[0]*m[6]*m[9] - m[4]*m[1]*m[10] + m[4]*m[2]*m[9] + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];
    const double det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (det != 0.0)
    {
        const double rdet = 1.0 / det;
        for (int i = 0; i < 16; ++i) dst[i] = float(inv[i] * rdet);
        if (use_current) std::memcpy(cpu.host(0x4aa7a0), dst, 64);
    }
    cpu.fpush(float(det));
    return cpu.pop32();
}


uint32_t d3dx_vec3_transform(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t sp = cpu.r[4];
    const uint32_t out_addr = cpu.rd32(sp + 4);
    const auto* v = reinterpret_cast<const float*>(cpu.host(cpu.rd32(sp + 8)));
    const auto* m = reinterpret_cast<const float*>(cpu.host(cpu.rd32(sp + 12)));
    const __m128 r = _mm_add_ps(
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(v[0]), _mm_loadu_ps(m)), _mm_loadu_ps(m + 12)),
                   _mm_mul_ps(_mm_set1_ps(v[1]), _mm_loadu_ps(m + 4))),
        _mm_mul_ps(_mm_set1_ps(v[2]), _mm_loadu_ps(m + 8)));
    _mm_storeu_ps(reinterpret_cast<float*>(cpu.host(out_addr)), r);
    cpu.r[0] = out_addr;
    const auto caller = cpu.pop32();
    cpu.r[4] += 12;
    return caller;
}

uint32_t d3dx_matrix_multiply(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t sp = cpu.r[4];
    const uint32_t out_addr = cpu.rd32(sp + 4);
    const auto* a = reinterpret_cast<const float*>(cpu.host(cpu.rd32(sp + 8)));
    const auto* b = reinterpret_cast<const float*>(cpu.host(cpu.rd32(sp + 12)));
    const __m128 b0 = _mm_loadu_ps(b), b1 = _mm_loadu_ps(b + 4), b2 = _mm_loadu_ps(b + 8), b3 = _mm_loadu_ps(b + 12);
    __m128 rows[4];
    for (int i = 0; i < 4; ++i)
    {
        const __m128 r = _mm_loadu_ps(a + i * 4);
        rows[i] = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(r, r, 0x00), b0), _mm_mul_ps(_mm_shuffle_ps(r, r, 0x55), b1)),
            _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(r, r, 0xaa), b2), _mm_mul_ps(_mm_shuffle_ps(r, r, 0xff), b3)));
    }
    auto* dst = reinterpret_cast<float*>(cpu.host(out_addr));
    for (int i = 0; i < 4; ++i) _mm_storeu_ps(dst + i * 4, rows[i]);
    cpu.r[0] = out_addr;
    const auto caller = cpu.pop32();
    cpu.r[4] += 12;
    return caller;
}


} // namespace xbox_services
