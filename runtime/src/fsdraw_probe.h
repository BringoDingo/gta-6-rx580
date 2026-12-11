#pragma once

// LOCAL DIAGNOSTIC (not for upstream): fsdraw probe. Follows the title's fullscreen draws back from the backbuffer:
// what each pipeline is (shaders, target formats, blend, write mask), what the draw's descriptor tables hold on the
// CPU and what the GPU address arena holds at the same VA (the shader's heap_base + VA), which T#s have a bindless
// entry, and which render targets the present-probe should read back as well.

#include "title_va_alias.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace leonida::fsdraw {

struct State {
    std::mutex mutex;
    std::unordered_map<std::uintptr_t, std::string> pipelines;  // graphics PSO id -> description
    std::set<std::array<std::uint32_t, 8>> tsharps;             // T#s that have a bindless entry
    const std::uint8_t* arena = nullptr;                        // the GPU address arena's host mapping
    std::uint64_t arena_size = 0;
    std::vector<std::uint64_t> readback;  // render targets of fullscreen draws (besides the presented source)
    std::uint64_t presented_source = 0;
    std::unordered_map<std::uint64_t, std::uint64_t> table_origin;  // translated table VA -> title VA
    std::unordered_map<std::uint64_t, std::pair<std::uint64_t, std::uint32_t>> cbv_origin;  // V# base -> location, size
};

inline State& state() {
    static State s;
    return s;
}

// What backs a title VA on the GPU side (set by the device: "slot-133 shadow", ...), for the CB comparison below.
inline std::atomic<const char* (*)(std::uint64_t)>& backing_hook() {
    static std::atomic<const char* (*)(std::uint64_t)> hook{nullptr};
    return hook;
}

// LOCAL DIAGNOSTIC: LEONIDA_DEPTH_PROBE=1 logs a sample of the direct draws into 768x768 and 256x256 viewports with
// their state and the data their root arguments and tables reach (it keeps the fsdraw records, not its other lines).
inline bool depth_probe_enabled() {
    static const bool on = [] {
        const char* v = std::getenv("LEONIDA_DEPTH_PROBE");
        return v && *v == '1';
    }();
    return on;
}

// Which of a pipeline's matching draws are logged: its first 3, then every 1000th, at most 40 (2000 in all). 0: not
// this one; otherwise the draw's number among that pipeline's matching draws.
inline std::uint64_t depth_probe_pick(std::uintptr_t pipeline) {
    static std::mutex mutex;
    static std::unordered_map<std::uintptr_t, std::pair<std::uint64_t, std::uint32_t>> seen;
    static std::uint32_t total = 0;
    std::lock_guard lock(mutex);
    auto& [n, logged] = seen[pipeline];
    ++n;
    if (logged >= 40 || total >= 2000 || !(n <= 3 || n % 1000 == 0)) return 0;
    ++logged, ++total;
    return n;
}

// LEONIDA_FSDRAW_PROBE=1 turns the records and lines on (so does LEONIDA_COMPUTE_INPUTS, whose probe reads the T#
// and CBV records). Off by default: they take this mutex at every T# registered, CBV made, pipeline created and
// table submitted. The arena mapping (note_arena) is kept either way.
inline bool enabled() {
    static const bool on = [] {
        const char* v = std::getenv("LEONIDA_FSDRAW_PROBE");
        const char* inputs = std::getenv("LEONIDA_COMPUTE_INPUTS");
        return (v && *v == '1') || (inputs && *inputs);
    }();
    return on;
}

// What the lines are made from is kept for either probe.
inline bool records() { return enabled() || depth_probe_enabled(); }

inline void note_pipeline(std::uintptr_t id, std::string text) {
    if (!records()) return;
    std::lock_guard lock(state().mutex);
    state().pipelines[id] = std::move(text);
}

inline std::size_t pipeline_count() {  // LOCAL DIAGNOSTIC (mem probe)
    std::lock_guard lock(state().mutex);
    return state().pipelines.size();
}

