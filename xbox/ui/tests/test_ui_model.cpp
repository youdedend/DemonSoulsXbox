// Unit tests for the 10-foot shell's state: tab and focus navigation, input
// routing, EBOOT and storage-root classification, PARAM.SFO parsing, the
// File Scanner and System rows, and the Install Guide content.
//
// Run by xbox/ci_check.py, and by hand:
//   g++ -std=c++17 -I<repo> xbox/ui/tests/test_ui_model.cpp -o t && ./t
#include "xbox/ui/ui_model.h"

#include <cstdio>
#include <cstring>

using namespace xbox::ui;

static int failures = 0;
static int checks = 0;

#define CHECK(cond, what)                                                   \
    do {                                                                    \
        ++checks;                                                           \
        if (!(cond)) {                                                      \
            ++failures;                                                     \
            std::printf("  [FAIL] %s  (%s:%d)\n", what, __FILE__, __LINE__); \
        } else {                                                            \
            std::printf("  [PASS] %s\n", what);                             \
        }                                                                   \
    } while (0)

static EbootCandidate Cand(std::string path, uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint64_t size = 1234) {
    EbootCandidate e;
    e.path = std::move(path);
    e.size = size;
    e.magic[0] = a; e.magic[1] = b; e.magic[2] = c; e.magic[3] = d;
    e.magic[4] = 2; e.magic[5] = 2; e.magic[19] = 21;
    e.verdict = ClassifyMagic(e.magic);
    return e;
}

static EbootCandidate Elf(std::string p)  { return Cand(std::move(p), 0x7F, 'E', 'L', 'F'); }
static EbootCandidate Self(std::string p) { return Cand(std::move(p), 'S', 'C', 'E', 0x00); }

/* ---------------------------------------------------------- tab state */
static void TestTabs() {
    std::printf("tabs and focus:\n");
    UiModel m;
    CHECK(m.tab() == Tab::Home, "starts on Home");
    CHECK(m.focus() == 0, "Home starts focused on the primary action");

    const uint32_t homeScreen = m.screenRevision();
    m.Apply(Action::TabNext);
    CHECK(m.tab() == Tab::Guide, "RB moves Home -> Install Guide");
    CHECK(m.screenRevision() != homeScreen, "tab changes expose a screen revision to the input latch");
    m.Apply(Action::TabNext); m.Apply(Action::TabNext);
    CHECK(m.tab() == Tab::Settings, "RB twice more reaches Options");
    m.Apply(Action::TabNext);
    CHECK(m.tab() == Tab::Logs, "RB reaches Debug & Logs");
    m.Apply(Action::TabNext);
    CHECK(m.tab() == Tab::Home, "RB wraps from the last tab to Home");
    m.Apply(Action::TabPrev);
    CHECK(m.tab() == Tab::Logs, "LB wraps from Home back to Debug & Logs");

    m.Apply(Action::Back);
    CHECK(m.tab() == Tab::Home, "B returns to Home from any tab");
    m.Apply(Action::Back);
    CHECK(m.tab() == Tab::Home, "B on Home stays on Home");

    CHECK(std::strcmp(TabTitle(Tab::Home), "1. Home") == 0, "tab 1 label");
    CHECK(std::strcmp(TabTitle(Tab::Guide), "2. Install Guide") == 0, "tab 2 label");
    CHECK(std::strcmp(TabTitle(Tab::Scanner), "3. USB Browser") == 0, "tab 3 label");
    CHECK(std::strcmp(TabTitle(Tab::Settings), "4. Options") == 0, "tab 4 label");
    CHECK(std::strcmp(TabTitle(Tab::Logs), "5. Debug & Logs") == 0, "tab 5 label");
    CHECK(std::strstr(HintBar(), "LB/RB Tabs") != nullptr && std::strstr(HintBar(), "A Select") != nullptr &&
          std::strstr(HintBar(), "B Back") != nullptr,
          "hint bar shows the three controls every screen needs");
}

static void TestHomeFocusAndSelect() {
    std::printf("home focus and select:\n");
    UiModel m;
    m.Apply(Action::Down); m.Apply(Action::Down);
    CHECK(m.focus() == 0, "Home has one focus stop: D-Pad down stays on the primary action");
    m.Apply(Action::Up);
    CHECK(m.focus() == 0, "D-Pad up stays on the primary action");

    /* READY: A launches. */
    ScanResult ready;
    ready.candidates = { Elf("E:\\PS3_GAME\\USRDIR\\EBOOT.BIN") };
    ClassifyScan(ready);
    m.SetScan(ready);
    CHECK(m.status() == GameStatus::Ready, "one ELF candidate makes the status READY");
    CHECK(m.Apply(Action::Select) == UiModel::Effect::Launch, "READY: A on the primary action launches");
    CHECK(m.PrimaryLabel() == "[A] Launch Demon's Souls", "READY: primary label is Launch");
    CHECK(m.StatusHeadline() == "READY", "READY headline");

    /* NOT FOUND: A opens the guide, not a launch. */
    ScanResult none;
    ClassifyScan(none);
    m.SetScan(none);
    CHECK(m.PrimaryLabel() == "[A] Open Step-by-Step Setup Guide", "NOT FOUND: primary label opens the guide");
    CHECK(m.Apply(Action::Select) == UiModel::Effect::None, "NOT FOUND: A does not launch");
    CHECK(m.tab() == Tab::Guide, "NOT FOUND: A opens the Install Guide");
    CHECK(m.chapter() == 0, "NOT FOUND: the guide opens on chapter 1");

    /* ENCRYPTED: the guide opens on chapter 2 (Decrypt). */
    ScanResult enc;
    enc.candidates = { Self("E:\\PS3_GAME\\USRDIR\\EBOOT.BIN") };
    ClassifyScan(enc);
    m.SetScan(enc);
    CHECK(m.status() == GameStatus::Encrypted, "a SELF candidate makes the status ENCRYPTED");
    CHECK(m.StatusHeadline() == "ENCRYPTED", "ENCRYPTED headline");
    m.Apply(Action::Back);
    m.Apply(Action::Select);
    CHECK(m.tab() == Tab::Guide && m.chapter() == 1, "ENCRYPTED: A opens the guide on chapter 2 (Decrypt)");

    /* Sections are reached with LB/RB; B returns to Home with focus on the primary action. */
    m.Apply(Action::Back);
    m.Apply(Action::TabNext);
    CHECK(m.tab() == Tab::Guide, "RB reaches the Install Guide without quick-nav cards");
    m.Apply(Action::Back);
    CHECK(m.tab() == Tab::Home && m.focus() == 0, "B returns to the primary action");
}

