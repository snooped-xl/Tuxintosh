#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""On-demand mono audio inputs. One HAL socket per selected PipeWire source."""
import argparse
import contextlib
import json
import hashlib
import tempfile
import threading
import os
from pathlib import Path
import select
import signal
import socket
import stat
import struct
import subprocess
import time

SOURCE = os.environ.get("TUX_MIC_SOURCE")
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


MULTI = "@DEFAULT_SOURCE@"
RECORD = struct.Struct("32s128s")
def devices():
    data = subprocess.check_output(["/usr/bin/pw-dump"], timeout=1.5)
    result = {}
    for node in json.loads(data):
        props=(node.get("info") or {}).get("props",{})
        key=props.get("node.name","")
        serial=props.get("object.serial")
        if (not key or props.get("media.class") != "Audio/Source" or key.endswith(".monitor")
                or type(serial) is not int or serial<=0):
            continue
        name=props.get("node.description") or props.get("node.nick") or key
        name=" ".join("".join(c if c.isprintable() else " " for c in name).split()) or "Microphone"
        result[key]=(name,str(serial))
    return result

def catalog(folder):
    # The device UID survives reordering. No hardware addresses in the guest.
    data = bytearray()
    named = {}
    if SOURCE==MULTI:
        with contextlib.suppress(OSError,ValueError,subprocess.SubprocessError):
            for node,(label,_) in sorted(devices().items())[:16]:
                uid=("M"+hashlib.sha256(node.encode()).hexdigest()[:30]).encode()+b"\0"
                name=label.encode()[:116].decode(errors="ignore").encode()+b" (Linux)"
                data.extend(RECORD.pack(uid,name))
                named[uid]=node
    path=folder/"mic-list.bin"
    with tempfile.NamedTemporaryFile(dir=folder,delete=False) as tmp:
        tmp.write(data)
        os.fchmod(tmp.fileno(),0o644)
    try:os.replace(tmp.name,path)
    finally:Path(tmp.name).unlink(missing_ok=True)
    return named

def source_serial(source=None):
    key=source or SOURCE
    if key==MULTI:
        key=subprocess.check_output(["/usr/bin/pactl","get-default-source"],timeout=1,text=True).strip()
    if not key:return None
    return devices().get(key,(None,None))[1]

def capture(source=None):
    serial = source_serial(source)
    if serial is None:
        return None
    # Avoid stdio grouping multiple PipeWire periods into 8192-byte bursts.
    return subprocess.Popen([
        "/usr/bin/stdbuf", "-o0", "/usr/bin/pw-record", "--target", serial, "--latency", "480",
        "--rate", "48000", "--channels", "1", "--format", "f32", "--raw",
        "-P", '{ node.dont-fallback=true node.dont-reconnect=true node.dont-move=true '
              'node.name=tuxintosh.mic application.name=Tuxintosh media.name="Mac microphone" }', "-"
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


def forward(conn, owner, peer, named=None):
    key = None
    # Neither connecting nor playing audio starts capture. Only a ReadInput
    # heartbeat from the HAL does. Stop on shutdown, EOF or stalled IO.
    # Linux accounts per-packet overhead too. Allow a complete 2048-frame
    # PipeWire cycle plus one HAL period without dropping the final packet.
    conn.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 16384)
    proc = None
    active_serial = None
    until = retry = check_default = 0
    tail = b""
    try:
        while True:
            now = time.monotonic()
            if proc and now >= until:
                stop(proc)
                proc, tail, active_serial = None, b"", None
            # When forwarding @DEFAULT_SOURCE@, follow runtime PipeWire default
            # input changes (e.g. switching between headset and built-in mic)
            # without forcing the guest app to stop and restart recording.
            if proc and key == b"R" and SOURCE == MULTI and now >= check_default:
                check_default = now + 1.0
                current = None
                with contextlib.suppress(OSError, ValueError, subprocess.SubprocessError):
                    current = source_serial()
                if current and active_serial and current != active_serial:
                    stop(proc)
                    proc, tail, active_serial = None, b"", None
                    with contextlib.suppress(OSError, ValueError, subprocess.SubprocessError):
                        proc = capture()
                        if proc:
                            active_serial = current
            inputs = [conn, owner, peer]
            if proc:
                inputs.append(proc.stdout)
            ready = select.select(inputs, [], [], 0.15)[0]
            if owner in ready or peer in ready:
                return
            if conn in ready:
                request=conn.recv(33)
                if key is None:
                    if request!=b"R" and request not in (named or {}):return
                    key=request
                elif request!=key:return
                now = time.monotonic()
                until = now + 0.65
                if not proc and now >= retry:
                    retry = now + 1
                    with contextlib.suppress(OSError, ValueError, subprocess.SubprocessError):
                        if key == b"R":
                            if SOURCE == MULTI:
                                active_serial = source_serial()
                                check_default = now + 1.0
                            proc = capture()
                            if not proc:
                                active_serial = None
                        else:
                            proc = capture(named[key])
            if proc and proc.stdout in ready:
                chunk = os.read(proc.stdout.fileno(), 1920 - len(tail))
                if not chunk:
                    stop(proc)
                    proc, tail, active_serial = None, b"", None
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
    named=catalog(folder)
    slots=threading.BoundedSemaphore(20)
    workers={}
    def client(conn,peer):
        try:
            with conn,contextlib.suppress(OSError):
                forward(conn,owner,peer,named)
        finally:
            os.close(peer)
            slots.release()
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
            listener.listen(20)
            while owner not in select.select([owner,listener],[],[])[0]:
                conn,_=listener.accept()
                try:
                    pid,uid,_=struct.unpack("3i",conn.getsockopt(socket.SOL_SOCKET,socket.SO_PEERCRED,12))
                    if uid!=os.getuid() or pid<=0:continue
                    peer=os.pidfd_open(pid)
                    try:
                        if not driver_process(pid,root,kernel) or not slots.acquire(blocking=False):continue
                        workers={w:c for w,c in workers.items() if w.is_alive()}
                        thread=threading.Thread(target=client,args=(conn,peer))
                        try:thread.start()
                        except RuntimeError:
                            slots.release()
                            continue
                        workers[thread]=conn
                        conn=peer=None
                    finally:
                        if peer is not None:os.close(peer)
                except OSError:pass
                finally:
                    if conn is not None:conn.close()
        finally:
            for c in workers.values():
                with contextlib.suppress(OSError):c.shutdown(socket.SHUT_RDWR)
            for w in workers:w.join(2)
            with contextlib.suppress(FileNotFoundError):
                if path.lstat().st_ino == inode:
                    path.unlink()
                    (folder/"mic-list.bin").unlink(missing_ok=True)


def terminate(*args):
    raise SystemExit(0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--watch-pid", required=True, type=int)
    parser.add_argument("--kernel-name", choices=("ikernel", "ikernel-dual"), default="ikernel")
    args = parser.parse_args()
    os.umask(0o077)
    signal.signal(signal.SIGTERM, terminate)
    owner = os.pidfd_open(args.watch_pid)
    try:
        run(args.root.resolve(), Path(__file__).resolve().parents[1] / "kernel" / args.kernel_name, owner)
    finally:
        os.close(owner)
