#pragma once

// LOCAL (LEONIDA_GEOMETRY_PAGES=1, stage 1): one copy of title memory per 64 KiB page, instead of one per view.
// Title memory is cut into 1 GiB stretches. The first view in a stretch makes a sparse buffer (a "window") that covers
// the stretch and 256 MiB past it, and a view's address is the window's plus the view's place in the stretch: nothing is
// copied for a view whose pages have memory already. A page's memory is a 64 KiB slot in a host block. Pages a window
// does not have yet are listed for binding (take_binds), which the next submission does before it waits for it.
// Stage 1 never unbinds a page and never gives a slot to another page, so an address handed out stays readable.
// GeometryViews (d3d12_geometry_views.h) owns one of these, decides what is copied when, and guards every call:
// changes under its mutex_ and structure_mutex_, lookup() under structure_mutex_. take_binds() has its own lock.

#include "d3d12_title_buffer_windows.h"
#include "../src/geometry_page_bind.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace rt::d3d12 {

class GeometryPages {
public:
    static constexpr std::uint64_t page_bytes = 65536;
    static constexpr std::uint64_t stretch_bytes = 1ull << 30;
    static constexpr std::uint64_t overhang_bytes = 256ull << 20;  // the largest view a window takes
    static constexpr std::uint64_t window_bytes = stretch_bytes + overhang_bytes;
    static constexpr VkDeviceSize block_bytes = 64ull << 20, smallest_block_bytes = 1ull << 20;
    // Under a small cap the blocks are small, so one does not leave nothing for the copies views need of their own.
    static constexpr VkDeviceSize block_for(VkDeviceSize cap) {
        return (std::min)((std::max)(cap / 32, smallest_block_bytes), block_bytes) & ~(page_bytes - 1);
    }
    static constexpr std::size_t max_windows = 512;

    struct Page {
        std::uint8_t* data{};  // the slot's mapped memory
        VkDeviceMemory memory{};
        VkDeviceSize memory_at{};
        std::uint64_t version{};  // the write watch's version the slot was copied at
        std::uint8_t bound{};     // bit 0: in the window of its own stretch; bit 1: in the one before
        bool stale = true;        // the slot must be copied before anything new reads it
        bool tail_stale = true;   // a shifted store's slot: the same for its last bytes, which the next page holds
    };

    enum class Refusal { none, no_window, no_room };

    static std::uint64_t stretch_of(std::uintptr_t cpu) { return cpu / stretch_bytes; }

    // Makes the window of cpu's stretch and a slot for every page of [cpu, cpu + bytes) that has none, taking at most
    // `budget` bytes of new blocks, block_for(cap) each. bytes <= overhang_bytes. New slots are stale: the caller copies
    // them, then bind()s.
    template<class Device>
    Refusal prepare(Device& d, std::uintptr_t cpu, std::size_t bytes, VkDeviceSize budget, VkDeviceSize cap,
                    int system_memory) {
        if (!window(d, stretch_of(cpu))) return Refusal::no_window;
        const std::uintptr_t first = cpu & ~(page_bytes - 1), end = cpu + bytes;
        std::size_t missing = 0;
        for (std::uintptr_t p = first; p < end; p += page_bytes) missing += !pages_.contains(p);
        while (free_slots_ < missing) {
            const VkDeviceSize before = reserved_;
            if (!add_block(d, (std::min)(block_for(cap), budget), system_memory)) return Refusal::no_room;
            budget -= (std::min)(budget, reserved_ - before);
        }
        for (std::uintptr_t p = first; p < end; p += page_bytes) {
            const auto [it, fresh] = pages_.try_emplace(p);
            if (!fresh) continue;
            while (blocks_[filling_].used == blocks_[filling_].slots) ++filling_;
            Block& b = blocks_[filling_];
            Page& page = it->second;
            page.memory = b.memory;
            page.memory_at = VkDeviceSize(b.used) * page_bytes;
            page.data = b.mapped + page.memory_at;
            ++b.used;
            --free_slots_;
        }
        return Refusal::none;
    }

    Page* find(std::uintptr_t page) {
        const auto it = pages_.find(page);
        return it == pages_.end() ? nullptr : &it->second;
    }
    // f(title page address, page), in no order.
    template<class F>
    void for_each_page(F&& f) const {
        for (const auto& [address, page] : pages_) f(address, page);
    }
    void mark_stale(std::uintptr_t page) {
        if (Page* p = find(page)) p->stale = true;
    }

    void mark_tail_stale(std::uintptr_t page) {
        if (Page* p = find(page)) p->tail_stale = true;
    }

    // The device address of `cpu` in its stretch's window, which prepare() made.
    VkDeviceAddress address(std::uintptr_t cpu) const {
        const auto it = windows_.find(stretch_of(cpu));
        return it == windows_.end() ? 0 : it->second.address + cpu % stretch_bytes;
    }

