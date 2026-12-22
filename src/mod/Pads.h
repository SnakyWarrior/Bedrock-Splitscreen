#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <vector>

// The controllers' buttons, read by the mod itself (see Pads.cpp).
namespace pads {
using DeviceId = std::array<uint8_t, 32>; // GameInput's id of a controller, the same for every program part that reads it
constexpr uint16_t kUp = 0x0001, kDown = 0x0002, kLeft = 0x0004, kRight = 0x0008, kStart = 0x0010, kView = 0x0020, kLB = 0x0100, kRB = 0x0200,
                   kHome = 0x0400, kA = 0x1000, kB = 0x2000, kX = 0x4000;
constexpr int kMaxPads = 8;
struct Pad {
    int      index     = -1; // the mod's own number for this controller, 0 to kMaxPads - 1, kept while it is connected
    bool     connected = false;
    uint16_t vid = 0, pid = 0;
    uint16_t buttons = 0; // the left stick pushed far counts as the d-pad
    DeviceId id{};         // all zero when unknown (read through XInput)
};
// Polls on its own thread; onPress gets each newly pressed set of buttons (called on that thread).
void             start(std::function<void(Pad const&, uint16_t pressed)> onPress);
std::vector<Pad> all();
} // namespace pads
