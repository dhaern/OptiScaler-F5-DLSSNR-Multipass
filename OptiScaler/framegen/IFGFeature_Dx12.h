#pragma once
#include "SysUtils.h"
#include "IFGFeature.h"

#include <upscalers/IFeature.h>

#include <shaders/resource_flip/RF_Dx12.h>
#include <shaders/hudless_compare/HC_Dx12.h>
#include <shaders/render_ui/RUI_Dx12.h>

#include <dxgi1_6.h>
#include <d3d12.h>
#include <wrl/client.h>

namespace native::fsr1
{
struct Work;
}

struct Dx12Resource
{
    FG_ResourceType type;
    ID3D12Resource* resource = nullptr;
    UINT top = 0;
    UINT left = 0;
    UINT64 width = 0;
    UINT height = 0;
    ID3D12GraphicsCommandList* cmdList = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    FG_ResourceValidity validity = FG_ResourceValidity::ValidNow;
    bool flip = false; // The game asks for a flipped hudless

    // TODO: make private?
    ID3D12Resource* copy = nullptr;
    int frameIndex = -1;
    bool waitingExecution = false;

    ID3D12Resource* GetResource() { return (copy == nullptr) ? resource : copy; }
};

struct LockedDx12Resource
{
    Dx12Resource* resource = nullptr;
    std::shared_lock<std::shared_mutex> lock;

    Dx12Resource* operator->() { return resource; }
    Dx12Resource& operator*() { return *resource; }

    explicit operator bool() const { return resource != nullptr; }
};

class IFGFeature_Dx12 : public virtual IFGFeature
{
  private:
    ID3D12GraphicsCommandList* _copyCommandList[BUFFER_COUNT] {};
    ID3D12CommandAllocator* _copyCommandAllocator[BUFFER_COUNT] {};

    bool InitCopyCmdList();
    void DestroyCopyCmdList();
    bool WaitForUIAllocator(UINT index);
    bool SubmitUICommandList(UINT index);

  public:
    // The queue the game created the swapchain with, which frame generation takes the frame on. Not necessarily
    // State::currentCommandQueue: that follows every swapchain created, including the one frame generation makes.
    ID3D12CommandQueue* GameCommandQueue() const { return _gameCommandQueue; }

  protected:
    ID3D12Device* _device = nullptr;
    IDXGISwapChain* _swapChain = nullptr;
    ID3D12CommandQueue* _gameCommandQueue = nullptr;

    HWND _hwnd = NULL;

    UINT64 _fgFramePresentId = 0;
    UINT64 _lastFGFramePresentId = 0;

    ID3D12GraphicsCommandList* _scCommandList[BUFFER_COUNT] {};
    ID3D12CommandAllocator* _scCommandAllocator[BUFFER_COUNT] {};
    bool _scCommandListResetted[BUFFER_COUNT] { false, false, false, false };
    UINT64 _scAllocatorFenceValues[BUFFER_COUNT] {};

    // Signaled after our submits on the game queue, an allocator waits for its last submit before reset
    ID3D12Fence* _scFence = nullptr;
    HANDLE _scFenceEvent = nullptr;
    UINT64 _scFenceValue = 0;
    std::mutex _scFenceMutex; // FG dispatch and present signal it from different threads

    ID3D12GraphicsCommandList* _uiCommandList[BUFFER_COUNT] {};
    native::fsr1::Work* _uiHudless[BUFFER_COUNT] {};
    ID3D12CommandAllocator* _uiCommandAllocator[BUFFER_COUNT] {};
    bool _uiCommandListResetted[BUFFER_COUNT] { false, false, false, false };
    UINT64 _uiAllocatorFenceValues[BUFFER_COUNT] {};
    UINT64 _uiFenceValue = 0;
    ID3D12Fence* _uiFence = nullptr;
    HANDLE _uiFenceEvent = nullptr;

    std::unordered_map<FG_ResourceType, Dx12Resource> _frameResources[BUFFER_COUNT] {};
    std::unordered_map<FG_ResourceType, ID3D12Resource*> _resourceCopy[BUFFER_COUNT] {};
    std::shared_mutex _resourceMutex[BUFFER_COUNT];
    std::shared_ptr<void> _inputOwner[BUFFER_COUNT];

