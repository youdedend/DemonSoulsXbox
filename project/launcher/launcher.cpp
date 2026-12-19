// DemonsSoulsLauncher.exe -- one window for the play options of the Demon's Souls PC port.
//
// It keeps the choices in launcher.ini next to PLAY.bat, sets the environment variables PLAY.bat
// reads (DES_FPS, DES_GAME, DES_RES_SCALE, ...) and runs PLAY.bat with them. PLAY.bat keeps the
// frame-rate recipe, the logs, the recording and the cache clean-up, so the window and PLAY.bat on
// its own always start the game the same way. DES_LAUNCHER=1 tells PLAY.bat not to wait for a key
// at the end; a crash is reported here instead, with an offer to run REPORT.bat.
//
//   DemonsSoulsLauncher.exe          the window
//   DemonsSoulsLauncher.exe --play   starts the game with the saved settings (for a desktop shortcut)
//
// Plain Win32 + GDI+ (for the game's own ICON0.PNG banner), nothing to install. Built with the game
// (project/launcher/CMakeLists.txt) and copied next to PLAY.bat.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <objidl.h>
#include <winsock2.h>   // after windows.h is fine: WIN32_LEAN_AND_MEAN keeps the old winsock.h out
#include <iphlpapi.h>   // GetAdaptersAddresses: this PC's addresses for Co-op: Host
#pragma comment(lib, "iphlpapi.lib")
#include <algorithm>
namespace Gdiplus { using std::min; using std::max; }   // gdiplus.h wants the min/max macros
#include <gdiplus.h>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "../ds_upnp.h"   // the router's public address for Co-op: Host (the game itself opens the ports)
#include "../ds_joincode.h"   // that address as four words (the join code); the game turns a code back itself

using std::wstring;

// ---------------------------------------------------------------------------------------------
// Paths, settings
// ---------------------------------------------------------------------------------------------
static wstring g_root;   // the folder with PLAY.bat
static wstring g_ini;

static bool exists(const wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
static wstring at(const wchar_t* rel) { return g_root + L"\\" + rel; }
static wstring widen(const std::string& s);   // UTF-8 -> UTF-16, below
static std::string g_update_notice;          // a newer release the check at start found (status line)

// Next to PLAY.bat (where the build copies it), or still in the build tree (port\build_opt\launcher).
static bool find_root() {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof buf / sizeof *buf));
    if (!n || n >= sizeof buf / sizeof *buf) return false;
    wstring d(buf, n);
    for (int up = 0; up < 4; ++up) {
        size_t s = d.find_last_of(L'\\');
        if (s == wstring::npos) return false;
        d.resize(s);
        if (exists(d + L"\\PLAY.bat")) { g_root = d; return true; }
    }
    return false;
}

enum { FPS_AUTO, FPS_30, FPS_50, FPS_60, FPS_UNLIMITED, FPS_CUSTOM };
// Game choices: the folder each plays (Boss rush: PLAY.bat makes game_bossrush from game, so game must be there)
static const wchar_t* const GAME_DIRS[] = {L"game", L"game_remaster", L"game_mod", L"game"};
enum { GAME_BOSS_RUSH = 3, GAME_COUNT = 4 };
enum { COOP_OFF, COOP_HOST, COOP_JOIN };

// The internal resolutions in quarter steps (fix 108: 1.25x = 1600x900, 1.5x = 1920x1080).
static const int RES_Q[] = {4, 5, 6, 8, 12, 16};
static const wchar_t* const RES_ENV[] = {nullptr, L"1.25", L"1.5", L"2", L"3", L"4"};
static int res_index(int q) { int b = 0; for (int i = 0; i < 6; i++) if (RES_Q[i] <= q) b = i; return b; }

struct Settings {
    int fps = FPS_AUTO, custom = 72;
    int res = 0;              // RES_Q index: DES_RES_SCALE 1, 1.25, 1.5, 2, 3, 4
    bool shadow = false;      // LD_RES_SCALE_SHADOW
    int game = 0;             // GAME_DIRS
    bool fullscreen = false, movies = true, god = false, record = true, dump = false;
    bool easy = false;        // DES_EASY: Easy mode, the player takes half the damage from hits (F7, NOTES fix 164)
    bool by_letter = false, pin = true;
    bool no_rebuild = false;  // DES_NO_REBUILD: after an update, play the build there is
    bool skip_intro = false;  // DES_SKIP_INTRO: straight to PRESS START
    bool omniroll = false;    // DES_OMNIROLL: locked-on rolls follow the stick (the OmniRoll mod, NOTES fix 165)
    bool mana = false;        // DES_MANA_REGEN: the player gets MP back over time (QoL Fixes)
    bool power_save = false;  // DES_POWER_SAVE: laptops; PLAY.bat makes it SPU_DISPQ_WAIT=1 (an idle thread sleeps)
    bool vrr = false;         // DES_VRR: a G-Sync / FreeSync screen (vsync off may tear, 60 fps vsync off)
    int br_souls = 2;         // DES_BR_SOULS: boss rush souls multiplier (BR_SOULS_CHOICES); 2x unless chosen
    bool gpu_warm = false;    // LD_GPU_WARM=2: GPU power smoothing (NOTES fix 203); other levels by hand
    int coop = COOP_OFF;      // DES_COOP: COOP_OFF, COOP_HOST, COOP_JOIN (docs/COOP.md); never with Boss rush
    wstring coop_join;        // DES_COOP_JOIN: the host's join code or address, kept for the next session
    wstring lang = L"en";     // language: a translations\translations.py choice id (NOTES fix 162)
    wstring extra;            // NAME=value NAME=value ...
    int pic[8] = {0, 0, 2, 1, 0, 0, 0, 0};   // PICS: each picture option's choice (its def)
};
static Settings g_set;

// The picture options (Advanced page, "Picture"): the same variables and values as the Mac launcher's Graphics
// page (libs/video/rsx_post_fx.h reads them on Windows and Linux, rsx_metal_backend.m on the Mac). One dropdown
// each; vals[i] is what the game gets, nullptr = unset (off, or the game's own). A colour LUT file (PS3_LUT=) and
// a gamma override (PS3_DISPLAY_GAMMA=) go in Extra settings.
struct PicOpt {
    const wchar_t* ini; const wchar_t* label; const wchar_t* env;
    const wchar_t* names[6]; const wchar_t* vals[6]; int n, def; const wchar_t* tip;
};
static const PicOpt PICS[8] = {
    {L"pic_aa", L"Anti-aliasing", L"PS3_AA", {L"Off", L"FXAA", L"SMAA"}, {nullptr, L"fxaa", L"smaa"}, 3, 0,
     L"Smooths jagged edges after the frame is drawn. FXAA: cheapest, a little softer (Sharpen goes well with it). "
     L"SMAA: sharper on text and fine detail, a little more GPU work."},
    {L"pic_sharpen", L"Sharpen", L"PS3_SHARPEN", {L"Off", L"Light", L"Medium", L"Strong", L"Maximum"},
     {nullptr, L"0.25", L"0.50", L"0.75", L"1.00"}, 5, 0,
     L"Contrast-adaptive sharpening (AMD FidelityFX CAS): crisper detail without bright halos."},
    {L"pic_vibrance", L"Vibrance", L"PS3_VIBRANCE", {L"Much less", L"Less", L"Off", L"More", L"Much more"},
     {L"-0.50", L"-0.25", nullptr, L"0.25", L"0.50"}, 5, 2,
     L"More (or less) colour, mostly in dull colours, so skin and sky do not blow out."},
    {L"pic_contrast", L"Contrast", L"PS3_CONTRAST", {L"Lower", L"Off", L"Higher", L"Much higher"},
     {L"0.90", nullptr, L"1.10", L"1.20"}, 4, 1, L"Contrast around mid-grey."},
    {L"pic_grade", L"Colour grade", L"PS3_LUT_PRESET", {L"Off", L"Warm", L"Cool", L"Film", L"Vivid"},
     {nullptr, L"warm", L"cool", L"film", L"vivid"}, 5, 0,
     L"A built-in colour grade. Your own ReShade-style LUT (a 1024x32 PNG): PS3_LUT=C:\\path\\lut.png in Extra "
     L"settings, with this Off."},
    {L"pic_vignette", L"Vignette", L"PS3_VIGNETTE", {L"Off", L"Light", L"Medium", L"Strong"},
     {nullptr, L"0.25", L"0.50", L"0.75"}, 4, 0, L"Darker corners."},
    {L"pic_grain", L"Film grain", L"PS3_GRAIN", {L"Off", L"Light", L"Medium", L"Strong"},
     {nullptr, L"0.25", L"0.50", L"0.75"}, 4, 0, L"Moving film grain."},
    {L"pic_aniso", L"Texture filtering", L"PS3_ANISO", {L"The game's", L"2x", L"4x", L"8x", L"16x"},
     {nullptr, L"2", L"4", L"8", L"16"}, 5, 0,
     L"Anisotropic filtering: sharper textures on floors and walls seen at a slant. The game's = what it asks for "
     L"(up to 16x on some textures). Higher costs a little GPU time."},
};
static const int BR_SOULS_CHOICES[] = {1, 2, 3, 5, 10};
enum { BR_SOULS_N = (int)(sizeof BR_SOULS_CHOICES / sizeof *BR_SOULS_CHOICES) };

// Key bindings (NOTES fix 103): launcher.ini [controls] <action>=<KEY>[+<KEY>] (no line = the default, empty =
// unbound). The game gets the ones that differ from the defaults as PAD_KEYS (libs/input/cellPad.c s_kb: the same
// action names, defaults and key names); tools\kbm_icons.py draws the button icons from them before Play.
struct Action { const wchar_t* name; const wchar_t* label; const wchar_t* def; };
static const Action ACTIONS[] = {
    {L"move_forward", L"Move forward", L"W"}, {L"move_back", L"Move back", L"S"},
    {L"move_left", L"Move left", L"A"}, {L"move_right", L"Move right", L"D"},
    {L"camera_up", L"Camera up", L"I"}, {L"camera_down", L"Camera down", L"K"},
    {L"camera_left", L"Camera left", L"J"}, {L"camera_right", L"Camera right", L"L"},
    {L"attack", L"Attack (R1)", L"LMB"}, {L"strong_attack", L"Strong attack (R2)", L"SHIFT"},
    {L"block", L"Block (L1)", L"RMB"}, {L"parry", L"Parry (L2)", L"CTRL"},
    {L"roll", L"Roll / back (Circle)", L"SPACE"}, {L"interact", L"Interact (Cross)", L"E"},
    {L"two_hand", L"Two-hand (Triangle)", L"F"}, {L"use_item", L"Use item (Square)", L"R"},
    {L"lock_on", L"Lock on (R3)", L"TAB+MMB"}, {L"l3", L"L3", L"C"},
    {L"dpad_up", L"D-pad up", L"UP"}, {L"dpad_down", L"D-pad down", L"DOWN"},
    {L"dpad_left", L"D-pad left", L"LEFT"}, {L"dpad_right", L"D-pad right", L"RIGHT"},
    {L"start", L"Start (menu)", L"ENTER"}, {L"select", L"Select", L"BACK"},
};
enum { N_ACTIONS = (int)(sizeof ACTIONS / sizeof *ACTIONS) };
static wstring g_keys[N_ACTIONS][2];   // key names; "" = none

static void split_keys(const wstring& v, wstring out[2]) {
    out[0].clear(); out[1].clear();
    size_t plus = v.find(L'+');
    out[0] = v.substr(0, plus);
    if (plus != wstring::npos) out[1] = v.substr(plus + 1);
    if (out[0].empty()) { out[0] = out[1]; out[1].clear(); }
}
static wstring join_keys(const wstring k[2]) {
    if (k[0].empty()) return k[1];
    return k[1].empty() ? k[0] : k[0] + L"+" + k[1];
}
static void load_keys() {
    for (int a = 0; a < N_ACTIONS; ++a) {
        wchar_t buf[64];
        GetPrivateProfileStringW(L"controls", ACTIONS[a].name, L"\x7f", buf, 64, g_ini.c_str());
        split_keys(wcscmp(buf, L"\x7f") ? wstring(buf) : wstring(ACTIONS[a].def), g_keys[a]);
        for (wstring& k : g_keys[a])   // F7 is the Easy mode key now (fix 164): an action set to it before loses it
            if (k == L"F7") k.clear();
        if (g_keys[a][0].empty()) { g_keys[a][0] = g_keys[a][1]; g_keys[a][1].clear(); }
    }
}
static void save_keys() {
    for (int a = 0; a < N_ACTIONS; ++a)
        WritePrivateProfileStringW(L"controls", ACTIONS[a].name, join_keys(g_keys[a]).c_str(), g_ini.c_str());
}
static wstring pad_keys_env() {   // the actions that differ from the defaults
    wstring e;
    for (int a = 0; a < N_ACTIONS; ++a) {
        wstring v = join_keys(g_keys[a]);
        if (v != ACTIONS[a].def) e += wstring(ACTIONS[a].name) + L"=" + v + L";";
    }
    if (!e.empty()) e.pop_back();
    return e;
}

static int ini_int(const wchar_t* k, int def) { return (int)GetPrivateProfileIntW(L"launcher", k, def, g_ini.c_str()); }
static void ini_put(const wchar_t* k, const wstring& v) { WritePrivateProfileStringW(L"launcher", k, v.c_str(), g_ini.c_str()); }
static void ini_put(const wchar_t* k, int v) { ini_put(k, std::to_wstring(v)); }

// Removes an LD_GPU_WARM=2 token from the extra settings and ticks the GPU power smoothing box instead.
// Any other value (0, 1, 3, 4, junk) stays where it is: typed by hand, it still wins over the box.
static void take_extra_gpu_warm(Settings& s) {
    const wstring& t = s.extra;
    size_t i = 0;
    while (i < t.size()) {
        while (i < t.size() && iswspace(t[i])) ++i;
        size_t j = i;
        while (j < t.size() && !iswspace(t[j])) ++j;
        if (j > i) {
            wstring tok = t.substr(i, j - i);
            static const wchar_t K[] = L"LD_GPU_WARM=";
            const size_t kn = wcslen(K);
            if (tok.size() == kn + 1 && _wcsnicmp(tok.c_str(), K, kn) == 0 && tok[kn] == L'2') {
                s.gpu_warm = true;
                size_t a = i, b = j;
                while (b < t.size() && iswspace(t[b])) ++b;               // the space after it
                if (b == t.size()) while (a > 0 && iswspace(t[a - 1])) --a;   // last token: the space before it
                s.extra = t.substr(0, a) + t.substr(b);
                return;
            }
        }
        i = j;
    }
}

static void load_settings() {
    Settings& s = g_set;
    s.fps = std::clamp(ini_int(L"fps", s.fps), 0, (int)FPS_CUSTOM);
    s.custom = ini_int(L"custom_fps", s.custom);
    // res_q (quarters); older launchers wrote only res_scale (1-4)
    s.res = res_index(ini_int(L"res_q", 4 * std::clamp(ini_int(L"res_scale", 1), 1, 4)));
    s.shadow = ini_int(L"shadow_scale", s.shadow) != 0;
    s.game = std::clamp(ini_int(L"game", s.game), 0, GAME_COUNT - 1);
    s.fullscreen = ini_int(L"fullscreen", s.fullscreen) != 0;
    s.movies = ini_int(L"movies", s.movies) != 0;
    s.god = ini_int(L"god_mode", s.god) != 0;
    s.easy = ini_int(L"easy_mode", s.easy) != 0;
    s.record = ini_int(L"record", s.record) != 0;
    s.dump = ini_int(L"dump_textures", s.dump) != 0;
    s.by_letter = ini_int(L"keys_by_letter", s.by_letter) != 0;
    s.pin = ini_int(L"pin_cores", s.pin) != 0;
    s.no_rebuild = ini_int(L"no_rebuild", s.no_rebuild) != 0;
    s.skip_intro = ini_int(L"skip_intro", s.skip_intro) != 0;
    s.omniroll = ini_int(L"omniroll", s.omniroll) != 0;
    s.mana = ini_int(L"mana_regen", s.mana) != 0;
    s.power_save = ini_int(L"power_save", s.power_save) != 0;
    s.vrr = ini_int(L"vrr", s.vrr) != 0;
    s.br_souls = std::clamp(ini_int(L"boss_rush_souls", s.br_souls), 1, 100);
    s.coop = std::clamp(ini_int(L"coop", s.coop), (int)COOP_OFF, (int)COOP_JOIN);
    wchar_t buf[2048];
    GetPrivateProfileStringW(L"launcher", L"coop_join", L"", buf, 256, g_ini.c_str());
    s.coop_join = buf;
    GetPrivateProfileStringW(L"launcher", L"extra", L"", buf, 2048, g_ini.c_str());
    s.extra = buf;
    int warm = ini_int(L"gpu_smoothing", -1);
    if (warm < 0) take_extra_gpu_warm(s);   // no line yet: LD_GPU_WARM=2 typed in Extra settings (fix 203) ticks it
    else s.gpu_warm = warm != 0;
    GetPrivateProfileStringW(L"launcher", L"language", L"en", buf, 2048, g_ini.c_str());
    s.lang = buf[0] ? buf : L"en";
    for (int i = 0; i < 8; i++) {   // the picture options: their value, back to the dropdown's choice
        const PicOpt& p = PICS[i];
        GetPrivateProfileStringW(L"launcher", p.ini, L"", buf, 64, g_ini.c_str());
        s.pic[i] = p.def;
        if (buf[0])
            for (int k = 0; k < p.n; k++)
                if (!_wcsicmp(buf, p.vals[k] ? p.vals[k] : L"off")) s.pic[i] = k;
    }
    load_keys();
}

static void save_settings() {
    const Settings& s = g_set;
    ini_put(L"fps", s.fps);
    ini_put(L"custom_fps", s.custom);
    ini_put(L"res_q", RES_Q[s.res]);
    ini_put(L"res_scale", RES_Q[s.res] / 4);   // older launchers: the whole part
    ini_put(L"shadow_scale", s.shadow);
    ini_put(L"game", s.game);
    ini_put(L"fullscreen", s.fullscreen);
    ini_put(L"movies", s.movies);
    ini_put(L"god_mode", s.god);
    ini_put(L"easy_mode", s.easy);
    ini_put(L"record", s.record);
    ini_put(L"dump_textures", s.dump);
    ini_put(L"keys_by_letter", s.by_letter);
    ini_put(L"pin_cores", s.pin);
    for (int i = 0; i < 8; i++) {
        const PicOpt& p = PICS[i];
        const int k = std::clamp(s.pic[i], 0, p.n - 1);
        WritePrivateProfileStringW(L"launcher", p.ini, p.vals[k] ? p.vals[k] : L"off", g_ini.c_str());
    }
    ini_put(L"no_rebuild", s.no_rebuild);
    ini_put(L"skip_intro", s.skip_intro);
    ini_put(L"omniroll", s.omniroll);
    ini_put(L"mana_regen", s.mana);
    ini_put(L"power_save", s.power_save);
    ini_put(L"vrr", s.vrr);
    ini_put(L"boss_rush_souls", s.br_souls);
    ini_put(L"gpu_smoothing", s.gpu_warm);
    ini_put(L"coop", s.coop);
    ini_put(L"coop_join", s.coop_join);
    ini_put(L"extra", s.extra);
    ini_put(L"language", s.lang);
    save_keys();
}

