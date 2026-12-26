// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: describe the real en0 resolver configuration to Network.framework.
// Adapted from tiann/iDroid ca2915208c09509a937cadf853dd00339ddb4754 (kernel/bsd_net.cpp).
// Wire layouts from XNU bsd/net/necp.h and bsd/net/network_agent.h.
// The Linux host selects resolvers in hostnet.cpp. An empty list stays empty.
#pragma once
#include <arpa/inet.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace apfelkern::necp {
using Servers = std::array<uint32_t, 4>;  // IPv4, network order, zero padded
Servers host_servers();

inline constexpr uint8_t kAgentId[16] = {
    0x69, 0x64, 0x72, 0x6f, 0x69, 0x64, 0x44, 0x4e,
    0x93, 0x41, 0x67, 0x65, 0x6e, 0x74, 0x00, 0x01,
};

struct AgentRef {
  uint32_t generation;
  uint8_t id[16];
};
static_assert(sizeof(AgentRef) == 20);

struct AgentHeader {
  uint8_t id[16];
  char domain[32];
  char type[32];
  char description[128];
  uint32_t flags;
  uint32_t data_size;
};
static_assert(sizeof(AgentHeader) == 216 && offsetof(AgentHeader, data_size) == 212);

struct Route {
  uint32_t source = 0;
  Servers servers{};
  uint32_t generation = 0;

  bool update(uint32_t next_source, const Servers& next_servers) {
    const Servers live = next_source ? next_servers : Servers{};
    if (source == next_source && servers == live) return false;
    source = next_source;
    servers = live;
    if (!++generation) ++generation;
    return true;
  }
  bool has_dns() const { return source && servers.front(); }
};

inline std::string dns_plist(const Servers& servers) {
  std::string xml;
  xml.reserve(512);
  xml += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
         "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
         "<plist version=\"1.0\"><dict>"
         "<key>Class</key><integer>0</integer>"
         "<key>Protocol</key><integer>0</integer>"
         "<key>InterfaceName</key><string>en0</string>"
         "<key>NameServers</key><array>";
  for (uint32_t ip : servers) {
    if (!ip) break;
    char text[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, &ip, text, sizeof text)) return {};
    xml += "<string>";
    xml += text;
    xml += "</string>";
  }
  xml += "</array></dict></plist>";
  return xml;
}
}  // namespace apfelkern::necp
