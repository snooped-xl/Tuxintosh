# SPDX-License-Identifier: GPL-3.0-or-later
"""Route only app instances launched by this desktop to the audio and tray workers."""
from pathlib import Path
import contextlib,json,os,runpy,secrets,select,stat,subprocess,time

HERE=Path(__file__).resolve().parent

def mark_audio(env,token):
    entry='tuxintosh.session='+token
    env['PULSE_PROP']=(env.get('PULSE_PROP','')+' '+entry).strip()
    props=env.get('PIPEWIRE_PROPS','').strip()
    if not props:env['PIPEWIRE_PROPS']='{ '+entry+' }'
    elif props.startswith('{') and props.endswith('}'):
        env['PIPEWIRE_PROPS']=props[:-1]+' '+entry+' }'

class Worker:
    def __init__(self,name):
        self.name=name
        self.process=None
        self.tx=bytearray()
        self.rx=bytearray()
        self.retry=0
        self.failures=0
        self.ready=False

    def close(self):
        p=self.process
        self.process=None
        self.tx.clear()
        self.rx.clear()
        self.ready=False
        if p is None:return
        with contextlib.suppress(OSError):p.stdin.close()
        try:p.wait(1.2)
        except subprocess.TimeoutExpired:
            p.terminate()
            try:p.wait(.6)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
        if p.stdout:p.stdout.close()

    def start(self,box,env):
        p=subprocess.Popen(['/usr/bin/python3','-I',HERE/(self.name+'.py'),'--box',box],
                 env=env,stdin=subprocess.PIPE,stdout=subprocess.PIPE if self.name=='tray' else subprocess.DEVNULL,
                 bufsize=0,stderr=subprocess.DEVNULL,start_new_session=True)
        self.process=p
        os.set_blocking(p.stdin.fileno(),False)
        if p.stdout:os.set_blocking(p.stdout.fileno(),False)

    def send(self,msg):
        if self.process is None:return
        if len(self.tx)>131072:
            self.close()
            return
        self.tx.extend(json.dumps(msg,separators=(',',':'),ensure_ascii=False).encode('utf-8','replace')+b'\n')

    def pump(self,callback):
        p=self.process
        if not p:return
        if p.poll() is not None:raise BrokenPipeError
        if self.tx:
            try:n=os.write(p.stdin.fileno(),self.tx)
            except BlockingIOError:n=0
            if n:del self.tx[:n]
        if p.stdout:
            try:data=os.read(p.stdout.fileno(),65536)
            except BlockingIOError:return
            if not data:raise BrokenPipeError
            self.rx.extend(data)
            if len(self.rx)>131072:raise ValueError
            while b'\n' in self.rx:
                line,_,rest=self.rx.partition(b'\n')
                self.rx=rest
                state=json.loads(line)
                if isinstance(state,dict) and isinstance(state.get('active'),list):
                    self.ready=True
                    callback({t for t in state['active'] if isinstance(t,str)})

