#define NOMINMAX
#include "xbox/native_services_internal.h"
#include "xbox/fixed_transforms.h"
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
uint32_t finish_state_frame(Cpu& cpu, uint32_t locals, uint32_t arguments)
{
    const auto sp = cpu.r[4];
    const auto result = sp + locals;
    cpu.cf = result < sp;
    cpu.of = ((~(sp ^ locals) & (sp ^ result)) >> 31) != 0;
    cpu.af = ((sp ^ locals ^ result) & 16) != 0;
    cpu.zf = result == 0;
    cpu.sf = result >> 31;
    cpu.pf = parity(result);
    cpu.r[4] = result;
    const auto caller = cpu.pop32();
    cpu.r[4] += arguments;
    return caller;
}

uint32_t emit_light_colors(Cpu& cpu)
{
    // D3D writes ambient, diffuse and specular RGB in consecutive NV097 methods.
    cpu.push32(cpu.r[3]);
    auto sides = cpu.rd32(0x214f24);
    if (sides > 1) return 0x20f651;
    cpu.push32(cpu.r[5]);
    const auto light = cpu.rd32(cpu.r[4] + 12);
    cpu.push32(cpu.r[6]);
    cpu.push32(cpu.r[7]);
    const auto device = cpu.rd32(0x214f88);
    auto material = device + 0xf00;
    cpu.wr32(cpu.r[0], (light + 0x4820) << 7);
    for (;;)
    {
        constexpr unsigned source_offsets[] = {0x24, 4, 0x14};
        constexpr unsigned material_offsets[] = {0x10, 0, 0x20};
        for (unsigned group = 0; group < 3; ++group)
        {
            const bool copy = (cpu.r[2] & (0xcu << (2 * group))) != 0;
            for (unsigned component = 0; component < 3; ++component)
            {
                const auto source = cpu.r[1] + source_offsets[group] + 4 * component;
                const auto output = cpu.r[0] + 4 + 12 * group + 4 * component;
                if (copy) cpu.wr32(output, cpu.rd32(source));
                else
                {
                    const auto factor = material + material_offsets[group] + 4 * component;
                    const bool light_first = group == 1 && component == 0;
                    cpu.fpush(cpu.rdf32(light_first ? source : factor));
                    cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(light_first ? factor : source));
                    cpu.wrf32(output, (float)cpu.st(0));
                    cpu.fpop();
                }
            }
        }
        cpu.r[0] += 40;
        if (!sides) break;
        --sides;
        cpu.wr32(cpu.r[0], (cpu.rd32(cpu.r[4] + 20) + 0x9030) << 6);
        cpu.r[2] >>= 8;
        material = device + 0xf44;
    }
    x86_compare_flags<4>(cpu, 0u, 0u);
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.r[5] = cpu.pop32();
    cpu.r[3] = cpu.pop32();
    const auto caller = cpu.pop32();
    cpu.r[4] += 4;
    return caller;
}

uint32_t write_light_colors(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    return emit_light_colors(cpu);
}

// The fractional-power branch of the SDK coefficient calculation calls
// 0x20c3b0 with one float. The two saved status words select the reciprocal
// and scaling steps and remain visible in the caller's scratch stack.
void specular_exponential(Cpu& cpu)
{
    cpu.push32(cpu.r[5]);
    cpu.r[5] = cpu.r[4];
    cpu.r[4] -= 8;
    cpu.fpush(cpu.rdf32(cpu.r[5] + 8));
    cpu.r[1] &= 0xffff00ff;
    // FLDL2E loads the extended constant; FMULP rounds the product.
    cpu.st(0) = cpu.fround(1.442695040888963407359924681001892 * cpu.st(0));
    cpu.fpush(cpu.st(0));
    cpu.st(0) = fpu_round_int(cpu, cpu.st(0));
    fpu_compare(cpu, cpu.st(0), 0.0);
    cpu.wr16(cpu.r[5] - 8, cpu.get_fsw());
    std::swap(cpu.st(0), cpu.st(1));
    cpu.st(0) = cpu.fround(cpu.st(0) - cpu.st(1));
    fpu_compare(cpu, cpu.st(0), 0.0);
    cpu.wr16(cpu.r[5] - 4, cpu.get_fsw());
    cpu.st(0) = std::exp2(std::fabs(cpu.st(0))) - 1.0;
    cpu.fpush(1.0);
    cpu.st(1) = cpu.fround(cpu.st(0) + cpu.st(1));
    cpu.fpop();
    if (cpu.rd16(cpu.r[5] - 3) & 1)
    {
        cpu.fpush(1.0);
        cpu.st(1) = cpu.fround(cpu.st(0) / cpu.st(1));
        cpu.fpop();
    }
    if (!(cpu.rd16(cpu.r[5] - 7) & 0x40))
        cpu.st(0) = std::ldexp(cpu.st(0), (int)std::trunc(cpu.st(1)));
    x86_compare_flags<1>(cpu, 0u, 0u);
    std::swap(cpu.st(0), cpu.st(1));
    cpu.fpop();
    cpu.r[4] = cpu.r[5];
    cpu.r[5] = cpu.pop32();
    cpu.eip = cpu.pop32();
    cpu.r[4] += 4;
}

uint32_t specular_coefficients(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    if (cpu.eip == 0x20bc90)
    {
        cpu.push32(cpu.r[1]);
        const auto power = cpu.rdf32(cpu.r[4] + 8);
        cpu.fpush(power);
        fpu_compare(cpu, cpu.st(0), cpu.rdf32(0x29ac34));
        cpu.fpop();
        cpu.r[0] = (cpu.r[0] & 0xffff0000u) | cpu.get_fsw();
        x86_compare_flags<1>(cpu, (cpu.r[0] >> 8) & 5, 0);
        if (!cpu.pf)
        {
            cpu.fpush(cpu.rdf32(0x29ac3c));
            cpu.fpush(power);
            fpu_compare(cpu, cpu.st(0), cpu.st(1));
            cpu.fpop();
            cpu.fpop();
            cpu.r[0] = (cpu.r[0] & 0xffff0000u) | cpu.get_fsw();
            x86_compare_flags<1>(cpu, (cpu.r[0] >> 8) & 0x44, 0);
            if (cpu.pf)
            {
                cpu.fpush(cpu.rdf32(0x2c1af0));
                cpu.push32(cpu.r[1]);
                cpu.st(0) = cpu.fround(cpu.st(0) / power);
                cpu.wrf32(cpu.r[4], (float)cpu.st(0));
                cpu.fpop();
                cpu.push32(0x20bcd0);
                specular_exponential(cpu);
            }
            else cpu.fpush(cpu.rdf32(0x29ac3c));
            cpu.eip = 0x20bcd0;
        }
        else
        {
            cpu.r[2] = cpu.rd32(cpu.r[4] + 8);
            cpu.push32(cpu.r[2]);
            cpu.push32(0x20bd02);
            // FLDLN2 / FYL2X produces ln(power) in extended precision, even
            // with the x87 precision control set to single. The following
            // multiply is the first precision-controlled rounding.
            cpu.fpush(0.693147180559945309417232121458);
            cpu.fpush(power);
            cpu.fpop();
            cpu.st(0) = std::log(double(power));
            cpu.eip = cpu.pop32();
            cpu.r[4] += 4;
        }
    }
    if (cpu.eip == 0x20bcd0)
    {
        cpu.r[0] = cpu.rd32(cpu.r[4] + 12);
        cpu.fpush(cpu.st(0));
        cpu.r[1] = cpu.rd32(cpu.r[4] + 16);
        cpu.st(0) = -cpu.st(0);
        cpu.wrf32(cpu.r[0], (float)cpu.st(0));
        cpu.fpop();
        cpu.fpush(cpu.rdf32(0x29ac34));
        cpu.st(0) = cpu.fround(cpu.st(0) - cpu.st(1));
        cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(cpu.r[4] + 8));
        cpu.st(0) = cpu.fround(cpu.rdf32(0x29ac34) - cpu.st(0));
        cpu.wrf32(cpu.r[1], (float)cpu.st(0));
        cpu.fpop();
        cpu.fpop();
    }
    else
    {
        if (cpu.eip == 0x20bd02)
        {
            cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(0x2c1aec));
            cpu.wrf32(cpu.r[4] + 8, (float)cpu.st(0));
            cpu.fpop();
            cpu.push32(cpu.rd32(cpu.r[4] + 8));
            cpu.push32(0x20bd16);
            cpu.r[0] = _mm_cvttss_si32(_mm_set_ss(cpu.rdf32(cpu.r[4] + 4)));
            cpu.eip = cpu.pop32();
            cpu.r[4] += 4;
        }
        const uint32_t offset = cpu.r[0] * 4;
        cpu.r[1] = cpu.rd32(cpu.r[4] + 12);
        cpu.wr32(cpu.r[4], cpu.r[0]);
        cpu.fpush((int32_t)cpu.r[0]);
        cpu.r[2] = cpu.rd32(cpu.r[4] + 16);
        const double fraction = cpu.st(0) = cpu.fround(cpu.rdf32(cpu.r[4] + 8) - cpu.st(0));
        cpu.fpush(cpu.rdf32(0x29ac34));
        const double weight = cpu.st(0) = cpu.fround(cpu.st(0) - fraction);
        cpu.fpush(weight);
        cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(0x2132c8 + offset));
        cpu.fpush(fraction);
        cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(0x2132cc + offset));
        cpu.st(1) = cpu.fround(cpu.st(0) + cpu.st(1));
        cpu.fpop();
        cpu.wrf32(cpu.r[1], (float)cpu.st(0));
        cpu.fpop();
        cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(0x213248 + offset));
        std::swap(cpu.st(0), cpu.st(1));
        cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(0x21324c + offset));
        cpu.st(1) = cpu.fround(cpu.st(0) + cpu.st(1));
        cpu.fpop();
        cpu.wrf32(cpu.r[2], (float)cpu.st(0));
        cpu.fpop();
    }
    cpu.r[1] = cpu.pop32();
    const auto caller = cpu.pop32();
    cpu.r[4] += 12;
    return caller;
}

