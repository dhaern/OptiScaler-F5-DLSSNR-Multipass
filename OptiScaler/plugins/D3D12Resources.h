#pragma once

#include "../../plugin_sdk/optiscaler_d3d12_resources.h"
#include <dxgi.h>
#include <atomic>

namespace D3D12Resources
{
bool Activate(HMODULE module, const OptiD3D12Callbacks& table);
void Attached(OptiD3D12Method method, void* target, LONG status);
void Committed(LONG status);
void Present(IDXGISwapChain* chain, ID3D12CommandQueue* queue, bool fg);
void Retire(const char* reason, IUnknown* device = nullptr);

inline std::atomic<const OptiD3D12Callbacks*> callbacks {};
void ObserveBuffer(ID3D12Resource* resource);
bool IsPluginCall(void* caller);

struct Use
{
    const OptiD3D12Callbacks* api = callbacks.load();
    OptiD3D12Method method;
    uintptr_t ticket;

    Use(OptiD3D12Method op, UINT n, ID3D12Pageable* const* list, ID3D12DeviceChild* one = nullptr)
        : method(op), ticket(api ? api->BeforeUse(op, n, list, one) : 0)
    {
    }

    HRESULT End(HRESULT hr, const D3D12_HEAP_PROPERTIES* props = nullptr, const D3D12_HEAP_FLAGS* flags = nullptr) const
    {
        if (ticket)
            api->AfterUse(method, ticket, hr, SUCCEEDED(hr) ? props : nullptr, SUCCEEDED(hr) ? flags : nullptr);
        return hr;
    }
};
} // namespace D3D12Resources
