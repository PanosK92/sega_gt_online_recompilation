#include "qol/photo_mode.h"
#include "app/graphics_settings.h"
#include "app/package_paths.h"
#include "render/controller_icons.h"
#include "render/ui_layout.h"
#include "render/ui_text.h"
#include <DirectXMath.h>
#include <DirectXPackedVector.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace sgt::host
{
namespace
{
using namespace DirectX;

constexpr float k_pi = 3.14159265358979323846f;
constexpr float k_deg_to_rad = k_pi / 180.0f;
constexpr float k_rad_to_deg = 180.0f / k_pi;

constexpr float k_fov_min = 18.0f;
constexpr float k_fov_max = 90.0f;
constexpr float k_roll_max = 45.0f;
constexpr float k_focus_min = 0.5f;
constexpr float k_focus_max = 150.0f;
constexpr float k_max_camera_travel = 160.0f;

constexpr std::array<float, 9> k_fstops{1.4f, 1.8f, 2.0f, 2.8f, 4.0f, 5.6f, 8.0f, 11.0f, 16.0f};

// Logical 640x480 UI panel geometry (left-anchored at anchor = 0 via ui_layout.h).
constexpr float k_panel_x = 14.0f;
constexpr float k_panel_y = 42.0f;
constexpr float k_panel_w = 216.0f;
constexpr float k_tab_h = 22.0f;
constexpr float k_row_h = 30.0f;
constexpr float k_panel_pad = 8.0f;

std::u16string to_u16(const std::string& s)
{
    std::u16string out;
    out.reserve(s.size());
    for (unsigned char c : s)
    {
        out.push_back(char16_t(c));
    }
    return out;
}

std::array<float, 3> sub3(const std::array<float, 3>& a, const std::array<float, 3>& b)
{
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

std::array<float, 3> add3(const std::array<float, 3>& a, const std::array<float, 3>& b)
{
    return {a[0] + b[0], a[1] + b[1], a[2] + b[2]};
}

std::array<float, 3> scale3(const std::array<float, 3>& a, float s)
{
    return {a[0] * s, a[1] * s, a[2] * s};
}

float dot3(const std::array<float, 3>& a, const std::array<float, 3>& b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

std::array<float, 3> cross3(const std::array<float, 3>& a, const std::array<float, 3>& b)
{
    return {
        a[1] * b[2] - a[2] * b[1],
        a[2] * b[0] - a[0] * b[2],
        a[0] * b[1] - a[1] * b[0]};
}

float length3(const std::array<float, 3>& a)
{
    return std::sqrt(dot3(a, a));
}

std::array<float, 3> normalize3(const std::array<float, 3>& a, const std::array<float, 3>& fallback)
{
    const float len = length3(a);
    if (!std::isfinite(len) || len < 1e-6f)
    {
        return fallback;
    }
    return {a[0] / len, a[1] / len, a[2] / len};
}

int16_t read_axis(const std::array<uint8_t, 18>& r, unsigned idx)
{
    int16_t v = 0;
    std::memcpy(&v, r.data() + 10 + idx * 2, 2);
    return v;
}

float deadzone_axis(int16_t raw, float dz = 0.16f)
{
    const float v = std::clamp(float(raw) / 32767.0f, -1.0f, 1.0f);
    const float a = std::fabs(v);
    if (a <= dz)
    {
        return 0.0f;
    }
    const float scaled = (a - dz) / (1.0f - dz);
    return std::copysign(scaled * scaled, v);
}

float focus_to_norm(float meters)
{
    const float m = std::clamp(meters, k_focus_min, k_focus_max);
    return std::log(m / k_focus_min) / std::log(k_focus_max / k_focus_min);
}

float norm_to_focus(float norm)
{
    const float n = std::clamp(norm, 0.0f, 1.0f);
    return k_focus_min * std::pow(k_focus_max / k_focus_min, n);
}

int fstop_index(float fstop)
{
    int best = 0;
    float best_diff = 1e9f;
    for (int i = 0; i < int(k_fstops.size()); ++i)
    {
        const float d = std::fabs(k_fstops[size_t(i)] - fstop);
        if (d < best_diff)
        {
            best_diff = d;
            best = i;
        }
    }
    return best;
}

const char* preset_name(PhotoFilterPreset p)
{
    switch (p)
    {
    case PhotoFilterPreset::none: return "None";
    case PhotoFilterPreset::cinematic: return "Cinematic";
    case PhotoFilterPreset::warm_sunset: return "Warm Sunset";
    case PhotoFilterPreset::cool_drift: return "Cool Drift";
    case PhotoFilterPreset::classic_film: return "Classic Film";
    case PhotoFilterPreset::bw_noir: return "B&W Noir";
    case PhotoFilterPreset::vintage_2002: return "Vintage 2002";
    default: return "None";
    }
}

const char* dof_mode_name(PhotoDofMode m)
{
    switch (m)
    {
    case PhotoDofMode::auto_car: return "Auto (Car)";
    case PhotoDofMode::manual: return "Manual";
    case PhotoDofMode::off: return "Off";
    default: return "Auto";
    }
}

const char* grid_mode_name(PhotoGridMode m)
{
    switch (m)
    {
    case PhotoGridMode::off: return "Off";
    case PhotoGridMode::thirds: return "Rule of Thirds";
    case PhotoGridMode::golden: return "Golden Ratio";
    case PhotoGridMode::crosshair: return "Crosshair";
    default: return "Off";
    }
}

const char* letterbox_name(PhotoLetterboxMode m)
{
    switch (m)
    {
    case PhotoLetterboxMode::off: return "Off";
    case PhotoLetterboxMode::cinema_239: return "2.39:1 Cinema";
    case PhotoLetterboxMode::wide_169: return "16:9 Wide";
    default: return "Off";
    }
}

const char* tab_name(int tab)
{
    switch (tab)
    {
    case 0: return "CAMERA";
    case 1: return "FOCUS";
    case 2: return "COLOR";
    case 3: return "FRAME";
    default: return "CAMERA";
    }
}

float srgb_encode_channel(float linear)
{
    const float c = std::clamp(linear, 0.0f, 1.0f);
    return c <= 0.0031308f ? (12.92f * c) : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
}

std::string timestamp_filename()
{
    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_val{};
#ifdef _WIN32
    localtime_s(&tm_val, &tt);
#else
    localtime_r(&tt, &tm_val);
#endif
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "photo_%04d%02d%02d_%02d%02d%02d_%03d.png",
                  tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday,
                  tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec, int(ms < 0 ? 0 : ms));
    return buf;
}

float damp_alpha(float speed, float dt)
{
    return 1.0f - std::exp(-speed * std::clamp(dt, 0.0f, 0.1f));
}

float wrap_angle_diff(float target, float current)
{
    float d = target - current;
    while (d > k_pi) d -= 2.0f * k_pi;
    while (d < -k_pi) d += 2.0f * k_pi;
    return d;
}

} // namespace

bool PhotoRenderState::needs_grade() const
{
    return std::fabs(exposure_ev) > 0.005f ||
           std::fabs(contrast - 1.0f) > 0.005f ||
           std::fabs(saturation - 1.0f) > 0.005f ||
           std::fabs(temperature) > 0.005f ||
           vignette > 0.005f ||
           grain > 0.005f ||
           preset != PhotoFilterPreset::none ||
           letterbox != PhotoLetterboxMode::off;
}

float PhotoRenderState::letterbox_aspect() const
{
    switch (letterbox)
    {
    case PhotoLetterboxMode::cinema_239: return 2.39f;
    case PhotoLetterboxMode::wide_169: return 16.0f / 9.0f;
    default: return 0.0f;
    }
}

PhotoMode::PhotoMode(SDL_Renderer* renderer, bool automated)
    : renderer_(renderer), automated_(automated)
{
}

int PhotoMode::row_count_for_tab(int tab) const
{
    switch (tab)
    {
    case 0: return 5; // Mode, Focal Length, Roll, Move Speed, Reset Camera
    case 1: return 4; // DoF Mode, Focus Distance, Aperture, Bokeh Intensity
    case 2: return 7; // Filter Preset, Exposure, Contrast, Saturation, Temperature, Vignette, Film Grain
    case 3: return 4; // Composition Grid, Letterbox, Hide Game HUD, Reset All
    default: return 4;
    }
}

bool PhotoMode::handle_event(const SDL_Event& event)
{
    if (automated_)
    {
        return false;
    }

    if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST)
    {
        std::lock_guard guard(lock_);
        focused_ = false;
        keys_.clear();
        shift_held_ = false;
        alt_held_ = false;
        mouse_dragging_camera_ = false;
        mouse_dragging_slider_ = false;
        held_adj_dir_ = 0;
        return false;
    }
    if (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED)
    {
        std::lock_guard guard(lock_);
        focused_ = true;
        return false;
    }

    // Toggle entry hotkey when NOT in Photo Mode: 'P' without modifiers.
    if (!active_.load(std::memory_order_acquire))
    {
        if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat &&
            event.key.key == SDLK_P &&
            !(event.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_SHIFT | SDL_KMOD_GUI)))
        {
            active_prompt_style = PromptStyle::keyboard;
            enter_requested_.store(true, std::memory_order_release);
            return true;
        }
        return false;
    }

    // Allow Ctrl+G (graphics upgrade toggle) and Alt+Enter (fullscreen) to pass through cleanly.
    if (event.type == SDL_EVENT_KEY_DOWN)
    {
        if (event.key.key == SDLK_G && (event.key.mod & SDL_KMOD_CTRL) &&
            !(event.key.mod & (SDL_KMOD_SHIFT | SDL_KMOD_ALT | SDL_KMOD_GUI)))
        {
            return false;
        }
        if ((event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER) &&
            (event.key.mod & SDL_KMOD_ALT))
        {
            return false;
        }
    }

    std::lock_guard guard(lock_);

    if (event.type == SDL_EVENT_KEY_DOWN)
    {
        shift_held_ = (event.key.mod & SDL_KMOD_SHIFT) != 0;
        alt_held_ = (event.key.mod & SDL_KMOD_ALT) != 0;
        keys_.insert(event.key.key);
        active_prompt_style = PromptStyle::keyboard;

        const bool repeat = event.key.repeat;
        switch (event.key.key)
        {
        case SDLK_P:
        case SDLK_ESCAPE:
            if (!repeat)
            {
                exit_requested_ = true;
            }
            return true;
        case SDLK_SPACE:
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
        case SDLK_F12:
            if (!repeat)
            {
                capture_requested_ = true;
            }
            return true;
        case SDLK_H:
            if (!repeat)
            {
                ui_hidden_ = !ui_hidden_;
            }
            return true;
        case SDLK_C:
            if (!repeat)
            {
                toggle_camera_mode_locked();
            }
            return true;
        case SDLK_F:
            if (!repeat)
            {
                autofocus_car_locked();
            }
            return true;
        case SDLK_G:
            if (!repeat)
            {
                grid_mode_ = PhotoGridMode((int(grid_mode_) + 1) % int(PhotoGridMode::count));
            }
            return true;
        case SDLK_R:
            if (!repeat)
            {
                if (shift_held_)
                {
                    reset_all_settings_locked();
                }
                else
                {
                    reset_camera_locked();
                }
            }
            return true;
        case SDLK_0:
            if (!repeat)
            {
                target_pose_.roll = 0.0f;
            }
            return true;
        case SDLK_1:
        case SDLK_2:
        case SDLK_3:
        case SDLK_4:
            if (!repeat)
            {
                active_tab_ = int(event.key.key - SDLK_1);
                selected_row_ = 0;
                ui_hidden_ = false;
            }
            return true;
        case SDLK_TAB:
            if (!repeat)
            {
                active_tab_ = (active_tab_ + (shift_held_ ? k_tab_count - 1 : 1)) % k_tab_count;
                selected_row_ = 0;
                ui_hidden_ = false;
            }
            return true;
        case SDLK_UP:
            if (!ui_hidden_)
            {
                const int rows = row_count_for_tab(active_tab_);
                selected_row_ = (selected_row_ + rows - 1) % rows;
            }
            return true;
        case SDLK_DOWN:
            if (!ui_hidden_)
            {
                const int rows = row_count_for_tab(active_tab_);
                selected_row_ = (selected_row_ + 1) % rows;
            }
            return true;
        case SDLK_LEFT:
        case SDLK_LEFTBRACKET:
            if (!ui_hidden_ || event.key.key == SDLK_LEFTBRACKET)
            {
                adjust_selected_locked(-1, alt_held_);
            }
            return true;
        case SDLK_RIGHT:
        case SDLK_RIGHTBRACKET:
            if (!ui_hidden_ || event.key.key == SDLK_RIGHTBRACKET)
            {
                adjust_selected_locked(+1, alt_held_);
            }
            return true;
        case SDLK_MINUS:
        case SDLK_KP_MINUS:
            target_pose_.fov_deg = std::clamp(target_pose_.fov_deg + 2.0f, k_fov_min, k_fov_max);
            return true;
        case SDLK_EQUALS:
        case SDLK_KP_PLUS:
            target_pose_.fov_deg = std::clamp(target_pose_.fov_deg - 2.0f, k_fov_min, k_fov_max);
            return true;
        default:
            return true;
        }
    }

    if (event.type == SDL_EVENT_KEY_UP)
    {
        shift_held_ = (event.key.mod & SDL_KMOD_SHIFT) != 0;
        alt_held_ = (event.key.mod & SDL_KMOD_ALT) != 0;
        keys_.erase(event.key.key);
        return true;
    }

    if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN)
    {
        float lx = event.button.x;
        float ly = event.button.y;
        if (renderer_)
        {
            SDL_RenderCoordinatesFromWindow(renderer_, event.button.x, event.button.y, &lx, &ly);
        }
        mouse_logical_x_ = lx;
        mouse_logical_y_ = ly;
        if (event.button.button == SDL_BUTTON_LEFT && !ui_hidden_ && hit_test_ui_locked(lx, ly, true, false))
        {
            return true;
        }
        if (event.button.button == SDL_BUTTON_LEFT || event.button.button == SDL_BUTTON_RIGHT)
        {
            mouse_dragging_camera_ = true;
            return true;
        }
        return true;
    }

    if (event.type == SDL_EVENT_MOUSE_BUTTON_UP)
    {
        mouse_dragging_camera_ = false;
        mouse_dragging_slider_ = false;
        return true;
    }

    if (event.type == SDL_EVENT_MOUSE_MOTION)
    {
        float lx = event.motion.x;
        float ly = event.motion.y;
        if (renderer_)
        {
            SDL_RenderCoordinatesFromWindow(renderer_, event.motion.x, event.motion.y, &lx, &ly);
        }
        mouse_logical_x_ = lx;
        mouse_logical_y_ = ly;
        if (mouse_dragging_slider_ && !ui_hidden_)
        {
            hit_test_ui_locked(lx, ly, false, true);
            return true;
        }
        if (mouse_dragging_camera_)
        {
            mouse_dx_ += event.motion.xrel;
            mouse_dy_ += event.motion.yrel;
            return true;
        }
        return false;
    }

    if (event.type == SDL_EVENT_MOUSE_WHEEL)
    {
        mouse_wheel_ += event.wheel.y;
        return true;
    }

    return false;
}

