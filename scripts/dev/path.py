#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Lists the cache functions that a traced program ran, in the order of their first use.
# usage: path.py BOOTLOG SYM.PY [FROMLINE [TOLINE]] [LIB,LIB...]
# The boot needs --log trap,caller --only PROGRAM. Each system call then logs its return
# addresses, and this tool names them. Take FROMLINE with wc -l before an action. LIB limits
# the list to some images, for example AppKit,SkyLight,AE. A function that makes no system
# call and calls none that does is not in the list.
import re, subprocess, sys
a = sys.argv[1:]
log, sympy = a[0], a[1]
nums = [int(v) for v in a[2:] if v.isdigit()]
libs = [v for v in a[2:] if not v.isdigit()]
libs = set(libs[0].split(",")) if libs else None
lo = nums[0] if nums else 1
hi = nums[1] if len(nums) > 1 else 1 << 62
rows = []
for n, l in enumerate(open(log, errors="replace"), 1):
    if n < lo or "   from " not in l: continue
    if n > hi: break
    rows.append((l.split("]")[0][1:], [v for v in l.split()[2:] if v.startswith("0x7ff")]))
addrs = sorted({v for _, r in rows for v in r})
sym = {}
for i in range(0, len(addrs), 2000):
    for l in subprocess.run([sys.executable, sympy] + addrs[i:i + 2000], capture_output=True, text=True).stdout.split("\n"):
        p = l.split(None, 2)
        if len(p) == 3: sym[p[0]] = (p[1], re.sub(r" \+ 0x[0-9a-f]+\s*$", "", p[2].strip()))
seen = set()
for tid, r in rows:
    for v in r:
        s = sym.get(v)
        if not s or s in seen or (libs and s[0] not in libs): continue
        seen.add(s)
        print(tid, s[0], s[1][:120])
