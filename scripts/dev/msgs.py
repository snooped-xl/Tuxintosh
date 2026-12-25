#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Prints what a traced program wrote to its error stream, one message per line.
# usage: msgs.py BOOTLOG [PROGRAM] [FROMLINE] [WIDTH]
# The boot needs --log trap --only PROGRAM (and --guest-env OS_ACTIVITY_DT_MODE=1 for os_log).
# A line that starts with "*" is from a log line after FROMLINE (wc -l before an action).
# Without PROGRAM, or with "-", the tool prints the messages of all traced programs.
import re, sys
log = sys.argv[1]
prog = sys.argv[2] if len(sys.argv) > 2 and sys.argv[2] != "-" else None
mark = int(sys.argv[3]) if len(sys.argv) > 3 else 1 << 62
width = int(sys.argv[4]) if len(sys.argv) > 4 else 300
head = re.compile(r"\d{4}-\d\d-\d\d \d\d:\d\d:(\d\d\.\d+)[-+]\d{4} (.*)")
out, cur = [], None
for n, l in enumerate(open(log, errors="replace"), 1):
    m = re.match(r"  writev? fd 2: (.*)", l)
    if not m: continue
    t = m.group(1)
    h = head.match(t)
    if h:   # os_log: a head, the text, and "." for the line end
        cur = [n, h.group(2)]; out.append(cur)
    elif cur and t != "." and len(t) > 1 and not t.endswith("."):
        cur[1] += t
    elif cur and t == ".":
        cur = None
    elif cur:
        cur[1] += t
    elif len(t) > 1:   # a plain write (dprintf)
        out.append([n, t])
for n, t in out:
    if prog and not (t.startswith(prog + "[") or t.startswith(prog + ":")): continue
    print(("* " if n > mark else "  ") + "%d %s" % (n, t[:width]))
