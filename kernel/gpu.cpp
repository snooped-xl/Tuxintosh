// SPDX-License-Identifier: GPL-3.0-or-later

#include "gpu.h"
#include "hostlink.h"
#include "h264_bundle.h"
#include "h264_caps.h"
#include "identity.h"
#include "path.h"
#include <cstdlib>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <chrono>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <initializer_list>
#include <map>
#include <mutex>
#include <new>

#include "gpu_link.h"
#include "iosurface.h"
#include "log.h"
#include "shm.h"
#include "signals.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::gpu {
namespace {

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xE00002C2);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xE00002C7);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xE00002BD);
constexpr int32_t kIOReturnNoResources = static_cast<int32_t>(0xE00002BE);
constexpr int32_t kIOReturnNotOpen = static_cast<int32_t>(0xE00002CD);
constexpr int32_t kIOReturnExclusiveAccess = static_cast<int32_t>(0xE00002C5);
constexpr int32_t kIOReturnNotReady = static_cast<int32_t>(0xE00002D8);
constexpr int32_t kIOReturnAborted = static_cast<int32_t>(0xE00002EB);

// ---- the two interfaces, as their clients speak them ---------------------------------------------
//
// Apple's IOGPU device client (IOGPUDeviceCreateWithOptions in IOGPU.framework, iOS 27.2.1):
// opened with type 1 | options << 16; selector 2 is the device's info (0x218 bytes out),
// selector 0 its configuration (0x40 bytes out), each with no input and at its exact size,
// or there is no device; selector 4 (0x20 bytes out) may fail.
constexpr uint32_t kIOGPUDeviceClient = 1;
constexpr uint32_t kIOGPUSelConfig = 0, kIOGPUSelDeviceInfo = 2;
constexpr uint32_t kIOGPUConfigSize = 0x40, kIOGPUDeviceInfoSize = 0x218;
constexpr uint32_t kIOGPUConfigSharedMemory = 0x20;  // u64: the shared memory's size

// reims-vgpu's own client (its guest/kext/src/RgfxUserClientABI.hpp, selector map 1, and the
// wire's version 3 in crates/reims-vgpu-graphics/include/reims_graphics_wire.h).
constexpr uint32_t kRgfxClient = 0x52474658;  // 'RGFX'
constexpr uint32_t kRgfxSelectorMap = 1;
constexpr uint32_t kRgfxSelFeatures = 3;
constexpr uint32_t kRgfxSelOpenContext = 0x100;
constexpr uint32_t kRgfxSelFree = 0x102;
constexpr uint32_t kRgfxSelWaitCompletions = 0x107;
constexpr uint32_t kRgfxSelSurfaceBlock = 0x109;
constexpr uint32_t kRgfxSelDeviceInfo = 0x10b;
constexpr uint32_t kRgfxWireVersion = 3;
constexpr uint64_t kRgfxAllocationsOffset = 4ull << 20;
constexpr uint32_t kRgfxContextObjIdShift = 40;
constexpr uint64_t kRgfxContextVaBase = 1ull << 46;
constexpr uint64_t kRgfxContextVaSpan = 1ull << 41;
// The feature bits the host acts on as it offers them; from bit 3 a bit holds only where
// the guest's driver took it, and this one takes none.
constexpr uint64_t kRgfxFeaturesUnasked = 7;
// Contexts whose bundle takes no span from the kext hold kRgfxContextVaSpan each of the
// guest's GPU addresses, [1 << 46, 1 << 47): 32 of them.
constexpr uint32_t kContexts = 32;

// ---- the recorded device -------------------------------------------------------------------------

struct Record {
  uint32_t magic;  // "IGDV"
  uint32_t wire_version;
  uint64_t region_size;
  uint64_t features;  // as the host offers them
  uint64_t taken;     // as it read back from a driver that took none
  uint32_t features_ext;
  uint32_t device_info_size;
  uint32_t video_caps_size;
  uint32_t reserved;
};
static_assert(sizeof(Record) == 48);
constexpr uint32_t kRecordMagic = 0x56444749;

// Set before the first fork, and so the same in every process.
bool g_present = false;
bool g_native_h264 = false;
bool g_native_video = false;
bool g_native_opengl = false;
bool g_glass = false;  // Tuxintosh: requested Intel display pipe.
// The programs that find no accelerator (--gpu-not), set before the first fork.
constexpr int kMaxKept = 32;
char g_kept[kMaxKept][128];
int g_nkept = 0;
Record g_record;
std::vector<uint8_t> g_info;  // the device info, then the video caps

// IOSurface's own alignment of the bytes per row it works out, and the most a host may ask
// for: a page (reims-vgpu's guest/kext/src/RgfxSurfaceRows.hpp).
constexpr uint32_t kSurfaceRowsLeast = 64;
constexpr uint32_t kSurfaceRowsMost = 4096;
// RgfxDeviceInfo (reims_graphics_wire.h, device info version 3): its `version` word at 0, and its
// `linear_row_alignment` word at 0x454, which the host writes where it offers the surfaces'
// pages to every guest, else 0.
constexpr uint32_t kDeviceInfoVersion = 3;
constexpr size_t kDeviceInfoRowAlignmentAt = 0x454;
// From the device info, at adopt (before the first fork).
uint32_t g_surface_rows = kSurfaceRowsLeast;
VideoCapsSummary g_video_caps;

// RgfxVideoCaps (reims_graphics_wire.h), immediately after RgfxDeviceInfo in g_info.
constexpr uint32_t kVideoCapsVersion = 1;
constexpr uint32_t kVideoCapsCodecs = 16;
constexpr uint32_t kVideoCodecH264 = 1;
constexpr uint32_t kVideoCodecHevc = 2;
constexpr uint32_t kVideoDecode = 1;
constexpr uint32_t kVideoEncode = 2;
constexpr uint32_t kVideoHevcMain = 1u << 0;
constexpr uint32_t kVideoHevcMain10 = 1u << 1;
constexpr uint32_t kVideoFormatNv12 = 1u << 0;
constexpr uint32_t kVideoFormatP010 = 1u << 1;
constexpr uint32_t kVideoRateCqpBit = 1u << 1;
constexpr uint32_t kVideoEncodeCapInPlace = 1u << 0;

struct WireVideoCodecCaps {
  uint32_t codec, direction, profiles, max_level;
  uint32_t min_size[2], max_size[2];
  uint32_t max_dpb_pictures, max_references, formats, bitstream_alignment;
};
static_assert(sizeof(WireVideoCodecCaps) == 48);

struct WireVideoOutputLayout {
  uint32_t granularity[2], alignment, reserved_0c;
};
static_assert(sizeof(WireVideoOutputLayout) == 16);

struct WireVideoEncodeCaps {
  uint32_t rate_controls, max_b_frames, flags, reserved_0c;
};
static_assert(sizeof(WireVideoEncodeCaps) == 16);

struct WireVideoDecodeCaps {
  uint32_t min_tile_width, reserved_04, reserved_08, reserved_0c;
};
static_assert(sizeof(WireVideoDecodeCaps) == 16);

