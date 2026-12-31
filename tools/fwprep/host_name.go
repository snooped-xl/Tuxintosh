// SPDX-License-Identifier: GPL-3.0-or-later

// Tuxintosh: offline SystemConfiguration ComputerName. The caller keeps the
// desktop stopped. Do not change the DNS name, network sets or host hostname.
package main

import (
	"bytes"
	"crypto/rand"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"reflect"
	"strings"
	"syscall"
	"unicode"
	"unicode/utf8"

	"github.com/blacktop/go-plist"
	"golang.org/x/sys/unix"
)

const hostNameDir = "Library/Preferences/SystemConfiguration"

func hostNameCmd(args []string) error {
	f := flag.NewFlagSet("host-name", flag.ContinueOnError)
	root := f.String("root", "", "stopped Intel system")
	name := f.String("name", "", "computer name shown in System Settings")
	migrate := f.Bool("migrate-default", false, "set only an absent or stock computer name")
	if err := f.Parse(args); err != nil {
		return err
	}
	if *migrate {
		if *name != "" {
			return errors.New("choose either -name or -migrate-default")
		}
		*name = "Tuxintosh PC"
	}
	if *root == "" || f.NArg() != 0 || strings.TrimSpace(*name) == "" || !utf8.ValidString(*name) || strings.IndexFunc(*name, unicode.IsControl) >= 0 {
		return errors.New("use host-name -root DIR -name NAME")
	}
	guest, err := openMetal(unix.AT_FDCWD, *root, unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	defer guest.Close()
	fd := int(guest.Fd())
	id, err := readNameInput(fd, registryDir+"/"+identityFile, false)
	if err != nil {
		return err
	}
	identity := map[string]string{}
	for _, line := range strings.Split(string(id.data), "\n") {
		if k, v, ok := strings.Cut(line, "="); ok {
			identity[k] = v
		}
	}
	if identity["machine"] != intelModel || identity["board"] != intelModel || identity["apfs_container"] != intelContainerDisk || !darwinVersion.MatchString(identity["kern_version"]) {
		return errors.New("expected a prepared Intel Tuxintosh identity")
	}
	dir, err := openMetal(fd, hostNameDir, unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	defer dir.Close()
	fd = int(dir.Fd())
	if err = unix.Flock(fd, unix.LOCK_EX|unix.LOCK_NB); err != nil {
		return err
	}
	const file = "preferences.plist"
	prev, err := readNameInput(fd, file, true)
	if err != nil {
		return err
	}
	var prefs map[string]any
	format, err := plist.Unmarshal(prev.data, &prefs)
	if err != nil || prefs == nil || (format != plist.XMLFormat && format != plist.BinaryFormat) {
		return errors.New("expected a SystemConfiguration dictionary in XML or binary plist format")
	}
	node := prefs
	for range 2 {
		if _, ok := node["System"]; !ok {
			node["System"] = map[string]any{}
		}
		next, ok := node["System"].(map[string]any)
		if !ok || next == nil {
			return errors.New("System/System must contain dictionaries")
		}
		node = next
	}
	// Preserve every user-assigned name, including a custom encoding.
	if current, ok := node["ComputerName"]; *migrate && ok && current != "Apfelkern PC (Native)" {
		return nil
	}
	// A zero encoding is the SystemConfiguration default for ASCII. Non-ASCII
	// names use kCFStringEncodingUTF8.
	var encoding uint64
	if len(*name) != utf8.RuneCountInString(*name) {
		encoding = 0x08000100
	}
	if node["ComputerName"] == *name && node["ComputerNameEncoding"] == encoding {
		return nil
	}
	node["ComputerName"], node["ComputerNameEncoding"] = *name, encoding
	data, err := plist.Marshal(prefs, format)
	if err != nil {
		return err
	}
	var verify map[string]any
	if got, err := plist.Unmarshal(data, &verify); err != nil || got != format || !reflect.DeepEqual(verify, prefs) {
		return errors.New("cannot round-trip the preference values")
	}
	// Same pinned directory and atomic writer as host-volumes. Compare again
	// before renaming so a stale configuration cannot silently replace new data.
	stage := fmt.Sprintf(".tuxintosh-name-%x", rand.Text())
	if err = writeVolumeFile(fd, stage, data, prev); err != nil {
		return err
	}
	defer unix.Unlinkat(fd, stage, 0)
	latest, err := readNameInput(fd, file, true)
	if err != nil {
		return err
	}
	if !os.SameFile(prev.info, latest.info) || prev.info.Mode() != latest.info.Mode() ||
		!prev.info.ModTime().Equal(latest.info.ModTime()) || !bytes.Equal(prev.data, latest.data) ||
		!reflect.DeepEqual(prev.attrs, latest.attrs) {
		return errors.New("preferences changed concurrently")
	}
	if err = unix.Renameat(fd, stage, fd, file); err != nil {
		return err
	}
	return dir.Sync()
}

func readNameInput(dir int, name string, attrs bool) (*volumeFile, error) {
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
	if !info.Mode().IsRegular() || info.Sys().(*syscall.Stat_t).Nlink != 1 || info.Mode()&^os.ModePerm != 0 || info.Size() > limit {
		return nil, fmt.Errorf("%s: expected a single regular file", name)
	}
	data, err := io.ReadAll(io.LimitReader(f, limit+1))
	if err != nil {
		return nil, err
	}
	if int64(len(data)) != info.Size() {
		return nil, fmt.Errorf("%s changed during read", name)
	}
	file := &volumeFile{data, info, map[string][]byte{}}
	if !attrs {
		return file, nil
	}
	// Preserve the virtual owner, mode, flags, ACLs and other metadata.
	fd := int(f.Fd())
	buf := make([]byte, 65536)
	n, err := unix.Flistxattr(fd, buf)
	if err != nil && !errors.Is(err, unix.ENOTSUP) {
		return nil, err
	}
	if n > 0 {
		for _, key := range strings.Split(strings.TrimSuffix(string(buf[:n]), "\x00"), "\x00") {
			size, err := unix.Fgetxattr(fd, key, buf)
			if err != nil {
				return nil, err
			}
			file.attrs[key] = bytes.Clone(buf[:size])
		}
	}
	return file, nil
}
