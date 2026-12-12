# Lighting and Spartan RTGI

Choose **Graphics > Materials and lighting > Spartan RTGI (WIP)** on Windows with
Direct3D 12 and DXR 1.1. Keep PBR on for the specular and surface buffers used
by ray-traced reflections. RTGI replaces screen-space reflections. If DXR is
unavailable, the renderer skips ray-traced lighting.

**Ambient occlusion** controls CORTAO independently of **Shadows** and RTGI.
The former combined screen-space lighting option migrates to ambient occlusion.
The original graphics toggle bypasses the enhancements.

## Diffuse transport

The shader source is adapted from Spartan Engine revision
`0893b07ae7cb8cfd59c79a7427fcaa6ac87a4c8e` in
[`src/render/shaders/spartan`](../src/render/shaders/spartan/).
Its [license](../src/render/shaders/spartan/license.md) is also bundled as
`licenses/spartan/rtgi.md`.

- `rtgi.cpp` places probes on 16-pixel tiles with 8-pixel subdivisions at
  discontinuities. Each probe traces 64 rays in races and 128 in parked views.
  Reprojection reads the previous unblurred atlas and previous probe records.
- Three spatial passes filter radiance before conversion to nine spherical
  harmonic coefficients. Integration combines nearby probes, cache and sky
  fallback, and short-range visibility. Full-resolution here means the game's
  AO buffer, capped at 2x the guest dimensions.
- Irradiance and sky visibility share reprojection and rejection tests.
  Point-loaded FP16 history alpha packs the sample age and visibility before
  the three spatial passes. The three edge-aware filters
  use strides 1, 2 and 4. The final alpha is 1 plus filtered sky visibility,
  with zero reserved for invalid pixels. The RGB result already includes the
  Lambertian division by pi. All three composite paths use unit RTGI gain.
- `bindings.hlsli` converts Xbox AO depth, view normals, motion and jitter.
  `surface.hlsli` uses the game's world-space acceleration structures,
  per-triangle material averages, stage sky, lights and headlights. Secondary
  rays lack Spartan's full textured hit materials. Reflections retain the
  game's own shader and read the same world-space radiance cache.

The camera projection used by reflection hits and probe history includes
both the Xbox viewport offset and the current temporal jitter. Motion vectors
exclude jitter, so reprojection adds the previous minus current jitter once.
Sky visibility uses a smooth transition near the trace limit because the
probe stores an average hit distance. It attenuates diffuse lighting only.
The reflection pass preserves bright environment highlights when ray hits
lack the corresponding light source.

## Material routing

A Buffalo Hill title replay showed 416 opaque textured scenery submissions
using white emission with zero diffuse, ambient and specular material RGB.
That Xbox convention displays baked color. The enhanced path keeps texture
mixing and alpha, relights the surface, and removes its false emission from
ray hits. In the follow-up frame, 394 used generic scenery shading and 22
used the asphalt variant. Cutout foliage keeps its diffuse texture with a
two-sided sky response. Blended effects, sky, HUD, projected draws and
mirror passes retain their specialized paths.

The live and interpolated draw tables carry the same flags. Paint uses its
resolved finish before geometric specular antialiasing. Clear coat alone
does not identify a showroom floor. Rooms use their fixed environment cube.
Course specular IBL uses the world-space sky dome filtered by roughness,
leaving per-car texture transforms local to the reflection draws.


The coloured metallic base remains in the paint shader. Only the clearcoat
is replaced by scalar-weighted ray or screen reflections. Studio highlights
and the environment share one Fresnel weight. The reflection pass uses a
stable spatial sampling pattern because it has no temporal resolve.

## Garage lighting check

Compare the hood and bumper of the career hub CR-X (model 151, paint 2).
The bumper uses a separate draw. A reflection texture alone should never
turn a rough dielectric into metal. Parked cars use the captured room
brightness without a lamp boost. The paint flake highlights should stay
broader than the clearcoat highlights.

## Race lighting checks

For issue #41, compare consecutive original and interpolated replay frames
as a single headlamp disappears or another car leaves view. The surviving
glow should stay on its lens and the original projected shadow should stay
with its car. Check the latter with enhanced shadows off.

The lamp calls to `0x2c6f0` use separate transforms on the same ESI object.
The `0x40180` shadow calls to `0x175a70` retain the controller in ESI until
the wheel loop, where EBX advances by one matrix per wheel. `0x41810`
passes the vehicle slot to `0x40600`. Motion history identifies each source
and call site before alpha sorting because draw order changes with visibility.

Run a one-lap CPU race with the Miata on Buffalo Hill (course 19).
At the first right turn, around 10.5 seconds, the runoff on the left
should be continuous and both rear lenses should retain their colour
in shadow. Check the brighter brake texture into the next turn.
Opaque textured car glass uses the reflector colour for sky fill.
Translucent windows keep their separate reflection response.

The Xbox reads RGB independently of alpha on the runoff. When resizing
PBR albedo, filter the channels separately. Check both `cs19_h_enseki2_m`
variants and `cs19_tiremark1_m` in the packed DDS. Use
`python tools/pack_hd_textures.py --curated --force` to rebuild an older
curated pack, as a shader rebuild alone won't update those textures.

On Standing Knights Speedway Reverse, run a 16-car Quick Battle through
the yellow gantry. The reflection shader reads the first cube matrix from
the main draw entry (byte offsets 320, 336 and 352) and the remaining rows
from the following entry. Swapping the global entry dropped those three
loads in DXIL. Daytime car reflections keep the captured brightness so
passing signs do not receive the studio light boost.

On White Steps, check the beam on the road beyond the starting line.
The course light bank at `0x447eac` contains two type 2 spots for course 16.
Keep the game's volume projector for the long beam alongside the nearby
lighting from the enhanced pass. The lamp switch set by `0x11f6d0` also
applies to courses without those spots, including course 26.