struct WireVideoCaps {
  uint32_t version, codec_count;
  WireVideoCodecCaps codecs[kVideoCapsCodecs];
  uint32_t flags, reserved_30c;
  WireVideoOutputLayout layouts[kVideoCapsCodecs];
  WireVideoEncodeCaps encode[kVideoCapsCodecs];
  WireVideoDecodeCaps decode[kVideoCapsCodecs];
};
static_assert(sizeof(WireVideoCaps) == 0x610);

VideoCapsSummary video_caps_of(const std::vector<uint8_t>& info, uint32_t info_size,
                               uint32_t caps_size) {
  VideoCapsSummary out{};
  if (caps_size < sizeof(WireVideoCaps) || info.size() < static_cast<size_t>(info_size) + sizeof(WireVideoCaps))
    return out;
  WireVideoCaps caps{};
  memcpy(&caps, info.data() + info_size, sizeof caps);
  if (caps.version < kVideoCapsVersion) return out;
  const uint32_t n = std::min(caps.codec_count, kVideoCapsCodecs);
  for (uint32_t i = 0; i < n; ++i) {
    const WireVideoCodecCaps& c = caps.codecs[i];
    if (c.direction == kVideoDecode && c.profiles != 0 &&
        (c.codec == kVideoCodecH264 || c.codec == kVideoCodecHevc)) {
      out.decodes_video = true;
    }
    if (c.codec == kVideoCodecH264 && c.direction == kVideoEncode && c.profiles != 0 &&
        caps.encode[i].rate_controls != 0) {
      out.encodes_h264 = true;
    }
    if (c.codec == kVideoCodecHevc && c.direction == kVideoDecode && out.hevc_decode_profile_count == 0) {
      if (c.profiles & kVideoHevcMain) out.hevc_decode_profiles[out.hevc_decode_profile_count++] = 1;
      if (c.profiles & kVideoHevcMain10) out.hevc_decode_profiles[out.hevc_decode_profile_count++] = 2;
      if (c.profiles & kVideoHevcMain) out.hevc_decode_profiles[out.hevc_decode_profile_count++] = 3;
      if (out.hevc_decode_profile_count > 0) out.hevc_decode_max_level = c.max_level;
    }
    if (c.codec == kVideoCodecHevc && c.direction == kVideoEncode && out.hevc_encode_max_level == 0) {
      const uint32_t want_profiles = kVideoHevcMain | kVideoHevcMain10;
      const uint32_t want_formats = kVideoFormatNv12 | kVideoFormatP010;
      if ((c.profiles & want_profiles) == want_profiles &&
          (c.formats & want_formats) == want_formats &&
          (caps.encode[i].rate_controls & kVideoRateCqpBit) &&
          (caps.encode[i].flags & kVideoEncodeCapInPlace)) {
        out.hevc_encode_max_level = c.max_level;
      }
    }
  }
  return out;
}

// The alignment the device info asks IOSurface for, as the guest kext reads it.
uint32_t row_alignment_of(const std::vector<uint8_t>& info, uint32_t info_size) {
  uint32_t version = 0, host = 0;
  if (info_size < kDeviceInfoRowAlignmentAt + sizeof host || info.size() < info_size) return kSurfaceRowsLeast;
  memcpy(&version, info.data(), sizeof version);
  memcpy(&host, info.data() + kDeviceInfoRowAlignmentAt, sizeof host);
  const bool power = host != 0 && (host & (host - 1)) == 0;
  if (version != kDeviceInfoVersion || !power || host <= kSurfaceRowsLeast || host > kSurfaceRowsMost)
    return kSurfaceRowsLeast;
  return host;
}

// ---- contexts ------------------------------------------------------------------------------------

// Who holds each context, by host pid (0: free), in the arena: a number and a range of
// GPU addresses are one process's among all of them.
struct Table {
  shm::Lock lock;
  int32_t holder[kContexts];
};
Table* g_table = nullptr;

// This process's context: slot + 1 is its number.
std::mutex g_lock;
int g_slot = -1;
uint64_t g_window = 0;
// Bumped at the context's close, which lets its waiters go.
std::atomic<uint32_t> g_closes{0};

void give_back() {
  if (g_slot < 0) return;
  shm::Hold hold(g_table->lock);
  if (g_table->holder[g_slot] == getpid()) g_table->holder[g_slot] = 0;
  g_slot = -1;
}

// Takes the device of a record's bytes. `from` names where they came from, for the log.
bool adopt(const char* from, const std::vector<uint8_t>& bytes, bool live = false) {
  Record r{};
  bool ok = bytes.size() >= sizeof r;
  if (ok) {
    memcpy(&r, bytes.data(), sizeof r);
    ok = r.magic == kRecordMagic && r.device_info_size != 0 && r.device_info_size <= (1u << 20) &&
         r.video_caps_size <= (1u << 20) &&
         bytes.size() == sizeof r + r.device_info_size + r.video_caps_size;
  }
  if (!ok) {
    logf("ikernel: %s: not a device record", from);
    return false;
  }
  if (r.wire_version != kRgfxWireVersion) {
    logf("ikernel: %s: the device speaks wire version %u, this kernel %u", from, r.wire_version,
         kRgfxWireVersion);
    return false;
  }
  // The live Linux socket maps sparse, MiB-aligned grants. Only a
  // recorded PCI device requires a power-of-two BAR of at most 4 GiB.
  const bool pci = r.region_size <= (4ull << 30) && !(r.region_size & (r.region_size - 1));
  bool sparse = false;
#ifdef __x86_64__
  sparse = live && r.region_size >= (1ull << 30) &&
           r.region_size <= (32ull << 30) && !(r.region_size & ((1ull << 20) - 1));
#endif
  if (r.region_size < kRgfxAllocationsOffset || (!pci && !sparse)) {
    logf("ikernel: %s: a region of %llu bytes", from, (unsigned long long)r.region_size);
    return false;
  }
  g_record = r;
  g_info.assign(bytes.begin() + sizeof r, bytes.end());
  g_present = true;
  g_surface_rows = row_alignment_of(g_info, r.device_info_size);
  g_video_caps = video_caps_of(g_info, r.device_info_size, r.video_caps_size);
  if (g_surface_rows > kSurfaceRowsLeast)
    logf("ikernel: IOSurface aligns the bytes per row and plane offsets it works out to %u, as the "
         "GPU's host takes linear images in place", g_surface_rows);
  if (g_video_caps.decodes_video)
    logf("ikernel: hardware video ready for AppleGVA (hevc_dec_profiles=%u, h264_enc=%d, hevc_enc_lvl=%u)",
         g_video_caps.hevc_decode_profile_count, int(g_video_caps.encodes_h264),
         g_video_caps.hevc_encode_max_level);
  return true;
}

// ---- the host (--gpu SOCKET) ---------------------------------------------------------------------
//
// With a host, this process's client lives there (kernel/gpu_link.h): its calls go as they
// are, each on a connection of its own while it is in flight, and what is done here is the
// client's window, the range of this process where the blocks it is given lie, each mapped
// out of the region's file at its region offset.

