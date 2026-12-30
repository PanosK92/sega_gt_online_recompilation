#include "qol/paint_studio.h"
#include "app/graphics_settings.h"
#include "app/package_paths.h"
#include "render/controller_icons.h"
#include "render/ui_layout.h"
#include "render/ui_text.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace sgt::host
{
namespace
{

constexpr uint64_t k_garage_window_ms = 260;
constexpr uint64_t k_shop_window_ms = 350;

// Logical 640x480 sidebar geometry (left-anchored at anchor = 0).
constexpr float k_panel_x = 14.0f;
constexpr float k_panel_y = 42.0f;
constexpr float k_panel_w = 232.0f;
constexpr float k_swatch_h = 24.0f;
constexpr float k_row_h = 27.0f;
constexpr float k_panel_pad = 7.0f;
constexpr int k_row_count = 8;

struct PaintSwatch
{
    const char* name;
    float hue_deg;
    float sat;
    float val;
};

constexpr std::array<PaintSwatch, 12> k_swatches{{
    {"Pearl White", 210.0f, 0.04f, 0.96f},
    {"Obsidian Black", 220.0f, 0.08f, 0.09f},
    {"Rosso Corsa", 2.0f, 0.90f, 0.86f},
    {"Championship Blue", 216.0f, 0.88f, 0.82f},
    {"British Racing Green", 148.0f, 0.78f, 0.36f},
    {"Solar Yellow", 48.0f, 0.94f, 0.95f},
    {"Burnt Orange", 22.0f, 0.92f, 0.88f},
    {"Midnight Purple", 276.0f, 0.72f, 0.42f},
    {"Liquid Silver", 212.0f, 0.08f, 0.78f},
    {"Gunmetal", 215.0f, 0.14f, 0.36f},
    {"Mint Teal", 172.0f, 0.72f, 0.76f},
    {"Magenta Pearl", 322.0f, 0.82f, 0.80f},
}};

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

void hsv_to_rgb(float h_deg, float s, float v, float& r, float& g, float& b)
{
    float h = std::fmod(h_deg, 360.0f);
    if (h < 0.0f)
    {
        h += 360.0f;
    }
    s = std::clamp(s, 0.0f, 1.0f);
    v = std::clamp(v, 0.0f, 1.0f);
    const float c = v * s;
    const float x = c * (1.0f - std::fabs(std::fmod(h / 60.0f, 2.0f) - 1.0f));
    const float m = v - c;
    float r1 = 0.0f, g1 = 0.0f, b1 = 0.0f;
    if (h < 60.0f)       { r1 = c; g1 = x; b1 = 0.0f; }
    else if (h < 120.0f) { r1 = x; g1 = c; b1 = 0.0f; }
    else if (h < 180.0f) { r1 = 0.0f; g1 = c; b1 = x; }
    else if (h < 240.0f) { r1 = 0.0f; g1 = x; b1 = c; }
    else if (h < 300.0f) { r1 = x; g1 = 0.0f; b1 = c; }
    else                 { r1 = c; g1 = 0.0f; b1 = x; }
    r = std::clamp(r1 + m, 0.0f, 1.0f);
    g = std::clamp(g1 + m, 0.0f, 1.0f);
    b = std::clamp(b1 + m, 0.0f, 1.0f);
}

const char* finish_name(PaintFinish f)
{
    switch (f)
    {
    case PaintFinish::gloss:       return "Factory Gloss";
    case PaintFinish::metallic:    return "Metallic";
    case PaintFinish::pearlescent: return "Pearlescent";
    case PaintFinish::candy:       return "Candy Flake";
    case PaintFinish::satin:       return "Satin";
    case PaintFinish::matte:       return "Matte";
    case PaintFinish::chrome:      return "Chrome";
    default:                       return "Metallic";
    }
}

std::string format_credits(uint32_t credits)
{
    std::string digits = std::to_string(credits);
    std::string out;
    out.reserve(digits.size() + digits.size() / 3 + 2);
    out.push_back('$');
    const size_t n = digits.size();
    for (size_t i = 0; i < n; ++i)
    {
        if (i > 0 && (n - i) % 3 == 0)
        {
            out.push_back(',');
        }
        out.push_back(digits[i]);
    }
    return out;
}

int16_t read_axis(const std::array<uint8_t, 18>& r, unsigned idx)
{
    int16_t v = 0;
    std::memcpy(&v, r.data() + 10 + idx * 2, 2);
    return v;
}

std::filesystem::path paint_storage_path()
{
    return cache_directory() / "userdata" / "custom_paints.ini";
}

} // namespace

PaintStudio::PaintStudio()
{
    std::lock_guard guard(lock_);
    apply_finish_defaults(draft_, PaintFinish::metallic);
    load_locked();
}

void PaintStudio::attach_renderer(SDL_Renderer* renderer)
{
    std::lock_guard guard(lock_);
    renderer_ = renderer;
    if (renderer_)
    {
        enabled_.store(renderer_custom_paint_studio(renderer_), std::memory_order_release);
    }
    refresh_resolved_cache_locked();
}

void PaintStudio::set_enabled(bool enabled)
{
    enabled_.store(enabled, std::memory_order_release);
    if (!enabled)
    {
        std::lock_guard guard(lock_);
        if (open_.load(std::memory_order_acquire))
        {
            close_locked();
        }
        refresh_resolved_cache_locked();
    }
    else
    {
        std::lock_guard guard(lock_);
        refresh_resolved_cache_locked();
    }
}

bool PaintStudio::enabled() const
{
    return enabled_.load(std::memory_order_acquire);
}

bool PaintStudio::is_open() const
{
    return open_.load(std::memory_order_acquire);
}

bool PaintStudio::can_open() const
{
    if (!enabled_.load(std::memory_order_acquire))
    {
        return false;
    }
    std::lock_guard guard(lock_);
    if (current_model_ >= 175u)
    {
        return false;
    }
    const uint64_t now = SDL_GetTicks();
    return garage_eligible_ms_ != 0 && now >= garage_eligible_ms_ && (now - garage_eligible_ms_) <= k_garage_window_ms;
}

void PaintStudio::update_garage_context(bool eligible_garage_ui, uint16_t slot, uint16_t model, uint32_t balance_units, uint64_t now_ms)
{
    std::lock_guard guard(lock_);
    const bool car_changed = (slot != current_slot_ || model != current_model_);
    if (eligible_garage_ui)
    {
        garage_eligible_ms_ = now_ms;
    }
    current_slot_ = slot;
    current_model_ = model;
    if (pending_debit_units_ == 0)
    {
        balance_units_ = balance_units;
    }
    if (car_changed)
    {
        if (open_.load(std::memory_order_acquire))
        {
            close_locked();
        }
        refresh_resolved_cache_locked();
    }
}

void PaintStudio::update_shop_suppression(uint64_t now_ms)
{
    std::lock_guard guard(lock_);
    shop_suppress_ms_ = now_ms;
    if (open_.load(std::memory_order_acquire))
    {
        close_locked();
    }
}

void PaintStudio::set_race_slot_car(uint32_t race_slot, bool is_garage_car, uint16_t garage_slot, uint16_t model)
{
    if (race_slot >= race_slots_.size())
    {
        return;
    }
    std::lock_guard guard(lock_);
    auto& binding = race_slots_[race_slot];
    const bool next_active = is_garage_car && model < 175u;
    const uint16_t next_slot = next_active ? garage_slot : 0u;
    const uint16_t next_model = next_active ? model : 0xffffu;
    if (binding.active != next_active || binding.garage_slot != next_slot || binding.model != next_model)
    {
        binding.active = next_active;
        binding.garage_slot = next_slot;
        binding.model = next_model;
        refresh_resolved_cache_locked();
    }
}

void PaintStudio::clear_race_slots()
{
    std::lock_guard guard(lock_);
    bool changed = false;
    for (auto& binding : race_slots_)
    {
        if (binding.active)
        {
            binding = {};
            changed = true;
        }
    }
    if (changed)
    {
        refresh_resolved_cache_locked();
    }
}

uint32_t PaintStudio::consume_pending_debit_units()
{
    std::lock_guard guard(lock_);
    const uint32_t debit = pending_debit_units_;
    pending_debit_units_ = 0;
    return debit;
}

void PaintStudio::apply_finish_defaults(CustomPaint& p, PaintFinish finish)
{
    p.finish = finish;
    switch (finish)
    {
    case PaintFinish::gloss:
        p.metallic = 0.08f;
        p.roughness = 0.08f;
        p.clear_coat = 1.00f;
        break;
    case PaintFinish::metallic:
        p.metallic = 0.62f;
        p.roughness = 0.16f;
        p.clear_coat = 1.00f;
        break;
    case PaintFinish::pearlescent:
        p.metallic = 0.48f;
        p.roughness = 0.11f;
        p.clear_coat = 1.00f;
        break;
    case PaintFinish::candy:
        p.metallic = 0.82f;
        p.roughness = 0.10f;
        p.clear_coat = 1.00f;
        break;
    case PaintFinish::satin:
        p.metallic = 0.25f;
        p.roughness = 0.34f;
        p.clear_coat = 0.20f;
        break;
    case PaintFinish::matte:
        p.metallic = 0.04f;
        p.roughness = 0.66f;
        p.clear_coat = 0.00f;
        break;
    case PaintFinish::chrome:
        p.metallic = 0.98f;
        p.roughness = 0.05f;
        p.clear_coat = 0.90f;
        break;
    default:
        break;
    }
}

ResolvedPaint PaintStudio::resolve_from_paint(const CustomPaint& p)
{
    ResolvedPaint out{};
    out.active = true;
    hsv_to_rgb(p.hue_deg, p.saturation, p.value, out.r, out.g, out.b);
    out.amb_r = out.r * 0.42f;
    out.amb_g = out.g * 0.42f;
    out.amb_b = out.b * 0.42f;

    out.metallic = std::clamp(p.metallic, 0.0f, 1.0f);
    out.roughness = std::clamp(p.roughness, 0.04f, 0.85f);
    out.clear_coat = std::clamp(p.clear_coat, 0.0f, 1.0f);
    out.clear_coat_roughness = (p.finish == PaintFinish::matte) ? 0.36f
                             : (p.finish == PaintFinish::satin) ? 0.20f
                             : (0.025f + (1.0f - out.clear_coat) * 0.12f);

    if (p.finish == PaintFinish::pearlescent)
    {
        // Pearlescent flip tint shifted +52 deg in hue for specular sheen.
        float pr = 1.0f, pg = 1.0f, pb = 1.0f;
        hsv_to_rgb(p.hue_deg + 52.0f, std::clamp(p.saturation * 0.85f + 0.15f, 0.0f, 1.0f), 0.96f, pr, pg, pb);
        out.spec_r = pr;
        out.spec_g = pg;
        out.spec_b = pb;
    }
    else if (p.finish == PaintFinish::chrome)
    {
        out.spec_r = 0.35f + out.r * 0.65f;
        out.spec_g = 0.35f + out.g * 0.65f;
        out.spec_b = 0.35f + out.b * 0.65f;
    }
    else if (p.finish == PaintFinish::matte)
    {
        out.spec_r = out.r * 0.25f;
        out.spec_g = out.g * 0.25f;
        out.spec_b = out.b * 0.25f;
    }
    else
    {
        const float tint = out.metallic * 0.55f;
        out.spec_r = (1.0f - tint) + out.r * tint;
        out.spec_g = (1.0f - tint) + out.g * tint;
        out.spec_b = (1.0f - tint) + out.b * tint;
    }
    return out;
}

void PaintStudio::refresh_resolved_cache_locked()
{
    cached_garage_paint_ = {};
    cached_race_paints_.fill({});
    if (!enabled_.load(std::memory_order_acquire))
    {
        return;
    }
    if (open_.load(std::memory_order_acquire) && preview_active_)
    {
        cached_garage_paint_ = resolve_from_paint(draft_);
    }
    else if (current_model_ < 175u)
    {
        const auto it = saved_paints_.find({current_slot_, current_model_});
        if (it != saved_paints_.end())
        {
            cached_garage_paint_ = resolve_from_paint(it->second);
        }
    }
    for (size_t i = 0; i < race_slots_.size(); ++i)
    {
        const auto& b = race_slots_[i];
        if (b.active && b.model < 175u)
        {
            const auto it = saved_paints_.find({b.garage_slot, b.model});
            if (it != saved_paints_.end())
            {
                cached_race_paints_[i] = resolve_from_paint(it->second);
            }
        }
    }
}

ResolvedPaint PaintStudio::resolve_paint_for_draw(uint32_t scene_id, uint32_t car_owner, uint32_t race_model_id) const
{
    if (!enabled_.load(std::memory_order_acquire))
    {
        return {};
    }
    std::lock_guard guard(lock_);
    if (scene_id < 3u)
    {
        if (car_owner != 0u)
        {
            return {};
        }
        const uint64_t now = SDL_GetTicks();
        if (shop_suppress_ms_ != 0 && now >= shop_suppress_ms_ && (now - shop_suppress_ms_) <= k_shop_window_ms)
        {
            return {};
        }
        return cached_garage_paint_;
    }
    if (car_owner >= race_slots_.size())
    {
        return {};
    }
    const auto& b = race_slots_[car_owner];
    if (!b.active || (race_model_id < 175u && uint32_t(b.model) != race_model_id))
    {
        return {};
    }
    return cached_race_paints_[car_owner];
}

void PaintStudio::load_locked()
{
    saved_paints_.clear();
    std::ifstream in(paint_storage_path());
    if (!in)
    {
        return;
    }
    std::string line;
    while (std::getline(in, line))
    {
        if (line.empty() || line[0] == '#' || line[0] == ';')
        {
            continue;
        }
        std::istringstream ss(line);
        std::string tag;
        uint32_t slot = 0, model = 0;
        int finish = 0;
        CustomPaint p{};
        if (ss >> tag >> slot >> model >> p.hue_deg >> p.saturation >> p.value >> finish >> p.metallic >> p.roughness >> p.clear_coat)
        {
            if (tag == "paint" && slot < 351u && model < 175u)
            {
                p.hue_deg = std::fmod(std::fmod(p.hue_deg, 360.0f) + 360.0f, 360.0f);
                p.saturation = std::clamp(p.saturation, 0.0f, 1.0f);
                p.value = std::clamp(p.value, 0.0f, 1.0f);
                p.finish = PaintFinish(std::clamp(finish, 0, int(PaintFinish::count) - 1));
                p.metallic = std::clamp(p.metallic, 0.0f, 1.0f);
                p.roughness = std::clamp(p.roughness, 0.04f, 0.85f);
                p.clear_coat = std::clamp(p.clear_coat, 0.0f, 1.0f);
                saved_paints_[{uint16_t(slot), uint16_t(model)}] = p;
            }
        }
    }
}

void PaintStudio::save_locked() const
{
    const auto path = paint_storage_path();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::trunc);
    if (!out)
    {
        return;
    }
    out << "# Sega GT Online custom car paints (slot model hue sat val finish metallic roughness clear_coat)\n";
    for (const auto& [key, p] : saved_paints_)
    {
        out << "paint " << key.slot << " " << key.model << " "
            << p.hue_deg << " " << p.saturation << " " << p.value << " "
            << int(p.finish) << " " << p.metallic << " " << p.roughness << " " << p.clear_coat << "\n";
    }
}

