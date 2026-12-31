// SPDX-License-Identifier: GPL-3.0-or-later
// Read-write FUSE passthrough for host-mounted removable USB volumes.
// Exposes user.apfelkern.usb-v1 on the root and normalizes exFAT/FAT xattr
// and chmod/chown errors so macOS Finder and apps (e.g. KeePassXC) work cleanly.
package main

import (
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"os/signal"
	"strings"
	"syscall"
	"time"

	"github.com/hanwen/go-fuse/v2/fs"
	"github.com/hanwen/go-fuse/v2/fuse"
)

const usbMarkerAttr = "user.apfelkern.usb-v1"
const guestOwnerAttr = "user.idroid.owner"

var guestOwnerBytes = func() []byte {
	b := make([]byte, 8)
	binary.LittleEndian.PutUint32(b[0:4], 501)
	binary.LittleEndian.PutUint32(b[4:8], 20)
	return b
}()

type usbNode struct {
	fs.LoopbackNode
	marker string
}

var _ = (fs.NodeGetattrer)((*usbNode)(nil))
var _ = (fs.NodeGetxattrer)((*usbNode)(nil))
var _ = (fs.NodeSetxattrer)((*usbNode)(nil))
var _ = (fs.NodeRemovexattrer)((*usbNode)(nil))
var _ = (fs.NodeListxattrer)((*usbNode)(nil))
var _ = (fs.NodeSetattrer)((*usbNode)(nil))

func (n *usbNode) Getattr(ctx context.Context, f fs.FileHandle, out *fuse.AttrOut) syscall.Errno {
	errno := n.LoopbackNode.Getattr(ctx, f, out)
	// go-fuse leaves root out.Ino == 0 unless overridden; macOS Finder,
	// IconServices, and NSOpenPanel treat inode 0 as an invalid/deleted node.
	if errno == 0 && out.Ino == 0 {
		out.Ino = 1
	}
	return errno
}

func copyAttr(val, dest []byte) (uint32, syscall.Errno) {
	n := uint32(len(val))
	if len(dest) == 0 {
		return n, 0
	}
	if len(dest) < len(val) {
		return n, syscall.ERANGE
	}
	copy(dest, val)
	return n, 0
}

func (n *usbNode) Getxattr(ctx context.Context, attr string, dest []byte) (uint32, syscall.Errno) {
	if n.marker != "" && attr == usbMarkerAttr {
		return copyAttr([]byte(n.marker), dest)
	}
	if attr == guestOwnerAttr {
		return copyAttr(guestOwnerBytes, dest)
	}
	sz, errno := n.LoopbackNode.Getxattr(ctx, attr, dest)
	if errno == syscall.EOPNOTSUPP || errno == syscall.ENOSYS {
		return 0, syscall.ENODATA
	}
	return sz, errno
}

func (n *usbNode) Setxattr(ctx context.Context, attr string, data []byte, flags uint32) syscall.Errno {
	if attr == usbMarkerAttr || attr == guestOwnerAttr {
		return syscall.EPERM
	}
	errno := n.LoopbackNode.Setxattr(ctx, attr, data, flags)
	if errno == syscall.EOPNOTSUPP || errno == syscall.ENOSYS || errno == syscall.EPERM {
		return 0
	}
	return errno
}

func (n *usbNode) Removexattr(ctx context.Context, attr string) syscall.Errno {
	if attr == usbMarkerAttr || attr == guestOwnerAttr {
		return syscall.EPERM
	}
	errno := n.LoopbackNode.Removexattr(ctx, attr)
	if errno == syscall.EOPNOTSUPP || errno == syscall.ENOSYS || errno == syscall.ENODATA {
		return 0
	}
	return errno
}

func (n *usbNode) Listxattr(ctx context.Context, dest []byte) (uint32, syscall.Errno) {
	sz, errno := n.LoopbackNode.Listxattr(ctx, dest)
	if errno == syscall.EOPNOTSUPP || errno == syscall.ENOSYS {
		return 0, 0
	}
	return sz, errno
}

