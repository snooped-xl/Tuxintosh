#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Serve read-only images and Finder extraction. No auto-install or app launch."""
from pathlib import Path, PurePosixPath
import json, plistlib, secrets, select, socket
import argparse, contextlib, ctypes, errno, hashlib, os, re, shutil, signal, stat, struct, subprocess, sys, tempfile, time

HOME = "Users/darwin"
BOX = "Library/Application Support/Apfelkern/DiskImages"
DEST = HOME + "/Downloads/Opened Disk Images"
GUEST_OWNER = struct.pack('<II',501,20)
# v1 folders can have intact contents but no owner after a Finder move.
TREE_ATTR = 'user.apfelkern.tree-v2'
ID = re.compile(r"(?:[0-9a-fA-F]{32}|[0-9a-fA-F]{8}-(?:[0-9a-fA-F]{4}-){3}[0-9a-fA-F]{12})\.request")
DIR = os.O_DIRECTORY | os.O_NOFOLLOW | os.O_RDONLY
FILE = os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW
GB = 1024 ** 3
class Problem(Exception): pass

@contextlib.contextmanager
def folder(root, path, create=False):
    fd = os.open(root, DIR)
    try:
        for part in path.split('/'):
            if not part or part in ('.','..'): raise ValueError("invalid folder")
            if create:
                try: os.mkdir(part, 0o700, dir_fd=fd)
                except FileExistsError: pass
            child = os.open(part, DIR, dir_fd=fd)
            os.close(fd)
            fd = child
        yield fd
    finally: os.close(fd)

def regular(fd, name):
    f = os.open(name, FILE, dir_fd=fd)
    if not stat.S_ISREG(os.fstat(f).st_mode):
        os.close(f)
        raise Problem("Choose a regular disk image.")
    return os.fdopen(f, 'rb', buffering=0)

def refuse_alias(file):
    # Finder keeps the .dmg suffix on an alias, so it reaches the viewer too.
    head=os.pread(file.fileno(),12,0)
    if head[:4]==b'book' and head[8:]==b'mark':
        raise Problem("This is a shortcut to a disk image. Open the original DMG instead.")

