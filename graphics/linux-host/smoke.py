#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the actual Linux Vulkan server without a guest or a display."""
import array
import contextlib
import mmap
import os
from pathlib import Path
import re
import secrets
import socket
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parent
RUN = ROOT / 'build' / 'smoke'
REQUEST = struct.Struct('<IIQQIIIIQ16Q')
REPLY = struct.Struct('<iIIIQQQQ16Q')
RECORD = struct.Struct('<IIQQQIIII')
UNSUPPORTED = 0xe00002c7
assert REQUEST.size == REPLY.size == 176 and RECORD.size == 48


def exchange(connection, op, *values, selector=0, outputs=0, capacity=0, data=b'',
             client=0, key=0, result=0):
    request = REQUEST.pack(0x4b4c4749, op, client, key, selector, len(values), outputs,
                           len(data), capacity, *values, *([0] * (16-len(values)))) + data
    assert connection.send(request) == len(request)
    msg, anc, flags, _ = connection.recvmsg(REQUEST.size+65536, socket.CMSG_SPACE(4))
    assert len(msg) >= REPLY.size and not flags & (socket.MSG_TRUNC | socket.MSG_CTRUNC)
    fields = REPLY.unpack_from(msg)
    data = msg[REPLY.size:]
    assert fields[0] & 0xffffffff == result, (op, selector, hex(fields[0] & 0xffffffff))
    assert fields[2] == len(data) and fields[1] <= 16
    fds = array.array('i')
    for origin, kind, rights in anc:
        assert origin == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS
        fds.frombytes(rights)
    assert len(fds) == (op in (2,12) and not result)
    return fields, fields[8:8+fields[1]], data, (fds[0] if fds else None)


