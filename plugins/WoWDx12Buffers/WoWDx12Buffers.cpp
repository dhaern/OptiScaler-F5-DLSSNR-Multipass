#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <share.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdio>
#include <initializer_list>
#include <new>
#include "WoWDx12Buffers.h"
#include "client.h"
#include <dxcore.h>

namespace
{
using namespace wowbuf;
using Microsoft::WRL::ComPtr;
constexpr UINT stride = 65536, perBlock = 16, blockSize = stride * perBlock;
constexpr UINT64 headroom = 256ull << 20;
const auto heapFlags = D3D12_HEAP_FLAG_CREATE_NOT_ZEROED | D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
constexpr const char* names[] = { "CreateCommittedResource", "MakeResident",         "Evict",
                                  "EnqueueMakeResident",     "SetResidencyPriority", "CreateSharedHandle",
                                  "GetHeapProperties" };

struct Block;
struct Slot
{
    Block* block;
    std::atomic<UINT_PTR> identity;
};
struct Block
{
    std::atomic_uint pending; // Heap notifier plus all registered resource notifiers, including aborted transfers.
    Slot slots[perBlock];
};
struct Page
{
    Page* const next;
    Block blocks[32] {};
};
// Published pages never move or leave the list. Only the writer selects vacant records and grows the high-water mark.
std::atomic<Page*> pages {};

Block* AvailableBlock()
{
    auto* head = pages.load();
    for (auto* p = head; p; p = p->next)
        for (auto& block : p->blocks)
            if (!block.pending.load())
                return &block;

    auto* page = new (std::nothrow) Page { head };
    if (!page)
        return nullptr;
    pages.store(page);
    return &page->blocks[0];
}
SRWLOCK writer = SRWLOCK_INIT;
ID3D12Heap* opened;
Block* current;
UINT used;
enum class State
{
    Verifying,
    AwaitOriginal,
    CheckingOriginal,
    Active,
    Observing,
    Off
};
std::atomic<State> state { State::Verifying };
enum Outcome : UINT
{
    Placed,
    Checking,
    Budget,
    Contention,
    Metadata,
    Stopped,
    Outcomes
};
std::atomic<UINT64> lower[Outcomes] {}, upper[Outcomes] {};
std::atomic<UINT64> liveHeaps, peakHeaps, livePlaced;
std::atomic<Method> incompatible { Count };
std::atomic_bool returned, probeReleased;
HRESULT operationHr, issueHr;
std::atomic<const char*> issue;
HANDLE changed;
Coverage coverage;
ID3D12Device* device; // Worker holds a temporary reference only for startup checks.
IDXGIFactory4* factory;
IDXGIAdapter3* adapter;
Client client {};
UINT_PTR deviceKey;
UINT deviceMismatch;
bool untrackedHeap;

void Fail(const char* reason, HRESULT hr = E_FAIL)
{
    if (state.exchange(State::Off) != State::Off)
    {
        issueHr = hr;
        issue.store(reason);
        SetEvent(changed);
    }
}

void WINAPI Stop(const char* reason) { Fail(reason, S_OK); }

HRESULT Identity(IUnknown* object, UINT_PTR& key)
{
    ComPtr<IUnknown> identity;
    const auto hr = object ? object->QueryInterface(IID_PPV_ARGS(&identity)) : E_POINTER;
    key = hr == S_OK ? UINT_PTR(identity.Get()) : 0;
    return hr;
}

UINT_PTR Address(IUnknown* object, Method method)
{
    return UINT_PTR((*reinterpret_cast<void***>(object))[slot[method]]);
}

// Every inherited entry in each exposed SDK interface must resolve to the address actually attached.
template <class D> void CheckDevice(UINT level)
{
    ComPtr<D> d;
    const auto hr = device->QueryInterface(IID_PPV_ARGS(&d));
    if (hr == E_NOINTERFACE && level > 3)
        return;
    UINT_PTR key = 0;
    if (hr != S_OK || !d || Identity(d.Get(), key) != S_OK || key != deviceKey)
    {
        deviceMismatch |= 1u << level;
        return;
    }
    for (auto k : { Create, Resident, Evict, Enqueue, Priority, Share })
        if ((k != Priority || level >= 1) && (k != Enqueue || level >= 3) && Address(d.Get(), k) != coverage.target[k])
            deviceMismatch |= 1u << level;
}

void CheckDeviceMethods()
{
    CheckDevice<ID3D12Device>(0);
    CheckDevice<ID3D12Device1>(1);
    CheckDevice<ID3D12Device2>(2);
    CheckDevice<ID3D12Device3>(3);
    CheckDevice<ID3D12Device4>(4);
    CheckDevice<ID3D12Device5>(5);
    CheckDevice<ID3D12Device6>(6);
    CheckDevice<ID3D12Device7>(7);
    CheckDevice<ID3D12Device8>(8);
    CheckDevice<ID3D12Device9>(9);
    CheckDevice<ID3D12Device10>(10);
    CheckDevice<ID3D12Device11>(11);
    CheckDevice<ID3D12Device12>(12);
    CheckDevice<ID3D12Device13>(13);
    CheckDevice<ID3D12Device14>(14);
}

template <class R> bool CheckResource(ID3D12Resource* resource, UINT_PTR identity)
{
    ComPtr<R> r;
    const auto hr = resource->QueryInterface(IID_PPV_ARGS(&r));
    if (hr == E_NOINTERFACE)
        return true;
    UINT_PTR key = 0;
    return hr == S_OK && r && Address(r.Get(), Properties) == coverage.target[Properties] &&
           Identity(r.Get(), key) == S_OK && key == identity;
}

void WINAPI ResourceDestroyed(void* context)
{
    if (context == &probeReleased)
    {
        probeReleased.store(true);
        return;
    }
    auto& entry = *static_cast<Slot*>(context);
    entry.identity.store(0);
    const auto left = --livePlaced;
    --entry.block->pending; // Last access to this generation.
    if (!left && state.load() == State::Off)
        SetEvent(changed);
}

void WINAPI HeapDestroyed(void* context)
{
    --liveHeaps;
    --static_cast<Block*>(context)->pending;
    if (state.load() == State::Off)
        SetEvent(changed);
}

HRESULT Notify(IUnknown* object, PFN_DESTRUCTION_CALLBACK callback, void* context)
{
    ComPtr<ID3DDestructionNotifier> notifier;
    const auto hr = object->QueryInterface(IID_PPV_ARGS(&notifier));
    if (hr != S_OK || !notifier)
        return hr == S_OK ? E_NOINTERFACE : hr;
    UINT cookie = 0;
    return notifier->RegisterDestructionCallback(callback, context, &cookie);
}

// The caller holds the object's canonical identity until the scan ends. No reader keeps a slot or writes to it.
bool Tracked(UINT_PTR key)
{
    for (auto* p = pages.load(); p; p = p->next)
        for (const auto& b : p->blocks)
            if (b.pending.load())
                for (const auto& entry : b.slots)
                    if (entry.identity.load() == key)
                        return true;
    return false;
}

bool ResourceKey(ID3D12Resource* resource, UINT_PTR& key)
{
    return Identity(resource, key) == S_OK && key && resource->GetGPUVirtualAddress() &&
           Address(resource, Properties) == coverage.target[Properties] &&
           CheckResource<ID3D12Resource1>(resource, key) && CheckResource<ID3D12Resource2>(resource, key);
}

bool Track(ID3D12Resource* resource, Slot* entry)
{
    UINT_PTR key = 0;
    if (!ResourceKey(resource, key) || (entry && entry->identity.load() != 0))
    {
        Fail("resource-identity-or-coverage");
        return false;
    }
    if (entry)
        entry->block = current;
    const auto hr = Notify(resource, ResourceDestroyed, entry ? static_cast<void*>(entry) : &probeReleased);
    if (hr != S_OK)
    {
        Fail("resource-notifier", hr);
        return false;
    }
    if (entry)
    {
        // Our CreatePlacedResource reference prevents destruction before publication or rollback.
        ++current->pending;
        ++livePlaced;
        entry->identity.store(key);
    }
    return true;
}

bool Memory(UINT64 extra, Outcome& fallback)
{
    DXGI_QUERY_VIDEO_MEMORY_INFO info {};
    const auto hr = adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
    if (hr != S_OK)
    {
        Fail("budget-query", hr);
        return false;
    }
    if (info.Budget < headroom + extra || info.CurrentUsage > info.Budget - headroom - extra)
    {
        fallback = Budget;
        return false;
    }
    return true;
}

// Each placed resource holds its own reference per ID3D12Device::CreateHeap. Harness Release isn't death.
void Retire()
{
    if (!opened)
        return;
    opened->Release();
    opened = nullptr;
}

bool OpenBlock(ID3D12Device* d, const D3D12_HEAP_PROPERTIES& props, Outcome& fallback)
{
    UINT_PTR key = 0;
    if (Identity(d, key) != S_OK || key != deviceKey)
    {
        Fail("device-identity");
        return false;
    }
    if (!Memory(blockSize, fallback) || state.load() != State::Active)
        return false;
    current = AvailableBlock();
    if (!current)
    {
        fallback = Metadata;
        return false;
    }
    const D3D12_HEAP_DESC desc { blockSize, props, stride, heapFlags };
    const auto hr = d->CreateHeap(&desc, IID_PPV_ARGS(&opened));
    if (hr != S_OK || !opened)
    {
        Fail("create-heap", hr);
        return false;
    }
    used = 0;
    const auto live = ++liveHeaps;
    if (live > peakHeaps.load())
        peakHeaps.store(live);
    const auto notification = Notify(opened, HeapDestroyed, current);
    if (notification != S_OK)
    {
        untrackedHeap = true; // Keep the charge, disarm and never reuse this block.
        Fail("heap-notifier", notification);
        return false;
    }
    ++current->pending;
    const auto actual = opened->GetDesc();
    const auto& p = actual.Properties;
    // Agility 618 can strip only CREATE_NOT_ZEROED from GetDesc; keep it in the request.
    if (actual.Alignment != stride || actual.SizeInBytes != blockSize ||
        (actual.Flags != heapFlags && actual.Flags != D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS) || p.Type != props.Type ||
        p.CPUPageProperty != props.CPUPageProperty || p.MemoryPoolPreference != props.MemoryPoolPreference ||
        p.CreationNodeMask != props.CreationNodeMask || p.VisibleNodeMask != props.VisibleNodeMask)
    {
        Fail("heap-contract");
        return false;
    }
    if (Memory(0, fallback))
        return true;
    Retire();
    return false;
}

bool ValidBuffer(ID3D12Resource* resource, const D3D12_RESOURCE_DESC& desc)
{
    const auto got = resource->GetDesc();
    return got.Alignment == stride && got.Dimension == desc.Dimension && got.Width == desc.Width &&
           got.Height == desc.Height && got.DepthOrArraySize == desc.DepthOrArraySize &&
           got.MipLevels == desc.MipLevels && got.Format == desc.Format &&
           got.SampleDesc.Count == desc.SampleDesc.Count && got.SampleDesc.Quality == desc.SampleDesc.Quality &&
           got.Layout == desc.Layout && got.Flags == desc.Flags;
}

bool Place(ID3D12Device* d, const D3D12_HEAP_PROPERTIES& props, const D3D12_RESOURCE_DESC& desc, REFIID iid, void** out,
           HRESULT* result, Outcome& fallback)
{
    if (state.load() != State::Active)
        return false;
    const auto info = d->GetResourceAllocationInfo(0, 1, &desc);
    if (info.Alignment != stride || info.SizeInBytes != stride)
    {
        Fail("allocation-shape");
        return false;
    }
    if (!opened && !OpenBlock(d, props, fallback))
        return false;
    if (state.load() != State::Active)
        return false;
    const UINT offset = used * stride;
    if (used >= perBlock || offset % info.Alignment || info.SizeInBytes > blockSize - offset)
    {
        Fail("invalid-region");
        return false;
    }
    auto& entry = current->slots[used++]; // Never reuse a region, even if the request eventually falls back.
    ComPtr<ID3D12Resource> resource;
    const auto hr = d->CreatePlacedResource(opened, offset, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, iid,
                                            reinterpret_cast<void**>(resource.GetAddressOf()));
    if (hr != S_OK || !resource)
    {
        Fail("create-placed", hr);
        return false;
    }
    if (!ValidBuffer(resource.Get(), desc))
    {
        Fail("placed-contract");
        return false;
    }
    if (!Track(resource.Get(), &entry))
        return false;
    if (used == perBlock)
        Retire();
    const HRESULT removed = d->GetDeviceRemovedReason();
    if (removed != S_OK)
    {
        Fail("device-removed", removed);
        return false;
    }
    // Final admission point. Off wins before this load; after it, the resource remains watched until destruction.
    if (state.load() != State::Active)
        return false;
    *result = hr;
    *out = resource.Detach();
    return true;
}

// GpuMemScope calls beginCreate/created synchronously for the outermost call only.
thread_local D3D12_RESOURCE_DESC probeDesc;
namespace passive
{
struct Site
{
    std::atomic<DWORD> rva;
    std::atomic<UINT64> lo, hi, skipped, uses[Count];
    std::atomic_uint tracked, destroyed;
};
struct Sample
{
    Site* site;
    Sample* next;
    std::atomic<UINT_PTR> identity;
};
struct Cohort
{
    Site sites[32];
    Sample samples[16384];
    std::atomic<Sample*> heads[4096];
    std::atomic<UINT64> claims, excessSites, uncertain, examined[Count];
    std::atomic_uint pending, live, failed;

