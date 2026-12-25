// SPDX-License-Identifier: GPL-3.0-or-later

// Apfelkern: the full installer of macOS for Intel Macs (InstallAssistant.pkg), read in place.
//
// Apple ships the last macOS release for Intel Macs as an installer package, not as an
// IPSW. The system is inside four containers, and none of them is unpacked to disk here:
//
//	InstallAssistant.pkg     a xar archive: a header, a zlib table of contents (XML), a heap
//	  SharedSupport.dmg      a UDIF disk image, stored in the heap with no compression
//	    partition Apple_HFS  an HFS+ volume, its sectors stored raw in the image
//	      com_apple_MobileAsset_MacSoftwareUpdate/HASH.zip    the update asset, one extent
//	        AssetData/payloadv2/payload.000 ...               the System volume
//	        AssetData/payloadv2/image_patches/cryptex-*       the cryptex images
//
// The System volume is one archive (Apple Archive: entries with the magic YAA1), compressed
// as pbzx streams (chunks of xz) and cut into the payload.NNN files at any byte.
//
// The formats are public by their use: xar and UDIF are documented, HFS+ is Apple's
// Technical Note TN1150, zip is zip. The pbzx and Apple Archive layouts are as the files
// show them; the open project blacktop/ipsw (MIT) reads the same and was a reference for
// the pbzx chunk rule (a chunk whose two sizes are equal is stored, else xz).
package main

import (
	"archive/zip"
	"bufio"
	"bytes"
	"compress/zlib"
	"encoding/binary"
	"encoding/xml"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"unicode/utf16"

	"github.com/blacktop/go-plist"
	"github.com/ulikunitz/xz"
)

// installer is an InstallAssistant.pkg opened down to the zip of its update asset.
type installer struct {
	file  *os.File
	asset io.ReaderAt // the zip
	zip   *zip.Reader
}

func (in *installer) Close() error { return in.file.Close() }

// member finds a file of the asset by its path under AssetData/.
func (in *installer) member(name string) *zip.File {
	for _, f := range in.zip.File {
		if f.Name == "AssetData/"+name {
			return f
		}
	}
	return nil
}

type xarFile struct {
	Name string `xml:"name"`
	Data *struct {
		Offset   int64 `xml:"offset"`
		Length   int64 `xml:"length"`
		Size     int64 `xml:"size"`
		Encoding struct {
			Style string `xml:"style,attr"`
		} `xml:"encoding"`
	} `xml:"data"`
}

// xarMember finds a top-level file of a xar archive that is stored as it is.
func xarMember(f io.ReaderAt, name string) (*io.SectionReader, error) {
	var h struct {
		Magic       [4]byte
		HeaderSize  uint16
		Version     uint16
		TOCLength   uint64
		TOCUnpacked uint64
		Checksum    uint32
	}
	if err := binary.Read(io.NewSectionReader(f, 0, 28), binary.BigEndian, &h); err != nil {
		return nil, err
	}
	if string(h.Magic[:]) != "xar!" || h.TOCLength > 64<<20 {
		return nil, errors.New("not a xar archive")
	}
	zr, err := zlib.NewReader(io.NewSectionReader(f, int64(h.HeaderSize), int64(h.TOCLength)))
	if err != nil {
		return nil, err
	}
	var toc struct {
		Files []xarFile `xml:"toc>file"`
	}
	if err := xml.NewDecoder(zr).Decode(&toc); err != nil {
		return nil, fmt.Errorf("xar table of contents: %w", err)
	}
	heap := int64(h.HeaderSize) + int64(h.TOCLength)
	for _, e := range toc.Files {
		if e.Name != name || e.Data == nil {
			continue
		}
		if e.Data.Encoding.Style != "application/octet-stream" || e.Data.Length != e.Data.Size {
			return nil, fmt.Errorf("%s is compressed in the package (%s)", name, e.Data.Encoding.Style)
		}
		return io.NewSectionReader(f, heap+e.Data.Offset, e.Data.Size), nil
	}
	return nil, fmt.Errorf("no %s in the package", name)
}

// A run of a UDIF partition: where its bytes are in the image's data, or that they are zero.
type udifRun struct {
	start, length int64 // in the partition
	data          int64 // in the image; -1: zeros
}

