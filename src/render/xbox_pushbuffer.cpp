// NV2A pushbuffer command decoder, render/texture/combiner state updates,
// tile configuration, and vertex/surface lock helpers.
#include "render/xbox_graphics.h"
#include "render/xbox_graphics_internal.h"
#include "xbox/memory.h"
#include "xbox/runtime.h"
#include "x86_ops.h"
#include <algorithm>
#include <cstring>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>

using namespace sgt::render::detail;

void XboxGraphics::refresh_vertex_pages()
{
    // Cache only successful page translations. A new allocation uses free
    // space, while removing a mapping can invalidate a cached host pointer.
    if (vertex_page_revision != guest_memory->dma_mapping_revision())
    {
        vertex_pages.fill({});
        packed_vertex_span = {};
        vertex_page_revision = guest_memory->dma_mapping_revision();
    }
}

void XboxGraphics::set_vertex_format(unsigned slot, uint32_t value)
{
    vertex_formats[slot] = value;
    vertex_sizes[slot] = attribute_bytes(value);
    if (value & 0xf0) active_vertex_slots |= 1u << slot;
    else active_vertex_slots &= ~(1u << slot);
}

uint32_t XboxGraphics::set_vertex_streams(Cpu& cpu)
{
    // CDevice_SetStateVB has flushed dirty state and reserved its ring span.
    const auto sp = cpu.r[4], ring = cpu.r[0], device_address = cpu.rd32(sp + 0x18);
    const bool formats = (cpu.r[3] & 0x10) != 0;
    if (!push_bytes || ring != get || ring < push_base || (ring & 3) || fragmented_strip ||
        uint64_t(ring) + 196 > uint64_t(push_base) + push_bytes || device_address != 0x214f90)
    {
        cpu.zf = !formats; // TEST BL,0x10 before the original MOV ECX,EAX and JZ.
        cpu.cf = cpu.of = cpu.sf = false;
        cpu.pf = parity(cpu.r[3] & 0x10);
        return 0x210082;
    }

    const auto declaration = cpu.rd32(sp + 0x10), order = cpu.r[5], base_vertex = cpu.r[7];
    uint32_t cursor = ring;
    if (formats)
    {
        cpu.wr32(cursor, 0x401760);
        cursor += 4;
        for (unsigned slot = 0; slot < 16; ++slot)
        {
            const auto element = declaration + 16u * cpu.rd8(order + slot);
            const auto stream = 0x217448u + 12u * cpu.rd32(element + 0x14);
            const auto format = (cpu.rd32(stream) << 8) + cpu.rd32(element + 0x1c);
            cpu.wr32(cursor, format);
            cursor += 4;
            set_vertex_format(slot, format);
        }
    }
    // EDI selects the path. The indexed path reads the base from the caller stack.
    for (unsigned slot = 0; slot < 16; ++slot)
    {
        const auto element = declaration + 16u * cpu.rd8(order + slot);
        // EDX is caller-visible after the last iteration, including unused slots.
        cpu.r[2] = base_vertex ? declaration : element;
        if (cpu.rd32(element + 0x1c) == 2) continue;
        const auto stream = 0x217448u + 12u * cpu.rd32(element + 0x14);
        if (base_vertex) cpu.r[2] = stream;
        const auto buffer = cpu.rd32(stream + 8);
        if (!buffer) continue;
        const auto offset = cpu.rd32(buffer + 4) + cpu.rd32(element + 0x18) + cpu.rd32(stream + 4) +
                            (base_vertex ? cpu.rd32(stream) * cpu.rd32(sp + 0x20) : 0);
        cpu.wr32(cursor, 0x41720 + 4 * slot);
        cpu.wr32(cursor + 4, offset);
        cursor += 8;
        vertex_offsets[slot] = offset;
    }
    if (base_vertex) cpu.wr32(sp + 0x14, 16);
    get = cursor;
    cpu.wr32(device_address, cursor);
    cpu.r[0] = device_address;
    cpu.r[1] = cursor;
    cpu.r[5] = cpu.pop32();
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.r[3] = cpu.pop32();
    x86_compare_flags<4>(cpu, 0x41760, 0x41760);
    if (profile_end_ms) ++profile_sdk_streams;
    return base_vertex ? 0x21019b : 0x210122; // Original ADD ESP and RET.
}

void XboxGraphics::set_combiner_word(uint32_t& current, uint32_t value)
{
    if (current != value)
    {
        material_dirty = true;
        current = value;
    }
}

bool XboxGraphics::apply_render_state(Cpu& cpu, uint32_t method, uint32_t value)
{
    switch (method)
    {
    case 0x300: alpha_test = value != 0; break;
    case 0x304: blend.enable_blend = value != 0; break;
    case 0x308:
        cull_enabled = value != 0;
        rasterizer.cull_mode = cull_enabled ? cull_face : SDL_GPU_CULLMODE_NONE;
        break;
    case 0x39c:
        if (value != 0x404 && value != 0x405) cpu.stop(cpu.eip, "Xbox GPU cull face mode");
        cull_face = value == 0x404 ? SDL_GPU_CULLMODE_FRONT : SDL_GPU_CULLMODE_BACK;
        rasterizer.cull_mode = cull_enabled ? cull_face : SDL_GPU_CULLMODE_NONE;
        break;
    case 0x3a0:
        if (value != 0x900 && value != 0x901) cpu.stop(cpu.eip, "Xbox GPU front face winding");
        rasterizer.front_face = value == 0x900 ? SDL_GPU_FRONTFACE_CLOCKWISE : SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
        break;
    case 0x33c: alpha_compare = comparison(value); break;
    case 0x340: alpha_reference = uint8_t(value); break;
    case 0x344: blend.src_color_blendfactor = blend.src_alpha_blendfactor = blend_factor(value); break;
    case 0x348: blend.dst_color_blendfactor = blend.dst_alpha_blendfactor = blend_factor(value); break;
    case 0x34c: blend_constant_alpha = (value >> 24) / 255.f; break;
    case 0x350: // NV097_SET_BLEND_EQUATION
        switch (value)
        {
        case 0x8006: blend.color_blend_op = SDL_GPU_BLENDOP_ADD; break;
        case 0x8007: blend.color_blend_op = SDL_GPU_BLENDOP_MIN; break;
        case 0x8008: blend.color_blend_op = SDL_GPU_BLENDOP_MAX; break;
        case 0x800a: blend.color_blend_op = SDL_GPU_BLENDOP_SUBTRACT; break;
        case 0x800b: blend.color_blend_op = SDL_GPU_BLENDOP_REVERSE_SUBTRACT; break;
        default: cpu.stop(cpu.eip, "Xbox blend equation");
        }
        blend.alpha_blend_op = blend.color_blend_op;
        break;
    case 0x354: depth_stencil.compare_op = comparison(value); break;
    case 0x358:
        blend.enable_color_write_mask = true;
        blend.color_write_mask = ((value >> 16) & 1) | ((value >> 7) & 2) |
                                 ((value & 1) << 2) | ((value >> 21) & 8);
        break;
    case 0x30c: depth_stencil.enable_depth_test = value != 0; break;
    case 0x32c: depth_stencil.enable_stencil_test = value != 0; break;
    case 0x330: case 0x334: break;
    case 0x338: rasterizer.enable_depth_bias = value != 0; break;
    case 0x384: std::memcpy(&rasterizer.depth_bias_slope_factor, &value, sizeof(float)); break;
    case 0x388: std::memcpy(&rasterizer.depth_bias_constant_factor, &value, sizeof(float)); break;
    case 0x35c: depth_stencil.enable_depth_write = value != 0; break;
    case 0x310: dither_enabled = value != 0; break;
    case 0x318: point_attenuation = value != 0; break;
    case 0x31c: point_smoothing = value != 0; break;
    case 0x320: case 0x324: // D3DDevice_SetRenderState_EdgeAntiAlias
        if (value) cpu.stop(cpu.eip, "Xbox line or polygon smoothing");
        break;
    case 0x43c: point_size = (value & 0x1ff) / 8.0f; break;
    case 0x37c:
        if (value != 0x1d01) cpu.stop(cpu.eip, "Xbox flat shading");
        break;
    case 0x3a4: normalize_normals = value != 0; break;
    case 0x1d78: zmin_max_control = value; break;
    default: return false;
    }
    return true;
}

