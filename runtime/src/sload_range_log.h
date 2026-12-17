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

// LEONIDA_XLAT_DESC_LOG=1 modules (tools/rdna2spirv.py DESC_LOG_*): 16 bytes of counters per key class at kDescLog (calls, new
// keys, collisions, module id), then a direct-mapped table of 512 non-zero key hashes for each class (0 texture-sized keys,
// 1 sampler-sized). It lies in the range the address guard's dump area would use, so the two are not used together.
constexpr std::uint64_t kDescLog = 0x7E000;
constexpr std::uint64_t kDescTables[2] = {0x7E100, 0x7F000};
constexpr std::uint32_t kDescSlots = 512;
constexpr std::uint64_t kDescLogEnd = 0x7F800;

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
    std::memset(mapped + kDescLog, 0, kDescLogEnd - kDescLog);
}

// What the descriptor-probe log holds for one key class.
struct DescLogClass {
    std::uint32_t calls = 0;       // probe calls (one per invocation, not per wave)
    std::uint32_t fresh = 0;       // calls that put a key in an empty slot
    std::uint32_t collisions = 0;  // calls whose slot held a different key (a distinct key, possibly seen before)
    std::uint32_t module = 0;      // the last module to log
    std::uint32_t occupied = 0;    // non-empty slots of the table
};
inline DescLogClass read_desc_log(const std::uint8_t* mapped, int cls) {
    DescLogClass out;
    std::uint32_t c[4];
    std::memcpy(c, mapped + kDescLog + 16 * cls, sizeof c);
    out.calls = c[0], out.fresh = c[1], out.collisions = c[2], out.module = c[3];
    for (std::uint32_t i = 0; i < kDescSlots; ++i) {
        std::uint32_t key;
        std::memcpy(&key, mapped + kDescTables[cls] + 4 * i, 4);
        out.occupied += key != 0;
    }
    return out;
}
// The report lines, empty when no module logged.
inline std::string desc_log_text(const std::uint8_t* mapped) {
    std::string text;
    const char* names[2] = {"texture-sized keys", "sampler-sized keys"};
    for (int cls = 0; cls < 2; ++cls) {
        const DescLogClass d = read_desc_log(mapped, cls);
        if (!d.calls) {
            // A shader that ran stored its module id with a plain store before anything else: a non-zero id with no calls
            // means the plain store landed and the atomic adds did not, which is a different fault from no shader running.
            if (d.module || d.fresh || d.collisions || d.occupied) {
                char line[240];
                std::snprintf(line, sizeof line,
                              "descriptor probes, %s: no calls counted but module id %08x, %u new keys, %u collisions, %u table slots filled\n",
                              names[cls], d.module, d.fresh, d.collisions, d.occupied);
                text += line;
            }
            continue;
        }
        char line[320];
        // Distinct keys: at least the table's occupied slots, at most those plus the collisions (a collision may repeat).
        std::snprintf(line, sizeof line,
                      "descriptor probes, %s (module %08x): %u calls; distinct keys %u to %u (%u in the table, %u collisions)\n",
                      names[cls], d.module, d.calls, d.occupied, d.occupied + d.collisions, d.occupied, d.collisions);
        text += line;
    }
    return text;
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
    if (const std::string d = desc_log_text(s.mapped); !d.empty()) std::fprintf(stderr, "[rt] %s", d.c_str());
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
