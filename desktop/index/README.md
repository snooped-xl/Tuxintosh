# Linux files in Apple Spotlight

The host service watches a filtered Linux volume and prepares changes for a headless macOS indexer. The guest publishes those changes through Core Spotlight. The service never draws a search panel, replaces the Mac shortcut, opens files or modifies Apple's private metadata databases. A successful host export alone does not prove a result appears in Apple's UI.

## Scope and privacy

- Names include visible system folders. Content extraction is restricted to ordinary documents beneath the projected home. Hidden files, private subtrees, protected games, links and index opt-out markers are skipped. The volume's policy applies first.
- Supported sources include text and source files, DOCX, PPTX, XLSX, ODT, ODS, ODP and searchable PDFs. A source may be at most 8 MiB. Local text processing reads up to 256 KiB of text and at most 48 PDF pages. The exported UTF-8 snippet is limited to 4,096 bytes after whitespace normalization. This does not scan image-only PDFs or guarantee matches beyond the snippet.
- Directory watches report changes. A startup pass and periodic scans reconcile missed updates. The service rechecks names and file identity before sending results. Changes to a path overwrite older queued versions.
- The private SQLite database contains filenames, local search tokens, compressed text snippets and a deletion history. Compression provides no encryption. Data stays local. The host removes its catalog when indexing is disabled. The guest must also remove its dedicated Linux Core Spotlight domain.

## Host and guest contract

The launcher starts the service with the mounted projection, private state directory, guest IPC directory, projected home and private invalidation socket. It stops the service before detaching the volume. The production path checks the expected FUSE type and source. The test-only fixture mode requires an explicit marker.

The private exchange directory is `~/Library/Caches/Apfelkern/LinuxSearch` in the guest. All messages use UTF-8. Writers create temporary files and rename them into place. Permission modes are 0700 for the directory and 0600 for messages. The guest owns the persistent `enabled` setting and its own `TuxIndex-v1.json` cursor.

1. Use `enabled` containing `0` or `1`. A missing setting means on. A disabled service continues answering control requests while idle. It stops traversal, removes private catalog files and discards pending data replies. Re-enabling creates a new catalog epoch.
2. Write `sync-<id>.json` with a lowercase random canonical UUID. Begin with `{"v":1,"id":"<id>","epoch":"","after":0,"limit":128}`. The optional limit is an integer from 1 through 128.
3. Read and remove `batch-<id>.json`. Check `v`, `id`, `enabled`, `reset`, `more`, `indexing`, `epoch`, `after` and `items`. Replies are at most 192 KiB. Each item has `path` under `/Volumes/Linux` and either `deleted:true` or `dir`, `size`, `mtime` (Unix seconds) and `text`.
4. On `reset`, remove the Linux domain before applying the change set. If `enabled` is false, clear it and keep it empty. Persist the opaque epoch and integer cursor **only after every Apple operation succeeds**. On failure, replay from the previous cursor. Request another page while `more` is true. Poll while waiting for new changes.
5. Restart with an empty epoch if the guest catalog is lost. Normal restarts preserve the sequence. The host rotates the epoch after pruning 8,192 stale deletion records, forcing a clean resync for clients that might have missed a removal.

## Storage and checks

The SQLite database has a 4 GiB ceiling. At 3.5 GiB, new document bodies wait so that name updates and deletions have room. Temporary files and the write-ahead log use additional space. Files in newly created directories take priority over the background crawl.

Run `./check` and `../tests/check-space` on an ordinary Linux filesystem. After building the volume helper, `./check-feed`, `./check-changes` and `./check-volume` exercise disposable FUSE mounts with generated files. No guest session is needed.
