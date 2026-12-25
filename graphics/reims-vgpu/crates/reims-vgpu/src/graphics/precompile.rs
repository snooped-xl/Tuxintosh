// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later

//! Pipelines compiled ahead of their first use. With `REIMS_VGPU_PRECOMPILE` naming a directory,
//! each render or compute create the guest makes is kept there as an entry (the create with its
//! ids zeroed and its libraries' content keys) and each library's bytes once, by key. A `force`
//! file there makes the host make every entry again in the background
//! (`GraphicsControl::precompile`), so the store and the driver's cache are warm before the guest
//! asks; `stop` ends that early. `progress` says how far it got.
//!
//! An entry is `MAGIC`, the form's length (u32), the form, the library count (u32), each library's
//! offset (u32) and key, then the first time it was seen (u64, milliseconds since the host
//! started), which its name, the SHA-256 of the bytes before it, leaves out.
//!
//! One writer thread owns the directory's contents: it writes what the host keeps, counts the
//! bytes, and prunes ([`prune`]) at its start, whenever a write takes the directory past
//! [`CAP_BYTES`], and when the replay asks. Each file a prune removes leaves the index the
//! recording consults under the same lock, so a library or create removed is sent again the next
//! time it is seen; and every first sighting of a create in a run carries its bytes, so the writer
//! makes again an entry removed while it was on its way.

use std::collections::{HashMap, HashSet};
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::mpsc::{Sender, channel};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{Duration, Instant, SystemTime};

use reims_vgpu_graphics::wire::RGFX_CONTEXT_OBJ_ID_SHIFT;
use sha2::{Digest, Sha256};

use super::decode::LibraryKey;

pub(crate) const ENV_VAR: &str = "REIMS_VGPU_PRECOMPILE";

/// The context the replay's objects live in, which no guest process is given.
pub(crate) const CONTEXT: u32 = (1 << (64 - RGFX_CONTEXT_OBJ_ID_SHIFT)) - 1;

const MAGIC: &[u8; 8] = b"RVGPC001";
const CAP_BYTES: u64 = 128 << 20;
const KEEP_BYTES: u64 = 96 << 20;
const LIMITS: Limits = Limits {
    cap: CAP_BYTES,
    keep: KEEP_BYTES,
    in_flight: 16 << 20,
};
const UNUSED_BLOB_AGE: Duration = Duration::from_secs(7 * 24 * 3600);
/// How long a blob no entry names yet may be left alone under pressure: its library was made for
/// a create whose compile, and so whose entry, may still be on its way. At most
/// [`Limits::in_flight`] bytes of them are.
const IN_FLIGHT: Duration = Duration::from_secs(10 * 60);

pub(crate) type Hash = [u8; 32];

/// How much the directory may hold before a prune, and how much a prune leaves.
#[derive(Clone, Copy)]
struct Limits {
    cap: u64,
    keep: u64,
    /// How many bytes of the youngest blobs no entry names a prune under pressure leaves
    /// ([`IN_FLIGHT`]); well under `keep`, so a prune always gets down to it.
    in_flight: u64,
}

pub(crate) struct Entry {
    pub(crate) hash: Hash,
    pub(crate) form: Vec<u8>,
    pub(crate) libraries: Vec<(u32, LibraryKey)>,
    first_seen: u64,
}

pub(crate) enum Request {
    Force,
    Stop,
}

enum Write {
    Blob(LibraryKey, Vec<u8>),
    /// A create's first sighting this run: refreshed where its entry is on disk, else written.
    Entry {
        hash: Hash,
        bytes: Vec<u8>,
        keys: Vec<LibraryKey>,
    },
    Prune,
}

struct Store {
    dir: PathBuf,
    started: Instant,
    quarantined: HashSet<Hash>,
    index: Arc<Mutex<Index>>,
    writes: Sender<Write>,
}

/// What the recording consults to send each create and library once: the creates seen this run,
/// and the libraries whose bytes are kept (or queued to be).
#[derive(Default)]
struct Index {
    seen: HashSet<Hash>,
    blobs: HashSet<LibraryKey>,
}

/// Removes entry `hash` from the disk and the index together, so a sighting is never taken as
/// kept once its file is going.
fn remove_entry(dir: &Path, index: &Mutex<Index>, hash: &Hash) {
    let mut index = lock(index);
    index.seen.remove(hash);
    let _ = fs::remove_file(entry_path(dir, hash));
}

