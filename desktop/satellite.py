# SPDX-License-Identifier: GPL-3.0-or-later
"""One on-demand, private XWayland server per managed Wayland display."""
from pathlib import Path
import os,socket,stat,secrets,select,subprocess
class Satellite:
    def __init__(self,binary,env):
        self.process=None;self.listener=None;self.binary=binary;self.path=None
        self.env=dict(env,WAYLAND_DISPLAY='apfelkern-0',RUST_LOG='warn',_JAVA_AWT_WM_NONREPARENTING='1')
        for k in ('TUX_SESSION_DIR','APFELKERN_GPU_SOCKET','DISPLAY','XAUTHORITY','WAYLAND_SOCKET'):self.env.pop(k,None)
        parent=Path('/tmp/.X11-unix')
        if not binary.is_file() or not (parent.is_dir() and parent.resolve()==parent and parent.stat().st_mode&stat.S_ISVTX):return
        for _ in range(16):
            n=secrets.randbelow(40000)+10000
            path=parent/f'X{n}'
            if Path('/tmp/.X%d-lock'%n).exists():continue
            s=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM)
            try:
                try:s.bind(str(path))
                except OSError:s.close();continue
                path.chmod(0o600);self.ino=path.lstat().st_ino
                s.listen(32);self.path=path;self.listener=s;self.display=f':{n}'
                return
            except OSError:
                s.close()
                try:path.unlink()
                except OSError:pass
    def poll(self):
        if self.listener is None:return
        if not select.select([self.listener],[],[],0)[0]:return
        fd=self.listener.fileno()
        try:
            self.process=subprocess.Popen([self.binary,self.display,'-listenfd',str(fd)],env=self.env,
                   pass_fds=(fd,),start_new_session=True,stdin=subprocess.DEVNULL,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
        finally:self.listener.close();self.listener=None
    def close(self,stop):
        if self.listener is not None:self.listener.close();self.listener=None
        if self.process:stop(self.process,grace=1.5);self.process=None
        if self.path:
            try:
                if self.path.lstat().st_ino==self.ino:self.path.unlink()
            except OSError:pass
            self.path=None