static void TestRescanEffect() {
    std::printf("rescan:\n");
    UiModel m;
    CHECK(m.Apply(Action::Rescan) == UiModel::Effect::Rescan, "X asks the shell to rescan, from any tab");
    m.Apply(Action::TabNext);
    CHECK(m.Apply(Action::Rescan) == UiModel::Effect::Rescan, "X rescans from the guide too");
    CHECK(m.tab() == Tab::Guide, "rescan does not change the tab");
}

static void TestGuideColumns() {
    std::printf("install guide columns:\n");
    UiModel m;
    m.Apply(Action::TabNext);
    CHECK(m.guideColumn() == 0 && m.chapter() == 0, "guide starts on chapter 1, list column");
    m.Apply(Action::Down); m.Apply(Action::Down); m.Apply(Action::Down); m.Apply(Action::Down); m.Apply(Action::Down);
    CHECK(m.chapter() == 4, "D-Pad down over the list reaches chapter 5");
    m.Apply(Action::Down);
    CHECK(m.chapter() == 4, "chapter selection clamps at chapter 5");
    m.Apply(Action::Right);
    CHECK(m.guideColumn() == 1, "D-Pad right moves into the panel");
    CHECK(m.ringIndex() == -1, "no focus ring is drawn inside the scrolling panel");
    m.Apply(Action::Left);
    CHECK(m.guideColumn() == 0 && m.ringIndex() == 4, "D-Pad left returns to the chapter list");

    /* Select on the list also enters the panel. */
    m.Apply(Action::Select);
    CHECK(m.guideColumn() == 1, "A on a chapter opens the panel");
}

static void TestScrollClamp() {
    std::printf("scrolling:\n");
    UiModel m;
    m.SetViewport(Tab::Logs, 10);
    std::vector<std::string> lines;
    for (int i = 0; i < 100; i++) lines.push_back("line " + std::to_string(i));
    m.SetLogTail(lines);
    CHECK(m.logTail().size() == 40, "log tail is capped at the last 40 lines");
    CHECK(m.scroll(Tab::Logs) == 30, "log panel opens scrolled to the tail (40 - 10 visible)");
    for (int i = 0; i < 4; i++) m.Apply(Action::TabNext); /* Logs */
    m.Apply(Action::Right); /* log panel */
    m.Apply(Action::Down);
    CHECK(m.scroll(Tab::Logs) == 30, "scroll down at the bottom stays clamped");
    m.Apply(Action::Up);
    CHECK(m.scroll(Tab::Logs) == 29, "scroll up moves one line");
    for (int i = 0; i < 100; i++) m.Apply(Action::Up);
    CHECK(m.scroll(Tab::Logs) == 0, "scroll up clamps at the top");

    /* Guide panel scroll, bounded by the chapter's line count. */
    UiModel g;
    g.SetViewport(Tab::Guide, 5);
    g.Apply(Action::TabNext);
    g.Apply(Action::Right);
    for (int i = 0; i < 500; i++) g.Apply(Action::Down);
    const int lines0 = (int)GuideChapters()[0].lines.size();
    CHECK(g.scroll(Tab::Guide) == lines0 - 5, "guide panel scroll clamps at the last line");
}

static void TestInputRouter() {
    std::printf("input routing:\n");
    InputRouter r;
    CHECK(r.Update(kBtnA, 0) == kBtnA, "a press is reported once on the leading edge");
    CHECK(r.Update(kBtnA, 16) == 0, "a held non-direction button does not repeat");
    CHECK(r.Update(0, 32) == 0, "release produces nothing");
    r.Update(kBtnA, 48);
    r.Reset(kBtnA);
    CHECK(r.Update(kBtnA, 64) == 0, "reset suppresses a held A until release");
    CHECK(r.Update(0, 80) == 0 && r.Update(kBtnA, 96) == kBtnA,
          "A becomes a fresh leading edge after release");

    InputRouter d;
    CHECK(d.Update(kBtnDown, 0) == kBtnDown, "D-Pad down press");
    CHECK(d.Update(kBtnDown, 300) == 0, "held D-Pad waits 400 ms before repeating");
    CHECK(d.Update(kBtnDown, 420) == kBtnDown, "held D-Pad repeats after 400 ms");
    CHECK(d.Update(kBtnDown, 480) == 0, "repeats are 120 ms apart");
    CHECK(d.Update(kBtnDown, 545) == kBtnDown, "second repeat lands at 120 ms");
    d.Reset(kBtnDown);
    CHECK(d.Update(kBtnDown, 10000) == 0,
          "reset does not auto-repeat a held direction on the destination screen");
    CHECK(d.Update(0, 10016) == 0 && d.Update(kBtnDown, 10032) == kBtnDown,
          "direction repeats restart only after a release and new press");

    CHECK(ActionForBit(kBtnLB) == Action::TabPrev && ActionForBit(kBtnRB) == Action::TabNext, "LB/RB map to tabs");
    CHECK(ActionForBit(kBtnX) == Action::Rescan, "X maps to rescan");
    CHECK(ActionForBit(kBtnB) == Action::Back, "B maps to back");
    CHECK(ActionForBit(kBtnA) == Action::Select, "A maps to select");

    CHECK(StickToMask(0.0f, 0.9f) == kBtnUp, "stick up past the threshold is D-Pad up");
    CHECK(StickToMask(0.0f, -0.9f) == kBtnDown, "stick down past the threshold is D-Pad down");
    CHECK(StickToMask(0.3f, 0.3f) == 0, "small stick deflection is ignored");
}

