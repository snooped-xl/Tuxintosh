# Running Tuxintosh as a Standalone Linux Desktop Environment

You can register Tuxintosh as a full Wayland desktop session selectable directly from your Linux login manager (**SDDM**, **GDM**, **LightDM**, **greetd**, or **ly**). Your existing Linux desktop environment (KDE Plasma, GNOME, Hyprland, etc.) stays untouched and selectable at every login.

> **Prerequisite:** Build Tuxintosh and complete first-run macOS setup in windowed/app mode first (see [README.md](../README.md#build-and-install)). Keep the built checkout directory in place.

---

## Quick Setup (Copy-Paste)

### 1. Install session runtime dependencies

Choose the command for your distribution:

**Arch Linux / CachyOS / EndeavourOS:**
```sh
sudo pacman -S --needed hyprland gtk-layer-shell qt6-wayland python-gobject gtk3
```

**Fedora:**
```sh
sudo dnf install hyprland gtk-layer-shell qt6-qtwayland python3-gobject gtk3
```

**Debian / Ubuntu:**
```sh
sudo apt install hyprland libgtk-layer-shell0 qt6-wayland python3-gi gir1.2-gtk-3.0
```

**openSUSE:**
```sh
sudo zypper install hyprland libgtk-layer-shell0 qt6-wayland python3-gobject gtk3
```

### 2. Run the guided installer

From your built Tuxintosh repository checkout:

```sh
./scripts/setup-standalone-de.sh
```

To inspect prerequisites, detected monitors, VRR capability, and current status without making any changes:

```sh
./scripts/setup-standalone-de.sh --check
```

Optional display overrides (pass to `setup-standalone-de.sh` or `install-session.py`):

```sh
# Force a single monitor (for example a laptop panel):
./scripts/setup-standalone-de.sh --single --primary eDP-1

# Pin explicit left and right monitors for dual display (requires ./scripts/build-dual.sh):
./scripts/setup-standalone-de.sh --primary DP-2 --secondary HDMI-A-1

# Keep a second built checkout available in the Ctrl+Alt+Escape recovery menu:
./scripts/setup-standalone-de.sh --previous /path/to/backup-tuxintosh
```

What the installer writes:
- **Per-user controller (`~/.local/lib/tuxintosh-session/`):** session supervisor, display/VRR controller, hardware toggle persistence, recovery UI, and `login.json` pointing to this checkout.
- **Shared login manager entry (via `sudo`):** `/usr/local/bin/tuxintosh-session` and `/usr/share/wayland-sessions/tuxintosh.desktop`. Nothing else in `/etc` or your existing desktop configs is modified.

---

## Selecting Tuxintosh at the Login Screen

1. Save open work and **log out** of your current Linux session.
2. Select **Tuxintosh** in your display manager's session picker:
   - **SDDM (KDE Plasma / CachyOS):** Click the **Desktop Session** dropdown (usually bottom-left or top-left) and pick **Tuxintosh**.
   - **GDM (GNOME):** Click your username, then click the **gear icon** in the bottom-right corner and select **Tuxintosh** before entering your password.
   - **LightDM:** Click the session icon near the top bar or password box and select **Tuxintosh**.
   - **greetd / tuigreet / regreet:** Choose **Tuxintosh** from `/usr/share/wayland-sessions`, or point `tuigreet --sessions /usr/share/wayland-sessions`.
3. Sign in. Tuxintosh starts an isolated Hyprland Wayland compositor, detects your monitor's native resolution, refresh rate (up to 300 Hz), and VRR capability, restores saved microphone-mute and touchpad states, and launches macOS fullscreen.

---

## Session Shortcuts & Recovery

| Shortcut | Action |
| --- | --- |
| **Ctrl + Alt + Delete** | Open the **Session menu** (**Log out** shuts down macOS cleanly and returns to the login screen) |
| **Ctrl + Alt + Escape** | Open the **Recovery menu** (Return to macOS, Restart macOS, Safe mode, Previous version) |
| **Ctrl + Alt + Home** | Reset display layout to automatic single-monitor mode |
| **Mic Mute / Touchpad keys** | Toggle microphone mute or touchpad; states are saved in `~/.local/state/tuxintosh-session/device-state.json` and restored across restarts |

---

## Updating After Rebuilding

If you pull updates and rebuild Tuxintosh in the same checkout, refresh your per-user session controller (no `sudo` needed when the shared greeter entry is already registered):

```sh
./scripts/setup-standalone-de.sh --user-only
```

---

## Troubleshooting

- **Session does not appear in the login manager:** Verify `/usr/share/wayland-sessions/tuxintosh.desktop` exists (`./scripts/setup-standalone-de.sh --check`) and confirm your display manager has Wayland sessions enabled.
- **Black screen or crash loop on login:** Press **Ctrl + Alt + Escape** and choose **Safe mode** (software rendering on one display) or **Log out**, then inspect `~/.local/state/tuxintosh-session/session.log` and `~/.local/state/tuxintosh-metal/gpu.log`.
- **High-refresh VRR tuning:** On VRR-capable displays, Tuxintosh automatically enables global VRR and paces frames slightly inside the VRR ceiling to avoid VSync backpressure while keeping fixed-refresh panels at their exact native rate. Set `TUX_VRR_PACING=0` in the environment to disable automatic VRR headroom capping.

---

## Uninstalling

Log out of Tuxintosh and sign back into your regular Linux desktop, then run:

```sh
./scripts/setup-standalone-de.sh --remove
```

This removes `~/.local/lib/tuxintosh-session` and the shared `/usr/share/wayland-sessions/tuxintosh.desktop` entry while keeping your macOS disk image, user files, logs, and source checkout intact.

For low-level architecture details, dual-display recovery behavior, and offline tests, see [docs/session.md](session.md).
