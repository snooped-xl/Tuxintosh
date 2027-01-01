# SPDX-License-Identifier: GPL-3.0-or-later
"""Attach opted-in playback to this desktop's Core Audio feed."""
import contextlib
import fcntl
import os
from pathlib import Path
import secrets
import select
import stat
import struct
import subprocess
import tempfile
import time

class Playback:
    def __init__(self, box):
        self.box=Path(box)
        self.name='tux.playback.'+secrets.token_hex(16)
        self.direct=os.environ.get('TUX_LINUX_AUDIO_DIRECT','0')!='0'
        self.proc=None
        self.config=None
        self.route=None
        self.ok=False
        self.retry=self.due=0

    def _config(self,env,host):
        # No global target.object in PIPEWIRE_PROPS: it would also affect
        # microphones. The extra rule applies to default playback only.
        if any(env.get(k) for k in ('PIPEWIRE_CONFIG_DIR','PIPEWIRE_CONFIG_NAME','PIPEWIRE_CONFIG_PREFIX',
                    'PIPEWIRE_NO_CONFIG','PIPEWIRE_NODE','FLATPAK_ID','SNAP','STEAM_RUNTIME','STEAM_COMPAT_DATA_PATH')):
            return
        if 'target.object' in env.get('PIPEWIRE_PROPS','') or 'node.target' in env.get('PIPEWIRE_PROPS',''):return
        default=Path('/usr/share/pipewire/client.conf')
        if not default.is_file() or not env.get('HOME'):return
        def has_override(path):
            if not path.exists():
                return False
            if path.is_dir():
                try:
                    with os.scandir(path) as entries:
                        return any(entry.name.endswith('.conf') for entry in entries)
                except OSError:
                    return True
            return True
        home=Path(env.get('XDG_CONFIG_HOME') or (Path(env['HOME'])/'.config'))
        for folder in (home/'pipewire',Path('/etc/pipewire')):
            if has_override(folder/'client.conf') or has_override(folder/'client.conf.d'):return
        if has_override(default.with_suffix('.conf.d')):return
        if not self.config:
            rt=Path(host['XDG_RUNTIME_DIR'])
            st=rt.lstat()
            if not stat.S_ISDIR(st.st_mode) or st.st_uid!=os.getuid() or st.st_mode&0o077:return
            self.config=Path(tempfile.mkdtemp(prefix='tux-pw-',dir=rt))
            (self.config/'client.conf').symlink_to(default)
            rules=self.config/'client.conf.d'
            rules.mkdir(mode=0o700)
            # A client which explicitly selects a device keeps that selection.
            (rules/'99-playback.conf').write_text(
                'stream.rules = [{ matches = [{ media.class = "Stream/Output/Audio" '
                'target.object = null node.target = null node.virtual = !true }] '
                'actions = { update-props = { target.object = "'+self.name+'" } } }]\n')
        if (self.config/'client.conf.d/99-playback.conf').is_file():
            env['PIPEWIRE_CONFIG_NAME']=str(self.config/'client.conf')

    def _ready(self):
        root=self.box.lstat()
        if not stat.S_ISDIR(root.st_mode) or root.st_uid!=os.getuid() or root.st_mode&0o077:return None
        if self.box.resolve()!=self.box:return None
        ready=self.box/'playback-ready'
        st=ready.lstat()
        if not stat.S_ISREG(st.st_mode) or st.st_uid!=os.getuid() or st.st_mode&0o077 or st.st_nlink!=1:return None
        fd=os.open(ready,os.O_RDONLY|os.O_NONBLOCK|os.O_CLOEXEC|os.O_NOFOLLOW)
        try:
            if not os.path.samestat(st,os.fstat(fd)) or os.read(fd,8)!=b'v1\n':return None
        finally:os.close(fd)
        pipe=(self.box/'playback').lstat()
        if not stat.S_ISFIFO(pipe.st_mode) or pipe.st_uid!=os.getuid() or pipe.st_nlink!=1 or pipe.st_mode&0o077:return None
        return pipe

    def _start(self,host,pipe):
        rt=host.get('XDG_RUNTIME_DIR')
        if not rt or not (Path(rt)/'pipewire-0').is_socket():return
        fd=os.open(self.box/'playback',os.O_WRONLY|os.O_NONBLOCK|os.O_CLOEXEC|os.O_NOFOLLOW)
        try:
            if not os.path.samestat(pipe,os.fstat(fd)):return
            # Never grow the shared queue. On large pipes, bound stale data
            # to ~43ms and retain room for a 1024-frame stereo quantum.
            if fcntl.fcntl(fd,fcntl.F_GETPIPE_SZ)>16384:
                with contextlib.suppress(OSError):fcntl.fcntl(fd,fcntl.F_SETPIPE_SZ,16384)
            self.proc=subprocess.Popen([Path(__file__).with_name('playback-pw'),self.name,str(fd)],
                    pass_fds=(fd,),stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.DEVNULL,
                    env=host,start_new_session=True,bufsize=0)
            self.route=pipe
        finally:os.close(fd)

    def _stop(self):
        p,self.proc=self.proc,None
        self.route=None
        self.ok=False
        if p:
            p.stdin.close()
            try:p.wait(.18)
            except subprocess.TimeoutExpired:
                p.terminate()
                try:p.wait(.12)
                except subprocess.TimeoutExpired:p.kill();p.wait()
            p.stdout.close()

    def _poll(self,seconds):
        p=self.proc
        if p is not None and not self.ok and select.select([p.stdout],[],[],seconds)[0]:
            self.ok=os.read(p.stdout.fileno(),1)==b'1' and p.poll() is None

    def tick(self,host):
        if host is None or self.direct:return
        host['TUX_PLAYBACK_SINK']=self.name
        self._tick(host)

    def _tick(self,host):
        now=time.monotonic()
        if now<self.due:return
        self.due=now+.25
        try:
            ready=self._ready()
        except (OSError,ValueError,RuntimeError):ready=None
        if self.proc and (self.proc.poll() is not None or not ready or not os.path.samestat(self.route,ready)):
            self._stop()
            self.retry=now+1
        if not ready:return
        try:
            if self.proc is None and now>=self.retry:
                self.retry=now+2
                self._start(host,ready)
            self._poll(0)
        except (OSError,subprocess.SubprocessError,ValueError):
            self._stop()

    def prepare(self,env,host,native=True):
        if self.direct:return
        self.due=0
        self.tick(host)
        try:
            self._poll(.18)
            if not self.ok:return
            if not env.get('PULSE_SINK') and (not env.get('PULSE_SERVER') or env['PULSE_SERVER'].startswith(('unix:','/'))):
                env['PULSE_SINK']=self.name
            if native:self._config(env,host)
        except (OSError,KeyError,RuntimeError,ValueError):pass

    def suspend(self):
        # A live client retains its sink name and config across bridge restarts.
        self._stop()
        self.retry=self.due=0

    def close(self):
        self.suspend()
        if self.config:
            d=self.config
            self.config=None
            with contextlib.suppress(OSError):
                (d/'client.conf.d/99-playback.conf').unlink(missing_ok=True)
                (d/'client.conf.d').rmdir()
                (d/'client.conf').unlink(missing_ok=True)
                d.rmdir()


