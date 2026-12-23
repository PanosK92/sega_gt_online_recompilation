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
uint32_t prepare_material_mesh_draw(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics,
                                    XboxInput* input, XboxAudio& audio, std::ostream& log)
{
    const auto material = cpu.r[7], offset = cpu.r[5];
    if (cpu.eip == 0x1719f8)
    {
        cpu.r[2] = cpu.rd32(material + 0x7c);
        const auto flags = cpu.rd32(cpu.r[2] + offset) & 0x380;
        cpu.r[4] += 4;
        switch (flags)
        {
        case 0x080: cpu.r[0] = 0x1d2; break;
        case 0x100: cpu.r[0] = 0x1c2; break;
        case 0x180: cpu.r[0] = cpu.rd32(0x6317d8); break;
        case 0x200: cpu.r[0] = cpu.rd32(0x6317dc); break;
        default: cpu.r[0] = 0x112; break;
        }
        const auto previous = cpu.rd32(0x6318d8);
        if (previous != cpu.r[0])
        {
            x86_compare_flags<4>(cpu, previous, cpu.r[0]);
            cpu.push32(cpu.r[0]);
            cpu.wr32(0x6318d8, cpu.r[0]);
            cpu.push32(0x171a58);
            cpu.eip = 0x2087f0;
            const auto next = set_vertex_shader(cpu, files, graphics, input, audio, log);
            if (next != 0x171a58) return next;
        }
    }
    auto table = cpu.rd32(material + 0x7c);
    const bool alternate = cpu.rd32(table + offset + 0x14) == UINT32_MAX;
    cpu.r[0] = table + offset;
    cpu.r[6] = cpu.rd32(cpu.r[0] + (alternate ? 0x38 : 0x20));
    const auto old_stream = cpu.rd32(0x631da0);
    cpu.r[1] = alternate ? old_stream : table;
    if (cpu.r[6] != old_stream)
    {
        const auto stride = cpu.rd32(cpu.r[0] + 0x2c);
        cpu.r[alternate ? 1 : 2] = stride;
        cpu.push32(stride);
        cpu.push32(cpu.r[6]);
        cpu.push32(0);
        const auto after = alternate ? 0x171d43u : 0x171a83u;
        cpu.push32(after);
        const auto next = bind_mesh_stream(cpu, files, graphics, input, audio, log);
        if (next != after) return next;
        cpu.wr32(0x631da0, cpu.r[6]);
    }

    table = cpu.rd32(material + 0x7c);
    cpu.r[alternate ? 2 : 0] = table;
    cpu.r[6] = cpu.rd32(table + offset + (alternate ? 0x3c : 0x24));
    if (cpu.r[6] != cpu.rd32(0x631ae0))
    {
        cpu.push32(0);
        cpu.push32(cpu.r[6]);
        const auto after = alternate ? 0x171d60u : 0x171aa0u;
        cpu.push32(after);
        const auto next = bind_mesh_indices(cpu, files, graphics, input, audio, log);
        if (next != after) return next;
        cpu.wr32(0x631ae0, cpu.r[6]);
    }

    table = cpu.rd32(material + 0x7c);
    const auto mesh = table + offset, topology = cpu.rd32(0x628ce8);
    const auto index_base = cpu.rd32(0x214ae4);
    const auto factor = cpu.rd32(0x29abb8 + 8 * topology);
    const auto addend = cpu.rd32(0x29abbc + 8 * topology);
    cpu.r[6] = alternate ? addend : index_base;
    cpu.push32(alternate ? index_base : index_base + 2 * cpu.rd32(mesh + 0x18));
    const auto product = factor * cpu.rd32(mesh + 0x34);
    const auto count = product + addend;
    cpu.r[0] = alternate ? topology : mesh;
    cpu.r[1] = alternate ? count : topology;
    cpu.r[2] = alternate ? table : count;
    x86_compare_flags<4>(cpu, count, 0u);
    cpu.cf = count < product;
    cpu.af = ((product ^ addend ^ count) >> 4) & 1;
    cpu.of = (~(product ^ addend) & (product ^ count)) >> 31;
    cpu.push32(count);
    cpu.push32(topology);
    cpu.push32(alternate ? 0x171d91 : 0x171ad9);
    if (graphics) graphics->record_material_draw();
    // The normal SDL draw entry records the material and vehicle before submission.
    return 0x2078f0;
}

uint32_t finish_material_stages(Cpu& cpu)
{
    if (cpu.eip == 0x171742)
    {
        cpu.wr32(0x628d00, cpu.r[7]);
        if (int32_t(cpu.r[7]) < 4)
        {
            cpu.r[6] = cpu.r[7] * 128;
            cpu.r[5] = 0;
            cpu.r[3] = 1;
        }
    }
    while (int32_t(cpu.r[7]) < 4)
    {
        const auto stage = cpu.r[7], slot = cpu.r[6];
        if (cpu.eip != 0x171777 && cpu.rd32(0x631d80 + 4 * stage) != cpu.r[5])
        {
            x86_compare_flags<4>(cpu, cpu.rd32(0x631d80 + 4 * stage), cpu.r[5]);
            cpu.push32(cpu.r[5]);
            cpu.push32(stage);
            cpu.wr32(0x631d80 + 4 * stage, cpu.r[5]);
            cpu.push32(0x171777);
            return 0x206750;
        }
        if (cpu.rd32(slot + 0x631910) != cpu.r[3])
        {
            cpu.r[0] = cpu.rd32(0x214ae8) | 0x800;
            cpu.wr32(slot + 0x631910, cpu.r[3]);
            cpu.wr32(0x214ae8, cpu.r[0]);
            cpu.wr32(slot + 0x214b20, cpu.r[3]);
        }
        ++cpu.r[7];
        cpu.r[6] += 128;
        cpu.eip = 0x171760;
    }
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.r[5] = cpu.pop32();
    cpu.r[3] = cpu.pop32();
    const auto old_sp = cpu.r[4];
    cpu.r[4] += 0x2c;
    x86_compare_flags<4>(cpu, cpu.r[4], 0u);
    cpu.cf = cpu.r[4] < old_sp;
    cpu.af = ((old_sp ^ 0x2c ^ cpu.r[4]) >> 4) & 1;
    cpu.of = (~(old_sp ^ 0x2cu) & (old_sp ^ cpu.r[4])) >> 31;
    return cpu.pop32();
}

