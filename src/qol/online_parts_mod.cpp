#include "qol/xbox_qol.h"
#include "xbox/career_state.h"
#include "xbox/memory.h"
#include <algorithm>
#include <array>
#include <ostream>
#include <string>

namespace
{
struct PartMessageOverride
{
    uint32_t id;
    const char16_t* text;
};

constexpr PartMessageOverride k_english_part_messages[] = {
    // Garage & setup labels
    {629, u"Transmission"},
    {630, u"Tires"},
    {633, u"Semi-Racing"},
    {635, u"Racing"},
    {636, u"Circuit Spec"},
    {637, u"Sport"},
    {639, u"Street"},
    {640, u"Sport"},
    {641, u"Long-Ratio"},
    {642, u"Close-Ratio"},
    {643, u"Standard"},
    {645, u"Semi-Hard"},
    {646, u"GT Spec"},
    {647, u"Works Spec"},

    // Online prize / unlock notification labels
    {654, u"Suspension (Works Spec)"},
    {655, u"Tires (Works Spec)"},
    {656, u"Brakes (Works Spec)"},
    {657, u"Turbine (Works Spec)"},
    {658, u"Tuned ROM (Works Spec)"},
    {659, u"Stabilizer (Hard)"},
    {660, u"Flywheel (Racing)"},

    // Parts Shop / Garage category headings
    {734, u"Transmission"},
    {735, u"Brakes"},
    {737, u"Muffler / Intake"},
    {744, u"Tires"},
    {745, u"Transmission"},
    {754, u"Ride Height"},
    {758, u"Brakes"},
    {759, u"Weight Reduction"},
    {760, u"Muffler / Intake"},
    {761, u"NA Tune"},
    {767, u"Tires"},
    {768, u"Transmission"},
    {771, u"Stabilizer"},
    {772, u"Flywheel"},

    // Parts Shop & Tuning descriptions
    {773, u"Tune spring stiffness for sharper turn-in and chassis stability."},
    {774, u"Increase camber for higher cornering grip at the cost of tire wear."},
    {775, u"Raise turbo boost pressure for extra power with higher engine wear."},
    {776, u"Close-ratio gears sharpen acceleration, long-ratio raises top speed."},
    {777, u"Higher-flow intake and exhaust cut backpressure to boost power."},
    {778, u"Strip chassis weight to sharpen acceleration, braking, and handling."},
    {779, u"Remap fuel, ignition, and boost curves for stronger all-round output."},
    {780, u"Upgrade cams and internals for high-revving naturally aspirated power."},
    {781, u"Add a turbocharger kit to convert a naturally aspirated engine."},
    {782, u"Upgrade springs and dampers for flatter body control and corner grip."},
    {783, u"Upgrade calipers and rotors for shorter stops and finer control."},
    {784, u"Higher-grip compounds raise cornering speed, launch traction, and braking."},
    {785, u"Cool charged intake air to increase density and sustain turbo power."},
    {786, u"Install higher-flow turbochargers for major torque and peak power."},
    {787, u"Restore worn engine and chassis parts back to factory performance."},
    {788, u"Smooth intake and exhaust ports to boost airflow and high-RPM power."},
    {789, u"Control wheel slip to put power down cleanly exiting corners."},
    {790, u"Stiffer anti-roll bars cut body roll for crisper direction changes."},
    {791, u"A lighter flywheel lowers inertia for snappier throttle response."},

    // Parts Shop tier labels
    {799, u"Semi-Racing"},
    {801, u"Racing"},
    {802, u"Circuit Spec"},
    {803, u"Sport"},
    {805, u"Stage 1"},
    {806, u"Stage 2"},
    {807, u"Stage 3"},
    {808, u"Stage 4"},
    {809, u"Street"},
    {810, u"Sport"},
    {811, u"Long-Ratio"},
    {812, u"Close-Ratio"},
    {813, u"Standard"},
    {814, u"Stage 1"},
    {819, u"1-Way"},
    {820, u"2-Way"},
    {821, u"1.5-Way"},
    {823, u"Semi-Hard"},
    {824, u"GT Spec"},
    {825, u"Works Spec"},
    {826, u"Adjust engine torque delivery."},
    {827, u"Adjust chassis ride height."},
    {828, u"Adjust chassis ride height."},
    {829, u"Ride Height"},
    {830, u"GT Spec"},
    {831, u"Works Spec"},

    // Post-race unlock popup categories & tiers
    {841, u"Transmission"},
    {842, u"Brakes"},
    {844, u"Muffler / Intake"},
    {851, u"Tires"},
    {852, u"Transmission"},
    {855, u"Flywheel"},
    {858, u"Semi-Racing"},
    {860, u"Racing"},
    {861, u"Circuit Spec"},
    {862, u"Sport"},
    {864, u"Stage 1"},
    {865, u"Stage 2"},
    {866, u"Stage 3"},
    {867, u"Stage 4"},
    {868, u"Street"},
    {869, u"Sport"},
    {870, u"Long-Ratio"},
    {871, u"Close-Ratio"},
    {872, u"Standard"},
    {873, u"Stage 1"},
    {875, u"GT Spec"},
    {876, u"Works Spec"},
};

constexpr std::array<uint32_t, 13> k_custom_tier_message_ids = {
    646, 647, 654, 655, 656, 657, 658, 824, 825, 830, 831, 875, 876,
};

constexpr std::array<int16_t, 19> k_stock_first_season_parts = {
    -1, -1, -1, -1, 0, -1, -1, 2, -1, -1, -1, -1, 11, 8, -1, -1, -1, -1, -1,
};

constexpr std::array<int16_t, 19> k_stock_second_season_parts = {
    -1, 12, -1, 5, -1, 9, -1, 1, -1, 3, -1, -1, -1, -1, -1, -1, -1, -1, -1,
};

// Rebalanced 19-part campaign curve (12 Career + 7 Xbox Live Online parts in strict strength order):
// First Season (0x43ae5c, 10 unlocks across Seasons 1..6):
//   S1 [2]  Stabilizer (Hard)        [bit 18]  S2 [4]  Suspension (Racing)      [bit 0]
//   S2 [5]  Flywheel (Racing)        [bit 19]  S3 [7]  Brakes (Racing)          [bit 2]
//   S3 [9]  Tuned ECU (Works Spec)   [bit 17]  S4 [12] Tires (Racing)           [bit 11]
//   S5 [13] Exhaust & Intake (Racing)[bit 8]   S5 [15] Suspension (Circuit Spec)[bit 1]
//   S5 [17] Brakes (Super Racing)    [bit 3]   S6 [18] Tires (Super Racing)     [bit 12]
constexpr std::array<int16_t, 19> k_rebalanced_first_season_parts = {
    -1, -1, 18, -1, 0, 19, -1, 2, -1, 17, -1, -1, 11, 8, -1, 1, -1, 3, 12,
};

// Second Season (0x43ae84, 6 unlocks across Stages 1..5; Event Races 0x2b/0x2c/0x2e keep bits 6/10/7):
//   St1 [1]  Weight Reduction (Stage 4) [bit 5]   St2 [3]  Exhaust & Intake (Super Racing)[bit 9]
//   St2 [6]  Brakes (Works Spec)        [bit 15]  St3 [9]  Suspension (Works Spec)        [bit 13]
//   St4 [13] Tires (Works Spec)         [bit 14]  St5 [17] Turbine (Works Spec)           [bit 16]
constexpr std::array<int16_t, 19> k_rebalanced_second_season_parts = {
    -1, 5, -1, 9, -1, -1, 15, -1, -1, 13, -1, -1, -1, 14, -1, -1, -1, 16, -1,
};

std::u16string read_guest_u16(Cpu& c, uint32_t addr)
{
    std::u16string out;
    if (!addr) return out;
    for (uint32_t i = 0; i < 512u; ++i)
    {
        const uint16_t ch = c.rd16(addr + i * 2u);
        if (ch == 0) break;
        out.push_back(static_cast<char16_t>(ch));
    }
    return out;
}

void replace_all_u16(std::u16string& s, const std::u16string& from, const std::u16string& to)
{
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::u16string::npos)
    {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}
} // namespace

