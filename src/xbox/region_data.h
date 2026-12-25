#pragma once
#include <cstdint>
#include <vector>

// Called only on a verified US or Japanese image, before adjusting its section headers.
void relocate_us_data(std::vector<uint8_t>& xbe);
void relocate_japanese_data(std::vector<uint8_t>& xbe);