/* ------------------------------------------------- EBOOT classification */
static void TestEbootClassification() {
    std::printf("EBOOT classification:\n");
    uint8_t elf[20] = { 0x7F, 0x45, 0x4C, 0x46, 2, 2 };
    elf[19] = 21;
    const uint8_t self[4] = { 0x53, 0x43, 0x45, 0x00 };
    const uint8_t junk[4] = { 0x00, 0x00, 0x00, 0x00 };
    CHECK(ClassifyMagic(elf) == EbootVerdict::ValidElf, "ELF64 big-endian EM_PPC64 is a valid PS3 ELF");
    CHECK(ClassifyMagic(self) == EbootVerdict::EncryptedSelf, "53 43 45 00 is an encrypted SELF");
    CHECK(ClassifyMagic(junk) == EbootVerdict::Unknown, "other bytes are unknown");

    for (size_t n = 0; n < 20; ++n)
        CHECK(ClassifyMagic(elf, n) == EbootVerdict::Unknown, "truncated ELF cannot launch");
    CHECK(ClassifyMagic(nullptr, 20) == EbootVerdict::Unknown, "null header rejected");
    elf[4] = 1;
    CHECK(ClassifyMagic(elf) == EbootVerdict::Unknown, "ELF32 rejected");
    elf[4] = 2; elf[5] = 1; elf[18] = 62; elf[19] = 0;
    CHECK(ClassifyMagic(elf) == EbootVerdict::Unknown, "PS4 x86_64 little-endian ELF rejected");
    EbootCandidate ps4;
    ps4.path = "D:\\DevelopmentFiles\\CUSA01127\\EBOOT.elf";
    std::memcpy(ps4.magic, elf, sizeof elf);
    ps4.verdict = ClassifyMagic(ps4.magic);
    ScanResult ps4Only;
    ps4Only.candidates = { ps4 };
    ClassifyScan(ps4Only);
    CHECK(ps4Only.status != GameStatus::Ready && ps4Only.readyPath.empty(), "PS4 dump never appears READY");
    elf[18] = 0; elf[19] = 21;
    CHECK(ClassifyMagic(elf) == EbootVerdict::Unknown, "little-endian PPC64 rejected");
    elf[5] = 2; elf[19] = 62;
    CHECK(ClassifyMagic(elf) == EbootVerdict::Unknown, "big-endian wrong machine rejected");
    elf[18] = 21; elf[19] = 0;
    CHECK(ClassifyMagic(elf) == EbootVerdict::Unknown, "machine must be read in big-endian order");
    elf[18] = 0; elf[19] = 21;
    for (size_t n = 0; n < 4; ++n) {
        elf[n] ^= 1;
        CHECK(ClassifyMagic(elf) == EbootVerdict::Unknown, "each ELF magic byte required");
        elf[n] ^= 1;
    }

    ScanResult elfOnly;
    elfOnly.candidates = { Elf("D:\\DevelopmentFiles\\a\\PS3_GAME\\USRDIR\\EBOOT.elf") };
    ClassifyScan(elfOnly);
    CHECK(elfOnly.status == GameStatus::Ready && !elfOnly.readyPath.empty(), "ELF alone is READY");

    ScanResult mixed;
    mixed.candidates = { Self("E:\\a\\EBOOT.BIN"), Elf("E:\\b\\EBOOT.elf") };
    ClassifyScan(mixed);
    CHECK(mixed.status == GameStatus::Ready && mixed.readyPath == "E:\\b\\EBOOT.elf",
          "a decrypted ELF beats an encrypted SELF in the same scan");

    ScanResult selfOnly;
    selfOnly.candidates = { Self("E:\\a\\EBOOT.BIN") };
    ClassifyScan(selfOnly);
    CHECK(selfOnly.status == GameStatus::Encrypted && selfOnly.encryptedPath == "E:\\a\\EBOOT.BIN",
          "SELF alone is ENCRYPTED with its path");

    ScanResult unknownOnly;
    unknownOnly.candidates = { Cand("E:\\a\\EBOOT.BIN", 0, 0, 0, 0) };
    ClassifyScan(unknownOnly);
    CHECK(unknownOnly.status == GameStatus::NotFound, "an unrecognised image is NOT FOUND, not READY");

    ScanResult none;
    ClassifyScan(none);
    CHECK(none.status == GameStatus::NotFound, "no candidates is NOT FOUND");
}

static void TestRootVerdicts() {
    std::printf("storage roots:\n");
    CHECK(RootVerdictFromError(0) == RootVerdict::Accessible, "no error: Accessible");
    CHECK(RootVerdictFromError(2) == RootVerdict::NotFound, "ERROR_FILE_NOT_FOUND: Not Found");
    CHECK(RootVerdictFromError(3) == RootVerdict::NotFound, "ERROR_PATH_NOT_FOUND: Not Found");
    CHECK(RootVerdictFromError(5) == RootVerdict::AccessDenied, "ERROR_ACCESS_DENIED (5): Access Denied");
    CHECK(RootVerdictFromError(1450) == RootVerdict::Unknown, "other errors: Unknown");

    ScanResult s;
    RootProbe denied; denied.label = "E:\\"; denied.path = "E:\\"; denied.verdict = RootVerdict::AccessDenied; denied.error = 5;
    s.roots = { denied };
    auto rows = BuildScannerRows(s);
    bool hasDenied = false, hasFix = false;
    for (auto const& r : rows) {
        if (r.text.find("Access Denied (GetLastError=5)") != std::string::npos) hasDenied = true;
        if (r.text.find("ALL APPLICATION PACKAGES") != std::string::npos) hasFix = true;
    }
    CHECK(hasDenied, "scanner shows Access Denied (GetLastError=5)");
    CHECK(hasFix, "scanner gives the ACL fix next to Access Denied");
}

static void TestScannerRows() {
    std::printf("file scanner rows:\n");
    ScanResult s;
    RootProbe ok; ok.label = "LocalState"; ok.path = "C:\\ls"; ok.verdict = RootVerdict::Accessible;
    RootProbe nf; nf.label = "D:\\DevelopmentFiles"; nf.path = "D:\\DevelopmentFiles"; nf.verdict = RootVerdict::NotFound; nf.error = 3;
    s.roots = { ok, nf };
    s.candidates = { Elf("C:\\ls\\game\\PS3_GAME\\USRDIR\\EBOOT.elf"), Self("E:\\x\\EBOOT.BIN") };
    ClassifyScan(s);
    auto rows = BuildScannerRows(s);
    bool accessible = false, notFound = false, validElf = false, encrypted = false;
    for (auto const& r : rows) {
        if (r.text.find("Accessible") != std::string::npos && r.tone == Tone::Good) accessible = true;
        if (r.text.find("Not Found") != std::string::npos && r.tone == Tone::Muted) notFound = true;
        if (r.text.find("VALID ELF") != std::string::npos && r.tone == Tone::Good) validElf = true;
        if (r.text.find("ENCRYPTED SELF") != std::string::npos && r.tone == Tone::Warn) encrypted = true;
    }
    CHECK(accessible, "a reachable root reads Accessible (green)");
    CHECK(notFound, "an absent root reads Not Found (muted)");
    CHECK(validElf, "an ELF candidate reads VALID ELF (green)");
    CHECK(encrypted, "a SELF candidate reads ENCRYPTED SELF (amber)");

    ScanResult empty;
    ClassifyScan(empty);
    auto er = BuildScannerRows(empty);
    bool none = false;
    for (auto const& r : er) if (r.text.find("No EBOOT") != std::string::npos) none = true;
    CHECK(none, "with no candidates the scanner says so");
}

