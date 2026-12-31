# SPDX-License-Identifier: GPL-3.0-or-later
"""Run a click-to-lock and scroll test on a new, private, software-only display."""
import json
import select
import struct
import os
import runpy
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

Satellite = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'satellite.py'))['Satellite']


def cursor(base, meta):
    try:
        state = json.loads((base / 'cursor.json').read_bytes())
    except FileNotFoundError:
        return None
    assert state['session'] == meta['session'] and state['id'] == meta['id'], state
    assert state['revision'] > 0, state
    if state['mode'] == 'confined':
        assert (state['width'], state['height']) == (meta['logical_width'], meta['logical_height']), state
        assert 0 <= state['x'] < state['width'] and 0 <= state['y'] < state['height'], state
    # An ordinary visible pointer, drawn with the client's own image.
    return None if state['mode'] == 'image' else state['mode']


def stop(proc, grace=1):
    if proc and proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=grace)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=1)


def run(out, fixture, base, host):
    env = dict(PATH='/usr/bin:/bin', HOME=str(base), XDG_RUNTIME_DIR=str(base),
               TUX_SESSION_DIR=str(base), QT_QPA_PLATFORM='offscreen',
               TUXINTOSH_SHM_ONLY='1', __GL_SHADER_DISK_CACHE='0',
               LIBGL_ALWAYS_SOFTWARE='1', MESA_SHADER_CACHE_DISABLE='true')
    (base / 'guest/Users/Shared').mkdir(parents=True)
    env['TUX_MAC_ROOT']=str(base / 'guest')
    host.bind(str(base / 'capture.sock'))
    host.settimeout(.35)
    server = client = satellite = None
    events = base / 'events'

    def lines():
        return events.read_text().splitlines() if events.exists() else []

    def wait(predicate, detail):
        deadline = time.monotonic() + 4
        while time.monotonic() < deadline:
            if predicate():
                return
            for p in (server, satellite and satellite.process, client):
                if p and p.poll() is not None:
                    raise RuntimeError((p.args[0], p.returncode))
            time.sleep(.01)
        raise AssertionError((detail, lines()))

    try:
        server = subprocess.Popen([out / 'tuxintosh-wayland', base], env=env)
        wait(lambda: (base / 'tuxintosh-0').is_socket(), 'private Wayland socket')
        satellite = Satellite(out / 'xwayland-satellite', env)
        assert satellite.listener and int(satellite.display[1:]) >= 10000
        with events.open('wb') as log:
            client = subprocess.Popen([fixture, satellite.display],
                                      env=dict(env, DISPLAY=satellite.display), stdout=log)
        wait(lambda: satellite.poll() or satellite.process, 'private Satellite')
        wait(lambda: (base / 'win-1.json').is_file(), 'fixture window')
        meta = json.loads((base / 'win-1.json').read_bytes())
        with (base / 'input/events').open('wb', buffering=0) as pipe:
            def send(*ops):
                pipe.write(''.join(f'1 {op}\n' for op in ops).encode())

            send('focus 1', 'move 200 170')
            wait(lambda: 'focus 1' in lines() and 'enter' in lines(), 'initial focus')
            send('button 272 1 200 170')
            wait(lambda: 'grabbed' in lines(), 'XGrabPointer')
            # Xwayland can briefly confine first, then replace it with a lock.
            # Wait for a renewed request from the same surface before motion.
            confirmations = 0
            for _ in range(12):
                try:
                    msg, addr = host.recvfrom(128)
                except socket.timeout:
                    continue
                if msg == f'UNLOCK {server.pid} 1'.encode():
                    confirmations = 0
                if msg == f'LOCK {server.pid} 1'.encode():
                    host.sendto(b'ACTIVE 1', addr)
                    confirmations += 1
                    if confirmations == 2:
                        break
            else:
                raise AssertionError('No sustained request for F6 capture')
            wait(lambda: cursor(base, meta) == 'camera', 'XFixes hidden pointer + lock')
            # No other pointer events between deltas. A v4 parent never
            # supplies a wl_pointer.frame that would flush Xwayland for us.
            x, y = 180, 120
            for n in range(1, 6):
                host.sendto(f'REL 1 {n} -{n+1}'.encode(), addr)
                x, y = x + n, y - n - 1
                raw = f' 0={n}.000 1=-{n+1}.000'
                wait(lambda: any(s.startswith('raw ') and s.endswith(raw) for s in lines())
                     and f'motion {x} {y}' in lines(), f'XI2 relative delta {n} before a wheel')
                host.sendto(b'ACTIVE 1', addr)
            send('scroll 0 1 200 170')
            wait(lambda: 'button 4 0' in lines(), 'wheel during lock')
            send('button 272 0 200 170')
            wait(lambda: 'ungrabbed' in lines(), 'XUngrabPointer')
            wait(lambda: cursor(base, meta) is None, 'cursor restored before mouse movement')
            send('move 240 175', 'scroll 0 -1 240 175')
            wait(lambda: 'button 5 0' in lines(), 'wheel after release')
            send('button 273 1 240 175', 'button 273 0 240 175')
            wait(lambda: 'button 3 0' in lines(), 'right click after release')
            before_blur = len(lines())
            send('focus 0')
            wait(lambda: 'focus 0' in lines()[before_blur:] and 'leave' in lines()[before_blur:], 'blur')
            send('focus 1', 'scroll 0 1 240 175')
            wait(lambda: lines().count('focus 1') >= 2 and lines().count('button 4 0') == 2,
                 'stationary scroll after focus returns')
            assert [s for s in lines() if s.startswith('button ')] == [
                f'button {button} {state}' for button, state in
                ((1, 1), (4, 1), (4, 0), (1, 0), (5, 1), (5, 0),
                 (3, 1), (3, 0), (4, 1), (4, 0))], lines()
            print('PASS X11 click capture, 5 isolated XI2 deltas, wheel during lock, '
                  'cursor restoration, right click, refocus and stationary wheel')
            if '--clipboard' in sys.argv:
                check_clipboard(base,dict(env, DISPLAY=satellite.display),send)
    finally:
        stop(client)
        if satellite:
            satellite.close(stop)
        stop(server)


