// SPDX-License-Identifier: GPL-3.0-or-later
//go:build linux

// Tuxintosh: read-only disk images. The worker runs in a disposable namespace
// with a single input file. Its supervisor supplies the FUSE connection on
// stdin after the catalog and symlinks have been checked. No mount privileges,
// Linux paths or other guest data are available inside the worker.
package main

import (
	"context"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
	"unicode/utf8"

	apfs "github.com/blacktop/go-apfs"
	"github.com/blacktop/go-apfs/types"
	"github.com/hanwen/go-fuse/v2/fs"
	"github.com/hanwen/go-fuse/v2/fuse"
	"golang.org/x/sys/unix"
)

const (
	maxDiskObjects  = 160000
	maxDiskReaders  = 32
	diskReaderBytes = 256 << 20
	diskChunkBytes  = 128 << 20
)

// A descriptor pins the inode, not its contents. Stop serving on any change,
// including an edit that restores the old file size or modification time.
type diskSource struct {
	file    *os.File
	initial syscall.Stat_t
	changed atomic.Bool
}

func (s *diskSource) valid() bool {
	if s.changed.Load() {
		return false
	}
	var now syscall.Stat_t
	if syscall.Fstat(int(s.file.Fd()), &now) != nil || now.Size != s.initial.Size || now.Mtim != s.initial.Mtim || now.Ctim != s.initial.Ctim {
		s.changed.Store(true)
		return false
	}
	return true
}

type diskReader struct {
	r      io.ReaderAt
	charge int64
}

type imageTree struct {
	format, name, marker string
	vol                  *appVolume
	ar                   *apfs.Reader
	source               *diskSource
	mu                   sync.Mutex // Serializes APFS reads, HFS+ decompression and eviction.
	readers              map[uint64]diskReader
	resident             int64
	root                 *imageNode
	count                int
	bytes                uint64
	modified             uint64
}
type imageNode struct {
	fs.Inode
	tree       *imageTree
	parent     *imageNode
	children   map[string]*imageNode
	kind, perm uint32
	size       uint64
	link       string
	he         *hfsEntry
	fileID     uint64
	index      uint64
}
type imageHandle struct {
	source *diskSource
	r      io.ReaderAt
	size   int64
}

func (h *imageHandle) Read(_ context.Context, dst []byte, off int64) (fuse.ReadResult, syscall.Errno) {
	if !h.source.valid() {
		return nil, syscall.ESTALE
	}
	if off < 0 {
		return nil, syscall.EINVAL
	}
	if off >= h.size {
		return fuse.ReadResultData(nil), 0
	}
	want := min(int64(len(dst)), h.size-off)
	n, err := h.r.ReadAt(dst[:want], off)
	if !h.source.valid() {
		return nil, syscall.ESTALE
	}
	if int64(n) != want || err != nil && err != io.EOF {
		return nil, syscall.EIO
	}
	return fuse.ReadResultData(dst[:n]), 0
}

func (n *imageNode) Open(_ context.Context, flags uint32) (fs.FileHandle, uint32, syscall.Errno) {
	if flags&(syscall.O_ACCMODE|syscall.O_TRUNC) != 0 {
		return nil, 0, syscall.EROFS
	}
	if n.kind != syscall.S_IFREG {
		return nil, 0, syscall.EINVAL
	}
	if !n.tree.source.valid() {
		return nil, 0, syscall.ESTALE
	}
	h := &imageHandle{source: n.tree.source, size: int64(n.size)}
	if n.he == nil || n.he.flags&0x20 != 0 && n.tree.vol.hfs.decmpfs[n.he.id] != nil {
		// Neither open descriptors nor the catalog retain decoded data.
		h.r = n
	} else {
		r, err := n.tree.vol.hfs.fork(n.he.data, n.he.id, 0)
		if err != nil || r.size != h.size {
			return nil, 0, syscall.EIO
		}
		h.r = r
	}
	return h, fuse.FOPEN_KEEP_CACHE, 0
}