void PhotoMode::sample_gamepad(const std::array<uint8_t, 18>& report, bool focused)
{
    if (automated_)
    {
        return;
    }

    std::lock_guard guard(lock_);
    focused_ = focused;
    prev_pad_report_ = pad_report_;
    pad_report_ = report;

    // L3 (bit 6 = 0x40) + R3 (bit 7 = 0x80) simultaneously toggles Photo Mode on gamepad.
    const bool l3 = (report[0] & 0x40u) != 0;
    const bool r3 = (report[0] & 0x80u) != 0;
    const bool combo = focused && l3 && r3;
    if (combo && !prev_sticks_combo_)
    {
        if (active_.load(std::memory_order_acquire))
        {
            exit_requested_ = true;
        }
        else
        {
            enter_requested_.store(true, std::memory_order_release);
        }
    }
    prev_sticks_combo_ = combo;

    if (!active_.load(std::memory_order_acquire) || !focused)
    {
        return;
    }

    const auto pressed_digital = [&](uint8_t mask) -> bool {
        return (report[0] & mask) != 0 && (prev_pad_report_[0] & mask) == 0;
    };
    const auto pressed_analog = [&](unsigned idx) -> bool {
        return report[idx] > 128 && prev_pad_report_[idx] <= 128;
    };

    // Xbox report[0] bits: 0=Up, 1=Down, 2=Left, 3=Right, 4=Start, 5=Back, 6=LS, 7=RS
    // Xbox report[2..7]: 2=A, 3=B, 4=X, 5=Y, 6=Black(RB), 7=White(LB)
    if (pressed_analog(2)) // A / Cross -> Take Photo
    {
        capture_requested_ = true;
    }
    if (pressed_analog(3)) // B / Circle -> Exit
    {
        exit_requested_ = true;
    }
    if (pressed_analog(4)) // X / Square -> Auto-Focus Car
    {
        autofocus_car_locked();
    }
    if (pressed_analog(5)) // Y / Triangle -> Toggle Free / Orbit
    {
        toggle_camera_mode_locked();
    }
    if (pressed_digital(0x20u)) // Back / View / Touchpad -> Hide UI
    {
        ui_hidden_ = !ui_hidden_;
    }
    if (pressed_digital(0x80u) && !l3) // R3 alone -> Reset camera
    {
        reset_camera_locked();
    }
    if (pressed_analog(7)) // LB / L1 -> Previous tab
    {
        active_tab_ = (active_tab_ + k_tab_count - 1) % k_tab_count;
        selected_row_ = 0;
        ui_hidden_ = false;
    }
    if (pressed_analog(6)) // RB / R1 -> Next tab
    {
        active_tab_ = (active_tab_ + 1) % k_tab_count;
        selected_row_ = 0;
        ui_hidden_ = false;
    }

    if (!ui_hidden_)
    {
        const int rows = row_count_for_tab(active_tab_);
        if (pressed_digital(0x01u)) // D-pad Up
        {
            selected_row_ = (selected_row_ + rows - 1) % rows;
        }
        if (pressed_digital(0x02u)) // D-pad Down
        {
            selected_row_ = (selected_row_ + 1) % rows;
        }

        const bool left_down = (report[0] & 0x04u) != 0;
        const bool right_down = (report[0] & 0x08u) != 0;
        const int dir = (right_down ? 1 : 0) - (left_down ? 1 : 0);
        const uint64_t now = SDL_GetTicks();
        if (dir != 0)
        {
            if (dir != held_adj_dir_)
            {
                adjust_selected_locked(dir, false);
                held_adj_dir_ = dir;
                next_adj_ms_ = now + 320;
            }
            else if (now >= next_adj_ms_)
            {
                adjust_selected_locked(dir, false);
                next_adj_ms_ = now + 75;
            }
        }
        else
        {
            held_adj_dir_ = 0;
        }
    }
}

