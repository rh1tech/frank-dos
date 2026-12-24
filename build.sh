#!/bin/bash
# FRANK DOS — build for one board: ./build.sh [BOARD] [-clean] [-uart] [-pio|-vga] [-- CMAKE_ARGS...]
#   BOARD: M2 (default), M1, OP (Olimex PICO-PC), Z0, NA, NB
#   -uart: the console on the UART, the native USB port a host (USB keyboards), in build-<board>-uart
#   -pio:  HDMI through PIO instead of HSTX, in build-<board>-pio
#   -vga:  VGA through the resistor ladder (M2, M1, OP), in build-<board>-vga
#   anything after --: more cmake arguments (-DPC_SAMPLE=ON, -DXJ_CODE_BYTES=..., ...)
# Output: build-<board>[-uart][-pio|-vga]/<board>_frank-dos.uf2
# SPDX-License-Identifier: MIT
set -e
cd "$(dirname "$0")"
BOARD=M2; CLEAN=0; CONSOLE=""; HDMI=""; EXTRA=()
while [ $# -gt 0 ]; do
    case $1 in
        -clean) CLEAN=1 ;;
        -uart) CONSOLE="-DFRANK_CONSOLE=uart" ;;
        -usb) CONSOLE="-DFRANK_CONSOLE=usb" ;;
        -pio) HDMI="-DFRANK_HDMI_BACKEND=pio" ;;
        -vga) HDMI="-DFRANK_VIDEO_OUT=vga" ;;
        --) shift; EXTRA=("$@"); break ;;
        -h|--help) sed -n 2,8p "$0"; exit 0 ;;
        *) BOARD=$(echo "$1" | tr a-z A-Z) ;;
    esac
    shift
done
[ "$BOARD" = NX ] && BOARD=NA       # (FRANK Next rev A was NX)
[ "$BOARD" = Z2 ] && BOARD=Z0       # (the Waveshare RP2350-PiZero was Z2)
[ "$BOARD" = PC ] && BOARD=OP       # (the Olimex PICO-PC was PC)
B=build-$(echo "$BOARD" | tr A-Z a-z)
[ "$CONSOLE" = "-DFRANK_CONSOLE=uart" ] && B="$B-uart"
[ "$HDMI" = "-DFRANK_HDMI_BACKEND=pio" ] && B="$B-pio"
[ "$HDMI" = "-DFRANK_VIDEO_OUT=vga" ] && B="$B-vga"
[ $CLEAN = 1 ] && rm -rf "$B"
: "${PICO_SDK_PATH:=$HOME/pico/pico-sdk}"
# (-U: the code cache's size is CMakeLists.txt's, not what an older build here had)
cmake -S . -B "$B" -G Ninja -UXJ_CODE_BYTES -DFRANK_BOARD="$BOARD" -DPICO_SDK_PATH="$PICO_SDK_PATH" $CONSOLE $HDMI \
    ${FRANK_SDK:+-DFRANK_SDK=$FRANK_SDK} "${EXTRA[@]}"
cmake --build "$B"
ls -1 "$B"/*.uf2