def check_clipboard(base,env,send):
    # Only use this fixture's isolated Satellite display and synthetic data.
    from runpy import run_path
    png=run_path(str(Path(__file__).with_name('clipboard.py')))['png']()
    local=base/'guest/Users/Shared/Item A'
    local.touch()
    files=(local.as_uri()+'\r\n').encode()
    for kind,target,payload in [(1,'UTF8_STRING','Hello 東京'.encode()),(2,'image/png',png),(3,'text/uri-list',files)]:
        expected=payload.replace((base/'guest').as_uri().encode(),b'file://') if kind==3 else payload
        args=['xclip','-selection','clipboard','-target',target]
        reply=os.open(base/'input/clip-out',os.O_RDWR|os.O_NONBLOCK)
        send('copy 702','key 29 1','key 46 1','key 46 0','key 29 0')
        writer=subprocess.Popen(args+['-quiet','-in'],env=env,stdin=subprocess.PIPE,stderr=subprocess.DEVNULL)
        try:
            writer.stdin.write(payload)
            writer.stdin.close()
            result=bytearray()
            while len(result)<len(expected):
                assert select.select([reply],[],[],3)[0], ('X11 copy timeout',target)
                data=os.read(reply,4096)
                sid,token,tag=struct.unpack_from('<III',data)
                assert (sid,token)==(1,702)
                if tag<=4084:
                    result.extend(data[12:12+tag])
                else:
                    assert tag==0x80000000|(kind<<28)|len(expected)
                    assert struct.unpack_from('<I',data,12)[0]==len(result)
                    result.extend(data[16:16+min(4080,len(expected)-len(result))])
            assert result==expected
            send(f'menu 839 {kind}')
            writer.wait(timeout=4)
            consumer=subprocess.Popen(args+['-out'],env=env,stdout=subprocess.PIPE)
            try:
                assert select.select([reply],[],[],3)[0], ('X11 request timeout',target)
                assert os.read(reply,4096)==struct.pack('<III4084x',1,839,0)
                with (base/'input/clip-in').open('wb',buffering=0) as fd:
                    for pos in range(0,len(expected),4080):
                        assert fd.write(struct.pack('<IIII4080s',1,839,0x80000000|(kind<<28)|len(expected),pos,expected[pos:pos+4080]))==4096
                send('deliver 839')
                got,_=consumer.communicate(timeout=5)
                assert got==payload,(target,len(got),len(payload))
            finally:
                stop(consumer)
            send('revoke 839')
            print('PASS X11 clipboard',target,'both directions')
        finally:
            os.close(reply)
            stop(writer)


if __name__ == '__main__':
    os.umask(0o077)
    with tempfile.TemporaryDirectory(prefix='tux-grab-') as temp, \
            socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
        run(Path(sys.argv[1]), Path(sys.argv[2]), Path(temp), sock)
