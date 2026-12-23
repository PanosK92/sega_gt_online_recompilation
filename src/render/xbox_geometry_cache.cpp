// Xbox GPU vertex attribute fetching, packed strip expansion, static GPU geometry cache,
// and indexed / array / user-pointer draw entry points.
#include "render/xbox_graphics.h"
#include "render/xbox_graphics_internal.h"
#include "render/road_markings.h"
#include "xbox/memory.h"
#include "x86_ops.h"
#include <algorithm>
#include <cstring>
#include <ostream>
#include <stdexcept>
#include <string>

using namespace sgt::render::detail;

namespace
{
// The caller has already checked both endpoints and ruled out 16-bit wrap.
bool consecutive_strip_interior(const uint8_t* data, unsigned count, uint16_t first)
{
    unsigned i = 1;
    if (count >= 10)
    {
        auto expected = _mm_add_epi16(_mm_set1_epi16(static_cast<short>(first)),
                                      _mm_setr_epi16(1, 2, 3, 4, 5, 6, 7, 8));
        for (; i + 8 < count; i += 8)
        {
            const auto words = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + 2 * i));
            if (_mm_movemask_epi8(_mm_cmpeq_epi16(words, expected)) != 0xffff) return false;
            expected = _mm_add_epi16(expected, _mm_set1_epi16(8));
        }
    }
    for (; i + 1 < count; ++i)
    {
        uint16_t word;
        std::memcpy(&word, data + 2 * i, sizeof(word));
        if (word != first + i) return false;
    }
    return true;
}

struct StripIndexRange
{
    uint16_t lowest;
    uint16_t highest;
};

// At least eight words are available. Overlapping the last vector also
// covers an unaligned tail without reading beyond the guest mapping.
StripIndexRange strip_index_range(const uint8_t* data, unsigned count)
{
    if (count < 8)
    {
        uint16_t lo = UINT16_MAX, hi = 0;
        for (unsigned i = 0; i < count; ++i)
        {
            uint16_t v;
            std::memcpy(&v, data + 2 * i, sizeof(v));
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
        return {lo, hi};
    }
    const auto biased_words = [](const uint8_t* p) {
        const auto words = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
        return _mm_xor_si128(words, _mm_set1_epi16(INT16_MIN));
    };
    auto low = biased_words(data + 2 * (count - 8));
    auto high = low;
    for (unsigned i = 0; i < count - 8; i += 8)
    {
        const auto words = biased_words(data + 2 * i);
        low = _mm_min_epi16(low, words);
        high = _mm_max_epi16(high, words);
    }
    low = _mm_min_epi16(low, _mm_shuffle_epi32(low, _MM_SHUFFLE(1, 0, 3, 2)));
    high = _mm_max_epi16(high, _mm_shuffle_epi32(high, _MM_SHUFFLE(1, 0, 3, 2)));
    low = _mm_min_epi16(low, _mm_shufflelo_epi16(low, _MM_SHUFFLE(1, 0, 3, 2)));
    high = _mm_max_epi16(high, _mm_shufflelo_epi16(high, _MM_SHUFFLE(1, 0, 3, 2)));
    low = _mm_min_epi16(low, _mm_srli_si128(low, 2));
    high = _mm_max_epi16(high, _mm_srli_si128(high, 2));
    return {uint16_t(_mm_cvtsi128_si32(low) ^ 0x8000), uint16_t(_mm_cvtsi128_si32(high) ^ 0x8000)};
}
} // namespace

// Vertex streams can share physical pages or revisit one after a different
// mesh has been drawn. Cache the mapping only; vertex bytes are read live.
const uint8_t* XboxGraphics::vertex_page(Cpu& cpu, uint32_t page_base)
{
    auto& page = vertex_pages[(page_base >> 12) % vertex_pages.size()];
    if (page.physical != page_base)
        page = {page_base, cpu.host(guest_memory->dma_address(cpu, page_base, 4096))};
    return page.data;
}

void XboxGraphics::fetch_array_vertex_into(Cpu& cpu, uint32_t index, Vertex& out)
{
    if (!primitive || !inline_data.empty() || !(vertex_formats[0] & 0xf0))
        cpu.stop(cpu.eip, "Xbox array draw outside Begin or missing position stream");
    for (auto active = active_vertex_slots; active; active &= active - 1)
    {
        unsigned long slot;
        _BitScanForward(&slot, active);
        const auto format = vertex_formats[slot], size = vertex_sizes[slot];
        if (!size) cpu.stop(cpu.eip, "Xbox vertex attribute format");
        const uint64_t physical = uint64_t(vertex_offsets[slot]) + uint64_t(format >> 8) * index;
        if (physical + size > (64u << 20)) cpu.stop(cpu.eip, "Xbox vertex stream outside retail RAM");
        const uint32_t base = uint32_t(physical) & ~4095u;
        const unsigned offset = uint32_t(physical) & 4095u;
        const auto* page = vertex_page(cpu, base);
        if (offset + size <= 4096)
            read_attribute(out[slot], format, page + offset, size);
        else
        {
            std::array<uint8_t, 16> joined;
            const auto first = 4096 - offset;
            std::memcpy(joined.data(), page + offset, first);
            std::memcpy(joined.data() + first, cpu.host(guest_memory->dma_address(cpu, base + 4096, size - first)), size - first);
            read_attribute(out[slot], format, joined.data(), size);
        }
    }
}

template<bool reference>
void XboxGraphics::fetch_array_vertex(Cpu& cpu, uint32_t index)
{
    if (!primitive || !inline_data.empty() || !(vertex_formats[0] & 0xf0))
        cpu.stop(cpu.eip, "Xbox array draw outside Begin or missing position stream");
    for (auto active = active_vertex_slots; active; active &= active - 1)
    {
        unsigned long slot;
        _BitScanForward(&slot, active);
        const auto format = vertex_formats[slot], size = vertex_sizes[slot];
        if (!size) cpu.stop(cpu.eip, "Xbox vertex attribute format");
        const uint64_t physical = uint64_t(vertex_offsets[slot]) + uint64_t(format >> 8) * index;
        if (physical + size > (64u << 20)) cpu.stop(cpu.eip, "Xbox vertex stream outside retail RAM");
        const uint32_t base = uint32_t(physical) & ~4095u;
        const unsigned offset = uint32_t(physical) & 4095u;
        // The GPU comparison uses the guest allocation map as its reference.
        const auto* page = reference ? cpu.host(guest_memory->dma_address(cpu, base, 4096)) : vertex_page(cpu, base);
        if (offset + size <= 4096)
            read_attribute(vertex_attributes[slot], format, page + offset, size);
        else
        {
            std::array<uint8_t, 16> joined;
            const auto first = 4096 - offset;
            std::memcpy(joined.data(), page + offset, first);
            std::memcpy(joined.data() + first, cpu.host(guest_memory->dma_address(cpu, base + 4096, size - first)), size - first);
            read_attribute(vertex_attributes[slot], format, joined.data(), size);
        }
    }
    vertices.push_back(vertex_attributes);
}

template<class Record>
void XboxGraphics::latch_packed_vertex(const Record& vertex)
{
    read_attribute(vertex_attributes[0], 0x32, vertex.position.data(), 12);
    if constexpr (std::is_same_v<Record, NormalVertex>)
        read_attribute(vertex_attributes[2], 0x16, &vertex.normal, 4);
    else
    {
        read_attribute(vertex_attributes[3], 0x40, &vertex.color, 4);
        read_attribute(vertex_attributes[4], 0x40, &vertex.secondary, 4);
    }
    read_attribute(vertex_attributes[9], 0x22, vertex.uv.data(), 8);
    for (unsigned slot = 10; slot <= 12; ++slot)
        if (active_vertex_slots & (1u << slot)) vertex_attributes[slot] = vertex_attributes[9];
}

void XboxGraphics::expand_packed_prefix()
{
    // These records were copied at submission time. Expand them before
    // processing a packet that can change their attribute latches.
    vertices.reserve(strip_indices.empty() ? normal_vertices.size() + color_vertices.size() : strip_indices.size());
    const auto expand = [&](auto& records) {
        if (records.empty()) return;
        const auto append = [&](const auto& vertex) {
            latch_packed_vertex(vertex);
            vertices.push_back(vertex_attributes);
        };
        if (strip_indices.empty())
            for (const auto& vertex : records) append(vertex);
        else
            for (auto index : strip_indices) append(records[index]);
        records.clear();
    };
    expand(color_vertices);
    expand(normal_vertices);
    strip_indices.clear();
    reference_vertices.clear();
    fragmented_strip = false;
}

