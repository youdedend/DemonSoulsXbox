// des.ini (LocalState\des.ini): real, runtime-wired engine settings and KEY=VALUE merge rules.
// Platform-free so the rules can be tested on any host (xbox/ui/tests).
//
// Every field listed here is verified consumed by rsx_d3d12_backend.c, rsx_hud.c,
// cellSail.c, cellPad.c, XboxShell.cpp, or project/ds_modmenu.cpp. Dead or
// unimplemented placeholders (such as an unwired gamma slider) are deliberately
// excluded so every option in Settings has a real, measurable effect.
//
// Read at launch by XboxShell::apply_ini (every key becomes an environment
// variable before the guest starts). Written atomically whenever an engine
// option changes or when leaving Settings:
//   - a key changed in Settings is replaced in place; every other line (comments,
//     blank lines, keys this build does not expose in UI) is kept byte for byte;
//   - changed keys that were not in the file are appended;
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
    std::string note;          // shown in the inspector card for the focused row
    bool live;                 // wired and consumed by this build (always true)
    std::vector<DesOption> options;
};

inline const std::vector<DesField>& DesFields() {
    static const std::vector<DesField> fields = [] {
        std::vector<DesField> f;
        f.push_back({"DES_RES", "Internal Resolution", "1080p",
            "Internal D3D12 render scale. Auto keeps native 720p (1.0x). 1080p (1.5x), 1440p (2.0x) and 4K (3.0x) upscale 3D rendering cleanly.", true,
            {{"auto", "Auto (720p Native)"}, {"720p", "720p (1.0x)"}, {"1080p", "1080p (1.5x)"},
             {"1440p", "1440p (2.0x)"}, {"4k", "4K (3.0x)"}}});
        f.push_back({"DES_60FPS", "Frame Rate Target", "1",
            "30 FPS matches original PS3 pacing. 60 FPS enables adaptive real-time 60 Hz timestep scaling.", true,
            {{"0", "30 FPS (Original)"}, {"1", "60 FPS (Adaptive)"}}});
        f.push_back({"DES_VSYNC", "Vertical Sync", "1",
            "Synchronizes frame presentation with your display refresh without tearing.", true,
            {{"1", "ON"}, {"0", "OFF (Low Latency)"}}});
        f.push_back({"TEX_DEPTH", "Shadow Quality", "1",
            "ON renders full 2048px PCF soft shadow maps. OFF disables shadow maps for extra GPU headroom.", true,
            {{"1", "ON (2048px PCF)"}, {"0", "OFF (Performance)"}}});
        f.push_back({"DES_ANISO", "Anisotropic Filtering", "auto",
            "Sharpens ground and wall textures at oblique viewing angles on mipmapped surfaces.", true,
            {{"auto", "Auto"}, {"1", "1x"}, {"4", "4x"}, {"8", "8x"}, {"16", "16x"}}});
        f.push_back({"DES_AA", "Anti-Aliasing", "off",
            "FXAA smooths jagged edges in a fast single post-process pass before the HUD. Off costs zero GPU time. Applies at next launch.", true,
            {{"off", "Off (Default)"}, {"fxaa", "FXAA"}}});
        f.push_back({"DES_SHARPEN", "Sharpening (CAS)", "off",
            "AMD-style contrast-adaptive sharpening on the final frame: crisper edges with no halos. Off costs zero GPU time. Applies at next launch.", true,
            {{"off", "Off (Default)"}, {"low", "Low"}, {"med", "Medium"}, {"high", "High"}}});
        f.push_back({"DES_GAMMA", "Brightness / Gamma", "1.00",
            "Gamma on the final frame: above 1.00 brightens, below 1.00 darkens. 1.00 is the original image and costs zero GPU time. Applies at next launch.", true,
            {{"0.80", "0.80 (Darker)"}, {"0.85", "0.85"}, {"0.90", "0.90"}, {"0.95", "0.95"},
             {"1.00", "1.00 (Original)"}, {"1.05", "1.05"}, {"1.10", "1.10"}, {"1.15", "1.15"},
             {"1.20", "1.20"}, {"1.25", "1.25"}, {"1.30", "1.30"}, {"1.35", "1.35"}, {"1.40", "1.40 (Brighter)"}}});
        f.push_back({"DES_COLOR", "Color & Tone", "off",
            "Colour grade on the final frame. Subtle and Vivid add vibrance that protects reds and fire; Remake Grade adds a gentle contrast curve and a faint cool-shadow / warm-highlight tint. Applies at next launch.", true,
            {{"off", "Original PS3 (Default)"}, {"subtle", "Subtle Vibrance"}, {"vivid", "Vivid"}, {"remake", "Remake Grade"},
             {"noir", "Noir (Monochrome)"}, {"sepia", "Sepia"}, {"dark", "Dark (Desaturated)"}, {"autumn", "Autumn"}}});
        f.push_back({"DES_RENDER_THREAD", "Multi-Core Render Thread", "1",
            "Pipelines D3D12 command recording onto a dedicated CPU core for smoother frame pacing in dense areas.", true,
            {{"1", "ON (Pipelined)"}, {"0", "OFF (Synchronous)"}}});
        f.push_back({"DES_OCCLUSION", "ZPASS Occlusion Culling", "1",
            "Hardware depth-pass visibility queries so occluded geometry and lights skip redundant rendering.", true,
            {{"1", "ON (Hardware ZPASS)"}, {"0", "OFF"}}});
        f.push_back({"DES_TEXPACK", "HD Texture Packs", "1",
            "Loads custom <hash16>.dds replacements (BC1-BC7, RGBA8) from textures\\ on USB or LocalState. An empty folder has zero cost.", true,
            {{"1", "ON (LocalState\\textures)"}, {"0", "OFF"}}});
        f.push_back({"DES_TEXPACK_MB", "Texture Pack VRAM Cap", "1024",
            "VRAM budget reserved for HD texture replacements. Keep at 1024 MB or lower on Xbox Series S (5 GiB limit).", true,
            {{"512", "512 MB"}, {"1024", "1024 MB (Default)"}, {"1536", "1536 MB"}, {"2048", "2048 MB"}}});
        f.push_back({"PS3_NO_SAIL", "Intro & FMV Cutscenes", "1",
            "Skip bypasses pre-rendered SAIL video streams for instant title entry. Enable plays FMV movies.", true,
            {{"1", "Skip (Fast Boot)"}, {"0", "Enable"}}});
        f.push_back({"DES_HUD", "Performance Telemetry HUD", "1",
            "Controls the in-game top-left overlay: OFF for clean immersion, FPS Only for minimal counter, or Full Telemetry.", true,
            {{"0", "OFF"}, {"1", "FPS Pill Only"}, {"2", "Full Telemetry"}}});
        f.push_back({"DES_MODMENU", "In-Game Mod Menu", "1",
            "Hold SELECT + L3 in-game to open the Liquid Glass Mod Menu (World Tendency, Teleport, Items, Enemy Spawn, Cheats). Applies at next launch.", true,
            {{"0", "OFF"}, {"1", "ON (SELECT + L3)"}}});
        /* Round 64: four Gameplay & QoL settings, already consumed (project/launcher, project/ds_modmenu.cpp,
         * ps3recomp/libs/video/rsx_tex_pack.c). Appended after DES_MODMENU so rows 0..15 keep their indices. */
        f.push_back({"DES_OMNIROLL", "Omnidirectional Roll", "0",
            "Locked-on rolls follow the left stick in every direction instead of the four PS3 directions. Applies at next launch.", true,
            {{"0", "OFF (PS3 4-Way)"}, {"1", "ON (360-Deg Free Roll)"}}});
        f.push_back({"DES_EASY", "Easy Mode (Half Damage)", "0",
            "Halves the damage the player takes from enemy hits. Applies at next launch.", true,
            {{"0", "OFF (Original)"}, {"1", "ON (50% Damage)"}}});
        f.push_back({"DES_MANA_REGEN", "Passive Mana Regen", "0",
            "Gradually regenerates MP over time (3 MP per second of game time). Applies at next launch.", true,
            {{"0", "OFF (Original)"}, {"1", "ON (3 MP / sec)"}}});
        f.push_back({"LD_TEX_PAD", "Controller Button Icons", "auto",
            "Picks the button icon set. Auto follows the connected controller; Xbox or PlayStation force one set. Needs the matching icon files. Applies at next launch.", true,
            {{"auto", "Auto (Xbox)"}, {"xbox", "Xbox (A/B/X/Y)"}, {"ps3", "PlayStation (PS3)"}}});
        f.push_back({"DES_FRACTURED", "Fractured Mode (Mirror)", "0",
            "Mirrors the picture left to right and flips the stick directions to match: the left stick X is inverted and the right stick X is toggled. Applies at next launch.", true,
            {{"0", "OFF (Original)"}, {"1", "ON (Mirrored)"}}});
        /* Round 68: game language. Appended after DES_FRACTURED's neighbours so rows 0..20 keep their indices. */
        f.push_back({"PS3_LANG", "Game Language (EU Disc / System)", "auto",
            "Language the game asks for at boot. Arabic (Built-In) builds the built-in Arabic overlay automatically into LocalState. It works on loose folders and on .iso files and never touches the game files. EU discs include Spanish, French, German and Italian text, selected natively here. Auto keeps the disc default. Applies at next launch.", true,
            {{"auto", "Auto (System)"}, {"en", "English"}, {"ar", "Arabic (Built-In)"}, {"es", "Spanish"}, {"fr", "French"}, {"de", "German"}, {"it", "Italian"}, {"ja", "Japanese"}}});
        /* Round 67: mirrored-camera mode. Appended last so rows 0..20 keep their indices. */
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
