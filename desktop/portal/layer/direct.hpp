// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <drm_fourcc.h>
#include <bit>
#include <cstdlib>
#include <cstdio>

// Import a Wayland client's single-plane BGRA DMA-BUF directly on the
// receiving Vulkan device. No staging VkBuffer, CPU map or format conversion.
// Keep the receiver's texture and Metal sampling pipeline unchanged.
static bool directCopy(VkDevice d,PFN_vkGetDeviceProcAddr gdp,VkCommandBuffer cmd,
                       VkImage dest,VkImageLayout layout,uint32_t family,
                       const Response& f,int& fd,int& channel){
    if((f.type!=DRM_FORMAT_XRGB8888 && f.type!=DRM_FORMAT_ARGB8888) ||
       f.hi<4*f.w || f.hi>262144 || f.modifier==DRM_FORMAT_MOD_INVALID || family==VK_QUEUE_FAMILY_IGNORED)return false;
#define FN(x) auto x=reinterpret_cast<PFN_vk##x>(gdp(d,"vk" #x)); if(!x)return false
    FN(CreateImage);FN(DestroyImage);FN(AllocateMemory);FN(FreeMemory);
    FN(GetImageMemoryRequirements);FN(BindImageMemory);FN(CmdPipelineBarrier);
    FN(GetMemoryFdPropertiesKHR);FN(CmdCopyImage);
#undef FN
    static const bool cache=[]{
        const char* v=std::getenv("TUX_REUSE_IMPORT");
        return v && v[0]=='1' && !v[1];
    }();
    auto cur=cache?takeImport(d,f,family,fd):Upload{};
    if(cur){
        close(fd);fd=-1;
        static std::atomic<unsigned> hits{0};
        auto n=++hits;
        if(n<=3 || (n%240==0 && std::getenv("TUXINTOSH_PORTAL_TRACE")))
            std::fprintf(stderr,"portal-transfer: reused DMA-BUF import count=%u\n",n);
    }else{
    const auto dma=VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    cur=std::make_shared<Import>(d);cur->destroyImage=DestroyImage;cur->freeMem=FreeMemory;
    VkSubresourceLayout plane{};plane.offset=f.lo;plane.rowPitch=f.hi;
    VkImageDrmFormatModifierExplicitCreateInfoEXT drm{};
    drm.sType=VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
    drm.drmFormatModifier=f.modifier;drm.drmFormatModifierPlaneCount=1;drm.pPlaneLayouts=&plane;
    VkExternalMemoryImageCreateInfo ext{};ext.sType=VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    ext.pNext=&drm;ext.handleTypes=dma;
    VkImageCreateInfo ci{};ci.sType=VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;ci.pNext=&ext;
    ci.imageType=VK_IMAGE_TYPE_2D;ci.format=VK_FORMAT_B8G8R8A8_UNORM;
    ci.extent={f.w,f.h,1};ci.mipLevels=1;ci.arrayLayers=1;ci.samples=VK_SAMPLE_COUNT_1_BIT;
    ci.tiling=VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;ci.usage=VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ci.sharingMode=VK_SHARING_MODE_EXCLUSIVE;ci.initialLayout=VK_IMAGE_LAYOUT_UNDEFINED;
    if(CreateImage(d,&ci,nullptr,&cur->image)!=VK_SUCCESS)return false;
    VkMemoryRequirements req{};GetImageMemoryRequirements(d,cur->image,&req);
    VkMemoryFdPropertiesKHR props{};props.sType=VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
    if(GetMemoryFdPropertiesKHR(d,dma,fd,&props)!=VK_SUCCESS)return false;
    uint32_t bits=props.memoryTypeBits&req.memoryTypeBits;
    auto length=lseek(fd,0,SEEK_END);
    if(length>=0)lseek(fd,0,SEEK_SET);
    if(!bits || length<0 || uint64_t(length)<req.size || (!f.modifier &&
       uint64_t(length)<uint64_t(f.lo)+uint64_t(f.h-1)*f.hi+4*f.w))return false;
    VkMemoryDedicatedAllocateInfo dedicated{};dedicated.sType=VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.image=cur->image;
    VkImportMemoryFdInfoKHR imp{};imp.sType=VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
    imp.pNext=&dedicated;imp.handleType=dma;imp.fd=fd;
    VkMemoryAllocateInfo alloc{};alloc.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.pNext=&imp;alloc.memoryTypeIndex=std::countr_zero(bits);alloc.allocationSize=req.size;
    if(cache && uint64_t(length)<=Collector::maxBytes && fcntl(fd,1027 /* F_DUPFD_QUERY */,fd)==1){
        cur->identity=fcntl(fd,F_DUPFD_CLOEXEC,3);
        cur->description=f;
        cur->family=family;
    }
    if(AllocateMemory(d,&alloc,nullptr,&cur->memory)!=VK_SUCCESS)return false;
    fd=-1;
    if(BindImageMemory(d,cur->image,cur->memory,0)!=VK_SUCCESS)return false;
    }
    VkImageMemoryBarrier bar{};bar.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    bar.image=cur->image;bar.srcQueueFamilyIndex=VK_QUEUE_FAMILY_FOREIGN_EXT;bar.dstQueueFamilyIndex=family;
    bar.oldLayout=VK_IMAGE_LAYOUT_GENERAL;bar.newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    bar.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
    bar.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    CmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&bar);
    VkImageCopy copy{};copy.srcSubresource=copy.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
    copy.extent={f.w,f.h,1};
    CmdCopyImage(cmd,cur->image,bar.newLayout,dest,layout,1,&copy);
    std::swap(bar.srcAccessMask,bar.dstAccessMask);std::swap(bar.oldLayout,bar.newLayout);
    std::swap(bar.srcQueueFamilyIndex,bar.dstQueueFamilyIndex);
    CmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,0,0,nullptr,0,nullptr,1,&bar);
    cur->lease=std::exchange(channel,-1);cur->done={{'D','O','N','2'},f.session,f.id,f.seq};
    retain(d,gdp,cmd,cur);
    return true;
}
