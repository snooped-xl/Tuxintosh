// SPDX-License-Identifier: GPL-3.0-or-later

// Apfelkern: an application from a disk image (.dmg) into the Applications folder of a root.
// A .xip archive goes the same way (xip.go).
//
// The guest cannot attach a disk image: ikernel has no disk image driver and no mount of a
// file system. So the host reads the image, and the application is a folder of the root
// when the guest looks at it.
//
//	IMAGE.dmg            a UDIF disk image: partitions as lists of chunks, each chunk raw,
//	                     zeros, or compressed (ADC, zlib, bzip2, LZFSE, LZMA)
//	  partition          an HFS+ volume, or an APFS container (image.go reads that one)
//	    NAME.app         the application, a folder at the top of the volume
//
// The formats are public: UDIF by its use (the "koly" trailer and the "mish" tables are as
// the files show them), HFS+ by Apple's Technical Note TN1150. The layout of a compressed
// file (the com.apple.decmpfs attribute) is as the files show it. The code is new.
package main

import (
	"bytes"
	"compress/bzip2"
	"compress/zlib"
	"encoding/binary"
	"errors"
	"flag"
	"fmt"
	"io"
	"math"
	"os"
	"path/filepath"
	"runtime"
	"sort"
	"strings"
	"sync"
	"unicode/utf16"

	"github.com/blacktop/go-plist"
	lzfse "github.com/blacktop/lzfse-cgo"
	"github.com/ulikunitz/xz"
)

// The disk image -------------------------------------------------------------------------

// The kinds of a chunk in a "mish" table.
const (
	dmgZero    = 0x00000000
	dmgRaw     = 0x00000001
	dmgIgnore  = 0x00000002
	dmgADC     = 0x80000004
	dmgZlib    = 0x80000005
	dmgBzip2   = 0x80000006
	dmgLZFSE   = 0x80000007
	dmgLZMA    = 0x80000008
	dmgComment = 0x7ffffffe
	dmgEnd     = 0xffffffff
)

type dmgChunk struct {
	kind          uint32
	start, length int64 // in the partition
	data, size    int64 // in the image
}

// dmgPartition is one partition of a disk image, as a reader. It keeps the last chunks that
// it unpacked, because a reader of a file system asks for the same chunk many times. When
// it unpacks a chunk, it starts on the next ones too, one a processor: the files of a
// volume are read in the order of their blocks for the most part, and LZMA is slow.
type dmgPartition struct {
	img    io.ReaderAt
	name   string
	chunks []dmgChunk
	size   int64

	pool  *dmgChunkPool
	cache map[int]*dmgUnpacked
}

// Share a budget across partitions. Charge decoded and packed bytes before
// starting a job, including speculative reads. A waiter pins its chunk only
// through the copy into the caller's buffer, never while requesting another.
type dmgChunkPool struct {
	mu            sync.Mutex
	changed       *sync.Cond
	order         []*dmgUnpacked
	used, limit   int64
	active, ahead int
}

type dmgUnpacked struct {
	part           *dmgPartition
	index, readers int
	ready          chan struct{}
	plain          []byte
	err            error
}

const maxDMGChunk = 256 << 20

var dmgAhead = runtime.NumCPU()
var dmgPoolBytes int64 = 2 * maxDMGChunk

func newDMGChunkPool(limit int64, ahead int) *dmgChunkPool {
	pool := &dmgChunkPool{limit: limit, ahead: ahead}
	pool.changed = sync.NewCond(&pool.mu)
	return pool
}

func parseDMGChunk(c []byte, fork, size int64) (dmgChunk, error) {
	kind := binary.BigEndian.Uint32(c)
	first, sectors := binary.BigEndian.Uint64(c[8:]), binary.BigEndian.Uint64(c[16:])
	if first > math.MaxInt64/512 || sectors > math.MaxInt64/512-first {
		return dmgChunk{}, errors.New("disk image: invalid sector range")
	}
	d := dmgChunk{kind: kind, start: int64(first) * 512, length: int64(sectors) * 512}
	if sectors == 0 || kind == dmgZero || kind == dmgIgnore {
		return d, nil
	}
	off, n := binary.BigEndian.Uint64(c[24:]), binary.BigEndian.Uint64(c[32:])
	if fork < 0 || fork > size || off > uint64(size-fork) || n > uint64(size-fork)-off {
		return dmgChunk{}, errors.New("disk image: chunk outside input")
	}
	d.data, d.size = fork+int64(off), int64(n)
	switch kind {
	case dmgRaw:
		if d.size < d.length {
			return dmgChunk{}, errors.New("disk image: short raw chunk")
		}
	case dmgZlib, dmgBzip2, dmgLZMA, dmgLZFSE, dmgADC:
		if d.size == 0 || d.size > maxDMGChunk || d.length > maxDMGChunk {
			return dmgChunk{}, errors.New("disk image: invalid compressed chunk size")
		}
	default:
		return dmgChunk{}, fmt.Errorf("disk image: unsupported chunk kind %#x", kind)
	}
	return d, nil
}

