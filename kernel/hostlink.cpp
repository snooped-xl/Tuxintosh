// SPDX-License-Identifier: GPL-3.0-or-later

#include "signals.h"
#include "hostlink.h"
// Tuxintosh: optional BGRX updates on the desktop panel link.
#include "../link/panel_link.h"
#include "panel_damage.h"
#include "../link/panel_shared.h"
#include "panel_transport.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef __NR_pidfd_open
#define __NR_pidfd_open 434
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#ifdef __aarch64__
#include <arm_neon.h>
#endif
#include <ctime>
#include <vector>

#include "battery.h"
#include "log.h"
#include "shm.h"
#include "torch.h"

namespace idroid::hostlink {

static pid_t g_audio_owner = 0;  // the process that opened the speaker (audiomxd)
int g_port = kDefaultPort;
bool g_dual_panel = false;
bool g_unpaced = false;  // Tuxintosh: optional throughput measurements.
bool g_early_readback = false;
bool g_prepare_scanout = false;
int g_refresh_hz = kPanelDefaultHz;  // Tuxintosh: shared with the shell.

// Tuxintosh: copied before the first guest program. No truncation or
// fallback to a TCP listener when the caller requested a private endpoint.
static sockaddr_un g_speaker_address{};
bool set_speaker_socket(const char* path) {
  if (!path || *path != '/' || strlen(path) >= sizeof g_speaker_address.sun_path) return false;
  const char* leaf = strrchr(path, '/') + 1;
  if (!*leaf || leaf == path + 1 || !strcmp(leaf, ".") || !strcmp(leaf, "..")) return false;
  g_speaker_address.sun_family = AF_UNIX;
  memcpy(g_speaker_address.sun_path, path, strlen(path) + 1);
  return true;
}

// Tuxintosh: an absolute deadline avoids adding each sleep's overshoot to
// every subsequent frame. A signal does not move the deadline.
void PanelPacer::wait(int hz) {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const uint64_t now = static_cast<uint64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
  const uint64_t due = deadline(now, hz);
  if (due <= now) return;
  ts.tv_sec = static_cast<time_t>(due / 1000000000);
  ts.tv_nsec = static_cast<long>(due % 1000000000);
  while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
}

namespace {

constexpr uint32_t kPowerMagic = 0x57504449;  // 'IDPW'
constexpr uint32_t kTouchMagic = 0x43544449;  // 'IDTC'
constexpr uint32_t kKeyMagic = 0x594b4449;    // 'IDKY'
constexpr uint32_t kWheelMagic = 0x52434449;  // 'IDCR'
constexpr uint32_t kPointerMagic = 0x52504449;  // 'IDPR' (Tuxintosh): x, y (floats, 0..1), buttons
constexpr uint32_t kTimeMagic = 0x4d544449;   // 'IDTM'
constexpr uint32_t kNoPicturesMagic = 0x504e4449;  // 'IDNP'
constexpr uint32_t kSensorRateMagic = 0x52534449;  // 'IDSR'
constexpr uint32_t kSensorMagic = 0x4e534449;      // 'IDSN'
constexpr uint32_t kDeviceMotionMagic = 0x4d444449;  // 'IDDM'

pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
bool g_early_flip[2] = {};  // source of the latest change, under g_lock
uint32_t g_changes[2] = {};  // changed() calls (under g_lock)
uint32_t g_host_changes[2] = {};  // those of pictures the GPU's host shows itself (under g_lock)
std::atomic<bool (*)(Picture*, unsigned)> g_scanout_lock[2]{};
std::atomic<void (*)()> g_scanout_unlock[2]{};
bool g_power = true;
uint32_t g_sensor_us[kSensors + 1] = {};  // by Sensor: how often iOS wants its samples, 0 none (under g_lock)
#ifdef __x86_64__
// Only the first negotiated GPU connection may borrow the device slots.
// Neither a second panel nor a reconnect can retire a previous reader's work.
std::atomic<bool> g_gpu_claimed{false};
#endif
// A client of the panel link: the app that shows the panel, a tool beside it (tools/panel.py).
struct PanelClient {
  int fd;
  std::mutex wire{};
  panel_ipc::Sender shared{};
  std::atomic<uint32_t> right_epoch{0};
  bool gone = false;  // its connection ended (under g_lock)
  bool host_shown = true;  // it takes the pictures the GPU's host shows itself too (under g_lock)
  bool relative_query = false;  // Tuxintosh: reply from the sender thread, between frames
  bool bgrx = false;  // Tuxintosh: this connection requested native updates (under g_lock)
  bool dual = false;  // Only negotiated clients receive the right display.
#ifdef __x86_64__
  std::atomic<bool> gpu{false}, forceCpu{false};
  void disableGpu(bool refresh) {
    if (!gpu.exchange(false)) return;
    set_gpu_panel(false);
    // A renderer error can be the last event on a stationary desktop.
    // Request an ordinary frame even if no subsequent swap arrives.
    if (refresh) {
      forceCpu.store(true);
      changed(false, 0);
    }
  }
#endif
};
std::atomic<InputSink> g_sink{nullptr};
std::atomic<bool> g_started{false};

bool write_all(int fd, const void* p, size_t n) {
  const uint8_t* b = static_cast<const uint8_t*>(p);
  while (n) {
    ssize_t w = send(fd, b, n, MSG_NOSIGNAL);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return false;
    b += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

bool read_all(int fd, void* p, size_t n) {
  uint8_t* b = static_cast<uint8_t*>(p);
  while (n) {
    ssize_t r = recv(fd, b, n, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    b += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

// Reads the client's input until it closes the connection.
void* touch_main(void* arg) {
  PanelClient* client = static_cast<PanelClient*>(arg);
  const int fd = client->fd;
  uint8_t pkt[20];
  size_t have = 0;
  uint64_t at = 0;  // when the client's touches happened, as it last said
  while (true) {
    ssize_t r = recv(fd, pkt + have, sizeof pkt - have, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
    have += static_cast<size_t>(r);
    if (have < sizeof pkt) continue;
    have = 0;
    uint32_t magic, w[4];
    memcpy(&magic, pkt, 4);
    memcpy(w, pkt + 4, 16);
    Input in{};
    in.source = fd;
    if (magic == kTouchMagic) {
      in.kind = Input::kTouch;
      in.a = w[0];
      in.b = w[1];
      memcpy(&in.x, &w[2], 4);
      memcpy(&in.y, &w[3], 4);
      in.time_ns = at;
    } else if (magic == kTimeMagic) {
      memcpy(&at, &w[0], 8);
      continue;
    } else if (magic == kSensorMagic) {
      in.kind = Input::kSensor;
      in.a = w[0];
      memcpy(&in.x, &w[1], 4);
      memcpy(&in.y, &w[2], 4);
      memcpy(&in.z, &w[3], 4);
      in.time_ns = at;
    } else if (magic == kDeviceMotionMagic) {
      uint8_t rest[28];
      if (!read_all(fd, rest, sizeof rest)) break;
      in.kind = Input::kDeviceMotion;
      memcpy(in.motion, w, 16);
      memcpy(in.motion + 4, rest, 24);
      in.time_ns = at;
    } else if (magic == kKeyMagic) {
      in.kind = Input::kKey;
      in.a = w[0] << 16 | (w[1] & 0xffff);
      in.b = w[2];
    } else if (magic == kPointerMagic || magic == kPanelRelative) {
      in.kind = Input::kPointer;
      memcpy(&in.x, &w[0], 4);
      memcpy(&in.y, &w[1], 4);
      in.a = w[2];
      if (magic == kPanelRelative) {
        if (w[3] > 1 || (in.a & ~7u) || !(in.x >= -65535 && in.x <= 65535 &&
                                      in.y >= -65535 && in.y <= 65535)) continue;
        in.b = 1 + w[3];
      }
      in.time_ns = at;
    } else if (magic == kWheelMagic) {
      in.kind = Input::kWheel;
      memcpy(&in.y, &w[0], 4);
      memcpy(&in.x, &w[1], 4);
      in.time_ns = at;
    } else if (magic == kNoPicturesMagic) {
      pthread_mutex_lock(&g_lock);
      client->host_shown = w[0] == 0;
      pthread_mutex_unlock(&g_lock);
      continue;
#ifdef __x86_64__
    } else if (magic == kPanelBgrx) {
      // Tuxintosh: wake this sender even if the screen has not changed since its RGBA frame.
      if ((w[0] == panel_ipc::offer || w[0] == panel_ipc::pairOffer ||
           w[0] == panel_ipc::gpuOffer) && client->bgrx) {
        client->shared.connectOnce(fd, w + 1, client->dual, w[0] != panel_ipc::offer,
                                   w[0] == panel_ipc::gpuOffer);
      } else if (w[0] == panel_ipc::ready && !w[1] && !w[2] && !w[3]) {
        client->shared.accept();
        if (client->shared.peer.value >= 0 && !g_gpu_claimed.exchange(true)) {
          set_gpu_panel(true);
          client->gpu.store(true);
        }
      } else if (w[0] == panel_ipc::gpuRelease) {
        if (w[3]) client->disableGpu(true);
        else if (client->gpu.load() && client->shared.releaseGpu(w[1], w[2]))
          release_gpu_slot(w[1]);
      } else if (w[0] == panel_ipc::consumed && !w[3]) {
        client->shared.release(w[1], w[2]);
      } else if (!w[0] && w[1] == kPanelRelative && !w[2] && !w[3]) {
        pthread_mutex_lock(&g_lock);
        client->relative_query = true;
        pthread_cond_broadcast(&g_cond);
        pthread_mutex_unlock(&g_lock);
      } else if (w[0] == 1 && (!w[1] || w[1] == kPanelBgrx2) && !w[2] && !w[3]) {
        pthread_mutex_lock(&g_lock);
        client->bgrx = true;
        const bool dual = g_dual_panel && w[1] == kPanelBgrx2;
        if (dual != client->dual) ++client->right_epoch;
        client->dual = dual;
        pthread_cond_broadcast(&g_cond);
        pthread_mutex_unlock(&g_lock);
      }
      continue;
#endif
    } else {
      break;
    }
    if (InputSink sink = g_sink.load()) sink(in);
  }
  Input ended{};
  ended.kind = Input::kDisconnected;
  ended.source = fd;
  if (InputSink sink = g_sink.load()) sink(ended);
  pthread_mutex_lock(&g_lock);
  client->gone = true;
  pthread_cond_broadcast(&g_cond);
  pthread_mutex_unlock(&g_lock);
  // A stalled peer may have stopped reading in the middle of a frame.
  // Release a blocked writer before the control thread joins the workers.
  shutdown(fd, SHUT_RDWR);
  return nullptr;
}

// Tuxintosh: the caller holds the scanout for either path. The original RGBA path
// remains available to older clients and for floating-point scanouts.
uint64_t scan(const Picture& p, std::vector<uint8_t>* out) {
  out->resize(static_cast<size_t>(p.width) * p.height * 4);
  uint8_t* d = out->data();
  constexpr uint64_t kPrime = 0x100000001b3ull;
  uint64_t h0 = 0xcbf29ce484222325ull ^ (static_cast<uint64_t>(p.width) << 32 | p.height);
  uint64_t h1 = 0x9e3779b97f4a7c15ull ^ h0;
  uint64_t h2 = 0xbf58476d1ce4e5b9ull ^ h1;
  uint64_t h3 = 0x94d049bb133111ebull ^ h2;
#ifdef __aarch64__
  const uint8x16_t kSwiz = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15};
  const uint8x16_t kAlpha = {0, 0, 0, 0xff, 0, 0, 0, 0xff, 0, 0, 0, 0xff, 0, 0, 0, 0xff};
#endif
  for (uint32_t y = 0; y < p.height; ++y) {
    const uint8_t* s = p.pixels + y * p.bytes_per_row;
    if (p.rgba16f) {
      for (uint32_t x = 0; x < p.width; ++x, s += 8, d += 4) {
        __fp16 ch[4];
        memcpy(ch, s, sizeof ch);
        for (int c = 0; c < 3; ++c) {
          float v = ch[c];
          d[c] = v > 0 ? (v >= 1 ? 255 : static_cast<uint8_t>(v * 255 + 0.5f)) : 0;
        }
        d[3] = 0xff;
        uint32_t px;
        memcpy(&px, d, 4);
        h0 = (h0 ^ px) * kPrime;
      }
      continue;
    }
    uint32_t x = 0;
#ifdef __aarch64__
    for (; x + 16 <= p.width; x += 16, s += 64, d += 64) {
      uint8x16_t v0 = vld1q_u8(s);
      uint8x16_t v1 = vld1q_u8(s + 16);
      uint8x16_t v2 = vld1q_u8(s + 32);
      uint8x16_t v3 = vld1q_u8(s + 48);
      vst1q_u8(d, vorrq_u8(vqtbl1q_u8(v0, kSwiz), kAlpha));
      vst1q_u8(d + 16, vorrq_u8(vqtbl1q_u8(v1, kSwiz), kAlpha));
      vst1q_u8(d + 32, vorrq_u8(vqtbl1q_u8(v2, kSwiz), kAlpha));
      vst1q_u8(d + 48, vorrq_u8(vqtbl1q_u8(v3, kSwiz), kAlpha));
      uint64x2_t q0 = veorq_u64(vreinterpretq_u64_u8(v0), vreinterpretq_u64_u8(v2));
      uint64x2_t q1 = veorq_u64(vreinterpretq_u64_u8(v1), vreinterpretq_u64_u8(v3));
      h0 = (h0 ^ vgetq_lane_u64(q0, 0)) * kPrime;
      h1 = (h1 ^ vgetq_lane_u64(q0, 1)) * kPrime;
      h2 = (h2 ^ vgetq_lane_u64(q1, 0)) * kPrime;
      h3 = (h3 ^ vgetq_lane_u64(q1, 1)) * kPrime;
    }
#endif
    for (; x < p.width; ++x, s += 4, d += 4) {
      uint32_t px;
      memcpy(&px, s, 4);
      h0 = (h0 ^ px) * kPrime;
      d[0] = s[2];
      d[1] = s[1];
      d[2] = s[0];
      d[3] = 0xff;
    }
  }
  uint64_t hash = h0 ^ (h1 * 0x9e3779b97f4a7c15ull) ^ (h2 * 0xbf58476d1ce4e5b9ull) ^ (h3 * 0x94d049bb133111ebull);
  return hash ? hash : 1;
}

// A display owns its worker, snapshot and one outstanding read. No queue of
// pictures can build up. Only a complete wire packet takes the client mutex.
struct PanelSender {
  PanelClient& client;
  const unsigned head;
  pthread_t worker{};
  pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
  bool started = false, inline_only = false;

  // The dispatcher changes these under g_lock only when the worker is idle.
  bool busy = false, native = false;
  uint32_t seen, seen_host, epoch = 0;
  unsigned failures = 0;
  PanelDamage damage;
  std::vector<uint8_t> out;
  uint64_t sent_hash = 0;

  PanelSender(PanelClient& c, unsigned index)
      : client(c), head(index), seen(g_changes[index] - 1), seen_host(g_host_changes[index]) {}

  bool pending() const {
    return !busy && (!head || client.dual) &&
        (seen != g_changes[head] || native != client.bgrx ||
         (head && epoch != client.right_epoch) || failures);
  }

  // A native client can take a newly paced flip straight away. Retries,
  // renegotiations and ordinary framebuffer changes still use the sender clock.
  bool needsPacing() const {
    if (!pending()) return false;
    if (!client.bgrx || failures) return true;
    const bool fresh_flip = seen != g_changes[head] && g_early_flip[head];
    return !g_unpaced && !fresh_flip;
  }

  // Called under g_lock. Leave changes arriving during readback for
  // the next dispatch, even after a failure.
  bool schedule() {
    if (!pending()) return false;
    const uint32_t changes = g_changes[head] - seen;
    const uint32_t host_changes = g_host_changes[head] - seen_host;
    const bool reset = native != client.bgrx || (head && epoch != client.right_epoch);
    native = client.bgrx;
    epoch = client.right_epoch;
    seen = g_changes[head];
    seen_host = g_host_changes[head];
    if (reset) {
      damage.reset();
      sent_hash = 0;
    }
    if (reset || (changes && (client.host_shown || changes != host_changes))) failures = 0;
    else if (!failures) return false;
    busy = true;
    if (!started && !inline_only) {
      started = create_host_thread(&worker, nullptr, run, this) == 0;
      inline_only = !started;  // Resource pressure: retain the original synchronous path.
    }
    if (started) pthread_cond_signal(&wake);
    return inline_only;
  }

  bool alternate = false;
  uint32_t sizedWidth = 0, sizedHeight = 0;  // Last complete native primary picture size.
  enum Result { Done, Missed, Disconnected };
  Result capture() {
#ifdef __x86_64__
    if (!head && client.forceCpu.exchange(false)) {
      damage.reset();
      sent_hash = 0;
    }
    if (!head && native && sizedWidth && sizedHeight && client.gpu.load()) {
      GpuFrame frame;
      if (take_gpu_frame(&frame)) {
        panel_ipc::FD fd;
        fd.reset(frame.fd);
        if (frame.width == sizedWidth && frame.height == sizedHeight) {
          // The CPU snapshot predates this frame. Even if the next CPU
          // pixels compare equal, the receiver needs a complete upload.
          damage.reset();
          sent_hash = 0;
          const panel_ipc::GpuInfo info{frame.slot, seen, frame.size, frame.offset, frame.serial};
          if (client.gpu.load() && client.shared.sendGpu(info, fd.value, frame.width, frame.height)) {
            const uint32_t hdr[4] = {panel_ipc::gpuFrame, frame.width, frame.height, seen};
            std::lock_guard<std::mutex> write(client.wire);
            return write_all(client.fd, hdr, sizeof hdr) ? Done : Disconnected;
          }
          // No TCP header was written. Retire this transport and serve the
          // very same change over the normal path below.
          client.disableGpu(false);
        } else {
          // Resolution changed: release unused slot and fall back to CPU so Qt
          // updates its panel geometry before the next GPU frame arrives.
          release_gpu_slot(frame.slot);
        }
      }
    }
#endif
    auto lock = g_scanout_lock[head].load();
    auto unlock = g_scanout_unlock[head].load();
    Picture p;
    if (!lock || !unlock) return Done;
    if (!lock(&p, head)) return Missed;
    if (native && !p.rgba16f) {
      // Prefer the last slot for sparse damage. While Qt retains that
      // image, use the other slot or fall back to the ordinary transfer.
      unsigned index = head + (alternate ? 2 : 0);
      auto* slot = client.shared.buffer(index);
      if (!slot) slot = client.shared.buffer(index ^= 2);
      const bool changed = damage.capture(p, slot, panel_ipc::capacity);
      unlock();
      if (!changed) return Done;
      sizedWidth = p.width;
      sizedHeight = p.height;
      sent_hash = 0;
      uint32_t update[8] = {head ? kPanelBgrx2 : kPanelBgrx, p.width, p.height, seen,
                                  damage.x, damage.y, damage.width, damage.height};
      const auto rows = damage.rows(out);
      std::lock_guard<std::mutex> write(client.wire);
      if (head && epoch != client.right_epoch) return Done;
      if (damage.isExternal()){
        alternate = index >= 2;
        client.shared.hold(index, seen);
        update[0] = alternate ? (head ? panel_ipc::secondaryAlt : panel_ipc::primaryAlt)
                              : (head ? panel_ipc::secondary : panel_ipc::primary);
        return write_all(client.fd, update, sizeof update) ? Done : Disconnected;
      }
      return sendPanelFrame(client.fd, update, sizeof update, rows.pixels, size_t{damage.width} * 4,
                            rows.stride, damage.height) ? Done : Disconnected;
    }
    const uint64_t hash = scan(p, &out);
    unlock();
    sizedWidth = sizedHeight = 0;
    if (hash == sent_hash) return Done;
    damage.reset();
    sent_hash = hash;
    const uint32_t hdr[4] = {head ? kPanelFrame2 : kPanelFrame, p.width, p.height, seen};
    std::lock_guard<std::mutex> write(client.wire);
    if (head && epoch != client.right_epoch) return Done;
    return sendPanelFrame(client.fd, hdr, sizeof hdr, out.data(), out.size(), out.size(), 1)
               ? Done : Disconnected;
  }

  void deliver() {
    const Result result = capture();
    pthread_mutex_lock(&g_lock);
    busy = false;
    if (result == Disconnected) client.gone = true;
    // The final static frame deserves another chance even without a new
    // change notification. Never poll a dead surface indefinitely.
    failures = result == Missed && failures < 3 ? failures + 1 : 0;
    if (client.gone || pending()) pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);
  }

  static void* run(void* arg) {
    auto& s = *static_cast<PanelSender*>(arg);
    for (;;) {
      pthread_mutex_lock(&g_lock);
      while (!s.busy && !s.client.gone) pthread_cond_wait(&s.wake, &g_lock);
      const bool stop = s.client.gone;
      pthread_mutex_unlock(&g_lock);
      if (stop) return nullptr;
      s.deliver();
    }
  }
};

// One client, on a thread of its own: it gets the picture as it is now, then every change of
// it. Each client's input goes to the one sink.
void* serve_client(void* arg) {
  PanelClient client{static_cast<int>(reinterpret_cast<intptr_t>(arg))};
  const int fd = client.fd;
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  pthread_mutex_lock(&g_lock);
  // A separate cursor per head avoids rereading the idle screen on every
  // mouse move. Negotiation and reconnect always send a complete first frame.
  PanelSender senders[2] = {{client, 0}, {client, 1}};
  pthread_mutex_unlock(&g_lock);
  pthread_t reader;
  if (create_host_thread(&reader, nullptr, touch_main, &client) != 0) {
    close(fd);
    return nullptr;
  }
  PanelPacer pacer;
  int sent_power = -1;
  uint32_t sent_sensor_us[kSensors + 1] = {};  // a new client samples nothing
  auto sensor_changed = [&]() {
    for (int s = 1; s <= kSensors; ++s)
      if (sent_sensor_us[s] != g_sensor_us[s]) return s;
    return 0;
  };
  while (true) {
    uint32_t hdr[4] = {};
    pthread_mutex_lock(&g_lock);
    while (!client.gone && !client.relative_query && !senders[0].pending() &&
           !senders[1].pending() && sent_power == g_power && !sensor_changed())
      pthread_cond_wait(&g_cond, &g_lock);
    const bool gone = client.gone;
    const bool requested = client.bgrx;
    const bool pace = senders[0].needsPacing() || senders[1].needsPacing();
    bool power_changed = !gone && sent_power != g_power;
    const bool relative_reply = !gone && !power_changed && client.relative_query;
    const int sensor = gone || power_changed || relative_reply ? 0 : sensor_changed();
    if (power_changed) {
      sent_power = g_power;
      hdr[0] = kPowerMagic;
      hdr[1] = g_power;
      hdr[2] = static_cast<uint32_t>(panelRefreshHz());  // Tuxintosh: guest timing.
#ifdef __x86_64__
      hdr[3] = kPanelBgrx;  // Tuxintosh: an offer only. A silent client still gets IDFB.
#endif
    } else if (relative_reply) {
      client.relative_query = false;
      hdr[0] = kPanelRelative;
      hdr[1] = 1;
      hdr[2] = 1;  // accept host-accelerated relative pointer deltas
    } else if (sensor) {
      sent_sensor_us[sensor] = g_sensor_us[sensor];
      hdr[0] = kSensorRateMagic;
      hdr[1] = static_cast<uint32_t>(sensor);
      hdr[2] = g_sensor_us[sensor];
    }
    if (gone || power_changed || relative_reply || sensor) {
      pthread_mutex_unlock(&g_lock);
      if (gone) break;
      std::lock_guard<std::mutex> write(client.wire);
      if (!write_all(fd, hdr, sizeof hdr)) break;
      continue;
    }
    // Share the pacing deadline, never the GPU wait. Even an uncapped
    // benchmark must pace retries when no new frames are arriving.
    if (pace) {
      pthread_mutex_unlock(&g_lock);
      pacer.wait(panelSendHz(requested));
      pthread_mutex_lock(&g_lock);
    }
    bool fallback[2]{};
    if (!client.gone) {
      for (auto& s : senders) fallback[s.head] = s.schedule();
    }
    pthread_mutex_unlock(&g_lock);
    for (auto& s : senders) if (fallback[s.head]) s.deliver();
  }
  pthread_mutex_lock(&g_lock);
  client.gone = true;
  for (auto& s : senders) pthread_cond_signal(&s.wake);
  pthread_mutex_unlock(&g_lock);
  shutdown(fd, SHUT_RDWR);
  pthread_join(reader, nullptr);
  for (auto& s : senders) {
    if (s.started) pthread_join(s.worker, nullptr);
    pthread_cond_destroy(&s.wake);
  }
#ifdef __x86_64__
  client.disableGpu(false);
#endif
  close(fd);
  return nullptr;
}

in_addr_t panel_bind_addr(const char** label) {
  const char* env = getenv("IDROID_PANEL_BIND");
  if (env && *env) {
    in_addr a{};
    if (inet_pton(AF_INET, env, &a) == 1) {
      if (label) *label = env;
      return a.s_addr;
    }
  }
  if (label) *label = "127.0.0.1";
  return htonl(INADDR_LOOPBACK);
}

void* listen_main(void*) {
  int ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  int one = 1;
  setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  const char* bind_label = "127.0.0.1";
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_port = htons(static_cast<uint16_t>(g_port));
  sa.sin_addr.s_addr = panel_bind_addr(&bind_label);
  if (ls < 0 || bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || listen(ls, 4) != 0) {
    // Another process has the panel (a second framebuffer client), or no network.
    logf("ikernel: panel link: cannot listen on %s:%d: errno %d", bind_label, g_port, errno);
    if (ls >= 0) close(ls);
    return nullptr;
  }
  logf("ikernel: panel link on %s:%d", bind_label, g_port);
  while (true) {
    int fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR) continue;
      break;
    }
    pthread_t thread;
    if (create_host_thread(&thread, nullptr, serve_client, reinterpret_cast<void*>(static_cast<intptr_t>(fd))) != 0) {
      close(fd);
      continue;
    }
    pthread_detach(thread);
  }
  close(ls);
  return nullptr;
}

// ---- the battery ----

constexpr uint32_t kBatteryMagic = 0x54424449;  // 'IDBT'
std::mutex g_battery_fds_lock;
int g_battery_listener = -1;
int g_battery_client = -1;

bool valid_battery_report(const battery::Report& r) {
  return r.percent >= 0 && r.percent <= 100 &&
         r.status >= 1 && r.status <= battery::kStatusFull &&
         r.plugged >= 0 && (r.present == 0 || r.present == 1) &&
         r.temperature >= -2731 && r.temperature <= 2000 &&
         r.voltage >= 0 && r.voltage <= 100000 &&
         r.current >= -100000 && r.current <= 100000 &&
         r.charge >= -1 && r.cycles >= -1;
}

// The fuel gauge's readings, from one client at a time, for as long as the system runs.
void* battery_main(void*) {
  const int ls = g_battery_listener;
  const uid_t uid = getuid();
  while (true) {
    pollfd ready{ls, POLLIN, 0};
    if (poll(&ready, 1, -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    int fd;
    {
      // The listener is nonblocking so fork only waits for the descriptor
      // to be recorded, never for a client to connect.
      std::lock_guard<std::mutex> hold(g_battery_fds_lock);
      fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno == EINTR || errno == EAGAIN) continue;
        break;
      }
      g_battery_client = fd;
    }
    ucred peer{};
    socklen_t len = sizeof peer;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 && peer.uid == uid) {
      uint8_t record[4 + sizeof(battery::Report)];
      size_t have = 0;
      while (true) {
        ssize_t r = recv(fd, record + have, sizeof record - have, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        have += static_cast<size_t>(r);
        if (have < sizeof record) continue;
        have = 0;
        uint32_t magic;
        memcpy(&magic, record, 4);
        if (magic != kBatteryMagic) break;
        battery::Report reading;
        memcpy(&reading, record + 4, sizeof reading);
        if (valid_battery_report(reading)) battery::report(reading);
      }
    }
    std::lock_guard<std::mutex> hold(g_battery_fds_lock);
    close(fd);
    g_battery_client = -1;
  }
  std::lock_guard<std::mutex> hold(g_battery_fds_lock);
  close(ls);
  g_battery_listener = -1;
  return nullptr;
}

// ---- the torch ----

std::mutex g_torch_fds_lock;
int g_torch_listener = -1;
int g_torch_client = -1;
int g_torch_wake = -1;
int g_torch_owner_pidfd = -1;
uint32_t g_torch_watch_start_gen = 0;
std::atomic<bool> g_torch_stop{false};

// Wakes torch_main whenever any guest process writes a new request to /dev/idroid-torch.
void* torch_cmd_watch(void* arg) {
  const int wake = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  auto* gen = torch::cmd_generation();
  uint32_t seen = g_torch_watch_start_gen;
  if (torch::desired(nullptr, nullptr, nullptr)) {
    const uint64_t one = 1;
    if (write(wake, &one, sizeof one) < 0 && errno == EBADF) return nullptr;
  }
  while (!g_torch_stop.load(std::memory_order_acquire)) {
    const uint32_t now = gen->load(std::memory_order_acquire);
    if (now != seen) {
      seen = now;
      const uint64_t one = 1;
      ssize_t w = write(wake, &one, sizeof one);
      if (w < 0 && errno == EBADF) break;
      continue;
    }
    shm::wait(gen, seen, -1);
  }
  return nullptr;
}

void* torch_main(void*) {
  TorchSession s;
  s.ls = g_torch_listener;
  s.wake = g_torch_wake;
  s.uid = static_cast<uint32_t>(getuid());
  s.self_host_pid = static_cast<int32_t>(getpid());
  s.send_desired();

  while (true) {
    const int polled_client = s.client;
    const int polled_owner_pidfd = s.owner_pidfd;
    const int32_t polled_owner_pid = s.watched_pid;
    pollfd fds[4] = {{s.ls, POLLIN, 0},
                     {s.wake, POLLIN, 0},
                     {polled_client, POLLIN, 0},
                     {polled_owner_pidfd, POLLIN, 0}};
    if (poll(fds, 4, -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (!s.handle_poll(fds[0].revents, fds[1].revents, fds[2].revents, fds[3].revents,
                       polled_client, polled_owner_pidfd, polled_owner_pid)) {
      break;
    }
  }
  s.shutdown();
  g_torch_stop.store(true, std::memory_order_release);
  torch::wake_cmd_watchers();
  std::lock_guard<std::mutex> hold(g_torch_fds_lock);
  close(s.ls);
  close(s.wake);
  g_torch_listener = g_torch_wake = -1;
  return nullptr;
}

// Binds and listens on a Unix stream socket in the app's private directory, cleaning up
// any stale socket left by a dead ikernel under an advisory lock.
int listen_unix(const char* path, const char* name) {
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (strlen(path) >= sizeof addr.sun_path) {
    logf("ikernel: %s link: socket path is too long", name);
    return -1;
  }
  strcpy(addr.sun_path, path);
  auto bound = [&](int fd) { return bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0; };
  // A socket left by an ikernel that is gone is in the way; anything else at the path (a
  // file, a socket that answers) stays. The app kills the last system just before it boots
  // this one, so a socket that answers gets a second to stop.
  struct stat st;
  auto stale = [&]() {
    if (lstat(path, &st) != 0 || !S_ISSOCK(st.st_mode)) return false;
    // Nonblocking: a listener whose backlog is full answers EAGAIN, and is not stale.
    for (int tries = 0; tries < 20; ++tries) {
      int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
      if (probe < 0) return false;
      const int r = connect(probe, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
      const int err = errno;
      close(probe);
      if (r != 0 && err != EAGAIN && err != EINPROGRESS) return err == ECONNREFUSED;
      usleep(50000);
    }
    return false;
  };
  // The socket it found stale is the one it removes: same device and inode.
  auto still_there = [&]() {
    struct stat now;
    return lstat(path, &now) == 0 && now.st_dev == st.st_dev && now.st_ino == st.st_ino;
  };
  // Two ikernels starting on the same path take turns from the stale check to listen(), so
  // neither removes the socket the other has just made. The lock file stays beside it.
  char lock_path[sizeof addr.sun_path + 8];
  snprintf(lock_path, sizeof lock_path, "%s.lock", path);
  const int lock = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (lock < 0 || flock(lock, LOCK_EX) != 0) {
    logf("ikernel: %s link: cannot lock %s: errno %d", name, lock_path, errno);
    if (lock >= 0) close(lock);
    return -1;
  }
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  bool ok = fd >= 0 && bound(fd);
  if (fd >= 0 && !ok && errno == EADDRINUSE && stale() && still_there() && unlink(path) == 0) ok = bound(fd);
  ok = ok && listen(fd, 1) == 0;
  const int listen_errno = errno;
  close(lock);  // closing it unlocks
  if (!ok) {
    logf("ikernel: %s link: cannot listen on %s: errno %d", name, path, listen_errno);
    if (fd >= 0) close(fd);
    return -1;
  }
  return fd;
}

// ---- the speaker ----

constexpr uint32_t kAudioMagic = 0x55414449;  // 'IDAU'

// Tuxintosh: the launcher creates a private per-boot directory. A driver
// service may restart in that same boot, leaving a stale socket. Never
// remove a non-socket, a different user's node or an active listener.
struct SpeakerSocket {
  int dir = -1;
  const char* leaf = nullptr;
  struct stat node{};
  bool locked = false, bound = false;

  bool same_node(const struct stat& original) const {
    struct stat current{};
    return fstatat(dir, leaf, &current, AT_SYMLINK_NOFOLLOW) == 0 &&
           current.st_dev == original.st_dev && current.st_ino == original.st_ino;
  }

  // Tuxintosh: release even a partially initialized endpoint before retrying.
  // Drop the lock after cleanup, including when a fork inherited the dir fd.
  void reset() {
    if (dir < 0) return;
    if (bound && same_node(node)) unlinkat(dir, leaf, 0);
    if (locked) flock(dir, LOCK_UN);
    close(dir);
    dir = -1;
    locked = bound = false;
  }
  ~SpeakerSocket() { reset(); }

  bool start(int fd) {
    const char* path = g_speaker_address.sun_path;
    leaf = strrchr(path, '/') + 1;
    std::string parent(path, static_cast<size_t>(leaf - path - 1));
    dir = open(parent.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    if (dir < 0) return false;
    struct stat st{};
    if (fstat(dir, &st) != 0) return false;
    if (st.st_uid != getuid() || (st.st_mode & 0077)) {
      errno = EACCES;
      return false;
    }
    // Serialize ownership of this launcher's directory across HAL restarts.
    if (flock(dir, LOCK_EX | LOCK_NB) != 0) return false;
    locked = true;
    const auto* address = reinterpret_cast<const sockaddr*>(&g_speaker_address);
    constexpr socklen_t size = sizeof g_speaker_address;
    if (bind(fd, address, size) != 0) {
      if (errno != EADDRINUSE || fstatat(dir, leaf, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
          !S_ISSOCK(st.st_mode) || st.st_uid != getuid()) return false;
      int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
      if (probe < 0) return false;
      bool stale = connect(probe, address, size) < 0 && errno == ECONNREFUSED;
      close(probe);
      if (!stale || !same_node(st)) { errno = EADDRINUSE; return false; }
      if (unlinkat(dir, leaf, 0) != 0 || bind(fd, address, size) != 0) return false;
    }
    bound = fstatat(dir, leaf, &node, AT_SYMLINK_NOFOLLOW) == 0 && S_ISSOCK(node.st_mode);
    return bound && fchmodat(dir, leaf, 0600, 0) == 0 && listen(fd, 1) == 0;
  }
};

// What the guest's driver writes to `in` (one record per write), out to the socket's
// client. Ends when the guest has closed the device.
void* audio_main(void* arg) {
  const int in = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  int ls = -1;
  // Tuxintosh: use only the selected transport.
  const bool local = g_speaker_address.sun_family == AF_UNIX;
  SpeakerSocket endpoint;
  if (!local && g_port > 0 && g_port < 65535) {
    ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    const char* bind_label = "127.0.0.1";
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(static_cast<uint16_t>(g_port + 1));
    // Tuxintosh: the desktop audio player is local, even if the user has
    // explicitly allowed a remote panel. Never expose the mix on the LAN.
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (ls < 0 || bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || listen(ls, 1) != 0) {
      logf("ikernel: audio link: cannot listen on %s:%d: errno %d", bind_label, g_port + 1, errno);
      if (ls >= 0) close(ls);
      ls = -1;
    } else {
      logf("ikernel: audio link on %s:%d", bind_label, g_port + 1);
    }
  }
  uint32_t format[4] = {};      // the driver's first record; format[0] == 0: not seen yet
  size_t may_lag = 0;           // bytes a client may be behind before it loses cycles (200 ms)
  int client = -1;
  bool client_has_format = false;
  std::vector<uint8_t> out;     // what the client's socket has not taken yet
  std::vector<uint8_t> record(1 << 16);
  auto drop_client = [&] {
    if (client >= 0) close(client);
    client = -1;
    out.clear();
  };
  // Tuxintosh: a new HAL may open the device before the previous one has
  // released the socket. Keep draining cycles and retain the format while
  // waiting. A monotonic deadline works even if the HAL never goes idle.
  auto now_ms = []() -> uint64_t {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
  };
  uint64_t next_attempt = 0;
  int retry_ms = 100;
  while (true) {
    int timeout = -1;
    if (local && ls < 0) {
      const uint64_t now = now_ms();
      if (now < next_attempt) {
        timeout = static_cast<int>(next_attempt - now);
      } else {
        int candidate = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (candidate >= 0 && endpoint.start(candidate)) {
          ls = candidate;
          next_attempt = 0;
          retry_ms = 100;
          logf("ikernel: audio link on private Unix socket");
        } else {
          const int error = errno;
          if (candidate >= 0) close(candidate);
          endpoint.reset();
          if (!next_attempt)
            logf("ikernel: audio link: private socket unavailable, errno %d, retrying", error);
          timeout = retry_ms;
          next_attempt = now_ms() + retry_ms;
          retry_ms = std::min(2 * retry_ms, 2000);
        }
      }
    }
    if (client >= 0 && !client_has_format && format[0]) {
      const uint8_t* f = reinterpret_cast<const uint8_t*>(format);
      out.insert(out.end(), f, f + sizeof format);
      client_has_format = true;
    }
    while (client >= 0 && !out.empty()) {
      ssize_t w = send(client, out.data(), out.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
      if (w > 0) {
        out.erase(out.begin(), out.begin() + w);
      } else if (w < 0 && errno == EINTR) {
        continue;
      } else {
        if (!(w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) drop_client();
        break;
      }
    }
    pollfd fds[3] = {{in, POLLIN, 0},
                     {ls, POLLIN, 0},
                     {client, static_cast<short>(POLLIN | (out.empty() ? 0 : POLLOUT)), 0}};
    if (poll(fds, 3, timeout) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (fds[2].revents & (POLLIN | POLLHUP | POLLERR)) {
      // A client sends nothing: this is its end of the connection closing.
      uint8_t byte;
      ssize_t r = recv(client, &byte, 1, MSG_DONTWAIT);
      if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) drop_client();
    }
    // Tuxintosh: rebuild just the failed listener. A connected client can
    // continue receiving the stream, as can the next one after rebind.
    if (local && (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL))) {
      if (!(fds[1].revents & POLLNVAL)) close(ls);
      ls = -1;
      endpoint.reset();
      next_attempt = now_ms() + retry_ms;
    } else if (fds[1].revents & POLLIN) {
      int fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd >= 0 && local) {
        // Tuxintosh: the launcher and audio server share the same Linux UID.
        ucred cred{};
        socklen_t size = sizeof cred;
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &size) != 0 ||
            size != sizeof cred || cred.uid != getuid()) {
          close(fd);
          fd = -1;
        }
      }
      if (fd >= 0) {  // the newcomer is the client
        drop_client();
        int one = 1;
        if (!local) setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        client = fd;
        client_has_format = false;
      }
    }
    if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
      ssize_t r = recv(in, record.data(), record.size(), MSG_DONTWAIT);
      if (r == 0) break;  // closed by the guest
      if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
        break;
      }
      if (!format[0]) {
        uint32_t f[4] = {};
        if (r == sizeof f) memcpy(f, record.data(), sizeof f);
        if (f[0] != kAudioMagic || !f[1] || !f[2] || !f[3]) {
          logf("ikernel: audio link: the device's first write is not a format");
          break;
        }
        memcpy(format, f, sizeof f);
        may_lag = static_cast<size_t>(f[1]) * f[2] * (f[3] / 8) / 5;
        logf("ikernel: speaker: %u Hz, %u channels, %u bits", f[1], f[2], f[3]);
      } else if (client >= 0 && client_has_format && out.size() <= may_lag) {
        out.insert(out.end(), record.data(), record.data() + r);
      }
    }
  }
  drop_client();
  if (ls >= 0) close(ls);
  close(in);
  return nullptr;
}

}  // namespace

int audio_open(bool cloexec) {
  g_audio_owner = getpid();  // the speaker's server: it, and no other, reports the volume
  // Records, so that a write is taken whole or not at all.
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0) return -1;
  fcntl(pair[1], F_SETFL, fcntl(pair[1], F_GETFL) | O_NONBLOCK);
  if (!cloexec) fcntl(pair[1], F_SETFD, 0);
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  int e = create_host_thread(&t, &attr, audio_main, reinterpret_cast<void*>(static_cast<intptr_t>(pair[0])));
  pthread_attr_destroy(&attr);
  if (e != 0) {
    close(pair[0]);
    close(pair[1]);
    errno = e;
    return -1;
  }
  return pair[1];
}

// ---- the speaker's volume ----

const char* g_volume_socket = nullptr;  // beside the root: the app connects there

std::mutex g_volume_fds_lock;
int g_volume_listener = -1;     // the link's listener, closed in forked children
bool g_volume_opening = false;  // the check and the bind are apart

void volume_before_fork() { g_volume_fds_lock.lock(); }

void volume_after_fork(bool child) {
  if (child && g_volume_listener >= 0) {
    close(g_volume_listener);
    g_volume_listener = -1;
  }
  g_volume_fds_lock.unlock();
}

// The guest's records, to the app that plays the sound: nothing comes back.
void* volume_main(void* arg) {
  const int in = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  int ls = -1;
  if (g_volume_socket) {
    ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (ls >= 0) {
      std::lock_guard<std::mutex> hold(g_volume_fds_lock);
      g_volume_listener = ls;
    }
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", g_volume_socket);
    // A socket an earlier boot left is replaced only if nothing answers at it.
    auto bind_here = [&]() {
      if (bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0) return listen(ls, 1) == 0;
      if (errno != EADDRINUSE) return false;
      // One process at a time: the check and the unlink would race otherwise.
      std::string lock_path = std::string(g_volume_socket) + ".lock";
      int lf = open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
      if (lf >= 0) flock(lf, LOCK_EX);
      bool taken = bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0;
      if (!taken && errno == EADDRINUSE) {
        struct stat st{};
        if (lstat(g_volume_socket, &st) == 0 && S_ISSOCK(st.st_mode)) {
          int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
          bool alive = probe >= 0 && connect(probe, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0;
          if (probe >= 0) close(probe);
          if (!alive) {  // a leftover, not a listener that serves the app
            unlink(g_volume_socket);
            taken = bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0;
          }
        }
      }
      if (taken) taken = listen(ls, 1) == 0;  // under the lock: another process waits for it
      if (lf >= 0) {
        flock(lf, LOCK_UN);
        close(lf);
      }
      return taken;
    };
    if (ls < 0 || !bind_here()) {
      logf("ikernel: volume link: cannot listen on %s: errno %d", g_volume_socket, errno);
      std::lock_guard<std::mutex> hold(g_volume_fds_lock);
      if (g_volume_listener == ls) g_volume_listener = -1;
      if (ls >= 0) close(ls);
      ls = -1;
    } else {
      std::lock_guard<std::mutex> hold(g_volume_fds_lock);
      g_volume_opening = false;
      logf("ikernel: volume link on %s", g_volume_socket);
    }
  }
  if (ls < 0) {
    std::lock_guard<std::mutex> hold(g_volume_fds_lock);
    g_volume_opening = false;  // no socket at all: the name is free again
  }
  int client = -1;
  int polled_client = -1;
  uint8_t record[8];
  uint8_t last[8];  // the guest's latest, for a client that comes
  bool have_last = false;
  uint8_t pending[8];  // what the app's socket could not take yet
  bool have_pending = false;
  uint8_t inrec[8];    // from the app, kept while it is partial
  int have_in = 0;
  while (true) {
    polled_client = client;
    pollfd fds[3] = {{in, POLLIN, 0}, {ls, POLLIN, 0},
                     {client, static_cast<short>(POLLIN | POLLHUP | POLLERR | (have_pending ? POLLOUT : 0)), 0}};
    if (poll(fds, 3, -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (ls >= 0 && (fds[1].revents & POLLIN)) {
      int fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd >= 0) {
        ucred peer{};
        socklen_t len = sizeof peer;
        // The app's user and no other: the socket is in the app's own directory.
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) != 0 || peer.uid != getuid()) {
          close(fd);
        } else {
          if (client >= 0) close(client);
          client = fd;
          have_pending = false;  // what the last client could not take is not this one's
          have_in = 0;
          fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
          // What iOS has now: a link that comes back must not wait for a change.
          if (have_last) send(client, last, sizeof last, MSG_DONTWAIT | MSG_NOSIGNAL);
        }
      }
    }
    if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
      ssize_t n = read(in, record, sizeof record);
      if (n == 0) break;  // the driver closed the device: nothing left to relay
      if (n < 0 && errno != EAGAIN && errno != EINTR) continue;
      if (n == static_cast<ssize_t>(sizeof record)) {
        uint32_t magic;
        memcpy(&magic, record, 4);
        if (magic == kVolumeMagic) {
          memcpy(last, record, sizeof last);
          have_last = true;
        }
        // Never wait on the app: a record it cannot take now is the app's to miss, not the
        // driver's to stall on.
        if (magic == kVolumeMagic) {
          if (send(client, record, sizeof record, MSG_DONTWAIT | MSG_NOSIGNAL) < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
              memcpy(pending, record, sizeof pending);  // sent when the socket takes it
              have_pending = true;
            } else {
              close(client);
              client = -1;
            }
          } else {
            have_pending = false;  // this one is newer than what waited
          }
        }
      }
    }
    if (client >= 0 && client == polled_client && (fds[2].revents & POLLIN)) {
      ssize_t n = recv(client, inrec + have_in, sizeof inrec - have_in, MSG_DONTWAIT);
      if (n > 0) {
        have_in += static_cast<int>(n);
        if (have_in == static_cast<int>(sizeof inrec)) {
          uint32_t magic;
          memcpy(&magic, inrec, 4);
          // A volume the phone set goes to the guest, which applies it to iOS's own.
          if (magic == kVolumeMagic) send(in, inrec, sizeof inrec, MSG_DONTWAIT | MSG_NOSIGNAL);
          have_in = 0;
        }
      } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        close(client);
        client = -1;
        have_in = 0;
      }
    }
    if (client >= 0 && client == polled_client && have_pending && (fds[2].revents & POLLOUT)) {
      if (send(client, pending, sizeof pending, MSG_DONTWAIT | MSG_NOSIGNAL) >= 0) have_pending = false;
    }
    if (client >= 0 && client == polled_client && (fds[2].revents & (POLLHUP | POLLERR))) {
      close(client);  // the client the poll looked at, not one taken since
      client = -1;
    }
  }
  if (client >= 0) close(client);
  {
    std::lock_guard<std::mutex> hold(g_volume_fds_lock);
    if (g_volume_listener == ls) g_volume_listener = -1;
    if (ls >= 0) close(ls);
  }
  close(in);
  return nullptr;
}

