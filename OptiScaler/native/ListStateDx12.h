#pragma once
#include "DescriptorTrackerDx12.h"
#include <atomic>
#include <bit>
#include <cstring>
#include <new>

namespace native
{
namespace fsr1
{
struct Work;
}
struct Side
{
    using Kind = descriptors::Kind;
    struct Argument
    {
        Kind kind;
        UINT64 value;
    } args[64] {};
    struct Constant
    {
        uint8_t parameter, offset;
        uint32_t value;
    } constants[64] {};
    ID3D12RootSignature* signature = nullptr;
    UINT count = 0;
    uint64_t set = 0, tables = 0;
    bool incomplete = false;

    void Bind(ID3D12RootSignature* rs)
    {
        if (signature == rs)
            return;
        signature = rs;
        count = 0;
        set = tables = 0;
        incomplete = false;
    }

    void Set(UINT index, Kind kind, UINT64 value)
    {
        if (index >= 64)
        {
            incomplete = true;
            return;
        }
        args[index] = { kind, value };
        const auto mask = 1ull << index;
        set |= mask;
        if (kind == Kind::None)
            tables |= mask;
        else
            tables &= ~mask;
    }

    void SetConstants(UINT index, UINT n, const void* data, UINT offset)
    {
        if (index >= 64 || offset >= 64 || n > 64 - offset || !data)
        {
            incomplete = true;
            return;
        }
        for (UINT i = 0; i < n; ++i)
        {
            UINT j = 0;
            while (j < count && (constants[j].parameter != index || constants[j].offset != offset + i))
                ++j;
            if (j == 64)
            {
                incomplete = true;
                return;
            }
            if (j == count)
                ++count;
            auto& c = constants[j];
            c.parameter = uint8_t(index);
            c.offset = uint8_t(offset + i);
            std::memcpy(&c.value, static_cast<const uint8_t*>(data) + i * 4, 4);
        }
    }

    UINT Read(UINT parameter, UINT* out) const
    {
        unsigned mask = 0;
        for (UINT j = 0; j < count; ++j)
        {
            const auto& c = constants[j];
            if (c.parameter == parameter && c.offset < 16)
            {
                mask |= 1u << c.offset;
                out[c.offset] = c.value;
            }
        }
        return std::countr_one(mask);
    }

    template <class List> void Restore(List* list, bool compute) const
    {
        if (!signature)
            return;
        if (compute)
            list->SetComputeRootSignature(signature);
        else
            list->SetGraphicsRootSignature(signature);
        for (auto mask = set; mask; mask &= mask - 1)
        {
            const UINT i = std::countr_zero(mask);
            const auto [kind, v] = args[i];
            switch (kind)
            {
            case Kind::None:
                if (compute)
                    list->SetComputeRootDescriptorTable(i, { v });
                else
                    list->SetGraphicsRootDescriptorTable(i, { v });
                break;
            case Kind::Srv:
                if (compute)
                    list->SetComputeRootShaderResourceView(i, v);
                else
                    list->SetGraphicsRootShaderResourceView(i, v);
                break;
            case Kind::Uav:
                if (compute)
                    list->SetComputeRootUnorderedAccessView(i, v);
                else
                    list->SetGraphicsRootUnorderedAccessView(i, v);
                break;
            case Kind::Cbv:
                if (compute)
                    list->SetComputeRootConstantBufferView(i, v);
                else
                    list->SetGraphicsRootConstantBufferView(i, v);
                break;
            default:
                break;
            }
        }
        for (UINT j = 0; j < count; ++j)
        {
            const auto& c = constants[j];
            if (compute)
                list->SetComputeRoot32BitConstant(c.parameter, c.value, c.offset);
            else
                list->SetGraphicsRoot32BitConstant(c.parameter, c.value, c.offset);
        }
    }
};

struct ListState
{
    fsr1::Work* work = nullptr;
    fsr1::Work* sharpen = nullptr;
    fsr1::Work* hudless = nullptr; // Only during the game's synchronous SetResource.
    bool canTransfer = false;
    ID3D12Resource* copyAfterDraw = nullptr;
    D3D12_RESOURCE_STATES copyState {};
    bool jitterChosen = false;
    uint64_t frame = 0;
    float jitterX = 0, jitterY = 0;
    bool moved = false;
    DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN;
    ID3D12Resource* lastOutput = nullptr;
    ID3D12Device* device = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* heaps[2] {};
    UINT heapCount = 0;
    descriptors::Heap views;
    Side graphics, compute;
    descriptors::View rtv, dsv;
    D3D12_VIEWPORT viewport {};
    D3D12_RECT scissor {};
    UINT viewportCount = 0, scissorCount = 0, renderTargetCount = 0;
    bool afterBundle = false, inRenderPass = false, predicated = false, unknownDepth = false, incomplete = false;
    struct Transition
    {
        ID3D12Resource* resource;
        UINT subresource;
        D3D12_RESOURCE_STATES after;
        bool enhanced, pending;
    } transitions[8] {};
    UINT transitionCount = 0;

    const Transition* Last(ID3D12Resource* resource) const
    {
        for (UINT i = 0; i < 8 && i < transitionCount; ++i)
        {
            const auto& t = transitions[(transitionCount - 1 - i) & 7];
            if (t.resource == resource && (!t.subresource || t.subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES))
                return &t;
        }
        return nullptr;
    }