uint32_t write_specular_parameters(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                                   XboxAudio& audio, std::ostream& log)
{
    if (cpu.eip == 0x20f900)
    {
        cpu.r[4] -= 24;
        cpu.push32(cpu.r[3]);
        cpu.r[3] = cpu.rd32(0x214f24);
        cpu.push32(cpu.r[6]);
        cpu.push32(cpu.r[7]);
        cpu.r[7] = cpu.rd32(0x214f88);
        cpu.r[6] = cpu.r[0];
    }
    for (;;)
    {
        const auto frame = cpu.r[4];
        const bool front = cpu.eip == 0x20f900 || cpu.eip == 0x20f934 || cpu.eip == 0x20f963;
        if (cpu.eip == 0x20f900 || cpu.eip == 0x20f9a2)
        {
            const auto power = cpu.rd32(cpu.r[7] + (front ? 0xf40 : 0xf84));
            cpu.r[front ? 1 : 0] = frame + 20;
            cpu.push32(frame + 20);
            cpu.r[front ? 2 : 1] = frame + 16;
            cpu.push32(frame + 16);
            cpu.r[front ? 0 : 2] = power;
            cpu.push32(power);
            cpu.wr32(frame + 12, power);
            cpu.wr32(cpu.r[6], front ? 0x1809e0 : 0x181e28);
            cpu.push32(front ? 0x20f934 : 0x20f9c2);
        }
        else if (cpu.eip == 0x20f934 || cpu.eip == 0x20f9c2)
        {
            // The third coefficient is (a + 1) - b. For the second triplet
            // the retail SDK scales the material power before interpolation.
            cpu.fpush(cpu.rdf32(frame + 16));
            cpu.st(0) = cpu.fround(cpu.st(0) + cpu.rdf32(0x29ac34));
            cpu.r[front ? 1 : 0] = frame + 28;
            cpu.push32(frame + 28);
            cpu.r[front ? 2 : 1] = frame + 24;
            cpu.st(0) = cpu.fround(cpu.st(0) - cpu.rdf32(frame + 20));
            cpu.push32(frame + 24);
            cpu.push32(cpu.r[1]);
            cpu.wrf32(frame + 32, (float)cpu.st(0));
            cpu.fpop();
            cpu.fpush(cpu.rdf32(frame + 12));
            cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(0x29ac44));
            cpu.wrf32(cpu.r[4], (float)cpu.st(0));
            cpu.fpop();
            cpu.push32(front ? 0x20f963 : 0x20f9f1);
        }
        else
        {
            cpu.fpush(cpu.rdf32(frame + 24));
            cpu.st(0) = cpu.fround(cpu.st(0) + cpu.rdf32(0x29ac34));
            cpu.st(0) = cpu.fround(cpu.st(0) - cpu.rdf32(frame + 28));
            const auto ring = cpu.r[6];
            cpu.wr32(ring + 4, cpu.rd32(frame + 16));
            cpu.wr32(ring + 8, cpu.rd32(frame + 20));
            cpu.wr32(ring + 12, cpu.rd32(frame + 32));
            cpu.wr32(ring + 16, cpu.rd32(frame + 24));
            cpu.wr32(ring + 20, cpu.rd32(frame + 28));
            cpu.wrf32(ring + 24, (float)cpu.st(0));
            cpu.fpop();
            if (graphics) graphics->record_specular_packet(!front);
            cpu.r[1] = cpu.rd32(frame + (front ? 28 : 32));
            cpu.r[2] = cpu.rd32(frame + (front ? 32 : 24));
            cpu.r[6] += 28;
            if (!front) --cpu.r[3];
            if (!cpu.r[3])
            {
                cpu.r[7] = cpu.pop32();
                cpu.r[0] = cpu.r[6];
                cpu.r[6] = cpu.pop32();
                cpu.r[3] = cpu.pop32();
                return finish_state_frame(cpu, 24, 0);
            }
            cpu.eip = 0x20f9a2;
            continue;
        }
        cpu.eip = 0x20bc90;
        if (graphics) graphics->consume_commands(cpu, log);
        const auto next = specular_coefficients(cpu, files, graphics, input, audio, log);
        if (next != 0x20f934 && next != 0x20f963 && next != 0x20f9c2 && next != 0x20f9f1) return next;
        cpu.eip = next;
    }
}