inline std::string pipeline(std::uintptr_t id) {
    std::lock_guard lock(state().mutex);
    const auto it = state().pipelines.find(id);
    return it == state().pipelines.end() ? std::string("(not registered)") : it->second;
}

inline void note_tsharp(const std::uint32_t* words) {
    if (!records()) return;
    std::array<std::uint32_t, 8> key{};
    std::memcpy(key.data(), words, sizeof(key));
    std::lock_guard lock(state().mutex);
    state().tsharps.insert(key);
}

inline bool has_tsharp(const std::uint32_t* words) {
    if (!records()) return false;
    std::array<std::uint32_t, 8> key{};
    std::memcpy(key.data(), words, sizeof(key));
    std::lock_guard lock(state().mutex);
    return state().tsharps.count(key) != 0;
}

inline void note_arena(const std::uint8_t* mapped, std::uint64_t size) {
    std::lock_guard lock(state().mutex);
    state().arena = mapped;
    state().arena_size = size;
}

// A test or application may create multiple devices. Never inspect a released
// mapping; destroying an older device must leave the current mapping alone.
inline void forget_arena(const std::uint8_t* mapped) {
    std::lock_guard lock(state().mutex);
    if (state().arena == mapped) {
        state().arena = nullptr;
        state().arena_size = 0;
    }
}

// A render target a fullscreen draw wrote, or a traced texture (LEONIDA_TRACE_TEXTURE): the present-probe reads it back
// with the source (at most 24 kept).
inline void note_target(std::uint64_t id) {
    if (!id || !enabled()) return;
    std::lock_guard lock(state().mutex);
    auto& r = state().readback;
    for (const std::uint64_t x : r)
        if (x == id) return;
    if (r.size() < 24) r.push_back(id);
}

inline std::vector<std::uint64_t> targets() {
    if (!enabled()) return {};
    std::lock_guard lock(state().mutex);
    return state().readback;
}

inline void note_table(std::uint64_t translated, std::uint64_t original) {
    if (!records()) return;
    std::lock_guard lock(state().mutex);
    auto& m = state().table_origin;
    if (m.size() > 8192) m.clear();
    m[translated] = original;
}

inline std::uint64_t table_origin(std::uint64_t va) {
    if (!records()) return va;
    std::lock_guard lock(state().mutex);
    const auto it = state().table_origin.find(va);
    return it == state().table_origin.end() ? va : it->second;
}

inline void note_cbv(std::uint64_t base, std::uint64_t location, std::uint32_t size) {
    if (!records()) return;
    std::lock_guard lock(state().mutex);
    auto& m = state().cbv_origin;
    if (m.size() > 8192) m.clear();
    m[base] = {location, size};
}

inline bool cbv_origin(std::uint64_t base, std::uint64_t& location) {
    if (!records()) return false;
    std::lock_guard lock(state().mutex);
    const auto it = state().cbv_origin.find(base);
    if (it == state().cbv_origin.end()) return false;
    location = it->second.first;
    return true;
}

inline std::string hex_words(const std::uint32_t* w, std::size_t n) {
    std::string s;
    char b[16];
    for (std::size_t i = 0; i < n; ++i) {
        std::snprintf(b, sizeof b, i ? " %08x" : "%08x", w[i]);
        s += b;
    }
    return s;
}

// The 8 dwords at arena offset `va`, if the arena holds them.
inline bool arena_words(std::uint64_t va, std::uint32_t* out, std::size_t n) {
    std::lock_guard lock(state().mutex);
    const State& s = state();
    if (!s.arena || va + n * 4 > s.arena_size || va + n * 4 < va) return false;
    std::memcpy(out, s.arena + va, n * 4);
    return true;
}

inline std::uint64_t arena_size() {
    std::lock_guard lock(state().mutex);
    return state().arena_size;
}

