// SPDX-License-Identifier: MIT
#pragma once

#include "optiscaler_plugin.h"
#include <d3d12.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define OPTI_D3D12_RESOURCES_VERSION 1

    typedef enum OptiD3D12Method
    {
        OptiD3D12_CreateCommittedResource,
        OptiD3D12_MakeResident,
        OptiD3D12_Evict,
        OptiD3D12_EnqueueMakeResident,
        OptiD3D12_SetResidencyPriority,
        OptiD3D12_CreateSharedHandle,
        OptiD3D12_GetHeapProperties,
        OptiD3D12_MethodCount
    } OptiD3D12Method;

    // Bits use the method indices above. Targets are the original vtable entries, not trampolines.
    typedef struct OptiD3D12Coverage
    {
        uint32_t size;
        uint32_t version;
        uint32_t installed;
        uintptr_t target[OptiD3D12_MethodCount];
    } OptiD3D12Coverage;

    // Only the original CreateCommittedResource requesting IID_ID3D12Resource with an output pointer.
    typedef struct OptiD3D12Create
    {
        ID3D12Device* device;
        uintptr_t caller;
        const D3D12_HEAP_PROPERTIES* heap;
        D3D12_HEAP_FLAGS flags;
        const D3D12_RESOURCE_DESC* desc;
        D3D12_RESOURCE_STATES initial;
        const D3D12_CLEAR_VALUE* clear;
    } OptiD3D12Create;

    // The host copies this table and pins its module after successful init. Callbacks may run concurrently.
    // Arguments are borrowed for the call. Don't throw, wait on the render thread or call Present from a callback.
    typedef struct OptiD3D12Callbacks
    {
        uint32_t size;
        uint32_t version;

        // Primary native D3D12 presents only. A device can reappear after retirement. Check coverage before use.
        void(WINAPI* OnDevice)(ID3D12Device* device, const OptiD3D12Coverage* coverage);
        // A non-null device is being released (compare only); null retires the current route.
        // Reason strings are host literals. Outstanding resources must remain observable after retirement.
        void(WINAPI* OnRetire)(IUnknown* device, const char* reason);

        // Return a new resource with one owned reference to replace the call, or NULL to call D3D12 once.
        // For the original path only, a nonzero ticket requests AfterCreate on the same thread.
        ID3D12Resource*(WINAPI* BeforeCreate)(const OptiD3D12Create* request, uintptr_t* ticket);
        void(WINAPI* AfterCreate)(const OptiD3D12Create* request, uintptr_t ticket, HRESULT hr,
                                  ID3D12Resource* resource);

        // Observe the actual operation without changing its arguments. Single is used for sharing and properties.
        // A nonzero ticket preserves the original HRESULT and requests AfterUse, even on failure.
        uintptr_t(WINAPI* BeforeUse)(OptiD3D12Method method, UINT count, ID3D12Pageable* const* objects,
                                     ID3D12DeviceChild* single);
        void(WINAPI* AfterUse)(OptiD3D12Method method, uintptr_t ticket, HRESULT hr,
                               const D3D12_HEAP_PROPERTIES* properties, const D3D12_HEAP_FLAGS* flags);
    } OptiD3D12Callbacks;

    static inline bool OptiD3D12ValidCallbacks(const OptiD3D12Callbacks* callbacks)
    {
        return callbacks && callbacks->size == sizeof(*callbacks) &&
               callbacks->version == OPTI_D3D12_RESOURCES_VERSION && callbacks->OnDevice && callbacks->OnRetire &&
               callbacks->BeforeCreate && callbacks->AfterCreate && callbacks->BeforeUse && callbacks->AfterUse;
    }

#ifdef __cplusplus
}
#endif
