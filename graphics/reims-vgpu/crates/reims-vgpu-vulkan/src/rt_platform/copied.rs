//! The rt platform's copies of host pages, the floor of an import of them (`super::buffer`'s
//! docs, "A copy at the refusal point"): pages that rt imports neither by their pointer nor as a
//! dma-buf of their files, and pages whose GPU writes are dropped, are imported as a copy
//! ([`import`]), a Shared block of rt's own that holds their bytes.
//!
//! - **The copy.** A Shared block rt takes for it (rt's `take_block`), the pages' bytes at its
//!   start and zeros past them to the block's end. A texture over a buffer in it lies in place
//!   where the device's linear image takes the texture, as over any Shared buffer of rt's, not in
//!   an image of its own that rt copies the buffer's bytes into at each submission that uses it,
//!   as over an import (rt's `Buffer::new_texture`). The device answers the pages, not the copy,
//!   as a buffer's `contents` and as the block's mapping (`super::buffer::KnownBlocks`).
//! - **The base.** For each copy of pages whose GPU writes reach them, the bytes the pages and
//!   the copy last agreed on, in the process's memory, for the 4 KiB chunks a use that can write
//!   the copy has reached. Its memory is taken whole as the copy is made, a word per 8 bytes of
//!   the pages, where a copy with no memory for it is refused, and written a chunk at a time: a
//!   chunk takes its base at the first commit whose use can write it, the pages' bytes that
//!   commit's compare read and wrote into the copy ("Copied in"), never the pages read again,
//!   which the guest may have written since, and keeps it until the copy goes. A chunk no such
//!   use has reached has none and needs none: no GPU work wrote it, so the copy holds the bytes
//!   the two sides last agreed on, and a sync compares the pages with the copy there. The words
//!   of a chunk with no base are never written or read: where the host backs a page at its first
//!   write, as Linux and macOS do, they take no memory unless the allocator gave them memory
//!   already written, and on Windows they count against the commit limit all the same
//!   ([`BASE_MOST_KIB_CODE`] counts the chunks given theirs). A copy of pages whose GPU writes
//!   are dropped has none.
//! - **Synced for the command buffers that use it** ([`Used`]), as Metal makes resident for a
//!   command buffer the resources its encoders set and those it declares, and no others: a
//!   buffer, a texture or a heap over the copy that an encoder sets (a buffer or texture bound, a
//!   blit's source or destination, an attachment of its pass, an index or tessellation factor
//!   buffer), or that it declares with `useResource:` or `useHeap:`, which Metal asks for a
//!   resource a shader reaches through an address (an argument buffer's). Each object over a copy
//!   holds it from its make, so a use costs one check; a command buffer that uses no copy syncs
//!   none. Each use notes whether it can write the copy: a buffer bound to a shader's slot, a
//!   blit's destination or fill, an attachment, a visibility result buffer, a heap, a texture of
//!   shader-write or atomic usage bound to a shader's slot and a resource declared for writing
//!   can; an index, indirect or tessellation factor buffer, a blit's source, another texture
//!   bound to a shader's slot and a resource declared for reading alone cannot.
//! - **By the bytes each use reaches** ([`Used::buffer_ranges`], [`Used::texture`]): each use of
//!   a buffer over the copy (the copy's own, a heap's in it, one pinned in it) notes the bytes it
//!   reaches from the buffer's offset in the copy's block, the copy's first byte being the
//!   block's. A blit's copy between buffers, a fill of a buffer, and a copy between a buffer and a
//!   texture whose rows and images of the texture's format say where its bytes lie
//!   (`super::blit`'s `buffer_image_ranges`) note the bytes they read or write. A buffer bound to
//!   a shader's slot, an index, indirect, tessellation factor or visibility result buffer, a
//!   synchronize of a buffer, a copy between a buffer and a texture of a combined depth and
//!   stencil format with no option, which names neither aspect's bytes, and a buffer declared
//!   with `useResource:` note every byte of the buffer. A texture over a buffer (bound, declared,
//!   an attachment, a blit's or a synchronize's), or a view of one, notes the bytes of the buffer
//!   it lies over (`RtTexture::over`), and every byte of the buffer where it is rt's texture over
//!   both planes of a surface (`RtTexture::is_two_plane`), whose bytes it names plane 0's of, or
//!   where it lies over none of them. A use of a Managed buffer with a device copy, or of a
//!   texture over one, notes the ranges named to it and not yet taken alone, but a synchronize
//!   ("Named to a device copy"). Metal asks no more: a command buffer's work reaches the
//!   resources its encoders set and those they declare, `useResource:` for a resource reached
//!   through an address ("must be called before encoding any dispatch commands which may access
//!   the resource through an argument buffer", the macOS 27.2 SDK's
//!   `MTLComputeCommandEncoder.h`), `useHeap:` for a heap's resources and a residency set for
//!   its members; a shader reaches another resource's bytes only through that resource's
//!   address, which makes the copy escaped (below), and no header names a byte past a buffer's
//!   length as the buffer's. Ranges round out to 4 KiB chunks and join where they touch, at most [`MAX_RANGES`] apart a
//!   copy and command buffer; a sync goes through each range's 4 KiB chunks alone ("Compared a
//!   chunk at a time"). Every other use reaches every byte, and syncs the whole of the copy: a
//!   heap over the copy, whose resources its work may reach through their addresses; a texture
//!   over a heap in it, or over a buffer that went; a range apart from [`MAX_RANGES`] others; and
//!   an escaped copy (below). A copy of pages whose GPU writes are dropped is written whole,
//!   whatever its uses reach, at a commit whose uses can write it as rt finds ("Refined by what
//!   rt's recorded commands actually write"), at each sync while such a command buffer is in
//!   flight and at the first after ("Writes dropped"), and one of unchanging pages whole again
//!   at each completion ("Unchanging pages").
//! - **Written on the CPU through rt** ([`before_cpu_write`], [`before_cpu_write_of_buffer`]): two
//!   writes put bytes in the copy, not the pages, outside any command buffer: `replaceRegion:` of
//!   a texture over a copy, and the bytes of a buffer made with them, not no-copy, that the device
//!   places at its pin in a copy's block (`super::buffer`'s `copy_in`). The chunks the object lies
//!   over are synced first as a commit's use that can write them syncs them, so each has its
//!   base, and the bytes written stay in the copy until a completion whose work can write them
//!   writes them into the pages.
//! - **Named to a device copy** ([`Pending`], [`modified`], [`made`]): a Managed buffer over a
//!   copy, on a GPU with memory of its own, has a device copy of rt's, which the GPU's work reads
//!   and writes in place of the copy: rt touches the copy for it only to fill the device copy from
//!   it and, at a synchronize, to copy the device copy into it (rt's `Buffer::shared_range`). rt
//!   fills the device copy at two points alone:
//!   - its first bytes, at the next commit of any command buffer after its make (rt's
//!     `Device::new_managed_buffer`). A copy made for the buffer holds the pages' bytes as it is
//!     made; over a copy made before it, which may hold older bytes there, they are copied in
//!     from the pages at the make, before rt hears of the buffer ([`made`]);
//!   - the ranges `didModifyRange:` named, at the first commit, on any queue, of a command buffer
//!     whose encoders name the buffer, with the bytes the copy holds as rt's copy runs (rt's
//!     `Buffer::did_modify_range`). Each range is copied in as it is named, before rt hears of it
//!     ([`modified`]), and kept on the buffer, pending ([`Pending`]), until a commit whose
//!     command buffer uses the buffer takes it into the bytes that use reads ([`take_named`]).
//!     An encoder names the buffer in rt by binding it to a slot of any stage, declaring it with
//!     `useResource:`, a blit's copy from or into it, a fill of it, a copy between it and a
//!     texture, a synchronize of it, taking it as an index, indirect (an execution's range among
//!     them), tessellation factor or visibility result buffer or as a patch draw's index buffer,
//!     or through a texture over it; each is a use here ([`Used`]), so the ranges are synced at
//!     exactly the commits where rt reads them, and a write after the name and before that
//!     commit reaches the device copy, as rt's copy reads it.
//!
//!   So a use of such a buffer, or of a texture over it, reads the ranges pending alone, none
//!   where none is, and notes no write: its work writes the device copy. A synchronize of it,
//!   rt's copy of the device copy into the copy, is a use that writes every byte of the buffer,
//!   or of the texture's span, and takes the ranges pending too. The ranges are the buffer's own
//!   and go with it: a buffer made again over the same bytes holds none. A command rt refuses,
//!   counted as refused, names nothing in rt while its use is noted here, so a commit that names
//!   the buffer only there takes its ranges one commit early; a commit rt refuses names them
//!   again, for the next ([`Taken::give_back`]).
//! - **And for every command buffer of its process once it escaped** ([`Used::escaped`]): a copy
//!   under an object whose identity left the guest's Metal with no message naming it (core's
//!   `EscapedCopies`: a buffer's `gpuAddress` read, written by an argument encoder, under a
//!   texture whose `gpuResourceID` was read, or added to a residency set; a heap from its make)
//!   may be reached through memory with no use naming it, so each commit of its process's command
//!   buffers whose commands may reach memory outside their bound slots (`rt::CommandBuffer::
//!   reads_unbound` or `writes_unbound`) syncs it, from the escape until the last such object
//!   goes: read-only when only `reads_unbound` holds, and as a use that can write it when
//!   `writes_unbound` holds. A commit whose commands reach their bound slots alone (blits, and
//!   dispatches and draws whose functions reach nothing through an argument buffer, an address,
//!   a resource ID or an indirect command buffer) cannot reach an escaped copy through an unbound
//!   address and skips it. A copy no object of which escaped is reached through no address the
//!   guest holds.
//! - **Declared to rt at the commits that sync it once it escaped** ([`declare`], from
//!   `super::command`'s commit, before rt is handed the command buffer): rt flushes and
//!   invalidates only the Shared memory a command buffer's bindings and declarations name (rt's
//!   README, "Shared memory's coherence"), and no binding or declaration of the guest's names an
//!   escaped copy. So each commit that syncs escaped copies declares each one's block to rt: when
//!   `writes_unbound` holds, through rt's `use_heap` in a serial compute encoder with no dispatch
//!   (which records nothing and moves no heap texture, rt keeping the block as reached and
//!   written until the command buffer retires); when only `reads_unbound` holds, through rt's
//!   `declare_read_block` directly on the command buffer (flushed before submission on
//!   non-coherent Shared memory, with no completion flush or invalidate). One declaration a copy a
//!   commit that reaches unbound memory, on every device.
//!   - A declaration costs its block, not its copy. A copy's block is its own, the copy's length
//!     rounded up to 64 KiB (rt's `take_block`; to the device's `bufferImageGranularity` where
//!     that is larger). Where the device's Shared memory type is not host-coherent, `use_heap`
//!     flushes the kept block whole before the submission and again before the completion, and
//!     invalidates it whole before the completion: an 8 KiB copy, two 4 KiB pages, costs each
//!     commit that declares it as a write two flushes and one invalidate of 64 KiB, each 8 times
//!     its bytes (measured with `use_heap` at every declaration, on an Iris Xe whose cached types
//!     rt was made to read as not coherent: two such copies, 262144 bytes flushed in 2 calls and
//!     131072 invalidated in 1). `declare_read_block` flushes the block whole once, before the
//!     submission, and flushes and invalidates none of it at the completion (rt's
//!     `CommandBuffer::declare_read_block`): one flush of 64 KiB for the 8 KiB copy, read from
//!     rt's docs, not measured. Where the type is host-coherent, rt makes no call.
//!   - A residency set's members are declared only as a commit syncs them. The guest's set never
//!     reaches the host: a buffer's joining one, or a texture's over it, is noted as its escape
//!     where it is the first, and the decoder lists the copy under the buffer where it lies over
//!     one (`Buffer::escaped_copy`) and nothing where it does not. So a member over no copy is
//!     declared at no commit, and a member's copy at each commit that syncs it, as any escaped
//!     copy.
//! - **Refined by what rt's recorded commands actually write** ([`refine_writes`]): a buffer bound
//!   to a shader's slot (`Used::buffer`) is initially noted as writable because Metal's bind does
//!   not distinguish read-only from read-write slots. Before `copy_in` and completion scheduling,
//!   when `!rt.writes_unbound()`, each copy whose block `rt.wrote_block` proves no recorded
//!   command wrote is demoted to read-only while keeping its recorded write ranges intact for
//!   `copy_in`, without expanding `reads` past [`MAX_RANGES`]. A demoted copy whose GPU writes
//!   reach the pages is not merged back at the completion; one whose GPU writes are dropped is
//!   written from the pages at the commit as for a use that only reads it, and the commit marks
//!   it neither as written since its last whole write nor as written by a command buffer in
//!   flight, the marks that make later commits write it whole ("Writes dropped").
//! - **Copied in at the commits that use it** ([`copy_in`], from `super::command`'s commit,
//!   before rt is handed the command buffer, so before the work that reads it): every byte of the
//!   pages in a chunk the work can read or write that differs from the base is written into the
//!   copy and the base, the copy standing for a chunk's base where it has none ("The base"). A
//!   byte the CPU did not change is never written, so a GPU write to the copy by work still in
//!   flight, which has a base, stays. Where
//!   the device's Shared memory type is host-coherent, the GPU reads the bytes written with no
//!   flush; where it is not, rt flushes the Shared memory the command buffer keeps before it
//!   submits it, and flushes then invalidates what it may write before its completed handlers run
//!   (rt's README, "Shared memory's coherence"), which covers a copy the command buffer binds or
//!   declares, an escaped copy among them ("Declared to rt"). A copy of pages whose GPU writes
//!   are dropped has no base: the chunks its uses reach are written from the pages as they are
//!   instead, or the whole of it ("Writes dropped").
//! - **Announced to rt** (rt's `Block::announce_host_writes`, from the copy's take): the host
//!   writes the copy only in this module's syncs (the copy in, a copy of pages whose GPU writes are
//!   dropped written from them, one of unchanging pages written again), and each sync tells rt
//!   the bytes it wrote once they are written (`host_writes_done`), as runs of the chunks it
//!   wrote, at most [`MAX_RUNS`] apart, before the commit that reads them. So a texture over a
//!   buffer in the copy that rt keeps in an image of its own (where the device's linear images
//!   cannot hold it) takes its bytes in only after a write changed them, the GPU's tracked by rt,
//!   not at every submission that uses it: a copy in that wrote nothing costs the GPU nothing.
//! - **Merged back at the completions of the command buffers that can write it** ([`merging`],
//!   the first of the command buffer's completed handlers, so before core's and before a waiter
//!   returns): every byte of the copy in a chunk the work can write that differs from the base
//!   is written into the pages where the pages' byte still is the base's, and the base takes the
//!   copy's byte. A byte both sides changed keeps the CPU's, which the next commit that uses it
//!   copies in, as Metal keeps the
//!   later of two writes. A byte the guest writes between the merge's read of it and its store is
//!   lost only where the GPU changed it too. A command buffer whose uses of a copy can only read
//!   it neither merges it back nor puts back its bytes: its work wrote none of them.
//! - **Not after a reset** ([`merging`]): a command buffer made before a begin or an end of its
//!   device's reset (`RtDevice::reset_begins`, `reset_ends`; for a part, the command buffer it was
//!   cut from) whose completion comes after it writes nothing of the GPU's back into the pages:
//!   they are the rebooted guest's, as a GPU's reset stops its DMA into them. Each copy whose
//!   write-back it leaves is counted ([`SKIPPED_AT_RESET_CODE`]), the process's first with a line.
//!   The GPU's bytes stay in the copy, where no object of the rebooted guest's reaches them: the
//!   device's reset drops every object over the guest's pages, and a block made after it is a
//!   copy of its own. A copy of unchanging pages is still written again from them.
//! - **Compared a chunk at a time** (`CHUNK`, 4 KiB): a chunk of one side is copied out with a raw
//!   copy, as memory the guest writes at any time is read, and compared with the base's (at a
//!   commit, the copy's where the chunk has no base, "The base"), and only
//!   a chunk that differs is compared a word and then a byte at a time, and stored byte by byte
//!   where not all of a word's bytes change.
//! - **Writes dropped** where the copy is of pages whose GPU writes Metal drops ([`Kind::Drops`]:
//!   pages their process maps read-only, `super::buffer`'s docs, "Read-only memory"): nothing is
//!   ever written into the pages, and the copy has no base. A commit whose uses can write the copy
//!   writes the whole of the pages into it, and so does each sync of it while a command buffer with
//!   such a use is in flight, from that command buffer's commit to its completion, and the first
//!   sync after the last of them completed. Any other sync writes each chunk its uses reach from
//!   the pages as they are, with no compare; a chunk it does not reach keeps what an earlier sync
//!   wrote until a commit that reaches it. So the CPU and the command buffers committed after a
//!   write read the pages' bytes, as the M3 Max, the 5300M and the UHD 630 answer
//!   (docs/graphics-kext/dgpu-oracle.md, Q38). A completion writes nothing of such a copy. Within a
//!   command buffer, and between command buffers in flight at once, a read after the GPU's write
//!   sees the write until the next commit that uses the copy, which writes over it, that of work
//!   still in flight among it.
//! - **Unchanging pages** ([`Kind::Unchanging`]): a copy of pages whose GPU writes are dropped
//!   that no one writes while the block lives, a file's own on a volume mounted read-only,
//!   anonymous memory with a copy pending, or anonymous memory its process's mapping alone holds
//!   (`RGFX_SURFACE_PAGES_UNCHANGING`, the guest's word, read once as the copy is made).
//!   Such a copy has no base and is never copied in: its bytes are the pages' as it was made. At
//!   each completion of a command buffer that can write it, the whole of the copy is written
//!   again from the pages, which drops the GPU's writes as above. Where the guest's word was
//!   false (a process that wrote the pages after all), the GPU reads the bytes the pages held as
//!   the copy was made, or at the last such completion, until the next one: documented Metal says
//!   nothing of a GPU's reads of memory a process writes after it said it would not.
//! - **Released** as the last of its holders lets go of it: the objects over it, the command
//!   buffers that used it, until their completed handlers ran, the device's known blocks while
//!   its block is known, and its process's escaped copies. Then its import's release runs (the
//!   buffer's deallocator among it), with no sync in progress, and its block goes back to rt,
//!   which frees it once no buffer of rt's over it and no command buffer that used it remains. A
//!   copy just made is held by [`import`] too, until the make that asked for it holds it
//!   ([`Fresh`]).
//!
//! Counted: the bytes the CPU changed that commits wrote into copies ([`IN_BYTES_CODE`]) and the
//! GPU's that completions wrote into pages ([`BACK_BYTES_CODE`]), the render passes that store
//! into a copy whose writes are dropped ([`STORE_OUTS_CODE`]), and the nanoseconds the syncs took
//! ([`SYNC_NS_CODE`]); by kind ([`COMMITS_CODES`], [`BYTES_CODES`], [`NS_CODES`]), the commits that
//! use a copy, the bytes the syncs went through (the writable copies' compared, the read-only
//! ones' written, the unchanging ones' written again), and their nanoseconds, of which the
//! writable copies' completions' part ([`MERGE_NS_CODE`]); the most KiB the live copies' blocks
//! and their bases held at once ([`LIVE_MOST_KIB_CODE`], [`BASE_MOST_KIB_CODE`]); the commits and
//! bytes of the read-only copies by the guest's why ([`WHY_COMMITS_CODES`],
//! [`WHY_BYTES_CODES`], `crate::core::platform::values::pages_why`); and as each copy of pages
//! whose writes are dropped is made, its KiB, by whether the pages are unchanging and how their
//! process maps them ([`UNCHANGING_KIB_CODE`], [`UNCHANGING_COW_KIB_CODE`],
//! [`READ_ONLY_KIB_CODE`]); and the escaped copies the commits declared to rt
//! ([`DECLARATIONS_CODE`]), with the commits that declared one ([`DECLARING_COMMITS_CODE`]).

use std::collections::BTreeMap;
use std::iter::Peekable;
use std::ops::Range;
use std::ptr::NonNull;
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Weak};

use metal2vulkan_runtime as rt;

use crate::answer::Counter;
use crate::core::num::{ToU64 as _, ToUsize as _};
use crate::core::platform::blit::ResourceRef;
use crate::core::platform::device::NoCopyDeallocator;
use crate::core::platform::os::Clock as _;
use crate::core::platform::os::clock::MonoTime;
use crate::core::platform::values::PagesAccess;
use crate::core::sync::Mutex;

use super::RtPlatform;
use super::buffer::RtBuffer;
use super::heap::RtHeap;

/// The code whose count is the bytes the CPU changed in copied pages whose GPU writes reach them
/// that commits wrote into their copies ([`copy_in`]).
pub const IN_BYTES_CODE: &str = "rt-copied-in-bytes";

/// The code whose count is the bytes the GPU changed in copies that completions wrote into their
/// pages ([`merging`]).
pub const BACK_BYTES_CODE: &str = "rt-copied-back-bytes";

/// The code whose count is the copies whose GPU writes a completion did not write back into their
/// pages, its command buffer made before a reset of the device that came before it ([`merging`];
/// the module's docs, "Not after a reset").
pub const SKIPPED_AT_RESET_CODE: &str = "rt-copied-merges-skipped-at-reset";

/// The code whose count is the bytes of unchanging pages that completions wrote into their copies
/// again, putting back the GPU's writes ([`merging`], the module's docs, "Unchanging pages").
pub const RESTORED_BYTES_CODE: &str = "rt-copied-restored-bytes";

