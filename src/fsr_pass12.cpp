#include "fsr_pass12.h"

#include "fsr_constants.h"
#include "log.h"
#include "shader_compiler.h"

#include <cstring>

namespace afsr {

namespace {

using PFN_SerializeRootSignature = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION,
                                                    ID3DBlob**, ID3DBlob**);

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                  D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

void LogFailure(const char* what, HRESULT hr)
{
    Log("D3D12: %s failed (0x%08lX); FSR disabled.", what, static_cast<unsigned long>(hr));
}

} // namespace

bool FsrPass12::Init(ID3D12Device* device)
{
    Shutdown();
    m_device = device;
    m_device->AddRef();

    if (!HaveShaderCompiler())
    {
        Log("d3dcompiler_47.dll not found; FSR disabled.");
        Shutdown();
        return false;
    }
    m_vsCode = CompileFsrShader("FullscreenVS", "vs_5_0", nullptr);
    m_easuCode = CompileFsrShader("EasuPS", "ps_5_0", "FSR_PASS_EASU");
    m_rcasCode = CompileFsrShader("RcasPS", "ps_5_0", "FSR_PASS_RCAS");
    if (!m_vsCode || !m_easuCode || !m_rcasCode)
    {
        Shutdown();
        return false;
    }

    // Root signature: b0 = 16 root constants (FSR con0..con3), t0 = descriptor table, s0 = static
    // linear clamp sampler. All pixel shader only.
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    auto serialize = GetProc<PFN_SerializeRootSignature>(d3d12, "D3D12SerializeRootSignature");
    if (!serialize)
    {
        Log("D3D12SerializeRootSignature is not available; FSR disabled.");
        Shutdown();
        return false;
    }

    D3D12_DESCRIPTOR_RANGE range = {};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    range.BaseShaderRegister = 0;
    range.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.Num32BitValues = 16;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderRegister = 0;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
    rootDesc.NumParameters = 2;
    rootDesc.pParameters = params;
    rootDesc.NumStaticSamplers = 1;
    rootDesc.pStaticSamplers = &sampler;
    rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
                     D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
                     D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
                     D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;

    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    HRESULT hr = serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    if (SUCCEEDED(hr))
        hr = m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                           __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&m_rootSignature));
    if (FAILED(hr) && errors)
        Log("D3D12 root signature: %s", static_cast<const char*>(errors->GetBufferPointer()));
    SafeRelease(blob);
    SafeRelease(errors);
    if (FAILED(hr))
    {
        LogFailure("creating the root signature", hr);
        Shutdown();
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC srvHeap = {};
    srvHeap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srvHeap.NumDescriptors = kMaxGameBuffers + 1;
    srvHeap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    D3D12_DESCRIPTOR_HEAP_DESC rtvHeap = {};
    rtvHeap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvHeap.NumDescriptors = 2;

    hr = m_device->CreateDescriptorHeap(&srvHeap, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&m_srvHeap));
    if (SUCCEEDED(hr))
        hr = m_device->CreateDescriptorHeap(&rtvHeap, __uuidof(ID3D12DescriptorHeap),
                                            reinterpret_cast<void**>(&m_rtvHeap));
    for (UINT i = 0; SUCCEEDED(hr) && i < kFrames; ++i)
        hr = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                              reinterpret_cast<void**>(&m_allocators[i]));
    if (SUCCEEDED(hr))
        hr = m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_allocators[0], nullptr,
                                         __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&m_list));
    if (SUCCEEDED(hr))
        hr = m_list->Close();
    if (SUCCEEDED(hr))
        hr = m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&m_fence));
    if (SUCCEEDED(hr))
    {
        m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!m_fenceEvent)
            hr = HRESULT_FROM_WIN32(GetLastError());
    }
    if (FAILED(hr))
    {
        LogFailure("creating the command objects", hr);
        Shutdown();
        return false;
    }

    m_srvStride = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    m_rtvStride = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    m_fenceValue = 0;
    for (UINT64& value : m_allocatorFence)
        value = 0;
    m_frame = 0;
    return true;
}

