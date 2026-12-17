#pragma once

#include "xg_xs_layout.h"
#include "../src/vulkan_backend.h"

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>

namespace rt::d3d12 {

// A ring of upload buffers and command buffers per device, used under the title-texture registry lock.
// A whole image (including arrays and compressed mip tails) is detiled into the mapped buffer of the next slot.
// The transfer never re-enters the D3D12 queue's pre-submit callbacks.
//
// A write no longer waits for its own transfer: the caller (a title thread creating a slot-70 view) waited for the
// GPU at every texture fill, behind all earlier work on the queue, with tracker_mutex_ and submit_mutex_ held, so
// every other submission waited too (speed-26: a title thread 68-88 % inside slot 70). A slot's buffer is reused,
// resized or freed only after its last transfer completed (the slot's timeline value). The image needs no CPU wait:
// later submissions on the queue are ordered after the transfer, other queues wait for it on the GPU, and a retired
// image is destroyed through the deferred queue, after later submissions retire.
class TitleImageUpload {
public:
    VkDeviceSize capacity() const {
        VkDeviceSize total = 0;
        for (const auto& slot : slots_) total += slot.capacity;
        return total;
    }

    template<class Device>
    void release(Device& d) {
        auto& vk = d.context->vk;
        if (batcher_) {  // LEONIDA_UPLOAD_BATCH: the open window goes out, then the hook goes away
            d.context->upload_flush(leonida::upload_batch::Hook::all);
            std::lock_guard lock(d.context->submit_mutex());
            d.context->set_upload_hook_locked({});
        }
        wait_all(d);
        batcher_.reset();
        d.context->upload_waits_.clear();  // a deferred wait names ready_, destroyed below
        for (auto& slot : slots_) release_buffer(d, slot);
        if (pool_) vk.vkDestroyCommandPool(d.info.device, pool_, nullptr);
        if (ready_) vk.vkDestroySemaphore(d.info.device, ready_, nullptr);
        pool_ = VK_NULL_HANDLE;
        for (auto& slot : slots_) slot.command = VK_NULL_HANDLE;
        ready_ = VK_NULL_HANDLE;
    }

