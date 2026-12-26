#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Install Finder, Spotlight and optional disk image helpers in a stopped guest."""
import argparse
import contextlib
import ctypes
import fcntl
import hashlib
import os
from pathlib import Path
import plistlib
import shutil
import stat
import struct
import tempfile

HERE = Path(__file__).resolve().parent
CACHE = Path("System/Library/xpc/launchd.plist")
SERVICE = Path("Library/TuxMetadata")
JOB = Path("System/Library/LaunchDaemons/org.tuxintosh.metadata.plist")
SUPPORT = Path("Library/Application Support/Apfelkern")
FILES = Path("Applications/LinuxFiles.app")
INDEX = SUPPORT / "TuxIndex.app"
OPENER = Path("Applications/Apfelkern Disk Image Opener.app")
DISK = Path("usr/libexec/apfelkern-disk")
BUNDLES = {FILES: "files", INDEX: "spotlight", OPENER: "../../guest/disk-opener"}
MACH_SERVICE = "com.apple.metadata.mds"
DEFINITION = plistlib.loads((HERE / "metadata" / JOB.name).read_bytes())


def require(condition, message):
    if not condition:
        raise ValueError(message)


def regular(path, directory=False):
    # Never follow a guest-controlled link into an unrelated host location.
    require(path.resolve() == path, f"Unexpected path alias at {path.name}")
    st = path.lstat()
    valid = stat.S_ISDIR(st.st_mode) if directory else stat.S_ISREG(st.st_mode) and st.st_nlink == 1
    require(valid and st.st_uid == os.getuid(), f"Unexpected object or owner at {path.name}")
    return st


def revised_cache(data):
    obj = plistlib.loads(data)
    require(isinstance(obj, dict) and isinstance(obj.get("LaunchDaemons"), dict),
            "Guest has no launchd job dictionary")
    key = "/" + str(JOB)
    jobs = obj["LaunchDaemons"]
    active = key in jobs
    if active:
        require(jobs.pop(key) == DEFINITION, "Existing metadata job differs")

    def unclaimed(value):
        if isinstance(value, dict):
            require(key not in value and value.get("Label") not in (JOB.stem, MACH_SERVICE),
                    "Duplicate metadata job")
            require(MACH_SERVICE not in value.get("MachServices", {}),
                    "Guest has its own metadata service")
            for child in value.values():
                unclaimed(child)
        elif isinstance(value, list):
            for child in value:
                unclaimed(child)

    unclaimed(obj)
    if active:
        return data
    jobs[key] = DEFINITION
    result = plistlib.dumps(obj, fmt=plistlib.FMT_BINARY, sort_keys=False)
    require(plistlib.loads(result) == obj, "Unable to preserve the guest job cache")
    return result


def executable(path):
    regular(path)
    with path.open("rb") as f:
        header = f.read(32)
    require(os.access(path, os.X_OK) and len(header) == 32 and
            struct.unpack_from("<II4xI", header) == (0xFEEDFACF, 0x01000007, 2),
            f"Expected an Intel macOS executable for {path.name}")


def bundle(path, source, expected):
    info = path / "Contents/Info.plist"
    regular(info)
    plist = plistlib.loads(info.read_bytes())
    original = plistlib.loads((HERE / source / "Info.plist").read_bytes())
    for key in ("CFBundleIdentifier", "CFBundleExecutable", "CFBundlePackageType"):
        require(plist.get(key) == original[key], f"Unrecognized bundle at {path.name}")
    binary = info.parent / "MacOS" / original["CFBundleExecutable"]
    executable(binary)
    expected.update((info, binary))


def snapshot(path, target):
    """Only the expected files may be present, including during an upgrade."""
    regular(path, target in BUNDLES)
    if target in BUNDLES:
        entries = set()
        bundle(path, BUNDLES[target], entries)
        if target == FILES:
            bundle(path / "Contents/PlugIns/LinuxFinder.appex", "finder-extension", entries)
            entries.add(path / "Contents/Resources/Tuxintosh.jpg")
        allowed = {parent for child in entries for parent in child.parents}
        if target == OPENER:
            # The cross-build creates an empty resource directory.
            allowed.add(path / "Contents/Resources")
        for f in path.rglob("*"):
            require(f in entries or f in allowed, f"Unmanaged files in {path.name}")
            regular(f, f in allowed)
    else:
        entries = {path}
        if target == SERVICE:
            executable(path)
            require(b"org.tuxintosh.catalog.v1" in path.read_bytes(), "Unknown metadata executable")
        if target == DISK:
            executable(path)
            data = path.read_bytes()
            require(all(marker in data for marker in (b"APF-ATTACH\n", b"APF-DETACH\n", b"APF-INFO")),
                    "Unknown disk image helper")
        if target == JOB:
            require(plistlib.loads(path.read_bytes()) == DEFINITION, "Unexpected metadata definition")
    return {f.relative_to(path): (stat.S_IMODE(regular(f).st_mode), hashlib.sha256(f.read_bytes()).digest())
            for f in entries}


