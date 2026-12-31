# SPDX-License-Identifier: GPL-3.0-or-later
"""An app maps before binding the mouse, then releases and rebinds it."""
import base64
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time


with tempfile.TemporaryDirectory(prefix="pointer-check-") as tmp:
    base = Path(tmp)
    env = dict(HOME=tmp, PATH=os.environ["PATH"], XDG_RUNTIME_DIR=tmp, TUX_SESSION_DIR=tmp,
               FONTCONFIG_FILE=str(Path(__file__).resolve().with_name("fonts.conf")),
               TUXINTOSH_SHM_ONLY="1", QT_QPA_PLATFORM="offscreen")
    server = subprocess.Popen([sys.argv[1], tmp], env=env)
    client = None

    def wait(check):
        deadline = time.monotonic() + 3
        while not check():
            assert server.poll() is None, ("compositor stopped", server.returncode)
            assert not client or client.poll() is None
            if time.monotonic() > deadline:
                raise TimeoutError("display did not acknowledge event")
            time.sleep(.01)

    def step(cmd):
        client.stdin.write(cmd.encode())
        wait(lambda: json.loads(window.read_bytes())["title"] == cmd)

    try:
        wait(lambda: (base / "tuxintosh-0").is_socket())
        client = subprocess.Popen([sys.argv[2], "pointer-lifecycle"], env=env,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
        window = base / "win-1.json"
        wait(window.exists)
        cursor = base / "cursor.json"
        with (base / "input/events").open("wb", buffering=0) as fifo:
            click = b"1 move 18 20\n1 button 272 1 18 20\n1 button 272 0 18 20\n1 scroll 0 1 18 20\n"
            fifo.write(b"1 focus 1\n" + click)
            time.sleep(.12)
            for cmd in ("a", "b"):
                step(cmd)
                fifo.write(click)
                time.sleep(.12)
                step("t")
                if cmd == "a":
                    step("h")
                    wait(cursor.exists)
                    assert json.loads(cursor.read_bytes())["mode"] == "hidden"
                    step("r")
                    wait(lambda: not cursor.exists())
                    fifo.write(click + b"1 leave\n1 move 19 20\n")
                    time.sleep(.12)
                else:
                    step("i")
                    wait(cursor.exists)
                    shape = json.loads(cursor.read_bytes())
                    assert shape["mode"] == "image", shape
                    assert [shape[k] for k in ("x", "y", "width", "height")] == [5, 3, 24, 16], shape
                    png = base64.b64decode(shape["png"])
                    assert png[:8] == b"\x89PNG\r\n\x1a\n" and png[16:24] == bytes([0, 0, 0, 24, 0, 0, 0, 16])
                    step("j")  # A stale serial must not replace the image.
                    step("t")
                    time.sleep(.05)
                    assert json.loads(cursor.read_bytes()) == shape
                    step("h")  # Hiding still wins, then the image can return.
                    wait(lambda: cursor.exists() and json.loads(cursor.read_bytes())["mode"] == "hidden")
                    step("i")
                    wait(lambda: json.loads(cursor.read_bytes())["mode"] == "image")
                    step("s")  # Old enter serial from the released binding.
                    step("t")  # Let the next display tick publish any stale hide.
                    time.sleep(.05)
                    assert json.loads(cursor.read_bytes())["mode"] == "image", "a stale client hid the pointer"
                    fifo.write(b"1 leave\n")
                    wait(lambda: not cursor.exists())
                    fifo.write(b"1 move 19 20\n")
                    time.sleep(.1)
                    step("t")
                    assert not cursor.exists(), "stale image on re-entry"
            # An ungrabbed popup is visible when the parent is clicked.
            # Touching the owner outside the popup must still deliver a pair.
            step("p")
            wait((base / "win-2.json").exists)
            fifo.write(b"1 button 272 1 130 80\n1 button 272 0 130 80\n")
            time.sleep(.12)
            step("t")
            step("h")
            wait(lambda: cursor.exists() and json.loads(cursor.read_bytes())["mode"] == "hidden")
        output = client.communicate(b"q", timeout=3)[0].decode().splitlines()
        assert not client.returncode and server.poll() is None, output
        assert output.count("enter") >= 2 and output.count("frame") >= 6, output
        assert [x for x in output if x.startswith("button")] == ["button 272 1", "button 272 0"] * 3, output
        assert output.count("axis 0 -10.000") == 2, output
        client = None
        wait(lambda: not cursor.exists())
        print("PASS cursor restoration on pointer release and client exit, stale hide rejected")
        print("PASS clicks and scrolling after delayed mouse binding, release, rebind and popups")
    finally:
        for p in (client, server):
            if p and p.poll() is None:
                p.terminate()
                p.wait(timeout=3)
