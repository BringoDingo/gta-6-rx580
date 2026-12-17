// leonida::gpu_profile::split_gap (src/gpu_profile.h): each gap between two timed submissions on a VkQueue is charged
// to the cause that held the GPU, in order of time, and the parts add up to the gap. Portable, CPU only, no game data.
#include "../src/gpu_profile.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#define EXPECT(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

namespace {

using leonida::gpu_profile::IdleSplit;
using leonida::gpu_profile::split_gap;
using leonida::gpu_profile::Submit;

Submit timed(std::int64_t taken, std::int64_t submitted, std::int64_t start, bool waits = false) {
    Submit s;
    s.taken = taken;
    s.submitted = submitted;
    s.start = start;
    s.end = start + 10;
    s.timed = true;
    s.work = true;
    s.waits = waits;
    s.harvested = true;
    return s;
}

bool same(double a, double b) { return std::fabs(a - b) < 1e-9; }

}  // namespace

int main() {
    const std::vector<Submit> none;
    {  // The GPU finished at 100; the thread took the next up at 150, submitted it at 170, the GPU began it at 180.
        IdleSplit i;
        split_gap(100, none, timed(150, 170, 180), 1000, i);
        EXPECT(same(i.before_taken, 50) && same(i.preparing, 20) && same(i.other, 10));
        EXPECT(same(i.semaphore, 0) && same(i.untimed, 0) && same(i.total(), 80));
        EXPECT(i.gaps == 1 && i.long_gaps == 0 && same(i.longest, 80));
    }
    {  // Submitted before the GPU finished the previous one, waiting for a value not yet reached: all semaphore.
        IdleSplit i;
        split_gap(100, none, timed(50, 60, 130, true), 1000, i);
        EXPECT(same(i.semaphore, 30) && same(i.total(), 30));
    }
    {  // Submitted in time with nothing to wait for: other.
        IdleSplit i;
        split_gap(100, none, timed(50, 60, 105), 1000, i);
        EXPECT(same(i.other, 5) && same(i.total(), 5));
    }
    {  // Late, and then a wait: the late part is the thread's, the rest the semaphore's.
        IdleSplit i;
        split_gap(100, none, timed(120, 140, 200, true), 1000, i);
        EXPECT(same(i.before_taken, 20) && same(i.preparing, 20) && same(i.semaphore, 60) && same(i.total(), 100));
    }
    {  // An untimed submission with a command buffer ran in between: the whole gap is untimed work.
        std::vector<Submit> between(1);
        between[0].submitted = 110;
        between[0].work = true;
        IdleSplit i;
        split_gap(100, between, timed(150, 170, 300), 1000, i);
        EXPECT(same(i.untimed, 200) && same(i.total(), 200));
    }
    {  // A signal-only submission in between waited for an unreached value: the queue waited behind it.
        std::vector<Submit> between(1);
        between[0].submitted = 90;
        between[0].waits = true;
        IdleSplit i;
        split_gap(100, between, timed(50, 60, 140), 1000, i);
        EXPECT(same(i.semaphore, 40) && same(i.total(), 40));
    }
    {  // No gap (the GPU began the next before the previous ended, as clocks round): nothing charged, no gap counted.
        IdleSplit i;
        split_gap(100, none, timed(50, 60, 95), 1000, i);
        split_gap(100, none, timed(50, 60, 100), 1000, i);
        EXPECT(i.gaps == 0 && same(i.total(), 0));
    }
    {  // A start a little before the submit time (calibration error): preparing stops at the start; the parts still sum.
        IdleSplit i;
        split_gap(100, none, timed(110, 160, 150), 1000, i);
        EXPECT(same(i.before_taken, 10) && same(i.preparing, 40) && same(i.total(), 50));
    }
    {  // A submission not taken up by the submitting thread (taken 0): late time is all preparing.
        IdleSplit i;
        Submit s = timed(0, 130, 150);
        split_gap(100, none, s, 1000, i);
        EXPECT(same(i.before_taken, 0) && same(i.preparing, 30) && same(i.other, 20));
    }
    {  // Long gaps are counted against the threshold and the longest is kept across gaps.
        IdleSplit i;
        split_gap(0, none, timed(0, 0, 2500), 1000, i);
        split_gap(3000, none, timed(0, 0, 3400), 1000, i);
        EXPECT(i.gaps == 2 && i.long_gaps == 1 && same(i.longest, 2500) && same(i.other, 2900));
    }
    {  // The site table: calls counted per tag, the time in the call and at the compile gate summed, the longest kept.
        leonida::gpu_profile::SiteTable table;
        EXPECT(table.text(1000).empty() && table.total_calls() == 0);
        table.add('S', true, 2000, 500);
        table.add('S', true, 6000, 0);
        table.add('U', true, 1000, 250);
        table.add('P', true, 4000, 0);
        table.add('K', false, 3000, 0);
        table.add('?', false, 10, 0);  // any other tag: "other"
        EXPECT(table.total_calls() == 6);
        using leonida::gpu_profile::site_bind_geometry;
        EXPECT(table.sites[site_bind_geometry].calls == 2 && table.sites[site_bind_geometry].call_ticks == 8000);
        EXPECT(table.sites[site_bind_geometry].gate_ticks == 500 && table.sites[site_bind_geometry].longest_ticks == 6000);
        EXPECT(table.sites[leonida::gpu_profile::site_other].calls == 1 && table.sites[leonida::gpu_profile::site_present_call].with_work == 0);
        const std::string text = table.text(1000);  // 1000 ticks a millisecond
        EXPECT(text.find("sparse bind (geometry pages): 2 calls (2 with a command buffer), 8.0 ms in the call (0.5 ms waiting for the compile gate), longest 6.00 ms") != std::string::npos);
        EXPECT(text.find("image upload: 1 calls") != std::string::npos && text.find("vkQueuePresentKHR: 1 calls (0 with") != std::string::npos);
        EXPECT(text.find("sparse bind (resources)") == std::string::npos);  // no calls: not listed
        table.clear();
        EXPECT(table.total_calls() == 0 && table.text(1000).empty());
    }
    std::printf("gpu_profile_idle: ok\n");
    return 0;
}
