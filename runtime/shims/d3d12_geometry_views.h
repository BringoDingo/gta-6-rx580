#pragma once

#include "d3d12_title_buffer_windows.h"
#include "d3d12_geometry_pages.h"
#include "../src/memory_breakdown.h"
#include "../src/title_geometry_watch.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <shared_mutex>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rt::d3d12 {

// One persistent copy for each geometry extent, in device-local memory (or system memory: LEONIDA_GEOMETRY_HOST). The console heap retains its original indices.
// Every CPU mapping of a source tile is watched; a physical remap changes which aliases must be watched.
// Views whose title range is released are retired immediately and their backing storage is reclaimed once
// in-flight GPU submissions up to their retire ticket have completed; previously cap-refused ranges retry
// once budget has been freed.
// LOCAL (LEONIDA_GEOMETRY_SHARE=1): a request lying wholly inside a copy that exists is answered by an address inside
// that copy, where the caller allows it, and takes no memory. Such a shared answer goes when its copy is retired.
// LOCAL (LEONIDA_GEOMETRY_PAGES, stage 1, d3d12_geometry_pages.h): a view the GPU reads is not copied at all but
// answered by its place in a window over title memory, where each 64 KiB page has one slot however many views cover it.
// 2: every view the GPU is not known to write; 1: only views known to be read. The others, and ones a window cannot
// take, keep a copy of their own as before.
// LOCAL (LEONIDA_GEOMETRY_PAGES_SHIFT=1, with pages on): a view whose address is k = 1..3 past a multiple of 4 is
// answered from a page store of its own for that k, whose page P holds the title's bytes [P + k, P + k + 64 KiB).
// Its address there is a multiple of 4 and holds the view's first byte, as the start of a copy of its own does.
enum class GeometryCopy { copied, unreadable, interrupted };
// What a caller does with resolve()'s answer: `written` if the GPU may write through it (its own copy then); `read` if
// the call that made the view says it is only read; `unknown` if it does not say (a V# in the console's own tables).
enum class GeometryUse { written, unknown, read };
// Why a request that came while pages were on got a copy of its own.
enum GeometryOwnReason : unsigned {
    own_written, own_unknown, own_unaligned, own_too_large, own_no_window, own_no_room, own_reasons
};

class GeometryViews {
    using Address = std::uintptr_t;
    using Key = std::pair<Address, std::size_t>;
    static constexpr auto tile_size = leonida::geometry_writes::tile_size;
    static constexpr std::size_t copy_alignment = 16;  // of every copy (TitleBufferWindows, a device-local request)
    using Cell = leonida::geometry_writes::Cell;
    struct NoopRetire {
        void operator()(Address, std::size_t, VkDeviceSize) const noexcept {}
    };
    struct NoCopy {};
    struct View {
        Address source{};
        std::size_t size{};
        std::uint8_t* dst{};
        VkDeviceSize va{};
        VkDeviceAddress bda{};
        bool ready{}, zeroed{}, alive{};
        std::vector<std::pair<Key, VkDeviceSize>> shares;  // requests answered inside this copy, and the address of each
        bool paged{};  // no copy of its own (dst null): va lies in a window of the page store
        std::uint8_t shift{};  // paged: which store (title byte a is at a - shift in it)
    };
    struct Tile {
        Cell* primary{};
        std::uint64_t mapping{}, version{};
        std::vector<std::pair<Address, Cell*>> peers;
        std::vector<std::size_t> views;
        bool retry = false;
    };
    struct FastEntry {
        VkDeviceSize va{};
        std::uint64_t refused_at{};  // free_generation_ when refused (only meaningful when va == 0)
        bool shared{};               // va lies inside another request's copy
    };
    struct Share {
        std::size_t view{};
        VkDeviceSize va{};
    };
    struct Retired {
        VkDeviceSize va{};
        std::size_t size{};
        std::uint64_t ticket{};  // kAfterExecutes until execute_end() stamps it
        std::uint64_t epoch{};   // the last execute begun when it was retired (kAfterExecutes only)
    };
    std::uint64_t cap_override_{};
    mutable std::mutex mutex_;
    std::mutex refresh_mutex_;  // refresh() only, held for its whole run, before mutex_
    TitleBufferWindows pool_;
    std::map<Key, std::size_t> keys_;  // live views with a copy of their own
    GeometryPages pages_;
    // LEONIDA_GEOMETRY_PAGES_SHIFT: stores for shifts 1, 2 and 3. On the heap: a store is large (its published windows).
    std::unique_ptr<std::array<GeometryPages, 3>> shifted_stores_{std::make_unique<std::array<GeometryPages, 3>>()};
    std::array<GeometryPages, 3>& shifted_{*shifted_stores_};
    bool shift_{shift_setting()};
    std::uint64_t shift_views_[3]{}, shift_view_bytes_[3]{};
    unsigned paging_{paging_setting()};  // LEONIDA_GEOMETRY_PAGES' level, 0 off
    std::map<Key, std::size_t> page_keys_;  // live views answered from pages (changed as keys_ is)
    std::uint64_t page_views_{}, page_view_bytes_{}, page_copies_{};
    std::atomic<std::uint64_t> bind_failures_{};  // counted under the submit lock, so not under mutex_
    std::uint64_t own_count_[own_reasons]{}, own_bytes_[own_reasons]{};  // own copies made while pages were on
    // What resolve() and find() answer for a key already seen (va == 0 when refused), readable without mutex_:
    // refresh() holds mutex_ for its whole pass over the watched tiles (up to tens of milliseconds a submission),
    // and the title's Subrender workers resolve their root views while they record (SetGraphicsRoot*View), so they
    // waited for it (speed-26). Written under mutex_ and then fast_mutex_ (in that order), read under fast_mutex_
    // alone. A refused entry records free_generation_ at refusal so resolve() short-circuits while nothing has been
    // freed and retries automatically after reap() returns budget.
    struct KeyHash {
        std::size_t operator()(const Key& k) const {
            return std::hash<std::uint64_t>{}(std::uint64_t(k.first) * 0x9E3779B97F4A7C15ull ^ k.second);
        }
    };
    std::map<Key, std::uint64_t> refused_;  // key -> free_generation_ at refusal (under mutex_)
    std::size_t max_view_bytes_{};          // largest size of any view ever created (under mutex_)
    std::size_t max_refused_bytes_{};       // largest size of any refused key (under mutex_)
    std::uint64_t oversize_refusals_{};     // resolves refused by view_limit() (under mutex_)
    std::uint64_t large_views_{};           // views of 32 MiB or more copied (under mutex_)
    bool share_{share_setting()};
    std::map<Key, Share> shared_;           // keys answered inside a live view (under mutex_)
    std::uint64_t share_answers_{}, share_bytes_{};  // requests answered so, and the bytes they did not copy
    // What the copies made hold twice, counted whether or not sharing is on: bytes of new copies that other live copies
    // held already, and new copies that lay wholly inside one (what sharing would have answered).
    std::uint64_t copied_bytes_{}, held_bytes_{}, inside_copies_{}, inside_bytes_{};
    std::vector<std::pair<Address, Address>> held_scratch_;
    // keys_, views_ (the vector itself, and each live view's source, size, dst, va, bda and alive) and by_address_
    // change only under mutex_ and then structure_mutex_ exclusively. lookup() and find() read them under
    // structure_mutex_ shared, so they do not wait for a refresh() in progress (which holds mutex_ and changes only a
    // view's ready/zeroed flags and its bytes), on the submit thread's heaps refresh among others.
    mutable std::shared_mutex structure_mutex_;
    mutable std::shared_mutex fast_mutex_;
    std::unordered_map<Key, FastEntry, KeyHash> fast_;
    void publish(const Key& key, VkDeviceSize va, std::uint64_t refused_at = 0, bool shared = false) {  // mutex_ held
        std::unique_lock lock(fast_mutex_);
        fast_[key] = {va, refused_at, shared};
    }
    // A refusal, for the lock-free answer. Not published over a shared answer, which stands for the callers that accept
    // it, nor (sharing on) for a caller that does not: one that does may still be answered inside a copy.
    void publish_refusal(const Key& key, std::uint64_t generation, bool may_share) {  // mutex_ held
        if (!shared_.contains(key) && !page_keys_.contains(key) && (may_share || !(share_ || paging_)))
            publish(key, 0, generation);
    }
    bool fast_find(const Key& key, VkDeviceSize& va) const {
        std::shared_lock lock(fast_mutex_);
        const auto it = fast_.find(key);
        if (it == fast_.end()) return false;
        va = it->second.va;
        return true;
    }
    bool fast_find_resolve(const Key& key, VkDeviceSize& va, bool may_share) const {
        std::shared_lock lock(fast_mutex_);
        const auto it = fast_.find(key);
        if (it == fast_.end() || (it->second.shared && !may_share)) return false;
        if (it->second.va == 0 && it->second.refused_at != free_generation_.load(std::memory_order_acquire))
            return false;
        va = it->second.va;
        return true;
    }
    std::vector<View> views_;
    std::vector<std::size_t> free_ids_;
    std::size_t live_views_{};
    bool refreshing_{};
    std::map<VkDeviceAddress, std::size_t> by_address_;
    std::map<Address, Tile> tiles_;
    std::vector<Retired> retired_;
    std::atomic<std::size_t> retired_count_{0};
    // The ExecuteCommandLists replays in progress (execute_begin/execute_end), by the serial each began with. A view
    // retired at kAfterExecutes may be named by any of them: by a list recorded before the retirement, or by a console
    // heap slot their before_execute_ translated. It gets its retire ticket only once all of them have recorded their
    // submissions, so a ticket read then covers them, however many tickets a replay records and on whichever queue.
    std::mutex execute_mutex_;  // a leaf lock
    std::uint64_t execute_serial_{};
    std::vector<std::uint64_t> executing_;
    std::atomic<bool> unstamped_{false};
    leonida::geometry_writes::ReleaseQueue releases_;
    std::atomic<std::uint64_t> free_generation_{0};
    std::uint64_t serial_{}, bytes_{}, cap_refusals_{}, allocation_failures_{}, ready_{}, uploads_{}, uploaded_{};
    std::uint64_t submissions_{}, dirty_refreshes_{}, refilled_{}, tile_fills_{};
    std::uint64_t evicted_{}, reaped_{}, retries_succeeded_{}, final_copies_{};
    std::unordered_map<Address, std::size_t> tile_reads_;  // refresh(): offset in tile_scratch_, SIZE_MAX unreadable
    // refresh() scratch: per view, whether it waits on a tile (pinned), is filled whole, was touched, was counted;
    // and the tiles found written, in address order.
    enum : std::uint8_t { kPinned = 1, kWhole = 2, kTouched = 4, kCounted = 8 };
    std::vector<std::uint8_t> marks_;
    std::vector<Address> written_vas_;
    std::vector<std::uint8_t> tile_scratch_;
    std::chrono::steady_clock::duration refresh_time_{};
    struct Window {  // since the last periodic line
        std::uint64_t refreshes = 0, tiles = 0, views = 0, bytes = 0;
        std::chrono::steady_clock::duration time{};
        std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    } window_;
    std::uint64_t cleared_{};
    bool retry_{};

public:
    // LEONIDA_GEOMETRY_STALE_CHECK for this instance alone (tests): every `seconds` (0: off), `tiles` a check.
    void set_stale_check(double seconds, std::size_t tiles) {
        std::lock_guard lock(mutex_);
        stale_seconds_ = seconds;
        stale_budget_ = tiles;
    }
    // What the stale checks found, summed: tiles that changed unseen, those copied again since, tiles whose copies
    // differed from title memory when it was readable again, and checks made.
    struct StaleCounts {
        std::uint64_t checks, stale, caught_up, recommit_differ;
    };
    StaleCounts stale_counts() const {
        std::lock_guard lock(mutex_);
        return {stale_checks_, stale_open_, stale_caught_, stale_recommit_differ_};
    }
    // What the checks of LEONIDA_GEOMETRY_PAGES_CHECK found, summed.
    struct PageCheck {
        std::uint64_t checks, parts, gpu_parts, gpu_bytes, unseen_parts, unseen_bytes, main_parts, main_differ;
    };

private:
    // LOCAL DIAGNOSTIC (LEONIDA_GEOMETRY_PAGES_CHECK=1): every few seconds, at the start of a refresh, the shifted
    // slots against what was copied into them (kept_) and against the title's memory. A slot that no longer holds what
    // was copied was written by the GPU; title memory that no longer holds it, on a tile the watch calls unwritten, was
    // written unseen. Main store pages keep no such record: a sample of them is only compared with the title's memory.
    std::chrono::milliseconds check_every_{check_setting() ? 5000 : -1};  // negative: off
    std::chrono::steady_clock::time_point checked_{};
    // By slot page address | shift: two 64 KiB, the bytes last copied into the slot, then the slot as last looked at.
    std::unordered_map<Address, std::unique_ptr<std::uint8_t[]>> kept_;
    std::vector<std::uint8_t> check_scratch_;
    PageCheck check_{};
    std::size_t check_gpu_lines_{}, check_unseen_lines_{}, check_main_lines_{}, check_cursor_{};