// udifPartition is the partition of a UDIF image whose name contains the given text, as a
// reader. Only raw and zero runs are read: a compressed run is an error.
type udifPartition struct {
	img  io.ReaderAt
	runs []udifRun
	size int64
}

func openUDIFPartition(img *io.SectionReader, name string) (*udifPartition, error) {
	var koly [512]byte
	if _, err := img.ReadAt(koly[:], img.Size()-512); err != nil {
		return nil, err
	}
	if string(koly[:4]) != "koly" {
		return nil, errors.New("not a UDIF disk image")
	}
	xmlOff, xmlLen := int64(binary.BigEndian.Uint64(koly[216:])), int64(binary.BigEndian.Uint64(koly[224:]))
	if xmlLen <= 0 || xmlLen > 64<<20 {
		return nil, errors.New("UDIF image: no partition list")
	}
	raw := make([]byte, xmlLen)
	if _, err := img.ReadAt(raw, xmlOff); err != nil {
		return nil, err
	}
	var list map[string]any
	if _, err := plist.Unmarshal(raw, &list); err != nil {
		return nil, fmt.Errorf("UDIF partition list: %w", err)
	}
	fork, _ := list["resource-fork"].(map[string]any)
	entries, _ := fork["blkx"].([]any)
	for _, entry := range entries {
		dict, _ := entry.(map[string]any)
		blkName, _ := dict["Name"].(string)
		data, _ := dict["Data"].([]byte)
		b := struct {
			Name string
			Data []byte
		}{blkName, data}
		if !strings.Contains(b.Name, name) || len(b.Data) < 204 || string(b.Data[:4]) != "mish" {
			continue
		}
		p := &udifPartition{img: img}
		n := int(binary.BigEndian.Uint32(b.Data[200:]))
		for i := 0; i < n && 204+(i+1)*40 <= len(b.Data); i++ {
			c := b.Data[204+i*40:]
			kind := binary.BigEndian.Uint32(c)
			start := int64(binary.BigEndian.Uint64(c[8:])) * 512
			length := int64(binary.BigEndian.Uint64(c[16:])) * 512
			switch kind {
			case 0xffffffff, 0x7ffffffe: // the end, a comment
				continue
			case 1: // raw
				p.runs = append(p.runs, udifRun{start, length, int64(binary.BigEndian.Uint64(c[24:]))})
			case 0, 2: // zeros
				p.runs = append(p.runs, udifRun{start, length, -1})
			default:
				return nil, fmt.Errorf("UDIF partition %q has compressed data (kind %#x)", b.Name, kind)
			}
			if start+length > p.size {
				p.size = start + length
			}
		}
		sort.Slice(p.runs, func(i, j int) bool { return p.runs[i].start < p.runs[j].start })
		return p, nil
	}
	return nil, fmt.Errorf("no %s partition in the disk image", name)
}

func (p *udifPartition) ReadAt(b []byte, off int64) (int, error) {
	done := 0
	for done < len(b) {
		i := sort.Search(len(p.runs), func(i int) bool { return p.runs[i].start+p.runs[i].length > off })
		if i == len(p.runs) || p.runs[i].start > off {
			return done, io.EOF
		}
		r := p.runs[i]
		n := int(min(int64(len(b)-done), r.start+r.length-off))
		if r.data < 0 {
			clear(b[done : done+n])
		} else if _, err := p.img.ReadAt(b[done:done+n], r.data+off-r.start); err != nil {
			return done, err
		}
		done += n
		off += int64(n)
	}
	return done, nil
}

// An extent of an HFS+ file, in bytes of the volume.
type hfsExtent struct{ start, length int64 }

// hfsFile is a file of an HFS+ volume whose data is in its first eight extents.
type hfsFile struct {
	vol     io.ReaderAt
	extents []hfsExtent
	size    int64
}

func (f *hfsFile) ReadAt(b []byte, off int64) (int, error) {
	done := 0
	want := len(b)
	if off+int64(len(b)) > f.size {
		b = b[:max(0, f.size-off)]
	}
	pos := int64(0)
	for _, e := range f.extents {
		if done == len(b) {
			break
		}
		if off < pos+e.length {
			n := int(min(int64(len(b)-done), pos+e.length-off))
			if _, err := f.vol.ReadAt(b[done:done+n], e.start+off-pos); err != nil {
				return done, err
			}
			done += n
			off += int64(n)
		}
		pos += e.length
	}
	if done < want {
		return done, io.EOF
	}
	return done, nil
}

