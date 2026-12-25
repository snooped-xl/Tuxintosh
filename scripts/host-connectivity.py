#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Export current Linux connectivity to the session, without changing any radio.

The launcher supplies an existing runtime directory and the process whose lifetime
to follow. No guest installation, hardware control, discovery, or history. The
only data from D-Bus that leave this process are coarse status, Wi-Fi strength
and a count of connected Bluetooth devices. No services are started on demand.
"""
import argparse
import contextlib
import errno
import fcntl
import ipaddress
import os
from pathlib import Path
import re
import select
import socket
import struct
import sys
import time
import xml.etree.ElementTree as ET

try:
    from gi.repository import Gio, GLib
except ImportError:
    Gio = GLib = None  # Routing and DNS can still follow Linux without a D-Bus client.

NM = "org.freedesktop.NetworkManager"
NM_PATH = "/org/freedesktop/NetworkManager"
BLUEZ = "org.bluez"
FILENAME = "host-links"


class Bus:
    """D-Bus Properties.Get and Introspect only, with bounded waiting."""
    def __init__(self):
        self.bus = None
        if Gio:
            with contextlib.suppress(GLib.Error):
                self.bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)

    def call(self, service, path, interface, method, args):
        if not self.bus or time.monotonic() >= self.deadline:
            return None
        try:
            result = self.bus.call_sync(service, path, interface, method, args, None,
                                        Gio.DBusCallFlags.NO_AUTO_START, 300, None)
            return result.unpack()[0]
        except GLib.Error:
            return None  # D-Bus errors can contain identifying object paths.

    def get(self, service, path, interface, prop):
        args = GLib.Variant("(ss)", (interface, prop)) if GLib else None
        return self.call(service, path, "org.freedesktop.DBus.Properties", "Get", args)

    def children(self, path, pattern):
        # The documented ObjectManager.GetManagedObjects also returns names,
        # addresses and advertisements. Query only relevant booleans instead.
        xml = self.call(BLUEZ, path, "org.freedesktop.DBus.Introspectable", "Introspect", None)
        if not xml:
            return None
        try:
            return [path + "/" + n.get("name") for n in ET.fromstring(xml).findall("node")
                    if re.fullmatch(pattern, n.get("name", ""))]
        except ET.ParseError:
            return None


def wifi(bus):
    # NetworkManager's DeviceType 2 is Wi-Fi. Device.State 100 is activated.
    paths = bus.get(NM, NM_PATH, NM, "Devices")
    if paths is None:
        return "unknown", None
    devices = [p for p in paths if bus.get(NM, p, NM + ".Device", "DeviceType") == 2]
    if not devices:
        return "unavailable", None
    enabled = bus.get(NM, NM_PATH, NM, "WirelessEnabled")
    hardware = bus.get(NM, NM_PATH, NM, "WirelessHardwareEnabled")
    if enabled is False or hardware is False:
        return "off", None
    states = [bus.get(NM, p, NM + ".Device", "State") for p in devices]
    for p, state in zip(devices, states):
        if state == 100:
            mode = bus.get(NM, p, NM + ".Device.Wireless", "Mode")
            if mode == 3:  # NM_802_11_MODE_AP
                return "hotspot", None
            ap = bus.get(NM, p, NM + ".Device.Wireless", "ActiveAccessPoint")
            strength = bus.get(NM, ap, NM + ".AccessPoint", "Strength") if ap and ap != "/" else None
            return "connected", strength if isinstance(strength, int) and 0 <= strength <= 100 else None
    if any(s is not None and 40 <= s <= 90 for s in states):
        return "connecting", None
    if 30 in states:
        return "disconnected", None
    if states and all(s == 20 for s in states):
        return "unavailable", None
    return "unknown", None


def bluetooth(bus):
    adapters = bus.children("/org/bluez", r"hci[0-9]+")
    if adapters is None:
        return "unknown", None
    if not adapters:
        return "unavailable", None
    power = [bus.get(BLUEZ, p, BLUEZ + ".Adapter1", "Powered") for p in adapters]
    if not any(power):
        return ("unknown", None) if None in power else ("off", 0)
    if None in power:
        return "on", None
    count = 0
    for adapter, on in zip(adapters, power):
        if not on:
            continue
        devices = bus.children(adapter, r"dev_[0-9a-fA-F_]+")
        if devices is None or len(devices) > 256:
            return "on", None
        for path in devices:
            connected = bus.get(BLUEZ, path, BLUEZ + ".Device1", "Connected")
            if connected is None:
                return "on", None
            count += int(connected)
    return "on", count


def dns_servers(files=("/etc/resolv.conf",)):
    # Linux's active resolver configuration is authoritative. Only UDP to
    # 127.0.0.1 is virtualized in bsd_net.cpp:lo_route. A configured .53
    # stub can therefore apply VPN, split DNS and per-link routing itself.
    # Do not expose raw uplink servers as fallbacks to that stub.
    servers = []
    for file in files:
        try:
            with open(file, encoding="ascii", errors="replace") as f:
                for line in f:
                    fields = line.split()
                    if len(fields) < 2 or fields[0] != "nameserver":
                        continue
                    try:
                        addr = ipaddress.IPv4Address(fields[1])
                    except ValueError:
                        continue
                    if str(addr) == "127.0.0.53":
                        return [addr]
                    if (len(servers) < 4 and addr not in servers and not
                            (addr.is_loopback or addr.is_unspecified or addr.is_multicast)):
                        servers.append(addr)
        except OSError:
            pass
    return servers


def gateway(iface):
    choices = []
    with contextlib.suppress(OSError, ValueError):
        with open("/proc/net/route", encoding="ascii", errors="replace") as f:
            for line in f:
                row = line.split()
                if len(row) >= 8 and row[0] == iface and int(row[1], 16) == 0 and int(row[3], 16) & 3 == 3:
                    choices.append((int(row[6]), socket.inet_ntoa(struct.pack("=I", int(row[2], 16)))))
    return min(choices)[1] if choices else None


def network():
    # Match hostnet.cpp. Connecting a datagram socket asks Linux to select
    # a route. It sends no datagrams and makes no claim about internet access.
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        try:
            s.connect(("192.0.2.1", 53))
        except OSError as exc:
            if exc.errno in (errno.ENETUNREACH, errno.EHOSTUNREACH):
                return ["route none"]
            raise
        address = s.getsockname()[0]
        for _, iface in socket.if_nameindex():
            request = struct.pack("256s", os.fsencode(iface))
            try:
                # Linux SIOCGIFADDR and SIOCGIFNETMASK. The IPv4 address
                # follows ifr_name, sin_family and sin_port.
                if socket.inet_ntoa(fcntl.ioctl(s, 0x8915, request)[20:24]) != address:
                    continue
                mask = socket.inet_ntoa(fcntl.ioctl(s, 0x891b, request)[20:24])
            except OSError:
                continue
            net = Path("/sys/class/net") / iface
            route = "other"
            if (net / "wireless").exists() or (net / "phy80211").exists():
                route = "wifi"
            elif (net / "tun_flags").exists():
                route = "tunnel"
            elif (net / "device").exists() and (net / "type").read_text().strip() == "1":
                route = "ethernet"
            lines = [f"route {route}", f"address {address}", f"mask {mask}"]
            router = gateway(iface)
            if router:
                lines.append("router " + router)
            lines.extend(f"nameserver {ip}" for ip in dns_servers())
            return lines
    return ["route unknown"]  # No match during a handover. Leave configd alone.


def snapshot(bus):
    bus.deadline = time.monotonic() + 1.5
    wlan, strength = wifi(bus)
    bt, connected = bluetooth(bus)
    lines = [f"wifi {wlan}", f"bluetooth {bt}"]
    if strength is not None:
        lines.append(f"strength {strength}")
    if connected is not None:
        lines.append(f"connected {connected}")
    try:
        lines.extend(network())
    except OSError:
        lines.append("route unknown")
    return "\n".join(lines) + "\n"


def publish(directory, text):
    # Never follow links to a guest-provided file. No persistent history.
    temp = "." + FILENAME + "-" + os.urandom(8).hex()
    fd = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600, dir_fd=directory)
    try:
        with os.fdopen(fd, "w", encoding="ascii") as f:
            f.write(f"updated {int(time.time())}\n{text}")
            os.fchmod(f.fileno(), 0o644)
        os.replace(temp, FILENAME, src_dir_fd=directory, dst_dir_fd=directory)
    finally:
        with contextlib.suppress(FileNotFoundError):
            os.unlink(temp, dir_fd=directory)


def run(directory, pidfd):
    watcher = select.poll()
    watcher.register(pidfd, select.POLLIN)
    bus = Bus()
    last = None
    while not watcher.poll(0):
        text = snapshot(bus)
        if watcher.poll(0):
            break
        if text != last or time.monotonic() - last_write >= 8:
            publish(directory, text)
            last, last_write = text, time.monotonic()
        if watcher.poll(2500):
            break
        if not bus.bus or bus.bus.is_closed():
            bus = Bus()
    # Readers also reject old timestamps in case of SIGKILL or an unclean exit.
    with contextlib.suppress(FileNotFoundError):
        os.unlink(FILENAME, dir_fd=directory)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--state-dir", required=True)
    parser.add_argument("--watch-pid", required=True, type=int)
    args = parser.parse_args()
    pidfd = os.pidfd_open(args.watch_pid)
    folder = os.open(args.state_dir, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        run(folder, pidfd)
    finally:
        os.close(folder)
        os.close(pidfd)


if __name__ == "__main__":
    try:
        main()
    except OSError as exc:
        sys.exit(f"host-connectivity: {exc.strerror}")
