#!/bin/sh
# Host test of the S9's clock registers (bsd/sys/hakios.starlte_rtc_regs.h, used by bsd/dev/starlte_rtc.c when
# rtc_pmic_set=1 writes the clock). Needs a C compiler (cc); nothing else of the tree is built.
set -e
D=$(cd "$(dirname "$0")" && pwd); O=${TMPDIR:-/tmp}/starlte-rtc-test.$$
${CC:-cc} -std=c11 -D_DARWIN_C_SOURCE -D_DEFAULT_SOURCE -Wall -Wextra -Werror -o "$O" "$D/starlte_rtc_test.c"
"$O"; r=$?; rm -f "$O"; exit $r
