#include "qol/xbox_qol.h"
#include "cpu.h"
#include <array>

namespace
{
constexpr uint16_t mustang_gt390 = 28, charger = 16, akio = 100;

void holiday_catalog(Cpu& c, uint32_t list)
{
    // 0x79ab0 has built a private manufacturer list. Both the initial selector
    // and its post-race reconstruction expect parallel model and unlock arrays.
    constexpr std::array<uint16_t, 3> cars{mustang_gt390, charger, akio};
    for (uint32_t i = 0; i < 351; ++i)
    {
        c.wr16(list + 6 + i * 2, i < cars.size() ? cars[i] : 0xffff);
        c.wr16(list + 0x2c4 + i * 2, i < cars.size() ? 1 : 0);
    }
}

void prefer_green_castle(Cpu& c, uint32_t menu)
{
    // 0x80daa loads the first map from slot zero even before reading the
    // cursor. Move Green Castle Pass Reverse to the front of this menu only.
    if (!menu) return;
    const auto count = c.rd32(menu + 0xfc);
    if (count > 30) return;
    const auto slots = menu + 0x84;
    for (uint32_t i = 0; i < count; ++i)
    {
        if (c.rd32(slots + 4 * i) != 19) continue;
        for (; i; --i) c.wr32(slots + 4 * i, c.rd32(slots + 4 * (i - 1)));
        c.wr32(slots, 19);
        break;
    }
}
}

void XboxQol::install_christmas_mode(Cpu& c)
{
    // Body slots read by the original loader (0x3eb00), showroom and race
    // renderers. The holiday meshes use textures already in each car's pack.
    for (uint32_t lod = 0; lod < 3; ++lod)
    {
        constexpr uint32_t wind[]{0x2576, 0x2584, 0x2585};
        constexpr uint32_t dragon[]{0x1f2f, 0x1f41, 0x1f42};
        const auto body = 0x3e406cu + lod * 0x28;
        c.wr32(body + mustang_gt390 * 0xec, wind[lod]);
        c.wr32(body + charger * 0xec, dragon[lod]);
    }

    // The EU disc still requests jbel_loop.adx on course 18 but omits
    // the file. Use its race08.adx entry, including the matching mix level.
    c.wr32(0x29b408, c.rd32(0x29b3d8));
    c.wr32(0x29b40c, c.rd32(0x29b3dc));
}

void XboxQol::observe_akio_artwork(Cpu& c)
{
    if (c.eip != 0x9b0be && c.eip != 0x9b0de) return;

    // A.K.I.O.'s original logo and thumbnail point to sprites 0x450c/d
    // in spr_christmas. Pair its lifetime with the normal car logo pack.
    // Reuse the pending RET 4 and its argument for the companion request.
    if (c.rd32(c.r[4] + 4) == 0x10a)
    {
        c.wr32(c.r[4] + 4, 0x13d);
        c.r[1] = 0x5241c0;
        c.eip = c.eip == 0x9b0be ? 0x9b0b0 : 0x9b0d0;
    }
}

void XboxQol::observe_christmas_mode(Cpu& c)
{
    switch (c.eip)
    {
    case 0x84e80:
    case 0x8d120:
    case 0x87e8f:
    case 0x8af3c:
    case 0x8d280:
    case 0x8d28c:
    case 0x8db49:
    case 0x8cd60:
        break;
    default:
        return;
    }

    // Quick Battle, Single Race, one player. Leave garage and Career data alone.
    if (c.rd32(0x5235bc) != 6 || c.rd32(0x52326c) != 0 || c.rd32(0x523270) != 1)
        return;
    switch (c.eip)
    {
    case 0x84e80:
        // Only the manufacturer grid (step 0) stops and frees the main menu
        // music. The car picker opens without it, so take that same branch.
        if (c.rd32(c.r[1] + 8) == 5 && c.rd32(c.r[1] + 0x10) == 7) c.eip = 0x84fe3;
        break;
    case 0x8d120:
    {
        const auto ctrl = c.r[1];
        if (c.rd32(ctrl + 8) != 5 || c.rd32(ctrl + 0x28) != 1) return;
        const auto step = c.rd32(ctrl + 0x10);
        if (step == 0)
        {
            // Skip the manufacturer grid and open the stock car picker (0x8b840).
            c.wr32(ctrl + 0x34, 0);
            c.wr32(ctrl + 0x3c, 0xffffffff);
            c.wr32(ctrl + 0x44, 1); // White base for the Wind livery.
            c.wr32(ctrl + 0x10, 7);
        }
        else if (step == 9 && c.rd32(ctrl + 0x18) == 1)
        {
            // Back goes to the player count menu, with the usual fade and cleanup.
            c.wr32(ctrl + 8, 14);
            c.wr32(ctrl + 0xc, 3);
        }
        break;
    }
    case 0x87e8f:
    {
        // The holiday artwork is multiplied by the paint color. Start on
        // white when moving between models, leaving manual color changes intact.
        const auto menu = c.r[6];
        const auto row = c.rd32(menu + 0x4e4);
        const auto model = c.rd16(c.rd32(menu + 0x88) + 6 + row * 2);
        const auto color = model == mustang_gt390 ? 1u : model == charger ? 2u : 0u;
        c.wr32(menu + 0x4e8, color);
        c.wr32(menu + 0x48, color);
        c.r[5] = color; // Previous color compared after the preview load at 0x87f91.
        break;
    }
    case 0x8d280:
        // A.K.I.O. has no retail maker. Use the same valid base row on re-entry.
        c.wr32(c.r[6] + 0x34, 0);
        break;
    case 0x8af3c:
    case 0x8d28c:
        holiday_catalog(c, c.rd32(c.r[4] + 4));
        break;
    case 0x8db49:
        prefer_green_castle(c, c.r[0]);
        break;
    case 0x8cd60:
        // Keep the retail reverse preview/map. Course 18 has the same route
        // as 25 but loads the decorated course18 scenery through 0x1496a0.
        if (c.rd32(0x5235cc) == 25) c.wr32(0x5235cc, 18);
        break;
    }
}
