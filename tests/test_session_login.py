#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline tests. All paths, compositor calls and process states are synthetic."""
from argparse import Namespace
import importlib.util
import json
from pathlib import Path
import signal
import tempfile
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[1]


def module(name):
    spec = importlib.util.spec_from_file_location(Path(name).stem, ROOT / name)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


login = module("session/session.py")
guard = module("session/guard.py")
recovery = module("session/recovery.py")
displays = module("session/displays.py")
install = module("scripts/install-session.py")


def monitor(name, x=0, **extra):
    defaults = dict(name=name, width=1920, height=1080, x=x, y=0, scale=1,
                    refreshRate=74.97, transform=0, mirrorOf="none")
    return {**defaults, **extra}


class Cases(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name)
        self.rows = [monitor("DP-2"), monitor("HDMI-A-1", 1920, refreshRate=59.94)]
        self.args = Namespace(previous=None, primary=None, secondary=None, single=False, remove=False)

    def build(self, name):
        root = self.base / name
        for item in ("scripts/tuxintosh-launch", "build/runtime/bin/tuxintosh",
                     "build/runtime/kernel/ikernel", "build/metal/kernel/ikernel",
                     "build/metal/kernel/ikernel-dual", "build/metal/kernel/loginwindow-dual"):
            path = root / item
            path.parent.mkdir(exist_ok=True, parents=True)
            path.touch(mode=0o700)
        return root

    def test_modes(self):
        screens = displays.select_outputs(self.rows)
        self.assertEqual(displays.arguments(screens),
                         ["--primary", "DP-2", "--size", "1920x1080", "--rate", "60",
                          "--secondary", "HDMI-A-1"])
        self.assertEqual(displays.arguments(screens[:1])[-1], "75")
        for w, h, hz, expected in ((1920, 1200, 164.87, 165), (3840, 2160, 144, 144),
                                   (2560, 1440, 179.95, 180),
                                   (1280, 720, 360, 300)):
            s = displays.screen(monitor("eDP-1", width=w, height=h, refreshRate=hz))
            self.assertEqual(displays.arguments([s])[-3:], [f"{w}x{h}", "--rate", str(expected)])

    def test_private_mouse_preferences(self):
        settings = self.base / "kcminputrc"
        settings.write_text('[Libinput][1][2][Test USB Mouse]\nPointerAcceleration=-0.2\n'
                            'PointerAccelerationProfile=1\nNaturalScroll=true\n'
                            '[Libinput][1][3][Other]\nPointerAcceleration=nan\n'
                            '[Libinput][1][4][evil";os.exit()]\nPointerAccelerationProfile=2\n')
        with patch.dict("os.environ", XDG_CONFIG_HOME=str(self.base)):
            layout = displays.Layout(self.base, Mock(), {})
            for screens in ((), displays.select_outputs(self.rows)):
                layout.write(screens)
                text = layout.path.read_text()
                self.assertIn('output="", mode="preferred"', text)
                self.assertIn('name="test-usb-mouse", sensitivity=-0.2, accel_profile="flat", natural_scroll=true', text)
                self.assertEqual(text.count('hl.device('), 1)
        settings.write_text("[broken")
        self.assertEqual(displays.mouse_rules(settings), "")

    def test_native_rate_never_trades_pixels_for_refresh(self):
        modes = ["1280x720@240.00Hz", "1920x1080@72.00Hz", "1920x1080@60.00Hz",
                 '1920x1080@99"; os.exit()', None, "1920x1080@nanHz"]
        rows = [monitor("DP-1", refreshRate=60, availableModes=modes),
                monitor("DP-2", 1920, refreshRate=60, availableModes=["1920x1080@59.999Hz"])]
        selected = displays.select_outputs(rows)
        self.assertEqual(selected[0].mode, "1920x1080@72.00")
        self.assertEqual(selected[1].mode, "1920x1080@59.999")
        self.assertEqual(displays.arguments(selected)[5], "60")
        self.assertNotIn("240", displays.render(selected))
        for bad in (None, {}, ["1280x720@144Hz"], ["1920x1080@30Hz"]):
            self.assertEqual(displays.screen(monitor("DP-1", availableModes=bad)).mode, "preferred")

    @patch.object(displays.time, "sleep")
    def test_restore_pair_before_single_fallback(self, sleep):
        pair = json.dumps([dict(s, availableModes=["1920x1080@120.00Hz"]) for s in self.rows])
        layout = displays.Layout(self.base, Mock(), {})
        layout.ctl = Mock(side_effect=[pair, pair, "ok"] + ["[]"] * 6 + ["ok", pair, pair])
        self.assertIn("--secondary", layout.launch_args(True))
        self.assertNotIn("@120", layout.path.read_text())

    def test_overrides(self):
        for options in (dict(secondary="DP-2"), dict(primary="HDMI-A-1"),
                        dict(primary="HDMI-A-1", secondary="DP-2")):
            selected = displays.select_outputs(self.rows, **options)
            self.assertEqual([s.name for s in selected], ["HDMI-A-1", "DP-2"])
            lua = displays.render(selected)
            self.assertIn('output="HDMI-A-1", mode="preferred", position="0x0"', lua)
            self.assertIn('output="DP-2", mode="preferred", position="1920x0"', lua)
            self.assertIn('direct_scanout=1', lua)
        for options in (dict(primary="DP-7"), dict(secondary="eDP-1"), dict(single=True)):
            self.assertEqual(len(displays.select_outputs(self.rows, **options)), 1)

    def test_fallback(self):
        for extra in (dict(width=1921), dict(disabled=True), dict(mirrorOf="DP-2"),
                      dict(transform=1), dict(scale=1.5), dict(width=4096), dict(height=319),
                      dict(name='DP-9"; os.exit()'), dict(refreshRate=float("nan"))):
            rows = [self.rows[0], {**self.rows[1], **extra}]
            self.assertEqual(len(displays.select_outputs(rows)), 1)
        self.assertEqual(len(displays.select_outputs(self.rows + [monitor("DP-3")])), 1)
        for rows in ([], {}, None, [self.rows[0]] * 2, [None]):
            self.assertEqual(displays.arguments(displays.select_outputs(rows)),
                             ["--size", "1920x1080", "--rate", "60"])

    @patch.object(displays.time, "sleep")
    @patch.object(displays.subprocess, "check_output")
    def test_private_compositor(self, ctl, sleep):
        layout = displays.Layout(self.base, Mock(), {})
        self.assertIsNone(layout.ctl("reload"))
        layout.env = dict(TUX_PRIVATE_BUS="1", XDG_SESSION_DESKTOP="Tuxintosh",
                          WAYLAND_DISPLAY="wayland-test", HYPRLAND_INSTANCE_SIGNATURE="7")
        self.assertIsNone(layout.ctl("reload"))
        ctl.assert_not_called()
        layout.env["HYPRLAND_INSTANCE_SIGNATURE"] = "private_1234"
        one, pair = json.dumps(self.rows[:1]), json.dumps(self.rows)
        ctl.side_effect = [one, pair, pair, "ok", pair, pair]
        self.assertIn("--secondary", layout.launch_args(True))
        for item in ctl.call_args_list:
            self.assertEqual(item.args[0][:3], ["/usr/bin/hyprctl", "-i", "private_1234"])
        ctl.side_effect = [pair, pair, "ok", pair] + ["[]"] * 5 + ["ok"] + ["[]"] * 6
        self.assertNotIn("--secondary", layout.launch_args(True))
        self.assertFalse(layout.single)
        self.assertNotIn("DP-2", layout.path.read_text())
        ctl.side_effect = [pair, pair, "ok", pair, pair]
        self.assertIn("--secondary", layout.launch_args(True))

    @patch.object(displays.time, "sleep")
    def test_late_neighbor_and_settled_refresh(self, sleep):
        layout = displays.Layout(self.base, Mock(), {})
        one, pair = json.dumps(self.rows[:1]), json.dumps(self.rows)
        preferred = json.dumps([{**s, "refreshRate": 72} for s in self.rows])
        # The second connector appears after several identical single reports.
        # An unstable sample after the reload must reset the confirmation.
        layout.ctl = Mock(side_effect=[one] * 4 + [pair, pair, "ok", preferred, one,
                                               pair, preferred, preferred])
        self.assertEqual(layout.launch_args(True),
                         ["--primary", "DP-2", "--size", "1920x1080", "--rate", "72",
                          "--secondary", "HDMI-A-1"])
        self.assertEqual(sleep.call_count, 10)

    @patch.object(displays.time, "sleep")
    def test_bounded_single_and_new_pair_on_next_boot(self, sleep):
        layout = displays.Layout(self.base, Mock(), {})
        one, pair = json.dumps(self.rows[:1]), json.dumps(self.rows)
        layout.ctl = Mock(side_effect=[one] * 6 + ["ok", one, one])
        self.assertNotIn("--secondary", layout.launch_args(True))
        self.assertEqual(sleep.call_count, 7)
        layout.ctl.side_effect = [pair, pair, None, "ok", one, one]
        self.assertNotIn("--secondary", layout.launch_args(True))
        self.assertNotIn("HDMI-A-1", layout.path.read_text())
        layout.ctl.side_effect = [pair, pair, "ok", pair, pair]
        self.assertIn("--secondary", layout.launch_args(True))

    @patch.object(displays.time, "sleep")
    def test_manual_reset_and_explicit_single_stay_single(self, sleep):
        pair = json.dumps(self.rows)
        for config in ({}, {"single": True}):
            layout = displays.Layout(self.base, Mock(), config)
            layout.ctl = Mock(return_value="ok")
            if not config:
                layout.restore()
            for allow_dual in (False, True, True):
                layout.ctl.side_effect = [pair, pair, "ok", pair, pair]
                self.assertNotIn("--secondary", layout.launch_args(allow_dual))
                self.assertTrue(layout.single)
                self.assertNotIn("HDMI-A-1", layout.path.read_text())

    @patch.object(displays.time, "sleep")
    def test_one_boot_fallback_keeps_detection(self, sleep):
        layout = displays.Layout(self.base, Mock(), {})
        pair = json.dumps(self.rows)
        layout.ctl = Mock(side_effect=[pair, pair, "ok", pair, pair])
        self.assertNotIn("--secondary", layout.launch_args(False))
        layout.ctl.side_effect = [pair, pair, "ok", pair, pair]
        self.assertIn("--secondary", layout.launch_args(True))

    @patch.object(displays.time, "sleep")
    def test_single_settles_after_preferred_and_default_reload(self, sleep):
        layout = displays.Layout(self.base, Mock(), {})
        pair = json.dumps(self.rows)
        one = json.dumps(self.rows[:1])
        changed = json.dumps([monitor("DP-2", width=1280, height=720, refreshRate=59.94)])
        for before in ([one, one, "ok"], [pair, pair, None, "ok"]):
            layout.ctl = Mock(side_effect=before + [one, changed, "[]", changed, changed])
            self.assertEqual(layout.launch_args(len(before) == 4),
                             ["--primary", "DP-2", "--size", "1280x720", "--rate", "60"])
            self.assertFalse(layout.single)
        late = json.dumps([monitor("DP-1", x=-1920), self.rows[0]])
        layout.ctl = Mock(side_effect=[one, one, "ok", late, late])
        self.assertEqual(layout.launch_args(False), displays.arguments(displays.select_outputs(self.rows[:1])))
        layout.ctl = Mock(side_effect=[one, one, "ok"] + [changed, one] * 3)
        self.assertEqual(layout.launch_args(False), displays.arguments(()))
        layout.ctl = Mock(side_effect=[one, one, None])
        self.assertEqual(layout.launch_args(False), displays.arguments(displays.select_outputs(self.rows[:1])))

    @patch.object(displays.time, "sleep")
    @patch.object(displays.subprocess, "check_output")
    def test_single_output_waits_for_highrr_reload(self, ctl, sleep):
        layout = displays.Layout(self.base, Mock(), {"single": True})
        layout.env = dict(TUX_PRIVATE_BUS="1", XDG_SESSION_DESKTOP="Tuxintosh",
                          WAYLAND_DISPLAY="wayland-test", HYPRLAND_INSTANCE_SIGNATURE="private_1234")
        low = json.dumps([monitor("eDP-2", width=1920, height=1200, refreshRate=60.0,
                                  availableModes=["1920x1200@60.00Hz", "1920x1200@165.00Hz"])])
        high = json.dumps([monitor("eDP-2", width=1920, height=1200, refreshRate=165.0,
                                   availableModes=["1920x1200@60.00Hz", "1920x1200@165.00Hz"])])
        ctl.side_effect = [low, low, "ok", high, high]
        self.assertEqual(layout.launch_args(False),
                         ["--primary", "eDP-2", "--size", "1920x1200", "--rate", "158"])

    def test_user_install_recovery_update_and_remove(self):
        root, old, dest = self.build("Current build"), self.build("Older build"), self.base / "local"
        self.args.previous = old
        install.install_user(dest, root, self.args)
        with patch.object(login, "HERE", dest):
            self.assertEqual(login.packages(), (root / "scripts/tuxintosh-launch", old / "scripts/tuxintosh-launch"))
            layout = Mock()
            c = login.Controller({"TUX_DUAL_DISPLAY": "1"}, layout)
            for mode in ("restart", "safe", "previous"):
                c.mode = mode
                launcher, env, args = c.boot_target()
                self.assertNotIn("TUX_DUAL_DISPLAY", env)
                layout.launch_args.assert_called_with(mode == "restart")
                self.assertEqual(launcher.parents[1], old if mode == "previous" else root)
            (root / "build/metal/kernel/loginwindow-dual").unlink()
            c.mode = "restart"
            c.boot_target()
            layout.launch_args.assert_called_with(False)
            self.args.single = True
            install.install_user(dest, root, self.args)
            self.assertTrue(login.configuration()["single"])
        self.args.remove = True
        install.install_user(dest, root, self.args)
        self.assertFalse(dest.exists())
        self.assertTrue((root / "scripts/tuxintosh-launch").exists())

    def test_refuse_invalid_config_and_foreign_files(self):
        root, dest = self.build("build"), self.base / "local"
        for value in ("", "-1", "../out", "DP 1", "DP-1\n"):
            self.args.primary = value
            with self.assertRaises(ValueError):
                install.install_user(dest, root, self.args)
        dest.symlink_to(root, target_is_directory=True)
        self.args.remove = True
        with self.assertRaises(ValueError):
            install.install_user(dest, root, self.args)
        install.register(self.base, False)
        entry = self.base / "usr/share/wayland-sessions/tuxintosh.desktop"
        backup = entry.read_text()
        entry.write_text("some other desktop")
        for remove in (False, True):
            with self.assertRaises(ValueError):
                install.register(self.base, remove)
        self.assertEqual(entry.read_text(), "some other desktop")
        entry.write_text(backup)
        install.register(self.base, True)
        self.assertFalse(entry.exists())
        self.assertFalse((self.base / "usr/local/bin/tuxintosh-session").exists())

    def test_guard_health(self):
        tree = guard.Tree(self.base, 1)
        self.assertIn(str(self.base / "metal/kernel/ikernel-dual"), tree.kernels)
        h = guard.Health(0)
        live = {"qt", "launchd", "ws", "gpu"}
        self.assertIsNone(h.sample(0, live, ("S", 1)))
        self.assertEqual(h.sample(46, live, ("S", 1)), "freeze")
        self.assertIsNone(h.sample(47, live, ("S", 1)))
        self.assertIsNone(h.sample(48, live - {"gpu"}, ("S", 2)))
        self.assertEqual(h.sample(52, live - {"gpu"}, ("S", 3)), "graphics")
        self.assertIsNone(h.sample(53, live - {"launchd"}, ("S", 4)))
        self.assertEqual(h.sample(74, live - {"launchd"}, ("S", 5)), "lost")

    def test_pidfd_requires_owned_direct_child(self):
        with patch.object(guard.os, "pidfd_open", return_value=99), patch.object(guard.os, "close"), \
                patch.object(guard, "children", return_value=[12]), patch.object(guard, "exe", return_value="owned"), \
                patch.object(guard.signal, "pidfd_send_signal") as send:
            self.assertFalse(guard.direct_signal(13, signal.SIGKILL))
            self.assertFalse(guard.direct_signal(12, signal.SIGKILL, {"other"}))
            self.assertTrue(guard.direct_signal(12, signal.SIGKILL, {"owned"}))
            send.assert_called_once_with(99, signal.SIGKILL)

    @patch.object(login, "record")
    @patch.object(login, "packages", return_value=(None, None))
    def test_restart_policy_and_logout(self, packages, record):
        c = login.Controller({})
        c.status = Mock()
        c.show = Mock()
        c.running_since = None
        c.drain = Mock()
        for i in range(3):
            c.next = c.plan = None
            c.pipe = Mock()
            c.ended(0)
            if i < 2:
                self.assertEqual(c.plan, "restart")
        c.show.assert_called_once_with("crash-loop")
        self.assertIsNone(c.next)
        self.assertEqual(c.history.closed(120), 2)
        self.assertEqual(c.history.closed(3), 4)
        c.on_action("logout")
        self.assertTrue(c.done)

    @patch.object(login, "record")
    @patch.object(login, "packages", return_value=(None, None))
    def test_wayland_retry_only_after_early_display_error(self, packages, record):
        c = login.Controller({})
        c.pipe = Mock()
        for message, retry in ((b"boot-exit status=1 step=init seen=none hint=xcb", True),
                               (b"boot-exit status=1 step=scratch seen=qt hint=xcb", False),
                               (b"boot-exit status=1 step=init seen=none hint=storage", False)):
            c.retry_wayland = False
            c.pipe.recv.side_effect = [message, b""]
            c.drain()
            self.assertEqual(c.retry_wayland, retry)
        c.wayland_boot = True
        c.pipe.recv.side_effect = [b"boot-exit status=250 step=init seen=none hint=qpa", b""]
        c.drain()
        self.assertFalse(c.retry_wayland)

    @patch.object(login, "record")
    @patch.object(login, "packages", return_value=(None, None))
    def test_wayland_retry_preserves_one_shot_choice(self, packages, record):
        for mode in ("safe", "previous"):
            c = login.Controller({})
            c.status = Mock()
            c.mode, c.plan, c.running_since = mode, None, None
            c.pipe = Mock()
            c.pipe.recv.side_effect = [b"boot-exit status=1 step=init seen=none hint=xcb", b""]
            c.ended(0)
            self.assertEqual(c.plan, mode)

    @patch.object(login.sys, "argv", ["session.py", "login"])
    @patch.object(login, "os")
    def test_refuses_root_and_nested_login(self, system):
        system.getuid.return_value = 0
        self.assertEqual(login.main(), 77)
        system.getuid.return_value = system.geteuid.return_value = 1234
        for key in ("DISPLAY", "WAYLAND_DISPLAY", "WAYLAND_SOCKET", "HYPRLAND_INSTANCE_SIGNATURE"):
            system.getenv.side_effect = {key: "already set"}.get
            self.assertEqual(login.main(), 77)
        system.execve.assert_not_called()

    def test_vrr_global_and_headroom_pacing(self):
        # Fixed-refresh panels keep exact native rate; VRR panels enable global VRR
        # and stay cleanly inside the VRR ceiling with ~0.25 ms headroom.
        for hz, expected in ((60, 58), (120, 116), (144, 139), (165, 158), (180, 172), (240, 227), (300, 280)):
            self.assertEqual(displays.vrr_paced_rate(hz, True), expected)
            self.assertEqual(displays.vrr_paced_rate(hz, False), hz)
        vrr_screen = displays.screen(monitor("eDP-1", width=1920, height=1200, refreshRate=165.0, vrr=True))
        self.assertTrue(vrr_screen.vrr)
        self.assertEqual(displays.arguments([vrr_screen])[-1], "158")
        lua = displays.render([vrr_screen])
        self.assertIn("hl.config({misc={vrr=1}})", lua)
        self.assertIn('output="eDP-1", mode="preferred", position="0x0", scale=1, vrr=1', lua)
        with patch.dict("os.environ", TUX_VRR_PACING="0"):
            self.assertEqual(displays.arguments([vrr_screen])[-1], "165")

    def test_hardware_toggle_state_persistence_and_restore(self):
        import importlib.util
        spec = importlib.util.spec_from_file_location("device_state", ROOT / "session/device_state.py")
        ds = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(ds)
        state_file = self.base / "device-state.json"
        self.assertEqual(ds.load_state(state_file), {})
        calls = []

        def fake_run(argv, env=None, timeout=2.0):
            calls.append(argv)
            if argv[:2] == ["wpctl", "get-volume"]:
                return 0, "Volume: 0.70 [MUTED]\n"
            if "-j" in argv and "devices" in argv:
                return 0, json.dumps({"mice": [
                    {"name": "asue120a:00-04f3:319b-touchpad"},
                    {"name": "asue120a:00-04f3:319b-mouse"},
                    {"name": "usb-mouse"},
                ]})
            return 0, "ok"

        with patch.object(ds, "_run", side_effect=fake_run):
            self.assertTrue(ds.toggle_mic_mute(state_file, env={}))
            self.assertTrue(ds.toggle_speaker_mute(state_file, env={}))
            self.assertTrue(ds.toggle_touchpad(state_file, env={}))
            self.assertEqual(
                ds.load_state(state_file),
                {"mic_muted": True, "speaker_muted": True, "touchpad_disabled": True},
            )
            calls.clear()
            ds.restore_state(state_file, env={}, retries=1)
            self.assertIn(["wpctl", "set-mute", "@DEFAULT_AUDIO_SOURCE@", "1"], calls)
            self.assertIn(["wpctl", "set-mute", "@DEFAULT_AUDIO_SINK@", "1"], calls)
            self.assertIn(
                ["hyprctl", "eval", 'hl.device({name="asue120a:00-04f3:319b-touchpad", enabled=false})'],
                calls,
            )
            self.assertIn(
                ["hyprctl", "eval", 'hl.device({name="asue120a:00-04f3:319b-mouse", enabled=false})'],
                calls,
            )
        # Legacy Hyprland fallback when `eval` returns "unknown request".
        legacy_calls = []

        def legacy_run(argv, env=None, timeout=2.0):
            legacy_calls.append(argv)
            if "-j" in argv and "devices" in argv:
                return 0, json.dumps({"mice": [{"name": "elan-touchpad"}]})
            if "eval" in argv:
                return 0, "unknown request"
            return 0, "ok"

        with patch.object(ds, "_run", side_effect=legacy_run):
            self.assertTrue(ds.apply_touchpad_disabled(True, env={}))
            self.assertIn(["hyprctl", "keyword", "device[elan-touchpad]:enabled", "false"], legacy_calls)
        # Corrupt file must fail closed to empty state without crashing.
        state_file.write_text("{broken")
        self.assertEqual(ds.load_state(state_file), {})

    def test_normalize_priority_resets_degraded_nice(self):
        with patch.object(login.os, "getpriority", return_value=16), \
             patch.object(login.os, "setpriority") as setp:
            login.normalize_priority()
            setp.assert_called_once_with(login.os.PRIO_PROCESS, 0, 0)

    def test_recovery_choices(self):
        opt = Namespace(reason="blocked", alive=True, no_safe=False, no_previous=False)
        self.assertEqual(list(recovery.menu(opt)), ["restart", "logout"])
        opt.reason = "stuck"
        self.assertEqual(list(recovery.menu(opt)), ["wait", "force"])
        opt.reason = "session"
        self.assertEqual(list(recovery.menu(opt)), ["resume", "restart", "safe", "previous", "logout"])


if __name__ == "__main__":
    unittest.main()
