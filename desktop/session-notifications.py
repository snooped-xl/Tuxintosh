#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Lightweight org.freedesktop.Notifications responder for Tuxintosh's private D-Bus.

Prevents D-Bus activation of desktop-foreign notification waiters (such as KDE's
plasma_waitforname) that hang Electron/Chromium apps for 25 seconds whenever an
application sends a desktop notification.
"""
import signal
import sys

import gi
gi.require_version("Gio", "2.0")
gi.require_version("GLib", "2.0")
from gi.repository import Gio, GLib

IFACE_XML = """
<node>
  <interface name="org.freedesktop.Notifications">
    <method name="GetCapabilities">
      <arg type="as" name="capabilities" direction="out"/>
    </method>
    <method name="Notify">
      <arg type="s" name="app_name" direction="in"/>
      <arg type="u" name="replaces_id" direction="in"/>
      <arg type="s" name="app_icon" direction="in"/>
      <arg type="s" name="summary" direction="in"/>
      <arg type="s" name="body" direction="in"/>
      <arg type="as" name="actions" direction="in"/>
      <arg type="a{sv}" name="hints" direction="in"/>
      <arg type="i" name="expire_timeout" direction="in"/>
      <arg type="u" name="id" direction="out"/>
    </method>
    <method name="CloseNotification">
      <arg type="u" name="id" direction="in"/>
    </method>
    <method name="GetServerInformation">
      <arg type="s" name="name" direction="out"/>
      <arg type="s" name="vendor" direction="out"/>
      <arg type="s" name="version" direction="out"/>
      <arg type="s" name="spec_version" direction="out"/>
    </method>
    <signal name="NotificationClosed">
      <arg type="u" name="id"/>
      <arg type="u" name="reason"/>
    </signal>
    <signal name="ActionInvoked">
      <arg type="u" name="id"/>
      <arg type="s" name="action_key"/>
    </signal>
  </interface>
</node>
"""


class NotificationService:
    def __init__(self):
        self.next_id = 1
        self.info = Gio.DBusNodeInfo.new_for_xml(IFACE_XML).interfaces[0]
        self.reg_id = 0

    def on_method_call(self, connection, sender, path, iface, method, params, invocation):
        if method == "GetCapabilities":
            invocation.return_value(GLib.Variant("(as)", (["body"],)))
        elif method == "GetServerInformation":
            invocation.return_value(
                GLib.Variant("(ssss)", ("Tuxintosh", "Apfelkern", "1.0", "1.2"))
            )
        elif method == "Notify":
            replaces = int(params.unpack()[1])
            if replaces > 0:
                nid = replaces
            else:
                nid = self.next_id
                self.next_id = (self.next_id % 0x7FFFFFFF) + 1
            invocation.return_value(GLib.Variant("(u)", (nid,)))
        elif method == "CloseNotification":
            nid = int(params.unpack()[0])
            invocation.return_value(None)
            connection.emit_signal(
                None,
                "/org/freedesktop/Notifications",
                "org.freedesktop.Notifications",
                "NotificationClosed",
                GLib.Variant("(uu)", (nid, 3)),
            )
        else:
            invocation.return_dbus_error(
                "org.freedesktop.DBus.Error.UnknownMethod", f"Unknown method {method}"
            )

    def on_bus_acquired(self, connection, _name):
        self.reg_id = connection.register_object(
            "/org/freedesktop/Notifications",
            self.info,
            self.on_method_call,
            None,
            None,
        )


def main():
    loop = GLib.MainLoop()
    service = NotificationService()

    def stop(*_args):
        loop.quit()

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)

    owner_id = Gio.bus_own_name(
        Gio.BusType.SESSION,
        "org.freedesktop.Notifications",
        Gio.BusNameOwnerFlags.NONE,
        service.on_bus_acquired,
        None,
        lambda _conn, _name: loop.quit(),
    )
    try:
        loop.run()
    finally:
        Gio.bus_unown_name(owner_id)
    return 0


if __name__ == "__main__":
    sys.exit(main())
