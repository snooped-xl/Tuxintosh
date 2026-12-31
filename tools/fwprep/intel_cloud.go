// SPDX-License-Identifier: GPL-3.0-or-later

// Tuxintosh: restore selected Intel launchd providers without re-running the
// installer, adjusting permissions on the root, or touching account state.
package main

import (
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"syscall"

	"github.com/blacktop/go-plist"
	"golang.org/x/sys/unix"
)

type cloudSpec struct {
	domain, label, service, program string
}

const cloudExe = "/System/Library/PrivateFrameworks/CloudKitDaemon.framework/Support/cloudd"

// Scope is part of the key. The system and user cloudd share a label.
var cloudJobs = []cloudSpec{
	{"LaunchDaemons", "com.apple.cloudd", "com.apple.cloudd.system", cloudExe},
	{"LaunchDaemons", "com.apple.apsd", "com.apple.apsd", "/System/Library/PrivateFrameworks/ApplePushService.framework/apsd"},
	{"LaunchAgents", "com.apple.appleaccountd", "com.apple.aa.accountService.xpc", "/usr/libexec/appleaccountd"},
	{"LaunchAgents", "com.apple.cloudd", "com.apple.cloudd", cloudExe},
	{"LaunchAgents", "com.apple.bird", "com.apple.bird", "/System/Library/PrivateFrameworks/iCloudDriveCore.framework/Versions/A/Support/bird"},
}

func (s cloudSpec) name() string  { return s.label + ".plist" }
func (s cloudSpec) path() string  { return "/System/Library/" + s.domain + "/" + s.name() }
func (s cloudSpec) saved() string { return s.domain + "-" + s.name() }

func cloudJobsCmd(args []string) error {
	fs := flag.NewFlagSet("intel-cloud-jobs", flag.ContinueOnError)
	root := fs.String("root", "", "stopped Intel root")
	dir := fs.String("backup", "", "separate backup directory on the same filesystem")
	apply := fs.Bool("apply", false, "add the missing on-demand jobs")
	undo := fs.Bool("rollback", false, "restore original cache and remove only the files we installed")
	if err := fs.Parse(args); err != nil {
		return err
	}
	if *root == "" || fs.NArg() != 0 || *apply == *undo {
		return errors.New("use intel-cloud-jobs -root DIR (-apply | -rollback) [-backup DIR]")
	}
	if *dir == "" {
		*dir = filepath.Clean(*root) + ".icloud-backup"
	}
	return exchangeCloudJobs(*root, *dir, *undo, unix.Renameat2)
}

type cloudStamp struct {
	powerStamp
	UID, GID uint32
	Attrs    map[string][]byte
}
type cloudFile struct {
	cloudStamp
	volumeFile
}

func readCloud(dir *os.File, name string, optional bool) (cloudFile, error) {
	var c cloudFile
	a, err := readPowerAt(dir, name, optional)
	if err != nil || a.data == nil {
		return c, err
	}
	f, err := openMetal(int(dir.Fd()), name, unix.O_NONBLOCK|unix.O_NOCTTY)
	if err != nil {
		return c, err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return c, err
	}
	st := info.Sys().(*syscall.Stat_t)
	if st.Dev != a.Dev || st.Ino != a.Ino || st.Nlink != 1 || info.ModTime().UnixNano() != a.Modified || info.Mode() != a.Mode || a.Mode&0022 != 0 {
		return c, fmt.Errorf("changed or unsafe plist %s", name)
	}
	attrs := map[string][]byte{}
	for key, size := range map[string]int{"user.idroid.owner": 8, "user.idroid.mode": 2, "user.idroid.flags": 4} {
		buf := make([]byte, size)
		n, err := unix.Fgetxattr(int(f.Fd()), key, buf)
		if errors.Is(err, unix.ENODATA) || errors.Is(err, unix.ENOTSUP) {
			continue
		}
		if err != nil || n != size {
			return c, fmt.Errorf("invalid %s on %s", key, name)
		}
		attrs[key] = buf
	}
	return cloudFile{cloudStamp{a.powerStamp, st.Uid, st.Gid, attrs}, volumeFile{a.data, info, attrs}}, nil
}
func (c cloudFile) matches(s cloudStamp) bool {
	return c.data != nil && reflect.DeepEqual(c.cloudStamp, s)
}
func stageCloud(dir *os.File, name string, model cloudFile, data []byte) (cloudStamp, error) {
	if err := writeVolumeFile(int(dir.Fd()), name, data, &model.volumeFile); err != nil {
		return cloudStamp{}, err
	}
	c, err := readCloud(dir, name, false)
	if err != nil {
		return cloudStamp{}, err
	}
	if c.Mode != model.Mode || c.UID != model.UID || c.GID != model.GID || !reflect.DeepEqual(c.Attrs, model.Attrs) {
		return cloudStamp{}, fmt.Errorf("could not retain ownership and mode for %s", name)
	}
	return c.cloudStamp, nil
}

