// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// Resources of portal uploads are private to single-use command buffers.
// Never recycle them by number of frames. Attach a fence immediately after
// submission on the same externally synchronized queue and retire on a worker.
struct Import {
    VkDevice dev{};
    VkBuffer buffer{};
    VkImage image{};
    VkDeviceMemory memory{};
    PFN_vkDestroyBuffer destroy{};
    PFN_vkDestroyImage destroyImage{};
    PFN_vkFreeMemory freeMem{};
    int lease=-1;
    Request done{};
    explicit Import(VkDevice d):dev(d){}
    ~Import(){
        if(buffer)destroy(dev,buffer,nullptr);
        if(image)destroyImage(dev,image,nullptr);
        if(memory)freeMem(dev,memory,nullptr);
        if(lease>=0){(void)send(lease,&done,sizeof done,MSG_NOSIGNAL|MSG_DONTWAIT);close(lease);}
    }
};
using Upload=std::shared_ptr<Import>;
using Uploads=std::vector<Upload>;
struct Collector {
    VkDevice dev;
    PFN_vkCreateFence create;
    PFN_vkDestroyFence destroy;
    PFN_vkWaitForFences wait;
    PFN_vkQueueSubmit submit;
    PFN_vkQueueWaitIdle idle;
    struct Job {VkFence fence{};Uploads uploads;};
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Job> jobs;
    bool stopping=false;
    std::thread worker;
    std::map<VkCommandBuffer,Uploads> pending;
    explicit Collector(VkDevice d,PFN_vkGetDeviceProcAddr gdp):dev(d) {
#define LOAD(field,fn) field=reinterpret_cast<PFN_vk##fn>(gdp(d,"vk" #fn))
        LOAD(create,CreateFence);LOAD(destroy,DestroyFence);LOAD(wait,WaitForFences);
        LOAD(submit,QueueSubmit);LOAD(idle,QueueWaitIdle);
#undef LOAD
        worker=std::thread([this]{
            while(true){
                Job job;
                {
                    std::unique_lock lock(mutex);
                    changed.wait(lock,[this]{return stopping || !jobs.empty();});
                    if(jobs.empty())break;
                    job=std::move(jobs.front());jobs.pop_front();
                }
                (void)wait(dev,1,&job.fence,VK_TRUE,UINT64_MAX);
                destroy(dev,job.fence,nullptr);
                // Job destructors close producer leases only after completion.
            }
        });
    }
    void enqueue(VkQueue queue,Uploads uploads){
        VkFenceCreateInfo ci{};ci.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        VkFence fence{};
        if(create(dev,&ci,nullptr,&fence)!=VK_SUCCESS || submit(queue,0,nullptr,fence)!=VK_SUCCESS){
            // Correctness fallback for a device unable to create the fence.
            (void)idle(queue);if(fence)destroy(dev,fence,nullptr);return;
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
extern "C" void portal_submitted(VkDevice d,VkQueue queue,VkCommandBuffer cmd,bool submitted){
    if(!recorded.load(std::memory_order_acquire))return;
    std::shared_ptr<Collector> c;
    Uploads uploads;
    {
        std::lock_guard guard(registryLock);
        auto found=collectors.find(d);if(found==collectors.end())return;
        c=found->second;
        auto i=c->pending.find(cmd);if(i==c->pending.end())return;
        uploads=std::move(i->second);c->pending.erase(i);
        recorded.fetch_sub(uploads.size(),std::memory_order_release);
    }
    if(submitted)c->enqueue(queue,std::move(uploads));
}
