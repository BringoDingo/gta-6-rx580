#pragma once
// LOCAL DIAGNOSTIC. LEONIDA_MESH_PROBE=<seconds>: every <seconds>, for one presented frame, copy aside what each
// mesh-as-compute pass wrote (its first output slots, and its group count when the draw is indirect), then save the
// copies to LEONIDA_MESH_PROBE_DIR for offline reading. LEONIDA_MESH_PROBE_START=<seconds> delays the first one.
// Needs LEONIDA_GEOMETRY_CENSUS (it names the pass). Unset, nothing here runs. The saved files hold the title's
// vertex data: never commit or share them.
//
// A sample: a 1280-byte header, then `slots` mesh slots. Header words: 0 magic, 1 frame, 2 slot bytes, 3 vertex
// offset, 4 vertex stride, 5 primitive offset, 6 max vertices, 7 max primitives, 8 slots copied, 9 groups of a direct
// draw (0xffffffff: indirect), 10 indirect, 11 record, 13 input entries; words 16..19 the clamped record's {x, y, z,
// vertices}, written by the GPU; from byte 80 the pass's description; from byte 256 the 32 user-data dwords; from byte
// 384 the input entries, 8 words each: {role (enum Role), offset in its table or its index, V# dwords 0..3, bytes
// copied, status (enum Status)}.
//
// Inputs (the meshlet pipeline's layout, as its shaders read it): user dwords 8 and 9 are arena offsets of two
// descriptor tables. What their V#s point at is copied by the GPU just before the pass, once per distinct range and
// captured frame (a "blob": 16-byte header {magic, offset low, bytes, offset high}, then the bytes; after the samples).
#include <vulkan/vulkan.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <map>
#include <tuple>
#include <utility>

namespace leonida::mesh_probe {

inline constexpr std::uint32_t header_bytes = 1280;
inline constexpr std::uint32_t max_slots = 4;
inline constexpr std::uint32_t max_inputs = 24;
inline constexpr std::uint32_t blob_magic = 0x424c424d;  // "MBLB"
enum Role : std::uint32_t { table_a = 0, table_b = 1, visible_list = 2, raw_a = 3, raw_b = 4, draw_slot = 5, direct_list = 6 };
enum Status : std::uint32_t { not_a_buffer = 0, copied = 1, outside_arena = 2, no_room = 3, copied_host = 4 };
inline constexpr std::uint32_t magic = 0x4252504d;     // "MPRB"
inline constexpr std::uint32_t unwritten = 0xdeadbeef;  // filled into the scratch before a sampled pass

inline double env_seconds(const char* name, double fallback) {
    const char* v = std::getenv(name);
    return v && *v ? std::atof(v) : fallback;
}
inline double period_seconds() {
    static const double s = env_seconds("LEONIDA_MESH_PROBE", 0.0);
    return s > 0 ? s : 0.0;
}

struct Config {
    VkBuffer buffer = VK_NULL_HANDLE;  // the arena: both ranges below are in it
    VkDeviceSize scratch = 0;          // the mesh scratch
    VkDeviceSize region = 0;           // the probe's own range
    VkDeviceSize bytes = 0;
    std::uint8_t* mapped = nullptr;    // the probe's range, host side
    VkDeviceSize arena_bytes = 0;      // the whole arena
    // A shader VA past the arena that a geometry copy backs: its host view, with `room` set to the bytes from there to
    // the copy's end; null when nothing does. Such a range is read by the CPU when the pass is recorded (status
    // copied_host), so it can be one refresh older than what the GPU reads.
    std::function<const std::uint8_t*(std::uint64_t va, std::uint64_t& room)> outside;
    // The descriptor tables the mesh passes read (user dwords 8 and 9, and the V#s in them) lie in a console descriptor
    // heap's GPU copy, at shader addresses past the arena (the heaps are placed after it). Not the arena and not a
    // geometry copy, so view() found nothing and every input
    // was logged as outside_arena. Copies `bytes` at shader VA `va` into `out` and returns true when a heap holds them;
    // false when none does or its lock is busy. Unset: those inputs stay outside_arena, as before.
    std::function<bool(std::uint64_t va, std::uint64_t bytes, std::vector<std::uint8_t>& out)> console;
};

struct Pass {
    std::uint32_t slot_bytes = 0, vertex_stride = 0, primitive_offset = 0, max_vertices = 0, max_primitives = 0;
    std::uint32_t direct_groups = 0xffffffffu;
    std::uint32_t record = 0;
    const std::uint32_t* user = nullptr;  // 32 dwords
};

struct Sample {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize scratch = 0;
    VkDeviceSize args = 0;   // where the clamped record's first 16 bytes go
    VkDeviceSize data = 0;   // where the slots go
    VkDeviceSize bytes = 0;  // of slots
    std::vector<VkBufferCopy> inputs;  // to run before the pass
};

class Probe {
public:
    static Probe& get() {
        static Probe probe;
        return probe;
    }

