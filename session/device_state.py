# SPDX-License-Identifier: GPL-3.0-or-later
"""Persist and restore hardware hotkey toggle states (mic mute, touchpad) across restarts."""
import json
import math
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time

TOUCHPAD_HINTS = ("touchpad", "trackpad", "synaptics", "elan", "alps", "bcm5974", "asue", "asup", "ftcs", "gxtp")


def state_path():
    base = Path(os.environ.get("XDG_STATE_HOME") or Path.home() / ".local/state")
    if not base.is_absolute():
        base = Path.home() / ".local/state"
    return base / "tuxintosh-session" / "device-state.json"


def load_state(path=None):
    path = Path(path or state_path())
    try:
        raw = json.loads(path.read_text(encoding="utf-8"))
        if not isinstance(raw, dict):
            return {}
        out = {}
        for key in ("mic_muted", "speaker_muted", "touchpad_disabled"):
            if isinstance(raw.get(key), bool):
                out[key] = raw[key]
        vol = raw.get("speaker_volume")
        if type(vol) in (int, float) and math.isfinite(vol) and 0.0 <= float(vol) <= 1.0:
            out["speaker_volume"] = round(float(vol), 4)
        return out
    except (OSError, ValueError):
        return {}


def save_state(state, path=None):
    path = Path(path or state_path())
    clean = {}
    for key in ("mic_muted", "speaker_muted", "touchpad_disabled"):
        if isinstance(state.get(key), bool):
            clean[key] = state[key]
    vol = state.get("speaker_volume")
    if type(vol) in (int, float) and math.isfinite(vol) and 0.0 <= float(vol) <= 1.0:
        clean["speaker_volume"] = round(float(vol), 4)
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(prefix=".device-state-", dir=path.parent)
    tmp = Path(tmp)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            json.dump(clean, handle, indent=2, sort_keys=True)
            handle.write("\n")
            handle.flush()
            os.fchmod(handle.fileno(), 0o600)
        os.replace(tmp, path)
    finally:
        try:
            tmp.unlink()
        except FileNotFoundError:
            pass
    return clean


def _run(argv, env=None, timeout=2.0):
    try:
        res = subprocess.run(
            argv,
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=timeout,
            check=False,
        )
        return res.returncode, res.stdout or ""
    except (OSError, subprocess.SubprocessError):
        return -1, ""


def _hyprctl_prefix(env=None):
    source = os.environ if env is None else env
    sig = source.get("HYPRLAND_INSTANCE_SIGNATURE", "")
    if sig and "\0" not in sig:
        return ["hyprctl", "-i", sig]
    return ["hyprctl"]


def read_mic_muted(env=None):
    rc, out = _run(["wpctl", "get-volume", "@DEFAULT_AUDIO_SOURCE@"], env=env)
    if rc != 0 or not out.strip():
        return None
    return "[MUTED]" in out


def apply_mic_muted(muted, env=None):
    rc, _ = _run(["wpctl", "set-mute", "@DEFAULT_AUDIO_SOURCE@", "1" if muted else "0"], env=env)
    return rc == 0


def toggle_mic_mute(path=None, env=None):
    state = load_state(path)
    rc, _ = _run(["wpctl", "set-mute", "@DEFAULT_AUDIO_SOURCE@", "toggle"], env=env)
    muted = read_mic_muted(env=env) if rc == 0 else None
    if muted is None:
        muted = not state.get("mic_muted", False)
        apply_mic_muted(muted, env=env)
    state["mic_muted"] = bool(muted)
    save_state(state, path)
    return state["mic_muted"]


def read_speaker_muted(env=None):
    rc, out = _run(["wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@"], env=env)
    if rc != 0 or not out.strip():
        return None
    return "[MUTED]" in out


def apply_speaker_muted(muted, env=None):
    rc, _ = _run(["wpctl", "set-mute", "@DEFAULT_AUDIO_SINK@", "1" if muted else "0"], env=env)
    return rc == 0


def toggle_speaker_mute(path=None, env=None):
    state = load_state(path)
    rc, _ = _run(["wpctl", "set-mute", "@DEFAULT_AUDIO_SINK@", "toggle"], env=env)
    muted = read_speaker_muted(env=env) if rc == 0 else None
    if muted is None:
        muted = not state.get("speaker_muted", False)
        apply_speaker_muted(muted, env=env)
    state["speaker_muted"] = bool(muted)
    save_state(state, path)
    return state["speaker_muted"]


def adjust_volume(delta, env=None):
    step = f"{abs(int(delta))}%{'+' if delta >= 0 else '-'}"
    rc, _ = _run(["wpctl", "set-volume", "-l", "1.0", "@DEFAULT_AUDIO_SINK@", step], env=env)
    return rc == 0


