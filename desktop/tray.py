#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Bridge managed Linux StatusNotifierItems to the guest's native menu bar.

Only the launch manager writes the session/PID map. The guest sees random
handles, visible menu nodes and pixels, never D-Bus names or object paths.
"""
import argparse
import base64
import functools
import io
import json
import os
from pathlib import Path
import re
import runpy
import secrets
import signal
import stat
import struct
import time
import unicodedata

HERE = Path(__file__).resolve().parent

import dbus
import dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

WATCH = "org.kde.StatusNotifierWatcher"
WATCH_PATH = "/StatusNotifierWatcher"
ITEM = "org.kde.StatusNotifierItem"
ALT = "org.freedesktop.StatusNotifierItem"
MENU = "com.canonical.dbusmenu"
PROPS = "org.freedesktop.DBus.Properties"
BUS = "org.freedesktop.DBus"
BUS_PATH = "/org/freedesktop/DBus"
MAX_ITEMS = 24
MAX_BYTES = 1024 * 1024
MAX_NODES = 160
END = GLib.IO_ERR | GLib.IO_HUP | GLib.IO_NVAL


def clean(s, n=160):
    if not isinstance(s, str):
        return ""
    return "".join(c if unicodedata.category(c) not in ("Cc", "Cf", "Cs") else " "
                   for c in s[:n]).strip()


def integer(value, default=0):
    return int(value) if isinstance(value, int) and -(1 << 31) <= value < (1 << 31) else default


def path_ok(path):
    return isinstance(path, str) and len(path) < 512 and bool(
        re.fullmatch(r"/(?:[A-Za-z0-9_]+(?:/[A-Za-z0-9_]+)*)?", path))


def session_for(pid, apps):
    """Accept a managed sender or its child. Never inspect app files or environment."""
    if not apps or pid < 2:
        return None
    for _ in range(20):
        try:
            proc = Path('/proc') / str(pid)
            if proc.stat().st_uid != os.getuid():
                return None
            rest = (proc / 'stat').read_bytes().rsplit(b') ', 1)[1].split()
            ppid, group, sid = map(int, rest[1:4])
        except (OSError, IndexError, ValueError):
            return None
        for key, app in apps.items():
            # The manager uses start_new_session=True. A short-lived wrapper
            # may already have exited while its client retains the session.
            if app['pid'] in (pid, sid, group):
                return key
        if ppid < 2 or ppid == pid:
            return None
        pid = ppid
    return None


def png(pixmap):
    # SNI's signed sizes and uncompressed, network-order ARGB32 avoid
    # invoking a file decoder on untrusted app-supplied payloads.
    if not isinstance(pixmap, (list, tuple)):
        return ""
    choices = []
    for entry in pixmap[:32]:
        if not isinstance(entry, (list, tuple)) or len(entry) != 3:
            continue
        w, h, data = entry
        if (not isinstance(w, int) or not isinstance(h, int)
                or not 1 <= w <= 512 or not 1 <= h <= 512
                or not isinstance(data, bytes) or len(data) != w * h * 4):
            continue
        choices.append((int(w), int(h), data))
    if not choices:
        return ""
    w, h, data = min(choices, key=lambda e: (min(e[:2]) < 32, abs(max(e[:2]) - 40)))
    from PIL import Image
    image = Image.frombytes("RGBA", (w, h), data, "raw", "ARGB")
    if image.getbbox() is None:
        return ""
    image.thumbnail((40, 40))
    out = io.BytesIO()
    image.save(out, "PNG")
    return base64.b64encode(out.getvalue()).decode("ascii")


@functools.lru_cache(maxsize=96)
def system_icon(name):
    # Resolve theme names using the system icon installation only. Never
    # open an arbitrary IconThemePath, absolute filename or URI from a client.
    if not re.fullmatch(r"[a-zA-Z0-9_+.-]{1,128}", name) or name.startswith("."):
        return ""
    try:
        import gi
        gi.require_version("Gtk", "3.0")
        from gi.repository import Gtk
        icons = Gtk.IconTheme.new()
        icons.set_search_path(["/usr/share/icons", "/usr/share/pixmaps"])
        icons.set_custom_theme("Adwaita")
        found = icons.lookup_icon(name, 40, Gtk.IconLookupFlags.FORCE_SIZE)
        if found:
            path = Path(found.get_filename()).resolve()
            if not any(Path(root) in path.parents for root in ("/usr/share/icons", "/usr/share/pixmaps")):
                return ""
            pix = found.load_icon()
            ok, data = pix.save_to_bufferv("png", [], [])
            if ok and len(data) <= 16384:
                return base64.b64encode(data).decode("ascii")
    except (OSError, ImportError, RuntimeError, ValueError, TypeError, GLib.Error):
        pass
    return ""


def layout_nodes(root):
    left = MAX_NODES
    seen = {0}
    clickable = set()
    opened = {0}
    def descend(node, depth, enabled=True):
        nonlocal left
        if (depth > 6 or not isinstance(node, (list, tuple)) or len(node) != 3
                or not isinstance(node[2], (list, tuple))):
            return []
        out = []
        for child in node[2]:
            if left == 0:
                break
            left -= 1
            if not isinstance(child, (list, tuple)) or len(child) != 3:
                continue
            ident, p, _ = child
            ident = integer(ident)
            if ident in seen or not isinstance(p, dict) or not p.get("visible", True):
                continue
            seen.add(ident)
            label = re.sub(r"_(.)", r"\1", clean(p.get("label"), 320))[:160]
            sep = p.get("type") == "separator"
            on = bool(enabled and p.get("enabled", True) and not sep)
            children = descend(child, depth+1, on) if not sep else []
            toggle = p.get("toggle-type", "")
            if toggle not in ("checkmark", "radio"):
                toggle = ""
            if not label and not sep and not children:
                continue
            if on:
                if children or p.get("children-display") == "submenu":
                    opened.add(ident)
                else:
                    clickable.add(ident)
            out.append(dict(id=ident, label=label, separator=sep, enabled=on, toggle=toggle,
                            state=int(p.get("toggle-state") == 1), children=children))
        return out
    return descend(root, 1), clickable, opened


class Watcher(dbus.service.Object):
    """Only exported if the desktop doesn't already have an SNI watcher."""
    def __init__(self, host):
        self.host = host
        super().__init__(host.bus, WATCH_PATH)

    @dbus.service.method(dbus.INTROSPECTABLE_IFACE, in_signature='', out_signature='s',
                         path_keyword='object_path', connection_keyword='connection')
    def Introspect(self, object_path, connection):
        # QSystemTrayIcon uses property metadata from introspection before
        # attempting Properties.Get. dbus-python exports only methods/signals.
        xml = super().Introspect(object_path, connection)
        tag = '<interface name="' + WATCH + '">'
        return xml.replace(tag, tag +
            '<property name="IsStatusNotifierHostRegistered" type="b" access="read"/>' +
            '<property name="RegisteredStatusNotifierItems" type="as" access="read"/>' +
            '<property name="ProtocolVersion" type="i" access="read"/>')

    def props(self):
        return dict(RegisteredStatusNotifierItems=dbus.Array(list(self.host.entries), signature='s'),
                    IsStatusNotifierHostRegistered=dbus.Boolean(True), ProtocolVersion=dbus.Int32(0))

    @dbus.service.method(PROPS, in_signature='ss', out_signature='v')
    def Get(self, interface, name):
        values = self.GetAll(interface)
        if name not in values:
            raise dbus.DBusException("Unknown property", name=PROPS + ".UnknownProperty")
        return values[name]

    @dbus.service.method(PROPS, in_signature='s', out_signature='a{sv}')
    def GetAll(self, interface):
        return self.props() if interface in ('', WATCH) else {}

    @dbus.service.method(WATCH, in_signature='s', out_signature='', sender_keyword='sender')
    def RegisterStatusNotifierItem(self, value, sender=None):
        self.host.register(str(value), sender)

    @dbus.service.method(WATCH, in_signature='s', out_signature='')
    def RegisterStatusNotifierHost(self, value):
        pass  # This process is also the built-in host.

    @dbus.service.signal(WATCH, signature='s')
    def StatusNotifierItemRegistered(self, value):
        pass

    @dbus.service.signal(WATCH, signature='s')
    def StatusNotifierItemUnregistered(self, value):
        pass

    @dbus.service.signal(WATCH, signature='')
    def StatusNotifierHostRegistered(self):
        pass

    @dbus.service.signal(WATCH, signature='')
    def StatusNotifierHostUnregistered(self):
        pass

    @dbus.service.signal(PROPS, signature='sa{sv}as')
    def PropertiesChanged(self, interface, changed, invalidated):
        pass

    def changed(self):
        self.PropertiesChanged(WATCH, {"RegisteredStatusNotifierItems":
                                self.props()["RegisteredStatusNotifierItems"]}, [])


