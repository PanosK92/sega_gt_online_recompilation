#include "cpu.h"

double Cpu::rdf80(uint32_t a) const
{
    const uint64_t mantissa = rd64(a);
    const uint16_t top = rd16(a + 8);
    const int exponent = top & 0x7fff;
    const bool negative = top & 0x8000;
    if (!exponent && !mantissa)
        return negative ? -0.0 : 0.0;
    if (exponent == 0x7fff)
        return negative ? -HUGE_VAL : HUGE_VAL;
    const double value = std::ldexp((double)mantissa, exponent - 16383 - 63);
    return negative ? -value : value;
}

void Cpu::wrf80(uint32_t a, double v)
{
    uint64_t mantissa = 0;
    uint16_t top = std::signbit(v) ? 0x8000 : 0;
    if (v != 0.0)
    {
        int exponent = 0;
        const double fraction = std::frexp(std::fabs(v), &exponent);
        mantissa = (uint64_t)std::ldexp(fraction, 64);
        top |= (uint16_t)(exponent - 1 + 16383);
    }
    wr64(a, mantissa);
    wr16(a + 8, top);
}

void Cpu::pushad()
{
    const uint32_t original_esp = r[4];
    push32(r[0]);
    push32(r[1]);
    push32(r[2]);
    push32(r[3]);
    push32(original_esp);
    push32(r[5]);
    push32(r[6]);
    push32(r[7]);
}

void Cpu::popad()
{
    r[7] = pop32();
    r[6] = pop32();
    r[5] = pop32();
    r[4] += 4;
    r[3] = pop32();
    r[2] = pop32();
    r[1] = pop32();
    r[0] = pop32();
}

uint32_t Cpu::get_eflags() const
{
    return (eflags_other & ~0x0cd5u) | 2u | cf | (pf << 2) | (af << 4) | (zf << 6) | (sf << 7) | ((uint32_t)df << 10) | ((uint32_t)of << 11);
}

void Cpu::set_eflags(uint32_t value)
{
    cf = value & 1;
    pf = (value >> 2) & 1;
    af = (value >> 4) & 1;
    zf = (value >> 6) & 1;
    sf = (value >> 7) & 1;
    df = (value >> 10) & 1;
    of = (value >> 11) & 1;
    eflags_other = (value & 0x00240200u) | 0x202u;
}

void Cpu::set_flags_low(uint8_t value)
{
    cf = value & 1;
    pf = (value >> 2) & 1;
    af = (value >> 4) & 1;
    zf = (value >> 6) & 1;
    sf = (value >> 7) & 1;
}
