# SPDX-License-Identifier: GPL-3.0-or-later
"""Private one-login mailbox and the Apple screenshot shortcut pipe."""
import contextlib,hashlib,os,runpy,stat,struct,tempfile
from pathlib import Path
FILES=('active','capture','playback','playback-ready','.playback-stage','tray-events','tray.json','.tray-stage','sound.json','.sound-stage','host-sound.json','host-mixer','host-hud.json','.hud-stage','share','to-guest','to-host','.write-host','.read-host','.read-guest')
def trusted(p):
    return p.is_dir() and p==p.resolve() and p.stat().st_uid==os.getuid()

APP='Tuxintosh Screenshot.app'
APP_FILES={'Contents/Info.plist':0o644,'Contents/MacOS/TuxintoshScreenshot':0o755}
APP_OWNER=struct.pack('<II',0,0)
APP_MARKER='user.tuxintosh.screenshot'
SCREENSHOT_SOURCE='/System/Applications/Utilities/Screenshot.app/Contents/MacOS/Screenshot'
SCREENSHOT_TARGET='/Applications/Tuxintosh Screenshot.app/Contents/MacOS/TuxintoshScreenshot'

def install_exec_alias(root,source,target):
    """Add one app executable alias, preserving other host-managed entries."""
    parent=root/'Library/Application Support/Apfelkern'
    parent.mkdir(mode=0o755,parents=True,exist_ok=True)
    if not trusted(parent) or parent.stat().st_mode&0o022:
        raise ValueError('untrusted alias location')
    path=parent/'exec-aliases'
    entries={}
    if path.exists() or path.is_symlink():
        st=path.lstat()
        if (not stat.S_ISREG(st.st_mode) or st.st_nlink!=1 or st.st_uid!=os.getuid()
                or st.st_size>65536):
            raise ValueError('unexpected exec alias manifest')
        for line in path.read_text(encoding='utf-8').splitlines():
            if '\t' in line:
                src,dst=line.split('\t',1)
                entries[src]=dst
    entries[source]=target
    data=''.join(f'{src}\t{dst}\n' for src,dst in sorted(entries.items())).encode('utf-8')
    if path.is_file() and not path.is_symlink() and path.read_bytes()==data:return
    with tempfile.NamedTemporaryFile(dir=parent,prefix='.aliases-',delete=False) as f:
        tmp=Path(f.name)
        try:
            f.write(data);f.flush()
            os.fchmod(f.fileno(),0o644)
            os.setxattr(f.fileno(),'user.idroid.owner',APP_OWNER)
            os.fsync(f.fileno())
            os.replace(tmp,path)
        finally:tmp.unlink(missing_ok=True)

def app_data(app):
    for directory in (app,app/'Contents',app/'Contents/MacOS'):
        if not trusted(directory) or directory.stat().st_mode&0o022:
            raise ValueError('unexpected screenshot bundle location')
    data={}
    for name in APP_FILES:
        p=app/name
        st=p.lstat()
        if not stat.S_ISREG(st.st_mode) or st.st_nlink!=1 or st.st_uid!=os.getuid() or not 0<st.st_size<=1024*1024:
            raise ValueError('unexpected screenshot helper')
        data[name]=p.read_bytes()
    return data

def install_screenshot(root,source):
    """Install only the named signed application. No privacy or user settings."""
    import plistlib
    image=source.parent/APP
    data=app_data(image)
    info=plistlib.loads(data['Contents/Info.plist'])
    if (info.get('CFBundleIdentifier')!='org.tuxintosh.Screenshot' or
            info.get('CFBundleExecutable')!='TuxintoshScreenshot' or
            not data['Contents/MacOS/TuxintoshScreenshot'].startswith(b'\xcf\xfa\xed\xfe')):
        raise ValueError('invalid screenshot bundle')
    apps=root/'Applications'
    apps.mkdir(mode=0o755,exist_ok=True)
    if not trusted(apps):raise ValueError('unexpected Applications location')
    app=apps/APP
    existing=app.exists() or app.is_symlink()
    install_exec_alias(root,SCREENSHOT_SOURCE,SCREENSHOT_TARGET)
    if existing:
        previous=app_data(app)
        for name,content in previous.items():
            if os.getxattr(app/name,APP_MARKER)!=hashlib.sha256(content).digest():
                raise ValueError('modified screenshot app')
        if previous==data and os.access(app/'Contents/MacOS/TuxintoshScreenshot',os.X_OK):return
    with tempfile.TemporaryDirectory(prefix='.screenshot-',dir=apps) as td:
        stage=Path(td)/APP
        for folder in (stage,stage/'Contents',stage/'Contents/MacOS'):
            folder.mkdir()
            folder.chmod(0o755)
            os.setxattr(folder,'user.idroid.owner',APP_OWNER)
        for name,mode in APP_FILES.items():
            p=stage/name
            p.write_bytes(data[name])
            p.chmod(mode)
            os.setxattr(p,'user.idroid.owner',APP_OWNER)
            os.setxattr(p,APP_MARKER,hashlib.sha256(data[name]).digest())
        if not existing:
            stage.rename(app)
        else:
            # Preserve files and metadata Finder may add to the bundle.
            if app_data(app)!=previous:raise ValueError('screenshot app changed during upgrade')
            for name in APP_FILES:
                os.replace(stage/name,app/name)


