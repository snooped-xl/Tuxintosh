# SPDX-License-Identifier: GPL-3.0-or-later
"""Session-local portal routing. The only bus we update is our own login's
dbus-run-session child. No user service, global configuration or systemd import.
"""
import os
import re
import shutil
import signal
import socket
import stat
import struct
import subprocess
import tempfile
import time
from pathlib import Path

HERE=Path(__file__).resolve().parent
BUS=re.compile(r'unix:path=(/tmp/dbus-[a-zA-Z0-9]{6,32})(?:,guid=[a-fA-F0-9]{32})?')
ADDRESS='DBUS_SESSION_BUS_ADDRESS'
ACTIVATE=('DISPLAY','WAYLAND_DISPLAY','XAUTHORITY','XDG_CURRENT_DESKTOP',
          'XDG_SESSION_DESKTOP','XDG_SESSION_TYPE','XDG_RUNTIME_DIR',
          'GDK_BACKEND','QT_QPA_PLATFORM','HYPRLAND_INSTANCE_SIGNATURE')
XDPH='org.freedesktop.impl.portal.desktop.hyprland'
GTK='org.freedesktop.impl.portal.desktop.gtk'
FRONT='org.freedesktop.portal.Desktop'
NOTIF='org.freedesktop.Notifications'
PORTAL_DIRS=('/usr/libexec','/usr/lib','/usr/lib/xdg-desktop-portal',
             '/usr/local/libexec','/usr/local/lib')
DBUS_SERVICES=Path('/usr/share/dbus-1/services')
SILENT=dict(stdin=subprocess.DEVNULL,stderr=subprocess.DEVNULL,close_fds=True)
PORTAL_FILES=Path('/usr/share/xdg-desktop-portal/portals')

def find_portal_bin(service,binary,dirs=PORTAL_DIRS,services=DBUS_SERVICES):
    for directory in dirs:
        candidate=Path(directory)/binary
        if candidate.is_file() and os.access(candidate,os.X_OK):
            return str(candidate)
    descriptor=Path(services)/(service+'.service')
    try:
        for line in descriptor.read_text(encoding='utf-8',errors='replace').splitlines():
            if line.startswith('Exec='):
                cmd=line.split('=',1)[1].strip().split()
                if cmd and os.path.isabs(cmd[0]) and os.path.isfile(cmd[0]) and os.access(cmd[0],os.X_OK):
                    return cmd[0]
    except OSError:
        pass
    return str(Path('/usr/libexec')/binary)

BINS={XDPH:find_portal_bin(XDPH,'xdg-desktop-portal-hyprland'),
      GTK:find_portal_bin(GTK,'xdg-desktop-portal-gtk'),
      FRONT:find_portal_bin(FRONT,'xdg-desktop-portal')}

def private_dir(p):
    s=p.lstat()
    return p.is_absolute() and p.resolve()==p and stat.S_ISDIR(s.st_mode) and s.st_uid==os.getuid() and not s.st_mode&0o077

def owned_socket(path):
    st=path.lstat()
    return stat.S_ISSOCK(st.st_mode) and st.st_uid==os.getuid()

def parent_pid(pid):
    return int(Path('/proc',str(pid),'stat').read_text().rsplit(') ',1)[1].split()[1])

def ancestor(pid):
    here=os.getpid()
    for _ in range(40):
        here=parent_pid(here)
        if here<=1:return False
        if here==pid:return True
    return False

def private_bus(env):
    """Check both the address and process ancestry before any bus operation."""
    if env.get('XDG_SESSION_DESKTOP')!='Tuxintosh' or env.get('TUX_PRIVATE_BUS')!='1':return False
    if 'Hyprland' not in env.get('XDG_CURRENT_DESKTOP','').split(':'):return False
    m=BUS.fullmatch(env.get(ADDRESS,''))
    if not m:return False
    try:
        path=Path(m[1])
        if not owned_socket(path) or path.resolve()!=path:return False
        with socket.socket(socket.AF_UNIX,socket.SOCK_STREAM) as s:
            s.settimeout(.12)
            s.connect(str(path))
            pid,uid,_=struct.unpack('3i',s.getsockopt(socket.SOL_SOCKET,socket.SO_PEERCRED,12))
        if uid!=os.getuid() or pid<=1:return False
        if not Path('/proc',str(pid),'exe').samefile('/usr/bin/dbus-daemon'):return False
        owner=parent_pid(pid)
        if owner<=1 or not Path('/proc',str(owner),'exe').samefile('/usr/bin/dbus-run-session'):return False
        return ancestor(owner)
    except (OSError,ValueError,IndexError,RuntimeError):pass
    return False

