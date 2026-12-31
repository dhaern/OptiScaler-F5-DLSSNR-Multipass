#include "pch.h"
#include "D3D12_Hooks.h"
#include "Sampler_Overrides.h"
#include <dlssnr/DlssNr_ExposureScan.h>

#include <Util.h>
#include <Config.h>

#include <magic_enum.hpp>

#include <resource_tracking/ResTrack_Dx12.h>
#include <resource_tracking/GenericDepth_Dx12.h>
#include <native/NativeLowLatency.h>
#include <native/VkDeviceRules.h>
#include <native/VkPresentBridge.h>

#include <proxies/D3D12_Proxy.h>
#include <proxies/XeFG_Proxy.h>
#include <proxies/XeSS_Proxy.h>
#include <proxies/IGDExt_Proxy.h>
#include <proxies/Streamline_Proxy.h>
#include <proxies/KernelBase_Proxy.h>
#include <inputs/FSR2_Dx12.h>
#include <inputs/FSR3_Dx12.h>
#include <inputs/NVNGX_DLSS.h>
#include <inputs/FfxApi_Dx12.h>
#include <inputs/FfxApiExe_Dx12.h>
#include <inputs/XeSS_Dx12.h>

#include <detours/detours.h>

#include <dxgi1_6.h>
#include <wrl/client.h>
#include <misc/IdentifyGpu.h>
#include <misc/GpuMemory.h>
#include <misc/GpuMemTally.h>
#include <misc/CustomProviders.h>
#include "../../plugins/WoWDx12Buffers/WoWDx12Buffers.h"

#include <atomic>

#include "Hook_Utils.h"

#pragma intrinsic(_ReturnAddress)

using PFN_CheckFeatureSupport = rewrite_signature<decltype(&ID3D12Device::CheckFeatureSupport)>::type;
using PFN_CreateSampler = rewrite_signature<decltype(&ID3D12Device::CreateSampler)>::type;
using PFN_CreateSampler2 = rewrite_signature<decltype(&ID3D12Device11::CreateSampler2)>::type;
using PFN_CreateCommittedResource = rewrite_signature<decltype(&ID3D12Device::CreateCommittedResource)>::type;
using PFN_CreatePlacedResource = rewrite_signature<decltype(&ID3D12Device::CreatePlacedResource)>::type;
using PFN_CreateHeap = rewrite_signature<decltype(&ID3D12Device::CreateHeap)>::type;
using PFN_CreateCommittedResource1 = rewrite_signature<decltype(&ID3D12Device4::CreateCommittedResource1)>::type;
using PFN_CreateHeap1 = rewrite_signature<decltype(&ID3D12Device4::CreateHeap1)>::type;
using PFN_CreateCommittedResource2 = rewrite_signature<decltype(&ID3D12Device8::CreateCommittedResource2)>::type;
using PFN_CreateCommittedResource3 = rewrite_signature<decltype(&ID3D12Device10::CreateCommittedResource3)>::type;
using PFN_SetResidencyPriority = rewrite_signature<decltype(&ID3D12Device1::SetResidencyPriority)>::type;
using PFN_CreateRootSignature = rewrite_signature<decltype(&ID3D12Device::CreateRootSignature)>::type;

// GetResourceAllocationInfo is a special case because of the struct return,
// see comment on hkGetResourceAllocationInfo for details
typedef void(STDMETHODCALLTYPE* PFN_GetResourceAllocationInfo)(ID3D12Device* device,
                                                               D3D12_RESOURCE_ALLOCATION_INFO* pResult,
                                                               UINT visibleMask, UINT numResourceDescs,
                                                               D3D12_RESOURCE_DESC* pResourceDescs);

typedef decltype(&D3D12GetInterface) PFN_D3D12GetInterface;

using PFN_CreateDevice = rewrite_signature<decltype(&ID3D12DeviceFactory::CreateDevice)>::type;

using PFN_Release = rewrite_signature<decltype(&IUnknown::Release)>::type;

static PFN_CreateSampler o_CreateSampler = nullptr;
static PFN_CreateSampler2 o_CreateSampler2 = nullptr;
static PFN_CheckFeatureSupport o_CheckFeatureSupport = nullptr;
static PFN_CreateCommittedResource o_CreateCommittedResource = nullptr;
static PFN_CreatePlacedResource o_CreatePlacedResource = nullptr;
static PFN_CreateHeap o_CreateHeap = nullptr;
static PFN_CreateCommittedResource1 o_CreateCommittedResource1 = nullptr;
static PFN_CreateHeap1 o_CreateHeap1 = nullptr;
static PFN_CreateCommittedResource2 o_CreateCommittedResource2 = nullptr;
static PFN_CreateCommittedResource3 o_CreateCommittedResource3 = nullptr;
static PFN_SetResidencyPriority o_SetResidencyPriority = nullptr;
static PFN_GetResourceAllocationInfo o_GetResourceAllocationInfo = nullptr;
static PFN_CreateRootSignature o_CreateRootSignature = nullptr;
static PFN_D3D12GetInterface o_D3D12GetInterface = nullptr;
static PFN_CreateDevice o_CreateDevice = nullptr;

static D3d12Proxy::PFN_D3D12CreateDevice o_D3D12CreateDevice = nullptr;
static D3d12Proxy::PFN_D3D12SerializeRootSignature o_D3D12SerializeRootSignature = nullptr;
static D3d12Proxy::PFN_D3D12SerializeVersionedRootSignature o_D3D12SerializeVersionedRootSignature = nullptr;

// One original per hooked Release, devices of other classes (debug layer, device factory runtimes) have their own
static PVOID _d3d12DeviceReleaseTargets[4] {};
static PFN_Release o_D3D12DeviceRelease[4] {};
static std::mutex _d3d12DeviceReleaseMutex;

static bool _creatingD3D12Device = false;
static bool _d3d12Captured = false;
static LUID _lastAdapterLuid = {};

// Common
using PFN_SetDescriptorHeaps = rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetDescriptorHeaps)>::type;
using PFN_SetPipelineState = rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetPipelineState)>::type;
using PFN_Close = rewrite_signature<decltype(&ID3D12GraphicsCommandList::Close)>::type;

// ComputeRoot
using PFN_SetComputeRootSignature =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetComputeRootSignature)>::type;
using PFN_SetComputeRootDescriptorTable =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetComputeRootDescriptorTable)>::type;
using PFN_SetComputeRoot32BitConstant =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetComputeRoot32BitConstant)>::type;
using PFN_SetComputeRoot32BitConstants =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetComputeRoot32BitConstants)>::type;
using PFN_SetComputeRootConstantBufferView =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetComputeRootConstantBufferView)>::type;
using PFN_SetComputeRootShaderResourceView =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetComputeRootShaderResourceView)>::type;
using PFN_SetComputeRootUnorderedAccessView =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetComputeRootUnorderedAccessView)>::type;

// GraphicsRoot
using PFN_SetGraphicsRootSignature =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetGraphicsRootSignature)>::type;
using PFN_SetGraphicsRootDescriptorTable =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetGraphicsRootDescriptorTable)>::type;
using PFN_SetGraphicsRoot32BitConstant =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstant)>::type;
using PFN_SetGraphicsRoot32BitConstants =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstants)>::type;
using PFN_SetGraphicsRootConstantBufferView =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetGraphicsRootConstantBufferView)>::type;
using PFN_SetGraphicsRootShaderResourceView =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetGraphicsRootShaderResourceView)>::type;
using PFN_SetGraphicsRootUnorderedAccessView =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetGraphicsRootUnorderedAccessView)>::type;

template <typename T> struct RootRestoreHook
{
    T o_earlyHook = nullptr;
    T o_lateHook = nullptr;

    T GetHook() const { return o_lateHook ? o_lateHook : o_earlyHook; };
};

struct DescriptorHeap
{
    UINT NumDescriptorHeaps {};
    ID3D12DescriptorHeap* Heaps[2] = { nullptr, nullptr }; // apparently 2 is max
};

enum class RootEntryType
{
    Invalid,
    Table,
    Constant,
    Constants,
    CBV,
    SRV,
    UAV,
};

struct RootState
{
    RootEntryType type = RootEntryType::Invalid;

    // Table
    D3D12_GPU_DESCRIPTOR_HANDLE rootDescriptorTable {};

    // CBV / SRV / UAV
    D3D12_GPU_VIRTUAL_ADDRESS bufferLocation {};

    // Constants; Constant uses Data[0] and DestOffset
    UINT Num32BitValues = 0;
    UINT DestOffset = 0;
    std::vector<uint32_t> Data;
};

enum class SignatureEntryType
{
    Invalid,
    Compute,
    Graphics,
};

struct SignatureEntry
{
    SignatureEntryType type = SignatureEntryType::Invalid;
    ID3D12RootSignature* ptr {};
};

static std::shared_mutex descriptorHeapsMutex;
static ankerl::unordered_dense::map<ID3D12GraphicsCommandList*, DescriptorHeap> descriptorHeaps;
static RootRestoreHook<PFN_SetDescriptorHeaps> s_SetDescriptorHeaps {};

static std::shared_mutex pipelineStatesMutex;
static ankerl::unordered_dense::map<ID3D12GraphicsCommandList*, ID3D12PipelineState*> pipelineStates;
static RootRestoreHook<PFN_SetPipelineState> s_SetPipelineState {};
static RootRestoreHook<PFN_Close> s_Close {};

// Those use a common rootSignatureMutex mutex
static std::shared_mutex rootSignatureMutex;
static ankerl::unordered_dense::map<ID3D12GraphicsCommandList*, SignatureEntry> signatures;
static RootRestoreHook<PFN_SetGraphicsRootSignature> s_SetGraphicsRootSignature {};
static RootRestoreHook<PFN_SetComputeRootSignature> s_SetComputeRootSignature {};

// Those use a common rootStatesMutex mutex
static std::shared_mutex rootStatesMutex;
static ankerl::unordered_dense::map<ID3D12GraphicsCommandList*, std::vector<RootState>> rootStates;
static RootRestoreHook<PFN_SetComputeRootDescriptorTable> s_SetComputeRootDescriptorTable {};
static RootRestoreHook<PFN_SetComputeRoot32BitConstant> s_SetComputeRoot32BitConstant {};
static RootRestoreHook<PFN_SetComputeRoot32BitConstants> s_SetComputeRoot32BitConstants {};
static RootRestoreHook<PFN_SetComputeRootConstantBufferView> s_SetComputeRootConstantBufferView {};
static RootRestoreHook<PFN_SetComputeRootShaderResourceView> s_SetComputeRootShaderResourceView {};
static RootRestoreHook<PFN_SetComputeRootUnorderedAccessView> s_SetComputeRootUnorderedAccessView {};

static RootRestoreHook<PFN_SetGraphicsRootDescriptorTable> s_SetGraphicsRootDescriptorTable {};
static RootRestoreHook<PFN_SetGraphicsRoot32BitConstant> s_SetGraphicsRoot32BitConstant {};
static RootRestoreHook<PFN_SetGraphicsRoot32BitConstants> s_SetGraphicsRoot32BitConstants {};
static RootRestoreHook<PFN_SetGraphicsRootConstantBufferView> s_SetGraphicsRootConstantBufferView {};
static RootRestoreHook<PFN_SetGraphicsRootShaderResourceView> s_SetGraphicsRootShaderResourceView {};
static RootRestoreHook<PFN_SetGraphicsRootUnorderedAccessView> s_SetGraphicsRootUnorderedAccessView {};

static thread_local bool lateInProgressSetDescriptorHeaps = false;
static thread_local bool lateInProgressSetPipelineState = false;

static thread_local bool lateInProgressSetComputeRootSignature = false;
static thread_local bool lateInProgressSetComputeRootDescriptorTable = false;
static thread_local bool lateInProgressSetComputeRoot32BitConstants = false;
static thread_local bool lateInProgressSetComputeRoot32BitConstant = false;
static thread_local bool lateInProgressSetComputeRootConstantBufferView = false;
static thread_local bool lateInProgressSetComputeRootShaderResourceView = false;
static thread_local bool lateInProgressSetComputeRootUnorderedAccessView = false;

static thread_local bool lateInProgressSetGraphicsRootSignature = false;
static thread_local bool lateInProgressSetGraphicsRootDescriptorTable = false;
static thread_local bool lateInProgressSetGraphicsRoot32BitConstants = false;
static thread_local bool lateInProgressSetGraphicsRoot32BitConstant = false;
static thread_local bool lateInProgressSetGraphicsRootConstantBufferView = false;
static thread_local bool lateInProgressSetGraphicsRootShaderResourceView = false;
static thread_local bool lateInProgressSetGraphicsRootUnorderedAccessView = false;

static std::shared_mutex rootSigParameterCountMutex;
static ankerl::unordered_dense::map<ID3D12RootSignature*, UINT> rootSigParameterCount;

static bool isUpscalerActive = false;

// Intel Atomic Extension
struct UE_D3D12_RESOURCE_DESC
{
    D3D12_RESOURCE_DIMENSION Dimension;
    UINT64 Alignment;
    UINT64 Width;
    UINT Height;
    UINT16 DepthOrArraySize;
    UINT16 MipLevels;
    DXGI_FORMAT Format;
    DXGI_SAMPLE_DESC SampleDesc;
    D3D12_TEXTURE_LAYOUT Layout;
    D3D12_RESOURCE_FLAGS Flags;

    // UE Part
    uint8_t PixelFormat { 0 };
    uint8_t UAVPixelFormat { 0 };
    bool bRequires64BitAtomicSupport : 1 = false;
    bool bReservedResource : 1 = false;
    bool bBackBuffer : 1 = false;
    bool bExternal : 1 = false;
};

static ID3D12Device* _intelD3D12Device = nullptr;
static ULONG _intelD3D12DeviceRefTarget = 0;
static bool _skipCommitedResource = false;
static bool _skipGetResourceAllocationInfo = false;

#ifdef ENABLE_DEBUG_LAYER_DX12
static ID3D12Debug3* debugController = nullptr;
static ID3D12InfoQueue* infoQueue = nullptr;
static ID3D12InfoQueue1* infoQueue1 = nullptr;

static void CALLBACK D3D12DebugCallback(D3D12_MESSAGE_CATEGORY Category, D3D12_MESSAGE_SEVERITY Severity,
                                        D3D12_MESSAGE_ID ID, LPCSTR pDescription, void* pContext)
{
    LOG_DEBUG("[{}] [{}] [{}]: {}", magic_enum::enum_name(Category), magic_enum::enum_name(Severity),
              magic_enum::enum_name(ID), pDescription);
}
#endif

static void HookToDevice(ID3D12Device* InDevice);
static void UnhookDevice();
static void HookD3D12DeviceRelease(ID3D12Device* device);
static PFN_Release OriginalD3D12DeviceRelease(IUnknown* device);
static void UnhookD3D12DeviceRelease();

// A new list can reuse a released list's address and starts recording without a Reset: closing a list drops what was
// recorded for it, so the next list at that address never restores the old one's heaps, pipeline or root signature
static void ClearCmdListState(ID3D12GraphicsCommandList* commandList)
{
    if (commandList == nullptr)
        return;

    {
        std::unique_lock<std::shared_mutex> lock(descriptorHeapsMutex);
        descriptorHeaps.erase(commandList);
    }
    {
        std::unique_lock<std::shared_mutex> lock(pipelineStatesMutex);
        pipelineStates.erase(commandList);
    }
    {
        std::unique_lock<std::shared_mutex> lock(rootSignatureMutex);
        signatures.erase(commandList);
    }
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);
        rootStates.erase(commandList);
    }
}

// Early hooks, from Opti's own cmdlist
VALIDATE_HOOK(hkClose, PFN_Close)
static HRESULT hkClose(ID3D12GraphicsCommandList* commandList)
{
    auto result = s_Close.o_earlyHook(commandList);
    ClearCmdListState(commandList);
    return result;
}

VALIDATE_HOOK(hkSetPipelineState, PFN_SetPipelineState)
static void hkSetPipelineState(ID3D12GraphicsCommandList* commandList, ID3D12PipelineState* pPipelineState)
{
    if (!lateInProgressSetPipelineState && !isUpscalerActive && commandList != nullptr && pPipelineState != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(pipelineStatesMutex);
        pipelineStates.insert_or_assign(commandList, pPipelineState);
    }

    s_SetPipelineState.o_earlyHook(commandList, pPipelineState);
}

VALIDATE_HOOK(hkSetDescriptorHeaps, PFN_SetDescriptorHeaps)
static void hkSetDescriptorHeaps(ID3D12GraphicsCommandList* commandList, UINT NumDescriptorHeaps,
                                 ID3D12DescriptorHeap* const* ppDescriptorHeaps)
{
    if (!lateInProgressSetDescriptorHeaps && !isUpscalerActive && commandList != nullptr)
    {
        auto config = Config::Instance();

        if (config->FGHudfixPersistentBindings.value_or_default())
            ResTrack_Dx12::OnSetDescriptorHeaps(commandList, NumDescriptorHeaps, ppDescriptorHeaps);

        if (config->ExtendedStateRestore.value_or_default() && ppDescriptorHeaps != nullptr)
        {
            std::unique_lock<std::shared_mutex> lock(descriptorHeapsMutex);

            DescriptorHeap temp {};
            temp.NumDescriptorHeaps = NumDescriptorHeaps;

            for (UINT i = 0; i < NumDescriptorHeaps; ++i)
                temp.Heaps[i] = ppDescriptorHeaps[i];

            descriptorHeaps.insert_or_assign(commandList, std::move(temp));
        }
    }

    s_SetDescriptorHeaps.o_earlyHook(commandList, NumDescriptorHeaps, ppDescriptorHeaps);
}

UINT GetRootParameterCount(ID3D12RootSignature* pRootSignature)
{
    std::unique_lock<std::shared_mutex> lock(rootSigParameterCountMutex);

    auto it = rootSigParameterCount.find(pRootSignature);
    return (it != rootSigParameterCount.end()) ? it->second : 0;
}

