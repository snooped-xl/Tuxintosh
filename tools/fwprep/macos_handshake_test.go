// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/blacktop/go-plist"
)

// An agent that waits for its launch event streams before it accepts connections keeps
// them. Its timers and notifications go, and so do all the triggers of any other agent.
func TestMacAgentHandshakeEvents(t *testing.T) {
	root := t.TempDir()
	const cache = "System/Library/xpc/launchd.plist"
	const dir = "/System/Library/LaunchAgents/"
	const service = "com.apple.networkserviceproxy"
	handshake := map[string]any{
		service:                                 map[string]any{"SendMessage": map[string]any{"MessageID": uint64(0)}},
		service + ".file-descriptor-maintainer": map[string]any{"new-handles": map[string]any{"handles-array": []any{}}},
	}
	job := func(label string) map[string]any {
		events := map[string]any{
			"com.apple.xpc.activity":     map[string]any{"refresh": map[string]any{"Interval": uint64(43200)}},
			"com.apple.notifyd.matching": map[string]any{"reset": map[string]any{"Notification": "reset"}},
		}
		for stream, event := range handshake {
			events[stream] = event
		}
		return map[string]any{
			"Label": label, "Program": "/usr/libexec/agent", "RunAtLoad": true, "KeepAlive": true,
			"StartInterval": uint64(60), "LaunchEvents": events, "MachServices": map[string]any{label: true},
		}
	}
	write := func(name string, value any) {
		t.Helper()
		data, err := plist.Marshal(value, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		path := filepath.Join(root, name)
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, data, 0o644); err != nil {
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
	// The file name of the real job differs from its label.
	proxy, control := dir+service+"-osx.plist", dir+"com.example.agent.plist"
	jobs := map[string]any{proxy: job(service), control: job("com.example.agent")}
	write(cache, map[string]any{"LaunchDaemons": jobs})
	for name, value := range jobs {
		write(name, value)
	}
	write("usr/libexec/agent", map[string]any{})
	// The second pass starts from the saved originals.
	for pass := 0; pass < 2; pass++ {
		if err := pruneMacLaunchd(root); err != nil {
			t.Fatal(err)
		}
		cached := read(cache)["LaunchDaemons"].(map[string]any)
		for name, want := range map[string]any{proxy: handshake, control: nil} {
			for place, got := range map[string]map[string]any{"cache": cached[name].(map[string]any), "file": read(name)} {
				if events := got["LaunchEvents"]; !reflect.DeepEqual(events, want) {
					t.Errorf("pass %d, %s of %s: LaunchEvents %v, want %v", pass, place, name, events, want)
				}
				for _, key := range []string{"RunAtLoad", "KeepAlive", "StartInterval"} {
					if _, ok := got[key]; ok {
						t.Errorf("pass %d, %s of %s kept %s", pass, place, name, key)
					}
				}
				if got["MachServices"] == nil {
					t.Errorf("pass %d, %s of %s lost MachServices", pass, place, name)
				}
			}
		}
	}
}