func (n *usbNode) Setattr(ctx context.Context, f fs.FileHandle, in *fuse.SetAttrIn, out *fuse.AttrOut) syscall.Errno {
	errno := n.LoopbackNode.Setattr(ctx, f, in, out)
	if errno != syscall.EPERM && errno != syscall.EOPNOTSUPP {
		return errno
	}
	// FAT/exFAT rejects chmod/chown while supporting truncate and timestamps.
	// Retry without mode/uid/gid so macOS safe-save (e.g. KeePassXC, Finder) succeeds.
	stripped := *in
	stripped.Valid &^= fuse.FATTR_MODE | fuse.FATTR_UID | fuse.FATTR_GID
	if stripped.Valid != 0 {
		if retry := n.LoopbackNode.Setattr(ctx, f, &stripped, out); retry != 0 && retry != syscall.EPERM && retry != syscall.EOPNOTSUPP {
			return retry
		}
	}
	return n.LoopbackNode.Getattr(ctx, f, out)
}

func ownsUsbMount(mount, fsname string) bool {
	data, err := os.ReadFile("/proc/self/mountinfo")
	if err != nil {
		return false
	}
	escaped := strings.NewReplacer("\\", "\\134", " ", "\\040", "\t", "\\011", "\n", "\\012").Replace(mount)
	uidToken := fmt.Sprintf(",user_id=%d,", os.Getuid())
	for _, line := range strings.Split(string(data), "\n") {
		before, after, ok := strings.Cut(line, " - ")
		if !ok {
			continue
		}
		left := strings.Fields(before)
		right := strings.Fields(after)
		if len(left) >= 5 && left[4] == escaped && len(right) >= 3 &&
			right[0] == "fuse.apfelusb" && right[1] == fsname &&
			strings.Contains(","+right[2]+",", uidToken) {
			return true
		}
	}
	return false
}

func detachUsb(mount, fsname string) {
	if !ownsUsbMount(mount, fsname) {
		return
	}
	_ = exec.Command("/usr/bin/fusermount3", "-uz", "--", mount).Run()
}

func serveUSB(source, mount string, tag, parent int, withMarker bool) error {
	if !validPath(source) || !validPath(mount) || tag < 100 || tag > 0xffffff {
		return syscall.EINVAL
	}
	var st syscall.Stat_t
	if err := syscall.Stat(source, &st); err != nil {
		return err
	}
	if st.Mode&syscall.S_IFMT != syscall.S_IFDIR {
		return syscall.ENOTDIR
	}
	marker := ""
	if withMarker {
		marker = fmt.Sprintf("usb-%d", tag)
	}
	rootData := &fs.LoopbackRoot{
		Path: source,
		Dev:  st.Dev,
		NewNode: func(rd *fs.LoopbackRoot, _ *fs.Inode, _ string, _ *syscall.Stat_t) fs.InodeEmbedder {
			return &usbNode{LoopbackNode: fs.LoopbackNode{RootData: rd}}
		},
	}
	rootNode := &usbNode{
		LoopbackNode: fs.LoopbackNode{RootData: rootData},
		marker:       marker,
	}
	rootData.RootNode = rootNode

	quit := make(chan os.Signal, 2)
	signal.Notify(quit, syscall.SIGTERM, syscall.SIGINT, syscall.SIGHUP, syscall.SIGPIPE)
	defer signal.Stop(quit)

	fsname := fmt.Sprintf("apfelusb-%d", tag)
	ttl := 200 * time.Millisecond
	rootIno := uint64(st.Ino)
	if rootIno == 0 {
		rootIno = 1
	}
	opts := &fs.Options{
		NullPermissions: true,
		EntryTimeout:    &ttl,
		AttrTimeout:     &ttl,
		RootStableAttr:  &fs.StableAttr{Ino: rootIno, Gen: 1},
		MountOptions: fuse.MountOptions{
			FsName:      fsname,
			Name:        "apfelusb",
			Options:     []string{"nodev", "nosuid"},
			EnableLocks: true,
		},
	}
	if parent <= 1 || parent != os.Getppid() {
		return syscall.ESRCH
	}
	server, err := fs.Mount(mount, rootNode, opts)
	if err != nil {
		detachUsb(mount, fsname)
		return err
	}
	defer detachUsb(mount, fsname)

	done := make(chan struct{})
	go func() { server.Wait(); close(done) }()
	if _, err := fmt.Println("READY"); err != nil {
		return err
	}
	ticker := time.NewTicker(400 * time.Millisecond)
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
		if !ownsUsbMount(mount, fsname) {
			return nil
		}
		if err := server.Unmount(); err != nil && !errors.Is(err, syscall.EINVAL) {
			detachUsb(mount, fsname)
		}
		return nil
	}
}
