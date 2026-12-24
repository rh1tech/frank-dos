# Ready sidecars

A sidecar (`NAME.FRK`) is a DOS program translated ahead of time for FRANK DOS. Copied next to the game's `NAME.EXE`, it makes the game faster, most of all when the game is bigger than the board's fast memory. The games themselves are not here: you need your own copy of the exact version below.

## Which game versions they fit

| Copy this | next to | Game version | EXE size | EXE MD5 |
|---|---|---|---|---|
| `HERETIC/HERETIC.FRK` | `HERETIC.EXE` | Heretic 1.2, shareware | 728,031 | `ebf05fc6af60aabe473b02bc8b3b47cd` |
| `DOOM/DOOM.FRK` | `DOOM.EXE` | Doom 1.9, registered | 709,905 | `e2382b7dc47ae2433d26b6e6bc312999` |
| `DOOM8088/DOOM813H.FRK` | `DOOM813H.EXE` | Doom8088 (real mode), the 813H build, with the shareware `DOOM1.WAD` | 207,104 | `b0b10585ad494b8b851cd42fb2efd2d9` |
| `DOOM286/D213_286.FRK` | `D213_286.EXE` | Doom 286, the D213 build, with its `D2MAP01.WAD` | 183,520 | `17db73640bd9f9af4fc0eec48d26dcfb` |
| `WOLF3D/WOLF3D.FRK` | `WOLF3D.EXE` | Wolfenstein 3D, full version (`.WL6` files) | 110,715 | `3bd10f3cd7236f4706eda3d19cb6c4a1` |

Check your EXE before anything else: `md5 FILE` (macOS), `md5sum FILE` (Linux), `Get-FileHash -Algorithm MD5 FILE` (Windows). With another version the sidecar is not used: the game runs as it would without one.

## What they bring

M2 at 504 MHz:

| Game | Without | With | How it was measured |
|---|---|---|---|
| Heretic | 5-6 pictures/s | 12.8 fps | `heretic -timedemo demo2`, the first 30 s |
| Doom 1.9 | not measured lately | about 32 fps | `doom -timedemo demo3`, with sound, the first 1400 frames |
| Doom8088 | 26.6 fps | 55.4 fps | `doom813h -timedemo demo3` |
| Doom 286 | about 20 fps | 27.8 fps | `d213_286 -timedemo demo1` |
| Wolfenstein 3D | 35-37 fps | 37 fps | turning on the spot in level 1: hardly any gain, it fits the fast memory anyway |

## Installing

1. Copy the `.FRK` into the game's folder on the card. The folders here have the names used in [`sdcard/GAMES`](../sdcard/GAMES), so you can also copy them all into `GAMES`.
2. Leave Setup's *CPU engine* on the x86 JIT and *Sidecars* on (the defaults: `jit=4`, `frk=1536`).
3. Start the game. The first start of a big one copies the sidecar to the board's flash, with a progress bar: 15 to 35 seconds.

To see whether it is used, send `~C frk~` on the board's console while the game runs. If it isn't, the console says why when the game starts:

| Message | Meaning |
|---|---|
| `made for another program` | your EXE is another version |
| `made by another build of the translator` | the firmware and the sidecar don't belong together (below) |
| `cut short`, `unreadable` | the copy on the card is damaged: copy it again |

## Which firmware they fit

These were made by translator `770cf4b9`. The build prints its own (`xjit's source hash`), and `frank-sidecar info FILE.FRK` prints a sidecar's. When the two differ, the sidecar is refused, so take the sidecars and the firmware from the same version of this repository. Whoever changes the translator (`src/xjit`) has to record these again.

## How they were recorded

Only code that ran during the recording is in a sidecar. The board translates the rest itself, more slowly.

| Game | Recorded |
|---|---|
| Heretic | `-timedemo demo2`; Sound Blaster effects and music |
| Doom 1.9 | `-timedemo demo3`; Sound Blaster effects and music |
| Doom8088 | its own demos |
| Doom 286 | its own demos |
| Wolfenstein 3D | `tedlevel 1`, 45 s: level 1 only |

The sound card is a Sound Blaster at 220h, IRQ 5, DMA 1. Set the game up the same way, or its sound code won't match.

To make one for another game or version, use [FRANK Sidecar](../README.md#frank-sidecar).