// The host's socket, "" for none. Set before the first fork.
std::string g_host;

// Connections of no client's, for the calls any thread makes (a surface's lock): one a call in
// flight, kept for the next. A fork's child has none of its parent's.
std::mutex g_plain_lock;
std::vector<int> g_plain;
// Tuxintosh: anonymous readback requests that missed a display deadline.
// Never reuse them or mistake a late acknowledgement for the next frame.
// Leave the host its peer until the in-flight download retires normally.
struct ScanoutLease {
  int fd = -1;
  uint32_t surface = 0;
  bool busy = false;
};
// A pipe and its panel can each have one read in flight. Late replies on
// one display must never consume the other display's connection slots.
ScanoutLease g_reads[2][2];

void reset_reads() {
  for (auto& display : g_reads) for (auto& r : display) {
    if (r.fd >= 0) ::close(r.fd);
    r = {};
  }
}
int g_plain_pid = 0;

// The display's connection to the host, used by the thread that shows swaps.
int g_display_fd = -1;

// The surface RAM's file here: -1 before the first ask, -2 where the host has none.
std::mutex g_ram_lock;
int g_ram_fd = -1;
uint64_t g_ram_size = 0;
// Tuxintosh: as in iDroid's gpu.cpp (0318f3a), keep the backing above
// posix_spawn's CLOEXEC_DEFAULT sweep. With a low RLIMIT_NOFILE it can
// still be a low descriptor; file actions can close it and reuse its number.
constexpr int kPrivateFd = 2000;
dev_t g_ram_dev = 0;
ino_t g_ram_ino = 0;

int private_copy(int fd) {
  int copy = fcntl(fd, F_DUPFD_CLOEXEC, kPrivateFd);
  if (copy < 0 && (errno == EINVAL || errno == EMFILE)) copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
  return copy;
}

int prefer_private(int fd) {
  if (fd >= kPrivateFd) return fd;
  int copy = fcntl(fd, F_DUPFD_CLOEXEC, kPrivateFd);
  if (copy < 0) return fd;
  ::close(fd);
  return copy;
}

bool same_ram(int fd) {
  struct stat st{};
  return fd >= 0 && !fstat(fd, &st) && st.st_dev == g_ram_dev && st.st_ino == g_ram_ino &&
         st.st_size >= 0 && static_cast<uint64_t>(st.st_size) == g_ram_size;
}

// This process's client at the host (g_lock).
uint64_t g_client = 0, g_key = 0;
int g_region_fd = -1;
std::vector<int> g_idle, g_busy;  // its connections
uint32_t g_generation = 0;        // bumped at the client's end: a connection of before is stale
std::map<uint64_t, uint64_t> g_blocks;  // region offset -> bytes, mapped in the window
int g_opens = 0;  // the 'RGFX' connections this process holds

// Tuxintosh: a full local listen backlog must not stall the panel thread.
int dial(bool bounded = false) {
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | (bounded ? SOCK_NONBLOCK : 0), 0);
  if (fd < 0) return -1;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  const size_t len = g_host.size();
  memcpy(addr.sun_path, g_host.data(), len);
  if (g_host[0] == '@') addr.sun_path[0] = 0;  // the abstract namespace
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr),
              static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + len)) != 0 ||
      (bounded && fcntl(fd, F_SETFL, 0) < 0)) {
    ::close(fd);
    return -1;
  }
  return fd;
}

// Tuxintosh: only anonymous surface operations have a transport deadline.
// Use one absolute time for all waits so signals cannot keep the worker asleep.
using PacketClock = std::chrono::steady_clock;
bool wait_packet(int fd, PacketClock::time_point deadline) {
  pollfd pfd{fd, POLLIN, 0};
  for (;;) {
    if (retiring_on_exec()) return false;
    const auto left = deadline - PacketClock::now();
    if (left <= PacketClock::duration::zero()) return false;
    const int ms = static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(left).count());
    const int ready = poll(&pfd, 1, ms);
    if (ready < 0 && errno == EINTR) continue;
    return ready > 0;
  }
}

// One request and its reply. The reply's bytes past its header land in `bytes`, a file it
// carries in *passed.
bool exchange(int fd, const gpulink::Request& rq, const void* struct_in, gpulink::Reply& rp,
              std::vector<uint8_t>& bytes, int* passed = nullptr) {
  iovec out[2] = {{const_cast<gpulink::Request*>(&rq), sizeof rq},
                  {const_cast<void*>(struct_in), rq.struct_in_size}};
  msghdr msg{};
  msg.msg_iov = out;
  msg.msg_iovlen = rq.struct_in_size ? 2 : 1;
  ssize_t n;
  // Tuxintosh: surface_ram() can hold the IOSurface map lock. Its metadata
  // request requires no GPU work, and callers can retry a failed lookup.
  const bool ram = rq.op == gpulink::kSurfaceRam || rq.op == gpulink::kPanelCopy;
  PacketClock::time_point deadline{};
  if (ram) deadline = PacketClock::now() + std::chrono::milliseconds(500);
  // A completion wait can depend on the old GPU client being closed by
  // exec. Unwind the exchange first so the caller discards this socket
  // before the old image is unmapped. Ordinary signals still retry.
  do {
    if (retiring_on_exec()) return false;
    n = sendmsg(fd, &msg, MSG_NOSIGNAL | (ram ? MSG_DONTWAIT : 0));
  } while (n < 0 && errno == EINTR && (!ram || PacketClock::now() < deadline));
  if (n != static_cast<ssize_t>(sizeof rq + rq.struct_in_size)) return false;
  const bool small_reply = rq.op != gpulink::kHello && rq.struct_out_max <= 256;
  alignas(gpulink::Reply) uint8_t small_buf[sizeof rp + 256];
  std::vector<uint8_t> large_buf;
  uint8_t* recv_buf = small_buf;
  size_t recv_cap = sizeof small_buf;
  if (!small_reply) {
    large_buf.resize(sizeof rp + gpulink::kStructMax);
    recv_buf = large_buf.data();
    recv_cap = large_buf.size();
  }
  iovec in = {recv_buf, recv_cap};
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
  msghdr reply{};
  reply.msg_iov = &in;
  reply.msg_iovlen = 1;
  reply.msg_control = control;
  reply.msg_controllen = sizeof control;
  do {
    if (retiring_on_exec() || (ram && !wait_packet(fd, deadline))) return false;
    n = recvmsg(fd, &reply, MSG_CMSG_CLOEXEC | (ram ? MSG_DONTWAIT : 0));
  } while (n < 0 && (errno == EINTR || (ram && errno == EAGAIN)));
  if (n < 0) return false;  // No ancillary data was received.
  int got = -1;
  bool ok = n >= static_cast<ssize_t>(sizeof rp) && (reply.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) == 0;
  // Alignment padding may fit a second fd. Even on truncation recvmsg
  // installs every descriptor that fits, so account for all of them.
  for (auto* cm = CMSG_FIRSTHDR(&reply); cm; cm = CMSG_NXTHDR(&reply, cm)) {
    if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
    for (size_t off = 0; CMSG_LEN(off + sizeof(int)) <= cm->cmsg_len; off += sizeof(int)) {
      int received;
      memcpy(&received, CMSG_DATA(cm) + off, sizeof received);
      if (got >= 0) {
        ::close(received);
        ok = false;
      } else {
        got = received;
      }
    }
  }
  if (ok) {
    memcpy(&rp, recv_buf, sizeof rp);
    ok = sizeof rp + rp.struct_out_size == static_cast<size_t>(n) && rp.scalars_out <= gpulink::kScalars;
  }
  if (ok) {
    if (rp.struct_out_size) bytes.assign(recv_buf + sizeof rp, recv_buf + n);
    else bytes.clear();
  }
  if (ok && passed) *passed = got;
  else if (got >= 0) ::close(got);
  return ok;
}

