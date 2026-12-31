# Linux volume for Finder

Run `../build-host` to compile `build/metal/bin/linux-volume` with Go 1.26, go-fuse v2 and x/sys. Runtime needs Linux with openat2 and faccessat2, FUSE 3, /dev/fuse and a normal, unprivileged desktop account. Launch once per session from the manager that will own its lifetime.

```sh
linux-volume serve --mount "$session/view" --state "$state/metadata" \
  --events "$session/fs-index.sock" --home "$HOME" --exclude /path/to/private/tree
linux-volume resolve --path /home/example/Documents/note.txt \
  --home "$HOME" --exclude /path/to/private/tree
```

The mount and metadata directories must already exist, be canonical, owned by the current user and mode 0700. The mount must be empty. The runtime directory containing the optional event socket must also be private. The metadata directory should persist, preferably below the already excluded `.local` tree. Use identical `--home`, repeatable `--exclude` and optional `--source` values in the path broker. Paths in policy, events and requests are absolute within the projection. Strip the guest volume prefix before resolving. Supply `--source /absolute/fixture --home /home/demo` for a disposable tree.

The server prints `READY` after the FUSE handshake. It stays foregrounded, exits when its parent goes away, and detaches on TERM, HUP or INT. Stop the indexer first. For a killed and reaped server, the manager can run `linux-volume detach --mount "$session/view" --pid "$server_pid"`. This only attempts a lazy detach of a matching dead daemon's FUSE mount below a private `tux-*/view` session directory. Never recursively delete a mountpoint.

## Boundaries

* Real Linux files are live. Reads and changes use the current Linux account. Linux controls permissions and ownership. The projection itself is mounted noexec, nodev, nosuid and without allow_other. A separate explicit Linux action can resolve the original file and recheck its capabilities.
* Masked paths include other mounts and users, devices, pseudo-filesystems, common game libraries, Wine prefixes, shader caches, project files, credential stores, private application profiles and session data. Ordinary dotfiles remain visible to Finder's hidden-file toggle. This is a path policy. New sensitive directories with unrelated names need explicit exclusions. It does not recognize arbitrary personal data by its contents.
* Lookups use pinned descriptors, validate every symlink hop and reject special files, traversal above the root, hidden targets, crossing a mount or creating hard links. User-owned multiply-linked regular files are hidden conservatively. Folder moves inspect their descendants before changing either endpoint. Opaque subtrees and foreign mounts prevent the move. Do not race changes to protected trees from host applications during moves.
* Finder Trash lives below `state/trash`. Keep it on the same filesystem as the source for atomic moves. Crossing filesystems or colliding during Trash/restore fails without replacing the destination. Do not delete this state when updating the app. Finder metadata and AppleDouble files live under `state/meta` and `state/attrs` with inode and birth time identities. They require a filesystem with birth times and user xattrs. Only file flags and legacy document IDs are accepted from the internal idroid attribute namespace. No virtual owner or mode reaches Linux.
* The optional local datagram socket receives a changed projected directory as raw UTF-8, or `/` on overflow. Only readable, already visited directories acquire watches, at most 16384. Events are best-effort. Continue periodic reconciliation. The socket never carries host event payloads.

The path broker returns JSON containing canonical path, file or directory kind, permission mode, uid, gid, backing mount noexec flag, device and inode numbers, size, mtime_ns and ctime_ns. This describes a snapshot. Re-open with no-follow and compare identity at the point of use. Private metadata and Trash cannot be resolved for Linux actions.

## Verification

`go test -race ./...` exercises the production Go handlers and private inotify socket on disposable fixture trees. The tests create no mounts and never index the real home. The separate launcher's disposable volume test covers the actual FUSE and guest boundary.

Run the repeatable file policy and directory benchmarks from this directory with `go test -run '^$' -bench . -benchmem -count 5 -cpu 1`. Each batch checks 512 synthetic names, including 32 hidden entries. Lookup and directory listing use real descriptors on a disposable directory without mounting FUSE. Use the same filesystem and Go version for both builds. These benchmarks measure handler costs. Check the complete desktop separately under load.
