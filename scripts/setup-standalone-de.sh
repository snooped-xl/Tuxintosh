#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Guided setup helper to install Tuxintosh as a standalone Linux desktop session
# selectable from SDDM, GDM, LightDM, greetd, or any Wayland display manager.
set -euo pipefail

ROOT=$(cd -- "$(dirname -- "$0")/.." && pwd -P)
INSTALLER="$ROOT/scripts/install-session.py"

CHECK_ONLY=0
REMOVE=0
USER_ONLY=0
INSTALL_ARGS=()

usage() {
    cat <<'EOF'
Usage: ./scripts/setup-standalone-de.sh [OPTIONS]

Set up Tuxintosh as a standalone Wayland desktop environment selectable from
your Linux login manager (SDDM, GDM, LightDM, greetd, ly).

Options:
  --check              Inspect prerequisites, monitors, display manager, and
                       current installation status without changing anything.
  --single             Configure a single-display session (disable dual mode).
  --primary CONN       Set preferred primary connector (e.g. eDP-1, DP-2).
  --secondary CONN     Set preferred secondary connector (e.g. HDMI-A-1).
  --previous PATH      Register a second built Tuxintosh checkout for recovery.
  --user-only          Install only the per-user controller (~/.local/lib/tuxintosh-session)
                       without invoking sudo to register the system greeter entry.
  --remove             Remove the user controller (and greeter entry unless --user-only).
  -h, --help           Show this help message.

See docs/standalone-de.md for the full walkthrough.
EOF
}

while (( $# > 0 )); do
    case "$1" in
        --check) CHECK_ONLY=1 ;;
        --remove) REMOVE=1 ;;
        --user-only) USER_ONLY=1 ;;
        --single) INSTALL_ARGS+=("--single") ;;
        --primary|--secondary|--previous)
            if (( $# < 2 )); then
                echo "setup-standalone-de.sh: $1 requires an argument" >&2
                exit 2
            fi
            INSTALL_ARGS+=("$1" "$2")
            shift
            ;;
        -h|--help) usage; exit 0 ;;
        *)
            echo "setup-standalone-de.sh: unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
    shift
done

if (( EUID == 0 )); then
    echo "Run setup-standalone-de.sh as your normal login user, not as root." >&2
    echo "It will prompt for sudo only for the final system greeter registration step." >&2
    exit 1
fi

detect_distro_install_cmd() {
    if command -v pacman >/dev/null 2>&1; then
        echo "sudo pacman -S --needed hyprland gtk-layer-shell qt6-wayland python-gobject gtk3 xdg-desktop-portal xdg-desktop-portal-gtk xdg-desktop-portal-hyprland"
    elif command -v dnf >/dev/null 2>&1; then
        echo "sudo dnf install hyprland gtk-layer-shell qt6-qtwayland python3-gobject gtk3 xdg-desktop-portal xdg-desktop-portal-gtk xdg-desktop-portal-hyprland"
    elif command -v apt-get >/dev/null 2>&1; then
        echo "sudo apt install hyprland libgtk-layer-shell0 qt6-wayland python3-gi gir1.2-gtk-3.0 xdg-desktop-portal xdg-desktop-portal-gtk xdg-desktop-portal-hyprland"
    elif command -v zypper >/dev/null 2>&1; then
        echo "sudo zypper install hyprland libgtk-layer-shell0 qt6-wayland python3-gobject gtk3 xdg-desktop-portal xdg-desktop-portal-gtk xdg-desktop-portal-hyprland"
    else
        echo "Install Hyprland (start-hyprland + hyprctl), gtk-layer-shell, qt6-wayland, python3-gobject/GTK 3, and xdg-desktop-portal with its GTK and Hyprland backends using your package manager."
    fi
}

