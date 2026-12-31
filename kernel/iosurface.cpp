// SPDX-License-Identifier: GPL-3.0-or-later

#include "iosurface.h"

#include <mutex>
#include <new>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>  // Tuxintosh: retry deadlines
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "gpu.h"
#include "ipc.h"
#include "log.h"
#include "path.h"
#include "proc.h"  // Tuxintosh: distinguish recycled task slots
#include "shm.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::iosurface {
namespace {

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xe00002c2);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xe00002bd);
constexpr int32_t kIOReturnNotFound = static_cast<int32_t>(0xe00002f0);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xe00002c7);

constexpr int kMaxSurfaces = 4096;
constexpr uint64_t kStatePage = vm::kPage;  // the shared state before the pixels
// Tuxintosh: reply + 0x10 points to five 64-bit timestamps and a detach mode.
// The 16 KiB layout's literal 0x2000 would put them in the pixels or past
// the mapping on x86_64. Keep the block in the second half of the state page.
constexpr uint64_t kState2 = kStatePage / 2;

// State every client reads through the pointer at reply + 8 (offsets from
// IOSurface.framework's accessors).
constexpr uint64_t kStRegistryId = 0x0, kStSeed = 0xc, kStUseCount = 0x18, kStDisplayable = 0x2d;
// ikernel's own word at the state page's end, which no client reads: nonzero once the GPU was
// asked to work on the surface in place, so its CPU locks go to the GPU's host.
constexpr uint64_t kStOnGpu = kStatePage - 8;
static_assert(kState2 > kStDisplayable && kState2 + 6 * sizeof(uint64_t) <= kStOnGpu);

struct Surface {
  bool used;
  uint32_t id;
  int32_t refs;  // client references in all processes (and one per port made for it)
  Props p;
  // In the surface RAM: its state page and pixels are the `ram_len` bytes from `ram_at`.
  bool in_ram;
  // No longer a surface (find passes it by): its part of the surface RAM is not given out
  // again until the GPU's host uses it no more.
  bool dying;
  bool on_gpu;  // the GPU was asked to work on it in place
  bool scrub_later;  // Tuxintosh: GPU finished, clearing the range needs another try
  uint64_t ram_at, ram_len;
  // Tuxintosh: a short-lived failure to map the metadata page at a remote
  // release must not lose the debit or pin the pixel storage indefinitely.
  uint32_t pending_debits;
  // Tuxintosh: quarantined GPU storage, retried on subsequent allocations.
  uint64_t ack_after;
  // Tuxintosh: reclaim a scrub interrupted by the verified death of its owner.
  int32_t scrub_pid;
  uint8_t* values;
  uint32_t values_size, value_generation;
};

// Tuxintosh: a reaping process cannot see the former client's local mappings.
// Hold references to its surfaces in the common arena until the task leaves.
// A fork does not give the child the parent's claims. Mach ports have separate
// references which survive exec and disappear with their last send right.
struct Client {
  Client* next;
  uint32_t id;
  int32_t pid;
  int refs;
  unsigned uses;
};
constexpr unsigned kBuckets = 32;
struct Owner {
  int32_t live_pid;
  Client* bucket[kBuckets];
};

struct Table {
  shm::Lock lock;
  uint32_t next_id;
  std::atomic<uint32_t> pending_clears;
  std::atomic<uint32_t> debit_retries;  // Tuxintosh: avoid a table scan on the normal path
  std::atomic<uint32_t> pending_acks;
  unsigned ack_cursor;
  uint32_t value_bytes;
  // Tuxintosh: earliest pending retry after a full unsuccessful scan.
  uint64_t next_poll;
  // Tuxintosh: scan 512 bytes on task exit, touching just the current scrubs.
  uint64_t scrubbing[(kMaxSurfaces + 63) / 64];
  Owner owners[ipc::kMaxTasks];  // Tuxintosh
  // Hints only. Index zero is both a valid slot and the initial guess.
  // The caller holds the same lock for publication, validation and use.
  uint16_t by_id[kMaxSurfaces];
  Surface s[kMaxSurfaces];
};

Table* g;

// This process's mappings (g_local_lock: its threads make and drop them at the same time,
// the one that shows the display's swaps among them).
struct Local {
  uint32_t id;
  uint64_t addr, len;
  int refs;
  bool in_ram;
  uint64_t ram_at;
};
std::mutex g_local_lock;
std::vector<Local> g_local;
// Tuxintosh: keep system failure diagnostics bounded even for a retry loop.
std::atomic<uint32_t> g_map_diagnostics{0};

void file_of(uint32_t id, char* out, size_t cap) {
  snprintf(out, cap, "%s/ios-%u", path::shm_dir(), id);
}

Surface* find(uint32_t id) {
  // Display and capture clients repeatedly pass a small pool of frames.
  // Check the full ID and lifetime even on a hit. A slot may have been
  // reclaimed or the low ID bits may have collided since the last use.
  static_assert(kMaxSurfaces <= UINT16_MAX);
  auto& hint = g->by_id[id % kMaxSurfaces];
  if (hint < kMaxSurfaces) {
    auto& s = g->s[hint];
    if (s.used && !s.dying && s.id == id) return &s;
  }
  for (auto& s : g->s) {
    if (s.used && !s.dying && s.id == id) {
      hint = static_cast<uint16_t>(&s - g->s);
      return &s;
    }
  }
  return nullptr;
}

// Tuxintosh: under the table lock. A task may already have a new occupant
// when the previous owner finishes draining its holds outside the IPC lock.
Client** client_slot(uint32_t id) {
  const auto pid = proc::self_pid();
  Owner& o = g->owners[ipc::current_task()];
  if (o.live_pid != pid) return nullptr;
  Client** link = &o.bucket[id % kBuckets];
  while (*link && ((*link)->id != id || (*link)->pid != pid)) link = &(*link)->next;
  return link;
}

bool reserve_client(Surface& s) {
  Client** slot = client_slot(s.id);
  if (!slot || s.refs == INT32_MAX) return false;
  if (!*slot) {
    *slot = shm::make<Client>();
    (*slot)->pid = proc::self_pid();
    (*slot)->id = s.id;
  }
  ++(*slot)->refs;
  ++s.refs;
  return true;
}

