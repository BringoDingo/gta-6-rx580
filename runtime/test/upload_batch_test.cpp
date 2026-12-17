// src/upload_batch.h with a fake device: every flush point, and the submission counts. CPU only, no game data.
// The fake device mirrors VulkanContext::queue_submit: the batcher's hook runs first, then a deferred upload wait for the
// queue (src/upload_wait_merge.h) is added to the submission.
#include "../src/upload_batch.h"
#include "../src/upload_wait_merge.h"

#include <cstdio>
#include <string>

#define EXPECT(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

namespace ub = leonida::upload_batch;
namespace uw = leonida::upload_wait;

struct Submission {
    int queue;
    std::string what;
    std::uint64_t signals = 0;
    std::uint64_t waits = 0;
    unsigned uploads = 0;
};

constexpr int kMain = 1, kCompute = 2, kCopy = 3;
const VkSemaphore kSem = reinterpret_cast<VkSemaphore>(std::uintptr_t(0x10));
VkQueue vq(int q) { return reinterpret_cast<VkQueue>(std::uintptr_t(q)); }

struct Fake;
struct Host {
    Fake* fake;
    bool fail = false;
    bool submit_window(const std::vector<ub::Upload>& w, std::uint64_t value);
};

struct Fake {
    std::vector<Submission> log;
    uw::Table waits;
    Host host{this};
    ub::Batcher<Host> batcher;
    bool merge;
    Fake(unsigned max_uploads, std::uint64_t max_bytes, bool merge_waits = true)
        : batcher(host, max_uploads, max_bytes), merge(merge_waits) {}

    // VulkanContext::queue_submit
    void queue_submit(int queue, const char* what) {
        batcher.before_submit();
        Submission s{queue, what};
        uw::Pending p;
        if (waits.take(vq(queue), p)) s.waits = p.value;
        log.push_back(s);
    }
    std::vector<const Submission*> on(int queue) const {
        std::vector<const Submission*> out;
        for (const auto& s : log) if (s.queue == queue) out.push_back(&s);
        return out;
    }
    unsigned count(const char* what) const {
        unsigned n = 0;
        for (const auto& s : log) n += s.what == what;
        return n;
    }
};

bool Host::submit_window(const std::vector<ub::Upload>& w, std::uint64_t value) {
    if (fail) return false;
    Submission s{kMain, "batch", value, 0, unsigned(w.size())};
    fake->queue_submit(kMain, "batch");  // goes through the hook: the nested call must do nothing
    fake->log.back().signals = value;
    fake->log.back().uploads = unsigned(w.size());
    for (int q : {kCompute, kCopy}) {
        if (fake->merge && fake->waits.defer(vq(q), kSem, value)) continue;
        fake->queue_submit(q, "empty wait");
        fake->log.back().waits = value;
    }
    (void)s;
    return true;
}