    // Gives cpu's window the pages of [cpu, cpu + bytes) it does not have, neighbours in one run. After prepare().
    void bind(std::uintptr_t cpu, std::size_t bytes) {
        const std::uint64_t stretch = stretch_of(cpu);
        Window& w = windows_.at(stretch);
        std::vector<leonida::GeometryPageBind> added;
        for (std::uintptr_t p = cpu & ~(page_bytes - 1); p < cpu + bytes; p += page_bytes) {
            Page& page = pages_.at(p);
            const std::uint8_t bit = stretch_of(p) == stretch ? 1 : 2;
            if (page.bound & bit) continue;
            page.bound |= bit;
            const VkDeviceSize offset = p - stretch * stretch_bytes;
            add_run(w, offset);
            if (!added.empty() && added.back().offset + added.back().bytes == offset &&
                added.back().memory == page.memory &&
                added.back().memory_offset + added.back().bytes == page.memory_at)
                added.back().bytes += page_bytes;
            else
                added.push_back({w.buffer, offset, page.memory, page.memory_at, page_bytes});
            ++bound_;
        }
        if (added.empty()) return;
        std::lock_guard lock(pending_mutex_);
        pending_.insert(pending_.end(), added.begin(), added.end());
    }

    // The runs bind() listed since the last call, appended to `out`. From any thread.
    void take_binds(std::vector<leonida::GeometryPageBind>& out) {
        std::lock_guard lock(pending_mutex_);
        out.insert(out.end(), pending_.begin(), pending_.end());
        pending_.clear();
    }

    // As GeometryViews::lookup: `bytes` is the run of pages the window has from `bda` on, `host` the slot's bytes, of
    // which `host_bytes` follow in memory (to the end of the page).
    bool lookup(VkDeviceAddress bda, std::uint64_t& host, std::uint64_t& bytes, std::uint64_t* source,
                std::uint64_t* host_bytes) const {
        auto at = by_address_.upper_bound(bda);
        if (at == by_address_.begin()) return false;
        --at;
        const VkDeviceSize offset = bda - at->first;
        if (offset >= window_bytes) return false;
        const Window& w = windows_.at(at->second);
        auto run = w.runs.upper_bound(offset);
        if (run == w.runs.begin()) return false;
        --run;
        if (offset >= run->second) return false;
        const std::uintptr_t cpu = at->second * stretch_bytes + offset;
        const auto page = pages_.find(cpu & ~(page_bytes - 1));
        if (page == pages_.end()) return false;
        const std::uint64_t in = cpu % page_bytes;
        bytes = run->second - offset;
        host = reinterpret_cast<std::uintptr_t>(page->second.data) + in;
        if (source) *source = cpu;
        if (host_bytes) *host_bytes = page_bytes - in;
        return true;
    }

    // The windows (device address, size), readable without the owner's locks: none goes before release().
    template<class F>
    void for_each_window(F&& f) const {
        const std::size_t n = published_count_.load(std::memory_order_acquire);
        for (std::size_t i = 0; i < n; ++i) f(published_[i].load(std::memory_order_relaxed), VkDeviceSize(window_bytes));
    }
    std::uint64_t layout_generation() const { return published_count_.load(std::memory_order_acquire); }

    std::size_t page_count() const { return pages_.size(); }
    std::uint64_t bound_count() const { return bound_; }  // pages given to windows (a page can be in two)
    std::size_t window_count() const { return windows_.size(); }
    std::size_t block_count() const { return blocks_.size(); }
    VkDeviceSize reserved() const { return reserved_; }

    // Device idle.
    template<class Device>
    void release(Device& d) {
        for (auto& [stretch, w] : windows_) d.context->vk.vkDestroyBuffer(d.info.device, w.buffer, nullptr);
        for (auto& b : blocks_) {
            d.context->vk.vkUnmapMemory(d.info.device, b.memory);
            d.context->vk.vkFreeMemory(d.info.device, b.memory, nullptr);
        }
        windows_.clear();
        by_address_.clear();
        pages_.clear();
        blocks_.clear();
        published_count_.store(0, std::memory_order_release);
        reserved_ = 0;
        free_slots_ = 0;
        filling_ = 0;
        bound_ = 0;
        memory_types_ = 0;
        std::lock_guard lock(pending_mutex_);
        pending_.clear();
    }

private:
    struct Window {
        VkBuffer buffer{};
        VkDeviceAddress address{};
        std::map<VkDeviceSize, VkDeviceSize> runs;  // pages the window has: start -> end, joined
    };
    struct Block {
        VkDeviceMemory memory{};
        std::uint8_t* mapped{};
        std::uint32_t slots{}, used{};
    };

    static void add_run(Window& w, VkDeviceSize offset) {
        VkDeviceSize start = offset, end = offset + page_bytes;
        auto next = w.runs.upper_bound(offset);
        if (next != w.runs.begin()) {
            const auto previous = std::prev(next);
            if (previous->second == start) {
                start = previous->first;
                w.runs.erase(previous);
            }
        }
        if (next != w.runs.end() && next->first == end) {
            end = next->second;
            w.runs.erase(next);
        }
        w.runs[start] = end;
    }

