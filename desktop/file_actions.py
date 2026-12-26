# SPDX-License-Identifier: GPL-3.0-or-later
"""Typed Linux Files requests. No shell, system installer, or credential transport."""
import hashlib,json,mimetypes,os,re,secrets,shutil,socket,stat,struct,subprocess,tempfile,time,unicodedata
from pathlib import Path

VOLUME='/Volumes/Linux'
SUPPORT='/Library/Application Support/Apfelkern/LinuxApps'
ID=re.compile(r'[a-f0-9]{8}-(?:[a-f0-9]{4}-){3}[a-f0-9]{12}')
class Refused(ValueError):pass

def require(ok,why='The file or folder is unavailable.'):
    if not ok:raise Refused(why)

def project(p):
    require(isinstance(p,str) and (p==VOLUME or p.startswith(VOLUME+'/')) and len(os.fsencode(p))<4096)
    require(str(Path(p))==p and '..' not in Path(p).parts and not any(unicodedata.category(c) in ('Cc','Cf','Cs') for c in p))
    return p[len(VOLUME):] or '/'

def safeRead(path,cap):
    fd=os.open(path,os.O_RDONLY|os.O_NOFOLLOW|os.O_NONBLOCK|os.O_CLOEXEC)
    try:
        s=os.fstat(fd)
        require(s.st_uid==os.getuid() and s.st_nlink==1 and stat.S_ISREG(s.st_mode) and 0<s.st_size<=cap)
        return os.read(fd,cap)
    finally:os.close(fd)

def identity(info):
    return hashlib.sha256(json.dumps(info,sort_keys=True).encode()).hexdigest()

def confirmedFD(info):
    fd=os.open(info['path'],os.O_RDONLY|os.O_CLOEXEC|os.O_NOFOLLOW|os.O_NONBLOCK)
    try:
        s=os.fstat(fd)
        require(stat.S_ISREG(s.st_mode) and s.st_nlink==1 and
                [s.st_dev,s.st_ino,s.st_ctime_ns,s.st_mtime_ns,s.st_size,s.st_mode&0o7777]==
                [info[k] for k in ('dev','ino','ctime_ns','mtime_ns','size','mode')],'The file changed. Choose it again.')
        return fd
    except BaseException:os.close(fd);raise

def mimeOf(p):
    ext=Path(p).suffix.casefold()
    if ext=='.deb':return 'application/vnd.debian.binary-package'
    if ext=='.appimage':return 'application/x-appimage'
    # Only filename data goes into the MIME lookup. Never load code from a selected file.
    typ=mimetypes.guess_type(p,strict=False)[0]
    return typ or ('text/plain' if ext in ('.md','.rs','.cpp','.go','.c','.swift','.json','.toml','.conf') else 'application/octet-stream')

def compatible(meta,mime):
    # File codes must be distinct arguments. No terminal or interpreted shell command.
    if meta.get('terminal') or not re.search(r'(?:^|\s)%[fFuU](?:$|\s)',meta['exec']):return False
    if re.search(r'(^|[ /\t])(sudo|pkexec|su|xterm|kitty|env|bash|sh|zsh|fish|python[0-9.]*|perl|ruby|xdg-open|gio)(?:\s|$)',meta['exec']):return False
    types=meta.get('mime','').split(';')
    return mime in types or (mime.startswith('text/') and 'text/plain' in types)

def release():
    path=os.getenv('TUX_SESSION_DIR')
    if not path:return
    with socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM) as s:
        try:s.sendto(b'RELEASE',path+'/capture.sock')
        except OSError:pass