class Services:
    def __init__(self,root,log,write):
        self.box=Path(root)/'Users/darwin/Library/Caches/Apfelkern/TuxBridge'
        playback=runpy.run_path(str(HERE/'playback.py'))
        self.playback=playback['Playback'](self.box)
        self.window_playback=playback['WindowPlayback']
        self.routes={}
        self.pending={}
        self.suspended=False
        self.log=log
        self.write=write
        self.apps={}
        self.tray=Worker('tray')
        self.volume=Worker('volume')
        self.workers=(self.tray,self.volume)
        self.env=None
        self.active=set()
        self.idle=0
        self.next_check=0
        self.expire=0

    def enabled(self):
        try:
            info=self.box.lstat()
            return (stat.S_ISDIR(info.st_mode) and info.st_uid==os.getuid() and
                    not info.st_mode&0o077 and self.box.resolve()==self.box and
                    stat.S_ISREG((self.box/'active').lstat().st_mode) and
                    stat.S_ISFIFO((self.box/'tray-events').lstat().st_mode))
        except (OSError,RuntimeError):return False

    def sync(self,active):
        active &= self.apps.keys()
        for token in self.active ^ active:
            if token not in self.apps:continue
            inst=self.apps[token][0]
            marker=inst.portal/'tray-active'
            try:
                if token in active:self.write(marker,b'1')
                else:marker.unlink(missing_ok=True)
            except OSError:continue
        self.active=active

    def window(self,inst,pid):
        if not pid:return
        route=self.routes.get(inst.app_id)
        if inst.host_pid==pid and (not route or route.reader==pid or inst.app_id in self.pending):return
        inst.host_pid=pid
        if inst.meta.get('_session') or os.environ.get('TUX_WINDOW_AUDIO','1')!='1':return
        if route:
            self._reassign(inst,route,time.monotonic())
        elif not getattr(inst,'service_token',None) and self.enabled():
            try:self.routes[inst.app_id]=self.window_playback(inst.portal,pid)
            except (OSError,ValueError,RuntimeError):
                if self.log:self.log('Per-window playback unavailable')

    def _reassign(self,inst,route,now,attempt=0):
        # A running app inherited a particular sink name and config. Retire
        # only the previous reader, even when the new endpoint cannot be made.
        self.pending.pop(inst.app_id,None)
        token=getattr(inst,'service_token',None)
        try:route.publish(inst.host_pid)
        except (OSError,ValueError,RuntimeError):
            route.retire()
            if token not in self.apps:
                self._discard(inst)
                return
            delays=(.25,1,3)
            if attempt<len(delays):
                self.pending[inst.app_id]=(inst,attempt+1,now+delays[attempt])
            elif self.log:self.log('Per-window playback unavailable until the next reopen')
        if token in self.apps:
            self.volume.send({'route':token,'sink':route.name if route.reader else None})

    def _discard(self,inst):
        key=getattr(inst,'app_id',None)
        self.pending.pop(key,None)
        route=self.routes.pop(key,None)
        if route:
            route.close()
            token=getattr(inst,'service_token',None)
            if token in self.apps:self.volume.send({'route':token,'sink':None})

    def _send_app(self,w,token):
        inst,pid=self.apps[token]
        msg={'add':token,'pid':pid}
        if w is self.tray:msg.update(title=str(inst.meta.get("name") or "")[:180],
                                     icon=str(inst.meta.get("icon") or "")[:384])
        if w is self.volume:
            route=self.routes.get(getattr(inst,'app_id',None))
            if route and route.reader:msg['sink']=route.name
        w.send(msg)

    def prepare(self,inst,env,native=True):
        if not self.enabled():
            self._discard(inst)
            return
        inst.service_token=secrets.token_hex(16)
        mark_audio(env,inst.service_token)
        # Use the manager's runtime, never a private per-app display or arbitrary
        # desktop entry environment. Share only the bridge-selected service bus.
        self.env=os.environ.copy()
        if env.get('DBUS_SESSION_BUS_ADDRESS'):
            self.env['DBUS_SESSION_BUS_ADDRESS']=env['DBUS_SESSION_BUS_ADDRESS']
        self.idle=0
        if self.suspended:self.next_check=0
        # Start the sink alongside the tray worker. Either can be ready first.
        self.tick(time.monotonic(),starting=True)
        p=self.tray.process
        if p and not self.tray.ready:
            # Let a new watcher acquire its name before clients check for it.
            try:select.select([p.stdout],[],[],.45)
            except (ValueError,OSError):pass
            self.tick(time.monotonic(),starting=True)
        # Choose the app's route only after the wait. The reader can appear
        # or disappear during startup, and tick() can close these services.
        if self.suspended:
            self._discard(inst)
        elif self.env is not None:
            route=self.routes.get(getattr(inst,'app_id',None))
            if route:
                if route.acquire(env,self.env,native):return
                self._discard(inst)
            self.playback.prepare(env,self.env,native=native)

    def add(self,inst):
        token=getattr(inst,'service_token',None)
        if not token:return
        self.apps[token]=(inst,inst.client.pid)
        for w in self.workers:self._send_app(w,token)
        self.tick(time.monotonic())

    def remove(self,inst):
        self._discard(inst)
        token=getattr(inst,'service_token',None)
        if token not in self.apps:return
        self.sync(self.active-{token})
        del self.apps[token]
        for w in self.workers:w.send({'remove':token})
        if not self.apps:self.idle=time.monotonic()+8

    def resident(self,inst):
        return getattr(inst,'service_token',None) in self.active

    def show(self,inst):
        if self.resident(inst):self.tray.send({'raise':inst.service_token})

    def tick(self,now,starting=False):
        keep_tray = os.environ.get('TUX_SYSTEM_CONTROLS','1')!='0'
        keep_volume = (os.environ.get('TUX_HOST_MIXER_SYNC')=='1' or
                       (os.environ.get('TUX_HOST_MIXER_SYNC')!='0' and
                        os.environ.get('TUX_PRIVATE_BUS')=='1' and
                        os.environ.get('XDG_SESSION_DESKTOP')=='Tuxintosh'))
        if self.env is None:
            if ((keep_tray or keep_volume) and self.enabled() and
                    os.environ.get('DBUS_SESSION_BUS_ADDRESS','').startswith(('unix:path=','unix:abstract='))):
                self.env=os.environ.copy()
            else:
                return
        if not self.apps and not starting:
            if not self.idle:self.idle=now+8
            if now>=self.idle:
                if keep_tray or keep_volume:
                    if not keep_volume:self.volume.close()
                    if not keep_tray:self.tray.close()
                    self.playback.close()
                else:
                    self.close()
                    return
        if now>=self.next_check:
            unavailable=not self.enabled()
            if unavailable and not self.apps:
                self.close()
                return
            if unavailable and not self.suspended:
                # Stop publishing while the shared bridge is unavailable.
                # Preserve identities, process configs and the tray grace
                # period so recovery does not depend on a new app launch.
                for w in self.workers:w.close()
                self.playback.suspend()
                for route in self.routes.values():route.suspend()
                self.expire=now+6
            self.suspended=unavailable
            self.next_check=now+(.5 if unavailable else 2)
        if self.suspended:
            if self.expire and now>=self.expire:
                self.sync(set())
                self.expire=0
            return
        if self.apps or starting:
            self.playback.tick(self.env)
        for key,(inst,attempt,due) in list(self.pending.items()):
            if now>=due:self._reassign(inst,self.routes[key],now,attempt)
        for route in self.routes.values():route.tick(self.env)
        for w in self.workers:
            allow_idle = (w is self.tray and keep_tray) or (w is self.volume and keep_volume)
            if w.process is None and (now<w.retry or (not starting and not self.apps and not allow_idle)):continue
            try:
                if not w.process:
                    w.start(self.box,self.env)
                    for token in self.apps:self._send_app(w,token)
                w.pump(self.sync)
            except (OSError,ValueError,subprocess.SubprocessError):
                w.close()
                w.failures=min(w.failures+1,5)
                w.retry=now+min(30,2**(w.failures-1))
                self.log('Linux '+w.name+' helper unavailable, retry scheduled')
                if w is self.tray and not self.expire:self.expire=now+6
        if self.expire:
            if self.tray.ready:self.expire=0
            elif now>=self.expire:
                self.sync(set())
                self.expire=0

    def close(self):
        self.sync(set())
        for w in self.workers:w.close()
        for route in self.routes.values():route.close()
        self.routes.clear()
        self.pending.clear()
        self.suspended=False
        self.next_check=0
        self.playback.close()
        self.env=None
        self.idle=self.expire=0
