#pragma once
#include "cpu.h"
#include <cmath>
#include <cstdlib>
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <x86intrin.h>
inline uint32_t _byteswap_ulong(uint32_t v)
{
    return __builtin_bswap32(v);
}
inline unsigned char _BitScanForward(unsigned long* index, uint32_t mask)
{
    if (!mask)
        return 0;
    *index = static_cast<unsigned long>(__builtin_ctz(mask));
    return 1;
}
inline unsigned char _BitScanReverse(unsigned long* index, uint32_t mask)
{
    if (!mask)
        return 0;
    *index = static_cast<unsigned long>(31 - __builtin_clz(mask));
    return 1;
}
#endif
#include <limits>
#include <type_traits>

#ifdef _MSC_VER
#pragma warning(disable : 4102 4189 4100 4244 4146)
#endif

[[noreturn]] void x86_divide_error(Cpu& c, uint32_t pc);

inline void x86_div32(Cpu& c, uint32_t divisor, uint32_t pc)
{
    const uint64_t dividend = ((uint64_t)c.r[2] << 32) | c.r[0];
    if (!divisor || dividend / divisor > 0xffffffffull)
        x86_divide_error(c, pc);
    c.r[0] = (uint32_t)(dividend / divisor);
    c.r[2] = (uint32_t)(dividend % divisor);
}

inline void x86_idiv32(Cpu& c, uint32_t divisor, uint32_t pc)
{
    const int64_t dividend = (int64_t)(((uint64_t)c.r[2] << 32) | c.r[0]);
    const int32_t d = (int32_t)divisor;
    if (!d || (dividend == INT64_MIN && d == -1))
        x86_divide_error(c, pc);
    const int64_t q = dividend / d;
    if (q > INT32_MAX || q < INT32_MIN)
        x86_divide_error(c, pc);
    c.r[0] = (uint32_t)(int32_t)q;
    c.r[2] = (uint32_t)(int32_t)(dividend % d);
}

inline void x86_div16(Cpu& c, uint32_t divisor, uint32_t pc)
{
    const uint32_t dividend = ((c.r[2] & 0xffff) << 16) | (c.r[0] & 0xffff);
    if (!divisor || dividend / divisor > 0xffff)
        x86_divide_error(c, pc);
    c.r[0] = (c.r[0] & 0xffff0000u) | (dividend / divisor);
    c.r[2] = (c.r[2] & 0xffff0000u) | (dividend % divisor);
}

inline void x86_idiv16(Cpu& c, uint32_t divisor, uint32_t pc)
{
    const int32_t dividend = (int32_t)(((c.r[2] & 0xffff) << 16) | (c.r[0] & 0xffff));
    const int32_t d = (int16_t)divisor;
    if (!d)
        x86_divide_error(c, pc);
    const int32_t q = dividend / d;
    if (q > INT16_MAX || q < INT16_MIN)
        x86_divide_error(c, pc);
    c.r[0] = (c.r[0] & 0xffff0000u) | (uint16_t)q;
    c.r[2] = (c.r[2] & 0xffff0000u) | (uint16_t)(dividend % d);
}

inline void x86_div8(Cpu& c, uint32_t divisor, uint32_t pc)
{
    const uint32_t dividend = c.r[0] & 0xffff;
    if (!divisor || dividend / divisor > 0xff)
        x86_divide_error(c, pc);
    c.r[0] = (c.r[0] & 0xffff0000u) | ((dividend % divisor) << 8) | (dividend / divisor);
}

inline void x86_idiv8(Cpu& c, uint32_t divisor, uint32_t pc)
{
    const int32_t dividend = (int16_t)c.r[0];
    const int32_t d = (int8_t)divisor;
    if (!d)
        x86_divide_error(c, pc);
    const int32_t q = dividend / d;
    if (q > INT8_MAX || q < INT8_MIN)
        x86_divide_error(c, pc);
    c.r[0] = (c.r[0] & 0xffff0000u) | ((uint32_t)(uint8_t)(dividend % d) << 8) | (uint8_t)q;
}

