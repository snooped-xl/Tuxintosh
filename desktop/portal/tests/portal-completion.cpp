// SPDX-License-Identifier: GPL-3.0-or-later
// No Vulkan driver, desktop or application needed. Compile with
// c++ -std=c++20 -pthread tests/portal-completion.cpp -o portal-completion
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cstring>
#include <sys/socket.h>
#include <unistd.h>
#include "../wire.hpp"
#include "../layer/portal_layer.h"
#include "../layer/completion.hpp"

namespace {
const auto device=reinterpret_cast<VkDevice>(1);
const auto queue=reinterpret_cast<VkQueue>(2);
const auto caller=reinterpret_cast<VkFence>(3);
const VkCommandBuffer cmds[]={reinterpret_cast<VkCommandBuffer>(4),reinterpret_cast<VkCommandBuffer>(5)};
const auto own=reinterpret_cast<VkFence>(6);
std::atomic<unsigned> waits{},destroys{};
std::atomic<bool> allowWait{};
unsigned creates,extra,idles;
bool failCreate,failSubmit,failExtra;
VkFence observed;
VkResult create(VkDevice,const VkFenceCreateInfo*,const VkAllocationCallbacks*,VkFence* out){
    ++creates;
    if(failCreate)return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    *out=own;
    return VK_SUCCESS;
}
void destroy(VkDevice,VkFence f,const VkAllocationCallbacks*){
    assert(f==own);++destroys;
}
VkResult wait(VkDevice,uint32_t n,const VkFence* fences,VkBool32,uint64_t){
    assert(n==1 && *fences==own);
    ++waits;
    allowWait.wait(false);
    return VK_SUCCESS;
}
VkResult submit(VkQueue,uint32_t n,const VkSubmitInfo* infos,VkFence f){
    if(n){observed=f;return failSubmit?VK_ERROR_OUT_OF_DEVICE_MEMORY:VK_SUCCESS;}
    assert(!infos && f==own);
    ++extra;
    return failExtra?VK_ERROR_OUT_OF_HOST_MEMORY:VK_SUCCESS;
}
VkResult submit2(VkQueue,uint32_t n,const VkSubmitInfo2*,VkFence f){
    assert(n);
    observed=f;
    return failSubmit?VK_ERROR_OUT_OF_DEVICE_MEMORY:VK_SUCCESS;
}
VkResult idle(VkQueue){++idles;return VK_SUCCESS;}
PFN_vkVoidFunction gdp(VkDevice,const char* name){
#define PROC(fn,impl) if(!strcmp(name,"vk" #fn))return reinterpret_cast<PFN_vkVoidFunction>(impl)
    PROC(CreateFence,create);PROC(DestroyFence,destroy);PROC(WaitForFences,wait);
    PROC(QueueSubmit,submit);PROC(QueueWaitIdle,idle);
#undef PROC
    return nullptr;
}
int attach(unsigned ix){
    int socks[2]{};
    assert(socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,socks)==0);
    auto upload=std::make_shared<Import>(device);
    upload->lease=socks[0];
    upload->done={{'D','O','N','2'},1,2,ix};
    retain(device,gdp,cmds[ix],upload);
    return socks[1];
}
void received(int fd,bool ready,unsigned ix){
    Request r{};
    auto n=recv(fd,&r,sizeof r,MSG_DONTWAIT);
    if(!ready){assert(n<0 && errno==EAGAIN);return;}
    assert(n==sizeof r && !memcmp(r.tag,"DON2",4) && r.seq==ix);
    close(fd);
}
void cleanup(){
    allowWait=true;allowWait.notify_all();
    portal_cleanup(device);
    assert(recorded==0 && collectors.empty());
    allowWait=false;
}
void reuse(VkSubmitInfo& s){
    // Two opens of the same inode are distinct. Only a duplicated open
    // file description (as passed by SCM_RIGHTS) may reuse an import.
    int fd=open("/dev/null",O_RDONLY|O_CLOEXEC);
    int unrelated=open("/dev/null",O_RDONLY|O_CLOEXEC);
    assert(fd>=0 && unrelated>=0);
    if(fcntl(fd,1027 /* F_DUPFD_QUERY */,fd)!=1){
        close(fd);close(unrelated);return;
    }
    Response r{{'R','A','W','2'},1,2,3,640,480,0,2560,4,0,5};
    int a=attach(0);
    {
        std::lock_guard guard(registryLock);
        auto& u=collectors.at(device)->pending.at(cmds[0]).back();
        u->identity=fcntl(fd,F_DUPFD_CLOEXEC,3);
        assert(u->identity>=0);
        u->description=r;
        u->family=6;
    }
    s.commandBufferCount=1;
    assert(portal_submit(device,queue,1,&s,nullptr,submit)==VK_SUCCESS);
    assert(!takeImport(device,r,6,fd));
    received(a,false,0);
    allowWait=true;allowWait.notify_all();
    Request ack{};
    assert(recv(a,&ack,sizeof ack,0)==sizeof ack && !memcmp(ack.tag,"DON2",4));
    close(a);
    assert(!takeImport(device,r,6,unrelated));
    assert(!takeImport(device,r,7,fd));
    auto other=r;
    ++other.session;assert(!takeImport(device,other,6,fd));
    other=r;++other.id;assert(!takeImport(device,other,6,fd));
    other=r;++other.hi;assert(!takeImport(device,other,6,fd));
    other=r;++other.modifier;assert(!takeImport(device,other,6,fd));
    ++r.seq;
    auto reused=takeImport(device,r,6,fd);
    assert(reused && reused->lease<0 && !takeImport(device,r,6,fd));
    std::weak_ptr<Import> lifetime=reused;
    retain(device,gdp,cmds[0],reused);
    reused.reset();
    assert(portal_submit(device,queue,1,&s,nullptr,submit)==VK_SUCCESS);
    for(unsigned i=0;i<200 && !lifetime.expired();++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    assert(lifetime.expired() && !takeImport(device,r,6,fd));
    cleanup();
    close(fd);close(unrelated);
}
}
int main(){
    VkSubmitInfo s{};
    s.commandBufferCount=1;s.pCommandBuffers=cmds;
    // Unrelated work must leave the pending token and queue untouched.
    int b=attach(1);
    assert(portal_submit(device,queue,1,&s,nullptr,submit)==VK_SUCCESS);
    assert(!observed && !creates && recorded==1);
    int a=attach(0);
    s.commandBufferCount=2;
    // Failed submissions can be retried without rebuilding the commands.
    failSubmit=true;
    assert(portal_submit(device,queue,1,&s,nullptr,submit)==VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(observed==own && destroys==1 && !extra && recorded==2);
    received(a,false,0);received(b,false,1);
    failSubmit=false;
    assert(portal_submit(device,queue,1,&s,nullptr,submit)==VK_SUCCESS);
    assert(observed==own && creates==2 && !extra && !recorded);
    received(a,false,0);received(b,false,1);
    cleanup();
    assert(waits==1 && destroys==2);
    received(a,true,0);received(b,true,1);
    // Vulkan 1.3 and KHR use the same path. A caller-owned fence requires
    // exactly one extra submit for the pair. Never wait on that fence.
    VkCommandBufferSubmitInfo cs[2]{};
    VkSubmitInfo2 ss[2]{};
    for(unsigned i=0;i<2;++i){
        cs[i].commandBuffer=cmds[i];
        ss[i].commandBufferInfoCount=1;ss[i].pCommandBufferInfos=&cs[i];
    }
    for(auto f:{own,caller}){
        a=attach(0);b=attach(1);
        assert(portal_submit2(device,queue,2,ss,f==caller?caller:nullptr,submit2)==VK_SUCCESS);
        assert(observed==f && extra==(f==caller) && !idles);
        received(a,false,0);received(b,false,1);
        cleanup();
        received(a,true,0);received(b,true,1);
    }
    assert(waits==3 && destroys==4);
    // Resource pressure on internal operations still drains the queue.
    a=attach(0);failCreate=true;
    assert(portal_submit(device,queue,1,&s,nullptr,submit)==VK_SUCCESS);
    assert(!observed && idles==1 && extra==1);
    received(a,true,0);cleanup();
    a=attach(0);failCreate=false;failExtra=true;
    assert(portal_submit(device,queue,1,&s,caller,submit)==VK_SUCCESS);
    assert(observed==caller && idles==2 && extra==2 && destroys==5);
    received(a,true,0);cleanup();
    // Discarding an unsubmitted command retires only its own resource.
    a=attach(0);b=attach(1);
    portal_discard(device,cmds[0]);
    assert(recorded==1);
    received(a,true,0);received(b,false,1);
    cleanup();received(b,true,1);
    reuse(s);
}
