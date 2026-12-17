// Two LOCAL speed experiments on the title image upload path (shims/d3d12_title_image_upload.h), each off by default:
//
//   LEONIDA_UPLOAD_MERGE_WAITS     ON by default since bench54 (1.4 to 1.7 times the baseline, no change in the picture);
//                                  LEONIDA_UPLOAD_MERGE_WAITS=0 turns it off. The empty "wait" submission every upload sends to each other queue is not sent; the wait
//                                  (a timeline value of the upload semaphore, which covers every earlier value) is added to
//                                  that queue's next real submission instead. Same ordering, far fewer submissions.
//   LEONIDA_UPLOAD_NARROW_BARRIER=1  the barriers around an upload's copy name the stages that touch images (shaders,
//                                  attachments, transfer) instead of all commands.
//
// This header holds the parts that need no GPU: the settings, the table of waits not yet sent, and the patch that adds one
// to a VkSubmitInfo.
#pragma once

#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace leonida::upload_wait {

inline bool env_on(const char* name) {
    const char* v = std::getenv(name);
    return v && *v == '1';
}
inline bool merge_enabled() {
    static const bool on = [] {
        const char* v = std::getenv("LEONIDA_UPLOAD_MERGE_WAITS");
        return !(v && *v == '0');
    }();
    return on;
}
inline bool narrow_enabled() {
    static const bool on = env_on("LEONIDA_UPLOAD_NARROW_BARRIER");
    return on;
}

// The stages that read or write images in this runtime: every shader stage, the attachment stages and transfer. Not
// indirect-draw, vertex-input, host or acceleration-structure stages, which touch buffers only.
constexpr VkPipelineStageFlags kImageStages =
    VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT |
    VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT |
    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;

// The stage mask of an upload's outer barriers: all commands, or the image stages when the setting is on.
inline VkPipelineStageFlags outer_stages(bool narrow) {
    return narrow ? kImageStages : VkPipelineStageFlags(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
}

// Counted for the profile report.
inline std::atomic<std::uint64_t>& deferred_count() { static std::atomic<std::uint64_t> n; return n; }
inline std::atomic<std::uint64_t>& merged_count() { static std::atomic<std::uint64_t> n; return n; }
inline std::atomic<std::uint64_t>& separate_count() { static std::atomic<std::uint64_t> n; return n; }

struct Pending {
    VkSemaphore semaphore = VK_NULL_HANDLE;
    std::uint64_t value = 0;
};

// The waits not yet sent, one per queue (the highest value; a timeline wait on it covers the lower ones).
class Table {
public:
    // False when the queue already holds a wait on a different semaphore: the caller sends this one itself.
    bool defer(VkQueue queue, VkSemaphore semaphore, std::uint64_t value) {
        std::lock_guard lock(mutex_);
        Pending& p = pending_[queue];
        if (p.semaphore && p.semaphore != semaphore) return false;
        p.semaphore = semaphore;
        p.value = (std::max)(p.value, value);
        deferred_count().fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool take(VkQueue queue, Pending& out) {
        std::lock_guard lock(mutex_);
        if (pending_.empty()) return false;
        const auto it = pending_.find(queue);
        if (it == pending_.end()) return false;
        out = it->second;
        pending_.erase(it);
        return true;
    }
    // Cheap check before the lock: whether anything is waiting at all.
    bool any() const {
        std::lock_guard lock(mutex_);
        return !pending_.empty();
    }
    // Drops every wait (the semaphore is being destroyed).
    void clear() {
        std::lock_guard lock(mutex_);
        pending_.clear();
    }
    // Puts a taken wait back (the submission it was to ride on could not take it).
    void put_back(VkQueue queue, const Pending& p) {
        std::lock_guard lock(mutex_);
        Pending& q = pending_[queue];
        if (!q.semaphore || q.semaphore == p.semaphore) {
            q.semaphore = p.semaphore;
            q.value = (std::max)(q.value, p.value);
        }
    }

private:
    mutable std::mutex mutex_;
    std::unordered_map<VkQueue, Pending> pending_;
};

// A VkSubmitInfo with one more wait. Its arrays live here; keep the object until the submit returns.
struct Patched {
    VkSubmitInfo info{};
    VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    std::vector<VkSemaphore> semaphores;
    std::vector<VkPipelineStageFlags> stages;
    std::vector<std::uint64_t> values;
};

// Adds the wait to `in`. False (nothing built) when the pNext chain is not empty or a timeline info at its head: the chain's
// other structures are not ours to rewrite, and the caller then sends the wait as its own submission.
inline bool patch_submit(const VkSubmitInfo& in, const Pending& wait, Patched& out) {
    const VkTimelineSemaphoreSubmitInfo* old = nullptr;
    if (in.pNext) {
        const auto* head = static_cast<const VkBaseInStructure*>(in.pNext);
        if (head->sType != VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) return false;
        old = static_cast<const VkTimelineSemaphoreSubmitInfo*>(in.pNext);
    }
    out.info = in;
    out.semaphores.assign(in.pWaitSemaphores, in.pWaitSemaphores + in.waitSemaphoreCount);
    out.stages.assign(in.pWaitDstStageMask, in.pWaitDstStageMask + (in.waitSemaphoreCount ? in.waitSemaphoreCount : 0));
    out.stages.resize(in.waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    out.values.assign(in.waitSemaphoreCount, 0);
    if (old)
        for (std::uint32_t i = 0; i < in.waitSemaphoreCount && i < old->waitSemaphoreValueCount; ++i)
            out.values[i] = old->pWaitSemaphoreValues[i];
    out.semaphores.push_back(wait.semaphore);
    out.stages.push_back(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    out.values.push_back(wait.value);
    out.timeline = old ? *old : VkTimelineSemaphoreSubmitInfo{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    out.timeline.waitSemaphoreValueCount = std::uint32_t(out.values.size());
    out.timeline.pWaitSemaphoreValues = out.values.data();
    out.info.pNext = &out.timeline;
    out.info.waitSemaphoreCount = std::uint32_t(out.semaphores.size());
    out.info.pWaitSemaphores = out.semaphores.data();
    out.info.pWaitDstStageMask = out.stages.data();
    return true;
}

}  // namespace leonida::upload_wait