    auto& Head(UINT_PTR key) { return heads[((key >> 4) ^ (key >> 21)) % _countof(heads)]; }

    void Leave()
    {
        if (!--pending && state.load() == State::Off)
            SetEvent(changed);
    }

    bool Enter()
    {
        if (state.load() != State::Observing)
            return false;
        ++pending;
        if (state.load() == State::Observing)
            return true;
        Leave();
        return false;
    }
};
// Only an unknown build gets this bounded storage. Nodes and callback addresses survive cancellation.
std::atomic<Cohort*> cohort {};
thread_local Sample* pending;

Ticket Begin(DWORD rva, const D3D12_RESOURCE_DESC& desc)
{
    auto& c = *cohort.load();
    if (!c.Enter())
        return Original;
    for (auto& site : c.sites)
    {
        auto key = site.rva.load();
        if (!key && site.rva.compare_exchange_strong(key, rva))
            key = rva;
        if (key != rva)
            continue;
        ++(desc.Width <= 32768 ? site.lo : site.hi);
        const auto i = c.claims.fetch_add(1);
        if (i >= _countof(c.samples))
        {
            ++site.skipped;
            c.Leave();
            return Original;
        }
        pending = &c.samples[i];
        pending->site = &site;
        probeDesc = desc;
        return Fallback; // Original call, plus the existing post-call callback. Never a Probe or Delivered ticket.
    }
    ++c.excessSites;
    c.Leave();
    return Original;
}

void WINAPI Destroyed(void* context)
{
    auto& sample = *static_cast<Sample*>(context);
    sample.identity.store(0);
    ++sample.site->destroyed;
    if (!--cohort.load()->live && state.load() == State::Off)
        SetEvent(changed);
}

void Created(HRESULT hr, ID3D12Resource* resource)
{
    auto& c = *cohort.load();
    auto* sample = pending;
    UINT_PTR key = 0;
    if (hr != S_OK || !resource)
        Fail("observed-original-create", hr);
    else if (!ValidBuffer(resource, probeDesc) || !ResourceKey(resource, key))
        Fail("observed-contract-identity-or-coverage");
    else if (const auto notify = Notify(resource, Destroyed, sample); notify != S_OK)
        Fail("observed-notifier", notify);
    else
    {
        // The original reference is still held by the caller. Publish once, never recycle the node.
        ++c.live;
        ++sample->site->tracked;
        sample->identity.store(key);
        auto& head = c.Head(key);
        sample->next = head.load();
        while (!head.compare_exchange_weak(sample->next, sample))
        {
        }
    }
    if (!sample->identity.load())
        ++c.failed;
    c.Leave();
    if (sample == c.samples || sample == c.samples + _countof(c.samples) - 1)
        SetEvent(changed);
}

void Use(Cohort& c, Method k, UINT_PTR key)
{
    if (!key)
    {
        if (++c.uncertain == 1)
            SetEvent(changed);
        return;
    }
    for (auto* sample = c.Head(key).load(); sample; sample = sample->next)
        if (sample->identity.load() == key)
        {
            if (++sample->site->uses[k] == 1)
                SetEvent(changed);
            return;
        }
}

void Summary(FILE* log, const Cohort& c)
{
    fprintf(log,
            " mode=passive candidates=%llu missed_rva_limit=%llu pending=%u failed=%u uncertain=%llu live_at_cut=%u\n",
            c.claims.load() + c.excessSites.load(), c.excessSites.load(), c.pending.load(), c.failed.load(),
            c.uncertain.load(), c.live.load());
    fprintf(log, "examined_while_live");
    for (UINT i = Resident; i < Count; ++i)
        fprintf(log, " %s=%llu", names[i], c.examined[i].load());
    fputc('\n', log);
    for (const auto& site : c.sites)
    {
        const auto rva = site.rva.load();
        if (!rva)
            continue;
        const auto dead = site.destroyed.load(), tracked = site.tracked.load();
        fprintf(log, "candidate_rva=0x%lX lo=%llu hi=%llu skipped=%llu notified=%u destroyed=%u censored=%u", rva,
                site.lo.load(), site.hi.load(), site.skipped.load(), tracked, dead, tracked - dead);
        for (UINT i = Resident; i < Count; ++i)
            fprintf(log, " %s=%llu", names[i], site.uses[i].load());
        fputc('\n', log);
    }
    fflush(log);
}
} // namespace passive

Ticket WINAPI BeginCreate(UINT_PTR caller, ID3D12Device* d, const D3D12_HEAP_PROPERTIES* h, D3D12_HEAP_FLAGS flags,
                          const D3D12_RESOURCE_DESC* r, D3D12_RESOURCE_STATES initial, const D3D12_CLEAR_VALUE* clear,
                          REFIID iid, void** out, HRESULT* result)
{
    auto phase = state.load();
    if (phase == State::Off || phase == State::Verifying)
        return Original;
    const auto rva = caller - client.base;
    if ((client.rva ? rva != client.rva : (!rva || rva >= client.image)) || !h || !r || !out || clear ||
        flags != D3D12_HEAP_FLAG_CREATE_NOT_ZEROED || initial != D3D12_RESOURCE_STATE_COMMON ||
        h->Type != D3D12_HEAP_TYPE_DEFAULT || h->CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_UNKNOWN ||
        h->MemoryPoolPreference != D3D12_MEMORY_POOL_UNKNOWN || h->CreationNodeMask != 1 || h->VisibleNodeMask != 1 ||
        r->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || r->Width <= 16384 || r->Width >= 65536 || r->Alignment ||
        r->Height != 1 || r->DepthOrArraySize != 1 || r->MipLevels != 1 || r->Format != DXGI_FORMAT_UNKNOWN ||
        r->SampleDesc.Count != 1 || r->SampleDesc.Quality || r->Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR ||
        r->Flags != D3D12_RESOURCE_FLAG_NONE || iid != __uuidof(ID3D12Resource))
        return Original;
    if (d != device || Address(d, Create) != coverage.target[Create])
    {
        Fail("device-changed");
        return Original;
    }
    if (!client.rva)
        return passive::Begin(DWORD(rva), *r);
    auto& band = r->Width <= 32768 ? lower : upper;
    if (phase == State::AwaitOriginal && state.compare_exchange_strong(phase, State::CheckingOriginal))
    {
        probeDesc = *r;
        ++band[Checking];
        return Probe;
    }
    if (phase != State::Active)
    {
        ++band[phase == State::Off ? Stopped : Checking];
        return Fallback;
    }
    if (!TryAcquireSRWLockExclusive(&writer))
    {
        ++band[Contention];
        return Fallback;
    }
    Outcome fallback = Stopped;
    const bool hit = Place(d, *h, *r, iid, out, result, fallback);
    const auto count = ++band[hit ? Placed : fallback];
    if (hit && count == 1)
        SetEvent(changed);
    if (state.load() == State::Off)
        Retire();
    ReleaseSRWLockExclusive(&writer);
    return hit ? Delivered : Fallback;
}

void WINAPI Created(Ticket ticket, ID3D12Device* d, HRESULT hr, ID3D12Resource* resource)
{
    if (!client.rva)
        return passive::Created(hr, resource);
    if (hr != S_OK || !resource)
    {
        Fail("original-create", hr);
        return;
    }
    if (ticket != Probe || state.load() != State::CheckingOriginal)
        return;
    if (!ValidBuffer(resource, probeDesc))
        return Fail("original-contract");
    if (!Track(resource, nullptr))
        return;
    const HRESULT removed = d->GetDeviceRemovedReason();
    if (removed != S_OK)
    {
        Fail("device-removed", removed);
        return;
    }
    auto checking = State::CheckingOriginal;
    if (state.compare_exchange_strong(checking, State::Active))
        SetEvent(changed);
}

UINT WINAPI Observe(Method k, UINT count, ID3D12Pageable* const* list, ID3D12DeviceChild* one)
{
    auto* samples = passive::cohort.load();
    if (samples ? (!samples->live.load() || !samples->Enter()) : !livePlaced.load())
        return 0;
    if (samples)
        samples->examined[k] += count;
    const bool scalar = k == Share || k == Properties;
    for (UINT j = 0; j < count; ++j)
    {
        auto* object = scalar ? one : list ? list[j] : nullptr;
        ComPtr<IUnknown> identity;
        const auto hr = object ? object->QueryInterface(IID_PPV_ARGS(&identity)) : E_POINTER;
        const auto key = hr == S_OK ? UINT_PTR(identity.Get()) : 0;
        if (samples)
        {
            passive::Use(*samples, k, key);
            continue;
        }
        if (key && !Tracked(key))
            continue;
        Method none = Count;
        const bool first = incompatible.compare_exchange_strong(none, k);
        Fail(key ? "incompatible-use" : "uncertain-com-identity", key ? E_PENDING : hr);
        return first ? 1u : 2u; // No per-object token crosses the original call.
    }
    if (samples)
        samples->Leave();
    return 0;
}

void WINAPI Finish(HRESULT hr)
{
    operationHr = hr;
    returned.store(true);
    SetEvent(changed);
}

const char* CheckAdapter(FILE* log)
{
    const auto luid = device->GetAdapterLuid();
    DXGI_ADAPTER_DESC1 desc {};
    if (FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) || !adapter ||
        FAILED(adapter->GetDesc1(&desc)) || desc.AdapterLuid.HighPart != luid.HighPart ||
        desc.AdapterLuid.LowPart != luid.LowPart ||
        (desc.Flags & (DXGI_ADAPTER_FLAG_SOFTWARE | DXGI_ADAPTER_FLAG_REMOTE)))
        return "adapter-unavailable-or-remote";