int volume_open(bool cloexec) {
  // The volume is the speaker's, and only the process that serves the speaker reports it: an
  // identity by what a process holds, not by a path a guest could put a file at.
  if (g_audio_owner == 0 || getpid() != g_audio_owner) {
    errno = EPERM;
    return -1;
  }
  {
    std::lock_guard<std::mutex> hold(g_volume_fds_lock);
    if (g_volume_listener >= 0 || g_volume_opening) {  // a second open would take the socket
      errno = EBUSY;
      return -1;
    }
    g_volume_opening = true;
  }
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0) {
    std::lock_guard<std::mutex> hold(g_volume_fds_lock);
    g_volume_opening = false;
    return -1;
  }
  fcntl(pair[1], F_SETFL, fcntl(pair[1], F_GETFL) | O_NONBLOCK);
  if (!cloexec) fcntl(pair[1], F_SETFD, 0);
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  int e = create_host_thread(&t, &attr, volume_main, reinterpret_cast<void*>(static_cast<intptr_t>(pair[0])));
  pthread_attr_destroy(&attr);
  if (e != 0) {
    close(pair[0]);
    close(pair[1]);
    {
      std::lock_guard<std::mutex> hold(g_volume_fds_lock);
      g_volume_opening = false;
    }
    errno = e;
    return -1;
  }
  return pair[1];
}

