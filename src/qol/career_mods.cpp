#include "qol/xbox_qol.h"
#include "xbox/career_state.h"
#include "xbox/memory.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <ostream>
#include <random>
#include <string_view>
#include <vector>

namespace
{
// The purchase dialog (0x4c510) and dealer sale (0x4bdde) both read this
// $10-unit field. Always start from the disc values, even after a live edit.
std::array<uint16_t, 175> career_base_prices(std::array<uint16_t, 175> prices, bool online, bool unreleased)
{
    if (online)
    {
        prices[147] = 49'000 / 10; // Ford Mustang GT Concept
        prices[153] = 95'000 / 10; // Jaguar XKR
    }
    if (unreleased)
    {
        prices[91] = 24'000 / 10;   // Opel Astra Coupe Turbo
        prices[100] = 600'000 / 10; // A.K.I.O.
        prices[131] = 120'000 / 10; // Alfa Romeo Brera Concept
        prices[139] = 48'000 / 10;  // BMW M3 E36
        prices[140] = 62'000 / 10;  // BMW M3 E46
        prices[172] = 15'000 / 10;  // Toyota Celica Liftback
        prices[173] = 32'000 / 10;  // Vemac RD180
    }
    return prices;
}

uint64_t hash_randomizer_seed(const std::string& seed_text)
{
    const std::string_view key = seed_text.empty()
                                     ? std::string_view("SEGA_GT_ONLINE_RANDO_V1")
                                     : std::string_view(seed_text);
    uint64_t h = 14695981039346656037ull;
    for (const unsigned char ch : key)
    {
        h ^= uint64_t(ch);
        h *= 1099511628211ull;
    }
    return h;
}

struct SplitMix64
{
    uint64_t state;

    explicit SplitMix64(uint64_t seed)
        : state(seed)
    {
    }

    uint64_t next()
    {
        uint64_t z = (state += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31);
    }

    uint32_t next_bound(uint32_t n)
    {
        return n > 1u ? uint32_t(next() % uint64_t(n)) : 0u;
    }
};

template <typename Container>
void deterministic_shuffle(Container& items, SplitMix64& rng)
{
    if (items.size() < 2u)
        return;
    for (size_t i = items.size() - 1u; i > 0u; --i)
    {
        const size_t j = size_t(rng.next_bound(uint32_t(i + 1u)));
        std::swap(items[i], items[j]);
    }
}
} // namespace

void XboxQol::unlock_car_catalog(Cpu& c)
{
    // 0x79ab0 builds Quick Battle, Time Attack and Chronicle lists from 29 retail
    // makers and one Chronicle table. Bit 0 alone admits a car exactly once.
    // Only the session's table changes, keeping wins and Chronicle records intact.
    for (uint32_t maker = 0; maker < 30; ++maker)
    {
        const uint32_t flags = 0x416be4 + maker * 0x584;
        for (uint32_t i = 0; i < 351 && c.rd16(flags + 2 * i); ++i)
            c.wr16(flags + 2 * i, 1);
    }

    // Both the Goods category check (0x97be0) and its catalog (0x97ab0)
    // read the same eight rotations. Remove the license and event locks,
    // keeping each item's price, rotation and owned check.
    for (uint32_t rotation = 0; rotation < 8; ++rotation)
    {
        const uint32_t goods = c.rd32(0x425514 + 4 * rotation);
        for (uint32_t i = 0; i < 8 && c.rd32(goods + i * 12) != UINT32_MAX; ++i)
            c.wr32(goods + i * 12 + 8, 0);
    }
}

void XboxQol::observe_career_cheats(Cpu& c)
{
    // Only refill at the original Career menus. The game owns the purchases,
    // inventory, and normal save/load process, including save validation.
    if (unlimited_money)
    {
        switch (c.eip)
        {
        case 0x69b64:  // New Career.
        case 0xc40f0:  // Career hub, also after loading a save.
        case 0xc0fc0:  // My Garage.
        case 0x50650:  // Car Shop.
        case 0x4c7c0:  // Dealer.
        case 0x97ca0:  // Goods.
        case 0x118bb0: // Parts categories.
        case 0x116680: // Parts offers.
            c.wr32(sgt::career_layout::money, career_cash_cap);
            break;
        }
    }
    if (!unlock_everything) return;

    // 0x138990 selects the Official map by active license (5 = S, 6 = Champion).
    // Borrow a license only in the race menus. The earned level at 0x4e4331
    // belongs to the player and is also what the original replay path restores.
    switch (c.eip)
    {
    case 0x138990: // Official map constructor.
    case 0x137960: // Event Race menu.
    {
        const uint8_t earned = c.rd8(0x4e4331);
        const bool champion = unlocked_season == "champion" || (unlocked_season == "current" && earned == 6);
        c.wr8(sgt::career_layout::license, champion ? 6 : 5);
        season_override = true;
        break;
    }
    case 0x69650: // Replay loader, also run after every race before its payout.
        // 0x69750 records the earned license, and loading it would drop the borrowed one.
        // Keep the raced license so the prize and record match the event that was entered.
        if (season_override)
        {
            const uint32_t replay = c.rd32(c.r[1] + 8);
            if (c.rd8(replay + 0x35) == 0) // Career race.
                c.wr8(replay + 0x3a, c.rd8(sgt::career_layout::license));
        }
        break;
    case 0x128e40: // Original Official result writer.
        previous_final_place = c.rd8(0x4e4345);
        break;
    case 0x135d08: // Return from 0x128e40.
        // Only an improved first place can trigger the First-to-Champion
        // transition. Keep it earnable after winning on a borrowed S license.
        if (c.rd8(0x59cefe) && c.rd8(0x4e4331) != 5)
        {
            c.wr8(0x59cefe, 0);
            if (c.rd8(0x4e4331) < 5)
                c.wr8(0x4e4345, previous_final_place);
        }
        break;
    case 0x13755e: // Preserve any Champion placings earned before the real transition.
        c.r[2] = 0;
        c.eip = 0x137585;
        break;
    case 0x136680: // Champion finale normally requires 18 first places.
        c.wr8(c.r[1] + 0x55, 1);
        break;
    case 0x135dfa: // Restore once the prize is paid, before the garage picks its size by license.
    case 0xc40f0:  // Also on returning to the garage or leaving Career.
    case 0x71b40:
        if (season_override)
        {
            c.wr8(sgt::career_layout::license, c.rd8(0x4e4331));
            season_override = false;
        }
        break;
    }
}

void XboxQol::ensure_randomizer_catalog(Cpu& c)
{
    if (randomizer_catalog_built)
        return;

    std::array<bool, 175> seen{};
    randomizer_starter_buyable.fill(false);
    randomizer_retail_models.clear();
    randomizer_retail_models.reserve(164);

    // Original 29-manufacturer catalog at 0x416920 (stride 0x584):
    // models at +6, lock/visibility flags at +0x2c4.
    for (unsigned maker = 0; maker < 29u; ++maker)
    {
        const uint32_t base = 0x416920u + maker * 0x584u;
        for (unsigned i = 0; i < 351u; ++i)
        {
            const uint16_t model = c.rd16(base + 6u + i * 2u);
            if (model == 0xffffu)
                break;
            if (model >= 175u)
                continue;
            const uint16_t flags = c.rd16(base + 0x2c4u + i * 2u);
            if ((flags & 0x01f0u) == 0u)
                randomizer_starter_buyable[model] = true;
            if (!seen[model])
            {
                seen[model] = true;
                randomizer_retail_models.push_back(model);
            }
        }
    }
    std::sort(randomizer_retail_models.begin(), randomizer_retail_models.end());
    randomizer_catalog_built = true;
}