// Rotate through carry, count already masked to 5 bits and known non-zero.
inline uint32_t x86_rcl(Cpu& c, uint32_t value, uint32_t count, unsigned width)
{
    count %= width + 1;
    uint64_t v = value | ((uint64_t)c.cf << width);
    for (uint32_t i = 0; i < count; ++i)
        v = ((v << 1) | (v >> width)) & ((2ull << width) - 1);
    c.cf = (v >> width) & 1;
    const uint32_t r = (uint32_t)(v & ((1ull << width) - 1));
    c.of = ((r >> (width - 1)) ^ c.cf) & 1;
    return r;
}

inline uint32_t x86_rcr(Cpu& c, uint32_t value, uint32_t count, unsigned width)
{
    count %= width + 1;
    c.of = ((value >> (width - 1)) ^ c.cf) & 1;
    uint64_t v = value | ((uint64_t)c.cf << width);
    for (uint32_t i = 0; i < count; ++i)
        v = ((v >> 1) | ((v & 1) << width)) & ((2ull << width) - 1);
    c.cf = (v >> width) & 1;
    return (uint32_t)(v & ((1ull << width) - 1));
}

template<unsigned size> __forceinline uint32_t x86_read(Cpu& c, uint32_t a)
{
    if constexpr (size == 1)
        return c.rd8(a);
    else if constexpr (size == 2)
        return c.rd16(a);
    else
        return c.rd32(a);
}

template<unsigned size> __forceinline void x86_write(Cpu& c, uint32_t a, uint32_t v)
{
    if constexpr (size == 1)
        c.wr8(a, (uint8_t)v);
    else if constexpr (size == 2)
        c.wr16(a, (uint16_t)v);
    else
        c.wr32(a, v);
}

template<unsigned size> __forceinline uint32_t x86_acc(Cpu& c)
{
    if constexpr (size == 1)
        return (uint8_t)c.r[0];
    else if constexpr (size == 2)
        return (uint16_t)c.r[0];
    else
        return c.r[0];
}

template<unsigned size> __forceinline void x86_set_acc(Cpu& c, uint32_t v)
{
    if constexpr (size == 1)
        c.r[0] = (c.r[0] & 0xffffff00u) | (uint8_t)v;
    else if constexpr (size == 2)
        c.r[0] = (c.r[0] & 0xffff0000u) | (uint16_t)v;
    else
        c.r[0] = v;
}

// MOVS: element by element, as the processor does, so overlapping forward copies repeat their pattern.
template<unsigned size> inline void x86_movs(Cpu& c, int rep)
{
    const int32_t step = c.df ? -(int32_t)size : (int32_t)size;
    if (!rep)
    {
        x86_write<size>(c, c.r[7], x86_read<size>(c, c.r[6]));
        c.r[6] += step;
        c.r[7] += step;
        return;
    }
    uint32_t count = c.r[1];
    if (!c.df && (c.r[7] <= c.r[6] || c.r[7] >= c.r[6] + count * size))
    {
        std::memmove(c.host(c.r[7]), c.host(c.r[6]), (size_t)count * size);
        c.r[6] += count * size;
        c.r[7] += count * size;
        c.r[1] = 0;
        return;
    }
    for (; count; --count)
    {
        x86_write<size>(c, c.r[7], x86_read<size>(c, c.r[6]));
        c.r[6] += step;
        c.r[7] += step;
    }
    c.r[1] = 0;
}

template<unsigned size> inline void x86_stos(Cpu& c, int rep)
{
    const int32_t step = c.df ? -(int32_t)size : (int32_t)size;
    const uint32_t value = x86_acc<size>(c);
    if (!rep)
    {
        x86_write<size>(c, c.r[7], value);
        c.r[7] += step;
        return;
    }
    uint32_t count = c.r[1];
    if (!c.df && size == 1)
    {
        std::memset(c.host(c.r[7]), (int)value, count);
        c.r[7] += count;
        c.r[1] = 0;
        return;
    }
    for (; count; --count)
    {
        x86_write<size>(c, c.r[7], value);
        c.r[7] += step;
    }
    c.r[1] = 0;
}