// LOCAL DIAGNOSTIC (depth probe): the layer's own upload and readback buffers outside the arena, by GPU VA, so their
// bytes can be read. Kept only under LEONIDA_DEPTH_PROBE, and dropped before the memory is freed.
inline std::map<std::uint64_t, std::pair<const std::uint8_t*, std::uint64_t>>& mapped_buffers() {
    static std::map<std::uint64_t, std::pair<const std::uint8_t*, std::uint64_t>> m;  // guarded by state().mutex
    return m;
}
inline void note_mapped(std::uint64_t va, const void* mapped, std::uint64_t size) {
    if (!depth_probe_enabled() || !mapped || !size) return;
    std::lock_guard lock(state().mutex);
    mapped_buffers()[va] = {static_cast<const std::uint8_t*>(mapped), size};
}
inline void forget_mapped(const void* mapped) {
    if (!depth_probe_enabled() || !mapped) return;
    std::lock_guard lock(state().mutex);
    auto& m = mapped_buffers();
    for (auto it = m.begin(); it != m.end();) it = it->second.first == mapped ? m.erase(it) : std::next(it);
}

// A copy of title bytes that fails instead of faulting, supplied by the layer (the depth probe reads addresses it only
// guesses at). Without it title memory is not read.
inline std::atomic<bool (*)(void*, std::uintptr_t, std::size_t)>& safe_copy_hook() {
    static std::atomic<bool (*)(void*, std::uintptr_t, std::size_t)> hook{nullptr};
    return hook;
}
inline bool safe_copy(void* out, std::uint64_t from, std::size_t bytes) {
    const auto hook = safe_copy_hook().load(std::memory_order_acquire);
    return hook && hook(out, static_cast<std::uintptr_t>(from), bytes);
}

// `n` dwords at GPU VA `va`: from the arena, else a mapped buffer of the layer's, else title memory. Null: unreadable.
inline const char* read_words(std::uint64_t va, std::uint32_t* out, std::size_t n) {
    if (arena_words(va, out, n)) return "arena";
    {
        std::lock_guard lock(state().mutex);
        auto& m = mapped_buffers();
        auto it = m.upper_bound(va);
        if (it != m.begin()) {
            --it;
            if (va - it->first <= it->second.second && it->second.second - (va - it->first) >= n * 4) {
                std::memcpy(out, it->second.first + (va - it->first), n * 4);
                return "buffer";
            }
        }
    }
    std::uint64_t lo = 0, hi = 0;
    if (title_va_aliases().title_memory(va, lo, hi) && hi - va >= n * 4 && safe_copy(out, va, n * 4)) return "title";
    std::uint64_t source = 0, range_va = 0, range_bytes = 0;
    if (title_va_aliases().title_of_shader(va, source, range_va, range_bytes) && safe_copy(out, source, n * 4))
        return "title-of";
    return nullptr;
}

