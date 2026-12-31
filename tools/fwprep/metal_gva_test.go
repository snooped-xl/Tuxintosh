// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"crypto/sha256"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"golang.org/x/sys/unix"
)

func checkMetalGVA(t *testing.T, dir string) {
	t.Helper()
	list, err := os.ReadDir(dir)
	metalOK(t, err)
	if len(list) != 1 || list[0].Name() != "com.apple.AppleGVA.plist" {
		t.Fatalf("unexpected preferences: %v", list)
	}
	name := filepath.Join(dir, metalGVAName)
	info, err := os.Lstat(name)
	metalOK(t, err)
	b, err := os.ReadFile(name)
	metalOK(t, err)
	// The kernel requires the canonical single-key XML, including its final LF.
	if info.Mode() != 0o644 || fmt.Sprintf("%x", sha256.Sum256(b)) != "a832db358119e317a1e746e93f2dffa4b50c1b63163dd59e47ba24c633b49b53" {
		t.Fatalf("unexpected mode %v or bytes: %q", info.Mode(), b)
	}
	var owner [8]byte
	n, err := unix.Getxattr(name, "user.idroid.owner", owner[:])
	metalOK(t, err)
	if n != 8 || owner != [8]byte{} {
		t.Fatalf("wrong guest owner: %x (%d bytes)", owner, n)
	}
}

func TestMetalGVA(t *testing.T) {
	for _, first := range []string{"fresh", "previously skipped"} {
		t.Run(first, func(t *testing.T) {
			root, src, want := metalFixture(t)
			dir := filepath.Join(root, "Library/Preferences")
			metalOK(t, os.MkdirAll(dir, 0755))
			args := []string{"-root", root, "-bundle", src}
			var warnings bytes.Buffer
			if first == "previously skipped" {
				metalOK(t, prepareMetal(append(args, "-skip-gva"), want, &warnings))
				list, err := os.ReadDir(dir)
				metalOK(t, err)
				if len(list) != 0 {
					t.Fatalf("-skip-gva wrote files: %v", list)
				}
			}
			metalOK(t, prepareMetal(args, want, &warnings))
			if warnings.Len() != 0 {
				t.Fatal(warnings.String())
			}
			checkMetalGVA(t, dir)
		})
	}
}

func TestMetalGVARequiresVerifiedDriver(t *testing.T) {
	for _, what := range []string{"bad source", "bad destination"} {
		t.Run(what, func(t *testing.T) {
			root, src, want := metalFixture(t)
			dir := filepath.Join(root, "Library/Preferences")
			metalOK(t, os.MkdirAll(dir, 0755))
			if what == "bad source" {
				metalOK(t, os.WriteFile(filepath.Join(src, "Contents/Info.plist"), nil, 0600))
			} else {
				metalOK(t, os.Mkdir(filepath.Join(root, metalExtensions, metalBundle), 0755))
			}
			var warnings bytes.Buffer
			if err := prepareMetal([]string{"-root", root, "-bundle", src}, want, &warnings); err == nil {
				t.Fatalf("accepted %s", what)
			}
			list, err := os.ReadDir(dir)
			metalOK(t, err)
			if len(list) != 0 || warnings.Len() != 0 {
				t.Fatalf("preference attempted after %s", what)
			}
		})
	}
}

func TestMetalGVAPreservesExisting(t *testing.T) {
	for _, what := range []string{"setting", "symlink", "dangling", "hard link", "FIFO", "directory", "parent link", "missing parent"} {
		t.Run(what, func(t *testing.T) {
			root, src, want := metalFixture(t)
			dir := filepath.Join(root, "Library/Preferences")
			dst := filepath.Join(dir, metalGVAName)
			outside := t.TempDir()
			other := filepath.Join(outside, "unrelated")
			original := []byte("<plist version=\"1.0\"><dict><key>gvaForceAMDKE</key><false/></dict></plist>")
			metalOK(t, os.WriteFile(other, original, 0600))
			if what != "missing parent" && what != "parent link" {
				metalOK(t, os.MkdirAll(dir, 0755))
			}
			switch what {
			case "setting":
				metalOK(t, os.WriteFile(dst, original, 0600))
			case "symlink":
				metalOK(t, os.Symlink(other, dst))
			case "dangling":
				metalOK(t, os.Symlink(other+".missing", dst))
			case "hard link":
				metalOK(t, os.Link(other, dst))
			case "FIFO":
				metalOK(t, unix.Mkfifo(dst, 0600))
			case "directory":
				metalOK(t, os.Mkdir(dst, 0700))
			case "parent link":
				metalOK(t, os.Mkdir(filepath.Dir(dir), 0755))
				metalOK(t, os.Symlink(outside, dir))
			}
			before, first := os.Lstat(dst)
			var warnings bytes.Buffer
			metalOK(t, prepareMetal([]string{"-root", root, "-bundle", src}, want, &warnings))
			if !strings.Contains(warnings.String(), metalGVAName) {
				t.Fatal("missing warning")
			}
			after, last := os.Lstat(dst)
			if what == "missing parent" || what == "parent link" {
				if !os.IsNotExist(first) || !os.IsNotExist(last) {
					t.Fatal("unexpected creation under missing or linked parent")
				}
			} else {
				metalOK(t, first)
				metalOK(t, last)
				if !os.SameFile(before, after) || before.Mode() != after.Mode() {
					t.Fatal("changed existing preference")
				}
			}
			if what == "setting" {
				other = dst
			}
			b, err := os.ReadFile(other)
			metalOK(t, err)
			list, err := os.ReadDir(outside)
			metalOK(t, err)
			if !bytes.Equal(b, original) || len(list) != 1 {
				t.Fatal("changed preference or external path")
			}
		})
	}
}

func TestMetalGVAPublishRace(t *testing.T) {
	root, src, want := metalFixture(t)
	dir := filepath.Join(root, "Library/Preferences")
	metalOK(t, os.MkdirAll(dir, 0755))
	metalOK(t, installMetal(root, src, want))
	type result struct {
		err     error
		warning string
	}
	start := make(chan struct{})
	results := make(chan result, 8)
	for range cap(results) {
		go func() {
			<-start
			var warnings bytes.Buffer
			err := prepareMetal([]string{"-root", root, "-bundle", src}, want, &warnings)
			results <- result{err, warnings.String()}
		}()
	}
	close(start)
	winners := 0
	for range cap(results) {
		r := <-results
		metalOK(t, r.err)
		if r.warning == "" {
			winners++
		} else if !strings.Contains(r.warning, "file exists") {
			t.Fatal(r.warning)
		}
	}
	if winners != 1 {
		t.Fatalf("got %d successful publishers, want 1", winners)
	}
	checkMetalGVA(t, dir)
}
