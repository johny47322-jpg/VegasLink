// d3d11.cpp - the Direct3D 11 renderer (see d3d11.h).
#include "d3d11.h"
#include "../runtime/runtime.h"

#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <tuple>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "soft.h"
#include "xenos_interp.h"
#include "xenos_shader.h"
#include "xenos_texture.h"

// (the runtime's GPU: the display's gamma ramp the game set)
uint32_t gpu_gamma_ramp(bool pwl, float* out_rgb1024x4);
uint32_t gpu_gamma_generation();

namespace d3d {
namespace {

uint8_t* g_guest;
const uint8_t* phys() { return g_guest + 0xA0000000u; }
HWND g_hwnd;
ID3D11Device* g_dev;
ID3D11DeviceContext* g_ctx;
ID3D11DeviceContext1* g_ctx1 = nullptr;   // (Direct3D 11.1: constant buffers bound at offsets)
ID3D11Buffer* g_cring = nullptr;
uint64_t g_util_binds = 0;                // (b0 taken by the utility passes: the draws bind theirs again)          // (the constants of every draw, one after another)
IDXGISwapChain* g_swap;
bool g_ok = false;
std::atomic<uint32_t> g_shaders_failed{0};
uint32_t g_draws_skipped = 0;
uint64_t g_shown = 0;

// Where the frame's time goes (in the title): the renderer's own CPU time by
// section, and the GPU's time for a frame from timestamp queries.
enum Prof { P_DRAW, P_VERTEX, P_TEXTURE, P_INDEX, P_CONST, P_RESOLVE, P_PRESENT, P_EDRAM, P_COUNT };
double g_prof[P_COUNT] = {};
std::map<std::string, std::pair<double, uint32_t>> g_gpu_by_shader;   // (the dumped frame: GPU ms and draws, by pixel shader and target)
uint64_t g_prof_frames = 0;
double g_gpu_ms = 0;
uint32_t g_gpu_samples = 0;
double qpc_ms() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}
// The GPU's time by kind of work, from timestamps where the kind changes
// (read back a few frames later): what the frame's GPU time is spent on.
enum Seg { S_SCENE, S_MASK, S_MOTION, S_SHADOW, S_OTHER, S_RESOLVE, S_EDRAM, S_CLEAR, S_COUNT };
const char* const SEG_NAMES[S_COUNT] = {"scene", "light mask+post", "motion", "shadow+bloom", "other", "resolves", "EDRAM conv", "clears"};
constexpr int SEG_MAX = 2048;
struct SegFrame { ID3D11Query* q[SEG_MAX] = {}; int8_t cat[SEG_MAX] = {}; int n = 0; ID3D11Query* dj = nullptr; bool live = false; };
SegFrame g_seg[4];
uint32_t g_seg_at = 0;
int g_seg_cat = S_OTHER;
double g_seg_ms[S_COUNT] = {};
uint32_t g_seg_frames = 0;
void seg(int cat) {
    if (cat == g_seg_cat) return;
    SegFrame& f = g_seg[g_seg_at & 3];
    if (f.dj && f.live && f.n < SEG_MAX) {
        g_ctx->End(f.q[f.n]);
        f.cat[f.n] = (int8_t)g_seg_cat;
        f.n++;
    }
    g_seg_cat = cat;
}
struct SegScope {
    int prev;
    explicit SegScope(int c) : prev(g_seg_cat) { seg(c); }
    ~SegScope() { seg(prev); }
};
struct Timed {
    Prof p;
    double t0;
    explicit Timed(Prof q) : p(q), t0(qpc_ms()) {}
    ~Timed() { g_prof[p] += qpc_ms() - t0; }
};

// VEGAS_TIME_DRAWS=1: every 300 frames one frame with a GPU timestamp after
// each draw, resolve and conversion - nothing waited for, so each one's time
// is what it added to the GPU's work as it really runs - read back a few
// frames later and the costliest logged
struct TStamp { char label[96]; };
struct TDraws {
    ID3D11Query* dj = nullptr;
    std::vector<ID3D11Query*> q;
    std::vector<TStamp> labels;
    int n = 0;
    bool on = false, pending = false;
    uint64_t frame = 0;
};
TDraws g_td;
bool td_enabled() { static const bool on = getenv("VEGAS_TIME_DRAWS") != nullptr; return on; }   // (read after vegaslink.env is)
void tstamp(const char* fmt, ...) {
    if (!g_td.on || g_td.n >= (int)g_td.q.size()) return;
    g_ctx->End(g_td.q[g_td.n]);
    va_list a;
    va_start(a, fmt);
    vsnprintf(g_td.labels[g_td.n].label, sizeof g_td.labels[g_td.n].label, fmt, a);
    va_end(a);
    g_td.n++;
}

uint64_t fnv(const void* p, size_t n, uint64_t h = 1469598103934665603ull) {
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}
float as_float(uint32_t v) {
    float f;
    memcpy(&f, &v, 4);
    return f;
}

// --------------------------------------------------------- the compiler --
using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                   ID3DBlob**, ID3DBlob**);
CompileFn g_compile;

ID3DBlob* compile(const std::string& src, const char* profile, const char* what, bool optimized = false) {
    if (!g_compile) return nullptr;
    ID3DBlob *code = nullptr, *err = nullptr;
    if (optimized) {
        // (the second, optimized compile: see shader_optimizer)
        const HRESULT hr = g_compile(src.data(), src.size(), what, nullptr, nullptr, "main", profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
        if (err) err->Release();
        return SUCCEEDED(hr) ? code : nullptr;
    }
    // (shaders with jumps or loops, run as a loop over an if chain, take fxc
    // minutes to optimize: those are compiled without)
    // (and the others with the least: a mission brings in a hundred or more,
    // and the game draws nothing with a shader until it's compiled)
    const UINT flags = src.find("uint npc") != std::string::npos ? D3DCOMPILE_SKIP_OPTIMIZATION : D3DCOMPILE_OPTIMIZATION_LEVEL0;
    const HRESULT hr = g_compile(src.data(), src.size(), what, nullptr, nullptr, "main", profile, flags, 0, &code, &err);
    if (FAILED(hr)) {
        const char* msg = err ? (const char*)err->GetBufferPointer() : "?";
        log_info("d3d11: %s didn't compile: %.600s", what, msg);
        static int dumped = 0;
        if (dumped++ < 8) {                          // (the first few failures, for fixing the translator: the errors on top)
            char path[64];
            snprintf(path, sizeof path, "vegaslink_shader_%d.hlsl", dumped);
            if (FILE* f = fopen(path, "w")) {
                fprintf(f, "/* %s */\n", msg);
                fwrite(src.data(), 1, src.size(), f);
                fclose(f);
            }
        }
        if (err) err->Release();
        return nullptr;
    }
    if (err) err->Release();
    return code;
}

// the geometry shader for rectangle lists: three corners in, the rectangle (two triangles) out
const char* const RECT_GS = R"(
struct XenosInterp { float4 pos : SV_Position; float4 o[16] : TEXCOORD0; };
[maxvertexcount(4)]
void main(triangle XenosInterp v[3], inout TriangleStream<XenosInterp> s) {
    // the corner where the other two meet at a right angle; the fourth is opposite it
    float2 p0 = v[0].pos.xy / v[0].pos.w, p1 = v[1].pos.xy / v[1].pos.w, p2 = v[2].pos.xy / v[2].pos.w;
    float d0 = abs(dot(p1 - p0, p2 - p0)), d1 = abs(dot(p0 - p1, p2 - p1)), d2 = abs(dot(p0 - p2, p1 - p2));
    uint c = d0 <= d1 && d0 <= d2 ? 0 : (d1 <= d2 ? 1 : 2);
    XenosInterp a = v[c], b = v[(c + 1) % 3], d = v[(c + 2) % 3], e;
    e.pos = b.pos + d.pos - a.pos;
    [unroll] for (int i = 0; i < 16; i++) e.o[i] = b.o[i] + d.o[i] - a.o[i];
    s.Append(b); s.Append(a); s.Append(e); s.Append(d);
}
)";
ID3D11GeometryShader* g_rect_gs;

// ------------------------------------------------------------ shaders --
struct Shader {
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    std::vector<std::pair<uint32_t, uint32_t>> textures;
    std::vector<uint32_t> vfetch;
    std::vector<uint32_t> words;
    bool failed = false;
    std::atomic<int> state{0};          // 0 compiling, 1 ready, 2 failed (set by the compiling threads)
    bool started = false;
    uint64_t id = 0;                    // (fnv of its words: the hash the logs and dumps name it by)
    std::vector<uint8_t> vs_code;       // (a vertex shader's bytecode: the dumped frame's vertex check streams it out)
};

// Shaders compile on threads of their own: fxc can take seconds on a big
// one, and the game (whose GPU thread this is) would stop meanwhile - the
// window went "Not Responding" on a loading screen. Draws skip a shader
// until it's ready.
struct CompileJob { Shader* s; std::string src; bool pixel; };
// Then each again, optimized, on a thread of its own, and swapped in when
// done (kept in the cache too): the quick compile has fxc optimize little or
// nothing, which leaves the GPU a lot of needless work. One thread, so the
// quick compiles a level brings in aren't kept waiting behind slow ones.
std::mutex g_opt_lock;
std::condition_variable g_opt_cv;
std::deque<CompileJob> g_opt_queue;
std::atomic<uint32_t> g_optimized{0}, g_opt_pending{0};
void shader_optimizer();
std::mutex g_compile_lock;
std::condition_variable g_compile_cv;
std::deque<CompileJob> g_compile_queue;
std::atomic<uint32_t> g_compiling{0};
void compile_worker();
void compile_async(Shader* s, std::string src, bool pixel) {
    static std::once_flag started;
    std::call_once(started, [] {
        const unsigned n = std::max(1u, std::min(4u, std::thread::hardware_concurrency() / 2));
        for (unsigned i = 0; i < n; i++) std::thread(compile_worker).detach();
    });
    g_compiling++;
    {
        std::lock_guard<std::mutex> lk(g_compile_lock);
        g_compile_queue.push_back({s, std::move(src), pixel});
    }
    g_compile_cv.notify_one();
}
std::unordered_map<uint64_t, Shader> g_shaders;
Shader* g_vs = nullptr;
Shader* g_ps = nullptr;

Shader* shader_for(uint32_t type, const uint32_t* words, uint32_t count) {
    const uint64_t h = fnv(words, count * 4, 1469598103934665603ull ^ type);
    Shader& s = g_shaders[h];
    if (s.started || s.failed) return &s;
    s.words.assign(words, words + count);
    s.id = fnv(words, count * 4);
    std::string err;
    const std::string src = xenos::translate_hlsl(words, count, type == 1 ? xenos::ShaderType::Pixel : xenos::ShaderType::Vertex,
                                                  &err, &s.textures, &s.vfetch);
    if (src.empty()) {
        log_info("d3d11: a %s shader isn't translated: %s", type == 1 ? "pixel" : "vertex", err.c_str());
        s.failed = true;
        g_shaders_failed++;
        return &s;
    }
    s.started = true;
    compile_async(&s, src, type == 1);
    return &s;
}

void compile_worker() {
    for (;;) {
        CompileJob j;
        {
            std::unique_lock<std::mutex> lk(g_compile_lock);
            g_compile_cv.wait(lk, [] { return !g_compile_queue.empty(); });
            j = std::move(g_compile_queue.front());
            g_compile_queue.pop_front();
        }
        // compiled shaders are kept in vegaslink_shaders\ (by their source's
        // hash): the next run starts with them
        const uint64_t key = fnv(j.src.data(), j.src.size(), j.pixel ? 0x9E3779B97F4A7C15ull : 0xC2B2AE3D27D4EB4Full);
        char path[96];
        snprintf(path, sizeof path, "vegaslink_shaders\\%016llx.dxbc", (unsigned long long)key);
        std::vector<uint8_t> bytes;
        if (FILE* f = fopen(path, "rb")) {
            fseek(f, 0, SEEK_END);
            const long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (n > 0) {
                bytes.resize((size_t)n);
                if (fread(bytes.data(), 1, bytes.size(), f) != bytes.size()) bytes.clear();
            }
            fclose(f);
        }
        if (bytes.empty()) {
            ID3DBlob* code = compile(j.src, j.pixel ? "ps_5_0" : "vs_5_0", j.pixel ? "pixel shader" : "vertex shader");
            if (!code && j.pixel && j.src.find(".SampleBias(") != std::string::npos) {
                // (fxc refused the mip-level fetches - gradients in flow it
                // can't flatten: again with every fetch at the top level, kept
                // under the first source's name)
                xenos::set_no_gradients(true);
                std::string err;
                const std::string flat = xenos::translate_hlsl(j.s->words.data(), j.s->words.size(), xenos::ShaderType::Pixel, &err,
                                                               nullptr, nullptr);
                xenos::set_no_gradients(false);
                if (!flat.empty()) {
                    log_info("d3d11: a pixel shader again without mip-level fetches");
                    code = compile(flat, "ps_5_0", "pixel shader (top-level fetches)");
                }
            }
            if (code) {
                const uint8_t* b = (const uint8_t*)code->GetBufferPointer();
                bytes.assign(b, b + code->GetBufferSize());
                code->Release();
                CreateDirectoryA("vegaslink_shaders", nullptr);
                if (FILE* f = fopen(path, "wb")) {
                    fwrite(bytes.data(), 1, bytes.size(), f);
                    fclose(f);
                }
            }
        }
        bool ok = false;
        if (!bytes.empty()) {                    // (creating shaders: the device is free-threaded)
            if (j.pixel) ok = SUCCEEDED(g_dev->CreatePixelShader(bytes.data(), bytes.size(), nullptr, &j.s->ps));
            else {
                ok = SUCCEEDED(g_dev->CreateVertexShader(bytes.data(), bytes.size(), nullptr, &j.s->vs));
                if (ok) j.s->vs_code = bytes;
            }
        }
        if (!ok) g_shaders_failed++;
        j.s->state = ok ? 1 : 2;
        g_compiling--;
        // (straight-line shaders only: optimized, the ones that jump and loop -
        // skinning - came out wrong, characters in black triangles)
        if (ok && getenv("VEGAS_OPTIMIZE") && j.src.find("uint npc") == std::string::npos) {   // (off: still black triangles now and then)
            static std::once_flag started;
            std::call_once(started, [] { std::thread(shader_optimizer).detach(); });
            g_opt_pending++;
            std::lock_guard<std::mutex> lk(g_opt_lock);
            g_opt_queue.push_back(std::move(j));
            g_opt_cv.notify_one();
        }
    }
}

void shader_optimizer() {
    for (;;) {
        CompileJob j;
        {
            std::unique_lock<std::mutex> lk(g_opt_lock);
            g_opt_cv.wait(lk, [] { return !g_opt_queue.empty(); });
            j = std::move(g_opt_queue.front());
            g_opt_queue.pop_front();
        }
        const uint64_t key = fnv(j.src.data(), j.src.size(), j.pixel ? 0x0F7E3A1D2B4C5968ull : 0x6A09E667F3BCC908ull);
        char path[96];
        snprintf(path, sizeof path, "vegaslink_shaders\\%016llx.opt.dxbc", (unsigned long long)key);
        std::vector<uint8_t> bytes;
        if (FILE* f = fopen(path, "rb")) {
            fseek(f, 0, SEEK_END);
            const long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (n > 0) {
                bytes.resize((size_t)n);
                if (fread(bytes.data(), 1, bytes.size(), f) != bytes.size()) bytes.clear();
            }
            fclose(f);
        }
        if (bytes.empty()) {
            if (ID3DBlob* code = compile(j.src, j.pixel ? "ps_5_0" : "vs_5_0", "optimized shader", true)) {
                const uint8_t* b = (const uint8_t*)code->GetBufferPointer();
                bytes.assign(b, b + code->GetBufferSize());
                code->Release();
                if (FILE* f = fopen(path, "wb")) {
                    fwrite(bytes.data(), 1, bytes.size(), f);
                    fclose(f);
                }
            }
        }
        // (swapped in; the quick one left alive - a draw may be using it now)
        if (!bytes.empty()) {
            if (j.pixel) {
                ID3D11PixelShader* p = nullptr;
                if (SUCCEEDED(g_dev->CreatePixelShader(bytes.data(), bytes.size(), nullptr, &p))) { j.s->ps = p; g_optimized++; }
            } else {
                ID3D11VertexShader* v = nullptr;
                if (SUCCEEDED(g_dev->CreateVertexShader(bytes.data(), bytes.size(), nullptr, &v))) { j.s->vs = v; g_optimized++; }
            }
        }
        g_opt_pending--;
    }
}

// ---------------------------------------------------- render targets --
DXGI_FORMAT color_dxgi(uint32_t f) {
    switch (f) {
        case 0: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case 1: return DXGI_FORMAT_R8G8B8A8_UNORM;            // (gamma: the shader's values as they are, for now)
        case 2: case 10: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case 3: case 12: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case 4: return DXGI_FORMAT_R16G16_UNORM;
        case 5: return DXGI_FORMAT_R16G16B16A16_UNORM;
        case 6: return DXGI_FORMAT_R16G16_FLOAT;
        case 7: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case 14: return DXGI_FORMAT_R32_FLOAT;
        case 15: return DXGI_FORMAT_R32G32_FLOAT;
        default: return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

constexpr uint32_t RT_HEIGHT = 2048;               // (samples: an EDRAM surface has no height of its own)

// An EDRAM surface: a render target (or depth buffer) the size of its row
// length in samples by RT_HEIGHT, keyed by EDRAM base, row length, format.
// Depth buffers are typeless, so resolves can read them.
struct Surface {
    ID3D11Texture2D* tex = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    uint32_t width = 0;                             // samples
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};
std::map<std::tuple<uint32_t, uint32_t, uint32_t, bool>, Surface> g_surfaces;   // (base, samples a row, format, depth)

Surface& surface(uint32_t base, uint32_t width, uint32_t format, bool depth) {
    // (keyed by the Direct3D format: the game draws the scene as 2_10_10_10_FLOAT
    // and resolves the same EDRAM as 2_10_10_10_FLOAT_AS_16_16_16_16, one texture here)
    // (depth: Format is RB_DEPTH_INFO's - 0 24-bit fraction, 1 20e4 float.
    // The float kind is a 32-bit float buffer here: as a 24-bit fraction the
    // far depths were steps, and the sun's shadow test drew them as stripes)
    Surface& s = g_surfaces[{base, width, depth ? format : (uint32_t)color_dxgi(format), depth}];
    if (s.tex) return s;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = std::max(width, 1u);
    td.Height = RT_HEIGHT;
    td.MipLevels = 1;
    td.ArraySize = 1;
    const bool float_depth = depth && format == 1 && !getenv("VEGAS_D24_ONLY");
    td.Format = depth ? (float_depth ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS) : color_dxgi(format);
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET);
    if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &s.tex))) return s;
    if (depth) {
        D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = float_depth ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D24_UNORM_S8_UINT;
        dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        g_dev->CreateDepthStencilView(s.tex, &dv, &s.dsv);
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = float_depth ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        g_dev->CreateShaderResourceView(s.tex, &sv, &s.srv);
    } else {
        g_dev->CreateRenderTargetView(s.tex, nullptr, &s.rtv);
        g_dev->CreateShaderResourceView(s.tex, nullptr, &s.srv);
    }
    s.width = td.Width;
    s.format = td.Format;
    return s;
}

// One EDRAM, several textures: the console's EDRAM is one memory, and a game
// draws into the same tiles in one format and then another (the sun's light
// mask, drawn as 8_8_8_8 over tiles the motion pass had just written as
// 16_16_FLOAT, read back channels the passes never wrote here). Each surface
// here is a texture of its own, so the 32-bit colour surfaces at one base and
// row length keep an owner - the one last drawn, cleared or resolved - and a
// surface taking over gets the owner's contents converted bit for bit
// (through the packed 32-bit word the EDRAM holds).
int edram_kind(DXGI_FORMAT f, uint32_t xfmt) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM: return 0;
        case DXGI_FORMAT_R10G10B10A2_UNORM: return 1;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return (xfmt == 3 || xfmt == 12) ? 2 : -1;   // (7e3: 32-bit; 16_16_16_16_FLOAT is 64)
        case DXGI_FORMAT_R16G16_UNORM: return 3;
        case DXGI_FORMAT_R16G16_FLOAT: return 4;
        case DXGI_FORMAT_R32_FLOAT: return 5;
        default: return -1;
    }
}
struct Owner { Surface* s = nullptr; int kind = -1; };
std::map<std::pair<uint32_t, uint32_t>, Owner> g_owners;     // (base, samples a row)
void edram_convert(Surface& from, int from_kind, Surface& to, int to_kind);
Surface& use_color(uint32_t base, uint32_t width, uint32_t xfmt, bool converting = true) {
    Surface& s = surface(base, width, xfmt, false);
    const int kind = edram_kind(s.format, xfmt);
    Owner& o = g_owners[{base, width}];
    if (converting && o.s && o.s != &s && o.kind >= 0 && kind >= 0) edram_convert(*o.s, o.kind, s, kind);
    o.s = &s;
    o.kind = kind;
    return s;
}

// Resolve destinations: textures standing for the guest memory a resolve
// writes (from Base, Pitch texels a row, Height rows), so draws that
// sample that memory sample the texture. A resolve into the middle of one
// (predicated tiling resolves each tile at its rows' address) lands in it.
struct Resolved {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    uint32_t base = 0, pitch = 0, height = 0, bytes = 0, xformat = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    size_t size() const { return (size_t)((pitch + 31) & ~31u) * ((height + 31) & ~31u) * bytes; }
    // (copies of its top-left corner, for textures that fetch a smaller size
    // than the resolve's pitch: a 432x240 bloom in a 448-wide texture sampled
    // whole came out shifted - ghost copies of the city)
    struct Crop { uint32_t w, h, version; ID3D11Texture2D* tex; ID3D11ShaderResourceView* srv; int which; };
    std::vector<Crop> crops;
    uint32_t version = 0;
    uint64_t mem_hash = 0;          // (the guest memory under it when resolved: see resolved_at)
    // (a depth resolve - 24_8 or 24_8_FLOAT, a float here - as the 8_8_8_8
    // texels the same memory holds on the 360: the packed word. The light
    // shader reads the depth both ways and decodes the bytes itself; given
    // the float, its decode wrapped round with depth - bands of light)
    ID3D11Texture2D* packed_tex = nullptr;
    ID3D11ShaderResourceView* packed_srv = nullptr;
    ID3D11RenderTargetView* packed_rtv = nullptr;
    // (and the other way round: depth resolved into 8_8_8_8 - the packed word,
    // as the game asks - also kept as the depth itself, for the shaders that
    // fetch the same memory as 24_8: given the bytes, they read one byte of
    // the depth, which wraps every 256 steps - the bands of sunlight)
    ID3D11Texture2D* depth_tex = nullptr;
    ID3D11ShaderResourceView* depth_srv = nullptr;
    ID3D11RenderTargetView* depth_rtv = nullptr;
    void release() {
        if (depth_tex) { depth_rtv->Release(); depth_srv->Release(); depth_tex->Release(); depth_tex = nullptr; }
        if (packed_tex) { packed_rtv->Release(); packed_srv->Release(); packed_tex->Release(); packed_tex = nullptr; }
        rtv->Release(); srv->Release(); tex->Release();
        for (Crop& c : crops) { c.srv->Release(); c.tex->Release(); }
        crops.clear();
    }
};
std::vector<Resolved> g_resolved;

