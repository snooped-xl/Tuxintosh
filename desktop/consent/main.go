// SPDX-License-Identifier: GPL-3.0-or-later
// A GUI handoff for a managed Linux app's existing sudo askpass request.
// No privilege, terminal handling, input, stdout handling or credential IPC.
package main

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"io"
	"os"
	"os/signal"
	"path/filepath"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"syscall"

	"golang.org/x/sys/unix"
)

const helperDigest = "55df6a82f7a141592e3dc0f19d460f511850445317c524cc069cedc1851787c9"
const helperSize = 18584
const prompt = "Linux administrator access (sudo)\nOnly continue if you requested this action."

func unprivileged() bool {
	r, e, s := unix.Getresuid()
	gr, ge, gs := unix.Getresgid()
	return r > 0 && r == e && r == s && gr > 0 && gr == ge && gr == gs
}

func verifiedHelper(filename string) (*os.File, error) {
	fd, err := unix.Openat2(unix.AT_FDCWD, filename, &unix.OpenHow{Flags: unix.O_RDONLY | unix.O_CLOEXEC | unix.O_NOFOLLOW | unix.O_NONBLOCK, Resolve: unix.RESOLVE_NO_SYMLINKS | unix.RESOLVE_NO_MAGICLINKS})
	if err != nil {
		return nil, err
	}
	file := os.NewFile(uintptr(fd), "os-gui-helper")
	var st unix.Stat_t
	var disk unix.Statfs_t
	if unix.Fstat(fd, &st) != nil || st.Mode&unix.S_IFMT != unix.S_IFREG || st.Nlink != 1 ||
		(st.Uid != 0 && st.Uid != uint32(os.Getuid())) || st.Mode&07022 != 0 || st.Size != helperSize ||
		unix.Fstatfs(fd, &disk) != nil || disk.Flags&unix.ST_NOEXEC != 0 ||
		unix.Faccessat2(fd, "", unix.X_OK, unix.AT_EMPTY_PATH|unix.AT_EACCESS) != nil {
		file.Close()
		return nil, unix.EPERM
	}
	h := sha256.New()
	size, err := io.Copy(h, io.LimitReader(file, helperSize+1))
	if err != nil || size != helperSize || hex.EncodeToString(h.Sum(nil)) != helperDigest {
		file.Close()
		return nil, unix.EPERM
	}
	return file, nil
}

// A private nested display is not an authentication surface. Connect only
// to a standard socket on this user's original runtime directory, verify
// the Linux peer, then let GTK inherit the connected Wayland fd directly.
var waylandName = regexp.MustCompile(`^wayland-[0-9]{1,3}$`)

func realDisplay(name string) (int, error) {
	if !waylandName.MatchString(name) {
		return -1, unix.EINVAL
	}
	dir := "/run/user/" + strconv.Itoa(os.Getuid())
	rt, err := privateDir(dir)
	if err != nil {
		return -1, err
	}
	defer unix.Close(rt)
	var st unix.Stat_t
	if unix.Fstatat(rt, name, &st, unix.AT_SYMLINK_NOFOLLOW) != nil || st.Mode&unix.S_IFMT != unix.S_IFSOCK || st.Uid != uint32(os.Getuid()) {
		return -1, unix.EPERM
	}
	fd, err := unix.Socket(unix.AF_UNIX, unix.SOCK_STREAM|unix.SOCK_CLOEXEC|unix.SOCK_NONBLOCK, 0)
	if err != nil {
		return -1, err
	}
	if unix.Connect(fd, &unix.SockaddrUnix{Name: dir + "/" + name}) != nil || unix.SetNonblock(fd, false) != nil {
		unix.Close(fd)
		return -1, unix.ECONNREFUSED
	}
	peer, err := unix.GetsockoptUcred(fd, unix.SOL_SOCKET, unix.SO_PEERCRED)
	if err != nil || peer.Uid != uint32(os.Getuid()) || peer.Pid < 2 || !systemCompositor(int(peer.Pid)) {
		unix.Close(fd)
		return -1, unix.EPERM
	}
	return fd, nil
}
func systemCompositor(pid int) bool {
	ref := "/proc/" + strconv.Itoa(pid) + "/exe"
	binary, err := os.Readlink(ref)
	if err != nil {
		return false
	}
	switch binary {
	case "/usr/bin/cosmic-comp", "/usr/bin/gnome-shell", "/usr/bin/kwin_wayland", "/usr/bin/sway":
	default:
		return false
	}
	var a, b unix.Stat_t
	return unix.Stat(ref, &a) == nil && unix.Lstat(binary, &b) == nil && a.Dev == b.Dev && a.Ino == b.Ino &&
		b.Mode&unix.S_IFMT == unix.S_IFREG && b.Uid == 0 && b.Mode&0022 == 0
}

func builtinAskpass(lines string) bool {
	for _, line := range strings.Split(lines, "\n") {
		content, _, _ := strings.Cut(line, "#")
		words := strings.Fields(strings.ToLower(content))
		if len(words) == 0 {
			continue
		}
		if strings.HasSuffix(strings.TrimSpace(content), "\\") || strings.HasPrefix(words[0], "@") ||
			(words[0] == "path" && len(words) > 1 && words[1] == "askpass") {
			return true
		}
	}
	return false
}
func eligible() bool {
	if _, ok := os.LookupEnv("SUDO_ASKPASS"); ok {
		return false
	}
	config, err := os.ReadFile("/etc/sudo.conf")
	if err != nil && !os.IsNotExist(err) {
		return false
	}
	if builtinAskpass(string(config)) {
		return false
	}
	fd, err := realDisplay(os.Getenv("WAYLAND_DISPLAY"))
	if err != nil {
		return false
	}
	unix.Close(fd)
	return true
}

