# Linux desktop integration

Tuxintosh can run inside another Linux desktop or in its [own login session](../docs/session.md). Linux applications keep their own executables, settings and data. The bridge presents their buffers in Mac windows without a video stream.

## Build requirements

Start with the [base build](../README.md#build-and-install). The desktop pass is optional. Run `./scripts/build-desktop.sh` from the project root after setting `MACSDK` and `ANDROID_NDK`.

| Component | Additional requirements |
| --- | --- |
| [Application windows](portal/) | Qt 6 Wayland Compositor and matching private Qt headers, Wayland client and server development files, wayland-scanner, wayland-protocols, xkbcommon, libdrm, XWayland 23.1 or later, XCB and xcb-util-cursor, curl, tar, patch and Cargo |
| [Mac helpers](guest/) | A macOS SDK with x86-64 framework stubs and SDKSettings.json, Clang and ld64.lld |
| App discovery and icons | System Python 3.12 or later with Pillow. PyGObject, Cairo, Rsvg and GdkPixbuf handle additional icon formats. The launcher uses `/usr/bin/python3` in isolated mode. |
| Linux sound and tray | A C compiler, pkg-config, libpipewire-0.3-dev, PipeWire, python3-dbus, python3-gi, python3-pil and gir1.2-gtk-3.0 |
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

## Sound and menu bar

When you open a Linux app from Finder or Spotlight, the launcher first tries to route 48 kHz stereo sound through the Mac process that owns its windows. This lets ScreenCaptureKit associate playback with the selected app. All windows belonging to that app share its sound. Mac volume and mute apply once.

If the app's private output is unavailable at launch, the bridge tries the shared Mac output. A share of one window may miss sound on this route. In isolated tests, apps started together from a terminal could also capture each other's audio. Check the selected source and sound before sharing sensitive content. Screen recording permissions and the sharing app's audio setting still apply.

The integration only selects playback for apps launched through the bridge. It leaves the microphone and system default device alone. Apps that explicitly target a device, use a custom audio configuration or start before the Mac is ready may play directly. The Mac slider adjusts eligible direct streams through temporary PipeWire gains. Direct ALSA and standalone PulseAudio bypass this integration.

Linux apps that publish a StatusNotifierItem or AppIndicator can show a native Mac menu bar icon. Click to activate the app or open its menu, depending on the app. Right-click or Control-click for the menu. The bridge supports DBusMenu commands, submenus, check marks and disabled entries. Apps that keep their icon when their last window closes can stay in the tray. Click the Dock icon to request their window again. Legacy XEmbed-only icons are unsupported.

## Application window requests

The Wayland compositor and the X11 adapter forward window changes to AppKit. A revision number keeps an old fullscreen or zoom completion from undoing a newer request. Only the associated Mac window changes. The Mac window host exits when the app quits and its last window and tray item are gone. The Dock uses the icon declared by the application bundle, as Finder does.

## Spotlight

Apple’s Spotlight panel uses the current catalog for Mac filenames and application aliases. For eligible unscoped queries with Linux indexing on, the agent can also ask the filtered Linux index for quick name and text matches. The query passes through a private temporary request and reply, consumed on delivery and swept after timeouts. Disable Linux indexing to exclude Linux file results. Linux desktop entries remain registered as Mac app bundles. Finder and mdfind retain the regular Core Spotlight query budget.

The Intel kernel supports disk reservations for Core ML’s compiler. On Tahoe, Spotlight sometimes recompiles the English query model repeatedly while processing a single character. After four rapid reads of that model’s header, the panel uses its built-in fallback until the reads stop for 1.2 seconds. Names and text remain searchable. Natural-language suggestions may rank differently during a burst. Set `TUX_SPOTLIGHT_UNLIMITED_ML=1` in the launcher environment to allow unrestricted reloads. This limit applies only to the Spotlight executable and leaves the system model files alone.

## Linux app data and sign-in

Bridged apps use the Linux user's normal home and profile directories. On a dedicated Tuxintosh login, the bridge checks whether it is the user's only session before attaching the apps and their desktop portals to the user bus. This lets applications ask the login keyring for their own data through the usual Secret Service API. The keyring must be available and unlocked. Flatpak permissions and any additional app sign-in requirements still apply.

If another session or conflicting portal is present, or ownership cannot be verified, the bridge keeps an isolated bus. In that case an app can show disk-backed profiles while still requiring a fresh sign-in. Set `TUX_PRIVATE_APP_BUS=1` before launching the session to request isolation explicitly. The supervisor stays private in either mode.

## File access

**Enabling the Linux volume exposes live files to guest applications.** Edits, moves and deletions affect the Linux account immediately. Use a separate test account or backups for important work. The [path policy](volume/README.md#boundaries) masks common credential stores, other users, game libraries and other mounts. It cannot identify all personal files by content. The projection is not a sandbox for untrusted Mac apps.

The host keeps the index and Finder metadata in the user's XDG state directory under `tuxintosh-metal/linux-desktop`. Keep the metadata directory when updating. It includes Trash. The search database contains filenames, tokens and compressed document excerpts. Disabling Linux file indexing clears that catalog but leaves mounted files available.

| Setting | Effect |
| --- | --- |
| `TUX_LINUX_FILES=0` | Skip the Linux mount, file actions and host file index for this launch. |
| `TUX_DESKTOP=0` | Skip the host Linux app bridge and projection. Previously registered wrappers may still appear. |
| `TUX_XWAYLAND=0` | Skip the per-app X11 helper. |
| `TUX_DIRECT=0` | Disable the direct GPU transfer path for troubleshooting. |
| `TUX_HOST_CURSOR=1` | Opt into moving the Mac pointer with the Linux compositor on a single display (disables relative mouse capture and guest-rendered custom cursors). |
| `TUX_ABSOLUTE_MOUSE=1` | Keep absolute positioning and let macOS draw the pointer. |
| `TUX_RAW_MOUSE=1` | Use raw mouse counts during capture instead of Linux pointer speed. Locked Linux windows already receive raw input. |
| `TUX_STEAM_VR=1` | Keep Steam's usual VR detection. By default the bridge skips a stale xrizer registration for the Steam session when no OpenXR runtime is selected. Explicit VR overrides take precedence. |
| `TUX_GPU_DEFAULT_PAGES=1` | Let the GPU host use the default Linux page policy for this launch. |
| `TUXINTOSH_RENDER_NODE` | Choose a DRM render node for the Metal host and Linux app bridge. It must match the selected NVIDIA, AMD or Intel driver. |
| `TUX_WINDOW_AUDIO=0` | Use the shared playback route for newly launched Linux apps. |
| `TUX_MIC_SOURCE` | Defaults to `@DEFAULT_SOURCE@`, which follows the Linux default PipeWire input (including runtime default switches) and lists up to 16 individual Linux inputs available at boot. Set an exact PipeWire Audio/Source node name to restrict forwarding to one input, or set `0` / `off` / `none` / `false` (or empty) to disable microphone forwarding. Restart the Mac to refresh the list. A selected named input never switches to another one when unplugged. |

For example, launch without sharing host files using `TUX_LINUX_FILES=0 ./scripts/tuxintosh-launch`. Changing an environment variable requires a new launch.

## Memory under load

On a normal hardware-accelerated boot, both the application launcher and the login session ask the systemd user manager to group the Mac desktop, its GPU host and the window bridge together. The group requests a CPU weight of 150, compared with the usual 100 for a separate client group. The weight affects how they share a busy CPU. It imposes no CPU quota. Linux also receives a request to protect 10% of host RAM, up to 1.5 GiB, from reclamation when possible. This is a soft preference. The available controllers and parent groups determine how much protection Linux can provide.

Set `TUX_DESKTOP_SCOPE=0` before launch to skip that request. The Mac still starts if the user manager declines it. Heavy GPU workloads can still slow presentation because the desktop and game share a GPU.

When the user service manager supports it, the bridge asks for a separate Linux scope for each eligible native app and its children. Above two thirds of host RAM, Linux can slow allocations and reclaim pages from that scope. This is a soft threshold. It does not reserve RAM for the desktop or prevent a host out-of-memory event. Existing processes, Flatpak apps and launches from file descriptors can run outside these scopes.

Set `TUX_APP_MEMORY_HIGH=0` to opt out. Set `TUX_DEFAULT_HEAP=1` to use the original allocator settings for the GPU host and Metal guest. This is already the default on Mesa RADV and ANV. Both settings apply at launch.

## Component checks

Run from the repository root. The volume tests use temporary FUSE mounts on synthetic data. The guest installer tests use disposable files. None of these commands starts a Mac desktop or opens personal apps.

```sh
desktop/build-host
desktop/tests/check-launcher
python3 -IB desktop/tests/test_desktop_scope.py
desktop/tests/check-apps
desktop/tests/check-space
desktop/index/check
desktop/index/check-idle
desktop/index/check-feed
desktop/index/check-volume
desktop/index/check-changes
python3 -B desktop/guest/test_install.py
```

After building the portal, run `desktop/portal/tests/wayland` for the offscreen window and input checks. See the [guest notes](guest/README.md#offline-checks) for the C search tests.

## Clipboard

The desktop launcher installs TuxBridge for the logged-in Mac user. The clipboard option controls automatic sharing. A new login can copy the existing Linux clipboard into the Mac. The helper ignores common password-manager and concealed-item markers, but unmarked secrets are ordinary text. Turn sharing off before copying sensitive data. Apple screenshot shortcuts work independently.

Shift–Command–3 copies the screen. Shift–Command–4 lets you select an area. An existing file destination takes precedence unless you hold Control. Shift–Command–5 opens Apple’s toolbar. Choose Options → Save to → Clipboard for still images. Video recordings use the toolbar’s recording destination. All three use Apple’s screencapture tool. The Tuxintosh Screenshot helper supplies an application name for consent and launches the tool. It never reads screen pixels. There is no Linux capture fallback and no automatic retry after denial or cancellation.

To record the desktop, press Shift–Command–5 and choose Record Entire Screen or Record Selected Portion. Under Options, select Desktop as the destination. Click Record, then stop with Control–Command–Escape or the menu bar control. Tuxintosh defaults Show Floating Thumbnail to off because the preview can stall before saving. An existing or managed choice takes precedence. If a preview lingers and the movie does not appear, turn off Show Floating Thumbnail in Options. You can also use Apple’s command `/usr/sbin/screencapture -x -v -V5 -D1 ~/Desktop/test-$(date +%s).mov` in a terminal with screen recording permission to check a five-second clip.

In QuickTime Player, choose **File → New Screen Recording**. If the toolbar opens but recording fails, go to **System Settings → Privacy & Security → Screen & System Audio Recording**. Click **+**, choose QuickTime Player in System Applications and enable it. Approve the additional capture prompt if it appears. Relaunch QuickTime if prompted. We tested saving to Desktop. The launcher never grants recording access.

For live video, see the [encoder notes](guest/README.md#real-time-h264). A preview only shows that capture started. Check playback and sound at the receiving end.

To grant access, open System Settings → Privacy & Security → Screen & System Audio Recording. Under the top heading, use + and choose Use Password if asked. In the app picker, press Command–2 for list view before selecting a file. Column view can stall while loading a preview. Add Tuxintosh Screenshot from Applications and enable its switch. Use the shortcut again. Apps such as Discord require separate approval in this same list. Reopen the relevant app if macOS requests it. An additional macOS reminder may name the session launcher loginwindow. Choose Open System Settings and verify the individual apps there.

The current Intel guest uses Apple’s standalone SecurityAgent dialog for compatible administrator prompts. The embedded sheet could not deliver a credential to the authentication service. The bridge sets the user’s com.apple.Preferences UseSheets preference to false only when unset and unmanaged. The preference persists across launcher changes and can affect other administrator dialogs. To opt back into sheets, run `defaults write com.apple.Preferences UseSheets -bool true` in the Mac and reopen Settings. Neither the bridge nor the screenshot helper edits passwords or privacy grants.

The system clipboard carries UTF-8 text, HTML, RTF, PNG images and file lists. TIFF and other supported bitmap representations are converted losslessly for transport. Limits per item are 8 MiB per text format, 64 MiB for PNG, 32 megapixels of decoded image data, 1 MiB for up to 4,096 file URLs and 80 MiB total. Arbitrary application-specific data and remote file promises are unsupported.

File copies share references to existing local files and folders. Keep the original available until paste finishes. The Mac home, Shared, Applications and accessible paths on the mounted Linux volume are supported. Hidden or unavailable paths can prevent a whole selection from transferring. File cuts become copies so the receiving system cannot delete originals. Linux apps opened inside Mac windows also support [explicit clipboard gestures](portal/README.md).

Temporary messages use a private per-login directory. Clean shutdown removes queued messages. No background clipboard service is installed in the Linux desktop. Earlier launchers without the new helper keep the original text bridge.

### Screen capture consent

The Mac privacy service decides whether an app can capture the display. In System Settings, open Privacy & Security, then Screen & System Audio Recording. Enable only the app you want to share from and reopen it if asked. The kernel distinguishes installed application bundles from the system image when reporting platform status. This change does not grant any app permission, and it does not implement full signature verification.

## Input and session windows

Focused fullscreen desktops request capture automatically on the first usable frame. During capture, tap either Windows key on its own to open Mission Control. It sends the Mac’s standard Control–Up Arrow shortcut. Hold the Windows key as Command for other shortcuts, including Command–Space for Spotlight. An ordinary F6 press sends the Mac key pair on release. Hold it for ten seconds to release both devices. The release persists across display changes until a fresh F6 press or a new launch. Focus loss, a host approval prompt or disconnect releases input safely.

The dedicated Tuxintosh login can isolate service windows with a login-owned D-Bus session and a shared auxiliary Wayland display. Each service window gets its own AppKit window. This requires the login controller, the GTK 3 and Hyprland desktop portals, dbus-run-session, Python GObject and Cairo bindings. Launching from another desktop leaves its existing portal configuration alone.

The bridge checks the login leader even when the desktop runs in a separate systemd memory scope. It queues app launches while the portal processes register. Links, file dialogs and app choosers opened through the managed portal use the Mac dialog display. Only the screen capture backend needs to see the physical displays. The chooser configuration is temporary and local to the portal process. A Snap launched through the bridge can use its own nested XWayland display when its sandbox hides the Wayland socket.

Restart the Mac once after upgrading the bridge. Run `/usr/bin/python3 -IB desktop/tests/test_session_portals.py` for offline tests of login ownership, portal startup, app routing and cancellation.

The GTK chooser reads the screen, workspace and window lists supplied by the Hyprland backend. You can also select part of a display. The chooser has no live preview and grants nothing on cancellation. A window inside a Mac display is only a separate source if the host advertises it. Protected Linux authentication and recovery stay on the host. Software which forces an external display or reuses an external process can still show a window there.
