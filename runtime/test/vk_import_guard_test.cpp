// Read-only guards on pages under a live VK_EXT_external_memory_host import, on this machine's driver.
//
// kernel_writes::hold() (src/title_page_watch.h) keeps every page of a GPU import writable, because RADV rejects every
// submission once a page under a live import is read-only (#14, measured on Linux). That rule makes the console
// descriptor heap, which lies inside a title buffer the runtime imports, be copied and compared in full at every
// submission. This test asks whether the same holds on the driver it runs on.
//
// It imports a host range the way the slot-133 path does (HOST_ALLOCATION handle, a host-visible coherent type,
// device address), from two kinds of memory: private pages (VirtualAlloc) and a section view mapped into a placeholder
// (the title's own layout: XMemMapPhysicalPages fills placeholder windows with views). Then, for many cycles:
//   1. guard: pages A (the CPU writes them, like the heap) and C (the GPU writes them) become read-only;
//   2. submit while guarded: a compute pass copies A to B (unguarded pages next to them) and writes a stamp into C;
//      the device must survive, B must hold A's current bytes and C the new stamp;
//   3. the CPU writes some of A's pages as the title would: the write faults, a vectored handler makes the page
//      writable again (as the shadow trackers do) and the write goes through;
//   4. unguard the rest of A and C;
//   5. submit again: B must hold the bytes written in step 3 (not stale ones), C the next stamp.
// Any VkResult other than success, a lost device, a mismatch or a refused VirtualProtect fails the test.
//
// Arguments: [cycles] [private|section|both]. Exit codes: 0 pass, 1 fail, 77 (ctest SKIP_RETURN_CODE) when the machine
// has no device or cannot import. No shaders from the game, no game data.
#include "vk_test_device.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