    // The host can override DXGI vendor, device and name. Verify the physical adapter on the same LUID.
    ComPtr<IDXCoreAdapterFactory> adapters;
    ComPtr<IDXCoreAdapter> gpu;
    DXCoreHardwareID id {};
    bool hardware = false, integrated = true;
    using P = DXCoreAdapterProperty;
    if (FAILED(DXCoreCreateAdapterFactory(IID_PPV_ARGS(&adapters))) ||
        FAILED(adapters->GetAdapterByLuid(luid, IID_PPV_ARGS(&gpu))) || FAILED(gpu->GetProperty(P::HardwareID, &id)) ||
        FAILED(gpu->GetProperty(P::IsHardware, &hardware)) || FAILED(gpu->GetProperty(P::IsIntegrated, &integrated)))
        return "hardware-identity-unavailable";
    UINT64 driver = 0;
    gpu->GetProperty(P::DriverVersion, &driver);
    const auto core = GetModuleHandleW(L"D3D12Core.dll");
    const auto* sdk = core ? reinterpret_cast<const UINT*>(GetProcAddress(core, "D3D12SDKVersion")) : nullptr;
    fprintf(log, "adapter=%04X:%04X luid=%08lX:%08lX driver=%u.%u.%u.%u core_module_sdk=%u hardware=%d integrated=%d\n",
            id.vendorID, id.deviceID, DWORD(luid.HighPart), luid.LowPart, UINT(driver >> 48),
            UINT(driver >> 32) & 65535, UINT(driver >> 16) & 65535, UINT(driver) & 65535, sdk ? *sdk : 0, hardware,
            integrated);
    if (!hardware || integrated || id.vendorID != 0x1002 || id.vendorID != desc.VendorId ||
        id.deviceID != desc.DeviceId)
        return "not-dedicated-amd-or-identity-mismatch";
    D3D12_FEATURE_DATA_ARCHITECTURE1 arch {};
    D3D12_FEATURE_DATA_D3D12_OPTIONS options {};
    if (device->GetNodeCount() != 1 ||
        device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof(arch)) != S_OK || arch.UMA ||
        device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)) != S_OK ||
        options.ResourceHeapTier != D3D12_RESOURCE_HEAP_TIER_2)
        return "unsupported-node-uma-or-tier";
    DXGI_QUERY_VIDEO_MEMORY_INFO info {};
    if (adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info) != S_OK || !info.Budget)
        return "local-budget-unavailable";
    char model[256] {};
    size_t bytes = 0;
    const bool known = id.deviceID == 0x73BF && SUCCEEDED(gpu->GetPropertySize(P::DriverDescription, &bytes)) &&
                       bytes && bytes < sizeof(model) &&
                       SUCCEEDED(gpu->GetProperty(P::DriverDescription, bytes, model)) && strstr(model, "6900 XT");
    if (!known)
        if (const auto* error = CheckExperimentalAMD())
            return error;
    fprintf(log, "gpu_policy=%s tier=2 nodes=1 uma=0 local_budget=%llu\n", known ? "validated" : "experimental",
            info.Budget);
    return nullptr;
}

