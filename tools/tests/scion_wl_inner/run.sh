#!/bin/sh
# Host test for bsd/kern/scion_wl_inner.h: the real predicate must PASS, each broken one must FAIL.
#   sh tools/tests/scion_wl_inner/run.sh            (from the top of the tree; any C11 compiler)
set -u
D=$(cd "$(dirname "$0")" && pwd)
OUT=${TMPDIR:-/tmp}/scion_wl_inner.$$
CC=${CC:-cc}
rc=0
for b in 0 1 2 3; do
	$CC -std=c11 -Wall -Wextra -Werror -O1 -DBROKEN=$b -o "$OUT" "$D/wl_inner_test.c" || { echo "build $b failed"; exit 1; }
	if "$OUT" > "$OUT.txt"; then res=PASS; else res=FAIL; fi
	if [ $b -eq 0 ]; then
		[ $res = PASS ] || { cat "$OUT.txt"; echo "run.sh: FAIL: the real predicate fails"; rc=1; }
		tail -1 "$OUT.txt"
	else
		[ $res = FAIL ] || { echo "run.sh: FAIL: broken variant $b passed: the test cannot see it"; rc=1; }
		echo "broken $b: $(grep -c '^FAIL ' "$OUT.txt") failing check(s), as it must"
	fi
done
rm -f "$OUT" "$OUT.txt"
[ $rc -eq 0 ] && echo "run.sh: PASS"
exit $rc