/// Removes blob `key` from the disk and the index together: the next make of its library sends
/// its bytes again.
fn remove_blob(dir: &Path, index: &Mutex<Index>, key: &LibraryKey) {
    let mut index = lock(index);
    index.blobs.remove(key);
    let _ = fs::remove_file(dir.join("blobs").join(hex(key)));
}

fn lock(index: &Mutex<Index>) -> std::sync::MutexGuard<'_, Index> {
    index.lock().unwrap_or_else(|p| p.into_inner())
}

static STORE: OnceLock<Option<Store>> = OnceLock::new();

fn store() -> Option<&'static Store> {
    STORE
        .get_or_init(|| open(PathBuf::from(std::env::var_os(ENV_VAR)?)))
        .as_ref()
}

/// Whether the host keeps entries.
pub(crate) fn on() -> bool {
    store().is_some()
}

fn open(dir: PathBuf) -> Option<Store> {
    fs::create_dir_all(dir.join("entries")).ok()?;
    fs::create_dir_all(dir.join("blobs")).ok()?;
    let mut quarantined: HashSet<Hash> = fs::read_to_string(dir.join("quarantine"))
        .unwrap_or_default()
        .lines()
        .filter_map(unhex)
        .collect();
    // A replay that ended the process inside an entry left its name: never make it again.
    if let Some(hash) = fs::read_to_string(dir.join("current"))
        .ok()
        .as_deref()
        .and_then(unhex)
    {
        quarantined.insert(hash);
        let _ = fs::remove_file(entry_path(&dir, &hash));
        let list: String = quarantined.iter().map(|h| hex(h) + "\n").collect();
        let _ = write_whole(&dir.join("quarantine"), list.as_bytes());
        let _ = fs::remove_file(dir.join("current"));
        log::warn!(target: "reims_vgpu::graphics", "precompile: entry {} ended the host, quarantined", hex(&hash));
    }
    let index = Arc::new(Mutex::new(Index {
        seen: HashSet::new(),
        blobs: names(&dir.join("blobs")),
    }));
    let (writes, queue) = channel::<Write>();
    let (at, writer_index) = (dir.clone(), Arc::clone(&index));
    std::thread::Builder::new()
        .name("reims-vgpu.precompile-w".into())
        .spawn(move || write_all(&at, &writer_index, queue, LIMITS))
        .ok()?;
    Some(Store {
        dir,
        started: Instant::now(),
        quarantined,
        index,
        writes,
    })
}

/// The writer: prunes, then carries out each write, counting what the directory holds and
/// pruning again whenever a write takes it past [`CAP_BYTES`].
fn write_all(
    dir: &Path,
    index: &Mutex<Index>,
    queue: std::sync::mpsc::Receiver<Write>,
    limits: Limits,
) {
    let prune_here = |index: &Mutex<Index>| prune(dir, limits, index);
    let mut total = prune_here(index);
    for write in queue {
        match write {
            Write::Blob(key, bytes) => {
                let path = dir.join("blobs").join(hex(&key));
                let had = fs::metadata(&path).map_or(0, |m| m.len());
                if write_whole(&path, &bytes).is_ok() {
                    total = (total + bytes.len() as u64).saturating_sub(had);
                } else {
                    lock(index).blobs.remove(&key);
                }
            }
            Write::Entry { hash, bytes, keys } => {
                let path = entry_path(dir, &hash);
                let touched = fs::File::options()
                    .append(true)
                    .open(&path)
                    .and_then(|f| f.set_modified(SystemTime::now()));
                // Not on disk (new, or removed since it was seen): written, where every library
                // it names has its bytes kept; else it is sent again at its next sighting.
                let blobs_kept = || {
                    keys.iter()
                        .all(|k| dir.join("blobs").join(hex(k)).is_file())
                };
                if touched.is_err() {
                    if blobs_kept() && write_whole(&path, &bytes).is_ok() {
                        total += bytes.len() as u64;
                    } else {
                        lock(index).seen.remove(&hash);
                    }
                }
            }
            Write::Prune => total = prune_here(index),
        }
        if total > limits.cap {
            total = prune_here(index);
        }
    }
}

/// Keeps the bytes of the library made under `key`, once.
pub(crate) fn note_library(key: LibraryKey, bytes: &[u8]) {
    let Some(store) = store() else { return };
    if lock(&store.index).blobs.insert(key) {
        let _ = store.writes.send(Write::Blob(key, bytes.to_vec()));
    }
}

