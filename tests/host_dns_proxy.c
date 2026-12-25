// SPDX-License-Identifier: GPL-3.0-or-later
// Host-only transport fixtures. All clocks and socket calls are local fakes.
// cc -std=c11 -Wall -Wextra -Werror tests/host_dns_proxy.c -o build/host/check-dns
#include <assert.h>
#include <stdio.h>
#include <string.h>
#define socket fixture_socket
#define bind fixture_bind
#define connect fixture_connect
#define close fixture_close
#define poll fixture_poll
#define recvfrom fixture_recvfrom
#define sendto fixture_sendto
#define mach_absolute_time fixture_now
#define sleep fixture_sleep
#define dprintf fixture_log
#include "../guest/session/dns_proxy.c"

static unsigned next = 10, open_count, delivered, forwarded;
static ticks clock_ns;
static int bind_error, invalid_id, unanswered;
static unsigned requests, received;
static unsigned char records[256][17];
static const unsigned char query[17] = {0x91, 0x23, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1};

int fixture_socket(int family, int type, int protocol) {
  assert(family == 2 && type == 2 && protocol == 0);
  ++open_count;
  return (int)next++;
}
int fixture_bind(int fd, const void* addr, unsigned len) {
  assert(fd >= 0 && len == sizeof local && !memcmp(addr, &local, len));
  return bind_error ? -1 : 0;
}
int fixture_connect(int fd, const void* addr, unsigned len) {
  assert(fd != listener && len == sizeof stub && !memcmp(addr, &stub, len));
  return 0;
}
int fixture_close(int fd) {
  assert(fd >= 0 && open_count);
  --open_count;
  return 0;
}
int fixture_log(int fd, const char* format, ...) {
  assert(fd == 2 && !strchr(format, '%'));
  return 0;
}
unsigned fixture_sleep(unsigned seconds) {
  clock_ns += seconds * 1000 * ms;
  return 0;
}
ticks fixture_now(void) { return clock_ns; }
int fixture_poll(struct event* fds, unsigned n, int delay) {
  assert(n >= 1 && n <= kCapacity + 1 && fds[0].fd == listener);
  if (received < requests) {
    fds[0].returned = kReadable;
    return 1;
  }
  if (n > 1 && !unanswered) {
    // Deliver concurrent replies in reverse order, with overlapping DNS IDs.
    fds[n - 1].returned = kReadable;
    return 1;
  }
  clock_ns += delay * ms;
  return 0;
}
long fixture_recvfrom(int fd, void* bytes, usize cap, int flags, void* from, unsigned* len) {
  assert(cap >= sizeof query && flags == kNoWait);
  if (fd == listener) {
    assert(*len == sizeof local && received < requests);
    struct endpoint client = local;
    client.port[0] = 0xc0;
    client.port[1] = (unsigned char)++received;
    memcpy(from, &client, sizeof client);
    memcpy(bytes, query, sizeof query);
    ((unsigned char*)bytes)[14] = client.port[1];
  } else {
    assert(!from && !len);
    memcpy(bytes, records[fd], sizeof query);
    ((unsigned char*)bytes)[2] |= 0x80;
    if (invalid_id) ((unsigned char*)bytes)[0] ^= 1;
  }
  return sizeof query;
}
long fixture_sendto(int fd, const void* bytes, usize len, int flags, const void* to, unsigned size) {
  assert(len == sizeof query && flags == kNoWait);
  if (fd == listener) {
    assert(size == sizeof local && to);
    const struct endpoint* client = to;
    assert(((const unsigned char*)bytes)[14] == client->port[1]);
    assert(((const unsigned char*)bytes)[2] & 0x80);
    ++delivered;
  } else {
    assert(!to && !size && fd < 256);
    memcpy(records[fd], bytes, len);
    ++forwarded;
  }
  return len;
}

int main(void) {
  bind_error = 1;
  assert(!dns_proxy_enable(1) && open_count == 0);
  bind_error = 0;
  assert(dns_proxy_enable(1) && dns_proxy_enable(1) && open_count == 1);
  requests = 3;
  dns_proxy_wait();
  assert(delivered == 3 && forwarded == 3 && !count && open_count == 1);
  invalid_id = 1;
  ++requests;
  dns_proxy_wait();
  assert(delivered == 3 && forwarded == 4 && !count && open_count == 1);
  invalid_id = 0;
  unanswered = 1;
  requests += kCapacity + 2;
  dns_proxy_wait();
  assert(count == kCapacity && open_count == kCapacity + 1);
  dns_proxy_wait();
  assert(!count && open_count == 1);
  ++requests;
  dns_proxy_wait();
  assert(count == 1);
  assert(!dns_proxy_enable(0) && !count && !open_count);
  for (unsigned i = 0; i < sizeof packet; ++i) assert(packet[i] == 0);
  puts("Proxy fixtures passed bind failure, concurrent IDs, malformed replies, capacity, expiry, shutdown and buffer clearing");
  return 0;
}
