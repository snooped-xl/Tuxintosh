#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Install Finder, Spotlight, account event and optional disk image helpers in a stopped guest."""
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
ACCOUNT_JOBS = SUPPORT / "AccountJobs"
AGENTS = Path("System/Library/LaunchAgents")
ORIGINAL_AGENTS = AGENTS.with_name("LaunchAgents.orig")
FRAMEWORKS = "/System/Library/PrivateFrameworks/"
# These jobs are registered in a user's GUI session only after an account-related
# app opens or Foundation reports a configured iCloud identity.
ACCOUNT_SPECS = {
    "com.apple.identityservicesd": ("com.apple.identityservicesd.nsxpc.auth",
                                    "IDS.framework/identityservicesd.app/Contents/MacOS/identityservicesd"),
    "com.apple.imagent": ("com.apple.imagent.desktop.auth",
                          "IMCore.framework/imagent.app/Contents/MacOS/imagent"),
    "com.apple.amsaccountsd": ("com.apple.xpc.amsaccountsd",
                               "AppleMediaServices.framework/Resources/amsaccountsd"),
}
OPENER = Path("Applications/Tuxintosh Disk Image Opener.app")
LEGACY_OPENER = Path("Applications/Apfelkern Disk Image Opener.app")
DISK = Path("usr/libexec/apfelkern-disk")
BUNDLES = {FILES: "files", INDEX: "spotlight", OPENER: "../../guest/disk-opener",
           LEGACY_OPENER: "../../guest/disk-opener"}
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


def account_jobs(root, active):
    """Derive private session plists only from the guest's matching firmware backups."""
    originals = root / ORIGINAL_AGENTS
    if not os.path.lexists(originals):
        return {}
    regular(originals, True)
    stock = plistlib.loads((root / CACHE.with_suffix(".plist.orig")).read_bytes())["LaunchDaemons"]
    result = {}
    for label, (service, program) in ACCOUNT_SPECS.items():
        name = label + ".plist"
        key = "/" + str(AGENTS / name)
        if key not in stock and not os.path.lexists(originals / name):
            # Some firmware versions do not include every service.
            continue
        model = originals / name
        st = regular(model)
        require(not st.st_mode & 0o022 and st.st_size <= 1024 * 1024, f"Unsafe definition for {label}")
        job = plistlib.loads(model.read_bytes())
        require(isinstance(job, dict) and job == stock.get(key) and job.get("Label") == label
                and "Program" not in job and job.get("ProgramArguments") == [FRAMEWORKS + program]
                and not job.get("Disabled") and job.get("MachServices", {}).get(service) is True,
                f"Unrecognized firmware definition for {label}")
        # Never install a competing definition for an existing provider.
        if any("/LaunchAgents/" in path and (provider.get("Label") == label or
               job["MachServices"].keys() & provider.get("MachServices", {}).keys())
               for path, provider in active.items() if isinstance(provider, dict)):
            continue
        if os.path.lexists(root / AGENTS / name):
            continue
        if label == "com.apple.amsaccountsd":
            event = "com.apple.AppleMediaServices.activeicloudaccountchanged"
            triggers = job.get("LaunchEvents", {}).get("com.apple.notifyd.matching", {})
            require(job.pop("RunAtLoad", None) is True and "KeepAlive" not in job
                    and triggers.get(event, {}).get("Notification") == event,
                    "Unexpected Apple Media account activation")
        else:
            require(job.pop("KeepAlive", None) == {"SuccessfulExit": False} and "RunAtLoad" not in job,
                    f"Unexpected activation for {label}")
            if label == "com.apple.imagent":
                events = job.get("LaunchEvents", {}).get("com.apple.distnoted.matching", {})
                for event in ("com.apple.authkit.user-info-changed", "com.apple.private.IMCore.LoggedIntoHSA2"):
                    require(events.get(event, {}).get("Name") == event, f"Missing event for {label}")
        result[name] = job
    return result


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


def bundle(path, source, expected, legacy=False):
    info = path / "Contents/Info.plist"
    regular(info)
    plist = plistlib.loads(info.read_bytes())
    original = plistlib.loads((HERE / source / "Info.plist").read_bytes())
    if legacy:
        # Only the three names changed. Do not retire a similarly named app
        # with a different role, bundle ID or additional custom settings.
        original.update(CFBundleExecutable="ApfelkernDiskImageOpener",
                        CFBundleName=LEGACY_OPENER.stem, CFBundleDisplayName=LEGACY_OPENER.stem)
        require(plist == original, "Unrecognized previous disk image bundle")
    for key in ("CFBundleIdentifier", "CFBundleExecutable", "CFBundlePackageType"):
        require(plist.get(key) == original[key], f"Unrecognized bundle at {path.name}")
    binary = info.parent / "MacOS" / original["CFBundleExecutable"]
    executable(binary)
    if legacy:
        require(binary.stat().st_size <= 8 * 1024 * 1024, "Unexpected disk image opener size")
        data = binary.read_bytes()
        require(all(marker in data for marker in (b"org.apfelkern.diskimageopener",
                b"_OBJC_CLASS_$_Opener", b"application:openFiles:", b"--register", b"--restore")),
                "Unrecognized previous disk image opener")
    expected.update((info, binary))