def exercise(address, surfaces):
    with contextlib.ExitStack() as stack:
        def dial():
            sock = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET))
            sock.settimeout(12)
            sock.connect(address)
            return sock
        plain = dial()
        _, _, device, _ = exchange(plain, 1)
        magic, wire, size, features, taken, ext, info_size, video_size, _ = RECORD.unpack_from(device)
        assert (magic,wire) == (0x56444749, 3) and size > 4 << 20
        assert 1 << 30 <= size <= 32 << 30 and size % (1 << 20) == 0
        assert (features & taken) == taken
        assert len(device) == RECORD.size + info_size + video_size
        info = device[RECORD.size:RECORD.size+info_size]
        version, name_len = struct.unpack_from('<II', info)
        assert version == 3 and name_len
        names = re.findall(rb'[ -~]{5,}', info)
        print('IGDV v3, region',size >> 20,'MiB, device',names[:2], flush=True)
        # RgfxDeviceInfo v3. Read what the host actually advertises to Metal.
        family_count, = struct.unpack_from('<I', info, 12)
        assert family_count <= 32
        sizes = struct.unpack_from('<19Q', info, 312)
        families = struct.unpack_from('<32q', info, 464)
        enabled = [families[i] for i in range(family_count) if info[976+i]]
        print('Metal families', enabled, 'max buffer', sizes[7], 'argument buffers',
              sizes[9], 'read-write textures', sizes[10], flush=True)
        exchange(plain, 11, 42, 0, 0, result=UNSUPPORTED)
        if surfaces:
            _, ram, _, ram_fd = exchange(plain, 12)
            stack.callback(os.close, ram_fd)
            assert ram[0] == os.fstat(ram_fd).st_size == 128 << 20
        else:
            exchange(plain, 12, result=UNSUPPORTED)
        sock = dial()
        reply, _, _, region_fd = exchange(sock, 2)
        stack.callback(os.close, region_fd)
        assert os.fstat(region_fd).st_size >= size
        attached = dial()
        exchange(attached, 3, client=reply[4], key=reply[5])
        _, words, _, _ = exchange(attached, 4, selector=3, outputs=3)
        assert words[2] == 1
        _, _, returned, _ = exchange(sock, 4, selector=0x10b, capacity=info_size)
        assert info == returned
        _, ctx, _, _ = exchange(sock, 4, selector=0x100, outputs=6)
        assert ctx[0] and ctx[1] == ctx[0] << 40 and ctx[4] == size and ctx[5] > 0
        print('Features, device info, attached client and x86 context OK', flush=True)
        # 64x64 BGRA8Unorm, 2D, shader-read + render target, private storage.
        texture = struct.pack('<IIQQ12I', 536, 72, 0, ctx[1]+7, 80, 2, 64, 64, 1, 1, 1, 1, 5, 32, 0, 0)
        _, _, answer, _ = exchange(sock, 4, selector=0x105, outputs=1, capacity=40, data=texture)
        kind, length, seqno, status, _, num_bytes, align = struct.unpack('<IIQIIQQ', answer)
        assert (kind,length,status) == (1027,40,0) and num_bytes >= 16384 and align > 0
        print('GPU texture query:', num_bytes,'bytes, alignment',align,flush=True)
        alloc, (offset,), _, _ = exchange(sock, 4, 65537, 4096, selector=0x101, outputs=1)
        assert alloc[6] == offset and offset % 4096 == 0 and alloc[7] == 69632
        with mmap.mmap(region_fd, alloc[7], offset=offset) as region:
            assert region[:64] == bytes(64)
            qid, bid, cbid = ctx[1]+8, ctx[1]+9, ctx[1]+10
            # A real GPU blit into a second region block. Check the returned bytes
            # independently of the driver's status or advertised feature bits.
            # High-end grants exercise the full 64-bit path on larger devices.
            grant, (dest,), _, _ = exchange(sock, 4, 1 << 20, 65536, selector=0x101, outputs=1)
            assert grant[6] == dest and grant[7] == 1 << 20 and dest + grant[7] <= size
            if size >= 5 << 30:
                assert dest >= 1 << 32
            backing = stack.enter_context(mmap.mmap(region_fd, 65536, offset=dest))
            backing[:4096] = bytes(4096)
            buffer = struct.pack('<IIQQQQQII', 517, 56, 0, bid, 0, dest, 65536, 0, 0)
            exchange(sock, 4, selector=0x105, outputs=1, data=buffer)
            struct.pack_into('<I', region, 32768+192, 1)  # completion interrupt armed

            _, (status,), _, _ = exchange(sock, 4, qid, offset, offset+32768, 16384, 16384, 0,
                                           selector=0x103, outputs=1)
            assert status == 0, status
            ops = (struct.pack('<HHI', 3, 0, 8) +
                   struct.pack('<HHIQQQB7x', 12297, 0, 40, bid, 0, 4096, 0xa6) +
                   struct.pack('<HHI', 4, 0, 8))
            cb = struct.pack('<IIQQQQ', 768, 40+len(ops), 1, qid, cbid, len(ops)) + ops
            region[256:256+len(cb)] = cb
            struct.pack_into('<Q', region, 0, len(cb))  # publish after writing the message
            exchange(sock, 4, offset & 0xffffffff, selector=0)
            deadline = time.monotonic() + 8
            consumed = 0
            while True:
                while struct.unpack_from('<Q', region, 32768)[0] <= consumed:
                    assert time.monotonic() < deadline, 'no GPU command completion'
                    time.sleep(.001)
                start = 32768+256+consumed
                event, length = struct.unpack_from('<II', region, start)
                assert event in (1024,1029,1030) and length in (24,48), (event, length)
                consumed += length
                if event == 1024:
                    completion = struct.unpack_from('<IIQQQQII', region, start)
                    assert completion[:4] == (1024, 48, 1, cbid) and completion[-2:] == (0,0), completion
                    break
            struct.pack_into('<Q', region, 32768+64, consumed)
            assert backing[:4096] == bytes([0xa6])*4096, 'GPU readback mismatch'
            print('4 KiB GPU blit verified byte-for-byte, GPU time',
                  completion[5]-completion[4], 'ns', flush=True)
            # A bad trailing length must not submit any part. Exercise both
            # a single run and removal of a tracked queue between two runs.
            bids = [ctx[1]+n for n in range(11, 15)]
            creates = b''.join(struct.pack('<IIQQQQII', 516, 48, 0, obj, 0, 4096, 32, 0)
                               for obj in bids)
            exchange(sock, 4, selector=5, outputs=1, data=creates[:-1], result=0xe00002c2)
            _, count, _, _ = exchange(sock, 4, selector=5, outputs=1, data=creates)
            assert count == (len(bids),)
            ids = [bid, *bids[:2], qid, *bids[2:]]
            destroys = b''.join(struct.pack('<IIQQ', 513, 24, 0, obj) for obj in ids)
            _, count, _, _ = exchange(sock, 4, selector=5, outputs=1, data=destroys)
            assert count == (len(ids),)
            print('Rejected malformed batch, submitted buffers and destroyed tracked queue OK', flush=True)
            backing.close()
            exchange(sock, 4, dest, selector=0x102)
        exchange(sock, 4, offset, selector=0x102)
        print('Shared region, 4 KiB grants and GPU queue create/destroy OK', flush=True)
        if surfaces:
            with mmap.mmap(ram_fd, 16384, offset=4096) as pixels:
                pixels[:4] = b'RGFX'
                block, values, _, _ = exchange(sock, 4, 0x1000, 16384, 4096, 1, 42, 1, 4096, 16384,
                                                selector=0x109, outputs=5)
                assert values[0] == block[6] and block[7] == 4096 and values[4] == 1
                exchange(plain, 13, 42, 1)
                exchange(sock, 4, values[0], selector=8)
                exchange(plain, 14, 42)
                assert pixels[:4] == b'RGFX'
            print('Cached IOSurface map, lock, release and pages OK', flush=True)


def main():
    surfaces = '--no-surfaces' not in sys.argv
    os.umask(0o077)
    RUN.mkdir(parents=True, exist_ok=True)
    address = 'rgfx-smoke-' + secrets.token_hex(12)
    logfile = RUN / ('surface.log' if surfaces else 'copy.log')
    env = os.environ.copy()
    env.update(HOME=str(RUN), XDG_CACHE_HOME=str(RUN/'cache'), TMPDIR=str(RUN),
               REIMS_VGPU_LOG='info', __GL_SHADER_DISK_CACHE_PATH=str(RUN))
    with logfile.open('w') as log:
        process = subprocess.Popen([ROOT/'bin/gpu-host', '-v', '--surface-ram',
                                    '128' if surfaces else '0', '@'+address],
                                   stdout=log, stderr=log, cwd=RUN, env=env)
        try:
            deadline = time.monotonic() + 50
            while 'listening on @'+address not in logfile.read_text(errors='replace'):
                if process.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError('GPU host failed to reach ready state')
                time.sleep(.05)
            exercise('\0' + address, surfaces)
            time.sleep(.15)  # allow the host to process client disconnects before quiescing
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=6)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
            log.flush()
            print('Host log:', logfile, flush=True)
        assert process.returncode == 0
        log_text = logfile.read_text(errors='replace')
        assert 'gpu-host: quiesce returned,' in log_text
        assert not re.search(r'WARN .*exit_gate|ERROR ', log_text), 'check Reims diagnostic log'
        print('GPU host quiesced and exited OK', flush=True)


if __name__ == '__main__':
    main()
