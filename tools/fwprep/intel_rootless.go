// SPDX-License-Identifier: GPL-3.0-or-later

package main

// The storage classes of the protected folders of an Intel root.
//
// macOS protects some folders of the system. The firmware lists them in
// System/Library/Sandbox/rootless.conf. A line has a storage class, tabs, and a path. The
// class names the programs that can write to the path. An empty class protects the path for
// all programs, and the class "*" takes a path out of the protection.
//
// The installer of macOS writes the class into the extended attribute com.apple.rootless of
// the path. A daemon then asks the kernel if a folder has the class that it expects. For
// example, xpcroleaccountd uses its staging folder only with the class RoleAccountStaging,
// and no XPC service with a role account starts without it.
//
// applyStorageClasses does the step of the installer. ikernel keeps a Darwin attribute as
// the attribute "user." and the Darwin name of the host file, and answers the question of
// the daemon from it (kernel/arch/x86_64/rootless.cpp).

import (
	"bufio"
	"bytes"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"syscall"
)

const (
	rootlessList      = "System/Library/Sandbox/rootless.conf"
	storageClassXattr = "user.com.apple.rootless"
)

// storageClass is one line of the list that names a class.
type storageClass struct {
	class string
	path  string // absolute guest path
}

// parseStorageClasses returns the lines of the list that have a class with a name.
func parseStorageClasses(list []byte) []storageClass {
	var out []storageClass
	sc := bufio.NewScanner(bytes.NewReader(list))
	for sc.Scan() {
		line := sc.Text()
		if strings.HasPrefix(strings.TrimSpace(line), "#") {
			continue
		}
		first := strings.IndexByte(line, '\t')
		last := strings.LastIndexByte(line, '\t')
		if first <= 0 {
			continue // no class, or no tab
		}
		class, path := line[:first], strings.TrimSpace(line[last+1:])
		if class == "*" || !strings.HasPrefix(path, "/") {
			continue
		}
		out = append(out, storageClass{class: class, path: path})
	}
	return out
}

// applyStorageClasses writes the class of each listed path of the root into its attribute.
// A path that the root does not have is left out. A root with no list has no classes.
func applyStorageClasses(root string) error {
	list, err := os.ReadFile(filepath.Join(root, rootlessList))
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	for _, c := range parseStorageClasses(list) {
		clean := filepath.Clean(c.path)
		if clean != c.path && clean+"/" != c.path {
			continue // "..", or a form that is not a plain path
		}
		host := filepath.Join(root, clean)
		st, err := os.Lstat(host)
		if err != nil || st.Mode()&os.ModeSymlink != 0 {
			continue
		}
		// The attribute needs write access to the file for a moment.
		mode := st.Mode().Perm()
		if mode&0o200 == 0 {
			if err := os.Chmod(host, mode|0o200); err != nil {
				return err
			}
		}
		err = syscall.Setxattr(host, storageClassXattr, []byte(c.class), 0)
		if mode&0o200 == 0 {
			if e := os.Chmod(host, mode); e != nil && err == nil {
				err = e
			}
		}
		if err != nil {
			return fmt.Errorf("storage class of %s: %w", c.path, err)
		}
	}
	return nil
}