// openDMG returns the partitions of a disk image. A file with no UDIF trailer is one
// partition: the image of a volume as it is.
func openDMG(img io.ReaderAt, size int64) ([]*dmgPartition, error) {
	whole := func() []*dmgPartition {
		return []*dmgPartition{{img: img, name: "whole image", size: size, chunks: []dmgChunk{{dmgRaw, 0, size, 0, size}}}}
	}
	if size < 512 {
		return nil, errors.New("not a disk image: the file is too short")
	}
	var koly [512]byte
	if _, err := img.ReadAt(koly[:], size-512); err != nil {
		return nil, err
	}
	if string(koly[:4]) != "koly" {
		return whole(), nil
	}
	dataFork := int64(binary.BigEndian.Uint64(koly[24:]))
	xmlOff, xmlLen := int64(binary.BigEndian.Uint64(koly[216:])), int64(binary.BigEndian.Uint64(koly[224:]))
	if xmlLen <= 0 || xmlLen > 64<<20 || xmlOff < 0 || xmlOff > size-xmlLen {
		return nil, errors.New("disk image: no partition list")
	}
	raw := make([]byte, xmlLen)
	if _, err := img.ReadAt(raw, xmlOff); err != nil {
		return nil, err
	}
	var list map[string]any
	if _, err := plist.Unmarshal(raw, &list); err != nil {
		return nil, fmt.Errorf("disk image: partition list: %w", err)
	}
	fork, _ := list["resource-fork"].(map[string]any)
	entries, _ := fork["blkx"].([]any)
	pool := newDMGChunkPool(dmgPoolBytes, dmgAhead)
	var parts []*dmgPartition
	for _, entry := range entries {
		dict, _ := entry.(map[string]any)
		name, _ := dict["Name"].(string)
		table, _ := dict["Data"].([]byte)
		if len(table) < 204 || string(table[:4]) != "mish" {
			continue
		}
		p := &dmgPartition{img: img, name: name, pool: pool, cache: map[int]*dmgUnpacked{}}
		n := int(binary.BigEndian.Uint32(table[200:]))
		if n > (len(table)-204)/40 {
			return nil, errors.New("disk image: short chunk table")
		}
		for i := 0; i < n; i++ {
			c := table[204+i*40:]
			kind := binary.BigEndian.Uint32(c)
			if kind == dmgEnd || kind == dmgComment {
				continue
			}
			chunk, err := parseDMGChunk(c, dataFork, size)
			if err != nil {
				return nil, err
			}
			if chunk.length == 0 {
				continue
			}
			p.chunks = append(p.chunks, chunk)
			p.size = max(p.size, chunk.start+chunk.length)
		}
		sort.Slice(p.chunks, func(i, j int) bool { return p.chunks[i].start < p.chunks[j].start })
		for i := 1; i < len(p.chunks); i++ {
			prev := p.chunks[i-1]
			if prev.start+prev.length > p.chunks[i].start {
				return nil, errors.New("disk image: overlapping chunks")
			}
		}
		parts = append(parts, p)
	}
	if len(parts) == 0 {
		return nil, errors.New("disk image: no partition")
	}
	return parts, nil
}

func (p *dmgPartition) ReadAt(b []byte, off int64) (int, error) {
	if off < 0 {
		return 0, errors.New("disk image: negative read offset")
	}
	done := 0
	for done < len(b) {
		i := sort.Search(len(p.chunks), func(i int) bool { return p.chunks[i].start+p.chunks[i].length > off })
		if i == len(p.chunks) {
			return done, io.EOF
		}
		c := p.chunks[i]
		if c.start > off { // a hole in the table reads as zeros
			n := int(min(int64(len(b)-done), c.start-off))
			clear(b[done : done+n])
			done += n
			off += int64(n)
			continue
		}
		n := int(min(int64(len(b)-done), c.start+c.length-off))
		switch c.kind {
		case dmgZero, dmgIgnore:
			clear(b[done : done+n])
		case dmgRaw:
			if _, err := p.img.ReadAt(b[done:done+n], c.data+off-c.start); err != nil {
				return done, err
			}
		default:
			if err := p.readChunk(i, b[done:done+n], off-c.start); err != nil {
				return done, err
			}
		}
		done += n
		off += int64(n)
	}
	return done, nil
}

// Called with the pool locked. Never evict pending jobs or active readers.
func (pool *dmgChunkPool) reserve(p *dmgPartition, i int) *dmgUnpacked {
	if u := p.cache[i]; u != nil {
		return u
	}
	if pool.active >= pool.ahead+1 {
		return nil
	}
	chunk := p.chunks[i]
	charge := chunk.size + chunk.length
	if charge > pool.limit {
		return nil
	}
	for pool.used+charge > pool.limit || len(pool.order) >= 3*pool.ahead+8 {
		found := -1
		for j, u := range pool.order {
			if u.readers != 0 {
				continue
			}
			select {
			case <-u.ready:
				found = j
			default:
				continue
			}
			break
		}
		if found < 0 {
			return nil
		}
		old := pool.order[found]
		delete(old.part.cache, old.index)
		pool.used -= old.part.chunks[old.index].length
		copy(pool.order[found:], pool.order[found+1:])
		pool.order[len(pool.order)-1] = nil
		pool.order = pool.order[:len(pool.order)-1]
	}
	u := &dmgUnpacked{part: p, index: i, ready: make(chan struct{})}
	p.cache[i] = u
	pool.order = append(pool.order, u)
	pool.used += charge
	pool.active++
	go func() {
		u.plain, u.err = p.unpack(i)
		pool.mu.Lock()
		pool.active--
		pool.used -= chunk.size
		close(u.ready)
		pool.changed.Broadcast()
		pool.mu.Unlock()
	}()
	return u
}