/// Keeps a create's form and libraries ([`super::decode::precompile_form`]).
pub(crate) fn note_pipeline(form: &[u8], libraries: &[(u32, LibraryKey)]) {
    let Some(store) = store() else { return };
    let mut bytes = Vec::with_capacity(form.len() + 48 + libraries.len() * 36);
    bytes.extend_from_slice(MAGIC);
    bytes.extend_from_slice(&(form.len() as u32).to_le_bytes());
    bytes.extend_from_slice(form);
    bytes.extend_from_slice(&(libraries.len() as u32).to_le_bytes());
    for (at, key) in libraries {
        bytes.extend_from_slice(&at.to_le_bytes());
        bytes.extend_from_slice(key);
    }
    let hash: Hash = Sha256::digest(&bytes).into();
    if store.quarantined.contains(&hash) {
        return;
    }
    if !lock(&store.index).seen.insert(hash) {
        return;
    }
    let ms = store.started.elapsed().as_millis() as u64;
    bytes.extend_from_slice(&ms.to_le_bytes());
    let keys = libraries.iter().map(|(_, key)| *key).collect();
    let _ = store.writes.send(Write::Entry { hash, bytes, keys });
}

/// Every entry kept, the first seen first.
pub(crate) fn entries() -> Vec<Entry> {
    let Some(store) = store() else {
        return Vec::new();
    };
    let mut out: Vec<Entry> = names(&store.dir.join("entries"))
        .into_iter()
        .filter(|h| !store.quarantined.contains(h))
        .filter_map(|h| parse(h, &fs::read(entry_path(&store.dir, &h)).ok()?))
        .collect();
    out.sort_by_key(|e| e.first_seen);
    out
}

fn parse(hash: Hash, bytes: &[u8]) -> Option<Entry> {
    let body = bytes.get(..bytes.len().checked_sub(8)?)?;
    if body.get(..8)? != MAGIC || <Hash>::from(Sha256::digest(body)) != hash {
        return None;
    }
    let u32_at = |at: usize| Some(u32::from_le_bytes(body.get(at..at + 4)?.try_into().ok()?));
    let form_len = u32_at(8)? as usize;
    let form = body.get(12..12 + form_len)?.to_vec();
    let mut at = 12 + form_len;
    let count = u32_at(at)? as usize;
    at += 4;
    let mut libraries = Vec::with_capacity(count);
    for _ in 0..count {
        libraries.push((u32_at(at)?, body.get(at + 4..at + 36)?.try_into().ok()?));
        at += 36;
    }
    if at != body.len() {
        return None;
    }
    let first_seen = u64::from_le_bytes(bytes[body.len()..].try_into().ok()?);
    Some(Entry {
        hash,
        form,
        libraries,
        first_seen,
    })
}

pub(crate) fn blob(key: &LibraryKey) -> Option<Vec<u8>> {
    fs::read(store()?.dir.join("blobs").join(hex(key))).ok()
}

/// Marks `hash` as being made, or nothing (`None`) as being made.
pub(crate) fn making(hash: Option<&Hash>) {
    let Some(store) = store() else { return };
    let path = store.dir.join("current");
    let _ = match hash {
        Some(hash) => write_whole(&path, hex(hash).as_bytes()),
        None => fs::remove_file(path),
    };
}

pub(crate) fn remove(hash: &Hash) {
    if let Some(store) = store() {
        remove_entry(&store.dir, &store.index, hash);
    }
}

/// The app's `force` or `stop`, taken.
pub(crate) fn take_request() -> Option<Request> {
    let dir = &store()?.dir;
    if fs::remove_file(dir.join("stop")).is_ok() {
        return Some(Request::Stop);
    }
    fs::remove_file(dir.join("force"))
        .ok()
        .map(|_| Request::Force)
}

pub(crate) fn progress(state: &str, done: usize, total: usize, skipped: usize) {
    if let Some(store) = store() {
        let line = format!("{state} {done} {total} {skipped}\n");
        let _ = write_whole(&store.dir.join("progress"), line.as_bytes());
    }
}

/// Asks the writer to prune, after what it has queued.
pub(crate) fn prune_now() {
    if let Some(store) = store() {
        let _ = store.writes.send(Write::Prune);
    }
}