/// The codes whose counts are the commits that use a copy, by kind ([`kind_at`]): of pages whose
/// GPU writes reach them, which the commit compares; of read-only pages that may change, which it
/// writes, the chunks its uses reach or the whole ("Writes dropped"); of unchanging pages, which
/// it leaves as they are ([`copy_in`]).
pub const COMMITS_CODES: [&str; KINDS] = [
    "rt-copied-writable-commits",
    "rt-copied-read-only-commits",
    "rt-copied-unchanging-commits",
];

/// The codes whose counts are the bytes the syncs went through, by kind ([`kind_at`]): those of
/// the copies of pages whose GPU writes reach them that the commits and completions compared,
/// those of the read-only copies the commits wrote, and those of unchanging pages the
/// completions wrote again ([`RESTORED_BYTES_CODE`]).
pub const BYTES_CODES: [&str; KINDS] = [
    "rt-copied-writable-compared-bytes",
    "rt-copied-read-only-copied-bytes",
    RESTORED_BYTES_CODE,
];

/// The codes whose counts are the nanoseconds the syncs took, by kind ([`kind_at`],
/// [`BYTES_CODES`]).
pub const NS_CODES: [&str; KINDS] = [
    "rt-copied-writable-sync-ns",
    "rt-copied-read-only-sync-ns",
    "rt-copied-unchanging-sync-ns",
];

/// The codes whose counts are the commits that sync a copy of read-only pages ("Writes dropped"),
/// by the guest's why the pages are not unchanging (the index,
/// `crate::core::platform::values::pages_why`).
pub const WHY_COMMITS_CODES: [&str; WHYS] = [
    "rt-copied-read-only-why-0-commits",
    "rt-copied-read-only-why-1-commits",
    "rt-copied-read-only-why-2-commits",
    "rt-copied-read-only-why-3-commits",
    "rt-copied-read-only-why-4-commits",
    "rt-copied-read-only-why-5-commits",
    "rt-copied-read-only-why-6-commits",
    "rt-copied-read-only-why-7-commits",
    "rt-copied-read-only-why-8-commits",
    "rt-copied-read-only-why-9-commits",
    "rt-copied-read-only-why-10-commits",
    "rt-copied-read-only-why-11-commits",
    "rt-copied-read-only-why-12-commits",
    "rt-copied-read-only-why-13-commits",
    "rt-copied-read-only-why-14-commits",
    "rt-copied-read-only-why-15-commits",
];

/// The codes whose counts are the bytes of copies of read-only pages the commits wrote, by the
/// guest's why ([`WHY_COMMITS_CODES`]).
pub const WHY_BYTES_CODES: [&str; WHYS] = [
    "rt-copied-read-only-why-0-bytes",
    "rt-copied-read-only-why-1-bytes",
    "rt-copied-read-only-why-2-bytes",
    "rt-copied-read-only-why-3-bytes",
    "rt-copied-read-only-why-4-bytes",
    "rt-copied-read-only-why-5-bytes",
    "rt-copied-read-only-why-6-bytes",
    "rt-copied-read-only-why-7-bytes",
    "rt-copied-read-only-why-8-bytes",
    "rt-copied-read-only-why-9-bytes",
    "rt-copied-read-only-why-10-bytes",
    "rt-copied-read-only-why-11-bytes",
    "rt-copied-read-only-why-12-bytes",
    "rt-copied-read-only-why-13-bytes",
    "rt-copied-read-only-why-14-bytes",
    "rt-copied-read-only-why-15-bytes",
];

/// The kinds of copies ([`Kind`], [`kind_at`]).
const KINDS: usize = 3;

/// The guest's whys a copy is counted by ([`WHY_COMMITS_CODES`]): the four bits that carry one.
const WHYS: usize = 16;

/// The code whose count is the KiB of the copies made of unchanging pages whose process maps them
/// with no write in their maximum protection ([`import`], [`Kind::Unchanging`]).
pub const UNCHANGING_KIB_CODE: &str = "rt-copied-unchanging-kib";

/// The code whose count is the KiB of the copies made of unchanging pages whose process maps them
/// private and copy-on-write ([`import`], [`Kind::Unchanging`]'s `copy_on_write`).
pub const UNCHANGING_COW_KIB_CODE: &str = "rt-copied-unchanging-cow-kib";

/// The code whose count is the KiB of the copies made of pages whose GPU writes are dropped and
/// which may change ([`import`], [`Kind::Drops`]).
pub const READ_ONLY_KIB_CODE: &str = "rt-copied-read-only-kib";

/// The code whose count is the render passes with an attachment over a copy whose writes are
/// dropped ([`store_outs`]): the 5300M and the UHD 630 complete such a pass, its store dropped
/// with the copy's other writes, as rt's does; the M3 Max faults it
/// (docs/graphics-kext/dgpu-oracle.md, Q38).
pub const STORE_OUTS_CODE: &str = "rt-copied-store-outs";

/// The code whose count is the nanoseconds the copies' syncs took, on the committing thread and
/// on the thread that runs the command buffers' completed handlers.
pub const SYNC_NS_CODE: &str = "rt-copied-sync-cpu-ns";

/// The code whose count is the most KiB of copies live at once, each its block's bytes, the host
/// memory the copies hold ([`import`]; no degradation): raised as the live copies pass it.
pub const LIVE_MOST_KIB_CODE: &str = "rt-copied-live-most-kib";

/// The code whose count is the most KiB of the live copies' bases at once, the chunks given theirs
/// ("The base"; no degradation): raised as the chunks given theirs at the commits pass it.
pub const BASE_MOST_KIB_CODE: &str = "rt-copied-base-most-kib";

/// The code whose count is the nanoseconds the completions' syncs of copies of pages whose GPU
/// writes reach them took ([`merge_back`]; no degradation): of [`NS_CODES`]' first count, the part
/// on the thread that runs the command buffers' completed handlers, the rest the commits'.
pub const MERGE_NS_CODE: &str = "rt-copied-writable-merge-ns";

/// The code whose count is the escaped copies the commits declared to rt ([`declare`]): one a
/// copy a commit that syncs it, declared as a read (rt's `declare_read_block`) or as a write
/// (rt's `use_heap`), the two counted together.
pub const DECLARATIONS_CODE: &str = "rt-copied-escaped-declarations";

/// The code whose count is the commits that declared an escaped copy to rt ([`declare`]), which
/// [`DECLARATIONS_CODE`]'s count is a sum over.
pub const DECLARING_COMMITS_CODE: &str = "rt-copied-escaped-declaring-commits";

/// The counters of the codes the commits and the completions count at each sync, with no lock
/// (`crate::answer::Counter`): [`COMMITS_CODES`], [`BYTES_CODES`], [`NS_CODES`],
/// [`WHY_COMMITS_CODES`], [`WHY_BYTES_CODES`], [`IN_BYTES_CODE`], [`BACK_BYTES_CODE`],
/// [`SYNC_NS_CODE`], [`MERGE_NS_CODE`], [`DECLARATIONS_CODE`] and [`DECLARING_COMMITS_CODE`].
static COMMITS: [Counter; KINDS] = Counter::each(COMMITS_CODES);
static BYTES: [Counter; KINDS] = Counter::each(BYTES_CODES);
static NS: [Counter; KINDS] = Counter::each(NS_CODES);
static WHY_COMMITS: [Counter; WHYS] = Counter::each(WHY_COMMITS_CODES);
static WHY_BYTES: [Counter; WHYS] = Counter::each(WHY_BYTES_CODES);
static IN_BYTES: Counter = Counter::new(IN_BYTES_CODE);
static BACK_BYTES: Counter = Counter::new(BACK_BYTES_CODE);
static SYNC_NS: Counter = Counter::new(SYNC_NS_CODE);
static MERGE_NS: Counter = Counter::new(MERGE_NS_CODE);
static DECLARATIONS: Counter = Counter::new(DECLARATIONS_CODE);
static DECLARING_COMMITS: Counter = Counter::new(DECLARING_COMMITS_CODE);

/// The bytes a sync compares at a time.
pub(super) const CHUNK: usize = 4096;

/// A chunk's 8-byte words.
const WORDS: usize = CHUNK / 8;

/// `MTLResourceUsageRead`.
const USAGE_READ: u64 = 1;

/// `MTLResourceUsageSample`.
const USAGE_SAMPLE: u64 = 4;

/// The live copies, by their blocks (the module's docs, "Released").
static COPIES: Mutex<BTreeMap<rt::BlockId, Entry>> = Mutex::new(BTreeMap::new());

/// How many copies are live: none, and a commit or a buffer's `contents` asks nothing more.
static LIVE: AtomicUsize = AtomicUsize::new(0);

/// The bytes of the live copies' blocks, and the most KiB they came to, which
/// [`LIVE_MOST_KIB_CODE`]'s count rises to.
static LIVE_BYTES: [AtomicU64; 2] = [AtomicU64::new(0), AtomicU64::new(0)];

/// The bytes of the live copies' bases, and the most KiB they came to, which
/// [`BASE_MOST_KIB_CODE`]'s count rises to.
static BASE_BYTES: [AtomicU64; 2] = [AtomicU64::new(0), AtomicU64::new(0)];

/// A copy of a block of `bytes` came live ([`import`]): [`LIVE_MOST_KIB_CODE`]'s count raised to
/// the live copies' KiB where they pass it.
fn live_bytes_rose(bytes: u64) {
    gauge_rose(&LIVE_BYTES, LIVE_MOST_KIB_CODE, bytes);
}

/// `bytes` more of what `gauge` holds, its bytes live and the most KiB they came to, came live:
/// `code`'s count raised to the live KiB where they pass the most.
fn gauge_rose(gauge: &[AtomicU64; 2], code: &'static str, bytes: u64) {
    let [live, most] = gauge;
    let now = live
        .fetch_add(bytes, Ordering::AcqRel)
        .saturating_add(bytes);
    let kib = now.div_ceil(1024);
    let was = most.fetch_max(kib, Ordering::AcqRel);
    if kib > was {
        crate::answer::count_kind_by(code, kib - was);
    }
}

/// A live copy as [`COPIES`] keeps it: as its holders hold it, and a copy just made held here too
/// until the make that asked for it holds it ([`Fresh`]). No copy is dropped while [`COPIES`] is
/// locked, since its drop locks it.
struct Entry {
    /// The copy, while a holder holds it.
    copy: Weak<Copied>,
    /// The copy, until the make that asked for it holds it.
    fresh: Option<Arc<Copied>>,
}

/// A live direct non-coherent host-pointer import (`rt::Block::is_non_coherent_import`) tracked
/// in [`EscapedCopies`](crate::core::platform::command::EscapedCopies). An unbound read
/// declares its block with `declare_read_block` for a submission flush. A possible write uses
/// `use_heap` for a flush and completion invalidate. Neither needs CPU copy-in or merge-back.
pub(super) struct EscapedImport {
    block: rt::Block,
}

impl EscapedImport {
    /// The imported block's id.
    pub(super) fn block_id(&self) -> rt::BlockId {
        self.block.id
    }
}

impl Drop for EscapedImport {
    fn drop(&mut self) {
        let mut imports = IMPORTS.lock();
        let ours = imports
            .get(&self.block.id)
            .is_some_and(|e| std::ptr::eq(e.import.as_ptr(), self));
        let gone = ours.then(|| imports.remove(&self.block.id)).flatten();
        drop(imports);
        if gone.is_some() {
            LIVE_IMPORTS.fetch_sub(1, Ordering::Release);
        }
    }
}

/// Live direct non-coherent host-pointer imports, by their block id.
static IMPORTS: Mutex<BTreeMap<rt::BlockId, ImportEntry>> = Mutex::new(BTreeMap::new());

/// How many direct non-coherent host-pointer imports are live.
static LIVE_IMPORTS: AtomicUsize = AtomicUsize::new(0);

struct ImportEntry {
    import: Weak<EscapedImport>,
    fresh: Option<Arc<EscapedImport>>,
}

/// Registers a newly imported non-coherent host-pointer `block` until its caller's [`Fresh`]
/// drops, so objects created over it can hold the shared `Arc<EscapedImport>`.
pub(super) fn note_import(block: &rt::Block) {
    let id = block.id;
    let import = Arc::new(EscapedImport {
        block: block.clone(),
    });
    let entry = ImportEntry {
        import: Arc::downgrade(&import),
        fresh: Some(import),
    };
    let replaced = IMPORTS.lock().insert(id, entry);
    if replaced.is_none() {
        LIVE_IMPORTS.fetch_add(1, Ordering::Release);
    }
    drop(replaced);
}

/// The live non-coherent host-pointer import for `id`, if any.
pub(super) fn import_of(id: rt::BlockId) -> Option<Arc<EscapedImport>> {
    if LIVE_IMPORTS.load(Ordering::Acquire) == 0 {
        return None;
    }
    IMPORTS.lock().get(&id).and_then(|e| e.import.upgrade())
}

/// What a copy does with the GPU's writes to it and with the CPU's to its pages (the module's
/// docs).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum Kind {
    /// The CPU's writes are copied in at the commits, and the GPU's merged back at the
    /// completions ("Copied in", "Merged back").
    Merges,
    /// The pages are written into the copy at the commits that use it, whole after a use that can
    /// write it, which drops the GPU's writes ("Writes dropped").
    Drops,
    /// The pages never change, and the GPU's writes are dropped at the completions ("Unchanging
    /// pages"); `copy_on_write` where their process maps them private and copy-on-write.
    Unchanging {
        /// The process maps the pages private and copy-on-write.
        copy_on_write: bool,
    },
}

impl Kind {
    /// The kind of a copy of pages their process maps as `access`.
    pub(super) fn of(access: PagesAccess) -> Kind {
        match access {
            PagesAccess::Writable => Kind::Merges,
            PagesAccess::ReadOnly => Kind::Drops,
            PagesAccess::Unchanging { copy_on_write } => Kind::Unchanging { copy_on_write },
        }
    }

    /// Whether the GPU's writes to the copy are dropped.
    pub(super) fn drops(self) -> bool {
        self != Kind::Merges
    }
}

/// The place of `kind`'s counts in the codes' arrays ([`COMMITS_CODES`]).
fn kind_at(kind: Kind) -> usize {
    match kind {
        Kind::Merges => 0,
        Kind::Drops => 1,
        Kind::Unchanging { .. } => 2,
    }
}

/// What the syncs of a commit or of a completion did, counted as they end ([`Tally::count`]).
#[derive(Default)]
struct Tally {
    /// The bytes written: the CPU's into copies at a commit ([`IN_BYTES_CODE`]), the GPU's into
    /// pages at a completion ([`BACK_BYTES_CODE`]), of the copies whose GPU writes reach them.
    written: u64,
    /// By kind ([`kind_at`]): whether a copy of it was synced, the bytes the syncs went through,
    /// and their nanoseconds.
    kinds: [(bool, u64, u64); KINDS],
    /// The copies of read-only pages synced, by the guest's why: whether one was, and the bytes
    /// the syncs went through.
    whys: [(bool, u64); WHYS],
}

impl Tally {
    /// Notes a sync of `copied` that wrote `written` bytes, went through `bytes` and took the time
    /// since `began` on `clock`.
    fn note(
        &mut self,
        copied: &Copied,
        (written, bytes): (u64, u64),
        (clock, began): (&crate::os::OsClock, MonoTime),
    ) {
        let took = clock.now_mono().saturating_duration_since(began).as_nanos();
        let took = u64::try_from(took).unwrap_or(u64::MAX);
        if copied.kind == Kind::Merges {
            self.written += written;
        }
        let (synced, all, ns) = &mut self.kinds[kind_at(copied.kind)];
        *synced = true;
        *all = all.saturating_add(bytes);
        *ns = ns.saturating_add(took);
        if copied.kind == Kind::Drops
            && let Some((used, all)) = self.whys.get_mut(usize::from(copied.why))
        {
            *used = true;
            *all = all.saturating_add(bytes);
        }
    }

    /// Counts what was noted: at a commit (`commit`), one commit for each kind and why synced.
    fn count(&self, commit: bool) {
        for (k, &(synced, bytes, ns)) in self.kinds.iter().enumerate() {
            if !synced {
                continue;
            }
            if commit {
                COMMITS[k].count();
            }
            if bytes > 0 {
                BYTES[k].count_by(bytes);
            }
            NS[k].count_by(ns);
        }
        for (why, &(used, bytes)) in self.whys.iter().enumerate() {
            if used {
                WHY_COMMITS[why].count();
                WHY_BYTES[why].count_by(bytes);
            }
        }
    }
}

/// Why no copy was made ([`import`]).
#[derive(Debug)]
pub(super) enum Uncopied {
    /// The process has no memory for the copy's base.
    NoMemory,
    /// rt refused the copy's block.
    Rt(rt::Error),
    /// rt answered no mapping of the copy's block.
    Unmapped,
}

impl std::fmt::Display for Uncopied {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Uncopied::NoMemory => f.write_str("no host memory for the copy's base"),
            Uncopied::Rt(error) => {
                write!(f, "metal2vulkan-runtime refused the copy's block: {error}")
            }
            Uncopied::Unmapped => {
                f.write_str("metal2vulkan-runtime mapped none of the copy's block")
            }
        }
    }
}

/// A copy of the `len` bytes of whole pages at `pages`, made on `device` (the module's docs), of
/// `kind`: its block, the pages' first byte at its start, the GPU's writes to it dropped at each
/// completion where the kind drops them ("Writes dropped", "Unchanging pages"), counted with its
/// KiB where it does. `release` runs as the copy goes ("Released"), after it stopped syncing. The
/// copy is held here until the caller's [`Fresh`] of the block goes, by which time an object the
/// caller made over it holds it ([`of`]). Else why none was made, `release` dropped unrun.
///
/// # Safety
///
/// The `len` bytes at `pages` are mapped readable until `release` runs, and writable too unless
/// the kind drops the GPU's writes.
pub(super) unsafe fn import(
    device: &rt::Device,
    (pages, len): (NonNull<u8>, u64),
    kind: Kind,
    release: NoCopyDeallocator,
) -> Result<rt::Block, Uncopied> {
    let block = (device.take_block(rt::MemoryClass::Shared, len)).map_err(Uncopied::Rt)?;
    let copy = block.contents.ok_or(Uncopied::Unmapped)?;
    // The host writes the copy only here, as it syncs it, and announces each write to rt
    // ("Announced to rt"): rt then copies a texture over it in an image of its own in only after
    // a write changed its bytes, not at every submission. A block rt refuses it keeps rt's
    // Shared rules, which copy at every submission.
    let _ = block.announce_host_writes();
    let (id, taken, cap) = (block.id, block.clone(), block.len.to_usize());
    // SAFETY: the caller's; the block's `cap` bytes from `copy` are rt's mapping of it, 64 KiB
    // aligned and taken for the copy alone, mapped while a handle of it lives, which the copy
    // holds.
    let copied = unsafe { Copied::new(pages, len.to_usize(), kind, (copy, cap, Some(block))) };
    let mut copied = copied.ok_or(Uncopied::NoMemory)?;
    if kind == Kind::Drops {
        copied.why = crate::core::platform::values::pages_why();
    }
    let code = match kind {
        Kind::Merges => None,
        Kind::Drops => Some(READ_ONLY_KIB_CODE),
        Kind::Unchanging {
            copy_on_write: false,
        } => Some(UNCHANGING_KIB_CODE),
        Kind::Unchanging {
            copy_on_write: true,
        } => Some(UNCHANGING_COW_KIB_CODE),
    };
    if let Some(code) = code {
        crate::answer::count_kind_by(code, len.div_ceil(1024));
    }
    *copied.release.lock() = Some(release);
    let copied = Arc::new(copied);
    let entry = Entry {
        copy: Arc::downgrade(&copied),
        fresh: Some(copied),
    };
    let replaced = COPIES.lock().insert(id, entry);
    drop(replaced);
    LIVE.fetch_add(1, Ordering::Release);
    live_bytes_rose(taken.len);
    Ok(taken)
}

/// Whether a copy is live.
pub(super) fn any() -> bool {
    LIVE.load(Ordering::Acquire) > 0
}

/// Whether the block `id` is a live copy whose GPU writes are dropped ("Writes dropped").
pub(super) fn drops(id: rt::BlockId) -> bool {
    of(id).is_some_and(|copied| copied.kind.drops())
}

/// The live copy whose block is `id`, for an object made over it to hold ("Synced for the command
/// buffers that use it"); `None` where the block is no live copy.
pub(super) fn of(id: rt::BlockId) -> Option<Arc<Copied>> {
    if !any() {
        return None;
    }
    let copies = COPIES.lock();
    copies.get(&id).and_then(|entry| entry.copy.upgrade())
}

/// [`import`]'s hold of the copy just made in the block it names, which it lets go of as it
/// drops: the make that asked for the copy holds it by then where it made an object over it, and
/// else the copy goes with it ("Released").
pub(super) struct Fresh(pub(super) rt::BlockId);

impl Drop for Fresh {
    fn drop(&mut self) {
        if any() {
            let fresh = (COPIES.lock().get_mut(&self.0)).and_then(|entry| entry.fresh.take());
            drop(fresh);
        }
        if LIVE_IMPORTS.load(Ordering::Acquire) > 0 {
            let fresh = (IMPORTS.lock().get_mut(&self.0)).and_then(|entry| entry.fresh.take());
            drop(fresh);
        }
    }
}

