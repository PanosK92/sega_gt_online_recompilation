# Display aspect ratio

The Xbox application constructor at `0x16b960` sets the horizontal stretch
(`0x59cf78`), its reciprocal (`0x59cf7c`), the anamorphic flag (`0x59cf80`)
and the camera aspect (`0x59cf84`). The video mode switch at `0x16bf30`
recomputes these when changing render targets.

The port keeps the 640×480 Xbox canvas. For 16:10, SDL presents it at a
logical 640×400, which fills a 1280×800 display. The game thread reads the
camera aspect each vertical blank and updates the Xbox values. At 16:10
the horizontal stretch is 6/5 and the HUD uses 5/6 to keep its proportions.

To check the final output, use F12 during a race. The Xbox scanout capture
precedes SDL presentation and still measures 640×480 in every mode.

## Course depth bias

The course renderer at `0x2cf90` can draw a camera-following sky with fog
disabled (range flags `0x08` and `0x02`). Standing Knights Speedway Reverse
(course 26) uses an unlit sky with a polygon offset. The vertex shader
converts this offset from the Xbox W-buffer using eye-space Z, so the
draw needs its own model-view matrix even with lighting and fog disabled.

To check [#50](https://github.com/PanosK92/sega_gt_online_recompilation/issues/50),
set `SGT_FORCE_NO_GPU_UPLOAD_HEAP=1`, cap the frame rate at 60 and use
the chase camera. Watch the bridge and ENKEI signs about 600 m into the
lap. Reusing a previous draw's matrix let the sky cover the scenery for
alternating frames.

## Time Attack ghost

The main view and mirror share a translucent car pass. At `0x6e340` the game
updates it for mode 10 with `0x59cf81` clear, or mode 16 with bit `0x2000`
set at `0x4e4300`. The opacity calculation at `0x69ca0` identifies the ghost
by the value 1 at car offset `0x890`. The car slot can vary.

`0x69e30` copies the view (a subrectangle for the mirror) into the image at
`0x5e7f58` and draws the car there in passes `0x13` and `0x14`. The showroom
also uses these pass numbers. Match the image's actual colour surface in
course scenes. At `0x6a0b0` the game blends the result back through `0x180d40`.

For [#54](https://github.com/PanosK92/sega_gt_online_recompilation/issues/54),
keep both reads unfiltered and process the completed scene once. With
graphics upgrades, seed a separate ghost depth buffer from the course so
the car can pass behind scenery without blocking the road's lighting.
Exclude it from shadow casters, ray tracing, headlight sources and scene
material buffers. Interpolated frames need their own depth copy at the
current render resolution before upscaling.

To check, record a best lap, then let the ghost pass in chase view and
overtake it in bumper view. Watch the road shadows, exposure and mirror
with Aether GI enabled. A ghost ahead used to run the scene filter three
times. A ghost in the mirror sent the filter to the temporary image.
