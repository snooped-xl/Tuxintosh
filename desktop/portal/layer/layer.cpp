// SPDX-License-Identifier: GPL-3.0-or-later
// Per-process explicit Vulkan layer for the isolated Apfelkern portal.
// All other operations are passed down the loader chain without modification.
#include "portal_layer.h"
#include <vulkan/vk_layer.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <algorithm>

namespace {
constexpr VkDeviceSize stage_size = 16u << 20;
constexpr VkBufferUsageFlags stage_usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                           VK_BUFFER_USAGE_TRANSFER_DST_BIT;
constexpr uint32_t tail[] = {0xbfb32ca1u,0x90d91277u,};
constexpr uint32_t head[] = {0x50464b41u,0x324c5452u,0x524b524du,2u};
struct Message { uint32_t app, session, id, seq, width, height; };
struct Stage { VkDeviceMemory memory{}; const uint8_t* bytes{}; };
struct Image { VkFormat format; uint32_t width, height; };
struct Instance {
    VkInstance handle;
    PFN_vkGetInstanceProcAddr gip;
    PFN_GetPhysicalDeviceProcAddr gphys;
    PFN_vkDestroyInstance destroy;
    bool enabled, trace;
    uint32_t api;
};
struct Device {
    Instance parent{};
    VkPhysicalDevice physical{};
    bool direct=false;
    uint32_t family=VK_QUEUE_FAMILY_IGNORED;
    VkDevice handle{};
    PFN_vkGetDeviceProcAddr gdp{};
    PFN_vkDestroyDevice destroy{};
    PFN_vkCreateImage create_image{};
    PFN_vkDestroyImage destroy_image{};
    PFN_vkCreateBuffer create_buffer{};
    PFN_vkDestroyBuffer destroy_buffer{};
    PFN_vkBindBufferMemory bind{};
    PFN_vkMapMemory map{};
    PFN_vkUnmapMemory unmap{};
    PFN_vkFreeMemory release{};
    PFN_vkCmdCopyBufferToImage copy{};
    std::mutex mutex;
    std::unordered_map<VkBuffer,Stage> staging;
    std::unordered_map<VkImage,Image> images;
    std::atomic<uint64_t> hits{0}, candidates{0}, shapes{0}, tiny{0};
};
using DevicePtr = std::shared_ptr<Device>;
// The loader dispatch key is shared by an instance and its physical devices,
// and by a device and its command buffers. Never inspect non-dispatch handles.
void* key(const void* obj) {
    void* value{};
    if (obj) std::memcpy(&value,obj,sizeof value);
    return value;
}
std::mutex lock;
std::unordered_map<void*,Instance> instances;
std::unordered_map<void*,DevicePtr> devices;
Instance instance(const void* obj) {
    std::lock_guard hold(lock);
    auto it=instances.find(key(obj));
    return it==instances.end() ? Instance{} : it->second;
}
DevicePtr device(const void* obj) {
    std::lock_guard hold(lock);
    auto it=devices.find(key(obj));
    return it==devices.end() ? DevicePtr{} : it->second;
}
bool flag(const char* name) {
    const char* val=std::getenv(name);
    return val && !std::strcmp(val,"1");
}
template<class T> T* link(const void* next, VkStructureType type) {
    for (auto p=static_cast<const VkBaseInStructure*>(next); p; p=p->pNext) {
        if (p->sType!=type) continue;
        auto entry=reinterpret_cast<T*>(const_cast<VkBaseInStructure*>(p));
        if (entry->function==VK_LAYER_LINK_INFO) return entry;
    }
    return nullptr;
}
VKAPI_ATTR VkResult VKAPI_CALL createInstance(const VkInstanceCreateInfo* info,
        const VkAllocationCallbacks* alloc, VkInstance* out) {
    auto l=link<VkLayerInstanceCreateInfo>(info->pNext,VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO);
    if (!l || !l->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    const auto gip=l->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    const auto phys=l->u.pLayerInfo->pfnNextGetPhysicalDeviceProcAddr;
    l->u.pLayerInfo=l->u.pLayerInfo->pNext;
    auto next=reinterpret_cast<PFN_vkCreateInstance>(gip(VK_NULL_HANDLE,"vkCreateInstance"));
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    auto status=next(info,alloc,out);
    if (status!=VK_SUCCESS) return status;
    Instance data{*out,gip,phys,reinterpret_cast<PFN_vkDestroyInstance>(gip(*out,"vkDestroyInstance")),
                  flag("APFELKERN_PORTAL_LAYER"),flag("APFELKERN_PORTAL_TRACE"),
                  info->pApplicationInfo?info->pApplicationInfo->apiVersion:VK_API_VERSION_1_0};
    if (data.trace) std::fprintf(stderr,"portal-layer: instance enabled=%u\n",unsigned(data.enabled));
    { std::lock_guard hold(lock); instances[key(*out)]=data; }
    return status;
}
VKAPI_ATTR void VKAPI_CALL destroyInstance(VkInstance obj, const VkAllocationCallbacks* alloc) {
    if (!obj) return;
    auto data=instance(obj);
    { std::lock_guard hold(lock); instances.erase(key(obj)); }
    if (data.destroy) data.destroy(obj,alloc);
}
VKAPI_ATTR VkResult VKAPI_CALL createDevice(VkPhysicalDevice physical,
        const VkDeviceCreateInfo* info, const VkAllocationCallbacks* alloc, VkDevice* out) {
    auto l=link<VkLayerDeviceCreateInfo>(info->pNext,VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO);
    if (!l || !l->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    auto parent=instance(physical);
    if (!parent.handle) return VK_ERROR_INITIALIZATION_FAILED;
    auto gip=l->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    auto gdp=l->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    l->u.pLayerInfo=l->u.pLayerInfo->pNext;
    auto next=reinterpret_cast<PFN_vkCreateDevice>(gip(parent.handle,"vkCreateDevice"));
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    // Direct import is negotiated only for the explicitly enabled portal.
    // Never require optional extensions on unrelated Vulkan devices.
    VkDeviceCreateInfo adjusted=*info;
    std::vector<const char*> extensions;
    bool direct=parent.enabled && flag("APFELKERN_PORTAL_DIRECT") && parent.api>=VK_API_VERSION_1_1;
    if(direct){
        auto enumerate=reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(gip(parent.handle,"vkEnumerateDeviceExtensionProperties"));
        uint32_t n=0;
        direct=enumerate && enumerate(physical,nullptr,&n,nullptr)==VK_SUCCESS && n && n<=8192;
        std::vector<VkExtensionProperties> available(direct?n:0);
        if(direct)direct=enumerate(physical,nullptr,&n,available.data())==VK_SUCCESS;
        for(uint32_t i=0;i<info->enabledExtensionCount;++i)extensions.push_back(info->ppEnabledExtensionNames[i]);
        for(auto* name:{"VK_KHR_external_memory_fd","VK_EXT_external_memory_dma_buf","VK_EXT_image_drm_format_modifier",
                        "VK_EXT_queue_family_foreign","VK_KHR_image_format_list"}){
            auto match=[name](const char* ext){return !strcmp(name,ext);};
            if(std::any_of(extensions.begin(),extensions.end(),match))continue;
            if(!std::any_of(available.begin(),available.end(),[&](auto& e){return match(e.extensionName);})){
                direct=false;break;
            }
            extensions.push_back(name);
        }
        if(direct){
            adjusted.enabledExtensionCount=extensions.size();
            adjusted.ppEnabledExtensionNames=extensions.data();
            info=&adjusted;
        }
    }
    VkResult status=next(physical,info,alloc,out);
    if (status!=VK_SUCCESS) return status;
    auto d=std::make_shared<Device>();
    d->direct=direct;d->handle=*out; d->parent=parent; d->physical=physical; d->gdp=gdp;
    if (info->queueCreateInfoCount) d->family=info->pQueueCreateInfos[0].queueFamilyIndex;
#define GET(field,Name) d->field=reinterpret_cast<PFN_vk##Name>(gdp(*out,"vk" #Name))
    GET(destroy,DestroyDevice);
    GET(create_image,CreateImage); GET(destroy_image,DestroyImage);
    GET(create_buffer,CreateBuffer); GET(destroy_buffer,DestroyBuffer);
    GET(bind,BindBufferMemory); GET(map,MapMemory); GET(unmap,UnmapMemory);
    GET(release,FreeMemory); GET(copy,CmdCopyBufferToImage);
#undef GET
    if (parent.trace) {
        auto ext=[&](const char* name) {
            for (uint32_t i=0;i<info->enabledExtensionCount;++i)
                if (!std::strcmp(name,info->ppEnabledExtensionNames[i])) return 1;
            return 0;
        };
        std::fprintf(stderr,"portal-layer: device memfd=%d dmabuf=%d modifier=%d foreign=%d semfd=%d queue0=%u\n",
            ext("VK_KHR_external_memory_fd"),ext("VK_EXT_external_memory_dma_buf"),
            ext("VK_EXT_image_drm_format_modifier"),ext("VK_EXT_queue_family_foreign"),
            ext("VK_KHR_external_semaphore_fd"),
            d->family);
    }
    { std::lock_guard hold(lock); devices[key(*out)]=d; }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroyDevice(VkDevice dev,const VkAllocationCallbacks* alloc) {
    if (!dev) return;
    auto d=device(dev);
    if (!d) return;
    if (d->parent.enabled) portal_cleanup(dev);
    if (d->parent.trace) std::fprintf(stderr,"portal-layer: destroyed candidates=%llu hits=%llu\n",
        (unsigned long long)d->candidates.load(),(unsigned long long)d->hits.load());
    { std::lock_guard hold(lock); devices.erase(key(dev)); }
    d->destroy(dev,alloc);
}
VKAPI_ATTR VkResult VKAPI_CALL createBuffer(VkDevice dev,const VkBufferCreateInfo* info,
        const VkAllocationCallbacks* alloc,VkBuffer* out) {
    auto d=device(dev);
    auto status=d->create_buffer(dev,info,alloc,out);
    if (status==VK_SUCCESS && d->parent.enabled && info->size==stage_size &&
        info->usage==stage_usage && info->sharingMode==VK_SHARING_MODE_EXCLUSIVE) {
        std::lock_guard hold(d->mutex);
        d->staging[*out]={};
    }
    return status;
}
VKAPI_ATTR void VKAPI_CALL destroyBuffer(VkDevice dev,VkBuffer buf,const VkAllocationCallbacks* alloc) {
    auto d=device(dev);
    if (d->parent.enabled && buf) {
        std::lock_guard hold(d->mutex);
        d->staging.erase(buf);
    }
    d->destroy_buffer(dev,buf,alloc);
}
VKAPI_ATTR VkResult VKAPI_CALL bindMemory(VkDevice dev,VkBuffer buf,VkDeviceMemory mem,VkDeviceSize at) {
    auto d=device(dev);
    auto status=d->bind(dev,buf,mem,at);
    if (status==VK_SUCCESS && d->parent.enabled && !at) {
        std::lock_guard hold(d->mutex);
        auto it=d->staging.find(buf);
        if (it!=d->staging.end()) it->second={mem,nullptr};
    }
    return status;
}
VKAPI_ATTR VkResult VKAPI_CALL mapMemory(VkDevice dev,VkDeviceMemory mem,VkDeviceSize offset,
        VkDeviceSize size,VkMemoryMapFlags flags,void** out) {
    auto d=device(dev);
    auto status=d->map(dev,mem,offset,size,flags,out);
    if (status==VK_SUCCESS && d->parent.enabled && !offset && size>=stage_size) {
        std::lock_guard hold(d->mutex);
        for (auto& [_,binding]:d->staging)
            if (binding.memory==mem) binding.bytes=static_cast<const uint8_t*>(*out);
    }
    return status;
}
void removeMapping(Device& d,VkDeviceMemory mem,bool released) {
    if (!d.parent.enabled || !mem) return;
    std::lock_guard hold(d.mutex);
    for (auto& [_,binding]:d.staging) if (binding.memory==mem) {
        binding.bytes=nullptr;
        if (released) binding.memory=VK_NULL_HANDLE;
    }
}
VKAPI_ATTR void VKAPI_CALL unmapMemory(VkDevice dev,VkDeviceMemory mem) {
    auto d=device(dev);
    removeMapping(*d,mem,false);
    d->unmap(dev,mem);
}
VKAPI_ATTR void VKAPI_CALL freeMemory(VkDevice dev,VkDeviceMemory mem,const VkAllocationCallbacks* alloc) {
    auto d=device(dev);
    removeMapping(*d,mem,true);
    d->release(dev,mem,alloc);
}
VKAPI_ATTR VkResult VKAPI_CALL createImage(VkDevice dev,const VkImageCreateInfo* info,
        const VkAllocationCallbacks* alloc,VkImage* out) {
    auto d=device(dev);
    auto status=d->create_image(dev,info,alloc,out);
    if (status==VK_SUCCESS && d->parent.enabled && info->imageType==VK_IMAGE_TYPE_2D &&
        info->extent.width>=16 && info->extent.depth==1 && info->mipLevels==1 &&
        info->arrayLayers==1 && info->samples==VK_SAMPLE_COUNT_1_BIT &&
        (info->usage&VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        std::lock_guard hold(d->mutex);
        d->images[*out]={info->format,info->extent.width,info->extent.height};
    }
    return status;
}
VKAPI_ATTR void VKAPI_CALL destroyImage(VkDevice dev,VkImage img,const VkAllocationCallbacks* alloc) {
    auto d=device(dev);
    if (d->parent.enabled && img) {
        std::lock_guard hold(d->mutex);
        d->images.erase(img);
    }
    d->destroy_image(dev,img,alloc);
}
bool signature(const uint8_t* bytes,const Image& img,Message& msg) {
    uint32_t w[16];
    std::memcpy(w,bytes,sizeof w);
    if (std::memcmp(w,head,sizeof head)!=0 || std::memcmp(w+12,tail,sizeof tail)!=0) return false;
    for (int i=4;i<8;++i) if (w[i+4]!=~w[i]) return false;
    if (!w[4] || w[4]>0x7fffffffu || w[6]!=img.width || w[7]!=img.height) return false;
    if(!w[14] || !w[15] || !w[5])return false;
    msg={w[4],w[14],w[15],w[5],w[6],w[7]};
    return true;
}
bool markerShape(const VkBufferImageCopy& r,VkImageLayout layout) {
    const auto& s=r.imageSubresource;
    return (layout==VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL || layout==VK_IMAGE_LAYOUT_GENERAL)
        && r.imageExtent.width==16 && r.imageExtent.height==1 && r.imageExtent.depth==1
        && !r.imageOffset.x && !r.imageOffset.y && !r.imageOffset.z
        && !r.bufferRowLength && !r.bufferImageHeight
        && s.aspectMask==VK_IMAGE_ASPECT_COLOR_BIT && !s.mipLevel && !s.baseArrayLayer && s.layerCount==1
        && r.bufferOffset<=stage_size-64 && !(r.bufferOffset%256);
}
VKAPI_ATTR void VKAPI_CALL copyBufferToImage(VkCommandBuffer cmd,VkBuffer buf,VkImage img,
        VkImageLayout layout,uint32_t count,const VkBufferImageCopy* copies) {
    auto d=device(cmd);
    if (d->parent.enabled && count==1 && markerShape(copies[0],layout)) {
        Message m{};
        bool matched=false, mapped=false;
        VkFormat fmt=VK_FORMAT_UNDEFINED;
        {
            std::lock_guard hold(d->mutex);
            auto src=d->staging.find(buf);
            auto dest=d->images.find(img);
            if (dest!=d->images.end()) fmt=dest->second.format;
            mapped=src!=d->staging.end() && src->second.bytes;
            if (mapped && fmt==VK_FORMAT_B8G8R8A8_UNORM) {
                matched=signature(src->second.bytes+copies[0].bufferOffset,dest->second,m);
            }
        }
        auto attempt=++d->candidates;
        if (d->parent.trace && !matched && attempt<=8)
            std::fprintf(stderr,"portal-layer: candidate miss fmt=%d mapped=%u\n",int(fmt),unsigned(mapped));
        if (matched) {
            auto hits=++d->hits;
            if (d->parent.trace && (hits<=8 || hits%240==0))
                std::fprintf(stderr,"portal-layer: hit=%llu app=%u seq=%u size=%ux%u layout=%d\n",
                    (unsigned long long)hits,m.app,m.seq,m.width,m.height,int(layout));
            // Both locks released. A downstream call never re-enters these hooks.
            portal_copy(d->handle,d->physical,d->parent.gip,d->parent.handle,d->gdp,
                        cmd,img,layout,m.app,m.session,m.id,m.seq,m.width,m.height,d->family,d->direct);
            return;
        }
    }
    if (d->parent.enabled && d->parent.trace && count) {
        const auto& r=copies[0];
        const uint64_t area=uint64_t(r.imageExtent.width)*r.imageExtent.height;
        const bool small=area<=64 || r.imageExtent.width==16 || r.imageExtent.height==1;
        const auto n=++d->shapes;
        const auto small_n=small ? ++d->tiny : 0;
        if (n<=10 || (small && (small_n<=24 || small_n%1024==0))) {
            bool mapped=false;
            Image target{};
            {
                std::lock_guard hold(d->mutex);
                auto src=d->staging.find(buf);
                auto dest=d->images.find(img);
                mapped=src!=d->staging.end() && src->second.bytes;
                if (dest!=d->images.end()) target=dest->second;
            }
            std::fprintf(stderr,"portal-layer: transfer=%llu regions=%u rect=%d,%d,%ux%u pitch=%u/%u "
                                "aligned=%u layout=%d mapped=%u fmt=%d dest=%ux%u\n",
                (unsigned long long)n,count,r.imageOffset.x,r.imageOffset.y,r.imageExtent.width,
                r.imageExtent.height,r.bufferRowLength,r.bufferImageHeight,
                unsigned(!(r.bufferOffset%256)),int(layout),unsigned(mapped),int(target.format),
                target.width,target.height);
        }
    }
    d->copy(cmd,buf,img,layout,count,copies);
}
VKAPI_ATTR VkResult VKAPI_CALL beginCommand(VkCommandBuffer cmd,const VkCommandBufferBeginInfo* info){
    auto d=device(cmd);
    auto next=reinterpret_cast<PFN_vkBeginCommandBuffer>(d->gdp(d->handle,"vkBeginCommandBuffer"));
    VkResult status=next(cmd,info);
    if(status==VK_SUCCESS && d->parent.enabled)portal_submitted(d->handle,VK_NULL_HANDLE,cmd,false);
    return status;
}
VKAPI_ATTR VkResult VKAPI_CALL submit(VkQueue queue,uint32_t n,const VkSubmitInfo* submits,VkFence fence){
    auto d=device(queue);
    auto next=reinterpret_cast<PFN_vkQueueSubmit>(d->gdp(d->handle,"vkQueueSubmit"));
    VkResult status=next(queue,n,submits,fence);
    if(d->parent.enabled && status==VK_SUCCESS){
        for(uint32_t i=0;i<n;++i)
            for(uint32_t j=0;j<submits[i].commandBufferCount;++j)
                portal_submitted(d->handle,queue,submits[i].pCommandBuffers[j],true);
    }
    return status;
}
template<bool khr>
VKAPI_ATTR VkResult VKAPI_CALL submit2(VkQueue queue,uint32_t n,const VkSubmitInfo2* submits,VkFence fence){
    auto d=device(queue);
    auto next=reinterpret_cast<PFN_vkQueueSubmit2>(d->gdp(d->handle,khr?"vkQueueSubmit2KHR":"vkQueueSubmit2"));
    if(!next)return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult status=next(queue,n,submits,fence);
    if(d->parent.enabled && status==VK_SUCCESS){
        for(uint32_t i=0;i<n;++i)
            for(uint32_t j=0;j<submits[i].commandBufferInfoCount;++j)
                portal_submitted(d->handle,queue,submits[i].pCommandBufferInfos[j].commandBuffer,true);
    }
    return status;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL getInstanceProcAddr(VkInstance,const char*);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL getDeviceProcAddr(VkDevice,const char*);
#define RETURN_HOOK(s,f) if (!std::strcmp(name,"vk" #s)) return reinterpret_cast<PFN_vkVoidFunction>(f)
PFN_vkVoidFunction command(const char* name) {
    RETURN_HOOK(GetDeviceProcAddr,getDeviceProcAddr);
    RETURN_HOOK(DestroyDevice,destroyDevice);
    RETURN_HOOK(CreateImage,createImage); RETURN_HOOK(DestroyImage,destroyImage);
    RETURN_HOOK(CreateBuffer,createBuffer); RETURN_HOOK(DestroyBuffer,destroyBuffer);
    RETURN_HOOK(BindBufferMemory,bindMemory);
    RETURN_HOOK(MapMemory,mapMemory); RETURN_HOOK(UnmapMemory,unmapMemory);
    RETURN_HOOK(FreeMemory,freeMemory);
    RETURN_HOOK(CmdCopyBufferToImage,copyBufferToImage);
    RETURN_HOOK(BeginCommandBuffer,beginCommand);
    RETURN_HOOK(QueueSubmit,submit);
    RETURN_HOOK(QueueSubmit2,submit2<false>);
    RETURN_HOOK(QueueSubmit2KHR,submit2<true>);
    return nullptr;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL getInstanceProcAddr(VkInstance obj,const char* name) {
    RETURN_HOOK(GetInstanceProcAddr,getInstanceProcAddr);
    RETURN_HOOK(CreateInstance,createInstance);
    RETURN_HOOK(DestroyInstance,destroyInstance);
    RETURN_HOOK(CreateDevice,createDevice);
    auto data=instance(obj);
    if (!std::strncmp(name,"vkQueueSubmit2",14) && (!data.gip || !data.gip(obj,name)))return nullptr;
    if (auto fn=command(name)) return fn;
    return data.gip ? data.gip(obj,name) : nullptr;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL getDeviceProcAddr(VkDevice dev,const char* name) {
    auto d=device(dev);
    if (!std::strncmp(name,"vkQueueSubmit2",14) && (!d || !d->gdp(dev,name)))return nullptr;
    if (auto fn=command(name)) return fn;
    return d ? d->gdp(dev,name) : nullptr;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL getPhysicalProcAddr(VkInstance obj,const char* name) {
    auto data=instance(obj);
    if (data.gphys) return data.gphys(obj,name);
    return data.gip ? data.gip(obj,name) : nullptr;
}
#undef RETURN_HOOK
} // namespace

extern "C" __attribute__((visibility("default"))) VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* v) {
    if (!v || v->sType!=LAYER_NEGOTIATE_INTERFACE_STRUCT || v->loaderLayerInterfaceVersion<2)
        return VK_ERROR_INITIALIZATION_FAILED;
    v->loaderLayerInterfaceVersion=2;
    v->pfnGetInstanceProcAddr=&getInstanceProcAddr;
    v->pfnGetDeviceProcAddr=&getDeviceProcAddr;
    v->pfnGetPhysicalDeviceProcAddr=&getPhysicalProcAddr;
    return VK_SUCCESS;
}
