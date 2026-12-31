# Red Two for the original Xbox

A port of Red Two (Star Wars: Rogue Squadron II - Rogue Leader) to the original Xbox, built with
[nxdk](https://github.com/XboxDev/nxdk). The target is a stock console: 733 MHz Pentium III and
64 MB of RAM, no upgrades.

**Status: work in progress.** In XEMU the game runs from the logos through the menus into its
missions, with sound and a controller. On its first real console it stopped at the legal screen: the
graphics chip refuses some values that XEMU takes. Those are fixed, and wait for the next try.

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
`GSWE64.iso` or `GSWE64.ciso`. The log goes into the same folder (the program sees it as `D:\`),
saves (the memory card) to `E:\UDATA\524C0002\`.

The picture follows the dashboard's video settings: 480i, or 480p with component cables and
480p allowed; 4:3, or 16:9 when the dashboard's widescreen setting is on.

`red_two.log` next to `default.xbe` tells how a run went (the run before it: `red_two_last.log`): each
step of the start, written to the disk before the next one begins, commands the graphics chip
refused, every five seconds the frames' times on the processor and the graphics chip, free memory and where the
processor's cycles go, and after a crash or a hang what the program was doing. The start's steps also
show on the screen until the first picture, and so does whatever stopped the program, even where no log
can be written: a hang of the whole console, an error inside an interrupt, the kernel giving up.

For XEMU, set the system memory to 64 MB. `--serial` builds also write the log to XEMU's serial
port: add `-device lpc47m157 -serial file:serial.log` to XEMU's command line.

## How it fits in 64 MB

- The guest's memory is mapped with the processor's own page tables at a fixed distance from the
  GameCube's addresses, in 4 MiB pages where it can be, so the recompiled code loads and stores
  directly. Hardware registers are left unmapped: the fault handler does those (`memory_xbox.cpp`).
- That code is built for size, without the register saves and return addresses nobody reads: the
  whole program is about 7 MB.
- ARAM (16 MB on the GameCube) is allocated on demand in 64 KiB pieces as the game writes it:
  about 12 MB at the title screen. The disc cache is 512 KiB (32 MiB on the PC), and each fiber
  stack is 64 KiB (about 6 KiB is used).
- PC extras are left out: online co-op, RetroAchievements, Discord, the updater, mods and
  texture packs, save states, the launcher and menu.

## State

| Part | |
| --- | --- |
| Boot, threads, VM paging, disc, memory card | working in XEMU |
| Rendering (GX on the NV2A) | menus, hangar and the opening scenes of all 17 missions draw right in XEMU; indirect textures (the ripple of heat haze) are missing, two setups with many stages are approximate |
| Controllers | working in XEMU through its emulated USB controller; rumble untested |
| Sound (MusyX DSP emulation, AC97 output) | working in XEMU |
| Video modes | 480i and 480p, 4:3 and 16:9 (a wider view) |
| Speed | estimated from a cache model, processor only: 8 of 17 missions reach 30 frames a second in their opening scenes, 6 come to 21 to 28, Strike at the Core 18, Revenge on Yavin 13; not yet measured on a console |
| 720p | set aside for now |