def clean(source):
    env=source.copy()
    for k in ('WAYLAND_SOCKET','DBUS_STARTER_ADDRESS','DBUS_STARTER_BUS_TYPE','DBUS_SESSION_BUS_PID',
              'GTK_USE_PORTAL','XDG_ACTIVATION_TOKEN','DESKTOP_STARTUP_ID','XDG_DESKTOP_PORTAL_DIR',
              'QT_QPA_PLATFORMTHEME','TUX_PICKER_WAYLAND','TUX_PICKER_DISPLAY',
              'SUDO_ASKPASS','TUXINTOSH_CONSENT_DIR','TUXINTOSH_CONSENT_WAYLAND'):
        env.pop(k,None)
    return env

def activation(env):
    # Never --systemd/--all. Empty values erase a previous boot's display.
    if not BUS.fullmatch(env.get(ADDRESS,'')):
        raise ValueError('refusing to update a non-private bus')
    args=['/usr/bin/dbus-update-activation-environment',*(k+'='+env.get(k,'') for k in ACTIVATE)]
    subprocess.run(args,env=env,stdout=subprocess.DEVNULL,timeout=.65,check=True,**SILENT)

def stop(p):
    if p is None or p.poll() is not None:return
    try:
        p.terminate()
        try:p.wait(timeout=.45)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait(timeout=.35)
    except (OSError,subprocess.TimeoutExpired):pass

def sole_login(env):
    """Only route an exclusive, local Tuxintosh graphical login this way."""
    sid = env.get('XDG_SESSION_ID', '')
    if not re.fullmatch('[A-Za-z0-9][A-Za-z0-9_-]{0,63}', sid):
        return False
    uid = str(os.getuid())
    def query(*parts):
        return subprocess.check_output(['/usr/bin/loginctl', '--no-pager', *parts],
            stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=1, text=True)
    # The launcher moves the Mac into a user-manager scope for memory
    # accounting. loginctl's "self" then has no session. Verify the inherited
    # ID against logind and the actual login leader above dbus-run-session.
    props = dict(s.split('=',1) for s in query('show-session',sid,'-p','Id','-p','User',
        '-p','Type','-p','Remote','-p','Class','-p','Active','-p','Leader').splitlines() if '=' in s)
    if any(props.get(k) != v for k,v in dict(Id=sid,User=uid,Type='wayland',
                                             Remote='no',Class='user',Active='yes').items()):
        return False
    leader=props.get('Leader','')
    if not leader.isdecimal() or int(leader)<=1 or not ancestor(int(leader)):
        return False
    rows = [line.split() for line in query('list-sessions','--no-legend').splitlines()]
    return [row[0] for row in rows if len(row)>1 and row[1]==uid] == [sid]


def login_bus(env):
    """Use the normal per-user service bus. Never move or replace an existing portal.

    The display manager starts the login keyring here. Private session buses
    cannot see it, even though disk-backed account lists are shared.
    """
    if env.get('TUX_PRIVATE_APP_BUS') == '1':
        return None
    try:
        runtime = Path(env['XDG_RUNTIME_DIR'])
        if runtime != Path('/run/user')/str(os.getuid()) or not private_dir(runtime):
            return None
        endpoint = runtime/'bus'
        if not owned_socket(endpoint) or not sole_login(env):
            return None
        address = 'unix:path='+str(endpoint)
        # Only query public service ownership. Do not activate a keyring,
        # examine its contents, or modify the user bus's activation environment.
        names = subprocess.check_output(['/usr/bin/dbus-send','--bus='+address,
            '--print-reply=literal','--reply-timeout=500','--dest=org.freedesktop.DBus',
            '/org/freedesktop/DBus','org.freedesktop.DBus.ListNames'], env=env,
            stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=1, text=True).split()
        if 'org.freedesktop.DBus' not in names or any(n in names for n in BINS):
            return None
        return address
    except (OSError,IndexError,KeyError,ValueError,subprocess.SubprocessError):
        return None


