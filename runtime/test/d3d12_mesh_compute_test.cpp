// A mesh pipeline run as compute (a device without VK_EXT_mesh_shader, 128-byte push constants), through the Xbox-ABI
// proxy over the Vulkan device, and where its scratch lies.
//
// test/glsl/mc_window.comp, written by hand to the --mesh-compute --pc-tail-ubo contract, writes one slot per
// workgroup at the output address in the set-1 tail block; mc_window.vert draws the slots; mc_window.frag writes what
// arrived to two UINT targets. Two DispatchMesh(2, 1, 1) calls share the scratch, so the second must not show the
// first's words. Target 0: the draw's first root constant, the group number and a marker. Target 1: output address
// minus arena base, which is inside the arena's size by default and outside it with LEONIDA_MESH_SCRATCH_LOCAL=1
// (--local), where the scratch has a device-local buffer of its own.
// Set LEONIDA_VK_VALIDATION=1 to run under VK_LAYER_KHRONOS_validation. No game data.
#include "shader_fixture_path.h"
#include "test_temp_dir.h"
#include "vk_test_device.h"
#include "d3d12_test_shaders.h"
#include "d3d12_pipeline_stream.h"
#include "../shims/d3d12_com.h"
#include "../shims/d3d12_xs_device.h"
#include "../src/shader_library.h"

#include <array>
#include <cstdlib>
#include <cstring>
#include <fstream>

#if !defined(LEONIDA_TEST_MC_CS_SPV) || !defined(LEONIDA_TEST_MC_VS_SPV) || !defined(LEONIDA_TEST_MC_PS_SPV)
#error "LEONIDA_TEST_MC_CS_SPV, LEONIDA_TEST_MC_VS_SPV and LEONIDA_TEST_MC_PS_SPV must name the compiled test shaders"
#endif

#define EXPECT(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

using namespace d3d12test;
using XboxHeapHandleFn = std::uint64_t(WINAPI*)(void* heap);  // heap slot 9: CPU handle in RAX

