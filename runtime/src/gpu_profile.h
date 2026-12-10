#pragma once
// LOCAL DIAGNOSTIC. LEONIDA_GPU_PROFILE=<seconds>: GPU time per shader, reported to stderr every <seconds>.
//
// Each direct and compute submission gets a timestamp query pool. A timestamp is written (bottom of pipe) at the start
// of the submission, wherever the replayed commands change pipeline or kind (draw, dispatch, copy, clear, resolve),
// before every indirect clamp pass, and at the end. A bottom-of-pipe timestamp is the time all earlier work had
// finished, so the time between two timestamps is charged to the run of commands between them: the shader or helper
// named at the first. Overlapping work blurs that split; a run that keeps the GPU busy still stands out.
//
// The replay calls in through CheckpointRecorder (vulkan_device_fault.h), which exists only with device-fault
// diagnostics, so LEONIDA_GPU_PROFILE turns those on (d3d12_vulkan_device.cpp). A pool is read back without waiting
// when a later submission looks for a free one; a pool whose results are not yet in stays in flight.
#include <vulkan/vulkan.h>
#include "memory_figures.h"  // the card memory in use against the budget, with each report
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

namespace leonida::gpu_profile {

inline double period_seconds() {
    static const double seconds = [] {
        const char* v = std::getenv("LEONIDA_GPU_PROFILE");
        if (!v || !*v) return 0.0;
        const double s = std::atof(v);
        return s > 0 ? s : 0.0;
    }();
    return seconds;
}
inline bool enabled() { return period_seconds() > 0; }

enum class Kind : std::uint8_t { start, draw, dispatch, copy, clear, resolve, clamp, mesh_pass, other };
inline const char* kind_name(Kind k) {
    switch (k) {
    case Kind::start: return "start";
    case Kind::draw: return "draw";
    case Kind::dispatch: return "dispatch";
    case Kind::copy: return "copy";
    case Kind::clear: return "clear";
    case Kind::resolve: return "resolve";
    case Kind::clamp: return "indirect-clamp";
    case Kind::mesh_pass: return "mesh-as-compute";
    default: return "other";
    }
}

struct Label {
    Kind kind = Kind::other;
    const char* a = nullptr;  // shader names (ShaderLibrary-owned, immutable)
    const char* b = nullptr;
    std::uintptr_t pipeline = 0;
    bool operator==(const Label& o) const { return kind == o.kind && a == o.a && b == o.b && pipeline == o.pipeline; }
};

struct Functions {
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkCreateQueryPool create = nullptr;
    PFN_vkDestroyQueryPool destroy = nullptr;
    PFN_vkCmdResetQueryPool reset = nullptr;
    PFN_vkCmdWriteTimestamp write = nullptr;
    PFN_vkGetQueryPoolResults results = nullptr;
    double period_ns = 0;
    std::uint32_t valid_bits = 64;
    bool usable() const { return device && create && destroy && reset && write && results && period_ns > 0; }
};

class Profiler;

struct Pool {
    VkQueryPool pool = VK_NULL_HANDLE;
    bool in_flight = false;
    int queue = 0;  // 0 direct, 1 compute
    std::uint32_t used = 0;
    std::vector<Label> labels;           // labels[i]: the run that starts at timestamp i
    std::vector<std::uint32_t> commands;  // commands[i]: replayed commands charged to run i
};

class Profiler {
public:
    static constexpr std::uint32_t capacity = 16384;
    static constexpr std::size_t max_pools = 192;

    static Profiler& get() {
        static Profiler p;
        return p;
    }

    void set_functions(const Functions& f) {
        std::lock_guard lock(mutex_);
        if (!fn_.usable()) fn_ = f;
    }

