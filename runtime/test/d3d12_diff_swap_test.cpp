// LEONIDA_DIFF_SWAP (shims/d3d12_diff_exec.h) through the D3D12 layer on a GPU: one library compute program, held by a
// main pack and by another pack whose module stores a different value. A direct and an indirect dispatch of it are
// submitted over and over; both must store the main module's value, then the other's, then the main one's again, and
// never anything else. Self-contained: two authored modules. With LEONIDA_VK_VALIDATION=1 it fails at device teardown:
// the 128-byte push-constant path leaves two set layouts, a pool and a set (not this test's subject).
#include "vk_test_device.h"
#include "d3d12_test_shaders.h"
#include "shader_fixture_path.h"
#include "test_temp_dir.h"
#include "../shims/d3d12_com.h"
#include "../src/shader_library.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

using namespace d3d12test;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

namespace {
bool write_pack(const std::filesystem::path& dir, const std::vector<std::uint8_t>& program, const char* fixture) {
    std::error_code ec;
    std::filesystem::create_directories(dir / "library", ec);
    if (ec || !testfiles::copy_file(vktest::shader_fixture_path(fixture), dir / "library" / "swap.spv")) return false;
    std::ofstream root(dir / "index.json", std::ios::binary);
    root << "{}";
    std::ofstream index(dir / "library" / "index.json", std::ios::binary);
    index << "{\"swap\":{\"stage\":\"cs\",\"fssm_sha256\":\"" << leonida::sha256_hex(program)
          << "\",\"bindings\":[],\"push_constant_bytes\":128,\"pc_tail\":{\"set\":1,\"binding\":0,\"bytes\":16},"
             "\"local_size\":[1,1,1],\"uses_code_base\":false,\"wave64\":false}}";
    return root.good() && index.good();
}

int run(ID3D12Device* dev, const std::vector<std::uint8_t>& container) {
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    root_desc.Desc_1_0 = {1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const auto bytes = serialize_root_signature(root_desc);
    CHECK(!bytes.empty());
    Ref<ID3D12RootSignature> root;
    CHECK(SUCCEEDED(dev->CreateRootSignature(0, bytes.data(), bytes.size(), IID_PPV_ARGS(&root.p))));
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root.p;
    desc.CS = {container.data(), container.size()};
    Ref<ID3D12PipelineState> pso;
    CHECK(SUCCEEDED(dev->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso.p))));

    D3D12_INDIRECT_ARGUMENT_DESC argument{};
    argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    const D3D12_COMMAND_SIGNATURE_DESC signature_desc{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &argument, 0};
    Ref<ID3D12CommandSignature> signature;
    CHECK(SUCCEEDED(dev->CreateCommandSignature(&signature_desc, nullptr, IID_PPV_ARGS(&signature.p))));

