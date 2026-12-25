// SPDX-License-Identifier: GPL-3.0-or-later
// Private guest DNS transport for a Linux host that selected systemd-resolved.
// The only listener is Apfelkern's guest-private 127.0.0.1:53 UDP namespace
// (bsd_net.cpp, lo_route). The only upstream is 127.0.0.53:53. No cache, disk
// I/O, name logging, remote fallback, or interpretation of the DNS records.
// The layouts and constants are Darwin's socket and poll interfaces.
#include "network.h"

typedef unsigned long long ticks;
typedef unsigned long usize;
struct endpoint {
  unsigned char length, family, port[2], ip[4], pad[8];
};
struct event {
  int fd;
  short events, returned;
};
_Static_assert(sizeof(struct endpoint) == 16 && sizeof(struct event) == 8, "Darwin socket ABI");

extern int socket(int, int, int);
extern int bind(int, const void*, unsigned);
extern int connect(int, const void*, unsigned);
extern int close(int);
extern int poll(struct event*, unsigned, int);
extern long recvfrom(int, void*, usize, int, void*, unsigned*);
extern long sendto(int, const void*, usize, int, const void*, unsigned);
extern ticks mach_absolute_time(void);
extern int dprintf(int, const char*, ...);
extern int memcmp(const void*, const void*, usize);
extern void* memset(void*, int, usize);
extern unsigned sleep(unsigned);

enum { kIPv4 = 2, kDatagram = 2, kNoWait = 0x80, kReadable = 1, kCapacity = 64 };
static const struct endpoint local = {16, kIPv4, {0, 53}, {127, 0, 0, 1}, {0}};
static const struct endpoint stub = {16, kIPv4, {0, 53}, {127, 0, 0, 53}, {0}};
// mach_absolute_time is in nanoseconds on Intel macOS and Apfelkern.
static const ticks ms = 1000000;
static int listener = -1;
static struct request {
  struct endpoint client;
  int socket;
  unsigned char id[2];
  ticks expires;
} pending[kCapacity];
static unsigned count;
static int seen_question, seen_answer;
static unsigned char packet[65536];

static void release(unsigned i) {
  close(pending[i].socket);
  pending[i] = pending[--count];
  pending[count] = (struct request){0};
}

int dns_proxy_enable(int enable) {
  if (!enable) {
    if (listener >= 0) close(listener);
    listener = -1;
    while (count) release(count - 1);
    return 0;
  }
  if (listener >= 0) return 1;
  int fd = socket(kIPv4, kDatagram, 0);
  if (fd < 0) return 0;
  if (bind(fd, &local, sizeof local) < 0) {
    close(fd);
    return 0;
  }
  listener = fd;
  seen_question = seen_answer = 0;
  dprintf(2, "apfelkern-session: network: private DNS relay ready\n");
  return 1;
}

static void question(void) {
  struct endpoint client = {0};
  unsigned len = sizeof client;
  long size = recvfrom(listener, packet, sizeof packet, kNoWait, &client, &len);
  if (size <= 0) return;
  // Only a standard single-question query from a guest loopback client.
  if (size >= 17 && len == sizeof client && client.family == kIPv4 &&
      !memcmp(client.ip, local.ip, sizeof local.ip) && client.port[0] >= 4 &&
      !(packet[2] & 0xf8) && !packet[4] && packet[5] == 1 && count < kCapacity) {
    // A fresh connected socket lets Linux choose a loopback source and accept
    // replies only from the stub. Concurrent requests can reuse the same ID.
    int fd = socket(kIPv4, kDatagram, 0);
    if (fd >= 0) {
      if (!connect(fd, &stub, sizeof stub) && sendto(fd, packet, size, kNoWait, 0, 0) == size) {
        pending[count++] = (struct request){client, fd, {packet[0], packet[1]}, mach_absolute_time() + 5000 * ms};
        if (!seen_question) dprintf(2, "apfelkern-session: network: private DNS relay forwarded first query\n");
        seen_question = 1;
      } else {
        close(fd);
      }
    }
  }
  memset(packet, 0, size);
}

static void answer(unsigned i) {
  struct request* req = &pending[i];
  long size = recvfrom(req->socket, packet, sizeof packet, kNoWait, 0, 0);
  if (size <= 0) return;
  if (size >= 12 && (packet[2] & 0x80) && packet[0] == req->id[0] && packet[1] == req->id[1] &&
      sendto(listener, packet, size, kNoWait, &req->client, sizeof req->client) == size) {
    if (!seen_answer) dprintf(2, "apfelkern-session: network: private DNS relay delivered first reply\n");
    seen_answer = 1;
  }
  memset(packet, 0, size);
}

// Run until the next host snapshot. Never block the monitor on a DNS query.
void dns_proxy_wait(void) {
  if (listener < 0) {
    sleep(3);
    return;
  }
  ticks end = mach_absolute_time() + 3000 * ms;
  for (;;) {
    ticks now = mach_absolute_time(), wake = end;
    if (now >= end) break;
    struct event fds[kCapacity + 1];
    fds[0] = (struct event){listener, kReadable, 0};
    for (unsigned i = 0; i < count; ++i) {
      fds[i + 1] = (struct event){pending[i].socket, kReadable, 0};
      if (pending[i].expires < wake) wake = pending[i].expires;
    }
    int delay = wake > now ? (int)((wake - now + ms - 1) / ms) : 0;
    if (poll(fds, count + 1, delay) < 0) return;
    now = mach_absolute_time();
    // Traverse backwards because release() fills a hole with the last slot.
    for (unsigned n = count; n > 0; --n) {
      if (fds[n].returned & kReadable) answer(n - 1);
      if (fds[n].returned || now >= pending[n - 1].expires) release(n - 1);
    }
    if (fds[0].returned & kReadable) question();
    else if (fds[0].returned) {
      dns_proxy_enable(0);
      return;
    }
  }
}