// A connection of this process's client for one call, the client opened at the first.
int take_connection(uint32_t* generation) {
  std::lock_guard<std::mutex> hold(g_lock);
  *generation = g_generation;
  if (!g_idle.empty()) {
    int fd = g_idle.back();
    g_idle.pop_back();
    g_busy.push_back(fd);
    return fd;
  }
  int fd = dial();
  if (fd < 0) {
    logf("ikernel: the GPU's host at %s is gone (errno %d)", g_host.c_str(), errno);
    return -1;
  }
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = g_client ? gpulink::kAttach : gpulink::kOpen;
  rq.client = g_client;
  rq.key = g_key;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  int region = -1;
  if (!exchange(fd, rq, nullptr, rp, bytes, &region) || rp.result != 0 || (!g_client && region < 0)) {
    if (region >= 0) ::close(region);
    ::close(fd);
    return -1;
  }
  if (!g_client) {
    g_client = rp.client;
    g_key = rp.key;
    g_region_fd = region;
  } else if (region >= 0) {
    ::close(region);
  }
  g_busy.push_back(fd);
  return fd;
}

void give_connection(int fd, uint32_t generation, bool good) {
  std::lock_guard<std::mutex> hold(g_lock);
  auto it = std::find(g_busy.begin(), g_busy.end(), fd);
  if (it != g_busy.end()) g_busy.erase(it);
  // One of a client that has ended since, or that failed, is not used again. A failed one
  // ends the client at the host, as any of its connections' ends does.
  if (good && generation == g_generation) g_idle.push_back(fd);
  else ::close(fd);
}

// The client's end here (g_lock held): its connections closed, which is its close at the
// host, the calls in flight on them let go. The window's range is the caller's to drop.
void end_client() {
  for (int fd : g_idle) ::close(fd);
  g_idle.clear();
  // A call in flight holds its connection, and closes it as it returns.
  for (int fd : g_busy) shutdown(fd, SHUT_RDWR);
  if (g_region_fd >= 0) ::close(g_region_fd);
  g_region_fd = -1;
  g_client = g_key = 0;
  g_blocks.clear();
  g_generation++;
}

// The shared events' ports no process holds any more, which the host has yet to hear of
// (in the arena: the process that let go of the last right may be one that is ending).
struct GonePorts {
  shm::Lock lock;
  uint32_t count;
  uint64_t names[512];
};
GonePorts* g_gone = nullptr;

// A request of no client's, on `fd`: the reply's result, kIOReturnNotReady where the host is
// gone.
int32_t plain_call(int fd, gpulink::Op op, std::initializer_list<uint64_t> in, uint64_t* out0 = nullptr) {
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = op;
  for (uint64_t v : in) rq.in[rq.scalars_in++] = v;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  if (!exchange(fd, rq, nullptr, rp, bytes)) return kIOReturnNotReady;
  if (out0) *out0 = rp.out[0];
  return rp.result;
}

// Tells the host of the ports that went since the last call.
void tell_gone_ports() {
  if (!g_gone || !g_gone->count) return;
  std::vector<uint64_t> names;
  {
    shm::Hold hold(g_gone->lock);
    names.assign(g_gone->names, g_gone->names + g_gone->count);
    g_gone->count = 0;
  }
  if (names.empty()) return;
  int fd = dial();
  if (fd < 0) return;
  for (uint64_t name : names) plain_call(fd, gpulink::kEventUnname, {name});
  ::close(fd);
}

int32_t host_method(uint32_t selector, const std::vector<uint64_t>& in, const std::string& struct_in,
                    uint64_t struct_out_max, std::vector<uint64_t>& out,
                    std::vector<uint8_t>& struct_out, gpulink::Op op = gpulink::kMethod) {
  if (in.size() > gpulink::kScalars || out.size() > gpulink::kScalars ||
      struct_in.size() > gpulink::kStructMax)
    return kIOReturnBadArgument;
  if (selector == kRgfxSelFree && in.size() == 1) {
    // The block leaves the process before the host learns of its release.
    std::lock_guard<std::mutex> hold(g_lock);
    auto it = g_blocks.find(in[0]);
    if (it != g_blocks.end()) {
      if (g_window)
        mmap(reinterpret_cast<void*>(g_window + it->first), it->second, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
      g_blocks.erase(it);
    }
  }
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = op;
  rq.selector = selector;
  rq.scalars_in = static_cast<uint32_t>(in.size());
  rq.scalars_out = static_cast<uint32_t>(out.size());
  rq.struct_in_size = static_cast<uint32_t>(struct_in.size());
  rq.struct_out_max = struct_out_max;
  for (size_t i = 0; i < in.size(); ++i) rq.in[i] = in[i];
  uint32_t surface = 0;
  if (selector == kRgfxSelSurfaceBlock && op == gpulink::kMethod) {
    // Only the kernel adds the RAM offset and length to the bundle's six
    // inputs. Keep those pages reserved until the host answers.
    if (in.size() != 6 || !in[4] || in[4] > UINT32_MAX) return kIOReturnUnsupported;
    surface = static_cast<uint32_t>(in[4]);
    if (!iosurface::hold_for_gpu(surface, in[0], in[1], &rq.in[6], &rq.in[7]))
      return kIOReturnUnsupported;
    rq.scalars_in = 8;
  }
  uint32_t generation = 0;
  int fd = take_connection(&generation);
  gpulink::Reply rp{};
  const bool answered = fd >= 0 && exchange(fd, rq, struct_in.data(), rp, struct_out);
  if (fd >= 0) give_connection(fd, generation, answered);
  if (surface) iosurface::finish_gpu_request(surface);
  if (fd < 0) return kIOReturnNotReady;
  if (!answered) {
    // The client ended under the call (its close here, or the host's end).
    struct_out.clear();
    return selector == kRgfxSelWaitCompletions ? kIOReturnNotOpen : kIOReturnAborted;
  }
  for (size_t i = 0; i < out.size(); ++i) out[i] = rp.out[i];
  if (struct_out.size() > struct_out_max) struct_out.resize(struct_out_max);
  if (rp.result != 0) return rp.result;
  if (selector != kRgfxSelOpenContext && rp.map_size == 0) return 0;
  std::lock_guard<std::mutex> hold(g_lock);
  if (generation != g_generation) return kIOReturnNotOpen;
  if (selector == kRgfxSelOpenContext) {
    // The window: the region's size of this process's addresses, nothing of it mapped yet.
    // Keep large socket reservations above the application's ordinary
    // heap and the remote mapping arena. Only live grants map real pages.
    if (!g_window) {
      const auto hint = g_record.region_size > (1ull << 30) ? vm::kHeapRangeHi : vm::kAllocHint;
      g_window = vm::allocate(g_record.region_size, hint);
    }
    if (!g_window) return kIOReturnNoMemory;
    if (out.size() > 4) {
      out[3] = g_window;
      out[4] = g_record.region_size;
    }
  }
  if (rp.map_size != 0) {
    if (!g_window || rp.map_offset > g_record.region_size ||
        rp.map_size > g_record.region_size - rp.map_offset ||
        mmap(reinterpret_cast<void*>(g_window + rp.map_offset), rp.map_size, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_FIXED, g_region_fd, static_cast<off_t>(rp.map_offset)) == MAP_FAILED) {
      logf("ikernel: no mapping of the GPU region's block at %#llx (%llu bytes, errno %d)",
           (unsigned long long)rp.map_offset, (unsigned long long)rp.map_size, errno);
      return kIOReturnNoMemory;
    }
    g_blocks[rp.map_offset] = rp.map_size;
  }
  return 0;
}

}  // namespace

