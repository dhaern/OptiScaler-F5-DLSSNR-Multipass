#pragma once

#include "SysUtils.h"

#include <d3d12.h>
#include <d3dx/d3dx12.h>
#include <shaders/Shader_Dx12Utils.h>
#include <shaders/Shader_Dx12.h>
#include <wrl/client.h>

#define FT_NUM_OF_HEAPS 3

class FT_Dx12 : public Shader_Dx12
{
  private:
    FrameDescriptorHeap _frameHeaps[FT_NUM_OF_HEAPS];

    ID3D12Resource* _buffer = nullptr;
    D3D12_RESOURCE_STATES _bufferState = D3D12_RESOURCE_STATE_COMMON;
    DXGI_FORMAT format;

    uint32_t bufferWidth = 0;
    uint32_t bufferHeight = 0;

    uint32_t InNumThreadsX = 16;
    uint32_t InNumThreadsY = 16;

    void Record(ID3D12GraphicsCommandList* list, ID3D12Resource* source, ID3D12Resource* target,
                FrameDescriptorHeap& heap);

  public:
    struct Recording
    {
        FrameDescriptorHeap heap;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    };
    void Record(ID3D12GraphicsCommandList* list, ID3D12Resource* source, ID3D12Resource* target, Recording& recording);
    bool CreateBufferResource(ID3D12Device* InDevice, ID3D12Resource* InSource, D3D12_RESOURCE_STATES InState);
    void SetBufferState(ID3D12GraphicsCommandList* InCommandList, D3D12_RESOURCE_STATES InState);
    bool Dispatch(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource, ID3D12Resource* OutResource);

    ID3D12Resource* Buffer() { return _buffer; }
    bool CanRender() const { return _init && _buffer != nullptr; }
    DXGI_FORMAT Format() const { return format; }

    FT_Dx12(std::string InName, ID3D12Device* InDevice, DXGI_FORMAT InFormat);

    bool IsFormatCompatible(DXGI_FORMAT InFormat);

    ~FT_Dx12();
};
