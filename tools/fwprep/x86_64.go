// SPDX-License-Identifier: GPL-3.0-or-later

package main

// Apfelkern: the x86_64 shared cache. The universal Mac firmware carries, beside the arm64e
// cache iDroid prepares (cache.go), the cache of the x86_64 slices: the one Rosetta's
// processes map on an Apple Silicon Mac. ikernel on an x86_64 host maps it at its unslid
// base and runs it as it is, so the preparation is the rebase alone:
//
//   - slide info v2 applied with slide 0: every pointer in a chain loses its delta bits
//     and, where it is not null, gets value_add (the format is dyld's
//     dyld_cache_slide_info2, dyld_cache_format.h);
//   - no code is rewritten: x86_64 has no pointer authentication, and the guest's thread
//     pointer is the gs base, which Linux leaves to the program.
//
// As in cache.go the rebase is not idempotent: a file is prepared once, from the firmware's.

import (
	"fmt"
	"math/bits"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
)

const x86CachePrefix = "dyld_shared_cache_x86_64"

// The main file and its subcaches, of the x86_64 cache and (where a firmware has one) the
// x86_64h cache: not the symbols, the atlas or the maps.
var x86CacheFileName = regexp.MustCompile(`^dyld_shared_cache_x86_64h?(\.[0-9]+(\.dyld[a-z]+)?)?$`)

// Code patches for the x86_64 cache, by unslid address, as cache.go's codePatches are for
// arm64e (there in words, here in bytes). None yet.
type x86CodePatch struct {
	addr   uint64
	expect []byte
	bytes  []byte
}

var x86CodePatches = []x86CodePatch{}

const (
	slide2NoRebase = 0x4000
	slide2Extra    = 0x8000
	slide2End      = 0x8000
)

func applySlideV2(b []byte, m mapping) (int, error) {
	s := b[m.sfoff : m.sfoff+m.sfsize]
	if len(s) < 40 {
		return 0, fmt.Errorf("short slide info (mapping at %#x)", m.addr)
	}
	pageSize := uint64(le.Uint32(s[4:]))
	startsOff, startsCount := uint64(le.Uint32(s[8:])), uint64(le.Uint32(s[12:]))
	extrasOff, extrasCount := uint64(le.Uint32(s[16:])), uint64(le.Uint32(s[20:]))
	deltaMask, valueAdd := le.Uint64(s[24:]), le.Uint64(s[32:])
	if deltaMask == 0 || pageSize == 0 || startsOff+startsCount*2 > uint64(len(s)) ||
		extrasOff+extrasCount*2 > uint64(len(s)) || startsCount*pageSize > m.size {
		return 0, fmt.Errorf("slide info v2 out of range (mapping at %#x)", m.addr)
	}
	deltaShift := uint(bits.TrailingZeros64(deltaMask)) - 2
	fixed := 0
	chain := func(page, start uint64) error {
		off := start
		for {
			if off+8 > pageSize {
				return fmt.Errorf("rebase chain leaves its page (mapping at %#x, page %d)", m.addr, page)
			}
			loc := m.foff + page*pageSize + off
			raw := le.Uint64(b[loc:])
			delta := (raw & deltaMask) >> deltaShift
			value := raw &^ deltaMask
			if value != 0 {
				value += valueAdd
			}
			le.PutUint64(b[loc:], value)
			fixed++
			if delta == 0 {
				return nil
			}
			off += delta
		}
	}
	for page := uint64(0); page < startsCount; page++ {
		e := le.Uint16(s[startsOff+page*2:])
		if e == slide2NoRebase {
			continue
		}
		if e&slide2Extra == 0 {
			if err := chain(page, uint64(e)*4); err != nil {
				return fixed, err
			}
			continue
		}
		for i := uint64(e & 0x3FFF); ; i++ {
			if i >= extrasCount {
				return fixed, fmt.Errorf("slide info v2 extras out of range (mapping at %#x)", m.addr)
			}
			x := le.Uint16(s[extrasOff+i*2:])
			if err := chain(page, uint64(x&0x3FFF)*4); err != nil {
				return fixed, err
			}
			if x&slide2End != 0 {
				break
			}
		}
	}
	return fixed, nil
}

// The marker beside a prepared cache: a second preparation would add value_add twice.
const x86PreparedFile = "apfelkern-prepared"

func x86CacheFiles(dir string, remove bool) ([]string, error) {
	all, err := filepath.Glob(filepath.Join(dir, x86CachePrefix+"*"))
	if err != nil {
		return nil, err
	}
	sort.Strings(all)
	var files []string
	for _, p := range all {
		if x86CacheFileName.MatchString(filepath.Base(p)) {
			files = append(files, p)
		} else if remove {
			switch filepath.Ext(p) {
			case ".atlas", ".symbols", ".map":
				if err := os.Remove(p); err != nil {
					return nil, err
				}
			}
		}
	}
	return files, nil
}

