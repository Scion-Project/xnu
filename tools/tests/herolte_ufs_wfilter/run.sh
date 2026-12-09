#!/bin/sh
# The UFS root driver's write filter (bsd/dev/herolte_ufs_wfilter.h: which WRITE(10)s bsd/dev/herolte_ufs.c sends to the
# flash, and which partition may take them) on this machine: herolte_ufs_wfilter_test.c built against it under the
# address and undefined-behaviour sanitizers, and run. The header is plain C.
# usage: tools/tests/herolte_ufs_wfilter/run.sh
set -e
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
${CC:-cc} -std=c11 -D_DEFAULT_SOURCE -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	herolte_ufs_wfilter_test.c -o "$tmp/herolte_ufs_wfilter_test"
"$tmp/herolte_ufs_wfilter_test"