/// A copy a command buffer uses, and the 4 KiB chunks its uses reach.
#[derive(Clone)]
pub(super) struct CopyUse {
    /// The copy.
    copied: Arc<Copied>,
    /// Chunks reached for reading. Submission visits these and those reached for writing.
    reads: Ranges,
    /// The chunks its uses can write: the ranges they reach, or every byte for a use that can
    /// write it and reaches every byte; none where its uses can only read it. Kept intact for
    /// `copy_in` even if [`refine_writes`] clears `writes_live`.
    writes: Ranges,
    /// Whether `writes` may actually be written by the GPU; cleared by [`refine_writes`] when rt
    /// proves no recorded command wrote the copy's block.
    writes_live: bool,
    /// The Managed buffers with a device copy over it whose uses the command buffer's encoders
    /// noted, each once: the ranges each holds pending join `reads` at the commit
    /// ([`take_named`]; the module's docs, "Named to a device copy").
    named: Vec<Arc<Pending>>,
    /// Whether [`take_named`] added explicit `didModifyRange` chunks for this commit.
    had_named: bool,
}

impl CopyUse {
    /// Whether this command buffer's GPU work can still write the copy after [`refine_writes`].
    fn is_written(&self) -> bool {
        self.writes_live && !self.writes.is_empty()
    }
}

/// Limit the number of disjoint runs of chunks tracked on each side of a [`CopyUse`].
const MAX_RANGES: usize = 64;

/// The chunks a command buffer can read or write. A read must never bridge a gap in the writes.
#[derive(Clone, Debug, PartialEq, Eq)]
enum Ranges {
    /// Half-open ranges of chunk indices, sorted and neither touching nor overlapping.
    Known(Vec<Range<usize>>),
    /// An unbounded use or more than [`MAX_RANGES`] disjoint runs.
    All,
}

impl Ranges {
    /// No chunks.
    const EMPTY: Self = Self::Known(Vec::new());

    /// Whether it holds no chunk.
    fn is_empty(&self) -> bool {
        matches!(self, Self::Known(ranges) if ranges.is_empty())
    }

    /// Add the chunks reached by a nonempty, clamped byte range. Rounding each interval here
    /// gives the same set of chunks as rounding after union, without charging a padded row for
    /// another slot when it shares a chunk with the previous row or starts on the next chunk.
    fn add(&mut self, bytes: Range<usize>) {
        self.add_chunks(bytes.start / CHUNK..bytes.end.div_ceil(CHUNK));
    }

    /// Already rounded by the buffer whose pending ranges a commit takes or returns.
    fn add_chunks(&mut self, chunks: Range<usize>) {
        let Self::Known(ranges) = self else { return };
        // Rows arrive in order. Extending the last run needs no search or allocation.
        if let Some(last) = ranges.last_mut()
            && last.start <= chunks.start
            && chunks.start <= last.end
        {
            last.end = last.end.max(chunks.end);
            return;
        }
        let first = ranges.partition_point(|range| range.end < chunks.start);
        let count = ranges[first..].partition_point(|range| range.start <= chunks.end);
        if count == 0 {
            if ranges.len() == MAX_RANGES {
                *self = Self::All;
            } else {
                ranges.insert(first, chunks);
            }
            return;
        }
        let last = first + count - 1;
        ranges[first] = chunks.start.min(ranges[first].start)..chunks.end.max(ranges[last].end);
        ranges.drain(first + 1..last + 1);
    }

    /// The union of two sets of chunks. A chunk reached by both is visited only once.
    fn chunks<'a>(
        &'a self,
        other: &'a Self,
        len: usize,
    ) -> impl Iterator<Item = Range<usize>> + 'a {
        let (mut first, mut second, mut whole) = match (self, other) {
            (Self::Known(first), Self::Known(second)) => (&first[..], &second[..], None),
            _ => (&[][..], &[][..], Some(0..len / CHUNK)),
        };
        let mut end = 0;
        std::iter::from_fn(move || {
            if whole.is_some() {
                return whole.take();
            }
            while let Some(next) = match (first.first(), second.first()) {
                (Some(a), Some(b)) if a.start <= b.start => first.split_off_first(),
                (_, Some(_)) => second.split_off_first(),
                _ => first.split_off_first(),
            } {
                let start = end.max(next.start);
                let past = next.end;
                if start < past {
                    end = past;
                    return Some(start..past);
                }
            }
            None
        })
    }

    /// Merges chunk ranges in `other` into `self` without widening to [`Self::All`] on overflow.
    ///
    /// Unlike [`Self::add_chunks`], which conservatively widens to `All` when selecting chunks to
    /// synchronize, cached *already-synchronized* coverage must never claim unsynchronized gaps
    /// as synced. If the coalesced union exceeds [`MAX_RANGES`], only the first [`MAX_RANGES`]
    /// verified runs are retained; any dropped runs safely re-compare on a later part.
    fn merge_exact(&mut self, other: &Self) {
        match (&mut *self, other) {
            (Self::All, _) => {}
            (_, Self::All) => *self = Self::All,
            (Self::Known(existing), Self::Known(added)) => {
                if added.is_empty() {
                    return;
                }
                let mut merged: Vec<Range<usize>> =
                    Vec::with_capacity((existing.len() + added.len()).min(MAX_RANGES));
                let mut a = existing.iter().peekable();
                let mut b = added.iter().peekable();
                while let Some(next) = match (a.peek(), b.peek()) {
                    (Some(x), Some(y)) if x.start <= y.start => a.next(),
                    (_, Some(_)) => b.next(),
                    _ => a.next(),
                } {
                    if let Some(last) = merged.last_mut()
                        && next.start <= last.end
                    {
                        last.end = last.end.max(next.end);
                    } else if merged.len() < MAX_RANGES {
                        merged.push(next.clone());
                    } else {
                        break;
                    }
                }
                *existing = merged;
            }
        }
    }
}

/// Subtracts sorted disjoint chunk ranges `covered` from `runs`, yielding only uncovered runs.
fn subtract_chunks(
    runs: impl Iterator<Item = Range<usize>>,
    covered: &Ranges,
) -> Vec<Range<usize>> {
    let Ranges::Known(done) = covered else {
        return Vec::new();
    };
    if done.is_empty() {
        return runs.collect();
    }
    let mut out = Vec::new();
    let mut i = 0;
    for run in runs {
        let mut cur = run.start;
        while i < done.len() && done[i].end <= cur {
            i += 1;
        }
        let mut j = i;
        while cur < run.end && j < done.len() && done[j].start < run.end {
            if done[j].start > cur {
                out.push(cur..done[j].start);
            }
            cur = cur.max(done[j].end);
            j += 1;
        }
        if cur < run.end {
            out.push(cur..run.end);
        }
    }
    out
}

/// Pure read-only [`Kind::Merges`] chunks already synced by earlier committed parts of the same
/// guest command buffer (`RtCommandBuffer::next_part`).
///
/// Guest CPU writes before `commit` are already visible once part 1 syncs a read-only chunk;
/// subsequent parts of the same guest command buffer skip re-comparing those chunks unless an
/// `encodeWaitForEvent` clears this cache, a later part writes the copy, or `take_named` imports
/// explicit `didModifyRange` chunks.
type SyncedEntry = (Weak<Copied>, Ranges);

#[derive(Clone, Default)]
pub(super) struct PartSynced {
    any: Arc<AtomicBool>,
    entries: Arc<Mutex<Vec<SyncedEntry>>>,
}

impl PartSynced {
    /// Whether any earlier part has recorded synced chunks.
    fn is_empty(&self) -> bool {
        !self.any.load(Ordering::Acquire)
    }

    /// Clears all cached chunks (e.g. on `encodeWaitForEvent:value:`, which can publish new guest
    /// CPU writes mid-command-buffer).
    pub(super) fn clear(&self) {
        if self.is_empty() {
            return;
        }
        self.entries.lock().clear();
        self.any.store(false, Ordering::Release);
    }

    fn lookup(&self, copied: &Arc<Copied>) -> Option<Ranges> {
        if self.is_empty() {
            return None;
        }
        let ptr = Arc::as_ptr(copied);
        let entries = self.entries.lock();
        entries
            .iter()
            .find(|(weak, _)| weak.strong_count() > 0 && Weak::as_ptr(weak) == ptr)
            .map(|(_, ranges)| ranges.clone())
    }

    fn remove(&self, copied: &Arc<Copied>) {
        if self.is_empty() {
            return;
        }
        let ptr = Arc::as_ptr(copied);
        let mut entries = self.entries.lock();
        entries.retain(|(weak, _)| weak.strong_count() > 0 && Weak::as_ptr(weak) != ptr);
        if entries.is_empty() {
            self.any.store(false, Ordering::Release);
        }
    }

    fn record(&self, copied: &Arc<Copied>, reads: &Ranges, writes: &Ranges) {
        if reads.is_empty() && writes.is_empty() {
            return;
        }
        let ptr = Arc::as_ptr(copied);
        let mut entries = self.entries.lock();
        if let Some((_, ranges)) = entries
            .iter_mut()
            .find(|(weak, _)| weak.strong_count() > 0 && Weak::as_ptr(weak) == ptr)
        {
            ranges.merge_exact(reads);
            ranges.merge_exact(writes);
        } else {
            let mut ranges = Ranges::EMPTY;
            ranges.merge_exact(reads);
            ranges.merge_exact(writes);
            entries.push((Arc::downgrade(copied), ranges));
            self.any.store(true, Ordering::Release);
        }
    }
}

/// The copies a command buffer uses, each once, with the ranges it can read or write ("Synced
/// for the command buffers that use it"), noted by its encoders as they set or declare an object
/// over one, and taken at its commit.
#[derive(Clone, Default)]
pub struct Used(Arc<Mutex<Vec<CopyUse>>>);

impl Used {
    /// The command buffer uses `copied`, where it is a copy (an object over none holds `None`), in
    /// a use that can write it where `writes`.
    pub(super) fn add(&self, copied: Option<&Arc<Copied>>, writes: bool) {
        let Some(copied) = copied else {
            return;
        };
        self.note(copied, |u| {
            u.reads = Ranges::All;
            if writes {
                u.writes = Ranges::All;
            }
        });
    }

    /// Notes `note` of the command buffer's use of `copied`, its first or one more; a first that
    /// reaches no byte and names no buffer with a device copy is not kept.
    fn note(&self, copied: &Arc<Copied>, note: impl FnOnce(&mut CopyUse)) {
        let mut used = self.0.lock();
        match used.iter_mut().find(|u| Arc::ptr_eq(&u.copied, copied)) {
            Some(u) => note(u),
            None => {
                let mut use_ = CopyUse {
                    copied: Arc::clone(copied),
                    reads: Ranges::EMPTY,
                    writes: Ranges::EMPTY,
                    writes_live: true,
                    named: Vec::new(),
                    had_named: false,
                };
                note(&mut use_);
                if !use_.reads.is_empty() || !use_.writes.is_empty() || !use_.named.is_empty() {
                    used.push(use_);
                }
            }
        }
    }

    /// The command buffer uses a Managed buffer with a device copy over `copied`, whose ranges
    /// named and not yet taken are `pending`: its commit reads them ([`take_named`]; the module's
    /// docs, "Named to a device copy").
    fn note_named(&self, copied: &Arc<Copied>, pending: &Arc<Pending>) {
        self.note(copied, |u| {
            if !u.named.iter().any(|named| Arc::ptr_eq(named, pending)) {
                u.named.push(Arc::clone(pending));
            }
        });
    }

    /// The command buffer's blit reads `ranges` of `buffer`'s bytes, or writes them where
    /// `writes`: those ranges of its copy, where it lies over one, from the buffer's offset in
    /// its block, the copy's first byte being the block's, whether the buffer is the copy's own,
    /// a heap's in it or a pinned buffer in it. Of a Managed buffer with a device copy, whose
    /// work reads and writes the device copy, the ranges named to it and not yet taken alone
    /// (the module's docs, "Named to a device copy").
    pub(super) fn buffer_ranges(
        &self,
        buffer: &RtBuffer,
        writes: bool,
        ranges: impl IntoIterator<Item = Range<u64>>,
    ) {
        let Some(copied) = buffer.copied() else {
            return;
        };
        if let Some(pending) = buffer.pending() {
            self.note_named(copied, pending);
            return;
        }
        self.add_ranges(copied, writes, buffer.rt().offset(), ranges);
    }

    /// The command buffer reads, or writes where `writes`, `ranges` of the bytes from `offset` of
    /// `copied`, clamped to its length, each joined with those noted before (`Ranges::add`).
    fn add_ranges(
        &self,
        copied: &Arc<Copied>,
        writes: bool,
        offset: u64,
        ranges: impl IntoIterator<Item = Range<u64>>,
    ) {
        self.note(copied, |u| {
            let used = if writes { &mut u.writes } else { &mut u.reads };
            for bytes in ranges {
                if *used == Ranges::All {
                    break;
                }
                let at = |byte: u64| {
                    offset
                        .saturating_add(byte)
                        .min(copied.len.to_u64())
                        .to_usize()
                };
                let bytes = at(bytes.start)..at(bytes.end);
                if !bytes.is_empty() {
                    used.add(bytes);
                }
            }
        });
    }

    /// The command buffer reads, or writes where `writes`, the bytes `span` names of `copied`,
    /// its range from its offset ([`Self::add_ranges`]); every byte where `span` is `None`.
    fn add_span(&self, copied: &Arc<Copied>, writes: bool, span: Option<(u64, Range<u64>)>) {
        match span {
            Some((offset, range)) => {
                self.add_ranges(copied, writes, offset, std::iter::once(range));
            }
            None => self.add(Some(copied), writes),
        }
    }

    /// The command buffer uses `buffer` where its work can write it (bound to a shader's slot, a
    /// visibility result buffer): its bytes in its copy, where it lies over one
    /// ([`Self::buffer_ranges`]).
    pub(super) fn buffer(&self, buffer: &RtBuffer) {
        self.buffer_ranges(buffer, true, std::iter::once(0..buffer.byte_length()));
    }

    /// The command buffer synchronizes `buffer` (`synchronizeResource:`): every byte of it in
    /// its copy, where it lies over one, in a use that writes them, for rt's copy of a device
    /// copy into them; the ranges named to it and not yet taken too, where it has a device copy
    /// (the module's docs, "Named to a device copy").
    pub(super) fn buffer_synchronized(&self, buffer: &RtBuffer) {
        let Some(copied) = buffer.copied() else {
            return;
        };
        if let Some(pending) = buffer.pending() {
            self.note_named(copied, pending);
        }
        self.buffer_whole(copied, buffer);
    }

    /// Every byte of `buffer`, which lies over `copied`, in a use that writes them.
    fn buffer_whole(&self, copied: &Arc<Copied>, buffer: &RtBuffer) {
        let whole = std::iter::once(0..buffer.byte_length());
        self.add_ranges(copied, true, buffer.rt().offset(), whole);
    }

    /// The command buffer's work reads `buffer` alone (as indices, as an indirect or tessellation
    /// factor buffer): its bytes in its copy, where it lies over one ([`Self::buffer_ranges`]).
    pub(super) fn buffer_read(&self, buffer: &RtBuffer) {
        self.buffer_ranges(buffer, false, std::iter::once(0..buffer.byte_length()));
    }

    /// The command buffer's work uses `texture`, writing where `writes`: the bytes of its copy it
    /// lies over, where it lies over a buffer that lives ([`texture_span`]), from the buffer's
    /// offset in the copy's block; every byte of the copy where it lies over no buffer (a heap's
    /// texture) or over one that went. Over a Managed buffer with a device copy, whose work reads
    /// and writes the device copy, the ranges named to the buffer and not yet taken alone (the
    /// module's docs, "Named to a device copy").
    pub(super) fn texture(&self, texture: &super::texture::RtTexture, writes: bool) {
        let Some(copied) = texture.copied() else {
            return;
        };
        let over = texture.over().and_then(|(buffer, _)| buffer.upgrade());
        if let Some(pending) = over.as_ref().and_then(|buffer| buffer.pending()) {
            self.note_named(copied, pending);
            return;
        }
        self.texture_bytes(copied, texture, writes);
    }

    /// The command buffer synchronizes `texture` (`synchronizeResource:`,
    /// `synchronizeTexture:slice:level:`): the bytes of its copy it lies over ([`Self::texture`]),
    /// in a use that writes them, for rt's copy into them; the ranges named to the buffer it lies
    /// over and not yet taken too, where that buffer has a device copy (the module's docs, "Named
    /// to a device copy").
    pub(super) fn texture_synchronized(&self, texture: &super::texture::RtTexture) {
        let Some(copied) = texture.copied() else {
            return;
        };
        let over = texture.over().and_then(|(buffer, _)| buffer.upgrade());
        if let Some(pending) = over.as_ref().and_then(|buffer| buffer.pending()) {
            self.note_named(copied, pending);
        }
        self.texture_bytes(copied, texture, true);
    }

    /// The bytes of `copied` that `texture`, which lies over it, lies over ([`texture_span`]),
    /// writing where `writes`.
    fn texture_bytes(
        &self,
        copied: &Arc<Copied>,
        texture: &super::texture::RtTexture,
        writes: bool,
    ) {
        let over = texture.over().and_then(|(buffer, bytes)| {
            let buffer = buffer.upgrade()?;
            Some((buffer.rt().offset(), buffer.byte_length(), bytes))
        });
        self.add_span(copied, writes, texture_span(over, texture.is_two_plane()));
    }

    /// The command buffer uses `heap`, whose resources its work can write: its copy, where it lies
    /// over one.
    pub(super) fn heap(&self, heap: &RtHeap) {
        self.add(heap.copied(), true);
    }

    /// The command buffer declares `resource` for `usage` (`useResource:usage:`): its byte span
    /// within its copy, where it lies over one, in a use that can write it unless `usage` is reads
    /// alone (`MTLResourceUsageRead`, `Sample`).
    pub(super) fn resource(&self, resource: &ResourceRef<'_, RtPlatform>, usage: u64) {
        let reads_alone = usage != 0 && usage & !(USAGE_READ | USAGE_SAMPLE) == 0;
        match resource {
            ResourceRef::Buffer(buffer) if reads_alone => self.buffer_read(buffer),
            ResourceRef::Buffer(buffer) => self.buffer(buffer),
            ResourceRef::Texture(texture) => self.texture(texture, !reads_alone),
            ResourceRef::Icb(_) => {}
        }
    }

    /// Adds every escaped copy of `escapes` as a use writing where `writes` (the module's docs, "And
    /// for every command buffer of its process once it escaped"), and collects both escaped copies
    /// and escaped non-coherent host-pointer imports for [`declare`] to name to rt.
    pub(super) fn escaped(
        &self,
        escapes: &crate::core::platform::command::EscapedCopies,
        writes: bool,
    ) -> Escaped {
        let mut out = Escaped::default();
        for item in escapes.copies() {
            match item.downcast::<Copied>() {
                Ok(copied) => {
                    self.add(Some(&copied), writes);
                    out.copies.push(copied);
                }
                Err(item) => {
                    if let Ok(import) = item.downcast::<EscapedImport>() {
                        out.imports.push(import);
                    }
                }
            }
        }
        out
    }

    /// The copies used, taken: none is used since.
    pub(super) fn take(&self) -> Vec<CopyUse> {
        std::mem::take(&mut *self.0.lock())
    }
}

/// Demotes each copy's `writes` to read-only where `rt` proved this command buffer never writes
/// the copy's block (the module's docs, "Refined by what rt's recorded commands actually write").
pub(super) fn refine_writes(copies: &mut [CopyUse], rt: &rt::CommandBuffer, writes_unbound: bool) {
    refine_writes_with(copies, writes_unbound, |copied| {
        copied.block().is_none_or(|block| rt.wrote_block(block.id))
    });
}

/// [`refine_writes`] parameterised by `writes_unbound` and `written`, for unit testing without a
/// Vulkan device.
fn refine_writes_with(
    copies: &mut [CopyUse],
    writes_unbound: bool,
    mut written: impl FnMut(&Copied) -> bool,
) {
    if writes_unbound {
        return;
    }
    for u in copies.iter_mut() {
        if u.is_written() && !written(&u.copied) {
            u.writes_live = false;
        }
    }
}

/// Escaped resources collected from a process's [`EscapedCopies`] at commit: CPU-copied blocks
/// (which also enter `Used` for copy-in/merge-back) and direct non-coherent host-pointer imports
/// (which need only `per-block` cache-maintenance declarations).
#[derive(Default)]
pub(super) struct Escaped {
    copies: Vec<Arc<Copied>>,
    imports: Vec<Arc<EscapedImport>>,
}

/// Declares to rt each of `escaped`, the copies and imports a commit of `commands` syncs (the
/// module's docs, "Declared to rt"): when `writes` is true, rt's `use_heap` of each one's block in
/// a serial compute encoder with no dispatch; when false, rt's `declare_read_block` directly on
/// `commands` (flushed before submission, no completion invalidate). Then counted
/// ([`DECLARATIONS_CODE`], [`DECLARING_COMMITS_CODE`]). Nothing where none holds a block of rt's.
/// Err: rt's refusal of the encoder or of a declaration (a command buffer committed, an encoder
/// open), which refuses the commit as well.
pub(super) fn declare(
    commands: &rt::CommandBuffer,
    escaped: &Escaped,
    writes: bool,
) -> Result<(), rt::Error> {
    let mut blocks: Vec<rt::BlockId> = (escaped.copies.iter())
        .filter_map(|copied| copied.block().map(|block| block.id))
        .chain(escaped.imports.iter().map(|import| import.block_id()))
        .collect();
    blocks.sort_unstable();
    blocks.dedup();
    if blocks.is_empty() {
        return Ok(());
    }
    if writes {
        let mut encoder = commands.compute_command_encoder(rt::DispatchType::Serial)?;
        for &id in &blocks {
            encoder.use_heap(id)?;
        }
        encoder.end_encoding();
    } else {
        for &id in &blocks {
            commands.declare_read_block(id)?;
        }
    }
    DECLARATIONS.count_by(blocks.len().to_u64());
    DECLARING_COMMITS.count();
    Ok(())
}