void start() {
  if (g_port <= 0 || g_started.exchange(true)) return;
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  create_host_thread(&t, &attr, listen_main, nullptr);
  pthread_attr_destroy(&attr);
}

bool serve_battery(const char* path) {
  int fd = listen_unix(path, "battery");
  if (fd < 0) return false;
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  g_battery_listener = fd;
  int err = create_host_thread(&t, &attr, battery_main, nullptr);
  pthread_attr_destroy(&attr);
  if (err != 0) {
    logf("ikernel: battery link: cannot start listener: errno %d", err);
    close(fd);
    g_battery_listener = -1;
    unlink(path);
    return false;
  }
  return true;
}

void battery_before_fork() { g_battery_fds_lock.lock(); }

void battery_after_fork(bool child) {
  if (child) {
    if (g_battery_client >= 0) close(g_battery_client);
    if (g_battery_listener >= 0) close(g_battery_listener);
    g_battery_client = g_battery_listener = -1;
  }
  g_battery_fds_lock.unlock();
}

bool serve_torch(const char* path) {
  int fd = listen_unix(path, "torch");
  if (fd < 0) return false;
  int wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (wake < 0) {
    logf("ikernel: torch link: cannot create eventfd: errno %d", errno);
    close(fd);
    unlink(path);
    return false;
  }
  g_torch_stop.store(false, std::memory_order_release);
  g_torch_watch_start_gen = torch::cmd_generation()->load(std::memory_order_acquire);
  g_torch_listener = fd;
  g_torch_wake = wake;
  pthread_t wt;
  int err = create_host_thread(&wt, nullptr, torch_cmd_watch, reinterpret_cast<void*>(static_cast<intptr_t>(wake)));
  if (err != 0) {
    logf("ikernel: torch link: cannot start watcher: errno %d", err);
    close(wake);
    close(fd);
    g_torch_listener = g_torch_wake = -1;
    unlink(path);
    return false;
  }
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  err = create_host_thread(&t, &attr, torch_main, nullptr);
  pthread_attr_destroy(&attr);
  if (err != 0) {
    logf("ikernel: torch link: cannot start listener: errno %d", err);
    g_torch_stop.store(true, std::memory_order_release);
    torch::wake_cmd_watchers();
    pthread_join(wt, nullptr);
    close(wake);
    close(fd);
    g_torch_listener = g_torch_wake = -1;
    unlink(path);
    return false;
  }
  torch::set_bridge_enabled();
  pthread_detach(wt);
  return true;
}