static wstring game_dir(int g) { return g_root + L"\\" + GAME_DIRS[g]; }   // what DES_GAME names (boss rush: game)
static bool game_present(int g) { return exists(g_root + L"\\" + GAME_DIRS[g] + L"\\PS3_GAME\\USRDIR\\EBOOT.elf"); }
static wstring exe_path() { return at(L"port\\build_opt\\DemonsSoulsRecomp.exe"); }
static wstring pending_marker() { return at(L"update_pending.txt"); }

// SETUP.bat installed the game in another folder (setup.py choose_folder: its first line, UTF-8) and this
// folder is the copy it came from: start the launcher there with this one's arguments. True: it was started.
static bool follow_move() {
    if (exists(exe_path())) return false;   // built here after all: this folder is the one in use
    HANDLE f = CreateFileW(at(L"MOVED_TO.txt").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    char v[1024] = {};
    DWORD n = 0;
    ReadFile(f, v, sizeof v - 1, &n, nullptr);
    CloseHandle(f);
    std::string line(v, n);
    if (line.size() >= 3 && (unsigned char)line[0] == 0xEF && (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF)
        line.erase(0, 3);
    line = line.substr(0, line.find_first_of("\r\n"));
    while (!line.empty() && (line.back() == ' ' || line.back() == '\\')) line.pop_back();
    if (line.empty()) return false;
    wstring dir = widen(line), exe = dir + L"\\DemonsSoulsLauncher.exe";
    if (!exists(exe) || !_wcsicmp(dir.c_str(), g_root.c_str())) return false;
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    wstring args;
    for (int i = 1; i < argc; ++i) args += (i > 1 ? L" \"" : L"\"") + wstring(argv[i]) + L"\"";
    LocalFree(argv);
    return (INT_PTR)ShellExecuteW(nullptr, L"open", exe.c_str(), args.empty() ? nullptr : args.c_str(), dir.c_str(),
                                  SW_SHOWNORMAL) > 32;
}

// The refresh rate of the main screen (PLAY.bat asks Windows the same thing).
static int refresh_hz() {
    DEVMODEW dm{};
    dm.dmSize = sizeof dm;
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
        return (int)dm.dmDisplayFrequency;
    return 60;
}

// "NAME=value NAME=value": the extra settings box. Names are letters, digits and _.
static bool parse_extra(const wstring& text, std::vector<std::pair<wstring, wstring>>* out, wstring* bad) {
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && iswspace(text[i])) ++i;
        if (i >= text.size()) break;
        size_t j = i;
        while (j < text.size() && !iswspace(text[j])) ++j;
        wstring tok = text.substr(i, j - i);
        i = j;
        size_t eq = tok.find(L'=');
        bool ok = eq != wstring::npos && eq > 0;
        for (size_t k = 0; ok && k < eq; ++k)
            ok = iswalnum(tok[k]) || tok[k] == L'_';
        if (!ok) { if (bad) *bad = tok; return false; }
        if (out) out->emplace_back(tok.substr(0, eq), tok.substr(eq + 1));
    }
    return true;
}

// A language choice's "env" from translations.py list, e.g. PS3_LANG=fr (NOTES fix 162).
using LangEnv = std::vector<std::pair<wstring, wstring>>;

// The environment PLAY.bat gets: the launcher's own (left unchanged, so nothing from one run stays
// set for the next or reaches REPORT.bat / the update) with the choices on top.
struct EnvBlock {
    struct Less {   // Windows sorts and matches names case-insensitively
        bool operator()(const wstring& a, const wstring& b) const { return _wcsicmp(a.c_str(), b.c_str()) < 0; }
    };
    std::map<wstring, wstring, Less> vars;
    std::vector<wstring> hidden;   // the "=C:=C:\..." entries, kept as they are
    EnvBlock() {
        wchar_t* e = GetEnvironmentStringsW();
        for (const wchar_t* p = e; p && *p; p += wcslen(p) + 1) {
            const wchar_t* eq = wcschr(p + 1, L'=');
            if (*p == L'=' || !eq) hidden.emplace_back(p);
            else vars[wstring(p, eq)] = eq + 1;
        }
        if (e) FreeEnvironmentStringsW(e);
    }
    void set(const wchar_t* k, const wchar_t* v) { if (v) vars[k] = v; else vars.erase(k); }   // v == null: unset
    wstring block() const {
        wstring b;
        for (auto& h : hidden) { b += h; b += L'\0'; }
        for (auto& kv : vars) { b += kv.first; b += L'='; b += kv.second; b += L'\0'; }
        b += L'\0';
        return b;
    }
};

// The same variables the README's "set X=..." lines use. Every one is set
// or cleared, so a variable left over in this Windows session does not change what the window says.
static wstring game_env(const Settings& s, const LangEnv* lang) {
    EnvBlock eb;
    auto env = [&](const wchar_t* k, const wchar_t* v) { eb.set(k, v); };
    auto envif = [&](const wchar_t* k, bool on, const wchar_t* v) { eb.set(k, on ? v : nullptr); };
    static const wchar_t* const fps[] = {nullptr, L"30", L"50", L"60", L"unlimited"};
    wstring custom = std::to_wstring(s.custom);
    env(L"DES_FPS", s.fps == FPS_CUSTOM ? custom.c_str() : fps[s.fps]);
    env(L"LD_RES_SCALE", nullptr);                 // it would win over DES_RES_SCALE
    env(L"DES_RES_SCALE", RES_ENV[s.res]);
    envif(L"LD_RES_SCALE_SHADOW", s.res > 0 && s.shadow, L"1");
    env(L"DES_GAME", s.game == GAME_BOSS_RUSH ? nullptr : GAME_DIRS[s.game]);
    envif(L"DES_BOSS_RUSH", s.game == GAME_BOSS_RUSH, L"1");
    wstring souls = std::to_wstring(s.br_souls);
    envif(L"DES_BR_SOULS", s.game == GAME_BOSS_RUSH && s.br_souls > 1, souls.c_str());
    envif(L"DES_FULLSCREEN", s.fullscreen, L"1");
    envif(L"DES_MOVIES", !s.movies, L"0");
    envif(L"DES_GOD", s.god, L"1");
    envif(L"DES_EASY", s.easy, L"1");
    envif(L"DES_RECORD", !s.record, L"0");
    envif(L"LD_TEX_DUMP", s.dump, L"1");
    envif(L"PAD_KEYS_BY_LETTER", s.by_letter, L"1");
    wstring keys = pad_keys_env();
    env(L"PAD_KEYS", keys.empty() ? nullptr : keys.c_str());
    envif(L"DES_AFFINITY", !s.pin, L"0");
    for (int i = 0; i < 8; i++) env(PICS[i].env, PICS[i].vals[std::clamp(s.pic[i], 0, PICS[i].n - 1)]);
    envif(L"DES_NO_REBUILD", s.no_rebuild, L"1");
    envif(L"DES_SKIP_INTRO", s.skip_intro, L"1");
    envif(L"DES_OMNIROLL", s.omniroll, L"1");
    envif(L"DES_MANA_REGEN", s.mana, L"1");
    envif(L"DES_POWER_SAVE", s.power_save, L"1");
    envif(L"DES_VRR", s.vrr, L"1");
    envif(L"LD_GPU_WARM", s.gpu_warm, L"2");
    // Co-op plays game_coop, made from game\ (PLAY.bat), so it cannot go with Boss rush's game_bossrush:
    // the window greys it out there, and it is left unset here too.
    const int coop = s.game == GAME_BOSS_RUSH ? COOP_OFF : s.coop;
    env(L"DES_COOP", coop == COOP_HOST ? L"host" : coop == COOP_JOIN ? L"join" : nullptr);
    envif(L"DES_COOP_JOIN", coop == COOP_JOIN && !s.coop_join.empty(), s.coop_join.c_str());
    env(L"PS3_LANG", nullptr);   // English unless the language choice says otherwise (fix 162)
    if (lang)
        for (auto& kv : *lang) env(kv.first.c_str(), kv.second.c_str());   // before the extra settings: those win
    std::vector<std::pair<wstring, wstring>> extra;
    parse_extra(s.extra, &extra, nullptr);
    for (auto& kv : extra)
        env(kv.first.c_str(), kv.second.c_str());
    env(L"DES_LAUNCHER", L"1");
    return eb.block();
}

// ---------------------------------------------------------------------------------------------
// Running things
// ---------------------------------------------------------------------------------------------
static wstring comspec() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"ComSpec", buf, MAX_PATH);
    return (n && n < MAX_PATH) ? wstring(buf, n) : wstring(L"C:\\Windows\\System32\\cmd.exe");
}

// cmd /c on a .bat; hidden, or in a console window of its own. env: a block from game_env, or null
// for the launcher's own environment.
static HANDLE run_cmd(const wstring& what, bool console, const wstring* env = nullptr) {
    wstring cs = comspec();
    wstring cmd = L"\"" + cs + L"\" /d /c \"" + what + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    DWORD flags = (console ? CREATE_NEW_CONSOLE : CREATE_NO_WINDOW) | CREATE_UNICODE_ENVIRONMENT;
    // cmd cannot start in a network folder (\\server\share, GitHub #45): it warns and falls back to C:\Windows.
    // The bats find their own folder from %~dp0 (and pushd it there), so start them in the system folder instead.
    wchar_t sys[MAX_PATH];
    const wchar_t* cwd = g_root.c_str();
    if (g_root.rfind(L"\\\\", 0) == 0 && GetSystemDirectoryW(sys, MAX_PATH)) cwd = sys;
    if (!CreateProcessW(cs.c_str(), cmd.data(), nullptr, nullptr, FALSE, flags, env ? (void*)env->c_str() : nullptr,
                        cwd, &si, &pi))
        return nullptr;
    CloseHandle(pi.hThread);
    return pi.hProcess;
}
static wstring q(const wstring& p) { return L"\"" + p + L"\""; }

static void open_folder(const wstring& p, bool create) {
    if (create) CreateDirectoryW(p.c_str(), nullptr);
    if (!exists(p)) {
        MessageBoxW(GetActiveWindow(), (L"There is nothing here yet:\n" + p).c_str(), L"Demon's Souls", MB_ICONINFORMATION);
        return;
    }
    ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

static bool have_venv() { return exists(at(L".venv\\Scripts\\python.exe")); }

static void run_report(HWND w) {
    if (!have_venv()) {
        MessageBoxW(w, L"REPORT.bat needs the Python environment SETUP.bat makes. Run SETUP.bat first.",
                    L"Report a problem", MB_ICONWARNING);
        return;
    }
    if (HANDLE h = run_cmd(q(at(L"REPORT.bat")), true)) CloseHandle(h);
}

static void show_crash(HWND w, DWORD code) {
    wchar_t msg[768];
    swprintf(msg, 768,
             L"Demon's Souls stopped with an error (exit code %ld).\n\n"
             L"The log of this run is in logs\\last_run_err.txt.\n\n"
             L"Make a report now? It packs the log and the frame-timing recording into a zip for a "
             L"GitHub issue (REPORT.bat).", (long)code);
    if (MessageBoxW(w, msg, L"Demon's Souls", MB_ICONWARNING | MB_YESNO) == IDYES)
        run_report(w);
}

// Checks before a start; false = a message was shown.
static bool can_play(HWND w, const Settings& s) {
    if (!exists(exe_path())) {
        if (follow_move()) {   // SETUP.bat moved the install: its launcher is open now
            if (w) PostMessageW(w, WM_CLOSE, 0, 0);
            return false;
        }
        if (MessageBoxW(w, L"DemonsSoulsRecomp.exe is not built yet (port\\build_opt).\n\n"
                           L"SETUP.bat builds it from your disc image. Run SETUP.bat now?",
                        L"Demon's Souls", MB_ICONWARNING | MB_YESNO) == IDYES)
            if (HANDLE h = run_cmd(q(at(L"SETUP.bat")), true)) CloseHandle(h);
        return false;
    }
    if (!game_present(s.game)) {
        static const wchar_t* const how[] = {
            L"The game files are not in the game folder. Run SETUP.bat.",
            L"The PC Remaster mod is not installed (game_remaster). See \"Optional: PC Remaster mod\" in README.md.",
            L"No models imported yet (game_mod). See models\\README.txt.",
            L"The game files are not in the game folder. Run SETUP.bat."};
        MessageBoxW(w, how[s.game], L"Demon's Souls", MB_ICONWARNING);
        return false;
    }
    if (s.fps == FPS_CUSTOM && (s.custom < 31 || s.custom > 240)) {
        MessageBoxW(w, L"A custom frame rate is a whole number from 31 to 240.", L"Demon's Souls", MB_ICONWARNING);
        return false;
    }
    if (s.coop == COOP_JOIN && s.game != GAME_BOSS_RUSH) {
        // one join code or address: PLAY.bat hands it to the game as it is and the game turns a code into the
        // address (its words may be split by spaces, dashes or dots); a list (a host with several networks) is not
        if (s.coop_join.empty() || s.coop_join.find_first_of(L",;") != wstring::npos) {
            MessageBoxW(w, s.coop_join.empty()
                               ? L"Co-op: Join needs the host's join code (or address). The host's launcher shows it (Co-op: Host)."
                               : L"Co-op: type one join code or address in the Join box, e.g. amber-tiger-lake-moon or "
                                 L"192.168.1.20 (no commas).",
                        L"Demon's Souls", MB_ICONWARNING);
            return false;
        }
        char u[1024], ip[64];
        if (WideCharToMultiByte(CP_UTF8, 0, s.coop_join.c_str(), -1, u, sizeof u, nullptr, nullptr) > 0 &&
            ds_joincode_decode(u, ip, sizeof ip) == -1) {
            MessageBoxW(w, L"That join code has a word that isn't one of the code words: check the spelling.",
                        L"Demon's Souls", MB_ICONWARNING);
            return false;
        }
    }
    wstring bad;
    if (!parse_extra(s.extra, nullptr, &bad)) {
        MessageBoxW(w, (L"Extra settings are NAME=value pairs separated by spaces; this one is not:\n\n" + bad).c_str(),
                    L"Demon's Souls", MB_ICONWARNING);
        return false;
    }
    return true;
}

static HANDLE start_game(const Settings& s, const LangEnv* lang) {
    // The keyboard / mouse button icons follow the bindings (fix 103): kbm_icons.py --if-stale draws them again when
    // they or its art changed (a few seconds), else returns at once. No Python environment: the icons stay as they are.
    wstring py = at(L".venv\\Scripts\\python.exe"), tool = at(L"tools\\kbm_icons.py");
    if (exists(py) && exists(tool) && exists(at(L"game\\PS3_GAME\\USRDIR"))) {
        if (HANDLE h = run_cmd(q(py) + L" " + q(tool) + L" --if-stale", false)) {
            WaitForSingleObject(h, 60000);
            CloseHandle(h);
        }
    }
    wstring env = game_env(s, lang);
    return run_cmd(q(at(L"PLAY.bat")), false, &env);
}

// ---------------------------------------------------------------------------------------------
// The window
// ---------------------------------------------------------------------------------------------
enum {
    ID_PLAY = IDOK, ID_FPS = 100, ID_CUSTOM, ID_FPS_HINT, ID_RES, ID_SHADOW, ID_GAME0, ID_GAME1, ID_GAME2, ID_GAME3,
    ID_FULLSCREEN, ID_MOVIES, ID_GOD, ID_RECORD, ID_DUMP, ID_LETTER, ID_PIN, ID_NOREBUILD, ID_SKIPINTRO, ID_VRR, ID_EXTRA,
    ID_UPDATE, ID_REPORT, ID_CONTROLS, ID_FOLDERS, ID_STATUS, ID_BRSOULS, ID_GPUWARM, ID_LANG, ID_EASY, ID_OMNIROLL, ID_QOL, ID_MANA, ID_ADV, ID_WMIN, ID_WCLOSE, ID_BRSOULS_LBL,
    ID_POWERSAVE,
    ID_COOP, ID_COOP_LBL, ID_COOP_JOIN, ID_COOP_ADDR, ID_COOP_HINT, ID_COOP_NETLBL, ID_COOP_NET, ID_COOP_NETNOTE,
    ID_COOP_LANLBL, ID_COOP_COPY,
    ID_PIC0 = 600, ID_PIC_LBL0 = 620,   // the picture options (PICS): 8 dropdowns, 8 labels
    ID_F_SAVES = 200, ID_F_LOGS, ID_F_PERF, ID_F_REPLACE, ID_F_DUMP, ID_F_CAPTURES, ID_F_MODELS, ID_F_ROOT,
};
static const UINT WM_GAME_DONE = WM_APP + 1, WM_UPDATE_CHECKED = WM_APP + 2;
static const UINT WM_LANG_LIST = WM_APP + 3, WM_LANG_LINE = WM_APP + 4, WM_LANG_DONE = WM_APP + 5;   // fix 162
static const UINT WM_NET_FOUND = WM_APP + 6;   // Co-op: Host: the router's public address (net_thread)

static HWND g_wnd, g_tip;
static HFONT g_font, g_font_big, g_font_title;
// The Nexus look: near-black, parchment text, gold rules. Checkboxes and buttons are owner-drawn (draw_button); a
// checkbox's state is its GWLP_USERDATA. Section titles, the header and the QoL Fixes panel are painted in
// WM_PAINT from what create_controls() records.
namespace nx {
const COLORREF BG = RGB(13, 11, 9), PANEL = RGB(20, 16, 10), FIELD = RGB(23, 18, 12), GOLD = RGB(201, 165, 90),
               RULE = RGB(74, 60, 35), PANEL_EDGE = RGB(107, 85, 48), BOX = RGB(156, 127, 69),
               TEXT = RGB(214, 199, 163), BRIGHT = RGB(236, 224, 191), MUTED = RGB(133, 116, 84),
               PLATE_TEXT = RGB(187, 168, 120), PRESSED = RGB(32, 25, 15), HEADER = RGB(18, 14, 10);
}
static HBRUSH g_br_bg, g_br_panel, g_br_field;
static HFONT g_font_serif, g_font_play;
static std::set<int> g_checkboxes;     // owner-drawn checkboxes
static std::set<int> g_ring_ids;       // the ones inside the QoL Fixes panel (drawn on its colour)
struct Section { const wchar_t* text; int x, y, w; bool adv; };
static std::vector<Section> g_sections;   // gold-ruled section titles (logical px)
static RECT g_rings;                      // the QoL Fixes panel (logical px)
static int g_layout_h = 560;              // the client height create_controls() needs (logical px)
static int g_game_last;                   // the Game choice before the current one
static bool g_adv;                        // the Advanced page is showing (instead of the main one)
static std::set<int> g_links;             // footer links: owner-drawn text buttons
static std::vector<int> g_page_main, g_page_adv;   // the controls of each page (shown / hidden by show_page)
static Gdiplus::Bitmap* g_banner;
static int g_dpi = 96, g_hz = 60;
static HANDLE g_game;
static bool g_loading;
static bool g_lang_busy;          // Play is getting the language ready (translations.py list / apply, fix 162)
static wstring g_lang_line;       // its last progress line, for the status line
static wstring g_lang_note;       // why the Language list has English only (no Python, ...)

static int S(int v) { return MulDiv(v, g_dpi, 96); }
static HWND item(int id) { return GetDlgItem(g_wnd, id); }
static bool checked(int id) {
    if (g_checkboxes.count(id)) return GetWindowLongPtrW(item(id), GWLP_USERDATA) != 0;
    return SendMessageW(item(id), BM_GETCHECK, 0, 0) == BST_CHECKED;
}
static void check(int id, bool on) {
    if (g_checkboxes.count(id)) {
        SetWindowLongPtrW(item(id), GWLP_USERDATA, on ? 1 : 0);
        InvalidateRect(item(id), nullptr, TRUE);
        return;
    }
    SendMessageW(item(id), BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
}
// Windows' dark control theme (Windows 10 1809+; older systems keep the light one): dropdowns and text fields.
static void dark_theme(HWND h) {
    typedef HRESULT(WINAPI * SetTheme)(HWND, LPCWSTR, LPCWSTR);
    static SetTheme set = (SetTheme)(void*)GetProcAddress(LoadLibraryW(L"uxtheme.dll"), "SetWindowTheme");
    if (set) set(h, L"DarkMode_CFD", nullptr);
}

static HWND add(const wchar_t* cls, const wchar_t* text, DWORD style, int id, int x, int y, int w, int h, const wchar_t* tip = nullptr) {
    const bool button = !wcscmp(cls, WC_BUTTONW), checkbox = button && (style & BS_TYPEMASK) == BS_AUTOCHECKBOX;
    if (button && ((style & BS_TYPEMASK) == BS_PUSHBUTTON || (style & BS_TYPEMASK) == BS_DEFPUSHBUTTON || checkbox))
        style = (style & ~BS_TYPEMASK) | BS_OWNERDRAW;   // drawn by draw_button()
    if (checkbox) g_checkboxes.insert(id);
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), g_wnd,
                             (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_font, FALSE);
    if (!wcscmp(cls, WC_COMBOBOXW) || !wcscmp(cls, WC_EDITW)) dark_theme(c);
    if (tip && g_tip) {
        TOOLINFOW ti{};
        ti.cbSize = sizeof ti;
        ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        ti.hwnd = g_wnd;
        ti.uId = (UINT_PTR)c;
        ti.lpszText = (LPWSTR)tip;
        SendMessageW(g_tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
    }
    return c;
}
static HWND label(const wchar_t* text, int x, int y, int w, int h = 20, int id = -1) {
    return add(L"STATIC", text, SS_LEFT, id, x, y, w, h);
}

static void fill(HDC dc, RECT r, COLORREF c) {
    HBRUSH b = CreateSolidBrush(c);
    FillRect(dc, &r, b);
    DeleteObject(b);
}
static void frame(HDC dc, RECT r, COLORREF c) {
    HBRUSH b = CreateSolidBrush(c);
    FrameRect(dc, &r, b);
    DeleteObject(b);
}
static RECT rect_px(int x, int y, int w, int h) { return RECT{S(x), S(y), S(x + w), S(y + h)}; }

// Game: a dropdown (Normal, PC Remaster, My models, Boss rush); a copy that is not there says so in its entry.
static const wchar_t* const GAME_LABELS[] = {L"Normal (your disc)", L"PC Remaster", L"My models", L"Boss rush"};
// What to do when a copy of the game is not there (the Game dropdown's status line; can_play says the same).
static const wchar_t* const GAME_MISSING[] = {
    L"The game files are not in the game folder. Run SETUP.bat.",
    L"The PC Remaster mod is not installed (game_remaster). See \"Optional: PC Remaster mod\" in README.md.",
    L"No models imported yet (game_mod). See models\\README.txt.",
    L"The game files are not in the game folder. Run SETUP.bat."};
static void sync_brsouls(int game) {   // Boss rush souls only shows with Boss rush, on the main page
    const int show = game == GAME_BOSS_RUSH && !g_adv ? SW_SHOW : SW_HIDE;
    ShowWindow(item(ID_BRSOULS), show);
    ShowWindow(item(ID_BRSOULS_LBL), show);
    EnableWindow(item(ID_BRSOULS), TRUE);
}
static int game_sel() {
    const int g = (int)SendMessageW(item(ID_GAME0), CB_GETCURSEL, 0, 0);
    return g >= 0 && g < GAME_COUNT ? g : 0;
}
static void fill_games(int sel) {
    HWND c = item(ID_GAME0);
    SendMessageW(c, CB_RESETCONTENT, 0, 0);
    for (int g = 0; g < GAME_COUNT; ++g) {
        wstring t = GAME_LABELS[g];
        if (!game_present(g)) t += L"  (not installed)";
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)t.c_str());
    }
    SendMessageW(c, CB_SETCURSEL, sel, 0);
    g_game_last = sel;
}