// LOCAL DIAGNOSTIC (depth probe): LEONIDA_DEPTH_PROBE_RECORDS=1, with a vertex shader patched to write what it computes
// and LEONIDA_ARENA_NULL_MB reserving the space: 1024 records of 64 dwords from arena offset 1 MiB, a record counting
// once its first dword is 0x48414952. Word 1 vertex, 2 instance, 6-9 position, 10-25 a matrix, 38-40 and 34-37 data
// read. A tally of all the records and a few of them whole. They hold what earlier submissions left.
inline void dump_records(const char* tag) {
    static const bool on = [] {
        const char* v = std::getenv("LEONIDA_DEPTH_PROBE_RECORDS");
        return v && *v == '1';
    }();
    if (!on) return;
    std::uint32_t found = 0, zero = 0, nan = 0, behind = 0, inside = 0, outside = 0, no_matrix = 0, no_data = 0, shown = 0;
    for (std::uint32_t i = 0; i < 1024; ++i) {
        std::uint32_t w[64];
        if (!arena_words(0x100000ull + i * 256ull, w, 64)) break;
        if (w[0] != 0x48414952u) continue;
        ++found;
        float p[4];
        std::memcpy(p, w + 6, sizeof p);
        std::uint32_t m = 0;
        for (int k = 10; k < 26; ++k) m |= w[k] & 0x7fffffffu;
        no_matrix += m == 0;
        no_data += ((w[34] | w[35] | w[36] | w[38] | w[39] | w[40]) & 0x7fffffffu) == 0;
        if (p[0] != p[0] || p[1] != p[1] || p[2] != p[2] || p[3] != p[3]) ++nan;
        else if (p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 0) ++zero;
        else if (p[3] <= 0) ++behind;
        else if (p[0] >= -p[3] && p[0] <= p[3] && p[1] >= -p[3] && p[1] <= p[3] && p[2] >= 0 && p[2] <= p[3]) ++inside;
        else ++outside;
        if (shown < 6 && i % 163 < 2) {
            ++shown;
            std::fprintf(stderr, "[rt] depthprobe: %s record %u [%s]\n", tag, i, hex_words(w, 42).c_str());
        }
    }
    std::fprintf(stderr, "[rt] depthprobe: %s records %u: position zero %u, nan %u, w<=0 %u, inside %u, outside %u; "
                         "matrix zero %u, data read zero %u\n",
                 tag, found, zero, nan, behind, inside, outside, no_matrix, no_data);
}

// LOCAL DIAGNOSTIC (depth probe): `count` dwords from GPU VA `va`, 16 a line, and beside them the title bytes
// an arena range was copied from when it is a copy of title memory.
inline void dump_words(const char* tag, const char* what, std::uint64_t va, std::uint32_t count) {
    std::uint64_t source = 0, range_va = 0, range_bytes = 0, lo = 0, hi = 0;
    const bool title = title_va_aliases().title_of_shader(va, source, range_va, range_bytes) &&
                       title_va_aliases().title_memory(source, lo, hi);
    if (title)
        std::fprintf(stderr, "[rt] depthprobe: %s %s 0x%llx is a copy of title 0x%llx\n", tag, what,
                     static_cast<unsigned long long>(va), static_cast<unsigned long long>(source));
    for (std::uint32_t i = 0; i < count; i += 16) {
        std::uint32_t w[16]{}, t[16]{};
        const char* where = read_words(va + std::uint64_t(i) * 4, w, 16);
        if (!where) {
            if (!i)
                std::fprintf(stderr, "[rt] depthprobe: %s %s 0x%llx unreadable\n", tag, what,
                             static_cast<unsigned long long>(va));
            break;
        }
        std::fprintf(stderr, "[rt] depthprobe: %s %s 0x%llx +%u %s [%s]\n", tag, what,
                     static_cast<unsigned long long>(va), i * 4, where, hex_words(w, 16).c_str());
        if (title && hi - source >= std::uint64_t(i + 16) * 4 && safe_copy(t, source + std::uint64_t(i) * 4, sizeof t)) {
            if (std::memcmp(t, w, sizeof t))
                std::fprintf(stderr, "[rt] depthprobe: %s %s 0x%llx +%u title [%s]\n", tag, what,
                             static_cast<unsigned long long>(va), i * 4, hex_words(t, 16).c_str());
        }
    }
}

// Logs one descriptor table: `cpu` is the layer's host view of the slot at `va` (null when no heap holds `va`).
// For each slot: the CPU bytes, the arena bytes at the same VA (what a shader's heap_base + VA loads), and what the
// CPU bytes are (null, V# with its base, or T# with whether it has a bindless entry). A V# whose base is inside the
// arena has its first 16 dwords printed from the arena.
// Whether `bytes` at `p` are committed and readable now. The title's memory can be unmapped or reused between the
// alias check and the read, and a probe must not end the run (bis100 died in the CB read below).
inline bool readable_now(const void* p, std::size_t bytes) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!p || !VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const auto end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return reinterpret_cast<std::uintptr_t>(p) + bytes <= end;
}

