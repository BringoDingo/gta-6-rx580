#pragma once
// LOCAL DIAGNOSTIC. LEONIDA_GPU_PROFILE=<seconds>: GPU time per shader, reported to stderr every <seconds>
// (LEONIDA_GPU_PROFILE_TOP=<n>: list n pipelines, default 30).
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
//
// The first timestamp is written right after vkBeginCommandBuffer, so the run labelled "start" is the runtime's own
// work ahead of the title's commands: the bindless table upload, buffer zero fills, storage image initialisation and
// the prelude pass. A draw is named by its vertex (or mesh) and pixel shaders.
//
// Idle time (the "gpu profile idle" line): every vkQueueSubmit on a direct or compute queue is logged with the CPU
// time the submitting thread began on it and submitted it, whether a semaphore it waits for had not yet reached its
// value then, and, once its timestamps are in, when the GPU began and ended it on the CPU's clock (calibrated
// timestamps, VK_EXT/KHR_calibrated_timestamps). Each gap between two timed submissions is then charged to a cause
// (split_gap). Without calibrated timestamps the line says n/a.
#include <vulkan/vulkan.h>
#include "memory_figures.h"
#include "sload_range_log.h"
#ifdef _WIN32
#include "submit_phases.h"  // process_age(): the gap lines share the frame-time file's clock
#endif  // the card memory in use against the budget, with each report; <windows.h> on Win32
#include "upload_batch.h"
#include "upload_wait_merge.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <tuple>
#include <vector>

namespace leonida::gpu_profile {

// The CPU clock of the idle split: QueryPerformanceCounter ticks on Windows, steady_clock nanoseconds (CLOCK_MONOTONIC)
// elsewhere, each the time domain calibrated timestamps are read in.
inline std::int64_t cpu_now() {
#ifdef _WIN32
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t.QuadPart;
#else
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
#endif
}
inline double cpu_ticks_per_ms() {
#ifdef _WIN32
    static const double ticks = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return double(f.QuadPart) / 1000.0;
    }();
    return ticks;
#else
    return 1e6;
#endif
}
inline VkTimeDomainKHR cpu_time_domain() {
#ifdef _WIN32
    return VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
#else
    return VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
#endif
}

// One submission on a queue, as the idle split sees it, in cpu_now ticks. start and end are the GPU's first and last
// timestamps on that clock, set once a timed submission's results are in (harvested).
struct Submit {
    std::int64_t taken = 0;      // the submitting thread began on it (0: not one it prepared, such as a signal-only one)
    std::int64_t submitted = 0;  // vkQueueSubmit
    std::int64_t start = 0, end = 0;
    bool timed = false;      // carries this profile's timestamps
    bool work = false;       // carries a command buffer
    bool waits = false;      // waits for a semaphore value that had not been reached at vkQueueSubmit
    bool harvested = false;  // a timed submission whose timestamps are in (or were lost: then timed is cleared)
    char tag = 'N';          // an untimed one: 'N' the queue's own without a timestamp pool, 'P' a present, 'F' another foreign one
};