def ignore(*args):
    pass


class Item:
    def __init__(self, host, owner, path, interface, app):
        self.host, self.owner, self.path, self.interface = host, owner, path, interface
        self.app = app
        self.token = secrets.token_hex(16)
        self.menu = None
        self.nodes, self.can_click, self.can_open = [], set(), {0}
        self.public = None
        self.layout_pending = False
        self.closed = self.pending = self.loading = self.again = False
        self.reading_layout = self.layout_again = False
        self.errors = 0

    def schedule(self, delay=85):
        if self.closed or self.pending:
            return
        self.pending = True
        GLib.timeout_add(delay, self.read)

    def read(self):
        self.pending = False
        if self.closed:
            return
        if self.loading:
            self.again = True
            return
        self.loading = True
        def failed(*args):
            self.loading = False
            if self.closed:
                return
            self.errors += 1
            if self.errors == 1:
                self.interface = ALT if self.interface == ITEM else ITEM
                self.schedule(1)
            elif self.errors <= 4:
                self.interface = ITEM
                self.schedule(500 * self.errors)
        def update(props=None, *args):
            self.loading = False
            if self.closed:
                return
            if not isinstance(props, dict) or not props:
                return failed()
            self.errors = 0
            self.update(props)
            if self.again:
                self.again = False
                self.schedule()
        self.host.call(self.owner, self.path, PROPS, "GetAll", "s", (self.interface,), update, failed)

    def update(self, p):
        tip = p.get("ToolTip")
        tooltip = ""
        if isinstance(tip, (tuple, list)) and len(tip) == 4:
            tooltip = "\n".join(filter(None, [clean(tip[2]), clean(tip[3], 320)]))
        info = self.host.apps[self.app]
        title = clean(p.get("Title")) or clean(info.get("title")) or clean(p.get("Id")) or "Linux"
        menu = p.get("Menu")
        menu = str(menu) if path_ok(menu) and menu not in ("/", "/NO_DBUSMENU") else None
        if self.menu != menu:
            self.menu = menu
            self.nodes, self.can_click, self.can_open = [], set(), {0}
            if menu:
                self.layout()
        self.public = None
        if p.get("Status") != "Passive":
            icon = ""
            for prefix in (("AttentionIcon", "Icon") if p.get("Status") == "NeedsAttention" else ("Icon",)):
                icon = png(p.get(prefix+"Pixmap")) or system_icon(clean(p.get(prefix+"Name")))
                if icon:
                    break
            self.public = dict(id=self.token, title=title, tooltip=tooltip or title,
                               icon=icon or system_icon(clean(info.get("icon"))),
                               menuOnly=bool(p.get("ItemIsMenu", False)))
        self.host.changed()

    def queue_layout(self):
        if self.closed or self.layout_pending:
            return
        self.layout_pending = True
        GLib.timeout_add(50, self.layout)

    def layout(self):
        self.layout_pending = False
        if self.closed or not self.menu:
            return
        if self.reading_layout:
            self.layout_again = True
            return
        self.reading_layout = True
        path = self.menu
        def got(revision=None, tree=None, *args):
            self.reading_layout = False
            if self.closed:
                return
            if self.menu == path and tree is not None:
                self.nodes, self.can_click, self.can_open = layout_nodes(tree)
                self.host.changed()
            if self.layout_again:
                self.layout_again = False
                self.queue_layout()
        attrs = ["label", "visible", "type", "enabled", "toggle-type", "toggle-state", "children-display"]
        self.host.call(self.owner, path, MENU, "GetLayout", "iias", (0, 6, attrs), got, got)

    def action(self, msg):
        kind = msg.get("action")
        pos = (integer(msg.get("x")), integer(msg.get("y")))
        ident = integer(msg.get("item"))
        if kind in ("activate", "secondary"):
            method = "Activate" if kind == "activate" else "SecondaryActivate"
            self.host.call(self.owner, self.path, self.interface, method, "ii", pos)
        elif kind == "scroll" and integer(msg.get("delta")):
            delta = max(-1200, min(1200, integer(msg["delta"])))
            self.host.call(self.owner, self.path, self.interface, "Scroll", "is",
                           (delta, "horizontal" if msg.get("horizontal") is True else "vertical"))
        elif self.menu and kind == "refresh" and ident in self.can_open:
            self.host.call(self.owner, self.menu, MENU, "AboutToShow", "i", (ident,), lambda *a: self.layout(),
                           lambda *a: self.layout())
        elif self.menu and kind == "click" and ident in self.can_click:
            self.host.call(self.owner, self.menu, MENU, "Event", "isvu",
                           (ident, "clicked", dbus.Int32(0), int(time.monotonic()*1000) & 0xffffffff))


