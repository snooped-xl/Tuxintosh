# Linux desktop integration

Tuxintosh runs in the current Linux session. Linux applications keep their own executables, settings and data. The bridge gives them windows inside the Mac desktop. No video stream or second login is involved.

## Build requirements

Start with the [base build](../README.md#build-and-install). The desktop pass is optional. Run `./scripts/build-desktop.sh` from the project root after setting `MACSDK` and `ANDROID_NDK`.

| Component | Additional requirements |
| --- | --- |
| [Application windows](portal/) | Qt 6 Wayland Compositor and matching private Qt headers, Wayland client and server development files, wayland-scanner, wayland-protocols, xkbcommon, libdrm, XWayland 23.1 or later, XCB and xcb-util-cursor, curl, tar, patch and Cargo |
| [Mac helpers](guest/) | A macOS SDK with x86-64 framework stubs and SDKSettings.json, Clang and ld64.lld |
| App discovery and icons | System Python 3.12 or later with Pillow. PyGObject, Cairo, Rsvg and GdkPixbuf handle additional icon formats. The launcher uses `/usr/bin/python3` in isolated mode. |
| [Linux files](volume/) | Linux with openat2 and faccessat2, FUSE 3, access to /dev/fuse, an ordinary user account and user extended attributes |
| [Search](index/) | SQLite 3.43 or newer with FTS5 and trigram support. Install pdftotext for searchable PDFs. |
| Optional actions | Kitty for terminal actions, COSMIC Store for Debian packages, Zenity for the Linux run confirmation, Bubblewrap for disk image staging and PipeWire tools for microphone input |

The X11 helper is built from a verified upstream archive plus a [small patch](portal/satellite-output-focus.patch). No prebuilt satellite is needed. The [optional host authentication handoff](consent/) is disabled by default. It requires a compatible host Wayland session and its pinned helper. Linux handles authentication.

## How the pieces fit

1. The [launcher](../scripts/tuxintosh-launch) starts a private GPU service. It starts the Linux integration when the desktop components and guest metadata helper are installed. The Linux bridge needs the accelerated route.
2. [linux-apps](linux-apps) reads visible XDG desktop entries and creates managed app bundles. These let LaunchServices and Spotlight open the corresponding Linux application. The manager reconciles changes while the desktop is open.
3. The [portal](portal/) maps application surfaces into Mac windows. Supported formats use GPU-backed buffers. Some applications supply shared memory or require an extra transfer. The bridge requests Mac window controls, but client-drawn controls can still appear.
4. [desktop.py](desktop.py) manages a filtered, writable filesystem and a separate search worker. The [guest service](guest/) sends eligible results to the normal Spotlight interface. The file indexing switch is independent of Linux app registration.
5. [Finder Services](file_actions.py) operate on selected Linux paths. The terminal action opens a directory in Kitty. The executable switch applies to ordinary user-owned files. Package installation is handed to a Linux program.

## File access

**Enabling the Linux volume exposes live files to guest applications.** Edits, moves and deletions affect the Linux account immediately. Use a separate test account or backups for important work. The [path policy](volume/README.md#boundaries) masks common credential stores, other users, game libraries and other mounts. It cannot identify all personal files by content. The projection is not a sandbox for untrusted Mac apps.

The host keeps the index and Finder metadata in the user's XDG state directory under `apfelkern-metal/linux-desktop`. Keep the metadata directory when updating. It includes Trash. The search database contains filenames, tokens and compressed document excerpts. Disabling Linux file indexing clears that catalog but leaves mounted files available.

| Setting | Effect |
| --- | --- |
| `TUX_LINUX_FILES=0` | Skip the Linux mount, file actions and host file index for this launch. |
| `TUX_DESKTOP=0` | Skip the host Linux app bridge and projection. Previously registered wrappers may still appear. |
| `TUX_XWAYLAND=0` | Skip the per-app X11 helper. |
| `TUX_DIRECT=0` | Disable the direct GPU transfer path for troubleshooting. |
| `APFELKERN_RENDER_NODE` | Override NVIDIA device selection with a DRM render node. |
| `TUX_MIC_SOURCE` | Select a PipeWire Audio/Source by exact node name. Unset means no host microphone forwarding. The bridge never falls back to a different microphone. |

For example, launch without sharing host files using `TUX_LINUX_FILES=0 ./scripts/tuxintosh-launch`. Changing an environment variable requires a new launch.

## Component checks

Run from the repository root. The volume tests use temporary FUSE mounts on synthetic data. The guest installer tests use disposable files. None of these commands starts a Mac desktop or opens personal apps.

```sh
desktop/build-host
desktop/tests/check-apps
desktop/tests/check-space
desktop/index/check
desktop/index/check-feed
desktop/index/check-volume
desktop/index/check-changes
python3 -B desktop/guest/test_install.py
```

After building the portal, run `desktop/portal/tests/wayland` for the offscreen window and input checks. See the [guest notes](guest/README.md#offline-checks) for the C search tests.