// The tag the next foreign() submission on this thread gets (LEONIDA_GPU_PROFILE_GAPS lines count them per gap).
// LEONIDA_SAMPLE_GAP (thread_sampler.h): whether every non-copy queue has finished all it was submitted, read from any
// thread. A queue registers its progress timeline and a pointer to its submitted counter (read racily: a diagnostic).
struct QueueProbe {
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkGetSemaphoreCounterValue get = nullptr;
    VkSemaphore semaphore = VK_NULL_HANDLE;
    const volatile std::uint64_t* submitted = nullptr;
};
inline std::mutex& probe_mutex() {
    static std::mutex m;
    return m;
}
inline std::vector<QueueProbe>& probes() {
    static std::vector<QueueProbe> v;
    return v;
}
inline void add_probe(const QueueProbe& p) {
    std::lock_guard lock(probe_mutex());
    probes().push_back(p);
}
inline void remove_probe(VkSemaphore semaphore) {
    std::lock_guard lock(probe_mutex());
    auto& v = probes();
    v.erase(std::remove_if(v.begin(), v.end(), [&](const QueueProbe& p) { return p.semaphore == semaphore; }), v.end());
}
// 1: every registered queue is idle; 0: one has work not yet finished; -1: none registered.
inline int gpu_idle_now() {
    std::lock_guard lock(probe_mutex());
    if (probes().empty()) return -1;
    for (const QueueProbe& p : probes()) {
        std::uint64_t done = 0;
        if (p.get(p.device, p.semaphore, &done) != VK_SUCCESS) return -1;
        if (done < *p.submitted) return 0;
    }
    return 1;
}
inline bool copy_enabled() {
    static const bool on = [] { const char* v = std::getenv("LEONIDA_GPU_PROFILE_COPY"); return v && *v == '1'; }();
    return on;
}
inline char& foreign_tag() {
    static thread_local char tag = 'F';
    return tag;
}
struct ForeignTag {
    char previous;
    explicit ForeignTag(char t) : previous(foreign_tag()) { foreign_tag() = t; }
    ~ForeignTag() { foreign_tag() = previous; }
};

// Where the other submissions into a profiled queue come from (the tag of ForeignTag), and what each call cost the
// submitting thread: how many, how long inside the driver call, how long waiting for the compile gate first. A call
// that takes long inside the driver is work or waiting the thread does itself; a short one leaves the GPU to do the
// work later, and the gap it falls in is then the GPU's own time.
enum Site : int { site_present_submit, site_upload, site_bind_geometry, site_bind_resource, site_present_call, site_other,
                  site_count };
inline int site_of(char tag) {
    switch (tag) {
        case 'P': return site_present_submit;
        case 'U': return site_upload;
        case 'S': return site_bind_geometry;
        case 'B': return site_bind_resource;
        case 'K': return site_present_call;
        default: return site_other;
    }
}
inline const char* site_name(int site) {
    static const char* names[site_count] = {"present submit", "image upload", "sparse bind (geometry pages)",
                                            "sparse bind (resources)", "vkQueuePresentKHR", "other"};
    return site >= 0 && site < site_count ? names[site] : "?";
}
struct SiteStat {
    std::uint64_t calls = 0, with_work = 0;
    std::int64_t call_ticks = 0, gate_ticks = 0, longest_ticks = 0;
};
struct SiteTable {
    SiteStat sites[site_count];
    void add(char tag, bool work, std::int64_t call_ticks, std::int64_t gate_ticks) {
        SiteStat& t = sites[site_of(tag)];
        ++t.calls;
        t.with_work += work;
        t.call_ticks += call_ticks;
        t.gate_ticks += gate_ticks;
        t.longest_ticks = (std::max)(t.longest_ticks, call_ticks);
    }
    std::uint64_t total_calls() const {
        std::uint64_t n = 0;
        for (const SiteStat& t : sites) n += t.calls;
        return n;
    }
    // One line, the sites that were called: "name: N calls (M with a command buffer), X ms in the call (Y ms waiting
    // for the compile gate), longest Z ms; ...". Empty when nothing was called.
    std::string text(double ticks_per_ms) const {
        std::string out;
        for (int i = 0; i < site_count; ++i) {
            const SiteStat& t = sites[i];
            if (!t.calls) continue;
            char part[220];
            std::snprintf(part, sizeof part, "%s%s: %llu calls (%llu with a command buffer), %.1f ms in the call (%.1f ms waiting for the compile gate), longest %.2f ms",
                          out.empty() ? "" : "; ", site_name(i), (unsigned long long)t.calls, (unsigned long long)t.with_work,
                          double(t.call_ticks) / ticks_per_ms, double(t.gate_ticks) / ticks_per_ms,
                          double(t.longest_ticks) / ticks_per_ms);
            out += part;
        }
        return out;
    }
    void clear() { *this = SiteTable{}; }
};

