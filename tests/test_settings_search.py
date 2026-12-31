#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Restore the agents behind the System Settings search field. Synthetic files only."""
import os
from pathlib import Path
import plistlib
import runpy
import stat
import struct
import tempfile
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[1]
PROGRAM = "/usr/libexec/tuxintosh-settings-search"
MACHO = struct.pack("<8I", 0xFEEDFACF, 0x01000007, 3, 2, 0, 0, 0, 0)


class SettingsSearch(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.project = Path(tmp.name).resolve()
        self.root = self.project / "root"
        app = self.project / "build/runtime/bin/tuxintosh"
        self.install = runpy.run_path(str(ROOT / "scripts/tuxintosh-launch"))["ensure_settings_search"]
        self.note = Mock()
        self.install.__globals__.update(PROJECT=self.project, APP=app, note=self.note)
        self.built = self.project / "guest/settings-donor/build/settings-donor"
        self.built.parent.mkdir(parents=True)
        self.built.write_bytes(MACHO + b"one")
        self.packaged = app.with_name("tuxintosh-settings-search")
        self.binary = self.root / PROGRAM.lstrip("/")
        self.binary.parent.mkdir(parents=True)
        lib = self.root / "System/Library"
        self.agents = lib / "LaunchAgents"
        self.agents.mkdir(parents=True)
        self.orig = lib / "LaunchAgents.orig"
        self.orig.mkdir()
        self.agent = self.agents / "org.tuxintosh.settings-search.plist"
        self.core = [self.agents / f"com.apple.{name}.plist" for name in ("corespotlightd", "corespotlightservice")]
        (self.root / "agent").write_bytes(b"fixture")
        for path in self.core:
            (self.orig / path.name).write_bytes(plistlib.dumps({
                "Label": path.stem, "ProgramArguments": ["/agent"], "MachServices": {path.stem: True},
                "KeepAlive": True, "RunAtLoad": True, "LaunchEvents": {"com.apple.xpc.activity": {}},
                "StartInterval": 30, "StartCalendarInterval": {"Hour": 8}}))

    def snapshot(self):
        return {p: (p.stat().st_ino, p.stat().st_mode, p.stat().st_mtime_ns, p.read_bytes())
                for p in self.root.rglob("*") if p.is_file()}

    def test_install_once_at_aqua_login(self):
        self.binary.parent.chmod(0o555)
        self.addCleanup(self.binary.parent.chmod, 0o755)
        before = self.snapshot()
        self.assertTrue(self.install(self.root))
        self.note.assert_not_called()
        self.assertEqual(self.binary.read_bytes(), self.built.read_bytes())
        self.assertEqual(plistlib.loads(self.agent.read_bytes()), {
            "Label": "org.tuxintosh.settings-search", "ProgramArguments": [PROGRAM],
            "LimitLoadToSessionType": "Aqua", "RunAtLoad": True})
        for path in self.core:
            self.assertEqual(plistlib.loads(path.read_bytes()), {
                "Label": path.stem, "ProgramArguments": ["/agent"], "MachServices": {path.stem: True}})
        installed = self.snapshot()
        self.assertEqual(installed.keys() - before.keys(), {self.binary, self.agent, *self.core})
        for path in (self.binary, self.agent, *self.core):
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o755 if path == self.binary else 0o444)
            self.assertEqual(path.stat().st_uid, os.getuid())
            self.assertNotIn("user.idroid.owner", os.listxattr(path))
            self.assertNotIn("user.idroid.mode", os.listxattr(path))
        self.assertEqual(stat.S_IMODE(self.binary.parent.stat().st_mode), 0o555)
        with patch.object(tempfile, "mkstemp") as create, patch.object(Path, "chmod") as chmod:
            self.assertTrue(self.install(self.root))
            create.assert_not_called()
            chmod.assert_not_called()
        self.assertEqual(self.snapshot(), installed)

    def test_packaged_update_only_replaces_binary(self):
        self.assertTrue(self.install(self.root))
        before = self.snapshot()
        self.packaged.parent.mkdir(parents=True)
        self.packaged.write_bytes(MACHO + b"two")
        self.assertTrue(self.install(self.root))
        after = self.snapshot()
        self.assertNotEqual(before.pop(self.binary)[0], after.pop(self.binary)[0])
        self.assertEqual(before, after)
        self.assertEqual(self.binary.read_bytes(), MACHO + b"two")

    def test_repairs_stale_job_and_permissions(self):
        self.assertTrue(self.install(self.root))
        expected = self.agent.read_bytes()
        self.binary.chmod(0o644)
        self.agent.chmod(0o644)
        self.agent.write_bytes(plistlib.dumps({"KeepAlive": True}))
        self.assertTrue(self.install(self.root))
        self.assertEqual(self.agent.read_bytes(), expected)
        self.assertEqual(stat.S_IMODE(self.binary.stat().st_mode), 0o755)
        self.assertEqual(stat.S_IMODE(self.agent.stat().st_mode), 0o444)

    def test_repair_after_fwprep(self):
        self.assertTrue(self.install(self.root))
        expected = {p: p.read_bytes() for p in (self.agent, *self.core)}
        for path in expected:
            path.unlink()
        self.assertTrue(self.install(self.root))
        self.assertEqual({p: p.read_bytes() for p in self.agents.iterdir()}, expected)

    def test_existing_core_job_needs_no_original(self):
        path = self.core[0]
        path.write_bytes(plistlib.dumps({"Label": path.stem, "Custom": True}))
        (self.orig / path.name).unlink()
        before = self.snapshot()[path]
        self.assertTrue(self.install(self.root))
        self.assertEqual(self.snapshot()[path], before)
        self.assertTrue(self.core[1].is_file())

    def test_missing_or_invalid_donor_keeps_installed_files(self):
        self.assertTrue(self.install(self.root))
        before = self.snapshot()
        self.built.unlink()
        for data in (None, b"bad"):
            with self.subTest(data=data):
                if data:
                    self.built.write_bytes(data)
                self.install(self.root)
                self.note.assert_called_once()
                self.note.reset_mock()
                self.assertEqual(self.snapshot(), before)

    def test_refuse_redirected_paths(self):
        for path in (self.binary, self.agent, self.core[1]):
            path.write_bytes(b"untouched")
        before = self.snapshot()
        outside = self.project / "outside"
        for path in (self.binary, self.binary.parent, self.agent, self.agents, self.orig,
                     self.orig / self.core[0].name, self.root / "agent", self.root, self.core[1]):
            with self.subTest(path=path):
                path.rename(outside)
                path.symlink_to(outside)
                self.assertFalse(self.install(self.root))
                self.note.assert_called_once()
                self.note.reset_mock()
                self.assertTrue(path.is_symlink())
                path.unlink()
                outside.rename(path)
                self.assertEqual(self.snapshot(), before)

    def test_partial_install_retries_in_order(self):
        replace = os.replace
        published = []

        def fail_second_job(src, dst):
            if dst.name == self.core[1].name:
                raise OSError("write failed")
            replace(src, dst)
            published.append(dst.name)

        with patch.object(os, "replace", fail_second_job):
            self.assertFalse(self.install(self.root))
        self.note.assert_called_once()
        self.assertIn("write failed", self.note.call_args.args[0])
        self.assertEqual(published, [self.binary.name, self.core[0].name])
        self.assertEqual(list(self.agents.iterdir()), [self.core[0]])
        self.assertTrue(self.install(self.root))
        self.assertEqual(set(self.agents.iterdir()), {self.agent, *self.core})

    def test_unusable_firmware_changes_nothing(self):
        source = self.orig / self.core[1].name
        good = source.read_bytes()
        for bad in (None, b"broken", good.replace(b"/agent", b"/absent"), good.replace(b"corespotlight", b"different")):
            with self.subTest(bad=bad):
                source.unlink(missing_ok=True)
                if bad is not None:
                    source.write_bytes(bad)
                before = self.snapshot()
                self.assertFalse(self.install(self.root))
                self.note.assert_called_once()
                self.note.reset_mock()
                self.assertEqual(self.snapshot(), before)


if __name__ == "__main__":
    unittest.main()