void PaintStudio::open_locked()
{
    if (current_model_ >= 175u)
    {
        return;
    }
    const auto it = saved_paints_.find({current_slot_, current_model_});
    if (it != saved_paints_.end())
    {
        draft_ = it->second;
        selected_swatch_ = -1;
    }
    else
    {
        // Start with a clean vibrant Championship Blue metallic preview so the player sees live paint immediately.
        draft_.hue_deg = k_swatches[3].hue_deg;
        draft_.saturation = k_swatches[3].sat;
        draft_.value = k_swatches[3].val;
        apply_finish_defaults(draft_, PaintFinish::metallic);
        selected_swatch_ = 3;
    }
    preview_active_ = true;
    selected_row_ = 0;
    mouse_dragging_slider_ = false;
    dragging_row_ = -1;
    open_.store(true, std::memory_order_release);
    refresh_resolved_cache_locked();
}

void PaintStudio::close_locked()
{
    open_.store(false, std::memory_order_release);
    preview_active_ = false;
    mouse_dragging_slider_ = false;
    dragging_row_ = -1;
    refresh_resolved_cache_locked();
}

void PaintStudio::set_toast_locked(const std::string& text, bool is_error)
{
    toast_text_ = text;
    toast_error_ = is_error;
    toast_until_ms_ = SDL_GetTicks() + 2600;
}