// Retail indexed course strips commonly alias all three UV arrays to one
// float2. Independently addressed UVs use the generic path.
template<class Indices>
bool XboxGraphics::gather_packed_strip(Cpu& cpu, unsigned count, bool partial, Indices indices,
                                      uint32_t first_index, const uint8_t* index_data, PackedSpan* immediate)
{
    if (primitive != 6 || transform_mode != 4 || context_write || depth_clip[1] <= 0 ||
        !vertices.empty() || !inline_data.empty()) return false;
    const bool normal = vertex_formats[2] == 0x1816;
    const unsigned required_slots = normal ? (1u << 0) | (1u << 2) | (1u << 9) :
                                      (1u << 0) | (1u << 3) | (1u << 4) | (1u << 9);
    const unsigned stride = normal ? sizeof(NormalVertex) : sizeof(ColorVertex);
    if ((lighting && !normal) || (active_vertex_slots & required_slots) != required_slots ||
        (active_vertex_slots & ~(required_slots | (7u << 10))) ||
        vertex_formats[0] != ((stride << 8) | 0x32)) return false;
    const auto base = vertex_offsets[0];
    if (base >= (64u << 20)) return false;
    if (normal)
    {
        if (vertex_offsets[2] != base + offsetof(NormalVertex, normal)) return false;
    }
    else if ((shader_stages > 1 && shader_stages != 0x21) ||
             vertex_formats[3] != 0x1c40 || vertex_formats[4] != 0x1c40 ||
             vertex_offsets[3] != base + 12 || vertex_offsets[4] != base + 16) return false;
    for (unsigned slot = 9; slot <= 12; ++slot)
        if ((active_vertex_slots & (1u << slot)) &&
            (vertex_formats[slot] != ((stride << 8) | 0x22) || vertex_offsets[slot] != base + stride - 8))
            return false;
    if (!normal && shader_stages == 0x21)
    {
        const bool base_only = combiners[0].rgb_inputs == 0x08200000 && combiners[1].rgb_inputs == 0x040c0000;
        const bool decal = combiners[1].rgb_inputs == 0x0919390c && (active_vertex_slots & (1u << 10));
        if (!base_only && !decal) return false;
    }
    const size_t first = normal ? normal_vertices.size() : color_vertices.size();
    const size_t previous_count = strip_indices.empty() ? first : strip_indices.size();
    if (!partial && count + previous_count < 3) return false;
    // Keep the native strip-cut sentinel out of rebased indices. Oversized
    // continuations resume through the existing expanded packet path.
    if (!strip_indices.empty() && (first + count > UINT16_MAX || previous_count + count > UINT16_MAX))
        return false;
    // Receiver meshes require CPU clipping against the original road triangles.
    if (!lighting && use_road_paint && indexed_material && indexed_material_thread == cpu.fs_base &&
        !indexed_car && cpu.eip >= 0x2078f0 && cpu.eip <= 0x207b44 &&
        cpu.rd32(indexed_material + 0x8c) && sgt::host::road_paint_texture(cpu.rd32(indexed_material + 0x90)))
        return false;
    fragmented_strip |= partial;
    static_assert(sizeof(NormalVertex) == 24);
    static_assert(sizeof(ColorVertex) == 28);
    const bool compare_vertices = normal
        ? lighting && ((!verified_normal_strip && (check_geometry || (check_pbr && !awaiting_garage_probe))) ||
                       (check_geometry && fragmented_strip && !verified_fragmented_normals))
        : check_geometry && (!verified_color_strip || (fragmented_strip && !verified_fragmented_color));

    const auto gather = [&](auto& records) {
        using Record = typename std::decay_t<decltype(records)>::value_type;
        Record* dest = nullptr;
        const auto allocate = [&](unsigned n) {
            records.resize(first + n);
            return records.data() + first;
        };
        const auto take_span = [&](const uint8_t* source, unsigned n) {
            // A complete SDK draw consumes this mapping before guest execution
            // resumes. Segmented packets must own their bytes across callbacks.
            if (immediate && !fragmented_strip && !previous_count)
            {
                immediate->count = n;
                bool snapshot = snapshot_vertex_dma;
                if (profile_end_ms && compare_vertex_dma)
                {
                    // Alternate draws of the same vertex range. Even/odd frames
                    // have different reflection workloads in the six-car race.
                    const auto range = uint32_t(reinterpret_cast<uintptr_t>(source) >> 2) ^ n;
                    auto& next = profile_snapshot_next[(uint64_t(range * 2654435761u) * profile_snapshot_next.size()) >> 32];
                    snapshot = next;
                    next = !next;
                }
                if (!snapshot)
                {
                    immediate->data = source;
                    immediate->normal = normal;
                    if (profile_end_ms) profile_direct_vertex_bytes += n * sizeof(Record);
                    return;
                }
            }
            std::memcpy(allocate(n), source, n * sizeof(Record));
        };
        auto span = packed_vertex_span;
        // Consecutive indices can use the packed source as one range.
        if (index_data && count >= 4)
        {
            uint16_t first_word, last_word;
            std::memcpy(&first_word, index_data, 2);
            std::memcpy(&last_word, index_data + 2 * (count - 1), 2);
            if (uint32_t(first_word) + count - 1 == last_word)
                first_index = consecutive_strip_interior(index_data, count, first_word) ? first_word : UINT32_MAX;
        }
        const auto reference = [&](uint32_t index) {
            fetch_array_vertex<true>(cpu, index);
            reference_vertices.push_back(vertices.back());
            vertices.pop_back();
        };
        bool copied = false, compacted = false;
        if (first_index != UINT32_MAX)
        {
            const uint64_t address = base + uint64_t(first_index) * sizeof(Record);
            const size_t bytes = size_t(count) * sizeof(Record);
            if (address + bytes <= (64u << 20))
            {
                if (address < span.base || address >= uint64_t(span.base) + span.size)
                {
                    span.base = uint32_t(address) & ~4095u;
                    span.data = cpu.host(guest_memory->dma_address(cpu, span.base, 4096, &span.size));
                }
                const auto offset = uint32_t(address) - span.base;
                if (bytes <= span.size - offset)
                {
                    take_span(span.data + offset, count);
                    copied = true;
                    if (compare_vertices) indices(reference);
                    if (profile_end_ms) profile_contiguous_vertices += count;
                }
            }
        }
        // The SDK supplies 16-bit indices. Check their whole vertex range once
        // so an arbitrary strip inside one DMA mapping needs no page checks per vertex.
        if (!copied && index_data && count >= 8)
        {
            const auto [lowest, highest] = strip_index_range(index_data, count);
            const uint32_t begin = base + lowest * uint32_t(sizeof(Record));
            const uint32_t end = base + (highest + 1u) * uint32_t(sizeof(Record));
            if (end <= (64u << 20))
            {
                if (begin < span.base || begin >= span.base + span.size)
                {
                    span.base = begin & ~4095u;
                    span.data = cpu.host(guest_memory->dma_address(cpu, span.base, 4096, &span.size));
                }
                if (end <= span.base + span.size)
                {
                    const auto* source = span.data + (begin - span.base);
                    const unsigned range = highest - lowest + 1;
                    // A dense span can contain a few unused vertices. Let the GPU
                    // select them from one contiguous snapshot in original index order.
                    const bool extra_records = range * sizeof(Record) + count * sizeof(uint16_t) >= count * sizeof(Record);
                    if (first + range <= UINT16_MAX && previous_count + count <= UINT16_MAX && range <= count + count / 4)
                    {
                        take_span(source, range);
                        const bool linear_prefix = strip_indices.empty();
                        strip_indices.resize(previous_count + count);
                        if (linear_prefix)
                            for (size_t i = 0; i < first; ++i) strip_indices[i] = uint16_t(i);
                        auto* out = strip_indices.data() + previous_count;
                        const auto delta = uint16_t(first - lowest);
                        if (!delta)
                            std::memcpy(out, index_data, count * sizeof(uint16_t));
                        else
                        {
                            const auto shift = _mm_set1_epi16(static_cast<short>(delta));
                            unsigned i = 0;
                            for (; i + 8 <= count; i += 8)
                            {
                                const auto values = _mm_loadu_si128(reinterpret_cast<const __m128i*>(index_data + 2 * i));
                                _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), _mm_add_epi16(values, shift));
                            }
                            for (; i < count; ++i)
                            {
                                uint16_t index;
                                std::memcpy(&index, index_data + 2 * i, sizeof(index));
                                out[i] = uint16_t(index + delta);
                            }
                        }
                        if (profile_end_ms && extra_records)
                            profile_dense_strip_vertices += count;
                        compacted = true;
                    }
                    else
                    {
                        dest = allocate(count);
                        indices([&](uint32_t index) {
                            std::memcpy(dest++, source + (index - lowest) * sizeof(Record), sizeof(Record));
                        });
                    }
                    if (compare_vertices || (check_geometry && !strip_indices.empty() &&
                        (!verified_gpu_indices[normal] || (compacted && extra_records && !verified_dense_indices[normal]))))
                        indices(reference);
                    if (profile_end_ms) profile_mapped_vertices += count;
                    copied = true;
                }
            }
        }
        const auto copy_index = [&](uint32_t index) {
            const uint64_t address = base + uint64_t(index) * sizeof(Record);
            if (address + sizeof(Record) > (64u << 20)) cpu.stop(cpu.eip, "Xbox vertex stream outside retail RAM");
            uint32_t offset = uint32_t(address) - span.base;
            if (uint64_t(offset) + sizeof(Record) > span.size)
            {
                // A contiguous allocation may cover many physical pages. Locked
                // pages can instead refer to unrelated guest virtual addresses.
                span.base = uint32_t(address) & ~4095u;
                span.data = cpu.host(guest_memory->dma_address(cpu, span.base, 4096, &span.size));
                offset = uint32_t(address) - span.base;
            }
            const unsigned available = span.size - offset;
            if (available >= sizeof(Record)) std::memcpy(dest, span.data + offset, sizeof(Record));
            else
            {
                std::memcpy(dest, span.data + offset, available);
                const auto tail = guest_memory->dma_address(cpu, span.base + span.size, sizeof(Record) - available);
                std::memcpy(reinterpret_cast<uint8_t*>(dest) + available, cpu.host(tail), sizeof(Record) - available);
            }
            ++dest;
            if (compare_vertices) reference(index);
        };
        if (!copied)
        {
            dest = allocate(count);
            indices(copy_index);
        }
        if (!strip_indices.empty() && !compacted)
        {
            strip_indices.resize(previous_count + count);
            for (unsigned i = 0; i < count; ++i) strip_indices[previous_count + i] = uint16_t(first + i);
        }
        packed_vertex_span = span;
        // Only the last element changes the latches seen by the next packet.
        // Its packed record already contains every active guest attribute.
        if (immediate && immediate->data)
        {
            const size_t last = strip_indices.empty() ? immediate->count - 1 : strip_indices.back();
            Record record;
            std::memcpy(&record, immediate->data + last * sizeof(Record), sizeof(record));
            latch_packed_vertex(record);
        }
        else latch_packed_vertex(strip_indices.empty() ? records.back() : records[strip_indices.back()]);
        if (compare_vertices && std::memcmp(&vertex_attributes, &reference_vertices.back(), sizeof(Vertex)))
            cpu.stop(cpu.eip, "Xbox packed strip final attribute latch mismatch");
    };
    if (normal) gather(normal_vertices);
    else gather(color_vertices);
    return true;
}

