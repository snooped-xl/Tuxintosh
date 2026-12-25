// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestMakeSessionUserAdmin(t *testing.T) {
	root := t.TempDir()
	node := filepath.Join(root, "private/var/db/dslocal/nodes/Default")
	os.MkdirAll(filepath.Join(node, "users"), 0o755)
	os.MkdirAll(filepath.Join(node, "groups"), 0o755)
	write := func(path string, v any) {
		raw, err := plist.Marshal(v, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, raw, 0o600); err != nil {
			t.Fatal(err)
		}
	}
	write(filepath.Join(node, "users", intelSessionUser+".plist"), map[string]any{"generateduid": []string{"ID-OF-USER"}})
	groupPath := filepath.Join(node, "groups/admin.plist")
	write(groupPath, map[string]any{"users": []string{"root"}, "groupmembers": []string{"ID-OF-ROOT"}, "gid": []string{"80"}})
	for run := 0; run < 2; run++ { // the second run changes nothing
		if err := makeSessionUserAdmin(root); err != nil {
			t.Fatal(err)
		}
		raw, _ := os.ReadFile(groupPath)
		var group map[string]any
		if _, err := plist.Unmarshal(raw, &group); err != nil {
			t.Fatal(err)
		}
		if !reflect.DeepEqual(group["users"], []any{"root", intelSessionUser}) ||
			!reflect.DeepEqual(group["groupmembers"], []any{"ID-OF-ROOT", "ID-OF-USER"}) ||
			!reflect.DeepEqual(group["gid"], []any{"80"}) {
			t.Fatalf("run %d: %v", run, group)
		}
	}
	if info, _ := os.Stat(groupPath); info.Mode().Perm() != 0o600 {
		t.Fatalf("mode %v", info.Mode().Perm())
	}
}
