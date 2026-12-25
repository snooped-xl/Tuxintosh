// SPDX-License-Identifier: GPL-3.0-or-later

// Apfelkern: the files of a cryptex of the Intel installer (intel.go), which is not an image
// there but a patch that makes one: payloadv2/image_patches/cryptex-*, magic RIDIFF10.
//
// No description of the format is public, and the one open reader (blacktop/ipsw, MIT)
// reads the header and hands the rest to a library of Apple's. What is here was worked out
// from the 26.7.3 installer's own file, for the case the installer has: a patch that needs
// no older image (one variant, one control that spans the whole data).
//
//	header   "RIDIFF10", variants u16, flags u64, controls u64, excess u32,
//	         metadata offset u64, controls offset u64, data offset u64 per variant,
//	         size of the patch u64. Little-endian, no padding.
//	metadata (pbzx) a 32-byte digest, the image's size, a word, the count of extents, the
//	         count of forks; the extents (offset and size in the image, 16 bytes each);
//	         then a record a fork.
//	controls (pbzx) pairs of 64-bit words: here one, 0 and the size of the decoded data.
//	data     (pbzx) the content of every fork, not compressed, in the order of the fork
//	         records; then every byte of the image that is in no extent, in the image's order.
//
// The image is an APFS container whose larger files are stored compressed (decmpfs, in
// 64 KiB chunks). A fork is such a file's data. Its record is six 64-bit words: the size of
// the content, the size it has in the image, 1, the file's ID in the volume, the count of
// the content, the size it has in the image, 1, the index of its first extent in the extent
// table, the count of its extents, and a word not understood; then a byte, and for each
// chunk the 32-bit size it has compressed, with the 64-bit offset of the chunk's end in the
// fork between two sizes. The fork starts with the table of those offsets (32 bits each,
// the first is the table's own size), as a resource fork of a compressed file does.
//
// To make the image as Apple's library does, each fork would have to be compressed again to
// the same bytes. Nothing here needs the image: the files are what is wanted, and the patch
// has their content. So the image is made with only the table in each fork, which is
// enough for the APFS reader to open every file and give its name and mode. Which file a
// fork is the content of is found by what the reader reads when it opens the file: the
// table, in the fork's first extent. The content is then written from the patch's data.
package main

import (
	"bufio"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"

	"github.com/blacktop/go-apfs"
	"github.com/blacktop/go-apfs/types"
)

type ridiffFork struct {
	size    int64      // of the content
	extents [][2]int64 // where the fork is in the image, in the fork's order
	table   []byte     // what the fork starts with
}

type ridiff struct {
	imageSize int64
	extents   [][2]int64 // offset, size: sorted by offset
	owner     []int      // for each of extents, its fork
	forks     []ridiffFork
	forkBytes int64             // the size of all forks' content: where the image's own bytes start
	data      *io.SectionReader // the pbzx stream
	dataSize  int64             // its decoded size
}

func readPbzx(r io.Reader) ([]byte, error) {
	pr, err := newPbzxReader(r)
	if err != nil {
		return nil, err
	}
	return io.ReadAll(pr)
}

