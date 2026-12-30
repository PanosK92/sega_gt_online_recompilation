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