void PhotoMode::mask_guest_input(std::array<uint8_t, 18>& report) const
{
    if (active_.load(std::memory_order_acquire))
    {
        report.fill(0);
        return;
    }
    const uint64_t now = SDL_GetTicks();
    std::lock_guard guard(lock_);
    if (exit_mask_until_ms_ != 0 && now < exit_mask_until_ms_)
    {
        report.fill(0);
    }
}

void PhotoMode::begin_session(const std::array<float, 16>& orig_view,
                              const std::array<float, 16>& orig_proj,
                              const std::array<float, 16>& orig_proj980,
                              const std::array<float, 16>& car_world,
                              bool has_car_world,
                              float scene_aspect)
{
    std::lock_guard guard(lock_);

    orig_view_ = orig_view;
    orig_proj_ = orig_proj;
    orig_proj980_ = orig_proj980;
    scene_aspect_ = (scene_aspect > 0.5f && std::isfinite(scene_aspect)) ? scene_aspect : (4.0f / 3.0f);

    XMFLOAT4X4 vm(orig_view.data());
    const XMMATRIX v_mat = XMLoadFloat4x4(&vm);
    const XMMATRIX inv_v_mat = XMMatrixInverse(nullptr, v_mat);
    XMFLOAT4X4 ivm{};
    if (!XMMatrixIsNaN(inv_v_mat) && !XMMatrixIsInfinite(inv_v_mat))
    {
        XMStoreFloat4x4(&ivm, inv_v_mat);
        std::memcpy(orig_inv_view_.data(), &ivm, sizeof(ivm));
    }
    else
    {
        orig_inv_view_ = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    }

    z_sign_ = (orig_proj[11] < 0.0f) ? -1.0f : 1.0f;

    const std::array<float, 3> r_init = normalize3({orig_inv_view_[0], orig_inv_view_[1], orig_inv_view_[2]}, {1, 0, 0});
    const std::array<float, 3> u_init = normalize3({orig_inv_view_[4], orig_inv_view_[5], orig_inv_view_[6]}, {0, 1, 0});
    const std::array<float, 3> f_init = normalize3(
        {z_sign_ * orig_inv_view_[8], z_sign_ * orig_inv_view_[9], z_sign_ * orig_inv_view_[10]}, {0, 0, 1});

    cross_sign_ = (dot3(cross3(u_init, f_init), r_init) >= 0.0f) ? 1.0f : -1.0f;

    const float yaw = std::atan2(f_init[0], f_init[2]);
    const float pitch = std::asin(std::clamp(f_init[1], -0.9995f, 0.9995f));

    const std::array<float, 3> world_up{0.0f, 1.0f, 0.0f};
    const std::array<float, 3> r0 = normalize3(scale3(cross3(world_up, f_init), cross_sign_), r_init);
    const std::array<float, 3> u0 = normalize3(scale3(cross3(f_init, r0), cross_sign_), u_init);
    const float roll = std::atan2(dot3(r_init, u0), dot3(r_init, r0));

    float fov_deg = 56.0f;
    if (std::fabs(orig_proj[5]) > 1e-4f && std::fabs(orig_proj[11]) > 1e-4f)
    {
        const float fov_rad = 2.0f * std::atan(std::fabs(orig_proj[11] / orig_proj[5]));
        if (std::isfinite(fov_rad))
        {
            fov_deg = std::clamp(fov_rad * k_rad_to_deg, k_fov_min, k_fov_max);
        }
    }
    orig_fov_deg_ = fov_deg;

    initial_pose_ = {};
    initial_pose_.eye = {orig_inv_view_[12], orig_inv_view_[13], orig_inv_view_[14]};
    initial_pose_.yaw = yaw;
    initial_pose_.pitch = pitch;
    initial_pose_.roll = std::clamp(roll * k_rad_to_deg, -k_roll_max, k_roll_max);
    initial_pose_.fov_deg = fov_deg;

    has_car_ = has_car_world &&
               std::isfinite(car_world[12]) && std::isfinite(car_world[13]) && std::isfinite(car_world[14]);
    if (has_car_)
    {
        car_center_ = {car_world[12], car_world[13] + 0.65f, car_world[14]};
    }
    else
    {
        car_center_ = add3(initial_pose_.eye, scale3(f_init, 5.5f));
    }

    const std::array<float, 3> to_eye = sub3(initial_pose_.eye, car_center_);
    const float dist = std::clamp(length3(to_eye), 2.0f, 30.0f);
    const std::array<float, 3> dir_from_car = normalize3(to_eye, scale3(f_init, -1.0f));
    initial_pose_.target = car_center_;
    initial_pose_.orbit_distance = dist;
    initial_pose_.orbit_yaw = std::atan2(dir_from_car[0], dir_from_car[2]);
    initial_pose_.orbit_pitch = std::asin(std::clamp(dir_from_car[1], -0.85f, 0.85f));
    initial_pose_.orbit_height = 0.0f;

    cam_mode_ = PhotoCameraMode::free_cam;
    cur_pose_ = initial_pose_;
    target_pose_ = initial_pose_;
    focus_distance_ = std::clamp(dist, k_focus_min, k_focus_max);

    exit_requested_ = false;
    capture_requested_ = false;
    ui_hidden_ = false;
    mouse_dragging_camera_ = false;
    mouse_dragging_slider_ = false;
    mouse_dx_ = mouse_dy_ = mouse_wheel_ = 0.0f;
    keys_.clear();
    held_adj_dir_ = 0;

    rebuild_render_state_locked();
    cached_state_.active = true;
    active_.store(true, std::memory_order_release);
}

void PhotoMode::end_session()
{
    std::lock_guard guard(lock_);
    active_.store(false, std::memory_order_release);
    enter_requested_.store(false, std::memory_order_release);
    exit_requested_ = false;
    capture_requested_ = false;
    mouse_dragging_camera_ = false;
    mouse_dragging_slider_ = false;
    keys_.clear();
    cached_state_.active = false;
    // Brief 220ms mask after exit so releasing Esc/B/L3+R3 doesn't trigger game pause or back.
    exit_mask_until_ms_ = SDL_GetTicks() + 220;
}

void PhotoMode::reset_camera_locked()
{
    target_pose_ = initial_pose_;
    cur_pose_ = initial_pose_;
}

void PhotoMode::reset_all_settings_locked()
{
    reset_camera_locked();
    cam_mode_ = PhotoCameraMode::free_cam;
    move_speed_ = 1.0f;
    dof_mode_ = PhotoDofMode::auto_car;
    focus_distance_ = std::clamp(initial_pose_.orbit_distance, k_focus_min, k_focus_max);
    aperture_fstop_ = 2.8f;
    bokeh_intensity_ = 1.0f;
    preset_ = PhotoFilterPreset::none;
    exposure_ev_ = 0.0f;
    contrast_ = 1.0f;
    saturation_ = 1.0f;
    temperature_ = 0.0f;
    vignette_ = 0.0f;
    grain_ = 0.0f;
    grid_mode_ = PhotoGridMode::off;
    letterbox_ = PhotoLetterboxMode::off;
    hide_game_hud_ = true;
}

void PhotoMode::autofocus_car_locked()
{
    const float dist = length3(sub3(cur_pose_.eye, car_center_));
    if (std::isfinite(dist) && dist > 0.2f)
    {
        focus_distance_ = std::clamp(dist, k_focus_min, k_focus_max);
        dof_mode_ = PhotoDofMode::manual;
    }
    else
    {
        dof_mode_ = PhotoDofMode::auto_car;
    }
}

