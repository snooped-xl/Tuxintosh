// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later
/*
 * RgfxRotatedSurface: textures over IOSurfaces that a descriptor's private `rotation` turns.
 *
 * Core Animation's window server (backboardd on iOS) draws a frame for a landscape display
 * orientation into the portrait framebuffer through a turned texture: in
 * CA::OGL::MetalContext::get_surface it swaps the descriptor's width and height, sets
 * framebufferOnly and `setRotation:3`, and asks newTextureWithDescriptor:iosurface:plane: for it
 * over the portrait surface (measured: QuartzCore of iOS 27.2.1, 24B156, opening a landscape game).
 *
 * Measured on an Apple M4: the texture reports the descriptor's shape and rotation. A render
 * pass draws in that shape. A fragment function reading the very same texture in the next pass
 * sees the plane's dimensions and the turned pixels, as does a second texture over the plane,
 * even in the same command buffer. A backdrop captured from the drawing texture would instead
 * show a sideways, stretched piece of the frame.
 *
 * Keep the ordinary surface texture for every binding, including its resource ID. Substitute a
 * Private texture only for a colour attachment or resolve target. A Load draws the plane into it
 * with the inverse turn, a Store or resolve draws it back before the next encoder. Both use the
 * usual surface tracking (RgfxIOSurface.h). The host needs no rotation support.
 */

#ifndef RGFX_ROTATED_SURFACE_H_
#define RGFX_ROTATED_SURFACE_H_

#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>

NS_ASSUME_NONNULL_BEGIN

/// The descriptor's private rotation, 0 where it has none.
NSUInteger rgfxDescriptorRotation(MTLTextureDescriptor *descriptor);

/// The texture over the plane, with its drawing target. Nil where either could not be made.
id<MTLTexture> _Nullable rgfxNewRotatedSurfaceTexture(id<MTLDevice> device,
                                                      MTLTextureDescriptor *descriptor,
                                                      IOSurfaceRef surface, NSUInteger plane,
                                                      NSUInteger rotation);

/// The turn itself must attach the physical texture directly.
@protocol RgfxTurnBuffer <MTLCommandBuffer>
- (nullable id<MTLRenderCommandEncoder>)rgfxRenderEncoder:(MTLRenderPassDescriptor *)pass
                                            rotateTargets:(BOOL)rotate;
@end

/// Returns `pass` unchanged unless it draws into a turned plane. Then returns a copy with the
/// drawing targets substituted, encodes their loads and keeps the original attachments for stores.
MTLRenderPassDescriptor *rgfxRotatedPrepare(id<RgfxTurnBuffer> buffer, MTLRenderPassDescriptor *pass,
                                         MTLRenderPassDescriptor *_Nullable __strong *_Nonnull stores);

/// After the whole pass, including every parallel sub-encoder, has ended.
void rgfxRotatedStore(id<RgfxTurnBuffer> buffer, MTLRenderPassDescriptor *stores);

NS_ASSUME_NONNULL_END

#endif // RGFX_ROTATED_SURFACE_H_
