// The mod's own menu, drawn with Dear ImGui over the whole game window (every split-screen player's part), instead of
// a game form that needs a player in the world to show it. The game presents through DXGI, on Direct3D 12 or (some PCs)
// on 11: Present draws the menu into the back buffer just before the game's own Present, on 12 with the game's direct
// command queue (taken from ID3D12CommandQueue::ExecuteCommandLists), on 11 with the immediate context (render11).
// It looks like the game's Ore UI: its buttons and tabs are drawn texel by texel from the game's own Ore UI images
// (data/gui/dist/hbui), in the game's own fonts. Only one controller moves it.
#include "mod/Overlay.h"
#include "mod/Pads.h"

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wincodec.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cfloat>
#include <filesystem>
#include <map>
#include <mutex>
#include <vector>

#include "imgui.h"
#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_dx12.h"

#include <fmt/format.h>

namespace my_mod {
void noteText(std::string const& text); // the mod's log (MyMod.cpp)
void hookAddress(void* target, void* detour, void** original); // ll::memory::hook (its headers clash with d3d12.h)
}

namespace overlay {
namespace {
void note(std::string const& text) { my_mod::noteText(text); }

std::mutex gLock; // the menus, set from the controllers' thread and read on the render thread
struct Open {
    Menu menu;
    Pick pick;
    int  focus = -1, number = 0, screen = 0; // screen: the screen picker's choice shown
    bool focusSquare = false;
    uint16_t vid = 0; // the controller's vendor: its buttons' pictures
};

// The game's own button pictures for the controller that moves the menu: PlayStation (Sony), Switch (Nintendo), else Xbox.
// shortcut: on a Nintendo pad GameInput's A is the bottom button, labelled B there (and B is A); unconfirmed by the user
struct Glyphs {
    char const *select, *back, *left, *right, *x;
};
Glyphs glyphsFor(uint16_t vid) {
    constexpr char const* dir = "data/gui/dist/hbui/assets/";
    static std::string    ps[] = {std::string(dir) + "A-464996f33f5e41cea99e.png", std::string(dir) + "B-6156614a8133471b5f6e.png",
                                  std::string(dir) + "LB-61b18ff6732def7f9dc4.png", std::string(dir) + "RB-dd7a6fe3b2ca8484959a.png", std::string(dir) + "X-586b8c9f27cb107ea2ab.png"}; // X: the square
    static std::string    ns[] = {std::string(dir) + "B-0ed99dcc7c88ed3000db.png", std::string(dir) + "A-4cccefbe0659f849ce10.png",
                                  std::string(dir) + "LB-b6505e38b7cf7e9e85f9.png", std::string(dir) + "RB-e61d8fc0f14cc3902b60.png", std::string(dir) + "X-8711924a65daa4aa84e9.png"};
    static std::string    xb[] = {std::string(dir) + "A-92ab2862d0941be634a3.png", std::string(dir) + "B-d658c2c4557e0c9b48ed.png",
                                  std::string(dir) + "LB-5e69748ac5a8affd5f8d.png", std::string(dir) + "RB-696e802ed4fd417759a3.png", std::string(dir) + "X-6d6daa1e61a861020204.png"};
    auto& g = vid == 0x054C ? ps : vid == 0x057E ? ns : xb;
    return {g[0].c_str(), g[1].c_str(), g[2].c_str(), g[3].c_str(), g[4].c_str()};
}
std::map<int, Open> gOpen; // controller -> its menu (each controller has its own)
int                 gSerial = 0;
std::wstring gShotPath; // a screenshot of the next frame goes here (then cleared)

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

void loadFonts();
void startImGui() {
    ImGui::CreateContext();
    auto& io       = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
}
void watchViewports(ID3D12GraphicsCommandList* list); // research, below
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
    watchViewports(gList);
    gList->Close();
    if (FAILED(gDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gFence)))) return false;
    gFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!takeBuffers(chain)) return false;

    startImGui();
    ImGui_ImplDX12_InitInfo info;
    info.Device               = gDevice;
    info.CommandQueue         = queue;
    info.NumFramesInFlight    = int(desc.BufferCount);
    info.RTVFormat            = desc.BufferDesc.Format;
    info.SrvDescriptorHeap    = gSrvHeap;
    info.SrvDescriptorAllocFn = srvAlloc;
    info.SrvDescriptorFreeFn  = srvFree;
    if (!ImGui_ImplDX12_Init(&info)) return false;
    loadFonts();
    note(fmt::format("overlay: ready ({} buffers, format {}, {}x{})", desc.BufferCount, int(desc.BufferDesc.Format),
                     desc.BufferDesc.Width, desc.BufferDesc.Height));
    gFailed = false;
    return gReady = true;
}

// ---- The Ore UI look ----
// Images are kept as pixels and drawn as one rectangle per texel run: sharp at any size, no textures to upload.
struct Image {
    int                   w = 0, h = 0;
    std::vector<uint32_t> rgba; // R in the low byte (as ImU32)
};
Image const& image(std::string const& path) {
    static std::map<std::string, Image> cache; // render thread only
    if (auto it = cache.find(path); it != cache.end()) return it->second;
    Image&                 img     = cache[path];
    IWICImagingFactory*    factory = nullptr;
    IWICBitmapDecoder*     decoder = nullptr;
    IWICBitmapFrameDecode* frame   = nullptr;
    IWICFormatConverter*   convert = nullptr;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::wstring wide(path.begin(), path.end());
    UINT         w = 0, h = 0;
    if (!path.empty() && SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))
        && SUCCEEDED(factory->CreateDecoderFromFilename(wide.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))
        && SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(factory->CreateFormatConverter(&convert))
        && SUCCEEDED(convert->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))
        && SUCCEEDED(convert->GetSize(&w, &h))) {
        img.rgba.resize(size_t(w) * h);
        if (SUCCEEDED(convert->CopyPixels(nullptr, w * 4, UINT(img.rgba.size() * 4), reinterpret_cast<BYTE*>(img.rgba.data()))))
            img.w = int(w), img.h = int(h);
        else img.rgba.clear();
    }
    if (!img.w && !path.empty()) note(fmt::format("overlay: picture {} not found", path));
    // Ore UI pictures are pixel art scaled up (each pixel a k x k block): kept at one value per real pixel, so every
    // picture's pixels are the menu's own size
    for (int k = 8; k >= 2 && img.w; --k) {
        if (img.w % k || img.h % k || std::max(img.w, img.h) / k < 12) continue; // icons keep at least 12 pixels
        bool blocks = true;
        for (int y = 0; y < img.h && blocks; ++y)
            for (int x = 0; x < img.w && blocks; ++x)
                blocks = img.rgba[size_t(y) * img.w + x] == img.rgba[size_t(y / k * k) * img.w + x / k * k];
        if (!blocks) continue;
        Image reduced{img.w / k, img.h / k, {}};
        for (int y = 0; y < reduced.h; ++y)
            for (int x = 0; x < reduced.w; ++x) reduced.rgba.push_back(img.rgba[size_t(y * k) * img.w + x * k]);
        img = std::move(reduced);
        break;
    }
    for (IUnknown* u : std::initializer_list<IUnknown*>{convert, frame, decoder, factory})
        if (u) u->Release();
    return img;
}