void PhotoMode::toggle_camera_mode_locked()
{
    if (cam_mode_ == PhotoCameraMode::free_cam)
    {
        cam_mode_ = PhotoCameraMode::orbit_car;
        const std::array<float, 3> pivot = {car_center_[0], car_center_[1] + target_pose_.orbit_height, car_center_[2]};
        const std::array<float, 3> to_eye = sub3(cur_pose_.eye, pivot);
        const float dist = std::clamp(length3(to_eye), 1.8f, 38.0f);
        const std::array<float, 3> dir = normalize3(to_eye, {0.0f, 0.2f, 1.0f});
        target_pose_.orbit_distance = cur_pose_.orbit_distance = dist;
        target_pose_.orbit_yaw = cur_pose_.orbit_yaw = std::atan2(dir[0], dir[2]);
        target_pose_.orbit_pitch = cur_pose_.orbit_pitch = std::asin(std::clamp(dir[1], -0.45f, 1.25f));
    }
    else
    {
        cam_mode_ = PhotoCameraMode::free_cam;
        target_pose_.eye = cur_pose_.eye;
        target_pose_.yaw = cur_pose_.yaw;
        target_pose_.pitch = cur_pose_.pitch;
    }
}

void PhotoMode::adjust_selected_locked(int dir, bool fine)
{
    const float scale = fine ? 0.25f : 1.0f;
    if (active_tab_ == 0)
    {
        switch (selected_row_)
        {
        case 0: toggle_camera_mode_locked(); break;
        case 1: target_pose_.fov_deg = std::clamp(target_pose_.fov_deg + dir * 2.0f * scale, k_fov_min, k_fov_max); break;
        case 2: target_pose_.roll = std::clamp(target_pose_.roll + dir * 1.0f * scale, -k_roll_max, k_roll_max); break;
        case 3: move_speed_ = std::clamp(move_speed_ + dir * 0.25f * scale, 0.25f, 3.0f); break;
        case 4: reset_camera_locked(); break;
        default: break;
        }
    }
    else if (active_tab_ == 1)
    {
        switch (selected_row_)
        {
        case 0:
            dof_mode_ = PhotoDofMode((int(dof_mode_) + dir + int(PhotoDofMode::count)) % int(PhotoDofMode::count));
            break;
        case 1:
        {
            dof_mode_ = PhotoDofMode::manual;
            const float norm = std::clamp(focus_to_norm(focus_distance_) + dir * 0.025f * scale, 0.0f, 1.0f);
            focus_distance_ = norm_to_focus(norm);
            break;
        }
        case 2:
        {
            const int idx = std::clamp(fstop_index(aperture_fstop_) + dir, 0, int(k_fstops.size()) - 1);
            aperture_fstop_ = k_fstops[size_t(idx)];
            break;
        }
        case 3:
            bokeh_intensity_ = std::clamp(bokeh_intensity_ + dir * 0.10f * scale, 0.30f, 2.00f);
            break;
        default: break;
        }
    }
    else if (active_tab_ == 2)
    {
        switch (selected_row_)
        {
        case 0:
            preset_ = PhotoFilterPreset((int(preset_) + dir + int(PhotoFilterPreset::count)) % int(PhotoFilterPreset::count));
            break;
        case 1: exposure_ev_ = std::clamp(exposure_ev_ + dir * 0.15f * scale, -3.0f, 3.0f); break;
        case 2: contrast_ = std::clamp(contrast_ + dir * 0.05f * scale, 0.50f, 1.60f); break;
        case 3: saturation_ = std::clamp(saturation_ + dir * 0.05f * scale, 0.0f, 1.80f); break;
        case 4: temperature_ = std::clamp(temperature_ + dir * 0.08f * scale, -1.0f, 1.0f); break;
        case 5: vignette_ = std::clamp(vignette_ + dir * 0.08f * scale, 0.0f, 1.0f); break;
        case 6: grain_ = std::clamp(grain_ + dir * 0.08f * scale, 0.0f, 1.0f); break;
        default: break;
        }
    }
    else if (active_tab_ == 3)
    {
        switch (selected_row_)
        {
        case 0:
            grid_mode_ = PhotoGridMode((int(grid_mode_) + dir + int(PhotoGridMode::count)) % int(PhotoGridMode::count));
            break;
        case 1:
            letterbox_ = PhotoLetterboxMode((int(letterbox_) + dir + int(PhotoLetterboxMode::count)) % int(PhotoLetterboxMode::count));
            break;
        case 2:
            hide_game_hud_ = !hide_game_hud_;
            break;
        case 3:
            reset_all_settings_locked();
            break;
        default: break;
        }
    }
}

void PhotoMode::set_slider_normalized_locked(int tab, int row, float norm)
{
    const float n = std::clamp(norm, 0.0f, 1.0f);
    if (tab == 0)
    {
        if (row == 1) target_pose_.fov_deg = k_fov_min + n * (k_fov_max - k_fov_min);
        else if (row == 2) target_pose_.roll = -k_roll_max + n * (2.0f * k_roll_max);
        else if (row == 3) move_speed_ = 0.25f + n * 2.75f;
    }
    else if (tab == 1)
    {
        if (row == 1)
        {
            dof_mode_ = PhotoDofMode::manual;
            focus_distance_ = norm_to_focus(n);
        }
        else if (row == 2)
        {
            const int idx = std::clamp(int(std::lround(n * float(k_fstops.size() - 1))), 0, int(k_fstops.size()) - 1);
            aperture_fstop_ = k_fstops[size_t(idx)];
        }
        else if (row == 3)
        {
            bokeh_intensity_ = 0.30f + n * 1.70f;
        }
    }
    else if (tab == 2)
    {
        if (row == 1) exposure_ev_ = -3.0f + n * 6.0f;
        else if (row == 2) contrast_ = 0.50f + n * 1.10f;
        else if (row == 3) saturation_ = n * 1.80f;
        else if (row == 4) temperature_ = -1.0f + n * 2.0f;
        else if (row == 5) vignette_ = n;
        else if (row == 6) grain_ = n;
    }
}

bool PhotoMode::row_is_slider_locked(int tab, int row) const
{
    if (tab == 0) return row >= 1 && row <= 3;
    if (tab == 1) return row >= 1 && row <= 3;
    if (tab == 2) return row >= 1 && row <= 6;
    return false;
}

float PhotoMode::slider_normalized_locked(int tab, int row) const
{
    if (tab == 0)
    {
        if (row == 1) return (target_pose_.fov_deg - k_fov_min) / (k_fov_max - k_fov_min);
        if (row == 2) return (target_pose_.roll + k_roll_max) / (2.0f * k_roll_max);
        if (row == 3) return (move_speed_ - 0.25f) / 2.75f;
    }
    else if (tab == 1)
    {
        if (row == 1) return focus_to_norm(focus_distance_);
        if (row == 2) return float(fstop_index(aperture_fstop_)) / float(k_fstops.size() - 1);
        if (row == 3) return (bokeh_intensity_ - 0.30f) / 1.70f;
    }
    else if (tab == 2)
    {
        if (row == 1) return (exposure_ev_ + 3.0f) / 6.0f;
        if (row == 2) return (contrast_ - 0.50f) / 1.10f;
        if (row == 3) return saturation_ / 1.80f;
        if (row == 4) return (temperature_ + 1.0f) * 0.5f;
        if (row == 5) return vignette_;
        if (row == 6) return grain_;
    }
    return 0.0f;
}

std::string PhotoMode::row_label_locked(int tab, int row) const
{
    if (tab == 0)
    {
        switch (row)
        {
        case 0: return "Camera Mode";
        case 1: return "Focal Length";
        case 2: return "Camera Roll";
        case 3: return "Move Speed";
        case 4: return "Reset Camera";
        default: return "";
        }
    }
    if (tab == 1)
    {
        switch (row)
        {
        case 0: return "Depth of Field";
        case 1: return "Focus Distance";
        case 2: return "Aperture";
        case 3: return "Bokeh Strength";
        default: return "";
        }
    }
    if (tab == 2)
    {
        switch (row)
        {
        case 0: return "Color Filter";
        case 1: return "Exposure";
        case 2: return "Contrast";
        case 3: return "Saturation";
        case 4: return "Temperature";
        case 5: return "Vignette";
        case 6: return "Film Grain";
        default: return "";
        }
    }
    switch (row)
    {
    case 0: return "Grid Overlay";
    case 1: return "Letterbox";
    case 2: return "Hide Game HUD";
    case 3: return "Reset All";
    default: return "";
    }
}

