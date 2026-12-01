// d3d11.h - the renderer on Direct3D 11 (Windows; phase 3).
//
// It takes the same calls as the software renderer (soft.h), from the
// command processor, and does the work on the PC's GPU: the game's shaders
// translated to HLSL (xenos_shader) and compiled once each, vertices fetched
// by the shaders from copies of the vertex buffers, textures untiled and
// uploaded (DXT as BC, the rest decoded), the EDRAM's surfaces as render
// targets (keyed by EDRAM base, row length in samples and format, so a
// surface the game aliases with MSAA lands on the same texture), resolves as
// copies into textures keyed by the address they resolve to, and the front
// buffer shown in VegasLink's window. It is the default on Windows;
// VEGAS_RENDERER=soft (or VegasLink.exe --soft) uses the software renderer.
#pragma once
#include <cstdint>

namespace d3d {

bool enabled();
void init(uint8_t* guest);
void load_shader(uint32_t type, const uint32_t* words, uint32_t count);
void draw(const uint32_t* regs, uint32_t initiator, uint32_t index_base, uint32_t index_info, const uint32_t* inline_words,
          uint32_t inline_count);
void swap(const uint32_t frontbuffer_fetch[6], uint64_t frame);
uint64_t frames_shown();            // (the frame rate's second number)
void status(const char* text);      // a line for the window's title (the frame rate)

}  // namespace d3d