uint32_t material_coordinates(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                              XboxAudio& audio, std::ostream& log)
{
    if (cpu.eip == 0x171742 || cpu.eip == 0x171777) return finish_material_stages(cpu);
    const auto sp = cpu.r[4], slot = cpu.r[6], stage = cpu.r[7];
    if (cpu.eip == 0x1713cc)
    {
        if (graphics) graphics->record_material_stage();
        const auto record = cpu.rd32(sp + 0x20);
        const auto flags = cpu.rd32(record + 0x94);
        uint32_t coordinates, dimensions;
        if (flags & 0x10)
        {
            cpu.r[2] = cpu.rd32(cpu.rd32(sp + 0x24));
            const bool cube = (cpu.rd8(cpu.r[2] + 12) & 2) != 0;
            cpu.r[5] = (cube ? 0x498828 : 0x498928) + stage * 64;
            coordinates = 0x30000;
            dimensions = cube ? 3 : cpu.r[3];
        }
        else
        {
            for (unsigned axis = 0; axis < 2; ++axis)
            {
                const auto bits = flags >> axis;
                const auto wrap = (bits & 4) ? cpu.r[3] : (bits & 1) ? 3u : 1u;
                cpu.r[2] = wrap;
                cpu.wr32(sp + 0x10, wrap);
                if (cpu.rd32(slot + 0x6318e0 + 4 * axis) != wrap)
                {
                    cpu.wr32(slot + 0x6318e0 + 4 * axis, wrap);
                    cpu.wr32(slot + 0x214af0 + 4 * axis, wrap);
                    cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | (1u << (stage & 31)));
                }
            }
            cpu.r[5] = 0x498728 + stage * 64;
            coordinates = 0;
            dimensions = 3;
        }
        cpu.r[0] = dimensions;
        cpu.r[1] = coordinates;
        if (cpu.rd32(slot + 0x631934) != dimensions)
        {
            cpu.r[2] = cpu.rd32(0x214ae8) | 0x400;
            cpu.wr32(slot + 0x631934, dimensions);
            cpu.wr32(0x214ae8, cpu.r[2]);
            cpu.wr32(slot + 0x214b44, dimensions);
        }
        const auto previous = cpu.rd32(slot + 0x631950);
        if (previous != coordinates)
        {
            cpu.push32(coordinates);
            cpu.push32(stage);
            cpu.wr32(slot + 0x631950, coordinates);
            cpu.push32(0x171504);
            cpu.eip = 0x204ac0;
            const auto next = set_texture_coordinates(cpu, files, graphics, input, audio, log);
            if (next != 0x171504) return next;
        }
        cpu.eip = 0x171504;
    }
    if (cpu.eip == 0x171504 && cpu.r[5] != cpu.rd32(0x628cb4 + 4 * stage))
    {
        cpu.push32(cpu.r[5]);
        cpu.r[1] = stage + 2;
        cpu.push32(cpu.r[1]);
        cpu.push32(0x171517);
        cpu.eip = 0x205920;
        const auto next = set_device_transform(cpu, files, graphics, input, audio, log);
        if (next != 0x171517) return next;
        cpu.eip = next;
    }
    if (cpu.eip == 0x171517) cpu.wr32(0x628cb4 + 4 * stage, cpu.r[5]);

    if (cpu.rd32(sp + 0x1c) == 1)
        cpu.wr32(sp + 0x1c, cpu.r[3]);
    else
    {
        const auto flags = cpu.rd32(cpu.rd32(sp + 0x20) + 0x94);
        cpu.r[3] = 0x800;
        // The material selects four color words and four alpha words. Changed
        // words update the title cache and the SDK's deferred combiner state.
        for (unsigned group = 0; group < 2; ++group)
        {
            const auto row = 0x498b30 + 16 * ((flags >> (5 + 4 * group)) & 15);
            for (unsigned i = 0; i < 4; ++i)
            {
                const auto value = cpu.rd32(row + 4 * i);
                cpu.r[i == 3 ? 0 : 1] = value;
                const auto offset = slot + 16 * group + 4 * i;
                if (cpu.rd32(0x631910 + offset) == value) continue;
                const auto dirty = cpu.rd32(0x214ae8) | 0x800;
                cpu.wr32(0x631910 + offset, value);
                cpu.wr32(0x214ae8, dirty);
                cpu.wr32(0x214b20 + offset, value);
                if (i == 3) cpu.r[1] = dirty;
            }
        }
    }
    cpu.r[2] = cpu.rd32(sp + 0x14) + 1;
    cpu.r[5] = cpu.rd32(sp + 0x40);
    ++cpu.r[7];
    cpu.wr32(sp + 0x14, cpu.r[2]);
    x86_compare_flags<4>(cpu, cpu.r[7], 4u);
    if (int32_t(cpu.r[7]) < 4) return 0x170eb0;
    cpu.r[0] = cpu.rd32(sp + 0x1c);
    x86_compare_flags<4>(cpu, cpu.r[0], 0u);
    if (cpu.r[0]) return 0x1716ac;
    cpu.eip = 0x171742;
    return finish_material_stages(cpu);
}

uint32_t prepare_material_sampler(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input, XboxAudio& audio, std::ostream& log)
{
    const auto sp = cpu.r[4], stage = cpu.r[7];
    bool mipmapped = cpu.eip == 0x17128c;
    if (cpu.eip == 0x17116f)
    {
        const auto layer = cpu.rd32(sp + 0x14);
        const auto material = cpu.r[2] = cpu.rd32(sp + 0x40);
        const auto record = cpu.r[3] = material + 20 * layer;
        const auto texture = cpu.rd32(cpu.rd32(sp + 0x24));
        cpu.r[5] = cpu.rd32(record + 0x94) & 0xc0000;
        cpu.wr32(sp + 0x20, record);
        mipmapped = (cpu.rd8(texture + 12) & 3) == 1;
        const auto handle = cpu.r[0] = cpu.rd32(texture + (mipmapped ? 0x114 : 0x38));
        const auto cached = cpu.r[1] = cpu.rd32(0x631d80 + stage * 4);
        if (cached != handle)
        {
            x86_compare_flags<4>(cpu, cached, handle);
            cpu.push32(handle);
            cpu.push32(stage);
            cpu.wr32(0x631d80 + stage * 4, handle);
            cpu.push32(mipmapped ? 0x17128c : 0x1711bc);
            return 0x206750;
        }
    }

    const auto slot = cpu.r[6] = stage * 128;
    const auto bit = 1u << (stage & 31);
    const auto set = [&](unsigned offset, uint32_t value) {
        cpu.wr32(slot + 0x6318e0 + offset, value);
        cpu.wr32(slot + 0x214af0 + offset, value);
        const auto dirty = cpu.rd32(0x214ae8) | bit;
        cpu.wr32(0x214ae8, dirty);
        return dirty;
    };
    cpu.r[2] = 1;
    const unsigned initial = mipmapped ? 0x1c : 0x14;
    cpu.r[0] = cpu.rd32(slot + 0x6318e0 + initial);
    if (cpu.r[0])
    {
        cpu.r[0] = 0;
        cpu.r[1] = set(initial, 0);
        cpu.r[3] = mipmapped ? cpu.rd32(sp + 0x20) : bit;
    }
    if (mipmapped)
    {
        cpu.xmm[0] = _mm_add_ss(_mm_set_ss(cpu.rdf32(cpu.r[3] + 0x9c)), _mm_set_ss(cpu.rdf32(0x628d1c)));
        const auto bias = uint32_t(_mm_cvtsi128_si32(_mm_castps_si128(cpu.xmm[0])));
        cpu.wr32(sp + 0x28, bias);
        cpu.r[1] = cpu.rd32(slot + 0x6318f8);
        if (cpu.r[1] != bias)
        {
            cpu.r[3] = bit;
            cpu.r[1] = set(0x18, bias);
        }
        cpu.r[0] = cpu.rd32(slot + 0x6318f4);
        const auto mip_filter = cpu.r[5] == 0x80000 ? 2u : 1u;
        if (cpu.r[0] != mip_filter)
        {
            const auto dirty = set(0x14, mip_filter);
            if (mip_filter == 2)
            {
                cpu.r[0] = dirty;
                cpu.r[2] = bit;
                cpu.r[1] = stage;
            }
            else
            {
                cpu.r[0] = bit;
                cpu.r[1] = dirty;
            }
        }
    }
    const uint32_t filter = cpu.r[5] == 0x40000 ? 1 : 2;
    cpu.r[3] = 2;
    if (cpu.rd32(slot + 0x6318f0) != filter)
    {
        const auto dirty = set(0x10, filter);
        cpu.r[0] = filter == 1 ? bit : dirty;
        cpu.r[1] = filter == 1 ? dirty : stage;
        if (filter == 2) cpu.r[2] = bit;
    }
    const auto old_filter = cpu.rd32(slot + 0x6318ec);
    x86_compare_flags<4>(cpu, old_filter, filter);
    if (old_filter != filter)
    {
        cpu.r[1] = set(0x0c, filter);
        cpu.r[0] = filter == 1 ? 1u : bit;
        if (filter == 1) cpu.r[2] = bit;
        x86_compare_flags<4>(cpu, cpu.r[1], 0u);
    }
    cpu.eip = 0x1713cc;
    return material_coordinates(cpu, files, graphics, input, audio, log);
}

