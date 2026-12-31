// SPDX-License-Identifier: GPL-3.0-or-later
// linux-volume presents a single private Linux view for Finder and the indexer.
// "resolve" is the matching path broker for UI-initiated Linux file actions.
package main

import (
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"os/exec"
	"os/signal"
	"path"
	"strings"
	"syscall"
	"time"

	"github.com/hanwen/go-fuse/v2/fs"
	"github.com/hanwen/go-fuse/v2/fuse"
	"golang.org/x/sys/unix"
)

type fileInfo struct {
	Path   string `json:"path"`
	Kind   string `json:"kind"`
	Mode   uint32 `json:"mode"`
	UID    uint32 `json:"uid"`
	GID    uint32 `json:"gid"`
	Noexec bool   `json:"noexec"`
	Dev    uint64 `json:"dev"`
	Ino    uint64 `json:"ino"`
	Size   int64  `json:"size"`
	Mtime  int64  `json:"mtime_ns"`
	Ctime  int64  `json:"ctime_ns"`
}

func onNoexecFS(stat *unix.Statfs_t) bool { return stat.Flags&unix.ST_NOEXEC != 0 }
func (v *volume) describe(projected string) (*fileInfo, error) {
	resolved, o, err := v.resolve(projected)
	if err != nil {
		return nil, err
	}
	defer o.close()
	var disk unix.Statfs_t
	if err := unix.Fstatfs(o.fd, &disk); err != nil {
		return nil, err
	}
	kind := "file"
	if o.kind() == unix.S_IFDIR {
		kind = "directory"
	}
	st := o.st
	// An interactive action must operate on the same, still-attached object.
	canonical := path.Join(v.source, resolved)
	actual, err := os.Readlink(o.proc())
	if err != nil || canonical != actual {
		return nil, syscall.ESTALE
	}
	return &fileInfo{Path: canonical, Kind: kind, Mode: st.Mode & 07777, UID: st.Uid, GID: st.Gid,
		Noexec: onNoexecFS(&disk), Dev: st.Dev, Ino: st.Ino, Size: st.Size, Mtime: st.Mtim.Nano(), Ctime: st.Ctim.Nano()}, nil
}

func mountedBy(data []byte, mount, fsname string, uid int) bool {
	escaped := strings.NewReplacer("\\", "\\134", " ", "\\040", "\t", "\\011", "\n", "\\012").Replace(mount)
	owned := false
	for _, line := range strings.Split(string(data), "\n") {
		before, after, ok := strings.Cut(line, " - ")
		if !ok {
			continue
		}
		left := strings.Fields(before)
		right := strings.Fields(after)
		if len(left) < 5 || left[4] != escaped {
			continue
		}
		// Refuse stacked or bind mounts, unrelated daemons, other users,
		// and a different projection at a recycled path.
		if owned || left[3] != "/" || len(right) < 3 ||
			right[0] != "fuse.tuxlinux" || right[1] != fsname ||
			!strings.Contains(","+right[2]+",", fmt.Sprintf(",user_id=%d,", uid)) {
			return false
		}
		owned = true
	}
	return owned
}
func ownsMount(mount, fsname string) bool {
	data, err := os.ReadFile("/proc/self/mountinfo")
	return err == nil && mountedBy(data, mount, fsname, os.Getuid())
}
func detach(mount, fsname string) error {
	if !ownsMount(mount, fsname) {
		return nil
	}
	if err := exec.Command("/usr/bin/fusermount3", "-uz", "--", mount).Run(); err != nil {
		return err
	}
	if ownsMount(mount, fsname) {
		return syscall.EBUSY
	}
	return nil
}

