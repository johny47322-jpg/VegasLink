// interp_test.cpp - the shader interpreter on hand-made programs: an export,
// a vertex fetch from big-endian memory, a scalar operation, predication.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../xenos_interp.h"

static int failed = 0;
#define CHECK(c) do { if (!(c)) { printf("FAILED: %s (line %d)\n", #c, __LINE__); failed++; } } while (0)

int main() {
    using namespace xenos;
    float consts[256 * 4] = {};
    uint32_t bools[8] = {}, loops[32] = {}, fetch[192] = {};
    std::vector<uint8_t> phys(0x10000);
    ShaderEnv env;
    env.consts = consts;
    env.bools = bools;
    env.loops = loops;
    env.fetch = fetch;
    env.physical = phys.data();

    {   // exec_end 1 x1; max oPos, r0, r0
        const uint32_t w[] = {0x00001001, 0x00002000, 0, 0xC80F803E, 0, 0xC2000000};
        Interpreter in(w, 6, ShaderType::Vertex);
        ShaderState s;
        s.r[0][0] = 1; s.r[0][1] = 2; s.r[0][2] = 3; s.r[0][3] = 4;
        in.run(s, env);
        CHECK(s.pos[0] == 1 && s.pos[1] == 2 && s.pos[2] == 3 && s.pos[3] == 4);
    }
    {   // exec 2 x1 [F]; exec_end 3 x1; vfetch r0.xy11, r0.x, vf0 (32_32_FLOAT, stride 2); max oPos, r0, r0
        const uint32_t w[] = {0x00011002, 0x10031000, 0x20000000,   // exec 2 x1 [F] | exec_end 3 x1
                              0, 0, 0,
                              0x00080000, 0x00250B48, 0x00000002,
                              0xC80F803E, 0, 0xC2000000};
        // vertex 1 of a buffer at 0x100: (5.5, -2.0), big-endian, 8-in-32
        const float xy[2] = {5.5f, -2.0f};
        for (int i = 0; i < 2; i++) {
            uint32_t v;
            memcpy(&v, &xy[i], 4);
            v = __builtin_bswap32(v);
            memcpy(phys.data() + 0x100 + 8 + 4 * i, &v, 4);
        }
        fetch[0] = 0x100 | 3;         // (type 3: vertex)
        fetch[1] = 2;                 // 8-in-32
        Interpreter in(w, 12, ShaderType::Vertex);
        ShaderState s;
        s.r[0][0] = 1;
        in.run(s, env);
        CHECK(s.pos[0] == 5.5f && s.pos[1] == -2.0f && s.pos[2] == 1.0f && s.pos[3] == 1.0f);
    }
    {   // a scalar rcp into r1.x (not an export), then a predicated export that doesn't run
        // exec_end 1 x2; rcp r1.x, c0.x; (p0) max oC0, r1, r1
        const uint32_t w[] = {0x00002001, 0x00002000, 0,
                              (19u << 26) | (1u << 20) | (1u << 8), 0, 0x00000000,
                              0xC80F8000, 1u << 28 | 1u << 27, 0xC2010100};
        consts[0] = 4.0f;
        Interpreter in(w, 9, ShaderType::Pixel);
        ShaderState s;
        in.run(s, env);
        CHECK(s.r[1][0] == 0.25f);
        CHECK(s.ps == 0.25f);
        CHECK(s.color[0][0] == 0.0f);       // (p0 is false: the export didn't run)
    }
    printf(failed ? "%d failed\n" : "all passed\n", failed);
    return failed ? 1 : 0;
}