// hfsFork reads a fork record (HFSPlusForkData): the size and the first eight extents.
func hfsFork(vol io.ReaderAt, rec []byte, blockSize int64) *hfsFile {
	f := &hfsFile{vol: vol, size: int64(binary.BigEndian.Uint64(rec))}
	for i := 0; i < 8; i++ {
		start, count := binary.BigEndian.Uint32(rec[16+i*8:]), binary.BigEndian.Uint32(rec[20+i*8:])
		if count != 0 {
			f.extents = append(f.extents, hfsExtent{int64(start) * blockSize, int64(count) * blockSize})
		}
	}
	return f
}

// hfsFind looks through the catalog of an HFS+ volume for the one file whose name ends as
// given, in the folder of the given name, and returns it. The leaf nodes are read in their
// order, with no descent of the tree: the volume has a few hundred files.
func hfsFind(vol io.ReaderAt, folder, suffix string) (*hfsFile, string, error) {
	var vh [512]byte
	if _, err := vol.ReadAt(vh[:], 1024); err != nil {
		return nil, "", err
	}
	if sig := string(vh[:2]); sig != "H+" && sig != "HX" {
		return nil, "", errors.New("not an HFS+ volume")
	}
	blockSize := int64(binary.BigEndian.Uint32(vh[40:]))
	catalog := hfsFork(vol, vh[272:352], blockSize)
	var total int64
	for _, e := range catalog.extents {
		total += e.length
	}
	if total < catalog.size {
		return nil, "", errors.New("HFS+ catalog in more than eight extents")
	}
	var head [512]byte
	if _, err := catalog.ReadAt(head[:], 0); err != nil {
		return nil, "", err
	}
	firstLeaf := binary.BigEndian.Uint32(head[14+10:])
	nodeSize := int64(binary.BigEndian.Uint16(head[14+18:]))
	if nodeSize < 512 || nodeSize > 65536 {
		return nil, "", errors.New("HFS+ catalog: bad node size")
	}
	folders := map[uint32]string{} // folder ID -> name
	type found struct {
		parent uint32
		name   string
		file   *hfsFile
	}
	var files []found
	node := make([]byte, nodeSize)
	for n, seen := firstLeaf, 0; n != 0 && seen < 1<<20; seen++ {
		if _, err := catalog.ReadAt(node, int64(n)*nodeSize); err != nil {
			return nil, "", fmt.Errorf("HFS+ catalog node %d: %w", n, err)
		}
		records := int(binary.BigEndian.Uint16(node[10:]))
		for r := 0; r < records; r++ {
			o := int(binary.BigEndian.Uint16(node[int(nodeSize)-2*(r+1):]))
			if o+8 > len(node) {
				break
			}
			keyLen := int(binary.BigEndian.Uint16(node[o:]))
			parent := binary.BigEndian.Uint32(node[o+2:])
			nameLen := int(binary.BigEndian.Uint16(node[o+6:]))
			if o+8+nameLen*2 > len(node) {
				break
			}
			units := make([]uint16, nameLen)
			for i := range units {
				units[i] = binary.BigEndian.Uint16(node[o+8+i*2:])
			}
			name := string(utf16.Decode(units))
			p := o + 2 + keyLen
			p += p & 1
			if p+2 > len(node) {
				break
			}
			switch binary.BigEndian.Uint16(node[p:]) {
			case 1: // a folder
				if p+12 <= len(node) {
					folders[binary.BigEndian.Uint32(node[p+8:])] = name
				}
			case 2: // a file: its data fork is at 88
				if strings.HasSuffix(name, suffix) && p+88+80 <= len(node) {
					files = append(files, found{parent, name, hfsFork(vol, node[p+88:p+168], blockSize)})
				}
			}
		}
		n = binary.BigEndian.Uint32(node[0:])
	}
	for _, f := range files {
		if folders[f.parent] != folder {
			continue
		}
		var total int64
		for _, e := range f.file.extents {
			total += e.length
		}
		if total < f.file.size {
			return nil, "", fmt.Errorf("%s is in more than eight extents", f.name)
		}
		return f.file, f.name, nil
	}
	return nil, "", fmt.Errorf("no %s/*%s in the HFS+ volume", folder, suffix)
}