// A sample of the guest memory a resolve covers. Resolves aren't written to
// guest memory here, so it stays as it was - until the game puts something
// else there: a texture loaded into memory an old resolve once covered was
// drawn with the resolve's picture instead (blue doors and balconies: a
// resolved bloom or sky where the paint texture had been loaded).
uint64_t memory_sample(uint32_t base, size_t bytes) {
    uint64_t h = 1469598103934665603ull;
    const size_t step = std::max<size_t>(4, (bytes / 64) & ~size_t(3));
    for (size_t at = 0; at + 4 <= bytes && base + at + 4 <= 0x20000000u; at += step) {
        uint32_t v;
        memcpy(&v, g_guest + 0xA0000000u + base + at, 4);
        h = (h ^ v) * 1099511628211ull;
    }
    return h;
}
Resolved* resolved_at(uint32_t address, bool checked = false) {
    // (one resolved at exactly that address first: the game reuses addresses
    // inside a bigger, earlier resolve's range for smaller ones)
    Resolved* found = nullptr;
    for (Resolved& r : g_resolved)
        if (r.base == address) { found = &r; break; }
    if (!found)
        for (Resolved& r : g_resolved)
            if (address >= r.base && address < r.base + r.size()) { found = &r; break; }
    // (a texture's lookup: the memory since rewritten by the game is the game's again)
    if (found && checked && memory_sample(found->base, found->size()) != found->mem_hash) {
        found->release();
        *found = g_resolved.back();
        g_resolved.pop_back();
        return nullptr;
    }
    return found;
}

// VEGAS_D3D_DUMP=N: every resolve of frame N (from the frame the game is
// in) saved as vegaslink_dump\NNN_<address>_<w>x<h>.png, for finding where a
// picture goes wrong
float half_bits(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? std::ldexp((float)m, -24) : e == 31 ? 65504.0f : std::ldexp((float)(m | 1024), (int)e - 25);
    return s ? -v : v;
}
// (VEGAS_D3D_DUMP=N, or F12 in the window: the next frame)
long g_dump_frame = getenv("VEGAS_D3D_DUMP") ? atol(getenv("VEGAS_D3D_DUMP")) : -1;
void dump_resolved(const Resolved& r, uint32_t index) {
    D3D11_TEXTURE2D_DESC td{};
    r.tex->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &st))) return;
    g_ctx->CopyResource(st, r.tex);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        std::vector<uint8_t> out((size_t)td.Width * td.Height * 4);
        for (uint32_t y = 0; y < td.Height; y++)
            for (uint32_t x = 0; x < td.Width; x++) {
                const uint8_t* p = (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
                float c[4] = {0, 0, 0, 1};
                switch (td.Format) {
                    case DXGI_FORMAT_R8G8B8A8_UNORM: for (int i = 0; i < 4; i++) c[i] = p[x * 4 + i] / 255.0f; break;
                    case DXGI_FORMAT_R16G16B16A16_FLOAT: for (int i = 0; i < 4; i++) { uint16_t h; memcpy(&h, p + x * 8 + i * 2, 2); c[i] = half_bits(h); } break;
                    case DXGI_FORMAT_R16G16_FLOAT: for (int i = 0; i < 2; i++) { uint16_t h; memcpy(&h, p + x * 4 + i * 2, 2); c[i] = half_bits(h); } break;
                    case DXGI_FORMAT_R16_FLOAT: { uint16_t h; memcpy(&h, p + x * 2, 2); c[0] = c[1] = c[2] = half_bits(h); break; }
                    case DXGI_FORMAT_R32_FLOAT: memcpy(&c[0], p + x * 4, 4); c[1] = c[2] = c[0]; break;
                    case DXGI_FORMAT_R32G32_FLOAT: memcpy(c, p + x * 8, 8); break;
                    case DXGI_FORMAT_R10G10B10A2_UNORM: {
                        uint32_t v; memcpy(&v, p + x * 4, 4);
                        c[0] = (v & 1023) / 1023.0f; c[1] = ((v >> 10) & 1023) / 1023.0f; c[2] = ((v >> 20) & 1023) / 1023.0f; c[3] = (v >> 30) / 3.0f;
                        break;
                    }
                    default: break;
                }
                for (int i = 0; i < 4; i++) {
                    const float v = std::isfinite(c[i]) ? c[i] : (i == 0 ? 1.0f : 0.0f);   // (NaN, infinity: red)
                    out[((size_t)y * td.Width + x) * 4 + i] = (uint8_t)std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f);
                }
                out[((size_t)y * td.Width + x) * 4 + 3] = 255;
            }
        g_ctx->Unmap(st, 0);
        CreateDirectoryA("vegaslink_dump", nullptr);
        char path[128];
        snprintf(path, sizeof path, "vegaslink_dump\\%03u_%08x_%ux%u_f%u.png", index, r.base, td.Width, td.Height, (unsigned)td.Format);
        soft::save_png(path, out, td.Width, td.Height);
    }
    st->Release();
}

DXGI_FORMAT resolve_dxgi(uint32_t xformat) {
    switch (xformat) {
        case xenos::k_2_10_10_10: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case xenos::k_16_16_16_16: return DXGI_FORMAT_R16G16B16A16_UNORM;
        case xenos::k_16_16_16_16_FLOAT: case xenos::k_16_16_16_16_EXPAND: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case xenos::k_16_16_FLOAT: case xenos::k_16_16_EXPAND: return DXGI_FORMAT_R16G16_FLOAT;
        case xenos::k_16_16: return DXGI_FORMAT_R16G16_UNORM;
        case xenos::k_16_FLOAT: case xenos::k_16_EXPAND: return DXGI_FORMAT_R16_FLOAT;
        case xenos::k_32_FLOAT: case xenos::k_24_8: case xenos::k_24_8_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case xenos::k_32_32_FLOAT: return DXGI_FORMAT_R32G32_FLOAT;
        case xenos::k_32_32_32_32_FLOAT: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        default: return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

// ------------------------------------------------------------ textures --
// Memory compared each frame by a sample (512 places), all of it every 120
// frames: hashing every texture and vertex buffer whole each frame was much of
// the frame time.
uint64_t hash_memory(const uint8_t* p, size_t n);
uint64_t sample_memory(const uint8_t* p, size_t n) {
    if (n <= 4096) return hash_memory(p, n);
    uint64_t h = 1469598103934665603ull ^ n;
    const size_t step = (n / 512) & ~size_t(7);
    for (size_t i = 0; i + 8 <= n; i += step) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        h = (h ^ v) * 1099511628211ull;
        h ^= h >> 29;
    }
    uint64_t v;
    memcpy(&v, p + n - 8, 8);
    return (h ^ v) * 1099511628211ull;
}
constexpr uint64_t FULL_CHECK_FRAMES = 120;
struct Texture {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    uint64_t content = 0, checked = ~0ull;            // (its memory's hash, and the frame it was last compared in)
    uint64_t sample = 0, full_at = 0;                 // (the sampled hash; the frame last compared whole)
};
std::unordered_map<uint64_t, Texture> g_textures;      // (by fetch constant)
uint64_t g_frame = 0;
uint32_t g_frame_draws = 0, g_frame_skipped0 = 0;

uint64_t hash_memory(const uint8_t* p, size_t n) {      // (8 bytes at a time: textures are large)
    uint64_t h = 1469598103934665603ull ^ n;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        h = (h ^ v) * 1099511628211ull;
        h ^= h >> 29;
    }
    for (; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

DXGI_FORMAT bc_format(xenos::TextureFormat f) {
    switch (f) {
        case xenos::k_DXT1: return DXGI_FORMAT_BC1_UNORM;
        case xenos::k_DXT2_3: return DXGI_FORMAT_BC2_UNORM;
        case xenos::k_DXT4_5: return DXGI_FORMAT_BC3_UNORM;
        case xenos::k_DXN: return DXGI_FORMAT_BC5_UNORM;
        case xenos::k_DXT5A: return DXGI_FORMAT_BC4_UNORM;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

// formats whose texels (in the order the software renderer reads them) Direct3D takes directly
DXGI_FORMAT direct_format(xenos::TextureFormat f) {
    switch (f) {
        case xenos::k_8: case xenos::k_8_A: case xenos::k_8_B: return DXGI_FORMAT_R8_UNORM;
        case xenos::k_8_8: return DXGI_FORMAT_R8G8_UNORM;
        case xenos::k_8_8_8_8: case xenos::k_8_8_8_8_A: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case xenos::k_2_10_10_10: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case xenos::k_16_16_16_16_FLOAT: case xenos::k_16_16_16_16_EXPAND: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case xenos::k_16_16_FLOAT: case xenos::k_16_16_EXPAND: return DXGI_FORMAT_R16G16_FLOAT;
        case xenos::k_16_FLOAT: case xenos::k_16_EXPAND: return DXGI_FORMAT_R16_FLOAT;
        case xenos::k_32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case xenos::k_16_16_16_16: return DXGI_FORMAT_R16G16B16A16_UNORM;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

uint32_t g_textures_made = 0, g_textures_mipped = 0;
ID3D11ShaderResourceView* gmem_texture(const uint32_t* fc, const xenos::TextureInfo& t);
ID3D11ShaderResourceView* texture_view_impl(const uint32_t* fc);
ID3D11ShaderResourceView* texture_view(const uint32_t* fc) {
    Timed t(P_TEXTURE);
    return texture_view_impl(fc);
}
ID3D11ShaderResourceView* texture_view_impl(const uint32_t* fc) {
    const xenos::TextureInfo t = xenos::decode_fetch_constant(fc);
    // (1D: as a 2D texture one texel high - the night vision's colour ramp)
    if ((t.dimension != xenos::Dimension::D2 && t.dimension != xenos::Dimension::D1) || !t.width || !t.height || t.width > 8192 ||
        t.height > 8192)
        return nullptr;
    const uint32_t base = t.base_address & 0x1FFFFFFF;
    // memory the GPU wrote: decoded from the guest memory buffer, as fetched
    if (ID3D11ShaderResourceView* g = gmem_texture(fc, t)) return g;
    // a texture the GPU resolved into: the resolve's texture
    if (Resolved* r = resolved_at(base, true)) {
        // (which of its forms: the depth as bytes, the depth itself, or as resolved)
        int which = 0;
        ID3D11Texture2D* src_tex = r->tex;
        ID3D11ShaderResourceView* src_srv = r->srv;
        if (t.format == xenos::k_8_8_8_8 && r->packed_srv && r->base == base) { which = 1; src_tex = r->packed_tex; src_srv = r->packed_srv; }
        else if ((t.format == xenos::k_24_8 || t.format == xenos::k_24_8_FLOAT) && r->depth_srv && r->base == base) {
            which = 2; src_tex = r->depth_tex; src_srv = r->depth_srv;
        }
        if (r->base != base || (t.width >= r->pitch && t.height >= r->height)) return src_srv;
        const uint32_t w = std::min(t.width, r->pitch), h = std::min(t.height, r->height);
        Resolved::Crop* c = nullptr;
        for (Resolved::Crop& k : r->crops)
            if (k.w == w && k.h == h && k.which == which) c = &k;
        if (!c) {
            D3D11_TEXTURE2D_DESC td{};
            src_tex->GetDesc(&td);
            td.Width = w;
            td.Height = h;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            Resolved::Crop n{w, h, ~0u, nullptr, nullptr, which};
            if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &n.tex))) return src_srv;
            g_dev->CreateShaderResourceView(n.tex, nullptr, &n.srv);
            r->crops.push_back(n);
            c = &r->crops.back();
        }
        if (c->version != r->version) {
            const D3D11_BOX box{0, 0, 0, w, h, 1};
            g_ctx->CopySubresourceRegion(c->tex, 0, 0, 0, 0, src_tex, 0, &box);
            c->version = r->version;
        }
        return c->srv;
    }
    const uint64_t key = fnv(fc, 24);
    // (in a dumped frame: each texture once, decoded and swizzled as the shader
    // sees it, named by its format, swizzle and signs - for colour mix-ups)
    if (g_dump_frame >= 0 && (long)g_frame == g_dump_frame && t.width <= 2048 && t.height <= 2048) {
        static std::set<uint64_t> saved;
        if (saved.size() < 1500 && saved.insert(key).second) {
            std::vector<uint8_t> px;
            uint32_t w = 0, h = 0;
            soft::decode_rgba8(fc, phys(), px, w, h);
            // (at most 256 a side: every texture of the frame, small)
            const uint32_t step = std::max(1u, std::max(w, h) / 256);
            const uint32_t ow = std::max(1u, w / step), oh = std::max(1u, h / step);
            std::vector<uint8_t> out((size_t)ow * oh * 4);
            for (uint32_t y = 0; y < oh; y++)
                for (uint32_t x = 0; x < ow; x++)
                    for (int k = 0; k < 4; k++) {
                        const uint32_t c = (t.swizzle >> (3 * k)) & 7;
                        const uint8_t* q = &px[((size_t)(y * step) * w + x * step) * 4];
                        out[((size_t)y * ow + x) * 4 + k] = k == 3 ? 255 : c < 4 ? q[c] : (c == 5 ? 255 : 0);
                    }
            CreateDirectoryA("vegaslink_dump", nullptr);
            char path[160];
            snprintf(path, sizeof path, "vegaslink_dump\\tex_%08x_f%u_sw%03x_s%u%u%u%u_%ux%u.png", base, (unsigned)t.format, t.swizzle,
                     t.sign[0], t.sign[1], t.sign[2], t.sign[3], w, h);
            soft::save_png(path, out, ow, oh);
            log_info("d3d11 texture %08x: %ux%u format %u, mips %u-%u at %08x (packed %u), fetch %08x %08x %08x %08x %08x %08x", base, w, h,
                     (unsigned)t.format, t.mip_min, t.mip_max, t.mip_address, t.packed_mips, fc[0], fc[1], fc[2], fc[3], fc[4], fc[5]);
        }
    }
    Texture& tx = g_textures[key];
    if (tx.srv && tx.checked == g_frame) return tx.srv;
    const xenos::FormatBlock fb = xenos::format_block(t.format);
    uint32_t bw = (t.width + fb.width - 1) / fb.width, bh = (t.height + fb.height - 1) / fb.height;
    uint32_t pitch = std::max(t.pitch / fb.width, bw);
    if (t.tiled) { pitch = (pitch + 31) & ~31u; bh = (bh + 31) & ~31u; }
    const size_t bytes = (size_t)pitch * bh * fb.bytes;
    if (base + bytes > 0x20000000u) return nullptr;
    tx.checked = g_frame;
    // (the mip levels too, wherever they are: a texture the game makes as it plays - a character's face, put
    // together from its parts - changes its levels as well, and a stale level shows the old face, or black)
    uint32_t mip_lo = 0, mip_hi = 0;
    {
        const std::vector<xenos::Level> lv = xenos::level_layout(t);
        for (size_t i = 1; i < lv.size(); i++) {
            const uint32_t addr = lv[i].address & 0x1FFFFFFF;
            const uint32_t lbh = (lv[i].height + fb.height - 1) / fb.height;
            const uint64_t end = addr + (uint64_t)lv[i].pitch_blocks * fb.bytes * ((lv[i].y0 + lbh + 31) & ~31u);
            if (!addr || end > 0x20000000u) break;
            if (!mip_lo || addr < mip_lo) mip_lo = addr;
            if (end > mip_hi) mip_hi = (uint32_t)end;
        }
        if (mip_lo >= base && mip_hi <= base + bytes) mip_lo = mip_hi = 0;    // (inside the base's span already)
    }
    const size_t mip_bytes = mip_hi > mip_lo ? mip_hi - mip_lo : 0;
    auto with_mips = [&](uint64_t h, bool full) {
        if (!mip_bytes) return h;
        const uint64_t m = full ? hash_memory(phys() + mip_lo, mip_bytes) : sample_memory(phys() + mip_lo, mip_bytes);
        return (h ^ (m + 0x9E3779B97F4A7C15ull)) * 1099511628211ull;
    };
    const uint64_t sample = with_mips(sample_memory(phys() + base, bytes), false);
    if (tx.srv && tx.sample == sample) {
        if (g_frame - tx.full_at < FULL_CHECK_FRAMES) return tx.srv;
        tx.full_at = g_frame;
        if (with_mips(hash_memory(phys() + base, bytes), true) == tx.content) return tx.srv;
    }
    const uint64_t content = with_mips(hash_memory(phys() + base, bytes), true);
    tx.sample = sample;
    tx.full_at = g_frame;
    if (tx.srv) { tx.srv->Release(); tx.tex->Release(); tx.srv = nullptr; tx.tex = nullptr; }
    tx.content = content;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = t.width;
    td.Height = t.height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    std::vector<uint8_t> data;
    const DXGI_FORMAT bc = bc_format(t.format);
    const DXGI_FORMAT direct = bc != DXGI_FORMAT_UNKNOWN ? DXGI_FORMAT_UNKNOWN : direct_format(t.format);
    if (bc != DXGI_FORMAT_UNKNOWN || direct != DXGI_FORMAT_UNKNOWN) {
        // the base and the game's own mip levels (as the 360 lays them out),
        // untiled: without them distant surfaces sparkle and shimmer
        std::vector<xenos::Level> lv = xenos::level_layout(t);
        static const bool no_mips = getenv("VEGAS_NO_MIPS") != nullptr;
        if (no_mips || (bc != DXGI_FORMAT_UNKNOWN && ((t.width & 3) || (t.height & 3)))) lv.resize(1);
        std::vector<std::vector<uint8_t>> levels;
        std::vector<D3D11_SUBRESOURCE_DATA> inits;
        for (size_t i = 0; i < lv.size(); i++) {
            const xenos::Level& l = lv[i];
            const uint32_t addr = l.address & 0x1FFFFFFF;
            const uint32_t lbh = (l.height + fb.height - 1) / fb.height;
            const uint64_t extent = (uint64_t)l.pitch_blocks * fb.bytes * (((l.y0 + lbh + 31) & ~31u));
            if (i > 0 && (!addr || addr + extent > 0x20000000u)) break;
            levels.push_back(xenos::untile_at(phys() + addr, t, l));
            const uint32_t lbw = (l.width + fb.width - 1) / fb.width;
            inits.push_back({levels.back().data(), lbw * fb.bytes, 0});
        }
        td.Format = bc != DXGI_FORMAT_UNKNOWN ? bc : direct;
        if (bc != DXGI_FORMAT_UNKNOWN) {
            td.Width = (t.width + 3) & ~3u;
            td.Height = (t.height + 3) & ~3u;
        }
        td.MipLevels = (UINT)levels.size();
        if (FAILED(g_dev->CreateTexture2D(&td, inits.data(), &tx.tex))) {
            // (a level the device refused: the base alone)
            td.MipLevels = 1;
            if (FAILED(g_dev->CreateTexture2D(&td, inits.data(), &tx.tex))) return nullptr;
        }
        if (levels.size() > 1) g_textures_mipped++;
    } else {
        uint32_t w, h;
        soft::decode_rgba8(fc, phys(), data, w, h);
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        init.SysMemPitch = w * 4;
        init.pSysMem = data.data();
        const bool mips = xenos::level_layout(t).size() > 1 && !getenv("VEGAS_NO_MIPS");
        if (mips) {
            // (decoded here: the levels made by the GPU from the base)
            td.MipLevels = 0;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
            if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &tx.tex))) return nullptr;
            g_ctx->UpdateSubresource(tx.tex, 0, nullptr, data.data(), w * 4, 0);
            g_dev->CreateShaderResourceView(tx.tex, nullptr, &tx.srv);
            g_ctx->GenerateMips(tx.srv);
            g_textures_made++;
            return tx.srv;
        }
        if (FAILED(g_dev->CreateTexture2D(&td, &init, &tx.tex))) return nullptr;
    }
    g_dev->CreateShaderResourceView(tx.tex, nullptr, &tx.srv);
    g_textures_made++;
    return tx.srv;
}

std::unordered_map<uint64_t, ID3D11SamplerState*> g_samplers;
ID3D11SamplerState* sampler_for(const uint32_t* fc) {
    const xenos::TextureInfo t = xenos::decode_fetch_constant(fc);
    // (Xenos clamp modes: repeat, mirrored repeat, clamp to edge, mirror-clamp to edge, clamp to halfway,
    // mirror-clamp to halfway, clamp to border, mirror-clamp to border)
    auto mode = [](uint32_t c) {
        switch (c) {
            case 0: return D3D11_TEXTURE_ADDRESS_WRAP;
            case 1: return D3D11_TEXTURE_ADDRESS_MIRROR;
            case 2: case 4: return D3D11_TEXTURE_ADDRESS_CLAMP;
            case 3: case 5: return D3D11_TEXTURE_ADDRESS_MIRROR_ONCE;
            default: return D3D11_TEXTURE_ADDRESS_BORDER;
        }
    };
    // the border colour (fetch constant dword 5, bits 0-1): 0 black, 1 white, 2 and 3 black in YCbCr
    // orders. Always black before: the projected shadows' textures are clamped to a white border - lit -
    // and the floor past a shadow's edge came out a black slab.
    const uint32_t border = fc[5] & 3;
    const bool linear = t.mag_filter == 1 || t.min_filter == 1;
    // the mip filter: point, linear, the base level only (2); the fetch
    // constant's anisotropy (1:1 .. 16:1) and LOD bias (1/32 steps)
    const uint32_t mipf = t.mip_filter, aniso = t.aniso >= 2 && t.aniso <= 5 ? (1u << (t.aniso - 1)) : 0;
    int bias = (int)((fc[4] >> 12) & 0x3FF);
    if (bias & 0x200) bias -= 0x400;
    const uint64_t key = (uint64_t)t.clamp[0] | (uint64_t)t.clamp[1] << 4 | (uint64_t)t.clamp[2] << 8 | (uint64_t)linear << 12 |
                         (uint64_t)mipf << 13 | (uint64_t)aniso << 16 | (uint64_t)(bias & 0x3FF) << 24 | (uint64_t)border << 34;
    ID3D11SamplerState*& s = g_samplers[key];
    if (s) return s;
    D3D11_SAMPLER_DESC sd{};
    if (aniso && linear) {
        sd.Filter = D3D11_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = aniso;
    } else if (linear) {
        sd.Filter = mipf == 0 ? D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    } else {
        sd.Filter = mipf == 1 ? D3D11_FILTER_MIN_MAG_POINT_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
    }
    sd.AddressU = mode(t.clamp[0]);
    sd.AddressV = mode(t.clamp[1]);
    sd.AddressW = mode(t.clamp[2]);
    if (border == 1) for (float& c : sd.BorderColor) c = 1.0f;
    sd.MipLODBias = bias / 32.0f;
    sd.MinLOD = (float)t.mip_min;
    sd.MaxLOD = mipf == 2 ? (float)t.mip_min : D3D11_FLOAT32_MAX;
    g_dev->CreateSamplerState(&sd, &s);
    return s;
}