uint32_t begin_material_stage(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                              XboxAudio& audio, std::ostream& log)
{
    if (cpu.eip == 0x170b80)
    {
        cpu.r[4] -= 0x2c;
        cpu.push32(cpu.r[3]);
        cpu.push32(cpu.r[5]);
        cpu.r[5] = cpu.rd32(cpu.r[4] + 0x38);
        cpu.r[0] = cpu.rd32(cpu.r[5] + 4);
        cpu.push32(cpu.r[6]);
        cpu.push32(cpu.r[7]);
        cpu.r[1] = cpu.r[7] = 0;
        cpu.wr32(cpu.r[4] + 0x14, 0);
        const auto environment = cpu.r[0] & 0x08000000;
        x86_compare_flags<4>(cpu, environment, 0u);
        if (environment) return 0x170ba1;
        cpu.wr32(cpu.r[4] + 0x1c, 0);
        cpu.wr32(cpu.r[4] + 0x18, UINT32_MAX);
    }
    const auto sp = cpu.r[4], material = cpu.r[5];
    cpu.r[1] = cpu.rd32(sp + 0x14);
    cpu.r[2] = 5 * cpu.r[1] + 0x28;
    const auto address = material + 4 * cpu.r[2];
    cpu.wr32(sp + 0x24, address);
    cpu.r[0] = cpu.rd32(address);
    if (!cpu.r[0])
    {
        cpu.r[0] = cpu.rd32(sp + 0x1c);
        x86_compare_flags<4>(cpu, cpu.r[0], 0u);
        if (cpu.r[0]) return 0x1716ac;
        cpu.eip = 0x171742;
        return finish_material_stages(cpu);
    }
    if ((cpu.rd8(material + 0xe0) & 3) && (cpu.rd8(cpu.r[0] + 12) & 2))
    {
        cpu.r[2] = cpu.rd32(0x62b608);
        if (cpu.r[2] && !cpu.rd32(sp + 0x1c))
        {
            cpu.r[0] = 0;
            x86_compare_flags<4>(cpu, 0u, 0u);
            return 0x170efb; // The retail material selects its projected-light combination here.
        }
    }
    cpu.eip = 0x17116f;
    return prepare_material_sampler(cpu, files, graphics, input, audio, log);
}

uint32_t set_material_textures(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                               XboxAudio& audio, std::ostream& log)
{
    // A material has at most four hardware stages. Finish consecutive native
    // stages together. Refills, resource destruction and projected lighting can
    // run guest code and must return to the dispatcher at the original PC.
    for (;;)
    {
        switch (cpu.eip)
        {
        case 0x170b80:
        case 0x170eb0:
            cpu.eip = begin_material_stage(cpu, files, graphics, input, audio, log);
            break;
        case 0x17116f:
        case 0x1711bc:
        case 0x17128c:
            cpu.eip = prepare_material_sampler(cpu, files, graphics, input, audio, log);
            break;
        case 0x1713cc:
        case 0x171504:
        case 0x171517:
        case 0x171742:
        case 0x171777:
            cpu.eip = material_coordinates(cpu, files, graphics, input, audio, log);
            break;
        case 0x206750:
            cpu.eip = bind_texture(cpu, files, graphics, input, audio, log);
            break;
        default:
            return cpu.eip;
        }
    }
}

uint32_t finish_material_draw(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);

bool apply_polygon_depth_offset_fast(Cpu& cpu, XboxGraphics* graphics, uint32_t poly_off)
{
    if (!graphics || !graphics->can_fast_simple_states(cpu, 5)) return false;
    const uint32_t enable = poly_off != 0 ? 1u : 0u;
    float f1 = float(int32_t(poly_off));
    if (int32_t(poly_off) < 0) f1 += cpu.rdf32(0x29ada8);
    f1 = -(f1 * cpu.rdf32(0x4a2160));
    const float f2 = cpu.rdf32(0x4a2164) * f1;
    uint32_t bits2 = 0, bits1 = 0;
    std::memcpy(&bits2, &f2, sizeof(bits2));
    std::memcpy(&bits1, &f1, sizeof(bits1));
    const auto write_rs = [&](uint32_t cache, uint32_t packet, uint32_t sdk, uint32_t val)
    {
        if (cpu.rd32(cache) == val) return;
        cpu.wr32(cache, val);
        graphics->try_simple_render_state(cpu, packet, val);
        cpu.wr32(sdk, val);
    };
    write_rs(0x631c1c, 0x40384, 0x214e24, bits2);
    write_rs(0x631c20, 0x40388, 0x214e28, bits1);
    write_rs(0x631c24, 0x40330, 0x214e2c, enable);
    write_rs(0x631c28, 0x40334, 0x214e30, enable);
    write_rs(0x631c2c, 0x40338, 0x214e34, enable);
    return true;
}

uint32_t prepare_material_flags(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                                XboxAudio& audio, std::ostream& log)
{
    const auto material = cpu.r[6];
    const auto flags = cpu.r[0] = cpu.rd32(material + 4);
    cpu.r[7] = cpu.rd32(0x628d14);
    const auto changed = cpu.r[1] = flags ^ cpu.r[7];
    if (changed & 0x8000)
    {
        const uint32_t zwrite = (flags & 0x8000) ? 1u : 0u;
        if (cpu.rd32(0x631be8) != zwrite)
        {
            if (graphics && graphics->try_simple_render_state(cpu, 0x4035c, zwrite))
            {
                cpu.wr32(0x631be8, zwrite);
                cpu.wr32(0x214df0, zwrite);
            }
            else
            {
                x86_compare_flags<1>(cpu, uint8_t(changed >> 8), 0);
                return 0x171eec; // Depth-write change calls the material render-state setter.
            }
        }
    }
    cpu.r[7] = 1;
    if (cpu.rd8(0x628ca4))
    {
        cpu.r[2] = changed;
        if (changed & 0x10000000)
        {
            const uint32_t enabled = !(flags & 0x10000000);
            if (cpu.rd32(0x631c58) != enabled)
            {
                cpu.wr32(0x631c58, enabled);
                cpu.wr32(0x214e60, enabled);
                cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | 0x2000);
            }
        }
    }
    // Polygon offset is selected by bits 23..26.
    const uint32_t poly_off = (cpu.rd32(material + 4) >> 23) & 15;
    cpu.r[0] = poly_off;
    cpu.r[1] = cpu.rd32(0x631d3c);
    if (cpu.r[1] != poly_off || cpu.rd8(0x6318d0) != 0)
    {
        if (apply_polygon_depth_offset_fast(cpu, graphics, poly_off))
        {
            cpu.wr32(0x631d3c, poly_off);
            cpu.wr8(0x6318d0, 0);
        }
        else
        {
            x86_compare_flags<4>(cpu, cpu.r[1], poly_off);
            if (cpu.zf) x86_compare_flags<1>(cpu, cpu.rd8(0x6318d0), 0);
            return 0x171f7e;
        }
    }
    cpu.r[0] = cpu.rd32(material + 4);
    cpu.wr32(0x628d14, cpu.r[0]);
    if (int32_t(cpu.rd32(material + 0x8c)) > 0)
    {
        const auto factor = cpu.r[0] = cpu.rd32(material + 0x30);
        if (factor != cpu.rd32(0x628cd8))
        {
            if (cpu.rd32(0x631d38) != factor)
            {
                const uint32_t dev = cpu.rd32(0x214f88);
                if (cpu.rd32(dev + 0x784) != 0 || cpu.rd32(dev) < cpu.rd32(dev + 4))
                {
                    cpu.wr32(0x631d38, factor);
                    cpu.push32(factor);
                    cpu.push32(0x171fc0);
                    cpu.eip = 0x204710;
                    const uint32_t next = set_texture_factor(cpu, files, graphics, input, audio, log);
                    if (next != 0x171fc0) return next;
                }
                else
                {
                    x86_compare_flags<4>(cpu, cpu.rd32(0x631d38), factor);
                    return 0x171fb5;
                }
            }
        }
        cpu.r[1] = factor;
        cpu.wr32(0x628cd8, factor);
    }
    cpu.r[0] = cpu.rd32(0x214e8c);
    cpu.wr32(cpu.r[4] + 12, cpu.r[0]);
    if (cpu.r[0])
    {
        cpu.r[0] = cpu.rd32(material + 4);
        cpu.r[1] = cpu.rd32(0x628d14);
        cpu.r[2] = cpu.r[0] ^ cpu.r[1];
        if (cpu.r[2] & 0x20000000)
        {
            x86_compare_flags<4>(cpu, cpu.r[2] & 0x20000000, 0);
            return 0x171feb;
        }
    }
    return 0x172023;
}

struct ShowroomFloorWorldOverride
{
    bool active = false;
    uint32_t world_addr = 0;
    uint8_t saved_world[64]{};
};

static ShowroomFloorWorldOverride g_showroom_floor_world_override;

