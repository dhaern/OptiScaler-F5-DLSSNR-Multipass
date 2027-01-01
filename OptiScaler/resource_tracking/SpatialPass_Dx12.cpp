#include "pch.h"
#include "SpatialPass_Dx12.h"
#include "GenericDepth_Dx12.h"
#include <Config.h>
#include <dlssnr/DlssNr_StreamlinePicture.h>
#include <State.h>
#include <Util.h>
#include <framegen/IFGFeature_Dx12.h>
#include <hooks/Hook_Utils.h>
#include <hooks/ListHooks.h>
#include <magic_enum.hpp>
#include <native/DepthFinderCore.h>
#include <native/ListStateDx12.h>
#include <native/SpatialPipeline.h>
#include <native/SpatialSession.h>
#include <wrl/client.h>

namespace SpatialPassDx12
{
namespace
{
using namespace native;
using namespace native::fsr1;
using List = ID3D12GraphicsCommandList;
using Kind = descriptors::Kind;
using Microsoft::WRL::ComPtr;
constinit std::atomic<uint64_t> frame { 1 }, easu {}, rcas {}, inferred {}, resolved {}, hudless {}, seenLists {},
    geometry {};
constinit std::atomic<uint64_t> rejected[size_t(Refusal::Count)] {};
constinit std::atomic<UINT> renderWidth {}, renderHeight {};
constinit std::atomic<UINT> displayWidth {};
constinit std::atomic<DXGI_FORMAT> depthFormat {};

struct Mapped
{
    std::atomic<ID3D12Resource*> object {};
    std::atomic<const uint8_t*> data {};
    std::atomic<UINT64> va {}, bytes {};
    std::atomic<UINT> maps {};
};
constinit Mapped mapped[4096] {};
constinit std::atomic<UINT> highWater {};

bool ReadMapped(UINT64 address, void* out, UINT bytes)
{
    const UINT n = highWater.load();
    for (UINT i = 0; i < n; ++i)
    {
        auto& m = mapped[i];
        auto* resource = m.object.load();
        if (!resource)
            continue;
        const auto start = m.va.load(), size = m.bytes.load();
        if (address < start || address - start > size || bytes > size - (address - start))
            continue;
        auto* data = m.data.load();
        SIZE_T read = 0;
        // An optional read can race Unmap or the last Release.
        return data && ReadProcessMemory(GetCurrentProcess(), data + (address - start), out, bytes, &read) &&
               read == bytes && m.object.load() == resource && m.va.load() == start && m.data.load() == data;
    }
    return false;
}

// Object-private notification also covers destruction inside the runtime without a public Release call.
class Lifetime final : public IUnknown
{
    std::atomic<ULONG> refs { 1 };
    ID3D12Object* owner;
    Mapped* map;
    explicit Lifetime(ID3D12Object* object, Mapped* m) : owner(object), map(m) {}

  public:
    static bool Watch(ID3D12Object* object, Mapped* m = nullptr)
    {
        constexpr GUID key { 0xc961288d, 0x68a3, 0x4c46, { 0x90, 0xfd, 0xe3, 0x62, 0x86, 0x68, 0x50, 0x7d } };
        auto* token = new (std::nothrow) Lifetime(object, m);
        if (!token)
            return false;
        const HRESULT hr = object->SetPrivateDataInterface(key, token);
        token->Release();
        return SUCCEEDED(hr);
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out)
            return E_POINTER;
        *out = iid == IID_IUnknown ? this : nullptr;
        if (!*out)
            return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        auto left = --refs;
        if (!left)
        {
            if (map)
            {
                auto* expected = static_cast<ID3D12Resource*>(owner);
                map->object.compare_exchange_strong(expected, nullptr);
            }
            else
            {
                ReleaseRecording(owner);
                lists.Forget(owner);
            }
            delete this;
        }
        return left;
    }
};

using MapFn = rewrite_signature<decltype(&ID3D12Resource::Map)>::type;
using UnmapFn = rewrite_signature<decltype(&ID3D12Resource::Unmap)>::type;
MapFn originalMap = nullptr;
UnmapFn originalUnmap = nullptr;

HRESULT STDMETHODCALLTYPE Map(ID3D12Resource* resource, UINT sub, const D3D12_RANGE* range, void** out)
{
    const auto hr = originalMap(resource, sub, range, out);
    if (ThreadHasNoTls() || FAILED(hr) || sub || !out || !*out)
        return hr;
    auto d = resource->GetDesc();
    D3D12_HEAP_PROPERTIES heap;
    D3D12_HEAP_FLAGS flags;
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || FAILED(resource->GetHeapProperties(&heap, &flags)) ||
        heap.Type != D3D12_HEAP_TYPE_UPLOAD)
        return hr;
    UINT n = highWater.load();
    for (UINT i = 0; i < n; ++i)
        if (mapped[i].object.load() == resource)
        {
            mapped[i].data.store(static_cast<const uint8_t*>(*out));
            ++mapped[i].maps;
            return hr;
        }
    for (UINT i = 0; i < std::size(mapped); ++i)
    {
        auto& m = mapped[i];
        ID3D12Resource* empty = nullptr;
        if (!m.object.compare_exchange_strong(empty, resource))
            continue;
        if (!Lifetime::Watch(resource, &m))
        {
            m.object = nullptr;
            break;
        }
        m.va = resource->GetGPUVirtualAddress();
        m.bytes = d.Width;
        m.maps = 1;
        m.data = static_cast<const uint8_t*>(*out);
        while (n <= i && !highWater.compare_exchange_weak(n, i + 1))
        {
        }
        break;
    }
    return hr;
}