static UINT GetSerializedRootParameterCount(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc)
{
    if (desc == nullptr)
        return 0;

    switch (desc->Version)
    {
    case D3D_ROOT_SIGNATURE_VERSION_1_0:
        return desc->Desc_1_0.NumParameters;
    case D3D_ROOT_SIGNATURE_VERSION_1_1:
        return desc->Desc_1_1.NumParameters;
    case D3D_ROOT_SIGNATURE_VERSION_1_2:
        return desc->Desc_1_2.NumParameters;
    default:
        return 0;
    }
}

static void TrackCreatedRootSignature(ID3D12RootSignature* rootSignature,
                                      const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc, bool trackParameterCount,
                                      bool trackHudfix)
{
    if (rootSignature == nullptr || desc == nullptr)
        return;

    if (trackParameterCount)
    {
        std::unique_lock<std::shared_mutex> lock(rootSigParameterCountMutex);
        rootSigParameterCount.insert_or_assign(rootSignature, GetSerializedRootParameterCount(desc));
    }

    if (trackHudfix)
        ResTrack_Dx12::RegisterRootSignature(rootSignature, desc);
}

VALIDATE_HOOK(hkSetComputeRootSignature, PFN_SetComputeRootSignature)
static void hkSetComputeRootSignature(ID3D12GraphicsCommandList* commandList, ID3D12RootSignature* pRootSignature)
{
    if (!lateInProgressSetComputeRootSignature && !isUpscalerActive && commandList != nullptr)
    {
        auto config = Config::Instance();

        if (config->FGHudfixPersistentBindings.value_or_default())
            ResTrack_Dx12::OnSetComputeRootSignature(commandList, pRootSignature);

        if (config->RestoreComputeSignature.value_or_default() && pRootSignature != nullptr)
        {
            {
                auto paramCount = GetRootParameterCount(pRootSignature);
                std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

                auto& table = rootStates[commandList];
                table.resize(paramCount);
            }

            std::unique_lock<std::shared_mutex> lock(rootSignatureMutex);
            signatures.insert_or_assign(commandList, SignatureEntry { SignatureEntryType::Compute, pRootSignature });
        }
    }

    s_SetComputeRootSignature.o_earlyHook(commandList, pRootSignature);
}

VALIDATE_HOOK(hkSetComputeRootDescriptorTable, PFN_SetComputeRootDescriptorTable)
static void hkSetComputeRootDescriptorTable(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                            D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor)
{
    if (!lateInProgressSetComputeRootDescriptorTable && !isUpscalerActive && commandList != nullptr &&
        BaseDescriptor.ptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::Table;
            table[RootParameterIndex].rootDescriptorTable = BaseDescriptor;
        }
    }

    s_SetComputeRootDescriptorTable.o_earlyHook(commandList, RootParameterIndex, BaseDescriptor);
}

VALIDATE_HOOK(hkSetComputeRoot32BitConstants, PFN_SetComputeRoot32BitConstants)
static void hkSetComputeRoot32BitConstants(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                           UINT Num32BitValuesToSet, const void* pSrcData, UINT DestOffsetIn32BitValues)
{
    if (!lateInProgressSetComputeRoot32BitConstants && !isUpscalerActive && commandList != nullptr && pSrcData)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::Constants;
            table[RootParameterIndex].Num32BitValues = Num32BitValuesToSet;
            table[RootParameterIndex].DestOffset = DestOffsetIn32BitValues;
            auto* src = static_cast<const uint32_t*>(pSrcData);
            table[RootParameterIndex].Data.assign(src, src + Num32BitValuesToSet);
        }
    }

    s_SetComputeRoot32BitConstants.o_earlyHook(commandList, RootParameterIndex, Num32BitValuesToSet, pSrcData,
                                               DestOffsetIn32BitValues);
}

VALIDATE_HOOK(hkSetComputeRoot32BitConstant, PFN_SetComputeRoot32BitConstant)
static void hkSetComputeRoot32BitConstant(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex, UINT SrcData,
                                          UINT DestOffsetIn32BitValues)
{
    if (!lateInProgressSetComputeRoot32BitConstant && !isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::Constant;
            table[RootParameterIndex].DestOffset = DestOffsetIn32BitValues;
            table[RootParameterIndex].Data.assign(1, SrcData);
        }
    }

    s_SetComputeRoot32BitConstant.o_earlyHook(commandList, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
}

VALIDATE_HOOK(hkSetComputeRootConstantBufferView, PFN_SetComputeRootConstantBufferView)
static void hkSetComputeRootConstantBufferView(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                               D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    if (!lateInProgressSetComputeRootConstantBufferView && !isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::CBV;
            table[RootParameterIndex].bufferLocation = BufferLocation;
        }
    }

    s_SetComputeRootConstantBufferView.o_earlyHook(commandList, RootParameterIndex, BufferLocation);
}

VALIDATE_HOOK(hkSetComputeRootShaderResourceView, PFN_SetComputeRootShaderResourceView)
static void hkSetComputeRootShaderResourceView(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                               D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    if (!lateInProgressSetComputeRootShaderResourceView && !isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::SRV;
            table[RootParameterIndex].bufferLocation = BufferLocation;
        }
    }

    s_SetComputeRootShaderResourceView.o_earlyHook(commandList, RootParameterIndex, BufferLocation);

    lateInProgressSetComputeRootShaderResourceView = false;
}

VALIDATE_HOOK(hkSetComputeRootUnorderedAccessView, PFN_SetComputeRootUnorderedAccessView)
static void hkSetComputeRootUnorderedAccessView(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    if (lateInProgressSetComputeRootUnorderedAccessView && !isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::UAV;
            table[RootParameterIndex].bufferLocation = BufferLocation;
        }
    }

    s_SetComputeRootUnorderedAccessView.o_earlyHook(commandList, RootParameterIndex, BufferLocation);
}

VALIDATE_HOOK(hkSetGraphicsRootSignature, PFN_SetGraphicsRootSignature)
static void hkSetGraphicsRootSignature(ID3D12GraphicsCommandList* commandList, ID3D12RootSignature* pRootSignature)
{
    if (!lateInProgressSetGraphicsRootSignature && !isUpscalerActive && commandList != nullptr)
    {
        auto config = Config::Instance();

        if (config->FGHudfixPersistentBindings.value_or_default())
            ResTrack_Dx12::OnSetGraphicsRootSignature(commandList, pRootSignature);

        if (config->RestoreGraphicSignature.value_or_default() && pRootSignature != nullptr)
        {
            std::unique_lock<std::shared_mutex> lock(rootSignatureMutex);

            signatures.insert_or_assign(commandList, SignatureEntry { SignatureEntryType::Graphics, pRootSignature });
        }
    }

    s_SetGraphicsRootSignature.o_earlyHook(commandList, pRootSignature);
}

VALIDATE_HOOK(hkSetGraphicsRootDescriptorTable, PFN_SetGraphicsRootDescriptorTable)
static void hkSetGraphicsRootDescriptorTable(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                             D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor)
{
    if (!lateInProgressSetGraphicsRootDescriptorTable && !isUpscalerActive && commandList != nullptr &&
        BaseDescriptor.ptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::Table;
            table[RootParameterIndex].rootDescriptorTable = BaseDescriptor;
        }
    }

    s_SetGraphicsRootDescriptorTable.o_earlyHook(commandList, RootParameterIndex, BaseDescriptor);
}

VALIDATE_HOOK(hkSetGraphicsRoot32BitConstants, PFN_SetGraphicsRoot32BitConstants)
static void hkSetGraphicsRoot32BitConstants(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                            UINT Num32BitValuesToSet, const void* pSrcData,
                                            UINT DestOffsetIn32BitValues)
{
    if (!lateInProgressSetGraphicsRoot32BitConstants && !isUpscalerActive && commandList != nullptr && pSrcData)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::Constants;
            table[RootParameterIndex].Num32BitValues = Num32BitValuesToSet;
            table[RootParameterIndex].DestOffset = DestOffsetIn32BitValues;
            auto* src = static_cast<const uint32_t*>(pSrcData);
            table[RootParameterIndex].Data.assign(src, src + Num32BitValuesToSet);
        }
    }

    s_SetGraphicsRoot32BitConstants.o_earlyHook(commandList, RootParameterIndex, Num32BitValuesToSet, pSrcData,
                                                DestOffsetIn32BitValues);
}

VALIDATE_HOOK(hkSetGraphicsRoot32BitConstant, PFN_SetGraphicsRoot32BitConstant)
static void hkSetGraphicsRoot32BitConstant(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                           UINT SrcData, UINT DestOffsetIn32BitValues)
{
    if (!lateInProgressSetGraphicsRoot32BitConstant && !isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::Constant;
            table[RootParameterIndex].DestOffset = DestOffsetIn32BitValues;
            table[RootParameterIndex].Data.assign(1, SrcData);
        }
    }

    s_SetGraphicsRoot32BitConstant.o_earlyHook(commandList, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
}

VALIDATE_HOOK(hkSetGraphicsRootConstantBufferView, PFN_SetGraphicsRootConstantBufferView)
static void hkSetGraphicsRootConstantBufferView(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    if (!lateInProgressSetGraphicsRootConstantBufferView && !isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::CBV;
            table[RootParameterIndex].bufferLocation = BufferLocation;
        }
    }

    s_SetGraphicsRootConstantBufferView.o_earlyHook(commandList, RootParameterIndex, BufferLocation);
}

VALIDATE_HOOK(hkSetGraphicsRootShaderResourceView, PFN_SetGraphicsRootShaderResourceView)
static void hkSetGraphicsRootShaderResourceView(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    if (!lateInProgressSetGraphicsRootShaderResourceView && !isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::SRV;
            table[RootParameterIndex].bufferLocation = BufferLocation;
        }
    }

    s_SetGraphicsRootShaderResourceView.o_earlyHook(commandList, RootParameterIndex, BufferLocation);

    lateInProgressSetGraphicsRootShaderResourceView = false;
}

VALIDATE_HOOK(hkSetGraphicsRootUnorderedAccessView, PFN_SetGraphicsRootUnorderedAccessView)
static void hkSetGraphicsRootUnorderedAccessView(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                 D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    if (lateInProgressSetGraphicsRootUnorderedAccessView && !isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::UAV;
            table[RootParameterIndex].bufferLocation = BufferLocation;
        }
    }

    s_SetGraphicsRootUnorderedAccessView.o_earlyHook(commandList, RootParameterIndex, BufferLocation);
}

// Late hooks, from upscaler eval
VALIDATE_HOOK(hkCloseLate, PFN_Close)
static HRESULT hkCloseLate(ID3D12GraphicsCommandList* commandList)
{
    auto result = s_Close.o_lateHook(commandList);
    ClearCmdListState(commandList);
    return result;
}

VALIDATE_HOOK(hkSetPipelineStateLate, PFN_SetPipelineState)
static void hkSetPipelineStateLate(ID3D12GraphicsCommandList* commandList, ID3D12PipelineState* pPipelineState)
{
    lateInProgressSetPipelineState = true;

    if (!isUpscalerActive && commandList != nullptr && pPipelineState != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(pipelineStatesMutex);
        pipelineStates.insert_or_assign(commandList, pPipelineState);
    }

    s_SetPipelineState.o_lateHook(commandList, pPipelineState);

    lateInProgressSetPipelineState = false;
}

VALIDATE_HOOK(hkSetDescriptorHeapsLate, PFN_SetDescriptorHeaps)
static void hkSetDescriptorHeapsLate(ID3D12GraphicsCommandList* commandList, UINT NumDescriptorHeaps,
                                     ID3D12DescriptorHeap* const* ppDescriptorHeaps)
{
    lateInProgressSetDescriptorHeaps = true;

    if (!isUpscalerActive && commandList != nullptr)
    {
        auto config = Config::Instance();

        if (config->FGHudfixPersistentBindings.value_or_default())
            ResTrack_Dx12::OnSetDescriptorHeaps(commandList, NumDescriptorHeaps, ppDescriptorHeaps);

        if (config->ExtendedStateRestore.value_or_default() && ppDescriptorHeaps != nullptr)
        {
            std::unique_lock<std::shared_mutex> lock(descriptorHeapsMutex);

            DescriptorHeap temp {};
            temp.NumDescriptorHeaps = NumDescriptorHeaps;

            for (UINT i = 0; i < NumDescriptorHeaps; ++i)
                temp.Heaps[i] = ppDescriptorHeaps[i];

            descriptorHeaps.insert_or_assign(commandList, std::move(temp));
        }
    }

    s_SetDescriptorHeaps.o_lateHook(commandList, NumDescriptorHeaps, ppDescriptorHeaps);

    lateInProgressSetDescriptorHeaps = false;
}

VALIDATE_HOOK(hkSetComputeRootSignatureLate, PFN_SetComputeRootSignature)
static void hkSetComputeRootSignatureLate(ID3D12GraphicsCommandList* commandList, ID3D12RootSignature* pRootSignature)
{
    lateInProgressSetComputeRootSignature = true;

    if (!isUpscalerActive && commandList != nullptr)
    {
        auto config = Config::Instance();

        if (config->FGHudfixPersistentBindings.value_or_default())
            ResTrack_Dx12::OnSetComputeRootSignature(commandList, pRootSignature);

        if (config->RestoreComputeSignature.value_or_default() && pRootSignature != nullptr)
        {
            {
                auto paramCount = GetRootParameterCount(pRootSignature);
                std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

                auto& table = rootStates[commandList];
                table.resize(paramCount);
            }

            std::unique_lock<std::shared_mutex> lock(rootSignatureMutex);
            signatures.insert_or_assign(commandList, SignatureEntry { SignatureEntryType::Compute, pRootSignature });
        }
    }

    s_SetComputeRootSignature.o_lateHook(commandList, pRootSignature);

    lateInProgressSetComputeRootSignature = false;
}

VALIDATE_HOOK(hkSetComputeRootDescriptorTableLate, PFN_SetComputeRootDescriptorTable)
static void hkSetComputeRootDescriptorTableLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor)
{
    lateInProgressSetComputeRootDescriptorTable = true;

    if (!isUpscalerActive && commandList != nullptr && BaseDescriptor.ptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);
        auto& table = rootStates[commandList];

        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::Table;
            table[RootParameterIndex].rootDescriptorTable = BaseDescriptor;
        }
    }

    s_SetComputeRootDescriptorTable.o_lateHook(commandList, RootParameterIndex, BaseDescriptor);

    lateInProgressSetComputeRootDescriptorTable = false;
}

VALIDATE_HOOK(hkSetComputeRoot32BitConstantsLate, PFN_SetComputeRoot32BitConstants)
static void hkSetComputeRoot32BitConstantsLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                               UINT Num32BitValuesToSet, const void* pSrcData,
                                               UINT DestOffsetIn32BitValues)
{
    lateInProgressSetComputeRoot32BitConstants = true;

    if (!isUpscalerActive && commandList != nullptr && pSrcData)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::Constants;
            table[RootParameterIndex].Num32BitValues = Num32BitValuesToSet;
            table[RootParameterIndex].DestOffset = DestOffsetIn32BitValues;
            auto* src = static_cast<const uint32_t*>(pSrcData);
            table[RootParameterIndex].Data.assign(src, src + Num32BitValuesToSet);
        }
    }

    s_SetComputeRoot32BitConstants.o_lateHook(commandList, RootParameterIndex, Num32BitValuesToSet, pSrcData,
                                              DestOffsetIn32BitValues);

    lateInProgressSetComputeRoot32BitConstants = false;
}

VALIDATE_HOOK(hkSetComputeRoot32BitConstantLate, PFN_SetComputeRoot32BitConstant)
static void hkSetComputeRoot32BitConstantLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                              UINT SrcData, UINT DestOffsetIn32BitValues)
{
    lateInProgressSetComputeRoot32BitConstant = true;

    if (!isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::Constant;
            table[RootParameterIndex].DestOffset = DestOffsetIn32BitValues;
            table[RootParameterIndex].Data.assign(1, SrcData);
        }
    }

    s_SetComputeRoot32BitConstant.o_lateHook(commandList, RootParameterIndex, SrcData, DestOffsetIn32BitValues);

    lateInProgressSetComputeRoot32BitConstant = false;
}

VALIDATE_HOOK(hkSetComputeRootConstantBufferViewLate, PFN_SetComputeRootConstantBufferView)
static void hkSetComputeRootConstantBufferViewLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                   D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    lateInProgressSetComputeRootConstantBufferView = true;

    if (!isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::CBV;
            table[RootParameterIndex].bufferLocation = BufferLocation;
        }
    }

    s_SetComputeRootConstantBufferView.o_lateHook(commandList, RootParameterIndex, BufferLocation);

    lateInProgressSetComputeRootConstantBufferView = false;
}

VALIDATE_HOOK(hkSetComputeRootShaderResourceViewLate, PFN_SetComputeRootShaderResourceView)
static void hkSetComputeRootShaderResourceViewLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                   D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    lateInProgressSetComputeRootShaderResourceView = true;

    if (!isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::SRV;
            table[RootParameterIndex].bufferLocation = BufferLocation;
        }
    }

    s_SetComputeRootShaderResourceView.o_lateHook(commandList, RootParameterIndex, BufferLocation);

    lateInProgressSetComputeRootShaderResourceView = false;
}

VALIDATE_HOOK(hkSetComputeRootUnorderedAccessViewLate, PFN_SetComputeRootUnorderedAccessView)
static void hkSetComputeRootUnorderedAccessViewLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                    D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    lateInProgressSetComputeRootUnorderedAccessView = true;

    if (!isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::UAV;
            table[RootParameterIndex].bufferLocation = BufferLocation;
        }
    }

    s_SetComputeRootUnorderedAccessView.o_lateHook(commandList, RootParameterIndex, BufferLocation);

    lateInProgressSetComputeRootUnorderedAccessView = false;
}