bool use_record(const char* host_path) {
  int fd = ::open(host_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    logf("ikernel: --gpu-record %s: errno %d", host_path, errno);
    return false;
  }
  std::vector<uint8_t> bytes((2u << 20) + sizeof(Record) + 1);
  ssize_t n = read(fd, bytes.data(), bytes.size());
  ::close(fd);
  bytes.resize(n > 0 ? static_cast<size_t>(n) : 0);
  if (!adopt(host_path, bytes)) return false;
  g_table = shm::make<Table>();
  return true;
}

bool use_host(const char* socket_path) {
  g_native_opengl = false;
  g_native_h264 = false;
  g_native_video = false;
  g_host = socket_path;
  if (g_host.empty() || g_host.size() >= sizeof(sockaddr_un{}.sun_path)) {
    logf("ikernel: --gpu %s: not a socket's name", socket_path);
    g_host.clear();
    return false;
  }
  int fd = dial();
  if (fd < 0) {
    logf("ikernel: --gpu %s: no host there (errno %d)", socket_path, errno);
    g_host.clear();
    return false;
  }
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = gpulink::kHello;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  const bool ok = exchange(fd, rq, nullptr, rp, bytes) && rp.result == 0 && adopt(socket_path, bytes, true);
  ::close(fd);
  if (!ok) {
    logf("ikernel: --gpu %s: the host gave no device", socket_path);
    g_host.clear();
  }
  if (ok) g_gone = shm::make<GonePorts>();
#if defined(__x86_64__) && __has_include("../graphics/reims-vgpu/guest/kext/src/RgfxGLSurfaces.hpp")
  if (ok && identity::mac()) {
    const std::string ext = std::string(path::root()) + "/System/Library/Extensions/";
    auto installed = [&](const char* name) {
      struct stat st{};
      const std::string file = ext + name + ".bundle/Contents/MacOS/" + name;
      return stat(file.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
    };
    g_native_opengl = installed("AppleMetalOpenGLRenderer") && installed("reims-graphics");
  }
#endif
  if (ok && tuxintosh::h264::requested(std::getenv("TUX_NATIVE_H264"))) {
    const bool eligible = identity::mac() && !kept_from("VTEncoderXPCService") &&
                          !kept_from("VTDecoderXPCService");
    const bool caps = eligible && tuxintosh::h264::supports(
        g_info.data(), g_info.size(), g_record.device_info_size, g_record.video_caps_size);
    const bool prepared = eligible && tuxintosh::h264::prepared(path::root());
    g_native_video = prepared;
    g_native_h264 = caps && prepared;
    logf("ikernel: native H.264 registration: %s",
         !eligible ? "guest or service excluded" : !caps ? "compatible host caps unavailable" :
         !prepared ? "driver or preferences unavailable" : "enabled");
  }
  return ok;
}

bool present() { return g_present; }
bool native_opengl() { return g_native_opengl && g_present && !g_host.empty(); }
bool native_h264() { return g_native_h264 && g_present && !g_host.empty(); }
bool native_video_driver() { return g_native_video && g_present && !g_host.empty(); }
// Tuxintosh: allow the display pipe only when the Vulkan host is online.
void enable_glass() { g_glass = g_present && !g_host.empty(); }
bool glass() { return g_glass; }

// Tuxintosh: Reims RgfxDeviceInfo v3 (reims_graphics_wire.h). The Vulkan
// provider fills sizes[0] with device-local heap bytes on discrete GPUs.
// On unified GPUs this is a working-set budget, not dedicated video RAM.
std::string display_model(uint32_t& vram_mib) {
  vram_mib = 0;
  constexpr size_t working_set = 0x138, unified = 0x43c, integrated = 0x453;
  constexpr size_t name_at = kDeviceInfoRowAlignmentAt + sizeof(uint32_t);
  constexpr size_t name_capacity = 256;
  const size_t size = g_record.device_info_size;  // exclude optional video capabilities
  if (!g_glass || g_host.empty() || size < name_at || size > g_info.size()) return {};
  uint32_t version, length;
  memcpy(&version, g_info.data(), sizeof version);
  memcpy(&length, g_info.data() + 4, sizeof length);
  if (version != kDeviceInfoVersion || length > name_capacity || length > size - name_at) return {};
  if (!g_info[unified] && !g_info[integrated]) {
    uint64_t bytes;
    memcpy(&bytes, g_info.data() + working_set, sizeof bytes);
    if ((bytes >> 20) <= INT32_MAX) vram_mib = static_cast<uint32_t>(bytes >> 20);
  }
  const char* name = reinterpret_cast<const char*>(g_info.data() + name_at);
  size_t used = strnlen(name, length);
  for (size_t i = 0; i < used; ++i)
    if (static_cast<unsigned char>(name[i]) < 0x20 || name[i] == 0x7f) return {};
  return std::string(name, used);
}
bool compositor() {
  // Tuxintosh: the display pipe belongs to the system compositor.
  const char* base = strrchr(g_exe_path, '/');
  return g_glass && base && !strcmp(base + 1, "WindowServer");
}

uint32_t surface_row_alignment() { return g_surface_rows; }

void keep_from(const char* program) {
  if (g_nkept < kMaxKept) snprintf(g_kept[g_nkept++], sizeof g_kept[0], "%s", program);
}

bool kept_from(const char* program) {
  for (int i = 0; i < g_nkept; ++i)
    if (strcmp(g_kept[i], program) == 0) return true;
  return false;
}

bool kept_from_here() {
  const char* base = strrchr(g_exe_path, '/');
  const char* name = base ? base + 1 : g_exe_path;
  for (int i = 0; i < g_nkept; ++i) {
    const size_t len = strlen(g_kept[i]);
    if (len > 1 && g_kept[i][0] == '/' && g_kept[i][len - 1] == '/') {
      if (strncmp(g_exe_path, g_kept[i], len) == 0) return true;
    } else if (strcmp(g_kept[i], name) == 0) {
      return true;
    }
  }
  return false;
}

int32_t open(uint32_t type) {
  if (!g_present) return kIOReturnUnsupported;
  if (type == kRgfxClient) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_opens++;
    return 0;
  }
  if ((type & 0xffff) == kIOGPUDeviceClient || (type & 0xffff) == 5) return 0;
  return kIOReturnUnsupported;
}

