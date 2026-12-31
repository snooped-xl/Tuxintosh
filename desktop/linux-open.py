#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Open URIs and downloaded files inside Tuxintosh through the session portal."""
import os
import re
import subprocess
import sys
from pathlib import Path
from urllib.parse import quote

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


def portal_open(uri, env):
    for binary in ('/usr/bin/gdbus', '/usr/bin/busctl'):
        if binary == '/usr/bin/gdbus' and os.access(binary, os.X_OK):
            command = [binary, 'call', '--session',
                       '--dest', 'org.freedesktop.portal.Desktop',
                       '--object-path', '/org/freedesktop/portal/desktop',
                       '--method', 'org.freedesktop.portal.OpenURI.OpenURI',
                       '', uri, '{}']
        elif binary == '/usr/bin/busctl' and os.access(binary, os.X_OK):
            command = [binary, '--user', 'call',
                       'org.freedesktop.portal.Desktop',
                       '/org/freedesktop/portal/desktop',
                       'org.freedesktop.portal.OpenURI', 'OpenURI',
                       'ssa{sv}', '', uri, '0']
        else:
            continue
        try:
            done = subprocess.run(command, env=env, stdin=subprocess.DEVNULL,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                  text=True, timeout=10)
        except (OSError, subprocess.SubprocessError):
            continue
        if done.returncode == 0 and done.stdout.strip().startswith('('):
            return True
    return False


def fallback_open(uri, env):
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
