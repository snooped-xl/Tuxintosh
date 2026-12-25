// SPDX-License-Identifier: GPL-3.0-or-later

// Apfelkern: an application from a .xip archive into the Applications folder of a root.
// Apple distributes Xcode in this form.
//
//	NAME.xip        a xar archive with two files, Content and Metadata
//	  Content       a pbzx stream (intel.go reads that one)
//	    cpio        an archive in the portable format ("070707", octal text fields)
//	      NAME.app  the application
//
// The cpio format is the one of POSIX.1-1988 (the "odc" format). The code is new.
package main

import (
	"bufio"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strconv"
	"strings"
)

// isXar tells a xar archive by its first bytes.
func isXar(f io.ReaderAt) bool {
	var magic [4]byte
	_, err := f.ReadAt(magic[:], 0)
	return err == nil && string(magic[:]) == "xar!"
}

// cleanMember returns the path of an archive member as a relative path with no "." and no
// ".." part. ok is false for a path that must not be written.
func cleanMember(name string) (string, bool) {
	var parts []string
	for _, p := range strings.Split(name, "/") {
		switch p {
		case "", ".":
		case "..":
			return "", false
		default:
			if strings.ContainsRune(p, 0) {
				return "", false
			}
			parts = append(parts, p)
		}
	}
	return strings.Join(parts, "/"), true
}

// extractCpio writes the members of a cpio archive under dest, which must exist, and
// returns the count of files and their bytes. keep selects members by their clean path.
// A member whose path goes through a symbolic link of the archive is an error: it would
// be written to another place.
func extractCpio(r io.Reader, dest string, keep func(string) bool, progress func(files, bytes int64)) (files, size int64, err error) {
	br := bufio.NewReaderSize(r, 1<<20)
	type fileID struct{ dev, ino uint64 }
	first := map[fileID]string{} // the first name of a file with more than one link
	links := map[string]bool{}   // the symbolic links that this archive made
	type dirMode struct {
		path string
		mode os.FileMode
	}
	var dirs []dirMode
	var head [76]byte
	for {
		if _, err := io.ReadFull(br, head[:]); err != nil {
			return files, size, fmt.Errorf("cpio header: %w", err)
		}
		if string(head[:6]) != "070707" {
			return files, size, errors.New("cpio: not a header of the portable format")
		}
		field := func(from, to int) uint64 {
			v, perr := strconv.ParseUint(string(head[from:to]), 8, 64)
			if perr != nil && err == nil {
				err = fmt.Errorf("cpio: bad header field %q", head[from:to])
			}
			return v
		}
		dev, ino, mode, nlink := field(6, 12), field(12, 18), field(18, 24), field(36, 42)
		nameLen, fileLen := field(59, 65), int64(field(65, 76))
		if err != nil {
			return files, size, err
		}
		if nameLen == 0 || nameLen > 4096 {
			return files, size, errors.New("cpio: bad name length")
		}
		nameBytes := make([]byte, nameLen)
		if _, err := io.ReadFull(br, nameBytes); err != nil {
			return files, size, fmt.Errorf("cpio name: %w", err)
		}
		raw := strings.TrimRight(string(nameBytes), "\x00")
		if raw == "TRAILER!!!" {
			break
		}
		name, ok := cleanMember(raw)
		if !ok {
			return files, size, fmt.Errorf("cpio: the member %q must not be written", raw)
		}
		if name == "" || (keep != nil && !keep(name)) {
			if _, err := io.CopyN(io.Discard, br, fileLen); err != nil {
				return files, size, err
			}
			continue
		}
		for dir := filepath.Dir(name); dir != "."; dir = filepath.Dir(dir) {
			if links[dir] {
				return files, size, fmt.Errorf("cpio: %s is behind a symbolic link of the archive", name)
			}
		}
		path := filepath.Join(dest, filepath.FromSlash(name))
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			return files, size, err
		}
		perm := os.FileMode(mode & 0o777)
		switch mode & 0o170000 {
		case 0o040000:
			if err := os.Mkdir(path, 0o755); err != nil && !os.IsExist(err) {
				return files, size, err
			}
			dirs = append(dirs, dirMode{path, perm | 0o700})
		case 0o120000:
			if fileLen > 4096 {
				return files, size, fmt.Errorf("cpio: %s is a symbolic link of %d bytes", name, fileLen)
			}
			target := make([]byte, fileLen)
			if _, err := io.ReadFull(br, target); err != nil {
				return files, size, err
			}
			if err := os.Symlink(string(target), path); err != nil {
				return files, size, err
			}
			links[name] = true
			files++
			continue
		case 0o100000:
			id := fileID{dev, ino}
			if before, seen := first[id]; seen && nlink > 1 {
				if err := os.Link(before, path); err != nil {
					return files, size, err
				}
				break // each link has the data again: it is read below and dropped
			}
			out, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL, perm|0o600)
			if err != nil {
				return files, size, err
			}
			_, err = io.CopyN(out, br, fileLen)
			if cerr := out.Close(); err == nil {
				err = cerr
			}
			if err != nil {
				return files, size, fmt.Errorf("cpio: %s: %w", name, err)
			}
			if err := os.Chmod(path, perm|0o600); err != nil {
				return files, size, err
			}
			if nlink > 1 {
				first[id] = path
			}
			files++
			size += fileLen
			if progress != nil && files%512 == 0 {
				progress(files, size)
			}
			continue
		}
		// A folder, a link to a file that is there, or a kind that an application does not
		// have (a device, a pipe): the data is not used.
		if _, err := io.CopyN(io.Discard, br, fileLen); err != nil {
			return files, size, err
		}
	}
	// The modes of the folders last: a folder with no write permission takes its files first.
	for i := len(dirs) - 1; i >= 0; i-- {
		if err := os.Chmod(dirs[i].path, dirs[i].mode); err != nil {
			return files, size, err
		}
	}
	if progress != nil {
		progress(files, size)
	}
	return files, size, nil
}