bool XboxQol::ensure_randomizer_orig_prices(Cpu& c)
{
    if (randomizer_prices_backed_up)
    {
        return true;
    }

    const uint32_t spec_base = c.rd32(0x42ede0u);
    if (spec_base == 0u)
    {
        return false;
    }

    for (unsigned m = 0; m < 175u; ++m)
    {
        randomizer_orig_prices[m] = c.rd16(spec_base + m * 0x18u + 0x14u);
    }
    randomizer_prices_backed_up = true;
    return true;
}

void XboxQol::sync_career_randomizer(Cpu& c, std::ostream& log)
{
    bool online, unreleased;
    bool want_prices = false;
    std::string want_prizes;
    std::string want_events;
    std::string want_rivals;
    std::string want_seed;
    {
        std::lock_guard guard(lock);
        online = settings.enable_online_prize_cars;
        unreleased = settings.enable_unused_cars;
        want_prices = settings.randomize_car_prices;
        want_prizes = settings.randomize_prize_cars;
        want_events = settings.randomize_official_events;
        want_rivals = settings.randomize_career_rivals;
        want_seed = settings.randomizer_seed;
    }

    const bool want_winding_open = (want_rivals != "off");
    const bool prices_dirty = online != online_prices_applied ||
                              unreleased != unreleased_prices_applied ||
                              (want_prices != randomizer_prices_patched) ||
                              (want_prices && want_seed != randomizer_prices_applied_seed);
    const bool prizes_dirty = (want_prizes != randomizer_prizes_applied_mode) ||
                              (want_prizes != "off" && want_seed != randomizer_prizes_applied_seed);
    const bool events_dirty = (want_events != randomizer_events_applied_mode) ||
                              (want_events != "off" && want_seed != randomizer_events_applied_seed);
    const bool winding_dirty = (want_winding_open != randomizer_winding_road_open);
    if (!prices_dirty && !prizes_dirty && !events_dirty && !winding_dirty)
        return;

    // 0. Winding Road Race (event index 15, eligibility byte at 0x439dba + 15 * 0xc = 0x439e6e):
    // when Career Rival Randomizer is enabled, open Winding Road Race to all cars (0xff = any)
    // as the intentional open-class offroad exception alongside themed Event preservation.
    if (winding_dirty)
    {
        if (!randomizer_winding_road_backed_up)
        {
            randomizer_orig_winding_road_elig = c.rd8(0x439e6eu);
            randomizer_winding_road_backed_up = true;
        }
        if (want_winding_open)
        {
            c.wr8(0x439e6eu, 0xffu);
            randomizer_winding_road_open = true;
            log << "Opened Winding Road Race eligibility to all cars for Career Rival Randomizer.\n" << std::flush;
        }
        else
        {
            c.wr8(0x439e6eu, randomizer_orig_winding_road_elig);
            randomizer_winding_road_open = false;
            log << "Restored original Winding Road Race car eligibility.\n" << std::flush;
        }
    }

    if (!prices_dirty && !prizes_dirty && !events_dirty)
        return;

    ensure_randomizer_catalog(c);
    const uint64_t base_seed = hash_randomizer_seed(want_seed);
    const std::string display_seed = want_seed.empty() ? std::string("default") : want_seed;

    // 1. Car price randomizer (spec table 0x42ede0 -> 0x42dd78, +0x14 uint16_t in $10 displayed units / 1000 internal).
    if (prices_dirty)
    {
        const uint32_t spec_base = c.rd32(0x42ede0u);
        if (spec_base != 0u && ensure_randomizer_orig_prices(c))
        {
            auto prices = career_base_prices(randomizer_orig_prices, online, unreleased);
            if (want_prices)
            {
                // Vary each active base price by -35% to +40%, rounded to $100.
                SplitMix64 rng(base_seed ^ 0x50524943455332ull);
                constexpr uint32_t k_min_milli = 650u;
                constexpr uint32_t k_max_milli = 1400u;
                constexpr uint32_t k_min_price_units = 300u;   // $3,000 floor
                constexpr uint32_t k_max_price_units = 65530u; // $655,300 ceiling (fits uint16_t)

                for (auto& price : prices)
                {
                    if (price == 0u)
                        continue;
                    const uint32_t mult_milli = k_min_milli + rng.next_bound(k_max_milli - k_min_milli + 1u);
                    uint64_t scaled = (uint64_t(price) * uint64_t(mult_milli) + 500ull) / 1000ull;
                    scaled = ((scaled + 5ull) / 10ull) * 10ull;
                    if (scaled < k_min_price_units)
                    {
                        scaled = k_min_price_units;
                    }
                    else if (scaled > k_max_price_units)
                    {
                        scaled = k_max_price_units;
                    }
                    price = uint16_t(scaled);
                }

                // Guarantee at least 6 always-buyable retail cars stay <= $13,000 (price_k <= 1300)
                // so a new career save can never soft-lock on Day 1.
                constexpr uint16_t k_starter_budget = 1300u;
                constexpr unsigned k_min_starters = 6u;
                auto count_starters = [&]()
                {
                    unsigned count = 0;
                    for (unsigned m = 0; m < 175u; ++m)
                        if (randomizer_starter_buyable[m] && prices[m] > 0u && prices[m] <= k_starter_budget)
                            ++count;
                    return count;
                };
                if (count_starters() < k_min_starters)
                {
                    std::vector<unsigned> candidates;
                    for (unsigned m = 0; m < 175u; ++m)
                    {
                        if (randomizer_starter_buyable[m] && prices[m] > k_starter_budget)
                        {
                            candidates.push_back(m);
                        }
                    }
                    std::sort(candidates.begin(), candidates.end(),
                              [&](unsigned a, unsigned b)
                              {
                                  return randomizer_orig_prices[a] < randomizer_orig_prices[b];
                              });
                    for (const unsigned m : candidates)
                    {
                        if (count_starters() >= k_min_starters)
                        {
                            break;
                        }
                        const uint16_t discount_step = uint16_t(rng.next_bound(31u) * 10u); // $0..$3,000 below $13,000
                        const uint16_t capped = uint16_t(k_starter_budget - discount_step);
                        prices[m] = (std::min)(prices[m], capped);
                    }
                }

                log << "Randomized 175 car prices (-35%..+40% market range, seed=\"" << display_seed << "\", "
                    << count_starters() << " starter cars <= $13,000).\n" << std::flush;
            }
            for (unsigned m = 0; m < prices.size(); ++m)
                c.wr16(spec_base + m * 0x18u + 0x14u, prices[m]);
            online_prices_applied = online;
            unreleased_prices_applied = unreleased;
            randomizer_prices_patched = want_prices;
            randomizer_prices_applied_seed = want_seed;
        }
    }

    // 2. Career prize car randomizer (31-entry int16_t table at 0x43adf4 used by 0x1284f0 preview & 0x1354a0 award).
    if (prizes_dirty)
    {
        if (!randomizer_prizes_backed_up)
        {
            for (unsigned i = 0; i < 31u; ++i)
                randomizer_orig_prizes[i] = int16_t(c.rd16(0x43adf4u + i * 2u));
            randomizer_prizes_backed_up = true;
        }
        if (want_prizes == "off")
        {
            for (unsigned i = 0; i < 31u; ++i)
                c.wr16(0x43adf4u + i * 2u, uint16_t(randomizer_orig_prizes[i]));
            randomizer_prizes_patched = false;
            randomizer_prizes_applied_mode = "off";
            randomizer_prizes_applied_seed.clear();
            log << "Restored original Career prize cars.\n" << std::flush;
        }
        else if (want_prizes == "shuffle")
        {
            auto shuffled = randomizer_orig_prizes;
            SplitMix64 rng(base_seed ^ 0x5052495a455331ull);
            deterministic_shuffle(shuffled, rng);
            for (unsigned i = 0; i < 31u; ++i)
                c.wr16(0x43adf4u + i * 2u, uint16_t(shuffled[i]));
            randomizer_prizes_patched = true;
            randomizer_prizes_applied_mode = "shuffle";
            randomizer_prizes_applied_seed = want_seed;
            log << "Shuffled 31 Career prize cars (seed=\"" << display_seed << "\").\n" << std::flush;
        }
        else if (want_prizes == "any")
        {
            auto pool = randomizer_retail_models;
            SplitMix64 rng(base_seed ^ 0x5052495a45414e59ull);
            deterministic_shuffle(pool, rng);
            const unsigned count = (std::min)(31u, unsigned(pool.size()));
            for (unsigned i = 0; i < count; ++i)
                c.wr16(0x43adf4u + i * 2u, pool[i]);
            randomizer_prizes_patched = true;
            randomizer_prizes_applied_mode = "any";
            randomizer_prizes_applied_seed = want_seed;
            log << "Randomized 31 Career prize cars from full retail roster (seed=\"" << display_seed
                << "\").\n" << std::flush;
        }
    }

    // 3. Official & Event Race track (+ optional lap) randomizer.
    // Keeps License Tests (0x439c0c), Drag Race (ev 5, course 17) and Winding Road (ev 15, course 16) intact,
    // while keeping Official Race track names (+0), minimap previews (+4) and race courses (+6) 100% synced.
    if (events_dirty)
    {
        constexpr uint32_t k_s1_table = 0x439b28u;
        constexpr uint32_t k_s2_table = 0x439c48u;
        constexpr uint32_t k_ev_table = 0x439db0u;
        constexpr uint32_t k_pool_desc = 0x439d30u; // 0x439bb0 + 48 * 8

        if (!randomizer_events_backed_up)
        {
            for (unsigned i = 0; i < 19u; ++i)
            {
                const uint32_t a1 = k_s1_table + i * 12u;
                randomizer_orig_s1_events[i] = {
                    int16_t(c.rd16(a1 + 0u)),
                    int16_t(c.rd16(a1 + 4u)),
                    int16_t(c.rd16(a1 + 6u)),
                    c.rd8(a1 + 9u),
                };
                const uint32_t a2 = k_s2_table + i * 12u;
                randomizer_orig_s2_events[i] = {
                    int16_t(c.rd16(a2 + 0u)),
                    int16_t(c.rd16(a2 + 4u)),
                    int16_t(c.rd16(a2 + 6u)),
                    c.rd8(a2 + 9u),
                };
            }
            for (unsigned ev = 0; ev < 16u; ++ev)
            {
                randomizer_orig_event_laps[ev] = c.rd8(k_ev_table + ev * 12u + 9u);
            }
            for (unsigned p = 0; p < 8u; ++p)
            {
                const uint32_t ptr = c.rd32(k_pool_desc + p * 8u);
                const uint8_t cnt = c.rd8(k_pool_desc + p * 8u + 4u);
                randomizer_orig_event_pools[p].ptr = ptr;
                randomizer_orig_event_pools[p].courses.resize(cnt);
                for (uint8_t j = 0; j < cnt; ++j)
                {
                    randomizer_orig_event_pools[p].courses[j] = int16_t(c.rd16(ptr + uint32_t(j) * 2u));
                }
            }
            randomizer_events_backed_up = true;
        }

        if (want_events == "off")
        {
            for (unsigned i = 0; i < 19u; ++i)
            {
                const uint32_t a1 = k_s1_table + i * 12u;
                c.wr16(a1 + 0u, uint16_t(randomizer_orig_s1_events[i].msg_id));
                c.wr16(a1 + 4u, uint16_t(randomizer_orig_s1_events[i].icon_id));
                c.wr16(a1 + 6u, uint16_t(randomizer_orig_s1_events[i].course_id));
                c.wr8(a1 + 9u, randomizer_orig_s1_events[i].laps);

                const uint32_t a2 = k_s2_table + i * 12u;
                c.wr16(a2 + 0u, uint16_t(randomizer_orig_s2_events[i].msg_id));
                c.wr16(a2 + 4u, uint16_t(randomizer_orig_s2_events[i].icon_id));
                c.wr16(a2 + 6u, uint16_t(randomizer_orig_s2_events[i].course_id));
                c.wr8(a2 + 9u, randomizer_orig_s2_events[i].laps);
            }
            for (unsigned ev = 0; ev < 16u; ++ev)
            {
                c.wr8(k_ev_table + ev * 12u + 9u, randomizer_orig_event_laps[ev]);
            }
            for (unsigned p = 0; p < 8u; ++p)
            {
                const auto& bk = randomizer_orig_event_pools[p];
                for (size_t j = 0; j < bk.courses.size(); ++j)
                {
                    c.wr16(bk.ptr + uint32_t(j) * 2u, uint16_t(bk.courses[j]));
                }
            }
            randomizer_events_applied_mode = "off";
            randomizer_events_applied_seed.clear();
            log << "Restored original Career Official & Event Race tracks and laps.\n" << std::flush;
        }
        else if (want_events == "tracks" || want_events == "tracks_laps")
        {
            const bool rand_laps = (want_events == "tracks_laps");

            // Build deduplicated pool of 25 verified Official Race closed circuits (with synced names & map icons).
            std::map<int16_t, OfficialEventEntry> official_map;
            for (const auto& e : randomizer_orig_s1_events)
            {
                official_map[e.course_id] = e;
            }
            for (const auto& e : randomizer_orig_s2_events)
            {
                official_map[e.course_id] = e;
            }
            std::vector<OfficialEventEntry> official_pool;
            official_pool.reserve(official_map.size());
            for (const auto& [cid, e] : official_map)
            {
                official_pool.push_back(e);
            }

            // Build deduplicated pool of 27 verified closed circuits from Event Race pools 48..55.
            std::set<int16_t> ev_circuit_set;
            for (const auto& bk : randomizer_orig_event_pools)
            {
                for (const int16_t cid : bk.courses)
                {
                    ev_circuit_set.insert(cid);
                }
            }
            std::vector<int16_t> ev_circuit_pool(ev_circuit_set.begin(), ev_circuit_set.end());

            SplitMix64 rng(base_seed ^ 0x4556454e54533031ull);

            // Season 1 Official Races (19 unique circuits).
            auto s1_pick = official_pool;
            deterministic_shuffle(s1_pick, rng);
            for (unsigned i = 0; i < 19u && i < s1_pick.size(); ++i)
            {
                const uint32_t a1 = k_s1_table + i * 12u;
                c.wr16(a1 + 0u, uint16_t(s1_pick[i].msg_id));
                c.wr16(a1 + 4u, uint16_t(s1_pick[i].icon_id));
                c.wr16(a1 + 6u, uint16_t(s1_pick[i].course_id));
                const uint8_t laps = rand_laps
                    ? uint8_t((i >= 13u ? 3u : 2u) + rng.next_bound(3u))
                    : randomizer_orig_s1_events[i].laps;
                c.wr8(a1 + 9u, laps);
            }

            // Season 2 Official Races (19 unique circuits).
            auto s2_pick = official_pool;
            deterministic_shuffle(s2_pick, rng);
            for (unsigned i = 0; i < 19u && i < s2_pick.size(); ++i)
            {
                const uint32_t a2 = k_s2_table + i * 12u;
                c.wr16(a2 + 0u, uint16_t(s2_pick[i].msg_id));
                c.wr16(a2 + 4u, uint16_t(s2_pick[i].icon_id));
                c.wr16(a2 + 6u, uint16_t(s2_pick[i].course_id));
                const uint8_t laps = rand_laps
                    ? uint8_t(3u + rng.next_bound(3u))
                    : randomizer_orig_s2_events[i].laps;
                c.wr8(a2 + 9u, laps);
            }

            // Circuit Event Race rotating pools (pools 48..55) + optional lap randomization (skip Drag ev 5 & Winding Road ev 15).
            for (unsigned p = 0; p < 8u; ++p)
            {
                auto pool_pick = ev_circuit_pool;
                deterministic_shuffle(pool_pick, rng);
                const auto& bk = randomizer_orig_event_pools[p];
                for (size_t j = 0; j < bk.courses.size() && j < pool_pick.size(); ++j)
                {
                    c.wr16(bk.ptr + uint32_t(j) * 2u, uint16_t(pool_pick[j]));
                }
            }
            for (unsigned ev = 0; ev < 16u; ++ev)
            {
                if (ev == 5u || ev == 15u)
                {
                    c.wr8(k_ev_table + ev * 12u + 9u, randomizer_orig_event_laps[ev]);
                }
                else
                {
                    const uint8_t laps = rand_laps
                        ? uint8_t(1u + rng.next_bound(3u))
                        : randomizer_orig_event_laps[ev];
                    c.wr8(k_ev_table + ev * 12u + 9u, laps);
                }
            }

            randomizer_events_applied_mode = want_events;
            randomizer_events_applied_seed = want_seed;
            log << "Randomized 38 Official Races and 14 circuit Event Races (" << want_events
                << ", seed=\"" << display_seed << "\").\n" << std::flush;
        }
    }
}

