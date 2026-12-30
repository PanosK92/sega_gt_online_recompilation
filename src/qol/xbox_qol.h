#pragma once
#include "cpu.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

struct SDL_Renderer;
class XboxVirtualMemory;
namespace sgt::host
{
class PaintStudio;
}

struct XboxQolComparison
{
    bool visible = false;
    int shop_power = 0, active_power = 0;
    int shop_torque_tenths = 0, active_torque_tenths = 0;
    int shop_weight = 0, active_weight = 0;
    uint8_t shop_drive = 0, active_drive = 0;
    bool is_ps_unit = false;
    bool is_lbft_unit = false;
};

struct XboxQolPartsStatBar
{
    std::string label;
    float current_norm = 0.f;
    float preview_norm = 0.f;
    std::string value_text;
    int delta_sign = 0; // +1 better, -1 lower, 0 neutral
};

struct XboxQolPartsPreview
{
    bool visible = false;
    bool has_dyno = false;
    bool is_garage_tune = false;
    bool show_4k_marker = false;
    uint32_t category = 0;
    uint32_t current_tier = 0;
    uint32_t preview_tier = 0;
    int current_hp = 0;
    int preview_hp = 0;
    int current_kg = 0;
    int preview_kg = 0;
    bool is_ps_unit = false;
    std::array<float, 20> current_curve{};
    std::array<float, 20> preview_curve{};
    int mid_pct = 0;
    int top_pct = 0;
    std::string header;
    std::string spec_line;
    std::string badge_text;
    int badge_tone = 0;
    std::string summary;
    std::string sub_note;
    std::array<XboxQolPartsStatBar, 2> bars{};
    int bar_count = 0;
};

struct XboxQolShopPaint
{
    bool visible = false;
    std::string name;
    std::string finish;
    uint8_t r = 255;
    uint8_t g = 255;
    uint8_t b = 255;
    uint8_t index = 0;
    uint8_t count = 0;
};

struct XboxQolOverlay
{
    float ui_alpha = 1.f;
    std::string hint;
    std::string garage_bar;
    bool garage_favourite = false;
    XboxQolComparison comparison;
    XboxQolPartsPreview parts_preview;
    XboxQolShopPaint shop_paint;
};

void draw_parts_shop_overlay(SDL_Renderer* renderer, const XboxQolOverlay& ov, uint8_t ov_alpha);

class XboxQol
{
public:
    enum class SortMode : unsigned
    {
        inventory = 0,
        manufacturer = 1,
        power = 2,
        weight = 3,
        recent = 4,
        favourites = 5,
        count = 6,
    };

    explicit XboxQol(SDL_Renderer* renderer = nullptr, bool automated = false);
    sgt::host::PaintStudio* paint_studio = nullptr;
    bool christmas_mode = false; // Set before the guest starts, fixed for this session.
    bool unlock_everything = false;
    bool unlimited_money = false;
    std::string unlocked_season = "current";
    static constexpr uint32_t career_cash_cap = 999'999'999; // 0x6ff40, hundredths of a credit.
    static void unlock_car_catalog(Cpu& c);
    void observe_career_cheats(Cpu& c);
    static void install_christmas_mode(Cpu& c);
    static void observe_christmas_mode(Cpu& c);
    static void observe_akio_artwork(Cpu& c); // Always on: A.K.I.O. also appears outside Christmas mode.

    // Called from main thread inside XboxInput::sample() with raw port 0 report.
    void sample_host(const std::array<uint8_t, 18>& port0_report, bool window_focused);

    // Called from XInputGetState on emulation thread to mask buttons consumed by QoL.
    void mask_guest_input(unsigned port, std::array<uint8_t, 18>& report);

    // Guest observer entry points (emulation thread).
    void observe(Cpu& c, uint32_t custom_brand_slot, uint32_t opel_showroom, uint32_t unused_showroom, std::ostream& log);
    bool confirming_exit() const;
    void draw_exit() const;
    bool exit_to_desktop = false; // Set by the game thread, read by the host after it joins.
    void sync_speed_limit(Cpu& c);
    void on_new_career_initialized(Cpu& c, const std::function<void(uint16_t)>& init_stock_car, std::ostream& log);

    // Patch or restore Parts Shop / Garage tier names and descriptions in the Xbox UTF-16 message table (0x0045b6a8).
    void sync_online_upgrade_parts_messages(Cpu& c, XboxVirtualMemory& memory, unsigned console_language, std::ostream& log);