// Room for `len` bytes in the surface RAM of `size` bytes, among the surfaces there (g->lock
// held): the lowest that fits, whole pages. False where none does.
bool ram_room(uint64_t len, uint64_t size, uint64_t* at) {
  // The parts taken, in order: few enough (kMaxSurfaces) to sort at each create.
  static thread_local std::vector<std::pair<uint64_t, uint64_t>> taken;
  taken.clear();
  for (const auto& s : g->s)
    if (s.used && s.in_ram) taken.emplace_back(s.ram_at, s.ram_len);
  std::sort(taken.begin(), taken.end());
  uint64_t from = 0;
  for (const auto& [start, bytes] : taken) {
    if (start >= from && start - from >= len) break;
    if (start + bytes > from) from = start + bytes;
  }
  if (from > size || len > size - from) return false;
  *at = from;
  return true;
}

// No saved pointers or retained mappings. Under g_local_lock, both a
// vector reallocation and a shifted or cleared entry are safe misses.
Local* find_local(uint32_t id) {
  static uint16_t slots[512];
  auto& hint = slots[id % 512];
  if (hint < g_local.size() && g_local[hint].id == id) return &g_local[hint];
  for (size_t i = 0; i < g_local.size(); ++i) {
    if (g_local[i].id != id) continue;
    hint = static_cast<uint16_t>(i);
    return &g_local[i];
  }
  return nullptr;
}

// This process's mapping of surface id, as it is now.
bool local(uint32_t id, Local* out) {
  std::lock_guard<std::mutex> hold(g_local_lock);
  const Local* l = find_local(id);
  if (!l) return false;
  *out = *l;
  return true;
}

uint64_t align(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

// IOSurface's own alignment of the rows and plane offsets it works out.
constexpr uint64_t kRowAlign = 64;

// IOSurface reports dimensions in pixels, even when one element stores a tile. A stride left out
// is the row's bytes rounded up to `row_align`. `bytes_known`: the element's bytes are the
// creator's or its format's, not a guess. `extent` is what full rows of the stride take, which a
// size the creator gave may stop short of.
bool layout_rows(uint64_t width, uint64_t height, uint64_t ew, uint64_t eh, uint64_t bytes,
                 uint64_t row_align, bool bytes_known, uint64_t& stride, uint64_t& size,
                 uint64_t& extent) {
  const uint64_t columns = width / ew + (width % ew != 0);
  const uint64_t rows = height / eh + (height % eh != 0);
  uint64_t row_bytes;
  if (__builtin_mul_overflow(columns, bytes, &row_bytes)) return false;
  if (!stride) {
    if (row_bytes > UINT64_MAX - (row_align - 1)) return false;
    stride = align(row_bytes, row_align);
  } else if (!bytes_known) {
    // A row's elements of a guessed size say nothing of the creator's stride: hold it to full rows.
    row_bytes = stride;
  } else if (rows && stride < row_bytes) {
    return false;
  }
  if (__builtin_mul_overflow(rows, stride, &extent)) return false;
  if (!size) {
    size = extent;
    return true;
  }
  // A caller may size the buffer to the last row's elements without trailing stride padding
  // (e.g. (rows - 1) * stride + row_bytes, or row_bytes for a single row).
  const uint64_t min_extent = rows ? (rows - 1) * stride + row_bytes : 0;
  return min_extent <= size;
}

// Tuxintosh: IOSurfaceIsInUse reads the common state word in all clients.
void adjust_uses(uint64_t addr, bool add, uint32_t amount = 1) {
  auto& n = *reinterpret_cast<std::atomic<uint64_t>*>(addr + kStUseCount);
  if (add) {
    n.fetch_add(amount);
    return;
  }
  uint64_t v = n.load();
  while (v && !n.compare_exchange_weak(v, v > amount ? v - amount : 0)) {}
}

// Tuxintosh: the local mutex stays held through each access to the mapping.
// The table lock is never held while opening a file or talking to the GPU.
void retry_debits(const Local& l) {
  if (!g->debit_retries.load(std::memory_order_relaxed)) return;
  shm::Hold h(g->lock);
  if (Surface* s = find(l.id); s && s->pending_debits) {
    adjust_uses(l.addr, false, s->pending_debits);
    s->pending_debits = 0;
    g->debit_retries.fetch_sub(1, std::memory_order_relaxed);
  }
}

// A Mach send right can die in a process that has never looked up the
// surface. Its reference pins the storage until after this call returns.
bool change_shared_use(uint32_t id, bool add) {
  {
    std::lock_guard<std::mutex> hold(g_local_lock);
    if (const auto* entry = find_local(id)) {
      const Local& l = *entry;
      retry_debits(l);
      adjust_uses(l.addr, add);
      return true;
    }
  }
  bool ram;
  uint64_t at;
  {
    shm::Hold h(g->lock);
    Surface* s = find(id);
    if (!s) return false;
    ram = s->in_ram;
    at = ram ? s->ram_at : 0;
  }
  // The sender may have passed the right on without ever mapping it.
  // Only temporarily map its state page. No client or pixel mapping is made.
  int fd = -1;
  uint64_t size = 0;
  if (ram) {
    if (!gpu::surface_ram(&fd, &size)) size = 0;
  } else {
    char f[path::kMax + 64];
    file_of(id, f, sizeof f);
    do fd = open(f, O_RDWR | O_CLOEXEC | O_NOFOLLOW); while (fd == -1 && errno == EINTR);
    struct stat st{};
    if (fd != -1 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0)
      size = static_cast<uint64_t>(st.st_size);
  }
  void* page = MAP_FAILED;
  if (fd >= 0) {
    if (at <= size && kStatePage <= size - at)
      page = mmap(nullptr, kStatePage, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<off_t>(at));
    close(fd);
  }
  if (page == MAP_FAILED) {
    if (!add) {
      shm::Hold h(g->lock);
      if (Surface* s = find(id); s && !s->pending_debits++)
        g->debit_retries.fetch_add(1, std::memory_order_relaxed);
    }
    if (g_map_diagnostics.fetch_add(1) < 8)
      logf("ikernel: IOSurface %u: metadata unavailable during %s", id, add ? "acquire" : "release");
    return false;
  }
  Local l{id, reinterpret_cast<uint64_t>(page), kStatePage, 0, ram, at};
  retry_debits(l);
  adjust_uses(l.addr, add);
  munmap(page, kStatePage);
  return true;
}

// Maps surface id here (or adds a reference to its mapping): its own file, or with `in_ram`
// its part of the surface RAM from `ram_at`.
bool attach(uint32_t id, uint64_t alloc_size, bool create, Local* out, bool in_ram = false, uint64_t ram_at = 0) {
  std::lock_guard<std::mutex> hold(g_local_lock);
  if (auto* l = find_local(id)) {
    retry_debits(*l);
    ++l->refs;
    *out = *l;
    return true;
  }
  char f[path::kMax + 64];
  uint64_t len = kStatePage + alloc_size;
  int fd = -1;
  uint64_t ram_size = 0;
  if (in_ram) {
    if (!gpu::surface_ram(&fd, &ram_size) || ram_at > ram_size || len > ram_size - ram_at) {
      if (fd >= 0) close(fd);
      if (g_map_diagnostics.fetch_add(1) < 8)
        logf("ikernel: IOSurface %u: no surface RAM here for its %llu bytes at %#llx", id,
             (unsigned long long)len, (unsigned long long)ram_at);
      return false;
    }
  } else {
    if (create) mkdir(path::shm_dir(), 0777);
    file_of(id, f, sizeof f);
    fd = open(f, create ? O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC : O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0 || (create && ftruncate(fd, static_cast<off_t>(len)) != 0)) {
      logf("ikernel: IOSurface %u: %s: %s", id, f, strerror(errno));
      if (fd >= 0) close(fd);
      return false;
    }
  }
  uint64_t addr = vm::allocate(len, vm::kHeapRangeLo);
  void* r = addr ? mmap(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd,
                        static_cast<off_t>(in_ram ? ram_at : 0))
                 : MAP_FAILED;
  // Tuxintosh: the surface RAM descriptor is a pinned copy, not the cache slot.
  const int map_error = r == MAP_FAILED && addr ? errno : 0;
  close(fd);
  if (r == MAP_FAILED) {
    if (g_map_diagnostics.fetch_add(1) < 8)
      logf("ikernel: IOSurface %u: %s failed, backing %s, %llu bytes, errno %d", id,
           addr ? "mmap" : "VM allocation", in_ram ? "GPU RAM" : "file",
           (unsigned long long)len, map_error);
    if (addr) vm::release(addr, len);
    return false;
  }
  g_local.push_back({id, addr, len, 1, in_ram, ram_at});
  *out = g_local.back();
  if (!create) retry_debits(*out);
  return true;
}

void detach(uint32_t id) {
  std::lock_guard<std::mutex> hold(g_local_lock);
  Local* l = find_local(id);
  if (!l || --l->refs > 0) return;
  vm::release(l->addr, l->len);
  g_local.erase(g_local.begin() + (l - g_local.data()));
}

// Tuxintosh: both transitions hold the table lock. A reaper may inherit
// the lock of a killed thread. Publish the index before starting a scrub,
// and the next disposition before releasing the owner. An extra bit after
// interruption is harmless. A stale reaper cannot act on a new occupant.
void begin_scrub(Surface& s) {
  const unsigned i = static_cast<unsigned>(&s - g->s);
  g->scrubbing[i / 64] |= uint64_t{1} << (i % 64);
  std::atomic_thread_fence(std::memory_order_release);
  s.scrub_pid = proc::self_pid();
}
void finish_scrub(Surface& s) {
  const unsigned i = static_cast<unsigned>(&s - g->s);
  std::atomic_thread_fence(std::memory_order_release);
  s.scrub_pid = 0;
  g->scrubbing[i / 64] &= ~(uint64_t{1} << (i % 64));
}

// Tuxintosh: the GPU has let go. A temporary fd shortage must not either
// return old pixels to another client or permanently strand the allocation.
void clear_released(uint32_t id, uint64_t ram_at, uint64_t ram_len) {
  int fd = -1;
  uint64_t ram_size = 0;
  bool cleared = false;
  if (gpu::surface_ram(&fd, &ram_size)) {
    if (ram_at <= ram_size && ram_len <= ram_size - ram_at) {
      int rc;
      do rc = fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                        static_cast<off_t>(ram_at), static_cast<off_t>(ram_len));
      while (rc < 0 && errno == EINTR);
      cleared = rc == 0;
    }
    close(fd);
  }
  if (!cleared && g_map_diagnostics.fetch_add(1) < 8)
    logf("ikernel: IOSurface %u: clearing released GPU RAM deferred", id);
  shm::Hold h(g->lock);
  for (auto& s : g->s) {
    if (!s.used || !s.dying || s.id != id) continue;
    if (cleared) s.used = false;
    else {
      s.scrub_later = true;
      g->pending_clears.fetch_add(1, std::memory_order_relaxed);
    }
    finish_scrub(s);
    return;
  }
}