/// Whether the completion of the command buffer that uses `copies` has one to sync
/// ([`merging`]): a use that can write a copy whose GPU writes reach its pages, which it merges
/// back, or one of unchanging pages, which it writes again. A copy of other read-only pages is
/// synced at the commits instead ("Writes dropped").
pub(super) fn writes(copies: &[CopyUse]) -> bool {
    copies
        .iter()
        .any(|u| u.is_written() && u.copied.kind != Kind::Drops)
}

/// Counts a render pass `sel` made whose attachments lie in the blocks `blocks` where one is a
/// live copy whose GPU writes are dropped ([`STORE_OUTS_CODE`]); the process's first with a line.
pub(super) fn store_outs(sel: &'static str, mut blocks: impl Iterator<Item = rt::BlockId>) {
    if !any() || !blocks.any(drops) {
        return;
    }
    crate::answer::count_kind(STORE_OUTS_CODE);
    if !STORE_OUT_SAID.swap(true, Ordering::Relaxed) {
        log::warn!(
            target: super::TARGET,
            "{sel}: a render pass stores into a texture over pages whose GPU writes are dropped; \
             the store is dropped with them, as the 5300M and the UHD 630 drop it, where the M3 \
             Max's GPU faults it ({STORE_OUTS_CODE}), counted from here"
        );
    }
}

/// Whether the process logged its first render pass over a copy whose writes are dropped.
static STORE_OUT_SAID: AtomicBool = AtomicBool::new(false);

/// Writes into each of `copies`, those a command buffer uses, the bytes the CPU changed in its
/// pages since they last agreed, or, into a copy of pages whose GPU writes are dropped, the chunks
/// its uses reach or the whole of the pages ("Writes dropped"), gives each chunk a use that can
/// write it reaches its base where it has none ("The base"), and counts them: at its commit,
/// before rt is handed it. Nothing where it uses none.
#[cfg(test)]
pub(super) fn copy_in(copies: &[CopyUse]) {
    sync_in_part(copies, true, None, false);
}

/// [`copy_in`] for one part of a guest command buffer, reusing read-only [`Kind::Merges`] chunks
/// already synced by earlier parts in `synced` and recording newly synced read-only chunks when
/// `record` is true (more parts may follow).
pub(super) fn copy_in_part(copies: &[CopyUse], synced: &PartSynced, record: bool) {
    let active = (record || !synced.is_empty()).then_some(synced);
    sync_in_part(copies, true, active, record);
}

/// [`copy_in`] at a commit (`commit`), counted as one, or before a write of the CPU's through rt
/// ([`before_cpu_write`]), counted as a commit's copy in is, as no commit.
fn sync_in(copies: &[CopyUse], commit: bool) {
    sync_in_part(copies, commit, None, false);
}

fn sync_in_part(copies: &[CopyUse], commit: bool, part_synced: Option<&PartSynced>, record: bool) {
    if copies.is_empty() {
        return;
    }
    if copies
        .iter()
        .all(|u| matches!(u.copied.kind, Kind::Unchanging { .. }))
    {
        if commit {
            let at = kind_at(Kind::Unchanging {
                copy_on_write: false,
            });
            COMMITS[at].count();
        }
        return;
    }
    let clock = crate::os::OsClock::new();
    let began = clock.now_mono();
    let mut tally = Tally::default();
    for u in copies {
        if matches!(u.copied.kind, Kind::Unchanging { .. }) {
            tally.kinds[kind_at(u.copied.kind)].0 = true;
            continue;
        }
        // Uses of Managed buffers with a device copy alone, none of whose ranges was pending.
        if u.reads.is_empty() && u.writes.is_empty() {
            continue;
        }
        let at = clock.now_mono();
        // A write needs the pre-submit CPU bytes in the base too. Otherwise merge_back
        // would see those bytes as CPU writes made during the submission.
        let writes = u.is_written().then_some(&u.writes);
        let copied_in = if u.copied.kind == Kind::Merges {
            if let Some(part) = part_synced {
                if u.is_written() || u.had_named {
                    part.remove(&u.copied);
                    u.copied
                        .copy_in_use(u.reads.chunks(&u.writes, u.copied.len), writes)
                } else if let Some(already) = part.lookup(&u.copied) {
                    let missing =
                        subtract_chunks(u.reads.chunks(&u.writes, u.copied.len), &already);
                    if missing.is_empty() {
                        (0, 0)
                    } else {
                        let res = u.copied.copy_in_use(missing.into_iter(), None);
                        if record {
                            part.record(&u.copied, &u.reads, &u.writes);
                        }
                        res
                    }
                } else {
                    let res = u
                        .copied
                        .copy_in_use(u.reads.chunks(&u.writes, u.copied.len), None);
                    if record {
                        part.record(&u.copied, &u.reads, &u.writes);
                    }
                    res
                }
            } else {
                u.copied
                    .copy_in_use(u.reads.chunks(&u.writes, u.copied.len), writes)
            }
        } else {
            u.copied
                .copy_in_use(u.reads.chunks(&u.writes, u.copied.len), writes)
        };
        tally.note(&u.copied, copied_in, (&clock, at));
    }
    tally.count(commit);
    synced(&IN_BYTES, tally.written, &clock, began);
}

/// Before rt writes `texture`'s bytes on the CPU outside any command buffer (`replaceRegion:`),
/// where it lies over a copy: the chunks it lies over are synced as a commit's use that can
/// write them syncs them, so each has its base, and the bytes written stay in the copy until a
/// completion whose work can write them writes them into the pages (the module's docs, "Written
/// on the CPU through rt").
pub(super) fn before_cpu_write(texture: &super::texture::RtTexture) {
    let Some(copied) = texture.copied() else {
        return;
    };
    let used = Used::default();
    used.texture_bytes(copied, texture, true);
    sync_in(&used.take(), false);
}

/// [`before_cpu_write`] of `buffer`'s bytes, before the platform writes them on the CPU through
/// rt's mapping of its block, where it lies in a copy's: a buffer made with bytes, not no-copy,
/// that the device placed at its pin in a copy's block (the module's docs, "Written on the CPU
/// through rt").
pub(super) fn before_cpu_write_of_buffer(buffer: &RtBuffer) {
    let Some(copied) = buffer.copied() else {
        return;
    };
    let used = Used::default();
    used.buffer_whole(copied, buffer);
    sync_in(&used.take(), false);
}

/// Tracks writing commits in flight over [`Kind::Drops`] copies so their `writers_in_flight` count
/// is always released when the command buffer completes or is dropped on a refused commit.
struct InFlightDrops(Vec<Arc<Copied>>);

impl InFlightDrops {
    fn new(copies: &[CopyUse]) -> InFlightDrops {
        let tracked: Vec<Arc<Copied>> = copies
            .iter()
            .filter(|u| u.is_written() && u.copied.kind == Kind::Drops)
            .map(|u| {
                u.copied.writers_in_flight.fetch_add(1, Ordering::AcqRel);
                u.copied.gpu_dirty.store(true, Ordering::Release);
                Arc::clone(&u.copied)
            })
            .collect();
        InFlightDrops(tracked)
    }
}

impl Drop for InFlightDrops {
    fn drop(&mut self) {
        for copied in &self.0 {
            copied.gpu_dirty.store(true, Ordering::Release);
            copied.writers_in_flight.fetch_sub(1, Ordering::AcqRel);
        }
    }
}

/// A Managed buffer at `offset` in `copied`'s block, of which rt keeps a device copy, named
/// `bytes` of its own changed (`didModifyRange:`): the chunks of the pages they reach are copied in
/// now ([`Copied::copy_in`]), before rt is told, as at a commit that reads them, and counted as a
/// commit's copy in is, as no commit. rt copies the bytes named from the copy into its device copy
/// at the first commit of a command buffer that names the buffer, which syncs them again as they
/// are pending ([`Pending`]; the module's docs, "Named to a device copy").
pub(super) fn modified(copied: &Copied, offset: u64, bytes: Range<u64>) {
    let at = |byte: u64| {
        offset
            .saturating_add(byte)
            .min(copied.len.to_u64())
            .to_usize()
    };
    let bytes = at(bytes.start)..at(bytes.end);
    if bytes.is_empty() {
        return;
    }
    let mut named = Ranges::EMPTY;
    named.add(bytes);
    let clock = crate::os::OsClock::new();
    let began = clock.now_mono();
    let mut tally = Tally::default();
    let copied_in = copied.copy_in(named.chunks(&Ranges::EMPTY, copied.len));
    tally.note(copied, copied_in, (&clock, began));
    tally.count(false);
    synced(&IN_BYTES, tally.written, &clock, began);
}

/// A Managed buffer of which rt keeps a device copy, about to be made at `offset` in `copied`'s
/// block, a copy made before it, with its first `length` bytes the pages': they are copied in now,
/// before rt hears of the buffer, as at a name ([`modified`]), since rt fills its device copy with
/// them from the copy at the next commit of any command buffer, which need not use it (the
/// module's docs, "Named to a device copy").
pub(super) fn made(copied: &Copied, offset: u64, length: u64) {
    modified(copied, offset, 0..length);
}

/// The ranges named to a Managed buffer's device copy and not yet taken (`didModifyRange:`), as
/// ranges of the bytes of the copy it lies over from the copy's first: the buffer's own
/// (`RtBuffer::pending`), which go with it, taken into the bytes a use of it reads at the next
/// commit whose command buffer uses it ([`take_named`]; the module's docs, "Named to a device
/// copy").
pub(super) struct Pending {
    /// The buffer's bytes in the copy, which ranges apart from [`MAX_RANGES`] others become.
    span: Range<usize>,
    /// The ranges named and not yet taken, by start, never every byte of the copy.
    named: Mutex<Ranges>,
}

impl Pending {
    /// None pending, for the buffer of `length` bytes at `offset` in `copied`'s block.
    pub(super) fn new(copied: &Copied, offset: u64, length: u64) -> Pending {
        let at = |byte: u64| byte.min(copied.len.to_u64()).to_usize();
        Pending {
            span: at(offset)..at(offset.saturating_add(length)),
            named: Mutex::new(Ranges::EMPTY),
        }
    }

    /// `bytes` of the buffer's own named, after rt was told.
    pub(super) fn name(&self, bytes: Range<u64>) {
        let at = |byte: u64| {
            self.span
                .start
                .saturating_add(byte.to_usize())
                .min(self.span.end)
        };
        let bytes = at(bytes.start)..at(bytes.end);
        if !bytes.is_empty() {
            let mut ranges = Ranges::EMPTY;
            ranges.add(bytes);
            self.add(&ranges);
        }
    }

    /// Pending runs of chunks. Fall back to the buffer's entire span
    /// where they lie apart from [`MAX_RANGES`] others.
    fn add(&self, ranges: &Ranges) {
        let mut named = self.named.lock();
        if let Ranges::Known(runs) = ranges {
            for run in runs {
                named.add_chunks(run.clone());
            }
            if *named != Ranges::All {
                return;
            }
        }
        *named = Ranges::EMPTY;
        named.add(self.span.clone());
    }

    /// The ranges pending, taken: none is pending since.
    fn take(&self) -> Ranges {
        std::mem::replace(&mut *self.named.lock(), Ranges::EMPTY)
    }
}

/// The ranges a commit took of the buffers its uses name ([`take_named`]), for a commit rt
/// refuses to name again.
#[must_use = "a commit rt refuses gives them back"]
pub(super) struct Taken(Vec<(Arc<Pending>, Ranges)>);

impl Taken {
    /// Names again what was taken, for the next commit that uses each buffer: rt's commit was
    /// refused, and rt's ranges are named still.
    pub(super) fn give_back(self) {
        for (pending, ranges) in self.0 {
            pending.add(&ranges);
        }
    }
}

/// At a commit, before rt is handed its command buffer: the ranges pending of each Managed buffer
/// with a device copy that `copies`, its uses, name ([`CopyUse::named`]), taken into the bytes the
/// use of its copy reads, as rt takes them into the device copy at this commit, the first that
/// names the buffer since they were named (the module's docs, "Named to a device copy"). What was
/// taken, for [`Taken::give_back`].
pub(super) fn take_named(copies: &mut [CopyUse]) -> Taken {
    let mut taken = Vec::new();
    for u in copies.iter_mut() {
        for pending in std::mem::take(&mut u.named) {
            let ranges = pending.take();
            let Ranges::Known(list) = &ranges else {
                continue;
            };
            if list.is_empty() {
                continue;
            }
            for run in list {
                u.reads.add_chunks(run.clone());
            }
            u.had_named = true;
            taken.push((pending, ranges));
        }
    }
    Taken(taken)
}

/// The completed handler, to run first of a command buffer's, that writes back into the pages
/// of each of `copies`, those it uses, that a use of it can write the bytes the GPU changed in
/// the copy, or writes the whole of one of unchanging pages again from them (the module's docs),
/// and that holds every one of `copies` until it ran ("Released"); `None` where it uses none.
/// Where `flights`, its device's, has seen a reset begin or end since `resets`, the count as the
/// command buffer was made, it writes nothing back into the pages ("Not after a reset").
pub(super) fn merging(
    copies: &[CopyUse],
    flights: Arc<super::fault::Flights>,
    resets: u64,
) -> Option<impl FnOnce(&rt::CommandBuffer) + Send + 'static> {
    if copies.is_empty() {
        return None;
    }
    let tracked = InFlightDrops::new(copies);
    let copies = copies.to_vec();
    Some(move |_: &rt::CommandBuffer| {
        merge_back(&copies, flights.resets() != resets);
        drop(tracked);
    })
}

/// Writes back into the pages of each of `copies` that a use of it can write the bytes the GPU
/// changed in the copy, and writes the whole of a copy of unchanging pages again from them, and
/// counts them; of the others, a copy of read-only pages that may change among them, nothing.
/// After a reset (`reset`), it leaves the first kind's pages as they are, counting each
/// ([`SKIPPED_AT_RESET_CODE`]), the process's first with a line.
fn merge_back(copies: &[CopyUse], reset: bool) {
    if !writes(copies) {
        return;
    }
    let clock = crate::os::OsClock::new();
    let began = clock.now_mono();
    let mut tally = Tally::default();
    let mut skipped = 0_u64;
    for u in copies.iter().filter(|u| u.is_written()) {
        let at = clock.now_mono();
        let bytes = match u.copied.kind {
            Kind::Merges if reset => {
                skipped += 1;
                continue;
            }
            Kind::Merges => u
                .copied
                .merge_back(u.writes.chunks(&Ranges::EMPTY, u.copied.len)),
            Kind::Drops => continue,
            Kind::Unchanging { .. } => (u.copied.copy_whole(), u.copied.len.to_u64()),
        };
        tally.note(&u.copied, bytes, (&clock, at));
    }
    tally.count(false);
    let (merged, _, ns) = tally.kinds[kind_at(Kind::Merges)];
    if merged {
        MERGE_NS.count_by(ns);
    }
    synced(&BACK_BYTES, tally.written, &clock, began);
    if skipped > 0 {
        crate::answer::count_kind_by(SKIPPED_AT_RESET_CODE, skipped);
        if !SKIPPED_AT_RESET_SAID.swap(true, Ordering::Relaxed) {
            log::info!(
                target: super::TARGET,
                "a command buffer made before the device's reset completed after it: the GPU's \
                 writes to the guest's pages it copied are not written back, as the pages are \
                 the rebooted guest's ({SKIPPED_AT_RESET_CODE}), counted from here"
            );
        }
    }
}

/// Whether the process logged its first copy left unmerged after a reset ([`merge_back`]).
static SKIPPED_AT_RESET_SAID: AtomicBool = AtomicBool::new(false);

/// Counts a sync's `written` bytes by `counter`, and its time since `began` on `clock`.
fn synced(counter: &'static Counter, written: u64, clock: &crate::os::OsClock, began: MonoTime) {
    counter.count_by(written);
    let took = clock.now_mono().saturating_duration_since(began).as_nanos();
    SYNC_NS.count_by(u64::try_from(took).unwrap_or(u64::MAX));
}

/// A copy's base (the module's docs, "The base"), in a module of its own, whose words, which hold
/// no value until their chunk is given its base, are reached only through its table of the chunks
/// given theirs.
mod base {
    use std::mem::MaybeUninit;

    use super::WORDS;

    /// The words a mark fills in the tests until their chunk is given its base, so a read of a
    /// chunk given none would change what a sync writes and counts
    /// (`a_chunk_with_no_base_is_never_read_as_one`).
    #[cfg(test)]
    const UNGIVEN: u64 = 0x5a5a_5a5a_5a5a_5a5a;

    /// For each chunk of a copy's pages, the bytes the pages and the copy last agreed on, where a
    /// use that can write the copy has reached the chunk.
    pub(super) struct Base {
        /// A word per 8 bytes of the pages, taken whole as the copy is made, a chunk's [`WORDS`]
        /// written as it is given its base and never read before; none for a copy of pages whose
        /// GPU writes are dropped.
        words: Box<[MaybeUninit<u64>]>,
        /// By chunk, whether it was given its base: the only way to its words.
        given: Box<[bool]>,
        /// How many chunks were given theirs.
        made: usize,
    }

    impl Base {
        /// The base of `chunks` chunks, none given its base: its words taken, none written, so the
        /// host backs none of their pages until a chunk is given its base where it backs a page at
        /// its first write. `None` where the process has no memory for it.
        pub(super) fn new(chunks: usize) -> Option<Base> {
            let mut words: Vec<MaybeUninit<u64>> = Vec::new();
            words.try_reserve_exact(chunks.checked_mul(WORDS)?).ok()?;
            // SAFETY: the capacity holds the words, which as `MaybeUninit` need no value.
            unsafe { words.set_len(chunks * WORDS) };
            #[cfg(test)]
            words.fill(MaybeUninit::new(UNGIVEN));
            let mut given = Vec::new();
            given.try_reserve_exact(chunks).ok()?;
            given.resize(chunks, false);
            Some(Base {
                words: words.into_boxed_slice(),
                given: given.into_boxed_slice(),
                made: 0,
            })
        }

        /// How many chunks it is of.
        #[cfg(test)]
        pub(super) fn chunks(&self) -> usize {
            self.given.len()
        }

        /// How many chunks were given their base.
        pub(super) fn made(&self) -> usize {
            self.made
        }

        /// Whether `chunk` was given its base.
        pub(super) fn is_given(&self, chunk: usize) -> bool {
            self.given.get(chunk) == Some(&true)
        }

        /// `chunk`'s base, where it was given one.
        pub(super) fn of(&mut self, chunk: usize) -> Option<&mut [u64; WORDS]> {
            if !self.is_given(chunk) {
                return None;
            }
            let words = self.words.get_mut(chunk * WORDS..(chunk + 1) * WORDS)?;
            // SAFETY: a chunk given its base had its `WORDS` words written whole (`give`), and
            // `[MaybeUninit<u64>; WORDS]` has `[u64; WORDS]`'s layout.
            Some(unsafe { &mut *words.as_mut_ptr().cast::<[u64; WORDS]>() })
        }

        /// Gives `chunk` its base, `bytes`, where it has none: whether it did.
        pub(super) fn give(&mut self, chunk: usize, bytes: &[u64; WORDS]) -> bool {
            if self.is_given(chunk) {
                return false;
            }
            let Some(words) = self.words.get_mut(chunk * WORDS..(chunk + 1) * WORDS) else {
                return false;
            };
            for (word, &value) in words.iter_mut().zip(bytes) {
                *word = MaybeUninit::new(value);
            }
            if let Some(given) = self.given.get_mut(chunk) {
                *given = true;
                self.made += 1;
            }
            true
        }
    }
}

use base::Base;

/// A copy of pages and its base (the module's docs).
pub struct Copied {
    /// The pages' first byte.
    home: NonNull<u8>,
    /// The copy's first byte.
    copy: NonNull<u8>,
    /// The base ([`Base`]); none for a copy of pages whose GPU writes are dropped, whose lock its
    /// writes of the pages' bytes take all the same.
    base: Mutex<Base>,
    /// What it does with the GPU's writes and the CPU's ([`Kind`]).
    kind: Kind,
    /// The guest's why the pages of a copy of read-only pages that may change are not unchanging,
    /// as its import was made (`crate::core::platform::values::pages_why`), which it is counted
    /// by; 0 for any other.
    why: u8,
    /// The bytes of the pages it copies.
    len: usize,
    /// The copy's memory, rt's Shared block taken for it alone ([`import`]), whose handle keeps
    /// it until the copy goes; `None` in the tests, whose memory is their own.
    block: Option<rt::Block>,
    /// What runs as the copy goes, after it stopped syncing ([`import`]'s `release`).
    release: Mutex<Option<NoCopyDeallocator>>,
    /// For [`Kind::Drops`]: whether a command buffer whose uses can write the copy was committed
    /// since the copy was last written whole with none in flight ([`Self::copy_drops`]).
    gpu_dirty: AtomicBool,
    /// For [`Kind::Drops`]: how many committed command buffers with a writing use are still in
    /// flight over this copy.
    writers_in_flight: AtomicUsize,
}

// SAFETY: the pointers are to the pages, which stay mapped until the copy's release runs, and to
// the copy's memory, the copy's own, which its `block` keeps; each is read and written only under
// the base's lock, or by rt through its block.
unsafe impl Send for Copied {}
// SAFETY: as for `Send`.
unsafe impl Sync for Copied {}

