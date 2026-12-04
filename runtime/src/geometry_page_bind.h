#pragma once

#include <vulkan/vulkan.h>

namespace leonida {

// LOCAL (geometry pages): one run of 64 KiB pages of a sparse geometry window that is given memory. Made by
// rt::d3d12::GeometryViews (shims/d3d12_geometry_pages.h), bound by the submission that follows (vulkan_backend.h).
struct GeometryPageBind {
    VkBuffer buffer;
    VkDeviceSize offset;  // in the buffer
    VkDeviceMemory memory;
    VkDeviceSize memory_offset;
    VkDeviceSize bytes;
};

}  // namespace leonida