def snapshot(path, target):
    """Only the expected files may be present, including during an upgrade."""
    regular(path, target in BUNDLES or target == ACCOUNT_JOBS)
    if target == ACCOUNT_JOBS:
        entries = set(path.iterdir())
        require(not path.stat().st_mode & 0o022 and
                all(f.name in {label + ".plist" for label in ACCOUNT_SPECS} for f in entries),
                "Unmanaged account definition directory")
    elif target in BUNDLES:
        entries = set()
        bundle(path, BUNDLES[target], entries, legacy=target == LEGACY_OPENER)
        if target == FILES:
            bundle(path / "Contents/PlugIns/LinuxFinder.appex", "finder-extension", entries)
            entries.add(path / "Contents/Resources/Tuxintosh.jpg")
        allowed = {parent for child in entries for parent in child.parents}
        if target in (OPENER, LEGACY_OPENER):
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


@contextlib.contextmanager
def retire_opener(path, before):
    """Keep the old viewer recoverable until all replacements have committed."""
    require(snapshot(path, LEGACY_OPENER) == before, "Previous disk image opener changed")
    # Use a private directory on the same filesystem. If recovery itself
    # fails, leave the original there instead of deleting it on scope exit.
    tmp = Path(tempfile.mkdtemp(dir=path.parent, prefix=".opener-"))
    saved = tmp / "previous"
    try:
        rename(path, saved, False)
        try:
            require(snapshot(saved, LEGACY_OPENER) == before, "Previous disk image opener changed")
            yield
        except BaseException:
            rename(saved, path, False)
            raise
        shutil.rmtree(saved)
    finally:
        with contextlib.suppress(OSError):
            tmp.rmdir()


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
    previous = None
    if any(os.path.lexists(driver / f.name) for f in (OPENER, DISK)):
        require(all(os.path.lexists(driver / f.name) for f in (OPENER, DISK)),
                "Both disk image helpers must be built together")
        regular(root / DISK.parent, True)
        targets.extend([DISK, OPENER])
        if os.path.lexists(root / LEGACY_OPENER):
            previous = snapshot(root / LEGACY_OPENER, LEGACY_OPENER)
    plan = []
    for rel in targets:
        src, dst = driver / rel.name, root / rel
        desired = snapshot(src, rel)
        before = snapshot(dst, rel) if os.path.lexists(dst) else None
        if before != desired:
            plan.append((rel, src, before, desired))
    definitions = account_jobs(root, plistlib.loads(data)["LaunchDaemons"])
    destination = root / ACCOUNT_JOBS
    if os.path.lexists(destination):
        before = snapshot(destination, ACCOUNT_JOBS)
        require({p.name for p in before} == set(definitions) and
                all(mode == 0o444 and plistlib.loads((destination / p).read_bytes()) == definitions[p.name]
                    for p, (mode, _) in before.items()), "Existing account definitions differ from firmware")
    elif definitions:
        plan.append((ACCOUNT_JOBS, None, None, None))
    if data != cache.read_bytes():
        plan.append((CACHE, None, old, None))  # Activate only after the service is in place.
    if not plan and previous is None:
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
            if rel == ACCOUNT_JOBS:
                candidate.mkdir(mode=0o755)
                candidate.chmod(0o755)
                for name, job in definitions.items():
                    f = candidate / name
                    f.write_bytes(plistlib.dumps(job, fmt=plistlib.FMT_BINARY))
                    f.chmod(0o444)
                    require(plistlib.loads(f.read_bytes()) == job, f"Staging failed for {name}")
                desired = snapshot(candidate, rel)
            elif rel == CACHE:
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

        # LaunchServices must see just one app with the stable viewer ID.
        if previous is not None:
            stack.enter_context(retire_opener(root / LEGACY_OPENER, previous))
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
    state_base = Path(os.environ.get("XDG_STATE_HOME") or Path.home() / ".local/state")
    legacy = state_base / "apfelkern-metal"
    state = legacy if legacy.is_dir() or (args.root.name == "root" and args.root.parent.name == "Apfelkern") else state_base / "tuxintosh-metal"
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