    // Synthesize a 16-slot spline-following starting grid when total_cars exceeds a course's baked table (0x10d4c0).
    void prepare_course_starting_grid(Cpu& c, XboxVirtualMemory& memory, std::ostream& log);

    // Called from D3DDevice_SetTransform(WORLD) in native_services.cpp to rotate the
    // showroom turntable assembly (car, platform, railing/fence, signs, reflection, shadow)
    // in lockstep while keeping the surrounding room walls and ceiling stationary.
    void apply_turntable_world_transform(Cpu& c, uint32_t world_matrix_addr, uint32_t caller_16f8a0);
    float active_turntable_yaw();
    static void rotate_world_matrix_y(Cpu& c, uint32_t world_matrix_addr, float yaw);

    // Used Parts Shop Goods 360-degree two-sided culling helpers (opaque + deferred transparent).
    bool is_goods_cull_override_active() const
    {
        return goods_cull_override_active;
    }
    void clear_goods_deferred_materials()
    {
        goods_deferred_material_count = 0;
    }
    void record_goods_deferred_material(uint32_t material);
    bool should_disable_goods_culling(uint32_t caller, uint32_t material) const;

    // Publish transient prompt from XboxInput (e.g. Unused Cars on maker grid, Quick Retry on results).
    void set_action_prompt(const char* action_tag, bool active, uint64_t now_ms);

    // Read current overlay snapshot for rendering on main thread.
    XboxQolOverlay overlay_snapshot() const;

    // Effective UI alpha (1.0 normally; fades to 0.0 on idle or manual Hide UI).
    float ui_alpha() const;

private:
    struct ShopCarChoice
    {
        uint16_t model = 0;
        uint8_t paint = 0;
    };

    struct Preferences
    {
        std::filesystem::path file;
        uint32_t shop_brand = 0;
        uint32_t garage_menu = 0;
        std::map<uint32_t, ShopCarChoice> shop_cars;
        std::set<uint16_t> favourites;
        std::vector<uint16_t> recent;
        bool loaded = false;

        void load();
        void save() const;
        bool is_favourite(uint16_t model) const;
        bool toggle_favourite(uint16_t model);
        void mark_recent(uint16_t model);
        unsigned recent_rank(uint16_t model) const;
    };

    struct CarSpecs
    {
        uint8_t maker = 0xff;
        uint8_t drive = 0;
        int power_raw = 0;
        int power_disp = 0;
        int torque_tenths = 0;
        int mass_kg = 0;
        uint32_t price = 0;
    };

    struct SettingsSnapshot
    {
        bool hide_idle_ui = false;
        bool showroom_inspect = false;
        bool car_shop_turntable = false;
        bool shop_comparison = false;
        bool goods_360 = false;
        bool garage_sort = false;
        bool remember_menus = false;
        bool show_exit_to_desktop = true;
        bool custom_single_race_opponents = false;
        bool enable_online_prize_cars = true;
        bool enable_online_upgrade_parts = true;
        bool unrestricted_upgrades = false;
        bool remove_speed_limit = false;
        bool disable_parts_degradation = false;
        bool custom_paint_studio = false;
        bool enable_unused_cars = false;
        bool randomize_car_prices = false;
        std::string randomize_prize_cars = "off";
        std::string randomize_official_events = "off";
        std::string randomize_career_rivals = "off";
        std::string random_starter_car = "off";
        int starting_cash = 13000;
        int career_grid_size = 6;
        std::string career_prize_multiplier = "1x";
        std::string randomizer_seed;
    };

    struct CustomRaceSlot
    {
        bool picked = false;
        uint32_t car_id = 0;
        uint32_t color = 0;
        bool is_mt = false;
        bool light_tuned = false;
        bool is_garage = false;
        uint16_t garage_slot = 0;
        std::array<uint8_t, 0x284> garage_data{};
    };

    SDL_Renderer* renderer = nullptr;
    bool automated = false;
    mutable std::mutex lock;

    SettingsSnapshot settings;
    Preferences prefs;

    // Host input state sampled from port 0.
    std::array<uint8_t, 18> raw_report{};
    std::array<uint8_t, 18> prev_report{};
    bool focused = true;
    uint64_t last_sample_ms = 0;