func openInstaller(path string) (*installer, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	fail := func(err error) (*installer, error) {
		f.Close()
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	dmg, err := xarMember(f, "SharedSupport.dmg")
	if err != nil {
		return fail(err)
	}
	part, err := openUDIFPartition(dmg, "Apple_HFS")
	if err != nil {
		return fail(err)
	}
	asset, _, err := hfsFind(part, "com_apple_MobileAsset_MacSoftwareUpdate", ".zip")
	if err != nil {
		return fail(err)
	}
	zr, err := zip.NewReader(asset, asset.size)
	if err != nil {
		return fail(fmt.Errorf("update asset: %w", err))
	}
	return &installer{file: f, asset: asset, zip: zr}, nil
}

// pbzxReader decodes a pbzx stream: "pbzx", a 64-bit block size, then chunks of two 64-bit
// sizes (decoded, stored) and the stored bytes, xz where the sizes differ. All big-endian.
// The chunks are decoded by several workers, and read in their order.
type pbzxReader struct {
	chunks chan chan pbzxChunk
	cur    []byte
	err    error
}

type pbzxChunk struct {
	data []byte
	err  error
}

func newPbzxReader(r io.Reader) (*pbzxReader, error) {
	var head [12]byte
	if _, err := io.ReadFull(r, head[:]); err != nil {
		return nil, err
	}
	if string(head[:4]) != "pbzx" {
		return nil, errors.New("not a pbzx stream")
	}
	p := &pbzxReader{chunks: make(chan chan pbzxChunk, workers)}
	go func() {
		defer close(p.chunks)
		for {
			var sizes [16]byte
			if _, err := io.ReadFull(r, sizes[:]); err != nil {
				if err != io.EOF {
					out := make(chan pbzxChunk, 1)
					out <- pbzxChunk{nil, fmt.Errorf("pbzx chunk header: %w", err)}
					p.chunks <- out
				}
				return
			}
			decoded, stored := binary.BigEndian.Uint64(sizes[:]), binary.BigEndian.Uint64(sizes[8:])
			out := make(chan pbzxChunk, 1)
			if stored > decoded || decoded > 1<<30 {
				out <- pbzxChunk{nil, errors.New("pbzx: bad chunk header")}
				p.chunks <- out
				return
			}
			raw := make([]byte, stored)
			if _, err := io.ReadFull(r, raw); err != nil {
				out <- pbzxChunk{nil, fmt.Errorf("pbzx chunk: %w", err)}
				p.chunks <- out
				return
			}
			p.chunks <- out // blocks while `workers` chunks are in work or unread
			go func() {
				if stored == decoded {
					out <- pbzxChunk{raw, nil}
					return
				}
				xr, err := xz.NewReader(bytes.NewReader(raw))
				if err != nil {
					out <- pbzxChunk{nil, err}
					return
				}
				data := make([]byte, decoded)
				if _, err := io.ReadFull(xr, data); err != nil {
					out <- pbzxChunk{nil, fmt.Errorf("pbzx chunk: %w", err)}
					return
				}
				out <- pbzxChunk{data, nil}
			}()
		}
	}()
	return p, nil
}

func (p *pbzxReader) Read(b []byte) (int, error) {
	for len(p.cur) == 0 {
		if p.err != nil {
			return 0, p.err
		}
		out, ok := <-p.chunks
		if !ok {
			p.err = io.EOF
			return 0, io.EOF
		}
		c := <-out
		if c.err != nil {
			p.err = c.err
			return 0, c.err
		}
		p.cur = c.data
	}
	n := copy(b, p.cur)
	p.cur = p.cur[n:]
	return n, nil
}

// payloadStream is the System volume's archive: the payload.NNN files of the asset, each a
// pbzx stream, one after the other.
func (in *installer) payloadStream() (io.Reader, int, error) {
	var readers []io.Reader
	for i := 0; ; i++ {
		f := in.member(fmt.Sprintf("payloadv2/payload.%03d", i))
		if f == nil {
			break
		}
		readers = append(readers, &lazyPbzx{file: f})
	}
	if len(readers) == 0 {
		return nil, 0, errors.New("no payloadv2/payload.000 in the update asset")
	}
	return io.MultiReader(readers...), len(readers), nil
}

// lazyPbzx opens its zip member when it is first read, so that only one member's workers
// run at a time.
type lazyPbzx struct {
	file *zip.File
	r    io.Reader
}

func (l *lazyPbzx) Read(b []byte) (int, error) {
	if l.r == nil {
		rc, err := l.file.Open()
		if err != nil {
			return 0, err
		}
		pr, err := newPbzxReader(bufio.NewReaderSize(rc, 1<<20))
		if err != nil {
			return 0, fmt.Errorf("%s: %w", l.file.Name, err)
		}
		l.r = pr
	}
	return l.r.Read(b)
}

// An entry of an Apple Archive: its fields by their three-letter keys, and the sizes of
// the blobs that follow the header, in their order.
type aaEntry struct {
	kind  byte // TYP: 'D' directory, 'F' file, 'L' symbolic link, 'H' hard link, ...
	path  string
	link  string
	mode  uint32
	blobs []aaBlob
}

type aaBlob struct {
	key  string
	size int64
}

// readAAEntry reads one entry header. The header is "YAA1" (or "AA01"), its 16-bit size,
// then fields: a three-letter key and a type letter that gives the value's form.
func readAAEntry(r io.Reader) (*aaEntry, error) {
	var head [6]byte
	if _, err := io.ReadFull(r, head[:]); err != nil {
		return nil, err // io.EOF at the end of the archive
	}
	if m := string(head[:4]); m != "YAA1" && m != "AA01" {
		return nil, fmt.Errorf("archive entry: bad magic %q", m)
	}
	size := int(binary.LittleEndian.Uint16(head[4:]))
	if size < 6 {
		return nil, errors.New("archive entry: bad header size")
	}
	h := make([]byte, size-6)
	if _, err := io.ReadFull(r, h); err != nil {
		return nil, err
	}
	e := &aaEntry{}
	for p := 0; p < len(h); {
		if p+4 > len(h) {
			return nil, errors.New("archive entry: short field")
		}
		key, form := string(h[p:p+3]), h[p+3]
		p += 4
		need := func(n int) error {
			if p+n > len(h) {
				return fmt.Errorf("archive entry: short %s", key)
			}
			return nil
		}
		switch form {
		case '1', '2', '4', '8':
			n := int(form - '0')
			if err := need(n); err != nil {
				return nil, err
			}
			var v uint64
			for i := n - 1; i >= 0; i-- {
				v = v<<8 | uint64(h[p+i])
			}
			p += n
			switch key {
			case "TYP":
				e.kind = byte(v)
			case "MOD":
				e.mode = uint32(v)
			}
		case 'P':
			if err := need(2); err != nil {
				return nil, err
			}
			n := int(binary.LittleEndian.Uint16(h[p:]))
			p += 2
			if err := need(n); err != nil {
				return nil, err
			}
			switch key {
			case "PAT":
				e.path = string(h[p : p+n])
			case "LNK":
				e.link = string(h[p : p+n])
			}
			p += n
		case 'A', 'B', 'C':
			n := map[byte]int{'A': 2, 'B': 4, 'C': 8}[form]
			if err := need(n); err != nil {
				return nil, err
			}
			var v uint64
			for i := n - 1; i >= 0; i-- {
				v = v<<8 | uint64(h[p+i])
			}
			p += n
			e.blobs = append(e.blobs, aaBlob{key, int64(v)})
		case 'S':
			p += 8
		case 'T':
			p += 12
		case 'F':
			p += 4
		case 'G':
			p += 20
		case 'H':
			p += 32
		case 'I':
			p += 48
		case 'J':
			p += 64
		default:
			return nil, fmt.Errorf("archive entry: field %s has the unknown form %q", key, form)
		}
	}
	return e, nil
}

// extractAA unpacks an Apple Archive stream into dest. keep, where not nil, chooses the
// entries by their path. Returns the files and bytes written.
func extractAA(r io.Reader, dest string, keep func(string) bool, progress func(files, bytes int64)) (int64, int64, error) {
	br := bufio.NewReaderSize(r, 4<<20)
	var files, total int64
	var dirs []dirMode
	next := tick()
	for {
		e, err := readAAEntry(br)
		if err == io.EOF {
			break
		}
		if err != nil {
			return files, total, err
		}
		clean := filepath.Clean("/" + e.path)[1:]
		if strings.ContainsRune(e.path, 0) || (clean != e.path && e.path != "") {
			return files, total, fmt.Errorf("unsafe path %q in the archive", e.path)
		}
		use := keep == nil || keep(e.path)
		target := filepath.Join(dest, e.path)
		var out *os.File
		if use {
			switch e.kind {
			case 'D':
				if err := os.MkdirAll(target, 0o755); err != nil {
					return files, total, err
				}
				dirs = append(dirs, dirMode{target, os.FileMode(e.mode&0o7777) | 0o700})
			case 'F':
				if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
					return files, total, err
				}
				os.Remove(target)
				out, err = os.OpenFile(target, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, os.FileMode(e.mode&0o777)|0o600)
				if err != nil {
					return files, total, err
				}
				files++
			case 'L':
				if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
					return files, total, err
				}
				os.Remove(target)
				if err := os.Symlink(e.link, target); err != nil {
					return files, total, err
				}
			}
		}
		for _, b := range e.blobs {
			var w io.Writer = io.Discard
			if b.key == "DAT" && out != nil {
				w = out
			}
			n, err := io.CopyN(w, br, b.size)
			if err != nil {
				if out != nil {
					out.Close()
				}
				return files, total, fmt.Errorf("%s: %w", e.path, err)
			}
			if w != io.Discard {
				total += n
			}
		}
		if out != nil {
			if err := out.Close(); err != nil {
				return files, total, err
			}
		}
		select {
		case <-next:
			if progress != nil {
				progress(files, total)
			}
			next = tick()
		default:
		}
	}
	for i := len(dirs) - 1; i >= 0; i-- {
		os.Chmod(dirs[i].path, dirs[i].mode)
	}
	if progress != nil {
		progress(files, total)
	}
	return files, total, nil
}