uint32_t XboxGraphics::write_texture_matrices(Cpu& cpu)
{
    // The SDK has checked the vertex shader and initialized its four-stage loop.
    const auto frame = cpu.r[4], device_address = cpu.r[1];
    for (; cpu.r[5] < 0x40430; cpu.r[5] += 4, cpu.r[6] += 64)
    {
        const auto stage = (cpu.r[5] - 0x40420) / 4;
        const auto state = cpu.rd32(frame + 16);
        cpu.r[0] = state;
        if (stage >= 4 || device_address != 0x214f90 || cpu.r[3] || state != 0x214b60 + stage * 128 ||
            cpu.r[6] != device_address + 0xd0c + stage * 64 || !push_bytes || fragmented_strip ||
            get != cpu.rd32(device_address) || get < push_base || (get & 3) ||
            get >= cpu.rd32(device_address + 4))
            return 0x20f2e4;
        const auto transform = cpu.rd32(state - 28);
        const unsigned bytes = transform ? 76 : 8;
        if (uint64_t(get) + bytes > uint64_t(push_base) + push_bytes) return 0x20f2e4;
        auto& unit = texture_units[stage];
        if (transform)
        {
            const auto coordinates = cpu.rd32(state);
            const auto declaration = cpu.rd32(device_address + 0x794);
            unsigned inputs = coordinates >> 16 ? 3 : (cpu.rd32(declaration + 16) >> ((coordinates % 4) * 8)) & 255;
            if (!inputs) inputs = 2;
            const unsigned outputs = transform & 255;
            const bool projected = (transform & 256) != 0;
            // Two-component inputs expand with a zero Z and feed translation
            // through W. Three-component inputs use all four matrix columns.
            if ((inputs != 2 && inputs != 3) || outputs < 2 || outputs > 4 ||
                (outputs == 2 && projected) || (inputs == 2 && outputs == 4 && !projected))
                return 0x20f2e4;

            const auto source = cpu.r[6] - 44;
            const auto* columns = reinterpret_cast<const float*>(cpu.host(source));
            auto x = _mm_loadu_ps(columns);
            auto y = _mm_loadu_ps(columns + 4);
            auto z = inputs == 3 ? _mm_loadu_ps(columns + 8) : _mm_setzero_ps();
            auto w = _mm_loadu_ps(columns + 4 * inputs);
            // FLD/FSTP can quiet signaling NaNs. Keep their original handling.
            const auto unordered = _mm_or_ps(_mm_cmpunord_ps(y, y),
                _mm_or_ps(_mm_cmpunord_ps(z, z), _mm_cmpunord_ps(w, w)));
            if (_mm_movemask_ps(unordered)) return 0x20f2e4;
            _MM_TRANSPOSE4_PS(x, y, z, w);
            if (outputs < 4)
            {
                w = projected ? z : _mm_set_ps(1.f, 0.f, 0.f, 0.f);
                if (outputs == 2 || projected) z = _mm_setzero_ps();
            }
            _mm_storeu_ps(unit.matrix.data(), x);
            _mm_storeu_ps(unit.matrix.data() + 4, y);
            _mm_storeu_ps(unit.matrix.data() + 8, z);
            _mm_storeu_ps(unit.matrix.data() + 12, w);
            cpu.wr32(frame + 24, coordinates & 0xffff0000);
            cpu.wr32(get + 8, cpu.rd32(frame + 20) + cpu.r[6]);
            std::memcpy(cpu.host(get + 12), unit.matrix.data(), sizeof(unit.matrix));
            // All rows pop the same x87 lanes. Only the last row survives.
            const auto last = source + (outputs - 1) * 4;
            cpu.r[2] = cpu.rd32(last);
            for (unsigned i = 0; i < inputs; ++i)
                cpu.fpr[(cpu.ftop + 7 - i) & 7] = cpu.rdf32(last + 16 * (inputs - i));
            if (profile_end_ms) ++profile_texture_matrices;
        }
        cpu.wr32(get, cpu.r[5]);
        cpu.wr32(get + 4, transform != 0);
        unit.matrix_enabled = transform != 0;
        get += bytes;
        cpu.wr32(device_address, get);
        cpu.r[0] = transform ? device_address : get;
        cpu.r[7] = state + 128;
        cpu.wr32(frame + 16, cpu.r[7]);
        x86_compare_flags<4>(cpu, cpu.r[5] + 4, 0x40430);
        if (profile_end_ms) ++profile_texture_stages;
    }
    return 0x20f606;
}

uint32_t XboxGraphics::write_texture_states(Cpu& cpu)
{
    const auto sp = cpu.r[4], device_address = cpu.rd32(sp + 4);
    uint32_t mask = cpu.rd32(sp + 8);
#ifdef _MSC_VER
    const unsigned stages = __popcnt(mask & 15);
#else
    const unsigned stages = static_cast<unsigned>(__builtin_popcount(mask & 15));
#endif
    const uint64_t end = uint64_t(get) + stages * 20;
    if (device_address != 0x214f90 || !push_bytes || get != cpu.rd32(device_address) ||
        get < push_base || (get & 3) || fragmented_strip || end > uint64_t(push_base) + push_bytes ||
        (stages && end - 20 >= cpu.rd32(device_address + 4)))
    {
        x86_compare_flags<4>(cpu, sp, 24);
        cpu.r[4] -= 24;
        return 0x20eec3; // The SDK can reserve or wrap the ring before any stage.
    }

    // Preserve the SDK stack frame for its original epilogue and the caller.
    cpu.r[4] -= 24;
    cpu.push32(cpu.r[3]);
    cpu.push32(cpu.r[5]);
    cpu.push32(cpu.r[6]);
    cpu.push32(cpu.r[7]);
    const uint32_t frame = cpu.r[4];
    for (unsigned stage = 0; stage < 4; ++stage, mask >>= 1)
    {
        if (!(mask & 1)) continue;
        const uint32_t state = 0x214af4 + stage * 128;
        const uint32_t method = 0x1b14 + stage * 64;
        const uint32_t address = ((cpu.rd32(state + 4) << 8 | cpu.rd32(state)) << 8) |
            cpu.rd32(0x214e78 + 4 * cpu.rd16(state + 0x6c)) | cpu.rd32(state - 4);
        uint32_t control = cpu.rd32(state + 0x18) << 26 | cpu.rd32(state + 0x28) |
            cpu.rd32(state + 0x20) | 0x3ffc0;
        if (cpu.rd32(device_address + 0xf88 + stage * 4)) control |= 0x40000000;
        auto min_filter = cpu.rd32(state + 12), mag_filter = cpu.rd32(state + 8);
        uint32_t mode = 0x2000;
        if (min_filter > 3 || mag_filter > 3)
        {
            if (min_filter == 5 || mag_filter == 5) mode = 0x4000;
            mode |= 0x70000;
            min_filter = 2;
            mag_filter = 4;
        }
        else if (min_filter == 3 || mag_filter == 3)
        {
            const auto anisotropy = cpu.rd32(state + 0x1c);
            min_filter = mag_filter = anisotropy ? 2 : 1;
            if (anisotropy) control |= (anisotropy - 1) << 4;
        }
        cpu.wr32(device_address + 0x774 + stage * 4, control | 0x40000000);
        cpu.wr32(frame + 16, mode);
        cpu.wr32(frame + 32, cpu.rd32(state + 0x14));
        cpu.wr32(frame + 36, address);
        cpu.fpush(cpu.rdf32(frame + 32));
        cpu.st(0) = cpu.fround(cpu.st(0) + cpu.rdf32(device_address + 0x968));
        cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(0x2b27a0));
        cpu.st(0) = cpu.fround(cpu.st(0) + cpu.rdf32(0x29ac44));
        const float bias = float(cpu.st(0));
        cpu.fpop();
        cpu.wrf32(frame - 4, bias);
        cpu.wr32(frame - 8, 0x20efe6);
        const auto bias_bits = uint32_t(std::clamp(_mm_cvttss_si32(_mm_set_ss(bias)), -4096, 4095)) & 8191;
        const auto format = cpu.rd32(state + 0x2c) < 25 ? cpu.rd32(state + 0x24) : 0xc0000000u;
        const auto filter = bias_bits | cpu.rd32(0x213044 + 4 * (cpu.rd32(state + 16) + 3 * min_filter)) |
            (mag_filter << 24) | format | mode;
        const std::array<uint32_t, 5> packet{0x80000 + method - 12, address, control, 0x40000 + method, filter};
        std::memcpy(cpu.host(get), packet.data(), sizeof(packet));
        get += sizeof(packet);
        cpu.wr32(device_address, get);
        // No draw can observe the intermediate registers within this packet.
        texture_units[stage].address_mode = address;
        texture_units[stage].control = control;
        set_texture_register(cpu, method, filter);
        cpu.r[3] = device_address;
        cpu.r[5] = filter;
    }
    cpu.r[0] = 0;
    cpu.r[1] = device_address + 0x784;
    cpu.r[2] = mask;
    cpu.r[6] = 0x214cf4;
    cpu.r[7] = 0x41c14;
    cpu.wr32(frame + 20, cpu.r[7]);
    cpu.wr32(frame + 24, cpu.r[1]);
    cpu.wr32(frame + 28, 0);
    cpu.wr32(sp + 8, mask);
    x86_compare_flags<4>(cpu, 1, 1);
    if (profile_end_ms) profile_sampler_packets += stages;
    return 0x20f09b;
}

