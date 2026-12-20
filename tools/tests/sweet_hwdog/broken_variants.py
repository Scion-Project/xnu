#!/usr/bin/env python3
"""
Runs hwdog_test.c against broken copies of bsd/dev/starlte_hwdog.h: each copy must make the test fail.
  python3 tools/tests/sweet_hwdog/broken_variants.py            (from the top of the tree; needs cc)
"""
import os, subprocess, sys, tempfile

HDR = "bsd/dev/starlte_hwdog.h"
TEST = "tools/tests/sweet_hwdog/hwdog_test.c"
SLEEP_FEED = """	if (d->wdt != NULL && d->state == HWDOG_RUNNING && d->test == 0) {
		starlte_hwdog_core_feed(d);
		d->sleep_feeds++;"""
VARIANTS = [
    ("the sleep feed writes nothing", SLEEP_FEED, SLEEP_FEED.replace("		starlte_hwdog_core_feed(d);\n", "")),
    ("the sleep feed ignores kern.sweethwdog_test=1", SLEEP_FEED, SLEEP_FEED.replace(" && d->test == 0", "")),
    ("the sleep feed feeds in any state", SLEEP_FEED, SLEEP_FEED.replace(" && d->state == HWDOG_RUNNING && d->test == 0", "")),
    ("the sleep feed arms a stopped WDT1", SLEEP_FEED,
     SLEEP_FEED.replace("		starlte_hwdog_core_feed(d);\n", "		starlte_hwdog_core_run(d);\n")
     .replace(" && d->state == HWDOG_RUNNING", "")),
    ("the tick no longer feeds", """	if (d->wdt != NULL && d->state == HWDOG_RUNNING && d->test == 0) {
		starlte_hwdog_core_feed(d);
	}""", """	if (d->wdt != NULL && d->state == HWDOG_RUNNING && d->test == 0) {
	}"""),
]

src = open(HDR).read()
cc = os.environ.get("CC", "cc")
bad = 0
with tempfile.TemporaryDirectory() as t:
    for i, (what, old, new) in enumerate(VARIANTS):
        if old not in src:
            print("NO MATCH", what); bad = 1; continue
        d = os.path.join(t, str(i)); os.mkdir(d)
        open(os.path.join(d, "starlte_hwdog.h"), "w").write(src.replace(old, new, 1))
        exe = os.path.join(d, "t")
        subprocess.run([cc, "-w", "-I", d, "-o", exe, TEST], check=True)
        r = subprocess.run([exe], capture_output=True, text=True)
        first = next((l for l in r.stdout.splitlines() if l.startswith("FAIL")), "")
        if r.returncode == 0:
            print("PASSED (must fail):", what); bad = 1
        else:
            print("fails as it must:", what, "--", first)
sys.exit(bad)
