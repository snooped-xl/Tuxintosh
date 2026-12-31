# SPDX-License-Identifier: GPL-3.0-or-later
"""Test wl_data_device_manager v3 DND (actions, icon, drop, finish, null-source)
and spontaneous focused selection (whitespace MIME parameter, no copy gesture)."""
from pathlib import Path
import os, select, struct, subprocess, sys, tempfile, time

with tempfile.TemporaryDirectory(prefix='dnd-lab-') as tmp:
    rt = Path(tmp)
    env = dict(PATH=os.environ['PATH'], HOME=tmp, XDG_RUNTIME_DIR=tmp,
               WAYLAND_DISPLAY='tuxintosh-0', TUXINTOSH_SHM_ONLY='1', TUX_SESSION_DIR=tmp,
               FONTCONFIG_FILE=str(Path(__file__).resolve().with_name('fonts.conf')),
               __GL_SHADER_DISK_CACHE='0')
    server = subprocess.Popen([sys.argv[1], tmp], env=env, cwd=rt)
    client = None

    def wait(check):
        end = time.monotonic() + 5
        while time.monotonic() < end:
            if check():
                return
            assert server.poll() is None, 'compositor exited early'
            if client:
                assert client.poll() is None, 'client crashed during DND/selection'
            time.sleep(.01)
        raise TimeoutError('condition timed out')

    def read_line():
        assert select.select([client.stdout], [], [], 5)[0], 'client stalled'
        line = client.stdout.readline().decode().strip()
        assert line, 'EOF from client'
        return line

    try:
        wait(lambda: (rt / 'tuxintosh-0').is_socket())
        client = subprocess.Popen([sys.argv[2]], env=env, cwd=rt,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
        wait(lambda: (rt / 'win-1.json').is_file())
        with (rt / 'input/events').open('wb', buffering=0) as ipc:
            # Focus window and press left mouse button to arm a drag grab.
            ipc.write(b'1 focus 1\n1 move 40 40\n1 button 272 1 40 40\n')
            time.sleep(.05)

            # 1. Full v3 DND with source actions + drag icon (Chromium/Brave repro).
            client.stdin.write(b'd')
            assert read_line() == 'DRAG_STARTED'
            ipc.write(b'1 move 60 60\n')
            time.sleep(.04)
            # Destroy icon mid-drag, move again, then drop.
            client.stdin.write(b'i')
            assert read_line() == 'ICON_DESTROYED'
            ipc.write(b'1 move 80 70\n1 button 272 0 80 70\n')
            time.sleep(.08)
            client.stdin.write(b'p')
            state = read_line()
            assert 'enter=1' in state and 'drop=1' in state and 'leave=1' in state, state
            assert 'perf=1' in state and 'fin=1' in state and 'cancel=0' in state, state
            assert 'sact=2' in state and 'oact=2' in state and 'srcacts=3' in state, state
            assert 'payload=hello-v3-dnd' in state, state

            # 2. Null-source internal drag + drop.
            ipc.write(b'1 move 30 30\n1 button 272 1 30 30\n')
            time.sleep(.04)
            client.stdin.write(b'n')
            assert read_line() == 'NULL_DRAG_STARTED'
            ipc.write(b'1 move 70 50\n1 button 272 0 70 50\n')
            time.sleep(.06)
            client.stdin.write(b'p')
            state2 = read_line()
            assert 'enter=1' in state2 and 'drop=1' in state2 and 'leave=1' in state2, state2

            # 3. Spontaneous focused selection with whitespace MIME parameter (KeePassXC repro).
            outgoing = os.open(rt / 'input/clip-out', os.O_RDONLY | os.O_NONBLOCK)
            try:
                client.stdin.write(b's')
                assert read_line() == 'SELECTION_SET'
                pkt = b''
                end = time.monotonic() + 3
                while len(pkt) < 4096 and time.monotonic() < end:
                    if select.select([outgoing], [], [], 0.2)[0]:
                        chunk = os.read(outgoing, 4096 - len(pkt))
                        if chunk:
                            pkt += chunk
                            continue
                    time.sleep(.005)
                assert len(pkt) == 4096, f'got {len(pkt)} bytes'
                surf, tok, length = struct.unpack_from('<III', pkt)
                expected = b'spontaneous-secret-42'
                assert (surf, tok, length) == (1, 0x80000000, len(expected)), (surf, hex(tok), length)
                assert pkt[12:12 + len(expected)] == expected
            finally:
                os.close(outgoing)

            client.stdin.write(b'q')
        assert client.wait(timeout=3) == 0
        print('PASS wl_data_device_manager v3 DND (actions, icon destroy, drop, finish, null-source) + spontaneous focused selection')
    finally:
        for child in (client, server):
            if child and child.poll() is None:
                child.terminate()
                try:
                    child.wait(2)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()
