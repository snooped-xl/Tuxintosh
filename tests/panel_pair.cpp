// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise the actual sender and protocol reader on a private socket pair.
#include <cassert>
#include <semaphore>

#if defined(__GNUC__) && !defined(__clang__)
using __fp16 = _Float16;  // Host GCC spelling of the half-float panel format.
#endif
#include "../kernel/hostlink.cpp"
namespace idroid::hostlink {
void set_gpu_panel(bool) {}
bool take_gpu_frame(GpuFrame*) { return false; }
void release_gpu_slot(uint32_t) {}
}
namespace idroid {
uint32_t g_log_mask;
void logf(const char*, ...) {}
int create_host_thread(pthread_t* t, const pthread_attr_t* a, void* (*fn)(void*), void* arg) {
  return pthread_create(t, a, fn, arg);
}
}
using namespace idroid::hostlink;
static std::atomic<unsigned> reads[2]{};
static std::atomic<bool> half_float{false};
static uint16_t rgba[4] = {0x3c00, 0, 0x3c00, 0x3c00};
static uint32_t pixels[2][6] = {{11,12,13,14,15,16}, {21,22,23,24,25,26}};
static std::atomic<int> blocked{-1};
static std::binary_semaphore entered{0}, resume_read{0};
static std::atomic<int> fail_once{-1};
static std::atomic<unsigned> releases[2]{};
static thread_local int held = -1;
static std::atomic<bool> large{};
static uint32_t payload[2][128*128];
static bool get_frame(Picture* p, unsigned head) {
  assert(head < 2 && held == -1);
  ++reads[head];
  int target = head;
  if (blocked.compare_exchange_strong(target, -1)) {
    entered.release();
    resume_read.acquire();
  }
  target = head;
  if (fail_once.compare_exchange_strong(target, -1)) return false;
  held = head;
  if (large) *p = {reinterpret_cast<uint8_t*>(payload[head]), 128, 128, 512, false};
  else if (head && half_float.load()) *p = {reinterpret_cast<uint8_t*>(rgba), 1, 1, 8, true};
  else *p = {reinterpret_cast<uint8_t*>(pixels[head]), 3, 2, 12, false};
  return true;
}
static void release_frame() {
  assert(held >= 0 && held < 2);
  ++releases[held];
  held = -1;
}
int main(int argc, char**) {
  alarm(5);
  g_started = true; // Never create a TCP listener.
  {
    PanelClient client{-1};
    client.bgrx = client.dual = true;
    PanelSender left(client, 0), right(client, 1);
    left.native = right.native = true;
    assert(left.needsPacing() && right.needsPacing());
    changed(false, 0, true);
    assert(!left.needsPacing() && right.needsPacing());
    client.bgrx = false;
    assert(left.needsPacing());  // Legacy client, even for an early flip.
    client.bgrx = true;
    left.failures = 1;
    assert(left.needsPacing());
    left.failures = 0;
    changed(false, 0);
    assert(left.needsPacing());
    g_unpaced = true;
    assert(!left.needsPacing());
    left.failures = 1;
    assert(left.needsPacing());
    g_unpaced = false;
  }
  g_refresh_hz = 72;
  g_dual_panel = argc > 1;
  for (unsigned i = 0; i < 2; ++i) set_scanout(get_frame, release_frame, i);
  int sockets[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
  int size = 4096; // Force multiple writes per large frame.
  assert(!setsockopt(sockets[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof size));
  pthread_t t;
  assert(!pthread_create(&t, nullptr, serve_client, reinterpret_cast<void*>(intptr_t(sockets[0]))));
  int fd = sockets[1];
  uint32_t words[8];
  auto header = [&] { assert(read_all(fd, words, 16)); return words[0]; };
  assert(header() == kPanelPower && words[2] == 72 && words[3] == kPanelBgrx);
  assert(header() == kPanelFrame && words[1] == 3 && words[2] == 2);
  assert(read_all(fd, words, 24));
  assert(!reads[1]);
  auto request = [&](unsigned cap) {
    uint32_t msg[5] = {kPanelBgrx, 1, cap, 0, 0};
    assert(write_all(fd, msg, sizeof msg));
  };
  auto rectangle = [&](unsigned head, unsigned x, unsigned y, unsigned w, unsigned h, uint32_t first) {
    assert(header() == (head ? kPanelBgrx2 : kPanelBgrx) && words[1] == 3 && words[2] == 2);
    assert(read_all(fd, words, 16));
    assert(words[0] == x && words[1] == y && words[2] == w && words[3] == h);
    assert(read_all(fd, words, w * h * 4) && words[0] == first);
  };
  request(0);
  rectangle(0, 0,0,3,2,11);
  assert(!reads[1]);
  request(kPanelBgrx2);
  if (g_dual_panel) {
    rectangle(1, 0,0,3,2,21);
    const auto left_reads = reads[0].load();
    pixels[1][4] = 202;
    changed(false, 1);
    rectangle(1, 1,1,1,1,202);
    assert(reads[0] == left_reads);
    half_float = true;
    changed(false, 1);
    assert(header() == kPanelFrame2 && words[1] == 1 && words[2] == 1);
    assert(read_all(fd, words, 4) && words[0] == 0xffff00ff);
    half_float = false;
    changed(false, 1);
    rectangle(1, 0,0,3,2,21);
    assert(reads[0] == left_reads);
  }
  pixels[0][2] = 301;
  changed(false, 0);
  rectangle(0, 2,0,1,1,301);
  if (!g_dual_panel) assert(!reads[1]);

  const unsigned count = g_dual_panel ? 2 : 1;
  const uint32_t query[5] = {kPanelBgrx, 0, kPanelRelative, 0, 0};
  for (unsigned i = 0; i < count; ++i) {
    // Stall a real capture until the control reply and peer update arrive.
    pixels[i][5] = 401+i;
    blocked = i;
    changed(false, i);
    entered.acquire();
    assert(write_all(fd, query, sizeof query));
    assert(header() == kPanelRelative && words[1] == 1 && words[2] == 1);
    if (g_dual_panel) {
      pixels[1-i][1] = 411+i;
      changed(false, 1-i);
      rectangle(1-i, 1,0,1,1,411+i);
    }
    resume_read.release();
    rectangle(i, 2,1,1,1,401+i);

    // The last changed() can be the last ever. Recover without any repaint.
    const auto before = reads[i].load();
    fail_once = i;
    pixels[i][3] = 421+i;
    changed(false, i);
    rectangle(i, 0,1,1,1,421+i);
    assert(reads[i] == before + 2);
  }
  puts("OK control replies, independent screen updates and final-frame readback retry");

  // Backpressure both frame senders with a small socket. Headers, control
  // replies and payloads must remain intact no matter which worker wins.
  for (unsigned i = 0; i < count; ++i)
    std::fill_n(payload[i],128*128,0xabab0000+i);
  large = true;
  for (unsigned i = 0; i < count; ++i) changed(false, i);
  assert(write_all(fd, query, sizeof query));
  unsigned seen = 0;
  for (unsigned n = 0; n < count+1; ++n) {
    const auto tag = header();
    if (tag == kPanelRelative) {
      assert(words[1] == 1 && words[2] == 1);
      seen |= 4;
      continue;
    }
    assert(tag == kPanelBgrx || (g_dual_panel && tag == kPanelBgrx2));
    const unsigned i = tag == kPanelBgrx2;
    assert(words[1] == 128 && words[2] == 128);
    assert(read_all(fd,words,16) && !words[0] && !words[1] && words[2] == 128 && words[3] == 128);
    uint32_t got[128*128];
    assert(read_all(fd,got,sizeof got) && !memcmp(got,payload[i],sizeof got));
    seen |= 1u << i;
  }
  assert(seen == (g_dual_panel ? 7u : 5u));

  // Disconnect while a worker owns its read. The join must cover its
  // final unlock, even when no bytes can be sent to the peer.
  blocked = count - 1;
  changed(false, count - 1);
  entered.acquire();
  shutdown(fd, SHUT_RDWR);
  close(fd);
  resume_read.release();
  assert(!pthread_join(t, nullptr));
  for (unsigned i = 0; i < count; ++i) assert(reads[i] == releases[i] + 1);
  puts("OK frame serialization under socket pressure and balanced teardown");
  puts(g_dual_panel ? "OK shared 72 Hz, legacy and dual clients, per-screen BGRX damage and RGBA fallback"
                    : "OK opt-out keeps legacy wire format even when the client requests two panels");
}