void PaintStudio::apply_current_paint_locked()
{
    if (current_model_ >= 175u)
    {
        return;
    }
    const uint32_t credits = balance_units_ / 100u;
    if (credits < k_respray_cost_credits)
    {
        set_toast_locked("Need " + format_credits(k_respray_cost_credits) + " (have " + format_credits(credits) + ")", true);
        return;
    }
    balance_units_ = (balance_units_ >= k_respray_cost_units) ? (balance_units_ - k_respray_cost_units) : 0u;
    pending_debit_units_ += k_respray_cost_units;
    saved_paints_[{current_slot_, current_model_}] = draft_;
    preview_active_ = true;
    save_locked();
    refresh_resolved_cache_locked();
    set_toast_locked("Paint applied! (-" + format_credits(k_respray_cost_credits) + ")", false);
}

void PaintStudio::restore_factory_locked()
{
    if (current_model_ >= 175u)
    {
        return;
    }
    saved_paints_.erase({current_slot_, current_model_});
    preview_active_ = false;
    save_locked();
    refresh_resolved_cache_locked();
    set_toast_locked("Factory paint restored (Free)", false);
}

void PaintStudio::adjust_selected_locked(int delta, bool fine)
{
    if (delta == 0)
    {
        return;
    }
    preview_active_ = true;
    const float step = fine ? 0.01f : 0.04f;
    switch (selected_row_)
    {
    case 0: // Finish preset
    {
        const int n = int(PaintFinish::count);
        const int next = ((int(draft_.finish) + delta) % n + n) % n;
        apply_finish_defaults(draft_, PaintFinish(next));
        break;
    }
    case 1: // Quick Swatch
    {
        const int n = int(k_swatches.size());
        selected_swatch_ = (selected_swatch_ < 0)
            ? (delta > 0 ? 0 : n - 1)
            : ((selected_swatch_ + delta) % n + n) % n;
        draft_.hue_deg = k_swatches[size_t(selected_swatch_)].hue_deg;
        draft_.saturation = k_swatches[size_t(selected_swatch_)].sat;
        draft_.value = k_swatches[size_t(selected_swatch_)].val;
        break;
    }
    case 2: // Hue
        selected_swatch_ = -1;
        draft_.hue_deg = std::fmod(draft_.hue_deg + float(delta) * (fine ? 2.0f : 8.0f) + 360.0f, 360.0f);
        break;
    case 3: // Saturation
        selected_swatch_ = -1;
        draft_.saturation = std::clamp(draft_.saturation + float(delta) * step, 0.0f, 1.0f);
        break;
    case 4: // Brightness
        selected_swatch_ = -1;
        draft_.value = std::clamp(draft_.value + float(delta) * step, 0.04f, 1.0f);
        break;
    case 5: // Metallic
        draft_.metallic = std::clamp(draft_.metallic + float(delta) * step, 0.0f, 1.0f);
        break;
    case 6: // Roughness
        draft_.roughness = std::clamp(draft_.roughness + float(delta) * step, 0.04f, 0.85f);
        break;
    case 7: // Clear Coat
        draft_.clear_coat = std::clamp(draft_.clear_coat + float(delta) * step, 0.0f, 1.0f);
        break;
    default:
        break;
    }
    refresh_resolved_cache_locked();
}

