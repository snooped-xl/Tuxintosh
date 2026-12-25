#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Counts the service lookups that launchd refused, from its log in the root.
# usage: lookups.py [-r ROOT] [PROGRAM]     (ROOT is work/root-intel by default)
# With PROGRAM, the tool prints the services that this program asked for. Without it, the
# tool prints each service with the programs that asked. Empty the log before a boot
# to see one boot only.
import collections, os, re, sys
a = sys.argv[1:]
root = "work/root-intel"
if a[:1] == ["-r"]: root, a = a[1], a[2:]
want = a[0] if a else None
by = collections.defaultdict(collections.Counter)
path = os.path.join(root, "private/var/log/com.apple.xpc.launchd/launchd.log")
for l in open(path, errors="replace"):
    m = re.search(r"failed lookup: name = ([^,]*),.*requestor = ([^,\[]*)", l)
    if m: by[m.group(1)][m.group(2)] += 1
for name, c in sorted(by.items(), key=lambda kv: -sum(kv[1].values())):
    if want:
        if c[want]: print("%6d %s" % (c[want], name))
    else:
        print("%6d %s  <- %s" % (sum(c.values()), name, ", ".join("%s(%d)" % kv for kv in c.most_common(4))))