void FsrPass12::Shutdown()
{
    WaitIdle();
    ReleaseGameBuffers();
    ReleaseIntermediate();
    ReleasePipeline();
    SafeRelease(m_list);
    for (ID3D12CommandAllocator*& allocator : m_allocators)
        SafeRelease(allocator);
    SafeRelease(m_fence);
    if (m_fenceEvent)
    {
        CloseHandle(m_fenceEvent);
        m_fenceEvent = nullptr;
    }
    SafeRelease(m_rtvHeap);
    SafeRelease(m_srvHeap);
    SafeRelease(m_rootSignature);
    SafeRelease(m_rcasCode);
    SafeRelease(m_easuCode);
    SafeRelease(m_vsCode);
    SafeRelease(m_device);
    m_lastQueue = nullptr;
}

void FsrPass12::WaitIdle()
{
    if (!m_fence || m_fenceValue == 0 || m_fence->GetCompletedValue() >= m_fenceValue)
        return;
    if (SUCCEEDED(m_fence->SetEventOnCompletion(m_fenceValue, m_fenceEvent)) &&
        WaitForSingleObject(m_fenceEvent, 5000) == WAIT_TIMEOUT)
        Log("D3D12: timed out waiting for the GPU to finish the FSR passes.");
}

D3D12_CPU_DESCRIPTOR_HANDLE FsrPass12::Rtv(UINT index) const
{
    D3D12_CPU_DESCRIPTOR_HANDLE handle = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += SIZE_T(index) * m_rtvStride;
    return handle;
}

D3D12_CPU_DESCRIPTOR_HANDLE FsrPass12::SrvCpu(UINT index) const
{
    D3D12_CPU_DESCRIPTOR_HANDLE handle = m_srvHeap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += SIZE_T(index) * m_srvStride;
    return handle;
}

D3D12_GPU_DESCRIPTOR_HANDLE FsrPass12::SrvGpu(UINT index) const
{
    D3D12_GPU_DESCRIPTOR_HANDLE handle = m_srvHeap->GetGPUDescriptorHandleForHeapStart();
    handle.ptr += UINT64(index) * m_srvStride;
    return handle;
}

bool FsrPass12::CreatePipeline(DXGI_FORMAT format)
{
    if (m_easuPso && m_psoFormat == format)
        return true;
    ReleasePipeline();

    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
    desc.pRootSignature = m_rootSignature;
    desc.VS = {m_vsCode->GetBufferPointer(), m_vsCode->GetBufferSize()};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = 0xFFFFFFFF;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.DepthStencilState.DepthEnable = FALSE;
    desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = format;
    desc.SampleDesc.Count = 1;

    desc.PS = {m_easuCode->GetBufferPointer(), m_easuCode->GetBufferSize()};
    HRESULT hr = m_device->CreateGraphicsPipelineState(&desc, __uuidof(ID3D12PipelineState),
                                                       reinterpret_cast<void**>(&m_easuPso));
    if (SUCCEEDED(hr))
    {
        desc.PS = {m_rcasCode->GetBufferPointer(), m_rcasCode->GetBufferSize()};
        hr = m_device->CreateGraphicsPipelineState(&desc, __uuidof(ID3D12PipelineState),
                                                   reinterpret_cast<void**>(&m_rcasPso));
    }
    if (FAILED(hr))
    {
        Log("D3D12: creating the FSR pipelines for format %d failed (0x%08lX); FSR disabled.", static_cast<int>(format),
            static_cast<unsigned long>(hr));
        ReleasePipeline();
        return false;
    }
    m_psoFormat = format;
    return true;
}

void FsrPass12::ReleasePipeline()
{
    SafeRelease(m_rcasPso);
    SafeRelease(m_easuPso);
    m_psoFormat = DXGI_FORMAT_UNKNOWN;
}

void FsrPass12::ReleaseGameBuffers()
{
    if (m_gameCount)
        WaitIdle();
    for (ID3D12Resource*& buffer : m_game)
        SafeRelease(buffer);
    m_gameCount = 0;
}

bool FsrPass12::CreateGameBuffers(ID3D12Resource* realBuffer, UINT count)
{
    ReleaseGameBuffers();
    if (!m_device || !realBuffer || count == 0 || count > kMaxGameBuffers)
        return false;

    D3D12_RESOURCE_DESC desc = realBuffer->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1)
    {
        Log("D3D12: unexpected swapchain buffer (dimension %d, %u samples); FSR disabled.",
            static_cast<int>(desc.Dimension), desc.SampleDesc.Count);
        return false;
    }
    desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    desc.Flags &= ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    desc.Alignment = 0;

    if (!CreatePipeline(desc.Format))
        return false;

    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    for (UINT i = 0; i < count; ++i)
    {
        // COMMON is the PRESENT state: the game transitions the buffer exactly as it would a real one.
        HRESULT hr = m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                       nullptr, __uuidof(ID3D12Resource),
                                                       reinterpret_cast<void**>(&m_game[i]));
        if (FAILED(hr))
        {
            Log("D3D12: could not create the %llux%u game buffer (format %d): 0x%08lX; FSR disabled.",
                static_cast<unsigned long long>(desc.Width), desc.Height, static_cast<int>(desc.Format),
                static_cast<unsigned long>(hr));
            m_gameCount = i;
            ReleaseGameBuffers();
            return false;
        }
        m_game[i]->SetName(L"anomaly_fsr game buffer");

        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
        srv.Format = desc.Format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        m_device->CreateShaderResourceView(m_game[i], &srv, SrvCpu(i));
    }

    m_gameCount = count;
    m_gameW = static_cast<UINT>(desc.Width);
    m_gameH = desc.Height;
    if (m_format != desc.Format)
        ReleaseIntermediate();
    m_format = desc.Format;
    return true;
}

void FsrPass12::ReleaseIntermediate()
{
    if (m_intermediate)
    {
        WaitIdle();
        SafeRelease(m_intermediate);
    }
    m_intermediateW = m_intermediateH = 0;
}

bool FsrPass12::EnsureIntermediate(UINT w, UINT h)
{
    if (m_intermediate && m_intermediateW == w && m_intermediateH == h)
        return true;
    ReleaseIntermediate();

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = w;
    desc.Height = h;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = m_format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    if (FAILED(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                 __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_intermediate))))
    {
        Log("Failed to create %ux%u sharpening target.", w, h);
        return false;
    }
    m_intermediate->SetName(L"anomaly_fsr EASU output");

    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format = m_format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    m_device->CreateShaderResourceView(m_intermediate, &srv, SrvCpu(kIntermediateSrv));
    m_device->CreateRenderTargetView(m_intermediate, nullptr, Rtv(kIntermediateRtv));
    m_intermediateW = w;
    m_intermediateH = h;
    return true;
}