bool PaintStudio::hit_test_ui_locked(float lx, float ly, bool click, bool drag)
{
    if (!renderer_)
    {
        return false;
    }
    auto map_rect = [&](SDL_FRect r) -> SDL_FRect
    {
        return ui_rect(renderer_, r, 0.0f);
    };
    auto in_rect = [&](const SDL_FRect& r) -> bool
    {
        return lx >= r.x && lx <= (r.x + r.w) && ly >= r.y && ly <= (r.y + r.h);
    };

    const float swatches_y = k_panel_y + k_panel_pad;
    const float rows_y0 = swatches_y + k_swatch_h + 6.0f;

    if (drag && mouse_dragging_slider_ && dragging_row_ >= 2 && dragging_row_ < k_row_count)
    {
        const SDL_FRect bar = map_rect({k_panel_x + 11.0f, rows_y0 + float(dragging_row_) * k_row_h + 17.0f, k_panel_w - 22.0f, 8.0f});
        const float norm = std::clamp((lx - bar.x) / (std::max)(1.0f, bar.w), 0.0f, 1.0f);
        preview_active_ = true;
        switch (dragging_row_)
        {
        case 2: selected_swatch_ = -1; draft_.hue_deg = norm * 359.9f; break;
        case 3: selected_swatch_ = -1; draft_.saturation = norm; break;
        case 4: selected_swatch_ = -1; draft_.value = 0.04f + norm * 0.96f; break;
        case 5: draft_.metallic = norm; break;
        case 6: draft_.roughness = 0.04f + norm * 0.81f; break;
        case 7: draft_.clear_coat = norm; break;
        default: break;
        }
        refresh_resolved_cache_locked();
        return true;
    }

    if (!click)
    {
        return false;
    }

    // Swatch palette strip clicks.
    const float sw_w = (k_panel_w - 20.0f) / float(k_swatches.size());
    for (int i = 0; i < int(k_swatches.size()); ++i)
    {
        const SDL_FRect sr = map_rect({k_panel_x + 10.0f + float(i) * sw_w + 1.0f, swatches_y + 2.0f, sw_w - 2.0f, k_swatch_h - 4.0f});
        if (in_rect(sr))
        {
            selected_swatch_ = i;
            selected_row_ = 1;
            preview_active_ = true;
            draft_.hue_deg = k_swatches[size_t(i)].hue_deg;
            draft_.saturation = k_swatches[size_t(i)].sat;
            draft_.value = k_swatches[size_t(i)].val;
            refresh_resolved_cache_locked();
            return true;
        }
    }

    // Parameter rows & slider bars.
    for (int r = 0; r < k_row_count; ++r)
    {
        const SDL_FRect rr = map_rect({k_panel_x + 5.0f, rows_y0 + float(r) * k_row_h, k_panel_w - 10.0f, k_row_h - 2.0f});
        if (in_rect(rr))
        {
            selected_row_ = r;
            if (r < 2)
            {
                const float mid = rr.x + rr.w * 0.65f;
                adjust_selected_locked(lx < mid ? -1 : +1, false);
            }
            else
            {
                mouse_dragging_slider_ = true;
                dragging_row_ = r;
                const SDL_FRect bar = map_rect({k_panel_x + 11.0f, rows_y0 + float(r) * k_row_h + 17.0f, k_panel_w - 22.0f, 8.0f});
                const float norm = std::clamp((lx - bar.x) / (std::max)(1.0f, bar.w), 0.0f, 1.0f);
                preview_active_ = true;
                switch (r)
                {
                case 2: selected_swatch_ = -1; draft_.hue_deg = norm * 359.9f; break;
                case 3: selected_swatch_ = -1; draft_.saturation = norm; break;
                case 4: selected_swatch_ = -1; draft_.value = 0.04f + norm * 0.96f; break;
                case 5: draft_.metallic = norm; break;
                case 6: draft_.roughness = 0.04f + norm * 0.81f; break;
                case 7: draft_.clear_coat = norm; break;
                default: break;
                }
                refresh_resolved_cache_locked();
            }
            return true;
        }
    }

    // Apply Paint ($1,500) button.
    const float apply_y = rows_y0 + float(k_row_count) * k_row_h + 6.0f;
    const SDL_FRect apply_rect = map_rect({k_panel_x + 10.0f, apply_y, k_panel_w - 20.0f, 23.0f});
    if (in_rect(apply_rect))
    {
        apply_current_paint_locked();
        return true;
    }

    // Restore Factory (Free) button.
    const float restore_y = apply_y + 27.0f;
    const SDL_FRect restore_rect = map_rect({k_panel_x + 10.0f, restore_y, (k_panel_w - 24.0f) * 0.64f, 21.0f});
    if (in_rect(restore_rect))
    {
        restore_factory_locked();
        return true;
    }

    // Close button.
    const SDL_FRect close_rect = map_rect({k_panel_x + 10.0f + (k_panel_w - 24.0f) * 0.64f + 4.0f, restore_y, (k_panel_w - 24.0f) * 0.36f, 21.0f});
    if (in_rect(close_rect))
    {
        close_locked();
        return true;
    }

    return false;
}