std::string PhotoMode::row_value_locked(int tab, int row) const
{
    char buf[64]{};
    if (tab == 0)
    {
        switch (row)
        {
        case 0: return cam_mode_ == PhotoCameraMode::free_cam ? "Free Cam" : "Orbit Car";
        case 1:
        {
            const float mm = 12.0f / std::tan(0.5f * target_pose_.fov_deg * k_deg_to_rad);
            std::snprintf(buf, sizeof(buf), "%.0f mm (%.0f\xB0)", mm, target_pose_.fov_deg);
            return buf;
        }
        case 2:
        {
            const float r = std::fabs(target_pose_.roll) < 0.5f ? 0.0f : target_pose_.roll;
            std::snprintf(buf, sizeof(buf), r == 0.0f ? "0\xB0" : "%+.0f\xB0", r);
            return buf;
        }
        case 3:
            std::snprintf(buf, sizeof(buf), "%.2fx", move_speed_);
            return buf;
        case 4: return "[R]";
        default: return "";
        }
    }
    if (tab == 1)
    {
        switch (row)
        {
        case 0: return dof_mode_name(dof_mode_);
        case 1:
            std::snprintf(buf, sizeof(buf), "%.1f m", focus_distance_);
            return buf;
        case 2:
            std::snprintf(buf, sizeof(buf), "f/%.1f", aperture_fstop_);
            return buf;
        case 3:
            std::snprintf(buf, sizeof(buf), "%.0f%%", bokeh_intensity_ * 100.0f);
            return buf;
        default: return "";
        }
    }
    if (tab == 2)
    {
        switch (row)
        {
        case 0: return preset_name(preset_);
        case 1:
        {
            const float ev = std::fabs(exposure_ev_) < 0.005f ? 0.0f : exposure_ev_;
            std::snprintf(buf, sizeof(buf), "%+.2f EV", ev);
            return buf;
        }
        case 2:
            std::snprintf(buf, sizeof(buf), "%.2f", contrast_);
            return buf;
        case 3:
            std::snprintf(buf, sizeof(buf), "%.0f%%", saturation_ * 100.0f);
            return buf;
        case 4:
        {
            const float temp = std::fabs(temperature_ * 100.0f) < 0.5f ? 0.0f : temperature_ * 100.0f;
            std::snprintf(buf, sizeof(buf), temp == 0.0f ? "0" : "%+.0f", temp);
            return buf;
        }
        case 5:
            std::snprintf(buf, sizeof(buf), "%.0f%%", vignette_ * 100.0f);
            return buf;
        case 6:
            std::snprintf(buf, sizeof(buf), "%.0f%%", grain_ * 100.0f);
            return buf;
        default: return "";
        }
    }
    switch (row)
    {
    case 0: return grid_mode_name(grid_mode_);
    case 1: return letterbox_name(letterbox_);
    case 2: return hide_game_hud_ ? "On" : "Off";
    case 3: return "[Shift+R]";
    default: return "";
    }
}

bool PhotoMode::hit_test_ui_locked(float lx, float ly, bool is_click, bool is_drag)
{
    if (!renderer_)
    {
        return false;
    }

    const int rows = row_count_for_tab(active_tab_);
    const float panel_h = k_tab_h + k_panel_pad * 2.0f + float(rows) * k_row_h + 34.0f;
    const SDL_FRect panel_r = ui_rect(renderer_, {k_panel_x, k_panel_y, k_panel_w, panel_h}, 0.0f);

    if (is_drag && mouse_dragging_slider_)
    {
        const SDL_FRect track = ui_rect(
            renderer_, {k_panel_x + 10.0f, 0.0f, k_panel_w - 20.0f, 10.0f}, 0.0f);
        const float norm = (track.w > 1.0f) ? ((lx - track.x) / track.w) : 0.0f;
        set_slider_normalized_locked(active_tab_, selected_row_, norm);
        return true;
    }

    if (lx < panel_r.x || lx > panel_r.x + panel_r.w || ly < panel_r.y || ly > panel_r.y + panel_r.h)
    {
        return false;
    }

    if (!is_click)
    {
        return true;
    }

    // Check tabs at top of panel.
    const float tab_w = k_panel_w / float(k_tab_count);
    for (int t = 0; t < k_tab_count; ++t)
    {
        const SDL_FRect tr = ui_rect(renderer_, {k_panel_x + float(t) * tab_w, k_panel_y, tab_w, k_tab_h}, 0.0f);
        if (lx >= tr.x && lx <= tr.x + tr.w && ly >= tr.y && ly <= tr.y + tr.h)
        {
            active_tab_ = t;
            selected_row_ = 0;
            return true;
        }
    }

    // Check parameter rows.
    const float rows_y0 = k_panel_y + k_tab_h + k_panel_pad;
    for (int r = 0; r < rows; ++r)
    {
        const SDL_FRect rr = ui_rect(renderer_, {k_panel_x + 4.0f, rows_y0 + float(r) * k_row_h, k_panel_w - 8.0f, k_row_h - 2.0f}, 0.0f);
        if (ly >= rr.y && ly <= rr.y + rr.h)
        {
            selected_row_ = r;
            if (row_is_slider_locked(active_tab_, r))
            {
                const SDL_FRect track = ui_rect(renderer_, {k_panel_x + 10.0f, 0.0f, k_panel_w - 20.0f, 10.0f}, 0.0f);
                const float norm = (track.w > 1.0f) ? ((lx - track.x) / track.w) : 0.0f;
                set_slider_normalized_locked(active_tab_, r, norm);
                mouse_dragging_slider_ = true;
            }
            else
            {
                adjust_selected_locked(+1, false);
            }
            return true;
        }
    }

    // Check "Take Photo" shutter button at bottom of panel.
    const float btn_y = rows_y0 + float(rows) * k_row_h + 4.0f;
    const SDL_FRect btn_r = ui_rect(renderer_, {k_panel_x + 10.0f, btn_y, k_panel_w - 20.0f, 24.0f}, 0.0f);
    if (lx >= btn_r.x && lx <= btn_r.x + btn_r.w && ly >= btn_r.y && ly <= btn_r.y + btn_r.h)
    {
        capture_requested_ = true;
        return true;
    }

    return true;
}