// -------------------------------------------------------------- state --
D3D11_BLEND blend(uint32_t f) {
    switch (f) {
        case 0: return D3D11_BLEND_ZERO;
        case 1: return D3D11_BLEND_ONE;
        case 4: return D3D11_BLEND_SRC_COLOR;
        case 5: return D3D11_BLEND_INV_SRC_COLOR;
        case 6: return D3D11_BLEND_SRC_ALPHA;
        case 7: return D3D11_BLEND_INV_SRC_ALPHA;
        case 8: return D3D11_BLEND_DEST_COLOR;
        case 9: return D3D11_BLEND_INV_DEST_COLOR;
        case 10: return D3D11_BLEND_DEST_ALPHA;
        case 11: return D3D11_BLEND_INV_DEST_ALPHA;
        case 12: case 14: return D3D11_BLEND_BLEND_FACTOR;
        case 13: case 15: return D3D11_BLEND_INV_BLEND_FACTOR;
        case 16: return D3D11_BLEND_SRC_ALPHA_SAT;
        default: return D3D11_BLEND_ONE;
    }
}
D3D11_BLEND alpha_blend(uint32_t f) {         // (colour factors aren't allowed for alpha)
    switch (f) {
        case 4: return D3D11_BLEND_SRC_ALPHA;
        case 5: return D3D11_BLEND_INV_SRC_ALPHA;
        case 8: return D3D11_BLEND_DEST_ALPHA;
        case 9: return D3D11_BLEND_INV_DEST_ALPHA;
        default: return blend(f);
    }
}
D3D11_BLEND_OP blend_op(uint32_t f) {
    switch (f) {
        case 1: return D3D11_BLEND_OP_SUBTRACT;
        case 2: return D3D11_BLEND_OP_MIN;
        case 3: return D3D11_BLEND_OP_MAX;
        case 4: return D3D11_BLEND_OP_REV_SUBTRACT;
        default: return D3D11_BLEND_OP_ADD;
    }
}
std::unordered_map<uint64_t, ID3D11BlendState*> g_blends;
ID3D11BlendState* blend_state(const uint32_t* regs) {
    const uint32_t bc = regs[0x2201], mask = regs[0x2104];
    const uint64_t key = (uint64_t)bc << 32 | (mask & 0xFFFF);
    ID3D11BlendState*& s = g_blends[key];
    if (s) return s;
    D3D11_BLEND_DESC bd{};
    bd.IndependentBlendEnable = TRUE;
    for (int i = 0; i < 4; i++) {
        D3D11_RENDER_TARGET_BLEND_DESC& r = bd.RenderTarget[i];
        r.SrcBlend = blend(bc & 31);
        r.BlendOp = blend_op((bc >> 5) & 7);
        r.DestBlend = blend((bc >> 8) & 31);
        r.SrcBlendAlpha = alpha_blend((bc >> 16) & 31);
        r.BlendOpAlpha = blend_op((bc >> 21) & 7);
        r.DestBlendAlpha = alpha_blend((bc >> 24) & 31);
        r.BlendEnable = !(r.SrcBlend == D3D11_BLEND_ONE && r.DestBlend == D3D11_BLEND_ZERO && r.BlendOp == D3D11_BLEND_OP_ADD &&
                          r.SrcBlendAlpha == D3D11_BLEND_ONE && r.DestBlendAlpha == D3D11_BLEND_ZERO &&
                          r.BlendOpAlpha == D3D11_BLEND_OP_ADD);
        r.RenderTargetWriteMask = (mask >> (4 * i)) & 0xF;
    }
    g_dev->CreateBlendState(&bd, &s);
    return s;
}
// RB_DEPTHCONTROL: stencil enable (0), z enable (1), z write (2), z function
// (4-6), back-face stencil enable (7), then the front stencil's function,
// fail, pass and depth-fail operations (8-19) and the back's (20-31);
// RB_STENCILREFMASK 0x210D: reference, read mask (8-15), write mask (16-23)
D3D11_STENCIL_OP stencil_op(uint32_t op) {
    switch (op & 7) {
        case 0: return D3D11_STENCIL_OP_KEEP;
        case 1: return D3D11_STENCIL_OP_ZERO;
        case 2: return D3D11_STENCIL_OP_REPLACE;
        case 3: return D3D11_STENCIL_OP_INCR_SAT;
        case 4: return D3D11_STENCIL_OP_DECR_SAT;
        case 5: return D3D11_STENCIL_OP_INVERT;
        case 6: return D3D11_STENCIL_OP_INCR;
        default: return D3D11_STENCIL_OP_DECR;
    }
}
D3D11_COMPARISON_FUNC compare_func(uint32_t f) { return (D3D11_COMPARISON_FUNC)(D3D11_COMPARISON_NEVER + (f & 7)); }
std::unordered_map<uint64_t, ID3D11DepthStencilState*> g_depths;
ID3D11DepthStencilState* depth_state(const uint32_t* regs) {
    const uint32_t dc = regs[0x2200], srm = regs[0x210D];
    const uint64_t key = (uint64_t)dc << 32 | (srm & 0xFFFF00);
    ID3D11DepthStencilState*& s = g_depths[key];
    if (s) return s;
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = (dc >> 1) & 1;
    dd.DepthWriteMask = ((dc >> 2) & 1) ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.DepthFunc = compare_func(dc >> 4);
    if (!dd.DepthEnable) {                       // (Direct3D: no depth test means no depth write either; same here)
        dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    }
    dd.StencilEnable = dc & 1;
    dd.StencilReadMask = (srm >> 8) & 0xFF;
    dd.StencilWriteMask = (srm >> 16) & 0xFF;
    dd.FrontFace = {stencil_op(dc >> 11), stencil_op(dc >> 17), stencil_op(dc >> 14), compare_func(dc >> 8)};
    dd.BackFace = ((dc >> 7) & 1) ? D3D11_DEPTH_STENCILOP_DESC{stencil_op(dc >> 23), stencil_op(dc >> 29), stencil_op(dc >> 26),
                                                               compare_func(dc >> 20)}
                                  : dd.FrontFace;
    g_dev->CreateDepthStencilState(&dd, &s);
    return s;
}
ID3D11RasterizerState* g_raster;          // (the game's draws: no culling yet, the scissor on)
ID3D11RasterizerState* g_raster_plain;    // (resolves and the window: no scissor)
ID3D11DepthStencilState* g_no_depth;

// ---------------------------------------------------------- buffers --
ID3D11Buffer* g_vconsts;            // b0 for the vertex shader
ID3D11Buffer* g_pconsts;            // b0 for the pixel shader
ID3D11Buffer* g_state;              // b1
ID3D11Buffer* g_memory;             // t0: the vertex buffers the draw reads
ID3D11ShaderResourceView* g_memory_srv;
// t40: vertex data that changes from frame to frame (particles, effects),
// written where the GPU isn't reading. Rewriting it in place in g_memory
// made the GPU finish every draw before it: hundreds of stalls a frame.
ID3D11Buffer* g_vring;
ID3D11ShaderResourceView* g_vring_srv;
constexpr uint32_t VRING_BYTES = 64u << 20, VRING_BIT = 0x10000000u;
uint32_t g_vertex_uploads = 0, g_vring_puts = 0, g_rt_changes = 0;
uint64_t g_vertex_upload_bytes = 0;
// the pixel probe (see the translator): 32 float4s a draw, 8192 draws
constexpr UINT PROBE_DRAWS = 8192;
ID3D11Buffer* g_probe = nullptr;
ID3D11Buffer* g_probe_cb = nullptr;
ID3D11UnorderedAccessView* g_probe_uav = nullptr;
void probe_create() {
    if (!getenv("VEGAS_PROBE")) return;            // (the shaders have the probe only then)
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = PROBE_DRAWS * 32 * 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 16;
    if (FAILED(g_dev->CreateBuffer(&bd, nullptr, &g_probe))) return;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_UNKNOWN;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = PROBE_DRAWS * 32;
    g_dev->CreateUnorderedAccessView(g_probe, &ud, &g_probe_uav);
    D3D11_BUFFER_DESC cd{};
    cd.ByteWidth = 16;
    cd.Usage = D3D11_USAGE_DYNAMIC;
    cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    g_dev->CreateBuffer(&cd, nullptr, &g_probe_cb);
}
void gpu_report() {
    std::vector<std::pair<double, std::string>> v;
    double total = 0;
    for (auto& [k, e] : g_gpu_by_shader) { v.push_back({e.first, k + " (" + std::to_string(e.second) + " draws)"}); total += e.first; }
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
    log_info("d3d11 GPU time in the dumped frame's draws: %.1f ms; the most:", total);
    for (size_t i = 0; i < v.size() && i < 30; i++) log_info("  %.2f ms  %s", v[i].first, v[i].second.c_str());
    g_gpu_by_shader.clear();
}
void probe_save() {
    gpu_report();
    if (!g_probe) return;
    D3D11_BUFFER_DESC bd{};
    g_probe->GetDesc(&bd);
    bd.Usage = D3D11_USAGE_STAGING;
    bd.BindFlags = 0;
    bd.MiscFlags = 0;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Buffer* st = nullptr;
    if (FAILED(g_dev->CreateBuffer(&bd, nullptr, &st))) return;
    g_ctx->CopyResource(st, g_probe);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        CreateDirectoryA("vegaslink_dump", nullptr);
        if (FILE* f = fopen("vegaslink_dump\\probe.bin", "wb")) { fwrite(m.pData, 1, bd.ByteWidth, f); fclose(f); }
        g_ctx->Unmap(st, 0);
        log_info("d3d11: the probe (the pixel at the screen's centre, every draw) saved to vegaslink_dump\\probe.bin");
    }
    st->Release();
}
ID3D11Buffer* g_indices;
ID3D11Buffer* g_util_cb;            // the resolve and window shaders' constants
constexpr uint32_t MEMORY_BYTES = 256u << 20, INDEX_BYTES = 16u << 20;
constexpr uint32_t CRING_BYTES = 8u << 20;

struct StateCB {
    uint32_t bools[8];
    uint32_t loops[32];
    uint32_t fetch[192];
    float ndc_scale[4];
    float ndc_offset[4];
    float alpha_test[4];            // reference, function, on
};

struct TexCB {
    float row[128][4];
    float k[32][4];
    float signm[32][4];
    float gamma[32][4];
};
// a fetch constant's signs, exponent bias and swizzle as XenosTex applies them
void tex_constants(TexCB& tc, uint32_t fc, const uint32_t* f, uint32_t switches) {
    const uint32_t d0 = f[0], fmt = f[1] & 0x3F;
    const float m = fmt == 26 ? 65535.0f : ((fmt == 7 || (fmt >= 22 && fmt <= 23) || (fmt >= 27 && fmt <= 38)) ? 0.0f : 255.0f);
    int e = (int)((f[3] >> 13) & 0x3F);
    if (e >= 32) e -= 64;
    const float x = ldexpf(1.0f, e);
    float scale[4], bias[4];
    for (int k = 0; k < 4; k++) {
        const uint32_t sg = (d0 >> (2 + 2 * k)) & 3;
        tc.signm[fc][k] = (sg == 1 && m != 0.0f) ? m : 0.0f;
        tc.gamma[fc][k] = (sg == 3 && (switches & 1)) ? 1.0f : 0.0f;
        const bool biased = sg == 2 && !(switches & 2);
        scale[k] = (biased ? 2.0f : 1.0f) * x;
        bias[k] = (biased ? -1.0f : 0.0f) * x;
    }
    const uint32_t s = (f[3] >> 1) & 0xFFF;
    for (int i = 0; i < 4; i++) {
        const uint32_t c = (s >> (3 * i)) & 7;
        for (int j = 0; j < 4; j++) tc.row[fc * 4 + i][j] = (c < 4 && (uint32_t)j == c) ? scale[c] : 0.0f;
        tc.k[fc][i] = c < 4 ? bias[c] : (c == 5 ? 1.0f : 0.0f);
    }
}
ID3D11Buffer* g_tex_cb = nullptr;

ID3D11Buffer* make_buffer(UINT bytes, UINT bind, UINT misc = 0) {
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = bytes;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = bind;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.MiscFlags = misc;
    ID3D11Buffer* b = nullptr;
    g_dev->CreateBuffer(&bd, nullptr, &b);
    return b;
}
// a big buffer filled as a ring: written past what the GPU may still read
// (no-overwrite), discarded only when it wraps (a discard renames the whole
// buffer, costly for 64 MB every draw)
struct Ring {
    ID3D11Buffer* buffer = nullptr;
    size_t size = 0, at = 0;
    uint64_t gen = 0;                   // (a new one each time it starts over: what was in it is gone)
    // where Bytes of Data went (aligned to Align)
    size_t put(const void* data, size_t bytes, size_t align = 256) {
        size_t start = (at + align - 1) & ~(align - 1);
        D3D11_MAP how = D3D11_MAP_WRITE_NO_OVERWRITE;
        if (start + bytes > size) { start = 0; how = D3D11_MAP_WRITE_DISCARD; gen++; }
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(g_ctx->Map(buffer, 0, how, 0, &m))) return 0;
        memcpy((uint8_t*)m.pData + start, data, bytes);
        g_ctx->Unmap(buffer, 0);
        at = start + bytes;
        return start;
    }
};
Ring g_memory_ring, g_index_ring;

void upload(ID3D11Buffer* b, const void* data, size_t bytes) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_ctx->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, data, bytes);
        g_ctx->Unmap(b, 0);
    }
}

// ------------------------------------------------- the utility shaders --
// a triangle over the viewport; the resolve: the EDRAM surface's samples
// (SrcRect.zw a pixel) averaged into the destination texture's pixels; the
// window: the front buffer scaled into the back buffer
const char* const UTIL_VS = R"(
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V main(uint id : SV_VertexID) {
    V o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.uv = uv;
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}
)";
const char* const RESOLVE_PS = R"(
cbuffer Resolve : register(b0) { int4 SrcRect; int4 DstInfo; float4 UvScale; };
Texture2D<float4> Source : register(t0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    int2 d = int2(pos.xy) - DstInfo.xy;
    int2 at = (SrcRect.xy + d) * SrcRect.zw;
    // (depth into an 8_8_8_8 texture: the guest's packed word, depth << 8 |
    // stencil, bytes low to high as R G B A - 20e4 float depth (DstInfo.w 2)
    // or 24-bit fraction (1); the game decodes it from the channels)
    if (DstInfo.w != 0) {
        float dd = Source.Load(int3(at, 0)).x;
        uint v;
        if (DstInfo.w == 2) {
            uint u = asuint(dd);
            int e = (int)(u >> 23) - 112;
            if (dd <= 0.0) v = 0;
            else if (e <= 0) v = (uint)(dd * 17179869184.0) & 0xFFFFF;
            else if (e > 15) v = 0xFFFFFF;
            else v = ((uint)e << 20) | ((u >> 3) & 0xFFFFF);
        } else v = (uint)round(saturate(dd) * 16777215.0);
        uint wd = v << 8;
        return float4(wd & 255, (wd >> 8) & 255, (wd >> 16) & 255, wd >> 24) / 255.0;
    }
    float4 c = float4(0.0, 0.0, 0.0, 0.0);
    for (int j = 0; j < SrcRect.w; j++)
        for (int i = 0; i < SrcRect.z; i++) {
            float4 v = Source.Load(int3(at + int2(i, j), 0));
            // (a 2_10_10_10_FLOAT target holds 7e3 floats: 0 to 31.875, no NaN or
            // infinity; the stand-in here is 16-bit float, whose NaNs and huge
            // values spread through the bloom's downsamples into black blocks)
            v = (asuint(v) & 0x7FFFFFFF) > 0x7F800000 ? 0.0 : v;      // (NaN: by its bits, fxc folds v != v)
            if (UvScale.w != 0.0) v = float4(min(max(v.rgb, 0.0), 31.875), saturate(v.a));
            c += v;
        }
    c /= (float)(SrcRect.z * SrcRect.w);
    c.rgb *= UvScale.z;                          // (RB_COPY_DEST_INFO's exponent bias)
    if (DstInfo.z != 0) c = c.bgra;
    return c;
}
)";
const char* const EDRAM_PS = R"(
cbuffer Resolve : register(b0) { int4 SrcRect; int4 DstInfo; float4 UvScale; };
Texture2D<float4> Source : register(t0);
uint U(float v, float m) { return (uint)round(saturate(v) * m); }
uint E7e3(float v) {
    v = clamp(v, 0.0, 31.875);
    if (!(v >= 0.25)) return min((uint)round(v * 512.0), 127u);
    int e = clamp((int)floor(log2(v)), -2, 4);
    uint m = (uint)round((v / exp2((float)e) - 1.0) * 128.0);
    if (m >= 128) { m = 0; e++; }
    if (e > 4) return 0x3FF;
    return ((uint)(e + 3) << 7) | m;
}
float D7e3(uint b) {
    uint e = (b >> 7) & 7, m = b & 127;
    return e == 0 ? m / 512.0 : (1.0 + m / 128.0) * exp2((float)e - 3.0);
}
uint Pack(float4 c, int k) {
    if (k == 0) return U(c.x, 255.0) | U(c.y, 255.0) << 8 | U(c.z, 255.0) << 16 | U(c.w, 255.0) << 24;
    if (k == 1) return U(c.x, 1023.0) | U(c.y, 1023.0) << 10 | U(c.z, 1023.0) << 20 | U(c.w, 3.0) << 30;
    if (k == 2) return E7e3(c.x) | E7e3(c.y) << 10 | E7e3(c.z) << 20 | U(c.w, 3.0) << 30;
    if (k == 3) return U(c.x, 65535.0) | U(c.y, 65535.0) << 16;
    if (k == 4) return (f32tof16(c.x) & 0xFFFF) | (f32tof16(c.y) << 16);
    return asuint(c.x);
}
float4 Unpack(uint b, int k) {
    if (k == 0) return float4(b & 255, (b >> 8) & 255, (b >> 16) & 255, b >> 24) / 255.0;
    if (k == 1) return float4((b & 1023) / 1023.0, ((b >> 10) & 1023) / 1023.0, ((b >> 20) & 1023) / 1023.0, (b >> 30) / 3.0);
    if (k == 2) return float4(D7e3(b & 1023), D7e3((b >> 10) & 1023), D7e3((b >> 20) & 1023), (b >> 30) / 3.0);
    if (k == 3) return float4((b & 65535) / 65535.0, (b >> 16) / 65535.0, 0.0, 1.0);
    if (k == 4) return float4(f16tof32(b & 0xFFFF), f16tof32(b >> 16), 0.0, 1.0);
    return float4(asfloat(b), 0.0, 0.0, 1.0);
}
float4 main(float4 pos : SV_Position) : SV_Target {
    return Unpack(Pack(Source.Load(int3(pos.xy, 0)), DstInfo.x), DstInfo.y);
}
)";
const char* const WINDOW_PS = R"(
cbuffer Resolve : register(b0) { int4 SrcRect; int4 DstInfo; float4 UvScale; };
Texture2D<float4> Source : register(t0);
Texture2D<float4> Gamma : register(t1);     // (the display's gamma ramp: 1024 entries, DstInfo.z on)
SamplerState Linear : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float4 t = Source.Sample(Linear, uv * UvScale.xy), c;
    // the front buffer's fetch constant swizzle (3 bits a component: 0-3 a channel, 4 zero, 5 one)
    [unroll] for (int i = 0; i < 4; i++) {
        uint k = ((uint)DstInfo.w >> (3 * i)) & 7;
        c[i] = k < 4 ? t[k] : (k == 5 ? 1.0 : 0.0);
    }
    if (UvScale.w != 0.0) c.rgb = pow(saturate(c.rgb), 1.0 / 2.2);
    if (DstInfo.z != 0) {
        uint3 i = (uint3)(saturate(c.rgb) * 1023.0 + 0.5);
        c.rgb = float3(Gamma.Load(int3(i.r, 0, 0)).r, Gamma.Load(int3(i.g, 0, 0)).g, Gamma.Load(int3(i.b, 0, 0)).b);
    }
    return float4(c.rgb, 1.0);
}
)";
struct UtilCB {
    int32_t src_rect[4];            // EDRAM x0, y0 (pixels); samples a pixel across, down
    int32_t dst_info[4];            // destination x0, y0; swap red and blue
    float uv_scale[4];
};
ID3D11VertexShader* g_util_vs;
ID3D11PixelShader* g_resolve_ps;
ID3D11PixelShader* g_window_ps;
ID3D11PixelShader* g_edram_ps;

