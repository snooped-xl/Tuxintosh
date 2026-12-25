// SPDX-License-Identifier: GPL-3.0-or-later

// Apfelkern: the simulator runtime of Xcode. Xcode downloads it as an asset: an encrypted
// Apple Archive (.aar) that holds a disk image with the runtime. The catalog of the asset
// (com_apple_MobileAsset_iOSSimulatorRuntime.xml) names the address and the key.
package main

import (
	"bufio"
	"encoding/base64"
	"flag"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"sync"

	"idroid/tools/fwprep/aea"
)

// openRuntimeArchive opens the Apple Archive inside an asset file. key is the value of
// ArchiveDecryptionKey in the catalog (base64).
func openRuntimeArchive(path, key string) (io.Reader, func() error, error) {
	raw, err := base64.StdEncoding.DecodeString(key)
	if err != nil {
		return nil, nil, fmt.Errorf("the key is not base64: %w", err)
	}
	f, err := os.Open(path)
	if err != nil {
		return nil, nil, err
	}
	info, err := f.Stat()
	if err != nil {
		f.Close()
		return nil, nil, err
	}
	r, err := aea.NewReader(f, info.Size(), raw, 256<<20)
	if err != nil {
		f.Close()
		return nil, nil, fmt.Errorf("%s: %w", path, err)
	}
	return io.NewSectionReader(r, 0, r.Size()), f.Close, nil
}

// runtimeFiles returns the inner Apple Archive of the asset: the files. The outer archive
// has an index, then the member "main" with the files as one pbzx stream, then two small
// members.
func runtimeFiles(r io.Reader) (io.Reader, error) {
	br := bufio.NewReaderSize(r, 4<<20)
	for {
		e, err := readAAEntry(br)
		if err != nil {
			return nil, fmt.Errorf("the asset has no member with files: %w", err)
		}
		for _, b := range e.blobs {
			magic, err := br.Peek(4)
			if err == nil && b.key == "DAT" && b.size > 1<<20 && string(magic) == "pbzx" {
				return newPbzxReader(io.LimitReader(br, b.size))
			}
			if _, err := io.CopyN(io.Discard, br, b.size); err != nil {
				return nil, err
			}
		}
	}
}

// The folder of a root that holds the simulator runtimes. CoreSimulator reads each bundle
// with the suffix .simruntime in it.
const simRuntimesDir = "Library/Developer/CoreSimulator/Profiles/Runtimes"

// The disk image inside the asset.
const simRuntimeImage = "AssetData/Restore/iOSSimulatorRuntime_Cryptex.dmg"

// installSimRuntimes copies each runtime of the disk image into the root. A real Mac mounts
// the image. The guest has no disk images, so the files go into the folder that
// CoreSimulator also reads.
func installSimRuntimes(dmg, root string) error {
	img, done, err := openRuntimeVolume(dmg)
	if err != nil {
		return err
	}
	defer done()
	runtimes, err := findRuntimes(img, "", 6)
	if err != nil {
		return err
	}
	if len(runtimes) == 0 {
		return fmt.Errorf("%s has no .simruntime bundle", dmg)
	}
	dir := filepath.Join(root, simRuntimesDir)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	for _, from := range runtimes {
		name := filepath.Base(from)
		fmt.Printf("runtime %s\n", name)
		final := filepath.Join(dir, name)
		fresh := filepath.Join(dir, "."+name+".apfelkern-new")
		if err := removeTree(fresh); err != nil {
			return err
		}
		var mu sync.Mutex
		err := extract(img, from, fresh, nil, func(f, b int64) {
			mu.Lock()
			progressBytes(f, b)
			mu.Unlock()
		})
		if err != nil {
			removeTree(fresh)
			return fmt.Errorf("%s: %w", name, err)
		}
		if err := removeTree(final); err != nil {
			return err
		}
		if err := os.Rename(fresh, final); err != nil {
			return err
		}
	}
	return nil
}

