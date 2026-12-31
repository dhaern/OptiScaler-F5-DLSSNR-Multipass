#pragma once
#include <d3d12.h>
#include <dxgi1_4.h>

namespace wowbuf
{
enum Method : UINT
{
    Create,
    Resident,
    Evict,
    Enqueue,
    Priority,
    Share,
    Properties,
    Count
};
constexpr UINT slot[] = { 27, 34, 35, 50, 46, 31, 14 };

struct Coverage
{
    UINT_PTR target[Count] {};
    LONG attach[Count] {};
    LONG existing = ERROR_NOT_READY, extra = ERROR_NOT_READY;
    UINT installed = 0;
};

enum Ticket : UINT
{
    Original,
    Probe,
    Fallback,
    Delivered
};
struct Api
{
    BOOL(WINAPI* start)(ID3D12Device*, IDXGISwapChain*, const Coverage*, const void* owner);
    void(WINAPI* stop)(const char* reason);
    Ticket(WINAPI* beginCreate)(UINT_PTR, ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID,
                                void**, HRESULT*);
    void(WINAPI* created)(Ticket, ID3D12Device*, HRESULT, ID3D12Resource*);
    UINT(WINAPI* observe)(Method, UINT, ID3D12Pageable* const*, ID3D12DeviceChild*);
    void(WINAPI* finish)(HRESULT);
};
using GetApi = const Api*(WINAPI*) ();
} // namespace wowbuf
