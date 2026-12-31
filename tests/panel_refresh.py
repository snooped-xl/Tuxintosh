#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run with python3 -I tests/panel_refresh.py build/bin/tuxintosh."""
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile


def check(exe, saved, override, expected):
    with tempfile.TemporaryDirectory() as tmp, socket.socket() as server:
        work = Path(tmp)
        config = work / "config" / "Tuxintosh" / "Tuxintosh.conf"
        config.parent.mkdir(parents=True)
        initial = f"[General]\nclipboard=false\nrefresh={saved}\n"
        config.write_text(initial)
        root = work / "root"
        root.mkdir()
        # A unique script name also isolates the shell's process cleanup.
        kernel = work / "fake-kernel"
        kernel.write_text('#!/bin/sh\nprintf "%s\\n" "$@" > kernel.args\nread -r unused || :\n')
        kernel.chmod(0o700)
        server.bind(("127.0.0.1", 0))
        server.listen(1)
        server.settimeout(5)
        port = str(server.getsockname()[1])
        assert port != "27042"
        args = [exe, "--port", port, "--root", root, "--kernel", kernel,
                "--scratch", work / "scratch", "--grab", work / "shot.png", "--grab-delay", "50"]
        if override is not None:
            args += ["--refresh", str(override)]
        env = dict(os.environ, QT_QPA_PLATFORM="offscreen", QT_FORCE_STDERR_LOGGING="1",
                   XDG_CONFIG_HOME=str(work / "config"),
                   XDG_CACHE_HOME=str(work / "cache"), XDG_DATA_HOME=str(work / "data"))
        with subprocess.Popen(args, cwd=work, env=env, stderr=subprocess.PIPE, text=True) as app:
            try:
                if expected is None:
                    _, log = app.communicate(timeout=5)
                    assert app.returncode == 2 and "--refresh" in log and not (work / "kernel.args").exists(), log
                    return
                with server.accept()[0] as conn:
                    actual = (work / "kernel.args").read_text().splitlines()
                    rates = [actual[i+1] for i, arg in enumerate(actual) if arg == "--refresh"]
                    assert rates == ([str(expected)] if expected else []), actual
                    # Use the real IDPW field to report the guest timing separately
                    # from the number of frame updates arriving at the client.
                    hz = expected or 60
                    conn.sendall(struct.pack("<4sIII4sIII", b"IDPW", 1, hz, 0, b"IDFB", 32, 20, 1)
                                 + bytes([255, 64, 0, 255]) * 32 * 20)
                    _, log = app.communicate(timeout=5)
                    assert app.returncode == 0 and f"guest display refresh {hz} Hz" in log, log
                    assert "Tuxintosh kernel failure:" not in log, log
                    assert (work / "shot.png").is_file()
                    assert config.read_text() == initial
            finally:
                if app.poll() is None:
                    app.terminate()
                    try:
                        app.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        app.kill()


if __name__ == "__main__":
    binary = Path(sys.argv[1]).resolve(strict=True)
    for case in [(72, None, 72), (60, 72, 72), (3, None, 0), (72, 10, 10), (72, 240, 240),
                 (72, 0, None), (72, 9, None), (72, 280, 280), (72, 300, 300), (72, 301, None), (72, "72.5", None)]:
        check(binary, *case)
    print("Panel refresh passed for saved rates, command-line overrides and invalid input")
