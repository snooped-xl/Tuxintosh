// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"bytes"
	"errors"
	"os"
	"path/filepath"
	"testing"

	"golang.org/x/sys/unix"
)

type volumeFixture struct {
	root, cli, opener, backup string
	old                       []byte
}

func volumeOK(t *testing.T, err error) {
	t.Helper()
	if err != nil {
		t.Fatal(err)
	}
}

func volumeBytes(t *testing.T, name string) []byte {
	t.Helper()
	data, err := os.ReadFile(name)
	volumeOK(t, err)
	return data
}

var volumeAttrs = map[string][]byte{
	"user.idroid.owner": {245, 1, 0, 0, 20, 0, 0, 0},
	"user.idroid.mode":  {109, 1},
	"user.idroid.flags": {2, 0, 0, 0},
}

// Only the two locally built project executables are read. All writes and the
// stand-in for Apple's hdiutil live in a new, disposable filesystem tree.
func newVolumeFixture(t *testing.T) volumeFixture {
	t.Helper()
	base := t.TempDir()
	f := volumeFixture{root: filepath.Join(base, "mac"), cli: filepath.Join(base, "client"), opener: filepath.Join(base, "viewer"), backup: filepath.Join(base, "backup")}
	const src = "../../guest/disk-opener/"
	for name, out := range map[string]string{
		src + "build/apfelkern-disk": f.cli,
		src + "Tuxintosh Disk Image Opener.app/Contents/MacOS/TuxintoshDiskImageOpener": f.opener,
	} {
		data, err := os.ReadFile(name)
		if errors.Is(err, os.ErrNotExist) {
			t.Skip("build both guest helpers with guest/disk-opener/build.sh")
		}
		volumeOK(t, err)
		volumeOK(t, os.WriteFile(out, data, 0755))
	}
	for _, name := range []string{volumeOpener, volumeCLI, "usr/bin/hdiutil"} {
		volumeOK(t, os.MkdirAll(filepath.Dir(filepath.Join(f.root, name)), 0755))
	}
	volumeOK(t, os.WriteFile(filepath.Join(f.root, "usr/bin/hdiutil"), []byte("untouched"), 0555))
	// Model the previous viewer without its new VIEW operation.
	f.old = bytes.Replace(volumeBytes(t, f.opener), []byte("VIEW\n"), []byte("OPEN\n"), 1)
	dest := filepath.Join(f.root, volumeOpener)
	volumeOK(t, os.WriteFile(dest, f.old, 0600))
	for key, data := range volumeAttrs {
		volumeOK(t, unix.Setxattr(dest, key, data, 0))
	}
	volumeOK(t, os.Chmod(dest, 0775))
	lib := filepath.Join(f.root, "usr/libexec")
	volumeOK(t, os.Chmod(lib, 0555))
	t.Cleanup(func() { _ = os.Chmod(lib, 0755) })
	return f
}

func (f volumeFixture) args() []string {
	return []string{"-root", f.root, "-cli", f.cli, "-opener", f.opener, "-backup", f.backup}
}

func checkVolumeViewer(t *testing.T, name string, data []byte) {
	t.Helper()
	st, err := os.Stat(name)
	volumeOK(t, err)
	if !bytes.Equal(volumeBytes(t, name), data) || st.Mode().Perm() != 0775 {
		t.Fatalf("incorrect viewer contents or mode in %s", name)
	}
	for key, b := range volumeAttrs {
		buf := make([]byte, 16)
		n, err := unix.Getxattr(name, key, buf)
		if err != nil || !bytes.Equal(buf[:n], b) {
			t.Fatalf("incorrect %s: %v", key, err)
		}
	}
}

func (f volumeFixture) checkTree(t *testing.T, installed bool) {
	t.Helper()
	if string(volumeBytes(t, filepath.Join(f.root, "usr/bin/hdiutil"))) != "untouched" {
		t.Fatal("hdiutil changed")
	}
	lib := filepath.Join(f.root, "usr/libexec")
	st, err := os.Stat(lib)
	volumeOK(t, err)
	if st.Mode().Perm() != 0555 {
		t.Fatalf("libexec left at %v", st.Mode())
	}
	viewer := filepath.Join(f.root, volumeOpener)
	want, n := f.old, 0
	if installed {
		want, n = volumeBytes(t, f.opener), 1
		cli := filepath.Join(f.root, volumeCLI)
		st, err = os.Stat(cli)
		volumeOK(t, err)
		if st.Mode().Perm() != 0755 || !bytes.Equal(volumeBytes(t, cli), volumeBytes(t, f.cli)) {
			t.Fatal("bad new helper")
		}
	}
	checkVolumeViewer(t, viewer, want)
	for dir, count := range map[string]int{lib: n, filepath.Dir(viewer): 1} {
		files, err := os.ReadDir(dir)
		if err != nil || len(files) != count {
			t.Fatalf("unexpected directory contents at %s: %v %v", dir, files, err)
		}
	}
}

