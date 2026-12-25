// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later
// RgfxSeparateDepthStencil: see RgfxSeparateDepthStencil.h.

#import "RgfxSeparateDepthStencil.h"
#import "RgfxTexture.h"

#import <objc/runtime.h>

#include <algorithm>
#include <atomic>
#include <mutex>

#include "RgfxLog.hpp"

namespace {

bool isDepthFormat(MTLPixelFormat f)
{
	// Only unify 32-bit float depth formats onto Depth32Float_Stencil8 so depth comparisons
	// (including MTLCompareFunctionEqual across depth prepasses) stay bit-exact. Fixed-point
	// formats such as Depth16Unorm are left untouched rather than lossily promoted to float32.
	return f == MTLPixelFormatDepth32Float || f == MTLPixelFormatDepth32Float_Stencil8;
}

bool isStencilFormat(MTLPixelFormat f)
{
	return f == MTLPixelFormatStencil8 || f == MTLPixelFormatDepth24Unorm_Stencil8 ||
	       f == MTLPixelFormatDepth32Float_Stencil8 || f == MTLPixelFormatX24_Stencil8 ||
	       f == MTLPixelFormatX32_Stencil8;
}

NSUInteger sliceCountOf(id<MTLTexture> t)
{
	switch (t.textureType) {
	case MTLTextureTypeCube:
		return 6;
	case MTLTextureTypeCubeArray:
		return 6 * std::max<NSUInteger>(1, t.arrayLength);
	case MTLTextureType1DArray:
	case MTLTextureType2DArray:
	case MTLTextureType2DMultisampleArray:
		return std::max<NSUInteger>(1, t.arrayLength);
	default:
		return 1;
	}
}

bool canShaderRead(id<MTLTexture> t)
{
	const MTLTextureUsage u = t.usage;
	if (u == MTLTextureUsageUnknown || (u & MTLTextureUsageShaderRead) != 0)
		return true;
	return [t isKindOfClass:[RgfxTexture class]] && [(RgfxTexture *)t rgfxHostShaderReadable];
}

MTLStoreAction combinedStoreFor(MTLStoreAction action)
{
	if (action == MTLStoreActionMultisampleResolve ||
	    action == MTLStoreActionStoreAndMultisampleResolve)
		return MTLStoreActionStore;
	return action;
}

} // namespace

void rgfxUnifyDepthStencilFormats(MTLPixelFormat depth, MTLPixelFormat stencil,
                                  uint32_t *outDepth, uint32_t *outStencil)
{
	if (depth != stencil && isDepthFormat(depth) && isStencilFormat(stencil)) {
		const uint32_t combined = static_cast<uint32_t>(MTLPixelFormatDepth32Float_Stencil8);
		*outDepth = combined;
		*outStencil = combined;
		return;
	}
	*outDepth = static_cast<uint32_t>(depth);
	*outStencil = static_cast<uint32_t>(stencil);
}

@interface RgfxSeparateDepthStencil : NSObject
@property(nonatomic, strong) id<MTLTexture> combined;
@property(nonatomic, assign) NSUInteger width;
@property(nonatomic, assign) NSUInteger height;
@property(nonatomic, assign) NSUInteger samples;
@property(nonatomic, assign) NSUInteger layers;

@property(nonatomic, strong, nullable) id<MTLTexture> depthTexture;
@property(nonatomic, assign) NSUInteger depthLevel;
@property(nonatomic, assign) NSUInteger depthSlice;
@property(nonatomic, strong, nullable) id<MTLTexture> depthResolveTexture;
@property(nonatomic, assign) NSUInteger depthResolveLevel;
@property(nonatomic, assign) NSUInteger depthResolveSlice;
@property(nonatomic, assign) MTLMultisampleDepthResolveFilter depthResolveFilter;
@property(nonatomic, assign) MTLStoreAction depthStoreAction;

@property(nonatomic, strong, nullable) id<MTLTexture> stencilTexture;
@property(nonatomic, assign) NSUInteger stencilLevel;
@property(nonatomic, assign) NSUInteger stencilSlice;
@property(nonatomic, strong, nullable) id<MTLTexture> stencilResolveTexture;
@property(nonatomic, assign) NSUInteger stencilResolveLevel;
@property(nonatomic, assign) NSUInteger stencilResolveSlice;
@property(nonatomic, assign) MTLMultisampleStencilResolveFilter stencilResolveFilter;
@property(nonatomic, assign) MTLStoreAction stencilStoreAction;
@end

@implementation RgfxSeparateDepthStencil
@end

// Scratch textures and buffers held by a command buffer: reusable across sequential passes in the
// same command buffer, and returned to the bounded global free-list once the command buffer retires.
@interface RgfxDepthStencilCmdScratch : NSObject
@property(nonatomic, strong) NSMutableArray<id<MTLTexture>> *idleTextures;
@property(nonatomic, strong) NSMutableArray<id<MTLBuffer>> *idleBuffers;
@end

@implementation RgfxDepthStencilCmdScratch
- (instancetype)init
{
	self = [super init];
	if (self != nil) {
		_idleTextures = [NSMutableArray array];
		_idleBuffers = [NSMutableArray array];
	}
	return self;
}
@end