    // Uploads the mips from `from` on; `tiled` then needs only mip_chain_bytes(layout, from) bytes.
    template<class Device>
    bool write(Device& d, leonida::ResourceId id, const leonida::ResourceBinding& image,
               const xg_xs::Texture& layout, const std::uint8_t* tiled, std::vector<std::uint64_t>& columns,
               bool inspect, bool& nonzero, unsigned from = 0) {
        const auto block = leonida::copy_block_format(image, VK_IMAGE_ASPECT_COLOR_BIT);
        const auto mips = layout.layout.mips;
        const auto layers = layout.array;
        // An image that left its top `drop` levels out (ResourceBinding::mip_drop) is filled from the title's level
        // `drop` on, into its own level 0 on; `from` (the title's level) skips larger levels that are not there yet.
        const unsigned drop = image.mip_drop;
        const unsigned first = std::max(drop, from);
        if (!block.bytes || block.bytes != layout.format.bytes || !mips || first >= mips ||
            mips - drop > image.mip_levels || !layers || layers > image.array_layers) return false;

        regions_.clear();
        VkDeviceSize bytes = 0;
        for (unsigned layer = 0; layer < layers; ++layer) {
            for (unsigned level = first; level < mips; ++level) {
                const auto& mip = layout.layout.plane[0].mips[level];
                const unsigned target = level - drop;  // the image's own level
                VkBufferImageCopy copy{};
                copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, target, layer, 1};
                copy.imageExtent = {std::max(1u, image.width >> target), std::max(1u, image.height >> target),
                                    image.volume ? std::max(1u, image.depth >> target) : 1u};
                if (mip.width_elements != (copy.imageExtent.width + block.block - 1) / block.block ||
                    mip.height_elements != (copy.imageExtent.height + block.block - 1) / block.block ||
                    (image.volume && mip.depth != copy.imageExtent.depth)) return false;
                // Vulkan requires offsets aligned to four bytes and to the texel block size.
                const auto align = 4u * block.bytes;
                copy.bufferOffset = bytes + (align - bytes % align) % align;
                const VkDeviceSize row = VkDeviceSize(mip.width_elements) * block.bytes;
                const VkDeviceSize slice = row * mip.height_elements;
                if (slice > UINT32_MAX || (UINT64_MAX - copy.bufferOffset) / copy.imageExtent.depth < slice) return false;
                bytes = copy.bufferOffset + slice * copy.imageExtent.depth;
                regions_.push_back(copy);
            }
        }
        // LEONIDA_UPLOAD_BATCH: the slot's bytes may still wait in the open window; it goes out before they are rewritten.
        if (batching_) d.context->upload_flush(leonida::upload_batch::Hook::staging, next_);
        Slot& slot = slots_[next_];
        const unsigned slot_index = next_;
        if (!prepare(d, slot, bytes)) return false;
        next_ = (next_ + 1) % slot_count_;
        for (const auto& copy : regions_) {
            const auto level = copy.imageSubresource.mipLevel + drop;  // the title's level
            const auto& mip = layout.layout.plane[0].mips[level];
            const auto row = mip.width_elements * block.bytes, slice = row * mip.height_elements;
            auto* dst = slot.mapped + copy.bufferOffset;
            xg_xs::copy_elements<false>(layout, level, copy.imageSubresource.baseArrayLayer, tiled, dst, row, slice, columns);
            if (inspect && !nonzero)
                nonzero = std::any_of(dst, dst + VkDeviceSize(slice) * copy.imageExtent.depth,
                                      [](std::uint8_t c) { return c != 0; });
        }

        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, first - drop, mips - first, 0, layers};
        const auto result = d.context->write_staged_title_image(id, range, [&](const leonida::ReplayFunctions& replay,
                                                                               const leonida::LayoutPieces& pieces) {
            if (batching_ && !image.sample_locations_depth)
                return stage(d, id, image, slot_index, bytes, range, pieces, replay);
            auto& vk = d.context->vk;
            VkResult r = vk.vkResetCommandBuffer(slot.command, 0);
            if (r != VK_SUCCESS) return r;
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            if ((r = vk.vkBeginCommandBuffer(slot.command, &begin)) != VK_SUCCESS) return r;
            // LOCAL (LEONIDA_UPLOAD_NARROW_BARRIER): the stages the outer barriers name, all commands by default.
            const VkPipelineStageFlags outer = leonida::upload_wait::outer_stages(leonida::upload_wait::narrow_enabled());
            // All texels of every mip/layer named in range are overwritten. The CPU no longer waits for a transfer,
            // so the barrier orders this one after all earlier work on the queue: earlier reads of the image and an
            // earlier transfer into it, still running.
            leonida::detail::image_barrier(replay, slot.command, image, range, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, outer,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            vk.vkCmdCopyBufferToImage(slot.command, slot.buffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                      static_cast<std::uint32_t>(regions_.size()), regions_.data());
            for (const auto& piece : pieces)
                leonida::detail::image_barrier(replay, slot.command, image, piece.range, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    piece.layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_GENERAL : piece.layout,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, outer);
            if ((r = vk.vkEndCommandBuffer(slot.command)) != VK_SUCCESS) return r;
            return submit(d, slot);
        });
        return result == VK_SUCCESS;
    }

private:
    static constexpr unsigned kMaxSlots = 64;
    static constexpr unsigned kWindowCommands = 64;
    struct Slot {
        VkBuffer buffer{};
        VkDeviceMemory memory{};
        std::uint8_t* mapped = nullptr;
        VkDeviceSize capacity = 0;
        VkCommandBuffer command{};
        std::atomic<std::uint64_t> value{0};  // the ready_ value its last transfer signals; 0: none submitted
    };

    // Waits (outside every lock but the registry's) until the slot's last transfer has completed.
    template<class Device>
    bool wait_slot(Device& d, Slot& slot) {
        const std::uint64_t value = slot.value.load(std::memory_order_acquire);
        if (!value || !ready_) return true;
        if (!wait_value(d, value)) return false;
        slot.value.store(0, std::memory_order_release);
        return true;
    }

