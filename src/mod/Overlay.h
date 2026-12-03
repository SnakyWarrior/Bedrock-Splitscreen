#pragma once
#include <string>
#include <vector>

// The mod's own menu, drawn over the whole game window (see Overlay.cpp).
namespace overlay {
void install(); // once, at load
void show(std::string title, std::vector<std::string> items, int selected);
void hide();
bool visible();
} // namespace overlay