namespace {

constexpr NSUInteger kMaxPooledTextures = 8;
constexpr NSUInteger kMaxPooledBuffers = 8;
const char kCmdScratchKey = 0;

std::mutex gPoolLock;
NSMutableArray<id<MTLTexture>> *gFreeTextures = nil;
NSMutableArray<id<MTLBuffer>> *gFreeBuffers = nil;
std::atomic<bool> gLoggedOnce{false};

bool matchesCombinedShape(id<MTLTexture> t, id<MTLDevice> device, MTLTextureType type,
                          NSUInteger width, NSUInteger height, NSUInteger samples,
                          NSUInteger layers)
{
	return t.device == device && t.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 &&
	       t.textureType == type && t.width == width && t.height == height &&
	       t.sampleCount == samples && std::max<NSUInteger>(1, t.arrayLength) == layers;
}

RgfxDepthStencilCmdScratch *scratchForCommandBuffer(id<MTLCommandBuffer> buffer)
{
	RgfxDepthStencilCmdScratch *s = objc_getAssociatedObject(buffer, &kCmdScratchKey);
	if (s != nil)
		return s;
	s = [RgfxDepthStencilCmdScratch new];
	objc_setAssociatedObject(buffer, &kCmdScratchKey, s, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	[buffer addCompletedHandler:^(id<MTLCommandBuffer> _Nonnull done) {
		(void)done;
		std::lock_guard<std::mutex> hold(gPoolLock);
		if (gFreeTextures == nil)
			gFreeTextures = [NSMutableArray array];
		for (id<MTLTexture> tex in s.idleTextures) {
			if (gFreeTextures.count >= kMaxPooledTextures)
				[gFreeTextures removeObjectAtIndex:0];
			[gFreeTextures addObject:tex];
		}
		[s.idleTextures removeAllObjects];
		if (gFreeBuffers == nil)
			gFreeBuffers = [NSMutableArray array];
		for (id<MTLBuffer> buf in s.idleBuffers) {
			if (gFreeBuffers.count >= kMaxPooledBuffers)
				[gFreeBuffers removeObjectAtIndex:0];
			[gFreeBuffers addObject:buf];
		}
		[s.idleBuffers removeAllObjects];
	}];
	return s;
}

id<MTLTexture> acquireCombinedTexture(id<MTLCommandBuffer> buffer, NSUInteger width,
                                      NSUInteger height, NSUInteger samples, NSUInteger layers)
{
	id<MTLDevice> device = buffer.device;
	const MTLTextureType type =
	    samples > 1 ? (layers > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample)
	                : (layers > 1 ? MTLTextureType2DArray : MTLTextureType2D);
	RgfxDepthStencilCmdScratch *s = scratchForCommandBuffer(buffer);
	for (NSUInteger i = 0; i < s.idleTextures.count; i++) {
		id<MTLTexture> cand = s.idleTextures[i];
		if (matchesCombinedShape(cand, device, type, width, height, samples, layers)) {
			[s.idleTextures removeObjectAtIndex:i];
			return cand;
		}
	}
	{
		std::lock_guard<std::mutex> hold(gPoolLock);
		for (NSUInteger i = 0; gFreeTextures != nil && i < gFreeTextures.count; i++) {
			id<MTLTexture> cand = gFreeTextures[i];
			if (matchesCombinedShape(cand, device, type, width, height, samples, layers)) {
				[gFreeTextures removeObjectAtIndex:i];
				return cand;
			}
		}
	}
	MTLTextureDescriptor *td = [MTLTextureDescriptor new];
	td.textureType = type;
	td.pixelFormat = MTLPixelFormatDepth32Float_Stencil8;
	td.width = width;
	td.height = height;
	td.sampleCount = samples;
	td.arrayLength = layers;
	td.mipmapLevelCount = 1;
	td.storageMode = MTLStorageModePrivate;
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	return [device newTextureWithDescriptor:td];
}

void recycleCombinedTexture(id<MTLCommandBuffer> buffer, id<MTLTexture> tex)
{
	if (tex == nil)
		return;
	RgfxDepthStencilCmdScratch *s = scratchForCommandBuffer(buffer);
	[s.idleTextures addObject:tex];
}

id<MTLBuffer> acquireScratchBuffer(id<MTLCommandBuffer> buffer, NSUInteger minBytes)
{
	id<MTLDevice> device = buffer.device;
	const NSUInteger aligned = std::max<NSUInteger>(256, (minBytes + 255) & ~NSUInteger(255));
	RgfxDepthStencilCmdScratch *s = scratchForCommandBuffer(buffer);
	for (NSUInteger i = 0; i < s.idleBuffers.count; i++) {
		id<MTLBuffer> cand = s.idleBuffers[i];
		if (cand.device == device && cand.length >= aligned) {
			[s.idleBuffers removeObjectAtIndex:i];
			return cand;
		}
	}
	{
		std::lock_guard<std::mutex> hold(gPoolLock);
		for (NSUInteger i = 0; gFreeBuffers != nil && i < gFreeBuffers.count; i++) {
			id<MTLBuffer> cand = gFreeBuffers[i];
			if (cand.device == device && cand.length >= aligned) {
				[gFreeBuffers removeObjectAtIndex:i];
				return cand;
			}
		}
	}
	return [device newBufferWithLength:aligned options:MTLResourceStorageModePrivate];
}

void recycleScratchBuffer(id<MTLCommandBuffer> buffer, id<MTLBuffer> buf)
{
	if (buf == nil)
		return;
	RgfxDepthStencilCmdScratch *s = scratchForCommandBuffer(buffer);
	[s.idleBuffers addObject:buf];
}

static NSString *const kRgfxDepthStencilSource = @R"(
#include <metal_stdlib>
using namespace metal;

struct RgfxDsVertex { float4 position [[position]]; };
struct RgfxDsFragOut { float depth [[depth(any)]]; };

vertex RgfxDsVertex rgfx_ds_vertex(uint vid [[vertex_id]])
{
	float2 p = float2(float((vid << 1) & 2), float(vid & 2));
	RgfxDsVertex out;
	out.position = float4(p * 2.0 - 1.0, 0.0, 1.0);
	return out;
}

fragment RgfxDsFragOut rgfx_ds_copy_2d(RgfxDsVertex in [[stage_in]],
                                       depth2d<float, access::read> src [[texture(0)]])
{
	uint2 s = uint2(in.position.xy);
	uint w = src.get_width(), h = src.get_height();
	RgfxDsFragOut out;
	out.depth = src.read(min(s, uint2(w - 1, h - 1)));
	return out;
}

fragment RgfxDsFragOut rgfx_ds_copy_ms(RgfxDsVertex in [[stage_in]],
                                       uint sid [[sample_id]],
                                       depth2d_ms<float, access::read> src [[texture(0)]])
{
	uint2 s = uint2(in.position.xy);
	uint w = src.get_width(), h = src.get_height();
	uint n = src.get_num_samples();
	RgfxDsFragOut out;
	out.depth = src.read(min(s, uint2(w - 1, h - 1)), min(sid, n - 1));
	return out;
}

fragment RgfxDsFragOut rgfx_ds_copy_ms_array(RgfxDsVertex in [[stage_in]],
                                             uint sid [[sample_id]],
                                             depth2d_ms_array<float, access::read> src [[texture(0)]],
                                             constant uint &slice [[buffer(0)]])
{
	uint2 s = uint2(in.position.xy);
	uint w = src.get_width(), h = src.get_height();
	uint n = src.get_num_samples();
	RgfxDsFragOut out;
	out.depth = src.read(min(s, uint2(w - 1, h - 1)), slice, min(sid, n - 1));
	return out;
}

struct RgfxDepthResolveArgs {
	uint mode;
	uint slice;
};

fragment RgfxDsFragOut rgfx_ds_resolve_ms(RgfxDsVertex in [[stage_in]],
                                          depth2d_ms<float, access::read> src [[texture(0)]],
                                          constant RgfxDepthResolveArgs &args [[buffer(0)]])
{
	uint2 s = uint2(in.position.xy);
	uint w = src.get_width(), h = src.get_height();
	uint2 c = min(s, uint2(w - 1, h - 1));
	uint n = src.get_num_samples();
	float d = src.read(c, 0);
	if (args.mode == 1) {
		for (uint i = 1; i < n; i++)
			d = min(d, src.read(c, i));
	} else if (args.mode == 2) {
		for (uint i = 1; i < n; i++)
			d = max(d, src.read(c, i));
	}
	RgfxDsFragOut out;
	out.depth = d;
	return out;
}

fragment RgfxDsFragOut rgfx_ds_resolve_ms_array(RgfxDsVertex in [[stage_in]],
                                                depth2d_ms_array<float, access::read> src [[texture(0)]],
                                                constant RgfxDepthResolveArgs &args [[buffer(0)]])
{
	uint2 s = uint2(in.position.xy);
	uint w = src.get_width(), h = src.get_height();
	uint2 c = min(s, uint2(w - 1, h - 1));
	uint n = src.get_num_samples();
	float d = src.read(c, args.slice, 0);
	if (args.mode == 1) {
		for (uint i = 1; i < n; i++)
			d = min(d, src.read(c, args.slice, i));
	} else if (args.mode == 2) {
		for (uint i = 1; i < n; i++)
			d = max(d, src.read(c, args.slice, i));
	}
	RgfxDsFragOut out;
	out.depth = d;
	return out;
}

struct RgfxStencilResolveParams {
	uint width;
	uint height;
	uint samples;
	uint mode;
	uint slice;
};

kernel void rgfx_resolve_s8_s0(device const uchar *src [[buffer(0)]],
                               device uchar *dst [[buffer(1)]],
                               constant RgfxStencilResolveParams &p [[buffer(2)]],
                               uint2 gid [[thread_position_in_grid]])
{
	if (gid.x >= p.width || gid.y >= p.height)
		return;
	uint idx = gid.y * p.width + gid.x;
	dst[idx] = src[idx * p.samples];
}

kernel void rgfx_resolve_s8_depth(device const uchar *src [[buffer(0)]],
                                  device uchar *dst [[buffer(1)]],
                                  constant RgfxStencilResolveParams &p [[buffer(2)]],
                                  depth2d_ms<float, access::read> depth [[texture(0)]],
                                  uint2 gid [[thread_position_in_grid]])
{
	if (gid.x >= p.width || gid.y >= p.height)
		return;
	uint chosen = 0;
	if (p.mode != 0 && p.samples > 1) {
		float best = depth.read(gid, 0);
		for (uint i = 1; i < p.samples; i++) {
			float d = depth.read(gid, i);
			if ((p.mode == 1 && d < best) || (p.mode == 2 && d > best)) {
				best = d;
				chosen = i;
			}
		}
	}
	uint idx = gid.y * p.width + gid.x;
	dst[idx] = src[idx * p.samples + chosen];
}

kernel void rgfx_resolve_s8_depth_array(device const uchar *src [[buffer(0)]],
                                        device uchar *dst [[buffer(1)]],
                                        constant RgfxStencilResolveParams &p [[buffer(2)]],
                                        depth2d_ms_array<float, access::read> depth [[texture(0)]],
                                        uint2 gid [[thread_position_in_grid]])
{
	if (gid.x >= p.width || gid.y >= p.height)
		return;
	uint chosen = 0;
	if (p.mode != 0 && p.samples > 1) {
		float best = depth.read(gid, p.slice, 0);
		for (uint i = 1; i < p.samples; i++) {
			float d = depth.read(gid, p.slice, i);
			if ((p.mode == 1 && d < best) || (p.mode == 2 && d > best)) {
				best = d;
				chosen = i;
			}
		}
	}
	uint idx = gid.y * p.width + gid.x;
	dst[idx] = src[idx * p.samples + chosen];
}
)";

struct HelperCache {
	std::mutex lock;
	__weak id<MTLDevice> device = nil;
	bool libraryTried = false;
	id<MTLLibrary> library = nil;
	id<MTLDepthStencilState> depthWriteState = nil;
	NSMutableDictionary<NSString *, id<MTLComputePipelineState>> *computePipelines = nil;
	NSMutableDictionary<NSString *, id<MTLRenderPipelineState>> *renderPipelines = nil;