    using Words = std::array<UINT, 2>;  // [0] by the direct dispatch, [1] by the indirect one
    const auto buffer = [&](Ref<ID3D12Resource>& dst, D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES state,
                            D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
        const D3D12_HEAP_PROPERTIES heap{type};
        const auto resource = buffer_desc(size, flags);
        return SUCCEEDED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &resource, state, nullptr,
                                                      IID_PPV_ARGS(&dst.p)));
    };
    Ref<ID3D12Resource> zeros, arguments, gpu_arguments, result, readback;
    CHECK(buffer(zeros, D3D12_HEAP_TYPE_UPLOAD, sizeof(Words), D3D12_RESOURCE_STATE_GENERIC_READ));
    CHECK(buffer(arguments, D3D12_HEAP_TYPE_UPLOAD, sizeof(D3D12_DISPATCH_ARGUMENTS), D3D12_RESOURCE_STATE_GENERIC_READ));
    CHECK(buffer(gpu_arguments, D3D12_HEAP_TYPE_DEFAULT, sizeof(D3D12_DISPATCH_ARGUMENTS), D3D12_RESOURCE_STATE_COMMON));
    CHECK(buffer(result, D3D12_HEAP_TYPE_DEFAULT, sizeof(Words), D3D12_RESOURCE_STATE_COMMON,
                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    CHECK(buffer(readback, D3D12_HEAP_TYPE_READBACK, sizeof(Words), D3D12_RESOURCE_STATE_COPY_DEST));
    const D3D12_RANGE none{0, 0}, all{0, sizeof(Words)};
    void* mapped = nullptr;
    CHECK(SUCCEEDED(zeros->Map(0, &none, &mapped)) && mapped);
    std::memset(mapped, 0, sizeof(Words));
    zeros->Unmap(0, &all);
    CHECK(SUCCEEDED(arguments->Map(0, &none, &mapped)) && mapped);
    const D3D12_DISPATCH_ARGUMENTS one{1, 1, 1};
    std::memcpy(mapped, &one, sizeof(one));
    arguments->Unmap(0, nullptr);

    constexpr auto type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    const D3D12_COMMAND_QUEUE_DESC queue_desc{type};
    Ref<ID3D12CommandQueue> queue;
    Ref<ID3D12CommandAllocator> allocator;
    Ref<ID3D12GraphicsCommandList> list;
    Ref<ID3D12Fence> fence;
    CHECK(SUCCEEDED(dev->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue.p))));
    CHECK(SUCCEEDED(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator.p))));
    CHECK(SUCCEEDED(dev->CreateCommandList(0, type, allocator.p, nullptr, IID_PPV_ARGS(&list.p))));
    CHECK(SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence.p))));

    // What has been seen: 1 the main module's value, 2 it and then the other's, 3 those and then the main one's again.
    int direct_stage = 0, indirect_stage = 0;
    const auto advance = [](int& stage, UINT value) {
        if ((stage == 0 && value == 1) || (stage == 1 && value == 2) || (stage == 2 && value == 1)) ++stage;
    };
    const ULONGLONG end = GetTickCount64() + 30000;
    UINT64 ticket = 0;
    unsigned rounds = 0;
    while ((direct_stage < 3 || indirect_stage < 3) && GetTickCount64() < end) {
        if (rounds) {
            CHECK(SUCCEEDED(allocator->Reset()));
            CHECK(SUCCEEDED(list->Reset(allocator.p, nullptr)));
        }
        const auto to_zero = transition(result.p, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1, &to_zero);
        list->CopyBufferRegion(result.p, 0, zeros.p, 0, sizeof(Words));
        const auto to_write = transition(result.p, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &to_write);
        list->SetComputeRootSignature(root.p);
        list->SetPipelineState(pso.p);
        const auto va = result->GetGPUVirtualAddress();
        CHECK(va != 0);
        list->SetComputeRootUnorderedAccessView(0, va);
        list->Dispatch(1, 1, 1);
        list->SetComputeRootUnorderedAccessView(0, va + sizeof(UINT));
        // Every other round the arguments are read from a default-heap buffer the GPU filled, else from the upload one.
        const bool from_gpu = rounds & 1;
        if (from_gpu) {
            const auto fill = transition(gpu_arguments.p, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            list->ResourceBarrier(1, &fill);
            list->CopyBufferRegion(gpu_arguments.p, 0, arguments.p, 0, sizeof(D3D12_DISPATCH_ARGUMENTS));
            const auto use = transition(gpu_arguments.p, D3D12_RESOURCE_STATE_COPY_DEST,
                                        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
            list->ResourceBarrier(1, &use);
        }
        list->ExecuteIndirect(signature.p, 1, from_gpu ? gpu_arguments.p : arguments.p, 0, nullptr, 0);
        if (from_gpu) {
            const auto done = transition(gpu_arguments.p, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                                         D3D12_RESOURCE_STATE_COMMON);
            list->ResourceBarrier(1, &done);
        }
        const auto to_read = transition(result.p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &to_read);
        list->CopyBufferRegion(readback.p, 0, result.p, 0, sizeof(Words));
        const auto back = transition(result.p, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1, &back);
        CHECK(SUCCEEDED(list->Close()));
        ID3D12CommandList* lists[] = {list.p};
        queue->ExecuteCommandLists(1, lists);
        CHECK(rt::d3d12::last_execute_result(queue.p) == leonida::ReplayResult::success);
        CHECK(SUCCEEDED(queue->Signal(fence.p, ++ticket)));
        CHECK(SUCCEEDED(fence->SetEventOnCompletion(ticket, nullptr)));
        CHECK(SUCCEEDED(readback->Map(0, &all, &mapped)) && mapped);
        Words got{};
        std::memcpy(got.data(), mapped, sizeof(got));
        readback->Unmap(0, &none);
        if (got[0] < 1 || got[0] > 2 || got[1] < 1 || got[1] > 2) {
            std::fprintf(stderr, "diff swap: round %u read (%u, %u)\n", rounds, got[0], got[1]);
            return 1;
        }
        advance(direct_stage, got[0]);
        advance(indirect_stage, got[1]);
        ++rounds;
        Sleep(50);
    }
    if (direct_stage < 3 || indirect_stage < 3) {
        std::fprintf(stderr, "diff swap: after %u rounds the direct dispatch reached stage %d and the indirect one %d\n",
                     rounds, direct_stage, indirect_stage);
        return 1;
    }
    std::printf("diff swap: main, other and main again, direct and indirect, in %u rounds\n", rounds);
    return 0;
}
}  // namespace

