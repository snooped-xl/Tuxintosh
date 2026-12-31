// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"context"
	"os"
	"path"
	"path/filepath"
	"syscall"

	"github.com/hanwen/go-fuse/v2/fs"
	"github.com/hanwen/go-fuse/v2/fuse"
	"golang.org/x/sys/unix"
)

// Deliberately don't embed a LoopbackNode. Every operation must first resolve
// through the same path policy. File I/O can use an already pinned descriptor.
type node struct {
	fs.Inode
	v        *volume
	dev, ino uint64
}

func (n *node) virtual() string { return "/" + n.Path(n.Root()) }
func (n *node) current() (*pinned, error) {
	return n.currentAt(n.virtual())
}
func (n *node) currentAt(p string) (*pinned, error) {
	o, err := n.v.pin(p)
	if err != nil {
		return nil, err
	}
	if n.ino != 0 && (o.st.Ino != n.ino || o.st.Dev != n.dev) {
		o.close()
		return nil, syscall.ESTALE
	}
	return o, nil
}
func (n *node) child(name string) (string, error) {
	if !validName(name) {
		return "", syscall.EINVAL
	}
	// Lookup checks the joined path in pin. Mutations check it in destination.
	return path.Join(n.virtual(), name), nil
}

func (n *node) Statfs(ctx context.Context, out *fuse.StatfsOut) syscall.Errno {
	var st syscall.Statfs_t
	if err := syscall.Fstatfs(n.v.root, &st); err != nil {
		return fs.ToErrno(err)
	}
	out.FromStatfsT(&st)
	return 0
}
func (n *node) Access(ctx context.Context, mask uint32) syscall.Errno {
	o, err := n.current()
	if err != nil {
		return fs.ToErrno(err)
	}
	defer o.close()
	return fs.ToErrno(unix.Faccessat2(o.fd, "", mask, unix.AT_EMPTY_PATH|unix.AT_EACCESS|unix.AT_SYMLINK_NOFOLLOW))
}
func (n *node) Getattr(ctx context.Context, f fs.FileHandle, out *fuse.AttrOut) syscall.Errno {
	if file, ok := f.(fs.FileGetattrer); ok {
		return file.Getattr(ctx, out)
	}
	o, err := n.current()
	if err != nil {
		return fs.ToErrno(err)
	}
	defer o.close()
	if o.kind() == unix.S_IFLNK {
		target, err := n.v.link(n.virtual())
		if err != nil {
			return syscall.ENOENT
		}
		o.st.Size = int64(len(target))
	}
	out.FromStat(&o.st)
	return 0
}

func (n *node) childFromStat(ctx context.Context, st *syscall.Stat_t, out *fuse.EntryOut) *fs.Inode {
	out.Attr.FromStat(st)
	return n.NewInode(ctx, &node{v: n.v, dev: st.Dev, ino: st.Ino}, fs.StableAttr{Mode: st.Mode, Ino: st.Ino, Gen: st.Dev})
}
func (n *node) Lookup(ctx context.Context, name string, out *fuse.EntryOut) (*fs.Inode, syscall.Errno) {
	p, err := n.child(name)
	if err != nil {
		return nil, fs.ToErrno(err)
	}
	var o pinned
	if err := n.v.pinInto(p, &o); err != nil {
		return nil, fs.ToErrno(err)
	}
	defer o.close()
	if o.kind() == unix.S_IFLNK {
		target, err := n.v.link(p)
		if err != nil {
			return nil, syscall.ENOENT
		}
		o.st.Size = int64(len(target))
	}
	return n.childFromStat(ctx, &o.st, out), 0
}

func (v *volume) link(p string) (string, error) {
	target, o, err := v.walk("/", p, within(p, "/.Trashes"))
	if err != nil {
		return "", err
	}
	o.close()
	// All links returned to Finder are relative to their containing
	// directory in the volume, even when the original used an absolute path.
	return filepath.Rel(path.Dir(p), target)
}
func (n *node) Readlink(ctx context.Context) ([]byte, syscall.Errno) {
	t, err := n.v.link(n.virtual())
	if err != nil {
		return nil, fs.ToErrno(err)
	}
	return []byte(t), 0
}