// ---------------------------------------------------- the guest memory --
// What the 360's GPU writes - resolves - is bytes in memory: a resolve packs
// each pixel into the destination format, byte-swaps it and stores it tiled,
// and any texture fetch after reads those bytes with its own format, size and
// layout. Here a GPU buffer stands for physical memory (the first 256 MB,
// where the game resolves): resolves write into it as the 360 would, and a
// texture over memory a resolve wrote is decoded from it (Xenia's model).
// The same memory read as colour by one shader and as depth by another, at a
// smaller size or a row offset, comes out as it does on the console - no
// per-case guessing (bands of light, ghosts, stale pictures came from that).
constexpr uint32_t GMEM_BYTES = 256u << 20;
void unbind_outputs();
const char* const GMEM_COMMON = R"(
uint XeTiled(uint x, uint y, uint pitch, uint log_bpp) {
    uint aligned = (pitch + 31u) & ~31u;
    uint macro = ((x >> 5) + (y >> 5) * (aligned >> 5)) << (log_bpp + 7u);
    uint micro = ((x & 7u) + ((y & 6u) << 2)) << log_bpp;
    uint offset = macro + ((micro & ~15u) << 1) + (micro & 15u) + ((y & 8u) << (3u + log_bpp)) + ((y & 1u) << 4);
    return ((offset & ~511u) << 3) + ((offset & 448u) << 2) + (offset & 63u) + ((y & 16u) << 7) +
           (((((y & 8u) >> 2) + (x >> 3)) & 3u) << 6);
}
uint XeSwap(uint v, uint e) {
    if (e == 1u) return ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
    if (e == 2u) return (v << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | (v >> 24);
    if (e == 3u) return (v << 16) | (v >> 16);
    return v;
}
uint XeUnorm(float v, float m) { return (uint)round(saturate(v) * m); }
)";
// the resolve: one thread a destination pixel
const char* const GMEM_RESOLVE_CS = R"(
cbuffer R : register(b0) { uint4 Src; uint4 Dst; uint4 Fmt; float4 Misc; };
// Src: x0, y0 (the rectangle, EDRAM pixels), samples across, down
// Dst: width, height, base (bytes into the buffer), pitch (texels, 32-aligned)
// Fmt: format, endian, log2 bytes a texel, flags (1 swap red/blue, 2 depth,
//      4 20e4 depth, 8 a 7e3 source)
// Misc.x: colour scale (2^exponent bias)
Texture2D<float4> Source : register(t0);
RWByteAddressBuffer Mem : register(u0);
uint Enc20e4(float d) {
    uint u = asuint(d);
    int e = (int)(u >> 23) - 112;
    if (d <= 0.0) return 0u;
    if (e <= 0) return (uint)(d * 17179869184.0) & 0xFFFFFu;
    if (e > 15) return 0xFFFFFFu;
    return ((uint)e << 20) | ((u >> 3) & 0xFFFFFu);
}
void Put(uint at, uint v) { Mem.Store(at, XeSwap(v, Fmt.y)); }
void PutSmall(uint at, uint v, uint bits) {
    // (8 and 16-bit texels: a part of a dword, as stored before the swap)
    uint word = at & ~3u, shift = (at & 3u) * 8u;
    uint mask = ((1u << bits) - 1u) << shift;
    // (the swap moves bytes within the dword: place the value, then swap both value and mask)
    uint sv = XeSwap((v << shift) & mask, Fmt.y), sm = XeSwap(mask, Fmt.y);
    Mem.InterlockedAnd(word, ~sm);
    Mem.InterlockedOr(word, sv);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= Dst.x || id.y >= Dst.y) return;
    int2 at = (int2(Src.xy) + int2(id.xy)) * int2(Src.zw);
    float4 c = float4(0.0, 0.0, 0.0, 0.0);
    for (uint j = 0; j < Src.w; j++)
        for (uint i = 0; i < Src.z; i++) {
            float4 v = Source.Load(int3(at + int2(i, j), 0));
            if (Fmt.w & 8u) {
                v = (asuint(v) & 0x7FFFFFFF) > 0x7F800000 ? 0.0 : v;
                v = float4(min(max(v.rgb, 0.0), 31.875), saturate(v.a));
            }
            c += v;
        }
    c /= (float)(Src.z * Src.w);
    uint x = Src.x + id.x, y = Src.y + id.y;
    uint addr = Dst.z + XeTiled(x, y, Dst.w, Fmt.z);
    if (Fmt.w & 2u) {
        uint d = (Fmt.w & 4u) ? Enc20e4(c.x) : (uint)round(saturate(c.x) * 16777215.0);
        Put(addr, d << 8);
        return;
    }
    c *= Misc.x;
    if (Fmt.w & 1u) c = c.bgra;
    switch (Fmt.x) {
        case 2u: PutSmall(addr, XeUnorm(c.r, 255.0), 8u); break;
        case 10u: PutSmall(addr, XeUnorm(c.r, 255.0) | XeUnorm(c.g, 255.0) << 8, 16u); break;
        case 24u: PutSmall(addr, XeUnorm(c.r, 65535.0), 16u); break;
        case 30u: PutSmall(addr, f32tof16(c.r), 16u); break;
        case 6u: Put(addr, XeUnorm(c.r, 255.0) | XeUnorm(c.g, 255.0) << 8 | XeUnorm(c.b, 255.0) << 16 | XeUnorm(c.a, 255.0) << 24); break;
        case 7u: Put(addr, XeUnorm(c.r, 1023.0) | XeUnorm(c.g, 1023.0) << 10 | XeUnorm(c.b, 1023.0) << 20 | XeUnorm(c.a, 3.0) << 30); break;
        case 25u: Put(addr, XeUnorm(c.r, 65535.0) | XeUnorm(c.g, 65535.0) << 16); break;
        case 31u: Put(addr, f32tof16(c.r) | f32tof16(c.g) << 16); break;
        case 36u: Put(addr, asuint(c.r)); break;
        case 26u: Put(addr, XeUnorm(c.r, 65535.0) | XeUnorm(c.g, 65535.0) << 16);
                  Put(addr + 4u, XeUnorm(c.b, 65535.0) | XeUnorm(c.a, 65535.0) << 16); break;
        case 32u: Put(addr, f32tof16(c.r) | f32tof16(c.g) << 16); Put(addr + 4u, f32tof16(c.b) | f32tof16(c.a) << 16); break;
        case 37u: Put(addr, asuint(c.r)); Put(addr + 4u, asuint(c.g)); break;
    }
}
)";
// a texture from the buffer: one thread a texel
const char* const GMEM_DECODE_CS = R"(
cbuffer D : register(b0) { uint4 Tex; uint4 Fmt; };
// Tex: base (bytes into the buffer), pitch (texels), width, height
// Fmt: format, endian, tiled, log2 bytes a texel
ByteAddressBuffer Mem : register(t0);
RWTexture2D<float4> Out : register(u0);
uint Get(uint at) { return XeSwap(Mem.Load(at), Fmt.y); }
uint GetSmall(uint at, uint bits) {
    uint v = XeSwap(Mem.Load(at & ~3u), Fmt.y);
    return (v >> ((at & 3u) * 8u)) & ((1u << bits) - 1u);
}
float Dec20e4(uint v) {
    uint m = v & 0xFFFFFu, e = v >> 20;
    return e ? asfloat(((e + 112u) << 23) | (m << 3)) : (float)m * 5.82076609e-11;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= Tex.z || id.y >= Tex.w) return;
    uint addr = Tex.x + (Fmt.z ? XeTiled(id.x, id.y, Tex.y, Fmt.w) : (id.y * Tex.y + id.x) << Fmt.w);
    float4 c = float4(0.0, 0.0, 0.0, 1.0);
    uint v;
    switch (Fmt.x) {
        case 2u: c.r = GetSmall(addr, 8u) / 255.0; break;
        case 10u: v = GetSmall(addr, 16u); c.rg = float2(v & 255u, v >> 8) / 255.0; break;
        case 24u: c.r = GetSmall(addr, 16u) / 65535.0; break;
        case 30u: c.r = f16tof32(GetSmall(addr, 16u)); break;
        case 6u: v = Get(addr); c = float4(v & 255u, (v >> 8) & 255u, (v >> 16) & 255u, v >> 24) / 255.0; break;
        case 7u: v = Get(addr); c = float4(float(v & 1023u) / 1023.0, float((v >> 10) & 1023u) / 1023.0, float((v >> 20) & 1023u) / 1023.0, float(v >> 30) / 3.0); break;
        case 22u: v = Get(addr); c = (float)(v >> 8) / 16777215.0; break;
        case 23u: v = Get(addr); c = Dec20e4(v >> 8); break;
        case 25u: v = Get(addr); c.rg = float2(v & 65535u, v >> 16) / 65535.0; break;
        case 31u: v = Get(addr); c.rg = float2(f16tof32(v), f16tof32(v >> 16)); break;
        case 36u: c.r = asfloat(Get(addr)); break;
        case 26u: { uint a = Get(addr), b = Get(addr + 4u); c = float4(a & 65535u, a >> 16, b & 65535u, b >> 16) / 65535.0; break; }
        case 32u: { uint a = Get(addr), b = Get(addr + 4u); c = float4(f16tof32(a), f16tof32(a >> 16), f16tof32(b), f16tof32(b >> 16)); break; }
        case 37u: c.rg = float2(asfloat(Get(addr)), asfloat(Get(addr + 4u))); break;
    }
    Out[id.xy] = c;
}
)";
ID3D11Buffer* g_gmem = nullptr;
ID3D11UnorderedAccessView* g_gmem_uav = nullptr;
ID3D11ShaderResourceView* g_gmem_srv = nullptr;
ID3D11ComputeShader* g_gmem_resolve_cs = nullptr;
ID3D11ComputeShader* g_gmem_decode_cs = nullptr;
ID3D11Buffer* g_gmem_cb = nullptr;
bool gmem_on() { static const bool on = !getenv("VEGAS_OLD_RESOLVE"); return on && g_gmem_uav && g_gmem_resolve_cs && g_gmem_decode_cs; }

// the formats a resolve can write and a texture be decoded from here
bool gmem_format(uint32_t f) {
    switch (f) {
        case 2: case 6: case 7: case 10: case 22: case 23: case 24: case 25: case 26: case 30: case 31: case 32: case 36: case 37: return true;
        default: return false;
    }
}
uint32_t gmem_log_bpp(uint32_t f) {
    switch (f) {
        case 2: return 0;
        case 10: case 24: case 30: return 1;
        case 26: case 32: case 37: return 3;
        default: return 2;
    }
}
DXGI_FORMAT gmem_dxgi(uint32_t f) {
    switch (f) {
        case 2: return DXGI_FORMAT_R8_UNORM;
        case 10: return DXGI_FORMAT_R8G8_UNORM;
        case 24: return DXGI_FORMAT_R16_UNORM;
        case 30: return DXGI_FORMAT_R16_FLOAT;
        case 6: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case 7: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case 22: case 23: case 36: return DXGI_FORMAT_R32_FLOAT;
        case 25: return DXGI_FORMAT_R16G16_UNORM;
        case 31: return DXGI_FORMAT_R16G16_FLOAT;
        case 26: return DXGI_FORMAT_R16G16B16A16_UNORM;
        case 32: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case 37: return DXGI_FORMAT_R32G32_FLOAT;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

// The memory the GPU wrote: ranges, newest last, each with what the CPU's
// copy of that memory held then (when the game writes there itself, the
// range is the game's again).
struct GpuRange { uint32_t start, end; uint64_t sample; uint64_t version; };
std::vector<GpuRange> g_gpu_ranges;
uint64_t g_gmem_version = 0;
// the newest version of GPU-written memory overlapping [start, end), 0 if none (dropping stale ranges)
uint64_t gmem_overlap(uint32_t start, uint32_t end) {
    uint64_t v = 0;
    for (size_t i = 0; i < g_gpu_ranges.size();) {
        GpuRange& r = g_gpu_ranges[i];
        if (r.start < end && start < r.end) {
            if (memory_sample(r.start, r.end - r.start) != r.sample) {
                g_gpu_ranges.erase(g_gpu_ranges.begin() + i);
                continue;
            }
            v = std::max(v, r.version);
        }
        i++;
    }
    return v;
}
void gmem_written(uint32_t start, uint32_t end) {
    // (a range the GPU hadn't written yet: the CPU's bytes first, for the parts the resolve leaves)
    bool known = false;
    for (GpuRange& r : g_gpu_ranges)
        if (r.start <= start && end <= r.end) { known = true; break; }
    if (!known) {
        const D3D11_BOX box{start, 0, 0, end, 1, 1};
        g_ctx->UpdateSubresource(g_gmem, 0, &box, phys() + start, 0, 0);
    }
    for (size_t i = 0; i < g_gpu_ranges.size();)
        if (g_gpu_ranges[i].start == start && g_gpu_ranges[i].end == end) g_gpu_ranges.erase(g_gpu_ranges.begin() + i);
        else i++;
    g_gpu_ranges.push_back({start, end, memory_sample(start, end - start), ++g_gmem_version});
    if (g_gpu_ranges.size() > 256) g_gpu_ranges.erase(g_gpu_ranges.begin());
}

void gmem_create() {
    if (getenv("VEGAS_OLD_RESOLVE")) return;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = GMEM_BYTES;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if (FAILED(g_dev->CreateBuffer(&bd, nullptr, &g_gmem))) { log_info("d3d11: no guest memory buffer (%u MB)", GMEM_BYTES >> 20); return; }
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = GMEM_BYTES / 4;
    ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    g_dev->CreateUnorderedAccessView(g_gmem, &ud, &g_gmem_uav);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R32_TYPELESS;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    sd.BufferEx.NumElements = GMEM_BYTES / 4;
    sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
    g_dev->CreateShaderResourceView(g_gmem, &sd, &g_gmem_srv);
    if (ID3DBlob* b = compile(std::string(GMEM_COMMON) + GMEM_RESOLVE_CS, "cs_5_0", "guest memory resolve shader")) {
        g_dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_gmem_resolve_cs);
        b->Release();
    }
    if (ID3DBlob* b = compile(std::string(GMEM_COMMON) + GMEM_DECODE_CS, "cs_5_0", "guest memory decode shader")) {
        g_dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_gmem_decode_cs);
        b->Release();
    }
    g_gmem_cb = make_buffer(64, D3D11_BIND_CONSTANT_BUFFER);
    log_info("d3d11: resolves into guest memory (%u MB on the GPU) %s", GMEM_BYTES >> 20, gmem_on() ? "on" : "off (a shader didn't compile)");
}

// a resolve into the buffer, as the 360 writes it (Src: the EDRAM surface's view)
void gmem_resolve(ID3D11ShaderResourceView* src, int x0, int y0, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h, uint32_t dest,
                  uint32_t dest_pitch, uint32_t format, uint32_t endian, uint32_t flags, float scale) {
    if (!gmem_on() || !src) return;
    const uint32_t lb = gmem_log_bpp(format), pitch = (dest_pitch + 31) & ~31u;
    // the memory it covers: the tiles of rows y0 .. y0+h (whole rows of tiles)
    const uint32_t tile_bytes = 1024u << lb;
    const uint32_t ty0 = (uint32_t)y0 >> 5, ty1 = ((uint32_t)y0 + h + 31) >> 5;
    const uint32_t start = dest + ty0 * (pitch >> 5) * tile_bytes, end = dest + ty1 * (pitch >> 5) * tile_bytes;
    if (end > GMEM_BYTES || end <= start) return;
    gmem_written(start, end);
    struct { uint32_t src[4], dst[4], fmt[4]; float misc[4]; } cb = {
        {(uint32_t)x0, (uint32_t)y0, sx, sy}, {w, h, dest, pitch}, {format, endian, lb, flags}, {scale, 0, 0, 0}};
    upload(g_gmem_cb, &cb, sizeof cb);
    unbind_outputs();
    g_ctx->CSSetShader(g_gmem_resolve_cs, nullptr, 0);
    g_ctx->CSSetConstantBuffers(0, 1, &g_gmem_cb);
    g_ctx->CSSetShaderResources(0, 1, &src);
    g_ctx->CSSetUnorderedAccessViews(0, 1, &g_gmem_uav, nullptr);
    g_ctx->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    ID3D11UnorderedAccessView* no_uav = nullptr;
    ID3D11ShaderResourceView* no_srv = nullptr;
    g_ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
    g_ctx->CSSetShaderResources(0, 1, &no_srv);
}

// a texture over memory the GPU wrote, decoded from the buffer (null: not
// GPU-written, or not a format decoded here)
struct GmemTexture { ID3D11Texture2D* tex = nullptr; ID3D11ShaderResourceView* srv = nullptr; ID3D11UnorderedAccessView* uav = nullptr; uint64_t version = 0; };
std::unordered_map<uint64_t, GmemTexture> g_gmem_textures;
ID3D11ShaderResourceView* gmem_texture(const uint32_t* fc, const xenos::TextureInfo& t) {
    if (!gmem_on() || !gmem_format(t.format) || (t.dimension != xenos::Dimension::D2 && t.dimension != xenos::Dimension::D1)) return nullptr;
    const uint32_t base = t.base_address & 0x1FFFFFFF;
    const uint32_t lb = gmem_log_bpp(t.format);
    uint32_t pitch = std::max(t.pitch, t.width);
    if (t.tiled) pitch = (pitch + 31) & ~31u;
    const uint32_t rows = t.tiled ? (t.height + 31) & ~31u : t.height;
    const uint64_t bytes = (uint64_t)pitch * rows << lb;
    if (base + bytes > GMEM_BYTES) return nullptr;
    const uint64_t v = gmem_overlap(base, (uint32_t)(base + bytes));
    if (!v) return nullptr;
    GmemTexture& g = g_gmem_textures[fnv(fc, 24) ^ ((uint64_t)t.format << 56)];
    if (!g.tex) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = t.width;
        td.Height = t.height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = gmem_dxgi(t.format);
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &g.tex))) return nullptr;
        g_dev->CreateShaderResourceView(g.tex, nullptr, &g.srv);
        g_dev->CreateUnorderedAccessView(g.tex, nullptr, &g.uav);
    }
    if (g.version != v) {
        g.version = v;
        struct { uint32_t tex[4], fmt[4]; } cb = {{base, pitch, t.width, t.height}, {(uint32_t)t.format, t.endian, t.tiled ? 1u : 0u, lb}};
        upload(g_gmem_cb, &cb, sizeof cb);
        // (the draw's own state is kept: compute only, and the texture isn't bound yet)
        g_ctx->CSSetShader(g_gmem_decode_cs, nullptr, 0);
        g_ctx->CSSetConstantBuffers(0, 1, &g_gmem_cb);
        g_ctx->CSSetShaderResources(0, 1, &g_gmem_srv);
        g_ctx->CSSetUnorderedAccessViews(0, 1, &g.uav, nullptr);
        g_ctx->Dispatch((t.width + 7) / 8, (t.height + 7) / 8, 1);
        ID3D11UnorderedAccessView* no_uav = nullptr;
        ID3D11ShaderResourceView* no_srv = nullptr;
        g_ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
        g_ctx->CSSetShaderResources(0, 1, &no_srv);
    }
    return g.srv;
}
ID3D11SamplerState* g_linear;

// ------------------------------------------------------------ window --
bool g_f12 = false;
// (test switches, F9: gamma textures decoded and the picture encoded again;
// F10: biased textures left as stored)
// (gamma on by default: textures stored gamma-encoded decoded when sampled and the picture encoded
// again, as the 360 does - without, the picture came out far brighter and flatter than the
// console's. VEGAS_GAMMA=0 turns it off; F9 toggles it.)
uint32_t g_switches = (getenv("VEGAS_GAMMA") && !strcmp(getenv("VEGAS_GAMMA"), "0")) ? 0u : 1u;
// (debug keys, live: F5 the polygon offset times 1, 0, 4, 16, 64; F7 the
// sun's light-mask shader left out - for finding what draws the bands)
const float BIAS_STEPS[] = {1.0f, 0.0f, 4.0f, 16.0f, 64.0f};
int g_knob_bias = 0;
bool g_knob_no_light = false;
std::set<unsigned long long> g_skip_ps;   // (pixel shaders whose draws are left out: vegaslink_key)
LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE) ExitProcess(0);
    if ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN) && w == VK_F12) g_f12 = true;
    if (m == WM_KEYDOWN && w == VK_F5) { g_knob_bias = (g_knob_bias + 1) % 5; log_info("debug: polygon offset x%g", BIAS_STEPS[g_knob_bias]); }
    if (m == WM_KEYDOWN && w == VK_F7) { g_knob_no_light = !g_knob_no_light; log_info("debug: light mask shader %s", g_knob_no_light ? "off" : "on"); }
    if (m == WM_KEYDOWN && w == VK_F9) { g_switches ^= 1; log_info("debug: gamma textures decoded, the picture encoded: %s", (g_switches & 1) ? "on" : "off"); }
    if (m == WM_KEYDOWN && w == VK_F10) { g_switches ^= 2; log_info("debug: biased textures left as stored: %s", (g_switches & 2) ? "on" : "off"); }
    return DefWindowProcW(h, m, w, l);
}


bool create() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"VegasLinkD3D";
    RegisterClassW(&wc);
    RECT r = {0, 0, 1280, 720};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    g_hwnd = CreateWindowW(L"VegasLinkD3D", L"VegasLink", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
                           r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 1280;
    sd.BufferDesc.Height = 720;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = g_hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    // the adapter: the one with the most memory of its own - on a laptop with
    // two (Intel and NVIDIA, say) Windows hands out the integrated one first,
    // and the game ran on it at a fraction of the speed
    IDXGIAdapter1* best = nullptr;
    {
        IDXGIFactory1* f = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&f))) {
            SIZE_T most = 0;
            IDXGIAdapter1* a = nullptr;
            for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
                DXGI_ADAPTER_DESC1 d;
                a->GetDesc1(&d);
                char name[128];
                WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof name, nullptr, nullptr);
                log_info("d3d11: adapter %u: %s, %llu MB of its own", i, name, (unsigned long long)(d.DedicatedVideoMemory >> 20));
                if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && d.DedicatedVideoMemory > most && !getenv("VEGAS_D3D_DEFAULT_ADAPTER")) {
                    most = d.DedicatedVideoMemory;
                    if (best) best->Release();
                    best = a;
                } else a->Release();
            }
            f->Release();
        }
    }
    HRESULT made = D3D11CreateDeviceAndSwapChain(best, best ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                                 D3D11_SDK_VERSION, &sd, &g_swap, &g_dev, nullptr, &g_ctx);
    if (FAILED(made) && best)          // (that one can't show a window here: the default)
        made = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &g_swap,
                                             &g_dev, nullptr, &g_ctx);
    if (best) {
        DXGI_ADAPTER_DESC1 d;
        best->GetDesc1(&d);
        char name[128];
        WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof name, nullptr, nullptr);
        log_info("d3d11: drawing on %s", name);
        best->Release();
    }
    if (FAILED(made)) {
        fprintf(stderr, "[vegaslink] d3d11: no Direct3D 11 device\n");
        DestroyWindow(g_hwnd);
        return false;
    }
    if (HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll")) g_compile = (CompileFn)(void*)GetProcAddress(m, "D3DCompile");
    if (!g_compile) {
        fprintf(stderr, "[vegaslink] d3d11: d3dcompiler_47.dll is missing\n");
        DestroyWindow(g_hwnd);
        return false;
    }
    if (ID3DBlob* gs = compile(RECT_GS, "gs_5_0", "rectangle geometry shader")) {
        g_dev->CreateGeometryShader(gs->GetBufferPointer(), gs->GetBufferSize(), nullptr, &g_rect_gs);
        gs->Release();
    }
    if (ID3DBlob* b = compile(UTIL_VS, "vs_5_0", "utility vertex shader")) {
        g_dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_util_vs);
        b->Release();
    }
    if (ID3DBlob* b = compile(RESOLVE_PS, "ps_5_0", "resolve shader")) {
        g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_resolve_ps);
        b->Release();
    }
    if (ID3DBlob* b = compile(EDRAM_PS, "ps_5_0", "EDRAM conversion shader")) {
        g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_edram_ps);
        b->Release();
    }
    if (ID3DBlob* b = compile(WINDOW_PS, "ps_5_0", "window shader")) {
        g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_window_ps);
        b->Release();
    }
    {
        D3D11_FEATURE_DATA_D3D11_OPTIONS o{};
        if (!getenv("VEGAS_NO_CRING") && SUCCEEDED(g_dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &o, sizeof o)) &&
            o.ConstantBufferOffsetting && o.MapNoOverwriteOnDynamicConstantBuffer &&
            SUCCEEDED(g_ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&g_ctx1)))
            g_cring = make_buffer(CRING_BYTES, D3D11_BIND_CONSTANT_BUFFER);
        if (!g_cring && g_ctx1) { g_ctx1->Release(); g_ctx1 = nullptr; }
        log_info("d3d11: draw constants %s", g_cring ? "in a ring, bound at offsets" : "uploaded whole each change");
    }
    g_vconsts = make_buffer(256 * 16, D3D11_BIND_CONSTANT_BUFFER);
    g_pconsts = make_buffer(256 * 16, D3D11_BIND_CONSTANT_BUFFER);
    g_state = make_buffer(sizeof(StateCB), D3D11_BIND_CONSTANT_BUFFER);
    g_tex_cb = make_buffer(sizeof(TexCB), D3D11_BIND_CONSTANT_BUFFER);
    g_util_cb = make_buffer(sizeof(UtilCB), D3D11_BIND_CONSTANT_BUFFER);
    probe_create();
    gmem_create();
    {
        // (a default buffer the vertex data is cached in, updated only where it changed)
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = MEMORY_BYTES;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        g_dev->CreateBuffer(&bd, nullptr, &g_memory);
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
    vd.Format = DXGI_FORMAT_R32_TYPELESS;
    vd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    vd.BufferEx.NumElements = MEMORY_BYTES / 4;
    vd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
    g_dev->CreateShaderResourceView(g_memory, &vd, &g_memory_srv);
    g_indices = make_buffer(INDEX_BYTES, D3D11_BIND_INDEX_BUFFER);
    g_index_ring = {g_indices, INDEX_BYTES, INDEX_BYTES};
    {
        // (writing a shader resource buffer without overwriting: Direct3D 11.1, most drivers)
        D3D11_FEATURE_DATA_D3D11_OPTIONS o{};
        const bool can = SUCCEEDED(g_dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &o, sizeof o)) && o.MapNoOverwriteOnDynamicBufferSRV;
        if (can && !getenv("VEGAS_NO_VRING")) {
            g_vring = make_buffer(VRING_BYTES, D3D11_BIND_SHADER_RESOURCE, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
            D3D11_SHADER_RESOURCE_VIEW_DESC rv = vd;
            rv.BufferEx.NumElements = VRING_BYTES / 4;
            if (g_vring) g_dev->CreateShaderResourceView(g_vring, &rv, &g_vring_srv);
            if (g_vring_srv) g_memory_ring = {g_vring, VRING_BYTES, VRING_BYTES};
        }
        log_info("d3d11: changing vertex data %s", g_vring_srv ? "in a ring buffer" : "rewritten in place (no ring buffer)");
    }
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;                  // (the game's culling: not yet)
    rd.DepthClipEnable = TRUE;
    rd.ScissorEnable = TRUE;
    g_dev->CreateRasterizerState(&rd, &g_raster);
    rd.ScissorEnable = FALSE;
    g_dev->CreateRasterizerState(&rd, &g_raster_plain);
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = FALSE;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    g_dev->CreateDepthStencilState(&dd, &g_no_depth);
    D3D11_SAMPLER_DESC smp{};
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.MaxLOD = D3D11_FLOAT32_MAX;
    g_dev->CreateSamplerState(&smp, &g_linear);
    const bool ok = g_memory_srv && g_indices && g_vconsts && g_util_vs && g_resolve_ps && g_window_ps;
    if (ok) fprintf(stderr, "[vegaslink] d3d11: drawing on the graphics card\n");
    else fprintf(stderr, "[vegaslink] d3d11: setting up failed (see the shader errors above)\n");
    return ok;
}