impl Drop for Copied {
    /// No longer live, then its release (the module's docs, "Released"); its block goes back to
    /// rt after, with its handle. No sync runs: each holds the copy.
    fn drop(&mut self) {
        if let Some(block) = &self.block {
            let mut copies = COPIES.lock();
            let ours = (copies.get(&block.id)).is_some_and(|e| std::ptr::eq(e.copy.as_ptr(), self));
            let gone = ours.then(|| copies.remove(&block.id)).flatten();
            drop(copies);
            if gone.is_some() {
                LIVE.fetch_sub(1, Ordering::Release);
                LIVE_BYTES[0].fetch_sub(block.len, Ordering::AcqRel);
                let made = self.base.get_mut().made();
                BASE_BYTES[0].fetch_sub((made * CHUNK).to_u64(), Ordering::AcqRel);
            }
        }
        let release = self.release.lock().take();
        if let Some(release) = release {
            release();
        }
    }
}

impl Copied {
    /// The block of rt's that holds the copy; `None` in the tests, whose memory is their own.
    pub(super) fn block(&self) -> Option<&rt::Block> {
        self.block.as_ref()
    }

    /// The bytes its base holds, its chunks' ([`BASE_MOST_KIB_CODE`]).
    #[cfg(test)]
    fn base_bytes(&self) -> u64 {
        (self.base.lock().made() * CHUNK).to_u64()
    }

    /// A copy of the `len` bytes at `home` in the memory `block` holds where given, whose first
    /// byte is `copy` and which holds `cap` bytes, the copy's bytes past `len` zeros, and the
    /// memory of its base, with no chunk given its base yet ("The base"), of `kind` (one whose GPU
    /// writes are dropped with no base), counted by no why; `None` where `len` is 0, no whole
    /// number of chunks or past `cap`, or where the process has no memory for the base.
    ///
    /// # Safety
    ///
    /// The `len` bytes at `home` are mapped readable until the copy goes, and writable too unless
    /// `kind` drops the GPU's writes; the `cap` bytes at `copy`, 8-aligned, are memory of the
    /// copy's alone, mapped readable and writable until the copy goes.
    unsafe fn new(
        home: NonNull<u8>,
        len: usize,
        kind: Kind,
        (copy, cap, block): (NonNull<u8>, usize, Option<rt::Block>),
    ) -> Option<Copied> {
        if len == 0 || !len.is_multiple_of(CHUNK) || len > cap {
            return None;
        }
        let chunks = match kind {
            Kind::Drops | Kind::Unchanging { .. } => 0,
            Kind::Merges => len / CHUNK,
        };
        let base = Base::new(chunks)?;
        // SAFETY: the pages' `len` bytes are readable, and the copy's `cap` bytes memory of the
        // copy's own (the caller's).
        unsafe {
            std::ptr::copy_nonoverlapping(home.as_ptr(), copy.as_ptr(), len);
            copy.as_ptr().add(len).write_bytes(0, cap - len);
        }
        Some(Copied {
            home,
            copy,
            base: Mutex::new(base),
            kind,
            why: 0,
            len,
            block,
            release: Mutex::new(None),
            gpu_dirty: AtomicBool::new(false),
            writers_in_flight: AtomicUsize::new(0),
        })
    }

    /// Writes into the copy the bytes of the pages that differ from the base in `chunks`, by
    /// rising chunk, the copy standing for a chunk's base where it has none, and the base takes
    /// them; and gives each chunk of the use's `writes`, where a use can write the copy, which
    /// `chunks` hold, its base where it has none: the pages' bytes its compare read, which the
    /// copy holds from then, never the pages read again, which the guest may have written since
    /// ("The base"); counted where the copy has a block ([`BASE_MOST_KIB_CODE`]). The bytes
    /// written and the bytes gone through. Into a copy of pages whose GPU writes are dropped, the
    /// chunks, or the whole of the pages where a use can write it ([`Self::copy_drops`]); nothing
    /// into one of unchanging pages ("Unchanging pages").
    fn copy_in_use(
        &self,
        chunks: impl Iterator<Item = Range<usize>>,
        writes: Option<&Ranges>,
    ) -> (u64, u64) {
        match self.kind {
            Kind::Merges => {}
            Kind::Drops => return self.copy_drops(chunks, writes.is_some()),
            Kind::Unchanging { .. } => return (0, 0),
        }
        let mut base = self.base.lock();
        let none = Ranges::EMPTY;
        let mut writes = writes.map(|set| set.chunks(&none, self.len).peekable());
        let (mut now, mut agreed) = ([0_u64; WORDS], [0_u64; WORDS]);
        let (mut written, mut scanned, mut made) = (0_u64, 0_u64, 0_usize);
        let mut runs = Runs::default();
        for chunk in chunks.flatten() {
            scanned += CHUNK.to_u64();
            let at = chunk * CHUNK;
            // An unchanged chunk still needs its first writable snapshot. Give it
            // exactly the bytes this compare reads, even if the guest writes again.
            let give =
                !base.is_given(chunk) && writes.as_mut().is_some_and(|runs| reaches(runs, chunk));
            // SAFETY: the chunk lies in the pages and in their copy, both live for the sync.
            let home = unsafe { self.home.as_ptr().add(at) };
            let copy = unsafe { self.copy.as_ptr().add(at) };
            let saved = base.of(chunk);
            // Until the first writable use the copy itself holds the agreed bytes.
            // Compare in place before taking a 4 KiB snapshot for the slow path.
            let baseline = saved
                .as_ref()
                .map_or(copy.cast_const(), |words| words.as_ptr().cast());
            // SAFETY: both ranges hold CHUNK readable bytes. The baseline lock spans the
            // comparison and a first writable use always takes its snapshot below.
            if !give && unsafe { chunk_matches(home, baseline) } {
                continue;
            }
            let was = saved.unwrap_or_else(|| {
                // SAFETY: the same CHUNK bytes are readable.
                unsafe { read_chunk(copy, &mut agreed) };
                &mut agreed
            });
            // SAFETY: as above. The guest may have written since the fast comparison.
            unsafe { read_chunk(home, &mut now) };
            if now != *was {
                runs.add(chunk);
                for (i, (word, was)) in now.iter().zip(was.iter_mut()).enumerate() {
                    if word != was {
                        // SAFETY: the word lies in the copy's first bytes, the length of the
                        // pages, 8-aligned as the copy is.
                        let to = unsafe { self.copy.as_ptr().add(at + 8 * i) };
                        // SAFETY: as above.
                        written += unsafe { store(to, *word, *was, None) };
                        *was = *word;
                    }
                }
            }
            if give {
                #[cfg(test)]
                BEFORE_GIVE.with_borrow_mut(|hook| {
                    if let Some(hook) = hook {
                        hook(chunk);
                    }
                });
                made += usize::from(base.give(chunk, &now));
            }
        }
        if made > 0 && self.block.is_some() {
            gauge_rose(&BASE_BYTES, BASE_MOST_KIB_CODE, (made * CHUNK).to_u64());
        }
        // Announced while the baseline still reads as taken: a second sync cannot see the bytes
        // as already synced, and submit a texture read, before rt learns of the write. The lock
        // order is a copy's baseline then rt's work lock; no path holds rt's work lock and takes
        // a copy's (rt runs the platform's handlers with no lock held).
        runs.announce(self);
        drop(base);
        (written, scanned)
    }

    /// Syncs a read-only use of `self` over `chunks`.
    fn copy_in(&self, chunks: impl Iterator<Item = Range<usize>>) -> (u64, u64) {
        self.copy_in_use(chunks, None)
    }

    /// Writes the pages into a copy of them whose GPU writes are dropped ("Writes dropped"), for
    /// uses that reach `chunks` and can write it where `writes`: the whole of the pages where they
    /// can write it, where a command buffer whose uses can write it is in flight
    /// (`writers_in_flight`), or where one was committed since the last whole write made with none
    /// in flight (`gpu_dirty`); else each chunk of `chunks` as it is, with no compare. The bytes
    /// written, twice.
    fn copy_drops(&self, chunks: impl Iterator<Item = Range<usize>>, writes: bool) -> (u64, u64) {
        let held = self.base.lock();
        if writes {
            self.gpu_dirty.store(true, Ordering::Release);
            let len = self.copy_whole_locked();
            // Announced before the baseline lock goes, as in `copy_in_use`: a second sync must
            // not submit a texture read before rt learns of the write.
            self.announce(0..self.len);
            drop(held);
            return (len, len);
        }
        let dirty = self.gpu_dirty.swap(false, Ordering::AcqRel);
        if dirty || self.writers_in_flight.load(Ordering::Acquire) > 0 {
            let len = self.copy_whole_locked();
            if self.writers_in_flight.load(Ordering::Acquire) > 0 {
                self.gpu_dirty.store(true, Ordering::Release);
            }
            self.announce(0..self.len);
            drop(held);
            return (len, len);
        }
        let mut written = 0_u64;
        let mut runs = Runs::default();
        for run in chunks {
            let (at, past) = (run.start * CHUNK, (run.end * CHUNK).min(self.len));
            if at >= past {
                continue;
            }
            runs.add_run(run.start..past.div_ceil(CHUNK));
            // SAFETY: the run's bytes lie in the pages, readable until the copy goes, and in the
            // copy's first `len` bytes, its own (`new`'s contract); a raw copy, as memory others
            // write at any time is read.
            unsafe {
                std::ptr::copy_nonoverlapping(
                    self.home.as_ptr().add(at),
                    self.copy.as_ptr().add(at),
                    past - at,
                );
            }
            written += (past - at).to_u64();
        }
        drop(held);
        runs.announce(self);
        (written, written)
    }

    /// Writes into the pages the bytes of the copy that differ from the base where the pages'
    /// still are the base's, and the base takes the copy's: the bytes written and the bytes gone
    /// through. A chunk with no base, which a use that can write it gives one at its commit, is
    /// left as it is ("The base").
    fn merge_back(&self, chunks: impl Iterator<Item = Range<usize>>) -> (u64, u64) {
        let mut base = self.base.lock();
        let (mut gpu, mut cpu) = ([0_u64; WORDS], [0_u64; WORDS]);
        let mut written = 0;
        let mut scanned = 0;
        for chunk in chunks.flatten() {
            let Some(was) = base.of(chunk) else {
                continue;
            };
            scanned += CHUNK.to_u64();
            let at = chunk * CHUNK;
            // SAFETY: the chunk lies in the copy's first bytes, the length of the pages.
            if unsafe { chunk_matches(self.copy.as_ptr().add(at), was.as_ptr().cast()) } {
                continue;
            }
            // SAFETY: as above.
            unsafe { read_chunk(self.copy.as_ptr().add(at), &mut gpu) };
            if gpu == *was {
                continue;
            }
            // SAFETY: the chunk lies in the pages, mapped until the copy goes.
            unsafe { read_chunk(self.home.as_ptr().add(at), &mut cpu) };
            let words = gpu.iter().zip(cpu.iter()).zip(was.iter_mut());
            for (i, ((gpu, cpu), was)) in words.enumerate() {
                if gpu != was {
                    // SAFETY: the word lies in the pages, 8-aligned as they are.
                    let to = unsafe { self.home.as_ptr().add(at + 8 * i) };
                    // SAFETY: as above.
                    written += unsafe { store(to, *gpu, *was, Some(*cpu)) };
                    *was = *gpu;
                }
            }
        }
        (written, scanned)
    }

    /// Writes the whole of the pages into the copy again, the GPU's writes to it put back ("Writes
    /// dropped", "Unchanging pages"); the pages are never written: the bytes written.
    fn copy_whole(&self) -> u64 {
        let held = self.base.lock();
        let len = self.copy_whole_locked();
        // As `copy_in_use`: announced before the baseline lock goes.
        self.announce(0..self.len);
        drop(held);
        len
    }

    /// Announces to rt the host's write of the copy's bytes `bytes` ("Announced to rt"), once
    /// they are written: a texture over them in an image of its own takes them in before its
    /// next use. Nothing for a copy with no block of rt's (the tests'). `bytes` are the block's
    /// offset of the write, which is the copy's own byte offset (its block's first byte the copy's)
    /// and so a pinned buffer's, at its offset in the block.
    pub(super) fn announce(&self, bytes: Range<usize>) {
        if let Some(block) = &self.block {
            let _ = block.host_writes_done(bytes.start.to_u64(), bytes.end.to_u64());
        }
    }

    /// [`Self::copy_whole`] with [`Self::base`] already locked.
    fn copy_whole_locked(&self) -> u64 {
        // SAFETY: the pages' `len` bytes are readable until the copy goes (`new`'s contract), and
        // the copy's first `len` bytes its own; a raw copy, as memory others write at any time is
        // read.
        unsafe { std::ptr::copy_nonoverlapping(self.home.as_ptr(), self.copy.as_ptr(), self.len) };
        self.len.to_u64()
    }
}

/// The bytes of its copy a texture over a buffer lies over, as the buffer's offset in the copy's
/// block and the range of the buffer's bytes from it, of `over`, the buffer's offset, its length
/// and the bytes of it the texture lies over (`RtTexture::over`): those bytes, or every byte of
/// the buffer where the texture is rt's texture over both planes of a surface (`two_plane`),
/// whose bytes `over` names plane 0's of, or where it lies over none of them. `None` where it
/// lies over no buffer that lives, whose use reaches the whole of the copy.
fn texture_span(
    over: Option<(u64, u64, &Range<u64>)>,
    two_plane: bool,
) -> Option<(u64, Range<u64>)> {
    let (buf_offset, buf_len, range) = over?;
    let span = if two_plane || range.is_empty() {
        0..buf_len
    } else {
        range.clone()
    };
    Some((buf_offset, span))
}

/// The runs of chunks a sync wrote into a copy, joined where they touch, for its announcement to
/// rt ("Announced to rt"): past [`MAX_RUNS`] of them, the span from the first's start to the last's
/// end, which may name bytes no write changed, so that one sync makes at most that many calls.
#[derive(Default)]
struct Runs {
    runs: Vec<Range<usize>>,
    whole: Option<Range<usize>>,
}

/// The most runs of chunks a sync announces apart ([`Runs`]).
const MAX_RUNS: usize = 16;

impl Runs {
    /// The sync wrote chunk `chunk`.
    fn add(&mut self, chunk: usize) {
        self.add_run(chunk..chunk + 1);
    }

    /// The sync wrote the chunks `run`, which start at or after every chunk added before.
    fn add_run(&mut self, run: Range<usize>) {
        if let Some(whole) = &mut self.whole {
            whole.end = whole.end.max(run.end);
            return;
        }
        let full = self.runs.len() == MAX_RUNS;
        match self.runs.last_mut() {
            Some(last) if last.end >= run.start => last.end = last.end.max(run.end),
            _ if full => self.whole = Some(self.runs[0].start..run.end),
            _ => self.runs.push(run),
        }
    }

    /// Announces each run's bytes of `copied` to rt.
    fn announce(self, copied: &Copied) {
        let runs = self.whole.map_or(self.runs, |whole| vec![whole]);
        for run in runs {
            copied.announce(run.start * CHUNK..(run.end * CHUNK).min(copied.len));
        }
    }
}

/// Compares a `CHUNK` at `from` directly against `was` without copying to a stack buffer.
/// Returns `true` if all `CHUNK` bytes match; `false` as soon as a difference is observed.
///
/// # Safety
///
/// Both pointers are readable for `CHUNK` bytes.
unsafe fn chunk_matches(from: *const u8, b: *const u8) -> bool {
    #[cfg(target_arch = "aarch64")]
    {
        use std::arch::aarch64::{veorq_u8, vld1q_u8, vmaxvq_u32, vorrq_u8, vreinterpretq_u32_u8};
        const { assert!(CHUNK.is_multiple_of(64)) };
        let mut off = 0usize;
        while off < CHUNK {
            // SAFETY: `from` and `b` hold `CHUNK` readable bytes; `off + 64 <= CHUNK`.
            unsafe {
                let d0 = veorq_u8(vld1q_u8(from.add(off)), vld1q_u8(b.add(off)));
                let d1 = veorq_u8(vld1q_u8(from.add(off + 16)), vld1q_u8(b.add(off + 16)));
                let d2 = veorq_u8(vld1q_u8(from.add(off + 32)), vld1q_u8(b.add(off + 32)));
                let d3 = veorq_u8(vld1q_u8(from.add(off + 48)), vld1q_u8(b.add(off + 48)));
                let any = vorrq_u8(vorrq_u8(d0, d1), vorrq_u8(d2, d3));
                if vmaxvq_u32(vreinterpretq_u32_u8(any)) != 0 {
                    return false;
                }
            }
            off += 64;
        }
        true
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let src = from.cast::<u64>();
        let other = b.cast::<u64>();
        for i in 0..WORDS {
            // SAFETY: both ranges hold CHUNK = WORDS * 8 readable bytes.
            if unsafe { src.add(i).read_unaligned() != other.add(i).read_unaligned() } {
                return false;
            }
        }
        true
    }
}

/// The chunk at `from` read into `into` with a raw copy, as memory others write at any time is
/// read.
///
/// # Safety
///
/// `from` is `CHUNK` readable bytes.
unsafe fn read_chunk(from: *const u8, into: &mut [u64; WORDS]) {
    // SAFETY: the caller's, and `into` is `CHUNK` bytes of the caller's own.
    unsafe { std::ptr::copy_nonoverlapping(from, into.as_mut_ptr().cast::<u8>(), CHUNK) };
}

/// Whether `chunk` lies in one of `runs`, runs of chunks by start, no two overlapping, asked of
/// chunks in rising order: the runs that end before it are passed for good.
fn reaches(runs: &mut Peekable<impl Iterator<Item = Range<usize>>>, chunk: usize) -> bool {
    while runs.next_if(|run| run.end <= chunk).is_some() {}
    runs.peek().is_some_and(|run| run.start <= chunk)
}

/// What the tests call with each chunk a sync gives its base (`BEFORE_GIVE`).
#[cfg(test)]
type GiveHook = Box<dyn FnMut(usize)>;

#[cfg(test)]
thread_local! {
    /// Called in the tests with each chunk a sync gives its base, after the chunk's compare and
    /// before the give: a write of the guest's into the pages between the two
    /// (`a_guest_write_between_compare_and_give_reaches_the_copy_next`).
    static BEFORE_GIVE: std::cell::RefCell<Option<GiveHook>> =
        const { std::cell::RefCell::new(None) };
}

/// Writes into the 8 bytes at `to` each byte of `new` that differs from `was`'s, and where `other`
/// is given only those whose byte of `other` still is `was`'s: in one store where all 8 are, else
/// byte by byte. The bytes written.
///
/// # Safety
///
/// `to` is 8 writable bytes, 8-aligned.
unsafe fn store(to: *mut u8, new: u64, was: u64, other: Option<u64>) -> u64 {
    let (n, w) = (new.to_ne_bytes(), was.to_ne_bytes());
    let o = other.map(u64::to_ne_bytes);
    let writes = |j: usize| n[j] != w[j] && o.is_none_or(|o| o[j] == w[j]);
    if (0..8).all(&writes) {
        // SAFETY: the caller's.
        unsafe { to.cast::<u64>().write(new) };
        return 8;
    }
    let mut written = 0;
    for j in (0..8).filter(|&j| writes(j)) {
        // SAFETY: the caller's; `j` is below 8.
        unsafe { to.add(j).write(n[j]) };
        written += 1;
    }
    written
}

#[cfg(test)]
mod tests {
    use super::*;

    /// `n` chunks of the process's own memory, 8-aligned.
    fn chunks(n: usize) -> Box<[u64]> {
        vec![0_u64; n * WORDS].into_boxed_slice()
    }

    /// The bytes at `at`, `len` of them.
    fn bytes(at: NonNull<u8>, len: usize) -> Vec<u8> {
        // SAFETY: the callers' pointers are a copy's or the test's pages, at least `len` long.
        unsafe { std::slice::from_raw_parts(at.as_ptr(), len) }.to_vec()
    }

    /// The bytes past the copy's first `len` in its memory, as [`copy_of`] makes it.
    const TAIL: usize = 64;

    /// A copy of the `len` bytes at `home` in memory of the test's own, never freed, [`TAIL`]
    /// bytes of 0xee past them, of `kind` (`Copied::new`).
    ///
    /// # Safety
    ///
    /// As `Copied::new`'s for `home`.
    unsafe fn copy_of(home: NonNull<u8>, len: usize, kind: Kind) -> Option<Copied> {
        let memory = vec![0xeeee_eeee_eeee_eeee_u64; (len + TAIL) / 8].leak();
        let cap = memory.len() * 8;
        let copy = NonNull::new(memory.as_mut_ptr().cast::<u8>()).expect("the memory");
        // SAFETY: the caller's for `home`; the memory is the copy's alone, never freed, 8-aligned.
        unsafe { Copied::new(home, len, kind, (copy, cap, None)) }
    }