uint32_t XboxGraphics::set_material_blend(Cpu& cpu, std::ostream& log)
{
    const bool source = cpu.eip == 0x1720a0;
    const unsigned shift = source ? 7 : 11;
    const auto flags = cpu.rd8(0x628d19) ? cpu.rd32(0x628cfc) : cpu.rd32(cpu.r[4] + 4);
    const auto selector = (flags >> shift) & 15;
    const uint32_t cache = source ? 0x631be0 : 0x631be4;
    const auto previous = cpu.rd32(cache);
    cpu.r[0] = selector << shift;
    if (profile_end_ms) ++profile_material_blends;
    if (selector) cpu.push32(cpu.r[6]);

    if (selector > 5)
        x86_compare_flags<4>(cpu, cpu.r[0], 5u << shift);
    else
    {
        constexpr uint32_t factors[2][6] = {{0, 1, 0x302, 0x303, 0x300, 0x301},
                                             {0, 1, 0x302, 0x303, 0x306, 0x307}};
        const auto factor = factors[source][selector];
        if (selector) cpu.r[6] = factor;
        else cpu.r[0] = previous;
        x86_compare_flags<4>(cpu, previous, factor);
        if (previous != factor)
        {
            cpu.wr32(cache, factor);
            cpu.r[1] = source ? 0x40344 : 0x40348;
            cpu.r[2] = factor;
            const auto after_state = source ? (selector ? 0x172147u : 0x1720dbu)
                                            : (selector ? 0x172207u : 0x17219bu);
            cpu.push32(after_state);
            cpu.eip = 0x204200;
            if (profile_end_ms) ++profile_material_blend_writes;
            const auto next = set_simple_render_state(cpu, log);
            if (next != after_state) return next; // SDK ring pressure resumes at MakeSpace.
            cpu.wr32(source ? 0x214de8 : 0x214dec, factor);
        }
    }
    if (selector) cpu.r[6] = cpu.pop32();
    cpu.r[0] = (cpu.r[0] & 0xffffff00u) | 1;
    return cpu.pop32();
}

bool XboxGraphics::can_fast_simple_states(const Cpu& cpu, unsigned count) const
{
    const auto ring = cpu.rd32(0x214f90);
    const uint32_t bytes = count * 8u;
    return ring == get && push_bytes && ring >= push_base &&
           uint64_t(ring) + bytes <= uint64_t(push_base) + push_bytes &&
           ring + bytes < cpu.rd32(0x214f94) && !(ring & 3) && !fragmented_strip && !check_geometry;
}

bool XboxGraphics::try_simple_render_state(Cpu& cpu, uint32_t packet, uint32_t value)
{
    const auto ring = cpu.rd32(0x214f90);
    if (ring != get || !push_bytes || fragmented_strip || check_geometry ||
        (packet & ~0x1ffcu) != 0x40000)
        return false;
    return apply_render_state(cpu, packet & 0x1ffc, value);
}

bool XboxGraphics::try_color_write_mask(Cpu& cpu, uint32_t value)
{
    const auto ring = cpu.rd32(0x214f90);
    if (ring != get || !push_bytes || fragmented_strip || check_geometry)
        return false;
    blend.enable_color_write_mask = true;
    blend.color_write_mask = ((value >> 16) & 1) | ((value >> 7) & 2) |
                             ((value & 1) << 2) | ((value >> 21) & 8);
    return true;
}

uint32_t XboxGraphics::set_simple_render_state(Cpu& cpu, std::ostream& log)
{
    // D3DDevice_SetRenderState_Simple reserves one header and value.
    const auto ring = cpu.rd32(0x214f90), next = ring + 8;
    const auto limit = cpu.rd32(0x214f94);
    cpu.r[0] = next;
    x86_compare_flags<4>(cpu, next, limit);
    if (next >= limit) return 0x20421c; // SDK MakeSpace preserves ECX/EDX and retries.

    const auto packet = cpu.r[1], value = cpu.r[2];
    cpu.wr32(0x214f90, next);
    const auto caller = cpu.pop32();
    if (ring == get && push_bytes && ring >= push_base && uint64_t(ring) + 8 <= uint64_t(push_base) + push_bytes &&
        !(ring & 3) && !fragmented_strip && (packet & ~0x1ffcu) == 0x40000 &&
        apply_render_state(cpu, packet & 0x1ffc, value))
    {
        if (check_geometry)
        {
            cpu.wr32(ring, packet);
            cpu.wr32(ring + 4, value);
        }
        get = next;
        if (profile_end_ms)
        {
            ++profile_sdk_states;
            ++profile_state_callers[caller];
        }
        return caller;
    }
    cpu.wr32(ring, packet);
    cpu.wr32(ring + 4, value);
    consume_commands(cpu, log);
    return caller;
}

