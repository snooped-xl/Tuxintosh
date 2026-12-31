# SPDX-License-Identifier: GPL-3.0-or-later
"""Real Wayland callbacks in an isolated SHM fixture. Never touches a desktop."""
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time


def wait(check):
    for _ in range(250):
        if check():
            return
        assert server.poll() is None
        time.sleep(.01)
    raise TimeoutError("fixture failed to start")


def sample():
    return struct.unpack("=7Q", manager.recv(128))


def command(epoch, hz):
    manager.send(struct.pack("=4Q",time.monotonic_ns(),1,epoch,hz))


def file_input(seq, data):
    src = base/"input/.pending"
    src.write_bytes(data)
    dst = base/f"input/in-{seq:010}"
    src.rename(dst)
    wait(lambda: not dst.exists())


with tempfile.TemporaryDirectory(prefix="portal-pacing-") as tmp:
    base = Path(tmp)
    env = dict(PATH=os.environ["PATH"], HOME=tmp, XDG_RUNTIME_DIR=tmp,
               TUXINTOSH_SHM_ONLY="1", TUX_SESSION_DIR=tmp, __GL_SHADER_DISK_CACHE="0",
               FONTCONFIG_FILE=str(Path(__file__).with_name("fonts.conf").absolute()),
               QT_QPA_PLATFORM="offscreen", TUXINTOSH_WIDTH="200", TUXINTOSH_HEIGHT="120",
               TUXINTOSH_SCREEN_WIDTH="200", TUXINTOSH_SCREEN_HEIGHT="120")
    manager, child = socket.socketpair(socket.AF_UNIX,socket.SOCK_SEQPACKET)
    manager.settimeout(1)
    server = subprocess.Popen([sys.argv[1],tmp],pass_fds=(child.fileno(),),
                              env=dict(env,TUX_PROTECT_FD=str(child.fileno())))
    child.close()
    client = None
    try:
        wait(lambda: (base/"tuxintosh-0").is_socket())
        client = subprocess.Popen([sys.argv[2],"callback"],env=env,stdout=subprocess.PIPE)
        wait(lambda: (base/"win-1.json").is_file())
        file_input(1,b"1 focus 1\n")
        row = sample()
        if not row[1]:
            row = sample()
        assert row[1]==1 and row[2]>0
        # A cold start can pause the client for >100 ms, which deliberately
        # begins a new generation. A future epoch could become valid during
        # this check. Use a stale one and require a stable, moving source
        # before measuring the two-second lease.
        command(row[2]-1,36)
        stable = 0
        for _ in range(24):
            current = sample()
            assert current[-1]==0, "accepted a request for another generation"
            assert current[1]==1 and current[2]>=row[2]
            if current[2]==row[2] and current[5]>row[5]:
                stable += 1
            else:
                stable = 0
            row = current
            if stable == 3:
                break
        assert stable == 3, "callback source never stabilized"
        epoch = row[2]
        command(epoch,36)
        began = time.monotonic_ns()
        before = sample()
        after = before
        while after[0]-began<1_600_000_000:
            after = sample()
        assert before[2]==after[2]==epoch, "source stalled during lease"
        grants = after[5]-before[5]
        held = after[6]-before[6]
        assert held>=20 and abs(grants-held)<=1, (grants,held)
        assert abs(after[3]-before[3]-grants)<=2, "completed transfers diverged"
        while after[0]-began<2_200_000_000:
            after = sample()
        recovered = sample()
        assert recovered[6]==after[6] and recovered[3]>after[3], "expired request still active"
        command(epoch,36)
        assert sample()[6]>recovered[6]
        file_input(2,b"1 focus 0\n")
        while sample()[1]:
            pass
        file_input(3,b"1 focus 1\n")
        assert sample()[2]!=epoch
        command(epoch,36)
        assert sample()[6]==0, "focus loss must invalidate old requests"
        command(epoch,36)
        manager.close()
        file_input(4,b"1 close\n")
        assert client.communicate(timeout=2)[0].count(b"+")>=70
        assert client.returncode==0
        print("PASS per-surface frame callbacks, source pacing, expiry, generation and file input")
    finally:
        manager.close()
        if client and client.poll() is None:
            client.terminate()
            client.wait(timeout=2)
        server.terminate()
        server.wait(timeout=2)