def portal_registry(directory):
    """Resolve chooser and activation backends only for our own frontend.

    A per-user *-portals.conf can launch a different file chooser on the
    outer display. Keep the normal profile and XDG config for child apps.
    """
    registry=directory/'portals'
    registry.mkdir(mode=0o700)
    for name in ('gtk','hyprland','gnome-keyring'):
        descriptor=PORTAL_FILES/(name+'.portal')
        if descriptor.is_file():
            (registry/descriptor.name).symlink_to(descriptor)
    config=('[preferred]\ndefault=hyprland;gtk\n'
            'org.freedesktop.impl.portal.FileChooser=gtk\n'
            'org.freedesktop.impl.portal.AppChooser=gtk\n'
            'org.freedesktop.impl.portal.OpenURI=gtk\n'
            'org.freedesktop.impl.portal.Settings=gtk\n'
            'org.freedesktop.impl.portal.ScreenCast=hyprland\n'
            'org.freedesktop.impl.portal.Screenshot=hyprland\n')
    if (registry/'gnome-keyring.portal').exists():
        config+='org.freedesktop.impl.portal.Secret=gnome-keyring\n'
    for name in ('hyprland-portals.conf','portals.conf'):
        (registry/name).write_text(config,encoding='ascii')
    return str(registry)