	void ensureDeviceLocked(id<MTLDevice> dev)
	{
		id<MTLDevice> held = device;
		if (held == dev && held != nil)
			return;
		device = dev;
		libraryTried = false;
		library = nil;
		depthWriteState = nil;
		computePipelines = [NSMutableDictionary dictionary];
		renderPipelines = [NSMutableDictionary dictionary];
	}

	id<MTLLibrary> libraryLocked(id<MTLDevice> dev)
	{
		ensureDeviceLocked(dev);
		if (!libraryTried) {
			libraryTried = true;
			NSError *error = nil;
			library = [dev newLibraryWithSource:kRgfxDepthStencilSource options:nil error:&error];
			if (library == nil)
				rgfxLogLine(@"RGFX: separate depth-stencil helper library did not compile: %@",
				            error);
		}
		return library;
	}
};

HelperCache &helpers()
{
	static HelperCache cache;
	return cache;
}

id<MTLDepthStencilState> depthAlwaysWriteState(id<MTLDevice> device)
{
	HelperCache &c = helpers();
	std::lock_guard<std::mutex> hold(c.lock);
	c.ensureDeviceLocked(device);
	if (c.depthWriteState == nil) {
		MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
		d.depthCompareFunction = MTLCompareFunctionAlways;
		d.depthWriteEnabled = YES;
		c.depthWriteState = [device newDepthStencilStateWithDescriptor:d];
	}
	return c.depthWriteState;
}

id<MTLComputePipelineState> computePipeline(id<MTLDevice> device, NSString *name)
{
	HelperCache &c = helpers();
	std::lock_guard<std::mutex> hold(c.lock);
	id<MTLLibrary> lib = c.libraryLocked(device);
	if (lib == nil)
		return nil;
	id<MTLComputePipelineState> state = c.computePipelines[name];
	if (state != nil)
		return state;
	id<MTLFunction> fn = [lib newFunctionWithName:name];
	if (fn == nil)
		return nil;
	NSError *error = nil;
	state = [device newComputePipelineStateWithFunction:fn error:&error];
	if (state == nil) {
		rgfxLogLine(@"RGFX: no depth-stencil compute pipeline %@: %@", name, error);
		return nil;
	}
	c.computePipelines[name] = state;
	return state;
}

id<MTLRenderPipelineState> depthRenderPipeline(id<MTLDevice> device, NSString *fragName,
                                               MTLPixelFormat depthFormat, NSUInteger samples)
{
	HelperCache &c = helpers();
	std::lock_guard<std::mutex> hold(c.lock);
	id<MTLLibrary> lib = c.libraryLocked(device);
	if (lib == nil)
		return nil;
	NSString *key = [NSString stringWithFormat:@"%@:%lu:%lu", fragName,
	                                           (unsigned long)depthFormat, (unsigned long)samples];
	id<MTLRenderPipelineState> state = c.renderPipelines[key];
	if (state != nil)
		return state;
	MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
	d.label = @"RGFX separate depth-stencil";
	d.vertexFunction = [lib newFunctionWithName:@"rgfx_ds_vertex"];
	d.fragmentFunction = [lib newFunctionWithName:fragName];
	d.rasterSampleCount = samples;
	d.depthAttachmentPixelFormat = depthFormat;
	NSError *error = nil;
	state = [device newRenderPipelineStateWithDescriptor:d error:&error];
	if (state == nil) {
		rgfxLogLine(@"RGFX: no depth-stencil render pipeline %@: %@", key, error);
		return nil;
	}
	c.renderPipelines[key] = state;
	return state;
}

id<MTLTexture> singleSlice2DView(id<MTLTexture> tex, NSUInteger level, NSUInteger slice,
                                 bool multisample)
{
	const MTLTextureType want = multisample ? MTLTextureType2DMultisample : MTLTextureType2D;
	if (tex.textureType == want && level == 0 && slice == 0 && tex.mipmapLevelCount == 1)
		return tex;
	return [tex newTextureViewWithPixelFormat:tex.pixelFormat
	                              textureType:want
	                                   levels:NSMakeRange(level, 1)
	                                   slices:NSMakeRange(slice, 1)];
}

// Combined multisample depth+stencil textures bind depth as their primary sampled aspect in
// metal2vulkan (blit/samples.rs rejects direct stencil readback with MultisampleStencilBesideDepth).
// Read multisample stencil through an X32_Stencil8 / X24_Stencil8 view, whose sampled aspect is
// STENCIL.
id<MTLTexture> stencilReadSource(id<MTLTexture> src, NSUInteger *ioLevel, NSUInteger *ioSlice,
                                 NSUInteger samples)
{
	if (samples <= 1 ||
	    (src.pixelFormat != MTLPixelFormatDepth32Float_Stencil8 &&
	     src.pixelFormat != MTLPixelFormatDepth24Unorm_Stencil8))
		return src;
	const MTLPixelFormat viewFmt = src.pixelFormat == MTLPixelFormatDepth24Unorm_Stencil8
	                                   ? MTLPixelFormatX24_Stencil8
	                                   : MTLPixelFormatX32_Stencil8;
	if (src.textureType == MTLTextureType2DMultisample) {
		id<MTLTexture> view = [src newTextureViewWithPixelFormat:viewFmt
		                                             textureType:MTLTextureType2DMultisample
		                                                  levels:NSMakeRange(*ioLevel, 1)
		                                                  slices:NSMakeRange(0, 1)];
		*ioLevel = 0;
		*ioSlice = 0;
		return view;
	}
	if (src.textureType == MTLTextureType2DMultisampleArray) {
		const NSUInteger slices = std::max<NSUInteger>(1, src.arrayLength);
		id<MTLTexture> view = [src newTextureViewWithPixelFormat:viewFmt
		                                             textureType:MTLTextureType2DMultisampleArray
		                                                  levels:NSMakeRange(*ioLevel, 1)
		                                                  slices:NSMakeRange(0, slices)];
		*ioLevel = 0;
		return view;
	}
	return nil;
}

struct DepthResolveArgs {
	uint32_t mode;
	uint32_t slice;
};

bool drawDepthPass(id<RgfxTurnBuffer> buffer, id<MTLTexture> src, NSUInteger srcLevel,
                   NSUInteger srcSlice, id<MTLTexture> dst, NSUInteger dstLevel,
                   NSUInteger dstSlice, NSUInteger width, NSUInteger height, NSString *fragName,
                   NSUInteger dstSamples, const void *fragBytes, NSUInteger fragBytesLen)
{
	if (!canShaderRead(src))
		return false;
	const NSUInteger dstW = std::max<NSUInteger>(1, dst.width >> dstLevel);
	const NSUInteger dstH = std::max<NSUInteger>(1, dst.height >> dstLevel);
	const NSUInteger drawW = std::min(width, dstW);
	const NSUInteger drawH = std::min(height, dstH);
	if (drawW == 0 || drawH == 0)
		return true;
	const bool srcMs = src.sampleCount > 1;
	const bool srcMsArray = src.textureType == MTLTextureType2DMultisampleArray;
	id<MTLTexture> srcView = (srcMs && srcMsArray && srcLevel == 0 && src.mipmapLevelCount == 1)
	                             ? src
	                             : (srcMs && srcMsArray
	                                    ? [src newTextureViewWithPixelFormat:src.pixelFormat
	                                                             textureType:MTLTextureType2DMultisampleArray
	                                                                  levels:NSMakeRange(srcLevel, 1)
	                                                                  slices:NSMakeRange(0, std::max<NSUInteger>(1, src.arrayLength))]
	                                    : singleSlice2DView(src, srcLevel, srcSlice, srcMs));
	if (srcView == nil)
		return false;
	id<MTLRenderPipelineState> pso =
	    depthRenderPipeline(buffer.device, fragName, dst.pixelFormat, dstSamples);
	id<MTLDepthStencilState> dss = depthAlwaysWriteState(buffer.device);
	if (pso == nil || dss == nil)
		return false;
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.depthAttachment.texture = dst;
	rp.depthAttachment.level = dstLevel;
	rp.depthAttachment.slice = dstSlice;
	// Preserve untouched texels outside the pass's constrained render area.
	rp.depthAttachment.loadAction =
	    (drawW < dstW || drawH < dstH) ? MTLLoadActionLoad : MTLLoadActionDontCare;
	rp.depthAttachment.storeAction = MTLStoreActionStore;
	id<MTLRenderCommandEncoder> enc = [buffer rgfxRenderEncoder:rp rotateTargets:NO];
	if (enc == nil)
		return false;
	enc.label = @"RGFX transfer separate depth";
	[enc setRenderPipelineState:pso];
	[enc setDepthStencilState:dss];
	[enc setViewport:(MTLViewport){0.0, 0.0, static_cast<double>(drawW), static_cast<double>(drawH),
	                               0.0, 1.0}];
	[enc setScissorRect:(MTLScissorRect){0, 0, drawW, drawH}];
	[enc setFragmentTexture:srcView atIndex:0];
	if (fragBytes != nullptr && fragBytesLen > 0)
		[enc setFragmentBytes:fragBytes length:fragBytesLen atIndex:0];
	[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	[enc endEncoding];
	return true;
}

bool copyDepthPlane(id<RgfxTurnBuffer> buffer, id<MTLTexture> src, NSUInteger srcLevel,
                    NSUInteger srcSlice, id<MTLTexture> dst, NSUInteger dstLevel,
                    NSUInteger dstSlice, NSUInteger width, NSUInteger height, NSUInteger samples)
{
	if (width == 0 || height == 0)
		return true;
	if (samples > 1) {
		if (src.textureType == MTLTextureType2DMultisampleArray) {
			const uint32_t slice = static_cast<uint32_t>(srcSlice);
			return drawDepthPass(buffer, src, srcLevel, srcSlice, dst, dstLevel, dstSlice, width,
			                     height, @"rgfx_ds_copy_ms_array", samples, &slice, sizeof(slice));
		}
		return drawDepthPass(buffer, src, srcLevel, srcSlice, dst, dstLevel, dstSlice, width,
		                     height, @"rgfx_ds_copy_ms", samples, nullptr, 0);
	}
	const MTLPixelFormat sf = src.pixelFormat, df = dst.pixelFormat;
	const bool srcF32 =
	    sf == MTLPixelFormatDepth32Float || sf == MTLPixelFormatDepth32Float_Stencil8;
	const bool dstF32 =
	    df == MTLPixelFormatDepth32Float || df == MTLPixelFormatDepth32Float_Stencil8;
	const NSUInteger pixels = width * height;
	if (srcF32 && dstF32) {
		const NSUInteger row = 4 * width, bytes = 4 * pixels;
		id<MTLBuffer> tmp = acquireScratchBuffer(buffer, bytes);
		if (tmp == nil)
			return false;
		id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];
		if (blit == nil) {
			recycleScratchBuffer(buffer, tmp);
			return false;
		}
		[blit copyFromTexture:src
		               sourceSlice:srcSlice
		               sourceLevel:srcLevel
		              sourceOrigin:MTLOriginMake(0, 0, 0)
		                sourceSize:MTLSizeMake(width, height, 1)
		                  toBuffer:tmp
		         destinationOffset:0
		    destinationBytesPerRow:row
		  destinationBytesPerImage:bytes
		                   options:MTLBlitOptionDepthFromDepthStencil];
		[blit copyFromBuffer:tmp
		         sourceOffset:0
		    sourceBytesPerRow:row
		  sourceBytesPerImage:bytes
		           sourceSize:MTLSizeMake(width, height, 1)
		            toTexture:dst
		     destinationSlice:dstSlice
		     destinationLevel:dstLevel
		    destinationOrigin:MTLOriginMake(0, 0, 0)
		              options:MTLBlitOptionDepthFromDepthStencil];
		[blit endEncoding];
		recycleScratchBuffer(buffer, tmp);
		return true;
	}
	return drawDepthPass(buffer, src, srcLevel, srcSlice, dst, dstLevel, dstSlice, width, height,
	                     @"rgfx_ds_copy_2d", 1, nullptr, 0);
}

void resolveDepthPlane(id<RgfxTurnBuffer> buffer, id<MTLTexture> combined, NSUInteger layer,
                       id<MTLTexture> resolveTex, NSUInteger resolveLevel, NSUInteger resolveSlice,
                       NSUInteger width, NSUInteger height,
                       MTLMultisampleDepthResolveFilter filter)
{
	if (![resolveTex isKindOfClass:[RgfxTexture class]] || resolveTex.sampleCount != 1 ||
	    resolveLevel >= resolveTex.mipmapLevelCount || resolveSlice >= sliceCountOf(resolveTex))
		return;
	DepthResolveArgs args = {0, static_cast<uint32_t>(layer)};
	if (filter == MTLMultisampleDepthResolveFilterMin)
		args.mode = 1;
	else if (filter == MTLMultisampleDepthResolveFilterMax)
		args.mode = 2;
	NSString *frag = combined.textureType == MTLTextureType2DMultisampleArray
	                     ? @"rgfx_ds_resolve_ms_array"
	                     : @"rgfx_ds_resolve_ms";
	(void)drawDepthPass(buffer, combined, 0, layer, resolveTex, resolveLevel, resolveSlice, width,
	                    height, frag, 1, &args, sizeof(args));
}

bool copyStencilPlane(id<RgfxTurnBuffer> buffer, id<MTLTexture> src, NSUInteger srcLevel,
                      NSUInteger srcSlice, id<MTLTexture> dst, NSUInteger dstLevel,
                      NSUInteger dstSlice, NSUInteger width, NSUInteger height, NSUInteger samples)
{
	if (width == 0 || height == 0)
		return true;
	if (samples > 1 && !canShaderRead(src))
		return false;
	NSUInteger readLevel = srcLevel, readSlice = srcSlice;
	id<MTLTexture> readTex = stencilReadSource(src, &readLevel, &readSlice, samples);
	if (readTex == nil)
		return false;
	const NSUInteger row = width * samples;
	const NSUInteger bytes = row * height;
	id<MTLBuffer> tmp = acquireScratchBuffer(buffer, bytes);
	if (tmp == nil)
		return false;
	id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];
	if (blit == nil) {
		recycleScratchBuffer(buffer, tmp);
		return false;
	}
	[blit copyFromTexture:readTex
	               sourceSlice:readSlice
	               sourceLevel:readLevel
	              sourceOrigin:MTLOriginMake(0, 0, 0)
	                sourceSize:MTLSizeMake(width, height, 1)
	                  toBuffer:tmp
	         destinationOffset:0
	    destinationBytesPerRow:row
	  destinationBytesPerImage:bytes
	                   options:MTLBlitOptionStencilFromDepthStencil];
	[blit copyFromBuffer:tmp
	         sourceOffset:0
	    sourceBytesPerRow:row
	  sourceBytesPerImage:bytes
	           sourceSize:MTLSizeMake(width, height, 1)
	            toTexture:dst
	     destinationSlice:dstSlice
	     destinationLevel:dstLevel
	    destinationOrigin:MTLOriginMake(0, 0, 0)
	              options:MTLBlitOptionStencilFromDepthStencil];
	[blit endEncoding];
	recycleScratchBuffer(buffer, tmp);
	return true;
}

