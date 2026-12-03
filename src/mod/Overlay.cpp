// The mod's own menu, drawn with Dear ImGui over the whole game window (every split-screen player's part), instead of
// a game form that needs a player in the world to show it. The game presents through DXGI on Direct3D 12: Present
// draws the menu into the back buffer just before the game's own Present, on the game's direct command queue (taken
// from ID3D12CommandQueue::ExecuteCommandLists). The menu takes no input from the window: the mod moves the selection.
#include "mod/Overlay.h"

#include <d3d12.h>
#include <dxgi1_4.h>

#include <atomic>
#include <mutex>
#include <vector>

#include "imgui.h"
#include "backends/imgui_impl_dx12.h"

#include <fmt/format.h>

namespace my_mod {
void noteText(std::string const& text); // the mod's log (MyMod.cpp)
void hookAddress(void* target, void* detour, void** original); // ll::memory::hook (its headers clash with d3d12.h)
}

namespace overlay {
namespace {
void note(std::string const& text) { my_mod::noteText(text); }

std::mutex               gLock; // the menu shown, set on the client thread and read on the render thread
bool                     gVisible = false;
std::string              gTitle;
std::vector<std::string> gItems;
int                      gSelected = 0;

void* gPresentOrig = nullptr, *gPresent1Orig = nullptr, *gResizeOrig = nullptr, *gResize1Orig = nullptr,
                    *gExecuteOrig = nullptr;
std::atomic<ID3D12CommandQueue*> gQueue{nullptr}; // the game's direct queue

struct Frame {
    ID3D12CommandAllocator*     allocator = nullptr;
    ID3D12Resource*             buffer    = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    uint64_t                    fence = 0;
};
bool                       gReady = false, gFailed = false;
ID3D12Device*              gDevice  = nullptr;
ID3D12DescriptorHeap*      gRtvHeap = nullptr;
ID3D12DescriptorHeap*      gSrvHeap = nullptr;
ID3D12GraphicsCommandList* gList    = nullptr;
ID3D12Fence*               gFence   = nullptr;
HANDLE                     gFenceEvent = nullptr;
uint64_t                   gFenceValue = 0;
std::vector<Frame>         gFrames;
UINT                       gSrvSize = 0, gSrvUsed = 0;
constexpr UINT             kSrvCount = 64;

void srvAlloc(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu) {
    UINT i = gSrvUsed < kSrvCount ? gSrvUsed++ : kSrvCount - 1; // shortcut: never freed, 64 textures are plenty for one font
    cpu->ptr = gSrvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * gSrvSize;
    gpu->ptr = gSrvHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i) * gSrvSize;
}
void srvFree(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_GPU_DESCRIPTOR_HANDLE) {}

void waitIdle() {
    auto queue = gQueue.load();
    if (!queue || !gFence) return;
    queue->Signal(gFence, ++gFenceValue);
    if (gFence->GetCompletedValue() < gFenceValue) {
        gFence->SetEventOnCompletion(gFenceValue, gFenceEvent);
        WaitForSingleObject(gFenceEvent, 1000);
    }
}

void releaseBuffers() {
    for (auto& f : gFrames)
        if (f.buffer) f.buffer->Release(), f.buffer = nullptr;
}

bool takeBuffers(IDXGISwapChain3* chain) {
    DXGI_SWAP_CHAIN_DESC desc{};
    chain->GetDesc(&desc);
    if (gFrames.size() != desc.BufferCount) return false; // buffer count changed: shortcut, the menu stops drawing
    auto rtv  = gRtvHeap->GetCPUDescriptorHandleForHeapStart();
    auto step = gDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (UINT i = 0; i < desc.BufferCount; ++i) {
        if (FAILED(chain->GetBuffer(i, IID_PPV_ARGS(&gFrames[i].buffer)))) return false;
        gFrames[i].rtv = {rtv.ptr + SIZE_T(i) * step};
        gDevice->CreateRenderTargetView(gFrames[i].buffer, nullptr, gFrames[i].rtv);
    }
    return true;
}

bool init(IDXGISwapChain3* chain) {
    auto queue = gQueue.load();
    if (!queue) return false; // no queue seen yet: try again next frame
    gFailed = true;           // until everything below worked
    if (FAILED(chain->GetDevice(IID_PPV_ARGS(&gDevice)))) return false;
    DXGI_SWAP_CHAIN_DESC desc{};
    chain->GetDesc(&desc);
    gFrames.resize(desc.BufferCount);
    D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, desc.BufferCount, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC srvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSrvCount, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(gDevice->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&gRtvHeap)))
        || FAILED(gDevice->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&gSrvHeap))))
        return false;
    gSrvSize = gDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (auto& f : gFrames)
        if (FAILED(gDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.allocator)))) return false;
    if (FAILED(gDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gFrames[0].allocator, nullptr, IID_PPV_ARGS(&gList))))
        return false;
    gList->Close();
    if (FAILED(gDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gFence)))) return false;
    gFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!takeBuffers(chain)) return false;

    ImGui::CreateContext();
    auto& io       = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ImGui_ImplDX12_InitInfo info;
    info.Device               = gDevice;
    info.CommandQueue         = queue;
    info.NumFramesInFlight    = int(desc.BufferCount);
    info.RTVFormat            = desc.BufferDesc.Format;
    info.SrvDescriptorHeap    = gSrvHeap;
    info.SrvDescriptorAllocFn = srvAlloc;
    info.SrvDescriptorFreeFn  = srvFree;
    if (!ImGui_ImplDX12_Init(&info)) return false;
    auto& style            = ImGui::GetStyle();
    style.WindowRounding   = 0;
    style.WindowBorderSize = 2;
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.11f, 0.11f, 0.12f, 0.94f);
    style.Colors[ImGuiCol_Border]   = ImVec4(0.05f, 0.05f, 0.05f, 1);
    note(fmt::format("overlay: ready ({} buffers, format {}, {}x{})", desc.BufferCount, int(desc.BufferDesc.Format),
                     desc.BufferDesc.Width, desc.BufferDesc.Height));
    gFailed = false;
    return gReady = true;
}