bool PaintStudio::handle_event(const SDL_Event& event, bool photo_mode_active)
{
    if (photo_mode_active || !enabled_.load(std::memory_order_acquire))
    {
        return false;
    }

    // Toggle Paint Studio on keyboard 'K'.
    if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && event.key.key == SDLK_K &&
        (event.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)) == 0)
    {
        std::lock_guard guard(lock_);
        if (open_.load(std::memory_order_acquire))
        {
            close_locked();
            return true;
        }
        const uint64_t now = SDL_GetTicks();
        if (current_model_ < 175u && garage_eligible_ms_ != 0 && now >= garage_eligible_ms_ && (now - garage_eligible_ms_) <= k_garage_window_ms)
        {
            active_prompt_style = PromptStyle::keyboard;
            open_locked();
            return true;
        }
        return false;
    }

    if (!open_.load(std::memory_order_acquire))
    {
        return false;
    }

    std::lock_guard guard(lock_);
    if (!open_.load(std::memory_order_acquire))
    {
        return false;
    }

    if (event.type == SDL_EVENT_KEY_DOWN)
    {
        active_prompt_style = PromptStyle::keyboard;
        const bool fine = (event.key.mod & SDL_KMOD_SHIFT) != 0;
        switch (event.key.key)
        {
        case SDLK_ESCAPE:
        case SDLK_BACKSPACE:
            close_locked();
            return true;
        case SDLK_UP:
        case SDLK_W:
            selected_row_ = (selected_row_ + k_row_count - 1) % k_row_count;
            return true;
        case SDLK_DOWN:
        case SDLK_S:
            selected_row_ = (selected_row_ + 1) % k_row_count;
            return true;
        case SDLK_LEFT:
        case SDLK_A:
            adjust_selected_locked(-1, fine);
            return true;
        case SDLK_RIGHT:
        case SDLK_D:
            adjust_selected_locked(+1, fine);
            return true;
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
        case SDLK_SPACE:
            if (!event.key.repeat)
            {
                apply_current_paint_locked();
            }
            return true;
        case SDLK_R:
            if (!event.key.repeat)
            {
                restore_factory_locked();
            }
            return true;
        default:
            return true;
        }
    }

    if (event.type == SDL_EVENT_KEY_UP)
    {
        return true;
    }

    if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && event.button.button == SDL_BUTTON_LEFT)
    {
        float lx = event.button.x, ly = event.button.y;
        if (renderer_)
        {
            SDL_RenderCoordinatesFromWindow(renderer_, event.button.x, event.button.y, &lx, &ly);
        }
        hit_test_ui_locked(lx, ly, true, false);
        return true;
    }

    if (event.type == SDL_EVENT_MOUSE_BUTTON_UP)
    {
        mouse_dragging_slider_ = false;
        dragging_row_ = -1;
        return true;
    }

    if (event.type == SDL_EVENT_MOUSE_MOTION && mouse_dragging_slider_)
    {
        float lx = event.motion.x, ly = event.motion.y;
        if (renderer_)
        {
            SDL_RenderCoordinatesFromWindow(renderer_, event.motion.x, event.motion.y, &lx, &ly);
        }
        hit_test_ui_locked(lx, ly, false, true);
        return true;
    }

    return false;
}