func simruntimeCmd(args []string) error {
	fl := flag.NewFlagSet("simruntime", flag.ExitOnError)
	list := fl.Bool("ls", false, "list the files of the asset, or the runtimes of a disk image")
	unpack := fl.String("unpack", "", "unpack the files of the asset into this directory")
	root := fl.String("root", "", "put the runtimes into this root")
	key := fl.String("key", "", "the ArchiveDecryptionKey of the asset, from its catalog")
	fl.Parse(args)
	if fl.NArg() != 1 {
		usage()
	}
	in := fl.Arg(0)
	if strings.HasSuffix(in, ".dmg") {
		switch {
		case *list:
			img, done, err := openRuntimeVolume(in)
			if err != nil {
				return err
			}
			defer done()
			runtimes, err := findRuntimes(img, "", 6)
			for _, r := range runtimes {
				fmt.Println(r)
			}
			return err
		case *root != "":
			return installSimRuntimes(in, *root)
		}
		usage()
	}
	if *key == "" {
		usage()
	}
	outer, done, err := openRuntimeArchive(in, *key)
	if err != nil {
		return err
	}
	defer done()
	r, err := runtimeFiles(outer)
	if err != nil {
		return err
	}
	switch {
	case *list:
		br := bufio.NewReaderSize(r, 4<<20)
		for {
			e, err := readAAEntry(br)
			if err == io.EOF {
				return nil
			}
			if err != nil {
				return err
			}
			var size int64
			for _, b := range e.blobs {
				if _, err := io.CopyN(io.Discard, br, b.size); err != nil {
					return fmt.Errorf("%s: %w", e.path, err)
				}
				if b.key == "DAT" {
					size = b.size
				}
			}
			fmt.Printf("%c %12d %s\n", e.kind, size, e.path)
		}
	case *unpack != "" || *root != "":
		// With -root, the disk image goes beside the asset and stays there for a second run.
		dir := *unpack
		if dir == "" {
			dir = in + ".unpacked"
		}
		dmg := filepath.Join(dir, simRuntimeImage)
		if _, err := os.Stat(dmg); err != nil || *root == "" {
			step("unpack")
			files, total, err := extractAA(r, dir, nil, progressBytes)
			if err != nil {
				return err
			}
			fmt.Printf("unpacked %d files, %d bytes\n", files, total)
		}
		if *root == "" {
			return nil
		}
		step("runtime")
		return installSimRuntimes(dmg, *root)
	}
	usage()
	return nil
}

// openRuntimeVolume opens the APFS volume of the disk image of a runtime.
func openRuntimeVolume(path string) (*image, func() error, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, nil, err
	}
	info, err := f.Stat()
	if err != nil {
		f.Close()
		return nil, nil, err
	}
	parts, err := openDMG(f, info.Size())
	if err != nil {
		f.Close()
		return nil, nil, err
	}
	for _, p := range parts {
		var probe [64]byte
		if n, _ := p.ReadAt(probe[:], 0); n == len(probe) && string(probe[32:36]) == "NXSB" {
			return &image{path: path, source: p, size: p.size}, f.Close, nil
		}
	}
	f.Close()
	return nil, nil, fmt.Errorf("%s has no APFS volume", path)
}

// findRuntimes returns the paths of the folders with the suffix .simruntime in the volume,
// down to `depth` folders below `dir`.
func findRuntimes(img *image, dir string, depth int) ([]string, error) {
	r, err := img.reader()
	if err != nil {
		return nil, err
	}
	var found []string
	var walk func(dir string, depth int) error
	walk = func(dir string, depth int) error {
		top, err := r.Lookup(dir)
		if err != nil {
			return err
		}
		entries, err := r.ReadDirID(top.ID)
		if err != nil {
			return err
		}
		for _, e := range entries {
			child := dir + "/" + e.Name
			if strings.HasSuffix(e.Name, ".simruntime") {
				found = append(found, child)
			} else if depth > 0 && e.Type == 4 /* a folder */ {
				if err := walk(child, depth-1); err != nil {
					return err
				}
			}
		}
		return nil
	}
	return found, walk(dir, depth)
}
