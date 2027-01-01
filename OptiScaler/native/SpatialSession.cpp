#include "pch.h"
#include "SpatialSession.h"
#include "ScaledUpscaler.h"
#include <Config.h>
#include <State.h>
#include <d3dx/d3dx12.h>
#include <dxgi1_4.h>
#include <hooks/ListHooks.h>
#include <framegen/IFGFeature_Dx12.h>
#include <inputs/FG/Upscaler_Inputs_Dx12.h>
#include <magic_enum.hpp>
#include <resource_tracking/GenericDepth_Dx12.h>
#include <shaders/format_transfer/FT_Dx12.h>

namespace native::fsr1
{
using Microsoft::WRL::ComPtr;
using List = ID3D12GraphicsCommandList;
using Resource = ID3D12Resource;
using Queue = ID3D12CommandQueue;
using Key = ScaledUpscaler::Key;

struct Ledger
{
    struct Entry
    {
        ComPtr<Resource> resource;
        UINT sub;
        D3D12_RESOURCE_STATES base, believed;
    } entries[1024];
    UINT size = 0;
    bool unsafe = false;
    List* list = nullptr;
    Resource *input = nullptr, *output = nullptr, *depth = nullptr;
    ScaledUpscaler* trial = nullptr;

    void Note(const D3D12_RESOURCE_BARRIER& barrier)
    {
        if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
            return;
        const auto& t = barrier.Transition;
        auto* r = t.pResource;
        if (!r || r == input || r == output || r == depth || (trial && trial->IsInput(r)))
            return;
        const auto d = r->GetDesc();
        const bool buffer = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        const bool decay = buffer || (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
        UINT n = 1;
        if (!buffer)
        {
            D3D12_FEATURE_DATA_FORMAT_INFO info { d.Format };
            ComPtr<ID3D12Device> device;
            if (FAILED(r->GetDevice(IID_PPV_ARGS(&device))) ||
                FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info))))
            {
                unsafe = true;
                return;
            }
            n = info.PlaneCount * d.MipLevels *
                (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : d.DepthOrArraySize);
        }
        bool all = t.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        if ((barrier.Flags && t.StateBefore != t.StateAfter) || !n || n > 64 || (!all && t.Subresource >= n))
        {
            unsafe = true;
            return;
        }
        for (UINT sub = all ? 0 : t.Subresource; sub < (all ? n : t.Subresource + 1); ++sub)
        {
            UINT i = 0;
            while (i < size && (entries[i].resource.Get() != r || entries[i].sub != sub))
                ++i;
            if (i == std::size(entries))
            {
                unsafe = true;
                return;
            }
            if (i == size)
                entries[size++] = { r, sub, decay ? D3D12_RESOURCE_STATE_COMMON : t.StateBefore, t.StateBefore };
            entries[i].believed = t.StateAfter;
        }
    }

    void Emit(bool open)
    {
        D3D12_RESOURCE_BARRIER batch[32];
        UINT n = 0;
        for (UINT i = 0; i < size; ++i)
        {
            auto& e = entries[i];
            if (e.base == e.believed)
                continue;
            batch[n++] = CD3DX12_RESOURCE_BARRIER::Transition(e.resource.Get(), open ? e.base : e.believed,
                                                              open ? e.believed : e.base, e.sub);
            if (n == std::size(batch))
            {
                list->ResourceBarrier(n, batch);
                n = 0;
            }
        }
        if (n)
            list->ResourceBarrier(n, batch);
    }
};

static thread_local Ledger* capture = nullptr;
void NoteBarriers(List* list, UINT n, const D3D12_RESOURCE_BARRIER* barriers)
{
    if (capture && list == capture->list)
        for (UINT i = 0; i < n; ++i)
            capture->Note(barriers[i]);
}
void Unsafe(List* list)
{
    if (capture && list == capture->list)
        capture->unsafe = true;
}

// Submission on a thread without CRT TLS may only use Win32, atomics and D3D12.
static constinit SRWLOCK submit = SRWLOCK_INIT;
struct Submission
{
    Submission() { AcquireSRWLockExclusive(&submit); }
    ~Submission() { ReleaseSRWLockExclusive(&submit); }
};
static constinit std::atomic<bool> lost {};
static constinit std::atomic<UINT64> replays {}, stale {}, expired {}, beforeFirst {}, maxFlight {};
struct Generation;
struct Block;
struct Work
{
    Block* block = nullptr;
    Work* next = nullptr;
    ComPtr<Resource> depth;
    UINT64 number = 0;
    std::atomic<UINT> live {};
    std::atomic<bool> executed {};
    IFGFeature_Dx12* fg = nullptr;
    UINT64 fgFrame = 0;
    int fgIndex = -1;
    std::atomic<bool> expired {};
    void Predicate(List* list, bool game);
};