void PaintStudio::sample_gamepad(const std::array<uint8_t, 18>& report, bool focused, bool photo_mode_active)
{
    std::lock_guard guard(lock_);
    const auto prev = prev_pad_;
    prev_pad_ = report;

    if (!focused || photo_mode_active || !enabled_.load(std::memory_order_acquire))
    {
        return;
    }

    const auto pressed_analog = [&](unsigned idx) -> bool
    {
        return report[idx] > 128 && prev[idx] <= 128;
    };

    const uint64_t now = SDL_GetTicks();

    if (!open_.load(std::memory_order_acquire))
    {
        // X (Xbox) / Square (PS5) opens Paint Studio from the Garage.
        const bool eligible = current_model_ < 175u && garage_eligible_ms_ != 0 && now >= garage_eligible_ms_ && (now - garage_eligible_ms_) <= k_garage_window_ms;
        if (eligible && pressed_analog(4))
        {
            open_locked();
        }
        return;
    }

    // Inside Paint Studio:
    if (pressed_analog(3) || pressed_analog(4)) // B/Circle or X/Square -> Close
    {
        close_locked();
        return;
    }
    if (pressed_analog(2)) // A / Cross -> Apply Paint ($1,500)
    {
        apply_current_paint_locked();
        return;
    }
    if (pressed_analog(5)) // Y / Triangle -> Restore Factory (Free)
    {
        restore_factory_locked();
        return;
    }
    if (pressed_analog(7)) // LB / L1 -> Previous Finish
    {
        selected_row_ = 0;
        adjust_selected_locked(-1, false);
        return;
    }
    if (pressed_analog(6)) // RB / R1 -> Next Finish
    {
        selected_row_ = 0;
        adjust_selected_locked(+1, false);
        return;
    }

    // D-pad / Left Stick navigation and slider adjustment with smooth repeat.
    const int16_t lx = read_axis(report, 0);
    const int16_t ly = read_axis(report, 1);
    int nav = 0;
    if ((report[0] & 0x01u) != 0 || ly > 16000) nav = -1;
    else if ((report[0] & 0x02u) != 0 || ly < -16000) nav = +1;

    int adj = 0;
    if ((report[0] & 0x04u) != 0 || lx < -16000) adj = -1;
    else if ((report[0] & 0x08u) != 0 || lx > 16000) adj = +1;

    const bool fine = report[8] > 128; // Hold LT/L2 for fine adjustment.

    if (nav != 0)
    {
        const bool edge = (nav != last_nav_dir_);
        if (edge || (now >= last_repeat_ms_ && (now - last_repeat_ms_) >= 150))
        {
            selected_row_ = (selected_row_ + k_row_count + nav) % k_row_count;
            last_repeat_ms_ = now + (edge ? 120 : 0);
        }
    }
    if (adj != 0)
    {
        const bool edge = (adj != last_adj_dir_);
        const uint64_t interval = (selected_row_ < 2) ? 190 : 45;
        if (edge || (now >= last_repeat_ms_ && (now - last_repeat_ms_) >= interval))
        {
            adjust_selected_locked(adj, fine);
            last_repeat_ms_ = now + (edge ? 110 : 0);
        }
    }
    last_nav_dir_ = nav;
    last_adj_dir_ = adj;
}

void PaintStudio::mask_guest_input(std::array<uint8_t, 18>& report, bool photo_mode_active) const
{
    if (photo_mode_active || !enabled_.load(std::memory_order_acquire))
    {
        return;
    }
    if (open_.load(std::memory_order_acquire))
    {
        report.fill(0);
        return;
    }
    if (can_open())
    {
        report[4] = 0; // Reserve X / Square for opening Paint Studio in Garage scenes.
    }
}

std::string PaintStudio::garage_hint() const
{
    if (!can_open() || open_.load(std::memory_order_acquire))
    {
        return {};
    }
    const auto style = controller_prompt_style(renderer_);
    if (style == PromptStyle::keyboard)
        return "[K] Paint Studio";
    return std::string("[") + controller_labels(style).west + "] Paint Studio";
}

