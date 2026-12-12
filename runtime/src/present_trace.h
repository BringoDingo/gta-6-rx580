// LOCAL DIAGNOSTIC (LEONIDA_PRESENT_TRACE=1): which image a frame was drawn into and which image the present copied.
// The replay notes every colour attachment of a draw; the present notes its source and prints the images the frame's
// draws went into (latest writer first) next to the image it presents, then starts the next frame's tally. A present
// whose image was not drawn into since the last present, or a frame drawn into an image that is not presented, shows
// here. No title data: ids and handles only.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <mutex>
#include <vector>

namespace leonida::present_trace {

inline bool enabled() {
    static const bool on = [] {
        const char* v = std::getenv("LEONIDA_PRESENT_TRACE");
        return v && *v && *v != '0';
    }();
    return on;
}

// Milliseconds since the first call: one clock for the present, frame-event and page lines of a trace.
inline double now_ms() {
    static const auto epoch = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - epoch).count();
}

struct Entry {
    std::uint64_t id = 0, image = 0, draws = 0, last = 0;
    std::uint32_t width = 0, height = 0;
    int format = 0;
};

struct State {
    std::mutex mutex;
    std::vector<Entry> entries;  // images drawn into since the last present
    std::uint64_t sequence = 0, presents = 0;
};
inline State& state() {
    static State* s = new State;  // never destroyed: draws can come from any thread late in the exit
    return *s;
}

inline void note_draw(std::uint64_t id, std::uint64_t image, std::uint32_t width, std::uint32_t height, int format) {
    State& s = state();
    std::lock_guard lock(s.mutex);
    const std::uint64_t seq = ++s.sequence;
    for (Entry& e : s.entries)
        if (e.image == image && e.id == id) {
            ++e.draws;
            e.last = seq;
            return;
        }
    s.entries.push_back({id, image, 1, seq, width, height, format});
}

// Records go into a ring in memory (kind, time, four words), with no output: dump() prints the last few seconds when
// the repeat detector fires. Kinds: 1 frame event (a event, b token, c asked at us, d HRESULT), 2 PresentX (a call, b
// token, c planes), 3 present (a number, b source id, c image, d draws into it since the last present), 4 submission
// (a number, b KiB the title wrote, c written pieces, d descriptor slots changed), 5 written piece (a address, b
// bytes, c cause), 6 acquire (a present, b image, c fence wait us, d acquire us), 7 submit and present (a present, b
// image, c us in submit+present, d present result).
struct Rec {
    double t = 0;
    std::uint64_t kind = 0, a = 0, b = 0, c = 0, d = 0;
};
inline constexpr std::size_t kRing = 1u << 15;
inline Rec* ring() {
    static Rec* r = new Rec[kRing]();
    return r;
}
inline std::atomic<std::uint64_t>& ring_head() {
    static std::atomic<std::uint64_t> h{0};
    return h;
}
inline void rec(std::uint64_t kind, std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d) {
    if (!enabled()) return;
    const std::uint64_t i = ring_head().fetch_add(1, std::memory_order_relaxed);
    ring()[i & (kRing - 1)] = Rec{now_ms(), kind, a, b, c, d};
}

// Prints the records of the last `window_ms`, oldest first, at most `limit` dumps in a run.
inline void dump(const char* why, double window_ms, unsigned limit = 10) {
    if (!enabled()) return;
    static std::atomic<unsigned> dumps{0};
    static std::mutex dump_mutex;
    std::lock_guard lock(dump_mutex);
    if (dumps.load() >= limit) return;
    const unsigned number = ++dumps;
    const std::uint64_t head = ring_head().load();
    const std::uint64_t first = head > kRing ? head - kRing : 0;
    const double now = now_ms();
    std::fprintf(stderr, "[rt] trace-dump %u (%s) at %.2f ms, the last %.0f ms:\n", number, why, now, window_ms);
    double previous_present = 0;
    for (std::uint64_t i = first; i < head; ++i) {
        const Rec r = ring()[i & (kRing - 1)];
        if (r.t < now - window_ms) continue;
        const auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
        switch (r.kind) {
            case 1:
                std::fprintf(stderr, "  %.2f event %llu: asked %.2f, returned (waited %.2f), token 0x%llx, hr 0x%08llx\n", r.t,
                             u(r.a), double(r.c) / 1000.0, r.t - double(r.c) / 1000.0, u(r.b), u(r.d));
                break;
            case 2:
                std::fprintf(stderr, "  %.2f PresentX call %llu token 0x%llx planes %llu (%.2f ms after the last)\n", r.t,
                             u(r.a), u(r.b), u(r.c), previous_present ? r.t - previous_present : 0.0);
                previous_present = r.t;
                break;
            case 3:
                std::fprintf(stderr, "  %.2f present %llu source id 0x%llx image 0x%llx, draws into it %llu\n", r.t, u(r.a),
                             u(r.b), u(r.c), u(r.d));
                break;
            case 4:
                std::fprintf(stderr, "  %.2f submission %llu: title wrote %llu KiB in %llu pieces, %llu descriptor slots changed\n",
                             r.t, u(r.a), u(r.b), u(r.c), u(r.d));
                break;
            case 5:
                std::fprintf(stderr, "  %.2f   piece 0x%llx+%llu (cause %llu)\n", r.t, u(r.a), u(r.b), u(r.c));
                break;
            case 6:
                std::fprintf(stderr, "  %.2f acquire for present %llu: image %llu, %llu us since the fence wait began, acquire %llu us\n", r.t,
                             u(r.a), u(r.b), u(r.c), u(r.d));
                break;
            case 7:
                std::fprintf(stderr, "  %.2f submit+present %llu: image %llu, %llu us, result %lld\n", r.t, u(r.a), u(r.b),
                             u(r.c), static_cast<long long>(r.d));
                break;
            default: break;
        }
    }
    std::fprintf(stderr, "[rt] trace-dump %u ends\n", number);
}

// The present's source: records it, then starts the next frame's tally. Returns how many draws went into the presented
// image since the last present.
inline std::uint64_t note_present(std::uint64_t number, std::uint64_t source_id, std::uint64_t image, std::uint32_t width,
                                  std::uint32_t height, int format) {
    (void)width, (void)height, (void)format;
    State& s = state();
    std::lock_guard lock(s.mutex);
    ++s.presents;
    std::uint64_t into = 0;
    for (const Entry& e : s.entries)
        if (e.image == image) into += e.draws;
    rec(3, number, source_id, image, into);
    s.entries.clear();
    return into;
}

}  // namespace leonida::present_trace
