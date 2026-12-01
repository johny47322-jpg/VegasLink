// xenos_interp.h - runs Xenos shader microcode on the CPU, one vertex or one
// pixel at a time: the software renderer's shader core (port/gpu/soft.cpp)
// and the reference the HLSL translation (xenos_shader.cpp) is held to. The
// semantics are the translator's, operation for operation.
#pragma once
#include <cstdint>
#include <functional>
#include <vector>

#include "xenos_shader.h"

namespace xenos {

struct ShaderEnv {
    const float* consts = nullptr;      // the stage's 256 float4 constants
    const uint32_t* bools = nullptr;    // 8 dwords: 256 bool constants
    const uint32_t* loops = nullptr;    // 32 loop constants
    const uint32_t* fetch = nullptr;    // 192 dwords: the fetch constants
    const uint8_t* physical = nullptr;  // physical memory (fetch constants hold physical addresses)
    // or, when set, a reader of physical memory: the dword at an address, as stored (unswapped)
    std::function<uint32_t(uint32_t)> read32;
    // a texture sample: fetch constant, dimension, coordinates (normalized), LOD bias; the texel
    std::function<void(uint32_t fc, uint32_t dim, const float* coord, float bias, float* out)> sample;
};

struct ShaderState {
    float r[64][4] = {};
    float ps = 0;
    bool p0 = false;
    int a0 = 0, aL = 0;
    bool killed = false;
    // vertex shader exports
    float pos[4] = {0, 0, 0, 1}, point_size[4] = {};
    float interp[16][4] = {};
    // pixel shader exports
    float color[4][4] = {};
    float depth = 0;
    bool wrote_depth = false;
};

class Interpreter {
  public:
    Interpreter(const uint32_t* words, size_t count, ShaderType type);
    bool ok() const { return ok_; }
    // runs the program; a vertex shader finds the vertex index in r0.x, a
    // pixel shader its interpolated inputs in r0..r15
    void run(ShaderState& s, const ShaderEnv& env) const;

  private:
    std::vector<uint32_t> words_;
    std::vector<CfInstr> cf_;
    // each slot decoded once (an ALU instruction and both fetch views: which one a slot is
    // depends on the exec that runs it)
    std::vector<Alu> alu_;
    std::vector<VFetch> vfetch_;
    std::vector<TFetch> tfetch_;
    bool pixel_;
    bool ok_ = true;
    void exec_alu(const uint32_t* w, ShaderState& s, const ShaderEnv& env) const;
    void exec_vfetch(const uint32_t* w, ShaderState& s, const ShaderEnv& env, uint32_t& vf_index, uint32_t& vf_const,
                     uint32_t& vf_stride) const;
    void exec_tfetch(const uint32_t* w, ShaderState& s, const ShaderEnv& env) const;
};

// a vertex element as the GPU reads it (the vertex fetch's format conversion)
void vertex_format(const ShaderEnv& env, uint32_t address, uint32_t endian, uint32_t format, bool is_signed,
                   bool integer, float out[4]);

}  // namespace xenos
