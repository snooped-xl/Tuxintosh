// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later
// RgfxRotatedSurface: see RgfxRotatedSurface.h.

#import "RgfxRotatedSurface.h"
#import "RgfxTexture.h"

#if defined(RGFX_EMBED_TURN)
#include "RgfxTurn.inc"
#endif

#include <atomic>
#include <mutex>

#include "RgfxLog.hpp"

// The descriptor's private rotation pair (measured: Metal.framework of iOS 27.2.1, which
// QuartzCore's get_surface sends setRotation: to).
@protocol RgfxRotatedDescriptor <NSObject>
- (NSUInteger)rotation;
- (void)setRotation:(NSUInteger)rotation;
@optional
- (void)setFramebufferOnly:(BOOL)framebufferOnly;
@end

// Whether any turned texture was made in the process: until then a render pass looks at none of
// its attachments.
static std::atomic<bool> gRgfxRotatedMade{false};

NSUInteger rgfxDescriptorRotation(MTLTextureDescriptor *descriptor)
{
	if (descriptor == nil || ![descriptor respondsToSelector:@selector(rotation)])
		return 0;
	return [(id<RgfxRotatedDescriptor>)descriptor rotation] & 3;
}

static RgfxTexture *turned(id<MTLTexture> texture)
{
	if (![texture respondsToSelector:@selector(rgfxRotatedTarget)])
		return nil;
	RgfxTexture *t = (RgfxTexture *)texture;
	return t.rgfxRotatedTarget != nil ? t : nil;
}

id<MTLTexture> rgfxNewRotatedSurfaceTexture(id<MTLDevice> device, MTLTextureDescriptor *descriptor,
                                            IOSurfaceRef surface, NSUInteger plane,
                                            NSUInteger rotation)
{
	const BOOL quarter = (rotation & 1) != 0;
	// The texture over the surface: the surface's shape, unturned.
	MTLTextureDescriptor *onSurface = [descriptor copy];
	[(id<RgfxRotatedDescriptor>)onSurface setRotation:0];
	if (quarter) {
		onSurface.width = descriptor.height;
		onSurface.height = descriptor.width;
	}
	// A Load also reads this texture in the inverse pass.
	if (onSurface.usage != MTLTextureUsageUnknown)
		onSurface.usage |= MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	id<MTLTexture> surfaceTexture = [device newTextureWithDescriptor:onSurface
	                                                       iosurface:surface
	                                                           plane:plane];
	if (surfaceTexture == nil) {
		rgfxLogLine(@"RGFX: no texture over surface %u for a turned texture (rotation %lu, %lux%lu)",
		            IOSurfaceGetID(surface), (unsigned long)rotation,
		            (unsigned long)descriptor.width, (unsigned long)descriptor.height);
		return nil;
	}
	// The texture the client draws into: the descriptor's shape, no surface's.
	MTLTextureDescriptor *drawn = [descriptor copy];
	[(id<RgfxRotatedDescriptor>)drawn setRotation:0];
	if ([drawn respondsToSelector:@selector(setFramebufferOnly:)])
		[(id<RgfxRotatedDescriptor>)drawn setFramebufferOnly:NO];
	drawn.storageMode = MTLStorageModePrivate;
	drawn.usage |= MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	id<MTLTexture> texture = [device newTextureWithDescriptor:drawn];
	if (texture == nil) {
		rgfxLogLine(@"RGFX: no texture of %lux%lu to draw a turned surface's frame in",
		            (unsigned long)descriptor.width, (unsigned long)descriptor.height);
		return nil;
	}
	[(RgfxTexture *)surfaceTexture rgfxSetRotatedTarget:(RgfxTexture *)texture
	                                          rotation:rotation
	                                             usage:descriptor.usage];
	if (!gRgfxRotatedMade.exchange(true, std::memory_order_release))
		rgfxLogLine(@"RGFX: a turned texture over surface %u (rotation %lu, %lux%lu): drawn "
		            @"apart and turned into the surface at the pass's store",
		            IOSurfaceGetID(surface), (unsigned long)rotation,
		            (unsigned long)descriptor.width, (unsigned long)descriptor.height);
	return surfaceTexture;
}

// The turn's source: a full-screen triangle; each surface pixel reads the texel it shows.
// Rotation 1 shows the texture's column x down the surface's row x from its right, 3 from its
// left, 2 turns it half round.
static NSString *const kRgfxRotateSource = @R"(
#include <metal_stdlib>
using namespace metal;
struct RgfxTurnVertex { float4 position [[position]]; };
vertex RgfxTurnVertex rgfx_turn_vertex(uint vid [[vertex_id]])
{
	float2 p = float2(float((vid << 1) & 2), float(vid & 2));
	RgfxTurnVertex out;
	out.position = float4(p * 2.0 - 1.0, 0.0, 1.0);
	return out;
}
fragment float4 rgfx_turn_fragment(RgfxTurnVertex in [[stage_in]],
                                   texture2d<float, access::read> drawn [[texture(0)]],
                                   constant uint &rotation [[buffer(0)]])
{
	uint2 s = uint2(in.position.xy);
	uint w = drawn.get_width(), h = drawn.get_height();
	uint2 t;
	if (rotation == 1)
		t = uint2(s.y, h - 1 - s.x);
	else if (rotation == 3)
		t = uint2(w - 1 - s.y, s.x);
	else if (rotation == 2)
		t = uint2(w - 1 - s.x, h - 1 - s.y);
	else
		t = s;
	return drawn.read(min(t, uint2(w - 1, h - 1)));
}
)";