    // The bytes [into, into + size) of a shifted slot were just copied there.
    void keep(unsigned shift, Address slot, const GeometryPages::Page& page, std::size_t into, std::size_t size) {
        if (check_every_.count() < 0 || !shift) return;
        auto& k = kept_[slot | shift];
        if (!k) k = std::make_unique<std::uint8_t[]>(2 * tile_size);
        std::memcpy(k.get() + into, page.data + into, size);
        std::memcpy(k.get() + tile_size + into, k.get() + into, size);
    }
    struct Differing {
        std::size_t first, bytes;
    };
    static Differing differing(const std::uint8_t* a, const std::uint8_t* b, std::size_t size) {
        Differing d{size, 0};
        if (!std::memcmp(a, b, size)) return d;
        for (std::size_t i = 0; i < size; ++i)
            if (a[i] != b[i]) {
                if (!d.bytes) d.first = i;
                ++d.bytes;
            }
        return d;
    }
    // One difference, with the views that read its first byte.
    void check_line(const char* what, unsigned shift, Address title, std::size_t bytes, const std::uint8_t* held,
                    const std::uint8_t* other, std::size_t room) const {  // mutex_ held
        char text[640];
        int n = std::snprintf(text, sizeof(text), "[rt] geometry check: %s, shift %u, %zu bytes from title 0x%llx; slot",
                              what, shift, bytes, static_cast<unsigned long long>(title));
        const auto add = [&](const char* format, auto... values) {
            if (n >= 0 && std::size_t(n) < sizeof(text)) n += std::snprintf(text + n, sizeof(text) - n, format, values...);
        };
        for (std::size_t i = 0; i < (std::min)(room, std::size_t(12)); ++i) add(" %02x", unsigned(held[i]));
        add(", %s", "other");
        for (std::size_t i = 0; i < (std::min)(room, std::size_t(12)); ++i) add(" %02x", unsigned(other[i]));
        add("%s", "; views:");
        if (const auto tile = tiles_.find(title & ~(tile_size - 1)); tile != tiles_.end()) {
            unsigned listed = 0, over = 0;
            for (const auto id : tile->second.views) {
                const View& v = views_[id];
                if (!v.alive || title < v.source || title - v.source >= v.size) continue;
                ++over;
                if (listed < 6) {
                    ++listed;
                    add(" 0x%llx+%zu(%s%u)", static_cast<unsigned long long>(v.source), v.size,
                        v.paged ? "page " : "own ", unsigned(v.source % 4));
                }
            }
            add(" of %u", over);
        }
        std::fprintf(stderr, "%s\n", text);
    }
    // LOCAL DIAGNOSTIC (LEONIDA_GEOMETRY_STALE_CHECK=<seconds>[,<tiles>], default tiles 2048): stale copies. Every
    // <seconds>, at the start of a refresh, the next <tiles> watched tiles (a cursor walks them all in turn) are read
    // from title memory and hashed while the watch calls them unwritten since their last copy. A refresh copies a
    // tile only when the watch reports a write (update()), so a tile whose bytes change while its write version stays
    // the same was written unseen, and every copy over it (its page, the views of their own) keeps the old bytes until
    // some later write is seen. Logged once per tile: "[rt] geometry stale:", with the copies over it, when it was
    // last copied (-1: before the check knew), and the window the unseen write fell in; "[rt] geometry stale caught
    // up:" when a later write is seen and refresh copies it again. A paged tile's page is also compared with title
    // memory directly. Tiles left for retry over 10 s (a write seen but not yet copied) are logged once with their views,
    // and again when they leave retry. A tile title memory cannot be read (decommitted, or no access) is counted by why;
    // when it can be read again its copies are compared with what the title then holds, since a recommit the watch
    // does not see would leave them stale.
    struct StaleTile {
        std::uint64_t version{}, hash{};
        double since{-1}, copied{-1};  // since: when this hash was first taken at this version
        bool open{};                   // reported stale and not copied again yet
        double retry_since{-1};
        bool retry_logged{};
        double unreadable_since{-1};  // could not be read from title memory since then (decommitted, or no access)
    };
    // The views over a tile, as " 0x<source>+0x<size>[(paged)]", at most `most` of them (mutex_ held).
    std::string stale_views(const Tile& tile, std::size_t most) const {
        std::string out;
        char item[64];
        std::size_t listed = 0;
        for (const auto id : tile.views) {
            if (id >= views_.size() || !views_[id].alive) continue;
            if (++listed > most) break;
            const View& v = views_[id];
            std::snprintf(item, sizeof(item), " 0x%llx+0x%zx%s", static_cast<unsigned long long>(v.source), v.size,
                          v.paged ? "(paged)" : "");
            out += item;
        }
        return out;
    }
    std::unordered_map<Address, StaleTile> stale_;
    std::vector<std::uint8_t> stale_scratch_;
    std::chrono::steady_clock::time_point stale_checked_{}, stale_start_{std::chrono::steady_clock::now()};
    Address stale_cursor_{};
    std::uint64_t stale_checks_{}, stale_tiles_{}, stale_open_{}, stale_caught_{}, stale_pages_differ_{},
        stale_recommit_differ_{};
    std::size_t stale_lines_{}, unreadable_lines_{};
    std::set<Address> unreadable_logged_;  // starts of unreadable runs already logged
    // A run of neighbouring tiles title memory could not be read for, built as the check walks (in address order).
    struct UnreadableRun {
        Address start{}, end{};
        GeometryCopy why{};
        std::size_t views{};
        std::string first_views;
    } run_{};
    void unreadable_tile(Address va, GeometryCopy why, const Tile& tile, double t) {
        if (run_.end == va && run_.why == why) {
            run_.end = va + tile_size;
            run_.views += tile.views.size();
            return;
        }
        flush_unreadable(t);
        run_ = {va, va + tile_size, why, tile.views.size(), stale_views(tile, 4)};
    }
    // Each unreadable run is logged once (by its start), with its views, so a broken run's tower geometry can be
    // looked for in the tiles the check cannot see.
    void flush_unreadable(double t) {
        if (run_.end > run_.start && unreadable_lines_ < 1500 && unreadable_logged_.insert(run_.start).second) {
            ++unreadable_lines_;
            std::fprintf(stderr, "[rt] geometry stale unreadable: [0x%llx, 0x%llx) %llu tiles at t=%.1f s, %s, %zu views "
                         "over them, first:%s\n", static_cast<unsigned long long>(run_.start),
                         static_cast<unsigned long long>(run_.end),
                         static_cast<unsigned long long>((run_.end - run_.start) / tile_size), t,
                         run_.why == GeometryCopy::unreadable ? "not committed" :
                         run_.why == GeometryCopy::interrupted ? "interrupted" : "written while read",
                         run_.views, run_.first_views.c_str());
        }
        run_ = {};
    }
    struct StaleSetting {
        double seconds = 0;  // 0: off
        std::size_t tiles = 2048;
    };
    static const StaleSetting& stale_setting() {
        static const StaleSetting value = [] {
            StaleSetting out;
            const char* v = std::getenv("LEONIDA_GEOMETRY_STALE_CHECK");
            if (!v || !*v) return out;
            char* end = nullptr;
            out.seconds = std::strtod(v, &end);
            if (end && *end == ',') out.tiles = std::max<std::size_t>(1, std::strtoull(end + 1, nullptr, 10));
            if (!(out.seconds > 0)) out.seconds = 0;
            return out;
        }();
        return value;
    }
    // This instance's setting: stale_setting() unless a test sets its own (set_stale_check).
    double stale_seconds_ = stale_setting().seconds;
    std::size_t stale_budget_ = stale_setting().tiles;
    double stale_clock() const {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - stale_start_).count();
    }
    static std::uint64_t stale_hash(const std::uint8_t* data, std::size_t size) {
        std::uint64_t h = 0x9e3779b97f4a7c15ull;
        for (std::size_t i = 0; i + 8 <= size; i += 8) {
            std::uint64_t w;
            std::memcpy(&w, data + i, 8);
            h = (h ^ w) * 0xff51afd7ed558ccdull;
            h ^= h >> 29;
        }
        return h;
    }
    // A written tile was copied again by refresh (the switch on): a stale record of it is closed.
    void stale_copied(Address va, std::uint64_t version) {
        if (stale_seconds_ <= 0) return;
        auto& st = stale_[va];
        const double t = stale_clock();
        if (st.open) {
            st.open = false;
            ++stale_caught_;
            if (stale_lines_ < 600) {
                ++stale_lines_;
                std::fprintf(stderr, "[rt] geometry stale caught up: tile 0x%llx copied again at t=%.1f s (stale since "
                             "t<=%.1f)\n", static_cast<unsigned long long>(va), t, st.since);
            }
        }
        st.copied = t;
        st.version = version;
        st.hash = 0;
        st.since = -1;
    }
    template<class Copy>
    void check_stale(Copy& copy) {  // mutex_ held
        if (stale_seconds_ <= 0) return;
        const auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration<double>(now - stale_checked_).count() < stale_seconds_) return;
        stale_checked_ = now;
        ++stale_checks_;
        const double t = stale_clock();
        stale_scratch_.resize(tile_size);
        std::size_t looked = 0, hashed = 0, unreadable = 0, found = 0, pages = 0;
        std::size_t not_committed = 0, interrupted = 0, written_during = 0, recommitted = 0, recommit_differ = 0;
        auto it = tiles_.lower_bound(stale_cursor_);
        for (std::size_t n = 0; n < stale_budget_ && n < tiles_.size(); ++n) {
            if (it == tiles_.end()) it = tiles_.begin();
            const Address va = it->first;
            const Tile& tile = it->second;
            ++it;
            ++looked;
            auto& st = stale_[va];
            if (tile.retry) {
                if (st.retry_since < 0) st.retry_since = t;
                if (t - st.retry_since > 10 && !st.retry_logged && stale_lines_ < 600) {
                    st.retry_logged = true;
                    ++stale_lines_;
                    std::fprintf(stderr, "[rt] geometry stale: tile 0x%llx left for retry since t=%.1f s (a write seen, "
                                 "not copied yet), version %llu, %zu views:%s\n", static_cast<unsigned long long>(va),
                                 st.retry_since, static_cast<unsigned long long>(tile.version), tile.views.size(),
                                 stale_views(tile, 8).c_str());
                }
                continue;
            }
            if (st.retry_logged && stale_lines_ < 600) {
                ++stale_lines_;
                std::fprintf(stderr, "[rt] geometry stale: tile 0x%llx out of retry at t<=%.1f s, %.1f s after it "
                             "began\n", static_cast<unsigned long long>(va), t, t - st.retry_since);
            }
            st.retry_logged = false;
            st.retry_since = -1;
            if (written_since(tile)) continue;  // a write the watch saw: the next refresh copies it
            const auto got = copy(stale_scratch_.data(), reinterpret_cast<const std::uint8_t*>(va), tile_size);
            if (got != GeometryCopy::copied || written_since(tile)) {
                unreadable_tile(va, got == GeometryCopy::copied ? GeometryCopy::copied : got, tile, t);
                if (got == GeometryCopy::unreadable) ++not_committed;
                else if (got == GeometryCopy::interrupted) ++interrupted;
                else ++written_during;
                ++unreadable;
                if (got == GeometryCopy::unreadable && st.unreadable_since < 0) st.unreadable_since = t;
                continue;
            }
            ++hashed;
            const auto* page = pages_.find(va);
            if (st.unreadable_since >= 0) {
                // Readable again (title memory committed anew): its copies hold what was there before unless a
                // write was seen since. Compare them with what the title holds now.
                ++recommitted;
                std::size_t differ = 0, compared = 0;
                if (page && !page->stale && page->version == tile.version) {
                    ++compared;
                    differ += std::memcmp(page->data, stale_scratch_.data(), tile_size) != 0;
                }
                for (const auto id : tile.views) {
                    if (id >= views_.size()) continue;
                    const View& v = views_[id];
                    if (!v.alive || v.paged || !v.ready || !v.dst) continue;
                    const Address from = (std::max)(va, v.source), to = (std::min)(va + tile_size, v.source + v.size);
                    if (from >= to) continue;
                    ++compared;
                    differ += std::memcmp(v.dst + (from - v.source), stale_scratch_.data() + (from - va), to - from) != 0;
                }
                if (differ) {
                    ++recommit_differ;
                    ++stale_recommit_differ_;
                    if (stale_lines_ < 600) {
                        ++stale_lines_;
                        std::fprintf(stderr, "[rt] geometry stale: tile 0x%llx readable again at t=%.1f s (unreadable "
                                     "since t=%.1f), %zu of %zu copies differ from title memory, version %llu, views:%s "
                                     "(%zu)\n", static_cast<unsigned long long>(va), t, st.unreadable_since, differ,
                                     compared, static_cast<unsigned long long>(tile.version),
                                     stale_views(tile, 8).c_str(), tile.views.size());
                    }
                }
                st.unreadable_since = -1;
            }
            const std::uint64_t h = stale_hash(stale_scratch_.data(), tile_size);
            if (page && !page->stale && page->version == tile.version &&
                std::memcmp(page->data, stale_scratch_.data(), tile_size)) {
                ++pages;
                ++stale_pages_differ_;
            }
            if (st.version != tile.version || st.since < 0) {  // first look at this version
                if (st.version != tile.version) st.copied = -1;  // copied before the check knew
                st.version = tile.version;
                st.hash = h;
                st.since = t;
                continue;
            }
            if (st.hash == h || st.open) continue;
            st.open = true;
            ++found;
            ++stale_open_;
            if (stale_lines_ >= 600) continue;
            ++stale_lines_;
            char text[768];
            int w = std::snprintf(text, sizeof(text), "[rt] geometry stale: tile 0x%llx changed unseen between t=%.1f "
                                  "and t=%.1f s, last copied t=%.1f, version %llu, page %s; views",
                                  static_cast<unsigned long long>(va), st.since, t, st.copied,
                                  static_cast<unsigned long long>(tile.version),
                                  !page ? "none" : page->stale ? "stale" :
                                  std::memcmp(page->data, stale_scratch_.data(), tile_size) ? "differs" : "matches");
            std::size_t listed = 0;
            for (const auto id : tile.views) {
                if (id >= views_.size() || !views_[id].alive) continue;
                if (++listed > 6) break;
                const View& v = views_[id];
                if (w >= 0 && std::size_t(w) < sizeof(text))
                    w += std::snprintf(text + w, sizeof(text) - w, " 0x%llx+0x%zx%s",
                                       static_cast<unsigned long long>(v.source), v.size, v.paged ? "(paged)" : "");
            }
            std::fprintf(stderr, "%s (%zu)\n", text, tile.views.size());
            st.hash = h;  // a further change is not reported again while open
        }
        flush_unreadable(t);
        stale_cursor_ = it == tiles_.end() ? 0 : it->first;
        stale_tiles_ += hashed;
        std::fprintf(stderr, "[rt] geometry stale check %llu t=%.0f s: %zu tiles looked at, %zu hashed, %zu unreadable "
                     "(%zu not committed, %zu interrupted, %zu written while read), %zu readable again (%zu with a "
                     "copy that differs; %llu so far), %zu newly stale, %zu paged pages differ from title memory; so "
                     "far %llu stale, %llu caught up, %llu page differences; %.1f ms\n",
                     static_cast<unsigned long long>(stale_checks_), t, looked, hashed, unreadable, not_committed,
                     interrupted, written_during, recommitted, recommit_differ,
                     static_cast<unsigned long long>(stale_recommit_differ_), found, pages,
                     static_cast<unsigned long long>(stale_open_),
                     static_cast<unsigned long long>(stale_caught_),
                     static_cast<unsigned long long>(stale_pages_differ_),
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - now).count());
    }
    template<class Copy>
    void check_pages(Copy& copy) {  // mutex_ held
        const auto now = std::chrono::steady_clock::now();
        if (check_every_.count() < 0 || now - checked_ < check_every_) return;
        checked_ = now;
        ++check_.checks;
        check_scratch_.resize(tile_size);
        PageCheck found{};
        // The watched tile whose bytes a slot part holds, armed and unwritten since the slot was copied.
        const auto clean = [&](Address va) -> const Tile* {
            const auto it = tiles_.find(va);
            return it == tiles_.end() || it->second.retry || written_since(it->second) ? nullptr : &it->second;
        };
        const auto title_now = [&](const Tile& tile, Address from, std::size_t size) {
            return copy(check_scratch_.data(), reinterpret_cast<const std::uint8_t*>(from), size) ==
                       GeometryCopy::copied &&
                   !written_since(tile);
        };
        for (unsigned shift = 1; shift <= shifted_.size(); ++shift)
            shifted_[shift - 1].for_each_page([&](Address slot, const GeometryPages::Page& page) {
                const auto kept = kept_.find(slot | shift);
                if (kept == kept_.end()) return;
                const auto part = [&](bool stale, Address tile_va, Address from, std::size_t into, std::size_t size) {
                    const Tile* tile = stale ? nullptr : clean(tile_va);
                    if (!tile || !title_now(*tile, from, size)) return;
                    ++found.parts;
                    const std::uint8_t* held = page.data + into;
                    std::uint8_t* copied = kept->second.get() + into;
                    std::uint8_t* seen = kept->second.get() + tile_size + into;
                    const auto gpu = differing(held, seen, size);
                    const auto unseen = differing(check_scratch_.data(), copied, size);
                    if (gpu.bytes) {
                        ++found.gpu_parts;
                        found.gpu_bytes += gpu.bytes;
                        if (check_gpu_lines_ < 80) {
                            ++check_gpu_lines_;
                            check_line("the GPU wrote a shifted slot (other: before)", shift, from + gpu.first,
                                       gpu.bytes, held + gpu.first, seen + gpu.first, size - gpu.first);
                        }
                    }
                    if (unseen.bytes) {
                        ++found.unseen_parts;
                        found.unseen_bytes += unseen.bytes;
                        if (check_unseen_lines_ < 40) {
                            ++check_unseen_lines_;
                            check_line("title memory changed unseen (other: now)", shift, from + unseen.first,
                                       unseen.bytes, held + unseen.first, check_scratch_.data() + unseen.first,
                                       size - unseen.first);
                        }
                    }
                    if (gpu.bytes) std::memcpy(seen, held, size);  // each change is counted once
                    if (unseen.bytes) std::memcpy(copied, check_scratch_.data(), size);
                };
                part(page.stale, slot, slot + shift, 0, tile_size - shift);
                part(page.tail_stale, slot + tile_size, slot + tile_size, tile_size - shift, shift);
            });
        constexpr std::size_t sample = 1024;
        const std::size_t main = pages_.page_count();
        if (check_cursor_ >= main) check_cursor_ = 0;
        std::size_t index = 0;
        pages_.for_each_page([&](Address va, const GeometryPages::Page& page) {
            const std::size_t i = index++;
            if (i < check_cursor_ || i - check_cursor_ >= sample || page.stale) return;
            const Tile* tile = clean(va);
            if (!tile || page.version != tile->version || !title_now(*tile, va, tile_size)) return;
            ++found.main_parts;
            const auto d = differing(page.data, check_scratch_.data(), tile_size);
            if (!d.bytes) return;
            ++found.main_differ;
            if (check_main_lines_ < 40) {
                ++check_main_lines_;
                check_line("a main page differs (other: title now)", 0, va + d.first, d.bytes, page.data + d.first,
                           check_scratch_.data() + d.first, tile_size - d.first);
            }
        });
        check_cursor_ += sample;
        check_.parts += found.parts;
        check_.gpu_parts += found.gpu_parts;
        check_.gpu_bytes += found.gpu_bytes;
        check_.unseen_parts += found.unseen_parts;
        check_.unseen_bytes += found.unseen_bytes;
        check_.main_parts += found.main_parts;
        check_.main_differ += found.main_differ;
        std::fprintf(stderr,
                     "[rt] geometry check %llu: %llu shifted slot parts compared, the GPU wrote %llu (%llu bytes; %llu "
                     "parts so far), title memory changed unseen under %llu (%llu bytes); %llu main pages sampled, %llu "
                     "differ from title memory (%llu of %llu so far); %.1f ms\n",
                     static_cast<unsigned long long>(check_.checks), static_cast<unsigned long long>(found.parts),
                     static_cast<unsigned long long>(found.gpu_parts), static_cast<unsigned long long>(found.gpu_bytes),
                     static_cast<unsigned long long>(check_.gpu_parts),
                     static_cast<unsigned long long>(found.unseen_parts),
                     static_cast<unsigned long long>(found.unseen_bytes),
                     static_cast<unsigned long long>(found.main_parts),
                     static_cast<unsigned long long>(found.main_differ),
                     static_cast<unsigned long long>(check_.main_differ),
                     static_cast<unsigned long long>(check_.main_parts),
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - now).count());
    }

    void detach_tiles_locked(std::size_t id, Address source, std::size_t size) {  // mutex_ held
        for (auto p = source & ~(tile_size - 1); p < source + size; p += tile_size) {
            const auto it = tiles_.find(p);
            if (it == tiles_.end()) continue;
            std::erase(it->second.views, id);
            if (it->second.views.empty()) {
                pages_.mark_stale(p);  // unwatched from here: copied again before anything new reads it
                for (auto& store : shifted_) {  // its bytes in the shifted slots: this page's, and the end of the one before
                    store.mark_stale(p);
                    if (p >= tile_size) store.mark_tail_stale(p - tile_size);
                }
                for (auto [peer, cell] : it->second.peers) leonida::geometry_writes::release(peer);
                if (it->second.primary) leonida::geometry_writes::release(p);
                tiles_.erase(it);
            }
        }
    }

    bool update(Address va, Tile& t) {
        namespace watch = leonida::geometry_writes;
        if (!t.primary) t.primary = watch::acquire(va);
        auto version = t.primary->version.load(std::memory_order_acquire);
        const auto mapping = t.primary->mapping.load(std::memory_order_acquire);
        if (t.mapping != mapping) {
            std::vector<Address> others;
            if (auto aliases = watch::aliases.load(std::memory_order_acquire)) aliases(va, others);
            auto old = std::move(t.peers);
            for (auto peer : others) t.peers.emplace_back(peer, watch::acquire(peer));
            for (auto [peer, cell] : old) watch::release(peer);
            t.mapping = mapping;
        }
        for (auto [addr, peer] : t.peers)
            version = (std::max)(version, peer->version.load(std::memory_order_acquire));
        if (version == t.version && !t.retry) return false;
        t.retry = !watch::arm(va, *t.primary);
        for (auto [addr, peer] : t.peers)
            if (!watch::arm(addr, *peer)) t.retry = true;
        t.version = version;
        retry_ |= t.retry;
        return !t.retry;
    }
    // The tile's 64 KiB as this refresh read it, or null when it could not be read whole. Read at most once a refresh.
    template<class Copy>
    const std::uint8_t* read_tile(Address tile, Copy& copy) {
        auto [it, fresh] = tile_reads_.try_emplace(tile, SIZE_MAX);
        if (fresh) {
            const std::size_t at = tile_scratch_.size();
            tile_scratch_.resize(at + tile_size);
            if (copy(tile_scratch_.data() + at, reinterpret_cast<const std::uint8_t*>(tile), tile_size) ==
                GeometryCopy::copied)
                it->second = at;
            else
                tile_scratch_.resize(at);
        }
        return it->second == SIZE_MAX ? nullptr : tile_scratch_.data() + it->second;
    }
    // The smallest ready view that holds all of [cpu, cpu + bytes) at an offset which leaves the address as well aligned
    // as a copy of its own would be; SIZE_MAX when there is none. Every such view is listed over cpu's tile.
    std::size_t containing_locked(Address cpu, std::size_t bytes) const {  // mutex_ held
        const auto tile = tiles_.find(cpu & ~(tile_size - 1));
        if (tile == tiles_.end()) return SIZE_MAX;
        std::size_t best = SIZE_MAX;
        for (const auto id : tile->second.views) {
            const View& v = views_[id];
            if (!v.alive || v.paged || !v.ready || v.source > cpu || bytes > v.size || cpu - v.source > v.size - bytes ||
                (cpu - v.source) % copy_alignment)
                continue;
            if (best == SIZE_MAX || v.size < views_[best].size) best = id;
        }
        return best;
    }
    // The bytes of [from, to), within one tile, that the views listed over that tile hold already.
    std::size_t held_in(const Tile& tile, Address from, Address to) {  // mutex_ held
        held_scratch_.clear();
        for (const auto id : tile.views) {
            const View& v = views_[id];
            const Address a = (std::max)(from, v.source), b = (std::min)(to, v.source + v.size);
            if (v.alive && !v.paged && a < b) held_scratch_.emplace_back(a, b);
        }
        std::sort(held_scratch_.begin(), held_scratch_.end());
        std::size_t held = 0;
        Address reached = from;
        for (const auto& [a, b] : held_scratch_)
            if (b > reached) {
                held += b - (std::max)(a, reached);
                reached = b;
            }
        return held;
    }
    template<class Copy>
    void fill(View& v, Copy& copy) {
        const auto result = copy(v.dst, reinterpret_cast<const std::uint8_t*>(v.source), v.size);
        if (result == GeometryCopy::copied) {
            if (!v.ready) ++ready_;
            v.ready = true;
            v.zeroed = false;
            ++uploads_;
            uploaded_ += v.size;
        } else {
            if (v.ready) --ready_;
            v.ready = false;
            if (!v.zeroed || result == GeometryCopy::interrupted) {
                // A failing guarded copy may have written a prefix. A failed readability probe
                // wrote nothing, so an already-zeroed view needs no second write across the BAR.
                std::memset(v.dst, 0, v.size);
                cleared_ += v.size;
                v.zeroed = true;
            }
        }
    }

    // True when the watched tile was written, or remapped, since update() last looked. Consumes nothing.
    static bool written_since(const Tile& t) {
        if (!t.primary) return true;
        if (t.primary->mapping.load(std::memory_order_acquire) != t.mapping) return true;
        auto version = t.primary->version.load(std::memory_order_acquire);
        for (const auto& [addr, peer] : t.peers) version = (std::max)(version, peer->version.load(std::memory_order_acquire));
        return version != t.version;
    }
    // A whole page into its slot; what cannot be read whole is read 4 KiB at a time and zeroed where it cannot.
    // False when a write interrupted a copy: the slot is to be copied again.
    template<class Copy>
    bool copy_page(std::uint8_t* to, Address page, Copy& copy) {
        const auto* from = reinterpret_cast<const std::uint8_t*>(page);
        auto result = copy(to, from, tile_size);
        if (result == GeometryCopy::unreadable) {
            constexpr std::size_t piece = leonida::geometry_writes::page_size;
            result = GeometryCopy::copied;
            for (std::size_t at = 0; at < tile_size; at += piece) {
                const auto one = copy(to + at, from + at, piece);
                if (one == GeometryCopy::copied) continue;
                std::memset(to + at, 0, piece);
                cleared_ += piece;
                if (one == GeometryCopy::interrupted) result = one;
            }
        }
        if (result == GeometryCopy::copied) {
            ++page_copies_;
            uploaded_ += tile_size;
            return true;
        }
        return false;
    }
    template<class Device>
    static bool device_has_pages(const Device& d) {
        if constexpr (requires { d.geometry_pages_supported(); }) {
            return d.geometry_pages_supported();
        } else {
            (void)d;
            return false;
        }
    }
    GeometryPages& store(unsigned shift) { return shift ? shifted_[shift - 1] : pages_; }
    std::uint64_t page_reserved() const {
        std::uint64_t n = pages_.reserved();
        for (const auto& s : shifted_) n += s.reserved();
        return n;
    }
    // Title bytes [from, from + size), within one tile, into a slot; what cannot be read whole is read by the title's
    // 4 KiB pages and zeroed where it cannot. False when a write interrupted a copy: it is to be made again.
    template<class Copy>
    bool copy_span(std::uint8_t* to, Address from, std::size_t size, Copy& copy) {
        auto result = copy(to, reinterpret_cast<const std::uint8_t*>(from), size);
        if (result == GeometryCopy::unreadable) {
            constexpr Address piece = leonida::geometry_writes::page_size;
            result = GeometryCopy::copied;
            for (std::size_t at = 0; at < size;) {
                const std::size_t n = (std::min)(std::size_t(piece - ((from + at) & (piece - 1))), size - at);
                const auto one = copy(to + at, reinterpret_cast<const std::uint8_t*>(from + at), n);
                if (one != GeometryCopy::copied) {
                    std::memset(to + at, 0, n);
                    cleared_ += n;
                    if (one == GeometryCopy::interrupted) result = one;
                }
                at += n;
            }
        }
        if (result != GeometryCopy::copied) return false;
        uploaded_ += size;
        return true;
    }
    // The slots of a shifted store that the view [cpu, cpu + bytes) reads, brought up to date: each holds the end of
    // its own title page and the first `shift` bytes of the next, which are copied and kept apart. The view's tiles are
    // watched already.
    template<class Copy>
    void fill_shifted(GeometryPages& pages, Address cpu, std::size_t bytes, unsigned shift, Copy& copy) {
        const Address at = cpu - shift, end = at + bytes;
        for (Address p = at & ~(tile_size - 1); p < end; p += tile_size) {
            auto& page = *pages.find(p);
            const auto part = [&](bool& stale, Address tile_va, Address from, std::size_t into, std::size_t size) {
                Tile& tile = tiles_.at(tile_va);
                if (!stale && !written_since(tile)) return;
                if (!tile.retry) {
                    stale = !copy_span(page.data + into, from, size, copy);
                    keep(shift, p, page, into, size);
                    if (stale) tile.retry = retry_ = true;
                    else ++page_copies_;
                } else if (stale) {
                    std::memset(page.data + into, 0, size);
                    cleared_ += size;
                }
            };
            part(page.stale, p, p + shift, 0, tile_size - shift);
            if (end > p + tile_size - shift)
                part(page.tail_stale, p + tile_size, p + tile_size, tile_size - shift, shift);
            else if (page.tail_stale)
                std::memset(page.data + tile_size - shift, 0, shift);  // nothing reads it yet
        }
    }
    // refresh(): a written tile into the shifted slots that hold its bytes. `read` is its 64 KiB, or null.
    template<class Copy>
    void refresh_shifted(Address va, Tile& tile, const std::uint8_t* read, Copy& copy) {
        for (unsigned shift = 1; shift <= shifted_.size(); ++shift) {
            const auto part = [&](Address slot, GeometryPages::Page& page, bool& stale, Address from, std::size_t into,
                                  std::size_t size) {
                bool ok = true;
                if (read) {
                    std::memcpy(page.data + into, read + (from - va), size);
                    uploaded_ += size;
                } else {
                    ok = copy_span(page.data + into, from, size, copy);
                }
                keep(shift, slot, page, into, size);
                stale = !ok;
                if (ok) ++page_copies_;
                else tile.retry = retry_ = true;
            };
            if (auto* page = shifted_[shift - 1].find(va)) part(va, *page, page->stale, va + shift, 0, tile_size - shift);
            if (va >= tile_size)
                if (auto* page = shifted_[shift - 1].find(va - tile_size))
                    part(va - tile_size, *page, page->tail_stale, va, tile_size - shift, shift);
        }
    }
    // resolve()'s answer from the pages: 0 with `why` set when the request needs a copy of its own after all.
    template<class Device, class Copy>
    std::uint64_t resolve_paged(Device& device, const Key& key, std::uint64_t limit, Copy& copy,
                                GeometryOwnReason& why) {  // mutex_ held
        const Address cpu = key.first;
        const std::size_t bytes = key.second;
        const unsigned shift = unsigned(cpu % 4);
        if (shift && !shift_) {  // translated shaders declare every access 4-byte aligned
            why = own_unaligned;
            return 0;
        }
        if (bytes > GeometryPages::overhang_bytes) {
            why = own_too_large;
            return 0;
        }
        GeometryPages& pages = store(shift);
        const Address at = cpu - shift;  // the view's address in that store
        const std::uint64_t taken = pool_.reserved() + page_reserved();
        std::uint64_t va = 0;
        {
            std::unique_lock structure(structure_mutex_);
            leonida::memory_breakdown::Owner owner(leonida::memory_breakdown::Consumer::geometry);
            const auto refusal = pages.prepare(device, at, bytes, limit > taken ? limit - taken : 0,
                                               shift ? limit / 8 : limit,  // the shifted stores' blocks are smaller
                                               pool_.system_memory());
            if (refusal != GeometryPages::Refusal::none) {
                why = refusal == GeometryPages::Refusal::no_window ? own_no_window : own_no_room;
                return 0;
            }
            va = pages.address(at) - device.arena.address;
        }
        std::size_t id{};
        {
            std::unique_lock structure(structure_mutex_);
            const View view{cpu, bytes, nullptr, va, device.arena.address + va, true, false, true, {}, true,
                            std::uint8_t(shift)};
            if (!refreshing_ && !free_ids_.empty()) {
                id = free_ids_.back();
                free_ids_.pop_back();
                views_[id] = view;
            } else {
                id = views_.size();
                views_.push_back(view);
            }
        }
        for (auto p = cpu & ~(tile_size - 1); p < cpu + bytes; p += tile_size) {
            auto& tile = tiles_[p];
            if (!tile.primary) update(p, tile);
            if (shift) {
                tile.views.push_back(id);
                continue;
            }
            auto& page = *pages_.find(p);
            if (page.stale || page.version != tile.version || written_since(tile)) {
                if (!tile.retry) {
                    page.stale = !copy_page(page.data, p, copy);
                    page.version = tile.version;
                    if (page.stale) tile.retry = retry_ = true;
                } else if (page.stale) {  // cannot be guarded yet: zeros until a refresh can copy it
                    std::memset(page.data, 0, tile_size);
                    cleared_ += tile_size;
                }
            }
            tile.views.push_back(id);
        }
        if (shift) {
            fill_shifted(pages, cpu, bytes, shift, copy);
            ++shift_views_[shift - 1];
            shift_view_bytes_[shift - 1] += bytes;
        }
        {
            std::unique_lock structure(structure_mutex_);
            pages.bind(at, bytes);  // after the copies: the next submission binds what is listed here
            page_keys_[key] = id;
        }
        refused_.erase(key);
        if (bytes > max_view_bytes_) max_view_bytes_ = bytes;
        ++live_views_;
        ++ready_;
        ++page_views_;
        page_views_in_process().fetch_add(1, std::memory_order_relaxed);
        page_view_bytes_ += bytes;
        publish(key, va, 0, true);
        return va;
    }

