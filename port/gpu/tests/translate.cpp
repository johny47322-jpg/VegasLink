// translate.cpp - prints the HLSL for shader microcode files (gpu.cpp's
// VEGAS_DUMP_SHADERS: vs_*.bin, ps_*.bin), or why it can't.
//   translate FILE...
//   translate --self-test
#include <cstdio>
#include <string>
#include <vector>

#include "../xenos_shader.h"

// a hand-made shader: one exec_end running one ALU instruction that exports
// max(r0, r0) to the position (no game data in the repository)
static int self_test() {
    const uint32_t words[] = {
        0x00001001, 0x00002000, 0x00000000,   // exec_end 1 x1 [A]; nop
        0xC80F803E, 0x00000000, 0xC2000000,   // max oPos.xyzw, r0, r0 (scalar: retain_prev)
    };
    std::string err;
    const std::string h = xenos::translate_hlsl(words, 6, xenos::ShaderType::Vertex, &err);
    int bad = 0;
    for (const char* want : {"float4 v = max((r[0].xyzw), (r[0].xyzw));", "oPos.xyzw = v.xyzw;",
                             "r[0].x = (float)vertex_id;"})
        if (h.find(want) == std::string::npos) { printf("missing: %s\n", want); bad++; }
    if (h.find("ps = s;") != std::string::npos) { printf("retain_prev wrote ps\n"); bad++; }
    printf(bad ? "self test failed\n%s\n" : "self test passed\n", h.c_str());
    return bad;
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--self-test") return self_test() ? 1 : 0;
    int failed = 0;
    for (int i = 1; i < argc; i++) {
        FILE* f = fopen(argv[i], "rb");
        if (!f) { fprintf(stderr, "%s: can't open\n", argv[i]); return 1; }
        std::vector<uint32_t> w;
        unsigned char b[4];
        while (fread(b, 1, 4, f) == 4) w.push_back((uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]);
        fclose(f);
        const std::string name = argv[i];
        const bool pixel = name.find("ps_") != std::string::npos;
        std::string err;
        const std::string hlsl = xenos::translate_hlsl(w.data(), w.size(), pixel ? xenos::ShaderType::Pixel : xenos::ShaderType::Vertex, &err);
        if (hlsl.empty()) { printf("// %s: not translated: %s\n", argv[i], err.c_str()); failed++; continue; }
        printf("// ===== %s\n%s\n", argv[i], hlsl.c_str());
    }
    return failed ? 2 : 0;
}