void TorchSession::clear_owner_watch() {
  if (owner_pidfd >= 0) {
    std::lock_guard<std::mutex> hold(g_torch_fds_lock);
    close(owner_pidfd);
    if (g_torch_owner_pidfd == owner_pidfd) g_torch_owner_pidfd = -1;
    owner_pidfd = -1;
  }
  watched_pid = 0;
}

// Tracks the owning guest process via pidfd so SIGKILL turns the LED off even before the
// parent reaps the child. Returns false if the owner has already died and been released.
bool TorchSession::sync_owner_watch(uint32_t op, int32_t owner_pid) {
  if (op != torch::kRequestOn || owner_pid <= 0 || owner_pid == self_host_pid) {
    clear_owner_watch();
    return true;
  }
  if (owner_pid == watched_pid && owner_pidfd >= 0) return true;
  clear_owner_watch();
  int pfd = -1;
  int pfd_err = 0;
  {
    std::lock_guard<std::mutex> hold(g_torch_fds_lock);
    pfd = static_cast<int>(syscall(__NR_pidfd_open, static_cast<pid_t>(owner_pid), 0u));
    if (pfd >= 0) {
      owner_pidfd = pfd;
      if (ls >= 0 && ls == g_torch_listener) g_torch_owner_pidfd = pfd;
      watched_pid = owner_pid;
    } else {
      pfd_err = errno;
    }
  }
  if (pfd < 0 && pfd_err == ESRCH) {
    torch::release_process(owner_pid);
    return false;
  }
  return true;
}

