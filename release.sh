#!/bin/bash
#
# FRANK DOS — native DOS for RP2350
#
# Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
# https://github.com/rh1tech/frank-dos
# SPDX-License-Identifier: MIT
#
# release.sh — the release images of every board:
#   ./release.sh [A.BB] [BOARD...]   A.BB: written to version.txt (default: what it has)
# Output in release/:
#   <board>_frank-dos_A_BB.uf2       M2, M1, OP, Z0, NA, NB: USB is the keyboard's and
#                                    mouse's host (Z0: both ports), HDMI, no USB console
#   frank-dos_sdcard_A_BB.zip        what goes on a new SD card (sdcard/)
# Each board is built from nothing in build-release/<board>.
#
set -e
cd "$(dirname "$0")"
if [[ "$1" =~ ^[0-9]+\.[0-9]+$ ]]; then
    printf '%d %02d\n' "${1%%.*}" "$((10#${1#*.}))" > version.txt
    shift
fi
read -r MAJOR MINOR < version.txt
VER=$(printf '%d_%02d' "$MAJOR" "$((10#$MINOR))")
: "${PICO_SDK_PATH:=$HOME/pico/pico-sdk}"
BOARDS=("$@")
[ ${#BOARDS[@]} -gt 0 ] || BOARDS=(M2 M1 OP Z0 NA NB)
mkdir -p release
for b in "${BOARDS[@]}"; do
    b=$(echo "$b" | tr a-z A-Z); l=$(echo "$b" | tr A-Z a-z)
    case $b in
        Z0) IO=(-DFRANK_CONSOLE=none -DFRANK_USB_HOST=both) ;;
        *)  IO=(-DFRANK_CONSOLE=uart -DFRANK_USB_HOST=native) ;;
    esac
    B=build-release/$l
    rm -rf "$B"
    mkdir -p "$B"
    if ! { cmake -S . -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release -DFRANK_BOARD="$b" -DPICO_SDK_PATH="$PICO_SDK_PATH" "${IO[@]}" &&
           cmake --build "$B" ${JOBS:+-j$JOBS}; } > "$B/build.log" 2>&1; then
        tail -20 "$B/build.log"
        echo "release.sh: $b failed ($B/build.log)" >&2
        exit 1
    fi
    cp "$B/${l}_frank-dos.uf2" "release/${l}_frank-dos_$VER.uf2"
    echo "release/${l}_frank-dos_$VER.uf2"
done
ZIP=$PWD/release/frank-dos_sdcard_$VER.zip
rm -f "$ZIP"
(cd sdcard && zip -qrX "$ZIP" . -x '*.DS_Store')
echo "release/$(basename "$ZIP")"
