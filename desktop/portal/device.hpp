// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdlib>
#include <optional>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <vulkan/vulkan.h>

namespace apf {
struct PortalDevice {
    dev_t render;
    VkPhysicalDeviceProperties properties;
};

// Both ends enumerate the same Vulkan devices. DRM node numbers depend on
// driver probe order and can change when an integrated GPU is enabled.
inline std::optional<PortalDevice> portalDevice(VkPhysicalDevice device) {
    VkPhysicalDeviceDrmPropertiesEXT drm{};
    drm.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
    VkPhysicalDeviceProperties2 info{};
    info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    info.pNext = &drm;
    vkGetPhysicalDeviceProperties2(device, &info);
    if (info.properties.vendorID != 0x10de || !drm.hasRender)
        return std::nullopt;
    const dev_t render = makedev(drm.renderMajor, drm.renderMinor);
    if (const char *path = std::getenv("APFELKERN_RENDER_NODE"); path && *path) {
        struct stat st{};
        if (stat(path, &st) || !S_ISCHR(st.st_mode) || st.st_rdev != render)
            return std::nullopt;
    }
    return PortalDevice{render, info.properties};
}
} // namespace apf
