# SPDX-License-Identifier: GPL-3.0-or-later
"""Synthetic Settings resources and the signed no-SDK donor."""
import ctypes
import hashlib
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sysconfig
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DONOR = ROOT / "guest/settings-donor"


def group(*rows, **conditions):
    return dict(localizableStrings=list(rows), **conditions)


class Terms(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        lib = Path(tmp.name) / "terms.so"
        subprocess.run(["cc", "-shared", "-fPIC", "-Wall", "-Wextra", "-Werror",
                        "-I" + sysconfig.get_path("include"), str(ROOT / "tests/settings_donor.c"),
                        "-o", str(lib)], check=True)
        library = ctypes.PyDLL(str(lib))
        cls.owned = library.owned
        cls.owned.argtypes = [ctypes.py_object, ctypes.py_object]
        cls.parser = library.parse
        cls.parser.argtypes = [ctypes.py_object]
        cls.parser.restype = ctypes.py_object

    def parse(self, english, **options):
        data = dict(bundle="example.pane", attrs={}, english=english)
        data.update(options)
        return self.parser(plistlib.loads(plistlib.dumps(data)))

    def test_localization_fallback_and_empty_keywords(self):
        en = {"Page A": group(dict(title="Alpha", index="a, b"), dict(title="Beta", index=""))}
        other = {"Page A": group(dict(title="Пункт", index="один, два"))}
        self.assertEqual(self.parse(en, local=other), [
            ("example.pane*Page A*0", "example.pane.Page A.0", "Пункт", "один, два"),
            ("example.pane*Page A*1", "example.pane.Page A.1", "Beta", "")])
        self.assertEqual(self.parse(en, local={"Page A": group(dict(title=""))}), self.parse(en))

    def test_title_variants(self):
        en = {"a": {}, "b": group(dict(title="Pane", index="one"))}
        self.assertEqual(self.parse(en, title="Pane"), [
            ("example.pane*b*title*0", "example.pane.b.title.0", "Pane", "one")])
        self.assertEqual(self.parse(en, title="Other")[-1],
                         ("example.pane*title", "example.pane.title", "Other", ""))

    def test_conditions_preserve_ordinals(self):
        row = dict(title="One", index="")
        en = {"a": group(row, portableOnly=True),
              "b": group(dict(row, desktopOnly=True), dict(row, portableOnly=True), row),
              "c": group(row, desktopOnly=True)}
        for portable, ordinals in ((True, [0, 2, 3]), (False, [1, 3, 4])):
            found = self.parse(en, portable=portable)
            self.assertEqual([int(entry[0].split("*")[-1]) for entry in found], ordinals)
        self.assertEqual(self.parse(en, choice={"hiddenSearchAnchors": ["b"]})[0][0], "example.pane*c*4")

    def test_unavailable_panes(self):
        en = {"a": group(dict(title="One", index=""))}
        for options in (dict(attrs={"hidden": True}), dict(choice={"hidden": True}),
                        dict(attrs={"providesAvailabilityCheck": True}), dict(attrs={"representations": [{}]}),
                        dict(attrs={"hasPersonalities": True})):
            with self.subTest(options=options):
                self.assertEqual(self.parse(en, **options), [])
        self.assertTrue(self.parse(en, attrs={"providesAvailabilityCheck": True}, choice={}))

    def test_probe_is_only_the_first_main_row_and_matches_full(self):
        appearance = "com.apple.Appearance-Settings.extension"
        en = {"Main": group(dict(title="First", index="x"), dict(title="Second", index="y")),
              "Other": group(dict(title="Third", index="z"))}
        result = self.parse(en, bundle=appearance, title="Third", probe=True)
        self.assertEqual(result, [(appearance + "*Main*0", appearance + ".Main.0", "First", "x")])
        self.assertEqual(result, self.parse(en, bundle=appearance, title="Third")[:1])
        self.assertEqual(self.parse(en, probe=True), [])

    def test_only_live_matching_marker_gives_ownership(self):
        uid = "example.pane*Main*0"
        self.assertTrue(self.owned(uid, uid))
        for marker in (None, "", True, "example.pane*Main*1"):
            self.assertFalse(self.owned(uid, marker))
        self.assertFalse(self.owned("unrelated", "unrelated"))

    def test_malformed_input_fails_without_truncating_ids(self):
        good = group(dict(title="One", index="a"))
        for en in ({"a": group(dict(index="a"))}, {"a": group(dict(title="b", index=2))},
                   {"a": {"localizableStrings": {}}}, {"a*b": good}, {"a"*1200: good}):
            self.assertIsNone(self.parse(en))


class Signature(unittest.TestCase):
    def test_only_settings_bundle_identity(self):
        with tempfile.TemporaryDirectory() as tmp:
            donor = Path(tmp) / "guest/settings-donor"
            shutil.copytree(DONOR, donor, ignore=shutil.ignore_patterns("build"))
            (Path(tmp) / "scripts").mkdir()
            shutil.copy(ROOT / "scripts/sign-entitlements.py", Path(tmp) / "scripts")
            subprocess.run([donor / "build-nosdk.sh"], check=True)
            data = (donor / "build/settings-donor").read_bytes()
        self.assertEqual(struct.unpack_from("<II", data), (0xfeedfacf, 0x1000007))
        pos = 32
        for _ in range(struct.unpack_from("<I", data, 16)[0]):
            command, size = struct.unpack_from("<II", data, pos)
            if command == 0x1d:
                break
            pos += size
        else:
            self.fail("missing LC_CODE_SIGNATURE")
        start, length = struct.unpack_from("<II", data, pos + 8)
        self.assertEqual(start + length, len(data))
        signature = data[start:]
        magic, size, count = struct.unpack_from(">III", signature)
        self.assertEqual(magic, 0xfade0cc0)
        self.assertLessEqual(size, length)
        slots = {}
        for i in range(count):
            slot, off = struct.unpack_from(">II", signature, 12 + i * 8)
            n = struct.unpack_from(">I", signature, off + 4)[0]
            slots[slot] = signature[off:off+n]
        self.assertEqual(set(slots), {0, 2, 5, 7})
        cd = slots[0]
        self.assertEqual(cd[:4], bytes.fromhex("fade0c02"))
        hashes, _, special, pages, limit = struct.unpack_from(">5I", cd, 16)
        self.assertEqual((special, pages, limit), (7, (start + 4095) // 4096, start))
        for slot in (2, 5, 7):
            off = hashes - slot * 32
            self.assertEqual(cd[off:off+32], hashlib.sha256(slots[slot]).digest())
        for i in range(pages):
            off = hashes + i * 32
            self.assertEqual(cd[off:off+32], hashlib.sha256(data[i*4096:min(start, (i+1)*4096)]).digest())
        key, value = "com.apple.private.corespotlight.bundleid", "com.apple.systempreferences"
        self.assertEqual(slots[5][:4], bytes.fromhex("fade7171"))
        self.assertEqual(plistlib.loads(slots[5][8:]), {key: value})
        self.assertEqual(slots[7][:4], bytes.fromhex("fade7172"))

        def tlv(tag, body):
            return bytes((tag, len(body))) + body

        pair = tlv(12, key.encode()) + tlv(12, value.encode())
        self.assertEqual(slots[7][8:], tlv(0x70, b"\x02\x01\x01" + tlv(0xb0, tlv(0x30, pair))))


if __name__ == "__main__":
    unittest.main()