    void SetHeaps(UINT n, ID3D12DescriptorHeap* const* h)
    {
        if (n > 2 || (n && !h))
        {
            incomplete = true;
            return;
        }
        if (n == heapCount && (!n || heaps[0] == h[0]) && (n < 2 || heaps[1] == h[1]))
            return;
        graphics.set &= ~graphics.tables;
        compute.set &= ~compute.tables;
        graphics.tables = compute.tables = 0;
        heapCount = n;
        views = {};
        for (UINT i = 0; i < n; ++i)
        {
            heaps[i] = h[i];
            auto d = h[i]->GetDesc();
            if (d.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
                views = { h[i]->GetCPUDescriptorHandleForHeapStart().ptr,
                          h[i]->GetGPUDescriptorHandleForHeapStart().ptr,
                          device->GetDescriptorHandleIncrementSize(d.Type), d.NumDescriptors };
        }
    }

    void Targets(UINT n, const descriptors::Cpu* color, const descriptors::Cpu* depth)
    {
        renderTargetCount = n;
        rtv = n && color ? descriptors::Lookup(device, *color, D3D12_DESCRIPTOR_HEAP_TYPE_RTV) : descriptors::View {};
        dsv = depth ? descriptors::Lookup(device, *depth, D3D12_DESCRIPTOR_HEAP_TYPE_DSV) : descriptors::View {};
        unknownDepth = depth && !dsv.resource;
    }
};

template <class List> void EmitRestore(const ListState& s, List* list)
{
    if (s.heapCount)
        list->SetDescriptorHeaps(s.heapCount, s.heaps);
    s.graphics.Restore(list, false);
    s.compute.Restore(list, true);
    if (s.pso)
        list->SetPipelineState(s.pso);
}
// One thread records each list. Find only publishes the entry; reading another thread's live fields is not safe.
class ListStateTable
{
    struct Entry
    {
        std::atomic<const void*> key {};
        Entry* next = nullptr;
        ListState state;
    };
    static constexpr size_t kStride = (sizeof(Entry) + 4095) & ~size_t { 4095 };
    static constexpr size_t kBytes = 64 * 1024 * 1024;
    static uint32_t Home(const void* list)
    {
        return uint32_t((uint64_t(uintptr_t(list)) * 0x9E3779B97F4A7C15ull) >> 54);
    }
    static const void* Tombstone() { return reinterpret_cast<const void*>(uintptr_t { 1 }); }
    Entry* EntryOf(const void* list) const
    {
        if (!list || list == Tombstone())
            return nullptr;
        for (Entry* e = _buckets[Home(list)].load(std::memory_order_acquire); e; e = e->next)
            if (e->key.load(std::memory_order_acquire) == list)
                return e;
        return nullptr;
    }

  public:
    ListState* Find(const void* list)
    {
        Entry* e = EntryOf(list);
        return e ? &e->state : nullptr;
    }
    ListState* Acquire(const void* list)
    {
        if (!list || list == Tombstone())
            return nullptr;
        if (ListState* s = Find(list))
            return s;
        auto& bucket = _buckets[Home(list)];
        for (Entry* e = bucket.load(std::memory_order_acquire); e; e = e->next)
        {
            const void* key = Tombstone();
            if (!e->key.compare_exchange_strong(key, reinterpret_cast<const void*>(uintptr_t { 2 }),
                                                std::memory_order_acq_rel))
                continue;
            e->state = ListState {};
            e->key.store(list, std::memory_order_release);
            _used.fetch_add(1, std::memory_order_relaxed);
            return &e->state;
        }
        auto* slab = _slab.load(std::memory_order_acquire);
        if (!slab && !(slab = Grow()))
            return Miss();
        const size_t at = slab->next.fetch_add(kStride, std::memory_order_relaxed);
        auto* address = reinterpret_cast<unsigned char*>(slab) + at;
        if (at > kBytes - kStride || !VirtualAlloc(address, kStride, MEM_COMMIT, PAGE_READWRITE))
            return Miss();
        auto* e = new (address) Entry {};
        e->key.store(list, std::memory_order_relaxed);
        Entry* head = bucket.load(std::memory_order_relaxed);
        do
        {
            e->next = head;
        } while (!bucket.compare_exchange_weak(head, e, std::memory_order_release, std::memory_order_relaxed));
        _used.fetch_add(1, std::memory_order_relaxed);
        return &e->state;
    }
    void Begin(const void* list, ID3D12PipelineState* pso = nullptr)
    {
        if (ListState* s = Acquire(list))
        {
            *s = ListState {};
            s->pso = pso;
        }
    }
    void Forget(const void* list)
    {
        if (Entry* e = EntryOf(list))
        {
            e->key.store(Tombstone(), std::memory_order_release);
            _used.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    int Used() const { return _used.load(std::memory_order_relaxed); }
    void Reserve()
    {
        if (auto* slab = _slab.load(); slab && slab->next.load() >= kBytes * 3 / 4)
            Grow(slab);
    }
    uint32_t TakeUntracked() { return _untracked.exchange(0, std::memory_order_relaxed); }

  private:
    ListState* Miss()
    {
        _untracked.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    std::atomic<Entry*> _buckets[1024] {};
    struct Slab
    {
        std::atomic<size_t> next { 4096 };
    };
    // Entries in previous slabs remain reachable from their buckets for the life of the hooks.
    Slab* Grow(Slab* old = nullptr)
    {
        void* p = VirtualAlloc(nullptr, kBytes, MEM_RESERVE, PAGE_READWRITE);
        if (!p || !VirtualAlloc(p, 4096, MEM_COMMIT, PAGE_READWRITE))
        {
            if (p)
                VirtualFree(p, 0, MEM_RELEASE);
            return old;
        }
        auto* slab = new (p) Slab {};
        if (_slab.compare_exchange_strong(old, slab))
            return slab;
        VirtualFree(p, 0, MEM_RELEASE);
        return old;
    }
    std::atomic<Slab*> _slab {};
    std::atomic<int> _used {};
    std::atomic<uint32_t> _untracked {};
};

} // namespace native
