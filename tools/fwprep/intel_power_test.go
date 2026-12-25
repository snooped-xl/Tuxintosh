// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"bytes"
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestIntelPower(t *testing.T) {
	for _, variant := range []string{"single", "full", "missing", "provider", "modified", "hearing", "no-original"} {
		t.Run(variant, func(t *testing.T) {
			root := t.TempDir()
			stock := map[string]any{"Label": "com.apple.powerd", "Program": powerProgram, "KeepAlive": true,
				"JetsamProperties": map[string]any{"JetsamPriority": int64(-100)},
				"MachServices":     map[string]any{"com.apple.iokit.powerdxpc": true, "com.apple.PowerManagement.control": true, "com.apple.powerd.lowpowermode": true}}
			cache := filepath.Join(root, "System/Library/xpc/launchd.plist")
			jobfile := filepath.Join(root, powerJob)
			binary := filepath.Join(root, powerProgram)
			for _, f := range []string{cache, jobfile, binary} {
				if err := os.MkdirAll(filepath.Dir(f), 0755); err != nil {
					t.Fatal(err)
				}
			}
			write := func(path string, data any) {
				b, err := plist.Marshal(data, plist.BinaryFormat)
				if err != nil {
					t.Fatal(err)
				}
				if err := os.WriteFile(path, b, 0444); err != nil {
					t.Fatal(err)
				}
			}
			read := func(path string) []byte {
				b, err := os.ReadFile(path)
				if err != nil {
					t.Fatal(err)
				}
				return b
			}
			decode := func(b []byte) map[string]any {
				var obj map[string]any
				if _, err := plist.Unmarshal(b, &obj); err != nil {
					t.Fatal(err)
				}
				return obj
			}
			if variant != "missing" {
				if err := os.WriteFile(binary, []byte("fixture only"), 0555); err != nil {
					t.Fatal(err)
				}
			}
			if variant != "no-original" {
				write(cache+".orig", map[string]any{"LaunchDaemons": map[string]any{powerJob: stock}})
			}
			if variant == "modified" {
				write(jobfile, map[string]any{"Label": "custom"})
			}
			jobset := map[string]any{"other": map[string]any{"Label": "fixture"}}
			if variant != "full" && variant != "hearing" {
				jobset[hearingAgent] = map[string]any{"Label": "com.apple.accessibility.heard"}
			}
			if variant == "provider" {
				jobset["provider"] = map[string]any{"MachServices": map[string]any{"com.apple.iokit.powerdxpc": true}}
			}
			write(cache, map[string]any{"LaunchDaemons": jobset})
			initial := read(cache)
			run := func() error {
				switch variant {
				case "full":
					return keepIntelJobs(root)
				case "hearing":
					return intelCmd([]string{"-hearing", root})
				default:
					return intelCmd([]string{"-power", root})
				}
			}
			err := run()
			if variant == "missing" || variant == "provider" || variant == "modified" || variant == "no-original" || variant == "hearing" {
				if (err == nil) != (variant == "hearing") {
					t.Fatalf("unexpected result: %v", err)
				}
				if !bytes.Equal(initial, read(cache)) {
					t.Fatal("changed active cache")
				}
				if variant == "modified" {
					if decode(read(jobfile))["Label"] != "custom" {
						t.Fatal("changed custom job")
					}
				} else if _, err := os.Stat(jobfile); !os.IsNotExist(err) {
					t.Fatal("installed an unrequested or unavailable job")
				}
				return
			}
			if err != nil {
				t.Fatal(err)
			}
			output := read(cache)
			jobs := decode(output)["LaunchDaemons"].(map[string]any)
			original := decode(read(cache + ".orig"))["LaunchDaemons"].(map[string]any)[powerJob]
			if !reflect.DeepEqual(jobs[powerJob], original) || !reflect.DeepEqual(decode(read(jobfile)), original) {
				t.Fatal("lost stock job properties")
			}
			delete(jobs, powerJob)
			if !reflect.DeepEqual(jobs, decode(initial)["LaunchDaemons"]) {
				t.Fatal("changed unrelated jobs")
			}
			if err := run(); err != nil {
				t.Fatal(err)
			}
			if !bytes.Equal(output, read(cache)) {
				t.Fatal("second run rewrote cache")
			}
		})
	}
}