void Verify(FILE* log)
{
    if (const auto* error = ReadClient(client))
        return Fail(error);
    fprintf(log, "client=%s bytes=%lu image=%lu sha256=%s profile=%s rva=0x%lX\n", client.version, client.bytes,
            client.image, client.sha, client.rva ? "matched" : "unreviewed", client.rva);
    const auto removed = device->GetDeviceRemovedReason();
    if (removed != S_OK)
        return Fail("device-removed", removed);
    if (const auto* error = CheckAdapter(log))
        return Fail(error);
    if (Identity(device, deviceKey) != S_OK || !deviceKey)
        return Fail("device-identity");
    CheckDeviceMethods();
    fprintf(log, "coverage=0x%X existing=%ld extra=%ld device_mismatch=0x%X\n", coverage.installed, coverage.existing,
            coverage.extra, deviceMismatch);
    if (deviceMismatch || coverage.installed != (1u << Count) - 1 || coverage.existing || coverage.extra)
        return Fail("hook-coverage");
    if (!client.rva)
    {
        auto* samples = new (std::nothrow) passive::Cohort {};
        if (!samples)
            return Fail("observation-storage");
        fprintf(log,
                "passive reason=unreviewed-build scope=Wow.exe:CreateCommittedResource original_only=1 "
                "rva_limit=%zu sample_limit=%zu filter=DEFAULT,NOT_ZEROED,COMMON,BUFFER,ROW_MAJOR,"
                "alignment:0,nodes:1/1,sample:1/0,flags:0,no_clear,IID_ID3D12Resource "
                "lo=(16384,32768] hi=(32768,65536) uses=matched_elements_not_results\n",
                _countof(samples->sites), _countof(samples->samples));
        passive::cohort.store(samples);
    }
    if (fflush(log) || ferror(log))
        return Fail("log-unwritable");
    auto verifying = State::Verifying;
    state.compare_exchange_strong(verifying, client.rva ? State::AwaitOriginal : State::Observing);
}

