# SPDX-License-Identifier: GPL-3.0-or-later
"""Constrained pointer, sibling surfaces and focus changes, all on disposable sockets."""
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def wait(test):
    for _ in range(250):
        if test():
            return
        assert server.poll() is None
        assert not client or client.poll() is None
        time.sleep(.01)
    raise AssertionError(log.read_text())


def at(x, y, after=0):
    try:
        state = json.loads(cursor.read_bytes())
    except FileNotFoundError:
        return False
    assert (state['mode'], state['session'], state['id']) == ('confined', meta['session'], 2), state
    assert (state['width'], state['height']) == (meta['logical_width'], meta['logical_height']), state
    return (state['x'], state['y']) == (x, y) and state['revision'] > after


def lock():
    for _ in range(8):
        try:
            msg, addr = host.recvfrom(128)
        except socket.timeout:
            continue
        if msg == f'LOCK {server.pid} 2'.encode():
            host.sendto(b'ACTIVE 2', addr)
            return addr
    raise AssertionError('no request from the confined surface')


with tempfile.TemporaryDirectory(prefix='portal-confine-') as tmp, \
        socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as host:
    base = Path(tmp)
    log = base / 'client.log'
    env = dict(PATH=os.environ['PATH'], HOME=tmp, XDG_RUNTIME_DIR=tmp,
               FONTCONFIG_FILE=str(Path(__file__).resolve().with_name("fonts.conf")),
               TUXINTOSH_SHM_ONLY='1', TUX_SESSION_DIR=tmp, __GL_SHADER_DISK_CACHE='0',
               QT_QPA_PLATFORM='offscreen')
    host.bind(tmp + '/capture.sock')
    host.settimeout(.3)
    server = subprocess.Popen([sys.argv[1], tmp], env=env)
    client = None
    try:
        wait(lambda: (base / 'tuxintosh-0').is_socket())
        with log.open('wb') as output:
            client = subprocess.Popen([sys.argv[2], 'confine'], env=env, stdout=output)
        wait(lambda: (base / 'win-3.json').is_file())
        assert json.loads((base / 'win-3.json').read_bytes())['parent'] == 2
        cursor = base / 'cursor.json'
        meta = json.loads((base / 'win-2.json').read_bytes())
        with (base / 'input/events').open('wb', buffering=0) as pipe:
            pipe.write(b'2 focus 1\n2 move 20 30\n')
            addr = lock()
            wait(lambda: 'confined' in log.read_text().splitlines())
            wait(lambda: at(20, 30))
            # Cross the boundary and keep sliding along it, then reach the opposite corner.
            for delta, point in ((b'100 2', (49, 32)), (b'1 5', (49, 37)), (b'-150 -80', (10, 20))):
                host.sendto(b'REL 2 ' + delta, addr)
                wait(lambda: at(*point))
            wait(lambda: log.read_text().count('delta ') == 3)
            # AppKit hit-tests subviews while the virtual cursor is confined to
            # the parent. Other top-levels must never feed that capture.
            pipe.write(b'1 scroll 1 0 5 5\n1 button 273 1 5 5\n1 button 273 0 5 5\n')
            pipe.write(b'3 scroll 0 1 5 5\n3 button 272 1 5 5\n3 button 272 0 5 5\n3 button 274 1 5 5\n')
            pipe.write(b'1 focus 1\n')
            wait(lambda: 'unconfined' in log.read_text().splitlines())
            wait(lambda: not cursor.exists())
            host.sendto(b'REL 2 9 9', addr)
            pipe.write(b'2 focus 1\n2 move 20 30\n')
            lock()
            wait(lambda: log.read_text().splitlines().count('confined') == 2)
            wait(lambda: at(20, 30))
            revision = json.loads(cursor.read_bytes())['revision']
            pipe.write(b'2 scroll 0 -1 20 30\n')
            # An idle confined pointer renews even without new video frames,
            # but cannot outlive the outer host's capture acknowledgement.
            wait(lambda: at(20, 30, revision))
            wait(lambda: not cursor.exists())
            wait(lambda: log.read_text().splitlines().count('unconfined') == 2)
            pipe.write(b'2 focus 0\n2 close\n')
        assert client.wait(timeout=3) == 0
        lines = log.read_text().splitlines()
        print('\n'.join(lines))
        assert [s for s in lines if s.startswith('focus ')] == ['focus 2', 'focus 1', 'focus 2']
        assert [s for s in lines if s.startswith('axis ')] == ['axis 0 -10.000', 'axis 0 10.000']
        assert [s for s in lines if s.startswith('button ')] == ['button 272 1', 'button 272 0', 'button 274 1', 'button 274 0']
        assert [s for s in lines if s.startswith('move ')][1:4] == [
            'move 49.00 32.00', 'move 49.00 37.00', 'move 10.00 20.00']
        assert lines.count('unconfined') == 2
        assert sum(s.startswith('delta ') for s in lines) == 3
        print('PASS confined cursor coordinates, focus change, idle heartbeat and capture timeout')
        print('PASS confinement edges, captured child clicks and scroll, isolated focus and reactivation')
    finally:
        for p in (client, server):
            if p and p.poll() is None:
                p.terminate()
                p.wait(timeout=2)
