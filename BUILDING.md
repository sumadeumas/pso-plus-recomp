# Building it, in plain language

This page assumes you've never built anything like this before. You'll type a few commands; the scripts do
the rest and tell you exactly what's wrong if something is missing.

## What's going on (the 30-second version)

A GameCube game is a program written for the GameCube's processor (a PowerPC chip). The PS4 has a
completely different processor, so it can't run that program as it is.

An **emulator** solves this by pretending to be a GameCube while the game runs, instruction by
instruction. This project does something else: it **translates** the whole game into C (a programming
language) once, on your PC, and then compiles that C into a normal PS4 program. Think of it as translating a
book once instead of having an interpreter read it aloud every time.

To translate correctly, the translator has to know where each piece of the game's code starts and ends.
That's where **pso-decomp** comes in. It's a separate community project that took the game apart and
named every one of its roughly 27,000 functions. You don't need to understand it or do anything with it:
`setup.py` downloads just its list of functions (a text file of names and addresses) and the translator
reads that. That's all "using the decomp" means here.

The result runs on a **PS4** or on **Windows**, from the same source. Either way you build it on a Windows
PC. You can do both: the steps share most of the work.

Some things can't be shared online, so you supply them yourself:

1. **The game.** The translator works on the game's own code, which is copyrighted. You need your own
   disc image.
2. **PS4 only: two Sony graphics files.** The PS4's normal graphics driver can't build shaders (the small
   programs that draw things on the GPU) while a game runs, and this project needs to. The version of the
   driver from Sony's developer firmware can. RetroArch for PS4 uses the same two files, which is the
   usual place people get them.

## What you need

- A Windows 10 or 11 PC with about 10 GB free.
- For the PS4 version: a jailbroken PS4 running GoldHEN (to install the result).
- Your copy of **Phantasy Star Online Episode I & II Plus, USA version** (game ID GPOE8P) as an `.iso`,
  `.gcm` or `.ciso` file. Other regions and versions won't work. Setup checks this and tells you.
- For the PS4 version, the two Sony files:
  - `libScePigletv2VSH.sprx` (744,208 bytes)
  - `libSceShaccVSH.sprx` (10,394,272 bytes)

  These are the 4.74 developer-firmware builds. RetroArch for PS4 ships exactly these in its
  `sce_module` folder, so you can copy them from your RetroArch install. Setup checks they're the right
  ones by their checksums, so you can't get it wrong silently.

## Step 1: install the programs it uses

Open **PowerShell** (Start menu → type "PowerShell"). Paste these lines one at a time. Each installs
something; if it says it's already installed, that's fine.

Everyone:

```powershell
winget install --id Python.Python.3.12
```
```powershell
winget install --id Git.Git
```

For the PS4 version:

```powershell
winget install --id 7zip.7zip
```
```powershell
winget install --id Microsoft.DotNet.Runtime.8
```

For the Windows version (Microsoft's C compiler; a big download, and it takes a while):

```powershell
winget install --id Microsoft.VisualStudio.2022.BuildTools --override "--quiet --wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"
```

What they're for: **Python** runs the build scripts; **Git** downloads the source code and the decomp's
function list; **7-Zip** unpacks the PS4 compiler; **.NET** runs the tool that makes the PS4 package;
**Visual Studio Build Tools** compile the Windows version.

Close PowerShell and open a new one afterwards, so it can find what you just installed.

## Step 2: download this project

```powershell
git clone https://github.com/<owner>/<this repository>.git PSOPS4
```
```powershell
cd PSOPS4
```

(Use the address from the green **Code** button on the repository's GitHub page.)

## Step 3: run setup

For the PS4, put the two `.sprx` files together in any folder. Then run this, with your own paths in the
quotes:

```powershell
python setup.py --disc "D:\Games\PSO Plus.iso" --modules "D:\PS4 files"
```

For Windows only:

```powershell
python setup.py --disc "D:\Games\PSO Plus.iso" --windows
```

It goes through six steps and prints each one:

1. checks the programs from step 1 are there;
2. downloads pso-decomp's function list;
3. PS4: downloads the two compilers, about 530 MB: **LLVM** (turns C into PS4 machine code) and the
   **OpenOrbis PS4 toolchain** (the PS4-specific parts: system libraries, signing, packaging). They go in
   the project's `toolchain` folder, and nothing is installed on your system;
4. unpacks your game into the `disc` folder and checks it's the right version;
5. PS4: copies the Sony files into `ps4_modules` and checks them;
6. translates the game into C (the `gen` folder). This takes a few minutes.

If something's missing or wrong, it stops and says what to do. Fix that and run the same command again:
finished steps are skipped.

## Step 4 (Windows): build and play

```powershell
python build.py
```
```powershell
build\host\psorecomp.exe disc
```

The first build takes a while. The game starts in a window; the README lists the controls (an Xbox-style
controller or the keyboard). Saves go in the `save` folder.

## Step 4 (PS4): build the package

```powershell
python build_ps4.py
```

The first build compiles a lot of code and takes a while; later ones only redo what changed. The result
is:

    build\ps4\pkg\IV0000-PSOR00001_00-PSORECOMP0000000.pkg

It contains the game, its data from your disc and the Sony files, so it's large (about 1.5 GB).

## Step 5 (PS4): install it

Copy the `.pkg` to the PS4 (a USB stick, or GoldHEN's FTP server) and install it with GoldHEN's
**Package Installer**. It shows up on the home screen as "PSO Episode I & II Plus (recomp)".

Your saves, settings and log end up in `/data/psorecomp/` on the console. If something goes wrong,
`/data/psorecomp/log.txt` is the first place to look.

## Optional: PlayStation button prompts

The game's prompts show GameCube buttons (A, B, X, Y, Z…). `tools/make_ps_buttons.py` redraws them as
PlayStation buttons. It starts from the game's own button pictures, so those have to be saved from the
running game first:

1. On the PS4, add the line `texdump=1` to `/data/psorecomp/psorecomp.cfg` (with an FTP client connected
   to GoldHEN's FTP server). Start the game and go as far as the field with the HUD showing (Forest 1 is
   plenty), opening the menu on the way. Every texture the game shows is saved to
   `/data/psorecomp/textures/dump/`.
2. Copy `CBE29DD1.tga`, `D66C0884.tga`, `CA75E765.tga` and `3439219D.tga` from there into the project's
   `textures\dump` folder on the PC. Then take the `texdump=1` line out again: saving textures slows the
   game down.
3. Run:
   ```powershell
   python -m pip install numpy scipy pillow
   ```
   ```powershell
   python tools\make_ps_buttons.py
   ```
   ```powershell
   python build_ps4.py
   ```
   and install the new package. (`buttons=gc` in the settings file switches back to the GameCube art.)

## When the project updates

```powershell
git pull
```

then `python build_ps4.py` or `python build.py` again. Both re-translate the game by themselves when
they need to.
