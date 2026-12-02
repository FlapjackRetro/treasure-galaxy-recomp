# Treasure Galaxy! (DOS) recomp

Static recompilation of The Learning Company's 1994 DOS game *Treasure
Galaxy!* (`TGX.EXE`, v1.0) to native C, using the
[pcrecomp](https://github.com/sp00nznet/pcrecomp) toolbox. Runs natively on
**Linux and Windows** (no DOSBox, no emulator): the game's 16-bit x86 code is
lifted to C and linked against a small DOS/BIOS/VGA/mouse/XMS/Sound Blaster
runtime on SDL2.

Forked from [outnumbered-recomp](https://gitlab.seaofsimulation.org/root/outnumbered-recomp)
(same publisher, same runtime), with the hardware this later title needs added:
VGA mode 12h, an INT 33h mouse driver, an XMS driver, and a Sound Blaster 2.0
with DMA and IRQ.

## Build and play

Use your own installed copy of *Treasure Galaxy!* for DOS, version 1.0.
Find the folder containing `TGX.EXE`, `TG001.DAT`, `TG002.DAT`, and
`TG003.DAT`. Keep it writable so the game can save players in `TGUSERS.DAT`.

The examples use two folders side by side. Download and extract the repository
or clone it beside your game folder, then open a terminal in the repository
folder (the one containing `install.bat`).

```text
Games/
  Galaxy/                 ← TGX.EXE and the .DAT files
  treasure-galaxy-recomp/ ← install.bat and tools/
```

If your game lives elsewhere, replace `..\Galaxy` (Windows) or `../Galaxy`
(Linux) with the path to that folder. The first build needs internet access
to download the build tools or pcrecomp.

### Windows

1. In PowerShell, run the installer from the repository folder.

   ```powershell
   .\install.bat "..\Galaxy"
   ```

   It uses MSYS2 in `C:\msys64`, installs the compiler and SDL2, and builds
   the game. On an existing MINGW64 installation, its package manager can
   replace `sdl2-compat` with SDL2. If MSYS2 is missing, it uses `winget`. If you have
   neither, install MSYS2 in `C:\msys64` first. [MSYS2 installer](https://www.msys2.org/)

2. When the installer prints `Done. Run play.bat to start the game.`, double-click
   **play.bat** in the repository folder. It remembers your game folder and sets
   the DLL search path for `build\tgx.exe`. Use `play.bat` for subsequent launches.
   If opening `tgx.exe` directly gives a missing-DLL dialog such as
   `libgcc_s_seh-1.dll` or `libstdc++-6.dll`, close the dialog and start
   `play.bat` instead.

If the repository is **inside** the game folder (for example, `Galaxy\recomp\`),
you can double-click `install.bat` for step 1. It finds `TGX.EXE` in its parent
folder. For a manual build with the packages already installed, run
`python tools/build.py --game "../Galaxy"` in the **MSYS2 MINGW64** shell
and launch with `./build/tgx.exe "../Galaxy"` from that shell. If a manual
build reports that `cc1.exe` cannot find `libmpc-3.dll`, retry in the MINGW64
shell so Windows can find the compiler's DLLs.

### Linux

1. Install Python 3, Git, CMake, a C/C++ compiler, and SDL2 development headers.
   Debian and Ubuntu users can install them with this command.

   ```sh
   sudo apt install python3 git build-essential cmake ninja-build libsdl2-dev
   ```

2. From the repository folder, build the game and launch it using the same game
   folder for both commands.

   ```sh
   python3 tools/build.py --game "../Galaxy"
   ./build/tgx "../Galaxy"
   ```

On either platform, the build prints `TGX.EXE and TG001..TG003.DAT match`
when it recognizes all four files. If it warns about a missing or different
file, compare your copy with the [supported version](#supported-version).
On launch, look for The Learning Company splash screen.

## Target

| | |
|---|---|
| Binary | `TGX.EXE`, 16-bit DOS MZ, 219,006 bytes, v1.0 (May 1994), not packed |
| Toolchain | Borland C++ 1991 runtime, large model, no floating point |
| Code | image 0..0x2B330 (DGROUP 2B33h), 2,911 relocations; 1,050 functions lifted |
| Video | VGA mode 12h (640x480, 16 colours), planar; the game draws its own pointer shape |
| Input | mouse (INT 33h, required) and keyboard (the game's own INT 09h handler) |
| Memory | needs an XMS driver (HIMEM): graphics are kept in extended memory blocks |
| Sound | Sound Blaster (DSP 2.01, 8-bit auto-init DMA, IRQ 7, DMA 1) + OPL2 FM music |
| Data | `TG001.DAT`..`TG003.DAT`; players and saves in `TGUSERS.DAT` |
| Pipeline | `analyze` + `largemodel16` -> `lift16` -> runtime |

## Supported version

Only this release is supported (the title screen reads **V1.0 Copyright © 1994
The Learning Company**). The lifted code matches one exact executable, so check
your copy before building:

| File | Size | SHA-256 |
|---|---|---|
| `TGX.EXE` | 219,006 | `34b71a66d8d22f0cebfcb5be3b6e498c3c2790d1a000926c389f570b4270de4a` |
| `TG001.DAT` | 985,248 | `2f11f00955c37483ca9bb6bb10fb0b6e5e371b419835f66312ad3c6a21fc3b87` |
| `TG002.DAT` | 1,253,318 | `86560223610eb5c75da25f97f61207db53571453230a8325454b6a2ba41ca232` |
| `TG003.DAT` | 1,421,553 | `7eb27b94c408db5fe5bdd675475c0b4d52f44731b302eb7f5e206f134f228d07` |

`TGX.EXE` MD5 `9046f19f5276de5e4f803c97a07be113`, CRC32 `8389D812`.
`tools/build.py` checks all four files and warns on a mismatch. `TGUSERS.DAT`
holds your players and differs between copies. `INSTALL.EXE`, `SETUP.EXE`,
`SOUNDCHK.EXE` and `VIDEOCHK.EXE` are not used.

To check the executable yourself, run `sha256sum TGX.EXE` on Linux or
`Get-FileHash TGX.EXE` in PowerShell **from the game folder**.

## Running

```
tgx [options] [game-dir]     # finds TGX.EXE in game-dir (default: . then ..)
tgx [options] TGX.EXE [game-dir]

  --sb         Sound Blaster digital sound + FM music (default)
  --speaker    PC speaker
  --nosound    no sound
  --mhz=N      cap the guest at N million instructions/s (default 0 = no cap)
  --log        print diagnostics to the console (also TGX_LOG=1)
```

The console stays quiet unless `--log` is given or one of the debug variables
below is set; dispatch misses are still recorded in `work/tgx_misses_new.txt`.

The game is run as `TGX.EXE -GV -SB` (what the original `TGX.BAT` does); the
sound option picks `-SB`, `-SI` or `-SN`. Play with the mouse; the arrow keys
walk too. The game writes `TGUSERS.DAT` back into the game folder.

CPU use: the game polls the mouse and keyboard in a tight loop like any DOS
program. Polls that find nothing new are limited to one per millisecond (the
rest is slept), so an idle game uses a few percent of one core while real work
(scene changes) still runs at full speed. The window only converts and presents
a frame when the screen changed, at most 60 times a second.

Debug environment variables (all optional; any of them turns logging on): `TGX_LOG=1`, `TGX_TRACE=1` (DOS/BIOS/mouse calls
and dispatch misses), `TGX_SECONDS=n` (watchdog), `TGX_FRAME=out.ppm` (screen at
exit), `TGX_FRAMES=prefix` + `TGX_FRAMES_MS`, scripted input
`TGX_MOUSESEQ="x,y,buttons@ms;..."` (screen pixels), `TGX_RAWSEQ="4D@3000,CD@3500"`
(raw scan codes) and `TGX_KEYSEQ="enter@3000"`, `TGX_SBLOG=1` (DSP/DMA),
`TGX_AUDIOLOG=1` (OPL), `TGX_WAV=out.wav`, `TGX_SOUND=sb|speaker|off`, `TGX_MHZ=N`.

## Development loop

`tools/build.py` fetches the pinned pcrecomp revision into `.pcrecomp/` unless
`PCRECOMP_HOME` points at an existing checkout. For scripted tests without a
window, use `--headless --build-dir build-headless`.

```
tools/converge.sh <game-dir>     # lift -> build -> run until no new dispatch misses
```

The runtime records addresses it could not dispatch to `work/tgx_misses_new.txt`
(and prints `[miss]` lines on the console). The lifter only uses the reviewed,
committed `work/tgx_misses.txt`: a crash jumps into the middle of code, and
taking those addresses as function starts would split working functions apart.
If `work/tgx_misses_new.txt` appears after you play, send it in;
`tools/converge.sh` merges it automatically for development runs.

See `NOTES.md` for findings.

## Licence and credits

Original code here is MIT (see `LICENSE`). **Treasure Galaxy! is the copyright
of The Learning Company**; no game files are included and you must supply your
own copy. Third-party credits (pcrecomp, ymfm, SDL2, build tools) are in
`NOTICE`.