void XboxQol::apply_online_upgrade_parts_message_pointers(Cpu& c, bool enable)
{
    if (!online_parts_msg_table || online_parts_msg_slots.empty())
        return;
    const uint32_t current_table = c.rd32(0x0045b6a8u);
    if (current_table != online_parts_msg_table)
        return;
    for (const auto& slot : online_parts_msg_slots)
    {
        c.wr32(online_parts_msg_table + slot.id * 4u, enable ? slot.patched_ptr : slot.orig_ptr);
    }
    online_parts_msg_applied = enable;
}

void XboxQol::sync_online_upgrade_parts_messages(Cpu& c, XboxVirtualMemory& memory, unsigned console_language, std::ostream& log)
{
    const uint32_t table = c.rd32(0x0045b6a8u);
    if (!table)
        return;

    bool enable = true;
    {
        std::lock_guard guard(lock);
        enable = settings.enable_online_upgrade_parts;
    }

    if (table != online_parts_msg_table || console_language != online_parts_msg_lang || online_parts_msg_slots.empty())
    {
        std::vector<std::pair<uint32_t, std::u16string>> strings;
        if (console_language == 1u)
        {
            strings.reserve(std::size(k_english_part_messages));
            for (const auto& entry : k_english_part_messages)
            {
                strings.emplace_back(entry.id, std::u16string(entry.text));
            }
        }
        else
        {
            strings.reserve(k_custom_tier_message_ids.size());
            for (uint32_t id : k_custom_tier_message_ids)
            {
                const uint32_t ptr = c.rd32(table + id * 4u);
                std::u16string text = read_guest_u16(c, ptr);
                if (text.empty()) continue;
                const std::u16string before = text;
                replace_all_u16(text, u"(Custom1)", u" (GT Spec)");
                replace_all_u16(text, u"(Custom2)", u" (Works Spec)");
                replace_all_u16(text, u"Custom1", u"GT Spec");
                replace_all_u16(text, u"Custom2", u"Works Spec");
                if (text != before)
                    strings.emplace_back(id, std::move(text));
            }
        }

        uint32_t total_bytes = 0;
        for (const auto& [id, text] : strings)
        {
            total_bytes += uint32_t(((text.size() + 1u) * 2u + 3u) & ~size_t(3));
        }

        if (total_bytes > 0)
        {
            if (online_parts_msg_pool)
            {
                memory.free_pool(c, online_parts_msg_pool);
                online_parts_msg_pool = 0;
            }
            online_parts_msg_pool = memory.allocate_pool(c, total_bytes);
            online_parts_msg_slots.clear();
            if (online_parts_msg_pool)
            {
                uint32_t cursor = online_parts_msg_pool;
                for (const auto& [id, text] : strings)
                {
                    const size_t bytes = (text.size() + 1u) * 2u;
                    std::memcpy(c.host(cursor), text.c_str(), bytes);
                    PatchedMessageSlot slot;
                    slot.id = id;
                    slot.orig_ptr = c.rd32(table + id * 4u);
                    slot.patched_ptr = cursor;
                    online_parts_msg_slots.push_back(slot);
                    cursor += uint32_t((bytes + 3u) & ~size_t(3));
                }
            }
        }
        online_parts_msg_table = table;
        online_parts_msg_lang = console_language;
    }

    apply_online_upgrade_parts_message_pointers(c, enable);
    if (enable && !online_parts_msg_slots.empty())
    {
        log << "Applied " << online_parts_msg_slots.size()
            << " upgraded part names and descriptions at 0x"
            << std::hex << table << std::dec << ".\n" << std::flush;
    }
}