namespace {

constexpr int kSkip = 77;
constexpr std::size_t kPage = 4096;
constexpr std::size_t kRegionBytes = 8u << 20;
constexpr std::size_t kSpanBytes = 64u << 10;  // A, B and C: 16 pages each
constexpr std::size_t kOffsetA = 1u << 20, kOffsetB = 2u << 20, kOffsetC = 3u << 20;
constexpr std::uint32_t kWords = std::uint32_t(kSpanBytes / 4);
constexpr std::uint32_t kPagesPerSpan = std::uint32_t(kSpanBytes / kPage);
constexpr std::uint64_t kFenceTimeoutNs = 5'000'000'000ull;

// glslangValidator -V --target-env vulkan1.2 of:
//   layout(local_size_x = 64) in;
//   layout(buffer_reference, std430, buffer_reference_align = 4) buffer Words { uint w[]; };
//   layout(push_constant) uniform Push { uvec2 read_from; uvec2 copy_to; uvec2 write_to; uint count; uint stamp; } p;
//   void main() { uint i = gl_GlobalInvocationID.x; if (i >= p.count) return;
//                 Words(p.copy_to).w[i] = Words(p.read_from).w[i];
//                 Words(p.write_to).w[i] = p.stamp ^ (i * 2654435761u); }
const std::uint32_t kShader[] = {
    0x07230203u, 0x00010500u, 0x0008000bu, 0x00000041u, 0x00000000u, 0x00020011u, 0x00000001u, 0x00020011u,
    0x000014e3u, 0x0006000bu, 0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu,
    0x000014e4u, 0x00000001u, 0x0007000fu, 0x00000005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000bu,
    0x00000014u, 0x00060010u, 0x00000004u, 0x00000011u, 0x00000040u, 0x00000001u, 0x00000001u, 0x00030003u,
    0x00000002u, 0x000001ccu, 0x00070004u, 0x455f4c47u, 0x625f5458u, 0x65666675u, 0x65725f72u, 0x65726566u,
    0x0065636eu, 0x00090004u, 0x455f4c47u, 0x625f5458u, 0x65666675u, 0x65725f72u, 0x65726566u, 0x5f65636eu,
    0x63657675u, 0x00000032u, 0x00040005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00030005u, 0x00000008u,
    0x00000069u, 0x00080005u, 0x0000000bu, 0x475f6c67u, 0x61626f6cu, 0x766e496cu, 0x7461636fu, 0x496e6f69u,
    0x00000044u, 0x00040005u, 0x00000012u, 0x68737550u, 0x00000000u, 0x00060006u, 0x00000012u, 0x00000000u,
    0x64616572u, 0x6f72665fu, 0x0000006du, 0x00050006u, 0x00000012u, 0x00000001u, 0x79706f63u, 0x006f745fu,
    0x00060006u, 0x00000012u, 0x00000002u, 0x74697277u, 0x6f745f65u, 0x00000000u, 0x00050006u, 0x00000012u,
    0x00000003u, 0x6e756f63u, 0x00000074u, 0x00050006u, 0x00000012u, 0x00000004u, 0x6d617473u, 0x00000070u,
    0x00030005u, 0x00000014u, 0x00000070u, 0x00040005u, 0x00000025u, 0x64726f57u, 0x00000073u, 0x00040006u,
    0x00000025u, 0x00000000u, 0x00000077u, 0x00040047u, 0x0000000bu, 0x0000000bu, 0x0000001cu, 0x00030047u,
    0x00000012u, 0x00000002u, 0x00050048u, 0x00000012u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u,
    0x00000012u, 0x00000001u, 0x00000023u, 0x00000008u, 0x00050048u, 0x00000012u, 0x00000002u, 0x00000023u,
    0x00000010u, 0x00050048u, 0x00000012u, 0x00000003u, 0x00000023u, 0x00000018u, 0x00050048u, 0x00000012u,
    0x00000004u, 0x00000023u, 0x0000001cu, 0x00040047u, 0x00000024u, 0x00000006u, 0x00000004u, 0x00030047u,
    0x00000025u, 0x00000002u, 0x00050048u, 0x00000025u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u,
    0x00000040u, 0x0000000bu, 0x00000019u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u,
    0x00040015u, 0x00000006u, 0x00000020u, 0x00000000u, 0x00040020u, 0x00000007u, 0x00000007u, 0x00000006u,
    0x00040017u, 0x00000009u, 0x00000006u, 0x00000003u, 0x00040020u, 0x0000000au, 0x00000001u, 0x00000009u,
    0x0004003bu, 0x0000000au, 0x0000000bu, 0x00000001u, 0x0004002bu, 0x00000006u, 0x0000000cu, 0x00000000u,
    0x00040020u, 0x0000000du, 0x00000001u, 0x00000006u, 0x00040017u, 0x00000011u, 0x00000006u, 0x00000002u,
    0x0007001eu, 0x00000012u, 0x00000011u, 0x00000011u, 0x00000011u, 0x00000006u, 0x00000006u, 0x00040020u,
    0x00000013u, 0x00000009u, 0x00000012u, 0x0004003bu, 0x00000013u, 0x00000014u, 0x00000009u, 0x00040015u,
    0x00000015u, 0x00000020u, 0x00000001u, 0x0004002bu, 0x00000015u, 0x00000016u, 0x00000003u, 0x00040020u,
    0x00000017u, 0x00000009u, 0x00000006u, 0x00020014u, 0x0000001au, 0x0004002bu, 0x00000015u, 0x0000001fu,
    0x00000001u, 0x00040020u, 0x00000020u, 0x00000009u, 0x00000011u, 0x00030027u, 0x00000023u, 0x000014e5u,
    0x0003001du, 0x00000024u, 0x00000006u, 0x0003001eu, 0x00000025u, 0x00000024u, 0x00040020u, 0x00000023u,
    0x000014e5u, 0x00000025u, 0x0004002bu, 0x00000015u, 0x00000027u, 0x00000000u, 0x00040020u, 0x0000002du,
    0x000014e5u, 0x00000006u, 0x0004002bu, 0x00000015u, 0x00000031u, 0x00000002u, 0x0004002bu, 0x00000015u,
    0x00000036u, 0x00000004u, 0x0004002bu, 0x00000006u, 0x0000003au, 0x9e3779b1u, 0x0004002bu, 0x00000006u,
    0x0000003eu, 0x00000040u, 0x0004002bu, 0x00000006u, 0x0000003fu, 0x00000001u, 0x0006002cu, 0x00000009u,
    0x00000040u, 0x0000003eu, 0x0000003fu, 0x0000003fu, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u,
    0x00000003u, 0x000200f8u, 0x00000005u, 0x0004003bu, 0x00000007u, 0x00000008u, 0x00000007u, 0x00050041u,
    0x0000000du, 0x0000000eu, 0x0000000bu, 0x0000000cu, 0x0004003du, 0x00000006u, 0x0000000fu, 0x0000000eu,
    0x0003003eu, 0x00000008u, 0x0000000fu, 0x0004003du, 0x00000006u, 0x00000010u, 0x00000008u, 0x00050041u,
    0x00000017u, 0x00000018u, 0x00000014u, 0x00000016u, 0x0004003du, 0x00000006u, 0x00000019u, 0x00000018u,
    0x000500aeu, 0x0000001au, 0x0000001bu, 0x00000010u, 0x00000019u, 0x000300f7u, 0x0000001du, 0x00000000u,
    0x000400fau, 0x0000001bu, 0x0000001cu, 0x0000001du, 0x000200f8u, 0x0000001cu, 0x000100fdu, 0x000200f8u,
    0x0000001du, 0x00050041u, 0x00000020u, 0x00000021u, 0x00000014u, 0x0000001fu, 0x0004003du, 0x00000011u,
    0x00000022u, 0x00000021u, 0x0004007cu, 0x00000023u, 0x00000026u, 0x00000022u, 0x0004003du, 0x00000006u,
    0x00000028u, 0x00000008u, 0x00050041u, 0x00000020u, 0x00000029u, 0x00000014u, 0x00000027u, 0x0004003du,
    0x00000011u, 0x0000002au, 0x00000029u, 0x0004007cu, 0x00000023u, 0x0000002bu, 0x0000002au, 0x0004003du,
    0x00000006u, 0x0000002cu, 0x00000008u, 0x00060041u, 0x0000002du, 0x0000002eu, 0x0000002bu, 0x00000027u,
    0x0000002cu, 0x0006003du, 0x00000006u, 0x0000002fu, 0x0000002eu, 0x00000002u, 0x00000004u, 0x00060041u,
    0x0000002du, 0x00000030u, 0x00000026u, 0x00000027u, 0x00000028u, 0x0005003eu, 0x00000030u, 0x0000002fu,
    0x00000002u, 0x00000004u, 0x00050041u, 0x00000020u, 0x00000032u, 0x00000014u, 0x00000031u, 0x0004003du,
    0x00000011u, 0x00000033u, 0x00000032u, 0x0004007cu, 0x00000023u, 0x00000034u, 0x00000033u, 0x0004003du,
    0x00000006u, 0x00000035u, 0x00000008u, 0x00050041u, 0x00000017u, 0x00000037u, 0x00000014u, 0x00000036u,
    0x0004003du, 0x00000006u, 0x00000038u, 0x00000037u, 0x0004003du, 0x00000006u, 0x00000039u, 0x00000008u,
    0x00050084u, 0x00000006u, 0x0000003bu, 0x00000039u, 0x0000003au, 0x000500c6u, 0x00000006u, 0x0000003cu,
    0x00000038u, 0x0000003bu, 0x00060041u, 0x0000002du, 0x0000003du, 0x00000034u, 0x00000027u, 0x00000035u,
    0x0005003eu, 0x0000003du, 0x0000003cu, 0x00000002u, 0x00000004u, 0x000100fdu, 0x00010038u,
};

struct Push {
    std::uint32_t read_from[2];
    std::uint32_t copy_to[2];
    std::uint32_t write_to[2];
    std::uint32_t count;
    std::uint32_t stamp;
};

std::uint32_t gpu_word(std::uint32_t stamp, std::uint32_t i) { return stamp ^ (i * 2654435761u); }
std::uint32_t cpu_word(std::uint32_t cycle, std::uint32_t i) { return (cycle * 0x9E3779B9u) ^ (i * 0x85EBCA6Bu) ^ 0x5bd1e995u; }

// The guarded ranges the fault handler opens, and how many write faults it took.
std::atomic<std::uintptr_t> g_guard_a{0}, g_guard_c{0};
std::atomic<std::uint64_t> g_faults{0}, g_foreign_faults{0};

LONG CALLBACK on_fault(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD* record = info->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const auto at = static_cast<std::uintptr_t>(record->ExceptionInformation[1]);
    const bool write = record->ExceptionInformation[0] == 1;
    for (const std::uintptr_t base : {g_guard_a.load(), g_guard_c.load()}) {
        if (!base || at < base || at >= base + kSpanBytes) continue;
        if (!write) {
            g_foreign_faults.fetch_add(1);
            return EXCEPTION_CONTINUE_SEARCH;
        }
        DWORD old = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(at & ~(kPage - 1)), kPage, PAGE_READWRITE, &old))
            return EXCEPTION_CONTINUE_SEARCH;
        g_faults.fetch_add(1);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

enum class Kind { private_pages, section_view };
const char* kind_name(Kind kind) { return kind == Kind::private_pages ? "private" : "section-view"; }

// The host range, released at scope exit.
struct Region {
    Kind kind = Kind::private_pages;
    void* address = nullptr;
    HANDLE section = nullptr;
    ~Region() {
        if (!address) return;
        if (kind == Kind::private_pages)
            VirtualFree(address, 0, MEM_RELEASE);
        else
            UnmapViewOfFile(address);
        if (section) CloseHandle(section);
    }
};

using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*,
                                        ULONG);