func (p *dmgPartition) readChunk(i int, dst []byte, off int64) error {
	pool := p.pool
	c := p.chunks[i]
	if c.size+c.length > pool.limit {
		return errors.New("disk image: chunk exceeds reader budget")
	}
	pool.mu.Lock()
	u := pool.reserve(p, i)
	for u == nil {
		pool.changed.Wait()
		u = pool.reserve(p, i)
	}
	u.readers++
	for k := i + 1; k < len(p.chunks) && k <= i+pool.ahead; k++ {
		if p.chunks[k].kind >= dmgADC && pool.reserve(p, k) == nil {
			break
		}
	}
	pool.mu.Unlock()
	<-u.ready
	if u.err == nil {
		copy(dst, u.plain[off:])
	}
	pool.mu.Lock()
	u.readers--
	if u.readers == 0 {
		pool.changed.Broadcast()
	}
	pool.mu.Unlock()
	return u.err
}

func (p *dmgPartition) unpack(i int) ([]byte, error) {
	c := p.chunks[i]
	packed := make([]byte, c.size)
	if _, err := p.img.ReadAt(packed, c.data); err != nil {
		return nil, fmt.Errorf("disk image: chunk at %d: %w", c.data, err)
	}
	plain := make([]byte, c.length)
	var err error
	switch c.kind {
	case dmgZlib:
		var r io.ReadCloser
		if r, err = zlib.NewReader(bytes.NewReader(packed)); err == nil {
			_, err = io.ReadFull(r, plain)
		}
	case dmgBzip2:
		_, err = io.ReadFull(bzip2.NewReader(bytes.NewReader(packed)), plain)
	case dmgLZMA:
		var r *xz.Reader
		if r, err = xz.NewReader(bytes.NewReader(packed)); err == nil {
			_, err = io.ReadFull(r, plain)
		}
	case dmgLZFSE:
		n := lzfse.DecodeBufferInto(packed, plain)
		if n == 0 {
			err = errors.New("invalid LZFSE data")
		} else if n < len(plain) {
			err = io.ErrUnexpectedEOF
		}
	case dmgADC:
		err = adcDecode(packed, plain)
	default:
		err = fmt.Errorf("chunk kind %#x is not known", c.kind)
	}
	// The last chunk of a partition can hold less than its sectors: the rest is zeros.
	if err == io.ErrUnexpectedEOF && i == len(p.chunks)-1 {
		err = nil
	}
	if err != nil {
		return nil, fmt.Errorf("disk image: chunk at %d (kind %#x): %w", c.data, c.kind, err)
	}
	return plain, nil
}

// adcDecode unpacks Apple Data Compression. A control byte starts each run: with bit 7 set,
// 1 to 128 plain bytes follow. With bit 6 set, a copy of 4 to 67 bytes from a distance in
// the next two bytes. Else a copy of 3 to 18 bytes, with a distance of 10 bits.
func adcDecode(in, out []byte) error {
	i, o := 0, 0
	for i < len(in) && o < len(out) {
		c := int(in[i])
		var n, dist int
		switch {
		case c&0x80 != 0:
			n = (c & 0x7f) + 1
			if i+1+n > len(in) || o+n > len(out) {
				return errors.New("ADC: a run past the end")
			}
			copy(out[o:], in[i+1:i+1+n])
			i += 1 + n
			o += n
			continue
		case c&0x40 != 0:
			if i+3 > len(in) {
				return errors.New("ADC: short input")
			}
			n = (c & 0x3f) + 4
			dist = int(in[i+1])<<8 | int(in[i+2])
			i += 3
		default:
			if i+2 > len(in) {
				return errors.New("ADC: short input")
			}
			n = (c >> 2) + 3
			dist = (c&3)<<8 | int(in[i+1])
			i += 2
		}
		if dist+1 > o || o+n > len(out) {
			return errors.New("ADC: a copy outside the output")
		}
		for k := 0; k < n; k++ { // the ranges can overlap: byte by byte
			out[o] = out[o-dist-1]
			o++
		}
	}
	if o < len(out) {
		return io.ErrUnexpectedEOF
	}
	return nil
}

// The HFS+ volume ------------------------------------------------------------------------

// hfsEntry is a file or a folder of the catalog.
type hfsEntry struct {
	id, parent uint32
	name       string
	folder     bool
	mode       uint16 // the file mode of the BSD info (type and permissions), 0: not set
	flags      uint8  // the owner flags of the BSD info (UF_COMPRESSED 0x20)
	special    uint32 // the link reference of a hard link
	kind       string // the file type and the creator of the Finder info, 8 bytes
	data, rsrc []byte // the fork records (80 bytes each)
}

type hfsVolume struct {
	decodeLimit int64 // optional ceiling for a worker’s compressed files and resource forks
	vol         io.ReaderAt
	blockSize   int64
	overflow    map[hfsOverflowKey][]hfsExtent // more extents of a fork, by the block that they start at
	entries     map[uint32]*hfsEntry
	children    map[uint32][]*hfsEntry
	decmpfs     map[uint32][]byte    // the com.apple.decmpfs attribute of a file
	inodes      map[uint32]*hfsEntry // the targets of hard links, by link reference
	wrote       func(bytes int64)    // extract calls it for the bytes of a file that it writes, if set
}