// the window offset (PA_SC_WINDOW_OFFSET: 15-bit signed x, y) when
// PA_SU_SC_MODE_CNTL's vtx_window_offset_enable (bit 16) is on
int s15(uint32_t v) { return (int)(v << 17) >> 17; }
void window_offset(const uint32_t* regs, int& x, int& y) {
    x = y = 0;
    if (!((regs[0x2205] >> 16) & 1)) return;
    x = s15(regs[0x2080] & 0x7FFF);
    y = s15((regs[0x2080] >> 16) & 0x7FFF);
}

// the vertices a resolve covers, on the CPU (three of them: its rectangle's
// corners), on screen as the software renderer places them
struct Corner { float x, y; };
std::vector<Corner> resolve_corners(const uint32_t* regs, uint32_t count) {
    std::vector<Corner> out;
    if (!g_vs || g_vs->words.empty()) return out;
    static std::unordered_map<const Shader*, std::unique_ptr<xenos::Interpreter>> interps;
    auto& in = interps[g_vs];
    if (!in) in = std::make_unique<xenos::Interpreter>(g_vs->words.data(), g_vs->words.size(), xenos::ShaderType::Vertex);
    std::vector<float> consts(256 * 4);
    for (int i = 0; i < 1024; i++) consts[i] = as_float(regs[0x4000 + i]);
    xenos::ShaderEnv env;
    env.consts = consts.data();
    env.bools = regs + 0x4900;
    env.loops = regs + 0x4908;
    env.fetch = regs + 0x4800;
    env.physical = phys();
    const uint32_t vte = regs[0x2206];
    int ox, oy;
    window_offset(regs, ox, oy);
    for (uint32_t i = 0; i < std::min(count, 3u); i++) {
        xenos::ShaderState s;
        s.r[0][0] = (float)(i + regs[0x2102]);
        in->run(s, env);
        float x = s.pos[0], y = s.pos[1];
        const float w = s.pos[3];
        if (!(vte & (1u << 8)) && w != 0) { x /= w; y /= w; }
        if (vte & 1) x *= as_float(regs[0x210F]);
        if (vte & 2) x += as_float(regs[0x2110]);
        if (vte & 4) y *= as_float(regs[0x2111]);
        if (vte & 8) y += as_float(regs[0x2112]);
        out.push_back({x + ox, y + oy});
    }
    return out;
}

// 2x MSAA (the scene) drawn at one sample a pixel: the scene's GPU time was
// most of the frame, shading every pixel twice, and its depth buffer now lies
// in rows as the depth pre-pass's does. (4x stays: the game clears 1x
// surfaces with a 4x draw at half the size, which needs the sample layout.)
// VEGAS_MSAA=1 keeps 2x.
uint32_t msaa_rows(uint32_t msaa) {
    static const bool keep = getenv("VEGAS_MSAA") != nullptr;
    return msaa == 2 ? 2 : (msaa == 1 && keep) ? 2 : 1;
}

// What the draws last bound as their targets. Unbinding and rebinding them
// before every draw (as before) is a render target change to the driver, and
// some (AMD's) flush their caches at each: the GPU was idle most of the frame.
struct BoundTargets { ID3D11RenderTargetView* rtv[4]; ID3D11DepthStencilView* dsv; bool valid; };
BoundTargets g_bound{};
void unbind_outputs() {
    g_bound.valid = false;
    ID3D11ShaderResourceView* none[8] = {};
    g_ctx->PSSetShaderResources(0, 8, none);
    g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
}

uint32_t g_edram_conversions = 0;
void edram_convert(Surface& from, int from_kind, Surface& to, int to_kind) {
    Timed timed(P_EDRAM);
    SegScope seg_scope(S_EDRAM);
    if (!g_edram_ps || !from.srv || !to.rtv) return;
    unbind_outputs();
    UtilCB u{};
    u.dst_info[0] = from_kind;
    u.dst_info[1] = to_kind;
    upload(g_util_cb, &u, sizeof u);
    g_ctx->OMSetRenderTargets(1, &to.rtv, nullptr);
    D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)to.width, (float)RT_HEIGHT, 0.0f, 1.0f};
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->RSSetState(g_raster_plain);
    g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(g_no_depth, 0);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_ctx->VSSetShader(g_util_vs, nullptr, 0);
    g_ctx->GSSetShader(nullptr, nullptr, 0);
    g_ctx->PSSetShader(g_edram_ps, nullptr, 0);
    g_ctx->PSSetConstantBuffers(0, 1, &g_util_cb); g_util_binds++;
    g_ctx->PSSetShaderResources(0, 1, &from.srv);
    g_ctx->Draw(3, 0);
    tstamp("EDRAM conversion %d -> %d", from_kind, to_kind);
    unbind_outputs();
    g_edram_conversions++;
}

void do_resolve_impl(const uint32_t* regs, uint32_t count);
void gpu_sync() {
    static ID3D11Query* ev = nullptr;
    if (!ev) { D3D11_QUERY_DESC d{D3D11_QUERY_EVENT, 0}; g_dev->CreateQuery(&d, &ev); }
    if (!ev) return;
    g_ctx->End(ev);
    BOOL done = FALSE;
    for (int spin = 0; spin < 20000000 && g_ctx->GetData(ev, &done, sizeof done, 0) != S_OK; spin++) {}
}
void do_resolve(const uint32_t* regs, uint32_t count) {
    Timed t(P_RESOLVE);
    const bool dumping = g_dump_frame >= 0 && (long)g_frame == g_dump_frame;
    if (dumping) gpu_sync();
    const double t0 = qpc_ms();
    SegScope seg_scope(S_RESOLVE);
    do_resolve_impl(regs, count);
    tstamp("resolve");
    if (dumping) {
        gpu_sync();
        auto& e = g_gpu_by_shader["resolves, clears and EDRAM conversions in them"];
        e.first += qpc_ms() - t0;
        e.second++;
    }
}
void do_resolve_impl(const uint32_t* regs, uint32_t count) {
    const uint32_t pitch = regs[0x2000] & 0x3FFF, msaa = (regs[0x2000] >> 16) & 3;
    const uint32_t sx = msaa == 2 ? 2 : 1, sy = msaa_rows(msaa);
    const uint32_t cc = regs[0x2318], src = cc & 7, command = (cc >> 20) & 3;
    const std::vector<Corner> c = resolve_corners(regs, count);
    if (c.size() < 3) return;
    float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
    for (const Corner& k : c) { minx = std::min(minx, k.x); maxx = std::max(maxx, k.x); miny = std::min(miny, k.y); maxy = std::max(maxy, k.y); }
    // (the rectangle's corners sit on pixel edges, at -0.5 with pixel centres at .0)
    const float half = (regs[0x2302] & 1) ? 0.5f : 0.0f;
    const int x0 = std::max(0, (int)std::ceil(minx - half)), y0 = std::max(0, (int)std::ceil(miny - half));
    const int x1 = std::min((int)pitch, (int)std::ceil(maxx - half)), y1 = std::min((int)(RT_HEIGHT / sy), (int)std::ceil(maxy - half));
    const uint32_t dest = regs[0x2319] & 0x1FFFFFFF, dest_pitch = regs[0x231A] & 0x3FFF, dest_height = (regs[0x231A] >> 16) & 0x3FFF;
    const uint32_t info = regs[0x231B], xformat = (info >> 7) & 0x3F;
    const bool swap_rb = (info >> 24) & 1;
    if (command != 3 && src <= 4 && dest && x1 > x0 && y1 > y0) {
        // the source: a colour target (0-3) or the depth buffer (4)
        Surface* s;
        if (src == 4) s = &surface(regs[0x2002] & 0xFFF, pitch * sx, (regs[0x2002] >> 16) & 1, true);
        else {
            const uint32_t ci[4] = {regs[0x2001], regs[0x2003], regs[0x2004], regs[0x2005]};
            s = &use_color(ci[src] & 0xFFF, pitch * sx, (ci[src] >> 16) & 0xF);
        }
        // the destination: a texture for that memory, or the rows of one it falls in
        const uint32_t w = (uint32_t)(x1 - x0), h = (uint32_t)(y1 - y0);
        {
            // (and the guest memory, as the 360 writes it: see gmem_resolve)
            uint32_t gf = xformat, flags = ((info >> 24) & 1) ? 1u : 0u;
            if (src == 4) {
                const bool f24 = (regs[0x2002] >> 16) & 1;
                gf = f24 ? xenos::k_24_8_FLOAT : xenos::k_24_8;
                flags = 2u | (f24 ? 4u : 0u);
            } else {
                const uint32_t ci[4] = {regs[0x2001], regs[0x2003], regs[0x2004], regs[0x2005]};
                const uint32_t cf = (ci[src] >> 16) & 0xF;
                if (cf == 3 || cf == 12) flags |= 8u;
            }
            const int ebias = (int)(info << 10) >> 26;
            if (gmem_format(gf) && s->srv)
                gmem_resolve(s->srv, x0, y0, sx, sy, w, h, dest, dest_pitch ? dest_pitch : w, gf, info & 7, flags,
                             src == 4 ? 1.0f : std::ldexp(1.0f, ebias));
        }
        const uint32_t dp = std::max(dest_pitch, w), dh = dest_height ? dest_height : h;
        const bool depth_packed = src == 4 && xformat == xenos::k_8_8_8_8;
        const DXGI_FORMAT df = depth_packed ? DXGI_FORMAT_R8G8B8A8_UNORM : src == 4 ? DXGI_FORMAT_R32_FLOAT : resolve_dxgi(xformat);
        const uint32_t bytes = xenos::format_block((xenos::TextureFormat)xformat).bytes;
        Resolved* r = nullptr;
        uint32_t dy = 0;
        // (a texture this lands inside, at a row of it, first: predicated
        // tiling resolves the scene's second tile at its rows' address. A
        // texture of its own there, made before the whole one, would take the
        // tile away from the scene - the bottom of the picture stayed black)
        // (only the one the last resolve went to: the scene's first tile. Any
        // texture that happened to cover the address took whole-frame resolves
        // too, and the picture flashed black)
        static uint32_t last_base = 0;
        for (size_t k = 0; k < g_resolved.size() && !r; k++) {
            Resolved& e = g_resolved[k];
            if (e.base != last_base || e.base >= dest || e.pitch != dp || e.bytes != bytes || e.format != df || dest >= e.base + e.size()) continue;
            for (uint32_t y = 32; y + h <= e.height; y += 32)     // (the tile fits there)
                if (e.base + xenos::tiled_offset_2d(0, y, (dp + 31) & ~31u, bytes) == dest) { r = &e; dy = y; break; }
        }
        if (r) {
            const uint32_t keep = r->base;
            for (size_t k = 0; k < g_resolved.size(); k++)
                if (g_resolved[k].base == dest) {
                    Resolved& e = g_resolved[k];
                    e.release();
                    e = g_resolved.back();
                    g_resolved.pop_back();
                    break;
                }
            for (Resolved& e : g_resolved)
                if (e.base == keep) { r = &e; break; }
        }
        if (!r)
            for (Resolved& e : g_resolved)
                if (e.base == dest) { r = &e; break; }
        if (r && !dy && (r->pitch != dp || r->height < dh || r->format != df)) {
            r->release();
            *r = g_resolved.back();
            g_resolved.pop_back();
            r = nullptr;
        }
        if (!r) {
            Resolved* inside = resolved_at(dest);
            if (inside && inside->pitch == dp && inside->bytes == bytes && inside->format == df) {
                for (uint32_t y = 32; y < inside->height; y += 32)
                    if (inside->base + xenos::tiled_offset_2d(0, y, (dp + 31) & ~31u, bytes) == dest) { r = inside; dy = y; break; }
            }
        }
        if (!r) {
            Resolved n;
            n.base = dest;
            n.pitch = dp;
            n.height = dh;
            n.bytes = bytes;
            n.xformat = xformat;
            n.format = df;
            D3D11_TEXTURE2D_DESC td{};
            td.Width = dp;
            td.Height = dh;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = df;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &n.tex))) return;
            g_dev->CreateShaderResourceView(n.tex, nullptr, &n.srv);
            g_dev->CreateRenderTargetView(n.tex, nullptr, &n.rtv);
            g_resolved.push_back(n);
            r = &g_resolved.back();
        }
        last_base = r->base;
        r->version++;
        r->mem_hash = memory_sample(r->base, r->size());
        if (s->srv && r->rtv) {
            unbind_outputs();
            UtilCB u{};
            u.src_rect[0] = x0; u.src_rect[1] = y0; u.src_rect[2] = (int)sx; u.src_rect[3] = (int)sy;
            u.dst_info[0] = 0; u.dst_info[1] = (int)dy; u.dst_info[2] = swap_rb && src != 4;
            u.dst_info[3] = depth_packed ? (((regs[0x2002] >> 16) & 1) ? 2 : 1) : 0;
            // the exponent bias (bits 16-21, signed): colours times 2^bias
            const int bias = (int)(info << 10) >> 26;
            u.uv_scale[2] = src == 4 ? 1.0f : std::ldexp(1.0f, bias);
            if (src != 4) {
                const uint32_t ci[4] = {regs[0x2001], regs[0x2003], regs[0x2004], regs[0x2005]};
                const uint32_t cf = (ci[src] >> 16) & 0xF;
                u.uv_scale[3] = (cf == 3 || cf == 12) ? 1.0f : 0.0f;
            }
            upload(g_util_cb, &u, sizeof u);
            g_ctx->OMSetRenderTargets(1, &r->rtv, nullptr);
            D3D11_VIEWPORT vp = {0.0f, (float)dy, (float)std::min(w, dp), (float)std::min(h, r->height - std::min(dy, r->height)), 0.0f, 1.0f};
            g_ctx->RSSetViewports(1, &vp);
            g_ctx->RSSetState(g_raster_plain);
            g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
            g_ctx->OMSetDepthStencilState(g_no_depth, 0);
            g_ctx->IASetInputLayout(nullptr);
            g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g_ctx->VSSetShader(g_util_vs, nullptr, 0);
            g_ctx->GSSetShader(nullptr, nullptr, 0);
            g_ctx->PSSetShader(g_resolve_ps, nullptr, 0);
            g_ctx->PSSetConstantBuffers(0, 1, &g_util_cb); g_util_binds++;
            g_ctx->PSSetShaderResources(0, 1, &s->srv);
            g_ctx->Draw(3, 0);
            unbind_outputs();
            if (depth_packed && !getenv("VEGAS_NO_DEPTH_COPY")) {
                if (!r->depth_tex) {
                    D3D11_TEXTURE2D_DESC td{};
                    r->tex->GetDesc(&td);
                    td.Format = DXGI_FORMAT_R32_FLOAT;
                    if (SUCCEEDED(g_dev->CreateTexture2D(&td, nullptr, &r->depth_tex))) {
                        g_dev->CreateShaderResourceView(r->depth_tex, nullptr, &r->depth_srv);
                        g_dev->CreateRenderTargetView(r->depth_tex, nullptr, &r->depth_rtv);
                    }
                }
                if (r->depth_rtv) {
                    UtilCB p = u;
                    p.dst_info[2] = 0;
                    p.dst_info[3] = 0;                  // (the value itself: no packing)
                    p.uv_scale[2] = 1.0f;
                    p.uv_scale[3] = 0.0f;
                    upload(g_util_cb, &p, sizeof p);
                    g_ctx->OMSetRenderTargets(1, &r->depth_rtv, nullptr);
                    g_ctx->RSSetViewports(1, &vp);
                    g_ctx->PSSetShaderResources(0, 1, &s->srv);
                    g_ctx->Draw(3, 0);
                    unbind_outputs();
                }
            }
            if (src == 4 && (xformat == xenos::k_24_8 || xformat == xenos::k_24_8_FLOAT) && df == DXGI_FORMAT_R32_FLOAT &&
                !getenv("VEGAS_NO_PACKED_DEPTH")) {
                if (!r->packed_tex) {
                    D3D11_TEXTURE2D_DESC td{};
                    r->tex->GetDesc(&td);
                    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    if (SUCCEEDED(g_dev->CreateTexture2D(&td, nullptr, &r->packed_tex))) {
                        g_dev->CreateShaderResourceView(r->packed_tex, nullptr, &r->packed_srv);
                        g_dev->CreateRenderTargetView(r->packed_tex, nullptr, &r->packed_rtv);
                    }
                }
                if (r->packed_rtv) {
                    UtilCB p{};
                    p.src_rect[0] = 0; p.src_rect[1] = (int)dy; p.src_rect[2] = 1; p.src_rect[3] = 1;
                    p.dst_info[0] = 0; p.dst_info[1] = (int)dy;
                    p.dst_info[3] = ((regs[0x2002] >> 16) & 1) ? 2 : 1;     // (the depth buffer's own encoding: 20e4 or fraction)
                    upload(g_util_cb, &p, sizeof p);
                    g_ctx->OMSetRenderTargets(1, &r->packed_rtv, nullptr);
                    g_ctx->RSSetViewports(1, &vp);
                    g_ctx->PSSetShaderResources(0, 1, &r->srv);
                    g_ctx->Draw(3, 0);
                    unbind_outputs();
                }
            }
            static uint32_t dumped = 0;
            if (g_dump_frame >= 0 && (long)g_frame == g_dump_frame) {
                dump_resolved(*r, dumped++);
                log_info("d3d11 dump %u: resolve from EDRAM %03x (format %u, %ux%u at %d,%d, samples %ux%u) to %08x+row %u, format %u, bias %d, swap %u, endian %u",
                         dumped - 1, src == 4 ? regs[0x2002] & 0xFFF : regs[0x2001] & 0xFFF, src == 4 ? 99 : (regs[0x2001] >> 16) & 0xF, w, h,
                         x0, y0, sx, sy, dest, dy, xformat, (int)(info << 10) >> 26, (info >> 24) & 1, info & 7);
            }
        }
    }
    // clears (the whole surface: the EDRAM is shared by every tile anyway)
    if ((cc >> 8) & 1) {
        const uint32_t base = regs[0x2001] & 0xFFF;
        Surface& s = use_color(base, pitch * sx, (regs[0x2001] >> 16) & 0xF, false);   // (cleared: its own now, nothing to convert)
        const uint32_t v = regs[0x231E];
        const float col[4] = {((v >> 16) & 0xFF) / 255.0f, ((v >> 8) & 0xFF) / 255.0f, (v & 0xFF) / 255.0f, (v >> 24) / 255.0f};
        if (s.rtv) { SegScope c(S_CLEAR); g_ctx->ClearRenderTargetView(s.rtv, col); tstamp("clear colour"); }
        if (g_dump_frame >= 0 && (long)g_frame == g_dump_frame)
            log_info("d3d11 clear: EDRAM %03x format %u to %08x", base, (regs[0x2001] >> 16) & 0xF, v);
    }
    if ((cc >> 9) & 1) {
        Surface& s = surface(regs[0x2002] & 0xFFF, pitch * sx, (regs[0x2002] >> 16) & 1, true);
        const uint32_t v = regs[0x231D];
        // (RB_DEPTH_INFO bit 16: a 20e4 float depth buffer, D24FS8, whose clear
        // value is that float: as a 24-bit fraction its 1.0 is about 0.94, and
        // the scene behind came out black)
        float z = (v >> 8) / 16777215.0f;
        if ((regs[0x2002] >> 16) & 1) {
            const uint32_t f = v >> 8, m = f & 0xFFFFF, e = f >> 20;
            z = e ? as_float(((e + 112) << 23) | (m << 3)) : std::ldexp((float)m, -34);   // (exponent bias 15; denormals below)
            z = std::clamp(z, 0.0f, 1.0f);
        }
        if (s.dsv) { SegScope c(S_CLEAR); g_ctx->ClearDepthStencilView(s.dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, z, v & 0xFF); tstamp("clear depth"); }
    }
}

bool want_d3d() {
    // on by default on Windows; VEGAS_RENDERER=soft (or --soft) uses the software renderer
    const char* r = getenv("VEGAS_RENDERER");
    if (r) return strcmp(r, "d3d11") == 0;
    return getenv("VEGAS_SOFT_GPU") == nullptr;
}

}  // namespace

bool enabled() {
    static int state = -1;                       // (set up the first time: on the command processor's thread, which keeps the window)
    if (state < 0) state = want_d3d() && create() ? 1 : 0;
    return state == 1;
}

void init(uint8_t* guest) { g_guest = guest; }

void load_shader(uint32_t type, const uint32_t* words, uint32_t count) {
    if (!enabled()) return;
    Shader* s = shader_for(type, words, count);
    (type == 1 ? g_ps : g_vs) = s;
}

// The vertex data cache: each (address, size) a draw fetches from, kept in
// the memory buffer and uploaded again only when it changed (it was copied
// whole for every draw - often hundreds of kilobytes, thousands of times a frame)
struct VertexEntry {
    uint32_t offset = ~0u;
    uint64_t sample = 0, full = 0, checked = ~0ull, full_at = 0;
    bool changes = false;               // (changed after its first upload: kept in the ring)
    uint32_t ring_at = 0;
    uint64_t ring_gen = ~0ull;
};
std::unordered_map<uint64_t, VertexEntry> g_vcache;
uint32_t g_vtop = 0;
// (the test switch "vfull" in vegaslink_key: every draw's vertex data
// compared whole, not by a sample and once a frame)
bool g_vfull = false;
int g_zbias = 0;
bool g_no_cull = false;   // (test: "nocull" in vegaslink_key - culling off, as before)
uint32_t vertex_data(uint32_t base, uint32_t n) {
    Timed timed(P_VERTEX);
    const uint64_t key = (uint64_t)base << 32 | n;
    auto it = g_vcache.find(key);
    if (!g_vfull && it != g_vcache.end() && it->second.checked == g_frame && (!it->second.changes || it->second.ring_gen == g_memory_ring.gen))
        return it->second.changes ? VRING_BIT | it->second.ring_at : it->second.offset;
    const uint8_t* p = phys() + base;
    const uint64_t sample = sample_memory(p, n);
    bool changed = it == g_vcache.end() || it->second.sample != sample;
    uint64_t full = 0;
    if (!changed && (g_vfull || g_frame - it->second.full_at >= FULL_CHECK_FRAMES)) {
        full = hash_memory(p, n);
        changed = full != it->second.full;
        it->second.full_at = g_frame;
    }
    if (it == g_vcache.end()) {
        if ((uint64_t)g_vtop + n > MEMORY_BYTES) { g_vcache.clear(); g_vtop = 0; }   // (full: start over)
        VertexEntry e;
        e.offset = g_vtop;
        g_vtop = (g_vtop + n + 255) & ~255u;
        it = g_vcache.emplace(key, e).first;
    }
    VertexEntry& e = it->second;
    const bool first = e.full_at == 0 && e.sample == 0 && e.full == 0;
    // (small buffers - most of them made new each frame, at new addresses - and
    // ones that changed after their first upload: in the ring)
    if (g_vring_srv && (n <= 64 * 1024 || (changed && !first && n <= VRING_BYTES / 4))) e.changes = true;
    if (e.changes) {
        // (in the ring: written again when it changed or the ring started over)
        if (changed || e.ring_gen != g_memory_ring.gen) {
            e.ring_at = (uint32_t)g_memory_ring.put(p, n, 256);
            e.ring_gen = g_memory_ring.gen;
            g_vring_puts++;
            g_vertex_upload_bytes += n;
            e.sample = sample;
            e.full = full ? full : hash_memory(p, n);
            e.full_at = g_frame;
        }
        e.checked = g_frame;
        return VRING_BIT | e.ring_at;
    }
    if (changed) {
        const D3D11_BOX box{e.offset, 0, 0, e.offset + n, 1, 1};
        g_ctx->UpdateSubresource(g_memory, 0, &box, p, 0, 0);
        g_vertex_uploads++;
        g_vertex_upload_bytes += n;
        e.sample = sample;
        e.full = full ? full : hash_memory(p, n);
        e.full_at = g_frame;
    }
    e.checked = g_frame;
    return e.offset;
}

