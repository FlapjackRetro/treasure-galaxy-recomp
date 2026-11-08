# Notes

## Status (2026-11-08)

Verified headless on Linux (and with the SDL front end on SDL's offscreen
driver): TLC splash, book-opening animation, Sign-In (reads `TGUSERS.DAT`),
the story pages, the palace with the HUD, walking (arrow keys), out through the
EXIT door to the ship and the space scene with Orbit 1. FM music and Sound
Blaster digital audio run. 0 unhandled DOS/BIOS calls and 0 open dispatch
misses in those runs.

Builds:
- Linux, GCC/Clang, headless and SDL2.
- Windows x64: cross-compiled here with llvm-mingw (clang, UCRT) + SDL2 2.30
  MinGW package: compiles and links cleanly. **Not yet run on Windows.**
  `install.bat` builds it natively with MSYS2 (GCC).

Open:
- Retest Day Dock and Shape Station on Windows after resetting
  `work/tgx_misses.txt` (it had been polluted by the Day Dock crash).
- Play deeper (satellites, puzzles, prizes room, customization) and commit the
  new entries in `work/tgx_misses.txt` that turn up.
- `MISS 0000:FFFF` once at startup: a Borland `_INIT_` table entry whose near
  pointer is FFFFh; harmless (offsets near FFFFh are not recorded).

## Shape Station abort on Windows (2026-11-08): poisoned miss feedback

- Symptom (Windows only): Shape Station pieces out of place / no outline, then
  wild far calls (12E2:0001, 0000:002D, 8080:8080), the game re-ran its own
  startup (a call to 0000:0000) and exited with code 0.
- Cause: the earlier Day Dock crash (heap running into VGA memory, before the
  heap limit) made wild calls, and the runtime recorded them in
  `work/tgx_misses.txt`, among them 12E21h, inside fn_12D5A (Shape Station's
  piece-overlap loop). The next `install.bat` lifted with that file, so 12D5A
  was cut into pieces at 12D69/12DA3/12E21/12E48; the jumps between the pieces
  broke and the loop called 12DD9h, which is not a function start.
- Found with the new `[miss]` report (trace build: last 48 functions entered).
- Fix: the runtime writes new misses to `work/tgx_misses_new.txt`; the lifter
  only reads the reviewed `work/tgx_misses.txt`. No heuristic can tell a wild
  jump from a real entry (017C0 is a real second entry reached by a jump, 0904E
  a return address the game jumps to), so new entries are reviewed by hand.

## Day Dock: Borland helper's far entry 003D5 (2026-11-08)

- Day Dock's puzzle setup far-calls 003D:0005 (image 003D5), the far entry of
  a Borland runtime helper whose near entries (003C7, 003CF: `pop cx / push cs /
  push cx / mov cx,n`) fall through into it. Nothing else reaches the far entry,
  so it was not a function start; the dropped call sent the game off the rails.
  Added to `work/tgx_misses.txt` (fn_003C7 now tail-calls fn_003D5).

## The binary

- `TGX.EXE` (219,006 bytes) is a plain MZ: 2,911 relocations, CS:IP 0000:0000,
  SS:SP 38D1:0080, header 0x3400. Not packed.
- `Borland C++ - Copyright 1991 Borland Intl.`; startup `mov dx,2B33h`
  (DGROUP at image 0x2B330). No 8087-emulator sites, no overlays (no `FBOV`).
- Usage string: `TGX <graphic> <sound>`, `-gv` VGA, `-si` PC speaker, `-sb`
  Sound Blaster, `-sn` off. `TGX.BAT` runs `TGX.EXE -SB -GV`.

## Lift (`tools/lift_full.py`, forked from OutNumbered!)

- largemodel16's code-end heuristic stops at image 0x2A822, inside the last
  modules (2A66:, 2AC4: = the Sound Blaster library), so their far calls were
  dropped as data. The code region now runs to DGROUP, read from the startup's
  `mov dx, DGROUP`. 1,048 functions, 0 lift errors, 79 of 90 switches resolved.
- **`repnz movsb`**: the planar blitter (`fn_1DA1A`) copies each plane's row
  with `F2 A4`. On the CPU, REPNZ on a non-comparing string op repeats exactly
  like REP; pcrecomp's lift16 only repeats `repnz` for scas/cmps, so it moved
  one byte per row (pictures came out as 8-pixel-wide vertical strips). The
  lifter wrapper rewrites the prefix to `rep` for movs/stos/lods/ins/outs
  (9 sites in TGX.EXE). Worth fixing upstream in lift16.
- Removed the OutNumbered-only paths (TEMPLATE.GRA puzzle modules, INT 60h
  services, the Tandy sound-machine byte, EXEPACK).
- Dispatch-miss feedback found: the timer ISR (1E4E:004F), keyboard ISR
  (1EFF:003B), the game's SB IRQ handler (05B0:00F8), the SB library's probe
  ISRs (2AC4:03D1, 2AC4:04B0) and a few startup helpers.