VALIDATE_HOOK(hkSetGraphicsRootSignatureLate, PFN_SetGraphicsRootSignature)
static void hkSetGraphicsRootSignatureLate(ID3D12GraphicsCommandList* commandList, ID3D12RootSignature* pRootSignature)
{
    lateInProgressSetGraphicsRootSignature = true;

    if (!isUpscalerActive && commandList != nullptr)
    {
        auto config = Config::Instance();

        if (config->FGHudfixPersistentBindings.value_or_default())
            ResTrack_Dx12::OnSetGraphicsRootSignature(commandList, pRootSignature);

        if (config->RestoreGraphicSignature.value_or_default() && pRootSignature != nullptr)
        {
            std::unique_lock<std::shared_mutex> lock(rootSignatureMutex);
            signatures.insert_or_assign(commandList, SignatureEntry { SignatureEntryType::Graphics, pRootSignature });
        }
    }

    s_SetGraphicsRootSignature.o_lateHook(commandList, pRootSignature);
    lateInProgressSetGraphicsRootSignature = false;
}

VALIDATE_HOOK(hkSetGraphicsRootDescriptorTableLate, PFN_SetGraphicsRootDescriptorTable)
static void hkSetGraphicsRootDescriptorTableLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                 D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor)
{
    lateInProgressSetGraphicsRootDescriptorTable = true;

    if (!isUpscalerActive && commandList != nullptr && BaseDescriptor.ptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::Table;
            table[RootParameterIndex].rootDescriptorTable = BaseDescriptor;
        }
    }

    s_SetGraphicsRootDescriptorTable.o_lateHook(commandList, RootParameterIndex, BaseDescriptor);

    lateInProgressSetGraphicsRootDescriptorTable = false;
}

VALIDATE_HOOK(hkSetGraphicsRoot32BitConstantsLate, PFN_SetGraphicsRoot32BitConstants)
static void hkSetGraphicsRoot32BitConstantsLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                UINT Num32BitValuesToSet, const void* pSrcData,
                                                UINT DestOffsetIn32BitValues)
{
    lateInProgressSetGraphicsRoot32BitConstants = true;

    if (!isUpscalerActive && commandList != nullptr && pSrcData)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::Constants;
            table[RootParameterIndex].Num32BitValues = Num32BitValuesToSet;
            table[RootParameterIndex].DestOffset = DestOffsetIn32BitValues;
            auto* src = static_cast<const uint32_t*>(pSrcData);
            table[RootParameterIndex].Data.assign(src, src + Num32BitValuesToSet);
        }
    }

    s_SetGraphicsRoot32BitConstants.o_lateHook(commandList, RootParameterIndex, Num32BitValuesToSet, pSrcData,
                                               DestOffsetIn32BitValues);

    lateInProgressSetGraphicsRoot32BitConstants = false;
}

VALIDATE_HOOK(hkSetGraphicsRoot32BitConstantLate, PFN_SetGraphicsRoot32BitConstant)
static void hkSetGraphicsRoot32BitConstantLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                               UINT SrcData, UINT DestOffsetIn32BitValues)
{
    lateInProgressSetGraphicsRoot32BitConstant = true;

    if (!isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::Constant;
            table[RootParameterIndex].DestOffset = DestOffsetIn32BitValues;
            table[RootParameterIndex].Data.assign(1, SrcData);
        }
    }

    s_SetGraphicsRoot32BitConstant.o_lateHook(commandList, RootParameterIndex, SrcData, DestOffsetIn32BitValues);

    lateInProgressSetGraphicsRoot32BitConstant = false;
}

VALIDATE_HOOK(hkSetGraphicsRootConstantBufferViewLate, PFN_SetGraphicsRootConstantBufferView)
static void hkSetGraphicsRootConstantBufferViewLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                    D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    lateInProgressSetGraphicsRootConstantBufferView = true;

    if (!isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::CBV;
            table[RootParameterIndex].bufferLocation = BufferLocation;
        }
    }

    s_SetGraphicsRootConstantBufferView.o_lateHook(commandList, RootParameterIndex, BufferLocation);

    lateInProgressSetGraphicsRootConstantBufferView = false;
}

VALIDATE_HOOK(hkSetGraphicsRootShaderResourceViewLate, PFN_SetGraphicsRootShaderResourceView)
static void hkSetGraphicsRootShaderResourceViewLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                    D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    lateInProgressSetGraphicsRootShaderResourceView = true;

    if (!isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::SRV;
            table[RootParameterIndex].bufferLocation = BufferLocation;
        }
    }

    s_SetGraphicsRootShaderResourceView.o_lateHook(commandList, RootParameterIndex, BufferLocation);

    lateInProgressSetGraphicsRootShaderResourceView = false;
}

VALIDATE_HOOK(hkSetGraphicsRootUnorderedAccessViewLate, PFN_SetGraphicsRootUnorderedAccessView)
static void hkSetGraphicsRootUnorderedAccessViewLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                     D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    lateInProgressSetGraphicsRootUnorderedAccessView = true;

    if (!isUpscalerActive && commandList != nullptr)
    {
        std::unique_lock<std::shared_mutex> lock(rootStatesMutex);

        auto& table = rootStates[commandList];
        if (RootParameterIndex < table.size())
        {
            table[RootParameterIndex].type = RootEntryType::UAV;
            table[RootParameterIndex].bufferLocation = BufferLocation;
        }
    }

    s_SetGraphicsRootUnorderedAccessView.o_lateHook(commandList, RootParameterIndex, BufferLocation);

    lateInProgressSetGraphicsRootUnorderedAccessView = false;
}

void D3D12Hooks::HookToCommandListLate(ID3D12GraphicsCommandList* commandList)
{
    if (s_SetComputeRootSignature.o_lateHook || s_SetGraphicsRootSignature.o_lateHook)
        return;

    PVOID* pVTable = *(PVOID**) commandList;

    auto config = Config::Instance();
    const bool restoreComputeSignature = config->RestoreComputeSignature.value_or_default();
    const bool restoreGraphicSignature = config->RestoreGraphicSignature.value_or_default();
    const bool extendedRestoreSignature = config->ExtendedStateRestore.value_or_default();
    const bool persistentBindings = config->FGHudfixPersistentBindings.value_or_default();

    s_Close.o_lateHook = (PFN_Close) pVTable[9];
    s_SetPipelineState.o_lateHook = (PFN_SetPipelineState) pVTable[25];
    s_SetDescriptorHeaps.o_lateHook = (PFN_SetDescriptorHeaps) pVTable[28];
    s_SetComputeRootSignature.o_lateHook = (PFN_SetComputeRootSignature) pVTable[29];
    s_SetGraphicsRootSignature.o_lateHook = (PFN_SetGraphicsRootSignature) pVTable[30];
    s_SetComputeRootDescriptorTable.o_lateHook = (PFN_SetComputeRootDescriptorTable) pVTable[31];
    s_SetComputeRoot32BitConstant.o_lateHook = (PFN_SetComputeRoot32BitConstant) pVTable[33];
    s_SetComputeRoot32BitConstants.o_lateHook = (PFN_SetComputeRoot32BitConstants) pVTable[35];
    s_SetComputeRootConstantBufferView.o_lateHook = (PFN_SetComputeRootConstantBufferView) pVTable[37];
    s_SetComputeRootShaderResourceView.o_lateHook = (PFN_SetComputeRootShaderResourceView) pVTable[39];
    s_SetComputeRootUnorderedAccessView.o_lateHook = (PFN_SetComputeRootUnorderedAccessView) pVTable[41];

    if (s_SetPipelineState.o_lateHook || s_SetDescriptorHeaps.o_lateHook || s_SetComputeRootSignature.o_lateHook ||
        s_SetGraphicsRootSignature.o_lateHook || s_SetComputeRootDescriptorTable.o_lateHook ||
        s_SetComputeRoot32BitConstant.o_lateHook || s_SetComputeRoot32BitConstants.o_lateHook ||
        s_SetComputeRootConstantBufferView.o_lateHook || s_SetComputeRootShaderResourceView.o_lateHook ||
        s_SetComputeRootUnorderedAccessView.o_lateHook)
    {
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());

        // Common
        if ((restoreComputeSignature || restoreGraphicSignature) && s_Close.o_lateHook != nullptr)
            DetourAttach(&(PVOID&) s_Close.o_lateHook, hkCloseLate);

        if (extendedRestoreSignature && s_SetPipelineState.o_lateHook != nullptr)
            DetourAttach(&(PVOID&) s_SetPipelineState.o_lateHook, hkSetPipelineStateLate);

        if (s_SetDescriptorHeaps.o_lateHook != nullptr &&
            (extendedRestoreSignature || (persistentBindings && State::Instance().activeFgInput == FGInput::Upscaler)))
        {
            DetourAttach(&(PVOID&) s_SetDescriptorHeaps.o_lateHook, hkSetDescriptorHeapsLate);
        }

        if (restoreComputeSignature)
        {
            if (s_SetComputeRootSignature.o_lateHook != nullptr)
                DetourAttach(&(PVOID&) s_SetComputeRootSignature.o_lateHook, hkSetComputeRootSignatureLate);

            if (extendedRestoreSignature)
            {

                if (s_SetComputeRootDescriptorTable.o_lateHook != nullptr)
                {
                    DetourAttach(&(PVOID&) s_SetComputeRootDescriptorTable.o_lateHook,
                                 hkSetComputeRootDescriptorTableLate);
                }

                if (s_SetComputeRoot32BitConstant.o_lateHook != nullptr)
                {
                    DetourAttach(&(PVOID&) s_SetComputeRoot32BitConstant.o_lateHook, hkSetComputeRoot32BitConstantLate);
                }

                if (s_SetComputeRoot32BitConstants.o_lateHook != nullptr)
                {
                    DetourAttach(&(PVOID&) s_SetComputeRoot32BitConstants.o_lateHook,
                                 hkSetComputeRoot32BitConstantsLate);
                }

                if (s_SetComputeRootConstantBufferView.o_lateHook != nullptr)
                {
                    DetourAttach(&(PVOID&) s_SetComputeRootConstantBufferView.o_lateHook,
                                 hkSetComputeRootConstantBufferViewLate);
                }

                if (s_SetComputeRootShaderResourceView.o_lateHook != nullptr)
                {
                    DetourAttach(&(PVOID&) s_SetComputeRootShaderResourceView.o_lateHook,
                                 hkSetComputeRootShaderResourceViewLate);
                }

                if (s_SetComputeRootUnorderedAccessView.o_lateHook != nullptr)
                {
                    DetourAttach(&(PVOID&) s_SetComputeRootUnorderedAccessView.o_lateHook,
                                 hkSetComputeRootUnorderedAccessViewLate);
                }
            }
        }

        if (restoreGraphicSignature)
        {
            if (s_SetGraphicsRootSignature.o_lateHook != nullptr)
                DetourAttach(&(PVOID&) s_SetGraphicsRootSignature.o_lateHook, hkSetGraphicsRootSignatureLate);

            if (extendedRestoreSignature)
            {

                if (s_SetGraphicsRootDescriptorTable.o_lateHook != nullptr)
                {
                    DetourAttach(&(PVOID&) s_SetGraphicsRootDescriptorTable.o_lateHook,
                                 hkSetGraphicsRootDescriptorTableLate);
                }

                if (s_SetGraphicsRoot32BitConstant.o_lateHook != nullptr)
                {
                    DetourAttach(&(PVOID&) s_SetGraphicsRoot32BitConstant.o_lateHook,
                                 hkSetGraphicsRoot32BitConstantLate);
                }

                if (s_SetGraphicsRoot32BitConstants.o_lateHook != nullptr)
                {
                    DetourAttach(&(PVOID&) s_SetGraphicsRoot32BitConstants.o_lateHook,
                                 hkSetGraphicsRoot32BitConstantsLate);
                }

                if (s_SetGraphicsRootConstantBufferView.o_lateHook != nullptr)
                {
                    DetourAttach(&(PVOID&) s_SetGraphicsRootConstantBufferView.o_lateHook,
                                 hkSetGraphicsRootConstantBufferViewLate);
                }

                if (s_SetGraphicsRootShaderResourceView.o_lateHook != nullptr)
                {
                    DetourAttach(&(PVOID&) s_SetGraphicsRootShaderResourceView.o_lateHook,
                                 hkSetGraphicsRootShaderResourceViewLate);
                }

                if (s_SetGraphicsRootUnorderedAccessView.o_lateHook != nullptr)
                {
                    DetourAttach(&(PVOID&) s_SetGraphicsRootUnorderedAccessView.o_lateHook,
                                 hkSetGraphicsRootUnorderedAccessViewLate);
                }
            }
        }

        if (DetourTransactionCommit() == NO_ERROR)
        {
            LOG_DEBUG("Hooked RootSignature functions Late");
        }
        else
        {
            s_Close.o_lateHook = nullptr;
            s_SetPipelineState.o_lateHook = nullptr;
            s_SetDescriptorHeaps.o_lateHook = nullptr;
            s_SetComputeRootSignature.o_lateHook = nullptr;
            s_SetGraphicsRootSignature.o_lateHook = nullptr;
            s_SetComputeRootDescriptorTable.o_lateHook = nullptr;
            s_SetComputeRoot32BitConstant.o_lateHook = nullptr;
            s_SetComputeRoot32BitConstants.o_lateHook = nullptr;
            s_SetComputeRootConstantBufferView.o_lateHook = nullptr;
            s_SetComputeRootShaderResourceView.o_lateHook = nullptr;
            s_SetComputeRootUnorderedAccessView.o_lateHook = nullptr;

            LOG_WARN("Hooking RootSignature Late failed");
        }
    }
    else
    {
        LOG_WARN("Late hooks into RootSignature are nullptr");
    }
}

static void HookToCommandList(ID3D12Device* InDevice)
{
    if (s_SetComputeRootSignature.o_earlyHook != nullptr || s_SetGraphicsRootSignature.o_earlyHook != nullptr)
        return;

    ID3D12GraphicsCommandList* commandList = nullptr;
    ID3D12CommandAllocator* commandAllocator = nullptr;

    if (InDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&commandAllocator)) == S_OK)
    {
        if (InDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, commandAllocator, nullptr,
                                        IID_PPV_ARGS(&commandList)) == S_OK)
        {
            // Get the vtable pointer
            PVOID* pVTable = *(PVOID**) commandList;

            auto config = Config::Instance();
            const bool extendedRestoreSignature = config->ExtendedStateRestore.value_or_default();
            const bool persistentBindings = config->FGHudfixPersistentBindings.value_or_default();

            s_Close.o_earlyHook = (PFN_Close) pVTable[9];
            s_SetPipelineState.o_earlyHook = (PFN_SetPipelineState) pVTable[25];
            s_SetDescriptorHeaps.o_earlyHook = (PFN_SetDescriptorHeaps) pVTable[28];
            s_SetComputeRootSignature.o_earlyHook = (PFN_SetComputeRootSignature) pVTable[29];
            s_SetGraphicsRootSignature.o_earlyHook = (PFN_SetGraphicsRootSignature) pVTable[30];
            s_SetComputeRootDescriptorTable.o_earlyHook = (PFN_SetComputeRootDescriptorTable) pVTable[31];
            s_SetComputeRoot32BitConstant.o_earlyHook = (PFN_SetComputeRoot32BitConstant) pVTable[33];
            s_SetComputeRoot32BitConstants.o_earlyHook = (PFN_SetComputeRoot32BitConstants) pVTable[35];
            s_SetComputeRootConstantBufferView.o_earlyHook = (PFN_SetComputeRootConstantBufferView) pVTable[37];
            s_SetComputeRootShaderResourceView.o_earlyHook = (PFN_SetComputeRootShaderResourceView) pVTable[39];
            s_SetComputeRootUnorderedAccessView.o_earlyHook = (PFN_SetComputeRootUnorderedAccessView) pVTable[41];

            if (s_SetPipelineState.o_earlyHook || s_SetDescriptorHeaps.o_earlyHook ||
                s_SetComputeRootSignature.o_earlyHook || s_SetGraphicsRootSignature.o_earlyHook ||
                s_SetComputeRootDescriptorTable.o_earlyHook || s_SetComputeRoot32BitConstant.o_earlyHook ||
                s_SetComputeRoot32BitConstants.o_earlyHook || s_SetComputeRootConstantBufferView.o_earlyHook ||
                s_SetComputeRootShaderResourceView.o_earlyHook || s_SetComputeRootUnorderedAccessView.o_earlyHook)
            {
                DetourTransactionBegin();
                DetourUpdateThread(GetCurrentThread());

                if (s_Close.o_earlyHook != nullptr)
                    DetourAttach(&(PVOID&) s_Close.o_earlyHook, hkClose);

                if (s_SetPipelineState.o_earlyHook != nullptr && extendedRestoreSignature)
                    DetourAttach(&(PVOID&) s_SetPipelineState.o_earlyHook, hkSetPipelineState);

                if (s_SetDescriptorHeaps.o_earlyHook != nullptr &&
                    (extendedRestoreSignature ||
                     (persistentBindings && State::Instance().activeFgInput == FGInput::Upscaler)))
                {
                    DetourAttach(&(PVOID&) s_SetDescriptorHeaps.o_earlyHook, hkSetDescriptorHeaps);
                }

                if (s_SetComputeRootSignature.o_earlyHook != nullptr)
                    DetourAttach(&(PVOID&) s_SetComputeRootSignature.o_earlyHook, hkSetComputeRootSignature);

                if (s_SetGraphicsRootSignature.o_earlyHook != nullptr)
                    DetourAttach(&(PVOID&) s_SetGraphicsRootSignature.o_earlyHook, hkSetGraphicsRootSignature);

                if (s_SetComputeRootDescriptorTable.o_earlyHook != nullptr && extendedRestoreSignature)
                    DetourAttach(&(PVOID&) s_SetComputeRootDescriptorTable.o_earlyHook,
                                 hkSetComputeRootDescriptorTable);

                if (s_SetComputeRoot32BitConstant.o_earlyHook != nullptr && extendedRestoreSignature)
                    DetourAttach(&(PVOID&) s_SetComputeRoot32BitConstant.o_earlyHook, hkSetComputeRoot32BitConstant);

                if (s_SetComputeRoot32BitConstants.o_earlyHook != nullptr && extendedRestoreSignature)
                    DetourAttach(&(PVOID&) s_SetComputeRoot32BitConstants.o_earlyHook, hkSetComputeRoot32BitConstants);

                if (s_SetComputeRootConstantBufferView.o_earlyHook != nullptr && extendedRestoreSignature)
                {
                    DetourAttach(&(PVOID&) s_SetComputeRootConstantBufferView.o_earlyHook,
                                 hkSetComputeRootConstantBufferView);
                }

                if (s_SetComputeRootShaderResourceView.o_earlyHook != nullptr && extendedRestoreSignature)
                {
                    DetourAttach(&(PVOID&) s_SetComputeRootShaderResourceView.o_earlyHook,
                                 hkSetComputeRootShaderResourceView);
                }

                if (s_SetComputeRootUnorderedAccessView.o_earlyHook != nullptr && extendedRestoreSignature)
                {
                    DetourAttach(&(PVOID&) s_SetComputeRootUnorderedAccessView.o_earlyHook,
                                 hkSetComputeRootUnorderedAccessView);
                }

                if (DetourTransactionCommit() == NO_ERROR)
                {
                    LOG_DEBUG("Hooked RootSignature functions");
                }
                else
                {
                    s_Close.o_earlyHook = nullptr;
                    s_SetPipelineState.o_earlyHook = nullptr;
                    s_SetDescriptorHeaps.o_earlyHook = nullptr;
                    s_SetComputeRootSignature.o_earlyHook = nullptr;
                    s_SetGraphicsRootSignature.o_earlyHook = nullptr;
                    s_SetComputeRootDescriptorTable.o_earlyHook = nullptr;
                    s_SetComputeRoot32BitConstant.o_earlyHook = nullptr;
                    s_SetComputeRoot32BitConstants.o_earlyHook = nullptr;
                    s_SetComputeRootConstantBufferView.o_earlyHook = nullptr;
                    s_SetComputeRootShaderResourceView.o_earlyHook = nullptr;
                    s_SetComputeRootUnorderedAccessView.o_earlyHook = nullptr;

                    LOG_WARN("Hooking RootSignature failed");
                }
            }
            else
            {
                LOG_WARN("Early hooks into RootSignature are nullptr");
            }

            commandList->Close();
            commandList->Release();
        }

        commandAllocator->Reset();
        commandAllocator->Release();
    }
}

