// SPDX-License-Identifier: GPL-3.0-or-later
// This is an informational handoff, never an authentication agent. Linux
// retains authentication, authorization, input and output end to end.
package main

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"os"
	"path/filepath"
	"time"

	"golang.org/x/sys/unix"
)

const notice = "sudo-askpass-v1\n"
const consentWindow = 45 * time.Second

func privateDir(name string) (int, error) {
	if !filepath.IsAbs(name) || filepath.Clean(name) != name || name == "/" {
		return -1, unix.EINVAL
	}
	fd, err := unix.Openat2(unix.AT_FDCWD, name, &unix.OpenHow{Flags: unix.O_RDONLY | unix.O_DIRECTORY | unix.O_CLOEXEC, Resolve: unix.RESOLVE_NO_SYMLINKS | unix.RESOLVE_NO_MAGICLINKS})
	if err != nil {
		return -1, err
	}
	var st unix.Stat_t
	if unix.Fstat(fd, &st) != nil || st.Uid != uint32(os.Getuid()) || st.Mode&07777 != 0700 {
		unix.Close(fd)
		return -1, unix.EPERM
	}
	return fd, nil
}

func request(dir int, stem string) (uint64, error) {
	temp := "." + stem + ".new"
	fd, err := unix.Openat(dir, temp, unix.O_CLOEXEC|unix.O_WRONLY|unix.O_NOFOLLOW|unix.O_CREAT|unix.O_EXCL, 0600)
	if err != nil {
		return 0, err
	}
	defer unix.Close(fd)
	defer unix.Unlinkat(dir, temp, 0)
	var st unix.Stat_t
	// Inherit only the mailbox's guest ownership mapping, without a fixed guest uid.
	var guestOwner [8]byte
	if n, err := unix.Fgetxattr(dir, "user.idroid.owner", guestOwner[:]); err != nil || n != len(guestOwner) {
		return 0, unix.EPERM
	}
	if unix.Fstat(fd, &st) != nil || st.Nlink != 1 || st.Mode&0777 != 0600 ||
		unix.Fsetxattr(fd, "user.idroid.owner", guestOwner[:], 0) != nil {
		return 0, unix.EACCES
	}
	if n, err := unix.Write(fd, []byte(notice)); err != nil || n != len(notice) {
		return 0, unix.EIO
	}
	if err := unix.Renameat2(dir, temp, dir, stem+".request", unix.RENAME_NOREPLACE); err != nil {
		return 0, err
	}
	return st.Ino, nil
}

func stillPresent(dir int, name string, ino uint64) bool {
	var st unix.Stat_t
	return unix.Fstatat(dir, name, &st, unix.AT_SYMLINK_NOFOLLOW) == nil && st.Ino == ino && st.Nlink == 1 &&
		st.Uid == uint32(os.Getuid()) && st.Mode&(unix.S_IFMT|07777) == unix.S_IFREG|0600
}

// Only a 3 or 4 byte yes/no marker is ever accepted. Fail closed on partial
// writes, aliases, another user, permissive modes and all unexpected replies.
func checkReply(dir int, name string) (finished, proceed bool) {
	fd, err := unix.Openat2(dir, name, &unix.OpenHow{Flags: unix.O_RDONLY | unix.O_NOFOLLOW | unix.O_CLOEXEC | unix.O_NONBLOCK, Resolve: unix.RESOLVE_BENEATH | unix.RESOLVE_NO_SYMLINKS | unix.RESOLVE_NO_XDEV})
	if err == unix.ENOENT {
		return false, false
	}
	if err != nil {
		return true, false
	}
	defer unix.Close(fd)
	var st unix.Stat_t
	if unix.Fstat(fd, &st) != nil || st.Mode&(unix.S_IFMT|07777) != unix.S_IFREG|0600 || st.Nlink != 1 ||
		st.Uid != uint32(os.Getuid()) || (st.Size != 3 && st.Size != 4) {
		return true, false
	}
	var result [5]byte
	n, err := unix.Read(fd, result[:])
	return true, err == nil && n == 4 && string(result[:4]) == "yes\n"
}

func consent(ctx context.Context, dir int) bool {
	var nonce [16]byte
	if _, err := rand.Read(nonce[:]); err != nil {
		return false
	}
	stem := "consent-" + hex.EncodeToString(nonce[:])
	req, reply := stem+".request", stem+".reply"
	if done, _ := checkReply(dir, reply); done {
		return false
	}
	ino, err := request(dir, stem)
	if err != nil {
		return false
	}
	defer func() {
		if stillPresent(dir, req, ino) {
			_ = unix.Unlinkat(dir, req, 0)
		}
		_ = unix.Unlinkat(dir, reply, 0)
	}()
	ticker := time.NewTicker(100 * time.Millisecond)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return false
		case <-ticker.C:
			if !stillPresent(dir, req, ino) {
				return false
			}
			if done, yes := checkReply(dir, reply); done {
				return yes && ctx.Err() == nil
			}
		}
	}
}