uint32_t emit_material_colors(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    cpu.r[4] -= 28;
    const auto device = cpu.rd32(0x214f88);
    auto remaining = cpu.rd32(0x214f24);
    cpu.push32(cpu.r[3]);
    cpu.push32(cpu.r[5]);
    cpu.push32(cpu.r[6]);
    cpu.push32(cpu.r[7]);
    const auto frame = cpu.r[4];
    cpu.wr32(frame + 40, device);
    cpu.wr32(frame + 36, remaining);
    bool back = false;
    for (;;)
    {
        const auto packed = cpu.rd32(back ? 0x214eb8 : 0x214ebc);
        const auto material = device + (back ? 0xf44 : 0xf00);
        const auto factor = cpu.rdf32(0x2a2844);
        const auto sources = cpu.rd32(frame + 48);
        // Red stays on the x87 stack. The SDK spills green and blue to float
        // before multiplying by the material, also in double precision mode.
        cpu.fpush((packed >> 16) & 255);
        cpu.st(0) = cpu.fround(cpu.st(0) * factor);
        cpu.fpush((packed >> 8) & 255);
        cpu.st(0) = cpu.fround(cpu.st(0) * factor);
        cpu.wrf32(frame + 20, (float)cpu.st(0));
        cpu.fpop();
        cpu.fpush(packed & 255);
        cpu.st(0) = cpu.fround(cpu.st(0) * factor);
        cpu.wrf32(frame + 16, (float)cpu.st(0));
        cpu.fpop();

        if (sources & 0xc)
        {
            cpu.wrf32(frame + 24, (float)cpu.st(0));
            cpu.fpop();
            cpu.wr32(frame + 28, cpu.rd32(frame + 20));
            cpu.wr32(frame + 32, cpu.rd32(frame + 16));
            cpu.fpush(cpu.rdf32(material + 48));
            cpu.fpush(cpu.rdf32(material + 52));
            cpu.wr32(frame + 16, cpu.rd32(material + 56));
        }
        else
        {
            const bool vertex_color = (sources & 3) != 0;
            for (unsigned channel = 0; channel < 3; ++channel)
            {
                if (channel) cpu.fpush(cpu.rdf32(frame + (channel == 1 ? 20 : 16)));
                cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(material + 16 + channel * 4));
                if (!vertex_color) cpu.st(0) = cpu.fround(cpu.st(0) + cpu.rdf32(material + 48 + channel * 4));
                cpu.wr32(frame + 24 + channel * 4, vertex_color ? 0x3f800000u : 0);
            }
            cpu.wrf32(frame + 16, (float)cpu.st(0));
            cpu.fpop();
        }
        const auto ring = cpu.r[0];
        std::swap(cpu.st(0), cpu.st(1));
        cpu.wr32(ring + 12, cpu.rd32(frame + 16));
        cpu.wrf32(ring + 4, (float)cpu.st(0));
        cpu.fpop();
        cpu.wr32(ring + 20, cpu.rd32(frame + 24));
        cpu.wrf32(ring + 8, (float)cpu.st(0));
        cpu.fpop();
        cpu.wr32(ring + 24, cpu.rd32(frame + 28));
        cpu.wr32(ring, back ? 0xc17a0 : 0xc0a10);
        cpu.wr32(ring + 16, back ? 0xc17b0 : 0xc03a8);
        cpu.wr32(ring + 28, cpu.rd32(frame + 32));
        cpu.wr32(ring + 32, back ? 0x417ac : 0x403b4);
        cpu.wr32(ring + 36, cpu.rd32(material + 12));
        cpu.r[0] += 40;
        cpu.r[2] = remaining;
        cpu.r[1] = --remaining;
        cpu.wr32(frame + 36, remaining);
        if (!cpu.r[2]) break;
        cpu.wr32(frame + 48, sources >> 8);
        back = true;
    }
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.r[5] = cpu.pop32();
    cpu.r[3] = cpu.pop32();
    return finish_state_frame(cpu, 28, 4);
}

uint32_t color_material_sources(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    cpu.r[1] = cpu.rd32(0x214e94);
    cpu.r[0] = 0;
    x86_compare_flags<4>(cpu, cpu.r[1], 0);
    if (!cpu.zf)
    {
        uint32_t sources = cpu.rd32(0x214e98);
        for (unsigned slot = 1; slot < 8; ++slot)
            sources = (sources << 2) | cpu.rd32(0x214e98 + slot * 4);
        const auto device = cpu.rd32(0x214f88);
        cpu.r[1] = cpu.rd32(cpu.rd32(device + 0x794) + 4);
        const auto declaration = cpu.r[1];
        if (!(declaration & 0x400)) sources &= 0xffffffaa;
        if (!(declaration & 0x800)) sources &= 0xffffff55;
        if (!(declaration & 0x1000)) sources &= 0xffffaaff;
        x86_compare_flags<1>(cpu, (declaration >> 8) & 0x20, 0);
        if (cpu.zf)
        {
            sources &= 0xffff55ff;
            x86_compare_flags<4>(cpu, sources, 0);
        }
        cpu.r[0] = sources;
    }
    return cpu.pop32();
}

uint32_t prepare_light_control(Cpu& cpu)
{
    if (cpu.eip == 0x20fa40)
    {
        cpu.r[4] -= 44;
        cpu.push32(cpu.r[3]);
        cpu.push32(cpu.r[5]);
        cpu.r[5] = cpu.rd32(cpu.r[4] + 56);
        cpu.r[0] = cpu.rd32(cpu.r[5]);
        x86_compare_flags<4>(cpu, cpu.r[0], cpu.rd32(cpu.r[5] + 4));
        cpu.push32(cpu.r[6]);
        cpu.push32(cpu.r[7]);
        if (!cpu.cf)
        {
            cpu.push32(0x20fa58);
            return 0x20b9f0;
        }
        cpu.eip = 0x20fa58;
    }
    if (cpu.eip == 0x20fa58)
    {
        cpu.r[1] = cpu.rd32(cpu.r[4] + 0x44);
        cpu.r[6] = cpu.r[0];
        x86_compare_flags<1>(cpu, (cpu.r[1] >> 8) & 0x10, 0);
        if (cpu.zf) return 0x20fb32;

        const auto device = cpu.r[5];
        cpu.r[3] = 1;
        cpu.r[1] = cpu.rd32(0x214e8c) || (cpu.rd8(device + 8) & 0x40);
        cpu.r[2] = cpu.rd32(device + 0x794);
        x86_compare_flags<1>(cpu, cpu.rd8(cpu.r[2] + 4) & 0x12, 0);
        bool fixed_lighting = cpu.zf;
        if (fixed_lighting)
        {
            cpu.r[2] = cpu.rd32(0x214e88);
            x86_compare_flags<4>(cpu, cpu.r[2], 0);
            fixed_lighting = !cpu.zf;
        }
        if (fixed_lighting)
        {
            cpu.r[2] = cpu.rd32(device + 0x1928) & ~0x10u;
            x86_compare_flags<4>(cpu, cpu.r[2], 1);
            fixed_lighting = !cpu.zf;
        }
        if (!fixed_lighting)
        {
            const auto ring = cpu.r[6];
            cpu.wr32(ring, 0x40314);
            cpu.wr32(ring + 4, 0);
            cpu.wr32(ring + 8, 0x403b8);
            cpu.wr32(ring + 12, cpu.r[1]);
            cpu.wr32(ring + 16, 0x40294);
            cpu.wr32(ring + 20, 0x20001);
            cpu.r[6] += 24;
            return 0x20fb32;
        }
        cpu.r[7] = 1;
        x86_compare_flags<4>(cpu, cpu.r[1], 0);
        if (!cpu.zf)
        {
            cpu.r[1] = cpu.rd32(0x214e90);
            if (cpu.r[1]) cpu.r[1] = cpu.rd32(device + 0x7cc);
            x86_compare_flags<4>(cpu, cpu.r[1], 0);
            if (!cpu.zf) cpu.r[7] = 0x10001;
            cpu.push32(0x20fac9);
            return 0x20f900;
        }
        cpu.eip = 0x20facb;
    }
    if (cpu.eip == 0x20fac9 || cpu.eip == 0x20facb)
    {
        if (cpu.eip == 0x20fac9) cpu.r[6] = cpu.r[0];
        const auto ring = cpu.r[6];
        cpu.wr32(ring, 0x40294);
        cpu.wr32(ring + 4, cpu.r[7]);
        cpu.wr32(ring + 8, 0x40314);
        cpu.wr32(ring + 12, cpu.r[3]);
        cpu.wr32(ring + 16, 0x403b8);
        cpu.wr32(ring + 20, cpu.r[3]);
        cpu.push32(0x20faed);
        return 0x20e930;
    }
    if (cpu.eip == 0x20faed)
    {
        cpu.wr32(cpu.r[5] + 0x7d0, cpu.r[0]);
        cpu.wr32(cpu.r[6] + 24, 0x40298);
        cpu.wr32(cpu.r[6] + 28, cpu.r[0]);
        cpu.push32(cpu.r[0]);
        cpu.r[0] = cpu.r[6] + 32;
        cpu.push32(0x20fb06);
        return 0x20f740;
    }
    cpu.r[6] = cpu.r[0];
    return 0x20fb32;
}

