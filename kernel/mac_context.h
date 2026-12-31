// SPDX-License-Identifier: GPL-3.0-or-later
// Tuxintosh: empty, per-boot authentication contexts for Intel macOS.
// Wire format from tiann/iDroid 0318f3a5ea84 kernel/iokit.cpp and acm.h.
// No password handling, credential assertion, successful policy decision or
// biometric emulation. Only macOS may validate a password and issue rights.
#pragma once
#include <sys/random.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include "shm.h"

namespace idroid::mac_context {
constexpr int32_t bad = int32_t(0xe00002c2), unsupported = int32_t(0xe00002c7),
                  missing = int32_t(0xe00002f0), full = int32_t(0xe00002be),
                  small = int32_t(0xe00002db);
struct Entry {
  uint8_t id[16];
  uint32_t uid;
  int32_t creator;
  uint64_t expiry;
  uint32_t number; // A diagnostic sequence only, never a handle.
  bool exported;
};
struct Table {
  shm::Lock mutex;
  uint32_t sequence;
  Entry entries[1024];
};
constexpr uint64_t lifetime = 600000000000ull;
inline int32_t method(Table& table, uint32_t uid, int32_t pid, uint64_t now, uint32_t selector,
                      const std::string& in, std::vector<uint8_t>& out, std::vector<uint64_t>& scalars) {
  if (selector == 2 && in.empty() && scalars.size() == 1) {
    out.clear();
    scalars[0] = 0;  // Client library verbosity.
    return 0;
  }
  if (selector || !scalars.empty()) return unsupported;
  if (in.size() < 8 || in.compare(0, 4, "DRCS") || in[7] != 2) return bad;
  const uint8_t cmd = uint8_t(in[4]);
  if (cmd == 0x16 && in.size() == 9 && out.size() == 1) {
    out[0] = uint8_t(in[8]); // ACMPing, a one-byte echo before opening the first context.
    return 0;
  }
  if (cmd == 0x19) {  // ACMGetEnvironmentVariable
    if (in.size() != 12) return bad;
    uint32_t variable;
    memcpy(&variable, in.data() + 8, sizeof variable);
    // LocalAuthenticationCore asks for the shared pool inventory before
    // exporting a context. Missing inventory makes it evict the active UI.
    // Keep preboot/SmartCard and other unavailable data absent.
    if (variable != 69) return missing;
    uint16_t pools[13] = {};
    if (out.size() < sizeof pools) return small;
    // Only disposable entries are implemented. This is capacity, never
    // a policy result. Retain the independent per-process allocation cap.
    pools[0] = sizeof table.entries / sizeof table.entries[0];
    {
      shm::Hold guard(table.mutex);
      for (const auto& entry : table.entries) if (entry.expiry > now) ++pools[3];
    }
    out.resize(sizeof pools);
    memcpy(out.data(), pools, sizeof pools);
    return 0;
  }
  if (cmd == 0x24 || cmd == 0x34) {
    if (out.size() < 21) return small;
    Entry fresh{};
    if (getrandom(fresh.id, sizeof fresh.id, 0) != sizeof fresh.id) return full;
    fresh.uid = uid;
    fresh.creator = pid;
    fresh.expiry = now + lifetime;
    shm::Hold guard(table.mutex);
    Entry* slot = nullptr;
    unsigned owned = 0;
    for (auto& e : table.entries) {
      if (e.expiry <= now) { if (!slot) slot = &e; continue; }
      if (!memcmp(e.id, fresh.id, sizeof e.id)) return full;
      if (e.creator == pid) ++owned;
    }
    if (!slot || owned >= 128) return full;
    fresh.number = ++table.sequence;
    if (!fresh.number) fresh.number = ++table.sequence;
    *slot = fresh;
    out.assign(21, 0);
    memcpy(out.data(), fresh.id, sizeof fresh.id);
    memcpy(out.data() + 17, &fresh.number, sizeof fresh.number);
    return 0;
  }
  if (in.size() < 24) return bad;
  shm::Hold guard(table.mutex);
  for (auto& e : table.entries) {
    if (e.expiry <= now || memcmp(in.data()+8, e.id, 16)) continue;
    bool owner = e.creator == pid && uid == e.uid;
    if (!owner && (!e.exported || (uid && uid != e.uid))) return missing;
    switch (cmd) {
      case 0x02: // Release. An importer does not own the original.
        if (owner) e = {};
        out.clear();
        return 0;
      case 0x13: // Export only this empty context, never an authorization.
        e.exported = true;
        out.clear();
        return 0;
      case 0x12: case 0x25: {
        if (!e.exported) return missing;
        unsigned bytes = cmd == 0x25 ? 9 : 5;
        if (out.size() < bytes) return small;
        out.assign(bytes, 0);
        out[0] = 1; // The handle exists. This is not a policy verdict.
        if (bytes == 9) memcpy(out.data() + 5, &e.number, sizeof e.number);
        return 0;
      }
      case 0x04: // ACMContextContainsCredentialTypeEx: our slots hold no credentials.
        if (in.size() != 32) return bad;
        if (out.size() < 4) return small;
        out.assign(4, 0);  // Caller reports no credential for this type.
        return 0;
      case 0x06: case 0x09: // Remove from an already empty set.
        out.clear();
        return 0;
      case 0x28: {
        // Clear one empty slot, optionally with a one-byte option. We never
        // accept a write of credential data or treat deletion as approval.
        if (!owner || !out.empty() || (in.size()!=36 && in.size()!=45)) return bad;
        uint32_t key, size, options;
        memcpy(&key,in.data()+24,4);
        memcpy(&size,in.data()+28,4);
        memcpy(&options,in.data()+32,4);
        if (!key || size) return unsupported;
        if (options==0 && in.size()==36) return 0;
        if (options!=1 || in.size()!=45) return bad;
        uint32_t len;
        memcpy(&len,in.data()+40,4);
        return len==1 ? 0 : bad;
      }
      case 0x29: // No context data.
        if (out.size() < 4) return small;
        out.assign(4, 0);
        return 0;
      case 0x03: {
        // The device-owner policies differ only by their suffix (biometrics,
        // watch, companion, and so on). Describe a pending passcode mechanism;
        // this is not an assertion that the policy passed. Only macOS may ask
        // for and verify the password.
        constexpr char prefix[] = "DeviceOwnerAuthentication";
        if (in.size() <= 24 + sizeof prefix - 1 ||
            memcmp(in.data() + 24, prefix, sizeof prefix - 1) ||
            !memchr(in.data() + 24, 0, in.size() - 24)) return unsupported;
        constexpr uint32_t pending[] = {0, 1, 1, 1, 4, 0};
        if (out.size() < sizeof pending) return small;
        out.resize(sizeof pending);
        memcpy(out.data(), pending, sizeof pending);
        return 0;
      }
      default: return unsupported;
    }
  }
  return missing;
}
}