void STDMETHODCALLTYPE Unmap(ID3D12Resource* r, UINT sub, const D3D12_RANGE* range)
{
    if (!sub)
        for (UINT n = highWater.load(), i = 0; i < n; ++i)
            if (mapped[i].object.load() == r)
            {
                if (mapped[i].maps && --mapped[i].maps == 0)
                    mapped[i].data = nullptr;
                break;
            }
    originalUnmap(r, sub, range);
}

ListState* Track(List* list)
{
    if (auto* s = lists.Find(list))
        return s;
    auto* s = lists.Acquire(list);
    if (!s)
        return nullptr;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&s->device))) || !Lifetime::Watch(list))
    {
        lists.Forget(list);
        return nullptr;
    }
    s->device->Release();
    return s;
}

void Begin(List* list, ID3D12PipelineState* pso)
{
    if (auto* s = Track(list))
    {
        ReleaseRecording(list);
        auto* device = s->device;
        *s = {};
        s->device = device;
        s->pso = pso;
        ListHooks::tables.Examine(list);
    }
}

void Created(void* object, ID3D12PipelineState* pso)
{
    ComPtr<List> list;
    if (object && SUCCEEDED(static_cast<IUnknown*>(object)->QueryInterface(IID_PPV_ARGS(&list))))
    {
        List* real = nullptr;
        Begin(Util::CheckForRealObject(__FUNCTION__, list.Get(), reinterpret_cast<IUnknown**>(&real)) ? real
                                                                                                      : list.Get(),
              pso);
    }
}

template <typename Device, typename Desc> struct PsoHook
{
    static inline HRESULT(STDMETHODCALLTYPE* original)(Device*, const Desc*, REFIID, void**);
    static HRESULT STDMETHODCALLTYPE Create(Device* d, const Desc* desc, REFIID iid, void** out)
    {
        auto hr = original(d, desc, iid, out);
        if (!ThreadHasNoTls() && SUCCEEDED(hr) && desc && out)
            Register(static_cast<ID3D12PipelineState*>(*out), *desc);
        return hr;
    }
    static inline HRESULT(STDMETHODCALLTYPE* load)(Device*, LPCWSTR, const Desc*, REFIID, void**);
    static HRESULT STDMETHODCALLTYPE Load(Device* d, LPCWSTR name, const Desc* desc, REFIID iid, void** out)
    {
        auto hr = load(d, name, desc, iid, out);
        if (!ThreadHasNoTls() && SUCCEEDED(hr) && desc && out)
            Register(static_cast<ID3D12PipelineState*>(*out), *desc);
        return hr;
    }
};

using CreateListFn = rewrite_signature<decltype(&ID3D12Device::CreateCommandList)>::type;
using CreateList1Fn = rewrite_signature<decltype(&ID3D12Device4::CreateCommandList1)>::type;
using HeapFn = rewrite_signature<decltype(&ID3D12Device::CreateDescriptorHeap)>::type;
CreateListFn originalList = nullptr;
CreateList1Fn originalList1 = nullptr;
HeapFn originalHeap = nullptr;

HRESULT STDMETHODCALLTYPE CreateList(ID3D12Device* d, UINT node, D3D12_COMMAND_LIST_TYPE type,
                                     ID3D12CommandAllocator* a, ID3D12PipelineState* pso, REFIID iid, void** out)
{
    auto hr = originalList(d, node, type, a, pso, iid, out);
    if (!ThreadHasNoTls() && SUCCEEDED(hr) && out)
        Created(*out, pso);
    return hr;
}
HRESULT STDMETHODCALLTYPE CreateList1(ID3D12Device4* d, UINT node, D3D12_COMMAND_LIST_TYPE type,
                                      D3D12_COMMAND_LIST_FLAGS flags, REFIID iid, void** out)
{
    auto hr = originalList1(d, node, type, flags, iid, out);
    if (!ThreadHasNoTls() && SUCCEEDED(hr) && out)
        Created(*out, nullptr);
    return hr;
}
HRESULT STDMETHODCALLTYPE CreateHeap(ID3D12Device* d, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID iid, void** out)
{
    auto hr = originalHeap(d, desc, iid, out);
    if (SUCCEEDED(hr) && out && *out)
        descriptors::Clear(d, static_cast<ID3D12DescriptorHeap*>(*out));
    return hr;
}
template <Kind K, typename Desc> struct ViewHook
{
    static inline void(STDMETHODCALLTYPE* original)(ID3D12Device*, ID3D12Resource*, const Desc*, descriptors::Cpu);
    static void STDMETHODCALLTYPE Create(ID3D12Device* d, ID3D12Resource* r, const Desc* desc, descriptors::Cpu dst)
    {
        original(d, r, desc, dst);
        descriptors::Write(d, dst, K, r, desc);
    }
};
rewrite_signature<decltype(&ID3D12Device::CreateConstantBufferView)>::type originalCbv = nullptr;
rewrite_signature<decltype(&ID3D12Device::CreateUnorderedAccessView)>::type originalUav = nullptr;
void STDMETHODCALLTYPE CreateCbv(ID3D12Device* d, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, descriptors::Cpu dst)
{
    originalCbv(d, desc, dst);
    descriptors::Write(d, dst, Kind::Cbv, nullptr, desc);
}
void STDMETHODCALLTYPE CreateUav(ID3D12Device* d, ID3D12Resource* r, ID3D12Resource* counter,
                                 const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, descriptors::Cpu dst)
{
    originalUav(d, r, counter, desc, dst);
    descriptors::Write(d, dst, Kind::Uav, counter ? nullptr : r, desc);
}

