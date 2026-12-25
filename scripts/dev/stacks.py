#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Usage: stacks.py BOOTLOG SYM.PY NAME   Prints the named stacks of program NAME from the last kill -30 dump in the log.
import re,sys,subprocess
log,sympy,prog=sys.argv[1:4]
out=[];cur=None
for l in open(log,'rb'):
    l=l.decode('latin1').rstrip()
    m=re.match(r'ikernel: thread (\d+) \((.*?) pid \d+\): (.*?) pc (0x[0-9a-f]+)',l)
    if m:
        cur=None
        if m.group(2).endswith('/'+prog): cur=[m.group(1),[m.group(4)]]; out.append(cur)
        continue
    m=re.match(r'  frame\s+\d+ (0x[0-9a-f]+)',l)
    if m and cur: cur[1].append(m.group(1))
addrs=sorted({a for t in out for a in t[1] if a.startswith('0x7ff')})
sym={}
if addrs:
    for l in subprocess.run([sys.executable,sympy]+addrs,capture_output=True,text=True).stdout.split('\n'):
        p=l.split(None,1)
        if len(p)==2: sym[p[0]]=re.sub(r' \+ 0x[0-9a-f]+','',re.sub(r'\s+',' ',p[1].strip()).split(' ',1)[-1])
seen={}
for t in out:
    k=' < '.join(sym.get(a,a)[:56] for a in t[1][:int(sys.argv[4]) if len(sys.argv)>4 else 14])
    seen[k]=seen.get(k,0)+1
for k,v in seen.items(): print(v,k,'\n')
