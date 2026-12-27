# avr.dll

AVR's helper DLL for the WoW 1.12.1 (build 5875) client. Up to version 1.1.0 it was called `CamInfo.dll`. It does two things:

- **Camera:** it gives Lua the game's live camera. AVR uses it to put its drawings exactly where the game renders the world. Without it, AVR estimates the camera from the saved-view cvars. That estimate can't see collision, smoothing, or the extra look-down at long zoom.
- **Drawing in the world:** it draws AVR's shapes into the 3D scene in three ways, each of which can be switched on and off:
  - **ground projection:** onto terrain and buildings, so they follow slopes and stairs and go behind units and walls. Works with multisampling.
  - **screen space:** onto everything on screen, props and trees too, from the depth buffer. Needs Multisampling at 1x; while it runs, ground projection stands down.
  - **3D mesh:** as flat geometry at the shapes' own height, hidden by whatever is in front, the ground included.

  Without the DLL, AVR draws on top of the picture (the 2D mesh).

It doesn't change anything else in the game.

## Install

1. Put `avr.dll` in the game folder, next to `WoW.exe`.
2. Add the line `avr.dll` to `dlls.txt` (VanillaFixes). If `dlls.txt` still has `CamInfo.dll`, remove that line. `deploy.cmd` does all of this.
3. Restart the game.

`/avr status` then shows `camera: avr.dll` and what is drawing.

- `/avr ground on|off`, `/avr screen on|off` and `/avr mesh 2d|3d|off|auto` switch the modes, as do the checkboxes and the Mesh button at the bottom of the `/avr` window. `/avr drawing` reports what the DLL drew last frame.
- `/avr caminfo off` makes AVR ignore the DLL's camera; `on` uses it again.

## Lua API: camera

The DLL registers the global table `CamInfo`. Its name is kept from `CamInfo.dll`, so addons written for 1.1.0 keep working.

| Call | Returns |
|---|---|
| `CamInfo.Get()` | `x, y, z, fx, fy, fz, rx, ry, rz, ux, uy, uz, fov, aspect, near`, or `nil` without a camera |
| `CamInfo.Project(x, y, z)` | `sx, sy, depth`: where a world point lands on the 3D view, `-1..1` from left to right and bottom to top. `depth` is the distance along the view in yards. `nil` behind the camera |
| `CamInfo.Field(offset)` | the float at `camera + offset` (`0..0x1FC`), for research |
| `CamInfo.Frame()` | how many camera updates there have been (one per rendered frame) |
| `CamInfo.OnFrame` | set it to a function and the DLL calls it every frame, right after the camera update and before the frame is drawn. Script errors show as usual |
| `CamInfo.Trace(x1, y1, z1, x2, y2, z2)` | `hx, hy, hz, fraction`: the first terrain or building surface (WMOs included) on the segment, using the client's `CWorld::Intersect` (0x672170) with the line-of-sight flags `0x100111`. `nil` when nothing is hit, there is no world, or the segment is over 150 yards (longer queries have crashed the client). Since 2.2.0 |
| `CamInfo.Ground(x, y, zTop, zBottom)` | the height of the first surface straight down from `zTop` to `zBottom`, or `nil`. Since 2.2.0 |
| `CamInfo.Version` | the DLL version, `"2.2.0"` |

- Position: world yards, in the same frame as `UnitPosition` (x north, y west, z up). This is the eye position the game renders from.
- `f`, `r`, `u`: the rows of the camera's rotation matrix. `f` points forward and `u` points up. `r` is horizontal and points to the screen's **left**, as the client stores it.
- `fov`: in radians. The client's vertical view angle is `fov / sqrt(1 + aspect^2)`; this was checked against SuperWoW's `CursorPosition()`.

Values are read when Lua calls, so they reflect the latest camera update, including UnitXP_SP3's height, side and pitch.

**Timing.** The game runs `OnUpdate` scripts before it updates the camera, so a camera read in `OnUpdate` is one frame old. Screen-space drawing done there trails the view by a frame while it turns. Draw from `CamInfo.OnFrame` instead; AVR does. If another addon set `CamInfo.OnFrame` already, keep its function and call it from yours.

## Lua API: ground drawing

The global table `AVRDecals` takes shapes in map coordinates (the `UnitPosition` frame) and draws them on the ground from the next frame on, until they are replaced or cleared. Send the whole set again whenever it changes; AVR sends it every frame.

