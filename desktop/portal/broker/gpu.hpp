// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <vulkan/vulkan.h>
#include <drm_fourcc.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <vector>
#include <string>
#include <memory>
#include <cerrno>
#include <stdexcept>
#include <algorithm>
#include <cstdint>
#include <utility>
using std::runtime_error;
using std::string;
static void check(bool ok,const char *msg) { if(!ok) throw runtime_error(msg); }
static void sys(bool ok,const char *msg) { if(!ok) throw runtime_error(string(msg)+": "+strerror(errno)); }
#define VK(call) do { VkResult res_=(call); if(res_!=VK_SUCCESS) throw runtime_error(string(#call)+": "+std::to_string(res_)); } while(0)
struct FD {
    int fd;
    explicit FD(int f=-1):fd(f){}
    FD(const FD&)=delete;
    FD(FD&&rhs) noexcept:fd(std::exchange(rhs.fd,-1)){}
    FD&operator=(FD&&rhs) noexcept{if(fd>=0) close(fd); fd=std::exchange(rhs.fd,-1);return *this;}
    int release(){return std::exchange(fd,-1);}
    ~FD(){if(fd>=0)close(fd);}
};
#include "../wire.hpp"
#include "../device.hpp"
constexpr auto DMA=VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, OPAQUE=VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
constexpr auto DRM=VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
constexpr auto BGRA=VK_FORMAT_B8G8R8A8_UNORM, RGBA=VK_FORMAT_R8G8B8A8_UNORM;
constexpr auto BOTH=VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT;
constexpr auto TRANSFER=VK_PIPELINE_STAGE_TRANSFER_BIT;
constexpr uint32_t FOREIGN=VK_QUEUE_FAMILY_FOREIGN_EXT, EXTERNAL=VK_QUEUE_FAMILY_EXTERNAL, IGNORED=VK_QUEUE_FAMILY_IGNORED;
constexpr VkImageSubresourceRange FULL={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
constexpr VkImageSubresourceLayers BASE={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
struct Alloc {
    VkDevice dev;
    VkBuffer buf{};
    VkImage img{};
    VkDeviceMemory mem{};
    VkMemoryRequirements req{};
    uint32_t type{};
    explicit Alloc(VkDevice d):dev(d){}
    Alloc(const Alloc&)=delete;
    ~Alloc(){if(buf)vkDestroyBuffer(dev,buf,nullptr);if(img)vkDestroyImage(dev,img,nullptr);if(mem)vkFreeMemory(dev,mem,nullptr);}
};
using Resource=std::shared_ptr<Alloc>;
struct GPU {
    VkInstance instance{};VkPhysicalDevice physical{};VkDevice dev{};VkQueue queue{};
    uint32_t family=IGNORED; VkCommandPool pool{};VkCommandBuffer cmd{};VkFence fence{};
    VkPhysicalDeviceMemoryProperties memTypes{};
    PFN_vkGetMemoryFdKHR getfd{};
    PFN_vkGetMemoryFdPropertiesKHR fdprops{};
    PFN_vkGetImageDrmFormatModifierPropertiesEXT imgmod{};
    GPU(){
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};app.pApplicationName="Tuxintosh DMA bridge";app.apiVersion=VK_API_VERSION_1_1;
        VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};ic.pApplicationInfo=&app;
        VK(vkCreateInstance(&ic,nullptr,&instance));
        uint32_t count=0;VK(vkEnumeratePhysicalDevices(instance,&count,nullptr));
        std::vector<VkPhysicalDevice> devices(count); VK(vkEnumeratePhysicalDevices(instance,&count,devices.data()));
        for(auto d:devices){
            auto gpu=apf::portalDevice(d);
            if(!gpu)continue;
            physical=d;
            fprintf(stderr,"device=%s render=%u:%u\n",gpu->properties.deviceName,major(gpu->render),minor(gpu->render));
            break;
        }
        check(physical,"no matching AMD, Intel or NVIDIA Vulkan render node");vkGetPhysicalDeviceMemoryProperties(physical,&memTypes);
        vkGetPhysicalDeviceQueueFamilyProperties(physical,&count,nullptr);
        std::vector<VkQueueFamilyProperties> families(count);vkGetPhysicalDeviceQueueFamilyProperties(physical,&count,families.data());
        for(uint32_t i=0;i<count;i++)if(families[i].queueFlags&VK_QUEUE_GRAPHICS_BIT){family=i;break;}
        check(family!=IGNORED,"no graphics queue");
        // The broker targets Vulkan 1.1. DRM modifier images depend on the
        // format-list extension there, even when the driver supports 1.2+.
        const char *extensions[]={"VK_KHR_external_memory_fd","VK_EXT_external_memory_dma_buf",
            "VK_KHR_image_format_list","VK_EXT_image_drm_format_modifier","VK_EXT_queue_family_foreign"};
        float priority=1;VkDeviceQueueCreateInfo qc{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qc.queueFamilyIndex=family;qc.queueCount=1;qc.pQueuePriorities=&priority;
        VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dc.queueCreateInfoCount=1;dc.pQueueCreateInfos=&qc;dc.enabledExtensionCount=sizeof(extensions)/sizeof(*extensions);dc.ppEnabledExtensionNames=extensions;
        VK(vkCreateDevice(physical,&dc,nullptr,&dev));vkGetDeviceQueue(dev,family,0,&queue);
        getfd=(PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(dev,"vkGetMemoryFdKHR");
        fdprops=(PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(dev,"vkGetMemoryFdPropertiesKHR");
        imgmod=(PFN_vkGetImageDrmFormatModifierPropertiesEXT)vkGetDeviceProcAddr(dev,"vkGetImageDrmFormatModifierPropertiesEXT");
        check(getfd && fdprops && imgmod,"missing Vulkan external memory functions");
        VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};pc.queueFamilyIndex=family;
        VK(vkCreateCommandPool(dev,&pc,nullptr,&pool));
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};ai.commandPool=pool;ai.commandBufferCount=1;
        VK(vkAllocateCommandBuffers(dev,&ai,&cmd));VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};VK(vkCreateFence(dev,&fc,nullptr,&fence));
    }
    ~GPU(){if(dev){vkDestroyFence(dev,fence,nullptr);vkDestroyCommandPool(dev,pool,nullptr);vkDestroyDevice(dev,nullptr);}if(instance)vkDestroyInstance(instance,nullptr);}
    std::vector<VkDrmFormatModifierPropertiesEXT> modifiers(VkFormat format){
        VkDrmFormatModifierPropertiesListEXT l{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
        VkFormatProperties2 p{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,&l};
        vkGetPhysicalDeviceFormatProperties2(physical,format,&p);
        std::vector<VkDrmFormatModifierPropertiesEXT> result(l.drmFormatModifierCount);
        l.pDrmFormatModifierProperties=result.data();vkGetPhysicalDeviceFormatProperties2(physical,format,&p);
        return result;
    }
    uint32_t features(VkFormat format,uint64_t mod,VkImageUsageFlags usage,VkImageTiling tiling=DRM){
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT m{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT};m.drmFormatModifier=mod;
        VkPhysicalDeviceExternalImageFormatInfo e{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,tiling==DRM?&m:nullptr}; e.handleType=DMA;
        VkPhysicalDeviceImageFormatInfo2 in{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,&e};
        in.type=VK_IMAGE_TYPE_2D;in.format=format;in.tiling=tiling;in.usage=usage;
        VkExternalImageFormatProperties out{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
        VkImageFormatProperties2 p{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,&out};
        if(vkGetPhysicalDeviceImageFormatProperties2(physical,&in,&p)!=VK_SUCCESS)return 0;
        return out.externalMemoryProperties.externalMemoryFeatures;
    }
    void formats(){
        for(auto fmt:{BGRA,RGBA})for(auto m:modifiers(fmt)){
            auto f=features(fmt,m.drmFormatModifier,VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
            fprintf(stderr,"fmt=%d modifier=0x%016lx planes=%u import=%d export=%d transfer=%d blit=%d\n",fmt,m.drmFormatModifier,m.drmFormatModifierPlaneCount,!!(f&4),!!(f&2),!!(m.drmFormatModifierTilingFeatures&VK_FORMAT_FEATURE_TRANSFER_SRC_BIT),!!(m.drmFormatModifierTilingFeatures&VK_FORMAT_FEATURE_BLIT_SRC_BIT));
        }
    }
    void allocate(Resource &r,uint32_t bits,VkMemoryPropertyFlags props,VkExternalMemoryHandleTypeFlags ext=0,FD *fd=nullptr){
        uint32_t t=0;
        for(;t<memTypes.memoryTypeCount;t++)if((bits&r->req.memoryTypeBits&(1u<<t)) && (memTypes.memoryTypes[t].propertyFlags&props)==props)break;
        check(t<memTypes.memoryTypeCount,"no compatible memory type");r->type=t;
        VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};dedicated.buffer=r->buf;dedicated.image=r->img;
        VkExportMemoryAllocateInfo out{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,&dedicated};out.handleTypes=ext;
        VkImportMemoryFdInfoKHR in{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,&dedicated};
        in.handleType=static_cast<VkExternalMemoryHandleTypeFlagBits>(ext);in.fd=fd?fd->fd:-1;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};ai.allocationSize=r->req.size;ai.memoryTypeIndex=t;
        if(ext)ai.pNext=fd?static_cast<void*>(&in):static_cast<void*>(&out);
        VK(vkAllocateMemory(dev,&ai,nullptr,&r->mem));if(fd)fd->release();
        if(r->img)VK(vkBindImageMemory(dev,r->img,r->mem,0));
        else VK(vkBindBufferMemory(dev,r->buf,r->mem,0));
    }
    Resource buffer(uint64_t size,bool host=false,FD *fd=nullptr,uint32_t type=0,uint64_t importedSize=0){
        auto r=std::make_shared<Alloc>(dev);
        VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};ext.handleTypes=OPAQUE;
        VkBufferCreateInfo b{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};b.size=size;b.usage=BOTH;if(!host)b.pNext=&ext;
        VK(vkCreateBuffer(dev,&b,nullptr,&r->buf));vkGetBufferMemoryRequirements(dev,r->buf,&r->req);
        if(fd)check(type<32 && importedSize==r->req.size,"incompatible opaque buffer");
        allocate(r,fd?(1u<<type):~0u,host?(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT):VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,host?0:OPAQUE,fd);return r;
    }
    FD exportfd(const Resource &r,VkExternalMemoryHandleTypeFlagBits kind){
        VkMemoryGetFdInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};info.memory=r->mem;info.handleType=kind;
        int fd=-1;VK(getfd(dev,&info,&fd));return FD(fd);
    }
    Resource image(uint32_t w,uint32_t h,VkFormat fmt,VkImageUsageFlags usage,VkImageTiling tiling,const void *chain){
        auto r=std::make_shared<Alloc>(dev);
        VkImageCreateInfo i{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,chain};i.imageType=VK_IMAGE_TYPE_2D;i.format=fmt;i.extent={w,h,1};i.mipLevels=i.arrayLayers=1;
        i.samples=VK_SAMPLE_COUNT_1_BIT;i.tiling=tiling;i.usage=usage;
        VK(vkCreateImage(dev,&i,nullptr,&r->img));vkGetImageMemoryRequirements(dev,r->img,&r->req);return r;
    }
    void begin(){
        VK(vkResetCommandPool(dev,pool,0));VK(vkResetFences(dev,1,&fence));VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};b.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;VK(vkBeginCommandBuffer(cmd,&b));
    }
    void finish(){
        VK(vkEndCommandBuffer(cmd));VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO};s.commandBufferCount=1;s.pCommandBuffers=&cmd;
        VK(vkQueueSubmit(queue,1,&s,fence));VK(vkWaitForFences(dev,1,&fence,VK_TRUE,UINT64_MAX));
    }
    void imagebar(VkImage i,VkImageLayout before,VkImageLayout after,VkAccessFlags src,VkAccessFlags dst,uint32_t from=IGNORED,uint32_t to=IGNORED){
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};b.image=i;b.oldLayout=before;b.newLayout=after;b.srcQueueFamilyIndex=from;b.dstQueueFamilyIndex=to;
        b.srcAccessMask=src;b.dstAccessMask=dst;b.subresourceRange=FULL;
        vkCmdPipelineBarrier(cmd,src?TRANSFER:VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,dst?TRANSFER:VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,0,0,nullptr,0,nullptr,1,&b);
    }
    void bufbar(VkBuffer buf,VkAccessFlags src,VkAccessFlags dst,uint32_t from=IGNORED,uint32_t to=IGNORED){
        VkBufferMemoryBarrier b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};b.buffer=buf;b.size=VK_WHOLE_SIZE;b.srcQueueFamilyIndex=from;b.dstQueueFamilyIndex=to;
        b.srcAccessMask=src;b.dstAccessMask=dst;
        vkCmdPipelineBarrier(cmd,src?TRANSFER:VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,dst?TRANSFER:VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,0,0,nullptr,1,&b,0,nullptr);
    }
};