template<unsigned size> inline void x86_lods(Cpu& c, int rep)
{
    const int32_t step = c.df ? -(int32_t)size : (int32_t)size;
    uint32_t count = rep ? c.r[1] : 1;
    for (; count; --count)
    {
        x86_set_acc<size>(c, x86_read<size>(c, c.r[6]));
        c.r[6] += step;
    }
    if (rep)
        c.r[1] = 0;
}

template<unsigned size> __forceinline void x86_compare_flags(Cpu& c, uint32_t a, uint32_t b)
{
    constexpr unsigned width = size * 8;
    const uint64_t t = (uint64_t)a - b;
    const uint32_t r = (uint32_t)t & (uint32_t)((1ull << width) - 1);
    c.cf = (t >> width) & 1;
    c.of = (((a ^ b) & (a ^ r)) >> (width - 1)) & 1;
    c.af = ((a ^ b ^ r) >> 4) & 1;
    c.zf = r == 0;
    c.sf = (r >> (width - 1)) & 1;
    c.pf = parity(r);
}

// CMPS/SCAS. rep: 0 none, 1 REPE, 2 REPNE.
template<unsigned size> inline void x86_cmps(Cpu& c, int rep)
{
    const int32_t step = c.df ? -(int32_t)size : (int32_t)size;
    if (rep && !c.r[1])
        return;
    for (;;)
    {
        x86_compare_flags<size>(c, x86_read<size>(c, c.r[6]), x86_read<size>(c, c.r[7]));
        c.r[6] += step;
        c.r[7] += step;
        if (!rep)
            return;
        if (--c.r[1] == 0 || (rep == 1 && !c.zf) || (rep == 2 && c.zf))
            return;
    }
}

template<unsigned size> inline void x86_scas(Cpu& c, int rep)
{
    const int32_t step = c.df ? -(int32_t)size : (int32_t)size;
    if (rep && !c.r[1])
        return;
    for (;;)
    {
        x86_compare_flags<size>(c, x86_acc<size>(c), x86_read<size>(c, c.r[7]));
        c.r[7] += step;
        if (!rep)
            return;
        if (--c.r[1] == 0 || (rep == 1 && !c.zf) || (rep == 2 && c.zf))
            return;
    }
}

void x86_cpuid(Cpu& c);
void x86_rdtsc(Cpu& c);

// x87 comparisons set C0 (below), C2 (unordered) and C3 (equal) in the status word.
inline void fpu_compare(Cpu& c, double a, double b)
{
    c.fsw &= ~0x4500u;
    if (std::isnan(a) || std::isnan(b))
        c.fsw |= 0x4500u;
    else if (a < b)
        c.fsw |= 0x0100u;
    else if (a == b)
        c.fsw |= 0x4000u;
}

inline void fpu_compare_eflags(Cpu& c, double a, double b)
{
    c.of = c.sf = c.af = 0;
    if (std::isnan(a) || std::isnan(b))
        c.zf = c.pf = c.cf = 1;
    else
    {
        c.pf = 0;
        c.zf = a == b;
        c.cf = a < b;
    }
}

inline double fpu_round_int(const Cpu& c, double v)
{
    switch ((c.fcw >> 10) & 3)
    {
    case 0:
        return std::nearbyint(v);
    case 1:
        return std::floor(v);
    case 2:
        return std::ceil(v);
    default:
        return std::trunc(v);
    }
}

inline int32_t fpu_to_int32(const Cpu& c, double v)
{
    const double r = fpu_round_int(c, v);
    if (!(r >= -2147483648.0 && r <= 2147483647.0))
        return INT32_MIN;
    return (int32_t)r;
}

inline int16_t fpu_to_int16(const Cpu& c, double v)
{
    const double r = fpu_round_int(c, v);
    if (!(r >= -32768.0 && r <= 32767.0))
        return INT16_MIN;
    return (int16_t)r;
}

inline int64_t fpu_to_int64(const Cpu& c, double v)
{
    const double r = fpu_round_int(c, v);
    if (!(r >= -9223372036854775808.0 && r < 9223372036854775808.0))
        return INT64_MIN;
    return (int64_t)r;
}