void drawMenu(float width, float height) {
    std::lock_guard lock(gLock);
    float           scale = height / 720.0f;
    ImGui::GetStyle().FontScaleMain = 1.6f * scale;
    ImGui::SetNextWindowPos(ImVec2(width / 2, height / 2), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(360 * scale, 0), ImVec2(width * 0.8f, height * 0.9f));
    ImGui::Begin("##splitscreen", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs
                     | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    ImGui::TextUnformatted(gTitle.c_str());
    ImGui::Separator();
    for (int i = 0; i < int(gItems.size()); ++i) {
        bool selected = i == gSelected;
        auto pos      = ImGui::GetCursorScreenPos();
        auto size     = ImGui::CalcTextSize(gItems[i].c_str());
        float rowWidth = ImGui::GetContentRegionAvail().x;
        auto  pad      = 6 * scale;
        ImGui::GetWindowDrawList()->AddRectFilled(
            pos,
            ImVec2(pos.x + std::max(rowWidth, size.x + 2 * pad), pos.y + size.y + 2 * pad),
            selected ? IM_COL32(60, 133, 39, 255) : IM_COL32(72, 72, 76, 255)
        );
        if (selected)
            ImGui::GetWindowDrawList()->AddRect(pos, ImVec2(pos.x + std::max(rowWidth, size.x + 2 * pad), pos.y + size.y + 2 * pad),
                                                IM_COL32(255, 255, 255, 255), 0, 0, 2 * scale);
        ImGui::SetCursorScreenPos(ImVec2(pos.x + pad, pos.y + pad));
        ImGui::TextUnformatted(gItems[i].c_str());
        ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + size.y + 2 * pad + 4 * scale));
    }
    ImGui::Dummy(ImVec2(0, 0));
    ImGui::End();
}

void render(IDXGISwapChain* chain0) {
    static std::atomic<int> calls{0};
    if (int n = ++calls; n == 1 || n == 600) note(fmt::format("overlay: present {} (queue {})", n, (void*)gQueue.load()));
    {
        std::lock_guard lock(gLock);
        if (!gVisible || gFailed) return;
    }
    IDXGISwapChain3* chain = nullptr;
    if (FAILED(chain0->QueryInterface(IID_PPV_ARGS(&chain)))) return;
    if (!gReady && !init(chain)) {
        static bool told = false;
        if (!told && gFailed) told = true, note("overlay: could not set up drawing");
        chain->Release();
        return;
    }
    if (gFrames.empty() || !gFrames[0].buffer) {
        if (!takeBuffers(chain)) {
            chain->Release();
            return;
        }
    }
    auto  index = chain->GetCurrentBackBufferIndex();
    auto& frame = gFrames[index % gFrames.size()];
    D3D12_RESOURCE_DESC bufferDesc = frame.buffer->GetDesc();
    chain->Release();

    if (gFence->GetCompletedValue() < frame.fence) {
        gFence->SetEventOnCompletion(frame.fence, gFenceEvent);
        WaitForSingleObject(gFenceEvent, 1000);
    }
    ImGui_ImplDX12_NewFrame();
    auto& io       = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(bufferDesc.Width), float(bufferDesc.Height));
    ImGui::NewFrame();
    drawMenu(io.DisplaySize.x, io.DisplaySize.y);
    ImGui::Render();

    frame.allocator->Reset();
    gList->Reset(frame.allocator, nullptr);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource   = frame.buffer;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    gList->ResourceBarrier(1, &barrier);
    gList->OMSetRenderTargets(1, &frame.rtv, FALSE, nullptr);
    gList->SetDescriptorHeaps(1, &gSrvHeap);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), gList);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    gList->ResourceBarrier(1, &barrier);
    gList->Close();
    ID3D12CommandList* lists[] = {gList};
    auto               queue   = gQueue.load();
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*)>(gExecuteOrig)(queue, 1, lists);
    queue->Signal(gFence, ++gFenceValue);
    frame.fence = gFenceValue;
}

