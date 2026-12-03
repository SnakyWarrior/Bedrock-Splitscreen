// The controllers' buttons, read by the mod itself through XInput (the game reads them through GameInput and hands
// them to players). XInput's hidden XInputGetStateEx (xinput1_4 ordinal 100) also reports the Home/Guide button, and
// XInputGetCapabilitiesEx (ordinal 108) the controller's vendor and product id, which tie an XInput pad to the
// game's GameInput device (the same "vid:pid" the mod logs for each controller slot).
#include "mod/Pads.h"

#include <windows.h>
#include <xinput.h>

#include <atomic>
#include <mutex>
#include <thread>

#include <fmt/format.h>

namespace my_mod {
void noteText(std::string const& text);
}

namespace pads {
namespace {
struct CapabilitiesEx {
    XINPUT_CAPABILITIES caps;
    WORD                vendorId;
    WORD                productId;
    WORD                versionNumber;
    WORD                unknown1;
    DWORD               unknown2;
};
using GetStateEx        = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using GetCapabilitiesEx = DWORD(WINAPI*)(DWORD, DWORD, DWORD, CapabilitiesEx*);

std::mutex                         gLock;
Pad                                gPads[4];
std::function<void(Pad const&, uint16_t pressed)> gOnPress;
} // namespace

void start(std::function<void(Pad const&, uint16_t pressed)> onPress) {
    {
        std::lock_guard lock(gLock);
        gOnPress = std::move(onPress);
    }
    std::thread([] {
        auto lib   = LoadLibraryW(L"xinput1_4.dll");
        auto state = lib ? reinterpret_cast<GetStateEx>(GetProcAddress(lib, MAKEINTRESOURCEA(100))) : nullptr;
        auto caps  = lib ? reinterpret_cast<GetCapabilitiesEx>(GetProcAddress(lib, MAKEINTRESOURCEA(108))) : nullptr;
        if (!state) return my_mod::noteText("pads: XInput not available, the mod cannot read controllers itself");
        my_mod::noteText("pads: reading controllers through XInput");
        uint16_t last[4]{};
        bool     had[4]{};
        for (;;) {
            for (DWORD i = 0; i < 4; ++i) {
                XINPUT_STATE s{};
                bool         here = state(i, &s) == ERROR_SUCCESS;
                Pad          pad;
                std::function<void(Pad const&, uint16_t)> onPress;
                {
                    std::lock_guard lock(gLock);
                    if (here && !had[i]) {
                        CapabilitiesEx c{};
                        if (caps && caps(1, i, 0, &c) == ERROR_SUCCESS) gPads[i].vid = c.vendorId, gPads[i].pid = c.productId;
                        my_mod::noteText(fmt::format("pads: XInput pad {} is {:04X}:{:04X}", i, gPads[i].vid, gPads[i].pid));
                    }
                    had[i]              = here;
                    gPads[i].index      = int(i);
                    gPads[i].connected  = here;
                    auto& g             = s.Gamepad;
                    gPads[i].buttons    = !here ? 0
                                                : uint16_t(g.wButtons | (g.sThumbLY > 20000 ? kUp : 0) | (g.sThumbLY < -20000 ? kDown : 0)
                                                           | (g.sThumbLX < -20000 ? kLeft : 0) | (g.sThumbLX > 20000 ? kRight : 0));
                    pad                 = gPads[i];
                    onPress             = gOnPress;
                }
                uint16_t pressed = pad.buttons & ~last[i];
                last[i]          = pad.buttons;
                if (pressed && onPress) onPress(pad, pressed);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    }).detach();
}

std::vector<Pad> all() {
    std::lock_guard lock(gLock);
    return {gPads, gPads + 4};
}
} // namespace pads
