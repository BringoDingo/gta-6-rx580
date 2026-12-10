#pragma once

// LOCAL DIAGNOSTIC: the compute input probe's settings (d3d12_compute_input_probe.h), parsed here without the device so
// compute_probe_specs_test can check them.

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace rt::compute_probe {

// Each pair selects a table root dword and a 32-byte descriptor index; a hex index (0x...) is a byte offset instead,
// for descriptors a program loads from offsets that are not multiples of 32. `@<byte offset>` (decimal, or hex with
// 0x) after a pair samples the buffer from there instead of from its start. `>0x<offset>` hops follow pointers the
// way a program's chained scalar loads do: each takes the address the previous words hold (their low 48 bits) and
// reads at that address plus its offset, the last hop a 32-byte descriptor, the others an 8-byte pointer. Example:
// 4/6>0x2d0>0x740 reads the descriptor at root 4 + 0xc0, the pointer at its address + 0x2d0, and the descriptor at
// that pointer + 0x740 (chains read off a program's disassembly: its chained scalar loads).
struct Slot {
    unsigned reg{}, slot{};
    std::uint64_t at{};
    std::uint32_t bytes{};  // the table offset: slot * 32, or the hex offset given
    bool byte_form{};
    std::vector<std::uint32_t> hops;
    std::string only;  // `<name part>:` before the pair: only for programs whose name holds it; empty: every one
};
inline std::vector<Slot> parse_slots(const char* p) {
    std::vector<Slot> result;
    if (!p) return result;
    const char* end = p + std::strlen(p);
    while (p != end && result.size() < 256) {
        unsigned root{}, slot{};
        std::string only;
        for (const char* q = p; q != end && *q != ',' && *q != '/'; ++q)
            if (*q == ':') {
                only.assign(p, q);
                p = q + 1;
                break;
            }
        auto r = std::from_chars(p, end, root);
        if (r.ec != std::errc{} || r.ptr == end || *r.ptr != '/') break;
        const char* first = r.ptr + 1;
        const bool hex = end - first > 2 && first[0] == '0' && (first[1] == 'x' || first[1] == 'X');
        auto s = std::from_chars(hex ? first + 2 : first, end, slot, hex ? 16 : 10);
        if (s.ec != std::errc{}) break;
        const char* next = s.ptr;
        std::uint64_t at{};
        std::vector<std::uint32_t> hops;
        bool bad = false;
        while (next != end && (*next == '@' || *next == '>')) {  // in either order
            const bool sample = *next == '@';
            ++next;
            int radix = 10;
            if (end - next > 2 && next[0] == '0' && (next[1] == 'x' || next[1] == 'X')) next += 2, radix = 16;
            if (!sample && radix != 16) { bad = true; break; }  // hops are hex
            std::uint64_t value{};
            auto a = std::from_chars(next, end, value, radix);
            if (a.ec != std::errc{}) { bad = true; break; }
            next = a.ptr;
            if (sample) at = value;
            else hops.push_back(std::uint32_t(value) & ~3u);
        }
        if (bad || (next != end && *next != ',')) break;
        const std::uint64_t bytes = hex ? slot & ~3u : std::uint64_t(slot) * 32u;
        if (root < 32 && bytes < (1ull << 26) && hops.size() <= 4)
            result.push_back({root, hex ? unsigned(bytes / 32) : slot, at & ~std::uint64_t(3),
                              std::uint32_t(bytes), hex, std::move(hops), std::move(only)});
        p = next == end ? end : next + 1;
    }
    return result;
}

// LEONIDA_COMPUTE_HEAP_RECORDS=<table>/<slot>:<stride>:<dword>:<heap>[:<first>:<count>][,...]
// Records of `stride` bytes in the buffer at table root s<table>, descriptor <slot>, whose dword <dword> holds a
// directly indexed resource-heap index in its low 24 bits; s<heap> holds the heap's 32-bit shader VA. <first> and
// <count> name the root dwords that hold the dispatch's first record and record count; without them the first
// records of the buffer are read. A `<name part>:` prefix, as on a slot, keeps a spec to the programs whose name holds
// it. Example: cs_123:4/10:512:12:6 reads records of 512 bytes from root 4 slot 10, takes the heap index in dword
// 12 and the heap's address from root 6, for programs whose name holds cs_123.
struct HeapRecordSpec {
    unsigned table{}, slot{}, stride{}, dword{}, heap{};
    unsigned first = ~0u, count = ~0u;
    std::string only;
};
inline std::vector<HeapRecordSpec> parse_heap_records(const char* p) {
    std::vector<HeapRecordSpec> result;
    if (!p) return result;
    const char* end = p + std::strlen(p);
    while (p != end && result.size() < 8) {
        std::string only;
        for (const char* q = p; q != end && *q != ',' && *q != '/'; ++q)
            if (*q == ':') {
                only.assign(p, q);
                p = q + 1;
                break;
            }
        unsigned v[7]{};
        unsigned n = 0;
        for (; n < 7; ++n) {
            auto r = std::from_chars(p, end, v[n]);
            if (r.ec != std::errc{}) break;
            p = r.ptr;
            const char want = n == 0 ? '/' : ':';
            if (p == end || *p == ',' || *p != want) { ++n; break; }
            ++p;
        }
        if ((n == 5 || n == 7) && v[0] < 32 && v[4] < 32 && v[2] >= 4 && v[3] < v[2] / 4 &&
            (n == 5 || (v[5] < 32 && v[6] < 32)))
            result.push_back({v[0], v[1], v[2], v[3], v[4], n == 7 ? v[5] : ~0u, n == 7 ? v[6] : ~0u, std::move(only)});
        while (p != end && *p != ',') ++p;
        if (p != end) ++p;
    }
    return result;
}

// LEONIDA_COMPUTE_INPUT_LIMIT and LEONIDA_COMPUTE_INPUT_DRAW_LIMIT: <n>[,<every>], the first n matching commands in
// full, then one in <every> (default 1,000); empty or 0: every one.
struct Limit {
    unsigned first = 0, every = 1000;
    bool take(unsigned n) const { return !first || n <= first || n % every == 0; }
};
inline Limit parse_limit(const char* v) {
    Limit out;
    if (!v) return out;
    char* end = nullptr;
    out.first = unsigned(std::strtoul(v, &end, 10));
    if (end && *end == ',') {
        const unsigned every = unsigned(std::strtoul(end + 1, nullptr, 10));
        out.every = every ? every : 1;
    }
    return out;
}

}  // namespace rt::compute_probe
