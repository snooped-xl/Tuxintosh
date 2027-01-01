// SPDX-License-Identifier: GPL-3.0-or-later
// Lab only. A process-local layer records the import into the Mac application's texture.
#include "layer/portal_layer.h"
#include "wire.hpp"
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <unistd.h>
#include <atomic>
#include <array>
#include <map>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <unordered_map>
#include <vector>
#include <utility>
namespace {
std::mutex poolLock;
std::unordered_map<uint32_t, std::vector<int>> sockPool;
int acquire_socket(uint32_t app) {
    std::lock_guard guard(poolLock);
    auto it = sockPool.find(app);
    if (it != sockPool.end() && !it->second.empty()) {
        int fd = it->second.back();
        it->second.pop_back();
        return fd;
    }
    return -1;
}
void portal_return_socket(uint32_t app, int fd) {
    if (fd < 0) return;
    std::lock_guard guard(poolLock);
    auto& list = sockPool[app];
    if (list.size() < 4) list.push_back(fd);
    else close(fd);
}
}
#include "layer/completion.hpp"
#include "layer/direct.hpp"
namespace {
struct File {
    int fd=-1;
    ~File(){if(fd>=0) close(fd);}
};
bool connect_portal(unsigned app, File& sock) {
    char built[sizeof(sockaddr_un::sun_path)]{};
    const char *path=nullptr;
    const char *dir=getenv("TUXINTOSH_PORTAL_DIR");
    if(dir && *dir) {
        struct stat st{};
        if(lstat(dir,&st) || !S_ISDIR(st.st_mode) || st.st_uid!=getuid() || (st.st_mode&077)) return false;
        int n=snprintf(built,sizeof built,"%s/%u.sock.out",dir,app);
        if(n<=0 || n>=(int)sizeof built) return false;
        path=built;
    } else if(app==1 || app==2) {
        path=getenv(app==1?"TUXINTOSH_PORTAL_1":"TUXINTOSH_PORTAL_2");
    }
    sockaddr_un addr{};
    if(!path || !*path || strlen(path)>=sizeof(addr.sun_path)) return false;
    addr.sun_family=AF_UNIX;
    strcpy(addr.sun_path,path);
    sock.fd=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0);
    if(sock.fd<0)return false;
    timeval wait{0,150000};
    setsockopt(sock.fd,SOL_SOCKET,SO_RCVTIMEO,&wait,sizeof wait);
    setsockopt(sock.fd,SOL_SOCKET,SO_SNDTIMEO,&wait,sizeof wait);
    if(connect(sock.fd,(sockaddr*)&addr,sizeof(addr)))return false;
    ucred peer{}; socklen_t len=sizeof(peer);
    if(getsockopt(sock.fd,SOL_SOCKET,SO_PEERCRED,&peer,&len)||peer.uid!=getuid())return false;
    return true;
}
bool request(unsigned app, uint32_t session, uint32_t id, uint32_t seq, Response& out, File& fd, File& sock,bool raw) {
    for(int attempt=0; attempt<2; ++attempt){
        bool pooled=false;
        if(sock.fd<0){
            if(attempt==0){
                sock.fd=acquire_socket(app);
                pooled=(sock.fd>=0);
            }
            if(sock.fd<0 && !connect_portal(app,sock))return false;
        }
        Request query{{'G','E','T','2'},session,id,seq};
        if(raw)memcpy(query.tag,"RAW2",4);
        if(send(sock.fd,&query,sizeof(query),MSG_NOSIGNAL)!=sizeof(query)){
            close(sock.fd);sock.fd=-1;
            if(pooled)continue;
            return false;
        }
        alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(int))]{};
        iovec io{&out,sizeof(out)};
        msghdr msg{}; msg.msg_control=control;msg.msg_controllen=sizeof(control);
        msg.msg_iov=&io;msg.msg_iovlen=1;
        auto n=recvmsg(sock.fd,&msg,MSG_CMSG_CLOEXEC);
        int count=0;
        for(cmsghdr *c=CMSG_FIRSTHDR(&msg);c;c=CMSG_NXTHDR(&msg,c)){
            if(c->cmsg_level!=SOL_SOCKET || c->cmsg_type!=SCM_RIGHTS)continue;
            auto handles=(c->cmsg_len-CMSG_LEN(0))/sizeof(int);
            for(size_t i=0;i<handles;++i){
                int value=-1;
                memcpy(&value,CMSG_DATA(c)+i*sizeof(int),sizeof(int));
                if(count++==0)fd.fd=value;
                else close(value);
            }
        }
        if(n<=0){
            if(fd.fd>=0){close(fd.fd);fd.fd=-1;}
            close(sock.fd);sock.fd=-1;
            if(pooled)continue;
            return false;
        }
        return count==1 && fd.fd>=0 && n==sizeof(out) && !(msg.msg_flags&(MSG_TRUNC|MSG_CTRUNC)) && (!memcmp(out.tag,"GPU2",4) || (raw && !memcmp(out.tag,"RAW2",4))) && out.session==session && out.id==id && out.seq==seq;
    }
    return false;
}
std::atomic<unsigned> failures{0},transfers{0},directs{0};
}
extern "C" void portal_copy(VkDevice d,VkPhysicalDevice physical,PFN_vkGetInstanceProcAddr gip,VkInstance instance,
    PFN_vkGetDeviceProcAddr gdp,VkCommandBuffer cmd,VkImage dest,VkImageLayout layout,
    uint32_t app,uint32_t session,uint32_t id,uint32_t seq,uint32_t w,uint32_t h,uint32_t family,bool direct){
    if(!app||app>0x7fffffffu||!w||w>4096||!h||h>4096)return;
    Response frame{};
    File fd,channel;
    bool found=request(app,session,id,seq,frame,fd,channel,direct);
    if(found && !memcmp(frame.tag,"RAW2",4) && frame.w==w && frame.h==h){
        if(directCopy(d,physical,gip,instance,gdp,cmd,dest,layout,family,app,frame,fd.fd,channel.fd)){
            if(++directs<=3)fprintf(stderr,"portal-transfer: single-copy DMA-BUF app=%u surface=%u seq=%u\n",app,id,seq);
            return;
        }
        if(fd.fd>=0){close(fd.fd);fd.fd=-1;}
        found=request(app,session,id,seq,frame,fd,channel,false);
    }
    if(found && channel.fd>=0) portal_return_socket(app, std::exchange(channel.fd, -1));
    if(!found||frame.w!=w||frame.h!=h||frame.hi||frame.type>=32||frame.lo<w*h*4||frame.lo>128u*1024*1024){
        auto n=++failures;
        if(n<=8 || n%120==0)
            fprintf(stderr,"portal-transfer: no match app=%u seq=%u got=%u,%ux%u error=%d fails=%u\n",app,seq,frame.seq,frame.w,frame.h,errno,n);
        return;
    }
#define FN(x) auto x=reinterpret_cast<PFN_vk##x>(gdp(d,"vk" #x)); if(!x)return
    FN(CreateBuffer);FN(DestroyBuffer);FN(AllocateMemory);FN(FreeMemory);FN(GetBufferMemoryRequirements);FN(BindBufferMemory);FN(CmdPipelineBarrier);FN(CmdCopyBufferToImage);
#undef FN
    auto upload=std::make_shared<Import>(d);auto& cur=*upload;cur.destroy=DestroyBuffer;cur.freeMem=FreeMemory;
    auto fail=[&](const char* op,int err){fprintf(stderr,"portal-transfer: %s failed %d\n",op,err);};
    VkExternalMemoryBufferCreateInfo ext{};ext.sType=VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
    ext.handleTypes=VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkBufferCreateInfo desc{};desc.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    desc.pNext=&ext;desc.size=w*h*4;desc.usage=VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    desc.sharingMode=VK_SHARING_MODE_EXCLUSIVE;
    VkResult r=CreateBuffer(d,&desc,nullptr,&cur.buffer);
    if(r!=VK_SUCCESS)return fail("create",r);
    VkMemoryRequirements req{};GetBufferMemoryRequirements(d,cur.buffer,&req);
    if(req.size>frame.lo||!(req.memoryTypeBits&(1u<<frame.type)))return fail("memory layout",-1);
    VkMemoryDedicatedAllocateInfo dedicated{};dedicated.sType=VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.buffer=cur.buffer;
    VkImportMemoryFdInfoKHR imp{};imp.sType=VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
    imp.pNext=&dedicated;imp.handleType=VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;imp.fd=fd.fd;
    VkMemoryAllocateInfo alloc{};alloc.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.pNext=&imp;alloc.memoryTypeIndex=frame.type;alloc.allocationSize=frame.lo;
    r=AllocateMemory(d,&alloc,nullptr,&cur.memory);
    if(r!=VK_SUCCESS)return fail("import",r);
    fd.fd=-1;
    r=BindBufferMemory(d,cur.buffer,cur.memory,0);
    if(r!=VK_SUCCESS)return fail("bind",r);
    // The broker released ownership before the completed, fenced export. Each
    // resource is immutable and independent. No CPU pixel mapping in either process.
    VkBufferMemoryBarrier bar{};bar.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bar.srcQueueFamilyIndex=VK_QUEUE_FAMILY_EXTERNAL;bar.dstQueueFamilyIndex=family;
    bar.buffer=cur.buffer;bar.size=VK_WHOLE_SIZE;bar.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
    CmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,1,&bar,0,nullptr);
    VkBufferImageCopy area{};area.imageSubresource.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT;
    area.imageSubresource.layerCount=1;area.imageExtent={w,h,1};
    CmdCopyBufferToImage(cmd,cur.buffer,dest,layout,1,&area);
    retain(d,gdp,cmd,upload);
    if(++transfers<=3)fprintf(stderr,"portal-transfer: opaque GPU copy app=%u surface=%u seq=%u\n",app,id,seq);
}
