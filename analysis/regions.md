# Sega GT Online disc support

Starting with v1.80, select a European or US Xbox ISO in the launcher. Either disc works on its own.
If you have a US disc and an older build, [update the game](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest) first.
The runtime reads the image without modifying it. The launcher language, speedometer
units and save location remain the player's settings when changing discs.

| Xbox release | default.xbe bytes | Verified reference SHA-256 |
| --- | ---: | --- |
| Europe | 8,065,024 | `612a55b9a7ed8e5c06490562f423dfafc19956ec4978be0a67d3c9dd18f0f237` |
| US | 8,056,832 | `5be11442d61efbea94b4e5cf19d44dcc7af4771203208fa2d7fe86a2a03ac7e4` |

## How the shared executable works

Source builds translate the European executable once. Both discs run that gameplay
logic, so US-specific changes to game code are outside this compatibility profile.
The US image supplies the player's assets, language sections, controller defaults
and other game data. The runtime reports US console territory and NTSC-M for that
disc. Europe retains its PAL settings.

1. `src/xbox/disc.cpp` checks the size and SHA-256 before selecting a layout.
   The existing XISO metadata normalization is limited to the known fields for
   each release. Unrecognized executables fail before section loading.
2. `src/xbox/us_data.cpp` repacks the US read-only tables and relocates references
   in the SDK, game and language sections. The controller setup at European
   `0x98660` and US `0x97ad0` uses the same two eight-byte tables. The US
   ordering at translated address `0x4255f8` stays intact.
3. `src/xbox/us_disc.cpp` maps US file offsets to the translated virtual addresses
   and rebuilds the shared page counters used by section loads and unloads.
   The shared entry point is `0x18b40c`. The US retail entry is `0x189b1c`.
4. `tools/translate_switches.py` compiles indirect branch destinations and sparse
   switch selectors for the shared translation. The loader places them in the
   guest address space because translated switches still read their targets there.

## Verification

From the source directory, run `python tools/smoke_test.py path/to/europe.iso path/to/usa.iso`.
This stages a standalone executable, checks Official Events results and boots
each image through its first game frame. Either image can be tested alone.

Developers with both reference executables can run
`python tools/us_data.py original/default.xbe path/to/us/default.xbe` to verify
the relocation table against both images. Use `--write` to regenerate
`src/xbox/us_data.inc`. The table contains offsets, address ranges and
displacements. The US executable is unnecessary for a normal build.
