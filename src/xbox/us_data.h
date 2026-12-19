#pragma once
#include <cstdint>
#include <vector>

// Called only on the verified US image, before adjusting its section headers.
void relocate_us_data(std::vector<uint8_t>& xbe);
