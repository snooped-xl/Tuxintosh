#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Private, session-scoped name and content search for a filtered Linux volume.

Only descriptors beneath the filtered mount are used for file discovery and
extraction. A headless guest agent reads changes for Apple's Core Spotlight.
IPC never accepts unrestricted reads or instructions to execute a result.
"""
import argparse, collections, concurrent.futures, contextlib, ctypes, datetime, errno, fcntl, io, json
import functools, os, queue, re, select, signal, socket, sqlite3, stat, struct, subprocess
import sys, threading, time, unicodedata, uuid, zipfile, zlib, xml.parsers.expat
from pathlib import Path

VOLUME = '/Volumes/Linux'
FOLDER = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC
READ = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC
MAX_INPUT = 8 << 20
MAX_TEXT = 256 << 10
MAX_ITEMS = 64
MAX_PANEL_ITEMS = 48
MAX_WIRE=192*1024
MAX_APPLE_ITEMS=128
MAX_APPLE_TEXT=4096
# The index is private and disposable. Limit the *database*, not a fixed
# number of files. Stop extracting bodies before the hard ceiling so changes
# to names, deletions and the Apple feed still have room to commit.
MAX_DATABASE_BYTES=4 << 30
NAME_RESERVE_BYTES=512 << 20
IPC_QUERY = re.compile(r'(query|sync)-([a-f0-9-]{36})\.json\Z')
IPC_FILE = re.compile(r'\.?((query|reply|sync|batch)-[a-f0-9-]{36}\.json|scope)\Z')
DENY_ROOT = frozenset(('boot','dev','proc','sys','run','lost+found','media','mnt','root',
                       'var','tmp','cdrom','snap','swapfile','swap.img','recovery'))
SKIP = frozenset(('games','game saves','steam','steamapps','steam-library','steamlibrary',
                  'steam library','steamapps-common','vodka','lutris','wine','bottles','prefixes',
                  'heroic','proton','gamemode','gog games','wineprefix','wineprefixes',
                  'shadercache','shader-cache','shader_cache','dxvk-cache','nvidia-cache',
                  'node_modules','__pycache__','__macosx','venv','cache','caches','cache2',
                  'lost+found','credentials','secrets','passwords','private','keychains',
                  'cookies','ssl','gnupg','ssh','wallet','wallets','keyrings','auth','tokens',
                  'tuxintosh','apfelkern','codex','tuxintosh-private','vault','vaults',
                  'shadow','gshadow','passwd','passwd-','shadow-','gshadow-','security',
                  'pam.d','sudoers','sudoers.d','ssl-cert','auth.conf','auth.conf.d',
                  'networkmanager','krb5.keytab','machine-id','private-keys-v1.d','id_rsa'))
SKIP_EXT = frozenset(('pem','der','p12','pfx','pgp','key','kdb','kdbx','gpg','asc',
                      'ovpn','crt','jks','keystore','keychain','keychain-db','sqlite','sqlite3',
                      'bak','sav','save','vdf','cache','wallet','token','secret','env'))
TEXT_EXT = frozenset('txt md markdown rst csv tsv tex logtxt html htm css scss less ts tsx js jsx mjs cjs py pyw sh bash zsh fish c cpp cc cxx h hpp hxx m mm rs go java kt kts swift pl pm rb php lua dart zig cmake glsl wgsl metal hlsl fs cs sql r scala hs toml xml yaml yml json ini cfg conf adoc org swiftinterface'.split())
DOC_EXT = frozenset(('pdf','docx','pptx','xlsx','odt','ods','odp'))
DOC_ENTRY = re.compile(r'(?:word/(?:document|header\d+|footer\d+)\.xml|ppt/slides/slide\d+\.xml|xl/(?:sharedStrings|worksheets/sheet\d+)\.xml|content\.xml)\Z')
MARKERS = ('.metadata_never_index','.metadata_never_index_unless_rootfs','.noindex')
WORDS = re.compile(r'[^\W_]+',re.UNICODE)
SECRET = re.compile(r'(^|[._ -])(credentials?|secrets?|passwords?|passphrases?|passwd|token[s]?|api[ _-]?key[s]?|private[ _-]?key|cookies?|auth|id_ed25519)($|[._ -])',re.I)

# ASCII dominates ordinary source, package names and documents. Avoid
# per-character calls into unicodedata on this common, lossless path.
def fold(s):
    if s.isascii():return s.lower()
    return ''.join(x for x in unicodedata.normalize('NFKD',s.casefold()) if not unicodedata.combining(x))

def components(path):
    if path == '/': return []
    if not isinstance(path,str) or not path.startswith('/') or '\x00' in path or len(path.encode())>=1023-len(VOLUME):
        raise ValueError('invalid volume path')
    parts=path[1:].split('/')
    if any((not x or x in ('.','..')) for x in parts): raise ValueError('invalid component')
    return parts

# This holds only single-component policy decisions. Never persist a
# visibility decision about an inode or marker across filesystem operations.
CONTROL=re.compile(r'[\x00-\x1f\x7f]')
@functools.lru_cache(maxsize=2048)
def reject(name):
    s=name.casefold()
    return not name or name[0]=='.' or s.endswith(('.noindex','~')) or s in SKIP or (
        'vodka' in s or 'steamapps' in s or 'shadercache' in s or 'shader_cache' in s or
        'wineprefix' in s or 'game saves' in s or 'steam library' in s or
        s.rsplit('.',1)[-1] in SKIP_EXT or SECRET.search(s) or
        CONTROL.search(name) or (not name.isascii() and
        any(unicodedata.category(c) in ('Cc','Cf','Cs') for c in name)))

def marker(fd):
    for m in MARKERS:
        try: os.stat(m,dir_fd=fd,follow_symlinks=False)
        except FileNotFoundError:continue
        except OSError:return True
        return True
    return False

def below(path,base):
    return path==base or path.startswith(base+'/')

# Registered Linux applications already have LaunchServices bundles. Suppress
# duplicate launcher *files* from the standard system menus only. A .desktop
# file copied to a personal folder remains a searchable filename.
def menu_entry(path):
    return path.startswith(('/usr/share/applications/','/usr/local/share/applications/')) and path.lower().endswith('.desktop')

class Tree:
    def __init__(self,mount,home):
        self.root=os.open(mount,FOLDER)
        self.dev=os.fstat(self.root).st_dev
        self.home=home
        self.homeparts=components(home)
        if len(self.homeparts)!=2 or self.homeparts[0]!='home' or reject(self.homeparts[1]):
            raise ValueError('need a projected home')
    def allowed(self,path):
        parts=components(path)
        if not parts:return True
        if parts[0] in DENY_ROOT:return False
        if len(parts)>1 and parts[0]=='home' and parts[1]!=self.homeparts[1]:return False
        return not any(map(reject,parts))
    def folder(self,path,check_leaf=True):
        if not self.allowed(path): raise PermissionError('unindexed scope')
        fd=os.dup(self.root)
        try:
            for p in components(path):
                if marker(fd): raise PermissionError('excluded')
                child=os.open(p,FOLDER,dir_fd=fd)
                os.close(fd);fd=child
                if os.fstat(fd).st_dev!=self.dev: raise PermissionError('other mount')
            if check_leaf and marker(fd): raise PermissionError('excluded')
            return fd
        except BaseException:
            os.close(fd);raise
    def checked_parent(self,path,parents):
        """Resolve an already allowed parent within this one read batch.

        Reuse validated ancestor descriptors, e.g. /home/demo/Documents for
        results distributed among many collections. No descriptors or marker
        decisions escape this single bounded feed page, query or text batch.
        """
        if path in parents:return parents[path]
        todo=[]
        while path not in parents:
            if path=='/':
                todo.append((path,None))
                break
            parent,name=os.path.split(path)
            todo.append((path,name))
            path=parent
        current=parents.get(path)
        for child,name in reversed(todo):
            fd=os.dup(self.root) if name is None else os.open(name,FOLDER,dir_fd=current)
            try:
                if os.fstat(fd).st_dev!=self.dev or marker(fd):raise PermissionError('excluded')
            except BaseException:
                os.close(fd);raise
            if len(parents)>=96:os.close(parents.pop(next(iter(parents))))
            parents[child]=current=fd
        return current
    def data(self,path,expected,parents):
        if not self.allowed(path) or not below(path,self.home):return None
        parent,name=os.path.split(path)
        # Share the already checked, no-follow parent for this short batch
        # only. Validate each individual descriptor both before and after I/O.
        fd=os.open(name,READ,dir_fd=self.checked_parent(parent,parents))
        try:
            st=os.fstat(fd)
            ext=name.rsplit('.',1)[-1].casefold()
            if not stat.S_ISREG(st.st_mode) or st.st_nlink>1 or st.st_dev!=self.dev or signature(st)!=expected:
                return None
            if st.st_size<=0 or st.st_size>MAX_INPUT:return None
            limit=MAX_INPUT if ext in DOC_EXT else MAX_TEXT
            data=os.read(fd,min(st.st_size,limit))
            if len(data)<min(st.st_size,limit):
                with os.fdopen(fd,'rb',closefd=False) as f:
                    data+=f.read(min(st.st_size,limit)-len(data))
            if signature(os.fstat(fd))!=expected:return None
            return data
        finally:os.close(fd)

def signature(st):
    return (st.st_size,st.st_mtime_ns,st.st_ctime_ns,str(st.st_ino))

def xml_text(blob):
    with zipfile.ZipFile(io.BytesIO(blob)) as z:
        if len(z.filelist)>2048:return ''
        parts=[];budget=4<<20
        def reject_dtd(*_):
            raise ValueError('unsupported DTD')
        for info in z.infolist():
            if not DOC_ENTRY.fullmatch(info.filename):continue
            if info.compress_type not in (0,8) or info.flag_bits & 1:continue
            budget-=info.file_size
            if budget<0: break
            with z.open(info) as f: src=f.read(info.file_size+1)
            parser=xml.parsers.expat.ParserCreate()
            parser.StartDoctypeDeclHandler=reject_dtd
            parser.CharacterDataHandler=parts.append
            parser.Parse(src,True)
        return ' '.join(parts)[:MAX_TEXT]

def pdf_text(data):
    # The converter receives bytes on stdin and no home, network, mounted
    # user data or inherited application environment. Bound CPU, output and RAM.
    cmd=['/usr/bin/bwrap','--die-with-parent','--unshare-all','--new-session','--cap-drop','ALL',
         '--ro-bind','/usr','/usr','--symlink','usr/lib','/lib','--symlink','usr/lib64','/lib64',
         '--tmpfs','/tmp','--proc','/proc','--dev','/dev','--ro-bind','/etc/fonts','/etc/fonts',
         '--chdir','/tmp','--clearenv','--setenv','HOME','/tmp','--setenv','LANG','C.UTF-8',
         '/usr/bin/prlimit','--as=402653184','--cpu=3','--fsize=1048576','--',
         '/usr/bin/pdftotext','-q','-f','1','-l','48','-enc','UTF-8','-','-']
    # Read output into an unnamed file descriptor subject to RLIMIT_FSIZE.
    fd=os.memfd_create('document-text',os.MFD_CLOEXEC)
    try:
        p=subprocess.run(cmd,input=data,stdout=fd,stderr=subprocess.DEVNULL,timeout=5,
                         env={'PATH':'/usr/bin:/bin'},close_fds=True)
        if p.returncode:return ''
        return os.pread(fd,MAX_TEXT,0).decode('utf-8','replace')
    finally:os.close(fd)

def extract(path,data):
    if not data:return ''
    ext=path.rsplit('.',1)[-1].casefold()
    try:
        if ext=='pdf':text=pdf_text(data) if data.startswith(b'%PDF-') else ''
        elif ext in DOC_EXT:text=xml_text(data) if data.startswith(b'PK') else ''
        elif data.startswith((b'\xff\xfe',b'\xfe\xff')):text=data.decode('utf-16','replace')
        elif b'\x00' in data:return ''
        else:text=data.decode('utf-8-sig','replace')
    except (OSError,ValueError,RuntimeError,zipfile.BadZipFile,xml.parsers.expat.ExpatError,
            EOFError,subprocess.SubprocessError,OverflowError,zlib.error,struct.error):return ''
    return text[:MAX_TEXT]

SCHEMA="""
CREATE TABLE IF NOT EXISTS entry(
    id INTEGER PRIMARY KEY,path TEXT UNIQUE NOT NULL,parent TEXT NOT NULL,
    name TEXT NOT NULL,kind TEXT NOT NULL,size INTEGER NOT NULL,
    mtime INTEGER NOT NULL,ctime INTEGER NOT NULL,ino TEXT NOT NULL,
    content INTEGER NOT NULL DEFAULT 0);
