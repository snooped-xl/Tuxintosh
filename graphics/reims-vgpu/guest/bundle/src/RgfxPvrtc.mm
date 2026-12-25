// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later
#import "RgfxPvrtc.h"
#include "RgfxLog.hpp"

#import <objc/runtime.h>
#include <mutex>

// Metal's block order and integer interpolation: metal2vulkan's conformance cases
// pvrtc_cpu_order and pvrtc_rows and the measured rules in bind/pvrtc_decode.rs. Keep both
// operations on the GPU: the source may be Private or written earlier in this command buffer.
static NSString *const source = @R"(
#include <metal_stdlib>
using namespace metal;

uint indexOf(uint2 p, uint2 size, uint pitch)
{
	if (pitch) return p.y * pitch + p.x;
	// Interleave y first, then append the longer axis's remaining bits.
	uint i = 0, bit = 1;
	for (uint b = 1; b < max(size.x, size.y); b <<= 1) {
		if (b < size.y) { if (p.y & b) i |= bit; bit <<= 1; }
		if (b < size.x) { if (p.x & b) i |= bit; bit <<= 1; }
	}
	return i;
}

kernel void pvrtc_copy(device const uint2 *src [[buffer(0)]], device uint2 *dst [[buffer(1)]],
                       constant uint4 &shape [[buffer(2)]], uint2 p [[thread_position_in_grid]])
{
	if (all(p < shape.xy))
		dst[indexOf(p, shape.xy, shape.w)] = src[indexOf(p, shape.xy, shape.z)];
}

// Widen the endpoints to RGB555, A4. A's low bit selects the modulation mode.
uint4 color(uint v, bool a)
{
	if (v & 0x8000) {
		uint b = v & 31;
		return uint4((v >> 10) & 31, (v >> 5) & 31, a ? (b & 30) | (b >> 4) : b, 15);
	}
	uint3 rgb = uint3(v >> 8, v >> 4, v) & 15;
	uint3 wide = (rgb << 1) | (rgb >> 3);
	if (a) wide.b = ((rgb.b & 14) << 1) | (rgb.b >> 2);
	return uint4(wide, (v >> 11) & 14);
}

uint4 upscale(uint4 endpoints, bool a, uint2 f, uint w)
{
	uint4 top = color(endpoints.x, a) * (w - f.x) + color(endpoints.y, a) * f.x;
	uint4 bottom = color(endpoints.z, a) * (w - f.x) + color(endpoints.w, a) * f.x;
	uint4 v = top * (4 - f.y) + bottom * f.y;
	if (w == 8) v >>= 1;
	return uint4((v.rgb >> 1) + (v.rgb >> 6), v.a + (v.a >> 4));
}

uint weight(uint i) { return i == 0 ? 0 : i == 1 ? 3 : i == 2 ? 5 : 8; }

// A 2bpp block either codes every texel with one bit, or the even checkerboard with two.
uint stored(device const uint2 *blocks, uint2 p, uint2 n)
{
	uint2 t = blocks[((p.y / 4) % n.y) * n.x + (p.x / 8) % n.x];
	uint i = (p.y % 4) * 8 + p.x % 8;
	if (!(t.y & 1)) return ((t.x >> i) & 1) * 8;
	uint bits = t.x;
	if (bits & 1) bits = (bits & ~(1u << 20)) | ((bits >> 1) & (1u << 20));
	bits = (bits & ~1u) | ((bits >> 1) & 1);
	return weight((bits >> (i & ~1u)) & 3);
}

kernel void pvrtc_decode(device const uint2 *blocks [[buffer(0)]],
                         constant uint4 &shape [[buffer(1)]],
                         texture2d<float, access::write> out [[texture(0)]],
                         uint2 p [[thread_position_in_grid]])
{
	if (any(p >= shape.xy)) return;
	uint w = shape.z;
	uint2 block = uint2(w, 4);
	uint2 n = (shape.xy + block - 1) / block;
	// Four block centres around the texel, wrapping on each axis independently.
	uint2 q = p + block / 2;
	uint2 hi = (q / block) % n, lo = (hi + n - 1) % n;
	uint4 ends = uint4(blocks[lo.y*n.x + lo.x].y, blocks[lo.y*n.x + hi.x].y,
	                   blocks[hi.y*n.x + lo.x].y, blocks[hi.y*n.x + hi.x].y);
	uint4 a = upscale(ends & 65535, true, q % block, w);
	uint4 b = upscale(ends >> 16, false, q % block, w);
	uint2 t = blocks[(p.y / 4) * n.x + p.x / w];
	bool punch = false;
	uint m;
	if (w == 4) {
		uint i = (t.x >> (2 * ((p.y % 4) * 4 + p.x % 4))) & 3;
		punch = (t.y & 1) && i == 2;
		m = (t.y & 1) && (i == 1 || i == 2) ? 4 : weight(i);
	} else if ((t.y & 1) && ((p.x + p.y) & 1)) {
		uint h = stored(blocks, p + uint2(n.x * 8 - 1, 0), n) + stored(blocks, p + uint2(1, 0), n);
		uint v = stored(blocks, p + uint2(0, n.y * 4 - 1), n) + stored(blocks, p + uint2(0, 1), n);
		m = (t.x & 1) ? (((t.x & (1 << 20)) ? v : h) + 1) / 2 : (h + v + 2) / 4;
	} else {
		m = stored(blocks, p, n);
	}
	uint4 c = (a * (8 - m) + b * m) >> 3;
	if (!shape.w) c.a = 255;
	else if (punch) c.a = 0;
	out.write(float4(c) / 255.0f, p);
}
)";