| Call | Effect |
|---|---|
| `AVRDecals.Begin(cx, cy, half, zMid, zBand)` | starts a new set covering the square `cx ± half`, `cy ± half` (yards); only surfaces at heights `zMid ± zBand` get the shapes |
| `AVRDecals.Tri(x1, y1, x2, y2, x3, y3, r, g, b, a)` | a filled triangle; colours from 0 to 1 |
| `AVRDecals.Line(x1, y1, x2, y2, width, r, g, b, a)` | a line `width` yards wide, with soft edges |
| `AVRDecals.Tri3(x1, y1, z1, x2, y2, z2, x3, y3, z3, r, g, b, a)`, `Line3(x1, y1, z1, x2, y2, z2, width, r, g, b, a)` | the same with heights, which the 3D mesh uses (the projections ignore them) |
| `AVRDecals.End()` | shows the set |
| `AVRDecals.Clear()` | shows nothing |
| `AVRDecals.Status()` | `hooked, redrawn, tris, active, note, screen, mesh` for the last frame: whether the draw hook is in, how many world draws got the ground projection, how many triangles there were, whether anything was shown, why not, whether the screen-space pass ran, and whether the 3D mesh was drawn |
| `AVRDecals.Set(name, value)`, `Get(name)` | `enabled`, `ground` (default 1), `screen` (default 0), `mesh3d` (default 0): 0 or 1. `size`, the texture size, 512 to 4096 (default 2048). `slopeLo` and `slopeHi`, the range of `normal.up` over which steep surfaces fade out (default 0.55 to 0.75) |

How it's drawn:

1. The shapes go into a top-down texture of the square, with colour premultiplied by alpha.
2. During the opaque world pass, each fixed-function draw with normals (terrain, WMO buildings) is drawn again over itself with `ZFUNC EQUAL` and `ONE / INVSRCALPHA` blending.
3. Three texture stages, all from generated texture coordinates and texture matrices:
   - the shape texture, at the pixel's map x/y (camera-space position mapped to the map);
   - a fade for steep surfaces (camera-space normal against world up);
   - a fade for heights outside the band.
4. Fog and lighting are off for the redraw, so the shapes keep their colours.

This works with multisampling. Units, trees and props are drawn with vertex shaders and don't get the shapes. This is the "redraw" method of SeasonFX; the two mods' draw hooks chain.

**Screen space** swaps the game's screen-sized depth buffers for readable INTZ ones at the end of a frame (as SeasonFX and wowatmos do), so it starts one frame after it is switched on. After the opaque world, one full-screen pixel shader (`shaders/decal_ps.hlsl`) does three things:
1. It rebuilds each pixel's map position from depth, with the view and the projections of the world draws. The game draws the world and the far terrain in two depth bands.
2. It looks up the same top-down texture there.
3. It fades steep surfaces (with a normal from the position's screen derivatives) and heights outside the band.

With multisampling on, the depth buffer can't be read, so ground projection is used instead when it is on. If another mod already made the depth buffer readable, avr.dll leaves it alone, and then its own pass may not run.

**3D mesh** draws the triangles with their heights after the opaque world, with the world draws' view and projection, depth-tested (`LESSEQUAL`) without writing depth. They are lifted 0.04 yards above their height.

## How it works

| What | Where |
|---|---|
| Active camera | `CGWorldFrame::GetActiveCamera` 0x4818F0 |
| Camera fields | position +0x08, 3x3 matrix +0x14, near clip +0x38, fov +0x40, aspect +0x44 |
| Lua registration | `luaL_openlib` into the interface state (`FrameScript::GetContext` 0x7040D0), re-checked from a `CCamera::OnFrame` 0x511BC0 hook so it survives `/reload`. The same hook calls `CamInfo.OnFrame` (`lua_pcall` 0x6F41A0, under the client's error handler from registry ref 0x8722C8) |
| Ground drawing | `CGWorldFrame::RenderWorld` 0x482D70 brackets the 3D frame, and the weather renderer 0x67C720 marks the end of the opaque world. `DrawIndexedPrimitive` is hooked in the driver's code. `CGxDeviceD3d::ReleaseResources` 0x599900 and `Reset` free the DLL's textures |
| Calling DLL code from Lua | the "Lua C functions must be inside WoW.exe" check 0x42A320 is turned off, as UnitXP_SP3, SuperWoW and others do. The hooks chain |

The offsets come from UnitXP_SP3's `Vanilla1121_functions.cpp`.

## Build

`build.cmd` needs Visual Studio 2022 (the x86 toolchain). It writes `build\avr.dll`. MinHook (BSD 2-clause, `third_party/minhook/LICENSE.txt`) is included.

The log goes to `avr.log` next to `WoW.exe`.
