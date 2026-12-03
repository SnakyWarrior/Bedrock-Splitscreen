#pragma once
#include <cstdint>
#include <functional>
#include <vector>

// The controllers' buttons, read by the mod itself (see Pads.cpp).
namespace pads {
constexpr uint16_t kUp = 0x0001, kDown = 0x0002, kStart = 0x0010, kHome = 0x0400, kA = 0x1000, kB = 0x2000;
struct Pad {
    int      index     = -1; // XInput user index
    bool     connected = false;
    uint16_t vid = 0, pid = 0;
    uint16_t buttons = 0;
    int16_t  stickY  = 0;
};
// Polls on its own thread; onPress gets each newly pressed set of buttons (called on that thread).
void             start(std::function<void(Pad const&, uint16_t pressed)> onPress);
std::vector<Pad> all();
} // namespace pads