bool PhotoMode::update(float dt, bool& out_capture_requested)
{
    std::lock_guard guard(lock_);
    out_capture_requested = false;

    if (!active_.load(std::memory_order_acquire) || exit_requested_)
    {
        return false;
    }

    dt = std::clamp(dt, 0.001f, 0.05f);

    if (capture_requested_)
    {
        capture_requested_ = false;
        out_capture_requested = true;
    }

    // Gather movement & look inputs from keyboard, mouse, and gamepad.
    const float pad_lx = focused_ ? deadzone_axis(read_axis(pad_report_, 0)) : 0.0f;
    const float pad_ly = focused_ ? deadzone_axis(read_axis(pad_report_, 1)) : 0.0f;
    const float pad_rx = focused_ ? deadzone_axis(read_axis(pad_report_, 2)) : 0.0f;
    const float pad_ry = focused_ ? deadzone_axis(read_axis(pad_report_, 3)) : 0.0f;
    const float pad_lt = focused_ ? float(pad_report_[8]) / 255.0f : 0.0f;
    const float pad_rt = focused_ ? float(pad_report_[9]) / 255.0f : 0.0f;

    const auto key_held = [&](SDL_Keycode k) -> bool {
        return focused_ && keys_.find(k) != keys_.end();
    };

    float move_fwd = pad_ly + (key_held(SDLK_W) ? 1.0f : 0.0f) - (key_held(SDLK_S) ? 1.0f : 0.0f);
    float move_right = pad_lx + (key_held(SDLK_D) ? 1.0f : 0.0f) - (key_held(SDLK_A) ? 1.0f : 0.0f);
    float move_up = (pad_rt - pad_lt) + (key_held(SDLK_E) || key_held(SDLK_PAGEUP) ? 1.0f : 0.0f)
                                      - (key_held(SDLK_Q) || key_held(SDLK_PAGEDOWN) ? 1.0f : 0.0f);

    float look_yaw = pad_rx * 2.1f * dt;
    float look_pitch = pad_ry * 1.6f * dt;

    if (ui_hidden_)
    {
        look_yaw += ((key_held(SDLK_RIGHT) ? 1.0f : 0.0f) - (key_held(SDLK_LEFT) ? 1.0f : 0.0f)) * 1.8f * dt;
        look_pitch += ((key_held(SDLK_UP) ? 1.0f : 0.0f) - (key_held(SDLK_DOWN) ? 1.0f : 0.0f)) * 1.4f * dt;
    }

    if (mouse_dx_ != 0.0f || mouse_dy_ != 0.0f)
    {
        look_yaw += mouse_dx_ * 0.0042f;
        look_pitch -= mouse_dy_ * 0.0042f;
        mouse_dx_ = 0.0f;
        mouse_dy_ = 0.0f;
    }

    if (mouse_wheel_ != 0.0f)
    {
        target_pose_.fov_deg = std::clamp(target_pose_.fov_deg - mouse_wheel_ * 2.5f, k_fov_min, k_fov_max);
        mouse_wheel_ = 0.0f;
    }

    const float roll_input = (key_held(SDLK_X) ? 1.0f : 0.0f) - (key_held(SDLK_Z) ? 1.0f : 0.0f);
    if (roll_input != 0.0f)
    {
        const float roll_rate = alt_held_ ? 12.0f : 38.0f;
        target_pose_.roll = std::clamp(target_pose_.roll + roll_input * roll_rate * dt, -k_roll_max, k_roll_max);
    }

    const float speed_mod = shift_held_ ? 3.0f : (alt_held_ ? 0.25f : 1.0f);
    const float base_speed = 9.0f * move_speed_ * speed_mod;

    if (cam_mode_ == PhotoCameraMode::free_cam)
    {
        // Note: cross_sign accounts for camera horizontal basis direction so moving mouse/stick right always turns visually right!
        target_pose_.yaw += look_yaw * cross_sign_;
        target_pose_.pitch = std::clamp(target_pose_.pitch + look_pitch, -1.48f, 1.48f);

        const float cy = std::cos(target_pose_.yaw);
        const float sy = std::sin(target_pose_.yaw);
        const float cp = std::cos(target_pose_.pitch);
        const float sp = std::sin(target_pose_.pitch);
        const std::array<float, 3> fwd{cp * sy, sp, cp * cy};
        const std::array<float, 3> right = normalize3(scale3(cross3({0.0f, 1.0f, 0.0f}, fwd), cross_sign_), {1, 0, 0});

        const std::array<float, 3> delta = add3(
            add3(scale3(fwd, move_fwd * base_speed * dt), scale3(right, move_right * base_speed * dt)),
            {0.0f, move_up * base_speed * 0.85f * dt, 0.0f});
        target_pose_.eye = add3(target_pose_.eye, delta);

        // Keep free camera within a generous sphere around initial capture so user never gets lost.
        const std::array<float, 3> from_orig = sub3(target_pose_.eye, initial_pose_.eye);
        const float dist = length3(from_orig);
        if (dist > k_max_camera_travel)
        {
            target_pose_.eye = add3(initial_pose_.eye, scale3(from_orig, k_max_camera_travel / dist));
        }

        const float a_pos = damp_alpha(14.0f, dt);
        const float a_rot = damp_alpha(18.0f, dt);
        for (int i = 0; i < 3; ++i)
        {
            cur_pose_.eye[i] += (target_pose_.eye[i] - cur_pose_.eye[i]) * a_pos;
        }
        cur_pose_.yaw += wrap_angle_diff(target_pose_.yaw, cur_pose_.yaw) * a_rot;
        cur_pose_.pitch += (target_pose_.pitch - cur_pose_.pitch) * a_rot;
    }
    else
    {
        // Orbit Car mode: smoothly orbit around player car.
        target_pose_.orbit_yaw -= (look_yaw + move_right * 1.5f * dt) * cross_sign_;
        target_pose_.orbit_pitch = std::clamp(target_pose_.orbit_pitch - look_pitch, -0.35f, 1.32f);
        target_pose_.orbit_distance = std::clamp(target_pose_.orbit_distance - move_fwd * base_speed * 0.65f * dt, 1.8f, 38.0f);
        target_pose_.orbit_height = std::clamp(target_pose_.orbit_height + move_up * 2.5f * speed_mod * dt, -1.0f, 4.5f);

        const float a = damp_alpha(14.0f, dt);
        cur_pose_.orbit_yaw += wrap_angle_diff(target_pose_.orbit_yaw, cur_pose_.orbit_yaw) * a;
        cur_pose_.orbit_pitch += (target_pose_.orbit_pitch - cur_pose_.orbit_pitch) * a;
        cur_pose_.orbit_distance += (target_pose_.orbit_distance - cur_pose_.orbit_distance) * a;
        cur_pose_.orbit_height += (target_pose_.orbit_height - cur_pose_.orbit_height) * a;

        const std::array<float, 3> pivot{car_center_[0], car_center_[1] + cur_pose_.orbit_height, car_center_[2]};
        const float cp = std::cos(cur_pose_.orbit_pitch);
        const float sp = std::sin(cur_pose_.orbit_pitch);
        const float cy = std::cos(cur_pose_.orbit_yaw);
        const float sy = std::sin(cur_pose_.orbit_yaw);
        const std::array<float, 3> offset{
            cur_pose_.orbit_distance * cp * sy,
            cur_pose_.orbit_distance * sp,
            cur_pose_.orbit_distance * cp * cy};
        cur_pose_.eye = add3(pivot, offset);

        const std::array<float, 3> look_dir = normalize3(sub3(pivot, cur_pose_.eye), {0, 0, 1});
        cur_pose_.yaw = std::atan2(look_dir[0], look_dir[2]);
        cur_pose_.pitch = std::asin(std::clamp(look_dir[1], -0.9995f, 0.9995f));
    }

    const float a_lens = damp_alpha(14.0f, dt);
    cur_pose_.roll += (target_pose_.roll - cur_pose_.roll) * a_lens;
    cur_pose_.fov_deg += (target_pose_.fov_deg - cur_pose_.fov_deg) * a_lens;

    rebuild_render_state_locked();
    return true;
}

void PhotoMode::rebuild_render_state_locked()
{
    const float cy = std::cos(cur_pose_.yaw);
    const float sy = std::sin(cur_pose_.yaw);
    const float cp = std::cos(cur_pose_.pitch);
    const float sp = std::sin(cur_pose_.pitch);
    const std::array<float, 3> fwd{cp * sy, sp, cp * cy};
    const std::array<float, 3> r0 = normalize3(scale3(cross3({0.0f, 1.0f, 0.0f}, fwd), cross_sign_), {1, 0, 0});
    const std::array<float, 3> u0 = normalize3(scale3(cross3(fwd, r0), cross_sign_), {0, 1, 0});

    const float roll_rad = cur_pose_.roll * k_deg_to_rad;
    const float cr = std::cos(roll_rad);
    const float sr = std::sin(roll_rad);
    const std::array<float, 3> r = add3(scale3(r0, cr), scale3(u0, sr));
    const std::array<float, 3> u = add3(scale3(r0, -sr), scale3(u0, cr));
    const std::array<float, 3> z_axis = scale3(fwd, z_sign_);

    std::array<float, 16> inv_v{
        r[0], r[1], r[2], 0.0f,
        u[0], u[1], u[2], 0.0f,
        z_axis[0], z_axis[1], z_axis[2], 0.0f,
        cur_pose_.eye[0], cur_pose_.eye[1], cur_pose_.eye[2], 1.0f};

    XMFLOAT4X4 ivm(inv_v.data());
    const XMMATRIX v_mat = XMMatrixInverse(nullptr, XMLoadFloat4x4(&ivm));
    std::array<float, 16> view_arr = orig_view_;
    if (!XMMatrixIsNaN(v_mat) && !XMMatrixIsInfinite(v_mat))
    {
        XMFLOAT4X4 vm{};
        XMStoreFloat4x4(&vm, v_mat);
        std::memcpy(view_arr.data(), &vm, sizeof(vm));
    }

    const float cot_orig = 1.0f / std::tan(0.5f * orig_fov_deg_ * k_deg_to_rad);
    const float cot_new = 1.0f / std::tan(0.5f * cur_pose_.fov_deg * k_deg_to_rad);
    const float fov_scale = std::clamp(cot_new / (std::max)(cot_orig, 1e-4f), 0.15f, 8.0f);

    std::array<float, 16> proj = orig_proj_;
    std::array<float, 16> proj980 = orig_proj980_;
    for (int col = 0; col < 4; ++col)
    {
        proj[0 + col] *= fov_scale;
        proj[4 + col] *= fov_scale;
        proj980[0 + col] *= fov_scale;
        proj980[4 + col] *= fov_scale;
    }

    const bool pose_moved =
        length3(sub3(cur_pose_.eye, initial_pose_.eye)) > 1e-4f ||
        std::fabs(wrap_angle_diff(cur_pose_.yaw, initial_pose_.yaw)) > 1e-4f ||
        std::fabs(cur_pose_.pitch - initial_pose_.pitch) > 1e-4f ||
        std::fabs(cur_pose_.roll - initial_pose_.roll) > 1e-3f ||
        std::fabs(cur_pose_.fov_deg - initial_pose_.fov_deg) > 1e-3f;

    cached_state_.active = true;
    cached_state_.camera_modified = pose_moved;
    cached_state_.view = pose_moved ? view_arr : orig_view_;
    cached_state_.inv_view = pose_moved ? inv_v : orig_inv_view_;
    cached_state_.projection = pose_moved ? proj : orig_proj_;
    cached_state_.proj980 = pose_moved ? proj980 : orig_proj980_;
    cached_state_.fov_scale = pose_moved ? fov_scale : 1.0f;
    cached_state_.fov_deg = cur_pose_.fov_deg;

    cached_state_.dof_mode = dof_mode_;
    cached_state_.focus_distance = focus_distance_;
    cached_state_.aperture_fstop = aperture_fstop_;
    cached_state_.bokeh_intensity = bokeh_intensity_;

    cached_state_.preset = preset_;
    cached_state_.exposure_ev = exposure_ev_;
    cached_state_.contrast = contrast_;
    cached_state_.saturation = saturation_;
    cached_state_.temperature = temperature_;
    cached_state_.vignette = vignette_;
    cached_state_.grain = grain_;

    cached_state_.letterbox = letterbox_;
    cached_state_.hide_game_hud = hide_game_hud_;
}

PhotoRenderState PhotoMode::render_state() const
{
    std::lock_guard guard(lock_);
    return cached_state_;
}

void PhotoMode::notify_photo_saved(const std::string& filename)
{
    std::lock_guard guard(lock_);
    const uint64_t now = SDL_GetTicks();
    flash_start_ms_ = now;
    toast_until_ms_ = now + 3500;
    toast_text_ = "Photo saved: " + filename;
    toast_error_ = false;
}