void TorchSession::drop_client() {
  if (client < 0) return;
  {
    std::lock_guard<std::mutex> hold(g_torch_fds_lock);
    close(client);
    if (g_torch_client == client) g_torch_client = -1;
    client = -1;
  }
  have = 0;
  torch::report_disconnect();
}

// Forwards only undelivered guest command generations (gen != sent_cmd_gen) so a
// reconnect never replays an already-applied OFF or ON over later Android torch changes.
void TorchSession::send_desired() {
  for (int tries = 0; tries < 4; ++tries) {
    uint32_t op = torch::kRequestOff;
    float level = 0.0f;
    uint32_t gen = 0;
    int32_t owner_pid = 0;
    if (!torch::desired(&op, &level, &gen, &owner_pid)) {
      clear_owner_watch();
      return;
    }
    if (!sync_owner_watch(op, owner_pid)) continue;
    if (client < 0 || gen == sent_cmd_gen) return;
    torch::Request req{torch::kRequestMagic, op, op == torch::kRequestOn ? level : 0.0f};
    if (!write_all(client, &req, sizeof req)) {
      drop_client();
      return;
    }
    sent_cmd_gen = gen;
    return;
  }
}

bool TorchSession::handle_poll(short ls_revents, short wake_revents, short client_revents,
                               short owner_revents, int polled_client, int polled_owner_pidfd,
                               int32_t polled_owner_pid) {
  static_assert(sizeof(rec) == sizeof(torch::Status));
  // Handle owner death first using the PID captured for this poll() call, before any
  // command wake or accept event can call send_desired() and replace watched_pid.
  if (polled_owner_pidfd >= 0 && (owner_revents & (POLLIN | POLLHUP | POLLERR))) {
    clear_owner_watch();
    torch::release_process(polled_owner_pid);
    send_desired();
  }
  if (ls >= 0 && (ls_revents & POLLIN)) {
    int fd = -1;
    {
      std::lock_guard<std::mutex> hold(g_torch_fds_lock);
      fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno != EINTR && errno != EAGAIN) return false;
      } else {
        ucred peer{};
        socklen_t len = sizeof peer;
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 && peer.uid == uid) {
          timeval tv{2, 0};
          setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
          if (client >= 0) close(client);
          client = fd;
          if (ls == g_torch_listener) g_torch_client = fd;
          have = 0;
        } else {
          close(fd);
          fd = -1;
        }
      }
    }
    if (fd >= 0) send_desired();
  }
  if (wake >= 0 && (wake_revents & POLLIN)) {
    uint64_t val = 0;
    while (read(wake, &val, sizeof val) > 0) {}
    send_desired();
  }
  if (polled_client >= 0 && client == polled_client &&
      (client_revents & (POLLIN | POLLHUP | POLLERR))) {
    while (client >= 0) {
      ssize_t r = recv(client, rec + have, sizeof rec - have, MSG_DONTWAIT);
      if (r == 0) {
        drop_client();
        break;
      }
      if (r < 0) {
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        drop_client();
        break;
      }
      have += static_cast<size_t>(r);
      if (have < sizeof rec) continue;
      have = 0;
      torch::Status st{};
      memcpy(&st, rec, sizeof st);
      if (!torch::valid_status(st)) {
        drop_client();
        break;
      }
      torch::report_status(st);
    }
  }
  return true;
}