bool allocate(Region& region, Kind kind) {
    region.kind = kind;
    if (kind == Kind::private_pages) {
        region.address = VirtualAlloc(nullptr, kRegionBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        return region.address != nullptr;
    }
    const HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
    const auto alloc2 = reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(kernelbase, "VirtualAlloc2"));
    const auto map3 = reinterpret_cast<MapViewOfFile3Fn>(GetProcAddress(kernelbase, "MapViewOfFile3"));
    if (!alloc2 || !map3) return false;
    void* placeholder = alloc2(GetCurrentProcess(), nullptr, kRegionBytes, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                               PAGE_NOACCESS, nullptr, 0);
    if (!placeholder) return false;
    region.section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, 0,
                                        DWORD(kRegionBytes), nullptr);
    if (!region.section) {
        VirtualFree(placeholder, 0, MEM_RELEASE);
        return false;
    }
    region.address = map3(region.section, GetCurrentProcess(), placeholder, 0, kRegionBytes, MEM_REPLACE_PLACEHOLDER,
                          PAGE_READWRITE, nullptr, 0);
    if (!region.address) {
        VirtualFree(placeholder, 0, MEM_RELEASE);
        return false;
    }
    return true;
}

struct Objects {
    vktest::Device& vk;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkShaderModule module = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    ~Objects() {
        vk.fn<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle")(vk.device);
        if (fence) vk.fn<PFN_vkDestroyFence>("vkDestroyFence")(vk.device, fence, nullptr);
        if (pool) vk.fn<PFN_vkDestroyCommandPool>("vkDestroyCommandPool")(vk.device, pool, nullptr);
        if (pipeline) vk.fn<PFN_vkDestroyPipeline>("vkDestroyPipeline")(vk.device, pipeline, nullptr);
        if (layout) vk.fn<PFN_vkDestroyPipelineLayout>("vkDestroyPipelineLayout")(vk.device, layout, nullptr);
        if (module) vk.fn<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(vk.device, module, nullptr);
        if (buffer) vk.fn<PFN_vkDestroyBuffer>("vkDestroyBuffer")(vk.device, buffer, nullptr);
        if (memory) vk.fn<PFN_vkFreeMemory>("vkFreeMemory")(vk.device, memory, nullptr);
    }
};