public:
    explicit GeometryViews(std::uint64_t cap_override = 0) : cap_override_(cap_override) {
        pool_.set_system_memory(system_memory_setting());
        leonida::geometry_writes::subscribe(releases_);
    }
    ~GeometryViews() { leonida::geometry_writes::unsubscribe(releases_); }
    GeometryViews(const GeometryViews&) = delete;
    GeometryViews& operator=(const GeometryViews&) = delete;
    GeometryViews(GeometryViews&&) = delete;
    GeometryViews& operator=(GeometryViews&&) = delete;

    static std::uint64_t cap() {
        static const std::uint64_t value = []() -> std::uint64_t {
            const char* opt = std::getenv("LEONIDA_GEOMETRY_MB");
            return opt ? (std::min)(std::strtoull(opt, nullptr, 10), 8192ull) << 20 : 0ull;
        }();
        return value;
    }

    std::uint64_t effective_cap() const { return cap_override_ ? cap_override_ : cap(); }

    // LOCAL FIX (a junk V# took the whole budget): LEONIDA_GEOMETRY_VIEW_MB, 256 by default, 0 for no limit: a single
    // view of more bytes gets no copy. A heap slot holding other data can read as a buffer of gigabytes; in run bis44
    // such views took 2.9 of the 3 GiB budget within a minute, and the world drew without most of its geometry.
    static std::uint64_t view_limit() {
        static const std::uint64_t value = []() -> std::uint64_t {
            const char* opt = std::getenv("LEONIDA_GEOMETRY_VIEW_MB");
            return (opt && *opt ? (std::min)(std::strtoull(opt, nullptr, 10), 8192ull) : 256ull) << 20;
        }();
        return value;
    }
    std::uint64_t oversize_refusals() const {
        std::lock_guard lock(mutex_);
        return oversize_refusals_;
    }

    // LEONIDA_GEOMETRY_SHARE=1: resolve() may answer from inside a copy that holds the whole request. Off by default.
    static bool share_setting() {
        static const bool value = [] {
            const char* v = std::getenv("LEONIDA_GEOMETRY_SHARE");
            return v && *v && *v != '0';
        }();
        return value;
    }
    void set_sharing(bool on) {  // for tests
        std::lock_guard lock(mutex_);
        share_ = on;
    }
    struct Duplication {
        std::uint64_t copied_bytes, held_bytes, inside_copies, inside_bytes, share_answers, share_bytes;
        std::size_t live_shares;
    };
    Duplication duplication() const {
        std::lock_guard lock(mutex_);
        return {copied_bytes_, held_bytes_, inside_copies_, inside_bytes_, share_answers_, share_bytes_, shared_.size()};
    }

    // LEONIDA_GEOMETRY_PAGES: which views are answered from the page store, on a device that can bind pages
    // (geometry_pages_supported()). 2: every view the GPU is not known to write; 1 (and any other value but 0): only
    // views known to be read. Off by default.
    static unsigned paging_setting() {
        static const unsigned value = []() -> unsigned {
            const char* v = std::getenv("LEONIDA_GEOMETRY_PAGES");
            return !v || !*v || !std::strcmp(v, "0") ? 0u : !std::strcmp(v, "2") ? 2u : 1u;
        }();
        return value;
    }
    // LEONIDA_GEOMETRY_PAGES_SHIFT=1: unaligned views are paged too (shifted_). Off by default.
    static bool shift_setting() {
        static const bool value = [] {
            const char* v = std::getenv("LEONIDA_GEOMETRY_PAGES_SHIFT");
            return v && *v && *v != '0';
        }();
        return value;
    }
    void set_page_shift(bool on) {  // for tests
        std::lock_guard lock(mutex_);
        shift_ = on;
    }
    static bool check_setting() {
        static const bool value = [] {
            const char* v = std::getenv("LEONIDA_GEOMETRY_PAGES_CHECK");
            return v && *v && *v != '0';
        }();
        return value;
    }
    void set_page_check(std::chrono::milliseconds every) {  // for tests; negative: off
        std::lock_guard lock(mutex_);
        check_every_ = every;
    }
    PageCheck page_check() const {
        std::lock_guard lock(mutex_);
        return check_;
    }
    unsigned paging_level() const { return paging_; }
    void set_paging_level(unsigned level) {  // for tests
        std::lock_guard lock(mutex_);
        paging_ = level;
    }
    // Whether a request of this use is one the pages answer at the level set.
    bool pages_take(GeometryUse use) const {
        return paging_ >= 2 ? use != GeometryUse::written : paging_ == 1 && use == GeometryUse::read;
    }
    // The page runs listed for binding since the last call, appended to `out`. From any thread, without mutex_.
    void take_page_binds(std::vector<leonida::GeometryPageBind>& out) {
        pages_.take_binds(out);
        for (auto& s : shifted_) s.take_binds(out);
    }
    void note_bind_failure() { bind_failures_.fetch_add(1, std::memory_order_relaxed); }
    struct PageUse {
        std::size_t pages, windows, live_views;
        std::uint64_t reserved, views, view_bytes, copies;
        std::uint64_t own[own_reasons];
    };
    // Views answered from pages by any device of this process (for the card check, which cannot reach a device's own).
    static std::atomic<std::uint64_t>& page_views_in_process() {
        static std::atomic<std::uint64_t> n{0};
        return n;
    }
    PageUse page_use() const {
        std::lock_guard lock(mutex_);
        PageUse u{pages_.page_count(), pages_.window_count(), page_keys_.size(),
                  page_reserved(), page_views_, page_view_bytes_, page_copies_, {}};
        for (const auto& s : shifted_) u.pages += s.page_count(), u.windows += s.window_count();
        for (unsigned i = 0; i < own_reasons; ++i) u.own[i] = own_count_[i];
        return u;
    }

    // LEONIDA_GEOMETRY_HOST: where the copies live. Unset or 0: device-local memory (the BAR) while the driver gives it;
    // 1: system memory, write-back (cached) where the device offers it; 2: system memory, write-combined. The GPU then
    // reads the copies over the bus (VRAM saved, each read of a vertex or index slower).
    static int system_memory_setting() {
        const char* v = std::getenv("LEONIDA_GEOMETRY_HOST");
        if (!v || !*v || *v == '0') return TitleBufferWindows::kDeviceLocal;
        return *v == '2' ? TitleBufferWindows::kSystemUncached : TitleBufferWindows::kSystemCached;
    }
    int system_memory() const { return pool_.system_memory(); }

    bool has_released() const { return leonida::geometry_writes::has_released(releases_); }
    bool has_retired() const { return retired_count_.load(std::memory_order_acquire) != 0; }
    bool has_pending_reclaim() const { return has_released() || has_retired(); }
    leonida::geometry_writes::ReleaseQueue& release_queue() { return releases_; }

    std::uint64_t bytes() const {
        std::lock_guard lock(mutex_);
        return bytes_;
    }
    std::uint64_t reserved() const {
        std::lock_guard lock(mutex_);
        return pool_.reserved() + page_reserved();
    }
    std::size_t live_views() const {
        std::lock_guard lock(mutex_);
        return live_views_;
    }
    std::size_t retired_count() const { return retired_count_.load(std::memory_order_acquire); }
    std::uint64_t free_generation() const { return free_generation_.load(std::memory_order_acquire); }
    std::uint64_t cap_refusals() const {
        std::lock_guard lock(mutex_);
        return cap_refusals_;
    }
    std::uint64_t evicted() const {
        std::lock_guard lock(mutex_);
        return evicted_;
    }
    std::uint64_t final_copies() const {
        std::lock_guard lock(mutex_);
        return final_copies_;
    }
    std::uint64_t reaped() const {
        std::lock_guard lock(mutex_);
        return reaped_;
    }
    std::size_t block_count() const {
        std::lock_guard lock(mutex_);
        return pool_.block_count();
    }
    std::size_t empty_blocks() const {
        std::lock_guard lock(mutex_);
        return pool_.empty_blocks();
    }

    std::uint64_t find(Address cpu, std::size_t bytes) const {
        if (VkDeviceSize va = 0; fast_find({cpu, bytes}, va)) return va;
        std::shared_lock lock(structure_mutex_);
        auto it = keys_.find({cpu, bytes});
        if (it != keys_.end() && views_[it->second].alive) return views_[it->second].va;
        it = page_keys_.find({cpu, bytes});
        return it == page_keys_.end() || !views_[it->second].alive ? 0 : views_[it->second].va;
    }

    // True when resolve() would answer without reading the title's memory or the pool: there is a copy (`va`), or the
    // key was refused at the cap and no budget has been freed since (`va` 0). A caller that must ask the system about
    // the title's pages before resolve() asks this first.
    bool answered(Address cpu, std::size_t bytes, std::uint64_t& va, GeometryUse use = GeometryUse::read) const {
        VkDeviceSize known = 0;
        const bool indirect = !paging_ || pages_take(use);
        if (!bytes || !effective_cap() || !fast_find_resolve(std::make_pair(cpu, bytes), known, indirect)) return false;
        va = known;
        return true;
    }

    // The address of a copy of [cpu, cpu + bytes), made now if there is none; 0 when it cannot be had. `may_share`: an
    // address inside a larger copy will do (LEONIDA_GEOMETRY_SHARE=1). Without it the answer is the request's own copy,
    // for a caller that keeps what the GPU writes there, or keeps account of the copy's address. With pages on, `use`
    // decides instead (pages_take): the request is answered from the pages, or gets its own copy.
    template<class Device, class Copy>
    std::uint64_t resolve(Device& device, Address cpu, std::size_t bytes, Copy copy, bool may_share = false,
                          GeometryUse use = GeometryUse::written) {
        if (!bytes || bytes > UINTPTR_MAX - cpu) return 0;
        const std::uint64_t limit = effective_cap();
        if (!limit) return 0;
        const Key key = std::make_pair(cpu, bytes);
        const bool pages_on = paging_ && device_has_pages(device);
        const bool paged = pages_on && pages_take(use);
        const bool indirect = pages_on ? paged : may_share;  // an address that is not the request's own copy will do
        if (VkDeviceSize known = 0; fast_find_resolve(key, known, indirect)) return known;
        std::lock_guard lock(mutex_);
        if (const auto it = keys_.find(key); it != keys_.end()) {
            const VkDeviceSize known = views_[it->second].va;
            publish(key, known, 0);
            return known;
        }
        if (paged)
            if (const auto it = page_keys_.find(key); it != page_keys_.end()) {
                const VkDeviceSize known = views_[it->second].va;
                publish(key, known, 0, true);
                return known;
            }
        if (indirect && !pages_on)
            if (const auto it = shared_.find(key); it != shared_.end()) return it->second.va;
        const std::uint64_t gen = free_generation_.load(std::memory_order_acquire);
        if (const std::uint64_t most = view_limit(); most && bytes > most) {
            publish_refusal(key, gen, indirect);
            if (const std::uint64_t n = ++oversize_refusals_; n <= 8 || !(n & (n - 1)))
                std::fprintf(stderr, "[rt] geometry view of %zu bytes refused as larger than LEONIDA_GEOMETRY_VIEW_MB, "
                                     "%llu so far\n",
                             bytes, static_cast<unsigned long long>(n));
            return 0;
        }
        GeometryOwnReason why = use == GeometryUse::written ? own_written : own_unknown;
        if (paged)
            if (const std::uint64_t va = resolve_paged(device, key, limit, copy, why)) return va;
        if (indirect && !pages_on && share_) {
            if (const std::size_t id = containing_locked(cpu, bytes); id != SIZE_MAX) {
                View& v = views_[id];
                const VkDeviceSize va = v.va + (cpu - v.source);
                v.shares.emplace_back(key, va);
                shared_.emplace(key, Share{id, va});
                if (refused_.erase(key)) ++retries_succeeded_;
                ++share_answers_;
                share_bytes_ += bytes;
                publish(key, va, 0, true);
                return va;
            }
        }
        const auto refused_it = refused_.find(key);
        if (refused_it != refused_.end() && refused_it->second == gen) {
            publish_refusal(key, gen, indirect);
            return 0;
        }
        std::uint8_t* mapped{};
        VkDeviceSize va{};
        bool at_cap = false;
        const std::uint64_t own_limit = limit > page_reserved() ? limit - page_reserved() : 0;
        const bool over_bytes = bytes_ >= own_limit || bytes > own_limit - bytes_;
        leonida::memory_breakdown::Owner owner(leonida::memory_breakdown::Consumer::geometry);
        if (over_bytes || !pool_.allocate(device, bytes, va, mapped, true, own_limit, &at_cap)) {
            if (at_cap || over_bytes) {
                refused_[key] = gen;
                if (bytes > max_refused_bytes_) max_refused_bytes_ = bytes;
                publish_refusal(key, gen, indirect);
                if (++cap_refusals_ <= 4)
                    std::fprintf(stderr, "[rt] geometry buffer cap refused %zu bytes, %llu bytes already reserved\n",
                                 bytes, static_cast<unsigned long long>(pool_.reserved()));
            } else {
                ++allocation_failures_;
            }
            return 0;
        }
        if (refused_it != refused_.end()) {
            refused_.erase(refused_it);
            ++retries_succeeded_;
        }
        const VkDeviceAddress bda = device.arena.address + va;
        std::size_t id{};
        {
            std::unique_lock structure(structure_mutex_);
            if (!refreshing_ && !free_ids_.empty()) {
                id = free_ids_.back();
                free_ids_.pop_back();
                views_[id] = View{cpu, bytes, mapped, va, bda, false, false, true};
            } else {
                id = views_.size();
                views_.push_back(View{cpu, bytes, mapped, va, bda, false, false, true});
            }
            keys_[key] = id;
            by_address_.emplace(bda, id);
        }
        shared_.erase(key);  // it has a copy of its own now; the view it shared still names the old address as it goes
        if (containing_locked(cpu, bytes) != SIZE_MAX) {  // the new view is not listed over any tile yet
            ++inside_copies_;
            inside_bytes_ += bytes;
        }
        copied_bytes_ += bytes;
        if (pages_on) {
            ++own_count_[why];
            own_bytes_[why] += bytes;
        }
        if (bytes > max_view_bytes_) max_view_bytes_ = bytes;
        if (bytes >= (std::size_t{32} << 20) && ++large_views_ <= 32)
            std::fprintf(stderr, "[rt] geometry view of %zu bytes copied (a large one, %llu so far)\n", bytes,
                         static_cast<unsigned long long>(large_views_));
        ++live_views_;
        bytes_ += bytes;
        bool ready = true;
        for (auto p = cpu & ~(tile_size - 1); p < cpu + bytes; p += tile_size) {
            auto& tile = tiles_[p];
            // Previously watched tiles may have other dirty views waiting for refresh().
            if (!tile.primary) update(p, tile);
            held_bytes_ += held_in(tile, (std::max)(p, cpu), (std::min)(p + tile_size, cpu + bytes));
            tile.views.push_back(id);
            ready &= !tile.retry;
        }
        if (ready) fill(views_[id], copy);
        else {
            std::memset(mapped, 0, bytes);
            cleared_ += bytes;
            views_[id].zeroed = true;
        }
        publish(key, va, 0);
        return va;
    }

    // retire_range's ticket for a view that work already in flight may name: the ticket is taken by execute_end()
    // once every ExecuteCommandLists replay begun by then has recorded its submissions.
    static constexpr std::uint64_t kAfterExecutes = UINT64_MAX;

    // An ExecuteCommandLists replay starts (before its before_execute_ work): its serial, for execute_end().
    std::uint64_t execute_begin() {
        std::lock_guard lock(execute_mutex_);
        executing_.push_back(++execute_serial_);
        return execute_serial_;
    }
    // The last replay begun, and the oldest still in progress (kAfterExecutes when none): what execute_end stamps by,
    // for a copy the device retires the same way outside these views (a title window, DeviceState::retire_windows).
    std::uint64_t execute_epoch() {
        std::lock_guard lock(execute_mutex_);
        return execute_serial_;
    }
    std::uint64_t oldest_execute() {
        std::lock_guard lock(execute_mutex_);
        std::uint64_t oldest = kAfterExecutes;
        for (const auto s : executing_) oldest = (std::min)(oldest, s);
        return oldest;
    }
    // The replay that began with `serial` has recorded its submissions. Views retired while only replays now finished
    // were in progress get submitted() (the context's submitted_retire_ticket(), read here, after those replays
    // recorded theirs) as their retire ticket. Lock order: mutex_ -> execute_mutex_, as in retire_range.
    template<class Submitted>
    void execute_end(std::uint64_t serial, Submitted&& submitted) {
        {
            std::lock_guard lock(execute_mutex_);
            std::erase(executing_, serial);
        }
        if (!unstamped_.load(std::memory_order_acquire)) return;
        std::lock_guard lock(mutex_);
        std::uint64_t oldest = kAfterExecutes;
        {
            std::lock_guard execute(execute_mutex_);
            for (const auto s : executing_) oldest = (std::min)(oldest, s);
        }
        const std::uint64_t ticket = submitted();
        bool left = false;
        for (auto& r : retired_) {
            if (r.ticket != kAfterExecutes) continue;
            if (r.epoch < oldest) r.ticket = ticket;
            else left = true;
        }
        unstamped_.store(left, std::memory_order_release);
    }

    // Retires every live view overlapping [begin, end), unlinking it from lookup/refresh/watch immediately and
    // deferring its backing storage reclamation until GPU submissions through `retire_ticket` have completed
    // (kAfterExecutes: through the submissions of every replay in progress now, see execute_end).
    // With `final_copy` (a refresh's copy), a ready view whose title range is readable now is copied from it once more
    // before it leaves the refresh: a released range that is still readable (a heap block freed in memory that stays
    // committed) may hold new bytes, and a list recorded before the release that runs in a submission the view waits
    // for reads those, as it would have read them in the console's memory. Decommitted or unmapped memory is not
    // readable, so such a view keeps what it held.
    template<class OnRetire = NoopRetire, class Copy = NoCopy>
    std::size_t retire_range(Address begin, Address end, std::uint64_t retire_ticket = 0,
                             OnRetire&& on_retire = {}, Copy&& final_copy = {}) {
        if (end <= begin) return 0;
        struct CallbackItem {
            Address source;
            std::size_t size;
            VkDeviceSize va;
        };
        std::vector<CallbackItem> callbacks;
        std::size_t retired_views = 0;
        {
            std::lock_guard lock(mutex_);
            std::vector<std::size_t> ids;
            const Key key_start{begin > max_view_bytes_ ? begin - max_view_bytes_ : Address(0), 0};
            std::size_t own = 0;  // the first `own` ids have copies of their own, the rest are answered from pages
            for (const auto* keys : {&keys_, &page_keys_}) {
                for (auto it = keys->lower_bound(key_start); it != keys->end(); ++it) {
                    const auto& [key, id] = *it;
                    if (key.first >= end) break;
                    if (begin < key.first + key.second) ids.push_back(id);
                }
                if (keys == &keys_) own = ids.size();
            }
            std::vector<Key> stale_refused;
            const Key refused_start{begin > max_refused_bytes_ ? begin - max_refused_bytes_ : Address(0), 0};
            for (auto it = refused_.lower_bound(refused_start); it != refused_.end(); ++it) {
                const auto& key = it->first;
                if (key.first >= end) break;
                if (begin < key.first + key.second) stale_refused.push_back(key);
            }
            if (ids.empty() && stale_refused.empty()) return 0;
            if (retire_ticket == kAfterExecutes && own) unstamped_.store(true, std::memory_order_release);
            retired_views = ids.size();
            callbacks.reserve(ids.size());
            std::vector<Key> unshared;  // shared answers that go with their views
            const std::size_t first_retired = retired_.size();
            for (const auto id : ids) {
                View& v = views_[id];
                if constexpr (!std::is_same_v<std::decay_t<Copy>, NoCopy>) {
                    if (v.paged) {  // the view's bytes, into the slots of its pages
                        bool copied = false;
                        GeometryPages& pages = store(v.shift);
                        const Address at = v.source - v.shift;
                        for (auto p = at & ~(tile_size - 1); p < at + v.size; p += tile_size) {
                            const Address a = (std::max)(p, at), b = (std::min)(p + tile_size, at + v.size);
                            GeometryPages::Page& page = *pages.find(p);
                            const auto result =
                                final_copy(page.data + (a - p), reinterpret_cast<const std::uint8_t*>(a + v.shift), b - a);
                            keep(v.shift, p, page, a - p, b - a);
                            if (result != GeometryCopy::copied) continue;
                            copied = true;
                            uploaded_ += b - a;
                        }
                        final_copies_ += copied;
                    } else if (v.ready && final_copy(v.dst, reinterpret_cast<const std::uint8_t*>(v.source), v.size) ==
                                              GeometryCopy::copied) {
                        ++final_copies_;
                        uploaded_ += v.size;
                    }
                }
                detach_tiles_locked(id, v.source, v.size);
                if (v.ready) {
                    --ready_;
                    v.ready = false;
                }
                callbacks.push_back({v.source, v.size, v.va});
                if (!v.paged) retired_.push_back({v.va, v.size, retire_ticket, 0});  // a page keeps its slot
                // The requests answered inside this view lose their answer with it, and what was made through those
                // addresses is told to the caller as the view's own is.
                for (const auto& [key, va] : v.shares) {
                    callbacks.push_back({key.first, key.second, va});
                    if (const auto it = shared_.find(key); it != shared_.end() && it->second.view == id) {
                        shared_.erase(it);
                        unshared.push_back(key);
                    }
                }
                v.shares.clear();
            }
            if (!ids.empty()) {
                std::unique_lock structure(structure_mutex_);
                for (const auto id : ids) {
                    View& v = views_[id];
                    if (v.paged) {
                        page_keys_.erase({v.source, v.size});
                    } else {
                        keys_.erase({v.source, v.size});
                        by_address_.erase(v.bda);
                    }
                    v.alive = false;
                }
            }
            {
                std::unique_lock fast(fast_mutex_);
                for (const auto id : ids) fast_.erase({views_[id].source, views_[id].size});
                for (const auto& k : unshared) fast_.erase(k);
                for (const auto& k : stale_refused)
                    if (!shared_.contains(k)) fast_.erase(k);
            }
            // No resolve() or find() answers these views from here on, so a replay that begins now cannot name them:
            // they wait only for the replays begun so far.
            if (retire_ticket == kAfterExecutes && !ids.empty()) {
                std::uint64_t epoch = 0;
                {
                    std::lock_guard execute(execute_mutex_);
                    epoch = execute_serial_;
                }
                for (std::size_t i = first_retired; i < retired_.size(); ++i) retired_[i].epoch = epoch;
            }
            for (const auto& k : stale_refused) refused_.erase(k);
            for (const auto id : ids) {
                free_ids_.push_back(id);
                --live_views_;
                ++evicted_;
            }
            retired_count_.store(retired_.size(), std::memory_order_release);
        }
        for (const auto& item : callbacks) on_retire(item.source, item.size, item.va);
        return retired_views;
    }

    // Frees backing storage for retired views whose GPU retire_ticket <= completed_ticket, returning their budget
    // and bumping free_generation_ so previously refused ranges retry on the next resolve().
    template<class Device>
    std::size_t reap(Device& device, std::uint64_t completed_ticket = UINT64_MAX) {
        if (!has_retired()) return 0;
        std::lock_guard lock(mutex_);
        std::size_t freed = 0;
        std::size_t keep = 0;
        for (std::size_t i = 0; i < retired_.size(); ++i) {
            const Retired& r = retired_[i];
            if (r.ticket != kAfterExecutes && r.ticket <= completed_ticket) {
                pool_.free(device, r.va, r.size);
                bytes_ -= r.size;
                ++reaped_;
                ++freed;
            } else {
                if (keep != i) retired_[keep] = r;
                ++keep;
            }
        }
        retired_.resize(keep);
        retired_count_.store(retired_.size(), std::memory_order_release);
        if (freed) free_generation_.fetch_add(1, std::memory_order_release);
        return freed;
    }

    // Drains released title ranges recorded by xmem (retiring matching views at `retire_ticket`, with `final_copy` as
    // retire_range takes it) and reaps retired views whose GPU work completed by `completed_ticket`.
    template<class Device, class OnRetire = NoopRetire, class Copy = NoCopy>
    void drain_released(Device& device, std::uint64_t retire_ticket, std::uint64_t completed_ticket,
                        OnRetire&& on_retire = {}, Copy&& final_copy = {}) {
        std::vector<std::pair<Address, Address>> ranges;
        leonida::geometry_writes::take_released(releases_, ranges);
        for (const auto& [begin, end] : ranges) {
            retire_range(begin, end, retire_ticket, on_retire, final_copy);
            leonida::title_gpu_views::Range pair{};
            if (end > begin && leonida::title_gpu_views::view_at(begin, 1, pair) &&
                begin >= pair.gpu && begin - pair.gpu < pair.size) {
                const Address offset = begin - pair.gpu;
                const Address span = (std::min)(end - begin, pair.size - offset);
                retire_range(pair.cpu + offset, pair.cpu + offset + span, retire_ticket, on_retire, final_copy);
            }
        }
        reap(device, completed_ticket);
    }

    template<class Copy>
    void refresh(Copy copy) {
        if (!effective_cap()) return;
        // One refresh at a time (its scratch members, and mutex_ is let go during the walk below); taken before mutex_.
        std::lock_guard serial(refresh_mutex_);
        std::unique_lock lock(mutex_);
        ++submissions_;
        check_pages(copy);
        check_stale(copy);
        auto now = leonida::geometry_writes::state().serial.load(std::memory_order_acquire);
        if (serial_ == now && !retry_) return;
        const auto start = std::chrono::steady_clock::now();
        const auto before = uploaded_;
        serial_ = now;
        retry_ = false;
        refreshing_ = true;
        struct RefreshGuard {
            bool& flag;
            ~RefreshGuard() { flag = false; }
        } guard{refreshing_};
        // The views over each tile written since, with those tiles (in address order, as tiles_ is): a ready view
        // copies only them, 64 KiB each, not the whole view again (LEONIDA_GEOMETRY_WHOLE_VIEWS=1: whole views).
        static const bool whole = [] {
            const char* v = std::getenv("LEONIDA_GEOMETRY_WHOLE_VIEWS");
            return v && *v && *v != '0';
        }();
        // One pass over the tiles: each written tile is read once and copied into every view over it, not view by
        // view (speed-16: up to 63 written tiles under 918 views a refresh, ~58,000 per-view lookups and copies,
        // 30-80 ms). A view over a tile that cannot be guarded yet (retry) is left as it is this time; a view not
        // filled yet is filled whole, once.
        marks_.assign(views_.size(), 0);
        written_vas_.clear();
        // The pass over the watched tiles makes a VirtualQuery and a VirtualProtect for each written one (tens of
        // milliseconds to a few hundred under Wine). resolve() waits for mutex_, and a new V# resolved while a
        // submission fixes its console heap slots then waited for the whole pass (speed-35: 116 ms of fixing a
        // submission with indirect draws on). So the lock is let go every 64 tiles. Walking by key (lower_bound)
        // survives both inserts from resolve() and erasures from retire_range() while unlocked.
        Address cursor = 0;
        bool have_cursor = true;
        std::size_t walked = 0;
        while (have_cursor) {
            auto it = tiles_.lower_bound(cursor);
            if (it == tiles_.end()) break;
            const Address va = it->first;
            Tile& tile = it->second;
            const bool written = update(va, tile);
            if (tile.retry)
                for (auto id : tile.views)
                    if (id < marks_.size() && views_[id].alive) marks_[id] |= kPinned;
            if (written) written_vas_.push_back(va);
            if (va > UINTPTR_MAX - tile_size) have_cursor = false;
            else cursor = va + tile_size;
            if (!(++walked & 63)) {
                lock.unlock();
                lock.lock();
            }
        }
        const std::size_t changed_tiles = written_vas_.size();
        tile_reads_.clear();
        tile_scratch_.clear();
        std::size_t changed_views = 0;
        for (const Address va : written_vas_) {
            const auto tile_it = tiles_.find(va);
            if (tile_it == tiles_.end()) continue;
            Tile& tile = tile_it->second;
            stale_copied(va, tile.version);
            const std::uint8_t* read = nullptr;
            bool read_done = false;
            if (auto* page = pages_.find(va)) {  // once, however many views cover it
                read = read_tile(va, copy);
                read_done = true;
                bool ok = true;
                if (read) {
                    std::memcpy(page->data, read, tile_size);
                    ++page_copies_;
                    uploaded_ += tile_size;
                } else {
                    ok = copy_page(page->data, va, copy);
                }
                page->stale = !ok;
                page->version = tile.version;
                if (!ok) tile.retry = retry_ = true;
            }
            if (shift_) {
                if (!read_done) {
                    read = read_tile(va, copy);
                    read_done = true;
                }
                refresh_shifted(va, tile, read, copy);
            }
            for (const auto id : tile.views) {
                if (id >= marks_.size()) continue;  // made by resolve() during the walk above: filled whole there
                View& v = views_[id];
                if (!v.alive || v.paged) continue;
                std::uint8_t& mark = marks_[id];
                if (mark & kPinned) {
                    // update() has taken this tile's write, and a view that waits on another of its tiles (a read in
                    // flight) is left as it is, so the write would never be reported again. Report it next time.
                    tile.retry = retry_ = true;
                    continue;
                }
                if (mark & kWhole) continue;
                if (!(mark & kTouched)) {
                    mark |= kTouched;
                    ++changed_views;
                }
                if (whole || !v.ready) {
                    mark |= kWhole;
                    continue;
                }
                if (!read_done) {
                    read = read_tile(va, copy);
                    read_done = true;
                }
                const Address from = (std::max)(va, v.source), to = (std::min)(va + tile_size, v.source + v.size);
                if (from >= to) continue;
                if (read) {
                    std::memcpy(v.dst + (from - v.source), read + (from - va), to - from);
                } else if (copy(v.dst + (from - v.source), reinterpret_cast<const std::uint8_t*>(from), to - from) !=
                           GeometryCopy::copied) {
                    mark |= kWhole;  // filled whole below, which zeroes it if that fails too
                    continue;
                }
                uploaded_ += to - from;
                if (!(mark & kCounted)) {
                    mark |= kCounted;
                    ++uploads_;
                    ++tile_fills_;
                }
            }
        }
        for (std::size_t id = 0; id < marks_.size(); ++id)
            if ((marks_[id] & (kWhole | kPinned)) == kWhole && views_[id].alive) fill(views_[id], copy);
        written_vas_.clear();
        if (uploaded_ != before) ++dirty_refreshes_;
        refilled_ += uploaded_ - before;
        const auto end = std::chrono::steady_clock::now();
        refresh_time_ += end - start;
        // Every 10 s: what the refreshes since the last line did.
        window_.refreshes += 1;
        window_.tiles += changed_tiles;
        window_.views += changed_views;
        window_.bytes += uploaded_ - before;
        window_.time += end - start;
        if (end - window_.since >= std::chrono::seconds(10)) {
            std::fprintf(stderr,
                         "[rt] geometry refresh: %llu refreshes with writes in %.0f s: %.1f written tiles and %.1f views "
                         "each, %.1f KiB copied each, %.3f ms each; %zu tiles watched, %zu views\n",
                         static_cast<unsigned long long>(window_.refreshes),
                         std::chrono::duration<double>(end - window_.since).count(),
                         double(window_.tiles) / double(window_.refreshes),
                         double(window_.views) / double(window_.refreshes),
                         double(window_.bytes) / 1024.0 / double(window_.refreshes),
                         std::chrono::duration<double, std::milli>(window_.time).count() / double(window_.refreshes),
                         tiles_.size(), live_views_);
            window_ = {};
            window_.since = end;
        }
    }

    // The blocks the copies live in and the page store's windows (a window whole: where it has no page it reads zero),
    // without the views' locks. f(device address, bytes).
    template<class F>
    void for_each_block(F&& f) const {
        pool_.for_each_block(f);
        pages_.for_each_window(f);
        for (const auto& s : shifted_) s.for_each_window(f);
    }
    std::uint64_t layout_generation() const {
        std::uint64_t n = pool_.layout_generation() + pages_.layout_generation();
        for (const auto& s : shifted_) n += s.layout_generation();
        return n;
    }

    // What the device address `bda` reaches: `bytes` from it on, `host` the same bytes in the runtime's memory, of which
    // `host_bytes` (when asked) follow there: all of them for a copy of its own, up to the end of the page in a window.
    bool lookup(VkDeviceAddress bda, std::uint64_t& host, std::uint64_t& bytes, std::uint64_t* source = nullptr,
                bool* populated = nullptr, std::uint64_t* host_bytes = nullptr) const {
        std::shared_lock lock(structure_mutex_);
        auto it = by_address_.upper_bound(bda);
        if (it != by_address_.begin()) {
            --it;
            const auto offset = bda - it->first;
            const auto& v = views_[it->second];
            if (v.alive && offset < v.size) {
                bytes = v.size - offset;
                host = reinterpret_cast<Address>(v.dst) + offset;
                if (source) *source = v.source + offset;
                if (populated) *populated = v.ready;
                if (host_bytes) *host_bytes = bytes;
                return true;
            }
        }
        bool found = pages_.lookup(bda, host, bytes, source, host_bytes);
        for (unsigned shift = 1; !found && shift <= shifted_.size(); ++shift) {
            found = shifted_[shift - 1].lookup(bda, host, bytes, source, host_bytes);
            if (found && source) *source += shift;
        }
        if (!found) return false;
        if (populated) *populated = true;
        return true;
    }
    void report() const {
        if (!effective_cap()) return;
        std::lock_guard lock(mutex_);
        std::fprintf(stderr, "[rt] geometry buffers: seen %zu, backed %zu (%llu bytes), populated %llu, cap %llu MiB, "
                             "cap refused %llu, retried ok %llu, evicted %llu (reaped %llu, retired %zu, copied at "
                             "retirement %llu), allocation failures %llu, uploads %llu (%llu bytes), watched tiles %zu, "
                             "reserved %llu bytes (%s)\n",
                     keys_.size() + page_keys_.size() + refused_.size(), live_views_, (unsigned long long)bytes_,
                     (unsigned long long)ready_,
                     (unsigned long long)(effective_cap() >> 20), (unsigned long long)cap_refusals_,
                     (unsigned long long)retries_succeeded_, (unsigned long long)evicted_,
                     (unsigned long long)reaped_, retired_.size(), (unsigned long long)final_copies_,
                     (unsigned long long)allocation_failures_,
                     (unsigned long long)uploads_, (unsigned long long)uploaded_, tiles_.size(),
                     static_cast<unsigned long long>(pool_.reserved()),
                     pool_.system_memory() ? "system memory" : "device-local");
        std::fprintf(stderr, "[rt] geometry refresh: %llu/%llu submissions uploaded dirty views, %llu bytes (%llu views by "
                             "their written tiles only); %.3f s checking and refreshing sources, %llu bytes cleared\n",
                     static_cast<unsigned long long>(dirty_refreshes_), static_cast<unsigned long long>(submissions_),
                     static_cast<unsigned long long>(refilled_), static_cast<unsigned long long>(tile_fills_),
                     std::chrono::duration<double>(refresh_time_).count(), static_cast<unsigned long long>(cleared_));
        std::fprintf(stderr, "[rt] geometry duplication: %llu of %llu bytes copied were held by another copy already; "
                             "%llu copies (%llu bytes) lay wholly inside one; sharing %s: %llu requests answered inside "
                             "a larger copy (%llu bytes not copied), %zu of them live\n",
                     static_cast<unsigned long long>(held_bytes_), static_cast<unsigned long long>(copied_bytes_),
                     static_cast<unsigned long long>(inside_copies_), static_cast<unsigned long long>(inside_bytes_),
                     share_ ? "on" : "off", static_cast<unsigned long long>(share_answers_),
                     static_cast<unsigned long long>(share_bytes_), shared_.size());
        if (!paging_) return;
        const auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
        std::fprintf(stderr, "[rt] geometry pages (level %u): %zu title pages have a slot (%llu bytes reserved in %zu "
                             "blocks), %zu windows; %zu views live from pages, %llu made (%llu bytes asked), %llu page "
                             "copies, %llu bind failures; own copies made: written %llu (%llu bytes), not known to be "
                             "read %llu (%llu), unaligned %llu (%llu), too large %llu (%llu), no window %llu (%llu), "
                             "no room for pages %llu (%llu)\n",
                     paging_,
                     pages_.page_count(), u(pages_.reserved()), pages_.block_count(), pages_.window_count(),
                     page_keys_.size(), u(page_views_), u(page_view_bytes_), u(page_copies_), u(bind_failures_.load()),
                     u(own_count_[own_written]), u(own_bytes_[own_written]), u(own_count_[own_unknown]),
                     u(own_bytes_[own_unknown]), u(own_count_[own_unaligned]),
                     u(own_bytes_[own_unaligned]), u(own_count_[own_too_large]), u(own_bytes_[own_too_large]),
                     u(own_count_[own_no_window]), u(own_bytes_[own_no_window]), u(own_count_[own_no_room]),
                     u(own_bytes_[own_no_room]));
        if (!shift_) return;
        for (unsigned k = 0; k < shifted_.size(); ++k)
            std::fprintf(stderr, "[rt] geometry pages shifted by %u: %zu title pages have a slot (%llu bytes reserved), "
                                 "%zu windows; %llu views made (%llu bytes asked)\n",
                         k + 1, shifted_[k].page_count(), u(shifted_[k].reserved()), shifted_[k].window_count(),
                         u(shift_views_[k]), u(shift_view_bytes_[k]));
    }
    template<class Device>
    void release(Device& d) {
        std::lock_guard lock(mutex_);
        for (auto& [va, tile] : tiles_) {
            for (auto [peer, cell] : tile.peers) leonida::geometry_writes::release(peer);
            if (tile.primary) leonida::geometry_writes::release(va);
        }
        tiles_.clear();
        {
            std::unique_lock structure(structure_mutex_);
            keys_.clear();
            page_keys_.clear();
            by_address_.clear();
            views_.clear();
        }
        {
            std::unique_lock fast(fast_mutex_);
            fast_.clear();
        }
        refused_.clear();
        shared_.clear();
        kept_.clear();
        check_cursor_ = 0;
        max_view_bytes_ = 0;
        max_refused_bytes_ = 0;
        free_ids_.clear();
        retired_.clear();
        retired_count_.store(0, std::memory_order_release);
        unstamped_.store(false, std::memory_order_release);
        live_views_ = 0;
        bytes_ = 0;
        ready_ = 0;
        std::unique_lock structure(structure_mutex_);
        pool_.release(d);
        pages_.release(d);
        for (auto& s : shifted_) s.release(d);
    }
};
} // namespace rt::d3d12