// Auto's frame rate on a screen of R Hz without G-Sync / FreeSync, as PLAY.bat's :auto_fps: 60 when R (or R + 1:
// 59.94 is reported as 59) is a multiple of 60; 50 on ~100 Hz; else the highest rate 45-75 that R (or else R + 1)
// is a whole multiple of (144 -> 72, 165 -> 55, 75 -> 75); 60 when there is none.
static int auto_fps(int R) {
    if (R % 60 == 0 || (R + 1) % 60 == 0) return 60;
    if (R >= 95 && R <= 105) return 50;
    for (int r : {R, R + 1}) {
        int best = 0;
        for (int k = 1; k <= 5; k++)
            if (r % k == 0 && r / k >= 45 && r / k <= 75 && r / k > best) best = r / k;
        if (best) return best;
    }
    return 60;
}
// How many refreshes each frame of N fps stays up on R Hz (0 = not a whole number), as PLAY.bat.
static int refreshes_per_frame(int R, int N) {
    return N <= 0 ? 0 : R % N == 0 ? R / N : (R + 1) % N == 0 ? (R + 1) / N : 0;
}

// The line under the frame rate: what the choice does on this screen.
static void update_fps_hint() {
    int sel = (int)SendMessageW(item(ID_FPS), CB_GETCURSEL, 0, 0);
    EnableWindow(item(ID_CUSTOM), sel == FPS_CUSTOM);
    const int R = g_hz;
    const bool hz100 = R >= 95 && R <= 105;
    const bool vrr = checked(ID_VRR);
    wchar_t t[256];
    switch (sel) {
    case FPS_AUTO: {
        if (vrr) { swprintf(t, 256, L"60 fps, vsync off: your G-Sync / FreeSync screen shows every frame when it is ready."); break; }
        const int N = auto_fps(R), K = refreshes_per_frame(R, N);
        if (K) swprintf(t, 256, L"%d fps on your %d Hz screen: every frame shown exactly %d refresh%s, perfectly even.", N, R,
                        K, K == 1 ? L"" : L"es");
        else swprintf(t, 256, L"60 fps. No even rate fits your %d Hz screen; with G-Sync / FreeSync tick the box below.", R);
        break;
    }
    case FPS_30: swprintf(t, 256, L"The game's original frame rate."); break;
    case FPS_50: swprintf(t, 256, L"Made for 100 Hz screens: every frame shown exactly 2 refreshes."); break;
    case FPS_60:
        if (vrr) swprintf(t, 256, L"Vsync off: smooth on your G-Sync / FreeSync screen.");
        else if (refreshes_per_frame(R, 60)) swprintf(t, 256, L"Smooth on 60, 120 and 240 Hz screens like yours (%d Hz).", R);
        else swprintf(t, 256, L"Uneven on your %d Hz screen (Auto picks %d there).", R, auto_fps(R));
        break;
    case FPS_UNLIMITED:
        swprintf(t, 256, vrr ? L"Up to 240 fps, no vsync; your G-Sync / FreeSync screen follows the frame rate."
                             : L"Up to 240 fps, no vsync. Game speed stays right; frames are not evenly paced.");
        break;
    default: {
        wchar_t b[16];
        GetWindowTextW(item(ID_CUSTOM), b, 16);
        int N = _wtoi(b);
        if (N < 31 || N > 240) { swprintf(t, 256, L"Type a whole number from 31 to 240."); break; }
        // as PLAY.bat: vsync when the refresh (or the next whole Hz up: 99.98 is reported as 99) is a multiple of N
        int K = (R % N == 0) ? R / N : ((R + 1) % N == 0 ? (R + 1) / N : 0);
        if (K >= 1) swprintf(t, 256, L"Vsync on: every frame shown %d of your screen's %d Hz refreshes, perfectly even.", K, R);
        else if (vrr) swprintf(t, 256, L"Vsync off: smooth on your G-Sync / FreeSync screen.");
        else swprintf(t, 256, L"Vsync off (%d Hz is not a multiple of %d): frames are not evenly paced.", R, N);
    }
    }
    SetWindowTextW(item(ID_FPS_HINT), t);
    // the hint lives in the Frame rate tooltip (the window has no room for a line of its own)
    static wstring tip;
    tip = wstring(L"How many frames a second the game runs at. The game runs at real speed at every choice.\n\n") + t;
    TOOLINFOW ti{};
    ti.cbSize = sizeof ti;
    ti.uFlags = TTF_IDISHWND;
    ti.hwnd = g_wnd;
    ti.uId = (UINT_PTR)item(ID_FPS);
    ti.lpszText = (LPWSTR)tip.c_str();
    SendMessageW(g_tip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
    // Custom: a box for the number beside a narrower dropdown (main page only)
    const bool custom = sel == FPS_CUSTOM;
    RECT r;
    GetWindowRect(item(ID_FPS), &r);
    MapWindowPoints(nullptr, g_wnd, (POINT*)&r, 2);
    SetWindowPos(item(ID_FPS), nullptr, 0, 0, S(custom ? 126 : 180), r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
    ShowWindow(item(ID_CUSTOM), custom && !g_adv ? SW_SHOW : SW_HIDE);
}

// ---------------------------------------------------------------------------------------------
// Co-op (docs/COOP.md): the main page's Co-op row
// ---------------------------------------------------------------------------------------------
// This PC's IPv4 addresses for the friend to type, as "a, b": adapters that are up, no loopback or 169.254 (no
// network there). Ones with a gateway (the home network) first; the rest after them (Tailscale / ZeroTier have no
// gateway, but so do Hyper-V / WSL switches, which nobody joins through).
static wstring local_addresses() {
    std::vector<unsigned char> buf(16 * 1024);
    ULONG len = (ULONG)buf.size(), r = ERROR_BUFFER_OVERFLOW;
    for (int tries = 0; tries < 3 && r == ERROR_BUFFER_OVERFLOW; ++tries) {
        buf.resize(len);
        r = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER |
                                 GAA_FLAG_INCLUDE_GATEWAYS, nullptr, (IP_ADAPTER_ADDRESSES*)buf.data(), &len);
    }
    if (r != NO_ERROR) return L"";
    std::vector<wstring> first, later;
    for (auto* a = (IP_ADAPTER_ADDRESSES*)buf.data(); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            const unsigned char* b = (const unsigned char*)&((sockaddr_in*)u->Address.lpSockaddr)->sin_addr;
            if (b[0] == 127 || (b[0] == 169 && b[1] == 254)) continue;
            wchar_t t[24];
            swprintf(t, 24, L"%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
            (a->FirstGatewayAddress ? first : later).push_back(t);
        }
    }
    first.insert(first.end(), later.begin(), later.end());
    wstring out;
    for (size_t i = 0; i < first.size(); ++i)
        if (std::find(first.begin(), first.begin() + (ptrdiff_t)i, first[i]) == first.begin() + (ptrdiff_t)i)
            out += (out.empty() ? L"" : L", ") + first[i];
    return out;
}

// The router's public address, for a friend over the internet. Asking the router takes up to a few seconds, so
// a thread asks and posts the answer back (WM_NET_FOUND); one question at a time, and the last answer stays on
// show while a new one is asked.
struct NetFound { bool ok; char ip[64]; };
static bool g_net_asking, g_net_known;
static NetFound g_net;
enum { NET_ASKING, NET_CODE, NET_NONE };
static int g_net_view = NET_ASKING;   // what the Internet line shows (show_net)
static int g_coop_x, g_coop_rw;       // the Co-op row's control column and its width (logical px, create_controls)

static DWORD WINAPI net_thread(void*) {
    NetFound* r = new NetFound{};
    r->ok = ds_upnp_external_ip(r->ip, sizeof r->ip, 0) == 1;
    if (!PostMessageW(g_wnd, WM_NET_FOUND, 0, (LPARAM)r)) delete r;   // the window closed meanwhile
    return 0;
}

// A tooltip's text, changed after the control was made (the tooltip keeps its own copy).
static void set_tip(int id, const wchar_t* text) {
    if (!g_tip) return;
    TOOLINFOW ti{};
    ti.cbSize = sizeof ti;
    ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    ti.hwnd = g_wnd;
    ti.uId = (UINT_PTR)item(id);
    ti.lpszText = (LPWSTR)text;
    SendMessageW(g_tip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
}

static wchar_t g_join_code[96];   // the code on show (the Copy button copies it)

// The Co-op choice that counts: Off with Boss rush (the two are separate copies of the game, PLAY.bat plays one or
// the other); the dropdown keeps its own choice for when the Game is set back.
static int coop_sel() {
    if (game_sel() == GAME_BOSS_RUSH) return COOP_OFF;
    return std::clamp((int)SendMessageW(item(ID_COOP), CB_GETCURSEL, 0, 0), (int)COOP_OFF, (int)COOP_JOIN);
}

// Which parts of the Co-op row show: the Join box or this PC's addresses right of the choice, and under it the hint
// or (Host) the Internet line. Nothing of it on the Advanced page (show_page calls this too).
static void sync_coop() {
    const bool page = !g_adv;
    EnableWindow(item(ID_COOP), game_sel() != GAME_BOSS_RUSH);
    const int sel = coop_sel();
    const bool host = sel == COOP_HOST;
    auto vis = [&](int id, bool on) { ShowWindow(item(id), page && on ? SW_SHOW : SW_HIDE); };
    vis(ID_COOP_JOIN, sel == COOP_JOIN);
    vis(ID_COOP_ADDR, host);
    vis(ID_COOP_LANLBL, host);
    vis(ID_COOP_HINT, !host);   // Host: the Internet line takes the hint's place
    vis(ID_COOP_NETLBL, host && g_net_view != NET_NONE);
    vis(ID_COOP_NET, host && g_net_view == NET_CODE);
    vis(ID_COOP_COPY, host && g_net_view == NET_CODE);
    vis(ID_COOP_NETNOTE, host && g_net_view != NET_CODE);
}

// The Internet line (Host). With a public address: "Join code:", the code in a read-only box to copy and a Copy
// button (the address itself in the tooltip). Without one, hosting over the internet cannot work from here: the
// line says to swap roles (the friend hosts, this PC joins).
static void show_net() {
    static const wchar_t* const tip_asking =
        L"Asking your router for its internet address. With it, this line shows your join code: a friend over "
        L"the internet picks Join and types it.";
    static const wchar_t* const tip_none =
        L"Your connection can't host over the internet. Ask your friend to host, then pick Join and type their "
        L"code.\n\nWhy: your router did not answer (UPnP off or not supported), or your provider shares one address "
        L"between many homes (CGNAT), or a second router is in front of yours. Other ways: forward TCP+UDP 36100 and "
        L"UDP 3658 to this PC on your router by hand, or both of you use Tailscale and the friend types your "
        L"Tailscale address (100.x.y.z).";
    static wchar_t tip_code[640];
    const int X = g_coop_x, RW = g_coop_rw;
    RECT r;
    GetWindowRect(item(ID_COOP_NETLBL), &r);
    MapWindowPoints(nullptr, g_wnd, (POINT*)&r, 2);
    const int top = r.top, h = r.bottom - r.top;
    auto place = [&](int id, int x, int w) {
        SetWindowPos(item(id), nullptr, S(x), top, S(w), h, SWP_NOZORDER | SWP_NOACTIVATE);
    };
    g_net_view = NET_ASKING;
    if (g_net_known) {
        g_net_view = NET_NONE;   // no router answered, CGNAT, double NAT, a private outside address
        if (g_net.ok && ds_upnp_classify(g_net.ip) == DS_UPNP_ADDR_PUBLIC) {
            char c[96];
            if (ds_joincode_encode(g_net.ip, c, sizeof c) == 1) MultiByteToWideChar(CP_UTF8, 0, c, -1, g_join_code, 96);
            else MultiByteToWideChar(CP_UTF8, 0, g_net.ip, -1, g_join_code, 96);   // not expected: the address
            wchar_t ip[64] = {};
            MultiByteToWideChar(CP_UTF8, 0, g_net.ip, -1, ip, 64);
            _snwprintf(tip_code, 639,
                       L"Your join code: a friend over the internet picks Join and types it (spaces instead of dashes "
                       L"are fine). It is your internet address, %ls, as four words. While the game runs it opens "
                       L"TCP+UDP 36100 and UDP 3658 on your router by itself (UPnP or NAT-PMP) and closes them when it "
                       L"ends. If the friend cannot connect: forward those ports to this PC by hand, or both of you use "
                       L"Tailscale.", ip);
            tip_code[639] = 0;
            g_net_view = NET_CODE;
        }
    }
    const bool code = g_net_view == NET_CODE, none = g_net_view == NET_NONE;
    SetWindowTextW(item(ID_COOP_NETLBL), code ? L"Join code:" : L"Internet:");
    place(ID_COOP_NETLBL, X, code ? 62 : 56);
    SetWindowTextW(item(ID_COOP_NET), code ? g_join_code : L"");
    place(ID_COOP_NET, X + 64, 220);
    SetWindowTextW(item(ID_COOP_COPY), L"Copy");
    InvalidateRect(item(ID_COOP_COPY), nullptr, TRUE);
    // the note: right after "Internet:" while asking; the whole line when hosting cannot work (the full message
    // is in its tooltip: the line has room for a short one only)
    if (none) place(ID_COOP_NETNOTE, X, RW);
    else place(ID_COOP_NETNOTE, X + 58, RW - 58);
    SetWindowTextW(item(ID_COOP_NETNOTE),
                   none ? L"Can't host over the internet: your friend hosts, you pick Join." : L"asking your router...");
    const wchar_t* tip = code ? tip_code : none ? tip_none : tip_asking;
    for (int id : {ID_COOP_NETLBL, ID_COOP_NET, ID_COOP_NETNOTE, ID_COOP_COPY}) set_tip(id, tip);
    sync_coop();
}

// The join code on the clipboard (the Copy button).
static void copy_join_code() {
    size_t n = wcslen(g_join_code);
    if (!n || !OpenClipboard(g_wnd)) return;
    EmptyClipboard();
    if (HGLOBAL m = GlobalAlloc(GMEM_MOVEABLE, (n + 1) * sizeof(wchar_t))) {
        memcpy(GlobalLock(m), g_join_code, (n + 1) * sizeof(wchar_t));
        GlobalUnlock(m);
        if (!SetClipboardData(CF_UNICODETEXT, m)) GlobalFree(m);
        else {
            SetWindowTextW(item(ID_COOP_COPY), L"Copied");
            InvalidateRect(item(ID_COOP_COPY), nullptr, TRUE);   // owner-drawn (draw_button)
        }
    }
    CloseClipboard();
}

static void ask_net() {
    if (g_net_asking) return;
    HANDLE t = CreateThread(nullptr, 0, net_thread, nullptr, 0, nullptr);
    if (!t) return;
    CloseHandle(t);
    g_net_asking = true;
}

// The Co-op row after a pick (Co-op or Game): its texts, and in Host mode this PC's addresses and the router asked
// again (a VPN or Wi-Fi may have come up since, or the router got a new address).
static void update_coop() {
    const bool br = game_sel() == GAME_BOSS_RUSH;
    const int sel = coop_sel();
    // one short line; the details are in the tooltips
    const wchar_t* hint = L"Play with a friend: host your world or join theirs.";
    if (br) hint = L"Not with Boss rush: pick Normal to play co-op.";
    else if (sel == COOP_JOIN) hint = L"Type the join code the host's launcher shows.";
    SetWindowTextW(item(ID_COOP_HINT), hint);
    if (sel == COOP_HOST) {
        wstring a = local_addresses();
        SetWindowTextW(item(ID_COOP_ADDR), a.empty() ? L"(no network found)" : a.c_str());
        show_net();   // calls sync_coop
        ask_net();
    } else sync_coop();
}

static void update_status() {
    wstring s;
    if (!exists(exe_path())) s = L"Not built yet: run SETUP.bat first.";
    else {
        bool no_avx2_build = exists(at(L"port\\build_opt\\no_avx2.txt"));
        bool cpu_avx2 = IsProcessorFeaturePresent(40 /* PF_AVX2_INSTRUCTIONS_AVAILABLE */) != 0;
        s = std::to_wstring(g_hz) + L" Hz screen  \u00b7  ";
        if (!no_avx2_build && !cpu_avx2) s += L"this build needs AVX2, which your CPU lacks: run BUILD.bat on this PC";
        else {
            s += no_avx2_build ? L"built without AVX2" : L"AVX2 build";
            s += game_present(0) ? L"  \u00b7  ready to play" : L"  \u00b7  game files missing: run SETUP.bat";
        }
    }
    {   // which release this folder has (VERSION: the release ZIP and update.py write it)
        HANDLE f = CreateFileW(at(L"VERSION").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            char v[64] = {};
            DWORD n = 0;
            ReadFile(f, v, sizeof v - 1, &n, nullptr);
            CloseHandle(f);
            std::string t(v, n);
            while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ')) t.pop_back();
            if (!t.empty() && t.size() < 40) s += L"  \u00b7  " + widen(t);
        }
    }
    if (!g_update_notice.empty() && exists(exe_path()))
        s = L"New version " + widen(g_update_notice) + L" is available: press Check for updates.";
    if (exists(pending_marker()) && !g_game) s = L"The last update did not finish building: press Check for updates.";
    if (!g_lang_note.empty()) s += (s.empty() ? L"" : L"  \u00b7  ") + g_lang_note;
    if (g_lang_busy) s = g_lang_line.empty() ? wstring(L"Getting the language ready...") : g_lang_line;
    if (g_game) s = L"Playing. The logos and the first load take about a minute.";
    SetWindowTextW(item(ID_STATUS), s.c_str());
}

static void read_controls() {
    Settings& s = g_set;
    s.fps = (int)SendMessageW(item(ID_FPS), CB_GETCURSEL, 0, 0);
    wchar_t b[2048];
    GetWindowTextW(item(ID_CUSTOM), b, 16);
    if (s.fps == FPS_CUSTOM || _wtoi(b) > 0) s.custom = _wtoi(b);   // empty while Custom: can_play says so
    s.res = std::clamp((int)SendMessageW(item(ID_RES), CB_GETCURSEL, 0, 0), 0, 5);
    s.shadow = checked(ID_SHADOW);
    s.game = game_sel();
    s.fullscreen = checked(ID_FULLSCREEN);
    s.movies = checked(ID_MOVIES);
    s.god = checked(ID_GOD);
    s.easy = checked(ID_EASY);
    s.record = checked(ID_RECORD);
    s.dump = checked(ID_DUMP);
    s.by_letter = checked(ID_LETTER);
    s.pin = checked(ID_PIN);
    for (int i = 0; i < 8; i++) {
        const int k = (int)SendMessageW(item(ID_PIC0 + i), CB_GETCURSEL, 0, 0);
        if (k >= 0 && k < PICS[i].n) s.pic[i] = k;
    }
    s.no_rebuild = checked(ID_NOREBUILD);
    s.skip_intro = checked(ID_SKIPINTRO);
    s.omniroll = checked(ID_OMNIROLL);
    s.mana = checked(ID_MANA);
    s.power_save = checked(ID_POWERSAVE);
    s.vrr = checked(ID_VRR);
    {
        int i = (int)SendMessageW(item(ID_BRSOULS), CB_GETCURSEL, 0, 0);
        if (i >= 0 && i < BR_SOULS_N) s.br_souls = BR_SOULS_CHOICES[i];
    }
    s.gpu_warm = checked(ID_GPUWARM);
    s.coop = std::clamp((int)SendMessageW(item(ID_COOP), CB_GETCURSEL, 0, 0), (int)COOP_OFF, (int)COOP_JOIN);
    GetWindowTextW(item(ID_COOP_JOIN), b, 256);
    s.coop_join = b;
    while (!s.coop_join.empty() && iswspace(s.coop_join.back())) s.coop_join.pop_back();   // pasted with a newline
    while (!s.coop_join.empty() && iswspace(s.coop_join.front())) s.coop_join.erase(0, 1);
    GetWindowTextW(item(ID_EXTRA), b, 2048);
    s.extra = b;
}

static void write_controls() {
    const Settings& s = g_set;
    g_loading = true;
    SendMessageW(item(ID_FPS), CB_SETCURSEL, s.fps, 0);
    SetWindowTextW(item(ID_CUSTOM), std::to_wstring(s.custom).c_str());
    SendMessageW(item(ID_RES), CB_SETCURSEL, s.res, 0);
    check(ID_SHADOW, s.shadow);
    EnableWindow(item(ID_SHADOW), s.res > 0);
    int game = game_present(s.game) ? s.game : 0;
    fill_games(game);
    check(ID_FULLSCREEN, s.fullscreen);
    check(ID_MOVIES, s.movies);
    check(ID_GOD, s.god);
    check(ID_EASY, s.easy);
    check(ID_RECORD, s.record);
    check(ID_DUMP, s.dump);
    check(ID_LETTER, s.by_letter);
    check(ID_PIN, s.pin);
    for (int i = 0; i < 8; i++) SendMessageW(item(ID_PIC0 + i), CB_SETCURSEL, std::clamp(s.pic[i], 0, PICS[i].n - 1), 0);
    check(ID_NOREBUILD, s.no_rebuild);
    check(ID_SKIPINTRO, s.skip_intro);
    check(ID_OMNIROLL, s.omniroll);
    check(ID_MANA, s.mana);
    check(ID_POWERSAVE, s.power_save);
    check(ID_VRR, s.vrr);
    {
        int sel = 0;
        for (int i = 0; i < BR_SOULS_N; ++i) if (BR_SOULS_CHOICES[i] <= s.br_souls) sel = i;
        SendMessageW(item(ID_BRSOULS), CB_SETCURSEL, sel, 0);
        sync_brsouls(game);
    }
    check(ID_GPUWARM, s.gpu_warm);
    SendMessageW(item(ID_COOP), CB_SETCURSEL, s.coop, 0);
    SetWindowTextW(item(ID_COOP_JOIN), s.coop_join.c_str());
    SetWindowTextW(item(ID_EXTRA), s.extra.c_str());
    g_loading = false;
    update_fps_hint();
    update_coop();
}

static DWORD WINAPI wait_game(void* h) {
    WaitForSingleObject((HANDLE)h, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess((HANDLE)h, &code);
    PostMessageW(g_wnd, WM_GAME_DONE, code, 0);
    return 0;
}

static void lang_then_play();   // below: the language first (fix 162), then play_with

static void play_with(const LangEnv& lang) {
    g_game = start_game(g_set, &lang);
    if (!g_game) {
        MessageBoxW(g_wnd, L"Could not start PLAY.bat.", L"Demon's Souls", MB_ICONERROR);
        return;
    }
    EnableWindow(item(ID_PLAY), FALSE);
    EnableWindow(item(ID_UPDATE), FALSE);
    SetWindowTextW(item(ID_PLAY), L"Playing...");
    update_status();
    if (HANDLE t = CreateThread(nullptr, 0, wait_game, g_game, 0, nullptr)) CloseHandle(t);
    ShowWindow(g_wnd, SW_MINIMIZE);
}

static void on_play() {
    if (g_game || g_lang_busy) return;
    read_controls();
    save_settings();
    if (!can_play(g_wnd, g_set)) return;
    lang_then_play();
}

// The update script deletes this after a good BUILD.bat; while it is there (and the game exe is not
// newer), "Check for updates" offers to build again instead of saying everything is up to date.

static bool build_pending() {
    WIN32_FILE_ATTRIBUTE_DATA m, e;
    if (!GetFileAttributesExW(pending_marker().c_str(), GetFileExInfoStandard, &m)) return false;
    if (GetFileAttributesExW(exe_path().c_str(), GetFileExInfoStandard, &e) &&
        CompareFileTime(&e.ftLastWriteTime, &m.ftLastWriteTime) > 0) {   // built by hand since
        DeleteFileW(pending_marker().c_str());
        return false;
    }
    return true;
}

// line: also called with each whole line as it comes (without the line end), for progress.
struct ReadPipe {
    HANDLE rd;
    std::string* out;
    void (*line)(const std::string&, void*) = nullptr;
    void* ctx = nullptr;
};
static DWORD WINAPI read_pipe(void* p) {
    ReadPipe* r = (ReadPipe*)p;
    char buf[4096];
    DWORD n;
    size_t done = 0;   // the lines up to here went to r->line
    while (ReadFile(r->rd, buf, sizeof buf, &n, nullptr) && n) {
        r->out->append(buf, n);
        for (size_t e; r->line && (e = r->out->find('\n', done)) != std::string::npos; done = e + 1) {
            std::string l = r->out->substr(done, e - done);
            if (!l.empty() && l.back() == '\r') l.pop_back();
            r->line(l, r->ctx);
        }
    }
    if (r->line && done < r->out->size()) r->line(r->out->substr(done), r->ctx);
    return 0;
}

// git <args> in the port folder, hidden; its output (stdout + stderr) in *out. False = no start,
// a timeout or a non-zero exit. git and its helpers (git-remote-https) run in a job, so a timeout
// ends all of them and the pipe they share closes. Runs on the update-check thread.
static bool git_run(const wstring& git, const wstring& args, std::string* out, DWORD timeout_ms) {
    out->clear();
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return false;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim{};
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job) SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof lim);
    // No prompt nobody could answer (terminal or Git Credential Manager window); give up on a
    // connection that stalls under 1 KB/s for 20 s.
    EnvBlock eb;
    eb.set(L"GIT_TERMINAL_PROMPT", L"0");
    eb.set(L"GCM_INTERACTIVE", L"never");
    eb.set(L"GIT_HTTP_LOW_SPEED_LIMIT", L"1000");
    eb.set(L"GIT_HTTP_LOW_SPEED_TIME", L"20");
    // A clone on a NAS / network share can belong to another account as git sees it ("dubious ownership",
    // GitHub #45): trust it for these commands only, as setup/patch_sync.py does for SETUP and BUILD.
    eb.set(L"GIT_CONFIG_COUNT", L"1");
    eb.set(L"GIT_CONFIG_KEY_0", L"safe.directory");
    eb.set(L"GIT_CONFIG_VALUE_0", L"*");
    wstring env = eb.block();
    wstring cmd = L"\"" + git + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(git.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT, (void*)env.c_str(),
                             g_root.c_str(), &si, &pi);
    CloseHandle(wr);
    if (!ok) {
        CloseHandle(rd);
        if (job) CloseHandle(job);
        return false;
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    ReadPipe rp{rd, out};
    HANDLE reader = CreateThread(nullptr, 0, read_pipe, &rp, 0, nullptr);
    DWORD code = 1;
    if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else code = 1;
    if (job) TerminateJobObject(job, 1);   // the timed-out git, or helpers still holding the pipe
    else TerminateProcess(pi.hProcess, 1);
    if (reader) {
        WaitForSingleObject(reader, 5000);
        CancelSynchronousIo(reader);
        WaitForSingleObject(reader, 1000);
        CloseHandle(reader);
    }
    CloseHandle(rd);
    if (job) CloseHandle(job);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0;
}

static wstring widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

// "Check for updates" asks GitHub (git fetch) on a thread of its own, so a slow network never
// freezes the window; WM_UPDATE_CHECKED brings the answer back.
// A copy without git (a release ZIP, GitHub's Download ZIP; or git is not installed) asks GitHub's
// releases instead: setup\update.py --check with the setup's own Python.
struct UpdateCheck {
    wstring git;
    bool fetched = false, counted = false;
    int behind = 0;
    std::string out, log;
    bool zip = false;                        // the releases path (update.py)
    bool quiet = false;                      // the check at start: only the status line, no message box
    wstring py;                              // .venv\Scripts\python.exe
    std::string latest, current, notes;
};
static bool g_checking;

static wstring venv_python() { return at(L".venv\\Scripts\\python.exe"); }

static DWORD WINAPI check_thread(void* p) {
    UpdateCheck* c = (UpdateCheck*)p;
    if (c->zip) {
        c->fetched = git_run(c->py, L"\"" + at(L"setup\\update.py") + L"\" --check", &c->out, 60000);
        size_t i = 0;
        while (i < c->out.size()) {
            size_t e = c->out.find('\n', i);
            std::string l = c->out.substr(i, (e == std::string::npos ? c->out.size() : e) - i);
            if (!l.empty() && l.back() == '\r') l.pop_back();
            if (l.rfind("latest=", 0) == 0) c->latest = l.substr(7);
            else if (l.rfind("current=", 0) == 0) c->current = l.substr(8);
            else if (l.rfind("note=", 0) == 0) c->notes += l.substr(5) + "\n";
            if (e == std::string::npos) break;
            i = e + 1;
        }
        c->counted = c->fetched && !c->latest.empty();
        if (!PostMessageW(g_wnd, WM_UPDATE_CHECKED, 0, (LPARAM)c)) delete c;
        return 0;
    }
    std::string count;
    c->fetched = git_run(c->git, L"fetch --quiet", &c->out, 90000);
    c->counted = c->fetched && git_run(c->git, L"rev-list --count HEAD..@{u}", &count, 15000);
    c->behind = c->counted ? atoi(count.c_str()) : 0;
    if (c->behind > 0) git_run(c->git, L"log --no-merges --format=\"- %s\" -n 12 HEAD..@{u}", &c->log, 15000);
    if (!PostMessageW(g_wnd, WM_UPDATE_CHECKED, 0, (LPARAM)c)) delete c;
    return 0;
}

// The build replaces DemonsSoulsLauncher.exe, which cannot happen while it runs: a small script in
// %TEMP% does the work (git pull when pull, then BUILD.bat) and starts the launcher again at the end.
static void start_update(const wstring& git, bool pull, bool zip = false) {
    read_controls();
    save_settings();
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    wstring bat = wstring(tmp) + L"DemonsSoulsLauncher_update.bat";
    wstring self = at(L"DemonsSoulsLauncher.exe");
    if (!exists(self)) {
        wchar_t me[MAX_PATH * 2];
        GetModuleFileNameW(nullptr, me, MAX_PATH * 2);
        self = me;
    }
    // A path as the script writes it: UTF-8 (the script switches cmd to code page 65001 first, so a folder
    // name outside the OEM code page survives) with % doubled (cmd expands %...% even inside quotes).
    auto oem = [](const wstring& w) {
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
        std::string o(n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), o.data(), n, nullptr, nullptr);
        std::string e;
        for (char ch : o) { e += ch; if (ch == '%') e += '%'; }
        return e;
    };
    std::string s = "@echo off\r\nchcp 65001 >nul\r\ntitle Demon's Souls - update\r\n";
    // pushd, not cd /d: cmd cannot cd into a network folder (\\server\share, GitHub #45); pushd gives it a drive
    // letter (popd below frees it). safe.directory: the same trust as git_run, for the git pull.
    s += "pushd \"" + oem(g_root) + "\" || goto :failed\r\n"
         "set \"GIT_CONFIG_COUNT=1\"\r\nset \"GIT_CONFIG_KEY_0=safe.directory\"\r\nset \"GIT_CONFIG_VALUE_0=*\"\r\n";
    if (pull)
        s += "echo Getting the newest version (git pull)...\r\n\"" + oem(git) + "\" pull --ff-only || goto :failed\r\necho.\r\n";
    if (zip)   // the launcher has closed by now; update.py waits a moment if its exe is still in use
        s += "echo Getting the newest version from GitHub...\r\n\"" + oem(venv_python()) + "\" \"" +
             oem(at(L"setup\\update.py")) + "\" --install || goto :failed\r\necho.\r\n";
    // .\ : with NoDefaultCurrentDirectoryInExePath set, cmd does not look in the current folder for a bare name;
    // and no full path, because call expands % a second time (a folder named "100%" would break it)
    s += "call \".\\BUILD.bat\" || goto :failed\r\n"
         "del \"" + oem(pending_marker()) + "\" 2>nul\r\n"
         "popd\r\necho.\r\necho Up to date. Opening the launcher again...\r\n"
         "start \"\" \"" + oem(self) + "\"\r\ntimeout /t 4 >nul\r\nexit /b 0\r\n"
         ":failed\r\npopd 2>nul\r\necho.\r\necho The update stopped: see the messages above. Once it is fixed, press \"Check for\r\n"
         "echo updates\" in the launcher again to finish it (or run BUILD.bat).\r\n"
         "start \"\" \"" + oem(self) + "\"\r\npause\r\nexit /b 1\r\n";
    HANDLE f = CreateFileW(bat.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD wrote = 0;
    bool ok = f != INVALID_HANDLE_VALUE && WriteFile(f, s.data(), (DWORD)s.size(), &wrote, nullptr) && wrote == s.size();
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    if (ok) {   // the marker: written now, removed by the script after a good build
        HANDLE m = CreateFileW(pending_marker().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        static const char text[] = "An update was started from the launcher and has not finished building yet.\r\n";
        if (m != INVALID_HANDLE_VALUE) { WriteFile(m, text, sizeof text - 1, &wrote, nullptr); CloseHandle(m); }
    }
    HANDLE h = ok ? run_cmd(q(bat), true) : nullptr;
    if (!h) {
        MessageBoxW(g_wnd, L"Could not start the update. Run git pull and BUILD.bat by hand.", L"Check for updates", MB_ICONERROR);
        return;
    }
    CloseHandle(h);
    DestroyWindow(g_wnd);
}

static void on_update_checked(UpdateCheck* c) {
    if (c->quiet) {   // the check at start: a newer release only shows in the status line
        if (c->counted && c->latest != c->current) {
            g_update_notice = c->latest;
            update_status();
        }
        return;
    }
    g_checking = false;
    EnableWindow(item(ID_UPDATE), !g_game && !g_lang_busy);
    update_status();
    // The player started the game meanwhile (or PLAY is putting a language in place, fix 162: an update now would
    // close the launcher halfway); the answer can wait for the next press.
    if (g_game || g_lang_busy) return;
    if (c->zip) {
        if (!c->counted) {
            // update.py prints error=... when GitHub did not answer; no such line = its Python did not run
            bool py_ran = c->out.find("error=") != std::string::npos;
            wstring msg = py_ran ? L"Could not check for updates (no internet, or GitHub did not answer).\n\n"
                                 : L"Could not check for updates: the setup's Python environment does not start "
                                   L"(Python was removed or upgraded?). Press PLAY: it repairs it, then try again.\n\n";
            msg += widen(c->out.substr(0, 600));
            MessageBoxW(g_wnd, msg.c_str(), L"Check for updates", MB_ICONWARNING);
            return;
        }
        if (c->latest == c->current) {
            MessageBoxW(g_wnd, (L"You have the newest version (" + widen(c->latest) + L").").c_str(),
                        L"Check for updates", MB_ICONINFORMATION);
            return;
        }
        wstring msg = L"Version " + widen(c->latest) + L" is available" +
                      (c->current == "unknown" ? wstring(L".") : L" (you have " + widen(c->current) + L").") +
                      (c->notes.empty() ? wstring() : L"\n\nWhat's new:\n" + widen(c->notes)) +
                      L"\nInstall it now? It downloads it from GitHub (under 1 MB), puts it in this folder "
                      L"(your game files, saves and settings stay) and rebuilds the game in a console window: "
                      L"a few minutes. The launcher closes and opens again when it is done.";
        if (MessageBoxW(g_wnd, msg.c_str(), L"Check for updates", MB_ICONQUESTION | MB_YESNO) == IDYES)
            start_update(L"", false, true);
        return;
    }
    if (!c->fetched || !c->counted) {
        wstring msg = L"Could not check for updates";
        msg += c->fetched ? L" (this copy follows no GitHub branch)." : L" (no internet, or GitHub did not answer).";
        msg += L"\n\n" + widen(c->out.substr(0, 600));
        MessageBoxW(g_wnd, msg.c_str(), L"Check for updates", MB_ICONWARNING);
        return;
    }
    if (c->behind <= 0) {
        MessageBoxW(g_wnd, L"You have the newest version.", L"Check for updates", MB_ICONINFORMATION);
        return;
    }
    wstring msg = std::to_wstring(c->behind) + (c->behind == 1 ? L" update is" : L" updates are") + L" available:\n\n" +
                  widen(c->log) + L"\nInstall now? It downloads them (git pull) and rebuilds the game with BUILD.bat in a "
                  L"console window: a few minutes, longer after big changes. The launcher closes and opens again "
                  L"when it is done.";
    if (MessageBoxW(g_wnd, msg.c_str(), L"Check for updates", MB_ICONQUESTION | MB_YESNO) == IDYES)
        start_update(c->git, true);
}

static void on_update() {
    if (g_checking || g_lang_busy) return;
    if (g_game) {   // the build would fail on the running game's exe
        MessageBoxW(g_wnd, L"Close the game first: the update rebuilds it.", L"Check for updates", MB_ICONINFORMATION);
        return;
    }
    wchar_t gitbuf[MAX_PATH];
    bool have_git = SearchPathW(nullptr, L"git.exe", nullptr, MAX_PATH, gitbuf, nullptr) > 0;
    wstring git = have_git ? gitbuf : L"";
    bool from_git = exists(at(L".git"));
    bool zip_copy = !from_git && exists(venv_python()) && exists(at(L"setup\\update.py"));
    if (build_pending()) {
        // a copy without git may have stopped while downloading or copying: then fetch it again too
        const wchar_t* msg = zip_copy
            ? L"The last update did not finish.\n\nFinish it now (download it again and rebuild with BUILD.bat)?"
            : L"The last update was downloaded but did not finish building.\n\nBuild it now (BUILD.bat)?";
        if (MessageBoxW(g_wnd, msg, L"Check for updates", MB_ICONQUESTION | MB_YESNO) == IDYES)
            start_update(git, false, zip_copy);
        return;
    }
    g_update_notice.clear();
    if (zip_copy) {
        // not a git clone: ask GitHub's releases (update.py), on a thread like the git check. (A clone
        // without git.exe on PATH -- GitHub Desktop's -- keeps the old message: copying release files over a
        // checkout would leave it modified and block its next pull.)
        UpdateCheck* c = new UpdateCheck;
        c->zip = true;
        c->py = venv_python();
        HANDLE t = CreateThread(nullptr, 0, check_thread, c, 0, nullptr);
        if (!t) { delete c; return; }
        CloseHandle(t);
        g_checking = true;
        EnableWindow(item(ID_UPDATE), FALSE);
        SetWindowTextW(item(ID_STATUS), L"Checking for updates...");
        return;
    }
    if (!from_git || !have_git) {
        const wchar_t* msg = !from_git
            ? L"This copy was not made with git clone, so it cannot download updates by itself.\n\n"
              L"Download the new ZIP from GitHub and unpack it over this folder (keep game, port and deps), "
              L"then press this button again or run BUILD.bat.\n\nRebuild now with the files that are here?"
            : L"Git is not installed, so updates cannot be downloaded. Rebuild with the files that are here?";
        if (MessageBoxW(g_wnd, msg, L"Check for updates", MB_ICONINFORMATION | MB_YESNO) == IDYES)
            start_update(git, false);
        return;
    }
    UpdateCheck* c = new UpdateCheck;
    c->git = git;
    HANDLE t = CreateThread(nullptr, 0, check_thread, c, 0, nullptr);
    if (!t) { delete c; return; }
    CloseHandle(t);
    g_checking = true;
    EnableWindow(item(ID_UPDATE), FALSE);
    SetWindowTextW(item(ID_STATUS), L"Checking for updates...");
}

// ---- the Language setting (NOTES fix 162) -----------------------------------------------------------------
// translations\translations.py is the one place that knows the choices: "list --game <folder>" prints them as one
// line of JSON (English; the European disc's own French, German, Spanish and Italian, which only need PS3_LANG; the
// custom translations, which are installed into the game folder), "apply <id> --game <folder>" installs or removes
// translation files and ends with "OK <id>". The Linux launcher runs the same script, so both show the same list.

// Just enough JSON for list's output: objects, arrays, strings (kept as UTF-8), true / false / null; numbers skipped.
struct JVal {
    enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } t = NUL;
    bool b = false;
    std::string s;
    std::vector<JVal> items;          // an array's values, or an object's (their names in keys)
    std::vector<std::string> keys;
    const JVal* get(const char* k) const {
        for (size_t i = 0; t == OBJ && i < keys.size(); ++i)
            if (keys[i] == k) return &items[i];
        return nullptr;
    }
};
struct JParse {
    const char *p, *e;
    void ws() { while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p; }
    bool lit(const char* w) {
        size_t n = strlen(w);
        if ((size_t)(e - p) < n || memcmp(p, w, n)) return false;
        p += n;
        return true;
    }
    int hex4() {
        if (e - p < 4) return -1;
        int v = 0;
        for (int i = 0; i < 4; ++i, ++p) {
            char c = *p;
            v = v * 16 + (c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -9999);
        }
        return v < 0 ? -1 : v;
    }
    static void utf8(std::string& o, unsigned cp) {
        if (cp < 0x80) o += (char)cp;
        else if (cp < 0x800) { o += (char)(0xC0 | cp >> 6); o += (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { o += (char)(0xE0 | cp >> 12); o += (char)(0x80 | (cp >> 6 & 0x3F)); o += (char)(0x80 | (cp & 0x3F)); }
        else { o += (char)(0xF0 | cp >> 18); o += (char)(0x80 | (cp >> 12 & 0x3F)); o += (char)(0x80 | (cp >> 6 & 0x3F)); o += (char)(0x80 | (cp & 0x3F)); }
    }
    bool str(std::string& o) {
        if (p >= e || *p != '"') return false;
        for (++p; p < e;) {
            char c = *p++;
            if (c == '"') return true;
            if (c != '\\') { o += c; continue; }
            if (p >= e) return false;
            switch (c = *p++) {
            case 'b': o += '\b'; break;
            case 'f': o += '\f'; break;
            case 'n': o += '\n'; break;
            case 'r': o += '\r'; break;
            case 't': o += '\t'; break;
            case 'u': {
                int cp = hex4();
                if (cp < 0) return false;
                if (cp >= 0xD800 && cp < 0xDC00 && e - p >= 6 && p[0] == '\\' && p[1] == 'u') {   // a surrogate pair
                    p += 2;
                    int lo = hex4();
                    if (lo < 0xDC00 || lo > 0xDFFF) return false;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                utf8(o, (unsigned)cp);
                break;
            }
            default: o += c;   // " \ /
            }
        }
        return false;
    }
    bool val(JVal& v, int depth) {
        ws();
        if (p >= e || depth > 32) return false;
        if (*p == '{' || *p == '[') {
            const bool obj = *p++ == '{';
            v.t = obj ? JVal::OBJ : JVal::ARR;
            ws();
            if (p < e && *p == (obj ? '}' : ']')) { ++p; return true; }
            for (;;) {
                if (obj) {
                    ws();
                    v.keys.emplace_back();
                    if (!str(v.keys.back())) return false;
                    ws();
                    if (p >= e || *p++ != ':') return false;
                }
                v.items.emplace_back();
                if (!val(v.items.back(), depth + 1)) return false;
                ws();
                if (p >= e) return false;
                char c = *p++;
                if (c == (obj ? '}' : ']')) return true;
                if (c != ',') return false;
            }
        }
        if (*p == '"') { v.t = JVal::STR; return str(v.s); }
        if (lit("true")) { v.t = JVal::BOOL; v.b = true; return true; }
        if (lit("false")) { v.t = JVal::BOOL; return true; }
        if (lit("null")) return true;
        const char* s0 = p;
        while (p < e && strchr("+-.eE0123456789", *p)) ++p;
        v.t = JVal::NUM;
        return p > s0;
    }
};
static wstring jstr(const JVal* v) { return v && v->t == JVal::STR ? widen(v->s) : wstring(); }

static wstring last_line(const std::string& t) {   // the reason a Python script gives on stderr is its last line
    size_t e = t.find_last_not_of("\r\n \t");
    if (e == std::string::npos) return L"";
    size_t b = t.find_last_of('\n', e);
    return widen(t.substr(b == std::string::npos ? 0 : b + 1, e + 1 - (b == std::string::npos ? 0 : b + 1)));
}

// translations.py <args> with the setup's Python (or python.exe on PATH without it), hidden. stdout in *out (line:
// each line as it comes), stderr in *err. Returns the exit code, or -1 when it did not run (why says why).
static int run_translations(const wstring& args, std::string* out, std::string* err,
                            void (*line)(const std::string&, void*), void* ctx, DWORD timeout_ms, wstring* why) {
    out->clear();
    err->clear();
    wstring py = venv_python(), script = at(L"translations\\translations.py");
    wchar_t buf[MAX_PATH];
    if (!exists(py)) py = SearchPathW(nullptr, L"python.exe", nullptr, MAX_PATH, buf, nullptr) ? buf : L"";
    if (py.empty()) { *why = L"no Python found: run SETUP.bat"; return -1; }
    if (!exists(script)) { *why = L"translations\\translations.py is missing"; return -1; }
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE ord = nullptr, owr = nullptr, erd = nullptr, ewr = nullptr;
    if (!CreatePipe(&ord, &owr, &sa, 0)) { *why = L"no pipe"; return -1; }
    if (!CreatePipe(&erd, &ewr, &sa, 0)) { CloseHandle(ord); CloseHandle(owr); *why = L"no pipe"; return -1; }
    SetHandleInformation(ord, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(erd, HANDLE_FLAG_INHERIT, 0);
    EnvBlock eb;   // the labels are not ASCII (Arabic): UTF-8 both ways, and each line as soon as it is printed
    eb.set(L"PYTHONIOENCODING", L"utf-8");
    eb.set(L"PYTHONUNBUFFERED", L"1");
    wstring env = eb.block();
    wstring cmd = q(py) + L" " + q(script) + L" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = owr;
    si.hStdError = ewr;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(py.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                             (void*)env.c_str(), g_root.c_str(), &si, &pi);
    CloseHandle(owr);
    CloseHandle(ewr);
    if (!ok) {
        CloseHandle(ord);
        CloseHandle(erd);
        *why = L"Python did not start (" + py + L")";
        return -1;
    }
    ReadPipe ro{ord, out, line, ctx}, re{erd, err};
    HANDLE readers[2] = {CreateThread(nullptr, 0, read_pipe, &ro, 0, nullptr), CreateThread(nullptr, 0, read_pipe, &re, 0, nullptr)};
    DWORD code = (DWORD)-1;
    // Without both readers a full pipe would stop the script, and apply waits without a time limit: stop it at once.
    if (!readers[0] || !readers[1]) { TerminateProcess(pi.hProcess, 1); *why = L"no reader thread"; }
    else if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else { TerminateProcess(pi.hProcess, 1); *why = L"translations.py did not answer"; }
    for (HANDLE r : readers)
        if (r) {
            WaitForSingleObject(r, 5000);
            CancelSynchronousIo(r);
            WaitForSingleObject(r, 1000);
            CloseHandle(r);
        }
    CloseHandle(ord);
    CloseHandle(erd);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (code == (DWORD)-1 && why->empty()) *why = L"translations.py failed";
    return code == (DWORD)-1 ? -1 : (int)code;
}

struct LangChoice { wstring id, label, kind, note; bool available = true; LangEnv env; };
struct LangList { bool ok = false; wstring why, installed; std::vector<LangChoice> choices; };

// translations.py list for a game folder; ok = false (why) when it could not run or said nothing useful.
static LangList lang_list(const wstring& game) {
    LangList r;
    std::string out, err;
    int code = run_translations(L"list --game " + q(game), &out, &err, nullptr, nullptr, 60000, &r.why);
    if (code < 0) return r;
    if (code != 0) { r.why = last_line(err); if (r.why.empty()) r.why = L"translations.py failed"; return r; }
    size_t b = out.find('{');
    JVal v;
    JParse jp{out.data() + (b == std::string::npos ? out.size() : b), out.data() + out.size()};
    const JVal* ch = jp.val(v, 0) ? v.get("choices") : nullptr;
    if (!ch || ch->t != JVal::ARR) { r.why = L"translations.py printed no list"; return r; }
    r.installed = jstr(v.get("installed"));
    for (const JVal& c : ch->items) {
        LangChoice l;
        l.id = jstr(c.get("id"));
        if (l.id.empty()) continue;
        l.label = jstr(c.get("label"));
        if (l.label.empty()) l.label = l.id;
        l.kind = jstr(c.get("kind"));
        l.note = jstr(c.get("note"));
        const JVal* a = c.get("available");
        l.available = !a || a->t != JVal::BOOL || a->b;
        if (const JVal* e = c.get("env"))
            for (size_t i = 0; e->t == JVal::OBJ && i < e->keys.size(); ++i)
                if (e->items[i].t == JVal::STR) l.env.emplace_back(widen(e->keys[i]), widen(e->items[i].s));
        r.choices.push_back(std::move(l));
    }
    r.ok = !r.choices.empty();
    if (!r.ok) r.why = L"translations.py listed no language";
    return r;
}

// Before a start: makes the game folder match the chosen language and gives its environment. A choice this folder
// does not have (Arabic on the European disc, ...) plays in English. A translation that is not installed, or an
// installed one when the choice is something else, runs translations.py apply first (about two minutes to install
// Arabic, its progress through line). No list (no Python, ...) plays as the folder is: English is never blocked.
// False = apply failed (err: its reason); the game must not start then.
static bool lang_prepare(const wstring& game, const wstring& want, void (*line)(const std::string&, void*), void* ctx,
                         LangEnv* env, wstring* err, bool* applied = nullptr) {
    env->clear();
    if (applied) *applied = false;
    LangList r = lang_list(game);
    if (!r.ok) return true;
    const LangChoice* c = nullptr;
    for (auto& x : r.choices)
        if (x.available && x.id == want) c = &x;
    for (auto& x : r.choices)
        if (!c && x.id == L"en") c = &x;
    if (!c) c = &r.choices[0];
    if (r.installed != c->id && (c->kind == L"translation" || !r.installed.empty())) {
        std::string out, er;
        wstring why;
        int code = run_translations(L"apply " + q(c->id) + L" --game " + q(game), &out, &er, line, ctx, INFINITE, &why);
        if (applied) *applied = true;
        if (code != 0) {
            *err = code < 0 ? why : last_line(er);
            if (err->empty()) *err = L"translations.py apply " + c->id + L" failed.";
            // The installer prints its own error on stdout ("the messages above say why"): give its last line too.
            wstring said = last_line(out);
            if (code > 0 && !said.empty() && said != *err) *err += L"\n\nLast message: " + said;
            return false;
        }
    }
    *env = c->env;
    return true;
}

// The window's Language list: filled from translations.py list on a thread (it takes a moment) at start and whenever
// the Game choice changes the folder. Picking a choice saves its id; one this folder cannot have stays in the list
// with its note but cannot be picked.
static std::vector<LangChoice> g_langs;   // the list's items, in order
static wstring g_lang_installed;          // the translation installed in that folder ("" = none)
static int g_lang_gen;                    // the newest list asked for; older answers are dropped
struct LangListJob { wstring game; int gen; LangList list; };
static DWORD WINAPI lang_list_thread(void* p) {
    LangListJob* j = (LangListJob*)p;
    j->list = lang_list(j->game);
    if (!PostMessageW(g_wnd, WM_LANG_LIST, 0, (LPARAM)j)) delete j;
    return 0;
}
static void lang_fill(const LangList& l) {
    g_langs = l.choices;
    g_lang_installed = l.installed;
    g_lang_note = l.ok ? L"" : L"Language: English only (" + l.why + L")";
    if (!l.ok) {
        LangChoice en;
        en.id = L"en";
        en.label = L"English";
        en.kind = L"original";
        g_langs = {en};
    }
    HWND c = item(ID_LANG);
    SendMessageW(c, CB_RESETCONTENT, 0, 0);
    int sel = 0;
    for (size_t i = 0; i < g_langs.size(); ++i) {
        const LangChoice& x = g_langs[i];
        wstring t = x.available || x.note.empty() ? x.label : x.label + L"  -  " + x.note;
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)t.c_str());
        if (x.available && x.id == g_set.lang) sel = (int)i;
    }
    SendMessageW(c, CB_SETCURSEL, sel, 0);
    update_status();
}
static void lang_refresh() {
    const int g = game_sel();
    LangListJob* j = new LangListJob{game_dir(g), ++g_lang_gen, {}};
    HANDLE t = CreateThread(nullptr, 0, lang_list_thread, j, 0, nullptr);
    if (t) { CloseHandle(t); return; }
    j->list.why = L"no thread";
    lang_fill(j->list);
    delete j;
}
static void on_lang_picked() {
    int i = (int)SendMessageW(item(ID_LANG), CB_GETCURSEL, 0, 0);
    if (i < 0 || i >= (int)g_langs.size()) return;
    const LangChoice& c = g_langs[i];
    if (!c.available) {   // back to the saved choice (or English), and say why
        int sel = 0;
        for (size_t k = 0; k < g_langs.size(); ++k)
            if (g_langs[k].available && g_langs[k].id == g_set.lang) sel = (int)k;
        SendMessageW(item(ID_LANG), CB_SETCURSEL, sel, 0);
        SetWindowTextW(item(ID_STATUS), (c.label + L": " + c.note + L".").c_str());
        return;
    }
    g_set.lang = c.id;
    update_status();
    if (c.kind == L"translation" && c.id != g_lang_installed)
        SetWindowTextW(item(ID_STATUS), (c.label + L" is put into your game files when you press PLAY (about two "
                                         L"minutes the first time; the original files are kept).").c_str());
}

// Play: the language on a thread (an install takes minutes; the window stays usable and shows its progress), then
// play_with on WM_LANG_DONE.
struct LangPlayJob { wstring game, want; LangEnv env; wstring err; bool ok = false, applied = false; };
static void lang_post_line(const std::string& l, void*) {
    if (l.empty()) return;
    wstring* w = new wstring(widen(l));
    if (!PostMessageW(g_wnd, WM_LANG_LINE, 0, (LPARAM)w)) delete w;
}
static DWORD WINAPI lang_play_thread(void* p) {
    LangPlayJob* j = (LangPlayJob*)p;
    j->ok = lang_prepare(j->game, j->want, lang_post_line, nullptr, &j->env, &j->err, &j->applied);
    if (!PostMessageW(g_wnd, WM_LANG_DONE, 0, (LPARAM)j)) delete j;
    return 0;
}
static void lang_then_play() {
    LangPlayJob* j = new LangPlayJob;
    j->game = game_dir(g_set.game);
    j->want = g_set.lang;
    HANDLE t = CreateThread(nullptr, 0, lang_play_thread, j, 0, nullptr);
    if (!t) { delete j; play_with(LangEnv()); return; }
    CloseHandle(t);
    g_lang_busy = true;
    g_lang_line.clear();
    EnableWindow(item(ID_PLAY), FALSE);
    EnableWindow(item(ID_UPDATE), FALSE);
    SetWindowTextW(item(ID_PLAY), L"Getting ready...");
    update_status();
}
static void on_lang_done(LangPlayJob* j) {
    g_lang_busy = false;
    EnableWindow(item(ID_PLAY), TRUE);
    EnableWindow(item(ID_UPDATE), !g_checking);
    SetWindowTextW(item(ID_PLAY), L"PLAY");
    if (j->applied) lang_refresh();   // what is installed now
    update_status();
    if (j->ok) play_with(j->env);
    else MessageBoxW(g_wnd, (L"Could not change the game's language, so the game was not started:\n\n" + j->err).c_str(),
                     L"Language", MB_ICONWARNING);
}

// --play has no window: progress goes to a console (the one it was started from, else a new one), opened only when
// there is something to install or remove.
static HANDLE g_con;
static void lang_console_line(const std::string& l, void*) {
    if (!g_con) {
        if (!AttachConsole(ATTACH_PARENT_PROCESS)) AllocConsole();
        g_con = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    }
    wstring w = widen(l) + L"\r\n";
    DWORD n;
    if (g_con != INVALID_HANDLE_VALUE) WriteConsoleW(g_con, w.c_str(), (DWORD)w.size(), &n, nullptr);
}

// ---- the Controls window (fix 103) -----------------------------------------------------------------------
struct KeyDef { const wchar_t* name; int vk; const wchar_t* label; };
static const KeyDef KEYDEFS[] = {
    {L"LMB", VK_LBUTTON, L"Left mouse"}, {L"RMB", VK_RBUTTON, L"Right mouse"}, {L"MMB", VK_MBUTTON, L"Middle mouse"},
    {L"MB4", VK_XBUTTON1, L"Mouse 4"}, {L"MB5", VK_XBUTTON2, L"Mouse 5"}, {L"SPACE", VK_SPACE, L"Space"},
    {L"SHIFT", VK_LSHIFT, L"Shift"}, {L"RSHIFT", VK_RSHIFT, L"Right Shift"}, {L"CTRL", VK_LCONTROL, L"Ctrl"},
    {L"RCTRL", VK_RCONTROL, L"Right Ctrl"}, {L"ALT", VK_LMENU, L"Alt"}, {L"RALT", VK_RMENU, L"Right Alt"},
    {L"TAB", VK_TAB, L"Tab"}, {L"ENTER", VK_RETURN, L"Enter"}, {L"BACK", VK_BACK, L"Backspace"},
    {L"CAPS", VK_CAPITAL, L"Caps Lock"}, {L"UP", VK_UP, L"Up"}, {L"DOWN", VK_DOWN, L"Down"}, {L"LEFT", VK_LEFT, L"Left"},
    {L"RIGHT", VK_RIGHT, L"Right"}, {L"INS", VK_INSERT, L"Insert"}, {L"DEL", VK_DELETE, L"Delete"},
    {L"HOME", VK_HOME, L"Home"}, {L"END", VK_END, L"End"}, {L"PGUP", VK_PRIOR, L"Page Up"},
    {L"PGDN", VK_NEXT, L"Page Down"}, {L"F2", VK_F2, L"F2"}, {L"F3", VK_F3, L"F3"}, {L"F4", VK_F4, L"F4"},
    {L"F5", VK_F5, L"F5"}, {L"F6", VK_F6, L"F6"}, {L"F7", VK_F7, L"F7"}, {L"F10", VK_F10, L"F10"},
    {L"NUM0", VK_NUMPAD0, L"Num 0"}, {L"NUM1", VK_NUMPAD1, L"Num 1"}, {L"NUM2", VK_NUMPAD2, L"Num 2"},
    {L"NUM3", VK_NUMPAD3, L"Num 3"}, {L"NUM4", VK_NUMPAD4, L"Num 4"}, {L"NUM5", VK_NUMPAD5, L"Num 5"},
    {L"NUM6", VK_NUMPAD6, L"Num 6"}, {L"NUM7", VK_NUMPAD7, L"Num 7"}, {L"NUM8", VK_NUMPAD8, L"Num 8"},
    {L"NUM9", VK_NUMPAD9, L"Num 9"}, {L"MINUS", VK_OEM_MINUS, nullptr}, {L"EQUALS", VK_OEM_PLUS, nullptr},
    {L"LBRACKET", VK_OEM_4, nullptr}, {L"RBRACKET", VK_OEM_6, nullptr}, {L"BACKSLASH", VK_OEM_5, nullptr},
    {L"SEMICOLON", VK_OEM_1, nullptr}, {L"QUOTE", VK_OEM_7, nullptr}, {L"COMMA", VK_OEM_COMMA, nullptr},
    {L"PERIOD", VK_OEM_PERIOD, nullptr}, {L"SLASH", VK_OEM_2, nullptr}, {L"GRAVE", VK_OEM_3, nullptr},
};
// A..Z: the US QWERTY scan code of each letter. Letters are stored by position, as the game reads them (fix 69):
// the key pressed here is turned into the US letter in that place, and shown as this keyboard's letter there.
static const unsigned char US_SC[26] = {0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                         0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C};
static HKL key_layout() { return GetKeyboardLayout(0); }
static wstring key_name_of_vk(int vk) {   // "" = not a key the game takes
    if (vk >= '0' && vk <= '9') return wstring(1, (wchar_t)vk);
    if (vk >= 'A' && vk <= 'Z') {
        if (g_set.by_letter) return wstring(1, (wchar_t)vk);
        UINT sc = MapVirtualKeyExW((UINT)vk, MAPVK_VK_TO_VSC, key_layout());
        for (int i = 0; i < 26; ++i)
            if (US_SC[i] == sc) return wstring(1, (wchar_t)(L'A' + i));
        return wstring(1, (wchar_t)vk);
    }
    for (auto& k : KEYDEFS)
        if (k.vk == vk) return k.name;
    return L"";
}
static wstring key_label(const wstring& name) {   // what a button shows
    if (name.empty()) return L"-";
    if (name.size() == 1 && name[0] >= L'A' && name[0] <= L'Z' && !g_set.by_letter) {
        UINT vk = MapVirtualKeyExW(US_SC[name[0] - L'A'], MAPVK_VSC_TO_VK, key_layout());
        if (vk >= 'A' && vk <= 'Z') return wstring(1, (wchar_t)vk);
    }
    if (name.size() == 1) return name;
    for (auto& k : KEYDEFS)
        if (name == k.name) {
            if (k.label) return k.label;
            wchar_t c = (wchar_t)(MapVirtualKeyExW((UINT)k.vk, MAPVK_VK_TO_CHAR, key_layout()) & 0x7FFF);
            return c > L' ' ? wstring(1, c) : wstring(k.name);
        }
    return name;
}

enum { ID_K_FIRST = 300, ID_K_RESET = 400, ID_K_DONE, ID_K_STATUS, ID_K_HELP };
static HWND g_kw;                 // the Controls window
static int g_listen = -1;         // slot (action * 2 + 0/1) waiting for a key
static bool g_listen_armed;       // everything was released since the click that started it
static bool g_keys_changed;
static ULONGLONG g_key_set_at;    // a key was just set: the click / right-click that set it is not a command too

static void keys_refresh() {
    for (int a = 0; a < N_ACTIONS; ++a)
        for (int k = 0; k < 2; ++k) {
            int slot = a * 2 + k;
            SetWindowTextW(GetDlgItem(g_kw, ID_K_FIRST + slot), slot == g_listen ? L"press a key..." : key_label(g_keys[a][k]).c_str());
        }
}
static void keys_status(const wstring& t) { SetWindowTextW(GetDlgItem(g_kw, ID_K_STATUS), t.c_str()); }

static bool key_down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
static void keys_poll() {   // the timer while a slot listens: the first key or mouse button pressed
    if (g_listen < 0 || GetForegroundWindow() != g_kw) return;
    std::vector<int> vks = {VK_ESCAPE, VK_F1, VK_F7, VK_F8, VK_F9, VK_F11, VK_F12, VK_LWIN, VK_RWIN};
    for (int c = '0'; c <= '9'; ++c) vks.push_back(c);
    for (int c = 'A'; c <= 'Z'; ++c) vks.push_back(c);
    for (auto& k : KEYDEFS) vks.push_back(k.vk);
    int hit = 0;
    for (int vk : vks)
        if (key_down(vk)) { hit = vk; break; }
    if (!g_listen_armed) { if (!hit) g_listen_armed = true; return; }   // the click (or a key) that started it
    if (!hit) return;
    const int slot = g_listen, a = slot / 2, k = slot % 2;
    g_listen = -1;
    KillTimer(g_kw, 1);
    g_key_set_at = GetTickCount64();
    if (hit == VK_ESCAPE) { keys_status(L"Cancelled."); keys_refresh(); return; }
    if (hit == VK_F1 || hit == VK_F7 || hit == VK_F8 || hit == VK_F9 || hit == VK_F11 || hit == VK_F12 || hit == VK_LWIN ||
        hit == VK_RWIN) {
        keys_status(L"That key is taken (F1 frees the mouse, F7 Easy mode, F8 marks a stutter, F9 god mode, "
                    L"F11 fullscreen, F12 a capture). Pick another one.");
        keys_refresh();
        return;
    }
    wstring name = key_name_of_vk(hit);
    if (name.empty()) { keys_refresh(); return; }
    wstring moved;
    for (int b = 0; b < N_ACTIONS; ++b)
        for (int j = 0; j < 2; ++j)
            if ((b != a || j != k) && g_keys[b][j] == name) {
                g_keys[b][j].clear();
                if (j == 0) { g_keys[b][0] = g_keys[b][1]; g_keys[b][1].clear(); }
                moved = ACTIONS[b].label;
            }
    g_keys[a][k] = name;
    if (k == 1 && g_keys[a][0].empty()) { g_keys[a][0] = name; g_keys[a][1].clear(); }
    g_keys_changed = true;
    keys_status(moved.empty() ? key_label(name) + L" is now " + ACTIONS[a].label + L"."
                              : key_label(name) + L" is now " + ACTIONS[a].label + L" (taken off " + moved + L").");
    keys_refresh();
}

static LRESULT CALLBACK keys_proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (GetTickCount64() - g_key_set_at < 500) return 0;   // the mouse button / Space that was just bound
        if (id >= ID_K_FIRST && id < ID_K_FIRST + 2 * N_ACTIONS) {
            g_listen = id - ID_K_FIRST;
            SetFocus(w);   // keys go to the window, not to a button (Space would click it again)
            g_listen_armed = false;
            keys_status(L"Press the key or mouse button for " + wstring(ACTIONS[g_listen / 2].label) + L" (Esc cancels).");
            keys_refresh();
            SetTimer(w, 1, 15, nullptr);
        } else if (id == ID_K_RESET) {
            for (int a = 0; a < N_ACTIONS; ++a) split_keys(ACTIONS[a].def, g_keys[a]);
            g_listen = -1;
            g_keys_changed = true;
            keys_status(L"Back to the default keys.");
            keys_refresh();
        } else if (id == ID_K_DONE) DestroyWindow(w);
        return 0;
    }
    case WM_CONTEXTMENU: {   // right-click a slot: clear it
        int id = GetDlgCtrlID((HWND)wp);
        if (GetTickCount64() - g_key_set_at < 500) return 0;   // the right button was just bound
        if (g_listen < 0 && id >= ID_K_FIRST && id < ID_K_FIRST + 2 * N_ACTIONS) {
            int a = (id - ID_K_FIRST) / 2, k = (id - ID_K_FIRST) % 2;
            g_keys[a][k].clear();
            if (k == 0) { g_keys[a][0] = g_keys[a][1]; g_keys[a][1].clear(); }
            g_keys_changed = true;
            keys_status(wstring(ACTIONS[a].label) + (g_keys[a][0].empty() ? L" has no key now." : L": one key less."));
            keys_refresh();
        }
        return 0;
    }
    case WM_TIMER: keys_poll(); return 0;
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wp;
        SetBkMode(dc, TRANSPARENT);
        int id = GetDlgCtrlID((HWND)lp);
        SetTextColor(dc, GetSysColor(id == ID_K_HELP || id == ID_K_STATUS ? COLOR_GRAYTEXT : COLOR_WINDOWTEXT));
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    }
    case WM_CLOSE: DestroyWindow(w); return 0;
    case WM_DESTROY:
        KillTimer(w, 1);
        g_listen = -1;
        if (g_keys_changed) save_keys();
        g_kw = nullptr;
        EnableWindow(g_wnd, TRUE);
        SetForegroundWindow(g_wnd);
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

static void on_controls() {
    if (g_kw) { SetForegroundWindow(g_kw); return; }
    read_controls();   // "Keys by letter" decides how letters are stored and shown
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = keys_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
        wc.lpszClassName = L"DemonsSoulsControls";
        RegisterClassExW(&wc);
        reg = true;
    }
    const int ROWS = (N_ACTIONS + 1) / 2, CW = 320, TOP = 100, RH = 27;
    const int cw = 2 * CW + 16, ch = TOP + ROWS * RH + 90;
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    RECT r{0, 0, S(cw), S(ch)};
    AdjustWindowRect(&r, style, FALSE);
    RECT pr;
    GetWindowRect(g_wnd, &pr);
    g_kw = CreateWindowExW(0, L"DemonsSoulsControls", L"Controls - keyboard and mouse", style,
                           pr.left + 20, pr.top + 20, r.right - r.left, r.bottom - r.top, g_wnd, nullptr,
                           GetModuleHandleW(nullptr), nullptr);
    if (!g_kw) return;
    g_keys_changed = false;
    auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD st, int id, int x, int y, int w, int h) {
        HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | st, S(x), S(y), S(w), S(h), g_kw,
                                 (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
        SendMessageW(c, WM_SETFONT, (WPARAM)g_font, FALSE);
        return c;
    };
    make(L"STATIC", L"Click a slot, then press the key or mouse button for it. Right-click a slot to clear it. "
         L"Two keys per action; a key goes to one action only. Fixed keys: F1 frees the mouse, F7 Easy mode, "
         L"F8 marks a stutter, F9 god mode, F11 / Alt+Enter fullscreen. In menus the left / right mouse buttons "
         L"always confirm / go back. "
         L"An Xbox controller always works too (DualShock / DualSense: Steam Input or DS4Windows).",
         SS_LEFT, ID_K_HELP, 12, 8, cw - 24, TOP - 14);
    for (int a = 0; a < N_ACTIONS; ++a) {
        int col = a / ROWS, row = a % ROWS;
        int x = 12 + col * (CW + 8), y = TOP + row * RH;
        make(L"STATIC", ACTIONS[a].label, SS_LEFT, -1, x, y + 4, 120, 20);
        for (int k = 0; k < 2; ++k)
            make(WC_BUTTONW, L"", BS_PUSHBUTTON, ID_K_FIRST + a * 2 + k, x + 124 + k * 92, y, 88, 24);
    }
    int y = TOP + ROWS * RH + 8;
    make(L"STATIC", L"", SS_LEFT, ID_K_STATUS, 12, y, cw - 24, 36);
    y += 42;
    make(WC_BUTTONW, L"Reset to defaults", BS_PUSHBUTTON, ID_K_RESET, 12, y, 140, 28);
    make(WC_BUTTONW, L"Done", BS_DEFPUSHBUTTON, ID_K_DONE, cw - 12 - 100, y, 100, 28);
    keys_refresh();
    keys_status(L"The button prompts in the game follow these keys.");
    EnableWindow(g_wnd, FALSE);
    ShowWindow(g_kw, SW_SHOW);
}

static void on_folders() {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, ID_F_SAVES, L"Saves");
    AppendMenuW(m, MF_STRING, ID_F_LOGS, L"Logs of the last run");
    AppendMenuW(m, MF_STRING, ID_F_PERF, L"Frame-timing recordings");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_F_REPLACE, L"Texture replacements (textures\\replace)");
    AppendMenuW(m, MF_STRING, ID_F_DUMP, L"Dumped textures (textures\\dump)");
    AppendMenuW(m, MF_STRING, ID_F_MODELS, L"Models");
    AppendMenuW(m, MF_STRING, ID_F_CAPTURES, L"F12 captures");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_F_ROOT, L"The port's folder");
    RECT r;
    GetWindowRect(item(ID_FOLDERS), &r);
    int id = TrackPopupMenu(m, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_BOTTOMALIGN, r.left, r.top, 0, g_wnd, nullptr);
    DestroyMenu(m);
    switch (id) {
    case ID_F_SAVES: {
        wstring p = at(L"gamedata\\dev_hdd0\\home\\00000001\\savedata");
        open_folder(exists(p) ? p : at(L"gamedata"), false);
        break;
    }
    case ID_F_LOGS: open_folder(at(L"logs"), false); break;
    case ID_F_PERF: open_folder(at(L"perf"), false); break;
    case ID_F_REPLACE: CreateDirectoryW(at(L"textures").c_str(), nullptr); open_folder(at(L"textures\\replace"), true); break;
    case ID_F_DUMP: open_folder(at(L"textures\\dump"), false); break;
    case ID_F_MODELS: open_folder(at(L"models"), true); break;
    case ID_F_CAPTURES: open_folder(at(L"captures"), false); break;
    case ID_F_ROOT: open_folder(g_root, false); break;
    }
}

