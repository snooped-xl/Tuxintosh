// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Apfelkern: Darwin's IPv4 destination and arrival interface are separate
// control messages, both supplied by Linux IP_PKTINFO. macOS mDNSResponder
// uses them to decide which DNS reply belongs to which interface. Names,
// option numbers and wire layouts from XNU bsd/netinet/{in.h,ip.h},
// bsd/netinet6/in6.h, bsd/net/if_dl.h and bsd/sys/socket.h.
// Included in bsd_net.cpp's anonymous namespace.
namespace packet_info {
constexpr int dst = 7, iface = 20, ttl = 24;
constexpr unsigned destination = 1, interface = 2, lifetime = 4;
constexpr unsigned limit = 65536;
std::atomic<uint8_t> enabled[limit]{};

unsigned flags(int fd) {
  return static_cast<unsigned>(fd) < limit ? enabled[fd].load(std::memory_order_relaxed) : 0;
}
void assign(int fd, unsigned mask) {
  if (static_cast<unsigned>(fd) < limit) enabled[fd].store(mask, std::memory_order_relaxed);
}

struct Writer {
  uint8_t* buffer;
  uint32_t size, used;
  bool* short_message;
  void add(int level, int type, const void* data, uint32_t bytes) {
    uint32_t length = kDarwinCmsgHeader + bytes;
    if (length > size - used) {
      *short_message = true;
      return;
    }
    auto* out = buffer + used;
    uint32_t full = std::min(darwin_cmsg_align(length), size - used);
    memcpy(out, &length, 4);
    memcpy(out + 4, &level, 4);
    memcpy(out + 8, &type, 4);
    memcpy(out + kDarwinCmsgHeader, data, bytes);
    memset(out + length, 0, full - length);
    used += full;
  }
  void ip4(unsigned mask, uint32_t addr, bool local) {
    if (mask & destination) add(IPPROTO_IP, dst, &addr, 4);
    if (mask & interface) {
      // Same 24-byte sockaddr_dl and BSD indices as bsd_if.cpp.
      uint8_t link[24] = {24, 18, 0, 0, 0, 3};
      link[2] = local ? 1 : kInterfaceIndex;
      link[4] = local ? 24 : 6;
      memcpy(link + 8, local ? "lo0" : "en0", 3);
      add(IPPROTO_IP, iface, link, sizeof link);
    }
  }
};

uint32_t receive(int fd, msghdr& msg, uint8_t* data, uint32_t size, uint32_t used, bool* truncated) {
  Writer w{data, size, used, truncated};
  unsigned mask = flags(fd);
  if (mask && lo_bound_port(fd) >= 0) {
    // The private guest UDP transport uses Unix datagrams and is always lo0.
    w.ip4(mask, htonl(kLoopback), true);
    uint8_t value = 64;
    if (mask & lifetime) w.add(IPPROTO_IP, ttl, &value, 1);
  }
  for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
    if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO &&
        c->cmsg_len >= CMSG_LEN(sizeof(in_pktinfo))) {
      in_pktinfo pi{};
      memcpy(&pi, CMSG_DATA(c), sizeof pi);
      w.ip4(mask, pi.ipi_addr.s_addr,
            (ntohl(pi.ipi_addr.s_addr) >> 24) == 127 ||
                static_cast<unsigned>(pi.ipi_ifindex) == if_nametoindex("lo"));
    } else if ((mask & lifetime) && c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TTL &&
               c->cmsg_len >= CMSG_LEN(sizeof(int))) {
      int value;
      memcpy(&value, CMSG_DATA(c), sizeof value);
      uint8_t v = static_cast<uint8_t>(value);
      w.add(IPPROTO_IP, ttl, &v, 1);
    } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO &&
               c->cmsg_len >= CMSG_LEN(sizeof(in6_pktinfo))) {
      in6_pktinfo pi{};
      memcpy(&pi, CMSG_DATA(c), sizeof pi);
      pi.ipi6_ifindex = static_cast<unsigned>(pi.ipi6_ifindex) == if_nametoindex("lo") ? 1 : kInterfaceIndex;
      w.add(IPPROTO_IPV6, 46, &pi, sizeof pi);
    } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_HOPLIMIT &&
               c->cmsg_len >= CMSG_LEN(sizeof(int))) {
      w.add(IPPROTO_IPV6, 47, CMSG_DATA(c), sizeof(int));
    } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_TCLASS &&
               c->cmsg_len >= CMSG_LEN(sizeof(int))) {
      w.add(IPPROTO_IPV6, 36, CMSG_DATA(c), sizeof(int));
    }
  }
  return w.used;
}
}  // namespace packet_info