void close(uint32_t type) {
  if (type != kRgfxClient) return;
  std::lock_guard<std::mutex> hold(g_lock);
  if (g_opens > 0) g_opens--;
  if (!g_host.empty()) {
    // The process's connections share its one client at the host, which the last ends.
    if (g_opens > 0) return;
    end_client();
    if (g_window) vm::release(g_window, g_record.region_size);
    g_window = 0;
    return;
  }
  if (g_slot < 0) return;
  give_back();
  if (g_window) vm::release(g_window, g_record.region_size);
  g_window = 0;
  g_closes.fetch_add(1);
  shm::wake_all(&g_closes);
}

void reset() {
  std::lock_guard<std::mutex> hold(g_lock);
  g_opens = 0;
  g_window = 0;  // vm::reset dropped it
  if (!g_host.empty()) {
    end_client();
    return;
  }
  give_back();
}

void reset_after_fork() {
  // The parent's client is the parent's: its connections are only closed here, which ends
  // nothing while the parent holds them, and its window's range is free again.
  new (&g_lock) std::mutex();
  new (&g_plain_lock) std::mutex();
  new (&g_ram_lock) std::mutex();
  // Tuxintosh: this runs before spawn file actions. Do not defer closing
  // these sockets until their low numbers might belong to the new image.
  for (int fd : g_plain) ::close(fd);
  g_plain.clear();
  g_plain_pid = getpid();
  reset_reads();
  if (g_display_fd >= 0) ::close(g_display_fd);
  g_display_fd = -1;
  if (g_ram_fd < kPrivateFd) {
    if (same_ram(g_ram_fd)) ::close(g_ram_fd);
    g_ram_fd = -1;
    g_ram_size = 0;
  }
  if (g_host.empty()) {
    g_slot = -1;  // the parent's, by its pid in the table
  } else {
    for (int fd : g_idle) ::close(fd);
    for (int fd : g_busy) ::close(fd);
    g_idle.clear();
    g_busy.clear();
    if (g_region_fd >= 0) ::close(g_region_fd);
    g_region_fd = -1;
    g_client = g_key = 0;
    g_blocks.clear();
  }
  if (g_window) vm::release(g_window, g_record.region_size);
  g_window = 0;
  g_opens = 0;
}

int32_t method(uint32_t type, uint32_t selector, const std::vector<uint64_t>& in,
               const std::string& struct_in, uint64_t struct_out_max, std::vector<uint64_t>& out,
               std::vector<uint8_t>& struct_out) {
  struct_out.clear();
  if (!g_present) return kIOReturnUnsupported;

  if (type != kRgfxClient) {
    // The IOGPU base's device client.
    if (!in.empty() || !out.empty() || !struct_in.empty()) return kIOReturnUnsupported;
    if (selector == kIOGPUSelDeviceInfo && struct_out_max == kIOGPUDeviceInfoSize) {
      // All zero: its u32 at 0x14 counts a table the base reads, and this device has none.
      struct_out.assign(kIOGPUDeviceInfoSize, 0);
      return 0;
    }
    if (selector == kIOGPUSelConfig && struct_out_max == kIOGPUConfigSize) {
      // No memory of the GPU's own (0x10); the shared memory is the region's.
      struct_out.assign(kIOGPUConfigSize, 0);
      memcpy(struct_out.data() + kIOGPUConfigSharedMemory, &g_record.region_size, 8);
      return 0;
    }
    return kIOReturnUnsupported;
  }

  if (!g_host.empty()) {
    {
      std::lock_guard<std::mutex> hold(g_lock);
      if (g_opens == 0) return kIOReturnNotOpen;
    }
    if (!log_on(Log::kFrames)) return host_method(selector, in, struct_in, struct_out_max, out, struct_out);
    // --log frames: once a second while this process calls, how many calls of the bundle's
    // went to the host and how long they took from here (the wait for completions apart: it
    // is a thread's sleep), with the object creates and destroys (selector 0x105) named.
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    const int32_t r = host_method(selector, in, struct_in, struct_out_max, out, struct_out);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const uint64_t us = static_cast<uint64_t>((t1.tv_sec - t0.tv_sec) * 1000000ll + (t1.tv_nsec - t0.tv_nsec) / 1000);
    static std::mutex note_lock;
    static uint64_t since_us = 0, calls = 0, calls_us = 0, submits = 0, submits_us = 0, longest_us = 0;
    std::lock_guard<std::mutex> hold(note_lock);
    const uint64_t now_us = static_cast<uint64_t>(t1.tv_sec) * 1000000ull + static_cast<uint64_t>(t1.tv_nsec) / 1000;
    if (selector != 0x107) {
      if (!since_us) since_us = now_us;
      ++calls, calls_us += us;
      if (selector == 0x105) ++submits, submits_us += us;
      if (us > longest_us) longest_us = us;
      if (now_us - since_us >= 1000000) {
        logf("gpu calls: %llu in %llu ms took %.1f ms (longest %.1f); of them %llu creates and destroys, %.1f ms",
             (unsigned long long)calls, (unsigned long long)((now_us - since_us) / 1000), calls_us / 1e3,
             longest_us / 1e3, (unsigned long long)submits, submits_us / 1e3);
        since_us = now_us, calls = calls_us = submits = submits_us = longest_us = 0;
      }
    }
    return r;
  }

  switch (selector) {
    case kRgfxSelFeatures:
      // The device's feature word, the kext's own (none of its optional calls are here),
      // and the selector map these numbers are of.
      if (!in.empty() || out.size() != 3) return kIOReturnBadArgument;
      out[0] = (g_record.features & kRgfxFeaturesUnasked) | (g_record.taken & ~kRgfxFeaturesUnasked);
      out[1] = 0;
      out[2] = kRgfxSelectorMap;
      return 0;
    case kRgfxSelDeviceInfo:
      // The device info alone, or with the video caps after it, at its exact size.
      if (!in.empty() || !struct_in.empty()) return kIOReturnBadArgument;
      if (struct_out_max != g_record.device_info_size && struct_out_max != g_info.size())
        return kIOReturnBadArgument;
      struct_out.assign(g_info.begin(), g_info.begin() + static_cast<ptrdiff_t>(struct_out_max));
      return 0;
    case kRgfxSelOpenContext: {
      // The context's number, its object-id and GPU-address bases, and its window: the
      // range of this process where its parts of the region lie, nothing of it mapped yet.
      // Five outputs: a client that asks for the span or a doorbell page reads a kext
      // feature this one does not offer.
      if (!in.empty() || out.size() != 5) return kIOReturnBadArgument;
      std::lock_guard<std::mutex> hold(g_lock);
      if (g_slot >= 0) return kIOReturnExclusiveAccess;
      int slot = -1;
      {
        shm::Hold table(g_table->lock);
        for (uint32_t i = 0; i < kContexts && slot < 0; ++i) {
          int32_t pid = g_table->holder[i];
          // A holder that is gone (killed, or ended without a close) left its slot.
          if (pid == 0 || (kill(pid, 0) != 0 && errno == ESRCH)) slot = static_cast<int>(i);
        }
        if (slot >= 0) g_table->holder[slot] = getpid();
      }
      if (slot < 0) return kIOReturnNoResources;
      g_slot = slot;
      const uint64_t hint = g_record.region_size > (2ull << 30) ? vm::kHeapRangeHi : vm::kAllocHint;
      g_window = vm::allocate(g_record.region_size, hint);
      if (!g_window) {
        give_back();
        return kIOReturnNoMemory;
      }
      const uint64_t number = static_cast<uint64_t>(slot) + 1;
      out[0] = number;
      out[1] = number << kRgfxContextObjIdShift;
      out[2] = kRgfxContextVaBase + static_cast<uint64_t>(slot) * kRgfxContextVaSpan;
      out[3] = g_window;
      out[4] = g_record.region_size;
      return 0;
    }
    case kRgfxSelWaitCompletions: {
      // Returns when the count of completions is no longer the one given. With no host
      // nothing completes, so only the context's close ends the wait.
      if (in.empty() || out.size() != 1) return kIOReturnBadArgument;
      uint32_t closes;
      {
        std::lock_guard<std::mutex> hold(g_lock);
        if (g_slot < 0) return kIOReturnNotOpen;
        closes = g_closes.load();
      }
      while (g_closes.load() == closes && !retiring_on_exec()) shm::wait(&g_closes, closes, -1);
      return kIOReturnNotOpen;
    }
    default:
      return kIOReturnUnsupported;
  }
}

