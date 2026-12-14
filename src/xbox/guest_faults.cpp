#include "xbox/guest_faults.h"
#include "xbox/memory.h"
#include "xbox/threads.h"
#include "render/xbox_graphics.h"
#include <algorithm>
#include <cstring>
#include <format>
#include <fstream>
#include <stdexcept>
#include <string>
#include <unordered_map>

#ifdef _WIN32
#include <dbghelp.h>
#else
#include <ctime>
#include <ucontext.h>
#include <unistd.h>
#endif

namespace xbox_runtime
{
namespace
{
#ifndef _WIN32
// Exact 32-bit x86 Windows CONTEXT and EXCEPTION_RECORD32 layouts for guest RtlUnwind.
struct WOW64_FLOATING_SAVE_AREA
{
    uint32_t ControlWord, StatusWord, TagWord, ErrorOffset, ErrorSelector, DataOffset, DataSelector;
    uint8_t RegisterArea[80];
    uint32_t Cr0NpxState;
};

struct WOW64_CONTEXT
{
    uint32_t ContextFlags;
    uint32_t Dr0, Dr1, Dr2, Dr3, Dr6, Dr7;
    WOW64_FLOATING_SAVE_AREA FloatSave;
    uint32_t SegGs, SegFs, SegEs, SegDs;
    uint32_t Edi, Esi, Ebx, Edx, Ecx, Eax;
    uint32_t Ebp, Eip, SegCs, EFlags, Esp, SegSs;
    uint8_t ExtendedRegisters[512];
};
static_assert(sizeof(WOW64_CONTEXT) == 716);
constexpr uint32_t WOW64_CONTEXT_CONTROL = 0x00010001u;
constexpr uint32_t WOW64_CONTEXT_INTEGER = 0x00010002u;

struct EXCEPTION_RECORD32
{
    uint32_t ExceptionCode;
    uint32_t ExceptionFlags;
    uint32_t ExceptionRecord;
    uint32_t ExceptionAddress;
    uint32_t NumberParameters;
    uint32_t ExceptionInformation[15];
};
static_assert(sizeof(EXCEPTION_RECORD32) == 80);
constexpr uint32_t EXCEPTION_UNWINDING = 0x2u;

struct PosixGuestTrapState
{
    uint8_t* mem = nullptr;
    XboxGraphics* graphics = nullptr;
    struct sigaction prev_segv{};
    bool installed = false;
};

PosixGuestTrapState g_posix_trap{};
thread_local ThreadFaultScope g_thread_fault{};

void posix_segv_handler(int sig, siginfo_t* info, void* uctx)
{
    const auto* uc = static_cast<const ucontext_t*>(uctx);
    const bool is_write = uc && ((uc->uc_mcontext.gregs[REG_ERR] & 2) != 0);
    const uintptr_t fault_addr = info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0;

    // 1. Check active guest write-barrier or swizzled-texture faults on any thread.
    uint8_t* mem = g_thread_fault.active && g_thread_fault.cpu ? g_thread_fault.cpu->mem : g_posix_trap.mem;
    if (mem && fault_addr >= reinterpret_cast<uintptr_t>(mem))
    {
        const uintptr_t offset = fault_addr - reinterpret_cast<uintptr_t>(mem);
        if (offset <= UINT32_MAX)
        {
            const uint32_t guest = static_cast<uint32_t>(offset);
            XboxGraphics* gfx = g_thread_fault.active && g_thread_fault.graphics ? g_thread_fault.graphics : g_posix_trap.graphics;
            if (gfx)
            {
                if (is_write && gfx->handle_write_fault(guest))
                    return;
                if (g_thread_fault.active && g_thread_fault.cpu &&
                    gfx->handle_swizzled_fault(*g_thread_fault.cpu, guest, g_thread_fault.log))
                    return;
            }
            if (g_thread_fault.active)
            {
                g_thread_fault.fault = {guest, is_write};
                g_thread_fault.active = false;
                siglongjmp(g_thread_fault.env, 1);
            }
        }
    }

    // 2. Chain to previous SIGSEGV handler (crash reporter or default).
    if (g_posix_trap.installed && g_posix_trap.prev_segv.sa_sigaction &&
        (g_posix_trap.prev_segv.sa_flags & SA_SIGINFO))
    {
        g_posix_trap.prev_segv.sa_sigaction(sig, info, uctx);
        return;
    }
    if (g_posix_trap.installed && g_posix_trap.prev_segv.sa_handler != SIG_DFL &&
        g_posix_trap.prev_segv.sa_handler != SIG_IGN)
    {
        g_posix_trap.prev_segv.sa_handler(sig);
        return;
    }
    signal(sig, SIG_DFL);
    raise(sig);
}
#else
struct WriteBarrierVehState
{
    uint8_t* mem = nullptr;
    XboxGraphics* graphics = nullptr;
};

WriteBarrierVehState g_veh_state{};

LONG WINAPI write_barrier_veh(EXCEPTION_POINTERS* exception)
{
    const auto& record = *exception->ExceptionRecord;
    if (record.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record.NumberParameters < 2 ||
        record.ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    const auto mem = reinterpret_cast<uintptr_t>(g_veh_state.mem);
    if (!mem || !g_veh_state.graphics) return EXCEPTION_CONTINUE_SEARCH;
    const auto address = record.ExceptionInformation[1] - mem;
    if (address > UINT32_MAX) return EXCEPTION_CONTINUE_SEARCH;
    if (g_veh_state.graphics->handle_write_fault(static_cast<uint32_t>(address)))
        return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif
}

void CpuSampler::start(const Cpu* cpu, const char* output_path)
{
#ifdef _WIN32
    const char* grid_path = SDL_getenv("SGT_SAMPLE_GRID_CPU");
    const bool grid = grid_path && *grid_path;
    if (grid) output_path = grid_path;
    if (!output_path || !*output_path) return;
    thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, GetCurrentThreadId());
    if (!thread) return;
    std::string out_file(output_path);
    worker = std::thread([this, cpu, grid, out_file = std::move(out_file)] {
        // Skip 4s grid + 10s submission diagnostic window -> sample 10s of clean steady-state race.
        for (int i = 0; !grid && i < 150 && !stop.load(std::memory_order_relaxed); ++i) Sleep(100);
        if (stop.load(std::memory_order_relaxed)) return;
        std::vector<std::pair<uint64_t, uint32_t>> samples;
        samples.reserve(16384);
        using TimePeriodFn = UINT (WINAPI*)(UINT);
        const HMODULE winmm = LoadLibraryA("winmm.dll");
        const auto begin_period = winmm ? reinterpret_cast<TimePeriodFn>(GetProcAddress(winmm, "timeBeginPeriod")) : nullptr;
        const auto end_period = winmm ? reinterpret_cast<TimePeriodFn>(GetProcAddress(winmm, "timeEndPeriod")) : nullptr;
        if (begin_period) begin_period(1);
        uint32_t total = 0, idle = 0;
        const auto end_tick = GetTickCount64() + (grid ? 4000 : 10000);
        while (GetTickCount64() < end_tick && !stop.load(std::memory_order_relaxed))
        {
            Sleep(1);
            if (SuspendThread(thread) == DWORD(-1)) continue;
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL;
            const bool ok = GetThreadContext(thread, &ctx) != FALSE;
            const uint32_t eip = cpu->eip;
            ResumeThread(thread);
            if (!ok) continue;
            ++total;
            // A grid sample includes interpolation replay executed during Xbox waits.
            if (!grid && eip == XboxThreads::idle_pc) { ++idle; continue; }
            samples.emplace_back(ctx.Rip, eip);
        }
        if (end_period) end_period(1);
        if (winmm) FreeLibrary(winmm);
        const HANDLE proc = GetCurrentProcess();
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        SymInitialize(proc, nullptr, TRUE);
        std::unordered_map<uint64_t, uint32_t> self_rip;
        std::unordered_map<uint32_t, uint32_t> guest_pc;
        std::unordered_map<uint32_t, uint32_t> guest_page;
        for (const auto& [rip, eip] : samples)
        {
            ++self_rip[rip];
            ++guest_pc[eip];
            ++guest_page[eip & ~0xfffu];
        }
        auto resolve = [&](uint64_t addr) -> std::string {
            alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256]{};
            auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
            sym->SizeOfStruct = sizeof(SYMBOL_INFO);
            sym->MaxNameLen = 255;
            DWORD64 disp = 0;
            HMODULE mod = nullptr;
            char modname[MAX_PATH] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(addr), &mod))
            {
                GetModuleFileNameA(mod, modname, MAX_PATH);
                const char* slash = strrchr(modname, '\\');
                if (slash) memmove(modname, slash + 1, strlen(slash + 1) + 1);
            }
            if (SymFromAddr(proc, addr, &disp, sym))
                return std::string(modname) + "!" + sym->Name;
            return std::format("{}!0x{:x}", modname, addr);
        };
        auto aggregate = [&](const std::unordered_map<uint64_t, uint32_t>& raw) {
            std::unordered_map<std::string, uint32_t> by_name;
            for (const auto& [addr, cnt] : raw) by_name[resolve(addr)] += cnt;
            std::vector<std::pair<uint32_t, std::string>> sorted;
            for (auto& [name, cnt] : by_name) sorted.emplace_back(cnt, name);
            std::sort(sorted.rbegin(), sorted.rend());
            return sorted;
        };
        const uint32_t active = total > idle ? total - idle : 1;
        std::ofstream f(out_file);
        f << "Total samples: " << total << " (active: " << active << ", idle: " << idle << ")\n\n";
        f << "=== TOP 60 SELF HOST FUNCTIONS ===\n";
        auto self_sorted = aggregate(self_rip);
        for (size_t i = 0; i < std::min<size_t>(60, self_sorted.size()); ++i)
            f << std::format("{:6.2f}% ({:5d}) {}\n", 100.0 * self_sorted[i].first / active, self_sorted[i].first, self_sorted[i].second);
        f << "\n=== TOP 40 GUEST PAGES (by c.eip) ===\n";
        std::vector<std::pair<uint32_t, uint32_t>> pg;
        for (auto& [p, cnt] : guest_page) pg.emplace_back(cnt, p);
        std::sort(pg.rbegin(), pg.rend());
        for (size_t i = 0; i < std::min<size_t>(40, pg.size()); ++i)
            f << std::format("{:6.2f}% ({:5d}) page 0x{:08x}\n", 100.0 * pg[i].first / active, pg[i].first, pg[i].second);
        f << "\n=== TOP 40 GUEST PCs (by c.eip) ===\n";
        std::vector<std::pair<uint32_t, uint32_t>> pc;
        for (auto& [p, cnt] : guest_pc) pc.emplace_back(cnt, p);
        std::sort(pc.rbegin(), pc.rend());
        for (size_t i = 0; i < std::min<size_t>(40, pc.size()); ++i)
            f << std::format("{:6.2f}% ({:5d}) pc 0x{:08x}\n", 100.0 * pc[i].first / active, pc[i].first, pc[i].second);
        f.flush();
    });
