# SPDX-License-Identifier: GPL-3.0-or-later
"""One private lifetime for the filtered filesystem and search index."""
from pathlib import Path
import os,stat,tempfile,subprocess,select,struct,time,contextlib

def private(d,guest=False):
    if d.resolve()!=d:raise ValueError("unexpected alias in service path")
    d.mkdir(mode=0o700,exist_ok=True,parents=True)
    st=d.lstat()
    if not stat.S_ISDIR(st.st_mode) or st.st_uid!=os.getuid() or st.st_mode&0o077:
        raise ValueError("expected private directory")
    if guest:os.setxattr(d,'user.idroid.owner',struct.pack('<II',501,20))
    return d

def stop(p):
    if p and p.poll() is None:
        p.terminate()
        try:p.wait(timeout=5)
        except subprocess.TimeoutExpired:p.kill();p.wait()

class Desktop:
    def __init__(self,bin,root,state,source=None,home=None):
        self.bin=bin;self.root=root
        self.view=self.indexer=None
        self.base=private(state/'linux-desktop')
        self.home=home or str(Path.home())
        self.args=['--home',self.home]
        if source:self.args+=['--source',str(source)]
        run=Path(os.getenv('XDG_RUNTIME_DIR',f'/run/user/{os.getuid()}'))
        self.run=Path(tempfile.mkdtemp(prefix='tux-',dir=run))
        self.mount=private(self.run/'view')
        self.events=self.run/'fs-index.sock'
    def start(self):
        # The kernel also insists on a separate FUSE filesystem and an empty guest mountpoint.
        slot=self.root/'Volumes/Linux'
        if slot.resolve()!=slot or (slot.exists() and (not slot.is_dir() or any(slot.iterdir()))):
            raise ValueError('Linux volume location occupied')
        cache=self.root/'Users/darwin/Library/Caches/Apfelkern'
        private(cache/'LinuxFiles',True)
        inbox=private(cache/'LinuxSearch',True)
        metadata=private(self.base/'metadata')
        # Finder checks for its own UID's bin when the volume first appears.
        # Keep it in the per-user metadata store. Never create it in host /.
        # Refuse aliased or shared paths before offering a writable volume.
        trash=private(metadata/'trash')
        private(trash/'501')
        state=private(self.base/'index')
        # A large Spotlight crawl leaves many live FUSE inode references.
        # Allow less spare Go heap over that set. This is a collection target,
        # not a size limit, and affects only the volume worker.
        volume_env=os.environ.copy()
        volume_env.setdefault('GOGC','40')
        self.view=subprocess.Popen([self.bin/'linux-volume','serve','--mount',self.mount,
              '--state',metadata,'--events',self.events,*self.args],
              env=volume_env,stdin=subprocess.DEVNULL,stdout=subprocess.PIPE,stderr=subprocess.DEVNULL)
        if (not select.select([self.view.stdout],[],[],6)[0] or self.view.stdout.readline()!=b'READY\n'
                or not os.path.ismount(self.mount) or self.view.poll() is not None):
            raise RuntimeError('Linux volume failed to attach')
        self.indexer=subprocess.Popen(['/usr/bin/python3','-IB',self.bin/'linux-search.py',
                '--mount',self.mount,'--state',state,'--ipc',inbox,'--home',self.home,'--events',self.events],
                stdin=subprocess.DEVNULL,stdout=subprocess.DEVNULL)
        return self.mount
    def close(self):
        stop(self.indexer);stop(self.view)
        if self.view:
            self.view.stdout.close()
            with contextlib.suppress(OSError,subprocess.TimeoutExpired):
                subprocess.run([self.bin/'linux-volume','detach','--mount',self.mount,'--pid',str(self.view.pid)],
                            stdin=subprocess.DEVNULL,stderr=subprocess.DEVNULL,timeout=5)
        # Never recursively remove a directory that could be a live mount.
        for p in (self.events,self.run/'capture.sock'):
            with contextlib.suppress(OSError):p.unlink()
        for p in (self.mount,self.run):
            with contextlib.suppress(OSError):p.rmdir()
