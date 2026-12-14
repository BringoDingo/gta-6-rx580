// LEONIDA_SLOAD_RANGE_LOG=1 (diagnostic, with modules translated under LEONIDA_XLAT_SLOAD_RANGE_LOG=<arena bytes> and
// handed over by LEONIDA_SHADER_OVERLAY): which shader modules' scalar loads (s_load, s_buffer_load) read an address at or
// above the arena's size, where a read-only storage-buffer view of the arena could not serve them.
//
// A translated module adds 1 to the first word of slot (module id & 1023) of a table at arena offset 0x72000 (16 bytes a
// slot) for each such load, stores its id in the second word, and sets the third word to 1 when a load fell below the limit,
// so a module that ran and stayed inside the arena shows as "0 ... some below" instead of not appearing. The table sits in the arena's reserved range between the address guard's
// zero page (0x71000) and its dump area (0x78000). dump() lists the used slots; the GPU profile report calls it.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace leonida::sload_range_log {

constexpr std::uint64_t kTableOffset = 0x72000;
constexpr std::uint32_t kSlots = 1024;

inline bool enabled() {
    static const bool on = [] {
        const char* v = std::getenv("LEONIDA_SLOAD_RANGE_LOG");
        return v && *v == '1';
    }();
    return on;
}

struct State {
    std::uint8_t* mapped = nullptr;
    std::uint64_t arena_size = 0;
};
inline State& state() {
    static State s;
    return s;
}

// The arena's host mapping, once, when it is created; clears the table.
inline void set_arena(std::uint8_t* mapped, std::uint64_t size) {
    if (!enabled() || !mapped || size < kTableOffset + kSlots * 16) return;
    state() = {mapped, size};
    std::memset(mapped + kTableOffset, 0, kSlots * 16);
}

// One line per used slot: the module's id (FNV-1a of its file stem) and how many loads read at or above the arena's size.
inline void dump() {
    const State& s = state();
    if (!s.mapped) return;
    std::uint32_t used = 0;
    for (std::uint32_t i = 0; i < kSlots; ++i) {
        std::uint32_t words[4];
        std::memcpy(words, s.mapped + kTableOffset + i * 16, 16);
        if (!words[0] && !words[2]) continue;
        ++used;
        std::fprintf(stderr, "[rt] sload range: module %08x: %u loads at or above the limit, %s below it (arena %llu bytes)\n",
                     words[1], words[0], words[2] ? "some" : "none", (unsigned long long)s.arena_size);
    }
    std::fprintf(stderr, "[rt] sload range: %u modules that ran (outside loads or not) so far\n", used);
}

}  // namespace leonida::sload_range_log