    // A pool for a new submission, or null (profiling off, functions missing, every pool still in flight).
    Pool* acquire(int queue) {
        if (!enabled()) return nullptr;
        std::lock_guard lock(mutex_);
        if (!fn_.usable()) return nullptr;
        harvest_locked();
        Pool* found = nullptr;
        for (auto& p : pools_)
            if (!p->in_flight) { found = p.get(); break; }
        if (!found) {
            if (pools_.size() >= max_pools) { ++dropped_; return nullptr; }
            VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            info.queryType = VK_QUERY_TYPE_TIMESTAMP;
            info.queryCount = capacity;
            VkQueryPool pool = VK_NULL_HANDLE;
            if (fn_.create(fn_.device, &info, nullptr, &pool) != VK_SUCCESS || !pool) return nullptr;
            pools_.push_back(std::make_unique<Pool>());
            found = pools_.back().get();
            found->pool = pool;
            found->labels.reserve(1024);
            found->commands.reserve(1024);
        }
        found->in_flight = true;
        found->queue = queue;
        found->used = 0;
        found->labels.clear();
        found->commands.clear();
        return found;
    }

    void begin(Pool* p, VkCommandBuffer cb) {
        fn_.reset(cb, p->pool, 0, capacity);
        stamp(p, cb, {Kind::start});
    }
    // A timestamp, unless the command continues the current run (same label): then it is counted to the run.
    void mark(Pool* p, VkCommandBuffer cb, const Label& label) {
        if (p->used && p->labels.back() == label) {
            ++p->commands.back();
            return;
        }
        stamp(p, cb, label);
    }
    void end(Pool* p, VkCommandBuffer cb) { stamp(p, cb, {Kind::other, "(end)"}); }

    void maybe_report() {
        if (!enabled()) return;
        std::lock_guard lock(mutex_);
        const auto now = std::chrono::steady_clock::now();
        if (last_report_ == std::chrono::steady_clock::time_point{}) last_report_ = now;
        const double wall = std::chrono::duration<double>(now - last_report_).count();
        if (wall < period_seconds()) return;
        harvest_locked();
        report_locked(wall);
        last_report_ = now;
    }

private:
    void stamp(Pool* p, VkCommandBuffer cb, const Label& label) {
        if (p->used >= capacity) {
            if (!p->commands.empty()) ++p->commands.back();
            return;
        }
        fn_.write(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, p->pool, p->used++);
        p->labels.push_back(label);
        p->commands.push_back(label.kind == Kind::start ? 0 : 1);
    }

    struct Totals {
        double ns = 0;
        std::uint64_t runs = 0, commands = 0;
    };
    using Key = std::tuple<int, Kind, const char*, const char*>;

