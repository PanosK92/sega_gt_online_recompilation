// Native versions of the SDK's transform and light setup.
#pragma once
#include <cstdint>

struct Cpu;

namespace xbox_services
{
// Outputs are transposed the way the GPU receives them. inv12 can be null when need_inv is false.
bool compute_fixed_transforms(Cpu& cpu, uint32_t dev, bool need_inv, float* mv_t, float* inv12, float* comp_t);
void light_bank_colors(const float* light, const float* material, uint32_t sources, float* fields);
uint32_t light_bank_geometry(const float* light, const float* view, float* fields);
}