// Check Linux kernel identity metadata, never arguments, the requested
// command or prompt. Linux normally denies unprivileged readlink on a
// setuid parent's executable. In that case require a root-owned process
// named sudo with the caller's (or root's) real uid and root effective uid.
func sudoStatus(status string, uid int) bool {
	name, ids := false, false
	for _, line := range strings.Split(status, "\n") {
		if strings.HasPrefix(line, "Name:") {
			name = strings.TrimSpace(line[5:]) == "sudo"
		}
		if strings.HasPrefix(line, "Uid:") {
			f := strings.Fields(line[4:])
			ids = len(f) == 4 && (f[0] == "0" || f[0] == strconv.Itoa(uid)) && f[1] == "0" && f[2] == "0"
		}
	}
	return name && ids
}
func sudoParent(pid int) bool {
	if pid < 2 || pid != os.Getppid() {
		return false
	}
	dir := "/proc/" + strconv.Itoa(pid)
	var proc, root, sudo unix.Stat_t
	var disk unix.Statfs_t
	if unix.Statfs(dir, &disk) != nil || disk.Type != unix.PROC_SUPER_MAGIC ||
		unix.Stat(dir, &root) != nil || root.Uid != 0 ||
		unix.Lstat("/usr/bin/sudo", &sudo) != nil || sudo.Mode&unix.S_IFMT != unix.S_IFREG ||
		sudo.Uid != 0 || sudo.Mode&04022 != 04000 {
		return false
	}
	status, err := os.ReadFile(dir + "/status")
	if err != nil || !sudoStatus(string(status), os.Getuid()) {
		return false
	}
	if err := unix.Stat(dir+"/exe", &proc); err == nil {
		return proc.Ino == sudo.Ino && proc.Dev == sudo.Dev
	} else {
		return err == unix.EACCES || err == unix.EPERM
	}
}

func guiEnv(fd, uid int) []string {
	return []string{
		"PATH=/usr/bin:/bin", "LANG=C.UTF-8", "GDK_BACKEND=wayland",
		"XDG_RUNTIME_DIR=/run/user/" + strconv.Itoa(uid),
		"WAYLAND_SOCKET=" + strconv.Itoa(fd), "XDG_SESSION_TYPE=wayland",
		"GSETTINGS_BACKEND=memory", "GTK_USE_PORTAL=0",
	}
}

func handoff() int {
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	if !unprivileged() {
		return 1
	}
	binary, err := os.Executable()
	if err != nil {
		return 1
	}
	helper, err := verifiedHelper(filepath.Join(filepath.Dir(binary), "gnome-ssh-askpass"))
	if err != nil {
		return 1
	}
	defer helper.Close()
	pid := os.Getppid()
	if !sudoParent(pid) {
		if len(os.Args) == 2 && os.Args[1] == "--available" && eligible() {
			return 0
		}
		return 1
	}
	session := os.Getenv("TUXINTOSH_CONSENT_DIR")
	display := os.Getenv("TUXINTOSH_CONSENT_WAYLAND")
	if !strings.HasSuffix(session, "/Library/Caches/Apfelkern/LinuxFiles") || !waylandName.MatchString(display) {
		return 1
	}
	dir, err := privateDir(session)
	if err != nil {
		return 1
	}
	defer unix.Close(dir)
	sig, stop := signal.NotifyContext(context.Background(), syscall.SIGINT, syscall.SIGTERM, syscall.SIGHUP)
	defer stop()
	ctx, cancel := context.WithTimeout(sig, consentWindow)
	defer cancel()
	if unix.Prctl(unix.PR_SET_PDEATHSIG, uintptr(syscall.SIGTERM), 0, 0, 0) != nil || !sudoParent(pid) {
		return 1
	}
	if !consent(ctx, dir) || !sudoParent(pid) {
		return 1
	}
	wayland, err := realDisplay(display)
	if err != nil {
		return 1
	}
	defer unix.Close(wayland)
	if ctx.Err() != nil || !sudoParent(pid) || wayland < 3 || helper.Fd() < 3 || unix.Chdir("/") != nil {
		return 1
	}
	if unix.Prctl(unix.PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != nil ||
		unix.CloseRange(3, ^uint(0), unix.CLOSE_RANGE_CLOEXEC) != nil {
		return 1
	}
	if _, err := unix.FcntlInt(uintptr(wayland), unix.F_SETFD, 0); err != nil {
		return 1
	}
	// No subprocess, pipe, password field or result parser. Linux's own
	// program replaces this process and talks directly to its sudo parent.
	_ = syscall.Exec("/proc/self/fd/"+strconv.Itoa(int(helper.Fd())), []string{"gnome-ssh-askpass", prompt}, guiEnv(wayland, os.Getuid()))
	return 1
}
func main() { os.Exit(handoff()) }