int fail(Kind kind, const char* message) {
    std::fprintf(stderr, "import guard [%s]: %s\n", kind_name(kind), message);
    return 1;
}

int skip(Kind kind, const char* why, VkResult result) {
    std::printf("SKIP vk_import_guard [%s]: %s (VkResult %d)\n", kind_name(kind), why, int(result));
    return kSkip;
}

// The import, as the slot-133 path makes it (d3d12_vulkan_device.cpp, title-placed buffers).
int import_region(Objects& o, Kind kind, void* host) {
    auto& vk = o.vk;
    VkExternalMemoryBufferCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &external};
    info.size = kRegionBytes;
    info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                 VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    VkResult result = vk.fn<PFN_vkCreateBuffer>("vkCreateBuffer")(vk.device, &info, nullptr, &o.buffer);
    if (result != VK_SUCCESS) return skip(kind, "buffer refused", result);
    VkMemoryRequirements requirements{};
    vk.fn<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements")(vk.device, o.buffer, &requirements);
    const auto host_properties = vk.fn<PFN_vkGetMemoryHostPointerPropertiesEXT>("vkGetMemoryHostPointerPropertiesEXT");
    if (!host_properties) return fail(kind, "vkGetMemoryHostPointerPropertiesEXT missing");
    VkMemoryHostPointerPropertiesEXT pointer{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    result = host_properties(vk.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &pointer);
    if (result != VK_SUCCESS) return skip(kind, "host pointer refused", result);
    const std::uint32_t types = pointer.memoryTypeBits & requirements.memoryTypeBits;
    if (!types || requirements.size > kRegionBytes) return skip(kind, "no memory type for the import", VK_SUCCESS);
    VkPhysicalDeviceMemoryProperties memory{};
    vk.instance_fn<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties")(vk.physical, &memory);
    VkImportMemoryHostPointerInfoEXT import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
    import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    import.pHostPointer = host;
    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, &import};
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    // Host-visible and coherent first, then any type both take: the runtime's order.
    for (const VkMemoryPropertyFlags want :
         {VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT),
          VkMemoryPropertyFlags(0)}) {
        for (std::uint32_t i = 0; i < memory.memoryTypeCount && !o.memory; ++i) {
            if (!(types & (1u << i)) || (memory.memoryTypes[i].propertyFlags & want) != want) continue;
            VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &flags};
            allocate.allocationSize = kRegionBytes;
            allocate.memoryTypeIndex = i;
            if (vk.fn<PFN_vkAllocateMemory>("vkAllocateMemory")(vk.device, &allocate, nullptr, &o.memory) != VK_SUCCESS)
                o.memory = VK_NULL_HANDLE;
            else
                std::printf("import guard [%s]: imported %zu MiB as memory type %u (flags 0x%x)\n", kind_name(kind),
                            kRegionBytes >> 20, i, memory.memoryTypes[i].propertyFlags);
        }
        if (o.memory) break;
    }
    if (!o.memory) return skip(kind, "import refused", VK_ERROR_OUT_OF_DEVICE_MEMORY);
    result = vk.fn<PFN_vkBindBufferMemory>("vkBindBufferMemory")(vk.device, o.buffer, o.memory, 0);
    if (result != VK_SUCCESS) return fail(kind, "bind failed");
    return 0;
}

