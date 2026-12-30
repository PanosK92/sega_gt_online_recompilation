#pragma once
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1.h>
#else
struct D2D1_RECT_F
{
    float left = 0, top = 0, right = 0, bottom = 0;
};
using HWND = void*;
#endif
#include <filesystem>
#include <functional>
#include <istream>
#include <map>
#include <string>
#include <vector>

namespace recompilation_launcher
{
enum class Kind
{
    toggle,
    choice,
    text,
    slider,
    binding,
    disc,
    action,
    notice // Static text with no control. Mark it transient so it is never saved.
};

struct Field
{
    std::string section, key, value, initial, help;
    std::string depends_on, depends_off, exclusive_with;
    std::wstring label, summary;
    Kind kind = Kind::text;
    int category = 0, rank = 0;
    // restart: locked while the game runs. live: the running game applies edits. next_start: editable while the game
    // runs, saved for its next start.
    bool restart = false, live = false, next_start = false, secret = false, wide = false;
    bool caution = false; // Draw the row as an amber warning panel.
    bool ignores_master = false; // Stays usable in the graphics_master section while that master is off.
    bool opens_window = false; // Action opens a separate settings window.
    const wchar_t* action_label = L"Open";
    bool preparation = false; // Choice shown inside the preparation workspace only.
    bool unavailable = false; // Disabled on this platform (grayed out, non-interactive).
    float minimum = 0, maximum = 1, step = 0.01f;
    std::vector<std::string> choices;
    std::vector<float> edges;
    bool dropdown = false; // Show a choice as a single button with a menu.
    bool whole = false;
    unsigned text_limit = 0;
    std::wstring placeholder;
    HWND control = nullptr;
    D2D1_RECT_F rect{};
    // Presentation state only. A disclosure is a local action, never a child process.
    std::string group;
    bool disclosure = false, expanded = false, transient = false, hidden = false;
    bool shown = false, stacked = false;
    float on = 0, hover = 0, summary_height = 0;
};

struct Section
{
    const wchar_t* name;
    const wchar_t* note;
    const wchar_t* icon;
};

enum class PadButton { none, confirm, back, play, previous, next, up, down, left, right };

struct PadInput
{
    PadButton pressed = PadButton::none;
    wchar_t confirm = 0; // The label on the south button, or zero when disconnected.
};

// The adapter owns settings and launch policy. The final section is reserved for maintenance.
struct Config
{
    const wchar_t* title = L"Native game";
    const wchar_t* wordmark = L"GAME";
    const wchar_t* subtitle = L"NATIVE";
    unsigned close_launcher_code = 0; // Optional game exit status requesting a clean launcher shutdown.
    const wchar_t* disc_prompt = L"Choose your game disc image";
    const wchar_t* disc_filter = L"Disc images (*.iso)\0*.iso\0All files\0*.*\0";
    const wchar_t* binding_hint = L"Options";
    const wchar_t* cleanup_warning = L"";
    const wchar_t* cleanup_detail = L"";
    const wchar_t* cleanup_summary = L"";
    const char* graphics_master = "";
    unsigned icon_resource = 1;
    unsigned hero_resource = 0; // RCDATA JPEG or PNG shown beside the settings. 0 uses the icon's cover art.
    D2D1_RECT_F cover_source{38, 0, 218, 256};
    std::vector<Section> sections;
    // Optional. Passing false releases the devices and any cached libraries before a child starts.
    std::function<PadInput(bool)> gamepad;
    std::function<std::vector<Field>()> restore;
    std::function<void(const std::vector<Field>&)> save;
    std::function<std::wstring(const std::vector<Field>&)> launch_command;
    // Optional offline work. Child stdout: PREPARATION_PROGRESS <done> <total> <label>.
    // total=0 is indeterminate. Cancellation signals Local\RecompilationPreparation-<pid>.
    std::function<std::wstring(const std::string&, const std::vector<Field>&)> action_command;
    // Optional command launched when a Kind::binding chip is clicked (e.g. open calibration for that control).
    std::function<std::wstring(const Field&, const std::vector<Field>&)> binding_command;
    // Optional concise display label for a bound Kind::binding chip (e.g. "Axis 1", "Btn 3").
    std::function<std::wstring(const Field&)> binding_text;
    // Catalog pairs: original and result for the selected settings. Result may not exist yet.
    std::function<std::vector<std::pair<std::filesystem::path, std::filesystem::path>>(const std::vector<Field>&)> preparation_catalog;
    std::function<std::wstring(const Field&, const std::string&)> segment_label;
    std::function<std::wstring(const Field&)> summary;
    std::function<std::wstring(const Field&)> slider_text;
    // Update dependent values and visibility in place. Null means refresh without applying a preset.
    std::function<void(std::vector<Field>&, const Field*)> refresh;
};

inline bool visible_setting(const std::vector<Field>& fields, const Field& f, bool searching)
{
    if (searching)
        return !f.disclosure;
    if (f.hidden)
        return false;
    if (f.group.empty())
        return true;
    for (const auto& parent : fields)
        if (parent.disclosure && parent.key == f.group)
            return parent.expanded && !parent.hidden;
    return false;
}

void validate(const Config& config, const std::vector<Field>& fields);
int run(const Config& config);
std::filesystem::path executable();
std::filesystem::path package();
std::wstring wide(const std::string& text);
std::string utf8(const std::wstring& text);
std::string trim(const std::string& text);
std::wstring lower(std::wstring text);
std::string strip_timing(std::string text);
bool has_word(const std::string& text, const std::string& word);
using Values = std::map<std::string, std::string>;
Values read_values(std::istream& stream);
std::string serialize(const std::vector<Field>& fields);
std::wstring quote(const std::wstring& value);
} // namespace recompilation_launcher
