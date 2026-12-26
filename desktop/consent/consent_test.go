// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"context"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

func must(t *testing.T, err error) {
	t.Helper()
	if err != nil {
		t.Fatal(err)
	}
}
func mailbox(t *testing.T) (int, string) {
	t.Helper()
	d := t.TempDir() + "/inbox"
	must(t, os.Mkdir(d, 0700))
	must(t, unix.Setxattr(d, "user.idroid.owner", []byte{5, 0, 0, 0, 20, 0, 0, 0}, 0))
	fd, err := privateDir(d)
	must(t, err)
	t.Cleanup(func() { unix.Close(fd) })
	return fd, d
}
func nextRequest(t *testing.T, dir string) string {
	t.Helper()
	for i := 0; i < 100; i++ {
		items, err := os.ReadDir(dir)
		must(t, err)
		for _, item := range items {
			if !strings.HasSuffix(item.Name(), ".request") {
				continue
			}
			if !regexp.MustCompile(`^consent-[a-f0-9]{32}\.request$`).MatchString(item.Name()) {
				t.Fatal("bad request id")
			}
			p := filepath.Join(dir, item.Name())
			b, err := os.ReadFile(p)
			must(t, err)
			info, err := os.Lstat(p)
			must(t, err)
			var guest [8]byte
			_, err = unix.Getxattr(p, "user.idroid.owner", guest[:])
			must(t, err)
			if string(b) != "sudo-askpass-v1\n" || info.Mode() != 0600 || guest[0] != 5 {
				t.Fatal("unexpected notice content or mapping")
			}
			return p
		}
		time.Sleep(10 * time.Millisecond)
	}
	t.Fatal("notice missing")
	return ""
}

// Only fixed consent markers in a disposable directory. No sudo, GUI,
// password, agent, terminal, display connection or executable invocation.
func TestNoticeProtocol(t *testing.T) {
	for _, test := range []struct {
		label, text string
		ok          bool
	}{{"continue", "yes\n", true}, {"cancel", "no\n", false}, {"bad", "yes", false}, {"too long", "yes\nmore", false}, {"public", "yes\n", false}, {"link", "yes\n", false}, {"removed", "", false}, {"cancelled", "", false}} {
		t.Run(test.label, func(t *testing.T) {
			fd, d := mailbox(t)
			ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
			defer cancel()
			result := make(chan bool, 1)
			go func() { result <- consent(ctx, fd) }()
			p := nextRequest(t, d)
			reply := strings.TrimSuffix(p, ".request") + ".reply"
			switch test.label {
			case "removed":
				must(t, os.Remove(p))
			case "cancelled":
				cancel()
			case "link":
				target := t.TempDir() + "/decision"
				must(t, os.WriteFile(target, []byte(test.text), 0600))
				must(t, os.Symlink(target, reply))
			default:
				must(t, os.WriteFile(reply+".new", []byte(test.text), 0600))
				if test.label == "public" {
					must(t, os.Chmod(reply+".new", 0644))
				}
				must(t, os.Rename(reply+".new", reply))
			}
			if <-result != test.ok {
				t.Fatal("wrong consent outcome")
			}
			files, err := os.ReadDir(d)
			must(t, err)
			if len(files) != 0 {
				t.Fatal("stale consent files")
			}
		})
	}
}
func TestTimeout(t *testing.T) {
	fd, d := mailbox(t)
	ctx, cancel := context.WithTimeout(context.Background(), 130*time.Millisecond)
	defer cancel()
	if consent(ctx, fd) {
		t.Fatal("accepted expired request")
	}
	files, err := os.ReadDir(d)
	must(t, err)
	if len(files) != 0 {
		t.Fatal("stale request")
	}
}
func TestStrictPermissions(t *testing.T) {
	_, d := mailbox(t)
	must(t, os.Symlink(d, d+"-alias"))
	if _, err := privateDir(d + "-alias"); err == nil {
		t.Fatal("accepted symlink")
	}
	must(t, os.Chmod(d, 0755))
	if _, err := privateDir(d); err == nil {
		t.Fatal("accepted shared directory")
	}
}
func TestTrustAndDisplay(t *testing.T) {
	if !sudoStatus("Name:\tsudo\nUid:\t1001\t0\t0\t0\n", 1001) {
		t.Fatal("valid parent rejected")
	}
	for _, s := range []string{"Name: sudo\nUid: 1000 0 0 0\n", "Name: sudo\nUid: 1001 1001 1001 1001\n", "Name: ordinary\nUid: 1001 0 0 0\n"} {
		if sudoStatus(s, 1001) {
			t.Fatal("invalid parent accepted")
		}
	}
	for _, s := range []string{"Path askpass /usr/bin/ssh-askpass", "  Path\taskpass /usr/bin/foo", "@include conf.d"} {
		if !builtinAskpass(s) {
			t.Fatal("missed an existing configuration")
		}
	}
	if builtinAskpass("# Path askpass /usr/bin/foo") {
		t.Fatal("disabled config active")
	}
	for _, s := range []string{"../wayland-0", "/tmp/socket", "apfelkern-0", "wayland-0/x", "wayland-0\n"} {
		if waylandName.MatchString(s) {
			t.Fatal("unsafe display name")
		}
	}
	t.Setenv("SUDO_ASKPASS", "already-set")
	if eligible() {
		t.Fatal("replaced an existing app choice")
	}
	for _, v := range guiEnv(17, 1001) {
		if strings.Contains(v, "CONSENT") || strings.HasPrefix(v, "SUDO_") || strings.HasPrefix(v, "DISPLAY=") || strings.HasPrefix(v, "LD_") {
			t.Fatal("leaked caller environment")
		}
	}
}
func TestPinnedPackage(t *testing.T) {
	p := "gnome-ssh-askpass"
	if _, err := os.Stat(p); os.IsNotExist(err) {
		t.Skip("prepare-host-helper installs the verified private copy")
	}
	f, err := verifiedHelper(p)
	must(t, err)
	f.Close()
	data, err := os.ReadFile(p)
	must(t, err)
	data[len(data)/2] ^= 1
	altered := t.TempDir() + "/corrupt"
	must(t, os.WriteFile(altered, data, 0500))
	if _, err := verifiedHelper(altered); err == nil {
		t.Fatal("accepted modified executable")
	}
}
