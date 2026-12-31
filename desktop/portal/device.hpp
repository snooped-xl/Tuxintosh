// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdlib>
#include <cstring>
#include <optional>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <vulkan/vulkan.h>

namespace apf {
struct PortalDevice {
    dev_t render;
    VkPhysicalDeviceProperties properties;
};

inline const char *portalVendorName(uint32_t vendor) {
    switch (vendor) {
    case 0x1002: return "amd";
    case 0x10de: return "nvidia";
    case 0x8086: return "intel";
    default: return nullptr;
    }
}

// Both ends enumerate the same Vulkan devices. DRM node numbers depend on
// driver probe order and can change when an integrated GPU is enabled.
inline std::optional<PortalDevice> portalDevice(VkPhysicalDevice device) {
    VkPhysicalDeviceDrmPropertiesEXT drm{};
    drm.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
    VkPhysicalDeviceProperties2 info{};
    info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    info.pNext = &drm;
    vkGetPhysicalDeviceProperties2(device, &info);
    const char *name = portalVendorName(info.properties.vendorID);
    if (!drm.hasRender || !name)
        return std::nullopt;
    // Match the Reims host even when multiple ICDs are visible. Both
    // directions of an opaque-fd transfer must use the same adapter.
    const char *selected = std::getenv("TUX_GPU_VENDOR");
    if (selected && *selected && std::strcmp(selected, name))
        return std::nullopt;
    const dev_t render = makedev(drm.renderMajor, drm.renderMinor);
    if (const char *path = std::getenv("TUXINTOSH_RENDER_NODE"); path && *path) {
        struct stat st{};
        if (stat(path, &st) || !S_ISCHR(st.st_mode) || st.st_rdev != render)
            return std::nullopt;
    }
    return PortalDevice{render, info.properties};
}
} // namespace apf
