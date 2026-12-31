#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <share.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdio>
#include <initializer_list>
#include <new>
#include <dxgi1_4.h>
#include <psapi.h>
#include "../../plugin_sdk/optiscaler_d3d12_resources.h"

namespace
{
using Method = OptiD3D12Method;
constexpr auto Create = OptiD3D12_CreateCommittedResource, Resident = OptiD3D12_MakeResident, Evict = OptiD3D12_Evict,
               Enqueue = OptiD3D12_EnqueueMakeResident, Priority = OptiD3D12_SetResidencyPriority,
               Share = OptiD3D12_CreateSharedHandle, Properties = OptiD3D12_GetHeapProperties,
               Count = OptiD3D12_MethodCount;
constexpr UINT slot[] = { 27, 34, 35, 50, 46, 31, 14 };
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
    Idle,
    Verifying,
    AwaitOriginal,
    CheckingOriginal,
    Active,
    Draining,
    Off
};
std::atomic<State> state { State::Idle };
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
std::atomic<UINT64> probesReleased, calls;
std::atomic_bool returned;
HRESULT operationHr, issueHr;
std::atomic<const char*> issue, refusal;
std::atomic_bool queued;
HANDLE changed;
const OptiPluginApi* host;
OptiPlugin* plugin;
UINT_PTR imageBase, imageSize;
OptiD3D12Coverage coverage;
ID3D12Device* device; // Owned only through verification. Subsequent calls compare the canonical identity.
IDXGIAdapter3* adapter;
std::atomic<UINT_PTR> deviceKey;
UINT deviceMismatch;
bool untrackedHeap;
D3D12_HEAP_FLAGS originalFlags;
bool checkedProperties;

bool DefaultHeap(const D3D12_HEAP_PROPERTIES& p)
{
    return p.Type == D3D12_HEAP_TYPE_DEFAULT && p.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_UNKNOWN &&
           p.MemoryPoolPreference == D3D12_MEMORY_POOL_UNKNOWN && p.CreationNodeMask == 1 && p.VisibleNodeMask == 1;
}

// A ticket keeps the call counted across the original API call, including after retirement starts.
void EndCall()
{
    if (!--calls && (state == State::Draining || state == State::Off))
        SetEvent(changed);
}
struct Call
{
    bool ticket = false;
    Call() { ++calls; }
    ~Call()
    {
        if (!ticket)
            EndCall();
    }
};

void Fail(const char* reason, HRESULT hr = E_FAIL)
{
    // Only the first failure publishes. The reason and HR become visible before Off.
    static std::atomic_flag claimed;
    if (claimed.test_and_set())
        return;
    issueHr = hr;
    issue.store(reason, std::memory_order_release);
    state = State::Off;
    SetEvent(changed);
}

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
    if (context == &probesReleased)
    {
        ++probesReleased; // Process statistic only. An original probe can outlive several devices.
        return;
    }
    auto& entry = *static_cast<Slot*>(context);
    entry.identity.store(0);
    --entry.block->pending; // Last access to the block, before reporting the generation drained.
    if (!--livePlaced && (state == State::Off || state == State::Draining))
        SetEvent(changed);
}

void WINAPI HeapDestroyed(void* context)
{
    --static_cast<Block*>(context)->pending;
    if (!--liveHeaps && (state == State::Off || state == State::Draining))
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
    const auto hr = Notify(resource, ResourceDestroyed, entry ? static_cast<void*>(entry) : &probesReleased);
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

// Placed resources keep the heap alive after we drop the open-block reference.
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

bool Place(ID3D12Device* d, const D3D12_HEAP_PROPERTIES& props, const D3D12_RESOURCE_DESC& desc, ID3D12Resource** out,
           Outcome& fallback)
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
    const auto hr =
        d->CreatePlacedResource(opened, offset, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&resource));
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
    if (!checkedProperties)
    {
        D3D12_HEAP_FLAGS actual {};
        D3D12_HEAP_PROPERTIES properties {};
        const HRESULT query = resource->GetHeapProperties(&properties, &actual);
        if (query != S_OK || !DefaultHeap(properties) || actual != originalFlags)
        {
            Fail("placed-properties", query);
            return false;
        }
        checkedProperties = true;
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
    *out = resource.Detach();
    return true;
}

enum Ticket : uintptr_t
{
    Probe = 1,
    Fallback
};

