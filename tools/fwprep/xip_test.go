// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"compress/zlib"
	"encoding/binary"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

type cpioMember struct {
	name  string
	mode  uint32
	ino   int
	nlink int
	data  string
}

func testCpio(members []cpioMember) []byte {
	var b bytes.Buffer
	for _, m := range append(members, cpioMember{name: "TRAILER!!!", nlink: 1}) {
		fmt.Fprintf(&b, "070707%06o%06o%06o%06o%06o%06o%06o%011o%06o%011o%s\x00%s",
			1, m.ino, m.mode, 0, 0, m.nlink, 0, 0, len(m.name)+1, len(m.data), m.name, m.data)
	}
	return b.Bytes()
}

// testXip wraps a cpio archive as a .xip has it: a pbzx stream with one stored chunk, as
// the file Content of a xar archive.
func testXip(cpio []byte) []byte {
	var content bytes.Buffer
	content.WriteString("pbzx")
	binary.Write(&content, binary.BigEndian, uint64(1<<24))
	binary.Write(&content, binary.BigEndian, uint64(len(cpio)))
	binary.Write(&content, binary.BigEndian, uint64(len(cpio)))
	content.Write(cpio)
	toc := fmt.Sprintf(`<?xml version="1.0"?><xar><toc><file id="1"><name>Content</name><data><offset>0</offset><length>%d</length><size>%d</size><encoding style="application/octet-stream"/></data></file></toc></xar>`,
		content.Len(), content.Len())
	var packed bytes.Buffer
	w := zlib.NewWriter(&packed)
	w.Write([]byte(toc))
	w.Close()
	var out bytes.Buffer
	out.WriteString("xar!")
	binary.Write(&out, binary.BigEndian, uint16(28))
	binary.Write(&out, binary.BigEndian, uint16(1))
	binary.Write(&out, binary.BigEndian, uint64(packed.Len()))
	binary.Write(&out, binary.BigEndian, uint64(len(toc)))
	binary.Write(&out, binary.BigEndian, uint32(0))
	out.Write(packed.Bytes())
	out.Write(content.Bytes())
	return out.Bytes()
}

func TestInstallXip(t *testing.T) {
	xip := testXip(testCpio([]cpioMember{
		{name: "./Tool.app", mode: 0o040755, ino: 1, nlink: 2},
		{name: "./Tool.app/Contents", mode: 0o040555, ino: 2, nlink: 2},
		{name: "./Tool.app/Contents/tool", mode: 0o100755, ino: 3, nlink: 2, data: "program"},
		{name: "./Tool.app/Contents/same", mode: 0o100755, ino: 3, nlink: 2, data: "program"},
		{name: "./Tool.app/Current", mode: 0o120755, ino: 4, nlink: 1, data: "Contents"},
		{name: "./Notes.txt", mode: 0o100644, ino: 5, nlink: 1, data: "not an application"},
	}))
	apps, _, _, err := installXip(bytes.NewReader(xip), "", true)
	if err != nil || len(apps) != 1 || apps[0] != "Tool.app" {
		t.Fatalf("list: %v %v", apps, err)
	}
	dir := filepath.Join(t.TempDir(), "Applications")
	// An old application with the same name goes away.
	os.MkdirAll(filepath.Join(dir, "Tool.app", "Old"), 0o755)
	apps, files, size, err := installXip(bytes.NewReader(xip), dir, false)
	if err != nil {
		t.Fatal(err)
	}
	if len(apps) != 1 || files != 2 || size != 7 {
		t.Fatalf("apps %v, files %d, bytes %d", apps, files, size)
	}
	app := filepath.Join(dir, "Tool.app")
	if b, err := os.ReadFile(filepath.Join(app, "Current", "tool")); err != nil || string(b) != "program" {
		t.Fatalf("the file through the link: %q %v", b, err)
	}
	a, _ := os.Stat(filepath.Join(app, "Contents", "tool"))
	b, _ := os.Stat(filepath.Join(app, "Contents", "same"))
	if a == nil || b == nil || !os.SameFile(a, b) || a.Mode().Perm() != 0o755 {
		t.Fatal("the hard link or the mode is wrong")
	}
	if st, _ := os.Stat(filepath.Join(app, "Contents")); st.Mode().Perm() != 0o755 {
		t.Fatalf("folder mode %v", st.Mode().Perm())
	}
	if _, err := os.Lstat(filepath.Join(app, "Old")); err == nil {
		t.Fatal("the old application is still there")
	}
	left, _ := os.ReadDir(dir)
	if len(left) != 1 {
		t.Fatalf("the folder has %d entries after the install", len(left))
	}
	if _, err := os.Lstat(filepath.Join(dir, "Notes.txt")); err == nil {
		t.Fatal("a file that is no application was installed")
	}
}

func TestCpioRefusesBadPaths(t *testing.T) {
	for _, members := range [][]cpioMember{
		{{name: "A.app/../../out", mode: 0o100644, ino: 1, nlink: 1, data: "x"}},
		{{name: "A.app/link", mode: 0o120755, ino: 1, nlink: 1, data: "/tmp"},
			{name: "A.app/link/out", mode: 0o100644, ino: 2, nlink: 1, data: "x"}},
	} {
		_, _, err := extractCpio(bytes.NewReader(testCpio(members)), t.TempDir(), nil, nil)
		if err == nil {
			t.Fatalf("the archive with %s must fail", members[len(members)-1].name)
		}
	}
	if _, _, err := extractCpio(strings.NewReader("not a cpio archive, but long enough to hold one header of the format......"), t.TempDir(), nil, nil); err == nil {
		t.Fatal("a file that is no archive must fail")
	}
}
