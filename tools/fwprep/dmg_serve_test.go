// SPDX-License-Identifier: GPL-3.0-or-later
//go:build linux

package main

import (
	"bytes"
	"context"
	"encoding/binary"
	"os"
	"sync"
	"syscall"
	"testing"
	"time"
)

func testDiskSource(t *testing.T) *diskSource {
	t.Helper()
	f, err := os.CreateTemp(t.TempDir(), "image-*.dmg")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { f.Close() })
	if _, err := f.Write(make([]byte, 512)); err != nil {
		t.Fatal(err)
	}
	st, err := f.Stat()
	if err != nil {
		t.Fatal(err)
	}
	return &diskSource{file: f, initial: *st.Sys().(*syscall.Stat_t)}
}

func testDiskTree(t *testing.T) *imageTree {
	t.Helper()
	v := &hfsVolume{decmpfs: make(map[uint32][]byte), decodeLimit: diskReaderBytes}
	return &imageTree{vol: &appVolume{hfs: v}, source: testDiskSource(t), readers: make(map[uint64]diskReader)}
}

func inlineNode(tree *imageTree, id uint32, plain []byte) *imageNode {
	head := make([]byte, 17)
	copy(head, "fpmc")
	binary.LittleEndian.PutUint32(head[4:], 3)
	binary.LittleEndian.PutUint64(head[8:], uint64(len(plain)))
	head[16] = 0x0f
	tree.vol.hfs.decmpfs[id] = append(head, plain...)
	return &imageNode{tree: tree, kind: syscall.S_IFREG, size: uint64(len(plain)), he: &hfsEntry{id: id, flags: 0x20}, fileID: uint64(id)}
}

func TestImageVolumeReaders(t *testing.T) {
	tree := testDiskTree(t)
	text := []byte("one decoded payload across open handles")
	node := inlineNode(tree, 45, text)
	ctx := context.Background()
	if _, _, err := node.Open(ctx, syscall.O_RDWR); err != syscall.EROFS {
		t.Fatalf("write status %v", err)
	}
	if _, _, err := node.Open(ctx, syscall.O_TRUNC); err != syscall.EROFS {
		t.Fatalf("truncate status %v", err)
	}
	var wg sync.WaitGroup
	for range 16 {
		wg.Go(func() {
			h, _, err := node.Open(ctx, 0)
			if err != 0 {
				t.Errorf("open: %v", err)
				return
			}
			out := make([]byte, len(text))
			if _, status := h.(*imageHandle).Read(ctx, out, 0); status != 0 || !bytes.Equal(out, text) {
				t.Errorf("read error %v", status)
			}
		})
	}
	wg.Wait()
	if len(tree.readers) != 1 || tree.resident != int64(len(text)) {
		t.Fatal("duplicate file retained")
	}
	h, _, _ := node.Open(ctx, 0)
	// An open descriptor should survive eviction without pinning the data.
	for i := range maxDiskReaders + 5 {
		n := inlineNode(tree, uint32(i+100), []byte("next"))
		if _, err := n.ReadAt(make([]byte, 1), 0); err != nil {
			t.Fatal(err)
		}
		if len(tree.readers) > maxDiskReaders {
			t.Fatal("too many readers")
		}
	}
	out := make([]byte, len(text))
	if _, err := h.(*imageHandle).Read(ctx, out, 0); err != 0 || !bytes.Equal(out, text) {
		t.Fatalf("read after eviction: %v", err)
	}
}

func TestImageVolumeChanged(t *testing.T) {
	for _, op := range []string{"truncate", "timestamp"} {
		t.Run(op, func(t *testing.T) {
			tree := testDiskTree(t)
			node := inlineNode(tree, 12, []byte("cached payload"))
			ctx := context.Background()
			h, _, status := node.Open(ctx, 0)
			if status != 0 {
				t.Fatal(status)
			}
			if _, status = h.(*imageHandle).Read(ctx, make([]byte, 1), 0); status != 0 {
				t.Fatal(status)
			}
			f := tree.source.file
			var err error
			if op == "truncate" {
				err = f.Truncate(128)
			} else {
				at := time.Unix(123456789, 0)
				err = os.Chtimes(f.Name(), at, at)
			}
			if err != nil {
				t.Fatal(err)
			}
			if _, status = h.(*imageHandle).Read(ctx, make([]byte, 1), 0); status != syscall.ESTALE {
				t.Fatalf("old handle got %v", status)
			}
			if _, _, status = node.Open(ctx, 0); status != syscall.ESTALE {
				t.Fatalf("new open got %v", status)
			}
			if tree.source.valid() {
				t.Fatal("changed source still valid")
			}
		})
	}
}

func TestImageVolumeMarker(t *testing.T) {
	for _, tc := range []struct {
		args []string
		want string
	}{
		{[]string{"image.dmg", "123"}, "123"},
		{[]string{"image.dmg", "123", "hidden"}, "123-hidden"},
		{[]string{"image.dmg", "123", "other"}, ""},
		{[]string{"image.dmg", "123", "hidden", "more"}, ""},
		{[]string{"image.dmg", "0123"}, ""},
		{[]string{"image.dmg", "99"}, ""},
		{nil, ""},
	} {
		tag, err := diskVolumeTag(tc.args)
		if (err == nil) != (tc.want != "") || tag != tc.want {
			t.Errorf("%q got %q, %v", tc.args, tag, err)
		}
		if err != nil {
			continue
		}
		n := &imageNode{tree: &imageTree{marker: "hfs-" + tag}}
		var out [32]byte
		size, status := n.Getxattr(context.Background(), "user.apfelkern.image-v1", out[:])
		if status != 0 || string(out[:size]) != "hfs-"+tc.want {
			t.Errorf("wrong marker %q, %v", out[:size], status)
		}
	}
}