void XboxQol::observe_career_rivals(Cpu& c, std::ostream& log)
{
    std::string mode;
    bool include_unreleased;
    std::string seed_text;
    {
        std::lock_guard guard(lock);
        mode = settings.randomize_career_rivals;
        include_unreleased = settings.enable_unused_cars;
        seed_text = settings.randomizer_seed;
    }
    if (mode == "off")
        return;

    ensure_randomizer_catalog(c);
    if (randomizer_retail_models.empty())
        return;

    const uint32_t human_cars = c.rd32(0x523270u);
    const uint32_t total_cars = c.rd32(0x523274u);
    const uint32_t event_id = c.rd32(0x5236e4u);
    const uint32_t days = c.rd16(0x4e432cu);
    const uint32_t license = c.rd8(0x4e4332u);
    const uint32_t player_model = c.rd32(0x523338u);

    // Keep prizes, prices and starter choices on the original catalog.
    auto rivals = randomizer_retail_models;
    if (include_unreleased)
        for (const auto& car : sgt::restored_cars)
            if (car.rival)
                rivals.push_back(car.model);
    if (mode == "any_s")
    {
        rivals.push_back(100); // GROUNDEFFECT A.K.I.O.
        rivals.push_back(137); // Bugatti Veyron
    }

    // Keep themed Career Event Races faithful to their allowed car rosters:
    //   ev 1  (33): American Muscle Cars (LIST[6])
    //   ev 2  (34): Vintage Battle       (LIST[7])
    //   ev 3  (35): One Make Race        (player's exact car)
    //   ev 8  (40): Battle of 70's       (year 70..79)
    //   ev 9  (41): Battle of 80's       (year 80..89)
    //   ev 10 (42): Battle of 90's       (year 90..99)
    //   ev 11 (43): Hot Hatch Event      (LIST[1])
    //   ev 12 (44): Group B Monsters     (LIST[5])
    //   ev 13 (45): Super Car Event      (LIST[2])
    //   ev 14 (46): Touring Car Race     (LIST[3])
    // Winding Road Race (ev 15 / 47) is intentionally left open to the full rival pool.
    std::vector<uint16_t> theme_pool;
    bool is_themed_event = false;
    if (c.eip == 0x137e18u && event_id >= 32u && event_id < 48u)
    {
        const uint32_t ev = event_id - 32u;
        if (ev == 3u)
        {
            // One Make Race: keep every opponent in the player's car (already populated by 0x133c00 case 3).
            log << "Preserved One Make Race rivals (event=" << event_id << ", model=" << player_model << ").\n" << std::flush;
            return;
        }
        if (ev != 15u)
        {
            const int8_t elig = int8_t(c.rd8(0x439dbau + ev * 0xcu));
            if (elig >= 8 && elig <= 10)
            {
                const int min_year = (elig == 8) ? 70 : (elig == 9) ? 80 : 90;
                const int max_year = min_year + 9;
                for (const uint16_t m : rivals)
                {
                    const int yr = int(int8_t(c.rd8(0x42dd84u + uint32_t(m) * 0x18u)));
                    if (yr >= min_year && yr <= max_year)
                    {
                        theme_pool.push_back(m);
                    }
                }
                is_themed_event = !theme_pool.empty();
            }
            else if (elig >= 0)
            {
                const uint32_t list_ptr = c.rd32(0x439d70u + uint32_t(elig) * 8u);
                const int list_cnt = int(int8_t(c.rd8(0x439d74u + uint32_t(elig) * 8u)));
                if (list_ptr != 0u && list_cnt > 0)
                {
                    std::array<bool, 175> seen{};
                    for (int i = 0; i < list_cnt; ++i)
                    {
                        const int16_t m = int16_t(c.rd16(list_ptr + uint32_t(i) * 2u));
                        if (m >= 0 && m < 175 && !seen[size_t(m)])
                        {
                            seen[size_t(m)] = true;
                            theme_pool.push_back(uint16_t(m));
                        }
                    }
                    is_themed_event = !theme_pool.empty();
                }
            }
        }
    }
    const std::vector<uint16_t>& active_pool = is_themed_event ? theme_pool : rivals;

    uint64_t race_seed = hash_randomizer_seed(seed_text) ^ 0x524956414c5331ull;
    race_seed ^= uint64_t(event_id + 1u) * 0x9e3779b97f4a7c15ull;
    race_seed ^= uint64_t(days + 1u) * 0xbf58476d1ce4e5b9ull;
    race_seed ^= uint64_t(license + 1u) * 0x94d049bb133111ebull;
    race_seed ^= uint64_t(player_model + 1u) * 0x517cc1b727220a95ull;
    SplitMix64 rng(race_seed);

    auto pick_rival = [&](uint32_t orig_model, std::set<uint16_t>& used) -> uint16_t
    {
        std::vector<uint16_t> candidates;
        unsigned target_cls = sgt::stock_car_class(orig_model);
        if (target_cls == 0u)
            target_cls = sgt::stock_car_class(player_model);

        if (mode == "class")
        {
            for (const uint16_t m : active_pool)
                if (m != player_model && !used.count(m) && sgt::stock_car_class(m) == target_cls)
                    candidates.push_back(m);
            if (candidates.empty())
            {
                for (const uint16_t m : active_pool)
                {
                    const unsigned cls = sgt::stock_car_class(m);
                    if (m != player_model && !used.count(m) && cls != 0u &&
                        std::abs(int(cls) - int(target_cls)) <= 1)
                        candidates.push_back(m);
                }
            }
        }
        if (candidates.empty())
        {
            for (const uint16_t m : active_pool)
                if (m != player_model && !used.count(m))
                    candidates.push_back(m);
        }
        // When a themed event has fewer eligible cars than grid slots (e.g., 16-car Group B / Vintage / Touring),
        // repeat from the event's allowed roster instead of pulling off-theme cars.
        if (candidates.empty() && mode == "class")
        {
            for (const uint16_t m : active_pool)
                if (m != player_model && sgt::stock_car_class(m) == target_cls)
                    candidates.push_back(m);
        }
        if (candidates.empty())
        {
            for (const uint16_t m : active_pool)
                if (m != player_model)
                    candidates.push_back(m);
        }
        if (candidates.empty())
            candidates = active_pool;
        if (candidates.empty())
            return uint16_t(orig_model < 175u ? orig_model : 0u);
        const uint16_t chosen = candidates[rng.next_bound(uint32_t(candidates.size()))];
        used.insert(chosen);
        return chosen;
    };

    auto pick_paint = [&](uint16_t model) -> uint32_t
    {
        const uint32_t count = (std::max)(1u, uint32_t(c.rd8(0x40c648u + uint32_t(model))));
        return rng.next_bound(count);
    };

    // Standard multi-car Official or Event circuit race grid (DAT_00523338[1..N-1]).
    if (human_cars == 1u && total_cars >= 2u && total_cars <= 16u)
    {
        std::set<uint16_t> used;
        log << "Randomized Career rivals (" << mode << (is_themed_event ? ", themed" : "") << ", event=" << event_id << "):";
        for (uint32_t i = 1u; i < total_cars; ++i)
        {
            const uint32_t orig = c.rd32(0x523338u + i * 4u);
            const uint16_t chosen = pick_rival(orig, used);
            const uint32_t paint = pick_paint(chosen);
            c.wr32(0x523338u + i * 4u, uint32_t(chosen));
            c.wr32(0x523378u + i * 4u, paint);
            log << " " << chosen << "/" << paint;
        }
        log << ".\n" << std::flush;

        // Re-sort AI starting grid positions by benchmark rating (fastest AI on pole, player at back),
        // matching Assign_race_starting_grid (0x798e0).
        const uint32_t spec_base = c.rd32(0x42ede0u);
        if (spec_base != 0u)
        {
            std::vector<uint32_t> ai_slots;
            ai_slots.reserve(total_cars - 1u);
            for (uint32_t i = 1u; i < total_cars; ++i)
                ai_slots.push_back(i);
            std::stable_sort(ai_slots.begin(), ai_slots.end(),
                             [&](uint32_t a, uint32_t b)
                             {
                                 const uint32_t ma = c.rd32(0x523338u + a * 4u);
                                 const uint32_t mb = c.rd32(0x523338u + b * 4u);
                                 const uint16_t ra = ma < 175u ? c.rd16(spec_base + ma * 0x18u + 0x16u) : 0xffffu;
                                 const uint16_t rb = mb < 175u ? c.rd16(spec_base + mb * 0x18u + 0x16u) : 0xffffu;
                                 return ra < rb;
                             });
            c.wr32(0x5233f8u, total_cars - 1u);
            c.wr32(0x523438u, 1u);
            c.wr32(0x523478u, total_cars - 1u);
            for (uint32_t rank = 0u; rank < ai_slots.size(); ++rank)
            {
                const uint32_t slot = ai_slots[rank];
                c.wr32(0x5233f8u + slot * 4u, rank);
                c.wr32(0x523438u + slot * 4u, rank + 2u);
                c.wr32(0x523478u + slot * 4u, rank);
            }
        }
        return;
    }

    // Event Drag / Zero-Yon ladder (0x133c00 case 2 -> 0x12bba0 populates DAT_0051fb90[0..count-1]).
    if (c.eip == 0x137e18u && total_cars == 1u)
    {
        const int ladder_count = int(int8_t(c.rd8(0x51fc54u)));
        if (ladder_count >= 1 && ladder_count <= 16)
        {
            std::set<uint16_t> used;
            struct LadderEntry
            {
                uint16_t model;
                uint32_t paint;
                uint16_t rating;
            };
            const uint32_t spec_base = c.rd32(0x42ede0u);
            std::vector<LadderEntry> entries;
            entries.reserve(size_t(ladder_count));
            for (int i = 0; i < ladder_count; ++i)
            {
                const uint32_t orig = c.rd32(0x51fb90u + uint32_t(i) * 4u);
                const uint16_t chosen = pick_rival(orig, used);
                const uint32_t paint = pick_paint(chosen);
                const uint16_t rating = spec_base ? c.rd16(spec_base + uint32_t(chosen) * 0x18u + 0x16u) : 0u;
                entries.push_back({chosen, paint, rating});
            }
            if (mode == "class" && spec_base != 0u)
            {
                // Lower benchmark rating = faster car; sort descending so ladder ramps up smoothly like 0x12bba0.
                std::sort(entries.begin(), entries.end(),
                          [](const LadderEntry& a, const LadderEntry& b)
                          {
                              return a.rating > b.rating;
                          });
            }
            log << "Randomized Career Event ladder rivals (" << mode << ", event=" << event_id << "):";
            for (int i = 0; i < ladder_count; ++i)
            {
                c.wr32(0x51fb90u + uint32_t(i) * 4u, uint32_t(entries[size_t(i)].model));
                c.wr32(0x51fbd0u + uint32_t(i) * 4u, entries[size_t(i)].paint);
                log << " " << entries[size_t(i)].model << "/" << entries[size_t(i)].paint;
            }
            log << ".\n" << std::flush;
        }
    }
}

