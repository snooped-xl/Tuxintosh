#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Gives a Mach-O program an ad hoc signature with entitlements.

    scripts/sign-entitlements.py PROGRAM ENTITLEMENTS.plist

The program is a thin x86_64 Mach-O that the linker signed ad hoc (ld64.lld
-adhoc_codesign). The linker cannot write entitlements, and no signing tool of Apple's
runs on Linux, so this script writes the signature again: a code directory with SHA-256
page hashes, empty requirements, and the entitlements as XML and as DER. The layout is
the one of the embedded signature that Apple documents in its published Security sources
(cs_blobs.h). The entitlements file is an XML property list with true, string, array or dictionary values.
"""
import hashlib, plistlib, struct, sys

PAGE = 4096

def blob(magic, body):
    return struct.pack(">II", magic, 8 + len(body)) + body

def der_len(n):
    return bytes([n]) if n < 128 else bytes([0x81, n]) if n < 256 else bytes([0x82, n >> 8, n & 255])

def der(tag, body):
    return bytes([tag]) + der_len(len(body)) + body

def der_value(value):
    # Apfelkern: nested dictionaries use the same container as the root.
    # The session's console-store permission is a dictionary of string lists.
    if value is True:
        return der(0x01, b"\xff")
    if isinstance(value, str):
        return der(0x0C, value.encode("utf-8"))
    if isinstance(value, list):
        return der(0x30, b"".join(der_value(v) for v in value))
    if isinstance(value, dict):
        return der(0xB0, b"".join(der(0x30, der_value(k) + der_value(value[k])) for k in sorted(value)))
    sys.exit(f"sign-entitlements.py: unsupported value type {type(value).__name__}")

def der_entitlements(ents):
    if not isinstance(ents, dict):
        sys.exit("sign-entitlements.py: expected a dictionary")
    return der(0x70, der(0x02, b"\x01") + der_value(ents))

def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    path, ents_path = sys.argv[1:]
    data = bytearray(open(path, "rb").read())
    xml = open(ents_path, "rb").read()
    ents = plistlib.loads(xml)
    magic, _, _, _, ncmds, _, _, _ = struct.unpack_from("<8I", data, 0)
    if magic != 0xFEEDFACF:
        sys.exit("sign-entitlements.py: not a thin 64-bit Mach-O")
    at, sig, linkedit, text = 32, None, None, None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, at)
        if cmd == 0x1D:
            sig = at
        if cmd == 0x19:
            name = bytes(data[at + 8:at + 24]).rstrip(b"\0")
            if name == b"__LINKEDIT":
                linkedit = at
            if name == b"__TEXT":
                text = at
        at += size
    if sig is None or linkedit is None or text is None:
        sys.exit("sign-entitlements.py: no signature of the linker to replace")
    dataoff, _ = struct.unpack_from("<II", data, sig + 8)
    old = bytes(data[dataoff:])
    # The identifier of the linker's code directory.
    cd = old.find(b"\xfa\xde\x0c\x02")
    ident_off = struct.unpack_from(">I", old, cd + 20)[0]
    ident = old[cd + ident_off:old.index(b"\0", cd + ident_off)] + b"\0"

    reqs = blob(0xFADE0C01, struct.pack(">I", 0))
    ents_blob = blob(0xFADE7171, xml)
    der_blob = blob(0xFADE7172, der_entitlements(ents))
    nspecial, ncode = 7, (dataoff + PAGE - 1) // PAGE
    header = 88
    hash_off = header + len(ident) + nspecial * 32
    cd_len = hash_off + ncode * 32
    total = 12 + 4 * 8 + cd_len + len(reqs) + len(ents_blob) + len(der_blob)
    total = (total + 15) & ~15

    # The load commands name the signature's size, and the hashes cover them: set them first.
    struct.pack_into("<I", data, sig + 12, total)
    lvm, _, lfile, _ = struct.unpack_from("<QQQQ", data, linkedit + 24)
    fsize = dataoff + total - lfile
    struct.pack_into("<Q", data, linkedit + 32, (fsize + PAGE - 1) & ~(PAGE - 1))
    struct.pack_into("<Q", data, linkedit + 48, fsize)
    del data[dataoff:]

    special = [b"\0" * 32] * nspecial
    special[2 - 1] = hashlib.sha256(reqs).digest()
    special[5 - 1] = hashlib.sha256(ents_blob).digest()
    special[7 - 1] = hashlib.sha256(der_blob).digest()
    tfile, tsize = struct.unpack_from("<QQ", data, text + 40)
    body = struct.pack(">IIIIIIIBBBBIIIIQQQQ", 0x20400, 0x2, hash_off, header, nspecial, ncode, dataoff,
                       32, 2, 0, 12, 0, 0, 0, 0, 0, tfile, tsize, 1)
    body += ident + b"".join(reversed(special))
    body += b"".join(hashlib.sha256(bytes(data[i:i + PAGE])).digest() for i in range(0, dataoff, PAGE))
    code_dir = blob(0xFADE0C02, body)
    assert len(code_dir) == cd_len, (len(code_dir), cd_len)

    parts = [(0, code_dir), (2, reqs), (5, ents_blob), (7, der_blob)]
    index, blobs, off = b"", b"", 12 + 8 * len(parts)
    for kind, b in parts:
        index += struct.pack(">II", kind, off)
        blobs += b
        off += len(b)
    sigdata = struct.pack(">III", 0xFADE0CC0, off, len(parts)) + index + blobs
    data += sigdata + b"\0" * (total - len(sigdata))
    open(path, "wb").write(data)

main()