func (o *pinned) entries() ([]os.DirEntry, error) {
	fd, err := o.reopen(unix.O_RDONLY | unix.O_DIRECTORY)
	if err != nil {
		return nil, err
	}
	f := os.NewFile(uintptr(fd), o.proc())
	defer f.Close()
	return f.ReadDir(-1)
}
func (n *node) Readdir(ctx context.Context) (fs.DirStream, syscall.Errno) {
	p := n.virtual()
	dir, err := n.currentAt(p)
	if err != nil {
		return nil, fs.ToErrno(err)
	}
	defer dir.close()
	if n.v.events != nil && !internal(p) && unix.Faccessat2(dir.fd, "", unix.R_OK|unix.X_OK, unix.AT_EMPTY_PATH|unix.AT_EACCESS) == nil {
		n.v.events.watch(p, dir)
	}
	raw, err := dir.entries()
	if err != nil {
		return nil, fs.ToErrno(err)
	}
	result := make([]fuse.DirEntry, 0, len(raw))
	prefix := p
	if p != "/" {
		prefix += "/"
	}
	for _, entry := range raw {
		if ctx.Err() != nil {
			return nil, syscall.EINTR
		}
		name := entry.Name()
		if !validName(name) || sidecar(name) || (p == "/" && name == ".Trashes") {
			continue
		}
		// currentAt validated this exact parent. A validName is a single
		// UTF-8 component. No re-cleaning the full parent per entry.
		child := prefix + name
		if len(child) >= 4096 {
			continue
		}
		folded, ok := n.v.checkCanonicalPath(child)
		if !ok || blockedName(path.Base(folded)) {
			continue
		}
		// Pin each dirent before disclosing it: d_type doesn't distinguish
		// other mounts or multiply-linked files.
		var o pinned
		if err := o.pinAt(dir.fd, name); err != nil {
			continue
		}
		allowed := !o.restrictedLink(child, n.v.home)
		if o.kind() == unix.S_IFLNK {
			_, err = n.v.link(child)
			allowed = err == nil
		}
		if allowed {
			result = append(result, fuse.DirEntry{Name: name, Mode: o.st.Mode, Ino: o.st.Ino})
		}
		o.close()
	}
	if p == "/" && n.v.state >= 0 {
		if o, err := n.v.pin("/.Trashes"); err == nil {
			result = append(result, fuse.DirEntry{Name: ".Trashes", Mode: o.st.Mode, Ino: o.st.Ino})
			o.close()
		}
	}
	return fs.NewListDirStream(result), 0
}

func openFlags(flags uint32) int {
	// FUSE supplies the offset for append. No O_CREAT, pathname flags,
	// exec-only opens, ioctl passthrough or arbitrary flag forwarding.
	return int(flags) & (unix.O_ACCMODE | unix.O_SYNC | unix.O_DSYNC | unix.O_TRUNC | unix.O_NONBLOCK)
}
func (n *node) Ioctl(context.Context, fs.FileHandle, uint32, uint64, []byte, []byte) (int32, syscall.Errno) {
	return 0, syscall.ENOTTY
}
func (n *node) Open(ctx context.Context, flags uint32) (fs.FileHandle, uint32, syscall.Errno) {
	o, err := n.current()
	if err != nil {
		return nil, 0, fs.ToErrno(err)
	}
	defer o.close()
	if o.kind() != unix.S_IFREG {
		return nil, 0, syscall.EINVAL
	}
	fd, err := o.reopen(openFlags(flags))
	if err != nil {
		return nil, 0, fs.ToErrno(err)
	}
	return fs.NewLoopbackFile(fd), 0, 0
}

func (n *node) Setattr(ctx context.Context, f fs.FileHandle, in *fuse.SetAttrIn, out *fuse.AttrOut) syscall.Errno {
	if _, ok := in.GetUID(); ok {
		return syscall.EPERM
	}
	if _, ok := in.GetGID(); ok {
		return syscall.EPERM
	}
	mode, chmod := in.GetMode()
	if chmod && mode&07000 != 0 {
		return syscall.EPERM
	}
	if file, ok := f.(fs.FileSetattrer); ok {
		return file.Setattr(ctx, in, out)
	}
	o, err := n.current()
	if err != nil {
		return fs.ToErrno(err)
	}
	defer o.close()
	if o.kind() == unix.S_IFLNK || !n.v.mutable(n.virtual()) {
		return syscall.EPERM
	}
	if chmod {
		if err := unix.Chmod(o.proc(), mode); err != nil {
			return fs.ToErrno(err)
		}
	}
	if size, ok := in.GetSize(); ok {
		if size > 1<<63-1 || o.kind() != unix.S_IFREG {
			return syscall.EINVAL
		}
		if err := unix.Truncate(o.proc(), int64(size)); err != nil {
			return fs.ToErrno(err)
		}
	}
	a, setA := in.GetATime()
	m, setM := in.GetMTime()
	if setA || setM {
		ts := []unix.Timespec{{Nsec: unix.UTIME_OMIT}, {Nsec: unix.UTIME_OMIT}}
		if setA {
			ts[0], err = unix.TimeToTimespec(a)
			if err != nil {
				return fs.ToErrno(err)
			}
		}
		if setM {
			ts[1], err = unix.TimeToTimespec(m)
			if err != nil {
				return fs.ToErrno(err)
			}
		}
		if err := unix.UtimesNanoAt(unix.AT_FDCWD, o.proc(), ts, 0); err != nil {
			return fs.ToErrno(err)
		}
	}
	if err := syscall.Fstat(o.fd, &o.st); err != nil {
		return fs.ToErrno(err)
	}
	out.FromStat(&o.st)
	return 0
}