uint32_t write_dirty_light_banks(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input, XboxAudio& audio, std::ostream& log)
{
    if (cpu.eip < 0x20fb32)
    {
        const auto entry = cpu.eip;
        auto next = prepare_light_control(cpu);
        if (graphics)
        {
            graphics->record_light_control(entry, next);
            graphics->consume_commands(cpu, log);
        }
        if (next == 0x20f900 && xbox_platform_service(next))
        {
            cpu.eip = next;
            cpu.eip = write_specular_parameters(cpu, files, graphics, input, audio, log);
            if (graphics) graphics->consume_commands(cpu, log);
            if (cpu.eip != 0x20fac9) return cpu.eip;
            next = prepare_light_control(cpu);
            if (graphics)
            {
                graphics->record_light_control(0x20fac9, next);
                graphics->consume_commands(cpu, log);
            }
        }
        if (next == 0x20e930)
        {
            cpu.eip = next;
            cpu.eip = color_material_sources(cpu, files, graphics, input, audio, log);
            if (graphics) graphics->consume_commands(cpu, log);
            if (cpu.eip != 0x20faed) return cpu.eip;
            next = prepare_light_control(cpu);
            if (graphics) graphics->consume_commands(cpu, log);
        }
        if (next == 0x20f740)
        {
            cpu.eip = next;
            cpu.eip = emit_material_colors(cpu, files, graphics, input, audio, log);
            if (graphics) graphics->consume_commands(cpu, log);
            if (cpu.eip != 0x20fb06) return cpu.eip;
            next = prepare_light_control(cpu);
        }
        if (next != 0x20fb32) return next;
        cpu.eip = next;
    }
    const auto sp = cpu.r[4], device = cpu.r[5];
    if (cpu.eip == 0x20fb32)
    {
        if (graphics) graphics->record_light_bank_scan();
        cpu.r[2] = cpu.rd32(sp + 0x44);
        if (cpu.r[2] & 0xff8000)
        {
            cpu.wr32(sp + 0x14, cpu.rd32(device + 0x7d0));
            cpu.r[0] = cpu.rd32(device + 0x7cc);
            cpu.wr32(cpu.r[6], 0x403bc);
            cpu.wr32(cpu.r[6] + 4, cpu.r[0]);
            cpu.r[6] += 8;
            cpu.r[1] = 0;
            cpu.r[0] = device + 0x7ac;
            cpu.wr32(sp + 0x40, 0);
            cpu.r[3] = 0x41024;
            cpu.wr32(sp + 0x10, cpu.r[0]);
            cpu.eip = 0x20fb80;
        }
    }
    while (cpu.eip == 0x20fb80 || cpu.eip == 0x20fd5b)
    {
        if (cpu.eip == 0x20fb80)
        {
            cpu.r[0] = cpu.rd32(sp + 0x10);
            cpu.r[7] = cpu.rd32(cpu.r[0]);
            if (cpu.r[7])
            {
                cpu.r[0] = 0x10000u << (cpu.r[1] & 31);
                const auto dirty = cpu.r[2] & cpu.r[0];
                if (dirty || (cpu.r[2] & 0x8000))
                {
                    // Both SDK branches reserve at the current PUT before writing
                    // colors. A full ring resumes after the original MakeSpace call.
                    const auto cursor = cpu.r[6], limit = cpu.rd32(device + 4);
                    x86_compare_flags<4>(cpu, cursor, limit);
                    cpu.wr32(device, cursor);
                    cpu.r[0] = cursor;
                    if (cursor >= limit)
                    {
                        cpu.push32(dirty ? 0x20fbd6 : 0x20fbb0);
                        return 0x20b9f0;
                    }
                    cpu.push32(cpu.rd32(sp + 0x40));
                    cpu.r[2] = cpu.rd32(sp + 0x14);
                    cpu.r[1] = cpu.r[7];
                    const auto after = dirty ? 0x20fbe6u : 0x20fbc0u;
                    cpu.push32(after);
                    cpu.eip = 0x20f650;
                    const auto next = emit_light_colors(cpu);
                    if (next != after) return next;
                    if (graphics) graphics->record_light_color_call();
                    if (dirty) return next;
                    cpu.r[6] = cpu.r[0];
                }
            }
        }
        cpu.r[1] = cpu.rd32(sp + 0x40) + 1;
        cpu.r[7] = cpu.rd32(sp + 0x10) + 4;
        cpu.r[3] += 0x80;
        cpu.wr32(sp + 0x40, cpu.r[1]);
        cpu.wr32(sp + 0x10, cpu.r[7]);
        if (cpu.r[3] >= 0x41424) break;
        cpu.r[2] = cpu.rd32(sp + 0x44);
        cpu.eip = 0x20fb80;
    }
    cpu.r[7] = cpu.pop32();
    cpu.wr32(device, cpu.r[6]);
    cpu.r[6] = cpu.pop32();
    cpu.r[5] = cpu.pop32();
    cpu.r[3] = cpu.pop32();
    return finish_state_frame(cpu, 44, 8);
}

uint32_t write_texture_states(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream&)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox texture state without SDL");
    if (cpu.eip == 0x20f290)
    {
        // D3D skips fixed-function texture matrices for these vertex modes.
        const auto device = cpu.r[1] = cpu.rd32(cpu.r[4] + 4);
        cpu.r[0] = cpu.rd32(device + 0x794);
        cpu.r[2] = (cpu.r[2] & 0xffffff00u) | cpu.rd8(cpu.r[0] + 4);
        cpu.r[4] -= 12;
        if (cpu.r[2] & 0x12) return finish_state_frame(cpu, 12, 4);
        cpu.r[2] = cpu.rd32(device + 0x1928) & ~0x10u;
        if (cpu.r[2] == 1) return finish_state_frame(cpu, 12, 4);
        cpu.push32(cpu.r[3]);
        cpu.push32(cpu.r[5]);
        cpu.push32(cpu.r[6]);
        cpu.r[0] = 0x3ff9b4 - device;
        cpu.r[5] = 0x40420;
        cpu.wr32(cpu.r[4] + 12, 0x214b60);
        cpu.r[6] = device + 0xd0c;
        cpu.wr32(cpu.r[4] + 16, cpu.r[0]);
        cpu.r[3] = 0;
        x86_compare_flags<4>(cpu, 0u, 0u);
        cpu.push32(cpu.r[7]);
    }
    const auto next = cpu.eip == 0x20eec0 ? graphics->write_texture_states(cpu) : graphics->write_texture_matrices(cpu);
    if (next != 0x20f09b && next != 0x20f606) return next;
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.r[5] = cpu.pop32();
    cpu.r[3] = cpu.pop32();
    return next == 0x20f09b ? finish_state_frame(cpu, 24, 8) : finish_state_frame(cpu, 12, 4);
}