// MMX, lane by lane.
template<typename T, typename F> __forceinline uint64_t mmx_lanes(uint64_t a, uint64_t b, F f)
{
    uint64_t r = 0;
    constexpr unsigned bits = sizeof(T) * 8;
    for (unsigned i = 0; i < 64 / bits; ++i)
    {
        const T x = (T)(a >> (i * bits));
        const T y = (T)(b >> (i * bits));
        r |= ((uint64_t)(std::make_unsigned_t<T>)f(x, y)) << (i * bits);
    }
    return r;
}

template<typename T> __forceinline T mmx_saturate(int64_t v)
{
    constexpr int64_t lo = (int64_t)std::numeric_limits<T>::min();
    constexpr int64_t hi = (int64_t)std::numeric_limits<T>::max();
    return (T)(v < lo ? lo : v > hi ? hi : v);
}

inline uint64_t mmx_paddb(uint64_t a, uint64_t b) { return mmx_lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return (uint8_t)(x + y); }); }
inline uint64_t mmx_paddw(uint64_t a, uint64_t b) { return mmx_lanes<uint16_t>(a, b, [](uint16_t x, uint16_t y) { return (uint16_t)(x + y); }); }
inline uint64_t mmx_paddd(uint64_t a, uint64_t b) { return mmx_lanes<uint32_t>(a, b, [](uint32_t x, uint32_t y) { return x + y; }); }
inline uint64_t mmx_paddusb(uint64_t a, uint64_t b) { return mmx_lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return mmx_saturate<uint8_t>((int64_t)x + y); }); }
inline uint64_t mmx_paddusw(uint64_t a, uint64_t b) { return mmx_lanes<uint16_t>(a, b, [](uint16_t x, uint16_t y) { return mmx_saturate<uint16_t>((int64_t)x + y); }); }
inline uint64_t mmx_paddsb(uint64_t a, uint64_t b) { return mmx_lanes<int8_t>(a, b, [](int8_t x, int8_t y) { return mmx_saturate<int8_t>((int64_t)x + y); }); }
inline uint64_t mmx_paddsw(uint64_t a, uint64_t b) { return mmx_lanes<int16_t>(a, b, [](int16_t x, int16_t y) { return mmx_saturate<int16_t>((int64_t)x + y); }); }
inline uint64_t mmx_psubb(uint64_t a, uint64_t b) { return mmx_lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return (uint8_t)(x - y); }); }
inline uint64_t mmx_psubw(uint64_t a, uint64_t b) { return mmx_lanes<uint16_t>(a, b, [](uint16_t x, uint16_t y) { return (uint16_t)(x - y); }); }
inline uint64_t mmx_psubd(uint64_t a, uint64_t b) { return mmx_lanes<uint32_t>(a, b, [](uint32_t x, uint32_t y) { return x - y; }); }
inline uint64_t mmx_psubusb(uint64_t a, uint64_t b) { return mmx_lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return mmx_saturate<uint8_t>((int64_t)x - y); }); }
inline uint64_t mmx_psubusw(uint64_t a, uint64_t b) { return mmx_lanes<uint16_t>(a, b, [](uint16_t x, uint16_t y) { return mmx_saturate<uint16_t>((int64_t)x - y); }); }
inline uint64_t mmx_psubsb(uint64_t a, uint64_t b) { return mmx_lanes<int8_t>(a, b, [](int8_t x, int8_t y) { return mmx_saturate<int8_t>((int64_t)x - y); }); }
inline uint64_t mmx_psubsw(uint64_t a, uint64_t b) { return mmx_lanes<int16_t>(a, b, [](int16_t x, int16_t y) { return mmx_saturate<int16_t>((int64_t)x - y); }); }
inline uint64_t mmx_pmullw(uint64_t a, uint64_t b) { return mmx_lanes<int16_t>(a, b, [](int16_t x, int16_t y) { return (int16_t)((int32_t)x * y); }); }
inline uint64_t mmx_pmulhw(uint64_t a, uint64_t b) { return mmx_lanes<int16_t>(a, b, [](int16_t x, int16_t y) { return (int16_t)(((int32_t)x * y) >> 16); }); }
inline uint64_t mmx_pand(uint64_t a, uint64_t b) { return a & b; }
inline uint64_t mmx_pandn(uint64_t a, uint64_t b) { return ~a & b; }
inline uint64_t mmx_por(uint64_t a, uint64_t b) { return a | b; }
inline uint64_t mmx_pxor(uint64_t a, uint64_t b) { return a ^ b; }
inline uint64_t mmx_psllw(uint64_t a, uint64_t n) { return n > 15 ? 0 : mmx_lanes<uint16_t>(a, 0, [n](uint16_t x, uint16_t) { return (uint16_t)(x << n); }); }
inline uint64_t mmx_pslld(uint64_t a, uint64_t n) { return n > 31 ? 0 : mmx_lanes<uint32_t>(a, 0, [n](uint32_t x, uint32_t) { return x << n; }); }
inline uint64_t mmx_psllq(uint64_t a, uint64_t n) { return n > 63 ? 0 : a << n; }
inline uint64_t mmx_psrlw(uint64_t a, uint64_t n) { return n > 15 ? 0 : mmx_lanes<uint16_t>(a, 0, [n](uint16_t x, uint16_t) { return (uint16_t)(x >> n); }); }
inline uint64_t mmx_psrld(uint64_t a, uint64_t n) { return n > 31 ? 0 : mmx_lanes<uint32_t>(a, 0, [n](uint32_t x, uint32_t) { return x >> n; }); }
inline uint64_t mmx_psrlq(uint64_t a, uint64_t n) { return n > 63 ? 0 : a >> n; }
inline uint64_t mmx_psraw(uint64_t a, uint64_t n) { const unsigned k = n > 15 ? 15 : (unsigned)n; return mmx_lanes<int16_t>(a, 0, [k](int16_t x, int16_t) { return (int16_t)(x >> k); }); }
inline uint64_t mmx_psrad(uint64_t a, uint64_t n) { const unsigned k = n > 31 ? 31 : (unsigned)n; return mmx_lanes<int32_t>(a, 0, [k](int32_t x, int32_t) { return x >> k; }); }