class Actions:
    def __init__(self,manager,api,args=()):
        self.m=manager;self.api=api;self.args=list(args)
        self.bin=api['HERE']
        self.ipc=manager.root/'Users/darwin/Library/Caches/Apfelkern/LinuxFiles'
        self.pending=None;self.staged={};self.last=0;self.notices=set()
        require(self.ipc.resolve()==self.ipc and self.ipc.is_dir() and self.ipc.stat().st_uid==os.getuid() and not self.ipc.stat().st_mode&0o077)
        self.directory=os.open(self.ipc,os.O_DIRECTORY|os.O_NOFOLLOW|os.O_CLOEXEC)
        self.spool=Path('/proc/self/fd')/str(self.directory)
        for item in self.spool.iterdir():
            if ID.fullmatch(item.stem) and item.suffix in ('.request','.reply'):
                try:item.unlink()
                except OSError:pass
        self.write('home',(VOLUME+str(Path.home())).encode())
        self.catalog=api['scan_desktop_entries']()
    def write(self,name,data):
        self.api['atomic_write'](self.spool/name,data,0o600)
        self.api['set_guest_owner'](self.spool/name)
    def reply(self,token,msg):
        self.write(token+'.reply',json.dumps(msg,ensure_ascii=False).encode())
    def resolve(self,p):
        r=subprocess.run([self.bin/'linux-volume','resolve','--path',project(p),*self.args],capture_output=True,timeout=3)
        require(r.returncode==0 and len(r.stdout)<16384,'Linux denied access or the item moved. Select it again in Finder.')
        return json.loads(r.stdout)
    def details(self,info):
        name=info['path'];folder=info['kind']=='directory';mime='inode/directory' if folder else mimeOf(name)
        apps=[];executable=False
        if not folder:
            if info['mode']&0o111 and not info['mode']&0o7000 and not info['noexec'] and not name.lower().endswith(('.deb','.desktop','.rpm')):
                try:
                    fd=confirmedFD(info)
                    try:executable=os.read(fd,4).startswith((b'#!',b'\x7fELF')) and os.access(name,os.X_OK)
                    finally:os.close(fd)
                except (OSError,ValueError):pass
            apps=[dict(id=k,name='Linux  ·  '+v['name'][:100]) for k,v in self.catalog.items() if len(k)<160 and compatible(v,mime)]
            apps=sorted(apps,key=lambda row:row['name'].casefold())[:60]
        return {**{k:info[k] for k in ('kind','size','uid','gid','mode','noexec')},
                'mime':mime,'runnable':executable,'owned':info['uid']==os.getuid(),'identity':identity(info),'apps':apps}
    def stage(self,meta,info,p):
        require(len(self.staged)<32 and len(self.m.instances)<64,'Too many Linux windows are pending.')
        ident=str(1_000_000_000+secrets.randbelow(1_000_000_000))
        while ident in self.m.by_id or ident in self.staged or ident in self.m.instances:
            ident=str(1_000_000_000+secrets.randbelow(1_000_000_000))
        key=meta['desktop_id'];item=self.m.apps.get(key,{})
        icon=None
        if item.get('bundle') and Path(item['bundle']).name==item['bundle']:
            try:icon=safeRead(self.m.apps_dir/item['bundle']/'Contents/Resources/AppIcon.icns',12*1024*1024)
            except (OSError,ValueError):pass
        if not icon:icon=self.api['render_icns'](self.api['IconIndex'](),'',meta['name'])
        meta=dict(meta,desktop_id='file-'+ident,_original=key,_identity=identity(info),_projected=p)
        meta.setdefault('desktop_path','')
        directory=Path(tempfile.mkdtemp(prefix='Launch-',dir=self.m.support));directory.chmod(0o755)
        try:
            name=re.sub(r'[/:\x00-\x1f]','_',meta['name'])[:48].strip('. ') or 'Linux'
            bundle=directory/(name+'.app')
            self.api['write_bundle'](bundle,meta,int(ident),(self.api['PORTAL']/'SurfaceHost').read_bytes(),icon)
            self.staged[ident]=(meta,directory,time.monotonic()+40)
            return {'bundle':SUPPORT+'/'+directory.name+'/'+bundle.name}
        except BaseException:shutil.rmtree(directory);raise
    def get(self,ident):
        if ident not in self.staged:return None
        meta,d,t=self.staged[ident]
        require(t>=time.monotonic(),'The launch request expired.')
        return meta
    def validate(self,meta):
        if '_projected' not in meta:return
        info=self.resolve(meta['_projected'])
        require(identity(info)==meta['_identity'] or (info['kind']=='directory' and info['path']==meta['path']),
                'This file changed. Choose it again.')
        return info
    def handle(self,token,req):
        require(isinstance(req,dict) and set(req)=={'action','path','handler'} and all(isinstance(s,str) for s in req.values()))
        action,p,handler=req['action'],req['path'],req['handler']
        require(action in ('info','enable','disable','terminal','handler','run','package') and len(handler)<=200)
        info=self.resolve(p);path=Path(info['path']);kind=info['kind']
        if action=='info':return self.details(info)
        if action in ('enable','disable'):
            require(handler==identity(info) and kind=='file' and info['uid']==os.getuid() and
                    path.suffix.casefold() not in ('.deb','.desktop','.rpm') and not info['mode']&0o7000,
                    'Only the owner can change the executable switch on an ordinary file.')
            fd=confirmedFD(info)
            try:
                mode=info['mode'] | 0o100 if action=='enable' else info['mode'] & ~0o100
                os.fchmod(fd,mode)
                require(os.fstat(fd).st_mode&0o777==mode,'The permission change did not stick.')
            finally:os.close(fd)
            return {'mode':mode}
        if action=='terminal':
            require(kind=='directory' and os.access(path,os.X_OK))
            meta=dict(name='kitty',desktop_id='kitty',exec='/usr/bin/kitty',path=str(path),terminal=False,icon='kitty',
                      _argv=['/usr/bin/kitty','-o','linux_display_server=wayland','-o','hide_window_decorations=yes','-d',str(path)])
        elif action=='package':
            require(kind=='file' and path.suffix.casefold()=='.deb','Select a Debian package.')
            release()
            meta=dict(name='COSMIC Store',desktop_id='com.system76.CosmicStore',exec='/usr/bin/cosmic-store',terminal=False,
                      icon='com.system76.CosmicStore',_argv=['/usr/bin/cosmic-store',path.as_uri()])
        elif action=='handler':
            require(kind=='file' and handler in self.catalog and compatible(self.catalog[handler],mimeOf(str(path))),
                    'This Linux application cannot open that file type.')
            meta=dict(self.catalog[handler],_file=str(path))
        else:
            require(self.pending is None,'Finish the previous Linux confirmation first.')
            require(handler==identity(info) and self.details(info)['runnable'],'The file changed or cannot be run.')
            # Never receive a password. A genuine host prompt names the selected file before a launch.
            release()
            dialog=subprocess.Popen(['/usr/bin/zenity','--question','--no-markup','--timeout=65','--title=Tuxintosh · Linux application',
                 '--ok-label=Run once','--cancel-label=Cancel','--default-cancel',
                 '--text=Run this file as your Linux user?\n\n'+str(path)+'\n\nOnly continue if you trust its source.'],
                 stdin=subprocess.DEVNULL,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
            self.pending=(dialog,token,p,info,time.monotonic()+70)
            return None
        return self.stage(meta,info,p)
    def pump(self):
        now=time.monotonic()
        if self.pending:
            dialog,token,p,info,end=self.pending
            if dialog.poll() is not None or now>end:
                self.pending=None
                if dialog.poll() is None:dialog.terminate()
                try:
                    require(dialog.poll()==0,'Run cancelled.')
                    require(self.resolve(p)==info,'The program changed. Select it again.')
                    path=Path(info['path'])
                    meta=dict(name=path.name,desktop_id='tuxintosh-executable',exec='',icon='',
                              terminal=False,path=str(path.parent),_argv=[str(path)],_run=True)
                    self.reply(token,self.stage(meta,info,p))
                except (OSError,ValueError,subprocess.TimeoutExpired) as e:
                    self.reply(token,{'error':str(e) if isinstance(e,Refused) else 'Unable to prepare this program.'})
        for ident,(_,folder,until) in list(self.staged.items()):
            if now>until and ident not in self.m.instances:
                self.staged.pop(ident);shutil.rmtree(folder,ignore_errors=True)
        if now-self.last<.12:return
        self.last=now
        seen=set()
        with os.scandir(self.directory) as stream:
            for ent in stream:
                if ent.name.startswith('consent-') and re.fullmatch(r'consent-[0-9a-f]{32}\.request',ent.name):
                    seen.add(ent.name)
                    if ent.name not in self.notices:
                        try:
                            if safeRead(self.spool/ent.name,16)==b'sudo-askpass-v1\n':release()
                        except (ValueError,OSError):pass
                    continue
                if not ent.name.endswith('.request') or not ID.fullmatch(ent.name[:-8]):continue
                name=ent.name;token=name[:-8]
                try:
                    path=self.spool/name
                    msg=safeRead(path,18000);path.unlink()
                    r=self.handle(token,json.loads(msg))
                except (OSError,ValueError,TypeError,KeyError,RecursionError,subprocess.TimeoutExpired) as e:
                    try:(self.spool/name).unlink()
                    except OSError:pass
                    r={'error':str(e) if isinstance(e,Refused) else 'Unable to complete the Linux file action.'}
                if r is not None:self.reply(token,r)
                break
        self.notices=seen
    def close(self):
        if self.pending:
            self.pending[0].terminate();self.pending[0].wait(timeout=3)
        for _,p,_ in self.staged.values():shutil.rmtree(p,ignore_errors=True)
        os.close(self.directory)
