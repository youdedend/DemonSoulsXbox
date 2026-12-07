// ui_model.h -- the 10-foot shell's state, with no Windows or WinRT in it.
//
// Everything the setup screen decides lives here: which tab is up, where the
// focus is, how far each panel is scrolled, what the game-image scan means
// (READY / ENCRYPTED / NOT FOUND), what each File Scanner row says, and what a
// controller press does. The D3D12 renderer (ui_d3d12.cpp) only draws what
// this file describes, and the shell (XboxShell.cpp) only feeds it scan
// results, hardware facts and button presses. That split is what makes the
// navigation and the EBOOT classification unit-testable on any host
// (xbox/ui/tests/test_ui_model.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "ui_guide.h"

namespace xbox::ui {

/* ------------------------------------------------------------------ tabs */

enum class Tab : int { Home = 0, Guide = 1, Scanner = 2, Logs = 3 };
constexpr int kTabCount = 4;

/* Tab labels as drawn in the top bar. UTF-8 is written as byte escapes so the
 * source is the same under every MSVC code page. */
inline const char* TabTitle(Tab t) {
    switch (t) {
    case Tab::Home:    return "1. Home";
    case Tab::Guide:   return "2. Install Guide";
    case Tab::Scanner: return "3. File Scanner";
    case Tab::Logs:    return "4. System & Logs";
    }
    return "?";
}

/* "DEMON'S SOULS \xE2\x80\x94 XBOX EDITION" (em dash, UTF-8). */
inline const char* AppTitle() { return "DEMON'S SOULS \xE2\x80\x94 XBOX EDITION"; }

/* The bottom hint bar. Always visible; the text is part of the spec. */
inline const char* HintBar() {
    return "[LB/RB] Switch Tab   [D-Pad] Navigate / Scroll   [A] Select   [X] Rescan USB   [B] Back";
}

/* ------------------------------------------------------------ input */

/* One bit per logical control. The shell maps pads and keys onto these. */
enum : uint32_t {
    kBtnA     = 1u << 0,
    kBtnB     = 1u << 1,
    kBtnX     = 1u << 2,
    kBtnLB    = 1u << 3,
    kBtnRB    = 1u << 4,
    kBtnUp    = 1u << 5,
    kBtnDown  = 1u << 6,
    kBtnLeft  = 1u << 7,
    kBtnRight = 1u << 8,
};
constexpr int kBtnCount = 9;

enum class Action { None, TabPrev, TabNext, Up, Down, Left, Right, Select, Rescan, Back };

inline Action ActionForBit(uint32_t bit) {
    switch (bit) {
    case kBtnA:     return Action::Select;
    case kBtnB:     return Action::Back;
    case kBtnX:     return Action::Rescan;
    case kBtnLB:    return Action::TabPrev;
    case kBtnRB:    return Action::TabNext;
    case kBtnUp:    return Action::Up;
    case kBtnDown:  return Action::Down;
    case kBtnLeft:  return Action::Left;
    case kBtnRight: return Action::Right;
    default:        return Action::None;
    }
}

/* Turns held-button masks into presses: a press on the leading edge, then
 * auto-repeat for the four directions (first repeat after 400 ms, then every
 * 120 ms) so a held D-Pad or stick scrolls a long guide smoothly. Other
 * buttons never repeat. Time is milliseconds from any monotonic clock. */
class InputRouter {
public:
    uint32_t Update(uint32_t held, uint64_t nowMs) {
        uint32_t presses = 0;
        for (int i = 0; i < kBtnCount; i++) {
            const uint32_t bit = 1u << i;
            const bool down = (held & bit) != 0;
            if (down && !(prev_ & bit)) {
                presses |= bit;
                next_[i] = nowMs + 400;
            } else if (down && IsDirection(bit) && nowMs >= next_[i]) {
                presses |= bit;
                next_[i] = nowMs + 120;
            }
        }
        prev_ = held;
        return presses;
    }

private:
    static bool IsDirection(uint32_t bit) {
        return bit == kBtnUp || bit == kBtnDown || bit == kBtnLeft || bit == kBtnRight;
    }
    uint32_t prev_ = 0;
    uint64_t next_[kBtnCount] = {};
};

/* Left-stick to D-Pad: a deflection past 0.6 counts as the matching direction. */
inline uint32_t StickToMask(float x, float y) {
    uint32_t m = 0;
    const float t = 0.6f;
    if (y > t) m |= kBtnUp;
    if (y < -t) m |= kBtnDown;
    if (x < -t) m |= kBtnLeft;
    if (x > t) m |= kBtnRight;
    return m;
}

/* ---------------------------------------------------- game-image scan */

enum class GameStatus { Ready, Encrypted, NotFound };

enum class RootVerdict { Accessible, NotFound, AccessDenied, Unknown };

/* Maps the GetLastError() of a root probe onto what the File Scanner shows.
 * 0 is reachable. 2 and 3 (file or path not found) mean the root is absent.
 * 5 is ERROR_ACCESS_DENIED, the one that needs the Install Guide's ACL step. */
inline RootVerdict RootVerdictFromError(uint32_t win32Error) {
    switch (win32Error) {
    case 0: return RootVerdict::Accessible;
    case 2:
    case 3: return RootVerdict::NotFound;
    case 5: return RootVerdict::AccessDenied;
    default: return RootVerdict::Unknown;
    }
}

enum class EbootVerdict { ValidElf, EncryptedSelf, Unknown };

/* The first four bytes decide the format. 7F 45 4C 46 is an ELF the PPU
 * loader can run. 53 43 45 00 ("SCE" + NUL) is an encrypted SELF that has to
 * be decrypted first. Anything else is not a game image. */
inline EbootVerdict ClassifyMagic(const uint8_t m[4]) {
    if (m[0] == 0x7F && m[1] == 'E' && m[2] == 'L' && m[3] == 'F') return EbootVerdict::ValidElf;
    if (m[0] == 'S' && m[1] == 'C' && m[2] == 'E' && m[3] == 0x00) return EbootVerdict::EncryptedSelf;
    return EbootVerdict::Unknown;
}

struct RootProbe {
    std::string label;      /* "E:\\", "D:\\DevelopmentFiles", "LocalState", "USB" */
    std::string path;
    RootVerdict verdict = RootVerdict::Unknown;
    uint32_t    error   = 0;
};

struct EbootCandidate {
    std::string  path;
    uint64_t     size = 0;
    uint8_t      magic[4] = { 0, 0, 0, 0 };
    EbootVerdict verdict = EbootVerdict::Unknown;
};

struct ScanResult {
    std::vector<RootProbe>      roots;
    std::vector<EbootCandidate> candidates;   /* in scan order */
    GameStatus  status = GameStatus::NotFound;
    std::string readyPath;       /* first ValidElf candidate */
    std::string encryptedPath;   /* first EncryptedSelf candidate, when no ELF */
    std::string titleId;         /* from PARAM.SFO beside the chosen image */
};

/* Picks the status from the candidates. An ELF always beats a SELF, so a
 * decrypted EBOOT.elf next to an encrypted EBOOT.BIN launches. Only when no
 * ELF exists is the encrypted image reported (ENCRYPTED, not NOT FOUND). */
inline void ClassifyScan(ScanResult& s) {
    s.status = GameStatus::NotFound;
    s.readyPath.clear();
    s.encryptedPath.clear();
    for (auto const& c : s.candidates)
        if (c.verdict == EbootVerdict::ValidElf) { s.readyPath = c.path; break; }
    if (!s.readyPath.empty()) { s.status = GameStatus::Ready; return; }
    for (auto const& c : s.candidates)
        if (c.verdict == EbootVerdict::EncryptedSelf) { s.encryptedPath = c.path; break; }
    if (!s.encryptedPath.empty()) s.status = GameStatus::Encrypted;
}

/* PARAM.SFO sits two folders above the image: PS3_GAME\USRDIR\EBOOT.BIN ->
 * PS3_GAME\PARAM.SFO. Accepts either slash. Empty when the path is too short. */
inline std::string ParamSfoPathFor(std::string const& eboot) {
    size_t end = eboot.size();
    for (int up = 0; up < 2; up++) {
        size_t sep = eboot.find_last_of("\\/", end == 0 ? 0 : end - 1);
        if (sep == std::string::npos || sep == 0) return std::string();
        end = sep;
    }
    return eboot.substr(0, end) + "\\PARAM.SFO";
}

inline uint32_t ReadLe32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint16_t ReadLe16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }

/* Reads TITLE_ID from a PARAM.SFO image. Format: "\0PSF" header, an index of
 * 16-byte entries (key offset, type, length, max length, data offset), then
 * NUL-terminated keys and the values. Returns "" for anything malformed, so a
 * corrupt file costs the title id and nothing else. */
inline std::string ParseSfoTitleId(std::vector<uint8_t> const& b) {
    if (b.size() < 20) return std::string();
    if (!(b[0] == 0x00 && b[1] == 'P' && b[2] == 'S' && b[3] == 'F')) return std::string();
    const uint32_t keyTable  = ReadLe32(&b[8]);
    const uint32_t dataTable = ReadLe32(&b[12]);
    const uint32_t count     = ReadLe32(&b[16]);
    for (uint32_t i = 0; i < count; i++) {
        const size_t e = 20 + (size_t)i * 16;
        if (e + 16 > b.size()) break;
        const uint16_t keyOff  = ReadLe16(&b[e]);
        const uint32_t dataLen = ReadLe32(&b[e + 4]);
        const uint32_t dataOff = ReadLe32(&b[e + 12]);
        const size_t k = (size_t)keyTable + keyOff;
        if (k >= b.size()) continue;
        std::string key;
        for (size_t j = k; j < b.size() && b[j] != 0; j++) key.push_back((char)b[j]);
        if (key != "TITLE_ID") continue;
        const size_t d = (size_t)dataTable + dataOff;
        if (d >= b.size()) return std::string();
        std::string val;
        for (size_t j = d; j < b.size() && j < d + dataLen && b[j] != 0; j++) val.push_back((char)b[j]);
        return val;
    }
    return std::string();
}