static void TestHomeDetail() {
    std::printf("home status card copy:\n");
    UiModel m;
    ScanResult enc;
    enc.candidates = { Self("E:\\PS3_GAME\\USRDIR\\EBOOT.BIN") };
    ClassifyScan(enc);
    m.SetScan(enc);
    auto rows = m.HomeDetail();
    CHECK(rows.size() >= 2 && rows[1].text.find("53 43 45 00") != std::string::npos,
          "ENCRYPTED summary names the SCE magic");
    CHECK(rows.size() >= 3 && rows[2].text.find("EBOOT.elf") != std::string::npos,
          "ENCRYPTED summary says to decrypt to EBOOT.elf");

    ScanResult nf;
    RootProbe a; a.label = "E:\\"; a.path = "E:\\";
    RootProbe b; b.label = "D:\\DevelopmentFiles"; b.path = "D:\\DevelopmentFiles";
    RootProbe c; c.label = "LocalState"; c.path = "C:\\ls";
    nf.roots = { a, b, c };
    ClassifyScan(nf);
    m.SetScan(nf);
    rows = m.HomeDetail();
    bool scanned = false;
    for (auto const& r : rows)
        if (r.text.find("E:\\") != std::string::npos && r.text.find("LocalState") != std::string::npos) scanned = true;
    CHECK(rows.size() >= 3 && rows[1].text.find("Choose any game folder") != std::string::npos,
          "NOT FOUND directs players to the flexible USB folder browser");
}

/* A synthetic PARAM.SFO with one TITLE_ID entry. */
static std::vector<uint8_t> MakeSfo(std::string const& titleId) {
    std::vector<uint8_t> b;
    auto le32 = [&](uint32_t v) { for (int i = 0; i < 4; i++) b.push_back((uint8_t)(v >> (8 * i))); };
    auto le16 = [&](uint16_t v) { b.push_back((uint8_t)v); b.push_back((uint8_t)(v >> 8)); };
    const std::string key = "TITLE_ID";
    const uint32_t keyTable = 20 + 16;               /* header + one index entry */
    const uint32_t dataTable = keyTable + (uint32_t)key.size() + 1;
    b = { 0x00, 'P', 'S', 'F', 0x01, 0x01, 0x00, 0x00 };
    le32(keyTable); le32(dataTable); le32(1);
    le16(0); le16(0x0204); le32((uint32_t)titleId.size() + 1); le32(16); le32(0);
    for (char c : key) b.push_back((uint8_t)c);
    b.push_back(0);
    for (char c : titleId) b.push_back((uint8_t)c);
    b.push_back(0);
    return b;
}

static void TestParamSfo() {
    std::printf("PARAM.SFO and paths:\n");
    CHECK(ParseSfoTitleId(MakeSfo("BLUS30443")) == "BLUS30443", "TITLE_ID is read from a PARAM.SFO");
    CHECK(ParseSfoTitleId(std::vector<uint8_t>(4, 0)) == "", "a bad header yields no title id");
    CHECK(ParseSfoTitleId(std::vector<uint8_t>()) == "", "an empty file yields no title id");
    auto truncated = MakeSfo("BLUS30443");
    truncated.resize(30);
    CHECK(ParseSfoTitleId(truncated) == "", "a truncated file yields no title id, without reading past the end");

    CHECK(ParamSfoPathFor("E:\\PS3_GAME\\USRDIR\\EBOOT.BIN") == "E:\\PS3_GAME\\PARAM.SFO",
          "PARAM.SFO sits two folders above the image");
    CHECK(ParamSfoPathFor("E:/PS3_GAME/USRDIR/EBOOT.elf") == "E:/PS3_GAME\\PARAM.SFO",
          "forward slashes are accepted");
    CHECK(ParamSfoPathFor("EBOOT.elf") == "", "a bare name has no PARAM.SFO");
}

static void TestSystemRows() {
    std::printf("system & logs:\n");
    HardwareInfo h;
    h.tier = "Xbox Series S";
    h.adapter = "SraKmd_arden";
    h.width = 3840; h.height = 2160; h.refreshHz = 120;
    h.ramBudgetMiB = 5120;
    h.logPath = "C:\\LocalState\\ds_boot.log";
    auto rows = BuildSystemRows(h);
    bool tier = false, adapter = false, ram = false, log = false, res = false;
    for (auto const& r : rows) {
        if (r.text.find("Xbox Series S") != std::string::npos) tier = true;
        if (r.text.find("SraKmd_arden") != std::string::npos) adapter = true;
        if (r.text.find("5120 MiB") != std::string::npos) ram = true;
        if (r.text.find("ds_boot.log") != std::string::npos) log = true;
        if (r.text.find("3840 x 2160") != std::string::npos && r.text.find("120 Hz") != std::string::npos) res = true;
    }
    CHECK(tier && adapter && ram && log && res, "system rows show tier, adapter, RAM budget, log path, output");
    /* A tier with no measured RAM figure says so, rather than showing a guess. */
    {
        HardwareInfo u;
        u.ramBudgetMiB = 0;
        bool notReported = false, noGuess = true;
        for (auto const& r : BuildSystemRows(u)) {
            if (r.text.find("not reported") != std::string::npos) notReported = true;
            if (r.text.find(" MiB") != std::string::npos) noGuess = false;
        }
        CHECK(notReported && noGuess, "an unmeasured RAM budget reads 'not reported', never a guessed figure");
    }
    /* With no refresh rate the output row says so too. */
    {
        HardwareInfo u;
        u.refreshHz = 0;
        bool shown = false;
        for (auto const& r : BuildSystemRows(u))
            if (r.text.find("refresh not reported") != std::string::npos) shown = true;
        CHECK(shown, "an unknown refresh rate is labelled, not blank");
    }
}