HRESULT STDMETHODCALLTYPE presentDetour(IDXGISwapChain* self, UINT sync, UINT flags) {
    if (!(flags & DXGI_PRESENT_TEST)) render(self);
    return reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT)>(gPresentOrig)(self, sync, flags);
}
HRESULT STDMETHODCALLTYPE present1Detour(IDXGISwapChain1* self, UINT sync, UINT flags, DXGI_PRESENT_PARAMETERS const* params) {
    if (!(flags & DXGI_PRESENT_TEST)) render(self);
    return reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, DXGI_PRESENT_PARAMETERS const*)>(
        gPresent1Orig
    )(self, sync, flags, params);
}
HRESULT STDMETHODCALLTYPE resizeDetour(IDXGISwapChain* self, UINT count, UINT w, UINT h, DXGI_FORMAT format, UINT flags) {
    if (gReady) waitIdle(), releaseBuffers();
    return reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT)>(gResizeOrig)(
        self, count, w, h, format, flags
    );
}
HRESULT STDMETHODCALLTYPE resize1Detour(IDXGISwapChain3* self, UINT count, UINT w, UINT h, DXGI_FORMAT format, UINT flags,
                                        UINT const* mask, IUnknown* const* queues) {
    if (gReady) waitIdle(), releaseBuffers();
    return reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, UINT const*, IUnknown* const*)>(
        gResize1Orig
    )(self, count, w, h, format, flags, mask, queues);
}
void STDMETHODCALLTYPE executeDetour(ID3D12CommandQueue* self, UINT count, ID3D12CommandList* const* lists) {
    if (!gQueue.load() && self->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        self->AddRef();
        gQueue = self;
        note(fmt::format("overlay: the game's direct queue {}", (void*)self));
    }
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*)>(gExecuteOrig)(self, count, lists);
}

void hookAt(void* fn, void* detour, void** orig) { my_mod::hookAddress(fn, detour, orig); }
} // namespace

void install() {
    // a throwaway device, queue and swap chain on a hidden window, only to read the vtables
    HWND window = CreateWindowExW(0, L"STATIC", L"splitscreen overlay", WS_OVERLAPPED, 0, 0, 64, 64, nullptr, nullptr, nullptr, nullptr);
    ID3D12Device*       device  = nullptr;
    ID3D12CommandQueue* queue   = nullptr;
    IDXGIFactory2*      factory = nullptr;
    IDXGISwapChain1*    chain   = nullptr;
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    DXGI_SWAP_CHAIN_DESC1    chainDesc{};
    chainDesc.Width       = 64;
    chainDesc.Height      = 64;
    chainDesc.Format      = DXGI_FORMAT_R8G8B8A8_UNORM;
    chainDesc.SampleDesc  = {1, 0};
    chainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    chainDesc.BufferCount = 2;
    chainDesc.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    HRESULT step[4] = {E_FAIL, E_FAIL, E_FAIL, E_FAIL};
    if (window && SUCCEEDED(step[0] = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))
        && SUCCEEDED(step[1] = device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))
        && SUCCEEDED(step[2] = CreateDXGIFactory1(IID_PPV_ARGS(&factory)))
        && SUCCEEDED(step[3] = factory->CreateSwapChainForHwnd(queue, window, &chainDesc, nullptr, nullptr, &chain))) {
        auto chainVt = *reinterpret_cast<void***>(chain);
        auto queueVt = *reinterpret_cast<void***>(queue);
        hookAt(chainVt[8], reinterpret_cast<void*>(&presentDetour), &gPresentOrig);
        hookAt(chainVt[13], reinterpret_cast<void*>(&resizeDetour), &gResizeOrig);
        hookAt(chainVt[22], reinterpret_cast<void*>(&present1Detour), &gPresent1Orig);
        hookAt(chainVt[39], reinterpret_cast<void*>(&resize1Detour), &gResize1Orig);
        hookAt(queueVt[10], reinterpret_cast<void*>(&executeDetour), &gExecuteOrig);
        note("overlay: Direct3D 12 hooked");
    } else
        note(fmt::format("overlay: could not make the Direct3D 12 objects to hook (window {}, results {:X} {:X} {:X} {:X})",
                         (void*)window, uint32_t(step[0]), uint32_t(step[1]), uint32_t(step[2]), uint32_t(step[3])));
    if (chain) chain->Release();
    if (factory) factory->Release();
    if (queue) queue->Release();
    if (device) device->Release();
    if (window) DestroyWindow(window);
}

void show(std::string title, std::vector<std::string> items, int selected) {
    std::lock_guard lock(gLock);
    gTitle    = std::move(title);
    gItems    = std::move(items);
    gSelected = selected;
    gVisible  = true;
}

void hide() {
    std::lock_guard lock(gLock);
    gVisible = false;
}

bool visible() {
    std::lock_guard lock(gLock);
    return gVisible;
}
} // namespace overlay