static float showroom_floor_material_yaw(Cpu& cpu, XboxInput* input, uint32_t material)
{
    if (!material || !input || !input->qol || cpu.rd32(0x51fc60u) >= 3u) return 0.f;
    const float yaw = input->qol->active_turntable_yaw();
    if (std::abs(yaw) < 1e-6f) return 0.f;

    const auto material_in_mesh = [&](uint32_t mesh_ptr) -> bool
    {
        if (!mesh_ptr) return false;
        const uint32_t count = cpu.rd32(mesh_ptr + 0x24u);
        if (count == 0 || count > 256u) return false;
        const uint32_t base = cpu.rd32(mesh_ptr + 0x28u);
        if (!base || material < base) return false;
        const uint32_t diff = material - base;
        return diff < count * 0xe8u && (diff % 0xe8u) == 0;
    };

    // Showroom floor 0x572198 (asset 0x2914): mat[00] (tex0==0) is the stationary outer border ring
    // while mat[01] (tex0!=0, R<=6.25m) is the rotating circular tiled turntable floor.
    if (material_in_mesh(cpu.rd32(0x572198u)) && cpu.rd32(material + 0x94u) != 0)
        return yaw;
    // Showroom contact shadow 0x572188 (asset 0x2912): rotate all materials with the car across
    // both pass 3 and pass 0x13.
    if (material_in_mesh(cpu.rd32(0x572188u)))
        return yaw;
    return 0.f;
}

static void restore_showroom_floor_world(Cpu& cpu, XboxGraphics* graphics, std::ostream& log)
{
    if (!g_showroom_floor_world_override.active) return;
    if (graphics) graphics->consume_commands_inline(cpu, log);
    std::memcpy(cpu.host(g_showroom_floor_world_override.world_addr), g_showroom_floor_world_override.saved_world, 64);
    cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | cpu.rd32(0x212c50 + 4 * 6));
    g_showroom_floor_world_override.active = false;
    g_showroom_floor_world_override.world_addr = 0;
}

uint32_t begin_material_draw(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                             XboxAudio& audio, std::ostream& log)
{
    restore_showroom_floor_world(cpu, graphics, log);
    const uint32_t deferred_ret_pc = cpu.rd32(cpu.r[4]);
    const bool from_deferred_queue = (deferred_ret_pc == 0x1728fau || deferred_ret_pc == 0x172936u);
    const uint32_t entry_material = cpu.rd32(cpu.r[4] + 4);
    if (!from_deferred_queue)
    {
        const float floor_yaw = showroom_floor_material_yaw(cpu, input, entry_material);
        if (std::abs(floor_yaw) >= 1e-6f)
        {
            if (graphics) graphics->consume_commands_inline(cpu, log);
            const uint32_t dev = cpu.rd32(0x214f88);
            const uint32_t world_addr = dev + 0xc60u + 6u * 64u;
            g_showroom_floor_world_override.active = true;
            g_showroom_floor_world_override.world_addr = world_addr;
            std::memcpy(g_showroom_floor_world_override.saved_world, cpu.host(world_addr), 64);
            XboxQol::rotate_world_matrix_y(cpu, world_addr, floor_yaw);
            cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | cpu.rd32(0x212c50 + 4 * 6));
        }
    }
    if (graphics && !from_deferred_queue && !g_showroom_floor_world_override.active && graphics->reuse_car_material(cpu, entry_material, log))
    {
        graphics->end_deferred_car_material();
        cpu.r[0] = (cpu.r[0] & ~0xffu) | 1u;
        return cpu.pop32();
    }
    struct CarMaterialScope
    {
        Cpu& cpu;
        XboxGraphics* graphics;
        std::ostream& log;
        const uint32_t return_sp = cpu.r[4] + 4;
        // A material that leaves for translated code has not returned to its caller yet.
        ~CarMaterialScope() { if (graphics) graphics->finish_car_material(cpu, cpu.r[4] == return_sp, log); }
    } car_material_scope{cpu, from_deferred_queue ? nullptr : graphics, log};
    if (graphics)
    {
        if (from_deferred_queue)
        {
            const uint32_t entry_ptr = cpu.r[6];
            if (entry_ptr >= 0x5f5f48u && entry_ptr < 0x5f5f48u + 1500u * 0x74u &&
                (entry_ptr - 0x5f5f48u) % 0x74u == 0)
            {
                const uint32_t slot = (entry_ptr - 0x5f5f48u) / 0x74u;
                graphics->begin_deferred_car_material(cpu, slot, cpu.rd32(cpu.r[4] + 4));
            }
            else
            {
                graphics->end_deferred_car_material();
            }
        }
        else
        {
            graphics->end_deferred_car_material();
        }
    }
    cpu.r[4] -= 8;
    cpu.r[0] = cpu.rd32(0x214dfc);
    cpu.push32(cpu.r[6]);
    const auto material = cpu.r[6] = cpu.rd32(cpu.r[4] + 16);
    cpu.push32(cpu.r[7]);
    cpu.wr32(cpu.r[4] + 12, cpu.r[0]);
    const auto mask = (cpu.r[0] & ~0x01000000u) | ((cpu.rd8(material + 0xe0) & 7) ? 0x01000000u : 0);
    cpu.r[0] = cpu.r[7] = mask;
    if (cpu.rd32(0x631bf4) != mask)
    {
        if (!graphics) return cpu.stop(0x204200, "Xbox material color-write mask without SDL");
        if (graphics->try_color_write_mask(cpu, mask))
        {
            cpu.wr32(0x631bf4, mask);
            cpu.wr32(0x214dfc, mask);
        }
        else
        {
            cpu.r[1] = 0x40358;
            cpu.r[2] = mask;
            cpu.wr32(0x631bf4, mask);
            cpu.push32(0x171df3);
            cpu.eip = 0x204200;
            graphics->consume_commands_inline(cpu, log);
            const auto next = graphics->set_simple_render_state(cpu, log);
            if (next != 0x171df3) return next;
            cpu.wr32(0x214dfc, cpu.r[7]);
        }
    }
    const auto override_mode = cpu.rd8(0x628d19);
    cpu.r[0] = (cpu.r[0] & ~0xffu) | override_mode;
    cpu.push32(cpu.r[3]);
    cpu.r[3] = 0;
    if (override_mode)
    {
        x86_compare_flags<1>(cpu, override_mode, 0);
        return 0x171e50;
    }

    // The title compares packed material words in this order, then checks
    // the lighting flags. A clean material can draw with the resident state.
    struct Field { unsigned offset, cache, reg; };
    constexpr Field fields[]{{0x1c, 0x628cdc, 0}, {0x20, 0x628cc4, 1}, {0x24, 0x628cf0, 2},
                             {0x2c, 0x628cec, 0}, {0x28, 0x628cf8, 1}};
    bool changed = false;
    for (const auto& field : fields)
    {
        const auto value = cpu.r[field.reg] = cpu.rd32(material + field.offset);
        if (value != cpu.rd32(field.cache)) { changed = true; break; }
    }
    if (!changed)
    {
        cpu.r[2] = cpu.rd32(material + 4) ^ cpu.rd32(0x628d14);
        changed = (cpu.r[2] & 14) != 0;
    }
    const auto custom_paint = graphics ? graphics->resolve_custom_car_paint(cpu, material) : sgt::host::ResolvedPaint{};
    if (custom_paint.active)
    {
        changed = true;
    }
    if (changed)
    {
        std::array<uint32_t, 12> saved_material_words{};
        if (custom_paint.active)
        {
            for (uint32_t i = 0; i < 12u; ++i)
            {
                saved_material_words[i] = cpu.rd32(material + 0x34u + i * 4u);
            }
            const auto wr_f32 = [&](uint32_t addr, float v)
            {
                uint32_t bits = 0;
                std::memcpy(&bits, &v, sizeof(bits));
                cpu.wr32(addr, bits);
            };
            wr_f32(material + 0x34u, custom_paint.r);
            wr_f32(material + 0x38u, custom_paint.g);
            wr_f32(material + 0x3cu, custom_paint.b);
            wr_f32(material + 0x44u, custom_paint.amb_r);
            wr_f32(material + 0x48u, custom_paint.amb_g);
            wr_f32(material + 0x4cu, custom_paint.amb_b);
            wr_f32(material + 0x54u, custom_paint.spec_r);
            wr_f32(material + 0x58u, custom_paint.spec_g);
            wr_f32(material + 0x5cu, custom_paint.spec_b);
        }
        cpu.r[0] = material + 0x34;
        cpu.push32(cpu.r[0]);
        cpu.push32(0x171e71);
        cpu.eip = 0x205ab0;
        if (graphics) graphics->consume_commands_inline(cpu, log);
        const auto next = set_material(cpu, files, graphics, input, audio, log);
        if (custom_paint.active)
        {
            for (uint32_t i = 0; i < 12u; ++i)
            {
                cpu.wr32(material + 0x34u + i * 4u, saved_material_words[i]);
            }
        }
        if (next != 0x171e71) return next;
        cpu.r[1] = cpu.rd32(material + 0x1c);
        cpu.wr32(0x628cdc, custom_paint.active ? 0xdeadbeefu : cpu.r[1]);
        cpu.r[2] = cpu.rd32(material + 0x20);
        cpu.wr32(0x628cc4, cpu.r[2]);
        cpu.r[0] = cpu.rd32(material + 0x24);
        cpu.wr32(0x628cf0, cpu.r[0]);
        cpu.r[1] = cpu.rd32(material + 0x2c);
        cpu.wr32(0x628cec, cpu.r[1]);
        cpu.r[2] = cpu.rd32(material + 0x28);
        cpu.wr32(0x628cf8, cpu.r[2]);
        if (cpu.rd8(0x628d19) != 0)
        {
            x86_compare_flags<1>(cpu, cpu.rd8(0x628d19), 0);
            return 0x171ea5;
        }
    }
    cpu.eip = prepare_material_flags(cpu, files, graphics, input, audio, log);
    if (cpu.eip != 0x172023) return cpu.eip;
    if (graphics) graphics->consume_commands_inline(cpu, log);
    const uint32_t finish_pc = finish_material_draw(cpu, files, graphics, input, audio, log);
    if (graphics && from_deferred_queue && finish_pc == deferred_ret_pc)
        graphics->end_deferred_car_material();
    return finish_pc;
}