void draw_impl(const uint32_t* regs, uint32_t initiator, uint32_t index_base, uint32_t index_info, const uint32_t* inline_words,
               uint32_t inline_count);
void draw(const uint32_t* regs, uint32_t initiator, uint32_t index_base, uint32_t index_info, const uint32_t* inline_words,
          uint32_t inline_count) {
    if (!enabled()) return;
    Timed t(P_DRAW);
    draw_impl(regs, initiator, index_base, index_info, inline_words, inline_count);
}
void draw_impl(const uint32_t* regs, uint32_t initiator, uint32_t index_base, uint32_t index_info, const uint32_t* inline_words,
               uint32_t inline_count) {
    g_frame_draws++;
    const uint32_t prim = initiator & 0x3F, source = (initiator >> 6) & 3, count = initiator >> 16;
    const uint32_t mode = regs[0x2208] & 7;
    if (mode == 6) { do_resolve(regs, count); return; }
    if (mode != 4 && mode != 5) return;
    if (!g_vs || g_vs->failed || g_vs->state != 1 || (mode == 4 && g_ps && (g_ps->failed || g_ps->state != 1))) {
        g_draws_skipped++;
        // (each shader pair skipped: once, why)
        static std::set<std::pair<const Shader*, const Shader*>> told;
        if (told.size() < 400 && told.insert({g_vs, mode == 4 ? g_ps : nullptr}).second)
            log_info("d3d11: draws skipped: vs %016llx (%s, state %d, %zu words), ps %016llx (%s, state %d)",
                     g_vs ? (unsigned long long)fnv(g_vs->words.data(), g_vs->words.size() * 4) : 0ull,
                     !g_vs ? "none" : g_vs->failed ? "not translated" : g_vs->started ? "started" : "not started",
                     g_vs ? g_vs->state.load() : -1, g_vs ? g_vs->words.size() : 0,
                     mode == 4 && g_ps ? (unsigned long long)fnv(g_ps->words.data(), g_ps->words.size() * 4) : 0ull,
                     mode != 4 || !g_ps ? "-" : g_ps->failed ? "not translated" : g_ps->started ? "started" : "not started",
                     mode == 4 && g_ps ? g_ps->state.load() : -1);
        return;
    }
    // (VEGAS_SKIP_PS / VEGAS_SKIP_RT: draws with these pixel shaders (hash
    // prefixes) or to these EDRAM bases (hex) left out - what they cost, by
    // the frame rate without them)
    {
        static std::vector<std::string> skip_ps;
        static std::vector<uint32_t> skip_rt;
        static bool parsed = false;
        if (!parsed) {
            parsed = true;
            auto split = [](const char* v, auto f) {
                if (!v) return;
                std::string t(v);
                size_t at = 0;
                while (at <= t.size()) {
                    size_t c = t.find(',', at);
                    if (c == std::string::npos) c = t.size();
                    if (c > at) f(t.substr(at, c - at));
                    at = c + 1;
                }
            };
            split(getenv("VEGAS_SKIP_PS"), [](const std::string& x) { skip_ps.push_back(x); });
            split(getenv("VEGAS_SKIP_RT"), [](const std::string& x) { skip_rt.push_back((uint32_t)strtoul(x.c_str(), nullptr, 16)); });
        }
        if (!skip_rt.empty()) {
            const uint32_t rb = regs[0x2001] & 0xFFF;
            for (uint32_t r : skip_rt) if (r == rb) return;
        }
        if (g_knob_no_light && mode == 4 && g_ps && g_ps->id == 0x4a1d13cd91c516b0ull) return;
        if (!g_skip_ps.empty() && mode == 4 && g_ps && g_skip_ps.count(g_ps->id)) return;
        if (!skip_ps.empty() && mode == 4 && g_ps) {
            char h[20];
            snprintf(h, sizeof h, "%016llx", (unsigned long long)g_ps->id);
            for (const std::string& x : skip_ps) if (strncmp(h, x.c_str(), x.size()) == 0) return;
        }
    }
    // the surface: EDRAM bases and formats, the row length in samples
    const uint32_t pitch = regs[0x2000] & 0x3FFF, msaa = (regs[0x2000] >> 16) & 3;
    if (!pitch) return;
    const uint32_t sx = msaa == 2 ? 2 : 1, sy = msaa_rows(msaa);
    ID3D11RenderTargetView* rtvs[4] = {};
    const uint32_t info[4] = {regs[0x2001], regs[0x2003], regs[0x2004], regs[0x2005]};
    if (mode == 4)
        for (int i = 0; i < 4; i++)
            if ((regs[0x2104] >> (4 * i)) & 0xF) rtvs[i] = use_color(info[i] & 0xFFF, pitch * sx, (info[i] >> 16) & 0xF).rtv;
    // (the same surface at two outputs - the game clears EDRAM writing all four
    // at one address - is refused whole by Direct3D: the draw wrote nothing,
    // and the light mask kept stale depth bits, bands of light. Once only.)
    for (int i = 1; i < 4; i++)
        for (int j = 0; j < i; j++)
            if (rtvs[i] && rtvs[i] == rtvs[j]) {
                static int told = 0;
                if (told++ < 4) log_info("d3d11: output %d is output %d's surface (EDRAM %03x): left out", i, j, info[i] & 0xFFF);
                rtvs[i] = nullptr;
            }
    {
        const uint32_t rb = info[0] & 0xFFF, rf = (info[0] >> 16) & 0xF;
        seg(rb == 0x300 ? S_SCENE : rb == 0x2d0 ? (rf == 6 ? S_MOTION : S_MASK) : rb == 0x5a0 ? S_SHADOW : S_OTHER);
    }
    const bool depth_used = (regs[0x2200] & 7) != 0;
    ID3D11DepthStencilView* dsv = depth_used ? surface(regs[0x2002] & 0xFFF, pitch * sx, (regs[0x2002] >> 16) & 1, true).dsv : nullptr;
    // (in a dumped frame: the depth and stencil as they are before the
    // stencil passes - each run of stencil draws' first, and each stencil
    // test with a pixel shader - as pictures: red the depth, green the
    // stencil times 32, blue where the stencil isn't 0)
    {
        static long last_frame = -1;
        static bool prev_stencil = false;
        static int dumped = 0;
        const bool dumping = g_dump_frame >= 0 && (long)g_frame == g_dump_frame;
        if (dumping && last_frame != (long)g_frame) { last_frame = (long)g_frame; dumped = 0; prev_stencil = false; }
        const bool stencil = depth_used && (regs[0x2200] & 1);
        if (dumping && stencil && dumped < 24 && (!prev_stencil || (mode == 4 && g_ps))) {
            Surface& ds = surface(regs[0x2002] & 0xFFF, pitch * sx, (regs[0x2002] >> 16) & 1, true);
            D3D11_TEXTURE2D_DESC td{};
            ds.tex->GetDesc(&td);
            td.Usage = D3D11_USAGE_STAGING;
            td.BindFlags = 0;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Texture2D* st = nullptr;
            if (SUCCEEDED(g_dev->CreateTexture2D(&td, nullptr, &st))) {
                unbind_outputs();
                g_ctx->CopyResource(st, ds.tex);
                D3D11_MAPPED_SUBRESOURCE m;
                if (SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
                    const uint32_t W = td.Width, H = std::min<uint32_t>(td.Height, 1440);
                    const bool f32 = td.Format == DXGI_FORMAT_R32G8X24_TYPELESS;
                    std::vector<uint8_t> out((size_t)W * H * 4);
                    for (uint32_t y = 0; y < H; y++) {
                        const uint8_t* row = (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
                        for (uint32_t x = 0; x < W; x++) {
                            float d;
                            uint8_t sv;
                            if (f32) { memcpy(&d, row + x * 8, 4); sv = row[x * 8 + 4]; }
                            else { uint32_t v; memcpy(&v, row + x * 4, 4); d = (v & 0xFFFFFF) / 16777215.0f; sv = (uint8_t)(v >> 24); }
                            uint8_t* o = &out[((size_t)y * W + x) * 4];
                            o[0] = (uint8_t)std::lround(std::clamp(std::sqrt(std::max(d, 0.0f)), 0.0f, 1.0f) * 255.0f);
                            o[1] = (uint8_t)std::min(255, sv * 32);
                            o[2] = sv ? 255 : 0;
                            o[3] = 255;
                        }
                    }
                    g_ctx->Unmap(st, 0);
                    char path[160];
                    snprintf(path, sizeof path, "vegaslink_dump\\ds_%02d_draw%u_%03x_ps%016llx_ctl%08x.png", dumped, g_frame_draws, regs[0x2002] & 0xFFF,
                             (unsigned long long)(mode == 4 && g_ps ? g_ps->id : 0ull), regs[0x2200]);
                    CreateDirectoryA("vegaslink_dump", nullptr);
                    soft::save_png(path, out, W, H);
                    log_info("d3d11 dump: depth+stencil before draw %u saved (%s)", g_frame_draws, path);
                    dumped++;
                }
                st->Release();
            }
        }
        if (dumping) prev_stencil = stencil;
    }
    const bool probing = g_probe_uav && g_dump_frame >= 0 && (long)g_frame == g_dump_frame && mode == 4 && g_frame_draws < PROBE_DRAWS;
    static const bool rebind_always = getenv("VEGAS_REBIND") != nullptr;
    const bool same = g_bound.valid && !probing && !rebind_always && g_bound.dsv == dsv && memcmp(g_bound.rtv, rtvs, sizeof rtvs) == 0;
    if (!same) {
        unbind_outputs();
        if (probing) {
            UINT keep = (UINT)-1;
            g_ctx->OMSetRenderTargetsAndUnorderedAccessViews(4, rtvs, dsv, 4, 1, &g_probe_uav, &keep);
        } else {
            g_ctx->OMSetRenderTargets(4, rtvs, dsv);
            memcpy(g_bound.rtv, rtvs, sizeof rtvs);
            g_bound.dsv = dsv;
            g_bound.valid = true;
            g_rt_changes++;
        }
    }
    // the viewport: the whole surface, in samples; the scissor (moved by the window offset unless it says not to)
    int ox, oy;
    window_offset(regs, ox, oy);
    D3D11_VIEWPORT vp = {0, 0, (float)(pitch * sx), (float)RT_HEIGHT, 0.0f, 1.0f};
    g_ctx->RSSetViewports(1, &vp);
    const uint32_t tl = regs[0x2081], br = regs[0x2082];
    int l = (int)(tl & 0x7FFF), t = (int)((tl >> 16) & 0x7FFF), rr = (int)(br & 0x7FFF), b = (int)((br >> 16) & 0x7FFF);
    if (rr <= l || b <= t) { l = 0; t = 0; rr = (int)pitch; b = RT_HEIGHT / sy; }
    else if (!(tl >> 31)) { l += ox; rr += ox; t += oy; b += oy; }
    D3D11_RECT sc = {(LONG)std::max(0, l) * (LONG)sx, (LONG)std::max(0, t) * (LONG)sy, (LONG)std::min(rr, (int)pitch) * (LONG)sx,
                     (LONG)std::min(b, (int)(RT_HEIGHT / sy)) * (LONG)sy};
    if (sc.right <= sc.left || sc.bottom <= sc.top) return;
    g_ctx->RSSetScissorRects(1, &sc);
    {
        // the polygon offset (PA_SU_SC_MODE_CNTL, PA_SU_POLY_OFFSET_*): as
        // Xenia gives it Direct3D - the shadow maps are drawn with it, and
        // without it lit surfaces shadow themselves in stripes
        const uint32_t sc_mode = regs[0x2205];
        const bool polygonal = !(prim == 1 || prim == 2 || prim == 3);   // (not points or lines)
        float pscale = 0.0f, poff = 0.0f;
        if (polygonal) {
            if (((sc_mode >> 11) & 1) && !(sc_mode & 1)) { pscale = as_float(regs[0x2380]); poff = as_float(regs[0x2381]); }
            if (((sc_mode >> 12) & 1) && !((sc_mode >> 1) & 1) && pscale == 0.0f && poff == 0.0f) {
                pscale = as_float(regs[0x2382]);
                poff = as_float(regs[0x2383]);
            }
        } else if ((sc_mode >> 13) & 1) {
            pscale = as_float(regs[0x2380]);
            poff = as_float(regs[0x2381]);
        }
        static const bool no_bias = getenv("VEGAS_NO_DEPTH_BIAS") != nullptr;
        if (no_bias || !depth_used) pscale = poff = 0.0f;
        {
            // (each target's polygon offset, once: what the game asks for)
            static std::set<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>> seen;
            uint32_t a, b;
            memcpy(&a, &poff, 4);
            memcpy(&b, &pscale, 4);
            if (seen.size() < 200 && seen.insert({info[0] & 0xFFF, a, b, (sc_mode >> 11) & 7}).second)
                log_info("d3d11: polygon offset at EDRAM %03x (depth %03x, %s): offset %g, slope %g, enables %u, cull %u", info[0] & 0xFFF,
                         regs[0x2002] & 0xFFF, ((regs[0x2002] >> 16) & 1) ? "float" : "fraction", poff, pscale, (sc_mode >> 11) & 7, sc_mode & 3);
        }
        poff *= BIAS_STEPS[g_knob_bias];
        pscale *= BIAS_STEPS[g_knob_bias];
        int bias = 0;
        if (poff != 0.0f) {
            const bool f24 = (regs[0x2002] >> 16) & 1;
            int b = (int)std::ceil(std::fabs(poff) * (f24 ? (float)(1u << 24) / 8.0f : 16777215.0f));
            if (f24) b <<= 3;
            bias = poff < 0 ? -b : b;
        }
        // (test: "zbias N" in vegaslink_key - draws with a pixel shader and a
        // GEQUAL depth test pulled N units forward, so a colour pass passes
        // over its depth pre-pass even if the two programs' depths differ by
        // a little - the black triangles)
        if (g_zbias && mode == 4 && g_ps && ((regs[0x2200] >> 1) & 1) && ((regs[0x2200] >> 4) & 7) == 6) bias += g_zbias;
        const float slope = pscale * (1.0f / 16.0f);
        // (PA_CL_CLIP_CNTL clip_disable: no clipping, depth clamped instead -
        // Xenia's depth_clip. The shadow volumes, extruded to infinity, rely
        // on it: clipped, their far caps went missing and the stencil counts
        // with them - surfaces in and out of shadow as the camera moved)
        const uint32_t clip_cntl = regs[0x2204];
        const bool depth_clip = !((clip_cntl >> 16) & 1);
        {
            static std::set<uint32_t> told;
            if (told.size() < 16 && told.insert(clip_cntl).second) log_info("d3d11: PA_CL_CLIP_CNTL %08x (depth clip %s)", clip_cntl, depth_clip ? "on" : "off");
        }
        // (culling and which winding is the front, PA_SU_SC_MODE_CNTL bits 0-2,
        // as Xenia: none were applied, every face drawn - a two-sided stencil
        // pass that culls one side counted both. Not for rectangle lists,
        // whose triangles the geometry shader makes.)
        const bool cull_ok = polygonal && prim != 8 && !g_no_cull;
        const int cull = cull_ok ? (int)(sc_mode & 3) : 0;
        if (cull == 3) return;                              // (both sides culled: nothing drawn)
        {
            static std::set<std::pair<uint32_t, uint32_t>> told;
            if (told.size() < 40 && told.insert({sc_mode & 7, regs[0x2200]}).second)
                log_info("d3d11: PA_SU_SC_MODE_CNTL cull %u face %u with depth control %08x", sc_mode & 3, (sc_mode >> 2) & 1, regs[0x2200]);
        }
        const bool front_ccw = cull_ok ? !((sc_mode >> 2) & 1) : false;
        static std::map<std::tuple<int, uint32_t, bool, int, bool>, ID3D11RasterizerState*> states;
        uint32_t slope_bits;
        memcpy(&slope_bits, &slope, 4);
        ID3D11RasterizerState*& rs = states[{bias, slope_bits, depth_clip, cull, front_ccw}];
        if (!rs) {
            D3D11_RASTERIZER_DESC rd{};
            rd.FillMode = D3D11_FILL_SOLID;
            rd.CullMode = cull == 1 ? D3D11_CULL_FRONT : cull == 2 ? D3D11_CULL_BACK : D3D11_CULL_NONE;
            rd.FrontCounterClockwise = front_ccw ? TRUE : FALSE;
            rd.DepthClipEnable = depth_clip ? TRUE : FALSE;
            rd.ScissorEnable = TRUE;
            rd.DepthBias = bias;
            rd.SlopeScaledDepthBias = slope;
            if (FAILED(g_dev->CreateRasterizerState(&rd, &rs))) rs = g_raster;
        }
        g_ctx->RSSetState(rs);
    }
    const float bf[4] = {as_float(regs[0x2105]), as_float(regs[0x2106]), as_float(regs[0x2107]), as_float(regs[0x2108])};
    g_ctx->OMSetBlendState(blend_state(regs), bf, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(depth_state(regs), regs[0x210D] & 0xFF);
    // constants, and the screen transform in NDC (Xenos pixels: centres at .0, Direct3D's at .5)
    StateCB st{};
    memcpy(st.bools, regs + 0x4900, sizeof st.bools);
    memcpy(st.loops, regs + 0x4908, sizeof st.loops);
    memcpy(st.fetch, regs + 0x4800, sizeof st.fetch);
    const uint32_t vte = regs[0x2206];
    const float W = (float)pitch, H = (float)(RT_HEIGHT / sy);
    const float xs = (vte & 1) ? as_float(regs[0x210F]) : 1.0f, xo = ((vte & 2) ? as_float(regs[0x2110]) : 0.0f) + ox;
    const float ys = (vte & 4) ? as_float(regs[0x2111]) : 1.0f, yo = ((vte & 8) ? as_float(regs[0x2112]) : 0.0f) + oy;
    const float zs = (vte & 16) ? as_float(regs[0x2113]) : 1.0f, zo = (vte & 32) ? as_float(regs[0x2114]) : 0.0f;
    const float half = (regs[0x2302] & 1) ? 0.0f : 0.5f;
    st.ndc_scale[0] = 2.0f * xs / W;
    st.ndc_offset[0] = 2.0f * (xo + half) / W - 1.0f;
    st.ndc_scale[1] = -2.0f * ys / H;
    st.ndc_offset[1] = 1.0f - 2.0f * (yo + half) / H;
    st.ndc_scale[2] = zs;
    st.ndc_offset[2] = zo;
    st.ndc_scale[3] = (vte & (1u << 8)) ? 0.0f : 1.0f;     // (VTX_XY_FMT: positions already on screen, w as 1)
    const uint32_t colorctl = regs[0x2202];
    st.alpha_test[0] = as_float(regs[0x210E]);
    st.alpha_test[1] = (float)(colorctl & 7);
    st.alpha_test[2] = ((colorctl >> 3) & 1) ? 1.0f : 0.0f;
    st.alpha_test[3] = (float)g_switches;
    // the vertex buffers the shader reads: from the cache, their fetch constants pointed there
    for (uint32_t k : g_vs->vfetch) {
        const uint32_t d0 = st.fetch[k * 2], d1 = st.fetch[k * 2 + 1];
        const uint32_t base = d0 & 0x1FFFFFFC, n = ((d1 >> 2) & 0xFFFFFF) * 4;
        if (!n || n > MEMORY_BYTES / 4 || base + n > 0x20000000u) continue;
        st.fetch[k * 2] = vertex_data(base, n) | (d0 & 3);
    }
    Timed timed_const(P_CONST);
    // (constants uploaded only when they changed since the last draw)
    static uint32_t last_v[1024], last_p[1024];
    static StateCB last_st;
    static bool have_last = false;
    if (g_cring) {
        // (the ring: whichever of the three changed written after the last
        // ones, in one map, and bound where they went; all three again when
        // it starts over)
        static size_t at = CRING_BYTES;
        static UINT voff = 0, poff = 0, soff = 0, bound_v = ~0u, bound_p = ~0u, bound_s = ~0u;
        bool vch = !have_last || memcmp(last_v, regs + 0x4000, 4096) != 0;
        bool pch = !have_last || memcmp(last_p, regs + 0x4400, 4096) != 0;
        bool sch = !have_last || memcmp(&last_st, &st, sizeof st) != 0;
        if (vch) memcpy(last_v, regs + 0x4000, 4096);
        if (pch) memcpy(last_p, regs + 0x4400, 4096);
        if (sch) last_st = st;
        have_last = true;
        size_t need = (vch ? 4096 : 0) + (pch ? 4096 : 0) + (sch ? 1024 : 0);
        if (need) {
            D3D11_MAP how = D3D11_MAP_WRITE_NO_OVERWRITE;
            if (at + need > CRING_BYTES) { at = 0; how = D3D11_MAP_WRITE_DISCARD; vch = pch = sch = true; need = 4096 + 4096 + 1024; }
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(g_ctx->Map(g_cring, 0, how, 0, &m))) {
                uint8_t* d = (uint8_t*)m.pData;
                if (vch) { memcpy(d + at, last_v, 4096); voff = (UINT)(at / 16); at += 4096; }
                if (pch) { memcpy(d + at, last_p, 4096); poff = (UINT)(at / 16); at += 4096; }
                if (sch) { memset(d + at, 0, 1024); memcpy(d + at, &last_st, sizeof last_st); soff = (UINT)(at / 16); at += 1024; }
                g_ctx->Unmap(g_cring, 0);
            }
        }
        if (voff != bound_v || soff != bound_s) {
            ID3D11Buffer* b2[2] = {g_cring, g_cring};
            const UINT first[2] = {voff, soff}, num[2] = {256, 64};
            g_ctx1->VSSetConstantBuffers1(0, 2, b2, first, num);
            bound_v = voff;
        }
        if (poff != bound_p || soff != bound_s) {
            ID3D11Buffer* b2[2] = {g_cring, g_cring};
            const UINT first[2] = {poff, soff}, num[2] = {256, 64};
            g_ctx1->PSSetConstantBuffers1(0, 2, b2, first, num);
            bound_p = poff;
        }
        bound_s = soff;
        // (something else bound b0/b1 since - the resolve and window passes use b0: bound again then)
        static uint64_t util_gen_seen = 0;
        if (g_util_binds != util_gen_seen) {
            util_gen_seen = g_util_binds;
            ID3D11Buffer* b2[2] = {g_cring, g_cring};
            const UINT fv[2] = {voff, soff}, fp[2] = {poff, soff}, num[2] = {256, 64};
            g_ctx1->VSSetConstantBuffers1(0, 2, b2, fv, num);
            g_ctx1->PSSetConstantBuffers1(0, 2, b2, fp, num);
        }
    } else {
        if (!have_last || memcmp(last_v, regs + 0x4000, 4096) != 0) { memcpy(last_v, regs + 0x4000, 4096); upload(g_vconsts, last_v, 4096); }
        if (!have_last || memcmp(last_p, regs + 0x4400, 4096) != 0) { memcpy(last_p, regs + 0x4400, 4096); upload(g_pconsts, last_p, 4096); }
        if (!have_last || memcmp(&last_st, &st, sizeof st) != 0) { last_st = st; upload(g_state, &st, sizeof st); }
        have_last = true;
        ID3D11Buffer* vcb[2] = {g_vconsts, g_state};
        ID3D11Buffer* pcb[2] = {g_pconsts, g_state};
        g_ctx->VSSetConstantBuffers(0, 2, vcb);
        g_ctx->PSSetConstantBuffers(0, 2, pcb);
    }
    if (g_probe_cb) {
        // (the screen's centre in this surface's samples, through the window offset)
        uint32_t pi[4] = {0, 0, 0, 0};
        const int px = 640 + ox, py = 360 + oy;
        if (probing && px >= 0 && py >= 0) { pi[0] = (uint32_t)px * sx; pi[1] = (uint32_t)py * sy; pi[2] = 1; pi[3] = g_frame_draws; }
        upload(g_probe_cb, pi, 16);
        g_ctx->PSSetConstantBuffers(2, 1, &g_probe_cb);
    }
    g_ctx->VSSetShaderResources(0, 1, &g_memory_srv);
    if (g_vring_srv) g_ctx->VSSetShaderResources(40, 1, &g_vring_srv);
    g_ctx->VSSetShader(g_vs->vs, nullptr, 0);
    g_ctx->PSSetShader(mode == 4 && g_ps && g_ps->state == 1 ? g_ps->ps : nullptr, nullptr, 0);
    // textures (the pixel shader's)
    if (mode == 4 && g_ps && g_ps->state == 1)
    {
        const bool dumping = g_dump_frame >= 0 && (long)g_frame == g_dump_frame;
        std::string tl;
        {
            static TexCB tc, last_tc;
            static bool have = false;
            memset(&tc, 0, sizeof tc);
            for (const auto& [fc, dim] : g_ps->textures) tex_constants(tc, fc, regs + 0x4800 + fc * 6, g_switches);
            if (!have || memcmp(&tc, &last_tc, sizeof tc) != 0) { last_tc = tc; have = true; upload(g_tex_cb, &tc, sizeof tc); }
            g_ctx->PSSetConstantBuffers(3, 1, &g_tex_cb);
        }
        for (const auto& [fc, dim] : g_ps->textures) {
            ID3D11ShaderResourceView* v = dim <= 1 ? texture_view(regs + 0x4800 + fc * 6) : nullptr;
            ID3D11SamplerState* smp = sampler_for(regs + 0x4800 + fc * 6);
            g_ctx->PSSetShaderResources(1 + fc, 1, &v);
            g_ctx->PSSetSamplers(fc, 1, &smp);
            if (dumping) {
                const xenos::TextureInfo ti = xenos::decode_fetch_constant(regs + 0x4800 + fc * 6);
                char b[96];
                snprintf(b, sizeof b, " t%u(dim %u)=%08x f%u e%u sw%03x s%u%u%u%u exp%d%s", fc, dim, ti.base_address & 0x1FFFFFFF, (unsigned)ti.format, ti.endian,
                         ti.swizzle, ti.sign[0], ti.sign[1], ti.sign[2], ti.sign[3], (int)(((regs[0x4800 + fc * 6 + 3] >> 13) & 0x3F) ^ 32) - 32,
                         v ? "" : " (none)");
                tl += b;
            }
        }
        if (dumping) {
            const unsigned long long hp = (unsigned long long)fnv(g_ps->words.data(), g_ps->words.size() * 4);
            log_info("d3d11 draw textures (frame draw %u, ps %016llx):%s", g_frame_draws, hp, tl.c_str());
            static std::set<const Shader*> saved_ps;
            if (saved_ps.insert(g_ps).second) {
                CreateDirectoryA("vegaslink_dump", nullptr);
                char path[128];
                snprintf(path, sizeof path, "vegaslink_dump\\ps_%016llx.bin", hp);
                if (FILE* f = fopen(path, "wb")) { fwrite(g_ps->words.data(), 4, g_ps->words.size(), f); fclose(f); }
                snprintf(path, sizeof path, "vegaslink_dump\\ps_%016llx_regs.bin", hp);
                if (FILE* f = fopen(path, "wb")) { fwrite(regs + 0x4000, 4, 0x1000, f); fclose(f); }
            }
            static std::set<const Shader*> saved_vs;
            if (saved_vs.insert(g_vs).second) {
                CreateDirectoryA("vegaslink_dump", nullptr);
                char path[128];
                snprintf(path, sizeof path, "vegaslink_dump\\vs_%016llx.bin", (unsigned long long)g_vs->id);
                if (FILE* f = fopen(path, "wb")) { fwrite(g_vs->words.data(), 4, g_vs->words.size(), f); fclose(f); }
                snprintf(path, sizeof path, "vegaslink_dump\\vs_%016llx_regs.bin", (unsigned long long)g_vs->id);
                if (FILE* f = fopen(path, "wb")) { fwrite(regs + 0x4000, 4, 0x1000, f); fclose(f); }
            }
        }
    }
    Timed timed_index(P_INDEX);
    const bool dump_this = g_dump_frame >= 0 && (long)g_frame == g_dump_frame;
    // (the index cache: index data in memory - most of it the same draw after
    // draw, frame after frame - converted once and kept in a buffer of its
    // own, checked by a sample each draw and whole every few frames. Writing
    // every draw's indices into the ring was thousands of maps a frame.)
    struct IndexEntry { uint32_t start = 0, n = 0; uint64_t sample = 0, full = 0, full_at = 0; int topo = 0; };
    static std::unordered_map<uint64_t, IndexEntry> icache;
    static ID3D11Buffer* istatic = nullptr;
    static uint32_t itop = 0;
    static const bool no_icache = getenv("VEGAS_NO_INDEX_CACHE") != nullptr;
    constexpr uint32_t ISTATIC_BYTES = 32u << 20;
    if (!istatic && !no_icache) {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = ISTATIC_BYTES;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        g_dev->CreateBuffer(&bd, nullptr, &istatic);
    }
    const bool i32c = (initiator >> 11) & 1;
    const bool cacheable = istatic && source == 0 && !dump_this && prim != 8;
    uint64_t ikey = 0, isample = 0;
    const uint32_t ibytes = i32c ? 4 * count : 2 * ((count + 1) & ~1u);
    const uint8_t* isrc = phys() + (index_base & 0x1FFFFFFF);
    if (cacheable) {
        const uint32_t k[6] = {index_base, count, initiator & 0xFFF, index_info >> 30, regs[0x2102], prim};
        ikey = fnv(k, sizeof k);
        isample = sample_memory(isrc, ibytes);
        auto it = icache.find(ikey);
        if (it != icache.end() && it->second.sample == isample) {
            IndexEntry& e = it->second;
            bool ok = true;
            if (g_frame - e.full_at >= FULL_CHECK_FRAMES) {
                const uint64_t f = hash_memory(isrc, ibytes);
                ok = f == e.full;
                e.full_at = g_frame;
            }
            if (ok) {
                static ID3D11Buffer* bound_ib = nullptr;
                (void)bound_ib;
                g_ctx->IASetIndexBuffer(istatic, DXGI_FORMAT_R32_UINT, 0);
                g_ctx->IASetInputLayout(nullptr);
                g_ctx->IASetPrimitiveTopology((D3D11_PRIMITIVE_TOPOLOGY)e.topo);
                g_ctx->GSSetShader(nullptr, nullptr, 0);
                g_ctx->DrawIndexed(e.n, e.start, 0);
                return;
            }
        }
    }
    // the indices (with VGT_INDX_OFFSET added), as a list Direct3D draws
    static std::vector<uint32_t> idx;
    idx.resize(count);
    const bool i32 = (initiator >> 11) & 1;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v;
        if (source == 2) v = i;
        else if (source == 0) {
            const uint32_t e = index_info >> 30;
            uint32_t d;
            memcpy(&d, phys() + ((index_base + (i32 ? 4 * i : 2 * (i & ~1u))) & 0x1FFFFFFF), 4);
            d = xenos::swap_endian(d, e);
            v = i32 ? d : ((i & 1) ? d >> 16 : d & 0xFFFF);
        } else {
            const uint32_t d = (i32 ? i : i / 2) < inline_count ? inline_words[i32 ? i : i / 2] : 0;
            v = i32 ? d : ((i & 1) ? d >> 16 : d & 0xFFFF);
        }
        idx[i] = v + regs[0x2102];
    }
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    static std::vector<uint32_t> list;
    list.clear();
    switch (prim) {
        case 1: topo = D3D11_PRIMITIVE_TOPOLOGY_POINTLIST; list = idx; break;
        case 2: topo = D3D11_PRIMITIVE_TOPOLOGY_LINELIST; list = idx; break;
        case 3: topo = D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP; list = idx; break;
        case 4: list = idx; break;
        case 5: for (uint32_t k = 1; k + 1 < count; k++) list.insert(list.end(), {idx[0], idx[k], idx[k + 1]}); break;
        case 6: topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; list = idx; break;
        case 8: list = idx; break;                              // (the geometry shader makes rectangles)
        case 13: for (uint32_t k = 0; k + 3 < count; k += 4) list.insert(list.end(), {idx[k], idx[k + 1], idx[k + 2], idx[k], idx[k + 2], idx[k + 3]}); break;
        default: return;
    }
    if (list.empty() || list.size() * 4 > INDEX_BYTES) return;
    if (cacheable && list.size() * 4 <= ISTATIC_BYTES / 8) {
        if (itop + list.size() * 4 > ISTATIC_BYTES) { icache.clear(); itop = 0; }   // (full: start over)
        IndexEntry e;
        e.start = itop / 4;
        e.n = (uint32_t)list.size();
        e.sample = isample;
        e.full = hash_memory(isrc, ibytes);
        e.full_at = g_frame;
        e.topo = (int)topo;
        const D3D11_BOX box{itop, 0, 0, itop + (UINT)list.size() * 4, 1, 1};
        g_ctx->UpdateSubresource(istatic, 0, &box, list.data(), 0, 0);
        itop += (uint32_t)list.size() * 4;
        icache[ikey] = e;
        g_ctx->IASetIndexBuffer(istatic, DXGI_FORMAT_R32_UINT, 0);
        g_ctx->IASetInputLayout(nullptr);
        g_ctx->IASetPrimitiveTopology(topo);
        g_ctx->GSSetShader(nullptr, nullptr, 0);
        g_ctx->DrawIndexed(e.n, e.start, 0);
        return;
    }
    const UINT ib_at = (UINT)g_index_ring.put(list.data(), list.size() * 4, 4);
    g_ctx->IASetIndexBuffer(g_indices, DXGI_FORMAT_R32_UINT, ib_at);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(topo);
    g_ctx->GSSetShader(prim == 8 ? g_rect_gs : nullptr, nullptr, 0);
    if (g_dump_frame < 0 || (long)g_frame != g_dump_frame) {
        g_ctx->DrawIndexed((UINT)list.size(), 0, 0);
        if (g_td.on)
            tstamp("draw rt %03x f%u msaa %u ps %016llx vs %016llx idx %u", info[0] & 0xFFF, (info[0] >> 16) & 0xF, msaa,
                   mode == 4 && g_ps ? (unsigned long long)g_ps->id : 0ull, (unsigned long long)g_vs->id, (unsigned)list.size());
        return;
    }
    // (in a dumped frame: each draw's state, and how many samples it wrote -
    // and would have with no depth or stencil test and nothing written)
    static uint32_t traced = 0;
    static ID3D11Query* q = nullptr;
    static ID3D11BlendState* no_write = nullptr;
    if (!q) {
        D3D11_QUERY_DESC qd{D3D11_QUERY_OCCLUSION, 0};
        g_dev->CreateQuery(&qd, &q);
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].RenderTargetWriteMask = 0;
        g_dev->CreateBlendState(&bd, &no_write);
    }
    auto counted = [&]() -> uint64_t {
        uint64_t n = ~0ull;
        if (!q) { g_ctx->DrawIndexed((UINT)list.size(), 0, 0); return n; }
        g_ctx->Begin(q);
        g_ctx->DrawIndexed((UINT)list.size(), 0, 0);
        g_ctx->End(q);
        for (int spin = 0; spin < 2000000 && g_ctx->GetData(q, &n, sizeof n, 0) != S_OK; spin++) {}
        return n;
    };
    gpu_sync();                    // (what came before - EDRAM conversions too - not counted to this draw)
    const double gt0 = qpc_ms();
    const uint64_t wrote = counted();
    {
        // (the dumped frame's draws wait for their results one by one: the wait is the GPU's time for the draw)
        const double ms = qpc_ms() - gt0;
        char k[80];
        snprintf(k, sizeof k, "ps %016llx rt %03x f%u msaa %u",
                 (unsigned long long)(mode == 4 && g_ps ? fnv(g_ps->words.data(), g_ps->words.size() * 4) : 0), info[0] & 0xFFF,
                 (info[0] >> 16) & 0xF, msaa);
        auto& e = g_gpu_by_shader[k];
        e.first += ms;
        e.second++;
        // (and the draw itself, for telling time a vertex from time a pixel; and an empty wait's time)
        const double e0 = qpc_ms();
        gpu_sync();
        log_info("d3d11 gpu draw: %.3f ms (empty wait %.3f), vs %016llx ps %016llx, indices %zu, samples %llu, prim %u", ms,
                 qpc_ms() - e0, (unsigned long long)fnv(g_vs->words.data(), g_vs->words.size() * 4),
                 (unsigned long long)(mode == 4 && g_ps ? fnv(g_ps->words.data(), g_ps->words.size() * 4) : 0), list.size(),
                 (unsigned long long)wrote, prim);
    }
    // the vertex check: the translated vertex shader's first triangle, streamed
    // out, against the interpreter's - every draw of the dumped frame. (A
    // vertex shader is a valid stream-out "geometry shader" in Direct3D 11.)
    if (topo == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST && prim != 8 && list.size() >= 3 && !g_vs->vs_code.empty()) {
        static std::unordered_map<const Shader*, std::pair<ID3D11GeometryShader*, int>> so_gs;
        static ID3D11Buffer *so_buf = nullptr, *so_read = nullptr;
        static uint32_t checked = 0, bad = 0;
        static std::set<uint64_t> bad_told;
        if (!so_buf) {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = 3 * 17 * 16;
            bd.Usage = D3D11_USAGE_DEFAULT;
            bd.BindFlags = D3D11_BIND_STREAM_OUTPUT;
            g_dev->CreateBuffer(&bd, nullptr, &so_buf);
            bd.Usage = D3D11_USAGE_STAGING;
            bd.BindFlags = 0;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            g_dev->CreateBuffer(&bd, nullptr, &so_read);
        }
        auto& e = so_gs[g_vs];
        if (!e.first && e.second == 0) {
            e.second = -1;
            for (int n = 16; n >= 0; n--) {          // (as many interpolants as the shader has: trimmed)
                D3D11_SO_DECLARATION_ENTRY d[17] = {};
                d[0] = {0, "SV_POSITION", 0, 0, 4, 0};
                for (int k = 0; k < n; k++) d[1 + k] = {0, "TEXCOORD", (UINT)k, 0, 4, 0};
                UINT stride = (1 + n) * 16;
                if (SUCCEEDED(g_dev->CreateGeometryShaderWithStreamOutput(g_vs->vs_code.data(), g_vs->vs_code.size(), d, 1 + n, &stride, 1,
                                                                         D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &e.first))) {
                    e.second = n;
                    break;
                }
            }
        }
        if (e.first && so_buf && so_read) {
            const int n = e.second;
            const UINT zero = 0;
            g_ctx->GSSetShader(e.first, nullptr, 0);
            g_ctx->SOSetTargets(1, &so_buf, &zero);
            g_ctx->DrawIndexed(3, 0, 0);
            ID3D11Buffer* none = nullptr;
            g_ctx->SOSetTargets(1, &none, &zero);
            g_ctx->GSSetShader(nullptr, nullptr, 0);
            g_ctx->CopyResource(so_read, so_buf);
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(g_ctx->Map(so_read, 0, D3D11_MAP_READ, 0, &m))) {
                const float* gpu = (const float*)m.pData;
                static std::unordered_map<const Shader*, std::unique_ptr<xenos::Interpreter>> interps;
                auto& in = interps[g_vs];
                if (!in) in = std::make_unique<xenos::Interpreter>(g_vs->words.data(), g_vs->words.size(), xenos::ShaderType::Vertex);
                std::vector<float> consts(256 * 4);
                for (int i = 0; i < 1024; i++) consts[i] = as_float(regs[0x4000 + i]);
                xenos::ShaderEnv env;
                env.consts = consts.data();
                env.bools = regs + 0x4900;
                env.loops = regs + 0x4908;
                env.fetch = regs + 0x4800;
                env.physical = phys();
                float worst = 0;
                int worst_v = 0, worst_slot = -1;
                float wg[4] = {}, wc[4] = {};
                for (int v = 0; v < 3; v++) {
                    xenos::ShaderState cs;
                    cs.r[0][0] = (float)list[v];
                    in->run(cs, env);
                    const float* g = gpu + v * (1 + n) * 4;
                    // (the position as the translation places it: Xenos to NDC)
                    const float Wf = st.ndc_scale[3] != 0.0f ? cs.pos[3] : 1.0f;
                    float exp_pos[4];
                    for (int c = 0; c < 3; c++) exp_pos[c] = cs.pos[c] * st.ndc_scale[c] + st.ndc_offset[c] * Wf;
                    exp_pos[3] = Wf;
                    for (int slot = -1; slot < n; slot++) {
                        const float* want = slot < 0 ? exp_pos : cs.interp[slot];
                        const float* got = g + (slot + 1) * 4;
                        for (int c = 0; c < 4; c++) {
                            const float d = std::fabs(got[c] - want[c]) / std::max(1.0f, std::fabs(want[c]));
                            if (d > worst || (d != d)) {
                                worst = d != d ? 1e30f : d;
                                worst_v = v;
                                worst_slot = slot;
                                memcpy(wg, got, sizeof wg);
                                memcpy(wc, want, sizeof wc);
                            }
                        }
                    }
                }
                g_ctx->Unmap(so_read, 0);
                checked++;
                if (worst > 1e-3f) {
                    bad++;
                    if (bad_told.insert(g_vs->id).second || bad_told.size() < 200)
                        log_info("d3d11 vscheck: draw %u vs %016llx MISMATCH %.3g at vertex %u (index %u) %s%d: gpu (%.5g %.5g %.5g %.5g) "
                                 "interp (%.5g %.5g %.5g %.5g)",
                                 traced, (unsigned long long)g_vs->id, worst, worst_v, list[worst_v], worst_slot < 0 ? "pos" : "o", worst_slot,
                                 wg[0], wg[1], wg[2], wg[3], wc[0], wc[1], wc[2], wc[3]);
                }
                if (checked % 200 == 0) log_info("d3d11 vscheck: %u draws checked, %u mismatched", checked, bad);
            }
            g_ctx->GSSetShader(prim == 8 ? g_rect_gs : nullptr, nullptr, 0);
        }
    }
    uint64_t could = ~0ull;
    if (traced < 8000 && no_write) {
        g_ctx->OMSetBlendState(no_write, bf, 0xFFFFFFFF);
        g_ctx->OMSetDepthStencilState(g_no_depth, 0);
        could = counted();
        g_ctx->OMSetBlendState(blend_state(regs), bf, 0xFFFFFFFF);
        g_ctx->OMSetDepthStencilState(depth_state(regs), regs[0x210D] & 0xFF);
    }
    // (a triangle-list draw that covered nothing at all: does the interpreter
    // agree? Its first 300 triangles' area on screen, and their W and Z)
    if (could == 0 && prim == 4 && list.size() >= 3) {
        static std::unordered_map<const Shader*, std::unique_ptr<xenos::Interpreter>> interps;
        auto& in = interps[g_vs];
        if (!in) in = std::make_unique<xenos::Interpreter>(g_vs->words.data(), g_vs->words.size(), xenos::ShaderType::Vertex);
        std::vector<float> consts(256 * 4);
        for (int i = 0; i < 1024; i++) consts[i] = as_float(regs[0x4000 + i]);
        xenos::ShaderEnv env;
        env.consts = consts.data();
        env.bools = regs + 0x4900;
        env.loops = regs + 0x4908;
        env.fetch = regs + 0x4800;
        env.physical = phys();
        double area = 0, onscreen = 0;
        int tris = 0, nondegen = 0, wneg = 0;
        float zmin = 1e30f, zmax = -1e30f;
        for (size_t t = 0; t + 2 < list.size() && tris < 300; t += 3, tris++) {
            float sx3[3], sy3[3];
            bool ok = true;
            for (int k = 0; k < 3; k++) {
                xenos::ShaderState vs;
                vs.r[0][0] = (float)list[t + k];
                in->run(vs, env);
                float x = vs.pos[0], y = vs.pos[1], z = vs.pos[2];
                const float w = vs.pos[3];
                if (w <= 0) { wneg++; ok = false; }
                if (!(vte & (1u << 8)) && w != 0) { x /= w; y /= w; z /= w; }
                sx3[k] = x * xs + xo;
                sy3[k] = y * ys + yo;
                zmin = std::min(zmin, z * zs + zo);
                zmax = std::max(zmax, z * zs + zo);
            }
            const double a2 = std::fabs((double)(sx3[1] - sx3[0]) * (sy3[2] - sy3[0]) - (double)(sx3[2] - sx3[0]) * (sy3[1] - sy3[0])) * 0.5;
            if (a2 > 0.01) nondegen++;
            if (ok) {
                area += a2;
                const bool in_view = std::max({sx3[0], sx3[1], sx3[2]}) >= 0 && std::min({sx3[0], sx3[1], sx3[2]}) < 1280 &&
                                     std::max({sy3[0], sy3[1], sy3[2]}) >= 0 && std::min({sy3[0], sy3[1], sy3[2]}) < 720;
                if (in_view) onscreen += a2;
            }
        }
        log_info("d3d11 draw %u: covered nothing - interp: %d triangles, %d not degenerate, area %.0f (on screen %.0f), %d vertices w<=0, "
                 "z %.4g..%.4g", traced, tris, nondegen, area, onscreen, wneg, zmin, zmax);
    }
    // (a draw that wrote nothing, and a few that did: where the interpreter
    // puts its first triangle, and the vertex shader saved, for comparing with
    // the translation)
    static uint32_t shown_ok = 0;
    if (traced < 8000 && !list.empty() && (wrote == 0 || shown_ok < 20)) {
        if (wrote) shown_ok++;
        static std::unordered_map<const Shader*, std::unique_ptr<xenos::Interpreter>> interps;
        auto& in = interps[g_vs];
        if (!in) in = std::make_unique<xenos::Interpreter>(g_vs->words.data(), g_vs->words.size(), xenos::ShaderType::Vertex);
        std::vector<float> consts(256 * 4);
        for (int i = 0; i < 1024; i++) consts[i] = as_float(regs[0x4000 + i]);
        xenos::ShaderEnv env;
        env.consts = consts.data();
        env.bools = regs + 0x4900;
        env.loops = regs + 0x4908;
        env.fetch = regs + 0x4800;
        env.physical = phys();
        char text[600];
        int at = 0;
        for (size_t i = 0; i < std::min<size_t>(3, list.size()) && at < 300; i++) {
            xenos::ShaderState vs;
            vs.r[0][0] = (float)list[i];
            in->run(vs, env);
            float x = vs.pos[0], y = vs.pos[1], z = vs.pos[2];
            const float w = vs.pos[3];
            if (!(vte & (1u << 8)) && w != 0) { x /= w; y /= w; z /= w; }
            x = x * xs + xo; y = y * ys + yo;
            at += snprintf(text + at, sizeof text - at, " v%u=(%.4g %.4g %.4g %.4g)->(%.1f,%.1f z %.4g)", list[i], vs.pos[0], vs.pos[1],
                           vs.pos[2], w, x, y, z * zs + zo);
        }
        for (uint32_t k : g_vs->vfetch)
            if (at < 380) at += snprintf(text + at, sizeof text - at, " vf%u=%08x+%u", k, regs[0x4800 + k * 2] & 0x1FFFFFFC,
                                         ((regs[0x4800 + k * 2 + 1] >> 2) & 0xFFFFFF) * 4);
        log_info("d3d11 draw %u interp:%s", traced, text);
        static std::set<const Shader*> saved;
        if (saved.insert(g_vs).second) {
            const unsigned long long hv = (unsigned long long)fnv(g_vs->words.data(), g_vs->words.size() * 4);
            CreateDirectoryA("vegaslink_dump", nullptr);
            char path[128];
            snprintf(path, sizeof path, "vegaslink_dump\\vs_%016llx.bin", hv);
            if (FILE* f = fopen(path, "wb")) { fwrite(g_vs->words.data(), 4, g_vs->words.size(), f); fclose(f); }
            snprintf(path, sizeof path, "vegaslink_dump\\vs_%016llx.hlsl", hv);
            std::string err;
            const std::string src = xenos::translate_hlsl(g_vs->words.data(), g_vs->words.size(), xenos::ShaderType::Vertex, &err, nullptr, nullptr);
            if (FILE* f = fopen(path, "wb")) { fwrite(src.data(), 1, src.size(), f); fclose(f); }
            // (and this draw's constants and fetch constants, for running it here)
            snprintf(path, sizeof path, "vegaslink_dump\\vs_%016llx_regs.bin", hv);
            if (FILE* f = fopen(path, "wb")) { fwrite(regs + 0x4000, 4, 0x1000, f); fclose(f); }
        }
    }
    if (traced++ < 8000)
        log_info("d3d11 draw %u: rt %03x f%u (mask %04x) msaa %u pitch %u, depth %03x ctl %08x, blend %08x colorctl %08x, "
                 "prim %u count %u, vs %016llx ps %016llx, scissor %ld,%ld-%ld,%ld, vte %03x, samples %lld (untested %lld)",
                 traced - 1, info[0] & 0xFFF, (info[0] >> 16) & 0xF, regs[0x2104] & 0xFFFF, msaa, pitch, regs[0x2002] & 0xFFF,
                 regs[0x2200], regs[0x2201], colorctl, prim, count,
                 (unsigned long long)fnv(g_vs->words.data(), g_vs->words.size() * 4),
                 (unsigned long long)(mode == 4 && g_ps ? fnv(g_ps->words.data(), g_ps->words.size() * 4) : 0),
                 (long)sc.left, (long)sc.top, (long)sc.right, (long)sc.bottom, vte & 0x3FF, (long long)wrote, (long long)could);
}

