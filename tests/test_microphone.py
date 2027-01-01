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
        with patch.object(mic, "SOURCE", None), patch.object(mic, "devices") as devices:
            self.assertIsNone(mic.capture())
            devices.assert_not_called()
        with patch.object(mic, "SOURCE", "unplugged"), patch.object(mic, "devices", return_value={"webcam": ("Camera", "42")}):
            self.assertIsNone(mic.capture())

    def test_catalog(self):
        devices = {"camera": ("Camera", "42"), "headset": ("Headset", "18")}
        with tempfile.TemporaryDirectory() as tmp, patch.object(mic, "devices", return_value=devices), \
                patch.object(mic, "SOURCE", mic.MULTI), patch.object(subprocess, "check_output", return_value="camera\n"):
            folder = Path(tmp)
            entries = mic.catalog(folder)
            self.assertEqual(mic.source_serial(), "42")
            self.assertEqual(mic.source_serial("headset"), "18")
            self.assertIsNone(mic.source_serial("missing"))
            self.assertEqual(len(entries), 2)
            self.assertEqual(len((folder/"mic-list.bin").read_bytes()), 2 * mic.RECORD.size)
            devices["camera"] = ("Renamed", "131")
            self.assertEqual(mic.catalog(folder), entries)
            self.assertEqual(mic.source_serial(), "131")
            with patch.object(mic, "SOURCE", "headset"):
                self.assertEqual(mic.catalog(folder), {})
                self.assertEqual((folder/"mic-list.bin").read_bytes(), b"")

    def test_invalid_input(self):
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        with a, b, patch.object(mic, "capture") as capture:
            b.send(b"X" * 32)
            owner = os.pidfd_open(os.getpid())
            try:
                mic.forward(a, owner, owner, {b"M" * 32: "headset"})
            finally:
                os.close(owner)
            capture.assert_not_called()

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

    def test_default_source_hot_switch(self):
        procs = []
        serials = iter(["42", "42", "99", "99"])

        def synthetic():
            tag = b"aaaa" if not procs else b"bbbb"
            p = subprocess.Popen([sys.executable, "-c",
                f'import os,time;os.write(1,{tag!r}*256);time.sleep(5)'],
                stdout=subprocess.PIPE, bufsize=0)
            procs.append(p)
            return p

        owner = os.pidfd_open(os.getpid())
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        with a, b, patch.object(mic, "SOURCE", mic.MULTI), \
                patch.object(mic, "capture", synthetic), \
                patch.object(mic, "source_serial", side_effect=lambda: next(serials, "99")):
            thread = threading.Thread(target=mic.forward, args=(a, owner, owner), daemon=True)
            thread.start()
            try:
                b.settimeout(1.5)
                b.send(b"R")
                first = b.recv(1920)
                self.assertTrue(first.startswith(b"aaaa"))
                # Keep heartbeat alive across the 1s default-source poll window.
                for _ in range(4):
                    time.sleep(0.35)
                    b.send(b"R")
                switched = b.recv(1920)
                self.assertTrue(switched.startswith(b"bbbb"))
                self.assertEqual(len(procs), 2)
                self.assertIsNotNone(procs[0].poll())
            finally:
                b.close()
                thread.join(1)
                os.close(owner)
            self.assertFalse(thread.is_alive())
            self.assertIsNotNone(procs[-1].poll())


if __name__ == "__main__":
    unittest.main()
