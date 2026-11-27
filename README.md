# PSO Episode I & II Plus — PS4 and Windows recompilation

Phantasy Star Online Episode I & II Plus (GameCube) running natively on a jailbroken PS4, or on Windows.
It isn't an emulator: the game's PowerPC code is translated into C once, at build time, and compiled for
the PS4's or the PC's processor. A small runtime written for this project stands in for the GameCube's
hardware: graphics, sound, controller, disc and memory card.

**No game files are included.** You build it from your own copy of the game. The PS4 version also needs
two Sony system files, which you supply too. The guide walks through everything:

**→ [BUILDING.md](BUILDING.md): how to build it, step by step, in plain language.**

The short version (the build runs on Windows for both):

    PS4:      python setup.py --disc "<your game>.iso" --modules "<folder with the two .sprx files>"
              python build_ps4.py
              then install build\ps4\pkg\IV0000-PSOR00001_00-PSORECOMP0000000.pkg with GoldHEN

    Windows:  python setup.py --disc "<your game>.iso" --windows
              python build.py
              build\host\psorecomp.exe disc

## Playing on the PS4

| PS4 pad | Does |
|---|---|
| Cross, Circle, Square, Triangle | A, B, X, Y |
| Options | Start |
| L1 | Z |
| L2 / R2 | L / R |
| R1 | Over-the-shoulder aim (hold), or Z if aiming is turned off |
| Left stick | Move |
| Right stick | Turn the camera (or the C-stick, if switched in the settings) |
| D-pad | The C-stick; while aiming, left / right switches target |
| L3 + R3 together | Settings menu |

The settings menu changes screen shape (4:3, widescreen, stretched), HUD shape, volume, rumble, the
right stick and R1. Button prompts show PlayStation buttons if the optional button art was made (see
BUILDING.md); otherwise the GameCube ones.

Saves, settings and the log are in `/data/psorecomp/` on the console: `save/`, `psorecomp.cfg` and
`log.txt`.

## Playing on Windows

An Xbox-style controller works out of the box: A, B, X, Y as labelled, Start, LB = Z, LT / RT = L / R,
RB = aim, d-pad = C-stick, left stick moves, right stick turns the camera, both sticks pressed = settings
menu. Rumble works.

Keyboard: arrows move, Z / X / C / V = A / B / X / Y, Enter = Start, Q = Z, A / S = L / R, E = aim,
I / J / K / L = C-stick, F1 = settings menu.

Window: F11 or Alt+Enter fullscreen, F9 HUD shape, F10 screen shape. The window can be resized freely and
the game renders at the window's resolution. Saves go to `save\`, settings to `psorecomp.cfg`, both next
to where you start it.

## Settings file

`psorecomp.cfg` holds one `key=value` per line. The menu writes most of them for you.

| Key | Values | Effect |
|---|---|---|
| `aspect` | `4:3` (default), `wide`, `stretch` | `wide`: the 3D view fills the screen with a wider field of view |
| `hud` | (default), `stretch` | In `wide`: HUD keeps its shape, pinned to the screen edges; `stretch` stretches it |
| `volume` | 0–100 | Volume |
| `rumble` | `1`, `0` | Rumble |
| `freecam` | `1`, `0` | Right stick turns the camera (`1`) or is the C-stick (`0`) |
| `aim` | `1`, `0` | R1 aims (`1`) or is Z (`0`) |
| `buttons` | `ps` (default on PS4), `gc` | Which button art the prompts use |
| `texture_pack` | folder | Load `<folder>/<hash>.tga` in place of the game's textures |
| `server` | host or IP | Online: every name the game looks up goes here |
| `fullscreen` | `1` | Windows: start fullscreen |
| `scale` | 1–8 | Windows: first window size, N × 640×480 |
| `size` | `WIDTHxHEIGHT` | Windows: first window size, e.g. `1280x720` |
| `monitor` | name or number | Windows: which monitor the window opens on (after you move it, it remembers) |

## Status

Playable from boot through the game world, with sound and movies, at the game's own 30 frames a second.
Tested most: menus, character creation, Pioneer 2, the Forest areas with combat, and the opening of
Episode 2. Later areas and bosses are less tested.

Known gaps: the audio's reverb and chorus aren't mixed; a few rarely used GameCube graphics features
(indirect textures, Z textures) aren't implemented; online play has only been tested against a local test
server.

## How it works

- `tools/recomp.py` turns each function in the game's executable (`PsoV3.dol`) into one C function. Where
  functions start and what they're called comes from [pso-decomp](https://github.com/zeroz41/pso-decomp),
  a full decompilation of the game; `setup.py` fetches only its function list.
- Game memory is a 4 GiB block; a GameCube address is an offset into it. Data stays big-endian, as on the
  GameCube.
- The game's code and most of the GameCube SDK are translated as they are. The SDK libraries that talk
  to hardware (`ai ar card dsp dvd exi gx pad si vi`) are never translated: each of their functions is
  either written natively in `runtime/` (`HLE_FUNC(Name)`) or a stub that reports the call.
- Graphics go to OpenGL ES (Sony's Piglet driver on the PS4). Each GameCube colour-combiner setup becomes a
  shader made at run time, which is why the PS4 needs the devkit Piglet with its shader compiler.
- `runtime/platform_ps4.c` is the PS4 side (display, pad, audio, threads); `runtime/platform_win32.c` and
  `platform_win32_gl.c` are the Windows side.

| Path | What |
|---|---|
| `setup.py` | Gets everything the build needs (see BUILDING.md) |
| `build_ps4.py` | Builds the PS4 package |
| `build.py` | Builds the Windows version; translates the game's code into C (`gen/`) for both |
| `tools/extract_disc.py` | Unpacks an ISO, GCM or CISO image |
| `tools/recomp.py` | PowerPC → C |
| `tools/make_ps_buttons.py` | Draws PlayStation buttons over the game's button textures |
| `runtime/` | The runtime: `hle_*.c` stand in for the SDK, `gx_*.c` are the renderer |
| `ps4_loader/` | The PS4 launcher (`eboot.bin`), which loads the game module |