int make_pipeline(Objects& o, Kind kind) {
    auto& vk = o.vk;
    VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    module.codeSize = sizeof kShader;
    module.pCode = kShader;
    if (vk.fn<PFN_vkCreateShaderModule>("vkCreateShaderModule")(vk.device, &module, nullptr, &o.module) != VK_SUCCESS)
        return fail(kind, "shader module");
    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &range;
    if (vk.fn<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(vk.device, &layout, nullptr, &o.layout) != VK_SUCCESS)
        return fail(kind, "pipeline layout");
    VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipeline.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    pipeline.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeline.stage.module = o.module;
    pipeline.stage.pName = "main";
    pipeline.layout = o.layout;
    if (vk.fn<PFN_vkCreateComputePipelines>("vkCreateComputePipelines")(vk.device, VK_NULL_HANDLE, 1, &pipeline, nullptr,
                                                                        &o.pipeline) != VK_SUCCESS)
        return fail(kind, "compute pipeline");
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = vk.family;
    if (vk.fn<PFN_vkCreateCommandPool>("vkCreateCommandPool")(vk.device, &pool, nullptr, &o.pool) != VK_SUCCESS)
        return fail(kind, "command pool");
    VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk.fn<PFN_vkCreateFence>("vkCreateFence")(vk.device, &fence, nullptr, &o.fence) != VK_SUCCESS)
        return fail(kind, "fence");
    return 0;
}

