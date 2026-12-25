#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify the staged Finder bundle and CLI without executing either guest binary."""
import hashlib
import os
import plistlib
from pathlib import Path
import struct

root = Path(__file__).resolve().parent
contents = root / 'Apfelkern Disk Image Opener.app/Contents'
plist = (contents / 'Info.plist').read_bytes()
assert plist == (root / 'Info.plist').read_bytes()
p = plistlib.loads(plist)
assert p['CFBundlePackageType'] == 'APPL' and p['LSUIElement'] is True
assert p['CFBundleIdentifier'] == 'org.apfelkern.diskimageopener'
doc, = p['CFBundleDocumentTypes']
assert doc['CFBundleTypeRole'] == 'Viewer'
assert doc['CFBundleTypeExtensions'] == ['dmg']
assert doc['LSItemContentTypes'] == ['com.apple.disk-image-udif']
assert 'CFBundleURLTypes' not in p
exe = contents / 'MacOS' / p['CFBundleExecutable']


def verify(exe, title, expected, markers):
    assert exe.is_file() and not exe.is_symlink() and os.access(exe, os.X_OK)
    data = exe.read_bytes()
    magic, arch, _, kind, ncmds, cmdsize, _, _ = struct.unpack_from('<8I', data)
    assert (magic, arch, kind) == (0xfeedfacf, 0x01000007, 2)
    off = 32
    deps = set()
    signature = None
    for _ in range(ncmds):
        cmd, length = struct.unpack_from('<II', data, off)
        assert 8 <= length and off + length <= cmdsize + 32
        if cmd == 0xc:  # LC_LOAD_DYLIB
            index, = struct.unpack_from('<I', data, off + 8)
            deps.add(data[off + index : off + length].split(b'\0',1)[0].decode())
        elif cmd == 0x1d:  # LC_CODE_SIGNATURE
            signature = struct.unpack_from('<II', data, off + 8)
        assert cmd != 0x8000001c, 'Unexpected embedded rpath'
        off += length
    assert off == 32 + cmdsize
    assert expected == deps, expected ^ deps
    for marker in [b'/Library/Application Support/Apfelkern/DiskImages', b'.request', b'.reply',
                   b'/Volumes/', b'/dev/disk', *markers]:
        assert marker in data, marker
    assert signature is not None
    # Check LLD's ad-hoc CodeDirectory against the actual executable pages.
    sigstart, sigsize = signature
    sig = data[sigstart:sigstart+sigsize]
    magic, length, count = struct.unpack_from('>III', sig)
    assert magic == 0xfade0cc0 and length <= len(sig) and count > 0
    blobs = dict(struct.unpack_from('>II', sig, 12 + 8 * i) for i in range(count))
    cd = sig[blobs[0]:]
    magic, size, _, flags, slots, _, _, pages, end = struct.unpack_from('>9I', cd)
    assert magic == 0xfade0c02 and flags & 2 and end == sigstart
    hashlen, algorithm, _, exponent = struct.unpack_from('4B', cd, 36)
    assert hashlen == 32 and algorithm == 2
    page = 1 << exponent
    assert pages == (end + page - 1) // page and slots + pages * hashlen <= size <= len(cd)
    for i in range(pages):
        raw = data[i * page : min((i + 1) * page, end)]
        assert hashlib.sha256(raw).digest() == cd[slots + i*hashlen : slots + (i+1)*hashlen]
    print(f'PASS {title}, x86_64, {len(deps)} system libraries, {pages} verified code pages')
    print(exe)


expected = {f'/System/Library/Frameworks/{fw}.framework/Versions/{v}/{fw}'
            for fw, v in [('AppKit','C'), ('Foundation','C'), ('CoreServices','A'),
                          ('CoreFoundation','A'), ('UniformTypeIdentifiers','A')]}
expected.update(['/usr/lib/libSystem.B.dylib', '/usr/lib/libobjc.A.dylib'])
verify(exe, 'viewer-only UDIF bundle', expected, [
    b'application:openFiles:', b'--register', b'--restore', b'--status',
    b'VIEW\n', b'_statfs', doc['LSItemContentTypes'][0].encode()
])
verify(root / 'build/apfelkern-disk', 'read-only disk image client', {
    '/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation',
    '/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation',
    '/usr/lib/libSystem.B.dylib', '/usr/lib/libobjc.A.dylib'
}, [
    b'APF-ATTACH\n', b'APF-DETACH\n', b'APF-INFO', b'system-entities', b'image-path',
    b'-readonly', b'-noverify', b'-noautoopen', b'-nobrowse', b'-mountpoint',
    b'-force', b'-quiet', b'-plist', b'unmount', b'eject'
])