static void UnhookAll()
{
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    if (s_Close.o_earlyHook != nullptr)
    {
        DetourDetach(&(PVOID&) s_Close.o_earlyHook, hkClose);
        s_Close.o_earlyHook = nullptr;
    }

    if (s_SetComputeRootSignature.o_earlyHook != nullptr)
    {
        DetourDetach(&(PVOID&) s_SetComputeRootSignature.o_earlyHook, hkSetComputeRootSignature);
        s_SetComputeRootSignature.o_earlyHook = nullptr;
    }

    if (s_SetGraphicsRootSignature.o_earlyHook != nullptr)
    {
        DetourDetach(&(PVOID&) s_SetGraphicsRootSignature.o_earlyHook, hkSetGraphicsRootSignature);
        s_SetGraphicsRootSignature.o_earlyHook = nullptr;
    }
}

VALIDATE_HOOK(hkD3D12CreateDevice, D3d12Proxy::PFN_D3D12CreateDevice)
static HRESULT hkD3D12CreateDevice(IUnknown* pAdapter, D3D_FEATURE_LEVEL MinimumFeatureLevel, REFIID riid,
                                   void** ppDevice)
{
    LOG_DEBUG("Adapter: {:X}, Level: {:X}, Caller: {}", (size_t) pAdapter, (UINT) MinimumFeatureLevel,
              Util::WhoIsTheCaller(_ReturnAddress()));

#ifdef ENABLE_DEBUG_LAYER_DX12
    LOG_WARN("Debug layers active!");
    if (debugController == nullptr && D3D12GetDebugInterface(IID_PPV_ARGS(&debugController)) == S_OK)
    {
        debugController->EnableDebugLayer();

#ifdef ENABLE_GPU_VALIDATION
        LOG_WARN("GPU Based Validation active!");
        debugController->SetEnableGPUBasedValidation(TRUE);
#endif

        debugController->Release();
    }
#endif
    IdentifyGpu::updateD3d12Capabilities(o_D3D12CreateDevice);

    DXGI_ADAPTER_DESC desc {};
    std::wstring szName;
    bool nonPrimaryGpu = false;
    if (pAdapter != nullptr && MinimumFeatureLevel != D3D_FEATURE_LEVEL_1_0_CORE)
    {
        ScopedSkipSpoofingThread skipSpoofingThread {};

        if (((IDXGIAdapter*) pAdapter)->GetDesc(&desc) == S_OK)
        {
            szName = desc.Description;
            LOG_INFO("Adapter Desc: {}", wstring_to_string(szName));

            auto primaryGpu = IdentifyGpu::getPrimaryGpu();
            if (primaryGpu.vendorId != VendorId::Invalid && !IsEqualLUID(desc.AdapterLuid, primaryGpu.luid))
            {
                LOG_WARN("D3D12Device created with non-primary GPU");
                nonPrimaryGpu = true;
            }
        }
    }

    auto minLevel = MinimumFeatureLevel;
    if (Config::Instance()->SpoofFeatureLevel.value_or_default() && MinimumFeatureLevel != D3D_FEATURE_LEVEL_1_0_CORE)
    {
        LOG_INFO("Forcing feature level 0xb000 for new device");
        minLevel = D3D_FEATURE_LEVEL_11_0;
    }

    if (ppDevice == nullptr)
    {
        LOG_TRACE("ppDevice is nullptr");

        _creatingD3D12Device = true;
        ScopedCreatingD3DDevice skipCreatingD3DDevice {};
        auto result = o_D3D12CreateDevice(pAdapter, minLevel, riid, ppDevice);
        _creatingD3D12Device = false;

        return result;
    }

    HRESULT result;
    _creatingD3D12Device = true;
    {
        std::scoped_lock probeLock(IdentifyGpu::probeDeviceMutex);

        if (desc.VendorId == VendorId::Intel)
        {
            ScopedSkipSpoofingThread skipSpoofingThread {};
            result = o_D3D12CreateDevice(pAdapter, minLevel, riid, ppDevice);
        }
        else
        {
            ScopedCreatingD3DDevice skipCreatingD3DDevice {};
            result = o_D3D12CreateDevice(pAdapter, minLevel, riid, ppDevice);
        }
    }
    _creatingD3D12Device = false;

    LOG_DEBUG("o_D3D12CreateDevice result: {:X}", (UINT) result);

    // Devices created while detecting GPUs are probes, not the game's
    const bool detectingGpus = IdentifyGpu::isDetecting();
    if (detectingGpus)
        LOG_DEBUG("Device created during GPU detection, not tracking it");

    if (result == S_OK && ppDevice != nullptr && MinimumFeatureLevel != D3D_FEATURE_LEVEL_1_0_CORE && !nonPrimaryGpu &&
        !detectingGpus)
    {
        // Becomes current with the game's swapchain (D3D12Hooks::CaptureDevice), devices of mods are only hooked
        LOG_DEBUG("Device created: {0:X}", (size_t) *ppDevice);
        auto* const createdDevice = (ID3D12Device*) *ppDevice;

        if (desc.VendorId == VendorId::Intel && Config::Instance()->UESpoofIntelAtomics64.value_or_default())
        {
            IGDExtProxy::EnableAtomicSupport(createdDevice);
            _intelD3D12Device = createdDevice;
            _intelD3D12DeviceRefTarget = _intelD3D12Device->AddRef();

            if (auto original = OriginalD3D12DeviceRelease(_intelD3D12Device))
                original(_intelD3D12Device);
            else
                _intelD3D12Device->Release();
        }

        // if (Config::Instance()->UESpoofIntelAtomics64.value_or_default())
        //     UnhookDevice();

        if (State::Instance().gameQuirks & GameQuirk::CreateSLOnThe2ndDevice)
        {
            static void* lastDevice = nullptr;

            if (lastDevice && lastDevice != *ppDevice && StreamlineProxy::IsD3D12Inited() &&
                StreamlineProxy::SetD3D12Device(*ppDevice, true) == sl::Result::eOk)
            {
                auto reflexConst = sl::ReflexOptions {};
                reflexConst.mode = sl::ReflexMode::eLowLatency;
                reflexConst.useMarkersToOptimize = false;

                auto result = StreamlineProxy::ReflexSetOptions()(reflexConst);
                LOG_TRACE("ReflexSetOptions");
            }

            lastDevice = *ppDevice;
        }

        HookToDevice(createdDevice);
        _d3d12Captured = true;

        State::Instance().AddD3D12Device((ID3D12Device*) *ppDevice);
        HookD3D12DeviceRelease((ID3D12Device*) *ppDevice);

#ifdef ENABLE_DEBUG_LAYER_DX12
        if (infoQueue != nullptr)
            infoQueue->Release();

        if (infoQueue1 != nullptr)
            infoQueue1->Release();

        if (createdDevice->QueryInterface(IID_PPV_ARGS(&infoQueue)) == S_OK)
        {
            LOG_DEBUG("infoQueue accuired");

            infoQueue->ClearRetrievalFilter();
            infoQueue->SetMuteDebugOutput(false);

            HRESULT res;
            res = infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, TRUE);
            // res = infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, TRUE);
            // res = infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_WARNING, TRUE);

            if (infoQueue->QueryInterface(IID_PPV_ARGS(&infoQueue1)) == S_OK && infoQueue1 != nullptr)
            {
                LOG_DEBUG("infoQueue1 accuired, registering MessageCallback");
                res = infoQueue1->RegisterMessageCallback(D3D12DebugCallback, D3D12_MESSAGE_CALLBACK_FLAG_NONE, NULL,
                                                          NULL);
            }
        }
#endif
    }

    LOG_DEBUG("final result: {:X}", (UINT) result);
    return result;
}

VALIDATE_HOOK(hkCreateDevice, PFN_CreateDevice)
static HRESULT hkCreateDevice(ID3D12DeviceFactory* pFactory, IUnknown* pAdapter, D3D_FEATURE_LEVEL MinimumFeatureLevel,
                              REFIID riid, void** ppDevice)
{
    LOG_DEBUG("Adapter: {:X}, Level: {:X}, Caller: {}", (size_t) pAdapter, (UINT) MinimumFeatureLevel,
              Util::WhoIsTheCaller(_ReturnAddress()));

    if (_creatingD3D12Device)
    {
        LOG_DEBUG("Calling from hkD3D12CreateDevice, calling original CreateDevice");
        return o_CreateDevice(pFactory, pAdapter, MinimumFeatureLevel, riid, ppDevice);
    }

#ifdef ENABLE_DEBUG_LAYER_DX12
    LOG_WARN("Debug layers active!");
    if (debugController == nullptr && D3D12GetDebugInterface(IID_PPV_ARGS(&debugController)) == S_OK)
    {
        debugController->EnableDebugLayer();

#ifdef ENABLE_GPU_VALIDATION
        LOG_WARN("GPU Based Validation active!");
        debugController->SetEnableGPUBasedValidation(TRUE);
#endif

        debugController->Release();
    }
#endif

    DXGI_ADAPTER_DESC desc {};
    std::wstring szName;
    if (pAdapter != nullptr && MinimumFeatureLevel != D3D_FEATURE_LEVEL_1_0_CORE)
    {
        ScopedSkipSpoofingThread skipSpoofingThread {};

        if (((IDXGIAdapter*) pAdapter)->GetDesc(&desc) == S_OK)
        {
            szName = desc.Description;
            LOG_INFO("Adapter Desc: {}", wstring_to_string(szName));

            auto primaryGpu = IdentifyGpu::getPrimaryGpu();
            if (primaryGpu.vendorId != VendorId::Invalid && !IsEqualLUID(desc.AdapterLuid, primaryGpu.luid))
                LOG_WARN("D3D12Device created with non-primary GPU");
        }
    }

    auto minLevel = MinimumFeatureLevel;
    if (Config::Instance()->SpoofFeatureLevel.value_or_default() && MinimumFeatureLevel != D3D_FEATURE_LEVEL_1_0_CORE)
    {
        LOG_INFO("Forcing feature level 0xb000 for new device");
        minLevel = D3D_FEATURE_LEVEL_11_0;
    }

    if (ppDevice == nullptr)
    {
        LOG_ERROR("ppDevice is nullptr");
        ScopedCreatingD3DDevice skipCreatingD3DDevice {};
        return o_CreateDevice(pFactory, pAdapter, minLevel, riid, ppDevice);
    }

    HRESULT result;
    {
        std::scoped_lock probeLock(IdentifyGpu::probeDeviceMutex);

        if (desc.VendorId == VendorId::Intel)
        {
            ScopedSkipSpoofingThread skipSpoofingThread {};
            ScopedCreatingD3DDevice skipCreatingD3DDevice {};
            result = o_CreateDevice(pFactory, pAdapter, minLevel, riid, ppDevice);
        }
        else
        {
            ScopedCreatingD3DDevice skipCreatingD3DDevice {};
            result = o_CreateDevice(pFactory, pAdapter, minLevel, riid, ppDevice);
        }
    }

    LOG_DEBUG("o_D3D12CreateDevice result: {:X}", (UINT) result);

    if (result == S_OK && ppDevice != nullptr && MinimumFeatureLevel != D3D_FEATURE_LEVEL_1_0_CORE)
    {
        // Becomes current with the game's swapchain (D3D12Hooks::CaptureDevice), devices of mods are only hooked
        LOG_DEBUG("Device created: {0:X}", (size_t) *ppDevice);
        auto* const createdDevice = (ID3D12Device*) *ppDevice;

        if (desc.VendorId == VendorId::Intel && Config::Instance()->UESpoofIntelAtomics64.value_or_default())
        {
            IGDExtProxy::EnableAtomicSupport(createdDevice);
            _intelD3D12Device = createdDevice;
            _intelD3D12DeviceRefTarget = _intelD3D12Device->AddRef();

            if (auto original = OriginalD3D12DeviceRelease(_intelD3D12Device))
                original(_intelD3D12Device);
            else
                _intelD3D12Device->Release();
        }

        HookToDevice(createdDevice);
        _d3d12Captured = true;

        State::Instance().AddD3D12Device((ID3D12Device*) *ppDevice);
        HookD3D12DeviceRelease((ID3D12Device*) *ppDevice);

#ifdef ENABLE_DEBUG_LAYER_DX12
        if (infoQueue != nullptr)
            infoQueue->Release();

        if (infoQueue1 != nullptr)
            infoQueue1->Release();

        if (createdDevice->QueryInterface(IID_PPV_ARGS(&infoQueue)) == S_OK)
        {
            LOG_DEBUG("infoQueue accuired");

            infoQueue->ClearRetrievalFilter();
            infoQueue->SetMuteDebugOutput(false);

            HRESULT res;
            res = infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, TRUE);
            // res = infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, TRUE);
            // res = infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_WARNING, TRUE);

            if (infoQueue->QueryInterface(IID_PPV_ARGS(&infoQueue1)) == S_OK && infoQueue1 != nullptr)
            {
                LOG_DEBUG("infoQueue1 accuired, registering MessageCallback");
                res = infoQueue1->RegisterMessageCallback(D3D12DebugCallback, D3D12_MESSAGE_CALLBACK_IGNORE_FILTERS,
                                                          NULL, NULL);
            }
        }
#endif
    }

    LOG_DEBUG("final result: {:X}", (UINT) result);
    return result;
}

VALIDATE_HOOK(hkD3D12SerializeRootSignature, D3d12Proxy::PFN_D3D12SerializeRootSignature)
static HRESULT hkD3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC* pRootSignature,
                                             D3D_ROOT_SIGNATURE_VERSION Version, ID3DBlob** ppBlob,
                                             ID3DBlob** ppErrorBlob)
{
    // Sampler overrides are applied when the root signature is created, applying them here too doubles the bias
    return o_D3D12SerializeRootSignature(pRootSignature, Version, ppBlob, ppErrorBlob);
}

VALIDATE_HOOK(hkD3D12SerializeVersionedRootSignature, D3d12Proxy::PFN_D3D12SerializeVersionedRootSignature)
static HRESULT hkD3D12SerializeVersionedRootSignature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* pRootSignature,
                                                      ID3DBlob** ppBlob, ID3DBlob** ppErrorBlob)
{
    // Sampler overrides are applied when the root signature is created, applying them here too doubles the bias
    return o_D3D12SerializeVersionedRootSignature(pRootSignature, ppBlob, ppErrorBlob);
}

static ULONG D3D12DeviceRelease(IUnknown* device, PFN_Release original)
{
    if (Config::Instance()->UESpoofIntelAtomics64.value_or_default() && device == _intelD3D12Device)
    {
        auto refCount = device->AddRef();

        if (refCount == _intelD3D12DeviceRefTarget)
        {
            LOG_INFO("Destroying IGDExt context!");
            _intelD3D12Device = nullptr;
            IGDExtProxy::DestroyContext();
        }

        original(device);
    }

    // Any device we track (not only the game's current one): a probe device made and dropped by a launcher must
    // leave the list, or the "no D3D12 device in the process" decisions stay false for the whole session
    const bool isCurrent = State::Instance().currentD3D12Device == device;

    if (isCurrent || State::Instance().ContainsD3D12Device(device))
    {
        device->AddRef();
        auto refCount = original(device);

        if (refCount == 1)
        {
            State::Instance().RemoveD3D12Device((ID3D12Device*) device);

            // The FSR2/FSR3 inputs forget a cached device that is going away
            FSR2Dx12DeviceDestroyed(device);
            FSR3Dx12DeviceDestroyed(device);
            NVNGXDx12DeviceDestroyed(device);
            FfxApiDx12DeviceDestroyed(device);
            FfxApiExeDx12DeviceDestroyed(device);
            XeSSDx12DeviceDestroyed(device);

            if (isCurrent)
            {
                LOG_DEBUG("Set State::Instance().currentD3D12Device = nullptr, was: {:X}", (size_t) device);
                State::Instance().currentD3D12Device = nullptr;
            }

            // Also for a tracked device that never became current: the kept Reflex/low latency devices must not
            // point at a destroyed device
            native::lowlatency::OnDeviceReleased(device);
        }
    }

    auto result = original(device);
    return result;
}

