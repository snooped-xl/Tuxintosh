// SPDX-License-Identifier: GPL-3.0-or-later

// Apfelkern: opt in to powerd only where the cache entry and file were
// both absent. Exchange the original file so rollback restores its inode.
package main

import (
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"syscall"

	"github.com/blacktop/go-plist"
	"golang.org/x/sys/unix"
)

const powerCacheName = "launchd.plist"
const powerReceiptName = "power-v1.json"

type powerStamp struct {
	Dev, Ino uint64
	Mode     os.FileMode
	Modified int64
	SHA256   [32]byte
}

type powerReceipt struct {
	RootDev, RootIno             uint64
	Original, Before, After, Job powerStamp
}

type powerArtifact struct {
	powerStamp
	data []byte
}

// A zero stamp means optional and absent. Refuse aliases, devices and links.
func readPowerAt(dir *os.File, name string, optional bool) (powerArtifact, error) {
	var a powerArtifact
	f, err := openMetal(int(dir.Fd()), name, unix.O_NONBLOCK|unix.O_NOCTTY)
	if optional && errors.Is(err, unix.ENOENT) {
		return a, nil
	}
	if err != nil {
		return a, err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return a, err
	}
	st := info.Sys().(*syscall.Stat_t)
	const limit = 64 << 20
	if info.Mode() != info.Mode().Perm() || st.Nlink != 1 || info.Size() <= 0 || info.Size() > limit {
		return a, fmt.Errorf("unexpected file %s", name)
	}
	data, err := io.ReadAll(io.LimitReader(f, limit+1))
	if err != nil {
		return a, err
	}
	if int64(len(data)) != info.Size() {
		return a, fmt.Errorf("size changed for %s", name)
	}
	a.data = data
	a.powerStamp = powerStamp{st.Dev, st.Ino, info.Mode(), info.ModTime().UnixNano(), sha256.Sum256(data)}
	return a, nil
}

// Write only in a fresh 0700 backup directory. Sync the receipt and
// both staged files before moving anything into the offline guest.
func stagePower(dir *os.File, name string, data []byte, mode os.FileMode) (powerArtifact, error) {
	fd, err := unix.Openat(int(dir.Fd()), name, unix.O_WRONLY|unix.O_CREAT|unix.O_EXCL|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0600)
	if err != nil {
		return powerArtifact{}, err
	}
	f := os.NewFile(uintptr(fd), name)
	if _, err = f.Write(data); err == nil {
		err = f.Chmod(mode)
	}
	if err == nil {
		err = f.Sync()
	}
	if err = errors.Join(err, f.Close()); err != nil {
		return powerArtifact{}, err
	}
	return readPowerAt(dir, name, false)
}

func powerDocument(raw []byte) (map[string]any, map[string]any, error) {
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		return nil, nil, err
	}
	jobs, ok := doc["LaunchDaemons"].(map[string]any)
	if !ok {
		return nil, nil, fmt.Errorf("missing LaunchDaemons")
	}
	return doc, jobs, nil
}

func savedIntelPower(root, backup string, undo bool) error {
	return exchangeIntelPower(root, backup, undo, unix.Renameat2)
}

