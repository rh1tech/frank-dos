# FRANK DOS — native DOS for the FRANK RP2350 boards, on frank-sdk
#
# ./build.sh BOARD   (M2, M1, OP, Z0, NA, NB; see frank-sdk/docs/boards)
#
# Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.19)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(FRANK_BOARD "M2" CACHE STRING "Board: M2, M1, OP, Z0, NA, NB")
if(NOT FRANK_SDK)
    set(FRANK_SDK ${CMAKE_CURRENT_LIST_DIR}/frank-sdk)
endif()
# VGA (FRANK_VIDEO_OUT=vga): the scanout that has the pairs mode
set(FRANK_VGA_BACKEND "pio" CACHE STRING "VGA back-end")
include(${FRANK_SDK}/cmake/board.cmake)
include(${FRANK_SDK_DIR}/pico_sdk_import.cmake)

project(frank_dos C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
pico_sdk_init()
add_subdirectory(${FRANK_SDK_DIR} frank-sdk)

# version.txt: "MAJOR MINOR" (release.sh writes it), shown as vMAJOR.MM
file(STRINGS ${CMAKE_CURRENT_LIST_DIR}/version.txt _ver LIMIT_COUNT 1)
string(REGEX MATCHALL "[0-9]+" _ver "${_ver}")
list(GET _ver 0 FRANK_DOS_VERSION_MAJOR)
list(GET _ver 1 FRANK_DOS_VERSION_MINOR)
math(EXPR _min "${FRANK_DOS_VERSION_MINOR}" OUTPUT_FORMAT DECIMAL)
if(_min LESS 10)
    set(_min "0${_min}")
endif()
set(FW_VERSION "v${FRANK_DOS_VERSION_MAJOR}.${_min}")
message(STATUS "frank-dos ${FW_VERSION}: ${FRANK_BOARD}, console ${FRANK_CONSOLE}, USB host ${FRANK_USB_HOST}")

#=============================================================================
# Options
#=============================================================================
option(DEBUG_ENABLED "Verbose boot log" OFF)
option(EMM "LTEMM (expanded memory) support" OFF)
option(PROFILE_ENABLED "i386 instruction profiling" OFF)
option(SUBSYS_PROFILE "core-0 subsystem cycle accounting" OFF)
option(PIN_CLOCKS "(kept for the bench scripts: the clocks are the board's)" OFF)
option(CODE_PROFILE "Measure the guest code working set" OFF)
option(VGA_FLIPCRC "Hash what each 20th page flip shows (~C flips~), to compare with the host runner" OFF)
option(PC_SAMPLE "Sample core-0 PC to find hot spots (~C ps~)" OFF)
option(BB_PROFILE "Profile guest basic blocks" OFF)
option(EXEC1_OPHIST "Count the opcodes cpu_exec1 runs (~C ophist~)" OFF)
option(FX_STATS "the fast loops' fall back counters (~C fxstats~)" OFF)
set(AUTOTYPE "" CACHE STRING "Keys to type into the guest after boot")

# The CPU: the classic interpreter (jit=0), the 16-bit fast loop (jit=2) and
# the second core with its x86 -> Thumb-2 JIT (jit=4), as variants of one
# SRAM overlay picked at boot (frankdos.ini jit=)
# (the same boot heap everywhere: PIO HDMI takes 6 KB more SRAM than HSTX, its
# 4 KB stack and 2 KB of tables out of the scratch banks; a USB host on
# PIO-USB, Z0's keyboard, 20 KB, on the native port 4 KB)
set(XJ_CODE_BYTES_DEFAULT 116736)
if(FRANK_HDMI_BACKEND STREQUAL "pio")
    math(EXPR XJ_CODE_BYTES_DEFAULT "${XJ_CODE_BYTES_DEFAULT} - 6144")
endif()
if(FRANK_USB_HOST STREQUAL "native")
    math(EXPR XJ_CODE_BYTES_DEFAULT "${XJ_CODE_BYTES_DEFAULT} - 4096")
elseif(NOT FRANK_USB_HOST STREQUAL "none")
    math(EXPR XJ_CODE_BYTES_DEFAULT "${XJ_CODE_BYTES_DEFAULT} - 20480")
endif()
if(FRANK_BOARD MATCHES "^N[AB]$")        # (the SD card on SDIO: 2 KB more; and the heap's slack)
    math(EXPR XJ_CODE_BYTES_DEFAULT "${XJ_CODE_BYTES_DEFAULT} - 4096")
endif()
set(XJ_CODE_BYTES ${XJ_CODE_BYTES_DEFAULT} CACHE STRING "jit=4: the code cache's bytes (what the overlay's SRAM leaves; the boot needs 37 KB of heap)")
set(XJ_IND 512 CACHE STRING "jit=4: the indirect jumps' table, entries (16 bytes each, from the same SRAM)")
set(XJ_DIAG_DEFS "" CACHE STRING "jit=4: extra definitions for diagnostic builds")
option(GFX_SPLIT "the VGA memory's top in PSRAM, under the native arena" ON)

#=============================================================================
# The FreeDOS kernel, native (DnCraptor's port, src/fdos) and its runtime
#=============================================================================
set(FDOS_SOURCES
    src/fdos/boot.c src/fdos/intr.c src/fdos/initclk.c src/fdos/initdisk.c src/fdos/dyninit.c
    src/fdos/config.cpp src/fdos/memmgr.cpp src/fdos/inithma.c src/fdos/dsk.cpp src/fdos/dosfns.cpp
    src/fdos/fcbfns.c src/fdos/lfnapi.c src/fdos/lfn_guest_proxy.cpp src/fdos/fatfs.cpp
    src/fdos/fattab.cpp src/fdos/fatdir.cpp src/fdos/blockio.cpp src/fdos/filemap.cpp src/fdos/chario.c src/fdos/kernel.c
    src/fdos/native_devices.cpp src/fdos/kernel_guest_proxy.cpp src/fdos/mcb_proxy.cpp src/fdos/task.c
    src/fdos/fcom/fcom.c src/fdos/fcom/fcom_guest.cpp src/fdos/nls.c src/fdos/ioctl.c
    src/fdos/ioctl_guest_proxy.cpp src/fdos/fdos_21h.cpp src/fdos/fdos_2528.c src/fdos/fdos_29h.c
    src/fdos/fdos_2fh.c
    src/fdos/dosrt.c
    src/fdos/dosdbg.c
    src/fdos/sddrive.c
)

#=============================================================================
# The firmware
#=============================================================================
# the BIOS ROM: rom.asm assembled (nasm) into a C array
set(HLE_ROM_C ${CMAKE_BINARY_DIR}/gen/rom_bin.c)
add_custom_command(
    OUTPUT ${HLE_ROM_C}
    COMMAND ${CMAKE_COMMAND} -E env python3 ${CMAKE_CURRENT_LIST_DIR}/tools/mkrom.py
            ${CMAKE_CURRENT_LIST_DIR}/src/hle/rom.asm ${CMAKE_CURRENT_LIST_DIR}/src/hle/rom_layout.h ${HLE_ROM_C}
    DEPENDS ${CMAKE_CURRENT_LIST_DIR}/tools/mkrom.py ${CMAKE_CURRENT_LIST_DIR}/src/hle/rom.asm
            ${CMAKE_CURRENT_LIST_DIR}/src/hle/rom_layout.h
    COMMENT "Assembling the BIOS ROM")

# the system diskette: floppy/ as A: in the firmware, and FRANKDOS.IMG for the card
file(GLOB FLOPPY_FILES CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/floppy/*)
set(FLOPPY_S ${CMAKE_BINARY_DIR}/gen/floppy_rom.S)
add_custom_command(
    OUTPUT ${FLOPPY_S} ${CMAKE_BINARY_DIR}/FRANKDOS.IMG
    COMMAND python3 ${CMAKE_CURRENT_LIST_DIR}/tools/mkfloppy.py ${CMAKE_CURRENT_LIST_DIR}/floppy
            ${CMAKE_BINARY_DIR}/FRANKDOS.IMG ${FLOPPY_S}
    DEPENDS ${CMAKE_CURRENT_LIST_DIR}/tools/mkfloppy.py ${FLOPPY_FILES}
    COMMENT "Making the system diskette")

add_executable(frank_dos
    src/main.c
    ${FLOPPY_S}
    src/board_io.c
    src/video_out.c
    src/audio.c
    src/hle/boot.c
    src/hle/hle.c
    src/hle/int10.c
    src/hle/int13.c
    src/hle/kbd.c
    src/hle/misc.c
    src/hle/fonts/font8x8.c
    src/hle/fonts/font8x14.c
    src/hle/coro_rp2350.c
    src/hle/coro_rp2350.S
    src/fdos/bios_shim.c
    src/ezabi/dos_api.c
    src/ezabi/ezabi_real.c
    ${HLE_ROM_C}
    src/platform_rp2350.c
    src/stubs_rp2350.c
    src/diskui.c
    src/config_save.c
    src/wallclock.c     # the date and time: the board's clock chip, the card
    src/cxx_nothrow.cpp
    src/ui/setup.c
    src/ui/welcome.c
    src/ui/osd.c
    src/ui/font8x16.c

    # the PC: CPU, chips, devices
    src/i386.c          # frank-react's core: fastloop.inc is #included here
    src/pc.c
    src/i8042.c src/i8254.c src/i8257.c src/i8259.c
    src/vga.c src/disk.c src/ide.c src/fdd.c src/pci.c src/misc.c
    src/adlib.c src/sb16.c src/pcspk.c src/sn76489.c src/dss.c
    src/emu8950/emu8950.c src/emu8950/emuadpcm.c src/emu8950/slot_render.cpp
    src/fpu.c
    src/ini.c
    src/profile_subsys.c
    src/codeprofile.c
    src/gameport.c
    src/pcsample.c
    src/bbprofile.c
    src/autotype.c
    src/netredirect.c   # the SD card as a network drive (mapdrive.com)
    src/qmi.c           # flash reads without a command; ~C qmi~
    src/sdcache.c       # the card's sectors in free extended memory
)
target_include_directories(frank_dos PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/src
    ${CMAKE_CURRENT_LIST_DIR}/src/ui
)
target_compile_definitions(frank_dos PRIVATE
    FW_NAME="frank-dos" FW_VERSION="${FW_VERSION}"
    FRANK_DOS_VERSION_MAJOR=${FRANK_DOS_VERSION_MAJOR}
    FRANK_DOS_VERSION_MINOR=${FRANK_DOS_VERSION_MINOR}
    BOARD_VARIANT_STR="${FRANK_BOARD}"
    PICO_ON_DEVICE=1
    RP2350_BUILD=1
    # the USB console's own round, in flash: each ms by default (an interrupt of the USB
    # controller asks for one at once, whatever this is)
    PICO_STDIO_USB_TASK_INTERVAL_US=4000
    # the guest: 8 MB of PSRAM, 256 KB of VGA memory, a 486
    EMU_MEM_SIZE_MB=8
    EMU_VGA_MEM_SIZE_KB=256
    EMU_CPU_GEN=4
    NO_NETWORK=1
    I386_ENABLE_INLINE=1
    SOUND_FREQUENCY=44100
    # frank-dos keeps newlib's malloc and its movable top (platform_rp2350.c)
    FRANK_OWN_HEAP=1
    # OPL2
    USE_EMU8950_OPL
    EMU8950_SLOT_RENDER=1
    EMU8950_NO_RATECONV=1
    EMU8950_NO_WAVE_TABLE_MAP=1
    EMU8950_NO_TLL=1
    EMU8950_NO_FLOAT=1
    EMU8950_NO_TIMER=1
    EMU8950_NO_TEST_FLAG=1
    EMU8950_SIMPLER_NOISE=1
    EMU8950_SHORT_NOISE_UPDATE_CHECK=1
    EMU8950_LINEAR_SKIP=1
    EMU8950_LINEAR_END_OF_NOTE_OPTIMIZATION
    EMU8950_NO_PERCUSSION_MODE=1
    EMU8950_LINEAR=1
    # the OPL2 synth on core 1 (adlib.c: adlib_core1_poll)
    ADLIB_CORE1=1
    FRANK_AUDIO_RING=1024 FRANK_HDMI_AUDIO_RING=1024
    FRANK_CORE1_STACK=256    # (frank_launch_core1 is not used: core 1 has SCRATCH_Y)
    # FatFs as frank-dos had it (frank-sdk's ffconf.h takes these): names in
    # the DOS code page (866), a sector buffer a file (the disk images and the
    # kernel's files read side by side), no lock (an image opened twice)
    FF_CODE_PAGE=866 FF_LFN_UNICODE=0 FF_FS_TINY=0 FF_FS_LOCK=0 FF_USE_EXPAND=1 FF_USE_MKFS=0
)
# another CPU clock than the board's (frank-sdk takes its PSRAM and flash
# timing for it): -DFRANK_CPU_MHZ=378
if(DEFINED FRANK_CPU_MHZ AND NOT FRANK_CPU_MHZ STREQUAL "")
    target_compile_definitions(frank_dos PRIVATE FRANK_CPU_MHZ=${FRANK_CPU_MHZ})
endif()
if(EMM)
    target_compile_definitions(frank_dos PRIVATE EMULATE_LTEMS=1)
endif()
if(DEBUG_ENABLED)
    target_compile_definitions(frank_dos PRIVATE DEBUG_ENABLED=1)
endif()
if(PROFILE_ENABLED)
    target_compile_definitions(frank_dos PRIVATE I386_PROFILE=1)
endif()
if(SUBSYS_PROFILE)
    target_compile_definitions(frank_dos PRIVATE SUBSYS_PROFILE=1)
endif()
if(NOT AUTOTYPE STREQUAL "")
    target_compile_definitions(frank_dos PRIVATE AUTOTYPE_STR="${AUTOTYPE}")
endif()
if(EXEC1_OPHIST)
    target_compile_definitions(frank_dos PRIVATE EXEC1_OPHIST=1)
endif()
if(FX_STATS)
    target_compile_definitions(frank_dos PRIVATE FX_STATS=1)
endif()
if(BB_PROFILE)
    target_compile_definitions(frank_dos PRIVATE BB_PROFILE=1)
endif()
if(VGA_FLIPCRC)
    target_compile_definitions(frank_dos PRIVATE VGA_FLIPCRC=1)
endif()
if(PC_SAMPLE)
    target_compile_definitions(frank_dos PRIVATE PC_SAMPLE=1)
    set(PS_FSHIFT 11 CACHE STRING "the PC sampler's flash buckets, log2 bytes")
    set(PS_FSPAN 0x00200000u CACHE STRING "the PC sampler's flash span from 0x10000000")
    target_compile_definitions(frank_dos PRIVATE PS_FSHIFT=${PS_FSHIFT} PS_FSPAN=${PS_FSPAN})
endif()
if(CODE_PROFILE)
    target_compile_definitions(frank_dos PRIVATE CODE_PROFILE=1)
endif()

# the CPU's overlay (boards/memmap_frankdos.ld): cpu_exec1 in SRAM, the
# variants the jit setting picks at boot
target_compile_definitions(frank_dos PRIVATE
    CPU_EXEC1_SRAM=1 FX_SRAM=0 JIT16=0 EXEC1_OVERLAY=1
    FX16_ENABLE=1)
include(${CMAKE_CURRENT_LIST_DIR}/src/xjit/xj_hash.cmake)
target_compile_definitions(frank_dos PRIVATE XJIT_ENABLE=1 FCORE_ENABLE=1 FC_SMALL=1
    XJ_CODE_BYTES=${XJ_CODE_BYTES}u XJ_HOT=16 XJ_IND=${XJ_IND}u XJ_SRC_HASH=${XJ_SRC_HASH})
if(XJ_DIAG_DEFS)
    target_compile_definitions(frank_dos PRIVATE ${XJ_DIAG_DEFS})
endif()
if(GFX_SPLIT)
    target_compile_definitions(frank_dos PRIVATE GFX_SPLIT=1)
endif()
# the SDK's pairs mode (640x480, two colours per index): the VGA renderers' output
target_compile_definitions(frank_dos PRIVATE FRANK_VIDEO_PAIRS=1)
# only 640x480 through the row callback: lines no wider (the SDK's default, 800,
# takes 1.9 KB more SRAM), and no line builder (its window and line formats)
target_compile_definitions(frank_dos PRIVATE FRANK_VIDEO_MAX_W=640 FRANK_VIDEO_NO_BUILDER=1)

target_compile_options(frank_dos PRIVATE -O3 -ffunction-sections -fdata-sections)
# the line renderers run in the video IRQ: no loops turned into newlib calls
set_source_files_properties(src/video_out.c PROPERTIES COMPILE_OPTIONS "-fno-tree-loop-distribute-patterns")
set_source_files_properties(src/fastloop_m33.S PROPERTIES COMPILE_FLAGS "-mcpu=cortex-m33 -mthumb")

# jit=5, the default: the CPU core of murm386 (src/tcore), a library of its own
# so that the linker script can put its SRAM into the CPU's overlay
option(TCORE "murm386's fast interpreters and traces (jit=5)" ON)
if(EMM OR NOT GFX_SPLIT)
    set(TCORE OFF)
endif()
if(TCORE)
    set(TC ${CMAKE_CURRENT_LIST_DIR}/src/tcore)
    add_library(tcore STATIC ${TC}/xrip.c ${TC}/tc_arena.c ${TC}/tc_fpu.c
        ${TC}/fast16_jit.c ${TC}/fast32_jit.c ${TC}/fast16_m33.S ${TC}/fast32_m33.S ${TC}/fast32p_m33.S ${TC}/dcp_double.S
        ${TC}/xlat/x86_decode.c ${TC}/xlat/pm32_decode.c ${TC}/xlat/arm_emit.c ${TC}/xlat/pm32_mpu.c)
    target_include_directories(tcore PRIVATE ${TC} $<TARGET_PROPERTY:frank_dos,INCLUDE_DIRECTORIES>)
    target_compile_definitions(tcore PRIVATE $<TARGET_PROPERTY:frank_dos,COMPILE_DEFINITIONS>
        NO_PAGING=1 FAST16=1 FAST16_JIT=1 FAST32=1 XLAT=1 XRIP_SRAM=0
        XLAT_PM32=0 XLAT_PRECOMPILE=0 XRIP_IRQ_BRIDGE=0 ${TC_DIAG_DEFS}
        # what a program with paging mostly writes to (Quake's screen and z-buffer) goes
        # past the XIP cache, the MPU sees to the other users of it (past_pages.inl)
        XLAT_MPU=1 F32_PAST_PAGES=1 F32_PAST_CACHE=1)
    target_compile_options(tcore PRIVATE -O2 -fno-strict-aliasing -ffunction-sections -fdata-sections -w)
    set_source_files_properties(${TC}/fast32_jit.c ${TC}/fast16_jit.c PROPERTIES COMPILE_OPTIONS "-Os")
    # copied to where the display lends memory (lent_code.h): no relative calls
    # out of there, no tables with addresses in it
    set_source_files_properties(${TC}/tc_fpu.c PROPERTIES COMPILE_OPTIONS "-mlong-calls;-fno-jump-tables")
    target_link_libraries(tcore PRIVATE pico_stdlib_headers pico_time_headers hardware_sync_headers)
    target_compile_definitions(frank_dos PRIVATE TCORE_ENABLE=1)
    target_link_libraries(frank_dos tcore)
endif()

add_library(fdos STATIC ${FDOS_SOURCES})
set_source_files_properties(src/fdos/fcom/fcom.c PROPERTIES LANGUAGE CXX)
target_include_directories(fdos BEFORE PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/src/fdos/compat
    ${CMAKE_CURRENT_LIST_DIR}/src
    ${CMAKE_CURRENT_LIST_DIR}/src/fdos
    ${CMAKE_CURRENT_LIST_DIR}/src/fdos/hdr
    $<TARGET_PROPERTY:frank_dos,INCLUDE_DIRECTORIES>)
target_compile_definitions(fdos PRIVATE
    $<TARGET_PROPERTY:frank_dos,COMPILE_DEFINITIONS>
    WITHFAT32=1 WITHLFNAPI=1 I386_MODE=1 EMU_CPU_GEN=3
    SD_DATA_DIR="dos" SD_DATA_DIR_SLASH="dos/")
target_compile_options(fdos PRIVATE -O2 -ffunction-sections -fdata-sections -Wno-unused-parameter -Wno-sign-compare
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti -std=gnu++17>)
target_link_libraries(fdos PRIVATE pico_stdlib_headers hardware_pio_headers hardware_gpio_headers
    pico_time_headers hardware_sync_headers)
# (frank_storage's headers only: an INTERFACE library's sources would be compiled into libfdos)
target_include_directories(fdos PRIVATE $<TARGET_PROPERTY:frank_storage,INTERFACE_INCLUDE_DIRECTORIES>)

# newlib-nano's number conversions are weak (NULL unless something references
# them); the native application ABI's vsscanf (slot 102) needs them
target_link_options(frank_dos PRIVATE -Wl,-u,_scanf_i -Wl,-u,_scanf_float -Wl,-u,_printf_float
    -Wl,--gc-sections
    # (sdcache.c, between FatFs and the SDK's card drivers)
    -Wl,--wrap=disk_read -Wl,--wrap=disk_write -Wl,--wrap=disk_ioctl -Wl,--wrap=disk_initialize)
target_link_libraries(frank_dos
    fdos
    frank_video frank_audio frank_storage frank_input frank_rtc
    pico_stdlib pico_multicore
    hardware_spi hardware_dma hardware_pio hardware_clocks hardware_vreg hardware_flash
    hardware_watchdog hardware_irq hardware_interp hardware_i2c hardware_pwm
)
frank_firmware(frank_dos NAME frank-dos)
# frank-dos's own layout (after frank_firmware, which sets the SDK's): the
# CPU overlay, the native application ABI's table at 0x10100000, the
# FreeDOS kernel's data at the top of PSRAM
if(FRANK_HDMI_BACKEND STREQUAL "pio")
    # PIO HDMI (Z0, M1, -pio) has both scratch banks for its tables: core 0's
    # stack in the top 4 KB of main RAM instead of SCRATCH_Y, and frank-dos's
    # own scratch data (FRANK_DOS_SCRATCH=0) in main RAM
    file(READ ${CMAKE_CURRENT_LIST_DIR}/boards/memmap_frankdos.ld LD)
    string(REPLACE "RAM(rwx) : ORIGIN =  0x20000000, LENGTH = 512k"
        "RAM(rwx) : ORIGIN =  0x20000000, LENGTH = 508k\n    STACK_RAM(rwx) : ORIGIN = 0x2007F000, LENGTH = 4k" LD "${LD}")
    string(REPLACE "KEEP(*(.stack*))\n    } > SCRATCH_Y" "KEEP(*(.stack*))\n    } > STACK_RAM" LD "${LD}")
    string(REPLACE "__StackTop = ORIGIN(SCRATCH_Y) + LENGTH(SCRATCH_Y);"
        "__StackTop = ORIGIN(STACK_RAM) + LENGTH(STACK_RAM);" LD "${LD}")
    if(NOT LD MATCHES "STACK_RAM\\(rwx\\)" OR NOT LD MATCHES "} > STACK_RAM" OR NOT LD MATCHES "ORIGIN\\(STACK_RAM\\) \\+")
        message(FATAL_ERROR "frank-dos: boards/memmap_frankdos.ld changed: the PIO variant's edits no longer apply")
    endif()
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/memmap_frankdos_pio.ld "${LD}")
    pico_set_linker_script(frank_dos ${CMAKE_CURRENT_BINARY_DIR}/memmap_frankdos_pio.ld)
    target_compile_definitions(frank_dos PRIVATE FRANK_DOS_SCRATCH=0)
else()
    pico_set_linker_script(frank_dos ${CMAKE_CURRENT_LIST_DIR}/boards/memmap_frankdos.ld)
    target_compile_definitions(frank_dos PRIVATE FRANK_DOS_SCRATCH=1)
endif()
