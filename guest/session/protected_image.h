// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Only inspect Mach-O load commands. The Intel loader cannot run a
// SG_PROTECTED_VERSION_1 text segment. Preserve normal startup for all
// unrecognized images. The guest session builds without SDK headers.
static int protected_intel_text(int fd) {
  unsigned header[8];
  long long offset = 0;
  if (pread(fd, header, sizeof header, 0) != sizeof header) return 0;
  if (header[0] == 0xbebafeca) {  // FAT_MAGIC, big endian
    unsigned count = __builtin_bswap32(header[1]);
    if (count > 32) return 0;
    for (unsigned i = 0; i < count; ++i) {
      unsigned arch[5];
      if (pread(fd, arch, sizeof arch, 8 + i * sizeof arch) != sizeof arch) return 0;
      if (__builtin_bswap32(arch[0]) != 0x01000007) continue;
      offset = __builtin_bswap32(arch[2]);
      break;
    }
    if (!offset || pread(fd, header, sizeof header, offset) != sizeof header) return 0;
  }
  if (header[0] != 0xfeedfacf || header[1] != 0x01000007 || header[4] > 4096 ||
      header[5] > 1024 * 1024) return 0;
  offset += sizeof header;
  long long end = offset + header[5];
  for (unsigned i = 0; i < header[4]; ++i) {
    unsigned cmd[2];
    if (offset + 8 > end || pread(fd, cmd, sizeof cmd, offset) != sizeof cmd ||
        cmd[1] < 8 || offset + cmd[1] > end) return 0;
    if (cmd[0] == 0x19 && cmd[1] >= 72) {  // LC_SEGMENT_64
      unsigned segment[18];
      if (pread(fd, segment, sizeof segment, offset) != sizeof segment) return 0;
      if (!memcmp(segment + 2, "__TEXT", 7)) return (segment[17] & 8) != 0;
    }
    offset += cmd[1];
  }
  return 0;
}
