# Red Two for the original Xbox

A port of Red Two (Star Wars: Rogue Squadron II - Rogue Leader) to the original Xbox, built with
[nxdk](https://github.com/XboxDev/nxdk). The target is a stock console: 733 MHz Pentium III and
64 MB of RAM, no upgrades.

**Status: work in progress.** The game boots in XEMU: its own OS, threads, disc reads, the
sound DSP and the GX command stream run, and the title scene draws. Speed, controllers and
sound output are being worked on (see "State" below).

As with the PC port, nothing of the game is included. You need your own disc image of Rogue
Leader (USA, `GSWE64`, revision 0) as `.iso`, `.gcm` or `.ciso`: the build recompiles the game's
code from it, and the Xbox reads the game's data from it at runtime.

## Building

Requirements: a built nxdk (`NXDK_DIR`), clang and lld, Python 3, `libzstd-dev` (for the
recompiler that runs on the build machine).

```bash
export NXDK_DIR=/path/to/nxdk
tools/build_xbox.sh --disc "<your Rogue Leader.iso>"               # -> xbox/build/out/default.xbe
tools/build_xbox.sh --disc "<your Rogue Leader.iso>" --pack-disc   # the disc image inside the ISO too (XEMU)
```

`xbox/build/gen` (the code recompiled from your disc) and any ISO made with `--pack-disc` are
yours alone: never share them.

## Running

Put `default.xbe` in a folder on the hard disk (or burn it) with your disc image next to it as
`GSWE64.iso` or `GSWE64.ciso`. Saves (the memory card) and the log go to `E:\RedTwo\`.

The picture follows the dashboard's video settings: 480i, or 480p with component cables and
480p allowed; 4:3, or 16:9 when the dashboard's widescreen setting is on.

For XEMU, set the system memory to 64 MB. `--serial` builds also write the log to XEMU's serial
port: add `-device lpc47m157 -serial file:serial.log` to XEMU's command line.

## How it fits in 64 MB

- The game's code, recompiled from PowerPC, is 23.8 MB of x86 as the PC port builds it. On the
  Xbox every guest memory access that is not certainly MEM1 is a call (`gen.h`, `R2_XBOX`), and
  that code is 8.7 MB.
- MEM1 (24 MB), a 1 MiB heap extension and the port's own memory are one block; the recompiled
  code reaches it through a biased base pointer, as on the PC (`memory_xbox.cpp`).
- ARAM (16 MB on the GameCube) is allocated on demand in 64 KiB pieces as the game writes it:
  about 12 MB at the title screen. The disc cache is 512 KiB (32 MiB on the PC), and each fiber
  stack is 64 KiB (about 6 KiB is used).
- PC extras are left out: online co-op, RetroAchievements, Discord, the updater, mods and
  texture packs, save states, the launcher and menu.

## State

| Part | |
| --- | --- |
| Boot, threads, VM paging, disc, memory card | working in XEMU |
| Rendering (GX on the NV2A) | the title scene draws in XEMU; texture memory and missing effects in progress |
| Controllers | driver written (nxdk's USB stack), untested |
| Sound (MusyX DSP emulation, AC97 output) | DSP runs; output in progress |
| 720p | after the renderer, memory permitting |
