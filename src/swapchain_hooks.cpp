// Swapchain virtualization.
//
// Once the hooks are in, every time the game (re)sizes its swapchain we hand it a private
// "game buffer" texture at the size it asked for, while the real swapchain buffers are kept at
// the size of the window (borderless) or the native display mode (exclusive fullscreen).
// On Present the game buffer is upscaled into the real buffer with FSR 1, or simply copied when
// the sizes already match. The game never sees the real buffers, so nothing else in the engine
// has to change.
//
// D3D11 renderer (AnomalyDX11*.exe): the engine resizes its swapchain on every device reset, so
// ResizeBuffers is where it gets virtualized.
// D3D12 renderer (AnomalyDX12*.exe, neXt-Ray engine: https://github.com/Ozicom23/next-ray-engine): the engine creates a new swapchain on every device reset
// (CreateSwapChainForHwnd with its command queue), so the factory's swapchain creation is hooked
// too; that is also where the command queue comes from. The game gets one game buffer per
// swapchain buffer and a virtual back buffer index that advances with each Present.
#include "swapchain_hooks.h"

#include "common.h"
#include "fsr_pass.h"
#include "fsr_pass12.h"
#include "log.h"

#include <dxgi1_4.h>

#include <cstdarg>
#include <cstdio>
#include <memory>
#include <vector>

namespace afsr {

Settings& GetSettings()
{
    static Settings settings;
    return settings;
}

namespace {

// Vtable slots (IUnknown 0-2, IDXGIObject 3-6, IDXGIDeviceSubObject 7, IDXGISwapChain 8-17,
// IDXGISwapChain1 18-28, IDXGISwapChain2 29-35, IDXGISwapChain3 36-39).
enum Slot : int
{
    kRelease = 2,
    kPresent = 8,
    kGetBuffer = 9,
    kGetDesc = 12,
    kResizeBuffers = 13,
    kResizeTarget = 14,
    kGetDesc1 = 18,
    kPresent1 = 22,
    kGetCurrentBackBufferIndex = 36,
    kResizeBuffers1 = 39,
    kSlotCount = 40,
};

// IDXGIFactory vtable slots (IDXGIFactory 7-11, IDXGIFactory1 12-13, IDXGIFactory2 14-...).
enum FactorySlot : int
{
    kCreateSwapChain = 10,
    kCreateSwapChainForHwnd = 15,
    kFactorySlotCount = 16,
};

using PFN_Release = ULONG(STDMETHODCALLTYPE*)(IUnknown*);
using PFN_Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PFN_GetBuffer = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, REFIID, void**);
using PFN_GetDesc = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, DXGI_SWAP_CHAIN_DESC*);
using PFN_ResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using PFN_ResizeTarget = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, const DXGI_MODE_DESC*);
using PFN_GetDesc1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, DXGI_SWAP_CHAIN_DESC1*);
using PFN_Present1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using PFN_GetCurrentBackBufferIndex = UINT(STDMETHODCALLTYPE*)(IDXGISwapChain3*);
using PFN_ResizeBuffers1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT,
                                                       const UINT*, IUnknown* const*);
using PFN_CreateSwapChain = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*,
                                                        IDXGISwapChain**);
using PFN_CreateSwapChainForHwnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND,
                                                               const DXGI_SWAP_CHAIN_DESC1*,
                                                               const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*,
                                                               IDXGISwapChain1**);
using PFN_CreateFactory1 = HRESULT(WINAPI*)(REFIID, void**);
using PFN_CreateDevice = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*,
                                          UINT, UINT, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

struct HookedVTable
{
    void** vtable = nullptr;
    void* original[kSlotCount] = {};
};

constexpr int kMaxVTables = 4;
HookedVTable g_vtables[kMaxVTables];
std::atomic<int> g_vtableCount{0};
Lock g_installLock;
Lock g_patchLock; // vtable patching, also from the factory hooks

struct HookedFactoryVTable
{
    void** vtable = nullptr;
    void* original[kFactorySlotCount] = {};
};

HookedFactoryVTable g_factoryVTables[kMaxVTables];
std::atomic<int> g_factoryVTableCount{0};

template <typename Fn>
Fn OriginalFactory(void* object, FactorySlot slot)
{
    void** vtable = *static_cast<void***>(object);
    const int count = g_factoryVTableCount.load(std::memory_order_acquire);
    for (int i = 0; i < count; ++i)
    {
        if (g_factoryVTables[i].vtable == vtable)
            return reinterpret_cast<Fn>(g_factoryVTables[i].original[slot]);
    }
    return reinterpret_cast<Fn>(g_factoryVTables[0].original[slot]);
}

const HookedVTable& VTableFor(void* object)
{
    void** vtable = *static_cast<void***>(object);
    const int count = g_vtableCount.load(std::memory_order_acquire);
    for (int i = 0; i < count; ++i)
    {
        if (g_vtables[i].vtable == vtable)
            return g_vtables[i];
    }
    // Someone swapped the object's vtable pointer for a copy of ours; the first entry is the
    // flip-model swapchain class, which is what the game uses.
    return g_vtables[0];
}

template <typename Fn>
Fn Original(void* object, Slot slot)
{
    return reinterpret_cast<Fn>(VTableFor(object).original[slot]);
}

// While we compose and present a frame, calls made on the same thread (by us, or by overlays that
// hook the real Present) must see the real swapchain buffers.
std::atomic<DWORD> g_bypassThread{0};

bool IsBypassed()
{
    return g_bypassThread.load(std::memory_order_relaxed) == GetCurrentThreadId();
}