type hfsOverflowKey struct {
	file  uint32
	fork  uint8 // 0: data, 0xff: resource
	block uint32
}

const (
	hfsRootFolder  = 2
	hfsExtentsFile = 3
	hfsCatalogFile = 4
	hfsAttrFile    = 8
)

// fork returns a fork as a reader, with all its extents.
func (v *hfsVolume) fork(rec []byte, file uint32, kind uint8) (*hfsFile, error) {
	if len(rec) < 80 || binary.BigEndian.Uint64(rec) > math.MaxInt64 {
		return nil, errors.New("HFS+: invalid fork record")
	}
	f := &hfsFile{vol: v.vol, size: int64(binary.BigEndian.Uint64(rec))}
	total := binary.BigEndian.Uint32(rec[12:])
	var blocks uint32
	add := func(ext []byte) {
		for i := 0; i < 8; i++ {
			start, count := binary.BigEndian.Uint32(ext[i*8:]), binary.BigEndian.Uint32(ext[4+i*8:])
			if count != 0 {
				f.extents = append(f.extents, hfsExtent{int64(start) * v.blockSize, int64(count) * v.blockSize})
				blocks += count
			}
		}
	}
	add(rec[16:80])
	for blocks < total {
		more, ok := v.overflow[hfsOverflowKey{file, kind, blocks}]
		if !ok {
			return nil, fmt.Errorf("HFS+: file %d has no extent for block %d", file, blocks)
		}
		before := blocks
		for _, e := range more {
			f.extents = append(f.extents, e)
			blocks += uint32(e.length / v.blockSize)
		}
		if blocks <= before {
			return nil, fmt.Errorf("HFS+: file %d has an empty extent record", file)
		}
	}
	if int64(blocks)*v.blockSize < f.size {
		return nil, fmt.Errorf("HFS+: file %d is longer than its extents", file)
	}
	return f, nil
}

// hfsLeaves calls fn for each record of the leaf nodes of a B-tree file, in their order.
func hfsLeaves(tree *hfsFile, fn func(rec []byte) error) error {
	if tree.size < 512 {
		return nil
	}
	var head [512]byte
	if _, err := tree.ReadAt(head[:], 0); err != nil {
		return err
	}
	first := binary.BigEndian.Uint32(head[14+10:])
	nodeSize := int(binary.BigEndian.Uint16(head[14+18:]))
	if nodeSize < 512 || nodeSize > 65536 || nodeSize&(nodeSize-1) != 0 {
		return errors.New("HFS+: bad node size of a B-tree")
	}
	node := make([]byte, nodeSize)
	limit := int(tree.size/int64(nodeSize)) + 1
	for n, seen := first, 0; n != 0; seen++ {
		if seen > limit {
			return errors.New("HFS+: the leaf nodes of a B-tree form a loop")
		}
		if _, err := tree.ReadAt(node, int64(n)*int64(nodeSize)); err != nil {
			return fmt.Errorf("HFS+: B-tree node %d: %w", n, err)
		}
		if int8(node[8]) != -1 {
			return fmt.Errorf("HFS+: B-tree node %d is not a leaf", n)
		}
		records := int(binary.BigEndian.Uint16(node[10:]))
		if 14+2*(records+1) > nodeSize {
			return fmt.Errorf("HFS+: B-tree node %d: bad record count", n)
		}
		for r := 0; r < records; r++ {
			lo := int(binary.BigEndian.Uint16(node[nodeSize-2*(r+1):]))
			hi := int(binary.BigEndian.Uint16(node[nodeSize-2*(r+2):]))
			if lo < 14 || hi <= lo || hi > nodeSize {
				return fmt.Errorf("HFS+: B-tree node %d: bad record offset", n)
			}
			if err := fn(node[lo:hi]); err != nil {
				return err
			}
		}
		n = binary.BigEndian.Uint32(node[0:])
	}
	return nil
}

// hfsKey cuts a B-tree record into its key (after the length) and its data.
func hfsKey(rec []byte) (key, data []byte, ok bool) {
	if len(rec) < 2 {
		return nil, nil, false
	}
	n := int(binary.BigEndian.Uint16(rec))
	end := 2 + n
	end += end & 1
	if n < 2 || end > len(rec) {
		return nil, nil, false
	}
	return rec[2 : 2+n], rec[end:], true
}

func hfsName(b []byte) (string, bool) {
	if len(b) < 2 {
		return "", false
	}
	n := int(binary.BigEndian.Uint16(b))
	if 2+2*n > len(b) {
		return "", false
	}
	units := make([]uint16, n)
	for i := range units {
		units[i] = binary.BigEndian.Uint16(b[2+2*i:])
	}
	return string(utf16.Decode(units)), true
}

