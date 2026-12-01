// player_test.cpp - the player's name and XUID (player.h): the XUID pinned once and kept through renames,
// the gamertag rules, and the week between name changes.
//   c++ -std=c++17 port/runtime/tests/player_test.cpp -o player_test && ./player_test
#include <cstdio>
#include "../player.h"

static std::filesystem::path g_dir;
std::filesystem::path host_data_dir() { return g_dir; }

static int failed = 0;
#define CHECK(c) do { if (!(c)) { printf("FAILED: %s (line %d)\n", #c, __LINE__); failed++; } } while (0)

int main() {
    g_dir = std::filesystem::temp_directory_path() / "vegaslink_player_test";
    std::filesystem::remove_all(g_dir);
    std::filesystem::create_directories(g_dir);
    setenv("HOSTNAME", "ALLY", 1);
    unsetenv("VEGAS_GAMERTAG");

    // a player from before player.txt: their XUID is the one their name and computer made, pinned
    const uint64_t before = player::legacy_xuid("ALLY");
    player::File f = player::load_pinned();
    CHECK(f.xuid == before);
    CHECK(f.name == "ALLY");
    CHECK(f.changed == 0);
    CHECK(player::next_change(f, 1000) == 0);            // (never chosen: free to choose)

    // renaming keeps the XUID
    f.name = "Logan Keller";
    f.changed = 1000;
    CHECK(player::save(f));
    const player::File g = player::load_pinned();
    CHECK(g.xuid == before);
    CHECK(g.name == "Logan Keller");

    // a week between changes, and a clock turned back doesn't shorten it
    CHECK(player::next_change(g, 1000 + 3600) == 1000 + player::NAME_COOLDOWN);
    CHECK(player::next_change(g, 1000 + player::NAME_COOLDOWN) == 0);
    CHECK(player::next_change(g, 10) == 1000 + player::NAME_COOLDOWN);

    // the gamertag rules
    std::string why;
    CHECK(player::valid_name("Logan Keller", why));
    CHECK(player::valid_name("R6V Fan 2006", why));
    CHECK(!player::valid_name("", why));
    CHECK(!player::valid_name("1Logan", why));
    CHECK(!player::valid_name("Logan  Keller", why));
    CHECK(!player::valid_name("Logan ", why));
    CHECK(!player::valid_name("ThisNameIsTooLong", why));
    CHECK(!player::valid_name("Bad_Name", why));
    CHECK(!player::valid_name("Caf\xc3\xa9", why));

    std::filesystem::remove_all(g_dir);
    printf(failed ? "player_test: %d failed\n" : "player_test: ok\n", failed);
    return failed != 0;
}
