// SPDX-License-Identifier: GPL-3.0-or-later

// Apfelkern: refresh only an already installed login helper. Unlike intel
// -desktop this does not seed a desktop, adjust a job or change preferences.
package main

import (
	"bytes"
	"debug/macho"
	"flag"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"syscall"

	"golang.org/x/sys/unix"
)

func hostSessionCmd(args []string) error {
	f := flag.NewFlagSet("host-session", flag.ContinueOnError)
	root := f.String("root", "", "stopped Intel system with the Apfelkern login helper")
	session := f.String("session", "", "built x86_64 apfelkern-session")
	if err := f.Parse(args); err != nil {
		return err
	}
	if *root == "" || *session == "" || f.NArg() != 0 {
		return fmt.Errorf("use host-session -root DIR -session PATH")
	}
	return updateHostSession(*root, *session)
}

// Check both files so that this command cannot replace a different loginwindow.
// openMetal in metal.go is an openat2 helper that refuses symlinks in any component.
func readHostSession(dir int, name string) ([]byte, error) {
	f, err := openMetal(dir, name, unix.O_NONBLOCK|unix.O_NOCTTY)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return nil, err
	}
	const limit = 4 << 20
	if !info.Mode().IsRegular() || info.Sys().(*syscall.Stat_t).Nlink != 1 || info.Size() > limit {
		return nil, fmt.Errorf("%s: expected a single regular login helper", name)
	}
	data, err := io.ReadAll(io.LimitReader(f, limit+1))
	if err != nil {
		return nil, err
	}
	exe, err := macho.NewFile(bytes.NewReader(data))
	if err != nil || exe.Cpu != macho.CpuAmd64 || exe.Type != macho.TypeExec || exe.Symtab == nil {
		return nil, fmt.Errorf("%s: expected an x86_64 Apfelkern executable", name)
	}
	section := exe.Section("__cgpreloginapp")
	if section == nil || section.Seg != "__CGPreLoginApp" || section.Size != 8 {
		return nil, fmt.Errorf("%s: missing the Apfelkern login section", name)
	}
	tag, err := section.Data()
	if err != nil || !bytes.Equal(tag, []byte("apfel\x00\x00\x00")) {
		return nil, fmt.Errorf("%s: unrecognised login helper", name)
	}
	wanted := map[string]bool{"_main": true, "_clipboard_run": true, "_network_publish": true}
	for _, sym := range exe.Symtab.Syms {
		if sym.Sect != 0 {
			delete(wanted, sym.Name)
		}
	}
	if len(wanted) != 0 {
		return nil, fmt.Errorf("%s: missing Apfelkern session functions", name)
	}
	return data, nil
}

func updateHostSession(root, program string) error {
	data, err := readHostSession(unix.AT_FDCWD, program)
	if err != nil {
		return err
	}
	dir, err := openMetal(unix.AT_FDCWD, filepath.Join(root, filepath.Dir(intelSessionProgram)), unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	defer dir.Close()
	fd := int(dir.Fd())
	name := filepath.Base(intelSessionProgram)
	old, err := readHostSession(fd, name)
	if err != nil {
		return fmt.Errorf("refusing to replace %s: %w", name, err)
	}
	if bytes.Equal(data, old) {
		return nil
	}
	// Stage under the same open directory. Both mode and contents are final
	// before the atomic switch. A failed write leaves the existing file intact.
	tmp, err := os.CreateTemp(fmt.Sprintf("/proc/self/fd/%d", fd), ".apfelkern-session-")
	if err != nil {
		return err
	}
	defer os.Remove(tmp.Name())
	if _, err := tmp.Write(data); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Chmod(0755); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Sync(); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	return unix.Renameat(fd, filepath.Base(tmp.Name()), fd, name)
}
