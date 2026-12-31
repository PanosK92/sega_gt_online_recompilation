#define NOMINMAX
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <bcrypt.h>
#else
#include <immintrin.h>
#include <sys/mman.h>
#include <unistd.h>
#endif
#include "xbox/career_state.h"
#include "xbox/ethernet.h"
#include "xbox/guest_faults.h"
#include "xbox/runtime.h"
#include "xbox/disc.h"
#include "xbox/region_disc.h"
#include "cpu.h"
#include "xbox/native_services.h"
#include "xbox/dispatch.h"
#include "xbox/memory.h"
#include "xbox/files.h"
#include "xbox/crypto.h"
#include "xbox/threads.h"
#include "app/crash_report.h"
#include "app/graphics_settings.h"
#include "app/package_paths.h"
#include "audio/user_music.h"
#include "audio/xbox_audio.h"
#include "input/xbox_input.h"
#include "qol/factory_paints.h"
#include "qol/xbox_qol.h"
#include "render/xbox_graphics.h"
#include "qol/greek_localization.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <deque>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <map>
#include <thread>
#include <unordered_map>

using namespace xbox_runtime;

namespace
{
struct FastDispatchTable
{
    static constexpr uint32_t max_blocks = 0x3000;
    std::array<uint16_t, max_blocks> block_index{};
    struct Block
    {
        std::array<uint8_t, 256> tags{};
        std::array<uint8_t, 256> service_ids{};
    };
    std::vector<Block> blocks{1}; // Block 0 is empty.
    std::vector<XboxPlatformService> services{nullptr};

    uint16_t ensure_block(uint32_t pc)
    {
        const uint32_t b = pc >> 8;
        if (b >= max_blocks) return 0;
        if (!block_index[b])
        {
            block_index[b] = static_cast<uint16_t>(blocks.size());
            blocks.emplace_back();
        }
        return block_index[b];
    }

    void add_tag(uint32_t pc, uint8_t bit)
    {
        const uint16_t idx = ensure_block(pc);
        if (idx) blocks[idx].tags[pc & 255] |= bit;
    }

    void add_service(uint32_t pc, XboxPlatformService fn)
    {
        const uint16_t idx = ensure_block(pc);
        if (!idx) return;
        if (services.size() > 255) throw std::runtime_error("Too many native services for 8-bit dispatch ids");
        blocks[idx].tags[pc & 255] |= 4;
        blocks[idx].service_ids[pc & 255] = static_cast<uint8_t>(services.size());
        services.push_back(fn);
    }

    __forceinline uint8_t lookup(uint32_t pc, XboxPlatformService& out_service) const
    {
        const uint32_t b = pc >> 8;
        if (b >= max_blocks) return 0;
        const uint16_t idx = block_index[b];
        if (!idx) return 0;
        const auto& blk = blocks[idx];
        const uint8_t tag = blk.tags[pc & 255];
        if (tag & 4) out_service = services[blk.service_ids[pc & 255]];
        return tag;
    }
};

struct FastBatchArgs
{
    const FastDispatchTable* table;
    const PageFunction* pages;
    size_t page_count;
    XboxFiles* files;
    XboxGraphics* graphics;
    XboxInput* input;
    XboxAudio* audio;
    std::ostream* log;
    const uint32_t* car_render_return;
    const uint32_t* vehicle_return_pc;
    const uint32_t* link_result_return;
    const uint32_t* hud_return_pc;
    void (*on_observer)(void*);
    void (*on_indexed_material)(void*);
    void* callback_ctx;
    unsigned max_steps;
};

// Runs up to max_steps translated pages / native services under a single SEH
// frame. Returns a kernel import (0x8000xxxx) if hit, or 0 when returning to
// the outer scheduler loop.
template<bool HasGraphics>
__forceinline uint32_t run_fast_batch_loop(Cpu& c, const FastBatchArgs& a)
{
    uint32_t dyn0 = *a.car_render_return;
    uint32_t dyn1 = *a.vehicle_return_pc;
    uint32_t dyn2 = *a.link_result_return;
    uint32_t dyn3 = *a.hud_return_pc;
    uint32_t any_dyn = dyn0 | dyn1 | dyn2 | dyn3;
    const uint16_t* const blk_idx = a.table->block_index.data();
    const auto* const blks = a.table->blocks.data();
    const auto* const svcs = a.table->services.data();
    const auto* const pages = a.pages;
    const size_t page_count = a.page_count;
    auto* const graphics = a.graphics;
    auto& log = *a.log;
    const unsigned max_steps = a.max_steps;
    for (unsigned step = 0; step < max_steps; ++step)
    {
        const uint32_t pc = c.eip;
        if (pc >= 0x80000000u) return 0;
        const uint32_t b = pc >> 8;
        uint8_t tag = 0;
        XboxPlatformService service = nullptr;
        if (b < FastDispatchTable::max_blocks)
        {
            const uint16_t idx = blk_idx[b];
            if (idx)
            {
                const auto& blk = blks[idx];
                tag = blk.tags[pc & 255];
                if (tag & 4) service = svcs[blk.service_ids[pc & 255]];
            }
        }
        const bool dyn = any_dyn && ((pc == dyn0) || (pc == dyn1) || (pc == dyn2) || (pc == dyn3));
        if (tag || dyn)
        {
            if ((tag & 1) || dyn)
            {
                a.on_observer(a.callback_ctx);
                dyn0 = *a.car_render_return;
                dyn1 = *a.vehicle_return_pc;
                dyn2 = *a.link_result_return;
                dyn3 = *a.hud_return_pc;
                any_dyn = dyn0 | dyn1 | dyn2 | dyn3;
                if (c.eip != pc) continue;
            }
            if (tag & 2)
            {
                a.on_indexed_material(a.callback_ctx);
                continue;
            }
            if (tag & 4)
            {
                c.eip = service(c, *a.files, graphics, a.input, *a.audio, log);
                if constexpr (HasGraphics)
                {
                    if (c.eip == 0x2078f0 && (!any_dyn || (c.eip != dyn0 && c.eip != dyn1 && c.eip != dyn2 && c.eip != dyn3)))
                        a.on_indexed_material(a.callback_ctx);
                    if (graphics->flip_wait_pending()) return 0;
                }
                continue;
            }
        }
        const auto page = (pc - code_base) >> 12;
        if (page >= page_count || !pages[page]) c.untranslated(pc);
        const auto next = pages[page](c, pc);
        if constexpr (HasGraphics)
            graphics->consume_commands_inline(c, log);
        if ((next >> 16) == 0x8000) return next;
        c.eip = next;
        if constexpr (HasGraphics)
            if (graphics->flip_wait_pending()) return 0;
    }
    return 0;
}

uint32_t run_fast_batch_body(Cpu& c, const FastBatchArgs& a)
{
    return a.graphics ? run_fast_batch_loop<true>(c, a) : run_fast_batch_loop<false>(c, a);
}

uint32_t run_fast_batch(const std::vector<PageFunction>& pages, Cpu& c, const FastBatchArgs& a)
{
#ifdef _WIN32
    GuestFault fault;
    __try { return run_fast_batch_body(c, a); }
    __except (guest_memory_fault(GetExceptionInformation(), c, fault, a.graphics, a.log)) { report_guest_fault(pages, c, fault); }
#else
    auto& tf = thread_fault_scope();
    tf.cpu = &c;
    tf.graphics = a.graphics;
    tf.log = a.log;
    if (sigsetjmp(tf.env, 1) == 0)
    {
        tf.active = true;
        const uint32_t res = run_fast_batch_body(c, a);
        tf.active = false;
        return res;
    }
    report_guest_fault(pages, c, tf.fault);
#endif
}

}

uint32_t run_page(const std::vector<PageFunction>& pages, Cpu& cpu)
{
    const auto page = (cpu.eip - code_base) >> 12;
    if (page >= pages.size() || !pages[page]) cpu.untranslated(cpu.eip);
#ifdef _WIN32
    GuestFault fault;
    __try { return pages[page](cpu, cpu.eip); }
    __except (guest_memory_fault(GetExceptionInformation(), cpu, fault)) { report_guest_fault(pages, cpu, fault); }
#else
    auto& tf = thread_fault_scope();
    tf.cpu = &cpu;
    tf.graphics = posix_active_graphics();
    tf.log = nullptr;
    if (sigsetjmp(tf.env, 1) == 0)
    {
        tf.active = true;
        const uint32_t res = pages[page](cpu, cpu.eip);
        tf.active = false;
        return res;
    }
    report_guest_fault(pages, cpu, tf.fault);
#endif
}

void run_xbox(const std::filesystem::path& iso, std::ostream& log, const std::atomic_bool& quit,
              XboxEntry entry, bool widescreen, XboxGraphics* graphics, XboxInput* input, bool skip_intro,
              const std::atomic_int* race_difficulty, const std::atomic_int* race_extra_laps,
              std::atomic<RaceCheat>* race_cheat, const std::string& system_link_peer, unsigned console_language)
{
    XboxDisc disc(iso);
    auto [xbe, region] = disc.executable();
    prepare_region_image(xbe, region);
    const bool pal = region == XboxRegion::europe, japan = region == XboxRegion::japan;
    // Every verified image now uses the virtual addresses of the shared translation.
    auto word = [&](size_t offset)
    {
        uint32_t value;
        std::memcpy(&value, xbe.data() + offset, sizeof(value));
        return value;
    };
    Cpu c;
#ifdef _WIN32
    c.mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, 1ull << 32, MEM_RESERVE, PAGE_NOACCESS));
    if (!c.mem)
        throw std::runtime_error("Cannot reserve the x86 guest address space");
    auto release = [](uint8_t* mem) { VirtualFree(mem, 0, MEM_RELEASE); };
#else
    void* mapped = mmap(nullptr, 1ull << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mapped == MAP_FAILED)
        throw std::runtime_error("Cannot reserve the x86 guest address space");
    c.mem = static_cast<uint8_t*>(mapped);
    auto release = [](uint8_t* mem) { munmap(mem, 1ull << 32); };
