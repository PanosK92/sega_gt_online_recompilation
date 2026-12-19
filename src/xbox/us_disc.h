#pragma once
#include <cstdint>
#include <vector>

// Adapt only the in-memory copy of a verified US retail executable.
void prepare_us_image(std::vector<uint8_t>& xbe);
