# AVR — Augmented Virtual Reality for WoW 1.12

Draw circles, cones, markers, arrows and freehand lines **on the 3D world** in the
vanilla (1.12) client. Use it to show raid positions, check spacing, mark where a
blink lands, or measure distances on the ground. You can share scenes with your
party or raid.

AVR is a from-scratch rewrite for 1.12, inspired by the
[original AVR](https://www.curseforge.com/wow/addons/avr) addon for Wrath of the
Lich King. It shares no code with the original.

## Requirements

The stock 1.12 client gives addons neither world positions nor the player's facing,
so AVR needs a client extension:

| Need | Provided by |
|---|---|
| Unit world positions (`UnitPosition`) | [SuperWoW](https://github.com/balakethelock/SuperWoW) and/or [ClassicAPI](https://github.com/brues-code/ClassicAPI) |
| Player facing (`GetPlayerFacing`) | ClassicAPI, or else the minimap arrow (stock) |
| Facing of other units (`UnitFacing`) | ClassicAPI (optional; for cones and arrows on other units) |
| The exact camera, and drawing on the ground | **avr.dll** (optional, recommended; see below) |

SuperWoW returns positions for players only. ClassicAPI also returns them for NPCs,
so marks on mobs need ClassicAPI.

## Installation

1. Download `AVR-<version>.zip` from the [Releases](https://github.com/medarrow/AVR/releases) page.
2. Extract it into `World of Warcraft\Interface\AddOns\`. The result should be
   `Interface\AddOns\AVR\AVR.toc`.
3. Restart the game, or log out to character select and back in.

### avr.dll (recommended)

Each release also has `avr.dll`, AVR's helper DLL (called `CamInfo.dll` up to AVR
1.1.0). With it:

- **Marks land exactly where they belong** and keep up with the view while it
  turns. The DLL gives AVR the camera the game renders with; without it AVR
  estimates the camera from the saved-view cvars, which miss wall collision and
  smoothing, and marks drift a few yards.
- **Marks are drawn in the world**, not on top of the picture. Three modes can be
  switched at the bottom of the `/avr` window or with slash commands:
  - **Ground projection** (on by default, `/avr ground on|off`): marks on terrain and
    buildings. They follow slopes, stairs and rooftops, and units, walls and trees
    in front of them hide them. Works with multisampling.
  - **Screen space** (off by default, `/avr screen on|off`): marks on everything on
    screen, trees, rocks and props too. Needs Multisampling at 1x (Video >
    Display). While it runs, ground projection waits.
  - **Mesh** (`/avr mesh 2d|3d|off|auto`): **2D** draws the marks on top of the
    picture, as without the DLL. **3D** draws them flat at their own height, hidden
    by whatever is in front, the ground included. **Auto** (the default) uses 2D
    only when neither projection is on.

To install it:

1. Put `avr.dll` next to `WoW.exe`.
2. Add the line `avr.dll` to `dlls.txt` (VanillaFixes). If an older AVR had you
   add `CamInfo.dll`, remove that line and the file.
3. Restart the game. `/avr status` shows `camera: avr.dll` and
   `ground drawing: on`.

`/avr drawing` reports what the DLL drew last frame, and `/avr caminfo off` stops
using the DLL's camera. The DLL's source and Lua API are in [dll/](dll/README.md).

## Usage

`/avr` opens the options window, where you can manage scenes and add, edit, pin and
remove marks. `/avr help` lists every command.

| Command | Effect |
|---|---|
| `/avr circle [radius] [unit\|here]` | Circle that follows a unit (default: you). `here` pins it to the ground. `fcircle` draws it filled. |
| `/avr cone [length] [angle] [unit]` | Cone in front of a unit |
| `/avr mark` | Marker on the ground where you stand |
| `/avr blink` | Marker 20 yards in front of you |
| `/avr arrow [length] [unit] [unit2]` | Arrow along a unit's facing, or from `unit` to `unit2` |
| `/avr line [length] [unit] [unit2]` | Line; give it a **Width** in the editor and it becomes a beam (rectangle) |
| `/avr donut [inner] [outer] [unit]` | Ring between two radii |
| `/avr dragon [unit]` | Dragon pattern: breath cone, tail swipe and the safe flanks (default: your target) |
| `/avr sphere [radius] [unit]` | 3D sphere, cut by the terrain (see below) |
| `/avr cylinder [radius] [height] [unit]` | 3D cylinder |
| `/avr cone3d [length] [angle] [unit]` | 3D cone from the unit along its facing |
| `/avr marker <1-8\|skull\|...> [here\|cursor\|unit]` | Drop a raid marker; `/avr marker clear [n]` removes one or all |
| `/avr range [radius]` | Circle around you that turns red when a group member is inside it |
| `/avr groupmarks [range]` | Hexagon under each nearby group member |
| `/avr draw`, `/avr measure` | Mouse tools: drag with the left button, right-click to finish |
| `/avr scene <name>` | Switch to a scene, creating it if needed |
| `/avr clear` | Empty the current scene |
| `/avr share` | Send the current scene to your party or raid |
| `/avr sync on\|off` | Send the current scene again whenever you change it |
| `/avr receive auto\|ask\|off` | Take scenes others share straight away, ask first, or ignore them |
| `/avr lock on\|off`, `/avr lock assists on\|off` | As group leader: only you (and your assists) may share drawings |
| `/avr on\|off` | Turn drawing on or off |
| `/avr status` | Show what AVR is reading from the client |

A unit can be a token (`player`, `target`, `party2`, `raid14`, `focus`,
`nameplate3`, a GUID) or a player's name.

### Shape settings

Every shape that follows a unit has these in the editor:

- **Unit / name 2**: a second anchor. The shape then faces from the first unit to
  the second, whatever way they face. Arrows and lines run from one to the other.
- **Centre between**: puts the shape half way between the two anchors (an arrow or
  line then gets its own length, centred there).
- **End gap (yd)**: arrows and lines start and stop this far from the anchors.
- **Forward / Right / Up (yd)**: moves the shape along its facing, or up.

**Pin here** fixes both anchors to the ground where they are now.

**Dragon pattern** always turns with its unit's facing (it has no Follow facing
box, and a second anchor only serves Centre between). It draws the breath cone in front (the shape's colour), the tail
swipe behind (yellow) and the safe zones at the flanks (green). The two hazard
angles, their lengths, the safe zone's inner and outer radius, and the safe
margin (degrees kept clear of both hazards) are all adjustable.

### 3D shapes

**Sphere**, **Cylinder** and **Cone (3D)** are volumes. Without a cut they are drawn
as wireframes (best with the 3D mesh). With **Cut terrain** only the line where the
shape meets the ground and buildings is drawn, instances and cities included; with
**Cut plane**, where it meets the flat plane at the anchor's feet. Both can be on.
**Filled** fills the slice. **Up** raises the shape; a cone's **Tilt** points it up
(+) or down (-).

Cut terrain needs avr.dll 2.2 or later, which traces the world. Without it the
flat plane stands in. Props such as crates and pillars aren't traced, and the
ground is looked up four times a second while a shape moves.

### Raid markers

The eight raid symbols can be dropped on the ground, like the world markers of
later expansions: from the **Raid markers** row of the window (click a symbol, then
the ground; right-click puts it at your feet; shift-click removes it) or with
`/avr marker`. `/avr marker skull cursor` in a key-bound macro drops it under the
mouse. In a raid only the leader and assists can place them; in a party anyone can.
Everyone with AVR sees them, whatever their setting for shared drawings.

### Sharing and the leader lock

**Share with group** sends the current scene; with **Sync to group** on it is
sent again two seconds after each change, and replaces the copy others already
have. **Receive** sets what happens to scenes others send: **Auto** adds them
straight away, **Ask** asks first (updates to a scene you already accepted come in
without asking), **Off** ignores them.

A leader with AVR 1.4 or later can tick **Leader lock**: then only the leader may
share drawings, plus the assists with **Assists too**. Everyone else's AVR ignores
scenes from anyone else, and refuses to send them. When the leader has no AVR (or
an older one) anyone may share. The line next to the lock says who may share right
now.

### Calibration

With avr.dll none of this is needed: AVR reads the camera directly.

Without it, AVR rebuilds the game camera from the saved-view cvars. Two values can't be read
exactly, so they are estimated:

- **Camera height:** the height of the point the camera orbits, above your feet.
  A per-race default is used. Newer ClassicAPI builds can report the exact value.
- **Field of view:** taken from the client's FoV setting.

To check them, stand on flat ground, type `/avr circle 5`, and orbit the camera
with the left mouse button:

- If the circle floats above or sinks below your feet, adjust **Camera height**.
- If the circle looks too big or too small for its radius, or slides across the
  ground as you tilt the camera, adjust **Vertical FoV**.
- If the circle swings the wrong way as you orbit, press **Flip yaw**.

**Auto** returns both values to the estimates.

## API for other addons

Besides the calls below, `AVR:PlaceMarker(n, "here"|"cursor"|unit)`,
`AVR:ClearMarker([n])`, `AVR:Ground(x, y, zTop, zBottom)` and
`AVR:Trace(x1, y1, z1, x2, y2, z2)` (the last two need avr.dll 2.2) are available.

```lua
-- Red 8-yard circle around a unit for 5 seconds
local mesh = AVR:MarkUnit("raid12", 8, 5, 1, 0, 0)

-- Circle pinned where a unit stands now (or pass x, y, z)
AVR:MarkPosition("target", nil, nil, 10, 8)

-- Range warning around you
AVR:RangeWarning(10, 20)

-- Remove a mark early
AVR:RemoveTemp(mesh)
```

These marks are temporary: they are not saved and expire after the duration you
give.

## Limitations

- Ground projection and screen space:
  - cover up to 128 yards around you, and only surfaces within 25 yards above or
    below you;
  - project straight down, so in screen space a branch over a mark gets it too;
  - fade out on surfaces steeper than about 55 degrees.
- Ground projection draws on terrain and buildings only, not on trees, rocks or
  other props.
- The 2D mesh (and everything without avr.dll) is drawn on top of the world, so
  marks show through walls and units. They are flat and look best on flat
  ground; slopes and stairs throw them off.
- Without avr.dll: when a wall pushes the camera in, marks drift until the camera
  is free again. To read the camera, AVR saves the live view into **view slot 5**
  every frame while it is drawing, so anything you saved in view 5 yourself is
  overwritten. AVR doesn't touch the camera while it has nothing to draw. With
  avr.dll, AVR never saves a view.

## License

[MIT](LICENSE)