func openHFS(vol io.ReaderAt) (*hfsVolume, error) {
	var vh [512]byte
	if _, err := vol.ReadAt(vh[:], 1024); err != nil {
		return nil, err
	}
	if sig := string(vh[:2]); sig != "H+" && sig != "HX" {
		return nil, errors.New("not an HFS+ volume")
	}
	v := &hfsVolume{
		vol:       vol,
		blockSize: int64(binary.BigEndian.Uint32(vh[40:])),
		overflow:  map[hfsOverflowKey][]hfsExtent{},
		entries:   map[uint32]*hfsEntry{},
		children:  map[uint32][]*hfsEntry{},
		decmpfs:   map[uint32][]byte{},
		inodes:    map[uint32]*hfsEntry{},
	}
	if v.blockSize < 512 || v.blockSize&(v.blockSize-1) != 0 {
		return nil, errors.New("HFS+: bad block size")
	}
	// The extents file first: the other files can have more than eight extents.
	extents, err := v.fork(vh[192:272], hfsExtentsFile, 0)
	if err != nil {
		return nil, err
	}
	err = hfsLeaves(extents, func(rec []byte) error {
		key, data, ok := hfsKey(rec)
		if !ok || len(key) < 10 || len(data) < 64 {
			return nil
		}
		k := hfsOverflowKey{binary.BigEndian.Uint32(key[2:]), key[0], binary.BigEndian.Uint32(key[6:])}
		for i := 0; i < 8; i++ {
			start, count := binary.BigEndian.Uint32(data[i*8:]), binary.BigEndian.Uint32(data[4+i*8:])
			if count != 0 {
				v.overflow[k] = append(v.overflow[k], hfsExtent{int64(start) * v.blockSize, int64(count) * v.blockSize})
			}
		}
		return nil
	})
	if err != nil {
		return nil, err
	}
	catalog, err := v.fork(vh[272:352], hfsCatalogFile, 0)
	if err != nil {
		return nil, err
	}
	err = hfsLeaves(catalog, func(rec []byte) error {
		key, data, ok := hfsKey(rec)
		if !ok || len(key) < 6 || len(data) < 2 {
			return nil
		}
		name, ok := hfsName(key[4:])
		if !ok {
			return nil
		}
		e := &hfsEntry{parent: binary.BigEndian.Uint32(key), name: name}
		switch binary.BigEndian.Uint16(data) {
		case 1: // a folder
			if len(data) < 88 {
				return nil
			}
			e.folder = true
		case 2: // a file
			if len(data) < 248 {
				return nil
			}
			e.kind = string(data[48:56])
			e.data, e.rsrc = bytes.Clone(data[88:168]), bytes.Clone(data[168:248])
		default: // a thread record
			return nil
		}
		e.id = binary.BigEndian.Uint32(data[8:])
		e.flags = data[41]
		e.mode = binary.BigEndian.Uint16(data[42:])
		e.special = binary.BigEndian.Uint32(data[44:])
		v.entries[e.id] = e
		v.children[e.parent] = append(v.children[e.parent], e)
		return nil
	})
	if err != nil {
		return nil, err
	}
	// The files that hard links name: "iNodeN" in a folder at the top with a name that starts
	// with four zero characters.
	for _, e := range v.children[hfsRootFolder] {
		if e.folder && strings.HasSuffix(e.name, "HFS+ Private Data") {
			for _, in := range v.children[e.id] {
				var n uint32
				if _, err := fmt.Sscanf(in.name, "iNode%d", &n); err == nil {
					v.inodes[n] = in
				}
			}
		}
	}
	if binary.BigEndian.Uint64(vh[352:]) != 0 {
		attrs, err := v.fork(vh[352:432], hfsAttrFile, 0)
		if err != nil {
			return nil, err
		}
		err = hfsLeaves(attrs, func(rec []byte) error {
			key, data, ok := hfsKey(rec)
			if !ok || len(key) < 12 || len(data) < 16 {
				return nil
			}
			name, ok := hfsName(key[10:])
			if !ok || name != "com.apple.decmpfs" || binary.BigEndian.Uint32(data) != 0x10 { // inline data
				return nil
			}
			n := int(binary.BigEndian.Uint32(data[12:]))
			if 16+n > len(data) {
				return nil
			}
			v.decmpfs[binary.BigEndian.Uint32(key[2:])] = bytes.Clone(data[16 : 16+n])
			return nil
		})
		if err != nil {
			return nil, err
		}
	}
	return v, nil
}

// content returns the bytes of a file: its data fork, or what its compressed form holds.
func (v *hfsVolume) content(e *hfsEntry) (io.Reader, int64, error) {
	if head, ok := v.decmpfs[e.id]; ok && e.flags&0x20 != 0 {
		plain, err := v.decompress(e, head)
		if err != nil {
			return nil, 0, fmt.Errorf("%s: %w", e.name, err)
		}
		return bytes.NewReader(plain), int64(len(plain)), nil
	}
	f, err := v.fork(e.data, e.id, 0)
	if err != nil {
		return nil, 0, err
	}
	return io.NewSectionReader(f, 0, f.size), f.size, nil
}

// lzvnBlock wraps a raw LZVN stream. The LZFSE library reads LZVN only as a block of an LZFSE
// stream ("bvxn"), so the stream gets the head and the end mark of such a block.
func lzvnBlock(in []byte, size int) []byte {
	block := make([]byte, 0, len(in)+16)
	block = append(block, "bvxn"...)
	block = binary.LittleEndian.AppendUint32(block, uint32(size))
	block = binary.LittleEndian.AppendUint32(block, uint32(len(in)))
	block = append(block, in...)
	block = append(block, "bvx$"...)
	return block
}

