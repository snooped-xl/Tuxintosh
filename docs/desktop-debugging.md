# Debugging the desktop

This document holds the methods and the findings of the desktop work on the Intel root (`work/root-intel`, macOS 26.7.3, build 25G342).
PLAN.md has the order of the work and the to-do list ("Phase 7: The desktop in the window").
The findings name functions of the firmware by their symbol names. The repository contains no disassembly.

## Rules for a debug session

The window `build/bin/tuxintosh` and `scripts/boot.sh` use the same root and the same scratch folder `work/boot`.
Run only one of them at a time. Run `scripts/boot.sh stop` before each new boot.

Do not start a second `ikernel` with `--scratch work/boot` to run a program inside a booted system.
`launchctl` then reports `Reentrancy avoided`, and the process table of the boot changes.

Keep disassembly output and extracted cache images outside the repository, for example in a temporary folder.
Run Python that reads firmware files with `python3 -I`.

Do not decrypt the protected programs `loginwindow`, `SystemUIServer` and `mds`. That is a protection bypass.
`guest/session/` replaces `loginwindow` for this reason.

A protected Intel SystemUIServer can hit SIGILL immediately after launch. Because its job uses KeepAlive after initial demand, forcing it to start at login triggers repeated crashes. The session helper now checks the Intel text segment flag before requesting that launch. This leaves the job registered for other callers. Services requiring SystemUIServer to check in may remain unavailable. Update the helper on an existing guest or use the [build-local helper](session.md#keeping-the-login-helper-with-a-build).

## Methods

Use these methods to find what a guest program does:

1. Read the messages of one program. Boot with `scripts/boot.sh --log missing,trap --only NAME --guest-env OS_ACTIVITY_DT_MODE=1`. Then search `work/boot/boot.log` for `writev fd 2`. `--only` accepts a list with commas, for example `launchd,Finder`.
2. Read the stacks of one program. Find its host process with `scripts/boot.sh ps`, and send `kill -30 HOSTPID`. Wait 10 seconds. Then run `scripts/dev/stacks.py work/boot/boot.log scripts/sym.py NAME 16`. A dump shows one moment only, so a wait in it can be normal.
3. Name one address with `scripts/sym.py 0x7ff8...`.
4. Read the service lookups. `work/root-intel/private/var/log/com.apple.xpc.launchd/launchd.log` has a line `failed lookup: name = ..., requestor = ...` for each service that does not exist. Empty the file before a boot to see one boot only.
5. Read the session report. Boot with `--log trap --only loginwindow`. `grep -a 'tuxintosh-session:' work/boot/boot.log` then prints the display, the spaces and each window 30 and 60 seconds after the login.
6. Read a guest global through `/proc/HOSTPID/mem`. A guest process is a Linux process, and the addresses are those of the shared cache.
7. Stop at an address. `--probe ADDR:HITS` with `--only NAME` sets a breakpoint that logs the registers.
8. Take a picture. `scripts/dev/grab.py OUT.png` saves one frame from the panel link (port 27042) while a boot runs.
9. Send input. `scripts/dev/input.py click X Y`, `move X0 Y0 X1 Y1 [BUTTONS]`, `ptr X Y BUTTONS` and `key USAGE` send panel messages. X and Y are from 0 to 1. The Trash is near `0.675 0.95`, and the disk icon is near `0.953 0.08`.
10. Read the code of a cache image. `scripts/dev/cacheimg.py DYLD_DIR IMAGE OUT` writes the `__TEXT` of an image and prints its symbols. IMAGE is the base name, for example `SkyLight`. Disassemble OUT with `objdump -D -b binary -m i386:x86-64 -M intel --adjust-vma=BASE`. `scripts/dev/fn.py SYMBOL` then prints the calls and the strings of one function. It reads `syms.txt`, `dis.txt` and `text.bin` in the current folder.

11. Read the messages of a traced program as one line each. `scripts/dev/msgs.py work/boot/boot.log NAME [FROMLINE]` joins the pieces of each message. Take FROMLINE with `wc -l < work/boot/boot.log` before an action. The tool then marks the later messages with `*`.
12. List the functions that a program runs. Boot with `--log trap,caller --only NAME`. `scripts/dev/path.py work/boot/boot.log scripts/sym.py FROMLINE AppKit,SkyLight` names the functions of these images in the order of their first use after FROMLINE. The list has only the functions that lead to a system call.
13. Count the refused lookups. `scripts/dev/lookups.py` prints each missing service with the programs that asked for it. `scripts/dev/lookups.py NAME` prints the services that one program asked for.
14. Send a double click or a key with modifiers. `scripts/dev/input.py dclick X Y` sends two clicks in 0.25 seconds. `scripts/dev/input.py combo 0xE3 0x11` sends Command-N. Two `click` commands in a row are too slow for a double click.
15. Find the branch that a firmware function takes. Give `--probe ADDR:HITS` more than once, with one address in each branch. The log has a line `probe ADDR` with the registers for each hit.
16. Read a field of an object at a function entry. `--probe ADDR:HITS:REG:OFF` also logs the 8 bytes at register REG plus OFF. REG is a number: 0 `rax`, 1 `rbx`, 2 `rcx`, 3 `rdx`, 4 `rdi`, 5 `rsi`. For example, `-[NSApplication sendEvent:]` has the event in `rdx`. Its type is the 32-bit value at offset 0x70 and its click count the one at 0x34.
17. Type text. `scripts/dev/input.py type TEXT` sends the keys of a US keyboard for TEXT. A line feed in TEXT is Return. In the Finder and in a file dialog, Command-Shift-G (`combo 0xE3 0xE1 0x0A`) opens "Go to Folder", which takes a typed path.
18. Send the right mouse button or the wheel. `scripts/dev/input.py rclick X Y` sends a right click. `wheel DISTANCE` turns the wheel: 10 is one notch, and a positive distance scrolls down.

`scripts/boot.sh ps` prints the short program name of each host process, also when the trace does not cover `launchd`.

A boot needs about 90 seconds until the Finder desktop is in the picture. The boot then has about 140 to 150 processes.

## What the login needs

`WindowServer` composes in software. It needs the framebuffer of the registry and no `IOAccelerator`.

`WindowServer` accepts a program before the login only if the program has the section `__CGPreLoginApp,__cgpreloginapp`.
After the login it accepts the programs of the audit session that owns the login.
The session program `guest/session/session.c` does these steps, in this order:

1. It opens the audit session and loads the jobs of the user. The session has the flags for graphics, TTY, console and authentication. It does not have the initial flag (`AU_SESSION_FLAG_IS_INITIAL`). The Security framework reports that flag as the session of root. `iconservicesagent` then refuses each connection, and libxpc logs `Peer connection was rejected by the listener`. The Finder and the Dock then show no icons, and a click on an icon makes the Finder try again without end.
2. It calls `SLSSetLoginwindowConnection`. The call needs the entitlement `com.apple.private.SkyLight.loginwindow`, which `scripts/sign-entitlements.py` puts into the signature.
3. It calls `SLSSetLoginName`. Before this call, `WindowServer` hides each application window and logs `cannot order in untagged windows before login`.
4. It sets its real and its effective user ID to the user. SkyLight sends the next message to the `launchd` domain of the effective user ID.
5. It checks in as an application, with `_RegisterApplication` of HIServices, while its effective user ID is 0. `WindowServer` takes its LaunchServices session from this check-in (`_CGXCreateApplication`). `WindowServer` accepts the first check-in of a root process from the program name `loginwindow`. `fwprep` installs the session program under this name for that reason. Without the check-in, `WindowServer` logs `no valid LS session yet` and `WSOrderWinsAndPanels: error retrieving front process`. Each window of the normal level and the menu bar then stay hidden.
6. It calls `SLSPersistenceWillLaunchASNsWithCompletionHandler` with an empty list. Without this call, `talagentd` logs `Blocking app contact` and each AppKit application waits in `finishLaunching`.
7. It opens the login keychain of the user with `SecKeychainLogin` of the Security framework, as the user. The call makes `Library/Keychains/login.keychain-db` if the user has none, makes it the default keychain and unlocks it. The password is the one that `fwprep` gives the user, which is the same as the name. Without this step the user has no keychain, and a program that stores a password or a bookmark shows the dialog "Keychain Not Found". The log line is `tuxintosh-session: the login keychain is open`.
8. It starts the Dock, the Finder and the wallpaper agent with a kickstart.
9. It puts the Finder in front with `SLPSSetFrontProcess`. It finds the Finder as the owner of the window with the desktop icons (level -2147483603). Without this step, `WindowServer` has no front application at the login and gives the place to the first agent that asks (`TextInputMenuAgent`). The Finder then has no menu bar, its windows stay inactive, and the keys do not reach it. The session report prints the front application.

## Checking the display transport

If Finder and WindowServer are running but the window stays black, check the panel's presentation backend. The NVIDIA XWayland launchers default to `xcb_glx` at 72 Hz. Remove any forced `QT_XCB_GL_INTEGRATION=xcb_egl` or `TUX_PANEL_EGL=1` for the next launch. GLX retains GPU frame import and Metal acceleration. A successful offscreen EGL check, a live panel link and swap counts alone cannot confirm a visible desktop. Check the actual window after startup and again after the desktop is idle.

On the Intel ANV/Mesa XWayland path, the launcher uses the same paced shared transport (`TUX_PANEL_SHARED`, `TUX_PANEL_PAIR`, `TUX_PANEL_HOST_IMMEDIATE`) with `vblank_mode=0` and enables GPU panel import (`TUX_PANEL_GPU`, `TUX_PANEL_FLUSH`). Look for `Tuxintosh display GPU import active` in the shell, `gpu-host: panel: first GPU copy completed` in the GPU host, and `Tuxintosh direct texel fetch active` when the window matches the panel size at 1×. Mesa submits a GL fence on `glFlush`, so keep `TUX_PANEL_FLUSH=1` (the default with Intel GPU import). These lines confirm the first successful frame; individual frames can still use the CPU path.

On the 72 Hz NVIDIA XWayland path, look for `Tuxintosh display GPU import active` in the shell and `gpu-host: panel: first GPU copy completed` in the GPU host. For a primary 1920 × 1080 display at 1×, `Tuxintosh direct texel fetch active` means the panel shader reads the imported buffer directly. These lines confirm the first successful frame. Individual frames can still use the CPU path.

The kernel requests a GPU copy of the exact completed BGRA8 IOSurface on the primary head. Reims checks the surface, generation and outstanding writers, copies the texture into one of two dedicated buffers and waits for completion before exporting a file descriptor. The shell checks its device and allocation and fences the GL read before returning the slot. On a scaled view it can transfer the buffer into a texture for filtering. The second monitor keeps the existing display transport. Apps, screenshots and other CPU readers keep access to the original surface.

For comparison, set `TUX_PANEL_GPU=0` for one launch to keep the shared CPU path. Use `TUX_PANEL_SKIP_TEXEL=1` to test the intermediate texture upload or `TUX_PANEL_FLUSH=0` to compare submission timing. An outstanding writer (export status 10) can trigger a readback for that frame. An import failure requests a full CPU picture even if the desktop is stationary. A reconnect uses the compatible path so it cannot reuse a buffer held by a previous client.

On the accelerated NVIDIA XWayland path at 72 Hz the panel can exchange completed BGRX pictures through a sealed, read-only view of a Linux memory file. Successful negotiation logs `Tuxintosh shared display transport ready`. Each monitor has two slots of up to 1920 × 1080 × 4 bytes each. The kernel still controls the desktop refresh clock.

While a large picture is on screen the Qt image retains its page. The kernel captures the next picture into a free page and computes damage against the previous snapshot. Each release names a slot and sequence on that connection. A later socket cannot inherit a release from an old image. Small patches detach a read-only image on the first write. Both slots busy, an oversized picture, setup failure or an older server all select the original socket payload. CPU access and captures still use the same picture.

For a comparison, set `TUX_PANEL_PAIR=0` for one launcher invocation to use the previous single slot, or `TUX_PANEL_SHARED=0` to use sockets only. Compare application throughput and desktop swap intervals separately. Neither switch changes resolution, application rendering or refresh rate. Run `tests/panel_receive.sh` for the isolated transport checks, including a retained image through disconnect.

Run `tests/panel_receive.sh` to exercise Qt with buffered, direct and shared updates in isolation, including the GPU control messages. From the repository root, build `tests/panel_shared.cpp` and `tests/panel_damage.cpp` separately with `c++ -std=c++20 -O2 -pthread` and run each result with assertions enabled. These use synthetic pixels and require no guest. Confirm actual GPU import with the runtime logs above.

For a pixel check, build `tests/panel_texel.cpp` with C++20, `-lEGL -lGL` and run the binary from the repository root. This requires an EGL desktop GL context with enough texture buffer capacity for 1080p. It reads the shaders from `shell/GpuPanel.cpp`, renders two synthetic patterns offscreen and checks every output pixel for channel order, alpha, row orientation and offset handling. It never reads a desktop image.

## What the kernel needed

These kernel behaviors came from the desktop work:

- The `Quarantine` policy of `__mac_syscall`. Call 0xb5 sets the responsible process, and call 0xb4 reads it. `xpcproxy` uses call 0xb5 before it starts the XPC service of an application. Without it, `launchd` logs `Failed to setup responsibility: 93`.
- The pointer. The panel normally sends an absolute position and button mask using `IDPR`. During a focused F6 handoff, a compatible kernel can also accept signed movement through `IDRM`. The panel first queries support over `IDBX` and waits for an acknowledgement. XInput supplies movement and buttons in order. A Linux window with an active mouse lock takes priority until it releases the lock. Set `TUX_ABSOLUTE_MOUSE=1` for a single launch to compare the two paths.
- The core dump limit. `kernel/main.cpp` sets it to 1 byte on x86_64. A guest crash started `systemd-coredump`, and `launchd` waited in `wait4` for 14 seconds for each crashed child. `coredumpctl list` shows whether dumps of `ikernel` appear again.
- The page size. `hw.pagesize`, `hw.pagesize32` and the Mach call `host_page_size` gave 16384, the value of iDroid for arm64. They give `vm::kPage` now, 4096 on x86_64. With 16384, the LLVM code in `CVMCompiler` rounded an `munmap` to 16 KiB and removed the last page of another file mapping. `CVMCompiler` then stopped with signal 11, `iconservicesagent` waited for it without end, and each program that drew a composed icon waited too (Terminal at its start, the Finder for its folder icons).
- The process list. `proc_info` call 1 (`proc_listpids`) gave the caller alone for each list type. It gives the process table now, by type: all, by parent, by process group, by user. Terminal lists the children of a process and then theirs. With itself as its own child, it called itself until its stack ended.
- The click count. `mouse_from_host` in `kernel/iokit.cpp` gives the pointer event one button event (`kIOHIDEventTypeButton`) as a child for each button that went down or up, as a mouse driver of macOS does. The HID plugin `IOHIDNXEventTranslatorSessionFilter` counts the clicks from these children. With the button mask alone, each mouse event had the click count 0. The Finder then selected no icon in a window and opened nothing on a double click, while buttons, menus and the sidebar worked.
- The range of the nano allocator. libmalloc maps its nano regions at the fixed address `0x600000000000`, 512 MiB each. `kernel/vm.h` has this range as a third guest range (`kNanoLo` to `kNanoHi`), and `map_anon` in `kernel/vm.cpp` maps a region there. Before, each fixed address outside the two guest ranges got `KERN_NO_SPACE`, and each process wrote `malloc: nano zone abandoned due to inability to reserve vm space` to a terminal. `useractivityd` stopped with signal 4 at each start before this change, and it does not stop after it.
- The surface of the video decoder. `VTDecoderXPCService` asks for a 10-bit surface of 3840x2160 (`x420`) whose plane sizes end after the total size that it gives. `layout_at` in `kernel/iosurface.cpp` refused it, and the service asked again about 1500 times each second. A total size must now hold the rows of each plane, not the plane size that the creator gave. A refused surface also logs its planes now.
- The wheel. `input_from_host` in `kernel/iokit.cpp` sends the scroll event of the wheel to the pointer service on x86_64. iDroid sends it to the consumer control service first, and the Intel registry has one. A scroll event from that service has no effect on a window.
- The text of `sendto`. With `--log trap`, `kernel/bsd_net.cpp` logs the text of each short `sendto` message as `sendto fd N: ...`. A program that writes its errors with `os_log_simple` sends them to the system log this way, and `OS_ACTIVITY_DT_MODE` does not show them.

## The network of the guest

The sockets of the guest are sockets of the host, and the guest sees the IPv4 address of the host on `en0`. A connection by address always worked.
A name resolves only after `configd` has a network service with DNS servers. Nothing in the guest gets one from DHCP, so two parts give it one:

- `kernel/arch/x86_64/hostnet.cpp` writes the address, the mask, the router and the DNS servers of the host to `Library/Application Support/Apfelkern/host-network` of the root when `ikernel` starts. It leaves out a server on a loopback address, which is the resolver of the host itself (`127.0.0.53` of systemd-resolved), and takes the servers of `/run/systemd/resolve/resolv.conf`. The file is not in `/var/run`, because macOS empties that folder at boot.
- `guest/session/network.c` gives these values to `configd` as the keys `State:/Network/Service/dev.apfelkern.en0/IPv4` and `.../DNS`. The session program calls it once at the login, while it is root.

To make sure that it works, read the session log (`tuxintosh-session: network: en0 has the address of the host and 2 DNS servers`), look at `private/var/run/resolv.conf` of the root, which `configd` writes with the servers, and run `curl -I https://example.com` in Terminal of the guest.

Limits: the file is written once at the start of the kernel, so a change of the network of the host needs a new boot. Only IPv4 servers are taken. `ping` fails with `socket: Protocol not supported`, because the kernel has no ICMP socket.

## The shared clipboard

The clipboard shares plain text between the host and the guest, up to 1 MiB.
The guest side is `guest/session/clipboard.c`. The session program starts itself a second time with `--clipboard HOME`, and that process reads and sets the general pasteboard (`NSPasteboard`) through the Objective-C runtime.
The host side is `shell/ClipboardShare.cpp` in the window.
The two sides use two files in `Users/darwin/Library/Caches/Apfelkern` of the root: `to-guest` and `to-host`. A writer makes the file under the name with `.part` first and then renames it. The reader deletes the file.

To test the guest side with `scripts/boot.sh` and no window:

1. Boot with `--log trap --only loginwindow`. The log has the line `tuxintosh-session: clipboard: sharing through ...`.
2. Write a text to `to-guest.part` in that folder of the root and rename it to `to-guest`. The guest deletes the file in less than one second.
3. Run `pbpaste` in Terminal of the guest. It prints the text.
4. Run `echo text | pbcopy` in Terminal of the guest. The file `to-host` appears in the folder with that text.

The window deletes `to-host` after it reads it. On Wayland, a program can set the clipboard only while its window has the focus, so a text from the guest reaches the host clipboard while the user works in the window.

## A large application: Google Chrome

Google Chrome 159 runs in the guest. It shows its window and loads a page over HTTPS.
The guest cannot open a disk image. `fwprep app -root work/root-intel IMAGE.dmg` reads the image on the host and puts each application of it into `Applications` of the root. The window runs this command when the user drops a `.dmg` on it.
`open -a 'Google Chrome'` finds the application after the next start of the system. If it does not find an application that is new, use the path: `open '/Applications/Google Chrome.app'`.

The window writes the log of the kernel to `work/boot/boot.log`, as `scripts/boot.sh` does. The tools of `scripts/dev` read that file.
The release build of Chrome prints no text for a failed check. It stops at one address with signal 5 for each of them. To find the check, disassemble the code before each return address of the backtrace and read the strings that it loads. The file name and the text of the check are among them.
The name filter of the log (`--only`) takes exact program names. The helper processes of Chrome have their own names, for example `Google Chrome Helper (Aperitif Renderer)`. Name each one. The folder `Helpers` of the framework lists them.

Chrome found these faults in the kernel:

- `clonefile` on a folder used about 80 KiB of stack for each folder level. A worker thread of the guest has a small stack, and the kernel process stopped with signal 11 and no report. The buffers are on the heap now.
- PartitionAlloc reserves 32 GiB with `mmap` and a hint that is a multiple of 32 GiB. It accepts another address only with the same alignment. Each process reserves several such blocks, and the low guest range (92 GiB) cannot hold them. `vm.h` has a second range for them, from 1 TiB to 5 TiB (`kBigLo`). An anonymous `mmap` of 1 GiB or more with no fixed address gets its place there, at the hinted address if that is free.
- A block of 16 GiB that did not fit the default range went into the heap range and filled it. Each `vm_allocate` with a heap tag then failed with `KERN_NO_SPACE`, and CoreServicesStore raised an exception in the main process.
- A memory entry kept no protection. Chrome tests a read-only handle with a `mach_vm_map` that asks for write access, and it expects `KERN_INVALID_RIGHT`. The port of an entry made without `VM_PROT_WRITE` now carries a mark (`kEntryNoWrite` in `memobj.h`).
- `getrlimit` gave the Linux value for "no limit" (all bits set). The Darwin value is 2^63 - 1.
- `thread_selfusage` returned 0. `clock_gettime` of libsystem with `CLOCK_THREAD_CPUTIME_ID` takes 0 as an error.
- `mach_port_peek` was missing.
- A message that moves the last send right of the task port (`MOVE_SEND` of `mach_task_self`) removed the name from the task. Each later call through `mach_task_self` failed with `MACH_SEND_INVALID_DEST` ("invalid dest (no such name)" in the log with `--log missing`). The name keeps its last reference now.

An uncaught Objective-C exception on a dispatch queue ends with signal 11 in `_Unwind_RaiseException` of libunwind, not with a clean abort. The unwind entry of `_dispatch_client_callout` in the cache has no usable personality pointer. The fault is a sign of the exception. Look for the cause of the exception in the frames above `objc_exception_throw`.
`thread_info` on a thread port is not written. Chrome calls it and continues without it.

## A large application: Xcode

Xcode 26.6 starts in the guest and passes its license step. It then shows the page with the components to install.
Xcode comes as a `.xip` archive. `fwprep app -root work/root-intel Xcode.xip` unpacks it on the host into `Applications` of the root.
The user `darwin` has the password `darwin` and is a member of the group `admin`. `fwprep intel -session` adds the user to the group. Without the group, the password dialog of an installer refuses the password.

The license step uses these programs, in this order:

1. Xcode asks `authd` for the right `com.apple.dt.Xcode.LicenseAgreementXPCServiceRights`. `SecurityAgent` shows the password dialog.
2. Xcode sends the result to the XPC service `com.apple.dt.Xcode.LicenseAgreementXPCService`. The service is in `DVTSystemPrerequisitesUI.framework` of Xcode and runs as `root` (the key `_RoleAccount` of its `Info.plist`).
3. `launchd` starts `xpcproxy` for the service. `xpcproxy` asks `xpcroleaccountd` for a safe copy of the service.
4. `xpcroleaccountd` copies the service into `/private/var/db/com.apple.xpc.roleaccountd.staging/exec` and answers with the path.
5. `xpcproxy` starts the copy. The service writes `/Library/Preferences/com.apple.dt.Xcode.plist`.

To see why an XPC service does not start, ask `launchd` in the guest: `launchctl print pid/$(pgrep -x Xcode)/SERVICE`. The line `last exit code` gave `78: EX_CONFIG` here, which is the exit status of `xpcproxy`.
A password dialog that stays on the screen with gray fields after "OK" does not mean that the password is wrong. The authorization was complete, and the step after it did not answer.

Xcode found these faults in the kernel:

- The kernel did not know the storage class of a folder. `xpcroleaccountd` uses its staging folder only with the class `RoleAccountStaging` (`rootless_check_trusted_class` of libsystem_sandbox), and it answered `xpcproxy` with error 1. `fwprep intel` now writes the classes of `rootless.conf`, and `kernel/arch/x86_64/rootless.cpp` answers the question.
- An exec in place (`posix_spawn` with `POSIX_SPAWN_SETEXEC`) kept the idle work threads of the old program. `xpcproxy` has one after its question to `xpcroleaccountd`. The first request of the new program woke that thread, and it wrote to its stack, which the exec unmapped. The log showed `host fault signal 11` with `park_worker` in the host frames.
- A path call with a null path stopped the kernel process in `strlen`. Xcode calls `statfs64` with a null path. The answer is `EFAULT` now.

## Known state of the picture

The picture shows the menu bar of the Finder, the Sonoma wallpaper, the desktop with the icon of the disk, the Dock with the icons of its applications and the Trash, and the pointer.
The Finder is the front application after the login. It opens the windows of its last run again.
A click on the Trash opens the Finder window of the Trash. Command-N opens a new window, and the menus open.
A click on a place in the sidebar shows its folder. The window of the disk lists the folders of the root with their icons.
A click on Terminal in the Dock starts Terminal. It becomes the front application, `zsh` shows its prompt, and typed commands run.

Command-Shift-N makes a new folder, and the typed name becomes its name on disk. Return on a selected item renames it. The right mouse button opens the context menu, and the wheel scrolls a window.
A click on an icon inside a Finder window selects it, and a double click opens it. A double click on the disk icon of the desktop opens its window.
`Bluetooth Setup Assistant` started some time after the login in the boots before the nano range and the decoder surface were fixed. It did not start in three boots after both fixes. Which of the two fixes stopped it is not known.
The Dock tiles move when an application starts, so take a picture before you aim a click at the Dock.

A new Finder window shows the home folder. `fwprep intel -session` sets `NewWindowTarget` to `PfHm` in the Finder preferences of the user if the user chose no target. The default of the Finder is "Recents", which shows "Loading" without end, because the Spotlight services do not exist (`com.apple.metadata.mds`, `com.apple.spotlight.IndexAgent`). The place "Recents" in the sidebar still does that, and so does a search in a Finder window (Command-F). The search field and its scope bar work, but no result arrives.
The wallpaper is a picture file. `fwprep intel -session` writes the choice into the store of `WallpaperAgent` (`Library/Application Support/com.apple.wallpaper/Store/Index.plist` of the user) if the store is missing or holds the choice `default`. The form is the one that System Settings writes for "Add Photo": the provider `com.apple.wallpaper.choice.image`, an empty `Files` list, a `Configuration` plist with `type` `imageFile` and the URL, and `EncodedOptionValues` as a plist with an empty `values` dictionary. With a URL in `Files` or `$null` for `EncodedOptionValues`, the image extension fails with "The data couldn't be read because it is missing".
The other wallpapers of macOS 26 leave the desktop white. The default is an aerial video, and its extension logs media errors (`(Fig) signalled err=-1`). The dynamic wallpapers (Tahoe, Sequoia, Sonoma, Macintosh) draw with Metal and fail with `SequoiaRenderer.Error`, because the guest has no Metal device. Their thumbnails in System Settings are black.
System Settings starts and its Wallpaper pane works. "Add Photo", "Choose File" opens a file dialog.
The Finder service "Set Desktop Picture" fails with "could not be opened because it is damaged or incomplete". AppleScript from Terminal to the Finder fails with error -1743 (not authorized).
A click on the wallpaper moves the windows to the side and shows a tip ("Click Wallpaper to Show Desktop Items"). This is a function of macOS.

The guest keeps icon caches in the root. Icons that a broken boot rendered stay blank in later boots, also after the cause is fixed. If icons are blank after a fix, delete these files and boot again: the files in `Library/Caches/com.apple.iconservices.store`, the files in `C/com.apple.iconservices` under `private/var/folders`, and the file `C/com.apple.dock.iconcache` in the same place. The last one is the cache of the Dock for its own tiles. The Dock does not read the Finder application again while it has that file, so the Finder tile stayed empty when all other icons were correct.

`coreaudiod` stopped with signal 4 at its start in most boots. The instruction is the deliberate stop in `_xpc_api_misuse` of libxpc: the Bluetooth audio driver plug-in (`BTAudioHALPlugin.driver`) sent a message on a connection that it did not have, because `bluetoothd` does not run. `fwprep intel -session` moves that plug-in to the folder `HAL (disabled by Apfelkern)` beside the plug-in folder (`tools/fwprep/intel_hardware.go`). `coreaudiod` then makes no lookup of `com.apple.BTAudioHALPlugin.xpc`, where it made more than 1000 in one boot before. Two boots after the change had no guest crash.
An "illegal instruction" in the log is not always a missing processor feature. Name the address with `scripts/sym.py` first.
`audioaccessoryd` stopped once with signal 4 at its start before that change. Its cause is not known.
`fwprep intel -session` removes the job `dev.idroid.macos.desktop` from the job cache and deletes its files. The macOS preparation of iDroid (`tools/fwprep/macos.go`) installs it: a `ruby` program that draws a backdrop for a phone panel. Its window had a size of 0x0 in this root, and it was a second application with a mark in the Dock.