    void configure(const Config& c) {
        std::lock_guard lock(mutex_);
        config_ = c;
        started_ = Clock::now();
        last_ = started_;
    }

    // Called for every mesh pass. True: this pass is sampled and `out` says where.
    template<typename Describe>
    bool reserve(std::uint64_t frame, const Pass& pass, Describe&& describe, Sample& out) {
        if (!period_seconds()) return false;
        std::lock_guard lock(mutex_);
        if (!config_.mapped || !pass.slot_bytes || !pass.vertex_stride) return false;
        const auto now = Clock::now();
        if (state_ == State::idle) {
            if (seconds(started_, now) < env_seconds("LEONIDA_MESH_PROBE_START", 0.0)) return false;
            if (seconds(last_, now) < period_seconds()) return false;
            state_ = State::armed;
            frame_ = frame + 1;  // the next whole frame
            used_ = 0, count_ = 0, dropped_ = 0;
            blob_used_ = 0, blobs_.clear();
        }
        if (state_ == State::armed) {
            if (frame < frame_) return false;
            frame_ = frame;
            state_ = State::capturing;
        }
        if (state_ == State::capturing && frame != frame_) {
            state_ = State::settling;
            last_ = now;
            return false;
        }
        if (state_ == State::settling) {
            if (seconds(last_, now) < 20.0) return false;
            state_ = State::saving;
            std::thread([this] { save(); }).detach();
            return false;
        }
        if (state_ != State::capturing) return false;
        const std::string text = describe();
        if (!wanted(text)) return false;
        const std::uint32_t most = std::min(max_slots, pass.direct_groups);
        const std::uint32_t slots = std::uint32_t(std::min<std::uint64_t>(most, (768u << 10) / pass.slot_bytes));
        if (!slots) return false;
        const VkDeviceSize data = VkDeviceSize(slots) * pass.slot_bytes;
        const VkDeviceSize total = (header_bytes + data + 255) & ~VkDeviceSize(255);
        if (used_ + total + blob_used_ > config_.bytes) {
            ++dropped_;
            return false;
        }
        std::uint32_t header[header_bytes / 4] = {};
        header[0] = magic, header[1] = std::uint32_t(frame), header[2] = pass.slot_bytes, header[3] = 16;
        header[4] = pass.vertex_stride, header[5] = pass.primitive_offset, header[6] = pass.max_vertices;
        header[7] = pass.max_primitives, header[8] = slots, header[9] = pass.direct_groups;
        header[10] = pass.direct_groups == 0xffffffffu, header[11] = pass.record;
        header[16] = header[17] = header[18] = header[19] = 0xcdcdcdcdu;  // stays so if the copy never runs
        std::memcpy(reinterpret_cast<char*>(header) + 80, text.data(), std::min<std::size_t>(text.size(), 256 - 81));
        header[14] = header_bytes;
        std::uint8_t* at = config_.mapped + used_;
        std::memcpy(at, header, header_bytes);
        for (std::uint32_t s = 0; s < slots; ++s) {
            const std::uint32_t never = 0xcdcdcdcdu;
            std::memcpy(at + header_bytes + std::size_t(s) * pass.slot_bytes, &never, 4);
        }
        out.buffer = config_.buffer;
        out.scratch = config_.scratch;
        out.args = config_.region + used_ + 64;
        out.data = config_.region + used_ + header_bytes;
        out.bytes = data;
        used_ += total;
        ++count_;
        if (pass.user) inputs(pass.user, at, out);
        return true;
    }

private:
    // LEONIDA_MESH_PROBE_ONLY=<a,b,...>: sample only the passes whose description (the census name of the pass's
    // shaders) contains one of the comma-separated pieces, so a small range
    // holds every pass of those pipelines. Unset or empty: every pass, as before.
    static bool wanted(const std::string& text) {
        static const std::vector<std::string> pieces = [] {
            std::vector<std::string> out;
            const char* env = std::getenv("LEONIDA_MESH_PROBE_ONLY");
            const std::string all = env ? env : "";
            for (std::size_t from = 0; from <= all.size();) {
                std::size_t to = all.find(',', from);
                if (to == std::string::npos) to = all.size();
                if (to > from) out.push_back(all.substr(from, to - from));
                from = to + 1;
            }
            return out;
        }();
        if (pieces.empty()) return true;
        for (const std::string& piece : pieces)
            if (text.find(piece) != std::string::npos) return true;
        return false;
    }