struct Block
{
    static constexpr UINT capacity = 64;
    struct Timeline
    {
        Timeline* next;
        Queue* queue;
        ID3D12Fence* fence;
        UINT64 value, last[capacity];
    };
    Timeline* queues = nullptr;
    Generation* owner;
    std::unique_ptr<Block> next;
    ComPtr<Resource> cells;
    UINT64* values = nullptr;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT step = 0;
    Work work[capacity];

    ~Block()
    {
        if (values)
            cells->Unmap(0, nullptr);
        while (queues)
        {
            auto* q = queues;
            queues = q->next;
            q->queue->Release();
            q->fence->Release();
            HeapFree(GetProcessHeap(), 0, q);
        }
    }
    bool Init(ID3D12Device* d, UINT descriptors)
    {
        const CD3DX12_HEAP_PROPERTIES props(D3D12_HEAP_TYPE_UPLOAD);
        const auto desc = CD3DX12_RESOURCE_DESC::Buffer(capacity * sizeof(UINT64));
        const D3D12_RANGE none {};
        if (FAILED(d->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                              nullptr, IID_PPV_ARGS(&cells))) ||
            FAILED(cells->Map(0, &none, reinterpret_cast<void**>(&values))))
            return false;
        if (!descriptors)
            return true;
        if (descriptors > D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1 / capacity)
            return false;
        D3D12_DESCRIPTOR_HEAP_DESC h { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, descriptors * capacity,
                                       D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
        step = descriptors * d->GetDescriptorHandleIncrementSize(h.Type);
        return SUCCEEDED(d->CreateDescriptorHeap(&h, IID_PPV_ARGS(&heap)));
    }

    bool Done(const Work& w) const
    {
        for (auto* q = queues; q; q = q->next)
        {
            auto value = q->fence->GetCompletedValue();
            if (value == UINT64_MAX)
                lost = true;
            if (lost || value < q->last[&w - work])
                return false;
        }
        return true;
    }

    bool Signal(Queue* queue, Work& w, ID3D12Device* device)
    {
        auto* q = queues;
        while (q && q->queue != queue)
            q = q->next;
        if (!q)
        {
            q = static_cast<Timeline*>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(Timeline)));
            if (!q)
                return false;
            if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&q->fence))))
            {
                HeapFree(GetProcessHeap(), 0, q);
                return false;
            }
            queue->AddRef();
            q->queue = queue;
            q->next = queues;
            queues = q;
        }
        q->last[&w - work] = ++q->value;
        return SUCCEEDED(queue->Signal(q->fence, q->value));
    }
};

void Work::Predicate(List* list, bool game)
{
    list->SetPredication(block->cells.Get(), (this - block->work) * sizeof(UINT64),
                         game ? D3D12_PREDICATION_OP_NOT_EQUAL_ZERO : D3D12_PREDICATION_OP_EQUAL_ZERO);
}

struct Generation
{
    struct Scratch
    {
        Work* owner = nullptr;
        ComPtr<Resource> source, image;
        FT_Dx12::Recording recording;
    } scratch[BUFFER_COUNT];

    Key key;
    UINT64 options = 0, bytes = 0;
    std::shared_ptr<std::atomic<UINT64>> clock;
    std::atomic<UINT> open {};
    std::atomic<bool> reset { true }, unsafe {};
    Ledger ledger;
    NativeProducer producer;
    ScaledUpscaler scaler;
    std::shared_ptr<void> fgOwner = std::make_shared<int>();
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<List> preparation;
    ComPtr<ID3D12Fence> prepared;
    std::unique_ptr<Block> blocks;
    Work* cuts[NativeProducer::kBanks] {};
    UINT cursor = 0;

    bool Fits(const Key& k) const
    {
        return k.device == key.device && k.outputWidth == key.outputWidth && k.outputHeight == key.outputHeight &&
               k.outputFormat == key.outputFormat && k.inputFormat == key.inputFormat && k.hdr == key.hdr &&
               scaler.Accepts(k.width, k.height);
    }
    bool Grow()
    {
        std::unique_ptr<Block> b(new (std::nothrow) Block);
        if (!b || !b->Init(key.device, scaler.DescriptorCount()))
            return false;
        b->owner = this;
        Submission lock;
        b->next = std::move(blocks);
        blocks = std::move(b);
        return true;
    }
    bool Done()
    {
        if (open || prepared || lost || fgOwner.use_count() > 1 || State::Instance().currentFeature == scaler.Feature())
            return false;
        Submission lock;
        for (auto* b = blocks.get(); b; b = b->next.get())
            for (auto* q = b->queues; q; q = q->next)
                if (q->fence->GetCompletedValue() != q->value)
                    return false;
        return !lost;
    }
    void RetireSources()
    {
        // Release game resources outside submit, even when FG stops requesting new captures.
        ComPtr<Resource> retired[BUFFER_COUNT];
        Submission lock;
        for (UINT i = 0; i < std::size(scratch); ++i)
        {
            auto& image = scratch[i];
            auto* w = image.owner;
            if (w && !w->live && w->block->Done(*w))
            {
                retired[i].Swap(image.source);
                image.owner = nullptr;
            }
        }
    }
    bool Reserve()
    {
        UINT free = 0, flight = 0;
        {
            Submission lock;
            for (auto* b = blocks.get(); b; b = b->next.get())
                for (auto& w : b->work)
                    if (w.block && !b->Done(w))
                        ++flight;
                    else if (!w.live)
                        ++free;
        }
        if (flight > maxFlight)
            maxFlight = flight;
        return free >= Block::capacity / 4 || Grow();
    }