// A checkbox: a gold-edged square (filled when on) and its label; a footer link: gold text; the window's own minimise /
// close: a glyph; a button: an outlined plate; PLAY: a double frame.
static void draw_button(const DRAWITEMSTRUCT* d) {
    using namespace nx;
    HDC dc = d->hDC;
    RECT r = d->rcItem;
    const int id = (int)d->CtlID;
    const bool off = d->itemState & ODS_DISABLED, down = d->itemState & ODS_SELECTED,
               focus = (d->itemState & ODS_FOCUS) && !(d->itemState & ODS_NOFOCUSRECT);
    wchar_t t[256];
    GetWindowTextW(d->hwndItem, t, 256);
    SetBkMode(dc, TRANSPARENT);
    if (id == ID_WMIN || id == ID_WCLOSE) {
        fill(dc, r, down ? PRESSED : HEADER);
        HPEN pen = CreatePen(PS_SOLID, std::max(1, S(1)), focus ? BRIGHT : GOLD);
        HGDIOBJ op = SelectObject(dc, pen);
        const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2, k = S(5);
        if (id == ID_WMIN) {
            MoveToEx(dc, cx - k, cy + S(3), nullptr);
            LineTo(dc, cx + k + 1, cy + S(3));
        } else {
            MoveToEx(dc, cx - k, cy - k, nullptr);
            LineTo(dc, cx + k + 1, cy + k + 1);
            MoveToEx(dc, cx + k, cy - k, nullptr);
            LineTo(dc, cx - k - 1, cy + k + 1);
        }
        SelectObject(dc, op);
        DeleteObject(pen);
        return;
    }
    if (g_links.count(id)) {
        fill(dc, r, BG);
        HGDIOBJ old = SelectObject(dc, g_font);
        SetTextColor(dc, off ? MUTED : down ? BRIGHT : PLATE_TEXT);
        DrawTextW(dc, t, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        if (focus) {
            RECT m = r;
            DrawTextW(dc, t, -1, &m, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
            const int w = m.right - m.left, x = (r.left + r.right - w) / 2, y = (r.top + r.bottom + (m.bottom - m.top)) / 2;
            fill(dc, RECT{x, y, x + w, y + S(1)}, GOLD);
        }
        SelectObject(dc, old);
        return;
    }
    if (g_checkboxes.count(id)) {
        FillRect(dc, &r, g_ring_ids.count(id) ? g_br_panel : g_br_bg);
        const int b = S(12), top = (r.top + r.bottom - b) / 2;
        RECT box{r.left + S(1), top, r.left + S(1) + b, top + b};
        frame(dc, box, off ? RULE : BOX);
        if (GetWindowLongPtrW(d->hwndItem, GWLP_USERDATA)) {
            RECT in = box;
            InflateRect(&in, -S(3), -S(3));
            fill(dc, in, off ? MUTED : GOLD);
        }
        RECT tr = r;
        tr.left = box.right + S(8);
        HGDIOBJ old = SelectObject(dc, g_font);
        SetTextColor(dc, off ? MUTED : TEXT);
        DrawTextW(dc, t, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        if (focus) {   // a gold underline under the label
            RECT m = tr;
            DrawTextW(dc, t, -1, &m, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
            const int h = m.bottom - m.top, y = (tr.top + tr.bottom + h) / 2;
            fill(dc, RECT{tr.left, y, std::min<LONG>(m.right, tr.right), y + S(1)}, GOLD);
        }
        SelectObject(dc, old);
        return;
    }
    const bool play = id == ID_PLAY;
    fill(dc, r, down ? PRESSED : BG);
    if (play) {
        frame(dc, r, RULE);
        RECT in = r;
        InflateRect(&in, -S(4), -S(4));
        frame(dc, in, off ? RULE : GOLD);
        if (focus) {
            InflateRect(&in, -S(2), -S(2));
            frame(dc, in, BOX);
        }
    } else {
        frame(dc, r, focus ? GOLD : RULE);
    }
    HGDIOBJ old = SelectObject(dc, play ? g_font_play : g_font);
    SetTextColor(dc, off ? MUTED : play ? BRIGHT : PLATE_TEXT);
    if (play) SetTextCharacterExtra(dc, S(7));
    DrawTextW(dc, t, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    if (play) SetTextCharacterExtra(dc, 0);
    SelectObject(dc, old);
}

// The window has no Windows frame (WM_NCCALCSIZE): the header is its title bar (drag it; minimise / close are buttons).
// Painted here: the header (the game's ICON0.PNG faded into the dark, the title), the section titles of the page that
// shows, the QoL Fixes panel, and a thin gold edge round the window. The controls draw the rest.
static const int HEADER_H = 84, WIN_W = 620;
static void paint_window(HDC dc, const RECT& rc) {
    using namespace nx;
    SetBkMode(dc, TRANSPARENT);
    fill(dc, RECT{0, 0, rc.right, S(HEADER_H)}, HEADER);
    if (g_banner) {   // 320 x 176, at the header's right, fading into the header colour towards the title
        Gdiplus::Graphics gfx(dc);
        gfx.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        const int bh = S(HEADER_H), bw = bh * 320 / 176, bx = rc.right - bw - S(70);
        gfx.DrawImage(g_banner, bx, 0, bw, bh);
        const Gdiplus::Color h(255, GetRValue(HEADER), GetGValue(HEADER), GetBValue(HEADER)),
            clear(0, GetRValue(HEADER), GetGValue(HEADER), GetBValue(HEADER));
        Gdiplus::LinearGradientBrush left(Gdiplus::Point(bx - 1, 0), Gdiplus::Point(bx + bw * 2 / 3, 0), h, clear);
        gfx.FillRectangle(&left, bx - 1, 0, bw * 2 / 3 + 1, bh);
        Gdiplus::LinearGradientBrush right(Gdiplus::Point(bx + bw + 1, 0), Gdiplus::Point(bx + bw * 2 / 3, 0), h, clear);
        gfx.FillRectangle(&right, bx + bw * 2 / 3, 0, bw - bw * 2 / 3 + 1, bh);
    }
    HGDIOBJ old = SelectObject(dc, g_font_title);
    SetTextColor(dc, BRIGHT);
    SetTextCharacterExtra(dc, S(3));
    RECT t = rect_px(20, 22, 400, 50);
    DrawTextW(dc, L"Demon's Souls", -1, &t, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
    SetTextCharacterExtra(dc, 0);
    fill(dc, RECT{0, S(HEADER_H), rc.right, S(HEADER_H) + 1}, RULE);
    for (const Section& sec : g_sections) {
        if (sec.adv != g_adv) continue;
        SelectObject(dc, g_font_serif);
        SetTextColor(dc, GOLD);
        RECT m{0, 0, 0, 0};
        DrawTextW(dc, sec.text, -1, &m, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
        RECT tr{S(sec.x), S(sec.y), S(sec.x) + (m.right - m.left), S(sec.y) + (m.bottom - m.top)};
        DrawTextW(dc, sec.text, -1, &tr, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
        const int ly = (tr.top + tr.bottom) / 2 + 1;
        if (tr.right + S(10) < S(sec.x + sec.w)) fill(dc, RECT{tr.right + S(10), ly, S(sec.x + sec.w), ly + 1}, RULE);
    }
    if (!g_adv && g_rings.right > g_rings.left) {
        RECT p = rect_px(g_rings.left, g_rings.top, g_rings.right - g_rings.left, g_rings.bottom - g_rings.top);
        fill(dc, p, PANEL);
        frame(dc, p, PANEL_EDGE);
        SelectObject(dc, g_font_serif);
        SetTextColor(dc, GOLD);
        RECT tr = rect_px(g_rings.left + 10, g_rings.top + 6, 120, 20);
        DrawTextW(dc, L"QoL Fixes", -1, &tr, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, g_font);
        SetTextColor(dc, MUTED);
        tr = rect_px(g_rings.left + 10, g_rings.top + 8, g_rings.right - g_rings.left - 20, 18);
        DrawTextW(dc, L"These change the original game", -1, &tr, DT_RIGHT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
    }
    frame(dc, rc, PANEL_EDGE);   // the window's edge
    SelectObject(dc, old);
}

static void show_page(bool adv) {
    g_adv = adv;
    for (int id : g_page_main) ShowWindow(item(id), adv ? SW_HIDE : SW_SHOW);
    for (int id : g_page_adv) ShowWindow(item(id), adv ? SW_SHOW : SW_HIDE);
    sync_brsouls(game_sel());
    sync_coop();         // the Co-op row's parts that show (main page)
    update_fps_hint();   // the Custom box (main page)
    SetWindowTextW(item(ID_ADV), adv ? L"Back" : L"Advanced");
    InvalidateRect(g_wnd, nullptr, TRUE);
}

static void create_controls() {
    g_tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                            CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, g_wnd, nullptr,
                            GetModuleHandleW(nullptr), nullptr);
    SendMessageW(g_tip, TTM_SETMAXTIPWIDTH, 0, S(360));
    SendMessageW(g_tip, TTM_SETDELAYTIME, TTDT_AUTOPOP, 30000);

    // Logical px. Header; two columns (the main page: Picture + World | Options + QoL Fixes; the Advanced page in the
    // same place); PLAY; a row of links; the status line.
    const int L = 18, W = 280, GAP = 24, X = L + 96, CW = W - 96;   // left edge, column, gap, dropdowns, their width
    const int CL = L + W + GAP, FW = 2 * W + GAP, C2 = CL + W / 2;
    const int y0 = HEADER_H + 16;
    g_sections.clear();
    g_page_main.clear();
    g_page_adv.clear();
    g_ring_ids = {ID_EASY, ID_OMNIROLL, ID_MANA};
    g_links = {ID_ADV, ID_CONTROLS, ID_FOLDERS, ID_UPDATE, ID_REPORT};
    auto main_ = [](HWND h) { g_page_main.push_back(GetDlgCtrlID(h)); return h; };
    auto adv_ = [](HWND h) { g_page_adv.push_back(GetDlgCtrlID(h)); return h; };

    add(WC_BUTTONW, L"", BS_PUSHBUTTON, ID_WMIN, WIN_W - 70, 6, 30, 24, L"Minimise");
    add(WC_BUTTONW, L"", BS_PUSHBUTTON, ID_WCLOSE, WIN_W - 38, 6, 30, 24, L"Close");

    // --- main page: left ---
    int y = y0;
    g_sections.push_back({L"Picture", L, y, W, false});
    y += 28;
    main_(label(L"Frame rate", L, y + 3, 92, 20, 900));
    HWND c = main_(add(WC_COMBOBOXW, nullptr, CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, ID_FPS, X, y, CW, 200,
                       L"How many frames a second the game runs at. The game runs at real speed at every choice."));
    for (const wchar_t* t : {L"Auto (even for your screen)", L"30 fps (the original)", L"50 fps (100 Hz screens)",
                             L"60 fps", L"Unlimited (up to 240)", L"Custom..."})
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)t);
    add(WC_EDITW, nullptr, WS_BORDER | WS_TABSTOP | ES_NUMBER | ES_CENTER, ID_CUSTOM, X + 132, y + 1, 52, 22,
        L"Any whole number from 31 to 240, e.g. 72 or 144 on a 144 Hz screen. Smoothest when your screen's "
        L"refresh rate is a multiple of it.");
    ShowWindow(label(L"", 0, 0, 1, 1, ID_FPS_HINT), SW_HIDE);   // its text goes into the Frame rate tooltip
    y += 30;
    main_(label(L"Resolution", L, y + 3, 92, 20, 901));
    c = main_(add(WC_COMBOBOXW, nullptr, CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, ID_RES, X, y, CW, 200,
                  L"Renders the game at a multiple of its own 1280x720: much sharper, at no cost on the CPU side. "
                  L"1.5x matches a 1080p screen; a mid-range GPU handles 2x easily. The picture always fills the window "
                  L"at 16:9."));
    for (const wchar_t* t : {L"1x  1280x720", L"1.25x  1600x900", L"1.5x  1920x1080", L"2x  2560x1440", L"3x  3840x2160",
                             L"4x  5120x2880"})
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)t);
    y += 38;
    g_sections.push_back({L"World", L, y, W, false});
    y += 28;
    main_(label(L"Game", L, y + 3, 92, 20, 902));
    main_(add(WC_COMBOBOXW, nullptr, CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, ID_GAME0, X, y, CW, 200,
              L"Which copy of the game to play. Normal: your game as on the disc. PC Remaster: the \"Demon's Souls PC "
              L"Remaster\" mod by fromsoftserve (game_remaster; install it with tools\\install_remaster.py, see README.md). "
              L"My models: the copy with your imported models (game_mod, made by tools\\flver_tool.py import). Boss rush: a "
              L"new character starts in the Nexus with 7,000 souls; each archstone takes you to its world's next boss, a "
              L"timer runs from the first boss fog to King Allant. Its own saves (bossrush\\)."));
    y += 30;
    main_(label(L"Language", L, y + 3, 92, 20, 903));
    main_(add(WC_COMBOBOXW, nullptr, CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, ID_LANG, X, y, CW, 200,
              L"The game's language. English; on the European disc also its French, German, Spanish and Italian; and "
              L"translations made by players (translations folder), which PLAY puts into your game files the first time "
              L"(the original files are kept and go back when you pick another language)."));
    y += 30;
    label(L"Boss rush souls", L, y + 3, 92, 20, ID_BRSOULS_LBL);   // shown with Boss rush only (sync_brsouls)
    c = add(WC_COMBOBOXW, nullptr, CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, ID_BRSOULS, X, y, 120, 200,
            L"Boss rush only: every enemy and boss gives this many times its souls (picking up your bloodstain gives back "
            L"what you lost). The timer shows it when it is not 1x, for videos and runs.");
    for (const wchar_t* t : {L"1x souls", L"2x souls", L"3x souls", L"5x souls", L"10x souls"})
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)t);
    y += 30;
    const int yl = y;

    // --- main page: right ---
    y = y0;
    g_sections.push_back({L"Options", CL, y, W, false});
    y += 28;
    main_(add(WC_BUTTONW, L"Fullscreen", BS_AUTOCHECKBOX | WS_TABSTOP | WS_GROUP, ID_FULLSCREEN, CL, y, 130, 22,
              L"Start in borderless fullscreen. Alt+Enter or F11 switches in the game."));
    main_(add(WC_BUTTONW, L"God mode (F9)", BS_AUTOCHECKBOX | WS_TABSTOP, ID_GOD, C2, y, 140, 22,
              L"You cannot die and HP, MP and stamina stay full. F9 turns it on and off in the game."));
    y += 26;
    main_(add(WC_BUTTONW, L"Movies", BS_AUTOCHECKBOX | WS_TABSTOP, ID_MOVIES, CL, y, 130, 22,
              L"The title logo, intro, story and ending movies. Untick to skip them."));
    main_(add(WC_BUTTONW, L"G-Sync screen", BS_AUTOCHECKBOX | WS_TABSTOP, ID_VRR, C2, y, 140, 22,
              L"Tick this if your monitor has G-Sync, FreeSync or another variable refresh rate (and it is on). The game "
              L"then lets the monitor follow its frames: 60 fps is smooth at any refresh rate. Without such a monitor "
              L"leave it off: the picture would tear."));
    y += 26;
    main_(add(WC_BUTTONW, L"Skip the intro", BS_AUTOCHECKBOX | WS_TABSTOP, ID_SKIPINTRO, CL, y, 140, 22,
              L"Straight to PRESS START: confirms the autosave notice, fast-forwards the logos and skips the opening "
              L"movie, so the game starts at the title screen in a few seconds. The story movies later on still play."));
    main_(add(WC_BUTTONW, L"Power saving (laptops)", BS_AUTOCHECKBOX | WS_TABSTOP, ID_POWERSAVE, C2, y, 150, 22,
              L"For laptops: the game lets an idle helper thread sleep instead of keeping a CPU core busy, so it runs "
              L"cooler and quieter. Up to about 6% fewer frames in the heaviest areas. Desktop PCs don't need it."));
    y += 32;
    g_rings = RECT{CL, y, CL + W, y + 84};
    main_(add(WC_BUTTONW, L"Easy mode (F7)", BS_AUTOCHECKBOX | WS_TABSTOP | WS_GROUP, ID_EASY, CL + 10, y + 30, 126, 22,
              L"Attacks that hit you take half as much HP. Falls, lava and poison may still do full damage. "
              L"F7 turns it on and off in the game (Windows); with god mode also on, god mode wins."));
    main_(add(WC_BUTTONW, L"OmniRoll", BS_AUTOCHECKBOX | WS_TABSTOP, ID_OMNIROLL, C2, y + 30, 124, 22,
              L"Rolls follow the stick: locked on, you roll exactly where the stick points instead of in one of 4 "
              L"directions; unlocked diagonal rolls no longer go the mirrored way. Stamina, i-frames and roll speed stay "
              L"the game's own. \"Omnidirectional Roll\" by hamzafallahi (Nexus Mods, Demon's Souls mod 192), built into "
              L"the port."));
    main_(add(WC_BUTTONW, L"Mana regen", BS_AUTOCHECKBOX | WS_TABSTOP, ID_MANA, CL + 10, y + 56, 126, 22,
              L"You slowly get MP back over time (3 MP a second of game time), like a mana-regenerating ring that is always on. DES_MANA_REGEN_RATE in Extra settings changes the rate (1-600 MP a minute)."));
    y += 84;
    const int yr = y;

    // --- main page: Co-op, across both columns (docs/COOP.md) ---
    y = std::max(yl, yr) + 8;
    g_sections.push_back({L"Co-op", L, y, FW, false});
    y += 28;
    const int CR = FW - (X - L);   // the row's width right of the labels
    g_coop_x = X;
    g_coop_rw = CR;
    main_(label(L"Co-op", L, y + 3, 92, 20, ID_COOP_LBL));
    c = main_(add(WC_COMBOBOXW, nullptr, CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, ID_COOP, X, y, 150, 200,
                  L"Seamless co-op with a friend who also has this port and the game. Host: they join your world (start "
                  L"first). Join: you play in theirs. It always plays the normal game from the game folder, with saves of "
                  L"its own (coop\\gamedata, a copy of your saves the first time), so your own saves are never touched. "
                  L"Not with Boss rush."));
    for (const wchar_t* t : {L"Off", L"Host my world", L"Join a friend"})
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)t);
    // the Join box and the host's addresses share the place right of the choice; sync_coop shows one of them
    c = add(WC_EDITW, nullptr, WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, ID_COOP_JOIN, X + 156, y + 1, CR - 156, 22,
            L"The host's join code (four words; spaces instead of dashes are fine), shown by their launcher. Or an "
            L"IPv4 address: e.g. 192.168.1.20 on the same Wi-Fi / network, or their Tailscale address (100.x.y.z); "
            L"not IPv6. A name works too. Add :port only if the host's router forwards another outside port to 36100.");
    SendMessageW(c, EM_SETLIMITTEXT, 255, 0);
    SendMessageW(c, EM_SETCUEBANNER, TRUE, (LPARAM)L"Join code or address");
    // Host: "Same Wi-Fi:" and this PC's own address(es), for a friend on the same network
    static const wchar_t* lan_tip =
        L"This PC's address(es) on your own network: a friend on the same Wi-Fi / network picks Join and types one "
        L"(the first is the usual one at home). A Tailscale / ZeroTier address works from anywhere. Click and Ctrl+C "
        L"to copy. A friend over the internet types the join code below instead.";
    add(L"STATIC", L"Same Wi-Fi:", SS_LEFT | SS_NOTIFY, ID_COOP_LANLBL, X + 156, y + 4, 70, 18, lan_tip);
    add(WC_EDITW, nullptr, WS_BORDER | ES_READONLY | ES_AUTOHSCROLL, ID_COOP_ADDR, X + 156 + 72, y + 1, CR - 156 - 72, 22,
        lan_tip);
    y += 30;
    add(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, ID_COOP_HINT, X, y, CR, 18);   // one line
    // Host only, in the hint's place (sync_coop shows one or the other): the join code made from the router's
    // public address, and a Copy button; or, when hosting over the internet cannot work, the role swap (show_net)
    static const wchar_t* net_tip =
        L"Your join code, made from your router's internet address: a friend over the internet picks Join and types "
        L"it. (show_net puts the tooltip for what the line shows in place of this one.)";
    add(L"STATIC", L"Internet:", SS_LEFT | SS_NOTIFY, ID_COOP_NETLBL, X, y, 56, 18, net_tip);
    add(WC_EDITW, nullptr, ES_READONLY | ES_AUTOHSCROLL, ID_COOP_NET, X + 64, y, 220, 18, net_tip);
    add(WC_BUTTONW, L"Copy", BS_PUSHBUTTON | WS_TABSTOP, ID_COOP_COPY, X + 290, y - 2, 56, 22, net_tip);   // show_net
    add(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS | SS_NOTIFY, ID_COOP_NETNOTE, X + 58, y, CR - 58, 18, net_tip);
    y += 24;
    const int yc = y;

    // --- Advanced page (same place) ---
    y = y0;
    g_sections.push_back({L"Advanced", L, y, FW, true});
    y += 28;
    const int A2 = L + FW / 2;
    adv_(add(WC_BUTTONW, L"Sharper shadows (with a higher resolution)", BS_AUTOCHECKBOX | WS_TABSTOP | WS_GROUP, ID_SHADOW,
             L, y, 280, 22, L"Also renders the 2048x2048 shadow map at the higher resolution (more GPU work)."));
    adv_(add(WC_BUTTONW, L"Keys by letter", BS_AUTOCHECKBOX | WS_TABSTOP, ID_LETTER, A2, y, 280, 22,
             L"Keys go by position (ZQSD on AZERTY moves like WASD). Tick this to go by the letter printed on the key."));
    y += 26;
    adv_(add(WC_BUTTONW, L"Record frame timing (F8)", BS_AUTOCHECKBOX | WS_TABSTOP, ID_RECORD, L, y, 280, 22,
             L"Records frame timing while you play (about 25 MB an hour, no visible cost). Press F8 right after a "
             L"stutter; \"Report a problem\" packs it up for a GitHub issue."));
    adv_(add(WC_BUTTONW, L"Keep my build after updates", BS_AUTOCHECKBOX | WS_TABSTOP, ID_NOREBUILD, A2, y, 280, 22,
             L"After an update, Play normally rebuilds the game first (only what changed). Tick this to play the build "
             L"you already have instead; the update's fixes then wait until you run BUILD.bat. An old build with new "
             L"files can misbehave (e.g. a black screen with movies on)."));
    y += 26;
    adv_(add(WC_BUTTONW, L"Pin to the fastest CPU cores", BS_AUTOCHECKBOX | WS_TABSTOP, ID_PIN, L, y, 280, 22,
             L"On CPUs with two core groups (e.g. Ryzen X3D) the game runs on the group with the biggest cache. "
             L"Untick if your system manages that itself."));
    adv_(add(WC_BUTTONW, L"Smooth GPU power (if your PC switches off)", BS_AUTOCHECKBOX | WS_TABSTOP, ID_GPUWARM, A2, y, 290,
             22,
             L"Only if your PC switches itself off (or restarts) while the port runs but not in other games. The port's "
             L"GPU work comes in short bursts, and a big graphics card jumping between idle and full power many times a "
             L"second can trip a power supply. This fills the gaps with light GPU work so the power draw stays steady. "
             L"No change to the picture or the frame rate; the card draws more power and runs warmer. If it still "
             L"happens, put LD_GPU_WARM=3 in Extra settings."));
    y += 26;
    adv_(add(WC_BUTTONW, L"Dump textures (for texture packs)", BS_AUTOCHECKBOX | WS_TABSTOP, ID_DUMP, L, y, 280, 22,
             L"Saves every texture the game draws to textures\\dump, for texture packs. Replacements in "
             L"textures\\replace always load. May stutter a little in new areas."));
    y += 34;
    // The picture options: two columns of label + dropdown
    g_sections.push_back({L"Picture filters", L, y, FW, true});
    y += 28;
    for (int i = 0; i < 8; i++) {
        const PicOpt& p = PICS[i];
        const int x = (i & 1) ? A2 : L, yy = y + (i / 2) * 30;
        adv_(label(p.label, x, yy + 3, 110, 20, ID_PIC_LBL0 + i));
        HWND cb = adv_(add(WC_COMBOBOXW, nullptr, CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, ID_PIC0 + i, x + 112, yy, 150,
                           200, p.tip));
        for (int k = 0; k < p.n; k++) SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)p.names[k]);
    }
    y += 4 * 30 + 8;
    adv_(label(L"Extra settings", L, y + 3, 92, 20, 904));
    adv_(add(WC_EDITW, nullptr, WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, ID_EXTRA, X, y, FW - (X - L), 22,
             L"For testing, or when asked in an issue: NAME=value pairs separated by spaces, e.g. LD_PSO_ASYNC=0 "
             L"LD_SWAP_RESIZE=0. They are set last, so they win over the choices above."));
    y += 30;
    const int ya = y;

    // --- PLAY, links, status ---
    y = std::max(yc, ya) + 10;
    c = add(WC_BUTTONW, L"PLAY", BS_DEFPUSHBUTTON | WS_TABSTOP | WS_GROUP, ID_PLAY, L, y, FW, 46);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_font_play, FALSE);
    y += 54;
    struct Link { int id; const wchar_t* text; int w; const wchar_t* tip; };
    const Link links[] = {
        {ID_ADV, L"Advanced", 92, L"Shadows, picture options (anti-aliasing, sharpening, colour), recording, CPU "
                                  L"pinning, texture dumps, keys and Extra settings."},
        {ID_CONTROLS, L"Controls", 92, L"Change the keyboard and mouse keys. The game's button prompts follow them."},
        {ID_FOLDERS, L"Folders \u25b4", 92, L"Saves, logs, recordings, texture and model folders."},
        {ID_UPDATE, L"Check for Updates", 136,
         L"Asks GitHub whether there is a newer version, shows what changed and installs it if you want, then rebuilds "
         L"(BUILD.bat). No git needed: a copy from a release ZIP gets the newest release."},
        {ID_REPORT, L"Report a problem", 128,
         L"Packs your last session (recording, F8 marks, log, PC specs) into a zip and opens a GitHub issue (REPORT.bat)."},
    };
    int lw = 0;
    for (const Link& k : links) lw += k.w;
    int x = L + (FW - lw) / 2;
    for (const Link& k : links) {
        add(WC_BUTTONW, k.text, BS_PUSHBUTTON | WS_TABSTOP, k.id, x, y, k.w, 22, k.tip);
        x += k.w;
    }
    y += 28;
    add(L"STATIC", L"", SS_CENTER, ID_STATUS, L, y, FW, 18);
    g_layout_h = y + 18 + 12;
    show_page(false);
}

