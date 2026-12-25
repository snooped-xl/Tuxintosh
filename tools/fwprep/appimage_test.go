// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"compress/zlib"
	"encoding/base64"
	"encoding/binary"
	"fmt"
	"os"
	"path/filepath"
	"testing"
)

// testDMG makes a UDIF image with one partition of three chunks: raw, zlib and zeros.
func testDMG(t *testing.T, raw, packed []byte, zeros int) []byte {
	t.Helper()
	var z bytes.Buffer
	w := zlib.NewWriter(&z)
	w.Write(packed)
	w.Close()
	var img bytes.Buffer
	img.Write(raw)
	img.Write(z.Bytes())
	table := make([]byte, 204)
	copy(table, "mish")
	chunk := func(kind uint32, sector, sectors, off, size int) {
		c := make([]byte, 40)
		binary.BigEndian.PutUint32(c, kind)
		binary.BigEndian.PutUint64(c[8:], uint64(sector))
		binary.BigEndian.PutUint64(c[16:], uint64(sectors))
		binary.BigEndian.PutUint64(c[24:], uint64(off))
		binary.BigEndian.PutUint64(c[32:], uint64(size))
		table = append(table, c...)
	}
	a, b := len(raw)/512, len(packed)/512
	chunk(dmgRaw, 0, a, 0, len(raw))
	chunk(dmgZlib, a, b, len(raw), z.Len())
	chunk(dmgIgnore, a+b, zeros, 0, 0)
	chunk(dmgEnd, a+b+zeros, 0, 0, 0)
	binary.BigEndian.PutUint32(table[200:], 4)
	list := fmt.Sprintf(`<?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><dict><key>resource-fork</key><dict><key>blkx</key><array><dict><key>Name</key><string>test (Apple_HFS : 0)</string><key>Data</key><data>%s</data></dict></array></dict></dict></plist>`,
		base64.StdEncoding.EncodeToString(table))
	xmlOff := img.Len()
	img.WriteString(list)
	koly := make([]byte, 512)
	copy(koly, "koly")
	binary.BigEndian.PutUint64(koly[216:], uint64(xmlOff))
	binary.BigEndian.PutUint64(koly[224:], uint64(len(list)))
	img.Write(koly)
	return img.Bytes()
}

func TestDMGChunks(t *testing.T) {
	raw := bytes.Repeat([]byte("raw sector data "), 64)      // 2 sectors
	packed := bytes.Repeat([]byte("zlib sector data"), 32*3) // 3 sectors
	img := testDMG(t, raw, packed, 2)
	parts, err := openDMG(bytes.NewReader(img), int64(len(img)))
	if err != nil {
		t.Fatal(err)
	}
	if len(parts) != 1 || parts[0].size != 7*512 {
		t.Fatalf("partitions %d, size %d", len(parts), parts[0].size)
	}
	want := append(append(append([]byte{}, raw...), packed...), make([]byte, 1024)...)
	got := make([]byte, len(want))
	if _, err := parts[0].ReadAt(got, 0); err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(got, want) {
		t.Fatal("the partition does not read as its chunks")
	}
	// A read that starts in the raw chunk and ends in the compressed one.
	part := make([]byte, 900)
	if _, err := parts[0].ReadAt(part, 700); err != nil || !bytes.Equal(part, want[700:1600]) {
		t.Fatalf("a read over two chunks: %v", err)
	}
}

func TestDMGWithoutTrailer(t *testing.T) {
	img := bytes.Repeat([]byte{7}, 4096)
	parts, err := openDMG(bytes.NewReader(img), int64(len(img)))
	if err != nil || len(parts) != 1 || parts[0].size != 4096 {
		t.Fatalf("a plain image: %v", err)
	}
	b := make([]byte, 16)
	if _, err := parts[0].ReadAt(b, 100); err != nil || b[0] != 7 {
		t.Fatalf("read of a plain image: %v", err)
	}
}

func TestADCDecode(t *testing.T) {
	// "abc" plain, then a short copy of 3 bytes from distance 3, then a long copy of 4 from 6.
	in := []byte{0x82, 'a', 'b', 'c', 0x00, 0x02, 0x40, 0x00, 0x05}
	out := make([]byte, 10)
	if err := adcDecode(in, out); err != nil {
		t.Fatal(err)
	}
	if string(out) != "abcabcabca" {
		t.Fatalf("ADC gave %q", out)
	}
	if err := adcDecode([]byte{0x00, 0x09}, make([]byte, 3)); err == nil {
		t.Fatal("a copy from before the output must fail")
	}
}

func TestHostName(t *testing.T) {
	if n, err := hostName("a/b.app"); err != nil || n != "a:b.app" {
		t.Fatalf("slash: %q %v", n, err)
	}
	for _, bad := range []string{"", ".", "..", "a\x00b"} {
		if _, err := hostName(bad); err == nil {
			t.Fatalf("the name %q must fail", bad)
		}
	}
}

func TestRemoveTreeWithoutWritePermission(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "x.app")
	inner := filepath.Join(dir, "Contents")
	if err := os.MkdirAll(inner, 0o755); err != nil {
		t.Fatal(err)
	}
	os.WriteFile(filepath.Join(inner, "f"), []byte("x"), 0o444)
	os.Chmod(inner, 0o555)
	if err := removeTree(dir); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Lstat(dir); err == nil {
		t.Fatal("the tree is still there")
	}
}
