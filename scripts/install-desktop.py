#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
import os
from pathlib import Path

root = Path(__file__).resolve().parent.parent
launcher = root / 'scripts/tuxintosh-launch'
if not (root / 'build/runtime/bin/apfelkern').is_file():
    raise SystemExit('Build Tuxintosh before installing the desktop entry.')
data = Path(os.environ.get('XDG_DATA_HOME', Path.home() / '.local/share'))
entry = data / 'applications' / 'tuxintosh.desktop'
entry.parent.mkdir(parents=True, exist_ok=True)
# Desktop Exec arguments use double quotes and backslash escapes.
quoted = '"' + str(launcher).replace('\\', '\\\\').replace('"', '\\"').replace('`', '\\`').replace('$', '\\$').replace('%', '%%') + '"'
icon = str(root / 'logo-light.png').replace('\\', '\\\\')
entry.write_text('[Desktop Entry]\nType=Application\nName=Tuxintosh\nComment=Launch the macOS desktop\nExec=' + quoted + '\nIcon=' + icon + '\nTerminal=false\nCategories=System;\nStartupWMClass=Apfelkern\n')
print('Installed ' + str(entry))
