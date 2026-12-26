// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"context"
	"crypto/sha256"
	"fmt"
	"os"
	"path"
	"path/filepath"
	"strings"
	"syscall"

	"github.com/hanwen/go-fuse/v2/fs"
	"golang.org/x/sys/unix"
)

// Apple metadata and the Finder Trash live in the user's persistent, private
// state directory. Never create a .DS_Store, AppleDouble file or user.* xattr
// on a Linux file. A directory's metadata follows its inode across renames.
func sidecar(name string) bool { return name == ".DS_Store" || strings.HasPrefix(name, "._") }
func internal(p string) bool   { return within(p, "/.Trashes") || sidecar(path.Base(p)) }

func privateDir(p string, empty bool) error {
	if p == "/" || !validPath(p) {
		return syscall.EINVAL
	}
	real, err := filepath.EvalSymlinks(p)
	if err != nil {
		return err
	}
	if real != p {
		return syscall.ELOOP
	}
	var st syscall.Stat_t
	if err := syscall.Lstat(p, &st); err != nil {
		return err
	}
	if st.Mode&unix.S_IFMT != unix.S_IFDIR || st.Mode&0777 != 0700 || st.Uid != uint32(os.Getuid()) {
		return syscall.EACCES
	}
	if empty {
		content, err := os.ReadDir(p)
		if err != nil {
			return err
		}
		if len(content) > 0 {
			return syscall.ENOTEMPTY
		}
	}
	return nil
}
func (v *volume) setState(dir string) error {
	if err := privateDir(dir, false); err != nil {
		return err
	}
	fd, err := unix.Open(dir, unix.O_PATH|unix.O_DIRECTORY|unix.O_CLOEXEC|unix.O_NOFOLLOW, 0)
	if err != nil {
		return err
	}
	v.state = fd
	for _, sub := range []string{"meta", "attrs", "trash"} {
		if err := unix.Mkdirat(fd, sub, 0700); err != nil && err != syscall.EEXIST {
			return err
		}
		if err := privateDir(path.Join(dir, sub), false); err != nil {
			return err
		}
	}
	return nil
}

func (o *pinned) key() (string, error) {
	var st unix.Statx_t
	err := unix.Statx(o.fd, "", unix.AT_EMPTY_PATH|unix.AT_SYMLINK_NOFOLLOW, unix.STATX_BTIME, &st)
	if err != nil {
		return "", err
	}
	// Without a birth time inode reuse can disclose stale metadata.
	if st.Mask&unix.STATX_BTIME == 0 {
		return "", syscall.ENOTSUP
	}
	return fmt.Sprintf("%x-%x-%x-%x", o.st.Dev, o.st.Ino, st.Btime.Sec, st.Btime.Nsec), nil
}

func (v *volume) location(p string) (int, string, error) {
	if p == "/" {
		return v.root, ".", nil
	}
	// Sidecars have no routable descendants.
	if strings.Contains(path.Dir(p), "/._") || strings.Contains(path.Dir(p), "/.DS_Store/") || path.Base(path.Dir(p)) == ".DS_Store" {
		return -1, "", syscall.ENOENT
	}
	if internal(p) && v.state < 0 {
		return -1, "", syscall.ENOENT
	}
	if sidecar(path.Base(p)) {
		parent, err := v.pin(path.Dir(p))
		if err != nil {
			return -1, "", err
		}
		defer parent.close()
		if parent.kind() != unix.S_IFDIR {
			return -1, "", syscall.ENOTDIR
		}
		key, err := parent.key()
		if err != nil {
			return -1, "", err
		}
		return v.state, fmt.Sprintf("meta/%s-%x", key, sha256.Sum256([]byte(path.Base(p)))), nil
	}
	if within(p, "/.Trashes") {
		return v.state, "trash" + strings.TrimPrefix(p, "/.Trashes"), nil
	}
	return v.root, p[1:], nil
}

func allowedAttr(key string) bool {
	if key == "user.idroid.flags" || key == "user.idroid.docid" {
		return true
	}
	return strings.HasPrefix(key, "user.") && len(key) <= 255 && !strings.HasPrefix(key, "user.idroid.") && !strings.HasPrefix(key, "user.ikernel.")
}
func (n *node) attrs(create bool) (int, error) {
	o, err := n.current()
	if err != nil {
		return -1, err
	}
	defer o.close()
	key, err := o.key()
	if err != nil {
		return -1, err
	}
	flags := unix.O_RDONLY | unix.O_NONBLOCK | unix.O_CLOEXEC | unix.O_NOFOLLOW
	if create {
		flags |= unix.O_CREAT
	}
	how := &unix.OpenHow{Flags: uint64(flags), Resolve: resolveFlags}
	if create {
		how.Mode = 0600
	}
	fd, err := unix.Openat2(n.v.state, "attrs/"+key, how)
	if err != nil {
		return -1, err
	}
	var st syscall.Stat_t
	if syscall.Fstat(fd, &st) != nil || st.Mode&unix.S_IFMT != unix.S_IFREG || st.Nlink != 1 || st.Uid != uint32(os.Getuid()) {
		unix.Close(fd)
		return -1, syscall.EACCES
	}
	return fd, nil
}
func (n *node) Getxattr(ctx context.Context, key string, dst []byte) (uint32, syscall.Errno) {
	if !allowedAttr(key) {
		return 0, syscall.ENODATA
	}
	fd, err := n.attrs(false)
	if err == syscall.ENOENT {
		return 0, syscall.ENODATA
	}
	if err != nil {
		return 0, fs.ToErrno(err)
	}
	defer unix.Close(fd)
	count, err := unix.Fgetxattr(fd, key, dst)
	if err != nil {
		return 0, fs.ToErrno(err)
	}
	return uint32(count), 0
}
func (n *node) Listxattr(ctx context.Context, dst []byte) (uint32, syscall.Errno) {
	fd, err := n.attrs(false)
	if err == syscall.ENOENT {
		return 0, 0
	}
	if err != nil {
		return 0, fs.ToErrno(err)
	}
	defer unix.Close(fd)
	buf := make([]byte, 65536)
	sz, err := unix.Flistxattr(fd, buf)
	if err != nil {
		return 0, fs.ToErrno(err)
	}
	result := []byte{}
	for _, key := range strings.Split(string(buf[:sz]), "\x00") {
		if allowedAttr(key) {
			result = append(append(result, key...), 0)
		}
	}
	if len(dst) > 0 && len(dst) < len(result) {
		return 0, syscall.ERANGE
	}
	copy(dst, result)
	return uint32(len(result)), 0
}
func (n *node) Setxattr(ctx context.Context, key string, data []byte, flags uint32) syscall.Errno {
	if !allowedAttr(key) {
		return syscall.ENOTSUP
	}
	fd, err := n.attrs(true)
	if err != nil {
		return fs.ToErrno(err)
	}
	defer unix.Close(fd)
	return fs.ToErrno(unix.Fsetxattr(fd, key, data, int(flags)))
}
func (n *node) Removexattr(ctx context.Context, key string) syscall.Errno {
	if !allowedAttr(key) {
		return syscall.ENOTSUP
	}
	fd, err := n.attrs(false)
	if err == syscall.ENOENT {
		return syscall.ENODATA
	}
	if err != nil {
		return fs.ToErrno(err)
	}
	defer unix.Close(fd)
	return fs.ToErrno(unix.Fremovexattr(fd, key))
}