class WindowPlayback(Playback):
    """One producer per launch. Reopening a Mac wrapper replaces the FIFO, not its sink name."""
    def __init__(self, portal, pid):
        super().__init__(Path(portal)/'audio')
        self.endpoint=None
        self.reader=None
        self.publish(pid)

    def publish(self,pid):
        if not isinstance(pid,int) or not 1<pid<=2147483647:
            raise ValueError('invalid window owner')
        parent=self.box.parent
        if parent.resolve()!=parent or parent.lstat().st_uid!=os.getuid():
            raise ValueError('unexpected portal')
        self.retire()
        # Only the private reader directory is writable by the Mac user.
        # The portal root and producer-owned window metadata remain read-only.
        self.box.mkdir(mode=0o700)
        d=os.open(self.box,os.O_RDONLY|os.O_NOFOLLOW|os.O_DIRECTORY|os.O_CLOEXEC)
        try:
            self.endpoint=os.fstat(d)
            owner=struct.pack('<II',501,20)
            os.fchmod(d,0o700)
            os.setxattr(d,'user.idroid.owner',owner)
            os.mkfifo('playback',0o600,dir_fd=d)
            tmp='.active-'+secrets.token_hex(8)
            fd=os.open(tmp,os.O_WRONLY|os.O_EXCL|os.O_CLOEXEC|os.O_CREAT|os.O_NOFOLLOW,0o600,dir_fd=d)
            try:
                with os.fdopen(fd,'wb') as out:
                    os.setxattr(fd,'user.idroid.owner',owner)
                    out.write(f'{pid}\n'.encode('ascii'))
                os.replace(tmp,'active',src_dir_fd=d,dst_dir_fd=d)
            except Exception:
                # Unlink only the exclusive stage we just created, via its
                # pinned directory. A leftover stage would prevent republish.
                with contextlib.suppress(OSError):os.unlink(tmp,dir_fd=d)
                raise
            self.reader=pid
        except Exception:
            self.retire()
            raise
        finally:
            os.close(d)

    def retire(self):
        self.suspend()
        self.reader=None
        endpoint,self.endpoint=self.endpoint,None
        if endpoint is None:return
        with contextlib.suppress(OSError):
            d=os.open(self.box,os.O_RDONLY|os.O_NOFOLLOW|os.O_DIRECTORY|os.O_CLOEXEC)
            try:
                if not os.path.samestat(os.fstat(d),endpoint):return
                for name in ('active','playback-ready','playback','.playback-stage'):
                    with contextlib.suppress(FileNotFoundError):os.unlink(name,dir_fd=d)
            finally:os.close(d)
            if os.path.samestat(self.box.lstat(),endpoint):self.box.rmdir()

    def _ready(self):
        if not self.endpoint or not os.path.samestat(self.box.lstat(),self.endpoint):return None
        fd=os.open(self.box/'active',os.O_RDONLY|os.O_NOFOLLOW|os.O_CLOEXEC|os.O_NONBLOCK)
        try:
            st=os.fstat(fd)
            if (not stat.S_ISREG(st.st_mode) or st.st_uid!=os.getuid() or st.st_nlink!=1 or
                stat.S_IMODE(st.st_mode)!=0o600 or os.read(fd,32)!=f'{self.reader}\n'.encode('ascii')):
                return None
        finally:os.close(fd)
        return super()._ready()

    def tick(self,host):
        # Do not replace TuxBridge's shared route in the worker environment.
        if host is not None and self.reader is not None:self._tick(host)

    def acquire(self,env,host,native):
        # SurfaceHost starts during compositor setup. Give a late reader a
        # bounded grace period without waiting on older or broken endpoints.
        until=time.monotonic()+.45
        while True:
            self.due=0
            self.tick(host)
            if self.proc or time.monotonic()>=until:break
            time.sleep(.01)
        self.prepare(env,host,native)
        return self.ok and (env.get('PULSE_SINK')==self.name or
            (self.config is not None and env.get('PIPEWIRE_CONFIG_NAME')==str(self.config/'client.conf')))

    def close(self):
        self.retire()
        super().close()