struct StencilResolveParams {
	uint32_t width;
	uint32_t height;
	uint32_t samples;
	uint32_t mode;
	uint32_t slice;
};

void resolveStencilPlane(id<RgfxTurnBuffer> buffer, id<MTLTexture> combined, NSUInteger layer,
                         id<MTLTexture> resolveTex, NSUInteger resolveLevel,
                         NSUInteger resolveSlice, NSUInteger width, NSUInteger height,
                         NSUInteger samples, MTLMultisampleStencilResolveFilter stencilFilter,
                         MTLMultisampleDepthResolveFilter depthFilter)
{
	if (width == 0 || height == 0)
		return;
	if (![resolveTex isKindOfClass:[RgfxTexture class]] || resolveTex.sampleCount != 1 ||
	    resolveLevel >= resolveTex.mipmapLevelCount || resolveSlice >= sliceCountOf(resolveTex))
		return;
	const NSUInteger rw = std::min(width, std::max<NSUInteger>(1, resolveTex.width >> resolveLevel));
	const NSUInteger rh = std::min(height, std::max<NSUInteger>(1, resolveTex.height >> resolveLevel));
	uint32_t mode = 0;
	if (stencilFilter == MTLMultisampleStencilResolveFilterDepthResolvedSample) {
		if (depthFilter == MTLMultisampleDepthResolveFilterMin)
			mode = 1;
		else if (depthFilter == MTLMultisampleDepthResolveFilterMax)
			mode = 2;
	}
	const bool msArray = combined.textureType == MTLTextureType2DMultisampleArray;
	id<MTLTexture> depthView = nil;
	if (mode != 0) {
		depthView = msArray ? combined : singleSlice2DView(combined, 0, layer, true);
		if (depthView == nil)
			mode = 0;
	}
	NSString *kernelName =
	    mode == 0 ? @"rgfx_resolve_s8_s0"
	              : (msArray ? @"rgfx_resolve_s8_depth_array" : @"rgfx_resolve_s8_depth");
	id<MTLComputePipelineState> cpso = computePipeline(buffer.device, kernelName);
	if (cpso == nil)
		return;
	NSUInteger readLevel = 0, readSlice = layer;
	id<MTLTexture> stencilView = stencilReadSource(combined, &readLevel, &readSlice, samples);
	if (stencilView == nil)
		return;
	const NSUInteger msRow = width * samples, msBytes = msRow * height;
	const NSUInteger sRow = width, sBytes = sRow * height;
	id<MTLBuffer> msBuf = acquireScratchBuffer(buffer, msBytes);
	id<MTLBuffer> sBuf = acquireScratchBuffer(buffer, sBytes);
	if (msBuf == nil || sBuf == nil) {
		recycleScratchBuffer(buffer, msBuf);
		recycleScratchBuffer(buffer, sBuf);
		return;
	}
	id<MTLBlitCommandEncoder> blitIn = [buffer blitCommandEncoder];
	if (blitIn == nil) {
		recycleScratchBuffer(buffer, msBuf);
		recycleScratchBuffer(buffer, sBuf);
		return;
	}
	[blitIn copyFromTexture:stencilView
	               sourceSlice:readSlice
	               sourceLevel:readLevel
	              sourceOrigin:MTLOriginMake(0, 0, 0)
	                sourceSize:MTLSizeMake(width, height, 1)
	                  toBuffer:msBuf
	         destinationOffset:0
	    destinationBytesPerRow:msRow
	  destinationBytesPerImage:msBytes
	                   options:MTLBlitOptionStencilFromDepthStencil];
	[blitIn endEncoding];

	id<MTLComputeCommandEncoder> comp = [buffer computeCommandEncoder];
	if (comp == nil) {
		recycleScratchBuffer(buffer, msBuf);
		recycleScratchBuffer(buffer, sBuf);
		return;
	}
	[comp setComputePipelineState:cpso];
	[comp setBuffer:msBuf offset:0 atIndex:0];
	[comp setBuffer:sBuf offset:0 atIndex:1];
	const StencilResolveParams params = {
	    static_cast<uint32_t>(width),
	    static_cast<uint32_t>(height),
	    static_cast<uint32_t>(samples),
	    mode,
	    static_cast<uint32_t>(layer),
	};
	[comp setBytes:&params length:sizeof(params) atIndex:2];
	if (mode != 0 && depthView != nil)
		[comp setTexture:depthView atIndex:0];
	const NSUInteger tw = std::min<NSUInteger>(16, std::max<NSUInteger>(1, cpso.threadExecutionWidth));
	const NSUInteger th = std::max<NSUInteger>(1, std::min<NSUInteger>(16, cpso.maxTotalThreadsPerThreadgroup / tw));
	[comp dispatchThreadgroups:MTLSizeMake((width + tw - 1) / tw, (height + th - 1) / th, 1)
	     threadsPerThreadgroup:MTLSizeMake(tw, th, 1)];
	[comp endEncoding];

	id<MTLBlitCommandEncoder> blitOut = [buffer blitCommandEncoder];
	if (blitOut != nil) {
		[blitOut copyFromBuffer:sBuf
		         sourceOffset:0
		    sourceBytesPerRow:sRow
		  sourceBytesPerImage:sBytes
		           sourceSize:MTLSizeMake(rw, rh, 1)
		            toTexture:resolveTex
		     destinationSlice:resolveSlice
		     destinationLevel:resolveLevel
		    destinationOrigin:MTLOriginMake(0, 0, 0)
		              options:MTLBlitOptionStencilFromDepthStencil];
		[blitOut endEncoding];
	}
	recycleScratchBuffer(buffer, msBuf);
	recycleScratchBuffer(buffer, sBuf);
}

} // namespace

