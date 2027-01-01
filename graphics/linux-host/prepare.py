# SPDX-License-Identifier: GPL-3.0-or-later
"""Specialize the pinned iDroid GPU server for Tuxintosh, without editing either source tree."""
from hashlib import sha256
from pathlib import Path
from sys import argv

source, target = map(Path, argv[1:])
data = source.read_bytes()
if sha256(data).hexdigest() != "9800d496340093822a4d71bd02034d74ff4e932f696181e511ad9874b205e687":
    raise SystemExit("Expected gpu-host.cpp at iDroid 0318f3a. Review the Linux patch for this revision.")
lines = data.decode().splitlines(keepends=True)
# Original line spans, applied bottom up. Keep the memory, IRQ, queue,
# shared-event and surface code shared with the exact Rust and kext revision.
changes = {
    # Tuxintosh: reapers poll without tying a host thread up. Existing
    # one-argument calls keep waiting for the normal retirement response.
    (764, 764): """          rp.result = surface_gone(fd, static_cast<uint32_t>(rq.in[0]),
                                   rq.scalars_in == 2 && rq.in[1] == 1);""",
    (3422, 3423): """  int32_t surface_gone(int fd, uint32_t surface, bool poll_only) {
    std::unique_lock<std::mutex> hold(surface_lock_);
    if (poll_only) return surfaces_.count(surface) ? kIOReturnTimeout : kIOReturnSuccess;""",
    (5, 5): "//   gpu-host [-v] [--surface-ram MiB] SOCKET",
    (23, 25): "// Tuxintosh owns scanout. No native window or Android performance hints.",
    (34, 35): """// Private and discrete Managed storage use Vulkan GPU addresses where supported.
// Unsupported: pages blocks, the Shared pool, scanouts,""",
    (97, 97): '#include "RgfxUserClientABI.hpp"\n#include "RgfxPoolBlocks.hpp"\n#include "region-blocks.h"',
    (103, 106): '#include "RgfxRegionMapping.hpp"',
    (202, 203): "// Tuxintosh x86_64 uses 4 KiB pages, including the IOSurface state page.\nconstexpr uint64_t kPage = kRgfxProcessPage;",
    (235, 235): "", (240, 240): """bool g_private_blocks = true;  // --no-private-blocks

// A Managed buffer over a bare region range still gets a synthetic address.
// Where the host reports a discrete GPU (MANAGED_AT_OFFSET), use the bundle's
// Managed-over-Shared slabs so its device copy uses allocPrivateAddress too.
// Neither route needs any mapping other than the existing per-context region.
constexpr uint64_t address_features(uint64_t offered, bool enable) {
  if (!enable || !(offered & RGFX_FEATURE_PRIVATE_BLOCKS)) return 0;
  if (!(offered & RGFX_FEATURE_MANAGED_AT_OFFSET)) return RGFX_FEATURE_PRIVATE_BLOCKS;
  return RGFX_FEATURE_PRIVATE_BLOCKS |
         (offered & RGFX_FEATURE_MANAGED_BUFFER_SLABS ? RGFX_FEATURE_MANAGED_BUFFER_SLABS
                                                     : RGFX_FEATURE_MANAGED_AT_OFFSET);
}""",
    (396, 416): "class Host {\n public:\n  bool start(uint64_t surface_ram_bytes) {",
    (422, 436): """      // Seal surface RAM against shrink/grow so Linux /dev/udmabuf can import
      // IOSurfaces zero-copy in place on AMD RADV (eliminating staged downloads).
      ram_fd_ = static_cast<int>(syscall(SYS_memfd_create, "idroid-surfaces",
                                         MFD_CLOEXEC | MFD_ALLOW_SEALING));
      void* at = MAP_FAILED;
      if (ram_fd_ >= 0 && ftruncate(ram_fd_, static_cast<off_t>(surface_ram_bytes)) == 0) {
        (void)fcntl(ram_fd_, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW);
        at = mmap(nullptr, surface_ram_bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, ram_fd_, 0);
      }
      if (at == MAP_FAILED) {
        say("no surface RAM of %llu MiB (%s): surfaces are copied", (unsigned long long)(surface_ram_bytes >> 20),
            strerror(errno));
        if (ram_fd_ >= 0) close(ram_fd_);
        ram_fd_ = -1;
      } else {
#ifdef MADV_HUGEPAGE
        madvise(at, surface_ram_bytes, MADV_HUGEPAGE);
#endif
        ram_size_ = surface_ram_bytes;
        ram_range.physical_address = kSurfaceRamBase;
        ram_range.physical_length = surface_ram_bytes;
        ram_range.host_address = at;
      }""",
    (445, 454): "    config.guest_arch = RVG_GUEST_ARCH_X86_64;",
    (456, 456): "    RvgStatus status = rvg_graphics_device_create_socket(&config, &device_);",
    (455, 455): """    const RvgMemoryRangeFile surface_file{ram_fd_, 0, 0};
    if (ram_size_) {
      config.memory_map = &ram_map;
      config.memory_files = &surface_file;
    }""",
    (491, 492): """    const uint64_t addresses = address_features(features_, g_private_blocks);
    carried |= static_cast<uint32_t>(addresses);
    write_reg(RGFX_REG_DRIVER_FEATURES_LO, static_cast<uint32_t>(features_) & carried);
    const uint64_t kCarriedHi = RGFX_FEATURE_PIPELINE_KEYS | RGFX_FEATURE_PIPELINE_ANSWERS |
                                addresses;""",
    (513, 513): "", (530, 530): "", (534, 556): "", (559, 560): "",
    (640, 750): """        case gpulink::kPresent:
          // No native window. Fall back to Tuxintosh's framebuffer scanout.
          rp.result = kIOReturnUnsupported;
          break;""",
    (760, 761): """        case gpulink::kPanelCopy: {
          // A copy must complete before we hand the descriptor to another
          // process. Never transfer an allocation in use by the GPU.
          static const bool enabled = getenv("TUX_PANEL_GPU") &&
                                      !strcmp(getenv("TUX_PANEL_GPU"), "1");
          if (!enabled || (rq.scalars_in != 2 && rq.scalars_in != 4) || rq.scalars_out != 3 || !rq.in[0] ||
              rq.in[0] > UINT32_MAX || (rq.in[1] != 0 && rq.in[1] != 2)) {
            rp.result = kIOReturnUnsupported;
            break;
          }
          const uint32_t pw = rq.scalars_in == 4 ? static_cast<uint32_t>(rq.in[2]) : 1920u;
          const uint32_t ph = rq.scalars_in == 4 ? static_cast<uint32_t>(rq.in[3]) : 1080u;
          if (pw < 320 || pw > 4095 || ph < 320 || ph > 4095) {
            rp.result = kIOReturnUnsupported;
            break;
          }
          PanelCopy panel{static_cast<uint32_t>(rq.in[1]), pw, ph};
          rp.result = surface_lock(fd, static_cast<uint32_t>(rq.in[0]), true, true, &panel);
          if (rp.result == kIOReturnSuccess && panel.fd >= 0) {
            pass_fd = panel.fd;
            rp.scalars_out = 3;
            rp.out[0] = panel.size;
            rp.out[1] = panel.offset;
            rp.out[2] = panel.serial;
          } else {
            if (panel.fd >= 0) close(panel.fd);
            rp.result = kIOReturnUnsupported;
          }
          break;
        }
        case gpulink::kSurfaceLock:
          // Tuxintosh: strict mode is only used by the panel and display pipe.
          rp.result = surface_lock(fd, static_cast<uint32_t>(rq.in[0]), rq.in[1] != 0,
                                   rq.in[1] && rq.scalars_in == 3 && rq.in[2] == 1);""",
    (766, 769): "", (869, 874): "", (1062, 1063): "",
    (787, 787): """      const bool sent = send_packet(fd, rp, struct_out, pass_fd);
      if (rq.op == gpulink::kPanelCopy && pass_fd >= 0) close(pass_fd);
      if (!sent) break;""",
    (1078, 1078): "", (1080, 1083): "",
    # No window means no Android copy notices. Preserve ownership of completion bytes.
    (1133, 1145): """          const auto* record = const_cast<const uint8_t*>(rec);
          std::vector<uint8_t> bytes;
          if (h.type != RGFX_MSG_PAD && h.size >= sizeof h) {""",
    (1152, 1170): "",
    # The Linux socket owns a private, fully validated batch. When it fits in
    # one free ring interval, copy it in one pass and stamp just the seqnos.
    # Keep the original slow path for partial space, ring wraps and singletons.
    (1381, 1383): """  void post_run(const uint8_t* messages, uint32_t count, uint64_t bytes) {
    const uint64_t data = RGFX_CONTROL_RING_DATA_SIZE;
    std::lock_guard<std::mutex> posting(post_lock_);
    const uint64_t start = produced_ % data;
    if (count > 1 && bytes <= data - start &&
        produced_ - load64(ring0_submit() + kConsumer) <= data - bytes) {
      uint8_t* dst = const_cast<uint8_t*>(ring0_submit() + RGFX_RING_HEADER_SIZE + start);
      memcpy(dst, messages, bytes);
      // Read sizes only from the validated private packet. Do not rely on
      // data in the shared, guest-mapped ring to walk the destination.
      for (size_t at = 0; at < bytes;) {
        uint32_t size;
        memcpy(&size, messages + at + offsetof(RgfxMsgHeader, size), sizeof size);
        ++seqno_;
        memcpy(dst + at + offsetof(RgfxMsgHeader, seqno), &seqno_, sizeof seqno_);
        at += size;
      }
      produced_ += bytes;
      publish_ring0();
      return;
    }""",
    (1483, 1495): "",
    (1626, 1636): """    if (!tuxintosh::region::take(free_, bytes, align, offset)) return false;
    if (!reported_high_block_ && *offset >= (1ull << 32)) {
      reported_high_block_ = true;
      say("first shared grant above 4 GiB in %llu MiB region", (unsigned long long)(size_ >> 20));
    }
    return true;""",
    (1663, 1675): "    tuxintosh::region::release(free_, offset, bytes);",
    (1882, 1882): """              uint64_t available = 0, largest = 0;
              for (const auto& range : free_) {
                available += range.second;
                largest = std::max(largest, range.second);
              }
              say("context %u: no room for a block of %llu bytes (free %llu, largest %llu, alignment %llu)",
                  c.context, (unsigned long long)bytes, (unsigned long long)available,
                  (unsigned long long)largest, (unsigned long long)align);""",
    (3862, 3862): """  tuxintosh::region::Ranges free_;
  bool reported_high_block_ = false;  // guarded by blocks_lock_""",
    (1794, 1794): """                 kRgfxKextFeatureDeferredAnswers |
                 (word & RGFX_FEATURE_PRIVATE_BLOCKS ? uint64_t{kRgfxKextFeaturePrivateBlocks} : 0) |""",
    (1841, 1841): """      case kRgfxAccelMethodPrivateTake:
      case kRgfxAccelMethodPrivateGive: {
        // RgfxUserClientABI.hpp: selectors 18 and 22. These are GPU addresses,
        // never a mapping of the driver's region or guest-visible CPU memory.
        if (!(word & RGFX_FEATURE_PRIVATE_BLOCKS)) return kIOReturnUnsupported;
        const bool take = rq.selector == kRgfxAccelMethodPrivateTake;
        if (rq.struct_in_size || rq.struct_out_max ||
            (take ? (n_in != 1 || n_out != 2 || !rgfxPrivateTakeLength(in[0]))
                  : (n_in != 2 || n_out != 0 || !rgfxPrivateAnswerFits(1, in[0], in[1]))))
          return kIOReturnBadArgument;
        uint32_t context;
        {
          // call() keeps this context alive until dispatch returns. detach()
          // posts CONTEXT_CLOSE only after all such calls have left.
          std::lock_guard<std::mutex> hold(lock_);
          if (!c.has_context || !c.context) return kIOReturnBadArgument;
          context = c.context;
        }
        auto give = [&](uint64_t address, uint64_t length) {
          // Serialized behind earlier destroys. Reims checks context ownership
          // and waits for GPU users before recycling a block. No guest wait.
          RgfxPrivateGive release{};
          release.header.type = RGFX_CMD_PRIVATE_GIVE;
          release.context = context;
          release.gpu_address = address;
          release.length = length;
          return post(bytes_of(release));
        };
        if (!take) return give(in[0], in[1]);
        RgfxPrivateTake request{};
        request.header.type = RGFX_CMD_PRIVATE_TAKE;
        request.context = context;
        request.length = in[0];
        std::vector<uint8_t> reply;
        // Wait for the matching sequence without holding either client or
        // posting lock. If the client dies, context close reclaims its blocks.
        const int32_t status = post(bytes_of(request), RGFX_EVT_PRIVATE_BLOCK, &reply,
                                    nullptr, gone, false, 0, &c.closed);
        if (status != kIOReturnSuccess) return status;
        RgfxPrivateBlock answer{};
        if (reply.size() < sizeof answer) return kIOReturnInternalError;
        memcpy(&answer, reply.data(), sizeof answer);
        if (answer.header.type != RGFX_EVT_PRIVATE_BLOCK || answer.header.size != reply.size())
          return kIOReturnInternalError;
        if (answer.status == RGFX_STATUS_REFUSED) return kIOReturnNoMemory;
        if (answer.status == RGFX_STATUS_INVALID_ARGUMENT) return kIOReturnBadArgument;
        if (answer.status != RGFX_STATUS_OK) return kIOReturnInternalError;
        if (!rgfxPrivateAnswerFits(in[0], answer.gpu_address, answer.length)) {
          if (answer.gpu_address && answer.length) give(answer.gpu_address, answer.length);
          return kIOReturnInternalError;
        }
        out[0] = answer.gpu_address;
        out[1] = answer.length;
        static std::atomic_flag noted = ATOMIC_FLAG_INIT;
        if (!noted.test_and_set(std::memory_order_relaxed))
          say("first private GPU block: context %u, %llu bytes", context,
              static_cast<unsigned long long>(answer.length));
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodResourceIds: {""",
    (1882, 1882): """              uint64_t free_bytes = 0, max_free = 0, ctx_bytes = 0;
              size_t ctx_blocks = 0;
              for (const auto& [off, len] : free_) {
                free_bytes += len;
                if (len > max_free) max_free = len;
              }
              {
                std::lock_guard<std::mutex> hold(lock_);
                ctx_blocks = c.blocks.size();
                for (const auto& [off, len] : c.blocks) ctx_bytes += len;
              }
              say("context %u: no room for a block of %llu bytes (free %llu MiB across %zu spans, max %llu MiB, ctx %zu blocks = %llu MiB)",
                  c.context, (unsigned long long)bytes, (unsigned long long)(free_bytes >> 20),
                  free_.size(), (unsigned long long)(max_free >> 20), ctx_blocks,
                  (unsigned long long)(ctx_bytes >> 20));""",
    (1931, 1938): "        post(bytes_of(release), RGFX_EVT_COMPLETE, &reply);",
    (1991, 1992): "",
    (2032, 2032): "        if (span_count > 0) {",
    # Inspect queue identities under one lock per run, instead of paying
    # for a global lock on every object destroy. Release before any post.
    (2266, 2266): """        uint32_t count = 0;
        bool has_destroy = false;""",
    (2273, 2273): """          has_destroy |= rgfxSubmitRoutesQueueDestroy(h.type);
          at += h.size;""",
    (2277, 2297): """        if (!has_destroy) {
          post_run(struct_in, count, size);
        } else if (count == 1) {
          if (!destroy_queue_if_tracked(c, obj_at(0))) post_run(struct_in, 1, size);
        } else {
          uint64_t at = 0;
          for (uint32_t i = 0; i < count;) {
            const uint32_t from = i;
            const uint64_t from_at = at;
            {
              std::lock_guard<std::mutex> hold(lock_);
              while (i < count) {
                const auto h = header_at(at);
                if (rgfxSubmitRoutesQueueDestroy(h.type) &&
                    std::any_of(c.queues.begin(), c.queues.end(), [&](const Queue& q) {
                      return q.create.obj_id == obj_at(at);
                    })) break;
                at += h.size;
                ++i;
              }
            }
            if (i > from) post_run(struct_in + from_at, i - from, at - from_at);
            if (i < count) {
              // The queue may have gone while the preceding run was posted.
              const uint32_t length = header_at(at).size;
              if (!destroy_queue_if_tracked(c, obj_at(at))) post_run(struct_in + at, 1, length);
              at += length;
              ++i;
            }
          }
        }""",
    (2300, 2300): "          uint64_t at = 0;",
    # Apfelkern: advance q.completed and wake queue_waiters_ on guest SurfaceRetire
    # so Wake::Unarmed / Wake::ReArmed completions never stall surface_lock().
    (2401, 2408): """      case kRgfxAccelMethodSurfaceRetire: {
        if (n_in != 2) return kIOReturnBadArgument;
        {
          std::lock_guard<std::mutex> hold(surface_lock_);
          surface_writes_.retire(in[0], in[1]);
          // Keep current lifetime/disconnect progress wakes separate from writer targeting.
          if (surface_retire_waiters_) surface_changed_.notify_all();
        }
        {
          std::lock_guard<std::mutex> queues(lock_);
          const uint64_t context = in[0] >> RGFX_CONTEXT_OBJ_ID_SHIFT;
          for (auto& [id, cl] : clients_) {
            if (cl->context != context) continue;
            for (Queue& q : cl->queues) {
              if (q.create.obj_id != in[0]) continue;
              if (in[1] > q.completed) {
                q.completed = in[1];
                queue_waiters_.completed(q.create.obj_id, q.completed);
              }
              break;
            }
            break;
          }
        }
        return kIOReturnSuccess;
      }""",
    # Apfelkern: poll the live completion ring in still_runs() so completions
    # that did not raise an IRQ (Wake::Unarmed / Wake::ReArmed) are observed immediately.
    (3026, 3035): """  bool still_runs(uint64_t queue, uint64_t seqno) {
    // QueueCreate admits only IDs in the owning context's range.
    const uint64_t context = queue >> RGFX_CONTEXT_OBJ_ID_SHIFT;
    for (auto& [id, c] : clients_) {
      if (c->context != context) continue;
      for (Queue& q : c->queues) {
        if (q.create.obj_id != queue) continue;
        if (q.completed < seqno) {
          volatile uint8_t* complete = region_ + q.create.complete_offset;
          const uint64_t producer = load64(complete + kProducer);
          if (producer != q.last_producer) {
            std::vector<std::string> deferred;
            const bool moved = note_completed(*c, q, complete, producer, &deferred);
            q.last_producer = producer;
            if (moved) queue_waiters_.completed(q.create.obj_id, q.completed);
            if (producer != load64(complete + kConsumer)) {
              c->wakes++;
              c->wakes_changed.notify_all();
            }
          }
        }
        return q.completed < seqno;
      }
    }
    return false;
  }""",
    (3252, 3257): "    post(bytes_of(release), RGFX_EVT_COMPLETE, &reply);",
    (3332, 3333): """  struct PanelCopy {
    uint32_t slot;
    uint32_t width = 1920, height = 1080;
    int32_t fd = -1;
    uint64_t size = 0, offset = 0, serial = 0;
  };
  int32_t surface_lock(int fd, uint32_t surface, bool read_only, bool scanout, PanelCopy* panel = nullptr) {
    const auto sl_t0 = scanout ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::unique_lock<std::mutex> hold(surface_lock_);""",
    (3363, 3363): """    const uint64_t cpu_generation = b.cpu_gen;
    // Exporting to the display does not bring CPU pages up to date.
    // Keep the dirty bit for captures, CPU clients and panel fallback.
    if (!panel) b.written = false;""",
    (3364, 3364): """    hold.unlock();
    const auto sl_t1 = scanout ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};""",
    (3378, 3381): """          // Tuxintosh: do not download or retire incomplete scanout writes.
          if (scanout) result = kIOReturnTimeout;
          else if (++surface_waits_out_ <= 8)
            say("surface %u: a CPU lock goes on with a command buffer that writes it not complete after 5 s",
                surface);
          break;""",
    (3383, 3383): """        auto wait_cap = std::min(deadline, next_qcheck);
        if (scanout) wait_cap = std::min(wait_cap, now + std::chrono::milliseconds(1));
        queue_waiters_.wait_until(queues, pending->first, pending->second, wait_cap);""",
    (3392, 3392): """    }
    const auto sl_t2 = scanout ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};""",
    (3393, 3393): """    if (panel && written && result == kIOReturnSuccess) {
      const auto status = rvg_graphics_device_copy_panel(device_, surface, offset, cpu_generation,
              panel->width, panel->height, panel->slot, &panel->fd, &panel->size,
              &panel->offset, &panel->serial);
      if (status != 0 || panel->fd < 0) {
        static std::atomic<unsigned> failures{0};
        if (failures.fetch_add(1, std::memory_order_relaxed) < 8)
          say("panel: using CPU readback (export status %d)", status);
        result = kIOReturnUnsupported;
      } else {
        static std::atomic<unsigned> transfers{0};
        if (transfers.fetch_add(1, std::memory_order_relaxed) == 0)
          say("panel: first GPU copy completed");
      }
    } else if (written && result == kIOReturnSuccess) {""",
    (3407, 3407): """      if (panel) {
        if (now.cpu_gen != cpu_generation) result = kIOReturnUnsupported;
        // The waited writers are done with once the GPU copy succeeded; keep
        // the dirty bit for later CPU captures and fallback.
        if (result == kIOReturnSuccess) surface_writes_.downloaded(now.writes, writes);
      } else if (result == kIOReturnSuccess) {""",
    (3415, 3415): """    } else if (panel) result = kIOReturnUnsupported;""",
    (3399, 3401): """      // Tuxintosh: preserve the dirty bit so the next frame retries the download.
      if (result == kIOReturnSuccess && status_of(reply) != RGFX_STATUS_OK) {
        if (scanout) result = kIOReturnInternalError;
        if (++surface_downloads_refused_ <= 8)
          say("surface %u: the device's copy was not written to its pages (status %u)", surface, status_of(reply));
      }
    }
    if (scanout) {
      const auto sl_t3 = std::chrono::steady_clock::now();
      const auto total_us = std::chrono::duration_cast<std::chrono::microseconds>(sl_t3 - sl_t0).count();
      if (total_us >= 25000) {
        static std::atomic<uint32_t> slow_scanouts{0};
        if (slow_scanouts.fetch_add(1, std::memory_order_relaxed) < 32) {
          const auto sync_us = std::chrono::duration_cast<std::chrono::microseconds>(sl_t1 - sl_t0).count();
          const auto wait_us = std::chrono::duration_cast<std::chrono::microseconds>(sl_t2 - sl_t1).count();
          const auto dl_us = std::chrono::duration_cast<std::chrono::microseconds>(sl_t3 - sl_t2).count();
          say("slow scanout surface %u: total %.2f ms (sync %.2f, wait %.2f, dl %.2f, writes %zu, res %#x)",
              surface, total_us / 1e3, sync_us / 1e3, wait_us / 1e3, dl_us / 1e3,
              writes.size(), static_cast<unsigned>(result));
        }
      }
    }""",
    (3920, 3920): """  uint32_t surfaces_refused_ = 0, surface_waits_out_ = 0;
  std::atomic<uint32_t> surface_downloads_refused_{0};""",
    (3614, 3795): "", (3922, 3941): "", (3944, 3945): "",
    (3983, 3986): r"""    // A live Vulkan device requires _exit on NVIDIA even after a successful
    // drain. The return value says whether regular exit() is permitted.
    const bool may_exit = rvg_quiesce_for_exit(2500);
    fprintf(stderr, "gpu-host: quiesce returned, %s\n",
            may_exit ? "regular exit permitted" : "using required _exit");""",
    (3991, len(lines)): '#include "linux-main.inc"',
}
for (start, end), code in sorted(changes.items(), reverse=True):
    lines[start - 1:end] = [code + "\n"] if code else []
target.write_text("".join(lines))
