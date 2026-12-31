#include "pch.h"
#include "D3D12Resources.h"

#include <State.h>
#include <Util.h>
#include <detours/detours.h>
#include <hooks/Hook_Utils.h>
#include <native/VkPresentBridge.h>
#include <wrl/client.h>

namespace D3D12Resources
{
namespace
{
HMODULE provider;
OptiD3D12Coverage coverage { sizeof(OptiD3D12Coverage), OPTI_D3D12_RESOURCES_VERSION };
std::atomic<bool> attached {};
std::atomic_flag installing {};
std::atomic<bool> ready {};
IUnknown* presenter = nullptr; // Compared only, under installing. The queue owns its device.
void* heapProperties = nullptr;

rewrite_signature<decltype(&ID3D12Device::MakeResident)>::type makeResident;
rewrite_signature<decltype(&ID3D12Device::Evict)>::type evict;
rewrite_signature<decltype(&ID3D12Device3::EnqueueMakeResident)>::type enqueue;
rewrite_signature<decltype(&ID3D12Device::CreateSharedHandle)>::type share;
rewrite_signature<decltype(&ID3D12Resource::GetHeapProperties)>::type properties;

HRESULT WINAPI ObserveResident(ID3D12Device* d, UINT n, ID3D12Pageable* const* objects)
{
    Use w(OptiD3D12_MakeResident, n, objects);
    return w.End(makeResident(d, n, objects));
}
HRESULT WINAPI ObserveEvict(ID3D12Device* d, UINT n, ID3D12Pageable* const* objects)
{
    Use w(OptiD3D12_Evict, n, objects);
    return w.End(evict(d, n, objects));
}
HRESULT WINAPI ObserveEnqueue(ID3D12Device3* d, D3D12_RESIDENCY_FLAGS flags, UINT n, ID3D12Pageable* const* objects,
                              ID3D12Fence* fence, UINT64 value)
{
    Use w(OptiD3D12_EnqueueMakeResident, n, objects);
    return w.End(enqueue(d, flags, n, objects, fence, value));
}
HRESULT WINAPI ObserveShare(ID3D12Device* d, ID3D12DeviceChild* object, const SECURITY_ATTRIBUTES* attributes,
                            DWORD access, LPCWSTR name, HANDLE* handle)
{
    Use w(OptiD3D12_CreateSharedHandle, 1, nullptr, object);
    return w.End(share(d, object, attributes, access, name, handle));
}
HRESULT WINAPI ObserveProperties(ID3D12Resource* resource, D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS* flags)
{
    Use w(OptiD3D12_GetHeapProperties, 1, nullptr, resource);
    return w.End(properties(resource, heap, flags), heap, flags);
}

LONG Install(ID3D12Device* d, void* getter)
{
    Microsoft::WRL::ComPtr<ID3D12Device3> d3;
    if (FAILED(d->QueryInterface(IID_PPV_ARGS(&d3))))
        return ERROR_NOT_SUPPORTED;

    auto** table = *reinterpret_cast<void***>(d);
    auto& target = coverage.target;
    target[OptiD3D12_MakeResident] = UINT_PTR(table[34]);
    target[OptiD3D12_Evict] = UINT_PTR(table[35]);
    target[OptiD3D12_CreateSharedHandle] = UINT_PTR(table[31]);
    target[OptiD3D12_EnqueueMakeResident] = UINT_PTR((*reinterpret_cast<void***>(d3.Get()))[50]);
    target[OptiD3D12_GetHeapProperties] = UINT_PTR(getter);
    for (UINT i = 0; i < OptiD3D12_MethodCount; ++i)
        for (UINT j = 0; j < i; ++j)
            if (!target[i] || target[i] == target[j])
                return ERROR_INVALID_ADDRESS;

    LONG result = DetourTransactionBegin();
    if (result != NO_ERROR)
        return result;
    result = DetourUpdateThread(GetCurrentThread());
    UINT mask = 0;
    auto add = [&]<class F>(OptiD3D12Method method, F& original, F hook)
    {
        if (result != NO_ERROR)
            return;
        original = reinterpret_cast<F>(target[method]);
        result = DetourAttach(&(PVOID&) original, hook);
        mask |= 1u << method;
    };
    add(OptiD3D12_MakeResident, makeResident, ObserveResident);
    add(OptiD3D12_Evict, evict, ObserveEvict);
    add(OptiD3D12_EnqueueMakeResident, enqueue, ObserveEnqueue);
    add(OptiD3D12_CreateSharedHandle, share, ObserveShare);
    add(OptiD3D12_GetHeapProperties, properties, ObserveProperties);
    if (result != NO_ERROR)
        DetourTransactionAbort();
    else if ((result = DetourTransactionCommit()) == NO_ERROR)
        coverage.installed |= mask;
    return result;
}
} // namespace

bool Activate(HMODULE module, const OptiD3D12Callbacks& table)
{
    // The host is already pinned. A destruction notifier may outlive both the device route and the ASI loader.
    const auto belongs = [module](auto fn) { return Util::GetCallerModule(reinterpret_cast<void*>(fn)) == module; };
    HMODULE pinned = nullptr;
    if (!belongs(table.OnDevice) || !belongs(table.OnRetire) || !belongs(table.BeforeCreate) ||
        !belongs(table.AfterCreate) || !belongs(table.BeforeUse) || !belongs(table.AfterUse) ||
        !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(module), &pinned))
        return false;
    provider = module;
    static const OptiD3D12Callbacks copy = table;
    callbacks.store(&copy);
    return true;
}

