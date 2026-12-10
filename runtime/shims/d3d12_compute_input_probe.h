#pragma once

#include "../src/command_list.h"
#include "compute_probe_specs.h"
#include "../src/fsdraw_probe.h"
#include "../src/title_va_alias.h"
#include "../src/title_page_watch.h"
#include "xmem.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace rt::compute_probe {

// Probe lines are built whole and written in one call: other threads log between the pieces of a line otherwise
// (bis84: about a third of the texture lines were cut by another thread's line). Only a pointer is thread_local: the
// exe's TLS must fit the loader's 16 KiB template (bis85's first try, with the buffer itself thread_local, did not
// start), and AGENTS.md allows no thread_local with a destructor. Each probing thread's buffer is kept for good; a line
// past it is written in pieces.
struct LineBuffer {
    char data[16384];
    std::size_t used;
};
inline LineBuffer& line_buffer() {
    thread_local LineBuffer* buffer = nullptr;
    if (!buffer) buffer = new LineBuffer{};
    return *buffer;
}
inline void out(const char* format, ...) {
    auto& b = line_buffer();
    va_list args;
    va_start(args, format);
    const std::size_t room = sizeof(b.data) - b.used;
    const int n = std::vsnprintf(b.data + b.used, room, format, args);
    va_end(args);
    if (n < 0) return;
    if (std::size_t(n) >= room) {  // did not fit: write what was there, then this piece on its own
        b.data[b.used] = 0;
        std::fwrite(b.data, 1, b.used, stderr);
        b.used = 0;
        va_start(args, format);
        std::vfprintf(stderr, format, args);
        va_end(args);
        return;
    }
    b.used += std::size_t(n);
    if (b.used && b.data[b.used - 1] == '\n') {
        std::fwrite(b.data, 1, b.used, stderr);
        b.used = 0;
    }
}
inline std::string_view filters() {
    static const char* value = std::getenv("LEONIDA_COMPUTE_INPUTS");
    return value ? value : "";
}
inline bool enabled() { return !filters().empty(); }
inline bool matches(const char* name) {
    if (!name) return false;
    auto parts = filters();
    while (!parts.empty()) {
        const auto end = parts.find(',');
        const auto part = parts.substr(0, end);
        if (!part.empty() && std::string_view(name).find(part) != std::string_view::npos) return true;
        if (end == parts.npos) break;
        parts.remove_prefix(end + 1);
    }
    return false;
}

// LOCAL DIAGNOSTIC: set by the device once Resource is known (probe_texture in d3d12_vulkan_device.cpp): what the
// texture a T# names is and where its memory is. Null: texture lines carry the registry key only.
inline std::string (*describe_texture)(void* state, const std::array<std::uint32_t, 8>& words) = nullptr;

inline const std::vector<Slot>& slots() {
    static const auto list = parse_slots(std::getenv("LEONIDA_COMPUTE_INPUT_SLOTS"));
    return list;
}

inline constexpr const char* writers[] = {"unobserved", "CreateConstantBufferView", "CreateShaderResourceView",
    "CreateUnorderedAccessView", "CopyDescriptors", "slot70", "slot71"};
inline std::uint8_t writer_code(std::string_view name) {
    for (std::uint8_t i = 1; i < std::size(writers); ++i)
        if (name == writers[i]) return i;
    return 0;
}

inline bool read_cpu(std::uint64_t address, void* out, std::size_t size) {
    SIZE_T read{};
    return address && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address),
                                        out, size, &read) && read == size;
}

struct Backing {
    const char* kind;
    std::uint64_t title{}, host{}, available{};
    // Geometry: how far the GPU's view runs from here (a paged view's window may hold more pages than `available`, the
    // host bytes left in this one 64 KiB slot). 0: not known, as `available`.
    std::uint64_t gpu{};
};

