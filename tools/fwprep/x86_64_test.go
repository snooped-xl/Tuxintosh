// SPDX-License-Identifier: GPL-3.0-or-later

package main

import "testing"

// A mapping of two pages with slide info v2: page 0 has one chain of three pointers (one of
// them null), page 1 has two chains through the extras table.
func TestApplySlideV2(t *testing.T) {
	const page = 0x1000
	const deltaMask = uint64(0x00FFFF0000000000)
	const valueAdd = uint64(0x7FF800000000)
	shift := uint(40 - 2)
	b := make([]byte, 2*page+0x100)
	put := func(off int, target uint64, deltaBytes uint64) {
		le.PutUint64(b[off:], target|(deltaBytes<<shift))
	}
	put(0x10, 0x1000, 0x20) // next at 0x30
	put(0x30, 0, 0x8)       // a null pointer keeps null; next at 0x38
	put(0x38, 0x2468, 0)
	put(page+0x100, 0x40, 0)
	put(page+0x200, 0x48, 0xC) // next at 0x20c: pointers are 4-byte aligned
	put(page+0x20c, 0x50, 0)

	s := b[2*page:]
	le.PutUint32(s[0:], 2)
	le.PutUint32(s[4:], page)
	le.PutUint32(s[8:], 40)  // page_starts_offset
	le.PutUint32(s[12:], 2)  // page_starts_count
	le.PutUint32(s[16:], 44) // page_extras_offset
	le.PutUint32(s[20:], 2)  // page_extras_count
	le.PutUint64(s[24:], deltaMask)
	le.PutUint64(s[32:], valueAdd)
	le.PutUint16(s[40:], 0x10/4)
	le.PutUint16(s[42:], slide2Extra|0)
	le.PutUint16(s[44:], 0x100/4)
	le.PutUint16(s[46:], slide2End|0x200/4)

	m := mapping{addr: valueAdd, size: 2 * page, foff: 0, sfoff: 2 * page, sfsize: 0x100}
	n, err := applySlideV2(b, m)
	if err != nil {
		t.Fatal(err)
	}
	if n != 6 {
		t.Errorf("fixed %d pointers, want 6", n)
	}
	for off, want := range map[int]uint64{
		0x10: valueAdd + 0x1000, 0x30: 0, 0x38: valueAdd + 0x2468,
		page + 0x100: valueAdd + 0x40, page + 0x200: valueAdd + 0x48, page + 0x20c: valueAdd + 0x50,
	} {
		if got := le.Uint64(b[off:]); got != want {
			t.Errorf("pointer at %#x is %#x, want %#x", off, got, want)
		}
	}
}

func TestApplySlideV2OutOfRange(t *testing.T) {
	b := make([]byte, 0x1100)
	s := b[0x1000:]
	le.PutUint32(s[0:], 2)
	le.PutUint32(s[4:], 0x1000)
	le.PutUint32(s[8:], 40)
	le.PutUint32(s[12:], 9) // more pages than the mapping has
	le.PutUint64(s[24:], 0x00FFFF0000000000)
	if _, err := applySlideV2(b, mapping{size: 0x1000, sfoff: 0x1000, sfsize: 0x100}); err == nil {
		t.Error("a page table beyond the mapping was accepted")
	}
}