// Cache by filesystem ID so hard links and repeated opens share the same
// reader. APFS files can own an inline payload or their own decoded-block
// cache. Drop them after a bounded working set instead of retaining every
// file from the catalog walk. Hold the lock through the copy so eviction
// cannot leave old files resident in handles or concurrent read requests.
func (n *imageNode) ReadAt(dst []byte, off int64) (int, error) {
	t := n.tree
	t.mu.Lock()
	defer t.mu.Unlock()
	entry, ok := t.readers[n.fileID]
	if !ok {
		// go-apfs v1.0.34 limits decoded inline files to 64 MiB. A
		// resource-compressed reader caches at most 128 x 64 KiB.
		charge := int64(n.size)
		if n.he == nil {
			charge = min(charge, 64<<20)
		}
		if charge > diskReaderBytes {
			return 0, errors.New("file exceeds reader budget")
		}
		for id, old := range t.readers {
			if t.resident+charge <= diskReaderBytes && len(t.readers) < maxDiskReaders {
				break
			}
			t.resident -= old.charge
			delete(t.readers, id)
		}
		if n.he == nil {
			f, err := t.ar.OpenFileID(n.fileID)
			if err != nil {
				return 0, err
			}
			if f.Size != int64(n.size) {
				return 0, errors.New("APFS size changed")
			}
			entry.r = f
		} else {
			r, size, err := t.vol.hfs.content(n.he)
			if err != nil {
				return 0, err
			}
			if size != int64(n.size) {
				return 0, errors.New("HFS+ size changed")
			}
			var readable bool
			entry.r, readable = r.(io.ReaderAt)
			if !readable {
				return 0, errors.New("HFS+ file is not seekable")
			}
		}
		entry.charge = charge
		t.readers[n.fileID] = entry
		t.resident += charge
	}
	return entry.r.ReadAt(dst, off)
}
func (n *imageNode) Getattr(_ context.Context, _ fs.FileHandle, out *fuse.AttrOut) syscall.Errno {
	out.Mode = n.kind | n.perm
	out.Size = n.size
	out.Blocks = (n.size + 511) / 512
	out.Blksize = 4096
	out.Mtime = n.tree.modified
	out.Atime = out.Mtime
	out.Ctime = out.Mtime
	return 0
}
func (n *imageNode) Readlink(_ context.Context) ([]byte, syscall.Errno) {
	if n.kind != syscall.S_IFLNK {
		return nil, syscall.EINVAL
	}
	return []byte(n.link), 0
}
func (n *imageNode) Getxattr(_ context.Context, key string, dst []byte) (uint32, syscall.Errno) {
	if n.parent != nil || key != "user.apfelkern.image-v1" {
		return 0, syscall.ENODATA
	}
	v := n.tree.marker
	if len(dst) > 0 && len(dst) < len(v) {
		return 0, syscall.ERANGE
	}
	copy(dst, v)
	return uint32(len(v)), 0
}
func (n *imageNode) Statfs(_ context.Context, out *fuse.StatfsOut) syscall.Errno {
	out.Blocks = max(uint64(1), (n.tree.bytes+4095)/4096)
	out.Bsize = 4096
	out.Frsize = 4096
	out.Files = uint64(n.tree.count)
	out.NameLen = 255
	return 0
}
func (n *imageNode) populate(ctx context.Context) {
	for name, child := range n.children {
		ino := n.NewPersistentInode(ctx, child, fs.StableAttr{Mode: child.kind, Ino: child.index})
		n.AddChild(name, ino, false)
		if child.kind == syscall.S_IFDIR {
			child.populate(ctx)
		}
	}
}
func (n *imageNode) add(name string, kind, perm uint32) (*imageNode, error) {
	t := n.tree
	if name == "" || name == "." || name == ".." || len(name) > 255 || !utf8.ValidString(name) || strings.ContainsAny(name, "/\x00") || n.children[name] != nil {
		return nil, errors.New("invalid or duplicate disk entry")
	}
	t.count++
	if t.count > maxDiskObjects {
		return nil, errors.New("disk entry limit")
	}
	child := &imageNode{tree: t, parent: n, kind: kind, perm: perm, index: uint64(t.count) + 2}
	if kind == syscall.S_IFDIR {
		child.children = make(map[string]*imageNode)
	}
	n.children[name] = child
	return child, nil
}

// Check the real chain including directory symlinks. A lexical path.Clean
// alone would allow a second link to turn a later ".." into an escape.
func (n *imageNode) safeLink() bool {
	current := n.parent
	todo := strings.Split(n.link, "/")
	if n.link == "" || strings.HasPrefix(n.link, "/") || len(n.link) > 4095 || strings.IndexByte(n.link, 0) >= 0 {
		return false
	}
	steps := 0
	for len(todo) > 0 {
		part := todo[0]
		todo = todo[1:]
		steps++
		if steps > 512 {
			return false
		}
		switch part {
		case "", ".":
			continue
		case "..":
			if current == nil || current.parent == nil {
				return false
			}
			current = current.parent
		default:
			child := current.children[part]
			if child == nil {
				return false
			}
			if child.kind == syscall.S_IFLNK {
				if len(child.link) > 4095 || strings.HasPrefix(child.link, "/") || len(todo) > 512 {
					return false
				}
				todo = append(strings.Split(child.link, "/"), todo...)
			} else {
				current = child
			}
		}
	}
	return true
}

