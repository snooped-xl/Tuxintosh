// SPDX-License-Identifier: GPL-3.0-or-later
#include "h264_caps.h"
#include "h264_registry.h"
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>
#include <algorithm>
using namespace tuxintosh::h264;
#ifndef REIMS_GRAPHICS_WIRE_H
int main() {
  assert(!supports(nullptr,0,0,0));
  puts("PASS no graphics headers, registration unavailable");
}
#else
#include "RgfxVideoCodecs.hpp"
static_assert(sizeof(RgfxDeviceInfo)==11672 && sizeof(RgfxVideoCaps)==1552);
static_assert(RGFX_VIDEO_RATE_CQP==1);
struct Value {
  enum T {kNone, kDict, kString, kNumber} t=kNone;
  uint64_t num=0;
  uint32_t bits=64;
  std::string s;
  std::vector<std::pair<std::string,Value>> dict;
};
static RgfxVideoCaps good(){
  RgfxVideoCaps c{};
  c.version=RGFX_VIDEO_CAPS_VERSION;
  c.codec_count=3;
  c.codecs[1].codec=RGFX_VIDEO_CODEC_HEVC;
  for (int i : {0,2}) {
    auto& e=c.codecs[i];
    e.codec=RGFX_VIDEO_CODEC_H264;
    e.direction=i ? RGFX_VIDEO_ENCODE : RGFX_VIDEO_DECODE;
    e.profiles=RGFX_VIDEO_H264_BASELINE|RGFX_VIDEO_H264_MAIN|RGFX_VIDEO_H264_HIGH;
    e.min_size[0]=e.min_size[1]=32;
    e.max_size[0]=e.max_size[1]=4096;
    e.formats=RGFX_VIDEO_FORMAT_NV12;
    e.max_level=62;
  }
  c.encode[2].rate_controls=1u<<RGFX_VIDEO_RATE_CQP;
  return c;
}
static bool run(RgfxVideoCaps c, unsigned deviceVersion=3, int shift=0, int extra=0) {
  const size_t device=sizeof(RgfxDeviceInfo);
  const size_t size=device+sizeof(c);
  std::vector<uint8_t> info(1+size);
  uint8_t* p=info.data()+1;  // emulate an unaligned host message
  std::memcpy(p,&deviceVersion,sizeof deviceVersion);
  std::memcpy(p+device,&c,sizeof c);
  return supports(p,size+extra,device+shift,sizeof(c)-shift);
}
int main() {
  assert(requested(nullptr)&&!requested("")&&!requested("0")&&!requested("01")&&
         !requested("yes")&&!requested("1 ")&&requested("1"));
  auto c=good();
  assert(rgfxDecodesVideo(c)&&rgfxH264Encode(c)&&run(c));
  std::swap(c.codecs[0],c.codecs[2]);
  std::swap(c.encode[0],c.encode[2]);
  assert(run(c));
  assert(!run(c,1)&&!run(c,2)&&!run(c,4));
  assert(!run(c,3,4)&&!run(c,3,-4)&&!run(c,3,0,-1)&&!run(c,3,0,1));
  assert(!supports(nullptr,0,0,0));
  assert(!supports(nullptr,11672+1552,11672,1552));
#define REJECT(expr) do{c=good();expr;assert(!run(c));}while(0)
  REJECT(c.version=0);
  REJECT(c.version=2);
  REJECT(c.codec_count=0);
  REJECT(c.codec_count=1);
  REJECT(c.codec_count=RGFX_VIDEO_CAPS_CODECS+1);
  REJECT(c.reserved_30c=1);
  REJECT(c.codecs[0].codec=RGFX_VIDEO_CODEC_HEVC);
  REJECT(c.codecs[2].codec=RGFX_VIDEO_CODEC_HEVC);
  REJECT(c.codecs[1]=c.codecs[0]);
  REJECT(c.codecs[0].direction=RGFX_VIDEO_ENCODE);
  REJECT(c.codecs[2].direction=0);
  REJECT(c.codecs[2].profiles=RGFX_VIDEO_H264_HIGH);
  REJECT(c.codecs[2].profiles=RGFX_VIDEO_H264_BASELINE|RGFX_VIDEO_H264_MAIN);
  REJECT(c.codecs[2].max_level=41);
  REJECT(c.codecs[0].min_size[1]=722);
  REJECT(c.codecs[2].max_size[1]=1024);
  REJECT(c.codecs[0].max_size[0]=1280);
  REJECT(c.codecs[0].formats=0);
  REJECT(c.codecs[2].formats=RGFX_VIDEO_FORMAT_P010);
  REJECT(c.encode[2].rate_controls=0);
  REJECT(c.encode[2].rate_controls=1u<<RGFX_VIDEO_RATE_CBR);
  REJECT(c.encode[2].reserved_0c=1);
  puts("PASS enabled flag, exact wire, bounds, duplicate, direction, profiles, CQP, NV12, size");
  Value props;
  publish(props,[](const char *name){Value v; v.t=Value::kString;v.s=name;return v;});
  assert(props.dict.size()==4);
  assert(props.dict[0].first=="IODVDBundleName" && props.dict[0].second.s=="reims-graphics");
  assert(props.dict[1].first=="IOGVACodec"&&props.dict[1].second.s=="RgfxVideo");
  assert(props.dict[2].first=="IOVARendererID"&&props.dict[2].second.num==0x1020004u&&
         props.dict[2].second.bits==64);
  auto& r=props.dict[3];
  assert(r.first=="IOGVAH264EncodeCapabilities"&&r.second.t==Value::kDict&&r.second.dict.size()==2);
  assert(r.second.dict[0].first=="VTRating"&&r.second.dict[0].second.num==kRgfxH264EncodeRating&&
         r.second.dict[0].second.bits==32);
  assert(r.second.dict[1].first=="VTQualityRating"&&r.second.dict[1].second.num==kRgfxH264EncodeQualityRating&&
         r.second.dict[1].second.bits==32);
  puts("PASS x86-specific registry keys, widths and VT ratings match vendored Reims");
}
#endif
