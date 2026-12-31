// SPDX-License-Identifier: GPL-3.0-or-later

// Tuxintosh: update our two disk image helpers in a stopped Intel system.
// Apple's hdiutil, the viewer bundle metadata and LaunchServices are untouched.
package main

import (
	"bytes"
	"crypto/rand"
	"debug/macho"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"syscall"

	"golang.org/x/sys/unix"
)

const (
	legacyOpener = "Applications/Apfelkern Disk Image Opener.app/Contents/MacOS/ApfelkernDiskImageOpener"
	volumeOpener = "Applications/Tuxintosh Disk Image Opener.app/Contents/MacOS/TuxintoshDiskImageOpener"
	volumeCLI    = "usr/libexec/apfelkern-disk"
)

func hostVolumesCmd(args []string) error {
	f := flag.NewFlagSet("host-volumes", flag.ContinueOnError)
	root := f.String("root", "", "stopped Intel system")
	cli := f.String("cli", "", "built apfelkern-disk")
	opener := f.String("opener", "", "built TuxintoshDiskImageOpener executable")
	backup := f.String("backup", "", "new backup directory outside the guest root")
	if err := f.Parse(args); err != nil {
		return err
	}
	if *root == "" || *cli == "" || *opener == "" || *backup == "" || f.NArg() != 0 {
		return fmt.Errorf("use host-volumes -root DIR -cli PATH -opener PATH -backup NEWDIR")
	}
	return installHostVolumes(*root, *cli, *opener, *backup, unix.Renameat2)
}

type volumeFile struct {
	data  []byte
	info  os.FileInfo
	attrs map[string][]byte
}

// Require both the Intel executable and the expected role. The older viewer
// identifies itself through the same Objective-C class and bundle identifier,
// but predates the VIEW operation.
func validateVolumeFile(data []byte, cli, installed bool) error {
	exe, err := macho.NewFile(bytes.NewReader(data))
	if err != nil || exe.Cpu != macho.CpuAmd64 || exe.Type != macho.TypeExec || exe.Symtab == nil {
		return errors.New("expected an x86_64 Mach-O executable")
	}
	for _, load := range exe.Loads {
		if seg, ok := load.(*macho.Segment); ok && (seg.Offset > uint64(len(data)) || seg.Filesz > uint64(len(data))-seg.Offset) {
			return errors.New("incomplete Mach-O segment")
		}
	}
	symbols := make(map[string]bool)
	for _, sym := range exe.Symtab.Syms {
		if sym.Sect != 0 {
			symbols[sym.Name] = true
		}
	}
	// Without a macOS SDK the viewer registers its class at run time, so only
	// the method implementation has a symbol (guest/disk-opener/nosdk).
	viewer := symbols["_OBJC_CLASS_$_Opener"] || symbols["_opener_open_files"]
	if !symbols["_main"] || viewer == cli {
		return errors.New("unexpected disk image helper role")
	}
	markers := []string{"/Library/Application Support/Apfelkern/DiskImages", ".request", ".reply"}
	if cli {
		markers = append(markers, "APF-ATTACH\n", "APF-DETACH\n", "APF-INFO", "system-entities", "-mountpoint")
	} else {
		markers = append(markers, "org.apfelkern.diskimageopener", "application:openFiles:", "--register", "--restore")
		if !installed {
			markers = append(markers, "VIEW\n", "/Volumes/", "/dev/disk", "_statfs")
		}
	}
	for _, marker := range markers {
		if !bytes.Contains(data, []byte(marker)) {
			return errors.New("unrecognized Tuxintosh disk image helper")
		}
	}
	return nil
}