// One retry per allocation, outside the table lock. Only a range already
// retired by the GPU can be claimed. A concurrent retry cannot claim it twice.
void retry_clear() {
  if (!g->pending_clears.load(std::memory_order_relaxed)) return;
  uint32_t id = 0;
  uint64_t at = 0, len = 0;
  {
    shm::Hold h(g->lock);
    for (auto& s : g->s) {
      if (!s.used || !s.dying || !s.scrub_later) continue;
      begin_scrub(s);
      s.scrub_later = false;
      g->pending_clears.fetch_sub(1, std::memory_order_relaxed);
      id = s.id; at = s.ram_at; len = s.ram_len;
      break;
    }
  }
  if (id) clear_released(id, at, len);
}

// Tuxintosh: an exiting app can still own the GPU connection that holds
// its last surfaces. Waiting here for the same process to exit deadlocks
// until the transport timeout. Leave such pages in the existing dying set.
// A later allocator must receive the GPU acknowledgement before scrubbing.
uint64_t retry_clock() {
  using namespace std::chrono;
  return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count()) + 1;
}

bool retry_retirement() {
  if (!g->pending_acks.load(std::memory_order_relaxed)) return false;
  uint32_t id = 0, slot = 0;
  const uint64_t now = retry_clock();
  {
    shm::Hold h(g->lock);
    if (now < g->next_poll) return false;
    uint64_t next = now + 250;
    for (unsigned i = 0; i < kMaxSurfaces; ++i) {
      slot = g->ack_cursor++ % kMaxSurfaces;
      Surface& s = g->s[slot];
      if (!s.used || !s.dying || !s.ack_after) continue;
      if (s.ack_after > now) {
        next = std::min(next, s.ack_after);
        continue;
      }
      s.ack_after = now + 250;  // recover even if the polling process dies
      id = s.id;
      break;
    }
    if (!id) g->next_poll = next;
  }
  if (!id || !gpu::surface_retired(id)) return false;
  uint64_t at, len;
  {
    shm::Hold h(g->lock);
    Surface& s = g->s[slot];
    if (!s.used || !s.dying || s.id != id || !s.ack_after) return false;
    begin_scrub(s);
    s.ack_after = 0;
    g->pending_acks.fetch_sub(1, std::memory_order_relaxed);
    at = s.ram_at;
    len = s.ram_len;
  }
  clear_released(id, at, len);
  return true;
}