void XboxQol::on_new_career_initialized(Cpu& c, const std::function<void(uint16_t)>& init_stock_car, std::ostream& log)
{
    std::string starter_mode;
    bool online;
    int starting_cash = 13000;
    std::string seed_text;
    {
        std::lock_guard guard(lock);
        starter_mode = settings.random_starter_car;
        starting_cash = settings.starting_cash;
        online = settings.enable_online_prize_cars;
        seed_text = settings.randomizer_seed;
    }

    // Apply custom starting cash (career money at 0x4e4328 is stored in 1/100 credit units).
    if (!unlimited_money && starting_cash != 13000)
    {
        const uint32_t units = uint32_t(starting_cash) * 100u;
        c.wr32(0x4e4328u, units);
        log << "New Career starting cash set to $" << starting_cash << ".\n" << std::flush;
    }

    if (starter_mode == "off")
    {
        return;
    }

    ensure_randomizer_catalog(c);
    ensure_randomizer_orig_prices(c);
    // The starter pool is limited to retail models, so cut cars never enter it.
    const auto base_prices = career_base_prices(randomizer_orig_prices, online, false);

    std::vector<uint16_t> pool;
    pool.reserve(randomizer_retail_models.size());
    for (const uint16_t m : randomizer_retail_models)
    {
        if (m >= 175u)
        {
            continue;
        }
        if (starter_mode == "starter")
        {
            // Use the unshuffled base price for the $20,000 starter tier.
            if (base_prices[m] > 0u && base_prices[m] <= 2000u)
            {
                pool.push_back(m);
            }
        }
        else
        {
            pool.push_back(m);
        }
    }
    if (pool.empty())
    {
        pool = randomizer_retail_models;
    }
    if (pool.empty())
    {
        return;
    }

    uint64_t state = 0;
    if (!seed_text.empty())
    {
        state = hash_randomizer_seed(seed_text) ^ 0x5354415254455231ull;
    }
    else
    {
        std::random_device rd;
        const uint64_t now_ns = uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
        state = (uint64_t(rd()) << 32) ^ uint64_t(rd()) ^ now_ns ^ 0x5354415254455231ull;
    }

    SplitMix64 rng(state);
    const uint16_t model = pool[size_t(rng.next_bound(uint32_t(pool.size())))];
    const uint32_t paint_count = (std::max)(1u, uint32_t(c.rd8(0x40c648u + uint32_t(model))));
    const uint16_t paint = uint16_t(rng.next_bound(paint_count));

    // Populate garage slot 0 (0x4e448c, stride 0x2a0) identically to 0x4c446..0x4c4f1.
    std::memset(c.host(0x4e448cu), 0, 0x2a0u);
    c.wr16(0x4e4710u, paint);
    c.wr16(0x4e4712u, model);
    c.wr16(0x4e4714u, 0u);
    if (init_stock_car)
    {
        init_stock_car(model);
    }
    std::memcpy(c.host(0x51fc68u), c.host(0x4e448cu), 0x284u);
    c.wr16(0x4e448au, 0u); // selected_slot = 0
    c.wr16(0x4e4488u, 1u); // car_count = 1
    log << "New Career random starter car (" << starter_mode << "): model " << model
        << ", paint " << paint << " (seed=" << (seed_text.empty() ? "random" : seed_text) << ").\n" << std::flush;
}

