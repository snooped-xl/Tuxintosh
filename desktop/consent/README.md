# Optional Linux authentication handoff

Linux authenticates the user. The Mac side only asks whether to continue on the Linux desktop and releases input capture. No credential belongs in the guest. The wrapper does not inspect terminal input, stdout, the prompt argument or command line of sudo. The Linux GUI program replaces the wrapper with exec, retaining sudo's existing descriptors. There is no credential handler, password transport, policy change or automatic approval in Tuxintosh.

## Private build

From the repository root, run `TUX_BUILD_CONSENT=1 desktop/build-host`. Set `TUX_CONSENT=1` at launch to opt in. The build downloads one pinned Ubuntu Noble amd64 package using APT, checks the configured package index and SHA-256 pins for the package, executable and copyright, then extracts only those two files. It never installs a system package or runs a package script. The build stages the following files together under `build/metal/bin/consent/`.

* `linux-consent` is the unprivileged handoff.
* `gnome-ssh-askpass` is the exact OpenSSH GTK3 helper from Ubuntu's `ssh-askpass-gnome` version `1:9.6p1-3ubuntu13.20`. Keep mode 0500 or 0555. The handoff checks its size, owner, permissions and SHA-256 on the open descriptor before executing it.
* `gnome-ssh-askpass.copyright` carries the Ubuntu package's licensing information.

The helper is intentionally pinned. Review a replacement and update both the preparation script and executable pin before changing versions. A missing or changed file disables the handoff. The GCR agent interfaces and KWallet-backed helpers are not used.

## Manager integration

1. With the unchanged host environment, check that `linux-consent --available` exits zero. It verifies the package, absence of an existing configured askpass, and an OS-owned Wayland compositor for the real user. It opens no dialog.
2. Enable only for explicitly opted-in managed GUI app launches. Preserve existing askpass settings. Leave terminal launches, normal terminal sudo, desktop authentication agents and Polkit alone. Retain the original host display label when preparing the nested app environment.
3. Set `SUDO_ASKPASS` to the absolute handoff path, `TUXINTOSH_CONSENT_WAYLAND` to the original host Wayland socket name, and `TUXINTOSH_CONSENT_DIR` to the real private guest LinuxFiles mailbox. This directory must be mode 0700 with its normal guest ownership mapping. Do not set these globally.
4. When sudo itself requests a GUI helper, a non-root child checks its parent, creates a fresh notice and waits for at most 45 seconds. The fixed notice filename is `consent-<32 lowercase hexadecimal digits>.request`. Its entire body is `sudo-askpass-v1\n`. No command, app-supplied text or executable path appears there.
5. Display a native informational Mac alert. Cancel by default. Only on explicit Continue release F6 capture and return to the Linux desktop. Atomically write a regular, mode 0600 file with the same basename ending in `.reply`. Its entire contents should be `yes\n` or `no\n`. Leave the request in place. The wrapper cleans up both files. Timeout, deletion, a malformed or linked reply, an unexpected user or a changed parent cancels the handoff. The private mailbox carries only consent. Its reply never grants administrative rights.
6. Before handoff the wrapper authenticates the local compositor peer and passes the already connected socket to GTK with a minimal fresh environment. There is no nested display fallback. The system helper is invoked with a fixed prompt. On Linux, sudo may select askpass for an explicit GUI request or when no terminal exists. The program does nothing unless the parent is a privileged sudo process and the child is unprivileged.

The isolated tests cover the notice, restrictions, timeout, environment and package identity. They never invoke sudo or an authentication agent, enter credentials or assert successful authentication. The live preflight checks only the local helper and display.

## Upstream references

The [sudo askpass implementation](https://github.com/sudo-project/sudo/blob/SUDO_1_9_15p5/src/tgetpass.c) explains the unprivileged child and direct exec contract. The [OpenSSH GTK3 helper](https://github.com/openssh/openssh-portable/blob/V_9_6_P1/contrib/gnome-ssh-askpass3.c) implements the host dialog. Ubuntu's exact binary and package pins are in `prepare-host-helper`.
