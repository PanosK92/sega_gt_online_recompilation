#pragma once
#include <array>
#include <cstdint>
#include <immintrin.h>

// Coppermine uses the midpoint of each input bin and rounds its normalized
// significand to 12 fraction bits. Keep the estimates independent of the
// host CPU vendor and of the guest's floating-point rounding mode.
struct Pentium3EstimateTables
{
    std::array<uint16_t, 2048> reciprocal;
    std::array<uint16_t, 2048> reciprocal_sqrt;

    Pentium3EstimateTables()
    {
        for (unsigned i = 0; i < 2048; ++i)
        {
            const unsigned rcp_bin = 4097 + 2 * i; // midpoint = rcp_bin / 4096
            reciprocal[i] = uint16_t((8192 * 4096 + rcp_bin / 2) / rcp_bin - 4096);

            const unsigned sqrt_bin = 2049 + 2 * (i & 1023);
            const unsigned denominator = (i < 1024 ? 2 : 1) * sqrt_bin;
            constexpr uint64_t numerator = uint64_t(8192) * 8192 * 2048;
            // Round sqrt(numerator / denominator) by comparing squared half-integers.
            unsigned low = 4096, high = 8192;
            while (low < high)
            {
                const unsigned middle = (low + high) / 2;
                const uint64_t twice_half = 2 * middle + 1;
                if (twice_half * twice_half * denominator < 4 * numerator) low = middle + 1;
                else high = middle;
            }
            reciprocal_sqrt[i] = uint16_t(low - 4096);
        }
    }
};

inline const Pentium3EstimateTables pentium3_estimate_tables;

template<bool SquareRoot>
inline uint32_t pentium3_estimate_bits(uint32_t bits)
{
    const uint32_t sign = bits & 0x80000000u;
    const unsigned exponent = (bits >> 23) & 255, fraction = bits & 0x7fffffu;
    if (exponent == 0) return sign | 0x7f800000u; // Inputs below normal act as signed zero.
    if (exponent == 255 && fraction) return bits | 0x00400000u;
    if constexpr (SquareRoot)
        if (sign) return 0xffc00000u;
    if (exponent == 255) return sign;
    if constexpr (SquareRoot)
    {
        const unsigned index = ((exponent & 1) << 10) | (fraction >> 13);
        return ((380 - exponent) / 2 << 23) | (uint32_t(pentium3_estimate_tables.reciprocal_sqrt[index]) << 11);
    }
    if (exponent >= 253) return sign; // Flush an underflowed reciprocal.
    return sign | ((253 - exponent) << 23) | (uint32_t(pentium3_estimate_tables.reciprocal[fraction >> 12]) << 11);
}

template<bool SquareRoot, unsigned Lanes>
inline __m128 pentium3_estimate(__m128 input)
{
    alignas(16) uint32_t lanes[4];
    _mm_store_si128(reinterpret_cast<__m128i*>(lanes), _mm_castps_si128(input));
    for (unsigned i = 0; i < Lanes; ++i) lanes[i] = pentium3_estimate_bits<SquareRoot>(lanes[i]);
    return _mm_castsi128_ps(_mm_load_si128(reinterpret_cast<const __m128i*>(lanes)));
}
