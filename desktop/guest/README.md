# Finder and Spotlight helpers

The Mac UI uses Apple's Spotlight panel and Finder. These guest components work with the host's filtered Linux volume, file action service and search feed. They target the Intel guest's standard `darwin` user, UID 501.

| Component | Purpose |
| --- | --- |
| `LinuxFiles.app` | Adds Finder Services for opening a terminal, copying a Linux path and inspecting files. Checks that targets belong to `/Volumes/Linux`. Shows the Linux indexing switch beside Spotlight. |
| `LinuxFinder.appex` | Bundled Finder Sync extension. Its direct menu may require approval or fail to appear. Use Finder's Services submenu when available. |
| `TuxIndex.app` | Maintains separate Mac and Linux Core Spotlight records. Handles opening and revealing eligible results. |
| `TuxMetadata` | Answers a subset of metadata queries for Spotlight, Finder and `mdfind` through the agent. Uses the guest's MetadataUtilities framework. |
| Disk image helpers | The optional [disk opener](../../guest/disk-opener/) supplies the Finder app and read-only command-line client. The installer expects both in the driver directory when enabled. |

## Build and registration

Run from the repository root. Use an Apple SDK with Intel support, its SDK settings and framework stubs, Clang and an LLVM Mach-O linker. Set `LD64` to the linker if it isn't in `$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin` or on PATH. Use a dedicated build directory.

```sh
export MACSDK=/path/to/MacOSX.sdk
desktop/guest/build "$PWD/build/metal/driver"
```

To install or repair these components independently, stop the desktop first. Back up the guest before upgrading it. The guest must already have been prepared by `fwprep`.

```sh
desktop/guest/install.py --root "$HOME/.local/share/Apfelkern/root" \
    --driver "$PWD/build/metal/driver"
```

The installer derives a job cache from the active guest cache and leaves the firmware backup untouched. It refuses to replace an existing metadata service or unknown files in a target bundle. Updates go through staged copies with rollback on errors. Re-running against an unchanged installation leaves the files in place. If a later firmware preparation regenerates the job cache, repeat registration after preparation.

The Linux application manager generates the login script that registers the Finder components and starts TuxIndex. This installer does not manage login preferences or Finder favorites. To pin Linux, open `/Volumes` in Finder and drag Linux to Favorites.

## Search scope

The Mac scan covers Applications, System Applications and the current user's Applications, Desktop, Documents and Downloads. It limits a pass to 40,000 entries, 2,048 directories and 14 levels. The host sends eligible Linux records in batches with up to 4,096 UTF-8 bytes of text per document. Turning Linux indexing off removes its donated items. Registered Linux apps are separate LaunchServices applications.

Queries support a subset of filename, text and scope predicates. Changes can require a new query. To recover from stale result selection after a handoff, the agent can request a restart of the hidden Spotlight UI. It checks process identity and window visibility first.

## Offline checks

```sh
python3 -B desktop/guest/test_install.py
mkdir -p build/tests
clang -std=c11 -Wall -Wextra -Werror desktop/guest/spotlight/RulesTest.c -o build/tests/feed-rules
build/tests/feed-rules
```

The installer tests use synthetic files in temporary directories. They check registration, conflict handling, repeat installation, upgrades and rollback. The C checks cover projected paths, search preferences and feed cursors. These tests do not start macOS or establish end-to-end search behavior.
