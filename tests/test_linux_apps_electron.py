#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Synthetic tests for generic Chromium/Electron and Wayland capability detection."""
import importlib.machinery
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
loader = importlib.machinery.SourceFileLoader("linux_apps_mod", str(ROOT / "desktop" / "linux-apps"))
spec = importlib.util.spec_from_loader("linux_apps_mod", loader)
linux_apps = importlib.util.module_from_spec(spec)
loader.exec_module(linux_apps)


class TestLinuxAppsElectron(unittest.TestCase):
    def compile_fixture(self, directory, name, library=None):
        compiler = shutil.which("cc") or shutil.which("gcc")
        if not compiler:
            self.skipTest("C compiler unavailable")
        source = Path(directory) / (name + ".c")
        source.write_text("int main(void){return 0;}\n", encoding="utf-8")
        output = Path(directory) / name
        command = [compiler, str(source), "-o", str(output)]
        if library:
            command += ["-Wl,--no-as-needed", "-l" + library]
        built = subprocess.run(command, capture_output=True, text=True)
        if built.returncode:
            self.skipTest(f"could not link fixture with {library}: {built.stderr[-160:]}")
        return output

    def test_detects_shell_wrapped_electron_and_merges_gpu_flags(self):
        with tempfile.TemporaryDirectory() as tmp:
            wrapper = Path(tmp) / "custom-music-app"
            wrapper.write_text("#!/bin/bash\nexec electron42 /usr/lib/example/app.asar \"$@\"\n", encoding="utf-8")
            wrapper.chmod(0o755)
            app = {"desktop_id": "org.example.custom-music.desktop", "name": "Custom Music",
                   "terminal": False, "categories": []}
            self.assertTrue(linux_apps.looks_chromium(app, [str(wrapper)]))
            argv = linux_apps.wayland_argv(
                app, [str(wrapper), "--enable-features=Foo", "--disable-features=Bar"])
            self.assertIn("--ozone-platform=wayland", argv)
            for flag in ("--enable-gpu-rasterization", "--enable-zero-copy",
                         "--enable-accelerated-2d-canvas"):
                self.assertIn(flag, argv)
            enabled = next(a for a in argv if a.startswith("--enable-features="))
            for feature in ("Foo", "CanvasOopRasterization", "WaylandWindowDecorations",
                            "VaapiVideoDecodeLinuxGL", "AcceleratedVideoDecodeLinuxGL"):
                self.assertIn(feature, enabled.split("=", 1)[1].split(","))
            disabled = next(a for a in argv if a.startswith("--disable-features="))
            self.assertEqual(set(disabled.split("=", 1)[1].split(",")), {"Bar", "Vulkan"})
            # Re-running must not duplicate flags or feature entries.
            self.assertEqual(linux_apps.wayland_argv(app, argv), argv)

    def test_detects_runtime_layout_without_app_name(self):
        with tempfile.TemporaryDirectory() as tmp:
            for marker in (Path("resources") / "app.asar", Path("chrome-sandbox")):
                with self.subTest(marker=str(marker)):
                    root = Path(tmp) / marker.name
                    exe_dir = root / "bundle"
                    exe = exe_dir / "launcher"
                    exe_dir.mkdir(parents=True)
                    (exe_dir / marker).parent.mkdir(parents=True, exist_ok=True)
                    (exe_dir / marker).write_bytes(b"fixture")
                    exe.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
                    exe.chmod(0o755)
                    app = {"desktop_id": "org.example.unknown.desktop", "name": "Unknown",
                           "terminal": False, "categories": []}
                    self.assertTrue(linux_apps.looks_chromium(app, [str(exe)]))
                    out = linux_apps.wayland_argv(app, [str(exe)])
                    self.assertIn("--enable-gpu-rasterization", out)
                    self.assertIn("--disable-features=Vulkan", out)

    def test_ignores_non_electron_shell_wrapper(self):
        with tempfile.TemporaryDirectory() as tmp:
            wrapper = Path(tmp) / "plain-tool"
            wrapper.write_text("#!/bin/sh\nexec /usr/bin/python3 -m http.server\n", encoding="utf-8")
            wrapper.chmod(0o755)
            app = {"desktop_id": "org.example.plain.desktop", "name": "Plain Tool",
                   "terminal": False, "categories": []}
            self.assertFalse(linux_apps.looks_chromium(app, [str(wrapper)]))
            self.assertEqual(linux_apps.wayland_argv(app, [str(wrapper)]), [str(wrapper)])

    def test_elf_needed_parser_reads_dynamic_libraries(self):
        with tempfile.TemporaryDirectory() as tmp:
            wayland = self.compile_fixture(tmp, "wayland-tool", "wayland-client")
            x11 = self.compile_fixture(tmp, "x11-tool", "X11")
            needed_wl = linux_apps.elf_needed(wayland)
            needed_x11 = linux_apps.elf_needed(x11)
            self.assertTrue(any(lib.startswith("libwayland-client") for lib in needed_wl))
            self.assertTrue(any(lib.startswith("libX11") for lib in needed_x11))
            script = Path(tmp) / "script"
            script.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            self.assertIsNone(linux_apps.elf_needed(script))

    def test_portal_and_client_preexec_helpers_spawn_cleanly(self):
        # Verify owned files have no undefined globals inside preexec callbacks.
        for rel in ("desktop/linux-apps", "desktop/desktop.py"):
            src = (ROOT / rel).read_text(encoding="utf-8")
            compile(src, rel, "exec")
        subprocess.run(["/usr/bin/true"], preexec_fn=linux_apps._portal_nice, check=True)
        subprocess.run(["/usr/bin/true"], preexec_fn=linux_apps._client_priority_preexec, check=True)
        # The portal compositor uses preexec_fn and pass_fds together.
        read_fd, write_fd = os.pipe()
        try:
            subprocess.run(["/usr/bin/true"], pass_fds=(read_fd,),
                           preexec_fn=linux_apps._portal_nice, check=True)
        finally:
            os.close(read_fd)
            os.close(write_fd)

    def test_client_priority_preexec_blocks_negative_self_boost(self):
        code = (
            "import os, resource, sys\n"
            "lim = resource.getrlimit(resource.RLIMIT_NICE)\n"
            "assert lim[0] <= 20 and lim[1] <= 20, lim\n"
            "assert os.getpriority(os.PRIO_PROCESS, 0) >= 0\n"
            "try:\n"
            "    os.setpriority(os.PRIO_PROCESS, 0, -8)\n"
            "    sys.exit(2)\n"
            "except PermissionError:\n"
            "    sys.exit(0)\n"
        )
        p = subprocess.run(
            ["/usr/bin/python3", "-c", code],
            preexec_fn=linux_apps._client_priority_preexec,
            capture_output=True,
            text=True,
        )
        self.assertEqual(p.returncode, 0, p.stderr)

    def test_needs_xwayland_uses_capabilities_not_app_names(self):
        with tempfile.TemporaryDirectory() as tmp:
            wayland = self.compile_fixture(tmp, "native-wayland-app", "wayland-client")
            x11 = self.compile_fixture(tmp, "x11-app", "X11")
            plain = self.compile_fixture(tmp, "plain-app")
            chromium_dir = Path(tmp) / "chromium-fixture"
            chromium_dir.mkdir()
            (chromium_dir / "chrome-sandbox").write_bytes(b"fixture")
            chromium = chromium_dir / "fixture-browser"
            chromium.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            chromium.chmod(0o755)
            base = {"terminal": False, "categories": []}
            capable = dict(base, desktop_id="org.example.capable.desktop", name="Capable")
            plain_app = dict(base, desktop_id="org.example.plain.desktop", name="Plain")
            terminal = dict(base, desktop_id="org.example.terminal.desktop", name="Terminal",
                            categories=["System", "TerminalEmulator"])
            named_like_terminal = dict(base, desktop_id="kitty.desktop", name="kitty")
            chromium_app = dict(base, desktop_id="org.example.browser.desktop", name="Browser")
            with mock.patch.dict(os.environ, {"TUX_XWAYLAND": "1"}, clear=False):
                os.environ.pop("TUX_XWAYLAND_CHROMIUM", None)
                self.assertFalse(linux_apps.needs_xwayland(capable, [str(wayland)]))
                self.assertTrue(linux_apps.needs_xwayland(plain_app, [str(plain)]))
                self.assertTrue(linux_apps.needs_xwayland(plain_app, [str(x11)]))
                # An app merely named like a terminal gets no special treatment.
                self.assertTrue(linux_apps.needs_xwayland(named_like_terminal, [str(plain)]))
                # Terminal capability without X11 linkage avoids a satellite;
                # an X11 terminal still gets one.
                self.assertFalse(linux_apps.needs_xwayland(terminal, [str(plain)]))
                self.assertTrue(linux_apps.needs_xwayland(terminal, [str(x11)]))
                self.assertFalse(linux_apps.needs_xwayland(chromium_app, [str(chromium)]))
                self.assertTrue(linux_apps.needs_xwayland(chromium_app, [str(chromium)],
                                                         is_flatpak=True))
                self.assertTrue(linux_apps.needs_xwayland({"_session": True}, []))
            with mock.patch.dict(os.environ, {"TUX_XWAYLAND": "1", "TUX_XWAYLAND_CHROMIUM": "1"},
                                 clear=False):
                self.assertTrue(linux_apps.needs_xwayland(chromium_app, [str(chromium)]))
                self.assertFalse(linux_apps.needs_xwayland(capable, [str(wayland)]))
            with mock.patch.dict(os.environ, {"TUX_XWAYLAND": "0"}, clear=False):
                self.assertFalse(linux_apps.needs_xwayland(plain_app, [str(plain)]))


if __name__ == "__main__":
    unittest.main()