    struct Blob {
        VkDeviceSize at = 0, source = 0, bytes = 0;  // in the probe's range; in the arena
    };

    // Host view of `bytes` at arena offset `va`; null when they leave the arena.
    const std::uint8_t* arena_at(std::uint64_t va, std::uint64_t bytes) const {
        if (!va || va > config_.arena_bytes || bytes > config_.arena_bytes - va) return nullptr;
        return config_.mapped - config_.region + va;
    }

    // Host view of `bytes` at shader VA `va`: in the arena, in a geometry copy past it, or in a console descriptor heap's
    // GPU copy (config_.console). The last is a copy in console_copy_, valid until the next view() call: every caller
    // reads what it needs before asking again.
    const std::uint8_t* view(std::uint64_t va, std::uint64_t bytes) const {
        if (const std::uint8_t* p = arena_at(va, bytes)) return p;
        if (va < config_.arena_bytes) return nullptr;
        if (config_.outside) {
            std::uint64_t room = 0;
            const std::uint8_t* p = config_.outside(va, room);
            if (p && room >= bytes) return p;
        }
        if (config_.console && bytes && bytes <= max_console_read && config_.console(va, bytes, console_copy_) &&
            console_copy_.size() >= bytes)
            return console_copy_.data();
        return nullptr;
    }
    static constexpr std::uint64_t max_console_read = 4u << 20;  // the largest input is 1 MiB

    // Copies [source, source + bytes) of the arena, or of a geometry copy, aside (once per captured frame).
    std::uint32_t blob(std::uint64_t source, std::uint64_t bytes, Sample& out) {
        const std::uint8_t* host = bytes ? view(source, bytes) : nullptr;
        if (!host) return outside_arena;
        const bool in_arena = arena_at(source, bytes) != nullptr;
        const std::uint32_t status = in_arena ? copied : copied_host;
        if (in_arena && source < config_.region + config_.bytes && config_.region < source + bytes) return outside_arena;
        if (blobs_.count({source, bytes})) return status;
        const VkDeviceSize total = (bytes + 255) & ~VkDeviceSize(255);
        if (used_ + blob_used_ + total > config_.bytes) return no_room;
        blob_used_ += total;
        const VkDeviceSize at = config_.bytes - blob_used_;
        blobs_[{source, bytes}] = Blob{at, source, bytes};
        if (in_arena) {
            std::memset(config_.mapped + at, 0xcd, bytes);
            out.inputs.push_back({source, config_.region + at, bytes});
        } else {
            std::memcpy(config_.mapped + at, host, bytes);
        }
        return status;
    }

