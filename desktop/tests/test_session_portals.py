# SPDX-License-Identifier: GPL-3.0-or-later
"""Synthetic bridge requests only. Never use the host display or service bus."""
from pathlib import Path
import io
import os
import runpy
import socket
import subprocess
import tempfile
import unittest
from unittest.mock import Mock, patch

desktop = Path(__file__).resolve().parents[1]
bridge = runpy.run_path(str(desktop / "linux-apps"))
portal = runpy.run_path(str(desktop / "session-portals.py"))["sole_login"].__globals__
address = portal["ADDRESS"]
gtk, capture, front = (portal[k] for k in ("GTK", "XDPH", "FRONT"))


class Login(unittest.TestCase):
    def test_scoped_manager_and_unrelated_logins(self):
        uid = os.getuid()
        props = f"Id=17\nUser={uid}\nType=wayland\nRemote=no\nClass=user\nActive=yes\nLeader=420\n"
        rows = f"17 {uid} user seat0\n"
        for leader, sessions, active, ok in ((True, rows, "yes", True), (False, rows, "yes", False),
                (True, rows + f"18 {uid} user seat1\n", "yes", False), (True, rows, "no", False)):
            ancestry = Mock(return_value=leader)
            with patch.dict(portal, ancestor=ancestry), patch.object(subprocess, "check_output",
                    side_effect=[props.replace("Active=yes", f"Active={active}"), sessions]) as check:
                self.assertEqual(portal["sole_login"]({"XDG_SESSION_ID": "17"}), ok)
                self.assertIn("17", check.call_args_list[0].args[0])
                self.assertNotIn("self", check.call_args_list[0].args[0])
                if active == "yes":
                    ancestry.assert_called_once_with(420)

    def test_existing_desktop_is_not_replaced(self):
        names = "org.freedesktop.DBus " + front
        env = dict(XDG_RUNTIME_DIR=f"/run/user/{os.getuid()}")
        with patch.dict(portal, sole_login=lambda _: True, owned_socket=lambda _: True,
                        private_dir=lambda _: True), patch.object(subprocess, "check_output", return_value=names):
            self.assertIsNone(portal["login_bus"](env))

    def test_no_login_environment_import(self):
        with patch.object(subprocess, "run") as run, self.assertRaises(ValueError):
            portal["activation"]({address: "unix:path=/run/user/1234/bus"})
        run.assert_not_called()


