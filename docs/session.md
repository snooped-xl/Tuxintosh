# Tuxintosh at the Linux login screen

The optional Wayland session starts a dedicated Hyprland compositor and runs Tuxintosh fullscreen. Closing macOS in this session reopens it. **Press Ctrl + Alt + Delete and choose Log out to return to the greeter.** You can still select your usual desktop there. The application menu shortcut keeps its ordinary close behavior.

This is experimental. Tests cover simulated monitor reports, installation into temporary directories and recovery decisions. Login on a physical seat, input capture and recovery on real hardware still need verification. Keep a working desktop available and back up the Mac volume before changing builds.

## Install

For a guided, one-command setup with prerequisite checks and display manager instructions (SDDM, GDM, LightDM, greetd), see [docs/standalone-de.md](standalone-de.md) or run `./scripts/setup-standalone-de.sh`.

Manual steps:

1. Follow [Build and install](../README.md#build-and-install). Finish setup and verify the Mac opens as an app, then close it. Keep the built checkout in place.
2. Use a display manager that reads `/usr/share/wayland-sessions`. Install a Lua-capable Hyprland providing `/usr/bin/start-hyprland` and `/usr/bin/hyprctl`, XWayland, libX11, the Qt Wayland plugin, `dbus-run-session`, and Python 3 with PyGObject and GTK 3. Install GTK Layer Shell for the recovery overlay and startup status. The controller calls `/usr/bin/python3`.
3. For two monitors, also run `./scripts/build-dual.sh` after the base build. A fresh build with `./scripts/build-tuxintosh.sh --dual` includes this step.
4. From the checkout, install the controller for your own account. Then register the shared login entry once as administrator.

```sh
./scripts/install-session.py
sudo /usr/bin/python3 -IB scripts/install-session.py --register
```

The first command copies the controller, recovery UI, logo and configuration into `~/.local/lib/tuxintosh-session`. It records the checkout path. Run it again from the intended build after moving or updating it, while signed in to your regular Linux desktop.

The administrator step adds only `/usr/local/bin/tuxintosh-session` and `/usr/share/wayland-sessions/tuxintosh.desktop`. It refuses conflicting files. The entry can appear for all accounts. Each account needs its own user installation. The wrapper refuses root and an existing graphical session. Installation leaves other login entries, defaults and autostart settings alone.

When ready, save work, sign out, choose **Tuxintosh** at the greeter and sign in. The compositor uses temporary configuration and state directories, a private D-Bus session and a private control socket. Only its own instance receives display commands. Guest applications still run with your account's file access. Review the [Linux integration notes](../desktop/README.md) before enabling those components.

## Keeping the login helper with a build

If two builds share an existing guest, each can load its own Finder and menu bar helper without changing the guest installation. After building, copy the single-display helper next to both kernels in that checkout.

```sh
install -m755 build/guest-session/tuxintosh-session build/metal/kernel/loginwindow-single
install -m755 build/guest-session/tuxintosh-session build/runtime/kernel/loginwindow-single
```

Repeat after rebuilding the helper. Remove those two copies to use the installed guest helper again. The dual-display build already includes its own `loginwindow-dual`. Helper selection applies only to the Tuxintosh login executable.

## Mouse preferences

At login the private compositor imports compatible per-device speed, acceleration profile, natural scrolling and handedness settings from Plasma’s `kcminputrc`. It keeps compositor defaults for missing settings or unrecognized device names. Other desktops’ settings are not imported.

## Monitor selection

Each time the login controller starts macOS, it reads active outputs from its own compositor. It allows about a second for a second display to appear and chooses the leftmost compatible output first. With exactly two unmirrored, unrotated displays at scale 1 and equal pixel dimensions, it arranges them side by side. It waits for two matching reports of their positions, sizes and refresh rates before enabling both guest displays. The private compositor starts at the preferred resolution and requests the highest advertised refresh rate at that size on each connector. If the pair fails to settle, it retries the preferred timings before falling back to one display. For one screen, the controller also checks the size and refresh rate twice after the mode change. If a second screen appears during this check, it stays out of the current Mac boot. The next boot checks both screens again.

The guest uses the detected size from 320 through 4095 pixels on each axis. The virtual refresh rate rounds to whole hertz and uses the lower rate for a pair. The guest supports up to 300 Hz. Clocks above the base EDID limit use a DisplayID extension, including 2560×1440 at 180 Hz. The panel timing describes the requested refresh rate. Rendering performance depends on workload and hardware. With missing or incompatible reports, extra outputs, a missing dual build or failed alignment, the controller requests one guest display. If no supported mode is available it requests 1920×1080 at 60 Hz.

Automatic detection needs no connector names. To change the order, first list the connected ports from your regular Linux desktop. This reads the connector status without changing any settings.

```sh
for status in /sys/class/drm/card*-*/status; do
    [ -r "$status" ] && [ "$(cat "$status")" = connected ] || continue
    port=$(basename "$(dirname "$status")")
    printf '%s\n' "${port#*-}"
done
```

Use the connector spelling reported by Hyprland if it differs from the kernel list. For example, the same HDMI port might appear as `HDMI-1` under X11 and `HDMI-A-1` in the session. The controller uses the Hyprland name. To check the current configuration from a Linux terminal inside Tuxintosh, run `hyprctl monitors` on the session compositor.

To override the order, rerun the user installer with the connector names. The following examples are alternatives. Each invocation replaces the account's session options. Combine `--previous` with the monitor options to keep both.

```sh
./scripts/install-session.py --primary DP-2 --secondary HDMI-A-1
./scripts/install-session.py --single --primary eDP-1
./scripts/install-session.py --previous /path/to/another/built/checkout
```

A missing connector or failed alignment limits only that startup to one display. The next normal startup through the controller tries again. **Ctrl + Alt + Home** restores the compositor's automatic layout and keeps subsequent guest starts on one display until you log out. The installer's `--single` option persists across logins. Changing cables never triggers a restart.

When the right monitor reconnects during a dual-display XWayland login, the shell checks whether both fullscreen windows have landed on the left. If the left monitor stayed connected and both original sizes, positions, scale factors and refresh rates return, the shell can move the second window back. This leaves both guest displays active throughout, so the mouse and windows can still cross onto the disconnected display. A replacement primary, a new layout, an extra monitor or a native Wayland login requires a fresh check. If the windows do not return to the right displays, use **Ctrl + Alt + Escape** and choose **Restart macOS**.

## Display responsiveness under load

The Mac refresh clock keeps running while the GPU finishes a frame. Each display has its own readback worker and connection slots. If one screen is waiting, the other can still draw, and the input control channel can still answer. Updates that arrive during a read are combined for the next refresh. The panel can retry a missed read up to three times even when the picture has stopped changing.

The two screens still share a physical GPU and the connection to the display window. A game can slow both down if it exhausts those resources. See [desktop resource settings](../desktop/README.md#memory-under-load) for CPU and memory behavior.

Run `tests/check-dual.sh` from the source tree to simulate a stalled display and check refresh callbacks, independent screen updates and recovery on private sockets. This test uses no graphical session.

## Recovery

- **Ctrl + Alt + Escape** opens recovery. Choose **Return to macOS** or press Escape to resume a running guest. **Safe mode** tries software graphics on one display for one boot. **Previous version** is available with a second built checkout configured through `--previous`. It must have a compatible launcher. Both choices use the same Mac files and settings.
- **Ctrl + Alt + Delete** opens the session menu. Choose **Log out** for a normal shutdown without a restart. After 125 seconds of shutdown, you can keep waiting or confirm a forced stop. **Force stop can lose unsaved work and damage files.** The guard targets its own launcher and verified children.
- An early exit triggers retries after two and four seconds. The third short run opens recovery. Two minutes of uptime reset the counter. The guard requests shutdown if graphics or guest processes disappear. Suspected stalls prompt you before restarting. The controller checks its XWayland connection before each boot and can retry through native Wayland.
- A separate running Mac can block startup. Close it before retrying. If the compositor itself fails, select a working desktop at the greeter. Check `~/.local/state/tuxintosh-session/session.log` for recent startup and recovery events.

## Remove

Leave Tuxintosh first. In your usual Linux desktop, remove your account's controller with the first command. Use the second command only when all accounts have finished using the shared entry. Use the same checkout version that registered it. Modified shared files are left in place.

```sh
./scripts/install-session.py --remove
sudo /usr/bin/python3 -IB scripts/install-session.py --register --remove
```

Removal keeps the guest, event logs, checkout and normal desktop shortcut.

## Offline checks

Run these checks from the checkout with Python 3 and a C/C++20 toolchain. They use synthetic outputs and disposable files. They need no display, login manager, real guest or administrator privileges.

```sh
python3 -IB tests/test_session_login.py
python3 -IB tests/test_session_launcher.py
python3 -IB tests/test_monitor_detection.py
python3 -IB tests/test_display_mode.py
./tests/check-dual.sh
```
