// leonida::ConsoleHeapAnswerCache (src/console_heap_answer_cache.h): a buffer V#'s answer kept across submissions is
// dropped by exactly the changes that would fix a slot holding it again, so a kept answer always equals a fresh one.
// Portable, CPU only, no game data.
//
// A small model stands in for the device, as in console_heap_slot_records_test: backings (device ranges), alias ranges
// (title VA -> arena offset) and a resolver in DeviceState::vsharp_address's order (an alias first, refused when its
// copy is not backed; then the base as an arena offset). Each change of the model reports the SlotChanges the runtime
// reports for it (DeviceState::backing, alias_changed). After every change the cache drops what it touches, then many
// V#s are looked up: a hit must equal a fresh resolution (else the runtime would write a stale copy address: a GPU page
// fault, or a buffer left null after it came), a miss is resolved and kept.
#include "../src/console_heap_answer_cache.h"

#include <cstdint>
#include <cstdio>
#include <iterator>
#include <map>
#include <random>
#include <vector>

#define EXPECT(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

namespace {

using leonida::ConsoleHeapSlotRecords;
using leonida::SlotChange;

constexpr std::uint64_t kArena = 0x7f0000000000ull;  // the arena's device address

struct Words {
    std::uint64_t base = 0, span = 0;
    bool operator==(const Words&) const = default;
};
struct WordsHash {
    std::size_t operator()(const Words& w) const noexcept { return std::size_t(w.base * 0x9e3779b97f4a7c15ull ^ w.span); }
};
struct Answer {
    std::uint64_t to = 0;  // arena offset the V# was rewritten to, 0: written empty
    bool operator==(const Answer&) const = default;
};
using Cache = leonida::ConsoleHeapAnswerCache<Words, Answer, WordsHash>;

struct Model {
    struct Alias {
        std::uint64_t end, shader;
    };
    std::map<std::uint64_t, std::uint64_t> backings;  // device start -> end
    std::map<std::uint64_t, Alias> aliases;           // title VA -> range
    std::vector<SlotChange> changes;

    bool backed(std::uint64_t address, std::uint64_t span) const {
        auto it = backings.upper_bound(address);
        if (it == backings.begin()) return false;
        --it;
        return address >= it->first && address + span <= it->second;
    }
    std::uint64_t resolve(std::uint64_t base, std::uint64_t span, std::uint64_t& refused) const {
        refused = 0;
        auto it = aliases.upper_bound(base);
        if (it != aliases.begin()) {
            --it;
            if (base >= it->first && base < it->second.end) {
                const std::uint64_t to = it->second.shader + (base - it->first);
                if (base + span > it->second.end || !backed(kArena + to, span)) {
                    refused = to;
                    return 0;
                }
                return to;
            }
        }
        return backed(kArena + base, span) ? base : 0;
    }
    // What fix_vsharp writes and records for `w`.
    void answer(const Words& w, Answer& a, ConsoleHeapSlotRecords::State& state, std::uint64_t& target) const {
        std::uint64_t refused = 0;
        a.to = resolve(w.base, w.span, refused);
        state = a.to ? ConsoleHeapSlotRecords::resolved : ConsoleHeapSlotRecords::waiting;
        target = a.to ? kArena + a.to : refused ? kArena + refused : 0;
    }