    // Waits until ready_ has reached `value`.
    template<class Device>
    bool wait_value(Device& d, std::uint64_t value) {
        if (!value || !ready_) return true;
        auto& vk = d.context->vk;
        std::uint64_t reached = 0;
        if (vk.vkGetSemaphoreCounterValue && vk.vkGetSemaphoreCounterValue(d.info.device, ready_, &reached) == VK_SUCCESS &&
            reached >= value)
            return true;
        VkSemaphoreWaitInfo done{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        done.semaphoreCount = 1;
        done.pSemaphores = &ready_;
        done.pValues = &value;
        return vk.vkWaitSemaphores(d.info.device, &done, UINT64_MAX) == VK_SUCCESS;
    }

    template<class Device>
    void wait_all(Device& d) {
        for (auto& slot : slots_) wait_slot(d, slot);
    }

    template<class Device>
    void release_buffer(Device& d, Slot& slot) {
        auto& vk = d.context->vk;
        if (slot.buffer) vk.vkDestroyBuffer(d.info.device, slot.buffer, nullptr);
        if (slot.memory) vk.vkFreeMemory(d.info.device, slot.memory, nullptr);
        slot.buffer = VK_NULL_HANDLE;
        slot.memory = VK_NULL_HANDLE;
        slot.mapped = nullptr;
        slot.capacity = 0;
    }

    template<class Device>
    bool prepare(Device& d, Slot& slot, VkDeviceSize size) {
        auto& vk = d.context->vk;
        const auto dev = d.info.device;
        if (!pool_) {
            VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pool.queueFamilyIndex = d.info.queue_family;
            pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            if (vk.vkCreateCommandPool(dev, &pool, nullptr, &pool_) != VK_SUCCESS) return false;
        }
        if (!slot.command) {
            VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            alloc.commandPool = pool_;
            alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            alloc.commandBufferCount = 1;
            if (vk.vkAllocateCommandBuffers(dev, &alloc, &slot.command) != VK_SUCCESS) return false;
        }
        if (!ready_) {
            VkSemaphoreTypeCreateInfo timeline{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
            timeline.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &timeline};
            if (vk.vkCreateSemaphore(dev, &info, nullptr, &ready_) != VK_SUCCESS) return false;
            for (const auto* qs : {&d.info.command_queues, &d.info.compute_queues, &d.info.copy_queues})
                for (auto q : *qs)
                    if (q && q != d.info.queue && std::find(consumers_.begin(), consumers_.end(), q) == consumers_.end())
                        consumers_.push_back(q);
        }
        // The slot's buffer and command buffer are rewritten below and in write(): its last transfer must be done.
        if (!wait_slot(d, slot)) return false;
        if (size <= slot.capacity) return true;
        release_buffer(d, slot);
        VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        buffer.size = size;
        buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        if (vk.vkCreateBuffer(dev, &buffer, nullptr, &slot.buffer) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vk.vkGetBufferMemoryRequirements(dev, slot.buffer, &req);
        slot.memory = d.allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
        void* map = nullptr;
        if (!slot.memory || vk.vkBindBufferMemory(dev, slot.buffer, slot.memory, 0) != VK_SUCCESS ||
            vk.vkMapMemory(dev, slot.memory, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) {
            release_buffer(d, slot);
            return false;
        }
        slot.mapped = static_cast<std::uint8_t*>(map);
        slot.capacity = size;
        return true;
    }

    // Under tracker_mutex_ and submit_mutex_ (write_staged_title_image): submits the transfer and the other queues'
    // GPU-side waits for it, and returns without waiting for it on the CPU.
    template<class Device>
    VkResult submit(Device& d, Slot& slot) {
        ++value_;
        const auto r = submit_command(d, slot.command, value_, &slot);
        if (r != VK_SUCCESS && slot.value.load() != value_) --value_;  // nothing signalled it
        return r;
    }

    // Submits `command` on the upload queue, signalling `value`, then the other queues' waits for it. `slot`, when given,
    // gets the value as soon as the transfer is in.
    template<class Device>
    VkResult submit_command(Device& d, VkCommandBuffer command, std::uint64_t value, Slot* slot) {
        auto& vk = d.context->vk;
        (void)vk;
        VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        timeline.signalSemaphoreValueCount = 1;
        timeline.pSignalSemaphoreValues = &value;
        VkSubmitInfo transfer{VK_STRUCTURE_TYPE_SUBMIT_INFO, &timeline};
        transfer.commandBufferCount = 1;
        transfer.pCommandBuffers = &command;
        transfer.signalSemaphoreCount = 1;
        transfer.pSignalSemaphores = &ready_;
        // Through the compile gate, as every other submission: it waits here, not in the driver, while a pipeline
        // create holds it, and the caller observes a device loss from it.
        const leonida::gpu_profile::ForeignTag upload_tag_('U');  // LOCAL DIAGNOSTIC: the profile's site for these submissions
        auto r = d.context->queue_submit(d.info.queue, 1, &transfer, VK_NULL_HANDLE);
        if (r != VK_SUCCESS) return r;
        // No CPU wait: the slot's buffer is reused only after this value (wait_slot), the image's later reads are
        // ordered behind the transfer on the GPU, and a retired image is destroyed through the deferred queue.
        if (slot) slot->value.store(value, std::memory_order_release);
        // GPU writes become visible to later submissions on every other queue. The primary queue has the image barrier.
        VkTimelineSemaphoreSubmitInfo acquire{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        acquire.waitSemaphoreValueCount = 1;
        acquire.pWaitSemaphoreValues = &value;
        VkPipelineStageFlags stages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo wait{VK_STRUCTURE_TYPE_SUBMIT_INFO, &acquire};
        wait.waitSemaphoreCount = 1;
        wait.pWaitSemaphores = &ready_;
        wait.pWaitDstStageMask = &stages;
        for (auto q : consumers_) {
            // LOCAL (LEONIDA_UPLOAD_MERGE_WAITS): the timeline wait on this value rides on the queue's next submission.
            if (leonida::upload_wait::merge_enabled() && d.context->upload_waits_.defer(q, ready_, value)) continue;
            if ((r = d.context->queue_submit(q, 1, &wait, VK_NULL_HANDLE)) != VK_SUCCESS) return r;
        }
        return VK_SUCCESS;
    }

    // ---- LEONIDA_UPLOAD_BATCH (src/upload_batch.h): one window of uploads, one command buffer, two barriers, one signal ----

    // What one upload of the open window needs when the window is recorded.
    struct Pending {
        VkImage image{};
        VkBuffer buffer{};
        std::vector<VkBufferImageCopy> regions;
        VkImageMemoryBarrier in{};
        std::vector<VkImageMemoryBarrier> out;
    };
    struct WindowHost {
        std::function<bool(const std::vector<leonida::upload_batch::Upload>&, std::uint64_t)> submit;
        bool submit_window(const std::vector<leonida::upload_batch::Upload>& w, std::uint64_t value) {
            return submit(w, value);
        }
    };

    static unsigned env_unsigned(const char* name, unsigned fallback, unsigned lo, unsigned hi) {
        const char* v = std::getenv(name);
        const long n = v ? std::strtol(v, nullptr, 10) : 0;
        return n > 0 ? std::clamp<unsigned>(unsigned(n), lo, hi) : fallback;
    }

    // Under submit_mutex_ (inside write_staged_title_image's callback): adds this upload to the window. The tracker's
    // layout bookkeeping is the caller's, as for a submitted upload; nothing reaches the GPU until the window is flushed.
    template<class Device>
    VkResult stage(Device& d, leonida::ResourceId id, const leonida::ResourceBinding& image, unsigned slot_index,
                   VkDeviceSize bytes, const VkImageSubresourceRange& range, const leonida::LayoutPieces& pieces,
                   const leonida::ReplayFunctions& replay) {
        if (!batcher_) {
            replay_ = replay;
            window_host_.submit = [this, dev = &d](const std::vector<leonida::upload_batch::Upload>& w, std::uint64_t value) {
                return flush_window(*dev, w, value);
            };
            batcher_ = std::make_unique<leonida::upload_batch::Batcher<WindowHost>>(
                window_host_, slot_count_, std::uint64_t(env_unsigned("LEONIDA_UPLOAD_BATCH_MB", 64, 1, 1024)) << 20);
            d.context->set_upload_hook_locked([this](leonida::upload_batch::Hook kind, std::uint64_t arg) {
                using leonida::upload_batch::Hook;
                if (!batcher_) return;
                switch (kind) {
                    case Hook::submit: batcher_->before_submit(); break;
                    case Hook::host_write: batcher_->before_host_write(); break;
                    case Hook::destroy: batcher_->before_destroy(arg); break;
                    case Hook::staging: batcher_->before_staging_reuse(unsigned(arg)); break;
                    case Hook::all: batcher_->release(); break;
                }
            });
        }
        const auto make = [&](const VkImageSubresourceRange& r, VkImageLayout from, VkImageLayout to) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.oldLayout = from;
            b.newLayout = to;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = image.image;
            b.subresourceRange = leonida::detail::layout_range(image, r);
            return b;
        };
        Pending p;
        p.image = image.image;
        p.buffer = slots_[slot_index].buffer;
        p.regions = regions_;
        p.in = make(range, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        for (const auto& piece : pieces)
            p.out.push_back(make(piece.range, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 piece.layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_GENERAL : piece.layout));
        const std::uint64_t payload = ++next_payload_;
        window_store_.emplace(payload, std::move(p));
        if (!batcher_->add({std::uint64_t(id), slot_index, std::uint64_t(bytes), payload})) {
            window_store_.erase(payload);  // not added, or already consumed by the flush that failed
            return VK_ERROR_UNKNOWN;
        }
        return VK_SUCCESS;
    }

    // The Host of the batcher: records the window (one barrier in for all its images, every copy, one barrier out) into
    // the next command buffer of the ring, submits it signalling `value`, and registers the other queues' waits.
    template<class Device>
    bool flush_window(Device& d, const std::vector<leonida::upload_batch::Upload>& window, std::uint64_t value) {
        auto& vk = d.context->vk;
        const auto dev = d.info.device;
        std::vector<Pending> pending;
        pending.reserve(window.size());
        for (const auto& u : window)
            if (auto it = window_store_.find(u.payload); it != window_store_.end()) {
                pending.push_back(std::move(it->second));
                window_store_.erase(it);
            }
        const auto fail = [&] {
            for (const auto& u : window) slots_[u.slot].value.store(0, std::memory_order_release);
            return false;  // nothing signalled `value`
        };
        const unsigned index = next_cmd_++ % kWindowCommands;
        if (!window_cmds_[index]) {
            VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            alloc.commandPool = pool_;
            alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            alloc.commandBufferCount = 1;
            if (vk.vkAllocateCommandBuffers(dev, &alloc, &window_cmds_[index]) != VK_SUCCESS) return fail();
        }
        if (!wait_value(d, window_cmd_value_[index])) return fail();  // normally long done
        const VkCommandBuffer cb = window_cmds_[index];
        if (vk.vkResetCommandBuffer(cb, 0) != VK_SUCCESS) return fail();
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vk.vkBeginCommandBuffer(cb, &begin) != VK_SUCCESS) return fail();

        // The same masks as the single upload (all commands or the image stages), restricted to this queue once.
        VkPipelineStageFlags outer = leonida::upload_wait::outer_stages(leonida::upload_wait::narrow_enabled());
        VkPipelineStageFlags outer2 = outer, transfer_stage = VK_PIPELINE_STAGE_TRANSFER_BIT, transfer_stage2 = transfer_stage;
        VkAccessFlags in_src = VK_ACCESS_MEMORY_WRITE_BIT, in_dst = VK_ACCESS_TRANSFER_WRITE_BIT;
        VkAccessFlags out_src = VK_ACCESS_TRANSFER_WRITE_BIT, out_dst = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        leonida::detail::restrict_to_queue(*replay_, outer, in_src);
        leonida::detail::restrict_to_queue(*replay_, transfer_stage, in_dst);
        leonida::detail::restrict_to_queue(*replay_, transfer_stage2, out_src);
        leonida::detail::restrict_to_queue(*replay_, outer2, out_dst);
        std::vector<VkImageMemoryBarrier> ins, outs;
        for (auto& p : pending) {
            p.in.srcAccessMask = in_src;
            p.in.dstAccessMask = in_dst;
            ins.push_back(p.in);
            for (auto b : p.out) {
                b.srcAccessMask = out_src;
                b.dstAccessMask = out_dst;
                outs.push_back(b);
            }
        }
        if (!ins.empty())
            replay_->pipeline_barrier(cb, outer, transfer_stage, 0, 0, nullptr, 0, nullptr, std::uint32_t(ins.size()), ins.data());
        for (const auto& p : pending)
            vk.vkCmdCopyBufferToImage(cb, p.buffer, p.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                      std::uint32_t(p.regions.size()), p.regions.data());
        if (!outs.empty())
            replay_->pipeline_barrier(cb, transfer_stage2, outer2, 0, 0, nullptr, 0, nullptr, std::uint32_t(outs.size()), outs.data());
        if (vk.vkEndCommandBuffer(cb) != VK_SUCCESS) return fail();
        // Slots first: the submission's own consumers see them only after it, and a failed one clears them below.
        for (const auto& u : window) slots_[u.slot].value.store(value, std::memory_order_release);
        const auto r = submit_command(d, cb, value, nullptr);
        if (r != VK_SUCCESS) return fail();
        window_cmd_value_[index] = value;
        return true;
    }

    std::array<Slot, kMaxSlots> slots_;
    const bool batching_ = leonida::upload_batch::enabled();
    const unsigned slot_count_ = batching_ ? env_unsigned("LEONIDA_UPLOAD_BATCH_SLOTS", 32, 4, kMaxSlots) : 4;
    std::optional<leonida::ReplayFunctions> replay_;
    WindowHost window_host_;
    std::unique_ptr<leonida::upload_batch::Batcher<WindowHost>> batcher_;
    std::unordered_map<std::uint64_t, Pending> window_store_;  // under submit_mutex_
    std::uint64_t next_payload_ = 0;
    std::array<VkCommandBuffer, kWindowCommands> window_cmds_{};
    std::array<std::uint64_t, kWindowCommands> window_cmd_value_{};
    unsigned next_cmd_ = 0;
    unsigned next_ = 0;
    VkCommandPool pool_{};
    VkSemaphore ready_{};
    std::uint64_t value_ = 0;
    std::vector<VkQueue> consumers_;
    std::vector<VkBufferImageCopy> regions_;
};

}  // namespace rt::d3d12