void XboxQol::sync_career_prize_multiplier(Cpu& c, std::ostream& log)
{
    std::string want_mult;
    {
        std::lock_guard guard(lock);
        want_mult = settings.career_prize_multiplier;
    }
    if (want_mult == prize_multiplier_applied)
    {
        return;
    }

    auto parse_pct = [](const std::string& s) -> uint32_t
    {
        if (s == "1.5x") return 150u;
        if (s == "2x") return 200u;
        if (s == "2.5x") return 250u;
        if (s == "3x") return 300u;
        return 100u;
    };
    const uint32_t pct = parse_pct(want_mult);

    // Back up columns 0..3 (1st..4th prize money) of Season 1 (0x43a068), Season 2 (0x43a1e8),
    // and Event Races (0x43a368). Column 4 is the per-hit damage penalty and is never scaled.
    if (!prize_tables_backed_up)
    {
        for (uint32_t r = 0; r < 19u; ++r)
        {
            for (uint32_t col = 0; col < 4u; ++col)
            {
                orig_s1_prizes[r * 4u + col] = c.rd32(0x43a068u + (r * 5u + col) * 4u);
                orig_s2_prizes[r * 4u + col] = c.rd32(0x43a1e8u + (r * 5u + col) * 4u);
            }
        }
        for (uint32_t ev = 0; ev < 16u; ++ev)
        {
            for (uint32_t col = 0; col < 4u; ++col)
            {
                for (uint32_t lic = 0; lic < 7u; ++lic)
                {
                    orig_event_prizes[(ev * 4u + col) * 7u + lic] = c.rd32(0x43a368u + ((ev * 5u + col) * 7u + lic) * 4u);
                }
            }
        }
        prize_tables_backed_up = true;
    }

    auto scale = [pct](uint32_t orig) -> uint32_t
    {
        return uint32_t((uint64_t(orig) * uint64_t(pct)) / 100ull);
    };

    for (uint32_t r = 0; r < 19u; ++r)
    {
        for (uint32_t col = 0; col < 4u; ++col)
        {
            c.wr32(0x43a068u + (r * 5u + col) * 4u, scale(orig_s1_prizes[r * 4u + col]));
            c.wr32(0x43a1e8u + (r * 5u + col) * 4u, scale(orig_s2_prizes[r * 4u + col]));
        }
    }
    for (uint32_t ev = 0; ev < 16u; ++ev)
    {
        for (uint32_t col = 0; col < 4u; ++col)
        {
            for (uint32_t lic = 0; lic < 7u; ++lic)
            {
                const uint32_t orig = orig_event_prizes[(ev * 4u + col) * 7u + lic];
                c.wr32(0x43a368u + ((ev * 5u + col) * 7u + lic) * 4u, scale(orig));
            }
        }
    }

    prize_multiplier_applied = want_mult;
    if (pct == 100u)
    {
        log << "Restored original Career race cash prizes (1x).\n" << std::flush;
    }
    else
    {
        log << "Applied Career race cash prize multiplier (" << want_mult << ").\n" << std::flush;
    }
}

