// The controllers' buttons, read by the mod itself through GameInput, like the game (which hands them to players), so
// every controller the game takes works here too: Xbox ones, and others such as a Switch Pro or a pad in Switch mode,
// which XInput does not see. A pad is told apart from the game's GameInput device by its "vid:pid", the same the mod
// logs for each controller slot.
// GameInput's gamepad state has no Home button: Xbox pads report it through XInput's hidden XInputGetStateEx
// (xinput1_4 ordinal 100); other pads through a raw controller button, at an index known per controller.
#include "mod/Pads.h"

#include <windows.h>
#include <GameInput.h>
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
using GetStateEx = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);

std::mutex                                        gLock;
Pad                                               gPads[kMaxPads];
IGameInputDevice*                                 gDevice[kMaxPads]{}; // the device behind each pad (one reference)
std::function<void(Pad const&, uint16_t pressed)> gOnPress;

// pads XInput also sees (Xbox and pads in XInput mode, e.g. 8BitDo, GameSir): all but Switch and PlayStation pads
bool xinputPad(uint16_t vid) { return vid != 0x057E && vid != 0x054C; }

// the raw controller button that is Home, for pads whose gamepad state lacks it (-1: none known)
// shortcut: only pads seen so far; add more as the "raw button" log lines show their Home
int homeButton(uint16_t vid, uint16_t pid) {
    if (vid == 0x057E && pid == 0x2009) return 10; // Nintendo Switch Pro (and pads in Switch mode)
    return -1;
}

uint16_t toButtons(GameInputGamepadState const& g) {
    uint16_t b = 0;
    auto     on = [&](GameInputGamepadButtons from, uint16_t to) { b |= (g.buttons & from) ? to : 0; };
    on(GameInputGamepadMenu, kStart), on(GameInputGamepadA, kA), on(GameInputGamepadB, kB);
    on(GameInputGamepadDPadUp, kUp), on(GameInputGamepadDPadDown, kDown), on(GameInputGamepadDPadLeft, kLeft);
    on(GameInputGamepadDPadRight, kRight), on(GameInputGamepadLeftShoulder, kLB), on(GameInputGamepadRightShoulder, kRB);
    // the left stick pushed far counts as the d-pad
    b |= (g.leftThumbstickY > 0.6f ? kUp : 0) | (g.leftThumbstickY < -0.6f ? kDown : 0) | (g.leftThumbstickX < -0.6f ? kLeft : 0)
       | (g.leftThumbstickX > 0.6f ? kRight : 0);
    return b;
}
} // namespace

