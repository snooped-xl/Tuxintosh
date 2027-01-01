#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for AppleGVA hardware video bundle & preference provisioning."""
import importlib.machinery
import importlib.util
from pathlib import Path
import plistlib
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
loader = importlib.machinery.SourceFileLoader("tux_launch_gva", str(ROOT / "scripts" / "tuxintosh-launch"))
spec = importlib.util.spec_from_loader("tux_launch_gva", loader)
tux_launch = importlib.util.module_from_spec(spec)
loader.exec_module(tux_launch)


class TestAppleGVAVideo(unittest.TestCase):
    def test_ensure_applegva_video_provisions_bundles_and_preserves_prefs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "System/Library/Extensions/reims-graphics.bundle"
            for rel, content in (
                ("Contents/Info.plist", b"<plist/>"),
                ("Contents/MacOS/reims-graphics", b"MACHO-DUMMY"),
                ("Contents/Resources/wire-version-3", b""),
                ("Contents/_CodeSignature/CodeResources", b"<sig/>"),
            ):
                p = src / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(content)

            (src / "Contents/MacOS/reims-graphics").chmod(0o755)

            prefs = root / "Library/Preferences"
            prefs.mkdir(parents=True, exist_ok=True)
            global_p = prefs / ".GlobalPreferences.plist"
            global_p.write_bytes(plistlib.dumps({"AppleLocale": "en_US"}, fmt=plistlib.FMT_BINARY))

            self.assertTrue(tux_launch.ensure_applegva_video(root))

            dst_bin = root / "Library/GPUBundles/reims-graphics.bundle/Contents/MacOS/reims-graphics"
            hevc_bin = root / "Library/GPUBundles/AppleIntelSKLGraphicsVADriver.bundle/Contents/MacOS/AppleIntelSKLGraphicsVADriver"
            self.assertEqual(dst_bin.read_bytes(), b"MACHO-DUMMY")
            self.assertEqual(hevc_bin.read_bytes(), b"MACHO-DUMMY")
            # Copies keep the verified system extension single-linked.
            self.assertNotEqual(dst_bin.stat().st_ino, (src / "Contents/MacOS/reims-graphics").stat().st_ino)
            self.assertNotEqual(hevc_bin.stat().st_ino, (src / "Contents/MacOS/reims-graphics").stat().st_ino)
            self.assertEqual((src / "Contents/MacOS/reims-graphics").stat().st_nlink, 1)

            gva_data = plistlib.loads((prefs / "com.apple.AppleGVA.plist").read_bytes())
            self.assertIs(gva_data.get("gvaForceAMDKE"), True)

            glob_raw = global_p.read_bytes()
            self.assertTrue(glob_raw.startswith(b"bplist"))
            glob_data = plistlib.loads(glob_raw)
            self.assertEqual(glob_data.get("AppleLocale"), "en_US")
            self.assertIs(glob_data.get("gvaForceAMDKE"), True)

            # Second call is idempotent.
            self.assertTrue(tux_launch.ensure_applegva_video(root))

            # A byte-identical copy with the wrong mode must be repaired: the
            # kernel checks the exact mode before accepting the driver.
            dst_bin.chmod(0o644)
            hevc_bin.chmod(0o644)
            self.assertTrue(tux_launch.ensure_applegva_video(root))
            self.assertEqual(dst_bin.stat().st_mode & 0o7777, 0o755)
            self.assertEqual(hevc_bin.stat().st_mode & 0o7777, 0o755)

    def test_ensure_applegva_video_noop_without_bundle(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assertFalse(tux_launch.ensure_applegva_video(Path(tmp)))


if __name__ == "__main__":
    unittest.main()
