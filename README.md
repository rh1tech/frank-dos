<a href="https://frank2350.com/"><img src="https://raw.githubusercontent.com/rh1tech/frank/master/.github/frank-banner.svg" alt="FRANK: small boards that run old computers and consoles. frank2350.com, rh1.tech, by Mikhail Matveev" width="100%"></a>

<p align="center"><a href="https://frank2350.com/"><b>frank2350.com</b></a> · <a href="https://frank2350.com/firmware">All firmware</a> · <a href="https://rh1.tech/">rh1.tech</a></p>

# FRANK DOS

DOS for the RP2350: a small FRANK board with a monitor, a keyboard and an SD card is a DOS PC. It runs DOS programs and games from the card, with Sound Blaster and AdLib sound, at the speed of a 386 or 486.

It is not a PC emulator with a DOS inside. The FreeDOS kernel, the BIOS and the DOS services run as ARM code; only the programs are x86, and a translator (an x86 to Thumb-2 JIT) turns them into ARM code as they run. A [sidecar](#frk-sidecars-programs-translated-ahead), made on a PC by [FRANK Sidecar](#frank-sidecar), gives a program its translation ahead of time. Native ARM programs (EZ format) run directly on the chip.

| | |
|---|---|
| ![The self test](screenshots/boot.png) | ![The system configuration](screenshots/system.png) |
| ![Setup](screenshots/setup.png) | ![Prince of Persia](screenshots/prince.png) |
| ![Doom 1.9](screenshots/doom.png) | ![Wolfenstein 3D](screenshots/wolf3d.png) |
| ![The Secret of Monkey Island](screenshots/monkey.png) | |

Taken from the HDMI output of a FRANK PGA with FRANK DOS 1.00.

## Boards

| Board | Image | Picture | Sound | Keyboard and mouse | Tested |
|---|---|---|---|---|---|
| FRANK M2, FRANK PGA (Murmulator 2.0 pinout) | `m2_frank-dos_A_BB.uf2` | HDMI (HSTX) | HDMI, TDA1387 I2S DAC | USB, PS/2 | yes |
| Waveshare RP2350-PiZero | `z0_frank-dos_A_BB.uf2` | HDMI (PIO) | HDMI, a PCM5102A I2S module, or a PCM5122 HAT | USB, both ports | yes |
| Murmulator 1 pinout with a Pico 2 | `m1_frank-dos_A_BB.uf2` | HDMI (PIO) | HDMI, TDA1387 I2S DAC | USB, PS/2 | built, not run |
| Olimex PICO-PC with a Pico 2 | `op_frank-dos_A_BB.uf2` | HDMI (HSTX) | HDMI | USB, PS/2 | built, not run |
| FRANK Next rev A (the master) | `na_frank-dos_A_BB.uf2` | HDMI (HSTX) | HDMI, TLV320 codec | USB (its hub) | built, not run |
| FRANK Next rev B (the master) | `nb_frank-dos_A_BB.uf2` | HDMI (HSTX) | HDMI, TLV320 codec | USB (its hub) | built, not run |

Every board needs 8 MB of PSRAM. The RP2350 runs overclocked at 504 MHz.

| | |
|---|---|
| CPU for the programs | 386 to 586 with a 387, real and protected mode (DOS/4GW) |
| Memory | 640 KB and up to 7 MB of extended memory (XMS) |
| Picture | 640×480 at 60 Hz: text, CGA, EGA, VGA and Mode X |
| Sound | Sound Blaster 16, AdLib (OPL), PC speaker, Tandy, Covox, Disney Sound Source, MPU-401 |
| Disks | the SD card (FAT32 or exFAT) as C: or H:, hard disk images, floppy images |

## Installing

1. Download your board's `.uf2` and `frank-dos_sdcard_A_BB.zip` from [Releases](https://github.com/rh1tech/frank-dos/releases).
2. Unpack the ZIP to the root of a FAT32 or exFAT card. The card is then drive C:. Put each game in its own folder in `GAMES`. No game is included.
3. Hold BOOTSEL, plug the board in, and copy the `.uf2` to the drive that appears.
4. Put the card in and start the board. **Ctrl+Alt+F12** opens Setup, **Ctrl+Alt+F11** the Disk Manager.

A card made for frank-386 works as it is: leave out `frankdos/frankdos.ini`, and its images are C: and D:. To update the firmware later, choose Restart to BOOTSEL in Setup.

Big games load slowly: the registered Doom 1.9 takes about a minute to start from the card.

## How it fits together

Built on [frank-sdk](https://github.com/rh1tech/frank-sdk) (the `frank-sdk` submodule): its board definitions, HDMI (HSTX or PIO), sound (I2S or HDMI), PS/2 and USB input, the SD card and the console. Guest RAM is in PSRAM; files come from the SD card. The x86 core has three engines: the JIT (`jit=4`, the default, src/fcore and src/xjit), the fast loops (`jit=2`) and frank-386's classic interpreter (`jit=0`).

```
core 0: x86 core (classic interpreter / fast loops / fcore + xjit, one SRAM overlay)
          | 0F FF <id> traps in the ROM (src/hle/rom.asm)
          v
        native BIOS (src/hle): INT 08 09 10 11 12 13 14 15 16 17 18 19 1A, POST
        native FreeDOS kernel (src/fdos, DnCraptor's port): INT 20-2F, CONFIG.SYS,
          FCOM shell, XMS, EXEC, the EZ loader; on coroutines (src/fdos/dosrt.c)
        native application ABI v21 (src/ezabi): the system table at 0x10100000
        emulated hardware games program directly: VGA, SB16, OPL, PIT, PIC, 8042, DMA, CMOS
core 1: HDMI scan-out, audio mixing, OPL synthesis
```

- **The BIOS** is a 64 KB ROM in x86 (nasm), with the IBM fixed entry points (POST at E05Bh, reset at FFF0h, and so on). Every vector the BIOS owns points at a stub that traps into ARM code. Programs that hook a vector chain to the stub as they would on a PC. A call that would block (INT 16h with no key, INT 15h/86h) waits in the stub with interrupts on.
- **The kernel** is DnCraptor's ARM port of FreeDOS (murm386). It runs on coroutines whose stacks live in a 256 KB native arena at the top of PSRAM.
  - Every DOS entry, and the boot itself, gets its own coroutine. When the kernel needs guest code (a BIOS call, a device driver, a child program), it yields to the main loop for one CPU batch at a time.
  - The kernel's data sits in PSRAM too (`0x110A0000`, behind the guest's VGA window, linker region `PSRAM_FDOS`), because SRAM is full.
- **Disk images** are opened through FatFs, for writing too (read-only when the file is). A card set up for frank-386 is used as it is: its `386/config.ini` and images (C:, D:). Writes go into the image at once and are flushed a quarter of a second after writing stops.
- **The SD card** itself is drive H: from the start, through frank-386's redirector: the shell maps it before AUTOEXEC.BAT (`src/fdos/sddrive.c`), as `mapdrive` did (which still works, and changes nothing).
- **Booting from the SD card:** with `boot=sd` in `frankdos.ini` (the board's own, or `frankdos/frankdos.ini`, of which only that line is read), no hard disk image is attached and the card's own FAT is C:. The kernel boots from it: CONFIG.SYS and AUTOEXEC.BAT are read from the card's root. Floppy images stay A: and B:.

## Building and flashing

```
git submodule update --init  # frank-sdk
./build.sh M2                # build-m2/m2_frank-dos.uf2; boards: M2 M1 OP Z0 NA NB
./build.sh M2 -pio           # HDMI through PIO instead of HSTX (build-m2-pio)
./build.sh M2 -vga           # VGA through the board's resistor ladder (build-m2-vga)
./build.sh NA -uart          # the console on the UART, the USB port a host for keyboards
./build.sh M2 -clean         # a fresh build directory
./release.sh [A.BB]          # the release images of every board, and the SD card's ZIP, in release/
./flash.sh                   # the newest build: ~BOOT~ over the console, then picotool; SWD fallback
```

It needs the Pico SDK 2.2.0 (`~/pico/pico-sdk` or `PICO_SDK_PATH`), the Arm GNU toolchain, CMake, Ninja, nasm and Python 3. `build.sh` alone makes a development image: its console is on the USB port, so a USB keyboard works only in the `-uart` and the release images.

VGA has 64 colours, and dithers the rest. There is no sound over it: use the I2S DAC. It was run on the FRANK PGA; the releases are HDMI.

`flash.sh` falls back to `tools/swd_bootsel.sh` when the firmware doesn't answer on its console. That script asks the boot ROM, over the debug probe, to reboot into BOOTSEL; nothing is written to flash over SWD.

Z0 and M1 (and `-pio` builds) send HDMI through PIO, which takes both scratch banks: there core 0's stack is the top 4 KB of main RAM, and jit=4's code cache is 6 KB smaller (Z0, whose keyboard is on PIO-USB host, 26 KB smaller) so every board boots with the same heap.

## The SD card

Copy what is in [`sdcard/`](sdcard) to the root of a FAT32 or exFAT card: the card is then C:, with the start-up files, a `DOS` folder of tools and a `GAMES` folder for yours. It needs no disk images. For a card that has them, leave out `frankdos/frankdos.ini`; the card is then H:.

[`sidecars/`](sidecars) has ready sidecars for five games, and says which versions of the games they fit.

## Settings

- **Setup** (Ctrl+Alt+F12, frank-dev's sheet): the CPU engine, type and FPU, the sound output and volume (both at once), each sound device, the mouse and gamepad, drive H:, the boot screens, the date and time, and a restart (to the board or to BOOTSEL). Sound devices change at once; the rest asks to restart. The guest is paused while it is open.
- **The Disk Manager** (Ctrl+Alt+F11, or Setup's "Disk images"): the images for A:, B:, C: and D:. A floppy changes at once (DOS sees the change line); C: and D: change at the restart it then does. A: is always there, empty or not.
- **The system diskette:** without a floppy for A: in config.ini, A: is the diskette built into the firmware (`floppy/`, made by `tools/mkfloppy.py`): CONFIG.SYS, AUTOEXEC.BAT, Volkov Commander 4.99.09, FreeDOS EDIT, MEM, XCOPY, DELTREE and CuteMouse, read-only. The kernel and COMMAND.COM are the firmware's, so a card with no disk images boots from it to `A:\>`. `FRANKDOS.IMG` (in the build folder) copied to the card's `frankdos` folder takes its place, writable. A disk image set for A: boots first, then C:, then the built-in diskette.
- **The date and time:** FRANK Next (NA, NB) keeps them in its DS3231. The other boards carry them over a restart and save them to `/.config/dos/<board>/clock.txt` when set and every ten minutes; after a power cut they start from there. DOS's DATE and TIME, INT 1Ah, the CMOS and Setup set them; files written on the card get them.
- **The boot screens:** the self test (the FRANK logo, the board, the parts as they come up, the memory counted up), then the system configuration table. A key skips them; `welcome=0` (or Setup) turns them off.
- **Files:** Setup writes `/.config/dos/<board>/config.ini` (with `images=`, the images' directory, and the disks). Without it, `frankdos/config.ini` or a frank-386 card's `386/config.ini` is read. `/.config/dos/<board>/frankdos.ini` holds what frank-dos adds: `jit=`, `frk=`, `boot=sd` (boot from the SD card, which is then C:), `audio_out=`, `welcome=`. Its lines win over config.ini's. When Setup saves, it takes the ones it sets itself (`jit=`, `frk=`, `audio_out=`, `welcome=`) out of `frankdos.ini`, so what you choose there holds.

## The host runner

The same CPU core, devices, BIOS and FreeDOS kernel also build for macOS (SDL2), for debugging DOS without the board:

```
cmake -S host -B build-host && make -C build-host -j8
build-host/frankdos-host -sd DIR -hda hdd1.img        # DIR: the SD card's files, images in DIR/386
build-host/frankdos-host -sd DIR -sdboot              # boot=sd: DIR is C:
build-host/frankdos-host -sd DIR -hda hdd1.img -headless -typeat 8 -type 'mapdrive\r' -shot out.ppm 20
```

- stdin takes `type TEXT`, `screen`, `regs`, `shot FILE.ppm`, `quit`.
- The guest RAM is mapped at the same offsets as the board's PSRAM, and the kernel runs on ucontext coroutines.
- Native applications load as on the board, but their ARM code cannot run on the Mac. `host/ezapp_host.c` stands in for it: it makes the application runtime's calls (`int386()` through the system table) on the application's own stack.

## FRANK Sidecar

`sidecar/` has the tool that makes sidecars: play a DOS program on the PC once, and it writes `NAME.FRK` beside `NAME.EXE`. It holds the machine of the host runner below, so it needs nothing else installed. It takes a game's folder, one .EXE, or a hard disk image from the card (`386/hdd1.img`), and saves into the same place. The game itself runs on a copy, so nothing else changes there.

- **The app** (macOS, Windows): open or drop the game, press *Play and Record*, play for a few minutes, press *Finish*, then save.
- **The console tool** (Linux, macOS, Windows):

```
frank-sidecar list hdd1.img                              # the programs, and which have a sidecar
frank-sidecar make hdd1.img doom.exe -t 240              # 240 s of DOOM.EXE (its own demos), saved into the image
frank-sidecar make Games/WOLF3D/WOLF3D.EXE --play        # played in the terminal
frank-sidecar make Games/WOLF3D/WOLF3D.EXE -t 60 -k '12: |16:\r|20:{106}' -- tedlevel 1
frank-sidecar info DOOM.FRK
```

What the session never reached is not in the sidecar, and the board translates it as it runs. Record what should be fast: a level or two, or the game's own demos, with the sound on as on the board.

Building needs Rust, CMake, nasm, Python 3 and a C++ compiler:

```
cd sidecar && cargo build --release                      # target/release/frank-sidecar
cd sidecar/app && npm install && npx tauri build         # the app (macOS: .app and .dmg)
sidecar/build-remote.sh HOST linux-x86_64 linux-aarch64 windows   # on a Linux host with Docker, over ssh: sidecar/out/
```

## .FRK sidecars: programs translated ahead

jit=4 translates a block only after it has run 16 times, and its SRAM code cache flushes when full. A sidecar removes the translation for one program: the host runner runs the program, translates every block it reaches the way the board would, and writes the result to `NAME.FRK`. Copied next to `NAME.EXE` on the card, it is read into PSRAM when DOS loads the program. One that needs more than half of that store goes to the board's flash instead, at the program's first start: that takes 15 to 35 seconds, with a progress bar on the DOS screen, and later starts use the copy. (It is made for the memory address the program is loaded at: started from another shell or with other resident programs, it may be made again.) The hottest blocks, by the host's counts, are copied into the SRAM code cache at once and stay there. The others run from PSRAM, where they lie. On the M2, with their sidecars and without: DOOM813H (real mode) 55.4 and 26.6 fps, Doom 286 27.8 and about 20 fps. The original DOOM 1.9 (32-bit, DOS/4GW, 320x200 at full detail) runs its demo3 at about 32 fps with its sidecar, Sound Blaster effects and music; the first 200 frames ran at about 5 fps on jit=2.

What a sidecar brings depends on the game. It helps where the code that runs is larger than the SRAM code cache, or where new code keeps turning up:

| Program (M2, 504 MHz) | Without | With its sidecar |
|---|---|---|
| Doom 286 | about 20 fps | 27.8 fps |
| DOOM813H (real mode) | 26.6 fps | 55.4 fps |
| Heretic 1.2 shareware | 5-6 pictures/s | 12.8 fps |
| Wolfenstein 3D | 35-37 fps | 35-37 fps (its hot code fits the cache as it is) |
| Duke Nukem 3D 1.3D shareware | about 1 picture/s | none: it needs the store's memory for itself |

Duke is not playable at this speed, and Heretic is still slow. Record a sidecar with the game's sound set up, or the sound code won't be in it.

Programs packed with EXEPACK, PKLITE and the like can have a sidecar too: their blocks are recorded after the program has unpacked itself. Out Run needs `loadfix outrun`.

Protected-mode programs are kept by the linear address their DOS extender loads them at. At another address their blocks aren't used, and the board translates them as it would without a sidecar.

```
tools/frk.py DIR 'cd doom286\rd213{42+12}286 -timedemo demo1\r' D213_286.EXE   # writes DIR/DOOM286/D213_286.FRK
tools/frk.py DIR 'cd doom286\rd213{42+12}286 -timedemo demo1\r' D213_286.EXE 60 --check
```

- DIR is booted as C:, so the program must be inside it. The script quits once the program has ended. `build-host-frk/frankdos-host -frk OUT [-frkonly NAME]` does the same by hand, and `-frkcheck` reads a program's sidecar as the board would and compares each block with a fresh translation.
- On the board they need `jit=4` and `frk=1536`, which are the defaults. `frk` is the store in KB, taken off the guest's RAM. Setup's Sidecars Off (`frk=0`) gives that memory back to programs that need all of it, such as Duke Nukem 3D. A sidecar bigger than the store loads the blocks that ran most. `frk_pin=85` is the share of the code cache kept for the hottest blocks, `frk_hot=2` how often fcore must reach code that is already translated before it enters it. Programs without a sidecar use that memory for the blocks translated at run time. `~C frk~` shows what was loaded and used, and the last blocks the sidecar lacked.
- A block is used only if its x86 bytes are still the ones the host saw, so a stale or wrong sidecar costs speed, not correctness. A sidecar made by a different build of the translator is refused (its source hash is in the file).
- The program may load at another segment on the board. The words DOS relocated, and the MOVWs made from them, are patched for the difference. Blocks that copied a relocated word some other way are used only at the host's load segment.

## The bench

The console takes these commands (USB CDC, or UART on HID builds):

| Command | What it does |
|---|---|
| `~BOOT~`, `~RST~` | BOOTSEL, reset |
| `~C regs~` | the guest CPU, the BIOS's counters, the kernel's coroutines (with code addresses for addr2line) |
| `~C screen~` | the text screen, as text |
| `~C type TEXT~` | types into the guest; `{N}` is a raw keycode (`{28}` is Enter), `{M+N}` N with M held (`{29+24}` is Ctrl+O) |
| `~C cat PATH~`, `~C rm PATH~`, `~C put PATH SIZE~` | files on the card (`tools/upload.py` uses `put`) |
| `~C cds~`, `~C dbg21 N~`, `~C dbg13 N~`, `~C jit~` | the kernel's drives, INT 21h and INT 13h traces, the JIT's counters |
| `~C key N~`, `~C key L+M+N~` | a key as from the keyboard, hotkeys included (`29+56+88` is Ctrl+Alt+F12: Setup) |
| `~C down N~`, `~C up N~` | a key held, repeating as the keyboard's do, and let go |
| `~C insert A PATH~`, `~C eject A~` | a floppy image in or out of A: or B:, saved to config.ini |
| `~C beep~`, `~C audio~` | the speaker, through PIT channel 2; the sound output's counters |
| `~C video~`, `~C vstat~` | the HDMI counters: frames, late line interrupts, restarts, the longest line interrupt |
| `~C clock~` | the date and time, where they came from at boot, the card's saved copy |
| `~C mem~`, `~C crumb~`, `~C bootinfo~`, `~C clocks~` | frank-sdk's: the heap, where the firmware was, why it restarted, the clocks |
| `~C mouse DX DY BUTTONS~` | the PS/2 mouse moves (screen direction), buttons bit 0 left, 1 right, 2 middle |
| `~C jit N~` | the CPU at the next boot: 0 the classic interpreter, 2 the fast loops, 4 the x86 JIT |
| `~C frkkb N~` | the sidecars' store in KB at the next boot (0: none, its memory is the PC's) |
| `~C ps~`, `~C ps0~` | the PC sampler's hottest code (`-DPC_SAMPLE=ON` builds), `tools/ps_sym.py` names it |

Tools:

- `tools/capture.sh`: grabs the HDMI picture ("USB Video"); the HDMI audio is "USB Digital Audio".
- `tools/bench.py` and `tools/doom286_run.py`: drive DOS and the benchmarks. Results are in `docs/BENCH.md`.

## Status (1.00, 2026-12-25)

**Working:**
- The native BIOS, and a guest MS-DOS booted on it.
- The native FreeDOS kernel, from the frank-386 card's `hdd1.img`: CONFIG.SYS, AUTOEXEC (`lh vc`), the FCOM shell.
- Real-mode programs: Volkov Commander, CheckIt, Wolf3D, Doom 286 (map 11 timedemo on the M2 at jit=4 with its sidecar: 23.4 fps over HSTX, 22.6 over PIO HDMI), DOOM8088 with its WAD in XMS.
- DOS/4GW Doom 1.9 in protected mode.
- Native (EZ) applications: TEST.EXE, EZ Doom (plays its demo), and TinyCC: the SDK in `\TCC` on the card (DnCraptor's `apps/tcc`, target `tcc_sdk`) passes its CHECK.BAT, compiling, converting and running a C program on the board.
- Sound over HDMI and I2S.
- The PS/2 mouse: INT 15h C2h and IRQ 12 in the BIOS, so CTMOUSE (or any PS/2 mouse driver) works. `~C mouse DX DY BUTTONS~` moves it from the console; `tools/dos/mtest.asm` shows what INT 33h reports.

**Not yet:**
- **M1, OP and the Next on frank-sdk:** they build, but have not been run; the M2 pinout (HSTX and PIO HDMI, VGA) and the PiZero have.
- **`H:\DOOM19\DOOM.EXE`** (an ARM build of Doom; `DOOMARM.EXE` plays) stops with "Insufficient PSRAM for DOOM zone!".

**Measured and set aside** (docs/BENCH.md):
- **A native DPMI host:** DOS/4GW Doom spends 2.3% of its time in real mode.
- **frank-386's real-mode JIT (jit16) and the 16-bit block engine:** removed; the x86 JIT (jit=4) replaces both.
- **Hot code pages in SRAM:** no change.
- **frank-react's fast-loop layout:** 59% slower on DOS/4GW Doom.

## Credits

- **[DnCraptor](https://github.com/DnCraptor)**: the ARM port of the FreeDOS kernel (murm386), the EZ native applications, much of the RP2350 platform code, and frank-386 together with Mikhail Matveev
- **[FreeDOS](https://www.freedos.org/)**: Pat Villani, Bart Oldeman, Jeremy Davis and the FreeDOS kernel team; Tim Norman and others, FreeCOM; the authors of EDIT, MEM, XCOPY, DELTREE and CuteMouse
- **[Chunhui He](https://github.com/hchunhui/tiny386)**: tiny386, the i386 core and PC devices that frank-386 grew from
- **Fabrice Bellard, Vassili Karpov** and others: the PC devices from QEMU and TinyEMU inside tiny386
- **[Mitsutaka Okazaki](https://github.com/digital-sound-antiques/emu8950)**: emu8950, the OPL synthesis; **Graham Sanderson**: its version for the RP2 chips
- **[xrip](https://github.com/xrip/pico-286)**: pico-286, disk management and VGA ideas
- **Ben Hoyt**: inih; **ChaN**: FatFs; **sekigon-gonnoc**: Pico-PIO-USB; **Raspberry Pi Ltd**: the Pico SDK
- **Vsevolod Volkov**: Volkov Commander

FRANK DOS, its BIOS, its translator and the boards: **Mikhail Matveev** ([rh1.tech](https://rh1.tech), xtreme@rh1.tech).

## Copyright and licences

Copyright © 2026 Mikhail Matveev.

- FRANK DOS's own code is under the **MIT** licence ([`LICENSE`](LICENSE), with the third-party notices), apart from the few files marked **GPL-3.0-or-later** (`src/wallclock.c`, `src/wallclock.h`, `tools/capture.sh`).
- The FreeDOS kernel and FreeCOM parts (`src/fdos`) are **GPL-2.0-or-later** ([the text](floppy/COPYING.TXT)).
- A firmware image contains all of these, so an image as a whole is distributed under the **GPL-3.0-or-later**. Its source is this repository at the release's tag, with its `frank-sdk` submodule.
- On the system diskette and in `sdcard/DOS`, Volkov Commander is under the BSD licence (`VC_LIC.TXT`) and the FreeDOS programs under the GPL-2.0.

DOS programs and games belong to their owners. None are included; the screenshots only show them running.
