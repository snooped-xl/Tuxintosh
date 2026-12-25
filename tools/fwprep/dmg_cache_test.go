// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"bytes"
	"compress/zlib"
	"encoding/binary"
	"math"
	"sync"
	"testing"
)

func TestDMGChunkValidation(t *testing.T) {
	for _, tc := range []struct {
		name                   string
		kind                   uint32
		first, sectors, off, n uint64
		valid                  bool
	}{
		{"raw", dmgRaw, 0, 1, 512, 512, true},
		{"short raw", dmgRaw, 0, 1, 0, 511, false},
		{"packed", dmgZlib, 0, 4, 512, 40, true},
		{"past input", dmgZlib, 0, 4, 512, 513, false},
		{"wrapped offset", dmgZlib, 0, 4, math.MaxUint64, 5, false},
		{"wrapped size", dmgZlib, 0, 4, 0, math.MaxUint64, false},
		{"wrapped sectors", dmgZlib, math.MaxInt64 / 512, 1, 0, 1, false},
		{"too large", dmgZlib, 0, maxDMGChunk/512 + 1, 0, 1, false},
		{"unsupported", 3, 0, 1, 0, 1, false},
		{"sparse", dmgZero, 0, 128, 0, 0, true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			var rec [40]byte
			binary.BigEndian.PutUint32(rec[:], tc.kind)
			for i, v := range []uint64{tc.first, tc.sectors, tc.off, tc.n} {
				binary.BigEndian.PutUint64(rec[(i+1)*8:], v)
			}
			_, err := parseDMGChunk(rec[:], 128, 1152)
			if (err == nil) != tc.valid {
				t.Fatalf("valid=%t, error %v", tc.valid, err)
			}
		})
	}
}

// Multiple partitions compete for room for just two small chunks. Check
// actual data on every read, including reads spanning an eviction.
func TestDMGConcurrentBudget(t *testing.T) {
	const block = 4096
	pool := newDMGChunkPool(2*block+256, 2)
	var parts [2]*dmgPartition
	var want [2][]byte
	for i := range parts {
		p := &dmgPartition{pool: pool, cache: make(map[int]*dmgUnpacked)}
		var img bytes.Buffer
		for j := range 6 {
			plain := bytes.Repeat([]byte{byte(i*10 + j)}, block)
			want[i] = append(want[i], plain...)
			off := img.Len()
			w := zlib.NewWriter(&img)
			if _, err := w.Write(plain); err != nil {
				t.Fatal(err)
			}
			if err := w.Close(); err != nil {
				t.Fatal(err)
			}
			p.chunks = append(p.chunks, dmgChunk{dmgZlib, int64(j * block), block, int64(off), int64(img.Len() - off)})
		}
		p.img = bytes.NewReader(img.Bytes())
		parts[i] = p
	}
	var wg sync.WaitGroup
	for worker := range 8 {
		wg.Go(func() {
			for j := range 16 {
				i := (worker + j) % 2
				off := ((worker+3*j)%5+1)*block - 33
				var out [96]byte
				if n, err := parts[i].ReadAt(out[:], int64(off)); err != nil || n != len(out) || !bytes.Equal(out[:], want[i][off:off+len(out)]) {
					t.Errorf("partition %d offset %d read %d, %v", i, off, n, err)
					return
				}
				pool.mu.Lock()
				used, active, count := pool.used, pool.active, len(pool.order)
				pool.mu.Unlock()
				if used < 0 || used > pool.limit || active < 0 || active > pool.ahead+1 || count > 2 {
					t.Errorf("invalid pool usage %d bytes in %d chunks, %d active", used, count, active)
					return
				}
			}
		})
	}
	wg.Wait()
	pool.mu.Lock()
	defer pool.mu.Unlock()
	for pool.active != 0 {
		pool.changed.Wait()
	}
	if pool.used != int64(len(pool.order))*block {
		t.Errorf("packed bytes still charged, %d bytes in %d chunks", pool.used, len(pool.order))
	}
	for _, u := range pool.order {
		if u.readers != 0 {
			t.Errorf("chunk still pinned")
		}
	}
}

func TestDMGChunkOverBudget(t *testing.T) {
	p := &dmgPartition{pool: newDMGChunkPool(512, 0), chunks: []dmgChunk{{dmgZlib, 0, 512, 0, 1}}}
	if _, err := p.ReadAt(make([]byte, 1), 0); err == nil {
		t.Fatal("accepted a chunk over budget")
	}
	if p.pool.used != 0 || p.pool.active != 0 {
		t.Fatal("unexpected allocation")
	}
}
