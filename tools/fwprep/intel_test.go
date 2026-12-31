// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"io"
	"math"
	"os"
	"path/filepath"
	"regexp"
	"testing"

	"github.com/blacktop/go-plist"
	"github.com/ulikunitz/xz"
)

// aaHeader makes an archive entry header from its fields, each already encoded.
func aaHeader(fields ...[]byte) []byte {
	body := bytes.Join(fields, nil)
	h := []byte("YAA1\x00\x00")
	binary.LittleEndian.PutUint16(h[4:], uint16(6+len(body)))
	return append(h, body...)
}

func aaByte(key string, v byte) []byte { return append([]byte(key+"1"), v) }

func aaMode(v uint16) []byte {
	return append([]byte("MOD2"), byte(v), byte(v>>8))
}

func aaPath(key, v string) []byte {
	b := append([]byte(key+"P"), byte(len(v)), byte(len(v)>>8))
	return append(b, v...)
}

func aaSize(key string, n uint32) []byte {
	b := []byte(key + "B\x00\x00\x00\x00")
	binary.LittleEndian.PutUint32(b[4:], n)
	return b
}

// pbzxStream packs data into a pbzx stream, cut at the given size: the first chunk xz, the
// others stored.
func pbzxStream(t *testing.T, data []byte, chunk int) []byte {
	t.Helper()
	out := []byte("pbzx\x00\x00\x00\x00\x00\x80\x00\x00")
	for i := 0; len(data) > 0; i++ {
		n := min(chunk, len(data))
		stored := data[:n]
		if i == 0 {
			var b bytes.Buffer
			w, err := xz.NewWriter(&b)
			if err != nil {
				t.Fatal(err)
			}
			w.Write(data[:n])
			w.Close()
			if b.Len() < n {
				stored = b.Bytes()
			}
		}
		var sizes [16]byte
		binary.BigEndian.PutUint64(sizes[:], uint64(n))
		binary.BigEndian.PutUint64(sizes[8:], uint64(len(stored)))
		out = append(append(out, sizes[:]...), stored...)
		data = data[n:]
	}
	return out
}

func TestPbzxAndArchive(t *testing.T) {
	content := bytes.Repeat([]byte("the same line again and again\n"), 4000)
	var archive []byte
	archive = append(archive, aaHeader(aaByte("TYP", 'D'), aaPath("PAT", "usr"), aaMode(0o755))...)
	archive = append(archive, aaHeader(aaByte("TYP", 'D'), aaPath("PAT", "usr/bin"), aaMode(0o555))...)
	archive = append(archive, aaHeader(aaByte("TYP", 'F'), aaPath("PAT", "usr/bin/tool"), aaMode(0o755),
		aaSize("XAT", 5), aaSize("DAT", uint32(len(content))))...)
	archive = append(archive, "xattr"...)
	archive = append(archive, content...)
	archive = append(archive, aaHeader(aaByte("TYP", 'L'), aaPath("PAT", "usr/bin/link"), aaPath("LNK", "tool"))...)
	archive = append(archive, aaHeader(aaByte("TYP", 'F'), aaPath("PAT", "skipped"), aaSize("DAT", 3))...)
	archive = append(archive, "abc"...)

	// Two pbzx streams, the archive cut between them in the middle of the file's data, as
	// the payload.NNN files are.
	cut := len(archive) / 2
	first, err := newPbzxReader(bytes.NewReader(pbzxStream(t, archive[:cut], 30000)))
	if err != nil {
		t.Fatal(err)
	}
	second, err := newPbzxReader(bytes.NewReader(pbzxStream(t, archive[cut:], 7000)))
	if err != nil {
		t.Fatal(err)
	}
	dest := t.TempDir()
	keep := func(p string) bool { return p != "skipped" }
	files, total, err := extractAA(io.MultiReader(first, second), dest, keep, nil)
	if err != nil {
		t.Fatal(err)
	}
	if files != 1 || total != int64(len(content)) {
		t.Fatalf("files %d bytes %d", files, total)
	}
	got, err := os.ReadFile(filepath.Join(dest, "usr/bin/tool"))
	if err != nil || !bytes.Equal(got, content) {
		t.Fatalf("file content differs (%v)", err)
	}
	if st, _ := os.Stat(filepath.Join(dest, "usr/bin/tool")); st.Mode().Perm() != 0o755 {
		t.Fatalf("file mode %v", st.Mode())
	}
	if link, err := os.Readlink(filepath.Join(dest, "usr/bin/link")); err != nil || link != "tool" {
		t.Fatalf("link %q %v", link, err)
	}
	if _, err := os.Stat(filepath.Join(dest, "skipped")); !os.IsNotExist(err) {
		t.Fatal("the entry that keep refused was written")
	}
}

