#include "app/crash_report.h"
#include "app_version.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <d3d12.h>
#include <dbghelp.h>
#include <dxgi1_4.h>
#include <objbase.h>
#include <shellapi.h>
#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <eh.h>
#include <exception>
#include <fstream>
#include <string>
#include <vector>

// Writes timestamped crash reports (.txt) and Windows minidumps (.dmp) into
// crashdumps/ beside the executable and echoes the saved path to stderr:
// what failed, the source line, and every call (inlined ones included) with its stack use.
namespace sgt::host
{
thread_local void* last_throw_frames[62];
thread_local unsigned last_throw_count = 0;
thread_local bool inspecting_exception = false;

struct CrashFrame
{
    DWORD64 address = 0;
    DWORD64 stack = 0; // Stack pointer of this frame; 0 when unknown.
    bool return_address = true;
};

bool crash_symbols()
{
    static const bool ready = []
    {
        SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS |
                      SYMOPT_EXACT_SYMBOLS | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
        return SymInitialize(GetCurrentProcess(), nullptr, TRUE) != FALSE;
    }();
    return ready;
}

const char* exception_name(DWORD code)
{
    switch (code)
    {
    case 0xE0000001:
        return "application diagnostic (synthetic context)";
    case EXCEPTION_ACCESS_VIOLATION:
        return "access violation (bad pointer)";
    case EXCEPTION_STACK_OVERFLOW:
        return "stack overflow (local variables or recursion used up the thread stack)";
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
        return "integer divide by zero";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
        return "array bounds exceeded";
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        return "illegal instruction";
    case EXCEPTION_PRIV_INSTRUCTION:
        return "privileged instruction";
    case EXCEPTION_IN_PAGE_ERROR:
        return "in-page error (file or memory mapping could not be read)";
    case EXCEPTION_DATATYPE_MISALIGNMENT:
        return "misaligned data access";
    case EXCEPTION_BREAKPOINT:
        return "breakpoint";
    case 0xC0000409:
        return "fast fail (security check, buffer overrun or abort)";
    case 0xC0000374:
        return "heap corruption";
    case 0xE06D7363:
        return "unhandled C++ exception";
    default:
        return "unknown exception";
    }
}

std::string source_excerpt(const char* file, DWORD line)
{
    std::ifstream in(file);
    if (!in)
        return {};
    std::string text, row;
    for (DWORD number = 1; std::getline(in, row) && number <= line + 2; ++number)
        if (number + 2 >= line)
            text += (number == line ? "    >> " : "       ") + std::to_string(number) + "  " + row +
                    "\n";
    return text;
}

// One line per function, inlined callees first; the first game source line also gets an excerpt.
std::string describe_frames(const std::vector<CrashFrame>& frames)
{
    const HANDLE process = GetCurrentProcess();
    const bool symbols = crash_symbols();
    std::string text = symbols ? "" : "Symbols unavailable; retain the matching EXE and PDB.\n";
    bool excerpt = false;
    alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + 512];
    auto* symbol = reinterpret_cast<SYMBOL_INFO*>(storage);
    for (std::size_t i = 0; i < frames.size(); ++i)
    {
        // Callers' frames hold return addresses, which can belong to the next source line.
        const DWORD64 address = frames[i].address - (frames[i].return_address ? 1 : 0);
        std::size_t repeats = 1;
        while (i + repeats < frames.size() && frames[i + repeats].address == frames[i].address)
            ++repeats;
        const auto last = i + repeats - 1;
        std::string usage;
        if (frames[i].stack && last + 1 < frames.size() && frames[last + 1].stack > frames[i].stack)
        {
            const auto bytes = frames[last + 1].stack - frames[i].stack;
            usage = bytes >= 1024 ? "  [stack " + std::to_string(bytes / 1024) + " KB]"
                                  : "  [stack " + std::to_string(bytes) + " B]";
        }
        if (repeats > 1)
            usage += "  (same call repeated " + std::to_string(repeats) + " times, recursion)";
        i = last;
        DWORD inline_count = symbols ? SymAddrIncludeInlineTrace(process, address) : 0;
        DWORD context = 0, frame_index = 0;
        if (inline_count &&
            !SymQueryInlineTrace(process, address, 0, address, address, &context, &frame_index))
            inline_count = 0;
        for (DWORD level = 0; level <= inline_count; ++level)
        {
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 511;
            DWORD64 offset = 0;
            DWORD line_offset = 0;
            IMAGEHLP_LINE64 line{sizeof(line)};
            const bool inlined = level < inline_count;
            bool named = false, located = false;
            if (symbols && inline_count)
            {
                named = SymFromInlineContext(process, address, context + level, &offset, symbol) !=
                        FALSE;
                located = SymGetLineFromInlineContext(process, address, context + level, 0,
                                                      &line_offset, &line) != FALSE;
            }
            else if (symbols)
            {
                named = SymFromAddr(process, address, &offset, symbol) != FALSE;
                located = SymGetLineFromAddr64(process, address, &line_offset, &line) != FALSE;
            }
            char row[1400];
            if (named && located)
                std::snprintf(row, sizeof(row), "  %s%s  (%s:%lu)", inlined ? "[inlined] " : "",
                              symbol->Name, line.FileName, line.LineNumber);
            else if (named)
                std::snprintf(row, sizeof(row), "  %s+0x%llx", symbol->Name, offset);
            else
            {
                HMODULE module = nullptr;
                char name[MAX_PATH] = "?";
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(address), &module);
                if (module)
                    GetModuleFileNameA(module, name, MAX_PATH);
                std::snprintf(row, sizeof(row), "  %s+0x%llx", name, address - DWORD64(module));
            }
            char location[160];
            const auto base = SymGetModuleBase64(process, address);
            std::snprintf(location, sizeof(location), "  [pc=0x%llx module=0x%llx rva=0x%llx]",
                          frames[last].address, base, base ? address - base : 0);
            text += row;
            text += location;
            text += inlined ? "\n" : usage + "\n";
            if (!excerpt && located && std::strstr(line.FileName, "\\vctools\\") == nullptr)
            {
                const auto lines = source_excerpt(line.FileName, line.LineNumber);
                if (!lines.empty())
                {
                    text += "       Current source on disk (may differ from this build):\n" + lines;
                    excerpt = true;
                }
            }
        }
    }
    return text;
}

// Stack per function name, summed over recursion, largest first.
std::string largest_stack_users(const std::vector<CrashFrame>& frames)
{
    const HANDLE process = GetCurrentProcess();
    alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + 512];
    auto* symbol = reinterpret_cast<SYMBOL_INFO*>(storage);
    std::vector<std::pair<std::string, DWORD64>> totals;
    for (std::size_t i = 0; i + 1 < frames.size(); ++i)
    {
        if (!frames[i].stack || frames[i + 1].stack <= frames[i].stack)
            continue;
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 511;
        DWORD64 offset = 0;
        const std::string name =
            SymFromAddr(process, frames[i].address - (frames[i].return_address ? 1 : 0), &offset,
                        symbol)
                ? symbol->Name
                : "?";
        const auto bytes = frames[i + 1].stack - frames[i].stack;
        auto found = std::find_if(totals.begin(), totals.end(),
                                  [&](const auto& entry)
                                  {
                                      return entry.first == name;
                                  });
        if (found == totals.end())
            totals.emplace_back(name, bytes);
        else
            found->second += bytes;
    }
    std::sort(totals.begin(), totals.end(),
              [](const auto& a, const auto& b)
              {
                  return a.second > b.second;
              });
    std::string text = "Largest estimated stack users:\n";
    for (std::size_t i = 0; i < totals.size() && i < 6 && totals[i].second >= 1024; ++i)
        text += "  " + std::to_string(totals[i].second / 1024) + " KB  " + totals[i].first + "\n";
    return text;
}

