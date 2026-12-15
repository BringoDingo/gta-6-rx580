#pragma once
// LEONIDA_SAMPLE_GAP diagnostic: what the events a title thread can wait on stand for. The shims note the handles they
// give out or arm (a fence's SetEventOnCompletion event, the swapchain's frame-latency waitable); the thread sampler
// looks a waiting thread's handle up here. Off unless LEONIDA_SAMPLE_GAP=1.
#include <windows.h>

#include <cstdint>
#include <cstdlib>
#include <map>
#include <mutex>

namespace leonida::wait_registry {

struct Entry {
    char kind = '?';  // F: a D3D12 fence's completion event, L: a swapchain's frame-latency waitable, M: a title fence mirror
    const void* object = nullptr;
    std::uint64_t value = 0;  // the fence value the event was last armed for
    std::uint64_t armed = 0;  // how many times
};

inline bool enabled() {
    static const bool on = [] { const char* v = std::getenv("LEONIDA_SAMPLE_GAP"); return v && *v == '1'; }();
    return on;
}
inline std::mutex& mutex() {
    static std::mutex m;
    return m;
}
inline std::map<HANDLE, Entry>& table() {
    static std::map<HANDLE, Entry> t;
    return t;
}
inline void note(HANDLE handle, char kind, const void* object, std::uint64_t value) {
    if (!handle || !enabled()) return;
    std::lock_guard lock(mutex());
    Entry& e = table()[handle];
    e.kind = kind;
    e.object = object;
    e.value = value;
    ++e.armed;
}
inline bool lookup(HANDLE handle, Entry& out) {
    std::lock_guard lock(mutex());
    const auto it = table().find(handle);
    if (it == table().end()) return false;
    out = it->second;
    return true;
}

}  // namespace leonida::wait_registry