// decompress reads a file that HFS+ keeps compressed. The attribute starts with "fpmc", the
// kind and the size of the file. The data follows in the attribute, or it is in the
// resource fork as blocks of 64 KiB.
func (v *hfsVolume) decompress(e *hfsEntry, head []byte) ([]byte, error) {
	if len(head) < 16 || string(head[:4]) != "fpmc" {
		return nil, errors.New("bad compression head")
	}
	kind := binary.LittleEndian.Uint32(head[4:])
	size := int64(binary.LittleEndian.Uint64(head[8:]))
	if size < 0 || size > 4<<30 || v.decodeLimit > 0 && size > v.decodeLimit {
		return nil, errors.New("bad size of a compressed file")
	}
	inline := head[16:]
	unzlib := func(b []byte, want int) ([]byte, error) {
		if len(b) > 0 && b[0]&0x0f == 0x0f { // stored
			if len(b)-1 != want {
				return nil, errors.New("wrong uncompressed block length")
			}
			return b[1:], nil
		}
		r, err := zlib.NewReader(bytes.NewReader(b))
		if err != nil {
			return nil, err
		}
		defer r.Close()
		out := make([]byte, want)
		_, err = io.ReadFull(r, out)
		return out, err
	}
	unlz := func(b []byte, want int, raw bool) ([]byte, error) {
		if len(b) > 0 && (b[0] == 0x06 || b[0] == 0xff) { // stored
			if len(b)-1 != want {
				return nil, errors.New("wrong uncompressed block length")
			}
			return b[1:], nil
		}
		if raw {
			b = lzvnBlock(b, want)
		}
		out := make([]byte, want+1)
		if lzfse.DecodeBufferInto(b, out) != want {
			return nil, errors.New("the LZFSE library could not read a block")
		}
		return out[:want], nil
	}
	const block = 65536
	rsrc := func() ([]byte, error) {
		f, err := v.fork(e.rsrc, e.id, 0xff)
		if err != nil {
			return nil, err
		}
		if f.size > 4<<30 || v.decodeLimit > 0 && f.size > v.decodeLimit {
			return nil, errors.New("resource fork too long")
		}
		b := make([]byte, f.size)
		_, err = f.ReadAt(b, 0)
		return b, err
	}
	var out []byte
	switch kind {
	case 3:
		plain, err := unzlib(inline, int(size))
		return plain, err
	case 7, 11:
		plain, err := unlz(inline, int(size), kind == 7)
		return plain, err
	case 4: // zlib blocks: the resource fork is a resource file with one resource
		b, err := rsrc()
		if err != nil {
			return nil, err
		}
		if len(b) < 16 {
			return nil, errors.New("short resource fork")
		}
		base := int(binary.BigEndian.Uint32(b)) + 4
		if base+4 > len(b) {
			return nil, errors.New("bad resource fork")
		}
		count := int(binary.LittleEndian.Uint32(b[base:]))
		if int64(count) != (size+block-1)/block || count > (len(b)-base-4)/8 {
			return nil, errors.New("bad block count")
		}
		out = make([]byte, 0, size)
		for i := 0; i < count; i++ {
			at := base + 4 + i*8
			if at+8 > len(b) {
				return nil, errors.New("bad block table")
			}
			off, n := base+int(binary.LittleEndian.Uint32(b[at:])), int(binary.LittleEndian.Uint32(b[at+4:]))
			if off < 0 || n < 0 || off+n > len(b) {
				return nil, errors.New("bad block table")
			}
			plain, err := unzlib(b[off:off+n], int(min(int64(block), size-int64(len(out)))))
			if err != nil {
				return nil, err
			}
			out = append(out, plain...)
		}
	case 8, 12: // LZVN or LZFSE blocks: a table of offsets, then the blocks
		b, err := rsrc()
		if err != nil {
			return nil, err
		}
		if len(b) < 8 {
			return nil, errors.New("short resource fork")
		}
		count := int(binary.LittleEndian.Uint32(b))/4 - 1
		if int64(count) != (size+block-1)/block || count > len(b)/4-1 {
			return nil, errors.New("bad block count")
		}
		out = make([]byte, 0, size)
		for i := 0; i < count; i++ {
			if (i+2)*4 > len(b) {
				return nil, errors.New("bad block table")
			}
			lo, hi := int(binary.LittleEndian.Uint32(b[i*4:])), int(binary.LittleEndian.Uint32(b[(i+1)*4:]))
			if lo < 0 || hi < lo || hi > len(b) {
				return nil, errors.New("bad block table")
			}
			plain, err := unlz(b[lo:hi], int(min(int64(block), size-int64(len(out)))), kind == 8)
			if err != nil {
				return nil, err
			}
			out = append(out, plain...)
		}
	default:
		return nil, fmt.Errorf("compression kind %d is not known", kind)
	}
	if int64(len(out)) != size {
		return nil, fmt.Errorf("compressed file gave %d bytes, not %d", len(out), size)
	}
	return out, nil
}

// hostName is the name of an entry as a file name of the host. HFS+ keeps a slash in a
// name as it is and shows a colon for it, as the BSD layer of macOS does.
func hostName(name string) (string, error) {
	name = strings.ReplaceAll(name, "/", ":")
	if name == "" || name == "." || name == ".." || strings.ContainsRune(name, 0) {
		return "", fmt.Errorf("the image has an entry with the name %q", name)
	}
	return name, nil
}

