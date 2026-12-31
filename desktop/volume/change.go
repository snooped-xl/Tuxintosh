// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"context"
	"path"
	"path/filepath"
	"strings"
	"syscall"

	"github.com/hanwen/go-fuse/v2/fs"
	"github.com/hanwen/go-fuse/v2/fuse"
	"golang.org/x/sys/unix"
)

type destination struct {
	parent          *pinned
	leaf, projected string
}

func (d *destination) close() { d.parent.close() }
func (n *node) destination(name string) (*destination, error) {
	p, err := n.child(name)
	if err != nil {
		return nil, err
	}
	if err := n.v.mutationError(p); err != nil {
		return nil, err
	}
	base, rel, err := n.v.location(p)
	if err != nil {
		return nil, err
	}
	parent, err := pinAt(base, path.Dir(rel))
	if err != nil {
		return nil, err
	}
	if parent.kind() != unix.S_IFDIR {
		parent.close()
		return nil, syscall.ENOTDIR
	}
	if err := unix.Faccessat2(parent.fd, "", unix.W_OK|unix.X_OK, unix.AT_EMPTY_PATH|unix.AT_EACCESS); err != nil {
		parent.close()
		return nil, err
	}
	if !sidecar(name) && n.ino != 0 && (n.ino != parent.st.Ino || n.dev != parent.st.Dev) {
		parent.close()
		return nil, syscall.ESTALE
	}
	return &destination{parent: parent, leaf: path.Base(rel), projected: p}, nil
}
func (n *node) Create(ctx context.Context, name string, flags, mode uint32, out *fuse.EntryOut) (*fs.Inode, fs.FileHandle, uint32, syscall.Errno) {
	d, err := n.destination(name)
	if err != nil {
		return nil, nil, 0, fs.ToErrno(err)
	}
	defer d.close()
	mode &= 0777
	if sidecar(name) {
		mode = 0600
	}
	how := unix.OpenHow{
		Flags: uint64(openFlags(flags) | unix.O_CLOEXEC | unix.O_CREAT | unix.O_EXCL | unix.O_NOFOLLOW),
		Mode:  uint64(mode), Resolve: resolveFlags,
	}
	fd, err := unix.Openat2(d.parent.fd, d.leaf, &how)
	if err != nil {
		return nil, nil, 0, fs.ToErrno(err)
	}
	var st syscall.Stat_t
	if err := syscall.Fstat(fd, &st); err != nil {
		unix.Close(fd)
		return nil, nil, 0, fs.ToErrno(err)
	}
	return n.childFromStat(ctx, &st, out), fs.NewLoopbackFile(fd), 0, 0
}
func (n *node) Mkdir(ctx context.Context, name string, mode uint32, out *fuse.EntryOut) (*fs.Inode, syscall.Errno) {
	if sidecar(name) {
		return nil, syscall.EPERM
	}
	d, err := n.destination(name)
	if err != nil {
		return nil, fs.ToErrno(err)
	}
	defer d.close()
	if err := unix.Mkdirat(d.parent.fd, d.leaf, mode&0777); err != nil {
		return nil, fs.ToErrno(err)
	}
	return n.Lookup(ctx, name, out)
}
func (n *node) Symlink(ctx context.Context, target, name string, out *fuse.EntryOut) (*fs.Inode, syscall.Errno) {
	d, err := n.destination(name)
	if err != nil {
		return nil, fs.ToErrno(err)
	}
	defer d.close()
	if internal(d.projected) {
		return nil, syscall.EPERM
	}
	if strings.HasPrefix(target, "/") {
		if !within(target, "/Volumes/Linux") {
			return nil, syscall.EXDEV
		}
		target = strings.TrimPrefix(target, "/Volumes/Linux")
		if target == "" {
			target = "/"
		}
	}
	canonical, o, err := n.v.walk(n.virtual(), target, false)
	if err != nil {
		return nil, fs.ToErrno(err)
	}
	o.close()
	rel, err := filepath.Rel(n.virtual(), canonical)
	if err != nil {
		return nil, fs.ToErrno(err)
	}
	if err := unix.Symlinkat(rel, d.parent.fd, d.leaf); err != nil {
		return nil, fs.ToErrno(err)
	}
	return n.Lookup(ctx, name, out)
}
func (n *node) remove(name string, flags int) syscall.Errno {
	d, err := n.destination(name)
	if err != nil {
		return fs.ToErrno(err)
	}
	defer d.close()
	if err := n.v.moveCheck(d.projected, false); err != nil {
		return fs.ToErrno(err)
	}
	return fs.ToErrno(unix.Unlinkat(d.parent.fd, d.leaf, flags))
}
func (n *node) Unlink(ctx context.Context, name string) syscall.Errno { return n.remove(name, 0) }
func (n *node) Rmdir(ctx context.Context, name string) syscall.Errno {
	return n.remove(name, unix.AT_REMOVEDIR)
}