LONG WINAPI remember_throw(EXCEPTION_POINTERS* info)
{
    // MSVC rethrows have a null object; preserve their original throw site.
    const auto* record = info->ExceptionRecord;
    if (!inspecting_exception && record->ExceptionCode == 0xE06D7363 &&
        record->NumberParameters >= 2 && record->ExceptionInformation[1] != 0)
    {
        last_throw_count = RtlCaptureStackBackTrace(2, 62, last_throw_frames, nullptr);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

std::vector<CrashFrame> captured_frames(void* const* addresses, unsigned count)
{
    std::vector<CrashFrame> frames;
    for (unsigned i = 0; i < count; ++i)
        frames.push_back({DWORD64(addresses[i]), 0, true});
    return frames;
}

namespace
{
SRWLOCK symbol_lock = SRWLOCK_INIT;
SRWLOCK context_lock = SRWLOCK_INIT;
SRWLOCK d3d12_lock = SRWLOCK_INIT;
SRWLOCK fatal_throw_lock = SRWLOCK_INIT;
ID3D12Device* registered_d3d12_device = nullptr;
std::atomic<uint64_t> registered_d3d12_vram_mb{0};
std::atomic<uint32_t> registered_d3d12_vendor{0};
char d3d12_adapter_info[768]{};
char d3d12_captured_dred[16384]{};
bool d3d12_dred_enabled = false;
void* fatal_throw_frames[62]{};
unsigned fatal_throw_count = 0;
DWORD fatal_throw_thread_id = 0;
char milestones[32][256]{};
unsigned milestone_count = 0;

const char* d3d12_removed_reason_name(HRESULT hr)
{
    switch (hr)
    {
    case S_OK:
        return "S_OK (device healthy)";
    case DXGI_ERROR_DEVICE_HUNG:
        return "DXGI_ERROR_DEVICE_HUNG";
    case DXGI_ERROR_DEVICE_REMOVED:
        return "DXGI_ERROR_DEVICE_REMOVED";
    case DXGI_ERROR_DEVICE_RESET:
        return "DXGI_ERROR_DEVICE_RESET";
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
        return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case DXGI_ERROR_INVALID_CALL:
        return "DXGI_ERROR_INVALID_CALL";
    case E_OUTOFMEMORY:
        return "E_OUTOFMEMORY";
    default:
        return "unknown";
    }
}

const char* dred_breadcrumb_op_name(D3D12_AUTO_BREADCRUMB_OP op)
{
    switch (op)
    {
    case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return "SetMarker";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return "BeginEvent";
    case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return "EndEvent";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "DrawInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "DrawIndexedInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return "ExecuteIndirect";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return "Dispatch";
    case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "CopyBufferRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "CopyTextureRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "CopyResource";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTILES: return "CopyTiles";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: return "ResolveSubresource";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "ClearRenderTargetView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW: return "ClearUnorderedAccessView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "ClearDepthStencilView";
    case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "ResourceBarrier";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE: return "ExecuteBundle";
    case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return "Present";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA: return "ResolveQueryData";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINSUBMISSION: return "BeginSubmission";
    case D3D12_AUTO_BREADCRUMB_OP_ENDSUBMISSION: return "EndSubmission";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCHRAYS: return "DispatchRays";
    case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEMETACOMMAND: return "InitializeMetaCommand";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEMETACOMMAND: return "ExecuteMetaCommand";
    default: return "OtherOp";
    }
}

void append_fmt(char* out, size_t cap, size_t* pos, const char* fmt, ...)
{
    if (*pos + 1 >= cap)
    {
        return;
    }
    va_list args;
    va_start(args, fmt);
    const int n = std::vsnprintf(out + *pos, cap - *pos, fmt, args);
    va_end(args);
    if (n > 0)
    {
        *pos += static_cast<size_t>(n) < (cap - *pos) ? static_cast<size_t>(n) : (cap - *pos - 1);
    }
}

void append_wide_or_ansi(char* out, size_t cap, size_t* pos, const wchar_t* wide, const char* ansi)
{
    if (ansi && ansi[0])
    {
        append_fmt(out, cap, pos, "%s", ansi);
    }
    else if (wide && wide[0])
    {
        char utf8[256]{};
        if (WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8, sizeof(utf8), nullptr, nullptr) > 0)
        {
            append_fmt(out, cap, pos, "%s", utf8);
        }
        else
        {
            append_fmt(out, cap, pos, "<unnamed>");
        }
    }
    else
    {
        append_fmt(out, cap, pos, "<unnamed>");
    }
}

void query_d3d12_dred_safe(ID3D12Device* device, char* out, size_t cap)
{
    if (!device || !out || cap == 0)
    {
        return;
    }
    out[0] = '\0';
    size_t pos = 0;
    __try
    {
        const HRESULT reason = device->GetDeviceRemovedReason();
        append_fmt(out, cap, &pos, "D3D12 DeviceRemovedReason: 0x%08lX (%s)  DRED=%s\n",
                   static_cast<unsigned long>(reason), d3d12_removed_reason_name(reason),
                   d3d12_dred_enabled ? "enabled" : "unavailable");

        // Record live VRAM usage / budget for the active adapter.
        {
            const LUID luid = device->GetAdapterLuid();
            IDXGIFactory4* factory = nullptr;
            if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory4),
                                             reinterpret_cast<void**>(&factory))) &&
                factory)
            {
                IDXGIAdapter3* adapter3 = nullptr;
                if (SUCCEEDED(factory->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter3),
                                                         reinterpret_cast<void**>(&adapter3))) &&
                    adapter3)
                {
                    DXGI_QUERY_VIDEO_MEMORY_INFO local_mem{};
                    DXGI_QUERY_VIDEO_MEMORY_INFO nonlocal_mem{};
                    if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local_mem)) &&
                        SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonlocal_mem)))
                    {
                        append_fmt(out, cap, &pos,
                                   "VRAM local: %llu / %llu MB  non-local: %llu / %llu MB\n",
                                   static_cast<unsigned long long>(local_mem.CurrentUsage / (1024 * 1024)),
                                   static_cast<unsigned long long>(local_mem.Budget / (1024 * 1024)),
                                   static_cast<unsigned long long>(nonlocal_mem.CurrentUsage / (1024 * 1024)),
                                   static_cast<unsigned long long>(nonlocal_mem.Budget / (1024 * 1024)));
                    }
                    adapter3->Release();
                }
                factory->Release();
            }
        }

        // Dump recent D3D12 InfoQueue messages when the debug layer is attached.
        {
            ID3D12InfoQueue* iq = nullptr;
            if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D12InfoQueue),
                                                 reinterpret_cast<void**>(&iq))) &&
                iq)
            {
                const UINT64 total = iq->GetNumStoredMessagesAllowedByRetrievalFilter();
                if (total > 0)
                {
                    const UINT64 start = total > 12 ? total - 12 : 0;
                    append_fmt(out, cap, &pos, "D3D12 InfoQueue (last %llu of %llu):\n",
                               static_cast<unsigned long long>(total - start),
                               static_cast<unsigned long long>(total));
                    char msg_storage[1024];
                    for (UINT64 i = start; i < total; ++i)
                    {
                        SIZE_T len = 0;
                        if (SUCCEEDED(iq->GetMessage(i, nullptr, &len)) && len > 0 && len <= sizeof(msg_storage))
                        {
                            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(msg_storage);
                            if (SUCCEEDED(iq->GetMessage(i, msg, &len)) && msg->pDescription)
                            {
                                append_fmt(out, cap, &pos, "  [%d #%d] %.240s\n",
                                           static_cast<int>(msg->Severity),
                                           static_cast<int>(msg->ID),
                                           msg->pDescription);
                            }
                        }
                    }
                }
                iq->Release();
            }
        }

        if (SUCCEEDED(reason))
        {
            return;
        }
        ID3D12DeviceRemovedExtendedData* dred = nullptr;
        const HRESULT qhr = device->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData),
                                                   reinterpret_cast<void**>(&dred));
        if (FAILED(qhr) || !dred)
        {
            append_fmt(out, cap, &pos, "D3D12 DRED interface unavailable (0x%08lX)\n",
                       static_cast<unsigned long>(qhr));
            return;
        }
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT breadcrumbs{};
        const HRESULT bhr = dred->GetAutoBreadcrumbsOutput(&breadcrumbs);
        if (SUCCEEDED(bhr))
        {
            const D3D12_AUTO_BREADCRUMB_NODE* node = breadcrumbs.pHeadAutoBreadcrumbNode;
            unsigned node_index = 0;
            if (!node)
            {
                append_fmt(out, cap, &pos, "DRED auto-breadcrumbs: none\n");
            }
            while (node && node_index < 8)
            {
                const UINT32 total = node->BreadcrumbCount;
                const UINT32 completed = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0u;
                append_fmt(out, cap, &pos, "DRED breadcrumb node[%u]: list=", node_index);
                append_wide_or_ansi(out, cap, &pos, node->pCommandListDebugNameW,
                                    node->pCommandListDebugNameA);
                append_fmt(out, cap, &pos, " queue=");
                append_wide_or_ansi(out, cap, &pos, node->pCommandQueueDebugNameW,
                                    node->pCommandQueueDebugNameA);
                append_fmt(out, cap, &pos, " completed=%u/%u\n", completed, total);
                if (node->pCommandHistory && total > 0)
                {
                    const UINT32 start = completed > 8 ? completed - 8 : 0;
                    const UINT32 end = (completed + 8 < total) ? completed + 8 : total;
                    for (UINT32 i = start; i < end; ++i)
                    {
                        const D3D12_AUTO_BREADCRUMB_OP op = node->pCommandHistory[i];
                        append_fmt(out, cap, &pos, "  [%u]%s %s (%d)\n", i,
                                   i == completed ? " >>" : "   ",
                                   dred_breadcrumb_op_name(op), static_cast<int>(op));
                    }
                }
                node = node->pNext;
                ++node_index;
            }
        }
        else
        {
            append_fmt(out, cap, &pos, "DRED auto-breadcrumbs query failed (0x%08lX)\n",
                       static_cast<unsigned long>(bhr));
        }

        D3D12_DRED_PAGE_FAULT_OUTPUT page_fault{};
        const HRESULT phr = dred->GetPageFaultAllocationOutput(&page_fault);
        if (SUCCEEDED(phr))
        {
            append_fmt(out, cap, &pos, "DRED page fault VA: 0x%016llX\n",
                       static_cast<unsigned long long>(page_fault.PageFaultVA));
            unsigned idx = 0;
            for (const D3D12_DRED_ALLOCATION_NODE* a = page_fault.pHeadExistingAllocationNode;
                 a && idx < 12; a = a->pNext, ++idx)
            {
                append_fmt(out, cap, &pos, "  existing[%u] type=%d name=", idx,
                           static_cast<int>(a->AllocationType));
                append_wide_or_ansi(out, cap, &pos, a->ObjectNameW, a->ObjectNameA);
                append_fmt(out, cap, &pos, "\n");
            }
            idx = 0;
            for (const D3D12_DRED_ALLOCATION_NODE* a = page_fault.pHeadRecentFreedAllocationNode;
                 a && idx < 12; a = a->pNext, ++idx)
            {
                append_fmt(out, cap, &pos, "  freed[%u] type=%d name=", idx,
                           static_cast<int>(a->AllocationType));
                append_wide_or_ansi(out, cap, &pos, a->ObjectNameW, a->ObjectNameA);
                append_fmt(out, cap, &pos, "\n");
            }
        }
        else
        {
            append_fmt(out, cap, &pos, "DRED page fault query failed (0x%08lX)\n",
                       static_cast<unsigned long>(phr));
        }
        dred->Release();
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        append_fmt(out, cap, &pos, "D3D12 DRED query aborted by exception 0x%08lX\n",
                   static_cast<unsigned long>(GetExceptionCode()));
    }
}
ULONGLONG start_tick = 0;
wchar_t dumps_dir[32768]{};
wchar_t fallback_dumps_dir[32768]{};
char build_identity[512]{};
HANDLE request_event = nullptr, dump_ready_event = nullptr, finished_event = nullptr;
DWORD reporter_id = 0;
volatile LONG reporting = 0;
std::atomic<bool> crash_dialog_enabled{true};

