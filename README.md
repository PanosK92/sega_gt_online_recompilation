# Sega GT Online — Native PC Recompilation

![Sega GT Online Native PC Recompilation — Buffalo Hill with Optical Bokeh Depth of Field](docs/media/compare-dof-on.png)

Standalone native **Windows & Linux** recompilation of **Sega GT Online** (Original Xbox) — original Xbox game logic statically translated to C++, paired with a modern **Direct3D 12 & Vulkan** renderer, **Photo Mode**, **Custom Paint Studio**, **Parts Shop Live Dyno**, **Career Randomizer**, **DualSense & wheel rigs**, and **System Link** in one self-updating executable.

[![Download Latest Release](https://img.shields.io/badge/Download-Latest%20Release-d5f49b?style=for-the-badge&logo=github&logoColor=131b10)](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)
[![Windows x64](https://img.shields.io/badge/Windows-x64-0078D6?style=for-the-badge&logo=windows&logoColor=white)](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)
[![Linux x64](https://img.shields.io/badge/Linux-x64-FCC624?style=for-the-badge&logo=linux&logoColor=black)](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)
[![HD Texture Pack](https://img.shields.io/badge/HD%20Texture%20Pack-1.25%20GB-8fceff?style=for-the-badge)](https://www.dropbox.com/scl/fi/ftibrjxyeoxjjx9vdenf7/sega_gt_online_hd_textures.zip?rlkey=lp341sw8mdpdwcmwkfj6cd6i8&dl=1)

> **[Project Page & Interactive Sliders](https://panoskarabelas.com/ports/sega-gt-online/)** · **[Report a Bug / Suggest a Feature](https://github.com/PanosK92/sega_gt_online_recompilation/issues)**

---

## Quick Start

1. **Download** the standalone executable from **[GitHub Releases](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)**:
   - **Windows:** `sega_gt_online_windows.exe` — drop in any writable folder and run.
   - **Linux:** `sega_gt_online_linux` — `chmod +x sega_gt_online_linux` and run.
2. **Select your legally owned European Sega GT Online Xbox ISO** in the launcher and hit **Play** (your ISO is never modified).
3. **Optional HD Texture Pack (1.25 GB):** download **[sega_gt_online_hd_textures.zip](https://www.dropbox.com/scl/fi/ftibrjxyeoxjjx9vdenf7/sega_gt_online_hd_textures.zip?rlkey=lp341sw8mdpdwcmwkfj6cd6i8&dl=1)** and extract `textures/` next to the binary — **Graphics → HD textures** unlocks automatically.
4. **Live Comparison (`Ctrl+G`) & Auto-Updates:** press **`Ctrl+G`** anytime in-game to flip visual upgrades on or off live. Both platforms self-update from GitHub Releases with SHA-256 verification and save crash dumps in `crashdumps/`.

---

## Launcher settings

Open a group to see its detailed controls, or search across all groups with **Ctrl+F** on Windows. **Mods** groups race rules, cars and parts, the Career randomizer, and cheats. Enable **Steering wheel** to see calibration, tuning and bindings.

**Auto** selects Direct3D 12 on Windows with a Vulkan fallback, and Vulkan on Linux. On Direct3D 12, Auto prefers DLSS on NVIDIA, XeSS on Intel and FSR on AMD or unknown adapters. If DLSS or XeSS cannot initialize, Auto tries FSR. Vulkan uses native rendering. Auto resolution rounds the display height to a multiple of 480, up to 5x, capped at 2x on Direct3D 12 adapters reporting 4 GB or less dedicated memory. Saved manual choices take priority.

**Graphics preset** changes visual effects independently of resolution, upscaling, motion blur, OEM paint and the optional texture pack. **Medium** enables materials, per-pixel lighting, filtering, tone mapping and sharpening. **High** is the default and adds environment lighting, shadows, ambient occlusion and bloom. **Ultra** adds screen-space reflections, sun shafts and depth of field. Ray tracing remains a manual option under **Materials and lighting**. Adjusting individual effects can produce a **Custom** mix. Choose **Original** to switch off enhancements, then turn **Enhanced graphics** back on to restore your mix.

## Before & After (`Ctrl+G`)

*(Drag full-width interactive comparison sliders on **[panoskarabelas.com/ports/sega-gt-online](https://panoskarabelas.com/ports/sega-gt-online/)**.)*

### Car Showroom — PBR Metallic Paint & Floor Reflections
*Clear-coat PBR car paint, live IBL, CORTAO ambient occlusion, and grounded screen-space reflections.*

| Original (`Ctrl+G` off) | Enhanced (`Ctrl+G` on) |
| :---: | :---: |
| ![Mitsubishi Lancer Evolution VI showroom with upgrades off](docs/media/compare-showroom-off.png) | ![Mitsubishi Lancer Evolution VI showroom with upgrades on](docs/media/compare-showroom-on.png) |

### Optical Depth of Field — Linear-HDR Circular Bokeh
*Thin-lens circular bokeh focused on your car, keeping nearby rivals and tarmac tack-sharp while softly blurring the background.*

| Depth of Field Off | Depth of Field On |
| :---: | :---: |
| ![Buffalo Hill with depth of field off](docs/media/compare-dof-off.png) | ![Buffalo Hill with depth of field on](docs/media/compare-dof-on.png) |

### In-Game — Sun Shafts, Cascaded Shadows & GT7 Tone Mapping
*Volumetric sun shafts, cascaded track & car shadows, 2K PBR tarmac, and 16-bit HDR GT7 highlight tone mapping.*

| Original (`Ctrl+G` off) | Enhanced (`Ctrl+G` on) |
| :---: | :---: |
| ![Toyota Celica 1600GT in-game with upgrades off](docs/media/compare-race-off.png) | ![Toyota Celica 1600GT in-game with upgrades on](docs/media/compare-race-on.png) |

---

## Feature Showcase

### Photo Mode (`P` / `L3+R3`)
*Freeze any 3D race, replay, showroom, or garage scene with 6-DoF Free Cam & Orbit Car, 18°–90° focal length, ±45° roll, optical thin-lens bokeh DoF, 6 real-time color grading presets, composition grids, cinematic letterbox, and clean HUD-less lossless PNG capture.*

![Photo Mode in Sega GT Online showing Orbit Car framing, Rule of Thirds grid, and real-time color grading controls](docs/media/photo-mode.png)

### Widescreen Racing, Hood Camera & Radial Wheel Blur
| **16:9 Widescreen & 4× HD Fonts**<br>Unlocked up to 1000 FPS with auto-anchored HUD & 60 Hz Xbox physics | **Hood Camera & High-Res Mirror**<br>Chassis-mounted hood view with cascaded shadows & 1×–8× mirror scale |
| :---: | :---: |
| ![Lotus Exige overtaking Toyota MR2 in 16:9 widescreen](docs/media/race-action.png) | ![Chassis-mounted hood camera with shadows and volumetric sunlight](docs/media/hood-camera.png) |

| **Curved Radial Wheel Motion Blur**<br>Depth-aware camera/object blur + curved blur on spinning wheel spokes | **Restored Online Upgrade Parts**<br>All 7 Xbox Live parts integrated into Career with clean motorsport tiers |
| :---: | :---: |
| ![Toyota Celica 1600GT in motion with curved radial wheel motion blur](docs/media/radial-wheel-motion-blur.png) | ![Parts Shop showing restored online upgrades and cleaned-up tier names](docs/media/online-upgrade-parts.png) |

### Mods, Cut Cars & Localization
| **Handpick 6-Car Grids**<br>Choose every Quick Battle rival, paint, Light Tuned setup, or Garage build | **11 Cut Disc Cars Restored**<br>Optional *Unreleased & Unfinished* maker unlocking cut Xbox disc models |
| :---: | :---: |
| ![6-car grid picker in Quick Battle Single Race](docs/media/handpick-opponents.png) | ![11 cut models in Car Maker Select](docs/media/unreleased-cars.png) |

| **Greek Localization & 4× HD Fonts**<br>Full Greek translation alongside all 6 original European languages | **Optional HD Texture Pack (1.25 GB)**<br>~500 PBR track/showroom/garage/tire surfaces + 2,368 core BC7/BC5 UI sprites |
| :---: | :---: |
| ![Greek localization in SEGA GT 2002 career menu](docs/media/language-greek.png) | ![HD UI panels, logos, and license badges from the optional HD texture pack](docs/media/hd-textures-showcase.png) |

---

## Videos

| [![Sega GT Online PC Port 4K 120FPS — PC RECOMPS](https://img.youtube.com/vi/8ikKN8Wbc_0/maxresdefault.jpg)](https://www.youtube.com/watch?v=8ikKN8Wbc_0) |
| :---: |
| **[Sega GT Online PC Port 4K 120FPS](https://www.youtube.com/watch?v=8ikKN8Wbc_0)** — [PC RECOMPS](https://www.youtube.com/@PCRECOMPS) |

---

## Complete Feature Overview

### Renderer & Visual Upgrades *(All Optional — Toggle Live with `Ctrl+G`)*
| Feature | Details |
| :--- | :--- |
| **PBR & lighting** | Clear-coat metallic car paint, inferred PBR materials, per-pixel track lighting, dynamic headlights, and live environment IBL |
| **OEM Factory Car Paints** | All 813 paint slots across 175 cars upgraded to authentic manufacturer colors with per-paint PBR finishes (Solid Gloss, Classic Enamel, Metallic, Pearlescent, Deep Metallic, Polished Alloy, Race Gloss) and live Car Shop color name & finish labels beside the swatch (`Graphics → OEM car paints`) |
| **AO & GI** | Independent CORTAO ambient occlusion and optional experimental [Spartan RTGI](docs/lighting.md) with adaptive screen probes and ray-traced reflections (Direct3D 12, DXR 1.1) |
| **Shadows & SSR** | Cascaded sun shadows, dedicated player-car shadow map, headlight shadows, contact shadows, and screen-space reflections |
| **Post-processing** | Volumetric sun shafts, 16-bit HDR + GT7 tone mapping, auto-exposure, bloom, radial wheel motion blur, optical circular bokeh DoF, and FidelityFX CAS |
| **HD Texture Pack (optional)** | Curated PBR surfaces (all track roads, curbs, shoulders, grass, gravel, snow, showroom, garage, tires) and 2,368 remastered core UI/HUD/menus in BC7/BC5 |
| **Filtering** | 16× anisotropic filtering on 3D surfaces and smooth UI filtering |

### Display, Camera & Audio
| Feature | Details |
| :--- | :--- |
| **Graphics API & display** | Native Direct3D 12 (default on Windows) or Vulkan (Windows & Linux); Windowed, Borderless, or Fullscreen (`Alt+Enter`) |
| **Scale & upscaling** | Up to 12× internal scale (`7680×5760`), independent 1×–8× mirror scale, DLSS/DLAA, FSR, XeSS, and 2× Frame Generation (DX12) |
| **Aspect & frame rate** | 4:3, 16:9, or 21:9 with auto-anchored HUD; 30–1000 FPS cap (or uncapped) while simulation physics remain at 60 Hz |
| **Live camera & FOV** | Driving FOV (`40°–85°`), speed FOV (`+0°–15°`), chase distance (`-2.0 m` to `+3.0 m`), height (`-0.4 m` to `+1.2 m`), yaw stiffness, look-to-apex (`0°–15°`), hood camera, and 360° right-stick orbit |
| **Fonts & audio** | 4× re-rasterized HD bitmap fonts, HRTF 3D spatial audio, and Xbox custom soundtrack (`MUSIC` / `ST.DB`) support |

### Garage, Tuning, Mods & Randomizer
| Feature | Details |
| :--- | :--- |
| **Parts Shop Live Dyno** | Real-time torque/HP curves vs. preview RPM, grip, braking, suspension stiffness/ride height, and GT/Works Spec trade-off stat card |
| **Custom Paint & Finish Studio** *(Mod)* | Respray any Garage car (`K` / `X` / `Square`): live HSV color, 12 automotive swatches, 7 PBR finishes (Gloss, Pearlescent, Metallic, Satin, Matte, Chrome), `$1,500` respray & free factory restore |
| **Restored Xbox Live content** *(Default ON)* | All 9 discontinued Xbox Live prize cars and 7 online upgrade parts integrated across Career with retroactive unlocks (both toggleable) |
| **Expanded Career mods** *(Default OFF)* | `8–16` car Career grids with spline-following starts, `1.5×–3×` Career prize multiplier, `+1` to `+20` extra laps, 6-car Quick Battle opponent picker, 11 cut disc cars (*Unreleased & Unfinished*), unrestricted upgrades, and race cheats |
| **Seeded Career randomizer** *(Live)* | Shared-seed shuffles for Car Shop availability & prices (with Day-1 starter protection), prize cars, AI rivals, starter car, and custom New Career cash (`$13,000`–`$1,000,000`) |
| **Showroom, QoL & System Link** | Showroom inspect/zoom/hide-UI, 360° parts preview, garage sorting & favourites, live `km/h` ↔ `MPH`, 7 languages (+ Greek), save backups & Sega GT 2002 save import, and 6-PC UDP System Link (`port 37680`) |

### Unreleased cars in Career

Enable **Unreleased cars** to add both Opels, the Impreza WR and all three BMWs to shuffled Career grids. Choose **Class-matched** or **Any car** under **Randomize career rivals**. **Any + S** also allows the Veyron and A.K.I.O. independently of the shop setting. The Brera, Celica Liftback and RD180 use placeholder bodies and stay out of the shuffle. Decade events use the corrected model years, and One Make races still mirror your car.

| Stock class | Restored cars |
| :--- | :--- |
| S | A.K.I.O., Veyron |
| B | Impreza WR |
| C | Brera Concept, M3 E36, M3 E46 |
| D | Astra Coupe Turbo, Speedster, RD180 |
| E | 2002 Turbo, Celica 2000GT Liftback |

### Controls & Hardware
| Feature | Details |
| :--- | :--- |
| **Modern & classic layouts** | GT7-style analog triggers/shifting or classic Xbox controls |
| **PS5 DualSense** | Adaptive trigger resistance, tire grip-loss pulses, enhanced haptics, and PlayStation button prompts |
| **Steering wheels & rigs** | Built-in calibration (`Wheel > Calibrate controls`) for wheel bases, USB pedals, clutch, handbrake, paddles, H-shifters, and force feedback |

### Original Xbox Bug Fixes
- **Same-frame photo-finish ties** — Original Xbox ranked finishers by integer 60 Hz ticks, awarding duplicate `1st` places on same-frame finishes. Finish order is now strictly enforced by continuous track progress past the line, with dead heats awarded to the player.

---

## How It Works

- **Original Xbox code** is statically recompiled into C++, preserving exact physics, AI, rules, menus, and career progression.
- **Native PC subsystems** run on **SDL3**: Direct3D 12 & Vulkan rendering, modern lighting and post-processing, HRTF 3D audio, DualSense & steering wheel input, local saves, and System Link multiplayer.
- **Single self-updating binary**: launcher, shaders, patched SDL3, and runtime libraries are all bundled inside one executable.

---

## Building from Source

You need your own legally owned **European Sega GT Online Xbox ISO** (to extract `default.xbe` for ahead-of-time translation) plus Python 3 with [`capstone`](https://pypi.org/project/capstone/), CMake 3.24+, and shader compilers.

### 1. Extract `original/default.xbe`
```bash
python -m pip install capstone==5.0.7
python tools/extract_xbe.py /path/to/sega_gt_online_eu.iso
```

### 2. Windows (Visual Studio 2022 / 2026)
Prerequisites: Visual Studio C++ toolchain, CMake, `dxc.exe` (DirectX Shader Compiler), and `glslangValidator.exe` (Vulkan SDK / glslang) on `PATH`.
```powershell
.\tools\build-sdl.ps1
.\tools\build.ps1
```
Output binary: `.local\build-native\Release\sega_gt_online.exe` (DLSS, FSR, and XeSS SDKs are fetched automatically during CMake configure).

### 3. Linux (Ubuntu / Debian)
Prerequisites: `build-essential`, `cmake`, `ninja-build`, `pkg-config`, `libfreetype-dev`, `zlib1g-dev`, X11/Wayland/Vulkan/audio dev packages (see `.github/workflows/release.yml`), and `glslangValidator` (16.x) on `PATH`.

Use the Capstone version from step 1 in the Python environment CMake selects. Ubuntu 24.04's `python3-capstone` 4.0.2 misdecodes the AIX header check and produces a build with silent menus.
```bash
bash tools/build-sdl-linux.sh
cmake -S . -B .local/build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build .local/build-linux --parallel
```
Output binary: `.local/build-linux/sega_gt_online`.

---

## Legal Notice

This repository does **not** contain Sega GT Online, any ISO/disc image, or any original game assets. It provides only the recompilation source code and standalone PC executables to run your own **legally owned European Xbox copy**. Not affiliated with SEGA or WOW Entertainment.
