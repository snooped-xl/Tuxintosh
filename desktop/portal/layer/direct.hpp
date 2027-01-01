// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <drm_fourcc.h>
#include <bit>
#include <cstdlib>
#include <cstdio>

// Import a Wayland client's single-plane BGRA or RGBA DMA-BUF directly on the
// receiving Vulkan device. Non-flipped BGRA uses vkCmdCopyImage; RGBA (e.g.
// Mesa radeonsi/ANV Chromium/Electron ABGR8888/XBGR8888) or Y-flipped frames
// use a single hardware vkCmdBlitImage (nearest) with zero staging buffer,
// zero broker fence stall, and full DMA-BUF import cache reuse.
static bool supportsDirectBlitSrc(VkPhysicalDevice physical, VkInstance instance,
                                  PFN_vkGetInstanceProcAddr gip, VkFormat fmt, uint64_t mod) {
    if (!physical || !instance || !gip) return false;
    struct Key { VkPhysicalDevice p; VkFormat fmt; uint64_t mod;
        bool operator<(const Key& o) const {
            return std::tie(p, fmt, mod) < std::tie(o.p, o.fmt, o.mod);
        }
    };
    static std::mutex lock;
    static std::map<Key, bool> cache;
    {
        std::lock_guard guard(lock);
        auto it = cache.find({physical, fmt, mod});
        if (it != cache.end()) return it->second;
    }
    auto getProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(
        gip(instance, "vkGetPhysicalDeviceFormatProperties2"));
    if (!getProps2)
        getProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(
            gip(instance, "vkGetPhysicalDeviceFormatProperties2KHR"));
    bool ok = false;
    if (getProps2) {
        VkDrmFormatModifierPropertiesListEXT list{};
        list.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
        VkFormatProperties2 props{};
        props.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
        props.pNext = &list;
        getProps2(physical, fmt, &props);
        if (list.drmFormatModifierCount > 0) {
            std::vector<VkDrmFormatModifierPropertiesEXT> mods(list.drmFormatModifierCount);
            list.pDrmFormatModifierProperties = mods.data();
            getProps2(physical, fmt, &props);
            for (const auto& m : mods) {
                if (m.drmFormatModifier == mod && m.drmFormatModifierPlaneCount == 1) {
                    ok = (m.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) != 0;
                    break;
                }
            }
        }
    }
    std::lock_guard guard(lock);
    cache[{physical, fmt, mod}] = ok;
    return ok;
}

static bool directCopy(VkDevice d,VkPhysicalDevice physical,PFN_vkGetInstanceProcAddr gip,
                       VkInstance instance,PFN_vkGetDeviceProcAddr gdp,VkCommandBuffer cmd,
                       VkImage dest,VkImageLayout layout,uint32_t family,uint32_t app,
                       const Response& f,int& fd,int& channel){
    const bool bgra=(f.type==DRM_FORMAT_XRGB8888 || f.type==DRM_FORMAT_ARGB8888);
    const bool rgba=(f.type==DRM_FORMAT_XBGR8888 || f.type==DRM_FORMAT_ABGR8888);
    auto decline=[&](const char* reason){
        static std::atomic<unsigned> logged{0};
        if(logged.fetch_add(1,std::memory_order_relaxed)<4)
            std::fprintf(stderr,"portal-transfer: directCopy declined (%s) app=%u seq=%u fourcc=0x%x mod=0x%lx flags=%u %ux%u\n",
                         reason,app,f.seq,f.type,static_cast<unsigned long>(f.modifier),f.flags,f.w,f.h);
        return false;
    };
    if((!bgra && !rgba) ||
       f.hi<4*f.w || f.hi>262144 || f.modifier==DRM_FORMAT_MOD_INVALID || family==VK_QUEUE_FAMILY_IGNORED)
        return decline("format-or-stride");
    const bool flip=(f.flags & 2u)!=0;
    const VkFormat srcFmt=rgba ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM;
    if((rgba || flip) && !supportsDirectBlitSrc(physical,instance,gip,srcFmt,f.modifier))
        return decline("blit-src-unsupported");
#define FN(x) auto x=reinterpret_cast<PFN_vk##x>(gdp(d,"vk" #x)); if(!x)return false
    FN(CreateImage);FN(DestroyImage);FN(AllocateMemory);FN(FreeMemory);
    FN(GetImageMemoryRequirements);FN(BindImageMemory);FN(CmdPipelineBarrier);
    FN(GetMemoryFdPropertiesKHR);FN(CmdCopyImage);FN(CmdBlitImage);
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
    ci.imageType=VK_IMAGE_TYPE_2D;ci.format=srcFmt;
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
    if(rgba || flip){
        VkImageBlit blit{};
        blit.srcSubresource=blit.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        blit.srcOffsets[1]=blit.dstOffsets[1]={int32_t(f.w),int32_t(f.h),1};
        if(flip)std::swap(blit.srcOffsets[0].y,blit.srcOffsets[1].y);
        CmdBlitImage(cmd,cur->image,bar.newLayout,dest,layout,1,&blit,VK_FILTER_NEAREST);
    }else{
        VkImageCopy copy{};copy.srcSubresource=copy.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        copy.extent={f.w,f.h,1};
        CmdCopyImage(cmd,cur->image,bar.newLayout,dest,layout,1,&copy);
    }
    std::swap(bar.srcAccessMask,bar.dstAccessMask);std::swap(bar.oldLayout,bar.newLayout);
    std::swap(bar.srcQueueFamilyIndex,bar.dstQueueFamilyIndex);
    CmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,0,0,nullptr,0,nullptr,1,&bar);
    cur->app=app;cur->lease=std::exchange(channel,-1);cur->done={{'D','O','N','2'},f.session,f.id,f.seq};
    retain(d,gdp,cmd,cur);
    return true;
}