uint32_t mesh_shading(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);

uint32_t prepare_mesh_record(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                             XboxAudio& audio, std::ostream& log)
{
    for (;;)
    {
        if (cpu.eip == 0x1717c0)
        {
            cpu.r[4] -= 16;
            cpu.push32(cpu.r[5]);
            cpu.push32(cpu.r[7]);
            cpu.r[7] = cpu.rd32(cpu.r[4] + 28);
            cpu.r[1] = cpu.rd32(cpu.r[7] + 0x78);
            cpu.r[5] = 0;
            cpu.r[0] &= ~0xffu;
            cpu.wr8(cpu.r[4] + 11, 0);
            cpu.wr32(cpu.r[4] + 12, 0);
            if (int32_t(cpu.r[1]) <= 0)
            {
                cpu.r[7] = cpu.pop32();
                cpu.r[5] = cpu.pop32();
                return finish_state_frame(cpu, 16, 0);
            }
            cpu.push32(cpu.r[3]);
            cpu.push32(cpu.r[6]);
            cpu.r[3] = 3;
        }
        else
        {
            if (cpu.eip == 0x171ad9)
            {
                const bool second_pass = (cpu.rd8(cpu.r[7] + 0xe0) & 0x10) != 0;
                if (graphics) graphics->record_mesh_pass_request(second_pass);
                if (second_pass)
                {
                    x86_compare_flags<1>(cpu, 0x10u, 0u);
                    return 0x171ae6;
                }
            }
            // The title reads the count again after drawing each 72-byte record.
            cpu.r[0] = cpu.rd32(cpu.r[4] + 20) + 1;
            cpu.r[1] = cpu.rd32(cpu.r[7] + 0x78);
            cpu.r[5] += 0x48;
            cpu.wr32(cpu.r[4] + 20, cpu.r[0]);
            if (int32_t(cpu.r[0]) >= int32_t(cpu.r[1]))
            {
                cpu.r[6] = cpu.pop32();
                cpu.r[3] = cpu.pop32();
                cpu.r[7] = cpu.pop32();
                cpu.r[5] = cpu.pop32();
                return finish_state_frame(cpu, 16, 0);
            }
            cpu.r[0] = (cpu.r[0] & ~0xffu) | cpu.rd8(cpu.r[4] + 19);
        }
        cpu.r[1] = cpu.rd32(cpu.r[7] + 0x7c);
        if (cpu.rd32(cpu.r[1] + cpu.r[5] + 0x28) != 0x112 && cpu.rd8(0x628d19) == 1)
        {
            x86_compare_flags<1>(cpu, 1u, 1u);
            return 0x17180e;
        }
        if (uint8_t(cpu.r[0]) == 1)
        {
            cpu.r[0] = cpu.rd32(0x628d00) << 7;
            if (cpu.rd32(cpu.r[0] + 0x631910) != 1)
            {
                cpu.r[1] = 1;
                cpu.r[2] = cpu.rd32(0x214ae8) | 0x800;
                cpu.wr32(cpu.r[0] + 0x631910, 1);
                cpu.wr32(0x214ae8, cpu.r[2]);
                cpu.wr32(cpu.r[0] + 0x214b20, 1);
            }
        }
        cpu.r[2] = 1;
        cpu.r[0] = cpu.rd32(cpu.r[7] + 0x7c);
        cpu.r[1] = cpu.rd32(cpu.r[0] + cpu.r[5]);
        const auto shade = cpu.r[1] & 0x30;
        cpu.r[1] = (cpu.r[1] & ~0xffu) | shade;
        x86_compare_flags<1>(cpu, shade, 0x10u);
        cpu.push32(shade == 0x10 ? 1u : 2u);
        cpu.push32(0x17197c);
        cpu.eip = 0x16fc80;
        if (graphics) graphics->consume_commands_inline(cpu, log);
        const auto next = mesh_shading(cpu, files, graphics, input, audio, log);
        if (next == 0x2078f0 && graphics && graphics->on_indexed_material)
        {
            cpu.eip = 0x2078f0;
            graphics->on_indexed_material(graphics->on_indexed_material_ctx);
            if (cpu.eip == 0x210010)
            {
                cpu.eip = set_vertex_streams(cpu, files, graphics, input, audio, log);
                if (cpu.eip == 0x20790d)
                    cpu.eip = graphics->draw_indexed_vertices(cpu, log);
            }
            if (cpu.eip == 0x171ad9 || cpu.eip == 0x171d91) continue;
            return cpu.eip;
        }
        return next;
    }
}

uint32_t finish_material_draw(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                              XboxAudio& audio, std::ostream& log)
{
    if (cpu.eip == 0x172023)
    {
        cpu.push32(cpu.r[6]);
        cpu.push32(0x172029);
        cpu.eip = 0x170b80;
        const auto next = set_material_textures(cpu, files, graphics, input, audio, log);
        if (next != 0x172029) return next;
        cpu.eip = next;
    }
    if (cpu.eip == 0x172029)
    {
        cpu.push32(cpu.r[6]);
        cpu.push32(0x17202f);
        cpu.eip = 0x1717c0;
        const auto next = prepare_mesh_record(cpu, files, graphics, input, audio, log);
        if (next != 0x17202f) return next;
        cpu.eip = next;
    }
    if (cpu.eip == 0x17202f)
    {
        cpu.r[0] = cpu.rd32(0x6318d4);
        cpu.r[4] += 8;
        x86_compare_flags<4>(cpu, cpu.r[0], cpu.r[3]);
        if (cpu.r[0] != cpu.r[3])
        {
            cpu.push32(cpu.r[3]);
            cpu.wr32(0x6318d4, cpu.r[3]);
            cpu.push32(0x172047);
            return 0x209cb0;
        }
        cpu.eip = 0x172047;
    }
    if (cpu.eip == 0x172047)
    {
        cpu.r[0] = cpu.rd32(cpu.r[4] + 12);
        const auto old = cpu.rd32(0x631c84);
        cpu.r[3] = cpu.pop32();
        if (old != cpu.r[0])
        {
            cpu.r[1] = cpu.rd32(0x214ae8) | 0x3000;
            cpu.wr32(0x631c84, cpu.r[0]);
            cpu.wr32(0x214ae8, cpu.r[1]);
            cpu.wr32(0x214e8c, cpu.r[0]);
        }
        cpu.r[2] = cpu.rd32(cpu.r[4] + 12);
        const auto mask = cpu.rd32(0x631bf4);
        cpu.r[6] = cpu.r[2];
        if (mask != cpu.r[2])
        {
            if (!graphics) return cpu.stop(0x204200, "Xbox material color-write mask without SDL");
            if (graphics->try_color_write_mask(cpu, cpu.r[2]))
            {
                cpu.wr32(0x631bf4, cpu.r[2]);
                cpu.wr32(0x214dfc, cpu.r[2]);
            }
            else
            {
                x86_compare_flags<4>(cpu, mask, cpu.r[2]);
                cpu.r[1] = 0x40358;
                cpu.wr32(0x631bf4, cpu.r[2]);
                cpu.push32(0x17208e);
                cpu.eip = 0x204200;
                const auto next = graphics->set_simple_render_state(cpu, log);
                if (next != 0x17208e) return next;
                cpu.eip = next;
            }
        }
    }
    if (cpu.eip == 0x17208e) cpu.wr32(0x214dfc, cpu.r[6]);
    restore_showroom_floor_world(cpu, graphics, log);
    cpu.r[7] = cpu.pop32();
    cpu.r[0] = (cpu.r[0] & ~0xffu) | 1;
    cpu.r[6] = cpu.pop32();
    return finish_state_frame(cpu, 8, 0);
}