/* ------------------------------------------------------- hardware */

struct HardwareInfo {
    std::string tier     = "Xbox (unknown)";   /* TierName() */
    std::string adapter  = "not created yet";  /* DXGI adapter description */
    uint32_t    width    = 1920;
    uint32_t    height   = 1080;
    uint32_t    refreshHz = 0;                 /* 0 = not reported */
    uint32_t    ramBudgetMiB = 0;
    std::string logPath;
    bool        safeMode = false;
};

/* ----------------------------------------------------------- rows */

enum class Tone { Heading, Body, Muted, Good, Warn, Bad, Accent };

struct Row {
    Tone        tone = Tone::Body;
    std::string text;
};

inline std::string FormatSize(uint64_t bytes) {
    char buf[64];
    if (bytes >= 1024ull * 1024ull * 1024ull)
        std::snprintf(buf, sizeof buf, "%.2f GiB", bytes / (1024.0 * 1024.0 * 1024.0));
    else if (bytes >= 1024ull * 1024ull)
        std::snprintf(buf, sizeof buf, "%.1f MiB", bytes / (1024.0 * 1024.0));
    else
        std::snprintf(buf, sizeof buf, "%llu bytes", (unsigned long long)bytes);
    return buf;
}

/* File Scanner: every probed root with its status and, when it matters, the
 * exact fix; then each EBOOT candidate with its magic verdict. */