View TableView(const ListState& s, const Side& side, Binding b)
{
    if (b.kind != Binding::Table || !(side.tables & (1ull << b.parameter)))
        return {};
    return s.views.At(s.device, { side.args[b.parameter].value }, b.offset);
}

void ReadConstants(const ListState& s, const Side& side, Binding b, Facts& f)
{
    if (b.kind == Binding::Constants)
    {
        f.constantCount = side.Read(b.parameter, f.constants);
        return;
    }
    if (b.kind == Binding::Root && (side.set & (1ull << b.parameter)))
    {
        auto& arg = side.args[b.parameter];
        if (arg.kind == Kind::Cbv && ReadMapped(arg.value, f.constants, sizeof(f.constants)))
            f.constantCount = 16;
        return;
    }
    const auto cb = TableView(s, side, b);
    if (cb.kind == uint8_t(Kind::Cbv))
    {
        const auto bytes = std::min<UINT>(cb.size, sizeof(f.constants));
        if (bytes && ReadMapped(cb.va, f.constants, bytes))
            f.constantCount = bytes / 4;
    }
}

// A late root signature has no layout. Only inspect textures whose last barrier is on this list.
void Infer(const ListState& s, const Side& side, bool compute, Facts& f)
{
    const auto each = [&](auto fn)
    {
        for (auto mask = side.tables; mask; mask &= mask - 1)
            for (UINT offset = 0; offset < 16; ++offset)
            {
                auto v = s.views.At(s.device, { side.args[std::countr_zero(mask)].value }, offset);
                if (v.kind)
                    fn(v);
            }
    };
    const auto texture = [&](const View& v, Kind kind, D3D12_RESOURCE_STATES state)
    {
        if (v.kind != uint8_t(kind) || !v.resource || v.dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
            return false;
        auto* last = s.Last(v.resource);
        return last && (last->after & state);
    };
    View targets[4] {};
    UINT n = 0;
    if (!compute && f.output.resource)
        targets[n++] = f.output;
    if (compute)
        each(
            [&](View v)
            {
                if (!texture(v, Kind::Uav, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
                    return;
                for (UINT i = 0; i < n; ++i)
                    if (targets[i].resource == v.resource)
                        return;
                if (n == std::size(targets))
                    f.ambiguous = true;
                else
                    targets[n++] = v;
            });
    EasuConstants sizes;
    uint32_t values[16];
    auto consider = [&]()
    {
        for (UINT i = 0; i < n; ++i)
        {
            const auto d = targets[i].resource->GetDesc();
            LONG w = LONG(d.Width), h = LONG(d.Height), rw = 0, rh = 0;
            if (!compute && f.viewportValid && !f.viewport.TopLeftX && !f.viewport.TopLeftY &&
                pass_detail::Whole(f.viewport.Width, &rw) && pass_detail::Whole(f.viewport.Height, &rh) && rw > 0 &&
                rh > 0 && rw <= w && rh <= h)
            {
                w = rw;
                h = rh;
            }
            if (!DecodeEasu(values, w, h, &sizes))
                continue;
            if (f.constantCount &&
                (targets[i].resource != f.output.resource || std::memcmp(values, f.constants, sizeof(values))))
                f.ambiguous = true;
            f.output = targets[i];
            std::memcpy(f.constants, values, sizeof(values));
            f.constantCount = 16;
        }
    };
    for (UINT i = 0; i < 64; ++i)
    {
        const auto& arg = side.args[i];
        if ((side.set & (1ull << i)) && arg.kind == Kind::Cbv && ReadMapped(arg.value, values, sizeof(values)))
            consider();
        if (side.count >= 16 && side.Read(i, values) == 16)
            consider();
    }
    each(
        [&](const View& v)
        {
            if (v.kind == uint8_t(Kind::Cbv) && v.size >= sizeof(values) && ReadMapped(v.va, values, sizeof(values)))
                consider();
        });
    if (!f.constantCount || f.ambiguous)
        return;
    each(
        [&](const View& v)
        {
            if (!texture(v, Kind::Srv,
                         compute ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                 : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
                return;
            auto d = v.resource->GetDesc();
            if (d.Width != sizes.inputWidth || d.Height != sizes.inputHeight)
                return;
            if (f.input.resource && f.input.resource != v.resource)
                f.ambiguous = true;
            f.input = v;
        });
    if (f.input.resource && !f.ambiguous)
        ++inferred;
}

struct Previous
{
    ID3D12PipelineState* pipeline;
    UINT width, height, outWidth, outHeight;
    DXGI_FORMAT input, output;
    D3D12_RECT rect;
};
constinit std::atomic<Previous> previous[64] {};
constinit std::atomic<ID3D12Resource*> pendingHudless {};
constinit std::atomic<uint64_t> lastPass {};
constinit std::atomic<bool> motionVectors {};

Refusal Validate(const ListState& s, Facts& f, Plan& plan)
{
    auto& entry = previous[(uintptr_t(s.pso) >> 5) % std::size(previous)];
    auto old = entry.load();
    const UINT outW =
        f.shape == Shape::Dispatch ? UINT(f.outputDesc.Width) : UINT(std::max<float>(0.f, f.viewport.Width));
    const UINT outH = f.shape == Shape::Dispatch ? f.outputDesc.Height : UINT(std::max<float>(0.f, f.viewport.Height));
    const bool same = old.pipeline == s.pso && old.width == f.inputDesc.Width && old.height == f.inputDesc.Height &&
                      old.input == f.input.format && old.output == f.output.format && old.outWidth == outW &&
                      old.outHeight == outH;
    auto why = Resolve(f, &plan, same ? &old.rect : nullptr);
    if (same && why == Refusal::Constants)
    {
        f.constantCount = 0;
        why = Resolve(f, &plan, &old.rect);
    }
    if (why == Refusal::None)
    {
        if (!plan.constantsUsed && same)
            ReusedRect();
        entry.store({ s.pso, UINT(f.inputDesc.Width), f.inputDesc.Height, outW, outH, f.input.format, f.output.format,
                      plan.inputRect });
    }
    return why;
}

void ChooseJitter(ListState& s)
{
    if (s.jitterChosen)
        return;
    s.jitterChosen = true;
    if (!JitterEnabled() || motionVectors || !Config::Instance()->ReplaceGameFsr1.value_or_default())
        return;
    const double ratio = double(displayWidth.load()) / std::max(1u, renderWidth.load());
    const auto phase = UINT(frame.load() % std::max(1u, UINT(8 * ratio * ratio))) + 1;
    auto halton = [&](UINT base)
    {
        float fraction = 1.f, value = -.5f;
        for (auto i = phase; i; i /= base)
        {
            fraction /= float(base);
            value += fraction * float(i % base);
        }
        return value;
    };
    s.jitterX = halton(2);
    s.jitterY = halton(3);
}

void Detect(List* list, ListState& s, Facts f)
{
    Pipeline p;
    if (!Lookup(s.pso, p) || !Config::Instance()->ReplaceGameFsr1.value_or_default())
        return;
    const bool compute = f.shape == Shape::Dispatch;
    const auto& side = compute ? s.compute : s.graphics;
    f.shader = p.shader;
    f.blend = p.blend;
    f.writeMask = p.mask;
    f.renderTargets = p.targets;
    f.rtvFormat = p.rtvFormat;
    f.depthStencilWrite = p.depthWrite;
    f.boundTargets = s.renderTargetCount;
    f.tracked = !s.incomplete && !s.unknownDepth && !s.graphics.incomplete && !s.compute.incomplete;
    f.afterBundle = s.afterBundle;
    f.inRenderPass = s.inRenderPass;
    f.listType = list->GetType();
    f.predicated = s.predicated;
    f.viewportValid = s.viewportCount == 1;
    f.viewport = s.viewport;
    f.scissorValid = s.scissorCount == 1;
    f.scissor = s.scissor;
    f.bindless = p.bindless;
    const auto* cfg = Config::Instance();
    f.overlayMenu = cfg->OverlayMenu.value_or_default();
    f.outputScaling = cfg->OutputScalingEnabled.value_or_default();
    f.magnifier = cfg->MagnifierEnabled.value_or_default();
    f.gameUpscaler = GameUpscalerCalledRecently();
    const auto backend = cfg->Dx12Upscaler.value_or_default();
    f.backendReadsBase = backend == Upscaler::DLSS || backend == Upscaler::XeSS;
    f.output = compute ? TableView(s, side, p.output) : s.rtv;
    if (p.infer && !f.shader.uber && f.shader.pass == Pass::Easu)
        Infer(s, side, compute, f);
    else
    {
        f.input = TableView(s, side, p.input);
        ReadConstants(s, side, p.constants, f);
    }
    if (f.output.resource)
    {
        f.outputDesc = f.output.resource->GetDesc();
        if (auto* t = s.Last(f.output.resource))
            f.enhanced = t->enhanced;
    }
    if (f.input.resource)
    {
        f.inputDesc = f.input.resource->GetDesc();
        if (auto* t = s.Last(f.input.resource))
        {
            f.inputStateKnown = true;
            f.inputState = t->after;
            f.enhanced |= t->enhanced;
            f.pendingTransition = t->pending;
        }
    }
    Plan plan;
    const auto why = f.shader.pass == Pass::Rcas ? Refusal::UberRcas : Validate(s, f, plan);
    const auto now = frame.load();
    if (why == Refusal::UberRcas)
    {
        ++rcas;
        auto* expected = pendingHudless.load();
        if (expected && lastPass == now && (expected == f.input.resource || s.lastOutput == expected) &&
            f.output.resource && !s.inRenderPass && pendingHudless.compare_exchange_strong(expected, nullptr))
        {
            ++hudless;
            s.copyAfterDraw = f.output.resource;
            s.copyState = compute ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET;
            const auto* t = s.Last(f.output.resource);
            s.canTransfer = f.tracked && !f.afterBundle && !f.predicated && !f.indirect && !f.bindless &&
                            f.listType == D3D12_COMMAND_LIST_TYPE_DIRECT && s.heapCount && side.signature &&
                            !f.enhanced && !f.pendingTransition && t && !t->pending && t->after == s.copyState &&
                            f.output.kind == uint8_t(compute ? Kind::Uav : Kind::Rtv) &&
                            f.output.format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
                            f.outputDesc.Format == f.output.format && pass_detail::Texture(f.output, f.outputDesc) &&
                            !(f.outputDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
        }
        return;
    }
    if (s.frame != now)
    {
        s.frame = now;
        ++seenLists;
    }
    ++easu;
    if (why != Refusal::None)
    {
        Refused(why);
        if (!rejected[size_t(why)].fetch_add(1))
            LOG_INFO("FSR1: EASU refused: {}, input {}x{} format {}, output {}x{} format {}, DSV={}",
                     magic_enum::enum_name(why), f.inputDesc.Width, f.inputDesc.Height, int(f.input.format),
                     f.outputDesc.Width, f.outputDesc.Height, int(f.output.format), int(depthFormat.load()));
        return;
    }
    // A separate upscale list uses the same phase as the scene lists recorded for this present.
    if (geometry)
        ChooseJitter(s);
    const UINT w = plan.inputRect.right - plan.inputRect.left, h = plan.inputRect.bottom - plan.inputRect.top;
    const bool changed = renderWidth.exchange(w) != w;
    displayWidth = plan.box.right;
    const bool resized = renderHeight.exchange(h) != h;
    plan.jitterX = s.jitterX;
    plan.jitterY = s.jitterY;
    ++resolved;
    if (changed || resized)
        LOG_INFO("FSR1: EASU input {}x{} format {}, rect [{},{}..{},{}], output {}x{} format {}, DSV={}, constants={}, "
                 "infer={}, jitter=({},{})",
                 plan.inputDesc.Width, plan.inputDesc.Height, int(plan.input.format), plan.inputRect.left,
                 plan.inputRect.top, plan.inputRect.right, plan.inputRect.bottom, plan.box.right, plan.box.bottom,
                 int(plan.output.format), int(depthFormat.load()), plan.constantsUsed, p.infer, plan.jitterX,
                 plan.jitterY);
    auto* previous = s.work;
    Replace(list, s, plan);
    if (s.work != previous)
    {
        s.lastOutput = plan.output.resource;
        lastPass = now;
        pendingHudless = s.lastOutput;
    }
}

void Scene(List* list, ListState& s, bool drawGeometry)
{
    const bool scene = drawGeometry && s.dsv.resource && s.viewportCount == 1 &&
                       std::abs(s.viewport.Width - float(renderWidth.load())) <= 1 &&
                       std::abs(s.viewport.Height - float(renderHeight.load())) <= 1;
    if (scene)
    {
        ++geometry;
        depthFormat = s.dsv.format;
        ChooseJitter(s);
    }
    const bool move = scene && !motionVectors && (s.jitterX || s.jitterY);
    if (move == s.moved)
        return;
    auto vp = s.viewport;
    if (move)
    {
        vp.TopLeftX += s.jitterX;
        vp.TopLeftY += s.jitterY;
    }
    list->RSSetViewports(1, &vp);
    s.moved = move;
}

void Targets(ListState& s, UINT n, const descriptors::Cpu* r, BOOL range, const descriptors::Cpu* depth)
{
    s.Targets(n, r, depth);
    if (!s.dsv.resource)
        return;
    s.depthFormat = s.dsv.format;
    if (!r || motionVectors)
        return;
    const auto step = s.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (UINT i = 0; i < n; ++i)
    {
        auto v = i == 0 ? s.rtv
                        : descriptors::Lookup(s.device, range ? descriptors::Cpu { r->ptr + i * step } : r[i],
                                              D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        if (!v.resource || (v.format != DXGI_FORMAT_R16G16_FLOAT && v.format != DXGI_FORMAT_R16G16_UNORM &&
                            v.format != DXGI_FORMAT_R16G16_SNORM && v.format != DXGI_FORMAT_R16G16_TYPELESS &&
                            v.format != DXGI_FORMAT_R32G32_FLOAT))
            continue;
        auto d = v.resource->GetDesc();
        if (std::abs(double(d.Width) - renderWidth.load()) <= 1 &&
            std::abs(double(d.Height) - renderHeight.load()) <= 1)
            motionVectors = true;
    }
}

template <typename Hook, auto Update> void Observe()
{
    Hook::spatial = [](typename Hook::Fn next, auto* list, auto... args)
    {
        auto* s = Track(list);
        auto* prior = s ? s->work : nullptr;
        if (s)
            Update(list, *s, args...);
        next(list, args...);
        if (s && s->work != prior)
            list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
        if (s && s->copyAfterDraw)
            HandHudless(list, *s);
    };
}

template <typename Hook, auto Update> LONG Extra(void** table)
{
    Observe<Hook, Update>();
    return Hook::Attach(table);
}

using ResetHook = ListHooks::Method<10, decltype(&List::Reset)>;
using ClearHook = ListHooks::Method<11, decltype(&List::ClearState)>;
using Scissors = ListHooks::Method<22, decltype(&List::RSSetScissorRects)>;
using Pso = ListHooks::Method<25, decltype(&List::SetPipelineState)>;
using Barriers = ListHooks::Method<26, decltype(&List::ResourceBarrier)>;
using Heaps = ListHooks::Method<28, decltype(&List::SetDescriptorHeaps)>;
using Predicate = ListHooks::Method<55, decltype(&List::SetPredication)>;
using StartPass = ListHooks::Method<68, decltype(&ID3D12GraphicsCommandList4::BeginRenderPass)>;
using EndPass = ListHooks::Method<69, decltype(&ID3D12GraphicsCommandList4::EndRenderPass)>;
using Enhanced = ListHooks::Method<80, decltype(&ID3D12GraphicsCommandList7::Barrier)>;

template <bool Compute> Side& Root(ListState& s) { return Compute ? s.compute : s.graphics; }
template <bool Compute, int Base> LONG RootHooks(void** table)
{
    using namespace ListHooks;
    using Signature = Method<Base, decltype(&List::SetComputeRootSignature)>;
    using Table = Method<Base + 2, decltype(&List::SetComputeRootDescriptorTable)>;
    using Constant = Method<Base + 4, decltype(&List::SetComputeRoot32BitConstant)>;
    using Constants = Method<Base + 6, decltype(&List::SetComputeRoot32BitConstants)>;
    using Cbv = Method<Base + 8, decltype(&List::SetComputeRootConstantBufferView)>;
    using Srv = Method<Base + 10, decltype(&List::SetComputeRootShaderResourceView)>;
    using Uav = Method<Base + 12, decltype(&List::SetComputeRootUnorderedAccessView)>;
    Observe<Signature, [](List*, ListState& s, ID3D12RootSignature* rs) { Root<Compute>(s).Bind(rs); }>();
    Observe<Table, [](List*, ListState& s, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h)
            { Root<Compute>(s).Set(i, Kind::None, h.ptr); }>();
    Observe<Constant, [](List*, ListState& s, UINT i, UINT v, UINT offset)
            { Root<Compute>(s).SetConstants(i, 1, &v, offset); }>();
    Observe<Constants, [](List*, ListState& s, UINT i, UINT n, const void* p, UINT offset)
            { Root<Compute>(s).SetConstants(i, n, p, offset); }>();
    Observe<Cbv, [](List*, ListState& s, UINT i, UINT64 v) { Root<Compute>(s).Set(i, Kind::Cbv, v); }>();
    Observe<Srv, [](List*, ListState& s, UINT i, UINT64 v) { Root<Compute>(s).Set(i, Kind::Srv, v); }>();
    Observe<Uav, [](List*, ListState& s, UINT i, UINT64 v) { Root<Compute>(s).Set(i, Kind::Uav, v); }>();
    return ListHooks::Attach<Signature, Table, Constant, Constants, Cbv, Srv, Uav>(table);
}

LONG ObserveLists(List* list)
{
    auto** table = *reinterpret_cast<void***>(list);
    Barriers::internal = NoteBarriers;
    Enhanced::internal = [](ID3D12GraphicsCommandList7* l, UINT, const D3D12_BARRIER_GROUP*) { Unsafe(l); };
    Predicate::internal = [](List* l, ID3D12Resource*, UINT64, D3D12_PREDICATION_OP) { Unsafe(l); };
    ResetHook::noTls = [](List* l)
    {
        ReleaseRecording(l);
        if (auto* s = lists.Find(l))
            s->incomplete = true;
    };
    ListHooks::Draw::noTls = ListHooks::DrawIndexed::noTls = ListHooks::Dispatch::noTls = [](List* l)
    {
        Pipeline p;
        if (auto* s = lists.Find(l); s && Lookup(s->pso, p) && p.shader.pass == Pass::Easu)
        {
            ++easu;
            Refused(Refusal::NoTls);
        }
    };
    ResetHook::spatial = [](ResetHook::Fn next, List* l, ID3D12CommandAllocator* a, ID3D12PipelineState* pso)
    {
        auto hr = next(l, a, pso);
        if (SUCCEEDED(hr))
            Begin(l, pso);
        return hr;
    };
    Observe<ClearHook, [](List*, ListState& s, ID3D12PipelineState* pso)
            {
                s.graphics = {};
                s.compute = {};
                s.pso = pso;
                s.SetHeaps(0, nullptr);
                s.Targets(0, nullptr, nullptr);
                s.moved = false;
                s.viewportCount = s.scissorCount = 0;
            }>();
    Observe<ListHooks::Draw, [](List* l, ListState& s, UINT n, UINT instances, UINT first, UINT start)
            {
                Scene(l, s, n > 4 || instances > 1);
                Facts f;
                f.count = n;
                f.instances = instances;
                f.first = first;
                f.firstInstance = start;
                Detect(l, s, f);
            }>();
    Observe<ListHooks::DrawIndexed, [](List* l, ListState& s, UINT n, UINT instances, UINT first, INT base, UINT start)
            {
                Scene(l, s, n > 3 || instances > 1);
                Facts f;
                f.shape = Shape::DrawIndexed;
                f.count = n;
                f.instances = instances;
                f.first = first;
                f.baseVertex = base;
                f.firstInstance = start;
                Detect(l, s, f);
            }>();
    Observe<ListHooks::Dispatch, [](List* l, ListState& s, UINT x, UINT y, UINT z)
            {
                Facts f;
                f.shape = Shape::Dispatch;
                f.groups[0] = x;
                f.groups[1] = y;
                f.groups[2] = z;
                Detect(l, s, f);
            }>();
    Observe<ListHooks::Indirect, [](List* l, ListState& s, auto...)
            {
                Scene(l, s, true);
                Facts f;
                f.indirect = true;
                Detect(l, s, f);
            }>();
    Observe<ListHooks::Bundle, [](List* l, ListState& s, List*)
            {
                Scene(l, s, true);
                s.afterBundle = true;
                s.pso = nullptr;
            }>();
    Observe<ListHooks::Viewports, [](List*, ListState& s, UINT n, const D3D12_VIEWPORT* vp)
            {
                s.viewportCount = vp ? n : 0;
                s.moved = false;
                if (s.viewportCount)
                    s.viewport = vp[0];
            }>();
    Observe<Scissors, [](List*, ListState& s, UINT n, const D3D12_RECT* r)
            {
                s.scissorCount = r ? n : 0;
                if (s.scissorCount)
                    s.scissor = r[0];
            }>();
    Observe<ListHooks::Targets, [](List*, ListState& s, auto... args) { Targets(s, args...); }>();
    Observe<Heaps, [](List*, ListState& s, UINT n, ID3D12DescriptorHeap* const* h) { s.SetHeaps(n, h); }>();
    Observe<Pso, [](List*, ListState& s, ID3D12PipelineState* pso) { s.pso = pso; }>();
    Observe<Predicate, [](List*, ListState& s, ID3D12Resource* buffer, UINT64, D3D12_PREDICATION_OP)
            { s.predicated = buffer != nullptr; }>();
    Observe<Barriers, [](List*, ListState& s, UINT n, const D3D12_RESOURCE_BARRIER* b)
            {
                for (UINT i = 0; b && i < n; ++i)
                    if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
                    {
                        const auto& t = b[i].Transition;
                        s.transitions[s.transitionCount++ & 7] = { t.pResource, t.Subresource, t.StateAfter, false,
                                                                   (b[i].Flags &
                                                                    D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) != 0 };
                    }
            }>();
    LONG status = ListHooks::Attach<ResetHook, ClearHook, Scissors, Pso, Barriers, Heaps, Predicate>(table);
    if (status == NO_ERROR)
        status = RootHooks<true, 29>(table);
    if (status == NO_ERROR)
        status = RootHooks<false, 30>(table);
    ComPtr<ID3D12GraphicsCommandList4> l4;
    if (status == NO_ERROR && SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l4))))
    {
        Observe<StartPass, [](List*, ListState& s, UINT n, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* r,
                              const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* d, D3D12_RENDER_PASS_FLAGS)
                {
                    s.inRenderPass = true;
                    s.Targets(n, n && r ? &r->cpuDescriptor : nullptr, d ? &d->cpuDescriptor : nullptr);
                }>();
        Observe<EndPass, [](List*, ListState& s)
                {
                    s.inRenderPass = false;
                    s.Targets(0, nullptr, nullptr);
                }>();
        status = ListHooks::Attach<StartPass, EndPass>(*reinterpret_cast<void***>(l4.Get()));
    }
    ComPtr<ID3D12GraphicsCommandList7> l7;
    if (status == NO_ERROR && SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l7))))
        status =
            Extra<Enhanced, [](List*, ListState& s, UINT n, const D3D12_BARRIER_GROUP* groups)
                  {
                      for (UINT i = 0; groups && i < n; ++i)
                          if (groups[i].Type == D3D12_BARRIER_TYPE_TEXTURE)
                              for (UINT j = 0; j < groups[i].NumBarriers; ++j)
                                  s.transitions[s.transitionCount++ & 7] = { groups[i].pTextureBarriers[j].pResource,
                                                                             D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                                             D3D12_RESOURCE_STATE_COMMON, true, false };
                  }>(*reinterpret_cast<void***>(l7.Get()));
    return status;
}
} // namespace

