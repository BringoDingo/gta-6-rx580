// rt::d3d12::GeometryViews (runtime/shims/d3d12_geometry_views.h): device-local copies of the title's geometry, kept
// up to date from 64 KiB tiles of the title's pages that are watched for writes. A fake Vulkan device gives the copies
// host memory. No game data, no GPU.
//   1. a new view is copied whole;
//   2. a write into one tile of a 1 MiB view (16 tiles) copies that tile's 64 KiB again, not the view;
//   3. a write into a tile two views share is read once and copied into both;
//   4. two written tiles of one view are two tile copies (LEONIDA_GEOMETRY_WHOLE_VIEWS=1, whole views, fails 2-4);
//   5. a small cap refuses past its budget without re-trying while nothing changed;
//   6. retiring a range defers freeing until its GPU ticket completes, then returns budget and lets refused ranges retry;
//   7. releasing every view in a sub-4 MiB block via geometry_writes::note_released destroys the block and frees its budget;
//   8. note_released ignores ranges outside the watched tile bounds and queues ranges inside them;
//   9. overflowing the release queue (65537 disjoint ranges) collapses to one covering range and retires covered views;
//  10. reaping the last view in a standard 4 MiB block keeps it as a spare and the next view reuses it;
//  11. under a cap, an unfitting 4 MiB spare is destroyed so a larger request can succeed (or fail if still over cap);
//  12. one note_released reaches every GeometryViews instance, and a destroyed instance unsubscribes cleanly;
//  13. a submission's sequence on an idle GPU (completed == submitted): a view retired by the drain in before_execute_
//      (kAfterExecutes) is freed only after every replay begun before the retirement recorded its submissions and those
//      completed (a ticket read in the drain reaps it at once); its answers made without an alias are invalidated
//      (forget_copy); its destroyed block leaves the lock-free block list and is reported to the device;
//  14. LEONIDA_GEOMETRY_HOST picks a system-memory type (write-back for 1, write-combined for 2), never the BAR;
//  15. a retired view is copied once more from its pages when they are readable, not when they are not;
//  16. a full release queue joins touching ranges before it collapses to one covering range;
//  17. a view larger than LEONIDA_GEOMETRY_VIEW_MB (256 MiB by default) gets no copy and takes no budget;
//  18. with sharing on (LEONIDA_GEOMETRY_SHARE=1), a request wholly inside a copy, at a 16-byte step from its start, is
//      answered inside it where the caller allows, takes no budget (even when it is full), sees the copy's refreshes,
//      and goes with the copy when that is retired, as do the aliases made through it. Duplication is counted either way;
//  19. with pages on (LEONIDA_GEOMETRY_PAGES=1), on a device that binds them: views the GPU reads share one slot per
//      64 KiB title page however they overlap, a written page is copied once, a fake GPU that sees only what was bound
//      reads the title's bytes at every view's address (across a 1 GiB window boundary too), and views the GPU writes,
//      unaligned ones, ones past the budget or without a window are told apart and copied as before;
//  20. the queue picked to bind them;
//  21. with LEONIDA_GEOMETRY_PAGES_SHIFT on, views 1 to 3 bytes past a multiple of 4 read the title's bytes through
//      shifted page stores at 4-byte aligned addresses, through writes, retirement and across page ends.
//  22. with LEONIDA_GEOMETRY_PAGES_CHECK on, a write into a shifted slot and title memory changed without the write
//      watch seeing it are counted, and told apart.
//  23. the stale check (LEONIDA_GEOMETRY_STALE_CHECK, set on one instance): nothing changed reports nothing; title
//      memory changed without the watch seeing it is reported stale while the copy keeps the old bytes, and caught up
//      once a seen write copies the tile again; a tile unreadable for a while that is readable again with other bytes
//      has its copy reported different, and one readable again unchanged does not.
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <map>
#include <memory>
#include <vector>

#include "../shims/d3d12_geometry_views.h"
#include "../src/queue_families.h"
#include "../src/title_va_alias.h"
#include "../src/title_texture_memory.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void check(bool condition, const char* what) {
    ++g_checks;
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", what);
    if (!condition) ++g_failures;
}

