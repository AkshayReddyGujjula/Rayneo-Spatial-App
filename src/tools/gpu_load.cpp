// Keeps the graphics chip busy the way a speech or image model does: jobs of a
// chosen length on the compute engine (D3D12 compute queue), with pauses in
// between. Used to test how the renderer copes when another app shares the chip
// (docs/performance/shared-gpu.md). Not a test and never shipped.
//   gpu_load [--queue compute|3d] [--ms 50] [--period 135] [--dispatches 40] [--seconds 20]
#define NOMINMAX
#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace {

constexpr char kShader[] = R"(
RWStructuredBuffer<float> data : register(u0);
cbuffer Args : register(b0) { uint rounds; }
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    float v = data[id.x];
    for (uint i = 0; i < rounds; ++i) v = mad(v, 0.999f, sin(v) * 0.001f);
    data[id.x] = v;
})";

double now_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

int fail(const char* what, HRESULT hr) {
    std::printf("gpu_load: %s failed (0x%08lx)\n", what, static_cast<unsigned long>(hr));
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    bool compute = true;
    double job_ms = 50.0;
    double period_ms = 135.0;
    double seconds = 20.0;
    UINT dispatches = 40;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--queue")) compute = std::strcmp(argv[i + 1], "3d") != 0;
        if (!std::strcmp(argv[i], "--ms")) job_ms = std::atof(argv[i + 1]);
        if (!std::strcmp(argv[i], "--period")) period_ms = std::atof(argv[i + 1]);
        if (!std::strcmp(argv[i], "--seconds")) seconds = std::atof(argv[i + 1]);
        if (!std::strcmp(argv[i], "--dispatches")) dispatches = std::max(1, std::atoi(argv[i + 1]));
    }
    ComPtr<ID3D12Device> device;
    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
    if (FAILED(hr)) return fail("device", hr);
    const auto type = compute ? D3D12_COMMAND_LIST_TYPE_COMPUTE : D3D12_COMMAND_LIST_TYPE_DIRECT;
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = type;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(hr = device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
        FAILED(hr = device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator))) ||
        FAILED(hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return fail("queue", hr);
    }
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.Num32BitValues = 1;
    D3D12_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.NumParameters = 2;
    root_desc.pParameters = params;
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> errors;
    ComPtr<ID3D12RootSignature> root;
    if (FAILED(hr = D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                IID_PPV_ARGS(&root)))) {
        return fail("root signature", hr);
    }
    ComPtr<ID3DBlob> code;
    if (FAILED(hr = D3DCompile(kShader, sizeof(kShader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0,
                               &code, &errors))) {
        return fail("shader", hr);
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc{};
    pipeline_desc.pRootSignature = root.Get();
    pipeline_desc.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    ComPtr<ID3D12PipelineState> pipeline;
    if (FAILED(hr = device->CreateComputePipelineState(&pipeline_desc, IID_PPV_ARGS(&pipeline)))) {
        return fail("pipeline", hr);
    }
    constexpr UINT kGroups = 4096;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = kGroups * 64ull * sizeof(float);
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buffer_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer_desc,
                                                    D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                    IID_PPV_ARGS(&buffer))) ||
        FAILED(hr = device->CreateCommandList(0, type, allocator.Get(), pipeline.Get(), IID_PPV_ARGS(&list)))) {
        return fail("buffer", hr);
    }
    list->Close();
    const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 ticket = 0;
    const auto run_job = [&](UINT rounds) {
        allocator->Reset();
        list->Reset(allocator.Get(), pipeline.Get());
        list->SetComputeRootSignature(root.Get());
        list->SetComputeRootUnorderedAccessView(0, buffer->GetGPUVirtualAddress());
        list->SetComputeRoot32BitConstant(1, rounds, 0);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = buffer.Get();
        for (UINT i = 0; i < dispatches; ++i) {
            list->Dispatch(kGroups, 1, 1);
            list->ResourceBarrier(1, &barrier);
        }
        list->Close();
        ID3D12CommandList* lists[] = {list.Get()};
        const double before = now_ms();
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence.Get(), ++ticket);
        fence->SetEventOnCompletion(ticket, done);
        WaitForSingleObject(done, 5000);
        return now_ms() - before;
    };
    // Find the work that takes job_ms on this chip.
    double rounds = 16.0;
    for (int i = 0; i < 12; ++i) {
        const double took = std::max(0.05, run_job(static_cast<UINT>(rounds)));
        rounds = std::clamp(rounds * std::clamp(job_ms / took, 0.25, 4.0), 1.0, 1e6);
    }
    const double start = now_ms();
    double busy = 0.0;
    double longest = 0.0;
    int jobs = 0;
    while (now_ms() - start < seconds * 1000.0) {
        const double began = now_ms();
        const double took = run_job(static_cast<UINT>(rounds));
        busy += took;
        longest = std::max(longest, took);
        ++jobs;
        const double left = period_ms - (now_ms() - began);
        if (left > 0.0) Sleep(static_cast<DWORD>(left));
    }
    const double total = now_ms() - start;
    std::printf("gpu_load: %s queue, %d jobs, mean %.1f ms, longest %.1f ms, busy %.0f%%\n",
                compute ? "compute" : "3d", jobs, busy / std::max(1, jobs), longest, 100.0 * busy / total);
    CloseHandle(done);
    return device->GetDeviceRemovedReason() == S_OK ? 0 : 1;
}