class Providers(unittest.TestCase):
    def setUp(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        for name in ("outside", "nested"):
            self.enterContext(socket.socket(socket.AF_UNIX)).bind(str(root / name))
        private = "unix:path=" + str(root / "private")
        self.login = "unix:path=" + str(root / "login")
        host = dict(XDG_RUNTIME_DIR=str(root), DISPLAY=":1", WAYLAND_DISPLAY="outside",
                    XDG_CONFIG_HOME="/example/profile", DBUS_SESSION_BUS_ADDRESS=private)
        nested = dict(host, DISPLAY=":19000", WAYLAND_DISPLAY=str(root / "nested"))
        self.svc = portal["SessionPortals"](host, nested, root)
        self.enterContext(patch.dict(portal, private_bus=lambda _: True,
                                     login_bus=lambda _: self.login, activation=Mock()))
        self.procs = {}
        self.race = False
        self.enterContext(patch.object(subprocess, "Popen", side_effect=self.spawn))
        self.addCleanup(self.svc.close)
        self.assertTrue(self.svc.start())
        self.assertEqual(portal["activation"].call_args.args[0][address], private)

    def spawn(self, args, env, **kwargs):
        if args[0].endswith("/dbus-send"):
            name = args[-1].split(":", 1)[1]
            owner = 999 if self.race else self.procs[name].pid
            return Mock(stdout=io.BytesIO(f"uint32 {owner}\n".encode()), poll=lambda: 0)
        if args[0] == "/usr/bin/python3" and len(args) > 2 and args[2].endswith("session-notifications.py"):
            name = portal["NOTIF"]
        else:
            name = next(k for k, v in portal["BINS"].items() if v == args[0])
        if env[address] == self.login:
            self.assertNotIn("--replace", args)
        child = Mock(pid=100+len(self.procs), env=env.copy(), poll=Mock(return_value=None))
        self.procs[name] = child
        return child

    def test_registration_before_clients_and_picker_isolation(self):
        self.assertNotIn(front, self.procs)
        for _ in range(3):
            self.svc.tick()
            self.assertFalse(self.svc.ready)
        self.assertIn(front, self.procs)
        self.svc.tick()
        self.assertTrue(self.svc.ready)
        for name in (gtk, front):
            env = self.procs[name].env
            self.assertEqual(env[address], self.login)
            self.assertEqual(env["DISPLAY"], ":19000")
            self.assertEqual(env["WAYLAND_DISPLAY"], self.svc.nested["WAYLAND_DISPLAY"])
            self.assertEqual(env["XDG_CONFIG_HOME"], "/example/profile")
        self.assertEqual(self.procs[capture].env["DISPLAY"], ":1")
        self.assertEqual(self.procs[capture].env["TUX_PICKER_DISPLAY"], ":19000")
        registry = Path(self.procs[front].env["XDG_DESKTOP_PORTAL_DIR"])
        config = (registry/"hyprland-portals.conf").read_text()
        self.assertIn("FileChooser=gtk", config)
        self.assertIn("OpenURI=gtk", config)
        self.assertFalse((registry/"other.portal").exists())
        # A failed chooser must not terminate a live screen share.
        backend = self.procs[capture]
        old = self.procs[gtk]
        old.poll.return_value = 1
        self.svc.tick()
        self.assertIsNot(old, self.procs[gtk])
        backend.terminate.assert_not_called()

    def test_foreign_owner_falls_back_without_taking_over(self):
        self.race = True
        self.svc.tick()
        self.svc.tick()
        self.assertFalse(self.svc.shared_login)
        self.assertFalse(self.svc.ready)
        self.assertEqual(self.svc.nested[address], self.svc.host[address])
        self.assertNotIn(front, self.procs)

    def test_missing_capture_backend_keeps_private_chooser(self):
        self.procs[capture].poll.return_value = 1
        for _ in range(3):
            self.svc.tick()
        self.assertFalse(self.svc.shared_login)
        self.procs[capture].poll.return_value = 1
        for _ in range(5):
            self.svc.tick()
        self.assertTrue(self.svc.ready)
        self.assertIn("XDG_DESKTOP_PORTAL_DIR", self.procs[front].env)
        self.assertEqual(self.procs[front].env[address], self.svc.host[address])

    def test_find_portal_bin_cross_distro_and_dbus_service(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        usr_lib = root / "lib"
        usr_lib.mkdir()
        gtk_bin = usr_lib / "xdg-desktop-portal-gtk"
        gtk_bin.write_text("#!/bin/sh\n")
        gtk_bin.chmod(0o755)
        self.assertEqual(
            portal["find_portal_bin"](gtk, "xdg-desktop-portal-gtk",
                                      dirs=(str(root / "libexec"), str(usr_lib)),
                                      services=root / "services"),
            str(gtk_bin),
        )
        custom_bin = root / "custom-portal"
        custom_bin.write_text("#!/bin/sh\n")
        custom_bin.chmod(0o755)
        services = root / "services"
        services.mkdir()
        (services / f"{front}.service").write_text(
            f"[D-BUS Service]\nName={front}\nExec={custom_bin} --verbose\n"
        )
        self.assertEqual(
            portal["find_portal_bin"](front, "xdg-desktop-portal",
                                      dirs=(str(root / "empty"),),
                                      services=services),
            str(custom_bin),
        )

    def test_missing_xdph_binary_still_starts_gtk_and_front(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        for name in ("outside", "nested"):
            self.enterContext(socket.socket(socket.AF_UNIX)).bind(str(root / name))
        private = "unix:path=" + str(root / "private")
        host = dict(XDG_RUNTIME_DIR=str(root), DISPLAY=":1", WAYLAND_DISPLAY="outside",
                    DBUS_SESSION_BUS_ADDRESS=private)
        nested = dict(host, DISPLAY=":19000", WAYLAND_DISPLAY=str(root / "nested"))
        svc = portal["SessionPortals"](host, nested, root)
        procs = {}
        def spawn_no_xdph(args, env, **kwargs):
            if args[0] == portal["BINS"][capture]:
                raise FileNotFoundError(args[0])
            if args[0] == "/usr/bin/python3" and len(args) > 2 and args[2].endswith("session-notifications.py"):
                name = portal["NOTIF"]
            elif args[0].endswith("/dbus-send"):
                name = args[-1].split(":", 1)[1]
                return Mock(stdout=io.BytesIO(f"uint32 {procs[name].pid}\n".encode()), poll=lambda: 0)
            else:
                name = next(k for k, v in portal["BINS"].items() if v == args[0])
            child = Mock(pid=200 + len(procs), env=env.copy(), poll=Mock(return_value=None))
            procs[name] = child
            return child
        with patch.dict(portal, private_bus=lambda _: True, login_bus=lambda _: None,
                        activation=Mock()), patch.object(subprocess, "Popen", side_effect=spawn_no_xdph):
            self.addCleanup(svc.close)
            self.assertTrue(svc.start())
            for _ in range(4):
                svc.tick()
            self.assertTrue(svc.ready)
            self.assertIn(gtk, procs)
            self.assertIn(front, procs)
            self.assertNotIn(capture, procs)


class Clients(unittest.TestCase):
    def test_confined_clients_and_env_prefix(self):
        for cmd, hint in ((["/snap/bin/example"], ""), (["snap", "run", "example"], ""),
                          (["/custom/launcher"], "/snap/bin/example")):
            argv = ["env", "GDK_BACKEND=wayland", "LANG=C", "DISPLAY=:1",
                    "DBUS_SESSION_BUS_ADDRESS=outside", *cmd, "DISPLAY=document"]
            env = dict(DISPLAY=":19333", WAYLAND_DISPLAY="/nested/tuxintosh-0",
                       DBUS_SESSION_BUS_ADDRESS="inside")
            snap = bridge["snap_launcher"](argv, hint)
            self.assertTrue(snap)
            result = bridge["route_command"](argv, env, True, snap)
            self.assertEqual(result, ["env", "LANG=C", *cmd, "DISPLAY=document"])
            self.assertNotIn("WAYLAND_DISPLAY", env)
            self.assertEqual(env["GDK_BACKEND"], "x11")
            self.assertEqual(env["DISPLAY"], ":19333")
            self.assertEqual(env[address], "inside")

    def test_no_external_fallback(self):
        env = dict(WAYLAND_DISPLAY="/nested/tuxintosh-0")
        for argv in (["/snap/bin/example"], ["env", "LANG=C", "flatpak", "run", "example"],
                     ["viewer", "/snap/bin/example"]):
            bridge["route_command"](argv, env, True, bridge["snap_launcher"](argv))
            self.assertEqual(env, {"WAYLAND_DISPLAY": "/nested/tuxintosh-0"})
        self.assertFalse(bridge["snap_launcher"](["viewer", "/snap/bin/example"]))

    def test_deferred_start_and_cancel(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        mgr = bridge["Manager"].__new__(bridge["Manager"])
        mgr.support, mgr.instances, mgr.by_id = root, {}, {"12": {"name": "Example"}}
        mgr._launch = Mock()
        (root/"12.start").write_text("100\n")
        mgr._handle_requests(defer_starts=True)
        self.assertTrue((root/"12.start").exists())
        (root/"12.stop").write_text("100\n")
        mgr._handle_requests(defer_starts=True)
        mgr._handle_requests()
        mgr._launch.assert_not_called()
        (root/"12.start").write_text("101\n")
        (root/"12.stop").write_text("100\n")
        mgr._handle_requests(defer_starts=True)
        mgr._handle_requests()
        mgr._launch.assert_called_once_with("12", mgr.by_id["12"], 101)


if __name__ == "__main__":
    unittest.main()