void XboxGraphics::process_commands(Cpu& cpu, std::ostream& log, uint32_t put)
{
    refresh_vertex_pages();
    uint64_t start_cycles = 0;
    if (profile_end_ms) query_thread_cycles(&start_cycles);
    if (put < push_base || put > push_base + push_bytes || (put & 3))
        throw std::runtime_error("Invalid Xbox GPU command cursor");
    while (get != put)
    {
        if (get >= push_base + push_bytes) cpu.stop(cpu.eip, "Xbox GPU command ring overrun");
        const auto packet = cpu.rd32(get);
        if (get > put && packet == ((push_base & 0x0fffffff) | 1))
        {
            get = push_base;
            continue;
        }
        const auto end = get > put ? push_base + push_bytes : put;
        const auto count = (packet >> 18) & 0x7ff;
        get += 4;
        const auto channel = (packet >> 13) & 7;
        // DrawIndexedVertices may emit an empty index packet at a segment
        // boundary. The header advances GET, with no method writes to issue.
        if ((packet & 0xa0030003) || count > (end - get) / 4)
        {
            log << "Xbox push header 0x" << std::hex << packet << " at 0x" << get - 4
                << ", producer 0x" << put << ", ring 0x" << push_base << std::dec << '\n' << std::flush;
            cpu.stop(cpu.eip, "Xbox GPU command header or length");
        }
        auto method = packet & 0x1ffc;
        if (profile_end_ms) ++profile_nv2a_methods[method];
        // Indexed strips emit one non-incrementing packet containing pairs of vertex indices.
        if (!channel && method == 0x1800 && (packet & 0x40000000))
        {
            if (!count) continue;
            if (profile_end_ms) profile_indexed_layouts[vertex_formats] += 2 * count;
            if (read_packed_strip(cpu, count, end)) continue;
            if (fragmented_strip) expand_packed_prefix();
            vertices.reserve(vertices.size() + 2 * count);
            // Other primitives and shaders still need expanded vertices. These
            // retail interleaved arrays share one DMA record per index and can
            // feed several texture coordinates from the same two floats.
            const bool normal = vertex_formats[0] == 0x1832;
            const unsigned stride = normal ? 24 : 28;
            const unsigned fields = (1u << 0) | (1u << 9) |
                (normal ? 1u << 2 : (1u << 3) | (1u << 4));
            const uint32_t base = vertex_offsets[0];
            bool interleaved = primitive && inline_data.empty() && base < (64u << 20) &&
                (active_vertex_slots & ~(7u << 10)) == fields &&
                (normal ? vertex_formats[2] == 0x1816 && vertex_offsets[2] == base + 12 :
                 vertex_formats[0] == 0x1c32 && vertex_formats[3] == 0x1c40 &&
                 vertex_formats[4] == 0x1c40 && vertex_offsets[3] == base + 12 && vertex_offsets[4] == base + 16);
            for (unsigned slot = 9; interleaved && slot <= 12; ++slot)
                if (active_vertex_slots & (1u << slot))
                    interleaved = vertex_formats[slot] == ((stride << 8) | 0x22) &&
                                  vertex_offsets[slot] == base + stride - 8;
            unsigned expanded = 0;
            const auto fetch = [&](uint32_t index) {
                const uint32_t address = base + index * stride;
                const unsigned offset = address & 4095;
                if (!interleaved || offset + stride > 4096 || address + stride > (64u << 20))
                {
                    fetch_array_vertex(cpu, index);
                    return;
                }
                const auto page_base = address & ~4095u;
                const auto* record = vertex_page(cpu, page_base) + offset;
                read_attribute(vertex_attributes[0], 0x32, record, 12);
                if (normal) read_attribute(vertex_attributes[2], 0x16, record + 12, 4);
                else
                {
                    read_attribute(vertex_attributes[3], 0x40, record + 12, 4);
                    read_attribute(vertex_attributes[4], 0x40, record + 16, 4);
                }
                read_attribute(vertex_attributes[9], 0x22, record + stride - 8, 8);
                for (unsigned slot = 10; slot <= 12; ++slot)
                    if (active_vertex_slots & (1u << slot)) vertex_attributes[slot] = vertex_attributes[9];
                vertices.push_back(vertex_attributes);
                ++expanded;
            };
            const auto first_vertex = vertices.size();
            const auto packet_start = get;
            const auto initial_latches = vertex_attributes;
            for (uint32_t i = 0; i < count; ++i, get += 4)
            {
                const auto pair = cpu.rd32(get);
                fetch(pair & 0xffff);
                fetch(pair >> 16);
            }
            if (profile_end_ms && expanded)
            {
                profile_interleaved_vertices += expanded;
                profile_expanded_states[{primitive, transform_mode, shader_stages, unsigned(first_vertex != 0)}] += expanded;
            }
            if (check_geometry && expanded)
            {
                vertex_attributes = initial_latches;
                for (uint32_t i = 0; i < 2 * count; ++i)
                {
                    fetch_array_vertex<true>(cpu, cpu.rd16(packet_start + 2 * i));
                    if (std::memcmp(&vertices[first_vertex + i], &vertices.back(), sizeof(Vertex)))
                        cpu.stop(cpu.eip, "Xbox interleaved vertex differs from per-array fetch");
                    vertices.pop_back();
                }
            }
            continue;
        }
        if (fragmented_strip && !(packet == 0x417fc && !cpu.rd32(get)))
            expand_packed_prefix();
        // Fast paths for the highest-frequency NV2A packets during race rendering:
        // transform uploads (0xb00..0xbfc), load indices (0x1ea4/0x1e9c), viewport/depth clip,
        // sample mask, and fog enable account for >80% of all push-buffer packets.
        if (!channel)
        {
            if (packet == 0x41ea4)
            {
                constant_load = cpu.rd32(get);
                get += 4;
                continue;
            }
            if (packet == 0x41e9c)
            {
                program_load = cpu.rd32(get);
                get += 4;
                continue;
            }
            if (!(packet & 0x40000000) && method >= 0xb00 && method < 0xc00 &&
                !(method & 15) && count && !(count & 3) && count <= (0x80 - (method & 0x7f)) / 4)
            {
                const bool instruction = method < 0xb80;
                auto& index = instruction ? program_load : constant_load;
                const auto rows = count / 4;
                const auto capacity = instruction ? vertex_program.size() : vertex_constants.size();
                if (index <= capacity - rows)
                {
                    auto* destination = instruction ? vertex_program.data() : vertex_constants.data();
                    std::memcpy(destination + index, cpu.host(get), count * sizeof(uint32_t));
                    if (profile_end_ms) profile_transform_upload_rows += rows;
                    index += rows;
                    get += count * sizeof(uint32_t);
                    continue;
                }
            }
            if (packet == 0x100a20 || packet == 0x100af0)
            {
                auto& vector = packet == 0x100a20 ? viewport_offset : viewport_scale;
                auto& constant = vertex_constants[packet == 0x100a20 ? 59 : 58];
                std::memcpy(vector.data(), cpu.host(get), 16);
                std::memcpy(constant.data(), vector.data(), 16);
                get += 16;
                continue;
            }
            if (packet == 0x80394 && logged_viewport)
            {
                std::memcpy(depth_clip.data(), cpu.host(get), 8);
                get += 8;
                continue;
            }
            if (packet == 0x41d7c)
            {
                const auto value = cpu.rd32(get);
                if (value & 0xffff) cpu.stop(cpu.eip, "Xbox multisampling or sample alpha");
                sample_mask = value >> 16;
                get += 4;
                continue;
            }
            if (packet == 0x402a4)
            {
                fog_enabled = cpu.rd32(get) != 0;
                get += 4;
                continue;
            }
        }
        if (packet == 0x40100 && end - (get - 4) >= 192 && cpu.rd32(get + 4) == 0x4020c)
        {
            const auto ring = get - 4;
            const auto pitch = cpu.rd32(ring + 12), color = cpu.rd32(ring + 44), depth = cpu.rd32(ring + 76);
            const auto words = surface_binding(pitch, color, depth);
            if (!std::memcmp(cpu.host(ring), words.data(), sizeof(words)) &&
                !std::memcmp(cpu.host(ring + sizeof(words)), words.data(), sizeof(words)))
            {
                color_pitch = pitch & 0xffff;
                depth_pitch = pitch >> 16;
                const bool open_pass = profile_end_ms && mesh_pass && !mirror_active && !limit_hud && !swizzled_color_descriptor;
                const auto previous_color = color_target, previous_depth = depth_target;
                order_gpu_work();
                bind_surface(cpu, color, false, log);
                order_gpu_work();
                bind_surface(cpu, depth, true, log);
                order_gpu_work();
                // The second sequence binds the same attachments. There are
                // no draws or copies between it and the first sequence.
                get = ring + 2 * sizeof(words);
                if (profile_end_ms)
                {
                    ++profile_surface_bindings;
                    if (open_pass)
                    {
                        ++profile_surface_open_passes;
                        if (color_target == previous_color && depth_target == previous_depth) ++profile_surface_same_targets;
                    }
                    profile_idle_methods += 3;
                }
                continue;
            }
        }
        // The SDK publishes these color-material methods together. Bind the
        // complete front-face state before the next draw consumes its uniforms.
        if (packet == 0x40294 && end - get >= 68 &&
            cpu.rd32(get + 4) == 0x40314 && cpu.rd32(get + 12) == 0x403b8 &&
            cpu.rd32(get + 20) == 0x40298 && cpu.rd32(get + 28) == 0xc0a10 &&
            cpu.rd32(get + 44) == 0xc03a8 && cpu.rd32(get + 60) == 0x403b4)
        {
            light_control = cpu.rd32(get);
            lighting = cpu.rd32(get + 8) != 0;
            specular = cpu.rd32(get + 16) != 0;
            color_material = cpu.rd32(get + 24);
            std::memcpy(scene_ambient.data(), cpu.host(get + 32), 3 * sizeof(float));
            std::memcpy(material_emission_alpha.data(), cpu.host(get + 48), 3 * sizeof(float));
            material_emission_alpha[3] = cpu.rdf32(get + 64);
            get += 68;
            if (profile_end_ms) ++profile_front_material_packets;
            continue;
        }
        if (packet == 0x40314 && end - get >= 20 &&
            cpu.rd32(get + 4) == 0x403b8 && cpu.rd32(get + 12) == 0x40294)
        {
            lighting = cpu.rd32(get) != 0;
            specular = cpu.rd32(get + 8) != 0;
            light_control = cpu.rd32(get + 16);
            get += 20;
            continue;
        }
        // The SDK emits the six front specular coefficients together at 0x20f900.
        if (packet == 0x1809e0)
        {
            std::memcpy(specular_parameters.data(), cpu.host(get), sizeof(specular_parameters));
            get += sizeof(specular_parameters);
            continue;
        }
        // An incrementing light packet can cover adjacent fields within one NV097 light.
        if (!channel && !(packet & 0x40000000) && method >= 0x1000 && method < 0x1400)
        {
            const auto bank = (method - 0x1000) / 0x80;
            auto& light = light_parameters[bank];
            const auto field = (method & 0x7f) / 4;
            if (field < light.size() && count <= light.size() - field)
            {
                const auto* payload = cpu.host(get);
                const auto bytes = count * sizeof(float);
                if (!shader_lights_dirty && ((light_mask >> (2 * bank)) & 3))
                    shader_lights_dirty = std::memcmp(light.data() + field, payload, bytes) != 0;
                std::memcpy(light.data() + field, payload, bytes);
                get += count * sizeof(float);
                continue;
            }
        }
        // The viewport setter publishes its surface clip and inclusive window
        // bounds together. Apply the complete packet to native draw state.
        if (packet == 0x80200 && end - get >= 32 && cpu.rd32(get + 8) == 0x402b4 &&
            !cpu.rd32(get + 12) && cpu.rd32(get + 16) == 0x402c0 && cpu.rd32(get + 24) == 0x402e0)
        {
            const auto horizontal = cpu.rd32(get), vertical = cpu.rd32(get + 4);
            const auto window_x = cpu.rd32(get + 20), window_y = cpu.rd32(get + 28);
            surface_clip = {int(horizontal & 0xffff), int(vertical & 0xffff), int(horizontal >> 16), int(vertical >> 16)};
            window_clip.x = window_x & 0xffff;
            window_clip.y = window_y & 0xffff;
            window_clip.w = int(window_x >> 16) - window_clip.x + 1;
            window_clip.h = int(window_y >> 16) - window_clip.y + 1;
            viewport_start = get - 4;
            get += 32;
            continue;
        }
        // The SDK writes one transposed matrix as sixteen consecutive NV097 methods.
        if ((packet & ~0x1ffcu) == (16u << 18) && !(method & 63) &&
            method >= 0x440 && method < 0x7c0)
        {
            auto& matrix = method == 0x440 ? projection_matrix :
                           method < 0x580 ? model_view[(method - 0x480) / 64] :
                           method < 0x680 ? inverse_model_view[(method - 0x580) / 64] :
                           method == 0x680 ? composite_matrix : texture_units[(method - 0x6c0) / 64].matrix;
            std::memcpy(matrix.data(), cpu.host(get), sizeof(matrix));
            get += sizeof(matrix);
            if (profile_end_ms) ++profile_matrix_uploads;
            continue;
        }
        for (uint32_t i = 0; i < count; ++i, get += 4)
        {
            const auto value = cpu.rd32(get);
            const int low = value & 0xffff, high = value >> 16;
            if (channel)
            {
                // 0x20a270 binds NV044 to subchannel 5. SetFence writes the
                // packed DMA position and fence tag to pattern color zero.
                if (channel != 5 || method != 0x310) cpu.stop(cpu.eip, "Xbox GPU subchannel method");
                pattern_color = value;
            }
            else if (method >= 0x1b00 && method < 0x1c00)
                set_texture_register(cpu, method, value);
            else if (method >= 0x9c0 && method < 0x9cc)
                fog_parameters[(method - 0x9c0) / 4] = cpu.rdf32(get);
            else if (method >= 0x9d0 && method < 0x9e0)
                fog_plane[(method - 0x9d0) / 4] = cpu.rdf32(get);
            else if (method >= 0x9e0 && method < 0x9f8)
                specular_parameters[(method - 0x9e0) / 4] = cpu.rdf32(get);
            else if (method >= 0x3a8 && method <= 0x3b4)
                material_emission_alpha[(method - 0x3a8) / 4] = cpu.rdf32(get);
            else if (method >= 0xa10 && method < 0xa1c)
                scene_ambient[(method - 0xa10) / 4] = cpu.rdf32(get);
            else if (method >= 0xa30 && method < 0xa50)
                point_parameters[(method - 0xa30) / 4] = cpu.rdf32(get);
            else if (method >= 0xa50 && method < 0xa60)
                eye_position[(method - 0xa50) / 4] = cpu.rdf32(get);
            else if (method >= 0x1000 && method < 0x1400 && (method & 0x7f) <= 0x70)
            {
                // NV097 front-light banks run from ambient RGB through local attenuation XYZ.
                const auto bank = (method - 0x1000) / 0x80;
                auto& field = light_parameters[bank][(method & 0x7f) / 4];
                if (!shader_lights_dirty && ((light_mask >> (2 * bank)) & 3))
                    shader_lights_dirty = std::memcmp(&field, &value, sizeof(value)) != 0;
                std::memcpy(&field, &value, sizeof(value));
            }
            else if (method >= 0xb00 && method < 0xc00)
            {
                const bool instruction = method < 0xb80;
                auto& index = instruction ? program_load : constant_load;
                if (index >= (instruction ? vertex_program.size() : vertex_constants.size()))
                    cpu.stop(cpu.eip, "Xbox transform memory overflow");
                const unsigned component = (method >> 2) & 3;
                auto& row = instruction ? vertex_program[index] : vertex_constants[index];
                row[component] = value;
                if (component == 3) ++index;
            }
            else if (method >= 0x1720 && method < 0x1760)
                vertex_offsets[(method - 0x1720) / 4] = value;
            else if (method >= 0x1760 && method < 0x17a0)
            {
                const unsigned slot = (method - 0x1760) / 4;
                set_vertex_format(slot, value);
            }
            else if (method >= 0x1940 && method < 0x1980)
            {
                const auto slot = (method - 0x1940) / 4;
                for (unsigned component = 0; component < 4; ++component)
                    vertex_attributes[slot][component] = ((value >> (component * 8)) & 255) / 255.0f;
                if (!slot && primitive) vertices.push_back(vertex_attributes);
            }
            else if (method >= 0x1a00 && method < 0x1b00)
            {
                const auto slot = (method - 0x1a00) / 16, component = (method >> 2) & 3;
                vertex_attributes[slot][component] = cpu.rdf32(get);
                if (!slot && component == 3 && primitive) vertices.push_back(vertex_attributes);
            }
            else if (method >= 0x1880 && method < 0x1900)
            {
                const auto slot = (method - 0x1880) / 8, component = (method >> 2) & 1;
                auto& attr = vertex_attributes[slot];
                attr[component] = cpu.rdf32(get);
                attr[2] = 0;
                attr[3] = 1;
                if (!slot && component && primitive) vertices.push_back(vertex_attributes);
            }
            else if (method >= 0x3c0 && method < 0x400)
            {
                // NV097_SET_TEXGEN_{S,T,R,Q} for the four texture units.
                texture_units[(method - 0x3c0) / 16].texgen[(method & 15) / 4] = value;
            }
            else if (method >= 0x420 && method < 0x430)
                texture_units[(method - 0x420) / 4].matrix_enabled = value != 0;
            else if (method >= 0x440 && method < 0x480)
                projection_matrix[(method - 0x440) / 4] = cpu.rdf32(get);
            else if (method >= 0x480 && method < 0x580)
                model_view[(method - 0x480) / 0x40][((method - 0x480) & 0x3f) / 4] = cpu.rdf32(get);
            else if (method >= 0x580 && method < 0x680)
                inverse_model_view[(method - 0x580) / 0x40][((method - 0x580) & 0x3f) / 4] = cpu.rdf32(get);
            else if (method >= 0x680 && method < 0x6c0)
                composite_matrix[(method - 0x680) / 4] = cpu.rdf32(get);
            else if (method >= 0x6c0 && method < 0x7c0)
                texture_units[(method - 0x6c0) / 0x40].matrix[((method - 0x6c0) & 0x3f) / 4] = cpu.rdf32(get);
            else switch (method)
            {
            case 0x37c: // NV097_SET_SHADE_MODE. The SDL shaders interpolate vertex colors.
                if (value != 0x1d01) cpu.stop(cpu.eip, "Xbox flat shading");
                break;
            case 0x1518: case 0x151c: case 0x1520: case 0x1524:
                vertex_attributes[0][(method - 0x1518) / 4] = cpu.rdf32(get);
                if (method == 0x1524 && primitive) vertices.push_back(vertex_attributes);
                break;
            case 0x1590: case 0x1594:
                vertex_attributes[9][(method - 0x1590) / 4] = cpu.rdf32(get);
                vertex_attributes[9][2] = 0;
                vertex_attributes[9][3] = 1;
                break;
            case 0x1e20: case 0x1e24: final_factors[(method - 0x1e20) / 4] = value; break;
            case 0x1e60:
                if ((value & 0xff) > combiners.size()) cpu.stop(cpu.eip, "Xbox combiner stage count");
                set_combiner_word(combiner_control, value);
                break;
            case 0x17c8: // CLEAR_REPORT_VALUE (ZPASS_PIXEL_CNT)
                if (value != 1) cpu.stop(cpu.eip, "Xbox GPU report counter type");
                if (active_query) end_mesh_pass();
                for (auto* query : visibility_queries) SDL_ReleaseGPUTransferBuffer(device, query);
                visibility_queries.clear();
                visibility_bounds = {};
                ++visibility_epoch;
                visibility_draws = 0;
                break;
            case 0x17cc: // SET_ZPASS_PIXEL_COUNT_ENABLE
                if (value > 1) cpu.stop(cpu.eip, "Xbox GPU visibility enable");
                count_visibility = value != 0;
                break;
            case 0x17d0: // GET_REPORT
            {
                if ((value >> 24) != 1 || (value & 15)) cpu.stop(cpu.eip, "Xbox GPU report type or alignment");
                const auto address = guest_memory->dma_address(cpu, value & 0xffffff, 16);
                finish_visibility(cpu, log, address);
                break;
            }
            case 0x17f8:
                if (value) cpu.stop(cpu.eip, "Xbox shader clip-plane mode");
                break;
            case 0x9cc:
                if (value > 1) cpu.stop(cpu.eip, "Xbox texture coordinate viewer");
                infinite_texgen_viewer = value != 0;
                break;
            case 0x181c: case 0x1820: case 0x1824:
                eye_vector[(method - 0x181c) / 4] = cpu.rdf32(get);
                break;
            case 0x17fc:
            {
                if (value)
                {
                    if (primitive || !value || value > 10) cpu.stop(cpu.eip, "Xbox primitive topology or nested Begin");
                    primitive = value;
                    vertices.clear();
                    break;
                }
                if (profile_end_ms) ++profile_draw_producers[cpu.eip];
                finish_primitive(cpu, log);
                break;
            }
            case 0x288: final_abcd = value; break;
            case 0x29c: fog_mode = value; break;
            case 0x2a0: fog_coordinate = value; break;
            case 0x2a4: fog_enabled = value != 0; break;
            case 0x2a8: fog_color = value; break; // NV097_SET_FOG_COLOR, RGBA with red in bits 0..7.
            case 0x314: lighting = value != 0; break;
            case 0x3b8: specular = value != 0; break;
            case 0x3bc:
                shader_lights_dirty |= light_mask != value;
                light_mask = value;
                break;
            case 0x294: light_control = value; break;
            case 0x298: color_material = value; break;
            case 0x28c: final_efg = value; break;
            case 0x1e70: set_combiner_word(shader_stages, value); break;
            case 0x1e74: dot_mapping = value; break;
            case 0x1e78: shader_inputs = value; break;
            case 0x1d98: clear_rect.x = low; clear_rect.w = high - low + 1; break;
            case 0x1e94: transform_mode = value; break;
            case 0x1e98: context_write = value != 0; break;
            case 0x1e9c: program_load = value; break;
            case 0x1ea0:
                if (value >= vertex_program.size()) cpu.stop(cpu.eip, "Xbox transform program start");
                program_start = value;
                break;
            case 0x1ea4: constant_load = value; break;
            case 0x1d9c: clear_rect.y = low; clear_rect.h = high - low + 1; break;
            case 0x1d8c: clear_zstencil = value; break;
            case 0x1d90: clear_color = value; break;
            case 0x1d94: clear_surface(cpu, value, log); break;
            case 0x1800:
                fetch_array_vertex(cpu, value & 0xffff);
                fetch_array_vertex(cpu, value >> 16);
                break;
            case 0x1808: fetch_array_vertex(cpu, value); break;
            case 0x1810:
                for (uint32_t j = 0; j <= (value >> 24); ++j)
                    fetch_array_vertex(cpu, (value & 0xffffff) + j);
                break;
            case 0x1818:
                if (!primitive) cpu.stop(cpu.eip, "Xbox inline data outside Begin");
                inline_data.push_back(value);
                break;
            case 0x100: // Flip software method emitted by 0x2098e0 (bits 5..6: vblank interval, bit 8: OR_IMMEDIATE).
                if (value && (value & 31) == 1)
                {
                    const unsigned vblank_interval = (value >> 5) & 3u;
                    present(cpu, (value >> 5) & ~15u, log);
                    if (vblank_interval && !interp.photo_active) pending_flip_interval = vblank_interval;
                }
                else if (value) cpu.stop(cpu.eip, "Xbox GPU software trap");
                break;
            case 0x120: flip_read = value & 7; break;
            case 0x124: flip_write = value & 7; break;
            case 0x128: // SET_FLIP_MODULO after reset establishes the active surface ring.
                if (!value || value > display_textures.size() || flip_read >= value || flip_write >= value)
                    cpu.stop(cpu.eip, "Xbox GPU flip ring dimensions");
                flip_modulo = value;
                break;
            case 0x12c: // FLIP_INCREMENT_WRITE after the scanout request.
                if (value || !flip_pending) cpu.stop(cpu.eip, "Xbox GPU flip without scanout");
                flip_write = (flip_write + 1) % flip_modulo;
                flip_pending = false;
                break;
            case 0x130: // FLIP_STALL: present completes synchronously on the video thread.
                if (value || flip_pending || flip_read == flip_write) cpu.stop(cpu.eip, "Xbox GPU flip stall");
                break;
            case 0x110: order_gpu_work(); break;
            case 0x200:
                surface_clip.x = low;
                surface_clip.w = high;
                viewport_start = get - 4;
                break;
            case 0x204: surface_clip.y = low; surface_clip.h = high; break;
            case 0x208: // The SDK uses pitched and swizzled views of the same preview face.
                if (!color_target || !(color_format == SDL_GPU_TEXTUREFORMAT_B5G6R5_UNORM ?
                    ((!depth_target || ((value >> 4) & 15) == (depth_format == SDL_GPU_TEXTUREFORMAT_D16_UNORM ? 1u : 2u)) &&
                     ((value & ~0x30u) == (color_shape | 0x103) || (value & ~0x30u) == (color_shape | 0x203))) :
                    (value == 0x128 || value == 0x124)))
                    cpu.stop(cpu.eip, ("Xbox GPU render-target format " + std::to_string(value)).c_str());
                zero_target_alpha = value == 0x124;
                break;
            case 0x20c: color_pitch = low; depth_pitch = high; break;
            case 0x210: case 0x214: bind_surface(cpu, value, method == 0x214, log); break;
            case 0x290: // NV097_SET_CONTROL0
                if (value & ~0x110001u) cpu.stop(cpu.eip, "Xbox floating depth or pixel conversion mode");
                depth_stencil.write_mask = (value & 1) ? 0xff : 0;
                perspective_depth = (value & 0x10000) != 0;
                perspective_texture = (value & 0x100000) != 0;
                break;
            case 0x1d6c: semaphore_offset = value; break;
            case 0x1d70: release_gpu_semaphore(cpu, value); break;
            case 0x1d84: // 0x205530 selects the optional Xbox depth/stencil culling accelerators.
                if (value) cpu.stop(cpu.eip, "Xbox occlusion or stencil culling");
                break;
            case 0x30c: depth_stencil.enable_depth_test = value != 0; break;
            case 0x32c: depth_stencil.enable_stencil_test = value != 0; break;
            case 0x380: line_width = (value & 0x1ff) / 8.0f; break;
            case 0x384: rasterizer.depth_bias_slope_factor = cpu.rdf32(get); break;
            case 0x388: rasterizer.depth_bias_constant_factor = cpu.rdf32(get); break;
            case 0x338: rasterizer.enable_depth_bias = value != 0; break;
            case 0x330: case 0x334:
                // Point and line offset enables do not affect solid triangles.
                // Their primitive and polygon modes stop at dispatch.
                break;
            case 0x38c: case 0x390:
                if (value != 0x1b02) cpu.stop(cpu.eip, "Xbox non-solid polygon fill");
                break;
            case 0x1d7c:
                if (value & 0xffff) cpu.stop(cpu.eip, "Xbox multisampling or sample alpha");
                sample_mask = static_cast<uint16_t>(high);
                break;
            case 0x2b4:
                if (value) cpu.stop(cpu.eip, "Xbox exclusive clip regions");
                break;
            case 0x2c0: window_clip.x = low; window_clip.w = high - low + 1; break;
            case 0x2e0: window_clip.y = low; window_clip.h = high - low + 1; break;
            case 0xa20: case 0xa24: case 0xa28: case 0xa2c:
                vertex_constants[59][(method - 0xa20) / 4] = value;
                viewport_offset[(method - 0xa20) / 4] = cpu.rdf32(get);
                break;
            case 0xaf0: case 0xaf4: case 0xaf8: case 0xafc:
                vertex_constants[58][(method - 0xaf0) / 4] = value;
                viewport_scale[(method - 0xaf0) / 4] = cpu.rdf32(get);
                break;
            case 0x394: case 0x398:
                depth_clip[(method - 0x394) / 4] = cpu.rdf32(get);
                if (method == 0x398 && viewport_start && !logged_viewport)
                {
                    log << "Xbox GPU viewport clip " << surface_clip.w << "x" << surface_clip.h
                        << " at " << surface_clip.x << "," << surface_clip.y
                        << ", depth mode " << cpu.rd32(0x214f2c) << ".\n";
                    log << "Initial Xbox GPU commands SHA-256 "
                        << sha256({cpu.host(viewport_start), cpu.host(get + 4)}) << "\n" << std::flush;
                    logged_viewport = true;
                }
                break;
            default:
                if (method >= 0x260 && method < 0x280) { set_combiner_word(combiners[(method - 0x260) / 4].alpha_inputs, value); break; }
                if (method >= 0xa60 && method < 0xa80) { set_combiner_word(combiners[(method - 0xa60) / 4].factor0, value); break; }
                if (method >= 0xa80 && method < 0xaa0) { combiners[(method - 0xa80) / 4].factor1 = value; break; }
                if (method >= 0xaa0 && method < 0xac0) { set_combiner_word(combiners[(method - 0xaa0) / 4].alpha_outputs, value); break; }
                if (method >= 0xac0 && method < 0xae0) { set_combiner_word(combiners[(method - 0xac0) / 4].rgb_inputs, value); break; }
                if (method >= 0x1e40 && method < 0x1e60) { set_combiner_word(combiners[(method - 0x1e40) / 4].rgb_outputs, value); break; }
                if (apply_render_state(cpu, method, value)) break;
                std::ostringstream msg;
                msg << "Xbox GPU method 0x" << std::hex << method << " value 0x" << value;
                cpu.stop(cpu.eip, msg.str().c_str());
            }
            if (!(packet & 0x40000000)) method += 4;
        }
    }
    if (profile_end_ms && start_cycles)
    {
        uint64_t end_cycles;
        if (!query_thread_cycles(&end_cycles))
            throw std::runtime_error("Cannot measure Xbox graphics submission cycles");
        profile_command_cycles += end_cycles - start_cycles;
        if (SDL_GetTicks() >= profile_end_ms)
        {
            log << "Native GPU command processing used "
                << 100.0 * profile_command_cycles / (end_cycles - profile_start_cycles)
                << "% of game-thread CPU cycles over 10 seconds after GO.\n" << std::flush;
            log << "SDL submitted " << profile_sdk_fences << " SDK fences directly.\n";
            log << "SDL applied " << profile_sdk_texture_binds << " SDK texture bindings directly.\n";
            log << "Native indexed draws reused " << profile_clean_draws << " clean vertex states and reserved "
                << profile_direct_reservations << " ring spans directly.\n";
            const auto root_reuses = SDL_GetNumberProperty(SDL_GetGPUDeviceProperties(device), "sgt.d3d12.root_signature_reuses", -1);
            if (root_reuses >= 0)
                log << "D3D12 retained root bindings on " << root_reuses - profile_root_reuses_start << " pipeline changes.\n";
            log << "SDL reused " << profile_texture_lookup_hits << " guest texture descriptor lookups.\n";
            const auto shared_signals = SDL_GetNumberProperty(SDL_GetGPUDeviceProperties(device), "sgt.d3d12.shared_list_signals", -1);
            if (shared_signals >= 0)
                log << "D3D12 avoided " << shared_signals - profile_shared_signals_start << " individual unfenced list signals.\n";
            const auto skipped_polls = SDL_GetNumberProperty(SDL_GetGPUDeviceProperties(device), "sgt.d3d12.skipped_fence_polls", -1);
            if (skipped_polls >= 0)
                log << "D3D12 skipped " << skipped_polls - profile_skipped_fence_polls_start << " later queue fence polls.\n";
            Uint64 stages[14]{};
            profile_submission(device, stages);
            if (stages[3])
                log << "DirectX fenced queue elapsed ms: timestamps/transitions " << stages[0] / 1e6 << ", close " << stages[1] / 1e6
                    << ", handle " << stages[2] / 1e6 << ", execute " << stages[3] / 1e6 << ", signal " << stages[4] / 1e6
                    << ", publication/present " << stages[5] / 1e6 << ", retirement " << stages[6] / 1e6
                    << ", pending destroys " << stages[7] / 1e6 << ".\n";
            if (stages[9])
                log << "DirectX GPU list elapsed ms by submission: other " << stages[8] / 1e6
                    << ", semaphore " << stages[9] / 1e6 << ", surface readback " << stages[10] / 1e6
                    << ", visibility " << stages[11] / 1e6 << ", target readback " << stages[12] / 1e6
                    << ", frame end " << stages[13] / 1e6 << ".\n";
            log << "DirectX hardware occlusion supplied " << profile_hardware_reports << " visibility results.\n";
            log << "Fenced submission elapsed ms: render pass " << profile_fences.pass_ns / 1e6
                << ", uploads " << profile_fences.upload_ns / 1e6 << ", queue submission " << profile_fences.submit_ns / 1e6
                << ", standalone signals " << profile_fences.signal_ns / 1e6 << ".\n";
            log << "Guest completion loads " << profile_fences.reads << ", nonempty retirement polls " << profile_fences.polls
                << ", polls ending on an incomplete fence " << profile_fences.not_ready << ", tags retired " << profile_fences.retired
                << ", peak outstanding tags " << profile_fences.max_pending << ".\n";
            log << "Race GPU synchronization: " << profile_idle_methods << " idle methods (" << profile_idle_ns / 1e6
                << " ms), " << profile_fence_reads << " completion waits (" << profile_fence_wait_ns / 1e6
                << " ms), " << profile_semaphores << " semaphore releases (" << profile_semaphore_ns / 1e6
                << " ms), " << profile_host_idle << " host idle calls, " << profile_kicks << " kick-offs.\n";
            log << "Native render-target binding entered " << profile_surface_resources << " resource transitions; native depth setup " << profile_surface_depth
                << ", packet publications " << profile_surface_publications << ", multisample setups " << profile_multisample_targets
                << ", viewport setups " << profile_target_viewports << ".\n";
            log << "SDL applied " << profile_surface_bindings << " render-target switches, with " << profile_surface_readbacks << " swizzled surface readbacks (" << profile_surface_readback_ns / 1e6 << " ms elapsed).\n";
            log << "Surface binding closed " << profile_surface_open_passes << " ordinary render passes, including "
                << profile_surface_same_targets << " with unchanged attachments.\n";
            if (compare_vertex_dma)
                for (size_t i = 0; i < profile_packed_cost.size(); ++i)
                {
                    const auto& cost = profile_packed_cost[i];
                    log << (i ? "Direct" : "Snapshot") << " packed SDK path used " << cost.cycles
                        << " thread cycles for " << cost.draws << " draws and " << cost.records << " records.\n";
                }
            log << "Native texture write tracking reused " << profile_watched_images << " images covering " << profile_watched_bytes << " bytes.\n";
            log << "SDL consumed " << profile_direct_vertex_bytes << " packed vertex bytes directly from complete SDK draws.\n";
            if (profile_frames)
                log << "Race graphics averaged " << double(profile_completed_draws) / profile_frames
                    << " Xbox draws per game frame over " << profile_frames << " complete frames.\n";
            log << "Race graphics submitted " << profile_vertices << " vertices in " << profile_draws
                << " Xbox draws total over the 10-second sample (" << profile_color_vertices << " direct packed color vertices, " << profile_normal_vertices << " direct packed normal vertices, " << profile_interleaved_vertices << " interleaved expanded vertices) and " << profile_uploads << " mesh uploads (" << profile_vertex_bytes / 1048576.0 << " MiB). " << profile_rendered_cubes << " rendered cube bindings reused their face targets. Texture validation compared " << profile_comparisons << " resident images ("
                << profile_equal_bytes / 1048576.0 << " MiB identical) in " << profile_compare_ns / 1e6
                << " ms elapsed over the sampling window.\n" << std::flush;
            log << "SDL submitted " << profile_sdk_draws << " indexed draws directly from the Xbox SDK arguments ("
                << profile_sdk_expanded << " expanded, " << profile_sdk_long << " segmented).\n";
            log << "SDL submitted " << profile_sdk_arrays << " sequential and " << profile_sdk_user << " user-memory draws.\n";
            log << "SDL staged " << profile_texture_uploads << " guest texture uploads with " << profile_texture_buffer_creates << " transfer buffer creations.\n";
            log << "SDL copied " << profile_transform_upload_rows << " complete transform program and constant rows.\n";
            log << "SDL consumed " << profile_matrix_uploads << " complete GPU matrix packets.\n";
            log << "Native SDK checked dirty light banks " << profile_light_bank_scans << " times.\n";
            log << "Native light control handled " << profile_light_control_entries << " entries and requested "
                << profile_color_material_requests << " color-material selections.\n";
            log << "SDL bound " << profile_front_material_packets << " complete front-face material packets.\n";
            log << "Native specular parameters emitted " << profile_specular_packets[0] << " front and "
                << profile_specular_packets[1] << " back packets.\n";
            log << "Native light-bank updates called the color writer directly " << profile_light_color_calls << " times.\n";
            log << "Uniform changes alone ended " << profile_uniform_group_breaks << " native draw groups.\n";
            log << "Render pass ends flushed " << profile_group_pass_ends << " pending draw groups.\n";
            log << "Render pass end reasons (rt/depth, baseline, hud, feedback, submit, draw_cmd, vis, other):";
            for (auto c : profile_pass_end_reasons) log << ' ' << c;
            log << ".\n";
            log << "Pipeline break bits (mask, strip, shader, zero_a, blend, dtest, dwrite, cull, bias, packed, track, table):";
            for (auto c : profile_pipeline_break_bits) log << ' ' << c;
            log << ".\n";
            log << "Feedback snapshots: " << profile_feedback_copies << " copied, " << profile_feedback_reuses << " reused.\n";
            if (!profile_nontable_shaders.empty())
            {
                log << "Non-table draws by shader:";
                for (const auto& [name, cnt] : profile_nontable_shaders)
                    log << ' ' << name << '=' << cnt;
                log << ".\n";
            }
            log << "SDL submitted " << profile_multitexture_draws << " draws in " << profile_multitexture_groups
                << " groups containing multiple texture/sampler pairs.\n";
            for (unsigned mask = 0; mask < profile_sampler_group_changes.size(); ++mask)
                if (profile_sampler_group_changes[mask])
                    log << "Sampler-only group break (" << profile_sampler_group_changes[mask] << " groups):"
                        << (mask & 1 ? " texture" : "") << (mask & 2 ? " sampler" : "") << (mask & 4 ? " slot count" : "") << ".\n";
            constexpr const char* change_names[] = {"vertex buffer", "pipeline", "samplers", "blend constant",
                "viewport/scissor", "vertex uniforms", "fragment uniforms", "index binding"};
            for (unsigned mask = 1; mask < profile_group_state_changes.size(); ++mask)
            {
                if (!profile_group_state_changes[mask]) continue;
                log << "Draw group state change (" << profile_group_state_changes[mask] << " groups):";
                for (unsigned bit = 0; bit < std::size(change_names); ++bit)
                    if (mask & (1u << bit)) log << ' ' << change_names[bit];
                log << ".\n";
            }
            for (size_t fenced = 0; fenced < profile_submission_sizes.size(); ++fenced)
            {
                log << (fenced ? "Fenced" : "Unfenced") << " SDL submissions by draw count (0, 1-4, 5-16, 17-limit, limit):";
                for (auto n : profile_submission_sizes[fenced]) log << ' ' << n;
                log << '\n';
            }
            log << "Native lighting material reused " << profile_lit_material_hits << " draws and resolved "
                << profile_lit_material_misses << " draw materials.\n";
            log << "Native material state decoded " << profile_material_decodes << " times and was reused " << profile_material_reuses << " times without a binding change; " << profile_material_rebinds << " previous programs rebound.\n";
            log << "Separate upload and draw submissions: " << profile_split_uploads << '\n';
            log << "Native SetFence published " << profile_fence_kicks << " immediate kick-offs from the completed submission.\n";
            for (const auto& [address, cost] : profile_fence_callers)
                log << "SDK fence return 0x" << std::hex << address << std::dec << " issued " << cost.releases
                    << " releases covering " << cost.draws << " draws in " << cost.cycles << " game-thread cycles.\n";
            for (const auto& [address, cost] : profile_kick_callers)
                log << "SDK kickoff return 0x" << std::hex << address[0] << " via 0x" << address[1] << " from 0x" << address[2] << std::dec << " submitted " << cost.releases
                    << " batches covering " << cost.draws << " draws in " << cost.cycles << " game-thread cycles.\n";
            log << "Indexed ring refill shared the following submission " << profile_combined_indexed_kicks << " times.\n";
            log << "D3D12 issued " << profile_queue_signals << " queue signals without empty command lists.\n";
            log << "Shader stages shared " << profile_shared_lighting_bytes << " bytes of lighting uniforms.\n";
            log << "Shader light tables rebuilt " << profile_light_rebuilds << " times and reused " << profile_light_reuses << " times.\n";
            log << "Native graphics prepared " << profile_inverse_transforms << " inverse transforms.\n";
            log << "Native graphics computed " << profile_transform_products << " matrix products and wrote " << profile_transform_packets << " transform packets.\n";
            log << "SDL updated " << profile_texture_stages << " texture coordinate stages including " << profile_texture_matrices << " matrices.\n";
            log << "SDL consumed " << profile_sampler_packets << " SDK texture-stage packets.\n";
            log << "SDL bound " << profile_sdk_streams << " vertex declarations at the SDK boundary.\n";
            log << "SDL queued " << profile_async_reports << " asynchronous visibility reports; the SDK observed " << profile_busy_reports << " pending results (peak " << profile_visibility_depth << " queued, " << profile_visibility_shared_submissions << " shared draw submissions).\n";
            log << "Native material state copied " << profile_material_copies << " materials and applied " << profile_factor_packets << " texture factors.\n";
            log << "SDL reused " << profile_index_reuses << " resident index ranges.\n";
            log << "SDL assigned " << profile_dense_strip_vertices << " previously gathered strip vertices to GPU indexing.\n";
            log << "SDL drew " << profile_gpu_strips << " packed strips with native GPU indices.\n";
            log << "SDL drew " << profile_indexed_polygons << " quads and fans with native GPU indices.\n";
            log << "SDL mapped " << profile_direct_ranges << " draw ranges directly (" << profile_direct_bytes / 1048576.0 << " MiB).\n";
            log << "SDL gathered " << profile_mapped_vertices << " indexed vertices from checked DMA spans.\n";
            log << "SDL copied " << profile_contiguous_vertices << " consecutive packed vertices in bulk.\n";
            log << "SDL prepared " << profile_material_stages << " material texture stages.\n";
            log << "SDL applied " << profile_texgen_packets << " SDK texture-coordinate selections directly.\n";
            log << "Native mesh traversal advanced after " << profile_mesh_pass_requests[0] << " single-pass records and found "
                << profile_mesh_pass_requests[1] << " second-pass requests.\n";
            log << "Native mesh setup selected " << profile_mesh_selections << " vertex states and emitted "
                << profile_cull_packets << " culling packets, " << profile_fixed_declarations << " fixed vertex declarations and "
                << profile_material_draws << " material draw submissions; " << profile_reused_materials << " car materials reused finished draws.\n";
            log << "Native material blend selection handled " << profile_material_blends << " calls and emitted "
                << profile_material_blend_writes << " state changes.\n";
            log << "SDL applied " << profile_sdk_states << " simple render states at the SDK boundary.\n";
            for (const auto& [pc, total] : profile_state_callers)
                log << "Simple state return 0x" << std::hex << pc << std::dec << " issued " << total << " writes.\n";
            log << "SDL ended " << profile_sdk_immediate << " immediate draws at the SDK boundary.\n";
            log << "Mesh pipeline changes reused sampler bindings on " << profile_sampler_binding_reuses
                << " draws and fragment lighting uniforms on " << profile_lighting_uniform_reuses << " draws.\n";
            log << "Race pipeline changes retained vertex uniforms on " << profile_vertex_uniform_reuses << " draws.\n";
            log << "Race pipeline lookup reused a cached entry " << profile_pipeline_reuses << " times.\n";
            log << "Race texture units reused their sampler " << profile_sampler_reuses << " times.\n";
            log << "SDL submitted " << profile_indirect_draws << " mesh draws in " << profile_indirect_groups << " indirect groups.\n";
            log << "Race vertex binding reused for " << profile_vertex_binding_reuses << " mesh draws.\n" << std::flush;
            // Report the actual stream layouts used by packed-index submissions.
            // These determine which vertex formats can be bound directly by the GPU.
            std::vector<std::pair<uint64_t, std::array<uint32_t, 16>>> layouts;
            for (const auto& [formats, count] : profile_indexed_layouts)
                layouts.emplace_back(count, formats);
            std::sort(layouts.rbegin(), layouts.rend());
            for (size_t i = 0; i < (std::min)(size_t(8), layouts.size()); ++i)
            {
                const auto& [count, formats] = layouts[i];
                log << "Race indexed layout: " << count << " vertices";
                for (unsigned slot = 0; slot < formats.size(); ++slot)
                    if (formats[slot] & 0xf0)
                        log << ", attribute " << slot << "=0x" << std::hex << formats[slot] << std::dec;
                log << ".\n";
            }
            for (const auto& [state, total] : profile_expanded_states)
                log << "Race interleaved expansion: " << total << " vertices, primitive " << state[0]
                    << ", transform " << state[1] << ", shader stages 0x" << std::hex << state[2] << std::dec
                    << ", continuing draw " << state[3] << ".\n";
            for (const auto& [pc, total] : profile_draw_producers)
                log << "Race command-stream producer 0x" << std::hex << pc << std::dec
                    << " completed " << total << " draws.\n";
            log << "Race static expanded cache: " << profile_static_expanded_hits << " hits, "
                << profile_static_expanded_misses << " misses.\n";
            if (!profile_nv2a_methods.empty())
            {
                std::vector<std::pair<uint64_t, uint32_t>> methods;
                for (const auto& [m, total] : profile_nv2a_methods) methods.emplace_back(total, m);
                std::sort(methods.rbegin(), methods.rend());
                for (size_t i = 0; i < (std::min)(size_t(10), methods.size()); ++i)
                    log << "Race process_commands method 0x" << std::hex << methods[i].second << std::dec
                        << ": " << methods[i].first << " packets.\n";
            }
            log.flush();
            profile_end_ms = 0;
            frame_stats.begin_cpu_profile(log);
        }
    }
}