    Work* Acquire(UINT slot)
    {
        Work* free = nullptr;
        ComPtr<Resource> retired;
        bool consumed[NativeProducer::kBanks] {}, finished[NativeProducer::kBanks] {};
        {
            Submission lock;
            for (UINT i = 0; i < std::size(cuts); ++i)
            {
                auto* w = cuts[i];
                if (!w || (w->live && clock->load() <= w->number + 8) || !w->block->Done(*w))
                    continue;
                finished[i] = true;
                consumed[i] = w->executed;
                cuts[i] = nullptr;
            }
            for (auto* b = blocks.get(); !free && b; b = b->next.get())
                for (auto& w : b->work)
                    if (!w.live && b->Done(w))
                    {
                        free = &w;
                        for (auto& image : scratch)
                            if (image.owner == &w)
                            {
                                retired.Swap(image.source);
                                image.owner = nullptr;
                            }
                        w.block = b;
                        w.number = ++*clock;
                        w.executed = false;
                        w.expired = false;
                        w.live = 1;
                        w.fgIndex = -1;
                        b->values[&w - b->work] = 1;
                        if (!cuts[slot])
                            cuts[slot] = free;
                        break;
                    }
        }
        for (UINT i = 0; i < std::size(cuts); ++i)
            if (finished[i])
                producer.FinishCut(i, consumed[i]);
        return free;
    }

    bool Prepare(Queue* queue)
    {
        auto* d = key.device;
        if (!producer.PrepareInList(d, key.width, key.height, 1, 2, NativeProducer::InListMode::Compact) ||
            FAILED(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
            FAILED(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                        IID_PPV_ARGS(&preparation))) ||
            FAILED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&prepared))))
            return false;
        const bool previous = std::exchange(ListHooks::forwarding, true);
        ledger.trial = &scaler;
        ledger.list = preparation.Get();
        capture = &ledger;
        bool ok = scaler.Prepare(preparation.Get(), key, producer);
        capture = nullptr;
        ledger.trial = nullptr;
        if (ok && !ledger.unsafe)
            ledger.Emit(false);
        ListHooks::forwarding = previous;
        if (FAILED(preparation->Close()) || !ok || ledger.unsafe || !ledger.size || !Grow())
            return false;
        ID3D12CommandList* batch[] = { preparation.Get() };
        queue->ExecuteCommandLists(1, batch);
        if (FAILED(queue->Signal(prepared.Get(), 1)))
            lost = true;
        return true;
    }
    bool Ready()
    {
        if (!prepared)
            return true;
        const auto done = prepared->GetCompletedValue();
        if (done == UINT64_MAX)
            lost = true;
        if (done != 1)
            return false;
        preparation.Reset();
        allocator.Reset();
        prepared.Reset();
        scaler.FinishPreparation();
        for (UINT i = 0; i < 4; ++i)
            producer.FinishCut(i, false);
        return true;
    }
};

static constinit std::atomic<Work*> pending {};
static constinit std::atomic<UINT64> hudless {}, feeds {}, missingHud {}, delivered {};
static constinit std::atomic<const char*> snapshot { "waiting for EASU" };
static constinit std::atomic<bool> jitter {};
static constinit std::atomic<const void*> currentInput {};
bool Owns(const void* feature) { return feature && feature == currentInput.load(); }
static void Drop(Work* w)
{
    if (!w)
        return;
    auto* g = w->block->owner;
    if (--w->live == 0)
        --g->open;
}

void RetireHudless(Work* uiRead, Queue* submittedTo)
{
    if (!uiRead)
        return;
    if (submittedTo)
    {
        Submission lock;
        if (!uiRead->block->Signal(submittedTo, *uiRead, uiRead->block->owner->key.device))
        {
            lost = true;
            return; // No fence covers this read. Keep its generation pinned.
        }
    }
    Drop(uiRead);
}