int main() {
    const testfiles::ScratchDir scratch("leonida_diff_swap_test");
    const auto program = fssm_program({0x53574150u, 0x10203040u});
    const auto container = shader_container(program);
    const auto main_pack = scratch.path() / "main", other_pack = scratch.path() / "other";
    CHECK(write_pack(main_pack, program, LEONIDA_TEST_SWAP_ONE_SPV));
    CHECK(write_pack(other_pack, program, LEONIDA_TEST_SWAP_TWO_SPV));
    CHECK(SetEnvironmentVariableA("LEONIDA_DIFF_PACK", other_pack.string().c_str()));
    CHECK(SetEnvironmentVariableA("LEONIDA_DIFF_SWAP", "2"));
    CHECK(SetEnvironmentVariableW(L"LEONIDA_PIPELINE_CACHE_DIR", (scratch.path() / "cache").c_str()));
    {
        vktest::Device vk;
        vk.request_buffer_device_address = true;
        const auto status = vk.initialize();
        if (status == vktest::DeviceStatus::unavailable) return 77;
        CHECK(status == vktest::DeviceStatus::ready);
        if (!vk.buffer_device_address) {
            std::puts("SKIP: requires bufferDeviceAddress");
            return 77;
        }
        rt::d3d12::VulkanDeviceInfo info{};
        info.get_instance_proc = vk.instance_proc;
        info.instance = vk.instance;
        info.physical = vk.physical;
        info.device = vk.device;
        info.queue = vk.queue;
        info.queue_family = vk.family;
        info.buffer_device_address = vk.buffer_device_address;
        info.pipeline_cache_control = vk.pipeline_cache_control_enabled();
        info.subgroup = vk.subgroup;
        info.shader_dir = main_pack.string();
        info.max_push_constants_size = 128;  // the modules read the set-1 tail block, on any card
        info.push_constants_need_fallback = true;
        // With LEONIDA_COMPUTE_INPUTS=swap set by hand, the compute input probe logs both dispatches (it needs this).
        info.device_fault_diagnostics = GetEnvironmentVariableA("LEONIDA_COMPUTE_INPUTS", nullptr, 0) != 0;
        Ref<ID3D12Device> dev;
        CHECK(SUCCEEDED(rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(&dev.p))));
        CHECK(run(dev.p, container) == 0);
    }
    CHECK(vktest::validation_error_count() == 0);  // includes device teardown
    return 0;
}
