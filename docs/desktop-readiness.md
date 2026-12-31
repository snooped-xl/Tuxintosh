# Desktop readiness

**Estimated DE readiness · 75%**

The score estimates how well Tuxintosh works as a daily Linux desktop environment (DE) on the development system. It draws on hands-on use and targeted tests. For example, a working two-monitor desktop earns credit today, even while live cable changes and mixed scaling remain open.

## Usability by area

| Area | Estimate | What works today | What still needs work or verification |
| --- | ---: | --- | --- |
| [Standalone session](session.md) | 90% | Starting Tuxintosh directly from the login screen and using it as the desktop | Lock and unlock, power controls and repeated clean logouts |
| [Linux app integration](../desktop/README.md) | 85% | Launching apps from Spotlight and using independent Mac windows and tray menus | Focus changes, child dialogs and fullscreen transitions across more apps |
| [Multiple monitors](session.md#monitor-selection) | 80% | Two matching displays side by side with automatic layout checks | Mixed scaling, unplugging a screen and moving windows back safely |
| [Performance and memory](../desktop/README.md#memory-under-load) | 80% | GPU acceleration and reduced memory use. Desktop services survived simulated memory pressure | Sustained performance and service continuity under real heavy workloads |
| Desktop tools | 85% | Finder file operations, Spotlight search, Mission Control and Apple screenshot shortcuts | Drag-and-drop, file pickers and clipboard transfers in both directions |
| Application compatibility | 70% | Opening native Mac apps, browsing, editing documents and launching games | More installers, sustained gameplay, Apple Account sign-in and iCloud sync |
| [Graphics and visual accuracy](../graphics/) | 65% | Metal rendering through Vulkan and GPU desktop compositing | Missing shaders, transparency and consistent Liquid Glass effects |
| [Stability and recovery](session.md#recovery) | 70% | Supervised restarts, a recovery menu and single-display safe mode | Full workdays, sleep and resume, and recovery with unsaved documents |
| Multimedia and streaming | 65% | Audio playback, microphone input, Apple toolbar and QuickTime screen recording, [local H.264 playback and isolated window audio tests](../desktop/guest/README.md#capture-checks) | Consistent frame pacing, real remote playback, shared app audio in a live session, cameras and device switching |
| [Installation and portability](../README.md#build-and-install) | 60% | A source build, setup assistant and optional session installer | Independent clean installs, upgrades, rollback and wider hardware support |

The ten estimates total **750 points out of 1,000**. Each area carries the same weight. The percentage describes desktop usability on the tested setup. It cannot predict whether a particular app will run or how much engineering time remains.

## How to score a change

Rate each area in five-point steps using the nearest descriptions below. Use intermediate values when some tasks are more dependable than others.

| Score | Experience |
| ---: | --- |
| 0% | The task is unavailable. |
| 25% | A prototype demonstrates part of the task. |
| 50% | The main task works in a controlled setup with frequent manual help. |
| 75% | The main task is useful day to day. Some workflows need workarounds. |
| 90% | Routine use is dependable on the development system. A few gaps remain. |
| 100% | The full workflow passes repeatedly across supported configurations, including recovery from common failures. |

1. Record the task that improved or regressed, the test setup and any workaround still needed. Identify simulated results explicitly. A build alone earns no increase.
2. Adjust only the affected areas. Lower a rating when a regression makes everyday use harder.
3. Average the ten ratings and round to the nearest whole percent, rounding halves up. Update this page, the [README](../README.md) and the [progress bar](images/desktop-readiness.svg), including its accessible label. The fill width is 224 pixels times the displayed percentage divided by 100.

## Verification checklist

**8 of 16 milestones demonstrated.** The previous score counted only completed milestones. This checklist preserves that stricter record. Check a milestone when the entire workflow has been demonstrated on the development system. Reopen it after a regression. The count is independent of the usability estimate.

### Demonstrated

- [x] **Fullscreen startup.** Launch the desktop from the Linux application menu and request guest shutdown by closing its window.
- [x] **GPU desktop.** Present the 1080p Mac desktop at a 72 Hz target with Metal work running through Vulkan on an RTX 2070.
- [x] **Mac applications.** Open native Mac applications, switch between them and reopen a saved document after restart.
- [x] **Audio output.** Route guest audio to the Linux sound server.
- [x] **Linux application discovery.** Find a Linux desktop entry in Apple's Spotlight and launch it. Sober was launched this way.
- [x] **Independent windows.** Display Linux Wayland and X11 applications in AppKit windows. Kitty and Sober have both been displayed. Sober and the Mac Roblox client ran side by side with working navigation and resizing.
- [x] **Live Linux files.** Copy, rename and duplicate files in Finder. Move a file to Trash and undo the move in the Linux home.
- [x] **File search.** Find Mac and Linux documents through the Spotlight interface. Confirm that Linux additions, renames and deletions reach the guest index and that Linux file indexing can be switched off.

### Still needed

- [ ] **Repeatable installation.** Verify the complete build, install, update and rollback from a clean checkout on another machine.
- [ ] **Window management.** Pass a repeatable test of multiple windows, child dialogs, menus, focus, minimization, full screen and restoration across Mac and Linux apps.
- [ ] **Input and games.** Verify relative mouse movement, keyboard handoff, controller input, focus loss and sustained gameplay in representative games.
- [ ] **Displays.** Two matching displays can start side by side. Verify scaling changes and live hotplug without losing windows or input.
- [ ] **Cross-app workflows.** Support clipboard and drag-and-drop for text, images and files in both directions, including file pickers.
- [ ] **Calls and sharing.** Verify a complete call with microphone, camera and screen sharing, including permission and device changes.
- [ ] **Daily stability.** Complete two full work sessions with bounded memory and disk usage. Verify sleep, resume, crash recovery and shutdown without document loss.
- [ ] **Standalone login.** The [separate login](session.md) now includes startup, recovery and sign-out. Full qualification still requires system notifications, power controls, lock and unlock, and repeatable clean logout.
