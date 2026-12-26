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
               APFELKERN_SHM_ONLY='1', TUX_SESSION_DIR=tmp, __GL_SHADER_DISK_CACHE='0',
               QT_QPA_PLATFORM='offscreen')
    host = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    host.bind(tmp+'/capture.sock')
    host.settimeout(2)
    server = subprocess.Popen([sys.argv[1],tmp],env=env)
    client = None
    try:
        wait(lambda:(base/'apfelkern-0').is_socket())
        client = subprocess.Popen([sys.argv[2]],env=env,stdout=subprocess.PIPE)
        wait(lambda:all((base/f'win-{i}.json').is_file() for i in range(1,5)))
        info = lambda i:json.loads((base/f'win-{i}.json').read_bytes())
        a,b,popup = (info(i) for i in range(1,4))
        assert a['title']=='Fixture A' and b['title']=='Fixture B' and b['parent']==1, (a,b)
        assert not a['client_frame'] and not b['client_frame']
        assert a['session']==b['session'] and a['seq']==b['seq']==1
        assert a['width']==b['width']==180 and a['height']==b['height']==110
        assert (base/'win-1.bgra').read_bytes()!=(base/'win-2.bgra').read_bytes()
        sub=info(4)
        assert sub['parent']==2 and sub['subsurface'] and (sub['x'],sub['y'])==(13,17), sub
        assert sub['logical_width']==180 and sub['logical_height']==110,sub
        assert popup['parent']==1 and popup['popup'] and (popup['x'],popup['y'])==(12,23),popup
        with open(base/'input/events','wb',buffering=0) as pipe:
            pipe.write(b'1 focus 1\n1 move 20 22\n')
            data,addr = host.recvfrom(128)
            assert data==f'LOCK {server.pid} 1'.encode(),data
            # No input until the outer F6 controller confirms the correct ID.
            for message in [b'REL 1 6 6',b'ACTIVE 2',b'REL 2 8 9',b'ACTIVE 1',b'REL 1 1.5 -2.25']:
                host.sendto(message,addr)
            wait(lambda:info(1)['title']=='Retitled')
            assert info(1)['seq']==1,info(1)
            host.sendto(b'CANCEL 1',addr)
            host.sendto(b'REL 1 7 7',addr)
            wait(lambda:host.recvfrom(128)[0]==f'UNLOCK {server.pid} 1'.encode())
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
            pipe.write(b'2 close\n')
        output = client.communicate(timeout=3)[0].decode()
        print(output,end='')
        assert output.count('native-frame')>=2
        assert output.count('sent-clipboard')==1 and output.count('received-clipboard')==1
        assert output.count('delta')==1 and 'delta 1.50 -2.25' in output and 'unlocked' in output
        assert 'fullscreen 1184 720' in output and 'close 1' in output
        wait(lambda:not list(base.glob('win-*.json')))
        print('PASS independent toplevels, server decoration negotiation, popup, subsurface, IPC, focus, lock, cancel, title, activation, text clipboard, fullscreen, close')
    finally:
        for p in (client,server):
            if p and p.poll() is None:
                p.terminate()
                p.wait(timeout=2)
        host.close()
    assert server.returncode == 0,server.returncode