// One dispatch over A -> B and the stamp into C, then a shader-write -> host-read barrier; submitted with a fence and
// waited for. Returns the first VkResult that was not success.
VkResult submit(Objects& o, VkCommandBuffer command, std::uint64_t address, std::uint32_t stamp) {
    auto& vk = o.vk;
    vk.fn<PFN_vkResetCommandBuffer>("vkResetCommandBuffer")(command, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk.fn<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(command, &begin);
    vk.fn<PFN_vkCmdBindPipeline>("vkCmdBindPipeline")(command, VK_PIPELINE_BIND_POINT_COMPUTE, o.pipeline);
    Push push{};
    const auto split = [](std::uint64_t value, std::uint32_t (&out)[2]) {
        out[0] = std::uint32_t(value);
        out[1] = std::uint32_t(value >> 32);
    };
    split(address + kOffsetA, push.read_from);
    split(address + kOffsetB, push.copy_to);
    split(address + kOffsetC, push.write_to);
    push.count = kWords;
    push.stamp = stamp;
    vk.fn<PFN_vkCmdPushConstants>("vkCmdPushConstants")(command, o.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push,
                                                        &push);
    vk.fn<PFN_vkCmdDispatch>("vkCmdDispatch")(command, kWords / 64, 1, 1);
    VkMemoryBarrier to_host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    to_host.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    to_host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vk.fn<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                                            VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &to_host, 0, nullptr, 0,
                                                            nullptr);
    VkResult result = vk.fn<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(command);
    if (result != VK_SUCCESS) return result;
    VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    info.commandBufferCount = 1;
    info.pCommandBuffers = &command;
    result = vk.fn<PFN_vkQueueSubmit>("vkQueueSubmit")(vk.queue, 1, &info, o.fence);
    if (result != VK_SUCCESS) return result;
    result = vk.fn<PFN_vkWaitForFences>("vkWaitForFences")(vk.device, 1, &o.fence, VK_TRUE, kFenceTimeoutNs);
    if (result != VK_SUCCESS) return result;
    result = vk.fn<PFN_vkGetFenceStatus>("vkGetFenceStatus")(vk.device, o.fence);
    if (result != VK_SUCCESS) return result;
    return vk.fn<PFN_vkResetFences>("vkResetFences")(vk.device, 1, &o.fence);
}

bool protect(std::uint8_t* at, DWORD protection, DWORD* error) {
    DWORD old = 0;
    if (VirtualProtect(at, kSpanBytes, protection, &old)) return true;
    *error = GetLastError();
    return false;
}

// B and C after a submission: B must hold `expect` (A as the CPU last wrote it), C the stamp. Returns the mismatches
// and reports the first, saying whether B held the bytes from before the last CPU write (stale).
std::uint32_t check(Kind kind, const char* phase, std::uint32_t cycle, const std::uint32_t* b, const std::uint32_t* c,
                    const std::vector<std::uint32_t>& expect, const std::vector<std::uint32_t>& before,
                    std::uint32_t stamp) {
    std::uint32_t bad = 0;
    for (std::uint32_t i = 0; i < kWords; ++i) {
        const bool b_ok = b[i] == expect[i], c_ok = c[i] == gpu_word(stamp, i);
        if (b_ok && c_ok) continue;
        if (!bad)
            std::fprintf(stderr,
                         "import guard [%s] cycle %u %s: word %u: B 0x%08x, wanted 0x%08x%s; C 0x%08x, wanted 0x%08x\n",
                         kind_name(kind), cycle, phase, i, b[i], expect[i],
                         !b_ok && b[i] == before[i] ? " (stale: the bytes before the CPU write)" : "", c[i],
                         gpu_word(stamp, i));
        ++bad;
    }
    return bad;
}

