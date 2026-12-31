// SPDX-License-Identifier: GPL-3.0-or-later
// Standalone Metal readback. Run in an isolated guest with sufficient free memory.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, const char *argv[]) {
  @autoreleasepool {
    if (argc != 2 || (strcmp(argv[1], "shared") && strcmp(argv[1], "private") && strcmp(argv[1], "large"))) return 2;
    const BOOL shared = !strcmp(argv[1], "shared");
    // "large" needs 4.25 GiB of free VRAM plus driver and desktop headroom.
    const NSUInteger count = shared ? 88 : (!strcmp(argv[1], "large") ? 68 : 34);
    const NSUInteger bytes = shared ? 12943360 : 64u << 20;
    const MTLResourceOptions storage = shared ? MTLResourceStorageModeShared : MTLResourceStorageModePrivate;
    id<MTLDevice> gpu = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> queue = [gpu newCommandQueue];
    id<MTLBuffer> output = [gpu newBufferWithLength:512*count options:MTLResourceStorageModeShared];
    if (!queue || !output || !output.contents) return 3;
    fprintf(stderr, "METAL %s heap=%llu maxBuffer=%lu\n", argv[1],
            (unsigned long long)gpu.recommendedMaxWorkingSetSize, (unsigned long)gpu.maxBufferLength);
    id<MTLBuffer> blocks[88] = {nil};
    for (unsigned pass = 0; pass < 2; ++pass) @autoreleasepool {
      if (pass) for (NSUInteger i = 0; i < count; i += 2) blocks[i] = nil;
      for (NSUInteger i = 0; i < count; ++i) {
        if (blocks[i]) continue;
        blocks[i] = [gpu newBufferWithLength:bytes options:storage];
        if (!blocks[i] || (shared && !blocks[i].contents)) {
          fprintf(stderr, "FAIL %s pass=%u block=%lu requested=%lu\n", argv[1], pass,
                  (unsigned long)i, (unsigned long)bytes);
          return 4;
        }
      }
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
      if (!blit) return 5;
      for (NSUInteger j = 0; j < count*2; ++j) {
        id<MTLBuffer> block = blocks[j/2];
        NSUInteger offset = j%2 ? bytes-256 : 0;
        uint8_t value = (uint8_t)(1+j+pass*37);
        if (shared) memset((uint8_t *)block.contents+offset, value, 256);
        else [blit fillBuffer:block range:NSMakeRange(offset, 256) value:value];
        [blit copyFromBuffer:block sourceOffset:offset toBuffer:output destinationOffset:256*j size:256];
      }
      [blit endEncoding];
      [cb commit];
      [cb waitUntilCompleted];
      if (cb.status != MTLCommandBufferStatusCompleted) return 6;
      for (NSUInteger b = 0; b < 512*count; ++b) {
        if (((uint8_t *)output.contents)[b] != (uint8_t)(1+b/256+pass*37)) {
          fprintf(stderr, "FAIL %s pass=%u mismatch at %lu\n",argv[1],pass,(unsigned long)b);
          return 7;
        }
      }
      fprintf(stderr, "PASS %s pass=%u live=%lu allocated=%lu verified=%lu\n", argv[1], pass,
              (unsigned long)(count*bytes), (unsigned long)gpu.currentAllocatedSize, (unsigned long)(512*count));
      if (!pass) sleep(1);  // allow a sample of device residency
    }
  }
  return 0;
}
