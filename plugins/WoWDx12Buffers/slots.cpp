// Check the method indices against the actual Windows x64 C ABI.
#define CINTERFACE
#include <cstddef>
#include "../../plugin_sdk/optiscaler_d3d12_resources.h"

#define SLOT(T, api, index) static_assert(offsetof(T##Vtbl, api) == sizeof(void*) * index)
static_assert(sizeof(void*) == 8);
SLOT(ID3D12Device, CreateCommittedResource, 27);
SLOT(ID3D12Device, MakeResident, 34);
SLOT(ID3D12Device, Evict, 35);
SLOT(ID3D12Device3, EnqueueMakeResident, 50);
SLOT(ID3D12Device1, SetResidencyPriority, 46);
SLOT(ID3D12Device, CreateSharedHandle, 31);
SLOT(ID3D12Resource, GetHeapProperties, 14);
SLOT(ID3D12Resource2, GetHeapProperties, 14);
SLOT(ID3D12Device14, EnqueueMakeResident, 50);