void start(std::function<void(Pad const&, uint16_t pressed)> onPress) {
    {
        std::lock_guard lock(gLock);
        gOnPress = std::move(onPress);
    }
    std::thread([] {
        IGameInput* input = nullptr;
        if (FAILED(GameInputCreate(&input)) || !input)
            return my_mod::noteText("pads: GameInput not available, the mod cannot read controllers itself");
        auto xinput = LoadLibraryW(L"xinput1_4.dll");
        auto xstate = xinput ? reinterpret_cast<GetStateEx>(GetProcAddress(xinput, MAKEINTRESOURCEA(100))) : nullptr;
        // connects and disconnects (and the ones there now, before RegisterDeviceCallback returns)
        GameInputCallbackToken token{};
        input->RegisterDeviceCallback(
            nullptr, GameInputKindGamepad, GameInputDeviceConnected, GameInputBlockingEnumeration, nullptr,
            [](GameInputCallbackToken, void*, IGameInputDevice* device, uint64_t, GameInputDeviceStatus now, GameInputDeviceStatus) {
                std::lock_guard lock(gLock);
                int             slot = -1, free = -1;
                for (int i = 0; i < kMaxPads; ++i) {
                    if (gDevice[i] == device) slot = i;
                    if (!gDevice[i] && free < 0) free = i;
                }
                auto info = device->GetDeviceInfo();
                if (now & GameInputDeviceConnected) {
                    if (slot >= 0 || free < 0) return;
                    device->AddRef();
                    gDevice[free] = device;
                    gPads[free]   = {free, true, info->vendorId, info->productId, 0};
                    my_mod::noteText(fmt::format("pads: pad {} is {:04X}:{:04X}", free, info->vendorId, info->productId));
                } else if (slot >= 0) {
                    gDevice[slot]->Release();
                    gDevice[slot] = nullptr;
                    gPads[slot]   = {slot, false, info->vendorId, info->productId, 0};
                    my_mod::noteText(fmt::format("pads: pad {} ({:04X}:{:04X}) is gone", slot, info->vendorId, info->productId));
                }
            },
            &token
        );
        my_mod::noteText("pads: reading controllers through GameInput");
        uint16_t last[kMaxPads]{};
        for (;;) {
            // XInput's buttons (Home included; the mod's bits are XInput's), by XInput pad: given to the pads XInput
            // sees, in order. Some pads in XInput mode (an 8BitDo) gave GameInput readings without their presses.
            uint16_t xbuttons[4]{};
            for (DWORD i = 0; xstate && i < 4; ++i) {
                XINPUT_STATE s{};
                if (xstate(i, &s) != ERROR_SUCCESS) continue;
                auto& g     = s.Gamepad;
                int   pushed   = int(0.6f * 32767);
                xbuttons[i] = (g.wButtons & (kUp | kDown | kLeft | kRight | kStart | kLB | kRB | kHome | kA | kB))
                            | (g.sThumbLY > pushed ? kUp : 0) | (g.sThumbLY < -pushed ? kDown : 0) | (g.sThumbLX < -pushed ? kLeft : 0)
                            | (g.sThumbLX > pushed ? kRight : 0);
            }
            int xboxSeen = 0;
            for (int i = 0; i < kMaxPads; ++i) {
                Pad                                       pad;
                std::function<void(Pad const&, uint16_t)> onPress;
                {
                    std::lock_guard lock(gLock);
                    uint16_t        buttons = 0;
                    if (auto device = gDevice[i]) {
                        IGameInputReading* reading = nullptr;
                        auto kind = GameInputKind(GameInputKindGamepad | GameInputKindControllerButton);
                        if (SUCCEEDED(input->GetCurrentReading(kind, device, &reading)) && reading) {
                            GameInputGamepadState g{};
                            if (reading->GetGamepadState(&g)) buttons = toButtons(g);
                            bool     raw[64]{};
                            uint32_t count = reading->GetControllerButtonState(64, raw);
                            if (int home = homeButton(gPads[i].vid, gPads[i].pid); home >= 0 && count > uint32_t(home) && raw[home])
                                buttons |= kHome;
                            // research: which raw button a non-Xbox pad pressed (to find Home on more pads)
                            static bool rawLast[kMaxPads][64]{};
                            for (uint32_t j = 0; j < count && !xinputPad(gPads[i].vid); ++j) {
                                if (raw[j] && !rawLast[i][j])
                                    my_mod::noteText(fmt::format("pads: pad {} ({:04X}:{:04X}) raw button {}", i, gPads[i].vid, gPads[i].pid, j));
                                rawLast[i][j] = raw[j];
                            }
                            reading->Release();
                        }
                        // shortcut: XInput pads are matched to GameInput's Xbox pads by order; wrong only with several
                        // XInput pads connected in a different order, which then swaps whose buttons they are
                        uint16_t fromGameInput = buttons, fromXInput = 0;
                        if (xinputPad(gPads[i].vid) && xboxSeen < 4) fromXInput = xbuttons[xboxSeen++];
                        buttons |= fromXInput;
                        // log once per pad which way its presses come (to tell whether XInput is still needed)
                        static bool told[kMaxPads][2]{};
                        for (int w = 0; w < 2; ++w)
                            if ((w ? fromXInput : fromGameInput & ~kHome) && !told[i][w]) {
                                told[i][w] = true;
                                my_mod::noteText(fmt::format("pads: pad {} ({:04X}:{:04X}) presses come through {}", i, gPads[i].vid, gPads[i].pid, w ? "XInput" : "GameInput"));
                            }
                    }
                    gPads[i].buttons = buttons;
                    pad              = gPads[i];
                    onPress          = gOnPress;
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
    return {gPads, gPads + kMaxPads};
}
} // namespace pads
