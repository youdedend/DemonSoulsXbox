// test_hdd1_cache_stamp.cpp -- Round 75: the /dev_hdd1/cache stamp is deterministic, and it changes exactly when an
// input of the cache changes (a mod added, removed, resized or re-timed; the language stamp; the game).
//
//   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I <repo> xbox/tests/test_hdd1_cache_stamp.cpp -o t && ./t
#include "xbox/hdd1_cache_stamp.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

using xbox::hdd1::BuildHdd1CacheStamp;
using xbox::hdd1::Hdd1CacheStampMatches;
using xbox::hdd1::ModFileEntry;

static int g_fail = 0;
#define CHECK(cond, ...)                                  \
    do {                                                  \
        if (cond) {                                       \
            std::printf("  PASS  ");                      \
        } else {                                          \
            std::printf("  FAIL  ");                      \
            ++g_fail;                                     \
        }                                                 \
        std::printf(__VA_ARGS__);                         \
        std::printf("\n");                                \
    } while (0)

static std::vector<ModFileEntry> base_mods() {
    return {
        {"MODS\\Textures\\hero.dds", 4096, 130000000000000000ull},
        {"DATA.BIN", 1234567, 130000000000000001ull},
        {"sub/Deep\\cfg.ini", 88, 130000000000000002ull},
    };
}

static std::string stamp(std::vector<ModFileEntry> m, bool langSet = true, std::string lang = "ar=1|pad=xbox\n",
                         std::string game = "E:\\Games\\DS\\disc.iso") {
    return BuildHdd1CacheStamp(langSet, lang, std::move(m), game);
}

int main() {
    std::printf("-- determinism and canonical form\n");
    std::string const a = stamp(base_mods());
    CHECK(a == stamp(base_mods()), "the same inputs give the same stamp, every call");
    std::vector<ModFileEntry> rev = base_mods();
    std::reverse(rev.begin(), rev.end());
    CHECK(a == stamp(rev), "the order of the mod list does not matter (sorted canonically)");
    std::vector<ModFileEntry> cased = base_mods();
    cased[0].rel = "mods/textures/HERO.dds";   // same file, other separators and case
    cased[2].rel = "SUB\\DEEP\\CFG.INI";
    cased[1].rel = "\\data.bin";               // leading separator is dropped
    CHECK(a == stamp(cased), "path separators, case and a leading separator canonicalise to the same stamp");
    CHECK(stamp({}).find("mods=empty\n") != std::string::npos, "no mods: the stamp says mods=empty");
    CHECK(stamp({}, false).find("lang=none\n") != std::string::npos, "DES_LANG_DIR unset: the stamp says lang=none");
    CHECK(stamp({}, true, "\r\n").find("lang=\n") != std::string::npos,
          "a set DES_LANG_DIR with an empty PACK_STAMP is lang= (not lang=none)");
    std::string const ln = stamp({}, true, "x\r\n");
    CHECK(ln.find("lang=x\n") != std::string::npos, "a trailing CRLF in PACK_STAMP.txt is not part of the stamp");
    std::string const nl = stamp({}, true, "a", "game\nlang=zz");
    CHECK(nl.find("\nlang=zz") == std::string::npos, "a line break in the game id cannot inject a stamp line");

    std::printf("-- change detection (each change must give a different stamp)\n");
    CHECK(a != stamp(base_mods(), true, "ar=0|pad=xbox\n"), "a changed language stamp is detected");
    CHECK(a != stamp(base_mods(), false), "DES_LANG_DIR removed is detected");
    CHECK(a != stamp(base_mods(), true, "ar=1|pad=xbox\n", "F:\\Other\\disc.iso"), "a different game image is detected");
    {
        std::vector<ModFileEntry> m = base_mods();
        m.push_back({"new/extra.bin", 10, 1});
        CHECK(a != stamp(m), "a mod file added is detected");
    }
    {
        std::vector<ModFileEntry> m = base_mods();
        m.pop_back();
        CHECK(a != stamp(m), "a mod file removed is detected");
    }
    {
        std::vector<ModFileEntry> m = base_mods();
        m[1].size += 1;
        CHECK(a != stamp(m), "a mod file whose size changed is detected");
    }
    {
        std::vector<ModFileEntry> m = base_mods();
        m[0].mtime += 1;
        CHECK(a != stamp(m), "a mod file whose last-write time changed is detected");
    }
    {
        std::vector<ModFileEntry> m = base_mods();
        m[2].rel = "sub/Deep\\cfg2.ini";
        CHECK(a != stamp(m), "a mod file renamed is detected");
    }
    CHECK(stamp({}) != stamp({{"x.bin", 1, 1}}), "an empty mods folder and one file differ");

    std::printf("-- the comparison\n");
    CHECK(Hdd1CacheStampMatches(a, a), "the stamp matches itself");
    CHECK(Hdd1CacheStampMatches(a, a + "\r\n"), "trailing CRLF on the stored stamp still matches");
    CHECK(!Hdd1CacheStampMatches(a, ""), "a missing stamp file never matches");
    CHECK(!Hdd1CacheStampMatches(a, stamp(base_mods(), true, "ar=0|pad=xbox\n")), "a stale stamp never matches");
    CHECK(!Hdd1CacheStampMatches("", ""), "an empty expected stamp never matches (a failed build is not a valid cache)");
    CHECK(!Hdd1CacheStampMatches("", "\n"), "an empty expected stamp never matches, even against an empty file");

    std::printf("\nResults: %s (%d failure(s))\n", g_fail ? "FAIL" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
