# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise only the JSON control queue, without a desktop or sound server."""
import json
from pathlib import Path
import runpy
import unittest
from unittest.mock import patch

Worker = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'volume.py'))['Worker']
A = 'tux.playback.' + 'a' * 32
B = 'tux.playback.' + 'b' * 32


class FakeWorker:
    def __init__(self):
        self.stdin = self
        self.output = bytearray()
        self.limit = None

    def write(self, data):
        if self.limit == 0:
            return None
        block = data[:self.limit]
        self.output.extend(block)
        return len(block)

    def poll(self):
        return None


class TestRoutes(unittest.TestCase):
    def setUp(self):
        self.w = Worker()
        self.proc = self.w.proc = FakeWorker()
        self.enterContext(patch.dict(Worker.update.__globals__, birth=lambda pid: 45))

    def post(self, **row):
        self.w.update(json.dumps(row))

    def test_lifecycle(self):
        self.post(route='aa', sink=A)
        self.assertFalse(self.w.active)
        self.post(add='aa', pid=2)
        self.post(add='bb', pid=12, sink=B)
        with patch.dict(Worker.update.__globals__, birth=lambda pid: 99):
            self.post(route='aa', sink=A)
        self.post(route='aa', sink=A)
        self.post(route='bb', sink=None)
        self.post(remove='aa')
        self.post(route='aa', sink=B)
        self.assertEqual(self.proc.output.decode().splitlines(),
                         ['A aa 2 45', f'A bb 12 45 {B}', f'A aa 2 45 {A}', 'A bb 12 45', 'R aa'])
        self.assertEqual(self.w.active, {'bb': 'A bb 12 45'})

    def test_invalid_names_never_retain_approval(self):
        for bad in [None, 3, True, [], {}, 'sink', A+'\n', A+'\nR aa', A.upper(), A[:-1], A+'1']:
            self.post(add='aa', pid=2, sink=A)
            self.post(add='aa', pid=2, sink=bad)
            self.assertEqual(self.w.active['aa'], 'A aa 2 45')
        self.post(add='aa', pid=2, sink=A)
        self.post(add='aa', pid=2)
        self.post(add='bb', pid=True, sink=B)
        self.post(add='bb', pid=5, remove='aa')
        self.post(route='zz', sink=B)
        self.assertEqual(self.w.active, {'aa': 'A aa 2 45'})
        self.assertNotIn(b'R aa', self.proc.output)

    def test_backpressure_and_replay(self):
        self.proc.limit = 0
        for i in range(512):
            self.post(add=f'{i:096x}', pid=i+3, sink=A)
        self.assertGreater(len(self.w.pending), 65536)
        self.assertEqual(len(self.w.active), 512)
        self.post(route='0'*96, sink=B)
        self.post(remove='0'*96)
        self.proc.limit = 1997
        while self.w.pending:
            self.w.sync(1.0)
        self.assertEqual(len(self.proc.output.splitlines()), 514)
        self.assertEqual(self.proc.output.decode().splitlines()[-1], 'R '+'0'*96)
        self.w.proc = None
        other = FakeWorker()
        with patch('subprocess.Popen', return_value=other), patch('os.set_blocking'), \
                patch.object(FakeWorker, 'fileno', create=True, return_value=42):
            self.w.sync(.25)
        self.assertEqual(other.output.decode().splitlines(), ['G 0.25', *self.w.active.values()])
        self.assertNotIn(B.encode(), other.output)


if __name__ == '__main__':
    unittest.main()