void TorchSession::shutdown() {
  clear_owner_watch();
  drop_client();
}

void torch_before_fork() { g_torch_fds_lock.lock(); }

void torch_after_fork(bool child) {
  if (child) {
    if (g_torch_client >= 0) close(g_torch_client);
    if (g_torch_listener >= 0) close(g_torch_listener);
    if (g_torch_wake >= 0) close(g_torch_wake);
    if (g_torch_owner_pidfd >= 0) close(g_torch_owner_pidfd);
    g_torch_client = g_torch_listener = g_torch_wake = g_torch_owner_pidfd = -1;
  }
  g_torch_fds_lock.unlock();
}

void set_input_sink(InputSink sink) { g_sink.store(sink); }

void power(bool on) {
  pthread_mutex_lock(&g_lock);
  g_power = on;
  pthread_cond_broadcast(&g_cond);
  pthread_mutex_unlock(&g_lock);
}

void sensor_interval(Sensor sensor, uint32_t us) {
  pthread_mutex_lock(&g_lock);
  g_sensor_us[sensor] = us;
  pthread_cond_broadcast(&g_cond);
  pthread_mutex_unlock(&g_lock);
}

void set_scanout(bool (*lock)(Picture*, unsigned), void (*unlock)(), unsigned head) {
  if (head > 1) return;
  g_scanout_unlock[head].store(unlock);
  g_scanout_lock[head].store(lock);
}

void changed(bool shown_by_host, unsigned head, bool early_flip) {
  if (g_port <= 0 || head > 1) return;
  start();
  pthread_mutex_lock(&g_lock);
  g_early_flip[head] = early_flip;
  ++g_changes[head];
  if (shown_by_host) ++g_host_changes[head];
  pthread_cond_broadcast(&g_cond);
  pthread_mutex_unlock(&g_lock);
}

}  // namespace idroid::hostlink
