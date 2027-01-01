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
import secrets
import select
import shutil
import signal
import stat
import struct
import subprocess
import threading
import time


def birth(pid):
    # Fingerprint the manager's launch PID. A wrapper can exit very early,
    # leaving the per-session marker as the only reliable match.
    try:
        return int(Path('/proc', str(pid), 'stat').read_bytes().rsplit(b')', 1)[1].split()[19])
    except (OSError, ValueError, IndexError):
        return 0


def read_sound_state(box):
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
    return float(data['volume']), bool(data['mute'])


def read_sound(box):
    vol, mute = read_sound_state(box)
    # Identical to the Mac audio HAL. Leave channel volume and mute alone.
    return 0.0 if mute else vol ** 2


def host_mixer_sync_enabled():
    flag = os.environ.get('TUX_HOST_MIXER_SYNC')
    if flag == '1':
        return True
    if flag == '0':
        return False
    return (os.environ.get('TUX_PRIVATE_BUS') == '1'
            and os.environ.get('XDG_SESSION_DESKTOP') == 'Tuxintosh')


def _hal_support_dir(box_path):
    """Return <guest-root>/Library/Application Support/Apfelkern for coreaudiod."""
    parts = box_path.parts
    for idx in range(len(parts) - 1, 0, -1):
        if parts[idx] == 'Users':
            cand = Path(*parts[:idx]) / 'Library/Application Support/Apfelkern'
            if cand.is_dir() and not cand.is_symlink():
                return cand
    return None


def _write_guest_file(box, name, payload, mode=0o600, owner=(501, 20)):
    temp = '.vol-stage-' + secrets.token_hex(8)
    try:
        fd = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC,
                     mode, dir_fd=box)
        try:
            with contextlib.suppress(OSError):
                os.fchmod(fd, mode)
            if owner is not None:
                with contextlib.suppress(OSError):
                    os.setxattr(fd, 'user.idroid.owner', struct.pack('<II', owner[0], owner[1]))
            os.write(fd, payload)
        finally:
            os.close(fd)
        os.replace(temp, name, src_dir_fd=box, dst_dir_fd=box)
        return True
    except OSError:
        with contextlib.suppress(OSError):
            os.unlink(temp, dir_fd=box)
        return False


