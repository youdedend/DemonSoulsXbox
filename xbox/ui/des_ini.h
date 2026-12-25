// des.ini (LocalState\des.ini): the settings table and the KEY=VALUE merge rules.
// Platform-free so the rules can be tested on any host (xbox/ui/tests).
//
// Read at launch by XboxShell::apply_ini (every key becomes an environment
// variable before the guest starts). Written from the Options > Game settings
// page on B, through the atomic writer. Rules:
//   - a key the page changed is replaced in place; every other line (comments,
//     blank lines, keys this build does not know) is kept byte for byte;
//   - changed keys that were not in the file are appended, in table order;
//   - the file is ANSI (ASCII here), no BOM, LF line endings, KEY=VALUE per line.
#pragma once

#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace xbox {
namespace ui {

struct DesOption {
    std::string value;   // written to des.ini
    std::string label;   // shown on the settings row
};

struct DesField {
    std::string key;           // des.ini key
    std::string label;         // settings row label
    std::string defaultValue;  // value when the key is absent: today's behaviour
    std::string note;          // shown for the focused row
    bool live;                 // read by this build (true) or stored for the next build
    std::vector<DesOption> options;
};

inline const std::vector<DesField>& DesFields() {
    static const std::vector<DesField> fields = [] {
        std::vector<DesField> f;
        f.push_back({"TEX_DEPTH", "Shadows", "1",
            "Shadow map resolution. ON is the 2048px PCF shadow map; OFF is faster.", true,
            {{"1", "ON (2048px PCF)"}, {"0", "OFF (Faster)"}}});
        f.push_back({"DES_60FPS", "Frame Rate", "0",
            "30 FPS is the original pacing. 60 FPS is experimental.", false,
            {{"0", "30 FPS (Original)"}, {"1", "60 FPS (Experimental)"}}});
        f.push_back({"DES_RES", "Resolution", "auto",
            "Internal render resolution. Auto keeps native 720p (1.0x). 1080p, 1440p and 4K render larger internally and downscale to the output. Off-screen targets and shadow maps keep their size.", true,
            {{"auto", "Auto (today)"}, {"720p", "720p"}, {"1080p", "1080p"},
             {"1440p", "1440p"}, {"4k", "4K"}}});
        f.push_back({"DES_VSYNC", "VSync", "1",
            "Wait for the display refresh before presenting.", false,
            {{"1", "ON"}, {"0", "OFF"}}});
        f.push_back({"DES_ANISO", "Anisotropic Filtering", "auto",
            "Texture filtering quality at oblique angles. Auto keeps today's choice.", false,
            {{"auto", "Auto"}, {"1", "1x"}, {"4", "4x"}, {"8", "8x"}, {"16", "16x"}}});
        DesField gamma{"DES_GAMMA", "Brightness / Gamma", "1.00",
            "Not applied in this build yet: needs a final shader pass. 0.80 darker to 1.40 brighter.", false, {}};
        for (int i = 0; i <= 12; i++) {
            char buf[16];
            std::snprintf(buf, sizeof buf, "%.2f", 0.80 + 0.05 * i);
            gamma.options.push_back({buf, buf});
        }
        f.push_back(gamma);
        f.push_back({"DES_HUD", "Performance HUD", "2",
            "OFF hides it. FPS Only shows the frame rate. Full Debug (the default) shows the timing breakdown.", false,
            {{"0", "OFF"}, {"1", "FPS Only"}, {"2", "Full Debug"}}});
        f.push_back({"PS3_NO_SAIL", "Cutscenes", "1",
            "Skip plays the game without its movies. Enable plays them.", true,
            {{"1", "Skip (Default)"}, {"0", "Enable"}}});
        f.push_back({"DES_TEXPACK", "HD Texture Packs", "1",
            "Loads custom <hash16>.dds replacements (BC1, BC2, BC3, BC7, RGBA8) from LocalState\\textures\\. An empty folder costs nothing.", true,
            {{"1", "ON (LocalState\\textures)"}, {"0", "OFF"}}});
        f.push_back({"DES_TEXPACK_MB", "Texture Pack VRAM Cap", "1024",
            "VRAM budget for HD texture replacements. Textures past the cap use the game's own. Keep 1024 MB or lower on Series S (5 GiB limit).", true,
            {{"512", "512 MB"}, {"1024", "1024 MB (Default)"}, {"1536", "1536 MB"}, {"2048", "2048 MB"}}});
        f.push_back({"DES_MODMENU", "In-Game Mod Menu", "0",
            "OFF by default. ON: SELECT + L3 in-game opens the mod menu (World Tendency, Teleport, Items, Spawn, Cheats). Applies at next launch.", true,
            {{"0", "OFF"}, {"1", "ON (SELECT + L3)"}}});
        f.push_back({"DES_AA", "Anti-Aliasing", "off",
            "FXAA smooths edges in one post pass on the game frame, before the HUD. OFF (the default) costs nothing. Applies at next launch.", true,
            {{"off", "Off (Default)"}, {"fxaa", "FXAA"}}});
        return f;
    }();
    return fields;
}

inline std::string DesTrim(std::string s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) b--;
    return s.substr(a, b - a);
}

// The key of a KEY=VALUE line, or "" for blank lines, comments and other lines.
inline std::string DesLineKey(std::string const& line) {
    const std::string t = DesTrim(line);
    if (t.empty() || t[0] == '#' || t[0] == ';') return "";
    const size_t eq = t.find('=');
    if (eq == std::string::npos) return "";
    return DesTrim(t.substr(0, eq));
}

// Every KEY=VALUE pair in the text (last occurrence wins). Keys are not
// validated here; the page only reads the keys it knows.
inline std::map<std::string, std::string> DesIniValues(std::string const& text) {
    std::map<std::string, std::string> out;
    size_t at = 0;
    while (at <= text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(at, end - at);
        const std::string key = DesLineKey(line);
        if (!key.empty()) {
            const std::string t = DesTrim(line);
            out[key] = DesTrim(t.substr(t.find('=') + 1));
        }
        at = end + 1;
    }
    return out;
}

// The file after applying `updates`. Unchanged lines are kept as they were.
inline std::string DesIniMerge(std::string const& text, std::map<std::string, std::string> const& updates) {
    std::string body = text;
    if (body.size() >= 3 && (unsigned char)body[0] == 0xEF && (unsigned char)body[1] == 0xBB &&
        (unsigned char)body[2] == 0xBF)
        body.erase(0, 3);   // a phone editor may have added a BOM; the file is written without one
    std::string out;
    std::set<std::string> written;
    size_t at = 0;
    while (at < body.size()) {
        size_t end = body.find('\n', at);
        if (end == std::string::npos) end = body.size();
        std::string line = body.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string key = DesLineKey(line);
        auto it = updates.find(key);
        if (!key.empty() && it != updates.end()) {
            out += key + "=" + it->second + "\n";
            written.insert(key);
        } else {
            out += line + "\n";
        }
        at = end + 1;
    }
    for (auto const& kv : updates)
        if (!written.count(kv.first)) out += kv.first + "=" + kv.second + "\n";
    return out;
}

// Index of `value` among the field's options, or -1 if it is not one of them.
inline int DesOptionIndex(DesField const& f, std::string const& value) {
    for (size_t i = 0; i < f.options.size(); i++)
        if (f.options[i].value == value) return (int)i;
    return -1;
}

inline std::string DesOptionLabel(DesField const& f, std::string const& value) {
    const int i = DesOptionIndex(f, value);
    return i >= 0 ? f.options[(size_t)i].label : value;
}

} // namespace ui
} // namespace xbox
