// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"net"
	"os"
	"path"
	"reflect"
	"sort"
	"syscall"
	"testing"
	"time"

	"github.com/hanwen/go-fuse/v2/fs"
	"github.com/hanwen/go-fuse/v2/fuse"
	"golang.org/x/sys/unix"
)

const home = "/home/demo"
const docs = home + "/Documents"

var ctx = context.Background()

type fixture struct {
	*volume
	stateDir, base string
	rootNode, dir  *node
}

func must(t *testing.T, err error) {
	t.Helper()
	if err != nil && err != syscall.Errno(0) {
		t.Fatal(err)
	}
}
func createFixture(t *testing.T) *fixture {
	t.Helper()
	base := t.TempDir()
	src := base + "/source"
	state := base + "/state"
	for _, p := range []string{state, src + docs, src + "/usr/share", src + "/home/other", src + home + "/.ssh", src + home + "/Games", src + home + "/.steam", src + home + "/.local", src + docs + "/Codex", src + docs + "/excluded", src + "/mnt", src + "/dev"} {
		must(t, os.MkdirAll(p, 0700))
	}
	for _, p := range []string{docs + "/note.txt", docs + "/.dot", home + "/.ssh/key", home + "/.steam/game", docs + "/Codex/secret", docs + "/excluded/item", docs + "/test.sav", docs + "/.env", docs + "/Vodka-data", docs + "/secret.pem", "/usr/share/public", "/home/other/thing", "/mnt/other", "/dev/test"} {
		must(t, os.WriteFile(src+p, []byte("example"), 0640))
	}
	// Test an exact mode even when the builder uses a restrictive umask.
	must(t, os.Chmod(src+"/usr/share/public", 0640))
	must(t, os.Link(src+home+"/.ssh/key", src+docs+"/linkToPrivateFile"))
	must(t, unix.Mkfifo(src+docs+"/fifo", 0600))
	for name, target := range map[string]string{"alias": "note.txt", "abs": "/usr/share/public", "bad": "../.ssh/key", "branch": "../.ssh", "chain": "bad", "badabs": "/mnt/other", "escape": "../../../../usr/share/public", "loop": "loop", "hidden-dir": "excluded", "broken": "missing", "folder": "/usr/share"} {
		must(t, os.Symlink(target, src+docs+"/"+name))
	}
	v, err := openVolume(src, home, []string{docs + "/excluded"})
	must(t, err)
	t.Cleanup(v.close)
	must(t, v.setState(state))
	r := &node{v: v}
	_ = fs.NewNodeFS(r, &fs.Options{NullPermissions: true})
	return &fixture{volume: v, stateDir: state, base: base, rootNode: r, dir: lookup(t, r, "home", "demo", "Documents")}
}
func lookup(t *testing.T, n *node, parts ...string) *node {
	t.Helper()
	for _, name := range parts {
		ch, e := n.Lookup(ctx, name, &fuse.EntryOut{})
		must(t, e)
		if !n.AddChild(name, ch, true) {
			t.Fatal("cannot attach test inode")
		}
		n = ch.Operations().(*node)
	}
	return n
}
func list(t *testing.T, n *node) []string {
	t.Helper()
	ds, e := n.Readdir(ctx)
	must(t, e)
	defer ds.Close()
	var out []string
	for ds.HasNext() {
		d, e := ds.Next()
		must(t, e)
		out = append(out, d.Name)
	}
	sort.Strings(out)
	return out
}
func write(t *testing.T, n *node, name, data string) *node {
	t.Helper()
	ch, f, _, e := n.Create(ctx, name, unix.O_WRONLY, 0640, &fuse.EntryOut{})
	must(t, e)
	if !n.AddChild(name, ch, true) {
		t.Fatal("attach created inode")
	}
	size, e := f.(fs.FileWriter).Write(ctx, []byte(data), 0)
	must(t, e)
	if int(size) != len(data) {
		t.Fatal("short write")
	}
	must(t, f.(fs.FileFsyncer).Fsync(ctx, 0))
	must(t, f.(fs.FileReleaser).Release(ctx))
	return ch.Operations().(*node)
}
func TestPolicyAndResolver(t *testing.T) {
	f := createFixture(t)
	for _, p := range []string{"", ".", "/../etc", "/home///demo", docs + "/..", "/home/other", "/media", "/mnt/other", "/proc/self/fd", "/dev/test", "/tmp", "/root", "/run/user/1000", "/sys", "/boot", "/var/cache", "/Volumes/Linux", home + "/.ssh/key", home + "/.cache/foo", home + "/.codex", home + "/.steam", home + "/Games", home + "/savegames", home + "/.config/discord", docs + "/.env", docs + "/test.sav", docs + "/foo.tuxintosh.zip", docs + "/voDKa", docs + "/Codex", docs + "/excluded", docs + "/bad\nfile", docs + "/.bashrc", docs + "/shadercache", docs + "/SteamLibrary", docs + "/.wine1"} {
		if f.allowed(p) {
			t.Errorf("should hide %q", p)
		}
	}
	for _, p := range []string{"bad", "branch", "escape", "chain", "branch/key", "badabs", "loop", "broken", "fifo", "hidden-dir/item", "excluded/item", "linkToPrivateFile", "Codex/secret", ".DS_Store", "secret.pem"} {
		if _, err := f.describe(docs + "/" + p); err == nil {
			t.Errorf("unexpectedly resolved %q", p)
		}
	}
	for _, p := range []string{"bad", "branch", "escape", "badabs", "chain", "loop", "broken", "fifo", "hidden-dir", "excluded", "linkToPrivateFile", "Codex", "secret.pem", "../.ssh", "foo/../note.txt", ""} {
		if _, e := f.dir.Lookup(ctx, p, &fuse.EntryOut{}); e == 0 {
			t.Errorf("unexpectedly looked up %q", p)
		}
	}
	if got := list(t, f.dir); !reflect.DeepEqual(got, []string{".dot", "abs", "alias", "folder", "note.txt"}) {
		t.Fatalf("bad listing %q", got)
	}
	if got := list(t, f.rootNode); !reflect.DeepEqual(got, []string{".Trashes", "home", "usr"}) {
		t.Fatalf("bad volume root %q", got)
	}
	info, err := f.describe(docs + "/folder/public")
	must(t, err)
	if info.Path != f.source+"/usr/share/public" || info.Mode != 0640 || info.Kind != "file" || info.Size != 7 || info.Ino == 0 || info.Dev == 0 || info.UID != uint32(os.Getuid()) {
		t.Fatalf("unexpected info %+v", info)
	}
	target, e := lookup(t, f.dir, "abs").Readlink(ctx)
	must(t, e)
	if string(target) != "../../../usr/share/public" {
		t.Fatalf("uncanonical link %q", target)
	}
	if f.mutable(docs) {
		t.Fatal("allowed move of protected ancestor")
	}
}