inline void describe_table(const char* tag, std::uint64_t va, std::uint32_t slots, const std::uint8_t* cpu,
                           const char* heap_kind) {
    // LEONIDA_FSDRAW_SLOTS=<n>: how many of a table's slots are shown (4 by default; a composite's textures sit later).
    static const std::uint32_t limit = [] {
        const char* v = std::getenv("LEONIDA_FSDRAW_SLOTS");
        const unsigned long n = v ? std::strtoul(v, nullptr, 10) : 0;
        return n ? std::uint32_t(n < 64 ? n : 64) : 4u;
    }();
    const std::uint32_t shown = slots < limit ? slots : limit;
    std::fprintf(stderr, "[rt] fsdraw: %s table va 0x%llx slots %u heap %s (arena size 0x%llx)\n", tag,
                 static_cast<unsigned long long>(va), slots, heap_kind, static_cast<unsigned long long>(arena_size()));
    for (std::uint32_t i = 0; i < shown; ++i) {
        const std::uint64_t at = va + std::uint64_t(i) * 32;
        std::uint32_t c[8]{}, g[8]{};
        const bool have_cpu = cpu != nullptr;
        if (have_cpu) std::memcpy(c, cpu + std::size_t(i) * 32, sizeof c);
        const bool have_gpu = arena_words(at, g, 8);
        const bool same = have_cpu && have_gpu && std::memcmp(c, g, sizeof c) == 0;
        std::fprintf(stderr, "[rt] fsdraw: %s   slot %u cpu [%s] gpu [%s]%s\n", tag, i,
                     have_cpu ? hex_words(c, 8).c_str() : "no heap", have_gpu ? hex_words(g, 8).c_str() : "OUT OF ARENA",
                     have_cpu && have_gpu ? (same ? " (same)" : " (DIFFER)") : "");
        const std::uint32_t* w = have_cpu ? c : have_gpu ? g : nullptr;
        if (!w) continue;
        if (!(w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7])) {
            std::fprintf(stderr, "[rt] fsdraw: %s   slot %u is null\n", tag, i);
            continue;
        }
        if (!(w[3] >> 30)) {  // buffer V# (TYPE in dword 3 bits 30-31 is 0)
            const std::uint64_t base = std::uint64_t(w[0]) | (std::uint64_t(w[1] & 0xFFFFu) << 32);
            const std::uint32_t stride = (w[1] >> 16) & 0x3FFFu;
            std::uint32_t data[16]{};
            const bool in_arena = arena_words(base, data, 16);
            std::size_t nonzero = 0;
            if (in_arena) {
                std::vector<std::uint32_t> all(std::min<std::uint32_t>(w[2] ? w[2] : 256, 4096) / 4);
                if (!all.empty() && arena_words(base, all.data(), all.size()))
                    for (const std::uint32_t x : all) nonzero += x != 0;
            }
            // A V# in the arena: the title bytes it was copied from, beside the arena copy the GPU reads, and what
            // keeps that copy (a coherence gap shows as title nonzero / arena zero, repeatedly).
            std::uint64_t source = 0, range_va = 0, range_bytes = 0;
            if (in_arena && title_va_aliases().title_of_shader(base, source, range_va, range_bytes)) {
                std::uint64_t lo = 0, hi = 0;
                std::uint32_t title_words[16]{};
                const bool title_readable =
                    title_va_aliases().title_memory(source, lo, hi) && hi - source >= sizeof title_words &&
                    readable_now(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(source)), sizeof title_words);
                if (title_readable)
                    std::memcpy(title_words, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(source)),
                                sizeof title_words);
                const auto hook = backing_hook().load(std::memory_order_acquire);
                std::fprintf(stderr, "[rt] fsdraw: %s   slot %u arena 0x%llx comes from title 0x%llx (alias range 0x%llx, "
                                     "%llu bytes; backing %s): title [%s]%s\n",
                             tag, i, static_cast<unsigned long long>(base), static_cast<unsigned long long>(source),
                             static_cast<unsigned long long>(range_va), static_cast<unsigned long long>(range_bytes),
                             hook ? hook(source) : "unknown",
                             title_readable ? hex_words(title_words, 16).c_str() : "not readable",
                             !title_readable ? ""
                             // Only the alias range's own bytes (at most the 64 shown): the rest is another object's.
                             : std::memcmp(title_words, data, std::size_t(std::min<std::uint64_t>(
                                               sizeof data, range_va + range_bytes - source))) ? " DIFFER" : " SAME");
            } else if (in_arena) {
                std::fprintf(stderr, "[rt] fsdraw: %s   slot %u arena 0x%llx: no title range maps to it (the layer's own memory)\n",
                             tag, i, static_cast<unsigned long long>(base));
            }
            std::uint64_t location = 0;
            const bool made = cbv_origin(base, location);
            std::fprintf(stderr, "[rt] fsdraw: %s   slot %u V# base 0x%llx stride %u records %u -> %s [%s] nonzero dwords "
                                 "%zu%s\n",
                         tag, i, static_cast<unsigned long long>(base), stride, w[2],
                         in_arena ? "arena" : "outside the arena buffer", in_arena ? hex_words(data, 16).c_str() : "",
                         nonzero, made ? "" : " (no CreateConstantBufferView made this V#)");
            // The CB as the title wrote it, when its location is the title's memory (CPU view): an upload buffer's
            // VA, also outside the arena, is no CPU address.
            std::uint64_t title_lo = 0, title_hi = 0;
            if (made && !in_arena && location && title_va_aliases().title_memory(location, title_lo, title_hi) &&
                title_hi - location >= 64 &&
                readable_now(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(location)), 64)) {
                std::uint32_t cb[16]{};
                std::memcpy(cb, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(location)), sizeof cb);
                std::fprintf(stderr, "[rt] fsdraw: %s   slot %u CB at title 0x%llx: [%s]\n", tag, i,
                             static_cast<unsigned long long>(location), hex_words(cb, 16).c_str());
            }
        } else {
            std::fprintf(stderr, "[rt] fsdraw: %s   slot %u T# bindless entry %s\n", tag, i,
                         has_tsharp(w) ? "yes" : "NO (a lookup misses: index 0, zeros)");
        }
    }
}

