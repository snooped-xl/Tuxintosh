// SPDX-License-Identifier: GPL-3.0-or-later

// Tuxintosh: install the Intel Metal driver in a stopped macOS root.
package main

import (
	"crypto/sha256"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"slices"
	"syscall"

	"golang.org/x/sys/unix"
)

const metalBundle = "reims-graphics.bundle"
const metalExtensions = "System/Library/Extensions"

type metalFile struct {
	size int64
	sum  string
	mode os.FileMode
}

// The x86_64 bundle in steelbrain/reims-vgpu, commit 35ae0d81e4ed4563c852cbee201f7913cca32817,
// guest/prebuilt/RgfxGate.kext/Contents/MacOS/RgfxGate. Only these four files go into the driver bundle.
var metalFiles = map[string]metalFile{
	"Contents/Info.plist":                   {886, "573c1f2fca18f70c3311818493247c3a6843cee92554a6ceffce042e476c1a97", 0644},
	"Contents/MacOS/reims-graphics":         {2359520, "1363fa76add88aeb9d53a2077e5bc05f2d4f57e891a3a823cfe5e2bc48e012d4", 0755},
	"Contents/Resources/wire-version-3":     {0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", 0644},
	"Contents/_CodeSignature/CodeResources": {2450, "5ec156bcaf7d5403abce540629b2539770bbba787d9e58a5ec415599bcf0b45c", 0644},
}

var metalDirs = []string{".", "Contents", "Contents/MacOS", "Contents/Resources", "Contents/_CodeSignature"}

func metalCmd(args []string) error {
	return prepareMetal(args, metalFiles, os.Stderr)
}

func prepareMetal(args []string, want map[string]metalFile, warnings io.Writer) error {
	f := flag.NewFlagSet("metal", flag.ContinueOnError)
	root := f.String("root", "", "stopped Intel system")
	bundle := f.String("bundle", "", "directory of the x86_64 reims-graphics.bundle")
	skipGVA := f.Bool("skip-gva", false, "leave the AppleGVA preference untouched")
	if err := f.Parse(args); err != nil {
		return err
	}
	if *root == "" || *bundle == "" || f.NArg() != 0 {
		return fmt.Errorf("use metal -root DIR -bundle PATH [-skip-gva]")
	}
	// Pin the guest once for both the driver and the optional preference.
	guest, err := openMetal(unix.AT_FDCWD, *root, unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	defer guest.Close()
	fd := int(guest.Fd())
	if err := installMetalBundle(fd, *bundle, want); err != nil {
		return err
	}
	if !*skipGVA {
		if err := seedMetalGVA(fd); err != nil {
			fmt.Fprintf(warnings, "fwprep metal: warning: cannot seed /Library/Preferences/%s: %v\n", metalGVAName, err)
		}
	}
	return nil
}

// Refuse links in every component, including the paths supplied on the command line.
// Keep the directory descriptors open so later operations use those same directories.
func openMetal(dir int, name string, flags int) (*os.File, error) {
	fd, err := unix.Openat2(dir, name, &unix.OpenHow{
		Flags:   uint64(unix.O_RDONLY | unix.O_CLOEXEC | flags),
		Resolve: unix.RESOLVE_NO_SYMLINKS,
	})
	if err != nil {
		return nil, &os.PathError{Op: "open", Path: name, Err: err}
	}
	return os.NewFile(uintptr(fd), name), nil
}

func readMetalFile(dir int, name string, want metalFile, installed bool) ([]byte, error) {
	f, err := openMetal(dir, name, unix.O_NONBLOCK|unix.O_NOCTTY)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return nil, err
	}
	if !info.Mode().IsRegular() || info.Sys().(*syscall.Stat_t).Nlink != 1 || info.Size() != want.size {
		return nil, fmt.Errorf("%s: expected a single regular file of %d bytes", name, want.size)
	}
	if installed && info.Mode() != want.mode {
		return nil, fmt.Errorf("%s: unexpected permissions", name)
	}
	data, err := io.ReadAll(io.LimitReader(f, want.size+1))
	if err != nil {
		return nil, err
	}
	if fmt.Sprintf("%x", sha256.Sum256(data)) != want.sum {
		return nil, fmt.Errorf("%s: SHA-256 mismatch", name)
	}
	return data, nil
}

func readMetalBundle(bundle *os.File, want map[string]metalFile, installed bool) (map[string][]byte, error) {
	files := make(map[string][]byte)
	for _, folder := range metalDirs {
		dir, err := openMetal(int(bundle.Fd()), folder, unix.O_DIRECTORY)
		if err != nil {
			return nil, err
		}
		entries, err := dir.ReadDir(len(metalDirs) + len(want))
		dir.Close()
		if err != nil {
			return nil, fmt.Errorf("%s: cannot read bundle directory: %w", folder, err)
		}
		for _, entry := range entries {
			name := filepath.Join(folder, entry.Name())
			if entry.IsDir() && slices.Contains(metalDirs, name) {
				continue
			}
			spec, ok := want[name]
			if !ok || !entry.Type().IsRegular() {
				return nil, fmt.Errorf("%s: unexpected bundle entry", name)
			}
			files[name], err = readMetalFile(int(bundle.Fd()), name, spec, installed)
			if err != nil {
				return nil, err
			}
		}
	}
	if len(files) != len(want) {
		return nil, fmt.Errorf("incomplete %s", metalBundle)
	}
	return files, nil
}

func installMetalBundle(guest int, bundle string, want map[string]metalFile) error {
	src, err := openMetal(unix.AT_FDCWD, bundle, unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	files, err := readMetalBundle(src, want, false)
	src.Close()
	if err != nil {
		return fmt.Errorf("source %s: %w", bundle, err)
	}
	ext, err := openMetal(guest, metalExtensions, unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	defer ext.Close()
	fd := int(ext.Fd())
	existing := func() (bool, error) {
		dst, err := openMetal(fd, metalBundle, unix.O_DIRECTORY)
		if errors.Is(err, unix.ENOENT) {
			return false, nil
		}
		if err != nil {
			return false, err
		}
		defer dst.Close()
		if _, err := readMetalBundle(dst, want, true); err != nil {
			return true, fmt.Errorf("refusing to replace %s: %w", metalBundle, err)
		}
		return true, nil
	}
	if found, err := existing(); found || err != nil {
		return err
	}
	// Stage the verified bytes on the same filesystem. The final rename never
	// replaces an entry, even if another installer creates it in the meantime.
	temp, err := os.MkdirTemp(fmt.Sprintf("/proc/self/fd/%d", fd), ".reims-graphics-")
	if err != nil {
		return err
	}
	defer os.RemoveAll(temp)
	for _, folder := range metalDirs[1:] {
		if err := os.Mkdir(filepath.Join(temp, folder), 0755); err != nil {
			return err
		}
	}
	for name, data := range files {
		path := filepath.Join(temp, name)
		f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0600)
		if err != nil {
			return err
		}
		if _, err = f.Write(data); err == nil {
			err = f.Chmod(want[name].mode)
		}
		closeErr := f.Close()
		if err != nil {
			return err
		}
		if closeErr != nil {
			return closeErr
		}
	}
	if err := os.Chmod(temp, 0755); err != nil {
		return err
	}
	err = unix.Renameat2(fd, filepath.Base(temp), fd, metalBundle, unix.RENAME_NOREPLACE)
	if err != nil && !errors.Is(err, unix.EEXIST) {
		return err
	}
	// Verify the actual destination even when we won the install race.
	if found, err := existing(); found || err != nil {
		return err
	}
	return fmt.Errorf("%s disappeared during installation", metalBundle)
}

const metalGVAName = "com.apple.AppleGVA.plist"

// The guest kernel matches this minimal system preference byte for byte.
const metalGVAPlist = `<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>gvaForceAMDKE</key>
	<true/>
</dict>
</plist>
`

// Only publish a complete file into the pinned system preferences directory.
// Never open the destination. Linkat fails if any entry, even a dangling
// symlink, already occupies this name or another writer wins the race.
func seedMetalGVA(guest int) error {
	dir, err := openMetal(guest, "Library/Preferences", unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	defer dir.Close()
	fd := int(dir.Fd())
	tmp, err := unix.Openat(fd, ".", unix.O_TMPFILE|unix.O_WRONLY|unix.O_CLOEXEC, 0o600)
	if err != nil {
		return err
	}
	f := os.NewFile(uintptr(tmp), metalGVAName)
	defer f.Close()
	if _, err := f.WriteString(metalGVAPlist); err != nil {
		return err
	}
	// Two zero uint32s represent root:wheel inside the guest. Linux ownership stays unchanged.
	if err := unix.Fsetxattr(tmp, "user.idroid.owner", make([]byte, 8), unix.XATTR_CREATE); err != nil {
		return err
	}
	if err := f.Chmod(0o644); err != nil {
		return err
	}
	if err := f.Sync(); err != nil {
		return err
	}
	// Only follow our own anonymous descriptor. No elevated capability needed.
	source := fmt.Sprintf("/proc/self/fd/%d", tmp)
	if err := unix.Linkat(unix.AT_FDCWD, source, fd, metalGVAName, unix.AT_SYMLINK_FOLLOW); err != nil {
		return err
	}
	return dir.Sync()
}