ID3D12Resource* WINAPI BeginCreate(const OptiD3D12Create* request, uintptr_t* ticket)
{
    const auto& [d, caller, h, flags, r, initial, clear] = *request;
    if (caller < imageBase || caller - imageBase >= imageSize || !h || !r || clear ||
        flags != D3D12_HEAP_FLAG_CREATE_NOT_ZEROED || initial != D3D12_RESOURCE_STATE_COMMON || !DefaultHeap(*h) ||
        r->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || r->Width <= 16384 || r->Width >= 65536 || r->Alignment ||
        r->Height != 1 || r->DepthOrArraySize != 1 || r->MipLevels != 1 || r->Format != DXGI_FORMAT_UNKNOWN ||
        r->SampleDesc.Count != 1 || r->SampleDesc.Quality || r->Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR ||
        r->Flags != D3D12_RESOURCE_FLAG_NONE)
        return nullptr;

    Call call;
    auto phase = state.load();
    if (phase != State::AwaitOriginal && phase != State::CheckingOriginal && phase != State::Active)
        return nullptr;
    UINT_PTR key = 0;
    if (UINT_PTR(d) != deviceKey && (Identity(d, key) != S_OK || key != deviceKey))
        return nullptr; // An auxiliary device is not a change of presenter.
    if (Address(d, Create) != coverage.target[Create])
    {
        Fail("creation-coverage");
        return nullptr;
    }
    auto& band = r->Width <= 32768 ? lower : upper;
    if (phase == State::AwaitOriginal && state.compare_exchange_strong(phase, State::CheckingOriginal))
    {
        ++band[Checking];
        *ticket = Probe;
        call.ticket = true;
        return nullptr;
    }
    Outcome fallback = Checking;
    if (phase == State::Active)
    {
        fallback = Contention;
        if (TryAcquireSRWLockExclusive(&writer))
        {
            fallback = Stopped;
            ID3D12Resource* resource = nullptr;
            const bool hit = Place(d, *h, *r, &resource, fallback);
            ReleaseSRWLockExclusive(&writer);
            if (hit)
            {
                if (++band[Placed] == 1)
                    SetEvent(changed);
                return resource;
            }
        }
    }
    ++band[fallback];
    *ticket = Fallback;
    call.ticket = true;
    return nullptr;
}

void WINAPI Created(const OptiD3D12Create* request, uintptr_t ticket, HRESULT hr, ID3D12Resource* resource)
{
    // Only the probe verifies the original contract. A failed fallback is the game's own result and must not
    // disable the allocator.
    if (ticket == Probe)
    {
        if (hr != S_OK || !resource)
            Fail("original-create", hr);
        else if (state.load() == State::CheckingOriginal)
        {
            D3D12_HEAP_PROPERTIES properties {};
            const HRESULT query = resource->GetHeapProperties(&properties, &originalFlags);
            const HRESULT removed = request->device->GetDeviceRemovedReason();
            if (query != S_OK || !DefaultHeap(properties) || !ValidBuffer(resource, *request->desc))
                Fail("original-contract", query);
            else if (removed != S_OK)
                Fail("device-removed", removed);
            else if (Track(resource, nullptr))
            {
                auto checking = State::CheckingOriginal;
                if (state.compare_exchange_strong(checking, State::Active))
                    SetEvent(changed);
            }
        }
    }
    EndCall();
}

uintptr_t WINAPI Observe(Method k, UINT count, ID3D12Pageable* const* list, ID3D12DeviceChild* one)
{
    if (!livePlaced.load())
        return 0;
    Call call;
    for (UINT j = 0; j < count; ++j)
    {
        auto* object = (k == Share || k == Properties) ? one : list ? list[j] : nullptr;
        ComPtr<IUnknown> identity;
        const auto hr = object ? object->QueryInterface(IID_PPV_ARGS(&identity)) : E_POINTER;
        if (hr == S_OK && identity)
        {
            if (!Tracked(UINT_PTR(identity.Get())))
                continue;
            if (k == Properties)
            {
                call.ticket = true;
                return 1;
            }
        }
        Method none = Count;
        const bool first = incompatible.compare_exchange_strong(none, k);
        Fail(identity ? "incompatible-use" : "uncertain-com-identity", identity ? E_PENDING : hr);
        call.ticket = true;
        return first ? 2 : 3;
    }
    return 0;
}