func openRIDIFF(r io.ReaderAt, size int64) (*ridiff, error) {
	var head [62]byte
	if _, err := r.ReadAt(head[:], 0); err != nil {
		return nil, err
	}
	if string(head[:8]) != "RIDIFF10" {
		return nil, errors.New("not a RIDIFF10 patch")
	}
	le := binary.LittleEndian
	variants := le.Uint16(head[8:])
	metaOff, ctlOff := int64(le.Uint64(head[30:])), int64(le.Uint64(head[38:]))
	dataOff, patchSize := int64(le.Uint64(head[46:])), int64(le.Uint64(head[54:]))
	if variants != 1 {
		return nil, fmt.Errorf("RIDIFF10 patch with %d variants: only a patch that needs no older image is read", variants)
	}
	if !(62 <= metaOff && metaOff < ctlOff && ctlOff < dataOff && dataOff < patchSize && patchSize <= size) {
		return nil, errors.New("RIDIFF10 patch: bad offsets")
	}
	ctl, err := readPbzx(io.NewSectionReader(r, ctlOff, dataOff-ctlOff))
	if err != nil {
		return nil, fmt.Errorf("RIDIFF10 controls: %w", err)
	}
	if len(ctl) != 16 || le.Uint64(ctl) != 0 {
		return nil, errors.New("RIDIFF10 patch: more than one control, so it changes an older image")
	}
	d := &ridiff{dataSize: int64(le.Uint64(ctl[8:])), data: io.NewSectionReader(r, dataOff, patchSize-dataOff)}

	m, err := readPbzx(io.NewSectionReader(r, metaOff, ctlOff-metaOff))
	if err != nil {
		return nil, fmt.Errorf("RIDIFF10 metadata: %w", err)
	}
	if len(m) < 64 {
		return nil, errors.New("RIDIFF10 metadata: short")
	}
	d.imageSize = int64(le.Uint64(m[32:]))
	extents, forks := le.Uint64(m[48:]), le.Uint64(m[56:])
	if extents > 1<<24 || forks > 1<<24 || uint64(len(m)) < 64+extents*16 {
		return nil, errors.New("RIDIFF10 metadata: bad counts")
	}
	var inExtents int64
	for i := uint64(0); i < extents; i++ {
		e := [2]int64{int64(le.Uint64(m[64+i*16:])), int64(le.Uint64(m[72+i*16:]))}
		if e[0] < 0 || e[1] < 0 || e[0]+e[1] > d.imageSize {
			return nil, errors.New("RIDIFF10 metadata: an extent outside the image")
		}
		d.extents = append(d.extents, e)
		inExtents += e[1]
	}
	// The layout is taken from one file, so everything that can be checked is checked.
	unknown := errors.New("RIDIFF10 metadata: the fork records are not in the form known")
	inOrder := d.extents
	ownerOf := map[int64]int{} // by the extent's offset
	p := 64 + int(extents)*16
	var ofExtents uint64
	for i := uint64(0); i < forks; i++ {
		if p+49 > len(m) {
			return nil, errors.New("RIDIFF10 metadata: short fork record")
		}
		content, stored := int64(le.Uint64(m[p:])), int64(le.Uint64(m[p+8:]))
		first, count := le.Uint64(m[p+24:]), le.Uint64(m[p+32:])
		if content <= 0 || content > 1<<40 || stored <= 0 || stored >= 1<<32 {
			return nil, errors.New("RIDIFF10 metadata: bad fork size")
		}
		if count == 0 || first+count > extents {
			return nil, fmt.Errorf("%w (fork %d: extents %d+%d)", unknown, i, first, count)
		}
		f := ridiffFork{size: content, extents: inOrder[first : first+count]}
		var room int64
		for _, e := range f.extents {
			ownerOf[e[0]] = len(d.forks)
			room += e[1]
		}
		chunks := int((content + 65535) / 65536)
		p += 49
		if p+chunks*12-8 > len(m) {
			return nil, errors.New("RIDIFF10 metadata: short fork record")
		}
		f.table = make([]byte, (chunks+1)*4)
		end := int64(len(f.table))
		le.PutUint32(f.table, uint32(end))
		for c := 0; c < chunks; c++ {
			end += int64(le.Uint32(m[p:]))
			if c < chunks-1 && int64(le.Uint64(m[p+4:])) != end {
				return nil, fmt.Errorf("%w (fork %d: chunk %d)", unknown, i, c)
			}
			le.PutUint32(f.table[(c+1)*4:], uint32(end))
			p += 12
		}
		p -= 8
		if end != stored || stored > room {
			return nil, fmt.Errorf("%w (fork %d: %d bytes of chunks, %d stored, %d in its extents)", unknown, i, end, stored, room)
		}
		d.forks = append(d.forks, f)
		d.forkBytes += content
		ofExtents += count
	}
	if p != len(m) || ofExtents != extents {
		return nil, unknown
	}
	d.extents = append([][2]int64(nil), inOrder...)
	sort.Slice(d.extents, func(i, j int) bool { return d.extents[i][0] < d.extents[j][0] })
	for i, e := range d.extents {
		if i > 0 && e[0] < d.extents[i-1][0]+d.extents[i-1][1] {
			return nil, errors.New("RIDIFF10 metadata: extents overlap")
		}
		fork, owned := ownerOf[e[0]]
		if !owned {
			return nil, unknown
		}
		d.owner = append(d.owner, fork)
	}
	if d.forkBytes+d.imageSize-inExtents != d.dataSize {
		return nil, errors.New("RIDIFF10 patch: the data is not the forks' content and the rest of the image")
	}
	return d, nil
}