void XboxQol::observe_online_upgrade_parts(Cpu& c, std::ostream& log)
{
    bool enabled = true;
    {
        std::lock_guard guard(lock);
        enabled = settings.enable_online_upgrade_parts;
    }

    // Keep message table synced if the user toggled the setting live.
    if (online_parts_msg_table && online_parts_msg_applied != enabled)
    {
        apply_online_upgrade_parts_message_pointers(c, enabled);
    }

    // 1. Official Race completion handler (0x128e40): patch unlock tables in RAM before lookup.
    if (c.eip == 0x128e40)
    {
        const auto& first_table = enabled ? k_rebalanced_first_season_parts : k_stock_first_season_parts;
        const auto& second_table = enabled ? k_rebalanced_second_season_parts : k_stock_second_season_parts;
        for (uint32_t i = 0; i < 19u; ++i)
        {
            c.wr16(0x0043ae5cu + i * 2u, static_cast<uint16_t>(first_table[i]));
            c.wr16(0x0043ae84u + i * 2u, static_cast<uint16_t>(second_table[i]));
        }
        return;
    }

    // 2. Parts Shop availability builder (0x1151b0): retroactively grant bits for already-cleared Official Races.
    if (c.eip == 0x1151b0)
    {
        if (!enabled)
            return;

        // 0x115222 and 0x115302 test bits 0..19 while building the offers.
        // The existing return hooks restore the player's own unlocks.
        uint32_t earned_mask = unlock_everything ? 0xfffffu : 0u;
        for (uint32_t i = 0; !unlock_everything && i < 19u; ++i)
        {
            const uint8_t first_place = c.rd8(0x004e4333u + i);
            if (first_place >= 1u && first_place <= 3u && k_rebalanced_first_season_parts[i] >= 0)
            {
                earned_mask |= (1u << static_cast<unsigned>(k_rebalanced_first_season_parts[i]));
            }
            const uint8_t second_place = c.rd8(0x004e4373u + i);
            if (second_place >= 1u && second_place <= 3u && k_rebalanced_second_season_parts[i] >= 0)
            {
                earned_mask |= (1u << static_cast<unsigned>(k_rebalanced_second_season_parts[i]));
            }
        }

        if (earned_mask)
        {
            online_parts_saved_mask = c.rd32(0x004e4464u);
            online_parts_mask_overridden = true;
            c.wr32(0x004e4464u, online_parts_saved_mask | earned_mask);
        }
        return;
    }

    // 3. Return from 0x1151b0 (0x116ba0 / 0x117e66): restore original save bitmask cleanly.
    if (c.eip == 0x116ba0 || c.eip == 0x117e66)
    {
        // The new shop (ESI=0) applies a separate sequential purchase
        // check at 0x11550f for Weight Reduction (EDI=2). Its installer
        // at 0x4b579 applies all stages up to the one purchased.
        if (unlock_everything && c.eip == 0x116ba0 && c.r[6] == 0 && c.r[7] == 2)
        {
            const auto slot = c.rd16(0x4e448a);
            if (slot < c.rd16(0x4e4488) && slot < 351)
            {
                const uint32_t stage = c.rd8(0x4e448c + slot * 0x2a0 + 0x235);
                for (uint32_t i = stage; i < 4; ++i)
                    c.wr32(c.r[0] + 4 * i, 0);
            }
        }
        if (online_parts_mask_overridden)
        {
            c.wr32(0x004e4464u, online_parts_saved_mask);
            online_parts_mask_overridden = false;
        }
        (void)log;
        return;
    }
}