def install_agent(root,source):
    parent=root/'Library/Application Support/Apfelkern'
    if not trusted(parent) or parent.stat().st_mode&0o022:raise ValueError('untrusted helper location')
    dest=parent/'TuxBridge'
    if not source.is_file() or source.is_symlink():raise ValueError('missing guest bridge')
    data=source.read_bytes()
    if not data.startswith(b'\xcf\xfa\xed\xfe') or len(data)>4*1024*1024:raise ValueError('invalid guest helper')
    if dest.exists() or dest.is_symlink():
        if dest.is_symlink() or not dest.is_file() or dest.stat().st_uid!=os.getuid() or dest.stat().st_size>4*1024*1024:
            raise ValueError('refusing unmanaged guest helper')
        previous=dest.read_bytes()
        if previous==data and os.access(dest,os.X_OK):return
        if os.getxattr(dest,'user.tuxintosh.bridge')!=hashlib.sha256(previous).digest():
            raise ValueError('modified guest helper')
    with tempfile.NamedTemporaryFile(dir=parent,prefix='.bridge-',delete=False) as f:
        tmp=Path(f.name)
        try:
            f.write(data);f.flush()
            os.fchmod(f.fileno(),0o755)
            os.setxattr(f.fileno(),'user.idroid.owner',struct.pack('<II',0,0))
            os.setxattr(f.fileno(),'user.tuxintosh.bridge',hashlib.sha256(data).digest())
            os.fsync(f.fileno())
            os.replace(tmp,dest)
        finally:tmp.unlink(missing_ok=True)

# Match the installed, pre-update Intel Spotlight pair exactly. This overlay
# is scoped to a Mac boot, just like the selected audio driver. A new build
# installed from source already has its own pair and skips the overlay.
@contextlib.contextmanager
def selected_index(root,helper):
    library=root/'Library'
    driver=helper.parent.parent/'driver'
    specs=(
        ('TuxMetadata',library/'TuxMetadata','dc6ca9695cd325610b09b6e3a649c8c70b9fce42960cfa782c2167919f39c11a'),
        ('TuxIndex.app/Contents/MacOS/TuxIndex',library/'Application Support/Apfelkern/TuxIndex.app/Contents/MacOS/TuxIndex','ef1a16718c96ca885d37e84f43f67f3879e5518e686782694cdb861fad3f682c'),
    )
    def read(path):
        s=path.lstat()
        if (not stat.S_ISREG(s.st_mode) or s.st_uid!=os.getuid() or s.st_nlink!=1 or
            path!=path.resolve() or s.st_mode&0o022 or not s.st_mode&0o100 or
            not 4096<=s.st_size<=2**21): raise ValueError('unmanaged search component')
        data=path.read_bytes()
        if not data.startswith(b'\xcf\xfa\xed\xfe\x07\0\0\x01'):raise ValueError('invalid search component')
        return data
    def write(path,before,data):
        with tempfile.NamedTemporaryFile(dir=path.parent,prefix='.search-',delete=False) as f:
            tmp=Path(f.name)
            try:
                f.write(data);f.flush()
                os.fchmod(f.fileno(),0o755)
                for key in os.listxattr(path):
                    if key.startswith('user.'):os.setxattr(f.fileno(),key,os.getxattr(path,key))
                os.fsync(f.fileno())
                if read(path)!=before:raise ValueError('search component changed during startup')
                os.replace(tmp,path)
            finally:tmp.unlink(missing_ok=True)
    plan=[];applied=[]
    def restore():
        while applied:
            path,old,new=applied.pop()
            with contextlib.suppress(OSError,ValueError):write(path,new,old)
    try:
        if all(dst.is_file() for _,dst,_ in specs):
            for rel,path,digest in specs:
                old=read(path);new=read(driver/rel)
                if old==new:continue
                if hashlib.sha256(old).hexdigest()!=digest:raise ValueError('local changes')
                plan.append((path,old,new))
            for row in plan:
                write(*row);applied.append(row)
    except (OSError,ValueError):
        restore()
        print('Tuxintosh kept the existing Spotlight components.',flush=True)
    try:yield
    finally:restore()

@contextlib.contextmanager
def bridge(root,helper,env):
    if not trusted(root):raise ValueError('unexpected Mac root')
    install_screenshot(root,helper)
    install_agent(root,helper)
    box=root/'Users/darwin/Library/Caches/Apfelkern/TuxBridge'
    if box.resolve()!=box:raise ValueError('unexpected clipboard directory')
    box.mkdir(mode=0o700,parents=True,exist_ok=True)
    if not trusted(box) or box.stat().st_mode&0o077:raise ValueError('insecure clipboard directory')
    d=os.open(box,os.O_RDONLY|os.O_DIRECTORY|os.O_CLOEXEC|os.O_NOFOLLOW)
    def clean():
        for name in FILES:
            with contextlib.suppress(FileNotFoundError):os.unlink(name,dir_fd=d)
    try:
        os.setxattr(d,'user.idroid.owner',struct.pack('<II',501,20))
        clean()
        os.mkfifo('capture',0o600,dir_fd=d)
        os.mkfifo('playback',0o600,dir_fd=d)
        os.mkfifo('tray-events',0o600,dir_fd=d)
        fd=os.open('active',os.O_CREAT|os.O_EXCL|os.O_NOFOLLOW|os.O_WRONLY,0o600,dir_fd=d)
        try:os.setxattr(fd,'user.idroid.owner',struct.pack('<II',501,20))
        finally:os.close(fd)
        env.update(TUX_BRIDGE_DIR=str(box),TUX_MAC_ROOT=str(root),TUX_CAPTURE_PIPE=str(box/'capture'))
        # The caller holds the boot lock until the last Mac process exits.
        # Use only release files adjacent to this script, never a guest path.
        services = runpy.run_path(str(Path(__file__).resolve().with_name("cloud_start.py")))
        with services["selected_events"](root), selected_index(root,helper):
            yield
    finally:
        try:clean()
        finally:os.close(d)
