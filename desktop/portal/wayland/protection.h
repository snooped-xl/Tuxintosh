// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

// One connected, inherited socketpair per compositor launch. The other end
// belongs to linux-apps, never the client. No listener or persisted settings.
// Wire layout: native uint64_t arrays, same host, no titles or input data.
class SurfacePacing {
    int fd=-1;
    uint64_t id=0, generation=0, expires=0, nextReport=0;
    uint64_t granted=0, deferred=0, lastTick=0, lastCommit=0, lastDone=0;
    unsigned rate=0, phase=0;
    void reset(){rate=phase=0; expires=0;}
    void disconnect(){reset(); if(fd>=0)close(fd); fd=-1;}
public:
    SurfacePacing(){
        const char* text=std::getenv("TUX_PROTECT_FD");
        if(!text)return;
        int n=-1, type=0;
        socklen_t len=sizeof(type);
        const char* end=text+strlen(text);
        auto parsed=std::from_chars(text,end,n);
        const bool valid=parsed.ec==std::errc{} && parsed.ptr==end;
        unsetenv("TUX_PROTECT_FD");
        if(valid && n>=3 && !getsockopt(n,SOL_SOCKET,SO_TYPE,&type,&len) &&
           type==SOCK_SEQPACKET && !fcntl(n,F_SETFD,FD_CLOEXEC))fd=n;
    }
    SurfacePacing(const SurfacePacing&)=delete;
    ~SurfacePacing(){disconnect();}
    bool enabled() const{return fd>=0;}
    void revoke(){
        if(id){id=0; ++generation; nextReport=0;}
        reset();
    }
    // False means deliver the callback on the normal output tick. Never
    // withhold a buffer release, a commit, or any other surface's callback.
    bool defer(uint64_t surface, uint64_t sent, uint64_t commits, bool pending, unsigned hz){
        // Idle windows generate no periodic reports or control reads. The
        // next commit after a pause starts a new, unrestricted generation.
        if(fd<0 || (surface==id && !pending && commits==lastCommit &&
                     sent==lastDone && nextReport))return false;
        lastCommit=commits; lastDone=sent;
        timespec ts{};
        if(clock_gettime(CLOCK_MONOTONIC,&ts)){disconnect();return false;}
        const uint64_t now=ts.tv_sec*1000000000ULL+ts.tv_nsec;
        if(surface!=id || (id && now-lastTick>100000000)){
            id=surface; ++generation; reset(); nextReport=0;
            granted=deferred=0;
        }
        lastTick=now;
        if(now>=expires)reset();
        // Keep per-tick control work bounded even for a broken controller.
        for(int i=0;i<8;i++){
            uint64_t request[4];
            const auto n=recv(fd,request,sizeof(request),MSG_DONTWAIT|MSG_TRUNC);
            if(n<0 && (errno==EAGAIN || errno==EWOULDBLOCK))break;
            if(n!=sizeof(request)){disconnect();return false;}
            const auto [when,target,epoch,limit]=request;
            if(!id || target!=id || epoch!=generation || when>now ||
               now-when>250000000 || limit<10 || limit>=hz){reset();continue;}
            if(rate!=limit){rate=unsigned(limit); phase=hz-rate;}
            expires=when+2000000000ULL;
        }
        if(now>=nextReport){
            const uint64_t report[]={now,id,generation,sent,commits,granted,deferred};
            if(send(fd,report,sizeof(report),MSG_DONTWAIT|MSG_NOSIGNAL)!=sizeof(report)){
                disconnect();return false;
            }
            nextReport=id ? now+100000000 : UINT64_MAX;
        }
        if(!pending || !id)return false;
        if(rate){
            phase+=rate;
            if(phase<hz){++deferred;return true;}
            phase-=hz;
        }
        ++granted;
        return false;
    }
};
