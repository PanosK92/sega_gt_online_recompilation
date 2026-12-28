# Lighting and Aether GI

Choose **Graphics > Materials and lighting > Aether GI (WIP)** on Windows with
Direct3D 12 and DXR 1.1. Keep PBR on for the specular and surface buffers used
by ray-traced reflections. Aether GI replaces screen-space reflections. If DXR is
unavailable, the renderer skips ray-traced lighting. The option remains off by
default and uses the existing `graphics.path_traced_gi` setting.

**Ambient occlusion** controls CORTAO independently of **Shadows** and Aether GI.
The former combined screen-space lighting option migrates to ambient occlusion.
The original graphics toggle bypasses the enhancements.

## Diffuse transport

The [Aether GI implementation in Spartan Engine](https://github.com/PanosK92/SpartanEngine/blob/4926142479744a0c7494cc1524d29467b5a4ae44/docs/rendering.md#how-aether-works)
at revision `4926142479744a0c7494cc1524d29467b5a4ae44` is the source for the shaders in
[`src/render/shaders/spartan`](../src/render/shaders/spartan/).
Its [license](../src/render/shaders/spartan/license.md) is also bundled as
`licenses/spartan/rtgi.md`.

- `rtgi.cpp` places probes on 16-pixel tiles with 8-pixel subdivisions at
  discontinuities. Each subtile tests up to five positions. The per-group
  quota adjusts to the previous frame's demand within a fixed atlas.
  Each updated probe samples 64 directions across eight temporal strata.
  Directions with partial emitter coverage in history use four rays instead
  of one. Stationary probes can reuse the unblurred radiance and coverage
  atlases once settled. Each direction stores its sample count and a
  fast luminance average so coherent light changes shorten history.
  Adaptive probes search a 5×5 region of the previous grid.
- A rotating subset of probes traces an extra diffuse bounce. One in eight
  seeds low-confidence cells and one in 32 refreshes populated cells. A hit
  can reuse light gathered at earlier hits, so the number of bounces depends
  on scene coverage and time. Emissive hits have a separate brightness limit.
- Filtered probes and reflections both update the world-space radiance cache.
  Surfaces moving with the camera also use camera-relative cache cells.
  Each 8×8 reflection tile rotates through one sample per frame. Visible hits
  with sufficient history refresh direct light. Other hits can trace a diffuse
  ray to gather indirect light from surfaces outside the view. Direct and
  bounced light age separately. Scene changes and camera cuts invalidate
  old entries by frame number. Cache writes resume after eight GI frames.
- Three spatial passes filter radiance before conversion to nine spherical
  harmonic coefficients. Integration combines nearby probes, cache and sky
  fallback, and short-range visibility. Full-resolution here means the game's
  AO buffer, capped at 2x the guest dimensions.
- Irradiance and sky visibility share reprojection and rejection tests.
  Point-loaded FP16 history alpha packs the sample age and visibility before
  the three spatial passes. The three edge-aware filters
  use strides 1, 2 and 4. The final alpha is 1 plus filtered sky visibility,
  with zero reserved for invalid pixels. The RGB result already includes the
  Lambertian division by pi. All three composite paths use unit gain.
- `bindings.hlsli` converts Xbox AO depth, view normals, motion and jitter.
  `surface.hlsli` uses the game's world-space acceleration structures,
  stage sky, lights and headlights. Ray hits use per-triangle albedo,
  emission, roughness and metallic values. Bounced sunlight uses the
  diffuse and GGX response of the hit material. The Xbox geometry buffer
  supplies one normal per pixel and has no separate leaf classification.
  The reflection shader keeps the game's specular sampling and screen detail
  separate from the light it writes to the cache.

The camera projection used by reflection hits and probe history includes
both the Xbox viewport offset and the current temporal jitter. Motion vectors
exclude jitter, so reprojection adds the previous minus current jitter once.
Camera-relative reprojection preserves precision on nearby surfaces.
Probes track sky and emitter coverage separately from average hit distance.
Reflection rays test sky visibility until a cache cell has measured enough
of its surroundings. A hit contributes premultiplied radiance so bilinear
filtering across a miss fades to the cubemap once. Parked scenes trace the
room and car without the previous course's acceleration structure.

## Race frame pacing

Interpolation normally presents during guest waits. With a full grid the
guest can keep running without waiting, recording several seconds of race
updates between presents. At the next flip, service an overdue recording
even if the CPU never went idle. Spend spare time on intermediate poses
only during waits. If a replay crosses a vblank, service the retrace before
sleeping again.

The DXR buffers use the existing vertex and triangle limits. Allocate the
dynamic acceleration structures for each frame slot once. Reuse mesh
capacity across draws and upload unchanged poses directly from the recording.
The intermediate pose buffer is only needed when a chunk moves.

During interpolated races the guest needs depth for flare visibility, but
most frames have no flare to test. Draw it only while tests are running and
for 60 frames after the last one. The first test after a gap has no depth,
so it reports zero samples and the flare appears two updates later. Opaque draw-table passes that support early depth testing keep the original
transform and culling but shade pixels only on replay. Alpha-tested surfaces
still run their material shader. Each recording reuses unchanged lights
and writes dynamic vertices straight to its vertex buffer. Scene verification
skips colour readbacks for recorded detail reflections because only the
replay is guaranteed to produce that colour.

For indexed meshes, reserve one range per draw and compact the surviving
triangles in place. On D3D12 devices with GPU upload heaps, stream moving
vertices and indices into mapped video memory so the acceleration structure
builder can read them locally. Allocation or mapping failure falls back to
ordinary uploads. Set `SGT_FORCE_NO_GPU_UPLOAD_HEAP=1` to test this path.
Each DXR instance ID holds its first triangle's attribute index. Fixed
frame slices come before the course so the base fits in 24 bits regardless
of course size. The diffuse passes share one scene descriptor table and
reflections bind another.

For a Windows comparison, set `SGT_VERIFY_SCENES=1`, `SGT_PROFILE_GRID=1`
and `SGT_LOG_TELEMETRY=1`. Start the first Career Official Race on Speed
Ring 2002 with a 16-car grid. Accelerate from GO. The game log reports
the first four seconds of render intervals, excluding generated frames.
The title bar includes generated frames in its FPS figure.

With a Ryzen 9 5950X and RTX 5070 Ti, 5x resolution, 4x mirror, HDR,
HD textures, Aether GI, DLSS Ultra Performance and frame generation,
the median interval went from 101.3 to 27.1 ms and the 95th percentile
from 333.7 to 39.0 ms. Game-thread CPU time per presented frame went
from 130.5 to 25.5 ms. These are individual runs with the same Cappuccino
and class-based rival randomization, so opponent models varied. The CPU
figure includes simulation work between presents. Heavy grids can still
exceed the 16.7 ms simulation budget.

For the follow-up comparison against v1.70, the Supra and 15 opponents
were the same in every run. Use `--set game.randomizer_seed=291730`
and `--set game.randomize_career_rivals=any`. Both builds skipped the
recorded detail-reflection readback. The hardware and graphics settings
were the same as above. A second 3D application shared the GPU during all
six runs, so absolute times depend on its workload.

| Speed Ring 2002, median of three starts per build | v1.70 | Optimized |
| --- | ---: | ---: |
| Median render interval | 31.5 ms | 23.3 ms |
| 95th percentile render interval | 36.3 ms | 31.0 ms |
| Game thread per rendered frame | 27.4 ms | 21.1 ms |
| GPU per rendered frame | 19.9 ms | 15.1 ms |

GPU time uses the median of the last eight half-second telemetry windows
around the four-second grid sample. CPU and GPU work overlap.

### Busy starting grids

When two consecutive half-second samples exceed the Xbox frame budget on
the CPU and the GPU has time to spare, the renderer draws each race frame
directly. This avoids recording a full scene, drawing its depth and then
replaying it when there is no time for an intermediate picture. Interpolation
resumes with spare CPU time. The game clock, opponents, Aether GI and frame
generation settings stay the same. Direct rendering can shade more pixels
before upscaling, which can raise GPU time.

For the comparison with v1.73, use the settings and seed above with a 240 Hz
frame limit, VSync off and `--set game.random_starter_car=any`. The numbers
below average two alternating runs per build on the same PC, using the
first four seconds after GO in a hidden 960×540 window. CPU time adds the
game and presentation threads per real frame. Generated frames do not count.

| Speed Ring 2002 | v1.73 | Adaptive rendering |
| --- | ---: | ---: |
| 16 cars, CPU time | 23.5 ms | 16.2 ms |
| 16 cars, median render interval | 21.4 ms | 16.4 ms |
| 16 cars, 95th percentile render interval | 34.6 ms | 27.6 ms |
| 6 cars, CPU time | 10.6 ms | 10.7 ms |

The six-car runs showed no consistent gain. For a control run set
`SGT_FORCE_INTERPOLATION=1`. On Windows, `SGT_SAMPLE_GRID_CPU` can name
a file for a separate four-second sampling run. Its samples include waits
and replay work while the Xbox is idle. Use the game log for CPU timings.

### Draw calls

After the four-second grid test the profiler counts Xbox draws for ten
seconds. The total includes any partial frame at the end. The per-frame
average covers only complete game frames, before batching and shadow passes.

Each sun cascade batches adjacent visible parts with the same transform,
geometry buffers and depth state. Alpha-tested parts must also share a texture,
sampler, comparison and threshold. Culling a part splits the batch. The depth
textures use the same far depth at creation and at clear time.

In three 16-car starts per build with the settings above, batching reduced
Direct3D 12 draw calls from about 3,862 to 2,114 per rendered frame. Each
direct draw and each indirect batch counted once. The GPU still processed
about 5,175 draws per frame including shadows.

Six pairs of 16-car starts without the counters compared v1.74 with the
local changes. The run order reversed after three pairs. CPU time averaged
16.2 ms and 15.8 ms respectively. Two pairs were slower with the changes,
so the reduction in draw calls did not yield a consistent CPU gain.

When Aether GI has no history, multiple inputs can reference the current
geometry buffer. The D3D12 bridge transitions each distinct input once in
each direction and keeps all shader slots intact.

### Road markings and HUD text

Road markings reuse the clipped triangles and height corrections while the
positions, transform and road objects match. Each draw still interpolates
the current vertex attributes. For BC2 glyphs and sprites that use only
the two color endpoints, the renderer reads the CPU copy of the texture.
It keeps GPU decoding for interpolated colors because rounding can vary.

The first four seconds after GO used the same Speed Ring 2002 settings
and seed as above. Both builds used the same SDL library with the D3D12
transition fix. The comparison includes shadow batching, road markings
and HUD changes. The order reversed each pair.

| Mean per real frame | v1.74 game code | Updated |
| --- | ---: | ---: |
| 16 cars, game and presentation CPU | 16.4 ms | 15.3 ms |
| 16 cars, median render interval | 16.9 ms | 16.6 ms |
| 16 cars, 95th percentile render interval | 27.5 ms | 21.5 ms |
| 6 cars, game and presentation CPU | 10.5 ms | 9.9 ms |

CPU time improved in three of four 16-car pairs. The 95th percentile
improved in all four. Both six-car pairs improved on both measures.

### Scene lights

The title builds one light per object slot at `0x9df50`. Directional
lights use the original angle tables. The pitch and yaw update targets
the hardware slot, but the game reads the resulting vector by source
index. Specular intensity uses the larger of the red and green inputs.

The native path saves the light for transparent draws at `0x16fd40` and
preserves the signed index used by `0x16fda0`. Restoring a directional
light through `0x206300` uses the SDK's reciprocal square root and its
intermediate float rounding. Allocation, point lights, spotlights and
full tables retain the original handling.

A temporary comparison ran both paths from the same guest state. All
640,000 checks agreed on light records, saved indices, device masks,
registers and live stack values during menu and 16-car race playback.

### Matrices and material lists

The matrix reset at `0x13bc0` loads the original identity matrix and
the push at `0x14020` still resets it when the stack is full. The wheel
contact and lamp glare lookup at `0x149d90` compares up to eleven bytes
of each of twelve names. A temporary check against translated execution
matched 360,000 calls across these three entry points.

If a material needs a translated shader setup, the native draw loop
resumes at `0x172d0c` or `0x172d30` with the saved color mask and the
current material index. The deferred queue at `0x172690` separately
restores transforms and lights for transparent draws. In a 16-car start,
35,000 returns matched the expected material address and list offset.

### Aether GI mesh preparation

During race rendering, one compute group per indexed mesh transforms
the vertices, rebases the indices and calculates face normals before the
DXR acceleration structure is built. The game uploads local geometry and
one transform and material color per draw. Invalid and degenerate faces
use three equal indices, preserving the mapping between DXR primitive
indices and material data.

Recorded frames keep the local geometry and one matrix per draw. An
intermediate pose replaces only the matrices of moving draws. Uncached
geometry and unsupported devices use the CPU path. If a frame approaches the triangle limit, the CPU first compacts
the queued meshes so rejected faces cannot displace later cars. With
`SGT_VERIFY_SCENES=1` the first GPU batch logs its mesh and triangle counts.

Temporary GPU readbacks across 35 frames with both upload heap types
matched the CPU output for 2,101,262 vertices and 2,129,790 valid
triangles, including their order, normals and packed material colors.

The CPU-written buffers use three slots. Each command list writes a
marker after its last use of a slot, and the renderer waits for the GPU
before reusing an unfinished slot. The mesh shader also clamps every range
to the buffer limits, because root descriptors have no bounds checks.

### Engine audio

The 12 kHz mono engine streams keep playing when their gain reaches
zero. The SDL mixer reads the same source frames and advances the
fractional playback position, then writes silence without filtering.
Across 7,200 pulls with varying pitch and gain, the audio test matched
the original samples and queue lengths through 1,749 unmute events.

The mixer runs on its own thread. The game thread first copies every guest
value the mixer needs, and each guest sound call waits for a running mix.
The game makes most sound calls within 5 ms of a retrace, so mixing starts
6 ms after it or as soon as the game is idle. `SGT_SINGLE_THREAD_AUDIO=1`
mixes on the game thread. Set `SDL_AUDIO_DRIVER=disk` to record the output
and look for gaps.

### Native code and GPU comparison

The same Speed Ring 2002 test compared v1.75 with the scene light,
matrix, material, audio and GPU changes together. The order alternated
between pairs. Both runs in each pair had to stay below 18% total
system CPU use averaged from the countdown through the sample.
All four 16-car pairs and both six-car pairs met that condition.

| Mean per real frame | v1.75 | Updated |
| --- | ---: | ---: |
| 16 cars, game thread | 14.5 ms | 13.6 ms |
| 16 cars, presentation thread | 1.3 ms | 1.6 ms |
| 16 cars, total CPU | 15.8 ms | 15.2 ms |
| 16 cars, median render interval | 16.9 ms | 16.2 ms |
| 16 cars, 95th percentile render interval | 21.2 ms | 22.4 ms |
| 6 cars, total CPU | 11.3 ms | 10.7 ms |

Three of the four 16-car pairs improved on CPU time. In the third,
the updated build kept interpolating throughout the start. CPU time
rose from 14.7 to 17.1 ms and the 95th percentile render interval rose
from 19.3 to 27.4 ms. The table includes that pair. Both six-car
pairs improved.

### Audio thread, flare depth and recorded meshes

Three alternating pairs used the settings and seed above with the player
accelerating from GO. J is the default accelerator key. W is up on the
direction pad and leaves the car parked.

| Mean per real frame, 16 cars | Before | After |
| --- | ---: | ---: |
| Game thread | 13.9 ms | 10.9 ms |
| Median render interval | 16.1 ms | 12.7 ms |
| 95th percentile render interval | 24.8 ms | 23.8 ms |
| Real frames in four seconds | 237 | 294 |

All three pairs improved on game-thread time and median interval. The 95th
percentile did not improve consistently. With forced interpolation, skipping
unused flare depth gave most of the gain. The mirror costs about 0.2 ms.
Restoring the original car detail caps left the draw count unchanged, and
whole-program optimization gave no gain.

### Vendor frame generation

`frame_generation` uses the technology of the active upscaler, so it needs
an upscaler and Direct3D 12. `render/frame_generation.cpp` owns the SDL
swapchain hooks and each vendor has one backend file beside it.

| Upscaler | Limit |
| --- | --- |
| DLSS | x6 on RTX 50, x2 on RTX 40, unavailable on older cards |
| XeSS | x2, or the maximum the driver reports on Intel GPUs |
| FSR | x2 |

`frame_generation` is `off`, `auto` or `2` to `6`. `auto` divides the display's refresh rate by
the race frame limit. DLSS and XeSS do not accept scRGB swapchains, so with
HDR on a final pass encodes the frame as HDR10. The HUD-less image must use
the display's SDR white level, or the generator mistakes the whole scene for
HUD and distorts it. DLSS stops generating while
the window is in the background. `SGT_FRAMEGEN_LOG=1` prints the vendor logs.

### Ray Reconstruction

`ray_reconstruction` replaces the Aether GI denoisers with NVIDIA's model.
It needs an RTX GPU, Aether GI and the DLSS upscaler. If the model cannot
start, the game returns to DLSS Super Resolution and the usual denoisers.

### Frame generation under GPU load

On D3D12, SDL submits the frame before waiting for the FSR presenter
to record its copy of the previous real frame. The presentation thread
can sleep during that wait. FSR still checks its fences. The HUD is
already in the back buffer, so both real and generated frames use the
same resource copy as the SDK's default path without a separate UI plane.

Two pairs of 16-car starts used the same settings and seed as above,
with another workload using the GPU. The order reversed for the second
pair. These results cover GPU contention separately from the earlier
light-load comparison.

| Mean per real frame | Before | After |
| --- | ---: | ---: |
| Game thread | 13.4 ms | 14.2 ms |
| Presentation thread | 8.4 ms | 2.1 ms |
| Total CPU | 21.7 ms | 16.3 ms |
| Median render interval | 20.9 ms | 22.2 ms |
| 95th percentile render interval | 25.7 ms | 27.2 ms |

Both pairs used less CPU time. GPU time averaged 17.9 and 19.2 ms
respectively. The first pair delivered frames more slowly and the second
slightly faster. The six-car check also completed with frame generation
active. GPU load and interpolation mode differed between those two runs.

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

Diffuse sky light on courses uses the same dome. The cube the game binds
during a race is dim and black below the horizon (0.10 sky and 0.002
ground in linear light on one daylight course), so by day the
authored fog and ambient colours set the minimum. Before that, walls facing
away from the sun were nearly black.

Baked scenery such as trackside advert strips has no vertex normal. The
expanded geometry cache stores zero for it and the shaders derive the face
normal. Storing the inactive slot kept the normal of the previous draw, which
made the strips flicker whenever the cached copy was rebuilt.

The Xbox combiner mixes a cubemap with body colour. On unmasked painted
panels the finish determines clearcoat coverage independently of that blend.
Explicit texture masks still limit coverage. The base layer keeps its metallic
tint. The coat applies Fresnel to incoming environment light, while the second
cube contains highlights already reflected by the paint. Showroom light cards
are absent from the opaque ray geometry, so the resolve preserves their
contribution when a ray hits a darker surface behind them. The spatial
sampling pattern stays fixed because reflections have no temporal resolve.

## Garage lighting check

Quick Battle draws the room and floor to a different colour target from
the car. Collect them together until presentation and trace the parked
scene against the car's depth image. Skip the duplicate floor mask pass.
In a fresh session with Aether GI enabled, enter the Ford showroom before
starting a race. The first successful dispatch should report a parked scene,
a nonzero dynamic triangle count and reflections on. Pause the turntable
with U, hide menus with I, then compare the hood and doors using Ctrl+G.

Compare the hood and bumper of the career hub CR-X (model 151, paint 2).
The bumper uses a separate draw. A reflection texture alone should never
turn a rough dielectric into metal. Parked cars use the captured room
brightness without a lamp boost. The paint flake highlights should stay
broader than the clearcoat highlights.

## Vulkan startup check

For issue #43, enable the Khronos validation layer and set `SGT_GPU_DEBUG=1`.
Start with graphics upgrades on, HDR and upscaling off, and let the title
screen enter the first demo race. Check both 2× and 5× for pipeline errors.

The velocity and ambient occlusion variants of the reflection shader use
six samplers, or seven with a mask. The normal map, ORM map and environment
cube occupy slots even without the HD pack. Warmup and drawing must agree
on the count because SDL places three storage buffers immediately after
the samplers. Shadow pipelines also require a zero depth bias clamp on
the Vulkan device, which enables only the separate depth clamp feature.
Request Vulkan 1.1 to match the SPIR-V 1.3 compute shaders built by CMake.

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

In the garage, watch the side windows of the for-sale car on the lawn while
the camera pans. They should not alternate between bright and dark. The
game's normal matrix there is 1/1000 of the true inverse, and the shaders
test the normal's length before using it. A replayed pose must keep that
recorded scale. At full scale, only intermediate frames passed the test,
which changed the glass normal and darkened it through ambient occlusion.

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
