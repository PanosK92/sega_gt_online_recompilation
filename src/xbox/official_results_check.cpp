#include "xbox/dispatch.h"
#include "xbox/runtime.h"
#include "qol/xbox_qol.h"
#include <algorithm>
#include <ostream>
#include <stdexcept>
#include <string>

void verify_official_results(Cpu& image, const std::vector<PageFunction>& pages, uint32_t stack_top, std::ostream& log)
{
    std::vector<uint8_t> outcomes;
    const auto object = stack_top - 0x1000;
    auto finish = [&](uint32_t event, uint8_t license, uint8_t previous, uint8_t rank, uint8_t expected, bool ending)
    {
        Cpu guest;
        guest.mem = image.mem;
        guest.fs_base = stack_top - 0x2000;
        guest.wr32(guest.fs_base, UINT32_MAX);
        guest.r[4] = stack_top - 0x3000;
        guest.r[1] = object;
        std::memset(guest.host(object), 0, 0x100);
        guest.wr32(object + 12, object + 0x80);
        std::memset(guest.host(0x4e4328), 0, 0x4e4488 - 0x4e4328);
        std::memset(guest.host(0x430780), 0xff, 52); // empty car and goods notice queues
        std::memset(guest.host(0x59cefc), 0, 3);
        guest.wr32(0x4e4320, 60);
        guest.wr8(0x4e4332, license);
        const auto records = license == 6 ? 0x4e4373 : 0x4e4333;
        if (license == 6 && event == 18) std::memset(guest.host(records), 1, 18);
        guest.wr8(records + event, previous);
        guest.wr32(0x5236e4, event);
        guest.wr32(0x52327c, rank - 1);
        guest.push32(0xfffffff0);
        guest.eip = 0x128e40;
        for (unsigned batch = 0; guest.eip != 0xfffffff0; ++batch)
        {
            if (batch == 10000) throw std::runtime_error("Official result exceeded its dispatch limit");
            guest.eip = run_page(pages, guest);
        }
        auto record = [&](uint32_t address, size_t count) {
            outcomes.insert(outcomes.end(), guest.host(address), guest.host(address) + count);
        };
        record(0x4e4328, 0x160); // career records
        record(0x430780, 52);    // car and goods award queues
        record(0x59cefc, 3);     // notification flags
        record(object + 0x28, 4);
        if (guest.rd8(records + event) != expected || guest.rd32(object + 0x28) != uint32_t(ending) ||
            guest.r[4] != stack_top - 0x3000)
            throw std::runtime_error("Translated result mismatch for license " + std::to_string(license) +
                ", event " + std::to_string(event) + ", rank " + std::to_string(rank));
    };
    uint8_t normal_license = 0;
    for (uint32_t event = 0; event < 19; ++event)
    {
        if (event == image.rd32(0x439e70 + 4 * (normal_license + 1))) ++normal_license;
        for (uint8_t rank = 1; rank <= 3; ++rank)
        {
            finish(event, normal_license, 0, rank, rank, false);
            finish(event, 6, 0, rank, rank, event == 18 && rank == 1);
        }
    }
    finish(18, 6, 1, 1, 1, false);
    finish(18, 6, 2, 1, 1, true);
    const auto digest = sha256(outcomes);
    if (digest != "54806131c1cefaea50eaa8d1674bd404f2bc0abb0e1e7477b2057442bc868bd5")
        throw std::runtime_error("Compiled career records, prize queues or notices differ from original: " + digest);
    log << "38 Official Events: 114 translated podium results, repeat and improved Champion-final wins passed.\n";

    // Exercise the translated car picker with fresh Chronicle progress, then with Unlock everything.
    // The selector reads the same table in Quick Battle and Time Attack, with a 30th list for Chronicle.
    image.wr8(0x4e447e, 5);
    const auto records = image.host(0x4e4328);
    const std::vector<uint8_t> before(records, records + 0x160);
    auto select = [&](uint32_t mode, uint32_t maker)
    {
        Cpu guest;
        guest.mem = image.mem;
        guest.wr32(0x5235bc, mode);
        guest.r[4] = stack_top - 0x3000;
        guest.push32(object);
        guest.push32(maker);
        guest.push32(0xfffffff0);
        guest.eip = 0x79ab0;
        for (unsigned batch = 0; guest.eip != 0xfffffff0; ++batch)
        {
            if (batch == 10000) throw std::runtime_error("Car selector exceeded its dispatch limit");
            guest.eip = run_page(pages, guest);
        }
        uint32_t count = 0;
        while (count < 351 && guest.rd16(object + 6 + 2 * count) != 0xffff)
        {
            if (guest.rd16(object + 6 + 2 * count) != guest.rd16(0x416926 + maker * 0x584 + 2 * count))
                throw std::runtime_error("Unexpected car selector order");
            ++count;
        }
        return count;
    };
    if (select(8, 29) != 6) throw std::runtime_error("Unexpected initial Chronicle roster");
    XboxQol::unlock_car_catalog(image);
    if (select(8, 29) != 11) throw std::runtime_error("Chronicle roster did not unlock");
    for (uint32_t mode : {6u, 10u})
    {
        uint32_t count = 0;
        for (uint32_t maker = 0; maker < 29; ++maker)
            count += select(mode, maker);
        if (count != 164) throw std::runtime_error("Incomplete factory car roster");
    }
    if (!std::equal(before.begin(), before.end(), records))
        throw std::runtime_error("Unlocking the car catalog modified career records");
    log << "Unlock everything: 164 factory cars in Quick Battle and Time Attack, 11 Chronicle entries, records intact.\n";

    XboxQol cheats;
    Cpu guest;
    guest.mem = image.mem;
    guest.r[1] = object;
    auto visit = [&](uint32_t pc)
    {
        guest.eip = pc;
        cheats.observe_career_cheats(guest);
    };
    guest.wr32(0x4e4328, 1'300'000);
    guest.wr8(0x4e4331, 2);
    guest.wr8(0x4e4332, 2);
    visit(0x138990);
    visit(0x50650);
    if (guest.rd8(0x4e4332) != 2 || guest.rd32(0x4e4328) != 1'300'000)
        throw std::runtime_error("Disabled cheats affected Career");
    cheats.unlock_everything = true;
    auto season = [&](const char* name, uint8_t earned, uint8_t expected)
    {
        cheats.unlocked_season = name;
        guest.wr8(0x4e4331, earned);
        guest.wr8(0x4e4332, earned);
        for (uint32_t pc : {0x138990u, 0x137960u})
        {
            visit(pc);
            if (guest.rd8(0x4e4332) != expected || guest.rd8(0x4e4331) != earned)
                throw std::runtime_error("Incorrect Career season override");
            visit(0xc40f0);
            if (guest.rd8(0x4e4332) != earned || guest.rd32(0x4e4328) != 1'300'000)
                throw std::runtime_error("Unlock everything affected the earned license or money");
        }
    };
    season("current", 2, 5);
    season("current", 6, 6);
    season("first", 6, 5);
    season("champion", 2, 6);

    // Record a finished race and load its replay with the translated code, then look up first prize.
    auto call = [&](uint32_t pc, uint32_t event)
    {
        guest.r[4] = stack_top - 0x3000;
        guest.r[1] = object;
        guest.push32(0); // first place
        guest.push32(event);
        guest.push32(0xfffffff0);
        visit(pc);
        for (unsigned batch = 0; guest.eip != 0xfffffff0; ++batch)
        {
            if (batch == 10000) throw std::runtime_error("Race payout exceeded its dispatch limit");
            guest.eip = run_page(pages, guest);
        }
        return guest.r[0];
    };
    auto payout = [&](bool unlock, const char* name, uint32_t menu, uint32_t event, uint32_t prize)
    {
        cheats.unlock_everything = unlock;
        cheats.unlocked_season = name;
        std::memset(guest.host(object), 0, 0x400);
        guest.wr32(object + 8, object + 0x200);
        guest.wr32(0x523258, 0); // Career race, recorded and loaded as the race type
        guest.wr32(0x52325c, 0);
        guest.wr32(0x523274, 1);
        guest.wr32(0x5236e4, event);
        guest.r[1] = object;
        visit(menu);
        const uint32_t shown = call(0x129bc0, event);
        call(0x69750, event);
        call(0x69650, event);
        const uint32_t paid = call(0x129bc0, event);
        visit(0x135dfa);
        if (shown != prize || paid != prize)
            throw std::runtime_error("Race paid " + std::to_string(paid) + " of " + std::to_string(shown) + " shown, expected " + std::to_string(prize));
        if (guest.rd8(0x4e4332) != 2 || guest.rd8(0x4e4331) != 2)
            throw std::runtime_error("Race payout did not restore the earned license");
    };
    payout(false, "current", 0x137960, 33, guest.rd32(0x43a368 + (5 * 7 + 2) * 4));
    payout(true, "current", 0x137960, 33, guest.rd32(0x43a368 + (5 * 7 + 5) * 4));
    payout(true, "champion", 0x138990, 3, guest.rd32(0x43a1e8 + 3 * 5 * 4));
    log << "Unlock everything pays the prize shown for the borrowed license, then restores the earned one.\n";
    guest.r[1] = object;

    guest.wr8(object + 0x55, 0);
    visit(0x136680);
    if (!guest.rd8(object + 0x55)) throw std::runtime_error("Champion finale remained locked");
    guest.wr8(0x4e4345, 2);
    visit(0x128e40);
    guest.wr8(0x4e4345, 1);
    guest.wr8(0x59cefe, 1);
    visit(0x135d08);
    if (guest.rd8(0x4e4345) != 2 || guest.rd8(0x59cefe))
        throw std::runtime_error("Borrowed license consumed the season transition");

    // Let the translated new shop populate its availability array for
    // a fresh stock car without podiums, medals or previous purchases.
    guest.wr16(0x4e4488, 1);
    guest.wr16(0x4e448a, 0);
    std::memset(guest.host(0x4e448c), 0, 0x2a0);
    guest.wr32(0x4e4464, 0);
    unsigned unlocked = 0;
    for (uint32_t category = 0; category < 18; ++category)
    {
        const uint32_t offers = guest.rd32(0x438da8 + 4 * category);
        if (!offers) continue;
        guest.r[4] = stack_top - 0x3000;
        guest.r[0] = object;
        guest.r[2] = guest.r[6] = 0;
        guest.r[7] = category;
        guest.push32(category);
        guest.push32(0x116ba0);
        guest.eip = 0x1151b0;
        cheats.observe(guest, 0, 0, 0, log);
        for (unsigned batch = 0; guest.eip != 0x116ba0; ++batch)
        {
            if (batch == 10000) throw std::runtime_error("Parts shop exceeded its dispatch limit");
            guest.eip = run_page(pages, guest);
        }
        cheats.observe(guest, 0, 0, 0, log);
        if (guest.rd32(0x4e4464)) throw std::runtime_error("Parts availability leaked into save data");
        for (uint32_t i = 0; i < guest.rd32(0x438df8 + category * 4); ++i)
        {
            if (guest.rd16(offers + 20 * i + 16) == 0xffff) continue;
            if (guest.rd32(object + 4 * i) != 0) throw std::runtime_error("Prize part remained locked");
            ++unlocked;
        }
    }
    if (unlocked != 19) throw std::runtime_error("Unexpected number of prize parts");
    unsigned goods_count = 0;
    for (uint32_t rotation = 0; rotation < 8; ++rotation)
    {
        const auto goods = guest.rd32(0x425514 + 4 * rotation);
        for (uint32_t i = 0; i < 8 && guest.rd32(goods + 12 * i) != UINT32_MAX; ++i)
        {
            if (guest.rd32(goods + 12 * i + 8)) throw std::runtime_error("Garage good remained locked");
            ++goods_count;
        }
    }
    if (goods_count != 59) throw std::runtime_error("Unexpected number of garage goods");
    log << "All 19 prize parts and 59 rotating garage goods available without progress.\n";

    cheats.unlock_everything = false;
    cheats.unlimited_money = true;
    for (uint32_t pc : {0x69b64u, 0xc40f0u, 0xc0fc0u, 0x50650u, 0x4c7c0u, 0x97ca0u, 0x118bb0u, 0x116680u})
    {
        guest.wr32(0x4e4328, 0);
        visit(pc);
        if (guest.rd32(0x4e4328) != XboxQol::career_cash_cap || guest.rd8(0x4e4332) != 2)
            throw std::runtime_error("Career funds did not refill independently");
    }
    log << "Career season overrides, license restoration and independent cash refills passed.\n";
}
