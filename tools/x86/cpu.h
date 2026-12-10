#pragma once
// Shared by the x86 ports. Each game defines unsupported, stop and untranslated, and the x86_ops.h hooks
// (x86_divide_error, x86_cpuid, x86_rdtsc), for its platform.
#include <cmath>
#include <cstdint>
#include <cstring>
#include <xmmintrin.h>

#ifndef _MSC_VER
#ifndef __forceinline
#define __forceinline inline __attribute__((always_inline))
#endif
#endif

struct Cpu;
#ifdef X86_MMIO_PAGE
uint64_t x86_read_mmio(const Cpu& cpu, uint32_t address, unsigned width);
void x86_write_mmio(Cpu& cpu, uint32_t address, uint64_t value, unsigned width);
#endif
using PageFunction = uint32_t (*)(Cpu&, uint32_t);

// The x86 guest: eight general registers (eax, ecx, edx, ebx, esp, ebp, esi, edi), the arithmetic flags as separate
// bytes, the x87 stack, the MMX registers and the SSE registers. Guest addresses are offsets into one reserved 4 GiB host region.
struct Cpu
{
    uint32_t r[8] = {};
    uint8_t cf = 0, pf = 0, af = 0, zf = 0, sf = 0, of = 0, df = 0;
    uint32_t eflags_other = 0x202;
    uint32_t fs_base = 0;
    uint32_t eip = 0;

    double fpr[8] = {};
    unsigned ftop = 0;
    uint16_t fcw = 0x027f;
    uint16_t fsw = 0;
    uint64_t mm[8] = {};
    __m128 xmm[8] = {};
    uint32_t mxcsr = 0x1f80;

    uint8_t* mem = nullptr;

    __forceinline uint8_t* host(uint32_t a) const { return mem + a; }
    template<class T> __forceinline T read_integer(uint32_t a) const
    {
#ifdef X86_MMIO_PAGE
        if ((a & 0xfffff000u) == X86_MMIO_PAGE)
            return static_cast<T>(x86_read_mmio(*this, a, sizeof(T)));
#endif
        T value;
        std::memcpy(&value, mem + a, sizeof(T));
        return value;
    }
    template<class T> __forceinline void write_integer(uint32_t a, T value)
    {
#ifdef X86_MMIO_PAGE
        if ((a & 0xfffff000u) == X86_MMIO_PAGE)
        {
            x86_write_mmio(*this, a, value, sizeof(T));
            return;
        }
#endif
        std::memcpy(mem + a, &value, sizeof(T));
    }
    __forceinline uint8_t rd8(uint32_t a) const { return read_integer<uint8_t>(a); }
    __forceinline uint16_t rd16(uint32_t a) const { return read_integer<uint16_t>(a); }
    __forceinline uint32_t rd32(uint32_t a) const { return read_integer<uint32_t>(a); }
    __forceinline uint64_t rd64(uint32_t a) const { return read_integer<uint64_t>(a); }
    __forceinline void wr8(uint32_t a, uint8_t v) { write_integer(a, v); }
    __forceinline void wr16(uint32_t a, uint16_t v) { write_integer(a, v); }
    __forceinline void wr32(uint32_t a, uint32_t v) { write_integer(a, v); }
    __forceinline void wr64(uint32_t a, uint64_t v) { write_integer(a, v); }
    __forceinline float rdf32(uint32_t a) const { float v; std::memcpy(&v, mem + a, 4); return v; }
    __forceinline double rdf64(uint32_t a) const { double v; std::memcpy(&v, mem + a, 8); return v; }
    __forceinline void wrf32(uint32_t a, float v) { std::memcpy(mem + a, &v, 4); }
    __forceinline void wrf64(uint32_t a, double v) { std::memcpy(mem + a, &v, 8); }
    double rdf80(uint32_t a) const;
    void wrf80(uint32_t a, double v);

    __forceinline void push32(uint32_t v) { r[4] -= 4; wr32(r[4], v); }
    __forceinline uint32_t pop32() { const uint32_t v = rd32(r[4]); r[4] += 4; return v; }
    __forceinline void push16(uint16_t v) { r[4] -= 2; wr16(r[4], v); }
    __forceinline uint32_t pop16() { const uint32_t v = rd16(r[4]); r[4] += 2; return v; }
    void pushad();
    void popad();

    uint32_t get_eflags() const;
    void set_eflags(uint32_t value);
    void set_flags_low(uint8_t value);

    // x87: st(i) is fpr[(ftop + i) & 7]. Results are rounded to the precision the control word selects; Direct3D
    // leaves it at single precision, which the game's arithmetic depends on.
    __forceinline double& st(unsigned i) { return fpr[(ftop + i) & 7]; }
    __forceinline void fpush(double v) { ftop = (ftop - 1) & 7; fpr[ftop] = fround(v); }
    __forceinline void fpop() { ftop = (ftop + 1) & 7; }
    __forceinline double fround(double v) const { return (fcw & 0x0300) == 0 ? (double)(float)v : v; }
    __forceinline uint16_t get_fsw() const { return (uint16_t)((fsw & ~0x3800u) | ((ftop & 7) << 11)); }
    void finit() { ftop = 0; fcw = 0x037f; fsw = 0; }

    uint32_t unsupported(uint32_t pc, const char* instruction);
    uint32_t stop(uint32_t pc, const char* instruction);
    uint32_t untranslated(uint32_t pc);
};

// PF: set when the low byte of a result has an even number of set bits.
__forceinline uint8_t parity(uint32_t value)
{
    const uint32_t folded = (value ^ (value >> 4)) & 0xf;
    return (uint8_t)(((0x6996u >> folded) & 1) ^ 1);
}

void register_pages(PageFunction* table);
extern const uint64_t code_fnv;
extern const uint32_t code_base;
extern const uint32_t code_pages;
