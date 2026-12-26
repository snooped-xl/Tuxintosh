// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

// An application has a dedicated socket. A session distinguishes relaunches.
// The same sequence number can be in flight on multiple surfaces.
struct Request {char tag[4];uint32_t session,id,seq;};
struct Response {char tag[4];uint32_t session,id,seq,w,h,lo,hi,type,flags;uint64_t modifier;};
struct Ack {char tag[4];uint32_t id,seq;};
struct Frame {
    char tag[4];
    uint32_t id,seq,w,h,format,stride,offset,flags,planes;
    uint64_t mod;
    uint32_t session,reserved;
};
static_assert(sizeof(Frame)==56 && sizeof(Ack)==12 && sizeof(Request)==16 && sizeof(Response)==48);
static_assert(__BYTE_ORDER__==__ORDER_LITTLE_ENDIAN__);