static bool flush_texture_states_fast(Cpu& cpu, XboxGraphics* graphics, std::ostream& log, uint32_t dev, uint32_t mask)
{
    if (!graphics || graphics->is_checking_geometry() || graphics->is_fragmented_strip() || dev != 0x214f90)
        return false;
    graphics->consume_commands_inline(cpu, log);
    const float global_bias = cpu.rdf32(dev + 0x968);
    const float bias_scale = cpu.rdf32(0x2b27a0);
    const float half = cpu.rdf32(0x29ac44);
    for (unsigned stage = 0; stage < 4; ++stage, mask >>= 1)
    {
        if (!(mask & 1)) continue;
        const uint32_t state = 0x214af4u + stage * 128u;
        const uint32_t address = ((cpu.rd32(state + 4) << 8 | cpu.rd32(state)) << 8) |
            cpu.rd32(0x214e78u + 4u * cpu.rd16(state + 0x6c)) | cpu.rd32(state - 4);
        uint32_t control = (cpu.rd32(state + 0x18) << 26) | cpu.rd32(state + 0x28) |
            cpu.rd32(state + 0x20) | 0x3ffc0u;
        if (cpu.rd32(dev + 0xf88u + stage * 4u)) control |= 0x40000000u;
        uint32_t min_filter = cpu.rd32(state + 12), mag_filter = cpu.rd32(state + 8);
        uint32_t mode = 0x2000u;
        if (min_filter > 3 || mag_filter > 3)
        {
            if (min_filter == 5 || mag_filter == 5) mode = 0x4000u;
            mode |= 0x70000u;
            min_filter = 2;
            mag_filter = 4;
        }
        else if (min_filter == 3 || mag_filter == 3)
        {
            const uint32_t anisotropy = cpu.rd32(state + 0x1c);
            min_filter = mag_filter = anisotropy ? 2u : 1u;
            if (anisotropy) control |= (anisotropy - 1u) << 4;
        }
        cpu.wr32(dev + 0x774u + stage * 4u, control | 0x40000000u);
        const float bias = (cpu.rdf32(state + 0x14) + global_bias) * bias_scale + half;
        const uint32_t bias_bits = uint32_t(std::clamp(_mm_cvttss_si32(_mm_set_ss(bias)), -4096, 4095)) & 8191u;
        const uint32_t format = cpu.rd32(state + 0x2c) < 25 ? cpu.rd32(state + 0x24) : 0xc0000000u;
        const uint32_t filter = bias_bits | cpu.rd32(0x213044u + 4u * (cpu.rd32(state + 16) + 3u * min_filter)) |
            (mag_filter << 24) | format | mode;
        graphics->set_texture_state_direct(stage, address, control, filter);
    }
    return true;
}

static bool flush_texture_matrices_fast(Cpu& cpu, XboxGraphics* graphics, std::ostream& log, uint32_t dev)
{
    if (!graphics || graphics->is_checking_geometry() || graphics->is_fragmented_strip() || dev != 0x214f90)
        return false;
    const uint32_t decl = cpu.rd32(dev + 0x794);
    if (cpu.rd8(decl + 4) & 0x12) return true;
    if ((cpu.rd32(dev + 0x1928) & ~0x10u) == 1) return true;
    graphics->consume_commands_inline(cpu, log);
    const uint32_t decl_inputs = cpu.rd32(decl + 16);
    for (unsigned stage = 0; stage < 4; ++stage)
    {
        const uint32_t state = 0x214b60u + stage * 128u;
        const uint32_t transform = cpu.rd32(state - 28);
        if (!transform)
        {
            graphics->set_texture_matrix_direct(stage, false, nullptr);
            continue;
        }
        const uint32_t coordinates = cpu.rd32(state);
        unsigned inputs = coordinates >> 16 ? 3u : (decl_inputs >> ((coordinates & 3u) * 8u)) & 255u;
        if (!inputs) inputs = 2;
        const unsigned outputs = transform & 255u;
        const bool projected = (transform & 256u) != 0;
        if ((inputs != 2 && inputs != 3) || outputs < 2 || outputs > 4 ||
            (outputs == 2 && projected) || (inputs == 2 && outputs == 4 && !projected))
            return false;
        const auto* columns = reinterpret_cast<const float*>(cpu.host(dev + 0xce0u + stage * 64u));
        auto x = _mm_loadu_ps(columns);
        auto y = _mm_loadu_ps(columns + 4);
        auto z = inputs == 3 ? _mm_loadu_ps(columns + 8) : _mm_setzero_ps();
        auto w = _mm_loadu_ps(columns + 4 * inputs);
        _MM_TRANSPOSE4_PS(x, y, z, w);
        if (outputs < 4)
        {
            w = projected ? z : _mm_set_ps(1.f, 0.f, 0.f, 0.f);
            if (outputs == 2 || projected) z = _mm_setzero_ps();
        }
        alignas(16) float mat[16];
        _mm_storeu_ps(mat, x);
        _mm_storeu_ps(mat + 4, y);
        _mm_storeu_ps(mat + 8, z);
        _mm_storeu_ps(mat + 12, w);
        graphics->set_texture_matrix_direct(stage, true, mat);
    }
    return true;
}

static bool flush_shader_stages_fast(Cpu& cpu, XboxGraphics* graphics, std::ostream& log, uint32_t dev)
{
    if (!graphics || graphics->is_checking_geometry() || graphics->is_fragmented_strip()) return false;
    uint32_t value = 0;
    if (cpu.rd32(dev + 0x784) == 0)
    {
        auto stage_mode = [&](uint32_t tex_flags, uint32_t bump_op) -> uint32_t {
            if (int32_t(tex_flags) < 0) return 0;
            if (bump_op == 0x19) return 6;
            if (bump_op == 0x1a) return 7;
            if (tex_flags & 4) return 3;
            if ((tex_flags & 0x40000000) || (tex_flags & 0xf0) == 0x30) return 2;
            return 1;
        };
        const uint32_t s3 = stage_mode(cpu.rd32(dev + 0x18), cpu.rd32(0x214c20));
        const uint32_t s2 = stage_mode(cpu.rd32(dev + 0x14), cpu.rd32(0x214ba0));
        const uint32_t s1 = stage_mode(cpu.rd32(dev + 0x10), cpu.rd32(0x214b20));
        const uint32_t t0 = cpu.rd32(dev + 0x0c);
        uint32_t s0 = 1;
        if (int32_t(t0) < 0) s0 = 0;
        else if (t0 & 4) s0 = 3;
        else if ((t0 & 0x40000000) || (t0 & 0xf0) == 0x30) s0 = 2;
        value = (((s3 << 5) | s2) << 5 | s1) << 5 | s0;
    }
    else
    {
        value = cpu.rd32(dev + 0x790);
        if (cpu.rd32(dev + 0x78c) != 0)
        {
            auto adjust_stage = [](uint32_t mode, uint32_t tex_flags) -> uint32_t {
                if (int32_t(tex_flags) < 0 && mode != 4 && mode != 5 && mode != 10 && mode != 0x11)
                    return 0;
                if (mode >= 1 && mode <= 3)
                {
                    if (tex_flags & 4) return 3;
                    return ((tex_flags & 0x40000000) || (tex_flags & 0xf0) == 0x30) ? 2u : 1u;
                }
                if (mode == 0xd || mode == 0xe)
                    return ((tex_flags & 4) != 0) ? 0xeu : 0xdu;
                return mode;
            };
            const uint32_t s3 = adjust_stage((value >> 15) & 0x1f, cpu.rd32(dev + 0x18));
            const uint32_t s2 = adjust_stage((value >> 10) & 0x1f, cpu.rd32(dev + 0x14));
            const uint32_t s1 = adjust_stage((value >> 5) & 0x1f, cpu.rd32(dev + 0x10));
            const uint32_t s0 = adjust_stage(value & 0x1f, cpu.rd32(dev + 0x0c));
            value = (((s3 << 5) | s2) << 5 | s1) << 5 | s0;
        }
    }
    graphics->consume_commands_inline(cpu, log);
    graphics->set_shader_stages_direct(value);
    return true;
}