CREATE INDEX IF NOT EXISTS by_parent ON entry(parent);
CREATE INDEX IF NOT EXISTS by_name ON entry(name);
CREATE INDEX IF NOT EXISTS by_kind ON entry(kind);
CREATE INDEX IF NOT EXISTS pending ON entry(content) WHERE content=1;
CREATE VIRTUAL TABLE IF NOT EXISTS names USING fts5(name, tokenize='trigram', content='',contentless_delete=1);
CREATE VIRTUAL TABLE IF NOT EXISTS words USING fts5(body, tokenize='unicode61', content='',contentless_delete=1);
-- Each path has just one latest state. Replacing it gets a fresh sequence,
-- even when an existing path is deleted, renamed, or later recreated.
CREATE TABLE IF NOT EXISTS apple_state(
 one INTEGER PRIMARY KEY CHECK(one=1),epoch TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS apple_feed(
 seq INTEGER PRIMARY KEY AUTOINCREMENT,path TEXT UNIQUE NOT NULL,
 gone INTEGER NOT NULL DEFAULT 0,snippet BLOB);
CREATE INDEX IF NOT EXISTS apple_deleted ON apple_feed(seq) WHERE gone=1;
CREATE TRIGGER IF NOT EXISTS feed_insert AFTER INSERT ON entry BEGIN
 INSERT OR REPLACE INTO apple_feed(path) VALUES(new.path);
END;
CREATE TRIGGER IF NOT EXISTS feed_modify AFTER UPDATE OF size,mtime,ctime,ino ON entry BEGIN
 INSERT OR REPLACE INTO apple_feed(path) VALUES(new.path);
END;
CREATE TRIGGER IF NOT EXISTS feed_remove AFTER DELETE ON entry BEGIN
 INSERT OR REPLACE INTO apple_feed(path,gone) VALUES(old.path,1);
END;
CREATE TRIGGER IF NOT EXISTS on_drop AFTER DELETE ON entry BEGIN
 DELETE FROM names WHERE rowid=old.id;
 DELETE FROM words WHERE rowid=old.id;
END;
CREATE TRIGGER IF NOT EXISTS on_add AFTER INSERT ON entry BEGIN
 INSERT INTO names(rowid,name) VALUES (new.id,new.name);
END;
"""
def limit_pages(db):
    size=db.execute('PRAGMA page_size').fetchone()[0]
    pages=MAX_DATABASE_BYTES//size
    db.execute(f'PRAGMA max_page_count={pages}')
    return (MAX_DATABASE_BYTES-NAME_RESERVE_BYTES)//size

def database(path):
    db=sqlite3.connect(path,timeout=3)
    db.execute('PRAGMA journal_mode=WAL')
    db.execute('PRAGMA synchronous=NORMAL')
    db.execute('PRAGMA temp_store=MEMORY')
    db.execute('PRAGMA cache_size=-32768')
    db.execute('PRAGMA mmap_size=268435456')
    db.execute('PRAGMA wal_autocheckpoint=4000')
    db.execute('PRAGMA journal_size_limit=33554432')
    limit_pages(db)
    db.executescript(SCHEMA)
    with db:
        if db.execute('INSERT OR IGNORE INTO apple_state(one,epoch) VALUES(1,?)',(str(uuid.uuid4()),)).rowcount:
            # Upgrade an older contentless FTS catalog without losing the file list.
            db.execute('INSERT OR REPLACE INTO apple_feed(path) SELECT path FROM entry')
            db.execute('DELETE FROM words')
            db.execute('UPDATE entry SET content=1 WHERE content=2')
    return db

LIBC=ctypes.CDLL(None,use_errno=True)
LIBC.inotify_add_watch.argtypes=(ctypes.c_int,ctypes.c_char_p,ctypes.c_uint32)
LIBC.inotify_add_watch.restype=ctypes.c_int
class IdlePages:
    """Drop unused SQLite pages once after bulky scans or feed exports.

    A worker only accesses its own connection. No extra timer or thread.
    Empty Apple polls never arm or postpone release, but a real query does
    postpone it. The persistent catalog, cursors and cache limits stay intact.
    """
    def __init__(self):
        self.rows=0
        self.due=0
    def activity(self,rows=0):
        self.rows+=rows
        self.due=time.monotonic()+8
    def release(self,db):
        if self.rows<1024 or time.monotonic()<self.due or db.in_transaction:return
        self.rows=0
        with contextlib.suppress(sqlite3.Error):
            db.execute('PRAGMA shrink_memory')
        # SQLite gives freed pages to libc. glibc can return whole free
        # pages to Linux without disturbing any active allocations.
        with contextlib.suppress(AttributeError,OSError):
            LIBC.malloc_trim(ctypes.c_size_t(0))

class Notifications:
    def __init__(self,events=None):
        self.dirs={}
        self.outside=None
        self.fd=LIBC.inotify_init1(os.O_NONBLOCK|os.O_CLOEXEC)
        if self.fd<0:raise OSError(ctypes.get_errno(),'inotify')
        if events:
            secure(events.parent)
            if events.exists():raise ValueError('events socket exists')
            self.outside=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM|socket.SOCK_NONBLOCK)
            self.outside.bind(str(events))
    def add(self,d,path):
        if self.outside or len(self.dirs)>=16384:return
        wd=LIBC.inotify_add_watch(self.fd,os.fsencode(f'/proc/self/fd/{d}'),0x0fcC|0x01000000)
        if wd>=0:self.dirs[wd]=path
    def read(self,timeout):
        r,_,_=select.select([self.fd]+([self.outside] if self.outside else []),[],[],timeout)
        changes=set()
        if self.outside in r:
            for _ in range(2048):
                try:raw=self.outside.recv(4096)
                except BlockingIOError:break
                try:
                    path=raw.decode()
                    components(path)
                    changes.add(path)
                except (ValueError,UnicodeError):continue
        if self.fd in r:
            try:data=os.read(self.fd,262144)
            except BlockingIOError:return changes
            pos=0
            while pos<len(data):
                wd,mask,_,n=struct.unpack_from('iIII',data,pos)
                pos+=16+n
                if mask&0x4000:changes.add('/')
                if mask&0x8000:self.dirs.pop(wd,None)
                elif wd in self.dirs: changes.add(self.dirs[wd])
        return changes
    def close(self):
        if self.outside:
            path=self.outside.getsockname()
            self.outside.close()
            try:os.unlink(path)
            except FileNotFoundError:pass
        os.close(self.fd)

class ScanPressure:
    """Optional yield points between completed background work slices only.

    PSI counters are cumulative microseconds. Check system memory and I/O
    stalls. For CPU contention, only count time when the desktop group had
    runnable work and *none* of it was executing. A busy client alone is
    insufficient. Missing CPU accounting leaves the memory/I/O policy intact.
    """
    def __init__(self):
        self.prev=None
        self.next=self.busy=self.calm=0
        self.render=self.reclaim=0
        self.slow=self.severe=False
        self.cpu=self.desktop_cpu() if os.environ.get('TUX_INDEX_CPU','1')=='1' else None

        self.memory=self.cpu.with_name('memory.stat') if self.cpu is not None else None

    def stolen(self):
        if self.memory is not None:
            try:
                with self.memory.open('rb') as f:
                    for line in f:
                        if line.startswith(b'pgsteal '):return int(line.split()[1])
            except (OSError,ValueError,IndexError):pass
            self.memory=None
        return None

    @staticmethod
    def desktop_cpu():
        try:
            with open('/proc/self/cgroup','rb') as f:
                for line in f:
                    if line.startswith(b'0::/'):
                        path=line[4:].rstrip(b'\n').decode('ascii')
                        if ('..' not in path.split('/') and not path.startswith('/') and
                                re.fullmatch(r'tuxintosh-desktop-[0-9]+-[0-9a-f]{10}\.scope',path.split('/')[-1])):
                            return Path('/sys/fs/cgroup')/path/'cpu.pressure'
        except (OSError,ValueError):pass
        return None

    @property
    def rendering(self):
        return self.render>=3 or self.reclaim>=2

    def cpu_wait(self):
        if self.cpu is not None:
            try:
                with self.cpu.open('rb') as f:
                    for line in f:
                        if line.startswith(b'full '):return int(line.split(b'total=',1)[1])
            except (OSError,ValueError,IndexError):pass
            self.cpu=None
        return None

    @staticmethod
    def totals():
        def read(kind):
            with open('/proc/pressure/'+kind,'rb') as f:
                line=f.readline(256)
            if not line.startswith(b'some '):raise ValueError('unknown PSI counter')
            return int(line.split(b'total=',1)[1])
        return read('memory'),read('io')

    def delay(self,started,now):
        if now>=self.next:
            self.next=now+.25
            try:mem,io=self.totals()
            except (OSError,ValueError,IndexError):
                self.prev=None
                self.slow=self.severe=False
                self.busy=self.calm=self.render=self.reclaim=0
                self.next=now+5
                return 0
            cpu=self.cpu_wait()
            stolen=self.stolen()
            prev,self.prev=self.prev,(now,mem,io,cpu,stolen)
            if not prev or not 0<now-prev[0]<=1 or mem<prev[1] or io<prev[2]:
                self.busy=self.calm=self.render=self.reclaim=0
                self.slow=self.severe=False
                return 0
            span=(now-prev[0])*1e6
            mem=(mem-prev[1])/span
            io=(io-prev[2])/span
            cpu=(cpu-prev[3])/span if cpu is not None and prev[3] is not None and cpu>=prev[3] else 0
            # Guard against the scanner displacing the desktop even when
            # CPU is plentiful. Require sustained local eviction (32 MiB/s
            # on x86) with measured stalls. Stop on the first clear sample.
            if (stolen is not None and prev[4] is not None and
                    (stolen-prev[4])*1e6>=8192*span and (mem>=.003 or io>=.01)):
                self.reclaim=min(2,self.reclaim+1)
            else:self.reclaim=0
            # Mixed render/encode work often oscillates around the threshold.
            # Two high samples in three earn a shorter scan slice. One high
            # sample alone cannot trigger it. A clear sample, missing counter
            # or reset drops protection immediately. Moderate readings alone
            # expire it after at most four sampling periods.
            if cpu>=.032:self.render=min(6,self.render+2)
            elif cpu>=.02:self.render=max(0,self.render-1)
            else:self.render=0
            # In the mixed render / encode tests the desktop lost 4–5% of
            # wall time to CPU contention. A 72 Hz producer alone stayed
            # near 1%. Require two samples in the middle to reject spikes.
            self.busy=self.busy+1 if mem>=.02 or io>=.05 or cpu>=.02 else 0
            # Exit after two clear windows, or four moderately quieter
            # windows. A mid-range reading must not latch the slower mode.
            self.calm=0 if self.busy else self.calm+(2 if mem<.01 and io<.03 and cpu<.01 else 1)
            self.severe=mem>=.10 or io>=.20 or cpu>=.04
            if self.busy>=2 or self.severe or self.rendering:self.slow=True
            elif self.calm>=4:self.slow=self.severe=False
        # Aim for one part work to three parts rest during
        # severe stalls. Watch events still interrupt the delay immediately.
        elapsed=max(0,now-started)
        if self.rendering:return min(.096,11*elapsed)
        if self.severe:return min(.096,3*elapsed)
        return min(.048,elapsed) if self.slow else 0

class Writer:
    def __init__(self,tree,path,stop,watch,scan_seconds):
        self.tree,self.path,self.stop,self.watch=tree,path,stop,watch
        self.q=collections.deque()
        self.priority=collections.deque()
        self.preferred=tuple(tree.home+'/'+p for p in ('Documents','Desktop','Downloads','Pictures','Music','Videos'))
        self.blocked=collections.OrderedDict()
        self.followup={}
        self.retry_markers=0
        self.pending=set()
        self.fresh=[]
        self.dirty=set()
        self.period=scan_seconds
        self.active=True
        self.failed=False
        self.next=0
        self.due=0
        self.initial=True
        self.text_pages=None
        self.retry_text=0
        self.text_empty=False
        self.idle=IdlePages()
        self.pressure=ScanPressure() if os.environ.get('TUX_INDEX_YIELD','1')=='1' else None
        self.extract_pool=concurrent.futures.ThreadPoolExecutor(
            max_workers=min(4,max(2,(os.cpu_count() or 4)//2)),thread_name_prefix='search-extract')
    def enqueue(self,path,urgent=False):
        if path in self.pending:return
        self.pending.add(path)
        # Breadth-first keeps shallow documents responsive even during a
        # deep project crawl. Process system trees on a lower-priority queue.
        if urgent:self.priority.appendleft(path)
        elif below(path,self.tree.home) or path=='/home':self.priority.append(path)
        else:self.q.append(path)
    def remove(self,path):
        self.flush()
        self.db.execute('DELETE FROM entry WHERE path=?',(path,))
        prefix=path.rstrip('/')+'/'
        self.db.execute('DELETE FROM entry WHERE path>=? AND path<?',(prefix,prefix[:-1]+'0'))
    def directory(self,path,recursive,parents=None):
        try:
            if parents is None or path=='/':
                fd=self.tree.folder(path,check_leaf=False)
            else:
                # Only one crawl slice shares checked ancestors. Re-open each
                # leaf and check its marker independently before enumeration.
                if not self.tree.allowed(path):raise PermissionError('unindexed')
                parent,name=os.path.split(path)
                fd=os.open(name,FOLDER,dir_fd=self.tree.checked_parent(parent,parents))
                try:
                    if os.fstat(fd).st_dev!=self.tree.dev:raise PermissionError('other mount')
                except OSError:
                    os.close(fd);raise
        except (FileNotFoundError,PermissionError,NotADirectoryError):
            # A directory's self-delete notification may arrive *after* its
            # parent already indexed a regular file under the same name.
            # Only remove the old subtree, not that new file.
            self.blocked.pop(path,None)
            self.flush()
            with self.db:
                if path=='/' or self.db.execute("SELECT 1 FROM entry WHERE path=? AND kind='folder'",(path,)).fetchone():
                    self.remove(path)
            return
        except (OSError,ValueError):return
        try:
            self.watch.add(fd,path)
            if marker(fd):
                # No enumeration of an opted-out folder. A later removal of
                # its marker must still make the directory discoverable.
                self.blocked[path]=None
                if len(self.blocked)>2048:self.blocked.popitem(last=False)
                with self.db:self.remove(path)
                return
            if path in self.blocked:
                self.flush()
                self.blocked.pop(path,None)
                if path!='/':self.enqueue(os.path.dirname(path),True)
                recursive=True
            known={r[0]:r[1:] for r in self.db.execute('SELECT path,kind,size,mtime,ctime,ino FROM entry WHERE parent=?',(path,))}
            # A new tree often has thousands of folders with only a few
            # files each. Amortize SQLite/FTS commits across fresh folders,
            # never across a deletion, an update, or a single crawl slice.
            fresh=parents is not None and not known and not self.stop.is_set()
            if not fresh:self.flush()
            candidates=[];children=[];visited=0
            with os.scandir(fd) as it:
                for x in it:
                    if self.stop.is_set():return
                    if reject(x.name):continue
                    child=path.rstrip('/')+'/'+x.name
                    if len(child.encode())>=1023-len(VOLUME) or menu_entry(child):continue
                    if (path=='/' or path=='/home') and not self.tree.allowed(child):continue
                    try:s=x.stat(follow_symlinks=False)
                    except (PermissionError,FileNotFoundError):continue
                    if s.st_dev!=self.tree.dev or not (stat.S_ISREG(s.st_mode) or stat.S_ISDIR(s.st_mode)):continue
                    if stat.S_ISREG(s.st_mode) and s.st_nlink>1 and below(child,self.tree.home):continue
                    kind='folder' if stat.S_ISDIR(s.st_mode) else x.name.rsplit('.',1)[-1].casefold() if '.' in x.name else 'file'
                    if not stat.S_ISDIR(s.st_mode) and kind=='folder':kind='file'
                    visited+=1
                    old=known.pop(child,None)
                    sig=signature(s)
                    if stat.S_ISDIR(s.st_mode) and (recursive or not old or old[0]!='folder' or old[-1]!=sig[-1]):
                        children.append(child)
                    if old and old==(kind,*sig):continue
                    if old and old[0]=='folder' and stat.S_ISDIR(s.st_mode):
                        self.db.execute('UPDATE entry SET size=?,mtime=?,ctime=?,ino=? WHERE path=?',(*sig,child))
                        continue
                    if old:
                        if old[0]=='folder':self.remove(child)
                        else:self.db.execute('DELETE FROM entry WHERE path=?',(child,))
                    pending=bool(below(child,self.tree.home) and stat.S_ISREG(s.st_mode) and s.st_size<=MAX_INPUT and
                        (kind in TEXT_EXT or kind in DOC_EXT or x.name.casefold() in ('makefile','readme','license','dockerfile')))
                    candidates.append((child,path,fold(x.name),kind,*sig,int(pending)))
                    if len(candidates)==512:
                        self.flush()
                        self.insert(candidates)
                        candidates.clear()
            if fresh:
                self.fresh.extend(candidates)
                if len(self.fresh)>=512:self.flush()
            else:self.insert(candidates)
            for deleted,old in known.items():
                if old[0]=='folder':self.remove(deleted)
                else:self.db.execute('DELETE FROM entry WHERE path=?',(deleted,))
            self.db.commit()
            self.idle.activity(visited)
            if path==self.tree.home:
                children.sort(key=lambda p:self.preferred.index(p) if p in self.preferred else len(self.preferred))
            elif below(path,self.tree.home):
                children.sort()
            # A nonrecursive refresh only discovers new or replaced folders.
            # List them before the background crawl so we can watch their
            # contents and see files already copied in with the directory.
            for child in children:self.enqueue(child,urgent=not recursive)
        except OSError:self.db.rollback()
        finally:os.close(fd)
    def flush(self):
        if self.fresh:
            self.insert(self.fresh)
            self.fresh.clear()
    def insert(self,items):
        if not items:return
        self.text_empty=False
        with self.db:
            self.db.executemany('INSERT INTO entry(path,parent,name,kind,size,mtime,ctime,ino,content) VALUES (?,?,?,?,?,?,?,?,?)',items)
    def documents(self,limit=128):
        # This writer owns the catalog. Only insert() can queue more text
        # while it is running. Keep an empty result until the next insert,
        # without touching the database on every quiet scan or idle wake.
        if self.text_empty:return False
        if self.text_pages is not None:
            if time.monotonic()<self.retry_text:return False
            pages=self.db.execute('PRAGMA page_count').fetchone()[0]
            if pages>=self.text_pages:
                free=self.db.execute('PRAGMA freelist_count').fetchone()[0]
                if pages-free>=self.text_pages:
                    # Leave jobs pending. A deletion or a later launch may
                    # make room, and ordinary file changes can still run.
                    self.retry_text=time.monotonic()+30
                    return False
        rows=self.db.execute('SELECT id,path,size,mtime,ctime,ino FROM entry WHERE content=1 LIMIT ?',(limit,)).fetchall()
        if not rows:
            self.text_empty=True
            return False
        until=time.monotonic()+.044
        parents={};raw_jobs=[];words=[];snippets=[];progress=[]
        try:
            for rowid,path,*sig in rows:
                if self.stop.is_set():break
                try:blob=self.tree.data(path,tuple(sig),parents)
                except (OSError,ValueError):blob=None
                if blob:raw_jobs.append((rowid,path,blob))
                else:progress.append((0,rowid))
                if time.monotonic()>=until:break
        finally:
            for fd in parents.values():os.close(fd)
        def process_one(job):
            rowid,path,blob=job
            text=extract(path,blob)
            if not text:return rowid,path,None,None
            folded=fold(text)
            short=' '.join(text.replace(chr(0),' ').split()).encode()[:MAX_APPLE_TEXT]
            comp=zlib.compress(short,1) if short else None
            return rowid,path,folded,comp
        if len(raw_jobs)>=4 and not (self.pressure and self.pressure.slow):
            results=list(self.extract_pool.map(process_one,raw_jobs))
        else:
            results=[process_one(j) for j in raw_jobs]
        for rowid,path,folded,comp in results:
            if folded:
                words.append((rowid,folded))
                if comp:snippets.append((path,comp))
                progress.append((2,rowid))
            else:
                progress.append((0,rowid))
        # Avoid holding a SQLite write transaction across FUSE or PDF I/O.
        # Only this worker writes; a reader sees either a complete batch or
        # the earlier committed snapshot and rechecks live identity itself.
        with self.db:
            self.db.executemany('INSERT INTO words(rowid,body) VALUES(?,?)',words)
            self.db.executemany('INSERT OR REPLACE INTO apple_feed(path,snippet) VALUES(?,?)',snippets)
            self.db.executemany('UPDATE entry SET content=? WHERE id=?',progress)
        return True
    def changed(self,changes):
        if not changes:return
        t=time.monotonic()
        if not self.dirty:self.due=t+.024
        self.dirty.update(changes)
        self.active=True
        # Direct host edits bypass the FUSE cache. The projection caches
        # positive attributes for 200 ms, so recheck after the last event
        # even when the low-latency pass saw an unchanged inode.
        if self.watch.outside:
            for path in changes:
                if path!='/':self.followup[path]=t+.26

    def reconcile(self,t):
        if self.blocked and t>=self.retry_markers:
            self.retry_markers=t+3
            # Only stat the marker on opted-out directories. Do not list
            # entries in them, or rediscover children until the opt-out ends.
            for _ in range(min(32,len(self.blocked))):
                path=next(iter(self.blocked))
                self.blocked.move_to_end(path)
                try:fd=self.tree.folder(path)
                except PermissionError:continue
                except (OSError,ValueError):
                    self.blocked.pop(path,None);continue
                os.close(fd)
                self.enqueue(path,True)
        if self.followup:
            stale=[p for p,due in self.followup.items() if due<=t]
            for path in stale:self.followup.pop(path)
            if stale:
                self.dirty.update(stale)
                self.due=t
        if self.dirty and t>=self.due:
            end=time.monotonic()+.03
            while self.dirty and not self.stop.is_set() and time.monotonic()<end:
                path=self.dirty.pop()
                self.directory(path,path=='/')
    def rest(self,deadline):
        # A burst of unrelated filesystem events must not continually
        # restart the background crawl. Keep serving the live edit path
        # until this slice's original deadline, without extending it.
        while not self.stop.is_set():
            now=time.monotonic()
            if now>=deadline:return
            wake=deadline
            if self.dirty:wake=min(wake,self.due)
            if self.followup:wake=min(wake,min(self.followup.values()))
            self.changed(self.watch.read(max(0,wake-now)))
            now=time.monotonic()
            if now>=deadline or self.stop.is_set():return
            if ((self.dirty and now>=self.due) or
                    (self.followup and now>=min(self.followup.values()))):
                self.reconcile(now)
                self.documents()

    def trim_feed(self):
        # During normal operation replay never needs a full snapshot. If a long
        # outage would require keeping too many tombstones, rotate the epoch in
        # the same transaction that prunes them. Stale clients must reset first.
        old=self.db.execute('SELECT seq FROM apple_feed WHERE gone=1 ORDER BY seq DESC LIMIT 1 OFFSET 8191').fetchone()
        if old:
            with self.db:
                self.db.execute('DELETE FROM apple_feed WHERE gone=1')
                self.db.execute('UPDATE apple_state SET epoch=? WHERE one=1',(str(uuid.uuid4()),))
    def run(self):
        self.db=sqlite3.connect(self.path,timeout=5)
        try:
            self.db.execute('PRAGMA synchronous=NORMAL')
            self.db.execute('PRAGMA cache_size=-32768')
            self.db.execute('PRAGMA mmap_size=268435456')
            self.db.execute('PRAGMA wal_autocheckpoint=4000')
            self.text_pages=limit_pages(self.db)
            self.db.execute('PRAGMA temp_store=MEMORY')
            cleanup=0
            while not self.stop.is_set():
                t=time.monotonic()
                if t>=cleanup:
                    self.trim_feed()
                    cleanup=t+30
                if not self.priority and not self.q and self.next<=t:
                    self.enqueue('/')
                    self.next=float('inf')
                self.changed(self.watch.read(0))
                self.reconcile(t)
                started=time.monotonic()
                # Shorter background slices bound bursts of FUSE requests.
                # A pending edit keeps its normal processing budget. The
                # next delay is still proportional to time actually worked.
                background=not self.priority and self.pressure and self.pressure.slow
                until=started+(.004 if background and self.pressure.rendering else .008 if background else .024)
                parents={}
                try:
                    while (self.priority or self.q) and time.monotonic()<until and not self.stop.is_set():
                        d=(self.priority or self.q).popleft();self.pending.discard(d)
                        self.directory(d,True,parents)
                    self.flush()
                finally:
                    for fd in parents.values():os.close(fd)
                if not self.priority and not self.q and self.next==float('inf'):
                    self.next=time.monotonic()+self.period
                    self.initial=False
                docs=self.documents()
                self.active=bool(self.priority or self.q or docs or self.dirty or self.followup)
                if self.active:self.idle.activity()
                else:self.idle.release(self.db)
                # No open scan descriptors or SQLite write transaction here.
                # Yield only the crawler. Edits wake it through the existing
                # change socket. The query/feed workers and Finder keep running.
                queued=bool(self.priority or self.q or docs)
                delay=0
                if queued and self.pressure and not self.db.in_transaction:
                    delay=self.pressure.delay(started,time.monotonic())
                if delay and self.pressure.rendering:
                    self.rest(time.monotonic()+delay)
                elif not queued or delay:
                    wake=time.monotonic()+(delay if queued else .25)
                    if self.dirty:wake=min(wake,self.due)
                    if self.followup:wake=min(wake,min(self.followup.values()))
                    self.changed(self.watch.read(max(0,wake-time.monotonic())))
                elif not self.initial:
                    self.stop.wait(.001)
        except Exception as e:
            self.failed=True
            print('search: indexing paused,',getattr(e,'sqlite_errorname',type(e).__name__),file=sys.stderr,flush=True)
        finally:
            self.active=False
            self.extract_pool.shutdown(wait=False,cancel_futures=True)
            self.db.close()

def criteria(query,scope):
    """Compile an optional metadata filter without exposing FTS or SQL syntax."""
    clauses=[]
    args=[]
    if scope!='/':
        clauses.append('e.path>=? AND e.path<?')
        args.extend((scope+'/',scope+'0'))
    words=[]
    for token in query.split():
        k,sep,v=token.partition(':')
        if sep and v and k in ('ext','kind','type') and re.fullmatch('[0-9a-z_+-]{1,30}',v):
            if v=='file' and k!='ext':clauses.append("e.kind!='folder'")
            else:
                clauses.append('e.kind=?')
                args.append(v)
        elif sep and k in ('after','before'):
            try:
                date=datetime.date.fromisoformat(v)
                ts=int(datetime.datetime.combine(date,datetime.time()).timestamp())*10**9
                if not -(2**63)<=ts<2**63:raise ValueError
            except (ValueError,OverflowError,OSError):
                words.append(token)
                continue
            clauses.append('e.mtime>=?' if k=='after' else 'e.mtime<?')
            args.append(ts)
        else: words.append(token)
    return ' '.join(words),clauses,args

def check_item(tree,parents,row,text,checked=False):
    path,_,kind,*sig=row
    if menu_entry(path) or (not checked and not tree.allowed(path)):return False
    folder,name=os.path.split(path)
    f=tree.checked_parent(folder,parents)
    st=os.stat(name,dir_fd=f,follow_symlinks=False)
    if st.st_dev!=tree.dev:return False
    if kind=='folder':
        if not stat.S_ISDIR(st.st_mode):return False
        fd=os.open(name,FOLDER,dir_fd=f)
        try:return not marker(fd)
        finally:os.close(fd)
    if not stat.S_ISREG(st.st_mode) or (below(path,tree.home) and st.st_nlink>1):return False
    return not text or tuple(sig)==signature(st)

class Reader:
    def __init__(self,tree,db):
        self.tree=tree
        self.db=db
        self._cache=collections.OrderedDict()
        self._cache_ver=None
    def feed(self,epoch,after,limit):
        # Freeze the cursor and its rows in the same WAL read transaction. The
        # host never advances a private consumer cursor. An interrupted donation
        # can replay the last request or restart with an empty epoch.
        self.db.execute('BEGIN')
        try:
            current=self.db.execute('SELECT epoch FROM apple_state WHERE one=1').fetchone()[0]
            top=self.db.execute('SELECT coalesce(max(seq),0) FROM apple_feed').fetchone()[0]
            reset=epoch!=current or after>top
            if reset:after=0
            rows=self.db.execute("""SELECT f.seq,f.gone,f.snippet,f.path,e.name,e.kind,e.size,e.mtime,e.ctime,e.ino
                FROM apple_feed f LEFT JOIN entry e ON e.path=f.path
                WHERE f.seq>? ORDER BY f.seq LIMIT ?""",(after,limit+1)).fetchall()
        finally:self.db.rollback()
        items=[]
        parents={}
        budget=MAX_WIRE-512
        deadline=time.monotonic()+.275
        more=False
        try:
            for seq,gone,snippet,*row in rows:
                if len(items)==limit or (items and time.monotonic()>deadline):
                    more=True;break
                # Do not let one path from a superseded indexing policy block
                # every subsequent item in the guest's strictly validated batch.
                if not self.tree.allowed(row[0]):
                    after=seq
                    continue
                visible=False
                if not gone and row[2]:
                    try:visible=check_item(self.tree,parents,row,True,checked=True)
                    except (OSError,ValueError):pass
                item={'path':VOLUME+row[0]}
                if not visible:item['deleted']=True
                else:
                    body=''
                    if snippet and below(row[0],self.tree.home):
                        try:body=zlib.decompressobj().decompress(snippet,MAX_APPLE_TEXT).decode('utf-8','ignore')
                        except zlib.error:pass
                    item.update(dir=row[2]=='folder',size=row[3],mtime=row[4]//10**9,text=body)
                length=1+len(json.dumps(item,ensure_ascii=False,separators=(',',':')).encode())
                if length>budget:more=True;break
                budget-=length
                items.append(item)
                after=seq
        finally:
            for f in parents.values():os.close(f)
        # The guest rejects a more=true response without any records.
        # A page containing entirely obsolete paths has advanced its cursor,
        # so defer the next page to the next poll rather than wedging replay.
        return dict(epoch=current,after=after,reset=reset,enabled=True,more=more and bool(items),items=items)
    def query(self,scope,query,panel=False):
        # Panel input is user-entered text, never a query language. A scoped
        # Finder query still has the existing filters and larger result limit.
        if panel and (scope!=VOLUME or not isinstance(query,str) or len(query)>256
                      or not query.strip() or CONTROL.search(query)):return [],False
        if not isinstance(query,str) or len(query)>256 or '\0' in query:
            raise ValueError('query')
        if not isinstance(scope,str) or not below(scope,VOLUME):raise ValueError('volume')
        scope=scope[len(VOLUME):] or '/'
        if not self.tree.allowed(scope):return [],False
        items=[]
        parents={}
        seen=set()
        more=False
        query=fold(query.strip())
        term,where,args=(query,[],[]) if panel else criteria(query,scope)
        limit=MAX_PANEL_ITEMS if panel else MAX_ITEMS
        end=time.monotonic()+(.100 if panel else .35)
        try:
            ver=self.db.execute('PRAGMA data_version').fetchone()[0]
        except sqlite3.Error:
            ver=None
        if ver is not None and ver!=self._cache_ver:
            self._cache.clear()
            self._cache_ver=ver
        cache_key=(scope,query,panel)
        cached=self._cache.get(cache_key) if ver is not None else None
        if cached is not None:
            self._cache.move_to_end(cache_key)
            cand_rows,cached_more=cached
            try:
                for row,rank,is_text in cand_rows:
                    if time.monotonic()>=end:
                        more=True;break
                    try:
                        if not check_item(self.tree,parents,row,is_text):continue
                    except (OSError,ValueError):continue
                    if len(items)==limit:more=True;break
                    items.append({'path':VOLUME+row[0],'dir':row[2]=='folder','match':rank})
                return items,more or cached_more
            finally:
                for f in parents.values():os.close(f)
        collected=[]
        def batch(match,extra=(),params=(),source='entry e',order=''):
            nonlocal more
            if more:return
            if time.monotonic()>=end or (panel and len(items)>=limit):
                more=True;return
            sql=('SELECT e.path,e.name,e.kind,e.size,e.mtime,e.ctime,e.ino FROM '+source+
                 ' WHERE '+' AND '.join([*where,*extra] or ['1'])+' '+order+' LIMIT 160')
            for row in self.db.execute(sql,(*args,*params)):
                if time.monotonic()>=end:
                    more=True;return
                if row[0] in seen:continue
                is_text=(match=='text')
                try:
                    if not check_item(self.tree,parents,row,is_text):continue
                except (OSError,ValueError):continue
                if len(items)==limit:more=True;return
                seen.add(row[0])
                rank='exact' if row[1]==term else match
                collected.append((row,rank,is_text))
                items.append({'path':VOLUME+row[0],'dir':row[2]=='folder','match':rank})
        self.db.set_progress_handler(lambda:time.monotonic()>=end,1500)
        try:
            if not query:
                batch('name',('e.parent=?',),(scope,),order="ORDER BY e.kind='folder' DESC,e.name")
            elif not term:
                batch('name')
            else:
                by_name='entry e INDEXED BY by_name'
                batch('exact',('e.name=?',),(term,),by_name)
                batch('prefix',('e.name>? AND e.name<?',),(term,term+'\U0010ffff'),by_name,'ORDER BY e.name')
                # Pin FTS as the outer loop: with a kind or scope filter SQLite
                # otherwise repeats the full-text lookup once per file.
                if len(term)>=3:
                    literal='"'+term.replace('"','""')+'"'
                    batch('name',('names MATCH ?',),(literal,),'names CROSS JOIN entry e ON e.id=names.rowid')
                tokens=WORDS.findall(term)[:8]
                if tokens and len(term)>=2:
                    phrase=' AND '.join('"'+t+'"*' for t in tokens)
                    batch('text',('words MATCH ?',),(phrase,),'words CROSS JOIN entry e ON e.id=words.rowid')
            if ver is not None and not more:
                self._cache[cache_key]=(collected,more)
                if len(self._cache)>128:self._cache.popitem(last=False)
        except sqlite3.OperationalError as e:
            if e.sqlite_errorcode!=sqlite3.SQLITE_INTERRUPT and not (
                panel and (e.sqlite_errorcode&255) in (sqlite3.SQLITE_BUSY,sqlite3.SQLITE_LOCKED)):raise
            more=True
        finally:
            self.db.set_progress_handler(None,0)
            for f in parents.values():os.close(f)
        return items,more

def canonical(path):
    return path.is_absolute() and path.resolve()==path

def secure(path):
    if not canonical(path):raise ValueError('requires an absolute directory without symbolic links')
    path.mkdir(exist_ok=True,parents=True,mode=0o700)
    st=path.lstat()
    if not stat.S_ISDIR(st.st_mode) or st.st_uid!=os.geteuid() or st.st_mode&0o077:
        raise ValueError('directory must be private')

def guest_owner(fd):
    try:os.setxattr(fd,'user.idroid.owner',struct.pack('<II',501,20))
    except OSError as e:
        if e.errno not in (errno.ENOTSUP,errno.EOPNOTSUPP):raise

class Catalog:
    """Pause indexing without stopping IPC or requiring a volume remount."""
    def __init__(self,tree,dbpath,watch,period):
        self.tree,self.path,self.watch,self.period=tree,dbpath,watch,period
        self.writer=None
        self.reader=None
        self.enabled=None
        self.idle=IdlePages()
    def transition(self,enabled):
        if self.enabled==enabled:return False
        if not enabled:
            self.close()
            reject.cache_clear()
            # Remove only this service's known database files, under the
            # single-writer lock. No document, guest profile or cursor is removed.
            for suffix in ('','-wal','-shm','-journal'):
                Path(str(self.path)+suffix).unlink(missing_ok=True)
        else:
            self.reader=Reader(self.tree,database(self.path))
            self.stop=threading.Event()
            self.writer=Writer(self.tree,self.path,self.stop,self.watch,self.period)
            self.task=threading.Thread(target=self.writer.run,name='projected-search')
            self.task.start()
        self.idle=IdlePages()
        self.enabled=enabled
        return True
    def close(self):
        if self.writer:
            self.stop.set()
            self.task.join()
            self.reader.db.close()
            self.reader=self.writer=None
    def batch(self,req,reader=None):
        epoch=req.get('epoch','')
        after=req.get('after',0)
        limit=req.get('limit',MAX_APPLE_ITEMS)
        if type(after)!=int or not 0<=after<2**63 or not isinstance(epoch,str) or len(epoch)>128:
            raise ValueError('bad cursor')
        if type(limit)!=int or not 1<=limit<=MAX_APPLE_ITEMS:raise ValueError('bad limit')
        if not self.enabled:
            return dict(enabled=False,after=0,epoch='disabled',items=[],indexing=False,
                        more=False,reset=epoch!='disabled' or after!=0)
        result=(reader or self.reader).feed(epoch,after,limit)
        if reader is None and result['items']:self.idle.activity(len(result['items']))
        result['indexing']=self.writer.active
        return result

class Feeds:
    """Do bulk exports on a separate WAL snapshot, off the request loop.

    A page can check 128 paths over FUSE, costing hundreds of milliseconds.
    Keep panel requests responsive during a crawl. The worker has one bounded
    queue and its own read-only connection, with no timer once idle.
    """
    def __init__(self,inbox):
        self.inbox=inbox
        self.jobs=queue.Queue(maxsize=16)
        self.stop=threading.Event()
        self.task=threading.Thread(target=self.run,name='spotlight-feed')
        self.task.start()
    def run(self):
        catalog=self.inbox.catalog
        with contextlib.closing(sqlite3.connect(catalog.path.as_uri()+'?mode=ro',uri=True,timeout=.1)) as db:
            db.execute('PRAGMA cache_size=-8192')
            db.execute('PRAGMA mmap_size=268435456')
            reader=Reader(catalog.tree,db)
            idle=IdlePages()
            while not self.stop.is_set():
                try:
                    timeout=max(0,idle.due-time.monotonic()) if idle.rows>=1024 else None
                    job=self.jobs.get(timeout=timeout)
                except queue.Empty:
                    idle.release(db)
                    continue
                if job is None or self.stop.is_set():return
                try:
                    if self.inbox.setting():
                        rows=self.inbox.handle(*job,reader=reader)
                        if rows:idle.activity(rows)
                except (OSError,ValueError,RecursionError,sqlite3.Error):pass
    def close(self):
        self.stop.set()
        with contextlib.suppress(queue.Full):self.jobs.put_nowait(None)
        self.task.join()

class Inbox:
    def __init__(self,path,catalog):
        self.catalog=catalog
        self.feeds=None
        self.dir=os.open(path,FOLDER)
        guest_owner(self.dir)
        self.fd=LIBC.inotify_init1(os.O_NONBLOCK|os.O_CLOEXEC)
        if self.fd<0:raise OSError(ctypes.get_errno(),'inotify unavailable')
        if LIBC.inotify_add_watch(self.fd,os.fsencode(f'/proc/self/fd/{self.dir}'),0x88)<0:
            raise OSError(ctypes.get_errno(),'cannot watch inbox')
    def setting(self):
        try:fd=os.open('enabled',READ,dir_fd=self.dir)
        except FileNotFoundError:return True
        except OSError:return False
        try:
            st=os.fstat(fd)
            if not stat.S_ISREG(st.st_mode) or st.st_nlink!=1 or st.st_uid!=os.geteuid() or not 0<st.st_size<=8:
                return False
            return os.read(fd,9).strip()==b'1'
        except OSError:return False
        finally:os.close(fd)
    def handle(self,name,verb,token,reader=None):
        if str(uuid.UUID(token))!=token:return
        fd=os.open(name,READ,dir_fd=self.dir)
        try:
            st=os.fstat(fd)
            os.unlink(name,dir_fd=self.dir)
            if (not stat.S_ISREG(st.st_mode) or st.st_nlink!=1 or st.st_uid!=os.geteuid()
                or st.st_size<=0 or st.st_size>16384 or time.time()-st.st_mtime>5):return
            raw=os.read(fd,16385)
            if len(raw)!=st.st_size:return
        finally:os.close(fd)
        req=json.loads(raw.decode())
        if not isinstance(req,dict) or req.get('v')!=1 or req.get('id')!=token:return
        if verb=='sync':
            reply=self.catalog.batch(req,reader)
            result='batch-'+token+'.json'
        else:
            if self.catalog.enabled:
                panel=req.get('panel') is True
                if panel and st.st_mode&0o077:return
                items,more=self.catalog.reader.query(req.get('scope'),req.get('query'),panel)
                self.catalog.idle.activity(len(items))
                reply=dict(items=items,more=more,indexing=self.catalog.writer.active)
            else:reply=dict(items=[],more=False,indexing=False)
            result='reply-'+token+'.json'
        reply.update(v=1,id=token)
        text=json.dumps(reply,ensure_ascii=False,separators=(',',':')).encode()
        if len(text)>MAX_WIRE or (self.catalog.enabled and not self.setting()):return
        tmp='.'+result
        fd=os.open(tmp,os.O_WRONLY|os.O_CREAT|os.O_NOFOLLOW|os.O_EXCL|os.O_CLOEXEC,0o600,dir_fd=self.dir)
        try:
            guest_owner(fd)
            with os.fdopen(fd,'wb',closefd=False) as f:f.write(text)
            os.replace(tmp,result,src_dir_fd=self.dir,dst_dir_fd=self.dir)
        finally:
            os.close(fd)
            with contextlib.suppress(FileNotFoundError):os.unlink(tmp,dir_fd=self.dir)
        return len(reply['items'])
    def pump(self,stop):
        # A completed write/rename identifies exactly which request is ready.
        # Do not walk and stat the whole guest cache for every query, every
        # temporary file, and then once again for our own reply. Keep a
        # periodic sweep for startup, stale files, and event queue overflow.
        pending=set()
        sweep=0
        while not stop.is_set():
            if self.catalog.writer and self.catalog.writer.failed:return 1
            enabled=self.setting()
            if self.feeds and (not enabled or not self.feeds.task.is_alive()):
                self.feeds.close();self.feeds=None
            transition=self.catalog.transition(enabled)
            if enabled and not self.feeds:
                self.catalog.reader.db.execute('PRAGMA busy_timeout=8')
                self.catalog.reader.db.execute('PRAGMA cache_size=-16384')
                self.catalog.reader.db.execute('PRAGMA mmap_size=268435456')
                self.feeds=Feeds(self)
            if not enabled:self.catalog.watch.read(0)
            if transition or time.monotonic()>=sweep:
                now=time.time()
                with os.scandir(self.dir) as names:
                    for entry in names:
                        name=entry.name
                        if not IPC_FILE.fullmatch(name):continue
                        try:
                            purge=not enabled and name.lstrip('.').startswith(('batch-','reply-'))
                            age=now-entry.stat(follow_symlinks=False).st_mtime
                            if purge or abs(age)>(30 if name=='scope' else 5):
                                os.unlink(name,dir_fd=self.dir)
                            elif IPC_QUERY.fullmatch(name):pending.add(name)
                        except OSError:pass
                sweep=time.monotonic()+1
            while pending and not stop.is_set():
                if enabled!=self.setting():break
                name=pending.pop()
                match=IPC_QUERY.fullmatch(name)
                if not match:continue
                if self.feeds and match[1]=='sync':
                    # The periodic sweep retries a queue overflow; never block
                    # UI requests on the exporter. The guest uses one cursor.
                    with contextlib.suppress(queue.Full):
                        self.feeds.jobs.put_nowait((name,match[1],match[2]))
                    continue
                try:self.handle(name,match[1],match[2])
                except (OSError,ValueError,RecursionError,sqlite3.Error):pass
            if enabled:self.catalog.idle.release(self.catalog.reader.db)
            if not select.select([self.fd],[],[],.25)[0]:continue
            try:data=os.read(self.fd,262144)
            except BlockingIOError:continue
            pos=0
            while pos<len(data):
                _,mask,_,n=struct.unpack_from('iIII',data,pos)
                pos+=16
                raw=data[pos:pos+n].partition(b'\0')[0]
                pos+=n
                if mask&0x4000:sweep=0
                if raw.startswith((b'sync-',b'query-')) and raw.isascii():
                    name=raw.decode('ascii')
                    if IPC_QUERY.fullmatch(name):pending.add(name)
    def close(self):
        if self.feeds:self.feeds.close()
        os.close(self.fd)
        with os.scandir(self.dir) as names:
            for entry in names:
                if IPC_FILE.fullmatch(entry.name):
                    with contextlib.suppress(OSError):os.unlink(entry.name,dir_fd=self.dir)
        os.close(self.dir)

def validate_mount(mount,fixture):
    if not canonical(mount) or mount==Path('/') or not mount.is_dir():
        raise ValueError('invalid projection')
    if fixture:
        st=(mount/'.index-synthetic').lstat()
        if not stat.S_ISREG(st.st_mode) or st.st_uid!=os.geteuid() or st.st_size:
            raise ValueError('missing test fixture marker')
        return
    with open('/proc/self/mountinfo','rb') as mounts:
        for line in mounts:
            attrs,details=line.split(b' - ',1)
            path=re.sub(rb'\\([0-7]{3})',lambda m: bytes([int(m[1],8)]),attrs.split()[4])
            fstype,source,*_=details.split()
            if (os.fsencode(mount)==path and fstype in (b'fuse',b'fuse.tuxlinux')
                    and re.fullmatch(rb'TuxintoshLinux-[1-9][0-9]*',source)):return
    raise ValueError('filtered mount required')

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    for arg in ('mount','state','ipc'):
        parser.add_argument('--'+arg,type=Path,required=True)
    parser.add_argument('--home',required=True)
    parser.add_argument('--events',type=Path)
    parser.add_argument('--fixture',action='store_true',help='only for marked synthetic test trees')
    parser.add_argument('--scan-seconds',type=int,default=600)
    args=parser.parse_args()
    os.umask(0o077)
    # Keep background indexing below interactive display/audio threads.
    with contextlib.suppress(OSError):
        os.setpriority(os.PRIO_PROCESS, 0, 5)
    with contextlib.suppress(OSError, AttributeError):
        import ctypes
        ctypes.CDLL('libc.so.6').syscall(251, 1, 0, (2 << 13) | 6)
    stop=threading.Event()
    for signum in (signal.SIGINT,signal.SIGTERM):
        signal.signal(signum,lambda *_:stop.set())
    validate_mount(args.mount,args.fixture)
    for path in [args.state,args.ipc]+([args.events.parent] if args.events else []):
        if path.is_relative_to(args.mount):raise ValueError('private paths must be separate from mount')
        secure(path)
    if args.state==args.ipc:raise ValueError('separate the state and inbox')
    dbpath=args.state/'index.sqlite3'
    with contextlib.ExitStack() as cleanup:
        lock=os.open(args.state/'lock',os.O_WRONLY|os.O_CREAT|os.O_CLOEXEC|os.O_NOFOLLOW,0o600)
        cleanup.callback(os.close,lock)
        fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
        for suffix in ('','-wal','-shm','-journal'):
            try:st=Path(str(dbpath)+suffix).lstat()
            except FileNotFoundError:continue
            if st.st_nlink!=1 or not stat.S_ISREG(st.st_mode) or st.st_uid!=os.geteuid():
                raise ValueError('invalid index file')
        tree=Tree(args.mount,args.home)
        cleanup.callback(os.close,tree.root)
        watch=Notifications(args.events)
        cleanup.callback(watch.close)
        catalog=Catalog(tree,dbpath,watch,max(1 if args.fixture else 60,args.scan_seconds))
        cleanup.callback(catalog.close)
        inbox=Inbox(args.ipc,catalog)
        cleanup.callback(inbox.close)
        return inbox.pump(stop) or 0

if __name__=='__main__':
    try:sys.exit(main())
    except (ValueError,OSError,sqlite3.Error) as e:
        print('search: startup refused,',type(e).__name__,getattr(e,'errno',''),file=sys.stderr)
        sys.exit(1)
