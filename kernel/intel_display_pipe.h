// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Tuxintosh: the type 4 IOAccelDisplayPipe client of Intel WindowServer.
// Included in iokit.cpp's private namespace next to the IOSurface scanout.
// The selector numbers, transaction offsets and notification words follow
// Reims' RgfxDisplayPipeUserClient.cpp and RgfxPipe{Notifications,Transactions}.hpp.
// The notification envelope follows the public ABI in OSMessageNotification.h
// and the 64-bit layout used by IOUserClient::sendAsyncResult64.
namespace intel_pipe {

constexpr int32_t kNotAttached = static_cast<int32_t>(0xe00002d9);
constexpr int32_t kNotReady = static_cast<int32_t>(0xe00002d8);
constexpr int32_t kTimeout = static_cast<int32_t>(0xe00002d6);
constexpr int32_t kBusy = static_cast<int32_t>(0xe00002d5);

struct Registration {
  uint32_t port = 0;
  uint64_t refs[8] = {};
  uint64_t callback = 0, refcon = 0;
};

struct Transaction {
  uint32_t id = 0, surface = 0;
  uint64_t cookie = 0;
};

// The two outstanding transactions include the one waiting for GPU writes.
struct Pipe {
  bool active = false;
  unsigned head = 0;
  uint64_t key = 0, generation = 0;
  uint32_t issued = 0, begun = 0, completed = 0, completion_words = 0;
  Registration events;
  Registration vbl[4];
  unsigned waiting = 0;
  Transaction pending[2];
  unsigned count = 0;
  uint64_t read_at = 0, publish_at = 0;
  bool dispatched = false, presenting = false;
  bool needs_tick() const { return count && !dispatched && !presenting; }
  unsigned logged = 0;
};

std::mutex mutex;
std::condition_variable work, progress;
std::condition_variable frames_ready[2];
bool reader_started[2]{};
Pipe pipes[16];
uint64_t generation = 0;
bool running = false;

Pipe* find(uint64_t key) {
  for (auto& p : pipes)
    if (p.active && p.key == key) return &p;
  return nullptr;
}

void after_fork() {
  // The parent owns all queued references and its host threads.
  new (&mutex) std::mutex();
  new (&work) std::condition_variable();
  new (&progress) std::condition_variable();
  for (auto& wake : frames_ready) new (&wake) std::condition_variable();
  reader_started[0] = reader_started[1] = false;
  // Tuxintosh: most processes never open a display pipe. Leave their
  // demand-zero pages untouched. Compare the entire record since a child
  // can inherit a partially closed or not-yet-active pipe.
  static constexpr Pipe empty{};
  for (auto& p : pipes)
    if (memcmp(&p, &empty, sizeof p) != 0) p = {};
  running = false;
}

void close(uint64_t key) {
  std::unique_lock<std::mutex> guard(mutex);
  Pipe* p = find(key);
  if (!p) return;
  const Pipe old = *p;
  *p = {};
  progress.notify_all();
  guard.unlock();
  // The worker releases its own temporary hold after the GPU read finishes.
  for (unsigned i = old.presenting ? 1 : 0; i < old.count; ++i)
    if (old.pending[i].surface) iosurface::unhold(old.pending[i].surface);
}

uint32_t word(const std::string& bytes, size_t offset) {
  uint32_t v;
  memcpy(&v, bytes.data() + offset, sizeof v);
  return v;
}
uint64_t wide(const std::string& bytes, size_t offset) {
  uint64_t v;
  memcpy(&v, bytes.data() + offset, sizeof v);
  return v;
}

// The 64-bit notification starts after a 24-byte Mach header. The argument
// array immediately follows the 4-byte IOReturn. Only the enclosing message
// has tail padding. Reference 0 belongs to the kernel and reaches the client as 0.
void notify(const Registration& r, const uint64_t* words, uint32_t count) {
  if (!r.port || count > 11) return;
  const uint32_t disposition = ipc::port_is_receive(r.port) ? 20u : 19u;  // MAKE_SEND or COPY_SEND
  const uint32_t bytes = 104 + count * 8;
  uint32_t message[26 + 2 * 11] = {disposition, bytes, r.port, 0, 0, 53, 4 + count * 8, 150};
  memcpy(message + 10, r.refs + 1, sizeof r.refs - sizeof r.refs[0]);
  memcpy(message + 25, words, count * 8);
  const auto result = ipc::kernel_send(r.port, disposition, reinterpret_cast<const uint8_t*>(message), bytes);
  if (result && !said_before(0x7069706500000000ull | r.port))
    ILOG(kMissing, "Intel pipe: cannot deliver %u words to %#x (%#llx)", count, r.port,
         static_cast<unsigned long long>(result));
}

void complete(Pipe& p, const Transaction& t, uint64_t time) {
  p.completed = t.id;
  // A zero cookie is a synchronous handover to the CPU. WindowServer waits
  // with selector 9 and has no callback context for that transaction.
  if (t.cookie && p.events.port) {
    uint64_t args[11] = {};
    args[0] = t.cookie;
    args[1] = static_cast<uint64_t>(t.id) << 32;
    args[3] = time;
    args[8] = 1;
    notify(p.events, args, p.completion_words);
  }
  progress.notify_all();
}

bool pending() {
  for (const auto& p : pipes)
    if (p.waiting || p.needs_tick()) return true;
  return false;
}

// Sleep while there is no work. Schedule against the guest's absolute time,
// in nanoseconds on x86-64, so one-shot VBL requests share the same phase.
void* refresh(void*) {
  std::unique_lock<std::mutex> guard(mutex);
  hostlink::PanelVBlank vbl;
  hostlink::PanelReadbackSlot slots[2];
  const bool prepare = hostlink::g_prepare_scanout && !hostlink::g_unpaced;
  const bool bounded = prepare || (hostlink::g_early_readback && !hostlink::g_unpaced);
  const auto can_present_early = [&] {
    if (!bounded && !hostlink::g_unpaced) return false;
    const uint64_t now = commpage::absolute_time();
    for (const auto& p : pipes)
      if (p.needs_tick() && (!bounded || slots[p.head].available(now, hostlink::panelRefreshHz())))
        return true;
    return false;
  };
  for (;;) {
    if (vbl.due && !pending()) vbl = {};  // Last requesting pipe closed during readback.
    work.wait(guard, pending);
    const uint64_t now = commpage::absolute_time();
    bool requested = false;
    for (const auto& p : pipes) requested = requested || p.waiting;
    vbl.schedule(now, hostlink::panelRefreshHz(), hostlink::g_unpaced, requested);
    bool early = false;
    if (vbl.due > now) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(vbl.due - now);
      early = work.wait_until(guard, deadline, can_present_early);
    }
    // Reserve the interval ending at this VBL even if the worker woke
    // slightly late. A late wake should not consume the next interval.
    const uint64_t target = bounded ? vbl.due : 0;
    if (vbl.due && (!early || commpage::absolute_time() >= vbl.due)) {
      for (auto& p : pipes) {
        for (unsigned i = 0; i < p.waiting; ++i) {
          const Registration& r = p.vbl[i];
          const uint64_t args[] = {r.callback, r.refcon, static_cast<uint32_t>(vbl.due), vbl.due >> 32,
                                   static_cast<uint32_t>(vbl.next), vbl.next >> 32};
          notify(r, args, 6);
        }
        p.waiting = 0;
      }
      vbl = {};
    }
    // Keep the common clock independent of GPU progress on either display.
    // Dispatch only existing transactions. A close before pickup releases
    // the pending reference just as it would before the refresh deadline.
    const uint64_t dispatch = target ? target - 1 : 0;
    // A head's dispatch covers every pipe ready at this instant. Reserving
    // it for the first pipe alone could starve a second registration.
    const int hz = hostlink::panelRefreshHz();
    const bool ready[2] = { !bounded || slots[0].available(dispatch, hz),
                            !bounded || slots[1].available(dispatch, hz) };
    uint64_t read_at[2]{};
    if (prepare) {
      read_at[0] = read_at[1] = hostlink::PanelVBlank::prepareAt(target, hz);
    } else if (bounded) {
      const uint64_t start = commpage::absolute_time();
      for (unsigned head = 0; head < 2; ++head)
        read_at[head] = slots[head].earlyReadAt(start, target, hz);
    }
    for (auto& p : pipes) {
      if (!p.needs_tick()) continue;
      if (!ready[p.head]) continue;
      if (bounded) slots[p.head].take(dispatch, hz);
      p.read_at = read_at[p.head];
      p.publish_at = prepare ? target : 0;
      p.dispatched = true;
      frames_ready[p.head].notify_one();
    }
  }
}