// The game's Ore UI images have a hash in their names (e.g. pressable_elevated_primary_default-7a6e2e....png).
std::string oreAsset(std::string const& name) {
    static std::map<std::string, std::string> found;
    if (auto it = found.find(name); it != found.end()) return it->second;
    std::error_code ec;
    for (auto& e : std::filesystem::directory_iterator("data/gui/dist/hbui/assets", ec)) {
        auto file = e.path().filename().string();
        if (file.size() == name.size() + 25 && file.starts_with(name + "-") && file.ends_with(".png"))
            return found[name] = e.path().string();
    }
    return found[name] = "";
}

// A rectangle in screen pixels, from a texel grid: columns/rows [x0, x1) of image `img`, each texel `s` pixels.
void texels(ImDrawList* dl, Image const& img, float const* xs, float const* ys, uint32_t tint = 0) {
    auto tinted = [tint](uint32_t c) { // ImU32 is ABGR; tint is 0xRRGGBB
        if (!tint) return c;
        auto ch = [&](int shift, int tintShift) { return ((c >> shift & 255) * (tint >> tintShift & 255) / 255) << shift; };
        return (c & 0xFF000000) | ch(0, 16) | ch(8, 8) | ch(16, 0);
    };
    for (int y = 0; y < img.h; ++y)
        for (int x = 0; x < img.w;) {
            uint32_t c   = img.rgba[size_t(y) * img.w + x];
            int      end = x + 1;
            while (end < img.w && img.rgba[size_t(y) * img.w + end] == c) ++end;
            if (c >> 24) dl->AddRectFilled(ImVec2(xs[x], ys[y]), ImVec2(xs[end], ys[y + 1]), tinted(c));
            x = end;
        }
}
float gT = 2; // screen pixels per menu pixel, this frame
// centred in a size x size square, one picture pixel a menu pixel (fewer screen pixels only if it would not fit)
void picture(ImDrawList* dl, std::string const& path, ImVec2 at, float size, uint32_t tint = 0) {
    auto& img = image(path);
    if (!img.w) return;
    float s = std::min(gT, size / float(std::max(img.w, img.h)));
    if (s >= 1) s = std::floor(s);
    std::vector<float> xs(img.w + 1), ys(img.h + 1);
    for (int i = 0; i <= img.w; ++i) xs[i] = std::round(at.x + (size - img.w * s) / 2 + i * s);
    for (int i = 0; i <= img.h; ++i) ys[i] = std::round(at.y + (size - img.h * s) / 2 + i * s);
    texels(dl, img, xs.data(), ys.data(), tint);
}
// A nine-slice image stretched over [a, b] (its centre texel row and column stretch), each texel `s` pixels; its
// top slice is as wide as the side ones and the bottom one takes the rest (the Ore UI images' shadow).
void nine(ImDrawList* dl, std::string const& path, ImVec2 a, ImVec2 b, float s) {
    auto& img = image(path);
    if (!img.w) return dl->AddRectFilled(a, b, IM_COL32(72, 73, 74, 255));
    int   side = (img.w - 1) / 2, top = side; // the bottom slice: the rest
    std::vector<float> xs(img.w + 1), ys(img.h + 1);
    for (int i = 0; i <= img.w; ++i) xs[i] = i <= side ? a.x + i * s : b.x - (img.w - i) * s;
    for (int i = 0; i <= img.h; ++i) ys[i] = i <= top ? a.y + i * s : b.y - (img.h - i) * s;
    texels(dl, img, xs.data(), ys.data());
}
// An Ore UI button: kind "neutral", "secondary", "primary" or "destructive"; focused ones get the white frame around.
void button(ImDrawList* dl, char const* kind, bool focused, ImVec2 a, ImVec2 b, float t) {
    if (focused) nine(dl, oreAsset(fmt::format("pressable_elevated_{}_focused", kind)), ImVec2(a.x - t, a.y - t), ImVec2(b.x + t, b.y + t), t);
    else nine(dl, oreAsset(fmt::format("pressable_elevated_{}_default", kind)), a, b, t);
}

ImFont* gFont  = nullptr; // Minecraft Seven, the Ore UI's own
ImFont* gTitle = nullptr; // Minecraft Ten, its headings
ImU32   rgb(uint32_t c, int alpha = 255) { return IM_COL32((c >> 16) & 255, (c >> 8) & 255, c & 255, alpha); }
ImVec2  measure(ImFont* f, float size, std::string const& text) { return f->CalcTextSizeA(size, FLT_MAX, 0, text.c_str()); }
void    text(ImDrawList* dl, ImFont* f, float size, ImVec2 at, uint32_t color, std::string const& s) {
    dl->AddText(f, size, ImVec2(std::round(at.x), std::round(at.y)), rgb(color), s.c_str());
}