func TestListingPolicyAndFreshLinks(t *testing.T) {
	f := createFixture(t)
	dir := f.source + docs + "/Kit"
	must(t, os.Mkdir(dir, 0700))
	n := lookup(t, f.dir, "Kit")
	visible := []string{"abc", "authorship", "example.key.txt", "月報.txt"}
	hidden := []string{"pfx", ".hg", "AUTH", "notes_SeCrEt.txt", "backup.KEY", "x.dxvk-cache", "a\nb", "\xff"}
	for _, name := range append(visible, hidden...) {
		must(t, os.WriteFile(dir+"/"+name, nil, 0600))
	}
	if got := list(t, n); !reflect.DeepEqual(got, visible) {
		t.Fatalf("unexpected visible names %q", got)
	}
	for _, name := range hidden {
		if _, e := n.Lookup(ctx, name, &fuse.EntryOut{}); e == 0 {
			t.Fatalf("lookup disclosed %q", name)
		}
	}
	// The same directory must reflect a host-side change in link count.
	other := f.source + docs + "/second"
	must(t, os.Link(dir+"/abc", other))
	if got := list(t, n); !reflect.DeepEqual(got, visible[1:]) {
		t.Fatalf("hard link remained visible %q", got)
	}
	must(t, os.Remove(other))
	if got := list(t, n); !reflect.DeepEqual(got, visible) {
		t.Fatalf("restored file missing %q", got)
	}
}