// Tuxintosh: a dead image can own several references to one surface.
void drop_global(uint32_t id, int count = 1, bool defer_gpu = false) {
  bool gone = false, in_ram = false, on_gpu = false;
  uint64_t ram_at = 0, ram_len = 0;
  {
    shm::Hold h(g->lock);
    Surface* s = find(id);
    if (s && (s->refs -= count) <= 0) {
      gone = true;
      g->value_bytes -= s->values_size;
      shm::free(s->values);
      s->values = nullptr;
      s->values_size = s->value_generation = 0;
      if (s->pending_debits) g->debit_retries.fetch_sub(1, std::memory_order_relaxed);
      in_ram = s->in_ram, on_gpu = s->on_gpu, ram_at = s->ram_at, ram_len = s->ram_len;
      if (in_ram) s->dying = true;  // its part of the surface RAM stays its own for now
      else s->used = false;
      if (in_ram && !(on_gpu && defer_gpu)) begin_scrub(*s);
      if (in_ram && on_gpu && defer_gpu) {
        g->next_poll = 0;
        s->ack_after = 1;
        g->pending_acks.fetch_add(1, std::memory_order_relaxed);
        return;
      }
    }
  }
  if (!gone) return;
  if (!in_ram) {
    char f[path::kMax + 64];
    file_of(id, f, sizeof f);
    unlink(f);
    return;
  }
  // The GPU's host writes its copy of a surface to the pixels as it lets go of them, after the
  // surface's last holder has: the part is given out again only once it has.
  if (on_gpu && !gpu::surface_gone(id)) {
    shm::Hold h(g->lock);
    for (auto& s : g->s) {
      if (!s.used || !s.dying || s.id != id) continue;
      s.ack_after = retry_clock() + 250;
      g->pending_acks.fetch_add(1, std::memory_order_relaxed);
      finish_scrub(s);
      break;
    }
    return;
  }
  clear_released(id, ram_at, ram_len);
}

// Tuxintosh: unlink a claim first. Until drop_global, the backing is pinned
// independently of both the process table and the lifetime of the local map.
bool release_client(uint32_t id, bool mapped, bool defer_gpu = false) {
  Client* last = nullptr;
  {
    shm::Hold h(g->lock);
    Client** link = client_slot(id);
    if (!link || !*link) return false;
    if (!--(*link)->refs) {
      last = *link;
      *link = last->next;
    }
  }
  if (last) {
    if (last->uses) change_shared_use(id, false);
    shm::free(last);
  }
  if (mapped) detach(id);
  drop_global(id, 1, defer_gpu);
  return true;
}

// Tuxintosh: remove one client at a time. The rest stay reachable in
// shared memory if a reaper itself exits during the release.
void release_image(int task, int32_t pid) {
  if (!g || task < 0 || task >= ipc::kMaxTasks) return;
  unsigned i = 0;
  while (i < kBuckets) {
    Client* c = nullptr;
    {
      shm::Hold h(g->lock);
      Owner& o = g->owners[task];
      for (; i < kBuckets; ++i) {
        Client** link = &o.bucket[i];
        while (*link && (*link)->pid != pid) link = &(*link)->next;
        if (*link) {
          c = *link;
          *link = c->next;
          break;
        }
      }
    }
    if (!c) break;
    if (c->uses) change_shared_use(c->id, false);
    drop_global(c->id, c->refs, true);
    shm::free(c);
  }
}

// The create/lookup reply ("lock result"): 0x88 bytes, then one 0x98-byte record per
// plane (at least one).
void reply(const Props& p, uint32_t id, const Local& l, std::vector<uint8_t>& out) {
  uint32_t n = p.plane_count ? p.plane_count : 1;
  out.assign(0x88 + n * 0x98ull, 0);
  uint8_t* b = out.data();
  auto u64 = [&](size_t off, uint64_t v) { memcpy(b + off, &v, 8); };
  auto u32 = [&](size_t off, uint32_t v) { memcpy(b + off, &v, 4); };
  auto u16 = [&](size_t off, uint16_t v) { memcpy(b + off, &v, 2); };
  u64(0x00, l.addr + kStatePage);
  u64(0x08, l.addr);
  u64(0x10, l.addr + kState2);
  u32(0x18, id);
  u64(0x20, p.alloc_size);
  u64(0x28, p.width);
  u64(0x30, p.height);
  u64(0x38, p.bytes_per_row);
  u64(0x40, 0);  // offset
  u32(0x48, p.pixel_format);
  u32(0x58, p.plane_count);
  u16(0x60, p.bytes_per_element);
  b[0x62] = p.element_width;
  b[0x63] = p.element_height;
  u32(0x64, p.cache_mode);
  u64(0x78, 0x100001000ull + id);  // trace id
  for (uint32_t i = 0; i < p.plane_count; ++i) {
    size_t o = 0x88 + i * 0x98ull;
    const Plane& pl = p.planes[i];
    u64(o + 0x00, pl.width);
    u64(o + 0x08, pl.height);
    u64(o + 0x18, pl.offset);
    u64(o + 0x20, pl.bytes_per_row);
    u64(o + 0x28, pl.size);
    u16(o + 0x30, pl.bytes_per_element);
    b[o + 0x32] = pl.element_width;
    b[o + 0x33] = pl.element_height;
  }
}

std::atomic<uint32_t>* word(const Local& l, uint64_t off) {
  return reinterpret_cast<std::atomic<uint32_t>*>(l.addr + off);
}

int32_t lookup(uint32_t id, std::vector<uint8_t>& out) {
  Props p;
  bool in_ram;
  uint64_t ram_at;
  {
    shm::Hold h(g->lock);
    Surface* s = find(id);
    if (!s) return kIOReturnNotFound;
    if (!reserve_client(*s)) return kIOReturnNoMemory;
    p = s->p;
    in_ram = s->in_ram, ram_at = s->ram_at;
  }
  Local l;
  if (!attach(id, p.alloc_size, false, &l, in_ram, ram_at)) { release_client(id, false); return kIOReturnNoMemory; }
  reply(p, id, l, out);
  return 0;
}

}  // namespace