// Where one queue's time between timed submissions went, in cpu_now ticks.
struct IdleSplit {
    double before_taken = 0;  // the GPU had finished; the submitting thread had not begun on the next submission
    double preparing = 0;     // the submitting thread was preparing, recording and submitting it
    double semaphore = 0;     // submitted in time, but it (or a submission before it) waited for a semaphore value
    double untimed = 0;       // an untimed submission with a command buffer ran in the gap: work, not idle
    double other = 0;         // submitted in time with nothing to wait for (the driver, the queue's own barriers)
    std::uint64_t gaps = 0, long_gaps = 0;  // long: over 1 ms
    double longest = 0;
    double total() const { return before_taken + preparing + semaphore + untimed + other; }
    void add(const IdleSplit& o) {
        before_taken += o.before_taken, preparing += o.preparing, semaphore += o.semaphore, untimed += o.untimed;
        other += o.other, gaps += o.gaps, long_gaps += o.long_gaps;
        longest = (std::max)(longest, o.longest);
    }
};

// LEONIDA_GPU_PROFILE_GAPS=<ms>: one "[rt] gpu gap" line for every idle gap of at least <ms> on a queue (0 or unset: none),
// with the time it began in milliseconds since the process started, the clock of LEONIDA_FRAME_TIMES, so a gap lines up
// with the frame it fell in. At most 400,000 lines.
inline double gap_log_ms() {
    static const double ms = [] {
        const char* v = std::getenv("LEONIDA_GPU_PROFILE_GAPS");
        return v ? std::atof(v) : 0.0;
    }();
    return ms;
}

// Charges the gap from `previous_end` (the end of the last timed submission) to `next.start` to its causes. `between`
// holds the untimed submissions made after that one and before `next`. A gap with untimed work in it is charged whole
// to `untimed`, as how much of it was work is not known. Otherwise, in order of time: until the submitting thread took
// `next` up (before_taken), until it was submitted (preparing), and the rest to semaphore if `next` or one of `between`
// waited for a value not yet reached at its submission, else to other.
inline void split_gap(std::int64_t previous_end, std::span<const Submit> between, const Submit& next, double long_ticks,
                      IdleSplit& out) {
    const std::int64_t gap = next.start - previous_end;
    if (gap <= 0) return;
    ++out.gaps;
    if (double(gap) > long_ticks) ++out.long_gaps;
    out.longest = (std::max)(out.longest, double(gap));
    bool untimed = false, waits = next.waits;
    for (const Submit& s : between) {
        untimed |= s.work;
        waits |= s.waits;
    }
    if (untimed) {
        out.untimed += double(gap);
        return;
    }
    std::int64_t at = previous_end;
    const auto charge = [&](std::int64_t until, double& to) {
        until = (std::min)(until, next.start);
        if (until > at) {
            to += double(until - at);
            at = until;
        }
    };
    if (next.taken) charge(next.taken, out.before_taken);
    charge(next.submitted, out.preparing);
    if (next.start > at) (waits ? out.semaphore : out.other) += double(next.start - at);
}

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
// LEONIDA_GPU_PROFILE_TOP=<n>: how many pipelines each report lists, costliest first (default 30). A large n lists
// the cheap ones too, to see whether a small program ran at all.
inline std::size_t top_count() {
    static const std::size_t n = [] {
        const char* v = std::getenv("LEONIDA_GPU_PROFILE_TOP");
        const long long k = v && *v ? std::atoll(v) : 0;
        return k > 0 ? std::size_t(k) : std::size_t(30);
    }();
    return n;
}