static bool flush_fog_state_fast(Cpu& cpu, XboxGraphics* graphics, std::ostream& log, uint32_t dev)
{
    if (!graphics || graphics->is_checking_geometry() || graphics->is_fragmented_strip()) return false;
    // Skip fast path when RHW transformed vertices need 0x208700 shader upload.
    if (cpu.rd8(cpu.rd32(dev + 0x794) + 4) & 2) return false;
    graphics->consume_commands_inline(cpu, log);
    const bool update_final = (cpu.rd32(dev + 0x784) == 0 || cpu.rd32(dev + 0x788) == 0);
    if (cpu.rd32(0x214e60) == 0)
    {
        const uint32_t final_abcd = (cpu.rd32(0x214e8c) != 0) ? 0xeu : 0xcu;
        graphics->set_fog_disabled_direct(update_final, final_abcd);
        return true;
    }
    const uint32_t table_mode = cpu.rd32(0x214e64);
    float fog_start = cpu.rdf32(0x214e68);
    float fog_end = cpu.rdf32(0x214e6c);
    const float fog_density = cpu.rdf32(0x214e70);
    uint32_t coord = (cpu.rd32(0x214e74) == 0) ? 2u : 1u;
    uint32_t nv_mode = 0x2601;
    float p0 = 0.0f, p1 = 0.0f;
    if (table_mode == 0)
    {
        p0 = 1.0f;
        p1 = 1.0f;
        nv_mode = 0x2601;
        coord = 0;
    }
    else if (table_mode == 3)
    {
        const float inv = (fog_end != fog_start)
            ? float(double(cpu.rdf32(0x29ac34)) / (double(fog_end) - double(fog_start)))
            : cpu.rdf32(0x213ca0);
        p0 = float(double(fog_end) * double(inv) + double(cpu.rdf32(0x29ac34)));
        p1 = -inv;
        nv_mode = 0x2601;
    }
    else if (table_mode == 1)
    {
        p0 = 1.5f;
        p1 = float(double(fog_density) * double(cpu.rdf32(0x2c1af8)));
        nv_mode = 0x800;
    }
    else
    {
        p0 = 1.5f;
        p1 = float(double(fog_density) * double(cpu.rdf32(0x2c1af4)));
        nv_mode = 0x801;
    }
    const uint32_t final_abcd = (cpu.rd32(0x214e8c) != 0) ? 0x130e0300u : 0x130c0300u;
    graphics->set_fog_enabled_direct(coord, nv_mode, p0, p1, 0.0f, update_final, final_abcd);
    return true;
}

static void mul4x4_sse(const float* a, const float* b, float* out)
{
    const __m128 b0 = _mm_loadu_ps(b);
    const __m128 b1 = _mm_loadu_ps(b + 4);
    const __m128 b2 = _mm_loadu_ps(b + 8);
    const __m128 b3 = _mm_loadu_ps(b + 12);
    for (int row = 0; row < 4; ++row)
    {
        const float* r = a + row * 4;
        const __m128 prod = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(_mm_set1_ps(r[0]), b0), _mm_mul_ps(_mm_set1_ps(r[1]), b1)),
            _mm_add_ps(_mm_mul_ps(_mm_set1_ps(r[2]), b2), _mm_mul_ps(_mm_set1_ps(r[3]), b3)));
        _mm_storeu_ps(out + row * 4, prod);
    }
}

static void transpose4x4_sse(const float* src, float* dst)
{
    __m128 r0 = _mm_loadu_ps(src);
    __m128 r1 = _mm_loadu_ps(src + 4);
    __m128 r2 = _mm_loadu_ps(src + 8);
    __m128 r3 = _mm_loadu_ps(src + 12);
    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
    _mm_storeu_ps(dst, r0);
    _mm_storeu_ps(dst + 4, r1);
    _mm_storeu_ps(dst + 8, r2);
    _mm_storeu_ps(dst + 12, r3);
}

bool compute_fixed_transforms(Cpu& cpu, uint32_t dev, bool need_inv, float* mv_t, float* inv12, float* comp_t)
{
    if (cpu.rd32(0x214f14) != 0) return false; // Vertex blending uses multiple world matrices.
    alignas(16) float mv[16], comp[16];
    const auto* world = reinterpret_cast<const float*>(cpu.host(dev + 0xde0));
    const auto* view = reinterpret_cast<const float*>(cpu.host(dev + 0xc60));
    const auto* proj = reinterpret_cast<const float*>(cpu.host(dev + 0x980));
    mul4x4_sse(world, view, mv);
    mul4x4_sse(mv, proj, comp);

    if (need_inv)
    {
        const double lo01 = float(double(mv[5]) * mv[0] - double(mv[4]) * mv[1]);
        const double lo02 = float(double(mv[9]) * mv[0] - double(mv[8]) * mv[1]);
        const double lo03 = double(mv[0]) * mv[13] - double(mv[12]) * mv[1];
        const double lo12 = double(mv[9]) * mv[4] - double(mv[8]) * mv[5];
        const double lo13 = double(mv[13]) * mv[4] - double(mv[12]) * mv[5];
        const double lo23 = double(mv[13]) * mv[8] - double(mv[12]) * mv[9];
        const double hi01 = double(mv[2]) * mv[7] - double(mv[6]) * mv[3];
        const double hi02 = double(mv[2]) * mv[11] - double(mv[10]) * mv[3];
        const double hi03 = double(mv[2]) * mv[15] - double(mv[14]) * mv[3];
        const double hi12 = float(double(mv[6]) * mv[11] - double(mv[10]) * mv[7]);
        const double hi13 = float(double(mv[6]) * mv[15] - double(mv[14]) * mv[7]);
        const double hi23 = float(double(mv[10]) * mv[15] - double(mv[14]) * mv[11]);

        const float adj[12]{
            float((hi23 * mv[5] - hi13 * mv[9]) + hi12 * mv[13]),
            float((hi03 * mv[9] - hi02 * mv[13]) - hi23 * mv[1]),
            float((hi13 * mv[1] - hi03 * mv[5]) + hi01 * mv[13]),
            float((hi02 * mv[5] - hi01 * mv[9]) - hi12 * mv[1]),
            float((hi13 * mv[8] - hi12 * mv[12]) - hi23 * mv[4]),
            float((hi23 * mv[0] - hi03 * mv[8]) + hi02 * mv[12]),
            float((mv[4] * hi03 - hi01 * mv[12]) - hi13 * mv[0]),
            float((hi12 * mv[0] - hi02 * mv[4]) + hi01 * mv[8]),
            float((lo23 * mv[7] - lo13 * mv[11]) + lo12 * mv[15]),
            float((lo03 * mv[11] - lo02 * mv[15]) - lo23 * mv[3]),
            float((lo13 * mv[3] - lo03 * mv[7]) + lo01 * mv[15]),
            float((lo02 * mv[7] - lo01 * mv[11]) - lo12 * mv[3]),
        };
        const float det = float(((double(adj[3]) * mv[12] + double(adj[2]) * mv[8]) + double(adj[1]) * mv[4]) + double(adj[0]) * mv[0]);
        if (!std::isfinite(det) || det == 0.0f) return false;
        if (cpu.rd32(0x214f28) == 0)
        {
            const float inv_det = 1.0f / det;
            for (int k = 0; k < 12; ++k) inv12[k] = adj[k] * inv_det;
        }
        else
        {
            const float sign = std::signbit(det) ? -1.0f : 1.0f;
            for (int k = 0; k < 12; ++k) inv12[k] = adj[k] * sign;
        }
    }
    transpose4x4_sse(mv, mv_t);
    transpose4x4_sse(comp, comp_t);
    return true;
}

static bool flush_fixed_transforms_fast(Cpu& cpu, XboxGraphics* graphics, std::ostream& log,
                                        uint32_t dev, uint32_t dirty_mask)
{
    if (!graphics || graphics->is_checking_geometry() || graphics->is_fragmented_strip()) return false;
    if (int32_t(dirty_mask) < 0) return true;
    if (cpu.rd8(cpu.rd32(dev + 0x794) + 4) & 0x12) return true;
    if ((cpu.rd32(dev + 0x1928) & 0xffffffefu) == 1) return true;
    alignas(16) float mv_t[16], comp_t[16], inv12[12];
    const bool need_inv = (cpu.rd32(dev + 0x950) != 0 || cpu.rd32(0x214e88) != 0);
    if (!compute_fixed_transforms(cpu, dev, need_inv, mv_t, inv12, comp_t)) return false;
    graphics->consume_commands_inline(cpu, log);
    graphics->set_fixed_transforms_direct(mv_t, need_inv ? inv12 : nullptr, comp_t);
    return true;
}