// Seconds since the probe's first line, to pair its samples with the GPU profile's 10 s blocks.
inline double probe_seconds() {
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

inline bool read_backing(Backing b, std::uint64_t offset, void* out, std::size_t size) {
    if (!b.host || offset > b.available || size > b.available - offset) return false;
    // The device owns the arena mapping for its lifetime. Linux cross-process reads can reject a
    // device mapping even though the current process can read it directly.
    if (std::string_view(b.kind) == "arena" || std::string_view(b.kind) == "arena-shadow" ||
        std::string_view(b.kind) == "window-shadow") {
        std::memcpy(out, reinterpret_cast<const void*>(b.host + offset), size);
        return true;
    }
    return read_cpu(b.host + offset, out, size);
}

template<class State>
Backing backing(State& state, std::uint64_t base) {
    auto& aliases = leonida::title_va_aliases();
    std::uint64_t source{}, room{};
    const bool alias = aliases.source_of_vsharp(base, source, room);
    if (base < state.arena.size) {
        std::lock_guard lock(state.arena.mutex);
        // The block map's own reader (src/arena_blocks.h): whether base is inside a free block, and where the next
        // block after it starts, without holding an iterator the block map could cut.
        std::uint64_t block_offset = 0, block_size = 0, next = state.arena.size;
        if (state.arena.blocks.free_at(base, block_offset, block_size, next)) return {"arena-free"};
        return {alias ? "arena-shadow" : "arena", source, reinterpret_cast<std::uint64_t>(state.arena.mapped) + base,
                alias ? std::min<std::uint64_t>(room, next - base) : next - base};
    }
    if (alias) {
        std::uint64_t host{}, bytes{};
        {
            std::lock_guard lock(state.title_window_mutex);
            if (state.external_windows.lookup(state.arena.address + base, host, bytes))
                return {"window-shadow", source, host, std::min(room, bytes)};
        }
        if (!state.context->diagnostic_buffer(source, host, bytes)) return {"alias-only", source};
        return {host == source ? "import" : host ? "external-shadow" : "external-buffer", source, host,
                std::min(room, bytes)};
    }
    std::uint64_t lo{}, hi{};
    if (state.geometry.cap()) {
        std::uint64_t mapped{}, size{}, source{}, readable{};
        bool populated{};
        if (state.geometry.lookup(state.arena.address + base, mapped, size, &source, &populated, &readable))
            return {populated ? "geometry" : "geometry-pending", source, mapped, readable, size};
    }
    if (aliases.title_memory(base, lo, hi)) return {"untranslated-title", base, 0, hi - base};
    const auto normalized = (base ^ (1ull << 47)) - (1ull << 47);
    std::uint64_t host{}, bytes{};
    if (state.context->diagnostic_buffer(normalized, host, bytes)) return {"registered-buffer", 0, host, bytes};
    return {"unknown"};
}

inline const std::vector<HeapRecordSpec>& heap_record_specs() {
    static const auto specs = parse_heap_records(std::getenv("LEONIDA_COMPUTE_HEAP_RECORDS"));
    return specs;
}

// Every descriptor the probe read, by shader address, with the GPU-visible words it saw at submission. After a device
// loss they are read again: a slot rewritten while a dispatch that names it was still queued shows up there.
struct Seen {
    std::uint64_t seq{};
    std::size_t cmd{};
    unsigned reg{}, slot{};
    std::array<std::uint32_t, 8> words{};
};
inline std::mutex& seen_mutex() { static std::mutex m; return m; }
inline std::map<std::uint64_t, Seen>& seen() { static std::map<std::uint64_t, Seen> m; return m; }
inline void remember(std::uint64_t at, std::uint64_t seq, std::size_t cmd, unsigned reg, unsigned slot,
                     const std::array<std::uint32_t, 8>& words) {
    std::lock_guard lock(seen_mutex());
    auto& m = seen();
    if (m.size() >= 65536 && !m.count(at)) return;
    m[at] = {seq, cmd, reg, slot, words};
}

template<class State>
bool gpu_words_now(State& state, std::uint64_t at, std::array<std::uint32_t, 8>& out) {
    if (at >= state.arena.size) {
        std::unique_lock lock(state.console_heap_mutex, std::try_to_lock);  // a lost device may hold it
        if (lock.owns_lock())
            for (const auto& heap : state.console_heaps) {
                const auto delta = at - heap->shader_va;
                if (heap->copy && delta <= heap->bytes && sizeof(out) <= heap->bytes - delta) {
                    std::memcpy(out.data(), heap->copy + delta, sizeof(out));
                    return true;
                }
            }
    }
    return leonida::fsdraw::arena_words(at, out.data(), out.size());
}

template<class State>
void recheck(State& state) {
    std::lock_guard lock(seen_mutex());
    std::size_t same = 0, changed = 0, unreadable = 0;
    for (const auto& [at, s] : seen()) {
        std::array<std::uint32_t, 8> now{};
        if (!gpu_words_now(state, at, now)) { ++unreadable; continue; }
        if (std::equal(now.begin(), now.begin() + 4, s.words.begin())) { ++same; continue; }
        ++changed;
        // No backing lookup here: the thread that saw the loss may hold the arena or window locks.
        out("[rt] compute-input: after loss, s%u/%u (last seen execute=%llu cmd=%zu) changed: "
                     "was [%s] now [%s]\n", s.reg, s.slot, (unsigned long long)s.seq, s.cmd,
                     leonida::fsdraw::hex_words(s.words.data(), 4).c_str(),
                     leonida::fsdraw::hex_words(now.data(), 4).c_str());
    }
    out("[rt] compute-input: after loss, %zu probed descriptor(s) unchanged, %zu changed, "
                 "%zu unreadable\n", same, changed, unreadable);
    // Every GPU-visible descriptor heap, for buffer V#s whose base is still the title's own memory: heap_base + that
    // address is no allocation, so a shader that writes through one loses the device.
    auto& aliases = leonida::title_va_aliases();
    auto scan = [&](const char* what, std::uint64_t shader_va, const std::uint8_t* words, std::uint64_t bytes) {
        std::size_t raw = 0;
        for (std::uint64_t at = 0; at + 32 <= bytes; at += 32) {
            std::uint32_t w[4];
            std::memcpy(w, words + at, sizeof(w));
            if (!w[2] || (w[3] >> 30)) continue;  // no records: every access is out of bounds
            const auto base = std::uint64_t(w[0]) | (std::uint64_t(w[1] & 0xffff) << 32);
            std::uint64_t lo{}, hi{}, title{}, room{};
            if (base < state.arena.size || !aliases.title_memory(base, lo, hi) ||
                aliases.source_of_vsharp(base, title, room))
                continue;
            const auto stride = (w[1] >> 16) & 0x3fffu;
            if (++raw <= 2048)
                out("[rt] compute-input: after loss, raw title V# in %s heap 0x%llx slot %llu: "
                             "[%08x %08x %08x %08x] base=0x%llx end=0x%llx\n", what, (unsigned long long)shader_va,
                             (unsigned long long)(at / 32), w[0], w[1], w[2], w[3], (unsigned long long)base,
                             (unsigned long long)(base + std::uint64_t(w[2]) * (stride ? stride : 1)));
        }
        out("[rt] compute-input: after loss, %s heap 0x%llx (%llu KiB): %zu raw title V#s\n", what,
                     (unsigned long long)shader_va, (unsigned long long)(bytes >> 10), raw);
    };
    {
        std::unique_lock lock(state.console_heap_mutex, std::try_to_lock);
        if (!lock.owns_lock()) out("%s", "[rt] compute-input: after loss, console heaps locked\n");
        else
            for (const auto& heap : state.console_heaps)
                if (heap->copy) scan("console", heap->shader_va, heap->copy, heap->bytes);
    }
    {
        std::unique_lock lock(state.visible_heap_mutex, std::try_to_lock);
        if (!lock.owns_lock()) out("%s", "[rt] compute-input: after loss, arena heaps locked\n");
        else
            for (const auto& [offset, heap] : state.visible_heaps)
                if (heap.type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && heap.end <= state.arena.size)
                    scan("arena", offset, state.arena.mapped + offset, heap.end - offset);
    }
}

template<class State>
Backing classify(State& state, const std::array<std::uint32_t, 8>& gpu, std::uint64_t sample_at);

// The descriptor `bytes` into root `reg`'s table (slot * 32 for a heap slot), printed as one line.
template<class State>
Backing descriptor_at(State& state, std::uint64_t seq, std::size_t list, std::size_t cmd,
                      const std::array<std::uint32_t, 32>& roots, unsigned reg, std::uint32_t bytes,
                      std::array<std::uint32_t, 8>* words = nullptr, std::uint64_t sample_at = 0) {
    const unsigned slot = bytes / 32;
    const auto at = std::uint64_t(roots[reg]) + bytes;
    std::array<std::uint32_t, 8> raw{}, gpu{};
    const char* origin = "no-heap";
    std::uint64_t index = 0, title_at = 0;
    bool table = false, have_gpu = false;
    {
        std::lock_guard lock(state.probe_mutex);
        for (const auto& heap : state.probes) {
            const auto delta = at - heap->shader_va;
            if (delta / 32 >= heap->slots || delta % 32) continue;
            index = delta / 32;
            title_at = heap->console_va + delta;
            table = read_cpu(title_at, raw.data(), sizeof(raw));
            if (!table) break;
            const auto h = State::probe_hash(reinterpret_cast<const std::uint8_t*>(raw.data()));
            origin = heap->api[index] == h && !heap->writer.empty() ? writers[heap->writer[index]] :
                     heap->api[index] ? "changed-since-API" : "no-API-write-recorded";
            if (heap->shadowed && at >= state.arena.size) {
                gpu = raw;
                have_gpu = true;
            }
            break;
        }
    }
    if (state.geometry.cap() && table && at >= state.arena.size) {
        std::lock_guard lock(state.console_heap_mutex);
        for (const auto& heap : state.console_heaps) {
            const auto delta = at - heap->shader_va;
            if (heap->copy && delta <= heap->bytes && sizeof(gpu) <= heap->bytes - delta) {
                std::memcpy(gpu.data(), heap->copy + delta, sizeof(gpu));
                have_gpu = true;
                break;
            }
        }
    }
    if (!have_gpu) have_gpu = leonida::fsdraw::arena_words(at, gpu.data(), gpu.size());
    if (have_gpu) remember(at, seq, cmd, reg, slot, gpu);
    if (bytes % 32)
        out("[rt] compute-input: execute=%llu list=%zu cmd=%zu s%u/0x%x ", (unsigned long long)seq,
                     list, cmd, reg, bytes);
    else
        out("[rt] compute-input: execute=%llu list=%zu cmd=%zu s%u/%u ", (unsigned long long)seq,
                     list, cmd, reg, slot);
    if (!have_gpu) {
        out("table=0x%llx no GPU-visible bytes\n", (unsigned long long)at);
        return {"missing-table"};
    }
    if (words) *words = gpu;
    out("heap-slot=%llu table-title=0x%llx writer=%s words=[%s] ",
        (unsigned long long)index, (unsigned long long)title_at, origin,
        leonida::fsdraw::hex_words(gpu.data(), gpu.size()).c_str());
    if (table && raw != gpu)
        out("title-words=[%s] ", leonida::fsdraw::hex_words(raw.data(), raw.size()).c_str());
    return classify(state, gpu, sample_at);
}

template<class State>
Backing descriptor(State& state, std::uint64_t seq, std::size_t list, std::size_t cmd,
                   const std::array<std::uint32_t, 32>& roots, unsigned reg, unsigned slot,
                   std::array<std::uint32_t, 8>* words = nullptr, std::uint64_t sample_at = 0) {
    return descriptor_at(state, seq, list, cmd, roots, reg, std::uint32_t(slot * 32u), words, sample_at);
}

// The rest of a descriptor line: a T# (with what describe_texture says of it), null, or a V# and its backing.
template<class State>
Backing classify(State& state, const std::array<std::uint32_t, 8>& gpu, std::uint64_t sample_at) {
    if (gpu[3] >> 30) {
        out("texture key=%s", leonida::fsdraw::has_tsharp(gpu.data()) ? "registered" : "absent");
        if (describe_texture) out(" %s", describe_texture(&state, gpu).c_str());
        out("\n");
        return {"texture"};
    }
    if (!(gpu[0] | gpu[1] | gpu[2] | gpu[3])) { out("%s", "null\n"); return {"null"}; }
    const auto base = std::uint64_t(gpu[0]) | (std::uint64_t(gpu[1] & 0xffff) << 32);
    const auto stride = (gpu[1] >> 16) & 0x3fffu;
    const auto span = std::uint64_t(gpu[2]) * (stride ? stride : 1);
    auto b = backing(state, base);
    const auto signed_base = (base ^ (1ull << 47)) - (1ull << 47);
    out("V#=0x%llx bda=0x%llx stride=%u records=%u storage=%s title=0x%llx",
        (unsigned long long)base, (unsigned long long)(state.arena.address + signed_base), stride, gpu[2],
        b.kind, (unsigned long long)b.title);
    std::array<std::uint32_t, 16> data{};
    const auto room = std::min<std::uint64_t>(span, b.available);
    const auto n = room > sample_at ? std::min<std::uint64_t>(room - sample_at, sizeof(data)) / 4 : 0;
    if (n && read_backing(b, sample_at, data.data(), 4 * n))
        out(" cpu-sample@0x%llx=[%s]", (unsigned long long)sample_at,
                     leonida::fsdraw::hex_words(data.data(), n).c_str());
    if (std::string_view(b.kind) == "untranslated-title") {
        std::uint64_t created_at{};
        const bool from_cbv = leonida::fsdraw::cbv_origin(base, created_at);
        const auto source = leonida::title_gpu_views::to_cpu(base);
        const auto aliased = leonida::title_va_aliases().shader_va(source);
        MEMORY_BASIC_INFORMATION region{};
        VirtualQuery(reinterpret_cast<const void*>(source), &region, sizeof(region));
        out(" source=0x%llx source-alias=0x%llx state=0x%lx protect=0x%lx",
                     (unsigned long long)source, (unsigned long long)aliased, region.State, region.Protect);
        if (from_cbv) out(" recorded-CBV-location=0x%llx", (unsigned long long)created_at);
        const auto size = span > sample_at ? std::min<std::uint64_t>(span - sample_at, sizeof(data)) / 4 : 0;
        if (size && region.State == MEM_COMMIT && !(region.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
            read_cpu(source + sample_at, data.data(), size * 4))
            out(" source-only=[%s]", leonida::fsdraw::hex_words(data.data(), size).c_str());
    }
    out("\n");
    b.available = std::min(b.available, span);
    return b;
}

// What a heap V# whose base no backing claimed points at: the title range that holds it, how its pages are mapped
// (MEM_MAPPED: xmem physical pages, the pool CopyPageMappingsBatchX remaps; MEM_PRIVATE: plain title memory), how
// many other addresses share its first page, and whether the layer knows a buffer or a GPU copy there.
template<class State>
void heap_target(State& state, std::uint64_t base, std::uint64_t span) {
    const auto cpu = leonida::title_gpu_views::to_cpu(base, span);
    std::uint64_t lo{}, hi{};
    const bool title = leonida::title_va_aliases().title_memory(cpu, lo, hi);
    MEMORY_BASIC_INFORMATION region{};
    const bool queried = VirtualQuery(reinterpret_cast<const void*>(cpu), &region, sizeof(region)) != 0;
    std::vector<std::uintptr_t> peers;
    rt::xmem::geometry_aliases(cpu & ~std::uint64_t(0xffff), peers);
    std::uint64_t host{}, room{};
    const bool buffer = state.context->diagnostic_buffer(cpu, host, room);
    const auto copy = state.geometry.cap() ? state.geometry.find(cpu, span) : 0;
    out(" target: cpu=0x%llx other-view=0x%llx title-range=%s", (unsigned long long)cpu,
                 (unsigned long long)leonida::title_gpu_views::other_view(cpu), title ? "yes" : "no");
    if (title)
        out(" range=[0x%llx,+0x%llx) offset=0x%llx", (unsigned long long)lo,
                     (unsigned long long)(hi - lo), (unsigned long long)(cpu - lo));
    if (queried)
        out(" state=0x%lx type=%s protect=0x%lx alloc-base=0x%llx region=0x%llx", region.State,
                     region.Type == MEM_MAPPED ? "mapped" : region.Type == MEM_PRIVATE ? "private" :
                     region.Type == MEM_IMAGE ? "image" : "none", region.Protect,
                     (unsigned long long)reinterpret_cast<std::uintptr_t>(region.AllocationBase),
                     (unsigned long long)region.RegionSize);
    out(" page-peers=%zu layer-buffer=%s known-va=%s geometry-copy=0x%llx span-fits-range=%s",
                 peers.size(), buffer ? "yes" : "no", state.context->knows_buffer_va(base) ? "yes" : "no",
                 (unsigned long long)copy, title && span <= hi - cpu ? "yes" : "no");
}

// The heap slots a table of records selects for one dispatch (LEONIDA_COMPUTE_HEAP_RECORDS). Records are read on
// the CPU from the title's copy when the table has one (the GPU copy can lag it by a submission), at most 128 distinct
// heap indices per dispatch.
template<class State>
void heap_records(State& state, std::uint64_t seq, std::size_t list, std::size_t cmd,
                  const std::array<std::uint32_t, 32>& roots, const HeapRecordSpec& spec) {
    constexpr std::size_t kMaxIndices = 128, kMaxRecordLines = 16, kMaxRecords = 4096;
    out("[rt] compute-heap-record: execute=%llu cmd=%zu spec=s%u/%u stride=%u dword=%u heap=s%u "
                 "table follows\n", (unsigned long long)seq, cmd, spec.table, spec.slot, spec.stride, spec.dword,
                 spec.heap);
    std::array<std::uint32_t, 8> v{};
    const Backing table = descriptor(state, seq, list, cmd, roots, spec.table, spec.slot, &v);
    if (!table.host && !table.title) return;
    // Every record the V# names (bis84 read only those in the first 64 KiB slot of a paged view): each read from title
    // memory and, apart, through what the GPU reads at its address (a lookup per record, so page by page).
    const auto v_base = std::uint64_t(v[0]) | (std::uint64_t(v[1] & 0xffff) << 32);
    const auto v_stride = (v[1] >> 16) & 0x3fffu;
    const std::uint64_t v_span = std::uint64_t(v[2]) * (v_stride ? v_stride : 1);
    const std::uint64_t records = (table.title ? v_span : std::min(v_span, table.available)) / spec.stride;
    std::uint64_t first = 0, count = std::min<std::uint64_t>(records, kMaxRecords);
    if (spec.first < 32 && spec.count < 32) {
        first = roots[spec.first];
        count = std::min<std::uint64_t>(roots[spec.count], kMaxRecords);
    }
    if (first >= records) count = 0;
    else count = std::min(count, records - first);
    struct Use { std::uint64_t first_record = 0, records = 0; std::set<unsigned> high; };
    std::map<unsigned, Use> uses;
    std::uint64_t read = 0, unreadable = 0, differs = 0, skipped = 0;
    std::uint64_t gpu_read = 0, gpu_unmapped = 0, title_nonzero = 0, gpu_nonzero = 0, title_indexed = 0,
                  gpu_indexed = 0, last_title_nonzero = 0, last_gpu_nonzero = 0;
    const char* unmapped_kind = nullptr;
    const auto nonzero = [](const std::vector<std::uint32_t>& w) {
        return std::any_of(w.begin(), w.end(), [](std::uint32_t x) { return x != 0; });
    };
    std::vector<std::uint32_t> words(spec.stride / 4), gpu(spec.stride / 4);
    for (std::uint64_t r = first; r < first + count; ++r) {
        const auto at = r * spec.stride;
        const bool from_title = table.title && read_cpu(table.title + at, words.data(), spec.stride);
        const Backing here = at < table.available ? table : backing(state, v_base + at);
        const bool from_gpu = read_backing(here, at < table.available ? at : 0, gpu.data(), spec.stride);
        if (from_gpu) {
            ++gpu_read;
            if (nonzero(gpu)) ++gpu_nonzero, last_gpu_nonzero = r + 1;
            gpu_indexed += (gpu[spec.dword] & 0xffffffu) != 0;
        } else {
            ++gpu_unmapped;
            if (!unmapped_kind) unmapped_kind = here.kind;
        }
        if (from_title) {
            if (nonzero(words)) ++title_nonzero, last_title_nonzero = r + 1;
            title_indexed += (words[spec.dword] & 0xffffffu) != 0;
        }
        if (!from_title && !from_gpu) { ++unreadable; continue; }
        if (!from_title) words = gpu;
        else differs += from_gpu && words != gpu;
        ++read;
        const auto value = words[spec.dword];
        const unsigned index = value & 0xffffffu;
        if (read <= kMaxRecordLines && spec.first < 32)
            out("[rt] compute-heap-record: execute=%llu cmd=%zu record=%llu from=%s value=0x%08x "
                         "index=%u high=%u words=[%s]\n", (unsigned long long)seq, cmd, (unsigned long long)r,
                         from_title ? "title" : "gpu-copy", value, index, value >> 24,
                         leonida::fsdraw::hex_words(words.data(), words.size()).c_str());
        auto it = uses.find(index);
        if (it == uses.end()) {
            if (uses.size() >= kMaxIndices) { ++skipped; continue; }
            it = uses.emplace(index, Use{r}).first;
        }
        ++it->second.records;
        it->second.high.insert(value >> 24);
    }
    std::map<std::string, unsigned> classes;
    for (const auto& [index, use] : uses) {
        out("[rt] compute-heap-record: execute=%llu cmd=%zu heap-index=%u records=%llu "
                     "first-record=%llu high=", (unsigned long long)seq, cmd, index,
                     (unsigned long long)use.records, (unsigned long long)use.first_record);
        for (unsigned h : use.high) out("%u;", h);
        out("\n");
        std::array<std::uint32_t, 8> v{};
        const Backing b = descriptor(state, seq, list, cmd, roots, spec.heap, index, &v);
        std::string kind = b.kind;
        const auto base = std::uint64_t(v[0]) | (std::uint64_t(v[1] & 0xffff) << 32);
        const auto stride = (v[1] >> 16) & 0x3fffu;
        const bool buffer = (v[0] | v[1] | v[2] | v[3]) && !(v[3] >> 30);
        if (buffer && kind != "arena" && kind != "arena-shadow" && kind != "import" && kind != "geometry" &&
            kind != "window-shadow") {
            out("[rt] compute-heap-record: execute=%llu cmd=%zu heap-index=%u base=0x%llx",
                         (unsigned long long)seq, cmd, index, (unsigned long long)base);
            heap_target(state, base, std::uint64_t(v[2]) * (stride ? stride : 1));
            out("\n");
        }
        ++classes[kind];
    }
    out("[rt] compute-heap-summary: execute=%llu cmd=%zu spec=s%u/%u:%u:%u:s%u records=%llu+%llu "
                 "read=%llu unreadable=%llu title-differs-from-copy=%llu distinct=%zu over-cap=%llu classes:",
                 (unsigned long long)seq, cmd, spec.table, spec.slot, spec.stride, spec.dword, spec.heap,
                 (unsigned long long)first, (unsigned long long)count, (unsigned long long)read,
                 (unsigned long long)unreadable, (unsigned long long)differs, uses.size(),
                 (unsigned long long)skipped);
    for (const auto& [kind, n] : classes) out(" %s=%u", kind.c_str(), n);
    out("\n");
    // Lights a dispatch can see: records with any word set and records with a texture index, as the title holds them
    // and as the GPU's view of the table holds them, and the end of the last set record of each.
    out("[rt] compute-heap-lights: execute=%llu cmd=%zu t=%.1f spec=s%u/%u:%u:%u v#-records=%llu read=%llu "
        "title-set=%llu title-indexed=%llu title-last=%llu gpu-read=%llu gpu-unmapped=%llu%s%s gpu-set=%llu "
        "gpu-indexed=%llu gpu-last=%llu differ=%llu\n", (unsigned long long)seq, cmd, probe_seconds(), spec.table,
        spec.slot, spec.stride, spec.dword, (unsigned long long)(v_span / spec.stride), (unsigned long long)read,
        (unsigned long long)title_nonzero, (unsigned long long)title_indexed, (unsigned long long)last_title_nonzero,
        (unsigned long long)gpu_read, (unsigned long long)gpu_unmapped, unmapped_kind ? " first-unmapped-as=" : "",
        unmapped_kind ? unmapped_kind : "", (unsigned long long)gpu_nonzero, (unsigned long long)gpu_indexed,
        (unsigned long long)last_gpu_nonzero, (unsigned long long)differs);
}

// The two measured culling kernels share this record format. Read a bounded CPU snapshot
// of the actual int offsets for each dispatched group. A prior GPU writer can still be in flight.
template<class State>
void culling_records(State& state, std::uint64_t seq, std::size_t list, std::size_t cmd,
                     const std::array<std::uint32_t, 32>& roots, unsigned groups, Backing indices, Backing records) {
    auto word = [](Backing b, std::uint64_t off, unsigned& out) {
        return read_backing(b, off, &out, sizeof(out));
    };
    std::set<unsigned> indices_seen;
    for (unsigned group = 0; group < std::min(groups, 256u); ++group) {
        unsigned record{};
        if (!word(indices, 4ull * group, record)) break;
        record &= ~3u;
        unsigned branches[2]{}, vb{}, count{};
        const bool valid = word(records, record, branches[0]) && word(records, record + 4ull, branches[1]) &&
                           word(records, record + 0x28ull, vb);
        out("[rt] compute-record: execute=%llu cmd=%zu group=%u offset=0x%x accessible=%u",
                     (unsigned long long)seq, cmd, group, record, valid);
        if (valid) {
            out(" vertex-slot=%u", vb);
            unsigned byte_offset{}, first{}, count_instances{};
            if (word(records, record + 0x2cull, byte_offset) && word(records, record + 0x3cull, first) &&
                word(records, record + 0x40ull, count_instances))
                out(" byte-offset=%u first=%u instances=%u", byte_offset, first, count_instances);
            indices_seen.insert(vb);
            for (unsigned branch : branches) {
                std::uint64_t node = branch & ~3u;
                unsigned indices_pair[2]{};
                if (word(records, node + 4, count)) out(" node=0x%llx count4=%u", (unsigned long long)node, count);
                if (word(records, node + 0x374, count)) out(" count374=%u", count);
                if (word(records, node + 0x39c, indices_pair[0]) && word(records, node + 0x3a0, indices_pair[1])) {
                    indices_seen.insert(indices_pair[0]);
                    indices_seen.insert(indices_pair[1]);
                }
            }
        }
        out("\n");
    }
    std::vector<std::uint32_t> alternatives;
    {
        std::lock_guard lock(state.probe_mutex);
        for (const auto& heap : state.probes)
            if (heap->shadowed && heap->shader_va <= UINT32_MAX && roots[7] != heap->shader_va)
                alternatives.push_back(static_cast<std::uint32_t>(heap->shader_va));
    }
    for (unsigned index : indices_seen) {
        descriptor(state, seq, list, cmd, roots, 7, index);
        for (auto heap : alternatives) {
            out("[rt] compute-record: comparison only, heap=0x%x index=%u\n", heap, index);
            auto expected = roots;
            expected[7] = heap;
            descriptor(state, seq, list, cmd, expected, 7, index);
        }
    }
}

// The group counts an indirect dispatch's argument record holds as this submission is prepared. A GPU pass writes them,
// so what the CPU reads here is what an earlier submission last left: right for a workload that changes slowly.
template<class State>
void indirect_arguments(State& state, std::uint64_t seq, std::size_t list, std::size_t cmd,
                        const leonida::ExecuteIndirect& ind) {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize at = 0;
    std::uint64_t size = 0;
    const std::uint8_t* host = nullptr;
    out("[rt] compute-input: execute=%llu list=%zu cmd=%zu indirect-args max-records=%u ",
                 (unsigned long long)seq, list, cmd, ind.max_count);
    if (!state.context->diagnostic_binding(ind.argument_buffer, buffer, at, size, host)) {
        out("%s", "argument buffer unknown\n");
        return;
    }
    at += ind.argument_offset;
    std::uint32_t groups[3]{};
    const bool arena = buffer == state.arena.buffer && state.arena.mapped && at <= state.arena.size &&
                       sizeof(groups) <= state.arena.size - at;
    const bool mapped = host && ind.argument_offset <= size && sizeof(groups) <= size - ind.argument_offset;
    if (!arena && !mapped) {
        out("%s", "neither in the arena nor mapped: not readable here\n");
        return;
    }
    std::memcpy(groups, arena ? state.arena.mapped + at : host + ind.argument_offset, sizeof(groups));
    out("%s+0x%llx last-written=%u,%u,%u\n", arena ? "arena" : "mapped",
                 (unsigned long long)(arena ? at : ind.argument_offset), groups[0], groups[1], groups[2]);
}

// A slot's pointer hops (Slot::hops), from the words its table entry holds.
template<class State>
void follow_hops(State& state, std::uint64_t seq, std::size_t list, std::size_t cmd, const Slot& slot,
                 std::array<std::uint32_t, 8> words) {
    for (std::size_t h = 0; h < slot.hops.size(); ++h) {
        const auto address = std::uint64_t(words[0]) | (std::uint64_t(words[1] & 0xffff) << 32);
        const bool last = h + 1 == slot.hops.size();
        const Backing b = backing(state, address);
        out("[rt] compute-input: execute=%llu list=%zu cmd=%zu s%u/0x%x hop %zu: 0x%llx+0x%x storage=%s ",
                     (unsigned long long)seq, list, cmd, slot.reg, slot.bytes, h + 1, (unsigned long long)address,
                     slot.hops[h], b.kind);
        std::array<std::uint32_t, 8> next{};
        if (!read_backing(b, slot.hops[h], next.data(), last ? sizeof(next) : 8)) {
            out("%s", "not readable\n");
            return;
        }
        if (!last) {
            out("pointer=[%08x %08x]\n", next[0], next[1]);
            words = next;
            continue;
        }
        out("words=[%s] ", leonida::fsdraw::hex_words(next.data(), next.size()).c_str());
        classify(state, next, 0);
    }
}

// The slots that apply to a program (LEONIDA_COMPUTE_INPUT_SLOTS), each printed with its hops.
template<class State>
void run_slots(State& state, std::uint64_t seq, std::size_t list, std::size_t cmd, std::string_view name,
               const std::array<std::uint32_t, 32>& roots, Backing* indices = nullptr, Backing* records = nullptr) {
    for (const auto& slot : slots()) {
        if (!slot.only.empty() && name.find(slot.only) == std::string_view::npos) continue;
        std::array<std::uint32_t, 8> words{};
        const auto b = descriptor_at(state, seq, list, cmd, roots, slot.reg, slot.bytes, &words, slot.at);
        if (indices && !slot.byte_form && slot.reg == 5 && slot.slot == 0) *indices = b;
        if (records && !slot.byte_form && slot.reg == 4 && slot.slot == 86) *records = b;
        if (!slot.hops.empty()) follow_hops(state, seq, list, cmd, slot, words);
    }
}

// Which matching commands are probed (Limit, compute_probe_specs.h). Each compute program counts its own dispatches
// (LEONIDA_COMPUTE_INPUT_LIMIT), so one that runs once a frame keeps its rate beside one that runs many times; draws
// count together (LEONIDA_COMPUTE_INPUT_DRAW_LIMIT).
inline bool sampled_dispatch(const char* name) {
    static const Limit limit = parse_limit(std::getenv("LEONIDA_COMPUTE_INPUT_LIMIT"));
    static std::mutex mutex;
    static std::map<std::string, unsigned> counts;
    unsigned n;
    {
        std::lock_guard lock(mutex);
        n = ++counts[name];
    }
    return limit.take(n);
}
inline bool sampled_draw() {
    static const Limit limit = parse_limit(std::getenv("LEONIDA_COMPUTE_INPUT_DRAW_LIMIT"));
    static std::atomic<unsigned> count{0};
    return limit.take(++count);
}

template<class State>
void inspect(State& state, std::span<const leonida::CommandList* const> lists, std::uint64_t seq, const char* queue) {
    for (std::size_t l = 0; l < lists.size(); ++l) {
        const auto& cmds = lists[l]->commands();
        for (std::size_t i = 0; i < cmds.size(); ++i) {
            const auto* d = std::get_if<leonida::Dispatch>(&cmds[i]);
            const auto* ind = std::get_if<leonida::ExecuteIndirect>(&cmds[i]);
            // Draws, mesh draws run as compute among them, are matched by "vs+ps" or "ms+ps" (diagnostic_graphics_label).
            if (const auto draw = leonida::draw_command(cmds[i]); draw.state) {
                const auto label = state.context->diagnostic_graphics_label(draw.state->pipeline);
                if (label.empty() || !matches(label.c_str())) continue;
                if (!sampled_draw()) continue;
                const auto& g = *draw.state;
                out("[rt] compute-input: execute=%llu list=%zu cmd=%zu queue=%s draw=%s pso=%p %s "
                             "count=%u instances=%u heap-base=0x%llx roots=[%s]\n", (unsigned long long)seq, l, i,
                             queue, label.c_str(), reinterpret_cast<void*>(g.pipeline),
                             g.mesh ? "mesh" : draw.arguments ? "indirect" : g.indexed ? "indexed" : "direct", g.count,
                             g.instances, (unsigned long long)state.arena.address,
                             leonida::fsdraw::hex_words(g.user_data.data(), g.user_data.size()).c_str());
                run_slots(state, seq, l, i, label, g.user_data);
                continue;
            }
            if (!d && (!ind || ind->kind != leonida::IndirectKind::dispatch)) continue;
            const char* name = state.context->diagnostic_compute_name(d ? d->pipeline : ind->pipeline);
            if (!matches(name)) continue;
            if (!sampled_dispatch(name)) continue;
            const auto& roots = d ? d->user_data : ind->user_data;
            out("[rt] compute-input: execute=%llu list=%zu cmd=%zu t=%.1f queue=%s name=%s pso=%p %s groups=%u,%u,%u "
                         "heap-base=0x%llx roots=[%s]\n", (unsigned long long)seq, l, i, probe_seconds(), queue, name, reinterpret_cast<void*>(d ? d->pipeline : ind->pipeline),
                         d ? "direct" : "indirect", d ? d->x : 0, d ? d->y : 0, d ? d->z : 0,
                         (unsigned long long)state.arena.address, leonida::fsdraw::hex_words(roots.data(), roots.size()).c_str());
            if (ind) indirect_arguments(state, seq, l, i, *ind);
            Backing indices{}, records{};
            run_slots(state, seq, l, i, name, roots, &indices, &records);
            for (const auto& spec : heap_record_specs())
                if (spec.only.empty() || std::string_view(name).find(spec.only) != std::string_view::npos)
                    heap_records(state, seq, l, i, roots, spec);
            if (d && (std::string_view(name).ends_with("lib_cs_01405") || std::string_view(name).ends_with("lib_cs_01410")))
                culling_records(state, seq, l, i, roots, d->x, indices, records);
        }
    }
}
} // namespace rt::compute_probe
