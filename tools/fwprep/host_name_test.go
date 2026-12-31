// SPDX-License-Identifier: GPL-3.0-or-later

// Tuxintosh: synthetic Intel markers and preferences only.
package main

import (
	"bytes"
	"os"
	"path/filepath"
	"reflect"
	"syscall"
	"testing"

	"github.com/blacktop/go-plist"
	"golang.org/x/sys/unix"
)

const exampleName = "Tuxintosh PC"

func nameFixture(t *testing.T, format int, prefs map[string]any) (string, string) {
	t.Helper()
	root := t.TempDir()
	for _, d := range []string{hostNameDir, registryDir} {
		if err := os.MkdirAll(filepath.Join(root, d), 0755); err != nil {
			t.Fatal(err)
		}
	}
	fixture := "machine=" + intelModel + "\nboard=" + intelModel + "\nkern_version=Darwin Kernel Version 25.6.0: test/RELEASE_X86_64\napfs_container=disk1\n"
	if err := os.WriteFile(filepath.Join(root, registryDir, identityFile), []byte(fixture), 0644); err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(root, hostNameDir, "preferences.plist")
	raw, err := plist.Marshal(prefs, format)
	if err != nil {
		t.Fatal(err)
	}
	if err = os.WriteFile(path, raw, 0640); err != nil {
		t.Fatal(err)
	}
	return root, path
}

func TestHostNamePreservation(t *testing.T) {
	for _, format := range []int{plist.XMLFormat, plist.BinaryFormat} {
		for _, target := range []string{exampleName, "Développement"} {
			sys := map[string]any{"ComputerName": "Old", "ComputerNameEncoding": uint64(11), "Other": "kept"}
			prefs := map[string]any{"__VERSION__": uint64(20191120), "System": map[string]any{"System": sys,
				"Network": map[string]any{"HostNames": map[string]any{"LocalHostName": "old"}}},
				"NetworkServices": []any{uint64(12), true, []byte{1, 3, 6}, "测试"}}
			root, path := nameFixture(t, format, prefs)
			args := []string{"-root", root, "-name", target}
			attrs := map[string][]byte{"user.idroid.owner": {0xf5, 1, 0, 0, 20, 0, 0, 0}, "user.idroid.mode": {0x80, 1},
				"user.idroid.flags": {3, 0, 0, 0}, "user.test.opaque": {1, 2, 0, 4}, "user.empty": {}}
			for key, b := range attrs {
				if err := unix.Setxattr(path, key, b, 0); err != nil {
					t.Fatal(err)
				}
			}
			old, err := os.Stat(path)
			if err != nil {
				t.Fatal(err)
			}
			if err = hostNameCmd(args); err != nil {
				t.Fatal(err)
			}
			after, err := os.Stat(path)
			if err != nil || os.SameFile(old, after) || old.Mode() != after.Mode() {
				t.Fatal("wrong file identity or permissions", err)
			}
			a, b := old.Sys().(*syscall.Stat_t), after.Sys().(*syscall.Stat_t)
			if a.Uid != b.Uid || a.Gid != b.Gid {
				t.Fatal("ownership changed")
			}
			for key, v := range attrs {
				buf := make([]byte, 64)
				n, err := unix.Getxattr(path, key, buf)
				if err != nil || !bytes.Equal(buf[:n], v) {
					t.Fatal(key, err)
				}
			}
			data, err := os.ReadFile(path)
			if err != nil {
				t.Fatal(err)
			}
			sys["ComputerName"] = target
			sys["ComputerNameEncoding"] = uint64(0)
			if target != exampleName {
				sys["ComputerNameEncoding"] = uint64(0x08000100)
			}
			var check map[string]any
			if fmt, err := plist.Unmarshal(data, &check); err != nil || fmt != format || !reflect.DeepEqual(prefs, check) {
				t.Fatal("unrelated preferences changed", err, check)
			}
			if err = hostNameCmd(args); err != nil {
				t.Fatal(err)
			}
			if unchanged, err := os.Stat(path); err != nil || !os.SameFile(after, unchanged) || !after.ModTime().Equal(unchanged.ModTime()) {
				t.Fatal("rewrote correct name", err)
			}
			if list, err := os.ReadDir(filepath.Dir(path)); err != nil || len(list) != 1 {
				t.Fatal("stage file left behind", err)
			}
		}
	}
}

