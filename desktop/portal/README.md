# Linux application windows

Each application gets a private Wayland display. The compositor maps its top-level surfaces to independent AppKit windows, with separate routes for transient windows, popups, focus, resizing and fullscreen. The application still runs on Linux. The bridge requests native title bars where the client supports server-side decoration. Some applications draw controls inside their content.

## Build

Run `scripts/build-desktop.sh` to install the portal alongside the launcher. To rebuild just this component from the repository root, use the same `MACSDK` and `ANDROID_NDK` settings as the main build.

```sh
desktop/portal/build "$PWD/build/metal/bin/linux-portal"
desktop/portal/tests/wayland
```

The build needs a C++20 compiler, pkg-config, Wayland client and server headers, wayland-scanner, wayland-protocols with stable linux-dmabuf, xkbcommon, libdrm, Vulkan and Qt 6 Wayland Compositor. Install matching Qt Core, Gui and Wayland private headers as well. The AppKit host needs Clang, Python 3, a macOS SDK and ld64.lld. Set `LD64` to use a specific linker. The build checks the NDK first and otherwise uses the linker on PATH.

For X11 applications, install Xwayland 23.1 or newer, XCB and xcb-util-cursor development files. Building the helper also requires curl, tar, patch, sha256sum, Clang and Cargo. The build downloads the [xwayland-satellite 0.8.2 source](https://github.com/Supreeeme/xwayland-satellite/tree/v0.8.2), checks its SHA-256 digest and builds against its Cargo.lock. Set `SATELLITE_ARCHIVE` to supply a local copy of the same archive. The cache defaults to `build/portal` and can be moved with `PORTAL_BUILD_DIR`.

The [satellite patch](satellite-output-focus.patch) is under the upstream MPL 2.0 license. It allows the Qt compositor’s xdg_wm_base version 1 and permits keyboard focus when an older Wayland output lacks a name. It includes tests for unnamed outputs, focus before an output enter event and the xdg-output name fallback. Older shell versions have limited popup repositioning. The build installs the upstream license beside the executable.

## Rendering and input

* The broker and compositor select an NVIDIA render node through Vulkan. To request a particular node, set `APFELKERN_RENDER_NODE` to the corresponding DRM device path. The accelerated path requires a compatible NVIDIA driver.
* Eligible single-plane DMA-BUF frames stay alive until the receiver finishes a GPU transfer. AppKit presents the resulting Metal texture. Other supported layouts use GPU staging, with up to three frames per surface and 256 MiB total per broker. Shared-memory clients can supply pixels without DMA-BUF.
* Relative mouse input needs a focused window, a pointer lock or confinement request, and an F6 handoff. Losing focus or missing a heartbeat releases capture.
* Copy, Cut and Paste transfer one UTF-8 text selection per gesture, up to 4,084 bytes. Use Command-Shift-C and Command-Shift-V in terminals. Files, images and background clipboard synchronization are unsupported.

The offscreen Wayland check uses synthetic windows, shared memory, a simulated handoff and a private clipboard. It checks window relationships, server decorations, focus, input, cancellation, clipboard transfer, fullscreen and teardown. It does not exercise physical input, GPU presentation or the running macOS session.