bool IsPluginCall(void* caller) { return callbacks.load() && Util::GetCallerModule(caller) == provider; }

void Attached(OptiD3D12Method method, void* target, LONG status)
{
    if (status == NO_ERROR)
        coverage.target[method] = UINT_PTR(target);
}

void Committed(LONG status)
{
    if (status == NO_ERROR && coverage.target[OptiD3D12_CreateCommittedResource] &&
        coverage.target[OptiD3D12_SetResidencyPriority])
    {
        coverage.installed = (1u << OptiD3D12_CreateCommittedResource) | (1u << OptiD3D12_SetResidencyPriority);
        attached = true;
    }
}

void Retire(const char* reason, IUnknown* device)
{
    if (const auto* api = callbacks.load())
    {
        Microsoft::WRL::ComPtr<IUnknown> identity;
        if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&identity))))
            device = identity.Get();
        if (!ready && !installing.test_and_set())
        {
            if (!device || presenter == device)
            {
                presenter = nullptr;
                heapProperties = nullptr;
            }
            installing.clear();
        }
        api->OnRetire(device, reason);
    }
}

void ObserveBuffer(ID3D12Resource* resource)
{
    // Auxiliary devices may use a different runtime. Learn the getter only from the presenting device.
    if (ready)
        return;
    Microsoft::WRL::ComPtr<IUnknown> owner;
    if (FAILED(resource->GetDevice(IID_PPV_ARGS(&owner))) || !owner || installing.test_and_set())
        return;
    if (presenter == owner.Get() && !heapProperties)
        heapProperties = (*reinterpret_cast<void***>(resource))[14];
    installing.clear();
}

void Present(IDXGISwapChain* chain, ID3D12CommandQueue* queue, bool fg)
{
    const auto* api = callbacks.load();
    if (!api)
        return;
    const auto& state = State::Instance();
    const auto* proxy = state.currentFGSwapchain;
    if (!chain || (fg ? chain != proxy : proxy || chain != state.currentRealSwapchain))
        return;

    const bool fsr = state.activeFgOutput == FGOutput::FSRFG && state.activeFsrFgProvider.empty();
    const bool supported = fg ? state.activeFgInput == FGInput::Upscaler && fsr
                              : state.activeFgInput == FGInput::NoFG && (state.activeFgOutput == FGOutput::NoFG || fsr);
    if (!supported)
        return Retire("unsupported-fg-route");
    if (state.swapchainInteropApi != SwapchainInteropApi::None || VkPresentBridge::OutputActive())
        return Retire("interop");
    if (Config::Instance()->DlssNrEnabled.value_or_default())
        return Retire("neural-rendering-enabled");
    if (Config::Instance()->UESpoofIntelAtomics64.value_or_default())
        return Retire("intel-atomics-spoof");
    if (fg)
    {
        // A queue belonging to the interpolation library cannot select the game's device.
        const auto* output = dynamic_cast<IFGFeature_Dx12*>(state.currentFG);
        if (!output || output->GameCommandQueue() != queue)
            return;
    }
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (!queue || FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device)
        return Retire("device-unavailable");
    if (!attached)
        return Retire("resource-hooks-unavailable");
    if (!ready)
    {
        if (UINT_PTR((*reinterpret_cast<void***>(device.Get()))[27]) !=
            coverage.target[OptiD3D12_CreateCommittedResource])
            return Retire("creation-hook-not-on-present-device");
        Microsoft::WRL::ComPtr<IUnknown> identity;
        if (FAILED(device.As(&identity)) || !identity)
            return Retire("device-identity");
        if (installing.test_and_set())
            return;
        if (presenter != identity.Get())
        {
            presenter = identity.Get();
            heapProperties = nullptr;
        }
        if (!heapProperties)
        {
            installing.clear();
            return api->OnRetire(nullptr, "waiting-for-present-device-buffer");
        }
        const auto result = Install(device.Get(), heapProperties);
        LOG_INFO("D3D12 resource callbacks: hook result={}, coverage={:X}", result, coverage.installed);
        ready = true;
    }
    api->OnDevice(device.Get(), &coverage);
}
} // namespace D3D12Resources