void XboxQol::apply_career_grid_size(Cpu& c, std::ostream& log)
{
    int want_grid = 6;
    {
        std::lock_guard guard(lock);
        want_grid = settings.career_grid_size;
    }
    if (want_grid <= 6 || want_grid > 16)
    {
        return;
    }
    if (c.rd32(0x51fc60u) != 0u)
    {
        return;
    }
    const uint32_t current_cars = c.rd32(0x523274u);
    if (current_cars < 2u)
    {
        return;
    }

    c.wr32(0x523274u, uint32_t(want_grid));
    if (c.eip == 0x128004u)
    {
        // Official Race setup (0x127f10) keeps the clamped car count in eax until 0x12812e / 0x128147
        // where it computes opponent_count = eax - DAT_00523270 for FUN_000797e0.
        c.r[0] = uint32_t(want_grid);
    }
    else if (c.eip == 0x133dacu || c.eip == 0x133dd6u)
    {
        // Both Event Race cases still hold the clamped car count in edx right after the switch ijmp.
        c.r[2] = uint32_t(want_grid);
    }
    log << "Expanded Career race grid to " << want_grid << " cars (course " << c.rd32(0x5235ccu)
        << ", hook 0x" << std::hex << c.eip << std::dec << ").\n" << std::flush;
}

void XboxQol::cap_career_race_audio_voices(Cpu& c, std::ostream& log)
{
    const uint32_t requested = c.rd32(c.r[4] + 8u);
    if (requested > 6u)
    {
        // Keep the stock 6-car voice pool (126 voices) so Xbox DirectSound never exceeds its 256-voice hardware cap.
        // Online crowded races override param_2 to 1 inside 0x1563a0 anyway via 0x69c80; voice playback in 0x14e100
        // already bounds-checks slot index < allocated voices.
        c.wr32(c.r[4] + 8u, 6u);
        log << "Capped Career race audio voice pools from " << requested << " to 6 for DirectSound stability.\n" << std::flush;
    }
}

