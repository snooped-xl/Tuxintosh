#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Open URIs and downloaded files inside Tuxintosh through the session portal."""
import os
import re
import subprocess
import sys
from pathlib import Path
from urllib.parse import quote, unquote, urlparse

REAL_GIO = '/usr/bin/gio'
REAL_XDG_OPEN = '/usr/bin/xdg-open'
SCHEME = re.compile(r'^[A-Za-z][A-Za-z0-9+.-]*:')


def clean_env():
    env = dict(os.environ)
    for key in ('HYPRLAND_INSTANCE_SIGNATURE', 'HYPRLAND_CMD', 'HYPRLAND_IPC_SOCKET',
                'HYPRLAND_CONFIG', 'HYPRLAND_DEBUG', 'HYPRLAND_TRACE',
                'HYPRLAND_NO_SD_VARS', 'HYPRLAND_NO_SD_TARGET', 'HYPRLAND_NO_SD_NOTIFY'):
        env.pop(key, None)
    desktop = env.get('XDG_CURRENT_DESKTOP', '')
    if not desktop or 'Hyprland' in desktop.split(':'):
        env['XDG_CURRENT_DESKTOP'] = 'Tuxintosh'
    env['XDG_SESSION_DESKTOP'] = 'Tuxintosh'
    return env


def target_uri(value):
    if not value:
        return None
    if value.startswith(('http://', 'https://', 'file://', 'ftp://', 'sftp://', 'mailto:', 'tel:')):
        return value
    path = Path(value).expanduser()
    if path.is_absolute() or path.exists() or '/' in value or value in ('.', '..'):
        try:
            return path.resolve().as_uri()
        except (OSError, ValueError):
            return 'file://' + quote(os.path.abspath(str(path)))
    if SCHEME.match(value):
        return value
    return 'file://' + quote(os.path.abspath(value))


def _file_path_from_uri(uri):
    parsed = urlparse(uri)
    if parsed.scheme != 'file' or (parsed.netloc and parsed.netloc != 'localhost'):
        return None
    return unquote(parsed.path)


def _portal_open_file(path, env):
    """Use org.freedesktop.portal.OpenURI.OpenFile / OpenDirectory with Unix FD passing.

    The freedesktop OpenURI.OpenURI method rejects file:// URIs by specification;
    local files and directories must be passed as open file descriptors on the
    private DBUS_SESSION_BUS_ADDRESS (never via systemd --user / busctl --user).
    """
    address = env.get('DBUS_SESSION_BUS_ADDRESS', '')
    if not address.startswith(('unix:path=', 'unix:abstract=')):
        return False
    fd = -1
    try:
        from gi.repository import Gio, GLib
        is_dir = os.path.isdir(path)
        flags = os.O_RDONLY | os.O_CLOEXEC
        if is_dir and hasattr(os, 'O_DIRECTORY'):
            flags |= os.O_DIRECTORY
        fd = os.open(path, flags)
        conn = Gio.DBusConnection.new_for_address_sync(
            address,
            Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
            None,
            None,
        )
        fd_list = Gio.UnixFDList.new_from_array([fd])
        method = 'OpenDirectory' if is_dir else 'OpenFile'
        params = GLib.Variant('(sha{sv})', ('', 0, {}))
        res = conn.call_with_unix_fd_list_sync(
            'org.freedesktop.portal.Desktop',
            '/org/freedesktop/portal/desktop',
            'org.freedesktop.portal.OpenURI',
            method,
            params,
            GLib.VariantType.new('(o)'),
            Gio.DBusCallFlags.NONE,
            10000,
            fd_list,
            None,
        )
        return res is not None
    except Exception:
        return False
    finally:
        if fd >= 0:
            try:
                os.close(fd)
            except OSError:
                pass


def portal_open(uri, env):
    address = env.get('DBUS_SESSION_BUS_ADDRESS', '')
    if not address.startswith(('unix:path=', 'unix:abstract=')):
        return False
    local_path = _file_path_from_uri(uri)
    if local_path is not None:
        return _portal_open_file(local_path, env)
    if os.access('/usr/bin/gdbus', os.X_OK):
        command = ['/usr/bin/gdbus', 'call', '--address', address,
                   '--dest', 'org.freedesktop.portal.Desktop',
                   '--object-path', '/org/freedesktop/portal/desktop',
                   '--method', 'org.freedesktop.portal.OpenURI.OpenURI',
                   '', uri, '{}']
        try:
            done = subprocess.run(command, env=env, stdin=subprocess.DEVNULL,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                  text=True, timeout=10)
            if done.returncode == 0 and done.stdout.strip().startswith('('):
                return True
        except (OSError, subprocess.SubprocessError):
            pass
    return False


def _has_nested_display(env):
    wd = env.get('WAYLAND_DISPLAY', '')
    return os.path.isabs(wd) and os.path.basename(wd).startswith('tuxintosh-')


def fallback_open(uri, env):
    if not _has_nested_display(env):
        return False
    if os.access(REAL_GIO, os.X_OK):
        os.execve(REAL_GIO, ['gio', 'open', uri], env)
    if os.access(REAL_XDG_OPEN, os.X_OK):
        os.execve(REAL_XDG_OPEN, ['xdg-open', uri], env)
    return False


def route(value):
    uri = target_uri(value)
    if not uri:
        return 2
    env = clean_env()
    if portal_open(uri, env):
        return 0
    fallback_open(uri, env)
    return 1


def main():
    name = os.path.basename(sys.argv[0])
    args = sys.argv[1:]
    if name == 'gio':
        if not args or args[0] != 'open':
            os.execve(REAL_GIO, ['gio', *args], clean_env())
        rest = [a for a in args[1:] if a != '--']
        if not rest or any(a.startswith('-') for a in rest):
            os.execve(REAL_GIO, ['gio', *args], clean_env())
        result = 0
        for value in rest:
            code = route(value)
            if code:
                result = code
        return result
    if name == 'xdg-open':
        if len(args) != 1 or args[0].startswith('-'):
            if os.access(REAL_XDG_OPEN, os.X_OK):
                os.execve(REAL_XDG_OPEN, ['xdg-open', *args], clean_env())
            return 2
        return route(args[0])
    if not args:
        return 2
    return route(args[0])


if __name__ == '__main__':
    sys.exit(main())