    std::unique_ptr<RF_Dx12> _mvFlip;
    std::unique_ptr<RF_Dx12> _depthFlip;
    std::unique_ptr<RF_Dx12> _hudlessFlip;
    std::unique_ptr<HC_Dx12> _hudlessCompare;
    std::unique_ptr<RUI_Dx12> _renderUI;

    bool CreateBufferResource(ID3D12Device* InDevice, ID3D12Resource* InSource, D3D12_RESOURCE_STATES InState,
                              ID3D12Resource** OutResource, bool UAV = false, bool depth = false,
                              DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN);
    bool CreateBufferResourceWithSize(ID3D12Device* device, ID3D12Resource* source, D3D12_RESOURCE_STATES state,
                                      ID3D12Resource** target, UINT width, UINT height, bool UAV, bool depth);
    void ResourceBarrier(ID3D12GraphicsCommandList* InCommandList, ID3D12Resource* InResource,
                         D3D12_RESOURCE_STATES InBeforeState, D3D12_RESOURCE_STATES InAfterState);
    bool CopyResource(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* source, ID3D12Resource** target,
                      D3D12_RESOURCE_STATES sourceState);

    void NewFrame() override final;
    bool WillFlip(const Dx12Resource* resource) const;
    void FlipResource(Dx12Resource* resource, int fIndex);

    // Frees per frame copies and helper buffers, they get recreated on demand
    virtual void ReleaseResourceCopies();

  protected:
    virtual void ReleaseObjects() = 0;
    void ReleaseFences();
    bool WaitForFenceValue(ID3D12Fence* fence, HANDLE event, UINT64 value);
    UINT64 SignalSCFence();
    bool CloseAndExecuteUICommandList(UINT index);
    void SubmitSCCommandList(UINT index);
    virtual void CreateObjects(ID3D12Device* InDevice) = 0;

  public:
    virtual void* FrameGenerationContext() = 0;
    virtual void* SwapchainContext() = 0;
    virtual HWND Hwnd() = 0;

    virtual bool CreateSwapchain(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, DXGI_SWAP_CHAIN_DESC* desc,
                                 IDXGISwapChain** swapChain, bool readyToRelease) = 0;
    virtual bool CreateSwapchain1(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, HWND hwnd,
                                  DXGI_SWAP_CHAIN_DESC1* desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                  IDXGISwapChain1** swapChain, bool readyToRelease) = 0;

    virtual void CreateContext(ID3D12Device* device, FG_Constants& fgConstants) = 0;
    virtual void EvaluateState(ID3D12Device* device, FG_Constants& fgConstants) = 0;
    // No new evaluate follows a lost scene or a disabled replacement. Drop its slot owners as well as pausing FG.
    void EndSpatialInput(ID3D12Device* device, bool enabled)
    {
        if (!enabled)
            return EvaluateState(device, _constants);
        OwnedLockGuard lock(Mutex, 555);
        Disable();
        if (!IsActive())
            ReleaseResourceCopies();
    }

    virtual bool SetResource(Dx12Resource* inputResource) = 0;
    void PinInput(const std::shared_ptr<void>& owner)
    {
        const auto i = GetIndex();
        std::unique_lock lock(_resourceMutex[i]);
        _inputOwner[i] = owner;
    }
    virtual void SetCommandQueue(FG_ResourceType type, ID3D12CommandQueue* queue) = 0;

    ID3D12GraphicsCommandList* GetUICommandList(int index = -1);
    // The D3D11 bridge lends its output until the format conversion, not until the next upscaler submission.
    bool SubmitHudless(UINT index, Microsoft::WRL::ComPtr<ID3D12Fence>& fence, UINT64& value)
    {
        if (index >= BUFFER_COUNT || !_uiCommandListResetted[index])
            return false;
        fence = _uiFence;
        value = _uiAllocatorFenceValues[index];
        return SubmitUICommandList(index);
    }
    ID3D12GraphicsCommandList* GetSCCommandList(int index = -1);

    LockedDx12Resource GetResource(FG_ResourceType type, int index = -1);
    bool GetResourceCopy(FG_ResourceType type, D3D12_RESOURCE_STATES bufferState, ID3D12Resource* output);
    ID3D12CommandQueue* GetCommandQueue();

    bool HasResource(FG_ResourceType type, int index = -1) override final;

    IFGFeature_Dx12() = default;
    virtual ~IFGFeature_Dx12() { DestroyCopyCmdList(); }
};
