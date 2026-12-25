#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Apfelkern: on-demand 48 kHz mono microphone for the Mac HAL service."""
import argparse
import contextlib
import json
import os
from pathlib import Path
import select
import signal
import socket
import stat
import struct
import subprocess
import time

SOURCE = "alsa_input.usb-Logitech_PRO_X_000000000000-00.mono-fallback"
SERVICE = "com.apple.audio.Core-Audio-Driver-Service"
DRIVER = "Library/Audio/Plug-Ins/HAL/ApfelkernAudio.driver/Contents/MacOS/ApfelkernAudio"
XPC = ("System/Library/Frameworks/CoreAudio.framework/Versions/A/XPCServices/"
       + SERVICE + ".xpc/Contents/MacOS/" + SERVICE)


def driver_process(pid, root, kernel):
    proc = Path("/proc") / str(pid)
    if not (proc / "exe").samefile(kernel):
        return False
    required = {str(root / XPC), str(root / DRIVER)}
    with (proc / "maps").open(errors="replace") as stream:
        for row in stream:
            fields = row.rstrip().split(None, 5)
            if len(fields) == 6 and fields[1] == "r-xp":
                required.discard(fields[-1])
    return not required


def source_serial():
    # No default-source fallback, even when the headset is unplugged.
    data = subprocess.check_output(["/usr/bin/pw-dump"], timeout=1)
    for node in json.loads(data):
        p = (node.get("info") or {}).get("props", {})
        if p.get("node.name") == SOURCE and p.get("media.class") == "Audio/Source":
            serial = p.get("object.serial")
            if isinstance(serial, int) and serial > 0:
                return str(serial)
    return None


def capture():
    serial = source_serial()
    if serial is None:
        return None
    # Avoid stdio grouping multiple PipeWire periods into 8192-byte bursts.
    return subprocess.Popen([
        "/usr/bin/stdbuf", "-o0", "/usr/bin/pw-record", "--target", serial, "--latency", "480",
        "--rate", "48000", "--channels", "1", "--format", "f32", "--raw",
        "-P", '{ node.dont-fallback=true node.dont-reconnect=true node.dont-move=true '
              'node.name=apfelkern.mic application.name=Apfelkern media.name="Mac microphone" }', "-"
    ], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, bufsize=0)


def stop(proc):
    if proc is None:
        return
    proc.stdout.close()
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=0.5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def forward(conn, owner, peer):
    # Neither connecting nor playing audio starts capture. Only a ReadInput
    # heartbeat from the HAL does. Stop on shutdown, EOF or stalled IO.
    # Linux accounts per-packet overhead too. Allow a complete 2048-frame
    # PipeWire cycle plus one HAL period without dropping the final packet.
    conn.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 16384)
    proc = None
    until = retry = 0
    tail = b""
    try:
        while True:
            now = time.monotonic()
            if proc and now >= until:
                stop(proc)
                proc, tail = None, b""
            inputs = [conn, owner, peer]
            if proc:
                inputs.append(proc.stdout)
            ready = select.select(inputs, [], [], 0.15)[0]
            if owner in ready or peer in ready:
                return
            if conn in ready:
                if conn.recv(8) != b"R":
                    return
                now = time.monotonic()
                until = now + 0.65
                if not proc and now >= retry:
                    retry = now + 1
                    with contextlib.suppress(OSError, ValueError, subprocess.SubprocessError):
                        proc = capture()
            if proc and proc.stdout in ready:
                chunk = os.read(proc.stdout.fileno(), 1920 - len(tail))
                if not chunk:
                    stop(proc)
                    proc, tail = None, b""
                    continue
                data = tail + chunk
                end = len(data) & ~3
                tail = data[end:]
                if end:
                    # Bounded queue, atomic packets. Discard on backpressure.
                    with contextlib.suppress(BlockingIOError):
                        conn.send(data[:end], socket.MSG_DONTWAIT | socket.MSG_NOSIGNAL)
    finally:
        stop(proc)


def run(root, kernel, owner):
    folder = root / "Library/Application Support/Apfelkern"
    if folder.resolve(strict=True) != folder or folder.stat().st_uid != os.getuid():
        raise ValueError("Unsafe microphone directory")
    path = folder / "mic.sock"
    with contextlib.suppress(FileNotFoundError):
        info = path.lstat()
        if not stat.S_ISSOCK(info.st_mode) or info.st_uid != os.getuid():
            raise ValueError("Unexpected microphone endpoint")
        path.unlink()
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as listener:
        listener.bind(str(path))
        inode = path.lstat().st_ino
        try:
            path.chmod(0o600)
            listener.listen(4)
            while owner not in select.select([owner, listener], [], [])[0]:
                conn, _ = listener.accept()
                with conn, contextlib.suppress(OSError):
                    pid, uid, _ = struct.unpack("3i", conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
                    if uid != os.getuid() or pid <= 0:
                        continue
                    peer = os.pidfd_open(pid)
                    try:
                        if driver_process(pid, root, kernel):
                            forward(conn, owner, peer)
                    finally:
                        os.close(peer)
        finally:
            with contextlib.suppress(FileNotFoundError):
                if path.lstat().st_ino == inode:
                    path.unlink()


def terminate(*args):
    raise SystemExit(0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--watch-pid", required=True, type=int)
    args = parser.parse_args()
    os.umask(0o077)
    signal.signal(signal.SIGTERM, terminate)
    owner = os.pidfd_open(args.watch_pid)
    try:
        run(args.root.resolve(), Path(__file__).resolve().parents[1] / "kernel/ikernel", owner)
    finally:
        os.close(owner)
