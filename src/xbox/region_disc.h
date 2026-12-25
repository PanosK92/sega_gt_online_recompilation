#pragma once
#include <cstdint>
#include <vector>

#include "xbox/disc.h"

// Adapt only the in-memory copy of a verified US or Japanese retail executable.
void prepare_region_image(std::vector<uint8_t>& xbe, XboxRegion region);