// Some images name the Applications shortcut with a space to hide its label.
// Drop it under any name. readImageTree adds one that stays inside the guest.
func (n *imageNode) dropApplicationsLinks() {
	for name, c := range n.children {
		if c.kind == syscall.S_IFLNK && strings.TrimSuffix(c.link, "/") == "/Applications" {
			delete(n.children, name)
		}
	}
}
func (n *imageNode) validateLinks() error {
	for _, c := range n.children {
		if c.kind == syscall.S_IFLNK && !c.safeLink() {
			return errors.New("unresolved or external symbolic link in image")
		}
		if c.kind == syscall.S_IFDIR {
			if err := c.validateLinks(); err != nil {
				return err
			}
		}
	}
	return nil
}
func (t *imageTree) scanHFS(dir *imageNode, id uint32, depth int) error {
	if depth > 100 {
		return errors.New("excessive directory depth")
	}
	v := t.vol.hfs
	for _, entry := range v.children[id] {
		if depth == 0 && skipDiskMetadata(entry.name) {
			continue
		}
		name, err := hostName(entry.name)
		if err != nil {
			return err
		}
		if entry.folder {
			sub, err := dir.add(name, syscall.S_IFDIR, 0755)
			if err != nil {
				return err
			}
			if err = t.scanHFS(sub, entry.id, depth+1); err != nil {
				return err
			}
			continue
		}
		if entry.kind == "hlnkhfs+" {
			entry = v.inodes[entry.special]
			if entry == nil {
				return errors.New("missing link target")
			}
		}
		kind := uint32(entry.mode) & syscall.S_IFMT
		if kind == 0 {
			kind = syscall.S_IFREG
		}
		if kind != syscall.S_IFREG && kind != syscall.S_IFLNK {
			continue
		}
		perm := uint32(0644)
		if entry.mode&0111 != 0 {
			perm = 0755
		}
		item, err := dir.add(name, kind, perm)
		if err != nil {
			return err
		}
		item.he = entry
		item.fileID = uint64(entry.id)
		if kind == syscall.S_IFLNK {
			if head, ok := v.decmpfs[entry.id]; ok && entry.flags&0x20 != 0 && (len(head) < 16 || binary.LittleEndian.Uint64(head[8:]) > 4095) {
				return errors.New("invalid compressed link")
			}
			r, size, err := v.content(entry)
			if err != nil || size <= 0 || size > 4095 {
				return errors.New("invalid link")
			}
			buf := make([]byte, size)
			if _, err = io.ReadFull(r, buf); err != nil {
				return err
			}
			item.link = string(buf)
			item.perm = 0777
			item.size = uint64(size)
		} else {
			if len(entry.data) < 8 {
				return errors.New("short fork")
			}
			item.size = binary.BigEndian.Uint64(entry.data)
			if header, ok := v.decmpfs[entry.id]; ok && entry.flags&0x20 != 0 {
				if len(header) < 16 {
					return errors.New("short compression header")
				}
				item.size = binary.LittleEndian.Uint64(header[8:])
				if item.size > diskReaderBytes {
					return errors.New("compressed file exceeds worker limit")
				}
			}
		}
		if item.size > 8<<30 {
			return errors.New("entry too large")
		}
		t.bytes += item.size
	}
	return nil
}
func (t *imageTree) scanAPFS(dir *imageNode, id uint64, depth int) error {
	if depth > 100 {
		return errors.New("excessive directory depth")
	}
	entries, err := t.ar.ReadDirID(id)
	if err != nil {
		return err
	}
	for _, ent := range entries {
		if depth == 0 && skipDiskMetadata(ent.Name) {
			continue
		}
		switch ent.Type {
		case uint16(types.DT_DIR):
			sub, err := dir.add(ent.Name, syscall.S_IFDIR, 0755)
			if err != nil {
				return err
			}
			if err = t.scanAPFS(sub, ent.ID, depth+1); err != nil {
				return err
			}
		case uint16(types.DT_REG):
			f, err := t.ar.OpenFileID(ent.ID)
			if err != nil {
				return err
			}
			if f.Size < 0 || f.Size > 8<<30 {
				return errors.New("entry too large")
			}
			perm := uint32(0644)
			if f.Mode.Perm()&0111 != 0 {
				perm = 0755
			}
			file, err := dir.add(ent.Name, syscall.S_IFREG, perm)
			if err != nil {
				return err
			}
			file.size = uint64(f.Size)
			file.fileID = ent.ID
			t.bytes += file.size
		case uint16(types.DT_LNK):
			target, err := t.ar.Readlink(ent.ID)
			if err != nil {
				return err
			}
			link, err := dir.add(ent.Name, syscall.S_IFLNK, 0777)
			if err != nil {
				return err
			}
			link.link = target
			link.size = uint64(len(target))
		}
	}
	return nil
}
func readImageTree(f *os.File, tag string) (*imageTree, error) {
	st, err := f.Stat()
	if err != nil {
		return nil, err
	}
	if !st.Mode().IsRegular() || st.Size() < 512 || st.Size() > 8<<30 {
		return nil, errors.New("invalid image size")
	}
	var trailer [4]byte
	if _, err = f.ReadAt(trailer[:], st.Size()-512); err != nil || string(trailer[:]) != "koly" {
		return nil, errors.New("expected UDIF image")
	}
	v, err := openAppVolume(f, st.Size(), f.Name())
	if err != nil {
		return nil, err
	}
	source := &diskSource{file: f, initial: *st.Sys().(*syscall.Stat_t)}
	t := &imageTree{vol: v, source: source, readers: make(map[uint64]diskReader), count: 1, modified: uint64(st.ModTime().Unix())}
	root := &imageNode{tree: t, kind: syscall.S_IFDIR, perm: 0755, children: make(map[string]*imageNode)}
	t.root = root
	if v.hfs != nil {
		t.format = "hfs"
		v.hfs.decodeLimit = diskReaderBytes
		if folder := v.hfs.entries[hfsRootFolder]; folder != nil {
			t.name = folder.name
		}
		if err = t.scanHFS(root, hfsRootFolder, 0); err != nil {
			return nil, err
		}
	} else {
		t.format = "apfs"
		t.ar, err = v.apfs.reader()
		if err != nil {
			return nil, err
		}
		top, err := t.ar.Lookup("")
		if err != nil {
			return nil, err
		}
		if err = t.scanAPFS(root, top.ID, 0); err != nil {
			return nil, err
		}
	}
	root.dropApplicationsLinks()
	if len(root.children) == 0 {
		return nil, errors.New("no usable files in image")
	}
	if err = root.validateLinks(); err != nil {
		return nil, err
	}
	if len(v.apps) > 0 {
		app, err := root.add("Applications", syscall.S_IFLNK, 0777)
		if err != nil {
			return nil, err
		}
		app.link = "../../Applications"
		app.size = uint64(len(app.link))
	}
	if !source.valid() {
		return nil, errors.New("image changed while reading catalog")
	}
	t.marker = t.format + "-" + tag
	return t, nil
}