template <size_t I> static ULONG hkD3D12DeviceRelease(IUnknown* device)
{
    return D3D12DeviceRelease(device, o_D3D12DeviceRelease[I]);
}
VALIDATE_MEMBER_HOOK(hkD3D12DeviceRelease<0>, PFN_Release)

static constexpr PFN_Release hkD3D12DeviceReleases[] = { hkD3D12DeviceRelease<0>, hkD3D12DeviceRelease<1>,
                                                         hkD3D12DeviceRelease<2>, hkD3D12DeviceRelease<3> };

// Hooks the Release of the device's class once
static void HookD3D12DeviceRelease(ID3D12Device* device)
{
    auto target = (*(PVOID**) device)[2];

    std::scoped_lock lock(_d3d12DeviceReleaseMutex);

    for (size_t i = 0; i < std::size(_d3d12DeviceReleaseTargets); i++)
    {
        if (_d3d12DeviceReleaseTargets[i] == target)
            return;

        if (_d3d12DeviceReleaseTargets[i] != nullptr)
            continue;

        _d3d12DeviceReleaseTargets[i] = target;
        o_D3D12DeviceRelease[i] = (PFN_Release) target;

        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourAttach(&(PVOID&) o_D3D12DeviceRelease[i], (PVOID) hkD3D12DeviceReleases[i]);

        auto detourResult = DetourTransactionCommit();
        if (detourResult != NO_ERROR)
        {
            LOG_ERROR("Failed to detour ID3D12Device::Release, error: {:X}", detourResult);
            o_D3D12DeviceRelease[i] = nullptr;
            _d3d12DeviceReleaseTargets[i] = nullptr;
        }

        return;
    }

    LOG_WARN("No free slot to hook ID3D12Device::Release of {:X}", (size_t) device);
}

// nullptr when the Release of the device's class is not hooked
static PFN_Release OriginalD3D12DeviceRelease(IUnknown* device)
{
    auto target = (*(PVOID**) device)[2];

    std::scoped_lock lock(_d3d12DeviceReleaseMutex);

    for (size_t i = 0; i < std::size(_d3d12DeviceReleaseTargets); i++)
    {
        if (_d3d12DeviceReleaseTargets[i] == target)
            return o_D3D12DeviceRelease[i];
    }

    return nullptr;
}

static void UnhookD3D12DeviceRelease()
{
    std::scoped_lock lock(_d3d12DeviceReleaseMutex);

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    for (size_t i = 0; i < std::size(o_D3D12DeviceRelease); i++)
    {
        if (o_D3D12DeviceRelease[i] != nullptr)
            DetourDetach(&(PVOID&) o_D3D12DeviceRelease[i], (PVOID) hkD3D12DeviceReleases[i]);
    }

    auto detourResult = DetourTransactionCommit();
    if (detourResult != NO_ERROR)
    {
        LOG_ERROR("Failed to unhook ID3D12Device::Release, error: {:X}", detourResult);
        return;
    }

    for (size_t i = 0; i < std::size(o_D3D12DeviceRelease); i++)
    {
        o_D3D12DeviceRelease[i] = nullptr;
        _d3d12DeviceReleaseTargets[i] = nullptr;
    }
}

VALIDATE_HOOK(hkCheckFeatureSupport, PFN_CheckFeatureSupport)
static HRESULT hkCheckFeatureSupport(ID3D12Device* device, D3D12_FEATURE Feature, void* pFeatureSupportData,
                                     UINT FeatureSupportDataSize)
{
    auto result = o_CheckFeatureSupport(device, Feature, pFeatureSupportData, FeatureSupportDataSize);

    if (Config::Instance()->UESpoofIntelAtomics64.value_or_default() && Feature == D3D12_FEATURE_D3D12_OPTIONS9 &&
        device == _intelD3D12Device)
    {
        auto featureSupport = (D3D12_FEATURE_DATA_D3D12_OPTIONS9*) pFeatureSupportData;
        LOG_INFO("Spoofing AtomicInt64OnTypedResourceSupported {} -> 1",
                 featureSupport->AtomicInt64OnTypedResourceSupported);

        featureSupport->AtomicInt64OnTypedResourceSupported = 1;
    }

    return result;
}

// GPU memory by module (misc/GpuMemory.h). Placed resources are not counted, their heap is. A hooked entry point can be
// reached from another hooked one inside D3D12: only the outermost call counts, with the caller's return address.
static thread_local int t_gpuMemDepth = 0;
static std::atomic<HMODULE> wowBufferModule {};

struct GpuMemScope
{
    bool outer;
    GpuMemScope() : outer(t_gpuMemDepth++ == 0) {}
    ~GpuMemScope() { --t_gpuMemDepth; }
};

// What a committed resource costs. A buffer is its size rounded up to 64 KB, anything else asks the driver
// (the original GetResourceAllocationInfo, not our hook). D3D12_RESOURCE_DESC1 starts with a D3D12_RESOURCE_DESC.
static uint64_t GpuMemCommittedBytes(ID3D12Device* device, const D3D12_RESOURCE_DESC* desc)
{
    if (desc == nullptr)
        return 0;

    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        return gpumem::AlignUp(desc->Width, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);

    if (o_GetResourceAllocationInfo == nullptr)
        return 0;

    D3D12_RESOURCE_DESC local = *desc;
    D3D12_RESOURCE_ALLOCATION_INFO info {};
    o_GetResourceAllocationInfo(device, &info, 0, 1, &local);
    return info.SizeInBytes == UINT64_MAX ? 0 : info.SizeInBytes;
}

// [Memory] ProtectMemory: the original SetResidencyPriority (not our hook) with HIGH on a new heap or committed
// resource of one of our modules. Failure is tolerated and logged once (AMD 25.20 drivers answer E_INVALIDARG).
static bool GpuMemProtect(IUnknown* object)
{
    if (o_SetResidencyPriority == nullptr)
        return false;

    ID3D12Pageable* pageable = nullptr;
    if (FAILED(object->QueryInterface(IID_PPV_ARGS(&pageable))) || pageable == nullptr)
        return false;

    ID3D12Device1* device1 = nullptr;
    HRESULT hr = pageable->GetDevice(IID_PPV_ARGS(&device1));
    if (SUCCEEDED(hr) && device1 != nullptr)
    {
        const D3D12_RESIDENCY_PRIORITY priority = D3D12_RESIDENCY_PRIORITY_HIGH;
        hr = o_SetResidencyPriority(device1, 1, &pageable, &priority);
        device1->Release();
    }

    pageable->Release();

    static std::atomic<bool> warned { false };
    if (FAILED(hr) && !warned.exchange(true))
        LOG_WARN("ProtectMemory: SetResidencyPriority failed ({:X}), allocations stay at the normal priority",
                 (UINT) hr);

    return SUCCEEDED(hr);
}

static void GpuMemNoteCommitted(ID3D12Device* device, const D3D12_HEAP_PROPERTIES* heap,
                                const D3D12_RESOURCE_DESC* desc, HRESULT created, void** ppv, void* caller)
{
    if (FAILED(created) || ppv == nullptr || *ppv == nullptr || heap == nullptr)
        return;

    GpuMemory::NoteDevice(device);

    const uint64_t bytes = GpuMemory::Active() ? GpuMemCommittedBytes(device, desc) : 0;
    const bool protect = GpuMemory::ShouldProtect((int) heap->Type, (int) heap->MemoryPoolPreference, caller) &&
                         GpuMemProtect((IUnknown*) *ppv);
    GpuMemory::Note((IUnknown*) *ppv, bytes, (int) heap->Type, (int) heap->MemoryPoolPreference, caller,
                    protect ? bytes : 0);
}

static void GpuMemNoteHeap(const D3D12_HEAP_DESC* desc, HRESULT created, void** ppv, void* caller)
{
    if (FAILED(created) || ppv == nullptr || *ppv == nullptr || desc == nullptr)
        return;

    const bool protect =
        GpuMemory::ShouldProtect((int) desc->Properties.Type, (int) desc->Properties.MemoryPoolPreference, caller) &&
        GpuMemProtect((IUnknown*) *ppv);
    GpuMemory::Note((IUnknown*) *ppv, desc->SizeInBytes, (int) desc->Properties.Type,
                    (int) desc->Properties.MemoryPoolPreference, caller, protect ? desc->SizeInBytes : 0);
}

VALIDATE_HOOK(hkCreateHeap, PFN_CreateHeap)
static HRESULT hkCreateHeap(ID3D12Device* device, const D3D12_HEAP_DESC* pDesc, REFIID riid, void** ppvHeap)
{
    void* caller = _ReturnAddress();
    GpuMemScope scope;
    const HRESULT created = o_CreateHeap(device, pDesc, riid, ppvHeap);
    if (scope.outer)
        GpuMemNoteHeap(pDesc, created, ppvHeap, caller);
    else if (t_gpuMemDepth == 2 && GpuMemory::Active() && SUCCEEDED(created) && pDesc && ppvHeap && *ppvHeap)
    {
        // The ASI's own heap replaces committed calls. Count it without changing its residency priority.
        if (const auto asi = wowBufferModule.load(); asi && Util::GetCallerModule(caller) == asi)
            GpuMemory::Note(static_cast<IUnknown*>(*ppvHeap), pDesc->SizeInBytes, pDesc->Properties.Type,
                            pDesc->Properties.MemoryPoolPreference, caller, 0);
    }
    return created;
}

VALIDATE_HOOK(hkCreateHeap1, PFN_CreateHeap1)
static HRESULT hkCreateHeap1(ID3D12Device4* device, const D3D12_HEAP_DESC* pDesc,
                             ID3D12ProtectedResourceSession* pProtectedSession, REFIID riid, void** ppvHeap)
{
    void* caller = _ReturnAddress();
    GpuMemScope scope;
    const HRESULT created = o_CreateHeap1(device, pDesc, pProtectedSession, riid, ppvHeap);
    if (scope.outer)
        GpuMemNoteHeap(pDesc, created, ppvHeap, caller);
    return created;
}

VALIDATE_HOOK(hkCreateCommittedResource1, PFN_CreateCommittedResource1)
static HRESULT hkCreateCommittedResource1(ID3D12Device4* device, const D3D12_HEAP_PROPERTIES* pHeapProperties,
                                          D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC* pDesc,
                                          D3D12_RESOURCE_STATES InitialResourceState,
                                          const D3D12_CLEAR_VALUE* pOptimizedClearValue,
                                          ID3D12ProtectedResourceSession* pProtectedSession, REFIID riidResource,
                                          void** ppvResource)
{
    void* caller = _ReturnAddress();
    GpuMemScope scope;
    const HRESULT created =
        o_CreateCommittedResource1(device, pHeapProperties, HeapFlags, pDesc, InitialResourceState,
                                   pOptimizedClearValue, pProtectedSession, riidResource, ppvResource);
    if (scope.outer)
        GpuMemNoteCommitted(device, pHeapProperties, pDesc, created, ppvResource, caller);
    if (SUCCEEDED(created) && ppvResource != nullptr)
        DlssNr::ExposureScan::NoteResource(pDesc, (ID3D12Resource*) *ppvResource, caller);
    return created;
}

VALIDATE_HOOK(hkCreateCommittedResource2, PFN_CreateCommittedResource2)
static HRESULT hkCreateCommittedResource2(ID3D12Device8* device, const D3D12_HEAP_PROPERTIES* pHeapProperties,
                                          D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC1* pDesc,
                                          D3D12_RESOURCE_STATES InitialResourceState,
                                          const D3D12_CLEAR_VALUE* pOptimizedClearValue,
                                          ID3D12ProtectedResourceSession* pProtectedSession, REFIID riidResource,
                                          void** ppvResource)
{
    void* caller = _ReturnAddress();
    GpuMemScope scope;
    const HRESULT created =
        o_CreateCommittedResource2(device, pHeapProperties, HeapFlags, pDesc, InitialResourceState,
                                   pOptimizedClearValue, pProtectedSession, riidResource, ppvResource);
    if (scope.outer)
        GpuMemNoteCommitted(device, pHeapProperties, reinterpret_cast<const D3D12_RESOURCE_DESC*>(pDesc), created,
                            ppvResource, caller);
    // D3D12_RESOURCE_DESC1 begins with D3D12_RESOURCE_DESC's fields, as GpuMemNoteCommitted reads it
    if (SUCCEEDED(created) && ppvResource != nullptr)
        DlssNr::ExposureScan::NoteResource(reinterpret_cast<const D3D12_RESOURCE_DESC*>(pDesc),
                                           (ID3D12Resource*) *ppvResource, caller);
    return created;
}

VALIDATE_HOOK(hkCreateCommittedResource3, PFN_CreateCommittedResource3)
static HRESULT hkCreateCommittedResource3(ID3D12Device10* device, const D3D12_HEAP_PROPERTIES* pHeapProperties,
                                          D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC1* pDesc,
                                          D3D12_BARRIER_LAYOUT InitialLayout,
                                          const D3D12_CLEAR_VALUE* pOptimizedClearValue,
                                          ID3D12ProtectedResourceSession* pProtectedSession, UINT32 NumCastableFormats,
                                          const DXGI_FORMAT* pCastableFormats, REFIID riidResource, void** ppvResource)
{
    void* caller = _ReturnAddress();
    GpuMemScope scope;
    const HRESULT created =
        o_CreateCommittedResource3(device, pHeapProperties, HeapFlags, pDesc, InitialLayout, pOptimizedClearValue,
                                   pProtectedSession, NumCastableFormats, pCastableFormats, riidResource, ppvResource);
    if (scope.outer)
        GpuMemNoteCommitted(device, pHeapProperties, reinterpret_cast<const D3D12_RESOURCE_DESC*>(pDesc), created,
                            ppvResource, caller);
    if (SUCCEEDED(created) && ppvResource != nullptr)
        DlssNr::ExposureScan::NoteResource(reinterpret_cast<const D3D12_RESOURCE_DESC*>(pDesc),
                                           (ID3D12Resource*) *ppvResource, caller);
    return created;
}

namespace
{
std::atomic<const wowbuf::Api*> observer {};
std::atomic<void*> bufferProperties {};
std::atomic<IDXGISwapChain*> wowBufferChain {};
wowbuf::Coverage coverage;

struct WatchWoWBuffers
{
    const wowbuf::Api* api = observer.load();
    UINT token;
    WatchWoWBuffers(wowbuf::Method method, UINT n, ID3D12Pageable* const* list, ID3D12DeviceChild* one = nullptr)
        : token(api ? api->observe(method, n, list, one) : 0)
    {
    }
    HRESULT End(HRESULT hr) const
    {
        if (token == 1)
            api->finish(hr);
        return hr;
    }
};

rewrite_signature<decltype(&ID3D12Device::MakeResident)>::type makeResident;
rewrite_signature<decltype(&ID3D12Device::Evict)>::type evict;
rewrite_signature<decltype(&ID3D12Device3::EnqueueMakeResident)>::type enqueue;
rewrite_signature<decltype(&ID3D12Device::CreateSharedHandle)>::type share;
rewrite_signature<decltype(&ID3D12Resource::GetHeapProperties)>::type properties;

HRESULT WINAPI ObserveResident(ID3D12Device* d, UINT n, ID3D12Pageable* const* objects)
{
    WatchWoWBuffers w(wowbuf::Resident, n, objects);
    return w.End(makeResident(d, n, objects));
}
HRESULT WINAPI ObserveEvict(ID3D12Device* d, UINT n, ID3D12Pageable* const* objects)
{
    WatchWoWBuffers w(wowbuf::Evict, n, objects);
    return w.End(evict(d, n, objects));
}
HRESULT WINAPI ObserveEnqueue(ID3D12Device3* d, D3D12_RESIDENCY_FLAGS flags, UINT n, ID3D12Pageable* const* objects,
                              ID3D12Fence* fence, UINT64 value)
{
    WatchWoWBuffers w(wowbuf::Enqueue, n, objects);
    return w.End(enqueue(d, flags, n, objects, fence, value));
}
HRESULT WINAPI ObserveShare(ID3D12Device* d, ID3D12DeviceChild* object, const SECURITY_ATTRIBUTES* attributes,
                            DWORD access, LPCWSTR name, HANDLE* handle)
{
    WatchWoWBuffers w(wowbuf::Share, 1, nullptr, object);
    return w.End(share(d, object, attributes, access, name, handle));
}
HRESULT WINAPI ObserveProperties(ID3D12Resource* resource, D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS* flags)
{
    WatchWoWBuffers w(wowbuf::Properties, 1, nullptr, resource);
    return w.End(properties(resource, heap, flags));
}

// At startup take the resource method from a real default buffer without allocating one or keeping it alive.
void InstallWoWBufferHooks(ID3D12Device* d, void* getter)
{
    using namespace wowbuf;
    ID3D12Device3* d3 = nullptr;
    if (FAILED(d->QueryInterface(IID_PPV_ARGS(&d3))))
        return;
    auto** table = *reinterpret_cast<void***>(d);
    coverage.target[Resident] = UINT_PTR(table[slot[Resident]]);
    coverage.target[Evict] = UINT_PTR(table[slot[Evict]]);
    coverage.target[Share] = UINT_PTR(table[slot[Share]]);
    coverage.target[Enqueue] = UINT_PTR((*reinterpret_cast<void***>(d3))[slot[Enqueue]]);
    coverage.target[Properties] = UINT_PTR(getter);
    d3->Release();
    for (UINT i = 0; i < Count; ++i)
        for (UINT j = 0; j < i; ++j)
            if (!coverage.target[i] || coverage.target[i] == coverage.target[j])
                return;
    auto& result = coverage.extra;
    result = DetourTransactionBegin();
    if (result != NO_ERROR)
        return;
    result = DetourUpdateThread(GetCurrentThread());
    UINT mask = 0;
    auto add = [&]<class F>(Method method, F& original, F hook)
    {
        if (result != NO_ERROR)
            return;
        original = reinterpret_cast<F>(coverage.target[method]);
        result = coverage.attach[method] = DetourAttach(&(PVOID&) original, hook);
        mask |= 1u << method;
    };
    add(Resident, makeResident, ObserveResident);
    add(Evict, evict, ObserveEvict);
    add(Enqueue, enqueue, ObserveEnqueue);
    add(Share, share, ObserveShare);
    add(Properties, properties, ObserveProperties);
    if (result != NO_ERROR)
        DetourTransactionAbort();
    else if ((result = DetourTransactionCommit()) == NO_ERROR)
        coverage.installed |= mask;
    LOG_INFO("WoWDx12Buffers: extra hooks result={}, mask={:X}", result, coverage.installed);
}

void RemoveWoWBufferHooks()
{
    if (const auto* api = observer.load())
    {
        api->stop("hooks-removed");
        return; // The pinned use hooks still protect objects already handed to the game.
    }
    if (coverage.extra == NO_ERROR)
    {
        DetourDetach(&(PVOID&) makeResident, ObserveResident);
        DetourDetach(&(PVOID&) evict, ObserveEvict);
        DetourDetach(&(PVOID&) enqueue, ObserveEnqueue);
        DetourDetach(&(PVOID&) share, ObserveShare);
        DetourDetach(&(PVOID&) properties, ObserveProperties);
    }
}
} // namespace