void loadFonts() {
    auto&       io = ImGui::GetIO();
    std::string seven, ten;
    std::error_code ec;
    for (auto& e : std::filesystem::directory_iterator("data/gui/dist/hbui/fonts", ec)) {
        auto file = e.path().filename().string();
        if (file.starts_with("Minecraft-Seven-") && !file.starts_with("Minecraft-Seven-Pixel")) seven = e.path().string();
        if (file.starts_with("Minecraft-Ten-")) ten = e.path().string();
    }
    ImFontConfig cfg;
    cfg.OversampleH = cfg.OversampleV = 1;
    cfg.PixelSnapH                    = true;
    auto add = [&](std::string const& path) -> ImFont* {
        ImFont* f = path.empty() ? nullptr : io.Fonts->AddFontFromFileTTF(path.c_str(), 0, &cfg);
        if (!f) f = io.Fonts->AddFontDefault();
        ImFontConfig merge;
        merge.MergeMode = true; // letters the Minecraft fonts lack (Greek, Cyrillic...) come from Segoe UI
        io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 0, &merge);
        return f;
    };
    gFont  = add(seven);
    gTitle = add(ten);
    note(fmt::format("overlay: fonts '{}' and '{}'", seven, ten));
}

constexpr uint32_t kOutline = 0x1E1E1F, kDark = 0x313233, kPanel = 0x48494A, kMuted = 0xB1B2B5, kLight = 0xD0D1D4;
int rowHeight(Row::Kind k) { // in texels
    switch (k) {
    case Row::Kind::Header: return 12;
    case Row::Kind::Player: return 22;
    default: return 20;
    }
}

// A screen picker: the window as a rectangle, split into the players' parts; each part shows its player's marker and
// number, the picking player's part is green. The d-pad shows another choice, A takes it.
void drawScreens(Open const& open, float windowW, float windowH) {
    auto const& m   = open.menu;
    auto const& boxes = m.screens[std::clamp(open.screen, 0, int(m.screens.size()) - 1)];
    float X = std::round(m.area[0] * windowW), Y = std::round(m.area[1] * windowH);
    float W = std::round(m.area[2] * windowW), H = std::round(m.area[3] * windowH);
    constexpr int kWidth = 210, kPad = 8, kTitle = 24, kFooter = 18;
    int   inner   = kWidth - 2 * kPad;
    int   screenH = int(std::round(inner * windowH / std::max(windowW, 1.f))); // the window's shape
    int   heightT = kTitle + kPad + screenH + kPad + kFooter;
    float fit = std::min(H * 0.94f / heightT, W * 0.96f / kWidth);
    float t   = std::min(std::max(1.f, std::round(m.scale)), fit);
    gT        = t;
    float pw = kWidth * t, ph = heightT * t;
    float x0 = X + std::round((W - pw) / 2), y0 = Y + std::round((H - ph) / 2);
    auto  dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(ImVec2(X, Y), ImVec2(X + W, Y + H), IM_COL32(0, 0, 0, 150));
    dl->AddRectFilled(ImVec2(x0 - 2 * t, y0 - 2 * t), ImVec2(x0 + pw + 2 * t, y0 + ph + 2 * t), rgb(kOutline));
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + pw, y0 + ph), rgb(kDark));
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + pw, y0 + kTitle * t), rgb(kPanel));
    dl->AddRectFilled(ImVec2(x0, y0 + kTitle * t - t), ImVec2(x0 + pw, y0 + kTitle * t), rgb(kOutline));
    float titleSize = 12 * t;
    auto  ts        = measure(gTitle, titleSize, m.title);
    text(dl, gTitle, titleSize, ImVec2(x0 + (pw - ts.x) / 2, y0 + (kTitle * t - t - ts.y) / 2), 0xFFFFFF, m.title);
    // the window, and each player's part in it (a dark line between parts)
    float sx = x0 + kPad * t, sy = y0 + (kTitle + kPad) * t, sw = inner * t, sh = screenH * t;
    dl->AddRectFilled(ImVec2(sx - t, sy - t), ImVec2(sx + sw + t, sy + sh + t), rgb(kOutline));
    dl->AddRectFilled(ImVec2(sx, sy), ImVec2(sx + sw, sy + sh), rgb(0x000000)); // a part nobody has stays black
    for (auto const& box : boxes) {
        ImVec2 a(std::round(sx + box.x * sw), std::round(sy + box.y * sh)), b(std::round(sx + (box.x + box.w) * sw), std::round(sy + (box.y + box.h) * sh));
        dl->AddRectFilled(a, b, rgb(kOutline));
        dl->AddRectFilled(ImVec2(a.x + t, a.y + t), ImVec2(b.x - t, b.y - t), rgb(box.you ? 0x3C8527 : 0x6D6D6E));
        if (box.you) dl->AddRect(ImVec2(a.x + 2 * t, a.y + 2 * t), ImVec2(b.x - 2 * t, b.y - 2 * t), rgb(0xFFFFFF), 0, 0, t);
        float numSize = 16 * t, icon = 14 * t;
        auto  label   = std::to_string(box.number);
        auto  ls      = measure(gTitle, numSize, label);
        float total = (box.icon.empty() ? 0 : icon + 3 * t) + ls.x;
        float cx = (a.x + b.x - total) / 2, cy = (a.y + b.y) / 2;
        if (!box.icon.empty()) {
            picture(dl, box.icon, ImVec2(std::round(cx), std::round(cy - icon / 2)), icon, box.iconTint);
            cx += icon + 3 * t;
        }
        text(dl, gTitle, numSize, ImVec2(std::round(cx), std::round(cy - ls.y / 2)), 0xFFFFFF, label);
    }
    float tagSize = 7 * t, glyph = 10 * t, fy = y0 + ph - kFooter * t + (kFooter * t - glyph) / 2;
    float fx    = x0 + pw - kPad * t;
    auto  hint  = [&](char const* path, std::string const& label) {
        auto sz = measure(gFont, tagSize, label);
        fx -= sz.x;
        text(dl, gFont, tagSize, ImVec2(fx, fy + (glyph - sz.y) / 2), kLight, label);
        fx -= glyph + 2 * t;
        picture(dl, path, ImVec2(fx, fy), glyph);
        fx -= 6 * t;
    };
    dl->AddRectFilled(ImVec2(x0, y0 + ph - kFooter * t), ImVec2(x0 + pw, y0 + ph - kFooter * t + t), rgb(kOutline));
    hint(glyphsFor(open.vid).back, "Back");
    hint(glyphsFor(open.vid).select, "Select");
    if (m.otherScreen >= 0 && !m.xLabel.empty()) hint(glyphsFor(open.vid).x, m.xLabel);
}