void PhotoMode::notify_photo_failed(const std::string& reason)
{
    std::lock_guard guard(lock_);
    const uint64_t now = SDL_GetTicks();
    toast_until_ms_ = now + 4000;
    toast_text_ = "Save failed: " + reason;
    toast_error_ = true;
}

std::string PhotoMode::capture_png(SDL_Renderer* renderer, float paper_white_nits, bool hdr_output)
{
    const auto properties = SDL_GetRendererProperties(renderer);
    const auto override_dir = SDL_GetStringProperty(properties, "sgt.photo_directory", "");
    const auto base = sgt::host::cache_utf8();
    if (!base)
    {
        throw std::runtime_error("Cannot locate the photograph directory");
    }
    const std::filesystem::path directory = *override_dir
        ? std::filesystem::u8path(override_dir)
        : (std::filesystem::u8path(base) / "userdata" / "photos");
    std::filesystem::create_directories(directory);

    const std::string filename = timestamp_filename();
    const std::filesystem::path full_path = directory / filename;

    if (SDL_Window* win = SDL_GetRenderWindow(renderer))
    {
        int pw = 0, ph = 0;
        if ((SDL_GetWindowFlags(win) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) ||
            !SDL_GetWindowSizeInPixels(win, &pw, &ph) || pw < 2 || ph < 2)
        {
            throw std::runtime_error("Readback skipped: window is minimized or unavailable");
        }
    }

    std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> raw(
        SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface);
    if (!raw)
    {
        throw std::runtime_error(std::string("Readback failed: ") + SDL_GetError());
    }

    if (raw->format == SDL_PIXELFORMAT_RGBA64_FLOAT)
    {
        // Convert linear FP16 scRGB backbuffer to clean 8-bit sRGB PNG.
        const int w = raw->w;
        const int h = raw->h;
        std::vector<uint8_t> rgba(size_t(w) * size_t(h) * 4u);
        const float white_scale = hdr_output ? (std::max)(paper_white_nits / 80.0f, 1.0f) : 1.0f;
        for (int y = 0; y < h; ++y)
        {
            const auto* src = reinterpret_cast<const uint16_t*>(
                static_cast<const uint8_t*>(raw->pixels) + size_t(y) * size_t(raw->pitch));
            uint8_t* dst = rgba.data() + size_t(y) * size_t(w) * 4u;
            for (int x = 0; x < w; ++x)
            {
                float r = (std::max)(DirectX::PackedVector::XMConvertHalfToFloat(src[4 * x + 0]) / white_scale, 0.0f);
                float g = (std::max)(DirectX::PackedVector::XMConvertHalfToFloat(src[4 * x + 1]) / white_scale, 0.0f);
                float b = (std::max)(DirectX::PackedVector::XMConvertHalfToFloat(src[4 * x + 2]) / white_scale, 0.0f);
                // Soft highlight rolloff for pixels above SDR white so HDR speculars stay crisp in SDR PNG.
                const float peak = (std::max)(r, (std::max)(g, b));
                if (peak > 1.0f)
                {
                    const float knee = 0.88f;
                    const float over = peak - knee;
                    const float comp = knee + (1.0f - knee) * (over / (over + (1.0f - knee)));
                    const float s = comp / peak;
                    r *= s;
                    g *= s;
                    b *= s;
                }
                dst[4 * x + 0] = uint8_t(std::lround(srgb_encode_channel(r) * 255.0f));
                dst[4 * x + 1] = uint8_t(std::lround(srgb_encode_channel(g) * 255.0f));
                dst[4 * x + 2] = uint8_t(std::lround(srgb_encode_channel(b) * 255.0f));
                dst[4 * x + 3] = 255u;
            }
        }
        std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> sdr(
            SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_RGBA32, rgba.data(), w * 4), SDL_DestroySurface);
        if (!sdr || !SDL_SavePNG(sdr.get(), full_path.u8string().c_str()))
        {
            throw std::runtime_error(std::string("PNG write failed: ") + SDL_GetError());
        }
    }
    else
    {
        if (!SDL_SavePNG(raw.get(), full_path.u8string().c_str()))
        {
            throw std::runtime_error(std::string("PNG write failed: ") + SDL_GetError());
        }
    }

    SDL_SetStringProperty(properties, "sgt.last_photo", full_path.u8string().c_str());
    std::printf("Photo Mode capture saved: %s\n", full_path.u8string().c_str());
    return filename;
}