void tdraw_frame() {
    if (!td_enabled()) return;
    if (g_td.on) {
        // (the frame timed: closed)
        g_ctx->End(g_td.dj);
        g_td.on = false;
        g_td.pending = true;
        return;
    }
    if (g_td.pending && g_frame >= g_td.frame + 4) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        int spins = 0;
        while (g_ctx->GetData(g_td.dj, &dj, sizeof dj, 0) != S_OK && spins++ < 1000000) {}
        std::vector<UINT64> t(g_td.n);
        bool ok = !dj.Disjoint && dj.Frequency;
        for (int i = 0; ok && i < g_td.n; i++) {
            spins = 0;
            while (g_ctx->GetData(g_td.q[i], &t[i], sizeof t[i], 0) != S_OK && spins++ < 1000000) {}
        }
        g_td.pending = false;
        if (!ok || g_td.n < 2) return;
        const double f = 1000.0 / (double)dj.Frequency;
        struct Item { double ms; int i; };
        std::vector<Item> items;
        std::map<std::string, std::pair<double, int>> by_ps, by_rt;
        double total = 0;
        for (int i = 1; i < g_td.n; i++) {
            const double ms = (double)(t[i] - t[i - 1]) * f;
            total += ms;
            items.push_back({ms, i});
            const std::string l = g_td.labels[i].label;
            const size_t p = l.find(" ps ");
            std::string ps = p == std::string::npos ? l : l.substr(p + 4, 16);
            std::string rt = l.substr(0, std::min<size_t>(l.size(), l.find(" ps ") == std::string::npos ? l.size() : l.find(" ps ")));
            by_ps[ps].first += ms; by_ps[ps].second++;
            by_rt[rt].first += ms; by_rt[rt].second++;
        }
        log_info("time draws: frame %llu, %d events, %.1f ms from the first to the last", (unsigned long long)g_td.frame, g_td.n, total);
        auto top = [&](const char* what, std::map<std::string, std::pair<double, int>>& m) {
            std::vector<std::pair<double, std::string>> v;
            for (auto& [k, x] : m) v.push_back({x.first, k + " (" + std::to_string(x.second) + ")"});
            std::sort(v.rbegin(), v.rend());
            for (size_t i = 0; i < v.size() && i < 25; i++) log_info("time draws by %s: %7.2f ms  %s", what, v[i].first, v[i].second.c_str());
        };
        top("pixel shader", by_ps);
        top("target", by_rt);
        std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.ms > b.ms; });
        for (size_t i = 0; i < items.size() && i < 40; i++)
            log_info("time draws: %7.3f ms  #%d %s", items[i].ms, items[i].i, g_td.labels[items[i].i].label);
        return;
    }
    if (!g_td.pending && g_frame % 300 == 0 && g_frame_draws >= 300) {
        if (!g_td.dj) {
            D3D11_QUERY_DESC d{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            g_dev->CreateQuery(&d, &g_td.dj);
            g_td.q.resize(12000);
            g_td.labels.resize(12000);
            D3D11_QUERY_DESC ts{D3D11_QUERY_TIMESTAMP, 0};
            for (auto& q : g_td.q) g_dev->CreateQuery(&ts, &q);
        }
        g_ctx->Begin(g_td.dj);
        g_td.n = 0;
        g_td.on = true;
        g_td.frame = g_frame;
        tstamp("frame start");
    }
}

