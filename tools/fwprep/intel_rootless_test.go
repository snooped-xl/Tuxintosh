// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"errors"
	"os"
	"path/filepath"
	"syscall"
	"testing"
)

func classOf(t *testing.T, path string) string {
	t.Helper()
	b := make([]byte, 128)
	n, err := syscall.Getxattr(path, storageClassXattr, b)
	if errors.Is(err, syscall.ENODATA) {
		return ""
	}
	if err != nil {
		t.Fatal(err)
	}
	return string(b[:n])
}

func TestParseStorageClasses(t *testing.T) {
	list := "# a comment\n" +
		"\t\t\t\t/Applications/One.app\n" +
		"Staging\t\t/private/var/db/staging\n" +
		"*\t\t\t\t/private/var/db/open\n" +
		"Two Words\t/Library/With Space/dir\n" +
		"Relative\t\tnot/absolute\n" +
		"\n"
	got := parseStorageClasses([]byte(list))
	want := []storageClass{
		{"Staging", "/private/var/db/staging"},
		{"Two Words", "/Library/With Space/dir"},
	}
	if len(got) != len(want) {
		t.Fatalf("got %v, want %v", got, want)
	}
	for i := range want {
		if got[i] != want[i] {
			t.Errorf("line %d: got %v, want %v", i, got[i], want[i])
		}
	}
}

func TestApplyStorageClasses(t *testing.T) {
	root := t.TempDir()
	probe := filepath.Join(root, "probe")
	if err := os.WriteFile(probe, nil, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := syscall.Setxattr(probe, storageClassXattr, []byte("x"), 0); err != nil {
		t.Skipf("the file system of the test folder has no user attributes: %v", err)
	}
	mk := func(rel string, mode os.FileMode) string {
		p := filepath.Join(root, rel)
		if err := os.MkdirAll(p, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.Chmod(p, mode); err != nil {
			t.Fatal(err)
		}
		return p
	}
	staging := mk("private/var/db/staging", 0o700)
	locked := mk("private/var/db/locked", 0o555)
	open := mk("private/var/db/open", 0o755)
	plain := mk("Applications/One.app", 0o755)
	outside := mk("outside", 0o755)
	if err := os.Symlink(outside, filepath.Join(root, "private/var/db/link")); err != nil {
		t.Fatal(err)
	}
	list := "\t\t\t\t/Applications/One.app\n" +
		"Staging\t\t/private/var/db/staging\n" +
		"Locked\t\t/private/var/db/locked\n" +
		"*\t\t\t\t/private/var/db/open\n" +
		"Missing\t\t/private/var/db/missing\n" +
		"Link\t\t/private/var/db/link\n" +
		"Up\t\t/private/var/db/staging/../open\n"
	if err := os.MkdirAll(filepath.Join(root, filepath.Dir(rootlessList)), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, rootlessList), []byte(list), 0o444); err != nil {
		t.Fatal(err)
	}
	// Twice: the step runs again on a root that has the classes.
	for i := 0; i < 2; i++ {
		if err := applyStorageClasses(root); err != nil {
			t.Fatal(err)
		}
	}
	for path, want := range map[string]string{staging: "Staging", locked: "Locked", open: "", plain: "", outside: ""} {
		if got := classOf(t, path); got != want {
			t.Errorf("%s: class %q, want %q", path, got, want)
		}
	}
	if st, err := os.Stat(locked); err != nil || st.Mode().Perm() != 0o555 {
		t.Errorf("the mode of the folder with no write access changed: %v %v", st.Mode().Perm(), err)
	}
}

func TestApplyStorageClassesWithNoList(t *testing.T) {
	if err := applyStorageClasses(t.TempDir()); err != nil {
		t.Fatal(err)
	}
}