// The Vulkan calls TitleBufferWindows::allocate makes, over host memory.
int g_live_buffers = 0;
int g_gone_blocks = 0;  // FakeDevice::title_block_gone calls
int g_live_allocs = 0;
int g_total_allocs = 0;
struct FakeBuffer {
    VkDeviceSize size = 0;
    void* memory = nullptr;
    VkDeviceAddress sparse = 0;  // a sparse buffer's address: it has no memory of its own
};
std::uint64_t g_next_sparse = 1ull << 44;
bool g_refuse_sparse = false;
VKAPI_ATTR VkResult VKAPI_CALL create_buffer(VkDevice, const VkBufferCreateInfo* info, const VkAllocationCallbacks*,
                                             VkBuffer* out) {
    const bool sparse = (info->flags & VK_BUFFER_CREATE_SPARSE_BINDING_BIT) != 0;
    if (sparse && g_refuse_sparse) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    auto* b = new FakeBuffer{info->size};
    if (sparse) {
        b->sparse = g_next_sparse;
        g_next_sparse += 1ull << 32;
    }
    ++g_live_buffers;
    *out = reinterpret_cast<VkBuffer>(b);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL requirements(VkDevice, VkBuffer buffer, VkMemoryRequirements* out) {
    *out = {};
    out->size = reinterpret_cast<FakeBuffer*>(buffer)->size;
    out->alignment = 65536;
    out->memoryTypeBits = 0xf;  // the four types of test 14's device
}
VKAPI_ATTR VkResult VKAPI_CALL bind(VkDevice, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize) {
    reinterpret_cast<FakeBuffer*>(buffer)->memory = memory;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL map(VkDevice, VkDeviceMemory memory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags,
                                   void** out) {
    *out = memory;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL unmap(VkDevice, VkDeviceMemory) {}
VKAPI_ATTR VkDeviceAddress VKAPI_CALL address(VkDevice, const VkBufferDeviceAddressInfo* info) {
    const auto* b = reinterpret_cast<FakeBuffer*>(info->buffer);
    return b->sparse ? b->sparse : VkDeviceAddress(reinterpret_cast<std::uintptr_t>(b->memory));
}
VKAPI_ATTR void VKAPI_CALL destroy_buffer(VkDevice, VkBuffer buffer, const VkAllocationCallbacks*) {
    --g_live_buffers;
    delete reinterpret_cast<FakeBuffer*>(buffer);
}
VKAPI_ATTR void VKAPI_CALL free_memory(VkDevice, VkDeviceMemory memory, const VkAllocationCallbacks*) {
    --g_live_allocs;
    VirtualFree(memory, 0, MEM_RELEASE);
}

struct FakeDevice {
    struct {
        PFN_vkCreateBuffer vkCreateBuffer = create_buffer;
        PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements = requirements;
        PFN_vkBindBufferMemory vkBindBufferMemory = bind;
        PFN_vkMapMemory vkMapMemory = map;
        PFN_vkUnmapMemory vkUnmapMemory = unmap;
        PFN_vkGetBufferDeviceAddress vkGetBufferDeviceAddress = address;
        PFN_vkDestroyBuffer vkDestroyBuffer = destroy_buffer;
        PFN_vkFreeMemory vkFreeMemory = free_memory;
    } vk_;
    struct {
        decltype(vk_)& vk;
    } context_{vk_};
    decltype(context_)* context = &context_;
    struct {
        VkDevice device = VK_NULL_HANDLE;
    } info;
    struct {
        VkDeviceAddress address = 0;
    } arena;
    void share(VkBufferCreateInfo&) {}
    void title_block_gone(VkDeviceAddress, VkDeviceSize) { ++g_gone_blocks; }
    VkDeviceMemory allocate(const VkMemoryRequirements& r, VkMemoryPropertyFlags required,
                            VkMemoryPropertyFlags preferred, VkMemoryPropertyFlags* chosen, bool) {
        if (chosen) *chosen = required | preferred;
        void* mem = VirtualAlloc(nullptr, r.size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (mem) {
            ++g_live_allocs;
            ++g_total_allocs;
        }
        return reinterpret_cast<VkDeviceMemory>(mem);
    }
};

// A device that can bind geometry pages.
struct PageDevice : FakeDevice {
    bool geometry_pages_supported() const { return true; }
};

// What a GPU sees of the page windows: only the pages bound so far, as the runtime listed them; zero elsewhere.
struct PageGpu {
    static constexpr std::uint64_t kPage = 65536;
    std::map<std::uint64_t, const std::uint8_t*> table;  // by device address
    std::size_t runs = 0;
    bool well_formed = true;
    std::size_t take(rt::d3d12::GeometryViews& views) {
        std::vector<leonida::GeometryPageBind> binds;
        views.take_page_binds(binds);
        for (const auto& r : binds) {
            const auto* b = reinterpret_cast<const FakeBuffer*>(r.buffer);
            well_formed &= b->sparse && r.bytes && !(r.offset % kPage) && !(r.bytes % kPage) &&
                           !(r.memory_offset % kPage) && r.offset + r.bytes <= b->size;
            for (std::uint64_t at = 0; at < r.bytes; at += kPage) {
                const auto* memory = reinterpret_cast<const std::uint8_t*>(r.memory) + r.memory_offset + at;
                well_formed &= table.emplace(b->sparse + r.offset + at, memory).second;  // never bound twice
            }
        }
        runs += binds.size();
        return binds.size();
    }
    std::uint8_t read(std::uint64_t va) const {
        const auto it = table.find(va & ~(kPage - 1));
        return it == table.end() ? 0 : it->second[va % kPage];
    }
    bool equals(std::uint64_t va, const std::uint8_t* expect, std::size_t size) const {
        for (std::size_t i = 0; i < size; ++i)
            if (read(va + i) != expect[i]) return false;
        return true;
    }
};

// What the views copy, through the same readability check the device makes.
std::vector<std::size_t> g_copies;
rt::d3d12::GeometryCopy copy(std::uint8_t* to, const std::uint8_t* from, std::size_t size) {
    g_copies.push_back(size);
    std::memcpy(to, from, size);
    return rt::d3d12::GeometryCopy::copied;
}

// For the stale check: copies like copy() without counting, and reports [g_unreadable_from, g_unreadable_to) unreadable,
// as the device's copy does for title memory that is not committed.
std::uintptr_t g_unreadable_from = 0, g_unreadable_to = 0;
rt::d3d12::GeometryCopy copy_stale(std::uint8_t* to, const std::uint8_t* from, std::size_t size) {
    const auto a = reinterpret_cast<std::uintptr_t>(from);
    if (a < g_unreadable_to && a + size > g_unreadable_from) return rt::d3d12::GeometryCopy::unreadable;
    std::memcpy(to, from, size);
    return rt::d3d12::GeometryCopy::copied;
}

// The title changes a byte the watch is not told about (its page is opened and closed again around the write).
void unseen_write(std::uint8_t* at, std::uint8_t value) {
    DWORD old = 0, ignored = 0;
    VirtualProtect(at, 1, PAGE_READWRITE, &old);
    *at = value;
    VirtualProtect(at, 1, old, &ignored);
}

// The title writes into a watched tile: reopened (as the write-fault handler does), then written.
void title_write(std::uintptr_t at, std::uint8_t value) {
    namespace watch = leonida::geometry_writes;
    watch::notify(at, at + 1, watch::Event::fault);
    *reinterpret_cast<std::uint8_t*>(at) = value;
}

}  // namespace

int main() {
    _putenv_s("LEONIDA_GEOMETRY_MB", "64");
    _putenv_s("LEONIDA_GEOMETRY_SHARE", "");  // off but where test 18 turns it on
    _putenv_s("LEONIDA_GEOMETRY_PAGES", "");  // off but where test 19 turns it on
    _putenv_s("LEONIDA_GEOMETRY_PAGES_SHIFT", "");  // off but where test 21 turns it on
    constexpr std::size_t kTile = 65536, kView = 16 * kTile;
    auto* title = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 2 * kView, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!title) return 1;
    for (std::size_t i = 0; i < 2 * kView; ++i) title[i] = std::uint8_t(i * 7);
    const auto base = reinterpret_cast<std::uintptr_t>(title);

    FakeDevice device;
    const auto views_owner = std::make_unique<rt::d3d12::GeometryViews>();
    auto& views = *views_owner;
    g_copies.clear();
    const std::uint64_t va = views.resolve(device, base, kView, copy);
    check(va != 0 && g_copies.size() == 1 && g_copies[0] == kView, "a new 1 MiB view is copied whole");
    std::uint64_t host = 0, bytes = 0;
    bool populated = false;
    check(views.lookup(device.arena.address + va, host, bytes, nullptr, &populated) && populated && bytes == kView,
          "the copy is found by its device address");
    auto* copy_bytes = reinterpret_cast<std::uint8_t*>(host);
    check(!std::memcmp(copy_bytes, title, kView), "the copy holds the title's bytes");

    // 2. One write in tile 5.
    g_copies.clear();
    views.refresh(copy);
    check(g_copies.empty(), "a refresh with nothing written copies nothing");
    title_write(base + 5 * kTile + 123, 0xab);
    views.refresh(copy);
    check(g_copies.size() == 1 && g_copies[0] == kTile, "one write copies its 64 KiB tile again, not the 1 MiB view");
    check(copy_bytes[5 * kTile + 123] == 0xab && !std::memcmp(copy_bytes, title, kView),
          "the copy has the new byte and the rest unchanged");

    // 3. A second view over tiles 8..23 shares tiles 8..15 with the first: a write in tile 10 reaches both.
    const std::uint64_t va2 = views.resolve(device, base + 8 * kTile, kView, copy);
    check(va2 != 0, "a second view over half of the first one's tiles");
    std::uint64_t host2 = 0;
    views.lookup(device.arena.address + va2, host2, bytes);
    g_copies.clear();
    title_write(base + 10 * kTile + 9, 0xcd);
    views.refresh(copy);
    check(g_copies.size() == 1 && g_copies[0] == kTile,
          "a write in a shared tile reads that tile from the title's pages once for both views");
    check(copy_bytes[10 * kTile + 9] == 0xcd && reinterpret_cast<std::uint8_t*>(host2)[2 * kTile + 9] == 0xcd,
          "both copies see it");

    // 4. Writes in two tiles of one view: two tile copies.
    g_copies.clear();
    title_write(base + 1 * kTile, 1);
    title_write(base + 3 * kTile + kTile - 1, 2);
    views.refresh(copy);
    check(g_copies.size() == 2 && g_copies[0] == kTile && g_copies[1] == kTile, "two written tiles, two tile copies");
    check(!std::memcmp(copy_bytes, title, kView), "the copy matches the title's pages");

    // 4b. A view that spans a pinned tile (a file read in flight into it) is left alone while the pin lasts, and a write
    // into another of its tiles in the meantime is not lost: the copy gets it once the pin ends.
    title_write(base + 0 * kTile + 77, 0x5e);
    const std::uint64_t pin = leonida::kernel_writes::hold(title + 1 * kTile, kTile);
    // The kernel's write into the pinned tile (it opened the page, the tile's version moved): it cannot be guarded again.
    leonida::geometry_writes::notify(base + 1 * kTile, base + 1 * kTile + 1, leonida::geometry_writes::Event::write);
    views.refresh(copy);
    leonida::kernel_writes::release(pin);
    for (int i = 0; i < 4; ++i) views.refresh(copy);
    check(copy_bytes[77] == 0x5e && !std::memcmp(copy_bytes, title, kView),
          "a write beside a pinned tile reaches the copy after the pin ends");

    views.release(device);
    VirtualFree(title, 0, MEM_RELEASE);

    // 5-7. Small cap (2 MiB): fill, cap refusal (cached while nothing freed), deferred retirement for in-flight GPU
    // work, retry after reap, and full block reclamation via geometry_writes::note_released.
    auto* small_title =
        static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 3 * kView, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!small_title) return 1;
    for (std::size_t i = 0; i < 3 * kView; ++i) small_title[i] = std::uint8_t((i * 13) ^ 0x5a);
    const auto sbase = reinterpret_cast<std::uintptr_t>(small_title);
    const auto range_a = sbase;
    const auto range_b = sbase + kView;
    const auto range_c = sbase + 2 * kView;

    const auto capped_owner = std::make_unique<rt::d3d12::GeometryViews>(2 * kView);

    auto& capped = *capped_owner;
    const std::uint64_t va_a = capped.resolve(device, range_a, kView, copy);
    const std::uint64_t va_b = capped.resolve(device, range_b, kView, copy);
    check(va_a != 0 && va_b != 0 && capped.bytes() == 2 * kView && capped.reserved() == 2 * kView &&
              capped.live_views() == 2,
          "small cap fills to its 2 MiB budget");

    // 5. Third 1 MiB view is refused; a repeat resolve without freeing short-circuits without re-counting a refusal.
    const std::uint64_t va_c1 = capped.resolve(device, range_c, kView, copy);
    check(va_c1 == 0 && capped.cap_refusals() == 1, "view past the 2 MiB cap is refused");
    const std::uint64_t va_c2 = capped.resolve(device, range_c, kView, copy);
    check(va_c2 == 0 && capped.cap_refusals() == 1,
          "repeated resolve of a refused range short-circuits while nothing has been freed");
    std::uint64_t answer = 1;
    check(capped.answered(range_c, kView, answer) && answer == 0, "a standing refusal is answered with 0");
    answer = 0;
    check(capped.answered(range_a, kView, answer) && answer == va_a, "an existing copy is answered with its address");
    check(!capped.answered(range_a + 16, kView, answer), "a range never asked for is not answered");
    check(!leonida::address_is_mapped_view(sbase), "private memory is not a mapped view");
    if (HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE, 0, 1 << 20,
                                            nullptr)) {
        void* view = MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, 0);
        check(view && leonida::address_is_mapped_view(reinterpret_cast<std::uintptr_t>(view)),
              "a reserved page of a section's view is a mapped view");
        check(view && VirtualAlloc(view, 65536, MEM_COMMIT, PAGE_READWRITE) &&
                  leonida::address_is_mapped_view(reinterpret_cast<std::uintptr_t>(view) + 4096),
              "a committed page of a section's view is a mapped view");
        if (view) UnmapViewOfFile(view);
        check(view && !leonida::address_is_mapped_view(reinterpret_cast<std::uintptr_t>(view)),
              "an unmapped address is not a mapped view");
        CloseHandle(section);
    } else {
        check(false, "a pagefile section can be made");
    }

    // 6. Retire A while GPU ticket 5 is still in flight: A disappears from lookup/find immediately, but its storage
    // and budget are held until completed_ticket reaches 5.
    std::uint64_t alias_removed_source = 0;
    VkDeviceSize alias_removed_va = 0;
    const std::size_t retired_a = capped.retire_range(
        range_a, range_a + kView, 5, [&](std::uintptr_t src, std::size_t, VkDeviceSize v) {
            alias_removed_source = src;
            alias_removed_va = v;
        });
    check(retired_a == 1 && alias_removed_source == range_a && alias_removed_va == va_a,
          "retiring A's range reports A's view and invokes the alias-removal callback");
    std::uint64_t lookup_host = 0, lookup_bytes = 0;
    check(capped.find(range_a, kView) == 0 && !capped.lookup(device.arena.address + va_a, lookup_host, lookup_bytes) &&
              capped.live_views() == 1 && capped.retired_count() == 1,
          "retired view is immediately unlinked from find and lookup");

    check(capped.reap(device, 4) == 0 && capped.retired_count() == 1 && capped.bytes() == 2 * kView &&
              capped.free_generation() == 0 && g_live_buffers == 1 && g_live_allocs == 1,
          "reap before GPU ticket completes does not free an in-use view");
    check(capped.resolve(device, range_c, kView, copy) == 0 && capped.cap_refusals() == 1,
          "refused range stays refused while retired view is still in flight");

    // GPU completes ticket 5: A's sub-range is reclaimed and free_generation bumps, letting C retry and succeed.
    check(capped.reap(device, 5) == 1 && capped.retired_count() == 0 && capped.bytes() == kView &&
              capped.free_generation() == 1 && capped.block_count() == 1,
          "reap at GPU ticket 5 reclaims A's budget while keeping B's block live");
    const std::uint64_t va_c3 = capped.resolve(device, range_c, kView, copy);
    check(va_c3 != 0 && capped.bytes() == 2 * kView && capped.live_views() == 2,
          "previously refused range retries and succeeds after budget is freed");
    check(capped.lookup(device.arena.address + va_c3, lookup_host, lookup_bytes) && lookup_bytes == kView &&
              !std::memcmp(reinterpret_cast<const void*>(lookup_host), small_title + 2 * kView, kView),
          "retried view holds C's title bytes");

    // 7. Release B and C via the xmem notification bridge (geometry_writes::note_released + drain_released):
    // once their GPU ticket completes, the block becomes empty and its Vulkan buffer and memory are destroyed.
    leonida::geometry_writes::note_released(range_b, range_c + kView);
    check(capped.has_released(), "note_released queues released title ranges");
    capped.drain_released(device, 6, 5);
    check(!capped.has_released() && capped.live_views() == 0 && capped.retired_count() == 2 &&
              g_live_buffers == 1 && g_live_allocs == 1,
          "drain_released retires B and C at ticket 6 and defers freeing while completed ticket is 5");
    check(capped.reap(device, 6) == 2 && capped.retired_count() == 0 && capped.bytes() == 0 &&
              capped.reserved() == 0 && capped.block_count() == 0 && g_live_buffers == 0 && g_live_allocs == 0,
          "reaping the last views in a block destroys its Vulkan buffer and returns all reserved budget");

    // A fresh 2 MiB view now fits in the fully reclaimed cap.
    const std::uint64_t va_full = capped.resolve(device, range_a, 2 * kView, copy);
    check(va_full != 0 && capped.bytes() == 2 * kView && capped.reserved() == 2 * kView && capped.live_views() == 1,
          "a fresh 2 MiB view succeeds after full reclamation");

    capped.release(device);
    check(g_live_buffers == 0 && g_live_allocs == 0, "teardown frees all remaining Vulkan buffers and memory");
    VirtualFree(small_title, 0, MEM_RELEASE);

    // 8-11. Watched-bounds filtering, release-queue overflow collapse, 4 MiB spare block reuse and cap eviction.
    auto* pool_title =
        static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 6 * kView, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!pool_title) return 1;
    for (std::size_t i = 0; i < 6 * kView; ++i) pool_title[i] = std::uint8_t((i * 17) ^ 0x3c);
    const auto pbase = reinterpret_cast<std::uintptr_t>(pool_title);

    // 8. note_released outside [watched_lo, watched_hi) is ignored; inside is queued.
    const auto watched_owner = std::make_unique<rt::d3d12::GeometryViews>(6 * kView);
    auto& watched = *watched_owner;
    const std::uint64_t va_w1 = watched.resolve(device, pbase, kView, copy);
    const std::uint64_t va_w2 = watched.resolve(device, pbase + kView, kView, copy);
    check(va_w1 != 0 && va_w2 != 0 && watched.live_views() == 2 && watched.block_count() == 1 &&
              watched.empty_blocks() == 0,
          "two 1 MiB views share one 4 MiB block");
    const auto watched_lo = leonida::geometry_writes::state().watched_lo.load(std::memory_order_acquire);
    const auto watched_hi = leonida::geometry_writes::state().watched_hi.load(std::memory_order_acquire);
    check(watched_lo <= pbase && watched_hi >= pbase + 2 * kView, "watched bounds cover resolved views");
    leonida::geometry_writes::note_released(watched_lo - 4096, watched_lo);
    leonida::geometry_writes::note_released(watched_hi, watched_hi + 4096);
    check(!watched.has_released(), "note_released outside watched bounds is not queued");
    leonida::geometry_writes::note_released(pbase, pbase + 4096);
    check(watched.has_released(), "note_released inside watched bounds is queued");
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> drained;
    leonida::geometry_writes::take_released(watched.release_queue(), drained);
    check(drained.size() == 1 && drained[0].first == pbase && drained[0].second == pbase + 4096 &&
              !watched.has_released(),
          "take_released returns the queued in-bounds range");
    // A GPU-only twin freed by its own address lies outside the watched (CPU) bounds but still counts: its CPU view
    // holds the views. Only the address arithmetic of the pair is used; nothing is mapped at the GPU address.
    const std::uintptr_t gpu_twin = std::uintptr_t(0x600000000000ull);
    leonida::title_gpu_views::note_reservation(pbase, 2 * kView, false);
    check(leonida::title_gpu_views::note_reservation(gpu_twin, 2 * kView, true), "the GPU-only twin pairs");
    leonida::geometry_writes::note_released(gpu_twin + 2 * kView, gpu_twin + 2 * kView + 4096);
    check(!watched.has_released(), "a range past the twin is not queued");
    leonida::geometry_writes::note_released(gpu_twin + kView, gpu_twin + kView + 4096);
    check(watched.has_released(), "a range of the GPU-only twin over a watched view is queued");
    watched.drain_released(device, 3, 0);
    check(watched.live_views() == 1 && watched.retired_count() == 1 && watched.find(pbase + kView, kView) == 0 &&
              watched.find(pbase, kView) == va_w1,
          "draining the twin's range retires the view at its CPU address only");
    const std::uint64_t va_w2b = watched.resolve(device, pbase + kView, kView, copy);
    check(va_w2b != 0, "the retired view is made again on the next resolve");

    // 9. Queue overflow: 65537 disjoint ranges collapse into one covering range; drain retires every covered view.
    constexpr std::size_t kOverflowCount = 65537;
    for (std::size_t i = 0; i < kOverflowCount; ++i)
        leonida::geometry_writes::note_released(pbase + i * 16, pbase + i * 16 + 8);
    leonida::geometry_writes::take_released(watched.release_queue(), drained);
    check(drained.size() == 1 && drained[0].first == pbase &&
              drained[0].second == pbase + (kOverflowCount - 1) * 16 + 8 && !watched.has_released(),
          "65537 disjoint ranges collapse into a single covering range");
    for (std::size_t i = 0; i < kOverflowCount; ++i)
        leonida::geometry_writes::note_released(pbase + i * 16, pbase + i * 16 + 8);
    watched.drain_released(device, 10, 9);
    check(!watched.has_released() && watched.live_views() == 0 && watched.retired_count() == 2,
          "drain_released after overflow retires every view inside the collapsed range");
    watched.release(device);
    check(g_live_buffers == 0 && g_live_allocs == 0, "watched teardown frees its block");

    // 10. Spare 4 MiB block: retiring and reaping the sole view keeps the block empty and the next view reuses it.
    const auto spare_owner = std::make_unique<rt::d3d12::GeometryViews>(6 * kView);
    auto& spare = *spare_owner;
    const std::uint64_t va_s1 = spare.resolve(device, pbase, kView, copy);
    const int allocs_after_first = g_total_allocs;
    check(va_s1 != 0 && spare.block_count() == 1 && spare.empty_blocks() == 0 && spare.reserved() == 4 * kView &&
              g_live_buffers == 1 && g_live_allocs == 1,
          "first view under a 6 MiB cap allocates one standard 4 MiB block");
    check(spare.retire_range(pbase + kView - 16, pbase + kView, 1) == 1 && spare.reap(device, 1) == 1,
          "retiring a tail subrange and reaping frees the view");
    check(spare.live_views() == 0 && spare.block_count() == 1 && spare.empty_blocks() == 1 &&
              spare.reserved() == 4 * kView && g_live_buffers == 1 && g_live_allocs == 1,
          "reaping the last view keeps the empty 4 MiB block as a spare");
    const std::uint64_t va_s2 = spare.resolve(device, pbase + kView, kView, copy);
    check(va_s2 != 0 && spare.block_count() == 1 && spare.empty_blocks() == 0 && g_live_buffers == 1 &&
              g_live_allocs == 1 && g_total_allocs == allocs_after_first,
          "a new view reuses the spare 4 MiB block with no new allocation");

    // 11. Spare given up under the cap: destroy the unfitting 4 MiB spare so a larger request succeeds, and still
    // refuse a request that remains over the cap after the spare is destroyed.
    check(spare.retire_range(pbase + kView, pbase + 2 * kView, 2) == 1 && spare.reap(device, 2) == 1 &&
              spare.block_count() == 1 && spare.empty_blocks() == 1 && spare.reserved() == 4 * kView,
          "reaping the reused view returns the 4 MiB block to spare");
    const std::uint64_t va_big = spare.resolve(device, pbase, 5 * kView, copy);
    check(va_big != 0 && spare.block_count() == 1 && spare.empty_blocks() == 0 && spare.reserved() == 5 * kView &&
              g_live_buffers == 1 && g_live_allocs == 1,
          "a 5 MiB request under a 6 MiB cap destroys the 4 MiB spare and succeeds");
    spare.release(device);
    check(g_live_buffers == 0 && g_live_allocs == 0, "spare teardown frees its block");

    const auto tight_owner = std::make_unique<rt::d3d12::GeometryViews>(9 * kView);

    auto& tight = *tight_owner;
    const std::uint64_t va_t1 = tight.resolve(device, pbase, 3 * kView, copy);
    const std::uint64_t va_t2 = tight.resolve(device, pbase + 3 * kView, 2 * kView, copy);
    check(va_t1 != 0 && va_t2 != 0 && tight.block_count() == 2 && tight.reserved() == 8 * kView,
          "two views that do not share one 4 MiB block reserve 8 MiB");
    check(tight.retire_range(pbase + 3 * kView, pbase + 5 * kView, 1) == 1 && tight.reap(device, 1) == 1 &&
              tight.block_count() == 2 && tight.empty_blocks() == 1 && tight.reserved() == 8 * kView,
          "reaping the second block leaves one 4 MiB spare alongside one live 4 MiB block");
    const std::uint64_t va_over = tight.resolve(device, pbase, 6 * kView, copy);
    check(va_over == 0 && tight.cap_refusals() == 1 && tight.block_count() == 1 && tight.empty_blocks() == 0 &&
              tight.reserved() == 4 * kView && g_live_buffers == 1 && g_live_allocs == 1,
          "a 6 MiB request drops the 4 MiB spare and is refused because only 5 MiB of cap remain");
    const std::uint64_t va_fit = tight.resolve(device, pbase, 5 * kView, copy);
    check(va_fit != 0 && tight.block_count() == 2 && tight.reserved() == 9 * kView && g_live_buffers == 2 &&
              g_live_allocs == 2,
          "a 5 MiB request succeeds in the cap freed by dropping the spare");
    tight.release(device);
    check(g_live_buffers == 0 && g_live_allocs == 0, "tight cap teardown frees all blocks");

    VirtualFree(pool_title, 0, MEM_RELEASE);

    // 12. Two GeometryViews instances over the same title extent both receive one note_released; a destroyed instance
    // unsubscribes so later releases do not touch it and surviving instances still receive them.
    auto* shared_title =
        static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 2 * kView, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!shared_title) return 1;
    for (std::size_t i = 0; i < 2 * kView; ++i) shared_title[i] = std::uint8_t((i * 29) ^ 0xa5);
    const auto shbase = reinterpret_cast<std::uintptr_t>(shared_title);

    {
        const auto dev_a_owner = std::make_unique<rt::d3d12::GeometryViews>(2 * kView);
        auto& dev_a = *dev_a_owner;
        const auto dev_b_owner = std::make_unique<rt::d3d12::GeometryViews>(2 * kView);
        auto& dev_b = *dev_b_owner;
        const std::uint64_t va_a1 = dev_a.resolve(device, shbase, kView, copy);
        const std::uint64_t va_b1 = dev_b.resolve(device, shbase, kView, copy);
        check(va_a1 != 0 && va_b1 != 0 && dev_a.live_views() == 1 && dev_b.live_views() == 1 &&
                  dev_a.bytes() == kView && dev_b.bytes() == kView,
              "two GeometryViews instances resolve the same title range");

        leonida::geometry_writes::note_released(shbase, shbase + kView);
        check(dev_a.has_released() && dev_b.has_released(),
              "one note_released queues the range in both instances");

        dev_a.drain_released(device, 1, 1);
        check(!dev_a.has_released() && dev_a.live_views() == 0 && dev_a.retired_count() == 0 && dev_a.bytes() == 0 &&
                  dev_b.has_released() && dev_b.live_views() == 1 && dev_b.bytes() == kView,
              "draining the first instance retires and reaps its view without emptying the second instance's queue");

        dev_b.drain_released(device, 1, 1);
        check(!dev_b.has_released() && dev_b.live_views() == 0 && dev_b.retired_count() == 0 && dev_b.bytes() == 0,
              "draining the second instance also retires and reaps its view");

        const std::uint64_t va_keep = dev_a.resolve(device, shbase + kView, kView, copy);
        check(va_keep != 0 && dev_a.live_views() == 1 && dev_a.bytes() == kView,
              "surviving instance resolves a second range");
        {
            const auto ephemeral_owner = std::make_unique<rt::d3d12::GeometryViews>(2 * kView);
            auto& ephemeral = *ephemeral_owner;
            const std::uint64_t va_eph = ephemeral.resolve(device, shbase + kView, kView, copy);
            check(va_eph != 0 && ephemeral.live_views() == 1, "scoped instance resolves the same range");
            ephemeral.release(device);
        }
        leonida::geometry_writes::note_released(shbase + kView, shbase + 2 * kView);
        check(dev_a.has_released(), "note_released after another instance is destroyed reaches the surviving instance");
        dev_a.drain_released(device, 2, 2);
        check(!dev_a.has_released() && dev_a.live_views() == 0 && dev_a.retired_count() == 0 && dev_a.bytes() == 0,
              "surviving instance retires and reaps after the destroyed instance unsubscribed");

        dev_a.release(device);
        dev_b.release(device);
    }
    check(g_live_buffers == 0 && g_live_allocs == 0, "multi-instance teardown frees all blocks");
    VirtualFree(shared_title, 0, MEM_RELEASE);

    // 13. DeviceState's order for one submission: execute_begin, drain_geometry_releases (kAfterExecutes) and the
    // console heaps in before_execute_, the replay records its submission, execute_end. Another queue's replay began
    // before the release (its heap slots may already name the view); one more begins after the retirement.
    auto* fly_title = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kView, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!fly_title) return 1;
    for (std::size_t i = 0; i < kView; ++i) fly_title[i] = std::uint8_t(i * 13 + 1);
    const auto flybase = reinterpret_cast<std::uintptr_t>(fly_title);
    {
        const auto fly_owner = std::make_unique<rt::d3d12::GeometryViews>(2 * kView);
        auto& fly = *fly_owner;
        const auto named_blocks = [&] {
            std::size_t n = 0;
            fly.for_each_block([&](VkDeviceAddress address, VkDeviceSize) { n += address != 0; });
            return n;
        };
        const std::uint64_t va_f = fly.resolve(device, flybase, kView, copy);
        check(va_f != 0 && fly.live_views() == 1 && named_blocks() == 1, "a view in its own block, published");
        const std::uint64_t layout = fly.layout_generation();
        const int gone = g_gone_blocks;

        std::uint64_t submitted = 7;  // completed == submitted below: the GPU is idle
        const std::uint64_t other = fly.execute_begin();
        const std::uint64_t own = fly.execute_begin();
        leonida::TitleVaAliases aliases;
        aliases.record_removals(true);
        // What the console heaps' slot records are told (TitleVaAliases::add_listener).
        struct Heard {
            bool removed;
            std::uint64_t title_va, bytes, shader_va;
        };
        std::vector<Heard> heard;
        aliases.add_listener(&heard, [](void* to, leonida::TitleVaAliases::Change change, std::uint64_t va,
                                        std::uint64_t bytes, std::uint64_t shader_va) {
            static_cast<std::vector<Heard>*>(to)->push_back(
                {change == leonida::TitleVaAliases::Change::removed, va, bytes, shader_va});
        });
        leonida::geometry_writes::note_released(flybase, flybase + kView);
        fly.drain_released(device, rt::d3d12::GeometryViews::kAfterExecutes, submitted,
                           [&](std::uintptr_t source, std::size_t size, VkDeviceSize va) {
                               aliases.forget_copy(source, size, va);
                           });
        check(fly.live_views() == 0 && fly.find(flybase, kView) == 0 && fly.retired_count() == 1 &&
                  fly.bytes() == kView && g_gone_blocks == gone,
              "a view retired in before_execute_ is not reaped there, though the GPU is idle");

        std::vector<std::pair<std::uint64_t, std::uint64_t>> removed;
        aliases.take_removed(removed);
        aliases.remove_listener(&heard);
        check(heard.size() == 1 && heard[0].removed && heard[0].title_va == flybase && heard[0].bytes == kView &&
                  heard[0].shader_va == va_f && removed.size() == 1 && removed[0].first == va_f &&
                  removed[0].second == kView,
              "the retirement invalidates the heap slots and key answers made through the view without an alias");

        submitted = 8;  // this replay's submission
        fly.execute_end(own, [&] { return submitted; });
        check(fly.reap(device, 8) == 0 && fly.retired_count() == 1 && fly.bytes() == kView,
              "not freed while a replay begun before the retirement is still in progress");

        const std::uint64_t later = fly.execute_begin();
        submitted = 9;  // the other queue's submission
        fly.execute_end(other, [&] { return submitted; });
        check(fly.reap(device, 8) == 0 && fly.retired_count() == 1,
              "once those replays recorded theirs, the view waits for the last of their tickets");
        check(fly.reap(device, 9) == 1 && fly.retired_count() == 0 && fly.bytes() == 0,
              "freed once that ticket completed; a replay begun after the retirement does not hold it");
        fly.execute_end(later, [&] { return submitted; });

        check(named_blocks() == 0 && fly.layout_generation() != layout && g_gone_blocks == gone + 1 &&
                  g_live_buffers == 0,
              "the destroyed block leaves the lock-free block list and the device is told");
        fly.release(device);
    }
    VirtualFree(fly_title, 0, MEM_RELEASE);

    // 14. LEONIDA_GEOMETRY_HOST: the copies' memory type. A discrete GPU's types: 0 VRAM, 1 VRAM through the BAR,
    // 2 system memory write-combined, 3 system memory write-back. 1 takes type 3 (write-back preferred), 2 type 2,
    // unset any host-visible type with device-local preferred (the BAR); a device whose host-visible types are all
    // device-local (an integrated GPU) keeps them all.
    {
        struct TypedDevice : FakeDevice {
            VkPhysicalDeviceMemoryProperties memory{};
            std::uint32_t bits = 0;
            VkMemoryPropertyFlags preferred = 0;
            VkDeviceMemory allocate(const VkMemoryRequirements& r, VkMemoryPropertyFlags required,
                                    VkMemoryPropertyFlags wanted, VkMemoryPropertyFlags* chosen, bool address) {
                bits = r.memoryTypeBits;
                preferred = wanted;
                return FakeDevice::allocate(r, required, wanted, chosen, address);
            }
        };
        constexpr VkMemoryPropertyFlags kLocal = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                        kHost = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                        kCached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        TypedDevice discrete;
        discrete.memory.memoryTypeCount = 4;
        const VkMemoryPropertyFlags discrete_types[4] = {kLocal, kLocal | kHost, kHost, kHost | kCached};
        for (int i = 0; i < 4; ++i) discrete.memory.memoryTypes[i].propertyFlags = discrete_types[i];
        TypedDevice integrated;
        integrated.memory.memoryTypeCount = 2;
        integrated.memory.memoryTypes[0].propertyFlags = kLocal;
        integrated.memory.memoryTypes[1].propertyFlags = kLocal | kHost | kCached;
        auto* host_title =
            static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kView, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!host_title) return 1;
        const auto hbase = reinterpret_cast<std::uintptr_t>(host_title);
        const auto made_with = [&](TypedDevice& dev, const char* setting) {
            _putenv_s("LEONIDA_GEOMETRY_HOST", setting);
            dev.bits = ~0u;
            dev.preferred = 0;
            rt::d3d12::GeometryViews v;
            const bool made = v.resolve(dev, hbase, kView, copy) != 0;
            const int kind = v.system_memory();
            v.release(dev);
            return made ? kind : -1;
        };
        check(made_with(discrete, "1") == rt::d3d12::TitleBufferWindows::kSystemCached && discrete.bits == 1u << 3 &&
                  discrete.preferred == kCached,
              "LEONIDA_GEOMETRY_HOST=1 puts the copies in write-back system memory, never the BAR");
        check(made_with(discrete, "2") == rt::d3d12::TitleBufferWindows::kSystemUncached && discrete.bits == 1u << 2 &&
                  discrete.preferred == 0,
              "LEONIDA_GEOMETRY_HOST=2 puts them in write-combined system memory");
        check(made_with(discrete, "") == rt::d3d12::TitleBufferWindows::kDeviceLocal && discrete.bits == 0xfu &&
                  discrete.preferred == kLocal,
              "unset, every type the buffer allows is tried, device-local first");
        check(made_with(integrated, "1") == rt::d3d12::TitleBufferWindows::kSystemCached && integrated.bits == 0xfu,
              "on a device with no host type outside device-local memory, the types are left as they are");
        _putenv_s("LEONIDA_GEOMETRY_HOST", "");
        check(g_live_buffers == 0, "the memory-type views free their blocks");

        // 15. A retired view is copied once more from the title's pages when they are readable (they hold new bytes),
        // and keeps what it held when they are not (decommitted or unmapped).
        rt::d3d12::GeometryViews last;
        std::memset(host_title, 0x11, kView);
        const std::uint64_t va_l = last.resolve(device, hbase, kView, copy);
        std::uint64_t host_l = 0, bytes_l = 0;
        check(va_l && last.lookup(device.arena.address + va_l, host_l, bytes_l), "a view to retire");
        auto* held = reinterpret_cast<const std::uint8_t*>(host_l);
        // The pages' new bytes: the watched tiles are opened first (no fault handler here).
        leonida::geometry_writes::notify(hbase, hbase + kView, leonida::geometry_writes::Event::open);
        std::memset(host_title, 0x22, kView);
        g_copies.clear();
        check(last.retire_range(hbase, hbase + kView, 1, [](std::uintptr_t, std::size_t, VkDeviceSize) {}, copy) == 1 &&
                  held[0] == 0x22 && held[kView - 1] == 0x22 && last.final_copies() == 1 && g_copies.size() == 1,
              "a retired view whose pages are readable is copied from them once more");
        const std::uint64_t va_l2 = last.resolve(device, hbase, kView, copy);
        std::uint64_t host_l2 = 0;
        check(va_l2 && last.lookup(device.arena.address + va_l2, host_l2, bytes_l), "and made again");
        auto* held2 = reinterpret_cast<const std::uint8_t*>(host_l2);
        leonida::geometry_writes::notify(hbase, hbase + kView, leonida::geometry_writes::Event::open);
        std::memset(host_title, 0x33, kView);
        const auto unreadable = [](std::uint8_t*, const std::uint8_t*, std::size_t) {
            return rt::d3d12::GeometryCopy::unreadable;
        };
        check(last.retire_range(hbase, hbase + kView, 2, [](std::uintptr_t, std::size_t, VkDeviceSize) {},
                                unreadable) == 1 &&
                  held2[0] == 0x22 && last.final_copies() == 1,
              "one whose pages are not readable keeps what it held");
        check(last.reap(device, 2) == 2 && last.bytes() == 0, "both are freed at their tickets");
        last.release(device);

        // 16. A full release queue first joins ranges that touch (unmaps report page runs): 65536 neighbouring ranges
        // and one apart from them are two ranges, not one covering everything between them.
        rt::d3d12::GeometryViews coalesce;
        check(coalesce.resolve(device, hbase, kView, copy) != 0, "a view to watch the pages");
        for (std::size_t i = 0; i < 65536; ++i)
            leonida::geometry_writes::note_released(hbase + i * 8, hbase + i * 8 + 8);
        leonida::geometry_writes::note_released(hbase + kView - 4096, hbase + kView);
        std::vector<std::pair<std::uintptr_t, std::uintptr_t>> joined;
        leonida::geometry_writes::take_released(coalesce.release_queue(), joined);
        check(joined.size() == 2 && joined[0] == std::make_pair(hbase, hbase + 65536 * 8) &&
                  joined[1] == std::make_pair(hbase + kView - 4096, hbase + kView),
              "65536 touching ranges become one, and a range apart from them stays apart");
        coalesce.release(device);
        VirtualFree(host_title, 0, MEM_RELEASE);
    }

    // 17. A heap slot that holds other data can read as a buffer of gigabytes: it must not take the budget.
    {
        auto* page = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kView, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!page) return 1;
        const auto at = reinterpret_cast<std::uintptr_t>(page);
        rt::d3d12::GeometryViews roomy(std::uint64_t{2} << 30);
        constexpr std::size_t junk = std::size_t{300} << 20;
        check(roomy.resolve(device, at, junk, copy) == 0 && roomy.oversize_refusals() == 1 && roomy.bytes() == 0 &&
                  roomy.cap_refusals() == 0,
              "a 300 MiB view is refused by the single-view limit and takes none of a 2 GiB budget");
        std::uint64_t answer = 1;
        check(roomy.answered(at, junk, answer) && answer == 0 && roomy.oversize_refusals() == 1,
              "the refusal stands without being counted again");
        check(roomy.resolve(device, at, kView, copy) != 0 && roomy.bytes() == kView,
              "a view of ordinary size is still copied");
        roomy.release(device);
        VirtualFree(page, 0, MEM_RELEASE);
    }

    // 18. Requests answered inside a larger copy.
    {
        auto* page = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 2 * kView, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!page) return 1;
        for (std::size_t i = 0; i < 2 * kView; ++i) page[i] = std::uint8_t(i * 31 + 5);
        const auto at = reinterpret_cast<std::uintptr_t>(page);
        constexpr std::size_t a = 3 * kTile + 32, a_size = 1000, b = 5 * kTile, b_size = 4096;

        rt::d3d12::GeometryViews sharing(4 * kView);
        sharing.set_sharing(true);
        const std::uint64_t whole = sharing.resolve(device, at, kView, copy);
        g_copies.clear();
        const std::uint64_t in_a = sharing.resolve(device, at + a, a_size, copy, true);
        check(whole && in_a == whole + a && g_copies.empty() && sharing.bytes() == kView && sharing.live_views() == 1,
              "a request inside a copy is answered inside it, copying nothing and taking no budget");
        std::uint64_t answer = 0, host = 0, left = 0, source = 0;
        check(sharing.resolve(device, at + a, a_size, copy, true) == in_a && sharing.answered(at + a, a_size, answer) &&
                  answer == in_a && sharing.find(at + a, a_size) == in_a && sharing.duplication().share_answers == 1,
              "the shared answer stands, and is made once");
        check(sharing.lookup(device.arena.address + in_a, host, left, &source) && source == at + a && left == kView - a &&
                  !std::memcmp(reinterpret_cast<const void*>(host), page + a, a_size),
              "its address leads to the title's bytes");

        const std::uint64_t odd = sharing.resolve(device, at + 8, 100, copy, true);
        const std::uint64_t over = sharing.resolve(device, at + kView - 64, 128, copy, true);
        check(odd && odd != whole + 8 && over && over != whole + kView - 64 && sharing.live_views() == 3 &&
                  sharing.duplication().held_bytes == 100 + 64 && sharing.duplication().inside_copies == 0,
              "a request at an odd step, or only partly inside, is copied; the bytes held twice are counted");
        const std::uint64_t own = sharing.resolve(device, at + 64, 256, copy);
        check(own && own != whole + 64 && sharing.duplication().inside_copies == 1 &&
                  sharing.duplication().inside_bytes == 256,
              "a caller that does not allow it gets a copy of its own");

        const std::uint64_t in_b = sharing.resolve(device, at + b, b_size, copy, true);
        title_write(at + b + 7, 0x99);
        sharing.refresh(copy);
        check(in_b == whole + b && sharing.lookup(device.arena.address + in_b, host, left) &&
                  reinterpret_cast<const std::uint8_t*>(host)[7] == 0x99,
              "a write by the title is seen through the shared address");

        const std::uint64_t own_a = sharing.resolve(device, at + a, a_size, copy);
        check(own_a && own_a != in_a && sharing.resolve(device, at + a, a_size, copy, true) == own_a &&
                  sharing.duplication().live_shares == 1,
              "a shared request asked for without sharing gets its own copy, which then answers for it");

        leonida::TitleVaAliases aliases;
        aliases.add(at + b, b_size, in_b);
        check(aliases.shader_va(at + b + 16, 16) == in_b + 16, "an alias made through a shared answer");
        std::vector<std::pair<std::uintptr_t, VkDeviceSize>> told;
        const std::size_t retired = sharing.retire_range(
            at + 12 * kTile, at + 12 * kTile + 16, 1, [&](std::uintptr_t src, std::size_t size, VkDeviceSize v) {
                told.emplace_back(src, v);
                aliases.remove(src, v);
                aliases.forget_copy(src, size, v);
            });
        const auto heard = [&](std::uintptr_t src, VkDeviceSize v) {
            return std::find(told.begin(), told.end(), std::make_pair(src, v)) != told.end();
        };
        check(retired == 1 && told.size() == 3 && heard(at, whole) && heard(at + b, in_b) && heard(at + a, in_a),
              "retiring a copy tells of every address handed out inside it");
        check(sharing.find(at + b, b_size) == 0 && !sharing.answered(at + b, b_size, answer) &&
                  sharing.duplication().live_shares == 0 && aliases.shader_va(at + b + 16, 16) == at + b + 16 &&
                  sharing.find(at + a, a_size) == own_a,
              "the shared answers and their aliases go with it; a copy of its own stays");
        const std::uint64_t again = sharing.resolve(device, at + b, b_size, copy, true);
        check(again && again != in_b && sharing.reap(device, 1) == 1, "and the request is then copied afresh");
        sharing.release(device);

        rt::d3d12::GeometryViews full(kView);
        full.set_sharing(true);
        const std::uint64_t all = full.resolve(device, at, kView, copy);
        check(all && full.resolve(device, at + kView, 64, copy) == 0 && full.resolve(device, at + 128, 64, copy) == 0,
              "a full budget refuses new copies");
        check(full.resolve(device, at + 256, 64, copy, true) == all + 256 && full.bytes() == kView,
              "and still answers a request inside one");
        check(full.resolve(device, at + 128, 64, copy, true) == all + 128 &&
                  full.resolve(device, at + 128, 64, copy) == 0 && full.find(at + 128, 64) == all + 128,
              "a request refused a copy of its own may share, and a later refusal leaves that answer standing");
        full.release(device);

        rt::d3d12::GeometryViews alone(4 * kView);
        const std::uint64_t first = alone.resolve(device, at, kView, copy);
        const std::uint64_t second = alone.resolve(device, at + b, b_size, copy, true);
        check(first && second && second != first + b && alone.live_views() == 2 && alone.duplication().share_answers == 0 &&
                  alone.duplication().inside_copies == 1 && alone.duplication().held_bytes == b_size &&
                  alone.duplication().copied_bytes == kView + b_size,
              "with sharing off every request is copied, and what sharing would have saved is counted");
        alone.release(device);
        check(g_live_buffers == 0 && g_live_allocs == 0, "sharing teardown frees all blocks");
        VirtualFree(page, 0, MEM_RELEASE);
    }

    // 19. Geometry pages.
    {
        using rt::d3d12::GeometryUse;
        constexpr auto read = GeometryUse::read;
        constexpr auto written = GeometryUse::written;
        auto* page = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4 * kView, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!page) return 1;
        for (std::size_t i = 0; i < 4 * kView; ++i) page[i] = std::uint8_t(i * 37 + 11);
        const auto at = reinterpret_cast<std::uintptr_t>(page);
        PageDevice dev;
        const int buffers = g_live_buffers, allocs = g_live_allocs;
        {
            const auto owner = std::make_unique<rt::d3d12::GeometryViews>(8 * kView);
            auto& v = *owner;
            v.set_paging_level(2);
            PageGpu gpu;
            g_copies.clear();
            const std::uint64_t one = v.resolve(dev, at, kView, copy, true, read);
            const std::uint64_t two = v.resolve(dev, at + 8 * kTile, kView, copy, true, read);
            auto use = v.page_use();
            check(one && two == one + 8 * kTile && v.bytes() == 0 && v.live_views() == 2 && use.pages == 24 &&
                      use.copies == 24 && use.windows >= 1 && v.reserved() == use.reserved && g_copies.size() == 24,
                  "two overlapping views the GPU reads: one slot per page, 24 pages for 32 asked, no copy of their own");
            check(gpu.read(one) == 0, "nothing is seen before the bind");
            gpu.take(v);
            check(gpu.well_formed && gpu.equals(one, page, kView) && gpu.equals(two, page + 8 * kTile, kView),
                  "bound, both addresses read the title's bytes");
            std::uint64_t host = 0, left = 0, source = 0, here = 0;
            bool populated = false;
            check(v.lookup(dev.arena.address + one + 100, host, left, &source, &populated, &here) && source == at + 100 &&
                      left == 24 * kTile - 100 && here == kTile - 100 && populated &&
                      *reinterpret_cast<const std::uint8_t*>(host) == page[100] &&
                      !v.lookup(dev.arena.address + one + 24 * kTile, host, left),
                  "lookup finds the page's bytes, the run of pages bound from there, and nothing past it");

            g_copies.clear();
            const std::uint64_t inner = v.resolve(dev, at + 3 * kTile + 16, 1000, copy, true, read);
            check(inner == one + 3 * kTile + 16 && g_copies.empty() && gpu.take(v) == 0 && v.page_use().pages == 24,
                  "a view inside pages that exist copies and binds nothing");
            std::uint64_t answer = 0;
            check(v.find(at + 3 * kTile + 16, 1000) == inner && v.answered(at + 3 * kTile + 16, 1000, answer, read) &&
                      answer == inner && !v.answered(at + 3 * kTile + 16, 1000, answer, written),
                  "the answer stands for readers, not for a view the GPU writes through");

            title_write(at + 10 * kTile + 9, 0xcd);
            g_copies.clear();
            v.refresh(copy);
            check(g_copies.size() == 1 && g_copies[0] == kTile && gpu.read(one + 10 * kTile + 9) == 0xcd &&
                      gpu.read(two + 2 * kTile + 9) == 0xcd,
                  "a written page two views cover is copied once, and both read it");

            title_write(at + 20 * kTile + 5, 0x5a);  // not refreshed yet
            const std::uint64_t fresh = v.resolve(dev, at + 20 * kTile, 64, copy, true, read);
            check(fresh && gpu.read(fresh + 5) == 0x5a, "a new view over a page written since the last refresh is fresh");
            v.refresh(copy);

            // Retiring [at, at + 64) takes the first view only; its pages keep their slots.
            const std::size_t live = v.live_views();
            std::vector<VkDeviceSize> told;
            check(v.retire_range(at, at + 64, 1, [&](std::uintptr_t, std::size_t, VkDeviceSize va) { told.push_back(va); },
                                 copy) == 1 &&
                      told.size() == 1 && told[0] == one && v.live_views() == live - 1 && v.retired_count() == 0 &&
                      v.find(at, kView) == 0 && v.page_use().pages == 24 && gpu.equals(two, page + 8 * kTile, 12 * kTile),
                  "retiring a view tells of its address and frees nothing; the other views read on");
            title_write(at + 2 * kTile + 1, 0x77);  // page 2: no view watches it now
            v.refresh(copy);
            g_copies.clear();
            const std::uint64_t back = v.resolve(dev, at, kView, copy, true, read);
            check(back == one && g_copies.size() == 7 && gpu.take(v) == 0 && gpu.equals(back, page, kView),
                  "made again at the same address: the 7 pages nothing watched are copied again, the others are not");

            // A copy that a write interrupts is made by the next refresh.
            bool interrupt = true;
            const auto once = [&](std::uint8_t* to, const std::uint8_t* from, std::size_t size) {
                if (interrupt) {
                    interrupt = false;
                    std::memset(to, 0xee, size);
                    return rt::d3d12::GeometryCopy::interrupted;
                }
                return copy(to, from, size);
            };
            const std::uint64_t torn = v.resolve(dev, at + 30 * kTile, kTile, once, true, read);
            gpu.take(v);
            v.refresh(copy);
            check(torn && gpu.equals(torn, page + 30 * kTile, kTile), "a copy a write interrupted is made again");

            // A page of which one 4 KiB part cannot be read.
            const auto holed = [&](std::uint8_t* to, const std::uint8_t* from, std::size_t size) {
                const auto a = reinterpret_cast<std::uintptr_t>(from), hole = at + 40 * kTile + 8192;
                if (a < hole + 4096 && hole < a + size) return rt::d3d12::GeometryCopy::unreadable;
                return copy(to, from, size);
            };
            const std::uint64_t part = v.resolve(dev, at + 40 * kTile, kTile, holed, true, read);
            gpu.take(v);
            check(part && gpu.equals(part, page + 40 * kTile, 8192) && gpu.read(part + 8192) == 0 &&
                      gpu.read(part + 8192 + 4095) == 0 && gpu.equals(part + 12288, page + 40 * kTile + 12288, kTile - 12288),
                  "a page partly unreadable is copied 4 KiB at a time, zero where it cannot be read");

            // What stays outside the pages.
            const std::uint64_t own = v.resolve(dev, at, kView, copy, true, written);
            check(own && own != one && v.bytes() == kView && v.page_use().own[rt::d3d12::own_written] == 1 &&
                      v.resolve(dev, at, kView, copy, true, written) == own,
                  "a view the GPU writes through gets a copy of its own");
            const std::uint64_t odd = v.resolve(dev, at + 2, 64, copy, true, read);
            check(odd && v.page_use().own[rt::d3d12::own_unaligned] == 1 && v.bytes() == kView + 64,
                  "so does one whose address is not 4-byte aligned");
            told.clear();
            check(v.retire_range(at, at + 4, 5, [&](std::uintptr_t, std::size_t, VkDeviceSize va) { told.push_back(va); }) ==
                          3 &&
                      v.retired_count() == 2 && v.reap(dev, 5) == 2 && v.bytes() == 0,
                  "retiring over both kinds frees the copies of their own at their ticket");
            v.report();
            v.release(dev);
        }
        check(g_live_buffers == buffers && g_live_allocs == allocs, "paged teardown destroys the windows and the blocks");

        {  // the budget counts slots
            const auto tight_owner = std::make_unique<rt::d3d12::GeometryViews>(kView);
            auto& tight = *tight_owner;
            tight.set_paging_level(2);
            const std::uint64_t all = tight.resolve(dev, at, kView, copy, true, read);
            check(all && tight.reserved() == kView && tight.resolve(dev, at + kView, kTile, copy, true, read) == 0 &&
                      tight.cap_refusals() == 1 && tight.reserved() == kView,
                  "a full budget refuses a view that needs a new page");
            check(tight.resolve(dev, at + 64, 64, copy, true, read) == all + 64 &&
                      tight.resolve(dev, at + 128, 64, copy, true, written) == 0 &&
                      tight.resolve(dev, at + 64, 64, copy, true, written) == 0 && tight.find(at + 64, 64) == all + 64,
                  "and answers one inside its pages, whose answer a later refused write view leaves standing");
            tight.release(dev);
        }
        {  // no window to be had
            const auto bare_owner = std::make_unique<rt::d3d12::GeometryViews>(8 * kView);
            auto& bare = *bare_owner;
            bare.set_paging_level(2);
            g_refuse_sparse = true;
            const std::uint64_t own = bare.resolve(dev, at, kView, copy, true, read);
            g_refuse_sparse = false;
            check(own && bare.bytes() == kView && bare.page_use().own[rt::d3d12::own_no_window] == 1 &&
                      bare.page_use().windows == 0,
                  "with the window refused the view gets a copy of its own");
            bare.release(dev);
        }
        {  // a use no call states: paged at level 2, a copy of its own at level 1
            constexpr auto unknown = GeometryUse::unknown;
            const auto all_owner = std::make_unique<rt::d3d12::GeometryViews>(8 * kView);
            auto& all = *all_owner;
            all.set_paging_level(2);
            const std::uint64_t paged = all.resolve(dev, at, kView, copy, true, unknown);
            check(paged && all.bytes() == 0 && all.page_use().pages == 16 &&
                      all.resolve(dev, at, kView, copy, true, read) == paged,
                  "level 2: a view of unstated use is answered from the pages");
            all.release(dev);
            const auto known_owner = std::make_unique<rt::d3d12::GeometryViews>(8 * kView);
            auto& known = *known_owner;
            known.set_paging_level(1);
            const std::uint64_t seen = known.resolve(dev, at, kView, copy, true, read);
            std::uint64_t answer = 0;
            check(seen && known.bytes() == 0 && !known.answered(at, kView, answer, unknown) &&
                      known.answered(at, kView, answer, read) && answer == seen,
                  "level 1: a view known to be read is paged, and that answer is not for one of unstated use");
            const std::uint64_t own = known.resolve(dev, at, kView, copy, true, unknown);
            const std::uint64_t other = known.resolve(dev, at + 8 * kTile, kView, copy, true, unknown);
            check(own && own != seen && other && known.bytes() == 2 * kView && known.page_use().pages == 16 &&
                      known.page_use().own[rt::d3d12::own_unknown] == 2 &&
                      known.page_use().own[rt::d3d12::own_written] == 0 &&
                      known.resolve(dev, at, kView, copy, true, unknown) == own,
                  "level 1: a view of unstated use gets a copy of its own, counted apart");
            known.release(dev);
        }
        {  // off, and a device that cannot bind
            const auto off_owner = std::make_unique<rt::d3d12::GeometryViews>(8 * kView);
            auto& off = *off_owner;
            check(off.resolve(dev, at, kView, copy, true, read) && off.bytes() == kView && off.page_use().pages == 0,
                  "with pages off every view is copied");
            off.release(dev);
            const auto cannot_owner = std::make_unique<rt::d3d12::GeometryViews>(8 * kView);
            auto& cannot = *cannot_owner;
            cannot.set_paging_level(2);
            check(cannot.resolve(device, at, kView, copy, true, read) && cannot.bytes() == kView &&
                      cannot.page_use().pages == 0,
                  "on a device that cannot bind pages too");
            cannot.release(device);
        }
        VirtualFree(page, 0, MEM_RELEASE);

        {  // a view across the 1 GiB boundary between two windows
            constexpr std::size_t gib = std::size_t{1} << 30, spare = std::size_t{2} << 20;
            auto* reserve = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, gib + 2 * spare, MEM_RESERVE, PAGE_NOACCESS));
            if (!reserve) return 1;
            const auto boundary = (reinterpret_cast<std::uintptr_t>(reserve) + spare + gib - 1) / gib * gib;
            auto* near_it = static_cast<std::uint8_t*>(
                VirtualAlloc(reinterpret_cast<void*>(boundary - 2 * kTile), 4 * kTile, MEM_COMMIT, PAGE_READWRITE));
            if (!near_it) return 1;
            for (std::size_t i = 0; i < 4 * kTile; ++i) near_it[i] = std::uint8_t(i * 3 + 7);
            const auto edge_owner = std::make_unique<rt::d3d12::GeometryViews>(8 * kView);
            auto& edge = *edge_owner;
            edge.set_paging_level(2);
            PageGpu gpu;
            const std::uint64_t across = edge.resolve(dev, boundary - kTile, 2 * kTile, copy, true, read);
            const std::uint64_t after = edge.resolve(dev, boundary, kTile, copy, true, read);
            gpu.take(edge);
            check(across && after && after != across + kTile && edge.page_use().windows == 2 && edge.page_use().pages == 2 &&
                      gpu.well_formed && gpu.equals(across, near_it + kTile, 2 * kTile) &&
                      gpu.equals(after, near_it + 2 * kTile, kTile),
                  "a view across a window boundary and one after it share the page's slot through two windows");
            title_write(boundary + 5, 0x42);
            edge.refresh(copy);
            check(gpu.read(across + kTile + 5) == 0x42 && gpu.read(after + 5) == 0x42, "and both read a write to it");
            edge.release(dev);
            VirtualFree(reserve, 0, MEM_RELEASE);
        }
    }

    // 20. The queue the pages are bound on.
    {
        constexpr VkQueueFlags g = VK_QUEUE_GRAPHICS_BIT, c = VK_QUEUE_COMPUTE_BIT, t = VK_QUEUE_TRANSFER_BIT,
                               s = VK_QUEUE_SPARSE_BINDING_BIT;
        const auto family = [](VkQueueFlags flags, std::uint32_t count) {
            VkQueueFamilyProperties f{};
            f.queueFlags = flags;
            f.queueCount = count;
            f.minImageTransferGranularity = {1, 1, 1};
            return f;
        };
        const auto picked_on = [&](const std::vector<VkQueueFamilyProperties>& families, std::uint32_t compute,
                                   std::uint32_t copies) {
            const auto picked = leonida::pick_queue_families(families, 0);
            const auto q = leonida::pick_sparse_bind_queue(families, picked, compute, copies);
            return std::vector<std::uint32_t>{q.family, q.index, compute, copies};
        };
        using R = std::vector<std::uint32_t>;
        check(picked_on({family(g | c | t | s, 1), family(c | t | s, 2), family(t | s, 2)}, 2, 2) == R{2, 1, 2, 1},
              "the RX 580's families: one of the two DMA queues is taken for the binds");
        check(picked_on({family(g | c | t | s, 16), family(c | t | s, 8), family(t | s, 4)}, 2, 2) == R{2, 2, 2, 2},
              "a spare queue is asked for where there is one");
        check(picked_on({family(g | c | t | s, 1), family(c | t | s, 2), family(t | s, 1)}, 2, 1) == R{1, 1, 1, 1},
              "a family's only queue is left alone: the compute family gives one of its two");
        check(picked_on({family(g | c | t | s, 4), family(c | t, 2), family(t, 2)}, 2, 2)[0] == UINT32_MAX &&
                  picked_on({family(g | c | t | s, 4)}, 0, 0)[0] == UINT32_MAX,
              "never the graphics family, so none where only it binds");
    }

    // 21. Shifted page stores for unaligned views.
    {
        constexpr auto read = rt::d3d12::GeometryUse::read;
        auto* page = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kView, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!page) return 1;
        for (std::size_t i = 0; i < kView; ++i) page[i] = std::uint8_t(i * 41 + i / kTile * 5 + 3);
        const auto at = reinterpret_cast<std::uintptr_t>(page);
        PageDevice dev;
        const int buffers = g_live_buffers, allocs = g_live_allocs;
        {
            const auto owner = std::make_unique<rt::d3d12::GeometryViews>(16 * kView);
            auto& v = *owner;
            v.set_paging_level(2);
            v.set_page_shift(true);
            PageGpu gpu;
            std::uint64_t a[4]{};
            bool aligned = true;
            for (unsigned k = 1; k <= 3; ++k) {
                a[k] = v.resolve(dev, at + k, 3 * kTile, copy, true, read);
                aligned &= a[k] && !((dev.arena.address + a[k]) % 4);
            }
            gpu.take(v);
            auto use = v.page_use();
            check(aligned && v.bytes() == 0 && use.own[rt::d3d12::own_unaligned] == 0 && use.pages == 9 && gpu.well_formed &&
                      gpu.equals(a[1], page + 1, 3 * kTile) && gpu.equals(a[2], page + 2, 3 * kTile) &&
                      gpu.equals(a[3], page + 3, 3 * kTile),
                  "views 1, 2 and 3 bytes past a multiple of 4 read the title's bytes at aligned addresses");
            g_copies.clear();
            const std::uint64_t inner = v.resolve(dev, at + kTile + 5, 100, copy, true, read);
            check(inner == a[1] + kTile + 4 && g_copies.empty() && v.page_use().pages == 9 &&
                      gpu.equals(inner, page + kTile + 5, 100),
                  "a second view with the same shift inside them takes no slot and no copy");
            std::uint64_t host = 0, left = 0, source = 0, here = 0;
            check(v.lookup(dev.arena.address + a[2] + 100, host, left, &source, nullptr, &here) && source == at + 102 &&
                      here == kTile - 100 && *reinterpret_cast<const std::uint8_t*>(host) == page[102],
                  "lookup answers with the title's address and the slot's bytes");

            title_write(at + kTile, 0x99);      // the first byte of a title page: the end of the slot before
            title_write(at + kTile + 7, 0x66);  // and one inside it
            v.refresh(copy);
            check(gpu.read(a[1] + kTile - 1) == 0x99 && gpu.read(a[2] + kTile - 2) == 0x99 &&
                      gpu.read(a[3] + kTile - 3) == 0x99 && gpu.equals(a[1], page + 1, 3 * kTile) &&
                      gpu.equals(a[2], page + 2, 3 * kTile) && gpu.equals(a[3], page + 3, 3 * kTile),
                  "writes either side of a page end reach every shifted slot that holds them");

            title_write(at + 3 * kTile, 0x31);  // not refreshed yet
            const std::uint64_t fresh = v.resolve(dev, at + 2 * kTile + 9, kTile, copy, true, read);
            gpu.take(v);
            check(fresh && gpu.equals(fresh, page + 2 * kTile + 9, kTile), "a new view over a page just written is fresh");
            v.refresh(copy);

            std::vector<VkDeviceSize> told;
            check(v.retire_range(at, at + 4 * kTile, 1, [&](std::uintptr_t, std::size_t, VkDeviceSize va) { told.push_back(va); }) ==
                          5 &&
                      told.size() == 5 && v.live_views() == 0 && v.retired_count() == 0,
                  "retiring the views tells of their addresses and frees nothing");
            title_write(at + 5, 0x12);          // nothing watches these pages now
            title_write(at + 2 * kTile, 0x34);
            v.refresh(copy);
            const std::uint64_t again = v.resolve(dev, at + 1, 3 * kTile, copy, true, read);
            check(again == a[1] && gpu.take(v) == 0 && gpu.equals(again, page + 1, 3 * kTile),
                  "made again at the same address, with what was written while nothing watched");

            const std::uint64_t low = v.resolve(dev, at + 8 * kTile + 1, 64, copy, true, read);
            const std::uint64_t over = v.resolve(dev, at + 9 * kTile - 3, 8, copy, true, read);
            gpu.take(v);
            check(low && over && gpu.equals(low, page + 8 * kTile + 1, 64) && gpu.equals(over, page + 9 * kTile - 3, 8),
                  "a slot's end is copied once a view reads it");

            bool interrupt = true;
            const auto once = [&](std::uint8_t* to, const std::uint8_t* from, std::size_t size) {
                if (interrupt) {
                    interrupt = false;
                    std::memset(to, 0xee, size);
                    return rt::d3d12::GeometryCopy::interrupted;
                }
                return copy(to, from, size);
            };
            const std::uint64_t torn = v.resolve(dev, at + 11 * kTile + 2, kTile, once, true, read);
            gpu.take(v);
            v.refresh(copy);
            check(torn && gpu.equals(torn, page + 11 * kTile + 2, kTile), "a copy a write interrupted is made again");

            title_write(at + 8 * kTile + 9, 0x77);
            check(v.retire_range(at + 8 * kTile, at + 8 * kTile + 4, 2, {}, copy) == 1 && gpu.read(low + 8) == 0x77,
                  "a retired view is copied once more into its shifted slot");

            const std::uint64_t last = v.resolve(dev, at + kView - kTile + 1, kTile - 1, copy, true, read);
            gpu.take(v);
            check(last && gpu.equals(last, page + kView - kTile + 1, kTile - 1),
                  "a view ending where the title's memory does");
            v.report();
            v.release(dev);
        }
        check(g_live_buffers == buffers && g_live_allocs == allocs, "shifted teardown destroys the windows and the blocks");
        VirtualFree(page, 0, MEM_RELEASE);
    }

    // 22. The check of the pages against what was copied and against the title's memory.
    {
        constexpr auto read = rt::d3d12::GeometryUse::read;
        auto* page = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kView, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!page) return 1;
        for (std::size_t i = 0; i < kView; ++i) page[i] = std::uint8_t(i * 29 + 7);
        const auto at = reinterpret_cast<std::uintptr_t>(page);
        PageDevice dev;
        {
            const auto owner = std::make_unique<rt::d3d12::GeometryViews>(16 * kView);
            auto& v = *owner;
            v.set_paging_level(2);
            v.set_page_shift(true);
            v.set_page_check(std::chrono::milliseconds(0));
            const std::uint64_t one = v.resolve(dev, at + 1, 2 * kTile, copy, true, read);
            const std::uint64_t even = v.resolve(dev, at + 4 * kTile, kTile, copy, true, read);
            v.refresh(copy);
            auto found = v.page_check();
            check(one && even && found.checks == 1 && found.parts == 4 && !found.gpu_parts && !found.unseen_parts &&
                      found.main_parts == 1 && !found.main_differ,
                  "untouched pages hold what was copied");
            std::uint64_t host = 0, left = 0;
            const bool reached = v.lookup(dev.arena.address + one + 40, host, left);
            if (reached) std::memset(reinterpret_cast<void*>(host), 0xa5, 8);  // as a shader's store would
            v.refresh(copy);
            v.refresh(copy);
            found = v.page_check();
            check(reached && found.gpu_parts == 1 && found.gpu_bytes >= 7 && found.gpu_bytes <= 8 && !found.unseen_parts,
                  "a write into a shifted slot is counted, once");
            DWORD old = 0, ignored = 0;
            VirtualProtect(page + 3 * kTile / 2, 1, PAGE_READWRITE, &old);
            page[3 * kTile / 2] ^= 0xff;  // the watch is not told
            VirtualProtect(page + 3 * kTile / 2, 1, old, &ignored);
            v.refresh(copy);
            found = v.page_check();
            check(found.gpu_parts == 1 && found.unseen_parts == 1 && found.unseen_bytes == 1,
                  "title memory changed unseen under a shifted slot is told apart");
            title_write(at + 60, 0x44);
            v.refresh(copy);
            const std::uint64_t before = v.page_check().gpu_parts;
            v.refresh(copy);
            check(v.page_check().gpu_parts == before, "a slot copied again after a title write is not the GPU's");
            v.release(dev);
        }
        VirtualFree(page, 0, MEM_RELEASE);
    }

    // 23. The stale check.
    {
        auto* mem = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4 * kTile, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!mem) return 1;
        for (std::size_t i = 0; i < 4 * kTile; ++i) mem[i] = std::uint8_t(i * 13 + 1);
        const auto at = reinterpret_cast<std::uintptr_t>(mem);
        FakeDevice dev;
        const auto owner = std::make_unique<rt::d3d12::GeometryViews>();
        auto& v = *owner;
        v.set_stale_check(1e-9, 1000);  // every refresh, every tile
        const std::uint64_t va = v.resolve(dev, at, 2 * kTile, copy_stale);
        std::uint64_t host = 0, bytes = 0;
        check(va && v.lookup(dev.arena.address + va, host, bytes), "stale check: a two-tile view is copied");
        const auto* held = reinterpret_cast<const std::uint8_t*>(host);
        v.refresh(copy_stale);  // first look: each tile hashed
        v.refresh(copy_stale);
        check(v.stale_counts().checks >= 2 && v.stale_counts().stale == 0, "stale check: nothing changed, nothing stale");
        const std::uint8_t before = mem[100];
        unseen_write(mem + 100, std::uint8_t(before ^ 0x5a));
        v.refresh(copy_stale);
        check(v.stale_counts().stale == 1 && held[100] == before,
              "stale check: title memory changed unseen is reported stale; the copy keeps the old byte");
        v.refresh(copy_stale);
        check(v.stale_counts().stale == 1, "stale check: a stale tile is reported once");
        title_write(at + 200, 0x11);
        v.refresh(copy_stale);
        check(v.stale_counts().caught_up == 1 && held[100] == mem[100] && held[200] == 0x11,
              "stale check: a seen write copies the tile again and closes the report");
        // Tile 1 unreadable for a while, then readable with other bytes: its copy differs from title memory.
        g_unreadable_from = at + kTile;
        g_unreadable_to = at + 2 * kTile;
        v.refresh(copy_stale);
        unseen_write(mem + kTile + 50, std::uint8_t(mem[kTile + 50] ^ 0x77));
        g_unreadable_from = g_unreadable_to = 0;
        v.refresh(copy_stale);
        check(v.stale_counts().recommit_differ == 1, "stale check: a tile readable again with other bytes is reported");
        // The control: unreadable, then readable again unchanged.
        title_write(at + kTile + 60, 0x22);  // a seen write: tile 1's copy is brought up to date
        v.refresh(copy_stale);
        v.refresh(copy_stale);
        g_unreadable_from = at + kTile;
        g_unreadable_to = at + 2 * kTile;
        v.refresh(copy_stale);
        g_unreadable_from = g_unreadable_to = 0;
        v.refresh(copy_stale);
        check(v.stale_counts().recommit_differ == 1, "stale check: a tile readable again unchanged is not reported");
        v.release(dev);
        VirtualFree(mem, 0, MEM_RELEASE);
    }

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
