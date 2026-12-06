# Volumetric fog

**Not in release builds yet.** The setting is held back while it is being
finished; this page describes it for dev builds made with `-DSH_VOLFOG=ON`.

An optional layer of fog near the camera, on top of the game's own fog. It
drifts with a light wind, lies thickest as a knee-high mist over the floor,
and is pushed aside by Harry and by every monster and character that walks
through it: a moving body clears a path that closes again over a few seconds.
In dark places, where the game has no fog of its own, it shows where the
flashlight's beam crosses it, with either flashlight style, and anything
standing in the beam casts a dark shaft through it. A lit match warms the
mist around Harry with a soft, flickering glow.

## Turning it on

| Where | How |
|---|---|
| Presets | on in **High Quality**, **Ultra Quality**, **RT High** and **RT Ultra** |
| Quick menu | **Graphics 2** page (Advanced): **Volumetric Fog**, **Volumetric Fog Density** |
| `config.cfg` | `vol_fog = 1`, `vol_fog_density = 1.0` |

| Key | Default | Meaning |
|---|---|---|
| `vol_fog` | 0 | 1 = the fog layer is drawn |
| `vol_fog_density` | 1.0 | how thick it is, 0.1 to 3 |

It needs the native OpenGL renderer (`renderer = gl`). On the other renderers,
on phones and in browsers the setting does nothing and the quick menu leaves the
rows out.

## How it works

The fog is a grid around Harry, 40 m across and 10 m high in half-metre cells,
anchored to the world: walking moves which part of the world the grid covers,
not the fog in it. The mist lies on the floor under it, read from the game's
own ground data a metre at a time, so it follows stairs, slopes and kerbs; the
tops of cars and other obstacles are left out of that floor. Each frame the GPU moves the fog one step: it drifts with
the wind, settles back toward the mist's resting shape, and is cleared and
pushed sideways wherever a body moves through it. The game hands over each
character's feet and speed every frame (`pc_port/src/pc_volfog.c`).

Every 3D surface is then fogged by the stretch of grid between it and the
camera (14 samples, up to 30 m): what lies behind the fog dims, and the fog
adds its own light, the map's fog colour plus the flashlight's beam where the
beam reaches it. The beam is marched on its own, in finer steps over its reach,
and each step checks the flashlight's shadow map: fog the lamp cannot see stays
dark. The shadow map is drawn for this whenever the fog and the lamp are on,
also when the surfaces take their shadows from the ray tracer or take none.
Menus, the HUD and 2D screens are not fogged.

Cost measured in the school on an RTX 5060: 177 fps without, 145 fps with
(about 1.2 ms a frame, the beam included). The fog's shader is built at start-up when the
setting is on.

## Limits

- Where the game has no ground loaded yet (far parts of the map, the inside of
  a building seen from the street), the mist's floor is the height Harry
  stands at until the ground loads.
- The match's glow passes through whatever stands near it: it casts no shafts.
