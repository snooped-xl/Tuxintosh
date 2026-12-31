# SPDX-License-Identifier: GPL-3.0-or-later
"""Which guest folders may hold a disk image, and the reply for a Finder alias."""
from pathlib import Path
import runpy
import tempfile
import unittest

service = runpy.run_path(str(Path(__file__).resolve().parents[1] / "scripts/disk-images.py"))
Volumes, Problem = service["ImageVolumes"], service["Problem"]


class DiskImagePaths(unittest.TestCase):
    def test_applications_allowed_and_shortcuts_explained(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            volumes = Volumes.__new__(Volumes)
            volumes.root, volumes.live = root, {}
            openers = (volumes.attach, lambda raw: service["open_image"](root, root, None, raw))
            for name in ("Applications", "Users/darwin/Downloads", "Library"):
                (root / name).mkdir(parents=True)
                (root / name / "Alias.dmg").write_bytes(b"book\0\0\0\0mark" + bytes(652))
                (root / name / "Short.dmg").write_bytes(b"x")
                for open_dmg in openers:
                    allowed = name != "Library"
                    for file, reason in (("Alias", "shortcut"), ("Short", "incomplete")):
                        with self.subTest(folder=name, file=file):
                            self.assertRaisesRegex(Problem, reason if allowed else "Applications",
                                                   open_dmg, f"/{name}/{file}.dmg")


if __name__ == "__main__":
    unittest.main()
