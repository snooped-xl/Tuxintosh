#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Mirror Mac master output gain onto registered Linux playback streams only."""
import argparse
import contextlib
import json
import math
import os
from pathlib import Path
import re
import select
import signal
import stat
import subprocess
import time


def birth(pid):
    # Fingerprint the manager's launch PID. A wrapper can exit very early,
    # leaving the per-session marker as the only reliable match.
    try:
        return int(Path('/proc', str(pid), 'stat').read_bytes().rsplit(b')', 1)[1].split()[19])
    except (OSError, ValueError, IndexError):
        return 0


def read_sound(box):
    fd = os.open('sound.json', os.O_RDONLY | os.O_NONBLOCK | os.O_CLOEXEC | os.O_NOFOLLOW,
                 dir_fd=box)
    try:
        s = os.fstat(fd)
        if (not stat.S_ISREG(s.st_mode) or s.st_nlink != 1 or s.st_uid != os.getuid()
                or not 1 <= s.st_size <= 512):
            raise ValueError('invalid sound control')
        data = json.loads(os.read(fd, 513))
    finally:
        os.close(fd)
    if (not isinstance(data, dict) or data.get('v') != 1 or type(data.get('mute')) is not bool
            or type(data.get('volume')) not in (float, int) or not 0 <= data['volume'] <= 1):
        raise ValueError('unexpected sound control')
    # Identical to the Mac audio HAL. Leave channel volume and mute alone.
    return 0.0 if data['mute'] else float(data['volume']) ** 2


class Worker:
    def __init__(self):
        self.active = {}
        self.pending = bytearray()
        self.proc = None
        self.retry = 0
        self.target = 1.0

    def close(self):
        p, self.proc = self.proc, None
        self.pending.clear()
        if p is not None:
            with contextlib.suppress(OSError):
                p.stdin.close()
            try:
                p.wait(timeout=.9)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()

    def send(self, line):
        if self.proc is None:
            return
        # A full session replay can exceed a nonblocking pipe's capacity.
        # Keep command order, including revocations. Rebuild from active
        # registrations if a stuck helper exhausts this bounded queue.
        if len(self.pending) > 256 * 1024:
            self.close()
            return
        self.pending.extend((line + '\n').encode('ascii'))
        self.flush()

    def flush(self):
        if self.proc is None or not self.pending:
            return
        try:
            count = self.proc.stdin.write(self.pending)
            if count:
                del self.pending[:count]
        except BlockingIOError:
            pass
        except OSError:
            self.close()

    def sync(self, target):
        if self.proc is not None and self.proc.poll() is not None:
            self.close()
            self.retry = time.monotonic() + 1
        self.flush()
        if target != self.target:
            self.target = target
            self.send('G %.9g' % target)
        if not self.active:
            self.close()
            return
        if self.proc is None and time.monotonic() >= self.retry:
            try:
                self.proc = subprocess.Popen([Path(__file__).with_name('volume-pw')],
                    stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                    close_fds=True, bufsize=0)
                os.set_blocking(self.proc.stdin.fileno(), False)
            except OSError:
                self.close()
                self.retry = time.monotonic() + 2
                return
            self.send('G %.9g' % self.target)
            for command in self.active.values():
                self.send(command)

    def update(self, raw):
        try:
            record = json.loads(raw)
        except (ValueError, RecursionError):
            return
        if not isinstance(record, dict):
            return
        ops = [op for op in ('add', 'remove', 'route') if op in record]
        if len(ops) != 1:
            return
        op = ops[0]
        key = record[op]
        if not isinstance(key, str) or not re.fullmatch('[a-f0-9]{1,96}', key):
            return
        if op == 'remove':
            if self.active.pop(key, None):
                self.send('R ' + key)
            return
        if op == 'route':
            if key not in self.active:
                return
            # Preserve the original birth stamp even if the wrapper has
            # already exited and its numeric PID now belongs to another app.
            base = self.active[key].split(' ', 4)[:4]
            command = ' '.join(base)
        else:
            pid = record.get('pid')
            if (len(self.active) >= 512 and key not in self.active) or not (
                    type(pid) is int and 1 < pid < 2**31):
                return
            command = 'A %s %d %d' % (key, pid, birth(pid))
        sink = record.get('sink')
        if isinstance(sink, str) and re.fullmatch(r'tux[.]playback[.][a-f0-9]{32}', sink):
            command += ' ' + sink
        if self.active.get(key) != command:
            self.active[key] = command
            self.send(command)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--box', required=True, type=Path)
    opts = parser.parse_args()
    if not opts.box.is_absolute() or opts.box.resolve() != opts.box:
        return 64
    box = os.open(opts.box, os.O_DIRECTORY | os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    worker = Worker()
    try:
        info = os.fstat(box)
        if info.st_uid != os.getuid() or (info.st_mode & 0o077):
            return 65
        partial = b''
        last = None
        gain = 1.0
        while True:
            # No PCM ever goes through this process. Read control bytes only
            # on replacement while Linux applications are active.
            if worker.active:
                try:
                    s = os.stat('sound.json', dir_fd=box, follow_symlinks=False)
                    changed = s.st_ino, s.st_mtime_ns, s.st_ctime_ns
                    if last != changed:
                        gain = read_sound(box)
                        last = changed
                except (ValueError, OSError, RecursionError):
                    pass
            worker.sync(gain)
            if not select.select([0], [], [], .06 if worker.active else None)[0]:
                continue
            data = os.read(0, 8192)
            if not data:
                return 0
            parts = (partial + data).split(b'\n')
            partial = parts.pop()
            if len(partial) > 2048:
                return 65
            for row in parts:
                if 0 < len(row) <= 2048:
                    worker.update(row)
    finally:
        worker.close()
        os.close(box)


if __name__ == '__main__':
    def stop(*_):
        raise SystemExit(0)
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    raise SystemExit(main())
