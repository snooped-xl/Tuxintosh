// SPDX-License-Identifier: GPL-3.0-or-later
// The Linux client provides premultiplied color. A Metal pass samples the
// original buffer, preserving its alpha for the native WindowServer compositor.
static id<MTLRenderPipelineState> pipeline,opaquePipeline;
static id<MTLRenderPipelineState> buildPipeline(BOOL opaque) {
    NSString *source=@"#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct V {float4 position [[position]]; float2 uv;};\n"
    "vertex V app_vertex(uint i [[vertex_id]]) {\n"
    "  float2 p=float2((i<<1)&2,i&2);\n"
    "  return V{float4(p*float2(2,-2)+float2(-1,1),0,1),p};\n"
    "}\n"
    "fragment float4 app_pixel(V in [[stage_in]], texture2d<float> src [[texture(0)]]) {\n"
    "  constexpr sampler linearSampler(coord::normalized, address::clamp_to_edge, filter::linear);\n"
    "  return src.sample(linearSampler, in.uv);\n"
    "}\n";
    if(opaque)
        source=[source stringByReplacingOccurrencesOfString:@"return src.sample(linearSampler, in.uv);" withString:@"return float4(src.sample(linearSampler, in.uv).rgb, 1.0);"];
    NSError *err=nil;
    id<MTLLibrary> lib=[gpu newLibraryWithSource:source options:nil error:&err];
    if(lib) {
        MTLRenderPipelineDescriptor *p=[MTLRenderPipelineDescriptor new];
        p.vertexFunction=[lib newFunctionWithName:@"app_vertex"];
        p.fragmentFunction=[lib newFunctionWithName:@"app_pixel"];
        p.colorAttachments[0].pixelFormat=MTLPixelFormatBGRA8Unorm;
        if(p.vertexFunction && p.fragmentFunction)
            return [gpu newRenderPipelineStateWithDescriptor:p error:&err];
    }
    fprintf(stderr,"Metal renderer=direct blit (%s)\n",err.localizedDescription.UTF8String);
    return nil;
}
static void makePipeline(void) {
    pipeline=buildPipeline(NO);
    opaquePipeline=buildPipeline(YES);
    if(pipeline)fprintf(stderr,"Metal renderer=app_vertex/app_pixel\n");
}
static void drawSurface(id<MTLCommandBuffer> cmd,id<MTLTexture> src,id<MTLTexture> dst,BOOL opaque,NSRect crop) {
    MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture=dst;
    pass.colorAttachments[0].loadAction=MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction=MTLStoreActionStore;
    id<MTLRenderCommandEncoder> renderer=[cmd renderCommandEncoderWithDescriptor:pass];
    [renderer setRenderPipelineState:(opaque && opaquePipeline ? opaquePipeline : pipeline)];
    MTLViewport v={0,0,(double)dst.width,(double)dst.height,0,1};
    if(crop.size.width>0 && crop.size.height>0 && NSMinX(crop)>=0 && NSMinY(crop)>=0 &&
       NSMaxX(crop)<=src.width && NSMaxY(crop)<=src.height){
        double sx=dst.width/crop.size.width,sy=dst.height/crop.size.height;
        if(src.width*sx<=16384 && src.height*sy<=16384){
            v.originX=-NSMinX(crop)*sx;v.originY=-NSMinY(crop)*sy;
            v.width=src.width*sx;v.height=src.height*sy;
        }
    }
    [renderer setViewport:v];
    [renderer setFragmentTexture:src atIndex:0];
    [renderer drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [renderer endEncoding];
}