#else
    (void)cpu;
    (void)output_path;
#endif
}

CpuSampler::~CpuSampler()
{
#ifdef _WIN32
    stop.store(true, std::memory_order_relaxed);
    if (worker.joinable()) worker.join();
    if (thread) CloseHandle(thread);
#endif
}

void unwind_frame(Cpu& c, ThreadUnwinds& active)
{
    if (c.eip == unwind_return)
    {
        auto it = active.find(c.fs_base);
        if (it == active.end() || c.r[0] != 1) c.stop(c.eip, "Xbox collided or invalid unwind disposition");
        c = it->second.caller;
        c.wr32(c.fs_base, c.rd32(it->second.registration));
        active.erase(it);
    }
    const auto sp = c.r[4], target = c.rd32(sp + 4), ip = c.rd32(sp + 8);
    const auto head = c.rd32(c.fs_base), bottom = c.rd32(c.fs_base + 8), top = c.rd32(c.fs_base + 4);
    if (!ip || target < bottom || uint64_t(target) + 8 > top || (target & 3))
        c.stop(c.eip, "Xbox unwind target outside thread stack");
    if (head == target)
    {
        c.r[0] = c.rd32(sp + 16);
        c.r[4] += 20;
        c.eip = ip;
        return;
    }
    if (head < bottom || head >= target || (head & 3) || c.rd32(head) <= head || c.rd32(head) > target ||
        active.contains(c.fs_base) || sp < bottom + sizeof(WOW64_CONTEXT) + 128)
        c.stop(c.eip, "Xbox invalid or nested unwind frame");
    if (c.rd32(sp + 12)) c.stop(c.eip, "Xbox unwind with a supplied exception record");
    active.emplace(c.fs_base, UnwindFrame{c, head});
    const auto context = (sp - uint32_t(sizeof(WOW64_CONTEXT))) & ~15u;
    WOW64_CONTEXT registers{};
    registers.ContextFlags = WOW64_CONTEXT_CONTROL | WOW64_CONTEXT_INTEGER;
    registers.Eax = c.rd32(sp + 16); registers.Ecx = c.r[1]; registers.Edx = c.r[2];
    registers.Ebx = c.r[3]; registers.Esp = sp + 20; registers.Ebp = c.r[5];
    registers.Esi = c.r[6]; registers.Edi = c.r[7]; registers.Eip = ip;
    registers.EFlags = c.get_eflags();
    std::memcpy(c.host(context), &registers, sizeof(registers));
    const auto record = context - sizeof(EXCEPTION_RECORD32);
    EXCEPTION_RECORD32 exception{};
    exception.ExceptionCode = 0xc0000027; // STATUS_UNWIND
    exception.ExceptionFlags = EXCEPTION_UNWINDING;
    exception.ExceptionAddress = c.rd32(sp);
    std::memcpy(c.host(uint32_t(record)), &exception, sizeof(exception));
    c.r[4] = uint32_t(record) - 4;
    c.wr32(c.r[4], head);
    c.push32(c.r[4]);
    c.push32(context);
    c.push32(head);
    c.push32(uint32_t(record));
    c.push32(unwind_return);
    c.eip = c.rd32(head + 4);
}