    void inputs(const std::uint32_t* user, std::uint8_t* header, Sample& out) {
        std::memcpy(header + 256, user, 32 * 4);
        std::uint32_t n = 0;
        const auto entry = [&](std::uint32_t role, std::uint32_t offset, const std::uint32_t (&v)[4], std::uint64_t bytes,
                               std::uint32_t status) {
            if (n >= max_inputs) return;
            const std::uint32_t e[8] = {role, offset, v[0], v[1], v[2], v[3], std::uint32_t(bytes), status};
            std::memcpy(header + 384 + 32 * n++, e, sizeof e);
        };
        // A V# in a table: its range, capped, is copied aside.
        const auto buffer = [&](std::uint32_t role, std::uint32_t offset, std::uint64_t at, std::uint64_t cap) {
            std::uint32_t v[4] = {};
            const std::uint8_t* p = view(at, sizeof v);
            if (!p) return;
            std::memcpy(v, p, sizeof v);
            const std::uint64_t base = v[0] | (std::uint64_t(v[1] & 0xffffu) << 32);
            const std::uint32_t stride = (v[1] >> 16) & 0x3fffu;
            std::uint64_t bytes = stride ? std::uint64_t(stride) * v[2] : v[2];
            bytes = std::min(bytes, cap);
            if (!base || !bytes || (v[3] >> 30)) return entry(role, offset, v, 0, not_a_buffer);
            if (base < config_.arena_bytes) {
                bytes = std::min<std::uint64_t>(bytes, config_.arena_bytes - base);
            } else if (config_.outside) {
                std::uint64_t room = 0;
                if (config_.outside(base, room)) bytes = std::min(bytes, room);
            }
            entry(role, offset, v, bytes, blob(base, bytes, out));
        };
        const std::uint64_t a = user[8], b = user[9];
        for (const auto& [role, table, size] : {std::tuple{raw_a, a, 0x800u}, std::tuple{raw_b, b, 0x100u}}) {
            const std::uint32_t v[4] = {std::uint32_t(table), 0, size, 0};
            entry(role, 0, v, size, blob(table, size, out));
        }
        for (std::uint32_t offset = 0; offset < 0x100; offset += 0x20)
            buffer(table_b, offset, b + offset, offset == 0x40 ? 1u << 20 : 64u << 10);
        for (std::uint32_t offset = 0; offset < 0x100; offset += 0x20) buffer(table_a, offset, a + offset, 64u << 10);
        buffer(table_a, 0x400, a + 0x400, 64u << 10);
        buffer(table_a, 0x740, a + 0x740, 256u << 10);
        // The visible list: its descriptor's index is dword 0x7f8/4 of the buffer at a+0x400, in the table at user 13.
        const auto vsharp_base = [&](std::uint64_t at) -> std::uint64_t {
            std::uint32_t v[2] = {};
            const std::uint8_t* p = view(at, sizeof v);
            if (!p) return 0;
            std::memcpy(v, p, sizeof v);
            return v[0] | (std::uint64_t(v[1] & 0xffffu) << 32);
        };
        if (const std::uint64_t constants = vsharp_base(a + 0x400)) {
            if (const std::uint8_t* p = view(constants + 0x7f8, 4)) {
                std::uint32_t index = 0;
                std::memcpy(&index, p, 4);
                if (index < (1u << 22)) buffer(visible_list, index, user[13] + std::uint64_t(index) * 32, 1u << 20);
            }
        }
        // The other way the shader picks its visible list (user 12 bit 28 set, bit 27 clear): straight from the table
        // at user 13, at index user 12 & 0x3ff; the entry's offset word is that index.
        if ((user[12] & 0x18000000u) == 0x10000000u) {
            const std::uint32_t index = user[12] & 0x3ffu;
            buffer(direct_list, index, user[13] + std::uint64_t(index) * 32, 1u << 20);
        }
        // This draw's own dword of the buffer at a+0x740.
        if (const std::uint64_t draws = vsharp_base(a + 0x740)) {
            const std::uint32_t offset = (user[12] << 2) & 0x1ffffffcu;
            const std::uint32_t v[4] = {std::uint32_t(draws), 0, offset, 0};
            entry(draw_slot, offset, v, 64, blob(draws + offset, 64, out));
        }
        std::memcpy(header + 13 * 4, &n, 4);
    }

