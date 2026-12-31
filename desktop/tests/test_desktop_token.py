# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the non-cloud desktop route with synthetic launch definitions."""
import os
from pathlib import Path
import plistlib
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import cloud_start as m


class DesktopTokens(unittest.TestCase):
    def test_only_system_mode_can_use_the_desktop_cache(self):
        with tempfile.TemporaryDirectory() as directory:
            lib = Path(directory).resolve() / "System/Library"
            agent = lib / m._CTK_AGENT
            daemon = lib / m._CTK_JOB
            cache = lib / m._CACHE
            for path in (agent, daemon, cache):
                path.parent.mkdir(parents=True)
            job = {"Label": "token"}
            system = dict(job, MachServices={m._TOKEN_CLIENT: True})
            agent.write_bytes(plistlib.dumps(job))
            daemon.write_bytes(plistlib.dumps(system))
            cache.write_bytes(plistlib.dumps({"LaunchDaemons": {m._CTK_PATH: system}}))
            original = agent.read_bytes()
            disabled = plistlib.dumps(dict(job, Disabled=True), fmt=plistlib.FMT_BINARY, sort_keys=False)
            baseline = cache.read_bytes(), daemon.read_bytes()
            with patch.multiple(m, _CTK_PINS=(m._digest(original), m._digest(disabled)),
                                _CTK_DAEMON=m._digest(daemon.read_bytes()),
                                _DESKTOP_CACHE=m._digest(cache.read_bytes())):
                for mode in ("normal", "unavailable", "system"):
                    with patch.dict(os.environ, TUX_CTK_MODE=mode), m.selected_events(lib.parent.parent) as active:
                        self.assertFalse(active)
                        self.assertEqual(agent.read_bytes(), disabled if mode == "system" else original)
                        self.assertEqual((cache.read_bytes(), daemon.read_bytes()), baseline)
                    self.assertEqual(agent.read_bytes(), original)
                cache.write_bytes(b"unrecognized")
                with patch.dict(os.environ, TUX_CTK_MODE="system"), m.selected_events(lib.parent.parent):
                    self.assertEqual(agent.read_bytes(), original)


if __name__ == "__main__":
    unittest.main()
