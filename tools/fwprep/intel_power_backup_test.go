// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"bytes"
	"errors"
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/blacktop/go-plist"
	"golang.org/x/sys/unix"
)

type powerFixture struct {
	root, backup, cache, file, unrelated string
	stock, active                        map[string]any
	initial                              []byte
}

func powerRead(t *testing.T, path string) []byte {
	t.Helper()
	b, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func powerWrite(t *testing.T, path string, b []byte) {
	t.Helper()
	if err := os.WriteFile(path+".stage", b, 0444); err != nil {
		t.Fatal(err)
	}
	if err := os.Rename(path+".stage", path); err != nil {
		t.Fatal(err)
	}
}

func powerEncode(t *testing.T, value any, format int) []byte {
	t.Helper()
	b, err := plist.Marshal(value, format)
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func newPowerFixture(t *testing.T) *powerFixture {
	t.Helper()
	dir := t.TempDir()
	f := &powerFixture{root: filepath.Join(dir, "root"), backup: filepath.Join(dir, "saved")}
	f.cache = filepath.Join(f.root, "System/Library/xpc", powerCacheName)
	f.file = filepath.Join(f.root, powerJob)
	f.unrelated = filepath.Join(f.root, hearingAgent)
	program := filepath.Join(f.root, powerProgram)
	for _, name := range []string{f.cache, f.file, program, f.unrelated} {
		if err := os.MkdirAll(filepath.Dir(name), 0755); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.WriteFile(program, []byte("placeholder"), 0555); err != nil {
		t.Fatal(err)
	}
	f.stock = map[string]any{"Label": "com.apple.powerd", "Program": powerProgram,
		"MachServices":     map[string]any{"com.apple.PowerManagement.control": true, "com.apple.iokit.powerdxpc": true},
		"JetsamProperties": map[string]any{"JetsamPriority": int64(-100)}}
	f.active = map[string]any{"LaunchDaemons": map[string]any{hearingAgent: map[string]any{"Label": "hearing"}, "other": map[string]any{"Label": "custom"}},
		"Unrelated": map[string]any{"settings": []any{true, "unchanged", []byte{0, 1, 2}}}}
	powerWrite(t, f.cache+".orig", powerEncode(t, map[string]any{"LaunchDaemons": map[string]any{powerJob: f.stock}}, plist.BinaryFormat))
	f.initial = append(powerEncode(t, f.active, plist.XMLFormat), '\n', '\n')
	powerWrite(t, f.cache, f.initial)
	powerWrite(t, f.unrelated, []byte("original sibling"))
	return f
}

func (f *powerFixture) run(undo bool) error {
	flag := "-power"
	if undo {
		flag = "-power-rollback"
	}
	return intelCmd([]string{flag, f.root, "-power-backup", f.backup})
}

func (f *powerFixture) checkOff(t *testing.T) {
	t.Helper()
	if !bytes.Equal(powerRead(t, f.cache), f.initial) {
		t.Fatal("initial bytes not restored")
	}
	if _, err := os.Lstat(f.file); !errors.Is(err, os.ErrNotExist) {
		t.Fatal("unexpected power file", err)
	}
}

func TestSavedPowerRoundTrip(t *testing.T) {
	f := newPowerFixture(t)
	before, _ := os.Stat(f.cache)
	if err := f.run(true); err == nil {
		t.Fatal("restored without explicit backup")
	}
	f.checkOff(t)
	if err := f.run(false); err != nil {
		t.Fatal(err)
	}
	applied := powerRead(t, f.cache)
	live, _ := os.Stat(f.cache)
	saved, _ := os.Stat(filepath.Join(f.backup, powerCacheName))
	if !os.SameFile(before, saved) || !bytes.Equal(powerRead(t, filepath.Join(f.backup, powerCacheName)), f.initial) {
		t.Fatal("lost original")
	}
	doc, jobs, err := powerDocument(applied)
	if err != nil || !reflect.DeepEqual(jobs[powerJob], f.stock) {
		t.Fatal("stock job missing", err)
	}
	delete(jobs, powerJob)
	if !reflect.DeepEqual(doc, f.active) {
		t.Fatal("unrelated cache entry changed")
	}
	if err := f.run(false); err != nil {
		t.Fatal(err)
	}
	again, _ := os.Stat(f.cache)
	if !os.SameFile(live, again) {
		t.Fatal("rewrote identical active cache")
	}
	powerWrite(t, f.unrelated, []byte("changed sibling"))
	for i := 0; i < 2; i++ {
		if err := f.run(true); err != nil {
			t.Fatal(err)
		}
		f.checkOff(t)
		after, _ := os.Stat(f.cache)
		if !os.SameFile(before, after) || before.Mode() != after.Mode() || before.ModTime() != after.ModTime() {
			t.Fatal("original inode changed")
		}
		if string(powerRead(t, f.unrelated)) != "changed sibling" {
			t.Fatal("rolled back sibling")
		}
	}
}

func TestSavedPowerPreexisting(t *testing.T) {
	for _, which := range []string{"cache", "file", "both", "custom-cache", "custom-file", "provider", "legacy-install", "inside", "symlink"} {
		t.Run(which, func(t *testing.T) {
			f := newPowerFixture(t)
			jobs := f.active["LaunchDaemons"].(map[string]any)
			switch which {
			case "cache", "both":
				jobs[powerJob] = f.stock
			case "custom-cache":
				jobs[powerJob] = map[string]any{"Label": "custom"}
			case "custom-file":
				powerWrite(t, f.file, []byte("custom file"))
			case "provider":
				jobs["provider"] = map[string]any{"MachServices": map[string]any{"com.apple.iokit.powerdxpc": true}}
			case "inside":
				f.backup = filepath.Join(f.root, "saved")
			case "symlink":
				if err := os.Symlink(f.unrelated, f.file); err != nil {
					t.Fatal(err)
				}
			}
			if which == "both" || which == "file" {
				powerWrite(t, f.file, powerEncode(t, f.stock, plist.XMLFormat))
			}
			powerWrite(t, f.cache, powerEncode(t, f.active, plist.BinaryFormat))
			if which == "legacy-install" {
				if err := intelCmd([]string{"-power", f.root}); err != nil {
					t.Fatal(err)
				}
			}
			cache := powerRead(t, f.cache)
			file, _ := os.ReadFile(f.file)
			if f.run(false) == nil || f.run(true) == nil {
				t.Fatal("accepted a preexisting job or unsafe destination")
			}
			now, _ := os.ReadFile(f.file)
			if !bytes.Equal(powerRead(t, f.cache), cache) || !bytes.Equal(now, file) {
				t.Fatal("changed guest files")
			}
			if _, err := os.Lstat(f.backup); !os.IsNotExist(err) {
				t.Fatal("created backup for refused operation")
			}
		})
	}
}

func TestSavedPowerChanges(t *testing.T) {
	for _, which := range []string{"another-job", "unrelated-key", "custom-cache", "custom-file", "same-job-new-inode", "missing-file", "stock", "backup", "receipt", "other-root"} {
		t.Run(which, func(t *testing.T) {
			f := newPowerFixture(t)
			if err := f.run(false); err != nil {
				t.Fatal(err)
			}
			doc, jobs, err := powerDocument(powerRead(t, f.cache))
			if err != nil {
				t.Fatal(err)
			}
			switch which {
			case "another-job", "unrelated-key", "custom-cache":
				if which == "another-job" {
					jobs["other"] = map[string]any{"Label": "replacement"}
				}
				if which == "unrelated-key" {
					doc["Unrelated"] = "edited"
				}
				if which == "custom-cache" {
					jobs[powerJob].(map[string]any)["KeepAlive"] = true
				}
				powerWrite(t, f.cache, powerEncode(t, doc, plist.BinaryFormat))
			case "custom-file":
				powerWrite(t, f.file, []byte("custom"))
			case "same-job-new-inode":
				powerWrite(t, f.file, powerRead(t, f.file))
			case "missing-file":
				if err := os.Remove(f.file); err != nil {
					t.Fatal(err)
				}
			case "stock":
				powerWrite(t, f.cache+".orig", powerRead(t, f.cache+".orig"))
			case "backup":
				powerWrite(t, filepath.Join(f.backup, powerCacheName), []byte("wrong backup"))
			case "receipt":
				powerWrite(t, filepath.Join(f.backup, powerReceiptName), []byte("wrong receipt"))
			case "other-root":
				other := newPowerFixture(t)
				other.backup = f.backup
				f = other
			}
			cache := powerRead(t, f.cache)
			file, _ := os.ReadFile(f.file)
			if err := f.run(true); err == nil {
				t.Fatal("accepted drift")
			}
			now, _ := os.ReadFile(f.file)
			if !bytes.Equal(powerRead(t, f.cache), cache) || !bytes.Equal(now, file) {
				t.Fatal("clobbered edits")
			}
		})
	}
}

func TestSavedPowerInterrupted(t *testing.T) {
	for _, tc := range []struct {
		name         string
		undo, abrupt bool
	}{
		{"apply", false, false}, {"undo", true, false}, {"interrupted-apply", false, true}, {"interrupted-undo", true, true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			f := newPowerFixture(t)
			if tc.undo {
				if err := f.run(false); err != nil {
					t.Fatal(err)
				}
			}
			n := 0
			inject := func(a int, b string, c int, d string, flags uint) error {
				n++
				if n == 2 || (n > 2 && tc.abrupt) {
					return unix.EIO
				}
				return unix.Renameat2(a, b, c, d, flags)
			}
			if err := exchangeIntelPower(f.root, f.backup, tc.undo, inject); !errors.Is(err, unix.EIO) {
				t.Fatal(err)
			}
			if !tc.abrupt && !tc.undo {
				f.checkOff(t)
			}
			if !tc.abrupt && tc.undo {
				if _, err := os.Stat(f.file); err != nil {
					t.Fatal(err)
				}
				_, jobs, err := powerDocument(powerRead(t, f.cache))
				if err != nil || !reflect.DeepEqual(jobs[powerJob], f.stock) {
					t.Fatal("incomplete compensation", err)
				}
			}
			if err := f.run(true); err != nil {
				t.Fatal(err)
			}
			f.checkOff(t)
		})
	}
}

func TestSavedPowerBinary(t *testing.T) {
	f := newPowerFixture(t)
	f.initial = powerEncode(t, f.active, plist.BinaryFormat)
	powerWrite(t, f.cache, f.initial)
	for i := 0; i < 2; i++ {
		if err := f.run(false); err != nil {
			t.Fatal(err)
		}
		if err := f.run(true); err != nil {
			t.Fatal(err)
		}
		f.checkOff(t)
	}
}

func TestSavedPowerArguments(t *testing.T) {
	f := newPowerFixture(t)
	for _, args := range [][]string{
		{"-power-rollback", f.root},
		{"-power-backup", f.backup},
		{"-power", f.root, "-power-rollback", f.root, "-power-backup", f.backup},
		{"-power", f.root, "-power-backup", f.backup, "-registry", f.root},
		{"-power", f.root, "-power-backup", f.backup, "other"},
	} {
		if intelCmd(args) == nil {
			t.Fatal("accepted invalid arguments")
		}
		f.checkOff(t)
	}
}