bool XboxGraphics::read_packed_strip(Cpu& cpu, unsigned words, uint32_t end)
{
    if (!words) return false;
    // The SDK can split a strip into multiple index packets for alignment.
    // The SDK also publishes a partial strip before requesting more ring space.
    uint32_t next = get + 4 * words;
    unsigned count = 2 * words;
    while (end - next >= 4)
    {
        const auto header = cpu.rd32(next);
        if ((header & ~(0x7ffu << 18)) != 0x40001800) break;
        const unsigned more = (header >> 18) & 0x7ff;
        if (more > (end - next - 4) / 4) return false;
        count += 2 * more;
        next += 4 + 4 * more;
    }
    const bool partial = next == end;
    if (!partial && end - next < 8) return false;
    const bool odd = !partial && cpu.rd32(next) == 0x41808;
    const unsigned tail = odd ? 8 : 0;
    if (!partial && (end - next < tail + 8 || cpu.rd32(next + tail) != 0x417fc || cpu.rd32(next + tail + 4)))
        return false;
    count += unsigned(odd);
    if (!gather_packed_strip(cpu, count, partial, [&](auto copy_index) {
        uint32_t cursor = get;
        unsigned packet_words = words;
        for (;;)
        {
            for (unsigned i = 0; i < packet_words; ++i)
            {
                const auto pair = cpu.rd32(cursor);
                cursor += 4;
                copy_index(pair & 0xffff);
                copy_index(pair >> 16);
            }
            if (cursor == next) break;
            packet_words = (cpu.rd32(cursor) >> 18) & 0x7ff;
            cursor += 4;
        }
        if (odd) copy_index(cpu.rd32(next + 4));
    })) return false;
    if (profile_end_ms) profile_indexed_layouts[vertex_formats] += count - unsigned(odd) - 2 * words;
    get = next + tail;
    return true;
}

uint32_t XboxGraphics::prepare_indexed_draw(Cpu& cpu, std::ostream& log)
{
    if (cpu.eip == 0x2078f0)
    {
        cpu.push32(cpu.r[5]);
        cpu.r[5] = cpu.r[4];
        x86_compare_flags<4>(cpu, cpu.r[4], 8);
        cpu.r[4] -= 8;
        cpu.push32(cpu.r[3]);
        cpu.push32(cpu.r[6]);
        const auto device_address = cpu.r[6] = cpu.rd32(0x214f88);
        cpu.r[0] = cpu.rd32(device_address + 0x1c);
        cpu.push32(cpu.r[7]);
        cpu.push32(cpu.r[0]);
        cpu.r[1] = device_address;
        cpu.wr32(cpu.r[5] - 8, device_address);
        cpu.push32(0x20790d);
        consume_commands(cpu, log);

        const auto dirty = cpu.rd32(0x214ae8);
        if (device_address != 0x214f90 || (dirty & 0x3fffff8f) ||
            (!(dirty & 0x40000000) && ((dirty & 0x40) || cpu.rd32(device_address + 0x20) != cpu.r[0])))
            return 0x210010;

        // SetStateVB returns without emitting commands. Preserve its stack writes
        // and the dirty bits observed by the next SDK draw.
        const auto sp = cpu.r[4];
        cpu.wr32(sp - 16, cpu.r[3]);
        cpu.wr32(sp - 20, device_address);
        cpu.wr32(sp - 4, device_address);
        if (!(dirty & 0x40000000)) cpu.wr32(sp - 24, cpu.r[7]);
        cpu.r[0] = dirty & ~0x50u;
        cpu.wr32(0x214ae8, cpu.r[0]);
        cpu.r[4] += 8;
        if (profile_end_ms) ++profile_clean_draws;
    }

    cpu.r[3] = cpu.rd32(cpu.r[6] + 8) | 0x800;
    x86_compare_flags<4>(cpu, cpu.r[3], 0);
    cpu.push32(0x209);
    cpu.wr32(cpu.r[6] + 8, cpu.r[3]);
    return reserve_indexed_span(cpu, 0x209, 0x207923, log);
}

uint32_t XboxGraphics::reserve_indexed_span(Cpu& cpu, uint32_t words, uint32_t caller, std::ostream& log)
{
    cpu.push32(caller);
    const auto device_address = cpu.rd32(0x214f88);
    const auto ring = cpu.rd32(device_address);
    const auto limit = cpu.rd32(device_address + 4) + 0x200;
    const auto requested = ring + words * 4;
    if (device_address != 0x214f90 || requested >= limit || ring != get)
    {
        consume_commands(cpu, log);
        return 0x20ba00;
    }

    // BeginStateBig's reservation fits. Its return address and saved ESI
    // remain in stack memory even after RET 4.
    cpu.wr32(cpu.r[4] - 4, cpu.r[6]);
    cpu.r[0] = ring;
    cpu.r[1] = limit;
    cpu.r[2] = requested;
    x86_compare_flags<4>(cpu, requested, limit);
    cpu.r[4] += 8;
    if (profile_end_ms) ++profile_direct_reservations;
    return caller;
}

void XboxGraphics::record_packed_cost(const PackedSpan& span, uint64_t cycles)
{
    if (compare_vertex_dma && span.count)
    {
        auto& cost = profile_packed_cost[span.data != nullptr];
        ++cost.draws;
        cost.records += span.count;
        cost.cycles += cycles;
    }
}

void XboxGraphics::ensure_static_buffers()
{
    if (static_packed_vb && static_expanded_vb && static_ib) return;
    const auto make = [&](SDL_GPUBuffer*& buf, void*& mapped, SDL_GPUBufferUsageFlags usage, uint32_t bytes)
    {
        if (buf) return;
        if (create_mapped_draw && map_mapped_draw)
        {
            buf = create_mapped_draw(device, usage, bytes);
            if (buf) mapped = map_mapped_draw(device, buf, false);
        }
        if (!buf)
        {
            SDL_GPUBufferCreateInfo info{usage, bytes};
            buf = SDL_CreateGPUBuffer(device, &info);
            if (!buf) throw std::runtime_error(SDL_GetError());
        }
    };
    make(static_packed_vb, static_packed_mapped, SDL_GPU_BUFFERUSAGE_VERTEX, static_packed_capacity * sizeof(StaticVertex));
    make(static_expanded_vb, static_expanded_mapped, SDL_GPU_BUFFERUSAGE_VERTEX, static_expanded_capacity);
    make(static_ib, static_ib_mapped, SDL_GPU_BUFFERUSAGE_INDEX, static_ib_capacity * sizeof(uint16_t));
}

void XboxGraphics::reset_static_cache()
{
    invalidate_interpolation();
    submit_draws(!static_packed_mapped);
    static_packed_cursor = static_expanded_cursor = static_ib_cursor = 0;
    ++static_cache_generation;
    if (map_mapped_draw)
    {
        if (static_packed_mapped) static_packed_mapped = map_mapped_draw(device, static_packed_vb, true);
        if (static_expanded_mapped) static_expanded_mapped = map_mapped_draw(device, static_expanded_vb, true);
        if (static_ib_mapped) static_ib_mapped = map_mapped_draw(device, static_ib, true);
    }
}

void XboxGraphics::upload_static_buffer(SDL_GPUBuffer* dst, uint32_t dst_offset, const void* src, uint32_t bytes)
{
    void* mapped_dst = dst == static_packed_vb ? static_packed_mapped :
                       dst == static_expanded_vb ? static_expanded_mapped :
                       dst == static_ib ? static_ib_mapped : nullptr;
    if (mapped_dst)
    {
        std::memcpy(static_cast<uint8_t*>(mapped_dst) + dst_offset, src, bytes);
        mapped_draw_writes = true;
        return;
    }
    const uint32_t aligned = (bytes + 15u) & ~15u;
    if (!static_upload || aligned > static_upload_capacity)
    {
        if (static_upload)
        {
            submit_draws();
            SDL_ReleaseGPUTransferBuffer(device, static_upload);
        }
        static_upload_capacity = (std::max)(aligned, 4u * 1024u * 1024u);
        SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, static_upload_capacity};
        static_upload = SDL_CreateGPUTransferBuffer(device, &info);
        if (!static_upload) throw std::runtime_error(SDL_GetError());
        static_upload_cursor = 0;
    }
    if (static_upload_cursor + aligned > static_upload_capacity)
        submit_draws();
    const bool cycle = static_upload_cursor == 0;
    auto* mapped = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device, static_upload, cycle));
    if (!mapped) throw std::runtime_error(SDL_GetError());
    std::memcpy(mapped + static_upload_cursor, src, bytes);
    SDL_UnmapGPUTransferBuffer(device, static_upload);
    begin_mesh_copy();
    const SDL_GPUTransferBufferLocation from{static_upload, static_upload_cursor};
    const SDL_GPUBufferRegion to{dst, dst_offset, bytes};
    SDL_UploadToGPUBuffer(mesh_copy_pass, &from, &to, false);
    static_upload_cursor += aligned;
}