// ---- shared events' ports ------------------------------------------------------------------------

uint64_t event_port_open() {
  if (g_host.empty()) return 0;
  tell_gone_ports();
  int fd = dial();
  if (fd < 0) return 0;
  uint64_t name = 0;
  if (plain_call(fd, gpulink::kEventPort, {}, &name) != 0) name = 0;
  ::close(fd);
  return name;
}

int32_t event_method(uint64_t name, uint32_t selector, const std::vector<uint64_t>& in,
                     std::vector<uint64_t>& out) {
  // reims-vgpu's kRgfxSharedEventMethodExport and kRgfxSharedEventMethodImport: the context,
  // the event's id and its listen queue's in; the device's status out, and the value for an
  // import.
  constexpr uint32_t kExport = 10, kImport = 11;
  if (g_host.empty()) return kIOReturnUnsupported;
  const bool exporting = selector == kExport;
  if ((!exporting && selector != kImport) || in.size() != 3 || out.size() != (exporting ? 1u : 2u))
    return kIOReturnUnsupported;
  {
    // The caller's context is its client's, which it has open.
    std::lock_guard<std::mutex> hold(g_lock);
    if (g_opens == 0) return kIOReturnBadArgument;
  }
  tell_gone_ports();
  std::vector<uint8_t> none;
  return host_method(0, {name, in[0], in[1], in[2]}, std::string(), 0, out, none,
                     exporting ? gpulink::kEventExport : gpulink::kEventImport);
}

void event_port_gone(uint64_t name) {
  if (!g_gone) return;
  shm::Hold hold(g_gone->lock);
  if (g_gone->count < sizeof g_gone->names / sizeof g_gone->names[0]) g_gone->names[g_gone->count++] = name;
}

namespace {
int32_t display_call(gpulink::Op op, std::initializer_list<uint64_t> in, uint64_t* out0 = nullptr) {
  if (g_host.empty()) return kIOReturnUnsupported;
  if (g_display_fd < 0) g_display_fd = dial();
  if (g_display_fd < 0) return kIOReturnNotReady;
  const int32_t r = plain_call(g_display_fd, op, in, out0);
  if (r == kIOReturnNotReady) {  // no answer, or the port names no event
    ::close(g_display_fd);
    g_display_fd = -1;
  }
  return r;
}
}  // namespace

bool event_wait(uint64_t name, uint64_t value, uint32_t timeout_ms) {
  return display_call(gpulink::kEventWait, {name, value, timeout_ms}) == 0;
}

void event_signal(uint64_t name, uint64_t value) { display_call(gpulink::kEventSignal, {name, value}); }

bool present_surface(uint32_t surface, bool* copied, uint64_t since_ns, uint64_t period_ns) {
  uint64_t out = 0;
  const bool shown = display_call(gpulink::kPresent, {surface, since_ns, period_ns}, &out) == 0;
  if (copied) *copied = shown && out == 1;
  return shown;
}

