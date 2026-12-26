<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="logo-dark.png">
    <source media="(prefers-color-scheme: light)" srcset="logo-light.png">
    <img src="logo-light.png" alt="Tuxintosh logo" width="192">
  </picture>
</p>
<p align="center">
  <a href="docs/desktop-readiness.md"><strong>Percentage to being DE ready · 50%</strong></a><br>
  <img src="docs/images/desktop-readiness.svg" width="224" height="6" alt="8 of 16 desktop milestones demonstrated">
</p>

<h1 align="center">Tuxintosh</h1>
<p align="center"><strong>macOS Tahoe on Linux</strong></p>
<p align="center">
  <a href="#build-and-install">Build and install</a> ·
  <a href="docs/desktop-readiness.md">Desktop roadmap</a> ·
  <a href="desktop/README.md">Linux integration</a>
</p>

Tuxintosh runs macOS userspace through a compatibility kernel on Linux and translates Metal graphics to Vulkan. It builds on iKernel, iDroid and [Apfelkern](https://github.com/m1ga/apfelkern).

The goal is a full Linux desktop environment alongside GNOME and KDE. Today, Tuxintosh opens fullscreen inside your existing Linux session. You can use Mac and Linux applications side by side without switching desktops. Standalone login is planned for a later phase.

**Experimental · NVIDIA only for acceleration.** The development system uses x86-64 Linux, an RTX 2070 and Qt's XCB backend. AMD and Intel GPU support is planned. The [readiness score](docs/desktop-readiness.md) counts demonstrated desktop workflows. It does not predict app compatibility or time to completion.

## What's working

| Area | Current capability |
| --- | --- |
| [Linux windows](desktop/portal/) | Wayland and X11 apps appear in individual Mac windows. The bridge supports GPU buffer sharing, resizing, focus and relative mouse input. |
| [Spotlight](desktop/guest/) | Apple's search panel can launch Linux apps and find Mac and Linux files. A switch controls Linux file indexing. |
| [Finder](desktop/volume/) | Browse your Linux home, copy and rename files, duplicate items and use Trash and Undo. Finder Services include opening a directory in Kitty. |
| [Graphics](graphics/) | Metal-to-Vulkan translation, GPU compositing and a 72 Hz desktop target. Recent changes cover texture sampling, tessellation, resource lifetime and GPU memory reclamation. |

A Linux launch from Spotlight was verified with Sober alongside the native Mac Roblox client. This check covered the application windows and navigation. Gameplay, complete glass effects, iCloud sign-in and reliable calls or streaming remain unverified.

## Build and install

The base build includes the setup assistant. The optional Linux desktop components need an Intel-capable macOS SDK and can be built later. The complete clean-install process still needs independent verification. Back up an existing guest before updating.

### 1. Build the base desktop

Install CMake, Ninja, a C++20 compiler, Git, Python 3, Go 1.26, Clang and LLVM tools including `ld64.lld`, Rust 1.99.1 via rustup and the Android NDK. Install the development packages for Qt 6 Widgets, Network, OpenGL and OpenGLWidgets, XCB including XInput, Vulkan and PulseAudio. You'll also need `pkg-config`, X11 or XWayland, `xrandr` and NVIDIA's Vulkan driver.

```sh
git clone https://github.com/snooped-xl/Tuxintosh.git
cd Tuxintosh
export ANDROID_NDK=/absolute/path/to/android-ndk
./scripts/build-tuxintosh.sh
./scripts/install-desktop.py
```

Open **Tuxintosh** from the application menu. The assistant downloads the Intel macOS installer from Apple or accepts a local `InstallAssistant.pkg`. Use the default system location. Mobile or Apple Silicon builds are outside this workflow. Keep the checkout because the launcher runs from it.

### 2. Enable accelerated graphics and audio

Close Tuxintosh first. Run these commands from the repository root. The extraction script retrieves the pinned upstream graphics bundle and checks its hashes before installation.

```sh
root="$HOME/.local/share/Apfelkern/root"
python3 graphics/guest/extract_guest.py
build/host/fwprep metal -root "$root" -bundle graphics/guest/reims-graphics.bundle
build/host/fwprep audio -root "$root" -driver build/guest-audio-mac/ApfelkernAudio.driver
```

When upgrading a guest created by an older Tuxintosh build, also update the bundled login helper while the desktop is closed.

```sh
build/host/fwprep host-session -root "$root" -session build/guest-session/apfelkern-session
```

### 3. Add Linux apps, Finder and Spotlight

Read the [dependencies and file access notes](desktop/README.md) first. Keep the guest closed. The SDK must include Intel framework stubs. Apple software and SDKs are supplied separately and remain subject to Apple's license terms.

```sh
export MACSDK=/absolute/path/to/MacOSX.sdk
./scripts/build-desktop.sh
./desktop/guest/install.py --root "$HOME/.local/share/Apfelkern/root" \
    --driver "$PWD/build/metal/driver"
```

Reopen **Tuxintosh**. Try **Command–Space** to search or **Command–Shift–G** in Finder to visit `/Volumes/Linux/home`. Drag Linux from `/Volumes` to Finder Favorites to pin it. **F5** toggles the performance overlay. **F6** hands keyboard and mouse control to the guest and releases it again.

**File edits are live.** Guest applications can change files that the Linux projection exposes under your account. Start with `TUX_LINUX_FILES=0 ./scripts/tuxintosh-launch` to use Linux apps without mounting the Linux filesystem. Use `TUX_DESKTOP=0` to skip the host application bridge as well.

## Source guide

| Directory | Purpose |
| --- | --- |
| [kernel](kernel/) | Darwin system calls, memory, processes, IPC and filesystem compatibility |
| [graphics](graphics/) | Reims, Metal translation and the Vulkan host |
| [shell](shell/) and [link](link/) | Qt window, setup assistant, input and display protocol |
| [guest](guest/) and [audio](audio/) | Mac session, disk image helpers and Linux audio services |
| [desktop](desktop/) | Linux app discovery, windows, file actions and search |
| [scripts](scripts/) and [fwprep](tools/fwprep/) | Build, desktop entry, launcher and system preparation |

The [upstream license](LICENSE) and component-specific licenses apply. The repository excludes macOS, SDKs, personal files, local development tools and generated builds.