func readVolumeFile(dir int, path string, cli, installed bool) (*volumeFile, error) {
	f, err := openMetal(dir, path, unix.O_NONBLOCK|unix.O_NOCTTY)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return nil, err
	}
	const limit = 4 << 20
	if !info.Mode().IsRegular() || info.Sys().(*syscall.Stat_t).Nlink != 1 ||
		info.Size() > limit || info.Mode()&(os.ModeSetuid|os.ModeSetgid|os.ModeSticky) != 0 ||
		(installed && info.Mode().Perm()&0100 == 0) {
		return nil, fmt.Errorf("%s: expected a single regular helper file", path)
	}
	data, err := io.ReadAll(io.LimitReader(f, limit+1))
	if err != nil {
		return nil, err
	}
	if int64(len(data)) != info.Size() {
		return nil, fmt.Errorf("%s changed during read", path)
	}
	if err := validateVolumeFile(data, cli, installed); err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	file := &volumeFile{data, info, make(map[string][]byte)}
	if installed {
		// These are the explicit guest uid/gid, permissions and BSD flags in
		// kernel/darwin.cpp. Missing entries use the kernel's normal defaults.
		for key, size := range map[string]int{"user.idroid.owner": 8, "user.idroid.mode": 2, "user.idroid.flags": 4} {
			b := make([]byte, size)
			n, err := unix.Fgetxattr(int(f.Fd()), key, b)
			if errors.Is(err, unix.ENODATA) || errors.Is(err, unix.ENOTSUP) {
				continue
			}
			if err != nil {
				return nil, err
			}
			if n != size {
				return nil, fmt.Errorf("%s: invalid %s", path, key)
			}
			file.attrs[key] = b
		}
	}
	return file, nil
}

// Create only new files in pinned directories. Finish writing, permissions,
// guest attributes and fsync before a new executable becomes visible.
func writeVolumeFile(dir int, name string, data []byte, previous *volumeFile) (result error) {
	fd, err := unix.Openat(dir, name, unix.O_WRONLY|unix.O_CREAT|unix.O_EXCL|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0600)
	if err != nil {
		return err
	}
	f := os.NewFile(uintptr(fd), name)
	defer func() {
		result = errors.Join(result, f.Close())
		if result != nil {
			_ = unix.Unlinkat(dir, name, 0)
		}
	}()
	if _, err = f.Write(data); err != nil {
		return err
	}
	mode := os.FileMode(0755)
	if previous != nil {
		mode = previous.info.Mode().Perm()
		st := previous.info.Sys().(*syscall.Stat_t)
		var current unix.Stat_t
		if err := unix.Fstat(fd, &current); err != nil {
			return err
		}
		if current.Uid != st.Uid || current.Gid != st.Gid {
			if err := f.Chown(int(st.Uid), int(st.Gid)); err != nil {
				return err
			}
		}
		for key, b := range previous.attrs {
			if err := unix.Fsetxattr(fd, key, b, 0); err != nil {
				return err
			}
		}
	}
	if err := f.Chmod(mode); err != nil {
		return err
	}
	return f.Sync()
}

type volumeUpdate struct {
	dir         *os.File
	name, stage string
	old, next   *volumeFile
	switched    bool
}

type volumeRename func(int, string, int, string, uint) error

