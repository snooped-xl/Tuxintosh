// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"fmt"
	"os"
	"path"
	"strings"
	"testing"

	"github.com/hanwen/go-fuse/v2/fs"
	"github.com/hanwen/go-fuse/v2/fuse"
)

// Keep the policy and handler benchmarks on the same synthetic entries.
// One in sixteen has a private name and must stay hidden, even on a fast path.
const benchVisible = 480

var benchNames = []string{
	"article-%04d.txt", "image_%04d.JPG", "月報 %04d.pdf", "capture%04d.bin",
	"language-pack-%04d.tar.xz", "source_%04d.go", "chapter%04d", "notes-%04d.md",
	"8c-f2_%04d.png", "so.%04d", "w%04d", "exercise %04d.svg",
	"README%04d", "ch%04d.json", "preview%04d.html", "secret-%04d.txt",
}

func volumeCorpus(b *testing.B, real bool) (*node, []string) {
	dir := docs + "/Archive/Projects/2026/May"
	files := make([]string, 512)
	for i := range files {
		files[i] = fmt.Sprintf(benchNames[i%len(benchNames)], i)
	}
	v := &volume{home: home, excluded: []string{docs + "/excluded", docs + "/Codex"}}
	if !real {
		return &node{v: v}, files
	}
	root := b.TempDir()
	if e := os.MkdirAll(root+dir, 0700); e != nil {
		b.Fatal(e)
	}
	for _, s := range files {
		if e := os.WriteFile(root+dir+"/"+s, nil, 0600); e != nil {
			b.Fatal(e)
		}
	}
	vol, e := openVolume(root, home, []string{docs + "/excluded"})
	if e != nil {
		b.Fatal(e)
	}
	b.Cleanup(vol.close)
	n := &node{v: vol}
	_ = fs.NewNodeFS(n, &fs.Options{NullPermissions: true})
	for _, p := range strings.Split(dir[1:], "/") {
		ch, err := n.Lookup(ctx, p, &fuse.EntryOut{})
		if err != 0 || !n.AddChild(p, ch, true) {
			b.Fatal(err)
		}
		n = ch.Operations().(*node)
	}
	return n, files
}

func BenchmarkNames(b *testing.B) {
	_, names := volumeCorpus(b, false)
	for i, s := range names {
		names[i] = strings.ToLower(s)
	}
	hits := 0
	for b.Loop() {
		for _, s := range names {
			if !blockedName(s) {
				hits++
			}
		}
	}
	if hits != b.N*benchVisible {
		b.Fatal(hits)
	}
}

func BenchmarkAllowed(b *testing.B) {
	n, names := volumeCorpus(b, false)
	for i, s := range names {
		names[i] = path.Join(docs, "Archive/Projects/2026/May", s)
	}
	hits := 0
	for b.Loop() {
		for _, s := range names {
			if n.v.allowed(s) {
				hits++
			}
		}
	}
	if hits != b.N*benchVisible {
		b.Fatal(hits)
	}
}

func BenchmarkLookup(b *testing.B) {
	n, names := volumeCorpus(b, true)
	hits := 0
	for b.Loop() {
		for _, s := range names {
			_, e := n.Lookup(ctx, s, &fuse.EntryOut{})
			if e == 0 {
				hits++
			}
		}
	}
	if hits != b.N*benchVisible {
		b.Fatal(hits)
	}
}

func BenchmarkReaddir(b *testing.B) {
	n, _ := volumeCorpus(b, true)
	hits := 0
	for b.Loop() {
		ds, e := n.Readdir(ctx)
		if e != 0 {
			b.Fatal(e)
		}
		for ds.HasNext() {
			_, e := ds.Next()
			if e != 0 {
				b.Fatal(e)
			}
			hits++
		}
		ds.Close()
	}
	if hits != b.N*benchVisible {
		b.Fatal(hits)
	}
}
