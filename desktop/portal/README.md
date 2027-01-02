# Linux application windows

Each application gets a private Wayland display. The compositor maps its top-level surfaces to independent AppKit windows, with separate routes for transient windows, popups, focus, resizing and fullscreen. The application still runs on Linux. The bridge requests native title bars where the client supports server-side decoration. Some applications draw controls inside their content.

## Build

Run `scripts/build-desktop.sh` to install the portal alongside the launcher. To rebuild just this component from the repository root, use the same `MACSDK` and `ANDROID_NDK` settings as the main build.

```sh
desktop/portal/build "$PWD/build/metal/bin/linux-portal"
desktop/portal/tests/wayland
desktop/portal/tests/xgrab
desktop/portal/tests/sdl-mouse
desktop/portal/tests/media-runtime
```

The build needs a C++20 compiler, pkg-config, Wayland client and server headers, wayland-scanner, wayland-protocols with stable linux-dmabuf, xkbcommon, libdrm, Vulkan and Qt 6 Wayland Compositor. Install matching Qt Core, Gui and Wayland private headers as well. The AppKit host needs Clang, Python 3, a macOS SDK and ld64.lld. Set `LD64` to use a specific linker. The build checks the NDK first and otherwise uses the linker on PATH.

For X11 applications, install Xwayland 23.1 or newer, XCB and xcb-util-cursor development files. Building the helper also requires curl, tar, patch, sha256sum, Clang and Cargo. The build downloads the [xwayland-satellite 0.8.2 source](https://github.com/Supreeeme/xwayland-satellite/tree/v0.8.2), checks its SHA-256 digest and builds against its Cargo.lock. Set `SATELLITE_ARCHIVE` to supply a local copy of the same archive. The cache defaults to `build/portal` and can be moved with `PORTAL_BUILD_DIR`.

The [satellite patch](satellite-output-focus.patch) is under the upstream MPL 2.0 license. It allows the Qt compositor’s xdg_wm_base version 1 and permits keyboard focus when an older Wayland output lacks a name. It includes tests for unnamed outputs, focus before an output enter event and the xdg-output name fallback. Older shell versions have limited popup repositioning. The build installs the upstream license beside the executable.

## Offscreen GPU check

From the repository root, compile the standalone DMA-BUF test. Choose an accessible render node and set its matching vendor to `amd`, `intel` or `nvidia`.

```sh
mkdir -p build
c++ -std=c++20 -O1 $(pkg-config --cflags libdrm vulkan) \
  desktop/portal/tests/gpu-roundtrip.cpp -o build/gpu-roundtrip $(pkg-config --libs vulkan)
TUX_GPU_VENDOR=amd TUXINTOSH_RENDER_NODE=/dev/dri/renderD128 build/gpu-roundtrip
```

The test compares a synthetic image byte for byte after direct and staged transfers on each eligible single-plane modifier. It needs no Mac session or physical display. Test full window presentation separately.

## Rendering and input

Native Wayland clients negotiate a seat up to version 5 on Qt 6.4, so programs such as Electron receive the end of each mouse wheel update. The packaged Xwayland satellite retains its version 4 adapter. A client must reconnect to renegotiate its seat. Reopen existing Linux windows after upgrading.

Focus changes release abandoned drags and reconcile button and modifier state. The bridge checks its event pipe when reconnecting and drains queued fallback events before resuming direct delivery.

* The broker and compositor share the Metal host's NVIDIA, AMD RADV or Intel ANV render node. To request a particular node, set `TUXINTOSH_RENDER_NODE` to its DRM device path. For 32-bit games on distributions with separate Vulkan manifests, install the matching i686 driver package alongside the x86-64 driver.
* Eligible single-plane DMA-BUF frames stay alive until the receiver finishes a GPU transfer. AppKit presents the resulting Metal texture. Other supported layouts use GPU staging, with up to three frames per surface and 256 MiB total per broker. Shared-memory clients can supply pixels without DMA-BUF.
* Relative mouse input needs a focused window, a pointer lock or confinement request, and active input capture. Losing focus or missing a heartbeat releases capture.
* Linux apps can supply a shared-memory pointer image up to 128×128 pixels. The portal uses its logical size and hotspot over that surface. Discrete wheels send three steps per event for desktop scrolling and one for grabs or zoom shortcuts. Precise scrolling retains fractional distances.
* A confirmed camera lock hides the macOS pointer. In a confined menu the native pointer follows the game's clipped coordinates. An explicit invisible cursor lets a game draw its own. Releasing the lock, switching apps or closing the window restores normal cursor handling. A stale portal loses its cursor lease after one second. This uses Wayland pointer signals, including those translated from X11. A game that never signals a mode change may need separate handling.
* Use Command or Control with C, X or V in a focused Linux window. Terminals use Command-Shift or Control-Shift with C or V, leaving Control-C available for interrupts. The Mac Edit menu uses the same path; it also translates Undo, Redo and Select All. These gestures work independently of desktop clipboard sharing.
* Right-clicking offers the current clipboard format to the focused Linux app for up to ten seconds. An app can request the data while building its menu, even before you choose Paste. Changing the clipboard or leaving the window revokes the offer. Items marked concealed, transient or automatically generated are excluded from menu access.
* The bridge transfers UTF-8 text up to 8 MiB, PNG images up to 64 MiB and local file URLs up to 1 MiB. File selections must be visible from both systems. Partial transfers cancel when focus moves. A complete copy can finish during a window switch if the pasteboard is unchanged.

Run `desktop/portal/tests/xgrab build/metal/bin/linux-portal --clipboard` with `xclip` installed to check all three formats on a private Xwayland display.

The offscreen Wayland check uses synthetic windows, shared memory, a simulated handoff and a private clipboard. It checks window relationships, server decorations, focus, input, cancellation, clipboard transfer, fullscreen and teardown. It does not exercise physical input, GPU presentation or the running macOS session.

The Wayland fixture also exercises confinement to a rectangle, overlapping views, click and wheel delivery during capture, and focus changes with a button held. The X11 fixture needs Xwayland and the X11, Xi and Xfixes development packages. It opens a disposable X server and checks that five independent camera movements reach the application before the next click or wheel event. This covers the frame boundaries Satellite supplies when adapting a version 4 Wayland seat to version 5. Both test commands accept a directory containing the built helpers as their first argument.

## Surface delivery

After the first GPU buffer has been negotiated, the compositor can submit another DMA-BUF as soon as the Wayland commit finishes. Synchronized child surfaces finish their state changes before submission. The output clock uses a monotonic timer at the advertised refresh rate, with a Qt timer fallback. It sends one callback batch after a stall. A single mapped shared-memory window can also publish early while its size and crop are stable. Parent and child window updates stay on the output clock. Bursts are coalesced so a busy client cannot enqueue unlimited redraws. Packed shared-memory buffers can skip a temporary allocation. AppKit can copy an uncropped, already premultiplied BGRA buffer directly into its drawable. The texture sampling pass still handles crop and alpha adjustments. Neither path requires a video encoder.

AppKit watches for completed frame metadata appearing in the app’s private surface directory. The refresh timer remains available for dropped notifications, clipboard work and incomplete frames. Each surface submits one frame at a time. A worker waits for Metal while the main thread handles pointer and window events. If several frames arrive during the wait, the renderer reads the newest one when it can reuse the upload buffer. If a GPU command fails, the app requests a fresh copy of the current frame once. The compositor ignores stale requests and shared-memory frames.

For shared-memory windows, the reader can fill an existing shared Metal buffer directly when the width is a multiple of 64 pixels. The previous upload must have finished and the size must match. For other widths of at least 384 pixels, a vectored read fills the visible part of each padded Metal row in batches of up to 128 rows. The reader checks the frame description again before submission. New windows, resizes and narrower windows with padded rows use a temporary buffer. The same fallback handles drivers that reject a direct read into mapped memory. This change leaves DMA-BUF imports alone.

A new pointer constraint is checked after the current group of Wayland requests. A short series of retries allows for capture negotiation before returning to the normal heartbeat. Movement after an idle period can wake a pending request. Input still requires host confirmation for the focused surface.

On a shared local filesystem, the compositor records the regular file’s inode as a decimal string in the optional `shm_inode` field. The Mac reader checks the open descriptor before reading pixels, including on a fallback reopen. If a newer pixel file has already arrived but its description is still pending, the reader waits for a matching pair. Older publishers without this field retain the previous checks. The token assumes atomic replacement of files in the same directory. It does not identify copies on other filesystems.

The [frame scheduling check](tests/frame-coalescing.m) holds a simulated Metal command until the main queue responds. It checks frame replacement, failure recovery and a late completion after the window has closed. Build it on macOS from this directory with the same SDK as SurfaceHost.

```sh
clang -fobjc-arc -fblocks -fno-modules tests/frame-coalescing.m -o frame-check \
  -framework AppKit -framework Foundation -framework CoreFoundation -framework ImageIO \
  -framework QuartzCore -framework Metal -framework CoreGraphics -framework CoreAudio
./frame-check
```

The [shared-memory upload check](tests/shm-staging.m) simulates Metal storage and interrupts reads to check that a partial or obsolete frame cannot reach submission. Keep assertions enabled.

```sh
clang -fobjc-arc -fblocks -fno-modules tests/shm-staging.m -o shm-check \
  -framework AppKit -framework Foundation -framework CoreFoundation -framework ImageIO \
  -framework QuartzCore -framework Metal -framework CoreGraphics -framework CoreAudio
./shm-check
```

## Performance and recovery

The Mac keeps its AppKit windows, Metal textures and normal display rate. On Linux, large native panel frames can be read straight into the validated image after draining the Qt buffer. To compare with the buffered receiver, set `TUX_PANEL_BUFFERED=1` before launch. The input FIFO stays active. A directory notification also wakes the compositor for file-based input, with periodic polling for recovery.

The background file indexer spaces out scan batches during sustained memory or I/O pressure. Foreground searches and file notifications remain available. Set `TUX_INDEX_YIELD=0` to disable the extra delay for comparison.

### Graphics 15

The Linux volume now checks a directory's parent components once per listing. Each child still gets its own full-path exclusions, name check and pinned file descriptor. Lookups and mutations use the same policy with fewer repeated checks and allocations. The bridge keeps checking permissions, mount boundaries, symlinks and hard links on each operation. See the [volume tests](../volume/volume_test.go) for examples.

The panel starts with a fresh timing socket address. The NVIDIA swap settings apply only when the GPU host starts successfully. This keeps the software fallback on its normal display clock. To exercise these startup paths without launching a desktop, run `python3 -IB desktop/tests/test_panel_egl.py` from the repository root.

### Graphics 18

Linux apps still render to their own surfaces and appear in AppKit windows. This pass changes the last step after WindowServer has composed the Mac desktop. On a supported primary NVIDIA display the shell can read a GPU buffer directly instead of moving a full frame through system RAM. See [display transport](../../docs/desktop-debugging.md#checking-the-display-transport) for requirements, diagnostics and comparison switches.

### Graphics 17

The bridge recognizes an active window after three successive images from the same producer and surface, each at most 24 ms apart, with the same format, size, stride and modifier. When a consumer stalls, the last unclaimed frame is eligible for a GPU snapshot after 48 ms. This returns a buffer to a producer that may otherwise have to wait for the full 150 ms idle deadline. The actual wait also depends on scheduling and GPU completion.

The broker retains the original buffer if it cannot create the early snapshot. A late request still receives the exact frame. The 36 ms deadline for an older unclaimed frame stays in effect. Claimed images stay with the consumer until completion. A pause, a new window, a sequence reset, a layout change or a disconnect resets the faster policy.

The [Linux catalog](../index/README.md#keeping-the-desktop-responsive) reduces background work during sustained contention. See [display transport](../../docs/desktop-debugging.md#checking-the-display-transport) for the read-only paired slots and comparison settings.

### Graphics 14

The NVIDIA panel under XWayland uses GLX by default for immediate presentation in both the application and login session. Some NVIDIA configurations pass an offscreen EGL check but show a black desktop. This choice applies only to the Qt panel. Linux apps retain their own renderers and the Mac compositor still owns their windows. Set `TUX_PANEL_EGL=1` to try the experimental EGL path after a successful offscreen check. An explicit `QT_XCB_GL_INTEGRATION` takes precedence.

The Linux indexer also watches CPU stalls within its own desktop scope when available. It checks at most four times a second during active work. Two consecutive samples with at least 2% full CPU stalls or one sample with at least 4% trigger shorter background slices and the existing interruptible delays. Queued home directories keep their normal slice. Pending file changes wake the worker. Large directories or document extraction may still take longer than one slice. Quiet intervals restore normal speed automatically. Set `TUX_INDEX_CPU=0` to retain only the memory and storage checks.

### Graphics 13

A superseded buffer that no consumer has claimed becomes eligible for a GPU snapshot after 36 ms. The newest unclaimed image has 150 ms outside the active case described above. Claimed buffers wait for the consumer's fence. If the release socket is full, the broker retries the acknowledgement without copying again.

On NVIDIA and Intel the bridge can reuse up to four completed imports per Vulkan device for 250 ms each. Each buffer must be at most 12 MiB. The driver needs the same device, queue family, surface, session, layout and Linux open file description. If the kernel cannot confirm the identity, the bridge imports the buffer again. Set `TUX_REUSE_IMPORT=0` to disable reuse.

At 72 Hz on NVIDIA, the display pipe begins readback up to 4.2 ms before the refresh boundary. Presentation and completions still wait for that boundary. Each display has a separate reader. Set `TUX_PREPARE_SCANOUT=0` to restore the previous timing. An explicit `TUX_EARLY_READBACK=1` takes precedence.

On NVIDIA desktops at 120 Hz and above, the launcher enables early readback for the accelerated Mac desktop. The first frame after idle waits at least until the refresh boundary to give the GPU time to start drawing. During continuous motion, each display can start one readback per refresh and the native panel sends the result as soon as it is ready. The guest refresh clock stays at the selected rate. Set `TUX_EARLY_READBACK=0` to restore the previous timing or `TUX_EARLY_READBACK=1` to try it at other rates.

For an NVIDIA panel under XWayland at any refresh rate the Qt host can submit a complete frame directly to the outer compositor. The launcher enables this only after the GPU service starts. Set `TUX_PANEL_HOST_IMMEDIATE=0` to restore the extra swap wait. Neither option uncaps the Mac. The bridge keeps the Linux application's own rendering and synchronization settings.

When memory or storage stalls are severe, the Linux file crawler waits up to 96 ms between completed batches. File notifications still wake it. The main cost is a longer background scan. `TUX_INDEX_YIELD=0` disables the adaptive waits.

The following experiments are off by default. Change the launch environment for one run and unset the variables afterward.

| Variable | Effect |
|---|---|
| `TUX_PROTECT=observe` | Record timing decisions in memory without issuing pacing requests. Optional `TUX_PROTECT_LOG` selects a diagnostic file in a private directory. |
| `TUX_PROTECT=adaptive` | On a single 72 Hz head, use repeated late frames and a cooperating surface's activity to trial slower frame callbacks. A second head forces observation. No global limit applies. |
| `TUX_PANEL_TIMING_LOG` | Select a private file for host timing, activity and geometry. Limit the duration of a trace. |

Callbacks are hints. A renderer may submit work independently of them. A request expires after two seconds without renewal. Missing feedback, a changed owner or failure to improve releases the request. The diagnostic field `published` measures a surface's publication sequence. Direct DMA images can be published before the consumer reads them. Only a separate GPU fence proves completion. Host swap times also leave physical display timing unmeasured.

SurfaceHost accepts one pending upload per view and advances through increasing sequence numbers. When it successfully obtains a newer direct image, the broker can return earlier unused buffers from the same producer, session and surface. GPU-owned frames stay leased until completion. Without a consumer, the normal snapshot timeout still protects minimized windows.

The launcher discards inherited timing socket addresses. Each bridge launch with feedback enabled gets a fresh private address.

From the project root, run `python3 -IB desktop/tests/test_panel_egl.py`, `python3 -IB desktop/tests/test_panel_guard.py`, `python3 -IB desktop/tests/test_index_pressure.py` and `tests/panel_receive.sh` to check launcher fallback, recovery, index scheduling, fragmented transfers and reconnects. The receive test requires Bubblewrap (`bwrap`) and permission to create user and network namespaces for isolated loopback traffic. Compare paced motion and uncapped application throughput separately.

## Audio and screen sharing

When the launcher offers an app-specific output, the process that owns the Mac windows plays that app's audio through Tuxintosh Speakers. All windows of one application share its audio. Closing the last window of a tray application keeps that output alive. The shared dialogs process never opens it. TuxBridge continues to observe master volume and handle the shared route. Older launchers can omit the app output.

The launcher must create a fresh private `audio/` directory under the app's portal for each new owner. Use mode 0700 and guest owner 501 for the directory, a single-link 0600 `playback` FIFO and a single-link 0600 regular `active` file owned by guest 501. Publish `active` last with the exact Mac PID and newline sent in the start request. Wait for the atomically published 0600 file `playback-ready` containing `v1` and a newline before sending interleaved 48 kHz stereo float PCM. Select only one output route. If readiness fails, retain the existing fallback.

The reader checks the directory, request, FIFO and default speaker while active. On normal quit it withdraws its readiness, stops playback and closes its descriptors off the UI thread. An unresponsive audio service gets a bounded grace period. If the owner changes or crashes, the launcher must stop the writer, retire the entire directory including its readiness file and never hand the old FIFO to another process. The [mock playback test](../tests/playback.c) exercises this protocol without connecting to an audio service.

The app launcher keeps each private Wayland display and looks up the user's existing PulseAudio and PipeWire sockets directly. This avoids passing a symlink as the PulseAudio runtime directory. Explicit server settings take priority. The application and the Linux desktop picker still control access to the selected audio and video sources.

Install the GStreamer 1.0 development headers before running the portal build to include the optional Serein compatibility plugin. On Ubuntu the development package is `libgstreamer1.0-dev`. Only a bridged launch with the desktop ID `cz.viceverse.serein` receives the plugin directory and tracer setting. The helper disables the PipeWire source buffer pool when the application supplies a portal file descriptor, a numeric target and its screen-share keepalive setting. This can add a copy during sharing. Regular app presentation is unaffected. Set `TUX_SEREIN_PORTAL=0` on the Tuxintosh launcher to turn off this workaround. There is no global GStreamer installation or permission change.

## Testing mouse capture

The SDL2 tester needs the SDL2 development headers and the X11 test dependencies. It launches a new client on each private Wayland and X11 display. The fixture checks individual relative movements before any other input, scroll during and after a lock, right click, and repeated focus changes. It also sends an expired movement while the app is unfocused and checks that restoring focus introduces no camera jump. All test input goes to disposable sockets. The tester has no access to the current display through its launch environment.