NSString *rgfxSeparateDepthStencilShaderSource(void)
{
	return kRgfxDepthStencilSource;
}

MTLRenderPassDescriptor *rgfxSeparateDepthStencilPrepare(
    id<RgfxTurnBuffer> buffer, MTLRenderPassDescriptor *pass,
    RgfxSeparateDepthStencil *__strong *stores)
{
	if (pass == nil || buffer.device == nil)
		return pass;
	MTLRenderPassDepthAttachmentDescriptor *dep = pass.depthAttachment;
	MTLRenderPassStencilAttachmentDescriptor *st = pass.stencilAttachment;
	id<MTLTexture> depTex = dep.texture, stTex = st.texture;
	if (depTex == nil || stTex == nil)
		return pass;
	if (depTex == stTex && dep.level == st.level && dep.slice == st.slice &&
	    dep.depthPlane == st.depthPlane)
		return pass;
	if (![depTex isKindOfClass:[RgfxTexture class]] || ![stTex isKindOfClass:[RgfxTexture class]])
		return pass;
	if (!isDepthFormat(depTex.pixelFormat) || !isStencilFormat(stTex.pixelFormat))
		return pass;
	if (depTex.textureType == MTLTextureType3D || stTex.textureType == MTLTextureType3D ||
	    dep.depthPlane != 0 || st.depthPlane != 0)
		return pass;
	const NSUInteger samples = std::max<NSUInteger>(1, depTex.sampleCount);
	if (std::max<NSUInteger>(1, stTex.sampleCount) != samples)
		return pass;
	if (dep.level >= depTex.mipmapLevelCount || st.level >= stTex.mipmapLevelCount)
		return pass;
	const NSUInteger layers = std::max<NSUInteger>(1, pass.renderTargetArrayLength);
	if (dep.slice + layers > sliceCountOf(depTex) || st.slice + layers > sliceCountOf(stTex))
		return pass;

	const NSUInteger dw = std::max<NSUInteger>(1, depTex.width >> dep.level);
	const NSUInteger dh = std::max<NSUInteger>(1, depTex.height >> dep.level);
	const NSUInteger sw = std::max<NSUInteger>(1, stTex.width >> st.level);
	const NSUInteger sh = std::max<NSUInteger>(1, stTex.height >> st.level);
	NSUInteger width = std::min(dw, sw);
	NSUInteger height = std::min(dh, sh);
	for (NSUInteger i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *ca = pass.colorAttachments[i];
		id<MTLTexture> ct = ca.texture;
		if (ct == nil)
			continue;
		if (ca.level >= ct.mipmapLevelCount)
			return pass;
		if (ct.textureType == MTLTextureType3D) {
			if (ca.slice != 0 ||
			    ca.depthPlane + layers > std::max<NSUInteger>(1, ct.depth >> ca.level))
				return pass;
		} else if (ca.depthPlane != 0 || ca.slice + layers > sliceCountOf(ct)) {
			return pass;
		}
		if (std::max<NSUInteger>(1, ct.sampleCount) != samples)
			return pass;
		width = std::min(width, std::max<NSUInteger>(1, ct.width >> ca.level));
		height = std::min(height, std::max<NSUInteger>(1, ct.height >> ca.level));
	}
	if (pass.renderTargetWidth > 0)
		width = std::min(width, pass.renderTargetWidth);
	if (pass.renderTargetHeight > 0)
		height = std::min(height, pass.renderTargetHeight);

	if (dep.loadAction == MTLLoadActionLoad && samples > 1 && !canShaderRead(depTex)) {
		rgfxLogLine(@"RGFX: cannot Load multisample depth attachment without ShaderRead capability");
		return pass;
	}
	if (st.loadAction == MTLLoadActionLoad && samples > 1 && !canShaderRead(stTex)) {
		rgfxLogLine(@"RGFX: cannot Load multisample stencil attachment without ShaderRead capability");
		return pass;
	}

	id<MTLTexture> combined = acquireCombinedTexture(buffer, width, height, samples, layers);
	if (combined == nil) {
		rgfxLogLine(@"RGFX: could not allocate combined Depth32Float_Stencil8 attachment (%lux%lu)",
		            (unsigned long)width, (unsigned long)height);
		return pass;
	}

	if (!gLoggedOnce.exchange(true, std::memory_order_release))
		rgfxLogLine(@"RGFX: unifying separate depth (%lu) and stencil (%lu) attachments (%lux%lu, "
		            @"%lux)",
		            (unsigned long)depTex.pixelFormat, (unsigned long)stTex.pixelFormat,
		            (unsigned long)width, (unsigned long)height, (unsigned long)samples);

	if (dep.loadAction == MTLLoadActionLoad) {
		for (NSUInteger l = 0; l < layers; l++) {
			if (!copyDepthPlane(buffer, depTex, dep.level, dep.slice + l, combined, 0, l, width,
			                    height, samples)) {
				recycleCombinedTexture(buffer, combined);
				rgfxLogLine(@"RGFX: separate depth Load transfer failed (%lux%lu, %lux)",
				            (unsigned long)width, (unsigned long)height, (unsigned long)samples);
				return pass;
			}
		}
	}
	if (st.loadAction == MTLLoadActionLoad) {
		for (NSUInteger l = 0; l < layers; l++) {
			if (!copyStencilPlane(buffer, stTex, st.level, st.slice + l, combined, 0, l, width,
			                      height, samples)) {
				recycleCombinedTexture(buffer, combined);
				rgfxLogLine(@"RGFX: separate stencil Load transfer failed (%lux%lu, %lux)",
				            (unsigned long)width, (unsigned long)height, (unsigned long)samples);
				return pass;
			}
		}
	}

	RgfxSeparateDepthStencil *record = [RgfxSeparateDepthStencil new];
	record.combined = combined;
	record.width = width;
	record.height = height;
	record.samples = samples;
	record.layers = layers;
	record.depthTexture = depTex;
	record.depthLevel = dep.level;
	record.depthSlice = dep.slice;
	record.depthResolveTexture = dep.resolveTexture;
	record.depthResolveLevel = dep.resolveLevel;
	record.depthResolveSlice = dep.resolveSlice;
	record.depthResolveFilter = dep.depthResolveFilter;
	record.depthStoreAction = dep.storeAction;
	record.stencilTexture = stTex;
	record.stencilLevel = st.level;
	record.stencilSlice = st.slice;
	record.stencilResolveTexture = st.resolveTexture;
	record.stencilResolveLevel = st.resolveLevel;
	record.stencilResolveSlice = st.resolveSlice;
	record.stencilResolveFilter = st.stencilResolveFilter;
	record.stencilStoreAction = st.storeAction;
	*stores = record;

	MTLRenderPassDescriptor *draw = [pass copy];
	draw.depthAttachment.texture = combined;
	draw.depthAttachment.level = 0;
	draw.depthAttachment.slice = 0;
	draw.depthAttachment.depthPlane = 0;
	draw.depthAttachment.resolveTexture = nil;
	draw.depthAttachment.resolveLevel = 0;
	draw.depthAttachment.resolveSlice = 0;
	draw.depthAttachment.resolveDepthPlane = 0;
	draw.depthAttachment.storeAction = combinedStoreFor(dep.storeAction);

	draw.stencilAttachment.texture = combined;
	draw.stencilAttachment.level = 0;
	draw.stencilAttachment.slice = 0;
	draw.stencilAttachment.depthPlane = 0;
	draw.stencilAttachment.resolveTexture = nil;
	draw.stencilAttachment.resolveLevel = 0;
	draw.stencilAttachment.resolveSlice = 0;
	draw.stencilAttachment.resolveDepthPlane = 0;
	draw.stencilAttachment.storeAction = combinedStoreFor(st.storeAction);
	return draw;
}

