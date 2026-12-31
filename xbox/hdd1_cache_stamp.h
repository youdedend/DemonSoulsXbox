// hdd1_cache_stamp.h -- Round 75: the key that decides whether <hdd1>\cache may be reused.
//
// The cache under /dev_hdd1/cache (index.dat, 00, 01, ...) is rebuilt from scratch when it is deleted, and that
// rebuild cost ~12 s on Series S. It is safe to keep only while every input it was built from is unchanged: the
// game image, the language overlay (DES_LANG_DIR, via its PACK_STAMP.txt) and the player's mods (DES_MODS_DIR, the
// relative path, size and last-write time of every file). This header holds the PURE part: canonical text and the
// comparison. It has no Windows headers, so the host tests build it on any machine. XboxShell.cpp does the file
// walk (AppContainer-legal FindFirstFileExFromAppW / FindNextFileW only) and fills in the entries.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace xbox::hdd1 {

// One file under DES_MODS_DIR. `rel` is relative to that folder. `mtime` is the FILETIME last-write value.
struct ModFileEntry {
    std::string rel;
    uint64_t size = 0;
    uint64_t mtime = 0;
};

// Strips trailing CR, LF, space and tab. Used on both sides of the comparison, so a stamp file saved with CRLF
// still matches.
inline std::string StampTrimEnd(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    return s;
}

// Canonical form of a relative path: '/' becomes '\', ASCII lower case (Windows file names are case-insensitive, so
// the same file never produces two different stamps), and no leading separator.
inline std::string StampCanonicalRel(std::string rel) {
    for (char& c : rel) {
        if (c == '/') c = '\\';
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    while (!rel.empty() && rel.front() == '\\') rel.erase(0, 1);
    return rel;
}

// Builds the canonical stamp text. Equal inputs always give equal text, and the order of `mods` does not matter.
//   langDirSet      DES_LANG_DIR is set and non-empty
//   langStampText   contents of <DES_LANG_DIR>\PACK_STAMP.txt ("" when unreadable)
//   mods            every file under DES_MODS_DIR (empty when unset, empty or without files)
//   gameId          the disc identity (the .iso path, or the game folder for a folder launch)
inline std::string BuildHdd1CacheStamp(bool langDirSet, std::string const& langStampText,
                                       std::vector<ModFileEntry> mods, std::string const& gameId) {
    std::string gid = gameId;
    for (char& c : gid) if (c == '\r' || c == '\n') c = ' ';
    std::string out = "ds-hdd1-cache v1\n";
    out += "game=" + StampTrimEnd(gid) + "\n";
    if (langDirSet) {
        std::string lang = StampTrimEnd(langStampText);
        for (char& c : lang) if (c == '\r' || c == '\n') c = ' ';
        out += "lang=" + lang + "\n";
    } else {
        out += "lang=none\n";
    }
    if (mods.empty()) {
        out += "mods=empty\n";
        return out;
    }
    std::vector<std::string> lines;
    lines.reserve(mods.size());
    for (ModFileEntry const& m : mods) {
        lines.push_back(StampCanonicalRel(m.rel) + "|" + std::to_string(m.size) + "|" + std::to_string(m.mtime));
    }
    std::sort(lines.begin(), lines.end());
    out += "mods=" + std::to_string(lines.size()) + "\n";
    for (std::string const& l : lines) {
        out += l;
        out += "\n";
    }
    return out;
}

// True only when the stored stamp is exactly the expected one (trailing line ends ignored). An empty expected stamp
// never matches, so a failed build cannot be mistaken for a valid cache.
inline bool Hdd1CacheStampMatches(std::string const& expected, std::string const& existing) {
    std::string const e = StampTrimEnd(expected);
    if (e.empty()) return false;
    return e == StampTrimEnd(existing);
}

} // namespace xbox::hdd1
