#!/bin/bash
# xjit's host tests: the Thumb-2 encoder against GNU as.
#   tools/xjtest/run.sh emit
set -e
cd "$(dirname "$0")/../.."
OUT=build/xjtest
mkdir -p "$OUT"
case "${1:-emit}" in
emit)
	cc -O1 -Wall -Wno-unused-function -I src -o "$OUT/xj_emit_test" tools/xjtest/xj_emit_test.c
	"$OUT/xj_emit_test" "$OUT"
	arm-none-eabi-as -o "$OUT/emit.o" "$OUT/emit.s"
	arm-none-eabi-objcopy -O binary -j .text "$OUT/emit.o" "$OUT/emit-as.bin"
	if cmp -s "$OUT/emit.bin" "$OUT/emit-as.bin"; then
		echo "encoder: matches GNU as"
	else
		cmp "$OUT/emit.bin" "$OUT/emit-as.bin" | head -1
		off=$(cmp "$OUT/emit.bin" "$OUT/emit-as.bin" | awk '{print $5}' | tr -d ,)
		echo "first difference at byte $off:"
		o=$(( (off - 1) / 2 * 2 ))
		arm-none-eabi-objdump -d --start-address=$(( o - 8 )) --stop-address=$(( o + 8 )) "$OUT/emit.o" | grep -E '^ +[0-9a-f]+:'
		xxd -s $(( (off - 1) / 4 * 4 - 8 )) -l 24 "$OUT/emit.bin"
		exit 1
	fi
	;;
esac