static void TestGate2SettingsAndBrowser() {
    std::printf("Gate 2 settings and browser:\n");
    CHECK(NormalizeFolderPath("E:/Games/Demon\\") == "E:\\Games\\Demon",
          "selected folder paths normalize slashes and trailing separators");
    CHECK(ParentFolderPath("E:\\Games\\Demon") == "E:\\Games",
          "browser parent path is computed without a fixed folder-name assumption");
    const auto paths = ResolveEbootPathsForFolder("E:\\Games\\Demon");
    CHECK(paths.size() == 6 && paths[0].find("PS3_GAME\\USRDIR") != std::string::npos &&
          paths[2].find("USRDIR\\EBOOT") != std::string::npos,
          "folder validation checks game root, PS3_GAME, and USRDIR candidates");
    CHECK(ResolveEbootPathsForFolder("E:\\")[0] == "E:\\PS3_GAME\\USRDIR\\EBOOT.elf",
          "drive-root selections do not generate a doubled separator");
    CHECK(ParseSavedGamePath(SerializeSavedGamePath("E:/Games/Demon")) == "E:\\Games\\Demon",
          "saved custom folder path round-trips");

    UiModel m;
    for (int i = 0; i < 3; ++i) m.Apply(Action::TabNext);
    CHECK(m.tab() == Tab::Settings, "Options is reachable through tab navigation");
    const auto settingRows = m.SettingsRows();
    CHECK(settingRows.size() == 18, "Options presents the complete settings and storage rows");
    CHECK(settingRows[1].readOnly && settingRows[2].readOnly && settingRows[3].readOnly &&
          settingRows[4].readOnly && settingRows[5].readOnly && settingRows[7].readOnly,
          "UWP-fixed output, frame pacing, renderer controls, and Xbox system volume are read-only");
    CHECK(m.Apply(Action::Right) == UiModel::Effect::SettingsChanged,
          "right adjusts the performance profile and returns a persistence effect");
    CHECK(m.settings().performancePreset == 2, "performance profile advances to Favor Performance");
    for (int i = 0; i < 9; ++i) m.Apply(Action::Down);
    CHECK(m.settingsFocus() == 9, "controller settings are reachable from the list");
    m.Apply(Action::Right);
    CHECK(m.settings().deadzone == 25, "stick deadzone adjusts within its supported range");
    const std::string encoded = SerializeSettings(m.settings());
    const PortSettings decoded = ParseSettings(encoded);
    CHECK(decoded.deadzone == 25 && decoded.performancePreset == 2,
          "settings serialize and parse persisted values");

    CHECK(m.Apply(Action::Select) == UiModel::Effect::SettingsChanged,
          "A adjusts a controller setting and returns a persistence effect");
    m.Apply(Action::Down); m.Apply(Action::Down); m.Apply(Action::Down); m.Apply(Action::Down); m.Apply(Action::Down);
    CHECK(m.settingsFocus() == 14, "Current Game Folder is reachable");
    const uint32_t settingsScreen = m.screenRevision();
    CHECK(m.Apply(Action::Select) == UiModel::Effect::BrowserOpen,
          "Current Game Folder opens the built-in browser");
    CHECK(m.browserMode() && m.tab() == Tab::Scanner, "browser opens as a scanner subview");
    CHECK(m.screenRevision() != settingsScreen,
          "opening a browser subview advances the screen revision");
    m.SetBrowserState("E:\\Games", { {"Demon", "E:\\Games\\Demon", true} }, {});
    CHECK(m.Apply(Action::Select) == UiModel::Effect::BrowserEnter,
          "A enters the selected directory");
    CHECK(m.BrowserEntryPath() == "E:\\Games\\Demon", "browser entry selection is preserved");
    CHECK(m.Apply(Action::SelectFolder) == UiModel::Effect::ChooseFolder,
          "Y chooses the current folder without requiring special folder names");
    const uint32_t browserScreen = m.screenRevision();
    m.CompleteBrowserSelection();
    CHECK(!m.browserMode() && m.tab() == Tab::Settings,
          "folder selection returns to the settings page");
    CHECK(m.screenRevision() != browserScreen,
          "closing the browser subview advances the screen revision");
}

static void TestGate2DebugControls() {
    std::printf("Gate 2 debug controls:\n");
    UiModel m;
    for (int i = 0; i < 4; ++i) m.Apply(Action::TabNext);
    CHECK(m.tab() == Tab::Logs, "Debug & Logs is a dedicated tab");
    CHECK(m.Apply(Action::Select) == UiModel::Effect::SettingsChanged && m.verboseLogging(),
          "A toggles verbose logging on the debug panel");
    m.Apply(Action::Down);
    CHECK(m.Apply(Action::Select) == UiModel::Effect::SettingsChanged && m.forceSafeModeNextBoot(),
          "A toggles one-shot safe mode on the debug panel");
    m.Apply(Action::Down);
    CHECK(m.Apply(Action::Select) == UiModel::Effect::ExportLogs,
          "A exports logs when the export action is focused");
    m.Apply(Action::Right);
    m.Apply(Action::Up);
    CHECK(m.debugColumn() == 1, "right column focuses the scrollable live log");
}

static void TestGuide() {
    std::printf("install guide content:\n");
    auto const& ch = GuideChapters();
    CHECK(ch.size() == 5, "five chapters");
    auto hasText = [&](int chapter, const char* needle) {
        for (auto const& l : ch[(size_t)chapter].lines)
            if (std::strstr(l.text, needle)) return true;
        return false;
    };
    CHECK(hasText(0, "BLUS30443") && hasText(0, "BLES00932") && hasText(0, "BCJS30022"),
          "chapter 1 lists the US, EU and JP editions");
    CHECK(hasText(0, "PS3_GAME\\USRDIR\\EBOOT.BIN") && hasText(0, "PARAM.SFO") && hasText(0, "TROPDIR"),
          "chapter 1 has the file tree");
    CHECK(hasText(0, "Extract it to a folder first"), "chapter 1 has the .iso note");
    CHECK(hasText(1, "53 43 45 00") && hasText(1, "7F 45 4C 46"), "chapter 2 explains SELF and ELF magic");
    CHECK(hasText(1, "File -> Decrypt PS3 Binaries") && hasText(1, "rpcs3 --decrypt"), "chapter 2 names both RPCS3 routes");
    CHECK(hasText(2, "NTFS") && hasText(2, "ALL APPLICATION PACKAGES") && hasText(2, "Full Control"),
          "chapter 3 has NTFS and the ACL grant");
    CHECK(hasText(2, "E:\\") && hasText(2, "D:\\DevelopmentFiles"), "chapter 3 lists every auto-scanned path");
    CHECK(hasText(3, "App type: Game") && hasText(3, "hdd0\\home\\00000001\\savedata") && hasText(3, "ds_boot.log"),
          "chapter 4 covers Dev Home, save data and the boot log");
    CHECK(hasText(4, "Cross (X)") && hasText(4, "Xbox Series X|S") && hasText(4, "Start"),
          "chapter 5 has the DualShock 3 to Xbox table");
    for (auto const& c : ch)
        for (auto const& l : c.lines)
            if (std::strlen(l.text) > 78) { CHECK(false, "a guide line is wider than 78 characters"); return; }
    CHECK(true, "every guide line fits a 78-column panel");
}

/* des.ini: parse, merge (comments and unknown keys kept), and the Options >
 * Game settings page: open with Y, stage with Left/Right, save on B. */