def read_speaker_volume(env=None):
    rc, out = _run(["wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@"], env=env)
    if rc != 0 or not out.strip():
        return None
    match = re.search(r"Volume:\s*([0-9]+(?:\.[0-9]+)?)", out)
    if not match:
        return None
    return max(0.0, min(1.0, float(match.group(1))))


def apply_speaker_volume(volume, env=None):
    vol = max(0.0, min(1.0, float(volume)))
    rc, _ = _run(["wpctl", "set-volume", "-l", "1.0", "@DEFAULT_AUDIO_SINK@", f"{vol:.4f}"], env=env)
    return rc == 0


def save_speaker_volume(volume, muted=None, path=None):
    state = load_state(path)
    vol = max(0.0, min(1.0, float(volume)))
    state["speaker_volume"] = round(vol, 4)
    if muted is not None:
        state["speaker_muted"] = bool(muted)
    save_state(state, path)
    return state["speaker_volume"]


def adjust_brightness(delta, env=None):
    step = f"{abs(int(delta))}%{'+' if delta >= 0 else '-'}"
    rc, _ = _run(["brightnessctl", "set", step], env=env)
    return rc == 0


def discover_touchpads(env=None):
    rc, out = _run([*_hyprctl_prefix(env), "-j", "devices"], env=env)
    if rc != 0 or not out.strip():
        return []
    try:
        data = json.loads(out)
    except ValueError:
        return []
    all_mice = []
    names = []
    for dev in data.get("mice") or ():
        if not isinstance(dev, dict):
            continue
        name = dev.get("name")
        if not isinstance(name, str) or not name:
            continue
        all_mice.append(name)
        low = name.lower()
        if any(hint in low for hint in TOUCHPAD_HINTS):
            if name not in names:
                names.append(name)
    # Precision I2C touchpads (e.g. ASCP1200) also expose a paired '-mouse'
    # sibling node that stays active unless disabled alongside '-touchpad'.
    for pad in list(names):
        if pad.lower().endswith("-touchpad"):
            prefix = pad[:-len("-touchpad")]
            for candidate in all_mice:
                if candidate.lower() == (prefix + "-mouse").lower() and candidate not in names:
                    names.append(candidate)
    return names


def apply_touchpad_disabled(disabled, env=None):
    devices = discover_touchpads(env=env)
    if not devices:
        return False
    val = "false" if disabled else "true"
    prefix = _hyprctl_prefix(env)
    applied = False
    for name in devices:
        if any(ch in name for ch in ("\n", "\r", "\0")):
            continue
        # Hyprland >= 0.57 Lua config uses `hyprctl eval hl.device(...)`; fall back
        # to legacy `hyprctl keyword device[...]:enabled` on older Hyprland builds.
        lua = f"hl.device({{name={json.dumps(name)}, enabled={val}}})"
        rc, out = _run([*prefix, "eval", lua], env=env)
        if rc == 0 and out.strip() == "ok":
            applied = True
            continue
        rc, out = _run([*prefix, "keyword", f"device[{name}]:enabled", val], env=env)
        if rc == 0 and out.strip() == "ok":
            applied = True
    return applied


def set_touchpad_disabled(disabled, path=None, env=None):
    state = load_state(path)
    state["touchpad_disabled"] = bool(disabled)
    apply_touchpad_disabled(state["touchpad_disabled"], env=env)
    save_state(state, path)
    return state["touchpad_disabled"]


def toggle_touchpad(path=None, env=None):
    state = load_state(path)
    return set_touchpad_disabled(not state.get("touchpad_disabled", False), path=path, env=env)


def restore_state(path=None, env=None, retries=5, delay=0.5):
    """Restore persisted hardware toggle and volume states on session login/ready."""
    state = load_state(path)
    if not state:
        return state
    need_mic = "mic_muted" in state
    need_vol = "speaker_volume" in state
    need_spk = "speaker_muted" in state
    need_tp = "touchpad_disabled" in state
    for attempt in range(max(1, retries)):
        if need_mic and apply_mic_muted(state["mic_muted"], env=env):
            need_mic = False
        if need_vol and apply_speaker_volume(state["speaker_volume"], env=env):
            need_vol = False
        if need_spk and apply_speaker_muted(state["speaker_muted"], env=env):
            need_spk = False
        if need_tp and apply_touchpad_disabled(state["touchpad_disabled"], env=env):
            need_tp = False
        if not need_mic and not need_vol and not need_spk and not need_tp:
            break
        if attempt + 1 < retries:
            time.sleep(delay)
    return state
