// soft.h - a software renderer for the 360 GPU's command stream (phase 3's
// reference implementation).
//
// It does what the GPU does, slowly and in plain C++: runs the game's
// shaders (xenos_interp), rasterizes into a model of the EDRAM (the GPU's
// 10 MB of render-target memory), and resolves the EDRAM into guest memory
// the way the hardware does, so the game's textures, render-to-texture and
// front buffer all end up where the game expects them. What it's for: seeing
// the game's frames where there is no PC GPU (VEGAS_SCREENSHOT writes them as
// PNG files), and being the behaviour the Direct3D renderer is checked
// against. It runs when VEGAS_SOFT_GPU is set.
#pragma once
#include <cstdint>
#include <vector>

namespace soft {

bool enabled();
// Guest: the guest address space (physical memory is at 0xA0000000 in it)
void init(uint8_t* guest);
// IM_LOAD: a shader's microcode (Type 0: vertex, 1: pixel), dwords in host order
void load_shader(uint32_t type, const uint32_t* words, uint32_t count);
// a draw: the GPU's registers (Regs[0x10000]), the draw initiator, the index
// buffer (DMA source: physical base, size and endianness) or inline indices
void draw(const uint32_t* regs, uint32_t initiator, uint32_t index_base, uint32_t index_info, const uint32_t* inline_words,
          uint32_t inline_count);
// a finished frame: the front buffer's texture fetch constant (VdSwap)
void swap(const uint32_t frontbuffer_fetch[6], uint64_t frame);
// how many frames it has drawn and shown (the frame rate's second number)
uint64_t frames_shown();
void save_png(const char* path, const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h);

// A 2D texture's first level as 8-bit RGBA (the format's x, y, z, w; no swizzle),
// read from guest memory and decoded: for renderers that upload what they can't
// take as it is. Physical: physical memory.
void decode_rgba8(const uint32_t fetch[6], const uint8_t* physical, std::vector<uint8_t>& rgba, uint32_t& width,
                  uint32_t& height);

}  // namespace soft
