// SPDX-License-Identifier: GPL-3.0-or-later
// Test the SDK-free session check against synthetic load commands.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "../guest/session/protected_image.h"

int main(void) {
  FILE* file = tmpfile();
  assert(file);
  int fd = fileno(file);
  unsigned image[8+18] = {0xfeedfacf, 0x01000007, 3, 2, 1, 72, 0, 0, 0x19, 72};
  memcpy(image+10, "__TEXT", 7);
  assert(write(fd, image, sizeof image) == sizeof image);
  assert(!protected_intel_text(fd));
  image[25] = 8;
  assert(pwrite(fd, image, sizeof image, 0) == sizeof image);
  assert(protected_intel_text(fd));

  unsigned fat[] = {0xbebafeca, __builtin_bswap32(2),
                    __builtin_bswap32(0x0100000c),0,0,0,0,
                    __builtin_bswap32(0x01000007),0,__builtin_bswap32(4096),0,0};
  assert(pwrite(fd, fat, sizeof fat, 0) == sizeof fat);
  assert(!protected_intel_text(fd));
  assert(pwrite(fd, image, sizeof image, 4096) == sizeof image);
  assert(protected_intel_text(fd));
  image[9] = 0;
  assert(pwrite(fd, image, sizeof image, 4096) == sizeof image);
  assert(!protected_intel_text(fd));
  fclose(file);
}
