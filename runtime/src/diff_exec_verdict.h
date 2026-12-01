#pragma once
// LOCAL DIAGNOSTIC (differential execution, docs/rx580/DIFF_EXEC.md): the verdict of one job from its counters, kept
// apart from the GPU code so it can be tested without a device (test/diff_exec_verdict_test.cpp).
//
// A job runs one library program four times on the same memory: the old module (twice) and the new one. The compare
// pass counts, per dword of the compared window:
//   wrote     the old module's first run changed it (P != O1)
//   unstable  the old module's two runs disagree (O1 != O2): non-deterministic, left out of the comparison
//   extra     the new run changed it and the old did not (P == O1, N != O1)
//   missing   the old run changed it and the new one did not (P != O1, N == P)
//   value     both changed it, to different values (N != O1, N != P)
//   low8      of `value`, those that differ only in the low 8 bits
// extra + missing + value are the real differences: places where new differs from old and old is repeatable.

#include <cstdint>

namespace leonida::diff_exec {

struct Counts {
    std::uint32_t wrote = 0;
    std::uint32_t unstable = 0;
    std::uint32_t extra = 0;
    std::uint32_t missing = 0;
    std::uint32_t value = 0;
    std::uint32_t low8 = 0;
    // The comparison did not cover everything the module could have written: the window ends below the arena's
    // high-water mark. Writes above it (and into the descriptor heaps) were not looked at.
    bool truncated = false;
};

enum class Verdict : std::uint8_t {
    same,             // old wrote something and new left the same bytes
    no_arena_writes,  // old wrote nothing inside the window: says nothing about the program
    mismatch,         // new differs from a repeatable old at one or more dwords
    unstable,         // the old module differs from itself on most of what it wrote: cannot judge
    incomplete,       // no difference found, but the window did not cover the arena: not a "same"
    not_comparable,   // the two modules cannot share one pipeline layout (set by the caller, never by decide)
};

inline constexpr std::uint32_t real_differences(const Counts& c) { return c.extra + c.missing + c.value; }

inline Verdict decide(const Counts& c) {
    // A difference found is a difference, whether or not the window was complete.
    if (real_differences(c) > 0) return Verdict::mismatch;
    if (c.truncated) return Verdict::incomplete;
    if (c.wrote == 0 && c.unstable == 0) return Verdict::no_arena_writes;
    // The old module disagreed with itself on at least as many dwords as it wrote: nothing to compare against.
    if (c.unstable > 0 && c.unstable >= c.wrote) return Verdict::unstable;
    return Verdict::same;
}

inline const char* name(Verdict v) {
    switch (v) {
    case Verdict::same: return "same";
    case Verdict::no_arena_writes: return "no-arena-writes";
    case Verdict::mismatch: return "MISMATCH";
    case Verdict::unstable: return "unstable";
    case Verdict::incomplete: return "incomplete";
    case Verdict::not_comparable: return "not-comparable";
    }
    return "?";
}

}  // namespace leonida::diff_exec