// Match both stock sources independently. Leave native event registrations,
// Disabled values and service restrictions intact. APS must be available on
// demand but must not start merely because we installed the job.
func (s cloudSpec) prepare(stock map[string]any, file cloudFile) (map[string]any, []byte, error) {
	job, ok := stock[s.path()].(map[string]any)
	var disk map[string]any
	if _, err := plist.Unmarshal(file.data, &disk); err != nil || !ok || !reflect.DeepEqual(disk, job) {
		return nil, nil, fmt.Errorf("stock cache and job differ for %s", s.path())
	}
	args := []any{s.program}
	if s.label == "com.apple.cloudd" && s.domain == "LaunchDaemons" {
		args = append(args, "--system")
	}
	services, _ := job["MachServices"].(map[string]any)
	if job["Label"] != s.label || job["Program"] != nil || !reflect.DeepEqual(job["ProgramArguments"], args) || services[s.service] == nil || services[s.service] == false || job["Disabled"] != nil && job["Disabled"] != false {
		return nil, nil, fmt.Errorf("unexpected or disabled provider %s", s.path())
	}
	if s.label == "com.apple.apsd" {
		delete(disk, "RunAtLoad")
		delete(disk, "KeepAlive")
		data, err := plist.Marshal(disk, plist.BinaryFormat)
		return disk, data, err
	}
	if job["RunAtLoad"] == true || job["KeepAlive"] == true {
		return nil, nil, fmt.Errorf("unexpected automatic start for %s", s.path())
	}
	return job, file.data, nil
}

type cloudReceipt struct {
	Dev, Ino                uint64
	Original, Before, After cloudStamp
	Jobs, Sources           map[string]cloudStamp
}

const cloudReceiptName = "icloud-jobs-v1.json"