def unpack(file, scratch, tool):
    # The reader sees only the read-only input, its runtime, and a fresh
    # output tree. Keep the input pinned across lookup, hashing and unpack.
    if not Path('/usr/bin/bwrap').is_file(): raise Problem("The isolated disk image reader is unavailable.")
    start = time.monotonic()
    free = shutil.disk_usage(scratch).free
    if free < 2*GB: raise Problem("Free some disk space before opening this image.")
    fd = file.fileno()
    args = ['/usr/bin/prlimit','--as=5368709120','--fsize=4294967296','--cpu=150','--core=0','--',
            '/usr/bin/bwrap','--die-with-parent','--unshare-all','--new-session','--cap-drop','ALL',
            '--ro-bind','/usr/lib','/usr/lib','--symlink','usr/lib','/lib',
            '--ro-bind','/usr/lib64','/usr/lib64','--symlink','usr/lib64','/lib64',
            '--ro-bind',str(tool),'/fwprep','--ro-bind',f'/proc/self/fd/{fd}','/image.dmg',
            '--proc','/proc','--dev','/dev','--bind',str(scratch),'/out','--chdir','/out',
            '--clearenv','--setenv','GOMAXPROCS','3','--setenv','GOMEMLIMIT','768MiB',
            '/fwprep','open-dmg','/image.dmg','/out/contents']
    proc = subprocess.Popen(args, pass_fds=(fd,), stdin=subprocess.DEVNULL,
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        while proc.poll() is None:
            if time.monotonic() - start > 145:
                raise Problem("Opening this image took too long.")
            if shutil.disk_usage(scratch).free < max(GB, free-8*GB):
                raise Problem("The image is too large for the available disk space.")
            time.sleep(.12)
        if proc.returncode:
            raise Problem("Could not read this disk image. Use a complete, unencrypted HFS+ or APFS DMG.")
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
    return scratch/'contents'

def validate(tree):
    # No external links, special files or modes. Framework symlinks must
    # stay within the published tree. Do not dereference an untrusted link
    # to read a file, chmod it, or locate the output directory.
    if tree.is_symlink() or not tree.is_dir(): raise Problem("Invalid disk image contents.")
    if not any(tree.iterdir()): raise Problem("The image has no visible files.")
    todo, files = [tree],0
    while todo:
        p=todo.pop()
        mode=p.lstat().st_mode
        files+=1
        if files>160000: raise Problem("The disk image has too many files.")
        if stat.S_ISLNK(mode):
            if os.path.isabs(os.readlink(p)) or not p.resolve(strict=True).is_relative_to(tree):
                raise Problem("The image contains a link outside its folder.")
            continue
        elif stat.S_ISDIR(mode):
            p.chmod(0o755)
            todo.extend(p.iterdir())
        elif stat.S_ISREG(mode): p.chmod(0o755 if mode & 0o111 else 0o644)
        else: raise Problem("Unsupported file type in disk image.")
        # /Users implicitly gives these files to the login. Record that owner
        # on the staged inodes so a rename into /Applications retains it.
        os.setxattr(p,'user.idroid.owner',GUEST_OWNER,follow_symlinks=False)

# The top directory's mtime misses edits or removals inside a bundle. Keep
# a compact record of the descendants without rereading their file data.
# Names are NUL-terminated and an empty name closes each directory. Exclude
# the root itself because publication and setting xattrs change its ctime.
def tree_stamp(fd):
    digest=hashlib.sha256()
    count=0
    def visit(parent):
        nonlocal count
        for name in sorted(os.listdir(parent)):
            count+=1
            if count>160000: raise ValueError("tree too large to cache")
            st=os.stat(name,dir_fd=parent,follow_symlinks=False)
            digest.update(os.fsencode(name)+b'\0')
            digest.update(struct.pack('<IQQqq',st.st_mode,st.st_ino,st.st_size,st.st_mtime_ns,st.st_ctime_ns))
            if stat.S_ISDIR(st.st_mode):
                child=os.open(name,DIR,dir_fd=parent)
                try: visit(child)
                finally: os.close(child)
            elif stat.S_ISLNK(st.st_mode):
                digest.update(os.fsencode(os.readlink(name,dir_fd=parent))+b'\0')
            elif not stat.S_ISREG(st.st_mode):
                raise ValueError("unexpected entry in cached folder")
        digest.update(b'\0')
    visit(fd)
    return digest.digest()

def arm_only(app):
    try:
        import plistlib
        with folder(app,'Contents') as contents,regular(contents,'Info.plist') as f:
            info=plistlib.loads(f.read(2**20))
        name=info['CFBundleExecutable']
        if not isinstance(name,str) or '/' in name or name in ('.','..'):return False
        with folder(app,'Contents/MacOS') as macos,regular(macos,name) as f:
            head=f.read(1024)
        if head[:4]==bytes.fromhex('cffaedfe'): return int.from_bytes(head[4:8],'little')==0x0100000c
        if head[:4] in (bytes.fromhex('cafebabe'),bytes.fromhex('cafebabf')):
            n=int.from_bytes(head[4:8],'big')
            stride = 20 if head[3]==190 else 32
            cpus = [int.from_bytes(head[8+i*stride:12+i*stride],'big') for i in range(min(n,30))]
            return 0x0100000c in cpus and 0x01000007 not in cpus
    except (OSError,ValueError,KeyError,TypeError,OverflowError,Problem):pass
    return False

def open_image(root, state, tool, raw):
    if not raw.startswith(('/'+HOME+'/','/Applications/')) or not raw.lower().endswith('.dmg') or any(ord(c)<32 for c in raw):
        raise Problem("Save the DMG in your Mac home or Applications folder, then open it from Finder.")
    path=PurePosixPath(raw[1:])
    if '..' in path.parts: raise Problem("Invalid disk image path.")
    with folder(root,str(path.parent)) as parent, regular(parent,path.name) as f:
        refuse_alias(f)
        st=os.fstat(f.fileno())
        if st.st_size<512 or st.st_size>8*GB: raise Problem("The image is incomplete or larger than 8 GiB.")
        f.seek(-512,2)
        if f.read(4)!=b'koly': raise Problem("The DMG is incomplete, encrypted, or in an unsupported format.")
        f.seek(0)
        stamp=hashlib.file_digest(f,'sha256').hexdigest().encode()
        f.seek(0)
        # A repeated open can reuse an existing extraction. Never overwrite
        # an item moved or edited by the user, even with an identical name.
        name=path.stem.encode()[:155].decode('utf8','ignore').strip('. ') or 'Disk image'
        with folder(root,DEST,True) as dest:
            for i in range(1,1001):
                target=name if i==1 else f'{name} ({i})'
                response='OK\n/'+DEST+'/'+target
                try: prev=os.open(target,DIR,dir_fd=dest)
                except FileNotFoundError: break
                except (NotADirectoryError,PermissionError):continue
                else:
                    try:
                        if (os.getxattr(prev,'user.apfelkern.source')==stamp and
                            os.fstat(prev).st_mtime_ns==int(os.getxattr(prev,'user.apfelkern.mtime')) and
                            os.getxattr(prev,TREE_ATTR)==tree_stamp(prev)):
                            return response
                    except (OSError,ValueError,RecursionError,struct.error):pass
                    finally:os.close(prev)
            else: raise Problem("Choose a different name for this image.")
            with tempfile.TemporaryDirectory(dir=state,prefix='unpack-') as staging:
                tree=unpack(f,Path(staging),tool)
                validate(tree)
                if os.fstat(f.fileno()).st_mtime_ns!=st.st_mtime_ns:
                    raise Problem("The file changed while opening. Wait for the download to finish.")
                apps=[p for p in tree.iterdir() if p.name.lower().endswith('.app') and not p.is_symlink() and p.is_dir()]
                if apps:
                    if any(arm_only(p) for p in apps):
                        response+='\nThis image contains an Apple silicon app. Use an Intel or Universal build on this Mac.'
                    # Relative to the final directory, never a host absolute path.
                    if not os.path.lexists(tree/'Applications'):
                        os.symlink(os.path.relpath('/Applications','/'+DEST+'/'+target),tree/'Applications')
                # A missing or unreadable stamp simply prevents reuse.
                with contextlib.suppress(OSError,ValueError,RecursionError,struct.error):
                    fd=os.open(tree,DIR)
                    try:
                        os.setxattr(fd,TREE_ATTR,tree_stamp(fd))
                        os.setxattr(fd,'user.apfelkern.mtime',str(os.fstat(fd).st_mtime_ns).encode())
                        os.setxattr(fd,'user.apfelkern.source',stamp)
                    finally: os.close(fd)
                libc=ctypes.CDLL(None,use_errno=True)
                if libc.renameat2(-100,os.fsencode(tree),dest,os.fsencode(target),1):
                    raise OSError(ctypes.get_errno(), "Cannot publish image folder")
                return response


# Read-only image mounts belong to this supervisor. No shell or arbitrary
# helper comes from the guest. The Linux file descriptor is passed only to
# the prepared reader after its isolated catalog walk has finished.
class ImageVolumes:
    def __init__(self,root,tool):
        self.root=Path(root).resolve(strict=True)
        self.tool=Path(tool).resolve(strict=True)
        self.vols=self.root/'Volumes'
        self.live={}
        self.next_id=secrets.randbelow(600000)+1000
    @staticmethod
    def line(worker,seconds):
        if not select.select([worker.stdout],[],[],seconds)[0]:
            raise Problem('The disk image reader timed out.')
        ln=worker.stdout.readline(4096)
        if not ln.endswith(b'\n'):raise Problem('The disk image reader closed unexpectedly.')
        return ln.strip()
    def worker(self,file,tag,hidden):
        fd=file.fileno()
        args=['/usr/bin/prlimit','--as=5368709120','--fsize=0','--core=0','--',
              '/usr/bin/bwrap','--die-with-parent','--unshare-all','--new-session','--cap-drop','ALL',
              '--ro-bind','/usr/lib','/usr/lib','--symlink','usr/lib','/lib',
              '--ro-bind','/usr/lib64','/usr/lib64','--symlink','usr/lib64','/lib64',
              '--ro-bind',str(self.tool),'/fwprep','--ro-bind',f'/proc/self/fd/{fd}','/image.dmg',
              '--proc','/proc','--dev','/dev','--clearenv','--setenv','GOMAXPROCS','2',
              '--setenv','GOMEMLIMIT','384MiB','/fwprep','serve-dmg','/image.dmg',str(tag)]
        if hidden:args.append('hidden')
        sender,child=socket.socketpair()
        try:
            worker=subprocess.Popen(args,stdin=child,pass_fds=(fd,),stdout=subprocess.PIPE,
                                    stderr=subprocess.DEVNULL,bufsize=0)
        finally:child.close()
        return worker,sender
    @staticmethod
    def stop(worker):
        if worker.poll() is None:
            try:worker.wait(timeout=.35)
            except subprocess.TimeoutExpired:
                worker.terminate()
                try:worker.wait(timeout=1)
                except subprocess.TimeoutExpired:worker.kill();worker.wait()
        worker.stdout.close()
    @staticmethod
    def mount_id(path,tag):
        # Refuse ambiguous stacked mounts even when one entry has the
        # expected source. Matching a mount ID also guards against reuse.
        matches=[]
        with open('/proc/self/mountinfo','rb') as f:
            for line in f:
                left,sep,right=line.partition(b' - ')
                if not sep:continue
                fields=left.split()
                raw=re.sub(rb'\\([0-7]{3})',lambda m:bytes([int(m[1],8)]),fields[4])
                if raw==os.fsencode(path):
                    if not right.startswith(b'fuse.apfeldmg apfeldmg-'+str(tag).encode()+b' '):
                        raise Problem('The mount point belongs to another filesystem.')
                    matches.append(int(fields[0]))
        if len(matches)>1:raise Problem('The image mount point is ambiguous.')
        return matches[0] if matches else None
    @classmethod
    def release(cls,path,tag,mount_id,lazy=False):
        # A short-lived directory scan can race Finder's eject. Retry only
        # normal unmounts. Revalidate the exact mount for each attempt and
        # never convert a busy return into a forced detach.
        for pause in ((0,) if lazy else (0,.05,.15)):
            if pause:time.sleep(pause)
            current=cls.mount_id(path,tag)
            if current is None:return True
            if current!=mount_id:raise Problem('The mounted image was replaced.')
            r=subprocess.run(['/usr/bin/fusermount3','-uz' if lazy else '-u','--',path],
                             stdin=subprocess.DEVNULL,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,
                             env={'PATH':'/usr/bin:/bin'},timeout=4)
            if r.returncode==0:return cls.mount_id(path,tag) is None
        return False
    @staticmethod
    def clean_dir(parent,label,node):
        # Never remove a directory that was substituted after publication.
        if parent is None:return
        try:
            if node is not None:
                st=os.stat(label,dir_fd=parent,follow_symlinks=False)
                if (st.st_dev,st.st_ino)==node and stat.S_ISDIR(st.st_mode):
                    os.rmdir(label,dir_fd=parent)
        except OSError:pass
        finally:os.close(parent)
    def valid(self,item):
        if item['worker'].poll() is not None:return False
        if self.mount_id(item['path'],item['tag'])!=item['mount_id']:return False
        return os.getxattr(item['path'],'user.apfelkern.image-v1',follow_symlinks=False)==item['marker']
    @staticmethod
    def mount(path,tag,control,parent):
        with contextlib.ExitStack() as stack:
            host,child=socket.socketpair()
            stack.enter_context(host);stack.enter_context(child)
            env={'PATH':'/usr/bin:/bin','_FUSE_COMMFD':str(child.fileno())}
            args=['/usr/bin/fusermount3','-o',f'ro,nosuid,nodev,fsname=apfeldmg-{tag},subtype=apfeldmg','--',path.name]
            r=subprocess.run(args,cwd=f"/proc/self/fd/{parent}",env=env,pass_fds=(child.fileno(),parent),timeout=7,stdin=subprocess.DEVNULL,
                             stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
            if r.returncode!=0:raise Problem('Linux could not attach the read-only image.')
            child.close()
            host.settimeout(3)
            _,fds,_,_=socket.recv_fds(host,256,1)
            for fd in fds:stack.callback(os.close,fd)
            if len(fds)!=1:raise Problem('The mount did not supply a volume connection.')
            socket.send_fds(control,[b'F'],fds)
    @staticmethod
    def safe_label(label):
        if not isinstance(label,str) or not label or label[0]=='.' or label!=label.strip():return False
        return not re.search(r'[/:\\\x00-\x1f\x7f]',label) and len(os.fsencode(label))<=120 and not label.endswith(('.app','.pkg'))
    def attach(self,raw,wanted='',hidden=False):
        if not raw.startswith(('/'+HOME+'/','/Applications/','/private/tmp/','/private/var/folders/')) or not raw.lower().endswith('.dmg'):
            raise Problem('Use a DMG in your Mac home, Applications or temporary folder.')
        if any(ord(c)<32 for c in raw) or any(x in ('','.','..') for x in raw[1:].split('/')):
            raise Problem('Invalid image path.')
        if wanted and (not wanted.startswith('/Volumes/') or not self.safe_label(wanted[9:])):
            raise Problem('Choose a new mount point directly inside /Volumes.')
        path=PurePosixPath(raw[1:])
        with folder(self.root,str(path.parent)) as parent,regular(parent,path.name) as f:
            refuse_alias(f)
            st=os.fstat(f.fileno())
            if not 512<=st.st_size<=8*GB:raise Problem('The image is incomplete or larger than 8 GiB.')
            ident=(st.st_dev,st.st_ino,st.st_size,st.st_mtime_ns)
            for item in list(self.live.values()):
                if item['identity']==ident and (not wanted or item['mount']==wanted):
                    if self.valid(item):return item
                    self.detach(item['dev'],True)
            if len(self.live)>=8:raise Problem('Eject a disk image before attaching another one.')
            self.next_id+=1
            tag=self.next_id
            worker,sender=self.worker(f,tag,hidden)
            point=pin=node=mount_id=None
            label=''
            try:
                with sender:
                    try:info=json.loads(self.line(worker,75))
                    except ValueError:raise Problem('Use an intact, unencrypted HFS+ or APFS image.')
                    if not isinstance(info,dict) or info.get('format') not in ('hfs','apfs'):
                        raise Problem('No supported filesystem was found.')
                    name=wanted[9:] if wanted else info.get('name')
                    if not self.safe_label(name):name=path.stem.strip()
                    if not self.safe_label(name):name='Disk Image'
                    with folder(self.root,'Volumes',True) as parent_vol:
                        pin=os.dup(parent_vol)
                        for number in range(100):
                            label=name if not number else f'{name} {number}'
                            try:os.mkdir(label,0o700,dir_fd=parent_vol)
                            except FileExistsError:
                                if wanted:raise Problem('The requested mount point is already in use.')
                                continue
                            point=self.vols/label
                            break
                        if point is None:raise Problem('No free mount point is available.')
                        identity=os.stat(label,dir_fd=parent_vol,follow_symlinks=False)
                        node=(identity.st_dev,identity.st_ino)
                        if not stat.S_ISDIR(identity.st_mode) or point.resolve(strict=True)!=point:
                            raise Problem('Invalid mount point.')
                        self.mount(point,tag,sender,parent_vol)
                        mount_id=self.mount_id(point,tag)
                    if self.line(worker,12)!=b'READY' or not mount_id or self.mount_id(point,tag)!=mount_id:
                        raise Problem('The disk did not become ready.')
                    marker=(f"{info['format']}-{tag}"+('-hidden' if hidden else '')).encode()
                    if os.getxattr(point,'user.apfelkern.image-v1',follow_symlinks=False)!=marker or not os.statvfs(point).f_flag&os.ST_RDONLY:
                        raise Problem('Invalid read-only volume.')
                    if os.fstat(f.fileno()).st_mtime_ns!=st.st_mtime_ns:raise Problem('Image changed while opening.')
                    item=dict(tag=tag,path=point,mount='/Volumes/'+label,dev='/dev/disk'+str(tag),
                              image=raw,identity=ident,node=node,format=info['format'],parent=pin,mount_id=mount_id,marker=marker,
                              worker=worker,hidden=hidden)
                    self.live[tag]=item
                    return item
            except BaseException:
                if point is not None:
                    with contextlib.suppress(Problem,OSError,subprocess.SubprocessError):
                        self.release(point,tag,mount_id or self.mount_id(point,tag),True)
                self.stop(worker)
                self.clean_dir(pin,label,node)
                raise
    def detach(self,target,force=False):
        item=next((i for i in self.live.values() if target.rstrip('/') in (i['mount'],i['dev'])),None)
        if not item:raise Problem('No attached Tuxintosh image matches that volume.')
        point=item['path'];tag=item['tag']
        if not self.release(point,tag,item['mount_id'],force):
            raise Problem('The volume is in use. Close files on the disk and try again.')
        self.stop(item['worker'])
        del self.live[tag]
        self.clean_dir(item['parent'],point.name,item['node'])
        return {'dev-entry':item['dev']}
    def reap(self):
        for item in list(self.live.values()):
            if item['worker'].poll() is not None:
                with contextlib.suppress(Problem,OSError,subprocess.SubprocessError):self.detach(item['dev'],True)
    def close(self):
        for item in list(self.live.values()):
            try:self.detach(item['dev'],True)
            except (Problem,OSError,subprocess.SubprocessError):
                self.stop(item['worker'])
                os.close(item['parent'])
    @staticmethod
    def properties(item):
        return {'image-path':item['image'],'writeable':False,'system-entities':[{
                'dev-entry':item['dev'],'mount-point':item['mount'],'potentially-mountable':True,
                'content-hint':'Apple_HFS' if item['format']=='hfs' else 'Apple_APFS'}]}
    def request(self,request):
        lines=request.split('\n')
        self.reap()
        if len(lines)==4 and lines[0]=='APF-ATTACH' and lines[3] in ('0','1'):
            response=self.properties(self.attach(lines[1],lines[2],lines[3]=='1'))
        elif len(lines)==3 and lines[0]=='APF-DETACH' and lines[2] in ('0','1'):
            response=self.detach(lines[1],lines[2]=='1')
        elif lines==['APF-INFO']:
            response={'images':[self.properties(item) for item in self.live.values()]}
        else:raise Problem('Invalid image operation.')
        return 'OK\n'+plistlib.dumps(response,fmt=plistlib.FMT_XML).decode()

def process(root,state,tool,box,name,volumes=None,usb=None):
    try:
        with regular(box,name) as f:
            data=f.read(4097)
        if len(data)>4096: raise Problem("The file name is too long.")
        text=data.decode('utf8').rstrip('\n')
        if text.startswith('APF-') and volumes is not None:
            lines=text.split('\n')
            if len(lines)==3 and lines[0]=='APF-DETACH' and lines[2] in ('0','1') and usb is not None and usb.owns_target(lines[1]):
                res=usb.detach(lines[1],lines[2]=='1')
                if res is False:
                    raise Problem('The USB volume is in use. Close files on the disk and try again.')
                reply='OK\n'+plistlib.dumps(res,fmt=plistlib.FMT_XML).decode()
            else:
                reply=volumes.request(text)
        elif text.startswith('VIEW\n'):
            image=text[5:]
            if volumes is None or not Path('/usr/bin/fusermount3').is_file() or not os.access('/dev/fuse',os.R_OK|os.W_OK):
                reply=open_image(root,state,tool,image)
            else:
                try:
                    volumes.reap()
                    previous=set(volumes.live)
                    mounted=volumes.attach(image)
                    reply='OK\n'+mounted['mount']
                    apps=[p for p in mounted['path'].iterdir()
                          if p.name.lower().endswith('.app') and not p.is_symlink() and p.is_dir()]
                    if apps and image.startswith('/'+HOME+'/'):
                        # LaunchServices misidentifies intact bundles on the virtual
                        # volume. Give Finder the validated, local bundle tree instead.
                        # Never eject a pre-existing mount or a volume still in use.
                        if mounted['tag'] not in previous:
                            with contextlib.suppress(Problem,OSError,subprocess.SubprocessError):
                                volumes.detach(mounted['dev'])
                        reply=open_image(root,state,tool,image)
                    elif any(arm_only(p) for p in apps):
                        reply+='\nThis image includes an Apple silicon app. Choose an Intel or Universal build on this Mac.'
                except (Problem,OSError,subprocess.SubprocessError) as exc:
                    # FUSE volume mounts depend on host permissions and kernel
                    # support. Keep double-click working through the validated
                    # read-only extraction path when a volume cannot be attached.
                    print('Tuxintosh disk image: volume unavailable, extracting:',exc,file=sys.stderr,flush=True)
                    reply=open_image(root,state,tool,image)
        else:reply=open_image(root,state,tool,text)
    except Problem as e: reply='ERR\n'+str(e)
    except Exception as e:
        print('Tuxintosh disk image:',type(e).__name__,getattr(e,'errno',''),file=sys.stderr,flush=True)
        reply='ERR\nCould not open this image. Check the file and available disk space.'
    finally:
        with contextlib.suppress(OSError):os.unlink(name,dir_fd=box)
    out=name.removesuffix('.request')+'.reply'
    tmp=out+'.'+os.urandom(8).hex()
    fd=os.open(tmp,os.O_WRONLY|os.O_CREAT|os.O_EXCL|os.O_NOFOLLOW,0o600,dir_fd=box)
    with os.fdopen(fd,'wb') as fp:
        os.setxattr(fp.fileno(),'user.idroid.owner',GUEST_OWNER)
        fp.write(reply.encode())
    os.replace(tmp,out,src_dir_fd=box,dst_dir_fd=box)
    print('Tuxintosh disk image:',reply.splitlines()[0],flush=True)

def main():
    p=argparse.ArgumentParser()
    p.add_argument('--root',type=Path,required=True)
    p.add_argument('--state',type=Path,required=True)
    p.add_argument('--watch-pid',type=int,required=True)
    p.add_argument('--volumes', action='store_true')
    a=p.parse_args()
    os.umask(0o077)
    tool=Path(__file__).resolve().with_name('fwprep')
    signal.signal(signal.SIGTERM,lambda *_:sys.exit(0))
    volumes=ImageVolumes(a.root,tool) if a.volumes else None
    usb=None
    if a.volumes:
        usb_mod=Path(__file__).resolve().with_name('usb_volumes.py')
        vol_bin=Path(__file__).resolve().with_name('linux-volume')
        if usb_mod.is_file() and vol_bin.is_file():
            import importlib.util
            spec=importlib.util.spec_from_file_location('usb_volumes',usb_mod)
            mod=importlib.util.module_from_spec(spec)
            spec.loader.exec_module(mod)
            usb=mod.UsbVolumes(a.root,vol_bin)
    with contextlib.ExitStack() as cleanup, folder(a.root,BOX,True) as box:
        if volumes:cleanup.callback(volumes.close)
        if usb:cleanup.callback(usb.close)
        os.setxattr(box,'user.idroid.owner',GUEST_OWNER)
        if usb:usb.sync(force=True)
        while os.getppid()==a.watch_pid:
            if volumes:volumes.reap()
            if usb:usb.sync()
            for name in os.listdir(box):
                if ID.fullmatch(name):
                    try: process(a.root,a.state,tool,box,name,volumes,usb)
                    except OSError as e:print('Tuxintosh disk reply failed',e.errno,file=sys.stderr)
            time.sleep(.12)

if __name__=='__main__':main()