uint32_t XboxGraphics::configure_tile(Cpu& cpu, std::ostream& log)
{
    const auto sp = cpu.r[4], slot = cpu.rd32(sp + 4);
    const auto object = cpu.rd32(0x214f88);
    if (!surfaces[0] || cpu.r[1] != object + 0x1c28 || slot >= 8)
        return cpu.stop(cpu.eip, "Xbox GPU tile device or index");
    const bool bind = cpu.eip == 0x20e4b6;
    if (bind)
    {
        const auto address = cpu.rd32(sp + 8), size = cpu.rd32(sp + 12);
        const auto pitch = cpu.rd32(sp + 16), flags = cpu.rd32(sp + 20);
        const auto tile = object + 0x1ac0 + slot * 24;
        // The original SDK has published the descriptor used by GetTile.
        // SDL owns physical tile layout and depth compression. Preserve the
        // guest's linear CPU mapping for surface locks and texture uploads.
        if ((cpu.rd32(tile + 4) & 0x0fffffff) != address || cpu.rd32(tile + 8) != size ||
            cpu.rd32(tile + 12) != pitch || cpu.rd32(tile) != flags || !pitch || !size ||
            address >= 0x4000000 || size > 0x4000000 - address)
            return cpu.stop(cpu.eip, "Unsupported Xbox GPU tile range");
#ifdef _WIN32
        MEMORY_BASIC_INFORMATION memory{};
        auto* start = cpu.host(address | 0x80000000u);
        if (!VirtualQuery(start, &memory, sizeof(memory)) || memory.State != MEM_COMMIT ||
            start + size > static_cast<uint8_t*>(memory.BaseAddress) + memory.RegionSize)
            return cpu.stop(cpu.eip, "Xbox GPU tile without surface backing");
#endif
        log << "Xbox GPU bound tile " << slot << ", " << size << " bytes, pitch " << pitch << ".\n";
    }
    // ClearTile's translated caller zeroes the guest descriptor on return.
    cpu.r[0] = 1;
    const auto caller = cpu.pop32();
    cpu.r[4] += bind ? 28 : 8;
    return caller;
}

