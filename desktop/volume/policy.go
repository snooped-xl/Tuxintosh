// SPDX-License-Identifier: GPL-3.0-or-later
// Linux volume paths are absolute relative to the projection, not to the
// process. Reject questionable paths instead of "repairing" them.
package main

import (
	"os"
	"path"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"unicode/utf8"

	"golang.org/x/sys/unix"
)

type volume struct {
	source, home string
	excluded     []string
	root, state  int
	events       *notifier
}

func within(p, base string) bool {
	return base == "/" || p == base || strings.HasPrefix(p, base+"/")
}
func validPath(p string) bool {
	return strings.HasPrefix(p, "/") && len(p) < 4096 && utf8.ValidString(p) && path.Clean(p) == p && !strings.ContainsAny(p, "\x00\r\n")
}
func validName(name string) bool {
	return name != "" && name != "." && name != ".." && !strings.Contains(name, "/") && validPath("/"+name)
}

var maskedRoots = []string{
	"/boot", "/cdrom", "/dev", "/efi", "/lost+found", "/media", "/mnt", "/net", "/proc",
	"/recovery", "/root", "/run", "/snap", "/srv", "/sys", "/tmp", "/var", "/volumes",
	"/etc/shadow", "/etc/shadow-", "/etc/gshadow", "/etc/gshadow-", "/etc/ssh",
	"/etc/ssl/private", "/etc/networkmanager/system-connections", "/etc/security",
	"/etc/passwd", "/etc/passwd-", "/etc/machine-id", "/etc/krb5.keytab", "/etc/sudoers", "/etc/sudoers.d", "/etc/pam.d", "/etc/wireguard", "/etc/openvpn", "/etc/credstore", "/etc/credstore.encrypted",
	"/.snapshots", "/swapfile", "/swap.img",
}
var privateNames = func() map[string]bool {
	m := map[string]bool{}
	for _, k := range strings.Fields(`
        .local .config .cache .var .mozilla .pki .gnupg .ssh .gnome .dbus .keyring
        .keyrings .password-store .secrets .git-credentials .gitconfig .netrc
        .aws .gcloud .azure .kube .docker .terraform.d .npmrc .pypirc .cargo
        .bash_history .zsh_history .python_history .lesshst .wget-hsts .mysql_history
        .zshrc .zshenv .bashrc .bash_aliases .bash_profile .profile .pam_environment .xsession .xinitrc .envrc .direnv .zprofile .rhosts
        .xauthority .iceauthority .thunderbird .signal .zoom .discord .bitwarden
        .codex codex .claude .cursor .vscode .opencode .agents .codex-attachments .copilot
        .env .vault .git .hg .svn .steam .wine .lutris .bottles .heroic .games
        .fseventsd .spotlight-v100 .documentrevisions-v100 .temporaryitems .trash
        secrets keyrings credentials passwords vault vaults wallet wallets auth.json tokens.json login.keychain-db .authinfo .pass .keepass .ansible .npm .yarnrc .gradle .m2 .nvm .session .sessions .agent .1password .localstate agent.sock
        cookies cookies.sqlite logins.json id_rsa id_dsa id_ed25519 id_ecdsa
        games gaming game saves savegames videogames pfx wine wineprefix wineprefixes shadercache
        compatdata dxvk vkd3d lutris heroic bottles gamemode wine-staging battlenet battlenetlauncher appdata
        drive_c dosdevices prefix proton prefixes windows programdata
        `) {
		m[k] = true
	}
	for _, k := range []string{"saved games", "linux games", "game library", "windows games", "program files", "program files (x86)", "my games", "game saves", "shader cache", "battle.net", "epic games", "gog games", "minecraft", "login data", "local state"} {
		m[k] = true
	}
	return m
}()