template<typename T> inline uint64_t mmx_unpack(uint64_t a, uint64_t b, bool high)
{
    constexpr unsigned bits = sizeof(T) * 8;
    constexpr unsigned lanes = 32 / bits;
    const unsigned shift = high ? 32 : 0;
    uint64_t r = 0;
    for (unsigned i = 0; i < lanes; ++i)
    {
        const uint64_t x = (a >> (shift + i * bits)) & ((1ull << bits) - 1);
        const uint64_t y = (b >> (shift + i * bits)) & ((1ull << bits) - 1);
        r |= x << (2 * i * bits);
        r |= y << ((2 * i + 1) * bits);
    }
    return r;
}

inline uint64_t mmx_punpcklbw(uint64_t a, uint64_t b) { return mmx_unpack<uint8_t>(a, b, false); }
inline uint64_t mmx_punpcklwd(uint64_t a, uint64_t b) { return mmx_unpack<uint16_t>(a, b, false); }
inline uint64_t mmx_punpckldq(uint64_t a, uint64_t b) { return (a & 0xffffffffull) | (b << 32); }
inline uint64_t mmx_punpckhbw(uint64_t a, uint64_t b) { return mmx_unpack<uint8_t>(a, b, true); }
inline uint64_t mmx_punpckhwd(uint64_t a, uint64_t b) { return mmx_unpack<uint16_t>(a, b, true); }
inline uint64_t mmx_punpckhdq(uint64_t a, uint64_t b) { return (a >> 32) | (b & 0xffffffff00000000ull); }

inline uint64_t mmx_packuswb(uint64_t a, uint64_t b)
{
    uint64_t r = 0;
    for (unsigned i = 0; i < 4; ++i)
    {
        r |= (uint64_t)mmx_saturate<uint8_t>((int16_t)(a >> (i * 16))) << (i * 8);
        r |= (uint64_t)mmx_saturate<uint8_t>((int16_t)(b >> (i * 16))) << ((i + 4) * 8);
    }
    return r;
}

