// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestMacWidgetService(t *testing.T) {
	root := t.TempDir()
	const cache = "System/Library/xpc/launchd.plist"
	const agent = "/System/Library/LaunchAgents/com.apple.chronod.plist"
	const program = "/System/Library/PrivateFrameworks/ChronoCore.framework/Support/chronod"
	job := map[string]any{
		"Label":            "com.apple.chronod",
		"ProgramArguments": []any{program},
		"MachServices": map[string]any{
			"com.apple.chronoservices":                true,
			"com.apple.chrono.widgetcenterconnection": true,
		},
		"KeepAlive":    map[string]any{"Crashed": true},
		"RunAtLoad":    false,
		"LaunchEvents": map[string]any{"com.apple.notifyd.matching": map[string]any{}},
	}
	write := func(name string, data []byte, mode os.FileMode) {
		t.Helper()
		path := filepath.Join(root, name)
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, data, mode); err != nil {
			t.Fatal(err)
		}
	}
	read := func(name string) map[string]any {
		t.Helper()
		data, err := os.ReadFile(filepath.Join(root, name))
		if err != nil {
			t.Fatal(err)
		}
		var result map[string]any
		if _, err := plist.Unmarshal(data, &result); err != nil {
			t.Fatal(err)
		}
		return result
	}
	jobs := map[string]any{agent: job}
	for name, obj := range map[string]any{agent: job, cache: map[string]any{"LaunchDaemons": jobs}} {
		data, err := plist.Marshal(obj, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		write(name, data, 0o644)
	}
	write(program, nil, 0o755)
	if err := pruneMacLaunchd(root); err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(read(cache)["LaunchDaemons"].(map[string]any)[agent], job) {
		t.Error("launchd cache lost the stock widget service")
	}
	if !reflect.DeepEqual(read(agent), job) {
		t.Error("LaunchAgents lost the stock widget service")
	}
	// The regular missing-executable filter still applies to this core agent.
	if err := os.Remove(filepath.Join(root, program)); err != nil {
		t.Fatal(err)
	}
	if err := pruneMacLaunchd(root); err != nil {
		t.Fatal(err)
	}
	if _, ok := read(cache)["LaunchDaemons"].(map[string]any)[agent]; ok {
		t.Error("registered chronod without an executable")
	}
	if _, err := os.Stat(filepath.Join(root, agent)); !os.IsNotExist(err) {
		t.Error("installed a job file without chronod")
	}
}

func TestRestoreMacWidgetsUpgradesExistingRoot(t *testing.T) {
	root := t.TempDir()
	const cache = "System/Library/xpc/launchd.plist"
	const orig = cache + ".orig"
	const agent = "/System/Library/LaunchAgents/com.apple.chronod.plist"
	const program = "/System/Library/PrivateFrameworks/ChronoCore.framework/Support/chronod"
	job := map[string]any{
		"Label":            "com.apple.chronod",
		"ProgramArguments": []any{program},
		"MachServices":     map[string]any{"com.apple.chronoservices": true},
		"RunAtLoad":        true,
	}
	keep := map[string]any{"Label": "com.apple.Dock", "ProgramArguments": []any{"/System/Library/CoreServices/Dock.app/Contents/MacOS/Dock"}}
	write := func(name string, obj any) {
		t.Helper()
		path := filepath.Join(root, name)
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
		var data []byte
		if obj != nil {
			var err error
			data, err = plist.Marshal(obj, plist.BinaryFormat)
			if err != nil {
				t.Fatal(err)
			}
		}
		if err := os.WriteFile(path, data, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	write(orig, map[string]any{"LaunchDaemons": map[string]any{agent: job, "/System/Library/LaunchAgents/com.apple.Dock.plist": keep}})
	write(cache, map[string]any{"LaunchDaemons": map[string]any{"/System/Library/LaunchAgents/com.apple.Dock.plist": keep}})
	write(program, nil)

	if err := restoreMacWidgets(root); err != nil {
		t.Fatalf("restoreMacWidgets: %v", err)
	}
	var doc map[string]any
	raw, err := os.ReadFile(filepath.Join(root, cache))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	lds := doc["LaunchDaemons"].(map[string]any)
	if !reflect.DeepEqual(lds[agent], job) {
		t.Fatal("chronod was not restored into launchd.plist")
	}
	if !reflect.DeepEqual(lds["/System/Library/LaunchAgents/com.apple.Dock.plist"], keep) {
		t.Fatal("existing Dock entry was clobbered")
	}
	if _, err := os.Stat(filepath.Join(root, agent)); err != nil {
		t.Fatalf("chronod LaunchAgent plist missing: %v", err)
	}
}