class BypassScope
{
public:
    BypassScope() : m_previous(g_bypassThread.exchange(GetCurrentThreadId())) {}
    ~BypassScope() { g_bypassThread.store(m_previous); }

private:
    DWORD m_previous;
};

struct SwapChainState
{
    IDXGISwapChain* swapChain = nullptr; // not referenced; used as a key only
    HWND window = nullptr;
    FsrPass pass;

    bool virtualized = false;
    bool loggedUnsupported = false;

    // D3D12 renderer
    bool d3d12 = false;
    FsrPass12 pass12;
    ID3D12CommandQueue* queue = nullptr; // the game's queue, from swapchain creation
    UINT virtualIndex = 0;               // back buffer index the game sees
    bool loggedComposeFailure = false;

    ID3D11Texture2D* gameBuffer = nullptr;
    ID3D11ShaderResourceView* gameSrv = nullptr;
    UINT gameW = 0;
    UINT gameH = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT flags = 0;

    UINT realW = 0;
    UINT realH = 0;
    UINT failedW = 0;
    UINT failedH = 0;
    UINT announcedW = 0; // last output size written to the log
    UINT announcedH = 0;
    ULONGLONG mouseResyncAt = 0; // Wine: tick count at which to resync mouse input after a reset
    int mouseReports = 0;        // Wine: cursor/clip diagnostics still to log after a reset
    ULONGLONG nextMouseReport = 0;

    void ReleaseGameBuffer()
    {
        SafeRelease(gameSrv);
        SafeRelease(gameBuffer);
        pass12.ReleaseGameBuffers();
    }

    ~SwapChainState()
    {
        ReleaseGameBuffer();
        pass12.Shutdown();
        SafeRelease(queue);
    }
};

Lock g_stateLock;
std::vector<std::unique_ptr<SwapChainState>> g_states;

std::atomic<int> g_hookState{static_cast<int>(HookState::NotInstalled)};
bool g_isWine = false;
char g_status[256] = "not initialized";

SwapChainState* FindState(void* swapChain)
{
    for (auto& state : g_states)
    {
        if (state->swapChain == swapChain)
            return state.get();
    }
    return nullptr;
}

void SetStatus(HookState state, const char* fmt, ...)
{
    g_hookState.store(static_cast<int>(state));
    va_list args;
    va_start(args, fmt);
    vsnprintf(g_status, sizeof(g_status), fmt, args);
    va_end(args);
}

HRESULT OrigGetDesc(IDXGISwapChain* swapChain, DXGI_SWAP_CHAIN_DESC* desc)
{
    return Original<PFN_GetDesc>(swapChain, kGetDesc)(swapChain, desc);
}

void FinishVirtualize(SwapChainState& state, const DXGI_SWAP_CHAIN_DESC& desc, UINT flags);

// D3D12 part of Virtualize: one game buffer per swapchain buffer, composed on the game's queue.
bool Virtualize12(SwapChainState& state, IDXGISwapChain* swapChain, const DXGI_SWAP_CHAIN_DESC& desc,
                  ID3D12CommandQueue* queue)
{
    ID3D12Device* device = nullptr;
    if (FAILED(swapChain->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))))
        return false;
    state.d3d12 = true;

    if (queue && queue != state.queue)
    {
        SafeRelease(state.queue);
        state.queue = queue;
        queue->AddRef();
    }
    // Windows' DXGI hands out the queue of a D3D12 swapchain; D3DMetal's doesn't.
    if (!state.queue)
        swapChain->GetDevice(__uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&state.queue));
    if (!state.queue)
    {
        device->Release();
        Log("D3D12: the game's command queue is not known yet; FSR applies after the next video reset.");
        SetStatus(HookState::WaitingForReset, "waiting for the game to recreate its swapchain");
        return true;
    }

    bool ready = state.pass12.Device() == device || state.pass12.Init(device);
    device->Release();

    ID3D12Resource* real = nullptr;
    ready = ready && desc.BufferCount <= FsrPass12::kMaxGameBuffers &&
            SUCCEEDED(Original<PFN_GetBuffer>(swapChain, kGetBuffer)(swapChain, 0, __uuidof(ID3D12Resource),
                                                                     reinterpret_cast<void**>(&real))) &&
            state.pass12.CreateGameBuffers(real, desc.BufferCount);
    SafeRelease(real);
    if (!ready)
    {
        SetStatus(HookState::WaitingForReset, "FSR could not initialize (see log)");
        return true;
    }
    state.virtualIndex = 0;
    state.loggedComposeFailure = false;
    state.virtualized = true;
    return true;
}

// Called after the game resized (or created) the swapchain: give it a private buffer of the
// requested size. queue: the D3D12 command queue the swapchain presents on, when known.
void Virtualize(SwapChainState& state, IDXGISwapChain* swapChain, UINT flags, ID3D12CommandQueue* queue = nullptr)
{
    state.virtualized = false;
    state.ReleaseGameBuffer();

    DXGI_SWAP_CHAIN_DESC desc = {};
    if (FAILED(OrigGetDesc(swapChain, &desc)))
        return;

    ID3D11Device* device = nullptr;
    if (FAILED(swapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device))))
    {
        if (Virtualize12(state, swapChain, desc, queue))
        {
            if (state.virtualized)
                FinishVirtualize(state, desc, flags);
            return;
        }
        if (!state.loggedUnsupported)
            Log("The game is using neither Direct3D 11 nor Direct3D 12; FSR is not available.");
        state.loggedUnsupported = true;
        SetStatus(HookState::WaitingForReset, "unsupported renderer (DX11 or DX12 required)");
        return;
    }
    state.d3d12 = false;

    bool ready = state.pass.Device() == device || state.pass.Init(device);
    if (ready)
    {
        D3D11_TEXTURE2D_DESC tex = {};
        tex.Width = desc.BufferDesc.Width;
        tex.Height = desc.BufferDesc.Height;
        tex.MipLevels = 1;
        tex.ArraySize = 1;
        tex.Format = desc.BufferDesc.Format;
        tex.SampleDesc.Count = 1;
        tex.Usage = D3D11_USAGE_DEFAULT;
        tex.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        ready = SUCCEEDED(device->CreateTexture2D(&tex, nullptr, &state.gameBuffer)) &&
                SUCCEEDED(device->CreateShaderResourceView(state.gameBuffer, nullptr, &state.gameSrv));
        if (!ready)
        {
            Log("Could not create the %ux%u game buffer (format %d); FSR disabled.", tex.Width, tex.Height,
                static_cast<int>(tex.Format));
            state.ReleaseGameBuffer();
        }
    }
    device->Release();

    if (!ready)
    {
        SetStatus(HookState::WaitingForReset, "FSR could not initialize (see log)");
        return;
    }

    state.virtualized = true;
    FinishVirtualize(state, desc, flags);
}