struct ReportJob
{
    EXCEPTION_RECORD record{};
    CONTEXT context{};
    DWORD thread_id = 0;
    HANDLE thread = nullptr;
    HANDLE file = INVALID_HANDLE_VALUE;
    ULONG_PTR stack_low = 0, stack_high = 0;
    bool fatal = false;
    bool write_ok = true;
    bool dump_saved = false;
    void* throw_frames[62]{};
    unsigned throw_count = 0;
    DWORD throw_thread_id = 0;
    char message[65536]{};
    wchar_t path[32768]{};
    wchar_t dump_path[32768]{};
} job;

bool append_report(const char* text)
{
    DWORD written = 0;
    const auto size = static_cast<DWORD>(std::strlen(text));
    const bool ok = job.file != INVALID_HANDLE_VALUE &&
                    WriteFile(job.file, text, size, &written, nullptr) && written == size;
    job.write_ok = job.write_ok && ok;
    return ok;
}

// This runs on the faulting thread: fixed buffers and Win32 I/O only. Flush a
// useful baseline before asking the worker to use the heap, symbols or DbgHelp.
void begin_report()
{
    SYSTEMTIME time{};
    GetSystemTime(&time);
    const DWORD pid = GetCurrentProcessId();
    const ULONGLONG tick = GetTickCount64();
    wchar_t stem[128]{};
    swprintf_s(stem, L"crash_%04u%02u%02u_%02u%02u%02u_%03u_%lu",
               time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond,
               time.wMilliseconds, pid);
    auto open_in_dir = [&](const wchar_t* dir) -> bool
    {
        if (!dir[0])
            return false;
        CreateDirectoryW(dir, nullptr);
        swprintf_s(job.path, L"%s\\%s.txt", dir, stem);
        swprintf_s(job.dump_path, L"%s\\%s.dmp", dir, stem);
        job.file = CreateFileW(job.path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (job.file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_EXISTS)
        {
            swprintf_s(job.path, L"%s\\%s_%llu.txt", dir, stem, tick);
            swprintf_s(job.dump_path, L"%s\\%s_%llu.dmp", dir, stem, tick);
            job.file = CreateFileW(job.path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
        }
        return job.file != INVALID_HANDLE_VALUE;
    };
    if (!open_in_dir(dumps_dir))
        open_in_dir(fallback_dumps_dir);
    char buffer[2048];
    std::snprintf(
        buffer, sizeof(buffer),
        "Sega GT Online native crash report\nUTC: %04u-%02u-%02u %02u:%02u:%02u.%03u\n"
        "%s\nProcess: %lu  Faulting thread: %lu  Uptime: %llu ms\n"
        "Report kind: %s\nException: 0x%08lX (%s) at %p\n"
        "RIP=%016llx RSP=%016llx RBP=%016llx\n"
        "RAX=%016llx RBX=%016llx RCX=%016llx RDX=%016llx\n"
        "RSI=%016llx RDI=%016llx R8=%016llx R9=%016llx\n"
        "R10=%016llx R11=%016llx R12=%016llx R13=%016llx\n"
        "R14=%016llx R15=%016llx EFLAGS=%08lx\nStack bounds: %llx .. %llx\n",
        time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond,
        time.wMilliseconds, build_identity, pid, job.thread_id,
        tick - start_tick,
        job.fatal ? "unhandled native exception" : "caught error / terminate (synthetic context)",
        job.record.ExceptionCode, exception_name(job.record.ExceptionCode),
        job.record.ExceptionAddress, job.context.Rip, job.context.Rsp, job.context.Rbp,
        job.context.Rax, job.context.Rbx, job.context.Rcx, job.context.Rdx, job.context.Rsi,
        job.context.Rdi, job.context.R8, job.context.R9, job.context.R10, job.context.R11,
        job.context.R12, job.context.R13, job.context.R14, job.context.R15, job.context.EFlags,
        static_cast<unsigned long long>(job.stack_low),
        static_cast<unsigned long long>(job.stack_high));
    append_report(buffer);
    HMODULE fault_module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(job.record.ExceptionAddress), &fault_module))
    {
        char module_path[MAX_PATH]{};
        GetModuleFileNameA(fault_module, module_path, MAX_PATH);
        std::snprintf(buffer, sizeof(buffer), "Fault module: %s\nModule base: %p  Fault RVA: 0x%llx\n",
                      module_path, fault_module,
                      static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(job.record.ExceptionAddress) -
                                                      reinterpret_cast<ULONG_PTR>(fault_module)));
        append_report(buffer);
    }
    for (DWORD i = 0; i < job.record.NumberParameters && i < EXCEPTION_MAXIMUM_PARAMETERS; ++i)
    {
        std::snprintf(buffer, sizeof(buffer), "Exception parameter[%lu]: 0x%llx\n", i,
                      static_cast<unsigned long long>(job.record.ExceptionInformation[i]));
        append_report(buffer);
    }
    if ((job.record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION ||
         job.record.ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
        job.record.NumberParameters >= 2)
    {
        const auto kind = job.record.ExceptionInformation[0];
        std::snprintf(buffer, sizeof(buffer), "Operation: %s  Target: 0x%llx%s\n",
                      kind == 0   ? "read"
                      : kind == 1 ? "write"
                      : kind == 8 ? "execute"
                                  : "unknown",
                      static_cast<unsigned long long>(job.record.ExceptionInformation[1]),
                      job.record.ExceptionInformation[1] < 0x10000 ? " (near-null pointer)" : "");
        append_report(buffer);
    }
    append_report(job.message);
    append_report("\nRecent milestones:\n");
    if (TryAcquireSRWLockShared(&context_lock))
    {
        const unsigned count = (std::min)(milestone_count, 32u);
        for (unsigned i = milestone_count - count; i < milestone_count; ++i)
        {
            append_report(milestones[i % 32]);
            append_report("\n");
        }
        ReleaseSRWLockShared(&context_lock);
    }
    else
        append_report("Milestones unavailable (another thread was updating them).\n");
    append_report("Baseline captured. Details below are best effort; a missing completion marker "
                  "means reporting was interrupted.\n");
    if (job.file != INVALID_HANDLE_VALUE)
        FlushFileBuffers(job.file);
}

