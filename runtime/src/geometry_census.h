#pragma once
// LOCAL DIAGNOSTIC. LEONIDA_GEOMETRY_CENSUS=<seconds>: where the title's geometry goes, reported to stderr every
// <seconds> and then started again. Unset, nothing here runs and the replay records what it always did.
//
// Three sets of counters, kept per row. A row is a compute program, a pair of graphics shaders with the shape of what
// they draw into, or a draw the replay drops:
//  - what the replay recorded: direct draws, direct mesh dispatches, indirect calls;
//  - what the indirect clamp pass read in the title's argument lists (indirect_clamp.comp, counter words 16-23): the
//    records, those that ask for no work, those never filled, and the work that runs. A list that culling wrote
//    nothing into shows as empty records, or as a count of zero;
//  - a pipeline-statistics query around each draw: vertices shaded, primitives into and out of the clipper, pixels.
// A dropped indexed indirect draw has its lists read by a clamp pass of its own, whose output nothing uses.
#include <vulkan/vulkan.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace leonida::census {

inline double period_seconds() {
    static const double seconds = [] {
        const char* v = std::getenv("LEONIDA_GEOMETRY_CENSUS");
        if (!v || !*v) return 0.0;
        const double s = std::atof(v);
        return s > 0 ? s : 0.0;
    }();
    return seconds;
}
inline bool enabled() { return period_seconds() > 0; }

// The most records of a dropped draw's list that are read: the scratch they take is the census's alone.
inline constexpr std::uint32_t dropped_list_records = 4096;

// The clamp pass's census counters: this many words, from word `clamp_first_word` of its counter block.
inline constexpr std::uint32_t clamp_first_word = 16;
inline constexpr std::uint32_t clamp_words = 8;

enum class Type : std::uint8_t { compute, graphics, dropped, dropped_indexed, dropped_compute };

struct Key {
    Type type = Type::graphics;
    std::uint8_t colors = 0;  // graphics: colour targets bound
    std::uint8_t depth = 0;   // graphics: a depth target is bound
    std::uint32_t width = 0, height = 0;  // graphics: the render area
    const char* a = nullptr;  // shader names (ShaderLibrary-owned, immutable)
    const char* b = nullptr;
};

struct Totals {
    // What the replay recorded.
    std::uint64_t draws = 0, vertices = 0, mesh_draws = 0, mesh_groups = 0, mesh_groups_cut = 0;
    std::uint64_t indirect_calls = 0, indirect_max_records = 0, indirect_unclamped = 0, dropped = 0;
    // What the clamp pass read.
    std::uint64_t lists = 0, zero_counts = 0, records = 0, empty = 0, unfilled = 0, work = 0, cut = 0;
    std::uint32_t largest = 0;
    // The pipeline-statistics queries.
    std::uint64_t queried = 0, no_primitives = 0, no_pixels = 0, vs = 0, clip_in = 0, clip_out = 0, pixels = 0;

    void add(const Totals& o) {
        draws += o.draws, vertices += o.vertices, mesh_draws += o.mesh_draws, mesh_groups += o.mesh_groups;
        mesh_groups_cut += o.mesh_groups_cut, indirect_calls += o.indirect_calls;
        indirect_max_records += o.indirect_max_records, indirect_unclamped += o.indirect_unclamped, dropped += o.dropped;
        lists += o.lists, zero_counts += o.zero_counts, records += o.records, empty += o.empty, unfilled += o.unfilled;
        work += o.work, cut += o.cut, largest = std::max(largest, o.largest);
        queried += o.queried, no_primitives += o.no_primitives, no_pixels += o.no_pixels, vs += o.vs;
        clip_in += o.clip_in, clip_out += o.clip_out, pixels += o.pixels;
    }
    std::uint64_t weight() const { return draws + mesh_draws + records + dropped + indirect_calls; }
};

// The rows and their totals since the last report. Rows keep their numbers for the whole process.
class Book {
public:
    static Book& get() {
        static Book book;
        return book;
    }

    // A row's number, from 1; 0 means no row.
    std::uint32_t id(const Key& k) {
        std::lock_guard lock(mutex_);
        const auto key = std::make_tuple(k.type, k.colors, k.depth, k.width, k.height,
                                         reinterpret_cast<std::uintptr_t>(k.a), reinterpret_cast<std::uintptr_t>(k.b));
        const auto [it, fresh] = ids_.try_emplace(key, std::uint32_t(rows_.size()) + 1u);
        if (fresh) rows_.push_back({k, {}});
        return it->second;
    }