#ifdef _WIN32
int guest_memory_fault(EXCEPTION_POINTERS* exception, Cpu& cpu, GuestFault& fault,
                       XboxGraphics* graphics, std::ostream* log)
{
    const auto& record = *exception->ExceptionRecord;
    if (record.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record.NumberParameters < 2 ||
        record.ExceptionInformation[0] > 1)
        return EXCEPTION_CONTINUE_SEARCH;
    const auto address = record.ExceptionInformation[1] - reinterpret_cast<uintptr_t>(cpu.mem);
    if (address > UINT32_MAX) return EXCEPTION_CONTINUE_SEARCH;
    const auto guest = static_cast<uint32_t>(address);
    if (graphics)
    {
        if (record.ExceptionInformation[0] == 1 && graphics->handle_write_fault(guest))
            return EXCEPTION_CONTINUE_EXECUTION;
        if (graphics->handle_swizzled_fault(cpu, guest, log))
            return EXCEPTION_CONTINUE_EXECUTION;
    }
    fault = {guest, record.ExceptionInformation[0] == 1};
    return EXCEPTION_EXECUTE_HANDLER;
}
#else
uint64_t posix_filetime_now()
{
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return 116444736000000000ull + uint64_t(ts.tv_sec) * 10000000ull + uint64_t(ts.tv_nsec) / 100ull;
}