// cryptex unpacks the files of the cryptex that a member of the asset makes.
func (in *installer) cryptex(member, dest string) error {
	f := in.member(member)
	if f == nil {
		return fmt.Errorf("no AssetData/%s in the update asset", member)
	}
	err := in.readCryptex(f, filepath.Dir(filepath.Clean(dest)), func(patch io.ReaderAt, size int64) error {
		return extractCryptex(patch, size, dest, nil, progressBytes)
	})
	if err != nil {
		return fmt.Errorf("cryptex %s: %w", member, err)
	}
	return nil
}

// RIDIFF needs random access. Stored system patches can be read directly from
// the ZIP. Apple also ships deflated patches (notably cryptex-app). Stream one
// to a private temporary file and verify its size and CRC before using it.
func (in *installer) readCryptex(f *zip.File, dir string, use func(io.ReaderAt, int64) error) error {
	size := int64(f.UncompressedSize64)
	if size < 0 {
		return fmt.Errorf("patch too large")
	}
	if f.Method == zip.Store {
		off, err := f.DataOffset()
		if err != nil {
			return err
		}
		return use(io.NewSectionReader(in.asset, off, size), size)
	}
	rc, err := f.Open()
	if err != nil {
		return err
	}
	defer rc.Close()
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	tmp, err := os.CreateTemp(dir, ".cryptex-patch-*")
	if err != nil {
		return err
	}
	defer os.Remove(tmp.Name())
	defer tmp.Close()
	n, err := io.Copy(tmp, rc)
	if err != nil {
		return err
	}
	if n != size {
		return io.ErrUnexpectedEOF
	}
	return use(tmp, size)
}

