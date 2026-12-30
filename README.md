# Sega GT Online — Native PC Recompilation

![Gold Ford GT at Blue Steel Speedway in Sega GT Online with Aether GI and optical depth of field](docs/media/compare-dof-on.png)

Standalone native **Windows & Linux** recompilation of **Sega GT Online** (Original Xbox) — original Xbox game logic statically translated to C++, paired with a modern **Direct3D 12 & Vulkan** renderer, **DLSS, FSR and XeSS** upscaling with **frame generation up to x6**, optional **[Aether GI](docs/lighting.md)** with **DLSS Ray Reconstruction** on Direct3D 12, **Photo Mode**, **Custom Paint Studio**, **Parts Shop Live Dyno**, **Career Randomizer**, **DualSense & wheel rigs**, and **System Link** in one self-updating executable.

[![Download Latest Release](https://img.shields.io/badge/Download-Latest%20Release-d5f49b?style=for-the-badge&logo=github&logoColor=131b10)](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)
[![Windows x64](https://img.shields.io/badge/Windows-x64-0078D6?style=for-the-badge&logo=windows&logoColor=white)](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)
[![Linux x64](https://img.shields.io/badge/Linux-x64-FCC624?style=for-the-badge&logo=linux&logoColor=black)](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)
[![HD Texture Pack](https://img.shields.io/badge/HD%20Texture%20Pack-1.25%20GB-8fceff?style=for-the-badge)](https://www.dropbox.com/scl/fi/ftibrjxyeoxjjx9vdenf7/sega_gt_online_hd_textures.zip?rlkey=lp341sw8mdpdwcmwkfj6cd6i8&dl=1)

> **[Project Page & Interactive Sliders](https://panoskarabelas.com/ports/sega-gt-online/)** · **[Report a Bug / Suggest a Feature](https://github.com/PanosK92/sega_gt_online_recompilation/issues)**

---

## ⚠️ Before You Max Out the Graphics

**The defaults are light on purpose:** original Xbox resolution (1×) with Enhanced graphics off. Everything above that is optional and needs a GPU that can handle it.

Maxing everything out on onboard graphics or an ancient PC will absolutely cause stutters.

- **Resolution adds up fast.** 2× draws 4 times the pixels of 1×, 3× draws 9 times and 5× draws 25 times.
- **Enhanced graphics is for strong gaming PCs.** Aether GI is ray traced and the heaviest option of all.
- **Onboard or old GPU?** Stay at 1× or 2× and leave Enhanced graphics off.
- **Gaming laptop?** The game asks Windows for your strongest GPU by itself, so there's nothing to set up.

**Running slowly?** Turn Enhanced graphics off, then lower Render resolution. If it's still slow at 1× with everything off, [open an issue](https://github.com/PanosK92/sega_gt_online_recompilation/issues) with your GPU and log, because that's worth looking into.

---

## Quick Start

**European, American (US) and Japanese Xbox discs are supported.** US discs need version 1.80 or later, and Japanese discs need the newest release. You only need one copy of the game. The launcher [detects the region automatically](analysis/regions.md).

1. **Download** the standalone executable from **[GitHub Releases](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)**:
   - **Windows:** `sega_gt_online_windows.exe` — drop in any writable folder and run.
   - **Linux:** `sega_gt_online_linux` — `chmod +x sega_gt_online_linux` and run.
2. **Select your Sega GT Online ISO, XISO or extracted `default.xbe`** in the launcher and hit **Play**. Use your own legally owned disc. For an extracted copy, keep all the game folders alongside `default.xbe`. The game reads them in place.
3. **Optional HD Texture Pack (1.25 GB):** download **[sega_gt_online_hd_textures.zip](https://www.dropbox.com/scl/fi/ftibrjxyeoxjjx9vdenf7/sega_gt_online_hd_textures.zip?rlkey=lp341sw8mdpdwcmwkfj6cd6i8&dl=1)** and extract `textures/` next to the binary — **Graphics → HD textures** unlocks automatically.
4. **Live Comparison (`Ctrl+G`) & Auto-Updates:** visual upgrades are off by default. Press **`Ctrl+G`** in game to flip them on or off live, or turn on **Graphics → Enhanced graphics** in the launcher to keep them on. Both platforms self-update from GitHub Releases with SHA-256 verification and save crash dumps in `crashdumps/`.

### Play from the couch

Choose your disc in the launcher once. The launcher starts on **Play**. Press **A** on Xbox, **Cross** on PlayStation or **B** on Switch to start. Use the shoulder buttons to switch tabs, the D-pad or left stick to move and change settings, and Start to play from any tab.

- **Steam Big Picture** — Exit Steam completely, choose **Interface → Add to Steam**, then reopen Steam. The launcher adds Sega GT Online to the last account you used and backs up an existing shortcuts file as `shortcuts.vdf.sgt.bak`.
- **LaunchBox or Big Box** — Choose **Interface → Create Play executable**. Select the new `*_play.exe` file in your frontend (`*_play` on Linux). Keep it beside the original game and leave both names unchanged.
- **Other frontends** — Point them at the original executable and set the launch argument to `--play`.

All three start the game with your saved settings and return to the frontend when you quit. Open the original executable without arguments to change settings, choose another disc or check for updates.

### Cheats

All cheats are off by default. Turn them on in the **Cheats** tab before starting the game.

- **Unlock everything** opens the car catalogs, Chronicle roster, upgrade tiers, garage goods and Career stages. Stock still rotates and parts must fit your car. Use **Career season** to choose Current, First or Champion. Your earned license stays intact. Winning the First season finale before earning S leaves your previous placing in place so you can still earn promotion later.
- **Unlimited money** keeps Career funds at the game’s maximum of $9,999,999. Saving keeps that balance even after you turn the cheat off. Use another save slot to keep your original balance.
- **All cars buyable**, **Unrestricted upgrades**, **Remove speed limit**, **No parts & tire wear** and **Race cheats** are also here. With Race cheats enabled, press `F9` to finish or `F10` to win after the start.

### Exit the game

Choose **Exit to desktop** at the main menu or in the Sega GT 2002 career garage with **Y** on Xbox, **Triangle** on PlayStation, **X** on Switch or **I** on the keyboard. Confirm to close the game and launcher. Save your career first. The shortcut is on by default. You can hide it in **Mods → Exit to desktop**.

The original **Exit** in Career still returns to the main menu. Closing just the game window returns to the launcher.

On Linux, closing the launcher also closes the game or wheel calibration window it opened. If cache cleanup is in progress, the launcher waits for it to finish.

### Play your own music

The original Xbox game could play soundtracks ripped to the console's hard disk. Here you just use a folder:

1. In the launcher, open **Sound → Music folder**. This creates `music/` next to the executable.
2. Drop in **MP3, FLAC, OGG (Vorbis), WAV or WMA** files. Each folder becomes an album, and loose songs go under **My Music**.
3. Start the game, pause a race and press **Y** (Triangle on PlayStation, X on Switch or `I` on a keyboard) for **Change BGM**. Pick your album under **Change Soundtrack**.

The game reads the folder when it starts, up to 1,024 songs. Clearing the cache never touches it.

---

## Before & After

[Drag the comparison sliders on the project page](https://panoskarabelas.com/ports/sega-gt-online/). The Supra and Skyline pairs show the native PC renderer with graphics upgrades off and on. The Ford GT pair shows how depth of field works in Photo Mode.

### Toyota Supra 2.5 GT Twin Turbo — Pit Straight
*Look at the shadows under the grandstand roof, the reflections in the Supra's rear window and the texture of the asphalt.*

| Upgrades off (`Ctrl+G`) | Upgrades on (`Ctrl+G`) |
| :---: | :---: |
| ![Toyota Supra on the pit straight with graphics upgrades off](docs/media/compare-supra-off.png) | ![Toyota Supra on the pit straight with graphics upgrades on](docs/media/compare-supra-on.png) |

### Ford GT — Depth of Field at Blue Steel Speedway
*The same frozen frame in Photo Mode, with Aether GI enabled in both shots. At f/4, the GT's racing stripes stay sharp as the trackside signs fall out of focus.*

| Depth of Field Off | Depth of Field On |
| :---: | :---: |
| ![Gold Ford GT with the trackside signs in focus](docs/media/compare-dof-off.png) | ![Gold Ford GT at f/4 with the trackside signs blurred](docs/media/compare-dof-on.png) |

### Nissan Skyline GT-R — Sunset at Iron City Circuit
*Compare the light on the R34's rear glass, the shadows along the pit wall and the road surface. Both shots use the same stationary chase camera.*

| Upgrades off (`Ctrl+G`) | Upgrades on (`Ctrl+G`) |
| :---: | :---: |
| ![Blue Nissan Skyline GT-R on the Iron City starting straight with upgrades off](docs/media/compare-race-off.png) | ![Blue Nissan Skyline GT-R reflecting the sunset with Aether GI and enhanced shadows](docs/media/compare-race-on.png) |

---

## Feature Showcase

### Photo Mode (`P` / `L3+R3`)
*Freeze any 3D race, replay, showroom, or garage scene with 6-DoF Free Cam & Orbit Car, 18°–90° focal length, ±45° roll, optical thin-lens bokeh DoF, 6 real-time color grading presets, composition grids, cinematic letterbox, and clean HUD-less lossless PNG capture.*

![Photo Mode framing the Ford GT with Orbit Car, a rule-of-thirds grid and the Cinematic filter](docs/media/photo-mode.png)

### Widescreen Racing, Hood Camera & Radial Wheel Blur
| **16:9 Widescreen & 4× HD Fonts**<br>Unlocked up to 1000 FPS with auto-anchored HUD & 60 Hz Xbox physics | **Hood Camera & High-Res Mirror**<br>Chassis-mounted hood view with cascaded shadows & 1×–8× mirror scale |
| :---: | :---: |
| ![Dodge Viper GTS/R alongside a blue Subaru Impreza on Wild Country Circuit](docs/media/race-action.png) | ![Wild Country Circuit at 144 km/h from the Viper's hood with two cars in the mirror](docs/media/hood-camera.png) |

| **Curved Radial Wheel Motion Blur**<br>Depth-aware camera/object blur + curved blur on spinning wheel spokes | **Restored Online Upgrade Parts**<br>All 7 Xbox Live parts integrated into Career with clean motorsport tiers |
| :---: | :---: |
| ![Spinning wheels on an orange Honda NSX Type S at 149 km/h on Iron City Circuit](docs/media/radial-wheel-motion-blur.png) | ![GT Spec tires in the Parts Shop with grip and stability ratings](docs/media/online-upgrade-parts.png) |

### Mods, Cut Cars & Localization
| **Handpick 6-Car Grids**<br>Choose every Quick Battle rival, paint, Light Tuned setup, or Garage build | **11 Cut Disc Cars Restored**<br>Nine cars under *Unreleased & Unfinished* and two at Opel |
| :---: | :---: |
| ![6-car grid picker in Quick Battle Single Race](docs/media/handpick-opponents.png) | ![The X category in Car Maker Select shows nine cut models alongside the restored Opel dealership](docs/media/unreleased-cars.png) |

| **Greek Localization & 4× HD Fonts**<br>Full Greek translation alongside the six original game languages | **Optional HD Texture Pack (1.25 GB)**<br>~500 PBR track/showroom/garage/tire surfaces + 2,368 core BC7/BC5 UI sprites |
| :---: | :---: |
| ![Official Races selected in the Greek career menu](docs/media/language-greek.png) | ![Ford GT Concept in Car Select with the HD texture pack enabled](docs/media/hd-textures-showcase.png) |

### Christmas mode · Holiday Drive

Remember the candy canes over the starting straight? [Official Xbox Magazine Demo Disc 14](https://hiddenpalace.org/Official_Xbox_Magazine_Demo_Disc_14) included *Sega GT 2002: Holiday Drive*. The European, US and Japanese *Sega GT Online* discs all contain the decorated track, both custom liveries and A.K.I.O.’s original selection artwork.

Turn on **Mods → Cars and parts → Christmas mode**, restart the game and open **Quick Battle → Single Race**. Pick one of the three cars, then choose **Green Castle Pass Reverse**, the first course in the list, to race at **Christmas Fort Raceway**. The other tracks are still available.

| **Christmas Fort Raceway** | **A.K.I.O.** |
| :---: | :---: |
| ![Mustang approaching the candy-cane arch on Christmas Fort Raceway](docs/media/holiday-drive-race.png) | ![A.K.I.O. selected with its restored badge and thumbnail](docs/media/holiday-drive-akio.png) |
| **Ford Mustang GT390 · Wind** | **Dodge Charger R/T · Dragon** |
| ![The blue and white Wind livery on the Mustang GT390](docs/media/holiday-drive-wind.png) | ![The orange and black Dragon livery on the Charger R/T](docs/media/holiday-drive-dragon.png) |

Christmas mode is off by default. When enabled, it applies both liveries throughout the game and takes priority over **Handpick opponents**. You can drive all three cars without a Career save. On every disc, Christmas mode plays `race08.adx` from the regular soundtrack in place of the demo music loop.

---

## Videos

| [![Sega GT Online PC Port 4K 120FPS — PC RECOMPS](https://img.youtube.com/vi/8ikKN8Wbc_0/maxresdefault.jpg)](https://www.youtube.com/watch?v=8ikKN8Wbc_0) |
| :---: |
| **[Sega GT Online PC Port 4K 120FPS](https://www.youtube.com/watch?v=8ikKN8Wbc_0)** — [PC RECOMPS](https://www.youtube.com/@PCRECOMPS) |

---

## Complete Feature Overview

### Renderer & Visual Upgrades *(Off by Default — Toggle Live with `Ctrl+G`)*
| Feature | Details |
| :--- | :--- |
| **PBR & lighting** | Clear-coat metallic car paint, inferred PBR materials, per-pixel track lighting, dynamic headlights, and live environment IBL |
| **OEM Factory Car Paints** | All 813 paint slots across 175 cars upgraded to authentic manufacturer colors with per-paint PBR finishes (Solid Gloss, Classic Enamel, Metallic, Pearlescent, Deep Metallic, Polished Alloy, Race Gloss) and live Car Shop color name & finish labels beside the swatch (`Graphics → OEM car paints`) |
| **AO & GI** | Independent CORTAO ambient occlusion and optional experimental [Aether GI](docs/lighting.md) with multi-bounce diffuse lighting, adaptive screen probes and ray-traced reflections (Direct3D 12, DXR 1.1) |
| **DLSS Ray Reconstruction** | NVIDIA's AI denoiser for Aether GI, made to reduce noise in ray-traced lighting and reflections. Needs an RTX GPU, Direct3D 12 and the DLSS upscaler |
| **Shadows & SSR** | Cascaded sun shadows, dedicated player-car shadow map, headlight shadows, contact shadows, and screen-space reflections |
| **Post-processing** | Volumetric sun shafts, 16-bit HDR + GT7 tone mapping, auto-exposure, bloom, radial wheel motion blur, optical circular bokeh DoF, and FidelityFX CAS |
| **HD Texture Pack (optional)** | Curated PBR surfaces (all track roads, curbs, shoulders, grass, gravel, snow, showroom, garage, tires) and 2,368 remastered core UI/HUD/menus in BC7/BC5 |
| **Filtering** | 16× anisotropic filtering on 3D surfaces and smooth UI filtering |

### Display, Camera & Audio
| Feature | Details |
| :--- | :--- |
| **Graphics API & display** | Native Direct3D 12 (default on Windows) or Vulkan 1.1 or later (Windows & Linux) with Windowed, Borderless, or Fullscreen modes (`Alt+Enter`) |
| **Render scale** | 1× by default, with Auto or any whole scale up to 12× (`640×480` to `7680×5760`) with pixel dimensions in the launcher, plus an independent 1×–8× mirror scale |
| **DLSS, FSR & XeSS** | All three upscalers on Direct3D 12, including DLAA. Auto picks DLSS on NVIDIA, XeSS on Intel and FSR on AMD |
| **Frame generation up to x6** | One setting that uses your upscaler's own technology on Direct3D 12: DLSS up to x6 on RTX 50 or x2 on RTX 40, XeSS up to x4 on supported Intel GPUs or x2 elsewhere, and FSR x2. The launcher only offers what your setup supports |
| **Aspect & frame rate** | Switch live between 4:3, 16:10, 16:9 and 21:9 with an auto-anchored HUD. Set a 30–1000 FPS cap or run uncapped while physics stay at 60 Hz. |
| **Live camera & FOV** | Driving FOV (`40°–85°`), speed FOV (`+0°–15°`), chase distance (`-2.0 m` to `+3.0 m`), height (`-0.4 m` to `+1.2 m`), yaw stiffness, look-to-apex (`0°–15°`), hood camera, and 360° right-stick orbit |
| **Fonts & audio** | 4× re-rasterized HD bitmap fonts, HRTF 3D spatial audio, and [your own music](#play-your-own-music) in the original soundtrack menu |

### Garage, Tuning, Mods & Randomizer
| Feature | Details |
| :--- | :--- |
| **Parts Shop Live Dyno** | Real-time torque/HP curves vs. preview RPM, grip, braking, suspension stiffness/ride height, and GT/Works Spec trade-off stat card |
| **Custom Paint & Finish Studio** *(Mod)* | Respray any Garage car (`K` / `X` / `Square` / Switch `Y`): live HSV color, 12 automotive swatches, 7 PBR finishes (Gloss, Pearlescent, Metallic, Satin, Matte, Chrome), `$1,500` respray & free factory restore |
| **Restored Xbox Live content** *(Default ON)* | All 9 discontinued Xbox Live prize cars and 7 online upgrade parts integrated across Career with retroactive unlocks (both toggleable) |
| **Expanded Career mods** *(Default OFF)* | `8–16` car Career grids with spline-following starts, `1.5×–3×` Career prize multiplier, `+1` to `+20` extra laps, 6-car Quick Battle opponent picker and 11 cut disc cars (*Unreleased & Unfinished*) |
| **Seeded Career randomizer** *(Live)* | Shared-seed shuffles for Car Shop availability & prices (with Day-1 starter protection), prize cars, AI rivals, starter car, and custom starting cash for new careers (enter whole dollars from `$0` to `$9,999,999`, default `$13,000`) |
| **Showroom, QoL & System Link** | Showroom inspect/zoom/hide-UI, 360° parts preview, garage sorting & favourites, live `km/h` ↔ `MPH`, 7 languages (+ Greek), save backups & Sega GT 2002 save import, and 6-PC UDP System Link (`port 37680`). PCs on the same local network find each other automatically. **Online → Network settings → System Link** can instead list the other PCs' IP addresses, or `off` to disable it. In the game, choose **Online Mode**, then press **X** on the Gamertag screen for System Link Play. One player picks **Create Match**; the others pick **Show Next** until it appears, then **Join Match** |

### Restored car prices

Some disc prices look like placeholders. The Mustang GT Concept originally cost just $10,000, less than your $13,000 starting budget. The revised prices use similar cars in the original dealerships as a guide.

**Online prize cars** unlocks nine Xbox Live rewards at their original dealers. Two prices change to fit Career progression. The Mustang GT Concept costs $49,000 and the Jaguar XKR costs $95,000. The other seven keep their disc prices.

**Unreleased cars** adjusts seven of the eleven cut cars. The Astra Coupe Turbo costs $24,000, the M3 E36 $48,000, the M3 E46 $62,000, the Celica Liftback $15,000, the RD180 $32,000, the Brera Concept $120,000 and the A.K.I.O. $600,000.

Dealer resale and **Randomize car prices** use the active base prices. Turning either option off restores that group's disc prices before any seeded variation.

### Quick Battle car selection

Enable **Unreleased cars** or **Unlock everything** to find **Opel** (2 cars) and **X** (9 cars) after Vemac in both Quick Battle maker menus.

With **Handpick opponents** enabled, open **Quick Battle → Single Race**. Car 1 is yours. At the maker screen for any of the six cars, press **Y** (PlayStation **Triangle**, Switch **X**, keyboard **I**) to load a saved Career and pick a Garage car. It keeps its tune.

### Unreleased cars in Career

Enable **Unreleased cars** to add both Opels, the Impreza WR and all three BMWs to shuffled Career grids. Choose **Class-matched** or **Any car** under **Randomize career rivals**. **Any + S** also allows the Veyron and A.K.I.O. independently of the shop setting. The Brera, Celica Liftback and RD180 use placeholder bodies and stay out of the shuffle. Decade events use the corrected model years, and One Make races still mirror your car.

| Stock class | Restored cars |
| :--- | :--- |
| S | A.K.I.O., Veyron |
| B | Impreza WR |
| C | Brera Concept, M3 E36, M3 E46 |
| D | Astra Coupe Turbo, Speedster, RD180 |
| E | 2002 Turbo, Celica 2000GT Liftback |

Sega picks rivals by a reference lap time stored for each car. Seven cut cars still carried the RX-7 Type R's time, engine size, torque and drivetrain. They now have their own specs, and their times are estimated from a timed lap and comparable cars, so rivals suit their pace.

| Car | Original | Now |
| :--- | ---: | ---: |
| Veyron | 134.00 s | 105.00 s |
| Brera Concept | 134.00 s | 130.16 s |
| M3 E46 | 134.00 s | 133.83 s |
| RD180 | 134.00 s | 135.66 s |
| M3 E36 | 134.00 s | 138.83 s |
| Celica 2000GT Liftback | 134.00 s | 146.66 s |
| 2002 Turbo | 134.00 s | 150.83 s |

### Controls & Hardware
| Feature | Details |
| :--- | :--- |
| **Modern & classic layouts** | GT7-style analog triggers/shifting or classic Xbox controls |
| **Automatic button prompts** | In-game prompts follow the active Xbox, PlayStation or Switch controller and keyboard. Turn off **Gameplay → Driving preferences → Automatic button prompts** for the original Xbox artwork. |
| **PS5 DualSense** | Adaptive trigger resistance, tire grip-loss pulses and enhanced haptics |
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

To play with a **European, US or Japanese Xbox ISO**, follow [Quick Start](#quick-start). You can skip extraction entirely.

Developers building the shared translation from source need `default.xbe` from their own European Sega GT Online Xbox ISO, Python 3 with [`capstone`](https://pypi.org/project/capstone/), CMake 3.24+, and shader compilers.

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

This repository does **not** contain Sega GT Online, any ISO/disc image, or any original game assets. It provides only the recompilation source code and standalone PC executables to run your own **legally owned European, American (US) or Japanese Xbox copy**. Not affiliated with SEGA or WOW Entertainment.