static void TestDesIni() {
    using namespace xbox::ui;
    auto v = DesIniValues("# c\nTEX_DEPTH = 0 \nPS3_NO_SAIL=0\r\nFOO=bar\n");
    CHECK(v["TEX_DEPTH"] == "0" && v["PS3_NO_SAIL"] == "0" && v["FOO"] == "bar" && v.size() == 3,
          "des.ini parses KEY=VALUE, trims, and ignores comments");

    const std::string merged = DesIniMerge("\xEF\xBB\xBF# mine\nFOO=bar\nTEX_DEPTH=1\n",
                                           {{"TEX_DEPTH", "0"}, {"DES_HUD", "2"}});
    CHECK(merged == "# mine\nFOO=bar\nTEX_DEPTH=0\nDES_HUD=2\n",
          "des.ini merge keeps comments and unknown keys, drops the BOM, replaces and appends");
    CHECK(DesIniMerge("", {{"PS3_NO_SAIL", "0"}}) == "PS3_NO_SAIL=0\n",
          "des.ini created from nothing has one KEY=VALUE per line, LF endings");
    CHECK(DesIniMerge("A=1\r\nB=2", {{"A", "9"}}) == "A=9\nB=2\n",
          "des.ini merge normalises CRLF to LF and keeps a last line without newline");

    const auto& f = DesFields();
    CHECK(f.size() == 12 && f[5].key == "DES_GAMMA" && f[5].options.size() == 13 &&
          f[5].options.front().value == "0.80" && f[5].options.back().value == "1.40",
          "des.ini table: 12 settings, gamma 0.80..1.40 in 0.05 steps");

    UiModel m;
    m.SetDesFile(DesIniValues("TEX_DEPTH=7\nPS3_NO_SAIL=0\n"));
    for (int i = 0; i < 3; ++i) m.Apply(Action::TabNext);
    CHECK(m.Apply(Action::SelectFolder) == UiModel::Effect::None && m.desPage(),
          "Y on Options opens Game settings");
    CHECK(m.SettingsRows().size() == 12, "Game settings lists the twelve des.ini settings");
    CHECK(m.SettingsRows()[0].value == "ON (2048px PCF)",
          "an invalid value in des.ini shows the default, not the raw text");
    CHECK(m.SettingsRows()[7].value == "Enable", "PS3_NO_SAIL=0 shows Enable");
    CHECK(m.Apply(Action::Left) == UiModel::Effect::None && m.DesDirty().empty(),
          "Left at the first option of TEX_DEPTH changes nothing (the value clamps)");
    CHECK(m.Apply(Action::Right) == UiModel::Effect::None && m.DesDirty().count("TEX_DEPTH") == 1 &&
          m.DesDirty().at("TEX_DEPTH") == "0", "Right stages TEX_DEPTH=0 without writing");
    CHECK(m.SettingsRows()[0].value == "OFF (Faster)", "the staged value shows at once");
    CHECK(m.Apply(Action::Back) == UiModel::Effect::SaveDesIni && !m.desPage() && m.tab() == Tab::Settings,
          "B saves the page and returns to Options");
    m.MarkDesSaved();
    CHECK(m.DesDirty().empty(), "after the write the staged values are the file's values");
    m.Apply(Action::SelectFolder);
    CHECK(m.Apply(Action::Back) == UiModel::Effect::None && !m.desPage(),
          "leaving the page with no changes writes nothing");
    m.Apply(Action::SelectFolder);
    m.Apply(Action::Down); m.Apply(Action::Down); m.Apply(Action::Down);
    CHECK(m.settingsFocus() == 3, "D-Pad moves between game rows");
    CHECK(m.Apply(Action::TabPrev) == UiModel::Effect::None && m.tab() == Tab::Scanner && !m.desPage(),
          "LB from the page with no changes leaves the page and writes nothing");
    m.Apply(Action::TabNext);
    m.Apply(Action::SelectFolder); m.Apply(Action::Left);
    CHECK(m.Apply(Action::TabNext) == UiModel::Effect::SaveDesIni && m.tab() == Tab::Logs,
          "RB from the page with a staged change saves it on the way out");
}


/* HD texture pack rows (DES_TEXPACK, DES_TEXPACK_MB): the table entries, the des.ini round trip,
 * invalid-value fallback on the page, staging with Left/Right (clamped), and the save on B. */