bool XboxGraphics::try_static_packed_draw(Cpu& cpu, uint32_t source, unsigned count, PackedSpan& out)
{
    if (!watch_texture_writes || check_geometry || primitive != 6 || transform_mode != 4 ||
        context_write || depth_clip[1] <= 0 || !vertices.empty() || !inline_data.empty() ||
        count < 3 || count > 65535 || fragmented_strip || !strip_indices.empty() ||
        !normal_vertices.empty() || !color_vertices.empty())
        return false;
    const bool normal = vertex_formats[2] == 0x1816;
    if (normal && lighting && check_pbr && !awaiting_garage_probe && !verified_normal_strip)
        return false;
    const unsigned required_slots = normal ? (1u << 0) | (1u << 2) | (1u << 9) :
                                      (1u << 0) | (1u << 3) | (1u << 4) | (1u << 9);
    const unsigned stride = normal ? sizeof(NormalVertex) : sizeof(ColorVertex);
    if ((lighting && !normal) || (active_vertex_slots & required_slots) != required_slots ||
        (active_vertex_slots & ~(required_slots | (7u << 10))) ||
        vertex_formats[0] != ((stride << 8) | 0x32))
        return false;
    const auto base = vertex_offsets[0];
    if (base >= (64u << 20)) return false;
    if (normal)
    {
        if (vertex_offsets[2] != base + offsetof(NormalVertex, normal)) return false;
    }
    else if ((shader_stages > 1 && shader_stages != 0x21) ||
             vertex_formats[3] != 0x1c40 || vertex_formats[4] != 0x1c40 ||
             vertex_offsets[3] != base + 12 || vertex_offsets[4] != base + 16)
        return false;
    for (unsigned slot = 9; slot <= 12; ++slot)
        if ((active_vertex_slots & (1u << slot)) &&
            (vertex_formats[slot] != ((stride << 8) | 0x22) || vertex_offsets[slot] != base + stride - 8))
            return false;
    if (!normal && shader_stages == 0x21)
    {
        const bool base_only = combiners[0].rgb_inputs == 0x08200000 && combiners[1].rgb_inputs == 0x040c0000;
        const bool decal = combiners[1].rgb_inputs == 0x0919390c && (active_vertex_slots & (1u << 10));
        if (!base_only && !decal) return false;
    }
    if (!lighting && use_road_paint && indexed_material && indexed_material_thread == cpu.fs_base &&
        !indexed_car && cpu.eip >= 0x2078f0 && cpu.eip <= 0x207b44 &&
        cpu.rd32(indexed_material + 0x8c) && sgt::host::road_paint_texture(cpu.rd32(indexed_material + 0x90)))
        return false;

    if (static_draws.empty()) static_draws.resize(16384);
    const uint32_t hash = (((source * 31u + count) * 31u + base) ^ (uint32_t(normal) << 31)) * 2654435761u;
    const uint32_t set_base = (hash >> 20) * 4u;
    const auto revision = guest_memory->dma_mapping_revision();
    const auto* index_bytes = cpu.host(source);
    StaticDrawEntry* victim = nullptr;
    for (uint32_t way = 0; way < 4u; ++way)
    {
        auto& candidate = static_draws[set_base + way];
        if (candidate.source == source && candidate.count == count && candidate.vb_base == base &&
            candidate.generation == static_cache_generation && candidate.normal == normal &&
            candidate.dma_revision == revision)
        {
            if (range_pages_clean(candidate.vb_first_page, candidate.vb_last_page, candidate.vb_validated_write) &&
                (candidate.ib_protected ? range_pages_clean(candidate.ib_first_page, candidate.ib_last_page, candidate.ib_validated_write)
                                        : (!candidate.ib_shadow.empty() && !std::memcmp(index_bytes, candidate.ib_shadow.data(), count * 2))))
            {
                latch_static_entry(candidate);
                out.data = candidate.guest_vb_data;
                out.count = count;
                out.normal = normal;
                out.static_vb = true;
                out.static_ib = candidate.indexed;
                out.static_vb_first = candidate.vb_first_vertex;
                out.static_ib_first = candidate.ib_first_index;
                out.static_vb_lowest = candidate.vb_lowest;
                out.static_ib_guest = candidate.guest_ib_data;
                out.pos_first = candidate.pos_first;
                out.pos_mid = candidate.pos_mid;
                out.pos_last = candidate.pos_last;
                out.pos_min = candidate.pos_min;
                out.pos_max = candidate.pos_max;
                out.pos_varies = candidate.pos_varies;
                out.has_bounds = candidate.has_bounds;
                out.entry = &candidate;
                out.rt_positions = &candidate.rt_positions;
                out.rt_indices = &candidate.rt_indices;
                return true;
            }
            victim = &candidate;
            break;
        }
        if (!victim && candidate.generation != static_cache_generation)
            victim = &candidate;
    }
    auto& entry = victim ? *victim : static_draws[set_base + ((static_draw_victim++) & 3u)];

    // Cache miss: inspect index span, arm write-barrier on static guest pages, and upload once to VRAM.
    const auto [lowest, highest] = strip_index_range(index_bytes, count);
    const uint64_t vb_begin = uint64_t(base) + uint64_t(lowest) * stride;
    const uint64_t vb_end = uint64_t(base) + uint64_t(highest + 1u) * stride;
    if (vb_end > (64u << 20)) return false;
    const uint32_t vb_bytes = uint32_t(vb_end - vb_begin);
    uint32_t dma_remaining = 0;
    uint32_t vb_guest_addr = 0;
    if (!guest_memory->try_dma_address(uint32_t(vb_begin), stride, vb_guest_addr, &dma_remaining) || vb_bytes > dma_remaining)
        return false;
    uint32_t vb_fp = 0, vb_lp = 0;
    if (!arm_write_barrier(cpu, vb_guest_addr, vb_bytes, vb_fp, vb_lp)) return false;

    uint32_t ib_fp = 0, ib_lp = 0;
    const bool ib_in_phys = source >= phys_base && uint64_t(source) + count * 2 <= uint64_t(phys_base) + (uint64_t(phys_pages) << 12);
    const bool ib_protected = ib_in_phys && arm_write_barrier(cpu, source, count * 2, ib_fp, ib_lp);
    if (ib_in_phys && !ib_protected) return false; // Hot dynamic index buffer in physical RAM.

    const unsigned range = highest - lowest + 1;
    const bool use_indexed = range <= 65535 && range <= count * 2 + 64;
    const uint32_t upload_verts = use_indexed ? range : count;
    const uint32_t ib_words = use_indexed ? ((count + 1u) & ~1u) : 0u;

    ensure_static_buffers();
    if (static_packed_cursor + upload_verts > static_packed_capacity || static_ib_cursor + ib_words > static_ib_capacity)
        reset_static_cache();
    const auto* vb_src = cpu.host(vb_guest_addr);
    const uint32_t vb_first = static_packed_cursor;
    const auto pack_static = [&](const uint8_t* src_bytes, StaticVertex& dst) {
        if (normal)
        {
            NormalVertex nv;
            std::memcpy(&nv, src_bytes, sizeof(nv));
            dst = {nv.position, nv.normal, 0u, 0u, nv.uv};
        }
        else
        {
            ColorVertex cv;
            std::memcpy(&cv, src_bytes, sizeof(cv));
            dst = {cv.position, 0u, cv.color, cv.secondary, cv.uv};
        }
    };
    std::array<float, 3> pos_first{}, pos_mid{}, pos_last{};
    std::array<float, 3> pos_min{FLT_MAX, FLT_MAX, FLT_MAX}, pos_max{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    bool pos_varies = false;
    if (use_indexed)
    {
        static_packed_scratch.resize(upload_verts);
        auto& converted = static_packed_scratch;
        for (uint32_t i = 0; i < upload_verts; ++i)
            pack_static(vb_src + size_t(i) * stride, converted[i]);
        upload_static_buffer(static_packed_vb, vb_first * sizeof(StaticVertex), converted.data(), upload_verts * sizeof(StaticVertex));
        static_ib_scratch.assign(ib_words, 0);
        auto& rebased = static_ib_scratch;
        const auto* src_idx = reinterpret_cast<const uint16_t*>(index_bytes);
        for (unsigned i = 0; i < count; ++i)
        {
            const uint16_t r = uint16_t(src_idx[i] - lowest);
            rebased[i] = r;
            const auto& p = converted[r].position;
            if (i == 0) pos_first = p;
            if (i == count / 2) pos_mid = p;
            if (i == count - 1) pos_last = p;
            if (i != 0 && p != pos_first) pos_varies = true;
            for (int k = 0; k < 3; ++k)
            {
                if (p[k] < pos_min[k]) pos_min[k] = p[k];
                if (p[k] > pos_max[k]) pos_max[k] = p[k];
            }
        }
        upload_static_buffer(static_ib, static_ib_cursor * 2, rebased.data(), ib_words * 2);
        entry.rt_positions.clear();
        entry.rt_indices.clear();
        if (use_rtgi)
        {
            entry.rt_positions.resize(upload_verts);
            for (uint32_t i = 0; i < upload_verts; ++i)
                entry.rt_positions[i] = converted[i].position;
            if (count >= 3)
            {
                entry.rt_indices.reserve((count - 2u) * 3u);
                for (unsigned t = 0; t + 2u < count; ++t)
                {
                    uint32_t i0 = rebased[t], i1 = rebased[t + 1u], i2 = rebased[t + 2u];
                    if (t & 1u) std::swap(i0, i1);
                    if (i0 == i1 || i1 == i2 || i0 == i2) continue;
                    entry.rt_indices.push_back(i0);
                    entry.rt_indices.push_back(i1);
                    entry.rt_indices.push_back(i2);
                }
            }
        }
    }
    else
    {
        static_packed_scratch.resize(count);
        auto& converted = static_packed_scratch;
        const auto* src_idx = reinterpret_cast<const uint16_t*>(index_bytes);
        for (unsigned i = 0; i < count; ++i)
        {
            pack_static(vb_src + size_t(src_idx[i] - lowest) * stride, converted[i]);
            const auto& p = converted[i].position;
            if (i == 0) pos_first = p;
            if (i == count / 2) pos_mid = p;
            if (i == count - 1) pos_last = p;
            if (i != 0 && p != pos_first) pos_varies = true;
            for (int k = 0; k < 3; ++k)
            {
                if (p[k] < pos_min[k]) pos_min[k] = p[k];
                if (p[k] > pos_max[k]) pos_max[k] = p[k];
            }
        }
        upload_static_buffer(static_packed_vb, vb_first * sizeof(StaticVertex), converted.data(), count * sizeof(StaticVertex));
        entry.rt_positions.clear();
        entry.rt_indices.clear();
        if (use_rtgi)
        {
            entry.rt_positions.resize(count);
            for (unsigned i = 0; i < count; ++i)
                entry.rt_positions[i] = converted[i].position;
            if (count >= 3)
            {
                entry.rt_indices.reserve((count - 2u) * 3u);
                for (unsigned t = 0; t + 2u < count; ++t)
                {
                    uint32_t i0 = t, i1 = t + 1u, i2 = t + 2u;
                    if (t & 1u) std::swap(i0, i1);
                    entry.rt_indices.push_back(i0);
                    entry.rt_indices.push_back(i1);
                    entry.rt_indices.push_back(i2);
                }
            }
        }
    }
    const uint32_t ib_first = static_ib_cursor;
    static_packed_cursor += upload_verts;
    static_ib_cursor += ib_words;

    uint16_t last_idx = 0;
    std::memcpy(&last_idx, index_bytes + (count - 1) * 2, sizeof(last_idx));
    entry.generation = static_cache_generation;
    entry.serial = ++static_entry_serial;
    entry.source = source;
    entry.count = count;
    entry.vb_base = base;
    entry.dma_revision = revision;
    entry.vb_first_page = vb_fp;
    entry.vb_last_page = vb_lp;
    entry.vb_validated_write = texture_write_epoch;
    entry.ib_first_page = ib_fp;
    entry.ib_last_page = ib_lp;
    entry.ib_validated_write = texture_write_epoch;
    entry.normal = normal;
    entry.ib_protected = ib_protected;
    entry.indexed = use_indexed;
    entry.vb_first_vertex = vb_first;
    entry.ib_first_index = ib_first;
    entry.vb_lowest = lowest;
    entry.guest_vb_data = vb_src;
    entry.guest_ib_data = reinterpret_cast<const uint16_t*>(index_bytes);
    entry.pos_first = pos_first;
    entry.pos_mid = pos_mid;
    entry.pos_last = pos_last;
    entry.pos_min = pos_min;
    entry.pos_max = pos_max;
    entry.pos_varies = pos_varies;
    entry.has_bounds = count > 0;
    if (!ib_protected)
    {
        entry.ib_shadow.resize(count);
        std::memcpy(entry.ib_shadow.data(), index_bytes, count * 2);
    }
    else entry.ib_shadow.clear();

    const uint8_t* last_bytes = vb_src + size_t(last_idx - lowest) * stride;
    if (normal)
    {
        NormalVertex last;
        std::memcpy(&last, last_bytes, sizeof(last));
        latch_packed_vertex(last);
        entry.last_pos = vertex_attributes[0];
        entry.last_attr1 = vertex_attributes[2];
        entry.last_attr2 = {};
        entry.last_uv = vertex_attributes[9];
    }
    else
    {
        ColorVertex last;
        std::memcpy(&last, last_bytes, sizeof(last));
        latch_packed_vertex(last);
        entry.last_pos = vertex_attributes[0];
        entry.last_attr1 = vertex_attributes[3];
        entry.last_attr2 = vertex_attributes[4];
        entry.last_uv = vertex_attributes[9];
    }
    out.data = entry.guest_vb_data;
    out.count = count;
    out.normal = normal;
    out.static_vb = true;
    out.static_ib = use_indexed;
    out.static_vb_first = vb_first;
    out.static_ib_first = ib_first;
    out.static_vb_lowest = lowest;
    out.static_ib_guest = entry.guest_ib_data;
    out.pos_first = pos_first;
    out.pos_mid = pos_mid;
    out.pos_last = pos_last;
    out.pos_min = pos_min;
    out.pos_max = pos_max;
    out.pos_varies = pos_varies;
    out.has_bounds = count > 0;
    out.entry = &entry;
    out.rt_positions = &entry.rt_positions;
    out.rt_indices = &entry.rt_indices;
    return true;
}

bool XboxGraphics::try_static_array_draw(Cpu& cpu, uint32_t start, unsigned count, PackedSpan& out)
{
    if (!watch_texture_writes || check_geometry || primitive != 6 || transform_mode != 4 ||
        context_write || depth_clip[1] <= 0 || !vertices.empty() || !inline_data.empty() ||
        count < 3 || count > 65535 || fragmented_strip || !strip_indices.empty() ||
        !normal_vertices.empty() || !color_vertices.empty())
        return false;
    const bool normal = vertex_formats[2] == 0x1816;
    if (normal && lighting && check_pbr && !awaiting_garage_probe && !verified_normal_strip)
        return false;
    const unsigned required_slots = normal ? (1u << 0) | (1u << 2) | (1u << 9) :
                                      (1u << 0) | (1u << 3) | (1u << 4) | (1u << 9);
    const unsigned stride = normal ? sizeof(NormalVertex) : sizeof(ColorVertex);
    if ((lighting && !normal) || (active_vertex_slots & required_slots) != required_slots ||
        (active_vertex_slots & ~(required_slots | (7u << 10))) ||
        vertex_formats[0] != ((stride << 8) | 0x32))
        return false;
    const auto base = vertex_offsets[0];
    if (base >= (64u << 20)) return false;
    if (normal)
    {
        if (vertex_offsets[2] != base + offsetof(NormalVertex, normal)) return false;
    }
    else if ((shader_stages > 1 && shader_stages != 0x21) ||
             vertex_formats[3] != 0x1c40 || vertex_formats[4] != 0x1c40 ||
             vertex_offsets[3] != base + 12 || vertex_offsets[4] != base + 16)
        return false;
    for (unsigned slot = 9; slot <= 12; ++slot)
        if ((active_vertex_slots & (1u << slot)) &&
            (vertex_formats[slot] != ((stride << 8) | 0x22) || vertex_offsets[slot] != base + stride - 8))
            return false;
    if (!normal && shader_stages == 0x21)
    {
        const bool base_only = combiners[0].rgb_inputs == 0x08200000 && combiners[1].rgb_inputs == 0x040c0000;
        const bool decal = combiners[1].rgb_inputs == 0x0919390c && (active_vertex_slots & (1u << 10));
        if (!base_only && !decal) return false;
    }

    const uint64_t vb_begin = uint64_t(base) + uint64_t(start) * stride;
    const uint64_t vb_end = vb_begin + uint64_t(count) * stride;
    if (vb_end > (64u << 20)) return false;
    const uint32_t key_src = uint32_t(vb_begin) | 0x80000000u; // Distinct from guest index pointers (< 0x80000000 or odd/aligned)
    if (static_draws.empty()) static_draws.resize(16384);
    const uint32_t hash = (((key_src * 31u + count) * 31u + base) ^ (uint32_t(normal) << 31) ^ 0x55555555u) * 2654435761u;
    const uint32_t set_base = (hash >> 20) * 4u;
    const auto revision = guest_memory->dma_mapping_revision();
    StaticDrawEntry* victim = nullptr;
    for (uint32_t way = 0; way < 4u; ++way)
    {
        auto& candidate = static_draws[set_base + way];
        if (candidate.generation == static_cache_generation && candidate.source == key_src &&
            candidate.count == count && candidate.vb_base == base && candidate.normal == normal &&
            !candidate.indexed && candidate.guest_ib_data == nullptr && candidate.dma_revision == revision)
        {
            if (range_pages_clean(candidate.vb_first_page, candidate.vb_last_page, candidate.vb_validated_write))
            {
                latch_static_entry(candidate);
                out.data = candidate.guest_vb_data;
                out.count = count;
                out.normal = normal;
                out.static_vb = true;
                out.static_ib = false;
                out.static_vb_first = candidate.vb_first_vertex;
                out.static_ib_first = 0;
                out.static_vb_lowest = 0;
                out.static_ib_guest = nullptr;
                out.pos_first = candidate.pos_first;
                out.pos_mid = candidate.pos_mid;
                out.pos_last = candidate.pos_last;
                out.pos_min = candidate.pos_min;
                out.pos_max = candidate.pos_max;
                out.pos_varies = candidate.pos_varies;
                out.has_bounds = candidate.has_bounds;
                out.entry = &candidate;
                out.rt_positions = &candidate.rt_positions;
                out.rt_indices = &candidate.rt_indices;
                return true;
            }
            victim = &candidate;
            break;
        }
        if (!victim && candidate.generation != static_cache_generation)
            victim = &candidate;
    }
    auto& entry = victim ? *victim : static_draws[set_base + ((static_draw_victim++) & 3u)];

    const uint32_t vb_bytes = uint32_t(vb_end - vb_begin);
    uint32_t dma_remaining = 0;
    uint32_t vb_guest_addr = 0;
    if (!guest_memory->try_dma_address(uint32_t(vb_begin), stride, vb_guest_addr, &dma_remaining) || vb_bytes > dma_remaining)
        return false;
    uint32_t vb_fp = 0, vb_lp = 0;
    if (!arm_write_barrier(cpu, vb_guest_addr, vb_bytes, vb_fp, vb_lp)) return false;

    ensure_static_buffers();
    if (static_packed_cursor + count > static_packed_capacity)
        reset_static_cache();
    const auto* vb_src = cpu.host(vb_guest_addr);
    const uint32_t vb_first = static_packed_cursor;
    static_packed_scratch.resize(count);
    auto& converted = static_packed_scratch;
    std::array<float, 3> pos_first{}, pos_mid{}, pos_last{};
    std::array<float, 3> pos_min{FLT_MAX, FLT_MAX, FLT_MAX}, pos_max{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    bool pos_varies = false;
    for (unsigned i = 0; i < count; ++i)
    {
        const uint8_t* src_bytes = vb_src + size_t(i) * stride;
        if (normal)
        {
            NormalVertex nv;
            std::memcpy(&nv, src_bytes, sizeof(nv));
            converted[i] = {nv.position, nv.normal, 0u, 0u, nv.uv};
        }
        else
        {
            ColorVertex cv;
            std::memcpy(&cv, src_bytes, sizeof(cv));
            converted[i] = {cv.position, 0u, cv.color, cv.secondary, cv.uv};
        }
        const auto& p = converted[i].position;
        if (i == 0) pos_first = p;
        if (i == count / 2) pos_mid = p;
        if (i == count - 1) pos_last = p;
        if (i != 0 && p != pos_first) pos_varies = true;
        for (int k = 0; k < 3; ++k)
        {
            if (p[k] < pos_min[k]) pos_min[k] = p[k];
            if (p[k] > pos_max[k]) pos_max[k] = p[k];
        }
    }
    upload_static_buffer(static_packed_vb, vb_first * sizeof(StaticVertex), converted.data(), count * sizeof(StaticVertex));
    static_packed_cursor += count;
    entry.rt_positions.clear();
    entry.rt_indices.clear();
    if (use_rtgi)
    {
        entry.rt_positions.resize(count);
        for (unsigned i = 0; i < count; ++i)
            entry.rt_positions[i] = converted[i].position;
        if (count >= 3)
        {
            entry.rt_indices.reserve((count - 2u) * 3u);
            for (unsigned t = 0; t + 2u < count; ++t)
            {
                uint32_t i0 = t, i1 = t + 1u, i2 = t + 2u;
                if (t & 1u) std::swap(i0, i1);
                entry.rt_indices.push_back(i0);
                entry.rt_indices.push_back(i1);
                entry.rt_indices.push_back(i2);
            }
        }
    }

    entry.generation = static_cache_generation;
    entry.serial = ++static_entry_serial;
    entry.source = key_src;
    entry.count = count;
    entry.vb_base = base;
    entry.dma_revision = revision;
    entry.vb_first_page = vb_fp;
    entry.vb_last_page = vb_lp;
    entry.vb_validated_write = texture_write_epoch;
    entry.ib_first_page = entry.ib_last_page = 0;
    entry.ib_validated_write = 0;
    entry.normal = normal;
    entry.ib_protected = true;
    entry.indexed = false;
    entry.vb_first_vertex = vb_first;
    entry.ib_first_index = 0;
    entry.vb_lowest = 0;
    entry.guest_vb_data = vb_src;
    entry.guest_ib_data = nullptr;
    entry.pos_first = pos_first;
    entry.pos_mid = pos_mid;
    entry.pos_last = pos_last;
    entry.pos_min = pos_min;
    entry.pos_max = pos_max;
    entry.pos_varies = pos_varies;
    entry.has_bounds = count > 0;
    entry.ib_shadow.clear();
    const uint8_t* last_bytes = vb_src + size_t(count - 1) * stride;
    if (normal)
    {
        NormalVertex last;
        std::memcpy(&last, last_bytes, sizeof(last));
        latch_packed_vertex(last);
        entry.last_pos = vertex_attributes[0];
        entry.last_attr1 = vertex_attributes[2];
        entry.last_attr2 = {};
        entry.last_uv = vertex_attributes[9];
    }
    else
    {
        ColorVertex last;
        std::memcpy(&last, last_bytes, sizeof(last));
        latch_packed_vertex(last);
        entry.last_pos = vertex_attributes[0];
        entry.last_attr1 = vertex_attributes[3];
        entry.last_attr2 = vertex_attributes[4];
        entry.last_uv = vertex_attributes[9];
    }
    out.data = vb_src;
    out.count = count;
    out.normal = normal;
    out.static_vb = true;
    out.static_ib = false;
    out.static_vb_first = vb_first;
    out.static_ib_first = 0;
    out.static_vb_lowest = 0;
    out.static_ib_guest = nullptr;
    out.pos_first = pos_first;
    out.pos_mid = pos_mid;
    out.pos_last = pos_last;
    out.pos_min = pos_min;
    out.pos_max = pos_max;
    out.pos_varies = pos_varies;
    out.has_bounds = count > 0;
    out.entry = &entry;
    out.rt_positions = &entry.rt_positions;
    out.rt_indices = &entry.rt_indices;
    return true;
}

uint32_t XboxGraphics::draw_indexed_vertices(Cpu& cpu, std::ostream& log)
{
    if (cpu.eip == 0x2078f0 || cpu.eip == 0x20790d)
    {
        cpu.eip = prepare_indexed_draw(cpu, log);
        if (cpu.eip != 0x207923) return cpu.eip;
    }
    // BeginStateBig returns a reserved ring span, first after SetStateVB and
    // again after each published bulk segment of the same DrawIndexedVertices.
    const bool first = cpu.eip == 0x207923;
    const auto frame = cpu.r[5], ring = cpu.r[0];
    const auto topology = first ? cpu.rd32(frame + 8) : primitive;
    if (first) cpu.r[1] = topology;
    else cpu.r[3] = ring;
    const auto fallback = first ? 0x207926u : 0x207ab0u;
    const auto count = cpu.rd32(frame + 12), source = cpu.rd32(frame + 16);
    const uint64_t source_end = uint64_t(source) + uint64_t(count) * 2;
    if (!topology || topology > 10 || (first && primitive) || cpu.df || !guest_memory ||
        source_end > UINT32_MAX || (source < X86_MMIO_PAGE + 4096u && source_end > X86_MMIO_PAGE) ||
        ring != get || !push_bytes ||
        ring < push_base || cpu.rd32(frame - 8) != 0x214f90 || ring != cpu.rd32(0x214f90))
        return fallback;

    // Single-shot fast path: consume the entire DrawIndexedVertices call at
    // once without splitting into 1022-index bulk chunks or copying indices
    // into the write-only Xbox push buffer.
    if (!check_geometry && first && count <= 65535 && uint64_t(ring) + 16 <= uint64_t(push_base) + push_bytes &&
        !(source < ring + 16 && ring < source_end))
    {
        uint64_t start_cycles = 0;
        if (profile_end_ms) query_thread_cycles(&start_cycles);
        refresh_vertex_pages();
        primitive = topology;
        PackedSpan direct;
        if (count && !try_static_packed_draw(cpu, source, count, direct))
        {
            const auto visit_indices = [&](auto emit) {
                const auto* data = cpu.host(source);
                for (unsigned i = 0; i < count; ++i)
                {
                    uint16_t index;
                    std::memcpy(&index, data + i * 2, sizeof(index));
                    emit(index);
                }
            };
            if (!gather_packed_strip(cpu, count, false, visit_indices, UINT32_MAX, cpu.host(source), &direct))
            {
                if (primitive == 6 && count >= 3 && watch_texture_writes && vertices.empty() &&
                    normal_vertices.empty() && color_vertices.empty() && inline_data.empty() &&
                    strip_indices.empty() && !fragmented_strip)
                {
                    direct.indexed_source = source;
                    direct.count = count;
                }
                else
                {
                    if (!normal_vertices.empty() || !color_vertices.empty()) expand_packed_prefix();
                    vertices.reserve(vertices.size() + count);
                    visit_indices([&](uint32_t index) { fetch_array_vertex(cpu, index); });
                }
            }
        }
        if (profile_end_ms)
        {
            ++profile_sdk_draws;
            if (count >= 62) ++profile_sdk_long;
            if (!vertices.empty() || direct.indexed_source) ++profile_sdk_expanded;
        }
        finish_primitive(cpu, log, (direct.data || direct.static_vb || direct.indexed_source) ? &direct : nullptr);
        if (profile_end_ms)
        {
            profile_indexed_layouts[vertex_formats] += count & ~1u;
            uint64_t end_cycles;
            if (!start_cycles || !query_thread_cycles(&end_cycles))
                throw std::runtime_error("Unable to time native indexed draw");
            record_packed_cost(direct, end_cycles - start_cycles);
            profile_command_cycles += end_cycles - start_cycles;
        }
        cpu.wr32(ring, 0x417fc);
        cpu.wr32(ring + 4, topology);
        cpu.wr32(frame + 12, count / 2);
        return end_indexed_draw(cpu, ring + 8, log);
    }

    const unsigned alignment = first ? ((0u - (ring + 8)) >> 2) & 7 : 0;
    const bool bulk = first ? count >= 62 + alignment * 2 : count >= 1022;
    const unsigned prefix_words = bulk && alignment ? alignment - 1 : 0;
    const unsigned remainder = (count - 2 * prefix_words) % 1022;
    unsigned words = count / 2;
    if (bulk) words = first && remainder >= 62 ? ((remainder / 2 + 1) & ~15u) - 1 : 511;
    const unsigned consumed = bulk ? 2 * (prefix_words + words) : count;
    const unsigned span = (first ? 8 : 0) + (bulk ? alignment * 4 : 0) + 4 + words * 4 +
                          (bulk ? 0 : 8 + (count & 1) * 8);
    if (uint64_t(ring) + span > uint64_t(push_base) + push_bytes ||
        (source < ring + span && ring < source_end)) return fallback;

    uint64_t start_cycles = 0;
    if (profile_end_ms) query_thread_cycles(&start_cycles);
    refresh_vertex_pages();
    primitive = topology;
    const auto visit_indices = [&](auto emit) {
        // The complete source range was checked for wrap and MMIO above.
        const auto* data = cpu.host(source);
        for (unsigned i = 0; i < consumed; ++i)
        {
            uint16_t index;
            std::memcpy(&index, data + i * 2, sizeof(index));
            emit(index);
        }
    };
    PackedSpan direct;
    if (consumed && !gather_packed_strip(cpu, consumed, bulk, visit_indices, UINT32_MAX, cpu.host(source), &direct))
    {
        if (!normal_vertices.empty() || !color_vertices.empty()) expand_packed_prefix();
        vertices.reserve(vertices.size() + consumed);
        visit_indices([&](uint32_t index) { fetch_array_vertex(cpu, index); });
    }
    if (!bulk)
    {
        if (profile_end_ms)
        {
            ++profile_sdk_draws;
            if (!first) ++profile_sdk_long;
            if (!vertices.empty()) ++profile_sdk_expanded;
        }
        finish_primitive(cpu, log, direct.data ? &direct : nullptr);
    }
    if (profile_end_ms)
    {
        profile_indexed_layouts[vertex_formats] += consumed & ~1u;
        uint64_t end_cycles;
        if (!start_cycles || !query_thread_cycles(&end_cycles))
            throw std::runtime_error("Unable to time native indexed draw");
        record_packed_cost(direct, end_cycles - start_cycles);
        profile_command_cycles += end_cycles - start_cycles;
    }

    // Keep the command memory visible to the SDK. Geometry for this span was
    // already read from the caller, so the SDL renderer never decodes its copy.
    uint32_t cursor = ring;
    if (first)
    {
        cpu.wr32(cursor, 0x417fc);
        cpu.wr32(cursor + 4, topology);
        cursor += 8;
    }
    const auto copy_pairs = [&](uint32_t address, unsigned pairs) {
        cpu.wr32(cursor, 0x40001800u + (pairs << 18));
        if (pairs) std::memcpy(cpu.host(cursor + 4), cpu.host(address), pairs * 4);
        cursor += 4 + pairs * 4;
    };
    if (bulk && alignment) copy_pairs(source, prefix_words);
    cpu.wr32(frame + 8, cursor);
    const auto header = cursor;
    copy_pairs(source + prefix_words * 4, words);
    if (bulk)
    {
        // The last MMX iteration leaves the final 64 source bytes in MM0..7.
        const auto next_source = source + 2 * consumed;
        for (unsigned i = 0; i < 8; ++i) cpu.mm[i] = cpu.rd64(next_source - 64 + 8 * i);
        cpu.wr32(frame - 4, words);
        cpu.wr32(frame + 12, count - consumed);
        cpu.wr32(frame + 16, next_source);
        cpu.r[0] = cursor;
        cpu.r[1] = 0x214f90;
        cpu.r[2] = count - consumed;
        cpu.r[3] = header;
        cpu.r[6] = cpu.r[7] = next_source;
        get = cursor;
        cpu.wr32(0x214f90, get);
        cpu.push32(0x204);
        return reserve_indexed_span(cpu, 0x204, 0x207aae, log);
    }
    if (!first) cpu.wr32(frame - 4, 511);
    if (count & 1)
    {
        cpu.wr32(cursor, 0x41808);
        cpu.wr32(cursor + 4, cpu.rd16(source + words * 4));
        cursor += 8;
    }
    cpu.wr32(frame + 12, words);
    return end_indexed_draw(cpu, cursor, log);
}

uint32_t XboxGraphics::end_indexed_draw(Cpu& cpu, uint32_t cursor, std::ostream& log)
{
    cpu.r[1] = cpu.rd32(cpu.r[5] - 8);
    cpu.wr32(cursor, 0x417fc);
    cpu.wr32(cursor + 4, 0);
    cpu.r[0] = cpu.rd32(cpu.r[1] + 8);
    get = cursor + 8;
    cpu.r[7] = cpu.pop32();
    cpu.r[2] = cpu.r[0] & ~0x1800u;
    x86_compare_flags<4>(cpu, (cpu.r[0] >> 8) & 0x10u, 0u);
    cpu.r[6] = cpu.pop32();
    cpu.wr32(cpu.r[1], get);
    cpu.wr32(cpu.r[1] + 8, cpu.r[2]);
    cpu.r[3] = cpu.pop32();
    if (!cpu.zf)
    {
        // SetFence(1) returns to the SDK's normal frame teardown.
        cpu.push32(1);
        cpu.push32(0x207b41);
        const auto next = begin_fence(cpu, log);
        if (next != 0x207b41) return next;
    }
    cpu.r[4] = cpu.r[5];
    cpu.r[5] = cpu.pop32();
    const auto caller = cpu.pop32();
    cpu.r[4] += 12;
    return caller;
}

uint32_t XboxGraphics::draw_vertices(Cpu& cpu, std::ostream& log)
{
    // 0x207876 follows the SDK's array-state setup and ring reservation.
    const auto stack = cpu.r[4], ring = cpu.r[0];
    const auto topology = cpu.r[1] = cpu.rd32(stack + 16);
    const auto start = cpu.rd32(stack + 20), count = cpu.r[7], chunks = cpu.r[6];
    if (!count || !topology || topology > 10 || primitive || !guest_memory ||
        chunks != (count - 1) / 256 + 1 || chunks > 0x7ff || uint64_t(start) + count > 0x1000000 ||
        cpu.r[3] != 0x214f90 || ring != get || !push_bytes || ring < push_base ||
        uint64_t(ring) + 20 + 4 * chunks > uint64_t(push_base) + push_bytes)
        return 0x20787a;

    const auto start_cycles = profile_end_ms ? thread_cycles() : 0;
    refresh_vertex_pages();
    primitive = topology;
    const auto indices = [&](auto emit) {
        for (unsigned i = 0; i < count; ++i) emit(start + i);
    };
    PackedSpan direct;
    if (!try_static_array_draw(cpu, start, count, direct) &&
        !gather_packed_strip(cpu, count, false, indices, start, nullptr, &direct))
    {
        if (watch_texture_writes && !check_geometry && (primitive == 6 || primitive == 7 || primitive == 8) &&
            count >= 3 && count <= polygon_vertices && (primitive == 6 || count >= 4) &&
            vertices.empty() && inline_data.empty() && !fragmented_strip && (active_vertex_slots & 1u))
        {
            direct.deferred_array = true;
            direct.array_start = start;
            direct.count = count;
        }
        else
        {
            vertices.reserve(count);
            indices([&](uint32_t i) { fetch_array_vertex(cpu, i); });
        }
    }
    finish_primitive(cpu, log, (direct.data || direct.static_vb || direct.deferred_array) ? &direct : nullptr);
    if (profile_end_ms)
    {
        ++profile_sdk_arrays;
        const auto cycles = thread_cycles() - start_cycles;
        record_packed_cost(direct, cycles);
        profile_command_cycles += cycles;
    }

    cpu.wr32(ring, 0x417fc);
    cpu.wr32(ring + 4, topology);
    cpu.wr32(ring + 8, 0x40001810 + (chunks << 18));
    uint32_t cursor = ring + 12;
    for (unsigned i = 0; i < count; i += 256, cursor += 4)
        cpu.wr32(cursor, (start + i) | (((std::min)(count - i, 256u) - 1) << 24));
    cpu.wr32(cursor, 0x417fc);
    cpu.wr32(cursor + 4, 0);
    get = cursor + 8;
    cpu.wr32(0x214f90, get);
    cpu.r[0] = cursor - 16;
    cpu.r[1] = start + (chunks - 1) * 256;
    if (chunks > 1) cpu.r[2] = 0;
    return 0x2078d9;
}

uint32_t XboxGraphics::draw_user_vertices(Cpu& cpu, std::ostream& log)
{
    // 0x207794: the SDK has selected the source fields and reserved this
    // batch. Read its user-memory array directly into SDL's vertex input.
    const auto ring = cpu.r[0], frame = cpu.r[5], words = cpu.r[6];
    cpu.r[2] = words;
    const auto count = cpu.rd32(frame - 8), groups = cpu.rd32(frame - 4);
    const auto fields = cpu.rd32(frame - 16), source = cpu.rd32(frame + 8);
    const bool last = cpu.rd32(frame + 12) == 0;
    if (profile_end_ms && !reported_user_layout)
    {
        reported_user_layout = true;
        log << "Race user-memory layout: primitive " << primitive << ", count " << count << ", words " << words
            << ", groups " << groups << ", device 0x" << std::hex << cpu.r[7] << ", table 0x" << fields
            << ", source 0x" << source << ", ring 0x" << ring << ", consumer 0x" << get << std::dec;
        if (fields == 0x214f90 + 0xbd4 && groups <= 16)
            for (unsigned j = 0; j < groups; ++j)
                log << " (" << cpu.rd32(fields + j * 8) << ", " << int32_t(cpu.rd32(fields + j * 8 + 4)) << ")";
        log << ".\n";
    }
    if (!primitive || !count || !words || words > 0x7ff || !groups || groups > 16 ||
        fields != 0x214f90 + 0xbd4 || cpu.r[7] != 0x214f90 || cpu.df || ring != get ||
        !push_bytes || ring < push_base || uint64_t(ring) + 4 + words * 4 + (last ? 8 : 0) > uint64_t(push_base) + push_bytes)
        return 0x207796;

    unsigned components = 0;
    int64_t stride = 0, lowest = 0, highest = 0;
    struct FieldSpec { uint32_t length; int64_t step; };
    FieldSpec specs[16];
    for (unsigned j = 0; j < groups; ++j)
    {
        const auto length = cpu.rd32(fields + j * 8), skip = cpu.rd32(fields + j * 8 + 4);
        if (length > words) return 0x207796;
        components += length;
        lowest = (std::min)(lowest, stride);
        highest = (std::max)(highest, stride + length * 4);
        const int64_t step = int64_t(length) * 4 + int32_t(skip);
        specs[j] = {length, step};
        stride += step;
    }
    if (!components || uint64_t(components) * count != words) return 0x207796;
    const auto last_vertex = stride * (count - 1);
    lowest += source + (std::min)(int64_t(0), last_vertex);
    highest += source + (std::max)(int64_t(0), last_vertex);
    if (lowest < 0 || highest > UINT32_MAX || (lowest < X86_MMIO_PAGE + 4096u && highest > X86_MMIO_PAGE) ||
        (lowest < ring + 12 + words * 4 && highest > ring)) return 0x207796;
    const uint32_t source_end = uint32_t(source + stride * count);

    const auto start_cycles = profile_end_ms ? thread_cycles() : 0;
    const auto first = inline_data.size();
    inline_data.resize(first + words);
    auto* output = inline_data.data() + first;
    const bool contiguous = groups == 1 && stride == components * 4;
    if (contiguous) std::memcpy(output, cpu.host(source), words * 4);
    else
    {
        const uint8_t* src_low = cpu.host(uint32_t(lowest));
        int64_t offset = int64_t(source) - lowest;
        for (unsigned i = 0; i < count; ++i)
            for (unsigned j = 0; j < groups; ++j)
            {
                const auto length = specs[j].length;
                std::memcpy(output, src_low + offset, length * 4);
                output += length;
                offset += specs[j].step;
            }
    }
    if (check_geometry)
    {
        cpu.wr32(ring, 0x40001818 + (words << 18));
        std::memcpy(cpu.host(ring + 4), inline_data.data() + first, words * 4);
    }
    const auto tail = ring + 4 + words * 4;
    if (contiguous && words >= 128)
    {
        const auto lead = ((0u - (ring + 4)) >> 2) & 7;
        const auto vector_end = source + (lead + ((words - lead) & ~15u)) * 4;
        for (unsigned i = 0; i < 8; ++i) cpu.mm[i] = cpu.rd64(vector_end - 64 + i * 8);
        cpu.r[1] = words * 4;
        cpu.r[2] = words - lead;
        cpu.wr32(frame + 16, ring + 4);
    }
    else
    {
        cpu.r[1] = cpu.r[2] = 0;
        cpu.r[6] = source_end;
        cpu.wr32(frame + 16, tail);
    }
    cpu.wr32(frame + 8, source_end);
    cpu.r[0] = tail;
    if (last)
    {
        finish_primitive(cpu, log);
        if (profile_end_ms) ++profile_sdk_user;
        cpu.wr32(tail, 0x417fc);
        cpu.wr32(tail + 4, 0);
    }
    get = tail + (last ? 8 : 0);
    cpu.wr32(0x214f90, get);
    if (profile_end_ms) profile_command_cycles += thread_cycles() - start_cycles;
    return 0x207805;
}

uint32_t XboxGraphics::end_primitive(Cpu& cpu, std::ostream& log)
{
    // D3DDevice_End has reserved space and all preceding vertex writes are visible.
    const auto ring = cpu.r[0];
    cpu.wr32(ring, 0x417fc);
    if (!primitive || cpu.r[6] != 0x214f90 || ring != get || !push_bytes ||
        ring < push_base || uint64_t(ring) + 8 > uint64_t(push_base) + push_bytes)
        return 0x207c49;
    const auto start_cycles = profile_end_ms ? thread_cycles() : 0;
    finish_primitive(cpu, log);
    if (profile_end_ms)
    {
        ++profile_sdk_immediate;
        profile_command_cycles += thread_cycles() - start_cycles;
    }
    cpu.wr32(ring + 4, 0);
    get = ring + 8;
    cpu.wr32(0x214f90, get);
    return 0x207c50;
}

void XboxGraphics::finish_primitive(Cpu& cpu, std::ostream& log, const PackedSpan* direct)
{
    ++completed_draw_count;
    unpack_inline_vertices(cpu);
    if (profile_end_ms)
    {
        ++profile_draws;
        const auto normals = !normal_vertices.empty() && !strip_indices.empty() ? strip_indices.size() : normal_vertices.size();
        const auto colors = !color_vertices.empty() && !strip_indices.empty() ? strip_indices.size() : color_vertices.size();
        if (direct)
        {
            const auto n = strip_indices.empty() ? direct->count : strip_indices.size();
            profile_vertices += n;
            if (!direct->indexed_source && !direct->deferred_array) (direct->normal ? profile_normal_vertices : profile_color_vertices) += n;
        }
        profile_vertices += vertices.size() + colors + normals;
        profile_normal_vertices += normals;
        profile_color_vertices += colors;
    }
    if (primitive == 6 || primitive == 7 || primitive == 8) draw_textured_vertices(cpu, log, direct);
    else draw_quad_strip(cpu, log);
    primitive = 0;
    strip_indices.clear();
    color_vertices.clear();
    normal_vertices.clear();
    fragmented_strip = false;
    reference_vertices.clear();
    vertices.clear();
}

void XboxGraphics::unpack_inline_vertices(Cpu& cpu)
{
    if (inline_data.empty()) return;
    if (!vertices.empty() || !(vertex_formats[0] & 0xf0)) cpu.stop(cpu.eip, "Xbox inline vertex layout");
    struct SlotDesc { uint32_t slot, format, size, words; uint8_t kind; };
    SlotDesc slots[16];
    unsigned slot_count = 0, vertex_words = 0;
    for (auto active = active_vertex_slots; active; active &= active - 1)
    {
        unsigned long slot;
        _BitScanForward(&slot, active);
        const auto format = vertex_formats[slot], size = vertex_sizes[slot];
        if (!size) cpu.stop(cpu.eip, "Xbox vertex attribute format");
        if (size % 4) cpu.stop(cpu.eip, "Xbox subword inline vertex packing");
        const auto type = format & 15;
        uint8_t kind = 0;
        if (type == 2 && size == 16) kind = 4;
        else if (type == 2 && size == 12) kind = 3;
        else if (type == 2 && size == 8) kind = 2;
        else if (type == 0 && size == 4) kind = 5;
        slots[slot_count++] = {slot, format, size, size / 4, kind};
        vertex_words += size / 4;
    }
    const size_t total = inline_data.size();
    if (!vertex_words || (total % vertex_words) != 0) cpu.stop(cpu.eip, "Xbox truncated inline vertex");
    const size_t vcount = total / vertex_words;
    vertices.resize(vcount);
    const uint32_t* src = inline_data.data();
    constexpr float inv255 = 1.f / 255.f;
    Vertex cur = vertex_attributes;
    for (size_t vi = 0; vi < vcount; ++vi)
    {
        for (unsigned si = 0; si < slot_count; ++si)
        {
            const auto& d = slots[si];
            auto& attr = cur[d.slot];
            switch (d.kind)
            {
            case 4:
                std::memcpy(attr.data(), src, 16);
                break;
            case 3:
                std::memcpy(attr.data(), src, 12);
                attr[3] = 1.f;
                break;
            case 2:
                std::memcpy(attr.data(), src, 8);
                attr[2] = 0.f;
                attr[3] = 1.f;
                break;
            case 5:
            {
                const uint32_t w = *src;
                attr = {float((w >> 16) & 255u) * inv255, float((w >> 8) & 255u) * inv255,
                        float(w & 255u) * inv255, float(w >> 24) * inv255};
                break;
            }
            default:
                read_attribute(attr, d.format, src, d.size);
                break;
            }
            src += d.words;
        }
        vertices[vi] = cur;
    }
    vertex_attributes = cur;
    inline_data.clear();
}
