// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"errors"
	"os"
	"path/filepath"
	"strings"
)

// Finder's disk-image bridge stages a fresh directory in an isolated mount
// namespace. Unlike appCmd, it must never install, replace or start an app.
func skipDiskMetadata(name string) bool {
	// Drop the volume's desktop layout and housekeeping, retaining dotfiles
	// inside application bundles. Add the Applications shortcut on the host.
	first, _, _ := strings.Cut(name, "/")
	return strings.HasPrefix(first, ".") || first == "Applications" || first == "__MACOSX" ||
		first == "Icon\r" || strings.HasPrefix(first, "\x00")
}

func openDiskCmd(args []string) error {
	if len(args) != 2 {
		return errors.New("expected IMAGE.dmg NEW-DIRECTORY")
	}
	source, dest := args[0], args[1]
	f, err := os.Open(source)
	if err != nil {
		return err
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil {
		return err
	}
	if !st.Mode().IsRegular() || st.Size() < 512 {
		return errors.New("not a regular disk image")
	}
	v, err := openAppVolume(f, st.Size(), source)
	if err != nil {
		return err
	}
	if err = os.Mkdir(dest, 0700); err != nil {
		return err
	}
	if v.apfs != nil {
		return extract(v.apfs, "", dest, skipDiskMetadata, nil)
	}
	for _, e := range v.hfs.children[hfsRootFolder] {
		if skipDiskMetadata(e.name) {
			continue
		}
		name, err := hostName(e.name)
		if err != nil {
			return err
		}
		if _, _, err = v.hfs.extract(e, filepath.Join(dest, name)); err != nil {
			return err
		}
	}
	return nil
}
