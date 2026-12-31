#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Install the optional Tuxintosh Wayland login. See docs/session.md."""
import argparse
import json
import os
from pathlib import Path
import runpy
import shutil
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "session"
MODULES = ("session.py", "displays.py", "device_state.py", "guard.py", "recovery.py", "status.py", "hud.py", "desktop.lua")
FILES = {*MODULES, "login.json", "logo.png"}
FORMAT = "tuxintosh-login-1"


def register(prefix, remove):
    """System action. Only the two static, account-independent greeter files."""
    entries = [(prefix / "usr/local/bin/tuxintosh-session", 0o755),
               (prefix / "usr/share/wayland-sessions/tuxintosh.desktop", 0o644)]
    missing = []
    for path, mode in entries:
        data = (SOURCE / path.name).read_bytes()
        if path.is_symlink():
            raise ValueError(f"Refusing to change a symlink at {path}")
        if path.exists():
            if not path.is_file() or path.read_bytes() != data or path.stat().st_uid != os.geteuid():
                raise ValueError(f"An unrelated or modified file exists at {path}")
        else:
            missing.append((path, mode, data))
    if remove:
        for path, _ in reversed(entries):
            path.unlink(missing_ok=True)
        return
    created = []
    try:
        for path, mode, data in missing:
            path.parent.mkdir(parents=True, exist_ok=True)
            with path.open("xb") as out:
                created.append(path)
                out.write(data)
                os.fchmod(out.fileno(), mode)
    except OSError:
        for path in created:
            path.unlink(missing_ok=True)
        raise


def check_destination(dest):
    if dest.is_symlink():
        raise ValueError(f"Refusing to change a symlink at {dest}")
    if not dest.exists():
        return
    existing = {f.name for f in dest.iterdir()}
    if (not dest.is_dir() or dest.stat().st_uid != os.getuid() or
            not existing <= FILES or "login.json" not in existing or "session.py" not in existing or
            any(f.is_symlink() or not f.is_file() for f in dest.iterdir())):
        raise ValueError(f"Unrecognized installation at {dest}")
    data = json.loads((dest / "login.json").read_text())
    if not isinstance(data, dict) or data.get("format") != FORMAT:
        raise ValueError(f"Unrecognized login configuration in {dest}")


def install_user(dest, checkout, args):
    check_destination(dest)
    if args.remove:
        if dest.exists():
            for name in FILES:
                (dest / name).unlink(missing_ok=True)
            dest.rmdir()
        return
    valid_name = runpy.run_path(str(SOURCE / "displays.py"))["valid_name"]
    for name in (args.primary, args.secondary):
        if name is not None and not valid_name(name):
            raise ValueError("Expected a connector name such as DP-2")
    if args.primary and args.primary == args.secondary:
        raise ValueError("Choose different primary and secondary outputs")
    version = runpy.run_path(str(SOURCE / "session.py"))["version"]
    checkout = checkout.resolve()
    previous = args.previous.resolve() if args.previous else None
    if not version(checkout):
        raise ValueError("Build Tuxintosh in this checkout first")
    if previous and (previous == checkout or not version(previous)):
        raise ValueError("Choose another built checkout for --previous")
    config = dict(format=FORMAT, checkout=str(checkout), primary=args.primary,
                  secondary=args.secondary, single=args.single,
                  previous=str(previous) if previous else None)
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
        staged, old = Path(tmp) / "new", Path(tmp) / "old"
        staged.mkdir(mode=0o700)
        for name in MODULES:
            shutil.copyfile(SOURCE / name, staged / name)
        shutil.copyfile(ROOT / "logo-dark.png", staged / "logo.png")
        (staged / "login.json").write_text(json.dumps(config, indent=2) + "\n")
        for path in staged.iterdir():
            path.chmod(0o600)
        if dest.exists():
            dest.rename(old)
        try:
            staged.rename(dest)
        except OSError:
            if old.exists():
                old.rename(dest)
            raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--register", action="store_true", help="manage only the shared greeter entry as root")
    parser.add_argument("--remove", action="store_true", help="remove the selected installation")
    parser.add_argument("--previous", type=Path, help="optional alternate built checkout for recovery")
    parser.add_argument("--primary", help="preferred left output")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--single", action="store_true", help="disable automatic dual display")
    modes.add_argument("--secondary", help="preferred right output")
    args = parser.parse_args()
    if (args.register or args.remove) and any((args.previous, args.primary, args.secondary, args.single)):
        parser.error("Display and checkout options apply only to a user installation")
    if args.register != (os.geteuid() == 0):
        parser.error("Use root only for --register. Install the controller as the login user.")
    try:
        if args.register:
            register(Path("/"), args.remove)
            target = "shared Wayland login entry"
        else:
            os.umask(0o077)
            target = Path.home() / ".local/lib/tuxintosh-session"
            install_user(target, ROOT, args)
    except (ValueError, OSError) as exc:
        parser.error(str(exc))
    print("Removed" if args.remove else "Installed", target)


if __name__ == "__main__":
    main()
