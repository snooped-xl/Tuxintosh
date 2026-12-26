// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gpu.hpp"
#include <signal.h>
static sockaddr_un addr(const string& path){
    sockaddr_un a{};a.sun_family=AF_UNIX;
    check(!path.empty() && path.front()=='/' && path.size()<sizeof a.sun_path,"invalid socket path");
    memcpy(a.sun_path,path.c_str(),path.size()+1);return a;
}
static void sendfd(int sock,const void *p,size_t size,int fd=-1){
    alignas(cmsghdr) unsigned char ctl[CMSG_SPACE(sizeof(int))]{};
    iovec io{const_cast<void*>(p),size};msghdr m{};m.msg_iov=&io;m.msg_iovlen=1;
    if(fd>=0){
        m.msg_control=ctl;m.msg_controllen=sizeof ctl;
        auto c=CMSG_FIRSTHDR(&m);c->cmsg_level=SOL_SOCKET;c->cmsg_type=SCM_RIGHTS;c->cmsg_len=CMSG_LEN(sizeof fd);
        memcpy(CMSG_DATA(c),&fd,sizeof fd);
    }
    sys(sendmsg(sock,&m,MSG_NOSIGNAL)==(ssize_t)size,"send packet");
}
static bool receive(int sock,void *p,size_t size,FD *output,bool optional=false){
    alignas(cmsghdr) unsigned char ctl[CMSG_SPACE(8*sizeof(int))]{};
    iovec io{p,size};msghdr m{};m.msg_iov=&io;m.msg_iovlen=1;m.msg_control=ctl;m.msg_controllen=sizeof ctl;
    auto n=recvmsg(sock,&m,MSG_CMSG_CLOEXEC);sys(n>=0,"receive packet");
    std::vector<FD> fds;
    for(auto *c=CMSG_FIRSTHDR(&m);c;c=CMSG_NXTHDR(&m,c)){
        if(c->cmsg_level!=SOL_SOCKET || c->cmsg_type!=SCM_RIGHTS) continue;
        auto ptr=reinterpret_cast<int*>(CMSG_DATA(c));auto count=(c->cmsg_len-CMSG_LEN(0))/sizeof(int);
        for(size_t i=0;i<count;i++)fds.emplace_back(ptr[i]);
    }
    if(!n)return false;
    check(n==ssize_t(size) && !(m.msg_flags&(MSG_TRUNC|MSG_CTRUNC)) && (fds.size()==(output?1u:0u) || (optional && fds.empty())),"invalid packet or SCM_RIGHTS count");
    if(output && !fds.empty())*output=std::move(fds[0]);
    return true;
}