func blockedName(s string) bool {
	if privateNames[s] || strings.HasPrefix(s, ".env.") || strings.HasPrefix(s, ".wine") ||
		strings.HasPrefix(s, ".steam") || strings.HasPrefix(s, ".trash-") || strings.HasPrefix(s, ".go-fuse") {
		return true
	}
	for _, token := range strings.FieldsFunc(s, func(c rune) bool { return c == '.' || c == '_' || c == '-' || c == ' ' }) {
		switch token {
		case "password", "passwords", "passwd", "passphrase", "passphrases", "token", "tokens", "credential", "credentials", "secret", "secrets", "apikey", "apikeys", "oauth", "auth", "cookies":
			return true
		}
	}
	for _, v := range []string{"vodka", "steam", "tuxintosh", "apfelkern", "wineprefix", "wine-prefix", "shadercache", "shader_cache", "shader-cache", "nvidia-cache", "game saves", "dxvk-cache", "protonprefix", "password-store", "keychain", "1password"} {
		if strings.Contains(s, v) {
			return true
		}
	}
	for _, suffix := range []string{".p12", ".pfx", ".key", ".kdb", ".keystore", ".jks", ".secret", ".wallet", ".env", ".vdf", ".gpg", ".pgp", ".pem", ".kdbx", ".keyring", ".ovpn", ".save", ".sav", ".srm", ".dxvk-cache"} {
		if strings.HasSuffix(s, suffix) {
			return true
		}
	}
	return false
}

func (v *volume) allowed(p string) bool {
	if !validPath(p) {
		return false
	}
	if p == "/" {
		return true
	}
	if within(p, "/home") && p != "/home" && !within(p, v.home) {
		return false
	}
	for _, x := range v.excluded {
		if within(p, x) {
			return false
		}
	}
	folded := strings.ToLower(p)
	for _, x := range maskedRoots {
		if within(folded, x) {
			return false
		}
	}
	for _, name := range strings.Split(folded[1:], "/") {
		if blockedName(name) {
			return false
		}
	}
	return true
}

func (v *volume) mutable(p string) bool {
	if p == "/" || p == "/.Trashes" || within(v.home, p) {
		return false
	}
	for _, x := range v.excluded {
		if within(x, p) {
			return false
		}
	}
	return v.allowed(p)
}

