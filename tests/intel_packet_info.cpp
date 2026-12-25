// SPDX-License-Identifier: GPL-3.0-or-later
// c++ -std=c++20 -O2 tests/intel_packet_info.cpp -o build/host/check-packet-info
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>

namespace {
// The header normally sits in bsd_net.cpp's translation unit. Give it the same
// Darwin ABI constants and one simulated guest-private UDP descriptor.
constexpr uint32_t kDarwinCmsgHeader = 12, kInterfaceIndex = 4, kLoopback = 0x7f000001;
constexpr uint32_t darwin_cmsg_align(uint32_t n) { return (n + 3) & ~3u; }
constexpr int udp = 121, private_udp = 122;
int lo_bound_port(int fd) { return fd == private_udp ? 53 : -1; }
#include "../kernel/intel_packet_info.h"

namespace p = packet_info;
constexpr auto all = p::destination | p::interface | p::lifetime;

struct Native {
  alignas(cmsghdr) uint8_t bytes[256]{};
  msghdr msg{};
  template<class T> void add(int level, int type, const T& value) {
    assert(msg.msg_controllen + CMSG_SPACE(sizeof value) <= sizeof bytes);
    auto* c = reinterpret_cast<cmsghdr*>(bytes + msg.msg_controllen);
    c->cmsg_len = CMSG_LEN(sizeof value);
    c->cmsg_level = level;
    c->cmsg_type = type;
    memcpy(CMSG_DATA(c), &value, sizeof value);
    msg.msg_control = bytes;
    msg.msg_controllen += CMSG_SPACE(sizeof value);
  }
};

uint32_t word(const uint8_t* b) {
  uint32_t value;
  memcpy(&value, b, 4);
  return value;
}

void check_header(const uint8_t* b, uint32_t size, uint32_t level, uint32_t type) {
  assert(word(b) == size && word(b + 4) == level && word(b + 8) == type);
}

void check_link(const uint8_t* b, bool local) {
  check_header(b, 36, IPPROTO_IP, 20);
  const uint8_t* dl = b + 12;
  assert(dl[0] == 24 && dl[1] == 18 && dl[2] == (local ? 1 : 4) && dl[3] == 0);
  assert(dl[4] == (local ? 24 : 6) && dl[5] == 3 && dl[6] == 0 && dl[7] == 0);
  assert(!memcmp(dl + 8, local ? "lo0" : "en0", 3));
  for (unsigned i = 11; i < 24; ++i) assert(dl[i] == 0);
}

// Run every buffer size around the three Darwin messages (16 + 36 + 13,
// padded to 68). Existing control data and guard bytes must stay untouched.
void sweep(int fd, Native& source, uint32_t address, bool local, uint8_t ttl) {
  p::assign(fd, all);
  for (uint32_t prefix : {0u, 16u}) {
    for (uint32_t room = 0; room <= 80; ++room) {
      std::array<uint8_t, 128> bytes;
      bytes.fill(0xa5);
      auto* out = bytes.data() + 8;
      bool truncated = false;
      uint32_t end = p::receive(fd, source.msg, out, prefix + room, prefix, &truncated);
      assert(end >= prefix && end <= prefix + room && truncated == (room < 65));
      for (uint32_t i = 0; i < 8 + prefix; ++i) assert(bytes[i] == 0xa5);
      for (uint32_t i = 8 + end; i < bytes.size(); ++i) assert(bytes[i] == 0xa5);
      // A short buffer may omit whole messages. It may never contain a
      // partial header or payload, nor claim the padding of the next one.
      for (uint32_t at = prefix; at < end;) {
        const uint8_t* c = out + at;
        assert(end - at >= 12);
        uint32_t length = word(c);
        assert(length >= 12 && length <= end - at);
        switch (word(c + 8)) {
          case 7:
            check_header(c, 16, IPPROTO_IP, 7);
            assert(word(c + 12) == address);
            break;
          case 20:
            check_link(c, local);
            break;
          case 24:
            check_header(c, 13, IPPROTO_IP, 24);
            assert(c[12] == ttl);
            break;
          default: assert(false);
        }
        uint32_t next = std::min(at + darwin_cmsg_align(length), end);
        for (uint32_t i = at + length; i < next; ++i) assert(out[i] == 0);
        at = next;
      }
      if (room >= 65) {
        assert(end == prefix + std::min(room, 68u));
        check_header(out + prefix, 16, IPPROTO_IP, 7);
        check_link(out + prefix + 16, local);
        check_header(out + prefix + 52, 13, IPPROTO_IP, 24);
      }
    }
  }
}

void ipv4() {
  Native host, local, guest;
  in_pktinfo info{};
  // Use a synthetic non-loopback host index, not a public network interface.
  info.ipi_ifindex = 32767;
  info.ipi_addr.s_addr = htonl(0xc0000207);
  info.ipi_spec_dst.s_addr = htonl(0xc0000208);
  host.add(IPPROTO_IP, IP_PKTINFO, info);
  host.add(IPPROTO_IP, IP_TTL, 47);
  sweep(udp, host, info.ipi_addr.s_addr, false, 47);
  info.ipi_addr.s_addr = htonl(0x7f000035);
  local.add(IPPROTO_IP, IP_PKTINFO, info);
  local.add(IPPROTO_IP, IP_TTL, 255);
  sweep(udp, local, info.ipi_addr.s_addr, true, 255);
  sweep(private_udp, guest, htonl(kLoopback), true, 64);

  Native single;
  info.ipi_addr.s_addr = htonl(0xc0000209);
  info.ipi_ifindex = static_cast<int>(if_nametoindex("lo"));
  assert(info.ipi_ifindex > 0);
  single.add(IPPROTO_IP, IP_PKTINFO, info);
  single.add(IPPROTO_IP, IP_TTL, 61); // Disabled lifetime option.
  uint8_t out[96]{};
  bool cut = false;
  p::assign(udp, p::interface);
  assert(p::receive(udp, single.msg, out, sizeof out, 0, &cut) == 36 && !cut);
  check_link(out, true);
  p::assign(udp, p::destination);
  assert(p::receive(udp, single.msg, out, sizeof out, 0, &cut) == 16 && !cut);
  check_header(out, 16, IPPROTO_IP, 7);
  assert(word(out + 12) == info.ipi_addr.s_addr);
  p::assign(udp, 0);
  assert(p::receive(udp, single.msg, out, sizeof out, 0, &cut) == 0 && !cut);
  p::assign(private_udp, 0);
  assert(p::receive(private_udp, guest.msg, out, sizeof out, 0, &cut) == 0 && !cut);
  p::assign(-1, all);
  p::assign(p::limit, all);
  assert(!p::flags(-1) && !p::flags(p::limit));
}

void ipv6() {
  for (bool local : {false, true}) {
    Native source;
    in6_pktinfo info{};
    info.ipi6_ifindex = local ? if_nametoindex("lo") : 32767;
    info.ipi6_addr.s6_addr[15] = 1;
    source.add(IPPROTO_IPV6, IPV6_PKTINFO, info);
    source.add(IPPROTO_IPV6, IPV6_HOPLIMIT, 43);
    source.add(IPPROTO_IPV6, IPV6_TCLASS, 20);
    uint8_t out[64]{};
    bool cut = false;
    assert(p::receive(udp, source.msg, out, sizeof out, 0, &cut) == 64 && !cut);
    check_header(out, 32, IPPROTO_IPV6, 46);
    assert(!memcmp(out + 12, &info.ipi6_addr, 16));
    assert(word(out + 28) == (local ? 1u : 4u));
    check_header(out + 32, 16, IPPROTO_IPV6, 47);
    assert(word(out + 44) == 43);
    check_header(out + 48, 16, IPPROTO_IPV6, 36);
    assert(word(out + 60) == 20);
    assert(p::receive(udp, source.msg, out, 63, 0, &cut) == 48 && cut);
  }
}
}  // namespace

int main() {
  ipv4();
  ipv6();
  puts("Packet metadata passed: IPv4, IPv6, private UDP, per-option flags, prefixes and truncation");
}