check_prereqs() {
    local missing=()
    command -v start-hyprland >/dev/null 2>&1 || missing+=("start-hyprland (hyprland)")
    command -v hyprctl >/dev/null 2>&1 || missing+=("hyprctl (hyprland)")
    command -v dbus-run-session >/dev/null 2>&1 || missing+=("dbus-run-session (dbus)")
    if ! /usr/bin/python3 -c "import gi; gi.require_version('Gtk', '3.0')" >/dev/null 2>&1; then
        missing+=("python3 GTK 3 bindings (python-gobject / gtk3)")
    fi
    if ! /usr/bin/python3 -c "import ctypes; ctypes.CDLL('libgtk-layer-shell.so.0')" >/dev/null 2>&1; then
        missing+=("gtk-layer-shell")
    fi
    for portal in xdg-desktop-portal xdg-desktop-portal-gtk xdg-desktop-portal-hyprland; do
        if [[ ! -x "/usr/libexec/$portal" && ! -x "/usr/lib/$portal" ]]; then
            missing+=("$portal")
        fi
    done

    if (( ${#missing[@]} > 0 )); then
        echo "[missing] Prerequisites not yet installed:"
        for item in "${missing[@]}"; do
            echo "  - $item"
        done
        echo
        echo "Install them first:"
        echo "  $(detect_distro_install_cmd)"
        return 1
    fi
    echo "[ok] Compositor and session runtime dependencies found"
    return 0
}

check_build() {
    local ok=1
    for rel in scripts/tuxintosh-launch build/runtime/kernel/ikernel build/metal/kernel/ikernel; do
        if [[ ! -x "$ROOT/$rel" ]]; then
            ok=0
        fi
    done
    if [[ ! -x "$ROOT/build/runtime/bin/tuxintosh" && ! -x "$ROOT/build/runtime/bin/apfelkern" ]]; then
        ok=0
    fi
    if (( ok == 0 )); then
        echo "[missing] Tuxintosh is not built in $ROOT yet."
        echo "Run: ./scripts/build-tuxintosh.sh"
        return 1
    fi
    echo "[ok] Built Tuxintosh checkout verified at $ROOT"
    return 0
}

show_environment() {
    echo "Connected displays:"
    /usr/bin/python3 - <<'PY'
import ctypes, glob, os

def drm_vrr(entry):
    vf = os.path.join(entry, "vrr_capable")
    if os.path.exists(vf):
        try:
            return open(vf).read().strip() == "1"
        except OSError:
            pass
    cid_path = os.path.join(entry, "connector_id")
    if not os.path.exists(cid_path):
        return None
    try:
        conn_id = int(open(cid_path).read().strip())
        card = os.path.basename(entry).split("-", 1)[0]
        libdrm = ctypes.CDLL("libdrm.so.2")
        class ObjProps(ctypes.Structure):
            _fields_ = [("count_props", ctypes.c_uint32),
                        ("props", ctypes.POINTER(ctypes.c_uint32)),
                        ("prop_values", ctypes.POINTER(ctypes.c_uint64))]
        class PropRes(ctypes.Structure):
            _fields_ = [("prop_id", ctypes.c_uint32), ("flags", ctypes.c_uint32),
                        ("name", ctypes.c_char * 32), ("count_values", ctypes.c_int),
                        ("values", ctypes.POINTER(ctypes.c_uint64)), ("count_enums", ctypes.c_int),
                        ("enums", ctypes.c_void_p), ("count_blobs", ctypes.c_int),
                        ("blob_ids", ctypes.POINTER(ctypes.c_uint32))]
        libdrm.drmModeObjectGetProperties.restype = ctypes.POINTER(ObjProps)
        libdrm.drmModeObjectGetProperties.argtypes = [ctypes.c_int, ctypes.c_uint32, ctypes.c_uint32]
        libdrm.drmModeGetProperty.restype = ctypes.POINTER(PropRes)
        libdrm.drmModeGetProperty.argtypes = [ctypes.c_int, ctypes.c_uint32]
        fd = os.open(f"/dev/dri/{card}", os.O_RDONLY)
        try:
            props = libdrm.drmModeObjectGetProperties(fd, conn_id, 0xc0c0c0c0)
            if not props:
                return None
            try:
                for i in range(props.contents.count_props):
                    p = libdrm.drmModeGetProperty(fd, props.contents.props[i])
                    if p:
                        try:
                            if p.contents.name == b"vrr_capable":
                                return bool(props.contents.prop_values[i])
                        finally:
                            libdrm.drmModeFreeProperty(p)
            finally:
                libdrm.drmModeFreeObjectProperties(props)
        finally:
            os.close(fd)
    except OSError:
        return None
    return None

found = 0
for entry in sorted(glob.glob("/sys/class/drm/card*-*")):
    st = os.path.join(entry, "status")
    try:
        if open(st).read().strip() != "connected":
            continue
    except OSError:
        continue
    base = os.path.basename(entry)
    conn = base.split("-", 1)[1] if "-" in base else base
    mode = "unknown"
    try:
        first = open(os.path.join(entry, "modes")).readline().strip()
        if first:
            mode = first
    except OSError:
        pass
    vrr = drm_vrr(entry)
    vrr_label = "VRR-capable" if vrr is True else ("fixed" if vrr is False else "VRR unknown")
    print(f"  - {conn} ({mode}, {vrr_label})")
    found += 1
if not found:
    print("  - (none detected via /sys/class/drm)")
PY

    local dm="none detected"
    if [[ -L /etc/systemd/system/display-manager.service ]]; then
        local target
        target=$(basename "$(readlink -f /etc/systemd/system/display-manager.service 2>/dev/null || true)")
        target="${target%.service}"
        [[ -n "$target" ]] && dm="$target"
    fi
    if [[ "$dm" == "none detected" ]] && command -v systemctl >/dev/null 2>&1; then
        for svc in sddm plasmalogin gdm gdm3 lightdm greetd ly; do
            if systemctl is-enabled --quiet "$svc" 2>/dev/null; then
                dm="$svc"
                break
            fi
        done
    fi
    echo "Display manager: $dm"
    if [[ -d "$HOME/.local/lib/tuxintosh-session" ]]; then
        echo "User session controller: installed (~/.local/lib/tuxintosh-session)"
    else
        echo "User session controller: not installed"
    fi
    if [[ -f /usr/share/wayland-sessions/tuxintosh.desktop ]]; then
        echo "Greeter entry: registered (/usr/share/wayland-sessions/tuxintosh.desktop)"
    else
        echo "Greeter entry: not registered"
    fi
}

if (( CHECK_ONLY )); then
    show_environment
    echo
    rc=0
    check_build || rc=1
    check_prereqs || rc=1
    exit "$rc"
fi

if (( REMOVE )); then
    echo "Removing per-user Tuxintosh session controller..."
    /usr/bin/python3 -IB "$INSTALLER" --remove
    if (( ! USER_ONLY )); then
        if [[ -f /usr/share/wayland-sessions/tuxintosh.desktop || -f /usr/local/bin/tuxintosh-session ]]; then
            echo "Removing shared Wayland login entry (requires sudo)..."
            sudo /usr/bin/python3 -IB "$INSTALLER" --register --remove
        fi
    fi
    echo "Done. Your macOS guest files, logs, and checkout were left intact."
    exit 0
fi

show_environment
echo
check_build
check_prereqs

echo
echo "Step 1/2: Installing per-user session controller (~/.local/lib/tuxintosh-session)..."
/usr/bin/python3 -IB "$INSTALLER" "${INSTALL_ARGS[@]}"

if (( ! USER_ONLY )); then
    echo
    echo "Step 2/2: Registering shared Wayland login entry (/usr/share/wayland-sessions/tuxintosh.desktop)..."
    sudo /usr/bin/python3 -IB "$INSTALLER" --register
fi

cat <<'EOF'

Tuxintosh standalone DE setup is complete.

Next steps:
  1. Save your work and log out of your current Linux desktop.
  2. At your login screen (SDDM, GDM, LightDM, greetd), select "Tuxintosh".
  3. Sign in normally.

Session shortcuts inside Tuxintosh DE:
  - Ctrl + Alt + Delete : Session menu (Log out cleanly to return to your greeter)
  - Ctrl + Alt + Escape : Recovery menu (Restart macOS, Safe mode, Previous version)
  - Ctrl + Alt + Home   : Reset monitor layout to single display
EOF