// An uncatchable SIGKILL may leave a disconnected FUSE endpoint. Only the
// session owner may clean its *dead* daemon's mount. Never open the stale
// endpoint itself: it may return ENOTCONN, including for stat(2).
func detachDead(mount string, pid int) error {
	if pid <= 1 || pid > 2147483647 || !validPath(mount) || mount == "/" || path.Base(mount) != "view" ||
		!strings.HasPrefix(path.Base(path.Dir(mount)), "tux-") {
		return syscall.EINVAL
	}
	if err := privateDir(path.Dir(mount), false); err != nil {
		return err
	}
	if unix.Kill(pid, 0) != syscall.ESRCH {
		return syscall.EBUSY
	}
	return detach(mount, fmt.Sprintf("TuxintoshLinux-%d", pid))
}
func (v *volume) serve(mount, dir, socket string, parent int) error {
	if within(mount, dir) || within(dir, mount) {
		return syscall.EINVAL
	}
	if err := privateDir(mount, true); err != nil {
		return err
	}
	if err := v.setState(dir); err != nil {
		return err
	}
	if socket != "" {
		events, err := newNotifier(socket)
		if err != nil {
			return err
		}
		v.events = events
	}
	quit := make(chan os.Signal, 2)
	signal.Notify(quit, syscall.SIGTERM, syscall.SIGINT, syscall.SIGHUP, syscall.SIGPIPE)
	defer signal.Stop(quit)
	fsname := fmt.Sprintf("TuxintoshLinux-%d", os.Getpid())
	ttl := 200 * time.Millisecond
	opts := &fs.Options{NullPermissions: true, EntryTimeout: &ttl, AttrTimeout: &ttl,
		MountOptions: fuse.MountOptions{FsName: fsname, Name: "tuxlinux", Options: []string{"nodev", "nosuid", "noexec"}, EnableLocks: true}}
	if parent == 1 || parent != os.Getppid() {
		return syscall.ESRCH
	}
	server, err := fs.Mount(mount, &node{v: v}, opts)
	if err != nil {
		_ = detach(mount, fsname)
		return err
	}
	defer detach(mount, fsname)
	done := make(chan struct{})
	go func() { server.Wait(); close(done) }()
	if _, err := fmt.Println("READY"); err != nil {
		return err
	}
	ticker := time.NewTicker(500 * time.Millisecond)
	defer ticker.Stop()
	for {
		select {
		case <-done:
			return nil
		case <-quit:
		case <-ticker.C:
			if os.Getppid() == parent {
				continue
			}
		}
		if !ownsMount(mount, fsname) {
			return nil
		}
		if err := server.Unmount(); err != nil {
			return detach(mount, fsname)
		}
		return nil
	}
}

func run(args []string, output io.Writer) error {
	parent := os.Getppid()
	if len(args) < 1 || (args[0] != "serve" && args[0] != "resolve" && args[0] != "detach") {
		return syscall.EINVAL
	}
	if os.Geteuid() == 0 || os.Getuid() != os.Geteuid() || os.Getegid() != os.Getgid() {
		return syscall.EPERM
	}
	home, err := os.UserHomeDir()
	if err != nil {
		return err
	}
	var exclusions []string
	flags := flag.NewFlagSet(args[0], flag.ContinueOnError)
	source := flags.String("source", "/", "real source root, or a disposable fixture")
	flags.StringVar(&home, "home", home, "absolute projected home directory")
	state := flags.String("state", "", "existing private persistent directory")
	mount := flags.String("mount", "", "existing private empty mountpoint")
	socket := flags.String("events", "", "private datagram socket for index invalidations")
	pid := flags.Int("pid", 0, "exited volume daemon PID for stale mount cleanup")
	projected := flags.String("path", "", "absolute projected path to resolve")
	flags.Func("exclude", "absolute projected path to hide (repeatable)", func(p string) error {
		exclusions = append(exclusions, p)
		return nil
	})
	if err := flags.Parse(args[1:]); err != nil {
		return err
	}
	if flags.NArg() != 0 {
		return syscall.EINVAL
	}
	if args[0] == "detach" {
		return detachDead(*mount, *pid)
	}
	if *source == "/" {
		actual, err := os.UserHomeDir()
		if err != nil || actual != home {
			return syscall.EINVAL
		}
	}
	for _, p := range []string{*state, *mount, *socket} {
		if p != "" && within(p, *source) {
			exclusions = append(exclusions, "/"+strings.TrimPrefix(strings.TrimPrefix(p, *source), "/"))
		}
	}
	v, err := openVolume(*source, home, exclusions)
	if err != nil {
		return err
	}
	defer v.close()
	if args[0] == "resolve" {
		info, err := v.describe(*projected)
		if err != nil {
			return err
		}
		return json.NewEncoder(output).Encode(info)
	}
	return v.serve(*mount, *state, *socket, parent)
}
func main() {
	if err := run(os.Args[1:], os.Stdout); err != nil {
		var errno syscall.Errno
		if errors.As(err, &errno) {
			fmt.Fprintln(os.Stderr, "linux-volume:", errno)
		} else {
			fmt.Fprintln(os.Stderr, "linux-volume: request failed")
		}
		os.Exit(1)
	}
}