    using Clock = std::chrono::steady_clock;
    enum class State { idle, armed, capturing, settling, saving };
    static double seconds(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double>(b - a).count(); }

    void save() {
        VkDeviceSize used = 0;
        std::uint64_t frame = 0;
        std::uint32_t count = 0, dropped = 0;
        {
            std::lock_guard lock(mutex_);
            used = used_, frame = frame_, count = count_, dropped = dropped_;
        }
        // Saved packed: each sample's header (word 12: the slots that follow it), then those slots. An indirect pass
        // that ran no group keeps its header only.
        const char* dir = std::getenv("LEONIDA_MESH_PROBE_DIR");
        const std::string path = std::string(dir && *dir ? dir : ".") + "/meshprobe_" + std::to_string(frame) + ".bin";
        bool ok = false;
        std::uint64_t written = 0;
        std::uint32_t empty = 0;
        if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
            ok = true;
            std::vector<std::uint8_t> data;
            for (VkDeviceSize at = 0; ok && at < used;) {
                std::uint32_t header[header_bytes / 4];
                std::memcpy(header, config_.mapped + at, header_bytes);
                const std::size_t all = std::size_t(header[8]) * header[2];
                if (header[0] != magic || !all) break;
                const bool none = header[10] && header[16] == 0;
                header[12] = none ? 0 : header[8];
                ok = std::fwrite(header, 1, header_bytes, f) == header_bytes;
                if (!none) {
                    data.assign(config_.mapped + at + header_bytes, config_.mapped + at + header_bytes + all);
                    ok = ok && std::fwrite(data.data(), 1, all, f) == all;
                    written += all;
                } else {
                    ++empty;
                }
                written += header_bytes;
                at += (header_bytes + all + 255) & ~VkDeviceSize(255);
            }
            std::vector<Blob> blobs;
            {
                std::lock_guard lock(mutex_);
                for (const auto& [key, b] : blobs_) blobs.push_back(b);
            }
            for (const Blob& b : blobs) {
                if (!ok) break;
                const std::uint32_t head[4] = {blob_magic, std::uint32_t(b.source), std::uint32_t(b.bytes),
                                               std::uint32_t(std::uint64_t(b.source) >> 32)};
                data.assign(config_.mapped + b.at, config_.mapped + b.at + b.bytes);
                ok = std::fwrite(head, 1, sizeof head, f) == sizeof head &&
                     std::fwrite(data.data(), 1, data.size(), f) == data.size();
                written += sizeof head + b.bytes;
            }
            ok = !std::fclose(f) && ok;
        }
        std::fprintf(stderr, "[rt] meshprobe: frame %llu, %u passes sampled (%u did not fit, %u ran no group), %llu bytes "
                             "%s %s\n",
                     static_cast<unsigned long long>(frame), count, dropped, empty, static_cast<unsigned long long>(written),
                     ok ? "saved to" : "NOT saved to", path.c_str());
        std::lock_guard lock(mutex_);
        last_ = Clock::now();
        state_ = State::idle;
    }