    // A row's shape and shader names, as text.
    std::string describe(std::uint32_t id) {
        std::lock_guard lock(mutex_);
        if (!id || id > rows_.size()) return "?";
        const Key& k = rows_[id - 1].key;
        return std::to_string(k.width) + "x" + std::to_string(k.height) + " c" + std::to_string(k.colors) + " d" +
               std::to_string(k.depth) + " " + (k.a ? k.a : "-") + " | " + (k.b ? k.b : "-");
    }

    // A row's totals since the last report.
    Totals totals(std::uint32_t id) {
        std::lock_guard lock(mutex_);
        return id && id <= rows_.size() ? rows_[id - 1].totals : Totals{};
    }

    template<typename F> void add(std::uint32_t id, F&& f) {
        std::lock_guard lock(mutex_);
        if (id && id <= rows_.size()) f(rows_[id - 1].totals);
    }

    // The clamp pass's census words of one call (indirect_clamp.comp, words 16-23).
    void add_clamp(std::uint32_t id, const std::uint32_t* w) {
        add(id, [w](Totals& t) {
            t.lists += w[0], t.zero_counts += w[1], t.records += w[2], t.empty += w[3];
            t.unfilled += w[4], t.work += w[5], t.cut += w[6], t.largest = std::max(t.largest, w[7]);
        });
    }

    // One draw's statistics: vertex shader invocations, clipper input and output primitives, fragment invocations.
    void add_raster(std::uint32_t id, const std::uint64_t* r) {
        add(id, [r](Totals& t) {
            ++t.queried, t.vs += r[0], t.clip_in += r[1], t.clip_out += r[2], t.pixels += r[3];
            if (!r[2]) ++t.no_primitives;
            if (!r[3]) ++t.no_pixels;
        });
    }

    void note_unqueried() {
        std::lock_guard lock(mutex_);
        ++unqueried_;
    }
    void note_uncounted_clamp() {
        std::lock_guard lock(mutex_);
        ++uncounted_;
    }