func TestRealOperationsOnFixture(t *testing.T) {
	f := createFixture(t)
	must(t, f.dir.Access(ctx, unix.W_OK))
	if _, e := f.dir.Mkdir(ctx, "new", 0750, &fuse.EntryOut{}); e != 0 {
		t.Fatal(e)
	}
	n := lookup(t, f.dir, "new")
	file := write(t, n, "hello.txt", "hello")
	var out fuse.AttrOut
	var attr fuse.SetAttrIn
	attr.Valid = fuse.FATTR_MODE
	attr.Mode = 0750
	must(t, file.Setattr(ctx, nil, &attr, &out))
	info, err := f.describe(docs + "/new/hello.txt")
	must(t, err)
	if info.Mode != 0750 {
		t.Fatalf("incorrect chmod %o", info.Mode)
	}
	attr.Mode = 04755
	if e := file.Setattr(ctx, nil, &attr, &out); e != syscall.EPERM {
		t.Fatal("setuid accepted")
	}
	attr.Valid = fuse.FATTR_SIZE
	attr.Size = 4
	must(t, file.Setattr(ctx, nil, &attr, &out))
	data, err := os.ReadFile(info.Path)
	must(t, err)
	if string(data) != "hell" {
		t.Fatalf("wrong backing file content %q", data)
	}
	fh, _, e := file.Open(ctx, unix.O_RDONLY)
	must(t, e)
	buf := make([]byte, 16)
	read, e := fh.(fs.FileReader).Read(ctx, buf, 0)
	must(t, e)
	data, code := read.Bytes(buf)
	if code != fuse.OK || string(data) != "hell" {
		t.Fatal("read failure")
	}
	read.Done()
	must(t, fh.(fs.FileReleaser).Release(ctx))
	if _, e := n.Symlink(ctx, "/Volumes/Linux"+docs+"/new/hello.txt", "alias", &fuse.EntryOut{}); e != 0 {
		t.Fatal(e)
	}
	if _, e := n.Symlink(ctx, "/home/demo/.ssh/key", "forbidden", &fuse.EntryOut{}); e == 0 {
		t.Fatal("unsafe symlink accepted")
	}
	must(t, n.Unlink(ctx, "alias"))
	must(t, n.Rename(ctx, "hello.txt", f.dir, "renamed", 0))
	must(t, f.dir.Rmdir(ctx, "new"))
	must(t, f.dir.Unlink(ctx, "renamed"))
	if e := f.dir.Rename(ctx, "note.txt", f.dir, "linkToPrivateFile", 0); e == 0 {
		t.Fatal("overwrote hidden link")
	}
	if e := f.dir.Unlink(ctx, "bad"); e == 0 {
		t.Fatal("removed forbidden symlink")
	}
	if _, _, _, e := f.dir.Create(ctx, ".env", unix.O_WRONLY, 0644, &fuse.EntryOut{}); e == 0 {
		t.Fatal("created forbidden file")
	}
	must(t, os.MkdirAll(f.source+docs+"/container/Games", 0700))
	if e := f.dir.Rename(ctx, "container", f.dir, "relocated", 0); e == 0 {
		t.Fatal("relocated protected tree")
	}
}

