#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace sgt
{

// Stock classes absent from the disc's 0x410098 lists. Only finished bodies with
// ordinary performance join the standard Career shuffle. Year uses Sega's two digits.
struct RestoredCar
{
    std::uint16_t model;
    std::uint8_t stock_class;
    std::uint8_t year;
    bool rival;
};

inline constexpr RestoredCar restored_cars[] = {
    {91, 4, 2, true},    // Opel Astra Coupe Turbo
    {92, 4, 0, true},    // Opel Speedster
    {110, 2, 1, true},   // Subaru Impreza WR
    {131, 3, 2, false},  // Alfa Romeo Brera Concept
    {138, 5, 73, true},  // BMW 2002 Turbo
    {139, 3, 92, true},  // BMW M3 E36
    {140, 3, 0, true},   // BMW M3 E46
    {172, 5, 73, false}, // Toyota Celica 2000GT Liftback
    {173, 4, 3, false},  // Vemac RD180
};

// Seven cut cars shipped with the RX-7 Type R's row, so rivals were picked for the wrong pace
// and the spec sheet described another car. Rating is Sega's reference lap in 1/100 s (lower is
// faster); 0x85080 picks opponents by it. Torque is the peak of each car's own physics curve.
struct CutCarSpec
{
    std::uint16_t model;
    std::uint16_t displacement; // cc
    std::uint16_t torque;       // 0.1 kgm
    std::uint8_t drivetrain;    // 0 FF, 1 FR, 2 MR, 3 4WD, 4 RR
    std::uint16_t rating;
};

inline constexpr CutCarSpec cut_car_specs[] = {
    {131, 4244, 465, 3, 13016},  // Alfa Romeo Brera Concept
    {137, 7993, 1274, 3, 10500}, // Bugatti Veyron
    {138, 1990, 245, 1, 15083},  // BMW 2002 Turbo
    {139, 2990, 326, 1, 13883},  // BMW M3 E36
    {140, 3246, 372, 1, 13383},  // BMW M3 E46
    {172, 1968, 178, 1, 14666},  // Toyota Celica 2000GT Liftback
    {173, 1797, 178, 2, 13566},  // Vemac RD180
};

inline constexpr auto car_classes = []
{
    std::array<std::uint8_t, 175> classes = {
        3, 5, 5, 5, 5, 5, 2, 4, 3, 4, 1, 3, 3, 4, 2, 3, 4, 2, 4, 5, 5, 5, 4, 5, 4, 1, 1, 1, 3, 4, 4, 4,
        4, 3, 3, 3, 3, 4, 7, 4, 5, 1, 4, 4, 5, 3, 4, 2, 5, 5, 6, 5, 3, 3, 3, 3, 3, 5, 5, 3, 4, 4, 4, 4,
        4, 4, 3, 3, 3, 3, 3, 3, 3, 3, 4, 2, 4, 4, 3, 3, 5, 5, 4, 3, 4, 3, 3, 4, 3, 4, 1, 0, 0, 4, 5, 5,
        5, 4, 6, 4, 0, 5, 3, 3, 3, 3, 3, 3, 3, 3, 0, 4, 5, 4, 6, 5, 4, 3, 4, 1, 3, 7, 5, 3, 3, 6, 5, 3,
        4, 4, 4, 0, 4, 4, 3, 2, 3, 0, 0, 0, 0, 4, 3, 3, 4, 2, 6, 2, 5, 7, 5, 5, 4, 3, 6, 4, 4, 2, 4, 4,
        3, 4, 6, 4, 4, 4, 4, 4, 4, 3, 6, 4, 0, 0, 1};
    for (const auto& car : restored_cars)
        classes[car.model] = car.stock_class;
    return classes;
}();

inline unsigned stock_car_class(unsigned model)
{
    return model < car_classes.size() ? car_classes[model] : 0;
}

// Class of a tuned garage record (0x56c90), lowered for power gains and record byte 0x22c.
inline unsigned tuned_car_class(unsigned model, const std::uint8_t* record)
{
    std::int16_t power = 0;
    float gain = 0.0f;
    float factor = 0.0f;
    std::memcpy(&power, record + 4, 2);
    std::memcpy(&factor, record + 0x120, 4);
    std::memcpy(&gain, record + 0x124, 4);
    const float base = float(power);
    const float product = gain * factor * base;
    const std::int32_t truncated = product >= -2147483648.f && product < 2147483648.f
                                       ? std::int32_t(product)
                                       : std::int32_t(0x80000000u);
    const float ratio = float(truncated) / base;
    int lowered = record[0x22c] > 2 ? 1 : 0;
    if (ratio > 1.8f)
    {
        lowered += 2;
    }
    else if (ratio > 1.5f)
    {
        ++lowered;
    }
    const int result = int(stock_car_class(model)) - lowered;
    return result < 0 ? 0 : unsigned(result);
}
// Keep the recovered storage layout compatible with existing PC save files.
// Screens use the accessors below instead of repeating Xbox memory addresses.
struct CareerState
{
    static constexpr std::uint32_t base = 0x4e4328, end = 0x523666;
    std::array<std::uint8_t, end - base> bytes{};
    // PC elapsed-time metadata; Xbox imports convert the 0x4e4484 tick counter.
    std::uint64_t saved_play_ms = 0;
    std::chrono::steady_clock::time_point session_start = std::chrono::steady_clock::now();
    // Original photo textures live outside the recovered core-save bytes.
    // Keep their swizzled 256x256 RGB565 payloads with the owning PC career.
    std::array<std::vector<std::uint8_t>, 20> photo_pixels;
    int garage_photo_slot = -1;
    bool play_clock_suspended = false; // Runtime storage-selector gate; never serialized.
    std::array<std::int16_t, 6> stage_car_notices{-1, -1, -1, -1, -1, -1};
    // Timestamp bytes +12..+27 (0xa02a0 / card 0xa0090). Empty means the offline "NO NAME".
    // Kept beside the career bytes so an imported profile name survives a PC save.
    std::array<std::uint8_t, 16> profile_name{};

    std::uint64_t play_milliseconds(
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) const
    {
        if (play_clock_suspended)
            return saved_play_ms;
        return saved_play_ms +
               std::chrono::duration_cast<std::chrono::milliseconds>(now - session_start).count();
    }

    void
    suspend_play_clock(bool suspended,
                       std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
    {
        if (suspended == play_clock_suspended)
            return;
        if (suspended)
            saved_play_ms = play_milliseconds(now);
        else
            session_start = now;
        play_clock_suspended = suspended;
    }
};

namespace career_layout
{
inline constexpr unsigned money = 0x4e4328;
inline constexpr unsigned days = 0x4e432c;
inline constexpr unsigned license = 0x4e4332;
inline constexpr unsigned car_count = 0x4e4488;
inline constexpr unsigned selected_slot = 0x4e448a;
inline constexpr unsigned inventory = 0x4e448c;
inline constexpr unsigned slot_size = 0x2a0;
inline constexpr unsigned paint_offset = 0x284;
inline constexpr unsigned model_offset = 0x286;
inline constexpr unsigned capacity = 351;
inline constexpr unsigned purchase_capacity = 350;
inline constexpr unsigned model_count = 175;
inline constexpr unsigned paint_limit = 100;
} // namespace career_layout

inline unsigned read_career_value(const CareerState& state, unsigned address, unsigned size = 4)
{
    unsigned value = 0;

    for (unsigned byte = 0; byte < size; ++byte)
        value |= unsigned(state.bytes.at(address - CareerState::base + byte)) << (byte * 8);
    return value;
}

inline void write_career_value(CareerState& state, unsigned address, unsigned value,
                               unsigned size = 4)
{
    for (unsigned byte = 0; byte < size; ++byte)
        state.bytes.at(address - CareerState::base + byte) = std::uint8_t(value >> (byte * 8));
}

// Money is stored at 100 units per displayed credit.
inline unsigned career_balance(const CareerState& state)
{
    return read_career_value(state, career_layout::money);
}

inline void set_career_balance(CareerState& state, unsigned balance)
{
    write_career_value(state, career_layout::money, balance);
}

inline unsigned owned_car_count(const CareerState& state)
{
    return read_career_value(state, career_layout::car_count, 2);
}

inline unsigned selected_car_slot(const CareerState& state)
{
    return read_career_value(state, career_layout::selected_slot, 2);
}

inline unsigned owned_car_id(const CareerState& state, unsigned slot)
{
    return read_career_value(state,
                             career_layout::inventory + slot * career_layout::slot_size +
                                 career_layout::model_offset,
                             2);
}

inline unsigned owned_car_paint(const CareerState& state, unsigned slot)
{
    return read_career_value(state,
                             career_layout::inventory + slot * career_layout::slot_size +
                                 career_layout::paint_offset,
                             1);
}

inline unsigned selected_car_id(const CareerState& state)
{
    return owned_car_id(state, selected_car_slot(state));
}

inline unsigned selected_paint_index(const CareerState& state)
{
    return owned_car_paint(state, selected_car_slot(state));
}

// Ranking type of the selected car (0xa03ae), or its stock class without a matching record.
inline unsigned selected_car_type(const CareerState& state, unsigned model)
{
    const auto slot = selected_car_slot(state);
    if (slot >= owned_car_count(state) || slot >= career_layout::capacity || owned_car_id(state, slot) != model)
        return stock_car_class(model);
    const auto at = career_layout::inventory + slot * career_layout::slot_size - CareerState::base;
    return tuned_car_class(model, state.bytes.data() + at);
}

// Remove one inactive inventory instance while retaining every remaining record.
inline bool remove_owned_car(CareerState& state, unsigned slot)
{
    const auto count = owned_car_count(state), selected = selected_car_slot(state);
    if (count < 2 || count > career_layout::capacity || selected >= count || slot >= count ||
        slot == selected)
        return false;
    auto first = state.bytes.begin() + career_layout::inventory - CareerState::base;
    std::move(first + (slot + 1) * career_layout::slot_size,
              first + count * career_layout::slot_size, first + slot * career_layout::slot_size);
    std::fill_n(first + (count - 1) * career_layout::slot_size, career_layout::slot_size,
                std::uint8_t(0));
    write_career_value(state, career_layout::car_count, count - 1, 2);
    write_career_value(state, career_layout::selected_slot, selected - unsigned(slot < selected),
                       2);
    return true;
}

// 0x305b0 initializes original stock ownership, installed sets and condition.
// The caller supplies a freshly allocated inventory record.
inline void initialize_stock_parts(CareerState& state, unsigned slot)
{
    if (slot >= career_layout::capacity)
        throw std::out_of_range("Invalid stock-parts inventory slot");
    const auto base = career_layout::inventory + slot * career_layout::slot_size;
    for (unsigned offset = 0x14c; offset < 0x154; offset += 2)
        write_career_value(state, base + offset, 2, 2);
    for (unsigned offset = 0x22c; offset < 0x23d; ++offset)
        write_career_value(state, base + offset, offset < 0x231 ? 1 : 0, 1);
    for (unsigned offset = 0x154; offset < 0x22c; offset += 4)
        write_career_value(state, base + offset, 0x64000000);
    write_career_value(state, base + 0x22b, 100, 1);
}

// Healthy caches and neutral adjustments written by original 0x30740.
inline void initialize_stock_tuning(CareerState& state, unsigned slot)
{
    if (slot >= career_layout::capacity)
        throw std::out_of_range("Invalid tuning inventory slot");
    const auto base = career_layout::inventory + slot * career_layout::slot_size;
    for (const auto offset : {0x138u, 0x13cu, 0x140u, 0x144u,
                             0x148u, 0x248u, 0x24cu, 0x250u, 0x254u, 0x258u, 0x25cu, 0x27cu})
        write_career_value(state, base + offset, 0x3f800000);
    for (const auto offset : {0x260u, 0x264u})
        write_career_value(state, base + offset, 0xbc23d70a);
}

// Original inventory/count/selection/money locations from 0x4c360.
// The remaining stock physics-profile initialization is supplied by race assets.
inline bool purchase_car(CareerState& state, unsigned model, unsigned paint, unsigned price)
{
    const auto count = owned_car_count(state);
    const auto balance = career_balance(state);
    if (model >= career_layout::model_count || paint >= career_layout::paint_limit || !price ||
        balance < price || count >= career_layout::purchase_capacity)
        return false;
    const unsigned slot = career_layout::inventory + count * career_layout::slot_size;
    std::fill_n(state.bytes.begin() + slot - CareerState::base, career_layout::slot_size,
                std::uint8_t(0));
    initialize_stock_parts(state, count);
    initialize_stock_tuning(state, count);
    write_career_value(state, slot + career_layout::paint_offset, paint, 1);
    write_career_value(state, slot + career_layout::model_offset, model, 2);
    write_career_value(state, career_layout::selected_slot, count, 2);
    write_career_value(state, career_layout::car_count, count + 1, 2);
    set_career_balance(state, balance - price);
    return true;
}
} // namespace sgt
