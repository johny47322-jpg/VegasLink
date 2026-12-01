// xex_tool.cpp - the install step's executable tools, on XenonRecomp's XenonUtils (build.sh):
//   xex_tool apply default.xex default.xexp out.xex    a title update's delta patch, applied
//   xex_tool image file.xex out.img                     the loaded image (base 0x82000000), for tu_map.py
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

#include "image.h"
#include "xex_patcher.h"

int main(int argc, char** argv) {
    if (argc == 5 && !strcmp(argv[1], "apply")) {
        const auto r = XexPatcher::apply(argv[2], argv[3], argv[4]);
        if (r != XexPatcher::Result::Success) {
            fprintf(stderr, "xex_tool: the title update's patch didn't apply to %s (%d)\n", argv[2], (int)r);
            return 1;
        }
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "image")) {
        std::ifstream f(argv[2], std::ios::binary);
        std::vector<uint8_t> x((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        Image img = Image::ParseImage(x.data(), x.size());
        if (!img.data) {
            fprintf(stderr, "xex_tool: %s doesn't load\n", argv[2]);
            return 1;
        }
        FILE* o = fopen(argv[3], "wb");
        if (!o || fwrite(img.data.get(), 1, img.size, o) != img.size) return 1;
        fclose(o);
        return 0;
    }
    fprintf(stderr, "usage: xex_tool apply default.xex default.xexp out.xex | xex_tool image file.xex out.img\n");
    return 2;
}
