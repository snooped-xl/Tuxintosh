// SPDX-License-Identifier: GPL-3.0-or-later
// Included in iokit.cpp's private namespace. The writer owns tail. Only the
// IODataQueue reader may move head, even if it stops consuming events.
struct HidRing {
  uint32_t* q;
  enum class Result { full, posted, wake };
  uint32_t head() const { return __atomic_load_n(q + 1, __ATOMIC_ACQUIRE); }
  uint32_t tail() const { return __atomic_load_n(q + 2, __ATOMIC_RELAXED); }
  uint32_t used() const {
    const uint32_t h = head(), t = tail();
    return t >= h ? t - h : kHidQueueSize - h + t;
  }
  Result push(const void* data, uint32_t size) const {
    uint32_t h = head();
    const uint32_t t = tail();
    if (h > kHidQueueSize || t > kHidQueueSize || size > kHidQueueSize - 4) return Result::full;
    const uint32_t entry = size + 4;
    auto* entries = reinterpret_cast<uint8_t*>(q + 3);
    uint32_t offset = t;
    if (t < h) {
      if (entry >= h - t) return Result::full;
    } else if (entry > kHidQueueSize - t) {
      if (entry >= h) return Result::full;
      // Match IODataQueue's wrap marker even when only a header fits.
      if (kHidQueueSize - t >= 4) {
        const uint32_t zero = 0;
        memcpy(entries + t, &zero, 4);
      }
      offset = 0;
    }
    memcpy(entries + offset, &size, 4);
    memcpy(entries + offset + 4, data, size);
    __atomic_store_n(q + 2, offset + entry, __ATOMIC_RELEASE);
    if (h != t) {
      // Pair with the reader's empty-queue fence as in XNU IOSharedDataQueue.
      // A release store and an acquire load alone still allow both sides to
      // miss each other's update (including on x86 with a store buffer).
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
      h = head();
    }
    return h == t ? Result::wake : Result::posted;
  }
};

// Scratch space is allocated only when a stalled pointer needs it. Never
// rewrite an event already published to a concurrent reader.
struct HidPending {
  struct Event {
    uint32_t size;
    uint8_t data[256]; // pointer including up to three child button reports
    bool motion() const { return size == sizeof(HidEventHeader) + sizeof(HidPointerEventData); }
    bool combine(const void* src, uint32_t n) {
      if (!motion() || size != n) return false;
      HidPointerEventData old, next;
      memcpy(&old, data + sizeof(HidEventHeader), sizeof old);
      memcpy(&next, static_cast<const uint8_t*>(src) + sizeof(HidEventHeader), sizeof next);
      if (old.type != 17 || next.type != 17 || old.button_mask != next.button_mask ||
          old.options != next.options) return false;
      if (!(next.options & kHidOptAbsolute)) {
        next.x += old.x;
        next.y += old.y;
      }
      memcpy(data, src, sizeof(HidEventHeader));
      memcpy(data + sizeof(HidEventHeader), &next, sizeof next);
      return true;
    }
  };
  std::deque<Event> events;
  static constexpr size_t limit = 128;
  void append(const void* src, uint32_t n) {
    if (n > sizeof(Event::data)) return;
    if (!events.empty() && events.back().combine(src, n)) return;
    if (events.size() == limit) {
      // Prefer dropping an intermediate position to losing a button-up.
      auto it = events.begin();
      while (it != events.end() && !it->motion()) ++it;
      if (it == events.end()) {
        // All slots are edges or wheels. A wheel must never evict a release.
        for (it = events.begin(); it != events.end(); ++it)
          if (it->size < sizeof(HidEventHeader) + sizeof(HidPointerEventData)) break;
        if (it == events.end()) {
          if (n <= sizeof(HidEventHeader) + sizeof(HidPointerEventData)) return;
          it = events.begin();
        }
      }
      events.erase(it);
    }
    auto& e = events.emplace_back();
    e.size = n;
    memcpy(e.data, src, n);
  }
};