int main() {
    // The settings: merging on by default, narrow barrier and batching off.
    EXPECT(uw::merge_enabled() && !uw::narrow_enabled() && !ub::enabled());

    {  // 250 uploads, a window of 32: 8 windows instead of 250 transfers plus 500 waits.
        Fake f(32, 1u << 30);
        for (unsigned i = 0; i < 250; ++i) EXPECT(f.batcher.add({i + 1, i % 64, 1000}));
        EXPECT(f.batcher.flush(ub::Reason::release));
        EXPECT(f.count("batch") == 8 && f.count("empty wait") == 0);
        EXPECT(f.batcher.stats().uploads == 250 && f.batcher.stats().windows == 8);
        EXPECT(f.batcher.stats().flushes[std::size_t(ub::Reason::full)] == 7);
        std::uint64_t v = 0;
        for (const auto* s : f.on(kMain)) { EXPECT(s->signals > v); v = s->signals; }  // values rise in submission order
        // Without merging the same uploads send one empty wait per window and queue.
        Fake g(32, 1u << 30, false);
        for (unsigned i = 0; i < 250; ++i) g.batcher.add({i + 1, i % 64, 1000});
        g.batcher.release();
        EXPECT(g.count("batch") == 8 && g.count("empty wait") == 16);
    }
    {  // Flush point: before the title's next submission on the upload queue.
        Fake f(32, 1u << 30);
        f.batcher.add({1, 0, 10});
        f.batcher.add({2, 1, 10});
        EXPECT(f.log.empty() && f.batcher.open());
        f.queue_submit(kMain, "title draw");
        EXPECT(f.log.size() == 2 && f.log[0].what == "batch" && f.log[0].uploads == 2 && f.log[1].what == "title draw");
        EXPECT(!f.batcher.open());
        EXPECT(f.batcher.stats().flushes[std::size_t(ub::Reason::next_submission)] == 1);
        f.queue_submit(kMain, "title draw 2");  // nothing open: no empty batch
        EXPECT(f.count("batch") == 1);
    }
    {  // Flush point: before another queue waits. The window is submitted first, and that queue's submission carries a wait
       // for its value; a later submission on it carries none.
        Fake f(32, 1u << 30);
        f.batcher.add({1, 0, 10});
        f.queue_submit(kCompute, "compute dispatch");
        EXPECT(f.log.size() == 2 && f.log[0].what == "batch" && f.log[1].what == "compute dispatch");
        EXPECT(f.log[0].signals == 1 && f.log[1].waits == 1);
        f.queue_submit(kCompute, "compute dispatch 2");
        EXPECT(f.log.back().waits == 0);
        // The copy queue's wait is still pending and rides on its next submission.
        f.queue_submit(kCopy, "copy");
        EXPECT(f.log.back().waits == 1);
        // A second window's wait covers both values (the table keeps the highest).
        f.batcher.add({2, 0, 10});
        f.batcher.flush(ub::Reason::release);
        f.batcher.add({3, 1, 10});
        f.batcher.flush(ub::Reason::release);
        f.queue_submit(kCompute, "compute dispatch 3");
        EXPECT(f.log.back().waits == 3);
    }
    {  // Flush point: an image in the window is destroyed. Another image's destruction does not flush.
        Fake f(32, 1u << 30);
        f.batcher.add({10, 0, 10});
        f.batcher.add({11, 1, 10});
        EXPECT(f.batcher.before_destroy(99) && f.log.empty() && f.batcher.open());
        EXPECT(f.batcher.before_destroy(11));
        EXPECT(f.log.size() == 1 && f.log[0].what == "batch" && !f.batcher.open());
        EXPECT(f.batcher.stats().flushes[std::size_t(ub::Reason::destroy)] == 1);
    }
    {  // Flush point: the same image is uploaded again. The two writes land in separate windows, in order.
        Fake f(32, 1u << 30);
        f.batcher.add({1, 0, 10});
        f.batcher.add({2, 1, 10});
        f.batcher.add({1, 2, 10});
        EXPECT(f.count("batch") == 1 && f.log[0].uploads == 2 && f.batcher.size() == 1);
        EXPECT(f.batcher.stats().flushes[std::size_t(ub::Reason::rewrite)] == 1);
        f.queue_submit(kMain, "title draw");
        EXPECT(f.count("batch") == 2 && f.log[1].signals == 2 && f.log[2].what == "title draw");
    }
    {  // Flush point: a staging slot is needed again while its upload is in the window.
        Fake f(32, 1u << 30);
        f.batcher.add({1, 5, 10});
        EXPECT(f.batcher.before_staging_reuse(6) && f.log.empty());
        EXPECT(f.batcher.before_staging_reuse(5) && f.count("batch") == 1);
        // And add() itself flushes when the new upload's slot is in the window.
        f.batcher.add({2, 7, 10});
        f.batcher.add({3, 7, 10});
        EXPECT(f.count("batch") == 2 && f.batcher.size() == 1);
        EXPECT(f.batcher.stats().flushes[std::size_t(ub::Reason::staging_reuse)] == 2);
    }
    {  // Flush point: a CPU write to texels.
        Fake f(32, 1u << 30);
        EXPECT(f.batcher.before_host_write() && f.log.empty());  // nothing open: nothing submitted
        f.batcher.add({1, 0, 10});
        EXPECT(f.batcher.before_host_write() && f.count("batch") == 1);
    }
    {  // The window flushes at its byte limit as well as its upload limit.
        Fake f(100, 5000);
        f.batcher.add({1, 0, 2000});
        f.batcher.add({2, 1, 2000});
        EXPECT(f.log.empty());
        f.batcher.add({3, 2, 2000});
        EXPECT(f.count("batch") == 1 && f.log[0].uploads == 3);
        EXPECT(f.batcher.stats().flushes[std::size_t(ub::Reason::full)] == 1);
    }
    {  // The batch's own submission goes through queue_submit and its hook: no recursion, one submission.
        Fake f(32, 1u << 30);
        f.batcher.add({1, 0, 10});
        EXPECT(f.batcher.flush(ub::Reason::release));
        EXPECT(f.count("batch") == 1);
        EXPECT(f.batcher.flush(ub::Reason::release) && f.count("batch") == 1);  // twice: still one
    }
    {  // A failed window is reported, drops its uploads and leaves the batcher usable.
        Fake f(32, 1u << 30);
        f.host.fail = true;
        f.batcher.add({1, 0, 10});
        EXPECT(!f.batcher.flush(ub::Reason::release));
        EXPECT(!f.batcher.open() && f.batcher.size() == 0 && f.batcher.stats().failed == 1);
        f.host.fail = false;
        EXPECT(f.batcher.add({2, 0, 10}) && f.batcher.flush(ub::Reason::release));
        EXPECT(f.count("batch") == 1 && f.log[0].signals == 2);  // the failed window's value is never reused
    }
    {  // The window's value is the one open_value() names, so a staging slot can wait for exactly it.
        Fake f(32, 1u << 30);
        EXPECT(f.batcher.open_value() == 0);
        f.batcher.add({1, 0, 10});
        EXPECT(f.batcher.open_value() == 1 && f.batcher.last_value() == 1);
        f.batcher.flush(ub::Reason::release);
        EXPECT(f.batcher.open_value() == 0 && f.batcher.last_value() == 1);
    }
    std::printf("upload_batch: ok\n");
    return 0;
}