inline void eval_specular_pair(Cpu& cpu, float power, float& out_a, float& out_b)
{
    if (!(power > cpu.rdf32(0x29ac34)))
    {
        double e = double(cpu.rdf32(0x29ac3c));
        if (power != cpu.rdf32(0x29ac3c))
        {
            const float arg = float(double(cpu.rdf32(0x2c1af0)) / double(power));
            e = std::exp(double(arg));
        }
        out_a = float(-e);
        out_b = float(double(cpu.rdf32(0x29ac34)) - (double(cpu.rdf32(0x29ac34)) - e) * double(power));
    }
    else
    {
        const float scaled = float(std::log(double(power)) * double(cpu.rdf32(0x2c1aec)));
        const int idx = _mm_cvttss_si32(_mm_set_ss(scaled));
        const uint32_t offset = uint32_t(idx) * 4u;
        const double frac = double(scaled) - double(idx);
        const double w = double(cpu.rdf32(0x29ac34)) - frac;
        out_a = float(w * double(cpu.rdf32(0x2132c8 + offset)) + frac * double(cpu.rdf32(0x2132cc + offset)));
        out_b = float(w * double(cpu.rdf32(0x213248 + offset)) + frac * double(cpu.rdf32(0x21324c + offset)));
    }
}

// Light colours in bank order: ambient, diffuse, specular.
void light_bank_colors(const float* light, const float* material, uint32_t sources, float* fields)
{
    static constexpr unsigned light_index[3] = {9, 1, 5};
    static constexpr unsigned material_index[3] = {4, 0, 8};
    for (unsigned g = 0; g < 3; ++g)
    {
        const bool copy = (sources & (0xcu << (2 * g))) != 0;
        for (unsigned c = 0; c < 3; ++c)
            fields[g * 3 + c] = copy ? light[light_index[g] + c] : light[light_index[g] + c] * material[material_index[g] + c];
    }
}

// Writes the eye-space fields its light type uses and returns that type.
uint32_t light_bank_geometry(const float* light, const float* view, float* fields)
{
    uint32_t type;
    std::memcpy(&type, light, sizeof(type));
    const float* lp = light;
    if (type == 3)
    {
        const float lx = lp[0x1b], ly = lp[0x1c], lz = lp[0x1d];
        float dx = lx * view[0] + ly * view[4] + lz * view[8];
        float dy = lx * view[1] + ly * view[5] + lz * view[9];
        float dz = lx * view[2] + ly * view[6] + lz * view[10];
        const float len2 = dx * dx + dy * dy + dz * dz;
        if (len2 > 0.0f)
        {
            const float inv = 1.0f / std::sqrt(len2);
            dx *= inv; dy *= inv; dz *= inv;
        }
        float hx = dx, hy = dy, hz = dz - 1.0f;
        const float hlen2 = hx * hx + hy * hy + hz * hz;
        if (hlen2 > 0.0f)
        {
            const float hinv = 1.0f / std::sqrt(hlen2);
            hx *= hinv; hy *= hinv; hz *= hinv;
        }
        float range_f;
        const uint32_t range_bits = 0x7149f2cau;
        std::memcpy(&range_f, &range_bits, 4);
        const float dir_block[7] = {range_f, hx, hy, hz, dx, dy, dz};
        std::memcpy(fields + 9, dir_block, sizeof(dir_block));
    }
    else
    {
        const float range_f = lp[0x13];
        fields[9] = range_f;
        const float px = lp[0x0d], py = lp[0x0e], pz = lp[0x0f];
        const float pos_att[6] = {
            px * view[0] + py * view[4] + pz * view[8] + view[12],
            px * view[1] + py * view[5] + pz * view[9] + view[13],
            px * view[2] + py * view[6] + pz * view[10] + view[14],
            lp[0x15], lp[0x16], lp[0x17]
        };
        std::memcpy(fields + 23, pos_att, sizeof(pos_att));
        if (type == 2)
        {
            const float lx = lp[0x1b], ly = lp[0x1c], lz = lp[0x1d];
            const float dx = lx * view[0] + ly * view[4] + lz * view[8];
            const float dy = lx * view[1] + ly * view[5] + lz * view[9];
            const float dz = lx * view[2] + ly * view[6] + lz * view[10];
            const float scale = (1.0f / std::sqrt(dx * dx + dy * dy + dz * dz)) * lp[0x21];
            const float spot_block[7] = {
                lp[0x1e], lp[0x1f], lp[0x20],
                dx * scale, dy * scale, dz * scale,
                lp[0x22]
            };
            std::memcpy(fields + 16, spot_block, sizeof(spot_block));
        }
    }
    return type;
}

bool flush_lighting_fast(Cpu& cpu, XboxGraphics* graphics, std::ostream& log, uint32_t device, uint32_t dirty)
{
    if (!graphics || graphics->is_checking_geometry()) return false;
    if (cpu.rd32(0x214f24) != 0) return false; // Two-sided lighting falls back to full SDK path.
    graphics->consume_commands_inline(cpu, log);
    if (dirty & 0x1000)
    {
        const bool spec_on = cpu.rd32(0x214e8c) != 0 || (cpu.rd8(device + 8) & 0x40) != 0;
        const uint32_t decl = cpu.rd32(cpu.rd32(device + 0x794) + 4);
        const bool fixed_lighting = !(decl & 0x12) && cpu.rd32(0x214e88) != 0 && ((cpu.rd32(device + 0x1928) & ~0x10u) != 1);
        if (!fixed_lighting)
        {
            graphics->set_lighting_off_direct(spec_on);
        }
        else
        {
            uint32_t lc = 1;
            if (spec_on)
            {
                if (cpu.rd32(0x214e90) && cpu.rd32(device + 0x7cc)) lc = 0x10001;
                const uint32_t power_bits = cpu.rd32(device + 0xf40);
                static uint32_t cached_power_bits = 0xffffffffu;
                static std::array<float, 6> cached_spec{};
                if (power_bits != cached_power_bits)
                {
                    float power;
                    std::memcpy(&power, &power_bits, 4);
                    float a0, b0, a1, b1;
                    eval_specular_pair(cpu, power, a0, b0);
                    eval_specular_pair(cpu, power * cpu.rdf32(0x29ac44), a1, b1);
                    cached_spec = {a0, b0, (a0 + 1.0f) - b0, a1, b1, (a1 + 1.0f) - b1};
                    cached_power_bits = power_bits;
                }
                graphics->set_specular_parameters_direct(cached_spec);
            }
            uint32_t sources = 0;
            if (cpu.rd32(0x214e94) != 0)
            {
                sources = cpu.rd32(0x214e98);
                for (unsigned slot = 1; slot < 8; ++slot)
                    sources = (sources << 2) | cpu.rd32(0x214e98 + slot * 4);
                if (!(decl & 0x400)) sources &= 0xffffffaa;
                if (!(decl & 0x800)) sources &= 0xffffff55;
                if (!(decl & 0x1000)) sources &= 0xffffaaff;
                if (!(decl & 0x2000)) sources &= 0xffff55ff;
            }
            cpu.wr32(device + 0x7d0, sources);
            const uint32_t packed = cpu.rd32(0x214ebc);
            const auto* mat = reinterpret_cast<const float*>(cpu.host(device + 0xf00));
            const float factor = cpu.rdf32(0x2a2844);
            const float amb[3] = {
                float((packed >> 16) & 255) * factor,
                float((packed >> 8) & 255) * factor,
                float(packed & 255) * factor
            };
            std::array<float, 3> scene_amb{};
            std::array<float, 4> mat_em{};
            if (sources & 0xc)
            {
                scene_amb = {mat[12], mat[13], mat[14]};
                mat_em = {amb[0], amb[1], amb[2], mat[3]};
            }
            else
            {
                const bool vc = (sources & 3) != 0;
                const float c = vc ? 1.0f : 0.0f;
                for (int ch = 0; ch < 3; ++ch)
                {
                    float v = amb[ch] * mat[4 + ch];
                    if (!vc) v += mat[12 + ch];
                    scene_amb[ch] = v;
                    mat_em[ch] = c;
                }
                mat_em[3] = mat[3];
            }
            graphics->set_front_material_direct(lc, true, true, sources, scene_amb, mat_em);
        }
    }
    if (dirty & 0xff8000)
    {
        const uint32_t cm_sources = cpu.rd32(device + 0x7d0);
        graphics->set_light_mask_direct(cpu.rd32(device + 0x7cc));
        const auto* mat = reinterpret_cast<const float*>(cpu.host(device + 0xf00));
        const auto* view = reinterpret_cast<const float*>(cpu.host(device + 0xc60));
        const auto* slots = reinterpret_cast<const uint32_t*>(cpu.host(device + 0x7ac));
        const bool color_dirty = (dirty & 0x8000) != 0;
        for (unsigned bank = 0; bank < 8; ++bank)
        {
            const uint32_t light_addr = slots[bank];
            if (!light_addr) continue;
            const bool bank_dirty = (dirty & (0x10000u << bank)) != 0;
            if (!bank_dirty && !color_dirty) continue;
            const auto* lp = reinterpret_cast<const float*>(cpu.host(light_addr));
            std::array<float, 29> fields;
            light_bank_colors(lp, mat, cm_sources, fields.data());
            graphics->set_light_bank_fields_direct(bank, 0, fields.data(), 9);
            graphics->record_light_color_call();
            if (!bank_dirty) continue;
            const uint32_t type = light_bank_geometry(lp, view, fields.data());
            if (type == 3) graphics->set_light_bank_fields_direct(bank, 9, fields.data() + 9, 7);
            else
            {
                graphics->set_light_bank_fields_direct(bank, 9, fields.data() + 9, 1);
                graphics->set_light_bank_fields_direct(bank, 23, fields.data() + 23, 6);
                if (type == 2) graphics->set_light_bank_fields_direct(bank, 16, fields.data() + 16, 7);
            }
        }
    }
    return true;
}