uint32_t mesh_shading(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                      XboxAudio& audio, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox mesh shading without SDL");
    const auto selection = cpu.r[0] = cpu.rd32(cpu.r[4] + 4);
    cpu.push32(cpu.r[6]);
    if (selection == 1 || selection == 2)
    {
        const auto shade = cpu.r[6] = 0x1cff + selection;
        const auto previous = cpu.rd32(0x631bf0);
        x86_compare_flags<4>(cpu, previous, shade);
        if (previous != shade)
        {
            cpu.r[1] = 0x4037c;
            cpu.r[2] = shade;
            cpu.wr32(0x631bf0, shade);
            cpu.push32(0x16fcb5);
            cpu.eip = 0x204200;
            const auto next = graphics->set_simple_render_state(cpu, log);
            if (next != 0x16fcb5) return next;
            cpu.wr32(0x214df8, cpu.r[6]);
        }
    }
    else x86_compare_flags<4>(cpu, selection, 2u);
    cpu.r[0] = (cpu.r[0] & ~0xffu) | 1;
    cpu.r[6] = cpu.pop32();
    const auto caller = cpu.pop32();
    if (caller != 0x17197c) return caller;

    // The material mesh loop selects face culling, primitive topology and the
    // vertex state consecutively. Resume at the original continuation on a stall.
    const auto material = cpu.r[7], offset = cpu.r[5];
    cpu.r[2] = cpu.rd32(material + 0x7c);
    const auto faces = cpu.r[0] = cpu.rd32(cpu.r[2] + offset) & 12;
    cpu.r[4] += 4;
    cpu.push32(faces == 12 ? cpu.r[3] : faces == 8 ? 2u : 0u);
    cpu.push32(0x1719a0);
    cpu.eip = 0x16fdf0;
    const auto next = mesh_culling(cpu, files, graphics, input, audio, log);
    if (next != 0x1719a0) return next;

    cpu.r[4] += 4;
    const auto mesh_flags = cpu.rd32(cpu.rd32(material + 0x7c) + offset);
    const auto type = mesh_flags & cpu.r[3];
    const auto topology = type == 2 ? 5u : type ? 7u : 6u;
    cpu.wr32(0x628ce8, topology);
    cpu.wr32(0x628ce4, topology);
    cpu.r[2] = cpu.rd32(material + 0x7c);
    cpu.wr32(0x498b28, cpu.rd32(cpu.r[2] + offset));
    cpu.r[1] = cpu.rd32(material + 0x7c);
    cpu.r[0] = cpu.rd32(cpu.r[1] + offset + 8);
    if (!cpu.r[0])
    {
        x86_compare_flags<4>(cpu, 0u, 0u);
        return 0x171d91;
    }
    cpu.r[0] = cpu.rd32(cpu.r[4] + 0x14);
    cpu.r[1] = material;
    cpu.push32(0x1719f2);
    cpu.eip = 0x170b20;
    const auto after_state = mesh_vertex_state(cpu, files, graphics, input, audio, log);
    if (after_state != 0x1719f8) return after_state;
    cpu.eip = after_state;
    return prepare_material_mesh_draw(cpu, files, graphics, input, audio, log);
}

template<uint32_t cache, uint32_t packet, uint32_t resume, uint32_t sdk_state>
uint32_t set_cached_render_flag(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    cpu.r[0] = cpu.rd32(cache);
    const auto value = cpu.rd8(cpu.r[4] + 4);
    if (cpu.r[0] == value)
    {
        cpu.r[0] = (cpu.r[0] & ~0xffu) | 1u;
        return cpu.pop32();
    }
    if (graphics && graphics->try_simple_render_state(cpu, packet, value))
    {
        cpu.wr32(cache, value);
        cpu.wr32(sdk_state, value);
        cpu.r[0] = (cpu.r[0] & ~0xffu) | 1u;
        return cpu.pop32();
    }
    cpu.push32(cpu.r[6]);
    cpu.r[6] = value;
    x86_compare_flags<4>(cpu, cpu.r[0], value);
    if (!cpu.zf)
    {
        cpu.r[2] = value;
        cpu.r[1] = packet;
        cpu.wr32(cache, value);
        cpu.push32(resume);
        cpu.eip = 0x204200;
        if (!graphics) return cpu.stop(cpu.eip, "Xbox render state without SDL");
        graphics->consume_commands(cpu, log);
        const auto next = graphics->set_simple_render_state(cpu, log);
        if (next != resume) return next;
        cpu.wr32(sdk_state, cpu.r[6]);
    }
    cpu.r[0] = (cpu.r[0] & ~0xffu) | 1;
    cpu.r[6] = cpu.pop32();
    const auto caller = cpu.pop32();
    if (graphics) graphics->consume_commands_inline(cpu, log);
    return caller;
}