static void TestTexturePackSettings() {
    using namespace xbox::ui;
    const auto& f = DesFields();
    const DesField* tp = nullptr; const DesField* mb = nullptr;
    for (auto const& x : f) { if (x.key == "DES_TEXPACK") tp = &x; if (x.key == "DES_TEXPACK_MB") mb = &x; }
    CHECK(tp && mb, "the texture pack rows are in the des.ini table");
    if (!tp || !mb) return;
    CHECK(tp->label == "HD Texture Packs" && tp->defaultValue == "1" && tp->live, "DES_TEXPACK: label, default ON, live");
    CHECK(tp->options.size() == 2 && tp->options[0].value == "1" && tp->options[1].value == "0" &&
          tp->options[0].label == "ON (LocalState\\textures)" && tp->options[1].label == "OFF",
          "DES_TEXPACK: ON (LocalState\\textures) and OFF");
    CHECK(tp->note.find("<hash16>.dds") != std::string::npos && tp->note.find("empty folder") != std::string::npos,
          "DES_TEXPACK note names the file format and the zero-cost empty folder");
    CHECK(mb->label == "Texture Pack VRAM Cap" && mb->defaultValue == "1024" && mb->live, "DES_TEXPACK_MB: label, default 1024, live");
    CHECK(mb->options.size() == 4 && mb->options[0].value == "512" && mb->options[1].value == "1024" &&
          mb->options[2].value == "1536" && mb->options[3].value == "2048" &&
          mb->options[1].label == "1024 MB (Default)" && mb->options[3].label == "2048 MB",
          "DES_TEXPACK_MB: 512 / 1024 (default) / 1536 / 2048");
    CHECK(mb->note.find("Series S") != std::string::npos, "DES_TEXPACK_MB note warns about Series S");

    /* merge round trip: comments and unknown keys stay, both keys written, and parse back */
    const std::string merged = DesIniMerge("# mine\nFOO=bar\n",
                                           {{"DES_TEXPACK", "0"}, {"DES_TEXPACK_MB", "1536"}});
    CHECK(merged == "# mine\nFOO=bar\nDES_TEXPACK=0\nDES_TEXPACK_MB=1536\n",
          "des.ini merge appends both texture pack keys and keeps comments and unknown keys");
    auto back = DesIniValues(merged);
    CHECK(back["DES_TEXPACK"] == "0" && back["DES_TEXPACK_MB"] == "1536" && back["FOO"] == "bar",
          "des.ini texture pack values parse back after the merge");
    const std::string again = DesIniMerge(merged, {{"DES_TEXPACK_MB", "2048"}});
    CHECK(again == "# mine\nFOO=bar\nDES_TEXPACK=0\nDES_TEXPACK_MB=2048\n",
          "a second merge replaces the cap in place and leaves the switch alone");
    CHECK(DesOptionIndex(*mb, "1536") == 2 && DesOptionIndex(*mb, "999") < 0,
          "DesOptionIndex finds a listed cap and rejects an unlisted one");
    CHECK(DesOptionLabel(*tp, "0") == "OFF" && DesOptionLabel(*mb, "2048") == "2048 MB",
          "DesOptionLabel shows the option labels");

    /* the page: rows 8 and 9, invalid values fall back to the defaults shown */
    UiModel m;
    m.SetDesFile(DesIniValues("DES_TEXPACK=maybe\nDES_TEXPACK_MB=999\n"));
    for (int i = 0; i < 3; ++i) m.Apply(Action::TabNext);
    m.Apply(Action::SelectFolder);
    CHECK(m.desPage() && m.SettingsRows().size() == 12, "Game settings opens with all twelve rows");
    CHECK(m.SettingsRows()[8].value == "ON (LocalState\\textures)" && m.SettingsRows()[9].value == "1024 MB (Default)",
          "invalid texture pack values show the defaults, not the raw text");
    for (int i = 0; i < 9; ++i) m.Apply(Action::Down);
    CHECK(m.settingsFocus() == 9, "focus reaches DES_TEXPACK_MB (row 9)");
    CHECK(m.Apply(Action::Right) == UiModel::Effect::None && m.DesDirty().count("DES_TEXPACK_MB") == 1 &&
          m.DesDirty().at("DES_TEXPACK_MB") == "1536", "Right on the cap stages the next option (1536)");
    CHECK(m.SettingsRows()[9].value == "1536 MB", "the staged cap shows at once");
    m.Apply(Action::Right); m.Apply(Action::Right); m.Apply(Action::Right);
    CHECK(m.DesDirty().at("DES_TEXPACK_MB") == "2048", "the cap clamps at 2048");
    m.Apply(Action::Left); m.Apply(Action::Left); m.Apply(Action::Left); m.Apply(Action::Left);
    CHECK(m.DesDirty().at("DES_TEXPACK_MB") == "512", "the cap clamps at 512");
    m.Apply(Action::Up);
    CHECK(m.settingsFocus() == 8, "Up moves to DES_TEXPACK");
    CHECK(m.Apply(Action::Right) == UiModel::Effect::None && m.DesDirty().at("DES_TEXPACK") == "0",
          "Right on DES_TEXPACK stages OFF");
    CHECK(m.SettingsRows()[8].value == "OFF", "the staged switch shows OFF");
    CHECK(m.Apply(Action::Back) == UiModel::Effect::SaveDesIni && !m.desPage(),
          "B saves the texture pack settings and leaves the page");
    m.MarkDesSaved();
    CHECK(m.DesDirty().empty(), "after the save the page holds the file's values");

    /* a file that already has a cap is shown as it is */
    UiModel m2;
    m2.SetDesFile(DesIniValues("DES_TEXPACK_MB=2048\n"));
    for (int i = 0; i < 3; ++i) m2.Apply(Action::TabNext);
    m2.Apply(Action::SelectFolder);
    CHECK(m2.SettingsRows()[9].value == "2048 MB", "a saved cap of 2048 shows as 2048 MB");
    CHECK(m2.SettingsRows()[8].value == "ON (LocalState\\textures)", "an unset switch shows its default, ON");
}

/* Anti-aliasing row (DES_AA, row 12): off by default, FXAA opt-in; round trip, invalid fallback, staging. */
static void TestAntiAliasingSetting() {
    using namespace xbox::ui;
    const auto& f = DesFields();
    const DesField* aa = nullptr;
    for (auto const& x : f) if (x.key == "DES_AA") aa = &x;
    CHECK(aa && f.size() == 12 && f[11].key == "DES_AA", "DES_AA is row 12 (index 11) of the des.ini table");
    if (!aa) return;
    CHECK(aa->label == "Anti-Aliasing" && aa->defaultValue == "off" && aa->live,
          "DES_AA: label Anti-Aliasing, default off, live");
    CHECK(aa->options.size() == 2 && aa->options[0].value == "off" && aa->options[0].label == "Off (Default)" &&
          aa->options[1].value == "fxaa" && aa->options[1].label == "FXAA",
          "DES_AA: off (default) and fxaa");
    CHECK(aa->note.find("next launch") != std::string::npos, "DES_AA note says it applies at next launch");

    const std::string merged = DesIniMerge("# mine\nFOO=bar\n", {{"DES_AA", "fxaa"}});
    CHECK(merged == "# mine\nFOO=bar\nDES_AA=fxaa\n", "des.ini merge appends DES_AA and keeps comments and unknown keys");
    auto back = DesIniValues(merged);
    CHECK(back["DES_AA"] == "fxaa" && back["FOO"] == "bar", "DES_AA parses back after the merge");
    CHECK(DesOptionIndex(*aa, "fxaa") == 1 && DesOptionIndex(*aa, "msaa") < 0, "DesOptionIndex finds fxaa and rejects msaa");

    /* an invalid value shows the default label on the page, not the raw text */
    UiModel m;
    m.SetDesFile(DesIniValues("DES_AA=msaa\n"));
    for (int i = 0; i < 3; ++i) m.Apply(Action::TabNext);
    m.Apply(Action::SelectFolder);
    CHECK(m.desPage() && m.SettingsRows().size() == 12, "Game settings page has twelve rows");
    CHECK(m.SettingsRows()[11].value == "Off (Default)", "invalid DES_AA shows Off (Default)");

    /* staging: Right moves off -> fxaa, clamps at the last option, Left goes back */
    UiModel m2;
    m2.SetDesFile(DesIniValues(""));
    for (int i = 0; i < 3; ++i) m2.Apply(Action::TabNext);
    m2.Apply(Action::SelectFolder);
    for (int i = 0; i < 11; ++i) m2.Apply(Action::Down);
    CHECK(m2.settingsFocus() == 11, "focus reaches DES_AA (row 12)");
    CHECK(m2.Apply(Action::Right) == UiModel::Effect::None && m2.DesDirty().count("DES_AA") == 1 &&
          m2.DesDirty().at("DES_AA") == "fxaa", "Right stages FXAA");
    m2.Apply(Action::Right);
    CHECK(m2.DesDirty().at("DES_AA") == "fxaa", "Right on the last option stays at fxaa");
    m2.Apply(Action::Left);
    CHECK(m2.DesDirty().at("DES_AA") == "off", "Left stages off again");
}

/* In-game mod menu row (DES_MODMENU, row 11): the table entry, the des.ini round trip, the invalid-value fallback on
 * the page, and staging with Right (the switch is read at launch, so the note says so). */