// extract writes the entry and all below it to dest, and returns the count of files and
// their bytes.
func (v *hfsVolume) extract(e *hfsEntry, dest string) (files, size int64, err error) {
	const typeMask, symlink, regular, folder = 0xf000, 0xa000, 0x8000, 0x4000
	if e.folder {
		if e.mode != 0 && e.mode&typeMask != folder {
			return 0, 0, nil
		}
		if err := os.Mkdir(dest, 0o755); err != nil {
			return 0, 0, err
		}
		for _, c := range v.children[e.id] {
			name, err := hostName(c.name)
			if err != nil {
				return files, size, err
			}
			f, s, err := v.extract(c, filepath.Join(dest, name))
			files, size = files+f, size+s
			if err != nil {
				return files, size, err
			}
		}
		// The mode last: a folder without write permission must take its files first.
		if perm := os.FileMode(e.mode & 0o777); e.mode != 0 {
			return files, size, os.Chmod(dest, perm|0o700)
		}
		return files, size, nil
	}
	if e.kind == "hlnkhfs+" { // a hard link: the file is in the private folder
		target, ok := v.inodes[e.special]
		if !ok {
			return 0, 0, fmt.Errorf("%s: the target of the hard link is missing", e.name)
		}
		e = target
	}
	switch {
	case e.mode&typeMask == symlink:
		r, n, err := v.content(e)
		if err != nil {
			return 0, 0, err
		}
		if n > 4096 {
			return 0, 0, fmt.Errorf("%s: a symbolic link of %d bytes", e.name, n)
		}
		target, err := io.ReadAll(r)
		if err != nil {
			return 0, 0, err
		}
		return 1, 0, os.Symlink(string(target), dest)
	case e.mode == 0 || e.mode&typeMask == regular:
		r, n, err := v.content(e)
		if err != nil {
			return 0, 0, err
		}
		perm := os.FileMode(0o644)
		if e.mode != 0 {
			perm = os.FileMode(e.mode&0o777) | 0o600
		}
		out, err := os.OpenFile(dest, os.O_WRONLY|os.O_CREATE|os.O_EXCL, perm)
		if err != nil {
			return 0, 0, err
		}
		var from io.Reader = r
		if v.wrote != nil {
			from = countReader{r, v.wrote} // a large file moves the count while it is written
		}
		if _, err = io.CopyBuffer(out, from, make([]byte, 1<<20)); err != nil {
			out.Close()
			return 0, 0, fmt.Errorf("%s: %w", e.name, err)
		}
		if err := out.Close(); err != nil {
			return 0, 0, err
		}
		return 1, n, os.Chmod(dest, perm) // the mode again: the process mask took bits away
	}
	return 0, 0, nil // a device or a pipe: not a part of an application
}

// The command ------------------------------------------------------------------------------

// percentOut writes "percent N" lines for the window, one for each new whole percent of
// the work (shell/MainWindow.cpp reads them).
type percentOut struct {
	mu    sync.Mutex
	total int64
	done  int64
	last  int64
}

func newPercentOut(total int64) *percentOut { return &percentOut{total: total, last: -1} }

func (p *percentOut) add(n int64) {
	p.mu.Lock()
	defer p.mu.Unlock()
	p.done += n
	if p.total <= 0 {
		return
	}
	if now := min(100, p.done*100/p.total); now != p.last {
		p.last = now
		fmt.Printf("percent %d\n", now)
	}
}

// countReader tells count how many bytes each read gave.
type countReader struct {
	r     io.Reader
	count func(int64)
}

func (r countReader) Read(b []byte) (int, error) {
	n, err := r.r.Read(b)
	r.count(int64(n))
	return n, err
}

// treeSize is the count of bytes that extract writes for the entry and all below it.
func (v *hfsVolume) treeSize(e *hfsEntry) int64 {
	if e.folder {
		var sum int64
		for _, c := range v.children[e.id] {
			sum += v.treeSize(c)
		}
		return sum
	}
	if e.kind == "hlnkhfs+" {
		if target, ok := v.inodes[e.special]; ok {
			e = target
		}
	}
	if head, ok := v.decmpfs[e.id]; ok && e.flags&0x20 != 0 && len(head) >= 16 {
		return int64(binary.LittleEndian.Uint64(head[8:]))
	}
	if len(e.data) >= 8 {
		return int64(binary.BigEndian.Uint64(e.data))
	}
	return 0
}

// appVolume is the volume of a disk image that holds applications.
type appVolume struct {
	hfs  *hfsVolume
	apfs *image
	apps []string // the names of the application folders at the top
}

