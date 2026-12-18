#!/bin/sh
# Host test of kern.hakios.haptics's rule (bsd/dev/hakios.starlte_haptic_mode.h, used by bsd/dev/starlte_haptic.c).
# Needs a C compiler (cc); nothing else of the tree is built.
set -e
D=$(cd "$(dirname "$0")" && pwd); O=${TMPDIR:-/tmp}/starlte-haptic-mode-test.$$
${CC:-cc} -std=c11 -Wall -Wextra -Werror -o "$O" "$D/starlte_haptic_mode_test.c"
"$O"; r=$?; rm -f "$O"; exit $r
