# FRANK DOS benchmarks

FRANK Next master, 504 MHz, PSRAM 133 MHz, flash 84 MHz, HDMI. Run with `tools/bench.py`.

- **Doom 286**: D213_286 `-timedemo demo1 map11` (`/BENCH/DOOM286` on the card, from H:), fps = gametics × 35 / realtics.
- **CheckIt 3.0**: Benchmarks → Main System (`C:\CHECKIT.V3`).

| Date | Build | Doom 286 map11 fps | CheckIt Dhrystones | CheckIt Whetstones | Notes |
|---|---|---|---|---|---|
| 2026-11-24 | frank-386 v1.08 stock, its `/.config/386/NX` settings (jit=0, flash 66) | 4.778 | 4479 | 1887.0K | reference |
| 2026-11-24 | phase 1, jit=1 (frank-386 core + JIT, native BIOS, guest MS-DOS) | 4.155 | 10868 | 2564.9K | JIT: CheckIt ×2.4, Doom 286 −13% |
| 2026-11-24 | phase 1, jit=0 (frankdos.ini) | 4.785 | 4604 | 1874.9K | same settings as the reference |

| 2026-11-24 | phase 2, native FreeDOS, jit=0 | 4.780 | | | Doom 286 from H: under the native kernel |
| 2026-11-24 | phase 2, native FreeDOS, jit=1 (frank-386 JIT) | 3.483 | | | the JIT thrashes: 3000 blocks/s compiled |
| 2026-11-24 | + adaptive threshold | 3.789 | | | compiles 16/s; the compact interpreter is the cost |
| 2026-11-24 | + 2048-entry table, 48 KB cache | 3.969 | | | still below the classic interpreter |
| 2026-11-24 | native FreeDOS, jit=0, mixer on core 1 | 5.017 | | | |
| 2026-11-25 | **jit=2, the 16-bit fast loop** (fastloop16.inc) | **9.753** | | | 1205 gametics in 4324 realtics: ×1.94 |
| 2026-11-25 | jit=2 with fastloop.inc's 32-bit loop in the same overlay | **10.140** | | | 4159 realtics |
| 2026-11-30 | M2 board (504 MHz, PSRAM 133): jit=2 | 10.02 | | | 4208 realtics; the baseline for jit=4 |
| 2026-11-30 | M2: **jit=4, src/fcore + src/xjit** (heat 16, 173 KB code cache, VGA split at 160 KB) | **20.3–20.9** | 15067 | 2259.0K | ×2 on jit=2; CheckIt's CPU test shows "Maximum Performance Level Reached" (80486, 146.6 MHz). The split broke DOS Doom 1.9 on HDMI |
| 2026-11-30 | M2: jit=4, VGA split at 192 KB, 141 KB code cache (heat 16, not retuned) | 17.31 | | | DOS Doom 1.9 clean on HDMI; 61 flushes |

Notes:
- `--no-jit` builds put the interpreter in a slower layout (4.412 fps, 4361, 1518.3K): compare with `jit=0` at run time, not with `--no-jit`.
- No HIMEM or EMM386 in the image's CONFIG.SYS, so Doom 286 runs without XMS on both.

## jit=4: the second core and its x86 -> Thumb-2 JIT (2026-11-30, M2)

src/fcore (an interpreter written from scratch: host-pointer fetch, direct
memory windows, faults by longjmp, cpu_exec1's lazy flags) is the main loop;
at taken branches it counts heat and runs the code src/xjit translated once a
target has run 16 times. The JIT's blocks chain to each other (direct links,
an indirect table for RET and jumps through registers) and return to fcore
where they end. Doom 286 map 11 timedemo, 1205 gametics each:

| Step | fps | What it changed |
|---|---|---|
| jit=2 (baseline on this board) | 10.02 | |
| fcore + JIT, 86 KB code cache | 9.9 | the cache thrashed: 57,000 translations, 99 full flushes in one demo |
| VGA memory's top 64 KB in PSRAM (src/gfx_mem.h), cache 147 KB | 12.6 | 10 flushes |
| heat 48 | 13.2 | |
| denser code (PUSH/POP/segment-load stubs, 16-bit offsets masked in the stubs): 22 -> 17.3 B per x86 instruction; block table 1024 -> 4096 entries | 15.6 | the table, not the code, had been filling first |
| per-instruction data to PSRAM (15.2 B/insn), VGA split at 160 KB (cache 179 KB) | 19.0 | 5 flushes |
| heat 16, a 512-entry indirect table | 19.85 | |
| budget test only on backward links | 20.7 | |