void append_d3d12_diagnostics()
{
    if (!TryAcquireSRWLockShared(&d3d12_lock))
    {
        append_report("\nD3D12 diagnostics unavailable (lock busy).\n");
        return;
    }
    if (d3d12_adapter_info[0])
    {
        append_report("\nD3D12 diagnostics:\n");
        append_report(d3d12_adapter_info);
    }
    if (d3d12_captured_dred[0])
    {
        if (!d3d12_adapter_info[0])
        {
            append_report("\nD3D12 diagnostics:\n");
        }
        append_report(d3d12_captured_dred);
    }
    else if (registered_d3d12_device)
    {
        if (!d3d12_adapter_info[0])
        {
            append_report("\nD3D12 diagnostics:\n");
        }
        char live_dred[16384]{};
        query_d3d12_dred_safe(registered_d3d12_device, live_dred, sizeof(live_dred));
        if (live_dred[0])
        {
            append_report(live_dred);
        }
    }
    ReleaseSRWLockShared(&d3d12_lock);
}

void detailed_report()
{
    // Never wait on a lock that the faulting (now suspended) thread might own.
    if (!TryAcquireSRWLockExclusive(&symbol_lock))
    {
        append_report("Symbols/dump skipped: DbgHelp was already in use.\n");
        return;
    }

    struct Unlock
    {
        ~Unlock()
        {
            ReleaseSRWLockExclusive(&symbol_lock);
        }
    } unlock;

    crash_symbols();
    CONTEXT context = job.context;
    STACKFRAME64 frame{};
    frame.AddrPC = {context.Rip, 0, AddrModeFlat};
    frame.AddrFrame = {context.Rbp, 0, AddrModeFlat};
    frame.AddrStack = {context.Rsp, 0, AddrModeFlat};
    std::vector<CrashFrame> frames{{context.Rip, context.Rsp, false}};
    unsigned attempts = 0;
    while (job.thread && ++attempts < 1024 && frames.size() < 512 &&
           StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), job.thread, &frame, &context,
                       nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr) &&
           frame.AddrPC.Offset)
    {
        if (frame.AddrPC.Offset == frames.back().address &&
            frame.AddrStack.Offset == frames.back().stack)
        {
            // StackWalk can return the initial frame once.
            if (frames.size() == 1)
                continue;
            break;
        }
        if (frame.AddrStack.Offset <= frames.back().stack)
            break;
        frames.push_back({frame.AddrPC.Offset, frame.AddrStack.Offset, true});
    }
    append_report("\nCall stack (innermost first; maximum 512 frames):\n");
    append_report(describe_frames(frames).c_str());
    if (job.throw_count)
    {
        if (job.throw_thread_id)
        {
            char header[96]{};
            std::snprintf(header, sizeof(header), "\nOriginal C++ throw site (thread %lu):\n",
                          job.throw_thread_id);
            append_report(header);
        }
        else
        {
            append_report("\nOriginal C++ throw site:\n");
        }
        append_report(describe_frames(captured_frames(job.throw_frames, job.throw_count)).c_str());
    }
    if (job.record.ExceptionCode == EXCEPTION_STACK_OVERFLOW)
        append_report(largest_stack_users(frames).c_str());
    append_d3d12_diagnostics();
    if (job.file != INVALID_HANDLE_VALUE)
        FlushFileBuffers(job.file);
    HANDLE dump = CreateFileW(job.dump_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    bool saved = false;
    DWORD error = GetLastError();
    if (dump != INVALID_HANDLE_VALUE)
    {
        EXCEPTION_POINTERS pointers{&job.record, &job.context};
        MINIDUMP_EXCEPTION_INFORMATION exception{job.thread_id, &pointers, FALSE};
        const auto dump_type = static_cast<MINIDUMP_TYPE>(
            MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules |
            MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithProcessThreadData);
        saved = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), dump,
                                  dump_type, &exception, nullptr, nullptr) != FALSE;
        error = saved ? ERROR_SUCCESS : GetLastError();
        if (saved)
            saved = FlushFileBuffers(dump) != FALSE;
        if (!saved && error == ERROR_SUCCESS)
            error = GetLastError();
        CloseHandle(dump);
        if (!saved)
            DeleteFileW(job.dump_path);
    }
    job.dump_saved = saved;
    if (saved)
    {
        char utf8[32768];
        if (WideCharToMultiByte(CP_UTF8, 0, job.dump_path, -1, utf8, sizeof(utf8), nullptr, nullptr))
        {
            append_report("Debugger dump: ");
            append_report(utf8);
            append_report("\n");
        }
    }
    else
    {
        char message[128];
        std::snprintf(message, sizeof(message),
                      "Debugger dump could not be saved (Windows error 0x%08lX).\n", error);
        append_report(message);
    }
}

BOOL CALLBACK hide_process_windows(HWND hwnd, LPARAM param)
{
    DWORD window_pid = 0;
    GetWindowThreadProcessId(hwnd, &window_pid);
    if (window_pid == static_cast<DWORD>(param) && IsWindowVisible(hwnd))
    {
        ShowWindow(hwnd, SW_HIDE);
    }
    return TRUE;
}