// `column` of `columns`: menus over the whole window (controllers joining) stand side by side
void drawMenu(Open const& open, float windowW, float windowH, int column, int columns) {
    if (!open.menu.screens.empty()) return drawScreens(open, windowW, windowH);
    Menu m           = open.menu;
    int  focus       = open.focus;
    bool focusSquare = open.focusSquare;
    if (m.tabs.empty()) return;
    if (columns > 1) m.area[0] = float(column) / float(columns), m.area[2] = 1.f / float(columns);
    // the part of the window it belongs to (one player's, or all of it)
    float X = std::round(m.area[0] * windowW), Y = std::round(m.area[1] * windowH);
    float W = std::round(m.area[2] * windowW), H = std::round(m.area[3] * windowH);
    // sizes in texels; the panel is as tall as its tallest tab, so switching tabs does not move it
    constexpr int kWidth = 210, kPad = 8, kGap = 4, kTitle = 24, kTabs = 22, kFooter = 18;
    int           content = 0;
    for (auto& tab : m.tabs) {
        int h = 0;
        for (auto& row : tab.rows) h += rowHeight(row.kind) + kGap;
        content = std::max(content, h);
    }
    int   heightT = kTitle + (m.tabs.size() > 1 ? kTabs : 0) + kPad + content + kFooter;
    // the game's interface size for the whole window, smaller (just enough) only when its player's part cannot fit it
    float fit = std::min(H * 0.94f / heightT, W * 0.96f / kWidth);
    float t   = std::min(std::max(1.f, std::round(m.scale)), fit);
    gT        = t;
    float pw = kWidth * t, ph = heightT * t;
    float x0 = X + std::round((W - pw) / 2), y0 = Y + std::round((H - ph) / 2);
    float body = 8 * t, tagSize = 7 * t;
    auto  dl   = ImGui::GetForegroundDrawList();

    dl->AddRectFilled(ImVec2(X, Y), ImVec2(X + W, Y + H), IM_COL32(0, 0, 0, 150));
    dl->AddRectFilled(ImVec2(x0 - 2 * t, y0 - 2 * t), ImVec2(x0 + pw + 2 * t, y0 + ph + 2 * t), rgb(kOutline));
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + pw, y0 + ph), rgb(kDark));
    // title
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + pw, y0 + kTitle * t), rgb(kPanel));
    dl->AddRectFilled(ImVec2(x0, y0 + kTitle * t - t), ImVec2(x0 + pw, y0 + kTitle * t), rgb(kOutline));
    float titleSize = 12 * t;
    auto  ts        = measure(gTitle, titleSize, m.title);
    text(dl, gTitle, titleSize, ImVec2(x0 + (pw - ts.x) / 2, y0 + (kTitle * t - t - ts.y) / 2), 0xFFFFFF, m.title);
    if (m.closesAt) { // seconds left, in a dark box at the title's right
        auto left  = (m.closesAt - std::chrono::steady_clock::now().time_since_epoch().count()) / 1'000'000'000.0;
        auto label = fmt::format("{}", std::max(0, int(std::ceil(left))));
        auto ls    = measure(gTitle, titleSize, label);
        float box  = kTitle * t - 7 * t;
        ImVec2 a(x0 + pw - 4 * t - box, y0 + 3 * t), b(x0 + pw - 4 * t, y0 + 3 * t + box);
        dl->AddRectFilled(a, b, rgb(kOutline));
        dl->AddRectFilled(ImVec2(a.x + t, a.y + t), ImVec2(b.x - t, b.y - t), rgb(kDark));
        text(dl, gTitle, titleSize, ImVec2((a.x + b.x - ls.x) / 2, (a.y + b.y - ls.y) / 2), left <= 3 ? 0xFF8080 : 0xFFFFFF, label);
    }
    float y = y0 + kTitle * t;
    // tabs, LB / RB on either side
    if (m.tabs.size() > 1) {
        float glyph = 12 * t, gy = y + kPad * t / 2 + (kTabs - 4) * t / 2 - glyph / 2 + t;
        picture(dl, glyphsFor(open.vid).left, ImVec2(x0 + kPad * t / 2, gy), glyph);
        picture(dl, glyphsFor(open.vid).right, ImVec2(x0 + pw - kPad * t / 2 - glyph, gy), glyph);
        float left = x0 + kPad * t / 2 + glyph + 2 * t, right = x0 + pw - kPad * t / 2 - glyph - 2 * t;
        float each = (right - left) / float(m.tabs.size());
        for (int i = 0; i < int(m.tabs.size()); ++i) {
            ImVec2 a(std::round(left + i * each), y + kPad * t / 2), b(std::round(left + (i + 1) * each), y + kPad * t / 2 + (kTabs - 4) * t);
            bool   chosen = i == m.tab;
            nine(dl, oreAsset(chosen ? "tabBar_neutral_pressed" : "tabBar_neutral_default"), a, b, t);
            auto sz = measure(gFont, body, m.tabs[i].name);
            float lift = chosen ? 0 : t; // the raised tab's face sits above its shadow
            text(dl, gFont, body, ImVec2((a.x + b.x - sz.x) / 2, (a.y + b.y - sz.y) / 2 - lift), chosen ? 0xFFFFFF : kLight, m.tabs[i].name);
        }
        y += kTabs * t;
    }
    y += kPad * t / 2;
    float left = x0 + kPad * t, right = x0 + pw - kPad * t;
    auto& rows = m.tabs[m.tab].rows;
    for (int i = 0; i < int(rows.size()); ++i) {
        auto&  row = rows[i];
        float  h   = rowHeight(row.kind) * t;
        bool   foc = i == focus;
        ImVec2 a(left, y), b(right, y + h);
        float  face = (a.y + b.y) / 2 - 1.5f * t; // the middle of a raised button's face
        switch (row.kind) {
        case Row::Kind::Header: {
            auto sz = measure(gFont, body, row.text);
            text(dl, gFont, body, ImVec2(left, b.y - sz.y - t), kMuted, row.text);
            break;
        }
        case Row::Kind::Radio: {
            button(dl, "neutral", foc, a, b, t);
            float  d = 5 * t;
            ImVec2 c(a.x + 4 * t + d, face);
            dl->AddQuadFilled(ImVec2(c.x, c.y - d), ImVec2(c.x + d, c.y), ImVec2(c.x, c.y + d), ImVec2(c.x - d, c.y), rgb(kOutline));
            float e = d - 1.5f * t;
            dl->AddQuadFilled(ImVec2(c.x, c.y - e), ImVec2(c.x + e, c.y), ImVec2(c.x, c.y + e), ImVec2(c.x - e, c.y), rgb(row.on ? 0x3C8527 : 0x6D6D6E));
            if (row.on) {
                float f = e - 2 * t;
                dl->AddQuadFilled(ImVec2(c.x, c.y - f), ImVec2(c.x + f, c.y), ImVec2(c.x, c.y + f), ImVec2(c.x - f, c.y), rgb(0xFFFFFF));
            }
            auto sz = measure(gFont, body, row.text);
            text(dl, gFont, body, ImVec2(c.x + d + 4 * t, face - sz.y / 2), 0xFFFFFF, row.text);
            break;
        }
        case Row::Kind::Button:
        case Row::Kind::Primary: {
            button(dl, row.kind == Row::Kind::Primary ? "primary" : "neutral", foc, a, b, t);
            auto sz = measure(gFont, body, row.text);
            text(dl, gFont, body, ImVec2((a.x + b.x - sz.x) / 2, face - sz.y / 2), 0xFFFFFF, row.text);
            break;
        }
        case Row::Kind::Stepper: { // the text and value on a panel, then - and + squares side by side (focusSquare: +)
            ImVec2 plus(b.x - h, a.y), minus(plus.x - 3 * t - h, a.y);
            button(dl, "neutral", foc && !focusSquare, minus, ImVec2(minus.x + h, b.y), t);
            button(dl, "neutral", foc && focusSquare, plus, b, t);
            for (auto [at, sign] : {std::pair{minus, "-"}, std::pair{plus, "+"}}) {
                auto ss = measure(gFont, body, sign);
                text(dl, gFont, body, ImVec2(at.x + (h - ss.x) / 2, face - ss.y / 2), 0xFFFFFF, sign);
            }
            ImVec2 pb(minus.x - 3 * t, b.y);
            nine(dl, oreAsset("pressable_secondary_pressed"), ImVec2(a.x, a.y + 2 * t), pb, t);
            float mid = (a.y + 2 * t + b.y) / 2;
            auto  sz  = measure(gFont, body, row.text);
            text(dl, gFont, body, ImVec2(a.x + 4 * t, mid - sz.y / 2), kOutline, row.text);
            auto vs = measure(gFont, body, row.tag);
            text(dl, gFont, body, ImVec2(pb.x - 4 * t - vs.x, mid - vs.y / 2), kOutline, row.tag);
            break;
        }
        case Row::Kind::Player: {
            if (!row.square.empty()) {
                ImVec2 sa(b.x - h, a.y);
                button(dl, "destructive", foc && focusSquare, sa, b, t);
                picture(dl, row.square, ImVec2(sa.x + 4 * t, a.y + 3 * t), h - 8 * t);
                b.x -= h + 3 * t;
            }
            if (row.you) { // the player this controller plays: a button held down (no shadow, its face lower)
                a.y += 2 * t;
                if (foc && !focusSquare) dl->AddRectFilled(ImVec2(a.x - t, a.y - t), ImVec2(b.x + t, b.y + t), rgb(0xFFFFFF));
                nine(dl, oreAsset("pressable_secondary_pressed"), a, b, t);
                face = (a.y + b.y) / 2;
            } else button(dl, "secondary", foc && !focusSquare, a, b, t);
            float x = a.x + 4 * t;
            if (!row.icon.empty()) {
                picture(dl, row.icon, ImVec2(x, face - 6 * t), 12 * t, row.iconTint);
                x += 15 * t;
            }
            auto sz = measure(gFont, body, row.text);
            text(dl, gFont, body, ImVec2(x, face - sz.y / 2), kOutline, row.text);
            float tagRight = b.x - 4 * t;
            auto  tag      = [&](std::string const& label, uint32_t fill) {
                auto  ls = measure(gFont, tagSize, label);
                float w = ls.x + 6 * t, th = ls.y + 2 * t;
                ImVec2 ta(tagRight - w, face - th / 2), tb(tagRight, face + th / 2);
                dl->AddRectFilled(ta, tb, rgb(kOutline));
                dl->AddRectFilled(ImVec2(ta.x + t, ta.y + t), ImVec2(tb.x - t, tb.y - t), rgb(fill));
                bool dark = ((fill >> 16 & 255) + (fill >> 8 & 255) + (fill & 255)) < 200;
                text(dl, gFont, tagSize, ImVec2(ta.x + 3 * t, ta.y + t), dark ? 0xFFFFFF : kOutline, label);
                tagRight = ta.x - 3 * t;
            };
            if (!row.tag.empty()) tag(row.tag, row.tagColor);
            break;
        }
        }
        y += h + kGap * t;
    }
    // what the buttons do
    float glyph = 10 * t, fy = y0 + ph - kFooter * t + (kFooter * t - glyph) / 2;
    float fx    = x0 + pw - kPad * t;
    auto  hint  = [&](char const* path, std::string const& label) {
        auto sz = measure(gFont, tagSize, label);
        fx -= sz.x;
        text(dl, gFont, tagSize, ImVec2(fx, fy + (glyph - sz.y) / 2), kLight, label);
        fx -= glyph + 2 * t;
        picture(dl, path, ImVec2(fx, fy), glyph);
        fx -= 6 * t;
    };
    dl->AddRectFilled(ImVec2(x0, y0 + ph - kFooter * t), ImVec2(x0 + pw, y0 + ph - kFooter * t + t), rgb(kOutline));
    hint(glyphsFor(open.vid).back, "Back");
    hint(glyphsFor(open.vid).select, "Select");
}

