// The mesh probe's input reads (src/mesh_probe.h) without a GPU: a pass whose descriptor tables (user dwords 8 and 9) lie
// in a console descriptor heap's GPU copy, at shader addresses past the arena, has them copied aside when the config
// supplies `console`, and logs them outside_arena when it does not (what the 2026-12-09 runs saw). Synthetic bytes only.
#include "../src/mesh_probe.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#define CHECK(condition) do {                                    \
    if (!(condition)) {                                          \
        std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
        return 1;                                                \
    }                                                            \
} while (0)

using namespace leonida::mesh_probe;

namespace {

constexpr std::uint64_t arena_bytes = 1u << 20;       // a small arena: everything above it is "outside"
constexpr std::uint64_t region = 0x80000;             // the probe's range inside it
constexpr std::uint64_t range_bytes = 256u << 10;
constexpr std::uint64_t heap_va = 0x2000000;          // a console heap's shader VA, past the arena
constexpr std::uint64_t heap_bytes = 0x10000;
constexpr std::uint64_t table_a = heap_va + 0x1900;   // user dword 8
constexpr std::uint64_t table_b = heap_va + 0x49c0;   // user dword 9

std::uint8_t pattern(std::uint64_t va) { return std::uint8_t((va * 7 + 3) & 0xff); }

struct Run {
    std::vector<std::uint8_t> arena = std::vector<std::uint8_t>(arena_bytes, 0);
    std::vector<std::uint8_t> heap = std::vector<std::uint8_t>(heap_bytes, 0);
    Probe probe;
    std::uint32_t user[32] = {0, 0, 0, 0, 0, 0, 0, 0, std::uint32_t(table_a), std::uint32_t(table_b)};
    bool sampled = false;
    Run(bool with_console, bool heap_found) {
        for (std::uint64_t i = 0; i < heap_bytes; ++i) heap[i] = pattern(heap_va + i);
        Config c;
        c.scratch = 0x1000;
        c.region = region;
        c.bytes = range_bytes;
        c.mapped = arena.data() + region;
        c.arena_bytes = arena_bytes;
        if (with_console)
            c.console = [this, heap_found](std::uint64_t va, std::uint64_t bytes, std::vector<std::uint8_t>& out) {
                const std::uint64_t delta = va - heap_va;
                if (!heap_found || delta > heap_bytes || bytes > heap_bytes - delta) return false;
                out.assign(heap.begin() + delta, heap.begin() + delta + bytes);
                return true;
            };
        probe.configure(c);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));  // past the 1 ms period
        Pass pass;
        pass.slot_bytes = 1024, pass.vertex_stride = 16, pass.max_vertices = 64, pass.max_primitives = 64;
        pass.user = user;
        Sample out;
        const auto describe = [] { return std::string("1280x720 c6 d1 _MS_VS_Synthetic_00000000~1 | -"); };
        probe.reserve(1, pass, describe, out);  // arms the probe for the next whole frame
        sampled = probe.reserve(2, pass, describe, out);
    }
    const std::uint32_t* header() const { return reinterpret_cast<const std::uint32_t*>(arena.data() + region); }
    // Input entry i: {role, offset, v0..v3, bytes, status}
    const std::uint32_t* entry(unsigned i) const { return header() + 96 + 8 * i; }
    const std::uint8_t* blob_top(std::uint64_t from_top) const { return arena.data() + region + range_bytes - from_top; }
};

int console_reader_supplies_the_tables() {
    Run r(true, true);
    CHECK(r.sampled);
    CHECK(r.header()[0] == magic);
    CHECK(r.header()[13] >= 2);
    const std::uint32_t* a = r.entry(0);
    const std::uint32_t* b = r.entry(1);
    CHECK(a[0] == raw_a && a[6] == 0x800 && a[7] == copied_host);
    CHECK(b[0] == raw_b && b[6] == 0x100 && b[7] == copied_host);
    // The blobs are taken from the top of the range: table A (0x800 bytes), then table B (0x100).
    const std::uint8_t* blob_a = r.blob_top(0x800);
    const std::uint8_t* blob_b = r.blob_top(0x800 + 0x100);
    for (std::uint64_t i = 0; i < 0x800; ++i) CHECK(blob_a[i] == pattern(table_a + i));
    for (std::uint64_t i = 0; i < 0x100; ++i) CHECK(blob_b[i] == pattern(table_b + i));
    return 0;
}

int without_the_reader_they_stay_outside() {
    Run r(false, false);
    CHECK(r.sampled);
    CHECK(r.entry(0)[0] == raw_a && r.entry(0)[7] == outside_arena);
    CHECK(r.entry(1)[0] == raw_b && r.entry(1)[7] == outside_arena);
    return 0;
}

int a_heap_that_is_not_found_stays_outside() {
    Run r(true, false);  // the reader answers false: no heap holds the address (or its lock is busy)
    CHECK(r.sampled);
    CHECK(r.entry(0)[7] == outside_arena && r.entry(1)[7] == outside_arena);
    return 0;
}

}  // namespace

int main() {
    _putenv_s("LEONIDA_MESH_PROBE", "0.001");  // read once, at the first call
    _putenv_s("LEONIDA_MESH_PROBE_START", "0");
    if (int rc = console_reader_supplies_the_tables()) return rc;
    if (int rc = without_the_reader_they_stay_outside()) return rc;
    if (int rc = a_heap_that_is_not_found_stays_outside()) return rc;
    std::puts("mesh_probe_test: ok");
    return 0;
}
