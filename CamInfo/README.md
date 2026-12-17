# CamInfo.dll

A small DLL for the WoW 1.12.1 (build 5875) client that gives Lua the game's live camera. AVR uses it to put its drawings exactly where the game renders the world. Without it, AVR estimates the camera from the saved-view cvars. That estimate can't see collision, smoothing, or the extra look-down at long zoom.

It only reads the camera. It changes nothing in the game.

## Install

1. Put `CamInfo.dll` in the game folder, next to `WoW.exe`.
2. Add the line `CamInfo.dll` to `dlls.txt` (VanillaFixes). `deploy.cmd` does both steps.
3. Restart the game.

`/avr status` then shows `camera: CamInfo.dll 1.1.0`. `/avr caminfo off` makes AVR ignore the DLL; `/avr caminfo on` turns it back on.

## Lua API

The DLL registers the global table `CamInfo`:

| Call | Returns |
|---|---|
| `CamInfo.Get()` | `x, y, z, fx, fy, fz, rx, ry, rz, ux, uy, uz, fov, aspect, near`, or `nil` without a camera |
| `CamInfo.Project(x, y, z)` | `sx, sy, depth`: where a world point lands on the 3D view, `-1..1` from left to right and bottom to top. `depth` is the distance along the view in yards. `nil` behind the camera |
| `CamInfo.Field(offset)` | the float at `camera + offset` (`0..0x1FC`), for research |
| `CamInfo.Frame()` | how many camera updates there have been (one per rendered frame) |
| `CamInfo.OnFrame` | set it to a function and the DLL calls it every frame, right after the camera update and before the frame is drawn. Script errors show as usual |
| `CamInfo.Version` | `"1.1.0"` |

- Position: world yards, in the same frame as `UnitPosition` (x north, y west, z up). This is the eye position the game renders from.
- `f`, `r`, `u`: the rows of the camera's rotation matrix. `f` points forward and `u` points up. `r` is horizontal and points to the screen's **left**, as the client stores it.
- `fov`: in radians. The client's vertical view angle is `fov / sqrt(1 + aspect^2)`; this was checked against SuperWoW's `CursorPosition()`.

Values are read when Lua calls, so they reflect the latest camera update, including UnitXP_SP3's height, side and pitch.

**Timing.** The game runs `OnUpdate` scripts before it updates the camera, so a camera read in `OnUpdate` is one frame old. Screen-space drawing done there trails the view by a frame while it turns. Draw from `CamInfo.OnFrame` instead; AVR does. If another addon set `CamInfo.OnFrame` already, keep its function and call it from yours.

## How it works

| What | Where |
|---|---|
| Active camera | `CGWorldFrame::GetActiveCamera` 0x4818F0 |
| Camera fields | position +0x08, 3x3 matrix +0x14, near clip +0x38, fov +0x40, aspect +0x44 |
| Lua registration | `luaL_openlib` into the interface state (`FrameScript::GetContext` 0x7040D0), re-checked from a `CCamera::OnFrame` 0x511BC0 hook so it survives `/reload`. The same hook calls `CamInfo.OnFrame` (`lua_pcall` 0x6F41A0, under the client's error handler from registry ref 0x8722C8) |
| Calling DLL code from Lua | the "Lua C functions must be inside WoW.exe" check 0x42A320 is turned off, as UnitXP_SP3, SuperWoW and others do. The hooks chain |

The offsets come from UnitXP_SP3's `Vanilla1121_functions.cpp`.

## Build

`build.cmd` needs Visual Studio 2022 (the x86 toolchain). It writes `build\CamInfo.dll`. MinHook (BSD 2-clause, `third_party/minhook/LICENSE.txt`) is included.

The log goes to `CamInfo.log` next to `WoW.exe`.