class Host:
    def __init__(self, box, bus, loop, gui_env=None):
        self.box, self.bus, self.loop = box, bus, loop
        self.apps, self.entries, self.waiting = {}, {}, {}
        self.pending = False
        self.active, self.snapshot = None, None
        self.watcher, self.external = None, None
        self.outstanding = 0
        self.controls = None
        if os.environ.get("TUX_SYSTEM_CONTROLS", "1") != "0":
            mod_path = HERE / "system_controls.py"
            if mod_path.is_file():
                try:
                    mod = runpy.run_path(str(mod_path))
                    self.controls = mod["SystemControls"](
                        self.changed, gui_env=gui_env,
                        idle_add=GLib.idle_add, timeout_add=GLib.timeout_add,
                    )
                except Exception:
                    self.controls = None
        self.events = os.open("tray-events", os.O_RDWR | os.O_NONBLOCK | os.O_NOFOLLOW, dir_fd=box)
        st = os.fstat(self.events)
        if (not stat.S_ISFIFO(st.st_mode) or st.st_uid != os.getuid()
                or st.st_mode & 0o077 or st.st_nlink != 1):
            raise ValueError("unexpected tray pipe")
        os.set_blocking(1, False)
        os.set_blocking(0, False)
        self.bus.call_on_disconnection(lambda *_: self.loop.quit())
        self.bus.add_signal_receiver(self.owner_changed, "NameOwnerChanged", BUS, BUS, BUS_PATH)
        self.bus.add_signal_receiver(self.watcher_event, dbus_interface=WATCH, path=WATCH_PATH,
                                     sender_keyword="sender", member_keyword="member")
        self.choose_watcher()
        self.publish()
        self.read_lines(0, 8192, self.control)
        self.read_lines(self.events, 512, self.event)
        self.budget = 80
        self.last_event = time.monotonic()

    def read_lines(self, fd, limit, receive):
        buffer, discard = b"", False
        def process(source, condition):
            nonlocal buffer, discard
            try:
                part = os.read(fd, 16384)
            except BlockingIOError:
                return True
            except OSError:
                part = b""
            if not part:
                self.loop.quit()
                return False
            buffer += part
            while b"\n" in buffer:
                line, buffer = buffer.split(b"\n", 1)
                if not discard and len(line) <= limit:
                    try:
                        msg = json.loads(line)
                        if isinstance(msg, dict):
                            receive(msg)
                    except (ValueError, RecursionError, OverflowError, TypeError):
                        pass
                discard = False
            if len(buffer) > limit:
                buffer, discard = b"", True
            return True
        GLib.io_add_watch(fd, GLib.PRIORITY_DEFAULT, GLib.IO_IN | END, process)

    def owner(self, name):
        try:
            if name.startswith(":"):
                dbus.validate_bus_name(name)
                return str(name)
            return str(self.bus.get_name_owner(name))
        except (dbus.DBusException, ValueError, TypeError):
            return ""

    def call(self, owner, path, iface, method, sig, args, callback=ignore, failure=ignore):
        # Pin every call to a unique name. A name takeover cannot receive old actions.
        if self.outstanding >= 128 or not owner or not owner.startswith(":"):
            return failure()
        self.outstanding += 1
        def ok(*args):
            self.outstanding -= 1
            callback(*args)
        def fail(*args):
            self.outstanding -= 1
            failure(*args)
        try:
            self.bus.call_async(owner, path, iface, method, sig, args, ok, fail,
                                timeout=1.5, byte_arrays=True)
        except (dbus.DBusException, TypeError, ValueError):
            fail()

    def choose_watcher(self):
        if self.watcher:
            self.watcher.remove_from_connection()
        self.watcher = self.external = None
        other = self.owner(WATCH)
        if not other:
            flags = dbus.bus.NAME_FLAG_DO_NOT_QUEUE | dbus.bus.NAME_FLAG_ALLOW_REPLACEMENT
            self.bus.request_name(WATCH, flags)
            other = self.owner(WATCH)
        if other == self.bus.get_unique_name():
            self.watcher = Watcher(self)
            self.watcher.StatusNotifierHostRegistered()
        elif other:
            self.external = other
            self.rescan()

    def rescan(self):
        expected = self.external
        def received(names=None, *args):
            if expected == self.external and isinstance(names, (list, tuple)):
                for name in names[:128]:
                    self.register(name)
        if expected and self.apps:
            self.call(expected, WATCH_PATH, PROPS, "Get", "ss", (WATCH, "RegisteredStatusNotifierItems"), received)

    def watcher_event(self, name=None, *args, sender=None, member=None):
        if not self.external or self.external != sender or not isinstance(name, str):
            return
        if member == "StatusNotifierItemRegistered":
            self.register(name)
        elif member == "StatusNotifierItemUnregistered":
            self.remove(name if '/' in name else name + "/StatusNotifierItem")

    def owner_changed(self, name, old, new):
        if not old:
            return
        if name == WATCH:
            if old == self.external or old == self.bus.get_unique_name():
                self.choose_watcher()
            return
        for fullname, obj in list(self.entries.items()):
            if (name == obj.owner and not new) or (name == obj.name and new != obj.owner):
                self.remove(fullname)
        for fullname, (owner, _, _) in list(self.waiting.items()):
            if name == owner or name == fullname.partition('/')[0]:
                del self.waiting[fullname]

    def register(self, value, sender=None):
        if not isinstance(value, str) or len(value) > 768 or len(self.entries) >= MAX_ITEMS:
            return
        name, _, suffix = value.partition("/")
        name = name or sender
        path = "/" + suffix if "/" in value else "/StatusNotifierItem"
        if not name or not path_ok(path):
            return
        owner = self.owner(name)
        if not owner or (sender and sender != owner):
            return
        full = name + path
        if full in self.entries:
            self.entries[full].schedule()
            return
        try:
            pid = int(self.bus.call_blocking(BUS, BUS_PATH, BUS, "GetConnectionUnixProcessID",
                                             "s", (owner,), timeout=0.5))
        except (dbus.DBusException, ValueError):
            return
        key = session_for(pid, self.apps)
        if not key:
            # A fast notifier may register before the launch manager's add
            # reaches stdin. Keep only a short-lived name, never query its data.
            if len(self.waiting) < 64 and full not in self.waiting:
                self.waiting[full] = (owner, value, sender)
                GLib.timeout_add(3500, lambda: self.expire(full))
            return
        self.waiting.pop(full, None)
        for current in self.entries.values():
            if current.owner == owner and current.path == path:
                current.schedule()
                return
        obj = self.entries[full] = Item(self, owner, path, ITEM, key)
        obj.name = name
        obj.matches = []
        def announce(*args):
            obj.schedule()
        def menu_changed(*args, path=None):
            if obj.menu and obj.menu == path:
                obj.queue_layout()
        for iface in (ITEM, ALT):
            obj.matches.append(self.bus.add_signal_receiver(announce, dbus_interface=iface,
                                                            bus_name=owner, path=path))
        obj.matches.append(self.bus.add_signal_receiver(announce, "PropertiesChanged", PROPS, owner, path))
        for sig in ("LayoutUpdated", "ItemsPropertiesUpdated"):
            obj.matches.append(self.bus.add_signal_receiver(menu_changed, sig, MENU, owner, path_keyword="path"))
        if self.watcher:
            self.watcher.StatusNotifierItemRegistered(full)
            self.watcher.changed()
        obj.schedule(1)
        self.changed()

    def expire(self, full):
        self.waiting.pop(full, None)

    def remove(self, full):
        self.waiting.pop(full, None)
        obj = self.entries.pop(full, None)
        if obj:
            obj.closed = True
            for match in obj.matches:
                match.remove()
            if self.watcher:
                self.watcher.StatusNotifierItemUnregistered(full)
                self.watcher.changed()
            self.changed()

    def control(self, msg):
        for action in ("add", "remove", "raise"):
            key = msg.get(action)
            if not isinstance(key, str) or not re.fullmatch("[a-fA-F0-9]{1,128}", key):
                continue
            if action == "add":
                pid = integer(msg.get("pid"))
                if pid < 2 or len(self.apps) >= 256:
                    return
                self.apps[key] = dict(pid=pid, title=clean(msg.get("title")), icon=clean(msg.get("icon")))
                for owner, value, sender in list(self.waiting.values()):
                    self.register(value, sender)
                self.rescan()
            elif action == "remove":
                self.apps.pop(key, None)
                for full, item in list(self.entries.items()):
                    if item.app == key:
                        self.remove(full)
            else:
                for item in self.entries.values():
                    if item.app == key:
                        item.action({"action":"activate"})
                        break
            return

    def event(self, msg):
        tok = msg.get("id")
        now = time.monotonic()
        self.budget = min(self.budget + 96 * (now - self.last_event), 80)
        self.last_event = now
        if not isinstance(tok, str) or self.budget < 1:
            return
        self.budget -= 1
        if self.controls is not None and self.controls.handle(msg):
            return
        for obj in self.entries.values():
            if obj.token == tok and obj.public:
                obj.action(msg)
                return

    def changed(self):
        if not self.pending:
            self.pending = True
            GLib.timeout_add(45, self.publish)

    def publish(self):
        self.pending = False
        active = sorted({obj.app for obj in self.entries.values()})
        if active != self.active:
            try:
                os.write(1, (json.dumps(dict(active=active))+'\n').encode())
                self.active = active
            except BlockingIOError:
                self.changed()
            except OSError:
                self.loop.quit()
                return
        items, used = [], 64
        if self.controls is not None:
            for row in self.controls.items():
                size = len(json.dumps(row, ensure_ascii=False).encode()) + 2
                if size + used <= MAX_BYTES:
                    items.append(row)
                    used += size
        for obj in self.entries.values():
            if not obj.public:
                continue
            row = dict(obj.public, menu=obj.nodes)
            size = len(json.dumps(row, ensure_ascii=False).encode()) + 2
            if size + used > MAX_BYTES:
                row["menu"] = []
                size = len(json.dumps(row, ensure_ascii=False).encode()) + 2
            if size + used <= MAX_BYTES:
                items.append(row)
                used += size
        data = json.dumps(dict(v=1, items=items), ensure_ascii=False).encode()
        if data == self.snapshot or len(data) > MAX_BYTES:
            return
        temp = ".tray-stage-" + secrets.token_hex(12)
        try:
            fd = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600, dir_fd=self.box)
            with os.fdopen(fd, "wb") as f:
                os.setxattr(f.fileno(), "user.idroid.owner", struct.pack("<II", 501, 20))
                f.write(data)
            os.replace(temp, "tray.json", src_dir_fd=self.box, dst_dir_fd=self.box)
            self.snapshot = data
        except OSError:
            try:
                os.unlink(temp, dir_fd=self.box)
            except OSError:
                pass


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--box", required=True)
    args = parser.parse_args()
    box = os.open(args.box, os.O_DIRECTORY | os.O_NOFOLLOW | os.O_RDONLY)
    st = os.fstat(box)
    if st.st_uid != os.getuid() or st.st_mode & 0o077:
        return 1
    # Run without a display or any autolaunch mechanism. The launch manager
    # explicitly selects the same local bus used by its apps. Keep a copy of
    # display variables only for user-initiated system control dialogs.
    gui_env = {
        key: os.environ[key]
        for key in ("DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "XDG_RUNTIME_DIR", "HYPRLAND_INSTANCE_SIGNATURE")
        if key in os.environ
    }
    for key in ("DISPLAY", "WAYLAND_DISPLAY", "WAYLAND_SOCKET", "XAUTHORITY", "GTK_MODULES", "GTK_PATH"):
        os.environ.pop(key, None)
    os.environ.update(GSETTINGS_BACKEND="memory", NO_AT_BRIDGE="1", GTK_USE_PORTAL="0", GIO_USE_VFS="local")
    address = os.getenv("DBUS_SESSION_BUS_ADDRESS", "")
    if not address.startswith(("unix:path=", "unix:abstract=")):
        return 2
    DBusGMainLoop(set_as_default=True)
    loop = GLib.MainLoop()
    bus = dbus.bus.BusConnection(address)
    app = Host(box, bus, loop, gui_env=gui_env)
    GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGTERM, loop.quit)
    GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGINT, loop.quit)
    loop.run()
    os.close(app.events)
    bus.close()
    os.close(box)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
