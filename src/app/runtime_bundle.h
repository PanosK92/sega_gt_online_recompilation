#pragma once
#include <stdexcept>

namespace sgt::host
{
// Only malformed executable data, never a filesystem or cache write error.
struct RuntimeBundleError : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

void ensure_runtime_bundle();
}