    template<class Device>
    Window* window(Device& d, std::uint64_t stretch) {
        if (const auto it = windows_.find(stretch); it != windows_.end()) return &it->second;
        auto& vk = d.context->vk;
        if (windows_.size() >= max_windows || !vk.vkGetBufferDeviceAddress || retry_later()) return nullptr;
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT |
                     VK_BUFFER_CREATE_SPARSE_ALIASED_BIT;
        info.size = window_bytes;
        info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        d.share(info);
        Window w;
        if (vk.vkCreateBuffer(d.info.device, &info, nullptr, &w.buffer) != VK_SUCCESS) return failed("a window"), nullptr;
        VkMemoryRequirements req{};
        vk.vkGetBufferMemoryRequirements(d.info.device, w.buffer, &req);
        VkBufferDeviceAddressInfo address{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        address.buffer = w.buffer;
        w.address = vk.vkGetBufferDeviceAddress(d.info.device, &address);
        const auto biased = w.address - d.arena.address;
        // A slot is 64 KiB, and a V# needs a positive 47-bit offset (as TitleBufferWindows asks of its blocks).
        if (!w.address || req.alignment > page_bytes || biased >= (1ull << 47) || window_bytes > (1ull << 47) - biased) {
            vk.vkDestroyBuffer(d.info.device, w.buffer, nullptr);
            return failed("a window's address"), nullptr;
        }
        memory_types_ = req.memoryTypeBits;
        const std::size_t n = published_count_.load(std::memory_order_relaxed);
        published_[n].store(w.address, std::memory_order_relaxed);
        published_count_.store(n + 1, std::memory_order_release);
        by_address_[w.address] = stretch;
        const auto it = windows_.emplace(stretch, std::move(w)).first;
        if (windows_.size() == 1 || !(windows_.size() & (windows_.size() - 1)))
            std::fprintf(stderr, "[rt] geometry pages: %zu windows; the newest covers title 0x%llx at 0x%llx\n",
                         windows_.size(), static_cast<unsigned long long>(stretch * stretch_bytes),
                         static_cast<unsigned long long>(it->second.address));
        return &it->second;
    }

    template<class Device>
    bool add_block(Device& d, VkDeviceSize most, int system_memory) {
        const VkDeviceSize size = most & ~(page_bytes - 1);
        if (!size || retry_later()) return false;
        VkMemoryRequirements req{size, page_bytes, memory_types_};
        const bool system = system_memory != TitleBufferWindows::kDeviceLocal;
        if (system)
            req.memoryTypeBits = TitleBufferWindows::system_memory_types(
                d, req.memoryTypeBits, system_memory == TitleBufferWindows::kSystemCached);
        VkMemoryPropertyFlags chosen = 0;
        Block b;
        b.memory = d.allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              !system ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
                              : system_memory == TitleBufferWindows::kSystemCached ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT
                                                                                   : 0,
                              &chosen, true);
        if (!b.memory) return failed("a block"), false;
        void* host{};
        if (d.context->vk.vkMapMemory(d.info.device, b.memory, 0, VK_WHOLE_SIZE, 0, &host) != VK_SUCCESS) {
            d.context->vk.vkFreeMemory(d.info.device, b.memory, nullptr);
            return failed("a block's mapping"), false;
        }
        b.mapped = static_cast<std::uint8_t*>(host);
        b.slots = std::uint32_t(size / page_bytes);
        blocks_.push_back(b);
        reserved_ += size;
        free_slots_ += b.slots;
        return true;
    }

    // A driver that refused is not asked again for a while (TitleBufferWindows has the story).
    bool retry_later() const {
        return has_failed_ && std::chrono::steady_clock::now() - failed_at_ < std::chrono::seconds(2);
    }
    void failed(const char* what) {
        has_failed_ = true;
        failed_at_ = std::chrono::steady_clock::now();
        if (const std::uint64_t n = ++failures_; n <= 4 || !(n & (n - 1)))
            std::fprintf(stderr, "[rt] geometry pages: the device refused %s (%llu so far)\n", what,
                         static_cast<unsigned long long>(n));
    }

    std::map<std::uint64_t, Window> windows_;            // by stretch
    std::map<VkDeviceAddress, std::uint64_t> by_address_;
    std::unordered_map<std::uintptr_t, Page> pages_;     // by title page address
    std::vector<Block> blocks_;
    std::size_t filling_{};  // the first block that may still have a free slot
    std::size_t free_slots_{};
    VkDeviceSize reserved_{};
    std::uint32_t memory_types_{};
    std::uint64_t bound_{}, failures_{};
    bool has_failed_ = false;
    std::chrono::steady_clock::time_point failed_at_{};
    std::array<std::atomic<VkDeviceAddress>, max_windows> published_{};
    std::atomic<std::size_t> published_count_{0};
    std::mutex pending_mutex_;  // a leaf lock
    std::vector<leonida::GeometryPageBind> pending_;
};

}  // namespace rt::d3d12