void PaintStudio::draw_overlay(SDL_Renderer* renderer, bool photo_mode_active)
{
    if (!renderer || photo_mode_active || !enabled_.load(std::memory_order_acquire))
    {
        return;
    }

    const uint64_t now = SDL_GetTicks();
    bool is_open_now = false;
    CustomPaint draft{};
    bool preview_on = false;
    int selected_row = 0;
    int selected_swatch = -1;
    uint32_t balance_credits = 0;
    bool has_saved_paint = false;
    uint64_t toast_until = 0;
    std::string toast_text;
    bool toast_error = false;
    {
        std::lock_guard guard(lock_);
        is_open_now = open_.load(std::memory_order_acquire);
        draft = draft_;
        preview_on = preview_active_;
        selected_row = selected_row_;
        selected_swatch = selected_swatch_;
        balance_credits = balance_units_ / 100u;
        has_saved_paint = saved_paints_.count({current_slot_, current_model_}) > 0;
        toast_until = toast_until_ms_;
        toast_text = toast_text_;
        toast_error = toast_error_;
    }

    if (!is_open_now && !(toast_until != 0 && now < toast_until && !toast_text.empty()))
    {
        return;
    }

    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

    if (is_open_now)
    {
        // 1. Top-left title badge + live preview swatch square.
        modern_panel(renderer, {k_panel_x, 12.0f, k_panel_w, 24.0f}, false, 0.90f, 0.0f);
        modern_text(renderer, u"PAINT STUDIO", k_panel_x + 10.0f, 17.5f, 11.0f, 0x5be3f5, 0.98f, 0.0f);

        float pr = 1.0f, pg = 1.0f, pb = 1.0f;
        hsv_to_rgb(draft.hue_deg, draft.saturation, draft.value, pr, pg, pb);
        const SDL_FRect badge_swatch{k_panel_x + k_panel_w - 30.0f, 16.0f, 20.0f, 16.0f};
        if (preview_on)
        {
            SDL_SetRenderDrawColor(renderer, uint8_t(pr * 255.0f), uint8_t(pg * 255.0f), uint8_t(pb * 255.0f), 255);
            render_ui_fill(renderer, &badge_swatch, 0.0f);
        }
        else
        {
            const std::u16string stock_lbl = u"STOCK";
            const float sw = modern_text_width(renderer, stock_lbl, 8.5f);
            modern_text(renderer, stock_lbl, k_panel_x + k_panel_w - sw - 10.0f, 19.0f, 8.5f, 0xb9cce0, 0.95f, 0.0f);
        }

        // 2. Top-right Cash & Cost pill.
        const bool can_afford = balance_credits >= k_respray_cost_credits;
        const std::string cash_str = "CASH " + format_credits(balance_credits) + "   |   RESPRAY " + format_credits(k_respray_cost_credits);
        const std::u16string cash_u16 = to_u16(cash_str);
        const float cash_w = modern_text_width(renderer, cash_u16, 10.0f) + 22.0f;
        modern_panel(renderer, {626.0f - cash_w, 12.0f, cash_w, 24.0f}, false, 0.88f, 640.0f);
        modern_text(renderer, cash_u16, 626.0f - cash_w + 11.0f, 18.0f, 10.0f, can_afford ? 0x9ef7b2 : 0xff9a8a, 0.98f, 640.0f);

        // 3. Left studio panel.
        const float swatches_y = k_panel_y + k_panel_pad;
        const float rows_y0 = swatches_y + k_swatch_h + 6.0f;
        const float apply_y = rows_y0 + float(k_row_count) * k_row_h + 6.0f;
        const float restore_y = apply_y + 27.0f;
        const float panel_h = (restore_y + 21.0f + k_panel_pad) - k_panel_y;
        modern_panel(renderer, {k_panel_x, k_panel_y, k_panel_w, panel_h}, false, 0.90f, 0.0f);

        // 4. 12-color automotive swatch palette strip.
        const float sw_w = (k_panel_w - 20.0f) / float(k_swatches.size());
        for (int i = 0; i < int(k_swatches.size()); ++i)
        {
            float sr = 1.0f, sg = 1.0f, sb = 1.0f;
            hsv_to_rgb(k_swatches[size_t(i)].hue_deg, k_swatches[size_t(i)].sat, k_swatches[size_t(i)].val, sr, sg, sb);
            const SDL_FRect box{k_panel_x + 10.0f + float(i) * sw_w + 1.0f, swatches_y + 2.0f, sw_w - 2.0f, k_swatch_h - 4.0f};
            if (i == selected_swatch)
            {
                const SDL_FRect ring{box.x - 1.5f, box.y - 1.5f, box.w + 3.0f, box.h + 3.0f};
                SDL_SetRenderDrawColor(renderer, 95, 232, 250, 255);
                render_ui_fill(renderer, &ring, 0.0f);
            }
            SDL_SetRenderDrawColor(renderer, uint8_t(sr * 255.0f), uint8_t(sg * 255.0f), uint8_t(sb * 255.0f), 255);
            render_ui_fill(renderer, &box, 0.0f);
        }

        // 5. Parameter rows & sliders.
        struct RowInfo
        {
            std::string label;
            std::string value;
            bool slider;
            bool rainbow;
            float norm;
        };
        char buf[32]{};
        auto pct = [&](float v) -> std::string
        {
            std::snprintf(buf, sizeof(buf), "%d%%", int(std::round(v * 100.0f)));
            return buf;
        };
        std::snprintf(buf, sizeof(buf), "%d deg", int(std::round(draft.hue_deg)) % 360);
        const std::string hue_str = buf;
        const std::string swatch_name = (selected_swatch >= 0 && selected_swatch < int(k_swatches.size()))
            ? k_swatches[size_t(selected_swatch)].name
            : "Custom";

        const std::array<RowInfo, k_row_count> rows{{
            {"Finish", std::string("< ") + finish_name(draft.finish) + " >", false, false, 0.0f},
            {"Color Preset", "< " + swatch_name + " >", false, false, 0.0f},
            {"Hue", hue_str, true, true, std::clamp(draft.hue_deg / 360.0f, 0.0f, 1.0f)},
            {"Saturation", pct(draft.saturation), true, false, draft.saturation},
            {"Brightness", pct(draft.value), true, false, std::clamp((draft.value - 0.04f) / 0.96f, 0.0f, 1.0f)},
            {"Metallic", pct(draft.metallic), true, false, draft.metallic},
            {"Roughness", pct(draft.roughness), true, false, std::clamp((draft.roughness - 0.04f) / 0.81f, 0.0f, 1.0f)},
            {"Clear Coat", pct(draft.clear_coat), true, false, draft.clear_coat},
        }};

        for (int r = 0; r < k_row_count; ++r)
        {
            const auto& item = rows[size_t(r)];
            const bool is_sel = (r == selected_row);
            const float ry = rows_y0 + float(r) * k_row_h;
            if (is_sel)
            {
                modern_panel(renderer, {k_panel_x + 5.0f, ry, k_panel_w - 10.0f, k_row_h - 2.0f}, true, 0.80f, 0.0f);
            }
            const std::u16string lbl = to_u16(item.label);
            const std::u16string val = to_u16(item.value);
            const float val_w = modern_text_width(renderer, val, 9.0f);
            modern_text(renderer, lbl, k_panel_x + 11.0f, ry + 3.0f, 9.0f, is_sel ? 0xffffff : 0xc5d4e6, 0.96f, 0.0f);
            modern_text(renderer, val, k_panel_x + k_panel_w - val_w - 11.0f, ry + 3.0f, 9.0f, is_sel ? 0x6beeff : 0x9ec0de, 0.96f, 0.0f);

            if (item.slider)
            {
                const float bar_x = k_panel_x + 11.0f;
                const float bar_y = ry + 17.0f;
                const float bar_w = k_panel_w - 22.0f;
                const float bar_h = 4.0f;
                if (item.rainbow)
                {
                    constexpr int k_segs = 24;
                    const float seg_w = bar_w / float(k_segs);
                    for (int s = 0; s < k_segs; ++s)
                    {
                        float rr = 0.0f, gg = 0.0f, bb = 0.0f;
                        hsv_to_rgb((float(s) + 0.5f) * (360.0f / float(k_segs)), 0.92f, 0.95f, rr, gg, bb);
                        SDL_SetRenderDrawColor(renderer, uint8_t(rr * 255.0f), uint8_t(gg * 255.0f), uint8_t(bb * 255.0f), 235);
                        const SDL_FRect seg{bar_x + float(s) * seg_w, bar_y, seg_w + 0.4f, bar_h};
                        render_ui_fill(renderer, &seg, 0.0f);
                    }
                }
                else
                {
                    SDL_SetRenderDrawColor(renderer, 34, 48, 68, 220);
                    const SDL_FRect track{bar_x, bar_y, bar_w, bar_h};
                    render_ui_fill(renderer, &track, 0.0f);

                    const float fill_w = std::clamp(item.norm, 0.0f, 1.0f) * bar_w;
                    SDL_SetRenderDrawColor(renderer, is_sel ? 85 : 64, is_sel ? 225 : 168, is_sel ? 245 : 210, 240);
                    const SDL_FRect fill{bar_x, bar_y, fill_w, bar_h};
                    render_ui_fill(renderer, &fill, 0.0f);
                }
                const float knob_x = bar_x + std::clamp(item.norm, 0.0f, 1.0f) * bar_w;
                SDL_SetRenderDrawColor(renderer, 255, 255, 255, is_sel ? 255 : 210);
                const SDL_FRect knob{knob_x - 2.5f, bar_y - 2.0f, 5.0f, bar_h + 4.0f};
                render_ui_fill(renderer, &knob, 0.0f);
            }
        }

        // 6. Action buttons (Apply Paint $1,500 / Restore Factory Free / Close).
        modern_panel(renderer, {k_panel_x + 10.0f, apply_y, k_panel_w - 20.0f, 23.0f}, can_afford, can_afford ? 0.94f : 0.72f, 0.0f);
        const auto style = controller_prompt_style(renderer);
        const auto labels = controller_labels(style);
        const bool keyboard = style == PromptStyle::keyboard;
        const auto apply_u16 = to_u16(std::string("APPLY PAINT ($1,500)  [") + (keyboard ? "Enter" : labels.south) + "]");
        const float apply_w = modern_text_width(renderer, apply_u16, 9.2f);
        modern_text(renderer, apply_u16, k_panel_x + (k_panel_w - apply_w) * 0.5f, apply_y + 5.0f, 9.2f, can_afford ? 0xffffff : 0xff9a8a, 0.98f, 0.0f);

        const float restore_w = (k_panel_w - 24.0f) * 0.64f;
        const float close_w = (k_panel_w - 24.0f) * 0.36f;
        modern_panel(renderer, {k_panel_x + 10.0f, restore_y, restore_w, 21.0f}, false, has_saved_paint ? 0.88f : 0.68f, 0.0f);
        const auto rest_u16 = to_u16(std::string("FACTORY (FREE) [") + (keyboard ? "R" : labels.north) + "]");
        const float rt_w = modern_text_width(renderer, rest_u16, 8.2f);
        modern_text(renderer, rest_u16, k_panel_x + 10.0f + (restore_w - rt_w) * 0.5f, restore_y + 5.0f, 8.2f, has_saved_paint ? 0xd8e8fa : 0x8ea3ba, 0.95f, 0.0f);

        const float close_x = k_panel_x + 10.0f + restore_w + 4.0f;
        modern_panel(renderer, {close_x, restore_y, close_w, 21.0f}, false, 0.84f, 0.0f);
        const auto close_u16 = to_u16(std::string("CLOSE [") + (keyboard ? "Esc" : labels.east) + "]");
        const float ct_w = modern_text_width(renderer, close_u16, 8.2f);
        modern_text(renderer, close_u16, close_x + (close_w - ct_w) * 0.5f, restore_y + 5.0f, 8.2f, 0xd8e8fa, 0.95f, 0.0f);

        // 7. Bottom control hint bar.
        const std::string hint = keyboard
            ? "Click/Drag Sliders  Arrows Adjust  Shift Fine  Enter Apply ($1,500)  R Factory Free  Esc/K Close"
            : std::string("D-Pad/LS Adjust  ") + labels.left_trigger + " Fine  " + labels.left_shoulder +
              "/" + labels.right_shoulder + " Finish  " + labels.south + " Apply ($1,500)  " +
              labels.north + " Factory Free  " + labels.east + "/" + labels.west + " Close";
        const std::u16string hint_u16 = to_u16(hint);
        const float hint_w = modern_text_width(renderer, hint_u16, 8.6f) + 22.0f;
        const float bar_x = (640.0f - hint_w) * 0.5f;
        modern_panel(renderer, {bar_x, 446.0f, hint_w, 22.0f}, false, 0.86f, 320.0f);
        modern_text(renderer, hint_u16, bar_x + 11.0f, 451.5f, 8.6f, 0xd8e6f5, 0.94f, 320.0f);
    }

    // 8. Status toast banner (bottom-right).
    if (toast_until != 0 && now < toast_until && !toast_text.empty())
    {
        const float fade = (toast_until - now < 500) ? (float(toast_until - now) / 500.0f) : 1.0f;
        const std::u16string t_u16 = to_u16(toast_text);
        const float tw = modern_text_width(renderer, t_u16, 9.5f) + 22.0f;
        modern_panel(renderer, {626.0f - tw, 416.0f, tw, 24.0f}, !toast_error, 0.90f * fade, 640.0f);
        modern_text(renderer, t_u16, 626.0f - tw + 11.0f, 422.0f, 9.5f, toast_error ? 0xff8a8a : 0x9ef7b2, 0.98f * fade, 640.0f);
    }
}

} // namespace sgt::host
