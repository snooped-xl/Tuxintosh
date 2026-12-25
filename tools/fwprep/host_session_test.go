// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"bytes"
	"os"
	"path/filepath"
	"testing"
)

func TestHostSessionUpdate(t *testing.T) {
	binary := "../../build/guest-session/apfelkern-session"
	data, err := os.ReadFile(binary)
	if os.IsNotExist(err) {
		t.Skip("build the session first with scripts/build-session.sh")
	}
	if err != nil {
		t.Fatal(err)
	}
	root := t.TempDir()
	dest := filepath.Join(root, intelSessionProgram)
	if err := os.MkdirAll(filepath.Dir(dest), 0755); err != nil {
		t.Fatal(err)
	}
	if err := updateHostSession(root, binary); err == nil {
		t.Fatal("accepted missing login helper")
	}
	if err := os.Symlink(binary, dest); err != nil {
		t.Fatal(err)
	}
	if err := updateHostSession(root, binary); err == nil {
		t.Fatal("followed symlink")
	}
	if err := os.Remove(dest); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(dest, []byte("foreign"), 0755); err != nil {
		t.Fatal(err)
	}
	if err := updateHostSession(root, binary); err == nil {
		t.Fatal("overwrote an unrelated file")
	}
	if err := os.WriteFile(dest, append(data, 0), 0755); err != nil {
		t.Fatal(err)
	}
	before, err := os.Stat(dest)
	if err != nil {
		t.Fatal(err)
	}
	if err := hostSessionCmd([]string{"-root", root, "-session", binary}); err != nil {
		t.Fatal(err)
	}
	after, err := os.Stat(dest)
	if err != nil || os.SameFile(before, after) || after.Mode() != 0755 {
		t.Fatal("expected an atomic replacement executable", err)
	}
	if got, err := os.ReadFile(dest); err != nil || !bytes.Equal(got, data) {
		t.Fatal("wrong replacement contents", err)
	}
	if err := updateHostSession(root, binary); err != nil {
		t.Fatal(err)
	}
	if info, err := os.Stat(dest); err != nil || !os.SameFile(after, info) {
		t.Fatal("same version was changed")
	}
	if files, err := os.ReadDir(filepath.Dir(dest)); err != nil || len(files) != 1 {
		t.Fatal("unexpected additional files", err)
	}
}
