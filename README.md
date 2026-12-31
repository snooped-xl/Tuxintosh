<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="logo-dark.png">
    <source media="(prefers-color-scheme: light)" srcset="logo-light.png">
    <img src="logo-light.png" alt="Tuxintosh logo" width="192">
  </picture>
</p>
<p align="center">
  <a href="docs/desktop-readiness.md"><strong>Estimated DE readiness · 75%</strong></a><br>
  <img src="docs/images/desktop-readiness.svg" width="224" height="6" alt="Estimated desktop readiness of 75%">
</p>

<h1 align="center">Tuxintosh</h1>
<p align="center"><strong>macOS Tahoe on Linux</strong></p>
<p align="center">
  <a href="#build-and-install">Build and install</a> ·
  <a href="docs/standalone-de.md">Standalone DE setup</a> ·
  <a href="docs/session.md">Login session and monitors</a> ·
  <a href="docs/desktop-readiness.md">Desktop roadmap</a> ·
  <a href="desktop/README.md">Linux integration</a>
</p>

Tuxintosh is an experimental project to run the full x86-64 macOS Tahoe desktop natively on Linux and turn it into a Linux desktop environment. It runs macOS userspace through a compatibility kernel and translates Metal graphics to Vulkan. It builds on iKernel, iDroid and [Apfelkern](https://github.com/m1ga/apfelkern).

You can open Tuxintosh fullscreen from your application menu or choose **Tuxintosh** at the Linux login screen. Both modes use the same Mac installation. Follow the [standalone DE guide](docs/standalone-de.md) (or technical [login session notes](docs/session.md)) for one-command greeter registration, monitor detection, two-display support and recovery if the Mac desktop exits.

**Experimental · NVIDIA, AMD and Intel graphics.** The development system uses x86-64 Linux, an RTX 2070 and Qt's XCB backend. Mesa RADV and ANV support is experimental. Offscreen GPU and buffer-sharing tests passed on AMD integrated graphics and an Intel Arc A750. Full AMD and Intel desktop sessions still need verification.

The [readiness score](docs/desktop-readiness.md) estimates how usable Tuxintosh is as an everyday desktop across ten equally weighted areas. Working features earn partial credit while broader testing continues. The [verification checklist](docs/desktop-readiness.md#verification-checklist) tracks completed tests separately.

## What's new

- **[Graphics 18](docs/desktop-debugging.md#checking-the-display-transport).** The 72 Hz NVIDIA display now defaults to GLX under XWayland to prevent a black screen while keeping GPU acceleration. In a one-minute 1080p synthetic Vulkan test on an RTX 2070, a Linux app in a visible Mac window averaged 123.29 FPS, compared with 138.33 FPS directly in GNOME.
- **Linux games.** Camera locks hide the Mac pointer and confined menus move it again. Linux windows now wait for GPU completion off the Mac input thread. The launcher also requests [extra CPU time under contention and soft memory protection](desktop/README.md#memory-under-load) for the desktop.
- **Brave startup.** If Brave stays in the Dock without opening a window, try the [optional startup workaround](desktop/guest/README.md#brave-startup). It covers a stalled Apple token service on matching Intel Tahoe installations.
- **A separate login.** The session checks the display layout before each boot. It can use two equal-sized displays side by side. Safe mode starts with one display and software graphics. Use **Ctrl + Alt + Delete → Log out** to leave the session.
- **Desktop continuity.** The Mac guest keeps background services running under memory pressure and can register more audit sessions as apps come and go. Linux can still run out of memory. [Memory settings](desktop/README.md#memory-under-load) explain the new per-app limit.
- **Linux apps on the Mac desktop.** The bridge handles more window controls, tray menus, clipboard formats and audio routing. Tap Super for Mission Control or press Super + Space for Spotlight.
- **Community fixes.** [Laptop panels and DRM detection](https://github.com/snooped-xl/Tuxintosh/pull/1), [clean graphics builds](https://github.com/snooped-xl/Tuxintosh/pull/2), [Btrfs file mappings](https://github.com/snooped-xl/Tuxintosh/pull/3), [display sizing and wallpaper compatibility](https://github.com/snooped-xl/Tuxintosh/pull/4) and [Finder menu bar recovery](https://github.com/snooped-xl/Tuxintosh/pull/5) are included.

## What's working

| Area | Current capability |
| --- | --- |
| [Linux windows](desktop/portal/) | Wayland and X11 apps appear in individual Mac windows. The bridge supports GPU buffer sharing, resizing, focus, relative mouse input and scrolling on both axes, even with the pointer still. |
| [Spotlight](desktop/guest/) | Apple's search panel can launch Linux apps and find Mac and Linux files. A switch controls Linux file indexing. |
| [Finder](desktop/volume/) | Browse your Linux home, copy and rename files, duplicate items and use Trash and Undo. Finder Services include opening a directory in Kitty. |
| [Graphics](graphics/) | Metal-to-Vulkan translation and GPU compositing. The launcher prefers the fastest refresh rate at native resolution. Explicit display settings take priority. |
| [Mac OpenGL windows](kernel/gl_drawable.h) | Apple’s OpenGL renderer uses the Metal device on supported Intel guests. Equilotl drew its interface and responded to clicks in an offline test. A separate app verified drawing and resizing. |
| [Screen recording and sharing](desktop/guest/README.md#real-time-h264) | Apple’s screenshot toolbar saved a movie with moving video. Compatible apps share an H.264 startup fix. Remote playback depends on the app and network. |
| [Mouse capture](shell/RelativeInput.cpp) | Automatic capture follows Linux pointer speed and lets native Mac apps lock and recenter the cursor. The input queue retries missed notifications and combines motion during bursts. |
| [ZIP extraction](tests/intel_zip.sh) | The Mac extractor can restore file and folder timestamps without failing on unused bytes in Darwin's timestamp fields. The fix preserves existing permission checks. |
| [Mac app startup](tests/intel_low_pie.c) | The Intel loader can relocate apps built with a small page-zero region, including Go executables. Vencord Installer opened and responded to input in an offline test. |
| [Steam for macOS](tests/intel_tcp_owner.c) | The native Mac client updated and reached the sign-in screen on a fresh install and a relaunch. Signing in and running games through the Mac client remain untested. |
| [Apple Account](desktop/guest/README.md#apple-account-support) | The signed-out App Store loaded its live catalog. Local file notifications work for both Drive folders. Sign-in, remote sync and downloads still need testing. |

A Linux launch from Spotlight was verified with Sober alongside the native Mac Roblox client. This check covered the application windows and navigation. Gameplay, complete glass effects, iCloud sign-in and reliable calls or streaming remain unverified.

## Build and install

The base build includes the setup assistant. The optional Linux desktop components need an Intel-capable macOS SDK and can be built later. The complete clean-install process still needs independent verification. Back up an existing guest before updating.

### 1. Build the base desktop

Install CMake, Ninja, a C++20 compiler, Git, Python 3.9 or newer, Go 1.26, Clang and LLVM tools including `ld64.lld`, Rust 1.99.1 via rustup and the Android NDK. Install the development packages for Qt 6 Widgets, Network, OpenGL and OpenGLWidgets, XCB including XInput, Vulkan and PulseAudio. You'll also need `pkg-config`, X11 or XWayland, `xrandr` and a Vulkan driver: NVIDIA's driver, Mesa RADV for AMD or Mesa ANV for Intel. The launcher uses Linux process descriptors to supervise shutdown. The optional desktop integration needs Python 3.12 or newer.

```sh
git clone https://github.com/snooped-xl/Tuxintosh.git
cd Tuxintosh
export ANDROID_NDK=/absolute/path/to/android-ndk
# Optional, after installing the Linux integration dependencies from desktop/README.md
# export MACSDK=/absolute/path/to/MacOSX.sdk
./scripts/build-tuxintosh.sh
./scripts/install-desktop.py
```

Open **Tuxintosh** from the application menu. The assistant downloads the Intel macOS installer from Apple or accepts a local `InstallAssistant.pkg`. Use the default system location. Leave graphics and audio selected to install both before first boot. The assistant downloads the pinned graphics bundle when needed and verifies it before installation. With the optional desktop build, you can also select Linux integration. **This gives guest apps access to edit live Linux files.** Leave it unchecked to skip that access. Choosing Start now lets the launcher detect the new drivers before booting. New installations with these options selected can skip the corresponding manual installation commands below.

Mobile or Apple Silicon builds are outside this workflow. Keep the checkout because the launcher runs from it.

The app opens on the monitor under the pointer where possible. If it cannot read the active mode, it requests 1920×1080 at 72 Hz. Override the guest mode for a single launch with `./scripts/tuxintosh-launch --size 1920x1080 --rate 60`. These options leave physical display timings alone.

The launcher prefers the boot GPU among supported render nodes, breaking ties in favor of NVIDIA. Use `./scripts/tuxintosh-launch --gpu amd`, `--gpu intel` or `--gpu nvidia` to choose a driver. Use `TUXINTOSH_RENDER_NODE=/dev/dri/renderD128` to select a specific card after checking its node. The [Linux app bridge](desktop/portal/) needs read and write access to that node. On NVIDIA systems with only `/dev/nvidiactl`, Metal may still work without the bridge.

### 2. Add graphics and audio to an existing installation

Close Tuxintosh first. Run these commands from the repository root. The extraction script retrieves the pinned upstream graphics bundle and checks its hashes before installation.

```sh
data="${XDG_DATA_HOME:-$HOME/.local/share}"
root="$data/Tuxintosh/root"
if [ ! -d "$root" ] && [ -d "$data/Apfelkern/root" ]; then root="$data/Apfelkern/root"; fi
python3 graphics/guest/extract_guest.py
build/host/fwprep metal -root "$root" -bundle graphics/guest/reims-graphics.bundle
build/host/fwprep audio -root "$root" -driver build/guest-audio-mac/ApfelkernAudio.driver
```

After verifying the Intel driver, `fwprep metal` can create `/Library/Preferences/com.apple.AppleGVA.plist` in the guest with `gvaForceAMDKE` enabled. It leaves any existing file intact and warns if it cannot create the preference. Add `-skip-gva` to leave AppleGVA settings alone. To opt in later, rerun the same Metal command without that flag while the guest is shut down. See [Intel hardware video](desktop/guest/README.md#intel-hardware-video) for compatibility and checks.

When upgrading a guest created by an older Tuxintosh build, also update the bundled login helper while the desktop is closed.

```sh
build/host/fwprep host-session -root "$root" -session build/guest-session/tuxintosh-session
```

### Upgrading an existing installation

The window, setup assistant and session use the Tuxintosh name. The About pane identifies the machine as **Tuxintosh PC**. A custom computer name stays unchanged. A new installation uses `$XDG_DATA_HOME/Tuxintosh` or `~/.local/share/Tuxintosh`. Run the installation commands in one shell so the selected root stays the same.

If setup finds an earlier installation, it reuses the existing system and lock directory. Leave that directory in place. Setup imports saved display preferences when no new settings exist. The desktop installer checks the earlier disk image opener before replacing it. Existing Dock pins, audio device IDs and disk image metadata remain compatible. Original firmware paths, service identifiers and upstream attribution can still contain the earlier name.

Keep a copy of the prior build and back up the guest before upgrading. Never run two versions against the same guest at once.

To update only the DMG mounter (Tuxintosh Disk Image Opener, `apfelkern-disk` and the login helper that registers the `.dmg` viewer) in an existing macOS installation, close Tuxintosh first and run:

```sh
data="${XDG_DATA_HOME:-$HOME/.local/share}"
root="$data/Tuxintosh/root"
if [ ! -d "$root" ] && [ -d "$data/Apfelkern/root" ]; then root="$data/Apfelkern/root"; fi
./scripts/build-tuxintosh.sh
build/host/fwprep host-session -root "$root" \
    -session build/guest-session/tuxintosh-session
build/host/fwprep host-volumes -root "$root" \
    -cli guest/disk-opener/build/apfelkern-disk \
    -opener "guest/disk-opener/Tuxintosh Disk Image Opener.app/Contents/MacOS/TuxintoshDiskImageOpener" \
    -backup "$root.volumes-backup-$(date +%Y%m%d-%H%M%S)"
```

`host-volumes` keeps the previous helper binaries in the new backup directory. Reopen Tuxintosh; double-clicking a `.dmg` in Finder then uses the updated opener after the login helper registers it. The full desktop installer (`desktop/guest/install.py --root "$root" --driver "$PWD/build/metal/driver"`) also installs both helpers and the app bundle when `MACSDK` is set.

New Tahoe installs include Apple’s **Apps** icon in the default Dock when available. Upgrades preserve your layout. To add it yourself, press **Shift-Command-G** in Finder, enter `/System/Applications`, then drag **Apps** to the app side of the Dock. You can also [open the Apps view in Spotlight](https://support.apple.com/guide/mac-help/open-apps-in-spotlight-mh35840/mac) with **Command-Space**, then **Command-1**.

### 3. Add Linux apps, Finder and Spotlight

Read the [dependencies and file access notes](desktop/README.md) first. Keep the guest closed. The SDK must include Intel framework stubs. Apple software and SDKs are supplied separately and remain subject to Apple's license terms.

```sh
export MACSDK=/absolute/path/to/MacOSX.sdk
./scripts/build-desktop.sh
./desktop/guest/install.py --root "$root" \
    --driver "$PWD/build/metal/driver"
```

Reopen **Tuxintosh**. Try **Command–Space** to search or **Command–Shift–G** in Finder to visit `/Volumes/Linux/home`. Drag Linux from `/Volumes` to Finder Favorites to pin it. **F5** toggles the performance overlay. The focused desktop captures the keyboard and mouse automatically. Tap **F6** for the Mac key. Hold **F6 for ten seconds** to give Linux control. Tap **F6** in the window to capture again.

With the desktop components installed, use **Command–Shift–3** for a screenshot, **Command–Shift–4** to select an area or window and **Command–Shift–5** to open Apple's toolbar for screenshots and recording. Add **Control** to 3 or 4 to copy the image. Command is the Super key. If you released capture, tap **F6** to re-enable it first. The toolbar still asks you to choose what to record.

The clipboard setting shares text, HTML, RTF, images and local file selections between Linux and macOS while the desktop is running. See [clipboard support and limits](desktop/README.md#clipboard). Linux apps in Mac windows also support [focused shortcuts and right-click menus](desktop/portal/README.md#rendering-and-input).

**File edits are live.** Guest applications can change files that the Linux projection exposes under your account. Start with `TUX_LINUX_FILES=0 ./scripts/tuxintosh-launch` to use Linux apps without mounting the Linux filesystem. Use `TUX_DESKTOP=0` to skip the host application bridge as well.

### 4. Optional Apple Account services

After installing the desktop helpers, close the guest and run the following command to restore five Apple service registrations from the installed Intel firmware.

```sh
build/host/fwprep intel-cloud-jobs -root "$root" -apply
```

Keep the adjacent `root.icloud-backup` directory. To undo this step, close the guest and repeat the command with `-rollback` in place of `-apply`. The [desktop helper](desktop/guest/README.md#apple-account-support) registers five other services on demand, including two catalog services on the reviewed Intel Tahoe build. The launcher temporarily restores seven event subscriptions for matching firmware and reverses the changes after shutdown.

The kernel preserves file access lists on private Mac storage for iCloud Drive setup, building on [iDroid's file metadata work](https://github.com/tiann/iDroid/pull/5079). Full macOS access-list enforcement remains incomplete. Tests covered a signed-out account, local file coordination and temporary Keychain items. **Apple Account sign-in and iCloud sync remain unverified.**

### 5. Optional login session with monitor detection

First finish steps 1 and 2, verify that the Mac starts as an app and close it. Follow step 3 if you want Linux apps and files. Apple Account services are optional. Read the [session requirements and recovery instructions](docs/session.md) before registering the login. The session requires a Lua-capable Hyprland and a display manager that reads Wayland session entries.

```sh
# Add the second display to an existing build. Skip for one monitor.
./scripts/build-dual.sh
# Install for your account, then register the login option once.
./scripts/install-session.py
sudo /usr/bin/python3 -IB scripts/install-session.py --register
```

Sign out when ready and select **Tuxintosh** at the login screen. The controller checks the monitors on every Mac boot. Two compatible displays use the same guest resolution with the primary on the left. For other layouts the guest uses one display. See [monitor selection](docs/session.md#monitor-selection) to choose the order or force one screen.

**Upgrading an existing login** requires rebuilding the checkout, repeating the guest update steps above and rerunning the per-user installer with your preferred monitor options. Leave the Tuxintosh session before upgrading. Keep the previous checkout if you want a recovery build.

## Source guide

| Directory | Purpose |
| --- | --- |
| [kernel](kernel/) | Darwin system calls, memory, processes, IPC and filesystem compatibility |
| [graphics](graphics/) | Reims, Metal translation and the Vulkan host |
| [shell](shell/) and [link](link/) | Qt window, setup assistant, input and display protocol |
| [guest](guest/) and [audio](audio/) | Mac session, disk image helpers and Linux audio services |
| [desktop](desktop/) | Linux app discovery, windows, file actions and search |
| [session](session/) | Wayland login, display selection, supervision and recovery menu |
| [scripts](scripts/) and [fwprep](tools/fwprep/) | Build, desktop entry, launcher and system preparation |

The [upstream license](LICENSE) and component-specific licenses apply. The repository excludes macOS, SDKs, personal files, local development tools and generated builds.

## Contributors

This fork builds directly on upstream [snooped-xl/Tuxintosh](https://github.com/snooped-xl/Tuxintosh) and integrates community pull requests with full commit authorship preserved:

- **[@snooped-xl](https://github.com/snooped-xl)** — Upstream Tuxintosh creator and maintainer
- **[@Online5277](https://github.com/Online5277)** — IOSurface lifetime & GPU socket leak fixes (PR #17), high-refresh NVIDIA pointer latency reduction (PR #18), and merged upstream PRs #8–#12
- **[@4rhzn](https://github.com/4rhzn)** — Intel ANV GPU support, discrete VRAM inventory, and portal GPU broker support (PR #19)
- **[@Develiper722](https://github.com/Develiper722)** — AMD RADV support and Tahoe widget previews (merged upstream PRs #6–#7)
- **[@zeropaulsy](https://github.com/zeropaulsy)** — `wayland-protocols` 1.47 portal build fix (merged upstream PR #13)
- **[@SilverJagHQ](https://github.com/SilverJagHQ)** — Wayland v3 DND/clipboard/window-state fixes, generalized high-refresh GPU transport, global VRR pacing & hotkey persistence, DMG no-SDK opener, standalone DE installer & tutorial (PRs #1–#5, #20–#24)
