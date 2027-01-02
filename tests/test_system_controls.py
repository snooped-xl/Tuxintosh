# SPDX-License-Identifier: GPL-3.0-or-later
import base64
import os
from pathlib import Path
import plistlib
import re
import runpy
import shutil
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
BATTERY = runpy.run_path(str(ROOT / "scripts/host-battery.py"))
BRIGHTNESS = runpy.run_path(str(ROOT / "scripts/host-brightness.py"))
CONTROLS = runpy.run_path(str(ROOT / "desktop/system_controls.py"))
SESSION = runpy.run_path(str(ROOT / "session/session.py"))
BRIDGE = runpy.run_path(str(ROOT / "desktop/desktop-bridge.py"))


class TestHostBattery(unittest.TestCase):
    def test_reads_system_battery_and_ignores_peripheral(self):
        with tempfile.TemporaryDirectory() as tmp:
            sysfs = Path(tmp)
            # Peripheral mouse battery (must be ignored)
            mouse = sysfs / "hidpp_battery_0"
            mouse.mkdir()
            (mouse / "type").write_text("Battery\n")
            (mouse / "scope").write_text("Device\n")
            (mouse / "capacity").write_text("20\n")

            # System laptop battery + AC adapter
            bat = sysfs / "BAT1"
            bat.mkdir()
            (bat / "type").write_text("Battery\n")
            (bat / "present").write_text("1\n")
            (bat / "capacity").write_text("87\n")
            (bat / "status").write_text("Discharging\n")
            (bat / "voltage_now").write_text("16200000\n")
            (bat / "current_now").write_text("1850000\n")
            (bat / "charge_now").write_text("4500000\n")
            (bat / "cycle_count").write_text("14\n")

            ac = sysfs / "ACAD"
            ac.mkdir()
            (ac / "type").write_text("Mains\n")
            (ac / "online").write_text("0\n")

            rep = BATTERY["read_battery_report"](sysfs)
            self.assertIsNotNone(rep)
            self.assertEqual(rep["percent"], 87)
            self.assertEqual(rep["status"], 3)
            self.assertEqual(rep["plugged"], 0)
            self.assertEqual(rep["present"], 1)
            self.assertEqual(rep["voltage"], 16200)
            self.assertEqual(rep["current"], -1850)
            self.assertEqual(rep["charge"], 4500)
            self.assertEqual(rep["cycles"], 14)

            pkt = BATTERY["encode_report"](rep)
            self.assertEqual(len(pkt), 40)
            self.assertEqual(pkt[:4], b"IDBT")
            unpacked = struct.unpack("<I9i", pkt)
            self.assertEqual(unpacked[1], 87)
            self.assertEqual(unpacked[7], -1850)

    def test_no_battery_returns_none(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assertFalse(BATTERY["has_system_battery"](Path(tmp)))
            self.assertIsNone(BATTERY["read_battery_report"](Path(tmp)))


class TestHostBrightness(unittest.TestCase):
    def test_prefers_raw_backlight_and_clamps(self):
        with tempfile.TemporaryDirectory() as tmp:
            bl = Path(tmp)
            fw = bl / "acpi_video0"
            fw.mkdir()
            (fw / "type").write_text("firmware\n")
            (fw / "max_brightness").write_text("100\n")
            (fw / "brightness").write_text("50\n")

            raw = bl / "nvidia_wmi_ec_backlight"
            raw.mkdir()
            (raw / "type").write_text("raw\n")
            (raw / "max_brightness").write_text("200\n")
            (raw / "brightness").write_text("150\n")

            info = BRIGHTNESS["read_brightness"](bl)
            self.assertEqual(info, ("nvidia_wmi_ec_backlight", 150, 200, 75))
            self.assertEqual(BRIGHTNESS["clamp_raw_for_percent"](0, 200, min_percent=2), 4)
            self.assertEqual(BRIGHTNESS["clamp_raw_for_percent"](150, 200, min_percent=2), 200)


class TestSystemControlsParsers(unittest.TestCase):
    def test_nmcli_escaped_colons_and_dedup(self):
        raw_devs = (
            "eno1:ethernet:connected:Wired connection 1\n"
            "lo:loopback:connected (externally):lo\n"
            "wlan0:wifi:disconnected:\n"
        )
        devs = CONTROLS["parse_nmcli_devices"](raw_devs)
        self.assertEqual(devs["wifi_dev"], "wlan0")
        self.assertEqual(devs["wifi_state"], "disconnected")
        self.assertEqual(devs["eth_conn"], "Wired connection 1")

        raw_wifi = (
            " :Home\\:5G:54:WPA2:wlan0\n"
            " :Home\\:5G:78:WPA2:wlan0\n"
            "*:CafeGuest:42:--:wlan0\n"
            " : :90:WPA2:wlan0\n"
        )
        nets = CONTROLS["parse_nmcli_wifi_list"](raw_wifi)
        self.assertEqual(len(nets), 2)
        self.assertEqual(nets[0]["ssid"], "CafeGuest")
        self.assertTrue(nets[0]["in_use"])
        self.assertEqual(nets[0]["security"], "")
        self.assertEqual(nets[1]["ssid"], "Home:5G")
        self.assertEqual(nets[1]["signal"], 78)

    def test_brightness_gamma_fallback_without_backlight(self):
        G = CONTROLS["set_backlight_percent"].__globals__
        with tempfile.TemporaryDirectory() as tmp:
            gui = {"XDG_RUNTIME_DIR": tmp, "HYPRLAND_INSTANCE_SIGNATURE": "test"}
            with patch.object(CONTROLS["SystemControls"], "_refresh_all_async",
                              lambda self: None), \
                 patch.object(G["shutil"], "which",
                              side_effect=lambda name: "/usr/bin/" + name
                              if name in ("hyprctl", "hyprsunset") else None), \
                 patch.dict(G, read_backlight=lambda: None), \
                 patch.dict(G, _apply_hyprsunset_gamma=lambda pct, gui_env=None: True):
                controls = CONTROLS["SystemControls"](lambda: None, gui_env=gui)
                self.assertTrue(controls._refresh_brightness())
                rows = controls.items()
                brightness = next(row for row in rows if row["id"] == CONTROLS["BRIGHTNESS_ID"])
                self.assertEqual(brightness["menu"][0]["label"], "Display Brightness: 100%")
                controls._run_bg = lambda fn: fn()
                controls._handle_brightness("click", {"item": 2003})
                self.assertEqual((Path(tmp) / "tuxintosh-brightness.state").read_text(), "90\n")
                self.assertEqual(controls._brightness["percent"], 90)

    def test_wpctl_sinks_parser(self):
        sample = """\
Audio
 ├─ Devices:
 │      46. G435 Wireless Gaming Headset        [alsa]
 ├─ Sinks:
 │      58. G435 Wireless Gaming Headset Analog Stereo [vol: 0.40]
 │  *   60. Built-in Audio Analog Stereo        [vol: 0.70 MUTED]
 ├─ Sources:
 │  *   61. Built-in Audio Analog Stereo        [vol: 1.00]
 ├─ Filters:
 │      79. tux.playback.deadbeef               [Audio/Sink]
Video
 ├─ Sinks:
 │      99. Fake Video Sink                     [vol: 1.00]
"""
        sinks = CONTROLS["parse_wpctl_sinks"](sample)
        self.assertEqual(len(sinks), 2)
        self.assertEqual(sinks[0], {
            "id": 58,
            "name": "G435 Wireless Gaming Headset Analog Stereo",
            "default": False,
            "volume": 40,
            "muted": False,
        })
        self.assertEqual(sinks[1], {
            "id": 60,
            "name": "Built-in Audio Analog Stereo",
            "default": True,
            "volume": 70,
            "muted": True,
        })

    def test_png_icons_valid_for_tray_inc(self):
        for encoded in (
            CONTROLS["make_wifi_icon"](3, True, True),
            CONTROLS["make_wifi_icon"](0, False, False),
            CONTROLS["make_brightness_icon"](2),
            CONTROLS["make_audio_icon"](3, False),
            CONTROLS["make_audio_icon"](0, True),
        ):
            raw = base64.b64decode(encoded)
            self.assertEqual(raw[:16], b"\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR")
            w, h = struct.unpack(">II", raw[16:24])
            self.assertEqual((w, h), (36, 36))
            self.assertLessEqual(len(raw), 131072)


class TestSessionHotkeys(unittest.TestCase):
    def test_desktop_lua_contains_asus_hotkeys(self):
        lua = (ROOT / "session/desktop.lua").read_text()
        for sym in (
            "XF86AudioRaiseVolume",
            "XF86AudioLowerVolume",
            "XF86AudioMute",
            "XF86AudioMicMute",
            "XF86MonBrightnessUp",
            "XF86MonBrightnessDown",
            "XF86TouchpadToggle",
            "XF86KbdBrightnessUp",
            "XF86KbdBrightnessDown",
            "XF86Launch3",
            "XF86Launch4",
            "XF86Fn_F5",
        ):
            self.assertIn(sym, lua)
        self.assertNotIn("XF86Launch1", lua)

    def test_session_module_exposes_hotkey_handlers(self):
        mod = runpy.run_path(str(ROOT / "session/session.py"))
        for fn in (
            "adjust_brightness",
            "handle_volume",
            "handle_touchpad",
            "handle_kbd_backlight",
            "handle_asus",
            "is_asus_auto_brightness",
        ):
            self.assertIn(fn, mod)

    def test_open_editor_hotkey_uses_standard_env_and_fallbacks(self):
        lua = (ROOT / "session/desktop.lua").read_text()
        match = re.search(
            r'hl\.bind\("CTRL \+ ALT \+ A", hl\.dsp\.exec_cmd\("((?:[^"\\]|\\.)*)"\), keys\)', lua)
        self.assertIsNotNone(match)
        command = match.group(1).replace('\\"', '"')
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "bin"
            binary.mkdir()
            (binary / "sh").symlink_to("/bin/sh")
            log = Path(tmp) / "editor.log"
            for name in ("antigravity", "code", "codium", "zed", "xdg-open", "fake-editor"):
                tool = binary / name
                tool.write_text(f'#!/bin/sh\necho {name} "$@" >> "$EDITOR_LOG"\n')
                tool.chmod(0o755)

            def run(extra):
                log.unlink(missing_ok=True)
                env = {"PATH": str(binary), "EDITOR_LOG": str(log), **extra}
                subprocess.run(["/bin/sh", "-c", command], cwd=tmp, env=env, check=True)
                return log.read_text().split()[0]

            self.assertEqual(run({}), "antigravity")
            self.assertEqual(run({"EDITOR": "code"}), "code")
            self.assertEqual(run({"VISUAL": "codium"}), "codium")
            self.assertEqual(run({"TUX_EDITOR": "fake-editor --flag"}), "fake-editor")
            for name in ("antigravity", "code", "codium", "zed"):
                (binary / name).unlink()
            self.assertEqual(run({}), "xdg-open")

    def test_liquid_glass_hud_renders_all_icons(self):
        import cairo
        hud = runpy.run_path(str(ROOT / "session/hud.py"))
        surface = cairo.ImageSurface(cairo.FORMAT_ARGB32, 64, 64)
        ctx = cairo.Context(surface)
        for icon in ("volume", "mic", "brightness", "touchpad", "kbd", "profile", "aura", "rog"):
            for muted in (False, True):
                hud["_draw_icon"](ctx, icon, 32.0, 32.0, 0.72, muted, hud["ACCENTS"]["blue"], 0.4, 0.5)
        self.assertTrue(hud["hud_socket_path"]({"XDG_RUNTIME_DIR": "/tmp"}).endswith("/tuxintosh-hud.sock"))


class TestGenericAppLaunch(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name)
        self.root = self.base / "Tuxintosh" / "root"
        (self.root / "sbin").mkdir(parents=True)
        (self.root / "sbin/launchd").write_text("")
        self.caches = self.root / "Users/darwin/Library/Caches/Apfelkern"
        self.caches.mkdir(parents=True)
        contents = self.root / "Applications/Example.app/Contents"
        contents.mkdir(parents=True)
        (contents / "Info.plist").write_bytes(plistlib.dumps({"ApfelkernClientIndex": 42}))
        self.portal = self.root / "Library/Application Support/Apfelkern/LinuxApps/42"
        self.portal.mkdir(parents=True)

    def test_any_app_bundle_uses_generic_host_launch(self):
        with patch.dict(os.environ, {"XDG_DATA_HOME": str(self.base)}, clear=False):
            os.environ.pop("HYPRLAND_INSTANCE_SIGNATURE", None)
            self.assertEqual(SESSION["toggle_guest_app"]("/Applications/Example.app"), 0)
            self.assertEqual((self.caches / "host-launch").read_text(),
                             "reopen:42:/Applications/Example.app\n")
            (self.portal / "win-1.json").write_text("{}")
            self.assertEqual(SESSION["toggle_guest_app"]("/Applications/Example.app"), 0)
            self.assertEqual((self.caches / "host-launch").read_text(),
                             "toggle:42:/Applications/Example.app\n")
            self.assertFalse(SESSION["host_launch_request"]("/Applications/../Bad.app"))
            self.assertEqual(SESSION["toggle_guest_app"]("/tmp/NotApplications.app"), 1)

    def test_screenshot_install_writes_generic_alias_and_preserves_entries(self):
        with tempfile.TemporaryDirectory(dir=ROOT / "tests") as tmp:
            base = Path(tmp)
            root = base / "root"
            aliases = root / "Library/Application Support/Apfelkern"
            aliases.mkdir(parents=True, exist_ok=True)
            (root / "Applications").mkdir(exist_ok=True)
            for folder in (root, root / "Library", root / "Library/Application Support",
                           aliases, root / "Applications"):
                folder.chmod(0o755)
            manifest = aliases / "exec-aliases"
            manifest.write_text(
                "/System/Applications/Fixture.app/Contents/MacOS/Fixture\t"
                "/Applications/New Fixture.app/Contents/MacOS/Fixture\n")
            source = base / "src/TuxBridge"
            image = source.parent / BRIDGE["APP"]
            (image / "Contents/MacOS").mkdir(parents=True)
            for folder in (image, image / "Contents", image / "Contents/MacOS"):
                folder.chmod(0o755)
            (image / "Contents/Info.plist").write_bytes(plistlib.dumps({
                "CFBundleIdentifier": "org.tuxintosh.Screenshot",
                "CFBundleExecutable": "TuxintoshScreenshot",
            }))
            binary = image / "Contents/MacOS/TuxintoshScreenshot"
            binary.write_bytes(b"\xcf\xfa\xed\xfe" + b"fixture")
            binary.chmod(0o755)
            BRIDGE["install_screenshot"](root, source)
            lines = manifest.read_text().splitlines()
            self.assertIn(
                "/System/Applications/Fixture.app/Contents/MacOS/Fixture\t"
                "/Applications/New Fixture.app/Contents/MacOS/Fixture", lines)
            self.assertIn(
                "/System/Applications/Utilities/Screenshot.app/Contents/MacOS/Screenshot\t"
                "/Applications/Tuxintosh Screenshot.app/Contents/MacOS/TuxintoshScreenshot", lines)

    def test_exec_alias_manifest_matches_any_configured_app(self):
        compiler = shutil.which("c++") or shutil.which("g++")
        if not compiler:
            self.skipTest("C++ compiler unavailable")
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "exec-alias-test"
            built = subprocess.run(
                [compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                 str(ROOT / "tests/exec_alias.cpp"), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
