<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="logo-dark.png">
    <source media="(prefers-color-scheme: light)" srcset="logo-light.png">
    <img src="logo-light.png" alt="Tuxintosh logo" width="192">
  </picture>
</p>

<h1 align="center">Tuxintosh</h1>
<p align="center"><strong>macOS Tahoe on Linux</strong></p>

Tuxintosh is an experimental macOS compatibility desktop for Linux, building on iKernel, iDroid and [Apfelkern](https://github.com/m1ga/apfelkern). It runs macOS userspace through a compatibility kernel and translates Metal work to Vulkan. Application support, rendering and stability are incomplete.

The long-term goal is a full desktop environment, offering an alternative to GNOME or KDE where macOS and Linux applications can run side by side in one desktop. For now, the project runs inside the fullscreen Tuxintosh application. Linux application integration and a standalone desktop session are future work.

The current accelerated launcher targets x86-64 Linux with an NVIDIA GPU and NVIDIA's Vulkan driver. It was developed on an RTX 2070. AMD and Intel GPU support has not yet been established but is planned. The desktop uses X11 through Qt's XCB backend.

## Requirements

- An x86-64 Linux system with NVIDIA graphics, Vulkan drivers, and X11.
- CMake, Ninja, GCC or Clang, Qt 6 Widgets, Network, OpenGL and OpenGLWidgets development packages, XCB headers, Python 3, Go and Git.
- Android NDK with its CMake toolchain. Set `ANDROID_NDK` to its directory. Clang and `ld64.lld` are needed for the macOS guest helpers.
- Rust 1.99.1 with Cargo, LLVM tools and development dependencies required by the bundled Reims and metal2vulkan projects. The first Cargo build downloads dependencies.
- PulseAudio development headers, `pkg-config`, FUSE3 and `xrandr` for the corresponding desktop services.
- Enough free space for the build, the macOS installer and its extracted system. The setup assistant reports its estimate.

The setup assistant obtains an Intel macOS installer from Apple or accepts a local `InstallAssistant.pkg`. Apple macOS software is subject to its license terms. This repository does not include macOS.

## Build and install

These instructions have not yet been verified from a clean checkout. They describe the current source layout and may require adjustments for distribution-specific packages or toolchain versions.

```sh
git clone https://github.com/snooped-xl/Tuxintosh.git
cd Tuxintosh
export ANDROID_NDK=/path/to/android-ndk
./scripts/build-tuxintosh.sh
./scripts/install-desktop.py
```

Launch Tuxintosh from the application menu. The setup assistant guides the first installation. Use the default Apfelkern system location, since the current accelerated launcher expects `~/.local/share/Apfelkern/root`. The desktop opens fullscreen and closing its window requests guest shutdown.

The Metal guest driver is not bundled as a compiled macOS binary. After setup, close the desktop and retrieve the pinned upstream driver bundle, then install it into the prepared root.

```sh
python3 graphics/guest/extract_guest.py
build/host/fwprep metal -root "$HOME/.local/share/Apfelkern/root" -bundle graphics/guest/reims-graphics.bundle
```

Launch Tuxintosh again for the accelerated path. The extraction script downloads the pinned upstream artifact if it is absent locally and checks its hashes. The GPU host and translator sources are in `graphics/`. The launcher falls back to the original display path if the driver or NVIDIA Vulkan device is unavailable.

## Current limitations

This is development software, and a successful build or an app launch does not imply complete macOS compatibility. Some Metal features, visual effects, applications, recording and hardware integrations remain incomplete. Keep independent backups of important files. The build and first-run workflow above have not been tested as a clean release. The exact relationship between this source snapshot and the locally installed graphics binary is still being checked.

The upstream Apfelkern license is in `LICENSE`. The graphics components retain their own license files. Local development tools, traces, firmware, user data and build outputs are excluded from the repository.