// archive unpacks a member that is an Apple Archive, as it is or in a pbzx stream.
func (in *installer) archive(member, dest string) error {
	f := in.member(member)
	if f == nil {
		return fmt.Errorf("no AssetData/%s in the update asset", member)
	}
	rc, err := f.Open()
	if err != nil {
		return err
	}
	defer rc.Close()
	br := bufio.NewReaderSize(rc, 1<<20)
	var r io.Reader = br
	if magic, _ := br.Peek(4); string(magic) == "pbzx" {
		if r, err = newPbzxReader(br); err != nil {
			return err
		}
	}
	if _, _, err := extractAA(r, dest, nil, progressBytes); err != nil {
		return fmt.Errorf("%s: %w", member, err)
	}
	return nil
}

// install makes a root out of the installer: the System volume, what the installer puts on
// the Data volume, the system cryptex where the System volume's links expect it, and the
// x86_64 cache prepared for ikernel.
func (in *installer) install(root string) error {
	if _, err := os.Lstat(root); err == nil {
		return fmt.Errorf("%s exists", root)
	}
	step("system")
	r, _, err := in.payloadStream()
	if err != nil {
		return err
	}
	if _, _, err := extractAA(r, root, nil, progressBytes); err != nil {
		return fmt.Errorf("system volume: %w", err)
	}
	if err := in.archive("payloadv2/firmlinks_payload", root); err != nil {
		return err
	}
	step("links")
	if err := in.links(root); err != nil {
		return err
	}
	step("cryptex")
	cryptexOS := filepath.Join(root, "System/Volumes/Preboot/Cryptexes/OS")
	if err := in.cryptex("payloadv2/image_patches/cryptex-system-x86_64", cryptexOS); err != nil {
		return err
	}
	// Intel installers may carry the application cryptex separately. Its system
	// bundles and helpers are referenced through /System/Cryptexes/App.
	const appPatch = "payloadv2/image_patches/cryptex-app"
	if in.member(appPatch) != nil {
		if err := in.cryptex(appPatch, filepath.Join(filepath.Dir(cryptexOS), "App")); err != nil {
			return fmt.Errorf("application cryptex: %w", err)
		}
	}
	step("cache")
	err = prepareX86Cache(filepath.Join(cryptexOS, "System/Library/dyld"),
		func(done, total int) { fmt.Printf("progress %d %d\n", done, total) })
	if err != nil {
		return fmt.Errorf("shared cache: %w", err)
	}
	step("registry")
	if err := installIntelRegistry(root); err != nil {
		return fmt.Errorf("registry: %w", err)
	}
	if err := applyStorageClasses(root); err != nil {
		return err
	}
	// What the installer does on the Data volume of a new Mac, and iDroid's start to the
	// desktop: the same as for the root from an IPSW.
	step("data")
	if err := prepareMacOSData(root); err != nil {
		return fmt.Errorf("macOS data volume: %w", err)
	}
	return keepIntelJobs(root)
}

