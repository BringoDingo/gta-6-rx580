#pragma once
// What the runtime is building now, for the dev overlay (dev_overlay.h). Always on: two relaxed atomics a build, and a
// short copy under a lock for the name.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

namespace leonida::dev_status {

struct Builds {
    std::atomic<unsigned> active{0};
    std::atomic<std::uint64_t> done{0};

    std::string last() {
        std::lock_guard lock(mutex_);
        return name_;
    }
    void name(const char* text) {
        std::lock_guard lock(mutex_);
        if (!text) {
            name_[0] = 0;
            return;
        }
        const std::size_t n = std::min(std::strlen(text), sizeof name_ - 1);
        std::memcpy(name_, text, n);
        name_[n] = 0;
    }

private:
    std::mutex mutex_;
    char name_[96]{};
};
inline Builds& builds() {
    static Builds instance;
    return instance;
}

// The compile queue as the shader bar (shader_bar.h) reads it. The queue's owner (PipelineCompiler,
// shims/d3d12_pipeline_compile.h) registers a reader at its first job; null until then.
struct QueueCounts {
    std::uint64_t waiting = 0;   // pipeline builds queued or running (the cache checkpoint is not one)
    std::uint64_t needed = 0;    // of those, the ones a draw or dispatch asked for; the rest are built ahead of use
    std::uint64_t finished = 0;  // jobs the workers have run since the start
};
using QueueReader = QueueCounts (*)();
inline std::atomic<QueueReader>& queue_reader() {
    static std::atomic<QueueReader> reader{nullptr};
    return reader;
}

// One pipeline build, from construction to destruction.
struct Build {
    explicit Build(const char* name) {
        builds().name(name);
        builds().active.fetch_add(1, std::memory_order_relaxed);
    }
    ~Build() {
        builds().active.fetch_sub(1, std::memory_order_relaxed);
        builds().done.fetch_add(1, std::memory_order_relaxed);
    }
    Build(const Build&) = delete;
    Build& operator=(const Build&) = delete;
};

}  // namespace leonida::dev_status
