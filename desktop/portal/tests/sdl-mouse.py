# SPDX-License-Identifier: GPL-3.0-or-later
"""Private SDL2 mouse-mode fixture. No real devices, sessions or physical displays."""
from pathlib import Path
import os, socket, subprocess, runpy, tempfile, time, sys, json, select
D = Path(__file__).resolve().parent
helper = runpy.run_path(str(D/'xgrab.py'))
Satellite, stop, cursor = helper['Satellite'], helper['stop'], helper['cursor']

def test(driver, out, dst):
    env = dict(PATH='/usr/bin:/bin', HOME=str(base), XDG_RUNTIME_DIR=str(base),
               TUX_SESSION_DIR=str(base), QT_QPA_PLATFORM='offscreen',
               TUXINTOSH_SHM_ONLY='1', __GL_SHADER_DISK_CACHE='0',
               LIBGL_ALWAYS_SOFTWARE='1', MESA_SHADER_CACHE_DISABLE='true',
               __EGL_VENDOR_LIBRARY_FILENAMES='/usr/share/glvnd/egl_vendor.d/50_mesa.json',
               LP_NUM_THREADS='1', OMP_NUM_THREADS='1', GALLIUM_DRIVER='llvmpipe',
               SDL_VIDEODRIVER=driver, SDL_AUDIODRIVER='dummy', SDL_RENDER_DRIVER='software',
               SDL_VIDEO_WAYLAND_ALLOW_LIBDECOR='0', SDL_VIDEO_WAYLAND_PREFER_LIBDECOR='0',
               SDL_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR='0', SDL_IM_MODULE='none',
               DBUS_SESSION_BUS_ADDRESS='unix:path='+str(base/'no-dbus'))
    host.bind(str(base/'capture.sock'))
    host.setblocking(False)
    server = client = satellite = None
    events = dst / 'events'
    controls = []
    peer = None
    wid = None

    def lines():
        return events.read_text().splitlines() if events.exists() else []

    def pump():
        nonlocal peer
        if satellite:
            satellite.poll()
        while select.select([host],[],[],0)[0]:
            op, addr = host.recvfrom(128)
            controls.append(op.decode())
            if op == f'LOCK {server.pid} {wid}'.encode():
                host.sendto(f'ACTIVE {wid}'.encode(),addr)
                peer = addr
            elif op == f'UNLOCK {server.pid} {wid}'.encode():
                peer = None
        for proc in [server,client,satellite and satellite.process]:
            if proc and proc.poll() is not None:
                raise RuntimeError((proc.args[0],proc.returncode))
        time.sleep(.008)

    def wait(fn, detail, deadline=4):
        end = time.monotonic()+deadline
        while time.monotonic()<end:
            pump()
            if fn():
                return
        raise AssertionError((detail, lines(), controls[-8:]))

    def settle(seconds=.08):
        end = time.monotonic()+seconds
        while time.monotonic()<end:
            pump()

    def request(command):
        client.stdin.write(command.encode())
        client.stdin.flush()

    try:
        with (dst/'protocol').open('wb') as log:
            server=subprocess.Popen([out/'tuxintosh-wayland',base],env=dict(env,WAYLAND_DEBUG='server'),
                                    stderr=log,stdout=log,stdin=subprocess.DEVNULL)
        wait(lambda:(base/'tuxintosh-0').is_socket(),'private Wayland socket')
        if driver=='x11':
            satellite=Satellite(out/'xwayland-satellite',env)
            assert satellite.listener and int(satellite.display[1:])>=10000
            env.update(DISPLAY=satellite.display)
        with events.open('wb') as log,(dst/'stderr').open('wb') as err:
            client=subprocess.Popen([fixture],env=dict(env,WAYLAND_DISPLAY='tuxintosh-0'),
                                    stdin=subprocess.PIPE,stdout=log,stderr=err)
        wait(lambda:'ready' in lines() and len(list(base.glob('win-*.json')))==1,'mapped')
        meta=json.loads(next(base.glob('win-*.json')).read_text())
        wid=meta['id']
        assert meta['transport']=='shm',meta
        with (base/'input/events').open('wb',buffering=0) as pipe:
            def send(*ops):
                pipe.write(''.join(f'{wid} {op}\n' for op in ops).encode())
            send('focus 1','move 90 90')
            wait(lambda:'focus 1' in lines() and 'pointer 1' in lines(),'initial focus')
            def expect_cursor(mode):
                wait(lambda: cursor(base, meta) == mode, f'expected cursor mode {mode}')

            expect_cursor(None)
            cycles=3
            assert 1<=cycles<=8
            for cycle in range(cycles):
                settle()
                request('1')
                wait(lambda:peer and lines().count('mode 1')==cycle+1,'relative request')
                settle(.12)
                assert peer,controls
                expect_cursor('camera')
                for dx,dy in [(3,-5),(-4,7),(11,-2)]:
                    offset=len(lines())
                    host.sendto(f'REL {wid} {dx} {dy}'.encode(),peer)
                    wait(lambda:any(s.startswith(f'motion 1 {dx} {dy} ') for s in lines()[offset:]),'isolated delta')
                send('scroll 0 1 90 90')
                wait(lambda:sum(s.startswith('wheel 1 ') for s in lines())==cycle+1,'wheel during lock')
                request('0')
                wait(lambda:peer is None and lines().count('mode 0')==cycle+1,'relative release')
                expect_cursor(None)
                settle()
                send('move 110 90','button 273 1 110 90','button 273 0 110 90','scroll 0 -1 110 90')
                wait(lambda:sum(s.startswith('wheel 0 ') for s in lines())==cycle+1,'wheel after release')
                assert lines().count('button 0 3 0')==cycle+1
                send('focus 0')
                wait(lambda:lines().count('focus 0')>=cycle+1,'blur')
                send('focus 1','move 90 90')
                wait(lambda:lines().count('focus 1')>=cycle+2,'restore focus')
            motions=[tuple(map(int,s.split()[2:4])) for s in lines() if s.startswith('motion 1 ')]
            wheels=[tuple(map(int,s.split()[1:4])) for s in lines() if s.startswith('wheel ')]
            assert motions==[(3,-5),(-4,7),(11,-2)]*cycles, motions
            assert wheels==[(1,0,1),(0,0,-1)]*cycles, wheels
            if os.getenv('SDL_TEST_EXTRA','1')=='1':
                settle()
                request('1')
                wait(lambda:peer and lines().count('mode 1')==cycles+1,'focus test lock')
                settle(.12)
                expect_cursor('camera')
                old=peer
                send('focus 0')
                wait(lambda:peer is None and lines().count('focus 0')==cycles+1,'blur during lock')
                expect_cursor(None)
                host.sendto(f'REL {wid} 8 12'.encode(),old)
                settle(.1)
                assert not any(s.startswith('motion 1 8 12 ') for s in lines())
                if os.getenv('SDL_TEST_ORDER')=='before':
                    send('move 75 91','focus 1')
                elif os.getenv('SDL_TEST_ORDER')=='delay':
                    send('move 75 91');settle(.06);send('focus 1')
                else:
                    send('focus 1','move 75 91')
                wait(lambda:peer and lines().count('focus 1')==cycles+2,'lock after refocus')
                settle(.12)
                expect_cursor('camera')
                host.sendto(f'REL {wid} -6 19'.encode(),peer)
                wait(lambda:any(s.startswith('motion 1 -6 19 ') for s in lines()),'recovered delta')
                send('scroll 0 1 75 91')
                wait(lambda:sum(s.startswith('wheel 1 ') for s in lines())==cycles+1,'wheel after refocus')
                request('0')
                wait(lambda:peer is None and lines().count('mode 0')==cycles+1,'final release')
                expect_cursor(None)
                resumed=[tuple(map(int,s.split()[2:4])) for s in lines() if s.startswith('motion 1 ')][3*cycles:]
                assert [v for v in resumed if v!=(0,0)]==[(-6,19)], ('absolute motion leaked into relative mode on reentry',resumed)
                print('PASS',driver,'focus lost during capture, stale input rejected, relock and wheel')
            # A game may draw the cursor itself, or keep the mouse confined
            # even while switching between camera control and visible menus.
            request('h')
            expect_cursor('hidden')
            request('s')
            expect_cursor(None)
            request('g')
            expect_cursor('confined')
            request('1')
            expect_cursor('camera')
            request('0')
            expect_cursor('confined')
            request('u')
            expect_cursor(None)
            print('PASS',driver,'software cursor, visible grab, camera, confined menu, free pointer')
            request('q')
            assert client.wait(timeout=2)==0
            print('PASS',driver,f'{cycles} lock cycles, {cycles*3} isolated deltas, {cycles*2} scrolls, {cycles} right clicks, {cycles} refocus')
    finally:
        (dst/'control').write_text('\n'.join(controls)+'\n')
        stop(client)
        if satellite: satellite.close(stop)
        stop(server)

if __name__=='__main__':
    assert __debug__ and len(sys.argv)==3
    out=Path(sys.argv[1]).resolve(strict=True)
    fixture=Path(sys.argv[2]).resolve(strict=True)
    for driver in ('wayland','x11'):
        with tempfile.TemporaryDirectory(prefix='tux-sdl-',dir='/tmp') as tmp, socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM) as host:
            base=Path(tmp)
            dst=base/'logs'
            dst.mkdir()
            try:
                test(driver,out,dst)
            except Exception:
                if (dst/'stderr').exists():print((dst/'stderr').read_text()[-512:],file=sys.stderr)
                raise
