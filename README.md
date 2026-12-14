# Phantasy Star Online Episode I & II Plus — PS4 and PC port (static recompilation)

A native PS4 and PC port of Phantasy Star Online Episode I & II Plus (PSO, GameCube, USA), made by static
recompilation. It runs on a jailbroken PS4 (GoldHEN homebrew) or on Windows. The game's PowerPC code is translated to C at build time, and a runtime
written for this project replaces the GameCube's hardware: graphics, sound, controller, disc and memory
card.

**No game files are included.** You build it from your own copy of the game; the PS4 version also needs
two Sony system files that you supply. [Building](#building) below walks through it step by step.

## Features

- **Native PS4 and Windows builds** from the same source, at 1080p on the PS4 and any window size on
  Windows.
- **Widescreen**: the 3D view fills a 16:9 screen with a wider field of view, and the HUD keeps its shape,
  pinned to the screen edges. 4:3 and stretched are there too.
- **Free Camera**: a camera the original game never had. Controls like a modern game: Swing it all the way around your character and
  tilt it up or down with the right stick. It stays where you put it instead of snapping back behind you.
- **Aim Mode** (hold R1): an over-the-shoulder camera with a crosshair, for picking targets yourself. It
  locks onto enemies (red when locked, orange when they're out of your weapon's reach). Aim with the sticks,
  and switch targets instantly with the d-pad.
- **PlayStation button prompts** on the PS4, in place of the GameCube's (optional, see
  [below](#optional-playstation-button-prompts)).
- **In-game settings menu** (L3 + R3, or F1 on Windows): screen shape, HUD shape, volume, rumble,
  Free Camera and Aim Mode. Changes apply at once and are saved.
- **Less pop-in**: the map and props are drawn twice as far as in the original game (`drawdist`, see
  [Settings file](#settings-file)).
- **Texture packs**: load replacement textures from a folder.
- **Online**: the game's network code runs on real sockets, and `server=` points it at a server of your
  choice (only tested against a local test server so far).
- Windows: Xbox-style controllers and keyboard, resizable window, borderless fullscreen.

## Status

Playable from boot through the game world, with sound and movies, at the game's own 30 frames a second.
Tested most: menus, character creation, Pioneer 2, the Forest areas with combat, and the opening of
Episode 2. Later areas and bosses are less tested.

Known issues:

- **Widescreen with the original HUD proportions** shows some graphical glitches. Assets like the menus
  were never meant to be drawn that way, so parts of them can end up misplaced or overlapping. Setting
  the HUD to stretched (in the settings menu, or `hud=stretch`) avoids them.
- Water ripples and splashes can sometimes show as black and white stripes. It hasn't been tracked
  down yet; restarting the game has cleared it so far.
- The audio's reverb and chorus aren't mixed.
- A few rarely used GameCube graphics features (indirect textures, Z textures) aren't implemented.
- Online play hasn't been tried against a real server.

## Building

You build on a Windows 10 or 11 PC, for the PS4, Windows or both, in one of two ways:

- [**Method 1: the builder script**](#method-1-the-builder-script), which installs what the build needs and
  runs every step for you;
- [**Method 2: by hand**](#method-2-by-hand), a few commands in PowerShell.

Either way, the scripts say exactly what's wrong if something is missing.

### What you need

- About 10 GB free.
- Your copy of **Phantasy Star Online Episode I & II Plus, USA version** (game ID GPOE8P) as an `.iso`,
  `.gcm` or `.ciso` file. Other regions and versions won't work; setup checks this.
- For the PS4 version:
  - a jailbroken PS4 running GoldHEN;
  - two Sony graphics files, the 4.74 developer-firmware builds:
    - `libScePigletv2VSH.sprx` (744,208 bytes)
    - `libSceShaccVSH.sprx` (10,394,272 bytes)

    The PS4's normal graphics driver can't compile shaders while a game runs, and this project needs it
    to; the developer build can. RetroArch for PS4 ships exactly these two files in its `sce_module`
    folder, so you can copy them from your RetroArch install. Setup checks them by checksum.

**About pso-decomp:** to translate the game, the build needs to know where each of the game's roughly
27,000 functions starts and what it's called. [pso-decomp](https://github.com/zeroz41/pso-decomp), a
community decompilation of the game, has that list. Setup downloads it for you, and nothing else from the
project is used, so you don't need to do anything with it.

### Method 1: the builder script

`pso_builder_gui.py`, by [CaptainTuckerRvB](https://github.com/CaptainTuckerRvB), runs the steps of
method 2 for you and shows their output.

1. Install Python. In PowerShell:
   ```powershell
   winget install --id Python.Python.3.12
   ```
2. Download [`pso_builder_gui.py`](https://github.com/sumadeumas/pso-plus-recomp/blob/main/pso_builder_gui.py)
   (the download button on that page) into the folder you want the project in, and double-click it.
3. It lists the programs the build needs. Install any marked missing with its **Install** button, then close
   the builder script and start it again so it finds them.
4. Choose PS4, Windows or both, your game image, and for the PS4 the folder with the two `.sprx` files.
5. Press **Run Full Auto-Build**. It downloads the project into a `pso-plus-recomp` folder next to the
   script, runs setup and the build, and checks the result is there. Then install the package or start the
   game as in [step 4 of method 2](#step-4-ps4-build-and-install).

To update later, press **Run Full Auto-Build** again. It also has a button for the
[PlayStation button prompts](#optional-playstation-button-prompts), once the four textures are in the
project's `textures\dump` folder.

### Method 2: by hand

#### Step 1: install the programs it uses

Open **PowerShell** (Start menu → type "PowerShell") and paste these lines one at a time. If one says
it's already installed, that's fine.

Everyone:

```powershell
winget install --id Python.Python.3.12
```
```powershell
winget install --id Git.Git
```

For the PS4 version (**7-Zip** unpacks the compiler; **.NET** runs the tool that makes the package):

```powershell
winget install --id 7zip.7zip
```
```powershell
winget install --id Microsoft.DotNet.Runtime.8
```

For the Windows version (Microsoft's C compiler; a big download that takes a while):

```powershell
winget install --id Microsoft.VisualStudio.2022.BuildTools --override "--quiet --wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"
```

Then close PowerShell and open a new one, so it finds what you just installed.

#### Step 2: download this project

```powershell
git clone https://github.com/sumadeumas/pso-plus-recomp.git
```
```powershell
cd pso-plus-recomp
```

#### Step 3: run setup

For the PS4, put the two `.sprx` files together in any folder, then run this with your own paths in the
quotes:

```powershell
python setup.py --disc "D:\Games\PSO Plus.iso" --modules "D:\PS4 files"
```

For Windows only:

```powershell
python setup.py --disc "D:\Games\PSO Plus.iso" --windows
```

Setup goes through six steps and prints each one:

1. checks the programs from step 1 are there;
2. downloads pso-decomp's function list;
3. PS4: downloads the compilers, about 530 MB: LLVM 18.1.8 and the OpenOrbis PS4 toolchain v0.5.4. They go
   in the project's `toolchain` folder; nothing is installed on your system;
4. unpacks your game into `disc` and checks it's the right version;
5. PS4: copies the Sony files into `ps4_modules` and checks them;
6. translates the game into C (`gen`), which takes a few minutes.

If something's missing or wrong, it stops and says what to do. Fix that and run the same command again;
finished steps are skipped.

#### Step 4 (PS4): build and install

```powershell
python build_ps4.py
```

The first build takes a while; later ones only redo what changed. The result is
`build\ps4\pkg\IV0000-PSOR00001_00-PSORECOMP0000000.pkg`, about 1.5 GB, since it holds the game data and
the Sony files too.

Copy it to the PS4 (USB stick, or GoldHEN's FTP server) and install it with GoldHEN's **Package
Installer**. It appears on the home screen as "PSO Episode I & II Plus". Saves, settings and the
log go to `/data/psorecomp/` on the console; if something goes wrong, `log.txt` there is the first place
to look.

#### Step 4 (Windows): build and play

```powershell
python build.py
```
```powershell
build\host\psorecomp.exe disc
```

The first build takes a while. Saves go in `save\` and settings in `psorecomp.cfg`, next to where you
start it.

### Optional: PlayStation button prompts

`tools/make_ps_buttons.py` redraws the game's GameCube button prompts as PlayStation buttons. It starts
from the game's own button pictures, which have to be saved from the running game first:

1. On the PS4, add the line `texdump=1` to `/data/psorecomp/psorecomp.cfg` (with an FTP client connected
   to GoldHEN's FTP server). Start the game and go as far as the field with the HUD showing (Forest 1 is
   plenty), opening the menu on the way. Every texture the game shows is saved to
   `/data/psorecomp/textures/dump/`.
2. Copy `CBE29DD1.tga`, `D66C0884.tga`, `CA75E765.tga` and `3439219D.tga` from there into the project's
   `textures\dump` folder. Then remove the `texdump=1` line again: saving textures slows the game down.
3. Run these, then install the new package:
   ```powershell
   python -m pip install numpy scipy pillow
   ```
   ```powershell
   python tools\make_ps_buttons.py
   ```
   ```powershell
   python build_ps4.py
   ```

`buttons=gc` in the settings file switches back to the GameCube art (`buttons=ps` shows the PlayStation
art on Windows).

### Updating

```powershell
git pull
```

Then run `python build_ps4.py` or `python build.py` again. Both re-translate the game by themselves when
they need to.

## Controls

### PS4

| PS4 pad | Does |
|---|---|
| Cross, Circle, Square, Triangle | A, B, X, Y |
| Options | Start |
| L1 | Z |
| L2 / R2 | L / R |
| R1 | Aim Mode (hold), or Z if Aim Mode is turned off |
| Left stick | Move |
| Right stick | Free Camera (or the C-stick, if Free Camera is turned off) |
| D-pad | C-stick; in Aim Mode, left / right switches target |
| L3 + R3 together | Settings menu |

### Windows

Xbox-style controller: A, B, X, Y as labelled, Start, LB = Z, LT / RT = L / R, RB = Aim Mode, d-pad = C-stick,
left stick moves, right stick = Free Camera, both sticks pressed = settings menu.

Keyboard: arrows move, Z / X / C / V = A / B / X / Y, Enter = Start, Q = Z, A / S = L / R, E = Aim Mode,
I / J / K / L = C-stick, F1 = settings menu.

Window: F11 or Alt+Enter fullscreen, F9 HUD shape, F10 screen shape.

## Settings file

`psorecomp.cfg` holds one `key=value` per line. The settings menu writes most of them for you.

| Key | Values | Effect |
|---|---|---|
| `aspect` | `4:3` (default), `wide`, `stretch` | `wide`: the 3D view fills the screen with a wider field of view |
| `hud` | (default), `stretch` | In `wide`: HUD keeps its shape, pinned to the screen edges; `stretch` stretches it |
| `volume` | 0–100 | Volume |
| `rumble` | `1`, `0` | Rumble |
| `freecam` | `1`, `0` | Free Camera on the right stick (`1`), or the right stick is the C-stick (`0`) |
| `aim` | `1`, `0` | Aim Mode on R1 (`1`), or R1 is Z (`0`) |
| `drawdist` | 1–8 (default 2) | How far the map and props are drawn, as a multiple of the original game's distance (`1`) |
| `buttons` | `ps` (default on PS4), `gc` | Which button art the prompts use |
| `texture_pack` | folder | Load `<folder>/<hash>.tga` in place of the game's textures |
| `server` | host or IP | Online: every name the game looks up goes here |
| `fullscreen` | `1` | Windows: start fullscreen |
| `scale` | 1–8 | Windows: first window size, N × 640×480 |
| `size` | `WIDTHxHEIGHT` | Windows: first window size, e.g. `1280x720` |
| `monitor` | name or number | Windows: which monitor the window opens on (after you move it, it remembers) |

## How it works

- `tools/recomp.py` turns each function in the game's executable (`PsoV3.dol`) into one C function, using
  pso-decomp's function list for where functions start and what they're called.
- Game memory is a 4 GiB block; a GameCube address is an offset into it. Data stays big-endian.
- The game's code and most of the GameCube SDK are translated as they are. The SDK libraries that talk
  to hardware (`ai ar card dsp dvd exi gx pad si vi`) are never translated: each of their functions is
  either written natively in `runtime/` (`HLE_FUNC(Name)`) or a stub that reports the call.
- Graphics go to OpenGL ES (Sony's Piglet driver on the PS4). Each GameCube colour-combiner setup becomes a
  shader made at run time, which is why the PS4 needs the developer Piglet with its shader compiler.
- `runtime/platform_ps4.c` is the PS4 side (display, pad, audio, threads); `runtime/platform_win32.c` and
  `platform_win32_gl.c` are the Windows side.

| Path | What |
|---|---|
| `setup.py` | Gets everything the build needs |
| `pso_builder_gui.py` | The builder script (method 1 of [Building](#building)) |
| `build_ps4.py` | Builds the PS4 package |
| `build.py` | Builds the Windows version; translates the game's code into C (`gen/`) for both |
| `tools/extract_disc.py` | Unpacks an ISO, GCM or CISO image |
| `tools/recomp.py` | PowerPC → C |
| `tools/make_ps_buttons.py` | Draws PlayStation buttons over the game's button textures |
| `runtime/` | The runtime: `hle_*.c` stand in for the SDK, `gx_*.c` are the renderer |
| `ps4_loader/` | The PS4 launcher (`eboot.bin`), which loads the game module |

## Credits

- **[pso-decomp](https://github.com/zeroz41/pso-decomp)** by zeroz41 and all pso-decomp contributors
  (MIT). This project wouldn't exist without it: its complete map of the game's functions is what the
  recompiler is built on, and its decompiled source is how the runtime's fixes and features find their way
  around the game.
- **[OpenOrbis PS4 Toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain)**: PS4 libraries,
  signing and packaging.
- **[LLVM](https://llvm.org)**: the compiler for the PS4 build.
- **[PL_MPEG](https://github.com/phoboslab/pl_mpeg)** by Dominic Szablewski (MIT): plays the game's movies.
- **flatz**: the patches that let Piglet use its shader compiler.
- **[RetroArch](https://github.com/libretro/RetroArch)**'s PS4 port, which showed how to run OpenGL with
  run-time shaders on the PS4.
- **GoldHEN**, which makes running homebrew on the PS4 possible.
- **[CaptainTuckerRvB](https://github.com/CaptainTuckerRvB)**: the builder script (`pso_builder_gui.py`).

## License

MIT: see [LICENSE](LICENSE). It covers this project's own code; the builder script, the bundled
PL_MPEG and the game itself are not covered (the LICENSE file says how).
