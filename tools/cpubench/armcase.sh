#!/bin/bash
# one fuzz case on the M33 (ARM_FLAGS as for armfuzz) and on the host
# reference, full state from both:  armcase.sh SEED I
set -e
cd "$(dirname "$0")/../.."
S=$1 I=$2
echo "== host reference"
build/cpubench/x-ref fuzzone "$S" "$I" vv | tail -2
ARM_FLAGS="$ARM_FLAGS -DARM_FUZZ_START=$I -DARM_FUZZ_V=2" tools/cpubench/run.sh armfuzz "$S" 1 >/dev/null 2>&1 || true
echo "== M33"
tr -d '\r' < build/cpubench/arm-out.txt | grep -v '^S ' | tail -2