void* read_frames(void* arg) {
  const unsigned head = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg));
  std::unique_lock<std::mutex> guard(mutex);
  for (;;) {
    frames_ready[head].wait(guard, [head] {
      for (const auto& p : pipes) if (p.head == head && p.dispatched) return true;
      return false;
    });
    for (auto& p : pipes) {
      if (p.head != head || !p.dispatched) continue;
      p.dispatched = false;
      const Transaction t = p.pending[0];
      const uint64_t live = p.generation;
      const uint64_t due = p.publish_at;
      p.presenting = true;
      const auto closed = [&] { return !p.active || p.generation != live; };
      // A prepared image still occupies its original transaction slot.
      // Neither wait holds the pipe mutex or blocks the other display.
      auto wait_until = [&](uint64_t deadline) {
        const auto now = commpage::absolute_time();
        if (deadline > now)
          progress.wait_for(guard, std::chrono::nanoseconds(deadline - now), closed);
      };
      if (p.read_at) wait_until(p.read_at);
      const bool valid = !closed();
      guard.unlock();
      // This can wait for the command queue. Do not hold the pipe mutex over
      // a GPU wait. The panel takes a separate reference when it reads a frame.
      const uint64_t start_ns = frames_now_ns();
      // Tuxintosh: retire a missed transaction as for a missing surface,
      // without switching the front buffer to unconfirmed pixels.
      const bool ready = valid && t.surface && (
#ifdef __x86_64__
          (!head && g_exports.prepare(t.surface, t_export)) ||
#endif
          iosurface::cpu_reads(t.surface, head));
      const uint64_t read_end = frames_now_ns();
      guard.lock();
      // Prepared scanout still publishes and completes at VBL. A close
      // during either wait invalidates this generation.
      if (due) wait_until(due);
      uint32_t old_front = 0;
      if (p.active && p.generation == live && ready) {
        present(t.id, t.surface, false, nullptr, 0, &old_front, p.head);
        if (log_on(Log::kFrames)) {
          static uint64_t since = frames_now_ns(), frames = 0, cpu_ns = 0;
          ++frames;
          // The two heads finish their GPU waits concurrently. Use the
          // locked publication clock for the shared reporting interval.
          const uint64_t end = frames_now_ns();
          if (read_end > start_ns) cpu_ns += read_end - start_ns;
          if (end - since >= 1000000000ull) {
            logf("Intel pipe: %llu frames in %llu us, %llu us average readback (last surface %u)",
                 (unsigned long long)frames, (unsigned long long)((end - since) / 1000),
                 (unsigned long long)(cpu_ns / frames / 1000), t.surface);
            since = end; frames = 0; cpu_ns = 0;
          }
        }
      }
      guard.unlock();
#ifdef __x86_64__
      // Closed pipe, invalidated generation or a failed front-buffer hold.
      g_exports.discard(t_export);
#endif
      if (old_front) iosurface::unhold(old_front);
      if (t.surface) iosurface::unhold(t.surface);
      guard.lock();
      if (!p.active || p.generation != live) continue;
      p.presenting = false;
      const uint64_t shown = commpage::absolute_time();
      complete(p, t, shown);
      if (--p.count) {
        p.pending[0] = p.pending[1];
        if (!p.pending[0].surface) {
          complete(p, p.pending[0], shown);
          p.count = 0;
        } else work.notify_one();
      }
    }
  }
}

