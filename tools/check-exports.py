#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors
# Usage: check-exports.py --header pie/gpud_platform.h --exports pie-gpud.exports [--nm NM --binary pie-gpud]
import argparse
import re
import subprocess

p = argparse.ArgumentParser(description="Check that the export list, the platform header and pie-gpud agree")
p.add_argument("--header", required=True)
p.add_argument("--exports", required=True)
p.add_argument("--nm")
p.add_argument("--binary")
a = p.parse_args()

text = re.sub(r"/\*.*?\*/", "", open(a.header).read(), flags=re.S)
declared = {"_" + name for name in re.findall(r"\b(gpud_\w+)\s*\(", text)}
listed = [line.strip() for line in open(a.exports) if line.strip() and not line.startswith("#")]
if len(listed) != len(set(listed)):
    raise SystemExit("export list has duplicates")
listed = set(listed)
if listed - {"_main"} != declared:
    raise SystemExit("export list and header differ: list only " + ", ".join(sorted(listed - {"_main"} - declared)) +
                     "; header only " + ", ".join(sorted(declared - listed)))
if a.binary:
    out = subprocess.run([a.nm, "-gU", a.binary], capture_output=True, text=True, check=True).stdout
    exported = {line.split()[-1] for line in out.splitlines() if line.strip()}
    if exported != listed:
        raise SystemExit("pie-gpud exports differ: extra " + ", ".join(sorted(exported - listed)) +
                         "; missing " + ", ".join(sorted(listed - exported)))
print(f"exports: {len(listed)} symbols match the header" + (" and the binary" if a.binary else ""))