std::wstring utf8_to_wide(const char* text)
{
    if (!text || !text[0])
    {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (needed <= 1)
    {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text, -1, out.data(), needed);
    return out;
}

void open_crash_folder_in_explorer(const wchar_t* target_file)
{
    if (!target_file || !target_file[0])
    {
        return;
    }
    std::wstring args = L"/select,\"";
    args += target_file;
    args += L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}

enum CrashDialogButton : int
{
    k_btn_open_folder = 1001,
    k_btn_open_issues = 1002,
};

struct CrashDialogState
{
    std::wstring primary_file;
};

HRESULT CALLBACK crash_dialog_callback(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam, LONG_PTR ref)
{
    auto* state = reinterpret_cast<CrashDialogState*>(ref);
    if (msg == TDN_CREATED)
    {
        SetForegroundWindow(hwnd);
        return S_OK;
    }
    if (msg == TDN_HYPERLINK_CLICKED)
    {
        const auto* url = reinterpret_cast<const wchar_t*>(lparam);
        if (url && url[0])
        {
            ShellExecuteW(hwnd, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
        }
        return S_OK;
    }
    if (msg == TDN_BUTTON_CLICKED && state)
    {
        switch (static_cast<int>(wparam))
        {
        case k_btn_open_folder:
            open_crash_folder_in_explorer(state->primary_file.c_str());
            return S_FALSE; // Keep dialog open so the player can click Step 2 next.
        case k_btn_open_issues:
            ShellExecuteW(hwnd, L"open", k_new_issue_url, nullptr, nullptr, SW_SHOWNORMAL);
            return S_FALSE;
        default:
            break;
        }
    }
    return S_OK;
}

bool should_show_crash_dialog()
{
    if (!crash_dialog_enabled.load(std::memory_order_relaxed))
    {
        return false;
    }
    char suppress[16]{};
    const DWORD len = GetEnvironmentVariableA("SGT_NO_CRASH_DIALOG", suppress, DWORD(sizeof(suppress)));
    if (len > 0 && suppress[0] != '0')
    {
        return false;
    }
    return true;
}

void show_crash_dialog()
{
    if (!should_show_crash_dialog())
    {
        return;
    }

    // Release cursor grab and hide any fullscreen game windows so the dialog is always visible.
    ClipCursor(nullptr);
    for (int i = 0; i < 16 && ShowCursor(TRUE) < 0; ++i)
    {
    }
    EnumWindows(hide_process_windows, static_cast<LPARAM>(GetCurrentProcessId()));

    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    CrashDialogState state;
    state.primary_file = job.dump_saved ? std::wstring(job.dump_path) : std::wstring(job.path);

    std::wstring summary = utf8_to_wide(exception_name(job.record.ExceptionCode));
    if (job.message[0])
    {
        std::string first_line(job.message);
        const auto nl = first_line.find_first_of("\r\n");
        if (nl != std::string::npos)
        {
            first_line.resize(nl);
        }
        while (!first_line.empty() && (first_line.back() == ' ' || first_line.back() == '\t'))
        {
            first_line.pop_back();
        }
        if (!first_line.empty())
        {
            if (first_line.size() > 180)
            {
                first_line.resize(177);
                first_line += "...";
            }
            summary = utf8_to_wide(first_line.c_str());
        }
    }

    const std::wstring window_title =
        L"Sega GT Online v" + utf8_to_wide(SGT_VERSION_STRING) + L" - Crash Report";
    const std::wstring content =
        L"Error: " + summary +
        L"\n\nPlease attach the saved .txt and .dmp files — do NOT just screenshot this window.\n\n"
        L"1. Click \"Open Crash Folder\" below.\n"
        L"2. Click \"Report Crash on GitHub\" and drag BOTH the .txt and .dmp files into the issue.";

    std::wstring details;
    if (job.dump_saved)
    {
        details += L"Dump: ";
        details += job.dump_path;
        details += L"\n";
    }
    if (job.path[0])
    {
        details += L"Log: ";
        details += job.path;
        details += L"\n";
    }
    details += L"Reason: ";
    details += utf8_to_wide(exception_name(job.record.ExceptionCode));
    if (job.message[0])
    {
        const std::wstring msg_wide = utf8_to_wide(job.message);
        if (!msg_wide.empty())
        {
            details += L"\n";
            details += msg_wide.substr(0, (std::min<std::size_t>)(msg_wide.size(), 300));
        }
    }

    const TASKDIALOG_BUTTON buttons[] = {
        {k_btn_open_folder, L"1. Open Crash Folder\nHighlights the saved .dmp / .txt files in Explorer"},
        {k_btn_open_issues, L"2. Report Crash on GitHub\nDrag both the .txt and .dmp files into the new issue"},
    };

    const std::wstring footer =
        L"Issues: <a href=\"" + std::wstring(k_new_issue_url) + L"\">" + std::wstring(k_issues_url) + L"</a>";

    TASKDIALOGCONFIG config{};
    config.cbSize = sizeof(config);
    config.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ENABLE_HYPERLINKS | TDF_ALLOW_DIALOG_CANCELLATION |
                     TDF_SIZE_TO_CONTENT;
    config.dwCommonButtons = TDCBF_CLOSE_BUTTON;
    config.pszWindowTitle = window_title.c_str();
    config.pszMainIcon = TD_ERROR_ICON;
    config.pszMainInstruction = L"Sega GT Online crashed";
    config.pszContent = content.c_str();
    config.cButtons = static_cast<UINT>(std::size(buttons));
    config.pButtons = buttons;
    config.nDefaultButton = k_btn_open_folder;
    config.pszExpandedInformation = details.c_str();
    config.pszCollapsedControlText = L"Show details";
    config.pszExpandedControlText = L"Hide details";
    config.pszFooter = footer.c_str();
    config.pfCallback = crash_dialog_callback;
    config.lpCallbackData = reinterpret_cast<LONG_PTR>(&state);

    const HRESULT dialog_hr = TaskDialogIndirect(&config, nullptr, nullptr, nullptr);
    if (FAILED(dialog_hr))
    {
        std::wstring fallback =
            L"Sega GT Online crashed. A crash dump was saved.\n\n"
            L"Upload it here so we can fix it:\n" +
            std::wstring(k_issues_url) + L"\n\n" + details;
        MessageBoxW(nullptr, fallback.c_str(), L"Sega GT Online - Crash Report",
                    MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
    }

    if (SUCCEEDED(com_hr))
    {
        CoUninitialize();
    }
}

DWORD WINAPI report_worker(void*)
{
    for (;;)
    {
        if (WaitForSingleObject(request_event, INFINITE) != WAIT_OBJECT_0)
            return 0;
        try
        {
            detailed_report();
        }
        catch (...)
        {
            append_report("Detailed reporting failed; retain the baseline above.\n");
        }
        const bool complete =
            append_report("Report complete.\n") && job.write_ok && FlushFileBuffers(job.file);
        if (job.file != INVALID_HANDLE_VALUE)
            CloseHandle(job.file);
        job.file = INVALID_HANDLE_VALUE;
        if (complete)
            std::fwprintf(stderr, L"Crash report saved: %s\n", job.path);
        else
            std::fwprintf(stderr, L"Could not save a complete crash report: %s\n", job.path);
        if (job.thread)
            CloseHandle(job.thread);
        job.thread = nullptr;
        if (dump_ready_event)
            SetEvent(dump_ready_event);
        try
        {
            show_crash_dialog();
        }
        catch (...)
        {
        }
        SetEvent(finished_event);
    }
}

void submit_report(EXCEPTION_POINTERS* info, const char* message)
{
    if (GetCurrentThreadId() == reporter_id || InterlockedCompareExchange(&reporting, 1, 0) != 0)
        return;
    job.fatal = info != nullptr;
    job.write_ok = true;
    job.dump_saved = false;
    job.throw_count = 0;
    job.throw_thread_id = 0;
    if (!info)
    {
        AcquireSRWLockShared(&fatal_throw_lock);
        if (fatal_throw_count > 0)
        {
            job.throw_count = fatal_throw_count;
            job.throw_thread_id = fatal_throw_thread_id;
            std::memcpy(job.throw_frames, fatal_throw_frames, job.throw_count * sizeof(void*));
        }
        ReleaseSRWLockShared(&fatal_throw_lock);
        if (job.throw_count == 0 && last_throw_count > 0)
        {
            job.throw_count = last_throw_count;
            job.throw_thread_id = GetCurrentThreadId();
            std::memcpy(job.throw_frames, last_throw_frames, job.throw_count * sizeof(void*));
        }
    }
    job.thread_id = GetCurrentThreadId();
    job.thread = OpenThread(THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, job.thread_id);
    GetCurrentThreadStackLimits(&job.stack_low, &job.stack_high);
    if (info)
    {
        job.record = *info->ExceptionRecord;
        job.record.ExceptionRecord = nullptr;
        job.context = *info->ContextRecord;
    }
    else
    {
        RtlCaptureContext(&job.context);
        job.record = {};
        job.record.ExceptionCode = 0xE0000001; // Application diagnostic, not a native fault.
        job.record.ExceptionAddress = reinterpret_cast<void*>(job.context.Rip);
    }
    strncpy_s(job.message, message ? message : "", _TRUNCATE);
    begin_report();
    if (request_event && dump_ready_event && finished_event)
    {
        ResetEvent(dump_ready_event);
        ResetEvent(finished_event);
        SetEvent(request_event);
        if (WaitForSingleObject(dump_ready_event, 15000) == WAIT_OBJECT_0)
        {
            // Dump is safely on disk; wait for the player to close the crash dialog.
            WaitForSingleObject(finished_event, INFINITE);
            InterlockedExchange(&reporting, 0);
            return;
        }
        // Do not reuse the job or close its handles while the worker owns them.
        OutputDebugStringA("Crash reporter timed out; baseline report was flushed.\n");
    }
    else
    {
        if (job.file != INVALID_HANDLE_VALUE)
            CloseHandle(job.file);
        job.file = INVALID_HANDLE_VALUE;
        if (job.thread)
            CloseHandle(job.thread);
        job.thread = nullptr;
        show_crash_dialog();
        InterlockedExchange(&reporting, 0);
    }
}

LONG WINAPI crash_filter(EXCEPTION_POINTERS* info)
{
    submit_report(info, nullptr);
    return EXCEPTION_EXECUTE_HANDLER;
}

void on_abort_signal(int)
{
    submit_report(nullptr, "CRASH: SIGABRT (abort called)\n");
    TerminateProcess(GetCurrentProcess(), 3);
}

void on_invalid_parameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t)
{
    submit_report(nullptr, "CRASH: CRT invalid parameter\n");
    TerminateProcess(GetCurrentProcess(), 3);
}

void on_purecall()
{
    submit_report(nullptr, "CRASH: pure virtual function call\n");
    TerminateProcess(GetCurrentProcess(), 3);
}
} // namespace

void crash_context(const char* message)
{
    AcquireSRWLockExclusive(&context_lock);
    std::snprintf(milestones[milestone_count++ % 32], 256, "+%llu ms [thread %lu] %.190s",
                  GetTickCount64() - start_tick, GetCurrentThreadId(), message ? message : "");
    ReleaseSRWLockExclusive(&context_lock);
}

static void CALLBACK sgt_d3d12_debug_callback(
    D3D12_MESSAGE_CATEGORY,
    D3D12_MESSAGE_SEVERITY severity,
    D3D12_MESSAGE_ID id,
    LPCSTR description,
    void*)
{
    if (severity >= D3D12_MESSAGE_SEVERITY_INFO)
    {
        return;
    }
    const char* sev = severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ? "CORRUPTION" :
                      severity == D3D12_MESSAGE_SEVERITY_ERROR ? "ERROR" : "WARNING";
    std::fprintf(stderr, "[D3D12 %s #%d] %s\n", sev, static_cast<int>(id), description ? description : "");
    std::fflush(stderr);
}

void enable_d3d12_dred()
{
    static bool attempted = false;
    if (attempted)
    {
        return;
    }
    attempted = true;
    if (GetEnvironmentVariableA("SGT_GPU_GBV", nullptr, 0) > 0)
    {
        ID3D12Debug1* debug1 = nullptr;
        const HRESULT dbg_hr = D3D12GetDebugInterface(__uuidof(ID3D12Debug1),
                                                      reinterpret_cast<void**>(&debug1));
        if (SUCCEEDED(dbg_hr) && debug1)
        {
            debug1->EnableDebugLayer();
            debug1->SetEnableGPUBasedValidation(TRUE);
            debug1->Release();
            std::fprintf(stderr, "D3D12 GPU-Based Validation enabled (SGT_GPU_GBV=1).\n");
            std::fflush(stderr);
            crash_context("D3D12 GPU-Based Validation enabled");
        }
        else
        {
            std::fprintf(stderr, "D3D12 GPU-Based Validation unavailable (0x%08lX).\n",
                         static_cast<unsigned long>(dbg_hr));
            std::fflush(stderr);
        }
    }
    ID3D12DeviceRemovedExtendedDataSettings* settings = nullptr;
    const HRESULT hr = D3D12GetDebugInterface(__uuidof(ID3D12DeviceRemovedExtendedDataSettings),
                                              reinterpret_cast<void**>(&settings));
    if (SUCCEEDED(hr) && settings)
    {
        settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings->Release();
        d3d12_dred_enabled = true;
        crash_context("D3D12 DRED enabled (auto-breadcrumbs + page fault)");
    }
    else
    {
        char msg[128]{};
        std::snprintf(msg, sizeof(msg), "D3D12 DRED unavailable (0x%08lX)",
                      static_cast<unsigned long>(hr));
        crash_context(msg);
    }
}

void set_crash_d3d12_device(void* device)
{
    AcquireSRWLockExclusive(&d3d12_lock);
    registered_d3d12_device = static_cast<ID3D12Device*>(device);
    registered_d3d12_vendor.store(0, std::memory_order_relaxed);
    registered_d3d12_vram_mb.store(0, std::memory_order_relaxed);
    if (registered_d3d12_device)
    {
        if (GetEnvironmentVariableA("SGT_GPU_DEBUG", nullptr, 0) > 0)
        {
            ID3D12InfoQueue1* iq1 = nullptr;
            if (SUCCEEDED(registered_d3d12_device->QueryInterface(__uuidof(ID3D12InfoQueue1),
                                                                  reinterpret_cast<void**>(&iq1))) && iq1)
            {
                iq1->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, FALSE);
                DWORD cookie = 0;
                const HRESULT cb_hr = iq1->RegisterMessageCallback(
                    sgt_d3d12_debug_callback, D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
                std::fprintf(stderr, "D3D12 InfoQueue1 callback registered (hr=0x%08lX cookie=%lu).\n",
                             static_cast<unsigned long>(cb_hr), static_cast<unsigned long>(cookie));
                std::fflush(stderr);
                iq1->Release();
            }
        }
        d3d12_captured_dred[0] = '\0';
        d3d12_adapter_info[0] = '\0';
        const LUID luid = registered_d3d12_device->GetAdapterLuid();
        IDXGIFactory4* factory = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory4),
                                         reinterpret_cast<void**>(&factory))) &&
            factory)
        {
            IDXGIAdapter1* adapter = nullptr;
            if (SUCCEEDED(factory->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1),
                                                     reinterpret_cast<void**>(&adapter))) &&
                adapter)
            {
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(adapter->GetDesc1(&desc)))
                {
                    char name[256]{};
                    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name),
                                        nullptr, nullptr);
                    D3D12_FEATURE_DATA_D3D12_OPTIONS16 opt16{};
                    const bool has_gpu_upload = SUCCEEDED(registered_d3d12_device->CheckFeatureSupport(
                        D3D12_FEATURE_D3D12_OPTIONS16, &opt16, sizeof(opt16))) && opt16.GPUUploadHeapSupported;
                    D3D12_FEATURE_DATA_D3D12_OPTIONS13 opt13{};
                    const bool has_unrestricted_pitch = SUCCEEDED(registered_d3d12_device->CheckFeatureSupport(
                        D3D12_FEATURE_D3D12_OPTIONS13, &opt13, sizeof(opt13))) && opt13.UnrestrictedBufferTextureCopyPitchSupported;
                    const uint64_t vram_mb = static_cast<uint64_t>(desc.DedicatedVideoMemory / (1024 * 1024));
                    registered_d3d12_vendor.store(desc.VendorId, std::memory_order_relaxed);
                    registered_d3d12_vram_mb.store(vram_mb, std::memory_order_relaxed);
                    std::snprintf(d3d12_adapter_info, sizeof(d3d12_adapter_info),
                                  "Adapter: %s (VEN_%04X DEV_%04X SUBSYS_%08X REV_%02X)  "
                                  "Dedicated VRAM: %llu MB  Shared: %llu MB\n"
                                  "D3D12 features: GPUUploadHeap=%d UnrestrictedCopyPitch=%d\n",
                                  name, desc.VendorId, desc.DeviceId, desc.SubSysId, desc.Revision,
                                  static_cast<unsigned long long>(vram_mb),
                                  static_cast<unsigned long long>(desc.SharedSystemMemory / (1024 * 1024)),
                                  has_gpu_upload ? 1 : 0, has_unrestricted_pitch ? 1 : 0);
                }
                adapter->Release();
            }
            factory->Release();
        }
    }
    ReleaseSRWLockExclusive(&d3d12_lock);
}

