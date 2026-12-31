// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"crypto/sha256"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func metalOK(t *testing.T, err error) {
	t.Helper()
	if err != nil {
		t.Fatal(err)
	}
}

// All tests use ordinary temporary files. No guest image or driver is needed.
func metalFixture(t *testing.T) (string, string, map[string]metalFile) {
	t.Helper()
	root, src := t.TempDir(), t.TempDir()
	metalOK(t, os.MkdirAll(filepath.Join(root, metalExtensions), 0755))
	want := make(map[string]metalFile)
	for name, spec := range metalFiles {
		payload := []byte(name)
		if spec.size == 0 {
			payload = nil
		}
		path := filepath.Join(src, name)
		metalOK(t, os.MkdirAll(filepath.Dir(path), 0755))
		metalOK(t, os.WriteFile(path, payload, 0600))
		want[name] = metalFile{int64(len(payload)), fmt.Sprintf("%x", sha256.Sum256(payload)), spec.mode}
	}
	return root, src, want
}

func installMetal(root, src string, want map[string]metalFile) error {
	return prepareMetal([]string{"-root", root, "-bundle", src, "-skip-gva"}, want, io.Discard)
}

func TestMetalInstall(t *testing.T) {
	root, src, want := metalFixture(t)
	ext := filepath.Join(root, metalExtensions)
	dst := filepath.Join(ext, metalBundle)
	metalOK(t, installMetal(root, src, want))
	before, err := os.Stat(dst)
	metalOK(t, err)
	for name, spec := range want {
		path := filepath.Join(dst, name)
		srcData, err := os.ReadFile(filepath.Join(src, name))
		metalOK(t, err)
		data, err := os.ReadFile(path)
		metalOK(t, err)
		info, err := os.Lstat(path)
		metalOK(t, err)
		if !bytes.Equal(srcData, data) || info.Mode() != spec.mode {
			t.Fatalf("wrong data or permissions in %s", name)
		}
	}
	metalOK(t, installMetal(root, src, want))
	after, err := os.Stat(dst)
	metalOK(t, err)
	if !os.SameFile(before, after) {
		t.Fatal("a second installation replaced the bundle")
	}
}

func TestMetalConcurrentInstall(t *testing.T) {
	root, src, want := metalFixture(t)
	results := make(chan error, 6)
	for range cap(results) {
		go func() { results <- installMetal(root, src, want) }()
	}
	for range cap(results) {
		metalOK(t, <-results)
	}
	entries, err := os.ReadDir(filepath.Join(root, metalExtensions))
	metalOK(t, err)
	if len(entries) != 1 || entries[0].Name() != metalBundle {
		t.Fatalf("unexpected entries after installation: %v", entries)
	}
}

func TestMetalRefusesConflicts(t *testing.T) {
	for _, what := range []string{"changed file", "extra file", "missing file", "empty bundle", "ordinary file", "wrong permissions"} {
		t.Run(what, func(t *testing.T) {
			root, src, want := metalFixture(t)
			dst := filepath.Join(root, metalExtensions, metalBundle)
			path := filepath.Join(dst, "Contents/Info.plist")
			switch what {
			case "empty bundle":
				metalOK(t, os.Mkdir(dst, 0755))
			case "ordinary file":
				metalOK(t, os.WriteFile(dst, []byte("keep"), 0644))
			default:
				metalOK(t, installMetal(root, src, want))
				switch what {
				case "changed file":
					metalOK(t, os.WriteFile(path, []byte("contents/Info.plist"), 0644))
				case "extra file":
					metalOK(t, os.WriteFile(dst+"/extra", nil, 0644))
				case "missing file":
					metalOK(t, os.Remove(path))
				case "wrong permissions":
					metalOK(t, os.Chmod(path, 0777))
				}
			}
			before, err := os.Lstat(dst)
			metalOK(t, err)
			if installMetal(root, src, want) == nil {
				t.Fatal("accepted an incompatible destination")
			}
			after, err := os.Lstat(dst)
			metalOK(t, err)
			if !os.SameFile(before, after) {
				t.Fatal("replaced the conflicting destination")
			}
		})
	}
}

func TestMetalRefusesLinks(t *testing.T) {
	for _, what := range []string{"source", "source folder", "source file", "hard link", "root", "extensions", "bundle", "destination file"} {
		t.Run(what, func(t *testing.T) {
			root, src, want := metalFixture(t)
			ext := filepath.Join(root, metalExtensions)
			dst := filepath.Join(ext, metalBundle)
			path := filepath.Join(src, "Contents/Info.plist")
			outside := filepath.Join(t.TempDir(), "outside")
			switch what {
			case "source":
				metalOK(t, os.Symlink(src, outside))
				src = outside
			case "root":
				metalOK(t, os.Symlink(root, outside))
				root = outside
			case "bundle":
				metalOK(t, os.Symlink(src, dst))
			case "hard link":
				metalOK(t, os.Link(path, outside))
			default:
				if what == "source folder" {
					path = filepath.Join(src, "Contents/MacOS")
				} else if what == "extensions" {
					path = ext
				} else if what == "destination file" {
					metalOK(t, installMetal(root, src, want))
					path = filepath.Join(dst, "Contents/Info.plist")
				}
				metalOK(t, os.Rename(path, outside))
				metalOK(t, os.Symlink(outside, path))
			}
			if installMetal(root, src, want) == nil {
				t.Fatal("accepted a link")
			}
			if what != "bundle" && what != "destination file" {
				if _, err := os.Lstat(dst); !os.IsNotExist(err) {
					t.Fatal("unexpected destination after refusal")
				}
			}
		})
	}
}

func TestMetalSourceAndArguments(t *testing.T) {
	root, src, want := metalFixture(t)
	path := filepath.Join(src, "Contents/Info.plist")
	metalOK(t, os.WriteFile(path, []byte("contents/Info.plist"), 0600))
	if err := installMetal(root, src, want); err == nil || !strings.Contains(err.Error(), "SHA-256") {
		t.Fatalf("expected a checksum error, got %v", err)
	}
	for _, args := range [][]string{nil, {"-root", root}, {"-bundle", src},
		{"-root", root, "-bundle", src}, {"-root", root, "-bundle", src, "extra"}} {
		if err := metalCmd(args); err == nil {
			t.Fatalf("accepted invalid arguments or an unverified bundle: %v", args)
		}
	}
	entries, err := os.ReadDir(filepath.Join(root, metalExtensions))
	metalOK(t, err)
	if len(entries) != 0 {
		t.Fatal("failed installation left files behind")
	}
}