// The turn's pipeline for `format`, made once per format in the process; nil, logged once, where
// the library or the pipeline is not made.
static id<MTLRenderPipelineState> turnPipeline(id<MTLDevice> device, MTLPixelFormat format)
{
	static std::mutex lock;
	static id<MTLLibrary> library;
	static bool libraryTried;
	static NSMutableDictionary<NSNumber *, id<MTLRenderPipelineState>> *pipelines;
	std::lock_guard<std::mutex> hold(lock);
	id<MTLRenderPipelineState> state = pipelines[@(format)];
	if (state != nil)
		return state;
	if (!libraryTried) {
		libraryTried = true;
		NSError *error = nil;
#if defined(RGFX_EMBED_TURN)
		// Standalone clients have no launchd to start MTLCompilerService.
		dispatch_data_t data = dispatch_data_create(rgfxTurn, sizeof(rgfxTurn), nullptr,
		                                            DISPATCH_DATA_DESTRUCTOR_DEFAULT);
		library = [device newLibraryWithData:data error:&error];
#endif
		if (library == nil)
			library = [device newLibraryWithSource:kRgfxRotateSource options:nil error:&error];
		if (library == nil)
			rgfxLogLine(@"RGFX: the turn of turned surfaces did not compile: %@", error);
	}
	if (library == nil)
		return nil;
	MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
	d.label = @"RGFX turned surface";
	d.vertexFunction = [library newFunctionWithName:@"rgfx_turn_vertex"];
	d.fragmentFunction = [library newFunctionWithName:@"rgfx_turn_fragment"];
	d.colorAttachments[0].pixelFormat = format;
	NSError *error = nil;
	state = [device newRenderPipelineStateWithDescriptor:d error:&error];
	if (state == nil) {
		rgfxLogLine(@"RGFX: no turn pipeline for pixel format %lu: %@", (unsigned long)format,
		            error);
		return nil;
	}
	if (pipelines == nil)
		pipelines = [NSMutableDictionary dictionary];
	pipelines[@(format)] = state;
	return state;
}

static void turn(id<RgfxTurnBuffer> buffer, RgfxTexture *surface, bool load)
{
	id<MTLTexture> drawn = surface.rgfxRotatedTarget;
	id<MTLRenderPipelineState> state = turnPipeline(buffer.device, surface.pixelFormat);
	if (state == nil)
		return;
	MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
	pass.colorAttachments[0].texture = load ? drawn : surface;
	pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
	pass.colorAttachments[0].storeAction = MTLStoreActionStore;
	id<MTLRenderCommandEncoder> encoder = [buffer rgfxRenderEncoder:pass rotateTargets:NO];
	encoder.label = load ? @"RGFX load turned surface" : @"RGFX store turned surface";
	[encoder setRenderPipelineState:state];
	[encoder setFragmentTexture:load ? surface : drawn atIndex:0];
	const uint32_t r = static_cast<uint32_t>(surface.rotation);
	const uint32_t rotation = load ? 4 - r : r;
	[encoder setFragmentBytes:&rotation length:sizeof rotation atIndex:0];
	[encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	[encoder endEncoding];
}

MTLRenderPassDescriptor *rgfxRotatedPrepare(id<RgfxTurnBuffer> buffer, MTLRenderPassDescriptor *pass,
                                         MTLRenderPassDescriptor *__strong *stores)
{
	if (!gRgfxRotatedMade.load(std::memory_order_acquire))
		return pass;
	MTLRenderPassDescriptor *draw = nil;
	for (NSUInteger i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *a = pass.colorAttachments[i];
		RgfxTexture *colour = turned(a.texture), *resolve = turned(a.resolveTexture);
		if (colour == nil && resolve == nil)
			continue;
		if (draw == nil) {
			draw = [pass copy];
			*stores = [MTLRenderPassDescriptor renderPassDescriptor];
		}
		// Snapshot only these attachments. The client may reuse the descriptor immediately
		// and may still choose the store action on the encoder.
		MTLRenderPassColorAttachmentDescriptor *store = (*stores).colorAttachments[i];
		store.texture = colour;
		store.resolveTexture = resolve;
		store.storeAction = a.storeAction;
		if (colour != nil) {
			if (a.loadAction == MTLLoadActionLoad)
				turn(buffer, colour, true);
			draw.colorAttachments[i].texture = colour.rgfxRotatedTarget;
		}
		if (resolve != nil)
			draw.colorAttachments[i].resolveTexture = resolve.rgfxRotatedTarget;
	}
	return draw ?: pass;
}

void rgfxRotatedStore(id<RgfxTurnBuffer> buffer, MTLRenderPassDescriptor *stores)
{
	for (NSUInteger i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *a = stores.colorAttachments[i];
		const MTLStoreAction action = a.storeAction;
		const bool both = action == MTLStoreActionStoreAndMultisampleResolve;
		if (a.texture != nil && (action == MTLStoreActionStore || both))
			turn(buffer, (RgfxTexture *)a.texture, false);
		if (a.resolveTexture != nil && (action == MTLStoreActionMultisampleResolve || both))
			turn(buffer, (RgfxTexture *)a.resolveTexture, false);
	}
}
