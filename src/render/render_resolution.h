#pragma once
#include <array>
#include <charconv>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace sgt::host
{
inline constexpr unsigned max_resolution_multiplier = 12;

inline unsigned parse_resolution_multiplier(std::string_view value)
{
    unsigned multiplier = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), multiplier);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
        !multiplier || multiplier > max_resolution_multiplier)
        throw std::runtime_error("resolution_multiplier must be auto or an integer from 1 to 12");
    return multiplier;
}

inline std::array<int, 2> render_resolution(unsigned multiplier, std::int64_t backend_limit = 0)
{
    const std::uint64_t width = std::uint64_t(multiplier) * 640;
    const std::uint64_t height = std::uint64_t(multiplier) * 480;
    if (!multiplier || width > std::uint64_t(std::numeric_limits<int>::max()))
        throw std::runtime_error("Requested render resolution exceeds representable dimensions");
    if (backend_limit > 0 && width > std::uint64_t(backend_limit))
        throw std::runtime_error("Requested " + std::to_string(width) + "x" +
                                 std::to_string(height) + " exceeds this graphics backend's " +
                                 std::to_string(backend_limit) + "-pixel texture limit");
    return {int(width), int(height)};
}
} // namespace sgt::host