void FsrPass12::Draw(ID3D12PipelineState* pso, D3D12_CPU_DESCRIPTOR_HANDLE rtv, UINT srvIndex,
                     const uint32_t* constants, UINT w, UINT h)
{
    D3D12_VIEWPORT viewport = {0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
    D3D12_RECT scissor = {0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
    m_cmd->SetPipelineState(pso);
    m_cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    m_cmd->RSSetViewports(1, &viewport);
    m_cmd->RSSetScissorRects(1, &scissor);
    m_cmd->SetGraphicsRoot32BitConstants(0, 16, constants, 0);
    m_cmd->SetGraphicsRootDescriptorTable(1, SrvGpu(srvIndex));
    m_cmd->DrawInstanced(3, 1, 0, 0);
}

bool FsrPass12::Compose(ID3D12CommandQueue* queue, UINT gameIndex, ID3D12Resource* dst, UINT dstW, UINT dstH,
                        bool sharpen, float sharpness)
{
    if (!m_list || !queue || !dst || gameIndex >= m_gameCount)
        return false;

    // Our fence values are only ordered on one queue.
    if (m_lastQueue && m_lastQueue != queue)
        WaitIdle();
    m_lastQueue = queue;

    const bool upscale = dstW != m_gameW || dstH != m_gameH;
    if (upscale && sharpen && !EnsureIntermediate(dstW, dstH))
        sharpen = false;

    // Reuse the oldest allocator once the GPU is done with it.
    m_frame = (m_frame + 1) % kFrames;
    if (m_fence->GetCompletedValue() < m_allocatorFence[m_frame] &&
        SUCCEEDED(m_fence->SetEventOnCompletion(m_allocatorFence[m_frame], m_fenceEvent)))
        WaitForSingleObject(m_fenceEvent, 5000);
    ID3D12CommandAllocator* allocator = m_allocators[m_frame];
    if (FAILED(allocator->Reset()) || FAILED(m_list->Reset(allocator, nullptr)))
        return false;
    m_cmd = m_list;

    ID3D12Resource* src = m_game[gameIndex];
    if (!upscale)
    {
        D3D12_RESOURCE_BARRIER before[] = {
            Transition(src, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
            Transition(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
        };
        m_cmd->ResourceBarrier(2, before);
        m_cmd->CopyResource(dst, src);
        D3D12_RESOURCE_BARRIER after[] = {
            Transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
            Transition(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON),
        };
        m_cmd->ResourceBarrier(2, after);
    }
    else
    {
        m_device->CreateRenderTargetView(dst, nullptr, Rtv(kDstRtv));

        D3D12_RESOURCE_BARRIER before[3] = {
            Transition(src, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            Transition(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET),
            Transition(m_intermediate, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
        };
        m_cmd->ResourceBarrier(sharpen ? 3 : 2, before);

        ID3D12DescriptorHeap* heaps[] = {m_srvHeap};
        m_cmd->SetDescriptorHeaps(1, heaps);
        m_cmd->SetGraphicsRootSignature(m_rootSignature);
        m_cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        uint32_t easu[16];
        ComputeEasuConstants(easu, static_cast<float>(m_gameW), static_cast<float>(m_gameH), static_cast<float>(dstW),
                             static_cast<float>(dstH));
        if (sharpen)
        {
            uint32_t rcas[16] = {};
            ComputeRcasConstants(rcas, sharpness);
            Draw(m_easuPso, Rtv(kIntermediateRtv), gameIndex, easu, dstW, dstH);
            D3D12_RESOURCE_BARRIER toRead = Transition(m_intermediate, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            m_cmd->ResourceBarrier(1, &toRead);
            Draw(m_rcasPso, Rtv(kDstRtv), kIntermediateSrv, rcas, dstW, dstH);
        }
        else
        {
            Draw(m_easuPso, Rtv(kDstRtv), gameIndex, easu, dstW, dstH);
        }

        D3D12_RESOURCE_BARRIER after[] = {
            Transition(src, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
            Transition(dst, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON),
        };
        m_cmd->ResourceBarrier(2, after);
    }

    m_cmd = nullptr;
    HRESULT hr = m_list->Close();
    if (FAILED(hr))
    {
        Log("D3D12: closing the FSR command list failed (0x%08lX).", static_cast<unsigned long>(hr));
        return false;
    }
    ID3D12CommandList* lists[] = {m_list};
    queue->ExecuteCommandLists(1, lists);
    if (SUCCEEDED(queue->Signal(m_fence, m_fenceValue + 1)))
        ++m_fenceValue;
    m_allocatorFence[m_frame] = m_fenceValue;
    return true;
}

} // namespace afsr