void D3D12Hooks::StopWoWBuffers(IDXGISwapChain* chain, const char* reason)
{
    if (!chain || chain == wowBufferChain.load())
        if (const auto* api = observer.load())
            api->stop(reason);
}

void D3D12Hooks::SetWoWBufferModule(HMODULE module) { wowBufferModule.store(module); }

void D3D12Hooks::PresentWoWBuffers(IDXGISwapChain* chain, ID3D12Device* device, ID3D12CommandQueue* fgGameQueue)
{
    // A module loaded by another ASI loader does not override OptiScaler's startup choice.
    const auto module = wowBufferModule.load();
    if (!module)
        return;
    static std::atomic_bool tried { false };
    static IUnknown* selectedDevice = nullptr; // Identity only; the presenter owns the device.
    const auto& state = State::Instance();
    // The FSR proxy presents the game's frames even with generation paused. Its inner DXGI chain never owns the
    // allocator.
    const bool fg = fgGameQueue != nullptr;
    const auto* proxy = state.currentFGSwapchain;
    if (!chain || (fg ? chain != proxy : proxy || chain != state.currentRealSwapchain))
        return;
    const auto* api = observer.load();
    if (api && wowBufferChain.load() != chain)
        return api->stop("chain-changed");
    const bool builtInFsrFg = state.activeFgOutput == FGOutput::FSRFG && state.activeFsrFgProvider.empty();
    const bool supported =
        fg ? state.activeFgInput == FGInput::Upscaler && builtInFsrFg
           : state.activeFgInput == FGInput::NoFG && (state.activeFgOutput == FGOutput::NoFG || builtInFsrFg);
    if (!api && (!supported || tried.load() || !device || !bufferProperties.load()))
        return;
    const auto* cfg = Config::Instance();
    const char* reason = nullptr;
    if (!supported)
        reason = "unsupported-fg-route";
    else if (state.swapchainInteropApi != SwapchainInteropApi::None)
        reason = "unsupported-interop";
    else if (VkPresentBridge::OutputActive())
        reason = "vulkan-output";
    else if (cfg->DlssNrEnabled.value_or_default())
        reason = "neural-rendering-enabled";
    else if (!o_CreateCommittedResource)
        reason = "resource-hook-unavailable";
    else if (cfg->UESpoofIntelAtomics64.value_or_default())
        reason = "intel-atomics-spoof";
    if (api && reason)
        return api->stop(reason);

    Microsoft::WRL::ComPtr<ID3D12Device> gameDevice;
    if (fg)
    {
        // FGPresent can fall back to the library queue while the game's queue is unavailable.
        const auto* output = dynamic_cast<IFGFeature_Dx12*>(state.currentFG);
        if (!output || output->GameCommandQueue() != fgGameQueue)
            return;
        if (FAILED(fgGameQueue->GetDevice(IID_PPV_ARGS(&gameDevice))))
            return StopWoWBuffers(chain, "device-unavailable");
        device = gameDevice.Get();
    }
    Microsoft::WRL::ComPtr<IUnknown> identity;
    if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&identity))) || !identity)
        return StopWoWBuffers(chain, "device-identity");
    if (api)
    {
        if (identity.Get() != selectedDevice)
            api->stop("device-changed");
        return;
    }
    if (tried.exchange(true))
        return;
    const auto get = reinterpret_cast<wowbuf::GetApi>(GetProcAddress(module, "WoWDx12BuffersApi"));
    if (reason || !get || !(api = get()))
    {
        LOG_ERROR("WoWDx12Buffers: not started (reason={})", reason ? reason : "asi-incompatible");
        return;
    }
    InstallWoWBufferHooks(device, bufferProperties.load());
    if (!api->start(device, chain, &coverage, &observer))
    {
        LOG_ERROR("WoWDx12Buffers: worker startup failed");
        return;
    }
    wowBufferChain.store(chain);
    selectedDevice = identity.Get();
    observer.store(api);
    LOG_INFO("WoWDx12Buffers: verifying hooks={:X}, presenter={}, TEMP/WoWDx12Buffers-{}.log", coverage.installed,
             fg ? "FSRFG" : "DXGI", GetCurrentProcessId());
}

VALIDATE_HOOK(hkCreateCommittedResource, PFN_CreateCommittedResource)
static HRESULT hkCreateCommittedResource(ID3D12Device* device, const D3D12_HEAP_PROPERTIES* pHeapProperties,
                                         D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC* pDesc,
                                         D3D12_RESOURCE_STATES InitialResourceState,
                                         const D3D12_CLEAR_VALUE* pOptimizedClearValue, REFIID riidResource,
                                         void** ppvResource)
{
    if (!_skipCommitedResource)
    {
        D3D12_RESOURCE_DESC localDesc = {};
        memcpy(&localDesc, pDesc, sizeof(D3D12_RESOURCE_DESC));
        auto ueDesc = reinterpret_cast<UE_D3D12_RESOURCE_DESC*>(&pDesc);

        if (Config::Instance()->UESpoofIntelAtomics64.value_or_default() && ueDesc != nullptr &&
            ueDesc->bRequires64BitAtomicSupport)
        {
            _skipCommitedResource = true;
            auto result =
                IGDExtProxy::CreateCommitedResource(pHeapProperties, HeapFlags, &localDesc, InitialResourceState,
                                                    pOptimizedClearValue, riidResource, ppvResource);

            LOG_DEBUG("IGDExtProxy::hkCreateCommittedResource result: {:X}", (UINT) result);
            _skipCommitedResource = false;

            return result;
        }
    }

    void* caller = _ReturnAddress();
    GpuMemScope gpuMemScope;
    const auto* api = gpuMemScope.outer ? observer.load() : nullptr;
    HRESULT result = E_FAIL;
    const auto ticket =
        api ? api->beginCreate(UINT_PTR(caller), device, pHeapProperties, HeapFlags, pDesc, InitialResourceState,
                               pOptimizedClearValue, riidResource, ppvResource, &result)
            : wowbuf::Original;
    if (ticket == wowbuf::Delivered)
        return result;
    const HRESULT created = o_CreateCommittedResource(device, pHeapProperties, HeapFlags, pDesc,
                                                      InitialResourceState, pOptimizedClearValue,
                                                      riidResource, ppvResource);
    if (ticket)
        api->created(ticket, device, created,
                     SUCCEEDED(created) ? static_cast<ID3D12Resource*>(*ppvResource) : nullptr);
    if (!bufferProperties.load() && created == S_OK && ppvResource && *ppvResource && pDesc &&
        pDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && pHeapProperties &&
        pHeapProperties->Type == D3D12_HEAP_TYPE_DEFAULT && riidResource == __uuidof(ID3D12Resource))
        bufferProperties.store((*reinterpret_cast<void***>(*ppvResource))[wowbuf::slot[wowbuf::Properties]]);

    if (gpuMemScope.outer)
        GpuMemNoteCommitted(device, pHeapProperties, pDesc, created, ppvResource, caller);

    // Where the exposure scan sees the game's (committed) resources. Silent and cheap for everything that does
    // not match, and it does nothing at all unless Neural Rendering is running.
    if (SUCCEEDED(created) && ppvResource != nullptr)
        DlssNr::ExposureScan::NoteResource(pDesc, (ID3D12Resource*) *ppvResource, _ReturnAddress());

    return created;
}

static bool skipPlacedResource = false;

VALIDATE_HOOK(hkCreatePlacedResource, PFN_CreatePlacedResource)
static HRESULT hkCreatePlacedResource(ID3D12Device* device, ID3D12Heap* pHeap, UINT64 HeapOffset,
                                      const D3D12_RESOURCE_DESC* pDesc, D3D12_RESOURCE_STATES InitialState,
                                      const D3D12_CLEAR_VALUE* pOptimizedClearValue, REFIID riid, void** ppvResource)
{
    if (!skipPlacedResource)
    {
        D3D12_RESOURCE_DESC localDesc = {};
        memcpy(&localDesc, pDesc, sizeof(D3D12_RESOURCE_DESC));
        auto ueDesc = reinterpret_cast<UE_D3D12_RESOURCE_DESC*>(&pDesc);

        if (Config::Instance()->UESpoofIntelAtomics64.value_or_default() && ueDesc != nullptr &&
            ueDesc->bRequires64BitAtomicSupport)
        {
            skipPlacedResource = true;
            auto result = IGDExtProxy::CreatePlacedResource(pHeap, HeapOffset, &localDesc, InitialState,
                                                            pOptimizedClearValue, riid, ppvResource);
            LOG_DEBUG("IGDExtProxy::hkCreatePlacedResource result: {:X}", (UINT) result);
            skipPlacedResource = false;

            return result;
        }
    }

    const HRESULT created = o_CreatePlacedResource(device, pHeap, HeapOffset, pDesc, InitialState,
                                                   pOptimizedClearValue, riid, ppvResource);

    // Never adopted by the exposure scan: a placed resource aliases heap memory other resources use, and the scan
    // adopts committed resources only (DlssNr_ExposureScanCommitted.h). Counted, so a game run says whether it
    // mattered.
    if (SUCCEEDED(created) && ppvResource != nullptr)
        DlssNr::ExposureScan::NotePlacedResource(pDesc, _ReturnAddress());

    return created;
}

VALIDATE_HOOK(hkSetResidencyPriority, PFN_SetResidencyPriority)
static HRESULT hkSetResidencyPriority(ID3D12Device1* This, UINT NumObjects, ID3D12Pageable* const* ppObjects,
                                      const D3D12_RESIDENCY_PRIORITY* pPriorities)
{
    WatchWoWBuffers w(wowbuf::Priority, NumObjects, ppObjects);
    auto result = o_SetResidencyPriority(This, NumObjects, ppObjects, pPriorities);
    w.End(result);

    // Who asks for which priority, for the GPU memory log (our own ProtectMemory calls go to the original, not here)
    if (GpuMemory::Active())
        GpuMemory::NoteResidency(NumObjects, reinterpret_cast<IUnknown* const*>(ppObjects), pPriorities,
                                 _ReturnAddress());

    // HACK: AMD Windows 25.20 drivers fail in xess/xefg with E_INVALIDARG
    // This hack allows them to work without the priority being actually set
    if (!w.token && FAILED(result))
    {
        auto callerModule = Util::GetCallerModule(_ReturnAddress());
        auto xefgModule = XeFGProxy::Module();
        auto xessModule = XeSSProxy::Module();

        if (callerModule == xefgModule || callerModule == xessModule)
        {
            LOG_WARN("SetResidencyPriority failed, faking success for xess/xefg");
            result = S_OK;
        }
    }

    return result;
}

/*
The Golden Rule of x64 Struct Returns
If a Windows x64 function returns a struct larger than 8 bytes (and isn't a vector intrinsic):

Input: The caller allocates stack memory and passes a pointer to it as a hidden argument.

Static Function: RCX = Hidden Ptr, RDX = Arg1

Member Function: RCX = this, RDX = Hidden Ptr, R8 = Arg1

Output: The function must return that same hidden pointer in RAX.

Why Agility SDK crashed but legacy didn't: The Agility SDK is compiled with newer MSVC optimizations that strictly
enforce the "Return in RAX" rule for chained calls. The legacy DLL likely had some wiggle room or didn't immediately
dereference RAX after the call.
*/
// Not using validation because of this hooks special case
static D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE
hkGetResourceAllocationInfo(ID3D12Device* device, D3D12_RESOURCE_ALLOCATION_INFO* pResult, UINT visibleMask,
                            UINT numResourceDescs, D3D12_RESOURCE_DESC* pResourceDescs)
{
    if (!_skipGetResourceAllocationInfo)
    {
        auto ueDesc = reinterpret_cast<UE_D3D12_RESOURCE_DESC*>(pResourceDescs);

        if (Config::Instance()->UESpoofIntelAtomics64.value_or_default() && ueDesc != nullptr &&
            ueDesc->bRequires64BitAtomicSupport)
        {
            _skipGetResourceAllocationInfo = true;
            auto result = IGDExtProxy::GetResourceAllocationInfo(visibleMask, numResourceDescs, pResourceDescs);
            LOG_DEBUG("IGDExtProxy::GetResourceAllocationInfo result: SizeInBytes={}", result.SizeInBytes);
            _skipGetResourceAllocationInfo = false;
            *pResult = result;
            return pResult;
        }
    }

    pResult->Alignment = 0;
    pResult->SizeInBytes = 0;
    o_GetResourceAllocationInfo(device, pResult, visibleMask, numResourceDescs, pResourceDescs);
    return pResult;
}

static thread_local bool inCreateSampler = false;

VALIDATE_HOOK(hkCreateSampler, PFN_CreateSampler)
static void hkCreateSampler(ID3D12Device* device, const D3D12_SAMPLER_DESC* pDesc,
                            D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    if (pDesc == nullptr || device == nullptr)
        return;

    D3D12_SAMPLER_DESC newDesc = *pDesc;
    SamplerOverrides::Apply(newDesc);

    inCreateSampler = true;
    o_CreateSampler(device, &newDesc, DestDescriptor);
    inCreateSampler = false;
}

VALIDATE_HOOK(hkCreateSampler2, PFN_CreateSampler2)
static void hkCreateSampler2(ID3D12Device11* device, const D3D12_SAMPLER_DESC2* pDesc,
                             D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    if (pDesc == nullptr || device == nullptr)
        return;

    // Called by the runtime's CreateSampler, overrides are already applied
    if (inCreateSampler)
        return o_CreateSampler2(device, pDesc, DestDescriptor);

    D3D12_SAMPLER_DESC2 newDesc = *pDesc;
    SamplerOverrides::Apply(newDesc);

    return o_CreateSampler2(device, &newDesc, DestDescriptor);
}

