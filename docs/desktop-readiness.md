# Desktop readiness

**8 of 16 milestones demonstrated · 50%**

The goal is a Linux desktop environment (DE) that can replace a regular desktop session for a full workday. Each milestone counts once. A check means the stated workflow has been demonstrated on the development system. A regression reopens it. The percentage measures completed milestones and gives no estimate of remaining engineering time or how many apps will run.

## Demonstrated

- [x] **Fullscreen startup.** Launch the desktop from the Linux application menu and request guest shutdown by closing its window.
- [x] **GPU desktop.** Present the 1080p Mac desktop at a 72 Hz target with Metal work running through Vulkan on an RTX 2070.
- [x] **Mac applications.** Open native Mac applications, switch between them and reopen a saved document after restart.
- [x] **Audio output.** Route guest audio to the Linux sound server.
- [x] **Linux application discovery.** Find a Linux desktop entry in Apple's Spotlight and launch it. Sober was launched this way.
- [x] **Independent windows.** Display Linux Wayland and X11 applications in AppKit windows. Kitty and Sober have both been displayed. Sober and the Mac Roblox client ran side by side with working navigation and resizing.
- [x] **Live Linux files.** Copy, rename and duplicate files in Finder. Move a file to Trash and undo the move in the Linux home.
- [x] **File search.** Find Mac and Linux documents through the Spotlight interface. Confirm that Linux additions, renames and deletions reach the guest index and that Linux file indexing can be switched off.

## Still needed

- [ ] **Repeatable installation.** Verify the complete build, install, update and rollback from a clean checkout on another machine.
- [ ] **Window management.** Pass a repeatable test of multiple windows, child dialogs, menus, focus, minimization, full screen and restoration across Mac and Linux apps.
- [ ] **Input and games.** Verify relative mouse movement, keyboard handoff, controller input, focus loss and sustained gameplay in representative games.
- [ ] **Displays.** Handle multiple monitors, scaling changes and display hotplug without losing windows or input.
- [ ] **Cross-app workflows.** Support clipboard and drag-and-drop for text, images and files in both directions, including file pickers.
- [ ] **Calls and sharing.** Verify a complete call with microphone, camera and screen sharing, including permission and device changes.
- [ ] **Daily stability.** Complete two full work sessions with bounded memory and disk usage. Verify sleep, resume, crash recovery and shutdown without document loss.
- [ ] **Standalone login.** Start from a Linux display manager, integrate system notifications and power controls, lock and unlock, then sign out cleanly. This is a later phase. The current app stays inside the existing Linux session.

## Updating the score

Keep this checklist and the [README](../README.md) together. Count checked items, divide by all 16 milestones and round to the nearest whole percent. Record the workflow that passed. A successful compile alone leaves the milestone open.
