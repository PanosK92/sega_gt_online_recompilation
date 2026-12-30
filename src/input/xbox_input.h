#pragma once
#include "cpu.h"
#include "input/wheel_input.h"
#include <array>
#include <iosfwd>
#include <mutex>
#include <map>
#include <vector>

struct SDL_Renderer;
class XboxGraphics;
class XboxVirtualMemory;
class XboxQol;
namespace sgt::host
{
class GameInput;
class PaintStudio;
class PhotoMode;
}
void verify_xbox_input(std::ostream& log);

class XboxInput
{
    struct Pad
    {
        std::array<uint8_t, 18> report{};
        uint32_t packet = 0;
        bool connected = false, vibration = false, has_gamepad = false;
    };
    sgt::host::GameInput& input;
    SDL_Renderer* renderer;
    bool hood_enabled = false, orbit_enabled = true, modern_controls_enabled = true, wheel_pedals = false;
    bool wheel_ffb_available = false, wheel_ffb_active = false;
    bool prev_wheel_shift_up = false, prev_wheel_shift_down = false;
    sgt::host::WheelInput::State latest_wheel{};
    bool unused_cars = false, online_prize_cars = true, all_cars_buyable = false, shop_shortcut_down = false;
    bool unused_grid_clamped = false;
    uint32_t custom_shop_slot = 0;   // 29 = restored Opel dealership, 30 = X (Unreleased & unfinished)
    uint32_t custom_return_slot = 0; // Restores maker grid cursor after exiting Opel (29) or X (30)
    uint32_t car_shop_grid = 0;
    uint32_t unused_sprite_pool = 0;
    std::array<std::pair<uint32_t, uint32_t>, 6> compact_maker_sprites{};
    std::array<uint32_t, 3> unused_template_sprite{};
    std::array<uint32_t, 3> unused_template_header{};
    std::array<uint32_t, 3> unused_art_w{};
    std::array<uint32_t, 3> unused_art_h{};
    std::array<int, 3> unused_art_lang{-1, -1, -1};
    bool backups_enabled = true, retry_enabled = true, retry_button_down = false;
    uint32_t retry_task = 0;
    std::vector<uint8_t> career_before_race;
    bool ps5_driving = false, ps5_available = false;
    uint64_t vehicle_tick = 0, feedback_tick = 0;
    uint16_t original_low = 0, original_high = 0;
    float rpm_fraction = 0, speed_fraction = 0, wheel_speed_mps = 0, tire_slip = 0, impact_pulse = 0;
    unsigned current_gear = 0;
    uint32_t feedback_body = 0;
    float prev_vx = 0, prev_vz = 0;
    uint32_t hood_list = 0;
    uint32_t hood_visibility_actor = 0;
    struct HoodMount
    {
        float y = 0.f;
        float z = 0.f;
        float tilt = 0.f;
        bool from_mesh = false;
    };
    std::map<uint64_t, HoodMount> hood_mount_cache;
    bool verify_camera = false, hood_reported = false, orbit_reported = false;
    int camera_fov = 56;
    int camera_speed_fov = 0;
    float camera_chase_distance = 0.0f;
    float camera_chase_height = 0.0f;
    int camera_chase_stiffness = 0;
    int camera_look_to_apex = 0;
    std::array<float, 4> orbit_angle{};
    std::array<uint32_t, 4> orbit_actor{};
    std::array<float, 4> speed_fov_smooth{};
    std::array<float, 4> apex_angle{};
    std::array<float, 4> prev_car_yaw{};
    std::array<bool, 4> has_prev_car_yaw{};
    std::array<uint32_t, 4> tuning_actor{};
    std::mutex lock;
    std::array<Pad, 4> ports{};
    std::map<uint32_t, unsigned> handles;
    uint32_t next_handle = 0x60000000, mask = 0, inserted = 0, removed = 0;
    bool port_uses_modern_gamepad_locked(unsigned port) const;
public:
    explicit XboxInput(sgt::host::GameInput& input, SDL_Renderer* renderer = nullptr, bool verify_camera = false) : input(input), renderer(renderer), verify_camera(verify_camera) {}
    XboxQol* qol = nullptr;
    sgt::host::PhotoMode* photo_mode = nullptr;
    sgt::host::PaintStudio* paint_studio = nullptr;
    std::pair<bool, bool> backup_controls();
    bool retried_results = false;
    void race_results(Cpu& cpu, std::ostream& log);
    uint32_t opel_showroom = 0;
    uint32_t unused_showroom = 0;
    uint32_t custom_brand_slot() const { return custom_shop_slot; }
    void car_shop(Cpu& cpu, std::ostream& log);
    void quick_battle_makers(Cpu& cpu, std::ostream& log);
    void car_shop_grid_draw(Cpu& cpu, XboxGraphics* graphics);
    void compact_maker_sprite(Cpu& cpu);
    void set_hood_camera(bool enabled)
    {
        std::lock_guard guard(lock);
        hood_enabled = enabled;
    }
    void set_camera_tuning(int fov, int speed_fov, float chase_distance, float chase_height,
                           int chase_stiffness, int look_to_apex)
    {
        std::lock_guard guard(lock);
        camera_fov = fov;
        camera_speed_fov = speed_fov;
        camera_chase_distance = chase_distance;
        camera_chase_height = chase_height;
        camera_chase_stiffness = chase_stiffness;
        camera_look_to_apex = look_to_apex;
    }
    void camera(Cpu& cpu, XboxVirtualMemory& memory, std::ostream& log);
    void car_visibility(Cpu& cpu, std::ostream& log);
    void driving_controls(Cpu& cpu);
    void drivetrain(Cpu& cpu);
    void player_feedback(Cpu& cpu);
    void sample();
    uint32_t dispatch(Cpu& cpu, std::ostream& log);
};