    std::mutex mutex_;
    Config config_;
    State state_ = State::idle;
    Clock::time_point started_, last_;
    std::uint64_t frame_ = 0;
    VkDeviceSize used_ = 0;
    std::uint32_t count_ = 0, dropped_ = 0;
    VkDeviceSize blob_used_ = 0;  // taken from the top of the range
    std::map<std::pair<std::uint64_t, std::uint64_t>, Blob> blobs_;
    mutable std::vector<std::uint8_t> console_copy_;  // view()'s answer from a console heap
};

// LOCAL DIAGNOSTIC. LEONIDA_MESH_LEDGER=<seconds>: every <seconds>, for one presented frame, log EVERY mesh-as-compute
// draw and every dropped draw of that frame (not a sample): which pipeline (census row), which argument buffer and
// offset, what became of it (run, dropped with a reason, no pass could be built, direct with its groups) and, for an
// indirect mesh pass, the clamped record the GPU saw ({x, y, z, vertices of the draw...}, copied into the entry after
// the clamp pass). Written to LEONIDA_MESH_PROBE_DIR/ledger_<frame>.txt. Needs LEONIDA_GEOMETRY_CENSUS (it names rows).
// LEONIDA_MESH_LEDGER_START=<seconds> delays the first one. Unset, nothing here runs.
inline double ledger_period() {
    static const double s = env_seconds("LEONIDA_MESH_LEDGER", 0.0);
    return s > 0 ? s : 0.0;
}
enum LedgerKind : std::uint32_t { ledger_indirect_pass = 1, ledger_indirect_no_pass = 2, ledger_dropped = 3, ledger_direct = 4 };
// flags: bit 0 mesh, 1 indexed, 2 dropped for an indexed indirect draw, 3 records cut at the record cap, 4 direct groups
// clipped to the scratch, 5 mesh pass could not be built; bits 8..15 the drop reason (indirect_stats::Reason, 0xff: unresolved)
struct LedgerEntry {  // 128 bytes
    std::uint32_t frame = 0, kind = 0, row = 0, pass = 0;
    std::uint64_t pipeline = 0, argument_buffer = 0, argument_offset = 0;
    std::uint32_t records = 0, passes = 0, gx = 0, gy = 0, gz = 0, flags = 0;
    std::uint32_t user[8] = {};  // user data dwords 8..15
    std::uint32_t gpu[7] = {};   // the clamped record, copied by the GPU
    std::uint32_t pad = 0;
};
static_assert(sizeof(LedgerEntry) == 128);
inline constexpr VkDeviceSize ledger_gpu_offset = offsetof(LedgerEntry, gpu);

class Ledger {
public:
    static Ledger& get() {
        static Ledger l;
        return l;
    }
    void configure(VkBuffer buffer, VkDeviceSize region, VkDeviceSize bytes, std::uint8_t* mapped,
                   std::function<std::string(std::uint32_t)> describe) {
        std::lock_guard lock(mutex_);
        buffer_ = buffer, region_ = region, slots_ = bytes / sizeof(LedgerEntry), mapped_ = mapped;
        describe_ = std::move(describe);
        started_ = last_ = Clock::now();
    }
    bool enabled() const { return mapped_ && ledger_period() > 0; }
    VkBuffer buffer() const { return buffer_; }

    // Logs `e` when `frame` is the logged one. Returns the arena offset the GPU should copy the clamped record to (0: none).
    VkDeviceSize note(std::uint64_t frame, LedgerEntry e) {
        std::lock_guard lock(mutex_);
        if (!mapped_) return 0;
        const auto now = Clock::now();
        if (state_ == State::idle) {
            if (seconds(started_, now) < env_seconds("LEONIDA_MESH_LEDGER_START", 0.0)) return 0;
            if (seconds(last_, now) < ledger_period()) return 0;
            state_ = State::armed, frame_ = frame + 1, count_ = 0, dropped_ = 0;
        }
        if (state_ == State::armed && frame >= frame_) state_ = State::logging, frame_ = frame;
        if (state_ == State::logging && frame != frame_) state_ = State::settling, last_ = now;
        if (state_ == State::settling && seconds(last_, now) >= 5.0) {
            state_ = State::saving;
            std::thread([this] { save(); }).detach();
            return 0;
        }
        if (state_ != State::logging) return 0;
        if (count_ >= slots_) return ++dropped_, 0;
        e.frame = std::uint32_t(frame);
        for (auto& w : e.gpu) w = 0xcdcdcdcdu;
        std::memcpy(mapped_ + count_ * sizeof(LedgerEntry), &e, sizeof e);
        return region_ + count_++ * sizeof(LedgerEntry) + ledger_gpu_offset;
    }

private:
    using Clock = std::chrono::steady_clock;
    enum class State { idle, armed, logging, settling, saving };
    static double seconds(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double>(b - a).count(); }