void swap(const uint32_t fc[6], uint64_t) {
    if (!enabled()) return;
    tdraw_frame();
    g_frame++;
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    // (F12, or by itself once: after 20 s of frames with many draws, in a
    // mission, a dump of the next frame for finding a black picture)
    static uint32_t busy_frames = 0;
    static bool auto_dumped = getenv("VEGAS_D3D_AUTODUMP") == nullptr;   // (the automatic dump after 600 busy frames: only with VEGAS_D3D_AUTODUMP - it froze the game for seconds once a session)
    busy_frames = g_frame_draws >= 300 ? busy_frames + 1 : 0;
    // (a dump on request without a keyboard: a file named vegaslink_dump_now
    // in the game folder, checked twice a second and deleted)
    if (g_frame % 15 == 0 && GetFileAttributesA("vegaslink_dump_now") != INVALID_FILE_ATTRIBUTES) {
        DeleteFileA("vegaslink_dump_now");
        g_f12 = true;
    }
    // (the debug keys without a keyboard: vegaslink_key in the game folder,
    // one command a line - F5, F7, "skip <ps hash>" (its draws left out),
    // "unskip" - read and deleted)
    if (g_frame % 15 == 7 && GetFileAttributesA("vegaslink_key") != INVALID_FILE_ATTRIBUTES) {
        if (FILE* f = fopen("vegaslink_key", "rb")) {
            char line[128];
            while (fgets(line, sizeof line, f)) {
                unsigned long long h = 0;
                if (!strncmp(line, "F5", 2)) { g_knob_bias = (g_knob_bias + 1) % 5; log_info("debug: polygon offset x%g", BIAS_STEPS[g_knob_bias]); }
                else if (!strncmp(line, "F7", 2)) { g_knob_no_light = !g_knob_no_light; log_info("debug: light mask shader %s", g_knob_no_light ? "off" : "on"); }
                else if (!strncmp(line, "F12", 3)) g_f12 = true;
                else if (!strncmp(line, "F9", 2) || !strncmp(line, "gamma", 5)) { g_switches ^= 1; log_info("debug: gamma textures decoded, the picture encoded: %s", (g_switches & 1) ? "on" : "off"); }
                else if (sscanf(line, "skip %llx", &h) == 1) { g_skip_ps.insert(h); log_info("debug: skipping ps %016llx", h); }
                else if (!strncmp(line, "unskip", 6)) { g_skip_ps.clear(); log_info("debug: skipping nothing"); }
                else if (sscanf(line, "zbias %d", &g_zbias) == 1) log_info("debug: GEQUAL colour draws pulled forward %d units", g_zbias);
                else if (!strncmp(line, "nocull", 6)) { g_no_cull = !g_no_cull; log_info("debug: culling %s", g_no_cull ? "off" : "on"); }
                else if (!strncmp(line, "vfull", 5)) { g_vfull = !g_vfull; log_info("debug: vertex data compared whole every draw: %s", g_vfull ? "on" : "off"); }
            }
            fclose(f);
        }
        DeleteFileA("vegaslink_key");
    }
    const bool f12 = g_f12;
    g_f12 = false;
    if (f12 || (!auto_dumped && busy_frames >= 600)) {
        if (!f12) auto_dumped = true;
        g_dump_frame = (long)g_frame + 1;
        log_info("d3d11: %s: dumping frame %ld's resolves to vegaslink_dump\\ (this frame: %u draws, %u skipped)", f12 ? "F12" : "auto",
                 g_dump_frame, g_frame_draws, g_draws_skipped - g_frame_skipped0);
    }
    if (g_dump_frame >= 0 && (long)g_frame == g_dump_frame + 1) probe_save();
    if ((long)g_frame + 1 == g_dump_frame && g_probe_uav) {
        const UINT zero[4] = {0, 0, 0, 0};
        g_ctx->ClearUnorderedAccessViewUint(g_probe_uav, zero);
    }
    if ((long)g_frame == g_dump_frame)
        log_info("d3d11 dump: frame %ld had %u draws, %u skipped, shown from %08x (format %u, swizzle %03x, endian %u)", g_dump_frame, g_frame_draws,
                 g_draws_skipped - g_frame_skipped0, xenos::decode_fetch_constant(fc).base_address & 0x1FFFFFFF,
                 (unsigned)xenos::decode_fetch_constant(fc).format, xenos::decode_fetch_constant(fc).swizzle, xenos::decode_fetch_constant(fc).endian);
    g_frame_draws = 0;
    g_frame_skipped0 = g_draws_skipped;
    const xenos::TextureInfo t = xenos::decode_fetch_constant(fc);
    Resolved* r = resolved_at(t.base_address & 0x1FFFFFFF);
    ID3D11Texture2D* back = nullptr;
    if (r && SUCCEEDED(g_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back))) {
        ID3D11RenderTargetView* rtv = nullptr;
        g_dev->CreateRenderTargetView(back, nullptr, &rtv);
        if (rtv) {
            unbind_outputs();
            UtilCB u{};
            u.uv_scale[0] = std::min(1.0f, (float)t.width / (float)r->pitch);
            u.uv_scale[1] = std::min(1.0f, (float)t.height / (float)r->height);
            u.dst_info[3] = (int32_t)t.swizzle;
            u.uv_scale[3] = (g_switches & 1) ? 1.0f : 0.0f;
            // the game's gamma ramp: the PWL one for a 10-bit front buffer, the table otherwise
            static ID3D11Texture2D* gamma_tex = nullptr;
            static ID3D11ShaderResourceView* gamma_srv = nullptr;
            static uint32_t gamma_gen = ~0u;
            static int gamma_pwl = -1;
            static const bool no_gamma = getenv("VEGAS_NO_GAMMA_RAMP") != nullptr;
            const uint32_t ff = (uint32_t)t.format;
            const int pwl = (ff == 7 || ff == 54) ? 1 : 0;
            if (!no_gamma) {
                if (!gamma_tex) {
                    D3D11_TEXTURE2D_DESC gd{};
                    gd.Width = 1024;
                    gd.Height = 1;
                    gd.MipLevels = 1;
                    gd.ArraySize = 1;
                    gd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                    gd.SampleDesc.Count = 1;
                    gd.Usage = D3D11_USAGE_DEFAULT;
                    gd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    if (SUCCEEDED(g_dev->CreateTexture2D(&gd, nullptr, &gamma_tex))) g_dev->CreateShaderResourceView(gamma_tex, nullptr, &gamma_srv);
                }
                if (gamma_srv && (gamma_gen != gpu_gamma_generation() || gamma_pwl != pwl)) {
                    static float ramp[1024 * 4];
                    gamma_gen = gpu_gamma_ramp(pwl != 0, ramp);
                    gamma_pwl = pwl;
                    g_ctx->UpdateSubresource(gamma_tex, 0, nullptr, ramp, sizeof ramp, 0);
                }
                u.dst_info[2] = gamma_srv ? 1 : 0;
            }
            upload(g_util_cb, &u, sizeof u);
            if (u.dst_info[2]) g_ctx->PSSetShaderResources(1, 1, &gamma_srv);
            g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
            D3D11_VIEWPORT vp = {0, 0, 1280, 720, 0.0f, 1.0f};
            g_ctx->RSSetViewports(1, &vp);
            g_ctx->RSSetState(g_raster_plain);
            g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
            g_ctx->OMSetDepthStencilState(g_no_depth, 0);
            g_ctx->IASetInputLayout(nullptr);
            g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g_ctx->VSSetShader(g_util_vs, nullptr, 0);
            g_ctx->GSSetShader(nullptr, nullptr, 0);
            g_ctx->PSSetShader(g_window_ps, nullptr, 0);
            g_ctx->PSSetConstantBuffers(0, 1, &g_util_cb); g_util_binds++;
            g_ctx->PSSetShaderResources(0, 1, &r->srv);
            g_ctx->PSSetSamplers(0, 1, &g_linear);
            g_ctx->Draw(3, 0);
            unbind_outputs();
            rtv->Release();
        }
        // (the capture: a few seconds of what's shown, at half size, raw RGB
        // frames one after another in vegaslink_capture.raw - started by a
        // vegaslink_capture_now file. Read three frames late, not to stall.)
        {
            static ID3D11Texture2D* cap[3] = {};
            static int cap_frames = 0, cap_at = 0, cap_pending = 0, cap_step = 2;
            static double cap_start_ms = 0;
            static int cap_want = 0;
            // (the file may hold "<seconds to wait> <frames> <step>": started
            // later - the game pauses while its window isn't in front - and
            // longer at a smaller size: step 4 is 320x180)
            if (g_frame % 15 == 11 && GetFileAttributesA("vegaslink_capture_now") != INVALID_FILE_ATTRIBUTES) {
                double delay = 0;
                int frames = 150, step = 2;
                if (FILE* f = fopen("vegaslink_capture_now", "rb")) {
                    if (fscanf(f, "%lf %d %d", &delay, &frames, &step) < 1) delay = 0;
                    fclose(f);
                }
                DeleteFileA("vegaslink_capture_now");
                DeleteFileA("vegaslink_capture.raw");
                cap_step = (step == 4) ? 4 : 2;
                cap_want = std::max(1, std::min(frames, 2000));
                cap_start_ms = qpc_ms() + std::max(0.0, delay) * 1000.0;
                cap_pending = 0;
                log_info("d3d11: capturing %d frames (%dx%d RGB) to vegaslink_capture.raw in %.0f s", cap_want, 1280 / cap_step,
                         720 / cap_step, delay);
            }
            if (cap_want && qpc_ms() >= cap_start_ms) {
                cap_frames = cap_want;
                cap_want = 0;
                log_info("d3d11: capture started");
            }
            if (cap_frames > 0 || cap_pending > 0) {
                if (!cap[0]) {
                    D3D11_TEXTURE2D_DESC cd{};
                    back->GetDesc(&cd);
                    cd.Usage = D3D11_USAGE_STAGING;
                    cd.BindFlags = 0;
                    cd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    cd.MiscFlags = 0;
                    for (auto& c : cap) g_dev->CreateTexture2D(&cd, nullptr, &c);
                }
                if (cap[0]) {
                    if (cap_pending >= 2 || (cap_frames == 0 && cap_pending > 0)) {   // (the oldest one out)
                        ID3D11Texture2D* c = cap[(cap_at + 3 - cap_pending) % 3];
                        D3D11_MAPPED_SUBRESOURCE m;
                        if (SUCCEEDED(g_ctx->Map(c, 0, D3D11_MAP_READ, 0, &m))) {
                            const int cw = 1280 / cap_step, ch = 720 / cap_step;
                            static std::vector<uint8_t> rgb;
                            rgb.resize((size_t)cw * ch * 3);
                            for (int y = 0; y < ch; y++) {
                                const uint8_t* row = (const uint8_t*)m.pData + (size_t)(cap_step * y) * m.RowPitch;
                                for (int x = 0; x < cw; x++) memcpy(&rgb[((size_t)y * cw + x) * 3], row + 4 * cap_step * x, 3);
                            }
                            g_ctx->Unmap(c, 0);
                            if (FILE* f = fopen("vegaslink_capture.raw", "ab")) { fwrite(rgb.data(), 1, rgb.size(), f); fclose(f); }
                        }
                        cap_pending--;
                    }
                    if (cap_frames > 0) {
                        g_ctx->CopyResource(cap[cap_at], back);
                        cap_at = (cap_at + 1) % 3;
                        cap_pending++;
                        if (--cap_frames == 0) log_info("d3d11: capture: last frame taken");
                    }
                }
            }
        }
        back->Release();
    }
    {
        Timed t(P_PRESENT);
        g_swap->Present(0, 0);
    }
    g_shown++;
    g_prof_frames++;
    {
        // (the GPU segments: this frame's closed, one three frames back read, the next begun)
        SegFrame& f = g_seg[g_seg_at & 3];
        if (f.live) {
            seg(-1);
            g_ctx->End(f.dj);
        }
        g_seg_at++;
        SegFrame& old = g_seg[(g_seg_at + 1) & 3];
        if (old.live && old.n > 1) {
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
            UINT64 prev = 0, t = 0;
            bool ok = g_ctx->GetData(old.dj, &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && !dj.Disjoint && dj.Frequency;
            for (int i = 0; ok && i < old.n; i++) {
                if (g_ctx->GetData(old.q[i], &t, sizeof t, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) { ok = false; break; }
                if (i > 0 && old.cat[i] >= 0 && old.cat[i] < S_COUNT) g_seg_ms[old.cat[i]] += (double)(t - prev) * 1000.0 / (double)dj.Frequency;
                prev = t;
            }
            if (ok) g_seg_frames++;
        }
        SegFrame& nf = g_seg[g_seg_at & 3];
        if (!nf.dj) {
            D3D11_QUERY_DESC dd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, td{D3D11_QUERY_TIMESTAMP, 0};
            g_dev->CreateQuery(&dd, &nf.dj);
            for (int i = 0; i < SEG_MAX; i++) g_dev->CreateQuery(&td, &nf.q[i]);
        }
        nf.n = 0;
        nf.live = nf.dj != nullptr;
        if (nf.live) {
            g_ctx->Begin(nf.dj);
            g_ctx->End(nf.q[0]);
            nf.cat[0] = -1;
            nf.n = 1;
        }
        g_seg_cat = S_OTHER;
    }
    // (the GPU's time for each frame: timestamps either side, read back a few frames later)
    static ID3D11Query *disjoint[4], *t0[4], *t1[4];
    static bool made = false, live[4] = {};
    static uint32_t at = 0;
    if (!made) {
        made = true;
        D3D11_QUERY_DESC dj{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, ts{D3D11_QUERY_TIMESTAMP, 0};
        for (int i = 0; i < 4; i++) { g_dev->CreateQuery(&dj, &disjoint[i]); g_dev->CreateQuery(&ts, &t0[i]); g_dev->CreateQuery(&ts, &t1[i]); }
    } else if (disjoint[at & 3]) {
        g_ctx->End(t1[at & 3]);
        g_ctx->End(disjoint[at & 3]);
        live[at & 3] = true;
        at++;
    }
    const uint32_t old_i = (at + 1) & 3;     // (three frames back)
    if (live[old_i] && disjoint[old_i]) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
        UINT64 a, b;
        if (g_ctx->GetData(disjoint[old_i], &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
            g_ctx->GetData(t0[old_i], &a, sizeof a, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
            g_ctx->GetData(t1[old_i], &b, sizeof b, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
            if (!dj.Disjoint && dj.Frequency) { g_gpu_ms += (double)(b - a) * 1000.0 / (double)dj.Frequency; g_gpu_samples++; }
            live[old_i] = false;
        }
    }
    if (disjoint[at & 3] && !live[at & 3]) {
        g_ctx->Begin(disjoint[at & 3]);
        g_ctx->End(t0[at & 3]);
    }
}

uint64_t frames_shown() { return g_shown; }

void status(const char* text) {
    if (!g_hwnd) return;
    char title[600];
    const double n = g_prof_frames ? (double)g_prof_frames : 1.0;
    snprintf(title, sizeof title,
             "VegasLink (Direct3D 11) - %s | ms a frame: draws %.0f (vertices %.0f, textures %.0f, indices+draw %.0f, constants %.0f), "
             "resolves %.0f, EDRAM %.0f, present %.0f, GPU %.0f | compiling %u, failed %u",
             text, g_prof[P_DRAW] / n, g_prof[P_VERTEX] / n, g_prof[P_TEXTURE] / n, g_prof[P_INDEX] / n, g_prof[P_CONST] / n,
             g_prof[P_RESOLVE] / n, g_prof[P_EDRAM] / n, g_prof[P_PRESENT] / n, g_gpu_samples ? g_gpu_ms / g_gpu_samples : 0.0,
             g_compiling.load(), g_shaders_failed.load());
    log_info("d3d11 timing: %s | vertex data a frame: %.1f in place, %.1f in the ring, %.0f KB | target changes a frame %.0f", title + 27,
             g_vertex_uploads / n, g_vring_puts / n, g_vertex_upload_bytes / n / 1024.0, g_rt_changes / n);
    g_vertex_uploads = g_vring_puts = g_rt_changes = 0;
    g_vertex_upload_bytes = 0;
    if (g_seg_frames) {
        char line[400];
        int at = snprintf(line, sizeof line, "d3d11 GPU ms a frame:");
        for (int i = 0; i < S_COUNT; i++) at += snprintf(line + at, sizeof line - at, " %s %.1f,", SEG_NAMES[i], g_seg_ms[i] / g_seg_frames);
        log_info("%s", line);
        snprintf(title, sizeof title, "VegasLink - [F5 offset x%g, F7 light %s, F9 gamma %s] %s | optimizing %u | GPU ms: scene %.0f, mask+post %.0f, motion %.0f, shadow+bloom %.0f, other %.0f, resolves %.0f, EDRAM %.0f, clears %.0f",
                 BIAS_STEPS[g_knob_bias], g_knob_no_light ? "off" : "on", (g_switches & 1) ? "on" : "off", text, g_opt_pending.load(), g_seg_ms[0] / g_seg_frames, g_seg_ms[1] / g_seg_frames, g_seg_ms[2] / g_seg_frames, g_seg_ms[3] / g_seg_frames,
                 g_seg_ms[4] / g_seg_frames, g_seg_ms[5] / g_seg_frames, g_seg_ms[6] / g_seg_frames, g_seg_ms[7] / g_seg_frames);
        SetWindowTextA(g_hwnd, title);
    }
    for (double& v : g_seg_ms) v = 0;
    g_seg_frames = 0;
    for (double& v : g_prof) v = 0;
    g_prof_frames = 0;
    g_gpu_ms = 0;
    g_gpu_samples = 0;
    SetWindowTextA(g_hwnd, title);
}

}  // namespace d3d

#else

namespace d3d {
bool enabled() { return false; }
void init(uint8_t*) {}
void load_shader(uint32_t, const uint32_t*, uint32_t) {}
void draw(const uint32_t*, uint32_t, uint32_t, uint32_t, const uint32_t*, uint32_t) {}
void swap(const uint32_t*, uint64_t) {}
uint64_t frames_shown() { return 0; }
void status(const char*) {}
}  // namespace d3d

#endif

#ifdef _WIN32
// (NVIDIA Optimus and AMD switchable graphics: run this program on the fast GPU)
extern "C" {
__declspec(dllexport) unsigned long NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif
