#pragma once

#include "common.h"

#include <d3d12.h>

namespace afsr {

// D3D12 counterpart of FsrPass, for the D3D12 renderer of the neXt-Ray engine (AnomalyDX12AVX.exe,
// https://github.com/Ozicom23/next-ray-engine).
// Owns the game-resolution buffers handed to the game in place of the swapchain buffers, and
// records FSR 1 (EASU + optional RCAS), or a plain copy, into the real swapchain buffer on the
// game's command queue. Everything is recorded on a private command list, so no game state is
// touched. All resources the game sees go back to the COMMON (= PRESENT) state.
class FsrPass12
{
public:
    static constexpr UINT kMaxGameBuffers = 16;

    FsrPass12() = default;
    ~FsrPass12() { Shutdown(); }
    FsrPass12(const FsrPass12&) = delete;
    FsrPass12& operator=(const FsrPass12&) = delete;

    bool Init(ID3D12Device* device);
    void Shutdown();
    ID3D12Device* Device() const { return m_device; }

    // (Re)creates `count` game buffers like `realBuffer` (one of the swapchain's own buffers, same
    // size and format). Waits for the GPU first.
    bool CreateGameBuffers(ID3D12Resource* realBuffer, UINT count);
    void ReleaseGameBuffers();
    UINT GameBufferCount() const { return m_gameCount; }
    ID3D12Resource* GameBuffer(UINT index) const { return index < m_gameCount ? m_game[index] : nullptr; }

    // Writes game buffer `gameIndex` into `dst` (a swapchain buffer of dstW x dstH) on `queue`.
    bool Compose(ID3D12CommandQueue* queue, UINT gameIndex, ID3D12Resource* dst, UINT dstW, UINT dstH,
                 bool sharpen, float sharpness);

    // Blocks until everything this pass submitted has finished on the GPU (before the swapchain
    // buffers are resized, or our resources are released).
    void WaitIdle();

    // Drops the display-resolution intermediate (waits for the GPU).
    void ReleaseIntermediate();

private:
    static constexpr UINT kFrames = 3;
    // Shader-visible SRV heap: game buffers, then the intermediate.
    static constexpr UINT kIntermediateSrv = kMaxGameBuffers;
    // RTV heap: the swapchain buffer (rewritten every frame; RTVs are read when recorded), then the
    // intermediate.
    static constexpr UINT kDstRtv = 0;
    static constexpr UINT kIntermediateRtv = 1;

    bool CreatePipeline(DXGI_FORMAT format);
    void ReleasePipeline();
    bool EnsureIntermediate(UINT w, UINT h);
    D3D12_CPU_DESCRIPTOR_HANDLE Rtv(UINT index) const;
    D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(UINT index) const;
    D3D12_GPU_DESCRIPTOR_HANDLE SrvGpu(UINT index) const;
    void Draw(ID3D12PipelineState* pso, D3D12_CPU_DESCRIPTOR_HANDLE rtv, UINT srvIndex, const uint32_t* constants,
              UINT w, UINT h);

    ID3D12Device* m_device = nullptr;
    ID3DBlob* m_vsCode = nullptr;
    ID3DBlob* m_easuCode = nullptr;
    ID3DBlob* m_rcasCode = nullptr;
    ID3D12RootSignature* m_rootSignature = nullptr;
    ID3D12PipelineState* m_easuPso = nullptr;
    ID3D12PipelineState* m_rcasPso = nullptr;
    DXGI_FORMAT m_psoFormat = DXGI_FORMAT_UNKNOWN;

    ID3D12DescriptorHeap* m_srvHeap = nullptr;
    ID3D12DescriptorHeap* m_rtvHeap = nullptr;
    UINT m_srvStride = 0;
    UINT m_rtvStride = 0;

    ID3D12CommandAllocator* m_allocators[kFrames] = {};
    UINT64 m_allocatorFence[kFrames] = {};
    UINT m_frame = 0;
    ID3D12GraphicsCommandList* m_list = nullptr;
    ID3D12Fence* m_fence = nullptr;
    HANDLE m_fenceEvent = nullptr;
    UINT64 m_fenceValue = 0;      // last value signaled
    ID3D12CommandQueue* m_lastQueue = nullptr; // not referenced; where m_fenceValue was signaled

    ID3D12Resource* m_game[kMaxGameBuffers] = {};
    UINT m_gameCount = 0;
    UINT m_gameW = 0;
    UINT m_gameH = 0;
    DXGI_FORMAT m_format = DXGI_FORMAT_UNKNOWN;

    ID3D12Resource* m_intermediate = nullptr; // kept in PIXEL_SHADER_RESOURCE between frames
    UINT m_intermediateW = 0;
    UINT m_intermediateH = 0;

    // The command list being recorded.
    ID3D12GraphicsCommandList* m_cmd = nullptr;
};

} // namespace afsr