int run(vktest::Device& vk, Kind kind, std::uint32_t cycles) {
    Region region;
    if (!allocate(region, kind)) {
        std::fprintf(stderr, "import guard [%s]: host allocation failed (Win32 %lu)\n", kind_name(kind), GetLastError());
        return 1;
    }
    if (reinterpret_cast<std::uintptr_t>(region.address) & (vk.host_pointer_alignment - 1))
        return fail(kind, "host range not aligned for import");
    auto* base = static_cast<std::uint8_t*>(region.address);
    std::memset(base, 0, kRegionBytes);
    Objects o{vk};
    if (const int r = import_region(o, kind, region.address)) return r;
    if (const int r = make_pipeline(o, kind)) return r;
    VkBufferDeviceAddressInfo address_info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    address_info.buffer = o.buffer;
    const std::uint64_t address = vk.fn<PFN_vkGetBufferDeviceAddress>("vkGetBufferDeviceAddress")(vk.device, &address_info);
    if (!address) return fail(kind, "no device address");
    VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocate.commandPool = o.pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer command = VK_NULL_HANDLE;
    if (vk.fn<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers")(vk.device, &allocate, &command) != VK_SUCCESS)
        return fail(kind, "command buffer");

    auto* a = reinterpret_cast<volatile std::uint32_t*>(base + kOffsetA);
    const auto* b = reinterpret_cast<const std::uint32_t*>(base + kOffsetB);
    const auto* c = reinterpret_cast<const std::uint32_t*>(base + kOffsetC);
    std::vector<std::uint32_t> expect(kWords), before(kWords);
    for (std::uint32_t i = 0; i < kWords; ++i) a[i] = expect[i] = cpu_word(0, i);

    g_guard_a = reinterpret_cast<std::uintptr_t>(base + kOffsetA);
    g_guard_c = reinterpret_cast<std::uintptr_t>(base + kOffsetC);
    g_faults = 0;
    g_foreign_faults = 0;
    void* handler = AddVectoredExceptionHandler(1, on_fault);
    struct Remove {
        void* h;
        ~Remove() {
            if (h) RemoveVectoredExceptionHandler(h);
            g_guard_a = 0;
            g_guard_c = 0;
        }
    } remove{handler};
    if (!handler) return fail(kind, "AddVectoredExceptionHandler failed");

    std::uint64_t submissions = 0, guarded_submissions = 0, pages_written = 0, mismatches = 0, stale_runs = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (std::uint32_t cycle = 1; cycle <= cycles; ++cycle) {
        // 1. guard A and C
        DWORD error = 0;
        if (!protect(base + kOffsetA, PAGE_READONLY, &error) || !protect(base + kOffsetC, PAGE_READONLY, &error)) {
            std::fprintf(stderr, "import guard [%s] cycle %u: VirtualProtect read-only refused (Win32 %lu)\n",
                         kind_name(kind), cycle, error);
            return 1;
        }
        // 2. submit while guarded
        const std::uint32_t stamp1 = cycle * 2u + 1u;
        VkResult result = submit(o, command, address, stamp1);
        ++submissions;
        ++guarded_submissions;
        if (result != VK_SUCCESS) {
            std::fprintf(stderr, "import guard [%s] cycle %u: submission with guarded pages: VkResult %d%s\n",
                         kind_name(kind), cycle, int(result), result == VK_ERROR_DEVICE_LOST ? " (device lost)" : "");
            return 1;
        }
        if (const std::uint32_t bad = check(kind, "guarded", cycle, b, c, expect, expect, stamp1)) {
            mismatches += bad;
            ++stale_runs;
        }
        // 3. the CPU writes some of A's pages, as the title would; each first write to a page faults and opens it
        before = expect;
        const std::uint64_t faults_before = g_faults.load();
        std::uint32_t written = 0;
        for (std::uint32_t page = 0; page < kPagesPerSpan; ++page) {
            if ((page + cycle) % 3 != 0) continue;  // about a third of the pages a cycle, a different third each time
            ++written;
            const std::uint32_t first = page * std::uint32_t(kPage / 4);
            for (std::uint32_t i = first; i < first + kPage / 4; i += 7) a[i] = expect[i] = cpu_word(cycle, i);
        }
        pages_written += written;
        if (g_faults.load() - faults_before != written) {
            std::fprintf(stderr, "import guard [%s] cycle %u: %llu write faults for %u written pages (guard not active?)\n",
                         kind_name(kind), cycle, static_cast<unsigned long long>(g_faults.load() - faults_before), written);
            return 1;
        }
        // 4. unguard the rest
        if (!protect(base + kOffsetA, PAGE_READWRITE, &error) || !protect(base + kOffsetC, PAGE_READWRITE, &error)) {
            std::fprintf(stderr, "import guard [%s] cycle %u: VirtualProtect read-write refused (Win32 %lu)\n",
                         kind_name(kind), cycle, error);
            return 1;
        }
        // 5. submit again: the GPU must read the new bytes
        const std::uint32_t stamp2 = cycle * 2u + 2u;
        result = submit(o, command, address, stamp2);
        ++submissions;
        if (result != VK_SUCCESS) {
            std::fprintf(stderr, "import guard [%s] cycle %u: submission after the writes: VkResult %d%s\n",
                         kind_name(kind), cycle, int(result), result == VK_ERROR_DEVICE_LOST ? " (device lost)" : "");
            return 1;
        }
        if (const std::uint32_t bad = check(kind, "after writes", cycle, b, c, expect, before, stamp2)) {
            mismatches += bad;
            ++stale_runs;
        }
        if (mismatches) break;
    }
    const VkResult idle = vk.fn<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle")(vk.device);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("import guard [%s]: %u cycles, %llu submissions (%llu with pages read-only), %llu pages written by the "
                "CPU through write faults (%llu faults), %llu foreign faults, %llu mismatched words in %llu checks, "
                "device idle VkResult %d, %.2f s\n",
                kind_name(kind), cycles, static_cast<unsigned long long>(submissions),
                static_cast<unsigned long long>(guarded_submissions), static_cast<unsigned long long>(pages_written),
                static_cast<unsigned long long>(g_faults.load()), static_cast<unsigned long long>(g_foreign_faults.load()),
                static_cast<unsigned long long>(mismatches), static_cast<unsigned long long>(stale_runs), int(idle),
                seconds);
    if (idle != VK_SUCCESS) return fail(kind, "device not idle at the end");
    if (mismatches) return fail(kind, "the GPU read or wrote the wrong bytes");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::uint32_t cycles = 2000;
    if (argc > 1) cycles = std::uint32_t(std::strtoul(argv[1], nullptr, 10));
    const char* which = argc > 2 ? argv[2] : "both";
    if (!cycles || (std::strcmp(which, "both") && std::strcmp(which, "private") && std::strcmp(which, "section"))) {
        std::fprintf(stderr, "usage: vk_import_guard_test [cycles] [private|section|both]\n");
        return 1;
    }
    vktest::Device vk;
    vk.request_buffer_device_address = true;
    const auto status = vk.initialize();
    if (status == vktest::DeviceStatus::unavailable) {
        std::printf("SKIP vk_import_guard: no Vulkan device\n");
        return kSkip;
    }
    if (status != vktest::DeviceStatus::ready) return 1;
    if (!vk.host_pointer_alignment || !vk.buffer_device_address) {
        std::printf("SKIP vk_import_guard: VK_EXT_external_memory_host or bufferDeviceAddress is not available\n");
        return kSkip;
    }
    int result = 0;
    for (const Kind kind : {Kind::private_pages, Kind::section_view}) {
        if (std::strcmp(which, "both") && std::strcmp(which, kind == Kind::private_pages ? "private" : "section")) continue;
        const int r = run(vk, kind, cycles);
        if (r == 1) return 1;
        if (r == kSkip && !result) result = kSkip;
    }
    if (vk.validation_errors()) {
        std::fprintf(stderr, "%u validation errors\n", vk.validation_errors());
        return 1;
    }
    if (result == 0) std::printf("import guard: pass\n");
    return result;
}
