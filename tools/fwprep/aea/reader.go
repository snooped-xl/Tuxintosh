package aea

import (
	"context"
	"fmt"
	"io"
	"sync"

	lru "github.com/hashicorp/golang-lru/v2"
)

// Reader authenticates cluster metadata and decrypts only requested AEA segments.
// It does not verify unread payloads, archive padding, or an external APFS seal.
//
// It is safe for concurrent use, and readers of different segments decrypt them at the
// same time (fwprep's workers each read files of their own): a segment is decrypted
// once, by the first reader that wants it, while the others that want it wait for it.
// (In ipsw the reads were serialized, one segment at a time.)
type Reader struct {
	source   io.ReaderAt
	root     RootHeader
	segments []decryptSegment

	mu       sync.Mutex
	cache    *lru.Cache[int, []byte]
	inflight map[int]*pending
	decoders sync.Pool
}

// pending is a segment one reader is decrypting; the others wait for done.
type pending struct {
	done chan struct{}
	data []byte
	err  error
}

func (r *Reader) Size() int64 { return int64(r.root.FileSize) }

// maxIndexedSegments bounds the in-memory segment index.
const maxIndexedSegments = 1 << 20

// NewReader opens an AEA1 symmetric archive over a seekable source, which must allow
// concurrent ReadAt (an *os.File does). cacheBytes bounds the plaintext segments kept
// (at least one, and decryptMemoryBudget where it is 0). Call ReadMetadata and
// Metadata.SymmetricKey to resolve a public restore-image key.
func NewReader(source io.ReaderAt, size int64, key []byte, cacheBytes int) (*Reader, error) {
	mainKey, root, clusterMAC, offset, err := readPrologue(source, size, key)
	if err != nil {
		return nil, err
	}
	checksumBytes, err := validateRoot(root, size)
	if err != nil {
		return nil, err
	}
	if (root.FileSize+uint64(root.SegmentSize)-1)/uint64(root.SegmentSize) > maxIndexedSegments {
		return nil, fmt.Errorf("AEA segment index exceeds limit")
	}
	if cacheBytes <= 0 {
		cacheBytes = decryptMemoryBudget
	}
	r := &Reader{source: source, root: root, inflight: map[int]*pending{}}
	r.decoders.New = func() any { return new(segmentDecoder) }
	r.cache, err = lru.New[int, []byte](max(1, cacheBytes/int(root.SegmentSize)))
	if err != nil {
		return nil, err
	}
	// Header HMACs form a chain, so index every cluster header in order; no
	// segment data is read during indexing.
	_, _, err = walkSegments(context.Background(), source, offset, size, mainKey, clusterMAC, root, checksumBytes, func(job decryptSegment) error {
		r.segments = append(r.segments, job)
		return nil
	})
	if err != nil {
		return nil, err
	}
	return r, nil
}

// segment returns the plaintext of segment index, decrypting it if no one has.
func (r *Reader) segment(index int) ([]byte, error) {
	r.mu.Lock()
	if data, ok := r.cache.Get(index); ok {
		r.mu.Unlock()
		return data, nil
	}
	if p, ok := r.inflight[index]; ok {
		r.mu.Unlock()
		<-p.done
		return p.data, p.err
	}
	p := &pending{done: make(chan struct{})}
	r.inflight[index] = p
	r.mu.Unlock()

	d := r.decoders.Get().(*segmentDecoder)
	decoded, err := d.decrypt(r.source, r.segments[index], r.root.Compression, r.root.Checksum)
	if err == nil {
		p.data = append([]byte(nil), decoded...)
	}
	p.err = err
	r.decoders.Put(d)

	r.mu.Lock()
	if err == nil {
		r.cache.Add(index, p.data)
	}
	delete(r.inflight, index)
	r.mu.Unlock()
	close(p.done)
	return p.data, err
}

func (r *Reader) ReadAt(p []byte, off int64) (int, error) {
	if off < 0 {
		return 0, fmt.Errorf("negative AEA offset")
	}
	n := 0
	for n < len(p) && off < r.Size() {
		index := int(off / int64(r.root.SegmentSize))
		data, err := r.segment(index)
		if err != nil {
			return n, err
		}
		count := copy(p[n:], data[off-r.segments[index].output:])
		n += count
		off += int64(count)
	}
	if n < len(p) {
		return n, io.EOF
	}
	return n, nil
}