void WINAPI Finish(Method method, uintptr_t ticket, HRESULT hr, const D3D12_HEAP_PROPERTIES* props,
                   const D3D12_HEAP_FLAGS* flags)
{
    if (method == Properties && ticket == 1)
    {
        if (hr != S_OK || (props && !DefaultHeap(*props)) || (flags && *flags != originalFlags))
            Fail("heap-properties", hr);
    }
    else if (ticket == 2)
    {
        operationHr = hr;
        returned.store(true);
        SetEvent(changed);
    }
    EndCall();
}

void Verify(FILE* log)
{
    const HRESULT removed = device->GetDeviceRemovedReason();
    if (removed != S_OK)
        return Fail("device-removed", removed);
    if (device->GetNodeCount() != 1)
        return Fail("multiple-nodes");
    CheckDeviceMethods();
    fprintf(log, "coverage=0x%X device_mismatch=0x%X\n", coverage.installed, deviceMismatch);
    if (deviceMismatch || coverage.installed != (1u << Count) - 1)
        return Fail("hook-coverage");
    const auto luid = device->GetAdapterLuid();
    ComPtr<IDXGIFactory4> factory;
    auto hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr))
        return Fail("dxgi-factory", hr);
    hr = factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter));
    if (FAILED(hr) || !adapter)
        return Fail("adapter-by-luid", hr);
    DXGI_QUERY_VIDEO_MEMORY_INFO info {};
    hr = adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
    if (hr != S_OK || !info.Budget)
        return Fail("local-budget-unavailable", hr);
    fprintf(log, "luid=%08lX:%08lX local_budget=%llu\n", DWORD(luid.HighPart), luid.LowPart, info.Budget);
    if (fflush(log) || ferror(log))
        return Fail("log-unwritable");
    auto verifying = State::Verifying;
    state.compare_exchange_strong(verifying, State::AwaitOriginal);
}

void Summary(FILE* log, const char* status)
{
    constexpr const char* labels[] = { "placed", "checking", "budget", "contention", "metadata", "stopped" };
    static_assert(_countof(labels) == Outcomes);
    UINT64 loTotal = 0, hiTotal = 0;
    fprintf(log, "ms=%llu state=%s hooks=0x%X", GetTickCount64(), status, coverage.installed);
    for (UINT i = 0; i < Outcomes; ++i)
    {
        const auto lo = lower[i].load(), hi = upper[i].load();
        loTotal += lo;
        hiTotal += hi;
        fprintf(log, " %s=%llu lo_%s=%llu hi_%s=%llu", labels[i], lo + hi, labels[i], lo, labels[i], hi);
    }
    fprintf(log,
            " eligible=%llu lo_eligible=%llu hi_eligible=%llu blocks_live=%llu blocks_peak=%llu "
            "resources_live=%llu probes_released=%llu\n",
            loTotal + hiTotal, loTotal, hiTotal, liveHeaps.load(), peakHeaps.load(), livePlaced.load(),
            probesReleased.load());
    fflush(log);
}

DWORD WINAPI Worker(void*)
{
    wchar_t dir[MAX_PATH + 1], path[MAX_PATH + 64];
    const DWORD n = GetTempPathW(_countof(dir), dir);
    FILE* log = nullptr;
    if (n && n < _countof(dir) && swprintf_s(path, L"%sWoWDx12Buffers-%lu.log", dir, GetCurrentProcessId()) > 0)
        log = _wfsopen(path, L"wb", _SH_DENYWR);
    if (!log)
    {
        host->Log(plugin, OptiLog_Error, "Cannot open the buffer allocator log");
        Fail("cannot-open-log");
    }

    const char* last = nullptr;
    bool reported = false;
    for (;;)
    {
        if (queued.exchange(false))
        {
            if (state == State::Verifying)
                Verify(log);
            device->Release(); // The worker borrows one reference only for verification.
        }
        const auto reason = refusal.load();
        if (reason != last && reason && log)
        {
            fprintf(log, "suspended=%s\n", reason);
            fflush(log);
        }
        last = reason;
        const auto phase = state.load();
        if (phase == State::Off || phase == State::Draining)
        {
            // Only the worker waits on the allocator. Calls include tickets crossing an original D3D12 call.
            AcquireSRWLockExclusive(&writer);
            Retire();
            ReleaseSRWLockExclusive(&writer);
            const bool drained =
                !livePlaced.load() && liveHeaps.load() == UINT64(untrackedHeap) && !calls.load() && !queued.load();
            const auto failed = issue.load();
            if (!reported && failed && log)
            {
                fprintf(log, "stop=%s hr=0x%08lX\n", failed, DWORD(issueHr));
                Summary(log, "off");
                reported = true;
            }
            if (returned.exchange(false) && log)
            {
                fprintf(log, "incompatible=%s hr=0x%08lX\n", names[incompatible.load()], DWORD(operationHr));
                fflush(log);
            }
            if (drained)
            {
                if (adapter)
                {
                    adapter->Release();
                    adapter = nullptr;
                }
                if (log)
                    Summary(log, "drained");
                deviceKey = 0;
                auto draining = State::Draining;
                if (!state.compare_exchange_strong(draining, State::Idle))
                {
                    if (log)
                        fclose(log);
                    return 0;
                }
            }
        }
        else if (phase == State::Active || phase == State::AwaitOriginal || phase == State::CheckingOriginal)
        {
            Summary(log, phase == State::Active ? "armed" : "await-original");
            if (ferror(log))
                Fail("log-unwritable");
        }
        WaitForSingleObject(changed, state == State::Idle ? INFINITE : 30000);
    }
}

