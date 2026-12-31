# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the guest installer using temporary stand-ins for the apps and job cache."""
import os
from pathlib import Path
import plistlib
import shutil
import stat
import struct
import tempfile
import unittest
from unittest.mock import patch

import importlib.util

spec = importlib.util.spec_from_file_location("guest_install", Path(__file__).with_name("install.py"))
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)


def fake_binary(path):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(struct.pack("<8I", 0xFEEDFACF, 0x01000007, 3, 2, 0, 0, 0, 0)
                     + b"org.tuxintosh.catalog.v1")
    path.chmod(0o755)


def app(path, source):
    info = path / "Contents/Info.plist"
    info.parent.mkdir(parents=True)
    shutil.copy2(m.HERE / source / "Info.plist", info)
    name = plistlib.loads(info.read_bytes())["CFBundleExecutable"]
    fake_binary(info.parent / "MacOS" / name)


class TestGuest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        base = Path(tmp.name).resolve()
        self.root = base / "guest"
        self.driver = base / "build"
        self.cache = self.root / m.CACHE
        for path in ("Users/darwin", "Applications", "Library", m.JOB.parent, m.CACHE.parent):
            (self.root / path).mkdir(parents=True)
        self.initial = {"LaunchDaemons": {"/example.plist": {"Label": "example"}},
                        "Other": {"Settings": [True, 12, b"opaque"]}}
        self.cache.write_bytes(plistlib.dumps(self.initial, fmt=plistlib.FMT_BINARY))
        self.cache.chmod(0o444)
        self.baseline = self.cache.with_name("launchd.plist.orig")
        self.baseline.write_bytes(b"original firmware stand-in")
        files = self.driver / m.FILES.name
        app(files, "files")
        app(files / "Contents/PlugIns/LinuxFinder.appex", "finder-extension")
        resources = files / "Contents/Resources"
        resources.mkdir()
        (resources / "Tuxintosh.jpg").write_bytes(b"test")
        app(self.driver / m.INDEX.name, "spotlight")
        fake_binary(self.driver / m.SERVICE.name)
        shutil.copy2(m.HERE / "metadata" / m.JOB.name, self.driver / m.JOB.name)

    def run_install(self):
        return m.install(self.root, self.driver)

    def account_fixtures(self):
        original = self.root / m.ORIGINAL_AGENTS
        original.mkdir()
        jobs = {}
        for label, (service, program) in m.ACCOUNT_SPECS.items():
            job = {"Label": label, "ProgramArguments": [m.FRAMEWORKS + program],
                   "MachServices": {service: True}, "KeepAlive": {"SuccessfulExit": False}}
            if label == "com.apple.imagent":
                names = ("com.apple.authkit.user-info-changed", "com.apple.private.IMCore.LoggedIntoHSA2")
                job["LaunchEvents"] = {"com.apple.distnoted.matching": {k: {"Name": k} for k in names}}
            if label == "com.apple.amsaccountsd":
                job.pop("KeepAlive")
                job["RunAtLoad"] = True
                event = "com.apple.AppleMediaServices.activeicloudaccountchanged"
                job["LaunchEvents"] = {"com.apple.notifyd.matching": {event: {"Notification": event}}}
            name = label + ".plist"
            (original / name).write_bytes(plistlib.dumps(job))
            (original / name).chmod(0o444)
            jobs["/" + str(m.AGENTS / name)] = job
        self.baseline.write_bytes(plistlib.dumps({"LaunchDaemons": jobs}))
        return jobs

    def test_session_only_jobs(self):
        source = self.account_fixtures()
        original = self.baseline.read_bytes()
        self.assertTrue(self.run_install())
        private = self.root / m.ACCOUNT_JOBS
        self.assertEqual({p.name for p in private.iterdir()}, {Path(p).name for p in source})
        for name, job in source.items():
            model = private / Path(name).name
            self.assertFalse((self.root / name.lstrip("/")).exists())
            self.assertEqual(stat.S_IMODE(model.stat().st_mode), 0o444)
            self.assertEqual(plistlib.loads(model.read_bytes()),
                             {k: v for k, v in job.items() if k not in ("KeepAlive", "RunAtLoad")})
        self.assertEqual(self.baseline.read_bytes(), original)
        self.assertEqual(set(plistlib.loads(self.cache.read_bytes())["LaunchDaemons"]),
                         {"/example.plist", "/" + str(m.JOB)})
        self.assertFalse(self.run_install())
        (private / "personal-file").write_text("untouched")
        with self.assertRaises(ValueError):
            self.run_install()
        self.assertEqual((private / "personal-file").read_text(), "untouched")

    def test_skip_existing_service(self):
        self.account_fixtures()
        existing = "/System/Cryptexes/App/System/Library/LaunchAgents/provider.plist"
        self.initial["LaunchDaemons"][existing] = {
            "Label": "other", "MachServices": {"com.apple.imagent.desktop.auth": True}}
        self.cache.chmod(0o644)
        self.cache.write_bytes(plistlib.dumps(self.initial))
        self.assertTrue(self.run_install())
        self.assertFalse((self.root / m.ACCOUNT_JOBS / "com.apple.imagent.plist").exists())
        self.assertFalse(self.run_install())

    def test_reject_mismatched_backup(self):
        self.account_fixtures()
        model = self.root / m.ORIGINAL_AGENTS / "com.apple.imagent.plist"
        model.chmod(0o644)
        model.write_bytes(plistlib.dumps({"Label": "changed"}))
        with self.assertRaises(ValueError):
            self.run_install()
        self.assertFalse((self.root / m.ACCOUNT_JOBS).exists())
        self.assertFalse((self.root / m.FILES).exists())

    def test_idempotent_and_upgrade(self):
        self.assertTrue(self.run_install())
        self.assertFalse(self.run_install())
        data = plistlib.loads(self.cache.read_bytes())
        self.assertEqual(data["LaunchDaemons"].pop("/" + str(m.JOB)), m.DEFINITION)
        self.assertEqual(data, self.initial)
        self.assertEqual(self.baseline.read_bytes(), b"original firmware stand-in")
        self.assertEqual(stat.S_IMODE(self.cache.stat().st_mode), 0o444)
        old = self.cache.stat().st_ino
        with (self.driver / m.SERVICE.name).open("ab") as f:
            f.write(b"updated")
        self.assertTrue(self.run_install())
        self.assertEqual(self.cache.stat().st_ino, old)
        self.assertTrue((self.root / m.SERVICE).read_bytes().endswith(b"updated"))

    def test_no_conflicts(self):
        self.cache.chmod(0o644)
        for job in ({"Label": m.JOB.stem}, {"MachServices": {m.MACH_SERVICE: True}}):
            self.initial["LaunchDaemons"]["/other.plist"] = job
            self.cache.write_bytes(plistlib.dumps(self.initial))
            with self.assertRaises(ValueError):
                self.run_install()
            self.assertFalse((self.root / m.FILES).exists())

    def test_optional_disk_clients(self):
        (self.root / m.DISK.parent).mkdir(parents=True)
        opener = self.driver / m.OPENER.name
        app(opener, m.BUNDLES[m.OPENER])
        (opener / "Contents/Resources").mkdir()
        with self.assertRaises(ValueError):
            self.run_install()
        self.assertFalse((self.root / m.FILES).exists())
        cli = self.driver / m.DISK.name
        fake_binary(cli)
        with self.assertRaises(ValueError):
            self.run_install()
        with cli.open("ab") as f:
            f.write(b"APF-ATTACH\nAPF-DETACH\nAPF-INFO")
        self.assertTrue(self.run_install())
        self.assertEqual((self.root / m.DISK).read_bytes(), cli.read_bytes())
        self.assertTrue((self.root / m.OPENER / "Contents/MacOS/TuxintoshDiskImageOpener").is_file())
        self.assertFalse(self.run_install())

    def disk_clients(self):
        (self.root / m.DISK.parent).mkdir(parents=True)
        app(self.driver / m.OPENER.name, m.BUNDLES[m.OPENER])
        cli = self.driver / m.DISK.name
        fake_binary(cli)
        with cli.open("ab") as f:
            f.write(b"APF-ATTACH\nAPF-DETACH\nAPF-INFO")

    def old_viewer(self):
        contents = self.root / m.LEGACY_OPENER / "Contents"
        (contents / "Resources").mkdir(parents=True)
        source = m.HERE / m.BUNDLES[m.OPENER] / "Info.plist"
        (contents / "Info.plist").write_bytes(source.read_bytes().replace(b"Tuxintosh", b"Apfelkern"))
        binary = contents / "MacOS/ApfelkernDiskImageOpener"
        fake_binary(binary)
        with binary.open("ab") as f:
            f.write(b"org.apfelkern.diskimageopener\0_OBJC_CLASS_$_Opener\0"
                    b"application:openFiles:\0--register\0--restore")
        return binary

    def test_upgrade_disk_opener(self):
        old = self.old_viewer()
        self.assertTrue(self.run_install())  # No disk helpers in this build.
        self.assertTrue(old.exists())
        self.disk_clients()
        self.assertTrue(self.run_install())
        self.assertFalse((self.root / m.LEGACY_OPENER).exists())
        self.assertTrue((self.root / m.OPENER).is_dir())
        self.assertFalse(self.run_install())
        self.old_viewer()  # A previous upgrade left both names in Applications.
        viewer = self.root / m.OPENER
        inode = viewer.stat().st_ino
        self.assertTrue(self.run_install())
        self.assertEqual(viewer.stat().st_ino, inode)
        self.assertFalse((self.root / m.LEGACY_OPENER).exists())
        self.assertFalse(self.run_install())

    def test_previous_opener_must_be_managed(self):
        self.disk_clients()
        binary = self.old_viewer()
        info = binary.parent.parent / "Info.plist"
        original = info.read_bytes()
        info.write_bytes(original.replace(b"org.apfelkern", b"org.unrelated"))
        with self.assertRaises(ValueError):
            self.run_install()
        info.write_bytes(original)
        personal = info.parent / "Resources/personal"
        personal.write_bytes(b"keep")
        with self.assertRaises(ValueError):
            self.run_install()
        self.assertEqual(personal.read_bytes(), b"keep")
        personal.unlink()
        fake_binary(binary)  # Valid Intel header, wrong application.
        with self.assertRaises(ValueError):
            self.run_install()
        self.assertTrue(binary.is_file())
        self.assertFalse((self.root / m.OPENER).exists())
        self.assertFalse((self.root / m.DISK).exists())

    def test_restore_previous_opener_on_late_failure(self):
        self.disk_clients()
        binary = self.old_viewer()
        old = binary.stat().st_ino
        original = m.rename

        def fail_at_cache(a, b, exchange):
            if b == self.cache:
                self.assertTrue((self.root / m.OPENER).is_dir())
                self.assertFalse((self.root / m.LEGACY_OPENER).exists())
                raise InterruptedError("fixture interruption")
            original(a, b, exchange)

        with patch.object(m, "rename", fail_at_cache), self.assertRaises(InterruptedError):
            self.run_install()
        self.assertEqual(old, binary.stat().st_ino)
        self.assertFalse((self.root / m.OPENER).exists())
        self.assertFalse((self.root / m.DISK).exists())
        self.assertEqual(set((self.root / "Applications").iterdir()), {self.root / m.LEGACY_OPENER})

    def test_no_grafts(self):
        other = self.root.parent / "outside"
        other.mkdir()
        alias = self.root / m.SUPPORT.parent
        alias.symlink_to(other, target_is_directory=True)
        with self.assertRaises(ValueError):
            self.run_install()
        self.assertFalse(list(other.iterdir()))
        alias.unlink()
        os.link(self.cache, other / "hardlink")
        with self.assertRaises(ValueError):
            self.run_install()

    def test_preserve_unmanaged(self):
        self.run_install()
        extra = self.root / m.FILES / "extra"
        extra.write_bytes(b"keep")
        with self.assertRaises(ValueError):
            self.run_install()
        self.assertEqual(extra.read_bytes(), b"keep")

    def test_revert_on_failure(self):
        self.account_fixtures()
        original = m.rename

        def fail_at_cache(a, b, exchange):
            if b == self.cache:
                raise InterruptedError("fixture interruption")
            original(a, b, exchange)

        with patch.object(m, "rename", fail_at_cache):
            with self.assertRaises(InterruptedError):
                self.run_install()
        self.assertEqual(plistlib.loads(self.cache.read_bytes()), self.initial)
        for dst in (m.JOB, m.INDEX, m.FILES, m.SERVICE, m.ACCOUNT_JOBS):
            self.assertFalse((self.root / dst).exists())


if __name__ == "__main__":
    unittest.main()