func installHostVolumes(root, cli, opener, backup string, rename volumeRename) (result error) {
	guest, err := openMetal(unix.AT_FDCWD, root, unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	defer guest.Close()
	updates := make([]*volumeUpdate, 0, 2)
	for _, spec := range []struct{ path, source string }{{volumeOpener, opener}, {volumeCLI, cli}} {
		isCLI := spec.path == volumeCLI
		next, err := readVolumeFile(unix.AT_FDCWD, spec.source, isCLI, false)
		if err != nil {
			return err
		}
		dir, err := openMetal(int(guest.Fd()), filepath.Dir(spec.path), unix.O_DIRECTORY)
		// This command refreshes executables in place. The guest installer
		// separately migrates the entire bundle, including Info.plist.
		if !isCLI && errors.Is(err, unix.ENOENT) {
			spec.path = legacyOpener
			dir, err = openMetal(int(guest.Fd()), filepath.Dir(spec.path), unix.O_DIRECTORY)
		}
		if err != nil {
			return err
		}
		defer dir.Close()
		name := filepath.Base(spec.path)
		old, err := readVolumeFile(int(dir.Fd()), name, isCLI, true)
		if err != nil && !(isCLI && errors.Is(err, unix.ENOENT)) {
			return fmt.Errorf("refusing to replace %s: %w", spec.path, err)
		}
		updates = append(updates, &volumeUpdate{dir: dir, name: name, old: old, next: next})
	}
	absolute, err := filepath.Abs(root)
	if err != nil {
		return err
	}
	target, err := filepath.Abs(backup)
	if err != nil {
		return err
	}
	rel, err := filepath.Rel(absolute, target)
	if err != nil || !strings.HasPrefix(rel, "../") {
		return errors.New("backup directory must be outside the guest root")
	}
	parent, err := openMetal(unix.AT_FDCWD, filepath.Dir(target), unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	defer parent.Close()
	pfd, leaf := int(parent.Fd()), filepath.Base(target)
	if err := unix.Mkdirat(pfd, leaf, 0700); err != nil {
		return fmt.Errorf("create fresh backup: %w", err)
	}
	save, err := openMetal(pfd, leaf, unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	defer save.Close()
	for _, u := range updates {
		if u.old != nil {
			if err := writeVolumeFile(int(save.Fd()), u.name, u.old.data, u.old); err != nil {
				return fmt.Errorf("back up %s: %w", u.name, err)
			}
		}
	}
	if err := save.Sync(); err != nil {
		return err
	}
	if err := parent.Sync(); err != nil {
		return err
	}

	libexec := updates[1]
	if libexec.old == nil || !bytes.Equal(libexec.old.data, libexec.next.data) {
		st, err := libexec.dir.Stat()
		if err != nil {
			return err
		}
		if st.Mode().Perm()&0200 == 0 {
			if err := libexec.dir.Chmod(st.Mode() | 0200); err != nil {
				return err
			}
			defer func() { result = errors.Join(result, libexec.dir.Chmod(st.Mode())) }()
		}
	}
	// RENAME_EXCHANGE leaves the original inode at the staging name until
	// both updates succeed. Undo completed exchanges in reverse order.
	defer func() {
		for i := len(updates) - 1; i >= 0; i-- {
			u := updates[i]
			if u.stage == "" {
				continue
			}
			fd := int(u.dir.Fd())
			if result != nil && u.switched {
				var err error
				if u.old == nil {
					err = unix.Unlinkat(fd, u.name, 0)
				} else {
					err = unix.Renameat2(fd, u.stage, fd, u.name, unix.RENAME_EXCHANGE)
				}
				if err != nil {
					result = errors.Join(result, fmt.Errorf("rollback %s: %w", u.name, err))
					continue
				}
			}
			if !u.switched || u.old != nil {
				_ = unix.Unlinkat(fd, u.stage, 0)
			}
		}
	}()
	for _, u := range updates {
		if u.old != nil && bytes.Equal(u.old.data, u.next.data) {
			continue
		}
		name := ".tuxintosh-volumes-" + rand.Text()
		if err := writeVolumeFile(int(u.dir.Fd()), name, u.next.data, u.old); err != nil {
			return err
		}
		u.stage = name
	}
	for _, u := range updates {
		if u.stage == "" {
			continue
		}
		fd := int(u.dir.Fd())
		flags := uint(unix.RENAME_NOREPLACE)
		if u.old != nil {
			f, err := openMetal(fd, u.name, unix.O_NONBLOCK|unix.O_NOCTTY)
			if err != nil {
				return err
			}
			now, err := f.Stat()
			f.Close()
			if err != nil {
				return err
			}
			if !os.SameFile(now, u.old.info) || now.Sys().(*syscall.Stat_t).Nlink != 1 ||
				now.Size() != u.old.info.Size() || now.ModTime() != u.old.info.ModTime() {
				return fmt.Errorf("destination changed: %s", u.name)
			}
			flags = unix.RENAME_EXCHANGE
		}
		if err := rename(fd, u.stage, fd, u.name, flags); err != nil {
			return fmt.Errorf("install %s: %w", u.name, err)
		}
		u.switched = true
		if err := u.dir.Sync(); err != nil {
			return err
		}
	}
	return nil
}
