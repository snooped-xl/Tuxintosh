// SPDX-License-Identifier: GPL-3.0-or-later
// Tuxintosh: tells the guest about the network of the host.
//
// The sockets of the guest are sockets of the host, and the guest sees the address of the
// host on its interface en0 (bsd_if.cpp). macOS resolves no name until its configuration
// daemon configd has a network service with DNS servers, and nothing in the guest gets
// one from DHCP. So the kernel writes what the host has to a file of the root, and the
// session program publishes it to configd (guest/session/network.c):
//
//   address A.B.C.D        the source address of the host's default route
//   mask A.B.C.D
//   router A.B.C.D         left out on a link with no router
//   nameserver A.B.C.D     one line for each server, IPv4 only
//
// bsd_net.cpp's lo_route isolates privileged UDP on 127.0.0.1 only. When
// systemd-resolved is the host resolver, publish its 127.0.0.53 stub alone.
// This keeps VPN and split DNS decisions on the host. Never append the raw
// per-link servers from /run/systemd/resolve/resolv.conf as fallback servers.
#include "hostnet.h"
#include "necp_dns.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>

namespace tuxintosh {
namespace {

// The source address that the host uses for the internet: a UDP socket that is connected
// sends nothing, and the host chooses the route.
uint32_t source_address() {
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return 0;
  sockaddr_in dest{}, src{};
  dest.sin_family = AF_INET;
  dest.sin_port = htons(53);
  dest.sin_addr.s_addr = htonl(0xc0000201);  // 192.0.2.1, a documentation address
  socklen_t len = sizeof src;
  uint32_t addr = 0;
  if (!connect(fd, reinterpret_cast<sockaddr*>(&dest), sizeof dest) &&
      !getsockname(fd, reinterpret_cast<sockaddr*>(&src), &len))
    addr = src.sin_addr.s_addr;
  close(fd);
  return addr;
}

// The mask and the interface name of an address of the host.
bool interface_of(uint32_t addr, uint32_t* mask, char* name, size_t cap) {
  ifaddrs* list = nullptr;
  if (getifaddrs(&list)) return false;
  bool found = false;
  for (auto* i = list; i && !found; i = i->ifa_next) {
    if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !i->ifa_netmask ||
        reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr.s_addr != addr)
      continue;
    *mask = reinterpret_cast<sockaddr_in*>(i->ifa_netmask)->sin_addr.s_addr;
    snprintf(name, cap, "%s", i->ifa_name);
    found = true;
  }
  freeifaddrs(list);
  return found;
}

// The gateway of the default route of an interface, from /proc/net/route. Its columns are
// the interface, the destination, the gateway and the flags, the addresses as hexadecimal
// numbers in the byte order of the host's memory (network order).
uint32_t default_gateway(const char* interface) {
  FILE* f = fopen("/proc/net/route", "r");
  if (!f) return 0;
  char line[256], name[64];
  uint32_t gateway = 0;
  while (fgets(line, sizeof line, f)) {
    unsigned dest = 0, gw = 0, flags = 0;
    if (sscanf(line, "%63s %x %x %x", name, &dest, &gw, &flags) != 4) continue;
    if (strcmp(name, interface) || dest != 0 || !(flags & 0x2)) continue;  // RTF_GATEWAY
    gateway = gw;
    break;
  }
  fclose(f);
  return gateway;
}

// Keep this selection in sync with scripts/host-connectivity.py.
int name_servers(const char* file, uint32_t* out, int cap) {
  FILE* f = fopen(file, "r");
  if (!f) return 0;
  int count = 0;
  char line[256], text[64];
  while (fgets(line, sizeof line, f)) {
    in_addr addr{};
    if (sscanf(line, " nameserver %63s", text) != 1 || inet_pton(AF_INET, text, &addr) != 1) continue;
    const uint32_t ip = ntohl(addr.s_addr);
    if (ip == 0x7f000035u) {  // 127.0.0.53
      out[0] = addr.s_addr;
      count = 1;
      break;
    }
    if (count == cap || !ip || (ip >> 24) == 127 || (ip >> 28) == 0xe) continue;
    bool have = false;
    for (int i = 0; i < count; ++i) have |= out[i] == addr.s_addr;
    if (!have) out[count++] = addr.s_addr;
  }
  fclose(f);
  return count;
}

void line(FILE* f, const char* key, uint32_t addr) {
  char text[INET_ADDRSTRLEN];
  in_addr a{addr};
  if (inet_ntop(AF_INET, &a, text, sizeof text)) fprintf(f, "%s %s\n", key, text);
}

}  // namespace

// Tuxintosh: NECP uses the same resolver policy as the session's configd publication.
necp::Servers necp::host_servers() {
  Servers servers{};
  name_servers("/etc/resolv.conf", servers.data(), static_cast<int>(servers.size()));
  return servers;
}

void write_host_network(const char* root) {
  char file[4096], part[4096 + 16];
  // Not in /var/run: macOS empties that folder when it boots.
  snprintf(file, sizeof file, "%s/Library/Application Support/Apfelkern/host-network", root);
  // A guest-writable fixed .part path could be a symlink to a host file. Use an
  // exclusive temporary in the same directory, then rename atomically.
  snprintf(part, sizeof part, "%s.tmp-XXXXXX", file);
  const uint32_t addr = source_address();
  uint32_t mask = 0;
  char interface[64] = "";
  if (!addr || !interface_of(addr, &mask, interface, sizeof interface)) {
    unlink(file);  // no network now: an old file would say otherwise
    return;
  }
  uint32_t servers[4];
  int count = name_servers("/etc/resolv.conf", servers, 4);
  int fd = mkstemp(part);
  if (fd < 0) return;
  (void)fchmod(fd, 0644);
  FILE* f = fdopen(fd, "w");
  if (!f) { close(fd); unlink(part); return; }
  line(f, "address", addr);
  line(f, "mask", mask);
  if (const uint32_t gateway = default_gateway(interface)) line(f, "router", gateway);
  for (int i = 0; i < count; ++i) line(f, "nameserver", servers[i]);
  if (fclose(f) != 0 || rename(part, file) != 0) unlink(part);
}

}  // namespace tuxintosh