void ReleaseRecording(const void* list)
{
    auto* s = lists.Find(list);
    if (!s)
        return;
    Drop(std::exchange(s->sharpen, nullptr));
    for (auto* w = std::exchange(s->work, nullptr); w;)
    {
        auto* g = w->block->owner;
        auto* next = w->next;
        if (!w->executed && !w->expired)
            g->reset = true;
        Drop(w);
        w = next;
    }
}

void STDMETHODCALLTYPE Execute(Queue* queue, UINT count, ID3D12CommandList* const* batch)
{
    auto state = [&](UINT i) { return lists.Find(batch[i]); };
    UINT start = 0;
    for (; start < count; ++start)
        if (auto* s = state(start); s && (s->work || s->sharpen))
            break;
    if (start == count)
        return executeOriginal(queue, count, batch);
    Submission lock;
    auto visit = [&](auto fn)
    {
        for (UINT i = start; i < count; ++i)
            if (auto* s = state(i))
            {
                for (auto* w = s->work; w; w = w->next)
                    fn(w, true);
                if (s->sharpen)
                    fn(s->sharpen, false);
            }
    };
    visit(
        [&](Work* w, bool primary)
        {
            auto& b = *w->block;
            auto& g = *b.owner;
            if (!w->expired && (g.clock->load() > w->number + 8 || g.unsafe))
            {
                b.values[w - b.work] = 0;
                w->expired = true;
                if (primary && !w->executed)
                    ++beforeFirst;
            }
            if (!primary)
                return;
            if (w->expired)
            {
                ++stale;
                ++expired;
            }
            else if (w->executed.exchange(true))
            {
                ++replays;
                g.reset = true;
            }
        });
    executeOriginal(queue, count, batch);
    visit(
        [&](Work* w, bool)
        {
            if (!w->block->Signal(queue, *w, w->block->owner->key.device))
                lost = true;
        });
}

// Only Present owns generations. Recording pins the published pointer before releasing publication.
static std::mutex publication, recording;
static constinit std::atomic<Generation*> published {};
bool SessionActive() { return published.load(std::memory_order_relaxed) != nullptr; }
static Key request {};
static UINT matches = 0;
static bool fits = false;
static constinit std::atomic<const char*> off {};
static constinit std::atomic<UINT64> replaced {}, transitional {}, defects {}, reused {}, frames {};
static constinit std::atomic<UINT> refusals[size_t(Refusal::Count)] {};

void Refused(Refusal reason) { ++refusals[size_t(reason)]; }

static void Stop(const char* reason)
{
    const char* empty = nullptr;
    if (off.compare_exchange_strong(empty, reason))
        LOG_WARN("FSR1: disabled for this configuration: {}", reason);
}

static void Feed(List* list, Generation& g, Work& w)
{
    auto& state = State::Instance();
    currentInput = static_cast<IFeature*>(g.scaler.Feature());
    state.currentFeature = g.scaler.Feature();
    auto* fg = state.currentFG;
    if (!fg || state.activeFgInput != FGInput::Upscaler || state.isShuttingDown || !Config::Instance()->IsFGEnabled())
        return;
    UpscalerInputsDx12::Init(g.key.device);
    constexpr auto source = UpscalerInputsDx12::Source::Spatial;
    UpscalerInputsDx12::UpscaleStart(list, g.scaler.Parameters(), g.scaler.Feature(), source);
    fg->PinInput(g.fgOwner);
    UpscalerInputsDx12::UpscaleEnd(list, g.scaler.Parameters(), g.scaler.Feature(), source);
    ++feeds;
    if (!Config::Instance()->FGDisableHudless.value_or_default() && fg->IsActive() && !fg->IsPaused())
    {
        w.fg = fg;
        w.fgFrame = fg->FrameCount();
        w.fgIndex = fg->GetIndex();
        ++w.live;
        if (auto* missed = pending.exchange(&w))
        {
            ++missingHud;
            Drop(missed);
        }
    }
}