namespace {

// layout() with the strides and plane offsets it derives aligned to `row_align`.
bool layout_at(Props& p, uint64_t row_align) {
  if (!p.pixel_format && !p.bytes_per_element && !p.plane_count && !p.alloc_size) p.pixel_format = 0x42475241;  // BGRA
  if (!p.element_width) p.element_width = 1;
  if (!p.element_height) p.element_height = 1;
  bool biplanar = p.pixel_format == 0x34323076 || p.pixel_format == 0x34323066 ||  // 420v 420f
                  p.pixel_format == 0x78343230 || p.pixel_format == 0x78663230;    // x420 xf20
  if (biplanar && !p.plane_count) {
    bool ten = (p.pixel_format >> 24) == 'x';
    p.plane_count = 2;
    p.planes[0] = {p.width, p.height, 0, 0, 0, static_cast<uint16_t>(ten ? 2 : 1), 1, 1};
    p.planes[1] = {(p.width + 1) / 2, (p.height + 1) / 2, 0, 0, 0, static_cast<uint16_t>(ten ? 4 : 2), 1, 1};
  }
  if (p.plane_count > 4) return false;
  // The bytes full rows of every plane take: the GPU's copy of a surface (the Metal bundle's
  // upload and write-back) moves each plane's rows at their stride, the last one's padding too.
  uint64_t backed = 0;
  if (p.plane_count) {
    uint64_t at = 0, needed = 0;
    for (uint32_t i = 0; i < p.plane_count; ++i) {
      Plane& pl = p.planes[i];
      if (!pl.element_width) pl.element_width = 1;
      if (!pl.element_height) pl.element_height = 1;
      const bool bytes_known = pl.bytes_per_element != 0;
      if (!pl.bytes_per_element) pl.bytes_per_element = 1;
      uint64_t extent;
      if (!layout_rows(pl.width, pl.height, pl.element_width, pl.element_height, pl.bytes_per_element,
                       row_align, bytes_known, pl.bytes_per_row, pl.size, extent)) return false;
      if (!pl.offset && i) pl.offset = align(at, row_align);
      if (pl.offset > (1ull << 31) || pl.size > (1ull << 31) - pl.offset) return false;
      if (extent > (1ull << 31) - pl.offset) return false;
      at = std::max(at, pl.offset + pl.size);
      backed = std::max(backed, pl.offset + extent);
      needed = std::max(needed, pl.offset + std::min(pl.size, extent));
    }
    if (!p.alloc_size) p.alloc_size = at;
    // Tuxintosh: a size that the creator gave must hold the rows of each plane, not the size
    // that it gave the plane. VideoToolbox of macOS 26 asks for a 10-bit 4K surface
    // ('x420') whose plane sizes end after its total size, and tries again without end
    // when it is refused. iDroid has `at` here.
    if (p.alloc_size < needed) return false;
    if (!p.bytes_per_row) p.bytes_per_row = p.planes[0].bytes_per_row;
    if (!p.bytes_per_element) p.bytes_per_element = p.planes[0].bytes_per_element;
  } else {
    bool bytes_known = true;
    if (!p.bytes_per_element) {
      switch (p.pixel_format) {
        case 0x4c303038: case 0x41303038: p.bytes_per_element = 1; break;  // L008 A008
        case 0x4c303068: case 0x4c303136: case 0x32433038: p.bytes_per_element = 2; break;  // L00h L016 2C08
        case 0x32433066: case 0x52476841: p.bytes_per_element = 8; break;  // 2C0f RGhA
        case 0x52476641: p.bytes_per_element = 16; break;  // RGfA
        case 0x42475241: case 0x52474241: p.bytes_per_element = 4; break;  // BGRA RGBA
        default: p.bytes_per_element = 4; bytes_known = false;
      }
    }
    if (!layout_rows(p.width, p.height, p.element_width, p.element_height, p.bytes_per_element,
                     row_align, bytes_known, p.bytes_per_row, p.alloc_size, backed)) return false;
  }
  // A size the creator gave that stops short of the last row's padding is backed to the end of
  // that padding, so that no copy of whole rows passes the surface's memory.
  if (p.alloc_size && p.alloc_size < backed) p.alloc_size = backed;
  if (!p.alloc_size) p.alloc_size = vm::kPage;
  if (p.alloc_size > (1ull << 31)) return false;
  p.alloc_size = vm::round_up(p.alloc_size);
  return true;
}

// Whether two of the planes laid out share bytes.
bool planes_overlap(const Props& p) {
  for (uint32_t i = 0; i < p.plane_count; ++i)
    for (uint32_t j = i + 1; j < p.plane_count; ++j) {
      const Plane& a = p.planes[i];
      const Plane& b = p.planes[j];
      if (a.size && b.size && a.offset < b.offset + b.size && b.offset < a.offset + a.size) return true;
    }
  return false;
}

}  // namespace

// Fills in what the creator left out, the way IOSurface derives it. Where the GPU's host takes
// linear images in place only at rows wider than IOSurface's 64 bytes (gpu::surface_row_alignment),
// the strides and plane offsets left out are aligned to that, so that the GPU can work on the
// surface's own pages. A layout the wider rows no longer fit (a size the creator gave, or a plane
// at an offset it gave) is laid out at 64 bytes, as it was without a host: the GPU then works on a
// copy of the surface, and no surface that a 64-byte layout takes is refused.
bool layout(Props& p) {
  const uint64_t host = gpu::surface_row_alignment();
  if (host > kRowAlign) {
    Props wide = p;
    if (layout_at(wide, host) && !planes_overlap(wide)) {
      p = wide;
      return true;
    }
  }
  return layout_at(p, kRowAlign);
}

// Tuxintosh: the last send right ends this port's single implicit use.
void port_gone(uint32_t id) {
  change_shared_use(id, false);
  drop_global(id);
}

// Tuxintosh: called on verified task destruction, including by a reaper.
void task_gone(int task, int32_t pid) { release_image(task, pid); }

// Tuxintosh: only an actual host wait proves that no thread can still
// punch a hole in a range. Never reclaim based on an elapsed deadline.
// The holder may have died before asking the GPU, so require a fresh ack.
void after_wait(int32_t pid) {
  if (!g || pid <= 0) return;
  {
    shm::Hold h(g->lock);
    bool recovered = false;
    for (unsigned i = 0; i < (kMaxSurfaces + 63) / 64; ++i) {
      uint64_t bits = g->scrubbing[i];
      while (bits) {
        const unsigned index = i * 64 + __builtin_ctzll(bits);
        bits &= bits - 1;
        Surface& s = g->s[index];
        if (!s.used || !s.scrub_pid) {
          finish_scrub(s);
          continue;
        }
        if (!s.dying || s.scrub_pid != pid) continue;
        if (!s.scrub_later && !s.ack_after) {
          if (s.on_gpu) s.ack_after = 1;
          else s.scrub_later = true;
        }
        recovered = true;
      }
    }
    if (recovered) {
      // The owner may have stopped between a flag and its summary count.
      // Reconcile both under the same lock before handing off the slot.
      uint32_t clears = 0, acks = 0;
      for (auto& s : g->s) {
        if (!s.used || !s.dying) continue;
        clears += s.scrub_later;
        acks += s.ack_after != 0;
      }
      g->pending_acks.store(acks, std::memory_order_relaxed);
      g->pending_clears.store(clears, std::memory_order_relaxed);
      g->next_poll = 0;
      for (auto& s : g->s)
        if (s.used && s.dying && s.scrub_pid == pid) finish_scrub(s);
    }
  }
  retry_clear();
  if (!g->pending_acks.load(std::memory_order_relaxed)) return;
  // Start no more than 32 polls, for up to 5 ms. A final request or
  // punch can finish later. Never wait for an in-flight holder to go away.
  const uint64_t until = retry_clock() + 5;
  for (unsigned i = 0; i < 32 && retry_clock() < until; ++i)
    if (!retry_retirement()) break;
}

