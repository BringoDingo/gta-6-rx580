// The compute input probe's settings (shims/compute_probe_specs.h): slots with byte offsets, pointer hops, sample
// offsets in either order and name prefixes; heap record specs with name prefixes; sampling limits.

#include "../shims/compute_probe_specs.h"

#include <cstdio>
#include <cstdlib>

#define EXPECT(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); std::exit(1); } \
} while (0)

namespace cp = rt::compute_probe;

namespace {

void slots() {
    EXPECT(cp::parse_slots(nullptr).empty());
    const auto s = cp::parse_slots("4/101@0x930,5/0,progA:5/9,progB:4/0xc8>0x2d0>0x740,progC:4/6>0x1e0@16,"
                                   "7/3@0x10>0x8");
    EXPECT(s.size() == 6);
    EXPECT(s[0].reg == 4 && s[0].slot == 101 && s[0].bytes == 0xca0 && s[0].at == 0x930 && s[0].hops.empty() &&
           s[0].only.empty() && !s[0].byte_form);
    EXPECT(s[1].reg == 5 && s[1].slot == 0 && s[1].bytes == 0 && s[1].at == 0);
    EXPECT(s[2].only == "progA" && s[2].reg == 5 && s[2].slot == 9 && s[2].bytes == 0x120);
    EXPECT(s[3].only == "progB" && s[3].reg == 4 && s[3].byte_form && s[3].bytes == 0xc8 && s[3].slot == 6);
    EXPECT(s[3].hops.size() == 2 && s[3].hops[0] == 0x2d0 && s[3].hops[1] == 0x740);
    EXPECT(s[4].only == "progC" && s[4].bytes == 0xc0 && s[4].at == 16 && s[4].hops.size() == 1 &&
           s[4].hops[0] == 0x1e0);
    EXPECT(s[5].reg == 7 && s[5].at == 0x10 && s[5].hops.size() == 1 && s[5].hops[0] == 0x8);
    // A hop must be hex: parsing stops at the first bad entry and keeps the ones before it.
    const auto bad = cp::parse_slots("4/1,8/2>12,5/5");
    EXPECT(bad.size() == 1 && bad[0].reg == 4 && bad[0].slot == 1);
    // A root past 31 is dropped; the list goes on.
    const auto skip = cp::parse_slots("40/1,5/2");
    EXPECT(skip.size() == 1 && skip[0].reg == 5);
}

void heap_records() {
    EXPECT(cp::parse_heap_records(nullptr).empty());
    const auto h = cp::parse_heap_records("progA:4/10:512:12:6,progA:4/10:512:19:6,4/86:16:0:7:2:3");
    EXPECT(h.size() == 3);
    EXPECT(h[0].only == "progA" && h[0].table == 4 && h[0].slot == 10 && h[0].stride == 512 && h[0].dword == 12 &&
           h[0].heap == 6 && h[0].first == ~0u && h[0].count == ~0u);
    EXPECT(h[1].only == "progA" && h[1].dword == 19);
    EXPECT(h[2].only.empty() && h[2].table == 4 && h[2].slot == 86 && h[2].stride == 16 && h[2].heap == 7 &&
           h[2].first == 2 && h[2].count == 3);
    // A dword past the record is refused.
    EXPECT(cp::parse_heap_records("4/10:16:4:6").empty());
}

void limits() {
    const auto all = cp::parse_limit(nullptr);
    EXPECT(all.take(1) && all.take(12345));
    const auto old_style = cp::parse_limit("300");
    EXPECT(old_style.take(300) && !old_style.take(301) && old_style.take(1000));
    const auto ten = cp::parse_limit("0,10");  // 0 first: every one, whatever the rate
    EXPECT(ten.take(7));
    const auto rate = cp::parse_limit("5,10");
    EXPECT(rate.take(5) && !rate.take(6) && rate.take(10) && !rate.take(15) && rate.take(20));
    EXPECT(cp::parse_limit("5,0").every == 1);
}

}  // namespace

int main() {
    slots();
    heap_records();
    limits();
    std::puts("compute_probe_specs: ok");
    return 0;
}