func exchangeCloudJobs(root, backup string, undo bool, rename volumeRename) error {
	root, err := filepath.Abs(root)
	if err != nil {
		return err
	}
	backup, err = filepath.Abs(backup)
	if err != nil {
		return err
	}
	rel, err := filepath.Rel(root, backup)
	if err != nil || !strings.HasPrefix(rel, "../") {
		return errors.New("backup must be outside the Intel root")
	}
	guest, err := openMetal(unix.AT_FDCWD, root, unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	defer guest.Close()
	fd := int(guest.Fd())
	if err = unix.Flock(fd, unix.LOCK_EX|unix.LOCK_NB); err != nil {
		return err
	}
	var host unix.Stat_t
	if err = unix.Fstat(fd, &host); err != nil {
		return err
	}
	dirs := map[string]*os.File{}
	for _, name := range []string{"xpc", "LaunchDaemons", "LaunchDaemons.orig", "LaunchAgents", "LaunchAgents.orig"} {
		dir, err := openMetal(fd, "System/Library/"+name, unix.O_DIRECTORY)
		if err != nil {
			return err
		}
		defer dir.Close()
		dirs[name] = dir
	}
	xpc := dirs["xpc"]
	original, err := readCloud(xpc, powerCacheName+".orig", false)
	if err != nil {
		return err
	}
	current, err := readCloud(xpc, powerCacheName, false)
	if err != nil {
		return err
	}
	_, stock, err := powerDocument(original.data)
	if err != nil {
		return err
	}
	parent, err := openMetal(unix.AT_FDCWD, filepath.Dir(backup), unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	defer parent.Close()
	pfd, leaf := int(parent.Fd()), filepath.Base(backup)
	save, err := openMetal(pfd, leaf, unix.O_DIRECTORY)
	fresh := errors.Is(err, unix.ENOENT) && !undo
	var receipt cloudReceipt
	before := current
	installed := false
	if !fresh {
		if err != nil {
			return err
		}
		defer save.Close()
		if err = cloudBackupDir(save, current.Dev); err != nil {
			return err
		}
		marker, err := readPowerAt(save, cloudReceiptName, false)
		if err != nil {
			return err
		}
		if json.Unmarshal(marker.data, &receipt) != nil || receipt.Dev != host.Dev || receipt.Ino != host.Ino || !original.matches(receipt.Original) {
			return errors.New("backup is not for this system")
		}
		alt, err := readCloud(save, powerCacheName, false)
		if err != nil {
			return err
		}
		installed = current.matches(receipt.After) && alt.matches(receipt.Before)
		if installed {
			before = alt
		} else if !current.matches(receipt.Before) || !alt.matches(receipt.After) {
			return errors.New("launchd cache changed since the iCloud update")
		}
	} else {
		receipt = cloudReceipt{Dev: host.Dev, Ino: host.Ino, Original: original.cloudStamp, Before: current.cloudStamp, Jobs: map[string]cloudStamp{}, Sources: map[string]cloudStamp{}}
	}
	expected, jobs, err := powerDocument(before.data)
	if err != nil {
		return err
	}
	type item struct {
		spec   cloudSpec
		source cloudFile
		data   []byte
		placed bool
	}
	var plan []item
	for _, s := range cloudJobs {
		source, err := readCloud(dirs[s.domain+".orig"], s.name(), false)
		if err != nil {
			return err
		}
		job, data, err := s.prepare(stock, source)
		if err != nil {
			return err
		}
		if _, found := jobs[s.path()]; found {
			return fmt.Errorf("existing provider at %s", s.path())
		}
		for key, value := range jobs {
			if !strings.Contains(key, "/"+s.domain+"/") {
				continue
			}
			other, _ := value.(map[string]any)
			if other["Label"] == s.label {
				return fmt.Errorf("duplicate label %s", s.path())
			}
			for svc := range job["MachServices"].(map[string]any) {
				if m, _ := other["MachServices"].(map[string]any); m[svc] != nil && m[svc] != false {
					return fmt.Errorf("existing provider for %s", svc)
				}
			}
		}
		jobs[s.path()] = job
		live, err := readCloud(dirs[s.domain], s.name(), true)
		if err != nil {
			return err
		}
		placed := live.data != nil
		if fresh {
			if placed {
				return fmt.Errorf("refusing to adopt existing file at %s", s.path())
			}
		} else {
			saved, err := readCloud(save, s.saved(), true)
			if err != nil {
				return err
			}
			if !source.matches(receipt.Sources[s.path()]) || placed == (saved.data != nil) || installed && !placed {
				return fmt.Errorf("inconsistent installation at %s", s.path())
			}
			if !placed {
				live = saved
			}
			if !live.matches(receipt.Jobs[s.path()]) || !reflect.DeepEqual(data, live.data) {
				return fmt.Errorf("refusing to replace changed job at %s", s.path())
			}
		}
		plan = append(plan, item{s, source, data, placed})
	}
	if fresh {
		if err = unix.Mkdirat(pfd, leaf, 0700); err != nil {
			return err
		}
		save, err = openMetal(pfd, leaf, unix.O_DIRECTORY)
		if err != nil {
			return err
		}
		defer save.Close()
		if err = cloudBackupDir(save, current.Dev); err != nil {
			return err
		}
		next, err := plist.Marshal(expected, plist.BinaryFormat)
		if err != nil {
			return err
		}
		receipt.After, err = stageCloud(save, powerCacheName, before, next)
		if err != nil {
			return err
		}
		for _, it := range plan {
			key := it.spec.path()
			receipt.Sources[key] = it.source.cloudStamp
			receipt.Jobs[key], err = stageCloud(save, it.spec.saved(), it.source, it.data)
			if err != nil {
				return err
			}
		}
		data, err := json.Marshal(receipt)
		if err != nil {
			return err
		}
		if _, err = stagePower(save, cloudReceiptName, data, 0600); err != nil {
			return err
		}
		if err = errors.Join(save.Sync(), parent.Sync()); err != nil {
			return err
		}
	}
	after := current
	if !installed {
		after, err = readCloud(save, powerCacheName, false)
		if err != nil {
			return err
		}
	}
	doc, _, err := powerDocument(after.data)
	if err != nil || !after.matches(receipt.After) || !reflect.DeepEqual(doc, expected) {
		return errors.New("cache changed outside the five approved entries")
	}

	// Add files before activating the cache. Revert in reverse order.
	// An interrupted installation with a prefix of files is recoverable.
	type op struct {
		from, to *os.File
		a, b     string
		flags    uint
	}
	swap := op{save, xpc, powerCacheName, powerCacheName, unix.RENAME_EXCHANGE}
	var ops []op
	if undo && installed {
		ops = append(ops, swap)
	}
	for _, it := range plan {
		if it.placed == !undo {
			continue
		}
		s := it.spec
		x := op{save, dirs[s.domain], s.saved(), s.name(), unix.RENAME_NOREPLACE}
		if undo {
			x = op{x.to, x.from, x.b, x.a, x.flags}
		}
		ops = append(ops, x)
	}
	if !undo && !installed {
		ops = append(ops, swap)
	}
	for i, move := range ops {
		if err = rename(int(move.from.Fd()), move.a, int(move.to.Fd()), move.b, move.flags); err != nil {
			for j := i - 1; j >= 0; j-- {
				x := ops[j]
				err = errors.Join(err, rename(int(x.to.Fd()), x.b, int(x.from.Fd()), x.a, x.flags))
			}
			break
		}
	}
	return errors.Join(err, save.Sync(), dirs["LaunchDaemons"].Sync(), dirs["LaunchAgents"].Sync(), xpc.Sync())
}
func cloudBackupDir(dir *os.File, dev uint64) error {
	var st unix.Stat_t
	if err := unix.Fstat(int(dir.Fd()), &st); err != nil {
		return err
	}
	if st.Uid != uint32(os.Geteuid()) || st.Dev != dev || st.Mode&0777 != 0700 {
		return errors.New("need a private backup directory on the same filesystem")
	}
	return nil
}