LONG Attach(ID3D12Device* device, List* list)
{
    ComPtr<ID3D12Resource> buffer;
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 256;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                               nullptr, IID_PPV_ARGS(&buffer))))
        return ERROR_NOT_ENOUGH_MEMORY;
    LONG status = NO_ERROR;
    auto hook = [&]<class Fn>(void* object, int index, Fn& original, Fn detour)
    {
        if (status != NO_ERROR)
            return;
        original = reinterpret_cast<Fn>((*reinterpret_cast<void***>(object))[index]);
        status = DetourAttach(&(PVOID&) original, detour);
    };
    using Graphics = PsoHook<ID3D12Device, D3D12_GRAPHICS_PIPELINE_STATE_DESC>;
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC direct {};
    if (FAILED(device->CreateCommandQueue(&direct, IID_PPV_ARGS(&queue))))
        return ERROR_NOT_READY;
    hook(queue.Get(), 10, executeOriginal, Execute);
    using Compute = PsoHook<ID3D12Device, D3D12_COMPUTE_PIPELINE_STATE_DESC>;
    using Stream = PsoHook<ID3D12Device2, D3D12_PIPELINE_STATE_STREAM_DESC>;
    using Srv = ViewHook<Kind::Srv, D3D12_SHADER_RESOURCE_VIEW_DESC>;
    using Rtv = ViewHook<Kind::Rtv, D3D12_RENDER_TARGET_VIEW_DESC>;
    hook(device, 10, Graphics::original, Graphics::Create);
    hook(device, 11, Compute::original, Compute::Create);
    hook(device, 12, originalList, CreateList);
    hook(device, 14, originalHeap, CreateHeap);
    hook(device, 17, originalCbv, CreateCbv);
    hook(device, 18, Srv::original, Srv::Create);
    hook(device, 19, originalUav, CreateUav);
    hook(device, 20, Rtv::original, Rtv::Create);
    hook(buffer.Get(), 8, originalMap, Map);
    hook(buffer.Get(), 9, originalUnmap, Unmap);
    ComPtr<ID3D12Device1> d1;
    ComPtr<ID3D12Device2> d2;
    ComPtr<ID3D12Device4> d4;
    ComPtr<ID3D12PipelineLibrary> library;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d1))) &&
        SUCCEEDED(d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library))))
    {
        using G = PsoHook<ID3D12PipelineLibrary, D3D12_GRAPHICS_PIPELINE_STATE_DESC>;
        using C = PsoHook<ID3D12PipelineLibrary, D3D12_COMPUTE_PIPELINE_STATE_DESC>;
        using P = PsoHook<ID3D12PipelineLibrary1, D3D12_PIPELINE_STATE_STREAM_DESC>;
        hook(library.Get(), 9, G::load, G::Load);
        hook(library.Get(), 10, C::load, C::Load);
        ComPtr<ID3D12PipelineLibrary1> lib;
        if (SUCCEEDED(library.As(&lib)))
            hook(lib.Get(), 13, P::load, P::Load);
    }
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d2))))
        hook(d2.Get(), 47, Stream::original, Stream::Create);
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d4))))
        hook(d4.Get(), 51, originalList1, CreateList1);
    return status == NO_ERROR ? ObserveLists(list) : status;
}

