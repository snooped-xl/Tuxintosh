# SPDX-License-Identifier: GPL-3.0-or-later
"""Deterministic pacing policy and private local sockets, no display required."""
import json
import os
from pathlib import Path
import runpy
import socket
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch


bridge = runpy.run_path(str(Path(__file__).resolve().parents[1]/"linux-apps"))
Guard, Source = bridge["PanelGuard"], bridge["FrameSource"]


class PacingPolicy(unittest.TestCase):
    def setUp(self):
        self.guard = Guard()
        self.guard.adaptive = True
        self.addCleanup(self.guard.close)
        self.app = SimpleNamespace()
        self.target = self.guard.channel(self.app)
        self.addCleanup(self.target.close)
        self.owner = (self.app.feedback,1,1)
        self.now = 1_000_000_000

    def window(self, missed=3, rows=1, queue_late=None, rates=(72,72,72,0), pressure=(7,0,0)):
        guard = self.guard
        guard.start = self.now
        self.now += 250_000_000
        guard.total = 18
        guard.late = missed
        guard.backed_up = missed if queue_late is None else queue_late
        guard.swap = self.now
        guard.evaluate(self.now,rows,(self.owner,rates) if rows else None,pressure)

    def reference(self):
        for _ in range(2):
            self.window(0,rows=0)

    def pacing(self):
        self.reference()
        self.window()
        self.idle()
        self.window()
        self.assertEqual(self.request(),(self.now,1,1,66))

    def idle(self):
        with self.assertRaises(BlockingIOError):
            self.target.recv(128)

    def request(self):
        return Source.REQUEST.unpack(self.target.recv(128))

    def test_require_unloaded_reference_and_sustained_misses(self):
        for _ in range(4):
            self.window()
        self.reference()
        for _ in range(3):
            self.window()
            self.window(0)
        self.idle()

    def test_healthy_desktop_and_weak_or_ambiguous_evidence(self):
        self.reference()
        for options in (dict(missed=0),dict(queue_late=0),dict(rows=2),dict(rates=(28,28,28,0)),
                        dict(rates=(72,105,72,0)),dict(rates=(72,72,0,0)),dict(pressure=None),
                        dict(pressure=(0,5,0)),dict(pressure=(0,0,6))):
            self.window(**options)
            self.window(**options)
            self.idle()

    def test_observer_never_intervenes(self):
        self.reference()
        self.guard.adaptive = False
        with patch.object(self.guard,"event") as emit:
            for _ in range(4):
                self.window()
            self.assertTrue(any(c.args[0]=="would-pace" for c in emit.call_args_list))
        self.idle()

    def test_beneficial_trial_eases_after_recovery(self):
        self.pacing()
        for _ in range(5):
            self.window(0,rates=(66,66,66,6))
        commands = []
        try:
            while True:
                commands.append(self.request()[3])
        except BlockingIOError:
            pass
        self.assertEqual(commands[-1],0)
        self.assertEqual(self.guard.limit,0)

    def test_no_benefit_rolls_back_after_half_second(self):
        self.pacing()
        self.window(rates=(66,66,66,6))
        self.idle()
        self.window(rates=(66,66,66,6))
        self.assertEqual(self.request()[3],0)
        for _ in range(6):
            self.window()
        self.idle()

    def test_unreduced_work_rolls_back_even_when_panel_improves(self):
        self.pacing()
        self.window(0)
        self.window(0)
        self.assertEqual(self.request()[3],0)

    def test_epoch_change_and_client_restart(self):
        self.pacing()
        self.owner = (self.app.feedback,1,2)
        self.window()
        self.assertEqual(self.request()[1:],(1,1,0))
        replacement = SimpleNamespace()
        with self.guard.channel(replacement) as new:
            self.owner = (replacement.feedback,1,1)
            self.window()
            with self.assertRaises(BlockingIOError):
                new.recv(128)

    def test_source_age_and_generation(self):
        s = self.app.feedback
        for seq in range(4):
            self.target.send(Source.REPORT.pack(self.now,1,4,seq*8,seq*8,seq*8,0))
            result = s.read(self.now)
            self.now += 111_111_111
        self.assertEqual(result,((s,1,4),(72.,72.,72.,0.)))
        self.assertIsNone(s.read(self.now+150_000_000))
        self.target.send(Source.REPORT.pack(self.now,1,5,30,30,30,0))
        self.assertIsNone(s.read(self.now))

    def test_stale_timing_and_disconnect_fail_open(self):
        self.pacing()
        self.guard.reset(self.now)
        self.assertEqual(self.request()[3],0)
        self.target.close()
        self.assertFalse(self.app.feedback.request(self.now,1,1,66))


class TimingTransport(unittest.TestCase):
    def setUp(self):
        root = tempfile.TemporaryDirectory()
        self.addCleanup(root.cleanup)
        self.home = Path(root.name)
        shell = self.home/"runtime/bin/tuxintosh"
        shell.parent.mkdir(parents=True)
        shell.symlink_to(sys.executable)
        self.manager = SimpleNamespace(rate=72,package=self.home,watch_pid=os.getppid())
        self.path = self.home/"panel.sock"
        self.log = self.home/"events.jsonl"
        self.env = dict(TUX_PROTECT="adaptive",TUX_DUAL_DISPLAY="0",TUX_PROTECT_LOG=str(self.log),
                        TUX_PANEL_TIMING_SOCKET=str(self.path))

    def create(self):
        with patch.dict(os.environ,self.env):
            guard = Guard.create(self.manager)
            self.assertFalse(set(os.environ)&set(bridge["PROTECTION_ENV"]))
        if guard:
            self.addCleanup(guard.close)
        return guard

    def send(self, seq=1, head=0):
        now = time.monotonic_ns()
        with socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM) as sender:
            sender.sendto(f"T1 {head} {seq} {now-100} {now} 1\n".encode(),str(self.path))

    def test_credentials_and_seq_gap(self):
        guard = self.create()
        self.send()
        self.assertTrue(guard.tick([]))
        self.assertEqual(guard.sender,os.getpid())
        self.send(seq=3)
        self.assertTrue(guard.tick([]))
        self.assertEqual(guard.total,0)
        self.send(head=1)
        self.assertTrue(guard.tick([]))
        self.assertFalse(guard.adaptive)
        self.assertEqual(self.log.stat().st_mode&0o777,0o600)
        self.assertEqual(json.loads(self.log.read_text().splitlines()[0])["event"],"adaptive")

    def test_reject_foreign_parent(self):
        self.manager.watch_pid = os.getpid()
        guard = self.create()
        self.send()
        self.assertFalse(guard.tick([]))
        self.assertFalse(self.path.exists())

    def test_dual_observe_only(self):
        self.env["TUX_DUAL_DISPLAY"] = "1"
        self.assertFalse(self.create().adaptive)

    def test_no_clobber_or_public_log(self):
        self.path.write_bytes(b"keep")
        self.assertIsNone(self.create())
        self.assertEqual(self.path.read_bytes(),b"keep")
        self.path.unlink()
        self.log.write_bytes(b"preserve")
        self.assertIsNone(self.create())
        self.assertEqual(self.log.read_bytes(),b"preserve")
        self.assertFalse(self.path.exists())
        self.home.chmod(0o755)
        self.assertIsNone(self.create())

    def test_disabled_no_socket(self):
        for mode in ("","unsupported"):
            self.env["TUX_PROTECT"] = mode
            self.assertIsNone(self.create())
            self.assertFalse(self.path.exists())
            self.assertFalse(self.log.exists())


if __name__=="__main__":
    unittest.main()