- The whole 256 KB of VGA memory in PSRAM broke the HDMI scanout (lines read from PSRAM in the line IRQ miss their deadline). The 160 KB split broke it too, for DOS Doom 1.9: three Mode Y pages of 320x200 end at 190.5 KB (Wolf3D's as well), and the third page's lower rows came from PSRAM. Now: 192 KB in SRAM, and gfx_run() (drivers/vga/gfx_fetch.c) fetches a line in PSRAM by DMA a line ahead (the step between lines predicts it; vblank gives each frame's first line). A line IRQ that runs over makes the next two lines repeat a row, so core 1's loop and its HDMI watchdog still run.
- Profile at 20 fps (PC sampler, mid-demo): translated code ~50%, fcore ~12% (for ~3% of the instructions: code not yet hot after a flush), cpu_exec1 for HLE traps, IRET, REP string ops ~5%, the dispatcher ~5%, translation ~5%. 39-50 cycles per x86 instruction; 96-97% XIP cache hits.
- DOS/4GW Doom 1.9 (`doom386 -timedemo demo1`, 1710 gametics) under jit=4: 53,374 realtics at first (829,100 full flushes: writes next to its code, and its self-modifying drawers); a write now kills only the blocks it overlaps, and an address killed twice stays the interpreter's: **14,856 realtics** (jit=2 on the Next: 13,388). What's left: 18M instructions run by cpu_exec1 from blocks (SHLD/SHRD imm 6.7M, shifts by CL 2.3M, OUT 2.3M, PUSHA/POPA 2.2M, segment loads in protected mode 0.8M) and 76M slow memory accesses (VGA).
- A DMA prefetch of scanout lines from PSRAM, and an XIP-stream one, both lost the HDMI sync while core 0 kept the QSPI busy: what's displayed must stay in SRAM (the split at 192 KB).
- Board-to-board flashes of the same code can differ by ~3% (the flash layout moves; XIP cache conflicts): small changes are measured on qemu (`tools/cpubench/run.sh arm` with a Doom 286 replay), not on the board.

## jit=4 and Wolf3D: two fixes (2026-12-01)

- **Stale translations (stripes, then a freeze).** Wolf3D patches its own code all the time: a RETF into a compiled scaler per sprite column, jump opcodes in its ray caster. Since c47f2c1 a write kills only the blocks it overlaps, and a page whose blocks are all gone counts as having no code, so a TLB refill may give it a write tag again. When code was translated on that page again, xj_code_mark set the 64-byte pieces' bits but reset the write tag only for a page new to its table: stores reached the new code the fast way, unseen, and its stale translation ran. Columns came out wrong (stripes), and in the end ScalePost's far call read its pointer two bytes off (0104:4D60, data) and the game spun on #UD. Now every page xj_code_mark touches gets its write tag dropped. Writes seen as stores into translated code went from ~100 to ~300 a run; the demo plays clean.
- **The blinking last line.** Wolf3D's Mode Y pages are 80x208 bytes apart, so its third page (8200h) ends at 192.5 KB, past the VGA memory's 192 KB in SRAM: its last line and a half came from PSRAM, read in the scanout's line IRQ, late. The SRAM part is 193 KB now (1 KB from the jit=4 code cache, XJ_CODE_BYTES=142336). Line 199 dark in 0 of 120 frames (was ~18).
- How it was found: tools/cpubench's replay (snapshots from the host runner, now with a periodic IRQ 0: REPLAY_IRQ) ran clean, the board froze; `~C xjoff MASK` (instruction groups back to cpu_exec1) narrowed it to far transfers and the stack; an XJ_DEBUG_IND build's `~C xjring` (the dispatcher's last indirect exits and mid-block restarts) and `~C peek` of the scaler table showed the misaligned read.

## .FRK sidecars (2026-11-30)

Doom 286's timedemo recorded on the host runner (`tools/frk.py`, 15 s):

| | |
|---|---|
| blocks | 4096 (2921 run, the rest the branches not taken and the code after CALLs) |
| x86 instructions | 21,481 |
| file | 627 KB |
| blocks usable only at the host's load segment | 7 |

`-frkcheck` read it back as the board does. At the same load segment all 4096 blocks were identical to fresh translations. With a 4 KB resident program loaded first, so the program sat at another segment, 4089 were identical and the 7 above were left out.

On the M2 (jit=4, the same firmware for all runs; the card's Doom 286 loads at another segment than the host's, 205 blocks patched):

| Run | fps | What happened |
|---|---|---|
| no store (frk=0) | 17.03, 17.01 | |
| frk=1024, sidecar blocks taken at once on a block's exit | 15.01 | the whole program's code went into the 141 KB cache: 308 flushes, 438,839 blocks |
| frk=1024, sidecar blocks taken once hot (16 runs, as translations) | **18.69, 18.67** | 60 flushes; 68,212 of 84,885 blocks from the sidecar |

So the gain is the translator's time (+10%). The cache is what limits jit=4: blocks still have to earn their place in it.

Then, the same firmware for each pair of runs:

| Step | fps | What it changed |
|---|---|---|
| no store | 16.67 | |
| as above | 18.6 | |
| the hottest blocks pinned, put back after each flush (frk_pin=50, frk_hot=2) | 19.63 | 75 flushes, each copying 62 KB back from PSRAM |
| pinned blocks stay through a flush (their links out undone) | 20.14 | 20,520 blocks still missing from the sidecar |
| the host follows successors 12 steps, not 1 (6593 blocks, 975 KB) | **21.18** | 4,079 missing |

frk_pin 35..60 and frk_hot 2..4 all give 21 ±0.3; frk_hot=16 loses a fps, frk_pin=70 two. Looking up exit targets in fcore's SRAM table before the block table changed nothing.

Profile at 21 fps (PC sampler, 50 cycles per x86 instruction): translated blocks 18%, the memory, stack and indirect-jump stubs 30%, fcore 12% (for 4.3% of the instructions, 3.2M rare ones through cpu_exec1 in flash), the sidecar's copies and lookups (frk_pull, memcpy from PSRAM, xj_find, the code pages) about 8%, the kernel, the SD card and the rest the remainder. XIP cache: 96.7% hits, 1M misses a second.

## Blocks run from PSRAM (2026-12-23, M2 at 504 MHz)

Doom 286, demo1 on map 11, jit=4. src/xjit/xj_far.inc runs the sidecar's blocks that aren't pinned from the store itself.

| Step | fps | Flushes |
|---|---|---|
| no sidecar, before | 19.08 | |
| no sidecar, translated blocks also kept in PSRAM (xj_l2.inc) | 20.40 | 83 |
| sidecar, 50% pinned, the rest copied in | 22.07 | 149 |
| sidecar, 50% pinned, the rest run from PSRAM | 22.09 | 2 |
| sidecar, 85% pinned, the rest copied in | 18.50 | 2275 |
| sidecar, 85% pinned, the rest run from PSRAM | 24.88..24.99 | 4 |
| and real mode's stores without the TLB (xj_wok), xj_find in SRAM | **26.58..26.71** | 4 |
| 16-bit stack instructions in pairs, one access of 32 bits (xg_stk_pair) | **27.62** | 4 |

DOOM813H (real mode, demo3, -nosound):

| Step | fps |
|---|---|
| jit=2, before | 23.11 |
| jit=4, before | 16.88 |
| jit=4, blocks kept in PSRAM (xj_l2.inc) | 20.72 |
| and XLAT translated (86% of what was left to cpu_exec1) | 26.65 |
| and its sidecar (8254 blocks, 1395 KB) | **43.05** |

90% pinned gives 24.6. Running from PSRAM gains nothing by itself; it lets the cache be filled with pinned blocks.

Profile at 25 fps, 15 s of the demo (41.8 cycles per x86 instruction): the memory, stack and indirect-jump stubs about 40%, pinned blocks 17.5%, PSRAM 15%, flash 16%.

## The JIT on Doom 286, profiled (2026-11-24, NX at 378 MHz)

Map 11 timedemo: the interpreter gets 4.770 fps, the JIT 3.664 fps.

Taken with `-DPC_SAMPLE=ON -DCPU_JIT16_STATS=ON`: `~C ps0~` when the demo starts, `~C ps~` and `~C jit~` at its end. `tools/ps_sym.py` names the buckets.

| | jit=0 | jit=1 |
|---|---|---|
| fps | 4.770 | 3.664 |
| samples in flash | 10% | 35% |
| blocks compiled | – | 289,685 (284,815 of them recompiles) |
| evictions | – | 45,000 |
| guest instructions run in blocks | – | 466 M in 58.9 M block runs (8 per run) |

- **Recompiles:** Doom's hot real-mode code doesn't fit the 48 KB code cache. Blocks are evicted and compiled again, about 900 a second.
- **Compiler location:** the compiler (`jit_compile*`, `jit_nat_*`) runs from XIP flash.
- **Block quality:** a block calls one helper per guest instruction, so it saves the fetch and decode but not the work.

### The PSRAM block store (2026-11-24)

Compiled blocks are also kept in PSRAM (512 KB, taken from the guest's RAM when jit=1), and come back from there instead of being compiled again (`jit_restore`).

| | fps | compiles | restores |
|---|---|---|---|
| interpreter | 4.770 | – | – |
| JIT, no store | 3.664 | 289,685 | – |
| JIT, store; an evicted block back at its next entry | 1.998 | 1,943 | 13.5 M |
| JIT, store; back only once hot again (kept) | 3.843 | 2,717 | 273,440 |

- **Working set:** Doom 286's real-mode code is about 1,900–2,700 blocks. That's an order of magnitude more than the 48 KB SRAM cache holds. A compiled block is roughly 20× the size of the x86 code it covers (a helper call per instruction).
- **Restoring on first entry** churns the ring, about 22,000 copies a second.
- **With the store, compiling no longer costs anything, and the JIT is still slower than the interpreter.** So the time is lost in the blocks themselves and in switching between blocks and the interpreter, not in compiling.

### Where the interpreter's time goes (2026-11-24)

The board runs at 504 MHz (raised at boot from the card's config.ini), PSRAM 133 MHz, flash 66 MHz.

- **The audio mixer ran on core 0.** core1_entry started it with add_repeating_timer_us(), whose default alarm pool belongs to core 0. That cost 5-8% of core 0's samples (timer_callback, __udivmoddi4). It now runs on an alarm pool core 1 creates. Doom 286: 4.770 -> **5.017 fps**. HDMI sound checked.
- **Instruction fetch:** 23% of the interpreter's samples fall in one 128-byte bucket at the head of cpu_exec1_classic: the opcode byte's load from guest RAM in PSRAM (`ldrb r3, [r2, r1]`). The XIP cache (16 KB, shared by flash code, guest code and guest data) misses, and the core waits for the PSRAM.
- **Address translation and operand decode:** translate_fast about 13%, modsib_f about 8%. Part of that is also PSRAM loads.
- **The JIT's compiled blocks take 0.5% of the time** while they run about 470 M instructions. The JIT's losses are elsewhere: jit_enter 7.6%, helpers 7.8%, the interpreter around it 27%, flash 25%.
- **Spread:** the same JIT code gave 3.843 and 4.360 fps in two builds that differ only in the sampler, so code layout moves results by about 10%.

### Hot code pages in SRAM (tried and removed, 2026-11-24)

Tried as jit=2: the JIT variant's compact interpreter, with the JIT's 60 KB of table and cache holding copies of the hottest 4 KB code pages. Fetches were redirected through ifetch.xaddr, and a store to a copied page dropped the copy.

| | fps |
|---|---|
| classic interpreter (jit=0) | 5.017 |
| compact interpreter alone | 3.766 |
| compact interpreter + code pages in SRAM (99% of page switches served from SRAM) | 3.766 (the same realtics) |

- **Fetch isn't the bottleneck:** reading the code from SRAM instead of PSRAM changed nothing. The interpreter is compute-bound, and the profile's hot "fetch" bucket is the dispatch at the top of its loop.
- **SRAM size buys speed:** the classic interpreter (137 KB, more inlined) is a third faster than the compact one (62 KB). Taking SRAM from the classic interpreter for anything costs more than that thing gains.

### DOS/4GW Doom 1.9: is a native DPMI host worth it? (2026-11-24)

`doom386 -timedemo demo1` (H:\DOOM19), with the PC sampler also counting the guest's mode at each sample and MOV CR0 changes of PE:

| layout | realtics (1710 gametics) | fps | guest in real mode | PE switches |
|---|---|---|---|---|
| classic interpreter in SRAM (the build) | 17,556 | 3.41 | 2.3% | 9,887 in 498 s (20 a second) |
| frank-react's: fast loop and kernel in SRAM, cpu_exec1 in flash (`-DCPU_EXEC1_SRAM=OFF -DCPU_JIT16=OFF`) | 27,954 | 2.14 | 2.4% | 15,856 in 797 s |

- **A native DPMI host would save at most the real-mode share:** DOS/4GW's DOS and BIOS calls and their mode switches are 2.3% of the time. Not built.
- **The fast loop loses here:** with cpu_exec1 in flash, 76% of the samples are in flash, because the fast loop falls back to cpu_exec1 for much of Doom's code. The classic interpreter in SRAM stays.

### What an x86 instruction costs (2026-11-25, Doom 286 mid-demo, 504 MHz)

Measured with `~C ps0~`, then `~C ps~` a second later (PC_SAMPLE builds: guest instructions over the window, the XIP cache's own counters), and `~C membench~`.

| | |
|---|---|
| guest instructions | 3.29 M a second, **153 cycles each** |
| XIP cache | 22 M accesses a second (6.7 per instruction), 98.8% hits, ~250 k misses a second |
| a read: SRAM / PSRAM cached / PSRAM missing the cache | 8 / 8 / 155 cycles (loop included) |
| cpu_exec1 built -O2 instead of -Os (+26 KB of SRAM; tried with a 224 KB VGA buffer) | 150 cycles each: 2% |

- **Memory:** cache misses cost about 7% of the CPU. A cache hit costs nothing over SRAM.
- **The rest is the interpreter's own instructions:** the loop head (about 45 ARM instructions with its spills), modsib_f and translate_fast calls, OptAddr round trips, lazy flags. Compiler settings don't change that much, and neither will trimming spills. Only a leaner decode for the common real-mode instructions would: a fast loop as frank-react has for flat 32-bit code.

### Opcode coverage, and the fast loop on DOS/4GW Doom (2026-11-25)

Opcode histograms (`-DEXEC1_OPHIST=ON`, `~C ophist0~` / `~C ophist~`, 60 s of each timedemo):

| | opcode values for 90% / 95% / 99% / 99.9% of the bytes run | top |
|---|---|---|
| Doom 286 (real mode) | 54 / 69 / 97 / 131 | MOV Ev,Gv 15%, MOV Gv,Ev 12%, ES: 6%, ADD 4%, MOV Sw,Ew 3% |
| DOS/4GW Doom 1.9 (32-bit) | 33 / 47 / 78 / 118 | MOV Gb,Eb 13%, GRP1 Ev,Iv 10%, 0F xx 9%, MOV Gv,Ev 9% |

frank-react's fast loop in the frank-react layout (`-DCPU_EXEC1_SRAM=OFF -DCPU_JIT16=OFF`, `-DFX_STATS=1`, `~C fxstats~`), 30 s of DOS/4GW Doom, 48.4 M instructions:
- **Its table takes 99% of the opcodes, but it runs only 54% of the instructions.**
- **37% are in 16-bit protected-mode code,** which fx_mode() refuses (code16). None of it is real mode.
- **8.7% fall back to cpu_exec1:** SHLD (0F A4) 2.4 M (Doom's fixed-point multiply), `66 89` 0.76 M, `88` 0.68 M (byte stores, likely to VGA memory), `66 0F` 0.18 M, SHRD 0.06 M, OUT/IN, PUSHA/POPA.
- **Consequence:** a fast loop for 16-bit code (segment bases, 16-bit operands and addressing) would cover real-mode games and this 37% of DOS/4GW Doom at once. SHLD/SHRD and a VGA store path would close most of the rest.

The frank-react layout is fragile on the board: `~C RST~` and some flashes leave it without a console or HDMI until it is flashed again.

### The 16-bit fast loop (2026-11-25)

DOS/4GW Doom 1.9 (`doom386 -timedemo demo1`, 1710 gametics): classic interpreter 17,556 realtics, **jit=2 13,388 realtics (×1.31)**. jit=2 is now the default (`cfg_jit`), and the settings menu's "CPU core" item cycles Classic / JIT / Fast loop.

`src/fastloop16.inc`: frank-react's fast-loop design for real-mode 16-bit code: direct-threaded dispatch, operands through the TLB tags (FX_MEM), lazy flags as i386.c keeps them. Whatever it lacks falls back to cpu_exec1 one instruction at a time. When fallbacks come back to back (code under 66h/67h), the classic core takes up to 32 instructions at once. On NX it is the SRAM overlay's third variant (`jit=2` in frankdos.ini, `~C jit 2~`): this loop (36 KB), fastloop.inc's 32-bit C loop (33 KB, without the Thumb-2 kernel, which doesn't fit) and a compact cpu_exec1 without the JIT (62 KB), cold opcodes in flash; 139,376 bytes, within the overlay's size. It also runs 16-bit protected-mode code (segment loads, far transfers, CLI and POPF fall back there) on a 16- or 32-bit stack; checked by `FZMODE=4` (16-bit protected mode, SS.B in half the cases).

Checked with `CPUBENCH_REF=worktree FZMODE=3 CUR_FLAGS=-DFX16_ENABLE=1 tools/cpubench/run.sh fuzz 20000 "1 2 3 4 5 6 7 8"`: 0 of 160,000 cases differ from cpu_exec1. The fuzzing turned up three bugs, now fixed:
- **cpu_exec1's REP MOVS/STOS/INS/OUTS ignored the 16-bit SI/DI wrap.** They chunked by page only, so a STOSW at DI=FFF0h kept going linearly past ES:FFFF. The chunks now also stop at the offset's wrap (STR_WRAP16).
- **Budget.** The fast loop checked its step budget only at jumps; it now checks it on every instruction, as fastloop.inc does. A fallback also charges what cpu_exec1 actually counted: MOV SS/POP SS takes the next instruction with it.
- **The HLE trap (0F FF) and the nested native→guest calls.** A trap that returns false now sets cpu->stop, as i386.c's UD0 does; without it the board hung at "Press F8". fastloop.inc had the same gap. Fallbacks and traps also return when an interrupt is let in.

qemu M33 (`ARM_FLAGS=-DFX16_ENABLE=1 tools/cpubench/run.sh arm16`, M33 instructions per x86 instruction):

| guest | cpu_exec1 | fast loop |
|---|---|---|
| rmloop | 80.6 | 39.0 |
| jcctest | 68.9 | 36.0 |
| smctest | 97.6 | 39.4 |
| fartest | 120.6 | 72.6 |
| dhry (gcc -m16: all 66h/67h) | 104.1 | 113.6 |
| whet (66h/67h, x87) | 220.1 | 232.2 |

What still falls back (`CUR_FLAGS="-DFX16_ENABLE=1 -DFX16_FBSTATS" run.sh bench16`): 66h/67h code, INT/IRET, POP Ev (8F), x87. 16-bit protected-mode code (DOS/4GW's 37%) is not covered yet.

**Correction (2026-11-25):** the "16-bit protected mode" share of DOS/4GW Doom (37% above, 21% in a later count) is an artifact. FX_STATS assigns a whole 4096-instruction slice to the mode it starts in, and interrupts are taken at slice start: Doom's 140 Hz timer starts about 147 slices a second in DOS/4GW's 16-bit IRQ handler, which goes back to 32-bit code within a few instructions. Running that code in fastloop16.inc changed nothing (18,245 vs 18,260 realtics). The time is in flat 32-bit code, so fastloop.inc's loop in SRAM is what gained.


### DnCraptor's x86 → ARM translator (reviewed 2026-11-26)

His murm386 `jit` branch has a region translator, `src/fdos/xlat/`; the design notes are in docs/external/murm386-FDOS-JIT-architecture.md. It compiles hot real-mode loops to Thumb-2 and runs them at 15–60 MIPS, against 2.4–9 for his interpreter. Whole programs don't gain yet: CheckIt v1 gives 3793 Dhrystones with it and 4138 without. It is built on XRIP (pico-286's core), not on our i386.c, so it isn't ported.

His observation that device servicing after every slice costs time was checked here: 8192-instruction slices instead of 4096 gave Doom 286 10.201 fps against 10.140, which is noise. The slice stays at 4096.

### Doom 286's hot code, for the new JIT's code cache (2026-11-29, host)

Measured with the host runner built `-DCPU_HOTMAP=1` (src/hotmap.h: every instruction cpu_exec1 runs, counted by linear address), `HOTMAP_FROM=36 HOTMAP_TO=194` (the timedemo's windows, without the WAD load and the idle prompt), read by `tools/hotmap.py`. Map 11 timedemo, 1205 gametics, 795 M instructions.

| share of the run | distinct instructions | x86 bytes | blocks | x86 bytes in those blocks |
|---|---|---|---|---|
| 50% | 273 | 648 | 22 | 750 |
| 90% | 2,732 | 7,004 | 285 | 6,101 |
| 99% | 6,594 | 17,652 | 881 | 13,269 |
| 99.9% | 10,622 | 27,854 | 1,563 | 21,103 |

- **Blocks:** 2,848 in all, 5.3 instructions and 12.5 bytes a block run.
- **Per 5 M instructions** (1.5 s on the board today, a quarter of a second at 20 MIPS): about 10,000 distinct instructions run (median; 13,800 at most).
- **Prefixes:** ES: on 6.4% of the instructions, SS: 0.4%, DS: 0.3%, REP 0.06%. Almost no 66h/67h.
- **Registers by use:** AX, BX, SP, CX, BP, SI, DX, DI.
- **Instructions:** MOV 38% (r←m 17%, r←r 12.5%, m←r 7%), PUSH 7%, ADD 7%, POP 5%, XOR, CMP, CALL, Jcc, SHL/RCL/RCR/SHR, LEA, XCHG, RETF, LOOP, ENTER/LEAVE, MUL.
- **For the code cache:** at 4-5 bytes of Thumb-2 per x86 byte, 90% of the time needs about 30 KB of translated code and 99% about 70 KB.

## The original DOOM 1.9 (2026-12-23)

The registered game, 32-bit under DOS/4GW, `doom -nosound -timedemo demo3`, M2 at 504 MHz. The fps are the guest's page flips over a hundred frames (`~C flips~`).

| | frames 100-200 | 200-300 |
|---|---|---|
| jit=2 | 5.37 | |
| jit=4, no sidecar, before | 7.06 | 7.90 |
| jit=4, patched constants read at run time, and a sidecar | 20.36 | 23.58 |

The whole demo with the last: 3863 gametics in 6830 realtics, 19.8 fps. The two changes weren't measured apart. (33.8 fps since: "Flat 32-bit code", below.)

- Doom writes the texture step into the `ADD r, imm32` of its column loop and of its span loop before each column and span. Each write killed the block, and after two the translator left both loops to the interpreter. Such an immediate is now read from the code each time, and a write to it kills nothing (`xj_vol` in xjit.inc).
- Sidecars take protected-mode blocks too: 12,128 in Doom's, 1718 KB, of which the hottest 9311 fit in frk=1536.
- Checked: a VGA_FLIPCRC=ON build hashes what each 20th flip shows; 32 of 32 were the host interpreter's frames. `-DFZ_VOL` gives cpubench's fuzzer loops that patch their own immediates: 1000 cases, 0 differ; with the constants frozen, 437 of 600 differ.

### Flat 32-bit code (2026-12-23)

| page flips a second, by hundreds | 100-200 | 200-300 | 300-400 | 400-500 | 500-600 |
|---|---|---|---|---|---|
| before | 20.36 | 23.58 | | | |
| flat loads, stores, PUSH, POP | 28.42 | 36.77 | 33.38 | 35.20 | 37.39 |
| and the two below | 34.49 | 42.12 | 37.57 | 40.06 | 42.29 |

The whole demo with the last: 3863 gametics in 4001 realtics, **33.8 fps**. In play the game itself stops at 35. Sound was off.

- 32-bit code whose DS, ES and SS start at 0 gets a mode of its own (`XJ_FLAT`): an access there is a look-up in `xj_wok` and the load or store, inline, with no segment base or limit to apply. Byte stores to one plane of the VGA have a stub of their own.
- A write to a patched constant is done at the top of the store's slow path: slow stores in the same stretch 1.43 M to 0.39 M, together with the next.
- `SHL/SHR/SAR r32, CL` with its flags read later is translated: it was 34% of what was left to the interpreter.
- The code cache is 4 KB smaller, for the boot's heap (37 KB at least). DOOM813H went from 43.0 to 41.5 and Doom 286 from 27.0 to 26.8 in the same build; which change did it wasn't looked at.
- The far blocks' veneers stopped at the first missing stub, so blocks in PSRAM jumped into nothing once there were more stubs. cpubench with `-DXJ_FAR_TEST` in mode 1 finds it (100 of 100 cases differ; 0 of 200 now).
- Checked: 34 of 34 hashed frames are the host interpreter's; the fuzzer's modes 1 to 4 differ in no case.

### With sound (2026-12-23)

Sound Blaster effects and music (220h, IRQ 5, DMA 1; `snd_musicdevice 3`), the sidecar recorded the same way.

| page flips a second, by hundreds | 100-200 | 200-300 | 300-400 |
|---|---|---|---|
| no sound | 34.49 | 42.12 | 37.57 |
| with sound, before | 20.71 | 22.27 | 21.17 |
| the sound card reads only what fits | 21.74 | 23.47 | 22.05 |
| the same, effects only | 30.64 | 37.00 | 32.98 |
| and the OPL2 synth in SRAM | 29.09 | 35.09 | 31.20 |

The whole demo with the last: 3863 gametics in 4904 realtics, **27.6 fps** (I2S).

- The synth ran on core 1, but from the flash: sixteen copies of one loop, 19 KB, through the 16 KB XIP cache that the emulated CPU's memory goes through too. Any AdLib music cost the CPU a third of its speed. Now one loop of 3 KB in SRAM renders runs of samples between the envelope's steps (slot_render.cpp); its buffers, 64 samples instead of 1024, pay for it. `sh tools/opltest.sh` hashes 19 M samples of random notes: the old renderer's.
- `write_audio` read up to 512 bytes through the DMA at every step and kept what the full ring had room for: 4% of the CPU.
- The PC sampler names the x86 blocks of the code cache's buckets (`~C ps~`); `-DPS_FSHIFT=8 -DPS_FSPAN=0x00140000u` gives 256-byte flash buckets.

## Heretic (2026-12-24)

Heretic 1.2 shareware, `heretic -timedemo demo2` on M2 at 504 MHz, its sidecar on the card, fps by the game's own clock. The timed stretch is about 30 seconds from the start, not the whole demo.

| | fps |
|---|---|
| shorter flat accesses, the sidecar in PSRAM or flash | 7.05 |
| the hottest blocks also in the VGA's unused SRAM | 10.9 |
| DIV/IDIV, segment loads without the interpreter | 11.25 |
| the search for patched RETs | 11.8 |
| the regular build (a larger code cache than the profiling one above) | 12.27 |
| SHLD/SHRD with their flags, the sidecar recorded again | **12.82** |

The others with the same build, one run each: DOOM813H demo3 55.4 fps (was 41.5), Doom 286 demo1 27.8 (26.8), Doom 1.9 demo3 with sound 28 to 37 by hundreds of page flips, 1400 flips (the whole demo was 27.6), Wolfenstein 3D 37 while turning (35 to 37).

- **Flat accesses:** `xj_wok[page]` now says "RAM, and no code in this page or the next", so one look-up covers an access that crosses a page. 25.7 to 23.1 Thumb bytes for each x86 instruction.
- **The VGA's SRAM:** mode 13h shows 64 KB of the VGA's memory. After 100 ms in it the rest is lent to the translated code (527 more blocks, 124 KB; 91.5% to 98.4% of the instructions run from SRAM). An access above 64 KB, a mode change or a native program's video buffer takes it back. `~C frklend 0~` turns it off, `~C frklend 2~` takes it back all the time, as a test: 130 times in a run, and the pictures were the same.
- **The flash store:** a sidecar that needs more than half of the PSRAM store is copied to the flash at the program's first start (about 60 KB a second, with a progress bar) and used from there. While a sector is written, core 1 waits in SRAM with HDMI's line interrupt alone (`core1_quiet`), so the text picture stays: no late line or resync in three copies filmed, HSTX and PIO. In a graphics mode the picture still goes out. A build with `-DFLS_MPU` makes a stray read of the flash or PSRAM there fault. The copy works in the emptied code cache: the regular build has 2 KB of heap left, and a malloc there panicked. The PSRAM store then holds the blocks translated on the board.
- **Pins that don't fit:** when the cache is flushed too often, the share for pinned blocks is halved instead of the sidecar being given up.
- `SHLD`/`SHRD r32, r32, imm` with flags read later: 38% of the instructions one of the interpreter's two paths still ran (20,000 a second in all).
- `MOVS` and the like through a null segment did the copy instead of raising #GP. The fuzzer's `-DFZ_SEG` found it.
- Record a sidecar with the game's sound set up. Without it the sound mixer isn't in the file: Doom 1.9 flushed the cache 616 times in ten seconds.
- **Known difference:** when an instruction's flags are overwritten by the next one, they aren't computed. If the program then patches that next instruction, it can see the old flags. The fuzzer meets it in patched code (`-DFZ_VOL`), one case in 80 for one seed.

## The picture from the VGA memory's PSRAM part (2026-12-24)

Dangerous Dave 2 (mode 0Dh) lost the HDMI signal while scrolling: its pages go round all 256 KB of the VGA's memory, and the last 63 KB are in PSRAM. The line interrupt read them itself, up to 35 us for a line of 31.7 us, and the output restarted every few seconds.

The interrupt reads no PSRAM for the VGA's picture now. Core 1's loop copies those lines into 3 KB of SRAM ahead of the scan (`video_out_prefetch`); one that isn't there in time shows an earlier line again. The code cache is 4 KB smaller for it (114 KB).

`tools/dos/evga.asm` scrolls through all of the memory with the CPU busy in PSRAM (`evga 0D`), 8 s each on the M2, HSTX:

| mode | before: late lines, restarts | now: late, restarts | lines repeated |
|---|---|---|---|
| 0Dh, 0Eh (320x200, 640x200) | not measured | 0, 0 | 0 |
| 10h (640x350) | 10,230, 96 | 0, 0 | 44,488 |
| 12h (640x480) | 66,398, 264 | 0, 0 | 58,833 |

(Before: a slower scroll, 40 words a step instead of 280.) In the two high modes a picture in the PSRAM part shows repeated lines when the CPU is busy; the signal stays. Dangerous Dave 2, played for two minutes: no restart, no line repeated. `~C vstat~` counts them.
