// setup_test.cpp - VegasLink's setup (port/runtime/setup_core.h) on the command line, for testing it away
// from Windows: checks a game source and a title update and installs them to a folder.
//
//   setup_test GAME TITLE_UPDATE OUT_DIR     (GAME: a disc image, a folder of its files, or its default.xex)
//   setup_test --stfs PACKAGE NAME OUT_FILE  (one file out of a console content package)
#include <cstdio>
#include "../runtime/setup_core.h"

int main(int argc, char** argv) {
    using namespace setup;
    if (argc == 5 && std::string(argv[1]) == "--stfs") {
        std::vector<uint8_t> d, out;
        uint32_t title = 0, type = 0;
        if (!read_whole(argv[2], d, 1ull << 30) || !stfs_extract(d, argv[3], out, &title, &type)) { printf("not found\n"); return 1; }
        std::ofstream(argv[4], std::ios::binary).write((const char*)out.data(), (std::streamsize)out.size());
        printf("title %08X type %08X: %zu bytes, SHA-1 %s\n", title, type, out.size(), sha1_hex(out.data(), out.size()).c_str());
        return 0;
    }
    if (argc != 4) { fprintf(stderr, "setup_test GAME TITLE_UPDATE OUT_DIR\n"); return 2; }
    Game g;
    Found f = check_game(argv[1], g);
    printf("game: %s %s (%zu files, %.1f MB)\n", f.ok ? "OK" : "NO", f.message.c_str(), g.files, g.bytes / 1048576.0);
    std::vector<uint8_t> xexp;
    Found t = check_title_update(argv[2], xexp);
    printf("title update: %s %s\n", t.ok ? "OK" : "NO", t.message.c_str());
    if (!f.ok || !t.ok) return 1;
    Progress pr;
    int last = -1;
    pr.report = [&](uint64_t done, uint64_t total, const std::string&) {
        const int pct = total ? (int)(done * 100 / total) : 100;
        if (pct / 25 != last) { printf("  %d%%\n", pct); last = pct / 25; }
    };
    std::string err;
    if (!install(g, xexp, argv[3], pr, err)) { printf("install failed: %s\n", err.c_str()); return 1; }
    printf("installed: %s\n", installed(argv[3]) ? "yes" : "NO");
    return 0;
}
