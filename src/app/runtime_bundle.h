#pragma once
#include <stdexcept>

namespace sgt::host
{
// Only malformed executable data, never a filesystem or cache write error.
struct RuntimeBundleError : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

// The Windows launcher only needs SDL for controller input. Leave the full bundle marker to the game.
void ensure_runtime_bundle(bool sdl_only = false);
}