static int client_h() { return g_layout_h; }   // create_controls() sets it; the window is sized to it after
static int client_w() { return WIN_W; }

static LRESULT CALLBACK wndproc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_CREATE:
        g_wnd = w;
        create_controls();
        // the window to the height the layout used (no Windows frame: the window is all client area)
        SetWindowPos(w, nullptr, 0, 0, S(client_w()), S(g_layout_h), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        write_controls();
        update_status();
        lang_refresh();
        // Players rarely press Check for updates: a copy without git asks GitHub's releases once at start, in
        // the background, and a newer one shows in the status line (no message box; offline = nothing).
        if (!exists(at(L".git")) && exists(venv_python()) && exists(at(L"setup\\update.py"))) {
            UpdateCheck* c = new UpdateCheck;
            c->zip = c->quiet = true;
            c->py = venv_python();
            HANDLE t = CreateThread(nullptr, 0, check_thread, c, 0, nullptr);
            if (t) CloseHandle(t);
            else delete c;
        }
        return 0;
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        if (g_checkboxes.count(id) && (code == BN_CLICKED || code == BN_DOUBLECLICKED)) {   // owner-drawn: toggle here
            check(id, !checked(id));
            code = BN_CLICKED;
        }
        if (id == ID_WCLOSE) PostMessageW(w, WM_CLOSE, 0, 0);
        else if (id == ID_WMIN) ShowWindow(w, SW_MINIMIZE);
        else if (id == ID_ADV) show_page(!g_adv);
        else if (id == ID_PLAY) on_play();
        else if (id == ID_UPDATE) on_update();
        else if (id == ID_REPORT) run_report(w);
        else if (id == ID_CONTROLS) on_controls();
        else if (id == ID_FOLDERS) on_folders();
        else if (id == ID_FPS && code == CBN_SELCHANGE) {
            update_fps_hint();
            if (SendMessageW(item(ID_FPS), CB_GETCURSEL, 0, 0) == FPS_CUSTOM && !g_adv) {
                SetFocus(item(ID_CUSTOM));
                SendMessageW(item(ID_CUSTOM), EM_SETSEL, 0, -1);
            }
        } else if (id == ID_CUSTOM && code == EN_CHANGE && !g_loading) update_fps_hint();
        else if (id == ID_VRR && code == BN_CLICKED) update_fps_hint();
        else if (id == ID_GAME0 && code == CBN_SELCHANGE) {
            // A copy that is not there is stepped over in the direction of travel (arrow keys, the wheel), so every
            // copy that is there can be reached; the status line says how to get the missing one.
            int g = game_sel();
            if (!game_present(g)) {
                SetWindowTextW(item(ID_STATUS), GAME_MISSING[g]);
                const int dir = g > g_game_last ? 1 : -1;
                int k = g;
                while (k >= 0 && k < GAME_COUNT && !game_present(k)) k += dir;
                g = (k >= 0 && k < GAME_COUNT) ? k : g_game_last;
                SendMessageW(item(ID_GAME0), CB_SETCURSEL, g, 0);
            }
            if (g != g_game_last) {
                g_game_last = g;
                sync_brsouls(g);
                update_coop();    // Co-op is off (greyed out) with Boss rush
                lang_refresh();   // another folder can have other languages (fix 162)
            }
        } else if (id == ID_LANG && code == CBN_SELCHANGE) on_lang_picked();
        else if (id == ID_COOP && code == CBN_SELCHANGE) update_coop();
        else if (id == ID_COOP_COPY && code == BN_CLICKED) copy_join_code();
        // to the Join box only once the choice is made (the list closed), not while arrowing through it
        else if (id == ID_COOP && code == CBN_CLOSEUP) {
            if (coop_sel() == COOP_JOIN && IsWindowVisible(item(ID_COOP_JOIN))) SetFocus(item(ID_COOP_JOIN));
        }
        else if (id == ID_RES && code == CBN_SELCHANGE)
            EnableWindow(item(ID_SHADOW), SendMessageW(item(ID_RES), CB_GETCURSEL, 0, 0) > 0);
        return 0;
    }
    case WM_GAME_DONE: {
        CloseHandle(g_game);
        g_game = nullptr;
        EnableWindow(item(ID_PLAY), TRUE);
        EnableWindow(item(ID_UPDATE), !g_checking);
        SetWindowTextW(item(ID_PLAY), L"PLAY");
        update_status();
        ShowWindow(w, SW_RESTORE);
        SetForegroundWindow(w);
        if (wp != 0) show_crash(w, (DWORD)wp);
        return 0;
    }
    case WM_LANG_LIST: {
        LangListJob* j = (LangListJob*)lp;
        if (j->gen == g_lang_gen) lang_fill(j->list);
        delete j;
        return 0;
    }
    case WM_LANG_LINE: {
        wstring* l = (wstring*)lp;
        g_lang_line = *l;
        delete l;
        if (g_lang_busy) update_status();
        return 0;
    }
    case WM_LANG_DONE: {
        LangPlayJob* j = (LangPlayJob*)lp;
        on_lang_done(j);
        delete j;
        return 0;
    }
    case WM_NET_FOUND: {
        NetFound* r = (NetFound*)lp;
        g_net = *r;
        delete r;
        g_net_known = true;
        g_net_asking = false;
        show_net();   // shows only in Host mode on the main page (sync_coop)
        return 0;
    }
    case WM_UPDATE_CHECKED: {
        UpdateCheck* c = (UpdateCheck*)lp;
        on_update_checked(c);
        delete c;
        return 0;
    }
    case WM_NCCALCSIZE:   // no Windows frame or title bar: the launcher draws its own (paint_window)
        if (wp) return 0;
        break;
    case WM_NCACTIVATE:
        return DefWindowProcW(w, m, wp, -1);   // nothing to repaint in a frame that is not there
    case WM_NCHITTEST: {   // the header is the title bar: drag the window by it
        const LRESULT h = DefWindowProcW(w, m, wp, lp);
        if (h != HTCLIENT) return h;
        POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
        ScreenToClient(w, &p);
        return p.y < S(HEADER_H) ? HTCAPTION : HTCLIENT;
    }
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wp;
        const int id = GetDlgCtrlID((HWND)lp);
        if (id == ID_CUSTOM || id == ID_EXTRA) {   // a text field while disabled / read-only
            SetTextColor(dc, nx::MUTED);
            SetBkColor(dc, nx::FIELD);
            return (LRESULT)g_br_field;
        }
        if (id == ID_COOP_ADDR) {   // read-only: this PC's addresses, in a field (opaque: it scrolls)
            SetTextColor(dc, nx::TEXT);
            SetBkColor(dc, nx::FIELD);
            return (LRESULT)g_br_field;
        }
        if (id == ID_COOP_NET) {   // the join code: a borderless read-only edit, opaque on the window colour
            SetTextColor(dc, nx::BRIGHT);
            SetBkColor(dc, nx::BG);
            return (LRESULT)g_br_bg;
        }
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, id == ID_FPS_HINT || id == ID_STATUS || id == ID_COOP_HINT || id == ID_COOP_NETNOTE ? nx::MUTED
                                                                                                          : nx::TEXT);
        return (LRESULT)g_br_bg;
    }
    case WM_CTLCOLORBTN:   // owner-drawn buttons erase with this before WM_DRAWITEM (else a light flash)
        return (LRESULT)(g_ring_ids.count(GetDlgCtrlID((HWND)lp)) ? g_br_panel : g_br_bg);
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        HDC dc = (HDC)wp;
        SetTextColor(dc, nx::BRIGHT);
        SetBkColor(dc, nx::FIELD);
        return (LRESULT)g_br_field;
    }
    case WM_DRAWITEM: {
        const DRAWITEMSTRUCT* d = (const DRAWITEMSTRUCT*)lp;
        if (d->CtlType != ODT_BUTTON) break;
        draw_button(d);
        return TRUE;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps);
        RECT rc;
        GetClientRect(w, &rc);
        paint_window(dc, rc);
        EndPaint(w, &ps);
        return 0;
    }
    case WM_CLOSE:
        if (g_lang_busy) {   // an install cut off halfway would leave the game folder half translated
            MessageBoxW(w, L"The game's language is being put in place (the line at the bottom shows how far). "
                           L"Close the launcher when it is done.", L"Language", MB_ICONINFORMATION);
            return 0;
        }
        read_controls();
        save_settings();
        DestroyWindow(w);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

