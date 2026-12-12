#pragma once
#include "render/pbr_material.h"

namespace sgt::host
{
// Many course meshes bypass Xbox lighting with a white emissive texture
// multiplier. This is baked surface color, not a light source.
inline bool baked_course_texture(const float* material)
{
    for (unsigned channel = 0; channel < 3; ++channel)
    {
        if (material[channel] != 0.f || material[4 + channel] != 0.f ||
            material[8 + channel] != 0.f || material[12 + channel] != 1.f)
            return false;
    }
    return true;
}

struct InferredMaterial
{
    PbrMaterial material;
    unsigned confidence = 0;
};

struct MaterialEvidence
{
    unsigned texture = 0, model = 0, flags = 0;
    bool lit = false, car = false, emissive = false;
    float shininess = 1, specular_strength = 0;
    PbrSurface pbr_surface = PbrSurface::Unknown;
    bool rotating_wheel = false;
};

InferredMaterial infer_pbr_material(const MaterialEvidence&, PbrMaterial original);
void verify_inferred_material_registry();
} // namespace sgt::host