func TestArchiveRefusesUnsafePath(t *testing.T) {
	archive := aaHeader(aaByte("TYP", 'F'), aaPath("PAT", "../escape"), aaSize("DAT", 1))
	archive = append(archive, 'x')
	if _, _, err := extractAA(bytes.NewReader(archive), t.TempDir(), nil, nil); err == nil {
		t.Fatal("an entry with .. in its path was accepted")
	}
}

func TestPbzxBadHeader(t *testing.T) {
	if _, err := newPbzxReader(bytes.NewReader([]byte("notpbzx00000"))); err == nil {
		t.Fatal("a stream with another magic was accepted")
	}
	// A chunk that says it is larger stored than decoded.
	bad := []byte("pbzx\x00\x00\x00\x00\x00\x80\x00\x00")
	bad = append(bad, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 2, 'a', 'b')
	r, err := newPbzxReader(bytes.NewReader(bad))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := io.ReadAll(r); err == nil {
		t.Fatal("a bad chunk header was accepted")
	}
}

func TestIntelRegistry(t *testing.T) {
	reg := buildIntelRegistry("Darwin Kernel Version 25.6.0: test/RELEASE_X86_64")
	if v, _ := reg.props.get("OSKernelCPUType"); v != vU32(0x01000007) {
		t.Fatalf("OSKernelCPUType %v", v)
	}
	var classes = map[string]int{}
	var bsd = map[string]bool{}
	var group = map[string]value{}
	var walk func(n *regNode)
	walk = func(n *regNode) {
		classes[n.class]++
		if v, _ := n.props.get("BSD Name"); v != nil {
			bsd[string(v.(vStr))] = true
			if g, _ := n.props.get("VolGroupUUID"); g != nil {
				group[string(v.(vStr))] = g
			}
		}
		for _, c := range n.children {
			walk(c)
		}
	}
	walk(reg)
	if classes["IOPlatformExpertDevice"] != 1 || classes["AppleARMPE"] != 0 || classes["AppleACPIPlatformExpert"] != 1 {
		t.Fatalf("platform classes %v", classes)
	}
	// What launchd's first boot task mounts by.
	for _, name := range []string{"disk0", "disk0s1", "disk1", "disk1s1", "disk1s2", "disk1s4"} {
		if !bsd[name] {
			t.Fatalf("no %s in the registry", name)
		}
	}
	// The System volume and the Data volume are one group, and no other volume is in it:
	// each other volume has the zero UUID.
	zero := value(vStr("00000000-0000-0000-0000-000000000000"))
	grouped := 0
	for name, g := range group {
		if g != zero {
			grouped++
		} else if name == "disk1s1" || name == "disk1s2" {
			t.Errorf("%s has no group", name)
		}
	}
	if grouped != 2 || group["disk1s1"] == nil || group["disk1s1"] != group["disk1s2"] {
		t.Fatalf("volume group %v", group)
	}
	// Each BSD name is of one medium. The whole disk of the volumes is the container disk, and
	// two levels above it is the physical store, as storagekitd looks for it (intelDiskLayout).
	names := map[string]int{}
	var above func(n *regNode, up []*regNode)
	above = func(n *regNode, up []*regNode) {
		if v, _ := n.props.get("BSD Name"); v != nil {
			names[string(v.(vStr))]++
			if v == value(vStr("disk1")) {
				if w, _ := n.props.get("Whole"); w != value(vBool(true)) || len(up) < 2 || up[len(up)-1].class != "AppleAPFSContainerScheme" {
					t.Errorf("disk1: whole %v, parent %v", w, up[len(up)-1].class)
				} else if store, _ := up[len(up)-2].props.get("BSD Name"); store != value(vStr("disk0s1")) {
					t.Errorf("the physical store of disk1 is %v", store)
				}
			}
		}
		for _, c := range n.children {
			above(c, append(up, n))
		}
	}
	above(reg, nil)
	for name, count := range names {
		if count != 1 {
			t.Errorf("%d media have the BSD name %s", count, name)
		}
	}
	// Each medium has what diskarbitrationd needs: the properties, an icon and a drive.
	var media int
	var check func(n *regNode, drive, icon bool)
	check = func(n *regNode, drive, icon bool) {
		for _, c := range n.chain {
			drive = drive || c == "IOBlockStorageDevice"
		}
		if v, _ := n.props.get("IOMediaIcon"); v != nil {
			icon = true
		}
		if name, _ := n.props.get("BSD Name"); name != nil && len(n.chain) > 0 && n.chain[0] != "AppleAPFSContainer" {
			media++
			for _, k := range []string{"BSD Major", "BSD Minor", "BSD Unit", "Content", "Content Hint", "Ejectable", "Leaf",
				"Preferred Block Size", "Removable", "Size", "Whole", "Writable"} {
				if v, _ := n.props.get(k); v == nil {
					t.Errorf("%v has no %s", name, k)
				}
			}
			if id, _ := n.props.get("UUID"); id != nil && !uuidForm.MatchString(string(id.(vStr))) {
				t.Errorf("%v: UUID %v", name, id)
			}
			if !drive || !icon {
				t.Errorf("%v: drive %v, icon %v", name, drive, icon)
			}
		}
		for _, c := range n.children {
			check(c, drive, icon)
		}
	}
	check(reg, false, false)
	if media < 10 {
		t.Fatalf("%d media", media)
	}
	// It serializes to what ikernel reads.
	if len(serializeRegistry(nodeValue(reg))) < 1000 {
		t.Fatal("the registry is too small")
	}
}