void PhotoMode::draw_overlay(SDL_Renderer* renderer, bool capturing_clean_photo)
{
    if (!renderer || capturing_clean_photo)
    {
        return;
    }

    // Snapshot UI state quickly under lock.
    bool ui_hidden = false;
    int active_tab = 0;
    int selected_row = 0;
    int rows = 0;
    PhotoGridMode grid_mode = PhotoGridMode::off;
    PhotoLetterboxMode letterbox = PhotoLetterboxMode::off;
    float scene_aspect = 4.0f / 3.0f;
    float fov_deg = 56.0f;
    float aperture = 2.8f;
    float exposure_ev = 0.0f;
    PhotoCameraMode cam_mode = PhotoCameraMode::free_cam;
    uint64_t flash_start_ms = 0;
    uint64_t toast_until_ms = 0;
    std::string toast_text;
    bool toast_error = false;
    struct RowDisplay
    {
        std::string label;
        std::string value;
        bool slider = false;
        float norm = 0.0f;
    };
    std::vector<RowDisplay> row_items;
    {
        std::lock_guard guard(lock_);
        if (!active_.load(std::memory_order_acquire))
        {
            return;
        }
        ui_hidden = ui_hidden_;
        active_tab = active_tab_;
        selected_row = selected_row_;
        rows = row_count_for_tab(active_tab_);
        grid_mode = grid_mode_;
        letterbox = letterbox_;
        scene_aspect = scene_aspect_;
        fov_deg = cur_pose_.fov_deg;
        aperture = aperture_fstop_;
        exposure_ev = exposure_ev_;
        cam_mode = cam_mode_;
        flash_start_ms = flash_start_ms_;
        toast_until_ms = toast_until_ms_;
        toast_text = toast_text_;
        toast_error = toast_error_;
        row_items.reserve(size_t(rows));
        for (int r = 0; r < rows; ++r)
        {
            row_items.push_back({
                row_label_locked(active_tab_, r),
                row_value_locked(active_tab_, r),
                row_is_slider_locked(active_tab_, r),
                slider_normalized_locked(active_tab_, r)});
        }
    }

    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

    // 1. Composition Grid Overlay (respects active letterbox bars, hidden during clean PNG capture).
    if (grid_mode != PhotoGridMode::off)
    {
        float y0 = 0.0f, y1 = 480.0f;
        const float lb_aspect = letterbox == PhotoLetterboxMode::cinema_239 ? 2.39f
                              : letterbox == PhotoLetterboxMode::wide_169 ? (16.0f / 9.0f) : 0.0f;
        if (lb_aspect > scene_aspect + 0.01f)
        {
            const float vis = scene_aspect / lb_aspect;
            const float bar = 0.5f * (1.0f - vis) * 480.0f;
            y0 = bar;
            y1 = 480.0f - bar;
        }
        const float h = y1 - y0;
        SDL_SetRenderDrawColor(renderer, 255, 255, 255, 80);
        if (grid_mode == PhotoGridMode::thirds || grid_mode == PhotoGridMode::golden)
        {
            const float f1 = grid_mode == PhotoGridMode::thirds ? (1.0f / 3.0f) : 0.381966f;
            const float f2 = 1.0f - f1;
            const float x1 = 640.0f * f1;
            const float x2 = 640.0f * f2;
            const float gy1 = y0 + h * f1;
            const float gy2 = y0 + h * f2;
            SDL_RenderLine(renderer, x1, y0, x1, y1);
            SDL_RenderLine(renderer, x2, y0, x2, y1);
            SDL_RenderLine(renderer, 0.0f, gy1, 640.0f, gy1);
            SDL_RenderLine(renderer, 0.0f, gy2, 640.0f, gy2);
        }
        else if (grid_mode == PhotoGridMode::crosshair)
        {
            const float cx = 320.0f;
            const float cy = 0.5f * (y0 + y1);
            SDL_RenderLine(renderer, cx - 22.0f, cy, cx - 5.0f, cy);
            SDL_RenderLine(renderer, cx + 5.0f, cy, cx + 22.0f, cy);
            SDL_RenderLine(renderer, cx, cy - 22.0f, cx, cy - 5.0f);
            SDL_RenderLine(renderer, cx, cy + 5.0f, cx, cy + 22.0f);
            SDL_FRect center_box{cx - 2.0f, cy - 2.0f, 4.0f, 4.0f};
            SDL_RenderRect(renderer, &center_box);
        }
    }

    if (!ui_hidden)
    {
        // 2. Subtle camera viewfinder corner brackets.
        SDL_SetRenderDrawColor(renderer, 225, 238, 255, 110);
        const float m = 10.0f, len = 14.0f;
        SDL_RenderLine(renderer, m, m, m + len, m);
        SDL_RenderLine(renderer, m, m, m, m + len);
        SDL_RenderLine(renderer, 640.0f - m, m, 640.0f - m - len, m);
        SDL_RenderLine(renderer, 640.0f - m, m, 640.0f - m, m + len);
        SDL_RenderLine(renderer, m, 480.0f - m, m + len, 480.0f - m);
        SDL_RenderLine(renderer, m, 480.0f - m, m, 480.0f - m - len);
        SDL_RenderLine(renderer, 640.0f - m, 480.0f - m, 640.0f - m - len, 480.0f - m);
        SDL_RenderLine(renderer, 640.0f - m, 480.0f - m, 640.0f - m, 480.0f - m - len);

        // 3. Top status badge (PHOTO MODE + live lens readout).
        modern_panel(renderer, {k_panel_x, 12.0f, k_panel_w, 24.0f}, false, 0.88f, 0.0f);
        modern_text(renderer, u"PHOTO MODE", k_panel_x + 10.0f, 17.5f, 11.0f, 0x5be3f5, 0.98f, 0.0f);
        const std::string mode_tag = cam_mode == PhotoCameraMode::free_cam ? "FREE CAM" : "ORBIT CAR";
        const float tag_w = modern_text_width(renderer, to_u16(mode_tag), 9.5f);
        modern_text(renderer, to_u16(mode_tag), k_panel_x + k_panel_w - tag_w - 10.0f, 18.5f, 9.5f, 0xb9cce0, 0.95f, 0.0f);

        // Top-right compact EXIF readout pill.
        char exif[64]{};
        const float mm = 12.0f / std::tan(0.5f * fov_deg * k_deg_to_rad);
        std::snprintf(exif, sizeof(exif), "%.0fmm   f/%.1f   %+.1f EV", mm, aperture, exposure_ev);
        const std::u16string exif_u16 = to_u16(exif);
        const float exif_w = modern_text_width(renderer, exif_u16, 10.0f) + 20.0f;
        modern_panel(renderer, {626.0f - exif_w, 12.0f, exif_w, 24.0f}, false, 0.82f, 640.0f);
        modern_text(renderer, exif_u16, 626.0f - exif_w + 10.0f, 18.0f, 10.0f, 0xe8f2fc, 0.95f, 640.0f);

        // 4. Left parameter sidebar panel.
        const float panel_h = k_tab_h + k_panel_pad * 2.0f + float(rows) * k_row_h + 34.0f;
        modern_panel(renderer, {k_panel_x, k_panel_y, k_panel_w, panel_h}, false, 0.88f, 0.0f);

        // Category tabs.
        const float tab_w = k_panel_w / float(k_tab_count);
        for (int t = 0; t < k_tab_count; ++t)
        {
            const bool is_sel = (t == active_tab);
            const SDL_FRect tr{k_panel_x + float(t) * tab_w + 2.0f, k_panel_y + 2.0f, tab_w - 4.0f, k_tab_h - 3.0f};
            if (is_sel)
            {
                modern_panel(renderer, tr, true, 0.95f, 0.0f);
            }
            const std::u16string tstr = to_u16(tab_name(t));
            const float tw = modern_text_width(renderer, tstr, 8.5f);
            modern_text(renderer, tstr, tr.x + (tr.w - tw) * 0.5f, tr.y + 4.5f, 8.5f,
                        is_sel ? 0xffffff : 0x8ea3ba, 0.96f, 0.0f);
        }

        // Parameter rows + sliders.
        const float rows_y0 = k_panel_y + k_tab_h + k_panel_pad;
        for (int r = 0; r < rows; ++r)
        {
            const auto& item = row_items[size_t(r)];
            const bool is_sel = (r == selected_row);
            const float ry = rows_y0 + float(r) * k_row_h;
            if (is_sel)
            {
                modern_panel(renderer, {k_panel_x + 5.0f, ry, k_panel_w - 10.0f, k_row_h - 3.0f}, true, 0.78f, 0.0f);
            }

            const std::u16string lbl = to_u16(item.label);
            const std::u16string val = to_u16(item.value);
            const float val_w = modern_text_width(renderer, val, 9.5f);
            modern_text(renderer, lbl, k_panel_x + 11.0f, ry + 4.0f, 9.5f,
                        is_sel ? 0xffffff : 0xc5d4e6, 0.96f, 0.0f);
            modern_text(renderer, val, k_panel_x + k_panel_w - val_w - 11.0f, ry + 4.0f, 9.5f,
                        is_sel ? 0x6beeff : 0x9ec0de, 0.96f, 0.0f);

            if (item.slider)
            {
                const float bar_x = k_panel_x + 11.0f;
                const float bar_y = ry + 19.0f;
                const float bar_w = k_panel_w - 22.0f;
                const float bar_h = 4.0f;
                SDL_SetRenderDrawColor(renderer, 34, 48, 68, 220);
                const SDL_FRect track{bar_x, bar_y, bar_w, bar_h};
                render_ui_fill(renderer, &track, 0.0f);

                const float fill_w = std::clamp(item.norm, 0.0f, 1.0f) * bar_w;
                SDL_SetRenderDrawColor(renderer, is_sel ? 85 : 64, is_sel ? 225 : 168, is_sel ? 245 : 210, 240);
                const SDL_FRect fill{bar_x, bar_y, fill_w, bar_h};
                render_ui_fill(renderer, &fill, 0.0f);

                SDL_SetRenderDrawColor(renderer, 255, 255, 255, is_sel ? 255 : 200);
                const SDL_FRect knob{bar_x + fill_w - 2.5f, bar_y - 2.0f, 5.0f, bar_h + 4.0f};
                render_ui_fill(renderer, &knob, 0.0f);
            }
        }

        // Shutter action button at bottom of sidebar.
        const float btn_y = rows_y0 + float(rows) * k_row_h + 4.0f;
        modern_panel(renderer, {k_panel_x + 10.0f, btn_y, k_panel_w - 20.0f, 24.0f}, true, 0.92f, 0.0f);
        const auto style = controller_prompt_style(renderer);
        const auto labels = controller_labels(style);
        const auto snap_lbl = style == PromptStyle::keyboard
            ? u"TAKE PHOTO  [Space]" : to_u16(std::string("TAKE PHOTO  [") + labels.south + "]");
        const float snap_w = modern_text_width(renderer, snap_lbl, 10.0f);
        modern_text(renderer, snap_lbl, k_panel_x + (k_panel_w - snap_w) * 0.5f, btn_y + 5.5f, 10.0f, 0xffffff, 0.98f, 0.0f);

        // 5. Bottom controls bar.
        const std::string hint = style == PromptStyle::keyboard
            ? "WASD Move  Q/E Up/Dn  Drag Look  Wheel Zoom  Z/X Roll  C Orbit  F Focus  H Hide UI  P/Esc Exit"
            : std::string("LS Move  RS Look  ") + labels.left_trigger + "/" + labels.right_trigger +
              " Up/Dn  " + labels.left_shoulder + "/" + labels.right_shoulder + " Tabs  D-Pad Adjust  " +
              labels.north + " Orbit  " + labels.west + " Focus  " + labels.south + " Snap  " + labels.east + " Exit";
        const std::u16string hint_u16 = to_u16(hint);
        const float hint_w = modern_text_width(renderer, hint_u16, 8.8f) + 22.0f;
        const float bar_x = (640.0f - hint_w) * 0.5f;
        modern_panel(renderer, {bar_x, 446.0f, hint_w, 22.0f}, false, 0.84f, 320.0f);
        modern_text(renderer, hint_u16, bar_x + 11.0f, 451.5f, 8.8f, 0xd8e6f5, 0.94f, 320.0f);
    }

    // 6. Camera shutter flash animation (0.24s smooth fade).
    const uint64_t now = SDL_GetTicks();
    if (flash_start_ms != 0 && now >= flash_start_ms && (now - flash_start_ms) < 240)
    {
        const float t = float(now - flash_start_ms) / 240.0f;
        const float alpha = (1.0f - t) * (1.0f - t) * 0.85f;
        SDL_SetRenderDrawColor(renderer, 255, 255, 255, uint8_t(std::clamp(alpha * 255.0f, 0.0f, 255.0f)));
        SDL_RenderFillRect(renderer, nullptr);
    }

    // 7. Saved-photo toast banner (bottom-right).
    if (toast_until_ms != 0 && now < toast_until_ms && !toast_text.empty())
    {
        const float fade = (toast_until_ms - now < 500) ? (float(toast_until_ms - now) / 500.0f) : 1.0f;
        const std::u16string t_u16 = to_u16(toast_text);
        const float tw = modern_text_width(renderer, t_u16, 9.5f) + 22.0f;
        modern_panel(renderer, {626.0f - tw, 416.0f, tw, 24.0f}, !toast_error, 0.90f * fade, 640.0f);
        modern_text(renderer, t_u16, 626.0f - tw + 11.0f, 422.0f, 9.5f,
                    toast_error ? 0xff8a8a : 0x9ef7b2, 0.98f * fade, 640.0f);
    }
}

} // namespace sgt::host