void FinishVirtualize(SwapChainState& state, const DXGI_SWAP_CHAIN_DESC& desc, UINT flags)
{
    state.window = desc.OutputWindow;
    state.gameW = desc.BufferDesc.Width;
    state.gameH = desc.BufferDesc.Height;
    state.format = desc.BufferDesc.Format;
    state.flags = flags;
    state.realW = state.gameW;
    state.realH = state.gameH;
    state.failedW = state.failedH = 0;
    state.announcedW = state.announcedH = 0;
    if (g_isWine)
    {
        // Let the engine finish the reset and the Mac window settle (and stay clear of win32u's
        // one second clip-reset window) before touching the cursor clip.
        state.mouseResyncAt = GetTickCount64() + 1500;
        state.mouseReports = 3;
        state.nextMouseReport = GetTickCount64() + 500;
    }
    SetStatus(HookState::Native, "%ux%u, waiting for first frame", state.gameW, state.gameH);
}

HWND RootWindow(HWND window)
{
    return window ? GetAncestor(window, GA_ROOT) : nullptr;
}

// A borderless game window: no frame, already covering its whole monitor.
bool CoversItsMonitor(HWND window)
{
    HWND root = RootWindow(window);
    if (!root || (GetWindowLongPtrW(root, GWL_STYLE) & (WS_CAPTION | WS_THICKFRAME)))
        return false;
    RECT rect = {};
    MONITORINFO info = {sizeof(info)};
    if (!GetWindowRect(root, &rect) || !GetMonitorInfoW(MonitorFromWindow(root, MONITOR_DEFAULTTONEAREST), &info))
        return false;
    return EqualRect(&rect, &info.rcMonitor) != FALSE;
}

void LogMouseState(const char* when, HWND window)
{
    HWND root = RootWindow(window);
    RECT rect = {}, client = {}, clip = {};
    POINT cursor = {};
    if (root)
    {
        GetWindowRect(root, &rect);
        GetClientRect(root, &client);
        MapWindowPoints(root, nullptr, reinterpret_cast<POINT*>(&client), 2);
    }
    GetClipCursor(&clip);
    GetCursorPos(&cursor);
    Log("Wine mouse %s: window (%ld,%ld)-(%ld,%ld) client (%ld,%ld)-(%ld,%ld) clip (%ld,%ld)-(%ld,%ld) "
        "cursor (%ld,%ld)%s",
        when, rect.left, rect.top, rect.right, rect.bottom, client.left, client.top, client.right, client.bottom,
        clip.left, clip.top, clip.right, clip.bottom, cursor.x, cursor.y,
        root && GetForegroundWindow() == root ? "" : " (not foreground)");
}

// Under Wine on macOS the cursor clip lives on the Cocoa side as a confinement rectangle tied to the
// window frame, and the Win32 cursor position is tracked separately from the Mac one. A video reset
// in the middle of the game re-applies the clip around window changes, after which the two can stay
// out of step and every mouse movement turns into a constant drift (an app switch fixes it).
// Rebuild the clip from scratch, then replay a deactivate/activate so the engine unacquires and
// re-acquires DirectInput, which re-centers the cursor and re-applies its own exclusive clip.
// Posted (not sent) so it all runs on the window thread, in order.
void ResyncMouse(HWND window)
{
    HWND root = RootWindow(window);
    if (!root || GetForegroundWindow() != root)
    {
        Log("Wine: game window is not in the foreground; skipping the mouse resync.");
        return;
    }
    RECT clip = {};
    const bool clipped = GetClipCursor(&clip) != FALSE;
    PostMessageW(root, WM_ACTIVATE, MAKEWPARAM(WA_INACTIVE, 0), 0);
    ClipCursor(nullptr);
    if (clipped)
        ClipCursor(&clip);
    PostMessageW(root, WM_ACTIVATE, MAKEWPARAM(WA_ACTIVE, 0), 0);
    Log("Wine: resynced the mouse cursor clip and re-acquired input after the video reset.");
}

// Picks the real buffer size for this frame: the window's client area when it is larger than the
// game resolution and FSR is enabled, otherwise the game resolution (plain copy).
void ChooseOutputSize(const SwapChainState& state, UINT& w, UINT& h)
{
    w = state.gameW;
    h = state.gameH;

    RECT client = {};
    if (!state.window || !GetClientRect(state.window, &client) || client.right <= 0 || client.bottom <= 0)
    {
        // Minimized: keep whatever we have to avoid resizing back and forth.
        w = state.realW;
        h = state.realH;
        return;
    }

    if (!GetSettings().enabled.load())
        return;

    const UINT clientW = static_cast<UINT>(client.right);
    const UINT clientH = static_cast<UINT>(client.bottom);
    if (clientW >= state.gameW && clientH >= state.gameH && (clientW > state.gameW || clientH > state.gameH))
    {
        w = clientW;
        h = clientH;
    }
}