func TestFinderMetadataAndTrash(t *testing.T) {
	f := createFixture(t)
	for _, name := range []string{".DS_Store", "._note.txt"} {
		write(t, f.dir, name, "metadata")
		if _, err := os.Lstat(f.source + docs + "/" + name); !errors.Is(err, os.ErrNotExist) {
			t.Fatal("host metadata leakage")
		}
		if _, e := f.dir.Lookup(ctx, name, &fuse.EntryOut{}); e != 0 {
			t.Fatal(e)
		}
		must(t, f.dir.Unlink(ctx, name))
	}
	n := lookup(t, f.dir, "note.txt")
	key := "user.com.apple.FinderInfo"
	must(t, n.Setxattr(ctx, key, []byte("abc"), 0))
	if _, e := unix.Getxattr(f.source+docs+"/note.txt", key, nil); e != syscall.ENODATA {
		t.Fatal("host xattr leakage")
	}
	buf := make([]byte, 30)
	size, e := n.Getxattr(ctx, key, buf)
	must(t, e)
	if string(buf[:size]) != "abc" {
		t.Fatal("wrong xattr data")
	}
	if e := n.Setxattr(ctx, "user.idroid.mode", []byte("000"), 0); e == 0 {
		t.Fatal("accepted virtual mode")
	}
	must(t, n.Removexattr(ctx, key))
	trash := lookup(t, f.rootNode, ".Trashes")
	_, e = trash.Mkdir(ctx, "501", 0700, &fuse.EntryOut{})
	must(t, e)
	bin := lookup(t, trash, "501")
	must(t, f.dir.Rename(ctx, "note.txt", bin, "original", 0))
	if _, err := os.Stat(f.stateDir + "/trash/501/original"); err != nil {
		t.Fatal("missing private trash content")
	}
	if _, err := f.describe("/.Trashes/501/original"); err == nil {
		t.Fatal("host resolver leaked state")
	}
	must(t, bin.Rename(ctx, "original", f.dir, "restored", 0))
}
func TestHostEvents(t *testing.T) {
	f := createFixture(t)
	dir := f.base + "/ipc"
	must(t, os.Mkdir(dir, 0700))
	sock := dir + "/index"
	addr := &net.UnixAddr{Name: sock, Net: "unixgram"}
	conn, err := net.ListenUnixgram("unixgram", addr)
	must(t, err)
	defer conn.Close()
	f.events, err = newNotifier(sock)
	must(t, err)
	list(t, f.dir)
	list(t, f.dir)
	_, err = os.ReadFile(f.source + docs + "/note.txt")
	must(t, err)
	buf := make([]byte, 4096)
	must(t, conn.SetReadDeadline(time.Now().Add(120*time.Millisecond)))
	if _, err := conn.Read(buf); !errors.Is(err, os.ErrDeadlineExceeded) {
		t.Fatal("unexpected event on read", err)
	}
	must(t, os.WriteFile(f.source+docs+"/created", []byte("updated"), 0600))
	must(t, conn.SetReadDeadline(time.Now().Add(2*time.Second)))
	count, err := conn.Read(buf)
	must(t, err)
	if string(buf[:count]) != docs {
		t.Fatalf("invalid event %q", buf[:count])
	}
}
func TestResolveCLIAndPrivateState(t *testing.T) {
	f := createFixture(t)
	cmd := []string{"resolve", "--source", f.source, "--home", home, "--exclude", docs + "/excluded", "--path"}
	var out bytes.Buffer
	must(t, run(append(cmd, docs+"/alias"), &out))
	var info fileInfo
	must(t, json.Unmarshal(out.Bytes(), &info))
	if info.Path != path.Join(f.source, docs, "note.txt") {
		t.Fatal("resolver escaped fixture")
	}
	out.Reset()
	if err := run(append(cmd, docs+"/excluded/item"), &out); err == nil || out.Len() != 0 {
		t.Fatal("resolver exposed private file")
	}
	must(t, os.Chmod(f.stateDir, 0755))
	if err := privateDir(f.stateDir, false); err == nil {
		t.Fatal("accepted public state directory")
	}
	must(t, os.Chmod(f.stateDir, 0700))
	if err := privateDir(f.stateDir, true); err == nil {
		t.Fatal("accepted nonempty directory for mount")
	}
}

