#!/usr/bin/env python3
"""Read an official upstream embedded bundle without loading the enclosing driver."""
import hashlib
from pathlib import Path
import struct
import plistlib
import json
from urllib.request import urlopen

REV = "35ae0d81e4ed4563c852cbee201f7913cca32817"
REPO = "steelbrain/reims-vgpu"
SRC = "guest/prebuilt/RgfxGate.kext/Contents/MacOS/RgfxGate"
SOURCE = f"https://raw.githubusercontent.com/{REPO}/{REV}/{SRC}"
GIT_BLOB = "06aa08887980fe283f1e9c7280e8694073dffc6c"
EXPECTED = "8fbc687b2b50280ea52d2c75a12712f0a25d57ffdd5a90d3310a4b8bed88ec12"
BASE = Path(__file__).resolve().parent
TARGET = BASE / "reims-graphics.bundle"
INFO = "Contents/Info.plist"
EXEC = "Contents/MacOS/reims-graphics"
MARK = "Contents/Resources/wire-version-3"
CODE = "Contents/_CodeSignature/CodeResources"
checkout = BASE.parent / 'src' / 'reims-vgpu' / SRC
if checkout.is_file():
    data = checkout.read_bytes()
else:
    with urlopen(SOURCE, timeout=30) as stream:
        data = stream.read(2500000)
assert hashlib.sha256(data).hexdigest() == EXPECTED
assert hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest()==GIT_BLOB

def unpack(fmt, data, off=0):
    return struct.unpack_from(fmt,data,off)

def cstr(d, p):
    return d[p:d.index(b'\x00',p)].decode('utf-8')

def commands(mach,filetype):
    magic, cpu, subtype, kind, count, size, flags, _ = unpack('<8I',mach)
    assert (magic,cpu,subtype,kind)==(0xfeedfacf,0x01000007,3,filetype)
    off = 32
    for _ in range(count):
        cmd, length = unpack('<II',mach,off)
        assert 8 <= length <= len(mach)-off
        yield cmd, mach[off:off+length]
        off += length
    assert off==32+size

symbols = {}
for cmd, raw in commands(data,11):
    if cmd==25:
        _,vm,vs,po,ps,*_=unpack('<16s4Q4I',raw,8)
        assert vm==po
    if cmd==2:
        so,n,st,ss=unpack('<4I',raw,8)
        for ix in range(n):
            name,ty,sc,de,va=unpack('<IBBHQ',data,so+16*ix)
            t=cstr(data,st+name)
            if t.startswith('__ZN12rgfx_payloadL'): symbols[t]=va

def get(sym):
    return symbols['__ZN12rgfx_payloadL'+str(len(sym))+sym+'E']
files = {}
for idx,path in enumerate([INFO, EXEC, MARK, CODE]):
    # guest/rgfxgate/tools/pack-payload.py emits sorted PayloadFile records.
    name,base,size,executable,marker = unpack('<QQIBBxx',data,get('kFiles') + idx*24)
    assert cstr(data,name)==path and get('f'+str(idx))==base
    assert (executable,marker)==(path==EXEC,path==MARK)
    assert base+size<=len(data)
    files[path] = data[base:base+size]

info=plistlib.loads(files[INFO])
assert info['CFBundleExecutable']=='reims-graphics'
assert info['CFBundlePackageType']=='BNDL'
assert info['NSPrincipalClass']=='RgfxMetalDevice'
assert info['LSMinimumSystemVersion']=='26.0'
m=files[EXEC]
deps=[]
for cmd, raw in commands(m,8):
    if cmd in [0xc,0x80000018,0x8000001f,0x80000023]:
        deps.append(cstr(raw, unpack('<I',raw,8)[0]))
    elif cmd==0x1d:
        pos,size=unpack('<II',raw,8)
        sig=m[pos:pos+size]
        assert len(sig)==size
    elif cmd==0x32:
        platform,deploy,sdk,_=unpack('<4I',raw,8)
        assert platform==1
        def version(v):return f'{v>>16}.{(v>>8)&255}.{v&255}'
    elif cmd==0x1b:
        uuid=raw[8:24].hex()
assert b'RgfxMetalDevice\x00' in m
magic,size,n=unpack('>III',sig)
assert magic==0xfade0cc0 and size<=len(sig)
blobs={}
for k in range(n):
    tag,start=unpack('>II',sig,12+8*k)
    typ,length=unpack('>II',sig,start)
    blobs[tag]=sig[start:start+length]
cd=blobs[0]
magic,size,ver,flags,hoff,ident,nss,ncs,limit,hs,ht,pl,lp=unpack('>9I4B',cd)
assert magic==0xfade0c02 and ht==2 and hs==32
cdhash=hashlib.sha256(cd).digest()[:20]
assert cdhash==data[get('kExecCDHash'):get('kExecCDHash')+20]
assert ncs==(limit+(1<<lp)-1)>>lp and limit==pos
for idx in range(ncs):
    begin,end=idx<<lp,min((idx+1)<<lp,limit)
    assert hashlib.sha256(m[begin:end]).digest()==cd[hoff+hs*idx:hoff+hs*(idx+1)]
for idx,path in ((1,INFO),(3,CODE)):
    assert idx <= nss
    assert hashlib.sha256(files[path]).digest()==cd[hoff-hs*idx:hoff-hs*(idx-1)]
resources=plistlib.loads(files[CODE])
r=resources['files2']['Resources/wire-version-3']
assert hashlib.sha256(files[MARK]).digest()==r['hash2']
report={
    'source':SOURCE, 'git_blob':GIT_BLOB,'source_sha256':EXPECTED,
    'files':{p:{'bytes':len(d),'sha256':hashlib.sha256(d).hexdigest()} for p,d in files.items()},
    'bundle_id':info['CFBundleIdentifier'],'architecture':'x86_64','type':'MH_BUNDLE',
    'macos_deployment_target':version(deploy),'plist_minimum_system':info['LSMinimumSystemVersion'],
    'principal_class':info['NSPrincipalClass'],'macos_sdk':version(sdk),'uuid':uuid,
    'wire_marker':MARK,'wire_version':3,
    'dependencies':deps,'code_directory_hash':cdhash.hex(),'verified_sha256_code_pages':ncs,
    'verified_sealed_files':[INFO,CODE,MARK],
    'signature_flags':hex(flags),'checked':'Original bytes, Mach-O metadata and embedded integrity hashes only. No driver or guest code executed.'
}
assert TARGET.parent==BASE
for p,d in files.items():
    out=TARGET/p
    out.parent.mkdir(parents=True,exist_ok=True)
    if not out.exists():
        out.write_bytes(d)
        out.chmod(0o755 if p==EXEC else 0o644)
    assert out.read_bytes()==d
summary=json.dumps(report,indent=2)
(BASE/'verification.json').write_text(summary+'\n')
print(summary)