// The real swapchain's current buffer (D3D12 swapchains are always IDXGISwapChain3).
UINT RealBackBufferIndex(IDXGISwapChain* swapChain)
{
    if (auto original = Original<PFN_GetCurrentBackBufferIndex>(swapChain, kGetCurrentBackBufferIndex))
        return original(static_cast<IDXGISwapChain3*>(swapChain));
    UINT index = 0;
    IDXGISwapChain3* swapChain3 = nullptr;
    if (SUCCEEDED(swapChain->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&swapChain3))))
    {
        index = swapChain3->GetCurrentBackBufferIndex();
        swapChain3->Release();
    }
    return index;
}

// Returns true if the frame was composed (i.e. the swapchain is virtualized).
bool ComposeFrame(IDXGISwapChain* swapChain)
{
    LockGuard guard(g_stateLock);
    SwapChainState* state = FindState(swapChain);
    if (!state || !state->virtualized)
        return false;

    UINT targetW, targetH;
    ChooseOutputSize(*state, targetW, targetH);

    const bool retryingFailedSize = targetW == state->failedW && targetH == state->failedH;
    if ((targetW != state->realW || targetH != state->realH) && !retryingFailedSize)
    {
        if (state->d3d12)
        {
            // D3D12: nothing of ours may still be using the old buffers on the GPU.
            state->pass12.ReleaseIntermediate();
            state->pass12.WaitIdle();
        }
        else
        {
            state->pass.ReleaseIntermediate();
            state->pass.Flush();
        }
        HRESULT hr = Original<PFN_ResizeBuffers>(swapChain, kResizeBuffers)(swapChain, 0, targetW, targetH,
                                                                            DXGI_FORMAT_UNKNOWN, state->flags);
        if (FAILED(hr))
        {
            Log("Resizing the swapchain to %ux%u failed (0x%08lX); staying at %ux%u.", targetW, targetH,
                static_cast<unsigned long>(hr), state->realW, state->realH);
            state->failedW = targetW;
            state->failedH = targetH;
        }
        else
        {
            state->failedW = state->failedH = 0;
        }
    }

    ID3D11Texture2D* backBuffer = nullptr;
    ID3D12Resource* backBuffer12 = nullptr;
    if (state->d3d12)
    {
        const UINT realIndex = RealBackBufferIndex(swapChain);
        if (FAILED(Original<PFN_GetBuffer>(swapChain, kGetBuffer)(swapChain, realIndex, __uuidof(ID3D12Resource),
                                                                  reinterpret_cast<void**>(&backBuffer12))))
            return true;
        const D3D12_RESOURCE_DESC backDesc = backBuffer12->GetDesc();
        state->realW = static_cast<UINT>(backDesc.Width);
        state->realH = backDesc.Height;
    }
    else
    {
        if (FAILED(Original<PFN_GetBuffer>(swapChain, kGetBuffer)(swapChain, 0, __uuidof(ID3D11Texture2D),
                                                                  reinterpret_cast<void**>(&backBuffer))))
            return true;
        D3D11_TEXTURE2D_DESC backDesc = {};
        backBuffer->GetDesc(&backDesc);
        state->realW = backDesc.Width;
        state->realH = backDesc.Height;
    }

    const Settings& settings = GetSettings();
    const bool upscaling = state->realW != state->gameW || state->realH != state->gameH;
    const bool sharpen = settings.sharpening.load();
    const float sharpness = settings.sharpness.load();

    if (state->announcedW != state->realW || state->announcedH != state->realH)
    {
        state->announcedW = state->realW;
        state->announcedH = state->realH;
        if (upscaling)
            Log("Upscaling %ux%u -> %ux%u with FSR 1.", state->gameW, state->gameH, state->realW, state->realH);
        else
            Log("Output %ux%u matches the game resolution; no upscaling.", state->realW, state->realH);
    }

    if (upscaling)
    {
        if (sharpen)
            SetStatus(HookState::Upscaling, "%ux%u -> %ux%u, FSR 1 EASU + RCAS (sharpness %.2f)", state->gameW,
                      state->gameH, state->realW, state->realH, sharpness);
        else
            SetStatus(HookState::Upscaling, "%ux%u -> %ux%u, FSR 1 EASU (no sharpening)", state->gameW,
                      state->gameH, state->realW, state->realH);
    }
    else
    {
        SetStatus(HookState::Native, "%ux%u, no upscaling needed", state->realW, state->realH);
    }

    if (state->d3d12)
    {
        // The swapchain only keeps its buffers alive while it isn't resized, which never happens
        // before the GPU is done with this frame (WaitIdle above / in Hook_ResizeBuffers).
        if (!state->pass12.Compose(state->queue, state->virtualIndex, backBuffer12, state->realW, state->realH,
                                   sharpen, sharpness) &&
            !state->loggedComposeFailure)
        {
            state->loggedComposeFailure = true;
            Log("D3D12: could not record the FSR pass for this frame.");
        }
        backBuffer12->Release();
        state->virtualIndex = (state->virtualIndex + 1) % state->pass12.GameBufferCount();
    }
    else
    {
        state->pass.Compose(state->gameBuffer, state->gameSrv, state->gameW, state->gameH, backBuffer, state->realW,
                            state->realH, state->format, sharpen, sharpness);
        backBuffer->Release();
    }

    if (state->mouseReports > 0 || state->mouseResyncAt)
    {
        const ULONGLONG now = GetTickCount64();
        if (state->mouseResyncAt && now >= state->mouseResyncAt)
        {
            state->mouseResyncAt = 0;
            ResyncMouse(state->window);
        }
        if (state->mouseReports > 0 && now >= state->nextMouseReport)
        {
            --state->mouseReports;
            state->nextMouseReport = now + 1500;
            LogMouseState(state->mouseResyncAt ? "before resync" : "after resync", state->window);
        }
    }
    return true;
}

