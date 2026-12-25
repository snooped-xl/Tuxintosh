// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later
/*
 * RgfxSeparateDepthStencil: render pipelines and render passes that pair distinct depth and
 * stencil formats or views.
 *
 * Metal permits a render pipeline descriptor and a render pass descriptor to bind two separate
 * textures for depth and stencil (for example MTLPixelFormatDepth32Float alongside
 * MTLPixelFormatStencil8, or two levels/slices), as navigation engines and vector map renderers
 * do. Vulkan requires a single combined depth-stencil attachment format on the pipeline
 * (VUID-VkGraphicsPipelineCreateInfo-renderPass-06589) and a single image view on the render pass
 * (VUID-VkRenderingInfo-pDepthAttachment-06085).
 *
 * Unify distinct 32-bit float depth and stencil attachment formats on render and mesh pipelines
 * to MTLPixelFormatDepth32Float_Stencil8, and substitute a Private
 * MTLPixelFormatDepth32Float_Stencil8 attachment on render passes that bind two distinct depth
 * and stencil views: Load copies each requested plane into the combined texture before the pass
 * begins, and Store or MultisampleResolve copies or resolves each requested plane back into the
 * client's original textures once the pass ends. Fixed-point depth formats such as Depth16Unorm
 * are left untouched so depth comparisons never lose fixed-point precision across passes.
 */

#ifndef RGFX_SEPARATE_DEPTH_STENCIL_H_
#define RGFX_SEPARATE_DEPTH_STENCIL_H_

#import <Metal/Metal.h>
#include <stdint.h>

#import "RgfxRotatedSurface.h"

NS_ASSUME_NONNULL_BEGIN

@class RgfxSeparateDepthStencil;

/// Writes the wire depth and stencil pixel formats for a render or mesh pipeline descriptor,
/// unifying valid distinct depth and stencil attachment formats to Depth32Float_Stencil8.
void rgfxUnifyDepthStencilFormats(MTLPixelFormat depth, MTLPixelFormat stencil,
                                  uint32_t *outDepth, uint32_t *outStencil);

/// Returns `pass` unchanged unless it binds both depth and stencil to distinct views of valid
/// depth and stencil textures. Then returns a copy targeting a combined Depth32Float_Stencil8
/// texture, encodes any Load copies, and records post-pass Store / Resolve targets in `stores`.
MTLRenderPassDescriptor *rgfxSeparateDepthStencilPrepare(
    id<RgfxTurnBuffer> buffer, MTLRenderPassDescriptor *pass,
    RgfxSeparateDepthStencil *_Nullable __strong *_Nonnull stores);

/// Updates a deferred depth store action (`setDepthStoreAction:`) on a unified pass and returns
/// the store action to record on the underlying combined render encoder.
MTLStoreAction rgfxSeparateDepthStencilSetDepthStore(RgfxSeparateDepthStencil *stores,
                                                     MTLStoreAction action);

/// Updates a deferred stencil store action (`setStencilStoreAction:`) on a unified pass and
/// returns the store action to record on the underlying combined render encoder.
MTLStoreAction rgfxSeparateDepthStencilSetStencilStore(RgfxSeparateDepthStencil *stores,
                                                       MTLStoreAction action);

/// After the whole pass (including every parallel sub-encoder) has ended: copies or resolves any
/// stored depth and stencil planes back to the client's original textures.
void rgfxSeparateDepthStencilStore(id<RgfxTurnBuffer> buffer, RgfxSeparateDepthStencil *stores);

/// The MSL helper source compiled for separate depth-stencil plane transfers and resolves.
NSString *rgfxSeparateDepthStencilShaderSource(void);

NS_ASSUME_NONNULL_END

#endif // RGFX_SEPARATE_DEPTH_STENCIL_H_