void Summary(FILE* log, const char* status)
{
    constexpr const char* labels[] = { "placed", "checking", "budget", "contention", "metadata", "stopped" };
    static_assert(_countof(labels) == Outcomes);
    UINT64 loTotal = 0, hiTotal = 0;
    fprintf(log, "ms=%llu state=%s hooks=0x%X version=3", GetTickCount64(), status, coverage.installed);
    if (const auto* samples = passive::cohort.load())
        return passive::Summary(log, *samples);
    for (UINT i = 0; i < Outcomes; ++i)
    {
        const auto lo = lower[i].load(), hi = upper[i].load();
        loTotal += lo;
        hiTotal += hi;
        fprintf(log, " %s=%llu lo_%s=%llu hi_%s=%llu", labels[i], lo + hi, labels[i], lo, labels[i], hi);
    }
    fprintf(log,
            " eligible=%llu lo_eligible=%llu hi_eligible=%llu blocks_live=%llu blocks_peak=%llu "
            "resources_live=%llu probe_released=%d\n",
            loTotal + hiTotal, loTotal, hiTotal, liveHeaps.load(), peakHeaps.load(), livePlaced.load(),
            int(probeReleased.load()));
    fflush(log);
}

DWORD WINAPI Worker(void*)
{
    wchar_t dir[MAX_PATH + 1], path[MAX_PATH + 64];
    const DWORD n = GetTempPathW(MAX_PATH + 1, dir);
    FILE* log = nullptr;
    if (n && n <= MAX_PATH && swprintf_s(path, L"%sWoWDx12Buffers-%lu.log", dir, GetCurrentProcessId()) > 0)
        log = _wfsopen(path, L"wb", _SH_DENYWR);
    if (log)
    {
        Summary(log, "verifying");
        if (!ferror(log))
            Verify(log);
        else
            Fail("log-unwritable");
    }
    else
    {
        Fail("cannot-open-log");
        OutputDebugStringA("WoWDx12Buffers: cannot open log; inactive\n");
    }
    factory->Release();
    device->Release();
    while (!issue.load())
    {
        const auto phase = state.load();
        if (phase != State::Off)
        {
            Summary(log, phase == State::Observing ? "observing" : phase == State::Active ? "armed" : "await-original");
            if (ferror(log))
            {
                Fail("log-unwritable");
                continue;
            }
        }
        WaitForSingleObject(changed, 30000);
    }

    // Only this worker may wait for an in-flight writer. A later writer sees Off before using the adapter.
    AcquireSRWLockExclusive(&writer);
    Retire();
    ReleaseSRWLockExclusive(&writer);
    if (adapter)
        adapter->Release();
    if (!log)
        return 0;
    fprintf(log, "stop=%s", issue.load());
    if (issueHr != E_PENDING)
        fprintf(log, " hr=0x%08lX", DWORD(issueHr));
    fprintf(log, " untracked_heap=%d\n", int(untrackedHeap));
    Summary(log, "off");
    if (const auto* samples = passive::cohort.load())
    {
        // Stop closes passive admission. Only this worker drains earlier calls and notifications, never the game.
        const auto deadline = GetTickCount64() + 1000;
        while (samples->pending.load() || samples->live.load())
        {
            const auto now = GetTickCount64();
            if (now >= deadline || WaitForSingleObject(changed, DWORD(deadline - now)) != WAIT_OBJECT_0)
                break;
        }
        fprintf(log, "use_coverage=until-stop drain_limit_ms=1000\n");
        Summary(log, samples->pending.load() || samples->live.load() ? "censored" : "passive-closed");
        fclose(log);
        return 0;
    }
    bool reported = false;
    for (;;)
    {
        const bool drained = livePlaced.load() == 0 && liveHeaps.load() == UINT64(untrackedHeap);
        const auto method = incompatible.load();
        if (!reported && method != Count && returned.load())
        {
            fprintf(log, "incompatible=%s hr=0x%08lX\n", names[method], DWORD(operationHr));
            fflush(log);
            reported = true;
        }
        if (drained && (method == Count || reported))
            break;
        WaitForSingleObject(changed, INFINITE);
    }
    Summary(log, "closed");
    fclose(log);
    return 0;
}

BOOL WINAPI Start(ID3D12Device* d, IDXGISwapChain* chain, const Coverage* installed, const void* owner)
{
    HMODULE module;
    constexpr DWORD flags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN;
    if (!GetModuleHandleExW(flags, reinterpret_cast<LPCWSTR>(&Worker), &module) ||
        !GetModuleHandleExW(flags, static_cast<LPCWSTR>(owner), &module) ||
        FAILED(chain->GetParent(IID_PPV_ARGS(&factory))))
        return FALSE;
    device = d;
    device->AddRef();
    coverage = *installed;
    // This one event, like the callback cookies, has process lifetime once startup succeeds.
    changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (changed)
    {
        if (HANDLE thread = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr))
        {
            CloseHandle(thread);
            return TRUE;
        }
        CloseHandle(changed);
    }
    factory->Release();
    device->Release();
    return FALSE;
}
} // namespace

extern "C" __declspec(dllexport) const wowbuf::Api* WINAPI WoWDx12BuffersApi()
{
    static constexpr wowbuf::Api api { Start, Stop, BeginCreate, Created, Observe, Finish };
    return &api;
}