bool GetDesktopMode(IDXGIOutput* output, UINT& w, UINT& h)
{
    DXGI_OUTPUT_DESC desc = {};
    if (FAILED(output->GetDesc(&desc)))
        return false;

    // The registry mode is the desktop resolution, even while exclusive fullscreen has the monitor
    // switched to a lower mode.
    DEVMODEW mode = {};
    mode.dmSize = sizeof(mode);
    if (EnumDisplaySettingsW(desc.DeviceName, ENUM_REGISTRY_SETTINGS, &mode) && mode.dmPelsWidth && mode.dmPelsHeight)
    {
        w = mode.dmPelsWidth;
        h = mode.dmPelsHeight;
        return true;
    }

    w = static_cast<UINT>(desc.DesktopCoordinates.right - desc.DesktopCoordinates.left);
    h = static_cast<UINT>(desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);
    return w && h;
}

// ---------------------------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------------------------

ULONG STDMETHODCALLTYPE Hook_Release(IUnknown* self)
{
    ULONG refs = Original<PFN_Release>(self, kRelease)(self);
    if (refs == 0 && !IsBypassed())
    {
        LockGuard guard(g_stateLock);
        for (auto it = g_states.begin(); it != g_states.end(); ++it)
        {
            if ((*it)->swapChain == static_cast<void*>(self))
            {
                g_states.erase(it);
                SetStatus(HookState::WaitingForReset, "swapchain released");
                break;
            }
        }
    }
    return refs;
}

HRESULT STDMETHODCALLTYPE Hook_Present(IDXGISwapChain* self, UINT syncInterval, UINT flags)
{
    auto original = Original<PFN_Present>(self, kPresent);
    if (IsBypassed() || (flags & DXGI_PRESENT_TEST))
        return original(self, syncInterval, flags);

    BypassScope bypass;
    ComposeFrame(self);
    return original(self, syncInterval, flags);
}

HRESULT STDMETHODCALLTYPE Hook_Present1(IDXGISwapChain1* self, UINT syncInterval, UINT flags,
                                        const DXGI_PRESENT_PARAMETERS* params)
{
    auto original = Original<PFN_Present1>(self, kPresent1);
    if (IsBypassed() || (flags & DXGI_PRESENT_TEST))
        return original(self, syncInterval, flags, params);

    BypassScope bypass;
    if (ComposeFrame(self))
    {
        // Dirty/scroll rects are in game-buffer coordinates; present the whole frame instead.
        DXGI_PRESENT_PARAMETERS full = {};
        return original(self, syncInterval, flags, &full);
    }
    return original(self, syncInterval, flags, params);
}

HRESULT STDMETHODCALLTYPE Hook_GetBuffer(IDXGISwapChain* self, UINT buffer, REFIID riid, void** surface)
{
    if (!IsBypassed())
    {
        LockGuard guard(g_stateLock);
        SwapChainState* state = FindState(self);
        if (state && state->virtualized)
        {
            if (!surface)
                return DXGI_ERROR_INVALID_CALL;
            *surface = nullptr;
            if (!state->d3d12)
                return state->gameBuffer->QueryInterface(riid, surface);
            ID3D12Resource* gameBuffer = state->pass12.GameBuffer(buffer);
            return gameBuffer ? gameBuffer->QueryInterface(riid, surface) : DXGI_ERROR_INVALID_CALL;
        }
    }
    return Original<PFN_GetBuffer>(self, kGetBuffer)(self, buffer, riid, surface);
}

UINT STDMETHODCALLTYPE Hook_GetCurrentBackBufferIndex(IDXGISwapChain3* self)
{
    if (!IsBypassed())
    {
        LockGuard guard(g_stateLock);
        SwapChainState* state = FindState(self);
        if (state && state->virtualized && state->d3d12)
            return state->virtualIndex;
    }
    return Original<PFN_GetCurrentBackBufferIndex>(self, kGetCurrentBackBufferIndex)(self);
}