bool start_reader(unsigned head) {
  if (reader_started[head]) return true;
  pthread_t thread;
  if (create_host_thread(&thread, nullptr, read_frames,
                         reinterpret_cast<void*>(static_cast<uintptr_t>(head))) != 0) return false;
  pthread_detach(thread);
  reader_started[head] = true;
  return true;
}

bool start() {
  if (running) return true;
  pthread_t thread;
  if (create_host_thread(&thread, nullptr, refresh, nullptr) != 0) return false;
  pthread_detach(thread);
  running = true;
  return true;
}

int32_t method(uint64_t key, uint32_t selector, const std::vector<uint64_t>& in,
               const std::string& bytes, std::vector<uint64_t>& out, std::vector<uint8_t>& data,
               uint64_t ool_addr, uint64_t ool_size, uint64_t& written, uint32_t wake,
               const std::vector<uint64_t>& refs) {
  if (selector == 2) {
    constexpr char caps[] = "<dict><key>DisplayPipeSupported</key><true/>"
                            "<key>TransactionsSupported</key><true/></dict>";
    if (ool_addr && ool_size) {
      if (sizeof caps > ool_size) return kIOReturnNoSpace;
      if (!vm::range_in_guest(ool_addr, sizeof caps)) return kIOReturnBadArgument;
      memcpy(reinterpret_cast<void*>(ool_addr), caps, sizeof caps);
      written = sizeof caps;
      data.clear();
    } else {
      if (sizeof caps > data.size()) return kIOReturnNoSpace;
      data.assign(caps, caps + sizeof caps);
    }
    return 0;
  }
  if (selector == 1 || selector == 5 || selector == 6 || selector > 9) return kIOReturnUnsupported;
  std::unique_lock<std::mutex> guard(mutex);
  Pipe* p = find(key);
  if (selector == 0) {
    if (in.size() != 1 || out.size() != 1) return kIOReturnBadArgument;
    const uint32_t index = static_cast<uint32_t>(in[0]);
    const unsigned head = index == UINT32_MAX ? 0u : index;
    if (head >= intel_display::count()) return kIOReturnBadArgument;
    if (p && p->head != head && (p->count || p->waiting || p->begun)) return kBusy;
    if (!p) {
      for (auto& slot : pipes)
        if (!slot.active) { p = &slot; break; }
      if (!p) return kIOReturnNoResources;
      p->key = key;
      p->generation = ++generation;
      p->active = true;
    }
    p->head = head;
    out[0] = 1;  // Accelerator ID published for the Intel framebuffer.
    ILOG(kMissing, "Intel pipe: associated display %u, accelerator 1", head);
    return 0;
  }
  if (!p) return kNotAttached;
  const uint64_t live = p->generation;
  auto closed = [&] { return !p->active || p->generation != live; };
  switch (selector) {
    case 3: {
      if (bytes.size() != 24 || !wake || refs.size() < 3 || refs.size() > 8) return kIOReturnBadArgument;
      const uint32_t kind = word(bytes, 16);
      if (kind > 1) return kIOReturnBadArgument;
      Registration r{};
      r.port = wake;
      memcpy(r.refs, refs.data(), refs.size() * sizeof(uint64_t));
      r.callback = wide(bytes, 0);
      r.refcon = wide(bytes, 8);
      if (kind == 1) {
        if (p->events.port) return kBusy;
        p->events = r;
      } else {
        if (p->waiting == 4 || !start()) return kIOReturnNoResources;
        p->vbl[p->waiting++] = r;
        work.notify_one();
      }
      return 0;
    }
    case 4:
      if (out.size() != 1) return kIOReturnBadArgument;
      if (++p->issued == 0) { p->issued = 1; p->completed = 0; }
      out[0] = p->begun = p->issued;
      return 0;
    case 7:
      return bytes.empty() ? 0 : kIOReturnUnsupported;
    case 8: {
      if (bytes.size() != 0x118 && bytes.size() != 0x108) return kIOReturnBadArgument;
      Transaction t{word(bytes, 0x10), 0, wide(bytes, 0x100)};
      if (!p->completion_words) p->completion_words = bytes.size() == 0x108 ? 8 : 11;
      if (word(bytes, 0x18) == 1) t.surface = word(bytes, 0x20);
      if (!progress.wait_for(guard, std::chrono::seconds(5), [&] { return closed() || p->count < 2; }))
        return kTimeout;
      if (closed()) return kNotAttached;
      if (p->begun == t.id) p->begun = 0;
      if (p->logged++ < 8)
        ILOG(kMissing, "Intel pipe: transaction %u, plane %u, surface %u, cookie %s, %u words",
             t.id, word(bytes, 0x18), t.surface, t.cookie ? "yes" : "no", p->completion_words);
      if (t.surface) {
        iosurface::Props layout{};
        void* base = nullptr;
        if (!iosurface::hold(t.surface, &layout, &base)) {
          ILOG(kMissing, "Intel pipe: surface %u unavailable", t.surface);
          t.surface = 0;
        }
      }
      if (!t.surface && !p->count) {
        complete(*p, t, commpage::absolute_time());
        return 0;
      }
      if (!start() || !start_reader(p->head)) {
        if (t.surface) iosurface::unhold(t.surface);
        return kIOReturnNoResources;
      }
      p->pending[p->count++] = t;
      work.notify_one();
      return 0;
    }
    case 9: {
      if (bytes.size() != 12) return kIOReturnBadArgument;
      const uint32_t id = word(bytes, 0);
      if (!id || id > p->issued) return kIOReturnBadArgument;
      if (id == p->begun) return kNotReady;
      if (!progress.wait_for(guard, std::chrono::milliseconds(word(bytes, 8)),
                             [&] { return closed() || p->completed >= id; })) return kTimeout;
      return closed() ? kNotAttached : 0;
    }
    default:
      return kIOReturnUnsupported;
  }
}

}  // namespace intel_pipe
