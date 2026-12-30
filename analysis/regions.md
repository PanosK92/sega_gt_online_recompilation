# Sega GT Online disc support

Select a European, US or Japanese Xbox ISO, compact XISO or extracted `default.xbe` in the launcher.
For an extracted disc, keep the full directory tree next to `default.xbe`. The executable
alone does not include the game assets. The same region and executable checks apply to all formats.
US discs need v1.80 or later. Japanese discs need the newest release.
If you have an older build, [update the game](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest) first.
The runtime reads the selected game files in place without modifying them. The launcher language, speedometer
units and save location remain the player's settings when changing discs.

| Xbox release | default.xbe bytes | Verified reference SHA-256 |
| --- | ---: | --- |
| Europe | 8,065,024 | `612a55b9a7ed8e5c06490562f423dfafc19956ec4978be0a67d3c9dd18f0f237` |
| US | 8,056,832 | `5be11442d61efbea94b4e5cf19d44dcc7af4771203208fa2d7fe86a2a03ac7e4` |
| Japan | 8,056,832 | `0dfc75333e053f7b506a8bbdab328fd836ab12fc680d02495d6ff2a99c91608e` |

## How the shared executable works

Source builds translate the European executable once. Every disc runs that gameplay
logic, so US and Japanese changes to game code are outside this compatibility profile.
The US image supplies the player's assets, language sections, controller defaults
and other game data. The runtime reports US console territory and NTSC-M for that
disc. Europe retains its PAL settings.

The Japanese disc reports Japanese console territory and NTSC-J. Its 420 data files
are identical to the European ones; only `default.xbe`, `update.xbe` and
`dashupdate.xbe` differ. The Japanese executable lists dealers in another order
(Nissan first) and uses some domestic car names (Fairlady Z, Eunos Roadster). The
translated code and the car mods index dealers in the European order, so the loader
restores that order and the European names. The launcher language still selects the text.

1. `src/xbox/disc.cpp` checks the size and SHA-256 before selecting a layout.
   The US and Japanese executables have the same size, so the hash decides.
   The existing XISO metadata normalization is limited to the known fields for
   each release. Unrecognized executables fail before section loading.
2. `src/xbox/region_data.cpp` repacks the disc's read-only tables and relocates references
   in the SDK, game and language sections. The controller setup at European
   `0x98660` and US `0x97ad0` uses the same two eight-byte tables. The US
   ordering at translated address `0x4255f8` stays intact.
3. `src/xbox/region_disc.cpp` maps the disc's file offsets to the translated virtual addresses
   and rebuilds the shared page counters used by section loads and unloads.
   The shared entry point is `0x18b40c`. The US retail entry is `0x189b1c`
   and the Japanese one is `0x18968c`.
4. `tools/translate_switches.py` compiles indirect branch destinations and sparse
   switch selectors for the shared translation. The loader places them in the
   guest address space because translated switches still read their targets there.

## Verification

From the source directory, run `python tools/smoke_test.py path/to/europe.iso path/to/usa.iso path/to/japan.iso`.
This stages a standalone executable, checks Official Events results and boots
each disc through its first game frame. Each argument can also be the path to an
extracted `default.xbe`. Any disc can be tested alone.

Developers with the reference executables can run
`python tools/region_data.py original/default.xbe --us path/to/us/default.xbe --jp path/to/jp/default.xbe`
to verify the tables. Either disc can be checked alone. Use `--write` to regenerate
`src/xbox/us_data.inc` and `src/xbox/jp_data.inc`. The tables contain offsets, address
ranges and displacements, never game data. Neither executable is needed for a normal build.
