#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Usage: fn.py SYMBOL|0xADDR [MAXLINES] [all]   (reads syms.txt, dis.txt, text.bin in the current directory)
import re,bisect,sys
d=open('text.bin','rb').read()
syms={}
base=None
for l in open('syms.txt'):
    p=l.split()
    if p and p[0]=='text': base=int(p[1],16)
    if len(p)==2 and p[0].startswith('0x'): syms[int(p[0],16)]=p[1]
keys=sorted(syms); inv={v:k for k,v in syms.items()}
def name(a):
    i=bisect.bisect_right(keys,a)-1
    if i<0: return hex(a)
    return '%s+%#x'%(syms[keys[i]],a-keys[i]) if a-keys[i] else syms[keys[i]]
arg=sys.argv[1]; start=int(arg,16) if arg.startswith('0x') else inv[arg]
maxn=int(sys.argv[2]) if len(sys.argv)>2 else 200
allins=len(sys.argv)>3
end=keys[bisect.bisect_right(keys,start)]
n=0; go=False
for line in open('dis.txt'):
    m=re.match(r'\s+([0-9a-f]+):\t[^\t]*\t(.*)',line)
    if not m: continue
    a=int(m.group(1),16)
    if a<start: continue
    if a>=end or n>=maxn: break
    t=m.group(2).strip()
    if not t or t.startswith(('push','pop','nop')): continue
    extra=''
    r=re.search(r'# 0x([0-9a-f]+)',t)
    if r:
        x=int(r.group(1),16)
        if t.startswith('lea') and 0<=x-base<len(d):
            s=d[x-base:d.find(b'\0',x-base)]
            if len(s)>3 and all(32<=c<127 for c in s): extra='  "'+s.decode()[:70]+'"'
        t=re.sub(r'\s+# 0x[0-9a-f]+','  # '+hex(x),t)
    r2=re.match(r'(call|jmp)\s+0x([0-9a-f]+)',t)
    if r2:
        tg=int(r2.group(2),16)
        if not (start<=tg<end): extra='  '+name(tg)[:60]
    if allins or r2 or extra or re.match(r'(call|j[a-z]+|cmp|test|ret)',t):
        print('%x: %s%s'%(a-start,t[:70],extra)); n+=1