func TestNoexecAndOwnerExecute(t *testing.T) {
	for _, tc := range []struct {
		flags  int64
		noexec bool
	}{
		{unix.ST_NODEV | unix.ST_NOSUID, false}, {unix.ST_NOEXEC, true}, {unix.ST_NOEXEC | unix.ST_NODEV, true},
	} {
		if onNoexecFS(&unix.Statfs_t{Flags: tc.flags}) != tc.noexec {
			t.Fatal("wrong noexec mount interpretation")
		}
	}
	f := createFixture(t)
	file := lookup(t, f.dir, "note.txt")
	info, err := f.describe(docs + "/note.txt")
	must(t, err)
	var st unix.Statfs_t
	must(t, unix.Statfs(info.Path, &st))
	if info.Noexec != onNoexecFS(&st) {
		t.Fatal("noexec does not reflect the backing filesystem")
	}
	for _, mode := range []uint32{0640, 0740, 0640} {
		var in fuse.SetAttrIn
		in.Valid = fuse.FATTR_MODE
		in.Mode = mode
		must(t, file.Setattr(ctx, nil, &in, &fuse.AttrOut{}))
		current, err := f.describe(docs + "/note.txt")
		must(t, err)
		if current.Mode != mode || current.UID != info.UID || current.GID != info.GID {
			t.Fatal("owner toggle changed unrelated mode or owner")
		}
		executable := file.Access(ctx, unix.X_OK) == 0
		if executable != (mode&0100 != 0 && !info.Noexec) {
			t.Fatal("wrong executable result")
		}
	}
}
func TestGuestFlagIsolation(t *testing.T) {
	f := createFixture(t)
	n := lookup(t, f.dir, "note.txt")
	for _, k := range []string{"user.idroid.mode", "user.idroid.owner", "user.idroid.lastdocid", "user.idroid.bloblinks", "trusted.example", "security.selinux"} {
		if n.Setxattr(ctx, k, []byte("test"), 0) == 0 {
			t.Fatalf("accepted restricted attribute %q", k)
		}
	}
	for _, k := range []string{"user.idroid.docid", "user.idroid.flags"} {
		b := []byte{1, 0, 0, 0}
		must(t, n.Setxattr(ctx, k, b, 0))
		if _, e := unix.Getxattr(f.source+docs+"/note.txt", k, nil); e != syscall.ENODATA {
			t.Fatal("guest flags leaked to source")
		}
		buf := make([]byte, 32)
		size, e := n.Getxattr(ctx, k, buf)
		must(t, e)
		if !bytes.Equal(buf[:size], b) {
			t.Fatal("guest flags were lost")
		}
	}
}
func TestGuardedDetach(t *testing.T) {
	data := []byte("1223 51 0:123 / /run/user/1234/tux-abc/view rw,nosuid,nodev,noexec,relatime shared:5 - fuse.tuxlinux TuxintoshLinux-7123 rw,user_id=1234,group_id=1234\n")
	m := "/run/user/1234/tux-abc/view"
	name := "TuxintoshLinux-7123"
	if !mountedBy(data, m, name, 1234) {
		t.Fatal("did not recognize our FUSE filesystem")
	}
	if mountedBy(data, m, name, 123) || mountedBy(data, m+"/extra", name, 1234) || mountedBy(data, m, "TuxintoshLinux-712", 1234) ||
		mountedBy(append(data, data...), m, name, 1234) || mountedBy(bytes.Replace(data, []byte("fuse.tuxlinux"), []byte("fuse.other"), 1), m, name, 1234) ||
		mountedBy(bytes.Replace(data, []byte(" / "), []byte(" /other "), 1), m, name, 1234) {
		t.Fatal("matched another filesystem")
	}
	d := t.TempDir() + "/tux-test"
	must(t, os.Mkdir(d, 0700))
	if err := detachDead(d+"/view", os.Getpid()); err != syscall.EBUSY {
		t.Fatal("accepted a running process")
	}
	if err := detachDead(d+"/non-bridge", 123); err != syscall.EINVAL {
		t.Fatal("accepted unrelated mount")
	}
}
func TestTrashCannotMoveProtectedDescendants(t *testing.T) {
	f := createFixture(t)
	trash := lookup(t, f.rootNode, ".Trashes")
	_, e := trash.Mkdir(ctx, "501", 0700, &fuse.EntryOut{})
	must(t, e)
	bin := lookup(t, trash, "501")
	for i, name := range []string{"Games", "SteamLibrary", "VoDka", "shader-cache", ".ssh", ".gnupg", ".codex", "Tuxintosh", "login.secret", "auth_tokens.json"} {
		folder := string(rune('a'+i)) + "-folder"
		protected := path.Join(f.source, docs, folder, "other", "nested", name)
		must(t, os.MkdirAll(protected, 0700))
		if f.dir.Rename(ctx, folder, bin, "discard", 0) == 0 {
			t.Fatal("moved protected subtree into trash")
		}
		if f.dir.Rename(ctx, folder, f.dir, "relocated", 0) == 0 {
			t.Fatal("renamed protected subtree")
		}
		if _, err := os.Lstat(protected); err != nil {
			t.Fatal("source unexpectedly changed")
		}
	}
	must(t, os.MkdirAll(f.source+docs+"/ordinary/subdirectory", 0700))
	must(t, f.dir.Rename(ctx, "ordinary", bin, "discard", 0))
	must(t, bin.Rename(ctx, "discard", f.dir, "recovered", 0))
	if _, err := os.Stat(f.source + docs + "/recovered/subdirectory"); err != nil {
		t.Fatal("restore ordinary folder", err)
	}
}

