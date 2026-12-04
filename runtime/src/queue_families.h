#pragma once

// Picking Vulkan queue families for D3D12's direct, compute and copy queues. Header-only and free of the rest of
// the backend, so test harnesses can use it too.

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>

namespace leonida {

constexpr std::uint32_t queue_family_timestamp_bits(std::span<const std::uint32_t> bits, std::uint32_t family) {
    return family < bits.size() ? bits[family] : 0;
}

// A copy queue can lease from either family. Caller-owned devices may supply only the graphics queue.
constexpr bool copy_queue_timestamp_families_supported(std::span<const std::uint32_t> bits,
                                                       std::uint32_t graphics,
                                                       std::optional<std::uint32_t> dedicated_copy) {
    return queue_family_timestamp_bits(bits, graphics) != 0 &&
           (!dedicated_copy || queue_family_timestamp_bits(bits, *dedicated_copy) != 0);
}

// The device's distinct family indices. An object used on more than one family keeps its contents
// across fenced D3D12 queue handoffs without explicit Vulkan ownership transfers.
template<typename CreateInfo>
void share_across_queue_families(CreateInfo& create, std::span<const std::uint32_t> families) {
    if (families.size() < 2) return;
    create.sharingMode = VK_SHARING_MODE_CONCURRENT;
    create.queueFamilyIndexCount = static_cast<std::uint32_t>(families.size());
    create.pQueueFamilyIndices = families.data();
}

// Queue families for D3D12's three queue types. Direct needs graphics. Compute prefers a family with compute and no
// graphics (async compute), copy one with transfer and neither (a DMA engine); each falls back to a more capable
// family, ending at the graphics one. A dedicated copy family is only used when its image transfer granularity is
// 1x1x1, because D3D12 copies any box.
struct QueueFamilies {
    std::uint32_t direct = 0;
    std::uint32_t compute = 0;
    std::uint32_t copy = 0;
};

inline QueueFamilies pick_queue_families(std::span<const VkQueueFamilyProperties> families, std::uint32_t graphics) {
    QueueFamilies out{graphics, graphics, graphics};
    constexpr VkQueueFlags g = VK_QUEUE_GRAPHICS_BIT, c = VK_QUEUE_COMPUTE_BIT, t = VK_QUEUE_TRANSFER_BIT;
    const auto fine_grained = [](const VkQueueFamilyProperties& f) {
        return f.minImageTransferGranularity.width == 1 && f.minImageTransferGranularity.height == 1 &&
               f.minImageTransferGranularity.depth == 1;
    };
    bool have_compute = false, have_copy = false;
    for (std::uint32_t i = 0; i < families.size(); ++i) {
        const auto& f = families[i];
        if (!f.queueCount) continue;
        if (!have_compute && (f.queueFlags & c) && !(f.queueFlags & g)) {
            out.compute = i;
            have_compute = true;
        }
        if (!have_copy && (f.queueFlags & t) && !(f.queueFlags & (g | c)) && fine_grained(f)) {
            out.copy = i;
            have_copy = true;
        }
    }
    // No DMA family: copies go to the async-compute family, which can transfer too (compute implies transfer).
    if (!have_copy && have_compute && fine_grained(families[out.compute])) out.copy = out.compute;
    return out;
}

inline bool supports_sparse_tile_aliasing(const VkPhysicalDeviceFeatures& features,
                                          const VkPhysicalDeviceSparseProperties& properties) {
    return features.sparseBinding && features.sparseResidencyAliased && properties.residencyNonResidentStrict;
}

inline QueueFamilies sparse_capable_queue_families(std::span<const VkQueueFamilyProperties> families,
                                                   QueueFamilies chosen, const VkPhysicalDeviceFeatures& features,
                                                   const VkPhysicalDeviceSparseProperties& properties) {
    if (!supports_sparse_tile_aliasing(features, properties) ||
        !(features.sparseResidencyBuffer || features.sparseResidencyImage2D) || chosen.direct >= families.size() ||
        !(families[chosen.direct].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT))
        return chosen;
    if (chosen.compute >= families.size() ||
        !(families[chosen.compute].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT))
        chosen.compute = chosen.direct;
    if (chosen.copy >= families.size() ||
        !(families[chosen.copy].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT))
        chosen.copy = chosen.direct;
    return chosen;
}

// LOCAL (geometry pages): a VkQueue for sparse binds that no D3D12 queue submits on, of a family without graphics: a
// bind on a queue waits behind a submission held back on that queue, and binds on the graphics family were seen to.
// A transfer-only family is preferred. `compute_count` and `copy_count` are the queues about to be asked of the compute
// family and of a copy family of its own; where such a family has no queue left, one is taken back from them (never
// their last). The device must be asked for `index` + 1 queues of `family`. family UINT32_MAX: there is none to have.
struct SparseBindQueue {
    std::uint32_t family = UINT32_MAX;
    std::uint32_t index = 0;
};

inline SparseBindQueue pick_sparse_bind_queue(std::span<const VkQueueFamilyProperties> families,
                                              const QueueFamilies& picked, std::uint32_t& compute_count,
                                              std::uint32_t& copy_count) {
    constexpr VkQueueFlags g = VK_QUEUE_GRAPHICS_BIT, c = VK_QUEUE_COMPUTE_BIT, s = VK_QUEUE_SPARSE_BINDING_BIT;
    for (const VkQueueFlags excluded : {VkQueueFlags(g | c), g})
        for (std::uint32_t i = 0; i < families.size(); ++i) {
            const auto& f = families[i];
            if (i == picked.direct || !(f.queueFlags & s) || (f.queueFlags & excluded) || !f.queueCount) continue;
            const bool computes = i == picked.compute, copies = i == picked.copy && picked.copy != picked.compute;
            const std::uint32_t used = (computes ? compute_count : 0) + (copies ? copy_count : 0);
            if (used < f.queueCount) return {i, used};
            std::uint32_t* const from = copies ? &copy_count : computes ? &compute_count : nullptr;
            if (from && *from > 1) {
                --*from;
                return {i, used - 1};
            }
        }
    return {};
}

// Which VkQueue a new D3D12 queue runs on. `pools` are its candidate VkQueues in order of preference (a COMPUTE or
// COPY queue's own family first, then the graphics family); each entry counts the live D3D12 queues on that VkQueue.
// An unused VkQueue comes first, in pool order, so a GPU with enough queues keeps one VkQueue per live D3D12 queue
// (D3D-97). With none unused, the VkQueue with the fewest D3D12 queues is shared, the earliest on a tie: the D3D12
// queues on it then run one after the other, in the order their batches reach it (docs/d3d12_vulkan.md 4.4).
// `pool` is SIZE_MAX when every pool is empty.
struct QueueSlot {
    std::size_t pool = SIZE_MAX;
    std::size_t index = 0;
};

inline QueueSlot pick_queue_slot(std::initializer_list<std::span<const std::uint32_t>> pools) {
    QueueSlot chosen;  // the first VkQueue with the fewest users: an unused one whenever there is one
    std::uint32_t fewest = UINT32_MAX;
    std::size_t p = 0;
    for (const auto users : pools) {
        for (std::size_t i = 0; i < users.size(); ++i)
            if (chosen.pool == SIZE_MAX || users[i] < fewest) {
                fewest = users[i];
                chosen = {p, i};
            }
        ++p;
    }
    return chosen;
}

}  // namespace leonida