    void save() {
        std::uint64_t count = 0, frame = 0, dropped = 0;
        {
            std::lock_guard lock(mutex_);
            count = count_, frame = frame_, dropped = dropped_;
        }
        const char* dir = std::getenv("LEONIDA_MESH_PROBE_DIR");
        const std::string path = std::string(dir && *dir ? dir : ".") + "/ledger_" + std::to_string(frame) + ".txt";
        std::uint64_t kinds[5] = {};
        bool ok = false;
        if (std::FILE* f = std::fopen(path.c_str(), "w")) {
            ok = true;
            std::fprintf(f, "# frame %llu entries %llu not logged (ledger full) %llu\n"
                            "# kind(1 indirect pass,2 no pass,3 dropped,4 direct) row pass pipeline argbuf argoff records passes gx gy gz "
                            "flags user8..15 clamped[7] | row description\n",
                         static_cast<unsigned long long>(frame), static_cast<unsigned long long>(count),
                         static_cast<unsigned long long>(dropped));
            for (std::uint64_t i = 0; i < count; ++i) {
                LedgerEntry e;
                std::memcpy(&e, mapped_ + i * sizeof(LedgerEntry), sizeof e);
                ++kinds[e.kind < 5 ? e.kind : 0];
                std::fprintf(f, "%u %u %u %llx %llx %llx %u %u %u %u %u %x", e.kind, e.row, e.pass,
                             static_cast<unsigned long long>(e.pipeline), static_cast<unsigned long long>(e.argument_buffer),
                             static_cast<unsigned long long>(e.argument_offset), e.records, e.passes, e.gx, e.gy, e.gz, e.flags);
                for (std::uint32_t w : e.user) std::fprintf(f, " %x", w);
                for (std::uint32_t w : e.gpu) std::fprintf(f, " %x", w);
                std::fprintf(f, " | %s\n", describe_ ? describe_(e.row).c_str() : "?");
            }
            ok = !std::fclose(f) && ok;
        }
        std::fprintf(stderr, "[rt] meshledger: frame %llu, %llu entries (indirect %llu, no pass %llu, dropped %llu, direct "
                             "%llu; %llu did not fit) %s %s\n",
                     static_cast<unsigned long long>(frame), static_cast<unsigned long long>(count),
                     static_cast<unsigned long long>(kinds[1]), static_cast<unsigned long long>(kinds[2]),
                     static_cast<unsigned long long>(kinds[3]), static_cast<unsigned long long>(kinds[4]),
                     static_cast<unsigned long long>(dropped), ok ? "saved to" : "NOT saved to", path.c_str());
        std::lock_guard lock(mutex_);
        last_ = Clock::now();
        state_ = State::idle;
    }

    std::mutex mutex_;
    VkBuffer buffer_ = VK_NULL_HANDLE;
    VkDeviceSize region_ = 0, slots_ = 0;
    std::uint8_t* mapped_ = nullptr;
    std::function<std::string(std::uint32_t)> describe_;
    State state_ = State::idle;
    Clock::time_point started_, last_;
    std::uint64_t frame_ = 0, count_ = 0, dropped_ = 0;
};

}  // namespace leonida::mesh_probe
