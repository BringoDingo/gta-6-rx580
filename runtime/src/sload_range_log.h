// LEONIDA_SLOAD_RANGE_LOG=1 (diagnostic, with modules translated under LEONIDA_XLAT_SLOAD_RANGE_LOG=<arena bytes> and
// handed over by LEONIDA_SHADER_OVERLAY): which shader modules' scalar loads (s_load, s_buffer_load) read an address at or
// above the arena's size, where a read-only storage-buffer view of the arena could not serve them.
//
// A translated module adds 1 to the first word of slot (module id & 511) of a table at arena offset 0x72000 (32 bytes a
// slot; words 3-5: the lowest and highest address >> 12 of those loads, and how many were below 4 GiB) for each such load, stores its id in the second word, and sets the third word to 1 when a load fell below the limit,
// so a module that ran and stayed inside the arena shows as "0 ... some below" instead of not appearing. The table sits in the arena's reserved range between the address guard's
// zero page (0x71000) and its dump area (0x78000). dump() lists the used slots; the GPU profile report calls it.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <cstdlib>
#include <cstring>

namespace leonida::sload_range_log {

constexpr std::uint64_t kTableOffset = 0x72000;
constexpr std::uint32_t kSlots = 512;
constexpr std::uint32_t kSlotBytes = 32;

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
    if (!enabled() || !mapped || size < kTableOffset + kSlots * kSlotBytes) return;
    state() = {mapped, size};
    std::memset(mapped + kTableOffset, 0, kSlots * kSlotBytes);
    std::memset(mapped + 0x76000, 0, 16 * 512);
}

// One line per used slot: the module's id (FNV-1a of its file stem) and how many loads read at or above the arena's size.
inline void dump() {
    const State& s = state();
    if (!s.mapped) return;
    std::uint32_t used = 0;
    for (std::uint32_t i = 0; i < kSlots; ++i) {
        std::uint32_t words[8];
        std::memcpy(words, s.mapped + kTableOffset + i * kSlotBytes, kSlotBytes);
        if (!words[0] && !words[2]) continue;
        ++used;
        std::fprintf(stderr, "[rt] sload range: module %08x: %u loads at or above the limit, %s below it (arena %llu bytes)",
                     words[1], words[0], words[2] ? "some" : "none", (unsigned long long)s.arena_size);
        if (words[0])
            std::fprintf(stderr, "; outside loads span %llx..%llx (%u of them under 4 GiB)",
                         (unsigned long long)(std::uint64_t(~words[3]) << 12), (unsigned long long)(std::uint64_t(words[4]) << 12),
                         words[5]);
        std::fprintf(stderr, "\n");
    }
    std::fprintf(stderr, "[rt] sload range: %u modules that ran (outside loads or not) so far\n", used);
    // LEONIDA_XLAT_SLOAD_SITE blocks (arena offset 0x76000, 512 bytes each): per scalar-load site, which sides it ever read.
    for (std::uint32_t b = 0; b < 16; ++b) {
        std::uint32_t words[128];
        std::memcpy(words, s.mapped + 0x76000 + b * 512, 512);
        if (!words[0]) continue;
        std::uint32_t in_only = 0, out_only = 0, both = 0;
        for (std::uint32_t site = 0; site < 127 * 16; ++site) {
            const std::uint32_t v = (words[1 + site / 16] >> ((site % 16) * 2)) & 3;
            in_only += v == 1;
            out_only += v == 2;
            both += v == 3;
        }
        // Per site, for the translator: . never ran, I only inside, O only outside, B both (first 127 * 16 sites).
        {
            std::string classes;
            for (std::uint32_t site = 0; site < 127 * 16; ++site)
                classes += ".IOB"[(words[1 + site / 16] >> ((site % 16) * 2)) & 3];
            classes.resize(classes.find_last_not_of('.') + 1);
            std::fprintf(stderr, "[rt] sload site classes: module %08x: %s\n", words[0], classes.c_str());
        }
        // The 4-bit form (LEONIDA_XLAT_SLOAD_HEAPCOPY): 1 arena, 2 heap copy, 4 other, per site.
        std::uint32_t cls[8] = {};
        for (std::uint32_t site = 0; site < 127 * 8; ++site) ++cls[(words[1 + site / 8] >> ((site % 8) * 4)) & 7];
        std::fprintf(stderr, "[rt] sload sites: module %08x: %u sites only inside, %u only outside, %u both (2-bit reading); 4-bit reading: "
                     "arena only %u, heap copy only %u, other only %u, arena+heap copy %u, arena+other %u, heap copy+other %u, all three %u\n",
                     words[0], in_only, out_only, both, cls[1], cls[2], cls[4], cls[3], cls[5], cls[6], cls[7]);
    }
}

}  // namespace leonida::sload_range_log