// links makes the hard links of the System volume, which the archive has once: links.txt
// names a file in a line that starts with "=", then each other name of it with "+".
func (in *installer) links(root string) error {
	f := in.member("payloadv2/links.txt")
	if f == nil {
		return nil
	}
	rc, err := f.Open()
	if err != nil {
		return err
	}
	defer rc.Close()
	sc := bufio.NewScanner(rc)
	sc.Buffer(make([]byte, 1<<16), 1<<20)
	var source string
	made := 0
	for sc.Scan() {
		line := sc.Text()
		if len(line) < 2 {
			continue
		}
		name := line[1:]
		if strings.ContainsRune(name, 0) || filepath.Clean("/" + name)[1:] != name {
			return fmt.Errorf("links.txt: unsafe path %q", name)
		}
		switch line[0] {
		case '=':
			source = filepath.Join(root, name)
		case '+':
			if source == "" {
				return errors.New("links.txt: a link before its file")
			}
			target := filepath.Join(root, name)
			if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
				return err
			}
			os.Remove(target)
			if err := os.Link(source, target); err != nil {
				return fmt.Errorf("links.txt: %w", err)
			}
			made++
		default:
			return fmt.Errorf("links.txt: line %q not understood", line)
		}
	}
	if err := sc.Err(); err != nil {
		return err
	}
	fmt.Printf("hard links %d\n", made)
	return nil
}

