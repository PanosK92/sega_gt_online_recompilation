#include "xbox/region_disc.h"
#include "xbox/region_data.h"
#include <cstring>
#include <stdexcept>

namespace
{
struct Branch
{
    uint32_t offset;
    int32_t displacement;
};

struct Selection
{
    uint32_t offset;
    uint16_t length;
    uint8_t index;
};

// Distances from a release's own layout to the translated European one.
struct Layout
{
    uint32_t code, data; // sections up to .rdata, then .data onwards
    uint32_t text_growth, rdata_shrink;
    uint32_t image_size, tls;
};

constexpr Layout us_layout{0x18e0, 0x18c0, 0x18e0, 16, 0x18c0, 0x18d0};
constexpr Layout japanese_layout{0x1d60, 0x1d40, 0x1d70, 40, 0x1d40, 0x1d38};

#include "translated_switches.inc"

void install_switches(uint8_t* text, uint32_t base, uint32_t size)
{
    // Instructions run from the AOT translation. Only its indirect branches
    // and case selectors read the original .text address range as data.
    std::memset(text, 0, size);
    for (const auto& branch : branches)
    {
        if (branch.offset > size - 4)
            throw std::runtime_error("Translated Xbox switch exceeds the disc's text section");
        const uint32_t target = base + branch.offset + branch.displacement;
        std::memcpy(text + branch.offset, &target, sizeof(target));
    }
    for (const auto& selection : selections)
    {
        if (selection.offset + selection.length > size)
            throw std::runtime_error("Translated Xbox case map exceeds the disc's text section");
        std::memset(text + selection.offset, selection.index, selection.length);
    }
}
}

void prepare_region_image(std::vector<uint8_t>& xbe, XboxRegion region)
{
    if (region == XboxRegion::europe)
        return;
    const bool japan = region == XboxRegion::japan;
    const auto& layout = japan ? japanese_layout : us_layout;
    if (japan) relocate_japanese_data(xbe);
    else relocate_us_data(xbe);
    auto read = [&](size_t offset)
    {
        uint32_t value;
        std::memcpy(&value, xbe.data() + offset, sizeof(value));
        return value;
    };
    auto write = [&](size_t offset, uint32_t value)
    {
        std::memcpy(xbe.data() + offset, &value, sizeof(value));
    };

    const auto base = read(0x104);
    const auto sections = read(0x120) - base;
    install_switches(xbe.data() + read(sections + 12), read(sections + 4), read(sections + 16));

    // The translation and all native services use the European virtual layout.
    // Keep the disc's file offsets, names and certificate, including for lazy section loads.
    write(0x10c, read(0x10c) + layout.image_size); // image size
    write(0x128, 0x18b40c ^ 0xa8fc57ab); // translated entry
    write(0x12c, read(0x12c) + layout.tls); // TLS directory
    write(0x158, 0x29a660 ^ 0x5b6d40b6); // kernel import table

    // Relocation changes which boundary pages are shared. Reserve fresh
    // two-byte page counters in the padding between the headers and .text.
    const auto header_size = read(0x108);
    uint32_t next = base + header_size;
    uint32_t last_page = 0;
    auto page_ref = [&](uint32_t address)
    {
        const auto page = address >> 12;
        if (page != last_page)
        {
            last_page = page;
            next += 2;
        }
        return next - 2;
    };
    for (uint32_t i = 0; i < read(0x11c); ++i)
    {
        const auto header = sections + i * 56;
        if (i == 0)
            write(header + 8, read(header + 8) + layout.text_growth); // .text
        else
            write(header + 4, read(header + 4) + (i <= 13 ? layout.code : layout.data));
        if (i == 13) // .rdata is slightly larger outside Europe
        {
            write(header + 8, read(header + 8) - layout.rdata_shrink);
            write(header + 16, read(header + 16) - layout.rdata_shrink);
        }
        const auto start = read(header + 4);
        write(header + 28, page_ref(start));
        write(header + 32, page_ref(start + read(header + 8) - 1));
    }
    if (next > read(sections + 4))
        throw std::runtime_error("Xbox section counters exceed header space");
    std::memset(xbe.data() + header_size, 0, next - base - header_size);
    write(0x108, next - base);
}