namespace {
// Tuxintosh: these two anonymous requests carry no structures or file
// descriptors. Keep every attached client, including its completion wait,
// on the original blocking exchange. No retry after uncertain submission.
int32_t bounded_surface_call(int fd, gpulink::Op op, std::initializer_list<uint64_t> in,
                             int timeout_ms, bool* pending) {
  const auto deadline = PacketClock::now() + std::chrono::milliseconds(timeout_ms);
  gpulink::Request request{};
  request.magic = gpulink::kMagic;
  request.op = op;
  for (uint64_t value : in) request.in[request.scalars_in++] = value;
  if (send(fd, &request, sizeof request, MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof request)
    return kIOReturnNotReady;
  *pending = true;
  gpulink::Reply reply{};
  for (;;) {
    if (!wait_packet(fd, deadline)) return kIOReturnNotReady;
    const ssize_t n = recv(fd, &reply, sizeof reply, MSG_TRUNC | MSG_DONTWAIT);
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
    *pending = false;
    if (n != sizeof reply || reply.struct_out_size || reply.scalars_out) return kIOReturnNotReady;
    return reply.result;
  }
}

// g_plain_lock held. One stalled surface must not occupy both slots.
// Do not touch replies that still have a waiting reader.
ScanoutLease* scanout_slot(uint32_t surface, unsigned head) {
  if (head >= 2) return nullptr;
  ScanoutLease* free = nullptr;
  bool blocked = false;
  for (auto& r : g_reads[head]) {
    if (r.busy) {
      blocked |= r.surface == surface;
      continue;
    }
    if (r.fd >= 0) {
      char ignored;
      if (recv(r.fd, &ignored, 1, MSG_DONTWAIT | MSG_TRUNC) < 0 &&
          (errno == EAGAIN || errno == EINTR)) {
        blocked |= r.surface == surface;
        continue;
      }
      ::close(r.fd);
      r = {};
    }
    free = &r;
  }
  return blocked ? nullptr : free;
}

int32_t any_call(gpulink::Op op, std::initializer_list<uint64_t> in, int timeout_ms = 0,
                 unsigned head = 0) {
  const bool scanout = timeout_ms && op == gpulink::kSurfaceLock;
  ScanoutLease* lease = nullptr;
  if (g_host.empty()) return kIOReturnUnsupported;
  int fd = -1;
  {
    std::lock_guard<std::mutex> hold(g_plain_lock);
    if (g_plain_pid != getpid()) {
      for (int old : g_plain) ::close(old);
      g_plain.clear();
      g_plain_pid = getpid();
      reset_reads();
    }
    if (scanout) {
      lease = scanout_slot(static_cast<uint32_t>(*in.begin()), head);
      if (!lease) return kIOReturnNotReady;
    }
    if (!g_plain.empty()) {
      fd = g_plain.back();
      g_plain.pop_back();
    }
    if (lease) {
      if (fd < 0) fd = dial(true);
      if (fd < 0) return kIOReturnNotReady;
      *lease = {fd, static_cast<uint32_t>(*in.begin()), true};
    }
  }
  if (fd < 0) fd = dial(timeout_ms != 0);
  bool pending = false;
  const int32_t r = fd < 0 ? kIOReturnNotReady
                    : timeout_ms ? bounded_surface_call(fd, op, in, timeout_ms, &pending)
                                 : plain_call(fd, op, in);
  std::lock_guard<std::mutex> hold(g_plain_lock);
  if (lease) {
    if (pending) {
      lease->fd = prefer_private(fd);
      lease->busy = false;
      return kIOReturnNotReady;
    }
    *lease = {};
  }
  if (r == kIOReturnNotReady) {
    if (fd >= 0) ::close(fd);
    return r;
  }
  if (g_plain_pid == getpid() && g_plain.size() < 4) g_plain.push_back(fd);
  else ::close(fd);
  return r;
}

}  // namespace

bool surface_ram(int* fd, uint64_t* size) {
  if (g_host.empty()) return false;
  std::lock_guard<std::mutex> hold(g_ram_lock);
  // Tuxintosh: never mmap or punch holes through a borrowed descriptor.
  // Pin the file before checking its identity. A file action that replaces
  // the cache slot cannot redirect the operation to another file.
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (g_ram_fd == -2) return false;
    if (g_ram_fd == -1) {
      const int link = dial(true);
      if (link < 0) return false;
      gpulink::Request rq{};
      rq.magic = gpulink::kMagic;
      rq.op = gpulink::kSurfaceRam;
      gpulink::Reply rp{};
      std::vector<uint8_t> bytes;
      int file = -1;
      const bool ok = exchange(link, rq, nullptr, rp, bytes, &file);
      ::close(link);
      struct stat st{};
      if (!ok || rp.result != 0 || file < 0 || rp.scalars_out != 1 ||
          fstat(file, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
          static_cast<uint64_t>(st.st_size) != rp.out[0]) {
        if (file >= 0) ::close(file);
        // A failed connection or a temporary shortage of fds is retryable.
        if (ok && rp.result == kIOReturnUnsupported) g_ram_fd = -2;
        return false;
      }
      g_ram_dev = st.st_dev;
      g_ram_ino = st.st_ino;
      g_ram_size = rp.out[0];
      g_ram_fd = prefer_private(file);
    }
    if (fd) {
      const int pinned = private_copy(g_ram_fd);
      if (pinned < 0 && errno != EBADF) return false;
      if (!same_ram(pinned)) {
        if (pinned >= 0) ::close(pinned);
        // The cached number may now be a guest file. Never close it.
        g_ram_fd = -1;
        g_ram_size = 0;
        continue;
      }
      *fd = pinned;
    }
    *size = g_ram_size;
    return true;
  }
  return false;
}

int32_t surface_lock(uint32_t id, bool read_only) {
  return any_call(gpulink::kSurfaceLock, {id, read_only ? 1u : 0u});
}

#ifdef __x86_64__
bool scanout_copy(uint32_t id, hostlink::GpuFrame& frame) {
  if (!id || g_host.empty() || (frame.slot != 0 && frame.slot != 2) ||
      frame.width < 320 || frame.width > 4095 || frame.height < 320 || frame.height > 4095)
    return false;
  int fd = -1;
  {
    std::lock_guard<std::mutex> hold(g_plain_lock);
    if (g_plain_pid == getpid() && !g_plain.empty()) {
      fd = g_plain.back();
      g_plain.pop_back();
    }
  }
  if (fd < 0) fd = dial(true);
  if (fd < 0) return false;
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = gpulink::kPanelCopy;
  rq.scalars_in = 4;
  rq.in[0] = id;
  rq.in[1] = frame.slot;
  rq.in[2] = frame.width;
  rq.in[3] = frame.height;
  rq.scalars_out = 3;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  int memory = -1;
  const bool answered = exchange(fd, rq, nullptr, rp, bytes, &memory);
  {
    std::lock_guard<std::mutex> hold(g_plain_lock);
    if (answered && g_plain_pid == getpid() && g_plain.size() < 4) g_plain.push_back(fd);
    else ::close(fd);
  }
  const uint64_t need = uint64_t(frame.width) * uint64_t(frame.height) * 4u;
  if (!answered || rp.result || memory < 0 || !bytes.empty() || rp.scalars_out != 3 ||
      rp.out[0] > (128u << 20) || rp.out[1] > rp.out[0] || rp.out[1] % 4 ||
      rp.out[0] - rp.out[1] < need || !rp.out[2]) {
    if (memory >= 0) ::close(memory);
    return false;
  }
  frame.fd = prefer_private(memory);
  frame.size = rp.out[0];
  frame.offset = rp.out[1];
  frame.serial = rp.out[2];
  return frame.fd >= 0;
}
#endif

// Tuxintosh: the pipe accepts two pending transactions and waits up to
// five seconds for progress. Keep a missed readback below that limit.
bool scanout_read(uint32_t id, unsigned head) {
  const int32_t result = any_call(gpulink::kSurfaceLock, {id, 1, 1}, 1000, head);
  if (result) {
    static std::atomic<unsigned> failures{0};
    if (failures.fetch_add(1, std::memory_order_relaxed) < 8)
      logf("ikernel: skipped GPU scanout, readback unavailable (%#x)", static_cast<unsigned>(result));
  }
  return result == 0;
}

// The host itself waits three seconds. On transport loss, the existing
// IOSurface retirement path quarantines the pages instead of reusing them.
bool surface_gone(uint32_t id) { return any_call(gpulink::kSurfaceGone, {id}, 3500) == 0; }
// Tuxintosh: the host only queries ownership. A missed response leaves the
// slot quarantined, so a later allocator can safely ask again.
bool surface_retired(uint32_t id) { return any_call(gpulink::kSurfaceGone, {id, 1}, 2) == 0; }

VideoCapsSummary video_caps() { return g_video_caps; }

}  // namespace idroid::gpu