func openVolume(source, home string, exclusions []string) (*volume, error) {
	if !validPath(source) || !validPath(home) || home == "/" {
		return nil, syscall.EINVAL
	}
	real, err := filepath.EvalSymlinks(source)
	if err != nil {
		return nil, err
	}
	if real != source {
		return nil, syscall.ELOOP
	}
	v := &volume{source: source, home: home, state: -1, root: -1}
	for _, x := range append(exclusions, path.Join(home, "Documents/Codex")) {
		if !validPath(x) || x == "/" {
			return nil, syscall.EINVAL
		}
		v.excluded = append(v.excluded, x)
	}
	v.root, err = unix.Open(source, unix.O_PATH|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
	if err != nil {
		return nil, err
	}
	// Enforce the same kernel capability on every path. No fallback to a
	// string-based check on older kernels or inaccessible filesystems.
	p, err := v.pin("/")
	if err != nil {
		v.close()
		return nil, err
	}
	p.close()
	return v, nil
}
func (v *volume) close() {
	if v.events != nil {
		v.events.close()
	}
	if v.state >= 0 {
		unix.Close(v.state)
	}
	if v.root >= 0 {
		unix.Close(v.root)
	}
}

type pinned struct {
	fd int
	st syscall.Stat_t
}

func (p *pinned) close()       { unix.Close(p.fd) }
func (p *pinned) proc() string { return "/proc/self/fd/" + strconv.Itoa(p.fd) }
func (p *pinned) kind() uint32 { return p.st.Mode & unix.S_IFMT }
func (p *pinned) reopen(flags int) (int, error) {
	if p.kind() != unix.S_IFREG && p.kind() != unix.S_IFDIR {
		return -1, syscall.ELOOP
	}
	return unix.Open(p.proc(), flags|unix.O_CLOEXEC, 0)
}

const resolveFlags = unix.RESOLVE_BENEATH | unix.RESOLVE_NO_SYMLINKS | unix.RESOLVE_NO_MAGICLINKS | unix.RESOLVE_NO_XDEV

func pinAt(root int, name string) (*pinned, error) {
	fd, err := unix.Openat2(root, name, &unix.OpenHow{Flags: unix.O_PATH | unix.O_NOFOLLOW | unix.O_CLOEXEC, Resolve: resolveFlags})
	if err != nil {
		return nil, err
	}
	o := &pinned{fd: fd}
	if err = syscall.Fstat(fd, &o.st); err != nil {
		o.close()
		return nil, err
	}
	switch o.kind() {
	case unix.S_IFDIR, unix.S_IFREG, unix.S_IFLNK:
		return o, nil
	}
	o.close()
	return nil, syscall.ENOENT
}

func (v *volume) pin(p string) (*pinned, error) {
	if !v.allowed(p) {
		return nil, syscall.ENOENT
	}
	base, name, err := v.location(p)
	if err != nil {
		return nil, err
	}
	o, err := pinAt(base, name)
	if err != nil {
		return nil, err
	}
	// A second hard link could otherwise give a restricted file a public name.
	if o.restrictedLink(p, v.home) {
		o.close()
		return nil, syscall.ENOENT
	}
	return o, nil
}

// Follow only policy-checked, pinned links. Never let the kernel follow a
// guest-supplied host symlink, including during an open-for-write.
func (v *volume) resolve(p string) (string, *pinned, error) {
	if !v.allowed(p) || internal(p) {
		return "", nil, syscall.ENOENT
	}
	return v.walk("/", p, false)
}

// Inspect every component of a link before processing "..". A guest-visible
// link inside Trash may reference its own directory. A host action never
// receives a path to the metadata store.
func (v *volume) walk(cur, raw string, allowTrash bool) (string, *pinned, error) {
	if !v.allowed(cur) || raw == "" || strings.ContainsAny(raw, "\x00\n\r") || len(raw) >= 4096 {
		return "", nil, syscall.EINVAL
	}
	if strings.HasPrefix(raw, "/") {
		cur = "/"
	}
	pending := strings.Split(raw, "/")
	links := 0
	for len(pending) > 0 {
		part := pending[0]
		pending = pending[1:]
		switch part {
		case "..":
			if cur == "/" {
				return "", nil, syscall.EXDEV
			}
			cur = path.Dir(cur)
			continue
		case "", ".":
			continue
		}
		next := path.Join(cur, part)
		if sidecar(part) || (!allowTrash && within(next, "/.Trashes")) {
			return "", nil, syscall.ENOENT
		}
		o, err := v.pin(next)
		if err != nil {
			return "", nil, err
		}
		if o.kind() == unix.S_IFLNK {
			links++
			if links > 40 {
				o.close()
				return "", nil, syscall.ELOOP
			}
			buf := make([]byte, 4096)
			n, err := unix.Readlinkat(o.fd, "", buf)
			o.close()
			if err != nil {
				return "", nil, err
			}
			if n == len(buf) {
				return "", nil, syscall.ENAMETOOLONG
			}
			raw := string(buf[:n])
			// Don't lexically collapse ".." through an unresolved symlink.
			if strings.HasPrefix(raw, "/") {
				cur = "/"
			}
			pending = append(strings.Split(raw, "/"), pending...)
			continue
		}
		if len(pending) == 0 {
			return next, o, nil
		}
		if o.kind() != unix.S_IFDIR {
			o.close()
			return "", nil, syscall.ENOTDIR
		}
		o.close()
		cur = next
	}
	o, err := v.pin(cur)
	return cur, o, err
}

func (o *pinned) restrictedLink(p, home string) bool {
	return o.kind() == unix.S_IFREG && o.st.Nlink > 1 && (o.st.Uid == uint32(os.Getuid()) || within(p, home) || within(p, "/.Trashes"))
}