template uint32_t set_cached_render_flag<0x631bd4, 0x40304, 0x16f5e1, 0x214ddc>(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
template uint32_t set_cached_render_flag<0x631bd8, 0x40300, 0x16f611, 0x214de0>(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
template uint32_t set_cached_render_flag<0x631be8, 0x4035c, 0x16f641, 0x214df0>(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);

static uint32_t reset_material_cache_direct(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                                            XboxAudio& audio, std::ostream& log, uint32_t material)
{
    cpu.wr32(0x628cf4, 0xffffffffu);
    cpu.wr32(0x628cf8, 0xffffffffu);
    const uint32_t factor = cpu.rd32(material + 0x30);
    if (cpu.rd32(0x631d38) != factor)
    {
        cpu.wr32(0x631d38, factor);
        cpu.push32(factor);
        cpu.push32(0x1725dd);
        cpu.eip = 0x204710;
        if (graphics) graphics->consume_commands_inline(cpu, log);
        const auto next = set_texture_factor(cpu, files, graphics, input, audio, log);
        if (next != 0x1725dd) return next;
    }
    cpu.wr32(0x628cd8, cpu.rd32(material + 0x30));
    cpu.wr32(0x628d14, ~cpu.rd32(material + 4));
    const int32_t tex_count = int32_t(cpu.rd32(material + 0x8c));
    cpu.wr32(0x628cc8, 0xffffffffu);
    cpu.wr32(0x628cb4, 0);
    if (tex_count > 0) cpu.wr32(0x628d04, ~cpu.rd32(material + 0x94));
    cpu.wr32(0x628ccc, 0xffffffffu);
    cpu.wr32(0x628cb8, 0);
    if (tex_count > 1) cpu.wr32(0x628d08, ~cpu.rd32(material + 0xa8));
    cpu.wr32(0x628cd0, 0xffffffffu);
    cpu.wr32(0x628cbc, 0);
    if (tex_count > 2) cpu.wr32(0x628d0c, ~cpu.rd32(material + 0xbc));
    cpu.wr32(0x628cd4, 0xffffffffu);
    cpu.wr32(0x628cc0, 0);
    if (tex_count > 3) cpu.wr32(0x628d10, ~cpu.rd32(material + 0xd0));
    if (int32_t(cpu.rd32(material + 0x78)) > 0)
        cpu.wr32(0x498b28, ~cpu.rd32(cpu.rd32(material + 0x7c)));
    return 0;
}

uint32_t sega_reset_material_cache(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                                   XboxAudio& audio, std::ostream& log)
{
    cpu.push32(cpu.r[6]);
    const uint32_t material = cpu.r[6] = cpu.rd32(cpu.r[4] + 8);
    cpu.push32(cpu.r[7]);
    cpu.r[7] = 0xffffffffu;
    const uint32_t bail = reset_material_cache_direct(cpu, files, graphics, input, audio, log, material);
    if (bail) return bail;
    cpu.r[7] = cpu.pop32();
    cpu.r[0] = (cpu.r[0] & ~0xffu) | 1u;
    cpu.r[6] = cpu.pop32();
    return cpu.pop32();
}

uint32_t transparent_material_draw(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                                   XboxAudio& audio, std::ostream& log)
{
    const uint32_t material = cpu.rd32(cpu.r[4] + 4);
    const uint32_t sort_mode = cpu.rd32(0x498c30);
    if (sort_mode != 0)
    {
        const int32_t count = int32_t(cpu.rd32(0x6206f8));
        if (input && input->qol)
        {
            if (count == 0) input->qol->clear_goods_deferred_materials();
            if (input->qol->is_goods_cull_override_active())
                input->qol->record_goods_deferred_material(material);
        }
        if (count >= 0x5dc)
        {
            cpu.r[0] &= ~0xffu;
            return cpu.pop32();
        }
        if (graphics) graphics->record_deferred_car_mesh(cpu, uint32_t(count), material);
        const float floor_yaw = showroom_floor_material_yaw(cpu, input, material);
        const bool rotate_deferred_floor = std::abs(floor_yaw) >= 1e-6f;
        bool pushed_world = false;
        if (cpu.rd32(0x5f5f40) == 0 || rotate_deferred_floor)
        {
            const int32_t mcount = int32_t(cpu.rd32(0x5f5f44));
            if (mcount >= 0x1f4)
            {
                cpu.r[0] &= ~0xffu;
                return cpu.pop32();
            }
            cpu.wr32(0x5f5f40, rotate_deferred_floor ? 0u : 1u);
            cpu.wr32(0x5f5f44, uint32_t(mcount + 1));
            const uint32_t dev = cpu.rd32(0x214f88);
            const uint32_t dst_world = 0x5ee240u + uint32_t(mcount) * 0x40u;
            std::memcpy(cpu.host(dst_world), cpu.host(dev + 0xde0u), 64);
            if (rotate_deferred_floor)
                XboxQol::rotate_world_matrix_y(cpu, dst_world, floor_yaw);
            pushed_world = true;
        }
        const uint32_t entry = 0x5f5f48u + uint32_t(count) * 0x74u;
        cpu.wr32(0x6206f8, uint32_t(count + 1));
        const uint32_t world_ptr = 0x5ee200u + cpu.rd32(0x5f5f44) * 0x40u;
        const uint32_t view_ptr = 0x5ee240u + cpu.rd32(0x620700) * 0x40u;
        const uint32_t proj_ptr = 0x5ee240u + cpu.rd32(0x6206fc) * 0x40u;
        cpu.wr32(entry + 0x04, world_ptr);
        cpu.wr32(entry + 0x08, view_ptr);
        cpu.wr32(entry + 0x0c, proj_ptr);
        cpu.wr32(entry + 0x6c, 0u);
        cpu.wr32(entry + 0x30, material);
        cpu.wr32(entry + 0x20, 0u);
        if (cpu.rd8(0x628d19) == 1)
        {
            cpu.wr8(entry + 0x24, 1u);
            cpu.wr32(entry + 0x28, cpu.rd32(0x628ce0));
            cpu.wr32(entry + 0x2c, cpu.rd32(0x628cfc));
        }
        else
        {
            cpu.wr8(entry + 0x24, 0u);
        }
        std::memcpy(cpu.host(entry + 0x10), cpu.host(0x6280e8), 16);
        cpu.wr32(entry + 0x70, 0u);

        const auto* w = reinterpret_cast<const float*>(cpu.host(world_ptr));
        const auto* v = reinterpret_cast<const float*>(cpu.host(view_ptr));
        float z = 0.f;
        if (sort_mode == 2 && cpu.rdf32(material + 0x14) > cpu.rdf32(0x29ac3c))
        {
            const float r0 = ((w[2] * v[10] + w[1] * v[6]) + w[3] * v[14]) + v[2] * w[0];
            const float r1 = ((w[6] * v[10] + w[5] * v[6]) + w[7] * v[14]) + w[4] * v[2];
            const float r2 = ((w[10] * v[10] + w[9] * v[6]) + w[11] * v[14]) + w[8] * v[2];
            const float r3 = ((w[14] * v[10] + w[13] * v[6]) + w[15] * v[14]) + w[12] * v[2];
            z = ((cpu.rdf32(material + 0x10) * r2 + cpu.rdf32(material + 0x0c) * r1) + cpu.rdf32(material + 0x08) * r0) + r3;
        }
        else if (sort_mode == 2 || pushed_world)
        {
            z = (((w[15] * v[14] + w[14] * v[10]) + w[13] * v[6]) + w[12] * v[2]);
        }
        else
        {
            z = cpu.rdf32(cpu.rd32(0x628d30));
        }
        z = (cpu.rdf32(material + 0x18) + cpu.rdf32(0x628d20)) + z;
        cpu.wrf32(entry, z);
        uint32_t zbits = 0;
        std::memcpy(&zbits, &z, sizeof(zbits));
        const uint32_t bucket_addr = cpu.rd32(0x6288f8) + (zbits & 0xffu) * 4u;
        cpu.wr32(entry + 0x70, cpu.rd32(bucket_addr));
        cpu.wr32(0x628d30, entry);
        cpu.wr32(bucket_addr, entry);
        cpu.r[0] = (cpu.r[0] & ~0xffu) | 1u;
        return cpu.pop32();
    }

    // Immediate transparent draw path (DAT_00498c30 == 0).
    // Establish the exact stack frame of 0x172220 (PUSH EBX; PUSH ESI) so any rare
    // bailout resumes cleanly at 0x172231 or 0x1722b3.
    cpu.push32(cpu.r[3]);
    cpu.r[3] = 0;
    cpu.push32(cpu.r[6]);
    if (!graphics || !graphics->can_fast_simple_states(cpu, 8))
    {
        cpu.r[0] = 0;
        x86_compare_flags<4>(cpu, 0u, 0u);
        return 0x172231;
    }
    const auto write_rs = [&](uint32_t cache, uint32_t packet, uint32_t sdk, uint32_t val)
    {
        if (cpu.rd32(cache) == val) return;
        cpu.wr32(cache, val);
        graphics->try_simple_render_state(cpu, packet, val);
        cpu.wr32(sdk, val);
    };
    write_rs(0x631bd4, 0x40304, 0x214ddc, 1u);
    write_rs(0x631bd8, 0x40300, 0x214de0, 1u);
    write_rs(0x631bdc, 0x40340, 0x214de4, 1u);
    write_rs(0x631bd0, 0x4033c, 0x214dd8, 0x206u);
    const uint32_t mat_flags = cpu.rd32(material + 4);
    if (cpu.rd32(0x628d14) != mat_flags)
    {
        const uint32_t bflags = cpu.rd8(0x628d19) ? cpu.rd32(0x628cfc) : mat_flags;
        constexpr uint32_t factors[2][6] = {{0, 1, 0x302, 0x303, 0x300, 0x301},
                                            {0, 1, 0x302, 0x303, 0x306, 0x307}};
        const uint32_t src_sel = (bflags >> 7) & 15;
        if (src_sel <= 5) write_rs(0x631be0, 0x40344, 0x214de8, factors[1][src_sel]);
        const uint32_t dst_sel = (bflags >> 11) & 15;
        if (dst_sel <= 5) write_rs(0x631be4, 0x40348, 0x214dec, factors[0][dst_sel]);
    }
    cpu.r[6] = material;
    cpu.push32(material);
    cpu.push32(0x1722b3);
    cpu.eip = 0x171db0;
    const uint32_t next = begin_material_draw(cpu, files, graphics, input, audio, log);
    if (next != 0x1722b3) return next;
    cpu.r[4] += 4;
    cpu.r[6] = cpu.pop32();
    cpu.r[0] = (cpu.r[0] & ~0xffu) | 1u;
    cpu.r[3] = cpu.pop32();
    return cpu.pop32();
}

uint32_t sega_draw_material_list(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                                 XboxAudio& audio, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox material list without SDL");
    const auto ring_tight = [&]() -> bool
    {
        const uint32_t dev = cpu.rd32(0x214f88);
        return cpu.rd32(dev) + 256u >= cpu.rd32(dev + 4);
    };
    const auto set_rs_if_changed = [&](uint32_t title_cache, uint32_t reg, uint32_t sdk_cache, uint32_t val, uint32_t ret_pc) -> uint32_t
    {
        if (cpu.rd32(title_cache) == val) return 0;
        if (graphics->try_simple_render_state(cpu, reg, val))
        {
            cpu.wr32(title_cache, val);
            cpu.wr32(sdk_cache, val);
            return 0;
        }
        cpu.r[1] = reg;
        cpu.r[2] = val;
        cpu.wr32(title_cache, val);
        cpu.push32(ret_pc);
        cpu.eip = 0x204200;
        graphics->consume_commands_inline(cpu, log);
        const auto next = graphics->set_simple_render_state(cpu, log);
        if (next != ret_pc) return next;
        cpu.wr32(sdk_cache, val);
        return 0;
    };

    // A projected material can return through translated code. Both draw
    // continuations still have the argument on the stack. Resume the list
    // with its original mask and BL cache flag, without resetting the mesh.
    const bool resume = cpu.eip == 0x172d0c || cpu.eip == 0x172d30;
    if (resume)
    {
        cpu.r[4] += 4;
    }
    else
    {
        cpu.r[4] -= 8;
        cpu.push32(cpu.r[3]);
        cpu.push32(cpu.r[5]);
        cpu.push32(cpu.r[6]);
        cpu.push32(cpu.r[7]);
        cpu.wr32(0x628ce8, cpu.rd32(0x628ce4));
        cpu.wr32(0x5f5f40, 0);
    }
    const uint32_t frame_esp = cpu.r[4];
    const uint32_t mesh_ptr = cpu.rd32(frame_esp + 0x1c);
    bool first_material = resume ? (cpu.r[3] & 0xffu) != 0 : cpu.rd32(0x498b28) == 0xffffffffu;
    uint32_t saved_mask = cpu.rd32(frame_esp + 0x10);
    if (!resume && cpu.rd8(0x5eafa0) != 0)
    {
        saved_mask = cpu.rd32(0x214dfc);
        cpu.wr32(frame_esp + 0x10, saved_mask);
        const uint32_t masked = saved_mask & 0xfeffffffu;
        if (cpu.rd32(0x631bf4) != masked)
        {
            if (ring_tight())
            {
                cpu.r[3] = (cpu.r[3] & ~0xffu) | (first_material ? 1u : 0u);
                cpu.r[5] = 0;
                cpu.r[6] = masked;
                cpu.r[2] = masked;
                cpu.r[1] = 0x40358;
                cpu.wr32(0x631bf4, masked);
                cpu.push32(0x172bad);
                cpu.eip = 0x204200;
                return 0x204200;
            }
            const auto bail = set_rs_if_changed(0x631bf4, 0x40358, 0x214dfc, masked, 0x172bad);
            if (bail) return bail;
        }
    }
    const int32_t count = int32_t(cpu.rd32(mesh_ptr + 0x24));
    const int32_t first = resume ? int32_t(cpu.rd32(frame_esp + 0x14) + 1u) : 0;
    for (int32_t i = first; i < count; ++i)
    {
        cpu.wr32(frame_esp + 0x14, uint32_t(i));
        const uint32_t mat_offset = uint32_t(i) * 0xe8u;
        if (ring_tight())
        {
            cpu.r[3] = (cpu.r[3] & ~0xffu) | (first_material ? 1u : 0u);
            cpu.r[5] = mat_offset;
            cpu.r[7] = mesh_ptr;
            return 0x172bd0;
        }
        const uint32_t material = cpu.rd32(mesh_ptr + 0x28) + mat_offset;
        const bool override_mode = (cpu.rd8(0x628d19) != 0);
        const uint32_t mat_flags = cpu.rd32(material + 4);
        if (override_mode || (mat_flags & 0x40u))
        {
            if (first_material && cpu.rd32(0x498c30) == 0)
            {
                const auto bail = reset_material_cache_direct(cpu, files, graphics, input, audio, log, material);
                if (bail) return bail;
                first_material = false;
            }
            cpu.r[3] = (cpu.r[3] & ~0xffu) | (first_material ? 1u : 0u);
            cpu.r[5] = mat_offset;
            cpu.r[6] = material;
            cpu.r[7] = mesh_ptr;
            cpu.push32(material);
            cpu.push32(0x172d30);
            cpu.eip = 0x172220;
            const uint32_t next = transparent_material_draw(cpu, files, graphics, input, audio, log);
            if (next != 0x172d30) return next;
            cpu.r[4] += 4;
            continue;
        }
        if (first_material)
        {
            const auto bail = reset_material_cache_direct(cpu, files, graphics, input, audio, log, material);
            if (bail) return bail;
            first_material = false;
        }
        const uint32_t changed = mat_flags ^ cpu.rd32(0x628d14);
        if (changed & 0x410040u)
        {
            if (mat_flags & 0x400000u)
            {
                if (auto bail = set_rs_if_changed(0x631bd4, 0x40304, 0x214ddc, 1u, 0x16f5e1)) return bail;
                if (auto bail = set_rs_if_changed(0x631be0, 0x40344, 0x214de8, 0u, 0x172c48)) return bail;
                if (auto bail = set_rs_if_changed(0x631be4, 0x40348, 0x214dec, 1u, 0x172c71)) return bail;
            }
            else if (!(mat_flags & 0x10000u))
            {
                if (auto bail = set_rs_if_changed(0x631bd4, 0x40304, 0x214ddc, 0u, 0x16f5e1)) return bail;
                if (auto bail = set_rs_if_changed(0x631bd8, 0x40300, 0x214de0, 0u, 0x16f611)) return bail;
            }
            else
            {
                if (auto bail = set_rs_if_changed(0x631bd4, 0x40304, 0x214ddc, 0u, 0x16f5e1)) return bail;
                if (auto bail = set_rs_if_changed(0x631bd8, 0x40300, 0x214de0, 1u, 0x16f611)) return bail;
                if (auto bail = set_rs_if_changed(0x631bdc, 0x40340, 0x214de4, 1u, 0x172cda)) return bail;
                if (auto bail = set_rs_if_changed(0x631bd0, 0x4033c, 0x214dd8, 0x206u, 0x172d00)) return bail;
            }
        }
        // Populate registers matching 0x172d06: PUSH ESI; CALL 0x171db0 so any
        // interior bailout from begin_material_draw returns seamlessly to 0x172d0c.
        cpu.r[3] = (cpu.r[3] & ~0xffu) | (first_material ? 1u : 0u);
        cpu.r[5] = mat_offset;
        cpu.r[6] = material;
        cpu.r[7] = mesh_ptr;
        cpu.push32(material);
        cpu.push32(0x172d0c);
        cpu.eip = 0x171db0;
        const uint32_t next = begin_material_draw(cpu, files, graphics, input, audio, log);
        if (next != 0x172d0c) return next;
        cpu.r[4] += 4; // pop material arg
    }
    cpu.wr32(frame_esp + 0x14, uint32_t((std::max)(first, count)));
    cpu.r[0] = cpu.rd32(0x498b28);
    if (count > 0) cpu.r[1] = uint32_t(count);
    cpu.r[2] = saved_mask;
    cpu.wr32(0x498b2c, cpu.r[0]);
    cpu.wr32(0x498b28, 0xffffffffu);
    if (cpu.rd8(0x5eafa0) != 0)
    {
        if (cpu.rd32(0x631bf4) != saved_mask)
        {
            if (ring_tight())
            {
                cpu.r[2] = saved_mask;
                cpu.r[6] = saved_mask;
                return 0x172d6e;
            }
            if (auto bail = set_rs_if_changed(0x631bf4, 0x40358, 0x214dfc, saved_mask, 0x172d88)) return bail;
        }
    }
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.r[5] = cpu.pop32();
    cpu.r[0] = (cpu.r[0] & ~0xffu) | 1u;
    cpu.r[3] = cpu.pop32();
    return finish_state_frame(cpu, 8, 0);
}


} // namespace xbox_services