    // Active screen tracking (timestamps in SDL_GetTicks ms).
    uint64_t idle_eligible_ms = 0;
    uint64_t last_activity_ms = 0;
    float idle_alpha = 1.f;
    bool idle_wake_latch = false;
    bool idle_was_active = false;

    // Showroom inspection / turntable state.
    uint64_t showroom_active_ms = 0;
    uint64_t shop_paint_ms = 0;
    uint64_t showroom_controls_ms = 0;
    uint64_t showroom_room_ms = 0;
    uint64_t sell_active_ms = 0;
    uint32_t last_showroom_obj = 0;
    uint32_t last_showroom_model = UINT32_MAX;
    bool showroom_is_unused = false;
    float turntable_phase = 0.f;
    float showroom_zoom = 1.f;
    bool turntable_paused = false;
    bool showroom_ui_hidden = false;
    bool showroom_wake_latch = false;
    bool turntable_world_active = false;
    float turntable_world_yaw = 0.f;
    uint64_t last_camera_ms = 0;
    bool prev_x_down = false;
    bool prev_y_down = false;
    bool prev_lb_down = false;
    bool prev_rb_down = false;
    int pending_sort_delta = 0;
    bool pending_toggle_fav = false;

    // Goods 360 rotation and two-sided preview culling override.
    float goods_degrees = 0.f;
    uint32_t last_goods_item = UINT32_MAX;
    uint64_t last_goods_ms = 0;
    bool goods_cull_override_active = false;
    uint32_t goods_cull_saved_flags = 0;
    std::array<uint32_t, 64> goods_deferred_materials{};
    size_t goods_deferred_material_count = 0;

    // Garage sorting & favourites.
    uint64_t change_car_active_ms = 0;
    SortMode sort_mode = SortMode::inventory;
    uint32_t last_sorted_obj = 0;
    uint32_t last_sorted_count = UINT32_MAX;
    SortMode last_sorted_mode = SortMode::count;
    uint64_t favourites_version = 0;
    uint64_t last_sorted_fav_version = UINT64_MAX;
    uint16_t last_active_slot = UINT16_MAX;
    bool maker_table_built = false;
    std::array<uint8_t, 256> model_makers{};

    // Remembered menu selections.
    uint32_t last_shop_grid_obj = 0;
    uint32_t last_garage_hub_obj = 0;
    uint32_t last_garage_hub_row = UINT32_MAX;
    uint32_t last_saved_shop_maker = UINT32_MAX;
    uint16_t last_saved_shop_model = UINT16_MAX;
    uint8_t last_saved_shop_paint = 0xff;
    bool shop_brand_saved_for_obj = false;
    uint32_t shop_brand_restore_slot = 0;

    // Transient prompts & overlay cache.
    uint64_t unused_prompt_ms = 0;
    uint64_t retry_prompt_ms = 0;
    uint64_t quick_garage_prompt_ms = 0;
    enum class ExitMenu { hidden, main, career };
    void update_exit(Cpu& c, ExitMenu menu);
    ExitMenu exit_menu = ExitMenu::hidden;
    bool confirm_exit = false;
    XboxQolOverlay overlay;

    // Quick Battle Single Race custom opponents state (emulation thread).
    bool custom_single_race_active = false;
    bool custom_single_race_fc_loaded = false;
    uint32_t custom_single_race_slot1_car_sel = 0;
    std::array<CustomRaceSlot, 6> custom_single_race_slots{};

    // Online upgrade parts campaign rebalance & clearer names/descriptions state (emulation thread).
    struct PatchedMessageSlot
    {
        uint32_t id = 0;
        uint32_t orig_ptr = 0;
        uint32_t patched_ptr = 0;
    };
    uint32_t online_parts_msg_table = 0;
    uint32_t online_parts_msg_pool = 0;
    unsigned online_parts_msg_lang = 0;
    bool online_parts_msg_applied = false;
    std::vector<PatchedMessageSlot> online_parts_msg_slots;
    bool online_parts_mask_overridden = false;
    uint32_t online_parts_saved_mask = 0;

    bool season_override = false;
    uint8_t previous_final_place = 0;

    // Unrestricted Parts Shop upgrades mod state (emulation thread).
    bool unrestricted_upgrades_overridden = false;
    uint32_t unrestricted_upgrades_flags_addr = 0;
    uint8_t unrestricted_upgrades_saved_flags = 0;