uint32_t d3d12_vendor_id() { return registered_d3d12_vendor.load(std::memory_order_relaxed); }

uint64_t d3d12_dedicated_vram_mb()
{
    return registered_d3d12_vram_mb.load(std::memory_order_relaxed);
}

void capture_d3d12_diagnostics()
{
    AcquireSRWLockExclusive(&d3d12_lock);
    if (registered_d3d12_device && !d3d12_captured_dred[0])
    {
        query_d3d12_dred_safe(registered_d3d12_device, d3d12_captured_dred,
                              sizeof(d3d12_captured_dred));
    }
    ReleaseSRWLockExclusive(&d3d12_lock);
}

void capture_fatal_exception_context(const char* detail)
{
    AcquireSRWLockExclusive(&fatal_throw_lock);
    if (fatal_throw_count == 0 && last_throw_count > 0)
    {
        fatal_throw_count = last_throw_count;
        fatal_throw_thread_id = GetCurrentThreadId();
        std::memcpy(fatal_throw_frames, last_throw_frames, fatal_throw_count * sizeof(void*));
    }
    ReleaseSRWLockExclusive(&fatal_throw_lock);
    if (detail && detail[0])
    {
        char msg[224]{};
        std::snprintf(msg, sizeof(msg), "Fatal exception caught: %.185s", detail);
        crash_context(msg);
    }
    capture_d3d12_diagnostics();
}