VALIDATE_HOOK(hkCreateRootSignature, PFN_CreateRootSignature)
static HRESULT hkCreateRootSignature(ID3D12Device* device, UINT nodeMask, const void* pBlobWithRootSignature,
                                     SIZE_T blobLengthInBytes, REFIID riid, void** ppvRootSignature)
{
    auto* config = Config::Instance();
    const bool extendedStateRestore = config->ExtendedStateRestore.value_or_default();
    bool samplerOverride = config->MipmapBiasOverride.has_value() || config->AnisotropyOverride.has_value();
    const bool trackRootParameterCount = extendedStateRestore || samplerOverride;
    const bool trackHudfixRootSignature = config->FGHudfixPersistentBindings.value_or_default() &&
                                          State::Instance().activeFgInput == FGInput::Upscaler &&
                                          !config->FGDisableHUDFix.value_or_default();

    if (!samplerOverride && !extendedStateRestore && !trackHudfixRootSignature)
    {
        return o_CreateRootSignature(device, nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid,
                                     ppvRootSignature);
    }

    // The device hooks can be installed without D3D12Hooks::Hook() having run (seen in World of Warcraft), which leaves
    // the export trampolines null. Use the export itself then: it is not detoured in that case, so the overrides are
    // not applied twice.
    const auto createDeserializer = D3d12Proxy::D3D12CreateVersionedRootSignatureDeserializer_();
    const auto serializeVersioned = o_D3D12SerializeVersionedRootSignature != nullptr
                                        ? o_D3D12SerializeVersionedRootSignature
                                        : D3d12Proxy::D3D12SerializeVersionedRootSignature_();

    if (createDeserializer == nullptr)
    {
        static std::atomic<bool> warned { false };
        if (!warned.exchange(true))
            LOG_ERROR("D3D12 root signature deserializer unavailable, passing root signatures through unchanged: no "
                      "mipmap bias/anisotropy override, ExtendedStateRestore or persistent HUDFix bindings");

        return o_CreateRootSignature(device, nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid,
                                     ppvRootSignature);
    }

    // Without a serializer only the sampler override is lost; the tracking below still works
    if (samplerOverride && serializeVersioned == nullptr)
    {
        static std::atomic<bool> warned { false };
        if (!warned.exchange(true))
            LOG_ERROR("D3D12SerializeVersionedRootSignature unavailable: no mipmap bias/anisotropy override on root "
                      "signature static samplers");

        samplerOverride = false;

        if (!extendedStateRestore && !trackHudfixRootSignature)
            return o_CreateRootSignature(device, nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid,
                                         ppvRootSignature);
    }

    ID3D12VersionedRootSignatureDeserializer* deserializer = nullptr;
    auto result = createDeserializer(pBlobWithRootSignature, blobLengthInBytes, IID_PPV_ARGS(&deserializer));

    // Deserialize the blob
    if (FAILED(result))
    {
        LOG_ERROR("Failed to create deserializer, error: {:X}", (UINT) result);
        return o_CreateRootSignature(device, nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid,
                                     ppvRootSignature);
    }

    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = deserializer->GetUnconvertedRootSignatureDesc();

    // No sampler override is needed; create the original signature and only record requested metadata.
    if (!samplerOverride)
    {
        auto result =
            o_CreateRootSignature(device, nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid, ppvRootSignature);

        if (SUCCEEDED(result) && ppvRootSignature != nullptr && *ppvRootSignature != nullptr)
        {
            TrackCreatedRootSignature(static_cast<ID3D12RootSignature*>(*ppvRootSignature), desc,
                                      trackRootParameterCount, trackHudfixRootSignature);
        }

        deserializer->Release();
        return result;
    }

    // Create a modifiable copy
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC descCopy {};
    std::memcpy(&descCopy, desc, sizeof(D3D12_VERSIONED_ROOT_SIGNATURE_DESC));

    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
    std::vector<D3D12_STATIC_SAMPLER_DESC1> samplers1;

    // Modify Samplers based on Version
    if (descCopy.Version == D3D_ROOT_SIGNATURE_VERSION_1_0)
    {
        if (descCopy.Desc_1_0.NumStaticSamplers > 0)
        {
            samplers.assign(descCopy.Desc_1_0.pStaticSamplers,
                            descCopy.Desc_1_0.pStaticSamplers + descCopy.Desc_1_0.NumStaticSamplers);

            for (auto& s : samplers)
                SamplerOverrides::Apply(s, true);

            descCopy.Desc_1_0.pStaticSamplers = samplers.data();
        }
    }
    else if (descCopy.Version == D3D_ROOT_SIGNATURE_VERSION_1_1)
    {
        if (descCopy.Desc_1_1.NumStaticSamplers > 0)
        {
            samplers.assign(descCopy.Desc_1_1.pStaticSamplers,
                            descCopy.Desc_1_1.pStaticSamplers + descCopy.Desc_1_1.NumStaticSamplers);

            for (auto& s : samplers)
                SamplerOverrides::Apply(s, true);

            descCopy.Desc_1_1.pStaticSamplers = samplers.data();
        }
    }
    else if (descCopy.Version == D3D_ROOT_SIGNATURE_VERSION_1_2)
    {
        if (descCopy.Desc_1_2.NumStaticSamplers > 0)
        {
            samplers1.assign(descCopy.Desc_1_2.pStaticSamplers,
                             descCopy.Desc_1_2.pStaticSamplers + descCopy.Desc_1_2.NumStaticSamplers);

            for (auto& s : samplers1)
                SamplerOverrides::Apply(s, true);

            descCopy.Desc_1_2.pStaticSamplers = samplers1.data();
        }
    }

    ID3DBlob* newBlob = nullptr;
    ID3DBlob* errorBlob = nullptr;
    result = S_OK;

    // Reserialize
    result = serializeVersioned(&descCopy, &newBlob, &errorBlob);

    if (SUCCEEDED(result))
    {
        result = o_CreateRootSignature(device, nodeMask, newBlob->GetBufferPointer(), newBlob->GetBufferSize(), riid,
                                       ppvRootSignature);
        newBlob->Release();

        if (errorBlob)
            errorBlob->Release();
    }
    else
    {
        LOG_ERROR("Failed to reserialize modified RootSig, error: {:X}", (UINT) result);

        if (errorBlob)
        {
            LOG_ERROR("RootSig Serialization Failed: {}", (char*) errorBlob->GetBufferPointer());
            errorBlob->Release();
        }

        // Fallback to original blob
        result =
            o_CreateRootSignature(device, nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid, ppvRootSignature);
    }

    if (SUCCEEDED(result) && ppvRootSignature != nullptr && *ppvRootSignature != nullptr)
    {
        TrackCreatedRootSignature(static_cast<ID3D12RootSignature*>(*ppvRootSignature), desc, trackRootParameterCount,
                                  trackHudfixRootSignature);
    }

    deserializer->Release();
    return result;
}

VALIDATE_HOOK(hkD3D12GetInterface, PFN_D3D12GetInterface)
static HRESULT hkD3D12GetInterface(REFCLSID rclsid, REFIID riid, void** ppvDebug)
{
    LOG_DEBUG("D3D12GetInterface called: {:X}, {:X}, Caller: {}", (size_t) &rclsid, (size_t) &riid,
              Util::WhoIsTheCaller(_ReturnAddress()));

    auto result = o_D3D12GetInterface(rclsid, riid, ppvDebug);

    if (SUCCEEDED(result) && ppvDebug != nullptr && *ppvDebug != nullptr && rclsid == CLSID_D3D12DeviceFactory &&
        o_CreateDevice == nullptr)
    {
        auto deviceFactory = (ID3D12DeviceFactory*) *ppvDebug;

        PVOID* pVTable = *(PVOID**) deviceFactory;

        o_CreateDevice = (PFN_CreateDevice) pVTable[9];

        if (o_CreateDevice != nullptr)
        {
            LOG_DEBUG("Detouring ID3D12DeviceFactory::CreateDevice");

            DetourTransactionBegin();
            DetourUpdateThread(GetCurrentThread());
            DetourAttach(&(PVOID&) o_CreateDevice, hkCreateDevice);
            auto detourResult = DetourTransactionCommit();
            if (detourResult != NO_ERROR)
            {
                LOG_ERROR("Failed to detour ID3D12DeviceFactory::CreateDevice, error: {:X}", detourResult);
                o_CreateDevice = nullptr;
            }
        }
    }

    return result;
}

static void HookToDevice(ID3D12Device* InDevice)
{
    if (InDevice == nullptr)
        return;

    // Later devices can have another Release, it tracks the current d3d12 device too
    static ID3D12Device* lastReleaseDevice = nullptr;
    if (InDevice != lastReleaseDevice)
    {
        lastReleaseDevice = InDevice;

        ID3D12Device* realDevice = nullptr;
        Util::CheckForRealObject(__FUNCTION__, InDevice, (IUnknown**) &realDevice);
        HookD3D12DeviceRelease(realDevice != nullptr ? realDevice : InDevice);
    }

    if (o_CreateSampler != nullptr)
        return;

    LOG_DEBUG("Dx12");

    // Get the vtable pointer
    PVOID* pVTable = *(PVOID**) InDevice;

    ID3D12Device* realDevice = nullptr;
    if (Util::CheckForRealObject(__FUNCTION__, InDevice, (IUnknown**) &realDevice))
        pVTable = *(PVOID**) realDevice;

    // hudless
    o_CreateSampler = (PFN_CreateSampler) pVTable[22];
    o_CheckFeatureSupport = (PFN_CheckFeatureSupport) pVTable[13];
    o_CreateRootSignature = (PFN_CreateRootSignature) pVTable[16];
    o_GetResourceAllocationInfo = (PFN_GetResourceAllocationInfo) pVTable[25];
    o_CreateCommittedResource = (PFN_CreateCommittedResource) pVTable[27];
    o_CreatePlacedResource = (PFN_CreatePlacedResource) pVTable[29];

    // GPU memory by module: every allocation path of the device, only when the log line is wanted
    if (GpuMemory::Init())
    {
        IUnknown* source = realDevice ? (IUnknown*) realDevice : (IUnknown*) InDevice;
        o_CreateHeap = (PFN_CreateHeap) pVTable[28];

        // Newer interfaces only when the device has them
        ID3D12Device4* device4 = nullptr;
        if (SUCCEEDED(source->QueryInterface(IID_PPV_ARGS(&device4))))
        {
            PVOID* vt = *(PVOID**) device4;
            o_CreateCommittedResource1 = (PFN_CreateCommittedResource1) vt[53];
            o_CreateHeap1 = (PFN_CreateHeap1) vt[54];
            device4->Release();
        }

        ID3D12Device8* device8 = nullptr;
        if (SUCCEEDED(source->QueryInterface(IID_PPV_ARGS(&device8))))
        {
            o_CreateCommittedResource2 = (PFN_CreateCommittedResource2) (*(PVOID**) device8)[69];
            device8->Release();
        }

        ID3D12Device10* device10 = nullptr;
        if (SUCCEEDED(source->QueryInterface(IID_PPV_ARGS(&device10))))
        {
            o_CreateCommittedResource3 = (PFN_CreateCommittedResource3) (*(PVOID**) device10)[76];
            device10->Release();
        }
    }

    ID3D12Device1* device12_1 = nullptr;
    if (realDevice)
        realDevice->QueryInterface(IID_PPV_ARGS(&device12_1));
    else
        InDevice->QueryInterface(IID_PPV_ARGS(&device12_1));

    if (device12_1 /*&& isAMD*/)
    {
        PVOID* pVTable = *(PVOID**) device12_1;
        o_SetResidencyPriority = (PFN_SetResidencyPriority) pVTable[46];
        device12_1->Release();
    }

    // Older runtimes don't have the slot
    ID3D12Device11* device11 = nullptr;
    if ((realDevice != nullptr ? realDevice : InDevice)->QueryInterface(IID_PPV_ARGS(&device11)) == S_OK)
    {
        o_CreateSampler2 = (PFN_CreateSampler2) (*(PVOID**) device11)[79];
        device11->Release();
    }

    // Apply the detour
    if (o_CreateSampler != nullptr)
    {
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());

        if (o_CreateSampler != nullptr)
            DetourAttach(&(PVOID&) o_CreateSampler, hkCreateSampler);

        if (o_CreateSampler2 != nullptr)
            DetourAttach(&(PVOID&) o_CreateSampler2, hkCreateSampler2);

        if (o_CreateRootSignature != nullptr)
            DetourAttach(&(PVOID&) o_CreateRootSignature, hkCreateRootSignature);

        // HACK: see reason in hkSetResidencyPriority
        if (o_SetResidencyPriority != nullptr)
        {
            coverage.target[wowbuf::Priority] = UINT_PTR(o_SetResidencyPriority);
            coverage.attach[wowbuf::Priority] = DetourAttach(&(PVOID&) o_SetResidencyPriority, hkSetResidencyPriority);
        }

        // The resource creation hooks were installed only for the Unreal atomics spoof, which meant
        // that in every other game they were absent -- and the exposure scan, which needs to see the
        // game's resources, silently saw nothing at all. Neural Rendering now asks for them too.
        //
        // This runs once, when the game's D3D12 device is hooked -- not on every frame -- so gating
        // it on whether Neural Rendering happened to be on at that moment used to mean a game that
        // launched with it off and turned it on later from the menu never got these hooks for the
        // rest of the session: the scan stayed blind no matter what the config said afterwards.
        // hkCreateCommittedResource/hkCreatePlacedResource already check DlssNrEnabled themselves
        // before doing anything (NoteResource's own first line), so attaching them unconditionally
        // costs nothing while the game plays with the setting still off.
        const bool wantSpoof = Config::Instance()->UESpoofIntelAtomics64.value_or_default();

        if (wantSpoof)
        {
            LOG_DEBUG("UE spoofing for Intel Atomics64 enabled, applying detours");

            // The spoof also needs CheckFeatureSupport and GetResourceAllocationInfo, which the scan
            // has no use for: attaching a detour nobody asked for is how a hook becomes a bug report
            // in a game nobody was thinking about.
            if (o_CheckFeatureSupport != nullptr)
                DetourAttach(&(PVOID&) o_CheckFeatureSupport, hkCheckFeatureSupport);

            if (o_GetResourceAllocationInfo != nullptr)
                DetourAttach(&(PVOID&) o_GetResourceAllocationInfo, hkGetResourceAllocationInfo);
        }

        if (o_CreateCommittedResource != nullptr)
        {
            coverage.target[wowbuf::Create] = UINT_PTR(o_CreateCommittedResource);
            coverage.attach[wowbuf::Create] =
                DetourAttach(&(PVOID&) o_CreateCommittedResource, hkCreateCommittedResource);
        }

        if (o_CreatePlacedResource != nullptr)
            DetourAttach(&(PVOID&) o_CreatePlacedResource, hkCreatePlacedResource);

        auto detourResult = DetourTransactionCommit();
        coverage.existing = detourResult;
        for (auto k : { wowbuf::Create, wowbuf::Priority })
            if (detourResult == NO_ERROR && coverage.target[k] && coverage.attach[k] == NO_ERROR)
                coverage.installed |= 1u << k;
        if (detourResult != NO_ERROR)
        {
            LOG_ERROR("Failed to detour ID3D12Device methods, error: {:X}", detourResult);
            o_CreateSampler = nullptr;
            o_CreateSampler2 = nullptr;
            o_CheckFeatureSupport = nullptr;
            o_CreateRootSignature = nullptr;
            o_CreateCommittedResource = nullptr;
            o_CreatePlacedResource = nullptr;
            o_GetResourceAllocationInfo = nullptr;
        }

        // GPU memory log / ProtectMemory: their own transaction, so a slot an overlay or anti-cheat already patched
        // only costs these five hooks, never the device hooks above (they run in every D3D12 game since auto = fg)
        if (o_CreateHeap != nullptr || o_CreateCommittedResource1 != nullptr || o_CreateHeap1 != nullptr ||
            o_CreateCommittedResource2 != nullptr || o_CreateCommittedResource3 != nullptr)
        {
            DetourTransactionBegin();
            DetourUpdateThread(GetCurrentThread());

            if (o_CreateHeap != nullptr)
                DetourAttach(&(PVOID&) o_CreateHeap, hkCreateHeap);

            if (o_CreateCommittedResource1 != nullptr)
                DetourAttach(&(PVOID&) o_CreateCommittedResource1, hkCreateCommittedResource1);

            if (o_CreateHeap1 != nullptr)
                DetourAttach(&(PVOID&) o_CreateHeap1, hkCreateHeap1);

            if (o_CreateCommittedResource2 != nullptr)
                DetourAttach(&(PVOID&) o_CreateCommittedResource2, hkCreateCommittedResource2);

            if (o_CreateCommittedResource3 != nullptr)
                DetourAttach(&(PVOID&) o_CreateCommittedResource3, hkCreateCommittedResource3);

            if (const auto gpuMemResult = DetourTransactionCommit(); gpuMemResult != NO_ERROR)
            {
                LOG_WARN("GPU memory hooks not installed (error {:X}): no GPU memory log, ProtectMemory off",
                         gpuMemResult);
                o_CreateHeap = nullptr;
                o_CreateCommittedResource1 = nullptr;
                o_CreateHeap1 = nullptr;
                o_CreateCommittedResource2 = nullptr;
                o_CreateCommittedResource3 = nullptr;
            }
        }
    }

    HookToCommandList(InDevice);

    // Observes the depth buffers for the native input producer; nothing is hooked unless [DlssNr] NativeDepthFinder is on.
    GenericDepthDx12::Install(InDevice);

    if (State::Instance().activeFgInput == FGInput::Upscaler &&
        !Config::Instance()->FGDisableHUDFix.value_or_default() &&
        State::Instance().swapchainInteropApi == SwapchainInteropApi::None)
    {
        ResTrack_Dx12::HookDevice(InDevice);
    }

    if (State::Instance().activeFgOutput == FGOutput::DLSSG && StreamlineProxy::LoadStreamline())
    {
        // RDR2 probes D3D12 before it starts its Vulkan renderer, and slInit picks one API for the whole process.
        // The real D3D12 swapchain path (DLSSG_Dx12) still calls InitWithD3D12; Vulkan picks its API at feature
        // creation.
        if (State::Instance().gameQuirks & GameQuirk::DeferStreamlineUntilRenderApi)
        {
            LOG_INFO("Deferring Streamline API selection for the D3D12 probe device");

            // The custom DLSSG dll used to load inside the early slInit; keep that load so its hooks see
            // vkCreateInstance too. A later Nvngx_Custom load of the same dll only adds a reference, and the plugin
            // init skips a module it has already seen.
            if (State::Instance().activeFgNvngx == FGNvngxReplacement::Custom)
            {
                // The provider may create D3D12 devices while it loads: the flag is set before the load so that
                // nested call does not load it again
                static std::atomic_bool preloadStarted { false };
                if (!preloadStarted.exchange(true))
                {
                    const auto& name = State::Instance().activeFgNvngxCustom;
                    LOG_INFO("Preloading custom DLSSG {} before the rendering API is known", name);

                    if (!CustomProviders::Load(name, CustomProviders::Kind::Dlssg))
                        LOG_ERROR("Custom DLSSG preload failed, check the provider path");
                }
            }
        }
        else
            StreamlineProxy::InitWithD3D12(InDevice);
    }
}

