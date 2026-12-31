// Round 77: "Save to des.ini" on the Display page. The save merges six keys with
// DesIniMerge (xbox/ui/des_ini.h). This host test checks the merge output and the
// round trip: values written by the save parse back to the same values.
// Build (CI): c++ -std=c++17 -g -O1 -fsanitize=address,undefined -Wall -Wextra -Werror -pedantic -I ROOT
#include <cstdio>
#include <map>
#include <string>

#include "xbox/ui/des_ini.h"

static int failures = 0;
static int checks = 0;

#define CHECK(cond, what)                                                   \
    do {                                                                    \
        ++checks;                                                           \
        if (cond) std::printf("  [PASS] %s\n", what);                       \
        else { ++failures; std::printf("  [FAIL] %s\n", what); }            \
    } while (0)

int main() {
    // The six Display keys the page writes (values as the save formats them).
    const std::map<std::string, std::string> display = {
        {"DES_COLOR", "vivid"}, {"DES_FRACTURED", "1"}, {"DES_AA", "fxaa"},
        {"DES_SHARPEN", "med"}, {"DES_GAMMA", "1.05"}, {"DES_HUD", "2"},
    };

    // 1) Existing file: BOM, CRLF, comment, unknown key, a non-Display key, and an old Display value.
    const std::string existing =
        "\xEF\xBB\xBF# my notes\r\nFOO=bar\r\nDES_RES=1440p\r\nDES_AA=off\r\n; keep\r\nDES_GAMMA=0.90\r\n";
    const std::string merged = xbox::ui::DesIniMerge(existing, display);
    CHECK(merged.find("# my notes") != std::string::npos && merged.find("; keep") != std::string::npos,
          "merge keeps comments");
    CHECK(merged.find("FOO=bar") != std::string::npos, "merge keeps unknown keys");
    CHECK(merged.find("DES_RES=1440p") != std::string::npos, "merge leaves non-Display keys untouched");
    CHECK(merged.find("\xEF\xBB\xBF") == std::string::npos, "merge strips the BOM");
    CHECK(merged.find("DES_AA=fxaa") != std::string::npos && merged.find("DES_AA=off") == std::string::npos,
          "merge updates DES_AA in place");
    CHECK(merged.find("DES_GAMMA=1.05") != std::string::npos && merged.find("DES_GAMMA=0.90") == std::string::npos,
          "merge updates DES_GAMMA to two decimals");

    // 2) Round trip: parse what was written and compare each key.
    const auto back = xbox::ui::DesIniValues(merged);
    bool roundTrip = true;
    for (const auto& kv : display) {
        auto it = back.find(kv.first);
        if (it == back.end() || it->second != kv.second) roundTrip = false;
    }
    CHECK(roundTrip, "round trip: the six Display values parse back unchanged");
    CHECK(back.count("DES_RES") && back.at("DES_RES") == "1440p", "round trip keeps DES_RES");

    // 3) Second save with the same values is a no-op (idempotent).
    CHECK(xbox::ui::DesIniMerge(merged, display) == merged, "saving the same values twice changes nothing");

    // 4) Empty or absent file: the save creates only the six keys.
    const std::string fresh = xbox::ui::DesIniMerge("", display);
    CHECK(xbox::ui::DesIniValues(fresh).size() == display.size(), "a new file gets exactly the six Display keys");

    std::printf("\nDes display save results: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