    // Backings are separate allocations and never overlap: an add over one is not made.
    void add_backing(std::uint64_t start, std::uint64_t bytes) {
        for (const auto& [lo, hi] : backings)
            if (lo < start + bytes && hi > start) return;
        backings[start] = start + bytes;
        changes.push_back({SlotChange::target_added, start, start + bytes});
        changes.push_back({SlotChange::source_added, start - kArena, start - kArena + bytes});
    }
    void remove_backing(std::map<std::uint64_t, std::uint64_t>::iterator it) {
        changes.push_back({SlotChange::target_gone, it->first, it->second});
        backings.erase(it);
    }
    // As TitleVaAliases: a range added over others replaces them, and each replaced one is reported as removed.
    void add_alias(std::uint64_t va, std::uint64_t bytes, std::uint64_t shader) {
        for (auto it = aliases.begin(); it != aliases.end();) {
            if (it->first < va + bytes && it->second.end > va) {
                const auto gone = it++;
                remove_alias(gone);
            } else {
                ++it;
            }
        }
        aliases[va] = {va + bytes, shader};
        changes.push_back({SlotChange::source_added, va, va + bytes});
    }
    void remove_alias(std::map<std::uint64_t, Alias>::iterator it) {
        const std::uint64_t bytes = it->second.end - it->first;
        changes.push_back({SlotChange::source_gone, it->first, it->second.end});
        changes.push_back({SlotChange::target_gone, kArena + it->second.shader, kArena + it->second.shader + bytes});
        aliases.erase(it);
    }
};

// Looks `w` up as fix_heap_vsharp does with the cache on; false when a kept answer differs from a fresh one.
bool look_up(Cache& cache, const Model& model, const Words& w) {
    Answer fresh;
    ConsoleHeapSlotRecords::State state;
    std::uint64_t target;
    model.answer(w, fresh, state, target);
    if (const Answer* kept = cache.find(w)) return *kept == fresh;
    cache.keep(w, fresh, state, w.base, w.span, target);
    return true;
}

int deterministic() {
    Model model;
    Cache cache;
    const Words w{0x1000, 256};
    // Nothing backs it: kept as waiting.
    EXPECT(look_up(cache, model, w));
    EXPECT(cache.size() == 1 && cache.misses() == 1);
    // A backing elsewhere touches nothing.
    model.add_backing(kArena + 0x100000, 0x1000);
    EXPECT(cache.drop(model.changes.data(), model.changes.size()) == 0);
    model.changes.clear();
    // A backing under its base wakes the waiting answer.
    model.add_backing(kArena + 0x0, 0x10000);
    EXPECT(cache.drop(model.changes.data(), model.changes.size()) == 1);
    model.changes.clear();
    EXPECT(look_up(cache, model, w));
    EXPECT(cache.find(w) && cache.find(w)->to == 0x1000);
    // An addition near a resolved answer leaves it.
    model.add_backing(kArena + 0x20000, 0x1000);
    EXPECT(cache.drop(model.changes.data(), model.changes.size()) == 0);
    model.changes.clear();
    // Its backing going drops it.
    model.remove_backing(model.backings.find(kArena + 0x0));
    EXPECT(cache.drop(model.changes.data(), model.changes.size()) == 1);
    model.changes.clear();
    EXPECT(cache.size() == 0);
    // An alias whose copy is not backed: waiting on the copy's address, woken by a backing there.
    const Words v{0x5'0000'0000ull, 64};
    model.add_alias(v.base, 0x1000, 0x300000);
    model.changes.clear();
    EXPECT(look_up(cache, model, v));
    EXPECT(cache.find(v)->to == 0);
    model.add_backing(kArena + 0x300000, 0x1000);
    EXPECT(cache.drop(model.changes.data(), model.changes.size()) == 1);
    model.changes.clear();
    EXPECT(look_up(cache, model, v));
    EXPECT(cache.find(v)->to == 0x300000);
    // The alias removed: dropped by its base and by its copy.
    model.remove_alias(model.aliases.find(v.base));
    EXPECT(cache.drop(model.changes.data(), model.changes.size()) == 1);
    model.changes.clear();
    EXPECT(look_up(cache, model, v));
    EXPECT(cache.find(v)->to == 0);
    return 0;
}

int full_cache_starts_again() {
    Model model;
    Cache cache(8);
    for (std::uint64_t i = 0; i < 20; ++i) EXPECT(look_up(cache, model, Words{0x1000 * (i + 1), 16}));
    EXPECT(cache.size() <= 8);
    EXPECT(cache.resets() >= 2);
    // Still right after starting again.
    model.add_backing(kArena, 0x100000);
    cache.drop(model.changes.data(), model.changes.size());
    model.changes.clear();
    for (std::uint64_t i = 0; i < 20; ++i) EXPECT(look_up(cache, model, Words{0x1000 * (i + 1), 16}));
    for (std::uint64_t i = 0; i < 20; ++i) EXPECT(look_up(cache, model, Words{0x1000 * (i + 1), 16}));
    return 0;
}

// `drop` false: the cache never drops anything, and the run must find a stale answer (the check can fail at all).
int randomized(std::uint32_t seed, std::size_t capacity, bool drop = true) {
    std::mt19937_64 rng(seed);
    const auto pick = [&](std::uint64_t n) { return std::uniform_int_distribution<std::uint64_t>(0, n - 1)(rng); };
    Model model;
    Cache cache(capacity);
    // A pool of V#s, as the title writes the same words into many slots: arena offsets and title VAs, a few spans.
    std::vector<Words> pool;
    for (int i = 0; i < 400; ++i) {
        const std::uint64_t span = std::uint64_t(16) << pick(14);
        const std::uint64_t base = pick(2) ? pick(64) * 0x10000 + pick(16) * 0x100   // arena offset
                                           : 0x5'0000'0000ull + pick(64) * 0x10000;   // title VA
        pool.push_back({base, span});
    }
    std::uint64_t hits_before = 0;
    for (int step = 0; step < 3000; ++step) {
        switch (pick(4)) {
            case 0: model.add_backing(kArena + pick(64) * 0x10000, (pick(8) + 1) * 0x10000); break;
            case 1:
                if (!model.backings.empty()) model.remove_backing(std::next(model.backings.begin(), long(pick(model.backings.size()))));
                break;
            case 2: model.add_alias(0x5'0000'0000ull + pick(64) * 0x10000, (pick(4) + 1) * 0x10000, pick(64) * 0x10000); break;
            default:
                if (!model.aliases.empty()) model.remove_alias(std::next(model.aliases.begin(), long(pick(model.aliases.size()))));
                break;
        }
        // Before a submission's pass: what changed since the last one.
        if (drop) cache.drop(model.changes.data(), model.changes.size());
        model.changes.clear();
        for (int i = 0; i < 60; ++i) {
            if (!look_up(cache, model, pool[pick(pool.size())])) {
                if (!drop) return 0;  // found, as it must be
                std::fprintf(stderr, "seed %u capacity %zu step %d: a kept answer is stale\n", seed, capacity, step);
                return 1;
            }
        }
        hits_before = cache.hits();
    }
    if (!drop) {
        std::fprintf(stderr, "seed %u: a cache that never drops was never caught stale\n", seed);
        return 1;
    }
    EXPECT(hits_before > 0);
    std::printf("seed %u capacity %zu: %llu hits, %llu misses, %llu dropped, %llu resets\n", seed, capacity,
                static_cast<unsigned long long>(cache.hits()), static_cast<unsigned long long>(cache.misses()),
                static_cast<unsigned long long>(cache.dropped()), static_cast<unsigned long long>(cache.resets()));
    return 0;
}

}  // namespace

int main() {
    if (deterministic()) return 1;
    if (full_cache_starts_again()) return 1;
    for (std::uint32_t seed = 1; seed <= 6; ++seed)
        if (randomized(seed, seed & 1 ? 1u << 18 : 64)) return 1;
    if (randomized(7, 1u << 18, false)) return 1;
    std::printf("console_heap_answer_cache: ok\n");
    return 0;
}