std::string last_throw_stack()
{
    void* frames[62]{};
    unsigned count = 0;
    AcquireSRWLockShared(&fatal_throw_lock);
    if (fatal_throw_count > 0)
    {
        count = fatal_throw_count;
        std::memcpy(frames, fatal_throw_frames, count * sizeof(void*));
    }
    ReleaseSRWLockShared(&fatal_throw_lock);
    if (count == 0)
    {
        count = last_throw_count;
        std::memcpy(frames, last_throw_frames, count * sizeof(void*));
    }

    AcquireSRWLockExclusive(&symbol_lock);

    struct Unlock
    {
        ~Unlock()
        {
            ReleaseSRWLockExclusive(&symbol_lock);
        }
    } unlock;

    return describe_frames(captured_frames(frames, count));
}

void set_crash_dialog_enabled(bool enabled)
{
    crash_dialog_enabled.store(enabled, std::memory_order_relaxed);
}

bool is_crash_dialog_enabled()
{
    return should_show_crash_dialog();
}

void write_crash_report(const std::string& text)
{
    std::fprintf(stderr, "%s", text.c_str());
    submit_report(nullptr, text.c_str());
}

void install_crash_report()
{
    static bool installed = false;
    if (installed)
        return;
    installed = true;
    start_tick = GetTickCount64();
    GetModuleFileNameW(nullptr, dumps_dir, static_cast<DWORD>(std::size(dumps_dir)));
    auto* slash = wcsrchr(dumps_dir, L'\\');
    if (slash)
        wcscpy_s(slash + 1, std::size(dumps_dir) - (slash + 1 - dumps_dir), L"crashdumps");
    wchar_t temporary[32768]{};
    GetTempPathW(static_cast<DWORD>(std::size(temporary)), temporary);
    swprintf_s(fallback_dumps_dir, L"%ssega_gt_online_crashdumps", temporary);
    const auto base = reinterpret_cast<const unsigned char*>(GetModuleHandleW(nullptr));
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    std::snprintf(build_identity, sizeof(build_identity),
                  "Version: v%s  Build: %s %s; MSVC %d; PE timestamp %08lX; image size %08lX",
                  SGT_VERSION_STRING, __DATE__, __TIME__,
                  _MSC_VER, nt->FileHeader.TimeDateStamp, nt->OptionalHeader.SizeOfImage);
    const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    const auto entries =
        reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(base + directory.VirtualAddress);
    for (DWORD i = 0;
         directory.VirtualAddress && i < directory.Size / sizeof(IMAGE_DEBUG_DIRECTORY); ++i)
    {
        if (entries[i].Type != IMAGE_DEBUG_TYPE_CODEVIEW || entries[i].SizeOfData < 24 ||
            !entries[i].AddressOfRawData)
            continue;
        const auto* cv = base + entries[i].AddressOfRawData;
        if (std::memcmp(cv, "RSDS", 4) != 0)
            continue;
        GUID guid{};
        DWORD age = 0;
        std::memcpy(&guid, cv + 4, sizeof(guid));
        std::memcpy(&age, cv + 20, sizeof(age));
        const auto offset = std::strlen(build_identity);
        std::snprintf(build_identity + offset, sizeof(build_identity) - offset,
                      "\nPDB identity: %08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X age %lu",
                      guid.Data1, guid.Data2, guid.Data3, guid.Data4[0], guid.Data4[1],
                      guid.Data4[2], guid.Data4[3], guid.Data4[4], guid.Data4[5], guid.Data4[6],
                      guid.Data4[7], age);
        break;
    }
    request_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    dump_ready_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    finished_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE worker =
        request_event && dump_ready_event && finished_event
            ? CreateThread(nullptr, 1024 * 1024, report_worker, nullptr, 0, &reporter_id)
            : nullptr;
    if (worker)
        CloseHandle(worker);
    else
    {
        if (request_event)
            CloseHandle(request_event);
        if (dump_ready_event)
            CloseHandle(dump_ready_event);
        if (finished_event)
            CloseHandle(finished_event);
        request_event = dump_ready_event = finished_event = nullptr;
    }
    ULONG guarantee = 128 * 1024;
    SetThreadStackGuarantee(&guarantee);
    SetUnhandledExceptionFilter(crash_filter);
    AddVectoredExceptionHandler(0, remember_throw);
    std::signal(SIGABRT, on_abort_signal);
    _set_invalid_parameter_handler(on_invalid_parameter);
    _set_purecall_handler(on_purecall);
    std::set_terminate(
        []
        {
            // Keep terminate free of symbolization and avoid abort generating a second report.
            char message[2048] = "CRASH: std::terminate without an active C++ exception\n";
            inspecting_exception = true;
            try
            {
                if (auto exception = std::current_exception())
                    std::rethrow_exception(exception);
            }
            catch (const std::exception& error)
            {
                std::snprintf(message, sizeof(message), "CRASH: std::terminate: %s\n",
                              error.what());
            }
            catch (...)
            {
                strcpy_s(message, "CRASH: std::terminate: non-standard C++ exception\n");
            }
            inspecting_exception = false;
            submit_report(nullptr, message);
            TerminateProcess(GetCurrentProcess(), 3);
        });
    crash_context("Crash reporting installed / startup");
}
} // namespace sgt::host
#else

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <execinfo.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unistd.h>