// prepareX86Cache prepares the x86_64 cache files in dir in place.
func prepareX86Cache(dir string, progress func(done, total int)) error {
	if _, err := os.Stat(filepath.Join(dir, x86PreparedFile)); err == nil {
		return fmt.Errorf("%s is prepared already: start from the firmware's files", dir)
	}
	files, err := x86CacheFiles(dir, true)
	if err != nil {
		return err
	}
	if len(files) == 0 {
		return fmt.Errorf("no %s* in %s", x86CachePrefix, dir)
	}
	total := 0
	for i, p := range files {
		err := mapFile(p, func(b []byte) error {
			if !strings.HasPrefix(string(b[:7]), "dyld_v1") {
				return nil
			}
			slide, err := slideMappings(b)
			if err != nil {
				return err
			}
			for _, m := range slide {
				if m.sfsize == 0 {
					continue
				}
				var n int
				switch v := le.Uint32(b[m.sfoff:]); v {
				case 2:
					n, err = applySlideV2(b, m)
				case 5:
					n, err = applySlideV5(b, m)
				default:
					err = fmt.Errorf("slide info v%d not handled (mapping at %#x)", v, m.addr)
				}
				if err != nil {
					return err
				}
				total += n
			}
			return nil
		})
		if err != nil {
			return fmt.Errorf("%s: %w", filepath.Base(p), err)
		}
		if progress != nil {
			progress(i+1, len(files))
		}
	}
	return os.WriteFile(filepath.Join(dir, x86PreparedFile), []byte(fmt.Sprintf("rebased %d pointers at slide 0\n", total)), 0o644)
}

// cloneX86Cache copies the firmware's x86_64 cache files from src into dir.
func cloneX86Cache(src, dir string) error {
	files, err := x86CacheFiles(src, false)
	if err != nil {
		return err
	}
	if len(files) == 0 {
		return fmt.Errorf("no %s* in %s", x86CachePrefix, src)
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	os.Remove(filepath.Join(dir, x86PreparedFile))
	for _, p := range files {
		to := filepath.Join(dir, filepath.Base(p))
		os.Remove(to)
		if err := copyFile(p, to); err != nil {
			return err
		}
	}
	return nil
}

// cacheInfoCmd prints what a host needs to know of a cache to map it: `fwprep cacheinfo
// FILE` (the main file or a subcache). Offsets are dyld_cache_header's.
func cacheInfoCmd(args []string) error {
	if len(args) != 1 {
		usage()
	}
	b, err := os.ReadFile(args[0])
	if err != nil {
		return err
	}
	if len(b) < 0x200 || !strings.HasPrefix(string(b[:7]), "dyld_v1") {
		return fmt.Errorf("%s is not a shared cache", args[0])
	}
	fmt.Printf("magic          %q\n", strings.TrimRight(string(b[:16]), "\x00"))
	fmt.Printf("uuid           %x\n", b[0x58:0x68])
	fmt.Printf("platform       %d\n", le.Uint32(b[0xD8:]))
	fmt.Printf("shared region  %#x, size %#x\n", le.Uint64(b[0xE0:]), le.Uint64(b[0xE8:]))
	fmt.Printf("max slide      %#x\n", le.Uint64(b[0xF0:]))
	fmt.Printf("subcaches      %d\n", le.Uint32(b[0x18C:]))
	slide, err := slideMappings(b)
	if err != nil {
		return err
	}
	for _, m := range slide {
		v := "none"
		if m.sfsize != 0 {
			v = fmt.Sprintf("v%d", le.Uint32(b[m.sfoff:]))
		}
		prot := []byte("---")
		for i, c := range "rwx" {
			if m.initp&(1<<i) != 0 {
				prot[i] = byte(c)
			}
		}
		fmt.Printf("mapping        %#x size %#x file %#x %s slide info %s\n", m.addr, m.size, m.foff, prot, v)
	}
	return nil
}

// The image of each firmware that holds its x86_64 libraries and shared cache: the one the
// build manifest names Cryptex1,RosettaOS. A plain disk image, deflated in the IPSW.
var rosettaImages = map[string]string{
	macDevice: "141-12278-177.dmg",
}

// skipArm64Cache is true for the files of the arm64e shared cache in the OS cryptex.
func skipArm64Cache(rel string) bool {
	return strings.HasPrefix(rel, "System/Library/dyld/dyld_shared_cache_arm64e")
}

// skipAOTCache is true for the files of the Rosetta cryptex that hold arm64 translations
// of the x86_64 cache, which only Rosetta reads.
func skipAOTCache(rel string) bool {
	return strings.HasPrefix(rel, "System/Library/dyld/aot_shared_cache")
}

// installRosettaCryptex unpacks the Rosetta cryptex of the device's firmware over the OS
// cryptex in cryptexRoot, so that the x86_64 cache is where ikernel looks for a cache and
// an x86_64 library replaces the arm64e one of the same path. Where macOS itself mounts
// this cryptex is not known yet (PLAN.md, phase 1).
func installRosettaCryptex(device string, img func(string) string, cryptexRoot string) error {
	name, ok := rosettaImages[device]
	if !ok {
		return fmt.Errorf("no Rosetta image known for %s", device)
	}
	im, err := openImage(img(name))
	if err != nil {
		return err
	}
	defer im.Close()
	return extract(im, "", cryptexRoot, skipAOTCache, progressBytes)
}