inline uint64_t mmx_packsswb(uint64_t a, uint64_t b)
{
    uint64_t r = 0;
    for (unsigned i = 0; i < 4; ++i)
    {
        r |= (uint64_t)(uint8_t)mmx_saturate<int8_t>((int16_t)(a >> (i * 16))) << (i * 8);
        r |= (uint64_t)(uint8_t)mmx_saturate<int8_t>((int16_t)(b >> (i * 16))) << ((i + 4) * 8);
    }
    return r;
}

inline uint64_t mmx_packssdw(uint64_t a, uint64_t b)
{
    uint64_t r = 0;
    for (unsigned i = 0; i < 2; ++i)
    {
        r |= (uint64_t)(uint16_t)mmx_saturate<int16_t>((int32_t)(a >> (i * 32))) << (i * 16);
        r |= (uint64_t)(uint16_t)mmx_saturate<int16_t>((int32_t)(b >> (i * 32))) << ((i + 2) * 16);
    }
    return r;
}

inline uint64_t mmx_pmaddwd(uint64_t a, uint64_t b)
{
    uint64_t r = 0;
    for (unsigned i = 0; i < 2; ++i)
    {
        const int32_t s = (int32_t)(int16_t)(a >> (i * 32)) * (int16_t)(b >> (i * 32)) +
                          (int32_t)(int16_t)(a >> (i * 32 + 16)) * (int16_t)(b >> (i * 32 + 16));
        r |= (uint64_t)(uint32_t)s << (i * 32);
    }
    return r;
}

inline uint64_t mmx_pcmpeqb(uint64_t a, uint64_t b) { return mmx_lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return (uint8_t)(x == y ? 0xff : 0); }); }
inline uint64_t mmx_pcmpeqw(uint64_t a, uint64_t b) { return mmx_lanes<uint16_t>(a, b, [](uint16_t x, uint16_t y) { return (uint16_t)(x == y ? 0xffff : 0); }); }
inline uint64_t mmx_pcmpeqd(uint64_t a, uint64_t b) { return mmx_lanes<uint32_t>(a, b, [](uint32_t x, uint32_t y) { return x == y ? 0xffffffffu : 0u; }); }
inline uint64_t mmx_pcmpgtb(uint64_t a, uint64_t b) { return mmx_lanes<int8_t>(a, b, [](int8_t x, int8_t y) { return (int8_t)(x > y ? -1 : 0); }); }
inline uint64_t mmx_pcmpgtw(uint64_t a, uint64_t b) { return mmx_lanes<int16_t>(a, b, [](int16_t x, int16_t y) { return (int16_t)(x > y ? -1 : 0); }); }
inline uint64_t mmx_pcmpgtd(uint64_t a, uint64_t b) { return mmx_lanes<int32_t>(a, b, [](int32_t x, int32_t y) { return x > y ? -1 : 0; }); }

// The integer instructions SSE added to the MMX registers.
inline uint64_t mmx_pavgb(uint64_t a, uint64_t b) { return mmx_lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return (uint8_t)((x + y + 1) >> 1); }); }
inline uint64_t mmx_pavgw(uint64_t a, uint64_t b) { return mmx_lanes<uint16_t>(a, b, [](uint16_t x, uint16_t y) { return (uint16_t)((x + y + 1) >> 1); }); }
inline uint64_t mmx_pminsw(uint64_t a, uint64_t b) { return mmx_lanes<int16_t>(a, b, [](int16_t x, int16_t y) { return x < y ? x : y; }); }
inline uint64_t mmx_pmaxsw(uint64_t a, uint64_t b) { return mmx_lanes<int16_t>(a, b, [](int16_t x, int16_t y) { return x > y ? x : y; }); }
inline uint64_t mmx_pminub(uint64_t a, uint64_t b) { return mmx_lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return x < y ? x : y; }); }
inline uint64_t mmx_pmaxub(uint64_t a, uint64_t b) { return mmx_lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return x > y ? x : y; }); }
inline uint64_t mmx_pmulhuw(uint64_t a, uint64_t b) { return mmx_lanes<uint16_t>(a, b, [](uint16_t x, uint16_t y) { return (uint16_t)(((uint32_t)x * y) >> 16); }); }
inline uint64_t mmx_psubq(uint64_t a, uint64_t b) { return a - b; }
inline uint64_t mmx_paddq(uint64_t a, uint64_t b) { return a + b; }
inline uint64_t mmx_pmuludq(uint64_t a, uint64_t b) { return (a & 0xffffffffull) * (b & 0xffffffffull); }