int main(int argc, char** argv) {
    const bool local = argc == 2 && std::strcmp(argv[1], "--local") == 0;
    constexpr std::uint64_t arena_bytes = 64ull << 20;
    _putenv_s("LEONIDA_ARENA_MB", "64");
    _putenv_s("LEONIDA_MESH_SCRATCH_MB", "8");
    _putenv_s("LEONIDA_MESH_SCRATCH_LOCAL", local ? "1" : "");
    _putenv_s("LEONIDA_MESH_AS_COMPUTE", "");

    vktest::Device d;
    d.request_buffer_device_address = true;
    const auto device_status = d.initialize();
    if (device_status == vktest::DeviceStatus::unavailable) {
        std::fprintf(stderr, "SKIP: no usable Vulkan 1.3 device\n");
        return 77;
    }
    EXPECT(device_status == vktest::DeviceStatus::ready);
    if (!d.buffer_device_address || !d.enabled.shaderInt64) {
        std::fprintf(stderr, "SKIP: no bufferDeviceAddress with shaderInt64\n");
        return 77;
    }

    const auto ms_program = fssm_program({0x4d530031, 0xbf810000});
    const auto ps_program = fssm_program({0x50530031, 0xbf810000});
    auto ms_container = shader_container(ms_program);
    ms_container[36 + 8 + 2] = 13;  // the DXIL mesh shader kind, as the game's mesh containers carry
    const auto ps_container = shader_container(ps_program);
    const testfiles::ScratchDir scratch("leonida_mesh_compute_test");
    const auto& library = scratch.path();
    EXPECT(testfiles::copy_file(vktest::shader_fixture_path(LEONIDA_TEST_MC_CS_SPV), library / "ms_mc_window.spv"));
    EXPECT(testfiles::copy_file(vktest::shader_fixture_path(LEONIDA_TEST_MC_VS_SPV),
                                library / "ms_mc_window.mesh_vs.spv"));
    EXPECT(testfiles::copy_file(vktest::shader_fixture_path(LEONIDA_TEST_MC_PS_SPV), library / "ps_mc_window.spv"));
    {
        std::ofstream index(library / "index.json", std::ios::binary);
        index << "{\"ms_mc_window\": {\"stage\": \"ms\", \"fssm_sha256\": \"" << leonida::sha256_hex(ms_program)
              << "\", \"bindings\": [], \"push_constant_bytes\": 128, \"local_size\": [32, 1, 1], "
                 "\"root_window\": {\"sgpr\": 16, \"dword\": 8}, \"max_vertices\": 3, \"max_primitives\": 1, "
                 "\"mesh_compute\": {\"slot_bytes\": 176, \"vertex_stride\": 48, \"primitives\": 16, "
                 "\"pc_tail_address_dwords\": [4, 5]}},\n"
                 " \"ps_mc_window\": {\"stage\": \"ps\", \"fssm_sha256\": \"" << leonida::sha256_hex(ps_program)
              << "\", \"bindings\": [], \"push_constant_bytes\": 128, \"outputs\": [0, 1]}}";
    }

    constexpr UINT draws = 2, groups = 2, width = draws * groups;
    constexpr UINT pixel_bytes = 16;  // R32G32B32A32_UINT
    constexpr UINT constants[draws] = {0xA0, 0xB0};
    std::array<std::array<std::uint32_t, 4>, width> words{}, where{};
    {
        rt::d3d12::VulkanDeviceInfo info{};
        info.get_instance_proc = d.instance_proc;
        info.instance = d.instance;
        info.physical = d.physical;
        info.device = d.device;
        info.queue = d.queue;
        info.queue_family = d.family;
        info.buffer_device_address = true;
        info.subgroup = d.subgroup;
        info.shader_dir = library.string();
        info.mesh_shader = false;           // mesh pipelines run as compute
        info.max_push_constants_size = 128;  // Vulkan's minimum: the tail goes in the set-1 block, on any card
        info.push_constants_need_fallback = true;
        ID3D12Device* inner = nullptr;
        EXPECT(SUCCEEDED(rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(&inner))));
        Ref<ID3D12Device> device;
        EXPECT(SUCCEEDED(rt::d3d12_xs::create_device_proxy(inner, __uuidof(ID3D12Device),
                                                           reinterpret_cast<void**>(&device.p), /*console_lists=*/false)));
        rt::d3d12::set_device_outer(inner, device.p);

        D3D12_ROOT_PARAMETER constant{};
        constant.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        constant.Constants = {0, 0, 1};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC root_desc{};
        root_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        root_desc.Desc_1_0 = {1, &constant, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        const auto blob = serialize_root_signature(root_desc);
        Ref<ID3D12RootSignature> root;
        EXPECT(!blob.empty() &&
               SUCCEEDED(device->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(&root.p))));

        D3D12_RASTERIZER_DESC raster{};
        raster.FillMode = D3D12_FILL_MODE_SOLID;
        raster.CullMode = D3D12_CULL_MODE_NONE;
        raster.DepthClipEnable = TRUE;
        Stream stream;
        stream.add(RootSubobject{.inner = root.p})
              .add(MsSubobject{.inner = {ms_container.data(), ms_container.size()}})
              .add(PsSubobject{.inner = {ps_container.data(), ps_container.size()}})
              .add(RasterizerSubobject{.inner = raster})
              .add(TargetsSubobject{.inner = rt_formats(2, DXGI_FORMAT_R32G32B32A32_UINT)});
        Ref<ID3D12PipelineState> pso;
        EXPECT(SUCCEEDED(create(device.p, stream, pso)));

        const D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_HEAP_PROPERTIES readback_heap{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC rt_desc{};
        rt_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rt_desc.Width = width;
        rt_desc.Height = 1;
        rt_desc.DepthOrArraySize = 1;
        rt_desc.MipLevels = 1;
        rt_desc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
        rt_desc.SampleDesc.Count = 1;
        rt_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        std::array<Ref<ID3D12Resource>, 2> targets;
        std::array<Ref<ID3D12DescriptorHeap>, 2> rtv_heaps;
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2> rtvs{};
        const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
                                                  0};
        for (std::size_t t = 0; t < targets.size(); ++t) {
            EXPECT(SUCCEEDED(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &rt_desc,
                                                             D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                             IID_PPV_ARGS(&targets[t].p))));
            EXPECT(SUCCEEDED(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtv_heaps[t].p))));
            rtvs[t] = {SIZE_T(reinterpret_cast<XboxHeapHandleFn>(slot(rtv_heaps[t].p, 9))(rtv_heaps[t].p))};
            device->CreateRenderTargetView(targets[t].p, nullptr, rtvs[t]);
        }
        Ref<ID3D12Resource> readback;
        const auto readback_desc = buffer_desc(1024);
        EXPECT(SUCCEEDED(device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &readback_desc,
                                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                         IID_PPV_ARGS(&readback.p))));

        D3D12_COMMAND_QUEUE_DESC queue_desc{};
        Ref<ID3D12CommandQueue> queue;
        Ref<ID3D12CommandAllocator> allocator;
        Ref<ID3D12GraphicsCommandList> list;
        Ref<ID3D12GraphicsCommandList6> list6;  // DispatchMesh
        Ref<ID3D12Fence> fence;
        EXPECT(SUCCEEDED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue.p))));
        EXPECT(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator.p))));
        EXPECT(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.p, pso.p,
                                                   IID_PPV_ARGS(&list.p))));
        EXPECT(SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&list6.p))));
        EXPECT(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence.p))));

        const FLOAT seven[4] = {7, 7, 7, 7};  // a pixel no draw reached reads 7s
        for (const auto& rtv : rtvs) list->ClearRenderTargetView(rtv, seven, 0, nullptr);
        list->OMSetRenderTargets(2, rtvs.data(), FALSE, nullptr);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_RECT scissor{0, 0, LONG(width), 1};
        list->RSSetScissorRects(1, &scissor);
        list->SetGraphicsRootSignature(root.p);
        for (UINT draw = 0; draw < draws; ++draw) {
            const D3D12_VIEWPORT viewport{float(draw * groups), 0, float(groups), 1, 0, 1};
            list->RSSetViewports(1, &viewport);
            list->SetGraphicsRoot32BitConstant(0, constants[draw], 0);
            list6->DispatchMesh(groups, 1, 1);
        }
        for (std::size_t t = 0; t < targets.size(); ++t) {
            const auto to_copy = transition(targets[t].p, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->ResourceBarrier(1, &to_copy);
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = readback.p;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint = {512 * t, {DXGI_FORMAT_R32G32B32A32_UINT, width, 1, 1, 256}};
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = targets[t].p;
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        EXPECT(list->Close() == S_OK);

        ID3D12CommandList* lists[] = {list.p};
        queue->ExecuteCommandLists(1, lists);
        EXPECT(rt::d3d12::last_execute_result(queue.p) == leonida::ReplayResult::success);
        EXPECT(SUCCEEDED(queue->Signal(fence.p, 1)));
        EXPECT(SUCCEEDED(fence->SetEventOnCompletion(1, nullptr)));
        void* mapped = nullptr;
        EXPECT(SUCCEEDED(readback->Map(0, nullptr, &mapped)));
        const auto* bytes = static_cast<const std::uint8_t*>(mapped);
        for (UINT pixel = 0; pixel < width; ++pixel) {
            std::memcpy(words[pixel].data(), bytes + pixel * pixel_bytes, pixel_bytes);
            std::memcpy(where[pixel].data(), bytes + 512 + pixel * pixel_bytes, pixel_bytes);
        }
        readback->Unmap(0, nullptr);

        pso.reset();
        root.reset();
        for (auto& t : targets) t.reset();
        for (auto& h : rtv_heaps) h.reset();
        readback.reset();
        list6.reset();
        list.reset();
        allocator.reset();
        queue.reset();
        fence.reset();
        EXPECT(rt::d3d12_xs::device_proxy_ref_count(device.p) == 1);
    }

    unsigned mismatches = 0;
    for (UINT pixel = 0; pixel < width; ++pixel) {
        const std::array<std::uint32_t, 4> want{constants[pixel / groups], pixel % groups, 0x4d43u, 0u};
        const std::uint64_t away = where[pixel][0] | std::uint64_t(where[pixel][1]) << 32;
        const bool in_arena = away < arena_bytes;
        if (words[pixel] == want && in_arena == !local && where[pixel] == where[0]) continue;
        ++mismatches;
        std::fprintf(stderr, "pixel %u: got %08x %08x %08x %08x want %08x %08x %08x %08x; output %llx from the arena "
                             "base, want %s it\n",
                     pixel, words[pixel][0], words[pixel][1], words[pixel][2], words[pixel][3], want[0], want[1],
                     want[2], want[3], static_cast<unsigned long long>(away), local ? "outside" : "inside");
    }
    EXPECT(!mismatches);
    if (d.validation_errors()) {
        std::fprintf(stderr, "%u validation errors\n", d.validation_errors());
        return 1;
    }
    std::printf("mesh pass as compute: %u dispatches of %u groups drawn as written, scratch %s\n", draws, groups,
                local ? "in its own buffer" : "in the arena");
    return 0;
}