// Like the bundle's turned surfaces, use the device's own compiler, once per device.
static NSArray<id<MTLComputePipelineState>> *pipelines(id<MTLDevice> device)
{
	static char key;
	static std::mutex lock;
	std::lock_guard<std::mutex> hold(lock);
	NSArray *states = objc_getAssociatedObject(device, &key);
	if (states == nil) {
		NSError *error = nil;
		id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
		NSMutableArray *made = [NSMutableArray array];
		for (NSString *name in @[@"pvrtc_copy", @"pvrtc_decode"]) {
			id<MTLFunction> fn = [library newFunctionWithName:name];
			id<MTLComputePipelineState> state = fn ? [device newComputePipelineStateWithFunction:fn error:&error] : nil;
			if (!state) {
				rgfxLogLine(@"RGFX: no PVRTC pipeline for %@: %@", name, error);
				break;
			}
			[made addObject:state];
		}
		states = [made copy];
		objc_setAssociatedObject(device, &key, states, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	return states;
}

bool rgfxPvrtcAvailable(id<MTLDevice> device)
{
	return pipelines(device).count == 2;
}

static void dispatch(id<MTLComputeCommandEncoder> enc, NSUInteger w, NSUInteger h)
{
	[enc dispatchThreadgroups:MTLSizeMake((w + 7) / 8, (h + 7) / 8, 1)
	    threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
	[enc endEncoding];
}

void rgfxPvrtcCopy(id<MTLCommandBuffer> cb, RgfxPvrtcRegion src, RgfxPvrtcRegion dst,
                   MTLSize size, MTLPixelFormat format, id<MTLTexture> decoded, NSUInteger levelOffset)
{
	const unsigned w = rgfxPvrtcWidth(format);
	const NSUInteger cols = (size.width + w - 1) / w, rows = (size.height + 3) / 4;
	auto fits = [&](RgfxPvrtcRegion r) {
		if ((r.offset | r.pitch) % 8 || r.offset > r.buffer.length)
			return false;
		if (!r.pitch && ((cols & (cols - 1)) || (rows & (rows - 1))))
			return false; // only power-of-two rectangles have a packed Morton order
		const NSUInteger pitch = r.pitch ? r.pitch : cols * 8;
		const NSUInteger bytes = r.buffer.length - r.offset;
		return pitch >= cols * 8 && pitch <= UINT32_MAX && bytes >= cols * 8 &&
		       rows - 1 <= (bytes - cols * 8) / pitch;
	};
	if (!cols || !rows || size.depth != 1 || !fits(src) || !fits(dst)) {
		rgfxLogLine(@"RGFX: invalid PVRTC block copy");
		return;
	}
	NSArray<id<MTLComputePipelineState>> *states = pipelines(cb.device);
	const uint32_t copy[] = {uint32_t(cols), uint32_t(rows), uint32_t(src.pitch / 8), uint32_t(dst.pitch / 8)};
	id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
	[enc setComputePipelineState:states[0]];
	[enc setBuffer:src.buffer offset:src.offset atIndex:0];
	[enc setBuffer:dst.buffer offset:dst.offset atIndex:1];
	[enc setBytes:copy length:sizeof copy atIndex:2];
	dispatch(enc, cols, rows);
	if (!decoded) return;

	// Even a partial write affects adjacent blocks, including at the opposite edge.
	const uint32_t shape[] = {uint32_t(decoded.width), uint32_t(decoded.height), w, uint32_t(format & 4)};
	enc = [cb computeCommandEncoder];
	[enc setComputePipelineState:states[1]];
	[enc setBuffer:dst.buffer offset:levelOffset atIndex:0];
	[enc setBytes:shape length:sizeof shape atIndex:1];
	[enc setTexture:decoded atIndex:0];
	dispatch(enc, decoded.width, decoded.height);
}