uint32_t XboxGraphics::lock_vertex_buffer(Cpu& cpu)
{
    // D3DVertexBuffer_Lock2 returns the CPU alias of the resource data.
    // The game's stores populate this backing before the draw call.
    const auto sp = cpu.r[4], header = cpu.rd32(sp + 4), flags = cpu.rd32(sp + 8);
    if (!header || (cpu.rd32(header) & 0x70000) != 0 || (flags & ~0xf0u))
        return cpu.stop(cpu.eip, "Unsupported Xbox vertex buffer lock");
    const auto address = cpu.rd32(header + 4) | 0x80000000;
    if (phys_host_base && address >= phys_base && address < phys_base + (phys_pages << 12))
    {
        const uint32_t page = (address - phys_base) >> 12;
        if (page_prot[page] == 1) handle_write_fault(address);
        page_prot[page] = 2;
    }
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mapping{};
    if (!VirtualQuery(cpu.host(address), &mapping, sizeof(mapping)) ||
        mapping.State != MEM_COMMIT || mapping.Protect != PAGE_READWRITE)
        return cpu.stop(cpu.eip, "Xbox vertex buffer without writable backing");
#else
    if (address == 0 || (address >= 0x84000000u && address < 0xF0000000u))
        return cpu.stop(cpu.eip, "Xbox vertex buffer without writable backing");
#endif
    cpu.r[0] = address;
    const auto caller = cpu.pop32();
    cpu.r[4] += 8;
    return caller;
}

uint32_t XboxGraphics::finish_surface_lock(Cpu& cpu)
{
    // The translated D3DSurface_LockRect has computed the format-dependent
    // pitch and subrect address. Map its write-combined CPU alias to the
    // same physical backing the allocator and vertex buffers use on Windows.
    const auto rect = cpu.rd32(cpu.r[4] + 8);
    const auto bits = cpu.rd32(rect + 4);
    if ((bits & 0xfc000000u) == 0xf0000000u)
        cpu.wr32(rect + 4, (bits & 0x03ffffffu) | 0x80000000u);
    const auto caller = cpu.pop32();
    cpu.r[4] += 16;
    return caller;
}