HRESULT STDMETHODCALLTYPE Hook_GetDesc(IDXGISwapChain* self, DXGI_SWAP_CHAIN_DESC* desc)
{
    HRESULT hr = OrigGetDesc(self, desc);
    if (SUCCEEDED(hr) && desc && !IsBypassed())
    {
        LockGuard guard(g_stateLock);
        SwapChainState* state = FindState(self);
        if (state && state->virtualized)
        {
            desc->BufferDesc.Width = state->gameW;
            desc->BufferDesc.Height = state->gameH;
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_GetDesc1(IDXGISwapChain1* self, DXGI_SWAP_CHAIN_DESC1* desc)
{
    HRESULT hr = Original<PFN_GetDesc1>(self, kGetDesc1)(self, desc);
    if (SUCCEEDED(hr) && desc && !IsBypassed())
    {
        LockGuard guard(g_stateLock);
        SwapChainState* state = FindState(self);
        if (state && state->virtualized)
        {
            desc->Width = state->gameW;
            desc->Height = state->gameH;
        }
    }
    return hr;
}

SwapChainState& GetOrCreateState(IDXGISwapChain* swapChain)
{
    SwapChainState* state = FindState(swapChain);
    if (!state)
    {
        g_states.push_back(std::make_unique<SwapChainState>());
        state = g_states.back().get();
        state->swapChain = swapChain;
    }
    return *state;
}

// ResizeBuffers / ResizeBuffers1: resize, then hand the game new game buffers.
template <typename ResizeFn>
HRESULT ResizeAndVirtualize(IDXGISwapChain* self, UINT count, UINT w, UINT h, UINT flags, ID3D12CommandQueue* queue,
                            ResizeFn resize)
{
    LockGuard guard(g_stateLock);
    SwapChainState* state = FindState(self);
    if (state)
    {
        state->pass.ReleaseIntermediate();
        state->pass.Flush();
        state->pass12.ReleaseIntermediate();
        state->pass12.WaitIdle();
    }

    BypassScope bypass; // DXGI may call hooked methods internally while we hold the lock
    HRESULT hr = resize();
    if (FAILED(hr))
    {
        Log("ResizeBuffers(%u, %ux%u) failed: 0x%08lX", count, w, h, static_cast<unsigned long>(hr));
        return hr;
    }

    Virtualize(GetOrCreateState(self), self, flags, queue);
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_ResizeBuffers(IDXGISwapChain* self, UINT count, UINT w, UINT h, DXGI_FORMAT format,
                                             UINT flags)
{
    auto original = Original<PFN_ResizeBuffers>(self, kResizeBuffers);
    if (IsBypassed())
        return original(self, count, w, h, format, flags);
    return ResizeAndVirtualize(self, count, w, h, flags, nullptr,
                               [&] { return original(self, count, w, h, format, flags); });
}

HRESULT STDMETHODCALLTYPE Hook_ResizeBuffers1(IDXGISwapChain3* self, UINT count, UINT w, UINT h, DXGI_FORMAT format,
                                              UINT flags, const UINT* nodeMasks, IUnknown* const* queues)
{
    auto original = Original<PFN_ResizeBuffers1>(self, kResizeBuffers1);
    if (IsBypassed())
        return original(self, count, w, h, format, flags, nodeMasks, queues);

    ID3D12CommandQueue* queue = nullptr;
    if (queues && queues[0])
        queues[0]->QueryInterface(__uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue));
    HRESULT hr = ResizeAndVirtualize(self, count, w, h, flags, queue,
                                     [&] { return original(self, count, w, h, format, flags, nodeMasks, queues); });
    SafeRelease(queue);
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_ResizeTarget(IDXGISwapChain* self, const DXGI_MODE_DESC* mode)
{
    auto original = Original<PFN_ResizeTarget>(self, kResizeTarget);
    if (IsBypassed() || !mode || !mode->Width || !mode->Height)
        return original(self, mode);

    BOOL fullscreen = FALSE;
    IDXGIOutput* output = nullptr;
    if (FAILED(self->GetFullscreenState(&fullscreen, &output)) || !fullscreen || !output)
    {
        SafeRelease(output);

        // Borderless under Wine: the engine shrinks the window to the game resolution during a
        // reset and then stretches it back over the monitor. On macOS the shrunken window gets
        // pushed below the menu bar, and the round trip is what leaves the mouse drifting.
        // The window ends up exactly where it already is, so skip the detour.
        DXGI_SWAP_CHAIN_DESC desc = {};
        if (g_isWine && !fullscreen && SUCCEEDED(OrigGetDesc(self, &desc)) && CoversItsMonitor(desc.OutputWindow))
        {
            Log("Borderless window already covers the monitor; not shrinking it to %ux%u.", mode->Width,
                mode->Height);
            return S_OK;
        }
        return original(self, mode);
    }

    if (!GetSettings().enabled.load())
    {
        output->Release();
        return original(self, mode);
    }

    // Exclusive fullscreen: keep the monitor at its native mode and let FSR do the scaling instead
    // of switching the display to the lower game resolution.
    HRESULT hr;
    UINT nativeW = 0, nativeH = 0;
    if (GetDesktopMode(output, nativeW, nativeH) && mode->Width <= nativeW && mode->Height <= nativeH &&
        (mode->Width < nativeW || mode->Height < nativeH))
    {
        DXGI_MODE_DESC wanted = *mode;
        wanted.Width = nativeW;
        wanted.Height = nativeH;
        wanted.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED;
        wanted.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;

        DXGI_MODE_DESC closest = {};
        if (SUCCEEDED(output->FindClosestMatchingMode(&wanted, &closest, nullptr)) && closest.Width == nativeW &&
            closest.Height == nativeH)
            wanted = closest;
        else
            wanted.RefreshRate.Numerator = wanted.RefreshRate.Denominator = 0;

        Log("Exclusive fullscreen: keeping the display at %ux%u instead of switching to %ux%u.", nativeW, nativeH,
            mode->Width, mode->Height);
        hr = original(self, &wanted);
    }
    else
    {
        hr = original(self, mode);
    }

    output->Release();
    return hr;
}

// ---------------------------------------------------------------------------------------------
// Installation
// ---------------------------------------------------------------------------------------------

bool WriteVTableEntry(void** entry, void* value)
{
    DWORD oldProtect = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect))
        return false;
    *entry = value;
    VirtualProtect(entry, sizeof(void*), oldProtect, &oldProtect);
    return true;
}

// Returns true if the vtable is (now) hooked.
bool PatchSwapChainVTable(IDXGISwapChain* swapChain)
{
    LockGuard guard(g_patchLock);
    void** vtable = *reinterpret_cast<void***>(swapChain);
    const int count = g_vtableCount.load();
    for (int i = 0; i < count; ++i)
    {
        if (g_vtables[i].vtable == vtable)
            return true;
    }
    if (count == kMaxVTables)
        return false;

    // Only touch the IDXGISwapChain1/3 slots if this vtable really is an IDXGISwapChain1/3 vtable.
    auto implements = [swapChain](REFIID iid) {
        IUnknown* other = nullptr;
        if (FAILED(swapChain->QueryInterface(iid, reinterpret_cast<void**>(&other))))
            return false;
        const bool same = static_cast<void*>(other) == static_cast<void*>(swapChain);
        other->Release();
        return same;
    };
    const bool hasSwapChain1 = implements(__uuidof(IDXGISwapChain1));
    const bool hasSwapChain3 = hasSwapChain1 && implements(__uuidof(IDXGISwapChain3));

    struct HookEntry
    {
        Slot slot;
        void* hook;
        int minVersion; // 0 = IDXGISwapChain, 1 = IDXGISwapChain1, 3 = IDXGISwapChain3
    };
    const HookEntry hooks[] = {
        {kRelease, reinterpret_cast<void*>(&Hook_Release), 0},
        {kPresent, reinterpret_cast<void*>(&Hook_Present), 0},
        {kGetBuffer, reinterpret_cast<void*>(&Hook_GetBuffer), 0},
        {kGetDesc, reinterpret_cast<void*>(&Hook_GetDesc), 0},
        {kResizeBuffers, reinterpret_cast<void*>(&Hook_ResizeBuffers), 0},
        {kResizeTarget, reinterpret_cast<void*>(&Hook_ResizeTarget), 0},
        {kGetDesc1, reinterpret_cast<void*>(&Hook_GetDesc1), 1},
        {kPresent1, reinterpret_cast<void*>(&Hook_Present1), 1},
        {kGetCurrentBackBufferIndex, reinterpret_cast<void*>(&Hook_GetCurrentBackBufferIndex), 3},
        {kResizeBuffers1, reinterpret_cast<void*>(&Hook_ResizeBuffers1), 3},
    };
    const int version = hasSwapChain3 ? 3 : hasSwapChain1 ? 1 : 0;

    // Record the originals and publish the entry before patching, so a hook that fires on another
    // thread the moment it is written can always find its original.
    HookedVTable& entry = g_vtables[count];
    entry.vtable = vtable;
    for (const HookEntry& hook : hooks)
    {
        if (hook.minVersion <= version)
            entry.original[hook.slot] = vtable[hook.slot];
    }
    g_vtableCount.store(count + 1, std::memory_order_release);

    for (const HookEntry& hook : hooks)
    {
        if (entry.original[hook.slot] && !WriteVTableEntry(&vtable[hook.slot], hook.hook))
            Log("Failed to patch swapchain vtable slot %d.", static_cast<int>(hook.slot));
    }
    return true;
}

// A swapchain the game just created: virtualized right away, before the game asks for its buffers.
// D3D12: the device is the command queue. D3D11: the neXt-Ray DX11 renderer creates a new swapchain
// on a device reset instead of resizing it whenever the frame latency waitable object is in use
// (r4_swap_wait, windowed/borderless), so no ResizeBuffers ever follows.
void OnSwapChainCreated(IUnknown* device, IDXGISwapChain* swapChain)
{
    if (!swapChain)
        return;

    ID3D12CommandQueue* queue = nullptr;
    ID3D11Device* device11 = nullptr;
    if (FAILED(device->QueryInterface(__uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue))) &&
        FAILED(device->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device11))))
        return;
    SafeRelease(device11);

    if (!PatchSwapChainVTable(swapChain))
    {
        Log("Could not hook the new swapchain; FSR is not available.");
        SafeRelease(queue);
        return;
    }

    DXGI_SWAP_CHAIN_DESC desc = {};
    OrigGetDesc(swapChain, &desc);
    {
        LockGuard guard(g_stateLock);
        BypassScope bypass;
        Virtualize(GetOrCreateState(swapChain), swapChain, desc.Flags, queue);
    }
    SafeRelease(queue);
}

