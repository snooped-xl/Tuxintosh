# SPDX-License-Identifier: GPL-3.0-or-later
import json, sys, os, socket, tempfile, subprocess, time, struct, select
from pathlib import Path


def wait(check):
    for _ in range(250):
        if check():
            return
        assert server.poll() is None
        time.sleep(.01)
    raise TimeoutError("compositor test timeout")


with tempfile.TemporaryDirectory(prefix="portal-test-") as tmp:
    base = Path(tmp)
    env = dict(PATH=os.environ['PATH'], HOME=tmp, XDG_RUNTIME_DIR=tmp,
               FONTCONFIG_FILE=str(Path(__file__).resolve().with_name("fonts.conf")),
               TUXINTOSH_SHM_ONLY='1', TUX_SESSION_DIR=tmp, __GL_SHADER_DISK_CACHE='0',
               QT_QPA_PLATFORM='offscreen')
    host = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    host.bind(tmp+'/capture.sock')
    host.settimeout(2)
    server = subprocess.Popen([sys.argv[1],tmp],env=env)
    client = None
    try:
        wait(lambda:(base/'tuxintosh-0').is_socket())
        client = subprocess.Popen([sys.argv[2]],env=env,stdout=subprocess.PIPE)
        wait(lambda:all((base/f'win-{i}.json').is_file() for i in range(1,5)))
        info = lambda i:json.loads((base/f'win-{i}.json').read_bytes())
        a,b,popup = (info(i) for i in range(1,4))
        assert a['title']=='Fixture A' and b['title']=='Fixture B' and b['parent']==1, (a,b)
        assert not a['client_frame'] and not b['client_frame']
        assert a['session']==b['session'] and a['seq']==b['seq']==1
        assert a['width']==b['width']==180 and a['height']==b['height']==110
        for index, area in enumerate((180*110,180*110,60*40,180*110)):
            pixel=bytes((0x22,0x11,index*0x20,0xff if index&1 else 0x80))
            with (base/f'win-{index+1}.bgra').open('rb') as image:
                assert info(index+1)['shm_inode']==str(os.fstat(image.fileno()).st_ino), index
                assert image.read()==pixel*area, index
        print('PASS exact SHM colour, alpha and row packing in four layouts')
        sub=info(4)
        assert sub['parent']==2 and sub['subsurface'] and (sub['x'],sub['y'])==(13,17), sub
        assert sub['logical_width']==180 and sub['logical_height']==110,sub
        assert popup['parent']==1 and popup['popup'] and (popup['x'],popup['y'])==(12,23),popup
        with open(base/'input/events','wb',buffering=0) as pipe:
            # A DMA replay request must never invalidate a SHM publication.
            # After the title update below the sequence must still be one.
            pipe.write(b'1 refresh 0 1\n1 refresh 65536 0\n')
            pipe.write(b'1 focus 1\n1 move 20 22\n')
            data,addr = host.recvfrom(128)
            assert data==f'LOCK {server.pid} 1'.encode(),data
            # No input until the outer F6 controller confirms the correct ID.
            cursor = base/'cursor.json'
            for message in [b'REL 1 6 6',b'ACTIVE 2',b'REL 2 8 9']:
                host.sendto(message,addr)
            assert host.recvfrom(128)[0] == data
            assert not cursor.exists(), 'pending lock hid the pointer'
            for message in [b'ACTIVE 1',b'REL 1 1.5 -2.25']:
                host.sendto(message,addr)
            wait(lambda:info(1)['title']=='Retitled')
            wait(cursor.is_file)
            state = json.loads(cursor.read_bytes())
            assert (state['mode'], state['session'], state['id']) == ('camera', a['session'], 1), state
            assert info(1)['seq']==1,info(1)
            assert info(1)['shm_inode']==a['shm_inode']
            pipe.write(b'1 scroll 1 0 20 22\n1 scroll 0 -1 20 22\n')
            pipe.write(b'1 scroll120 30 -90 20 22\n1 scroll120 0 1 20 22\n')
            # Wait for the client before cancelling on the independent control socket.
            wait(lambda:info(1)['title']=='Scrolled')
            host.sendto(b'CANCEL 1',addr)
            host.sendto(b'REL 1 7 7',addr)
            wait(lambda:host.recvfrom(128)[0]==f'UNLOCK {server.pid} 1'.encode())
            wait(lambda: not cursor.exists())
            print('PASS camera cursor requires confirmed owner and clears on capture cancellation')
            pipe.write(b'1 scroll -1 0 20 22\n1 scroll 0 1 20 22\n')
            pipe.write(b'1 scroll120 -30 90 20 22\n1 scroll120 0 -1 20 22\n')
            pipe.write(b'1 scroll120 0 2401 20 22\n1 scroll 0 -21 20 22\n1 scroll 0 0 20 22\n')
            copy = os.open(base/'input/clip-out',os.O_RDONLY|os.O_NONBLOCK)
            pipe.write(b'1 copy 308\n1 key 29 1\n1 key 46 1\n1 key 46 0\n1 key 29 0\n')
            assert select.select([copy],[],[],2)[0],"no copy response"
            packet = os.read(copy,4096)
            os.close(copy)
            assert struct.unpack_from('<III',packet)==(1,308,12) and packet[12:24]==b'fixture-copy'
            wait(lambda:info(2)['raise']==1)
            with open(base/'input/clip-in','wb',buffering=0) as paste:
                paste.write(struct.pack('<III4084s',1,319,13,b'fixture-paste'))
                pipe.write(b'1 paste 319 0\n')
                wait(lambda:info(1)['title']=='Pasted')
            pipe.write(b'1 focus 0\n2 focus 1\n2 fullscreen 1\n')
            wait(lambda:info(2)['fullscreen'])
            # A late resize from the decorated AppKit window must not
            # invalidate the swapchain while entering fullscreen.
            pipe.write(b'2 resize 1184 658\n2 close\n')
        output = client.communicate(timeout=3)[0].decode()
        print(output,end='')
        assert [o for o in output.splitlines() if o.startswith('axis ') or o=='unlocked']==[
            'axis 1 -10.000','axis 0 10.000','axis 1 -2.500','axis 0 7.500','axis 0 -0.082',
            'unlocked',
            'axis 1 10.000','axis 0 -10.000','axis 1 2.500','axis 0 -7.500','axis 0 0.082'],output
        print('PASS Wayland both axes with and without pointer lock, v120, bounds')
        assert output.count('native-frame')>=2
        assert output.count('sent-clipboard')==1 and output.count('received-clipboard')==1
        assert output.count('delta')==1 and 'delta 1.50 -2.25' in output and 'unlocked' in output
        assert 'fullscreen 1184 720' in output and 'close 1' in output
        assert 'fullscreen 1184 658' not in output
        wait(lambda:not list(base.glob('win-*.json')))
        print('PASS independent toplevels, server decoration negotiation, popup, subsurface, IPC, focus, lock, cancel, title, activation, text clipboard, fullscreen, close')
    finally:
        for p in (client,server):
            if p and p.poll() is None:
                p.terminate()
                p.wait(timeout=2)
        host.close()
    assert server.returncode == 0,server.returncode