void XboxQol::prepare_course_starting_grid(Cpu& c, XboxVirtualMemory& memory, std::ostream& log)
{
    // Exact retail baked grid slot counts for all 48 courses (0x00410618 table in default.xbe).
    static constexpr std::array<uint8_t, 48> k_baked_grid_slots = {
        6, 6, 6, 6, 8, 8, 8, 8,
        8, 8, 8, 8, 8, 16, 8, 8,
        2, 2, 6, 16, 12, 8, 8, 8,
        8, 8, 8, 8, 8, 8, 6, 8,
        8, 12, 12, 1, 1, 1, 1, 1,
        6, 6, 6, 6, 6, 6, 6, 6
    };

    // Hooked at 0x10d578 (return site of cross-page call 0x1062d0 inside 0x10d570, right before 0x10d4c0 and 0x10b1f0).
    const uint32_t ai_obj = c.r[6];
    if (!ai_obj || c.rd8(ai_obj + 0x2du) == 1u)
    {
        return;
    }

    const uint32_t course_id = c.rd32(0x5235ccu);
    const uint32_t total_cars = c.rd32(0x523274u);
    if (course_id >= 48u)
    {
        return;
    }

    // Extend the 10 AI rubberbanding float tables at 0x4362e0/0x4362e4 (5 levels x 2 tables) from 12 to 16 entries.
    // Retail FUN_00108170 indexes these by race rank (0..total_cars-1); ranks 12..15 read past the 12-float tables
    // into adjacent tables or 0.0f / pointer denormals / 5.0f on S-license / Season 2.
    if (total_cars > 12u && !ai_speed_tables_extended)
    {
        const uint32_t pool = memory.allocate_pool(c, 10u * 16u * 4u);
        if (pool)
        {
            for (uint32_t lvl = 0; lvl < 5u; ++lvl)
            {
                for (uint32_t which = 0; which < 2u; ++which)
                {
                    const uint32_t ptr_addr = 0x4362e0u + lvl * 20u + which * 4u;
                    const uint32_t orig_ptr = c.rd32(ptr_addr);
                    if (!orig_ptr)
                    {
                        continue;
                    }
                    const uint32_t dst_ptr = pool + (lvl * 2u + which) * 16u * 4u;
                    uint32_t last_val = 0;
                    for (uint32_t i = 0; i < 12u; ++i)
                    {
                        last_val = c.rd32(orig_ptr + i * 4u);
                        c.wr32(dst_ptr + i * 4u, last_val);
                    }
                    for (uint32_t i = 12u; i < 16u; ++i)
                    {
                        c.wr32(dst_ptr + i * 4u, last_val);
                    }
                    c.wr32(ptr_addr, dst_ptr);
                }
            }
            ai_speed_tables_extended = true;
            log << "Extended 10 AI rubberbanding speed tables at 0x4362e0/0x4362e4 from 12 to 16 entries.\n" << std::flush;
        }
    }

    if (!grid_table_backed_up)
    {
        for (uint32_t i = 0; i < 48u; ++i)
        {
            orig_grid_ptrs[i] = c.rd32(0x410618u + i * 4u);
        }
        grid_table_backed_up = true;
    }

    auto read_f32 = [&](uint32_t addr) -> float
    {
        const uint32_t bits = c.rd32(addr);
        float v = 0.f;
        std::memcpy(&v, &bits, 4);
        return v;
    };
    auto write_f32 = [&](uint32_t addr, float v)
    {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, 4);
        c.wr32(addr, bits);
    };

    const uint32_t wp_ptr = c.rd32(0x523700u);
    const int wp_count = int(int16_t(c.rd16(ai_obj + 0x3eu)));

    const uint8_t baked = k_baked_grid_slots[course_id];
    if (total_cars <= baked || baked < 4u)
    {
        // Restore original retail table pointer if previously overridden.
        if (c.rd32(0x410618u + course_id * 4u) != orig_grid_ptrs[course_id])
        {
            c.wr32(0x410618u + course_id * 4u, orig_grid_ptrs[course_id]);
        }
    }
    else if (expanded_grid_course == course_id && expanded_grid_cars == total_cars && expanded_grid_pool != 0u)
    {
        c.wr32(0x410618u + course_id * 4u, expanded_grid_pool);
    }
    else
    {
        if (!expanded_grid_pool)
        {
            expanded_grid_pool = memory.allocate_pool(c, 16u * 16u);
        }
        if (expanded_grid_pool)
        {
            const uint32_t orig_ptr = orig_grid_ptrs[course_id];
            const float x0 = read_f32(orig_ptr + 0u), y0 = read_f32(orig_ptr + 4u), z0 = read_f32(orig_ptr + 8u), yaw0 = read_f32(orig_ptr + 12u);
            const float x1 = read_f32(orig_ptr + 16u), y1 = read_f32(orig_ptr + 20u), z1 = read_f32(orig_ptr + 24u);
            const float x2 = read_f32(orig_ptr + 32u), z2 = read_f32(orig_ptr + 40u);

            static constexpr float k_pi = 3.14159265358979323846f;
            static constexpr float k_two_pi = 6.28318530717958647692f;
            auto wrap_pi = [](float a) -> float
            {
                while (a > k_pi) a -= k_two_pi;
                while (a < -k_pi) a += k_two_pi;
                return a;
            };
            auto wrap_2pi = [](float a) -> float
            {
                while (a < 0.f) a += k_two_pi;
                while (a >= k_two_pi) a -= k_two_pi;
                return a;
            };

            // Compact 6.0 units per staggered slot (12.0 per row in the same column), matching retail 16-car grids
            // on Desert Super Ring (5.77) and Buffalo Hill (6.00) so all 16 cars fit cleanly on every track.
            constexpr float k_step_s = 6.0f;

            bool used_spline = false;
            if (wp_ptr != 0u && wp_count >= 8 && wp_count <= 8192)
            {
                struct Waypoint
                {
                    float x, y, z, s;
                };
                std::vector<Waypoint> wp;
                wp.reserve(size_t(wp_count));
                float total_len = 0.f;
                for (int i = 0; i < wp_count; ++i)
                {
                    const uint32_t p = wp_ptr + uint32_t(i) * 0x14u;
                    const float wx = read_f32(p), wy = read_f32(p + 4u), wz = read_f32(p + 8u);
                    if (i > 0)
                    {
                        total_len += std::hypot(wx - wp.back().x, wz - wp.back().z);
                    }
                    wp.push_back({wx, wy, wz, total_len});
                }
                const float close_len = std::hypot(wp.front().x - wp.back().x, wp.front().z - wp.back().z);
                total_len += close_len;

                if (total_len > 200.f)
                {
                    auto sample_pos = [&](float s, float& ox, float& oy, float& oz)
                    {
                        while (s < 0.f) s += total_len;
                        while (s >= total_len) s -= total_len;
                        int lo = 0, hi = wp_count - 1;
                        while (lo < hi)
                        {
                            const int mid = (lo + hi + 1) / 2;
                            if (wp[size_t(mid)].s <= s) lo = mid;
                            else hi = mid - 1;
                        }
                        const int nxt = (lo + 1) % wp_count;
                        const float s_start = wp[size_t(lo)].s;
                        const float s_end = (nxt == 0) ? total_len : wp[size_t(nxt)].s;
                        const float seg = (std::max)(1e-4f, s_end - s_start);
                        const float t = std::clamp((s - s_start) / seg, 0.f, 1.f);
                        ox = wp[size_t(lo)].x + (wp[size_t(nxt)].x - wp[size_t(lo)].x) * t;
                        oy = wp[size_t(lo)].y + (wp[size_t(nxt)].y - wp[size_t(lo)].y) * t;
                        oz = wp[size_t(lo)].z + (wp[size_t(nxt)].z - wp[size_t(lo)].z) * t;
                    };
                    auto sample_tangent = [&](float s, float& tx, float& tz)
                    {
                        float ax = 0.f, ay = 0.f, az = 0.f;
                        float bx = 0.f, by = 0.f, bz = 0.f;
                        sample_pos(s - 2.0f, ax, ay, az);
                        sample_pos(s + 2.0f, bx, by, bz);
                        const float dx = bx - ax, dz = bz - az;
                        const float len = std::hypot(dx, dz);
                        if (len > 1e-4f)
                        {
                            tx = dx / len;
                            tz = dz / len;
                        }
                        else
                        {
                            tx = 1.f;
                            tz = 0.f;
                        }
                    };
                    auto project_xyz = [&](float px, float py, float pz, float fwd_x, float fwd_z, float& out_s, float& out_lat, float& out_cy)
                    {
                        float best_aligned_d2 = 1e30f;
                        float aligned_s = 0.f, aligned_lat = 0.f, aligned_cy = 0.f;
                        float best_any_d2 = 1e30f;
                        float any_s = 0.f, any_lat = 0.f, any_cy = 0.f;
                        for (int i = 0; i < wp_count; ++i)
                        {
                            const int j = (i + 1) % wp_count;
                            const float ax = wp[size_t(i)].x, ay = wp[size_t(i)].y, az = wp[size_t(i)].z;
                            const float bx = wp[size_t(j)].x, by = wp[size_t(j)].y, bz = wp[size_t(j)].z;
                            const float dx = bx - ax, dy = by - ay, dz = bz - az;
                            const float len2 = dx * dx + dz * dz;
                            const float t = len2 > 1e-6f ? std::clamp(((px - ax) * dx + (pz - az) * dz) / len2, 0.f, 1.f) : 0.f;
                            const float cx = ax + dx * t, cy = ay + dy * t, cz = az + dz * t;
                            const float d2 = (px - cx) * (px - cx) + (py - cy) * (py - cy) + (pz - cz) * (pz - cz);
                            const float seg_len = std::sqrt(len2);
                            const float inv = seg_len > 1e-4f ? 1.f / seg_len : 0.f;
                            const float tx = dx * inv, tz = dz * inv;
                            const float rx = tz, rz = -tx;
                            const float cand_s = wp[size_t(i)].s + seg_len * t;
                            const float cand_lat = (px - cx) * rx + (pz - cz) * rz;
                            if (d2 < best_any_d2)
                            {
                                best_any_d2 = d2;
                                any_s = cand_s;
                                any_lat = cand_lat;
                                any_cy = cy;
                            }
                            if ((tx * fwd_x + tz * fwd_z) > 0.3f && d2 < best_aligned_d2)
                            {
                                best_aligned_d2 = d2;
                                aligned_s = cand_s;
                                aligned_lat = cand_lat;
                                aligned_cy = cy;
                            }
                        }
                        if (best_aligned_d2 < 1e29f)
                        {
                            out_s = aligned_s;
                            out_lat = aligned_lat;
                            out_cy = aligned_cy;
                        }
                        else
                        {
                            out_s = any_s;
                            out_lat = any_lat;
                            out_cy = any_cy;
                        }
                    };

                    const float fwd0_x = std::sin(yaw0);
                    const float fwd0_z = std::cos(yaw0);
                    float s0 = 0.f, lat0 = 0.f, cy0 = 0.f;
                    float s1 = 0.f, lat1 = 0.f, cy1 = 0.f;
                    project_xyz(x0, y0, z0, fwd0_x, fwd0_z, s0, lat0, cy0);
                    project_xyz(x1, y1, z1, fwd0_x, fwd0_z, s1, lat1, cy1);
                    const float dy0 = y0 - cy0;

                    // Keep the retail two-column stagger centered cleanly within road width (avoid curb/wall clips on curves).
                    const float mid_lat = 0.5f * (lat0 + lat1);
                    float half_sep = 0.5f * std::abs(lat0 - lat1);
                    half_sep = std::clamp(half_sep, 2.8f, 4.5f);
                    const float sign0 = (lat0 >= lat1) ? 1.f : -1.f;
                    const float eff_lat0 = std::clamp(mid_lat + sign0 * half_sep, -6.0f, 6.0f);
                    const float eff_lat1 = std::clamp(mid_lat - sign0 * half_sep, -6.0f, 6.0f);

                    float t0x = 1.f, t0z = 0.f;
                    sample_tangent(s0, t0x, t0z);
                    const float theta0 = std::atan2(t0x, t0z);

                    for (uint32_t k = 0; k < 16u; ++k)
                    {
                        const uint32_t dst = expanded_grid_pool + k * 16u;
                        if (k == 0u)
                        {
                            write_f32(dst + 0u, x0);
                            write_f32(dst + 4u, y0);
                            write_f32(dst + 8u, z0);
                            write_f32(dst + 12u, yaw0);
                            continue;
                        }
                        const float sk = s0 - float(k) * k_step_s;
                        float cx = 0.f, cy = 0.f, cz = 0.f;
                        float tx = 1.f, tz = 0.f;
                        sample_pos(sk, cx, cy, cz);
                        sample_tangent(sk, tx, tz);
                        const float rx = tz, rz = -tx;
                        const float lat = (k % 2u == 0u) ? eff_lat0 : eff_lat1;
                        const float dtheta = wrap_pi(std::atan2(tx, tz) - theta0);
                        write_f32(dst + 0u, cx + rx * lat);
                        write_f32(dst + 4u, cy + dy0);
                        write_f32(dst + 8u, cz + rz * lat);
                        write_f32(dst + 12u, wrap_2pi(yaw0 + dtheta));
                    }
                    used_spline = true;
                }
            }

            if (!used_spline)
            {
                float bx = x2 - x0, bz = z2 - z0;
                const float blen = std::hypot(bx, bz);
                if (blen > 1e-4f)
                {
                    bx /= blen;
                    bz /= blen;
                }
                else
                {
                    bx = -std::sin(yaw0);
                    bz = -std::cos(yaw0);
                }
                const float off_x = x1 - x0 - bx * ((x1 - x0) * bx + (z1 - z0) * bz);
                const float off_z = z1 - z0 - bz * ((x1 - x0) * bx + (z1 - z0) * bz);
                for (uint32_t k = 0; k < 16u; ++k)
                {
                    const uint32_t dst = expanded_grid_pool + k * 16u;
                    const float dist = float(k) * k_step_s;
                    const float lx = (k % 2u == 0u) ? 0.f : off_x;
                    const float lz = (k % 2u == 0u) ? 0.f : off_z;
                    write_f32(dst + 0u, x0 + bx * dist + lx);
                    write_f32(dst + 4u, (k % 2u == 0u) ? y0 : y1);
                    write_f32(dst + 8u, z0 + bz * dist + lz);
                    write_f32(dst + 12u, yaw0);
                }
            }

            c.wr32(0x410618u + course_id * 4u, expanded_grid_pool);
            expanded_grid_course = course_id;
            expanded_grid_cars = total_cars;
            log << "Synthesized 16-car starting grid for course " << course_id << " (baked " << int(baked)
                << " slots, total " << total_cars << ", " << (used_spline ? "spline" : "linear")
                << ", wp=" << wp_count << ").\n" << std::flush;
        }
    }

    // Sync each car's initial AI lookahead waypoints to its actual grid slot when >6 cars are on a circuit course.
    // Retail FUN_001062d0 hardcodes ai+0x40 and ai+0xb0..0xd0 to start_line_wp+3..5, which sits around the final
    // corner for back-of-grid cars on 8..16-car grids, causing AI cars to steer off-track into walls/grass at start.
    const uint32_t race_type = c.rd32(0x52325cu);
    const bool rolling_start = (race_type == 3u) || (race_type == 6u && (c.rd32(0x4e4300u) & 0x2000u) != 0u);
    if (total_cars > 6u && !rolling_start && course_id != 0x10u && course_id != 0x11u &&
        wp_ptr != 0u && wp_count >= 8 && wp_count <= 8192)
    {
        const uint32_t grid_table = c.rd32(0x410618u + course_id * 4u);
        const uint32_t grid_slot = c.rd8(ai_obj + 0x2bu);
        if (grid_table != 0u && grid_slot < total_cars)
        {
            const uint32_t slot_addr = grid_table + grid_slot * 16u;
            const float gx = read_f32(slot_addr + 0u);
            const float gy = read_f32(slot_addr + 4u);
            const float gz = read_f32(slot_addr + 8u);
            const float gyaw = read_f32(slot_addr + 12u);
            const float fwd_x = std::sin(gyaw);
            const float fwd_z = std::cos(gyaw);

            int best_aligned = -1;
            float best_aligned_d2 = 1e30f;
            int best_any = 0;
            float best_any_d2 = 1e30f;
            for (int i = 0; i < wp_count; ++i)
            {
                const uint32_t p = wp_ptr + uint32_t(i) * 0x14u;
                const float wx = read_f32(p);
                const float wy = read_f32(p + 4u);
                const float wz = read_f32(p + 8u);
                const float d2 = (gx - wx) * (gx - wx) + (gy - wy) * (gy - wy) + (gz - wz) * (gz - wz);
                if (d2 < best_any_d2)
                {
                    best_any_d2 = d2;
                    best_any = i;
                }
                const uint32_t pn = wp_ptr + uint32_t((i + 1) % wp_count) * 0x14u;
                const float tx = read_f32(pn) - wx;
                const float tz = read_f32(pn + 8u) - wz;
                const float tlen = std::hypot(tx, tz);
                if (tlen > 1e-4f && ((tx * fwd_x + tz * fwd_z) / tlen) > 0.2f && d2 < best_aligned_d2)
                {
                    best_aligned_d2 = d2;
                    best_aligned = i;
                }
            }

            const int car_wp = (best_aligned >= 0) ? best_aligned : best_any;
            const int next_wp = (car_wp + 1) % wp_count;
            const int lookahead_wp = (next_wp + 5) % wp_count;

            c.wr16(ai_obj + 0x3au, uint16_t(next_wp));
            c.wr16(ai_obj + 0x3cu, uint16_t(next_wp));
            c.wr16(ai_obj + 0x36u, uint16_t(next_wp));
            c.wr16(ai_obj + 0x38u, uint16_t(next_wp));
            c.wr16(ai_obj + 0x40u, uint16_t(lookahead_wp));

            auto copy_wp_xyz = [&](int idx, uint32_t dst_addr)
            {
                const uint32_t src = wp_ptr + uint32_t((idx % wp_count + wp_count) % wp_count) * 0x14u;
                c.wr32(dst_addr + 0u, c.rd32(src + 0u));
                c.wr32(dst_addr + 4u, c.rd32(src + 4u));
                c.wr32(dst_addr + 8u, c.rd32(src + 8u));
            };
            copy_wp_xyz(lookahead_wp + 2, ai_obj + 0xb0u);
            copy_wp_xyz(lookahead_wp + 1, ai_obj + 0xbcu);
            copy_wp_xyz(lookahead_wp, ai_obj + 0xc8u);
        }
    }
}