## Runtime changes vs OutNumbered!

- **XMS driver.** The game will not start without one ("cannot find your
  extended memory manager") and keeps its pictures in EMBs. INT 2Fh 4300h/4310h
  report a driver whose entry point is the magic address F000:FF60;
  `dispatch_far` routes a call there to `tgx_xms()`. Functions 00h-10h; EMBs
  are host buffers (15 MB), 0Bh moves between them and conventional memory.
- **Mouse driver.** "A mouse is required": INT 33h is implemented (0-24h,
  event handler 0Ch/14h run from recomp_tick, graphics cursor 09h) and its
  vector must not point at an IRET. The pointer is drawn into the composed frame
  only, (pixel AND screen mask) XOR cursor mask, never into guest VRAM. Driver
  coordinates are 640 wide (x doubled in 320-wide modes), height per mode.
- **VGA mode 12h** (640x480x16, planar) in the EGA model; INT 10h 1007h/1009h/
  1015h/1017h. Frame composition expands 8 pixels per plane byte with a lookup
  table; the window gets XRGB8888 (no conversion in SDL).
- **Sound Blaster** (`src/recomp/sb.c`): DSP 2.01 at 220h (reset, E0h/E1h,
  10h/14h/1Ch/24h/2Ch, 40h/48h, D0h/D1h/D3h/D4h/D8h/DAh, F2h), 8237 DMA (all 4
  channels), 8259 mask (port 21h). The DMA engine runs on the guest thread from
  recomp_tick: it moves the bytes that are due by host time from guest memory to
  the mixer (stamped with their play time), counts the channel down like the
  8237 and raises IRQ 7 at the end of each block. The game plays 22 kHz 8-bit
  through auto-init DMA, 2000-byte blocks. OPL2 also answers at 228h/229h.
- **Sound Blaster library detection.** It reads BLASTER from the *shell's*
  environment by walking the MCB chain from INT 21h/52h (List of Lists, [BX-2])
  to the last block that owns itself; that is now a single 'Z' MCB owned by our
  PSP, and `BLASTER=A220 I7 D1 T3` is in the environment. It probes the IRQ
  with DSP F2h and the DMA channel with a one-byte 24h (ADC) transfer, timing
  both against the BIOS tick count at 0040:006C, which now advances at 18.2 Hz.
- **IRQ vectors written directly.** The SB library installs its handlers by
  writing 0000:(vector*4) with DS=0. The image is loaded at linear 0, so the
  real IVT area is program code/data (Borland keeps DGROUP at cs:0291h, which is
  vector A4h's slot): the vector table stays in the runtime, and guest byte
  accesses to the hardware IRQ slots (08h-0Fh, 70h-77h) are routed to it by
  the memory hook.
- Command tail ` -GV -SB` (or `-SI`/`-SN`); DOS date is the real date.
- **Heap limit.** Borland's heap grows from the end of the stack (~39F5h) by
  resizing the PSP block (INT 21h/4Ah); with the image at linear 0 that block's
  top is the heap top. It used to always succeed, so a big allocation ran the
  heap through the List of Lists/MCB/PSP/environment (9E00h-9F40h) and into
  VGA memory at A000h: Day Dock's problem setup (Windows play-test) crashed with
  noise on screen and exit code 3. 4Ah on the PSP block now fails past 9E00h
  with the maximum in BX, as DOS does at the top of memory (~400 KB of heap,
  more than a 640 KB machine left). INT 21h/48h has its own small arena between
  the List of Lists and the MCB; 58h (allocation strategy) is accepted.

## CPU use (2026-11-08)

- The game polls INT 33h/03h and INT 16h/01h in a tight loop. `idle_poll()`
  allows one poll that finds nothing new per millisecond and sleeps off the
  rest, and forces a recomp_tick (timer ISR, DMA, frames) after each sleep.
- The guest instruction cap (from OutNumbered!) is off by default now
  (`--mhz=0`): at 25 MHz scene changes were visibly slow (Start Game -> story
  page 1.5 s, against under 0.2 s uncapped with idle_poll), while idle_poll
  alone keeps an idle game at ~24 M guest instructions/s.
- The SDL loop presents only when the guest submitted a new frame, at most 60
  times a second, and otherwise sleeps in SDL_WaitEventTimeout. Before this the
  loop relied on vsync; with no vsync (offscreen, some drivers, a minimised
  window) it spun at 190% CPU. The guest converts and submits a frame only
  when VRAM, palette, mode or pointer changed.
- Measured (Linux, Ryzen 5800X class container): headless ~5% of one core at
  the title and during play; SDL build ~11% of a core over a scripted
  play-through including llvmpipe software GL (guest thread ~4.5%, window
  thread ~3%); on a real GPU the GL share goes away.
- Windows: `tgx_usleep()` sleeps at least 1 ms (MinGW's usleep turns anything
  under 1 ms into Sleep(0) and would spin).
