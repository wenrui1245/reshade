# Yuri's Revenge water input add-on

Build `YRWater.vcxproj` as Release/Win32. Copy `bin/Win32/Release/YRWater.addon32`
to the directory listed as the add-on search location in `ReShade.log`. The add-on
uses ReShade API 20 and requires the x86 Direct3D 9 build of ReShade with full
add-on support. The supplied
`show_water_depth.fx` and its texture files load through the usual effect and
texture search paths. Enable `ShowWaterDepthMap` in the ReShade overlay.

Water rendering requires the running game to have loaded a `Kaleidoscope.dll`
that exports `Kaleidoscope_GetWaterCaptureViewV1`. The add-on checks this
before starting capture, including at 100% zoom. With the platform absent,
the effect passes through the original game image.

The add-on sets `WATER`, `WATERDEPTH`, `TOPMASK`, `ZBUFFER`, `game_coords`,
`surface_offset` and `is_in_game` for the shader. ReShade supplies `COLOR` and
`timer`. Capture stops when the technique is disabled. Look for `YR Water:` in
the ReShade log to distinguish an installed hook, unavailable capture, and a
successful upload with water pixels. It also reports average capture and upload
CPU times every 120 successful operations. These exclude GPU shader time.

The original FX still receives its four separate textures. The local single-pass
FX uses an L8 `WATER` mask and an RGB565 color lookup in `WATERPALETTE`. Its
default path samples every second pixel horizontally and vertically, reads only
the native terrain surface, and refreshes the mask every 100 ms with a
stationary camera. A change of camera position triggers a capture on the
same game blit. The renderer receives the camera and mask together. The FX reprojects that mask
to the presented camera and verifies the live pixel against the water colors.
Ripple animation still runs per presentation. Object reflections use the same
capture cadence and half-resolution native depth. They sample `WATERWORLD`,
the native terrain surface, so cached structures and bridges can contribute
without picking up the mouse cursor or late HUD. The mask, depth and reflection
color share one captured camera and are reprojected together when scrolling.
The single-pass path compares each texture with its last successful upload.
Identical textures stay on the GPU while the waves continue to animate.
The CPU also reuses shore distances when their sampled inputs match.
The capture scans terrain in 32-sample blocks. Blocks containing only dry
ground are skipped when collecting water colors and writing the final mask.
With reflections enabled, the mask reads the same packed color and depth
samples that will be uploaded to the GPU.

The game uses `LandType == Water` at `CellClass+0xEC` in `DoCellTwinkle`.
`Tactical::Draw_Tiles` and `CellClass::Draw_It` show how those cells project
against `TacticalPos` and their native level, using a 60-by-29-pixel TMP diamond.
The add-on checks the native shroud query before sampling exposed terrain.
It projects nearby cells in terrain order and samples the native background
color. The current theater's WaterSet supplies the pure-water TMP palette
indices, including the active TMP variants. With Phobos builds that disable
the original tileset lookup, the add-on finds those tiles by the numbered
filenames in the loaded tile registry. Open water samples must pass the
native depth check before contributing colors to the palette. Shore, water cliff, water cave,
and bridge terrain, plus beach and nearby rock and rough cells, can use the
rendered water palette to fill ambiguous shore pixels. Those pixels must match
the neighboring water level in the native depth buffer. The add-on uses the native bridge
overlay position and opaque SHP frame pixels to exclude the bridge deck. The
water mask can extend into transparent parts of the overlay and the water
under the deck. The native shadow frame identifies shaded water separately.
Inside an occupied building foundation, exposed water is checked against the
native depth and colors sampled from water outside the foundation. The
single-pass effect also recognizes the engine's half-bright shadow colors.
The bridge shadow admits the native one-unit shadow depth bias for known water
colors. In the single-pass effect, shaded water uses the same animated waves as
lit water, with native half-bright lighting applied to added color, highlights
and reflected objects. The opaque deck and piers still occlude the water.

`WATERDEPTH` is a color multiplied by a shore distance factor, because the FX
computes `length(WATERDEPTH.rgb) / length(WATER.rgb)`. This is visual bathymetry.
`ZBUFFER` separately exposes the native final-frame 16-bit depth values and
honors the game's scroll offset. Mixed TMPs have no per-pixel material flag,
so palette matching can miss parts of custom shore art that use colors outside
the theater's pure-water ramp. The shore mask also checks the TMP extra
graphics on coastal cells, using their pixel indices and the native depth
buffer where the TMP supplies a depth plane.

The native entry at `0x4F45B0` is checked before installing the producer, based
on the shipped `gamemd.exe` image with timestamp `0x3BDF544E` and image size
`0x793000`. Its original display call still executes once. The producer copies
the frame on the game thread and hands owned buffers to ReShade. The D3D9 thread
never reads game objects.

With the updated single-pass effect and a Kaleidoscope build that exports
`Kaleidoscope_GetWaterCaptureViewV1`, water capture follows the tactical
camera when zoom changes. The export supplies the unscaled terrain surface,
camera dimensions and the rectangle presented to the player. The effect uses
`yr_viewport` and `yr_camera_size` to map the final pixels back to that camera.
The original four-texture effect still requires the native unscaled canvas.