uint32_t posix_ntstatus_to_dos_error(uint32_t status)
{
    switch (status)
    {
    case 0x00000000u: return 0;
    case 0xc0000008u: return 6;
    case 0xc000000du: return 87;
    case 0xc000000fu: return 2;
    case 0xc0000011u: return 38;
    case 0xc0000017u: return 8;
    case 0xc0000022u: return 5;
    case 0xc0000034u: return 2;
    case 0xc0000035u: return 183;
    case 0xc000003au: return 3;
    case 0xc00000a2u: return 19;
    case 0xc00000bau: return 5;
    case 0xc0000103u: return 267;
    case 0x80000006u: return 18;
    default: return 31;
    }
}

void posix_time_to_time_fields(uint64_t filetime, int16_t fields[8])
{
    constexpr uint64_t epoch_bias = 116444736000000000ull;
    const uint64_t unix_100ns = filetime > epoch_bias ? (filetime - epoch_bias) : 0;
    const time_t sec = static_cast<time_t>(unix_100ns / 10000000ull);
    const int16_t ms = static_cast<int16_t>((unix_100ns % 10000000ull) / 10000ull);
    struct tm t{};
    gmtime_r(&sec, &t);
    fields[0] = static_cast<int16_t>(t.tm_year + 1900);
    fields[1] = static_cast<int16_t>(t.tm_mon + 1);
    fields[2] = static_cast<int16_t>(t.tm_mday);
    fields[3] = static_cast<int16_t>(t.tm_hour);
    fields[4] = static_cast<int16_t>(t.tm_min);
    fields[5] = static_cast<int16_t>(t.tm_sec);
    fields[6] = ms;
    fields[7] = static_cast<int16_t>(t.tm_wday);
}