bool RecordHudless(ListState& s, List* list, Resource* source, List* ui, FT_Dx12& transfer, Work*& uiRead)
{
    if (uiRead || ui == list || lost || ui->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return false;

    auto* w = s.hudless;
    auto& g = *w->block->owner;
    Generation::Scratch* slot = nullptr;
    {
        Submission lock;
        for (auto& candidate : g.scratch)
        {
            auto* prior = candidate.owner;
            if (prior && (prior->live || !prior->block->Done(*prior)))
                continue;
            slot = &candidate;
            slot->owner = w;
            break;
        }
    }
    if (!slot || lost)
        return false;

    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (!slot->image)
    {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support { DXGI_FORMAT_B8G8R8A8_UNORM };
        if (FAILED(s.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
            !(support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) ||
            !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
            return false;
        ScopedSkipHeapCapture skip;
        auto& heap = slot->recording.heap;
        if (!heap.GetHeapCSU() && !heap.Initialize(s.device, 1, 1, 0))
            return false;
        const CD3DX12_HEAP_PROPERTIES props(D3D12_HEAP_TYPE_DEFAULT);
        const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(support.Format, g.key.outputWidth, g.key.outputHeight, 1, 1, 1,
                                                       0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (FAILED(s.device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, uav, nullptr,
                                                     IID_PPV_ARGS(&slot->image))))
            return false;
    }

    ++w->live;
    uiRead = w;
    slot->source = source;
    auto* image = slot->image.Get();
    // Replays use the same predicate as the old copy. Order consecutive writes to the private UAV.
    D3D12_RESOURCE_BARRIER before[] = { CD3DX12_RESOURCE_BARRIER::UAV(image),
                                        CD3DX12_RESOURCE_BARRIER::Transition(
                                            source, s.copyState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) };
    list->ResourceBarrier(2, before);
    transfer.Record(list, source, image, slot->recording);
    std::swap(before[1].Transition.StateBefore, before[1].Transition.StateAfter);
    list->ResourceBarrier(1, &before[1]);
    if (!s.compute.signature)
        list->SetComputeRootSignature(nullptr);
    EmitRestore(s, list);

    D3D12_RESOURCE_BARRIER copy[] = {
        CD3DX12_RESOURCE_BARRIER::Transition(image, uav, D3D12_RESOURCE_STATE_COPY_SOURCE),
        CD3DX12_RESOURCE_BARRIER::Transition(transfer.Buffer(), uav, D3D12_RESOURCE_STATE_COPY_DEST)
    };
    ui->ResourceBarrier(2, copy);
    ui->CopyResource(transfer.Buffer(), image);
    for (auto& barrier : copy)
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    ui->ResourceBarrier(2, copy);
    return true;
}

void HandHudless(List* list, ListState& s)
{
    auto* resource = std::exchange(s.copyAfterDraw, nullptr);
    auto& state = State::Instance();
    auto* fg = state.currentFG;
    if (!resource || !fg || !fg->IsActive() || fg->IsPaused() || state.isShuttingDown || s.predicated || s.inRenderPass)
        return;
    auto* w = pending.exchange(nullptr);
    if (!w)
        return;
    const auto desc = resource->GetDesc();
    const auto& g = *w->block->owner;
    if (g.key.device != s.device || desc.Width != g.key.outputWidth || desc.Height != g.key.outputHeight ||
        (s.work != w && s.sharpen))
    {
        ++missingHud;
        Drop(w);
        return;
    }
    if (s.work == w)
        Drop(w);
    else
        s.sharpen = w; // A separate RCAS list keeps the original predication cell through its own fence.
    Dx12Resource image {};
    image.type = FG_ResourceType::HudlessColor;
    image.cmdList = list;
    image.state = s.copyState;
    image.resource = resource;
    image.width = desc.Width;
    image.height = desc.Height;
    image.frameIndex = w->fgIndex;
    image.validity = FG_ResourceValidity::ValidButMakeCopy;
    if (s.canTransfer && fg == w->fg && fg->FrameCount() == w->fgFrame && fg->GetIndex() == w->fgIndex &&
        state.activeFgInput == FGInput::Upscaler && state.activeFgOutput == FGOutput::FSRFG &&
        state.swapchainInteropApi == SwapchainInteropApi::None && !state.hdrOutputActive &&
        state.outputColorSpace.transfer == ColorTransfer::SRGB)
        s.hudless = w;
    w->Predicate(list, false);
    if (fg->SetResource(&image))
        ++hudless;
    else
        ++missingHud;
    s.hudless = nullptr;
    list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
}

void Replace(List* list, ListState& s, const Plan& p)
{
    auto& state = State::Instance();
    if (state.isShuttingDown || (state.currentFG && state.currentFG->Mutex.getOwner() == 1))
    {
        ++transitional;
        return;
    }
    const UINT width = p.inputRect.right - p.inputRect.left, height = p.inputRect.bottom - p.inputRect.top;
    auto backend = Config::Instance()->Dx12Upscaler.value_or_default();
    if (backend == Upscaler::DLSSD)
        backend = Upscaler::DLSS;
    const Key key {
        s.device, backend, width, height, p.box.right, p.box.bottom, p.input.format, p.outputFormat, false
    };
    Generation* g;
    {
        std::lock_guard lock(publication);
        g = published;
        const bool compatible = g && g->Fits(key);
        if (!matches || (compatible && !fits))
        {
            request = key;
            matches = 0;
        }
        fits |= compatible;
        if (key == request)
            ++matches;
        if (!compatible || off.load() || lost || g->unsafe)
        {
            ++transitional;
            return;
        }
        ++g->open;
    }

    std::lock_guard serial(recording);
    const UINT slot = g->cursor++ % NativeProducer::kBanks;
    auto* w = !lost && !g->unsafe ? g->Acquire(slot) : nullptr;
    if (!w)
    {
        --g->open;
        ++defects;
        Stop("recording storage unavailable");
        return;
    }
    w->next = std::exchange(s.work, w);
    auto& block = *w->block;
    const auto index = UINT(w - block.work);
    FrameInput in;
    in.picture = p.input.resource;
    in.pictureState = p.inputState;
    in.pictureFormat = p.input.format;
    in.width = width;
    in.height = height;
    in.cutHint = g->reset.exchange(false);
    const OpticalFlowDx12::Region region {
        UINT(p.inputRect.left), UINT(p.inputRect.top), width, height, slot, p.jitterX, p.jitterY
    };
    auto& ledger = g->ledger;
    ledger.list = list;
    ledger.input = in.picture;
    ledger.output = p.output.resource;
    ledger.Emit(true);
    w->Predicate(list, false);
    auto depth = GenericDepthDx12::CopyThisFrame(list);
    w->depth.Attach(depth.resource);
    ledger.depth = depth.resource;
    if (depth.resource && depth.width == p.inputDesc.Width && depth.height == p.inputDesc.Height)
    {
        in.depth[0] = depth.resource;
        in.depthCount = 1;
        in.depthView = depth.viewFormat;
        in.depthWidth = depth.width;
        in.depthHeight = depth.height;
        in.depthReversed = depth.reversed;
        in.depthState = depth.state;
    }
    capture = &ledger;
    auto result = g->producer.RecordInList(
        list, in, region, [&](List* cmd, const NativeFrame& src)
        { return g->scaler.Record(cmd, src, region, { block.heap.Get(), index * block.step }); });
    capture = nullptr;
    if (result.nativeRan && !ledger.unsafe)
    {
        auto* output = g->scaler.Output();
        const auto arrival =
            p.shape == Shape::Dispatch ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET;
        D3D12_RESOURCE_BARRIER barriers[] = {
            CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                 D3D12_RESOURCE_STATE_COPY_SOURCE),
            CD3DX12_RESOURCE_BARRIER::Transition(p.output.resource, arrival, D3D12_RESOURCE_STATE_COPY_DEST, 0)
        };
        list->ResourceBarrier(2, barriers);
        const CD3DX12_TEXTURE_COPY_LOCATION from(output, 0), to(p.output.resource, 0);
        list->CopyTextureRegion(&to, 0, 0, 0, &from, &p.box);
        for (auto& barrier : barriers)
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(2, barriers);
        Feed(list, *g, *w);
        ++replaced;
        ++delivered;
    }
    else
    {
        ++defects;
        g->unsafe = true;
        block.values[index] = 0;
        w->expired = true;
        Stop(ledger.unsafe ? "unsafe backend" : result.stoppedAt ? result.stoppedAt : "producer or upscaler failed");
    }
    list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    ledger.Emit(false);
    EmitRestore(s, list);
    w->Predicate(list, true);
}

static UINT64 Options()
{
    auto& c = *Config::Instance();
    UINT64 v = UINT(c.Dx12Upscaler.value_or_default());
    auto add = [&](UINT x) { v = (v ^ x) * 1099511628211ull; };
    add(c.FfxUpscalerIndex.value_or_default());
    add(c.NetworkModel.value_or(-1));
    add(c.RcasEnabled.value_or_default());
    add(c.OverrideSharpness.value_or_default());
    add(std::bit_cast<UINT>(c.Sharpness.value_or_default()));
    add(UINT(c.SharpnessShader.value_or_default()));
    add(c.OptiSharpenModel.value_or_default());
    add(c.MotionSharpnessEnabled.value_or_default());
    add(c.OverlayMenu.value_or_default());
    add(c.OutputScalingEnabled.value_or_default());
    add(c.MagnifierEnabled.value_or_default());
    return v;
}

struct Session
{
    // Keep at most one older generation resident. Never evict resources named by a live list.
    std::unique_ptr<Generation> active, other;
    Key seen {}, denied {};
    UINT64 options = 0, changed = 0, last = 0, failures[3] {};
    UINT streak = 0, attempts = 0;
    bool enabled = false, running = false, limited = false, reclaimable = false;
    bool hdr = false, fgRunning = false, lastTransition = true, switching = false;
    UINT64 fgActive = 0, fgPauses = 0, fgDefects = 0;
    void Publish(Generation* g)
    {
        std::lock_guard lock(publication);
        published = g;
        if (g)
            g->reset = true;
    }
    bool Block(const Key& key, const char* why, bool waitForSpace = false)
    {
        denied = key;
        limited = true;
        reclaimable = waitForSpace;
        if (active && active->Fits(key) && !active->unsafe && !lost)
        {
            LOG_WARN("FSR1: keeping the current upscaler: {}", why);
            return true;
        }
        running = false;
        Stop(why);
        Publish(nullptr);
        return false;
    }
    bool Build(Queue* queue, const Key& key)
    try
    {
        ComPtr<ID3D12Device> device;
        if (!queue || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
            FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || device.Get() != key.device)
            return Block(key, "no matching direct queue");
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter3> adapter;
        DXGI_QUERY_VIDEO_MEMORY_INFO before {}, after {};
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
            FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) ||
            FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &before)) ||
            before.CurrentUsage >= before.Budget)
            return Block(key, "no available local video memory budget");
        auto next = std::make_unique<Generation>();
        next->key = key;
        next->options = options;
        next->clock =
            active && active->key.device == key.device ? active->clock : std::make_shared<std::atomic<UINT64>>();
        if (!next->Prepare(queue))
            return Block(key, next->ledger.unsafe ? "unsafe backend rehearsal" : "generation preparation failed");
        other = std::move(next);
        if (lost)
            return false;
        if (FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &after)) ||
            after.CurrentUsage > after.Budget)
        {
            other->unsafe = true;
            return Block(key, "generation exceeds local video memory budget");
        }
        other->bytes = after.CurrentUsage - std::min(before.CurrentUsage, after.CurrentUsage);
        LOG_INFO("FSR1: rehearsed {}x{} to {}x{}, {} states, local usage delta {} MiB", key.width, key.height,
                 key.outputWidth, key.outputHeight, other->ledger.size, other->bytes >> 20);
        return true;
    }
    catch (const std::bad_alloc&)
    {
        return Block(key, "not enough memory to prepare a generation");
    }
    void Defect(UINT64 frame, UINT64 n, const char* why)
    {
        if (!n)
            return;
        LOG_WARN("FSR1: {} game passes outside a transition: {}", n, why);
        defects += n;
        for (UINT i = 0; i < std::min<UINT64>(n, 3); ++i)
        {
            failures[0] = failures[1];
            failures[1] = failures[2];
            failures[2] = frame;
        }
        if (failures[0] && frame - failures[0] < 600)
            Stop(why);
    }
    void Rejections(UINT64 frame)
    {
        for (UINT i = 1; i < UINT(Refusal::Count); ++i)
        {
            const auto n = refusals[i].exchange(0);
            if (!n)
                continue;
            const auto why = Refusal(i);
            const char* text = magic_enum::enum_name(why).data();
            if (why == Refusal::GameUpscaler)
            {
                running = false;
                Publish(nullptr);
                transitional += n;
                continue;
            }
            if (running)
                Defect(frame, n, text);
            else
                transitional += n;
            if (why == Refusal::Settings)
                Stop("requires the overlay menu, Output Scaling off and Magnifier off");
            else if (why != Refusal::NoTls && why != Refusal::InputUnresolved && why != Refusal::OutputUnresolved &&
                     why != Refusal::Incomplete && why != Refusal::InputState && why != Refusal::Constants &&
                     why != Refusal::RectUnknown)
                Stop(text);
        }
        // A submitted expired draw might be visible; only a game capture can establish that it was presented.
        Defect(frame, stale.exchange(0), "late submission");
    }
    bool Advance(Queue* queue, UINT64 frame, UINT64 passes, bool enable, bool highRange)
    {
        Key key;
        UINT count;
        bool served;
        {
            std::lock_guard lock(publication);
            key = request;
            count = std::exchange(matches, 0);
            served = std::exchange(fits, false);
        }
        if (lost)
        {
            Stop("device removed or Signal failed; retaining all resources");
            Publish(nullptr);
            return false;
        }
        if (active)
            active->RetireSources();
        if (other)
            other->RetireSources();
        switching = !running || !passes || (count && !served);
        const auto settings = Options();
        if (other && other->Ready() && other->Done() &&
            (other->unsafe || !enable || !other->Fits(key) || other->options != settings ||
             (last && GetTickCount64() - last >= 30000)))
        {
            other.reset();
            if (limited && reclaimable && denied == key)
            {
                off = nullptr;
                limited = false;
            }
        }
        if (settings != options || enable != enabled || highRange != hdr || (limited && count && !(key == denied)))
        {
            hdr = highRange;
            enabled = enable;
            options = settings;
            limited = false;
            attempts = streak = 0;
            failures[0] = failures[1] = failures[2] = 0;
            off = nullptr;
        }
        if (passes)
        {
            last = GetTickCount64();
            ++frames;
        }
        Rejections(frame);
        if (enabled && hdr)
            Stop("hdr-unknown");
        if (!running)
        {
            attempts += UINT(passes);
            if (attempts >= 60)
                Stop(count > 1 ? "multiple views" : "no stable pass in 60 attempts");
        }
        if (!enable || off.load() || !last || GetTickCount64() - last >= 30000)
        {
            Publish(nullptr);
            running = false;
            auto& current = State::Instance().currentFeature;
            if ((active && current == active->scaler.Feature()) || (other && current == other->scaler.Feature()))
                current = nullptr;
            currentInput = nullptr;
            if (active && active->Done())
                active.reset();
            return false;
        }
        lists.Reserve();
        if (!count)
        {
            if (active)
                active->reset = true;
            streak = 0;
            return running;
        }
        if (active && !active->Reserve())
        {
            Stop("cannot grow recording storage");
            Publish(nullptr);
            running = false;
            return false;
        }
        if (running && served && active && active->options == options)
            return true;
        if (limited && denied == key)
            return running;
        if (key != seen && !(other && other->Fits(key) && other->options == options))
        {
            streak = 0;
            seen = key;
        }
        ++streak;
        if (!running && count != 1)
            streak = 0;
        if (active && active->Fits(key) && active->options == options && !active->unsafe)
        {
            if (running || streak >= 3)
            {
                Publish(active.get());
                running = true;
            }
            return true;
        }
        const auto needed = !active || served || (other && other->Fits(key)) ? 1u : frame - changed < 60 ? 8u : 2u;
        if (streak < needed)
            return true;
        if (other && (!other->Fits(key) || other->options != options || other->unsafe))
            return Block(key, "one previous generation is still referenced; return to its settings or restart", true);
        if (!other)
        {
            if (!Build(queue, key))
                return false;
            if (limited)
                return running;
        }
        if (!other || !other->Ready() || (!running && streak < 3))
            return true;
        if (!other->Reserve())
            return Block(key, "cannot reserve cells for the previous generation");
        Publish(other.get());
        active.swap(other);
        changed = frame;
        running = true;
        streak = attempts = 0;
        return true;
    }
};