void Wake()
{
    // Called only after init succeeds and the host has pinned the callbacks' module.
    static std::atomic_flag started;
    if (!started.test_and_set())
    {
        if (HANDLE thread = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr))
            CloseHandle(thread);
        else
        {
            state = State::Off;
            host->Log(plugin, OptiLog_Error, "Could not start the allocator worker");
            if (queued.exchange(false))
                device->Release();
            return;
        }
    }
    SetEvent(changed);
}

void WINAPI Suspend(IUnknown* releasing, const char* reason)
{
    Call call;
    if (releasing && UINT_PTR(releasing) != deviceKey)
        return;
    auto phase = state.load();
    while (phase != State::Off && phase != State::Idle && phase != State::Draining)
        if (state.compare_exchange_weak(phase, State::Draining))
            break;
    if (refusal.exchange(reason) != reason)
    {
        host->Log(plugin, OptiLog_Warn, reason);
        Wake();
    }
}

void WINAPI OnDevice(ID3D12Device* d, const OptiD3D12Coverage* installed)
{
    if (state == State::Off || state == State::Draining)
        return;
    Call call;
    auto phase = state.load();
    if (phase == State::Off || phase == State::Draining)
        return;
    if (!installed || installed->size != sizeof(*installed) || installed->version != OPTI_D3D12_RESOURCES_VERSION)
        return Suspend(nullptr, "coverage-abi-mismatch");
    UINT_PTR key = 0;
    if (phase != State::Idle && UINT_PTR(d) == deviceKey)
        return;
    if (Identity(d, key) != S_OK || !key)
        return Suspend(nullptr, "device-identity");
    if (phase != State::Idle)
    {
        if (deviceKey && deviceKey != key)
            Suspend(nullptr, "device-changed");
        return;
    }
    if (!state.compare_exchange_strong(phase, State::Verifying))
        return;
    refusal = nullptr;
    deviceKey = key;
    device = d;
    device->AddRef();
    coverage = *installed;
    deviceMismatch = 0;
    checkedProperties = false;
    queued = true;
    Wake();
}

constexpr OptiD3D12Callbacks callbacks {
    sizeof(OptiD3D12Callbacks), OPTI_D3D12_RESOURCES_VERSION, OnDevice, Suspend, BeginCreate, Created, Observe, Finish
};
} // namespace

extern "C" __declspec(dllexport) bool OptiPluginInit(const OptiPluginApi* api, OptiPlugin* handle)
{
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, path, _countof(path));
    if (!length || length >= _countof(path))
        return false;
    const auto* slash = wcsrchr(path, L'\\');
    if (!slash || _wcsicmp(slash + 1, L"Wow.exe") != 0)
        return false;
    if (!api || api->version < 4 || !OPTI_API_HAS(api, RegisterD3D12Resources) || !OPTI_API_HAS(api, Log))
    {
        if (OPTI_API_HAS(api, Log))
            api->Log(handle, OptiLog_Warn, "Requires the D3D12 resource callbacks in plugin API v4");
        return false;
    }
    MODULEINFO info {};
    if (!GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(nullptr), &info, sizeof(info)) || !info.SizeOfImage)
        return false;
    imageBase = UINT_PTR(info.lpBaseOfDll);
    imageSize = info.SizeOfImage;
    host = api;
    plugin = handle;
    changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!changed || !host->RegisterD3D12Resources(plugin, &callbacks))
    {
        if (changed)
            CloseHandle(changed);
        host->Log(plugin, OptiLog_Warn, "D3D12 resource registration failed or already in use");
        return false;
    }
    return true;
}