func TestLinkResolutionAndFolderRestore(t *testing.T) {
	f := createFixture(t)
	p := f.source + docs + "/normal"
	must(t, os.MkdirAll(p+"/real/sub", 0700))
	must(t, os.WriteFile(p+"/real/local", []byte("file"), 0640))
	must(t, os.Symlink("real/sub", p+"/alias"))
	must(t, os.Symlink("../note.txt", p+"/external"))
	dir := lookup(t, f.dir, "normal")
	_, e := dir.Symlink(ctx, "alias/../local", "reference", &fuse.EntryOut{})
	must(t, e)
	link, err := os.Readlink(p + "/reference")
	must(t, err)
	if link != "real/local" {
		t.Fatal("collapsed parent before following link", link)
	}
	trash := lookup(t, f.rootNode, ".Trashes")
	_, e = trash.Mkdir(ctx, "501", 0700, &fuse.EntryOut{})
	must(t, e)
	bin := lookup(t, trash, "501")
	must(t, f.dir.Rename(ctx, "normal", bin, "normal", 0))
	if _, err := f.describe("/.Trashes/501/normal/reference"); err == nil {
		t.Fatal("resolved a host action in private trash")
	}
	tr := lookup(t, bin, "normal", "reference")
	target, e := tr.Readlink(ctx)
	must(t, e)
	if string(target) != "real/local" {
		t.Fatal("relative link inside trash lost")
	}
	must(t, bin.Rename(ctx, "normal", f.dir, "normal", 0))
	info, err := f.describe(docs + "/normal/external")
	must(t, err)
	if info.Path != f.source+docs+"/note.txt" {
		t.Fatal("relative link after restore lost")
	}
}

func TestSiblingChecks(t *testing.T) {
	f := createFixture(t)
	// Same folded parent as an earlier lookup must still respect case-sensitive
	// exclusions, case-sensitive home ownership and leaf-specific policy.
	for _, check := range []struct {
		p    string
		want bool
	}{
		{docs + "/note.txt", true},
		{docs + "/.env", false},
		{docs + "/excluded", false},
		{docs + "/Excluded/report", true},
		{docs + "/excluded/report", false},
		{docs + "/public", true},
		{docs + "/public/auth/readme", false},
		{docs + "/public/authorship", true},
		{docs + "/public/../auth", false},
		{"/home/DEMO/Documents/public", false},
		{"/etc/hosts", true},
		{"/etc/SUDOERS", false},
		{"/usr/share/Kit/title", true},
		{"/usr/share/kit/.SSH/id", false},
		{"/usr/share/kit/title", true},
	} {
		if f.allowed(check.p) != check.want {
			t.Errorf("unexpected policy for %q", check.p)
		}
	}

	// Warming sibling checks must never cache file identity, permissions,
	// link count, or the absence of a link at the destination.
	assertLookup := func(want bool) {
		t.Helper()
		_, e := f.dir.Lookup(ctx, "note.txt", &fuse.EntryOut{})
		if (e == 0) != want {
			t.Fatalf("visibility after host change, want %v, got %v", want, e)
		}
	}
	assertLookup(true)
	other := f.source + docs + "/second"
	must(t, os.Link(f.source+docs+"/note.txt", other))
	assertLookup(false)
	must(t, os.Remove(other))
	assertLookup(true)
}