def read_host_sink(wpctl):
    try:
        out = subprocess.check_output(
            [wpctl, 'get-volume', '@DEFAULT_AUDIO_SINK@'],
            stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL, text=True, timeout=1.5,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    m = re.search(r'Volume:\s*([0-9]+(?:\.[0-9]+)?)', out)
    if not m:
        return None
    vol = max(0.0, min(1.0, float(m.group(1))))
    return vol, '[MUTED]' in out


def _device_state_path():
    base = Path(os.environ.get('XDG_STATE_HOME') or Path.home() / '.local/state')
    if not base.is_absolute():
        base = Path.home() / '.local/state'
    return base / 'tuxintosh-session' / 'device-state.json'


def _persist_speaker_state(vol, mute):
    """Persist speaker volume/mute into tuxintosh-session device-state.json."""
    path = _device_state_path()
    try:
        state = {}
        if path.is_file() and not path.is_symlink():
            raw = json.loads(path.read_text(encoding='utf-8'))
            if isinstance(raw, dict):
                for key in ('mic_muted', 'speaker_muted', 'touchpad_disabled'):
                    if isinstance(raw.get(key), bool):
                        state[key] = raw[key]
                old_vol = raw.get('speaker_volume')
                if type(old_vol) in (int, float) and math.isfinite(old_vol) and 0.0 <= float(old_vol) <= 1.0:
                    state['speaker_volume'] = round(float(old_vol), 4)
        new_vol = round(max(0.0, min(1.0, float(vol))), 4)
        new_mute = bool(mute)
        if state.get('speaker_volume') == new_vol and state.get('speaker_muted') == new_mute:
            return
        state['speaker_volume'] = new_vol
        state['speaker_muted'] = new_mute
        path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        tmp = path.parent / ('.device-state-' + secrets.token_hex(6))
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
        try:
            with os.fdopen(fd, 'w', encoding='utf-8') as handle:
                json.dump(state, handle, indent=2, sort_keys=True)
                handle.write('\n')
                handle.flush()
                os.fchmod(handle.fileno(), 0o600)
            os.replace(tmp, path)
        finally:
            with contextlib.suppress(OSError):
                tmp.unlink()
    except (OSError, ValueError):
        pass


def apply_host_sink(wpctl, vol, mute):
    vol = max(0.0, min(1.0, float(vol)))
    try:
        subprocess.run(
            [wpctl, 'set-volume', '-l', '1.0', '@DEFAULT_AUDIO_SINK@', f'{vol:.4f}'],
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            timeout=1.5, check=False,
        )
        subprocess.run(
            [wpctl, 'set-mute', '@DEFAULT_AUDIO_SINK@', '1' if mute else '0'],
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            timeout=1.5, check=False,
        )
        return True
    except (OSError, subprocess.SubprocessError):
        return False


def start_sink_watcher(pactl, wake_w, stop_event):
    def loop():
        while not stop_event.is_set():
            proc = None
            try:
                proc = subprocess.Popen(
                    [pactl, 'subscribe'],
                    stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                    text=True, bufsize=1,
                )
                assert proc.stdout is not None
                for line in proc.stdout:
                    if stop_event.is_set():
                        break
                    if ' on sink ' in line or ' on server ' in line:
                        with contextlib.suppress(OSError):
                            os.write(wake_w, b'1')
            except (OSError, subprocess.SubprocessError):
                pass
            finally:
                if proc is not None:
                    with contextlib.suppress(OSError, subprocess.SubprocessError):
                        proc.terminate()
                        proc.wait(timeout=1)
            if not stop_event.is_set():
                stop_event.wait(2.0)
    t = threading.Thread(target=loop, daemon=True)
    t.start()
    return t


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
    hal_dir_path = _hal_support_dir(opts.box)
    hal_dir = -1
    if hal_dir_path is not None:
        with contextlib.suppress(OSError):
            hal_dir = os.open(hal_dir_path, os.O_DIRECTORY | os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    worker = Worker()
    wpctl = shutil.which('wpctl')
    pactl = shutil.which('pactl')
    host_sync = host_mixer_sync_enabled() and bool(wpctl)
    wake_r = wake_w = -1
    stop_event = threading.Event()
    try:
        info = os.fstat(box)
        if info.st_uid != os.getuid() or (info.st_mode & 0o077):
            return 65
        partial = b''
        last = None
        gain = 1.0
        host_state = None
        if host_sync:
            _write_guest_file(box, 'host-mixer', b'1\n')
            if hal_dir >= 0:
                _write_guest_file(hal_dir, 'host-mixer', b'1\n', mode=0o644, owner=(0, 0))
            # Snapshot existing sound.json stat so initial boot syncs host -> guest
            # instead of overwriting PipeWire with CoreAudio's default 0.75.
            with contextlib.suppress(OSError):
                s = os.stat('sound.json', dir_fd=box, follow_symlinks=False)
                last = (s.st_ino, s.st_mtime_ns, s.st_ctime_ns)
            cur = read_host_sink(wpctl)
            if cur is not None:
                host_state = cur
                payload = (f'{{"v":1,"volume":{cur[0]:.6f},"mute":'
                           f'{"true" if cur[1] else "false"}}}\n').encode('ascii')
                _write_guest_file(box, 'host-sound.json', payload)
            if pactl:
                wake_r, wake_w = os.pipe2(os.O_NONBLOCK | os.O_CLOEXEC)
                start_sink_watcher(pactl, wake_w, stop_event)
        while True:
            if host_sync:
                # 1. Host PipeWire sink -> macOS CoreAudio (hotkeys, output switch, tray)
                cur = read_host_sink(wpctl)
                if cur is not None and (host_state is None
                                        or abs(cur[0] - host_state[0]) > 0.004
                                        or cur[1] != host_state[1]):
                    had_state = host_state is not None
                    host_state = cur
                    payload = (f'{{"v":1,"volume":{cur[0]:.6f},"mute":'
                               f'{"true" if cur[1] else "false"}}}\n').encode('ascii')
                    _write_guest_file(box, 'host-sound.json', payload)
                    if had_state:
                        _persist_speaker_state(cur[0], cur[1])
                # 2. macOS Control Center Sound slider -> Host PipeWire sink
                try:
                    s = os.stat('sound.json', dir_fd=box, follow_symlinks=False)
                    changed = s.st_ino, s.st_mtime_ns, s.st_ctime_ns
                    if last != changed:
                        gvol, gmute = read_sound_state(box)
                        was_unseeded = last is None
                        last = changed
                        if was_unseeded:
                            # First sound.json after boot reflects CoreAudio's default before
                            # host-sound.json settles. Never overwrite PipeWire from it; push
                            # the host volume back into the guest instead.
                            if host_state is not None and (
                                    abs(gvol - host_state[0]) > 0.006 or gmute != host_state[1]):
                                payload = (f'{{"v":1,"volume":{host_state[0]:.6f},"mute":'
                                           f'{"true" if host_state[1] else "false"}}}\n').encode('ascii')
                                _write_guest_file(box, 'host-sound.json', payload)
                        elif (host_state is None
                                or abs(gvol - host_state[0]) > 0.006
                                or gmute != host_state[1]):
                            host_state = (gvol, gmute)
                            apply_host_sink(wpctl, gvol, gmute)
                            _persist_speaker_state(gvol, gmute)
                except (ValueError, OSError, RecursionError):
                    pass
                gain = 1.0
            elif worker.active:
                # No PCM ever goes through this process. Read control bytes only
                # on replacement while Linux applications are active.
                try:
                    s = os.stat('sound.json', dir_fd=box, follow_symlinks=False)
                    changed = s.st_ino, s.st_mtime_ns, s.st_ctime_ns
                    if last != changed:
                        gain = read_sound(box)
                        last = changed
                except (ValueError, OSError, RecursionError):
                    pass
            worker.sync(gain)
            wait_fds = [0] + ([wake_r] if wake_r >= 0 else [])
            timeout = .06 if worker.active else (.15 if host_sync else None)
            ready = select.select(wait_fds, [], [], timeout)[0]
            if wake_r >= 0 and wake_r in ready:
                with contextlib.suppress(OSError):
                    while os.read(wake_r, 4096):
                        pass
            if 0 not in ready:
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
        stop_event.set()
        if wake_r >= 0:
            with contextlib.suppress(OSError):
                os.close(wake_r)
        if wake_w >= 0:
            with contextlib.suppress(OSError):
                os.close(wake_w)
        if host_sync:
            with contextlib.suppress(OSError):
                os.unlink('host-mixer', dir_fd=box)
            if hal_dir >= 0:
                with contextlib.suppress(OSError):
                    os.unlink('host-mixer', dir_fd=hal_dir)
        if hal_dir >= 0:
            with contextlib.suppress(OSError):
                os.close(hal_dir)
        worker.close()
        os.close(box)


if __name__ == '__main__':
    def stop(*_):
        raise SystemExit(0)
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    raise SystemExit(main())
