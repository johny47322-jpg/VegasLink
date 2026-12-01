// present.h - VegasLink's window: shows each frame the game finishes.
//
// On Windows a window with a Direct3D 11 swap chain; each frame arrives as
// 8-bit RGBA (for now from the software renderer, soft.cpp, which leaves the
// game's front buffer in guest memory) and is scaled to the window. On other
// systems there is no window yet (VEGAS_SCREENSHOT saves the frames instead).
#pragma once
#include <cstdint>

namespace present {

bool available();     // (a window can be shown on this system)
// a finished frame: Width x Height RGBA pixels, rows tightly packed
void frame(const uint8_t* rgba, uint32_t width, uint32_t height);
// a line of status (the frame rate) for the window's title
void status(const char* text);

}  // namespace present