func TestHostVolumesInstall(t *testing.T) {
	f := newVolumeFixture(t)
	volumeOK(t, hostVolumesCmd(f.args()))
	f.checkTree(t, true)
	checkVolumeViewer(t, filepath.Join(f.backup, filepath.Base(volumeOpener)), f.old)
	st, err := os.Stat(f.backup)
	volumeOK(t, err)
	if st.Mode().Perm() != 0700 {
		t.Fatal("backup must be private")
	}
	if err := hostVolumesCmd(f.args()); err == nil {
		t.Fatal("reused an existing backup")
	}
	f.backup += "-next"
	cli := filepath.Join(f.root, volumeCLI)
	before, err := os.Stat(cli)
	volumeOK(t, err)
	volumeOK(t, hostVolumesCmd(f.args()))
	after, err := os.Stat(cli)
	volumeOK(t, err)
	if !os.SameFile(before, after) || !bytes.Equal(volumeBytes(t, filepath.Join(f.backup, filepath.Base(cli))), volumeBytes(t, f.cli)) {
		t.Fatal("identical CLI rewritten or not backed up")
	}
	f.checkTree(t, true)
}

func TestHostVolumesRollback(t *testing.T) {
	f := newVolumeFixture(t)
	dest := filepath.Join(f.root, volumeOpener)
	before, err := os.Stat(dest)
	volumeOK(t, err)
	calls := 0
	err = installHostVolumes(f.root, f.cli, f.opener, f.backup, func(a int, b string, c int, d string, flags uint) error {
		calls++
		checkVolumeViewer(t, filepath.Join(f.backup, filepath.Base(dest)), f.old)
		if d == filepath.Base(volumeCLI) {
			checkVolumeViewer(t, dest, volumeBytes(t, f.opener))
			if flags != unix.RENAME_NOREPLACE {
				t.Fatal("new helper must not replace existing files")
			}
			return unix.EIO
		}
		return unix.Renameat2(a, b, c, d, flags)
	})
	if !errors.Is(err, unix.EIO) || calls != 2 {
		t.Fatalf("did not exercise second update: %v", err)
	}
	after, err := os.Stat(dest)
	volumeOK(t, err)
	if !os.SameFile(before, after) {
		t.Fatal("failed to restore the original inode")
	}
	f.checkTree(t, false)
}

func TestHostVolumesRefusesConflicts(t *testing.T) {
	for _, which := range []string{"missing", "foreign", "swapped", "stale", "truncated", "linked", "symlink", "libexec-link", "cli-conflict", "backup-in-root", "backup-exists"} {
		t.Run(which, func(t *testing.T) {
			f := newVolumeFixture(t)
			dest := filepath.Join(f.root, volumeOpener)
			lib := filepath.Join(f.root, "usr/libexec")
			switch which {
			case "missing":
				volumeOK(t, os.Remove(dest))
			case "foreign":
				volumeOK(t, os.WriteFile(dest, []byte("foreign"), 0755))
			case "swapped":
				f.cli, f.opener = f.opener, f.cli
			case "stale":
				volumeOK(t, os.WriteFile(f.opener, f.old, 0755))
			case "truncated":
				volumeOK(t, os.Truncate(f.cli, int64(len(volumeBytes(t, f.cli))-128)))
			case "linked":
				volumeOK(t, os.Link(dest, f.root+"/other"))
			case "symlink":
				volumeOK(t, os.Symlink(f.cli, f.root+"/other"))
				f.cli = f.root + "/other"
			case "libexec-link":
				volumeOK(t, os.Rename(lib, lib+".orig"))
				volumeOK(t, os.Symlink(lib+".orig", lib))
			case "cli-conflict":
				volumeOK(t, os.Chmod(lib, 0755))
				volumeOK(t, os.WriteFile(filepath.Join(f.root, volumeCLI), []byte("foreign client"), 0755))
				volumeOK(t, os.Chmod(lib, 0555))
			case "backup-in-root":
				f.backup = filepath.Join(f.root, "backup")
			case "backup-exists":
				volumeOK(t, os.Mkdir(f.backup, 0700))
			}
			if err := hostVolumesCmd(f.args()); err == nil {
				t.Fatal("accepted conflict")
			}
			if which != "missing" && which != "foreign" {
				checkVolumeViewer(t, dest, f.old)
			}
			if which == "cli-conflict" && string(volumeBytes(t, filepath.Join(f.root, volumeCLI))) != "foreign client" {
				t.Fatal("overwrote CLI")
			}
			if which != "backup-exists" {
				if _, err := os.Lstat(f.backup); !errors.Is(err, os.ErrNotExist) {
					t.Fatal("unexpected backup")
				}
			}
			st, err := os.Stat(lib)
			volumeOK(t, err)
			if st.Mode().Perm() != 0555 {
				t.Fatal("libexec permissions changed")
			}
		})
	}
}

func TestHostVolumesOriginalBundle(t *testing.T) {
	f := newVolumeFixture(t)
	current := filepath.Join(f.root, volumeOpener)
	prior := filepath.Join(f.root, legacyOpener)
	volumeOK(t, os.MkdirAll(filepath.Dir(prior), 0755))
	volumeOK(t, os.Rename(current, prior))
	volumeOK(t, os.Remove(filepath.Dir(current)))
	volumeOK(t, hostVolumesCmd(f.args()))
	checkVolumeViewer(t, prior, volumeBytes(t, f.opener))
	checkVolumeViewer(t, filepath.Join(f.backup, filepath.Base(legacyOpener)), f.old)
	if _, err := os.Stat(current); !errors.Is(err, os.ErrNotExist) {
		t.Fatal("created an extra viewer")
	}
}