namespace sgt::host
{
namespace
{
namespace fs = std::filesystem;

std::mutex g_context_mutex;
std::mutex g_report_mutex;
char g_milestones[32][256]{};
unsigned g_milestone_count = 0;
std::atomic<bool> g_crash_dialog_enabled{true};
std::atomic<bool> g_reporting{false};
std::chrono::steady_clock::time_point g_start_time = std::chrono::steady_clock::now();
fs::path g_dumps_dir;
fs::path g_fallback_dumps_dir;

bool should_show_crash_dialog()
{
    if (!g_crash_dialog_enabled.load(std::memory_order_relaxed))
        return false;
    const char* env = std::getenv("SGT_NO_CRASH_DIALOG");
    if (env && env[0] && env[0] != '0')
        return false;
    return true;
}

fs::path open_report_file(std::ofstream& out)
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
    gmtime_r(&tt, &utc);
    char stem[128]{};
    std::snprintf(stem, sizeof(stem), "crash_%04d%02d%02d_%02d%02d%02d_%d.txt",
                  utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                  utc.tm_hour, utc.tm_min, utc.tm_sec, int(getpid()));
    for (const fs::path* dir : {&g_dumps_dir, &g_fallback_dumps_dir})
    {
        if (dir->empty()) continue;
        std::error_code ec;
        fs::create_directories(*dir, ec);
        const fs::path p = *dir / stem;
        out.open(p, std::ios::out | std::ios::trunc);
        if (out) return p;
    }
    return {};
}

void write_posix_report(const char* reason, const char* detail, bool show_dialog)
{
    bool expected = false;
    if (!g_reporting.compare_exchange_strong(expected, true))
        return;
    std::lock_guard<std::mutex> lock(g_report_mutex);

    std::ofstream out;
    const fs::path path = open_report_file(out);
    const auto uptime_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - g_start_time).count();

    auto emit = [&](const std::string& line)
    {
        if (out) out << line;
        std::fwrite(line.data(), 1, line.size(), stderr);
    };

    char header[512]{};
    std::snprintf(header, sizeof(header),
                  "Sega GT Online native crash report (Linux)\n"
                  "Version: v%s  Build: %s %s\n"
                  "Process: %d  Uptime: %lld ms\n"
                  "Reason: %s\n",
                  SGT_VERSION_STRING, __DATE__, __TIME__, int(getpid()),
                  static_cast<long long>(uptime_ms), reason ? reason : "unknown");
    emit(header);
    if (detail && detail[0])
    {
        emit(detail);
        if (detail[std::strlen(detail) - 1] != '\n') emit("\n");
    }

    emit("\nRecent milestones:\n");
    {
        std::lock_guard<std::mutex> cl(g_context_mutex);
        const unsigned count = std::min(g_milestone_count, 32u);
        for (unsigned i = g_milestone_count - count; i < g_milestone_count; ++i)
        {
            emit(std::string("  ") + g_milestones[i % 32] + "\n");
        }
    }

    void* frames[64]{};
    const int n = backtrace(frames, 64);
    if (n > 0)
    {
        emit("\nCall stack:\n");
        if (char** syms = backtrace_symbols(frames, n))
        {
            for (int i = 0; i < n; ++i)
                emit(std::string("  ") + syms[i] + "\n");
            std::free(syms);
        }
    }
    emit("Report complete.\n");
    if (out) out.flush();
    std::fflush(stderr);
    if (!path.empty())
        std::fprintf(stderr, "Crash report saved: %s\n", path.c_str());

    if (show_dialog && should_show_crash_dialog())
    {
        std::string msg = std::string("Sega GT Online crashed.\n\nReason: ") +
                          (reason ? reason : "unknown");
        if (!path.empty())
            msg += "\n\nCrash report saved to:\n" + path.string();
        msg += "\n\nPlease attach this file when reporting an issue on GitHub.";
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,
                                 "Sega GT Online - Crash Report", msg.c_str(), nullptr);
    }
    g_reporting.store(false);
}

void posix_crash_signal(int sig, siginfo_t* info, void*)
{
    const char* name = "signal";
    switch (sig)
    {
    case SIGSEGV: name = "SIGSEGV (segmentation fault)"; break;
    case SIGABRT: name = "SIGABRT (abort)"; break;
    case SIGFPE: name = "SIGFPE (arithmetic exception)"; break;
    case SIGILL: name = "SIGILL (illegal instruction)"; break;
    case SIGBUS: name = "SIGBUS (bus error)"; break;
    default: break;
    }
    char detail[256]{};
    if (info)
        std::snprintf(detail, sizeof(detail), "Fault address: %p  si_code: %d\n", info->si_addr, info->si_code);
    write_posix_report(name, detail, true);
    _exit(128 + sig);
}
} // namespace

void crash_context(const char* message)
{
    std::lock_guard<std::mutex> lock(g_context_mutex);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - g_start_time).count();
    std::snprintf(g_milestones[g_milestone_count++ % 32], 256, "+%lld ms %.200s",
                  static_cast<long long>(ms), message ? message : "");
}

void enable_d3d12_dred() {}
void set_crash_d3d12_device(void*) {}
uint32_t d3d12_vendor_id() { return 0; }
uint64_t d3d12_dedicated_vram_mb() { return 0; }
void capture_d3d12_diagnostics() {}

void capture_fatal_exception_context(const char* detail)
{
    if (detail && detail[0])
    {
        char msg[224]{};
        std::snprintf(msg, sizeof(msg), "Fatal exception caught: %.185s", detail);
        crash_context(msg);
    }
}

std::string last_throw_stack()
{
    return {};
}

void set_crash_dialog_enabled(bool enabled)
{
    g_crash_dialog_enabled.store(enabled, std::memory_order_relaxed);
}

bool is_crash_dialog_enabled()
{
    return should_show_crash_dialog();
}

void write_crash_report(const std::string& text)
{
    write_posix_report("application error", text.c_str(), true);
}

void install_crash_report()
{
    static bool installed = false;
    if (installed) return;
    installed = true;
    g_start_time = std::chrono::steady_clock::now();

    char exe_buf[4096]{};
    const ssize_t len = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (len > 0)
    {
        exe_buf[len] = '\0';
        g_dumps_dir = fs::path(exe_buf).parent_path() / "crashdumps";
    }
    g_fallback_dumps_dir = fs::temp_directory_path() / "sega_gt_online_crashdumps";

    struct sigaction sa{};
    sa.sa_sigaction = posix_crash_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGABRT, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);

    std::set_terminate([]
    {
        std::string msg = "CRASH: std::terminate without an active C++ exception\n";
        try
        {
            if (auto ex = std::current_exception())
                std::rethrow_exception(ex);
        }
        catch (const std::exception& error)
        {
            msg = std::string("CRASH: std::terminate: ") + error.what() + "\n";
        }
        catch (...)
        {
            msg = "CRASH: std::terminate: non-standard C++ exception\n";
        }
        write_posix_report("std::terminate", msg.c_str(), true);
        _exit(3);
    });
    crash_context("Crash reporting installed / startup");
}

} // namespace sgt::host
#endif