static void TestModMenuSetting() {
    using namespace xbox::ui;
    const auto& f = DesFields();
    const DesField* mm = nullptr;
    for (auto const& x : f) if (x.key == "DES_MODMENU") mm = &x;
    CHECK(mm && f.size() == 12 && f[10].key == "DES_MODMENU", "DES_MODMENU is row 11 (index 10) of the des.ini table");
    if (!mm) return;
    CHECK(mm->label == "In-Game Mod Menu" && mm->defaultValue == "0" && mm->live,
          "DES_MODMENU: label In-Game Mod Menu, default 0 (OFF), live");
    CHECK(mm->options.size() == 2 && mm->options[0].value == "0" && mm->options[0].label == "OFF" &&
          mm->options[1].value == "1" && mm->options[1].label == "ON (SELECT + L3)",
          "DES_MODMENU: OFF and ON (SELECT + L3)");
    CHECK(mm->note.find("SELECT + L3") != std::string::npos && mm->note.find("next launch") != std::string::npos,
          "DES_MODMENU note names the chord and says it applies at next launch");

    /* round trip: comments and unknown keys stay, the key parses back, and the labels resolve */
    const std::string merged = DesIniMerge("# mine\nFOO=bar\n", {{"DES_MODMENU", "1"}});
    CHECK(merged == "# mine\nFOO=bar\nDES_MODMENU=1\n",
          "des.ini merge appends DES_MODMENU and keeps comments and unknown keys");
    auto back = DesIniValues(merged);
    CHECK(back["DES_MODMENU"] == "1" && back["FOO"] == "bar", "DES_MODMENU parses back after the merge");
    CHECK(DesOptionIndex(*mm, "1") == 1 && DesOptionIndex(*mm, "2") < 0, "DesOptionIndex finds 1 and rejects 2");
    CHECK(DesOptionLabel(*mm, "1") == "ON (SELECT + L3)" && DesOptionLabel(*mm, "0") == "OFF",
          "DesOptionLabel shows the menu labels");

    /* the page: absent or invalid values show OFF; Right stages ON; B saves */
    UiModel m;
    m.SetDesFile(DesIniValues("DES_MODMENU=maybe\n"));
    for (int i = 0; i < 3; ++i) m.Apply(Action::TabNext);
    m.Apply(Action::SelectFolder);
    CHECK(m.desPage() && m.SettingsRows().size() == 12, "Game settings opens with twelve rows");
    CHECK(m.SettingsRows()[10].value == "OFF", "an invalid DES_MODMENU shows the default OFF");
    for (int i = 0; i < 10; ++i) m.Apply(Action::Down);
    CHECK(m.settingsFocus() == 10, "focus reaches the eleventh row (DES_MODMENU)");
    CHECK(m.Apply(Action::Down) == UiModel::Effect::None && m.settingsFocus() == 11, "Down moves on to DES_AA (row 12)");
    CHECK(m.Apply(Action::Down) == UiModel::Effect::None && m.settingsFocus() == 11, "Down on the last row stays put");
    m.Apply(Action::Up);
    CHECK(m.settingsFocus() == 10, "Up returns to DES_MODMENU");
    CHECK(m.Apply(Action::Right) == UiModel::Effect::None && m.DesDirty().count("DES_MODMENU") == 1 &&
          m.DesDirty().at("DES_MODMENU") == "1", "Right stages ON (1)");
    CHECK(m.SettingsRows()[10].value == "ON (SELECT + L3)", "the staged switch shows ON (SELECT + L3)");
    CHECK(m.Apply(Action::Back) == UiModel::Effect::SaveDesIni && !m.desPage(), "B saves DES_MODMENU and leaves the page");
    m.MarkDesSaved();
    CHECK(m.DesDirty().empty(), "after the save the page holds the file's values");

    UiModel m2;
    m2.SetDesFile(DesIniValues(""));
    for (int i = 0; i < 3; ++i) m2.Apply(Action::TabNext);
    m2.Apply(Action::SelectFolder);
    CHECK(m2.SettingsRows()[10].value == "OFF", "a des.ini without DES_MODMENU shows OFF (the default)");
}

int main() {
    TestTabs();
    TestHomeFocusAndSelect();
    TestRescanEffect();
    TestGuideColumns();
    TestScrollClamp();
    TestInputRouter();
    TestEbootClassification();
    TestRootVerdicts();
    TestScannerRows();
    TestHomeDetail();
    {
        UiModel m;
        m.SetLaunchError("No lifted PPU code in diagnostic package");
        CHECK(m.tab() == Tab::Home, "a rejected launch stays on Home");
        CHECK(m.HomeDetail().size() == 2 && m.HomeDetail()[1].text == m.launchError(),
              "rejected launches expose their exact reason in Home details");
        ScanResult dryReady;
        dryReady.candidates = { Elf("D:/DevelopmentFiles/game/PS3_GAME/USRDIR/EBOOT.elf") };
        ClassifyScan(dryReady);
        m.SetScan(dryReady);
        m.SetDryRunMode(true);
        CHECK(m.PrimaryLabel() == "[A] Full Hardware Dry-Run", "stub Home explicitly offers hardware dry-run");
        m.SetDryRunResult(true);
        CHECK(m.HomeDetail()[0].tone == Tone::Good, "dry-run pass is visibly green");
        CHECK(m.HomeDetail()[0].text.find("Ready for Full Static Recomp Build") != std::string::npos,
              "dry-run pass summary states readiness, not gameplay");
        m.SetDryRunResult(false);
        CHECK(m.HomeDetail()[0].tone == Tone::Bad, "dry-run failure is visibly red");

    }
    {
        UiModel m;
        m.Apply(Action::TabPrev); // Home -> Logs
        m.Apply(Action::Down); m.Apply(Action::Down); m.Apply(Action::Down);
        CHECK(m.debugFocus() == 3, "diagnostic dry-run row is navigable");
        CHECK(m.Apply(Action::Select) == UiModel::Effect::None, "dry-run requires a valid scanned ELF");
        ScanResult ready;
        ready.candidates = { Elf("D:/game/PS3_GAME/USRDIR/EBOOT.elf") };
        ClassifyScan(ready); m.SetScan(ready);
        CHECK(m.Apply(Action::Select) == UiModel::Effect::HardwareDryRun, "full builds retain explicit diagnostic action");
        m.Apply(Action::Back);
        CHECK(m.PrimaryLabel() == "[A] Launch Demon's Souls", "diagnostic action does not persistently replace real Launch");
    }
    TestParamSfo();
    TestSystemRows();
    TestGate2SettingsAndBrowser();
    TestGate2DebugControls();
    TestGuide();
    TestDesIni();
    TestTexturePackSettings();
    TestModMenuSetting();
    TestAntiAliasingSetting();

    if (failures) {
        std::printf("\nUI MODEL TEST FAILED (%d of %d)\n", failures, checks);
        return 1;
    }
    std::printf("\nUI MODEL TEST PASSED (%d checks)\n", checks);
    return 0;
}
