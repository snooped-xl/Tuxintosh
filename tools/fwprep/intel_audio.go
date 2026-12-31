// SPDX-License-Identifier: GPL-3.0-or-later

// Tuxintosh: install an output-only driver in a stopped Intel system.
package main

import (
	"bytes"
	"debug/macho"
	"errors"
	"flag"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"

	"github.com/blacktop/go-plist"
	"golang.org/x/sys/unix"
)

const (
	audioHAL    = "Library/Audio/Plug-Ins/HAL"
	audioDriver = "ApfelkernAudio.driver"
	audioInfo   = "Contents/Info.plist"
	audioExe    = "Contents/MacOS/ApfelkernAudio"
)

// Refuse to replace or remove a bundle that is not ours. Never follow
// symlinks in an existing driver or copy additional files into the guest.
func readAudioDriver(bundle *os.Root) (map[string][]byte, error) {
	files := make(map[string][]byte)
	err := fs.WalkDir(bundle.FS(), ".", func(name string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		switch name {
		case ".", "Contents", "Contents/MacOS":
			if d.IsDir() {
				return nil
			}
		case audioInfo, audioExe:
			info, err := d.Info()
			if err != nil {
				return err
			}
			if info.Mode().IsRegular() && info.Size() > 0 && info.Size() <= 2<<20 {
				files[name], err = bundle.ReadFile(name)
				return err
			}
		}
		return fmt.Errorf("unexpected entry in %s: %s", audioDriver, name)
	})
	if err != nil {
		return nil, err
	}
	var info map[string]any
	if _, err := plist.Unmarshal(files[audioInfo], &info); err != nil ||
		info["CFBundleIdentifier"] != "org.apfelkern.audio" || info["CFBundleExecutable"] != "ApfelkernAudio" {
		return nil, fmt.Errorf("invalid %s Info.plist", audioDriver)
	}
	exe, err := macho.NewFile(bytes.NewReader(files[audioExe]))
	if err != nil || exe.Cpu != macho.CpuAmd64 || exe.Type != macho.TypeBundle || exe.Symtab == nil {
		return nil, fmt.Errorf("expected an x86_64 Mach-O bundle in %s", audioDriver)
	}
	for _, sym := range exe.Symtab.Syms {
		if sym.Name == "_ApfelkernAudio_Create" && sym.Sect != 0 {
			return files, nil
		}
	}
	return nil, fmt.Errorf("missing factory in %s", audioDriver)
}

func intelAudioCmd(args []string) error {
	f := flag.NewFlagSet("audio", flag.ContinueOnError)
	root := f.String("root", "", "stopped Intel system")
	driver := f.String("driver", "", "built ApfelkernAudio.driver bundle")
	remove := f.Bool("remove", false, "remove the Tuxintosh output driver")
	if err := f.Parse(args); err != nil {
		return err
	}
	if *root == "" || (*driver != "") == *remove || f.NArg() != 0 {
		return fmt.Errorf("use audio -root DIR (-driver PATH | -remove)")
	}
	var files map[string][]byte
	if !*remove {
		src, err := os.OpenRoot(*driver)
		if err != nil {
			return err
		}
		defer src.Close()
		files, err = readAudioDriver(src)
		if err != nil {
			return err
		}
	}
	system, err := os.OpenRoot(*root)
	if err != nil {
		return err
	}
	defer system.Close()
	if _, err := system.Stat("usr/sbin/coreaudiod"); err != nil {
		return fmt.Errorf("expected an Intel macOS root with coreaudiod: %w", err)
	}
	if !*remove {
		if err := system.MkdirAll(audioHAL, 0755); err != nil {
			return err
		}
	}
	hal, err := system.OpenRoot(audioHAL)
	if *remove && errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	defer hal.Close()
	flags := uint(unix.RENAME_NOREPLACE)
	if entry, err := hal.Lstat(audioDriver); err == nil {
		if !entry.IsDir() {
			return fmt.Errorf("refusing to change %s", audioDriver)
		}
		existing, err := hal.OpenRoot(audioDriver)
		if err != nil {
			return err
		}
		defer existing.Close()
		if _, err := readAudioDriver(existing); err != nil {
			return fmt.Errorf("refusing to change %s: %w", audioDriver, err)
		}
		flags = unix.RENAME_EXCHANGE
	} else if !errors.Is(err, os.ErrNotExist) {
		return err
	} else if *remove {
		return nil
	}
	dir, err := hal.Open(".")
	if err != nil {
		return err
	}
	defer dir.Close()
	fd := int(dir.Fd())
	// Publish the whole bundle at once. A successful exchange leaves only
	// the previously validated driver in the temporary directory.
	temp, err := os.MkdirTemp(fmt.Sprintf("/proc/self/fd/%d", fd), ".tuxintosh-audio-")
	if err != nil {
		return err
	}
	defer os.RemoveAll(temp)
	if *remove {
		return unix.Renameat2(fd, audioDriver, fd, filepath.Base(temp)+"/old", unix.RENAME_NOREPLACE)
	}
	if err := os.MkdirAll(filepath.Join(temp, "Contents/MacOS"), 0755); err != nil {
		return err
	}
	if err := os.WriteFile(filepath.Join(temp, audioInfo), files[audioInfo], 0644); err != nil {
		return err
	}
	if err := os.WriteFile(filepath.Join(temp, audioExe), files[audioExe], 0755); err != nil {
		return err
	}
	// Explicitly chmod every directory and file so a strict process umask
	// (such as 077) can never lock _coreaudiod (uid 202) out of loading the HAL.
	for _, entry := range []struct {
		rel  string
		mode os.FileMode
	}{
		{"", 0755},
		{"Contents", 0755},
		{"Contents/MacOS", 0755},
		{audioInfo, 0644},
		{audioExe, 0755},
	} {
		target := temp
		if entry.rel != "" {
			target = filepath.Join(temp, entry.rel)
		}
		if err := os.Chmod(target, entry.mode); err != nil {
			return err
		}
	}
	return unix.Renameat2(fd, filepath.Base(temp), fd, audioDriver, flags)
}
