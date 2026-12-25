# SPDX-License-Identifier: GPL-3.0-or-later
"""Synthetic input only. Never open the Linux microphone or the live Mac."""
import importlib.util
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch

path = Path(__file__).resolve().parents[1] / "audio/microphone.py"
spec = importlib.util.spec_from_file_location("microphone", path)
mic = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mic)


class Microphone(unittest.TestCase):
    def test_source(self):
        with patch.object(subprocess, "check_output", return_value=b"[]"):
            self.assertIsNone(mic.capture())
        with patch.object(subprocess, "check_output", return_value=b'[{"info":{"props":{"media.class":"Audio/Source","node.name":"webcam","object.serial":42}}}]'):
            self.assertIsNone(mic.capture())

    def test_private_endpoint(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            folder = root / "Library/Application Support/Apfelkern"
            folder.mkdir(parents=True)
            path = folder / "mic.sock"
            with subprocess.Popen(["sleep", "5"]) as parent:
                owner = os.pidfd_open(parent.pid)
                thread = threading.Thread(target=mic.run, args=(root, Path("/bin/false"), owner), daemon=True)
                thread.start()
                try:
                    for _ in range(100):
                        if path.is_socket():
                            break
                        time.sleep(.01)
                    self.assertEqual(path.stat().st_mode & 0o777, 0o600)
                    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as client:
                        client.settimeout(1)
                        client.connect(str(path))
                        self.assertEqual(client.recv(1), b"")
                finally:
                    parent.terminate()
                    parent.wait()
                    thread.join(1)
                    os.close(owner)
                self.assertFalse(thread.is_alive())
                self.assertFalse(path.exists())

    def test_io(self):
        procs = []

        def synthetic():
            p = subprocess.Popen([sys.executable, "-c",
                'import os,time;os.write(1,b"abcd"*2048);time.sleep(5)'],
                stdout=subprocess.PIPE, bufsize=0)
            procs.append(p)
            return p

        owner = os.pidfd_open(os.getpid())
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        with a, b, patch.object(mic, "capture", synthetic):
            thread = threading.Thread(target=mic.forward, args=(a, owner, owner), daemon=True)
            thread.start()
            try:
                b.settimeout(1)
                time.sleep(.2)
                self.assertFalse(procs)
                for i in range(2):
                    b.send(b"R")
                    time.sleep(.04)
                    data = b""
                    while len(data) < 8192:
                        packet = b.recv(1920)
                        self.assertTrue(packet)
                        self.assertEqual(len(packet) % 4, 0)
                        data += packet
                    self.assertEqual(data, b"abcd" * 2048)
                    if i == 0:
                        time.sleep(1.1)
                        self.assertIsNotNone(procs[0].poll())
            finally:
                b.close()
                thread.join(1)
                os.close(owner)
            self.assertFalse(thread.is_alive())
            self.assertIsNotNone(procs[1].poll())


if __name__ == "__main__":
    unittest.main()