func diskVolumeTag(args []string) (string, error) {
	if len(args) != 2 && (len(args) != 3 || args[2] != "hidden") {
		return "", errors.New("expected image path, disk ID and optional hidden flag")
	}
	id, err := strconv.ParseUint(args[1], 10, 24)
	if err != nil || id < 100 || strconv.FormatUint(id, 10) != args[1] {
		return "", errors.New("invalid volume ID")
	}
	if len(args) == 3 {
		return args[1] + "-hidden", nil
	}
	return args[1], nil
}

func serveDiskCmd(args []string) error {
	tag, err := diskVolumeTag(args)
	if err != nil {
		return err
	}
	dmgAhead = 2
	dmgPoolBytes = diskChunkBytes
	f, err := os.Open(args[0])
	if err != nil {
		return err
	}
	defer f.Close()
	t, err := readImageTree(f, tag)
	if err != nil {
		return err
	}
	control := int(os.Stdin.Fd())
	if err = json.NewEncoder(os.Stdout).Encode(map[string]any{"format": t.format, "name": t.name, "entries": t.count, "size": t.bytes}); err != nil {
		return err
	}
	ancillary := make([]byte, unix.CmsgSpace(4))
	_, n, _, _, err := unix.Recvmsg(control, make([]byte, 1), ancillary, 0)
	if err != nil {
		return err
	}
	msgs, err := unix.ParseSocketControlMessage(ancillary[:n])
	if err != nil || len(msgs) != 1 {
		return errors.New("missing FUSE socket")
	}
	fds, err := unix.ParseUnixRights(&msgs[0])
	if err != nil || len(fds) != 1 {
		return errors.New("missing FUSE file")
	}
	timeout := time.Minute
	options := &fs.Options{
		MountOptions: fuse.MountOptions{MaxBackground: 8, MaxWrite: 128 << 10, DisableXAttrs: false},
		EntryTimeout: &timeout, AttrTimeout: &timeout,
		RootStableAttr: &fs.StableAttr{Ino: 2},
		OnAdd:          func(ctx context.Context) { t.root.populate(ctx) },
	}
	server, err := fs.Mount(fmt.Sprintf("/dev/fd/%d", fds[0]), t.root, options)
	if err != nil {
		return err
	}
	if !t.source.valid() {
		return errors.New("image changed before mount")
	}
	fmt.Fprintln(os.Stdout, "READY")
	// Kernel-cached pages need not generate a new Read request. Exit the
	// worker so the supervisor reaps a changed image even when it is idle.
	done := make(chan struct{})
	go func() { server.Wait(); close(done) }()
	poll := time.NewTicker(time.Second)
	defer poll.Stop()
	for {
		select {
		case <-done:
			return nil
		case <-poll.C:
			if !t.source.valid() {
				return errors.New("disk image changed while mounted")
			}
		}
	}
}
