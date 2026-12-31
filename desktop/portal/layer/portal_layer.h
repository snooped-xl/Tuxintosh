// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <vulkan/vulkan.h>

// All dispatch entry points provided here are the layer's downstream functions.
// Record the destination write at VK_PIPELINE_STAGE_2_COPY_BIT in the given
// layout. Do not change the destination layout or retain the command buffer.
extern "C" void portal_copy(VkDevice dev, VkPhysicalDevice physical,
    PFN_vkGetInstanceProcAddr gip, VkInstance instance, PFN_vkGetDeviceProcAddr gdp,
    VkCommandBuffer cmd, VkImage dest, VkImageLayout layout,
    uint32_t app, uint32_t session, uint32_t id, uint32_t seq, uint32_t w, uint32_t h, uint32_t family, bool direct);
extern "C" void portal_cleanup(VkDevice dev);
extern "C" void portal_discard(VkDevice d,VkCommandBuffer cmd);
extern "C" VkResult portal_submit(VkDevice d,VkQueue queue,uint32_t n,const VkSubmitInfo* infos,
                                 VkFence caller,PFN_vkQueueSubmit next);
extern "C" VkResult portal_submit2(VkDevice d,VkQueue queue,uint32_t n,const VkSubmitInfo2* infos,
                                  VkFence caller,PFN_vkQueueSubmit2 next);