    // Career Randomizer state (emulation thread).
    bool randomizer_catalog_built = false;
    std::vector<uint16_t> randomizer_retail_models;
    std::array<bool, 175> randomizer_starter_buyable{};
    bool randomizer_prices_backed_up = false;
    std::array<uint16_t, 175> randomizer_orig_prices{};
    bool online_prices_applied = false;
    bool unreleased_prices_applied = false;
    bool randomizer_prices_patched = false;
    std::string randomizer_prices_applied_seed;
    bool randomizer_prizes_backed_up = false;
    std::array<int16_t, 31> randomizer_orig_prizes{};
    bool randomizer_prizes_patched = false;
    std::string randomizer_prizes_applied_mode = "off";
    std::string randomizer_prizes_applied_seed;
    bool randomizer_winding_road_backed_up = false;
    uint8_t randomizer_orig_winding_road_elig = 4u;
    bool randomizer_winding_road_open = false;
    struct OfficialEventEntry
    {
        int16_t msg_id = 0;
        int16_t icon_id = 0;
        int16_t course_id = 0;
        uint8_t laps = 0;
    };
    struct EventPoolBackup
    {
        uint32_t ptr = 0;
        std::vector<int16_t> courses;
    };
    bool randomizer_events_backed_up = false;
    std::array<OfficialEventEntry, 19> randomizer_orig_s1_events{};
    std::array<OfficialEventEntry, 19> randomizer_orig_s2_events{};
    std::array<uint8_t, 16> randomizer_orig_event_laps{};
    std::array<EventPoolBackup, 8> randomizer_orig_event_pools{};
    std::string randomizer_events_applied_mode = "off";
    std::string randomizer_events_applied_seed;

    // Career prize multiplier state (emulation thread).
    bool prize_tables_backed_up = false;
    std::array<uint32_t, 19 * 4> orig_s1_prizes{};
    std::array<uint32_t, 19 * 4> orig_s2_prizes{};
    std::array<uint32_t, 16 * 4 * 7> orig_event_prizes{};
    std::string prize_multiplier_applied = "1x";

    // Expanded Career starting grid state (emulation thread).
    bool grid_table_backed_up = false;
    std::array<uint32_t, 48> orig_grid_ptrs{};
    uint32_t expanded_grid_pool = 0;
    uint32_t expanded_grid_course = UINT32_MAX;
    uint32_t expanded_grid_cars = 0;
    bool ai_speed_tables_extended = false;

    // Top speed cap uncap state (emulation thread).
    std::atomic<bool> speed_limit_requested{false};
    bool speed_limit_removed_applied = false;

    // Parts Shop & Garage Tuning live dyno / stat preview state (emulation thread).
    uint64_t parts_preview_ms = 0;
    uint32_t parts_preview_slot = 0;
    uint32_t parts_preview_cat = UINT32_MAX;
    uint32_t parts_preview_tier = 0;

    void ensure_maker_table(Cpu& c);
    void ensure_randomizer_catalog(Cpu& c);
    bool ensure_randomizer_orig_prices(Cpu& c);
    CarSpecs read_car_specs(Cpu& c, uint16_t model);
    void apply_garage_sort(Cpu& c, uint32_t order_addr, uint32_t row_addr, uint32_t obj_id);
    void update_garage_hud(Cpu& c, uint32_t order_addr, uint32_t row_addr, bool is_dealer_sell);
    void update_showroom_camera(Cpu& c);
    void update_showroom_comparison(Cpu& c, uint32_t shop_obj);
    void observe_custom_single_race(Cpu& c, std::ostream& log);
    void observe_online_upgrade_parts(Cpu& c, std::ostream& log);
    void observe_unrestricted_upgrades(Cpu& c);
    void restore_active_car_parts_condition(Cpu& c);
    void observe_parts_degradation(Cpu& c);
    void sync_career_randomizer(Cpu& c, std::ostream& log);
    void sync_career_prize_multiplier(Cpu& c, std::ostream& log);
    void apply_career_grid_size(Cpu& c, std::ostream& log);
    void cap_career_race_audio_voices(Cpu& c, std::ostream& log);
    void observe_career_rivals(Cpu& c, std::ostream& log);
    void observe_parts_shop_preview(Cpu& c);
    void observe_garage_tuning(Cpu& c);
    void apply_online_upgrade_parts_message_pointers(Cpu& c, bool enable);
    void refresh_overlay_locked(uint64_t now_ms);
};
