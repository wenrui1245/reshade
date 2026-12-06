# Yuri's Revenge water input add-on

Build `YRWater.vcxproj` as Release/Win32. Copy `bin/Win32/Release/YRWater.addon32`
to the directory listed as the add-on search location in `ReShade.log`. The add-on
uses ReShade API 20 and supports the x86 Direct3D 9 path. The supplied
`show_water_depth.fx` and its texture files load through the usual effect and
texture search paths. Enable `ShowWaterDepthMap` in the ReShade overlay.

The add-on sets `WATER`, `WATERDEPTH`, `TOPMASK`, `ZBUFFER`, `game_coords`,
`surface_offset` and `is_in_game` for the shader. ReShade supplies `COLOR` and
`timer`. Capture stops when the technique is disabled. Look for `YR Water:` in
the ReShade log to distinguish an installed hook, unavailable capture, and a
successful upload with water pixels.

The game uses `LandType == Water` at `CellClass+0xEC` in `DoCellTwinkle`.
`Tactical::Draw_Tiles` and `CellClass::Draw_It` show how those cells project
against `TacticalPos` and their native level, using a 60-by-29-pixel TMP diamond.
The add-on checks the same visibility flag and shroud query used by twinkles.
It projects nearby cells in terrain order and samples the native background
color. It uses the final view and native Z ring to exclude cover. For simple
TMPs with a depth plane, it uses the rasterizer's original base-plus-TMP-byte
comparison. For other TMPs it uses terrain geometry, occupied building and
bridge cells, and background versus composite color.

`WATERDEPTH` is a color multiplied by a shore distance factor, because the FX
computes `length(WATERDEPTH.rgb) / length(WATER.rgb)`. This is visual bathymetry.
`ZBUFFER` separately exposes the native final-frame 16-bit depth values and
honors the game's scroll offset. Mixed land and water art within a single tile
has no per-pixel water flag. Cells whose terrain type is not Water keep their
original appearance. Extra cliff graphics and variant TMPs can require a finer
mask than this first implementation provides.

The native entry at `0x4F45B0` is checked before installing the producer, based
on the shipped `gamemd.exe` image with timestamp `0x3BDF544E` and image size
`0x793000`. Its original display call still executes once. The producer copies
the frame on the game thread and hands owned buffers to ReShade. The D3D9 thread
never reads game objects. The shader's original `W-168` by `H-32` texture layout
requires a matching, unscaled game canvas. Different sidebar layouts,
camera zoom and GPU-native game canvas paths need separate verification.