// The frame as the player sees it (menu included), as a PNG: a readback copy of the back buffer.
void savePng(std::wstring const& path, uint8_t* pixels, UINT width, UINT height, UINT pitch) {
    // the game leaves alpha at 0; WIC's PNG encoder takes BGRA (it quietly changes an RGBA format to that)
    for (UINT y = 0; y < height; ++y)
        for (UINT x = 0; x < width; ++x) {
            auto px = pixels + y * pitch + x * 4;
            std::swap(px[0], px[2]);
            px[3] = 255;
        }
    IWICImagingFactory*    factory = nullptr;
    IWICStream*            stream  = nullptr;
    IWICBitmapEncoder*     encoder = nullptr;
    IWICBitmapFrameEncode* frame   = nullptr;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))
           && SUCCEEDED(factory->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))
           && SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))
           && SUCCEEDED(encoder->Initialize(stream, WICBitmapEncoderNoCache)) && SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr))
           && SUCCEEDED(frame->Initialize(nullptr)) && SUCCEEDED(frame->SetSize(width, height))
           && SUCCEEDED(frame->SetPixelFormat(&format)) && SUCCEEDED(frame->WritePixels(height, pitch, pitch * height, pixels))
           && SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
    for (IUnknown* u : std::initializer_list<IUnknown*>{frame, encoder, stream, factory})
        if (u) u->Release();
    note(fmt::format("overlay: screenshot {} ({}x{}){}", std::string(path.begin(), path.end()), width, height, ok ? "" : " FAILED"));
}

