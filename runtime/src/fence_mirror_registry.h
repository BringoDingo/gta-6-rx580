#pragma once
// The addresses fence slot 12 hands a title (shims/d3d12_xs_device.cpp "Fence slot 12"): each fence's mirrored
// completed value, with a way to read the real fence's completed value now. For diagnostics that see a title thread
// read an address and want to know whether it is a fence mirror and how far the mirror trails the fence
// (src/thread_sampler.h, LEONIDA_SAMPLE_WATCH). A few fences have mirrors (5 in a measured run), so a short array with
// a lock is enough; an entry is removed before its mirror is freed, under the lock a reader holds while it reads.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>

namespace leonida::fence_mirrors {

using ReadReal = std::uint64_t (*)(void* context);

struct Registry {
    static constexpr int kMax = 64;
    SRWLOCK lock = SRWLOCK_INIT;
    std::uint64_t address[kMax] = {};  // 0: free
    void* context[kMax] = {};
    ReadReal read[kMax] = {};
};

inline Registry& registry() {
    static Registry* r = new Registry;  // immortal: a sampler may look while the process ends
    return *r;
}

inline void add(std::uint64_t address, void* context, ReadReal read) {
    Registry& r = registry();
    AcquireSRWLockExclusive(&r.lock);
    for (int i = 0; i < Registry::kMax; ++i)
        if (!r.address[i]) {
            r.address[i] = address;
            r.context[i] = context;
            r.read[i] = read;
            break;
        }
    ReleaseSRWLockExclusive(&r.lock);
}

inline void remove(std::uint64_t address) {
    Registry& r = registry();
    AcquireSRWLockExclusive(&r.lock);
    for (int i = 0; i < Registry::kMax; ++i)
        if (r.address[i] == address) r.address[i] = 0;
    ReleaseSRWLockExclusive(&r.lock);
}

// True when `address` is a mirror: `real` is then its fence's completed value now, and `index` the mirror's slot.
inline bool real_value(std::uint64_t address, std::uint64_t& real, int& index) {
    Registry& r = registry();
    bool found = false;
    AcquireSRWLockShared(&r.lock);
    for (int i = 0; i < Registry::kMax && !found; ++i)
        if (address && r.address[i] == address) {
            real = r.read[i](r.context[i]);
            index = i;
            found = true;
        }
    ReleaseSRWLockShared(&r.lock);
    return found;
}

}  // namespace leonida::fence_mirrors
