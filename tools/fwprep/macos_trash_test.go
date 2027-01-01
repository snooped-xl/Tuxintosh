// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"encoding/binary"
	"os"
	"path/filepath"
	"testing"

	"golang.org/x/sys/unix"
)

func TestEnsureMacUserTrash(t *testing.T) {
	root := t.TempDir()
	ensureMacUserTrash(root)
	trash := filepath.Join(root, "Users/darwin/.Trash")
	info, err := os.Stat(trash)
	if err != nil {
		t.Fatalf("expected .Trash directory: %v", err)
	}
	if !info.IsDir() {
		t.Fatalf("expected .Trash to be a directory")
	}
	if got := info.Mode().Perm(); got != 0o700 {
		t.Fatalf("expected 0700 perms, got %#o", got)
	}
	var owner [8]byte
	if n, err := unix.Getxattr(trash, "user.idroid.owner", owner[:]); err == nil && n == 8 {
		uid := binary.LittleEndian.Uint32(owner[0:4])
		gid := binary.LittleEndian.Uint32(owner[4:8])
		if uid != 501 || gid != 20 {
			t.Fatalf("expected owner 501:20, got %d:%d", uid, gid)
		}
	}

	dataTrashes := filepath.Join(root, "System/Volumes/Data/.Trashes")
	if info, err := os.Stat(dataTrashes); err != nil || !info.IsDir() {
		t.Fatalf("expected Data/.Trashes directory: %v", err)
	}
	userDataTrash := filepath.Join(dataTrashes, "501")
	info2, err := os.Stat(userDataTrash)
	if err != nil || !info2.IsDir() {
		t.Fatalf("expected Data/.Trashes/501 directory: %v", err)
	}
	if got := info2.Mode().Perm(); got != 0o700 {
		t.Fatalf("expected Data/.Trashes/501 0700 perms, got %#o", got)
	}
	if n, err := unix.Getxattr(userDataTrash, "user.idroid.owner", owner[:]); err == nil && n == 8 {
		uid := binary.LittleEndian.Uint32(owner[0:4])
		gid := binary.LittleEndian.Uint32(owner[4:8])
		if uid != 501 || gid != 20 {
			t.Fatalf("expected Data/.Trashes/501 owner 501:20, got %d:%d", uid, gid)
		}
	}
}