// Research (Vibrant Visuals in split screen): the viewports the game's command lists set, counted per 5 seconds
std::mutex                                  gVpLock;
std::map<std::array<int, 4>, int>          gViewports;
using SetViewports = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_VIEWPORT const*);
SetViewports gSetViewports = nullptr;
void STDMETHODCALLTYPE setViewportsDetour(ID3D12GraphicsCommandList* list, UINT n, D3D12_VIEWPORT const* vp) {
    if (n && vp) {
        std::lock_guard lock(gVpLock);
        gViewports[{int(vp->TopLeftX), int(vp->TopLeftY), int(vp->Width), int(vp->Height)}]++;
    }
    gSetViewports(list, n, vp);
}
void watchViewports(ID3D12GraphicsCommandList* list) {
    auto slot = &(*reinterpret_cast<void***>(list))[21]; // RSSetViewports
    if (*slot == reinterpret_cast<void*>(&setViewportsDetour)) return;
    gSetViewports = reinterpret_cast<SetViewports>(*slot);
    DWORD old;
    VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    *slot = reinterpret_cast<void*>(&setViewportsDetour);
    VirtualProtect(slot, sizeof(void*), old, &old);
    note("overlay: watching viewports");
}
void reportViewports() {
    static auto last = std::chrono::steady_clock::now();
    if (!gSetViewports || std::chrono::steady_clock::now() - last < std::chrono::seconds(5)) return;
    last = std::chrono::steady_clock::now();
    std::lock_guard lock(gVpLock);
    std::vector<std::pair<int, std::array<int, 4>>> top;
    for (auto& [v, c] : gViewports) top.push_back({c, v});
    std::sort(top.rbegin(), top.rend());
    std::string line;
    for (size_t i = 0; i < top.size() && i < 14; ++i)
        line += fmt::format(" {}x{}@{},{}:{}", top[i].second[2], top[i].second[3], top[i].second[0], top[i].second[1], top[i].first);
    note("vv: viewports in 5 s:" + line);
    gViewports.clear();
}

// every open menu, as ImGui draw data for the back end's own drawing call
void drawMenus(float width, float height) {
    auto& io       = ImGui::GetIO();
    io.DisplaySize = ImVec2(width, height);
    ImGui::NewFrame();
    std::vector<Open> menus;
    {
        std::lock_guard lock(gLock);
        for (auto& [pad, open] : gOpen) menus.push_back(open), menus.back().pick = nullptr; // the drawing needs no pick
    }
    auto whole = [](Open const& o) { return o.menu.area[0] == 0 && o.menu.area[1] == 0 && o.menu.area[2] == 1 && o.menu.area[3] == 1; };
    int  columns = int(std::count_if(menus.begin(), menus.end(), whole)), column = 0;
    for (auto& o : menus) drawMenu(o, io.DisplaySize.x, io.DisplaySize.y, whole(o) ? column++ : 0, whole(o) ? columns : 1);
    ImGui::Render();
}

