#include "xbox/us_data.h"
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
    uint32_t first, last; // inclusive US file offsets
    uint32_t low, high;   // inclusive original operand values
    int32_t delta;
    uint32_t stride;
};

#include "us_data.inc"
}

void relocate_us_data(std::vector<uint8_t>& xbe)
{
    if (xbe.size() != 0x7af000)
        throw std::runtime_error("Unexpected US executable size");

    // Repack .rdata in the order the translation expects. Section names
    // come from the US file header. Empty slots remain zero.
    std::vector<uint8_t> rdata(0x38bc4);
    for (const auto& piece : rdata_pieces)
        std::memcpy(rdata.data() + piece.destination, xbe.data() + piece.source, piece.size);
    std::memcpy(xbe.data() + 0x28d000, rdata.data(), rdata.size());
    std::memset(xbe.data() + 0x2c6000 + 0x152dc8, 0, 4); // unused US menu pointer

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