HRESULT STDMETHODCALLTYPE Hook_CreateSwapChain(IDXGIFactory* self, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc,
                                               IDXGISwapChain** swapChain)
{
    HRESULT hr = OriginalFactory<PFN_CreateSwapChain>(self, kCreateSwapChain)(self, device, desc, swapChain);
    if (SUCCEEDED(hr) && device && swapChain && !IsBypassed())
        OnSwapChainCreated(device, *swapChain);
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_CreateSwapChainForHwnd(IDXGIFactory2* self, IUnknown* device, HWND window,
                                                      const DXGI_SWAP_CHAIN_DESC1* desc,
                                                      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,
                                                      IDXGIOutput* output, IDXGISwapChain1** swapChain)
{
    HRESULT hr = OriginalFactory<PFN_CreateSwapChainForHwnd>(self, kCreateSwapChainForHwnd)(
        self, device, window, desc, fullscreen, output, swapChain);
    if (SUCCEEDED(hr) && device && swapChain && !IsBypassed())
        OnSwapChainCreated(device, *swapChain);
    return hr;
}

void PatchFactoryVTable(IUnknown* factory)
{
    LockGuard guard(g_patchLock);
    IDXGIFactory2* factory2 = nullptr;
    if (!factory || FAILED(factory->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory2))))
        return;
    void** vtable = *reinterpret_cast<void***>(factory2);
    factory2->Release();

    const int count = g_factoryVTableCount.load();
    for (int i = 0; i < count; ++i)
    {
        if (g_factoryVTables[i].vtable == vtable)
            return;
    }
    if (count == kMaxVTables)
        return;

    HookedFactoryVTable& entry = g_factoryVTables[count];
    entry.vtable = vtable;
    entry.original[kCreateSwapChain] = vtable[kCreateSwapChain];
    entry.original[kCreateSwapChainForHwnd] = vtable[kCreateSwapChainForHwnd];
    g_factoryVTableCount.store(count + 1, std::memory_order_release);

    if (!WriteVTableEntry(&vtable[kCreateSwapChain], reinterpret_cast<void*>(&Hook_CreateSwapChain)) ||
        !WriteVTableEntry(&vtable[kCreateSwapChainForHwnd], reinterpret_cast<void*>(&Hook_CreateSwapChainForHwnd)))
        Log("Failed to patch the DXGI factory vtable.");
}