MTLStoreAction rgfxSeparateDepthStencilSetDepthStore(RgfxSeparateDepthStencil *stores,
                                                     MTLStoreAction action)
{
	if (stores != nil)
		stores.depthStoreAction = action;
	return combinedStoreFor(action);
}

MTLStoreAction rgfxSeparateDepthStencilSetStencilStore(RgfxSeparateDepthStencil *stores,
                                                       MTLStoreAction action)
{
	if (stores != nil)
		stores.stencilStoreAction = action;
	return combinedStoreFor(action);
}

void rgfxSeparateDepthStencilStore(id<RgfxTurnBuffer> buffer, RgfxSeparateDepthStencil *stores)
{
	if (stores == nil || stores.combined == nil)
		return;
	id<MTLTexture> combined = stores.combined;
	const NSUInteger width = stores.width, height = stores.height;
	const NSUInteger samples = stores.samples, layers = stores.layers;

	const MTLStoreAction da = stores.depthStoreAction;
	const bool dBoth = da == MTLStoreActionStoreAndMultisampleResolve;
	if (stores.depthTexture != nil && (da == MTLStoreActionStore || dBoth)) {
		for (NSUInteger l = 0; l < layers; l++)
			(void)copyDepthPlane(buffer, combined, 0, l, stores.depthTexture, stores.depthLevel,
			                     stores.depthSlice + l, width, height, samples);
	}
	if (samples > 1 && stores.depthResolveTexture != nil &&
	    (da == MTLStoreActionMultisampleResolve || dBoth)) {
		for (NSUInteger l = 0; l < layers; l++)
			resolveDepthPlane(buffer, combined, l, stores.depthResolveTexture,
			                  stores.depthResolveLevel, stores.depthResolveSlice + l, width, height,
			                  stores.depthResolveFilter);
	}

	const MTLStoreAction sa = stores.stencilStoreAction;
	const bool sBoth = sa == MTLStoreActionStoreAndMultisampleResolve;
	if (stores.stencilTexture != nil && (sa == MTLStoreActionStore || sBoth)) {
		for (NSUInteger l = 0; l < layers; l++)
			(void)copyStencilPlane(buffer, combined, 0, l, stores.stencilTexture,
			                       stores.stencilLevel, stores.stencilSlice + l, width, height,
			                       samples);
	}
	if (samples > 1 && stores.stencilResolveTexture != nil &&
	    (sa == MTLStoreActionMultisampleResolve || sBoth)) {
		for (NSUInteger l = 0; l < layers; l++)
			resolveStencilPlane(buffer, combined, l, stores.stencilResolveTexture,
			                    stores.stencilResolveLevel, stores.stencilResolveSlice + l, width,
			                    height, samples, stores.stencilResolveFilter,
			                    stores.depthResolveFilter);
	}

	recycleCombinedTexture(buffer, combined);
	stores.combined = nil;
}
