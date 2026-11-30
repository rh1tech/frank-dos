#!/bin/bash
# the first instruction count where a fuzz case on the M33 (ARM_FLAGS as for
# armfuzz) and the host reference part: armbisect.sh SEED CASE [MAX]
# (FZMODE as for the fuzz; the reference is build/cpubench/x-ref, as armfuzz built it)
cd "$(dirname "$0")/../.."
S=$1 C=$2 lo=0 hi=${3:-20000}
st() {
	ARM_FLAGS="$ARM_FLAGS -DARM_FUZZ_START=$C -DARM_FUZZ_V=2 -DFZRUN_LIMIT=$1" tools/cpubench/run.sh armfuzz "$S" 1 >/dev/null 2>&1
	a=$(tr -d '\r' < build/cpubench/arm-out.txt | grep "^$C:" | sed 's/ code=.*//')
	b=$(FZLIMITC=$C FZLIMIT=$1 build/cpubench/x-ref fuzzone "$S" "$C" vv | grep "^$C:" | sed 's/ code=.*//')
	[ "$a" = "$b" ]
}
while [ $((hi - lo)) -gt 1 ]; do
	m=$(((lo + hi) / 2))
	if st $m; then lo=$m; else hi=$m; fi
	echo "$lo..$hi" >&2
done
echo "after $hi instructions:"
st $hi
echo "ref $b" | cut -c1-400
echo "arm $a" | cut -c1-400
st $lo
echo "before: $b" | cut -c1-400
