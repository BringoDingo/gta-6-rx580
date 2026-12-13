#pragma once
// LEONIDA_MEM_TRACE=1 (diagnostic, off by default): what happened to the memory a stuck title texture sits in. Three
// records, all without allocation after the first use (a write-fault handler reports changes):
//   - every change of the title's memory map (src/title_page_watch.h changed(): a commit, decommit, protection change,
//     remap), with the source line of the caller, the range and the time;
//   - every DirectStorage request that wrote a destination given as an address range;
//   - every physical page a DirectStorage request wrote (destinations given as page lists), with a count and the first
//     and last time. shims/xmem.cpp describe_pages() joins them to the pages mapped at an address range.
// The stale-texture list (LEONIDA_TEXTURE_STALE_LOG) prints, for each texture, what the records say about the mips it
// is still waiting for.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>

namespace leonida::mem_trace {

inline bool enabled() {
    static const bool on = [] {
        char value[2]{};
        return GetEnvironmentVariableA("LEONIDA_MEM_TRACE", value, sizeof value) == 1 && value[0] == '1';
    }();
    return on;
}

enum Kind : std::uint32_t { change = 1, ds_range = 2 };
struct Event {
    std::uint64_t ms;  // GetTickCount64
    std::uint64_t from, to;
    std::uint32_t line;  // the caller's source line (changes)
    std::uint32_t kind;
};
constexpr std::uint64_t kCapacity = 1u << 21;

inline Event* buffer() {
    static Event* b = enabled() ? static_cast<Event*>(VirtualAlloc(nullptr, kCapacity * sizeof(Event), MEM_RESERVE | MEM_COMMIT,
                                                                   PAGE_READWRITE))
                                : nullptr;
    return b;
}
inline std::atomic<std::uint64_t> g_next{0};
inline std::atomic<std::uint64_t> g_dropped{0};

inline void note(Kind kind, std::uint64_t from, std::uint64_t to, std::uint32_t line = 0) {
    Event* b = buffer();
    if (!b) return;
    const std::uint64_t i = g_next.fetch_add(1, std::memory_order_relaxed);
    if (i >= kCapacity) {
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    b[i] = {GetTickCount64(), from, to, line, kind};
}

struct PageWrite {
    std::uint32_t count = 0;
    std::uint64_t first_ms = 0, last_ms = 0;
};
inline std::mutex& page_mutex() {
    static std::mutex* m = new std::mutex;
    return *m;
}
inline std::unordered_map<std::uint64_t, PageWrite>& page_writes() {
    static auto* m = new std::unordered_map<std::uint64_t, PageWrite>;
    return *m;
}
inline void note_page_writes(const std::uint64_t* pages, std::size_t count) {
    if (!enabled()) return;
    const std::uint64_t now = GetTickCount64();
    std::lock_guard lock(page_mutex());
    for (std::size_t i = 0; i < count; ++i) {
        PageWrite& w = page_writes()[pages[i]];
        if (!w.count++) w.first_ms = now;
        w.last_ms = now;
    }
}
inline bool page_write(std::uint64_t page, PageWrite& out) {
    std::lock_guard lock(page_mutex());
    const auto it = page_writes().find(page);
    if (it == page_writes().end()) return false;
    out = it->second;
    return true;
}

// What the records hold for [lo, hi): the changes (count, when, the most frequent caller lines) and the range writes.
inline std::string describe(std::uint64_t lo, std::uint64_t hi) {
    Event* b = buffer();
    if (!b || lo >= hi) return "no records";
    const std::uint64_t now = GetTickCount64();
    const std::uint64_t n = std::min<std::uint64_t>(g_next.load(), kCapacity);
    std::uint64_t changes = 0, c_first = ~0ull, c_last = 0, writes = 0, w_first = ~0ull, w_last = 0;
    std::map<std::uint32_t, std::uint32_t> lines;
    for (std::uint64_t i = 0; i < n; ++i) {
        const Event& e = b[i];
        if (e.to <= lo || e.from >= hi) continue;
        if (e.kind == change) {
            ++changes;
            c_first = std::min(c_first, e.ms);
            c_last = std::max(c_last, e.ms);
            if (lines.size() < 64 || lines.count(e.line)) ++lines[e.line];
        } else {
            ++writes;
            w_first = std::min(w_first, e.ms);
            w_last = std::max(w_last, e.ms);
        }
    }
    char text[96];
    std::string out;
    std::snprintf(text, sizeof text, "%llu map changes", static_cast<unsigned long long>(changes));
    out += text;
    if (changes) {
        std::snprintf(text, sizeof text, " (first %.0f s ago, last %.0f s ago; lines", double(now - c_first) / 1000.0,
                      double(now - c_last) / 1000.0);
        out += text;
        std::multimap<std::uint32_t, std::uint32_t, std::greater<>> by_count;
        for (const auto& [line, count] : lines) by_count.emplace(count, line);
        int shown = 0;
        for (const auto& [count, line] : by_count) {
            if (shown++ == 4) break;
            std::snprintf(text, sizeof text, " %u:%u", line, count);
            out += text;
        }
        out += ")";
    }
    std::snprintf(text, sizeof text, ", %llu address-range reads", static_cast<unsigned long long>(writes));
    out += text;
    if (writes) {
        std::snprintf(text, sizeof text, " (first %.0f s ago, last %.0f s ago)", double(now - w_first) / 1000.0,
                      double(now - w_last) / 1000.0);
        out += text;
    }
    if (g_dropped.load()) out += ", records dropped";
    return out;
}

}  // namespace leonida::mem_trace
