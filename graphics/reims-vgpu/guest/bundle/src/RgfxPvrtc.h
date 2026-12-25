// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later
#pragma once

#import <Metal/Metal.h>

inline bool rgfxPvrtc(MTLPixelFormat format)
{
	return format >= MTLPixelFormatPVRTC_RGB_2BPP && format <= MTLPixelFormatPVRTC_RGBA_4BPP_sRGB;
}

// Metal's eight consecutive PVRTC1 formats have sRGB, 4bpp and alpha in bits 0, 1 and 2.
inline unsigned rgfxPvrtcWidth(MTLPixelFormat format)
{
	return (format & 2) ? 4 : 8;
}

inline MTLPixelFormat rgfxPvrtcFormat(MTLPixelFormat format)
{
	return (format & 1) ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm;
}

// A rectangle of 64-bit blocks in a buffer. A zero pitch denotes a whole level in Metal's
// native (Morton) order. The texture itself keeps its blocks in rows, including in tiny mips.
struct RgfxPvrtcRegion {
	id<MTLBuffer> buffer;
	NSUInteger offset, pitch;
};

// Both kernels are required before offering a texture. Copies to a texture also decode the
// destination level into its linear RGBA8 view; copies out read the original blocks instead.
bool rgfxPvrtcAvailable(id<MTLDevice> device);
void rgfxPvrtcCopy(id<MTLCommandBuffer> cb, RgfxPvrtcRegion src, RgfxPvrtcRegion dst,
                   MTLSize size, MTLPixelFormat format, id<MTLTexture> decoded, NSUInteger levelOffset);