#endif
    std::unique_ptr<uint8_t, decltype(release)> memory(c.mem, release);
    GuestMemoryHookGuard memory_hook_guard(graphics, &log, c.mem);
    auto commit_rw = [](void* ptr, size_t len) -> bool
    {
        if (!len) return true;
#ifdef _WIN32
        return VirtualAlloc(ptr, len, MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
        const uintptr_t lo = reinterpret_cast<uintptr_t>(ptr) & ~uintptr_t(4095);
        const uintptr_t hi = (reinterpret_cast<uintptr_t>(ptr) + len + 4095) & ~uintptr_t(4095);
        return mprotect(reinterpret_cast<void*>(lo), hi - lo, PROT_READ | PROT_WRITE) == 0;
#endif
    };
    auto decommit_pages = [](void* ptr, size_t len) -> bool
    {
        if (!len) return true;
#ifdef _WIN32
        return VirtualFree(ptr, len, MEM_DECOMMIT) != 0;
#else
        const uintptr_t lo = reinterpret_cast<uintptr_t>(ptr) & ~uintptr_t(4095);
        const uintptr_t hi = (reinterpret_cast<uintptr_t>(ptr) + len + 4095) & ~uintptr_t(4095);
        return mmap(reinterpret_cast<void*>(lo), hi - lo, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) != MAP_FAILED;
#endif
    };
    const auto base = word(0x104);
    const auto stack_size = word(0x130);
    constexpr uint32_t stack_top = 0x40000000;
    if (!commit_rw(c.host(base), word(0x108)) ||
        !commit_rw(c.host(stack_top - stack_size), stack_size))
        throw std::runtime_error("Cannot allocate the XBE image and startup stack");
    std::memcpy(c.host(base), xbe.data(), word(0x108));
    const auto section_table = word(0x120), section_count = word(0x11c);
    auto map_section = [&](uint32_t header, bool load) -> uint32_t
    {
        if (header < section_table || header >= section_table + section_count * 56 ||
            (header - section_table) % 56 != 0) return 0xc0000008;
        const auto section = header - base, start = word(section + 4), length = word(section + 8);
        const auto head = word(section + 28), tail = word(section + 32);
        const auto refs = c.rd32(header + 24);
        if (load && refs == 0)
        {
            if (!commit_rw(c.host(start), length)) return 0xc0000017;
            std::memset(c.host(start), 0, length);
            std::memcpy(c.host(start), xbe.data() + word(section + 12), std::min(length, word(section + 16)));
            c.wr16(head, c.rd16(head) + 1);
            c.wr16(tail, c.rd16(tail) + 1);
        }
        if (!load && !refs) return 0xc000000d;
        if (!load && refs == 1)
        {
            c.wr16(head, c.rd16(head) - 1);
            c.wr16(tail, c.rd16(tail) - 1);
            const auto low = c.rd16(head) ? (start + 4095) & ~4095u : start & ~4095u;
            const auto end = start + length;
            const auto high = c.rd16(tail) ? end & ~4095u : (end + 4095) & ~4095u;
            if (high > low && !decommit_pages(c.host(low), high - low))
                throw std::runtime_error("Cannot unmap an Xbox section");
        }
        c.wr32(header + 24, load ? refs + 1 : refs - 1);
        return 0;
    };
    for (uint32_t i = 0; i < section_count; ++i)
    {
        const auto header = section_table + 56 * i;
        if ((word(header - base) & 2) && map_section(header, true))
            throw std::runtime_error("Cannot preload an Xbox section");
    }
    // Retail compatibility profile. The CRT reads these two kernel exports
    // through pointers in the verified image's import table.
    constexpr uint32_t kernel_data = 0x70000000;
    if (!commit_rw(c.host(kernel_data), 4096))
        throw std::runtime_error("Cannot allocate Xbox kernel exports");
    if (c.rd32(0x29a7b8) != 0x80000142 || c.rd32(0x29a7e8) != 0x80000144)
        throw std::runtime_error("Unexpected Xbox CRT data imports");
    c.wr32(0x29a7b8, kernel_data);
    c.wr32(kernel_data, 0xc0000030);
    c.wr8(kernel_data + 4, 0xd3);
    c.wr32(0x29a7e8, kernel_data + 8);
    c.wr16(kernel_data + 8, 1);
    c.wr16(kernel_data + 12, 5838);
    c.wr16(kernel_data + 14, 1);
    if (c.rd32(0x29a790) != 0x800000a4)
        throw std::runtime_error("Unexpected Xbox launch data import");
    c.wr32(0x29a790, kernel_data + 24); // LaunchDataPage pointer is null on cold boot.
    if (c.rd32(0x29a7e4) != 0x80000146)
        throw std::runtime_error("Unexpected Xbox image name import");
    constexpr char disc_image[] = "\\Device\\CdRom0\\default.xbe";
    c.wr32(0x29a7e4, kernel_data + 32);
    c.wr16(kernel_data + 32, sizeof(disc_image) - 1);
    c.wr16(kernel_data + 34, sizeof(disc_image));
    c.wr32(kernel_data + 36, kernel_data + 40);
    std::memcpy(c.host(kernel_data + 40), disc_image, sizeof(disc_image));
    if (c.rd32(0x29a710) != 0x8000009c)
        throw std::runtime_error("Unexpected Xbox tick count import");
    constexpr uint32_t tick_count = kernel_data + 96;
    c.wr32(0x29a710, tick_count);
    if (c.rd32(0x29a7ac) != 0x80000164)
        throw std::runtime_error("Unexpected Xbox video pack import");
    c.wr32(0x29a7ac, kernel_data + 100);
    c.wr32(kernel_data + 100, 1);
    constexpr uint32_t shutdown_list = kernel_data + 16;
    c.wr32(shutdown_list, shutdown_list);
    c.wr32(shutdown_list + 4, shutdown_list);
    std::vector<PageFunction> pages(code_pages);
    register_pages(pages.data());
    if (entry == XboxEntry::champion_final_check)
    {
        verify_official_results(c, pages, stack_top, log);
        return;
    }
    if (c.rd32(0x29a724) != 0x80000143)
        throw std::runtime_error("Unexpected Xbox HDD key import");
    c.wr32(0x29a724, kernel_data + 112);
    const auto console_data = sgt::host::cache_directory() / "userdata" / "xbox";
    load_xbox_disk_key(console_data, c.host(kernel_data + 112));
    if (c.rd32(0x29a890) != 0x80000161 || c.rd32(0x29a728) != 0x80000145 || c.rd32(0x29a72c) != 0x80000162)
        throw std::runtime_error("Unexpected Xbox title key imports");
    const auto certificate = word(0x118);
    uint8_t certificate_key[16]{}, digest[20]{};
    const auto key_path = console_data / "certificate-key.bin";
    if (std::filesystem::exists(key_path))
    {
        std::ifstream key(key_path, std::ios::binary);
        if (!key.read(reinterpret_cast<char*>(certificate_key), sizeof(certificate_key)) ||
            key.peek() != std::char_traits<char>::eof())
            throw std::runtime_error("Invalid virtual Xbox certificate key");
    }
    // Each XBE certificate field independently derives a 16-byte kernel export.
    const auto derive_title_key = [&](uint32_t field, uint32_t storage) {
        xbox_hmac_sha1(certificate_key, sizeof(certificate_key), c.host(certificate + field), 16, nullptr, 0, digest);
        std::memcpy(c.host(storage), digest, 16);
    };
    derive_title_key(0xb0, kernel_data + 128);
    c.wr32(0x29a890, kernel_data + 128); // XboxLANKey
    derive_title_key(0xc0, kernel_data + 144);
    c.wr32(0x29a728, kernel_data + 144); // XboxSignatureKey
    // XAPI indexes the alternate key table using the title IDs at certificate + 0x5c.
    constexpr uint32_t alternate_keys = kernel_data + 160;
    for (uint32_t i = 0; i < 16; ++i)
        if (c.rd32(certificate + 0x5c + 4 * i))
            derive_title_key(0xd0 + 16 * i, alternate_keys + 16 * i);
    c.wr32(0x29a72c, alternate_keys); // XboxAlternateSignatureKeys
    c.r[4] = stack_top;
    XboxThreads threads;
    c.push32(XboxThreads::exit_pc);
    c.eip = word(0x128) ^ 0xa8fc57ab;
    log << std::format("{} default.xbe verified. Starting at 0x{:08x}\n",
                       pal ? "European" : japan ? "Japanese" : "US", c.eip) << std::flush;
    reset_xbox_clock();
    std::multimap<int64_t, uint32_t> timers;
    XboxVirtualMemory virtual_memory;
    const bool unlock_everything = input && input->qol && input->qol->unlock_everything;
    const bool unlimited_money = input && input->qol && input->qol->unlimited_money;
    if (unlock_everything)
    {
        XboxQol::unlock_car_catalog(c);
        log << "Unlock everything enabled. Career season " << input->qol->unlocked_season << ".\n";
    }
    if (unlimited_money) log << "Unlimited money enabled for Career.\n";
    const bool christmas_mode = input && input->qol && input->qol->christmas_mode;
    if (christmas_mode) XboxQol::install_christmas_mode(c);
    // Keep the guest shop, tuned rankings (0x56c90) and decade eligibility
    // consistent with saved cars even when their dealership is later hidden.
    // Several unfinished spec rows share the placeholder year 91.
    for (const auto& car : sgt::restored_cars)
        c.wr8(0x42dd84u + car.model * 0x18u, car.year);
    for (const auto& car : sgt::cut_car_specs)
    {
        const uint32_t row = 0x42dd78u + car.model * 0x18u;
        c.wr16(row + 0x0eu, car.displacement);
        c.wr16(row + 0x10u, car.torque);
        c.wr8(row + 0x12u, car.drivetrain);
        c.wr8(row + 0x13u, 0); // Not a rotary.
        c.wr16(row + 0x16u, car.rating);
    }

    // One allocation holds all four replacement lists, with one slot per model at most.
    uint32_t class_list = virtual_memory.allocate_contiguous(c, uint32_t(sgt::car_classes.size()) * 2u, 0u, 0xffffffffu, 16u);
    if (!class_list)
        throw std::runtime_error("Cannot allocate Xbox car class lists");
    for (uint32_t cls = 2; cls <= 5; ++cls)
    {
        const uint32_t class_entry = 0x410098u + cls * 8u;
        const uint32_t original = c.rd32(class_entry);
        const uint32_t count = c.rd32(class_entry + 4u);
        std::memcpy(c.host(class_list), c.host(original), count * 2u);
        uint32_t size = count;
        for (const auto& car : sgt::restored_cars)
            if (car.stock_class == cls)
                c.wr16(class_list + size++ * 2u, car.model);
        c.wr32(class_entry, class_list);
        c.wr32(class_entry + 4u, size);
        class_list += size * 2u;
    }

    const bool greek_language = console_language == sgt::greek::console_language_id;
    const unsigned xbox_console_language = greek_language ? 1u : console_language;
    sgt::greek::set_enabled(greek_language);
    sgt::greek::reset_session_cache();
    if (graphics)
    {
        graphics->reserve_push_buffer(c, virtual_memory);
        graphics->set_greek_language(greek_language);
    }
    XboxEthernet ethernet(system_link_peer);
    if (!ethernet.startup_error().empty()) log << "System Link is unavailable: " << ethernet.startup_error() << "." << std::endl;
    XboxFiles files(disc);
    files.set_backup_keys(c.host(kernel_data + 144), c.host(kernel_data + 112));
    XboxAudio audio(virtual_memory, pages);
    struct PhotoAudioBinding
    {
        XboxGraphics* g;
        PhotoAudioBinding(XboxGraphics* graphics_ptr, XboxAudio& audio_ref, const std::atomic_bool& quit_ref)
            : g(graphics_ptr)
        {
            if (g)
            {
                g->photo_audio = &audio_ref;
                g->quit_flag = &quit_ref;
            }
        }
        ~PhotoAudioBinding()
        {
            if (g)
            {
                g->photo_audio = nullptr;
                g->quit_flag = nullptr;
            }
        }
    } photo_audio_binding(graphics, audio, quit);
    std::optional<Cpu> interrupted;
    ThreadUnwinds unwinds;
    uint8_t interrupted_irql = 0;
    constexpr uint32_t dpc_return = 0xffffffe0;
    std::deque<uint32_t> pending_dpcs;
    const auto queue_dpc = [&](uint32_t dpc, uint32_t first, uint32_t second)
    {
        if (c.rd8(dpc + 2)) return false;
        c.wr8(dpc + 2, 1);
        c.wr32(dpc + 20, first);
        c.wr32(dpc + 24, second);
        pending_dpcs.push_back(dpc);
        return true;
    };
    unsigned timer_poll = 0;
    uint32_t phy_state = 0;
    uint32_t av_saved_address = 0;
    const uint32_t video_region = pal ? 0x00800300u : japan ? 0x00400200u : 0x00400100u; // PAL-I, NTSC-J or NTSC-M
    const uint32_t video_flags = widescreen ? 0x10000 : 0;
    uint32_t ethernet_interrupt = 0;
    int64_t next_vblank = 0;
    int64_t vblank_period = pal ? 200000 : 166667; // 100 ns units before display setup
    uint64_t vblank_count = 0;
    uint64_t last_flip_vblank = 0;
    uint64_t flip_wait_target = 0;
    constexpr uint32_t flip_vblank_object = 0xffffffa0;
#ifdef _WIN32
    std::unique_ptr<void, decltype(&CloseHandle)> idle_timer(
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS), CloseHandle);
#endif
    unsigned field_parity = 0;
    bool saw_vblank_wait = false;
    bool entered_game = false, entered_frame = false, completed_frame = false, recorded_atlas = false;
    // Widescreen/ultrawide guest aspect sync and undistorted edge-anchored race HUD state.
    enum class HudAnchor : uint8_t
    {
        none = 0,
        left = 1,
        center = 2,
        right = 3,
        auto_lr = 4,
        license = 5,
    };
    struct ScopeRestore
    {
        uint32_t ret_pc = 0;
        uint32_t sp = 0;
        uint32_t thread = 0;
        bool active() const { return ret_pc != 0; }
        bool returning(const Cpu& cpu) const { return ret_pc && cpu.eip == ret_pc && cpu.fs_base == thread && cpu.r[4] >= sp; }
        void clear() { ret_pc = sp = thread = 0; }
    };
    float last_synced_aspect = 0.f;
    float cached_stretch = 1.f, cached_inv_stretch = 1.f;
    bool wide_hud = false;
    uint64_t last_aspect_vblank = UINT64_MAX;
    float hud_meter_speed_kmh = 0.f;
    ScopeRestore race_frame_scope{};
    ScopeRestore hud_callback_scope{};
    HudAnchor hud_callback_anchor = HudAnchor::none;
    ScopeRestore temp_aspect_scope{};
    uint32_t saved_cf78_bits = 0, saved_cf7c_bits = 0;
    ScopeRestore minimap_scope{};
    uint32_t minimap_obj = 0, minimap_orig_x_bits = 0;
    ScopeRestore minimap_sub_scope{};
    ScopeRestore sprite_draw_scope{};
    uint32_t sprite_draw_ptr = 0, sprite_orig_scale_x_bits = 0, sprite_orig_origin_x_bits = 0, sprite_orig_flags = 0;
    ScopeRestore text_draw_scope{};
    HudAnchor text_draw_anchor = HudAnchor::none;
    uint32_t hud_return_pc = 0;
    const auto update_hud_return_pc = [&]
    {
        if (sprite_draw_scope.active())      hud_return_pc = sprite_draw_scope.ret_pc;
        else if (text_draw_scope.active())   hud_return_pc = text_draw_scope.ret_pc;
        else if (minimap_scope.active())     hud_return_pc = minimap_scope.ret_pc;
        else if (minimap_sub_scope.active()) hud_return_pc = minimap_sub_scope.ret_pc;
        else if (temp_aspect_scope.active()) hud_return_pc = temp_aspect_scope.ret_pc;
        else if (hud_callback_scope.active()) hud_return_pc = hud_callback_scope.ret_pc;
        else if (race_frame_scope.active())  hud_return_pc = race_frame_scope.ret_pc;
        else                                 hud_return_pc = 0;
    };
    std::array<HudAnchor, 1500> queued_sprite_anchor{};
    unsigned queued_hud_sprite_count = 0;
    std::vector<std::pair<uint32_t, HudAnchor>> queued_text_anchors;
    const auto rd_f32 = [&](uint32_t addr) -> float { return std::bit_cast<float>(c.rd32(addr)); };
    const auto wr_f32 = [&](uint32_t addr, float value) { c.wr32(addr, std::bit_cast<uint32_t>(value)); };
    const auto sync_guest_aspect = [&](float aspect)
    {
        cached_stretch = aspect / (4.f / 3.f);
        cached_inv_stretch = 1.f / cached_stretch;
        wide_hud = cached_inv_stretch < 0.999f;
        c.wr8(0x59cf80, cached_stretch > 1.01f ? 1 : 0);
        wr_f32(0x59cf78, cached_stretch);
        wr_f32(0x59cf7c, cached_inv_stretch);
        wr_f32(0x59cf84, aspect);
        last_synced_aspect = aspect;
        if (!wide_hud)
        {
            if (queued_hud_sprite_count)
            {
                queued_sprite_anchor.fill(HudAnchor::none);
                queued_hud_sprite_count = 0;
            }
            queued_text_anchors.clear();
        }
    };
    const auto resolve_sprite_anchor = [&](HudAnchor mode, uint32_t sprite_ptr) -> HudAnchor
    {
        if (mode == HudAnchor::none || !sprite_ptr) return HudAnchor::none;
        const uint32_t tex = c.rd32(sprite_ptr);
        if (!tex) return HudAnchor::none;
        const int32_t tex_w = static_cast<int32_t>(c.rd32(tex + 0x24));
        const float sx = std::abs(rd_f32(sprite_ptr + 0x10));
        if (tex_w > 0 && static_cast<float>(tex_w) * sx >= 600.f)
            return HudAnchor::none; // Full-screen fade/flash/letterbox covers the whole wide frame.
        const float x = rd_f32(sprite_ptr + 0x04);
        if (mode == HudAnchor::auto_lr) return x < 320.f ? HudAnchor::left : HudAnchor::right;
        if (mode == HudAnchor::license) return x > 360.f ? HudAnchor::right : HudAnchor::center;
        return mode;
    };
    const auto resolve_text_anchor = [](HudAnchor mode, float x) -> HudAnchor
    {
        if (mode == HudAnchor::none) return HudAnchor::none;
        if (mode == HudAnchor::auto_lr) return x < 320.f ? HudAnchor::left : HudAnchor::right;
        if (mode == HudAnchor::license) return x > 360.f ? HudAnchor::right : HudAnchor::center;
        return mode;
    };
    bool reported_language = false;
    bool entered_title = false;
    const bool trace_title = SDL_getenv("SGT_VERIFY_SCENES") != nullptr;
    const bool verify_boot = trace_title && SDL_getenv("SGT_VERIFY_BOOT");
    const bool check_legacy_import = SDL_getenv("SGT_CHECK_2002_IMPORT") != nullptr;
    uint32_t last_title_phase = UINT32_MAX, opening_frame = 0;
    const bool check_title_attract = trace_title && SDL_getenv("SGT_CHECK_TITLE_ATTRACT");
    uint32_t last_menu_phase = UINT32_MAX, last_menu_row = UINT32_MAX;
    uint32_t last_storage_phase = UINT32_MAX, storage_menu_row = UINT32_MAX;
    uint32_t last_career_phase = UINT32_MAX;
    uint32_t last_scene3_state = UINT32_MAX;
    uint32_t last_race_setup_update = 0;
    const bool check_time_attack = SDL_getenv("SGT_VERIFY_TIME_ATTACK") != nullptr;
    bool time_attack_started = false, time_attack_recorded = false, loaded_ghost_seen = false;
    const bool check_studio = SDL_getenv("SGT_CHECK_STUDIO") != nullptr;
    const bool check_gt_media = SDL_getenv("SGT_CHECK_GT_LABEL") != nullptr;
    const bool check_full_videos = check_gt_media && SDL_getenv("SGT_CHECK_FULL_VIDEOS");
    int video_layout = -1;
    uint32_t video_last_frame = 0, playing_video = 0;
    const bool check_online_entry = SDL_getenv("SGT_CHECK_ONLINE_ENTRY") != nullptr;
    uint32_t online_phase = UINT32_MAX, signin_phase = UINT32_MAX;
    std::array<int32_t, 4> matchmaking_state{-1};
    std::array<int32_t, 7> lobby_state{-1};
    std::array<uint32_t, 5> link_course_state{UINT32_MAX};
    const char* link_role = SDL_getenv("SGT_CHECK_SYSTEM_LINK");
    const bool check_link_race = check_online_entry && link_role;
    int link_first_finisher = -1;
    bool link_force_first = false;
    bool link_cheat_done = false, link_clock_seen = false, link_result_drawn = false;
    uint32_t link_result_return = 0, link_result_stack = 0, link_result_panel = 0;
    std::array<uint32_t, 8> last_media_state{UINT32_MAX};
    const bool check_local = SDL_getenv("SGT_CHECK_LOCAL_PLAYERS") != nullptr;
    const bool check_local_owned = SDL_getenv("SGT_CHECK_LOCAL_OWNED") != nullptr;
    uint32_t local_maker_row = UINT32_MAX;
    const bool check_quick_course = SDL_getenv("SGT_CHECK_QUICK_COURSE") != nullptr;
    uint32_t quick_maker = UINT32_MAX;
    bool local_result_seen = false;
    const bool check_photo = SDL_getenv("SGT_CHECK_CAREER_PHOTO") != nullptr;
    unsigned replay_photos = UINT32_MAX;
    unsigned transfer_row = UINT32_MAX, transfer_source = UINT32_MAX, replacement_row = UINT32_MAX;
    unsigned loaded_ghost_index = 0, loaded_ghost_ticks = 0;
    uint32_t studio_row = UINT32_MAX, studio_state = UINT32_MAX;
    uint32_t studio_filter = UINT32_MAX;
    uint32_t time_attack_course = UINT32_MAX;
    uint32_t time_attack_phase = UINT32_MAX, time_attack_choice = UINT32_MAX;
    const bool check_selector = SDL_getenv("SGT_VERIFY_CHRONICLE_SELECTOR") != nullptr;
    const bool check_options = SDL_getenv("SGT_VERIFY_OPTIONS") != nullptr;
    int last_options_row = -1, last_preset_phase = -1, last_preset_row = -1, last_applied_preset = -1;
    uint32_t last_options_value = UINT32_MAX;
    uint64_t voice_tick_due = 0;
    unsigned voice_timer_arms = 0, voice_tick_count = 0;
    int last_pad_phase = -1, last_pad_slot = -1;
    int last_grid_phase = -1, last_grid_cell = -1;
    bool last_custom_restored = false;
    bool verified_voice_tick = false;
    unsigned voice_packets_completed = 0;
    bool chronicle_records_drawn = false;
    uint32_t selector_phase = UINT32_MAX, selector_choice = UINT32_MAX, selector_car = UINT32_MAX;
    const bool check_gathering = trace_title && SDL_getenv("SGT_CHECK_GATHERING");
    const bool trace_gathering_start = check_gathering && SDL_getenv("SGT_TRACE_GATHERING_START");
    uint32_t gathering_phase = UINT32_MAX, gathering_cell = UINT32_MAX;
    bool gathering_driving = false;
    bool gathering_result = false;
    bool gathering_awarded = false;
    uint32_t last_race_phase = UINT32_MAX;
    const bool profile_race = trace_title && SDL_getenv("SGT_PROFILE_RACE");
    const bool profile_dispatch = profile_race && SDL_getenv("SGT_PROFILE_DISPATCH");
    CpuSampler cpu_sampler;
    int64_t dispatch_profile_end = 0;
    uint64_t dispatch_count = 0;
    uint32_t preceding_pc = 0;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> dispatch_edges;
    const bool fixed_quick_grid = profile_race || (trace_title && SDL_getenv("SGT_FIXED_QUICK_GRID"));
    bool quick_grid_seeded = false;
    uint32_t profile_car_row = UINT32_MAX;
    bool grid_countdown = false, green_flag = false, verified_vehicle_step = false;
    const bool check_drive = trace_title && SDL_getenv("SGT_VERIFY_DRIVING");
    const bool check_full_race = trace_title && SDL_getenv("SGT_VERIFY_FULL_RACE");
    uint32_t full_race_timer = 0;
    unsigned survival_heat = 0;
    bool full_race_finished = false, official_returned = false;
    uint32_t official_result = 0, official_credit = 0, official_requested = 0;
    uint32_t garage_sale_requested = 0, garage_sale_credit = 0;
    uint32_t raced_event = UINT32_MAX;
    uint32_t event_race_phase = UINT32_MAX, event_race_node = UINT32_MAX;
    uint32_t race_list_slot = UINT32_MAX, race_garage_model = UINT32_MAX;
    const bool select_race_car = check_full_race && SDL_getenv("SGT_CHECK_RACE_MODEL");
    const auto license_trial = [&] { return raced_event >= 49 && raced_event <= 53; };
    uint8_t prior_placing = 0;
    uint32_t official_record_address = 0;
    const bool check_mirror = trace_title && SDL_getenv("SGT_VERIFY_MIRROR");
    uint32_t last_camera_mode = UINT32_MAX;
    uint32_t driven_body = 0;
    bool throttle_seen = false, movement_seen = false, release_seen = false;
    bool timed_grid = false, crossed_start = false;
    bool pause_drawn = false, resumed = false;
    uint32_t pause_clock = 0, race_timer = 0;
    bool sound_closed = false, volume_edited = false, volume_restored = false;
    uint32_t sound_row = UINT32_MAX, saved_volume = 0;
    std::array<int32_t, 4> music_selection{-1};
    const bool check_purchase = trace_title && SDL_getenv("SGT_VERIFY_CAREER_PURCHASE");
    uint32_t shop_phase = UINT32_MAX, starting_money = 0, purchase_price = 0;
    uint32_t catalog_choice = UINT32_MAX, maker_choice = UINT32_MAX;
    uint32_t owned_garage_row = UINT32_MAX, official_node = UINT32_MAX, official_stage = UINT32_MAX, official_phase = UINT32_MAX;
    const auto map_event = [&](uint32_t map) {
        const auto stage = c.rd32(map + 0x10), node = c.rd32(map + 0x14);
        if (node == 99) return 49u + stage;
        return c.rd32(c.rd32(map + 0x88) + stage * 4) + node;
    };
    uint32_t official_choice = UINT32_MAX, official_answer = UINT32_MAX;
    uint16_t purchase_model = 0, purchase_slot = 0;
    uint8_t purchase_paint = 0;
    bool purchase_entered = false, bought_car = false, returned_with_car = false;
    const bool check_ending = check_purchase && SDL_getenv("SGT_VERIFY_ENDING_PRESENTATION");
    const bool check_career_storage = check_purchase && SDL_getenv("SGT_VERIFY_CAREER_STORAGE");
    const bool check_career_reload = trace_title && SDL_getenv("SGT_VERIFY_CAREER_RELOAD");
    uint32_t storage_dialog_choice = UINT32_MAX, load_action = UINT32_MAX;
    const bool check_champion_grid = check_purchase && SDL_getenv("SGT_VERIFY_CHAMPION_GRID");
    const bool check_champion_finish = check_champion_grid && SDL_getenv("SGT_VERIFY_CHAMPION_FINISH");
    const bool check_chronicle_finish = check_selector && SDL_getenv("SGT_VERIFY_CHRONICLE_FINISH");
    uint32_t chronicle_timer = 0, chronicle_state = UINT32_MAX;
    uint32_t chronicle_shop_phase = UINT32_MAX, chronicle_category = UINT32_MAX;
    bool chronicle_finished = false;
    const bool check_chronicle_retry = check_chronicle_finish && SDL_getenv("SGT_CHECK_CHRONICLE_RETRY");
    bool outside_podium = false;
    uint32_t champion_timer = 0, finish_balance = 0, prize_balance = 0, prize_phase = UINT32_MAX, prize_amount = 0;
    uint32_t champion_race_phase = UINT32_MAX, champion_replay_phase = UINT32_MAX;
    uint32_t champion_popup = UINT32_MAX;
    bool champion_finished = false, prize_paid = false, ending_returned = false;
    uint32_t champion_stage = UINT32_MAX;
    bool ending_started = false;
    uint32_t ending_phase = UINT32_MAX;
    const bool check_watch = trace_title && SDL_getenv("SGT_VERIFY_WATCH_RACE");
    const bool trace_watch_start = check_watch && SDL_getenv("SGT_TRACE_WATCH_START");
    const unsigned watch_cars = check_watch && SDL_getenv("SGT_CHECK_WATCH_CARS") ?
        unsigned(std::stoi(SDL_getenv("SGT_CHECK_WATCH_CARS"))) : 1;
    uint32_t watch_selection = UINT32_MAX, watch_fleet_phase = UINT32_MAX, watch_lap = UINT32_MAX;
    const bool check_watch_models = check_watch && SDL_getenv("SGT_CHECK_WATCH_MODELS");
    std::array<uint32_t, 4> watch_menu_state{UINT32_MAX};
    uint32_t watch_timer = 0, next_watch_clock = 600;
    bool watch_finished = false, watch_result = false;
    float start_x = 0, start_z = 0;
    uint32_t vehicle_return_pc = 0, vehicle_stack = 0;
    XboxCarMesh car_mesh;
    std::array<XboxCarMesh, 300> queued_car_meshes{};
    uint32_t car_render_stack = 0, car_render_thread = 0, car_render_return = 0;
    const char* menu_capture = SDL_getenv("SGT_CAPTURE_GARAGE_PREFIX");
    const bool check_garage_menu = menu_capture != nullptr;
    bool car_list_drawn = false, car_list_returned = false;
    bool album_drawn = false, album_empty = false, album_returned = false;
    const bool check_loaded_album = check_career_reload && SDL_getenv("SGT_CHECK_LOADED_ALBUM");
    const bool check_parts_shop = check_career_reload && SDL_getenv("SGT_CHECK_PARTS_SHOP");
    const bool check_garage_sale = check_career_reload && SDL_getenv("SGT_CHECK_GARAGE_SALE");
    const bool check_workshop = check_career_reload && SDL_getenv("SGT_CHECK_WORKSHOP");
    std::array<uint32_t, 5> workshop_state{UINT32_MAX};
    const bool check_dealer_sale = check_garage_sale && std::string_view(SDL_getenv("SGT_CHECK_GARAGE_SALE")) == "dealer";
    std::array<int32_t, 8> garage_sale_state{-1};
    uint32_t parts_offer_phase = UINT32_MAX, parts_offer_row = UINT32_MAX;
    uint32_t album_phase = UINT32_MAX, album_row = UINT32_MAX;
    uint32_t loaded_album_drawn = UINT32_MAX;
    int garage_parts_row = -1;
    bool parts_returned = false;
    uint32_t garage_hub_row = UINT32_MAX;
    int transmission_choice = -1;
    bool transmission_returned = false;
    uint32_t solo_popup = UINT32_MAX;
    uint16_t solo_day = 0;
    uint32_t garage_balance = 0;
    uint16_t garage_selected = 0, garage_count = 0;
    const bool check_race_mode = check_drive || check_full_race || check_watch || check_champion_finish || check_time_attack || check_studio || check_local || check_quick_course || check_selector || check_options;
    const auto verify_race_mode = [&]()
    {
        if (check_gathering && c.eip == 0x167a60 && c.rd32(c.r[1] + 4) == 0)
            log << "Gathering race initialized.\n" << std::flush;
        if ((trace_gathering_start && c.eip == 0x167a60 && c.rd32(c.r[1] + 4) == 8) ||
            (trace_watch_start && green_flag && c.eip == 0x11f280))
        {
            const auto tick = c.rd32(c.r[1] + 0xc4), body = c.rd32(0x4e3f38);
            if (body && tick <= 100 && tick % 5 == 0)
                log << std::format("{} start tick {}: x {:#x}, z {:#x}, heading {:#x}, pedal {}.\n",
                    c.eip == 0x167a60 ? "Gathering" : "Watch", tick, c.rd32(body + 0x2c0), c.rd32(body + 0x2c8),
                    c.rd32(body + 0x2d0), c.rd8(body + 0x846))
                    << std::flush;
        }
        if (check_gathering && !gathering_driving && c.eip == 0x167a60 && c.rd32(c.r[1] + 4) == 8 &&
            int32_t(c.rd32(c.r[1] + 0xc4)) > 0)
        {
            gathering_driving = true;
            log << "Gathering mission clock advanced to " << c.rd32(c.r[1] + 0xc4) << " ticks.\n" << std::flush;
        }
        if (check_gathering && c.eip == 0x94380)
        {
            const auto phase = c.rd32(c.r[1] + 0x18), x = c.rd32(0x4e3f28), y = c.rd32(0x4e3f2c);
            const auto cell = 6 * y + x;
            if (phase != gathering_phase || cell != gathering_cell)
                log << "Gathering selector phase " << phase << ", column " << x << ", row " << y << ".\n" << std::flush;
            gathering_phase = phase;
            gathering_cell = cell;
            if (phase == 2)
                gathering_driving = gathering_result = gathering_awarded = false;
        }
        if (check_gathering && !gathering_result && c.eip == 0x167a60 && c.rd32(c.r[1] + 4) == 9)
        {
            const auto mission = c.rd32(0x523288) * 10 + c.rd32(0x523284);
            if (mission >= 30) throw std::runtime_error("Unexpected Gathering record index");
            gathering_result = true;
            log << "Gathering mission " << mission << " medal " << int32_t(c.rd32(0x52328c))
                << ", result " << int32_t(c.rd32(0x523294)) << ", best " << int32_t(c.rd32(0x51fadc + 4 * mission))
                << ", best medal " << int(int8_t(c.rd8(0x51fb54 + mission))) << ".\n" << std::flush;
        }
        if (check_gathering && gathering_result && !gathering_awarded && c.eip == 0x963e0)
        {
            gathering_awarded = true;
            log << "Gathering reward flags " << c.rd32(0x4e43f4) << ".\n" << std::flush;
            log << "Gathering payout grade change " << c.rd32(c.r[1] + 0x34) << ".\n" << std::flush;
        }
        if (select_race_car && c.eip == 0xc0fc0 && c.rd32(c.r[1] + 0x10) == 3)
        {
            const auto slot = c.rd16(0x4e448a);
            purchase_model = c.rd16(0x4e4712 + slot * 0x2a0);
            if (race_garage_model != purchase_model || race_list_slot != UINT32_MAX)
                log << "Race car garage selected model " << purchase_model << ".\n" << std::flush;
            race_garage_model = purchase_model;
            race_list_slot = UINT32_MAX;
        }
        if (select_race_car && c.eip == 0xc3947 && c.rd32(c.r[7] - 0x14c + 0x10) == 6 && c.r[0] != race_list_slot)
        {
            race_list_slot = c.r[0];
            if (race_list_slot >= c.rd16(0x4e4488)) throw std::runtime_error("Invalid Change Car list slot");
            log << "Race car list highlighted model " << c.rd16(0x4e4712 + race_list_slot * 0x2a0) << ".\n" << std::flush;
        }
        if (check_full_race && c.eip == 0x137960)
        {
            const auto phase = c.rd32(c.r[1] + 0x24), node = c.rd32(c.r[1] + 0x10);
            if (phase != event_race_phase || node != event_race_node)
                log << "Event Race selector phase " << phase << ", node " << node << ".\n" << std::flush;
            event_race_phase = phase;
            event_race_node = node;
        }
        if (check_full_race && full_race_finished && c.eip == 0x11f280 &&
            (raced_event == 37 || raced_event == 39 || raced_event == 47) &&
            c.rd32(c.r[4]) == 0x125f0e && c.rd32(c.r[6] + 4) == 8 &&
            c.rd8(0x51fc55) > survival_heat && int32_t(c.rd32(0x5234b8)) < 0)
        {
            survival_heat = c.rd8(0x51fc55);
            full_race_finished = false;
            log << "Official survival heat " << survival_heat + 1 << " of " << unsigned(c.rd8(0x51fc54)) << " started.\n" << std::flush;
        }
        if (check_full_race && !full_race_finished && green_flag && c.eip == 0x11f280)
        {
            constexpr uint32_t route = 0x5236f8;
            if (raced_event == UINT32_MAX)
            {
                raced_event = c.rd32(0x5236e4);
                if (license_trial())
                {
                    if (c.rd32(0x523274) != 1 || c.rd8(0x4e4332) != raced_event - 49)
                        throw std::runtime_error("Expected the current license trial with one loan car");
                    log << "License loan car " << c.rd32(0x523338) << ", bronze limit "
                        << c.rd32(0x42dd38 + 12 * (raced_event - 49)) * c.rd32(0x4e4320) << " ticks.\n" << std::flush;
                }
                else
                {
                    if (raced_event >= 19 && (raced_event < 32 || raced_event > 47))
                        throw std::runtime_error("Expected a career race with a placing record");
                    official_record_address = (c.rd8(0x4e4332) == 6 ? 0x4e4373 : 0x4e4333) + raced_event;
                    prior_placing = c.rd8(official_record_address);
                }
                log << "Official timing started for event " << raced_event << ", prior placing "
                    << unsigned(prior_placing) << ".\n" << std::flush;
            }
            full_race_timer = c.r[1];
            const auto clock = c.rd32(full_race_timer + 0xc4), count = c.rd32(route);
            const auto body = c.rd32(0x4e3f38), node = c.rd32(route + 0x6c);
            if (clock % 5 == 0 && node < count && body)
            {
                const auto target = c.rd32(route + 8) + ((node + 3) % count) * 20;
                log << "Race navigation " << clock << ' ' << node << ' ' << c.rd32(route + 0x74)
                    << ' ' << c.rdf32(body + 0x2c0) << ' ' << c.rdf32(body + 0x2c8)
                    << ' ' << c.rdf32(body + 0x2d0) << ' ' << c.rdf32(target)
                    << ' ' << c.rdf32(target + 8) << ' ' << unsigned(c.rd8(body + 0x846)) << ".\n" << std::flush;
            }
        }
        if (full_race_timer && c.eip == 0x1252b0 && int32_t(c.rd32(0x5234b8)) > 0 &&
            c.rd32(full_race_timer + 0x84) == c.rd32(full_race_timer + 0x80))
        {
            log << "Official player finished " << c.rd32(full_race_timer + 0x84)
                << " laps at tick " << c.rd32(0x5234b8) << ". Place " << c.rd32(0x523478) + 1 << ".\n" << std::flush;
            full_race_finished = true;
            finish_balance = c.rd32(0x4e4328);
            full_race_timer = 0;
        }
        if (license_trial() && c.eip == 0x99110 && c.rd32(c.r[4]) == 0x125ddb &&
            c.rd32(c.r[6] + 0x1c) == 7)
        {
            const auto hud = c.rd32(0x4e4318);
            log << "License trial result failed, HUD tick " << c.rd32(hud + 0x28)
                << ", race reason 7.\n" << std::flush;
        }
        if (license_trial() && c.eip == 0x1360e0)
        {
            const bool passed = c.rd8(c.r[4] + 4) != 0;
            log << "License trial result " << (passed ? "passed" : "failed") << ", finish tick "
                << int32_t(c.rd32(0x5234b8)) << ".\n" << std::flush;
        }
        if (license_trial() && full_race_finished && !official_returned && c.eip == 0xc40f0 &&
            c.rd32(c.r[1] + 0x20) == 17 && !c.rd8(c.r[1] + 0x12))
        {
            const auto medal = c.rd8(0x4e43b6 + raced_event - 49);
            const auto best = c.rd32(0x4e43d0 + 4 * (raced_event - 49));
            if (!medal || medal > 3 || !best || c.rd8(0x4e4332) != raced_event - 48 ||
                c.rd32(0x4e4328) != finish_balance || c.rd16(0x4e4712) != purchase_model)
                throw std::runtime_error("The completed trial did not retain its license, time, balance and owned car");
            official_returned = true;
            owned_garage_row = UINT32_MAX;
            log << "Official event " << raced_event << " garage retained balance " << finish_balance << ", trial medal "
                << unsigned(medal) << ", best tick " << best << ", car " << purchase_model << ".\n" << std::flush;
        }
        // Observe consecutive player physics ticks without writing controller or vehicle state.
        if (check_drive && green_flag && !release_seen && c.eip == 0x3be60 &&
            c.r[1] == c.rd32(0x4e3f38) && (c.rd32(c.r[1] + 0xf0) & 4))
        {
            const auto body = c.r[1];
            const float x = c.rdf32(body + 0x2c0), z = c.rdf32(body + 0x2c8);
            const unsigned pedal = c.rd8(body + 0x846);
            if (!driven_body && !pedal)
            {
                driven_body = body;
                log << "Player pedal released at grid position " << x << ", " << z << ".\n" << std::flush;
            }
            if (body == driven_body && pedal && !throttle_seen)
            {
                throttle_seen = true;
                start_x = x;
                start_z = z;
                log << "Player accelerator sampled " << pedal << ".\n" << std::flush;
            }
            const auto dx = x - start_x, dz = z - start_z;
            if (throttle_seen && !movement_seen && pedal && c.rdf32(body + 0xc8) > 0 &&
                dx * dx + dz * dz >= 1.f)
            {
                movement_seen = true;
                log << "Player accelerated under translated physics: displacement " << dx << ", " << dz
                    << ", mapped throttle " << c.rdf32(body + 0xc8) << ".\n" << std::flush;
            }
            if (movement_seen && !pedal && body == driven_body)
            {
                release_seen = true;
                log << "Player accelerator released after driving.\n" << std::flush;
            }
        }
        // The race timer consumes the lap counter's one-tick crossing flags.
        if (check_drive && green_flag && !crossed_start && c.eip == 0x11f280)
        {
            constexpr uint32_t player_progress = 0x5236f8 + 0x68;
            const auto lap = c.rd32(player_progress + 12), flags = c.rd32(player_progress + 16);
            if (lap == 0) timed_grid = true;
            if (timed_grid && movement_seen && lap == 1 && (flags & 4))
            {
                race_timer = c.r[1];
                crossed_start = true;
                if (graphics) graphics->request_race_capture();
                log << "Player crossed the original start line on lap " << lap << ", node "
                    << c.rd32(player_progress + 4) << ", race clock " << c.rd32(c.r[1] + 0xc4)
                    << ".\n" << std::flush;
            }
        }
        if (c.eip == 0x15c020 && ((check_drive && pause_drawn && !sound_closed) ||
            (check_options && c.rd32(0x5235bc) == 22)))
        {
            const auto panel = c.r[1], phase = c.rd32(panel + 0x10), row = c.rd32(panel + 0x1c);
            if (check_options) last_options_row = -1;
            const auto volume = c.rd32(panel + 0x48);
            const std::array<int32_t, 4> music{int32_t(c.rd32(panel + 0x3c)), int32_t(c.rd32(panel + 0x44)),
                int32_t(c.rd32(panel + 0x54)), int32_t(c.rd32(panel + 0x58))};
            if (phase == 2 && music != music_selection)
            {
                log << "Sound source " << music[0] << ", track " << music[1] << ", albums "
                    << music[2] << ", tracks " << music[3] << ".\n" << std::flush;
                music_selection = music;
            }
            if (phase == 2 && row != sound_row)
            {
                if (sound_row == UINT32_MAX) saved_volume = c.rd8(0x5231ea);
                sound_row = row;
                log << "Original interactive sound panel drew row " << row << ".\n" << std::flush;
            }
            if (phase == 2 && row == 2 && !volume_edited && volume != saved_volume)
            {
                volume_edited = true;
                log << "Original music volume preview changed from " << saved_volume << " to "
                    << volume << ".\n" << std::flush;
            }
            if (phase == 3 && volume_edited && !volume_restored && c.rd32(panel + 0x78) == 1 &&
                volume == saved_volume && c.rd8(0x5231ea) == saved_volume)
            {
                volume_restored = true;
                log << "Original music volume restored on Cancel.\n" << std::flush;
            }
        }
        if (check_drive && crossed_start && release_seen && !resumed)
        {
            if (c.eip == 0x13fd80 && !pause_drawn && c.rd32(c.r[1] + 0x28) == 1 &&
                c.rd32(c.r[1] + 0x38) == 0)
            {
                pause_drawn = true;
                pause_clock = c.rd32(race_timer + 0xc4);
                log << "Original interactive race pause draw, kind " << c.rd32(c.r[1] + 0x24)
                    << ", clock " << pause_clock << ".\n" << std::flush;
            }
            if (sound_row != UINT32_MAX && !sound_closed && c.eip == 0x13fd80 && c.rd32(c.r[1] + 0x28) == 1)
            {
                if (c.rd32(race_timer + 0xc4) != pause_clock)
                    throw std::runtime_error("Race clock advanced while the sound panel was open");
                sound_closed = true;
                log << "Original pause menu returned from sound settings.\n" << std::flush;
            }
            if (pause_drawn && c.eip == 0x11f280 && c.r[1] == race_timer &&
                c.rd32(0x55bbbc) < 7 && c.rd32(race_timer + 0xc4) > pause_clock)
            {
                resumed = true;
                log << "Original race timer resumed after pause.\n" << std::flush;
            }
        }
        if (check_local_owned && c.eip == 0x7d230 && c.rd32(c.r[1] + 0x1c) == 0 && c.rd32(c.r[1] + 0xc8) == 2)
        {
            const auto row = c.rd32(c.r[1] + 0x30);
            if (row != local_maker_row)
                log << "Local player one manufacturer row " << row << ".\n" << std::flush;
            local_maker_row = row;
        }
        if ((check_watch || check_local) && c.eip == 0x7adc0)
        {
            const auto object = c.r[1];
            const auto selection = c.rd32(object + 0x64) & 0xffffff;
            if (selection != watch_selection)
            {
                watch_selection = selection;
                log << (check_local ? "Local" : "Watch") << " selector phase " << (selection & 255) << ", players " << ((selection >> 8) & 255)
                    << ", cars " << (selection >> 16) << ".\n" << std::flush;
            }
        }
        if (check_watch && c.eip == 0x8b2f0)
        {
            const auto phase = c.rd8(c.r[1] + 0x654);
            if (phase != watch_fleet_phase)
            {
                watch_fleet_phase = phase;
                log << "Watch fleet phase " << unsigned(phase) << ".\n" << std::flush;
            }
            if (check_watch_models && (phase == 3 || phase == 7))
            {
                const bool maker = phase == 3;
                const auto menu = c.rd32(c.r[1] + (maker ? 0x10 : 0x14));
                const auto stage = c.rd32(menu + (maker ? 0xc8 : 0x4dc));
                const auto row = c.rd32(menu + (maker ? 0x30 : 0x4e4));
                const auto slot = c.rd8(c.r[1] + 0x19);
                const std::array<uint32_t, 4> state{slot, phase, stage, row};
                if (state != watch_menu_state && (stage == 2 || (!maker && (stage == 4 || stage == 5))))
                {
                    log << "Watch " << (maker ? "makers" : "models") << " slot " << unsigned(slot)
                        << ", stage " << stage << ", row " << row << ", entries";
                    if (maker)
                    {
                        for (unsigned i = 0; i < std::min(29u, c.rd32(menu + 0xc4)); ++i)
                            log << ' ' << c.rd32(menu + 0x50 + i * 4);
                    }
                    else
                    {
                        const auto list = c.rd32(menu + 0x88);
                        for (unsigned i = 0; i < 351 && c.rd16(list + 0x2c4 + i * 2); ++i)
                            log << ' ' << c.rd16(list + 6 + i * 2);
                    }
                    log << ".\n" << std::flush;
                    watch_menu_state = state;
                }
            }
        }
        if (check_chronicle_finish && c.eip == 0x6c2b0 && chronicle_state != c.rd32(0x4e3f8c))
        {
            chronicle_state = c.rd32(0x4e3f8c);
            log << "Chronicle controller state " << chronicle_state << ", stage " << unsigned(c.rd8(0x51fb8c))
                << ", place index " << c.rd32(0x523478) << ".\n" << std::flush;
            if (chronicle_state == 0)
                log << "Chronicle starting selector entries " << unsigned(c.rd8(0x4e447e)) + 1 << ".\n" << std::flush;
            if (chronicle_state == 28)
            {
                const auto model = c.rd32(0x523338), classics = c.rd32(0x40fc3c);
                for (unsigned i = 0; i < 11; ++i)
                {
                    if (c.rd32(classics + 4*i) != model) continue;
                    const auto record = c.rd16(0x4e4468 + 2*i);
                    log << "Chronicle model " << model << " best place indices";
                    for (unsigned stage = 0; stage < 6; ++stage) log << ' ' << ((record >> (2*stage)) & 3);
                    log << ", unlocked selector entries " << unsigned(c.rd8(0x4e447e)) + 1 << ".\n" << std::flush;
                    break;
                }
            }
        }
        // Mode 3 of the Xbox category selector, 0x118bb0, owns the purchase
        // until it returns its points and modification mask to the parent.
        if (check_chronicle_finish && c.eip == 0x118bb0 && c.rd32(c.r[1] + 0x18) == 3)
        {
            const auto shop = c.r[1], phase = c.rd32(shop + 0x10), category = c.rd32(shop + 0x14);
            if (phase != chronicle_shop_phase || category != chronicle_category)
            {
                chronicle_shop_phase = phase;
                chronicle_category = category;
                log << "Chronicle shop phase " << phase << ", category " << category << ", mask "
                    << c.rd32(shop + 0x208) << ", points " << c.rd32(shop + 0x20c) << ".\n" << std::flush;
            }
        }
        if (check_chronicle_retry && !outside_podium && chronicle_finished && c.eip == 0x11f280 &&
            c.rd8(0x51fb8c) == 1 && int32_t(c.rd32(0x5234b8)) < 0 &&
            c.rd32(0x523478) >= 3 && c.rd32(0x523478) < c.rd32(0x523274) && c.rd32(c.r[1] + 0xc4) > 180)
        {
            outside_podium = true;
            log << "Chronicle player outside the podium at place " << c.rd32(0x523478) + 1 << ".\n" << std::flush;
        }
        if (check_chronicle_finish && chronicle_finished && c.eip == 0x120970 && c.rd8(0x51fb8c) == 1)
            log << "Chronicle stage two GO, mask " << c.rd32(0x523264) << ", points " << c.rd32(0x4e3c4c) << ".\n" << std::flush;
        if ((check_champion_finish || check_chronicle_finish) && green_flag && !champion_timer && !chronicle_timer && c.eip == 0x11f280)
        {
            const auto timer = c.r[1], laps = c.rd32(timer + 0x80);
            const bool expected_race = check_chronicle_finish
                ? c.rd32(0x5235bc) == 8 && c.rd8(0x51fb8c) == 0 && laps == 2
                : c.rd8(0x4e4332) == 6 && c.rd32(0x5236e4) == 18;
            if (!expected_race || !laps || laps > 99 ||
                c.rd32(0x52376c) || c.rd32(timer + 0x84) || int32_t(c.rd32(0x5234b8)) > 0)
                throw std::runtime_error("Unexpected finish-line checkpoint state");
            // Advance the lap counters while the player is still behind the
            // line. Original physics, crossing flags, timing and ranking run.
            c.wr32(0x52376c, laps);
            c.wr32(timer + 0x84, laps - 1);
            if (check_chronicle_finish) chronicle_timer = timer;
            else champion_timer = timer;
            log << (check_chronicle_finish ? "Chronicle" : "Champion") << " checkpoint armed on final lap " << laps << ".\n" << std::flush;
        }
        if (chronicle_timer && !chronicle_finished && c.eip == 0x1252b0 &&
            int32_t(c.rd32(0x5234b8)) > 0 && c.rd32(chronicle_timer + 0x84) == c.rd32(chronicle_timer + 0x80))
        {
            chronicle_finished = true;
            log << "Chronicle timed finish at tick " << c.rd32(0x5234b8) << ".\n" << std::flush;
        }
        if (champion_timer && !champion_finished && c.eip == 0x1252b0 &&
            int32_t(c.rd32(0x5234b8)) > 0 && c.rd32(champion_timer + 0x84) == c.rd32(champion_timer + 0x80))
        {
            champion_finished = true;
            finish_balance = c.rd32(0x4e4328);
            log << "Champion timed finish at tick " << c.rd32(0x5234b8) << ".\n" << std::flush;
        }
        if ((champion_finished || full_race_finished || chronicle_finished) && (c.eip == 0x1252b0 || c.eip == 0x126610))
        {
            const auto task = c.r[1], phase = c.rd32(task + 4);
            const bool replay = c.eip == 0x126610;
            if (license_trial() && !replay && phase == 9 && c.rd32(task + 8) == 30 * c.rd32(0x4e4320) &&
                c.rd8(0x4e4332) == raced_event - 48)
                log << "License award recorded at finish tick " << c.rd32(0x4e43d0 + 4 * (raced_event - 49)) << ".\n" << std::flush;
            auto& previous = replay ? champion_replay_phase : champion_race_phase;
            if (phase != previous)
            {
                previous = phase;
                if (replay && phase == 0) champion_popup = UINT32_MAX;
                log << (chronicle_finished ? "Chronicle " : full_race_finished ? "Official " : "Champion ") << (replay ? "replay" : "race") << " phase " << phase
                    << ", parent reason " << c.rd32(task + 0x1c) << ".\n" << std::flush;
                if (license_trial() && !replay && phase == 9)
                    log << "License finish countdown " << c.rd32(task + 8) << ", mode " << c.rd32(0x5235bc)
                        << ", scene " << c.rd32(0x4e3f8c) << ".\n" << std::flush;
            }
        }
        if ((champion_finished || chronicle_finished || full_race_finished || time_attack_recorded || check_studio) && c.eip == 0x13fd80 && c.rd32(c.r[1] + 0x28) == 1)
        {
            const auto kind = c.rd32(c.r[1] + 0x24), row = c.rd32(c.r[1] + 0x34);
            const auto selection = kind << 16 | row;
            if (champion_popup != selection)
            {
                champion_popup = selection;
                log << (check_studio ? "Replay Studio" : time_attack_recorded ? "Time Attack" : chronicle_finished ? "Chronicle" : full_race_finished ? "Official" : "Champion")
                    << " interactive popup " << kind << ", row " << row << ".\n" << std::flush;
            }
        }
        if ((champion_finished || full_race_finished) && c.eip == 0x135c00 && prize_phase != c.rd32(c.r[1] + 0x24))
        {
            prize_phase = c.rd32(c.r[1] + 0x24);
            if (!prize_phase)
            {
                if (full_race_finished)
                    official_result = c.rd32(0x52327c) + 1;
                prize_balance = c.rd32(0x4e4328);
                if (prize_balance != finish_balance)
                    throw std::runtime_error("Official replay changed the balance before the award");
            }
            log << (full_race_finished ? "Official" : "Champion") << " reward phase " << prize_phase
                << ", rank " << c.rd32(0x52327c) + 1 << ".\n" << std::flush;
        }
        if ((champion_finished || full_race_finished) && !prize_amount && c.eip == 0x12ce40 && c.rd32(c.r[1] + 0x44) == 10)
        {
            // Phase ten transfers the displayed total in installments. The final
            // 0x128bc0 call credits only the remainder.
            const auto total = int32_t(c.rd32(c.r[1] + 0x34));
            if (total < 100 || c.rd32(0x4e4328) != prize_balance)
                throw std::runtime_error("Unexpected Official cash-prize total or opening balance");
            prize_amount = uint32_t(total / 100) * 100;
            log << (full_race_finished ? "Official" : "Champion") << " cash-prize total " << prize_amount << " internal units.\n" << std::flush;
        }
        if (full_race_finished && !official_returned && prize_phase != UINT32_MAX &&
            c.eip == 0x6ff40)
        {
            const auto amount = int32_t(c.rd32(c.r[4] + 4));
            if (amount < 0)
                throw std::runtime_error("Unexpected debit during the Official award");
            const auto caller = c.rd32(c.r[4]);
            if (caller == 0xc4bc4 || caller == 0xc4bcf || caller == 0xc4c18)
            {
                garage_sale_requested += uint32_t(amount);
                garage_sale_credit += uint32_t(amount / 100) * 100;
            }
            else
            {
                official_requested += uint32_t(amount);
                official_credit += uint32_t(amount / 100) * 100;
            }
        }
        if (full_race_finished && !official_returned && prize_phase != UINT32_MAX &&
            c.eip == 0xc40f0 && c.rd32(c.r[1] + 0x20) == 17 && !c.rd8(c.r[1] + 0x12))
        {
            const auto balance = c.rd32(0x4e4328), record = uint32_t(c.rd8(official_record_address));
            const auto expected_record = official_result <= 3 && (!prior_placing || official_result < prior_placing)
                ? official_result : prior_placing;
            log << "Official award opened at " << finish_balance << ", displayed " << prize_amount
                << ", requested " << official_requested << ", credited " << official_credit
                << ", balance " << balance << ", result place " << official_result << ", event record " << record
                << ", model " << c.rd16(0x4e4712) << ".\n" << std::flush;
            if (garage_sale_requested)
                log << "Garage buyer requested " << garage_sale_requested << ", credited " << garage_sale_credit << ".\n";
            if (!prize_amount || official_requested / 100 * 100 != prize_amount ||
                balance != (std::min)(uint64_t(999999999ull), uint64_t(finish_balance) + official_credit + garage_sale_credit) ||
                official_result < 1 || official_result > 6 || record != expected_record ||
                c.rd16(0x4e4712 + 0x2a0 * c.rd16(0x4e448a)) != purchase_model)
                throw std::runtime_error("Official garage balance, event record or owned car disagrees with the result");
            official_returned = true;
            owned_garage_row = UINT32_MAX;
            log << "Official event " << raced_event << " garage retained balance " << balance << ", event record " << record
                << ", car " << purchase_model << ".\n" << std::flush;
        }
        if (champion_finished && !prize_paid && prize_phase == 4 && c.eip == 0x68dd0 &&
            c.rd32(0x4e3f8c) == 0x11 && c.rd32(c.r[4] + 4) == 0x5f)
        {
            const auto balance = c.rd32(0x4e4328);
            if (!prize_amount || balance != (std::min)(uint64_t(999999999ull), uint64_t(prize_balance) + prize_amount) ||
                c.rd8(0x4e4373 + 18) != 1)
                throw std::runtime_error("Champion final prize or first-place record missing");
            prize_paid = ending_started = true;
            log << "Champion prize credited " << balance - prize_balance << ", ending event 0x5f.\n" << std::flush;
        }
        if (prize_paid && ending_phase == 8 && !ending_returned && c.eip == 0xc40f0 &&
            c.rd32(c.r[1] + 0x20) == 17 && !c.rd8(c.r[1] + 0x12))
        {
            if (c.rd32(0x4e4328) != (std::min)(uint64_t(999999999ull), uint64_t(finish_balance) + prize_amount) ||
                !std::all_of(c.host(0x4e4373), c.host(0x4e4373) + 19, [](uint8_t place) { return place == 1; }) ||
                c.rd16(0x4e4712) != purchase_model || c.rd8(0x4e4710) != purchase_paint)
                throw std::runtime_error("Champion ending lost the credited balance, standings or purchased car");
            ending_returned = true;
            owned_garage_row = UINT32_MAX;
            log << "Champion garage retained " << c.rd32(0x4e4328) << " internal units, 19 first places and model "
                << purchase_model << ".\n" << std::flush;
            log << "Champion prize route returned to interactive garage.\n" << std::flush;
        }
        if (check_watch && green_flag && c.eip == 0x11f280)
        {
            if (c.rd32(0x52326c) != 5 || c.rd32(0x523274) != watch_cars)
                throw std::runtime_error("Watch grid differs from the selected fleet");
            const auto lap = c.rd32(0x5236f8 + 0x74), timer = c.r[1];
            if (check_watch_models && !watch_timer)
            {
                log << "Watch starting grid models";
                for (unsigned i = 0; i < watch_cars; ++i) log << ' ' << c.rd32(0x523338 + 4 * i);
                log << ".\n" << std::flush;
            }
            watch_timer = timer;
            const auto clock = c.rd32(timer + 0xc4);
            if (clock >= next_watch_clock)
            {
                log << "Watch car clock " << clock << ", lap " << lap << ", course node "
                    << c.rd32(0x5236f8 + 0x6c) << ".\n" << std::flush;
                next_watch_clock = clock + 600;
            }
            if (lap != watch_lap)
            {
                watch_lap = lap;
                log << "Watch car entered lap " << lap << ", clock " << c.rd32(timer + 0xc4) << ".\n" << std::flush;
            }
        }
        if (check_watch && watch_timer && !watch_finished && (c.eip == 0x1252b0 || c.eip == 0x11f280) &&
            int32_t(c.rd32(0x5234b8)) > 0 && c.rd32(watch_timer + 0x84) == c.rd32(watch_timer + 0x80))
        {
            watch_finished = true;
            log << "Watch car finished " << c.rd32(watch_timer + 0x84) << " laps at tick " << c.rd32(0x5234b8)
                << ".\n" << std::flush;
        }
        if (check_watch && watch_finished && !watch_result && c.eip == 0x142630)
        {
            watch_result = true;
            log << "Original Watch result controller entered.\n" << std::flush;
        }
        if (watch_result && graphics && c.eip == 0x13c570 && c.rd32(0x5230d0) == 14 &&
            c.rd32(c.r[1] + 0x18) + 1 == watch_cars && c.rd32(c.r[1] + 0x10) >= 60)
            graphics->observe_result_row();
        if (check_local && local_result_seen && graphics && c.eip == 0x13c570 &&
            c.rd32(0x5230d0) == 14 && c.rd32(c.r[1] + 0x18) + 1 == c.rd32(0x523270) &&
            c.rd32(c.r[1] + 0x10) >= 60)
            graphics->observe_result_row(true);
        if (check_studio && c.eip == 0x1477fb && studio_row != c.rd8(c.r[6] + 0x11))
        {
            studio_row = c.rd8(c.r[6] + 0x11);
            log << "Replay Studio selected row " << studio_row << ".\n" << std::flush;
        }
        if (check_studio && c.eip == 0x1459e0)
        {
            const auto editor = c.r[1];
            const auto filter = c.rd8(editor + 0x51) | (unsigned(c.rd8(editor + 0x53)) << 4);
            if (filter != studio_filter)
            {
                studio_filter = filter;
                log << "Studio editor filter " << (filter & 15) << ", enabled " << (filter >> 4) << ".\n" << std::flush;
            }
        }
        if (check_photo && c.eip == 0x11fa70)
        {
            const auto count = c.rd8(c.rd32(c.rd32(0x59cfe8) + 8));
            if (count != replay_photos)
                log << "Original replay shutter holds " << unsigned(count) << " photographs.\n" << std::flush;
            replay_photos = count;
        }
        if (check_photo && c.eip == 0x14d230)
            log << "Original photo transfer entered with " << unsigned(c.rd8(c.rd32(c.rd32(0x59cfe8) + 8)))
                << " photographs.\n" << std::flush;
        if (check_photo && c.eip == 0x14bb80 && c.rd32(c.r[1] + 0x3c) && replacement_row != c.rd32(c.r[1] + 0xc))
        {
            replacement_row = c.rd32(c.r[1] + 0xc);
            log << "Photo replacement row " << replacement_row << ".\n" << std::flush;
        }
        if (check_photo && c.eip == 0x14bb80 && !c.rd32(c.r[1] + 0x3c) && transfer_row != c.rd32(c.r[1] + 0xc))
        {
            transfer_row = c.rd32(c.r[1] + 0xc);
            log << "Photo transfer row " << transfer_row << ".\n" << std::flush;
        }
        if (check_photo && c.eip == 0x14c190 && c.rd32(c.r[1] + 4) == 7 && transfer_source != c.rd32(c.r[1] + 0x34))
        {
            transfer_source = c.rd32(c.r[1] + 0x34);
            log << "Photo transfer selected capture " << transfer_source << ".\n" << std::flush;
        }
        if (check_local && !local_result_seen && c.eip == 0x142630)
        {
            const auto players = c.rd32(0x523270);
            if (players < 2 || players > 4 || players != c.rd32(0x523274))
                throw std::runtime_error("Unexpected split-screen result field");
            if (check_local_owned)
                log << "Local race used models " << c.rd32(0x523338) << ' ' << c.rd32(0x52333c) << ".\n" << std::flush;
            log << "Local result finish ticks";
            for (unsigned i = 0; i < players; ++i) log << ' ' << int32_t(c.rd32(0x5234b8 + 4*i));
            log << ", places";
            for (unsigned i = 0; i < players; ++i) log << ' ' << c.rd32(0x523478 + 4*i) + 1;
            log << ".\n" << std::flush;
            local_result_seen = true;
        }
        if (check_quick_course && !check_local && !local_result_seen && c.eip == 0x142630)
        {
            log << "Quick Battle result on course " << c.rd32(0x5235cc) << ", finish tick "
                << int32_t(c.rd32(0x5234b8)) << ", place " << c.rd32(0x523478) + 1 << ".\n" << std::flush;
            local_result_seen = true;
        }
        if (check_local && c.eip == 0x205d10)
        {
            const auto pp = c.rd32(c.r[4] + 4);
            log << "Local display reset requested " << c.rd32(pp) << 'x' << c.rd32(pp + 4)
                << ", buffers " << c.rd32(pp + 12) << ", samples 0x" << std::hex << c.rd32(pp + 16)
                << ", flags 0x" << c.rd32(pp + 40) << ", refresh " << std::dec << c.rd32(pp + 44)
                << ", interval 0x" << std::hex << c.rd32(pp + 48) << ", targets";
            for (unsigned i = 0; i < 4; ++i)
            {
                const auto header = c.rd32(pp + 0x34 + 4*i);
                log << ' ' << header;
                if (header) log << '/' << c.rd32(header + 4) << '/' << c.rd32(header + 16);
            }
            log << std::dec << ".\n" << std::flush;
        }
        if (check_studio && c.eip == 0x6d220 && studio_state != c.rd32(0x4e3f8c))
        {
            studio_state = c.rd32(0x4e3f8c);
            if (studio_state == 1) studio_row = UINT32_MAX;
            log << "Replay Studio state " << studio_state << ", model " << c.rd32(0x523338)
                << ", course " << c.rd32(0x5235cc) << ".\n" << std::flush;
        }
        if (check_time_attack && c.eip == 0x124130)
        {
            const auto timer = c.r[1];
            const bool timing = c.rd32(timer + 0x14) != 0;
            const auto ghost_mode = c.rd32(timer + 0x24);
            if (!timing && (ghost_mode == 1 || ghost_mode == 2) && int32_t(c.rd32(timer + 0x348)) > 0)
            {
                loaded_ghost_index = ghost_mode;
                loaded_ghost_ticks = c.rd32(timer + 0x348);
            }
            if (!loaded_ghost_seen && timing && loaded_ghost_index && c.rd32(0x4e3f38 + loaded_ghost_index * 4))
            {
                const auto ghost = c.rd32(timer + 0x2c);
                const auto slot = loaded_ghost_index == 2 ? 2 : (c.rd32(timer + 0x10) ^ 1u);
                loaded_ghost_seen = true;
                log << "Time Attack racing the loaded ghost on course " << c.rd32(0x5235cc)
                    << ", model " << c.rd32(0x523338 + loaded_ghost_index * 4) << ", best " << loaded_ghost_ticks
                    << ", recorded inputs " << c.rd32(ghost + 0x1514 + 4 * slot) << ".\n" << std::flush;
            }
            if (timing && !time_attack_started)
            {
                time_attack_started = true;
                log << "Time Attack started timing the lap.\n" << std::flush;
            }
            if (!time_attack_recorded && c.rd8(timer + 0x28) && int32_t(c.rd32(timer + 0x348)) > 0)
            {
                const auto course = c.rd32(0x5235cc), category = c.rd8(0x51fd9c) % 3u;
                const auto best = c.rd32(timer + 0x348), ghost = c.rd32(timer + 0x2c);
                const auto recording = c.rd32(timer + 0x10);
                const auto model = c.rd8(timer + 0x38c);
                if (c.rd32(0x523258) != 3 || course >= 48 || recording > 1 || !ghost)
                    throw std::runtime_error("Unexpected Time Attack record or ghost slot");
                const auto bank = course * 3 + category, completed = recording ^ 1;
                if (c.rd32(0x51ddf8 + 40 * bank) != c.rd32(timer + 0x388) ||
                    c.rd8(0x51f478 + 10 * bank) != model || c.rd32(ghost + 12 + completed * 4) != best ||
                    c.rd8(ghost + 0x34) != completed)
                    throw std::runtime_error("Time Attack record or completed ghost disagrees with the lap result");
                time_attack_recorded = true;
                log << "Time Attack recorded a best lap of " << best << " ticks, course " << course
                    << ", category " << category << ", model " << unsigned(model)
                    << ", completed ghost slot " << completed << ".\n" << std::flush;
            }
        }
        if (check_time_attack && c.eip == 0x8dc4f)
            log << "Time Attack requested the selected ghost course.\n" << std::flush;
        if (check_time_attack && c.eip == 0xa9b60 && (time_attack_recorded || c.rd32(c.r[4]) == 0x6de0f))
            log << "Time Attack opened storage mode " << c.rd32(c.r[4] + 8) << ".\n" << std::flush;
        if ((check_quick_course || profile_race) && c.eip == 0x7bed0 && c.rd32(c.r[1] + 0xcc) == 2)
        {
            const auto pos = c.rd32(c.r[1] + 0x38);
            const auto count = std::min(29u, c.rd32(c.r[1] + 0xb8));
            if (pos < count || (profile_race && (pos == 98 || pos == 99)))
            {
                const auto maker = pos < count ? c.rd32(c.r[1] + 0x44 + 4 * pos) : pos;
                if (maker != quick_maker) log << "Quick Battle manufacturer " << maker << ".\n" << std::flush;
                if (profile_race && maker != quick_maker)
                    for (unsigned i = 0; i < count; ++i)
                        if (c.rd32(c.r[1] + 0x44 + 4*i) == 0)
                        {
                            log << "Race profile manufacturer row " << pos << ", Ford row " << i << ".\n" << std::flush;
                            break;
                        }
                quick_maker = maker;
            }
        }
        if (c.eip == 0x827a0 && ((check_time_attack && c.rd32(0x5235bc) == 10) ||
                                  ((check_quick_course || profile_race) && c.rd32(0x5235bc) == 6)))
        {
            const auto selector = c.r[1];
            const auto slot = c.rd32(selector + 0x80);
            const auto count = c.rd32(selector + 0xfc);
            if (c.rd32(selector + 0x7c) == 14 && slot < count && count <= 30)
            {
                if (time_attack_course != slot)
                {
                    const auto entry = c.rd32(selector + 0x84 + 4 * slot);
                    if ((check_quick_course || profile_race) && entry < 30)
                        log << "Quick Battle carousel slot " << slot << " of " << count << ", course "
                            << c.rd16(0x423b90 + entry * 14 + 6) << ".\n" << std::flush;
                    else if (check_time_attack)
                        log << "Time Attack carousel drew slot " << slot << " of " << count << ", entry "
                            << entry << ".\n" << std::flush;
                }
                time_attack_course = slot;
            }
            else time_attack_course = UINT32_MAX;
        }
        if (check_time_attack && c.eip == 0x87210 && c.rd32(0x5235bc) == 10)
        {
            const auto selector = c.r[1];
            const auto phase = c.rd32(selector + 0x4dc);
            const auto choice = phase == 4 ? c.rd32(selector + 0x4ec) : phase == 5 ? c.rd32(selector + 0x4f0) : 0;
            if (phase != time_attack_phase || choice != time_attack_choice)
                log << "Time Attack car phase " << phase << ", row " << choice << ".\n" << std::flush;
            time_attack_phase = phase;
            time_attack_choice = choice;
        }
        if (profile_race && c.eip == 0x87210 && c.rd32(0x5235bc) == 6)
        {
            const auto menu = c.r[1];
            const auto row = c.rd32(menu + 0x4e4);
            if (c.rd32(menu + 0x4dc) == 2 && row != profile_car_row && row < 351)
            {
                const auto list = c.rd32(menu + 0x88);
                for (unsigned i = 0; i < 351 && c.rd16(list + 0x2c4 + 2*i); ++i)
                    if (c.rd16(list + 6 + 2*i) == 24)
                    {
                        log << "Race profile car row " << row << ", Mustang row " << i << ".\n" << std::flush;
                        break;
                    }
                profile_car_row = row;
            }
        }
        if (check_options && c.eip == 0x1052c0 && c.rd32(0x5235bc) == 22 && c.rd32(c.r[1] + 0x10) == 1)
        {
            const int row = int(c.rd32(c.r[1] + 0x1c));
            if (row != last_options_row)
            {
                log << "Interactive Options row " << row << ".\n";
                if (row == 1 || row == 2)
                    log << "Options audio row " << row << " opened at "
                        << c.rd32(c.r[1] + (row == 1 ? 0x30 : 0x34)) << ".\n";
                log << std::flush;
            }
            // Working fields used by the original row handlers at 0x10597c.
            constexpr unsigned offsets[] = {0x2c, 0, 0, 0, 0, 0x5c, 0x60, 0x6c, 0, 0, 0x68, 0x7c, 0, 0x84, 0x80, 0x88};
            if (unsigned(row) < std::size(offsets) && offsets[row])
            {
                const auto value = c.rd32(c.r[1] + offsets[row]);
                if (row != last_options_row || value != last_options_value)
                    log << "Options selector row " << row << " value " << value << ".\n" << std::flush;
                last_options_value = value;
            }
            last_options_row = row;
        }
        if (check_options && c.eip == 0x1d16dc && voice_packets_completed != 3)
        {
            const auto slot = c.rd32(c.r[4] + 8);
            if (slot < 2 && c.rd32(c.r[4] + 12) == 0)
            {
                voice_packets_completed |= 1u << slot;
                if (voice_packets_completed == 3)
                    log << "Xbox voice callback completed both PCM packet slots.\n" << std::flush;
            }
        }
        if (check_options && !verified_voice_tick && c.eip == 0x1cf743)
        {
            const auto engine = c.rd32(0xa1057c);
            const auto due = c.rd64(engine + 0x68);
            if (++voice_tick_count <= 3)
                log << "Voice-mask timer callback deadline " << due << ".\n" << std::flush;
            if (voice_tick_due && due == voice_tick_due + 200000)
            {
                verified_voice_tick = true;
                log << "Voice-mask timer dispatched consecutive 20 ms deadlines.\n" << std::flush;
            }
            voice_tick_due = due;
        }
        if (check_options && c.eip == 0x100f60 && c.rd32(0x5235bc) == 22 && !c.rd32(c.r[1] + 0x1c))
        {
            const auto object = c.r[1];
            const int phase = int(c.rd32(object + 0x10)), slot = int(c.rd32(object + 0x18));
            if (phase != last_pad_phase || (phase == 3 && slot != last_pad_slot))
            {
                log << "Controller setup phase " << phase << ", binding slot " << slot << ".\n";
                if (phase == 0 || phase == 5)
                {
                    log << "Active controller bindings";
                    for (unsigned i = 0; i < 8; ++i) log << ' ' << unsigned(c.rd8(0x5231f4 + i));
                    log << ".\n";
                }
                if (phase == 4 && slot == 7)
                {
                    log << "Controller setup bindings";
                    for (unsigned i = 0; i < 8; ++i) log << ' ' << unsigned(c.rd8(object + 0x3d + i));
                    log << ".\n";
                }
                log << std::flush;
            }
            last_pad_phase = phase;
            last_pad_slot = slot;
            last_options_row = -1;
        }
        if (check_options && c.eip == 0x103e00 && c.rd32(0x5235bc) == 22)
        {
            const auto object = c.r[1];
            const int phase = int(c.rd32(object + 0x10));
            const int cell = int(c.rd32(object + 0x18) + 8 * c.rd32(object + 0x1c));
            if (phase != last_grid_phase || cell != last_grid_cell)
                log << "Options grid phase " << phase << ", cell " << cell << ", applied "
                    << c.rd32(object + 0x20) << ".\n" << std::flush;
            last_grid_phase = phase;
            last_grid_cell = cell;
            last_options_row = -1;
        }
        if (check_options && c.eip == 0x103410 && c.rd32(0x5235bc) == 22)
        {
            const auto object = c.r[1];
            const int phase = int(c.rd32(object + 0x10));
            const int row = int(c.rd32(object + (phase == 2 ? 0x1c : 0x18)));
            const int applied = int(c.rd32(object + 0x20));
            if (phase != last_preset_phase || row != last_preset_row || applied != last_applied_preset)
                log << "Options preset phase " << phase << ", row " << row << ", applied " << applied << ".\n" << std::flush;
            if (phase == 2 && row >= 0 && row < 8)
            {
                const unsigned offset = 4 * unsigned(row / 2);
                const bool restored = c.rd32(object + 0x24 + offset) == c.rd32(object + 0x44 + offset);
                if (phase != last_preset_phase || row != last_preset_row || restored != last_custom_restored)
                    log << "Custom voice row " << row << (restored ? " original." : " edited.") << '\n' << std::flush;
                last_custom_restored = restored;
            }
            last_preset_phase = phase;
            last_preset_row = row;
            last_applied_preset = applied;
            last_options_row = -1;
        }
        if (check_options && (c.eip == 0x1558b0 || c.eip == 0x154d50))
        {
            const auto caller = c.rd32(c.r[4]);
            if (caller == 0x105a41 || caller == 0x105af8)
            {
                const bool music = caller == 0x105a41;
                const auto index = c.rd32(c.r[6] + (music ? 0x30 : 0x34));
                const auto gain = c.rd32(c.r[4] + 4);
                if (index > 10 || gain != c.rd32(0x435dc8 + 4 * index))
                    throw std::runtime_error("Options audio gain differs from the Xbox slider table");
                log << "Options audio row " << (music ? 1 : 2) << " applied " << index
                    << " at " << int32_t(gain) << " millibels.\n" << std::flush;
            }
        }
        if (check_selector && c.eip == 0x51d10 && !chronicle_records_drawn && c.rd32(0x5235bc) == 8 &&
            c.rd32(c.r[1] + 0x10) == 0 && c.rd32(c.r[1] + 0x14) == 5)
        {
            chronicle_records_drawn = true;
            selector_phase = UINT32_MAX;
            log << "Chronicle drew the interactive classic records panel.\n" << std::flush;
        }
        if (check_selector && c.eip == 0x87210 && c.rd32(0x5235bc) == 8)
        {
            const auto phase = c.rd32(c.r[1] + 0x4dc);
            const auto choice = phase == 4 ? c.rd32(c.r[1] + 0x4ec) : 0;
            const auto car = c.rd32(c.r[1] + 0x4e4);
            if (phase == 2 && (selector_phase != phase || selector_car != car))
                log << "Chronicle highlighted car index " << car << ".\n" << std::flush;
            if (phase != selector_phase || choice != selector_choice)
                log << "Chronicle selector phase " << phase << ", transmission row " << choice << ".\n" << std::flush;
            selector_phase = phase;
            selector_choice = choice;
            selector_car = car;
        }
    };

    const auto verify_career = [&]()
    {

        if ((check_purchase || check_dealer_sale) && c.eip == 0x50650)
        {
            const auto phase = c.rd32(c.r[1] + 4);
            if (check_garage_menu && graphics && phase == 3) graphics->entered_showroom();
            if (phase != shop_phase)
                log << "Career shop phase " << phase << ".\n" << std::flush;
            shop_phase = phase;
        }
        if ((check_purchase || check_dealer_sale) && c.eip == 0x7bed0 && c.rd32(c.r[1] + 0xcc) == 2)
        {
            const auto maker = c.rd32(c.r[1] + 0x38);
            if (maker_choice != maker)
                log << "Career maker selection " << maker << ".\n" << std::flush;
            maker_choice = maker;
        }
        if (check_purchase && c.eip == 0x50420 && c.rd32(0x5230d0) == 14 && c.rd32(c.r[1] + 0x498) == 2)
        {
            const auto item = c.rd32(c.r[1] + 0x2e4);
            const auto model = c.rd16(c.rd32(c.r[1] + 0x324) + 6 + item * 2);
            if (model != catalog_choice)
            {
                catalog_choice = model;
                const auto price = c.rd16(c.rd32(0x42ede0) + model * 0x18 + 0x14) * 1000u;
                log << "Career catalog model " << model << ", price " << price << ", funds " << c.rd32(0x4e4328)
                    << ".\n" << std::flush;
            }
        }
        if (check_purchase && !purchase_entered && c.eip == 0x4c360 && c.rd32(c.r[1] - 8) == 5)
        {
            purchase_slot = c.rd16(0x4e4488);
            if (purchase_slot >= 351) throw std::runtime_error("Expected space for the career purchase");
            const auto dialog = c.r[1];
            const auto catalog = c.rd32(dialog - 0x17c);
            purchase_model = c.rd16(catalog + 6 + 2 * c.rd32(dialog - 0x1bc));
            purchase_paint = c.rd8(dialog - 0x1ac);
            purchase_price = c.rd16(c.rd32(0x42ede0) + 0x18 * purchase_model + 0x14) * 1000u;
            starting_money = c.rd32(0x4e4328);
            if (!purchase_price || starting_money < purchase_price)
                throw std::runtime_error("Unexpected price for starting career purchase");
            purchase_entered = true;
            bought_car = false;
        }
        if (purchase_entered && !bought_car && (c.eip == 0x50650 || c.eip == 0xc40f0) &&
            c.rd16(0x4e4488) == purchase_slot + 1 && (purchase_slot || !c.rd16(0x4e448a)) &&
            c.rd16(0x4e4712 + purchase_slot * 0x2a0) == purchase_model && c.rd8(0x4e4710 + purchase_slot * 0x2a0) == purchase_paint &&
            c.rd32(0x4e4328) == (unlimited_money ? XboxQol::career_cash_cap : starting_money - purchase_price))
        {
            bought_car = true;
            log << "Career purchase added model " << purchase_model << ", balance " << starting_money
                << " -> " << c.rd32(0x4e4328) << ".\n" << std::flush;
        }
        // Presentation-only fixture: the shop has released its task and the
        // career controller is about to create the next one. The translated
        // controller owns the entire ending and its return to the garage.
        if (check_ending && bought_car && !ending_started && c.eip == 0x6ae40 && c.rd32(0x4e3f8c) == 2)
        {
            c.wr8(0x4e4332, 6); // Champion license selects the late-career epilogue room.
            c.wr32(0x4e3f8c, 0x15);
            ending_started = true;
            log << "Career ending presentation fixture entered after purchase.\n" << std::flush;
        }
        if (ending_started && c.eip == 0xfad30 && ending_phase != c.rd32(c.r[1] + 0x20))
        {
            ending_phase = c.rd32(c.r[1] + 0x20);
            if (ending_phase == 1 && graphics) graphics->observe_new_movie();
            if (ending_phase == 4 && graphics) graphics->observe_ending_ramp();
            log << "Original ending presentation phase " << ending_phase << ".\n" << std::flush;
        }
        if (bought_car && !returned_with_car && c.eip == 0xc40f0 && c.rd32(c.r[1] + 0x20) == 17 && !c.rd8(c.r[1] + 0x12))
        {
            returned_with_car = true;
            if (graphics && menu_capture) graphics->observe_owned_career_hub(menu_capture);
            if (check_champion_grid)
            {
                c.wr8(0x4e4331, 6);
                c.wr8(0x4e4332, 6);
                std::memset(c.host(0x4e4373), 1, 18);
                if (c.rd8(0x4e4373 + 18)) throw std::runtime_error("Champion final already has a placing");
                log << "Champion map fixture supplied the 18 preceding wins.\n" << std::flush;
            }
            log << "Career garage interactive after purchase.\n" << std::flush;
        }
        if (returned_with_car && c.eip == 0xc40f0 && c.rd32(c.r[1] + 0x20) == 17 && !c.rd8(c.r[1] + 0x12))
        {
            const auto row = c.rd32(c.r[1] + 0x24);
            if (owned_garage_row != row)
                log << "Career owned garage row " << row << ".\n" << std::flush;
            owned_garage_row = row;
        }
        if (menu_capture && returned_with_car && c.eip == 0xc0fc0)
        {
            if (graphics) graphics->entered_my_garage(menu_capture);
            log << "Original My Garage update reached.\n" << std::flush;
            menu_capture = nullptr;
        }
        if (check_garage_menu && !garage_count && c.eip == 0xc0fc0 && c.rd32(c.r[1] + 0x10) == 3)
        {
            garage_balance = c.rd32(0x4e4328);
            garage_selected = c.rd16(0x4e448a);
            garage_count = c.rd16(0x4e4488);
            if (garage_count != 1 || garage_selected ||
                garage_balance != (unlimited_money ? XboxQol::career_cash_cap : starting_money - purchase_price))
                throw std::runtime_error("Unexpected inventory or balance after leaving the car shop");
            log << "My Garage opened with " << garage_count << " cars, slot " << garage_selected
                << ", balance " << garage_balance << ".\n" << std::flush;
        }
        // After the rows, 0xc2bc0 resolves the selected row and draws
        // its car status. EDI points at the sort table at object +0x14c.
        if (check_garage_menu && !car_list_drawn && c.eip == 0xc3947 &&
            c.rd32(c.r[7] - 0x14c + 0x10) == 6)
        {
            const auto slot = c.r[0];
            if (slot >= c.rd16(0x4e4488) || slot != c.rd16(0x4e448a))
                throw std::runtime_error("Change Car selected an unexpected inventory slot");
            car_list_drawn = true;
            log << "My Garage Change Car drew list row " << c.rd32(c.r[7] - 0x14c + 0x130)
                << " for model " << c.rd16(0x4e4712 + slot * 0x2a0) << ".\n" << std::flush;
        }
        if (car_list_returned && !parts_returned && c.eip == 0x93b10 && c.rd32(c.r[1] + 0x10) == 3)
        {
            const auto parts = c.r[1], row = c.rd32(parts + 0x14);
            if (row > 2 || !c.rd32(parts + 0x28) || c.rd32(parts + 0x40 + 4 * row) != 1)
                throw std::runtime_error("Garage Parts selector lost its active row or car status");
            if (garage_parts_row != int(row))
                log << "My Garage Parts selected row " << row << ".\n" << std::flush;
            garage_parts_row = int(row);
        }
        if (car_list_returned && !album_drawn && c.eip == 0xc01a0 && c.rd32(c.r[4]) == 0xc633c)
        {
            if (c.rd32(c.r[4] + 4) != 7 || c.rd32(c.r[4] + 8) != 0x430f50)
                throw std::runtime_error("Unexpected My Garage Photo Album layout");
            album_drawn = true;
            log << "My Garage drew the Photo Album menu.\n" << std::flush;
        }
        if (album_drawn && !album_empty && c.eip == 0x154b00 && c.rd32(c.r[4]) == 0xc1893)
        {
            album_empty = true;
            log << "My Garage Photo Album declined an empty selection.\n" << std::flush;
        }
        if (car_list_drawn && c.eip == 0xc0fc0)
        {
            const auto garage = c.r[1];
            const auto phase = c.rd32(garage + 0x10), row = c.rd32(garage + 0x14);
            if (phase == 3 && garage_hub_row != row)
            {
                garage_hub_row = row;
                log << "My Garage hub row " << row << ".\n" << std::flush;
            }
            if (phase == 24 && car_list_returned)
            {
                const auto at = c.rd32(garage + 0x43c), mt = c.rd32(garage + 0x440);
                if (at > 1 || mt != 1 - at || !c.rd32(garage + 0x444) || !c.rd32(garage + 0x448))
                    throw std::runtime_error("Unexpected Test Run transmission selector state");
                if (transmission_choice != int(mt))
                    log << "My Garage Test Run selected " << (mt ? "MT" : "AT") << ".\n" << std::flush;
                transmission_choice = int(mt);
            }
            const bool from_album = album_empty && !album_returned && row == 2;
            const bool from_parts = garage_parts_row == 1 && !parts_returned && row == 1;
            if (!transmission_returned && phase == 3 && ((!car_list_returned && row == 0) || from_parts || from_album || (transmission_choice == 1 && row == 4)))
            {
                const auto model = c.rd16(0x4e4712 + garage_selected * 0x2a0);
                if (!garage_count || c.rd16(0x4e4488) != garage_count || c.rd16(0x4e448a) != garage_selected ||
                    model != purchase_model || c.rd8(0x4e4710 + garage_selected * 0x2a0) != purchase_paint ||
                    c.rd32(0x4e4328) != garage_balance)
                    throw std::runtime_error("My Garage inventory or balance changed on submenu return");
                transmission_returned = transmission_choice == 1 && row == 4;
                album_returned |= from_album;
                parts_returned |= from_parts;
                car_list_returned = true;
                if (transmission_returned && SDL_getenv("SGT_VERIFY_TEST_RUN"))
                {
                    if (const auto* time = SDL_getenv("SGT_VERIFY_GARAGE_TIME"))
                    {
                        const std::string_view variant(time);
                        if (variant != "day" && variant != "evening" && variant != "night")
                            throw std::runtime_error("Unknown Test Run garage time fixture");
                        c.wr8(0x4e4462, variant == "day" ? 0 : variant == "evening" ? 1 : 2);
                        log << "Test Run garage time fixture set to " << variant << ".\n";
                    }
                }
                log << "My Garage returned from " << (transmission_returned ? "Test Run" : from_album ? "Photo Album" : from_parts ? "Garage Parts" : "Change Car")
                    << " with model " << model << ".\n" << std::flush;
            }
        }
        // Test Run returns from 0xbcfe0 with the original race entry populated.
        if (transmission_returned && c.eip == 0xc21ad)
        {
            const auto course = c.rd32(0x5235cc);
            solo_day = c.rd16(0x4e432c);
            if (course != 37u + c.rd8(0x4e4462) || course > 39 ||
                c.rd32(0x523338) != purchase_model || c.rd32(0x523378) != purchase_paint ||
                c.rd32(0x523270) != 1 || c.rd32(0x523274) != 1 || c.rd32(0x523278) != 9999999 ||
                c.rd32(0x5233b8) != uint32_t(transmission_choice))
                throw std::runtime_error("Unexpected car, paint, transmission or course in solo Test Run setup");
            log << "Test Run race setup verified for model " << purchase_model << (transmission_choice ? ", MT, course " : ", AT, course ")
                << course << ".\n" << std::flush;
        }
        if (transmission_returned && verified_vehicle_step && c.eip == 0x13fd80 && c.rd32(c.r[1] + 0x28) == 1)
        {
            const auto kind = c.rd32(c.r[1] + 0x24), row = c.rd32(c.r[1] + 0x34);
            if (solo_popup != (kind << 16 | row))
            {
                solo_popup = kind << 16 | row;
                log << "Solo Test Run popup " << kind << ", row " << row << ".\n" << std::flush;
            }
        }
        if (solo_popup != UINT32_MAX && ((c.eip == 0xc40f0 && c.rd32(c.r[1] + 0x20) == 17 && !c.rd8(c.r[1] + 0x12)) ||
            (c.eip == 0xc0fc0 && c.rd32(c.r[1] + 0x10) == 3)))
        {
            if (c.rd32(0x4e4328) != garage_balance || c.rd16(0x4e432c) != solo_day ||
                c.rd16(0x4e4488) != garage_count || c.rd16(0x4e448a) != garage_selected ||
                c.rd16(0x4e4712 + garage_selected * 0x2a0) != purchase_model ||
                c.rd8(0x4e4710 + garage_selected * 0x2a0) != purchase_paint)
                throw std::runtime_error("Solo Test Run exit changed career day, balance or owned car");
            log << "Solo Test Run returned to " << (c.eip == 0xc40f0 ? "career garage" : "My Garage")
                << " on day " << solo_day << " with balance " << garage_balance << ".\n" << std::flush;
            solo_popup = UINT32_MAX;
        }
        if (returned_with_car && c.eip == 0x136680)
        {
            const auto phase = c.rd32(c.r[1] + 0x34);
            if (license_trial() && full_race_finished && phase == 5 && official_phase != phase)
                log << "License map returned with level " << unsigned(c.rd8(0x4e4332)) << ", medal "
                    << unsigned(c.rd8(0x4e43b6 + raced_event - 49)) << ", best tick " << c.rd32(0x4e43d0 + 4 * (raced_event - 49)) << ".\n" << std::flush;
            if (official_phase != phase)
                log << "Career Official map phase " << phase << ".\n" << std::flush;
            official_phase = phase;
            if (check_champion_grid && phase == 5 && !c.rd32(c.r[1] + 0x3c))
            {
                const auto stage = c.rd32(c.r[1] + 0x10);
                if (champion_stage != stage)
                    log << "Champion map stage " << stage << ".\n" << std::flush;
                champion_stage = stage;
            }
            if (phase != 13) official_choice = UINT32_MAX;
            if (phase != 14) official_answer = UINT32_MAX;
            if (phase == 5 && !c.rd32(c.r[1] + 0x3c))
            {
                const auto stage = c.rd32(c.r[1] + 0x10);
                const auto node = c.rd32(c.r[1] + 0x14);
                if (official_node != node || official_stage != stage)
                {
                    if (!stage) log << "Career Official stage zero node " << node << ".\n";
                    log << "Official map selection stage " << stage << ", node " << node << ".\n" << std::flush;
                }
                official_node = node;
                official_stage = stage;
            }
        }
        if (official_phase == 14 && c.eip == 0x13fd80 && c.rd32(c.r[1] + 0x20) == 0x181 &&
            c.rd32(c.r[1] + 0x28) == 1)
        {
            const auto answer = c.rd32(c.r[1] + 0x34);
            if (official_answer != answer)
                log << "Career Official entry dialog drew choice " << answer << ".\n" << std::flush;
            official_answer = answer;
        }
        if (returned_with_car && c.eip == 0x129d40 && c.rd32(c.r[1] - 0x6c) == 14)
        {
            const auto event = map_event(c.r[1] - 0xa0);
            const bool accepted = c.rd32(c.r[4] + 4) == 0;
            log << "Career Official confirmation " << (accepted ? "accepted" : "declined") << " for event "
                << event << ".\n" << std::flush;
        }
        if (returned_with_car && c.eip == 0x137700 && c.rd32(0x5230d0) == 14 &&
            c.rd32(c.r[1] + 0x34) == 13)
        {
            const auto choice = c.rd32(c.r[1] + 0x2c);
            if (choice != official_choice)
                log << "Career Official event " << map_event(c.r[1]) << " drew entry row " << choice << ".\n" << std::flush;
            official_choice = choice;
        }
    };

    const bool observe_online_media_and_cheats_enabled = check_gt_media || check_online_entry || race_cheat;
    const auto observe_online_media_and_cheats = [&]()
    {
        if (check_gt_media && c.eip == 0x63240)
        {
            const auto media = c.r[1], phase = c.rd32(media + 0x14), row = c.rd32(media + 0x58);
            if (check_full_videos)
            {
                const int layout = phase == 19 ? int(c.rd32(media + 0x2c)) : -1;
                if (layout >= 0 && layout != video_layout)
                    log << "GT Garage video " << c.rd32(media + 0xac) << " fullscreen " << layout << ".\n" << std::flush;
                if (phase == 19)
                {
                    playing_video = c.rd32(media + 0xac);
                    const auto movie = c.rd32(0x59582c);
                    if (movie && c.rd32(movie + 0x14))
                        video_last_frame = std::max(video_last_frame, c.rd32(movie + 0x6c));
                }
                else if (video_layout >= 0)
                {
                    log << "GT Garage video " << playing_video << " ended at frame " << video_last_frame
                        << " in gallery phase " << phase << ".\n" << std::flush;
                    video_last_frame = 0;
                }
                video_layout = layout;
            }
            const auto count = phase == 4 ? 8u : phase == 7 ? c.rd32(media + 0x60) :
                phase == 8 ? c.rd32(media + 0xb0) : phase == 11 ? c.rd32(media + 0x64) :
                phase == 12 ? c.rd32(media + 0x68) : 0u;
            const auto item = phase == 8 && row < count ? c.rd32(media + 0xb4 + 4 * row) :
                phase == 12 ? c.rd32(media + 0x70) : phase == 15 ? c.rd32(media + 0xa8) :
                phase == 19 ? c.rd32(media + 0xac) : 0u;
            const auto text_page = phase == 4 ? 0x40u : phase == 7 ? 0x48u : phase == 15 ? 0x50u : 0u;
            const std::array<uint32_t, 8> state{phase, row, count, item, c.rd32(media + 0x90), c.rd32(media + 0x98),
                text_page ? c.rd32(media + text_page) : 0u, text_page ? c.rd32(media + text_page + 4) : 0u};
            if (state != last_media_state)
            {
                log << "GT Garage state";
                for (auto field : state) log << ' ' << field;
                log << ".\n" << std::flush;
                last_media_state = state;
            }
        }
        if (check_online_entry && c.eip == 0xfc290)
        {
            const unsigned phase = c.rd8(c.r[1] + 0x1c);
            if (phase != online_phase)
                log << "Xbox Live controller phase " << phase << ", message " << c.rd32(c.r[1] + 0x50) << ".\n" << std::flush;
            online_phase = phase;
        }
        if (check_online_entry && c.eip == 0xdb140)
        {
            const auto phase = c.rd32(c.r[1] + 0x14);
            if (phase != signin_phase)
                log << "Xbox Live sign-in phase " << phase << ".\n" << std::flush;
            signin_phase = phase;
        }
        if (check_online_entry && c.eip == 0xd66e0)
        {
            const auto room = c.r[1];
            const std::array<int32_t, 7> state{int32_t(c.rd32(room + 0x10)), int32_t(c.rd32(room + 0x1c)),
                int32_t(c.rd32(room + 0x74)), int32_t(c.rd32(room + 0x1e0)), int32_t(c.rd32(room + 0x24)),
                int32_t(c.rd32(room + 0x1dc)), int32_t(c.rd32(room + 0x1bc))};
            if (check_link_race && state[1] == 3 && (state[0] == 10 || state[0] == 11))
            {
                link_first_finisher = -1;
                link_force_first = false;
                link_cheat_done = link_clock_seen = link_result_drawn = false;
            }
            if (state != lobby_state)
            {
                log << "System Link lobby phase " << state[0] << ", network " << state[1] << ", host " << state[2]
                    << ", selection " << state[3] << ", message " << state[4]
                    << ", mode " << state[5] << ", command " << state[6] << ".\n" << std::flush;
                lobby_state = state;
            }
        }
        if (check_link_race && c.eip == 0x582e0 && c.rd32(c.r[1] + 0x1bc) == 1)
        {
            const auto panel = c.r[1], phase = c.rd32(panel + 0x18);
            if (phase == 2 || phase == 3)
            {
                const uint32_t row = c.rd8(panel + 0x3c);
                const std::array<uint32_t, 5> state{phase, row, c.rd8(panel + 0x3e),
                    c.rd16(panel + 0x5c + 12 * row) & 0xfeffu, c.rd32(panel + 0x24)};
                if (state != link_course_state)
                    log << "System Link course menu phase " << phase << ", row " << row << " of " << state[2] + 1
                        << ", course " << state[3] << ", laps " << state[4] << ".\n" << std::flush;
                link_course_state = state;
            }
        }
        if (check_online_entry && c.eip == 0xe58b0)
        {
            const auto room = c.r[1];
            const std::array<int32_t, 4> state{int32_t(c.rd32(room + 0x10)), int32_t(c.rd32(room + 0x90)),
                int32_t(c.rd32(room + 0x24)), int32_t(c.rd32(room + 0x9c))};
            if (state != matchmaking_state)
                log << "System Link match phase " << state[0] << ", action " << state[1] << ", session "
                    << state[2] << ", class " << state[3] << ".\n" << std::flush;
            matchmaking_state = state;
        }
        if (race_cheat && (c.eip == 0x1252b0 || c.eip == 0x167a60 || c.eip == 0x127010) && c.rd32(c.r[1] + 4) != 8)
            race_cheat->store(RaceCheat::inactive);
        if (race_cheat && c.eip == 0x124130 && !c.rd32(c.r[1] + 0x1c))
        {
            const auto command = race_cheat->exchange(RaceCheat::ready);
            if (command == RaceCheat::finish || command == RaceCheat::win)
            {
                // The Time Attack clock consumes the crossing, records the elapsed lap and switches ghosts.
                constexpr uint32_t progress = 0x523760;
                const auto timer = c.r[1];
                c.wr32(progress + 12, c.rd32(timer + 0x14) ? c.rd32(timer + 0x84) + 2 : 1);
                c.wr32(progress + 16, c.rd32(progress + 16) | 4);
                log << "Developer Time Attack lap crossing applied.\n" << std::flush;
            }
        }
        // Gathering uses a separate race controller. Its phase 8 evaluates
        // the countdown or completed laps immediately after the clock update.
        if (race_cheat && c.eip == 0x167f72)
        {
            const auto race = c.r[6];
            if (!c.rd32(race + 0x1c) && !c.rd8(race + 0x864) && c.rd32(race + 0xc4) > 0)
            {
                const auto command = race_cheat->exchange(RaceCheat::ready);
                if (command == RaceCheat::finish || command == RaceCheat::win)
                {
                    const auto gold = c.rd16(c.rd32(race + 0x8ac));
                    if (c.rd32(0x4e4300) & 0x400)
                    {
                        if (command == RaceCheat::win && c.rd32(race + 0x8bc) < gold)
                            c.wr32(race + 0x8bc, gold);
                        c.wr32(race + 0x8b8, 1);
                    }
                    else
                    {
                        if (command == RaceCheat::win && c.rd32(race + 0xc4) > gold)
                            c.wr32(race + 0xc4, gold);
                        c.wr32(race + 0x84, c.rd32(race + 0x80));
                    }
                    race_cheat->store(RaceCheat::inactive);
                    log << "Developer Gathering " << (command == RaceCheat::win ? "win" : "finish")
                        << " applied.\n" << std::flush;
                }
            }
        }
        if (check_link_race && green_flag && c.eip == 0x11f420 && c.rd32(0x523258) == 6)
        {
            const auto timer = c.r[1], count = c.rd32(0x523274), laps = c.rd32(timer + 0x80);
            const auto local = c.rd8(0x59af3c);
            const auto tick = c.rd32(timer + 0xc4);
            if (!link_clock_seen && tick >= 60)
            {
                log << "System Link race clock " << tick << ", local slot " << unsigned(local) << ", cars " << count
                    << ", laps " << laps << ".\n" << std::flush;
                log << "System Link grid course " << c.rd32(0x5235cc) << ", laps " << laps << ".\n" << std::flush;
                link_clock_seen = true;
            }
            // Quick Match can end as soon as the winner is announced. Cross
            // the rest of the field together on the next simulation tick.
            if (race_cheat && count >= 2 && count <= 12 && local < count && laps && tick >= 120 &&
                std::string_view(link_role) == "host" && ethernet.local_test_network())
            {
                const bool finish_field = link_first_finisher >= 0;
                if (!finish_field)
                {
                    const auto command = race_cheat->exchange(RaceCheat::ready);
                    if (command == RaceCheat::win || command == RaceCheat::finish)
                    {
                        link_force_first = command == RaceCheat::win;
                        for (unsigned i = 0; i < count; ++i)
                            if (link_force_first ? i == local : c.rd8(0x523760 + 32 * i) == 0)
                                link_first_finisher = i;
                    }
                }
                // The network timer publishes the progress record's rank independently of its finish tick.
                const auto running_place = c.rd8(0x523760 + 32 * local);
                for (unsigned crossing = 0; link_first_finisher >= 0 && crossing < count; ++crossing)
                {
                    const auto progress = 0x523760 + 32 * crossing;
                    if (link_force_first)
                    {
                        const auto place = c.rd8(progress);
                        if (crossing == local) c.wr8(progress, 0);
                        else if (place < running_place) c.wr8(progress, place + 1);
                    }
                    if (link_cheat_done || (crossing == unsigned(link_first_finisher)) == finish_field) continue;
                    c.wr32(progress + 12, laps + 1);
                    c.wr32(progress + 16, c.rd32(progress + 16) | 8);
                    log << "System Link developer crossing for slot " << crossing << " at tick " << tick << ".\n" << std::flush;
                }
                if (finish_field && !link_cheat_done)
                {
                    link_cheat_done = true;
                    race_cheat->store(RaceCheat::inactive);
                }
            }
        }
        if (check_link_race && !link_result_drawn && (c.eip == 0x11b980 || c.eip == 0x11bf50))
        {
            const auto panel = c.r[1];
            const auto count = c.rd32(panel + 0x2b8);
            if (count >= 2 && count <= 12 && c.rd32(panel + 0x2b4) == count)
            {
                bool timed = true;
                for (unsigned i = 0; i < count; ++i) timed &= c.rd32(0x59ae28 + 4 * i) != UINT32_MAX;
                if (timed)
                {
                    link_result_panel = panel;
                    link_result_return = c.rd32(c.r[4]);
                    link_result_stack = c.r[4] + 4;
                }
            }
        }
        if (link_result_return && c.eip == link_result_return && c.r[4] == link_result_stack)
        {
            const auto panel = link_result_panel;
            const auto count = c.rd32(panel + 0x2b8);
            log << "System Link result displayed " << count << " rows, local slot " << c.rd32(panel + 0x2bc)
                << ", finish ticks";
            for (unsigned i = 0; i < count; ++i) log << " " << c.rd32(0x59ae28 + 4 * i);
            log << ", places";
            for (unsigned i = 0; i < count; ++i) log << " " << c.rd32(panel + 0x2f4 + 4 * i);
            log << ".\n" << std::flush;
            link_result_drawn = true;
            link_result_return = 0;
        }
        if (race_cheat && c.eip == 0x11f280 && c.rd32(c.r[4]) == 0x125f0e &&
            c.rd32(c.r[6] + 4) == 8 && int32_t(c.rd32(0x5234b8)) < 0)
        {
            const auto timer = c.r[1], laps = c.rd32(timer + 0x80), cars = c.rd32(0x523274);
            const auto players = c.rd32(0x523270);
            const bool local_field = c.rd32(0x5235bc) == 6 && players == cars && players >= 2 && players <= 4;
            const auto tick = c.rd32(timer + 0xc4);
            if ((players == 1 || local_field) && laps && laps <= 99 && cars && cars <= 16 && tick >= cars)
            {
                const auto command = race_cheat->exchange(RaceCheat::ready);
                if (command == RaceCheat::finish || command == RaceCheat::win)
                {
                    constexpr uint32_t player = 0x523760;
                    const auto rank = c.rd32(0x523478);
                    const auto player_place = command == RaceCheat::win ? 0u : rank;
                    // Finish the field in running order, moving the player to pole for Win.
                    // The coordinator can now enter results without waiting for AI laps.
                    for (uint32_t i = 1; i < cars; ++i)
                    {
                        const auto finish = 0x5234b8 + i * 4, rival = player + i * 32;
                        auto place = c.rd32(0x523478 + i * 4);
                        if (command == RaceCheat::win && place < rank) ++place;
                        if (command == RaceCheat::win || int32_t(c.rd32(finish)) < 0)
                            c.wr32(finish, tick + 1 + place - player_place);
                        c.wr32(timer + 0x84 + i * 4, laps);
                        c.wr32(rival + 12, laps + 1);
                        c.wr32(rival + 16, c.rd32(rival + 16) & ~8u);
                    }
                    c.wr32(timer + 0x84, laps - 1);
                    c.wr32(player + 12, laps + 1);
                    c.wr32(player + 16, c.rd32(player + 16) | 8);
                    race_cheat->store(RaceCheat::inactive);
                    log << "Developer race cheat " << (command == RaceCheat::win ? "win" : "finish")
                        << " applied at tick " << tick << ", requested place "
                        << player_place + 1 << ".\n" << std::flush;
                }
            }
        }
    };
    const bool observe_garage_enabled = check_purchase || check_garage_menu || check_dealer_sale || check_loaded_album || check_parts_shop || check_garage_sale || check_workshop;
    const auto observe_garage = [&]()
    {
        if (check_purchase || check_garage_menu || check_dealer_sale) verify_career();
        if (check_dealer_sale && c.eip == 0x4c7c0)
        {
            owned_garage_row = UINT32_MAX;
            const auto panel = c.r[1], index = c.rd32(panel + 0x24);
            const auto count = c.rd16(0x4e4488);
            const int slot = index < count ? c.rd16(panel + 0x3a + 2 * index) : -1;
            const int model = slot >= 0 && slot < count ? c.rd16(0x4e4712 + 672 * slot) : -1;
            const int price = model >= 0 ? c.rd16(c.rd32(0x42ede0) + 24 * model + 0x14) * 500 : 0;
            const std::array<int32_t, 8> state{int32_t(c.rd32(panel + 0x304)), int32_t(index), slot,
                model, price, count, c.rd16(0x4e448a), int32_t(c.rd32(0x4e4328))};
            if (state != garage_sale_state)
            {
                log << "Dealer sale state";
                for (auto value : state) log << " " << value;
                log << ".\n" << std::flush;
                garage_sale_state = state;
            }
        }
        if ((check_loaded_album || check_parts_shop || check_garage_sale || check_workshop) && c.eip == 0xc40f0 && c.rd32(c.r[1] + 0x20) == 17 && !c.rd8(c.r[1] + 0x12))
        {
            const auto row = c.rd32(c.r[1] + 0x24);
            if (owned_garage_row != row) log << "Career owned garage row " << row << ".\n" << std::flush;
            owned_garage_row = row;
        }
        if (check_workshop && (c.eip == 0xc0fc0 || c.eip == 0x93b10 || c.eip == 0x91930 || c.eip == 0x91dc0 || c.eip == 0x115ef0))
        {
            const auto panel = c.r[1];
            const bool tune = c.eip == 0x91dc0;
            const auto phase = c.rd32(panel + (tune ? 0x38 : 0x10));
            const bool sets = c.eip == 0x115ef0;
            if (c.eip == 0xc0fc0 && phase != 3 && workshop_state[0] == c.eip && workshop_state[1] == 3)
            {
                workshop_state[1] = phase;
                log << "Workshop Garage left its menu.\n" << std::flush;
            }
            if ((!sets && phase == 3) || (sets && (phase == 2 || phase == 4 || phase == 8)) || (tune && phase == 6))
            {
                const std::array<uint32_t, 5> state{c.eip, phase, c.rd32(panel + (tune ? 0x3c : 0x14)),
                    tune && phase == 6 ? c.rd32(panel + 0x50) : 0, tune && phase == 6 ? c.rd32(panel + 0x54) : 0};
                if (state != workshop_state)
                {
                    const char* screen = tune ? "Tune" : sets ? "Sets" : c.eip == 0x93b10 ? "Parts" : c.eip == 0x91930 ? "Change" : "Garage";
                    log << "Workshop " << screen << " phase " << phase << ", row " << state[2] << ", sliders "
                        << state[3] << " " << state[4] << ".\n" << std::flush;
                    workshop_state = state;
                }
                owned_garage_row = UINT32_MAX;
            }
        }
        if (check_workshop && c.eip == 0x4a150 && !c.rd32(c.r[4] + 8) && !c.rd32(c.r[4] + 12))
            log << "Workshop applied front suspension input " << c.rd32(c.r[4] + 16) << ".\n" << std::flush;
        if (check_parts_shop && c.eip == 0x118bb0)
        {
            owned_garage_row = UINT32_MAX;
            const auto shop = c.r[1], phase = c.rd32(shop + 0x10), category = c.rd32(shop + 0x14);
            if (phase != chronicle_shop_phase || category != chronicle_category)
            {
                log << "Parts category phase " << phase << ", category " << category << ", funds " << c.rd32(0x4e4328) << ".\n" << std::flush;
                if (phase == 2 && category < 19)
                {
                    log << "Parts category " << category << " unavailable " << c.rd32(shop + 0x50 + 4 * category) << ".\n" << std::flush;
                    if (chronicle_shop_phase == 1)
                    {
                        log << "Parts category availability";
                        for (unsigned i = 0; i < 19; ++i) log << " " << c.rd32(shop + 0x50 + 4 * i);
                        log << ".\n" << std::flush;
                    }
                }
            }
            chronicle_shop_phase = phase;
            chronicle_category = category;
        }
        if (check_parts_shop && c.eip == 0x116680)
        {
            const auto shop = c.r[1], phase = c.rd32(shop + 0x10), row = c.rd32(shop + 0x18);
            if ((phase != parts_offer_phase || row != parts_offer_row) && row < 20)
                log << "Parts offer phase " << phase << ", row " << row << ", unavailable " << c.rd32(shop + 0x20 + 4 * row)
                    << ", price " << c.rd32(shop + 0x1e4 + 4 * row) << ".\n" << std::flush;
            parts_offer_phase = phase;
            parts_offer_row = row;
        }
        if (check_parts_shop && c.eip == 0x113910)
        {
            const auto shop = c.r[1], phase = c.rd32(shop + 0x10), row = c.rd32(shop + 0x14);
            if ((phase != parts_offer_phase || row != parts_offer_row) && row < 4)
                log << "Overhaul phase " << phase << ", row " << row << ", price "
                    << (row < 3 ? c.rd32(shop + 0x40 + 4 * c.rd32(0x438200 + 4 * row)) : 0) << ".\n" << std::flush;
            parts_offer_phase = phase;
            parts_offer_row = row;
        }
        if (check_parts_shop && c.eip == 0x97ca0)
        {
            const auto shop = c.r[1], phase = c.rd32(shop + 0x10), row = c.rd32(shop + 0x14);
            if ((phase != parts_offer_phase || row != parts_offer_row) && row < 64)
                log << "Garage good phase " << phase << ", row " << row << ", item " << int32_t(c.rd32(shop + 0x44 + 12 * row))
                    << ", price " << c.rd32(shop + 0x48 + 12 * row) << ".\n" << std::flush;
            parts_offer_phase = phase;
            parts_offer_row = row;
        }
        if (check_garage_sale && c.eip == 0xc0fc0)
        {
            const auto hub = c.r[1], phase = c.rd32(hub + 0x10), index = c.rd32(hub + 0x130);
            const auto count = c.rd16(0x4e4488);
            const std::array<int32_t, 8> state{int32_t(phase), int32_t(c.rd32(hub + 0x14)),
                int32_t(index), index < count ? int32_t(c.rd16(hub + 0x14c + 2 * index)) : -1,
                c.rd16(0x4e448a), int32_t(c.rd32(hub + 0x138)), int16_t(c.rd16(0x51ddf2)), int32_t(c.rd32(0x51ddec))};
            if (state != garage_sale_state)
            {
                log << "Garage Sale state";
                for (auto value : state) log << " " << value;
                log << ".\n" << std::flush;
                garage_sale_state = state;
            }
            owned_garage_row = UINT32_MAX;
        }
        if (check_loaded_album && c.eip == 0xc0fc0)
        {
            const auto phase = c.rd32(c.r[1] + 0x10), row = c.rd32(c.r[1] + 0x14);
            if (phase != album_phase || row != album_row)
                log << "Loaded My Garage phase " << phase << ", row " << row
                    << ", photographs " << unsigned(c.rd8(0x5235d8)) << ".\n" << std::flush;
            album_phase = phase;
            album_row = row;
        }
        if (check_loaded_album && loaded_album_drawn != album_row && c.eip == 0xc63e6 && album_phase == 12)
        {
            loaded_album_drawn = album_row;
            log << "My Garage drew saved photograph " << album_row << ".\n" << std::flush;
        }
    };
    uint32_t lap_override_parent = 0;
    uint32_t lap_override_base_laps = 0;
    bool lap_override_eligible = false;
    // Return PCs distinguish independently culled layers sharing the same model.
    constexpr std::array effect_returns{
        0x45c2du, 0x45c82u, 0x45ce9u, 0x45d3eu, 0x45deau, 0x45e52u, // lamps
        0x4044eu, 0x404a3u, 0x404c5u, 0x40501u, 0x4058bu, 0x4181eu // original shadows
    };
    const auto observe_title_dispatch = [&]()
    {
        if (!entered_game && c.eip == 0x16c600)
        {
            log << "Entered Sega GT Online game main at 0x0016c600.\n";
            entered_game = true;
        }
        if (!entered_title && c.eip == 0x5c910)
        {
            log << "The original state-2 dispatcher started title construction.\n" << std::flush;
            entered_title = true;
        }
        if (skip_intro && c.eip == 0xa9c60 && c.rd32(c.r[1] + 0x18) == 2)
        {
            // Resources are ready. Let the Xbox task notify its parent and release itself.
            c.wr32(c.r[1] + 0x18, 5);
            log << "Skip intro selected the original logo completion phase.\n" << std::flush;
        }
        if (skip_intro && c.eip == 0x5afd0 && c.rd32(c.r[1] + 0x74) == 3)
        {
            c.wr8(0x410e7c, 0); // Opening-movie request checked by the Xbox title controller.
            skip_intro = false;
            log << "Skip intro selected the original title route without the opening movie.\n" << std::flush;
        }
        if (trace_title && c.eip == 0x5afd0)
        {
            const auto phase = c.rd32(c.r[1] + 0x74);
            if (check_title_attract && phase == 14)
            {
                const auto movie = c.rd32(0x59582c);
                if (movie && c.rd32(movie + 0x14))
                    opening_frame = std::max(opening_frame, c.rd32(movie + 0x6c));
            }
            if (phase != last_title_phase)
            {
                if (check_title_attract && last_title_phase == 14)
                {
                    log << "Opening movie reached frame " << opening_frame << " before title phase " << phase << ".\n";
                    opening_frame = 0;
                }
                log << "Translated title update entered phase " << phase << ".\n" << std::flush;
                if (phase == 17)
                {
                    const auto cars = c.rd32(0x523274);
                    log << "Title attract race " << c.rd32(c.r[1] + 0x30) + 1 << ", course " << c.rd32(0x5235cc) << ", models";
                    for (unsigned i = 0; i < std::min(16u, cars); ++i) log << ' ' << c.rd32(0x523338 + i * 4);
                    log << ".\n" << std::flush;
                }
                last_title_phase = phase;
            }
        }
        if (trace_title && graphics && c.eip == 0xa9dc0) graphics->observe_logo_draw(c);
        if (check_mirror && c.eip == 0x16fa00 && c.rd32(c.r[4]) == 0x67abf && grid_countdown)
        {
            const auto camera = c.rd32(0x4aad78);
            const auto mode = camera ? c.rd32(camera + 0x770) : 0;
            if (mode != last_camera_mode)
                log << "Original single-player race camera mode " << mode
                    << ", viewport selector " << c.rd32(0x4e42f4) << ", scene " << c.rd32(0x51fc60)
                    << ", camera enabled " << unsigned(c.rd8(0x4e3f30)) << ".\n" << std::flush;
            last_camera_mode = mode;
        }
        if (graphics && c.eip == 0x16fa00)
            graphics->set_scene_viewport(c, log);
        if (graphics && c.eip == 0x2cf90) graphics->observe_course_draw(c);
        if (trace_title && graphics && c.eip == 0x70ff0) graphics->observe_menu_draw(c);
        if (trace_title && c.eip == 0x6ee50)
            log << "Original scene 3 constructor entered.\n" << std::flush;
        if (trace_title && c.eip == 0x6e470)
        {
            const auto state = c.rd32(0x5235bc);
            if (state != last_scene3_state)
                log << "Original scene 3 controller entered state " << state << ".\n" << std::flush;
            last_scene3_state = state;
        }
        if (trace_title && c.eip == 0x70d80)
            log << "Original main menu dispatched selection " << c.rd32(c.r[1] + 0x1c) << ".\n" << std::flush;
        if (observe_online_media_and_cheats_enabled) observe_online_media_and_cheats();
        // Quick Battle publishes the authored skill at 0x80eee. Original rivals read
        // this same word during construction and driving.
        if (race_difficulty && c.eip == 0x1252b0 && c.rd32(c.r[1] + 4) == 0)
        {
            constexpr uint32_t skill = 0x523260;
            const int selected = race_difficulty->load(std::memory_order_relaxed);
            const auto authored = c.rd32(skill);
            if (selected >= 0 && authored != uint32_t(selected))
            {
                c.wr32(skill, uint32_t(selected));
                if (trace_title)
                    log << "Race setup difficulty override " << authored << " -> " << c.rd32(skill) << ".\n" << std::flush;
            }
        }
        // Extra race laps mod: capture the authored lap count once per Offline_race_parent
        // construction (0x127760) and apply the offset before race init (0x121020) and on Retry
        // (0x1252b0 phase 0) without double-adding. Excludes Time Attack, Drag, License, Free Run,
        // Gathering, Online/System Link, Replays and Attract demos.
        if (c.eip == 0x127760u)
        {
            const uint32_t flags = c.rd32(0x4e4300u);
            const uint32_t course = c.rd32(0x5235ccu);
            const uint32_t authored = c.rd32(0x523278u);
            const bool attract = c.rd8(0x59cf81u) != 0;
            const bool circuit_mode = flags == 0x01u || flags == 0x02u || flags == 0x08u || flags == 0x10u;
            const bool straight_strip = course >= 0x25u && course <= 0x27u;
            lap_override_parent = c.r[1];
            lap_override_base_laps = authored;
            lap_override_eligible = !attract && circuit_mode && !straight_strip && authored >= 1u && authored <= 99u;
            if (race_extra_laps && lap_override_eligible)
            {
                const int extra = std::clamp(race_extra_laps->load(std::memory_order_relaxed), 0, 20);
                const uint32_t target = (std::min)(lap_override_base_laps + uint32_t(extra), 99u);
                if (target != authored)
                {
                    c.wr32(0x523278u, target);
                    if (trace_title)
                        log << "Race setup lap count override " << authored << " -> " << target << ".\n" << std::flush;
                }
            }
        }
        if (race_extra_laps && c.eip == 0x1252b0u && c.rd32(c.r[1] + 4u) == 0u &&
            c.r[1] == lap_override_parent && lap_override_eligible)
        {
            const int extra = std::clamp(race_extra_laps->load(std::memory_order_relaxed), 0, 20);
            const uint32_t target = (std::min)(lap_override_base_laps + uint32_t(extra), 99u);
            if (c.rd32(0x523278u) != target)
            {
                c.wr32(0x523278u, target);
                if (trace_title)
                    log << "Race setup lap count override " << lap_override_base_laps << " -> " << target << ".\n" << std::flush;
            }
        }
        // The timing and driving fixtures let the original Quick Battle controller select the
        // opponents, paints and grid positions from the same RNG state each run.
        if (fixed_quick_grid && !quick_grid_seeded && c.eip == 0x8cd60 && c.rd32(0x5235bc) == 6)
        {
            c.wr32(0x2e33a4, 1);
            quick_grid_seeded = true;
        }
        if (trace_title && !verified_vehicle_step)
        {
            if (c.eip == 0x1252b0)
            {
                const auto phase = c.rd32(c.r[1] + 4);
                if (phase != last_race_phase)
                    log << "Original race coordinator phase " << phase << ".\n" << std::flush;
                last_race_phase = phase;
            }
            if (c.eip == 0x11ef70 && !grid_countdown)
            {
                grid_countdown = true;
                log << "Original race grid countdown entered.\n" << std::flush;
            }
            if (c.eip == 0x120970 && grid_countdown && !green_flag)
            {
                green_flag = true;
                log << "Original race GO callback entered.\n" << std::flush;
                if (check_quick_course) log << "Quick Battle started course " << c.rd32(0x5235cc) << ".\n" << std::flush;
                if (check_local)
                {
                    if (graphics) graphics->check_local_grid(c.rd32(0x523270));
                    log << "Local grid started with " << c.rd32(0x523270) << " players, " << c.rd32(0x523274)
                        << " cars, mode " << c.rd32(0x52326c) << ".\n" << std::flush;
                }
            }
            if (c.eip == 0x3be60 && green_flag && !vehicle_return_pc)
            {
                vehicle_stack = c.r[4];
                vehicle_return_pc = c.rd32(vehicle_stack);
            }
            if (vehicle_return_pc && c.eip == vehicle_return_pc && c.r[4] > vehicle_stack &&
                c.r[4] - vehicle_stack <= 128)
            {
                verified_vehicle_step = true;
                vehicle_return_pc = 0;
                if (graphics && !check_drive) graphics->request_race_capture();
                if (graphics && profile_race)
                {
                    const auto entries = c.rd32(0x523274);
                    if (!quick_grid_seeded || c.rd32(0x523270) != 1 || entries != 6)
                        throw std::runtime_error("Race profile did not reach the seeded six-car Quick Battle grid");
                    log << "Race profile course " << c.rd32(0x5235cc) << ", model/paint/grid";
                    for (unsigned i = 0; i < entries; ++i)
                        log << " " << c.rd32(0x523338 + 4*i) << "/" << c.rd32(0x523378 + 4*i)
                            << "/" << c.rd32(0x523478 + 4*i);
                    log << ".\n" << std::flush;
                }
                // Profile the actual Career grid without seeding Quick Battle or bypassing flip waits.
                if (graphics && (profile_race || SDL_getenv("SGT_PROFILE_GRID")))
                {
                    graphics->profile_starting_grid(log);
                    cpu_sampler.start(&c, SDL_getenv("SGT_SAMPLE_CPU"));
                    if (profile_dispatch) dispatch_profile_end = xbox_uptime_100ns() + 100000000;
                }
                log << "Original vehicle update returned after GO.\n" << std::flush;
                if (check_champion_grid)
                    log << "Champion race after GO: license " << unsigned(c.rd8(0x4e4332))
                        << ", event " << c.rd32(0x5236e4) << ".\n" << std::flush;
            }
        }
        if (check_race_mode || (profile_race && (c.eip == 0x7bed0 || c.eip == 0x827a0 || c.eip == 0x87210))) verify_race_mode();
        if (trace_title && c.eip != last_race_setup_update)
        {
            const char* screen = nullptr;
            switch (c.eip)
            {
            case 0x7adc0: screen = "player count"; break;
            case 0x7bed0: screen = "manufacturer"; break;
            case 0x87210: screen = "car selection"; break;
            case 0x80c20: screen = "course selection"; break;
            case 0x1252b0: screen = "race coordinator"; break;
            }
            if (screen)
            {
                log << "Original race setup update: " << screen << ".\n" << std::flush;
                last_race_setup_update = c.eip;
            }
        }
        if (observe_garage_enabled) observe_garage();
        if (trace_title && c.eip == 0xc40f0)
        {
            const auto phase = c.rd32(c.r[1] + 0x20);
            if (phase != last_career_phase)
                log << "Original career garage update entered phase " << phase << ".\n" << std::flush;
            last_career_phase = phase;
        }
        if (trace_title && c.eip == 0x71b40)
        {
            const auto phase = c.rd32(c.r[1] + 0x10), row = c.rd32(c.r[1] + 0x1c);
            if (phase != last_menu_phase || row != last_menu_row)
                log << "Original main menu phase " << phase << ", selection " << row << ".\n" << std::flush;
            last_menu_phase = phase;
            last_menu_row = row;
        }
        if (((check_career_storage && returned_with_car) || check_career_reload || check_legacy_import || check_local_owned) && c.eip == 0x13fd80 && c.rd32(c.r[1] + 0x28) == 1)
        {
            const auto kind = c.rd32(c.r[1] + 0x24), row = c.rd32(c.r[1] + 0x34);
            if (storage_dialog_choice != (kind << 16 | row))
                log << "Career storage dialog " << kind << ", choice " << row << ".\n" << std::flush;
            storage_dialog_choice = kind << 16 | row;
        }
        if (trace_title && c.eip == 0xa3bf0)
        {
            const auto phase = c.rd32(c.r[1] + 0x18);
            if (phase == 9 && (last_storage_phase != phase || storage_menu_row != c.rd32(c.r[1] + 0x70)))
            {
                storage_menu_row = c.rd32(c.r[1] + 0x70);
                log << "Save/Load menu row " << storage_menu_row << ".\n" << std::flush;
            }
            if (check_legacy_import && phase != last_storage_phase && (phase == 9 || phase == 35))
            {
                log << "Legacy import phase " << phase << ", available cards " << c.rd32(c.r[1] + 0x80)
                    << ", enabled " << unsigned(c.rd8(c.r[1] + 0x76f0)) << ", bonus " << c.rd16(0x4e432e)
                    << ", funds " << c.rd32(0x4e4328) << ", manufacturer counts";
                for (unsigned i = 0; i < 29; ++i) log << ' ' << c.rd16(0x4e43f8 + 2 * i);
                log << ".\n" << std::flush;
                if (phase == 35 && c.rd32(c.r[1] + 0x78) < c.rd32(c.r[1] + 0x80))
                    log << "Legacy import preview magic " << c.rd32(c.r[1] + 0x2b60 + 24 * c.rd32(c.r[1] + 0x78)) << ".\n" << std::flush;
            }
            if (check_career_reload && (phase == 29 || phase == 35))
            {
                const auto action = c.rd32(c.r[1] + 0x3c);
                if (last_storage_phase != phase || load_action != action)
                    log << "Career browser " << (phase == 29 ? "action" : "card") << " "
                        << (action == 0 ? "Delete" : "Load") << ".\n" << std::flush;
                if (phase == 35 && last_storage_phase != phase)
                    log << "Career browser listed " << c.rd32(c.r[1] + 0x80) << " saves.\n" << std::flush;
                load_action = action;
            }
            if (check_career_reload && phase == 29 && last_storage_phase != phase)
                log << "Career load opened with " << c.rd16(0x4e4488) << " owned cars.\n" << std::flush;
            if (check_career_reload && phase == 42 && last_storage_phase != phase)
            {
                const auto selected = c.rd16(0x4e448a);
                const auto car = 0x4e4710 + selected * 0x2a0;
                if (check_full_race || ((check_gathering || check_chronicle_finish) && check_purchase))
                {
                    bought_car = selected < c.rd16(0x4e4488);
                    if (bought_car)
                    {
                        purchase_model = c.rd16(car + 2);
                        purchase_paint = c.rd8(car);
                    }
                }
                log << "Loaded starting event placings " << unsigned(c.rd8(0x4e4333)) << ' '
                    << unsigned(c.rd8(0x4e4334)) << ' ' << unsigned(c.rd8(0x4e4335)) << ".\n";
                log << "Loaded Official placings";
                for (unsigned event = 0; event < 19; ++event) log << ' ' << unsigned(c.rd8(0x4e4333 + event));
                log << ".\n";
                log << "Loaded Champion placings";
                for (unsigned event = 0; event < 19; ++event) log << ' ' << unsigned(c.rd8(0x4e4373 + event));
                log << ".\n";
                const unsigned level = c.rd8(0x4e4332);
                log << "Loaded Chronicle records";
                for (unsigned i = 0; i < 11; ++i) log << ' ' << (c.rd16(0x4e4468 + 2*i) & 0xfff);
                log << ", unlocked selector entries " << unsigned(c.rd8(0x4e447e)) + 1 << ".\n";
                log << "Loaded Gathering reward flags " << c.rd32(0x4e43f4) << ".\n";
                if (check_gathering)
                    for (unsigned mission = 0; mission < 30; ++mission)
                        log << "Loaded Gathering mission " << mission << " best " << int32_t(c.rd32(0x51fadc + 4 * mission))
                            << ", medal " << int(int8_t(c.rd8(0x51fb54 + mission))) << ".\n";
                for (const auto bank : {0x4e4333u, 0x4e4373u})
                {
                    log << "Loaded " << (bank == 0x4e4333 ? "regular" : "Champion") << " Event Race placings";
                    for (unsigned id = 32; id <= 47; ++id) log << ' ' << unsigned(c.rd8(bank + id));
                    log << ".\n";
                }
                log << "Loaded parts shop rotation " << unsigned(c.rd8(0x4e4463)) << ".\n";
                log << "Loaded garage award flags " << c.rd32(0x4e43f0) << ", models";
                for (unsigned slot = 0; slot < c.rd16(0x4e4488); ++slot)
                    log << ' ' << c.rd16(0x4e4712 + slot * 0x2a0);
                log << ".\n";
                log << "Loaded shop goods flags " << c.rd32(0x4e4464) << ".\n";
                for (unsigned trial = 0; trial < 5; ++trial)
                    log << "Loaded license " << level << ", trial " << trial + 49 << ", medal "
                        << unsigned(c.rd8(0x4e43b6 + trial)) << ", best tick " << c.rd32(0x4e43d0 + 4 * trial) << ".\n";
                log << "Loaded career model " << c.rd16(car + 2) << ", paint " << unsigned(c.rd8(car))
                    << ", inventory " << c.rd16(0x4e4488) << ", selected slot " << c.rd16(0x4e448a)
                    << ", balance " << c.rd32(0x4e4328) << ", Champion first places "
                    << std::count(c.host(0x4e4373), c.host(0x4e4373) + 19, uint8_t{1}) << ".\n" << std::flush;
            }
            if (last_storage_phase != phase)
                log << "Original storage draw phase " << phase << ", kind "
                    << c.rd32(c.r[1] + 0x38) << ".\n" << std::flush;
            last_storage_phase = phase;
        }
        if (entered_frame && !completed_frame && c.eip == 0x1461a && !c.r[0])
        {
            log << "Original frame callback returned successfully to the game loop.\n" << std::flush;
            completed_frame = true;
        }
        if (!recorded_atlas && c.eip == 0x17c9c2)
        {
            // The final surface release returned to the original 128-tile
            // upload loop. Its parent still owns the 128x128 16-bit texture.
            const auto texture = c.rd32(0x631744);
            const auto pixels = c.rd32(texture + 4) | 0x80000000u;
            log << "Xbox startup tile atlas SHA-256 "
                << sha256({c.host(pixels), c.host(pixels) + 128 * 64 * 2}) << "\n" << std::flush;
            recorded_atlas = true;
        }
        if (c.eip == 0x18baf2) // XapiBootToDash(reason, param1, param2); surface boot abort details directly.
        {
            const auto sp = c.r[4];
            const auto caller = c.rd32(sp);
            const auto reason = c.rd32(sp + 4), param1 = c.rd32(sp + 8), param2 = c.rd32(sp + 12);
            auto detail = std::format("Xbox XAPI aborted to dashboard: XapiBootToDash({}, 0x{:x}, 0x{:x}) from 0x{:08x}", reason, param1, param2, caller);
            if (!files.last_storage_error().empty())
                detail += " (last storage error: " + files.last_storage_error() + ")";
            log << detail << '\n' << std::flush;
            sgt::host::crash_context(detail.c_str());
            throw std::runtime_error(detail);
        }
        if (c.eip == 0x189bee) // XAPI launch request; retain the originating stack for boot diagnostics.
        {
            const auto stack_top = c.fs_base ? c.rd32(c.fs_base + 4) : 0x40000000u;
            const auto stack_bottom = c.fs_base ? c.rd32(c.fs_base + 8) : 0x3eff0000u;
            std::string callers;
            for (auto bp = c.r[5]; bp >= stack_bottom && bp + 8 <= stack_top;)
            {
                const auto ret = c.rd32(bp + 4);
                log << std::format("XAPI launch caller 0x{:08x}\n", ret);
                if (!callers.empty()) callers += " <- ";
                callers += std::format("0x{:08x}", ret);
                const auto previous = c.rd32(bp);
                if (previous <= bp) break;
                bp = previous;
            }
            auto detail = "XAPI launch (0x00189bee) callers: " + (callers.empty() ? std::string("none") : callers);
            if (!files.last_storage_error().empty())
                detail += " (last storage error: " + files.last_storage_error() + ")";
            sgt::host::crash_context(detail.c_str());
        }
        // 0x32910 submits a car. 0x3efd0 either draws immediately or queues its
        // body/wheel model; 0x3f0c0 later draws the sorted queue on its own stack.
        if (c.eip == 0x32910 || c.eip == 0x3f0c0 || (c.eip == 0x3efd0 && !car_render_stack))
        {
            car_mesh = {};
            car_render_stack = c.r[4];
            car_render_thread = c.fs_base;
            car_render_return = c.rd32(c.r[4]);
            if (graphics) graphics->set_active_car_context(car_render_stack, car_render_thread, car_mesh);
        }
        else if (c.eip == car_render_return && c.fs_base == car_render_thread && c.r[4] > car_render_stack)
        {
            car_render_stack = 0;
            car_render_return = 0;
            if (graphics) graphics->clear_active_car_context();
        }
        if (!interrupted && car_render_stack && c.fs_base == car_render_thread)
        {
            if (c.eip == 0x3efd0)
            {
                const auto sp = c.r[4];
                const auto caller = c.rd32(sp);
                car_mesh = {c.rd32(sp + 4), c.rd32(sp + 16)};
                car_mesh.caller = caller;
                if (caller == 0x3fd7d)
                {
                    // 0x3fd78 submits the primary wheel after the local X rotation.
                    // EBP retains its corner; the argument to 0x13930 is still on the stack.
                    car_mesh.wheel = c.r[5];
                    car_mesh.corner = c.r[5];
                    car_mesh.spin = c.rdf32(sp + 24);
                }
                else if (caller == 0x3fd57)
                {
                    // 0x3fd52 submits the auxiliary wheel/caliper mesh for corner EBP.
                    car_mesh.corner = c.r[5];
                }
                if (graphics) graphics->set_active_car_mesh(car_mesh);
                if (!c.rd8(0x4bba14))
                {
                    const auto slot = c.rd32(0x4bba00);
                    if (slot < queued_car_meshes.size()) queued_car_meshes[slot] = car_mesh;
                }
            }
            if (c.eip == 0x172b50)
            {
                const auto caller = c.rd32(c.r[4]);
                // The sorted consumer keeps its current record in ESI at all three calls.
                if (caller == 0x3f21d || caller == 0x3f266 || caller == 0x3f284)
                {
                    const auto record = c.r[6];
                    car_mesh = {c.rd32(record + 8), c.rd32(record + 0x14)};
                    const auto offset = record - 0x4ab380;
                    if (offset % 0xe0 == 0 && offset / 0xe0 < queued_car_meshes.size())
                    {
                        const auto& queued = queued_car_meshes[offset / 0xe0];
                        if (queued.model == car_mesh.model && queued.owner == car_mesh.owner)
                            car_mesh = queued;
                    }
                    if (graphics) graphics->set_active_car_mesh(car_mesh);
                }
            }
        }
        if (!interrupted && graphics && graphics->shadows_enabled())
        {
            // Suppress original Xbox fake/projected car shadows and showroom/garage
            // shadow models while real-time shadows are enabled; toggling off restores them live.
            if (c.eip == 0x40180)
            {
                c.r[0] = 1;
                c.eip = c.pop32();
                return;
            }
            if (c.eip == 0x40600 || c.eip == 0x3fd90)
            {
                c.r[0] = 1;
                const auto ret = c.pop32();
                c.r[4] += 8;
                c.eip = ret;
                return;
            }
            if (c.eip == 0x172b50 && c.rd32(0x51fc60) < 3u &&
                !(car_render_stack && c.fs_base == car_render_thread && c.r[4] < car_render_stack))
            {
                const auto model = c.rd32(c.r[4] + 4);
                if (model && (model == c.rd32(0x572188) || model == c.rd32(0x56e8a0) || model == c.rd32(0x55e970)))
                {
                    c.r[0] = 1;
                    c.eip = c.pop32();
                    return;
                }
            }
        }
        if (!interrupted && graphics)
        {
            graphics->finish_car_effect(c);
            if (c.eip == 0x2c6f0 || c.eip == 0x175a70 || c.eip == 0x40600)
            {
                const auto caller = c.rd32(c.r[4]);
                if (std::find(effect_returns.begin(), effect_returns.end(), caller) != effect_returns.end())
                {
                    // ESI holds the lamp or shadow controller. The wheel loop instead
                    // advances EBX through per-corner matrices. 0x40600 takes a car slot.
                    const auto source = caller == 0x4058b ? c.r[3] :
                                        caller == 0x4181e ? c.rd32(c.r[4] + 4) : c.r[6];
                    graphics->begin_car_effect(c, caller, source);
                }
            }
        }
        if (graphics && c.eip == 0x149bb0) graphics->reset_course_paint();
    };
    const auto submit_indexed_material = [&] {
        const bool car = !interrupted && car_render_stack && c.fs_base == car_render_thread &&
                         c.r[4] < car_render_stack;
        graphics->begin_indexed_material(c, car, car_mesh);
        c.eip = graphics->draw_indexed_vertices(c, log);
    };
    FastDispatchTable* fast_dispatch_ptr = nullptr;
    const auto dispatch_observers = [&] {
        XboxQol::observe_akio_artwork(c);
        if (christmas_mode) XboxQol::observe_christmas_mode(c);
        if (graphics)
        {
            // Sync host aspect ratio once per vblank (or at game entry) so hot dispatch has zero overhead.
            if (entered_game && (vblank_count != last_aspect_vblank || last_synced_aspect == 0.f) && !temp_aspect_scope.active())
            {
                last_aspect_vblank = vblank_count;
                const float current_aspect = graphics->camera_aspect();
                if (current_aspect != last_synced_aspect || rd_f32(0x59cf84) != last_synced_aspect)
                    sync_guest_aspect(current_aspect);
            }

            if (hud_return_pc && c.eip == hud_return_pc)
            {
                if (sprite_draw_scope.returning(c))
                {
                    c.wr32(0x628928, sprite_orig_scale_x_bits);
                    c.wr32(0x628930, sprite_orig_origin_x_bits);
                    c.wr32(sprite_draw_ptr + 0x30, sprite_orig_flags);
                    sprite_draw_scope.clear();
                }
                if (text_draw_scope.returning(c))
                {
                    text_draw_anchor = HudAnchor::none;
                    text_draw_scope.clear();
                }
                if (temp_aspect_scope.returning(c))
                {
                    c.wr32(0x59cf78, saved_cf78_bits);
                    c.wr32(0x59cf7c, saved_cf7c_bits);
                    temp_aspect_scope.clear();
                }
                if (minimap_scope.returning(c))
                {
                    c.wr32(minimap_obj + 0x30, minimap_orig_x_bits);
                    minimap_scope.clear();
                }
                if (minimap_sub_scope.returning(c))
                    minimap_sub_scope.clear();
                if (hud_callback_scope.returning(c))
                {
                    hud_callback_anchor = HudAnchor::none;
                    hud_callback_scope.clear();
                }
                if (race_frame_scope.returning(c))
                {
                    race_frame_scope.clear();
                    hud_callback_scope.clear();
                    minimap_sub_scope.clear();
                    hud_callback_anchor = HudAnchor::none;
                }
                update_hud_return_pc();
            }

            if (c.eip == 0xb4980)
            {
                // Race HUD speedometer (FUN_000b4980): swap unit sprite ID between spr_speed_kmh2 (0x3976) and spr_speed_mph2 (0x3977)
                // in both exterior (0x42d750+0x0c) and driver/hood (0x42d770+0x0c) HUD layout tables, and latch the float km/h speed.
                const uint16_t unit = graphics->speedometer_mph() ? 0x3977u : 0x3976u;
                c.wr16(0x42d75cu, unit);
                c.wr16(0x42d77cu, unit);
                hud_meter_speed_kmh = c.r[1] ? rd_f32(c.r[1] + 0x48u) : std::numeric_limits<float>::quiet_NaN();
            }
            else if (c.eip == 0xb10f0 && graphics->speedometer_mph() && c.rd32(c.r[4]) == 0xb5602u)
            {
                // Speedometer digit drawer (FUN_000b10f0, called from 0xb55fd -> ret 0xb5602): convert km/h to mph.
                const float kmh = std::isfinite(hud_meter_speed_kmh)
                    ? hud_meter_speed_kmh
                    : static_cast<float>(static_cast<int32_t>(c.rd32(c.r[4] + 4u)));
                const int32_t mph = static_cast<int32_t>(kmh * (1.f / 1.609344f));
                c.wr32(c.r[4] + 4u, static_cast<uint32_t>(mph));
            }

            if (wide_hud && (race_frame_scope.active() || text_draw_scope.active() || c.eip == 0x6fe80 || c.eip == 0x6f180 ||
                             (queued_hud_sprite_count && (c.eip == 0x180d40 || c.eip == 0x181040)) ||
                             (!queued_text_anchors.empty() && (c.eip == 0x183ee0 || c.eip == 0x183cf0))))
            {
                const float stretch = cached_stretch;
                const float inv_stretch = cached_inv_stretch;
                if ((c.eip == 0x6fe80 || c.eip == 0x6f180) && !race_frame_scope.active())
                {
                    race_frame_scope = {c.rd32(c.r[4]), c.r[4], c.fs_base};
                    update_hud_return_pc();
                    if (c.rd32(0x6206f8) == 0)
                    {
                        if (queued_hud_sprite_count)
                        {
                            queued_sprite_anchor.fill(HudAnchor::none);
                            queued_hud_sprite_count = 0;
                        }
                        queued_text_anchors.clear();
                    }
                }
                const bool in_race_hud_frame =
                    race_frame_scope.active() && c.fs_base == race_frame_scope.thread &&
                    c.rd32(0x51fc60) == 3 && c.rd8(0x59cf81) == 0 && c.rd32(0x4e42e8) <= 1;
                if (in_race_hud_frame)
                {
                    if (c.eip == 0x677e0 && !temp_aspect_scope.active())
                    {
                        const uint32_t slot = c.rd32(0x4e42f4);
                        if (slot >= 7 && slot <= 9)
                        {
                            saved_cf78_bits = c.rd32(0x59cf78);
                            saved_cf7c_bits = c.rd32(0x59cf7c);
                            wr_f32(0x59cf78, 1.f);
                            temp_aspect_scope = {c.rd32(c.r[4]), c.r[4], c.fs_base};
                            update_hud_return_pc();
                        }
                    }
                    else if (c.eip == 0x16fa00)
                    {
                        const uint32_t sp = c.r[4];
                        const uint32_t slot = c.rd32(0x4e42f4);
                        if (c.rd32(sp) == 0x67abf && slot >= 7 && slot <= 9)
                        {
                            const int x = static_cast<int>(c.rd32(sp + 4));
                            const int w = static_cast<int>(c.rd32(sp + 12));
                            const int new_w = std::max(1, static_cast<int>(std::lround(w * inv_stretch)));
                            const int new_x = static_cast<int>(std::lround(320.f - (320.f - float(x)) * inv_stretch));
                            c.wr32(sp + 4, static_cast<uint32_t>(new_x));
                            c.wr32(sp + 12, static_cast<uint32_t>(new_w));
                        }
                        else if (minimap_sub_scope.active())
                        {
                            const int x = static_cast<int>(c.rd32(sp + 4));
                            const int w = static_cast<int>(c.rd32(sp + 12));
                            const int new_w = std::max(1, static_cast<int>(std::lround(w * inv_stretch)));
                            const int new_x = static_cast<int>(std::lround(float(x) * inv_stretch));
                            c.wr32(sp + 4, static_cast<uint32_t>(new_x));
                            c.wr32(sp + 12, static_cast<uint32_t>(new_w));
                        }
                    }
                    else if (c.eip == 0xb5a10 && !minimap_scope.active())
                    {
                        // Keep the course minimap anchored at its original physical distance from the left edge.
                        const uint32_t obj = c.r[1];
                        const float orig_x = rd_f32(obj + 0x30);
                        const float z = rd_f32(obj + 0x38);
                        constexpr float half_fov_rad = 910.f * (6.283185307179586f / 65536.f);
                        const float x_left_4x3 = -std::abs(z) * std::tan(half_fov_rad) * (4.f / 3.f);
                        const float x_anchored = orig_x + x_left_4x3 * (stretch - 1.f);
                        minimap_obj = obj;
                        minimap_orig_x_bits = c.rd32(obj + 0x30);
                        wr_f32(obj + 0x30, x_anchored / stretch);
                        minimap_scope = {c.rd32(c.r[4]), c.r[4], c.fs_base};
                        update_hud_return_pc();
                    }
                    else if ((c.eip == 0xb5db0 || c.eip == 0xb6260) && !minimap_sub_scope.active())
                    {
                        minimap_sub_scope = {c.rd32(c.r[4]), c.r[4], c.fs_base};
                        update_hud_return_pc();
                    }
                    else if (c.rd32(0x5230d0) == 0xe && !hud_callback_scope.active())
                    {
                        if (c.eip == 0xb2f00)
                        {
                            hud_callback_anchor = HudAnchor::auto_lr;
                            hud_callback_scope = {c.rd32(c.r[4]), c.r[4], c.fs_base};
                            update_hud_return_pc();
                        }
                        else if (c.eip == 0xb6e20)
                        {
                            hud_callback_anchor = HudAnchor::license;
                            hud_callback_scope = {c.rd32(c.r[4]), c.r[4], c.fs_base};
                            update_hud_return_pc();
                        }
                        else if (c.eip == 0xb4980 || c.eip == 0x37510)
                        {
                            const uint32_t cam = c.rd32(0x4aad78);
                            const bool driver_view = c.rd32(0x4e42e8) == 0 && cam != 0 && c.rd32(cam + 0x770) == 1;
                            hud_callback_anchor = driver_view ? HudAnchor::center : HudAnchor::right;
                            hud_callback_scope = {c.rd32(c.r[4]), c.r[4], c.fs_base};
                            if (!temp_aspect_scope.active())
                            {
                                saved_cf78_bits = c.rd32(0x59cf78);
                                saved_cf7c_bits = c.rd32(0x59cf7c);
                                wr_f32(0x59cf78, 1.f);
                                wr_f32(0x59cf7c, 1.f);
                                temp_aspect_scope = {c.rd32(c.r[4]), c.r[4], c.fs_base};
                            }
                            update_hud_return_pc();
                        }
                    }
                }

                const HudAnchor active_anchor =
                    (in_race_hud_frame && c.rd32(0x5230d0) == 0xe && !minimap_sub_scope.active())
                        ? (hud_callback_scope.active() ? hud_callback_anchor : HudAnchor::center)
                        : HudAnchor::none;
                if (c.eip == 0x181040 && c.rd32(0x498c30) != 0)
                {
                    const uint32_t slot = c.rd32(0x6206f8);
                    if (slot < queued_sprite_anchor.size())
                    {
                        const HudAnchor resolved = resolve_sprite_anchor(active_anchor, c.rd32(c.r[4] + 4));
                        if (queued_sprite_anchor[slot] != HudAnchor::none && resolved == HudAnchor::none && queued_hud_sprite_count)
                            --queued_hud_sprite_count;
                        else if (queued_sprite_anchor[slot] == HudAnchor::none && resolved != HudAnchor::none)
                            ++queued_hud_sprite_count;
                        queued_sprite_anchor[slot] = resolved;
                    }
                }
                else if (c.eip == 0x180d40 && !sprite_draw_scope.active() &&
                         (active_anchor != HudAnchor::none || queued_hud_sprite_count > 0))
                {
                    const uint32_t sprite_ptr = c.rd32(c.r[4] + 4);
                    HudAnchor eff = HudAnchor::none;
                    if (sprite_ptr >= 0x5f5f78u && sprite_ptr < 0x5f5f78u + 1500u * 0x74u &&
                        (sprite_ptr - 0x5f5f78u) % 0x74u == 0)
                    {
                        const uint32_t slot = (sprite_ptr - 0x5f5f78u) / 0x74u;
                        eff = queued_sprite_anchor[slot];
                        if (eff != HudAnchor::none)
                        {
                            queued_sprite_anchor[slot] = HudAnchor::none;
                            if (queued_hud_sprite_count) --queued_hud_sprite_count;
                        }
                    }
                    else
                        eff = resolve_sprite_anchor(active_anchor, sprite_ptr);
                    if (eff != HudAnchor::none)
                    {
                        const float anchor_x = eff == HudAnchor::left ? 0.f : eff == HudAnchor::center ? 320.f : 640.f;
                        const float orig_scale_x = rd_f32(0x628928);
                        const float orig_origin_x = rd_f32(0x628930);
                        sprite_draw_ptr = sprite_ptr;
                        sprite_orig_scale_x_bits = c.rd32(0x628928);
                        sprite_orig_origin_x_bits = c.rd32(0x628930);
                        sprite_orig_flags = c.rd32(sprite_ptr + 0x30);
                        wr_f32(0x628928, orig_scale_x * inv_stretch);
                        wr_f32(0x628930, orig_origin_x + anchor_x * (1.f - inv_stretch) * orig_scale_x);
                        c.wr32(sprite_ptr + 0x30, sprite_orig_flags | 0x1000u);
                        sprite_draw_scope = {c.rd32(c.r[4]), c.r[4], c.fs_base};
                        update_hud_return_pc();
                    }
                }
                else if (c.eip == 0x183cf0)
                {
                    // Fontpack bitmap text queued into the same 1500-slot 2D queue (type 5)
                    // as sprites; preserve its HUD anchor so dialog/overlay text stays aligned
                    // with its compressed box in widescreen and ultrawide.
                    const uint32_t buf_base = c.rd32(0x631e18);
                    const uint32_t buf_off = c.rd32(0x631e20);
                    if (buf_off == 0) queued_text_anchors.clear();
                    if (buf_base && c.rd32(0x6206f8) < 1500u)
                    {
                        const uint32_t text_ptr = buf_base + buf_off;
                        const HudAnchor resolved = resolve_text_anchor(active_anchor, rd_f32(0x631e3c));
                        auto it = std::find_if(queued_text_anchors.begin(), queued_text_anchors.end(),
                                               [text_ptr](const auto& entry) { return entry.first == text_ptr; });
                        if (resolved != HudAnchor::none)
                        {
                            if (it != queued_text_anchors.end()) it->second = resolved;
                            else queued_text_anchors.emplace_back(text_ptr, resolved);
                        }
                        else if (it != queued_text_anchors.end())
                            queued_text_anchors.erase(it);
                    }
                }
                else if (c.eip == 0x183ee0 && !text_draw_scope.active() &&
                         (active_anchor != HudAnchor::none || !queued_text_anchors.empty()))
                {
                    const uint32_t sp = c.r[4];
                    const uint32_t ret_pc = c.rd32(sp);
                    const uint32_t text_ptr = c.rd32(sp + 4);
                    HudAnchor eff = HudAnchor::none;
                    if (ret_pc == 0x172a86u)
                    {
                        auto it = std::find_if(queued_text_anchors.begin(), queued_text_anchors.end(),
                                               [text_ptr](const auto& entry) { return entry.first == text_ptr; });
                        if (it != queued_text_anchors.end())
                        {
                            eff = it->second;
                            queued_text_anchors.erase(it);
                        }
                    }
                    else if (active_anchor != HudAnchor::none && text_ptr)
                        eff = resolve_text_anchor(active_anchor, rd_f32(text_ptr + 0x20));
                    if (eff != HudAnchor::none)
                    {
                        text_draw_anchor = eff;
                        text_draw_scope = {ret_pc, sp, c.fs_base};
                        update_hud_return_pc();
                    }
                }
                else if (c.eip == 0x1794f0 && text_draw_scope.active() && c.fs_base == text_draw_scope.thread)
                {
                    const uint32_t sp = c.r[4];
                    const uint32_t vertices = c.rd32(sp + 4);
                    const uint32_t quad_count = c.rd32(sp + 8);
                    const uint32_t flags = c.rd32(sp + 12);
                    if (vertices && quad_count && quad_count <= 4096u)
                    {
                        const float anchor_x = text_draw_anchor == HudAnchor::left ? 0.f : text_draw_anchor == HudAnchor::center ? 320.f : 640.f;
                        const float orig_scale_x = rd_f32(0x628928);
                        const float offset_x = anchor_x * (1.f - inv_stretch) * orig_scale_x;
                        const float half_px = 0.5f * orig_scale_x;
                        for (uint32_t i = 0; i < quad_count * 4u; ++i)
                        {
                            const uint32_t vx_addr = vertices + i * 0x1cu;
                            wr_f32(vx_addr, (rd_f32(vx_addr) + half_px) * inv_stretch + offset_x - half_px);
                        }
                        c.wr32(sp + 12, flags | 0x1000u);
                    }
                }
            }
        }
        if (unlock_everything || unlimited_money)
            input->qol->observe_career_cheats(c);
        observe_title_dispatch();
        if (check_quick_course && c.eip == 0x120970 && input && input->retried_results)
        {
            log << "Retried race reached GO on course " << c.rd32(0x5235cc) << ".\n" << std::flush;
            input->retried_results = false;
        }
        if (input && (c.eip == 0x34140 || c.eip == 0x343ea)) input->driving_controls(c);
        if (input && (c.eip == 0x35f00 || c.eip == 0x39f8f)) input->drivetrain(c);
        if (input && c.eip == 0x3be60) input->player_feedback(c);
        // Original race_text_hud_draw (0x000b2f00) only draws single-digit laps outside
        // Time Attack, indexing past the 0..9 digit sprites when laps >= 10. Route 2-digit
        // current lap through the Time Attack 2-digit path (0x000b33d3), shift the lap '/'
        // sprite (14701 right after type 1) and total laps right by the same 26px advance so
        // 2-digit current laps never collide with the 'LAP' label, and route 2-digit total
        // laps through the 2-digit car-count path (0x000b37a8).
        if (c.eip == 0x000b3322u)
        {
            const bool time_attack = c.rd32(0x5235bcu) == 10u || (c.rd32(0x4e4300u) & 0x2000u) != 0u;
            if (!time_attack && c.r[7] == 14701u && c.rd8(c.r[6] - 0x08u) == 1u &&
                c.rd32(c.r[3] + c.r[5] * 4u + 0x20u) >= 9u)
                c.wrf32(c.r[4] + 0x2cu, c.rdf32(c.r[4] + 0x2cu) + c.rdf32(0x2b442cu));
        }
        else if (c.eip == 0x000b336cu || c.eip == 0x000b33a8u)
        {
            const bool time_attack = c.rd32(0x5235bcu) == 10u || (c.rd32(0x4e4300u) & 0x2000u) != 0u;
            const uint32_t lap_zero_based = c.rd32(c.r[3] + c.r[5] * 4u + 0x20u);
            if (!time_attack && lap_zero_based >= 9u)
            {
                if (c.eip == 0x000b33a8u)
                {
                    const double v = double(c.rdf32(c.r[4] + 0x58u));
                    c.st(0) = c.fround(c.st(0) * v);
                    c.r[4] += 4u;
                    c.wrf32(c.r[4] + 0x54u, float(c.st(0)));
                    c.fpop();
                    c.eip = 0x000b33d3u;
                    return;
                }
                if (c.rd32(c.r[3] + c.r[5] * 4u + 0x104u) == 0u)
                {
                    c.eip = 0x000b33d3u;
                    return;
                }
            }
        }
        else if (c.eip == 0x000b354du)
        {
            const bool time_attack = c.rd32(0x5235bcu) == 10u || (c.rd32(0x4e4300u) & 0x2000u) != 0u;
            if (!time_attack && c.rd32(c.r[3] + c.r[5] * 4u + 0x20u) >= 9u)
                c.wrf32(c.r[4] + 0x2cu, c.rdf32(c.r[4] + 0x2cu) + c.rdf32(0x2b442cu));
            const uint32_t total_laps = c.rd32(c.r[3] + c.r[5] * 4u + 0x30u);
            if (total_laps >= 10u)
            {
                c.r[0] = (std::min)(total_laps, 99u);
                c.eip = 0x000b37a8u;
                return;
            }
        }
        if ((c.eip == 0x125f0eu || c.eip == 0x12652eu || c.eip == 0x126d14u ||
             c.eip == 0x126e8fu || c.eip == 0x1681d9u || c.eip == 0x168204u) &&
            (c.rd32(0x4e4300u) & 0x200u) == 0u)
        {
            // Original Xbox bug fix: Race_timer_update (0x11f280) stores finish_tick (0x5234b8) as an
            // integer 60 Hz frame count and ranks finished cars with strict `<`, leaving same-frame
            // finishes tied (e.g. 1st, 1st, 3rd). Hook all 6 return PCs of 0x11f280 (since its `ret`
            // at 0x11f40c falls through inside the translated page and never hits the dispatcher),
            // snapshot each finisher's continuous track progress (0x57080) on its crossing tick, and
            // force a strict permutation in 0x523478 with dead heats awarded to the player.
            static std::array<int32_t, 16> pf_tick{};
            static std::array<double, 16> pf_progress{};
            static std::array<uint32_t, 16> pf_running_rank{};
            static bool pf_initialized = false;
            static bool pf_tie_logged = false;
            if (!pf_initialized)
            {
                pf_tick.fill(-1);
                pf_initialized = true;
            }
            const uint32_t num_cars = c.rd32(0x523274u);
            if (num_cars > 0u && num_cars <= 16u)
            {
                const uint32_t num_players = c.rd32(0x523270u);
                const bool tracked = c.rd32(0x5236f8u + 0x64u) >= num_cars;
                float dist_scale = 0.01f;
                std::memcpy(&dist_scale, c.host(0x29ade4u), sizeof(dist_scale));
                if (!std::isfinite(dist_scale) || dist_scale <= 0.f) dist_scale = 0.01f;
                bool any_finished = false;
                for (uint32_t i = 0u; i < 16u; ++i)
                {
                    const int32_t ft = (i < num_cars) ? int32_t(c.rd32(0x5234b8u + 4u * i)) : -1;
                    if (ft <= 0)
                    {
                        pf_tick[i] = -1;
                        pf_progress[i] = 0.0;
                        pf_running_rank[i] = i;
                    }
                    else
                    {
                        any_finished = true;
                        if (ft != pf_tick[i])
                        {
                            pf_tick[i] = ft;
                            if (tracked)
                            {
                                const uint32_t rec = 0x523760u + 0x20u * i;
                                const int32_t total_nodes = int32_t(c.rd32(rec + 0x08u));
                                float local_z = 0.f;
                                std::memcpy(&local_z, c.host(rec + 0x18u), sizeof(local_z));
                                if (!std::isfinite(local_z)) local_z = 0.f;
                                pf_progress[i] = double(total_nodes) - double(local_z) * double(dist_scale);
                                pf_running_rank[i] = c.rd32(rec + 0x00u);
                            }
                            else
                            {
                                pf_progress[i] = 0.0;
                                pf_running_rank[i] = i;
                            }
                        }
                    }
                }
                if (!any_finished)
                {
                    pf_tie_logged = false;
                }
                else
                {
                    uint32_t finished_count = 0u;
                    bool needs_resolve = false;
                    uint32_t seen_ranks_mask = 0u;
                    for (uint32_t i = 0u; i < num_cars; ++i)
                    {
                        if (pf_tick[i] > 0) ++finished_count;
                        const uint32_t r = c.rd32(0x523478u + 4u * i);
                        if (r >= num_cars || (seen_ranks_mask & (1u << r)) != 0u)
                            needs_resolve = true;
                        else
                            seen_ranks_mask |= (1u << r);
                    }
                    for (uint32_t i = 0u; i < num_cars && !needs_resolve; ++i)
                    {
                        if (pf_tick[i] <= 0)
                        {
                            if (c.rd32(0x523478u + 4u * i) < finished_count)
                                needs_resolve = true;
                            continue;
                        }
                        for (uint32_t j = i + 1u; j < num_cars; ++j)
                        {
                            if (pf_tick[j] == pf_tick[i])
                            {
                                needs_resolve = true;
                                break;
                            }
                        }
                    }
                    if (needs_resolve)
                    {
                        // Small transitive dead-heat advantage (0.25 m past the line) for human player(s)
                        // on same-tick finishes so simultaneous front-tire crossings go to the player
                        // while clear AI photo-finish leads remain accurate.
                        const double dead_heat_bonus = 0.25 * double(dist_scale);
                        std::array<uint32_t, 16> order{};
                        for (uint32_t i = 0u; i < num_cars; ++i) order[i] = i;
                        auto unfinished_rank = [&](uint32_t slot) -> uint32_t
                        {
                            if (tracked) return c.rd32(0x523760u + 0x20u * slot);
                            return c.rd32(0x523478u + 4u * slot);
                        };
                        std::sort(order.begin(), order.begin() + num_cars, [&](uint32_t a, uint32_t b)
                        {
                            const bool fin_a = pf_tick[a] > 0;
                            const bool fin_b = pf_tick[b] > 0;
                            if (fin_a != fin_b) return fin_a;
                            if (fin_a)
                            {
                                if (pf_tick[a] != pf_tick[b]) return pf_tick[a] < pf_tick[b];
                                const bool hum_a = a < num_players;
                                const bool hum_b = b < num_players;
                                const double score_a = pf_progress[a] + (hum_a ? dead_heat_bonus : 0.0);
                                const double score_b = pf_progress[b] + (hum_b ? dead_heat_bonus : 0.0);
                                if (score_a != score_b) return score_a > score_b;
                                if (hum_a != hum_b) return hum_a;
                                if (pf_running_rank[a] != pf_running_rank[b]) return pf_running_rank[a] < pf_running_rank[b];
                                return a < b;
                            }
                            const uint32_t ra = unfinished_rank(a);
                            const uint32_t rb = unfinished_rank(b);
                            if (ra != rb) return ra < rb;
                            return a < b;
                        });
                        for (uint32_t rank = 0u; rank < num_cars; ++rank)
                        {
                            c.wr32(0x523478u + 4u * order[rank], rank);
                        }
                        if (!pf_tie_logged)
                        {
                            pf_tie_logged = true;
                            log << "Photo-finish tie-breaker resolved same-tick finish ranks:";
                            for (uint32_t rank = 0u; rank < num_cars; ++rank)
                            {
                                const uint32_t car = order[rank];
                                if (pf_tick[car] > 0)
                                    log << " P" << (rank + 1u) << "=car" << car
                                        << "(t=" << pf_tick[car] << ",prog=" << pf_progress[car] << ")";
                            }
                            log << ".\n" << std::flush;
                        }
                    }
                }
            }
        }
        if (input && c.eip == 0x1252b0) input->race_results(c, log);
        if (input && c.eip == 0xa46c0)
        {
            const auto [enabled, pressed] = input->backup_controls();
            const auto hint = files.storage_screen(c, enabled, pressed);
            if (graphics && graphics->backup_hint != hint)
            {
                graphics->backup_hint = hint;
                if (check_career_reload && !hint.empty()) log << "Career backup selection: " << hint << ".\n" << std::flush;
            }
        }
        if (input && graphics && c.eip == 0x50420 && c.r[1] == input->unused_showroom &&
            c.rd32(0x5230d0) == 14 && c.rd32(c.r[1] + 0x498) == 2)
            graphics->draw_unused_catalog_name = true;
        if (input && (c.eip == 0x50650 || c.eip == 0x4bf80)) input->car_shop(c, log);
        if (input && (c.eip == 0x79ab0 || c.eip == 0x7bed0 || c.eip == 0x7d230 ||
                      c.eip == 0x8713b || c.eip == 0x8b840 || c.eip == 0x8d280))
            input->quick_battle_makers(c, log);
        if (input && (c.eip == 0x85ef0 || c.eip == 0x86e43 || c.eip == 0x87170)) input->car_shop_grid_draw(c, graphics);
        if (input && (c.eip == 0x180d40 || c.eip == 0x181040) && c.rd32(c.r[4]) >= 0x7d9d0 && c.rd32(c.r[4]) < 0x7f3b0)
            input->compact_maker_sprite(c);
        if (input && input->qol && c.eip == 0x69b64u)
        {
            const auto init_stock_car = [&](uint16_t model)
            {
                const Cpu saved = c;
                constexpr uint32_t sentinel = 0xdeadc0deu;
                c.push32(uint32_t(model));
                c.push32(0x4e448cu);
                c.push32(sentinel);
                c.eip = 0x336c0u;
                for (unsigned steps = 0; steps < 65536u && c.eip != sentinel; ++steps)
                {
                    XboxPlatformService svc = nullptr;
                    const uint8_t tag = fast_dispatch_ptr ? fast_dispatch_ptr->lookup(c.eip, svc) : 0u;
                    if ((tag & 4u) && svc)
                    {
                        c.eip = svc(c, files, graphics, input, audio, log);
                    }
                    else
                    {
                        c.eip = run_page(pages, c);
                    }
                }
                c = saved;
            };
            input->qol->on_new_career_initialized(c, init_stock_car, log);
        }
        if (c.eip == 0x408c0u)
        {
            const bool enhanced = !graphics || graphics->factory_paints_enabled();
            sgt::host::sync_xbox_factory_paints(c, enhanced);
            sgt::host::observe_factory_paint_apply(c);
        }
        if (c.eip == 0x2fa90u)
        {
            const bool enhanced = !graphics || graphics->factory_paints_enabled();
            sgt::host::sync_xbox_factory_paints(c, enhanced);
        }
        if (input && input->qol && c.eip == 0x3be60u)
        {
            input->qol->sync_speed_limit(c);
        }
        if (input && input->qol &&
            (c.eip == 0x2ee50 || c.eip == 0x2ef40 || c.eip == 0x2fa90 || c.eip == 0x33710 || c.eip == 0x376c0 || c.eip == 0x416ba || c.eip == 0x4bab0 || c.eip == 0x4bb98 || c.eip == 0x4bbcd ||
             c.eip == 0x4bf80 || c.eip == 0x4c7c0 ||
             c.eip == 0x4dd80 || c.eip == 0x50650 || c.eip == 0x71b40 || c.eip == 0x7d230 || c.eip == 0x7d706 ||
             c.eip == 0x880b8 || c.eip == 0x895dd ||
             c.eip == 0x8b5d1 || c.eip == 0x8b631 ||
             c.eip == 0x8b6c6 || c.eip == 0x8cd60 || c.eip == 0x8d120 || c.eip == 0x8d4c5 ||
             c.eip == 0x8d6eb || c.eip == 0x8e6fa || c.eip == 0x91dc0 || c.eip == 0x97ca0 ||
             c.eip == 0x97fc0 || c.eip == 0x9852b || c.eip == 0x98552 ||
             c.eip == 0xbcfe0 || c.eip == 0xc0fc0 || c.eip == 0xc40f0 || c.eip == 0xc62d8 || c.eip == 0x112ee0 || c.eip == 0x1149d0 ||
             c.eip == 0x114c90 || c.eip == 0x114cf9 || c.eip == 0x1151b0 || c.eip == 0x116ba0 ||
             c.eip == 0x117e66 || c.eip == 0x1192a1 || c.eip == 0x1195bf || c.eip == 0x1252b0 ||
             c.eip == 0x128004 || c.eip == 0x1284f0 || c.eip == 0x128e40 || c.eip == 0x129c30 ||
             c.eip == 0x133dac || c.eip == 0x133dd6 || c.eip == 0x133e23 || c.eip == 0x133e35 || c.eip == 0x133e40 || c.eip == 0x133e4b ||
             c.eip == 0x135230 || c.eip == 0x1354a0 || c.eip == 0x136eab || c.eip == 0x137e18 ||
             c.eip == 0x1563a0))
            input->qol->observe(c, input->custom_brand_slot(), input->opel_showroom, input->unused_showroom, log);
        if (c.eip == 0xaff31u)
        {
            const uint32_t slot = c.rd32(c.r[4] + 8u);
            if (slot < 0x4fe0u)
            {
                c.wr32(0x55d8f8u + slot * 8u, 0u);
            }
        }
        if (input && input->qol && c.eip == 0x10d578u)
            input->qol->prepare_course_starting_grid(c, virtual_memory, log);
        const bool photo_rerender = graphics && graphics->is_photo_rerender_in_flight();
        if (photo_rerender &&
            (c.eip == 0x2fe10u || c.eip == 0x2fe40u || c.eip == 0x2fea4u || c.eip == 0x411f0u ||
             c.eip == 0x6a3edu || c.eip == 0x6f180u || c.eip == 0x6fe80u ||
             c.eip == 0xaad90u || c.eip == 0xaae71u || c.eip == 0xaaed4u))
        {
            graphics->apply_photo_guest_hook(c);
        }
        if (!photo_rerender && input && (c.eip == 0x15655 || c.eip == 0x17657 || c.eip == 0x2260b || c.eip == 0x22658 || c.eip == 0x2fe10))
            input->camera(c, virtual_memory, log);
        if (!photo_rerender && input && (c.eip == 0x411f0 || c.eip == 0x6a3ed))
            input->car_visibility(c, log);
    };
    FastDispatchTable fast_dispatch;
    fast_dispatch_ptr = &fast_dispatch;
    for_each_xbox_platform_service([](uint32_t address, XboxPlatformService fn, void* ctx) {
        static_cast<FastDispatchTable*>(ctx)->add_service(address, fn);
    }, &fast_dispatch);
    install_user_music(virtual_memory, [](void* ctx, uint32_t address, XboxPlatformService fn) {
        static_cast<FastDispatchTable*>(ctx)->add_service(address, fn);
    }, &fast_dispatch, log);
    // Disable the Original Xbox 64 MiB >6-car downgrade throttle (FUN_00069c80).
    // On PC this prevents LOD0/LOD1 load/unload mismatches across Career DAT_0051fc60 transitions
    // (which crashed FUN_0012bf10 -> FUN_0003f2f0 -> FUN_001788e0 and leaked LOD1/soundbank 6)
    // and restores full visuals (rearview mirror, trackside props, shadows, LOD0) in >6-car Career races.
    fast_dispatch.add_service(0x69c80u, [](Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&) -> uint32_t
    {
        cpu.r[0] &= 0xffffff00u;
        cpu.cf = 0;
        cpu.of = 0;
        cpu.af = 0;
        cpu.zf = 1;
        cpu.sf = 0;
        cpu.pf = 1;
        return cpu.pop32();
    });
    // Retail FUN_000300d0 / FUN_000300f0 back up and restore the player's CarProfile
    // (0xa1 dwords = 0x284 bytes at 0x51fc68) using CarProfile slot 15 (0x522224) as scratch,
    // assuming offline Career races never exceed 6 cars. On a 16-car grid, slot 15 is live AI
    // car #15: 0x300d0 overwrote AI #15 with the player's car stats (multiplied by AI scaling),
    // and 0x300f0 copied AI #15's mutated profile back over player slot 0 on race exit, breaking
    // post-race Replay playback. Keep the player profile backup off-grid instead.
    static std::array<uint8_t, 0x284u> player_car_profile_backup{};
    static bool player_car_profile_backup_valid = false;
    player_car_profile_backup.fill(0u);
    player_car_profile_backup_valid = false;
    fast_dispatch.add_service(0x300d0u, [](Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&) -> uint32_t
    {
        std::memcpy(player_car_profile_backup.data(), cpu.host(0x51fc68u), player_car_profile_backup.size());
        player_car_profile_backup_valid = true;
        cpu.r[1] = 0u;
        return cpu.pop32();
    });
    fast_dispatch.add_service(0x300f0u, [](Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&) -> uint32_t
    {
        if (player_car_profile_backup_valid)
        {
            std::memcpy(cpu.host(0x51fc68u), player_car_profile_backup.data(), player_car_profile_backup.size());
        }
        cpu.r[1] = 0u;
        return cpu.pop32();
    });
    for (uint32_t pc : {0x9b0beu, 0x9b0deu}) fast_dispatch.add_tag(pc, 1);
    for (uint32_t pc : {0x79ab0u, 0x7bed0u, 0x7d230u, 0x7d706u, 0x8713bu, 0x87170u, 0x8b840u, 0x8d280u})
        fast_dispatch.add_tag(pc, 1);
    if (unlock_everything)
        for (uint32_t pc : {0x69650u, 0x135d08u, 0x135dfau, 0x136680u, 0x13755eu, 0x137960u, 0x138990u}) fast_dispatch.add_tag(pc, 1);
    if (unlimited_money)
        for (uint32_t pc : {0x118bb0u, 0x116680u}) fast_dispatch.add_tag(pc, 1);
    if (christmas_mode)
        for (uint32_t pc : {0x84e80u, 0x87e8fu, 0x8af3cu, 0x8d280u, 0x8d28cu, 0x8db49u})
            fast_dispatch.add_tag(pc, 1);
    if (graphics) fast_dispatch.add_tag(0x2078f0, 2);
    if (graphics)
    {
        fast_dispatch.add_tag(0x2c6f0, 1);
        fast_dispatch.add_tag(0x175a70, 1);
        for (auto pc : effect_returns) fast_dispatch.add_tag(pc, 1);
    }
    for (uint32_t pc : {
        0x1461au, 0x15655u, 0x17657u, 0x2260bu, 0x22658u, 0x2cf90u, 0x2ee50u, 0x2ef40u, 0x2fa90u, 0x2fe10u, 0x2fe40u, 0x2fea4u, 0x32910u, 0x33710u, 0x34140u, 0x343eau, 0x35f00u, 0x37510u, 0x376c0u, 0x39f8fu, 0x3be60u, 0x3efd0u, 0x3f0c0u,
        0x3fd90u, 0x40180u, 0x40600u, 0x408c0u, 0x411f0u, 0x416bau, 0x4bab0u, 0x4bb98u, 0x4bbcdu,
        0x4bf80u, 0x4c7c0u, 0x4dd80u, 0x50420u, 0x50650u, 0x5c910u, 0x5afd0u, 0x677e0u, 0x69b64u, 0x6a3edu, 0x6f180u, 0x6fe80u, 0x71b40u, 0x85ef0u, 0x86e43u, 0x880b8u, 0x895ddu, 0x8b5d1u, 0x8b631u, 0x8b6c6u, 0x8cd60u, 0x8d120u, 0x8d4c5u, 0x8d6ebu, 0x8e6fau, 0x91dc0u, 0x97ca0u, 0x97fc0u, 0x9852bu, 0x98552u,
        0xa46c0u, 0xa9c60u, 0xaad90u, 0xaae71u, 0xaaed4u, 0xaff31u, 0xb10f0u, 0xb2f00u, 0xb3322u, 0xb336cu, 0xb33a8u, 0xb354du, 0xb4980u, 0xb5a10u, 0xb5db0u, 0xb6260u, 0xb6e20u, 0xbcfe0u, 0xc0fc0u, 0xc40f0u, 0xc62d8u,
        0x10d578u, 0x112ee0u, 0x1149d0u, 0x114c90u, 0x114cf9u, 0x1151b0u, 0x116ba0u, 0x117e66u, 0x1192a1u, 0x1195bfu, 0x1252b0u, 0x125f0eu, 0x12652eu, 0x126d14u, 0x126e8fu, 0x127760u, 0x128004u, 0x1284f0u, 0x128e40u, 0x129c30u, 0x133dacu, 0x133dd6u, 0x133e23u, 0x133e35u, 0x133e40u, 0x133e4bu, 0x135230u, 0x1354a0u, 0x136eabu, 0x137e18u, 0x149bb0u, 0x1563a0u, 0x1681d9u, 0x168204u, 0x16c600u, 0x16fa00u, 0x172b50u, 0x1794f0u, 0x17c9c2u, 0x180d40u, 0x181040u, 0x183cf0u, 0x183ee0u, 0x189beeu, 0x18baf2u
    }) fast_dispatch.add_tag(pc, 1);
    if (trace_title || race_cheat || fixed_quick_grid || profile_race || check_local || check_options ||
        check_mirror || check_career_storage || check_career_reload || check_legacy_import || check_local_owned ||
        check_quick_course || observe_online_media_and_cheats_enabled || observe_garage_enabled || check_race_mode)
    {
        for (uint32_t pc : {
            0x4a150u, 0x4c360u, 0x4c7c0u, 0x51d10u, 0x582e0u, 0x63240u, 0x68dd0u, 0x6ae40u,
            0x6c2b0u, 0x6d220u, 0x6e470u, 0x6ee50u, 0x6ff40u, 0x70d80u, 0x70ff0u, 0x71b40u,
            0x7adc0u, 0x7bed0u, 0x7d230u, 0x80c20u, 0x827a0u, 0x87210u, 0x8b2f0u, 0x8cd60u,
            0x8dc4fu, 0x91930u, 0x91dc0u, 0x93b10u, 0x94380u, 0x963e0u, 0x97ca0u, 0x99110u,
            0xa3bf0u, 0xa9b60u, 0xa9dc0u, 0xc01a0u, 0xc0fc0u, 0xc21adu, 0xc3947u, 0xc40f0u,
            0xc63e6u, 0xd66e0u, 0xdb140u, 0xe58b0u, 0xfad30u, 0xfc290u, 0x100f60u, 0x103410u,
            0x103e00u, 0x1052c0u, 0x113910u, 0x115ef0u, 0x116680u, 0x118bb0u, 0x11b980u, 0x11bf50u,
            0x11ef70u, 0x11f280u, 0x11f420u, 0x11fa70u, 0x120970u, 0x124130u, 0x126610u, 0x127010u,
            0x129d40u, 0x12ce40u, 0x135c00u, 0x1360e0u, 0x136680u, 0x137700u, 0x137960u, 0x13c570u,
            0x13fd80u, 0x142630u, 0x1459e0u, 0x1477fbu, 0x14bb80u, 0x14c190u, 0x14d230u, 0x154b00u,
            0x154d50u, 0x1558b0u, 0x15c020u, 0x167a60u, 0x167f72u, 0x1cf743u, 0x1d16dcu, 0x205d10u
        }) fast_dispatch.add_tag(pc, 1);
    }
    struct CallbackCtx
    {
        decltype(dispatch_observers)* observers;
        decltype(submit_indexed_material)* indexed;
    } callback_ctx{&dispatch_observers, &submit_indexed_material};
    const FastBatchArgs batch_args{
        &fast_dispatch, pages.data(), pages.size(), &files, graphics, input, &audio, &log,
        &car_render_return, &vehicle_return_pc, &link_result_return, &hud_return_pc,
        [](void* p) { (*static_cast<CallbackCtx*>(p)->observers)(); },
        [](void* p) { (*static_cast<CallbackCtx*>(p)->indexed)(); },
        &callback_ctx, 512u
    };
    if (graphics)
    {
        graphics->on_indexed_material = batch_args.on_indexed_material;
        graphics->on_indexed_material_ctx = batch_args.callback_ctx;
    }
    for (;;)
    {
        auto dispatch_time = xbox_uptime_100ns();
        if (dispatch_profile_end)
        {
            if (++dispatch_count % 509 == 0) ++dispatch_edges[{preceding_pc, c.eip}];
            preceding_pc = c.eip;
            if (dispatch_time >= dispatch_profile_end)
            {
                std::vector<std::pair<uint32_t, std::pair<uint32_t, uint32_t>>> edges;
                for (const auto& [edge, count] : dispatch_edges) edges.emplace_back(count, edge);
                std::sort(edges.rbegin(), edges.rend());
                log << "Race dispatch entries " << dispatch_count << ", sampled every 509 entries.\n";
                for (size_t i = 0; i < (std::min)(size_t(40), edges.size()); ++i)
                    log << "Race dispatch edge " << std::hex << edges[i].second.first << " -> " << edges[i].second.second
                        << std::dec << " samples " << edges[i].first << ".\n";
                dispatch_profile_end = 0;
            }
        }
        if (!threads.schedule(c, dispatch_time, interrupted.has_value())) break;
        if (quit.load(std::memory_order_relaxed) || (verify_boot && completed_frame)) return;
        if (input && input->qol && input->qol->exit_to_desktop)
        {
            log << "Exit game and launcher requested from the menu.\n";
            return;
        }
        if (c.eip == unwind_return)
        {
            unwind_frame(c, unwinds);
            continue;
        }
        c.wr32(tick_count, static_cast<uint32_t>(dispatch_time / 10000));
        if (c.eip == dpc_return && interrupted)
        {
            c = *interrupted;
            c.wr8(c.fs_base + 0x24, interrupted_irql);
            interrupted.reset();
        }
        if (ethernet_interrupt && ethernet.service(c, virtual_memory, dispatch_time) &&
            !interrupted && c.fs_base && c.rd8(c.fs_base + 0x24) < c.rd8(ethernet_interrupt + 12))
        {
            interrupted = c;
            interrupted_irql = c.rd8(c.fs_base + 0x24);
            c.wr8(c.fs_base + 0x24, c.rd8(ethernet_interrupt + 12));
            c.push32(c.rd32(ethernet_interrupt + 4));
            c.push32(ethernet_interrupt);
            c.push32(dpc_return);
            c.eip = c.rd32(ethernet_interrupt);
        }
        // The active display mode supplies the retrace period.
        // Deliver the retrace even while a different Xbox worker is running.
        if (graphics && graphics->refresh_hz())
        {
            const int64_t target_period = graphics->refresh_hz() == 50 ? 200000 : 166667;
            if (target_period != vblank_period)
            {
                vblank_period = target_period;
                const auto now_vblank = uint64_t(dispatch_time / vblank_period) + 1;
                vblank_count = (std::max)(vblank_count, now_vblank);
                next_vblank = int64_t(now_vblank) * vblank_period;
                last_flip_vblank = vblank_count;
            }
        }
        const auto device = c.rd32(0x214f88);
        if (dispatch_time >= next_vblank && device == 0x214f90 && !interrupted &&
            c.fs_base && c.rd8(c.fs_base + 0x24) < 2)
        {
            const auto tick_vblank = uint64_t(dispatch_time / vblank_period);
            field_parity = unsigned(tick_vblank) & 1;
            vblank_count = (std::max)(vblank_count + 1, tick_vblank + 1);
            next_vblank = int64_t(tick_vblank + 1) * vblank_period;
            if (graphics) graphics->note_guest_vblank(SDL_GetTicksNS(), uint64_t(vblank_period) * 100ull);
            audio.refresh_pcm(c, log, dispatch_time);
            const auto event = device + 0x1dbc;
            c.wr32(event + 4, 1);
            threads.signal(event);
            if (flip_wait_target && vblank_count >= flip_wait_target)
            {
                flip_wait_target = 0;
                last_flip_vblank = vblank_count;
                threads.signal(flip_vblank_object);
            }
            if (const auto callback = c.rd32(device + 0x1db8))
            {
                if (callback != 0x1862c0) c.stop(callback, "Xbox vertical blank callback data");
                interrupted = c;
                interrupted_irql = c.rd8(c.fs_base + 0x24);
                c.wr8(c.fs_base + 0x24, 2);
                c.push32(dpc_return);
                c.eip = callback;
            }
        }
        // Once the game is idle, no more sound calls are coming this frame.
        const bool idle = c.eip == XboxThreads::idle_pc && !threads.has_ready();
        if (audio.mix_due(idle ? INT64_MAX : dispatch_time) && !interrupted && c.fs_base && c.rd8(c.fs_base + 0x24) < 2)
            audio.mix_pending_blocks(c, log);
        if (graphics && !interrupted && device == 0x214f90 && c.fs_base && c.rd8(c.fs_base + 0x24) < 2 &&
            c.eip != XboxThreads::idle_pc && c.eip != XboxThreads::exit_pc)
        {
            if (const unsigned flip_interval = graphics->take_flip_interval())
            {
                if (!profile_race && !graphics->is_photo_active())
                {
                    const uint64_t target = last_flip_vblank + flip_interval;
                    if (vblank_count < target)
                    {
                        flip_wait_target = target;
                        threads.wait(c, flip_vblank_object);
                    }
                    else
                    {
                        last_flip_vblank = vblank_count;
                    }
                }
            }
        }
        if (!timers.empty() && !interrupted && ((++timer_poll & 63) == 0 || c.eip == XboxThreads::idle_pc) &&
            c.fs_base && c.rd8(c.fs_base + 0x24) < 2 && timers.begin()->first <= dispatch_time)
        {
            const auto timer = timers.begin()->second;
            timers.erase(timers.begin());
            if (c.rd32(timer + 8) != timer + 8)
                c.stop(c.eip, "Xbox timer dispatch to a waiting thread");
            const auto period = c.rd32(timer + 36);
            if (period)
            {
                const auto deadline = dispatch_time + int64_t(period) * 10000;
                c.wr8(timer + 1, 0);
                c.wr64(timer + 16, deadline);
                timers.emplace(deadline, timer);
            }
            c.wr8(timer + 3, period != 0);
            c.wr32(timer + 4, 1);
            if (const auto dpc = c.rd32(timer + 32))
            {
#ifdef _WIN32
                FILETIME now;
                GetSystemTimeAsFileTime(&now);
                queue_dpc(dpc, now.dwLowDateTime, now.dwHighDateTime);
#else
                const uint64_t now = posix_filetime_now();
                queue_dpc(dpc, uint32_t(now), uint32_t(now >> 32));
#endif
            }
        }
        if (!pending_dpcs.empty() && !interrupted && c.fs_base && c.rd8(c.fs_base + 0x24) < 2)
        {
            const auto dpc = pending_dpcs.front();
            pending_dpcs.pop_front();
            c.wr8(dpc + 2, 0);
            interrupted = c;
            interrupted_irql = c.rd8(c.fs_base + 0x24);
            c.wr8(c.fs_base + 0x24, 2);
            c.push32(c.rd32(dpc + 24));
            c.push32(c.rd32(dpc + 20));
            c.push32(c.rd32(dpc + 16));
            c.push32(dpc);
            c.push32(dpc_return);
            c.eip = c.rd32(dpc + 12);
        }
        if (audio.has_stream_completion() && !interrupted && c.fs_base && c.rd8(c.fs_base + 0x24) < 2)
        {
            interrupted = c;
            interrupted_irql = c.rd8(c.fs_base + 0x24);
            c.wr8(c.fs_base + 0x24, 2);
            audio.enter_stream_completion(c, dpc_return);
        }
        const bool idle_yield = c.eip != XboxThreads::idle_pc && threads.consume_idle_yield();
        if (c.eip == XboxThreads::idle_pc || idle_yield)
        {
            if (idle_yield || !threads.has_ready())
            {
                int64_t idle_now = dispatch_time;
                if (graphics && graphics->is_interp_active())
                {
                    graphics->poll_interpolation(log, true);
                    idle_now = xbox_uptime_100ns();
                    // Replay can cross the vblank we were about to wait for.
                    // Dispatch it now instead of sleeping another idle interval.
                    if (device == 0x214f90 && dispatch_time < next_vblank && idle_now >= next_vblank)
                        continue;
                }
                int64_t wake = idle_now + (ethernet_interrupt ? 10000 : idle_yield ? 50000 : 200000);
                if (device == 0x214f90 && next_vblank > idle_now)
                    wake = (std::min)(wake, next_vblank);
                wake = (std::min)(wake, threads.next_timeout_100ns());
                if (!timers.empty())
                    wake = (std::min)(wake, timers.begin()->first);
                uint64_t next_interp_ns = UINT64_MAX;
                bool wake_for_interp = false;
                if (graphics && graphics->is_interp_active())
                {
                    next_interp_ns = graphics->next_interp_present_ns();
                    if (next_interp_ns != UINT64_MAX)
                    {
                        const uint64_t now_ns = SDL_GetTicksNS();
                        const int64_t rem_interp = next_interp_ns > now_ns ? int64_t((next_interp_ns - now_ns) / 100ull) : 0;
                        const int64_t interp_wake = idle_now + rem_interp;
                        if (interp_wake <= wake)
                        {
                            wake = interp_wake;
                            wake_for_interp = true;
                        }
                    }
                }
                const int64_t remaining = wake - idle_now;
                if (remaining > 0 && !audio.has_stream_completion())
                {
                    if (wake_for_interp && graphics)
                    {
                        graphics->sleep_until_ns(next_interp_ns);
                    }
#ifdef _WIN32
                    else if (idle_timer)
                    {
                        const int64_t spin_margin = (device == 0x214f90 && wake == next_vblank) ? 1500 : 0;
                        if (remaining > spin_margin)
                        {
                            LARGE_INTEGER due{};
                            due.QuadPart = -(remaining - spin_margin);
                            if (SetWaitableTimer(idle_timer.get(), &due, 0, nullptr, nullptr, FALSE))
                                WaitForSingleObject(idle_timer.get(), 25);
                        }
                        if (spin_margin > 0)
                            while (xbox_uptime_100ns() < wake && !quit.load(std::memory_order_relaxed))
                                YieldProcessor();
                    }
                    else
                    {
                        SDL_Delay(1);
                    }
#else
                    else
                    {
                        const int64_t spin_margin = (device == 0x214f90 && wake == next_vblank) ? 1500 : 0;
                        if (remaining > spin_margin)
                        {
                            const int64_t sleep_ns = (std::min)(int64_t(25000000), int64_t((remaining - spin_margin) * 100ll));
                            timespec ts{sleep_ns / 1000000000ll, sleep_ns % 1000000000ll};
                            nanosleep(&ts, nullptr);
                        }
                        if (spin_margin > 0)
                            while (xbox_uptime_100ns() < wake && !quit.load(std::memory_order_relaxed))
                                _mm_pause();
                    }
#endif
                }
            }
            continue;
        }
        uint32_t next = 0;
        if (entered_frame && !dispatch_profile_end)
        {
            next = run_fast_batch(pages, c, batch_args);
            if (graphics) graphics->poll_semaphores(c, log);
            if (!next) continue;
        }
        else
        {
            XboxPlatformService service = nullptr;
            const uint8_t tag = fast_dispatch.lookup(c.eip, service);
            if ((tag & 1) || c.eip == car_render_return || c.eip == vehicle_return_pc || c.eip == link_result_return || c.eip == hud_return_pc)
                dispatch_observers();
            if (tag & 2)
            {
                submit_indexed_material();
                continue;
            }
            if (tag & 4)
            {
                c.eip = service(c, files, graphics, input, audio, log);
                if (graphics && c.eip == 0x2078f0 && c.eip != car_render_return &&
                    c.eip != vehicle_return_pc && c.eip != link_result_return && c.eip != hud_return_pc)
                    submit_indexed_material();
                continue;
            }
            next = run_page(pages, c);
            if (graphics) graphics->consume_commands(c, log);
            if (!entered_frame && c.eip == 0x16c6a0 && next == 0x224359)
            {
                log << "Entered the original frame callback at 0x0016c6a0.\n" << std::flush;
                entered_frame = true;
            }
            if ((next >> 16) != 0x8000)
            {
                c.eip = next;
                continue;
            }
        }
        if (next == 0x8000009f && device == 0x214f90 && c.rd32(c.r[4] + 4) == device + 0x1dbc &&
            !c.rd32(c.r[4] + 16) && !c.rd32(c.r[4] + 20))
        {
            c.eip = c.pop32();
            c.r[4] += 20;
            c.r[0] = 0;
            if (!c.rd32(device + 0x1dc0) && !(graphics && graphics->is_photo_active())) threads.wait(c, device + 0x1dbc);
            if (!saw_vblank_wait)
            {
                log << "Xbox D3D waited for the " << (pal ? "PAL" : "NTSC") << " vertical blank.\n" << std::flush;
                saw_vblank_wait = true;
            }
            continue;
        }
        if (next == 0x80000080) // KeQuerySystemTime
        {
#ifdef _WIN32
            FILETIME now;
            GetSystemTimePreciseAsFileTime(&now);
            c.wr64(c.rd32(c.r[4] + 4), (uint64_t(now.dwHighDateTime) << 32) | now.dwLowDateTime);
#else
            c.wr64(c.rd32(c.r[4] + 4), posix_filetime_now());
#endif
            c.eip = c.pop32();
            c.r[4] += 4;
            continue;
        }
        if (next == 0x8000007e || next == 0x8000007f) // KeQueryPerformanceCounter / Frequency
        {
            constexpr uint64_t acpi_hz = 3375000;
            auto value = acpi_hz;
            if (next == 0x8000007e)
            {
                const auto ns = xbox_elapsed_ns();
                value = ns / 1000000000 * acpi_hz + ns % 1000000000 * acpi_hz / 1000000000;
            }
            c.r[0] = uint32_t(value);
            c.r[2] = uint32_t(value >> 32);
            c.eip = c.pop32();
            continue;
        }
        if (next == 0x800000fd || next == 0x800000fc) // PhyInitialize / PhyGetLinkState
        {
            if (next == 0x800000fd)
            {
                if (c.rd32(c.r[4] + 8)) c.stop(c.eip, "Xbox PHY initialization parameter");
                phy_state = ethernet.link_state();
                c.r[0] = 0;
            }
            else
            {
                if (c.rd8(c.r[4] + 4)) phy_state = ethernet.link_state();
                c.r[0] = phy_state;
            }
            c.eip = c.pop32();
            c.r[4] += next == 0x800000fd ? 8 : 4;
            continue;
        }
        if (next == 0x80000081 || next == 0x800000a0 || next == 0x800000a1)
        {
            const auto old = c.rd8(c.fs_base + 0x24);
            const auto level = next == 0x80000081 ? uint8_t(2) : uint8_t(c.r[1]);
            const bool raising = next != 0x800000a1;
            if (level > 31 || (raising ? level < old : level > old))
                c.stop(c.eip, "Invalid Xbox IRQL transition");
            c.wr8(c.fs_base + 0x24, level);
            if (raising) c.r[0] = old;
            c.eip = c.pop32();
            continue;
        }
        if (next == 0x80000147 || next == 0x80000148) // XeLoadSection / XeUnloadSection
        {
            const auto header = c.rd32(c.r[4] + 4);
            c.r[0] = map_section(header, next == 0x80000147);
            if (!c.r[0] && next == 0x80000147)
            {
                const uint32_t start = c.rd32(header + 4), length = c.rd32(header + 8);
                const uint32_t table = c.rd32(0x0045b6a8u);
                if (table >= start && table < start + length)
                {
                    if (greek_language)
                        sgt::greek::install_messages(c, virtual_memory, log);
                    if (input && input->qol)
                        input->qol->sync_online_upgrade_parts_messages(c, virtual_memory, console_language, log);
                }
                if (trace_title)
                    log << "Loaded Xbox section " << reinterpret_cast<const char*>(c.host(c.rd32(header + 20))) << ".\n" << std::flush;
            }
            c.eip = c.pop32();
            c.r[4] += 4;
            continue;
        }
        if (next == 0x8000000f || next == 0x80000011 || next == 0x80000017 || next == 0x800000b4)
        {
            const auto arg = c.rd32(c.r[4] + 4);
            if (next == 0x8000000f) c.r[0] = virtual_memory.allocate_pool(c, arg);
            else if (next == 0x80000011)
            {
                audio.release_pool(c, arg, virtual_memory.pool_size(c, arg), log);
                virtual_memory.free_pool(c, arg);
            }
            else if (next == 0x80000017) c.r[0] = virtual_memory.pool_size(c, arg);
            else c.r[0] = virtual_memory.contiguous_size(c, arg);
            c.eip = c.pop32();
            c.r[4] += next == 0x8000000f ? 8 : 4;
            continue;
        }
        if (next == 0x800000a9 || next == 0x800000aa) // MmCreateKernelStack / MmDeleteKernelStack
        {
            const auto first = c.rd32(c.r[4] + 4), second = c.rd32(c.r[4] + 8);
            if (next == 0x800000a9)
            {
                if (second) c.stop(c.eip, "Xbox debugger kernel stack");
                c.r[0] = virtual_memory.create_kernel_stack(c, first);
            }
            else virtual_memory.delete_kernel_stack(c, first, second);
            c.eip = c.pop32();
            c.r[4] += 8;
            continue;
        }
        if (next == 0x800000af) // MmLockUnlockBufferPages
        {
            const auto sp = c.r[4];
            virtual_memory.lock_pages(c, c.rd32(sp + 4), c.rd32(sp + 8), c.rd8(sp + 12) != 0);
            c.eip = c.pop32();
            c.r[4] += 12;
            continue;
        }
        if (next == 0x80000001 || next == 0x80000004) // AvGet/SetSavedDataAddress
        {
            if (next == 0x80000001) c.r[0] = av_saved_address;
            else av_saved_address = c.rd32(c.r[4] + 4);
            c.eip = c.pop32();
            if (next == 0x80000004) c.r[4] += 4;
            continue;
        }
        if (next == 0x80000002 && graphics) // AvSendTVEncoderOption
        {
            const auto sp = c.r[4], option = c.rd32(sp + 8), value = c.rd32(sp + 12);
            const auto result = c.rd32(sp + 16);
            if (option == 6 && result)
                c.wr32(result, video_region | 0x400000 | video_flags | 4); // Component AV pack with 60 Hz support.
            else if (option == 9 && value <= 1 && !result)
                graphics->blank_scanout(value != 0);
            else if (option == 15 && result && !value)
                c.wr32(result, field_parity);
            else
                throw std::runtime_error(std::format("Xbox TV encoder option {} with value {} has no native implementation yet at 0x{:08x}", option, value, c.rd32(sp)));
            c.eip = c.pop32();
            c.r[4] += 16;
            continue;
        }
        if (next == 0x80000003 && graphics) // AvSetDisplayMode
        {
            const auto sp = c.r[4], mode = c.rd32(sp + 12);
            if (c.rd32(sp + 8)) c.stop(c.eip, "Xbox multistep display setup");
            graphics->set_display_mode(mode, c.rd32(sp + 16), c.rd32(sp + 20), c.rd32(sp + 24));
            vblank_period = 166667;
            const auto now_vblank = uint64_t(dispatch_time / vblank_period) + 1;
            vblank_count = (std::max)(vblank_count, now_vblank);
            next_vblank = int64_t(now_vblank) * vblank_period;
            last_flip_vblank = vblank_count;
            log << "Xbox selected " << (pal ? "PAL60" : japan ? "NTSC-J" : "NTSC-M") << " scanout mode 0x"
                << std::hex << mode << std::dec << ".\n" << std::flush;
            c.r[0] = 0;
            c.eip = c.pop32();
            c.r[4] += 24;
            continue;
        }
        if (next == 0x800000a6 || next == 0x800000ab || next == 0x800000ad)
        {
            if (next == 0x800000a6) c.r[0] = virtual_memory.allocate_contiguous(c);
            else if (next == 0x800000ab) virtual_memory.free_contiguous(c, c.rd32(c.r[4] + 4));
            else c.r[0] = virtual_memory.physical_address(c, c.rd32(c.r[4] + 4));
            c.eip = c.pop32();
            c.r[4] += next == 0x800000a6 ? 20 : 4;
            continue;
        }
        if (next == 0x800000b8 || next == 0x800000c7) // NtAllocateVirtualMemory / NtFreeVirtualMemory
        {
            c.r[0] = next == 0x800000b8 ? virtual_memory.allocate(c) : virtual_memory.free_region(c);
            c.eip = c.pop32();
            c.r[4] += next == 0x800000b8 ? 20 : 12;
            continue;
        }
        if (next == 0x80000097) // KeStallExecutionProcessor, microseconds
        {
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(c.rd32(c.r[4] + 4));
#ifdef _WIN32
            while (std::chrono::steady_clock::now() < until) YieldProcessor();
#else
            while (std::chrono::steady_clock::now() < until) _mm_pause();
#endif
            c.eip = c.pop32();
            c.r[4] += 4;
            continue;
        }
        if (next == 0x8000002c) // HalGetInterruptVector
        {
            const auto irq = c.rd32(c.r[4] + 4), irql = c.rd32(c.r[4] + 8);
            c.r[0] = irq <= 27 ? 0x30 + irq : 0;
            if (c.r[0] && irql) c.wr8(irql, static_cast<uint8_t>(27 - irq));
            c.eip = c.pop32();
            c.r[4] += 8;
            continue;
        }
        if (next == 0x80000062 || next == 0x80000064) // KeConnectInterrupt / KeDisconnectInterrupt
        {
            const auto object = c.rd32(c.r[4] + 4);
            if (c.rd32(object + 8) != 4) c.stop(c.eip, "Xbox interrupt source other than Ethernet");
            if (next == 0x80000062)
            {
                c.r[0] = !ethernet_interrupt;
                if (c.r[0])
                {
                    ethernet_interrupt = object;
                    c.wr8(object + 16, 1);
                    log << "Xbox Ethernet connected its IRQ 4 handler.\n";
                }
            }
            else if (ethernet_interrupt == object)
            {
                c.wr8(object + 16, 0);
                ethernet_interrupt = 0;
            }
            c.eip = c.pop32();
            c.r[4] += 4;
            continue;
        }
        if (next == 0x8000006d) // KeInitializeInterrupt
        {
            const auto sp = c.r[4], object = c.rd32(sp + 4);
            c.wr32(object, c.rd32(sp + 8));
            c.wr32(object + 4, c.rd32(sp + 12));
            c.wr32(object + 8, c.rd32(sp + 16) - 0x30);
            c.wr32(object + 12, c.rd8(sp + 20));
            c.wr8(object + 16, 0);
            c.wr8(object + 17, c.rd8(sp + 28));
            c.wr16(object + 18, c.rd16(sp + 24));
            c.wr32(object + 20, 0);
            c.eip = c.pop32();
            c.r[4] += 28;
            continue;
        }
        if (next == 0x8000002f) // HalRegisterShutdownNotification
        {
            const auto registration = c.rd32(c.r[4] + 4);
            const bool insert = c.rd8(c.r[4] + 8) != 0;
            const auto node = registration + 8;
            const auto priority = static_cast<int32_t>(c.rd32(registration + 4));
            auto pos = c.rd32(shutdown_list);
            while (pos != shutdown_list && pos != node &&
                   (!insert || priority <= static_cast<int32_t>(c.rd32(pos - 4))))
                pos = c.rd32(pos);
            if (insert && pos != node)
            {
                const auto prev = c.rd32(pos + 4);
                c.wr32(node, pos);
                c.wr32(node + 4, prev);
                c.wr32(prev, node);
                c.wr32(pos + 4, node);
            }
            else if (!insert && pos == node)
            {
                const auto prev = c.rd32(node + 4), following = c.rd32(node);
                c.wr32(prev, following);
                c.wr32(following + 4, prev);
            }
            c.eip = c.pop32();
            c.r[4] += 8;
            continue;
        }
        if (next == 0x80000018) // ExQueryNonVolatileSetting
        {
            const auto index = c.rd32(c.r[4] + 4);
            // XAPI consumes both individual settings and the checksummed user section.
            uint32_t value = 0;
            uint32_t size = sizeof(value), type = REG_DWORD;
            uint8_t eth_digest[32]{};
            std::array<uint32_t, 24> user_settings{}; // EEPROM user section, offsets 0x60..0xbf.
            const void* setting = &value;
            switch (index)
            {
            case 0xff: // XC_MAX_OS, including the one's-complement section checksum.
            {
                user_settings[2] = user_settings[3] = 0x435455; // UTC, zero bias.
                user_settings[12] = xbox_console_language;
                user_settings[13] = widescreen ? 0x10000 : 0;
                uint64_t sum = 0;
                for (auto setting_word : user_settings) sum += setting_word;
                user_settings[0] = ~uint32_t(sum + (sum >> 32));
                type = REG_BINARY;
                size = sizeof(user_settings);
                setting = user_settings.data();
                break;
            }
            case 0x101: // Factory Ethernet address of this virtual console
            {
                const std::vector<uint8_t> hdd_key_bytes(c.host(kernel_data + 112), c.host(kernel_data + 128));
                const std::string hex = sha256(hdd_key_bytes);
                for (unsigned i = 0; i < 6; ++i)
                    eth_digest[i] = static_cast<uint8_t>(std::stoul(hex.substr(i * 2, 2), nullptr, 16));
                eth_digest[0] = (eth_digest[0] & 0xfc) | 2; // locally administered unicast
                setting = eth_digest;
                size = 6;
                type = REG_BINARY;
                break;
            }
            case 0x07: value = xbox_console_language; break; // XC_LANGUAGE
            case 0x08: value = video_flags; break;
            case 0x09: break;               // stereo
            case 0x104: value = pal ? 4 : japan ? 2 : 1; break; // XC_FACTORY_GAME_REGION
            case 0x103: value = video_region; break;    // XC_FACTORY_AV_REGION
            case 0x0a: case 0x11: break;
            default:
                throw std::runtime_error(std::format("Xbox nonvolatile setting 0x{:x} has no native implementation yet", index));
            }
            const auto length = c.rd32(c.r[4] + 16), actual = c.rd32(c.r[4] + 20);
            if (actual) c.wr32(actual, size);
            if (length < size)
                c.r[0] = 0xc0000023; // STATUS_BUFFER_TOO_SMALL
            else
            {
                c.wr32(c.rd32(c.r[4] + 8), type);
                // XC_MISC: default PC profile, idle shutdown disabled and DST enabled.
                std::memset(c.host(c.rd32(c.r[4] + 12)), 0, length);
                std::memcpy(c.host(c.rd32(c.r[4] + 12)), setting, size);
                if (trace_title && !reported_language && (index == 0x07 || index == 0xff))
                {
                    log << "Xbox console language returned to game: " << console_language << '\n' << std::flush;
                    reported_language = true;
                }
                c.r[0] = 0;
            }
            c.eip = c.pop32();
            c.r[4] += 20;
            continue;
        }
        if (next == 0x80000138) // RtlUnwind
        {
            unwind_frame(c, unwinds);
            continue;
        }
        if (next == 0x80000131) // RtlTimeToTimeFields
        {
            std::array<int16_t, 8> fields{};
#ifdef _WIN32
            using Convert = void (NTAPI*)(const LARGE_INTEGER*, int16_t*);
            static auto convert = reinterpret_cast<Convert>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlTimeToTimeFields"));
            if (!convert) throw std::runtime_error("Windows RtlTimeToTimeFields unavailable");
            LARGE_INTEGER time{};
            time.QuadPart = c.rd64(c.rd32(c.r[4] + 4));
            convert(&time, fields.data());
#else
            posix_time_to_time_fields(c.rd64(c.rd32(c.r[4] + 4)), fields.data());
#endif
            std::memcpy(c.host(c.rd32(c.r[4] + 8)), fields.data(), sizeof(fields));
            c.eip = c.pop32();
            c.r[4] += 8;
            continue;
        }
        if (next == 0x8000012d) // RtlNtStatusToDosError
        {
#ifdef _WIN32
            using Convert = ULONG (WINAPI*)(LONG);
            static auto convert = reinterpret_cast<Convert>(
                GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
            if (!convert) throw std::runtime_error("Windows NT status conversion unavailable");
            c.r[0] = convert(static_cast<LONG>(c.rd32(c.r[4] + 4)));
#else
            c.r[0] = posix_ntstatus_to_dos_error(c.rd32(c.r[4] + 4));
#endif
            c.eip = c.pop32();
            c.r[4] += 4;
            continue;
        }
        if (next == 0x8000006b) // KeInitializeDpc
        {
            const auto dpc = c.rd32(c.r[4] + 4);
            c.wr16(dpc, 0x13);
            c.wr8(dpc + 2, 0);
            c.wr32(dpc + 12, c.rd32(c.r[4] + 8));
            c.wr32(dpc + 16, c.rd32(c.r[4] + 12));
            c.eip = c.pop32();
            c.r[4] += 12;
            continue;
        }
        if (next == 0x80000077) // KeInsertQueueDpc
        {
            const auto sp = c.r[4];
            c.r[0] = queue_dpc(c.rd32(sp + 4), c.rd32(sp + 8), c.rd32(sp + 12));
            c.eip = c.pop32();
            c.r[4] += 12;
            continue;
        }
        if (next == 0x80000071) // KeInitializeTimerEx
        {
            const auto timer = c.rd32(c.r[4] + 4), type = c.rd32(c.r[4] + 8);
            if (type > 1) c.stop(c.eip, "Invalid Xbox timer type");
            c.wr8(timer, static_cast<uint8_t>(8 + type));
            c.wr8(timer + 2, 10);
            c.wr8(timer + 3, 0);
            c.wr32(timer + 4, 0);
            c.wr32(timer + 8, timer + 8);
            c.wr32(timer + 12, timer + 8);
            c.wr64(timer + 16, 0);
            c.wr64(timer + 24, 0);
            c.wr32(timer + 36, 0);
            c.eip = c.pop32();
            c.r[4] += 8;
            continue;
        }
        if (next == 0x80000095 || next == 0x80000096 || next == 0x80000061) // KeSetTimer[Ex] / KeCancelTimer
        {
            const auto timer = c.rd32(c.r[4] + 4);
            const auto existing = std::find_if(timers.begin(), timers.end(),
                [timer](const auto& item) { return item.second == timer; });
            c.r[0] = existing != timers.end();
            if (existing != timers.end()) timers.erase(existing);
            const bool extended = next == 0x80000096, setting = next != 0x80000061;
            if (setting)
            {
                const auto due = static_cast<int64_t>(c.rd64(c.r[4] + 8));
                const auto expires = xbox_deadline_100ns(due);
                if (check_options && timer == 0xa10538 && ++voice_timer_arms <= 3)
                    log << "Voice-mask timer armed for " << due << " at uptime deadline " << expires << ".\n" << std::flush;
                c.wr64(timer + 16, expires);
                const auto period = extended ? c.rd32(c.r[4] + 16) : 0u;
                if (static_cast<int32_t>(period) < 0) c.stop(c.eip, "Negative Xbox timer period");
                c.wr32(timer + 32, c.rd32(c.r[4] + (extended ? 20 : 16)));
                c.wr32(timer + 36, period);
                c.wr8(timer + 1, due >= 0);
                c.wr32(timer + 4, 0);
                timers.emplace(expires, timer);
            }
            c.wr8(timer + 3, setting);
            c.eip = c.pop32();
            c.r[4] += extended ? 20 : setting ? 16 : 4;
            continue;
        }
        if (xbox_crypto_import(c, next & 0xffff)) continue;
        if (threads.dispatch(c, next, log)) continue;
        if (files.dispatch(c, next, threads, log)) continue;
        if (next == 0x800000bb) // NtClose
        {
            const auto handle = c.rd32(c.r[4] + 4);
            if (threads.close(c, handle) || files.close(handle))
            {
                c.r[0] = 0;
            }
            else if (!handle || handle == UINT32_MAX || threads.is_known_handle(handle) || files.is_known_handle(handle))
            {
                c.r[0] = 0xc0000008; // STATUS_INVALID_HANDLE for null, INVALID_HANDLE_VALUE, or closed handles.
            }
            else
            {
                const auto reason = std::format("NtClose on an unimplemented handle 0x{:08x}", handle);
                c.stop(c.eip, reason.c_str());
            }
            c.eip = c.pop32();
            c.r[4] += 4;
            continue;
        }
        if (next == 0x80000117) // RtlEqualString
        {
            const auto sp = c.r[4];
            auto a = xbox_string(c, c.rd32(sp + 4)), b = xbox_string(c, c.rd32(sp + 8));
            if (c.rd8(sp + 12))
            {
                a = path_key(std::move(a));
                b = path_key(std::move(b));
            }
            c.r[0] = a == b;
            c.eip = c.pop32();
            c.r[4] += 12;
            continue;
        }
        if (next == 0x80000121) // RtlInitAnsiString
        {
            const auto dest = c.rd32(c.r[4] + 4), source = c.rd32(c.r[4] + 8);
            size_t length = 0;
            if (source)
            {
                while (length < 65534 && c.rd8(source + static_cast<uint32_t>(length))) ++length;
            }
            c.wr16(dest, static_cast<uint16_t>(length));
            c.wr16(dest + 2, static_cast<uint16_t>(length + (source != 0)));
            c.wr32(dest + 4, source);
            c.eip = c.pop32();
            c.r[4] += 8;
            continue;
        }
        if (next == 0x80000123) // RtlInitializeCriticalSection
        {
            const auto section = c.rd32(c.r[4] + 4);
            c.wr32(section, 0x00040001); // synchronization event, four words
            c.wr32(section + 4, 0);
            c.wr32(section + 8, section + 8);
            c.wr32(section + 12, section + 8);
            c.wr32(section + 16, UINT32_MAX);
            c.wr32(section + 20, 0);
            c.wr32(section + 24, 0);
            c.eip = c.pop32();
            c.r[4] += 4;
            continue;
        }
        const auto ordinal = next & 0xffff;
        throw std::runtime_error(std::format(
            "Xbox kernel ordinal {} has no native implementation yet "
            "(guest block 0x{:08x}, return address 0x{:08x})",
            ordinal, c.eip, c.rd32(c.r[4])));
    }
}