inline unsigned make_combiner_cache_key(Cpu& cpu, uint32_t device, XboxGraphics::CombinerCacheKey& key)
{
    uint32_t* w = key.words.data();
    for (unsigned s = 0; s < 4; ++s)
    {
        const auto* stage = reinterpret_cast<const uint32_t*>(cpu.host(0x214af0 + s * 0x80 + 0x30));
        std::memcpy(w + s * 9, stage, 36);
    }
    w[36] = cpu.rd32(0x214ec8);
    w[37] = cpu.rd32(0x214e8c);
    w[38] = cpu.rd32(0x214e60);
    w[39] = cpu.rd32(device + 8);
    w[40] = cpu.rd32(device + 12);
    w[41] = cpu.rd32(device + 16);
    w[42] = cpu.rd32(device + 20);
    w[43] = cpu.rd32(device + 24);
    const uint32_t vs = cpu.rd32(device + 0x794);
    w[44] = vs ? cpu.rd32(vs + 4) : 0u;
    uint32_t h = 2166136261u;
    for (unsigned i = 0; i < 45; ++i)
        h = (h ^ w[i]) * 16777619u;
    return (h ^ (h >> 16)) & 255u;
}

// 0x20ff90 applies SDK dirty-state groups in hardware submission order.
uint32_t flush_device_state(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                            XboxAudio& audio, std::ostream& log)
{
    struct Step { uint32_t mask, entry, after; unsigned shift; bool pass_mask; };
    // shift 8 tests BH, shift 0 tests BL, and the light-bank test uses all 32 bits.
    static constexpr Step steps[]{
        {0x100, 0x20e9d0, 0x20ffa9, 8, false}, {0x800, 0x212520, 0x20ffb5, 8, true},
        {0x4000, 0x20eb40, 0x20ffc2, 8, false}, {0xf, 0x20eec0, 0x20ffce, 0, true},
        {0x2000, 0x20f0b0, 0x20ffd9, 8, false}, {0x400, 0x20f290, 0x20ffe4, 8, false},
        {0xff1000, 0x20fa40, 0x20fff3, 0, true}, {0x200, 0x20fd90, 0x20ffff, 8, true}
    };
    unsigned i = 0;
    if (cpu.eip == 0x20ff90)
    {
        cpu.push32(cpu.r[3]);
        cpu.r[3] = cpu.rd32(0x214ae8);
        cpu.push32(cpu.r[6]);
        cpu.r[6] = cpu.rd32(0x214f88);
    }
    else
    {
        if (cpu.eip == 0x20ffb5)
        {
            cpu.r[3] = cpu.r[0];
            if (graphics && graphics->pending_combiner_capture)
            {
                graphics->consume_commands_inline(cpu, log);
                graphics->finish_combiner_capture(cpu.rd32(cpu.r[6] + 8), cpu.r[3]);
            }
        }
        while (i < std::size(steps) && steps[i].after != cpu.eip) ++i;
        if (i == std::size(steps)) return cpu.stop(cpu.eip, "Xbox dirty render state continuation");
        ++i;
    }
    for (; i < std::size(steps); ++i)
    {
        const auto& step = steps[i];
        const auto enabled = cpu.r[3] & step.mask;
        if (!enabled) continue;
        if (step.entry == 0x212520 && graphics && !graphics->is_checking_geometry())
        {
            if (cpu.rd32(cpu.r[6] + 0x784) != 0) continue;
            XboxGraphics::CombinerCacheKey key{};
            const unsigned slot = make_combiner_cache_key(cpu, cpu.r[6], key);
            graphics->consume_commands_inline(cpu, log);
            uint32_t dev_flags = key.words[39];
            uint32_t dirty = cpu.r[3];
            if (graphics->apply_combiner_cache(slot, key, dev_flags, dirty))
            {
                cpu.wr32(cpu.r[6] + 8, dev_flags);
                cpu.r[3] = dirty;
                continue;
            }
            graphics->begin_combiner_capture(slot, key, cpu.r[3]);
        }
        if (step.entry == 0x20eb40 && flush_shader_stages_fast(cpu, graphics, log, cpu.r[6])) continue;
        if (step.entry == 0x20eec0 && flush_texture_states_fast(cpu, graphics, log, cpu.r[6], cpu.r[3])) continue;
        if (step.entry == 0x20f0b0 && flush_fog_state_fast(cpu, graphics, log, cpu.r[6])) continue;
        if (step.entry == 0x20f290 && flush_texture_matrices_fast(cpu, graphics, log, cpu.r[6])) continue;
        if (step.entry == 0x20fa40 && flush_lighting_fast(cpu, graphics, log, cpu.r[6], cpu.r[3])) continue;
        if (step.entry == 0x20fd90 && flush_fixed_transforms_fast(cpu, graphics, log, cpu.r[6], cpu.r[3])) continue;
        if (step.mask == 0xff1000) x86_compare_flags<4>(cpu, enabled, 0);
        else x86_compare_flags<1>(cpu, enabled >> step.shift, 0);
        if (step.pass_mask) cpu.push32(cpu.r[3]);
        cpu.push32(cpu.r[6]);
        cpu.push32(step.after);
        if (step.entry != 0x20eec0 && step.entry != 0x20f290 && step.entry != 0x20fa40) return step.entry;
        if (graphics) graphics->consume_commands_inline(cpu, log);
        cpu.eip = step.entry;
        const auto next = step.entry == 0x20fa40
            ? write_dirty_light_banks(cpu, files, graphics, input, audio, log)
            : write_texture_states(cpu, files, graphics, input, audio, log);
        if (next != step.after) return next;
    }
    const auto clean = cpu.r[3] & 0xc0000070;
    x86_compare_flags<4>(cpu, clean, 0);
    cpu.r[6] = cpu.pop32();
    cpu.wr32(0x214ae8, clean);
    cpu.r[3] = cpu.pop32();
    return cpu.pop32();
}


} // namespace xbox_services