// The menus on Direct3D 11. Nothing of the back buffer is kept between frames, so the game can resize it at any time.
void render11(IDXGISwapChain* chain, ID3D11Device* device) {
    static ID3D11Device* ready = nullptr; // the device ImGui draws with (it holds its own reference)
    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(&context);
    if (ready != device) { // the first menu, or the game made a new device
        if (ready) ImGui_ImplDX11_Shutdown(), ImGui::DestroyContext();
        ready = nullptr;
        startImGui();
        if (!ImGui_ImplDX11_Init(device, context)) {
            gFailed = true;
            context->Release();
            return note("overlay: could not set up drawing on Direct3D 11");
        }
        loadFonts();
        ready = device;
        note("overlay: ready on Direct3D 11");
    }
    ID3D11Texture2D*        buffer = nullptr;
    ID3D11RenderTargetView* target = nullptr;
    if (SUCCEEDED(chain->GetBuffer(0, IID_PPV_ARGS(&buffer))) && SUCCEEDED(device->CreateRenderTargetView(buffer, nullptr, &target))) {
        D3D11_TEXTURE2D_DESC desc{};
        buffer->GetDesc(&desc);
        ImGui_ImplDX11_NewFrame();
        drawMenus(float(desc.Width), float(desc.Height));
        // ImGui puts the game's other state back, but not its render targets
        ID3D11RenderTargetView* was[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ID3D11DepthStencilView* depth = nullptr;
        context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, was, &depth);
        context->OMSetRenderTargets(1, &target, nullptr);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, was, depth);
        for (auto view : was)
            if (view) view->Release();
        if (depth) depth->Release();
    }
    if (target) target->Release();
    if (buffer) buffer->Release();
    context->Release();
}

void render(IDXGISwapChain* chain0) {
    static std::atomic<int> calls{0};
    if (int n = ++calls; n == 1 || n == 600) note(fmt::format("overlay: present {} (queue {})", n, (void*)gQueue.load()));
    reportViewports();
    {
        std::lock_guard lock(gLock);
        if ((gOpen.empty() && gShotPath.empty()) || gFailed) return;
    }
    std::wstring shot;
    bool         visible;
    {
        std::lock_guard lock(gLock);
        shot = std::exchange(gShotPath, {});
        visible = !gOpen.empty();
    }
    if (ID3D11Device* device = nullptr; SUCCEEDED(chain0->GetDevice(IID_PPV_ARGS(&device)))) {
        if (visible) render11(chain0, device); // shortcut: no "shot" (research) on Direct3D 11
        device->Release();
        return;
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
    if (visible) {
        ImGui_ImplDX12_NewFrame();
        drawMenus(float(bufferDesc.Width), float(bufferDesc.Height));
    }
    ID3D12Resource*                    readback = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    if (!shot.empty()) {
        UINT64 total = 0;
        gDevice->GetCopyableFootprints(&bufferDesc, 0, 1, 0, &footprint, nullptr, nullptr, &total);
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC   desc{};
        desc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width            = total;
        desc.Height           = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels        = 1;
        desc.SampleDesc       = {1, 0};
        desc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(gDevice->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                    IID_PPV_ARGS(&readback))))
            readback = nullptr;
    }

    frame.allocator->Reset();
    gList->Reset(frame.allocator, nullptr);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource   = frame.buffer;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (visible) {
        gList->ResourceBarrier(1, &barrier);
        gList->OMSetRenderTargets(1, &frame.rtv, FALSE, nullptr);
        gList->SetDescriptorHeaps(1, &gSrvHeap);
        ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), gList);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    if (readback) {
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        gList->ResourceBarrier(1, &barrier);
        D3D12_TEXTURE_COPY_LOCATION to{readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, from{frame.buffer, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        to.PlacedFootprint   = footprint;
        from.SubresourceIndex = 0;
        gList->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    if (barrier.Transition.StateBefore != D3D12_RESOURCE_STATE_PRESENT) gList->ResourceBarrier(1, &barrier);
    gList->Close();
    ID3D12CommandList* lists[] = {gList};
    auto               queue   = gQueue.load();
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*)>(gExecuteOrig)(queue, 1, lists);
    queue->Signal(gFence, ++gFenceValue);
    frame.fence = gFenceValue;
    if (readback) {
        gFence->SetEventOnCompletion(gFenceValue, gFenceEvent);
        WaitForSingleObject(gFenceEvent, 2000);
        void* data = nullptr;
        if (SUCCEEDED(readback->Map(0, nullptr, &data))) {
            savePng(shot, static_cast<uint8_t*>(data) + footprint.Offset, UINT(bufferDesc.Width), bufferDesc.Height,
                    footprint.Footprint.RowPitch);
            readback->Unmap(0, nullptr);
        }
        readback->Release();
    }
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
    if (window && SUCCEEDED(step[0] = CreateDXGIFactory1(IID_PPV_ARGS(&factory)))
        && SUCCEEDED(step[1] = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))
        && SUCCEEDED(step[2] = device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))))
        step[3] = factory->CreateSwapChainForHwnd(queue, window, &chainDesc, nullptr, nullptr, &chain);
    ID3D11Device* device11 = nullptr;
    if (!chain && window && factory // no Direct3D 12 on this PC: the game draws with 11
        && SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device11, nullptr, nullptr)))
        step[3] = factory->CreateSwapChainForHwnd(device11, window, &chainDesc, nullptr, nullptr, &chain);
    if (chain) {
        auto chainVt = *reinterpret_cast<void***>(chain);
        hookAt(chainVt[8], reinterpret_cast<void*>(&presentDetour), &gPresentOrig);
        hookAt(chainVt[13], reinterpret_cast<void*>(&resizeDetour), &gResizeOrig);
        hookAt(chainVt[22], reinterpret_cast<void*>(&present1Detour), &gPresent1Orig);
        hookAt(chainVt[39], reinterpret_cast<void*>(&resize1Detour), &gResize1Orig);
        if (queue && !device11) hookAt((*reinterpret_cast<void***>(queue))[10], reinterpret_cast<void*>(&executeDetour), &gExecuteOrig);
        note(device11 ? "overlay: hooked (Direct3D 11 only)" : "overlay: Direct3D 12 hooked");
    } else
        note(fmt::format("overlay: could not make the Direct3D objects to hook (window {}, results {:X} {:X} {:X} {:X})",
                         (void*)window, uint32_t(step[0]), uint32_t(step[1]), uint32_t(step[2]), uint32_t(step[3])));
    if (chain) chain->Release();
    if (device11) device11->Release();
    if (factory) factory->Release();
    if (queue) queue->Release();
    if (device) device->Release();
    if (window) DestroyWindow(window);
}

