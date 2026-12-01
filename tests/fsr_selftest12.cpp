// End-to-end self test for anomaly_fsr.dll with a D3D12 device, mimicking the D3D12 renderer of the
// neXt-Ray engine (AnomalyDX12AVX.exe, https://github.com/Ozicom23/next-ray-engine): CreateSwapChainForHwnd with the command queue, and a new
// swapchain on every device reset (vid_restart), buffers taken with GetBuffer(i) and picked with
// GetCurrentBackBufferIndex, back buffers in the PRESENT state at Present.
//
//   fsr_selftest12.exe path\to\anomaly_fsr.dll
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool ok, const char* what)
{
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        ++g_failures;
}

template <typename Fn>
Fn GetProc(HMODULE module, const char* name)
{
    return reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(module, name)));
}

void PumpMessages()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

using PFN_GetBuffer = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, REFIID, void**);
using PFN_Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PFN_GetIndex = UINT(STDMETHODCALLTYPE*)(IDXGISwapChain3*);

PFN_GetBuffer g_realGetBuffer = nullptr;
PFN_Present g_realPresent = nullptr;
PFN_GetIndex g_realGetIndex = nullptr;

ID3D12Device* g_device = nullptr;
ID3D12CommandQueue* g_queue = nullptr;
ID3D12CommandAllocator* g_allocator = nullptr;
ID3D12GraphicsCommandList* g_list = nullptr;
ID3D12Fence* g_fence = nullptr;
UINT64 g_fenceValue = 0;
HANDLE g_event = nullptr;

void WaitGpu()
{
    g_queue->Signal(g_fence, ++g_fenceValue);
    if (g_fence->GetCompletedValue() < g_fenceValue)
    {
        g_fence->SetEventOnCompletion(g_fenceValue, g_event);
        WaitForSingleObject(g_event, 5000);
    }
}

void Submit(const std::function<void(ID3D12GraphicsCommandList*)>& record)
{
    WaitGpu();
    g_allocator->Reset();
    g_list->Reset(g_allocator, nullptr);
    record(g_list);
    g_list->Close();
    ID3D12CommandList* lists[] = {g_list};
    g_queue->ExecuteCommandLists(1, lists);
    WaitGpu();
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

ID3D12Resource* CreateBuffer(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = type;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* buffer = nullptr;
    g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, __uuidof(ID3D12Resource),
                                      reinterpret_cast<void**>(&buffer));
    return buffer;
}

struct Image
{
    UINT width = 0;
    UINT height = 0;
    std::vector<uint32_t> pixels;
    uint32_t At(UINT x, UINT y) const { return pixels.empty() ? 0 : pixels[y * width + x]; }
};

// Reads a texture that is in the COMMON (PRESENT) state.
Image Read(ID3D12Resource* texture)
{
    Image image;
    D3D12_RESOURCE_DESC desc = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
    UINT64 total = 0;
    g_device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &total);
    ID3D12Resource* readback = CreateBuffer(D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
    Submit([&](ID3D12GraphicsCommandList* list) {
        D3D12_RESOURCE_BARRIER b = Transition(texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = readback;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = texture;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        b = Transition(texture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1, &b);
    });
    void* data = nullptr;
    D3D12_RANGE range = {0, static_cast<SIZE_T>(total)};
    if (SUCCEEDED(readback->Map(0, &range, &data)))
    {
        image.width = static_cast<UINT>(desc.Width);
        image.height = desc.Height;
        image.pixels.resize(size_t(image.width) * image.height);
        for (UINT y = 0; y < image.height; ++y)
            std::memcpy(&image.pixels[size_t(y) * image.width],
                        static_cast<const uint8_t*>(data) + footprint.Offset + size_t(y) * footprint.Footprint.RowPitch,
                        image.width * 4);
        readback->Unmap(0, nullptr);
    }
    readback->Release();
    return image;
}

// Fills a texture (COMMON state) the way the game would draw a frame into its back buffer.
void Upload(ID3D12Resource* texture, const std::vector<uint32_t>& pixels)
{
    D3D12_RESOURCE_DESC desc = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
    UINT64 total = 0;
    g_device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &total);
    ID3D12Resource* upload = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
    void* data = nullptr;
    upload->Map(0, nullptr, &data);
    for (UINT y = 0; y < desc.Height; ++y)
        std::memcpy(static_cast<uint8_t*>(data) + footprint.Offset + size_t(y) * footprint.Footprint.RowPitch,
                    &pixels[size_t(y) * desc.Width], size_t(desc.Width) * 4);
    upload->Unmap(0, nullptr);
    Submit([&](ID3D12GraphicsCommandList* list) {
        D3D12_RESOURCE_BARRIER b = Transition(texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = texture;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = upload;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = footprint;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        b = Transition(texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1, &b);
    });
    upload->Release();
}

// What the real back buffer looked like right before the real Present.
Image g_capture;

// Sits between anomaly_fsr's Present hook and DXGI's Present.
HRESULT STDMETHODCALLTYPE InspectPresent(IDXGISwapChain* self, UINT sync, UINT flags)
{
    UINT index = g_realGetIndex(static_cast<IDXGISwapChain3*>(self));
    ID3D12Resource* back = nullptr;
    if (SUCCEEDED(g_realGetBuffer(self, index, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&back))))
    {
        WaitGpu(); // the DLL's FSR pass is queued ahead of us
        g_capture = Read(back);
        back->Release();
    }
    return g_realPresent(self, sync, flags);
}

