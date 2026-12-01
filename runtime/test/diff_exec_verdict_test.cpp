// The differential-execution verdict (src/diff_exec_verdict.h) without a GPU. No game data.
#include "../src/diff_exec_verdict.h"

#include <cstdio>
#include <cstring>

#define CHECK(condition) do {                                    \
    if (!(condition)) {                                          \
        std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
        return 1;                                                \
    }                                                            \
} while (0)

using namespace leonida::diff_exec;

int main() {
    Counts c;
    // Nothing written inside the window, nothing different: says nothing about the program.
    CHECK(decide(c) == Verdict::no_arena_writes);
    // Old wrote, new left the same bytes: same.
    c.wrote = 100;
    CHECK(decide(c) == Verdict::same);
    // The same, but the window did not cover the arena: never a confident "same".
    c.truncated = true;
    CHECK(decide(c) == Verdict::incomplete);
    c.wrote = 0;
    CHECK(decide(c) == Verdict::incomplete);
    c.truncated = false;
    // A deliberately wrong module: new writes where old does not, leaves out what old wrote, or writes other values.
    for (int kind = 0; kind < 3; ++kind) {
        Counts d;
        d.wrote = 100;
        (kind == 0 ? d.extra : kind == 1 ? d.missing : d.value) = 1;
        CHECK(decide(d) == Verdict::mismatch);
        // One wrong dword is a mismatch however much the old module jitters elsewhere (the old count-only rule called
        // this noise).
        d.unstable = 5000;
        CHECK(decide(d) == Verdict::mismatch);
        // And it stays one when the window was cut: a difference found is a difference.
        d.truncated = true;
        CHECK(decide(d) == Verdict::mismatch);
    }
    // The old module disagrees with itself on everything it wrote: cannot judge.
    Counts u;
    u.wrote = 50;
    u.unstable = 50;
    CHECK(decide(u) == Verdict::unstable);
    u.unstable = 10;
    CHECK(decide(u) == Verdict::same);
    // Only jitter, nothing written the first time.
    Counts j;
    j.unstable = 3;
    CHECK(decide(j) == Verdict::unstable);
    CHECK(real_differences(j) == 0);
    // Names are the ones the log prints.
    CHECK(std::strcmp(name(Verdict::mismatch), "MISMATCH") == 0);
    CHECK(std::strcmp(name(Verdict::not_comparable), "not-comparable") == 0);
    std::puts("diff_exec_verdict: ok");
    return 0;
}