const char* Snapshot() { return snapshot.load(); }
bool JitterEnabled() { return jitter && !off.load(); }

bool Present(Queue* queue, UINT64 frame, UINT64 passes, bool enabled, bool hdr)
{
    // D3D12 objects cannot be released by a static destructor under the loader lock.
    static Session* session = new Session;
    if (auto* missed = pending.exchange(nullptr))
    {
        ++missingHud;
        Drop(missed);
    }
    const bool own = session->Advance(queue, frame, passes, enabled, hdr);
    const bool transition = !own || session->switching;
    jitter = own && session->running && passes && session->active && !session->active->unsafe;
    snapshot = off.load() ? off.load() : !enabled ? "off" : transition ? "transition" : "active";
    auto* fg = State::Instance().currentFG;
    const auto recorded = delivered.exchange(0);
    const bool running =
        fg && fg->IsActive() && !fg->IsPaused() && State::Instance().activeFgInput == FGInput::Upscaler;
    if (session->fgRunning && running && !recorded && !transition)
    {
        ++session->fgDefects;
        LOG_WARN("FSR1: no FG input outside a transition");
    }
    if (running)
        ++session->fgActive;
    else if (session->fgRunning)
    {
        if (transition || session->lastTransition)
            ++session->fgPauses;
        else
        {
            ++session->fgDefects;
            LOG_WARN("FSR1: frame generation stopped outside a transition");
        }
    }
    session->fgRunning = running;
    session->lastTransition = transition;
    if (frame % 600 == 0)
    {
        auto* a = session->active.get();
        auto* b = session->other.get();
        LOG_INFO("FSR1: FG active={} pauses during transition={} unexpected stops={} feeds={} HUD-less delivered={} "
                 "missed={}",
                 std::exchange(session->fgActive, 0), std::exchange(session->fgPauses, 0),
                 std::exchange(session->fgDefects, 0), feeds.exchange(0), hudless.exchange(0), missingHud.exchange(0));
        LOG_INFO(
            "FSR1: presents={} EASU={} replaced={} transition={} defects={} reused rects={} max in flight={} "
            "replay={} expired={} expired before first={} generations={} previous={} recordings={} local delta={} MiB",
            frame, frames.exchange(0), replaced.exchange(0), transitional.exchange(0), defects.exchange(0),
            reused.exchange(0), maxFlight.exchange(0), replays.exchange(0), expired.exchange(0),
            beforeFirst.exchange(0), int(a != nullptr) + int(b != nullptr), b && !b->prepared,
            (a ? a->open.load() : 0) + (b ? b->open.load() : 0), ((a ? a->bytes : 0) + (b ? b->bytes : 0)) >> 20);
    }
    return own;
}
void ReusedRect() { ++reused; }
} // namespace native::fsr1