// A new Finder window shows the home folder, and a target that the user chose stays.
func TestSeedFinderNewWindowTarget(t *testing.T) {
	root := t.TempDir()
	path := filepath.Join(root, "Users", intelSessionUser, "Library/Preferences/com.apple.finder.plist")
	read := func() map[string]any {
		raw, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		prefs := map[string]any{}
		if _, err := plist.Unmarshal(raw, &prefs); err != nil {
			t.Fatal(err)
		}
		return prefs
	}
	if err := seedFinderNewWindowTarget(root); err != nil {
		t.Fatal(err)
	}
	if got := read()["NewWindowTarget"]; got != "PfHm" {
		t.Fatalf("NewWindowTarget = %v, want PfHm", got)
	}
	raw, err := plist.Marshal(map[string]any{"NewWindowTarget": "PfDe", "Other": "kept"}, plist.BinaryFormat)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, raw, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := seedFinderNewWindowTarget(root); err != nil {
		t.Fatal(err)
	}
	prefs := read()
	if prefs["NewWindowTarget"] != "PfDe" || prefs["Other"] != "kept" {
		t.Fatalf("the user's choice changed: %v", prefs)
	}
}

// The wallpaper becomes a picture file when the store is missing or holds the default
// choice, and a choice of the user stays.
func TestSeedStillWallpaper(t *testing.T) {
	root := t.TempDir()
	path := filepath.Join(root, "Users", intelSessionUser, "Library/Application Support/com.apple.wallpaper/Store/Index.plist")
	read := func() map[string]any {
		raw, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		store := map[string]any{}
		if _, err := plist.Unmarshal(raw, &store); err != nil {
			t.Fatal(err)
		}
		return store
	}
	write := func(provider string) {
		raw, err := plist.Marshal(map[string]any{"AllSpacesAndDisplays": map[string]any{"Linked": map[string]any{
			"Content": map[string]any{"Choices": []any{map[string]any{"Provider": provider}}}}}}, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, raw, 0o600); err != nil {
			t.Fatal(err)
		}
	}
	// No picture in the root: nothing is written.
	if err := seedStillWallpaper(root); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(path); err == nil {
		t.Fatal("a store was written for a root without the picture")
	}
	picture := filepath.Join(root, intelWallpaperPicture)
	if err := os.MkdirAll(filepath.Dir(picture), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(picture, []byte("x"), 0o644); err != nil {
		t.Fatal(err)
	}
	for _, start := range []string{"", "default"} {
		os.Remove(path)
		if start != "" {
			write(start)
		}
		if err := seedStillWallpaper(root); err != nil {
			t.Fatal(err)
		}
		store := read()
		if got := wallpaperProvider(store); got != "com.apple.wallpaper.choice.image" {
			t.Fatalf("from %q: provider %q", start, got)
		}
		choice := store["AllSpacesAndDisplays"].(map[string]any)["Linked"].(map[string]any)["Content"].(map[string]any)["Choices"].([]any)[0].(map[string]any)
		configuration := map[string]any{}
		if _, err := plist.Unmarshal(choice["Configuration"].([]byte), &configuration); err != nil {
			t.Fatal(err)
		}
		want := "file:///System/Library/Desktop%20Pictures/Sonoma.heic"
		if got := configuration["url"].(map[string]any)["relative"]; got != want {
			t.Fatalf("picture %v, want %v", got, want)
		}
	}
	write("com.apple.wallpaper.choice.sequoia")
	if err := seedStillWallpaper(root); err != nil {
		t.Fatal(err)
	}
	if got := wallpaperProvider(read()); got != "com.apple.wallpaper.choice.sequoia" {
		t.Fatalf("the user's choice changed to %q", got)
	}
}

// The plug-ins of missing hardware leave the folders that coreaudiod and UserEventAgent load,
// the others stay, and a second run changes nothing.
func TestDisableMissingIntelHardware(t *testing.T) {
	for _, c := range []struct{ folder, disabled, missing, kept string }{
		{intelAudioPlugIns, intelAudioPlugInsDisabled, "BTAudioHALPlugin.driver", "MacAudio.driver"},
		{intelUserEventPlugIns, intelUserEventPlugInsDisabled, "BluetoothUserAgent-Plugin.plugin", "com.apple.netsvcproxy.plugin"},
	} {
		root := t.TempDir()
		for _, name := range []string{c.missing, c.kept} {
			if err := os.MkdirAll(filepath.Join(root, c.folder, name, "Contents"), 0o755); err != nil {
				t.Fatal(err)
			}
		}
		for run := 0; run < 2; run++ {
			if err := disableMissingIntelHardware(root); err != nil {
				t.Fatal(err)
			}
			if _, err := os.Stat(filepath.Join(root, c.folder, c.missing)); err == nil {
				t.Fatalf("%s is still in the folder", c.missing)
			}
			if _, err := os.Stat(filepath.Join(root, c.disabled, c.missing, "Contents")); err != nil {
				t.Fatal(err)
			}
			if _, err := os.Stat(filepath.Join(root, c.folder, c.kept)); err != nil {
				t.Fatal(err)
			}
		}
	}
}

// The desktop job of iDroid leaves the job cache and the root, and other jobs stay.
func TestRemoveIDroidDesktopJob(t *testing.T) {
	root := t.TempDir()
	for _, name := range []string{idroidDesktopJob, idroidDesktopFolder + "/desktop-init.rb", idroidDesktopFolder + "/wallpaper.jpg"} {
		path := filepath.Join(root, name)
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, []byte("x"), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	other := "/System/Library/LaunchAgents/com.apple.Finder.plist"
	cache := map[string]any{"LaunchAgents": map[string]any{idroidDesktopJob: map[string]any{}, other: map[string]any{}}}
	for run := 0; run < 2; run++ {
		if err := removeIDroidDesktopJob(root, cache); err != nil {
			t.Fatal(err)
		}
	}
	agents := cache["LaunchAgents"].(map[string]any)
	if _, ok := agents[idroidDesktopJob]; ok {
		t.Fatal("the job is still in the cache")
	}
	if _, ok := agents[other]; !ok {
		t.Fatal("another job left the cache")
	}
	if _, err := os.Stat(filepath.Join(root, idroidDesktopFolder)); err == nil {
		t.Fatal("the folder of the job is still in the root")
	}
}

var uuidForm = regexp.MustCompile(`^[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}$`)

func TestIntelEDID(t *testing.T) {
	e := intelEDID()
	if len(e) != 128 || !bytes.Equal(e[:8], []byte{0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0}) {
		t.Fatalf("header % x", e[:8])
	}
	var sum byte
	for _, b := range e {
		sum += b
	}
	if sum != 0 {
		t.Fatalf("checksum: sum %d", sum)
	}
	// The primaries read back as P3 within the 10-bit step.
	for i, want := range intelDisplayPrimaries {
		shift := uint(6 - 2*(i%4))
		v := uint16(e[27+i])<<2 | uint16(e[25+i/4]>>shift)&3
		if got := float64(v) / 1024; math.Abs(got-want) > 0.001 {
			t.Errorf("coordinate %d: %.4f, want %.4f", i, got, want)
		}
	}
	if e[24]&4 != 0 {
		t.Error("the sRGB flag is set")
	}
	w := int(e[56]) | int(e[58]>>4)<<8
	h := int(e[59]) | int(e[61]>>4)<<8
	if w != intelScreenWidth || h != intelScreenHeight {
		t.Errorf("detailed timing %dx%d", w, h)
	}
}

func TestKeepIntelJobs(t *testing.T) {
	root := t.TempDir()
	cachePath := filepath.Join(root, "System/Library/xpc/launchd.plist")
	if err := os.MkdirAll(filepath.Dir(cachePath), 0o755); err != nil {
		t.Fatal(err)
	}
	agentKey := intelDisabledAgents["com.apple.wifi.WiFiAgent"]
	keptKey := intelKeptDaemons["com.apple.mobileassetd"]
	write := func(path string, doc map[string]any) {
		raw, err := plist.Marshal(doc, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, raw, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	agent := map[string]any{"Label": "com.apple.wifi.WiFiAgent"}
	kept := map[string]any{"Label": "com.apple.mobileassetd"}
	diagKey := intelActivityJobs["com.apple.diagnostics_agent"]
	activity := map[string]any{"com.apple.osanalytics.submissions.submit": map[string]any{"Interval": int64(3600)}}
	diagOrig := map[string]any{"Label": "com.apple.diagnostics_agent", "LaunchEvents": map[string]any{
		xpcActivityEvents: activity, "com.apple.notifyd.matching": map[string]any{}}}
	diag := map[string]any{"Label": "com.apple.diagnostics_agent"}
	write(cachePath+".orig", map[string]any{"LaunchDaemons": map[string]any{agentKey: agent, keptKey: kept, diagKey: diagOrig}})
	write(cachePath, map[string]any{"LaunchDaemons": map[string]any{agentKey: agent, diagKey: diag}})
	write(filepath.Join(root, agentKey), agent)
	write(filepath.Join(root, diagKey), diag)
	if err := os.MkdirAll(filepath.Join(root, filepath.Dir(keptKey)), 0o755); err != nil {
		t.Fatal(err)
	}
	for run := 0; run < 2; run++ {
		if err := keepIntelJobs(root); err != nil {
			t.Fatalf("run %d: %v", run, err)
		}
	}
	raw, err := os.ReadFile(cachePath)
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	jobs, _ := doc["LaunchDaemons"].(map[string]any)
	if _, ok := jobs[agentKey]; ok {
		t.Error("the cache still has WiFiAgent")
	}
	if _, ok := jobs[keptKey]; !ok {
		t.Error("the cache has no mobileassetd")
	}
	if _, err := os.Stat(filepath.Join(root, agentKey)); !os.IsNotExist(err) {
		t.Errorf("the job file of WiFiAgent: %v", err)
	}
	if _, err := os.Stat(filepath.Join(root, keptKey)); err != nil {
		t.Errorf("the job file of mobileassetd: %v", err)
	}
	// diagnostics_agent: the activity events come back, and no other event.
	check := func(where string, job map[string]any) {
		events, _ := job["LaunchEvents"].(map[string]any)
		if _, ok := events[xpcActivityEvents]; !ok || len(events) != 1 {
			t.Errorf("%s: the events of diagnostics_agent are %v", where, events)
		}
	}
	diagJob, _ := jobs[diagKey].(map[string]any)
	check("cache", diagJob)
	raw, err = os.ReadFile(filepath.Join(root, diagKey))
	if err != nil {
		t.Fatal(err)
	}
	var onDisk map[string]any
	if _, err := plist.Unmarshal(raw, &onDisk); err != nil {
		t.Fatal(err)
	}
	check("job file", onDisk)
}

// Tuxintosh: an agent must not repeatedly connect to pruned accessory hardware.
// Exercise both the launchd cache and the individual file on consecutive runs.
func TestIntelHearingDependency(t *testing.T) {
	for _, tc := range []struct {
		name     string
		provider any
		keep     bool
	}{
		{"absent", nil, false}, {"disabled", false, false},
		{"available", true, true}, {"configured", map[string]any{"ResetAtClose": true}, true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			root := t.TempDir()
			cache := filepath.Join(root, "System/Library/xpc/launchd.plist")
			agent := filepath.Join(root, hearingAgent)
			cloud := intelDisabledAgents["com.apple.BTServer.cloudpairing"]
			core := "/System/Library/LaunchDaemons/com.apple.audio.coreaudiod.plist"
			jobs := map[string]any{
				hearingAgent: map[string]any{"Label": "com.apple.accessibility.heard"},
				cloud:        map[string]any{"MachServices": map[string]any{hearingService: true}},
				core:         map[string]any{"Label": "com.apple.audio.coreaudiod"},
			}
			if tc.provider != nil {
				jobs["/System/Library/LaunchAgents/test-provider.plist"] = map[string]any{"MachServices": map[string]any{hearingService: tc.provider}}
			}
			write := func(path string, obj any) []byte {
				if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
					t.Fatal(err)
				}
				data, err := plist.Marshal(obj, plist.BinaryFormat)
				if err != nil {
					t.Fatal(err)
				}
				if err := os.WriteFile(path, data, 0444); err != nil {
					t.Fatal(err)
				}
				return data
			}
			original := write(cache+".orig", map[string]any{"LaunchDaemons": jobs})
			write(cache, map[string]any{"LaunchDaemons": jobs})
			write(agent, jobs[hearingAgent])
			write(filepath.Join(root, cloud), jobs[cloud])
			write(filepath.Join(root, core), jobs[core])
			// The narrow update must not remove even a normally pruned job.
			if err := intelCmd([]string{"-hearing", root}); err != nil {
				t.Fatal(err)
			}
			before, err := os.ReadFile(cache)
			if err != nil {
				t.Fatal(err)
			}
			if !bytes.Equal(before, original) {
				t.Fatal("narrow update removed active provider or client")
			}
			if _, err := os.Stat(filepath.Join(root, cloud)); err != nil {
				t.Fatal(err)
			}
			var previous []byte
			for pass := 0; pass < 2; pass++ {
				if err := keepIntelJobs(root); err != nil {
					t.Fatal(err)
				}
				data, err := os.ReadFile(cache)
				if err != nil {
					t.Fatal(err)
				}
				if pass > 0 && !bytes.Equal(data, previous) {
					t.Fatal("second pass rewrote cache")
				}
				previous = data
				var doc map[string]any
				if _, err := plist.Unmarshal(data, &doc); err != nil {
					t.Fatal(err)
				}
				active := doc["LaunchDaemons"].(map[string]any)
				for k, want := range map[string]bool{hearingAgent: tc.keep, cloud: false, core: true} {
					if _, ok := active[k]; ok != want {
						t.Errorf("cache %s: present=%v want %v", k, ok, want)
					}
					if _, err := os.Stat(filepath.Join(root, k)); (want && err != nil) || (!want && !os.IsNotExist(err)) {
						t.Errorf("job %s: stat=%v want present=%v", k, err, want)
					}
				}
				backup, err := os.ReadFile(cache + ".orig")
				if err != nil || !bytes.Equal(backup, original) {
					t.Fatal("original cache changed")
				}
			}
		})
	}
}