// Tuxintosh: IPC owns task slot allocation. Never acquire IPC under this lock.
void task_owner(int task, int32_t pid) {
  if (!g) return;  // task zero precedes IOSurface initialization
  shm::Hold h(g->lock);
  g->owners[task].live_pid = pid;
}

void init() {
  if (!g) g = shm::make<Table>();
  g->next_id = 1;
  task_owner(ipc::current_task(), proc::self_pid());
}

// Each IOSurface has its own immutable serialized value snapshot. Clients
// share its size and generation through the mapped state page. The pointer,
// authoritative length and revision always stay in the kernel arena.
int32_t read_values(uint32_t id, uint32_t* generation, std::vector<uint8_t>& bytes) {
  shm::Hold h(g->lock);
  Client** slot = client_slot(id);
  if (!slot || !*slot || !(*slot)->refs) return kIOReturnNotFound;
  Surface* s = find(id);
  if (!s) return kIOReturnNotFound;
  *generation = s->value_generation;
  bytes.clear();
  if (s->values_size) bytes.assign(s->values, s->values + s->values_size);
  return 0;
}

int32_t write_values(uint32_t id, uint32_t* generation, const std::vector<uint8_t>& bytes) {
  constexpr uint32_t kPerSurface = 1u << 20, kTotal = 32u << 20;
  if (bytes.empty() || bytes.size() > kPerSurface) return kIOReturnBadArgument;
  // Same order as the use-count trap. A concurrent unmap cannot release the
  // local page while the new revision is being published.
  std::lock_guard<std::mutex> local_guard(g_local_lock);
  if (const auto* entry = find_local(id)) {
    const Local& l = *entry;
    shm::Hold h(g->lock);
    Client** slot = client_slot(id);
    if (!slot || !*slot || !(*slot)->refs) return kIOReturnNotFound;
    Surface* s = find(id);
    if (!s) return kIOReturnNotFound;
    if (s->value_generation != *generation) return kValuesRetry;
    const auto size = static_cast<uint32_t>(bytes.size());
    const uint32_t other = g->value_bytes - s->values_size;
    if (size > kTotal - other) return kIOReturnNoMemory;
    auto* data = static_cast<uint8_t*>(shm::alloc(size));
    memcpy(data, bytes.data(), size);
    auto* old = s->values;
    s->values = data;
    s->values_size = size;
    g->value_bytes = other + size;
    *generation = s->value_generation = s->value_generation ? (s->value_generation | 1u) + 2u : 1u;
    word(l, 0x28)->store(size, std::memory_order_release);
    word(l, 0x20)->store(*generation, std::memory_order_release);
    shm::free(old);
    return 0;
  }
  return kIOReturnNotFound;
}

// How many refused creates this process has logged: allocation failures, and the compressed
// formats WebKit is expected to retry as linear, each with a limit of its own. A new process
// (fork, spawn, exec) starts again at 0.
static std::atomic<uint32_t> g_fails_logged{0};
static std::atomic<uint32_t> g_fallbacks_logged{0};

void reset() {
  new (&g_local_lock) std::mutex();
  // Tuxintosh: the old mappings and GPU connection still exist before VM reset.
  if (g) release_image(ipc::current_task(), proc::self_pid());
  g_local.clear();
  g_map_diagnostics = 0;
  g_fails_logged = 0;
  g_fallbacks_logged = 0;
}

void reset_after_fork(bool child) {
  // Tuxintosh: the child inherits the VM, not the parent's client claims.
  // In-place exec uses the old mappings to drain its own uses in reset().
  if (child) {
    for (const auto& l : g_local) vm::release(l.addr, l.len);
    g_local.clear();
  }
  // Held, perhaps, by a thread of the parent's that is not here.
  new (&g_local_lock) std::mutex();
  g_map_diagnostics = 0;
  g_fails_logged = 0;
  g_fallbacks_logged = 0;
}

// A surface that could not be made: a picture that stays blank (a wallpaper, a widget, a
// folder icon) often starts as one. Said without --log, with the program and what was asked:
// at most 32 failures and 4 expected fallbacks in a process, so the fallbacks never use up
// the failures' room.
void create_failed(const char* why, const Props& p, int32_t ret, bool fallback = false) {
  const uint32_t limit = fallback ? 4 : 32;
  uint32_t n = ++(fallback ? g_fallbacks_logged : g_fails_logged);
  if (n > limit) return;
  const char* base = strrchr(g_exe_path, '/');
  char fmt[5] = {static_cast<char>(p.pixel_format >> 24), static_cast<char>(p.pixel_format >> 16),
                 static_cast<char>(p.pixel_format >> 8), static_cast<char>(p.pixel_format), 0};
  for (char& c : fmt)
    if (c && (c < 0x20 || c > 0x7e)) c = '?';
  logf("ikernel: %s: IOSurface create refused (%s): %llux%llu fmt %#x '%s' planes %u bpr %llu bpe %u size %#llx: %#x%s",
       base ? base + 1 : g_exe_path, why, (unsigned long long)p.width, (unsigned long long)p.height,
       p.pixel_format, fmt, p.plane_count, (unsigned long long)p.bytes_per_row, p.bytes_per_element,
       (unsigned long long)p.alloc_size, static_cast<uint32_t>(ret),
       n == limit ? " (no more of these from this process)" : "");
  // Tuxintosh: the planes as the creator gave them. The reason of a refusal is often there.
  for (uint32_t i = 0; i < p.plane_count && i < 4; ++i) {
    const Plane& pl = p.planes[i];
    logf("ikernel:   plane %u: %llux%llu offset %#llx bpr %llu size %#llx bpe %u element %ux%u", i,
         (unsigned long long)pl.width, (unsigned long long)pl.height, (unsigned long long)pl.offset,
         (unsigned long long)pl.bytes_per_row, (unsigned long long)pl.size, pl.bytes_per_element,
         pl.element_width, pl.element_height);
  }
}