func TestHostNameMinimal(t *testing.T) {
	root, path := nameFixture(t, plist.XMLFormat, map[string]any{"__VERSION__": uint64(20191120)})
	if err := hostNameCmd([]string{"-root", root, "-name", exampleName}); err != nil {
		t.Fatal(err)
	}
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var prefs map[string]any
	if _, err = plist.Unmarshal(data, &prefs); err != nil {
		t.Fatal(err)
	}
	item := prefs["System"].(map[string]any)["System"].(map[string]any)
	if item["ComputerName"] != exampleName || item["ComputerNameEncoding"] != uint64(0) || prefs["__VERSION__"] != uint64(20191120) {
		t.Fatal("invalid name or encoding")
	}
}

func TestHostNameRefusal(t *testing.T) {
	for _, test := range []string{"invalid", "linked", "linked-parent", "hardlink", "foreign", "locked", "empty", "control", "malformed", "malformed-sub"} {
		t.Run(test, func(t *testing.T) {
			prefs := map[string]any{"__VERSION__": uint64(20191120)}
			if test == "malformed" {
				prefs["System"] = "foreign"
			}
			if test == "malformed-sub" {
				prefs["System"] = map[string]any{"System": uint64(12)}
			}
			root, path := nameFixture(t, plist.BinaryFormat, prefs)
			name := exampleName
			var err error
			switch test {
			case "invalid":
				err = os.WriteFile(path, []byte("malformed"), 0644)
			case "linked":
				if err = os.Rename(path, path+".old"); err == nil {
					err = os.Symlink(path+".old", path)
				}
			case "linked-parent":
				p := filepath.Dir(path)
				if err = os.Rename(p, p+".old"); err == nil {
					err = os.Symlink(p+".old", p)
				}
			case "hardlink":
				err = os.Link(path, path+".old")
			case "foreign":
				err = os.WriteFile(filepath.Join(root, registryDir, identityFile), []byte("machine=MacBookAir10,1"), 0644)
			case "locked":
				f, e := os.Open(filepath.Dir(path))
				if e != nil {
					t.Fatal(e)
				}
				defer f.Close()
				err = unix.Flock(int(f.Fd()), unix.LOCK_EX|unix.LOCK_NB)
			case "empty":
				name = "  "
			case "control":
				name = "bad\nname"
			}
			if err != nil {
				t.Fatal(err)
			}
			old, err := os.ReadFile(path)
			if err != nil {
				t.Fatal(err)
			}
			if err = hostNameCmd([]string{"-root", root, "-name", name}); err == nil {
				t.Fatal("invalid configuration accepted")
			}
			if data, err := os.ReadFile(path); err != nil || !bytes.Equal(old, data) {
				t.Fatal("changed preferences", err)
			}
		})
	}
}

func TestHostNameMigrateDefault(t *testing.T) {
	for _, current := range []string{"Apfelkern PC (Native)", "Office Mac", "Tuxintosh PC"} {
		root, path := nameFixture(t, plist.BinaryFormat, map[string]any{"System": map[string]any{"System": map[string]any{"ComputerName": current}}})
		before, err := os.Stat(path)
		if err != nil {
			t.Fatal(err)
		}
		for i := 0; i < 2; i++ {
			if err := hostNameCmd([]string{"-root", root, "-migrate-default"}); err != nil {
				t.Fatal(err)
			}
			after, err := os.Stat(path)
			if err != nil {
				t.Fatal(err)
			}
			if (i > 0 || current != "Apfelkern PC (Native)") && !os.SameFile(before, after) {
				t.Fatal("rewrote an existing name")
			}
			before = after
		}
		raw, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		var obj map[string]any
		if _, err := plist.Unmarshal(raw, &obj); err != nil {
			t.Fatal(err)
		}
		want := current
		if current == "Apfelkern PC (Native)" {
			want = exampleName
		}
		if obj["System"].(map[string]any)["System"].(map[string]any)["ComputerName"] != want {
			t.Fatal("name migration failed")
		}
	}
}
