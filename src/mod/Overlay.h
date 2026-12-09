#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// The mod's own menu, drawn in the game's Ore UI look over the whole game window (see Overlay.cpp) and moved by one
// controller only.
namespace overlay {
struct Row {
    enum class Kind { Header, Radio, Player, Button, Primary } kind = Kind::Button;
    std::string text;
    std::string icon;         // a PNG file, "" for none
    uint32_t    iconTint = 0; // 0xRRGGBB its white parts take, 0 for none
    std::string tag;          // a status tag at the row's end, "" for none
    uint32_t    tagColor = 0; // 0xRRGGBB; dark tags get white text
    bool        you      = false; // this controller's own player: drawn pressed
    bool        on       = false; // Radio: the current choice
    std::string square;       // a PNG for a red square button at the row's end, "" for none
};
struct Tab {
    std::string      name;
    std::vector<Row> rows;
};
struct Menu {
    std::string      title;
    std::vector<Tab> tabs;
    int              tab   = 0;  // shown first
    int              focus = -1; // the row focused first (-1: the first that can be)
    int64_t          closesAt = 0; // steady_clock time it closes by itself (a countdown by the title), 0 for never
    float            area[4]  = {0, 0, 1, 1}; // where it is centred: x, y, width, height as parts of the window
    float            scale    = 2; // window pixels per menu pixel: the game's own interface scale there
};
// What was picked: the tab and row, and whether it was the row's square button. tab -1: closed with B.
using Pick = std::function<void(int tab, int row, bool square)>;

void install(); // once Direct3D is up
int  open(int pad, Menu menu, Pick pick); // `pad`: the controller (pads::Pad index) that moves it (each has its own); its number
void close(int number = 0); // that menu only (0: all), as if closed with B
bool isOpen(int pad); // whether that controller has a menu open
void moveTo(int pad, float const (&area)[4]); // that controller's menu to another part of the window (its player's moved)
void press(int pad, uint16_t pressed); // a controller's newly pressed buttons, for its own menu
void screenshot(std::wstring path); // the next frame, as a PNG
} // namespace overlay