def rename(a, b, exchange):
    # Linux renameat2 keeps replacements atomic, even for nonempty app bundles.
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.renameat2(-100, os.fsencode(a), -100, os.fsencode(b), 2 if exchange else 1):
        err = ctypes.get_errno()
        raise OSError(err, os.strerror(err), b.name)


def install(root, driver):
    """Caller holds the launcher's desktop lock and has not started macOS."""
    root, driver = Path(root).absolute(), Path(driver).absolute()
    require(root != Path("/") and not driver.is_relative_to(root)
            and not root.is_relative_to(driver), "Use a separate prepared guest and driver directory")
    regular(driver, True)
    for item in ("", "Users/darwin", "Applications", "Library", JOB.parent, CACHE.parent):
        regular(root / item, True)
    regular(root / CACHE)
    regular(root / (str(CACHE) + ".orig"))  # Written by fwprep before pruning the Mac job list.
    for parent in (SUPPORT.parent, SUPPORT):
        if os.path.lexists(root / parent):
            regular(root / parent, True)

    cache = root / CACHE
    old = snapshot(cache, CACHE)
    data = revised_cache(cache.read_bytes())
    targets = [FILES, INDEX, SERVICE, JOB]
    if any(os.path.lexists(driver / f.name) for f in (OPENER, DISK)):
        require(all(os.path.lexists(driver / f.name) for f in (OPENER, DISK)),
                "Both disk image helpers must be built together")
        regular(root / DISK.parent, True)
        targets.extend([DISK, OPENER])
    plan = []
    for rel in targets:
        src, dst = driver / rel.name, root / rel
        desired = snapshot(src, rel)
        before = snapshot(dst, rel) if os.path.lexists(dst) else None
        if before != desired:
            plan.append((rel, src, before, desired))
    if data != cache.read_bytes():
        plan.append((CACHE, None, old, None))  # Activate only after the service is in place.
    if not plan:
        return False

    for parent in (SUPPORT.parent, SUPPORT):
        (root / parent).mkdir(mode=0o755, exist_ok=True)
        regular(root / parent, True)
    with contextlib.ExitStack() as stack:
        staged = []
        for rel, src, before, desired in plan:
            dst = root / rel
            tmp = Path(stack.enter_context(tempfile.TemporaryDirectory(dir=dst.parent)))
            candidate = tmp / dst.name
            if rel == CACHE:
                candidate.write_bytes(data)
                shutil.copystat(dst, candidate)
                require(candidate.read_bytes() == data, "Failed to stage launchd cache")
                desired = snapshot(candidate, rel)
            elif src.is_dir():
                shutil.copytree(src, candidate, symlinks=True)
            else:
                shutil.copy2(src, candidate, follow_symlinks=False)
            require(snapshot(candidate, rel) == desired, f"Staging failed for {dst.name}")
            staged.append((rel, dst, candidate, before, desired))

        done = []
        try:
            for rel, dst, candidate, before, desired in staged:
                if before is not None:
                    require(snapshot(dst, rel) == before, f"Concurrent update at {dst.name}")
                rename(candidate, dst, before is not None)
                done.append((dst, candidate, before is not None))
                require(snapshot(dst, rel) == desired, f"Failed to install {dst.name}")
        except BaseException:
            for dst, candidate, exchange in reversed(done):
                rename(dst, candidate, exchange)
            raise
    return True


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--driver", type=Path, required=True)
    args = parser.parse_args()
    state = Path(os.getenv("XDG_STATE_HOME", Path.home() / ".local/state")) / "apfelkern-metal"
    try:
        state.mkdir(mode=0o700, parents=True, exist_ok=True)
        with (state / "desktop.lock").open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            changed = install(args.root, args.driver)
    except BlockingIOError:
        parser.error("Close Tuxintosh before installing guest components")
    except (OSError, ValueError, plistlib.InvalidFileException) as error:
        parser.error(str(error))
    print("Updated guest integration." if changed else "Guest integration already current.")
