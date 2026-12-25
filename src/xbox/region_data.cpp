#include "xbox/region_data.h"
#include <cstring>
#include <stdexcept>

namespace
{
struct DataCopy
{
    uint32_t destination, source, size;
};

struct Relocation
{
    uint32_t first, last; // inclusive file offsets
    uint32_t low, high;   // inclusive original operand values
    int32_t delta;
    uint32_t stride;
};

namespace us
{
#include "us_data.inc"
}

namespace japan
{
#include "jp_data.inc"
}

// Both releases use the same file offsets.
constexpr uint32_t rdata_offset = 0x28d000, data_offset = 0x2c6000;

template <size_t count>
void repack_rdata(std::vector<uint8_t>& xbe, const std::vector<uint8_t>& original, const DataCopy (&pieces)[count])
{
    // Repack .rdata in the order the translation expects. Section names
    // come from the disc's file header. Empty slots remain zero.
    std::vector<uint8_t> rdata(0x38bc4);
    for (const auto& piece : pieces)
        std::memcpy(rdata.data() + piece.destination, original.data() + piece.source, piece.size);
    std::memcpy(xbe.data() + rdata_offset, rdata.data(), rdata.size());
}

template <size_t count>
void relocate(std::vector<uint8_t>& xbe, const Relocation (&relocations)[count])
{
    // Rules may overlap in file offsets. Match against an immutable copy
    // so a relocated address cannot be adjusted again by a later rule.
    const auto source = xbe;
    for (const auto& rule : relocations)
    {
        for (uint32_t offset = rule.first; offset <= rule.last; offset += rule.stride)
        {
            uint32_t value;
            std::memcpy(&value, source.data() + offset, sizeof(value));
            if (value >= rule.low && value <= rule.high)
            {
                value += rule.delta;
                std::memcpy(xbe.data() + offset, &value, sizeof(value));
            }
        }
    }
}
}

void relocate_us_data(std::vector<uint8_t>& xbe)
{
    if (xbe.size() != 0x7af000)
        throw std::runtime_error("Unexpected US executable size");
    repack_rdata(xbe, std::vector<uint8_t>(xbe), us::rdata_pieces);
    std::memset(xbe.data() + data_offset + 0x152dc8, 0, 4); // unused US menu pointer
    relocate(xbe, us::relocations);
}

void relocate_japanese_data(std::vector<uint8_t>& xbe)
{
    if (xbe.size() != 0x7af000)
        throw std::runtime_error("Unexpected Japanese executable size");
    const auto original = xbe;
    repack_rdata(xbe, original, japan::rdata_pieces);
    // Japan orders its dealers differently. The translated code and the car
    // mods index them in the European order.
    for (const auto& piece : japan::data_pieces)
        std::memcpy(xbe.data() + piece.destination, original.data() + piece.source, piece.size);
    relocate(xbe, japan::relocations);
}
