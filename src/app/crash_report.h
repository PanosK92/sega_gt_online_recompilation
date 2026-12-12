#pragma once

#include <cstdint>
#include <string>

namespace sgt::host
{

inline constexpr const wchar_t* k_issues_url =
    L"https://github.com/PanosK92/sega_gt_online_recompilation/issues";
inline constexpr const wchar_t* k_new_issue_url =
    L"https://github.com/PanosK92/sega_gt_online_recompilation/issues/new";

void install_crash_report();
void set_crash_dialog_enabled(bool enabled);
bool is_crash_dialog_enabled();
void write_crash_report(const std::string& text);
std::string last_throw_stack();

// Record only non-sensitive milestones, never credentials or whole command lines.
void crash_context(const char* message);

// Enable D3D12 DRED before device creation and track the active device for
// device-removed / breadcrumb / page-fault diagnostics in crash reports.
void enable_d3d12_dred();
void set_crash_d3d12_device(void* device);
uint32_t d3d12_vendor_id();
uint64_t d3d12_dedicated_vram_mb();
void capture_d3d12_diagnostics();

// Preserve the current thread's throw stack and live D3D12 diagnostics before
// unwinding tears down GPU objects or transfers the exception across threads.
void capture_fatal_exception_context(const char* detail);

} // namespace sgt::host