// writeBareImage writes the image with only the table in each fork: the bytes of the
// patch's data after the forks' content, into every part of the image that is in no
// extent, then the tables. The data's chunks before that are passed over, not decoded.
func (d *ridiff) writeBareImage(path string) error {
	var head [12]byte
	if _, err := d.data.ReadAt(head[:], 0); err != nil {
		return err
	}
	if string(head[:4]) != "pbzx" {
		return errors.New("RIDIFF10 data: not a pbzx stream")
	}
	// The chunk that holds the first byte after the forks.
	off, decodedAt := int64(12), int64(0)
	for {
		var sizes [16]byte
		if _, err := d.data.ReadAt(sizes[:], off); err != nil {
			return fmt.Errorf("RIDIFF10 data: %w", err)
		}
		decoded, stored := int64(binary.BigEndian.Uint64(sizes[:])), int64(binary.BigEndian.Uint64(sizes[8:]))
		if decoded <= 0 || stored <= 0 || stored > decoded {
			return errors.New("RIDIFF10 data: bad chunk header")
		}
		if decodedAt+decoded > d.forkBytes {
			break
		}
		decodedAt += decoded
		off += 16 + stored
	}
	// A pbzx stream of its own from there: the same header, then the chunks.
	rest := io.MultiReader(bytesReader(head[:]), io.NewSectionReader(d.data, off, d.data.Size()-off))
	pr, err := newPbzxReader(bufio.NewReaderSize(rest, 1<<20))
	if err != nil {
		return err
	}
	if _, err := io.CopyN(io.Discard, pr, d.forkBytes-decodedAt); err != nil {
		return err
	}
	out, err := os.Create(path)
	if err != nil {
		return err
	}
	defer out.Close()
	if err := out.Truncate(d.imageSize); err != nil {
		return err
	}
	pos := int64(0)
	gap := func(to int64) error {
		if to > pos {
			if _, err := out.Seek(pos, io.SeekStart); err != nil {
				return err
			}
			if _, err := io.CopyN(out, pr, to-pos); err != nil {
				return fmt.Errorf("RIDIFF10 data: %w", err)
			}
		}
		return nil
	}
	for _, e := range d.extents {
		if err := gap(e[0]); err != nil {
			return err
		}
		pos = e[0] + e[1]
	}
	if err := gap(d.imageSize); err != nil {
		return err
	}
	for _, f := range d.forks {
		table := f.table
		for _, e := range f.extents {
			n := min(int64(len(table)), e[1])
			if _, err := out.WriteAt(table[:n], e[0]); err != nil {
				return err
			}
			if table = table[n:]; len(table) == 0 {
				break
			}
		}
	}
	return out.Close()
}

type bytesReaderT struct {
	b []byte
}

func (r *bytesReaderT) Read(p []byte) (int, error) {
	if len(r.b) == 0 {
		return 0, io.EOF
	}
	n := copy(p, r.b)
	r.b = r.b[n:]
	return n, nil
}

func bytesReader(b []byte) io.Reader { return &bytesReaderT{append([]byte(nil), b...)} }

// A file of the image that a fork has the content of.
type forkFile struct {
	paths []string // relative; more than one: hard links
	mode  os.FileMode
}

// forkTrace is the image, and notes the fork that the last read was in.
type forkTrace struct {
	io.ReaderAt
	d    *ridiff
	fork int // -1: none
}

func (t *forkTrace) ReadAt(b []byte, off int64) (int, error) {
	i := sort.Search(len(t.d.extents), func(i int) bool { return t.d.extents[i][0]+t.d.extents[i][1] > off })
	if i < len(t.d.extents) && t.d.extents[i][0] <= off {
		t.fork = t.d.owner[i]
	}
	return t.ReaderAt.ReadAt(b, off)
}

