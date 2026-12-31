// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>
#include <string.h>

// One record always fits in PIPE_BUF. Small UTF-8 messages keep their old
// layout. A typed message repeats its kind, total byte length and byte offset
// on every fragment so an interrupted gesture cannot prefix another one.
typedef struct {uint32_t surface,token,length;char text[4084];} ClipPacket;
enum { ClipText=1, ClipPNG=2, ClipFiles=3, ClipChunk=4080, ClipSpontaneousToken=0x80000000u };
static inline uint32_t clipLimit(uint32_t kind){
    return kind==ClipText?8u<<20:kind==ClipPNG?64u<<20:kind==ClipFiles?1u<<20:0;
}
static inline int clipPNG(const void *data,uint32_t n){
    const unsigned char *p=(const unsigned char *)data;
    if(n<57 || memcmp(p,"\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR",16) ||
       memcmp(p+n-12,"\0\0\0\0IEND\xae\x42\x60\x82",12))return 0;
    const uint32_t w=((uint32_t)p[16]<<24)|(p[17]<<16)|(p[18]<<8)|p[19];
    const uint32_t h=((uint32_t)p[20]<<24)|(p[21]<<16)|(p[22]<<8)|p[23];
    return w && h && w<=32768 && h<=32768 && (uint64_t)w*h<=67108864;
}
static inline uint32_t clipEncode(ClipPacket *packet,uint32_t surface,uint32_t token,
                                  uint32_t kind,const void *data,uint32_t total,uint32_t offset){
    if(!total || total>clipLimit(kind) || offset>=total || !token || !surface)return 0;
    memset(packet,0,sizeof(*packet));packet->surface=surface;packet->token=token;
    if(kind==ClipText && total<=sizeof packet->text){
        if(offset)return 0;
        packet->length=total;memcpy(packet->text,data,total);return total;
    }
    packet->length=0x80000000u|(kind<<28)|total;
    uint32_t count=total-offset;if(count>ClipChunk)count=ClipChunk;
    memcpy(packet->text,&offset,4);memcpy(packet->text+4,(const char*)data+offset,count);
    return count;
}
typedef struct {uint32_t kind,total,offset,count;const char *data;} ClipFragment;
static inline int clipDecode(const ClipPacket *packet,ClipFragment *f){
    if(!packet->surface || !packet->token || !packet->length)return 0;
    if(packet->length<=sizeof packet->text){
        f->kind=ClipText;f->total=f->count=packet->length;f->offset=0;f->data=packet->text;
        return 1;
    }
    if(!(packet->length&0x80000000u))return 0;
    f->kind=(packet->length>>28)&7u;f->total=packet->length&0x0fffffffu;
    memcpy(&f->offset,packet->text,4);
    if(!f->total || f->total>clipLimit(f->kind) || f->offset>=f->total || f->offset%ClipChunk)return 0;
    f->count=f->total-f->offset;if(f->count>ClipChunk)f->count=ClipChunk;
    f->data=packet->text+4;return 1;
}