inline std::vector<Row> BuildScannerRows(ScanResult const& s) {
    std::vector<Row> rows;
    rows.push_back({ Tone::Heading, "Storage roots" });
    for (auto const& r : s.roots) {
        switch (r.verdict) {
        case RootVerdict::Accessible:
            rows.push_back({ Tone::Good, "Accessible     " + r.label + "  " + r.path });
            break;
        case RootVerdict::NotFound:
            rows.push_back({ Tone::Muted, "Not Found      " + r.label + "  " + r.path });
            break;
        case RootVerdict::AccessDenied:
            rows.push_back({ Tone::Bad, "Access Denied (GetLastError=5)  " + r.label + "  " + r.path });
            rows.push_back({ Tone::Muted,
                "    Fix: give ALL APPLICATION PACKAGES Full Control on that folder (Install Guide, chapter 3)." });
            break;
        case RootVerdict::Unknown:
            rows.push_back({ Tone::Warn, "Unknown error " + std::to_string(r.error) + "  " + r.label + "  " + r.path });
            break;
        }
    }
    rows.push_back({ Tone::Heading, "Game images" });
    if (s.candidates.empty()) {
        rows.push_back({ Tone::Muted, "No EBOOT.BIN or EBOOT.elf in any reachable root (3 folders deep)." });
    }
    for (auto const& c : s.candidates) {
        rows.push_back({ Tone::Body, c.path + "   " + FormatSize(c.size) });
        switch (c.verdict) {
        case EbootVerdict::ValidElf:
            rows.push_back({ Tone::Good, "    VALID ELF      magic 7F 45 4C 46" });
            break;
        case EbootVerdict::EncryptedSelf:
            rows.push_back({ Tone::Warn, "    ENCRYPTED SELF magic 53 43 45 00 (decrypt to EBOOT.elf)" });
            break;
        case EbootVerdict::Unknown: {
            char hex[64];
            std::snprintf(hex, sizeof hex, "    UNKNOWN FORMAT magic %02X %02X %02X %02X",
                          c.magic[0], c.magic[1], c.magic[2], c.magic[3]);
            rows.push_back({ Tone::Muted, hex });
            break;
        }
        }
    }
    return rows;
}

/* System & Logs: the facts a support report needs, one per row. */
inline std::vector<Row> BuildSystemRows(HardwareInfo const& h) {
    char res[96], ram[64];
    std::snprintf(res, sizeof res, "%u x %u%s", (unsigned)h.width, (unsigned)h.height,
                  h.refreshHz ? "" : "  (refresh not reported)");
    if (h.ramBudgetMiB) std::snprintf(ram, sizeof ram, "%u MiB", (unsigned)h.ramBudgetMiB);
    else                std::snprintf(ram, sizeof ram, "not reported");
    std::vector<Row> rows = {
        { Tone::Body,  "Console        " + h.tier },
        { Tone::Body,  "D3D12 adapter  " + h.adapter },
        { Tone::Body,  std::string("Output         ") + res +
                       (h.refreshHz ? "  @ " + std::to_string(h.refreshHz) + " Hz" : std::string()) },
        { Tone::Body,  std::string("RAM budget     ") + ram },
        { Tone::Body,  "Boot log       " + h.logPath },
    };
    if (h.safeMode)
        rows.push_back({ Tone::Warn, "SAFE MODE: the last launches did not get healthy; lowest preset in use." });
    return rows;
}

/* ------------------------------------------------------------ model */

class UiModel {
public:
    /* Navigation state. */
    Tab tab() const { return tab_; }
    int focus() const { return tab_ == Tab::Guide ? chapter_ : homeFocus_; }
    int guideColumn() const { return guideColumn_; } /* 0 = chapter list, 1 = panel */
    int chapter() const { return chapter_; }
    int scroll(Tab t) const { return scroll_[(int)t]; }
    /* Bumped whenever the focused element changes, so the renderer can
     * restart its focus-ring ease. */
    uint32_t focusRevision() const { return focusRev_; }