// Do not let a move of a containing directory relocate a protected subtree
// (including an otherwise invisible directory or other mounted filesystem).
// A denied or unreadable entry stops the move before its contents are read.
func (v *volume) moveCheck(p string, recursive bool) error {
	todo := []string{p}
	for len(todo) > 0 {
		here := todo[len(todo)-1]
		todo = todo[:len(todo)-1]
		if !v.mutable(here) {
			return syscall.EPERM
		}
		o, err := v.pin(here)
		if err != nil {
			return err
		}
		if o.kind() == unix.S_IFLNK {
			o.close()
			// A relative link may become dangling while its containing
			// folder sits in Trash. Restoring that folder moves only the
			// link, never the target. Its lookup is revalidated on access.
			if within(here, "/.Trashes") {
				continue
			}
			if _, err := v.link(here); err != nil {
				return syscall.EPERM
			}
			continue
		}
		if !recursive || o.kind() != unix.S_IFDIR {
			o.close()
			continue
		}
		children, err := o.entries()
		o.close()
		if err != nil {
			return err
		}
		for _, entry := range children {
			if !validName(entry.Name()) || sidecar(entry.Name()) {
				return syscall.EPERM
			}
			todo = append(todo, path.Join(here, entry.Name()))
		}
	}
	return nil
}
func (n *node) Rename(ctx context.Context, name string, newParent fs.InodeEmbedder, newName string, flags uint32) syscall.Errno {
	dst, ok := newParent.(*node)
	if !ok || dst.v != n.v {
		return syscall.EXDEV
	}
	if flags&^(unix.RENAME_NOREPLACE|unix.RENAME_EXCHANGE) != 0 {
		return syscall.EINVAL
	}
	from, err := n.destination(name)
	if err != nil {
		return fs.ToErrno(err)
	}
	defer from.close()
	to, err := dst.destination(newName)
	if err != nil {
		return fs.ToErrno(err)
	}
	defer to.close()
	if err := n.v.moveCheck(from.projected, true); err != nil {
		return fs.ToErrno(err)
	}
	if err := n.v.moveCheck(to.projected, true); err != nil {
		if err != syscall.ENOENT {
			return fs.ToErrno(err)
		}
		// ENOENT might indicate a deliberately hidden object.
		var st unix.Stat_t
		if e := unix.Fstatat(to.parent.fd, to.leaf, &st, unix.AT_SYMLINK_NOFOLLOW); e != syscall.ENOENT {
			return syscall.EPERM
		}
		flags |= unix.RENAME_NOREPLACE
	}
	if within(from.projected, "/.Trashes") != within(to.projected, "/.Trashes") {
		if flags&unix.RENAME_EXCHANGE != 0 {
			return syscall.EINVAL
		}
		flags |= unix.RENAME_NOREPLACE
	}
	if sidecar(name) != sidecar(newName) {
		// Finder writes metadata through temporary files. Limit crossovers
		// between ordinary files and metadata to regular files.
		o, err := n.v.pin(from.projected)
		if err != nil {
			return fs.ToErrno(err)
		}
		ok := o.kind() == unix.S_IFREG
		o.close()
		if !ok || flags&unix.RENAME_EXCHANGE != 0 {
			return syscall.EPERM
		}
	}
	return fs.ToErrno(unix.Renameat2(from.parent.fd, from.leaf, to.parent.fd, to.leaf, uint(flags)))
}