func openAppVolume(source io.ReaderAt, size int64, path string) (*appVolume, error) {
	parts, err := openDMG(source, size)
	if err != nil {
		return nil, err
	}
	var problems []string
	for _, p := range parts {
		var probe [2048]byte
		if n, _ := p.ReadAt(probe[:], 0); n < len(probe) {
			continue
		}
		switch {
		case string(probe[1024:1026]) == "H+" || string(probe[1024:1026]) == "HX":
			v, err := openHFS(p)
			if err != nil {
				problems = append(problems, err.Error())
				continue
			}
			av := &appVolume{hfs: v}
			for _, e := range v.children[hfsRootFolder] {
				if e.folder && strings.HasSuffix(e.name, ".app") {
					av.apps = append(av.apps, e.name)
				}
			}
			sort.Strings(av.apps)
			return av, nil
		case string(probe[32:36]) == "NXSB":
			img := &image{path: path, source: p, size: p.size}
			r, err := img.reader()
			if err != nil {
				problems = append(problems, err.Error())
				continue
			}
			top, err := r.Lookup("")
			if err != nil {
				problems = append(problems, err.Error())
				continue
			}
			entries, err := r.ReadDirID(top.ID)
			if err != nil {
				problems = append(problems, err.Error())
				continue
			}
			av := &appVolume{apfs: img}
			for _, e := range entries {
				if strings.HasSuffix(e.Name, ".app") {
					av.apps = append(av.apps, e.Name)
				}
			}
			sort.Strings(av.apps)
			return av, nil
		}
	}
	if len(problems) != 0 {
		return nil, errors.New(strings.Join(problems, "; "))
	}
	return nil, errors.New("the disk image has no HFS+ or APFS volume")
}

// installApp puts the application `name` of the volume into dir, in the place of one with
// the same name. It writes to a second name first, so that a failed copy leaves the old
// application as it was.
func (av *appVolume) installApp(name, dir string) (files, size int64, err error) {
	host, err := hostName(name)
	if err != nil {
		return 0, 0, err
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return 0, 0, err
	}
	final := filepath.Join(dir, host)
	fresh := filepath.Join(dir, "."+host+".apfelkern-new")
	old := filepath.Join(dir, "."+host+".apfelkern-old")
	for _, p := range []string{fresh, old} {
		if err := removeTree(p); err != nil {
			return 0, 0, err
		}
	}
	if av.hfs != nil {
		for _, e := range av.hfs.children[hfsRootFolder] {
			if e.folder && e.name == name {
				av.hfs.wrote = newPercentOut(av.hfs.treeSize(e)).add
				files, size, err = av.hfs.extract(e, fresh)
				break
			}
		}
	} else {
		var mu sync.Mutex
		err = extract(av.apfs, "/"+name, fresh, nil, func(f, b int64) {
			mu.Lock()
			files, size = f, b
			mu.Unlock()
		})
	}
	if err != nil {
		removeTree(fresh)
		return files, size, err
	}
	if _, err := os.Lstat(fresh); err != nil {
		return 0, 0, fmt.Errorf("%s is not in the image", name)
	}
	if _, err := os.Lstat(final); err == nil {
		if err := os.Rename(final, old); err != nil {
			removeTree(fresh)
			return files, size, err
		}
	}
	if err := os.Rename(fresh, final); err != nil {
		os.Rename(old, final)
		return files, size, err
	}
	return files, size, removeTree(old)
}

// removeTree removes a folder tree, also one with folders that have no write permission.
func removeTree(path string) error {
	if _, err := os.Lstat(path); err != nil {
		return nil
	}
	filepath.WalkDir(path, func(p string, d os.DirEntry, err error) error {
		if err == nil && d.IsDir() {
			os.Chmod(p, 0o700)
		}
		return nil
	})
	return os.RemoveAll(path)
}

func appCmd(args []string) error {
	fl := flag.NewFlagSet("app", flag.ExitOnError)
	root := fl.String("root", "", "the root: the applications go into its Applications folder")
	list := fl.Bool("ls", false, "list the applications of the image and install none")
	fl.Parse(args)
	if fl.NArg() != 1 || (*root == "" && !*list) {
		usage()
	}
	path := fl.Arg(0)
	f, err := os.Open(path)
	if err != nil {
		return err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return err
	}
	if isXar(f) { // a .xip archive (xip.go)
		if !*list {
			if _, err := os.Stat(filepath.Join(*root, "System", "Library")); err != nil {
				return fmt.Errorf("%s is not a root: %w", *root, err)
			}
		}
		apps, files, size, err := installXip(f, filepath.Join(*root, "Applications"), *list)
		if err != nil {
			return fmt.Errorf("%s: %w", path, err)
		}
		for _, name := range apps {
			if *list {
				fmt.Println(name)
			} else {
				fmt.Printf("installed Applications/%s (%d files, %d MB in the archive)\n", name, files, size>>20)
			}
		}
		return nil
	}
	av, err := openAppVolume(f, info.Size(), path)
	if err != nil {
		return fmt.Errorf("%s: %w", path, err)
	}
	if len(av.apps) == 0 {
		return fmt.Errorf("%s: no application at the top of the disk image", path)
	}
	if *list {
		for _, name := range av.apps {
			fmt.Println(name)
		}
		return nil
	}
	if _, err := os.Stat(filepath.Join(*root, "System", "Library")); err != nil {
		return fmt.Errorf("%s is not a root: %w", *root, err)
	}
	for _, name := range av.apps {
		files, size, err := av.installApp(name, filepath.Join(*root, "Applications"))
		if err != nil {
			return fmt.Errorf("%s: %w", name, err)
		}
		// The window reads this line (shell/MainWindow.cpp).
		fmt.Printf("installed Applications/%s (%d files, %d MB)\n", name, files, size>>20)
	}
	return nil
}
