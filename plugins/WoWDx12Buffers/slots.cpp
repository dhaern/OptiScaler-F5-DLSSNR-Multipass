// Check the actual Windows x64 C ABI (including conditional struct-return declarations).
#define CINTERFACE
#include <cstddef>
#include "WoWDx12Buffers.h"

#define SLOT(T, api, index) static_assert(offsetof(T##Vtbl, api) == sizeof(void*) * wowbuf::slot[wowbuf::index])
static_assert(sizeof(void*) == 8);
SLOT(ID3D12Device, CreateCommittedResource, Create);
SLOT(ID3D12Device, MakeResident, Resident);
SLOT(ID3D12Device, Evict, Evict);
SLOT(ID3D12Device3, EnqueueMakeResident, Enqueue);
SLOT(ID3D12Device1, SetResidencyPriority, Priority);
SLOT(ID3D12Device, CreateSharedHandle, Share);
SLOT(ID3D12Resource, GetHeapProperties, Properties);
SLOT(ID3D12Resource2, GetHeapProperties, Properties);
SLOT(ID3D12Device14, EnqueueMakeResident, Enqueue);