void PatchSlot(void** vtable, int slot, void* hook)
{
    DWORD old;
    VirtualProtect(&vtable[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    vtable[slot] = hook;
    VirtualProtect(&vtable[slot], sizeof(void*), old, &old);
}

int Channel(uint32_t rgba, int shift) { return (rgba >> shift) & 0xFF; }
bool IsRed(uint32_t c) { return Channel(c, 0) > 200 && Channel(c, 8) < 40 && Channel(c, 16) < 40; }
bool IsBlue(uint32_t c) { return Channel(c, 0) < 40 && Channel(c, 8) < 40 && Channel(c, 16) > 200; }

void PrintLog(HMODULE dll)
{
    auto pollLog = GetProc<const char* (*)()>(dll, "afsr_poll_log");
    const char* text = pollLog();
    if (*text)
        std::printf("--- dll log ---\n%s---------------\n", text);
}

} // namespace

int main(int argc, char** argv)
{
    const char* dllPath = argc > 1 ? argv[1] : "anomaly_fsr.dll";
    const UINT kGameW = 640, kGameH = 360, kWindowW = 1280, kWindowH = 720, kBuffers = 2;

    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"FsrSelfTest12";
    RegisterClassExW(&wc);
    HWND window = CreateWindowExW(0, wc.lpszClassName, L"anomaly_fsr D3D12 self test", WS_POPUP | WS_VISIBLE, 0, 0,
                                  kWindowW, kWindowH, nullptr, nullptr, wc.hInstance, nullptr);
    PumpMessages();

    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device),
                                   reinterpret_cast<void**>(&g_device));
    Check(SUCCEEDED(hr), "D3D12CreateDevice");
    if (FAILED(hr))
        return 1;
    D3D12_COMMAND_QUEUE_DESC qd = {};
    g_device->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&g_queue));
    g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                     reinterpret_cast<void**>(&g_allocator));
    g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_allocator, nullptr,
                                __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&g_list));
    g_list->Close();
    g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&g_fence));
    g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    IDXGIFactory2* factory = nullptr;
    auto createFactory2 =
        GetProc<HRESULT(WINAPI*)(UINT, REFIID, void**)>(LoadLibraryW(L"dxgi.dll"), "CreateDXGIFactory2");
    hr = createFactory2(0, __uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
    Check(SUCCEEDED(hr), "CreateDXGIFactory2");

    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width = kGameW;
    sd.Height = kGameH;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = kBuffers;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs = {};
    fs.Windowed = TRUE;

    // The swapchain at game start, before Lua loads the DLL.
    IDXGISwapChain1* startup = nullptr;
    hr = factory->CreateSwapChainForHwnd(g_queue, window, &sd, &fs, nullptr, &startup);
    Check(SUCCEEDED(hr), "CreateSwapChainForHwnd (game start)");
    if (FAILED(hr))
        return 1;

    // Install the inspector below anomaly_fsr's hook (all flip swapchains share the vtable).
    void** vtable = *reinterpret_cast<void***>(startup);
    g_realGetBuffer = reinterpret_cast<PFN_GetBuffer>(vtable[9]);
    g_realPresent = reinterpret_cast<PFN_Present>(vtable[8]);
    g_realGetIndex = reinterpret_cast<PFN_GetIndex>(vtable[36]);
    PatchSlot(vtable, 8, reinterpret_cast<void*>(&InspectPresent));

    HMODULE dll = LoadLibraryA(dllPath);
    Check(dll != nullptr, "LoadLibrary(anomaly_fsr.dll)");
    if (!dll)
        return 1;
    auto init = GetProc<int (*)()>(dll, "afsr_init");
    auto state = GetProc<int (*)()>(dll, "afsr_state");
    auto status = GetProc<const char* (*)()>(dll, "afsr_status");
    auto setEnabled = GetProc<void (*)(int)>(dll, "afsr_set_enabled");
    auto setSharpening = GetProc<void (*)(int)>(dll, "afsr_set_sharpening");

    Check(init() == 1, "afsr_init");
    Check(state() == 1, "state = waiting for reset");
    PrintLog(dll);

    startup->Present(0, 0);
    Check(g_capture.width == kGameW, "pre-reset frame is untouched");

    // vid_restart: the D3D12 renderer releases its swapchain and creates a new one.
    WaitGpu();
    startup->Release();
    IDXGISwapChain1* swapChain1 = nullptr;
    hr = factory->CreateSwapChainForHwnd(g_queue, window, &sd, &fs, nullptr, &swapChain1);
    Check(SUCCEEDED(hr), "CreateSwapChainForHwnd (vid_restart)");
    if (FAILED(hr))
        return 1;
    PrintLog(dll);
    Check(state() == 2, "new swapchain virtualized on creation");

    IDXGISwapChain3* swapChain = nullptr;
    swapChain1->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&swapChain));
    swapChain1->Release();
    HANDLE latency = swapChain->GetFrameLatencyWaitableObject();

    // CHW: the device takes every swapchain buffer.
    ID3D12Resource* game[kBuffers] = {};
    bool distinct = true;
    for (UINT i = 0; i < kBuffers; ++i)
    {
        swapChain->GetBuffer(i, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&game[i]));
        ID3D12Resource* real = nullptr;
        g_realGetBuffer(swapChain, i, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&real));
        distinct = distinct && game[i] && game[i] != real;
        if (real)
            real->Release();
    }
    Check(distinct, "GetBuffer(i) returns FSR-managed game buffers");
    ID3D12Resource* extra = nullptr;
    Check(FAILED(swapChain->GetBuffer(kBuffers, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&extra))),
          "GetBuffer past the buffer count fails");
    D3D12_RESOURCE_DESC gameDesc = game[0]->GetDesc();
    Check(gameDesc.Width == kGameW && gameDesc.Height == kGameH, "game buffers are 640x360");

    std::vector<uint32_t> image(kGameW * kGameH);
    for (UINT y = 0; y < kGameH; ++y)
        for (UINT x = 0; x < kGameW; ++x)
            image[y * kGameW + x] = x < kGameW / 2 ? 0xFF0000FF : 0xFFFF0000;

    // A few frames: draw into the buffer the game is told is current, then Present.
    bool indexOk = true;
    std::vector<UINT> indices;
    auto frame = [&] {
        WaitForSingleObject(latency, 1000);
        const UINT index = swapChain->GetCurrentBackBufferIndex();
        indices.push_back(index);
        if (index >= kBuffers)
        {
            indexOk = false;
            return;
        }
        Upload(game[index], image);
        swapChain->Present(0, 0);
    };
    for (int i = 0; i < 4; ++i)
        frame();
    PrintLog(dll);
    std::printf("status: %s\n", status());
    std::printf("indices: %u %u %u %u\n", indices[0], indices[1], indices[2], indices[3]);
    Check(indexOk && indices[0] == 0 && indices[1] == 1 && indices[2] == 0 && indices[3] == 1,
          "virtual back buffer index cycles 0,1,0,1 (resizes don't disturb it)");

    Check(state() == 3, "state = upscaling");
    Check(g_capture.width == kWindowW && g_capture.height == kWindowH, "real back buffer is 1280x720");
    Check(IsRed(g_capture.At(100, 360)) && IsRed(g_capture.At(600, 100)), "left half upscaled red");
    Check(IsBlue(g_capture.At(1180, 360)) && IsBlue(g_capture.At(700, 600)), "right half upscaled blue");

    DXGI_SWAP_CHAIN_DESC1 visible1 = {};
    swapChain->GetDesc1(&visible1);
    Check(visible1.Width == kGameW && visible1.Height == kGameH, "GetDesc1 reports game size");

    setSharpening(0);
    frame();
    Check(IsRed(g_capture.At(100, 360)) && IsBlue(g_capture.At(1180, 360)), "EASU without RCAS");
    setSharpening(1);

    setEnabled(0);
    frame();
    Check(g_capture.width == kGameW && g_capture.height == kGameH, "disabled: real buffer back to 640x360");
    Check(IsRed(g_capture.At(10, 10)) && IsBlue(g_capture.At(630, 350)), "disabled: image copied");
    setEnabled(1);
    frame();
    Check(g_capture.width == kWindowW && IsRed(g_capture.At(100, 360)), "re-enabled: upscaling again");

    // Resize through ResizeBuffers1 (with the queue), at native resolution: copy only.
    WaitGpu();
    for (ID3D12Resource*& buffer : game)
        buffer->Release();
    UINT nodeMasks[kBuffers] = {};
    IUnknown* queues[kBuffers] = {g_queue, g_queue};
    hr = swapChain->ResizeBuffers1(kBuffers, kWindowW, kWindowH, DXGI_FORMAT_UNKNOWN, sd.Flags, nodeMasks, queues);
    Check(SUCCEEDED(hr), "ResizeBuffers1 to native");
    for (UINT i = 0; i < kBuffers; ++i)
        swapChain->GetBuffer(i, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&game[i]));
    image.assign(size_t(kWindowW) * kWindowH, 0xFF00FF00);
    indices.clear();
    frame();
    frame();
    Check(state() == 2 && g_capture.width == kWindowW && Channel(g_capture.At(640, 360), 8) > 200,
          "native resolution: copy only");
    PrintLog(dll);
    std::printf("status: %s\n", status());

    WaitGpu();
    for (ID3D12Resource*& buffer : game)
        buffer->Release();
    swapChain->Release();
    Check(state() == 1, "swapchain released");
    PrintLog(dll);

    std::printf("%s (%d failure%s)\n", g_failures ? "FAILED" : "ALL PASSED", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
