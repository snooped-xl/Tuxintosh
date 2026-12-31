# SPDX-License-Identifier: GPL-3.0-or-later
# No real display or clipboard. Test a client plus both private gesture FIFOs.
from pathlib import Path
import os, struct, tempfile, subprocess, sys, time, select, zlib
from urllib.parse import quote

def png():
    def chunk(tag,data):
        return struct.pack('>I',len(data))+tag+data+struct.pack('>I',zlib.crc32(tag+data))
    pixels=(b'\0'+b'\x12\x34\x56\xcc'*800)*600
    return b'\x89PNG\r\n\x1a\n'+chunk(b'IHDR',struct.pack('>IIBBBBB',800,600,8,6,0,0,0))+chunk(b'IDAT',zlib.compress(pixels,0))+chunk(b'IEND',b'')

def send(fd,payload,kind,token=839):
    for pos in range(0,len(payload),4080):
        packet=struct.pack('<IIII4080s',1,token,0x80000000|(kind<<28)|len(payload),pos,payload[pos:pos+4080])
        assert os.write(fd,packet)==4096

def receive(fd,kind,expected):
    result=bytearray()
    while len(result)<len(expected):
        assert select.select([fd],[],[],4)[0], 'no response'
        data=os.read(fd,4096)
        if not data:
            time.sleep(.005)
            continue
        surface,token,tag,pos=struct.unpack_from('<IIII',data)
        assert (surface,token,tag,pos)==(1,702,0x80000000|(kind<<28)|len(expected),len(result))
        result.extend(data[16:16+min(4080,len(expected)-len(result))])
    assert result==expected

def trial(kind,mime,menu):
    with tempfile.TemporaryDirectory(prefix='clip-lab-') as tmp:
        rt=Path(tmp)
        env=dict(PATH=os.environ['PATH'],HOME=tmp,XDG_RUNTIME_DIR=tmp,TUXINTOSH_SHM_ONLY='1',
                 FONTCONFIG_FILE=str(Path(__file__).resolve().with_name("fonts.conf")),
                 TUX_SESSION_DIR=tmp,__GL_SHADER_DISK_CACHE='0',TUX_MAC_ROOT=tmp+'/guest',TUX_LINUX_MOUNT=tmp+'/mount',
                 TUX_TEST_CLIP_MIME=mime)
        (rt/'guest/Users/Shared').mkdir(parents=True)
        (rt/'mount').mkdir()
        if kind==1:
            host=('mañana — 東京 💡\n'*47001).encode()
            guest=host
        elif kind==2:
            host=guest=png()
        else:
            for name in ('A file','日本.txt'):(rt/'guest/Users/Shared'/name).touch()
            host=''.join((rt/'guest/Users/Shared'/n).as_uri()+'\r\n' for n in ('A file','日本.txt')).encode()
            guest=host.replace((rt/'guest').as_uri().encode(),b'file://')
        (rt/'synthetic-copy').write_bytes(host)
        (rt/'synthetic-paste').write_bytes(host)
        client=None
        server=subprocess.Popen([sys.argv[1],tmp],env=env,cwd=rt)
        def wait(check):
            for _ in range(410):
                if check():return
                assert server.poll() is None
                if client:assert client.poll() is None
                time.sleep(.01)
            raise TimeoutError("no focused app response")
        try:
            wait(lambda:(rt/'tuxintosh-0').is_socket())
            client=subprocess.Popen([sys.argv[2]],env=env,cwd=rt,stdout=subprocess.DEVNULL)
            wait(lambda:all((rt/f'win-{n}.json').is_file() for n in (1,2)))
            with (rt/'input/events').open('wb',buffering=0) as ipc:
                outgoing=os.open(rt/'input/clip-out',os.O_RDONLY|os.O_NONBLOCK)
                key=45 if kind==2 else 46
                arm='menu 702 0' if menu else 'copy 702'
                ipc.write(f'1 focus 1\n1 {arm}\n1 key 29 1\n1 key {key} 1\n1 key {key} 0\n1 key 29 0\n'.encode())
                receive(outgoing,kind,guest)
                os.close(outgoing)
                fd=os.open(rt/'input/clip-in',os.O_WRONLY)
                # Drop out-of-order fragments, oversized messages and stale gestures.
                for tag,offset in ((0x90004000,4080),(0xa4000001,0),(0xb0100001,0)):
                    assert os.write(fd,struct.pack('<IIII4080s',1,837,tag,offset,b'x'))==4096
                send(fd,b'oops',2,838)
                ipc.write(b'1 paste 837 0\n1 paste 838 0\n')
                time.sleep(.04)
                assert b'Received' not in (rt/'win-1.json').read_bytes()
                if menu:
                    outgoing=os.open(rt/'input/clip-out',os.O_RDWR|os.O_NONBLOCK)
                    ipc.write(f'1 menu 839 {kind}\n'.encode())
                    # No data request until the focused app chooses paste.
                    assert not select.select([outgoing],[],[],.08)[0]
                    ipc.write(b'1 key 47 1\n1 key 47 0\n')
                    assert select.select([outgoing],[],[],3)[0]
                    assert os.read(outgoing,4096)==struct.pack('<III4084x',1,839,0)
                    os.close(outgoing)
                    send(fd,guest,kind)
                    ipc.write(b'1 deliver 838\n')
                    time.sleep(.04)
                    assert b'Received' not in (rt/'win-1.json').read_bytes()
                    ipc.write(b'1 deliver 839\n')
                else:
                    send(fd,guest,kind)
                    ipc.write(b'1 key 125 1\n1 paste 839 0\n1 key 125 0\n')
                os.close(fd)
                wait(lambda:b'Received' in (rt/'win-1.json').read_bytes())
                # The same app keeps its wl_data_offer handle when it changes focus.
                # The compositor must refuse a second read after that switch.
                ipc.write(b'1 focus 0\n2 focus 1\n2 key 30 1\n2 key 30 0\n')
                wait(lambda:b'Revoked' in (rt/'win-2.json').read_bytes())
                ipc.write(b'2 close\n')
            assert client.wait(timeout=3)==0
            print('PASS','menu' if menu else 'shortcut',mime,len(host),'bytes, both directions, malformed input rejected, old offer revoked')
        finally:
            for child in (client,server):
                if child and child.poll() is None:
                    child.terminate()
                    try:child.wait(2)
                    except subprocess.TimeoutExpired:child.kill();child.wait()
if __name__=='__main__':
    for i,tag in enumerate(('text/plain;charset=utf-8','image/png','text/uri-list'),1):
        for menu in (False,True):trial(i,tag,menu)