func exchangeIntelPower(root, backup string, undo bool, rename volumeRename) error {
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
		return fmt.Errorf("power backup must be outside the guest root")
	}
	guest, err := openMetal(unix.AT_FDCWD, root, unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	defer guest.Close()
	gfd := int(guest.Fd())
	if err := unix.Flock(gfd, unix.LOCK_EX|unix.LOCK_NB); err != nil {
		return err
	}
	var system unix.Stat_t
	if err := unix.Fstat(gfd, &system); err != nil {
		return err
	}
	xpc, err := openMetal(gfd, "System/Library/xpc", unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	defer xpc.Close()
	jobsDir, err := openMetal(gfd, "System/Library/LaunchDaemons", unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	defer jobsDir.Close()
	parent, err := openMetal(unix.AT_FDCWD, filepath.Dir(backup), unix.O_DIRECTORY)
	if err != nil {
		return err
	}
	defer parent.Close()
	pfd, leaf := int(parent.Fd()), filepath.Base(backup)
	jobName := filepath.Base(powerJob)
	cache, err := readPowerAt(xpc, powerCacheName, false)
	if err != nil {
		return err
	}
	orig, err := readPowerAt(xpc, powerCacheName+".orig", false)
	if err != nil {
		return err
	}
	file, err := readPowerAt(jobsDir, jobName, true)
	if err != nil {
		return err
	}
	_, stock, err := powerDocument(orig.data)
	if err != nil {
		return err
	}
	doc, jobs, err := powerDocument(cache.data)
	if err != nil {
		return err
	}
	if err := checkIntelPower(root, stock, jobs); err != nil {
		return err
	}

	save, err := openMetal(pfd, leaf, unix.O_DIRECTORY)
	fresh := errors.Is(err, unix.ENOENT) && !undo
	if fresh {
		if _, found := jobs[powerJob]; found || file.data != nil {
			return fmt.Errorf("refusing to adopt a preexisting powerd job or file")
		}
		if err := unix.Mkdirat(pfd, leaf, 0700); err != nil {
			return err
		}
		save, err = openMetal(pfd, leaf, unix.O_DIRECTORY)
	}
	if err != nil {
		return err
	}
	defer save.Close()
	sfd := int(save.Fd())
	var dir unix.Stat_t
	if err := unix.Fstat(sfd, &dir); err != nil {
		return err
	}
	if dir.Dev != cache.Dev || dir.Uid != uint32(os.Geteuid()) || dir.Mode&0777 != 0700 {
		return fmt.Errorf("expected a private backup on the same filesystem")
	}
	if fresh {
		jobs[powerJob] = stock[powerJob]
		next, err := plist.Marshal(doc, plist.BinaryFormat)
		if err != nil {
			return err
		}
		xml, err := plist.Marshal(stock[powerJob], plist.XMLFormat)
		if err != nil {
			return err
		}
		after, err := stagePower(save, powerCacheName, next, cache.Mode)
		if err != nil {
			return err
		}
		job, err := stagePower(save, jobName, xml, 0444)
		if err != nil {
			return err
		}
		receipt := powerReceipt{system.Dev, system.Ino, orig.powerStamp, cache.powerStamp, after.powerStamp, job.powerStamp}
		raw, err := json.Marshal(receipt)
		if err != nil {
			return err
		}
		if _, err := stagePower(save, powerReceiptName, raw, 0600); err != nil {
			return err
		}
		if err := errors.Join(save.Sync(), parent.Sync()); err != nil {
			return err
		}
	}

	marker, err := readPowerAt(save, powerReceiptName, false)
	if err != nil {
		return err
	}
	var r powerReceipt
	if json.Unmarshal(marker.data, &r) != nil || r.RootDev != system.Dev || r.RootIno != system.Ino || r.Original != orig.powerStamp {
		return fmt.Errorf("power backup does not match this root and stock cache")
	}
	alternate, err := readPowerAt(save, powerCacheName, false)
	if err != nil {
		return err
	}
	savedJob, err := readPowerAt(save, jobName, true)
	if err != nil {
		return err
	}
	// Exactly two cache states and two locations for our file. The mixed
	// state (original cache, installed job) can be left by an interruption.
	installed := cache.powerStamp == r.After && alternate.powerStamp == r.Before
	unmodified := cache.powerStamp == r.Before && alternate.powerStamp == r.After
	placed := file.data != nil && file.powerStamp == r.Job && savedJob.data == nil
	stored := savedJob.data != nil && savedJob.powerStamp == r.Job && file.data == nil
	if (!installed && !unmodified) || (!placed && !stored) || (installed && !placed) {
		return fmt.Errorf("refusing to replace a changed cache or powerd job")
	}
	// Verify the one-job delta independently of the receipt, including
	// every other launchd dictionary and the original absence of the job.
	before, after, job := cache, alternate, savedJob
	if installed {
		before, after = alternate, cache
	}
	if placed {
		job = file
	}
	old, base, err := powerDocument(before.data)
	if err != nil {
		return err
	}
	updated, _, err := powerDocument(after.data)
	if err != nil {
		return err
	}
	if _, exists := base[powerJob]; exists {
		return fmt.Errorf("backup already contains powerd")
	}
	base[powerJob] = stock[powerJob]
	var jobDoc map[string]any
	if _, err := plist.Unmarshal(job.data, &jobDoc); err != nil || !reflect.DeepEqual(jobDoc, stock[powerJob]) || !reflect.DeepEqual(updated, old) {
		return fmt.Errorf("power backup contains changes beyond the stock job")
	}
	if (undo && stored) || (!undo && installed) {
		return nil
	}

	// Use the same intermediate state in both directions. An ordinary
	// failure in the second step restores the first. A retry after abrupt
	// interruption can finish either direction from the validated pair.
	jfd, xfd := int(jobsDir.Fd()), int(xpc.Fd())
	moveJob := func(from, to int) error { return rename(from, jobName, to, jobName, unix.RENAME_NOREPLACE) }
	swap := func() error { return rename(sfd, powerCacheName, xfd, powerCacheName, unix.RENAME_EXCHANGE) }
	var change error
	if undo {
		if installed {
			if err := swap(); err != nil {
				return err
			}
		}
		change = moveJob(jfd, sfd)
		if change != nil && installed {
			change = errors.Join(change, swap())
		}
	} else {
		if stored {
			if err := moveJob(sfd, jfd); err != nil {
				return err
			}
		}
		change = swap()
		if change != nil && stored {
			change = errors.Join(change, moveJob(jfd, sfd))
		}
	}
	return errors.Join(change, xpc.Sync(), jobsDir.Sync(), save.Sync())
}
