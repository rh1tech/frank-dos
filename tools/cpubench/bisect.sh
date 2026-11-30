#!/bin/bash
# the first instruction where two host builds part (after run.sh case or
# fuzz built them: build/cpubench/x-ref and x-cur): bisect.sh SEED CASE [MAX]
# FZMODE as for the fuzz. Prints the state before it and its bytes.
cd "$(dirname "$0")/../.."
O=build/cpubench
S=$1 C=$2 MAX=${3:-400}
for n in $(seq 1 "$MAX"); do
	a=$(FZLIMITC=$C FZLIMIT=$n $O/x-ref fuzzfrom "$S" 0 $((C + 1)) vv | grep "^$C:" | sed 's/ code=.*//')
	b=$(FZLIMITC=$C FZLIMIT=$n $O/x-cur fuzzfrom "$S" 0 $((C + 1)) vv | grep "^$C:" | sed 's/ code=.*//')
	if [ "$a" != "$b" ]; then
		echo "after $n instructions:"
		echo "ref $a"
		echo "cur $b"
		prev=$(FZLIMITC=$C FZLIMIT=$((n - 1)) $O/x-ref fuzzfrom "$S" 0 $((C + 1)) vv | grep "^$C:")
		echo "before: $prev" | cut -c1-200
		exit 0
	fi
done
echo "no difference in $MAX instructions"