class SessionPortals:
    def __init__(self,host_env,nested_env,run_dir):
        self.host=clean(host_env)
        self.nested=clean(nested_env)
        self.run=Path(run_dir)
        self.children={}
        self.directory=None
        self.changed=False
        self.probe=None
        self.active=False
        self.ready=False
        self.retry_after={}
        self.reason='idle'
        self.shared_login=False

    def _prepare(self):
        runtime=Path(self.host.get('XDG_RUNTIME_DIR',''))
        if not private_dir(self.run) or not private_dir(runtime):raise ValueError('insecure session directory')
        if self.nested.get(ADDRESS)!=self.host[ADDRESS]:raise ValueError('session bus mismatch')
        way=Path(self.nested.get('WAYLAND_DISPLAY',''))
        if not way.is_absolute():raise ValueError('nested display is not absolute')
        way=way.resolve(strict=True)
        outer=runtime/self.host.get('WAYLAND_DISPLAY','')
        if not owned_socket(outer) or not owned_socket(way) or way.samefile(outer):
            raise ValueError('invalid display pair')
        # An auxiliary XWayland satellite uses its own socket and no host cookie.
        display=self.nested.get('DISPLAY','')
        if not re.fullmatch(r':[0-9]{1,6}(?:\.\d+)?',display) or display==self.host.get('DISPLAY'):
            display=''
        self.nested.pop('XAUTHORITY',None)
        self.nested.pop('DISPLAY',None)
        for key in ('HYPRLAND_INSTANCE_SIGNATURE','HYPRLAND_CMD','HYPRLAND_IPC_SOCKET',
                    'HYPRLAND_CONFIG','HYPRLAND_DEBUG','HYPRLAND_TRACE',
                    'HYPRLAND_NO_SD_VARS','HYPRLAND_NO_SD_TARGET','HYPRLAND_NO_SD_NOTIFY'):
            self.nested.pop(key,None)
        if display:self.nested['DISPLAY']=display
        # Helpers started by OpenURI inherit these settings. Confined clients
        # can still use the nested X server if the Wayland path is hidden.
        self.nested.update(WAYLAND_DISPLAY=str(way),GDK_BACKEND='wayland,x11' if display else 'wayland',
                           QT_QPA_PLATFORM='wayland;xcb' if display else 'wayland',
                           XDG_RUNTIME_DIR=str(runtime),XDG_CURRENT_DESKTOP='Hyprland',
                           XDG_SESSION_TYPE='wayland',XDG_SESSION_DESKTOP='Tuxintosh')
        # Keep the picker path a single safe token even when the bundle or
        # application contains spaces. XDPH may invoke the command via a shell.
        safe=self.run if re.fullmatch(r'/[a-zA-Z0-9_./-]+',str(self.run)) else Path('/tmp')
        self.directory=Path(tempfile.mkdtemp(prefix='tux-xdph-',dir=safe))
        picker=self.directory/'hyprland-share-picker'
        if not os.access(HERE/'session-picker',os.X_OK):raise ValueError('missing picker wrapper')
        picker.symlink_to(HERE/'session-picker')
        cfg=self.directory/'hypr'
        cfg.mkdir(mode=0o700)
        (cfg/'xdph.conf').write_text('screencopy {\n    custom_picker_binary = '+str(picker)+'\n}\n')
        self.capture=dict(self.host,XDG_CONFIG_HOME=str(self.directory),TUX_PICKER_WAYLAND=str(way),
                          TUX_PICKER_DISPLAY=display,PATH=str(self.directory)+':/usr/bin:/bin')
        # Only the backend sees the original display and PipeWire instance.
        # The wrapper changes display for the picker, preserving source lists.
        self.ui=dict(self.nested,GTK_USE_PORTAL='0')
        self.front=dict(self.ui,XDG_DESKTOP_PORTAL_DIR=portal_registry(self.directory))
        for key in ('GDK_BACKEND','QT_QPA_PLATFORM'):
            if not self.host.get(key):self.host[key]='wayland'

    def _spawn(self,name):
        if name==NOTIF:
            helper=HERE/'session-notifications.py'
            if not helper.is_file():return
            proc=subprocess.Popen(['/usr/bin/python3','-I',str(helper)],env=self.ui,
                                  stdout=subprocess.DEVNULL,start_new_session=True,**SILENT)
            self.children[name]=proc
            return
        args=[BINS[name]]
        if name!=XDPH and not self.shared_login:args.append('--replace')
        env={XDPH:self.capture, GTK:self.ui, FRONT:self.front}[name]
        proc=subprocess.Popen(args,env=env,
                              stdout=subprocess.DEVNULL,start_new_session=True,**SILENT)
        self.children[name]=proc

    def _release_private_xdph(self):
        # On Tuxintosh's own private dbus-run-session bus, the host Qt window
        # can D-Bus-activate xdg-desktop-portal-hyprland before linux-apps boots.
        # XDPH has no --replace flag, so stop that pre-boot instance on our own
        # private bus before spawning the picker-configured one.
        if (self.shared_login or not BUS.fullmatch(self.host.get(ADDRESS,''))
                or not private_bus(self.host) or not os.access(BINS[XDPH],os.X_OK)):
            return
        try:
            out=subprocess.check_output(['/usr/bin/dbus-send','--bus='+self.host[ADDRESS],
                '--print-reply=literal','--reply-timeout=450','--dest=org.freedesktop.DBus',
                '/org/freedesktop/DBus','org.freedesktop.DBus.GetConnectionUnixProcessID',
                'string:'+XDPH],env=self.host,timeout=1,text=True,**SILENT).split()
            if len(out)!=2 or out[0]!='uint32' or not out[1].isdecimal():
                return
            pid=int(out[1])
            if pid<=1 or pid==os.getpid():
                return
            proc=Path('/proc',str(pid))
            if proc.stat().st_uid!=os.getuid() or not (proc/'exe').samefile(BINS[XDPH]):
                return
            os.kill(pid,signal.SIGTERM)
            deadline=time.monotonic()+.5
            while time.monotonic()<deadline:
                if not proc.exists():
                    break
                time.sleep(.03)
        except (OSError,ValueError,subprocess.SubprocessError):
            pass

    def _start_backends(self,address):
        # An explicit environment per child avoids importing a display into
        # the global user manager, including on a failed login-bus attempt.
        self.shared_login=bool(address)
        for env in (self.ui,self.capture,self.nested,self.front):
            env[ADDRESS]=address or self.host[ADDRESS]
        if not self.shared_login:
            self._release_private_xdph()
        self._spawn(NOTIF)
        self._spawn(GTK)
        pending=[GTK]
        try:
            self._spawn(XDPH)
            pending.append(XDPH)
        except FileNotFoundError:
            pass
        pending.append(FRONT)
        self.active=True
        self.ready=False
        self.pending=pending
        self.reason='waiting for portal ownership'
        self.until=time.monotonic()+5.
        self.next_check=0.

    def start(self):
        if self.active:return True
        if not private_bus(self.host):
            self.reason='not a private Tuxintosh login'
            return False
        try:
            self._prepare()
            address = login_bus(self.host)
            # Keep private D-Bus activation on the nested display even when
            # sandboxed clients need the login bus for their systemd scopes.
            self.changed=True
            activation(self.nested.copy())
            self._start_backends(address)
            return True
        except (OSError,ValueError,subprocess.SubprocessError,RuntimeError) as exc:
            self.close()
            self.reason='startup failed: '+type(exc).__name__
            return False

    def _clear_probe(self):
        stop(self.probe)
        if self.probe is not None:self.probe.stdout.close()
        self.probe=None

    def _fallback(self):
        self._clear_probe()
        if self.shared_login:
            # The bus was free at the initial check, but another service may
            # have won activation since then. Never replace or signal it.
            for child in reversed(tuple(self.children.values())):stop(child)
            self.children.clear()
            try:
                self._start_backends(None)
                return
            except OSError:pass
        # Even without an optional capture backend, use our chooser registry.
        if FRONT not in self.children and GTK in self.children and self.children[GTK].poll() is None:
            try:
                self._spawn(FRONT)
                self.pending=[FRONT]
                self.until=time.monotonic()+5.
                self.next_check=0.
                return
            except OSError:pass
        # Private activation already points to the auxiliary display. Don't
        # hold app requests indefinitely if an optional backend is missing.
        self.ready=True
        self.reason='private portal activation fallback'

    def tick(self):
        # Check actual ownership without auto-activation. The frontend must
        # also own its name before a client can issue its first OpenURI.
        if not self.active:return
        now=time.monotonic()
        if self.ready:
            # A chooser crash must not tear down an unrelated live share.
            # Retry only the failed child. A competing login service keeps
            # its name since we never use --replace on the shared bus.
            for name,child in self.children.items():
                if child.poll() is None or now<self.retry_after.get(name,0.):continue
                self.retry_after[name]=now+30.
                try:self._spawn(name)
                except OSError:pass
            return
        try:
            name=self.pending[0]
            child=self.children[name]
            if child.poll() is not None or now>=self.until:
                self._fallback()
                return
            if self.probe is not None:
                if self.probe.poll() is None:
                    if now<self.probe_expiry:return
                    stop(self.probe)
                data=self.probe.stdout.read(256).split()
                self._clear_probe()
                if data:
                    if data!=[b'uint32',str(child.pid).encode()]:
                        self._fallback()
                        return
                    self.pending.pop(0)
                    if not self.pending:
                        self.ready=True
                        self.reason='session portals registered'
                        return
                    name=self.pending[0]
                    if name==FRONT:
                        self._spawn(FRONT)
                        self.until=now+5.
                    self.next_check=0.
            if now>=self.next_check:
                self.probe=subprocess.Popen(['/usr/bin/dbus-send','--bus='+self.nested[ADDRESS],
                  '--print-reply=literal','--reply-timeout=450','--dest=org.freedesktop.DBus',
                  '/org/freedesktop/DBus','org.freedesktop.DBus.GetConnectionUnixProcessID',
                  'string:'+name],
                  env=self.host,stdout=subprocess.PIPE,**SILENT)
                self.next_check=now+.15
                self.probe_expiry=now+.8
        except (OSError,subprocess.SubprocessError):
            self._fallback()

    def close(self):
        self.active=False
        self.ready=False
        self._clear_probe()
        if self.changed and private_bus(self.host):
            try:activation(self.host)
            except (OSError,ValueError,subprocess.SubprocessError):pass
        self.changed=False
        self.nested[ADDRESS]=self.host[ADDRESS]
        self.shared_login=False
        for child in reversed(tuple(self.children.values())):stop(child)
        self.children.clear()
        self.retry_after.clear()
        if self.directory:
            shutil.rmtree(self.directory,ignore_errors=True)
            self.directory=None
        self.reason='closed'
