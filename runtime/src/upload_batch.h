// LEONIDA_UPLOAD_BATCH (LOCAL speed experiment, off by default): the title image uploads of a submission window share one
// command buffer, one pair of barriers and one timeline signal, instead of one of each per image (shims/d3d12_title_image_upload.h).
//
// This header is the policy only, with no Vulkan in it, so a fake queue can test it. An upload is added to the open window; the
// window is submitted ("flushed") before anything that could observe or disturb what it holds:
//
//   next_submission  any other submission on any queue: the title's next one on the upload queue (it must run after the
//                    uploads), and another queue's (whose wait for the window must be registered first)
//   host_write       a CPU write to an image's texels (it must not be overtaken by an older upload's copy)
//   destroy          an image in the window is being removed (its VkImage must still exist when the window is recorded)
//   staging_reuse    the staging slot of an upload in the window is needed again (its bytes are read when the window runs)
//   rewrite          the same image is uploaded again in the window (two writes of one image keep their order only in
//                    separate windows; the barriers of one window are merged)
//   full             the window holds its most uploads or staged bytes
//   release          shutdown
//
// Everything here runs under the device's submit lock (the callers hold it).
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace leonida::upload_batch {

inline bool enabled() {
    static const bool on = [] {
        const char* v = std::getenv("LEONIDA_UPLOAD_BATCH");
        return v && *v == '1';
    }();
    return on;
}

// What calls into the batcher from the device (VulkanContext::upload_flush): see the flush points above.
enum class Hook : unsigned { submit, host_write, destroy, staging, all };

enum class Reason : unsigned {
    next_submission, host_write, destroy, staging_reuse, rewrite, full, release, count_
};

inline const char* reason_name(Reason r) {
    switch (r) {
        case Reason::next_submission: return "next submission";
        case Reason::host_write: return "host write";
        case Reason::destroy: return "image destroyed";
        case Reason::staging_reuse: return "staging reuse";
        case Reason::rewrite: return "image rewritten";
        case Reason::full: return "window full";
        case Reason::release: return "release";
        default: return "?";
    }
}

struct Upload {
    std::uint64_t image = 0;  // the resource ID
    unsigned slot = 0;        // the staging slot the texels sit in
    std::uint64_t bytes = 0;
    std::uint64_t payload = 0;  // the device's own record of this upload (not used by the policy)
};

struct Stats {
    std::array<std::uint64_t, std::size_t(Reason::count_)> flushes{};
    std::uint64_t windows = 0, uploads = 0, failed = 0;
};

// Process-wide counts for the profile report (the Batcher's own Stats are per instance, for tests).
struct Counters {
    std::array<std::atomic<std::uint64_t>, std::size_t(Reason::count_)> flushes{};
    std::atomic<std::uint64_t> windows{0}, uploads{0}, failed{0};
};
inline Counters& counters() {
    static Counters c;
    return c;
}
inline std::string report_text() {
    auto& c = counters();
    const auto windows = c.windows.load();
    if (!windows) return {};
    char buf[512];
    std::snprintf(buf, sizeof buf, "%llu windows for %llu uploads (%.1f each), %llu failed; flushed by:",
                  (unsigned long long)windows, (unsigned long long)c.uploads.load(),
                  double(c.uploads.load()) / double(windows), (unsigned long long)c.failed.load());
    std::string out = buf;
    for (unsigned i = 0; i < unsigned(Reason::count_); ++i)
        if (const auto n = c.flushes[i].load()) {
            std::snprintf(buf, sizeof buf, " %s %llu;", reason_name(Reason(i)), (unsigned long long)n);
            out += buf;
        }
    return out;
}

// Host: `bool submit_window(const std::vector<Upload>&, std::uint64_t value)` records and submits the window, signalling
// `value`, and registers the other queues' waits for it. It may call the device's queue_submit, which calls before_submit()
// again: that nested call does nothing.
template<class Host>
class Batcher {
public:
    Batcher(Host& host, unsigned max_uploads, std::uint64_t max_bytes, std::uint64_t first_value = 0)
        : host_(host), max_uploads_(max_uploads ? max_uploads : 1), max_bytes_(max_bytes), value_(first_value) {}

    // Adds an upload. False when a flush it needed (or the one it triggered) failed.
    bool add(const Upload& u) {
        if (open_ && contains_image(u.image) && !flush(Reason::rewrite)) return false;
        if (open_ && contains_slot(u.slot) && !flush(Reason::staging_reuse)) return false;
        if (!open_) {
            open_ = true;
            open_value_ = ++value_;
        }
        window_.push_back(u);
        bytes_ += u.bytes;
        if (window_.size() >= max_uploads_ || bytes_ >= max_bytes_) return flush(Reason::full);
        return true;
    }

    bool flush(Reason why) {
        if (!open_ || flushing_) return true;
        flushing_ = true;
        const bool ok = host_.submit_window(window_, open_value_);
        ++stats_.flushes[std::size_t(why)];
        ++stats_.windows;
        stats_.uploads += window_.size();
        if (!ok) ++stats_.failed;
        auto& g = counters();
        g.flushes[std::size_t(why)].fetch_add(1, std::memory_order_relaxed);
        g.windows.fetch_add(1, std::memory_order_relaxed);
        g.uploads.fetch_add(window_.size(), std::memory_order_relaxed);
        if (!ok) g.failed.fetch_add(1, std::memory_order_relaxed);
        window_.clear();
        bytes_ = 0;
        open_ = false;
        flushing_ = false;
        return ok;
    }

    // The hooks of the flush points. Cheap when nothing is open.
    bool before_submit() { return !open_ || flushing_ || flush(Reason::next_submission); }
    bool before_host_write() { return !open_ || flush(Reason::host_write); }
    bool before_destroy(std::uint64_t image) { return !(open_ && contains_image(image)) || flush(Reason::destroy); }
    bool before_staging_reuse(unsigned slot) { return !(open_ && contains_slot(slot)) || flush(Reason::staging_reuse); }
    bool release() { return flush(Reason::release); }

    bool open() const { return open_; }
    std::uint64_t open_value() const { return open_ ? open_value_ : 0; }
    std::uint64_t last_value() const { return value_; }
    std::size_t size() const { return window_.size(); }
    const Stats& stats() const { return stats_; }

private:
    bool contains_image(std::uint64_t image) const {
        return std::any_of(window_.begin(), window_.end(), [&](const Upload& u) { return u.image == image; });
    }
    bool contains_slot(unsigned slot) const {
        return std::any_of(window_.begin(), window_.end(), [&](const Upload& u) { return u.slot == slot; });
    }

    Host& host_;
    unsigned max_uploads_;
    std::uint64_t max_bytes_;
    std::uint64_t value_;  // the last timeline value handed out
    std::uint64_t open_value_ = 0;
    std::uint64_t bytes_ = 0;
    bool open_ = false;
    bool flushing_ = false;
    std::vector<Upload> window_;
    Stats stats_;
};

}  // namespace leonida::upload_batch