// LEONIDA_FSDRAW_POKE_CB=1 (experiment): before a submission, the CB that a bound table's slot-0 V# names gets a
// known colour in dwords 8..11 (what PS_BlitColour multiplies the vertex colour by), written into the title's own
// copy. A non-zero render target afterwards proves table -> V# -> CB -> pixel shader -> target works on the GPU.
inline bool poke_enabled() {
    static const bool on = [] {
        const char* v = std::getenv("LEONIDA_FSDRAW_POKE_CB");
        return v && *v && *v != '0';
    }();
    return on;
}

inline void poke_cb(const std::uint8_t* table_cpu) {
    if (!table_cpu || !poke_enabled()) return;
    std::uint32_t w[4];
    std::memcpy(w, table_cpu, sizeof w);
    if (!(w[0] | w[1] | w[2] | w[3]) || (w[3] >> 30) || w[2] < 48) return;
    const std::uint64_t base = std::uint64_t(w[0]) | (std::uint64_t(w[1] & 0xFFFFu) << 32);
    std::uint64_t location = 0;
    if (!cbv_origin(base, location) || !location) return;
    const float colour[4] = {1.0f, 0.5f, 0.25f, 1.0f};
    std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(location + 32)), colour, sizeof colour);
    static std::atomic<std::uint64_t> poked{0};
    const std::uint64_t n = ++poked;
    if (n <= 4 || n % 600 == 0)
        std::fprintf(stderr, "[rt] fsdraw: POKE #%llu: CB at title 0x%llx dwords 8..11 = 1.0 0.5 0.25 1.0\n",
                     static_cast<unsigned long long>(n), static_cast<unsigned long long>(location));
}

} // namespace leonida::fsdraw