/// Removes blobs no entry names that were not used for a week. Then, while the directory holds
/// more than `limits.cap` ([`CAP_BYTES`]), down to `limits.keep` ([`KEEP_BYTES`]): the other
/// blobs no entry names, the oldest first, but for the youngest of those younger than
/// [`IN_FLIGHT`] up to `limits.in_flight` bytes; then the least recently used entries with the
/// blobs only they named. Each removal leaves `index` with its file ([`remove_entry`],
/// [`remove_blob`]). What the directory holds after it.
fn prune(dir: &Path, limits: Limits, index: &Mutex<Index>) -> u64 {
    let mut entries: Vec<(Hash, u64, SystemTime, Vec<LibraryKey>)> = names(&dir.join("entries"))
        .into_iter()
        .filter_map(|h| {
            let path = entry_path(dir, &h);
            let meta = fs::metadata(&path).ok()?;
            let Some(entry) = fs::read(&path).ok().and_then(|b| parse(h, &b)) else {
                remove_entry(dir, index, &h);
                return None;
            };
            let keys = entry.libraries.iter().map(|(_, k)| *k).collect();
            Some((h, meta.len(), meta.modified().ok()?, keys))
        })
        .collect();
    let mut blob_sizes: HashMap<LibraryKey, (u64, SystemTime)> = HashMap::new();
    for key in names(&dir.join("blobs")) {
        if let Ok(meta) = fs::metadata(dir.join("blobs").join(hex(&key))) {
            blob_sizes.insert(
                key,
                (
                    meta.len(),
                    meta.modified().unwrap_or(SystemTime::UNIX_EPOCH),
                ),
            );
        }
    }
    let mut uses: HashMap<LibraryKey, usize> = HashMap::new();
    for (_, _, _, keys) in &entries {
        for key in keys.iter().collect::<HashSet<_>>() {
            *uses.entry(*key).or_default() += 1;
        }
    }
    let now = SystemTime::now();
    let mut total: u64 = entries.iter().map(|e| e.1).sum();
    let mut unused: Vec<(SystemTime, LibraryKey, u64)> = Vec::new();
    for (key, (size, modified)) in &blob_sizes {
        let old = now
            .duration_since(*modified)
            .is_ok_and(|age| age > UNUSED_BLOB_AGE);
        if uses.contains_key(key) {
            total += size;
        } else if old {
            remove_blob(dir, index, key);
        } else {
            total += size;
            unused.push((*modified, *key, *size));
        }
    }
    if total <= limits.cap {
        return total;
    }
    // The youngest first: those still in flight are left, up to their budget, and the rest go
    // the oldest first.
    unused.sort_by(|a, b| b.cmp(a));
    let mut left_in_flight = 0;
    let mut evictable: Vec<(LibraryKey, u64)> = Vec::new();
    for (modified, key, size) in unused {
        let young = now
            .duration_since(modified)
            .map_or(true, |age| age <= IN_FLIGHT);
        if young && left_in_flight + size <= limits.in_flight {
            left_in_flight += size;
        } else {
            evictable.push((key, size));
        }
    }
    for (key, size) in evictable.into_iter().rev() {
        if total <= limits.keep {
            break;
        }
        remove_blob(dir, index, &key);
        total -= size;
    }
    entries.sort_by_key(|e| e.2);
    for (hash, size, _, keys) in entries {
        if total <= limits.keep {
            break;
        }
        remove_entry(dir, index, &hash);
        total -= size;
        for key in keys.into_iter().collect::<HashSet<_>>() {
            let left = uses.get_mut(&key).map(|n| {
                *n -= 1;
                *n
            });
            if left == Some(0) {
                if let Some((size, _)) = blob_sizes.get(&key) {
                    remove_blob(dir, index, &key);
                    total -= size;
                }
            }
        }
    }
    total
}

fn entry_path(dir: &Path, hash: &Hash) -> PathBuf {
    dir.join("entries").join(hex(hash))
}

fn names(dir: &Path) -> HashSet<Hash> {
    fs::read_dir(dir)
        .into_iter()
        .flatten()
        .filter_map(|e| unhex(e.ok()?.file_name().to_str()?))
        .collect()
}

fn write_whole(path: &Path, bytes: &[u8]) -> std::io::Result<()> {
    let tmp = path.with_extension(format!("tmp{}", std::process::id()));
    fs::write(&tmp, bytes)?;
    fs::rename(&tmp, path)
}

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

