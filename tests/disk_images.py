#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the Finder disk image queue with a private root and a real reader.

Run tests/disk_images.py --fwprep PATH --image SAMPLE.dmg --tmpdir SCRATCH
on an xattr-capable Linux filesystem. The sample must contain an app. The
test copies the sample, extracts it in a sandbox and never runs its contents.
"""
import argparse
from contextlib import contextmanager
import hashlib
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import time
import uuid


SERVICE = Path(__file__).resolve().parents[1] / "scripts/disk-images.py"
BOX = Path("Library/Application Support/Apfelkern/DiskImages")
DOWNLOADS = Path("Users/darwin/Downloads")
DEST = DOWNLOADS / "Opened Disk Images"
OWNER = struct.pack("<II", 501, 20)


def check(result, message):
    if not result:
        raise AssertionError(message)


def wait_for(service, condition, timeout, message):
    deadline = time.monotonic() + timeout
    while not condition():
        if service.poll() is not None:
            raise RuntimeError(f"Reader stopped early with exit status {service.returncode}")
        if time.monotonic() >= deadline:
            raise TimeoutError(message)
        time.sleep(0.05)


@contextmanager
def reader(tmp, root, fwprep):
    # The real launcher places the reader beside the helper. Mirror that layout
    # without modifying either the checkout or an installed application.
    helper = tmp / "disk-images.py"
    shutil.copyfile(SERVICE, helper)
    shutil.copy(fwprep, tmp / "fwprep")
    state = tmp / "state"
    state.mkdir(mode=0o700)
    args = [sys.executable, "-I", "-B", str(helper), "--watch-pid", str(os.getpid()),
            "--state", str(state), "--root", str(root)]
    with subprocess.Popen(args, cwd=tmp, stdin=subprocess.DEVNULL) as service:
        try:
            box = root / BOX
            wait_for(service, lambda: box.is_dir() and "user.idroid.owner" in os.listxattr(box),
                     10, "No guest queue")
            check(os.getxattr(box, "user.idroid.owner") == OWNER, "Wrong queue owner")
            yield service
            check(not list(box.iterdir()), "Stale queue files")
            check(not list(state.iterdir()), "Stale extraction files")
        finally:
            if service.poll() is None:
                service.terminate()
                try:
                    service.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    service.kill()
                    service.wait()


def exercise(tmp, image, fwprep):
    root = tmp / "root"
    downloads = root / DOWNLOADS
    downloads.mkdir(parents=True)
    dest = root / DEST
    box = root / BOX
    source = downloads / "Sample image.dmg"
    shutil.copyfile(image, source)
    original = hashlib.sha256(source.read_bytes()).digest()
    guest_path = "/" + str(source.relative_to(root))

    with reader(tmp, root, fwprep) as service:
        def request(path, *, expect="OK", link=None, hyphens=False):
            ident = uuid.uuid4()
            token = str(ident) if hyphens else ident.hex
            part = box / (token + ".part")
            req = box / (token + ".request")
            reply = box / (token + ".reply")
            if link is not None:
                part.symlink_to(link)
            else:
                part.write_bytes(path.encode("utf-8"))
            part.rename(req)
            wait_for(service, reply.is_file, 180, "No response to " + path)
            mode = reply.lstat().st_mode
            check(stat.S_ISREG(mode) and stat.S_IMODE(mode) == 0o600, "Unsafe reply mode")
            check(os.getxattr(reply, "user.idroid.owner") == OWNER, "Wrong guest reply owner")
            lines = reply.read_text(encoding="utf-8").splitlines()
            reply.unlink()
            check(not os.path.lexists(req), "Unconsumed request")
            check(len(lines) in (2, 3) and lines[0] == expect and lines[1],
                  f"Expected {expect}, got {lines!r}")
            return lines[1]

        first = request(guest_path)
        directory = dest / source.stem
        check(first == "/" + str(directory.relative_to(root)), "Unexpected output folder")
        check(directory.is_dir() and not directory.is_symlink(), "Missing output folder")
        apps = [p for p in directory.glob("*.app") if p.is_dir() and not p.is_symlink()]
        check(any((p / "Contents/Info.plist").is_file() for p in apps), "Missing extracted app")
        check((directory / "Applications").resolve() == root / "Applications",
              "Applications shortcut left the mock root")
        check(not (root / "Applications").exists(), "Unexpected application installation")
        inode = directory.stat().st_ino
        check(request(guest_path, hyphens=True) == first, "Duplicate request created a new path")
        check(directory.stat().st_ino == inode and list(dest.iterdir()) == [directory],
              "Duplicate request replaced the original")
        print("PASS extraction, private replies, guest ownership and repeat opens", flush=True)

        # Invalidate the cached extraction with an edit. Pre-existing files and
        # redirecting links at the next two names must both survive untouched.
        marker = directory / "my file"
        marker.write_bytes(b"keep original")
        before = directory.stat().st_mtime_ns
        os.utime(directory, ns=(before, before + 2_000_000_000))
        occupied = dest / (source.stem + " (2)")
        occupied.write_bytes(b"do not overwrite")
        alias = dest / (source.stem + " (3)")
        alias.symlink_to(directory)
        new = request(guest_path)
        expected = dest / (source.stem + " (4)")
        check(new == "/" + str(expected.relative_to(root)) and expected.is_dir(),
              "The edited extraction did not get a fresh destination")
        check(marker.read_bytes() == b"keep original" and directory.stat().st_ino == inode,
              "Overwrote the edited extraction")
        check(occupied.read_bytes() == b"do not overwrite" and alias.is_symlink()
              and alias.resolve() == directory, "Overwrote another file or link")
        print("PASS existing folder, file and symlink preserved", flush=True)

        # Editing a descendant does not touch the outer folder's mtime.
        # Work on the extracted test copy only. Each new open must preserve
        # older edits and expose a fresh copy of the data in the source.
        info = next(p for p in expected.glob("*.app/Contents/Info.plist")
                    if p.is_file() and not p.is_symlink())
        rel = info.relative_to(expected)
        pristine = info.read_bytes()
        edited = pristine + b"\n"
        stamp = expected.stat().st_mtime_ns
        info.write_bytes(edited)
        check(expected.stat().st_mtime_ns == stamp, "Outer directory unexpectedly changed")
        after_edit = root / request(guest_path).lstrip("/")
        check(after_edit.parent == dest and after_edit != expected, "Reused the edited folder")
        check(info.read_bytes() == edited and (after_edit / rel).read_bytes() == pristine,
              "Did not preserve both edited and pristine data")
        (after_edit / rel).unlink()
        after_removal = root / request(guest_path).lstrip("/")
        check(after_removal.parent == dest and after_removal not in (expected, after_edit),
              "Reused an incomplete folder")
        check(not (after_edit / rel).exists() and (after_removal / rel).read_bytes() == pristine,
              "Did not preserve the removal and return an intact copy")
        check(request(guest_path) == "/" + str(after_removal.relative_to(root)),
              "A subsequent open did not reuse the intact copy")
        print("PASS nested edit and deletion preserved with fresh intact copies", flush=True)

        applications = root / "Applications"
        applications.mkdir()
        # Version 1 tracked edits, but did not guarantee portable ownership.
        # Keep the digest and mtime valid to isolate the cache version check.
        legacy = after_removal
        legacy_info = legacy / rel
        legacy_inode = legacy_info.stat().st_ino
        digest = os.getxattr(legacy, "user.apfelkern.tree-v2")
        os.setxattr(legacy, "user.apfelkern.tree-v1", digest)
        os.removexattr(legacy, "user.apfelkern.tree-v2")
        fresh = root / request("VIEW\n" + guest_path).lstrip("/")
        check(fresh != legacy and os.getxattr(fresh / rel, "user.idroid.owner") == OWNER,
              "Reused an old extraction without an ownership guarantee")
        check(legacy_info.stat().st_ino == legacy_inode and legacy_info.read_bytes() == pristine
              and "user.apfelkern.tree-v2" not in os.listxattr(legacy),
              "Modified the legacy extraction")
        check(request(guest_path) == "/" + str(fresh.relative_to(root)), "Did not reuse new cache")
        print("PASS legacy cache preserved alongside a reusable extraction", flush=True)

        # A Finder move out of the home directory loses the implicit user
        # owner. Verify the actual inodes, including the launcher's parents.
        bundle = fresh / rel.parts[0]
        installed = bundle.rename(applications / bundle.name)
        for item in (installed, *installed.rglob("*")):
            mode = item.lstat().st_mode
            if stat.S_ISLNK(mode):
                continue
            check("user.idroid.owner" in os.listxattr(item, follow_symlinks=False)
                  and os.getxattr(item, "user.idroid.owner", follow_symlinks=False) == OWNER,
                  f"Missing login ownership on {item.relative_to(applications)}")
            check(mode & 0o222 == 0o200, "Only the app owner should be able to update it")
        check("user.idroid.owner" not in os.listxattr(applications), "Changed the shortcut target")
        print("PASS app stays owner-writable after Finder moves it to Applications", flush=True)

        previous = set(dest.iterdir())
        (downloads / "linked.dmg").symlink_to(source)
        (downloads / "redirect").symlink_to(downloads)
        prefix = "/" + str(DOWNLOADS) + "/"
        request(prefix + "linked.dmg", expect="ERR")
        request(prefix + "redirect/" + source.name, expect="ERR")
        request(prefix + "../Downloads/" + source.name, expect="ERR")
        forged = tmp / "request-target"
        forged.write_text(guest_path, encoding="utf-8")
        request(guest_path, expect="ERR", link=forged)
        check(forged.read_text(encoding="utf-8") == guest_path, "Changed a request link target")
        corrupt = downloads / "Broken.dmg"
        for payload in (b"short", bytes(1024), bytes(512) + b"koly" + bytes(508)):
            corrupt.write_bytes(payload)
            request(prefix + corrupt.name, expect="ERR")
        check(set(dest.iterdir()) == previous, "Rejected request published a folder")
        check(hashlib.sha256(source.read_bytes()).digest() == original, "Source image changed")
        print("PASS rejected file, directory and request links, traversal and corrupt images", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fwprep", type=Path, required=True)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--tmpdir", type=Path, required=True, help="Parent of a fresh private root")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="test-disk-images-", dir=args.tmpdir.resolve()) as name:
        exercise(Path(name), args.image.resolve(strict=True), args.fwprep.resolve(strict=True))


if __name__ == "__main__":
    main()