void XboxQol::observe_unrestricted_upgrades(Cpu& c)
{
    // Restore original per-car restriction flags on any return from parts_shop_category_catalog (0x1149d0).
    if (c.eip == 0x114cf9 || c.eip == 0x1192a1 || c.eip == 0x1195bf)
    {
        if (unrestricted_upgrades_overridden)
        {
            c.wr8(unrestricted_upgrades_flags_addr, unrestricted_upgrades_saved_flags);
            unrestricted_upgrades_overridden = false;
        }
        return;
    }

    // 0x114c90 calls 0x1149d0 via an in-page jump when dialog state is 0xf and shop mode != 3.
    if (c.eip == 0x114c90)
    {
        if (c.rd32(c.r[1] - 0x204u) == 3u || c.rd32(c.r[1] - 0x20cu) != 0xfu)
            return;
    }

    bool enabled = false;
    {
        std::lock_guard guard(lock);
        enabled = settings.unrestricted_upgrades;
    }
    if (!enabled || unrestricted_upgrades_overridden)
        return;

    // Active garage slot flags byte (0x004e448c + slot * 0x2a0 + 0x0b):
    // bit 0 = Parts Shop locked to Overhaul/Goods (Bugatti Veyron),
    // bit 1 = Bolt-on Turbo blocked for NA car, bit 2 = Weight Reduction blocked.
    // Factory turbo / NA Tune exclusivity (+0xf2 & 0x10, +0x231, +0x237) stays untouched.
    const uint16_t slot = c.rd16(0x004e448au);
    if (slot >= 351u)
        return;

    const uint32_t flags_addr = 0x004e448cu + uint32_t(slot) * 0x2a0u + 0x0bu;
    const uint8_t orig_flags = c.rd8(flags_addr);
    if ((orig_flags & 0x07u) != 0)
    {
        unrestricted_upgrades_flags_addr = flags_addr;
        unrestricted_upgrades_saved_flags = orig_flags;
        unrestricted_upgrades_overridden = true;
        c.wr8(flags_addr, static_cast<uint8_t>(orig_flags & ~0x07u));
    }
}