// intelCmd: fwprep intel -root DIR | [-ls | -get MEMBER | -system DIR [-only PREFIX] | -cryptex DIR [-patch MEMBER]] InstallAssistant.pkg
func intelCmd(args []string) error {
	fl := flag.NewFlagSet("intel", flag.ExitOnError)
	list := fl.Bool("ls", false, "list the members of the update asset")
	get := fl.String("get", "", "write this member (a path under AssetData/) to stdout")
	system := fl.String("system", "", "unpack the System volume into this directory")
	only := fl.String("only", "", "with -system: only the paths with this prefix")
	root := fl.String("root", "", "make a root for ikernel in this directory, which must not exist")
	power := fl.String("power", "", "restore just the stock powerd job of an existing offline Intel root")
	powerBackup := fl.String("power-backup", "", "new private rollback directory outside the stopped root, on the same filesystem")
	powerRollback := fl.String("power-rollback", "", "restore the previous launchd cache of this stopped Intel root")
	hearing := fl.String("hearing", "", "check only the hearing accessory job of an existing offline Intel root")
	registry := fl.String("registry", "", "write the registry, the identity and the storage classes of this Intel root again")
	session := fl.String("session", "", "the session program (build/guest-session/apfelkern-session): with -root, or with -desktop")
	desktop := fl.String("desktop", "", "install the session program in this Intel root")
	cryptex := fl.String("cryptex", "", "unpack the files of a cryptex into this directory")
	patch := fl.String("patch", "payloadv2/image_patches/cryptex-system-x86_64", "with -cryptex: the member that makes its image")
	fl.Parse(args)
	if *powerBackup != "" || *powerRollback != "" {
		if fl.NArg() != 0 || fl.NFlag() != 2 || *powerBackup == "" || (*power == "") == (*powerRollback == "") {
			return fmt.Errorf("use intel (-power ROOT | -power-rollback ROOT) -power-backup DIR")
		}
		if *powerRollback != "" {
			return savedIntelPower(*powerRollback, *powerBackup, true)
		}
		return savedIntelPower(*power, *powerBackup, false)
	}
	if *power != "" {
		if fl.NArg() != 0 || fl.NFlag() != 1 {
			return fmt.Errorf("intel -power requires one root and no other options")
		}
		return reconcileIntelJobs(*power, onlyIntelPower)
	}
	if *hearing != "" {
		if fl.NArg() != 0 || fl.NFlag() != 1 {
			return fmt.Errorf("intel -hearing requires one root and no other options")
		}
		return reconcileIntelJobs(*hearing, onlyIntelHearing)
	}
	if *registry != "" && fl.NArg() == 0 {
		if err := installIntelRegistry(*registry); err != nil {
			return err
		}
		if err := keepIntelJobs(*registry); err != nil {
			return err
		}
		return applyStorageClasses(*registry)
	}
	if *desktop != "" && fl.NArg() == 0 {
		if *session == "" {
			usage()
		}
		return installIntelSession(*desktop, *session)
	}
	if fl.NArg() != 1 {
		usage()
	}
	in, err := openInstaller(fl.Arg(0))
	if err != nil {
		return err
	}
	defer in.Close()
	switch {
	case *root != "":
		if err := in.install(*root); err != nil {
			return err
		}
		if *session != "" {
			step("session")
			if err := installIntelSession(*root, *session); err != nil {
				return err
			}
		}
		step("done")
		return nil
	case *list:
		for _, f := range in.zip.File {
			fmt.Printf("%12d %s\n", f.UncompressedSize64, f.Name)
		}
	case *get != "":
		f := in.member(*get)
		if f == nil {
			return fmt.Errorf("no AssetData/%s in the update asset", *get)
		}
		rc, err := f.Open()
		if err != nil {
			return err
		}
		defer rc.Close()
		_, err = io.Copy(os.Stdout, rc)
		return err
	case *system != "":
		r, n, err := in.payloadStream()
		if err != nil {
			return err
		}
		fmt.Printf("payload files %d\n", n)
		var keep func(string) bool
		if *only != "" {
			keep = func(p string) bool { return strings.HasPrefix(p, *only) }
		}
		var mu sync.Mutex
		files, total, err := extractAA(r, *system, keep, func(f, b int64) {
			mu.Lock()
			progressBytes(f, b)
			mu.Unlock()
		})
		if err != nil {
			return fmt.Errorf("system volume: %w", err)
		}
		fmt.Printf("unpacked %d files, %d bytes\n", files, total)
	case *cryptex != "":
		if err := in.cryptex(*patch, *cryptex); err != nil {
			return err
		}
	default:
		usage()
	}
	return nil
}
