# SPDX-License-Identifier: GPL-3.0-or-later
"""Test application-initiated xdg actions, independently of Mac input or frame content."""
import json, os, subprocess, sys, tempfile, time
from pathlib import Path

with tempfile.TemporaryDirectory(prefix="xdg-actions-") as tmp:
    box = Path(tmp)
    env = dict(PATH=os.environ['PATH'], HOME=tmp, XDG_RUNTIME_DIR=tmp,
               FONTCONFIG_FILE=str(Path(__file__).resolve().with_name("fonts.conf")),
               TUXINTOSH_SHM_ONLY='1', TUX_SESSION_DIR=tmp, __GL_SHADER_DISK_CACHE='0',
               QT_QPA_PLATFORM='offscreen')
    server = subprocess.Popen([sys.argv[1], tmp], env=env)
    client = None

    def wait(condition):
        end = time.monotonic() + 3
        while time.monotonic() < end:
            if condition():
                return
            assert server.poll() is None
            time.sleep(.01)
        raise TimeoutError('Missing window action')

    def info(i=1):
        return json.loads((box / f'win-{i}.json').read_bytes())

    try:
        wait(lambda: (box / 'tuxintosh-0').is_socket())
        client = subprocess.Popen([sys.argv[2], 'actions'], env=env, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, bufsize=0)
        client.stdin.write(b'..')
        wait(lambda: (box / 'win-1.json').exists() and (box / 'win-2.json').exists())
        assert info()['mode_revision'] == 1
        first = info()['seq']
        with (box / 'input/events').open('wb', buffering=0) as pipe:
            pipe.write(b'1 focus 1\n')
            client.stdin.write(b'm')
            wait(lambda: info()['minimize'] > 0)
            pipe.write(b'1 minimized 1\n1 minimized 0\n1 focus 1\n')
            client.stdin.write(b'f')
            wait(lambda: info()['fullscreen'])
            fs = info()['mode_revision']
            client.stdin.write(b'f')
            wait(lambda: info()['mode_revision'] > fs)
            rev = info()['mode_revision']
            pipe.write(f'1 fullscreen 0 {fs}\n'.encode())
            # Wait for the pipe to drain using a second, independent window.
            pipe.write(b'2 maximized 1\n')
            wait(lambda: info(2)['maximized'])
            assert info()['fullscreen'] and info()['mode_revision'] == rev
            client.stdin.write(b'nz')
            wait(lambda: info()['maximized'] and not info()['fullscreen'])
            client.stdin.write(b'r')
            wait(lambda: not info()['maximized'])
            assert info()['seq'] == first and not info(2)['minimize']
            print('PASS xdg minimize, fullscreen, repeats, maximize, restore, stale feedback, no repaint')
            client.stdin.write(b'c')
            wait(lambda: not (box / 'win-2.json').exists())
            assert info()['seq'] == first
            client.stdin.write(b'q')
            assert client.wait(timeout=3) == 0
            wait(lambda: not list(box.glob('win-*.json')))
            print('PASS xdg app closes only one window, then quits and removes remaining surface')
    finally:
        for p in (client, server):
            if p and p.poll() is None:
                p.terminate()
                p.wait(timeout=3)
