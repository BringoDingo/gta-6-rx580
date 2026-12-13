#pragma once
// LEONIDA_READ_STATS=<seconds> (diagnostic; unset or 0: off, and free): how long the title's reads from disk take, per
// window of that many seconds, in the log: for DirectStorage requests (the disk read of one request, dstorage.cpp) and
// ReadFile calls (the call, which for an overlapped read is only the time to queue it): the count, the megabytes, the
// median, the 95th percentile and the slowest. A window with no reads is logged too, so a stall of the title's streaming
// shows as zeros and a slow disk as long times.

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rt::read_stats {

enum Kind { direct_storage = 0, read_file = 1, kinds = 2 };

struct Window {
    std::mutex mutex;
    std::vector<std::uint32_t> micros[kinds];
    std::uint64_t bytes[kinds] = {};
};

inline unsigned seconds() {
    static const unsigned n = [] {
        char text[16] = {};
        DWORD length = GetEnvironmentVariableA("LEONIDA_READ_STATS", text, sizeof text);
        return length && length < sizeof text ? unsigned(std::strtoul(text, nullptr, 10)) : 0u;
    }();
    return n;
}

inline Window& window() {
    static Window* w = new Window;  // never destroyed: the reporter thread outlives static destruction
    return *w;
}

// Lines of state written with each window (the DirectStorage queues' backlog, the memory the title is told): a source
// adds a function that returns its line, and removes it with the number it got.
struct Gauges {
    std::mutex mutex;
    std::map<int, std::function<std::string()>> sources;
    int next = 1;
};
inline Gauges& gauges() {
    static Gauges* g = new Gauges;
    return *g;
}
inline int add_gauge(std::function<std::string()> source) {
    std::lock_guard lock(gauges().mutex);
    gauges().sources[gauges().next] = std::move(source);
    return gauges().next++;
}
inline void remove_gauge(int id) {
    std::lock_guard lock(gauges().mutex);
    gauges().sources.erase(id);
}

inline void report(unsigned period) {
    static const char* names[kinds] = {"DirectStorage", "ReadFile"};
    const auto begin = std::chrono::steady_clock::now();
    for (unsigned n = 1;; ++n) {
        std::this_thread::sleep_for(std::chrono::seconds(period));
        std::vector<std::uint32_t> micros[kinds];
        std::uint64_t bytes[kinds];
        {
            std::lock_guard lock(window().mutex);
            for (int k = 0; k < kinds; ++k) {
                micros[k].swap(window().micros[k]);
                bytes[k] = window().bytes[k];
                window().bytes[k] = 0;
            }
        }
        SYSTEMTIME now;
        GetLocalTime(&now);
        for (int k = 0; k < kinds; ++k) {
            auto& v = micros[k];
            std::sort(v.begin(), v.end());
            const auto at = [&](double q) { return v.empty() ? 0.0 : double(v[std::size_t(q * double(v.size() - 1))]) / 1000.0; };
            std::fprintf(stderr,
                         "[rt] reads %02u:%02u:%02u (%llu s in) window %u s, %s: %zu reads, %.1f MB, median %.2f ms, p95 %.2f ms, "
                         "slowest %.2f ms\n",
                         now.wHour, now.wMinute, now.wSecond,
                         static_cast<unsigned long long>(
                             std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - begin).count()),
                         period, names[k], v.size(), double(bytes[k]) / 1048576.0, at(0.5), at(0.95), at(1.0));
        }
        std::vector<std::string> lines;
        {
            std::lock_guard lock(gauges().mutex);
            for (auto& [id, source] : gauges().sources) lines.push_back(source());
        }
        for (const std::string& line : lines) std::fprintf(stderr, "[rt] state %02u:%02u:%02u %s\n", now.wHour, now.wMinute, now.wSecond, line.c_str());
        (void)n;
    }
}

inline void record(Kind kind, std::uint64_t bytes, std::chrono::steady_clock::time_point started) {
    const unsigned period = seconds();
    if (!period) return;
    static std::once_flag once;
    std::call_once(once, [period] { std::thread(report, period).detach(); });
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count();
    std::lock_guard lock(window().mutex);
    window().micros[kind].push_back(std::uint32_t(std::min<long long>(us, 0xFFFFFFFFll)));
    window().bytes[kind] += bytes;
}

inline bool enabled() { return seconds() != 0; }

}  // namespace rt::read_stats