ThreadFaultScope& thread_fault_scope()
{
    return g_thread_fault;
}

XboxGraphics* posix_active_graphics()
{
    return g_posix_trap.graphics;
}
#endif

[[noreturn]] void report_guest_fault(const std::vector<PageFunction>& pages, Cpu& cpu, const GuestFault& fault)
{
    if (!fault.write && fault.address == 0xfe820010)
        cpu.stop(cpu.eip, "Xbox MCPX audio command FIFO submission (register 0xfe820010)");
    auto diagnostic = std::format("Unmapped Xbox memory {} at 0x{:08x} in guest block 0x{:08x}",
                                  fault.write ? "write" : "read", fault.address, cpu.eip);
#ifdef _WIN32
    const auto sp = cpu.r[4];
    MEMORY_BASIC_INFORMATION region{};
    if (VirtualQuery(cpu.host(sp), &region, sizeof(region)) && region.State == MEM_COMMIT &&
        region.Protect == PAGE_READWRITE)
    {
        const auto end = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
        unsigned found = 0;
        for (unsigned i = 0; i < 256 && found < 8 && uintptr_t(cpu.host(sp)) + i + 4 <= end; i += 4)
        {
            const auto ret = cpu.rd32(sp + i);
            const auto code_page = (ret - code_base) >> 12;
            if (code_page >= pages.size() || !pages[code_page]) continue;
            diagnostic += std::format(" [esp+0x{:x}]=0x{:08x}", i, ret);
            ++found;
        }
    }
#else
    (void)pages;
#endif
    throw std::runtime_error(diagnostic);
}

GuestMemoryHookGuard::GuestMemoryHookGuard(XboxGraphics* graphics, std::ostream* log, uint8_t* mem)
    : context_{graphics, log}
{
#ifdef _WIN32
    if (graphics)
    {
        g_veh_state = {mem, graphics};
        veh_ = AddVectoredExceptionHandler(1, write_barrier_veh);
    }
#else
    g_posix_trap.mem = mem;
    g_posix_trap.graphics = graphics;
    struct sigaction sa{};
    sa.sa_sigaction = posix_segv_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO;
    if (sigaction(SIGSEGV, &sa, &g_posix_trap.prev_segv) == 0)
        g_posix_trap.installed = true;
#endif
    if (graphics)
    {
        xbox_set_guest_memory_hooks(
            &context_,
            [](void* p, Cpu& cpu, uint32_t addr, uint32_t bytes, bool write)
            {
                auto* h = static_cast<HookContext*>(p);
                h->graphics->prepare_guest_memory(cpu, addr, bytes, write, h->log);
            },
            [](void* p, uint32_t addr, uint32_t bytes)
            {
                auto* h = static_cast<HookContext*>(p);
                h->graphics->discard_guest_memory(addr, bytes);
            });
    }
}

GuestMemoryHookGuard::~GuestMemoryHookGuard()
{
    xbox_set_guest_memory_hooks(nullptr, nullptr, nullptr);
#ifdef _WIN32
    if (veh_) RemoveVectoredExceptionHandler(veh_);
    g_veh_state = {};
#else
    if (g_posix_trap.installed)
    {
        sigaction(SIGSEGV, &g_posix_trap.prev_segv, nullptr);
        g_posix_trap.installed = false;
    }
    g_posix_trap.mem = nullptr;
    g_posix_trap.graphics = nullptr;
#endif
}
}