enum class Kind : std::uint8_t { start, draw, dispatch, copy, clear, resolve, clamp, mesh_pass, ambient, mesh_draw, mesh_index, mesh_idraw, mesh_draw_ps_alt, other };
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
    case Kind::ambient: return "ambient-pass";
    case Kind::mesh_draw: return "mesh-vertex-draw";
    case Kind::mesh_index: return "mesh-index-pass";
    case Kind::mesh_idraw: return "mesh-indexed-draw";
    case Kind::mesh_draw_ps_alt: return "mesh-vertex-draw-ps-alt";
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
    bool copy = false;  // a copy-queue submission timed on the direct VkQueue (LEONIDA_GPU_PROFILE_COPY)
    std::uint32_t used = 0;
    std::vector<Label> labels;           // labels[i]: the run that starts at timestamp i
    std::vector<std::uint32_t> commands;  // commands[i]: replayed commands charged to run i
    std::int64_t taken = 0;              // cpu_now when the submitting thread began on this submission
    VkQueue vk_queue = VK_NULL_HANDLE;   // where it was submitted, and
    std::uint64_t log = ~0ull;           // its entry in that VkQueue's submission log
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

    // vkGetCalibratedTimestampsKHR (or the EXT alias) of the device whose queues are profiled; null leaves the idle
    // split unavailable.
    void set_calibration(VkDevice device, PFN_vkGetCalibratedTimestampsKHR calibrated) {
        std::lock_guard lock(mutex_);
        if (!calibrated_) {
            calibrated_device_ = device;
            calibrated_ = calibrated;
        }
    }

    // A direct (kind 0) or compute (kind 1) queue's submission went into `vk_queue` at `at` (cpu_now). `pool` is its
    // timestamp pool, null when it has none. The log is kept per VkQueue, as D3D12 queues may share one and a VkQueue
    // runs its submissions in order.
    void submitted(VkQueue vk_queue, int kind, Pool* pool, bool work, bool waits, std::int64_t at) {
        if (!enabled() || !vk_queue) return;
        std::lock_guard lock(mutex_);
        QueueLog& q = log_for_locked(vk_queue, true);
        q.kinds |= kind ? 2u : 1u;
        Submit s;
        s.submitted = at;
        s.work = work;
        s.waits = waits;
        if (pool && pool->in_flight) {
            s.timed = true;
            s.taken = pool->taken;
            pool->vk_queue = vk_queue;
            pool->log = q.first + q.entries.size();
        }
        append_locked(q, s);
    }

    // Any other submission into a VkQueue that a profiled queue uses (present, an image upload, a sparse bind): no
    // timestamps, so the gap it falls in is charged to untimed work when it carries any.
    // call_ticks, gate_ticks: what the call cost the submitting thread (SiteTable); tag: the site, 0 for the thread's
    // ForeignTag.
    void foreign(VkQueue vk_queue, bool work, std::int64_t call_ticks = 0, std::int64_t gate_ticks = 0, char tag = 0) {
        if (!enabled() || !vk_queue) return;
        std::lock_guard lock(mutex_);
        QueueLog* q = &log_for_locked(vk_queue, false);
        if (!q->handle) return;  // not a queue the profile times
        Submit s;
        s.submitted = cpu_now();
        s.work = work;
        s.tag = tag ? tag : foreign_tag();
        sites_.add(s.tag, work, call_ticks, gate_ticks);
        append_locked(*q, s);
    }
    // A call that is not a submission into the queue (vkQueuePresentKHR): counted and timed under its site.
    void note_call(char tag, std::int64_t call_ticks) {
        if (!enabled()) return;
        std::lock_guard lock(mutex_);
        sites_.add(tag, false, call_ticks, 0);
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
        found->copy = false;
        found->used = 0;
        found->labels.clear();
        found->commands.clear();
        found->taken = 0;
        found->log = ~0ull;
        return found;
    }

    // `taken`: cpu_now when the submitting thread began on this submission.
    void begin(Pool* p, VkCommandBuffer cb, std::int64_t taken = 0) {
        p->taken = taken;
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
                if (Submit* s = entry_locked(p)) {  // its times are lost: the gap around it is untimed
                    s->timed = false;
                    s->harvested = true;
                }
                p.in_flight = false;
                continue;
            }
            if (!data[2 * (p.used - 1) + 1]) continue;  // the last timestamp is not in yet
            const std::uint64_t first = data[0] & mask, last = data[2 * (p.used - 1)] & mask;
            busy_ns_[p.queue] += double((last - first) & mask) * fn_.period_ns;
            if (p.copy) {
                copy_ns_ += double((last - first) & mask) * fn_.period_ns;
                ++copy_subs_;
            }
            ++submissions_[p.queue];
            if (Submit* s = entry_locked(p)) {
                if (data[1] && (calibration_ || calibrate_locked())) {
                    s->start = to_cpu_locked(first);
                    s->end = to_cpu_locked(last);
                } else {
                    s->timed = false;  // no clock to place it on
                }
                s->harvested = true;
            }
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

    // The idle split's state for one VkQueue: the submissions not yet charged, in submission order, numbered from first.
    struct QueueLog {
        VkQueue handle = VK_NULL_HANDLE;
        unsigned kinds = 0;  // 1: a direct queue submits here, 2: a compute queue
        std::deque<Submit> entries;
        std::uint64_t first = 0;
        std::vector<Submit> between;  // untimed submissions since the last timed one
        std::int64_t last_end = 0;    // the last timed submission's end (0: none yet)
        double busy = 0;              // timed submissions' first to last timestamp, as charged since the last report
        IdleSplit idle;
    };

    // The log of `vk_queue`; with `add`, made if new; otherwise an empty one (null handle) when there is none.
    QueueLog& log_for_locked(VkQueue vk_queue, bool add) {
        for (QueueLog& q : logs_)
            if (q.handle == vk_queue) return q;
        if (!add) return none_;
        logs_.emplace_back().handle = vk_queue;
        return logs_.back();
    }
    void append_locked(QueueLog& q, const Submit& s) {
        q.entries.push_back(s);
        // A timed entry whose results never come in would hold the log: past this many, it is dropped as untimed.
        while (q.entries.size() > 65536) {
            Submit& front = q.entries.front();
            if (front.timed && !front.harvested) front.timed = false;
            drain_front_locked(q);
        }
    }
    Submit* entry_locked(const Pool& p) {
        if (!p.vk_queue) return nullptr;
        QueueLog& q = log_for_locked(p.vk_queue, false);
        if (!q.handle || p.log < q.first || p.log - q.first >= q.entries.size()) return nullptr;
        return &q.entries[std::size_t(p.log - q.first)];
    }

    // One (GPU, CPU) pair from calibrated timestamps; false without the function or when the call fails.
    bool calibrate_locked() {
        if (!calibrated_) return false;
        VkCalibratedTimestampInfoKHR domains[2]{{VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR},
                                                {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR}};
        domains[0].timeDomain = VK_TIME_DOMAIN_DEVICE_KHR;
        domains[1].timeDomain = cpu_time_domain();
        std::uint64_t stamps[2]{}, deviation = 0;
        if (calibrated_(calibrated_device_, 2, domains, stamps, &deviation) != VK_SUCCESS) return false;
        calibration_gpu_ = stamps[0];
        calibration_cpu_ = std::int64_t(stamps[1]);
        calibration_ = true;
        return true;
    }
    std::int64_t to_cpu_locked(std::uint64_t gpu) const {
        const double ms = double(std::int64_t(gpu - calibration_gpu_)) * fn_.period_ns / 1e6;
        return calibration_cpu_ + std::int64_t(ms * cpu_ticks_per_ms());
    }

    std::size_t queue_number(const QueueLog& q) const {
        for (std::size_t n = 0; n < logs_.size(); ++n)
            if (&logs_[n] == &q) return n;
        return 0;
    }
    // Charges the front entry of `q` (taken out) to the queue's idle split.
    void drain_front_locked(QueueLog& q) {
        const Submit s = q.entries.front();
        q.entries.pop_front();
        ++q.first;
        if (!s.timed) {
            if (q.between.size() < 4096) q.between.push_back(s);
            else {
                q.between.back().work |= s.work;
                q.between.back().waits |= s.waits;
            }
            return;
        }
        if (q.last_end) {
            IdleSplit one;
            split_gap(q.last_end, q.between, s, cpu_ticks_per_ms(), one);
            q.idle.add(one);
            const double per_ms = cpu_ticks_per_ms();
            static std::uint64_t logged = 0;
            if (gap_log_ms() > 0 && one.total() / per_ms >= gap_log_ms() && logged < 400000) {
                ++logged;
                unsigned tags[3] = {0, 0, 0};  // present, other foreign, own without timestamps: the untimed work in the gap
                for (const Submit& b : q.between)
                    if (b.work) ++tags[b.tag == 'P' ? 0 : b.tag == 'N' ? 2 : 1];
                // When the submitting thread began on the submission that ended the gap, from the gap's start (negative: before it).
                const double taken_at = s.taken ? double(s.taken - q.last_end) / per_ms : -1e9;
#ifdef _WIN32
                static const double origin = submit_phases::process_age() * 1000.0 - double(cpu_now()) / per_ms;
                const double at = double(q.last_end) / per_ms + origin;
#else
                const double at = double(q.last_end) / per_ms;
#endif
                std::fprintf(stderr,
                             "[rt] gpu gap: t=%.1f ms queue %zu %.2f ms (before taken %.2f, preparing %.2f, semaphore %.2f, "
                             "untimed %.2f, other %.2f) between: %u presents %u foreign %u own untimed; next taken +%.2f ms\n",
                             at, queue_number(q), one.total() / per_ms, one.before_taken / per_ms, one.preparing / per_ms,
                             one.semaphore / per_ms, one.untimed / per_ms, one.other / per_ms, tags[0], tags[1], tags[2], taken_at);
            }
        }
        if (s.end > s.start) q.busy += double(s.end - s.start);
        q.last_end = (std::max)(q.last_end, s.end);
        q.between.clear();
    }
    // Charges every entry up to the first timed one whose results are not in yet.
    void drain_locked(QueueLog& q) {
        while (!q.entries.empty() && !(q.entries.front().timed && !q.entries.front().harvested))
            drain_front_locked(q);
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
        // Idle time between timed submissions, by cause (split_gap), for what has been charged so far. Refreshing the
        // calibration here keeps drift between the two clocks small.
        if (calibrated_) {
            const double per_ms = cpu_ticks_per_ms();
            for (std::size_t n = 0; n < logs_.size(); ++n) {
                QueueLog& q = logs_[n];
                drain_locked(q);
                const IdleSplit& i = q.idle;
                const char* kinds = q.kinds == 3 ? "direct+compute" : q.kinds == 2 ? "compute" : "direct";
                std::fprintf(stderr,
                             "[rt] gpu profile idle: VkQueue %zu (%s) busy %.1f ms, %.1f ms between timed "
                             "submissions: before the submitting thread took the next %.1f, preparing it %.1f, "
                             "waiting on a semaphore %.1f, untimed submissions %.1f, other %.1f; %llu gaps, %llu over "
                             "1 ms, longest %.2f ms\n",
                             n, kinds, q.busy / per_ms, i.total() / per_ms, i.before_taken / per_ms,
                             i.preparing / per_ms, i.semaphore / per_ms, i.untimed / per_ms, i.other / per_ms,
                             (unsigned long long)i.gaps, (unsigned long long)i.long_gaps, i.longest / per_ms);
                q.idle = {};
                q.busy = 0;
            }
            calibrate_locked();
        } else {
            std::fprintf(stderr, "[rt] gpu profile idle: n/a (no calibrated timestamps)\n");
        }
        if (const std::string text = sites_.text(cpu_ticks_per_ms()); !text.empty())
            std::fprintf(stderr, "[rt] gpu profile foreign submissions and queue calls: %s\n", text.c_str());
        sites_.clear();
        if (const std::string batch = upload_batch::report_text(); !batch.empty())
            std::fprintf(stderr, "[rt] gpu profile upload batching (LEONIDA_UPLOAD_BATCH): %s\n", batch.c_str());
        if (const std::uint64_t deferred = upload_wait::deferred_count().load(); deferred)
            std::fprintf(stderr, "[rt] gpu profile upload waits (LEONIDA_UPLOAD_MERGE_WAITS): %llu deferred, %llu sent with a later "
                                 "submission, %llu sent on their own so far\n",
                         (unsigned long long)deferred, (unsigned long long)upload_wait::merged_count().load(),
                         (unsigned long long)upload_wait::separate_count().load());
        for (int q = 0; q < 2; ++q)
            for (const auto& [kind, t] : by_kind[q])
                std::fprintf(stderr, "[rt] gpu profile kind: %s %-16s %9.1f ms %8llu runs %9llu commands\n",
                             q ? "compute" : "direct ", kind_name(kind), t.ns / 1e6, (unsigned long long)t.runs,
                             (unsigned long long)t.commands);
        sload_range_log::dump();
        const std::size_t top = std::min<std::size_t>(rows.size(), top_count());
        for (std::size_t i = 0; i < top; ++i) {
            const auto& [k, t] = rows[i];
            std::fprintf(stderr, "[rt] gpu profile top: %s %-15s %9.1f ms %7llu runs %8llu cmds %8.3f ms/run  %s%s%s\n",
                         std::get<0>(k) ? "compute" : "direct ", kind_name(std::get<1>(k)), t.ns / 1e6,
                         (unsigned long long)t.runs, (unsigned long long)t.commands,
                         t.runs ? t.ns / 1e6 / double(t.runs) : 0.0, std::get<2>(k) ? std::get<2>(k) : "-",
                         std::get<3>(k) ? " + " : "", std::get<3>(k) ? std::get<3>(k) : "");
        }
        if (copy_subs_) std::fprintf(stderr, "[rt] gpu profile copy: %llu copy-queue submissions busy %.1f ms (%.1f ms each), included in direct busy\n", (unsigned long long)copy_subs_, copy_ns_ / 1e6, copy_ns_ / 1e6 / double(copy_subs_));
        copy_ns_ = 0;
        copy_subs_ = 0;
        std::fflush(stderr);
        totals_.clear();
        busy_ns_[0] = busy_ns_[1] = 0;
        submissions_[0] = submissions_[1] = 0;
        dropped_ = 0;
    }

    std::mutex mutex_;
    SiteTable sites_;  // mutex_
    Functions fn_;
    std::vector<std::unique_ptr<Pool>> pools_;
    std::map<Key, Totals> totals_;
    double busy_ns_[2]{};
    double copy_ns_ = 0;
    std::uint64_t copy_subs_ = 0;
    std::uint64_t submissions_[2]{};
    std::uint64_t dropped_ = 0;
    std::chrono::steady_clock::time_point last_report_{};
    std::deque<QueueLog> logs_;  // a deque: references stay valid as logs are added
    QueueLog none_;              // what log_for_locked answers for a VkQueue without a log
    VkDevice calibrated_device_ = VK_NULL_HANDLE;
    PFN_vkGetCalibratedTimestampsKHR calibrated_ = nullptr;
    bool calibration_ = false;
    std::uint64_t calibration_gpu_ = 0;
    std::int64_t calibration_cpu_ = 0;
};

}  // namespace leonida::gpu_profile