    void maybe_report(std::uint64_t frame) {
        if (!enabled()) return;
        std::lock_guard lock(mutex_);
        const auto now = std::chrono::steady_clock::now();
        seen_frame_ = frame;
        const double wall = std::chrono::duration<double>(now - last_report_).count();
        if (wall < period_seconds()) return;
        report_locked(wall, frame - last_frame_, frame);
        last_report_ = now;
        last_frame_ = frame;
    }

private:
    Book() = default;
    // What is left over is reported when the process ends of its own accord.
    ~Book() {
        if (!enabled() || rows_.empty()) return;
        const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - last_report_).count();
        report_locked(wall, seen_frame_ - last_frame_, seen_frame_);
    }

    struct Row {
        Key key;
        Totals totals;
    };
    using Id = std::tuple<Type, std::uint8_t, std::uint8_t, std::uint32_t, std::uint32_t, std::uintptr_t, std::uintptr_t>;
    using Listed = std::vector<std::pair<Key, Totals>>;

    static unsigned long long u(std::uint64_t v) { return static_cast<unsigned long long>(v); }

    static void print_recorded(const Totals& t) {
        std::fprintf(stderr, " | draws %llu (%llu vertices), mesh draws %llu (%llu groups, %llu cut), indirect calls %llu "
                             "(max records %llu, unclamped %llu)",
                     u(t.draws), u(t.vertices), u(t.mesh_draws), u(t.mesh_groups), u(t.mesh_groups_cut),
                     u(t.indirect_calls), u(t.indirect_max_records), u(t.indirect_unclamped));
    }
    static void print_lists(const Totals& t) {
        std::fprintf(stderr, " | lists read %llu (count 0: %llu), records %llu: empty %llu, unfilled %llu; work %llu, "
                             "cut %llu, largest ask %u",
                     u(t.lists), u(t.zero_counts), u(t.records), u(t.empty), u(t.unfilled), u(t.work), u(t.cut),
                     t.largest);
    }
    static void print_raster(const Totals& t) {
        std::fprintf(stderr, " | queried %llu: no primitive %llu, no pixel %llu; vs %llu, clip in %llu out %llu, "
                             "pixels %llu",
                     u(t.queried), u(t.no_primitives), u(t.no_pixels), u(t.vs), u(t.clip_in), u(t.clip_out),
                     u(t.pixels));
    }

    static void sort_and_cut(Listed& rows, std::size_t top) {
        std::sort(rows.begin(), rows.end(),
                  [](const auto& x, const auto& y) { return x.second.weight() > y.second.weight(); });
        if (rows.size() > top) rows.resize(top);
    }

    void report_locked(double wall, std::uint64_t frames, std::uint64_t frame) {
        Listed compute, graphics, dropped_indexed, dropped, dropped_compute, shapes;
        std::map<std::tuple<std::uint8_t, std::uint8_t, std::uint32_t, std::uint32_t>, Totals> by_shape;
        for (auto& row : rows_) {
            const Totals t = std::exchange(row.totals, Totals{});
            if (!t.weight() && !t.lists && !t.queried) continue;
            switch (row.key.type) {
            case Type::compute: compute.push_back({row.key, t}); break;
            case Type::graphics:
                graphics.push_back({row.key, t});
                by_shape[{row.key.colors, row.key.depth, row.key.width, row.key.height}].add(t);
                break;
            case Type::dropped_indexed: dropped_indexed.push_back({row.key, t}); break;
            case Type::dropped: dropped.push_back({row.key, t}); break;
            case Type::dropped_compute: dropped_compute.push_back({row.key, t}); break;
            }
        }
        for (const auto& [s, t] : by_shape)
            shapes.push_back({Key{Type::graphics, std::get<0>(s), std::get<1>(s), std::get<2>(s), std::get<3>(s)}, t});
        std::fprintf(stderr, "[rt] census: %.1f s, %llu frames (to frame %llu); rows: %zu pass shapes, %zu compute, %zu "
                             "graphics, %zu dropped indexed, %zu dropped other; %llu draws unqueried, %llu clamp calls "
                             "uncounted\n",
                     wall, u(frames), u(frame), shapes.size(), compute.size(), graphics.size(), dropped_indexed.size(),
                     dropped.size() + dropped_compute.size(), u(unqueried_), u(uncounted_));
        unqueried_ = uncounted_ = 0;
        sort_and_cut(shapes, 24);
        sort_and_cut(compute, 40);
        sort_and_cut(graphics, 30);
        sort_and_cut(dropped_indexed, 20);
        sort_and_cut(dropped, 10);
        sort_and_cut(dropped_compute, 10);
        const auto name = [](const char* s) { return s ? s : "-"; };
        for (const auto& [k, t] : shapes) {
            std::fprintf(stderr, "[rt] census pass %ux%u colors %u depth %u", k.width, k.height, unsigned(k.colors),
                         unsigned(k.depth));
            print_recorded(t);
            print_lists(t);
            print_raster(t);
            std::fputc('\n', stderr);
        }
        for (const auto& [k, t] : compute) {
            std::fprintf(stderr, "[rt] census compute %s", name(k.a));
            std::fprintf(stderr, " | indirect calls %llu (max records %llu, unclamped %llu)", u(t.indirect_calls),
                         u(t.indirect_max_records), u(t.indirect_unclamped));
            print_lists(t);
            std::fputc('\n', stderr);
        }
        for (const auto& [k, t] : graphics) {
            std::fprintf(stderr, "[rt] census graphics %s + %s (%ux%u colors %u depth %u)", name(k.a), name(k.b), k.width,
                         k.height, unsigned(k.colors), unsigned(k.depth));
            print_recorded(t);
            print_lists(t);
            print_raster(t);
            std::fputc('\n', stderr);
        }
        for (const auto& [k, t] : dropped_indexed) {
            std::fprintf(stderr, "[rt] census dropped-indexed %s + %s | draws dropped %llu (max records %llu)", name(k.a),
                         name(k.b), u(t.dropped), u(t.indirect_max_records));
            print_lists(t);
            std::fputc('\n', stderr);
        }
        for (const auto& [k, t] : dropped)
            std::fprintf(stderr, "[rt] census dropped %s + %s | draws dropped %llu\n", name(k.a), name(k.b), u(t.dropped));
        for (const auto& [k, t] : dropped_compute)
            std::fprintf(stderr, "[rt] census dropped-compute %s | indirect dispatches dropped %llu\n", name(k.a),
                         u(t.dropped));
        std::fflush(stderr);
    }

    std::mutex mutex_;
    std::map<Id, std::uint32_t> ids_;
    std::vector<Row> rows_;
    std::uint64_t unqueried_ = 0, uncounted_ = 0;
    std::uint64_t last_frame_ = 0, seen_frame_ = 0;
    std::chrono::steady_clock::time_point last_report_ = std::chrono::steady_clock::now();
};

// ---- the draws' pipeline-statistics queries ----