// forkFiles walks the image for the regular files that a fork is the content of, by fork.
func forkFiles(r *apfs.Reader, t *forkTrace, id uint64, rel string, byID map[uint64]int, out map[int]*forkFile) error {
	entries, err := r.ReadDirID(id)
	if err != nil {
		return fmt.Errorf("%s: %w", rel, err)
	}
	for _, ent := range entries {
		child := ent.Name
		if rel != "" {
			child = rel + "/" + ent.Name
		}
		switch ent.Type {
		case uint16(types.DT_DIR):
			if err := forkFiles(r, t, ent.ID, child, byID, out); err != nil {
				return err
			}
		case uint16(types.DT_REG):
			fork, seen := byID[ent.ID]
			if !seen {
				t.fork = -1
				of, err := r.OpenFileID(ent.ID)
				if err != nil {
					return fmt.Errorf("%s: %w", child, err)
				}
				if t.fork < 0 && of.Size > 0 { // a file that is not compressed
					var one [1]byte
					of.ReadAt(one[:], 0)
				}
				fork = t.fork
				byID[ent.ID] = fork
				if fork >= 0 {
					if out[fork] != nil {
						return fmt.Errorf("%s and %s have the same fork", child, out[fork].paths[0])
					}
					if of.Size != t.d.forks[fork].size {
						return fmt.Errorf("%s: its size is not its fork's", child)
					}
					out[fork] = &forkFile{mode: unixMode(of.Mode)}
				}
			}
			if fork >= 0 {
				out[fork].paths = append(out[fork].paths, child)
			}
		}
	}
	return nil
}

// extractCryptex unpacks the files of the cryptex that the patch makes into dest.
func extractCryptex(patch io.ReaderAt, size int64, dest string, skip func(string) bool, progress func(files, bytes int64)) error {
	d, err := openRIDIFF(patch, size)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(dest, 0o755); err != nil {
		return err
	}
	bare, err := os.CreateTemp(filepath.Dir(filepath.Clean(dest)), ".cryptex-*.img")
	if err != nil {
		return err
	}
	bare.Close()
	defer os.Remove(bare.Name())
	if err := d.writeBareImage(bare.Name()); err != nil {
		return err
	}
	img, err := openImage(bare.Name())
	if err != nil {
		return err
	}
	defer img.Close()
	trace := &forkTrace{ReaderAt: img.source, d: d, fork: -1}
	walker, err := apfs.OpenReader(trace, img.size)
	if err != nil {
		return err
	}
	top, err := walker.Lookup("")
	if err != nil {
		return err
	}
	byFork := map[int]*forkFile{}
	if err := forkFiles(walker, trace, top.ID, "", map[uint64]int{}, byFork); err != nil {
		return err
	}
	if len(byFork) != len(d.forks) {
		return fmt.Errorf("RIDIFF10 patch: %d of its %d forks are no file of the image", len(d.forks)-len(byFork), len(d.forks))
	}
	forked := map[string]bool{}
	for _, ff := range byFork {
		for _, p := range ff.paths {
			forked[p] = true
		}
	}
	// Everything a fork is not the content of: the folders, the links, the small files.
	err = extract(img, "", dest, func(rel string) bool { return forked[rel] || (skip != nil && skip(rel)) }, nil)
	if err != nil {
		return err
	}
	// The forks, in the data's order.
	pr, err := newPbzxReader(bufio.NewReaderSize(io.NewSectionReader(d.data, 0, d.data.Size()), 1<<20))
	if err != nil {
		return err
	}
	var files, total int64
	next := tick()
	for i, f := range d.forks {
		ff := byFork[i]
		var targets []string
		if ff != nil {
			for _, p := range ff.paths {
				if skip == nil || !skip(p) {
					targets = append(targets, filepath.Join(dest, p))
				}
			}
		}
		if len(targets) == 0 {
			if _, err := io.CopyN(io.Discard, pr, f.size); err != nil {
				return fmt.Errorf("RIDIFF10 data: %w", err)
			}
			continue
		}
		first := targets[0]
		if err := os.MkdirAll(filepath.Dir(first), 0o755); err != nil {
			return err
		}
		os.Remove(first)
		out, err := os.OpenFile(first, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, ff.mode.Perm()|0o600)
		if err != nil {
			return err
		}
		_, err = io.CopyN(out, pr, f.size)
		if cerr := out.Close(); err == nil {
			err = cerr
		}
		if err != nil {
			return fmt.Errorf("%s: %w", ff.paths[0], err)
		}
		for _, target := range targets[1:] { // hard links
			if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
				return err
			}
			os.Remove(target)
			if err := os.Link(first, target); err != nil {
				return err
			}
		}
		files++
		total += f.size
		select {
		case <-next:
			if progress != nil {
				progress(files, total)
			}
			next = tick()
		default:
		}
	}
	if progress != nil {
		progress(files, total)
	}
	fmt.Printf("files from forks %d\n", len(d.forks))
	return nil
}