static HFONT make_font(int pt_scale_pct, bool bold) {
    NONCLIENTMETRICSW nm{};
    nm.cbSize = sizeof nm;
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0);
    LOGFONTW lf = nm.lfMessageFont;
    lf.lfHeight = MulDiv(lf.lfHeight, pt_scale_pct, 100);
    if (bold) lf.lfWeight = FW_BOLD;
    return CreateFontIndirectW(&lf);
}
// Georgia (every Windows has it) for the title, the section titles and PLAY.
static HFONT make_serif(int pt_scale_pct) {
    NONCLIENTMETRICSW nm{};
    nm.cbSize = sizeof nm;
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0);
    LOGFONTW lf = nm.lfMessageFont;
    lf.lfHeight = MulDiv(lf.lfHeight, pt_scale_pct, 100);
    lf.lfWeight = FW_NORMAL;
    lf.lfQuality = CLEARTYPE_QUALITY;
    wcscpy_s(lf.lfFaceName, L"Georgia");
    return CreateFontIndirectW(&lf);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int show) {
    if (!find_root()) {
        MessageBoxW(nullptr, L"Put DemonsSoulsLauncher.exe in the Demon's Souls folder, next to PLAY.bat.",
                    L"Demon's Souls", MB_ICONERROR);
        return 1;
    }
    if (follow_move()) return 0;   // the game was installed in another folder (MOVED_TO.txt): that launcher
    g_ini = at(L"launcher.ini");
    load_settings();

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool play_now = false;
    for (int i = 1; i < argc; ++i)
        if (!_wcsicmp(argv[i], L"--play")) play_now = true;
    LocalFree(argv);

    // --play: no window, the saved settings; a crash still gets its message.
    if (play_now) {
        if (!can_play(nullptr, g_set)) return 1;
        LangEnv lang;   // the language first, as Play in the window (fix 162)
        wstring err;
        bool ok = lang_prepare(game_dir(g_set.game), g_set.lang, lang_console_line, nullptr, &lang, &err);
        if (g_con) {   // the console was only for the progress (the reason of a failure is in the message below)
            if (g_con != INVALID_HANDLE_VALUE) CloseHandle(g_con);
            FreeConsole();
        }
        if (!ok) {
            MessageBoxW(nullptr, (L"Could not change the game's language, so the game was not started:\n\n" + err).c_str(),
                        L"Demon's Souls", MB_ICONWARNING);
            return 1;
        }
        HANDLE h = start_game(g_set, &lang);
        if (!h) return 1;
        WaitForSingleObject(h, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(h, &code);
        CloseHandle(h);
        if (code) show_crash(nullptr, code);
        return (int)code;
    }

    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES};
    InitCommonControlsEx(&icc);
    ULONG_PTR gdip = 0;
    Gdiplus::GdiplusStartupInput gsi;
    Gdiplus::GdiplusStartup(&gdip, &gsi, nullptr);
    // The banner is the game's own ICON0.PNG from your copy of the game (none ships with this repo).
    wstring icon = at(L"game\\PS3_GAME\\ICON0.PNG");
    if (exists(icon)) {
        g_banner = Gdiplus::Bitmap::FromFile(icon.c_str());
        if (g_banner && g_banner->GetLastStatus() != Gdiplus::Ok) { delete g_banner; g_banner = nullptr; }
    }

    HDC sdc = GetDC(nullptr);
    g_dpi = GetDeviceCaps(sdc, LOGPIXELSY);
    ReleaseDC(nullptr, sdc);
    g_hz = refresh_hz();
    g_font = make_font(100, false);
    g_font_big = make_font(150, true);
    g_font_title = make_serif(270);
    g_font_serif = make_serif(125);
    g_font_play = make_serif(185);
    g_br_bg = CreateSolidBrush(nx::BG);
    g_br_panel = CreateSolidBrush(nx::PANEL);
    g_br_field = CreateSolidBrush(nx::FIELD);

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = g_br_bg;
    wc.lpszClassName = L"DemonsSoulsLauncher";
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    RegisterClassExW(&wc);

    // WS_CAPTION / WS_SYSMENU / WS_MINIMIZEBOX keep what a window does (taskbar minimise, Alt+F4, Aero snap, the
    // shadow); WM_NCCALCSIZE takes the frame away, so the window is exactly its client area.
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r{0, 0, S(client_w()), S(client_h())};
    HWND w = CreateWindowExW(0, wc.lpszClassName, L"Demon's Souls - PC port launcher", style, CW_USEDEFAULT,
                             CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    if (!w) return 1;
    if (HMODULE dwm = LoadLibraryW(L"dwmapi.dll")) {   // a dark title bar in the theme's colours (Windows 10 / 11)
        typedef HRESULT(WINAPI * SetAttr)(HWND, DWORD, LPCVOID, DWORD);
        if (SetAttr set = (SetAttr)(void*)GetProcAddress(dwm, "DwmSetWindowAttribute")) {
            const BOOL dark = TRUE;
            const COLORREF caption = nx::BG, text = nx::TEXT;
            set(w, 20, &dark, sizeof dark);            // DWMWA_USE_IMMERSIVE_DARK_MODE
            set(w, 35, &caption, sizeof caption);      // DWMWA_CAPTION_COLOR (Windows 11)
            set(w, 36, &text, sizeof text);            // DWMWA_TEXT_COLOR (Windows 11)
            const int round = 2;                       // DWMWCP_ROUND
            const COLORREF edge = nx::PANEL_EDGE;
            set(w, 33, &round, sizeof round);          // DWMWA_WINDOW_CORNER_PREFERENCE (Windows 11)
            set(w, 34, &edge, sizeof edge);            // DWMWA_BORDER_COLOR (Windows 11)
        }
    }
    ShowWindow(w, show);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {   // Enter on a focused button presses that button
            const int f = GetDlgCtrlID(GetFocus());
            if (GetParent(GetFocus()) == w && (g_links.count(f) || f == ID_WMIN || f == ID_WCLOSE)) {
                SendMessageW(GetFocus(), BM_CLICK, 0, 0);
                continue;
            }
        }
        if (IsDialogMessageW(w, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    delete g_banner;
    Gdiplus::GdiplusShutdown(gdip);
    return 0;
}
