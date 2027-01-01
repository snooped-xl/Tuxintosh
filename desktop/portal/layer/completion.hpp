// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

// Resources of portal uploads are private to single-use command buffers.
// Retire each submission as a unit on a worker, never by number of frames.
struct Import {
    VkDevice dev{};
    VkBuffer buffer{};
    VkImage image{};
    VkDeviceMemory memory{};
    PFN_vkDestroyBuffer destroy{};
    PFN_vkDestroyImage destroyImage{};
    PFN_vkFreeMemory freeMem{};
    uint32_t app{};
    int lease=-1;
    Request done{};
    // A duplicated dma-buf descriptor pins the exact open file description
    // for F_DUPFD_QUERY. Never look up an import by fd number or inode.
    int identity=-1;
    Response description{};
    uint32_t family=VK_QUEUE_FAMILY_IGNORED;
    std::chrono::steady_clock::time_point expires{};
    void acknowledge(){
        if(lease<0)return;
        (void)send(lease,&done,sizeof done,MSG_NOSIGNAL|MSG_DONTWAIT);
        close(lease);lease=-1;
    }
    explicit Import(VkDevice d):dev(d){}
    ~Import(){
        if(buffer)destroy(dev,buffer,nullptr);
        if(image)destroyImage(dev,image,nullptr);
        if(memory)freeMem(dev,memory,nullptr);
        if(identity>=0)close(identity);
        acknowledge();
    }
};
using Upload=std::shared_ptr<Import>;
using Uploads=std::vector<Upload>;
using Batch=std::map<VkCommandBuffer,Uploads>;
struct Collector {
    using Clock=std::chrono::steady_clock;
    // Up to twelve swapchain imports (3-4 concurrent multi-buffered Linux windows
    // up to 1440p/4K). This pool contains only retired, foreign-owned imports with
    // no producer lease. A live import is never shared.
    static constexpr uint64_t maxBytes=32u<<20;
    using Pool=std::array<Upload,12>;
    Pool ready{};
    VkDevice dev;
    PFN_vkCreateFence create;
    PFN_vkDestroyFence destroy;
    PFN_vkWaitForFences wait;
    PFN_vkQueueSubmit submit;
    PFN_vkQueueWaitIdle idle;
    struct Job {VkFence fence{};Batch uploads;};
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Job> jobs;
    bool stopping=false;
    std::thread worker;
    Batch pending;
    Upload take(const Response& f,uint32_t family,int fd){
        std::lock_guard lock(mutex);
        const auto now=Clock::now();
        for(auto& u:ready){
            if(!u || u->expires<=now || family!=u->family)continue;
            const auto& r=u->description;
            if(r.session!=f.session || r.id!=f.id || r.w!=f.w || r.h!=f.h ||
               r.type!=f.type || r.flags!=f.flags || r.hi!=f.hi || r.lo!=f.lo ||
               r.modifier!=f.modifier)continue;
            // Linux 6.10+. On older kernels, errors always mean a miss.
            if(fcntl(u->identity,1027 /* F_DUPFD_QUERY */,fd)==1)return std::move(u);
        }
        return {};
    }
    void recycle(Upload& u){
        if(u->identity<0)return;
        Upload evicted;
        {
            std::lock_guard lock(mutex);
            if(stopping)return;
            auto* slot=&ready[0];
            for(auto& entry:ready){
                if(!entry){slot=&entry;break;}
                if(entry->expires<(*slot)->expires)slot=&entry;
            }
            evicted=std::move(*slot);
            u->acknowledge();
            u->expires=Clock::now()+std::chrono::milliseconds(500);
            *slot=std::move(u);
        }
        // Destroy any evicted Vulkan objects outside the mutex.
    }
    explicit Collector(VkDevice d,PFN_vkGetDeviceProcAddr gdp):dev(d) {
#define LOAD(field,fn) field=reinterpret_cast<PFN_vk##fn>(gdp(d,"vk" #fn))
        LOAD(create,CreateFence);LOAD(destroy,DestroyFence);LOAD(wait,WaitForFences);
        LOAD(submit,QueueSubmit);LOAD(idle,QueueWaitIdle);
#undef LOAD
        worker=std::thread([this]{
            while(true){
                Job job;
                Pool expired{};
                {
                    std::unique_lock lock(mutex);
                    auto deadline=Clock::time_point::max();
                    for(auto& u:ready)if(u && u->expires<deadline)deadline=u->expires;
                    auto wake=[this]{return stopping || !jobs.empty();};
                    if(deadline==Clock::time_point::max())changed.wait(lock,wake);
                    else changed.wait_until(lock,deadline,wake);
                    if(stopping && jobs.empty())break;
                    if(deadline!=Clock::time_point::max()){
                        const auto now=Clock::now();
                        for(size_t i=0;i<ready.size();++i)
                            if(ready[i] && ready[i]->expires<=now)expired[i]=std::move(ready[i]);
                    }
                    if(jobs.empty())continue;
                    job=std::move(jobs.front());jobs.pop_front();
                }
                expired={};
                const auto status=wait(dev,1,&job.fence,VK_TRUE,UINT64_MAX);
                destroy(dev,job.fence,nullptr);
                if(status==VK_SUCCESS)
                    for(auto& item:job.uploads)
                        for(auto& u:item.second)recycle(u);
                // Job destructors close producer leases only after completion.
            }
        });
    }
    VkFence newFence(){
        VkFenceCreateInfo ci{};ci.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        VkFence fence{};
        return create(dev,&ci,nullptr,&fence)==VK_SUCCESS ? fence : VK_NULL_HANDLE;
    }
    void enqueue(VkQueue queue,Batch uploads,VkFence fence=VK_NULL_HANDLE){
        if(!fence){
            // A caller-owned fence may be reset, exported or destroyed once
            // submit returns. Place our own fence after it on the same queue.
            fence=newFence();
            if(!fence || submit(queue,0,nullptr,fence)!=VK_SUCCESS){
                (void)idle(queue);if(fence)destroy(dev,fence,nullptr);return;
            }
        }
        {
            std::lock_guard lock(mutex);jobs.push_back({fence,std::move(uploads)});
        }
        changed.notify_one();
    }
    ~Collector(){
        {std::lock_guard lock(mutex);stopping=true;}
        changed.notify_one();worker.join();
    }
};
static std::mutex registryLock;
static std::map<VkDevice,std::shared_ptr<Collector>> collectors;
static std::atomic<unsigned> recorded{0};
[[maybe_unused]] static Upload takeImport(VkDevice d,const Response& f,uint32_t family,int fd){
    std::shared_ptr<Collector> c;
    {
        std::lock_guard guard(registryLock);
        auto it=collectors.find(d);
        if(it==collectors.end())return {};
        c=it->second;
    }
    return c->take(f,family,fd);
}
static void retain(VkDevice d,PFN_vkGetDeviceProcAddr gdp,VkCommandBuffer cmd,const Upload& upload){
    std::lock_guard guard(registryLock);
    auto& c=collectors[d];
    if(!c)c=std::make_shared<Collector>(d,gdp);
    c->pending[cmd].push_back(upload);
    recorded.fetch_add(1,std::memory_order_release);
}
extern "C" void portal_cleanup(VkDevice d){
    std::shared_ptr<Collector> old;
    {
        std::lock_guard guard(registryLock);
        auto i=collectors.find(d);if(i==collectors.end())return;
        old=std::move(i->second);collectors.erase(i);
        for(auto& pair:old->pending)recorded.fetch_sub(pair.second.size(),std::memory_order_release);
    }
}
// Move just this call's imports before entering the driver. Timeline progress
// may wake a recorder as soon as the GPU finishes, even before submit returns.
template<typename Info,typename Next>
static VkResult submitTracked(VkDevice d,VkQueue queue,uint32_t n,const Info* infos,
                              VkFence caller,Next next){
    if(!recorded.load(std::memory_order_acquire))return next(queue,n,infos,caller);
    std::shared_ptr<Collector> c;
    Batch uploads;
    unsigned count=0;
    {
        std::lock_guard guard(registryLock);
        auto found=collectors.find(d);
        if(found!=collectors.end()){
            c=found->second;
            auto take=[&](VkCommandBuffer cmd){
                auto node=c->pending.extract(cmd);
                if(node.empty())return;
                count+=node.mapped().size();
                uploads.insert(std::move(node));
            };
            for(uint32_t i=0;i<n;++i){
                if constexpr(std::is_same_v<Info,VkSubmitInfo>){
                    for(uint32_t j=0;j<infos[i].commandBufferCount;++j)
                        take(infos[i].pCommandBuffers[j]);
                }else{
                    for(uint32_t j=0;j<infos[i].commandBufferInfoCount;++j)
                        take(infos[i].pCommandBufferInfos[j].commandBuffer);
                }
            }
            if(count)recorded.fetch_sub(count,std::memory_order_release);
        }
    }
    if(!count)return next(queue,n,infos,caller);
    VkFence own=caller ? VK_NULL_HANDLE : c->newFence();
    VkResult status=next(queue,n,infos,caller ? caller : own);
    if(status==VK_SUCCESS){
        c->enqueue(queue,std::move(uploads),own);
    }else{
        // An out-of-memory submit may be retried without re-recording.
        if(own)c->destroy(d,own,nullptr);
        std::lock_guard guard(registryLock);
        c->pending.merge(uploads);
        recorded.fetch_add(count,std::memory_order_release);
    }
    return status;
}
extern "C" VkResult portal_submit(VkDevice d,VkQueue queue,uint32_t n,const VkSubmitInfo* infos,
                                 VkFence caller,PFN_vkQueueSubmit next){
    return submitTracked(d,queue,n,infos,caller,next);
}
extern "C" VkResult portal_submit2(VkDevice d,VkQueue queue,uint32_t n,const VkSubmitInfo2* infos,
                                  VkFence caller,PFN_vkQueueSubmit2 next){
    return submitTracked(d,queue,n,infos,caller,next);
}
extern "C" void portal_discard(VkDevice d,VkCommandBuffer cmd){
    if(!recorded.load(std::memory_order_acquire))return;
    Batch::node_type old;
    {
        std::lock_guard guard(registryLock);
        auto it=collectors.find(d);if(it==collectors.end())return;
        old=it->second->pending.extract(cmd);
        if(!old.empty())recorded.fetch_sub(old.mapped().size(),std::memory_order_release);
    }
}