namespace {
bool focusable(Menu const& m, int row) {
    auto& rows = m.tabs[m.tab].rows;
    return row >= 0 && row < int(rows.size()) && rows[row].kind != Row::Kind::Header;
}
int firstFocus(Menu const& m) {
    for (int i = 0; i < int(m.tabs[m.tab].rows.size()); ++i)
        if (focusable(m, i)) return i;
    return -1;
}
} // namespace

int open(int pad, Menu menu, Pick pick) {
    std::lock_guard lock(gLock);
    if (menu.tabs.empty() && menu.screens.empty()) return 0;
    if (menu.tabs.empty()) menu.tabs.push_back({}); // a screen picker has no rows
    menu.tab   = std::clamp(menu.tab, 0, int(menu.tabs.size()) - 1);
    auto& o    = gOpen[pad];
    o.focus    = focusable(menu, menu.focus) ? menu.focus : firstFocus(menu);
    o.focusSquare = menu.focusSquare;
    o.menu     = std::move(menu);
    o.pick     = std::move(pick);
    o.number   = ++gSerial;
    o.screen   = std::clamp(o.menu.start >= 0 ? o.menu.start : o.menu.screen, 0, std::max(0, int(o.menu.screens.size()) - 1));
    o.vid      = 0;
    for (auto& p : pads::all())
        if (p.index == pad) o.vid = p.vid;
    return o.number;
}

template <class Which>
static void closeIf(Which which) {
    std::vector<Pick> fire;
    {
        std::lock_guard lock(gLock);
        for (auto it = gOpen.begin(); it != gOpen.end();)
            if (which(it->second)) fire.push_back(std::move(it->second.pick)), it = gOpen.erase(it);
            else ++it;
    }
    for (auto& f : fire)
        if (f) f(-1, -1, false);
}

void close(int number) {
    closeIf([&](auto& open) { return !number || open.number == number; });
}

void closeExpired() {
    auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    closeIf([&](auto& open) { return open.menu.closesAt && now >= open.menu.closesAt; });
}

void moveTo(int pad, float const (&area)[4]) {
    std::lock_guard lock(gLock);
    if (auto it = gOpen.find(pad); it != gOpen.end()) std::copy(area, area + 4, it->second.menu.area);
}

bool isOpen(int pad) {
    std::lock_guard lock(gLock);
    return gOpen.contains(pad);
}

void press(int pad, uint16_t b) {
    Pick fire;
    int  tab = -1, row = -1;
    bool square = false;
    {
        std::lock_guard lock(gLock);
        auto it = gOpen.find(pad);
        if (it == gOpen.end()) return;
        auto& o    = it->second;
        auto& m    = o.menu;
        auto& rows = m.tabs[m.tab].rows;
        auto groupOf = [&](int c) { return c >= 0 && c < int(m.groups.size()) ? m.groups[c] : 0; };
        if (!m.screens.empty() && (b & pads::kX) && m.otherScreen >= 0) { // the other group of choices
            o.screen = groupOf(o.screen) == 0 ? m.otherScreen : m.screen;
            return;
        }
        if (!m.screens.empty() && (b & (pads::kUp | pads::kDown | pads::kLeft | pads::kRight))) {
            // screen picker: the nearest choice whose own part lies that way
            auto mine = [&](int c, float& x, float& y) {
                for (auto& box : m.screens[c])
                    if (box.you) return x = box.x + box.w / 2, y = box.y + box.h / 2, true;
                return false;
            };
            float cx, cy, best = 1e9f;
            if (!mine(o.screen, cx, cy)) return;
            bool vertical = b & (pads::kUp | pads::kDown);
            for (int c = 0; c < int(m.screens.size()); ++c) {
                float x, y;
                if (c == o.screen || groupOf(c) != groupOf(o.screen) || !mine(c, x, y)) continue;
                float dx = x - cx, dy = y - cy;
                bool  way = b & pads::kUp ? dy < -0.01f : b & pads::kDown ? dy > 0.01f : b & pads::kLeft ? dx < -0.01f : dx > 0.01f;
                float d   = vertical ? std::abs(dy) + 2 * std::abs(dx) : std::abs(dx) + 2 * std::abs(dy);
                if (way && d < best) best = d, o.screen = c;
            }
            return;
        }
        if (!m.screens.empty()) {
            if (b & pads::kA) tab = 0, row = o.screen;
            else if (!(b & (pads::kB | pads::kHome))) return;
        } else if (m.tabs.size() > 1 && (b & (pads::kLB | pads::kRB))) {
            m.tab         = (m.tab + (b & pads::kRB ? 1 : int(m.tabs.size()) - 1)) % int(m.tabs.size());
            o.focus       = firstFocus(m);
            o.focusSquare = false;
            return;
        }
        if (b & (pads::kUp | pads::kDown)) {
            int step = b & pads::kUp ? -1 : 1;
            for (int i = o.focus + step; i >= 0 && i < int(rows.size()); i += step)
                if (focusable(m, i)) {
                    o.focus       = i;
                    o.focusSquare = rows[i].kind == Row::Kind::Stepper || (o.focusSquare && !rows[i].square.empty());
                    break;
                }
        }
        if ((b & (pads::kLeft | pads::kRight)) && focusable(m, o.focus) && (!rows[o.focus].square.empty() || rows[o.focus].kind == Row::Kind::Stepper))
            o.focusSquare = (b & pads::kRight) != 0;
        if (!m.screens.empty()) {} // picked or closed above
        else if (b & pads::kA && focusable(m, o.focus)) tab = m.tab, row = o.focus, square = o.focusSquare;
        else if (!(b & (pads::kB | pads::kHome))) return; // B or Home closes it
        fire = std::move(o.pick);
        gOpen.erase(it);
    }
    if (fire) fire(tab, row, square);
}

void screenshot(std::wstring path) {
    std::lock_guard lock(gLock);
    gShotPath = std::move(path);
}

} // namespace overlay
