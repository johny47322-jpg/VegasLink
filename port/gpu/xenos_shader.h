// xenos_shader.h - the 360 GPU's shader microcode: decoding, and
// translation to HLSL (docs/NATIVE-PORT.md, phase 3).
//
// The game's D3D library loads shaders as Xenos microcode (IM_LOAD packets,
// port/runtime/gpu.cpp). The renderer translates each one once, to HLSL that
// Direct3D's compiler takes (D3DCompile, shader model 5), keyed by a hash of
// the microcode. port/tools/xenos_dis.py is the same decoder in Python, for
// reading shaders.
//
// What the HLSL expects from the renderer (the interface both sides keep):
//   cbuffer XenosConstants : register(b0)  float4 C[256];  (the stage's float
//       constants: the vertex shader's are GPU constants 0-255, the pixel
//       shader's 256-511)
//   cbuffer XenosState : register(b1)      uint4 Bools[2] (256 bool constants,
//       a bit each), uint4 Loops[8] (32 loop constants: count, start, step
//       in bytes 0-2), uint4 Fetch[48] (the fetch constants: 192 dwords, 32
//       texture constants of 6 or 96 vertex constants of 2; dword k is
//       Fetch[k / 4][k % 4]), float4 NdcScale, float4 NdcOffset (the
//       viewport transform the GPU registers ask for: clip position =
//       (oPos.xyz * NdcScale.xyz + NdcOffset.xyz * W, W), W = oPos.w when
//       NdcScale.w is not 0, else 1 (positions already in screen space))
//   ByteAddressBuffer Memory : register(t0) (guest physical memory, for
//       vertex fetches: fetch constants hold physical addresses)
//   Texture2D/Texture3D/TextureCube Tex2D_n / Tex3D_n / TexCube_n :
//       register(t1 + n), SamplerState Samp_n : register(s0 + n), n the
//       texture fetch constant (0-31)
//   the vertex shader's inputs: SV_VertexID (the index; there is no input
//       layout: vertices are fetched from Memory); its outputs, and the
//       pixel shader's inputs: XenosInterp { float4 pos : SV_Position;
//       float4 o[16] : TEXCOORD0; }
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace xenos {

enum class ShaderType { Vertex, Pixel };

// a decoded control flow instruction
struct CfInstr {
    enum Op : uint8_t {
        Nop, Exec, ExecEnd, CondExec, CondExecEnd, CondPredExec, CondPredExecEnd, LoopStart, LoopEnd, CondCall,
        Return, CondJmp, Alloc, CondExecPredClean, CondExecPredCleanEnd, MarkVsFetchDone
    } op;
    uint32_t address = 0;        // exec: the first slot; jumps, calls, loops: the target
    uint32_t count = 0;          // exec: how many slots
    uint32_t serialize = 0;      // exec: 2 bits a slot (bit 0: a fetch)
    uint32_t bool_index = 0;     // cond_exec, cond_jmp, cond_call: the bool constant (or loop constant)
    bool condition = false;      // what the bool or the predicate has to be
    bool is_predicated = false;  // cond_jmp/cond_call on the predicate instead of a bool
    bool unconditional = false;  // jmp/call that always happen
    uint32_t alloc_type = 0, alloc_size = 0;
};

// the control flow, as the program starts (up to the first slot an exec runs)
std::vector<CfInstr> decode_control_flow(const uint32_t* words, size_t count);
bool cf_is_exec(const CfInstr& c);
bool cf_is_end(const CfInstr& c);

// an ALU instruction (3 dwords): a vector and a scalar operation
struct Alu {
    uint32_t vdst, sdst, vmask, smask, sop, vop;
    bool abs_constants, vdst_rel, sdst_rel, export_data, vclamp, sclamp;
    uint32_t swz[3], reg[3];     // src1..src3: swizzle (2 bits a component, relative), register field
    bool neg[3], sel[3];         // sel: a temporary register (else a constant)
    bool predicated, pred_condition, address_absolute;
    bool const_rel[2];           // the first and second constant operand: relative addressing
};
Alu decode_alu(const uint32_t* w);

// a vertex fetch (3 dwords)
struct VFetch {
    uint32_t src, src_comp, dst, dst_swizzle, fetch_const, format, stride;
    int32_t offset, exp_adjust;
    bool is_signed, integer, rounded, mini, predicated, pred_condition;
};
VFetch decode_vfetch(const uint32_t* w);

// a texture fetch (3 dwords)
struct TFetch {
    uint32_t opcode, src, src_swizzle, dst, dst_swizzle, fetch_const, dimension;
    int32_t lod_bias;            // (in 1/16ths)
    bool unnormalized, use_reg_lod, predicated, pred_condition;
};
TFetch decode_tfetch(const uint32_t* w);

// The HLSL for a shader; empty and Error set when it uses something the
// translator doesn't know yet.
// Textures: when given, the texture fetch constants the shader samples and their dimensions
// (0 1D, 1 2D, 2 3D, 3 cube), for the renderer to bind.
// Vertex_fetches: when given, the vertex fetch constants it reads (0-95).
std::string translate_hlsl(const uint32_t* words, size_t count, ShaderType type, std::string* error = nullptr,
                           std::vector<std::pair<uint32_t, uint32_t>>* textures = nullptr,
                           std::vector<uint32_t>* vertex_fetches = nullptr);

// (this thread's next translations: every texture fetch at the top level,
// no gradient operations - for a shader fxc refused with them)
void set_no_gradients(bool on);
}  // namespace xenos
