#include "qol/xbox_qol.h"
#include "qol/paint_studio.h"
#include <SDL3/SDL_timer.h>
#include <cstring>
#include <ostream>

void XboxQol::observe_custom_single_race(Cpu& c, std::ostream& log)
{
    if (christmas_mode) return; // Holiday Drive uses its own Single Race car selection.
    bool enabled = false;
    {
        std::lock_guard guard(lock);
        enabled = settings.custom_single_race_opponents;
    }

    // Unload the companion 6-car picker UI pack (0xfc) whenever Quick Battle unloads Single Race's 0xfb pack.
    if (c.eip == 0x8d4c5 || c.eip == 0x8e6fa)
    {
        if (custom_single_race_fc_loaded)
        {
            custom_single_race_fc_loaded = false;
            c.r[1] = 0x5241c0u;
            c.push32(0xfcu);
            c.push32(c.eip);
            c.eip = 0x9b0d0u;
        }
        return;
    }

    // Only active inside Quick Battle (top-level mode 6).
    if (c.rd32(0x5235bcu) != 6u)
    {
        custom_single_race_active = false;
        custom_single_race_slot1_car_sel = 0;
        return;
    }

    // Right after Single Race loads its own UI pack (0xfb, needed for the Difficulty selector text),
    // also load the 6-car picker pack (0xfc) so both screens have all of their sprites.
    if (c.eip == 0x8d6eb)
    {
        if (enabled && !custom_single_race_fc_loaded)
        {
            custom_single_race_fc_loaded = true;
            c.r[1] = 0x5241c0u;
            c.push32(0xfcu);
            c.push32(0x8d6ebu);
            c.eip = 0x9b0b0u;
        }
        return;
    }

    // Quick Battle controller (0x8d120): route Single Race into the 6-car picker (0x8cf00).
    if (c.eip == 0x8d120)
    {
        const uint32_t ctrl = c.r[1];
        const uint32_t state = c.rd32(ctrl + 8u);
        const uint32_t next_state = c.rd32(ctrl + 0xcu);
        if (state <= 2u)
        {
            custom_single_race_active = false;
            custom_single_race_slot1_car_sel = 0;
            return;
        }
        if (c.rd32(0x52326cu) == 0u && c.rd32(0x523270u) == 1u)
        {
            if (state == 0xeu && next_state == 5u)
            {
                const uint32_t prev_step = c.rd32(ctrl + 0x10u);
                if (prev_step == 7u && custom_single_race_active)
                {
                    // Returning from Course Select: reopen the 6-car picker preserving previous choices.
                    c.wr32(ctrl + 0x30u, 6u);
                    c.wr32(0x523274u, 6u);
                    c.wr32(0x4e42e8u, 1u);
                    c.wr32(ctrl + 0xcu, 7u);
                }
                else if (enabled && prev_step == 0u)
                {
                    custom_single_race_active = true;
                    custom_single_race_slot1_car_sel = 0;
                    custom_single_race_slots = {};
                    c.wr32(ctrl + 0x30u, 6u);
                    c.wr32(ctrl + 0x34u, 0u);
                    c.wr32(0x523274u, 6u);
                    c.wr32(0x4e42e8u, 1u);
                    c.wr32(ctrl + 0xcu, 6u);
                    log << "Quick Battle Single Race handpick opponents enabled (6-car picker).\n" << std::flush;
                }
            }
            else if (custom_single_race_active && state == 9u)
            {
                // Clear stale 1P maker slot so state 9 never dereferences an outdated garage pointer.
                c.wr32(ctrl + 0x34u, 0u);
            }
        }
        return;
    }

    if (!custom_single_race_active)
        return;

    // The Watch layout replaces Garage (98) with Exit (99) at 0x7d624.
    // Keep Exit and let Y confirm Garage through the original picker instead.
    if (c.eip == 0x7d230 || c.eip == 0x7d706)
    {
        const uint32_t menu = c.eip == 0x7d230 ? c.r[1] : c.r[6];
        if (!c.rd8(menu + 0x20) || c.rd32(0x52326c) != 0 || c.rd32(0x523270) != 1)
            return;
        if (c.eip == 0x7d230)
        {
            const uint32_t phase = c.rd32(menu + 0xc8);
            // 0x86e80 restores the previous maker. Garage has no cursor here.
            if (phase == 0 && c.rd32(menu + 0x30) == 98)
            {
                c.wr32(menu + 0x30, 0);
                c.wr32(menu + 0x34, 0);
            }
            std::lock_guard guard(lock);
            quick_garage_prompt_ms = phase == 2 ? SDL_GetTicks() : 0;
            return;
        }

        // 0x176660 reads new presses on the mapped port. Override only the
        // local confirm result, leaving the shared input report untouched.
        const uint32_t port = c.rd32(0x5240e0);
        if (port < 4 && !c.rd32(0x62ed70) && (c.rd32(0x62ed50 + port * 4) & 0x10))
        {
            c.wr32(menu + 0x30, 98);
            c.wr32(menu + 0x44, 0);
            c.r[0] = 1; // 0x7d70a confirms the maker, 0x8b4f4 opens the save picker.
        }
        return;
    }

    // Right after 0x8adb0 constructs the bottom-half Car Select screen (0x8b5d1): remember Car 1's instance.
    if (c.eip == 0x8b5d1)
    {
        const uint32_t picker = c.r[6];
        const int slot_1based = int(int8_t(c.rd8(picker + 0x19u)));
        custom_single_race_slot1_car_sel = (slot_1based == 1) ? c.r[0] : 0u;
        return;
    }

    // Model confirm in Car Select (0x880b8): keep Car 1 in the bottom-half 3D showroom AND enter AT/MT selection (state 4 at 0x881f7).
    if (c.eip == 0x880b8)
    {
        if (custom_single_race_slot1_car_sel != 0u && c.r[6] == custom_single_race_slot1_car_sel)
        {
            c.r[4] += 0xcu;
            c.eip = 0x881f7u;
        }
        else if (c.rd32(c.r[6] + 0x34) == 98)
        {
            // A Garage rival already has its own tune. As in 0x88b68 after
            // player transmission selection, finish without offering Light Tuned.
            c.r[4] += 0xcu;
            c.wr32(c.r[6] + 0x4dc, 10);
            c.r[5] = 0xffffffffu;
            c.eip = 0x88943;
        }
        return;
    }

    // Back from Normal/Light Tuned (0x895dd): return Car 1 cleanly to AT/MT selection (state 4) instead of skipping back to model select.
    if (c.eip == 0x895dd)
    {
        if (custom_single_race_slot1_car_sel != 0u && c.r[6] == custom_single_race_slot1_car_sel)
        {
            c.r[4] += 0xcu;
            c.wr32(c.r[6] + 0x4dcu, c.r[5]);
            c.eip = 0x895f7u;
        }
        return;
    }

    // Car confirmed in 6-car picker (0x8b631, right after call 0x78bd0): capture model, paint, AT/MT, Light Tuned and Career Garage struct.
    if (c.eip == 0x8b631)
    {
        const uint32_t picker = c.r[6];
        const int slot0 = int(int8_t(c.rd8(picker + 0x19u))) - 1;
        const uint32_t car_sel = c.rd32(picker + 0x14u);
        if (slot0 >= 0 && slot0 < 6 && car_sel != 0u)
        {
            auto& s = custom_single_race_slots[size_t(slot0)];
            s = {};
            s.picked = true;
            s.car_id = c.r[0];
            s.color = c.rd32(car_sel + 0x4e8u);
            s.is_mt = (slot0 == 0) && (c.rd32(car_sel + 0x4ecu) != 0u);
            s.light_tuned = (c.rd32(car_sel + 0x4f0u) != 0u);
            const uint8_t mfr = c.rd8(picker + 0x1au);
            if (mfr == 0x62u)
            {
                const uint32_t save_slot = c.rd32(car_sel + 0x30u);
                const uint32_t save_obj = (save_slot < 4u) ? c.rd32(0x55c5c8u + save_slot * 4u) : 0u;
                const uint32_t garage_base = save_obj ? c.rd32(save_obj + 0x76f4u) : 0u;
                if (garage_base != 0u)
                {
                    const uint32_t list_idx = c.rd32(car_sel + 0x4e4u);
                    uint16_t garage_idx = c.rd16(car_sel + 0x1ecu + list_idx * 2u);
                    const uint16_t garage_count = c.rd16(garage_base + 0x160u);
                    if (garage_count > 0u)
                    {
                        if (garage_idx >= garage_count) garage_idx = 0u;
                        const uint32_t car_addr = garage_base + uint32_t(garage_idx) * 0x2a0u + 0x164u;
                        std::memcpy(s.garage_data.data(), c.host(car_addr), 0x284u);
                        s.is_garage = true;
                        s.garage_slot = garage_idx;
                        s.light_tuned = false;
                        std::memcpy(c.host(0x51fc68u + uint32_t(slot0) * 0x284u), s.garage_data.data(), 0x284u);
                    }
                }
            }
            log << "Custom Single Race slot " << (slot0 + 1) << ": model " << s.car_id
                << ", color " << s.color << ", mt " << (s.is_mt ? 1 : 0)
                << ", light_tuned " << (s.light_tuned ? 1 : 0)
                << ", garage " << (s.is_garage ? 1 : 0) << ".\n" << std::flush;
        }
        return;
    }

    // After 0x78e70 preview load (0x8b6c6): fix original game's +0x4c Light Tuned offset bug on current slot.
    if (c.eip == 0x8b6c6)
    {
        const uint32_t picker = c.r[6];
        const int slot_1based = int(int8_t(c.rd8(picker + 0x19u)));
        const int slot0 = slot_1based - 1;
        if (slot0 >= 0 && slot0 < 6 && custom_single_race_slots[size_t(slot0)].picked)
        {
            const auto& s = custom_single_race_slots[size_t(slot0)];
            const uint32_t flags = (s.is_mt ? 1u : 0u) | (s.light_tuned ? 2u : 0u);
            c.wr32(picker + uint32_t(slot_1based) * 4u + 0x48u, flags);
            c.wr32(0x5233b4u + uint32_t(slot_1based) * 4u, flags);
            if (slot_1based < 6)
                c.wr32(picker + uint32_t(slot_1based + 1) * 4u + 0x48u, 0u);
        }
        return;
    }

    // Race launch grid finalizer (0x8cd60): keep handpicked slots and skip random opponent generator (0x8aa50 / 0x797e0).
    if (c.eip == 0x8cd60)
    {
        if (c.rd32(0x52326cu) == 0u && c.rd32(0x523270u) == 1u)
        {
            uint32_t picked_count = 0;
            for (const auto& s : custom_single_race_slots)
            {
                if (!s.picked) break;
                ++picked_count;
            }
            if (picked_count >= 2u)
            {
                const uint32_t course_cars = c.rd32(0x523274u);
                const uint32_t race_cars = std::clamp(course_cars, 2u, picked_count);
                c.wr32(0x523274u, race_cars);
                c.wr32(0x4e42e8u, 0u);
                for (uint32_t i = 0; i < race_cars; ++i)
                {
                    const auto& s = custom_single_race_slots[i];
                    c.wr32(0x523338u + i * 4u, s.car_id);
                    c.wr32(0x523378u + i * 4u, s.color);
                    c.wr32(0x5233b8u + i * 4u, (s.is_mt ? 1u : 0u) | (s.light_tuned ? 2u : 0u));
                    if (s.is_garage)
                        std::memcpy(c.host(0x51fc68u + i * 0x284u), s.garage_data.data(), 0x284u);
                }
                log << "Custom Single Race grid finalized: " << race_cars << " cars (skipped random opponents).\n" << std::flush;
                c.eip = 0x0008ce9au;
            }
        }
        return;
    }

    // Car slot setup (0x376c0): preserve Career Garage tuning/cosmetics and Light Tuned flags for both Player 1 and AI opponents.
    if (c.eip == 0x376c0)
    {
        if (c.rd32(0x52326cu) == 0u && c.rd32(0x523270u) == 1u)
        {
            const uint32_t slot = c.rd32(c.r[4] + 4u);
            if (slot < 6u && custom_single_race_slots[slot].picked)
            {
                const auto& s = custom_single_race_slots[slot];
                if (s.is_garage)
                {
                    if (paint_studio)
                    {
                        paint_studio->set_race_slot_car(slot, true, s.garage_slot, uint16_t(s.car_id));
                    }
                    std::memcpy(c.host(0x51fc68u + slot * 0x284u), s.garage_data.data(), 0x284u);
                    c.eip = c.pop32();
                    return;
                }
                c.wr32(c.r[4] + 0xcu, s.light_tuned ? 1u : 0u);
            }
        }
        return;
    }
}
