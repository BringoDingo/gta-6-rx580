#pragma once
// What a console resource heap's buffer V#s resolved to, kept across submissions (LEONIDA_HEAP_ANSWERS_KEEP=1).
//
// Before every submission the slots the title rewrote are fixed up (DeviceState::fix_console_slots). Each distinct V#
// is resolved once per pass (fix_heap_vsharp's `answers`), and those answers were dropped after the pass, so the next
// submission resolved the same words again: ~1,000 resolutions a submission at ~8 us each on the RX 580 (bis67),
// although 69% of the V# halves the title writes were seen before.
//
// An answer depends on the same things a slot record does (console_heap_slot_records.h): the ranges its base and its
// copy name. So the cache keeps each answer as a record of its own (entry e as "slot" e, half 0) and drops exactly the
// answers a change touches, by the same rules a slot is fixed again by:
//   target_gone / source_gone: every answer whose copy / base range overlaps the change;
//   target_added / source_added: the waiting answers (resolved to nothing) whose range overlaps it.
// The caller drops the changes of a submission before its pass, so an answer is never older than the changes the
// pass's slot records are brought up to date with. An answer whose state is none (no V#) is not kept.
// When the cache is full it starts again empty (rare; counted in resets()).
// Portable, standard library only: console_heap_answer_cache_test exercises it without a GPU.
#include "console_heap_slot_records.h"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace leonida {

template <class Key, class Value, class Hash>
class ConsoleHeapAnswerCache {
public:
    using State = ConsoleHeapSlotRecords::State;

    explicit ConsoleHeapAnswerCache(std::size_t capacity = std::size_t(1) << 18) : capacity_(capacity ? capacity : 1) {}

    // The kept answer for `key`, or null.
    const Value* find(const Key& key) {
        const auto it = index_.find(key);
        if (it == index_.end()) {
            ++misses_;
            return nullptr;
        }
        ++hits_;
        return &values_[it->second];
    }

    // Keeps `value` for `key`, resolved as `state` says: [base, base + span) is the V#'s range, `target` its copy's
    // device address (for a waiting answer, a refused copy's address or 0). Replaces an answer already kept for `key`.
    void keep(const Key& key, const Value& value, State state, std::uint64_t base, std::uint64_t span,
              std::uint64_t target) {
        if (state == ConsoleHeapSlotRecords::none) return;
        if (!records_.slots()) records_.reset(capacity_);
        if (!records_.slots()) return;  // no memory for the records: keep nothing
        if (const auto it = index_.find(key); it != index_.end()) {
            values_[it->second] = value;
            records_.set(it->second, 0, state, base, span, target);
            return;
        }
        if (free_.empty() && keys_.size() >= capacity_) {
            clear();  // resets the records too
            ++resets_;
            if (!records_.slots()) return;
        }
        std::uint32_t entry;
        if (!free_.empty()) {
            entry = free_.back();
            free_.pop_back();
            keys_[entry] = key;
            values_[entry] = value;
        } else {
            entry = std::uint32_t(keys_.size());
            keys_.push_back(key);
            values_.push_back(value);
        }
        records_.set(entry, 0, state, base, span, target);
        index_.emplace(key, entry);
    }

    // Drops the answers `changes` touch (see above); returns how many.
    std::size_t drop(const SlotChange* changes, std::size_t count) {
        if (!count || index_.empty()) return 0;
        records_.touched(changes, count, touched_);
        std::size_t n = 0;
        for (const std::uint32_t entry : touched_) {
            if (entry >= keys_.size() || records_.state(entry, 0) == ConsoleHeapSlotRecords::none) continue;
            index_.erase(keys_[entry]);
            records_.clear(entry);
            free_.push_back(entry);
            ++n;
        }
        dropped_ += n;
        return n;
    }

    void clear() {
        index_.clear();
        keys_.clear();
        values_.clear();
        free_.clear();
        if (records_.slots()) records_.reset(capacity_);
    }

    std::size_t size() const { return index_.size(); }
    std::size_t capacity() const { return capacity_; }
    std::uint64_t hits() const { return hits_; }
    std::uint64_t misses() const { return misses_; }
    std::uint64_t dropped() const { return dropped_; }
    std::uint64_t resets() const { return resets_; }

private:
    std::size_t capacity_;
    std::unordered_map<Key, std::uint32_t, Hash> index_;
    std::vector<Key> keys_;
    std::vector<Value> values_;
    std::vector<std::uint32_t> free_;
    ConsoleHeapSlotRecords records_;
    std::vector<std::uint32_t> touched_;
    std::uint64_t hits_ = 0, misses_ = 0, dropped_ = 0, resets_ = 0;
};

}  // namespace leonida
