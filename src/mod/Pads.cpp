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
    on(GameInputGamepadMenu, kStart), on(GameInputGamepadA, kA), on(GameInputGamepadB, kB), on(GameInputGamepadX, kX);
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
            // XInput's state, by XInput slot (the mod's button bits are XInput's), for Home: GameInput's gamepad state
            // has none. XInput slots and GameInput pads come in different orders, so a slot is paired with the pad
            // whose other presses match its own at the same moment.
            uint16_t xbuttons[4]{};
            for (DWORD k = 0; xstate && k < 4; ++k) {
                XINPUT_STATE s{};
                if (xstate(k, &s) != ERROR_SUCCESS) continue;
                auto& g      = s.Gamepad;
                int   pushed = int(0.6f * 32767);
                xbuttons[k]  = (g.wButtons & (kUp | kDown | kLeft | kRight | kStart | kLB | kRB | kHome | kA | kB | kX))
                            | (g.sThumbLY > pushed ? kUp : 0) | (g.sThumbLY < -pushed ? kDown : 0)
                            | (g.sThumbLX < -pushed ? kLeft : 0) | (g.sThumbLX > pushed ? kRight : 0);
            }
            for (int i = 0; i < kMaxPads; ++i) {
                {
                    // GameInput is called without gLock held: its device callback (above) takes gLock while GameInput
                    // holds its own lock, so holding gLock here while calling it deadlocked the game when a pad moved
                    IGameInputDevice* device = nullptr;
                    Pad               pad;
                    {
                        std::lock_guard lock(gLock);
                        if ((device = gDevice[i])) device->AddRef();
                        pad = gPads[i];
                    }
                    uint16_t buttons = 0;
                    if (device) {
                        IGameInputReading* reading = nullptr;
                        auto kind = GameInputKind(GameInputKindGamepad | GameInputKindControllerButton);
                        if (SUCCEEDED(input->GetCurrentReading(kind, device, &reading)) && reading) {
                            GameInputGamepadState g{};
                            if (reading->GetGamepadState(&g)) buttons = toButtons(g);
                            bool     raw[64]{};
                            uint32_t count = reading->GetControllerButtonState(64, raw);
                            if (int home = homeButton(pad.vid, pad.pid); home >= 0 && count > uint32_t(home) && raw[home])
                                buttons |= kHome;
                            // research: which raw button a non-Xbox pad pressed (to find Home on more pads)
                            static bool rawLast[kMaxPads][64]{};
                            for (uint32_t j = 0; j < count && !xinputPad(pad.vid); ++j) {
                                if (raw[j] && !rawLast[i][j])
                                    my_mod::noteText(fmt::format("pads: pad {} ({:04X}:{:04X}) raw button {}", i, pad.vid, pad.pid, j));
                                rawLast[i][j] = raw[j];
                            }
                            reading->Release();
                        }
                        device->Release();
                    }
                    std::lock_guard lock(gLock);
                    if (gDevice[i] == device) gPads[i].buttons = buttons; // unless the pad went or changed meanwhile
                }
            }
            {
                std::lock_guard lock(gLock);
                static int slotPad[4]{-1, -1, -1, -1}; // XInput slot -> GameInput pad
                static bool homeWas[4]{};
                int         xpads = 0, onlyPad = -1;
                for (int i = 0; i < kMaxPads; ++i)
                    if (gDevice[i] && xinputPad(gPads[i].vid)) ++xpads, onlyPad = i;
                for (int k = 0; k < 4; ++k) {
                    if (slotPad[k] >= 0 && !gDevice[slotPad[k]]) slotPad[k] = -1;
                    if (uint16_t other = xbuttons[k] & ~kHome) {
                        int match = -1, matches = 0;
                        for (int i = 0; i < kMaxPads; ++i)
                            if (gDevice[i] && xinputPad(gPads[i].vid) && (gPads[i].buttons & ~kHome) == other) match = i, ++matches;
                        if (matches == 1 && slotPad[k] != match) {
                            for (auto& p : slotPad)
                                if (p == match) p = -1;
                            slotPad[k] = match;
                            my_mod::noteText(fmt::format("pads: XInput slot {} is pad {} ({:04X}:{:04X})", k, match, gPads[match].vid, gPads[match].pid));
                        }
                    }
                    bool home = xbuttons[k] & kHome;
                    int  pad  = slotPad[k] >= 0 ? slotPad[k] : xpads == 1 ? onlyPad : -1;
                    if (home && pad >= 0) gPads[pad].buttons |= kHome;
                    else if (home && !homeWas[k])
                        my_mod::noteText(fmt::format("pads: Home on XInput slot {}, not yet known which controller it is: press another button on it first", k));
                    homeWas[k] = home;
                }
            }
            for (int i = 0; i < kMaxPads; ++i) {
                Pad                                       pad;
                std::function<void(Pad const&, uint16_t)> onPress;
                {
                    std::lock_guard lock(gLock);
                    pad     = gPads[i];
                    onPress = gOnPress;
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