fn unhex(text: &str) -> Option<Hash> {
    let text = text.trim();
    if text.len() != 64 {
        return None;
    }
    let mut out = [0; 32];
    for (i, byte) in out.iter_mut().enumerate() {
        *byte = u8::from_str_radix(text.get(i * 2..i * 2 + 2)?, 16).ok()?;
    }
    Some(out)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn an_entry_reads_back_and_its_name_leaves_the_time_out() {
        let libraries: Vec<(u32, LibraryKey)> = vec![(24, [7; 32]), (32, [9; 32])];
        let mut body = MAGIC.to_vec();
        body.extend_from_slice(&3u32.to_le_bytes());
        body.extend_from_slice(&[1, 2, 3]);
        body.extend_from_slice(&2u32.to_le_bytes());
        for (at, key) in &libraries {
            body.extend_from_slice(&at.to_le_bytes());
            body.extend_from_slice(key);
        }
        let hash: Hash = Sha256::digest(&body).into();
        let mut bytes = body.clone();
        bytes.extend_from_slice(&42u64.to_le_bytes());
        let entry = parse(hash, &bytes).expect("an entry");
        assert_eq!(entry.form, [1, 2, 3]);
        assert_eq!(entry.libraries, libraries);
        assert_eq!(entry.first_seen, 42);
        bytes[9] ^= 1;
        assert!(parse(hash, &bytes).is_none());
    }

    /// A fresh directory with `entries` and `blobs`, removed by the caller.
    fn scratch(name: &str) -> PathBuf {
        let dir =
            std::env::temp_dir().join(format!("rvg-precompile-{name}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(dir.join("entries")).unwrap();
        fs::create_dir_all(dir.join("blobs")).unwrap();
        dir
    }

    /// An entry's bytes, as [`note_pipeline`] writes them, and its name.
    fn entry_bytes(form: &[u8], libraries: &[(u32, LibraryKey)]) -> (Hash, Vec<u8>) {
        let mut bytes = MAGIC.to_vec();
        bytes.extend_from_slice(&(form.len() as u32).to_le_bytes());
        bytes.extend_from_slice(form);
        bytes.extend_from_slice(&(libraries.len() as u32).to_le_bytes());
        for (at, key) in libraries {
            bytes.extend_from_slice(&at.to_le_bytes());
            bytes.extend_from_slice(key);
        }
        let hash = Sha256::digest(&bytes).into();
        bytes.extend_from_slice(&0u64.to_le_bytes());
        (hash, bytes)
    }

    fn held(dir: &Path) -> u64 {
        ["entries", "blobs"]
            .iter()
            .flat_map(|sub| fs::read_dir(dir.join(sub)).unwrap())
            .map(|e| e.unwrap().metadata().unwrap().len())
            .sum()
    }

    fn aged(path: &Path, by: Duration) {
        let at = SystemTime::now() - by;
        (fs::File::options().append(true).open(path).unwrap())
            .set_modified(at)
            .unwrap();
    }

    /// A writer over `dir` with `limits`: its index, its queue, and the thread to join.
    fn writer(
        dir: &Path,
        limits: Limits,
    ) -> (
        Arc<Mutex<Index>>,
        Sender<Write>,
        std::thread::JoinHandle<()>,
    ) {
        let index = Arc::new(Mutex::new(Index::default()));
        let (writes, queue) = channel();
        let (at, writer_index) = (dir.to_path_buf(), Arc::clone(&index));
        let thread = std::thread::spawn(move || write_all(&at, &writer_index, queue, limits));
        (index, writes, thread)
    }

    #[test]
    fn a_long_recording_stays_under_the_cap_and_its_index_follows_the_disk() {
        let dir = scratch("sustained");
        let limits = Limits {
            cap: 16 << 10,
            keep: 12 << 10,
            in_flight: 1 << 10,
        };
        let (index, writes, thread) = writer(&dir, limits);
        for n in 0u32..200 {
            let key: LibraryKey = Sha256::digest(n.to_le_bytes()).into();
            lock(&index).blobs.insert(key);
            writes.send(Write::Blob(key, vec![n as u8; 300])).unwrap();
            let (hash, bytes) = entry_bytes(&[n as u8; 100], &[(24, key)]);
            lock(&index).seen.insert(hash);
            let keys = vec![key];
            writes.send(Write::Entry { hash, bytes, keys }).unwrap();
        }
        drop(writes);
        thread.join().unwrap();
        assert!(held(&dir) <= limits.cap, "{} bytes held", held(&dir));
        let index = lock(&index);
        assert_eq!(index.blobs, names(&dir.join("blobs")));
        assert!(
            names(&dir.join("entries"))
                .iter()
                .all(|h| index.seen.contains(h))
        );
        drop(index);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn blobs_no_entry_names_give_way_to_the_cap_but_one_in_flight() {
        let dir = scratch("unused");
        for n in 0u8..10 {
            let path = dir.join("blobs").join(hex(&[n; 32]));
            fs::write(&path, [n; 1000]).unwrap();
            aged(&path, Duration::from_secs(3600));
        }
        // One just made, whose create is still being compiled, stays.
        fs::write(dir.join("blobs").join(hex(&[0xff; 32])), [0; 500]).unwrap();
        let index = Mutex::new(Index::default());
        lock(&index).blobs = names(&dir.join("blobs"));
        let limits = Limits {
            cap: 4000,
            keep: 3000,
            in_flight: 1000,
        };
        let total = prune(&dir, limits, &index);
        assert!(held(&dir) <= limits.keep);
        assert_eq!(total, held(&dir));
        assert!(dir.join("blobs").join(hex(&[0xff; 32])).exists());
        assert_eq!(lock(&index).blobs, names(&dir.join("blobs")));
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn fresh_blobs_no_entry_names_cannot_hold_the_directory_past_the_cap() {
        let dir = scratch("fresh");
        for n in 0u8..20 {
            fs::write(dir.join("blobs").join(hex(&[n; 32])), [n; 1000]).unwrap();
        }
        // A kept create and its library, used an hour ago: older than every fresh blob.
        let (key, (hash, bytes)) = ([0xee; 32], entry_bytes(&[1; 100], &[(24, [0xee; 32])]));
        fs::write(dir.join("blobs").join(hex(&key)), [0; 200]).unwrap();
        fs::write(entry_path(&dir, &hash), &bytes).unwrap();
        aged(&entry_path(&dir, &hash), Duration::from_secs(3600));
        let index = Mutex::new(Index::default());
        let limits = Limits {
            cap: 4000,
            keep: 3000,
            in_flight: 1000,
        };
        let total = prune(&dir, limits, &index);
        assert!(held(&dir) <= limits.keep, "{} bytes held", held(&dir));
        assert_eq!(total, held(&dir));
        // The fresh blobs went before the create that is used.
        assert!(entry_path(&dir, &hash).exists());
        assert!(dir.join("blobs").join(hex(&key)).exists());
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_create_removed_on_its_way_is_written_again() {
        let dir = scratch("again");
        let key: LibraryKey = [3; 32];
        fs::write(dir.join("blobs").join(hex(&key)), [0; 64]).unwrap();
        let big = Limits {
            cap: 1 << 20,
            keep: 1 << 19,
            in_flight: 1 << 16,
        };
        let (index, writes, thread) = writer(&dir, big);
        let (hash, bytes) = entry_bytes(&[2; 40], &[(24, key)]);
        let (lost, lost_bytes) = entry_bytes(&[4; 40], &[(24, [9; 32])]);
        {
            let mut index = lock(&index);
            index.seen.insert(hash);
            index.seen.insert(lost);
        }
        // Seen, then removed by a prune before the writer got to it: the entry still carries
        // its bytes, so the writer makes it.
        remove_entry(&dir, &index, &hash);
        let keys = vec![key];
        let again = Write::Entry {
            hash,
            bytes: bytes.clone(),
            keys: keys.clone(),
        };
        writes.send(again).unwrap();
        // One whose library has no bytes kept is not written, and is sent again at its next
        // sighting.
        let lost_keys = vec![[9; 32]];
        writes
            .send(Write::Entry {
                hash: lost,
                bytes: lost_bytes,
                keys: lost_keys,
            })
            .unwrap();
        drop(writes);
        thread.join().unwrap();
        assert_eq!(fs::read(entry_path(&dir, &hash)).unwrap(), bytes);
        assert!(!entry_path(&dir, &lost).exists());
        assert!(!lock(&index).seen.contains(&lost));
        remove_blob(&dir, &index, &key);
        assert!(!lock(&index).blobs.contains(&key));
        assert!(!dir.join("blobs").join(hex(&key)).exists());
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn hex_round_trips() {
        let hash = [0xab; 32];
        assert_eq!(unhex(&hex(&hash)), Some(hash));
        assert_eq!(unhex("xyz"), None);
    }

    #[test]
    fn the_replay_context_is_the_last_one() {
        assert_eq!(CONTEXT, 0x00ff_ffff);
    }
}