inline uint64_t mmx_psadbw(uint64_t a, uint64_t b)
{
    uint64_t sum = 0;
    for (unsigned i = 0; i < 8; ++i)
    {
        const int x = (uint8_t)(a >> (i * 8)), y = (uint8_t)(b >> (i * 8));
        sum += (uint64_t)(x > y ? x - y : y - x);
    }
    return sum;
}

inline uint64_t mmx_pshufw(uint64_t a, unsigned order)
{
    uint64_t r = 0;
    for (unsigned i = 0; i < 4; ++i)
        r |= ((a >> (16 * ((order >> (2 * i)) & 3))) & 0xffffull) << (16 * i);
    return r;
}

inline uint32_t mmx_pmovmskb(uint64_t a)
{
    uint32_t r = 0;
    for (unsigned i = 0; i < 8; ++i)
        r |= (uint32_t)((a >> (i * 8 + 7)) & 1) << i;
    return r;
}

// SSE helpers for the instructions without a direct host intrinsic.
inline __m128 sse_load_low(__m128 v, const uint8_t* p)
{
    alignas(16) float f[4];
    _mm_store_ps(f, v);
    std::memcpy(f, p, 8);
    return _mm_load_ps(f);
}

inline __m128 sse_load_high(__m128 v, const uint8_t* p)
{
    alignas(16) float f[4];
    _mm_store_ps(f, v);
    std::memcpy(f + 2, p, 8);
    return _mm_load_ps(f);
}

inline void sse_store_low(uint8_t* p, __m128 v)
{
    alignas(16) float f[4];
    _mm_store_ps(f, v);
    std::memcpy(p, f, 8);
}

inline void sse_store_high(uint8_t* p, __m128 v)
{
    alignas(16) float f[4];
    _mm_store_ps(f, v);
    std::memcpy(p, f + 2, 8);
}

// comiss/ucomiss: ZF, PF and CF as for an x87 fcomi; OF, SF and AF cleared.
inline void sse_compare(Cpu& c, float a, float b)
{
    fpu_compare_eflags(c, a, b);
}

inline __m128 sse_cvtpi2ps(__m128 v, uint64_t mm)
{
    alignas(16) float f[4];
    _mm_store_ps(f, v);
    f[0] = (float)(int32_t)(uint32_t)mm;
    f[1] = (float)(int32_t)(uint32_t)(mm >> 32);
    return _mm_load_ps(f);
}

inline uint64_t sse_cvtps2pi(__m128 v)
{
    const uint32_t low = (uint32_t)_mm_cvtss_si32(v);
    const uint32_t high = (uint32_t)_mm_cvtss_si32(_mm_shuffle_ps(v, v, 0x55));
    return low | ((uint64_t)high << 32);
}

inline uint64_t sse_cvttps2pi(__m128 v)
{
    const uint32_t low = (uint32_t)_mm_cvttss_si32(v);
    const uint32_t high = (uint32_t)_mm_cvttss_si32(_mm_shuffle_ps(v, v, 0x55));
    return low | ((uint64_t)high << 32);
}

// The guest's rounding mode and flush-to-zero apply to the host's SSE unit, which runs the guest's SSE arithmetic.
inline void sse_set_mxcsr(Cpu& c, uint32_t value)
{
    c.mxcsr = value;
    _mm_setcsr((_mm_getcsr() & ~0xe040u) | (value & 0xe040u));
}
