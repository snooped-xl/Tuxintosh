// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>

// One atomic write to a private Linux FIFO. Native little-endian, fixed
// stride, premultiplied ARGB. Positions and buttons never travel here.
enum { TXCursorMagic = 0x31525543, TXCursorSide = 31 };
typedef struct {
    uint32_t magic;
    uint8_t width, height, hotX, hotY;
    uint32_t pixels[TXCursorSide * TXCursorSide];
} TXCursor;

// Keep the hotspot and every nontransparent pixel, including faint shadows.
// A padded 28x40 Mac arrow fits without resampling once trimmed to 15x22.
static inline int txPackCursor(TXCursor *out, const uint32_t *pixels,
                               int width, int height, int hotX, int hotY) {
    int left = hotX, right = hotX, top = hotY, bottom = hotY;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            if (!(pixels[y * width + x] >> 24)) continue;
            if (x < left) left = x;
            if (x > right) right = x;
            if (y < top) top = y;
            if (y > bottom) bottom = y;
        }
    }
    if (right - left >= TXCursorSide || bottom - top >= TXCursorSide) return 0;
    out->width = right - left + 1;
    out->height = bottom - top + 1;
    out->hotX = hotX - left;
    out->hotY = hotY - top;
    for (int y = top; y <= bottom; ++y)
        for (int x = left; x <= right; ++x)
            out->pixels[(y - top) * TXCursorSide + x - left] = pixels[y * width + x];
    return 1;
}
