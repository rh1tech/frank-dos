#!/bin/sh
# opltest.sh [EMU8950_DIR]: tools/opltest.c on the Mac, with the firmware's options
cd "$(dirname "$0")/.." || exit 1
D=${1:-src/emu8950}; T=$(mktemp -d)
O="-O2 -w -I$D -DEMU8950_SLOT_RENDER=1 -DEMU8950_NO_RATECONV=1 -DEMU8950_NO_WAVE_TABLE_MAP=1 -DEMU8950_NO_TLL=1 -DEMU8950_NO_FLOAT=1
 -DEMU8950_NO_TIMER=1 -DEMU8950_NO_TEST_FLAG=1 -DEMU8950_SIMPLER_NOISE=1 -DEMU8950_SHORT_NOISE_UPDATE_CHECK=1 -DEMU8950_LINEAR_SKIP=1
 -DEMU8950_LINEAR_END_OF_NOTE_OPTIMIZATION=1 -DEMU8950_NO_PERCUSSION_MODE=1 -DEMU8950_LINEAR=1 -DUSE_EMU8950_OPL $OPLTEST_FLAGS"
cc $O -c "$D/emu8950.c" -o "$T/a.o" && cc $O -c "$D/emuadpcm.c" -o "$T/b.o" && c++ -std=c++17 $O -c "$D/slot_render.cpp" -o "$T/c.o" &&
cc $O tools/opltest.c -c -o "$T/d.o" && c++ "$T"/*.o -o "$T/t" && "$T/t"
r=$?; rm -rf "$T"; exit $r