struct QueryFunctions {
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkCreateQueryPool create = nullptr;
    PFN_vkCmdResetQueryPool reset = nullptr;
    PFN_vkCmdBeginQuery begin = nullptr;
    PFN_vkCmdEndQuery end = nullptr;
    PFN_vkGetQueryPoolResults results = nullptr;
    bool usable() const { return device && create && reset && begin && end && results; }
};

class RasterBatch;

// The query pools, one in use per submission. Needs the device's pipelineStatisticsQuery feature.
class Rasters {
public:
    static constexpr std::uint32_t capacity = 8192;
    static constexpr std::uint32_t none = UINT32_MAX;
    static constexpr std::size_t max_pools = 96;
    static constexpr std::uint32_t counters = 4;  // the bits below, lowest first: the order the results come in
    static constexpr VkQueryPipelineStatisticFlags statistics =
        VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
        VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT |
        VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;

    static Rasters& get() {
        static Rasters rasters;
        return rasters;
    }

    // A batch for a new submission, its pool's reset recorded in `cb` (outside any rendering scope); null when there
    // is no pool to be had.
    std::unique_ptr<RasterBatch> batch(const QueryFunctions& f, VkCommandBuffer cb);

private:
    friend class RasterBatch;
    struct Pool {
        VkQueryPool pool = VK_NULL_HANDLE;
        std::vector<std::uint32_t> rows;  // rows[i]: the row query i counts for
    };

    std::mutex mutex_;
    QueryFunctions fn_;
    std::vector<std::unique_ptr<Pool>> pools_;
    std::vector<Pool*> free_;
};

// One submission's queries. Kept with the command buffer until its submission has completed; the destructor reads them.
class RasterBatch {
public:
    RasterBatch(Rasters& owner, Rasters::Pool* pool) : owner_(owner), pool_(pool) {}
    RasterBatch(const RasterBatch&) = delete;
    RasterBatch& operator=(const RasterBatch&) = delete;
    ~RasterBatch() {
        if (submitted && !pool_->rows.empty()) read();
        std::lock_guard lock(owner_.mutex_);
        owner_.free_.push_back(pool_);
    }

    std::uint32_t begin(VkCommandBuffer cb, std::uint32_t row) {
        if (pool_->rows.size() >= Rasters::capacity) {
            Book::get().note_unqueried();
            return Rasters::none;
        }
        const auto index = std::uint32_t(pool_->rows.size());
        pool_->rows.push_back(row);
        owner_.fn_.begin(cb, pool_->pool, index, 0);
        return index;
    }
    void end(VkCommandBuffer cb, std::uint32_t index) {
        if (index != Rasters::none) owner_.fn_.end(cb, pool_->pool, index);
    }

    bool submitted = false;  // set once its command buffer is on a queue; nothing is read before

private:
    void read() {
        constexpr std::size_t stride = Rasters::counters + 1;  // the counters, then the availability word
        std::vector<std::uint64_t> data(pool_->rows.size() * stride, 0);
        const VkResult r = owner_.fn_.results(owner_.fn_.device, pool_->pool, 0, std::uint32_t(pool_->rows.size()),
                                              data.size() * sizeof(std::uint64_t), data.data(),
                                              stride * sizeof(std::uint64_t),
                                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (r != VK_SUCCESS && r != VK_NOT_READY) return;
        for (std::size_t i = 0; i < pool_->rows.size(); ++i) {
            if (data[i * stride + Rasters::counters])
                Book::get().add_raster(pool_->rows[i], &data[i * stride]);
            else
                Book::get().note_unqueried();
        }
    }

    Rasters& owner_;
    Rasters::Pool* pool_;
};

inline std::unique_ptr<RasterBatch> Rasters::batch(const QueryFunctions& f, VkCommandBuffer cb) {
    std::lock_guard lock(mutex_);
    if (!fn_.usable()) fn_ = f;
    if (!fn_.usable()) return nullptr;
    if (free_.empty()) {
        if (pools_.size() >= max_pools) return nullptr;
        VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
        info.queryCount = capacity;
        info.pipelineStatistics = statistics;
        VkQueryPool pool = VK_NULL_HANDLE;
        if (fn_.create(fn_.device, &info, nullptr, &pool) != VK_SUCCESS || !pool) return nullptr;
        pools_.push_back(std::make_unique<Pool>());
        pools_.back()->pool = pool;
        free_.reserve(pools_.size());
        free_.push_back(pools_.back().get());
    }
    Pool* pool = free_.back();
    auto batch = std::make_unique<RasterBatch>(*this, pool);
    free_.pop_back();
    pool->rows.clear();
    fn_.reset(cb, pool->pool, 0, capacity);
    return batch;
}

}  // namespace leonida::census