int32_t create(const Props& props, uint32_t& created, std::vector<uint8_t>* result) {
  created = 0;
  // Apple's lossless formats, whose name starts with '&' (the compressed ones): a caller that
  // cannot get one retries with a linear surface, and an allocation that succeeded would leave
  // its tiles blank, since nothing here compresses or decompresses them. Any of them answers
  // Unsupported, not only the two WebKit asks for today ('&w3r', '&b38'): '&RhA', a 16-bit
  // float RGBA surface that SBRendererService asks for, is the same family.
  if ((props.pixel_format >> 24) == '&') {
    create_failed("compressed format, retried linear", props, kIOReturnUnsupported, true);
    return kIOReturnUnsupported;
  }
  Props p = props;
  if (!layout(p)) {
    create_failed("no layout", p, kIOReturnBadArgument);
    return kIOReturnBadArgument;
  }
  uint32_t id = 0;
  // In the surface RAM where the GPU's host has one with room; a file of its own otherwise.
  uint64_t ram_size = 0, ram_at = 0;
  const uint64_t ram_len = kStatePage + p.alloc_size;
  bool in_ram = gpu::surface_ram(nullptr, &ram_size);  // Tuxintosh: size only
  if (in_ram) {
    retry_clear();
    // At most two short probes per allocation, outside the table lock.
    retry_retirement();
    retry_retirement();
  }
  {
    shm::Hold h(g->lock);
    in_ram = in_ram && ram_room(ram_len, ram_size, &ram_at);
    for (auto& s : g->s)
      if (!s.used) {
        id = g->next_id++;
        g->by_id[id % kMaxSurfaces] = static_cast<uint16_t>(&s - g->s);
        s = {true, id, 0, p, in_ram, false, false, false, ram_at, ram_len, 0, 0, 0, nullptr, 0, 0};
        if (!reserve_client(s)) {
          s.used = false;
          return kIOReturnNoMemory;
        }
        break;
      }
  }
  if (!id) {
    create_failed("surface table full", p, kIOReturnNoMemory);
    return kIOReturnNoMemory;
  }
  Local l;
  if (!attach(id, p.alloc_size, true, &l, in_ram, ram_at)) {
    release_client(id, false);
    create_failed("cannot map its memory", p, kIOReturnNoMemory);
    return kIOReturnNoMemory;
  }
  uint64_t rid = 0x100001000ull + id;
  memcpy(reinterpret_cast<void*>(l.addr + kStRegistryId), &rid, 8);
  *reinterpret_cast<uint8_t*>(l.addr + kStDisplayable) = 1;
  word(l, kStSeed)->store(1);
  created = id;
  if (result) reply(p, id, l, *result);
  ILOG(kMissing, "IOSurface create id %u %llux%llu fmt %#x planes %u size %#llx at %#llx", id,
       (unsigned long long)p.width, (unsigned long long)p.height, p.pixel_format, p.plane_count,
       (unsigned long long)p.alloc_size, (unsigned long long)l.addr);
  return 0;
}