    /* The index the focus ring should frame, or -1 when no ring is drawn
     * (the right-hand guide panel scrolls instead of focusing items). */
    int ringIndex() const {
        if (tab_ == Tab::Home) return homeFocus_;
        if (tab_ == Tab::Guide && guideColumn_ == 0) return chapter_;
        return -1;
    }

    /* Data. */
    ScanResult const& scan() const { return scan_; }
    HardwareInfo const& hardware() const { return hw_; }
    std::vector<std::string> const& logTail() const { return log_; }
    GameStatus status() const { return scan_.status; }

    void SetScan(ScanResult s) {
        scan_ = std::move(s);
        if (homeFocus_ > 3) homeFocus_ = 3;
        ClampAll();
    }
    void SetHardware(HardwareInfo h) { hw_ = std::move(h); }
    void SetLogTail(std::vector<std::string> lines) {
        const size_t cap = 40;   /* the last ~40 lines, as specified */
        if (lines.size() > cap) lines.erase(lines.begin(), lines.begin() + (long)(lines.size() - cap));
        log_ = std::move(lines);
        scroll_[(int)Tab::Logs] = MaxScroll(Tab::Logs);   /* follow the tail */
    }
    void SetViewport(Tab t, int visibleRows) {
        viewport_[(int)t] = visibleRows < 1 ? 1 : visibleRows;
        ClampAll();
    }

    /* Labels and status copy, the exact strings the screens show. */
    std::string StatusHeadline() const {
        switch (scan_.status) {
        case GameStatus::Ready:     return "READY";
        case GameStatus::Encrypted: return "ENCRYPTED";
        case GameStatus::NotFound:  return "NOT FOUND";
        }
        return "";
    }
    std::string PrimaryLabel() const {
        return scan_.status == GameStatus::Ready
            ? "[A] Launch Demon's Souls"
            : "[A] Open Step-by-Step Setup Guide";
    }
    std::vector<Row> HomeDetail() const {
        std::vector<Row> rows;
        if (scan_.status == GameStatus::Ready) {
            rows.push_back({ Tone::Good, "Valid ELF image (magic 7F 45 4C 46)" });
            rows.push_back({ Tone::Body, "Path      " + scan_.readyPath });
            rows.push_back({ Tone::Body, "Title ID  " + (scan_.titleId.empty() ? std::string("not in PARAM.SFO") : scan_.titleId) });
        } else if (scan_.status == GameStatus::Encrypted) {
            rows.push_back({ Tone::Accent, "Path      " + scan_.encryptedPath });
            rows.push_back({ Tone::Warn,   "53 43 45 00 (SCE) detected: this image is still encrypted." });
            rows.push_back({ Tone::Body,   "Decrypt it to EBOOT.elf, then copy EBOOT.elf beside it." });
        } else {
            std::string roots = "Scanned: ";
            for (size_t i = 0; i < scan_.roots.size(); i++) {
                if (i) roots += ", ";
                roots += scan_.roots[i].label;
            }
            rows.push_back({ Tone::Bad,  "No EBOOT.BIN or EBOOT.elf was found." });
            rows.push_back({ Tone::Body, roots.empty() ? std::string("Scanned: none") : roots });
            rows.push_back({ Tone::Body, "Copy PS3_GAME\\USRDIR\\EBOOT.BIN into one of them, then press X." });
        }
        return rows;
    }

    /* Rows for the scrolling panels. */
    std::vector<Row> ScannerRows() const { return BuildScannerRows(scan_); }
    std::vector<Row> SystemRows() const { return BuildSystemRows(hw_); }

    int RowCount(Tab t) const {
        switch (t) {
        case Tab::Guide:   return (int)GuideChapters()[(size_t)chapter_].lines.size();
        case Tab::Scanner: return (int)ScannerRows().size();
        case Tab::Logs:    return (int)log_.size();
        case Tab::Home:    return 0;
        }
        return 0;
    }
    int MaxScroll(Tab t) const {
        const int m = RowCount(t) - viewport_[(int)t];
        return m > 0 ? m : 0;
    }