    void harvest_locked() {
        std::vector<std::uint64_t> data;
        const std::uint64_t mask = fn_.valid_bits >= 64 ? ~0ull : ((1ull << fn_.valid_bits) - 1);
        for (auto& pp : pools_) {
            Pool& p = *pp;
            if (!p.in_flight || p.used < 2) continue;
            data.assign(std::size_t(p.used) * 2, 0);
            const VkResult r = fn_.results(fn_.device, p.pool, 0, p.used, data.size() * sizeof(std::uint64_t),
                                           data.data(), 2 * sizeof(std::uint64_t),
                                           VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            if (r != VK_SUCCESS && r != VK_NOT_READY) {
                p.in_flight = false;
                continue;
            }
            if (!data[2 * (p.used - 1) + 1]) continue;  // the last timestamp is not in yet
            const std::uint64_t first = data[0] & mask, last = data[2 * (p.used - 1)] & mask;
            busy_ns_[p.queue] += double((last - first) & mask) * fn_.period_ns;
            ++submissions_[p.queue];
            for (std::uint32_t i = 0; i + 1 < p.used; ++i) {
                if (!data[2 * i + 1] || !data[2 * (i + 1) + 1]) continue;
                const std::uint64_t t0 = data[2 * i] & mask, t1 = data[2 * (i + 1)] & mask;
                if (t1 < t0) continue;  // out of order (seen on AMD between overlapping work): not a duration
                const Label& l = p.labels[i];
                auto& t = totals_[Key{p.queue, l.kind, l.a, l.b}];
                t.ns += double((t1 - t0) & mask) * fn_.period_ns;
                ++t.runs;
                t.commands += p.commands[i];
            }
            p.in_flight = false;
        }
    }

    void report_locked(double wall) {
        std::vector<std::pair<Key, Totals>> rows(totals_.begin(), totals_.end());
        std::sort(rows.begin(), rows.end(), [](const auto& x, const auto& y) { return x.second.ns > y.second.ns; });
        std::map<Kind, Totals> by_kind[2];
        for (const auto& [k, t] : rows) {
            auto& s = by_kind[std::get<0>(k)][std::get<1>(k)];
            s.ns += t.ns;
            s.runs += t.runs;
            s.commands += t.commands;
        }
        std::fprintf(stderr,
                     "[rt] gpu profile: %.1f s wall; direct busy %.0f ms over %llu submissions (%.0f%%), compute busy "
                     "%.0f ms over %llu (%.0f%%); %llu pools, %llu submissions unprofiled\n",
                     wall, busy_ns_[0] / 1e6, (unsigned long long)submissions_[0], 100.0 * busy_ns_[0] / 1e9 / wall,
                     busy_ns_[1] / 1e6, (unsigned long long)submissions_[1], 100.0 * busy_ns_[1] / 1e9 / wall,
                     (unsigned long long)pools_.size(), (unsigned long long)dropped_);
        // Card memory against the budget the driver gives this process (VK_EXT_memory_budget), read now: over the
        // budget, the OS moves allocations out of card memory, and work that reads them gets slower.
        if (const VramBudget vram = memory_figures::latest_vram(); vram.available)
            std::fprintf(stderr, "[rt] gpu profile memory: card %.2f of %.2f GB budget (%.0f%%, %s by %.2f GB); system "
                                 "memory the GPU uses %.2f GB\n",
                         memory_figures::gb(vram.local_usage), memory_figures::gb(vram.local_budget),
                         vram.local_budget ? 100.0 * double(vram.local_usage) / double(vram.local_budget) : 0.0,
                         vram.local_usage > vram.local_budget ? "over" : "under",
                         memory_figures::gb(vram.local_usage > vram.local_budget ? vram.local_usage - vram.local_budget
                                                                                 : vram.local_budget - vram.local_usage),
                         memory_figures::gb(vram.shared_usage));
        else
            std::fprintf(stderr, "[rt] gpu profile memory: n/a (no VK_EXT_memory_budget)\n");
        for (int q = 0; q < 2; ++q)
            for (const auto& [kind, t] : by_kind[q])
                std::fprintf(stderr, "[rt] gpu profile kind: %s %-16s %9.1f ms %8llu runs %9llu commands\n",
                             q ? "compute" : "direct ", kind_name(kind), t.ns / 1e6, (unsigned long long)t.runs,
                             (unsigned long long)t.commands);
        const std::size_t top = std::min<std::size_t>(rows.size(), 30);
        for (std::size_t i = 0; i < top; ++i) {
            const auto& [k, t] = rows[i];
            std::fprintf(stderr, "[rt] gpu profile top: %s %-15s %9.1f ms %7llu runs %8llu cmds %8.3f ms/run  %s%s%s\n",
                         std::get<0>(k) ? "compute" : "direct ", kind_name(std::get<1>(k)), t.ns / 1e6,
                         (unsigned long long)t.runs, (unsigned long long)t.commands,
                         t.runs ? t.ns / 1e6 / double(t.runs) : 0.0, std::get<2>(k) ? std::get<2>(k) : "-",
                         std::get<3>(k) ? " + " : "", std::get<3>(k) ? std::get<3>(k) : "");
        }
        std::fflush(stderr);
        totals_.clear();
        busy_ns_[0] = busy_ns_[1] = 0;
        submissions_[0] = submissions_[1] = 0;
        dropped_ = 0;
    }

    std::mutex mutex_;
    Functions fn_;
    std::vector<std::unique_ptr<Pool>> pools_;
    std::map<Key, Totals> totals_;
    double busy_ns_[2]{};
    std::uint64_t submissions_[2]{};
    std::uint64_t dropped_ = 0;
    std::chrono::steady_clock::time_point last_report_{};
};

}  // namespace leonida::gpu_profile
