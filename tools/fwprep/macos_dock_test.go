// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"os"
	"path/filepath"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestPrepareMacOSAppsDockTile(t *testing.T) {
	for _, tc := range []struct {
		name, identifier string
		mode             os.FileMode
		want             int
	}{
		{"missing", "", 0, 0},
		{"other bundle", "org.example.apps", 0o755, 0},
		{"incomplete", "com.apple.apps.launcher", 0o644, 0},
		{"Apple Apps", "com.apple.apps.launcher", 0o755, 1},
	} {
		t.Run(tc.name, func(t *testing.T) {
			root := t.TempDir()
			db := filepath.Join(root, "System/Library/xpc/launchd.plist")
			for _, dir := range []string{"private/etc", "System/Library/xpc"} {
				if err := os.MkdirAll(filepath.Join(root, dir), 0o755); err != nil {
					t.Fatal(err)
				}
			}
			if err := writePlist(db, map[string]any{"LaunchDaemons": map[string]any{}}); err != nil {
				t.Fatal(err)
			}
			if tc.identifier != "" {
				bundle := filepath.Join(root, "System/Applications/Apps.app/Contents")
				if err := os.MkdirAll(filepath.Join(bundle, "MacOS"), 0o755); err != nil {
					t.Fatal(err)
				}
				if err := writePlist(filepath.Join(bundle, "Info.plist"), map[string]any{
					"CFBundleIdentifier": tc.identifier, "CFBundleExecutable": "Apps",
				}); err != nil {
					t.Fatal(err)
				}
				if err := os.WriteFile(filepath.Join(bundle, "MacOS/Apps"), []byte("stub"), tc.mode); err != nil {
					t.Fatal(err)
				}
			}
			dock := filepath.Join(root, "Users/darwin/Library/Preferences/com.apple.dock.plist")
			prepare := func() []byte {
				t.Helper()
				if err := prepareMacOSData(root); err != nil {
					t.Fatal(err)
				}
				raw, err := os.ReadFile(dock)
				if err != nil {
					t.Fatal(err)
				}
				return raw
			}
			var prefs map[string]any
			if _, err := plist.Unmarshal(prepare(), &prefs); err != nil {
				t.Fatal(err)
			}
			count := 0
			for _, entry := range prefs["persistent-apps"].([]any) {
				tile := entry.(map[string]any)["tile-data"].(map[string]any)
				if tile["file-data"].(map[string]any)["_CFURLString"] == "file:///System/Applications/Apps.app" {
					count++
				}
			}
			if count != tc.want {
				t.Fatalf("got %d Apps tiles, want %d", count, tc.want)
			}
			if tc.want != 0 {
				// Removing the tile and customizing the Dock must survive another setup.
				custom, err := plist.Marshal(map[string]any{"persistent-apps": []any{}, "autohide": true}, plist.BinaryFormat)
				if err != nil {
					t.Fatal(err)
				}
				if err := os.WriteFile(dock, custom, 0o600); err != nil {
					t.Fatal(err)
				}
				if !bytes.Equal(prepare(), custom) {
					t.Fatal("rewrote a customized Dock")
				}
			}
		})
	}
}