    /* A press. Returns the work the shell must do. Launch and Rescan need the
     * shell (the guest thread, the filesystem); everything else is handled
     * here. */
    enum class Effect { None, Launch, Rescan };

    Effect Apply(Action a) {
        switch (a) {
        case Action::TabPrev: SetTab(Tab(((int)tab_ + kTabCount - 1) % kTabCount)); break;
        case Action::TabNext: SetTab(Tab(((int)tab_ + 1) % kTabCount)); break;
        case Action::Back:
            if (tab_ != Tab::Home) SetTab(Tab::Home);
            break;
        case Action::Rescan:
            return Effect::Rescan;
        case Action::Up:   Move(-1); break;
        case Action::Down: Move(+1); break;
        case Action::Left:
            if (tab_ == Tab::Home) Move(-1);
            else if (tab_ == Tab::Guide) SetColumn(0);
            break;
        case Action::Right:
            if (tab_ == Tab::Home) Move(+1);
            else if (tab_ == Tab::Guide) SetColumn(1);
            break;
        case Action::Select:
            return Select();
        case Action::None:
            break;
        }
        return Effect::None;
    }

    /* Clamped scroll, used by the shell when the focus starts on a new tab. */
    void Scroll(Tab t, int delta) {
        int v = scroll_[(int)t] + delta;
        if (v < 0) v = 0;
        if (v > MaxScroll(t)) v = MaxScroll(t);
        scroll_[(int)t] = v;
    }

private:
    void SetTab(Tab t) {
        if (t == tab_) return;
        tab_ = t;
        if (t == Tab::Home) guideColumn_ = 0;
        focusRev_++;
    }

    void SetColumn(int c) {
        if (guideColumn_ == c) return;
        guideColumn_ = c;
        focusRev_++;
    }

    void Move(int d) {
        if (tab_ == Tab::Home) {
            int v = homeFocus_ + d;
            if (v < 0) v = 0;
            if (v > 3) v = 3;
            if (v != homeFocus_) { homeFocus_ = v; focusRev_++; }
        } else if (tab_ == Tab::Guide && guideColumn_ == 0) {
            int v = chapter_ + d;
            if (v < 0) v = 0;
            if (v > 4) v = 4;
            if (v != chapter_) { chapter_ = v; focusRev_++; scroll_[(int)Tab::Guide] = 0; }
        } else {
            Scroll(tab_, d);
        }
    }

    Effect Select() {
        if (tab_ == Tab::Home) {
            switch (homeFocus_) {
            case 0:
                if (scan_.status == GameStatus::Ready) return Effect::Launch;
                SetTab(Tab::Guide);
                chapter_ = scan_.status == GameStatus::Encrypted ? 1 : 0;   /* Decrypt, or Game Files */
                focusRev_++;
                break;
            case 1: SetTab(Tab::Guide);   break;
            case 2: SetTab(Tab::Scanner); break;
            case 3: SetTab(Tab::Logs);    break;
            }
        } else if (tab_ == Tab::Guide && guideColumn_ == 0) {
            SetColumn(1);
        }
        return Effect::None;
    }

    void ClampAll() {
        for (int t = 0; t < kTabCount; t++) {
            if (scroll_[t] > MaxScroll((Tab)t)) scroll_[t] = MaxScroll((Tab)t);
            if (scroll_[t] < 0) scroll_[t] = 0;
        }
    }

    Tab          tab_ = Tab::Home;
    int          homeFocus_ = 0;      /* Home: the default is the primary action */
    int          chapter_ = 0;        /* Install Guide: the selected chapter */
    int          guideColumn_ = 0;
    int          scroll_[kTabCount] = {};
    int          viewport_[kTabCount] = { 1, 1, 1, 1 };
    uint32_t     focusRev_ = 0;
    ScanResult   scan_;
    HardwareInfo hw_;
    std::vector<std::string> log_;
};

} // namespace xbox::ui