// The D3D12 renderer creates a new swapchain on every device reset: hook the factory classes that
// can create it (the game's factory already exists, so patch the class through new instances).
void PatchFactories(IDXGIFactory* fromDevice)
{
    PatchFactoryVTable(fromDevice);
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (auto createFactory1 = GetProc<PFN_CreateFactory1>(dxgi, "CreateDXGIFactory1"))
    {
        IUnknown* factory = nullptr;
        if (SUCCEEDED(createFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
        {
            PatchFactoryVTable(factory);
            factory->Release();
        }
    }
}

HWND CreateDummyWindow()
{
    static const wchar_t* kClassName = L"AnomalyFsrDummyWindow";
    static bool registered = false;
    HINSTANCE instance = GetModuleHandleW(nullptr);
    if (!registered)
    {
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = instance;
        wc.lpszClassName = kClassName;
        RegisterClassExW(&wc);
        registered = true;
    }
    return CreateWindowExW(0, kClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, instance, nullptr);
}

// Creates throwaway swapchains (flip model like the modded exes, and the legacy blit model) to
// find DXGI's swapchain vtable(s).
bool PatchFromDummySwapChains()
{
    HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    auto createDevice = GetProc<PFN_CreateDevice>(d3d11, "D3D11CreateDevice");
    if (!createDevice)
    {
        Log("d3d11.dll is not available.");
        return false;
    }

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device* device = nullptr;
    HRESULT hr = createDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 3, D3D11_SDK_VERSION, &device,
                              nullptr, nullptr);
    if (FAILED(hr))
        hr = createDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 3, D3D11_SDK_VERSION, &device, nullptr,
                          nullptr);
    if (FAILED(hr))
    {
        Log("Could not create a temporary D3D11 device (0x%08lX).", static_cast<unsigned long>(hr));
        return false;
    }

    IDXGIDevice* dxgiDevice = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIFactory* factory = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))) &&
        SUCCEEDED(dxgiDevice->GetAdapter(&adapter)))
        adapter->GetParent(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&factory));
    SafeRelease(adapter);
    SafeRelease(dxgiDevice);

    if (factory)
    {
        IDXGIFactory2* factory2 = nullptr;
        if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory2))))
        {
            const DXGI_SWAP_EFFECT effects[] = {DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL};
            for (DXGI_SWAP_EFFECT effect : effects)
            {
                HWND window = CreateDummyWindow();
                DXGI_SWAP_CHAIN_DESC1 desc = {};
                desc.Width = 64;
                desc.Height = 64;
                desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                desc.SampleDesc.Count = 1;
                desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                desc.BufferCount = 2;
                desc.SwapEffect = effect;
                IDXGISwapChain1* swapChain = nullptr;
                hr = window ? factory2->CreateSwapChainForHwnd(device, window, &desc, nullptr, nullptr, &swapChain)
                            : E_FAIL;
                if (SUCCEEDED(hr))
                    PatchSwapChainVTable(swapChain);
                SafeRelease(swapChain);
                if (window)
                    DestroyWindow(window);
                if (SUCCEEDED(hr))
                    break;
            }
            factory2->Release();
        }

        HWND window = CreateDummyWindow();
        if (window)
        {
            DXGI_SWAP_CHAIN_DESC desc = {};
            desc.BufferDesc.Width = 64;
            desc.BufferDesc.Height = 64;
            desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            desc.BufferCount = 1;
            desc.OutputWindow = window;
            desc.Windowed = TRUE;
            desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            IDXGISwapChain* swapChain = nullptr;
            if (SUCCEEDED(factory->CreateSwapChain(device, &desc, &swapChain)))
                PatchSwapChainVTable(swapChain);
            SafeRelease(swapChain);
            DestroyWindow(window);
        }
        PatchFactories(factory);
        factory->Release();
    }

    device->Release();
    return g_vtableCount.load() > 0;
}

} // namespace

bool InstallHooks()
{
    LockGuard guard(g_installLock);
    if (g_vtableCount.load() > 0)
        return true;

    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    g_isWine = ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
    if (g_isWine)
        Log("Running under Wine: mouse input will be resynced after video resets.");

    if (!PatchFromDummySwapChains())
    {
        Log("Failed to hook DXGI; FSR is not available.");
        LockGuard stateGuard(g_stateLock);
        SetStatus(HookState::NotInstalled, "failed to hook DXGI");
        return false;
    }

    Log("Hooked %d DXGI swapchain vtable(s) and %d factory vtable(s).", g_vtableCount.load(),
        g_factoryVTableCount.load());
    LockGuard stateGuard(g_stateLock);
    SetStatus(HookState::WaitingForReset, "waiting for the game to reset its video device");
    return true;
}

HookState GetHookState()
{
    return static_cast<HookState>(g_hookState.load());
}

void GetStatusText(char* buffer, size_t size)
{
    LockGuard guard(g_stateLock);
    snprintf(buffer, size, "%s", g_status);
}

} // namespace afsr