const char* Status()
{
    return executeOriginal && GenericDepthDx12::Installed() ? Snapshot() : "off (restart to install hooks)";
}

bool Owns(const void* feature) { return native::fsr1::Owns(feature); }

bool OnPresent(ID3D12CommandQueue* queue, bool hdr)
{
    if (!GenericDepthDx12::Installed() || !executeOriginal)
        return false;
    const bool enabled = Config::Instance()->ReplaceGameFsr1.value_or_default();
    const auto now = frame.fetch_add(1), passes = easu.exchange(0), accepted = resolved.exchange(0);
    const auto sharpen = rcas.exchange(0), count = seenLists.exchange(0), matches = hudless.exchange(0);
    const auto inferredCount = inferred.exchange(0), scene = geometry.exchange(0);
    pendingHudless = nullptr;
    static uint64_t active = 0, one = 0, none = 0, multiple = 0;
    if (passes || active)
    {
        ++active;
        if (!passes)
            ++none;
        else if (passes == 1)
            ++one;
        else
            ++multiple;
    }
    if (now <= 3 || (active && active <= 5) || now % 300 == 0 || passes > 1)
        LOG_INFO("FSR1: frame={} EASU={} accepted={} RCAS={} lists={} inferred={} HUD-less matches={} DSV={} scene={} "
                 "motionVectors={} PSOs examined={} classified={} frames(one/zero/multi)={}/{}/{} untracked={}",
                 now, passes, accepted, sharpen, count, inferredCount, matches, int(depthFormat.load()), scene,
                 motionVectors.load(), examined.load(), classified.load(), one, none, multiple, lists.TakeUntracked());
    if (now % 300 == 0)
        for (size_t i = 0; i < std::size(rejected); ++i)
            if (auto n = rejected[i].exchange(0))
                LOG_INFO("FSR1: {} refusals: {}", magic_enum::enum_name(Refusal(i)), n);
    ID3D12CommandQueue* real = nullptr;
    if (queue && Util::CheckForRealObject(__FUNCTION__, queue, reinterpret_cast<IUnknown**>(&real)))
        queue = real;
    return Present(queue, now, passes, enabled && !DlssNr::StreamlinePicture::NativeFgRunning(), hdr);
}
} // namespace SpatialPassDx12