int32_t method(uint32_t selector, const std::vector<uint64_t>& in, const std::string& struct_in,
               const Props* props, std::vector<uint64_t>& out, std::vector<uint8_t>& struct_out) {
  switch (selector) {
    case 0: {  // create(parent id; serialized properties) -> lock result
      if (!props) return kIOReturnBadArgument;
      uint32_t id;
      return create(*props, id, &struct_out);
    }
    case 4:  // lookup(id) -> lock result
      if (in.empty()) return kIOReturnBadArgument;
      return lookup(static_cast<uint32_t>(in[0]), struct_out);
    case 13: {  // limits: offset/row alignment masks, max bytes per row, width, height; version 1 at 0x22
      struct_out.assign(40, 0);
      // The alignment masks of plane offsets and row strides, as layout() works them out: 64 bytes,
      // or the GPU host's linear images' alignment where it is more (gpu::surface_row_alignment),
      // as reims-vgpu's guest kext updates IOSurfaceRoot's limits with it.
      const uint32_t mask = gpu::surface_row_alignment() - 1;
      uint32_t align_masks[2] = {mask, mask};
      memcpy(struct_out.data(), align_masks, sizeof align_masks);
      uint64_t v[3] = {16384ull * 16, 16384, 16384};
      memcpy(struct_out.data() + 8, v, sizeof v);
      uint16_t one = 1;
      memcpy(struct_out.data() + 0x22, &one, 2);
      return 0;
    }
    case 33:  // Tuxintosh: set an indexed timestamp (id, index, value)
    case 45: {  // Tuxintosh: masked detach mode update (id, mask, value, time)
      if (in.size() != (selector == 33 ? 3u : 4u) || in[0] > UINT32_MAX ||
          (selector == 33 && in[1] >= 5)) return kIOReturnBadArgument;
      // Keep the mapping alive while writing the same shared block the
      // framework may also access directly in another process.
      std::lock_guard<std::mutex> hold(g_local_lock);
      if (const auto* entry = find_local(static_cast<uint32_t>(in[0]))) {
        const Local& l = *entry;
        auto* state = reinterpret_cast<uint64_t*>(l.addr + kState2);
        if (selector == 33) {
          __atomic_store_n(state + in[1], in[2], __ATOMIC_RELEASE);
        } else {
          uint64_t old = __atomic_load_n(state + 5, __ATOMIC_RELAXED);
          while (!__atomic_compare_exchange_n(state + 5, &old, (old & ~in[1]) | (in[2] & in[1]),
                                              true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
          if (in[3]) __atomic_store_n(state + 2, in[3], __ATOMIC_RELEASE);
        }
        return 0;
      }
      return kIOReturnNotFound;
    }
    case 34: {  // lookup from a mach port(name) -> lock result
      if (in.empty()) return kIOReturnBadArgument;
      uint64_t id = 0;
      if (ipc::kobject_of(static_cast<uint32_t>(in[0]), &id) != mig::Kobj::kIoSurface) {
        if (g_map_diagnostics.fetch_add(1) < 8)
          logf("ikernel: IOSurface port lookup failed: no surface right");
        return kIOReturnBadArgument;
      }
      const int32_t rc = lookup(static_cast<uint32_t>(id), struct_out);
      if (rc && g_map_diagnostics.fetch_add(1) < 8)
        logf("ikernel: IOSurface port lookup failed: %s", rc == kIOReturnNotFound ? "surface gone" : "attach");
      return rc;
    }
    case 35: {  // create a mach port(id, options) -> name
      // Tuxintosh: a port keeps its own use, separate from local use counts.
      // Reserve the backing first and publish the right only after the debit
      // on its eventual final release has a matching increment.
      if (in.empty() || in[0] > UINT32_MAX || out.empty()) return kIOReturnBadArgument;
      const auto id = static_cast<uint32_t>(in[0]);
      {
        shm::Hold h(g->lock);
        Surface* s = find(id);
        if (!s) return kIOReturnNotFound;
        if (s->refs == INT32_MAX) return kIOReturnNoMemory;
        ++s->refs;
      }
      if (!change_shared_use(id, true)) {
        drop_global(id);
        return kIOReturnNoMemory;
      }
      out[0] = ipc::kobject_port(mig::Kobj::kIoSurface, id);
      if (!out[0] || out[0] == UINT32_MAX) {
        port_gone(id);
        return kIOReturnNoMemory;
      }
      return 0;
    }
    // Other properties and bookkeeping: bulk attachments, purgeable
    // state, ownership, timestamps, accelerator binding, notifications.
    case 5: case 12: case 17: case 18: case 19: case 20: case 21: case 22: case 24:
    case 27: case 31: case 43: case 44: case 50: case 52: case 54:
      return 0;
    default:
      return kIOReturnUnsupported;
  }
}

uint64_t trap(uint32_t index, const uint64_t* p) {
  uint32_t id = static_cast<uint32_t>(p[0]);
  switch (index) {
    case 0: case 1: {  // increment / decrement the global use count (id, category)
      // Tuxintosh: an unmapping cannot race the use-count update.
      std::lock_guard<std::mutex> hold(g_local_lock);
      if (const auto* entry = find_local(id)) {
        const Local& l = *entry;
        retry_debits(l);
        // Tuxintosh: one global use per using process. An unbalanced
        // decrement must not borrow another client's or a live port's use.
        shm::Hold h(g->lock);
        Client** slot = client_slot(id);
        if (!slot || !*slot) return static_cast<uint32_t>(kIOReturnNotFound);
        unsigned& uses = (*slot)->uses;
        if (!index) {
          if (uses == UINT32_MAX) return static_cast<uint32_t>(kIOReturnBadArgument);
          if (!uses++) adjust_uses(l.addr, true);
        } else if (uses && !--uses) {
          adjust_uses(l.addr, false);
        }
        return 0;
      }
      return static_cast<uint32_t>(kIOReturnNotFound);
    }
    case 2: case 3: {  // lock / unlock (id, options, seed*): writers change the seed
      const bool read_only = p[1] & 1;
      std::unique_lock guard(g_local_lock);
      const Local* l = find_local(id);
      if (!l) return static_cast<uint32_t>(kIOReturnNotFound);
      if (index == 2 && word(*l, kStOnGpu)->load(std::memory_order_relaxed)) {
        // Other clients must be able to map and release while the GPU waits.
        // The mapping (or its vector entry) can disappear in the meantime.
        guard.unlock();
        if (auto r = gpu::surface_lock(id, read_only)) return static_cast<uint32_t>(r);
        guard.lock();
        l = find_local(id);
        if (!l) return static_cast<uint32_t>(kIOReturnNotFound);
      }
      auto* counter = word(*l, kStSeed);
      uint32_t seed = (index == 3 && !read_only) ? counter->fetch_add(1) + 1 : counter->load();
      guard.unlock();
      if (p[2]) memcpy(reinterpret_cast<void*>(p[2]), &seed, 4);
      return 0;
    }
    case 4: {
      // The client's end (id), which IOSurfaceClientRelease calls at its last reference,
      // before trap 5: it lets go of no reference. Counted as one, a lookup that another
      // thread made meanwhile lost its mapping at the trap 5 that followed.
      Local l;
      return local(id, &l) ? 0 : static_cast<uint32_t>(kIOReturnNotFound);
    }
    case 5: {
      // Lets go of one reference (id): the one a create or a lookup gave. The framework
      // keeps one client a surface in a process, and calls this for each lookup that found
      // the client it already had, and once more as that client ends.
      Local l;
      if (!local(id, &l)) return static_cast<uint32_t>(kIOReturnNotFound);
      return release_client(id, true) ? 0 : static_cast<uint32_t>(kIOReturnNotFound);
    }
    case 8: case 9:  // remove bridged values / bulk attachments
      return 0;
    default:
      ILOG(kMissing, "IOSurface trap %u", index);
      return static_cast<uint32_t>(kIOReturnUnsupported);
  }
}

bool hold(uint32_t id, Props* layout_out, void** base) {
  Props p;
  bool in_ram;
  uint64_t ram_at;
  {
    shm::Hold h(g->lock);
    Surface* s = find(id);
    if (!s) return false;
    p = s->p;
    if (!reserve_client(*s)) return false;
    in_ram = s->in_ram, ram_at = s->ram_at;
  }
  Local l;
  if (!attach(id, p.alloc_size, false, &l, in_ram, ram_at)) { release_client(id, false); return false; }
  *layout_out = p;
  *base = reinterpret_cast<void*>(l.addr + kStatePage);
  return true;
}

void unhold(uint32_t id) {
  release_client(id, true);
}

bool hold_for_gpu(uint32_t id, uint64_t base, uint64_t length, uint64_t* at, uint64_t* pages_length) {
  std::lock_guard guard(g_local_lock);
  Local* l = find_local(id);
  if (!l || !l->in_ram || base != l->addr + kStatePage || length > l->len - kStatePage) return false;
  shm::Hold h(g->lock);
  Surface* s = find(id);
  if (!s || !s->in_ram || !reserve_client(*s)) return false;
  ++l->refs;
  s->on_gpu = true;
  word(*l, kStOnGpu)->store(1);
  *at = l->ram_at + kStatePage;
  *pages_length = l->len - kStatePage;
  return true;
}

void finish_gpu_request(uint32_t id) {
  // If this was the final reference, the caller may need the reply before
  // it can release the new block. Use the existing deferred retirement poll.
  release_client(id, true, /*defer_gpu=*/true);
}

// Tuxintosh: keep displaying the previous image on a failed GPU readback.
bool cpu_reads(uint32_t id, unsigned head) {
  {
    std::lock_guard guard(g_local_lock);
    const Local* l = find_local(id);
    if (!l) return false;
    if (!word(*l, kStOnGpu)->load(std::memory_order_relaxed)) return true;
  }
  return gpu::scanout_read(id, head);
}

}  // namespace idroid::iosurface
