// Use the plug-in implementation directly. No test hooks in the exported API.
#include "../WoWDx12Buffers.cpp"
#include <d3d12sdklayers.h>
#include <memory>

#define REQUIRE(condition)                                                                                             \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(condition))                                                                                              \
        {                                                                                                              \
            fprintf(stderr, "Line %d: %s failed (%s, 0x%08lX)\n", __LINE__, #condition,                                \
                    issue.load() ? issue.load() : "no allocator error", DWORD(issueHr));                               \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (false)

int main(int argc, char** argv)
{
    OptiPluginApi previous {};
    previous.version = 3;
    previous.size = offsetof(OptiPluginApi, RegisterD3D12Resources);
    previous.RegisterD3D12Resources = [](OptiPlugin*, const OptiD3D12Callbacks*) { return true; };
    REQUIRE(!OPTI_API_HAS(&previous, RegisterD3D12Resources));
    auto table = callbacks;
    REQUIRE(OptiD3D12ValidCallbacks(&table));
    --table.size;
    REQUIRE(!OptiD3D12ValidCallbacks(&table));
    table = callbacks;
    ++table.version;
    REQUIRE(!OptiD3D12ValidCallbacks(&table));
    puts("SDK: v3 prefix and callback size/version passed");

    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
        debug->EnableDebugLayer();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter3> gpu;
    REQUIRE(CreateDXGIFactory1(IID_PPV_ARGS(&factory)) == S_OK);
    if (argc == 2 && !strcmp(argv[1], "--warp"))
        REQUIRE(factory->EnumWarpAdapter(IID_PPV_ARGS(&gpu)) == S_OK);
    else
    {
        ComPtr<IDXGIAdapter1> primary;
        REQUIRE(argc == 1 && factory->EnumAdapters1(0, &primary) == S_OK && primary.As(&gpu) == S_OK);
    }
    DXGI_ADAPTER_DESC1 gpuDesc {};
    REQUIRE(gpu->GetDesc1(&gpuDesc) == S_OK);
    printf("Adapter: %ls, debug layer: %s\n", gpuDesc.Description, debug ? "on" : "unavailable");
    ComPtr<ID3D12Device> d;
    REQUIRE(D3D12CreateDevice(gpu.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d)) == S_OK);
    adapter = gpu.Get();
    UINT_PTR key = 0;
    REQUIRE(Identity(d.Get(), key) == S_OK);
    deviceKey = key;
    D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1,
                                 1 };
    D3D12_RESOURCE_DESC desc { D3D12_RESOURCE_DIMENSION_BUFFER,
                               0,
                               40000,
                               1,
                               1,
                               1,
                               DXGI_FORMAT_UNKNOWN,
                               { 1, 0 },
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                               D3D12_RESOURCE_FLAG_NONE };
    ComPtr<ID3D12Resource> original;
    REQUIRE(d->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &desc, D3D12_RESOURCE_STATE_COMMON,
                                       nullptr, IID_PPV_ARGS(&original)) == S_OK);
    coverage.target[Create] = Address(d.Get(), Create);
    coverage.target[Properties] = Address(original.Get(), Properties);
    OptiD3D12Create request { d.Get(), 0, &heap, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &desc, D3D12_RESOURCE_STATE_COMMON,
                              nullptr };
    changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(changed);
    imageSize = 1;
    state = State::AwaitOriginal;
    uintptr_t ticket = 0;
    REQUIRE(!BeginCreate(&request, &ticket) && ticket == Probe);
    Created(&request, ticket, S_OK, original.Get());
    REQUIRE(state == State::Active);
    original.Reset();

    // Drop alternate resources while the third block is half full. Retain all addresses: a hole in a live
    // block must not be handed out again, even if the buffer that occupied it is already gone.
    ComPtr<ID3D12Resource> buffers[3 * perBlock];
    D3D12_GPU_VIRTUAL_ADDRESS starts[_countof(buffers)] {};
    for (UINT i = 0; i < _countof(buffers); ++i)
    {
        if (i == 2 * perBlock + perBlock / 2)
        {
            for (UINT j = 0; j < i; j += 2)
                buffers[j].Reset();
            REQUIRE(liveHeaps == 3 && livePlaced == i / 2);
        }
        ticket = 0;
        buffers[i].Attach(BeginCreate(&request, &ticket));
        REQUIRE(buffers[i] && !ticket);
        const auto start = buffers[i]->GetGPUVirtualAddress();
        REQUIRE(start && start <= UINT64_MAX - stride);
        for (UINT j = 0; j < i; ++j)
            REQUIRE(start + stride <= starts[j] || starts[j] + stride <= start);
        starts[i] = start;
    }
    REQUIRE(!opened && liveHeaps == 3);
    for (auto& buffer : buffers)
        buffer.Reset();
    REQUIRE(!livePlaced && !liveHeaps && !calls && probesReleased == 1);
    for (auto* page = pages.load(); page; page = page->next)
        for (const auto& block : page->blocks)
            REQUIRE(!block.pending);
    if (debug)
    {
        ComPtr<ID3D12InfoQueue> messages;
        REQUIRE(d.As(&messages) == S_OK);
        for (UINT64 i = 0; i < messages->GetNumStoredMessages(); ++i)
        {
            SIZE_T size = 0;
            REQUIRE(messages->GetMessage(i, nullptr, &size) == S_OK);
            auto bytes = std::make_unique<BYTE[]>(size);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(bytes.get());
            REQUIRE(messages->GetMessage(i, msg, &size) == S_OK);
            if (msg->Severity <= D3D12_MESSAGE_SEVERITY_ERROR)
                fprintf(stderr, "%s\n", msg->pDescription);
            REQUIRE(msg->Severity > D3D12_MESSAGE_SEVERITY_ERROR);
        }
    }
    CloseHandle(changed);
    puts("48 unique regions, 3 heaps, interleaved release and final destruction passed");
    return 0;
}