    #[test]
    fn blit_ranges_coalesce_and_clamp() -> Result<(), &'static str> {
        let mut pages = chunks(3);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        let len = 3 * CHUNK;
        // SAFETY: the pages outlive the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.ok_or("copy")?);
        let used = Used::default();
        let end = len.to_u64();
        used.add_ranges(&copied, false, 10, [3..3, end..u64::MAX]);
        assert!(used.take().is_empty());
        used.add_ranges(
            &copied,
            false,
            10,
            [12..20, 0..7, 6..12, end - 11..u64::MAX],
        );
        used.add_ranges(&copied, true, 0, std::iter::once(1..2));
        let uses = used.take();
        assert_eq!(uses[0].reads, Ranges::Known(vec![0..1, 2..3]));
        assert_eq!(
            uses[0]
                .reads
                .chunks(&uses[0].writes, len)
                .collect::<Vec<_>>(),
            [0..1, 2..3],
        );
        used.add_ranges(
            &copied,
            true,
            0,
            (0..=MAX_RANGES.to_u64()).map(|n| 2 * n..2 * n + 1),
        );
        used.add_ranges(&copied, false, 0, std::iter::once(2..3));
        let uses = used.take();
        assert_eq!(
            uses[0].writes,
            Ranges::Known(std::iter::once(0..1).collect())
        );
        assert_eq!(
            uses[0].reads,
            Ranges::Known(std::iter::once(0..1).collect())
        );
        Ok(())
    }

    /// A Managed buffer starts within the third chunk. A failed commit returns its
    /// pending runs in chunk units. A retry must not round those indices a second time.
    #[test]
    fn pending_chunks_survive_a_refused_commit() -> Result<(), &'static str> {
        let mut pages = chunks(8);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        // SAFETY: the pages outlive the copy.
        let copied = Arc::new(unsafe { copy_of(home, 8 * CHUNK, Kind::Merges) }.ok_or("copy")?);
        let pending = Arc::new(Pending::new(
            &copied,
            (2 * CHUNK + 32).to_u64(),
            (5 * CHUNK).to_u64(),
        ));
        pending.name(0..64);
        pending.name((3 * CHUNK - 33).to_u64()..(3 * CHUNK - 31).to_u64());
        let used = Used::default();
        for attempt in 0..2 {
            used.note_named(&copied, &pending);
            let mut uses = used.take();
            let taken = take_named(&mut uses);
            assert_eq!(uses[0].reads, Ranges::Known(vec![2..3, 4..6]));
            if attempt == 0 {
                taken.give_back();
            }
        }
        assert!(pending.take().is_empty());
        pending.add(&Ranges::All);
        assert_eq!(
            pending.take(),
            Ranges::Known(std::iter::once(2..8).collect())
        );
        Ok(())
    }

    #[test]
    fn padded_rows_sync_only_their_chunks() -> Result<(), &'static str> {
        let len = 16 * CHUNK;
        let mut pages = chunks(len / CHUNK);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        // SAFETY: the pages outlive the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.ok_or("copy")?);
        let used = Used::default();
        // More rows than the table can hold, sharing four chunks. The last entry crosses
        // a chunk boundary, leaving one read-only chunk and one unused chunk in the gap.
        used.add_ranges(
            &copied,
            true,
            0,
            (0..128_u64).map(|row| row * 128..row * 128 + 64),
        );
        let at = (7 * CHUNK).to_u64();
        used.add_ranges(&copied, true, 0, std::iter::once(at - 1..at + 1));
        used.add_ranges(
            &copied,
            false,
            0,
            std::iter::once((4 * CHUNK).to_u64()..(5 * CHUNK).to_u64()),
        );
        let uses = used.take();
        let u = &uses[0];
        assert_eq!(u.writes, Ranges::Known(vec![0..4, 6..8]));
        let scanned = copied
            .copy_in_use(u.reads.chunks(&u.writes, len), Some(&u.writes))
            .1;
        let back = copied.merge_back(u.writes.chunks(&Ranges::EMPTY, len)).1;
        assert_eq!(
            (scanned, back),
            ((7 * CHUNK).to_u64(), (6 * CHUNK).to_u64())
        );
        Ok(())
    }

    #[test]
    fn chunk_runs_keep_gaps_and_limit_each_side_separately() {
        let mut writes = Ranges::EMPTY;
        let mut reads = Ranges::EMPTY;
        let len = (2 * MAX_RANGES + 2) * CHUNK;
        for row in (0..MAX_RANGES).rev() {
            let at = row * 2 * CHUNK;
            writes.add(at..at + CHUNK);
            reads.add(at + CHUNK..at + CHUNK + 1);
        }
        // Joining two runs in a full table consumes no extra slot. Writes still skip read-only chunks.
        reads.add(2 * CHUNK - 1..3 * CHUNK + 1);
        assert!(
            writes
                .chunks(&Ranges::EMPTY, len)
                .flatten()
                .eq((0..2 * MAX_RANGES).step_by(2))
        );
        assert!(reads.chunks(&writes, len).flatten().eq(0..2 * MAX_RANGES));
        writes.add(len - CHUNK..len);
        assert_eq!(writes, Ranges::All);
        assert_ne!(reads, Ranges::All);
    }

    #[test]
    fn a_full_shader_use_expands_a_local_blit_use() -> Result<(), &'static str> {
        let mut pages = chunks(2);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        // SAFETY: the pages outlive the copy.
        let copied = Arc::new(unsafe { copy_of(home, 2 * CHUNK, Kind::Merges) }.ok_or("copy")?);
        let used = Used::default();
        for shader_writes in [false, true] {
            used.add_ranges(&copied, true, 0, std::iter::once(5..8));
            used.add(Some(&copied), shader_writes);
            let uses = used.take();
            assert_eq!(uses.len(), 1);
            assert_eq!(uses[0].reads, Ranges::All);
            let expected = if shader_writes {
                Ranges::All
            } else {
                Ranges::Known(std::iter::once(0..1).collect())
            };
            assert_eq!(uses[0].writes, expected);
        }
        Ok(())
    }

    #[test]
    fn local_blit_syncs_only_its_chunks_and_keeps_cpu_writes() -> Result<(), &'static str> {
        let mut pages = chunks(5);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        let len = 5 * CHUNK;
        // SAFETY: the pages outlive the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.ok_or("copy")?);
        let used = Used::default();
        let (read, write, outside) = (CHUNK, 2 * CHUNK + 8, 4 * CHUNK);
        used.add_ranges(
            &copied,
            false,
            read.to_u64(),
            std::iter::once(0..CHUNK.to_u64()),
        );
        used.add_ranges(
            &copied,
            true,
            write.to_u64(),
            std::iter::once(0..CHUNK.to_u64()),
        );
        let uses = used.take();
        // SAFETY: each byte range lies inside its respective allocation.
        unsafe {
            home.as_ptr().add(read).write_bytes(0x11, CHUNK);
            home.as_ptr().add(write).write_bytes(0x22, CHUNK);
            home.as_ptr().add(outside).write(0x33);
        }
        copy_in(&uses);
        // SAFETY: same bounds as above, including the eight bytes before the destination.
        unsafe {
            assert_eq!(bytes(copied.copy.add(read), CHUNK), [0x11; CHUNK]);
            assert_eq!(bytes(copied.copy.add(write), CHUNK), [0x22; CHUNK]);
            assert_eq!(copied.copy.as_ptr().add(outside).read(), 0);
            copied.copy.as_ptr().add(write).write_bytes(0x44, CHUNK);
            home.as_ptr().add(write).write(0x55);
            home.as_ptr().add(write - 1).write(0x66);
            copied.copy.as_ptr().add(outside + 1).write(0x77);
        }
        merge_back(&uses, false);
        // SAFETY: same bounds as above.
        unsafe {
            assert_eq!(bytes(home.add(write - 1), 2), [0x66, 0x55]);
            assert_eq!(bytes(home.add(write + 1), CHUNK - 1), [0x44; CHUNK - 1]);
            assert_eq!(bytes(home.add(outside), 2), [0x33, 0]);
        }
        Ok(())
    }

    /// A sync of a 4 KiB blit's range goes through the chunks the range reaches alone: one where
    /// it starts at a chunk, two where it straddles one, where a whole sync goes through all of
    /// the copy's, in the copy in of a use that can write them and in the merge back.
    #[test]
    fn a_4_kib_blit_s_sync_goes_through_only_the_chunks_it_reaches() -> Result<(), &'static str> {
        let len = 64 * CHUNK;
        let mut pages = chunks(len / CHUNK);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        // SAFETY: the pages outlive the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.ok_or("copy")?);
        for (offset, reached) in [(len / 2, 1), (len / 2 + 4, 2)] {
            let used = Used::default();
            used.add_ranges(
                &copied,
                true,
                offset.to_u64(),
                std::iter::once(0..CHUNK.to_u64()),
            );
            let uses = used.take();
            for (ranges, chunks) in [(&Ranges::All, len / CHUNK), (&uses[0].writes, reached)] {
                let gone_through = |(_, bytes): (u64, u64)| bytes / CHUNK.to_u64();
                let written = copied.copy_in_use(ranges.chunks(&Ranges::EMPTY, len), Some(ranges));
                let copy_in = gone_through(written);
                let back = gone_through(copied.merge_back(ranges.chunks(&Ranges::EMPTY, len)));
                assert_eq!((copy_in, back), (chunks.to_u64(), chunks.to_u64()));
            }
        }
        Ok(())
    }

    /// A copy holds its pages' bytes and zeros past them; once a commit's use that can write it
    /// gave its chunks their bases, a commit's copy in writes the bytes the CPU changed and leaves
    /// the copy's others, which the GPU may have written meanwhile; a completion's merge back
    /// writes the bytes the GPU changed where the CPU did not, a byte both changed keeping the
    /// CPU's, which the next copy in takes; each counts the bytes it wrote.
    #[test]
    fn a_copy_syncs_the_bytes_each_side_changed() {
        let mut pages = chunks(2);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).expect("the pages");
        let len = 2 * CHUNK;
        // SAFETY: the pages are the test's own, written below only through `home`.
        unsafe { home.as_ptr().write_bytes(0x11, len) };
        // SAFETY: the pages live until the test's end, past the copy.
        let copied = unsafe { copy_of(home, len, Kind::Merges) }.expect("a copy");
        assert_eq!(bytes(copied.copy, len), vec![0x11; len]);
        // SAFETY: the copy's memory holds `TAIL` bytes past the pages'.
        let tail = bytes(unsafe { copied.copy.add(len) }, TAIL);
        assert_eq!(tail, vec![0; TAIL], "zeros past the pages' bytes");
        let (written, _) = copied.copy_in_use(std::iter::once(0..len / CHUNK), Some(&Ranges::All));
        assert_eq!(written, 0, "a commit whose use can write it");
        assert_eq!(copied.merge_back(std::iter::once(0..len / CHUNK)).0, 0);

        // The CPU writes 3 bytes of the pages; the GPU, meanwhile, a byte of the copy beside one.
        // SAFETY: inside the pages and the copy.
        unsafe {
            home.as_ptr().add(5).write_bytes(0x22, 3);
            copied.copy.as_ptr().add(8).write(0x33);
        }
        assert_eq!(copied.copy_in(std::iter::once(0..len / CHUNK)).0, 3);
        let copy = bytes(copied.copy, 16);
        assert_eq!(copy[..5], [0x11; 5]);
        assert_eq!(copy[5..8], [0x22; 3]);
        assert_eq!(copy[8..], [0x33, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11]);

        // The GPU writes a whole word in the second chunk and a byte the CPU also writes; the CPU
        // keeps its byte, the pages take the GPU's others, and the next copy in takes the CPU's.
        let far = CHUNK + 64;
        // SAFETY: inside the pages and the copy.
        unsafe {
            copied.copy.as_ptr().add(far).write_bytes(0x44, 8);
            copied.copy.as_ptr().add(far + 8).write(0x55);
            home.as_ptr().add(far + 8).write(0x66);
        }
        assert_eq!(copied.merge_back(std::iter::once(0..len / CHUNK)).0, 1 + 8);
        let back = bytes(home, len);
        assert_eq!(back[8], 0x33);
        assert_eq!(back[far..far + 8], [0x44; 8]);
        assert_eq!(back[far + 8], 0x66);
        assert_eq!(copied.copy_in(std::iter::once(0..len / CHUNK)).0, 1);
        assert_eq!(bytes(copied.copy, len), back);
        assert_eq!(
            (
                copied.copy_in(std::iter::once(0..len / CHUNK)).0,
                copied.merge_back(std::iter::once(0..len / CHUNK)).0
            ),
            (0, 0)
        );
    }

    /// The count of `code` in the degradation counts' line.
    fn counted(code: &str) -> u64 {
        (crate::answer::degradation_counts().into_iter())
            .find(|(c, _)| c == code)
            .map_or(0, |(_, n)| n)
    }

    /// A completion that comes after a reset of the device begun or ended since its command
    /// buffer was made writes nothing of the GPU's back into the pages, and counts the copy it
    /// left; the GPU's bytes stay in the copy. A completion with no reset since merges back as
    /// before ("Not after a reset")
    #[test]
    fn a_completion_after_a_reset_writes_nothing_back() -> Result<(), &'static str> {
        let mut pages = chunks(1);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        // SAFETY: the pages outlive the copy.
        let copied = Arc::new(unsafe { copy_of(home, CHUNK, Kind::Merges) }.ok_or("copy")?);
        let used = Used::default();
        used.add(Some(&copied), true);
        let uses = used.take();
        copy_in(&uses);
        // SAFETY: inside the copy.
        unsafe { copied.copy.as_ptr().write_bytes(0x44, 8) };
        let (skipped, back) = (counted(SKIPPED_AT_RESET_CODE), counted(BACK_BYTES_CODE));
        merge_back(&uses, true);
        assert_eq!(bytes(home, 8), [0; 8], "the GPU's bytes reached the pages");
        assert_eq!(bytes(copied.copy, 8), [0x44; 8]);
        assert_eq!(counted(SKIPPED_AT_RESET_CODE), skipped + 1);
        assert_eq!(counted(BACK_BYTES_CODE), back);
        merge_back(&uses, false);
        assert_eq!(bytes(home, 8), [0x44; 8], "no merge with no reset since");
        assert_eq!(counted(SKIPPED_AT_RESET_CODE), skipped + 1);
        Ok(())
    }

    /// Of a writable copy's sync nanoseconds, the completion's are counted apart too, and the
    /// commit's are not ([`MERGE_NS_CODE`]).
    #[test]
    fn a_completion_counts_its_merge_s_nanoseconds_apart() -> Result<(), &'static str> {
        let mut pages = chunks(4);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        let len = 4 * CHUNK;
        // SAFETY: the pages outlive the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.ok_or("copy")?);
        let used = Used::default();
        used.add(Some(&copied), true);
        let uses = used.take();
        let merge = counted(MERGE_NS_CODE);
        copy_in(&uses);
        assert_eq!(
            counted(MERGE_NS_CODE),
            merge,
            "a commit's sync counted as a merge"
        );
        // SAFETY: inside the copy.
        unsafe { copied.copy.as_ptr().write_bytes(0x44, len) };
        let all = counted(NS_CODES[0]);
        merge_back(&uses, false);
        assert_eq!(bytes(home, len), vec![0x44; len]);
        assert_eq!(
            counted(MERGE_NS_CODE) - merge,
            counted(NS_CODES[0]) - all,
            "the completion's nanoseconds, all of them"
        );
        Ok(())
    }

    /// A gauge counts the most its live bytes came to in KiB, rounded up, and does not fall as
    /// they do ([`gauge_rose`]).
    #[test]
    fn a_gauge_counts_the_most_kib_live_at_once() {
        const CODE: &str = "test-copied-gauge-most-kib";
        let gauge = [AtomicU64::new(0), AtomicU64::new(0)];
        gauge_rose(&gauge, CODE, 1);
        assert_eq!(counted(CODE), 1);
        gauge_rose(&gauge, CODE, 2047);
        assert_eq!(counted(CODE), 2);
        gauge[0].fetch_sub(2048, Ordering::AcqRel);
        gauge_rose(&gauge, CODE, 1024);
        assert_eq!(counted(CODE), 2, "below the most");
        gauge_rose(&gauge, CODE, 2048);
        assert_eq!(counted(CODE), 3);
    }

    /// A copy of pages whose GPU writes reach them holds no base until a commit's use can write
    /// it: a copy made, and one that commits only read, hold none, the copy holding the bytes
    /// the two sides agree on.
    #[test]
    fn a_copy_only_read_holds_no_base() -> Result<(), &'static str> {
        let len = 4 * CHUNK;
        let mut pages = chunks(4);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        // SAFETY: the pages outlive the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.ok_or("copy")?);
        assert_eq!(copied.base_bytes(), 0, "a base as the copy was made");
        let used = Used::default();
        used.add(Some(&copied), false);
        copy_in(&used.take());
        assert_eq!(
            copied.base_bytes(),
            0,
            "a base after a commit that only reads"
        );
        Ok(())
    }

    /// A commit's use that can write a copy gives each chunk its writes reach a base, and no
    /// other chunk; the chunks a later use writes take theirs then.
    #[test]
    fn a_write_gives_the_chunks_it_reaches_a_base_each() -> Result<(), &'static str> {
        let len = 4 * CHUNK;
        let mut pages = chunks(4);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        // SAFETY: the pages outlive the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.ok_or("copy")?);
        let (one, three) = (CHUNK.to_u64(), 3 * CHUNK.to_u64());
        let used = Used::default();
        used.add_ranges(&copied, false, 0, std::iter::once(0..len.to_u64()));
        used.add_ranges(&copied, true, 0, [one + 8..one + 16, three..three + 1]);
        copy_in(&used.take());
        assert_eq!(copied.base_bytes(), 2 * CHUNK.to_u64(), "chunks 1 and 3");
        let used = Used::default();
        used.add(Some(&copied), true);
        copy_in(&used.take());
        assert_eq!(copied.base_bytes(), len.to_u64(), "every chunk");
        Ok(())
    }

    /// A chunk takes the CPU's bytes before its first write, at the commit whose use can write
    /// it; the GPU's bytes reach the pages at the completion, a byte the CPU wrote meanwhile
    /// keeping the CPU's; the next commit takes the CPU's, counted by the byte.
    #[test]
    fn a_chunk_first_written_syncs_the_bytes_each_side_changed() -> Result<(), &'static str> {
        let len = 2 * CHUNK;
        let mut pages = chunks(2);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        // SAFETY: the pages outlive the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.ok_or("copy")?);
        let at = CHUNK + 32;
        // SAFETY: inside the pages.
        unsafe { home.as_ptr().add(at).write_bytes(0x22, 3) };
        let used = Used::default();
        used.add_ranges(
            &copied,
            true,
            0,
            std::iter::once(CHUNK.to_u64()..len.to_u64()),
        );
        let uses = used.take();
        let copied_in = counted(IN_BYTES_CODE);
        copy_in(&uses);
        assert_eq!(counted(IN_BYTES_CODE), copied_in + 3, "the CPU's bytes");
        assert_eq!(bytes(copied.copy, len), bytes(home, len));
        // SAFETY: inside the pages and the copy.
        unsafe {
            copied.copy.as_ptr().add(at + 8).write_bytes(0x44, 8);
            copied.copy.as_ptr().add(at + 16).write(0x55);
            home.as_ptr().add(at + 16).write(0x66);
        }
        merge_back(&uses, false);
        let back = bytes(home, len);
        assert_eq!(back[at..at + 3], [0x22; 3]);
        assert_eq!(back[at + 8..at + 16], [0x44; 8]);
        assert_eq!(back[at + 16], 0x66, "the CPU's byte kept");
        let copied_in = counted(IN_BYTES_CODE);
        copy_in(&uses);
        assert_eq!(counted(IN_BYTES_CODE), copied_in + 1, "the CPU's byte");
        assert_eq!(bytes(copied.copy, len), back);
        Ok(())
    }

    /// A write of the CPU's into a copy through rt outside any command buffer (`replaceRegion:` of
    /// a texture over it), after commits that only read the copy, keeps its bytes there: the sync
    /// before it gives the chunks it reaches their bases, so a later commit's read compares the
    /// pages with the bases and leaves the bytes, and a completion whose work can write them
    /// writes them into the pages ("Written on the CPU through rt").
    #[test]
    fn a_cpu_write_through_rt_stays_until_a_completion_writes_it() -> Result<(), &'static str> {
        let len = 2 * CHUNK;
        let mut pages = chunks(2);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        // SAFETY: the pages outlive the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.ok_or("copy")?);
        let read_all = || {
            let used = Used::default();
            used.add(Some(&copied), false);
            copy_in(&used.take());
        };
        read_all();
        let texture = Used::default();
        let at = CHUNK + 64;
        texture.add_ranges(&copied, true, at.to_u64(), std::iter::once(0..16));
        assert_eq!(copied.base_bytes(), 0, "a read gives no base");
        sync_in(&texture.take(), false);
        assert_eq!(
            copied.base_bytes(),
            CHUNK.to_u64(),
            "the chunk the write reaches"
        );
        // SAFETY: inside the copy, as rt writes it.
        unsafe { copied.copy.as_ptr().add(at).write_bytes(0x5a, 16) };
        read_all();
        // SAFETY: inside the copy.
        let kept = bytes(unsafe { copied.copy.add(at) }, 16);
        assert_eq!(kept, [0x5a; 16], "kept");
        // SAFETY: inside the pages.
        let pages_now = bytes(unsafe { home.add(at) }, 16);
        assert_eq!(pages_now, [0; 16], "not written yet");
        let write = Used::default();
        write.add_ranges(&copied, true, CHUNK.to_u64(), std::iter::once(0..1));
        let uses = write.take();
        copy_in(&uses);
        merge_back(&uses, false);
        // SAFETY: inside the pages.
        let pages_now = bytes(unsafe { home.add(at) }, 16);
        assert_eq!(pages_now, [0x5a; 16], "written at the completion");
        Ok(())
    }

    /// A chunk given no base is never read as one: in the tests its words hold a mark
    /// (`base::UNGIVEN`) until it is given one, which a read would take for the bytes the two sides
    /// agreed on. A commit's compare of such a chunk, against the copy, writes nothing where the
    /// pages and the copy agree; a merge back goes through none of it, though the GPU wrote it; a
    /// CPU write's sync gives the chunks it reaches their base from the pages' bytes its compare
    /// read, which the copy then holds, not the mark; and the compare of a chunk given one, against
    /// its base, writes nothing where they agree.
    #[test]
    fn a_chunk_with_no_base_is_never_read_as_one() -> Result<(), &'static str> {
        let len = 2 * CHUNK;
        let mut pages = chunks(2);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        // SAFETY: the pages outlive the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.ok_or("copy")?);
        let all = || std::iter::once(0..2);
        let whole = len.to_u64();
        assert_eq!(copied.copy_in(all()), (0, whole), "compared with the copy");
        // SAFETY: inside the copy, as the GPU writes it.
        unsafe { copied.copy.as_ptr().write_bytes(0x44, 8) };
        assert_eq!(copied.merge_back(all()), (0, 0), "no chunk has a base");
        assert_eq!(bytes(home, 8), [0; 8], "the pages unwritten");
        let texture = Used::default();
        texture.add_ranges(&copied, true, 0, std::iter::once(0..whole));
        sync_in(&texture.take(), false);
        assert_eq!(bytes(copied.copy, 8), [0; 8], "the pages' bytes taken back");
        {
            let mut base = copied.base.lock();
            for chunk in 0..2 {
                let given = base.of(chunk).ok_or("a base")?;
                let zeros = given.iter().all(|&w| w == 0);
                assert!(zeros, "chunk {chunk}: the copy's bytes");
            }
        }
        assert_eq!(copied.copy_in(all()), (0, whole), "compared with the bases");
        let merged = copied.merge_back(all());
        assert_eq!(merged, (0, whole), "merged against the bases");
        Ok(())
    }

    /// A chunk takes its base from the pages' bytes its commit's compare read, which the copy took,
    /// not from the pages read again: a write of the guest's into the pages between the compare
    /// and the give is not in the copy after that commit, a completion whose work wrote nothing
    /// leaves it in the pages, and the next commit, which only reads the copy, writes it into the
    /// copy. A base read from the pages after the compare would hold the write already: the
    /// completion would put the copy's old bytes back over it, and no commit would copy it in.
    #[test]
    fn a_guest_write_between_compare_and_give_reaches_the_copy_next() -> Result<(), &'static str> {
        let len = 2 * CHUNK;
        let mut pages = chunks(2);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        // SAFETY: the pages outlive the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.ok_or("copy")?);
        let at = CHUNK + 40;
        let wrote = std::rc::Rc::new(std::cell::Cell::new(false));
        let guest_wrote = std::rc::Rc::clone(&wrote);
        BEFORE_GIVE.set(Some(Box::new(move |chunk| {
            if chunk == 1 && !guest_wrote.replace(true) {
                // SAFETY: inside the pages, which outlive the hook, taken back below.
                unsafe { home.as_ptr().add(at).write_bytes(0x77, 8) };
            }
        })));
        let write = Used::default();
        write.add_ranges(
            &copied,
            true,
            0,
            std::iter::once(CHUNK.to_u64()..len.to_u64()),
        );
        let uses = write.take();
        copy_in(&uses);
        BEFORE_GIVE.set(None);
        assert!(wrote.get(), "the guest wrote before the give");
        assert_eq!(copied.base_bytes(), CHUNK.to_u64(), "chunk 1's base");
        // SAFETY: inside the copy.
        let in_copy = bytes(unsafe { copied.copy.add(at) }, 8);
        assert_eq!(in_copy, [0; 8], "not in the copy after its commit");
        merge_back(&uses, false);
        // SAFETY: inside the pages.
        let in_pages = bytes(unsafe { home.add(at) }, 8);
        assert_eq!(in_pages, [0x77; 8], "kept by the completion");
        let read = Used::default();
        read.add(Some(&copied), false);
        copy_in(&read.take());
        assert_eq!(
            bytes(copied.copy, len),
            bytes(home, len),
            "in the copy at the next commit"
        );
        Ok(())
    }

    /// A copy whose writes are dropped keeps no base and never writes its pages: a commit whose
    /// use can write it writes the whole of the pages into it, which puts back every byte the GPU
    /// changed, a byte both sides changed among them, and takes the CPU's, and so does the next
    /// sync after it; a completion leaves it as it is, a use that can write it among its uses.
    /// Each commit is counted, with the bytes it went through, by kind and by the guest's why.
    #[test]
    fn a_dropping_copy_takes_its_pages_whole_at_each_commit_and_never_writes_them() {
        let mut pages = chunks(2);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).expect("the pages");
        let len = 2 * CHUNK;
        // SAFETY: the pages are the test's own, written below only through `home`.
        unsafe { home.as_ptr().write_bytes(0x11, len) };
        // SAFETY: the pages live until the test's end, past the copy.
        let mut copied = unsafe { copy_of(home, len, Kind::Drops) }.expect("a copy");
        assert!(copied.kind.drops());
        assert_eq!(copied.base.lock().chunks(), 0, "no base");
        copied.why = 5;
        let copied = Arc::new(copied);

        // The GPU writes a word in the first chunk and a byte in the second, which the CPU also
        // writes, and the CPU 2 bytes elsewhere.
        let far = CHUNK + 64;
        // SAFETY: inside the pages and the copy.
        unsafe {
            copied.copy.as_ptr().add(16).write_bytes(0x44, 8);
            copied.copy.as_ptr().add(far).write(0x55);
            home.as_ptr().add(far).write(0x66);
            home.as_ptr().add(32).write_bytes(0x22, 2);
        }
        let used = Used::default();
        used.add(Some(&copied), true);
        let uses = used.take();
        assert!(!writes(&uses), "nothing for its completion to sync");
        merge_back(&uses, false);
        let mut gpu = vec![0x11; len];
        gpu[16..24].fill(0x44);
        gpu[far] = 0x55;
        assert_eq!(
            bytes(copied.copy, len),
            gpu,
            "the GPU's bytes, until a commit"
        );
        let mut cpu = vec![0x11; len];
        cpu[far] = 0x66;
        cpu[32..34].fill(0x22);
        assert_eq!(bytes(home, len), cpu, "the pages hold only the CPU's bytes");

        let codes = [COMMITS_CODES[1], BYTES_CODES[1]];
        let whys = [WHY_COMMITS_CODES[5], WHY_BYTES_CODES[5]];
        let (counts, why_counts) = (codes.map(counted), whys.map(counted));
        copy_in(&uses);
        assert_eq!(
            bytes(copied.copy, len),
            cpu,
            "the pages' bytes, the GPU's dropped"
        );
        assert_eq!(bytes(home, len), cpu, "the pages are never written");
        assert_eq!(
            codes.map(counted),
            [counts[0] + 1, counts[1] + len.to_u64()]
        );
        let why_now = [why_counts[0] + 1, why_counts[1] + len.to_u64()];
        assert_eq!(whys.map(counted), why_now, "by the guest's why");
        assert_eq!(
            copied.copy_in(std::iter::once(0..len / CHUNK)).0,
            len.to_u64(),
            "whole at each"
        );
    }

    /// A command buffer's completion merges back only the copies a use of which can write them:
    /// one whose uses all read it keeps the bytes the GPU changed in it after the commit (none, in
    /// Metal's run of such work) and its pages theirs, whether or not its writes are dropped; a
    /// use that can write a copy noted after reads of it makes its uses writing.
    #[test]
    fn a_completion_merges_only_the_copies_its_uses_can_write() {
        let len = CHUNK;
        let mut made = Vec::new();
        for kind in [Kind::Merges, Kind::Drops, Kind::Merges] {
            let mut pages = chunks(1);
            let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).expect("the pages");
            // SAFETY: the pages are the test's own, written below only through `home`.
            unsafe { home.as_ptr().write_bytes(0x11, len) };
            // SAFETY: the pages live until the test's end, past the copy.
            let copied = Arc::new(unsafe { copy_of(home, len, kind) }.expect("a copy"));
            made.push((pages, home, copied));
        }
        let used = Used::default();
        let [
            (_, read_home, read),
            (_, dropped_home, dropped),
            (_, written_home, written),
        ] = &made[..]
        else {
            unreachable!("three copies");
        };
        used.add(Some(read), false);
        used.add(Some(dropped), false);
        used.add(Some(written), false);
        used.add(Some(written), true);
        used.add(None, true);
        let copies = used.take();
        let uses: Vec<bool> = copies.iter().map(|u| !u.writes.is_empty()).collect();
        assert_eq!(uses, [false, false, true], "each copy once");
        assert!(writes(&copies));
        assert!(used.take().is_empty(), "taken");
        copy_in(&copies);
        for (_, _, copied) in &made {
            // SAFETY: inside the copy, as the GPU writes it once its command buffer is committed.
            unsafe { copied.copy.as_ptr().write_bytes(0x44, 8) };
        }
        merge_back(&copies, false);
        assert_eq!(bytes(*read_home, 8), [0x11; 8], "a read copy's pages");
        assert_eq!(
            bytes(read.copy, 8),
            [0x44; 8],
            "a read copy keeps its bytes"
        );
        assert_eq!(bytes(*dropped_home, 8), [0x11; 8]);
        assert_eq!(bytes(dropped.copy, 8), [0x44; 8], "nothing put back");
        assert_eq!(bytes(*written_home, 8), [0x44; 8], "merged back");
        assert!(!writes(&copies[..2]));
    }

    /// A copy's release runs as the copy goes, once.
    #[test]
    fn a_copy_s_release_runs_as_it_goes() {
        let mut pages = chunks(1);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).expect("the pages");
        // SAFETY: the pages live until the test's end, past the copy.
        let copied = unsafe { copy_of(home, CHUNK, Kind::Merges) }.expect("a copy");
        let ran = Arc::new(AtomicUsize::new(0));
        let runs = Arc::clone(&ran);
        *copied.release.lock() = Some(Box::new(move || {
            runs.fetch_add(1, Ordering::SeqCst);
        }));
        let held = Arc::new(copied);
        let other = Arc::clone(&held);
        drop(held);
        assert_eq!(ran.load(Ordering::SeqCst), 0, "held still");
        drop(other);
        assert_eq!(ran.load(Ordering::SeqCst), 1);
    }

    /// A store writes the bytes that changed, and of those only where the other side's byte is
    /// still the old one: all 8 in one store, else byte by byte.
    #[test]
    fn a_store_writes_only_the_bytes_to_be_written() {
        let mut word = [0_u64; 1];
        let to = word.as_mut_ptr().cast::<u8>();
        let (was, new) = (0x0101_0101_0101_0101_u64, 0x0202_0202_0202_0202_u64);
        word[0] = was;
        // SAFETY: `to` is the word's 8 bytes, 8-aligned.
        assert_eq!(unsafe { store(to, new, was, None) }, 8);
        assert_eq!(word[0], new);
        let mut changed = was.to_ne_bytes();
        changed[3] = 0x09;
        let other = u64::from_ne_bytes(changed);
        word[0] = other;
        // SAFETY: as above.
        assert_eq!(unsafe { store(to, new, was, Some(other)) }, 7);
        let mut kept = new.to_ne_bytes();
        kept[3] = 0x09;
        assert_eq!(word[0], u64::from_ne_bytes(kept));
    }

    /// A length of no whole number of chunks takes no copy, and nor does one past the memory.
    #[test]
    fn a_copy_is_of_whole_chunks() {
        let mut pages = chunks(1);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).expect("the pages");
        // SAFETY: the pages are the test's own, past any copy.
        assert!(unsafe { copy_of(home, CHUNK / 2, Kind::Merges) }.is_none());
        // SAFETY: as above.
        assert!(unsafe { copy_of(home, 0, Kind::Merges) }.is_none());
        let mut memory = chunks(1);
        let copy = NonNull::new(memory.as_mut_ptr().cast::<u8>()).expect("the memory");
        let small = (copy, CHUNK / 2, None);
        // SAFETY: the pages are the test's own; the memory's first half is the copy's.
        assert!(unsafe { Copied::new(home, CHUNK, Kind::Merges, small) }.is_none());
    }

    /// A copy of unchanging pages keeps no base and is never copied in: its bytes are the pages'
    /// as it was made, whatever a process that said they would not change writes there since,
    /// until a completion of a command buffer that can write it, which writes the whole of the
    /// pages into it again, dropping the GPU's writes; the pages are never written. A completion
    /// whose uses only read it leaves it as it is.
    #[test]
    fn an_unchanging_copy_reads_its_pages_once_until_a_write_is_dropped() {
        let mut pages = chunks(2);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).expect("the pages");
        let len = 2 * CHUNK;
        // SAFETY: the pages are the test's own, written below only through `home`.
        unsafe { home.as_ptr().write_bytes(0x11, len) };
        let kind = Kind::Unchanging {
            copy_on_write: true,
        };
        // SAFETY: the pages live until the test's end, past the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, kind) }.expect("a copy"));
        assert!(copied.kind.drops());
        assert_eq!(copied.base.lock().chunks(), 0, "no base");
        assert_eq!(bytes(copied.copy, len), vec![0x11; len]);

        // A process that said the pages would not change writes 3 bytes of them; the GPU, a word
        // of the copy.
        // SAFETY: inside the pages and the copy.
        unsafe {
            home.as_ptr().add(5).write_bytes(0x22, 3);
            copied.copy.as_ptr().add(CHUNK + 16).write_bytes(0x44, 8);
        }
        let read = Used::default();
        read.add(Some(&copied), false);
        let reads = read.take();
        copy_in(&reads);
        assert_eq!(
            copied.copy_in(std::iter::once(0..len / CHUNK)).0,
            0,
            "never copied in"
        );
        merge_back(&reads, false);
        let mut gpu = vec![0x11; len];
        gpu[CHUNK + 16..CHUNK + 24].fill(0x44);
        assert_eq!(
            bytes(copied.copy, len),
            gpu,
            "the make's bytes and the GPU's"
        );

        let written = Used::default();
        written.add(Some(&copied), true);
        merge_back(&written.take(), false);
        let mut cpu = vec![0x11; len];
        cpu[5..8].fill(0x22);
        assert_eq!(
            bytes(copied.copy, len),
            cpu,
            "the pages' bytes, the GPU's dropped"
        );
        assert_eq!(bytes(home, len), cpu, "the pages are never written");
        assert_eq!(copied.copy_whole(), len.to_u64());
    }

    /// A read of a copy whose writes are dropped writes the chunks it reaches from the pages, as
    /// they are, whether or not they changed, and no others; a later read that reaches the rest
    /// writes the rest ("Writes dropped").
    #[test]
    fn a_read_of_a_dropping_copy_writes_the_chunks_it_reaches_alone() {
        let mut pages = chunks(4);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).expect("the pages");
        let len = 4 * CHUNK;
        // SAFETY: the pages are the test's own, written below only through `home`.
        unsafe { home.as_ptr().write_bytes(0x11, len) };
        // SAFETY: the pages live until the test's end, past the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Drops) }.expect("a copy"));
        // SAFETY: inside the pages.
        unsafe { home.as_ptr().write_bytes(0x22, len) };
        let (chunk, end) = (CHUNK.to_u64(), len.to_u64());

        // A blit's read of the second chunk: that chunk alone takes the CPU's bytes.
        let used = Used::default();
        used.add_ranges(&copied, false, 0, std::iter::once(chunk..2 * chunk));
        copy_in(&used.take());
        let mut want = vec![0x11; len];
        want[CHUNK..2 * CHUNK].fill(0x22);
        assert_eq!(bytes(copied.copy, len), want, "the chunk read alone");

        // A later read of the rest writes the rest.
        used.add_ranges(&copied, false, 0, [0..chunk, 2 * chunk..end]);
        let uses = used.take();
        let rest = uses[0].reads.chunks(&uses[0].writes, len);
        assert_eq!(copied.copy_drops(rest, false), (3 * chunk, 3 * chunk));
        assert_eq!(bytes(copied.copy, len), vec![0x22; len], "the rest");

        // A read of a chunk that did not change writes it all the same, with no compare.
        let again = std::iter::once(1..2);
        assert_eq!(copied.copy_drops(again, false), (chunk, chunk));
    }

    /// A copy whose writes are dropped is written whole, whatever a read reaches, while a command
    /// buffer that can write it is in flight, and at the first read after the last such one
    /// completed, which puts back what the GPU wrote; then each read writes the chunks it reaches
    /// alone again ("Writes dropped").
    #[test]
    fn a_dropping_copy_is_written_whole_while_a_writer_is_in_flight_and_after_it() {
        let mut pages = chunks(2);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).expect("the pages");
        let len = 2 * CHUNK;
        let first = || std::iter::once(0..1);
        // SAFETY: the pages are the test's own, written below only through `home`.
        unsafe { home.as_ptr().write_bytes(0x11, len) };
        // SAFETY: the pages live until the test's end, past the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Drops) }.expect("a copy"));
        let (chunk, whole) = (CHUNK.to_u64(), len.to_u64());
        assert_eq!(copied.copy_drops(first(), false).0, chunk, "the chunk read");

        // A command buffer that can write it, committed: whole at its commit and at each read
        // while it is in flight.
        let used = Used::default();
        used.add(Some(&copied), true);
        let uses = used.take();
        let in_flight = InFlightDrops::new(&uses);
        assert_eq!(copied.writers_in_flight.load(Ordering::Acquire), 1);
        assert_eq!(
            copied.copy_drops(first(), true).0,
            whole,
            "whole at its commit"
        );
        assert_eq!(
            copied.copy_drops(first(), false).0,
            whole,
            "whole while in flight"
        );
        // Its GPU writes the second chunk, then it completes.
        // SAFETY: inside the copy.
        unsafe { copied.copy.as_ptr().add(CHUNK + 16).write(0x99) };
        drop(in_flight);
        assert_eq!(copied.writers_in_flight.load(Ordering::Acquire), 0);

        // The first read after it is whole, the GPU's byte put back; the next, its chunk alone.
        assert_eq!(copied.copy_drops(first(), false).0, whole, "whole after it");
        assert_eq!(
            bytes(copied.copy, len),
            vec![0x11; len],
            "the GPU's byte put back"
        );
        assert_eq!(
            copied.copy_drops(first(), false).0,
            chunk,
            "the chunk read alone again"
        );
    }

    /// A buffer's use, and a texture's over a buffer, sync only the chunks of their own bytes in
    /// the copy, from the buffer's offset in it, and leave the copy's other chunks as they are; a
    /// two-plane texture, or one over none of its buffer's bytes, syncs every byte of the buffer,
    /// and a texture over no live buffer the whole of the copy.
    #[test]
    fn buffer_and_texture_spans_scope_syncs_and_keep_fallbacks() {
        let mut pages = chunks(4);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).expect("the pages");
        let len = 4 * CHUNK;
        let c = CHUNK.to_u64();
        // SAFETY: the pages are the test's own, written below only through `home`.
        unsafe { home.as_ptr().write_bytes(0x11, len) };
        // SAFETY: the pages live until the test's end, past the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.expect("a copy"));

        // 1. Sub-buffer at non-zero offset (chunk 1) leaves chunks 0, 2, 3 untouched.
        let used = Used::default();
        used.add_ranges(&copied, true, c, std::iter::once(0..256));
        let uses = used.take();
        assert_eq!(
            uses[0].writes,
            Ranges::Known(std::iter::once(1..2).collect())
        );
        // SAFETY: offsets lie within `len`.
        unsafe {
            home.as_ptr().write(0x22);
            home.as_ptr().add(CHUNK).write(0x33);
        }
        copy_in(&uses);
        // SAFETY: offsets lie within `len`; the GPU's writes, once the command buffer is committed.
        unsafe {
            copied.copy.as_ptr().add(8).write(0x44);
            copied.copy.as_ptr().add(CHUNK + 8).write(0x55);
        }
        merge_back(&uses, false);
        assert_eq!(bytes(copied.copy, 1), [0x11], "chunk 0 not copied in");
        assert_eq!(
            bytes(copied.copy, CHUNK + 1)[CHUNK],
            0x33,
            "chunk 1 copied in"
        );
        assert_eq!(bytes(home, 9)[8], 0x11, "chunk 0 not merged back");
        assert_eq!(
            bytes(home, CHUNK + 9)[CHUNK + 8],
            0x55,
            "chunk 1 merged back"
        );

        // 2. Single-plane texture over a sub-buffer syncs only its texel range (chunk 2).
        let used = Used::default();
        let tex_range = c..2 * c;
        used.add_span(
            &copied,
            false,
            texture_span(Some((c, 2 * c, &tex_range)), false),
        );
        let uses = used.take();
        assert_eq!(
            uses[0].reads,
            Ranges::Known(std::iter::once(2..3).collect())
        );

        // 3. Two-plane texture covers the entire backing buffer (chunks 1..3), not just plane 0.
        let used = Used::default();
        let plane0 = 0..c;
        used.add_span(&copied, true, texture_span(Some((c, 2 * c, &plane0)), true));
        let uses = used.take();
        assert_eq!(
            uses[0].writes,
            Ranges::Known(std::iter::once(1..3).collect())
        );

        // 4. Empty `over()` range spans the full backing buffer; missing backing buffer -> `All`.
        let used = Used::default();
        let empty = 0..0;
        used.add_span(
            &copied,
            false,
            texture_span(Some((c, 2 * c, &empty)), false),
        );
        let uses = used.take();
        assert_eq!(
            uses[0].reads,
            Ranges::Known(std::iter::once(1..3).collect())
        );

        let used = Used::default();
        used.add_span(&copied, true, texture_span(None, false));
        let uses = used.take();
        assert_eq!(uses[0].reads, Ranges::All);
        assert_eq!(uses[0].writes, Ranges::All);
    }

    /// A use that writes a buffer's bytes of a copy whose writes are dropped, and reaches no other
    /// chunk, still has the whole of the pages written into the copy at its commit, which puts
    /// back the GPU's byte in a chunk the use does not reach and takes the CPU's there; and while
    /// it is in flight and at the first read after it, a read of another chunk does too ("Writes
    /// dropped"), whatever bytes the uses reach.
    #[test]
    fn a_narrowed_write_of_a_dropping_copy_still_writes_it_whole() {
        let mut pages = chunks(4);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).expect("the pages");
        let len = 4 * CHUNK;
        let (chunk, whole) = (CHUNK.to_u64(), len.to_u64());
        // SAFETY: the pages are the test's own, written below only through `home`.
        unsafe { home.as_ptr().write_bytes(0x11, len) };
        // SAFETY: the pages live until the test's end, past the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Drops) }.expect("a copy"));

        // A buffer of 256 bytes at the copy's second chunk, bound where a shader can write it.
        let used = Used::default();
        used.add_ranges(&copied, true, chunk, std::iter::once(0..256));
        let uses = used.take();
        let span = Ranges::Known(std::iter::once(1..2).collect());
        assert_eq!((&uses[0].reads, &uses[0].writes), (&Ranges::EMPTY, &span));
        // The GPU wrote a byte of the last chunk; the CPU writes a byte of the first.
        // SAFETY: inside the copy and the pages.
        unsafe {
            copied.copy.as_ptr().add(3 * CHUNK + 8).write(0x44);
            home.as_ptr().add(8).write(0x22);
        }
        let bytes_code = BYTES_CODES[kind_at(Kind::Drops)];
        let before = counted(bytes_code);
        copy_in(&uses);
        let mut want = vec![0x11; len];
        want[8] = 0x22;
        assert_eq!(bytes(copied.copy, len), want, "the whole of the pages");
        assert_eq!(counted(bytes_code), before + whole, "whole at its commit");

        let in_flight = InFlightDrops::new(&uses);
        let third = || std::iter::once(2..3);
        assert_eq!(copied.copy_drops(third(), false).0, whole, "in flight");
        drop(in_flight);
        assert_eq!(copied.copy_drops(third(), false).0, whole, "after");
        assert_eq!(copied.copy_drops(third(), false).0, chunk, "its chunk");
    }

    /// A use that writes a buffer's bytes of a copy of unchanging pages, and reaches no other
    /// chunk, still has the whole of the pages written into the copy again at its completion,
    /// which puts back the GPU's byte in a chunk the use does not reach ("Unchanging pages").
    #[test]
    fn a_narrowed_write_of_an_unchanging_copy_puts_it_back_whole() {
        let mut pages = chunks(4);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).expect("the pages");
        let len = 4 * CHUNK;
        // SAFETY: the pages are the test's own, written below only through `home`.
        unsafe { home.as_ptr().write_bytes(0x11, len) };
        let kind = Kind::Unchanging {
            copy_on_write: false,
        };
        // SAFETY: the pages live until the test's end, past the copy.
        let copied = Arc::new(unsafe { copy_of(home, len, kind) }.expect("a copy"));

        let used = Used::default();
        used.add_ranges(&copied, true, CHUNK.to_u64(), std::iter::once(0..256));
        let uses = used.take();
        assert_eq!(
            uses[0].writes,
            Ranges::Known(std::iter::once(1..2).collect())
        );
        // The GPU writes a byte inside the buffer and one in the last chunk.
        // SAFETY: inside the copy.
        unsafe {
            copied.copy.as_ptr().add(CHUNK + 8).write(0x44);
            copied.copy.as_ptr().add(3 * CHUNK + 8).write(0x55);
        }
        let before = counted(RESTORED_BYTES_CODE);
        copy_in(&uses);
        merge_back(&uses, false);
        assert_eq!(bytes(copied.copy, len), vec![0x11; len], "put back");
        assert_eq!(bytes(home, len), vec![0x11; len], "pages unwritten");
        assert_eq!(counted(RESTORED_BYTES_CODE), before + len.to_u64());
    }

    /// A buffer's use of a copy whose GPU writes reach its pages compares only the chunks of the
    /// buffer's bytes, at the commit and at the completion, where a use of every byte compares
    /// the whole of the copy at each; the pages and the copy end with the same bytes either way,
    /// the CPU's byte copied in and the GPU's merged back, each counted once.
    #[test]
    fn a_narrowed_use_of_a_merging_copy_compares_only_its_chunks() {
        let len = 4 * CHUNK;
        let codes = [
            BYTES_CODES[kind_at(Kind::Merges)],
            IN_BYTES_CODE,
            BACK_BYTES_CODE,
        ];
        let mut ends = Vec::new();
        for narrowed in [false, true] {
            let mut pages = chunks(4);
            let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).expect("the pages");
            // SAFETY: the pages are the test's own, written below only through `home`.
            unsafe { home.as_ptr().write_bytes(0x11, len) };
            // SAFETY: the pages live until the end of this round, past the copy.
            let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.expect("a copy"));
            let used = Used::default();
            if narrowed {
                used.add_ranges(&copied, true, CHUNK.to_u64(), std::iter::once(0..256));
            } else {
                used.add(Some(&copied), true);
            }
            let uses = used.take();
            // The CPU writes a byte of the buffer's before the commit, and the GPU another after.
            // SAFETY: inside the pages.
            unsafe { home.as_ptr().add(CHUNK + 8).write(0x22) };
            let before = codes.map(counted);
            copy_in(&uses);
            // SAFETY: inside the copy.
            unsafe { copied.copy.as_ptr().add(CHUNK + 16).write(0x44) };
            merge_back(&uses, false);
            let compared = if narrowed { 2 * CHUNK } else { 2 * len };
            let rose = [compared.to_u64(), 1, 1];
            assert_eq!(codes.map(counted), [0, 1, 2].map(|i| before[i] + rose[i]));
            ends.push((bytes(home, len), bytes(copied.copy, len)));
            drop(copied);
            drop(pages);
        }
        let mut want = vec![0x11; len];
        want[CHUNK + 8] = 0x22;
        want[CHUNK + 16] = 0x44;
        assert_eq!(ends[0], (want.clone(), want), "a use of every byte");
        assert_eq!(ends[1], ends[0], "a buffer's use, the same bytes");
    }

    /// `refine_writes_with` demotes unwritten copies to read-only without expanding `reads` past
    /// `MAX_RANGES` (so `copy_in` keeps scoped chunks while completion skips `merge_back`), leaves
    /// written copies and `writes_unbound` commits untouched, and `Used::escaped` with
    /// `writes == false` keeps earlier explicit write ranges intact.
    #[test]
    fn refine_writes_demotes_unwritten_blocks_and_preserves_reads() {
        use crate::core::platform::command::EscapedCopies;

        let count = (MAX_RANGES + 2) * 2;
        let len = count * CHUNK;
        let mut p1 = chunks(count);
        let mut p2 = chunks(3);
        let h1 = NonNull::new(p1.as_mut_ptr().cast::<u8>()).expect("p1");
        let h2 = NonNull::new(p2.as_mut_ptr().cast::<u8>()).expect("p2");
        // SAFETY: the pages outlive the copies.
        let c1 = Arc::new(unsafe { copy_of(h1, len, Kind::Merges) }.expect("c1"));
        // SAFETY: the pages outlive the copies.
        let c2 = Arc::new(unsafe { copy_of(h2, 3 * CHUNK, Kind::Merges) }.expect("c2"));

        // 16 disjoint read ranges + 1 disjoint unwritten write range on c1, plus a written range
        // on c2: demoting c1 clears `is_written()` while keeping its `copy_in` chunks scoped
        // (17 chunks, never widened to `Ranges::All`).
        let used = Used::default();
        for i in 0..MAX_RANGES {
            let start = (i * 2 * CHUNK).to_u64();
            used.add_ranges(&c1, false, start, std::iter::once(0..64));
        }
        let extra = (MAX_RANGES * 2 * CHUNK).to_u64();
        used.add_ranges(&c1, true, extra, std::iter::once(0..256));
        used.add_ranges(&c2, true, 0, std::iter::once(0..128));
        let mut uses = used.take();
        refine_writes_with(&mut uses, false, |c| std::ptr::eq(c, Arc::as_ptr(&c2)));
        assert!(!uses[0].is_written());
        assert!(uses[1].is_written());
        assert!(!writes(&uses[..1]));
        assert!(writes(&uses[1..]));
        let c1_chunks: usize = uses[0]
            .reads
            .chunks(&uses[0].writes, len)
            .map(|r| r.len())
            .sum();
        assert_eq!(
            c1_chunks,
            MAX_RANGES + 1,
            "demotion keeps scoped copy_in chunks without overflowing MAX_RANGES"
        );

        // When `writes_unbound` holds, nothing is demoted.
        let used = Used::default();
        used.add_ranges(&c1, true, CHUNK.to_u64(), std::iter::once(0..256));
        let mut uses = used.take();
        refine_writes_with(&mut uses, true, |_| false);
        assert!(uses[0].is_written());
        assert!(writes(&uses));

        // `Used::escaped` with `writes == false` marks escaped copies read-only without clearing
        // an earlier explicit write range on a bound copy.
        let escapes = EscapedCopies::default();
        let c1_any: Arc<dyn std::any::Any + Send + Sync> = c1.clone();
        let c2_any: Arc<dyn std::any::Any + Send + Sync> = c2.clone();
        escapes.add(&c1_any);
        escapes.add(&c2_any);
        let used = Used::default();
        used.add_ranges(&c1, true, 0, std::iter::once(0..64));
        assert_eq!(used.escaped(&escapes, false).copies.len(), 2);
        let uses = used.take();
        let u1 = uses
            .iter()
            .find(|u| Arc::ptr_eq(&u.copied, &c1))
            .expect("c1");
        let u2 = uses
            .iter()
            .find(|u| Arc::ptr_eq(&u.copied, &c2))
            .expect("c2");
        assert_eq!(u1.reads, Ranges::All);
        assert_eq!(u1.writes, Ranges::Known(std::iter::once(0..1).collect()));
        assert!(u1.is_written());
        assert_eq!(u2.reads, Ranges::All);
        assert!(!u2.is_written());
    }

    /// A sync's runs of written chunks join where they touch, and past [`MAX_RUNS`] apart become
    /// the one span from the first's start to the last's end, so that a sync announces at most
    /// that many.
    #[test]
    fn a_sync_announces_its_written_chunks_in_at_most_max_runs() {
        let mut runs = Runs::default();
        for chunk in [0, 1, 2, 4] {
            runs.add(chunk);
        }
        runs.add_run(4..7);
        assert_eq!(
            (runs.runs.clone(), runs.whole.clone()),
            (vec![0..3, 4..7], None)
        );
        for k in 0..MAX_RUNS - 2 {
            runs.add(8 + 2 * k);
        }
        assert_eq!((runs.runs.len(), runs.whole.clone()), (MAX_RUNS, None));
        let last = 8 + 2 * (MAX_RUNS - 2);
        runs.add(last);
        assert_eq!(runs.whole, Some(0..last + 1), "one run more than MAX_RUNS");
        runs.add_run(last + 3..last + 5);
        assert_eq!(runs.whole, Some(0..last + 5));
    }

    #[test]
    fn clean_reads_keep_the_copy_as_baseline_until_the_first_write() -> Result<(), &'static str> {
        let mut pages = chunks(2);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        // SAFETY: pages outlive the copy.
        let copied = unsafe { copy_of(home, 2 * CHUNK, Kind::Merges) }.ok_or("copy")?;
        let both = || std::iter::once(0..2);
        assert_eq!(copied.copy_in(both()), (0, (2 * CHUNK).to_u64()));
        pages[WORDS - 1] ^= 1;
        pages[WORDS] ^= 1;
        assert_eq!(copied.copy_in(both()).0, 2);
        assert_eq!(copied.copy_in(both()).0, 0);
        assert_eq!(copied.base_bytes(), 0);
        let mut writes = Ranges::EMPTY;
        writes.add_chunks(1..2);
        assert_eq!(copied.copy_in_use(both(), Some(&writes)).0, 0);
        assert_eq!(copied.base_bytes(), CHUNK.to_u64());
        pages[WORDS - 1] ^= 1;
        pages[WORDS] ^= 1;
        assert_eq!(copied.copy_in(both()).0, 2);
        assert_eq!(copied.copy_in(both()).0, 0);
        Ok(())
    }

    #[test]
    fn chunk_matches_detects_single_byte_diffs_at_any_position() {
        let mut was = [0u64; WORDS];
        let mut buf = vec![0u8; CHUNK];
        for (i, byte) in buf.iter_mut().enumerate() {
            *byte = (i.wrapping_mul(31) ^ 0x5a) as u8;
        }
        // SAFETY: the buffer holds one full chunk for each read below.
        unsafe { read_chunk(buf.as_ptr(), &mut was) };
        assert!(unsafe { chunk_matches(buf.as_ptr(), was.as_ptr().cast()) });
        for pos in 0..CHUNK {
            buf[pos] ^= 1;
            assert!(
                !unsafe { chunk_matches(buf.as_ptr(), was.as_ptr().cast()) },
                "missed diff at byte {pos}"
            );
            buf[pos] ^= 1;
        }
        assert!(unsafe { chunk_matches(buf.as_ptr(), was.as_ptr().cast()) });
    }

    /// A shader bound at a nonzero buffer offset may still read bytes in an earlier chunk of the
    /// same buffer: syncing the whole buffer for reads copies preceding chunks into the GPU copy
    /// without marking the buffer writable, and later adding a write use merges GPU writes back.
    #[test]
    fn full_buffer_read_syncs_preceding_chunk_and_upgrades_to_writeback_when_drawn_writable()
    -> Result<(), &'static str> {
        let len = 2 * CHUNK;
        let mut pages = chunks(2);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        // SAFETY: `pages` outlives `copied`.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.ok_or("copy")?);

        // CPU modifies byte 4092 (end of chunk 0, preceding a 4096-byte binding offset).
        let sentinel = 0xdead_beefu32.to_le_bytes();
        // SAFETY: `CHUNK - 4..CHUNK` lies within `pages`.
        unsafe {
            std::ptr::copy_nonoverlapping(sentinel.as_ptr(), home.as_ptr().add(CHUNK - 4), 4)
        };

        let used = Used::default();
        used.add_ranges(&copied, false, 0, std::iter::once(0..len.to_u64()));
        let uses = used.take();
        let u = &uses[0];
        assert!(
            u.writes.is_empty(),
            "read-only binding must have no write ranges"
        );
        copy_in(&uses);
        assert_eq!(copied.base_bytes(), 0, "read-only chunks need no base");
        let mut got = [0u8; 4];
        // SAFETY: `CHUNK - 4..CHUNK` lies within `copied.copy`.
        unsafe {
            std::ptr::copy_nonoverlapping(copied.copy.as_ptr().add(CHUNK - 4), got.as_mut_ptr(), 4)
        };
        assert_eq!(
            got, sentinel,
            "chunk before binding offset must be synced for read-only shader access"
        );
        // A stray GPU write is not merged back when the command buffer only read the buffer.
        // SAFETY: `CHUNK` lies within `copied.copy` and `pages`.
        unsafe { copied.copy.as_ptr().add(CHUNK).write(0x77) };
        merge_back(&uses, false);
        // SAFETY: the second chunk is in the pages.
        assert_eq!(unsafe { home.as_ptr().add(CHUNK).read() }, 0);

        // Once a draw with a writable pipeline marks the buffer writable, GPU writes merge back.
        let used = Used::default();
        used.add_ranges(&copied, false, 0, std::iter::once(0..len.to_u64()));
        used.add_ranges(&copied, true, 0, std::iter::once(0..len.to_u64()));
        let uses = used.take();
        copy_in(&uses);
        assert_eq!(
            copied.base_bytes(),
            len.to_u64(),
            "including unchanged chunk 0"
        );
        // SAFETY: the second chunk is in the copy.
        unsafe { copied.copy.as_ptr().add(CHUNK).write(0x99) };
        merge_back(&uses, false);
        // SAFETY: the second chunk is in the pages.
        assert_eq!(
            unsafe { home.as_ptr().add(CHUNK).read() },
            0x99,
            "writable draw must merge GPU writes back"
        );
        Ok(())
    }

    #[test]
    fn part_synced_skips_already_synced_readonly_chunks_and_clears_on_wait_or_write()
    -> Result<(), &'static str> {
        let len = 4 * CHUNK;
        let mut pages = chunks(4);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        // SAFETY: `pages` outlives `copied`.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.ok_or("copy")?);
        let synced = PartSynced::default();

        // Part 1 reads chunks 0..2 with record=true (cut part).
        // SAFETY: byte 0 is inside chunk 0.
        unsafe { home.as_ptr().write(0x11) };
        let used = Used::default();
        used.add_ranges(&copied, false, 0, std::iter::once(0..(2 * CHUNK).to_u64()));
        let uses = used.take();
        copy_in_part(&uses, &synced, true);
        // SAFETY: chunk 0 is inside `copied.copy`.
        assert_eq!(unsafe { copied.copy.as_ptr().read() }, 0x11);

        // Mutate chunk 0 (already synced in Part 1) and chunk 2 (new in Part 2).
        // Part 2 reading chunks 0..3 must skip re-scanning chunk 0..2 and only sync chunk 2.
        // SAFETY: bytes 0 and 2*CHUNK lie inside `pages`.
        unsafe {
            home.as_ptr().write(0x22);
            home.as_ptr().add(2 * CHUNK).write(0x33);
        }
        let used = Used::default();
        used.add_ranges(&copied, false, 0, std::iter::once(0..(3 * CHUNK).to_u64()));
        let uses = used.take();
        copy_in_part(&uses, &synced, true);
        // SAFETY: chunks 0 and 2 lie inside `copied.copy`.
        assert_eq!(
            unsafe { copied.copy.as_ptr().read() },
            0x11,
            "already-synced read-only chunk 0 is skipped on Part 2"
        );
        assert_eq!(
            unsafe { copied.copy.as_ptr().add(2 * CHUNK).read() },
            0x33,
            "newly reached chunk 2 is synced on Part 2"
        );

        // Clearing on `encodeWaitForEvent` forces Part 3 to re-scan chunk 0.
        synced.clear();
        let used = Used::default();
        used.add_ranges(&copied, false, 0, std::iter::once(0..CHUNK.to_u64()));
        let uses = used.take();
        copy_in_part(&uses, &synced, true);
        // SAFETY: chunk 0 lies inside `copied.copy`.
        assert_eq!(
            unsafe { copied.copy.as_ptr().read() },
            0x22,
            "event wait clears PartSynced so new CPU writes are observed"
        );

        // A writable use on Part 4 is never skipped, creates its base, and evicts the copy.
        // SAFETY: byte 0 lies inside `pages`.
        unsafe { home.as_ptr().write(0x44) };
        let used = Used::default();
        used.add_ranges(&copied, true, 0, std::iter::once(0..CHUNK.to_u64()));
        let uses = used.take();
        copy_in_part(&uses, &synced, false);
        // SAFETY: chunk 0 lies inside `copied.copy`.
        assert_eq!(unsafe { copied.copy.as_ptr().read() }, 0x44);
        assert_eq!(copied.base_bytes(), CHUNK.to_u64());
        assert!(synced.lookup(&copied).is_none());
        Ok(())
    }

    #[test]
    fn part_synced_overflow_never_marks_gap_chunks_as_synced() -> Result<(), &'static str> {
        // Two parts each read 40 disjoint even chunks (80 > MAX_RANGES = 64). Merging their
        // cached coverage must stay exact rather than widening to Ranges::All, so untouched odd
        // gap chunks are still synchronized when a later part reads them.
        const TOTAL_CHUNKS: usize = 160;
        let len = TOTAL_CHUNKS * CHUNK;
        let mut pages = chunks(TOTAL_CHUNKS);
        let home = NonNull::new(pages.as_mut_ptr().cast::<u8>()).ok_or("pages")?;
        // SAFETY: `pages` outlives `copied`.
        let copied = Arc::new(unsafe { copy_of(home, len, Kind::Merges) }.ok_or("copy")?);
        let synced = PartSynced::default();

        // Part 1 reads 40 disjoint even chunks: 0, 2, ..., 78.
        let used = Used::default();
        let part1 = (0..40).map(|i| {
            let start = (2 * i * CHUNK).to_u64();
            start..start + CHUNK.to_u64()
        });
        used.add_ranges(&copied, false, 0, part1);
        copy_in_part(&used.take(), &synced, true);

        // Part 2 reads 40 more disjoint even chunks: 80, 82, ..., 158.
        let used = Used::default();
        let part2 = (40..80).map(|i| {
            let start = (2 * i * CHUNK).to_u64();
            start..start + CHUNK.to_u64()
        });
        used.add_ranges(&copied, false, 0, part2);
        copy_in_part(&used.take(), &synced, true);

        // Cached coverage must stay bounded and never widen to All.
        match synced.lookup(&copied) {
            Some(Ranges::Known(runs)) => assert_eq!(runs.len(), MAX_RANGES),
            other => panic!("expected bounded Ranges::Known, got {other:?}"),
        }

        // Write into untouched odd gap chunks (both inside and beyond the retained prefix)
        // and verify Part 3 synchronizes them into `copied.copy`.
        let early_gap = CHUNK;
        let late_gap = 159 * CHUNK;
        // SAFETY: `early_gap` and `late_gap` lie inside `pages`.
        unsafe {
            home.as_ptr().add(early_gap).write(0x5a);
            home.as_ptr().add(late_gap).write(0xa5);
        }
        let used = Used::default();
        used.add_ranges(
            &copied,
            false,
            0,
            [
                early_gap.to_u64()..(early_gap + CHUNK).to_u64(),
                late_gap.to_u64()..(late_gap + CHUNK).to_u64(),
            ]
            .into_iter(),
        );
        copy_in_part(&used.take(), &synced, false);
        // SAFETY: `early_gap` and `late_gap` lie inside `copied.copy`.
        assert_eq!(
            unsafe { copied.copy.as_ptr().add(early_gap).read() },
            0x5a,
            "untouched early gap chunk must still be synced after cache overflow"
        );
        assert_eq!(
            unsafe { copied.copy.as_ptr().add(late_gap).read() },
            0xa5,
            "untouched late gap chunk must still be synced after cache overflow"
        );
        Ok(())
    }
}