// installXip puts each application at the top of a .xip archive into dir, in the place of
// one with the same name. It unpacks into a second folder first, so that a failed unpack
// leaves an old application as it was. Returns the names and, for the whole archive, the
// count of files and their bytes. With list, it only names the applications. It writes
// "percent N" lines while it unpacks.
func installXip(source io.ReaderAt, dir string, list bool) (apps []string, files, size int64, err error) {
	content, err := xarMember(source, "Content")
	if err != nil {
		return nil, 0, 0, err
	}
	// The work that is done is the part of the archive that is read.
	var packed io.Reader = content
	if !list {
		packed = countReader{content, newPercentOut(content.Size()).add}
	}
	stream, err := newPbzxReader(bufio.NewReaderSize(packed, 4<<20))
	if err != nil {
		return nil, 0, 0, err
	}
	top := func(name string) string { return strings.SplitN(name, "/", 2)[0] }
	isApp := func(name string) bool { return strings.HasSuffix(top(name), ".app") }
	if list {
		// The folder of an application is the first member of it, so the walk can end at the
		// first member of another kind after one. It reads the names only.
		seen := map[string]bool{}
		scratch, err := os.MkdirTemp("", "fwprep-xip")
		if err != nil {
			return nil, 0, 0, err
		}
		defer os.RemoveAll(scratch)
		_, _, err = extractCpio(stream, scratch, func(name string) bool {
			if isApp(name) && !seen[top(name)] {
				seen[top(name)] = true
				apps = append(apps, top(name))
			}
			return false
		}, nil)
		return apps, 0, 0, err
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, 0, 0, err
	}
	stage := filepath.Join(dir, ".apfelkern-xip-new")
	if err := removeTree(stage); err != nil {
		return nil, 0, 0, err
	}
	if err := os.Mkdir(stage, 0o755); err != nil {
		return nil, 0, 0, err
	}
	defer removeTree(stage)
	files, size, err = extractCpio(stream, stage, isApp, nil)
	if err != nil {
		return nil, files, size, err
	}
	entries, err := os.ReadDir(stage)
	if err != nil {
		return nil, files, size, err
	}
	for _, e := range entries {
		final, old := filepath.Join(dir, e.Name()), filepath.Join(dir, "."+e.Name()+".apfelkern-old")
		if err := removeTree(old); err != nil {
			return apps, files, size, err
		}
		if _, err := os.Lstat(final); err == nil {
			if err := os.Rename(final, old); err != nil {
				return apps, files, size, err
			}
		}
		if err := os.Rename(filepath.Join(stage, e.Name()), final); err != nil {
			os.Rename(old, final)
			return apps, files, size, err
		}
		if err := removeTree(old); err != nil {
			return apps, files, size, err
		}
		apps = append(apps, e.Name())
	}
	if len(apps) == 0 {
		return nil, files, size, errors.New("no application at the top of the archive")
	}
	return apps, files, size, nil
}
