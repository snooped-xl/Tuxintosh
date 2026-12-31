# Tuxintosh Daily-Driver Edition (`zen4-daily-driver`)

This document summarizes the performance, graphics, hardware-control, and Linux-integration enhancements added on top of upstream [`snooped-xl/Tuxintosh`](https://github.com/snooped-xl/Tuxintosh) (`main`) to run macOS Tahoe smoothly as a daily-driver Linux desktop environment on high-refresh-rate laptops and desktops.

---

## Highlights

### 1. High-Refresh-Rate Display, VRR & Frame Pacing
- **Zero-copy triple-buffered `/dev/shm` panel link & OpenGL 4.4 persistent-coherent PBOs (`kernel/hostlink.cpp`, `shell/GpuPanel.*`):** Replaces socket copies with a 3-slot shared-memory framebuffer ring backed by `MADV_HUGEPAGE`, an AVX-512 single-pass dirty-rectangle scanner (`kernel/panel_damage.h`) for idle frames, triple-buffered permanently mapped OpenGL 4.4 `GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT` PBOs fenced with `glFenceSync` (zero per-frame `glBufferData`/`glMapBufferRange` churn during fullscreen transitions), and lossless coalescing of superseded queued frames.
- **Direct-to-SHM 3D fast path (`kernel/hostlink.cpp`):** Engages on the very first consecutive full-frame update (`fast_streak >= 1`, probing every 63 frames) to switch to single-pass scanout-to-SHM `memcpy` during fullscreen transitions, 3D games, and video (cutting per-frame copy time from ~1.36 ms to ~0.15 ms and saving ~27.6 MiB/frame of L3 bandwidth).
- **VRR & Direct Scanout (`session/desktop.lua`, `session/displays.py`):** Enables Hyprland `vrr=1` and `render.direct_scanout=1`, locks guest refresh 5 Hz below the panel ceiling on ≥120 Hz panels (e.g. `165 Hz → 160 Hz`, overridable via `TUX_VRR_HEADROOM`), and disables pointer acceleration (`accel_profile="flat"`).
- **End-to-end priority isolation & cgroupv2 protection (`session/session.py`, `scripts/tuxintosh-launch`, `kernel/proc.cpp`, `desktop/linux-apps`, `desktop/desktop.py`, `graphics/reims-vgpu/`):** Resets inherited low priorities from display-manager helpers (such as `plasmalogin-helper` under `ananicy-cpp`'s `Launcher` rule), preserves negative `nice` across `ask_wake_slice()` (`hints.rs` avoids `SCHED_FLAG_RESET_ON_FORK` when `sched_nice < 0`), clamps negative nice cleanly against `RLIMIT_NICE`, enforces per-binary guest scheduling inside `ikernel` (`kernel/proc.cpp`), and caps Linux client apps' `RLIMIT_NICE` to `20` (`nice >= 0`) with cgroupv2 `CPUWeight=60` & `IOWeight=60` so launching heavy Chromium/Electron apps (Antigravity, Brave, Pear Desktop, macOS Discord) can never self-boost to `nice -8` or preempt the display/GPU/audio stack:
  - **Tier 1 (`nice -11`):** `apfelkern-audio`
  - **Tier 2 (`nice -10`):** `gpu-host` hot paths (`m2v-submit`, `m2v-complete`, `rvg-int`, `rvg-ring`, `rvg-queue`, `rvg-lane`)
  - **Tier 3 (`nice -9`):** `apfelkern`, `WindowServer`, `hidd`, `coreaudiod`, `SurfaceHost`, `apfelkern-wayland`, `linux-portal-broker`
  - **Tier 4 (`nice -5`):** `launchd`, `Dock`, `SystemUIServer`, `ControlCenter`, `NotificationCenter`, `loginwindow`
  - **Tier 5 (`nice 0` + `RLIMIT_NICE=20` + `CPUWeight=80`/`IOWeight=80`):** macOS user apps & ExtensionKit UI panes (`System Settings`, `Discord`, `Roblox`, etc.) and Linux client apps (`Antigravity`, `Brave`, `Pear Desktop`, etc.)
  - **Tier 6 (`nice +4` to `+10`):** `linux-volume` (`+4`), battery/net/disk helpers (`+5`), macOS Spotlight indexers & background daemons (`+8`), `CompilePool` (12 parallel shader compiler threads) & `linux-search.py` indexer (`+10`)

### 2. Metal-to-Vulkan Graphics & 3D Gaming (Roblox / Heavy 3D Titles)
- **Pre-LLVM-3.8 AIR bitcode support (`graphics/metal2vulkan/crates/metal2vulkan-air/`):** Implemented `FUNC_ALLOCA` (19), `FUNC_STORE_OLD` (24), `FUNC_STOREATOMIC_OLD` (42), and `FUNC_GEP_OLD` (4), enabling full compilation of legacy Metal shader packs (verified 2,898 / 2,898 Roblox Metal shaders compiling to SPIR-V with zero errors).
- **16 GiB sparse GPU region & 4 GiB surface RAM (`graphics/linux-host/`, `kernel/gpu.cpp`):** Expanded the virtual GPU region (`REGION_SIZE` / `RGFX_SCANOUTS_OFFSET`) to a 16 GiB sparse `memfd` with `MADV_REMOVE` reclamation and raised default `--surface-ram` to `4096 MiB` so texture-heavy 3D worlds (such as Roblox *Driving Empire*) load cleanly without allocation OOMs.
- **Reduced loading & fullscreen transition stutters (`graphics/reims-vgpu/`, `graphics/metal2vulkan/`, `scripts/tuxintosh-launch`):**
  - Scaled `CompilePool` from 4 threads up to `3/4` of host CPU threads (capped at 12; 12 concurrent Metal/SPIR-V shader compilation threads on 16-thread Zen 4 while reserving 4 threads for WindowServer, submission, and audio).
  - Expanded surface-cache kept staging spares (`SPARE_BYTES`) from `32 MiB` (`2 × 16 MiB`) to `256 MiB` (`16 × 16 MiB`) and staging ring capacity from `64 MiB` (`4 × 16 MiB`) to `128 MiB` (`8 × 16 MiB`), plus raised pool idle-free thresholds (`IDLE_AGE_NANOS = 15 s`, `QUIET_NANOS = 20 s`, `IDLE_LONG_BYTES = 1024 MiB`) to eliminate repeat `vkAllocateMemory`/`vkFreeMemory` stalls (`slow-answer-over-make`) and `vkFreeMemory`-vs-`vkQueueSubmit` lock contention (`rt-submissions-during-frees`) during app launches, fullscreen transitions, and large 3D game asset loads.
  - Raised shader-lowering disk-cache write queue (`PENDING_BYTES`) from `8 MiB` to `32 MiB` and configured a 4 GiB persistent NVIDIA driver shader disk cache (`__GL_SHADER_DISK_CACHE_SIZE=4294967296`, `__GL_SHADER_DISK_CACHE_SKIP_CLEANUP=1`) so warm game launches skip driver shader recompilation.
- **Hybrid GPU & AMD RADV support (`scripts/tuxintosh-launch`, `desktop/portal/`):** Added automatic Vulkan ICD selection (NVIDIA / AMD RADV), AMD RADV `udmabuf` zero-copy portal surfaces, and laptop AC/battery auto-selection.
- **Hardware VideoToolbox / AppleGVA NVDEC & NVENC video acceleration (`kernel/gpu.h`, `kernel/gpu.cpp`, `kernel/iokit.cpp`, `scripts/tuxintosh-launch`):** Parses host `RgfxVideoCaps` in `ikernel`, publishes `IODVDBundleName`, `IOGVACodec`, `IOVARendererID`, `IOGVAHEVCDecode`/`IOGVAHEVCDecodeCapabilities`, `IOGVAH264EncodeCapabilities`, and the `IntelAccelerator` HEVC encode nub on `RgfxAccelerator`, and automatically provisions `/Library/GPUBundles/reims-graphics.bundle` (plus `AppleIntelSKLGraphicsVADriver.bundle`) and `gvaForceAMDKE = true` in `/Library/Preferences/{com.apple.AppleGVA,.GlobalPreferences}.plist`. Unlocks hardware H.264/HEVC video decoding on RTX 5050 NVDEC across macOS apps — fixing Discord animated Tenor/MP4 GIFs and embedded videos (`NotSupportedError` when Electron's macOS `libffmpeg.dylib` has no software H.264 decoder), Safari, and QuickTime.

### 3. Native macOS Menu Bar Controls & Hardware Telemetry
- **Native macOS Battery (`kernel/iokit.cpp`, `scripts/host-battery.py`, `scripts/tuxintosh-launch`):** Exposes `AppleSmartBattery` / `IOPMPowerSource` on macOS whenever a laptop system battery is present under `/sys/class/power_supply/BAT*` (ignoring wireless HID peripheral batteries), feeding real charge %, AC status, voltage, current, and capacity into macOS's native Battery icon, Control Center, and System Settings.
- **Always-on Menu Bar System Controls (`desktop/system_controls.py`, `desktop/tray.py`, `desktop/app-services.py`):** Renders native macOS `NSStatusItem` menus via `TuxBridge --menu`:
  - **Wi-Fi (`nmcli`):** Live network scanning, signal strength %, security lock badges, Wi-Fi radio toggle, disconnect, Ethernet status, and a dark GTK3 layer-shell password dialog rendered above fullscreen macOS for joining new secured networks.
  - **Brightness (`systemd-logind` + `hyprsunset` fallback):** Scroll wheel on the Sun icon (±5%) plus dropdown presets; automatically uses `hyprsunset` GPU hardware LUT dimming if only a firmware no-op backlight (`nvidia_wmi_ec_backlight`) or external display is present.
  - **Audio Output (`wpctl`):** Switch PipeWire audio sinks (e.g., speakers ↔ wireless headset), scroll wheel (±5%), middle-click mute, and host output volume presets.

### 4. Liquid Glass Hotkey HUD & Full Laptop Fn Key Support
- **Single-instance Liquid Glass HUD (`session/hud.py`):** Click-through Cairo + GTK3 layer-shell frosted obsidian glass capsule (`tuxintosh-hud.sock`) with specular top-edge refraction, smooth 60 FPS spring-interpolated progress bar, and animated vector icons (rotating sun rays, animated speaker waves, microphone, trackpad, keyboard light dome, performance tachometer, Aura prism, ROG emblem). Never stacks or doubles on rapid presses, and exits cleanly after 45 seconds idle.
- **Global Laptop & ASUS TUF/ROG Hotkeys (`session/desktop.lua`, `session/session.py`, `shell/PanelView.cpp`):**
  - **Volume + / − / Mute / Mic Mute** (`XF86AudioRaiseVolume`, `XF86AudioLowerVolume`, `XF86AudioMute`, `XF86AudioMicMute`) via PipeWire `wpctl`, plus USB HID Consumer Control (`0x0c`) forwarding for Play/Pause/Next/Prev in macOS apps.
  - **Display Brightness − / +** (`Fn+F7` / `Fn+F8`) via `systemd-logind` with automatic `hyprsunset` GPU LUT fallback.
  - **Touchpad Toggle** (`Fn+F10` — handles `XF86TouchpadToggle`, `CTRL+SUPER+XF86TouchpadToggle`, `CTRL+SUPER+F24`, and `code:538`, toggling both `-touchpad` and sibling `-mouse` I2C nodes).
  - **Keyboard Backlight (`Fn+F2`/`F3`), Aura RGB (`Fn+F4` / `XF86Launch4`), Performance Profile (`Fn+F5` / `XF86Fn_F5`), Display Switch (`Fn+F9`), and Armoury Crate / ROG key (`XF86Launch3`).**

### 5. Linux App Bridge, USB Volumes, DMG Opener & Reliability
- **Linux App Portal & Electron Fixes (`desktop/portal/`, `desktop/linux-apps`, `desktop/playback.py`, `audio/play.c`):**
  - Advertises **`wp_presentation` (`presentation-time` v2)** (`desktop/portal/wayland/presentation.h`) with monotonic `CLOCK_MONOTONIC` timestamps clamped strictly after `wl_surface.commit` (preventing negative Chromium Viz frame latency) and exact host refresh intervals (`6.06 ms` @ 165 Hz), unlocking full high-refresh-rate `requestAnimationFrame`, scrolling, and WebGL in all Chromium/Electron/Firefox/GTK4/Qt6 apps instead of Chromium's 60 Hz fallback.
  - **True async triple-buffered Metal presentation, opaque layer culling & fast-path frame loop (`desktop/portal/mac/SurfaceHost.m`, `desktop/portal/wayland/compositor.cpp`):**
    - Replaced synchronous `[cmd waitUntilCompleted]` with a 3-slot `source[3]`/`staging[3]` ring paced by `dispatch_semaphore_t(3)` and `addCompletedHandler:`, and skipped main-thread `dispatch_sync` on transient hover-tooltip teardown (`_popup`).
    - Set `metal.opaque = YES` for opaque Linux windows and `metal.framebufferOnly = YES` so macOS WindowServer culls occluded layers behind maximized Linux apps (cutting WindowServer overdraw and enabling hardware framebuffer compression).
    - Added a single-window DMA fast path with zero-allocation pure-C `seq` extraction (`fastSameMetaExtractSeq`) in `SurfaceHost.m` paired with JSON prefix/suffix template caching in `apfelkern-wayland` (`describe()`), plus a **direct hardware GPU blit path (`MTLBlitCommandEncoder copyFromTexture:toTexture:`)** for uncropped opaque/native DMA frames (bypassing the 3D Metal render pass and fragment shaders completely on every 160 Hz frame of Antigravity, Brave, Pear Desktop, and Kitty). Also throttled clipboard polling to 20 Hz, lowered idle fallback timer wakeups to 20 Hz, and deduplicated identical integer `mouseMoved:` coordinates.
    - Added O(N) FIFO parsing with same-window 1000 Hz pointer-motion coalescing and true adaptive foreground/background frame pacing in `apfelkern-wayland` (gates `early(w)` and `pump()` on active focus or pointer activity within 500 ms: full 160–165 Hz when active/hovered, ~40 Hz when unfocused & untouched in the background so background visualizers like Butterchurn never saturate `gpu-host` or `WindowServer` when launching Discord or switching apps).
  - **Zero-click audio (`desktop/playback.py`, `desktop/playback-pw.c`, `audio/play.c`):** Routes Linux app audio directly to the host PipeWire sink by default (`TUX_LINUX_AUDIO_DIRECT=1`, eliminating the triple-hop 16 KiB FIFO → emulated CoreAudio → PulseAudio loopback that caused audio clicks and Brave video clock freezes; opt back in with `TUX_LINUX_AUDIO_DIRECT=0`), upgrades macOS `apfelkern-audio` buffers to 80 ms target / 20 ms prebuffer / 15 ms minreq, and switches legacy `playback-pw` to `PW_STREAM_FLAG_RT_PROCESS` + 21.3 ms latency + 64 KiB FIFO.
  - **Automatic `VK_ERROR_DEVICE_LOST` recovery (`scripts/tuxintosh-launch`):** Watches `gpu.log` for unrecoverable Vulkan device loss (`rt-device-lost` / NVIDIA `Xid 109`) and cleanly tears down `apfelkern` after flushing fault diagnostics so display and keyboard/mouse capture release cleanly to the recovery screen instead of freezing the machine.
  - Auto-detects shell-wrapped Arch/AUR Electron & Chromium apps (e.g., Pear Desktop, Vesktop, Obsidian, Cursor) in `looks_chromium()`, enables GPU rasterization, zero-copy, accelerated 2D canvas, and `CanvasOopRasterization` while skipping incompatible Wayland+Vulkan probes (`--disable-features=Vulkan`), skips spawning redundant `xwayland-satellite` / `Xwayland` GPU contexts for native Wayland Chromium/Electron/kitty apps (`needs_xwayland()`, opt-in via `TUX_XWAYLAND_CHROMIUM=1`) while tightening portal readiness polling from `40 ms` to `5 ms`, and enables a 4 GiB persistent NVIDIA GL shader disk cache (`__GL_SHADER_DISK_CACHE=1`).
  - Advertises `wl_seat` v5 (fixes Chromium/Electron/Antigravity/Brave mouse-wheel scrolling) and `wl_data_device_manager` v3 (fixes Kitty 0.51+), seamless bidirectional clipboard, ghost-popup cleanup on close, MRU focus handoff on app exit, and re-acquiring input capture on mouse click in `PanelView`.
- **Removable USB Auto-Mount & Eject (`scripts/usb_volumes.py`, `scripts/disk-images.py`):** Automatically surfaces removable USB partitions cleanly on the macOS Desktop / Finder and supports DMG mounting without `MacOSX.sdk`.
- **Faster App Indexing & Spotlight (`desktop/index/`):** Memory-mapped SQLite, parallel desktop/icon extraction, and low-latency search queries.

---

## Optional Host Tips (CachyOS / Arch Linux)

- **Instant GPU LUT brightness (if `nvidia_wmi_ec_backlight` doesn't physically dim in dGPU-only mode):**
  ```bash
  sudo pacman -S --needed hyprsunset
  ```
- **Verify automated unit tests:**
  ```bash
  python3 -m unittest discover -s tests -v
  ```
- **Reinstall the standalone Hyprland login session after pulling updates:**
  ```bash
  ./scripts/install-session.py --single --primary eDP-2
  ```