static void UnhookDevice()
{
    LOG_FUNC();

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    RemoveWoWBufferHooks();

    if (o_CreateSampler != nullptr)
        DetourDetach(&(PVOID&) o_CreateSampler, hkCreateSampler);

    if (o_CreateSampler2 != nullptr)
        DetourDetach(&(PVOID&) o_CreateSampler2, hkCreateSampler2);

    if (o_CreateRootSignature != nullptr)
        DetourDetach(&(PVOID&) o_CreateRootSignature, hkCreateRootSignature);

    if (o_CheckFeatureSupport != nullptr)
        DetourDetach(&(PVOID&) o_CheckFeatureSupport, hkCheckFeatureSupport);

    if (o_CreateCommittedResource != nullptr)
        DetourDetach(&(PVOID&) o_CreateCommittedResource, hkCreateCommittedResource);

    if (o_CreatePlacedResource != nullptr)
        DetourDetach(&(PVOID&) o_CreatePlacedResource, hkCreatePlacedResource);

    if (o_CreateHeap != nullptr)
        DetourDetach(&(PVOID&) o_CreateHeap, hkCreateHeap);

    if (o_CreateCommittedResource1 != nullptr)
        DetourDetach(&(PVOID&) o_CreateCommittedResource1, hkCreateCommittedResource1);

    if (o_CreateHeap1 != nullptr)
        DetourDetach(&(PVOID&) o_CreateHeap1, hkCreateHeap1);

    if (o_CreateCommittedResource2 != nullptr)
        DetourDetach(&(PVOID&) o_CreateCommittedResource2, hkCreateCommittedResource2);

    if (o_CreateCommittedResource3 != nullptr)
        DetourDetach(&(PVOID&) o_CreateCommittedResource3, hkCreateCommittedResource3);

    if (o_GetResourceAllocationInfo != nullptr)
        DetourDetach(&(PVOID&) o_GetResourceAllocationInfo, hkGetResourceAllocationInfo);

    auto detourResult = DetourTransactionCommit();
    if (detourResult != NO_ERROR)
    {
        LOG_ERROR("Failed to unhook ID3D12Device methods, error: {:X}", detourResult);
    }
    else
    {
        o_CreateSampler = nullptr;
        o_CreateSampler2 = nullptr;
        o_CheckFeatureSupport = nullptr;
        o_CreateCommittedResource = nullptr;
        o_CreatePlacedResource = nullptr;
        o_CreateHeap = nullptr;
        o_CreateCommittedResource1 = nullptr;
        o_CreateHeap1 = nullptr;
        o_CreateCommittedResource2 = nullptr;
        o_CreateCommittedResource3 = nullptr;
        o_GetResourceAllocationInfo = nullptr;
    }

    UnhookD3D12DeviceRelease();
    ResTrack_Dx12::ReleaseDeviceHooks();
}

bool D3D12Hooks::Hook()
{
    d3d12_binding::Claim claim;
    if (!claim || D3d12Proxy::Module() == nullptr)
        return false;
    if (o_D3D12CreateDevice == nullptr)
        D3d12Proxy::Hook_D3D12CreateDevice(hkD3D12CreateDevice, &o_D3D12CreateDevice);

    if (o_D3D12SerializeRootSignature == nullptr)
        D3d12Proxy::Hook_D3D12SerializeRootSignature(hkD3D12SerializeRootSignature, &o_D3D12SerializeRootSignature);

    if (o_D3D12SerializeVersionedRootSignature == nullptr)
        D3d12Proxy::Hook_D3D12SerializeVersionedRootSignature(hkD3D12SerializeVersionedRootSignature,
                                                              &o_D3D12SerializeVersionedRootSignature);
    return o_D3D12CreateDevice != nullptr &&
           (D3d12Proxy::D3D12SerializeRootSignature_() == nullptr || o_D3D12SerializeRootSignature != nullptr) &&
           (D3d12Proxy::D3D12SerializeVersionedRootSignature_() == nullptr ||
            o_D3D12SerializeVersionedRootSignature != nullptr);
}

void D3D12Hooks::HookAgility(HMODULE module)
{
    std::lock_guard<std::mutex> lock(agilityMutex);

    if (module == nullptr || o_D3D12GetInterface != nullptr)
        return;

    LOG_DEBUG("Hooking D3D12GetInterface from D3D12 Agility SDK");

    o_D3D12GetInterface = (PFN_D3D12GetInterface) KernelBaseProxy::GetProcAddress_()(module, "D3D12GetInterface");

    if (o_D3D12GetInterface != nullptr)
    {
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourAttach(&(PVOID&) o_D3D12GetInterface, hkD3D12GetInterface);
        auto detourResult = DetourTransactionCommit();
        if (detourResult != NO_ERROR)
        {
            LOG_ERROR("Failed to detour D3D12GetInterface, error: {:X}", detourResult);
            o_D3D12GetInterface = nullptr;
        }
    }
}

void D3D12Hooks::Unhook()
{
    if (o_D3D12CreateDevice == nullptr)
        return;

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    RemoveWoWBufferHooks();

    if (o_CreateSampler != nullptr)
        DetourDetach(&(PVOID&) o_CreateSampler, hkCreateSampler);

    if (o_CreateSampler2 != nullptr)
        DetourDetach(&(PVOID&) o_CreateSampler2, hkCreateSampler2);

    if (o_CheckFeatureSupport != nullptr)
        DetourDetach(&(PVOID&) o_CheckFeatureSupport, hkCheckFeatureSupport);

    if (o_CreateCommittedResource != nullptr)
        DetourDetach(&(PVOID&) o_CreateCommittedResource, hkCreateCommittedResource);

    if (o_CreatePlacedResource != nullptr)
        DetourDetach(&(PVOID&) o_CreatePlacedResource, hkCreatePlacedResource);

    if (o_CreateHeap != nullptr)
        DetourDetach(&(PVOID&) o_CreateHeap, hkCreateHeap);

    if (o_CreateCommittedResource1 != nullptr)
        DetourDetach(&(PVOID&) o_CreateCommittedResource1, hkCreateCommittedResource1);

    if (o_CreateHeap1 != nullptr)
        DetourDetach(&(PVOID&) o_CreateHeap1, hkCreateHeap1);

    if (o_CreateCommittedResource2 != nullptr)
        DetourDetach(&(PVOID&) o_CreateCommittedResource2, hkCreateCommittedResource2);

    if (o_CreateCommittedResource3 != nullptr)
        DetourDetach(&(PVOID&) o_CreateCommittedResource3, hkCreateCommittedResource3);

    if (o_GetResourceAllocationInfo != nullptr)
        DetourDetach(&(PVOID&) o_GetResourceAllocationInfo, hkGetResourceAllocationInfo);

    auto detourResult = DetourTransactionCommit();
    if (detourResult != NO_ERROR)
    {
        LOG_ERROR("Failed to unhook ID3D12Device methods, error: {:X}", detourResult);
    }
    else
    {
        o_CreateSampler = nullptr;
        o_CreateSampler2 = nullptr;
        o_CheckFeatureSupport = nullptr;
        o_CreateCommittedResource = nullptr;
        o_CreatePlacedResource = nullptr;
        o_CreateHeap = nullptr;
        o_CreateCommittedResource1 = nullptr;
        o_CreateHeap1 = nullptr;
        o_CreateCommittedResource2 = nullptr;
        o_CreateCommittedResource3 = nullptr;
        o_GetResourceAllocationInfo = nullptr;
    }

    UnhookD3D12DeviceRelease();
}

void D3D12Hooks::SetRootSignatureTracking(bool enable) { isUpscalerActive = !enable; }

bool D3D12Hooks::CanRestoreRootSignature(ID3D12GraphicsCommandList* cmdList)
{
    // Only a list with a root signature recorded is restorable: with heaps or a pipeline alone the upscaler would leave
    // the list without the game's root signature bound
    std::unique_lock<std::shared_mutex> lock(rootSignatureMutex);
    return signatures.contains(cmdList);
}

bool D3D12Hooks::RestoreDescriptorHeaps(ID3D12GraphicsCommandList* cmdList)
{
    std::unique_lock<std::shared_mutex> lock(descriptorHeapsMutex);
    if (descriptorHeaps.contains(cmdList))
    {
        auto& heaps = descriptorHeaps[cmdList];

        if (heaps.NumDescriptorHeaps > 0 && heaps.Heaps[0] != nullptr)
        {
            if (auto hook = s_SetDescriptorHeaps.GetHook())
            {
                hook(cmdList, heaps.NumDescriptorHeaps, heaps.Heaps);
            }
            else
            {
                LOG_ERROR("Couldn't restore DescriptorHeaps, no original SetDescriptorHeaps");
                return false;
            }
        }

        return true;
    }

    return false;
}

bool D3D12Hooks::RestorePipelineState(ID3D12GraphicsCommandList* cmdList)
{
    std::unique_lock<std::shared_mutex> lock(pipelineStatesMutex);
    if (pipelineStates.contains(cmdList))
    {
        auto& pipelineState = pipelineStates[cmdList];

        if (auto hook = s_SetPipelineState.GetHook())
        {
            hook(cmdList, pipelineState);
        }
        else
        {
            LOG_ERROR("Couldn't restore PipelineState, no original SetPipelineState");
            return false;
        }

        return true;
    }

    return false;
}

bool D3D12Hooks::RestoreComputeRootState(ID3D12GraphicsCommandList* cmdList)
{
    std::unique_lock<std::shared_mutex> lock(rootStatesMutex);
    if (rootStates.contains(cmdList))
    {
        auto& table = rootStates[cmdList];

        for (uint32_t i = 0; i < table.size(); i++)
        {
            if (table[i].type == RootEntryType::Table)
            {
                if (auto hook = s_SetComputeRootDescriptorTable.GetHook())
                    hook(cmdList, i, table[i].rootDescriptorTable);
                else
                    LOG_ERROR("Couldn't restore ComputeRootDescriptorTable, no original SetComputeRootDescriptorTable");
            }
            else if (table[i].type == RootEntryType::Constant)
            {
                if (auto hook = s_SetComputeRoot32BitConstant.GetHook())
                    hook(cmdList, i, table[i].Data[0], table[i].DestOffset);
                else
                    LOG_ERROR("Couldn't restore ComputeRoot32BitConstant, no original SetComputeRoot32BitConstant");
            }
            else if (table[i].type == RootEntryType::Constants)
            {
                if (auto hook = s_SetComputeRoot32BitConstants.GetHook())
                {
                    hook(cmdList, i, table[i].Num32BitValues, table[i].Data.data(), table[i].DestOffset);
                }
                else
                {
                    LOG_ERROR("Couldn't restore ComputeRoot32BitConstants, no original SetComputeRoot32BitConstants");
                }
            }
            else if (table[i].type == RootEntryType::CBV)
            {
                if (auto hook = s_SetComputeRootConstantBufferView.GetHook())
                    hook(cmdList, i, table[i].bufferLocation);
                else
                    LOG_ERROR("Couldn't restore ComputeRoot CBV, no original SetComputeRootConstantBufferView");
            }
            else if (table[i].type == RootEntryType::SRV)
            {
                if (auto hook = s_SetComputeRootShaderResourceView.GetHook())
                    hook(cmdList, i, table[i].bufferLocation);
                else
                    LOG_ERROR("Couldn't restore ComputeRoot SRV, no original SetComputeRootShaderResourceView");
            }
            else if (table[i].type == RootEntryType::UAV)
            {
                if (auto hook = s_SetComputeRootUnorderedAccessView.GetHook())
                    hook(cmdList, i, table[i].bufferLocation);
                else
                    LOG_ERROR("Couldn't restore ComputeRoot UAV, no original SetComputeRootUnorderedAccessView");
            }
            else if (table[i].type == RootEntryType::Invalid)
            {
                LOG_WARN("Can't restore index: {} for CmdList: {:X}", i, (UINT64) cmdList);
            }
        }

        return true;
    }

    return false;
}

bool D3D12Hooks::RestoreGraphicsRootState(ID3D12GraphicsCommandList* cmdList)
{
    std::unique_lock<std::shared_mutex> lock(rootStatesMutex);
    if (rootStates.contains(cmdList))
    {
        auto& table = rootStates[cmdList];

        for (uint32_t i = 0; i < table.size(); i++)
        {
            if (table[i].type == RootEntryType::Table)
            {
                if (auto hook = s_SetGraphicsRootDescriptorTable.GetHook())
                {
                    hook(cmdList, i, table[i].rootDescriptorTable);
                }
                else
                {
                    LOG_ERROR(
                        "Couldn't restore GraphicsRootDescriptorTable, no original SetGraphicsRootDescriptorTable");
                }
            }
            else if (table[i].type == RootEntryType::Constant)
            {
                if (auto hook = s_SetGraphicsRoot32BitConstant.GetHook())
                    hook(cmdList, i, table[i].Data[0], table[i].DestOffset);
                else
                    LOG_ERROR("Couldn't restore GraphicsRoot32BitConstant, no original SetGraphicsRoot32BitConstant");
            }
            else if (table[i].type == RootEntryType::Constants)
            {
                if (auto hook = s_SetGraphicsRoot32BitConstants.GetHook())
                    hook(cmdList, i, table[i].Num32BitValues, table[i].Data.data(), table[i].DestOffset);
                else
                    LOG_ERROR("Couldn't restore GraphicsRoot32BitConstants, no original SetGraphicsRoot32BitConstants");
            }
            else if (table[i].type == RootEntryType::CBV)
            {
                if (auto hook = s_SetGraphicsRootConstantBufferView.GetHook())
                    hook(cmdList, i, table[i].bufferLocation);
                else
                    LOG_ERROR("Couldn't restore GraphicsRoot CBV, no original SetGraphicsRootConstantBufferView");
            }
            else if (table[i].type == RootEntryType::SRV)
            {
                if (auto hook = s_SetGraphicsRootShaderResourceView.GetHook())
                    hook(cmdList, i, table[i].bufferLocation);
                else
                    LOG_ERROR("Couldn't restore GraphicsRoot SRV, no original SetGraphicsRootShaderResourceView");
            }
            else if (table[i].type == RootEntryType::UAV)
            {
                if (auto hook = s_SetGraphicsRootUnorderedAccessView.GetHook())
                    hook(cmdList, i, table[i].bufferLocation);
                else
                    LOG_ERROR("Couldn't restore GraphicsRoot UAV, no original SetGraphicsRootUnorderedAccessView");
            }
            else if (table[i].type == RootEntryType::Invalid)
            {
                LOG_WARN("Can't restore index: {} for CmdList: {:X}", i, (UINT64) cmdList);
            }
        }

        return true;
    }

    return false;
}

void D3D12Hooks::RestoreRoot(ID3D12GraphicsCommandList* cmdList)
{
    const bool restoreComputeSignature = Config::Instance()->RestoreComputeSignature.value_or_default();
    const bool restoreGraphicSignature = Config::Instance()->RestoreGraphicSignature.value_or_default();

    if (restoreComputeSignature || restoreGraphicSignature)
    {
        std::unique_lock<std::shared_mutex> lock(rootSignatureMutex);

        if (signatures.contains(cmdList))
        {
            auto& signature = signatures[cmdList];
            const bool extendedRestoreSignature = Config::Instance()->ExtendedStateRestore.value_or_default();

            if (extendedRestoreSignature)
            {
                if (RestoreDescriptorHeaps(cmdList))
                    LOG_TRACE("Restored DescriptorHeaps for CmdList: {:X}", (UINT64) cmdList);
                else
                    LOG_TRACE("Can't restore DescriptorHeaps for CmdList: {:X}", (UINT64) cmdList);
            }

            if (signature.type == SignatureEntryType::Compute)
            {
                LOG_TRACE("Restore ComputeRootSig: {:X}, for CmdList: {:X}", (UINT64) signature.ptr, (UINT64) cmdList);

                if (auto hook = s_SetComputeRootSignature.GetHook())
                    hook(cmdList, signature.ptr);
                else
                    LOG_ERROR("Couldn't restore Compute RootSignature, no original SetComputeRootSignature");
            }
            else if (signature.type == SignatureEntryType::Graphics)
            {
                LOG_TRACE("Restore GraphicsRootSig: {:X}, for CmdList: {:X}", (UINT64) signature.ptr, (UINT64) cmdList);

                if (auto hook = s_SetGraphicsRootSignature.GetHook())
                    hook(cmdList, signature.ptr);
                else
                    LOG_ERROR("Couldn't restore Graphics RootSignature, no original SetGraphicsRootSignature");
            }

            if (extendedRestoreSignature)
            {
                if (signature.type == SignatureEntryType::Compute)
                {
                    if (RestoreComputeRootState(cmdList))
                        LOG_TRACE("Restored ComputeRootState for CmdList: {:X}", (UINT64) cmdList);
                    else
                        LOG_WARN("Can't restore ComputeRootState for CmdList: {:X}", (UINT64) cmdList);
                }
                else if (signature.type == SignatureEntryType::Graphics)
                {
                    if (RestoreGraphicsRootState(cmdList))
                        LOG_TRACE("Restored GraphicsRootState for CmdList: {:X}", (UINT64) cmdList);
                    else
                        LOG_WARN("Can't restore GraphicsRootState for CmdList: {:X}", (UINT64) cmdList);
                }

                if (RestorePipelineState(cmdList))
                    LOG_TRACE("Restored PipelineState for CmdList: {:X}", (UINT64) cmdList);
                else
                    LOG_TRACE("Can't restore PipelineState for CmdList: {:X}", (UINT64) cmdList);
            }
        }
        else if (Config::Instance()->ExtendedStateRestore.value_or_default())
        {
            // Heaps and PSO are restored even when no root signature was set
            LOG_TRACE("No Root Signature recorded for CmdList: {:X}, restoring heaps and PSO only", (UINT64) cmdList);

            if (RestoreDescriptorHeaps(cmdList))
                LOG_TRACE("Restored DescriptorHeaps for CmdList: {:X}", (UINT64) cmdList);

            if (RestorePipelineState(cmdList))
                LOG_TRACE("Restored PipelineState for CmdList: {:X}", (UINT64) cmdList);
        }
        else
        {
            LOG_TRACE("Can't restore Root Signature for CmdList: {:X}", (UINT64) cmdList);
        }
    }
}

void D3D12Hooks::HookDevice(ID3D12Device* device) { HookToDevice(device); }

// The game's swapchain is made on this queue: its device is the current one
void D3D12Hooks::CaptureDevice(ID3D12CommandQueue* queue)
{
    ID3D12Device* device = nullptr;
    if (queue == nullptr || queue->GetDevice(IID_PPV_ARGS(&device)) != S_OK || device == nullptr)
        return;

    // The Vulkan bridge's D3D12 swapchain runs on its own device, which is what State holds while it is up
    if (State::Instance().currentD3D12Device != device && native::AdoptNewD3D12Device(VkPresentBridge::OutputActive()))
    {
        LOG_INFO("Captured D3D12 device from command queue: {:X}", (size_t) device);
        State::Instance().currentD3D12Device = device;
        HookToDevice(device);
    }

    device->Release();
}
