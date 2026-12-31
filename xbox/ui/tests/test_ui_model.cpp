// Unit tests for the 10-foot Liquid Glass shell's state: 3-tab navigation
// (Play, Settings, System & Guide), unified 22-row real settings across 4
// categories, inline USB folder browser modal, input routing, EBOOT and
// storage-root classification, PARAM.SFO parsing, and Install Guide content.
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

/* ---------------------------------------------------------- 3-tab state */
static void TestTabs() {
    std::printf("3-tab navigation and focus:\n");
    UiModel m;
    CHECK(m.tab() == Tab::Play && m.tab() == Tab::Home, "starts on Play (Home alias)");
    CHECK(m.focus() == 0, "Play starts focused on the primary action");

    const uint32_t playScreen = m.screenRevision();
    m.Apply(Action::TabNext);
    CHECK(m.tab() == Tab::Settings, "RB moves Play -> Settings");
    CHECK(m.screenRevision() != playScreen, "tab changes expose a screen revision to the input latch");
    m.Apply(Action::TabNext);
    CHECK(m.tab() == Tab::System, "RB moves Settings -> System & Guide");
    m.Apply(Action::TabNext);
    CHECK(m.tab() == Tab::Play, "RB wraps from System & Guide back to Play");
    m.Apply(Action::TabPrev);
    CHECK(m.tab() == Tab::System, "LB wraps from Play back to System & Guide");

    m.Apply(Action::Back);
    CHECK(m.tab() == Tab::Play, "B returns to Play from System & Guide");
    m.Apply(Action::Back);
    CHECK(m.tab() == Tab::Play, "B on Play stays on Play");

    CHECK(std::strcmp(TabTitle(Tab::Play), "Play") == 0, "tab 1 label is Play");
    CHECK(std::strcmp(TabTitle(Tab::Settings), "Settings") == 0, "tab 2 label is Settings");
    CHECK(std::strcmp(TabTitle(Tab::System), "System & Guide") == 0, "tab 3 label is System & Guide");
    CHECK(std::strstr(HintBar(), "LB/RB Tabs") != nullptr &&
          std::strstr(HintBar(), "A Select") != nullptr &&
          std::strstr(HintBar(), "B Back") != nullptr,
          "hint bar lists core controls");
}

static void TestPlayDeckAndSelect() {
    std::printf("play deck focus and actions:\n");
    UiModel m;
    m.Apply(Action::Down);
    CHECK(m.playFocus() == 1, "D-Pad down moves to Browse USB action on Play deck");
    m.Apply(Action::Down);
    CHECK(m.playFocus() == 2, "D-Pad down moves to Quick Settings action on Play deck");
    m.Apply(Action::Down);
    CHECK(m.playFocus() == 2, "Play deck focus clamps at action 2");
    CHECK(m.Apply(Action::Select) == UiModel::Effect::None && m.tab() == Tab::Settings,
          "A on Quick Settings action jumps to Settings tab");
    m.Apply(Action::TabPrev);
    CHECK(m.tab() == Tab::Play, "LB returns to Play");

    /* READY: A on action 0 launches. */
    ScanResult ready;
    ready.candidates = { Elf("E:\\PS3_GAME\\USRDIR\\EBOOT.BIN") };
    ClassifyScan(ready);
    m.SetScan(ready);
    CHECK(m.status() == GameStatus::Ready, "one ELF candidate makes the status READY");
    CHECK(m.playFocus() == 0, "SetScan resets focus to primary Launch button");
    CHECK(m.Apply(Action::Select) == UiModel::Effect::Launch, "READY: A on primary action launches");
    CHECK(m.PrimaryLabel() == "Launch Demon's Souls", "READY: primary label is Launch Demon's Souls");
    CHECK(m.StatusHeadline() == "READY TO PLAY", "READY headline");

    /* NOT FOUND: A on action 0 opens the inline USB folder browser directly. */
    ScanResult none;
    ClassifyScan(none);
    m.SetScan(none);
    CHECK(m.PrimaryLabel() == "Browse USB & Select Game Folder", "NOT FOUND: primary CTA opens USB Browser");
    CHECK(m.Apply(Action::Select) == UiModel::Effect::BrowserOpen && m.browserMode(),
          "NOT FOUND: A opens the inline USB folder browser");
    m.Apply(Action::Back);
    CHECK(!m.browserMode() && m.tab() == Tab::Play, "B at browser root closes modal back to Play");

    /* ENCRYPTED: A opens System & Guide directly on chapter 2 (Decrypt EBOOT). */
    ScanResult enc;
    enc.candidates = { Self("E:\\PS3_GAME\\USRDIR\\EBOOT.BIN") };
    ClassifyScan(enc);
    m.SetScan(enc);
    CHECK(m.status() == GameStatus::Encrypted, "a SELF candidate makes the status ENCRYPTED");
    CHECK(m.StatusHeadline() == "DECRYPTION REQUIRED", "ENCRYPTED headline");
    CHECK(m.Apply(Action::Select) == UiModel::Effect::None, "ENCRYPTED: A does not launch");
    CHECK(m.tab() == Tab::System && m.systemSection() == 2 && m.chapter() == 1,
          "ENCRYPTED: A opens System & Guide directly on chapter 2 (Decrypt)");
}

static void TestRescanEffect() {
    std::printf("rescan:\n");
    UiModel m;
    CHECK(m.Apply(Action::Rescan) == UiModel::Effect::Rescan, "X asks the shell to rescan from Play");
    m.Apply(Action::TabNext);
    CHECK(m.Apply(Action::Rescan) == UiModel::Effect::Rescan, "X rescans from Settings too");
    CHECK(m.tab() == Tab::Settings, "rescan does not change the active tab");
}

static void TestSystemAndGuide() {
    std::printf("system & guide rail, logs, and chapters:\n");
    UiModel m;
    m.Apply(Action::TabPrev); /* Play -> System & Guide */
    CHECK(m.tab() == Tab::System && m.systemSection() == 0 && m.systemColumn() == 0,
          "System & Guide starts on Diagnostics & Logs in the left rail");

    /* Enter Diagnostic Controls (column 1) */
    m.Apply(Action::Right);
    CHECK(m.systemColumn() == 1 && m.debugFocus() == 0, "Right enters Diagnostic Controls");
    CHECK(m.Apply(Action::Select) == UiModel::Effect::SettingsChanged && m.verboseLogging(),
          "A toggles verbose logging");
    m.Apply(Action::Down);
    CHECK(m.Apply(Action::Select) == UiModel::Effect::SettingsChanged && m.forceSafeModeNextBoot(),
          "A toggles one-shot safe mode");
    m.Apply(Action::Down);
    CHECK(m.Apply(Action::Select) == UiModel::Effect::ExportLogs,
          "A exports ds_boot_export.log");
    m.Apply(Action::Down);
    CHECK(m.debugFocus() == 3, "Dry-run control is row 3");
    CHECK(m.Apply(Action::Select) == UiModel::Effect::None, "Dry-run requires a valid scanned ELF");

    /* Enter Live Boot Log (column 2) and scroll */
    m.SetViewport(Tab::System, 10);
    std::vector<std::string> lines;
    for (int i = 0; i < 100; i++) lines.push_back("line " + std::to_string(i));
    m.SetLogTail(lines);
    CHECK(m.logTail().size() == 40 && m.logScroll() == 30, "log tail caps at 40 and scrolls to bottom");
    m.Apply(Action::Right);
    CHECK(m.systemColumn() == 2, "Right moves into live ds_boot.log stream");
    m.Apply(Action::Up);
    CHECK(m.logScroll() == 29, "Up scrolls live log up one line");
    m.Apply(Action::Back);
    CHECK(m.systemColumn() == 0, "B from content column returns focus to the left section rail");

    /* Navigate down to Guide chapters 1..5 */
    m.SetGuideViewport(5);
    m.Apply(Action::Down);
    CHECK(m.systemSection() == 1 && m.chapter() == 0, "Down selects 1. Game Files");
    m.Apply(Action::Select);
    CHECK(m.systemColumn() == 1, "A enters the guide reader column");
    for (int i = 0; i < 200; i++) m.Apply(Action::Down);
    const int lines0 = (int)GuideChapters()[0].lines.size();
    CHECK(m.guideScroll() == lines0 - 5, "guide scroll clamps cleanly at end of chapter");
    m.Apply(Action::Left);
    CHECK(m.systemColumn() == 0, "Left returns from guide reader to section rail");
    for (int i = 0; i < 10; i++) m.Apply(Action::Down);
    CHECK(m.systemSection() == 5 && m.chapter() == 4, "Rail clamps at 5. Controller Map");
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

    ScanResult mixed;
    mixed.candidates = { Self("E:\\a\\EBOOT.BIN"), Elf("E:\\b\\EBOOT.elf") };
    ClassifyScan(mixed);
    CHECK(mixed.status == GameStatus::Ready && mixed.readyPath == "E:\\b\\EBOOT.elf",
          "a decrypted ELF beats an encrypted SELF in the same scan");
}

static void TestRootVerdictsAndScannerRows() {
    std::printf("storage roots and scanner rows:\n");
    CHECK(RootVerdictFromError(0) == RootVerdict::Accessible, "no error: Accessible");
    CHECK(RootVerdictFromError(2) == RootVerdict::NotFound, "ERROR_FILE_NOT_FOUND: Not Found");
    CHECK(RootVerdictFromError(5) == RootVerdict::AccessDenied, "ERROR_ACCESS_DENIED (5): Access Denied");

    ScanResult s;
    RootProbe denied; denied.label = "E:\\"; denied.path = "E:\\"; denied.verdict = RootVerdict::AccessDenied; denied.error = 5;
    RootProbe ok; ok.label = "LocalState"; ok.path = "C:\\ls"; ok.verdict = RootVerdict::Accessible;
    s.roots = { denied, ok };
    s.candidates = { Elf("C:\\ls\\game\\PS3_GAME\\USRDIR\\EBOOT.elf"), Self("E:\\x\\EBOOT.BIN") };
    ClassifyScan(s);
    auto rows = BuildScannerRows(s);
    bool hasDenied = false, hasFix = false, validElf = false, encrypted = false;
    for (auto const& r : rows) {
        if (r.text.find("Access Denied (GetLastError=5)") != std::string::npos) hasDenied = true;
        if (r.text.find("ALL APPLICATION PACKAGES") != std::string::npos) hasFix = true;
        if (r.text.find("VALID ELF") != std::string::npos && r.tone == Tone::Good) validElf = true;
        if (r.text.find("ENCRYPTED SELF") != std::string::npos && r.tone == Tone::Warn) encrypted = true;
    }
    CHECK(hasDenied && hasFix, "scanner explains Access Denied and ACL fix");
    CHECK(validElf && encrypted, "scanner classifies ELF and SELF candidates");
}

static std::vector<uint8_t> MakeSfo(std::string const& titleId) {
    std::vector<uint8_t> b;
    auto le32 = [&](uint32_t v) { for (int i = 0; i < 4; i++) b.push_back((uint8_t)(v >> (8 * i))); };
    auto le16 = [&](uint16_t v) { b.push_back((uint8_t)v); b.push_back((uint8_t)(v >> 8)); };
    const std::string key = "TITLE_ID";
    const uint32_t keyTable = 20 + 16;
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

static void TestParamSfoAndSystemRows() {
    std::printf("PARAM.SFO and system rows:\n");
    CHECK(ParseSfoTitleId(MakeSfo("BLUS30443")) == "BLUS30443", "TITLE_ID is read from PARAM.SFO");
    CHECK(ParamSfoPathFor("E:\\PS3_GAME\\USRDIR\\EBOOT.BIN") == "E:\\PS3_GAME\\PARAM.SFO",
          "PARAM.SFO sits two folders above the image");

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
}

static void TestUnifiedSettingsAndBrowser() {
    std::printf("unified zero-bloat settings and inline USB browser:\n");
    const auto& f = DesFields();
    CHECK(f.size() == 22, "des.ini table exposes 22 live engine settings (16 + four Gameplay & QoL rows + DES_FRACTURED + PS3_LANG)");
    bool hasGamma = false, hasRenderThread = false, hasOcclusion = false, hasAa = false, hasTexpack = false, hasModmenu = false;
    for (auto const& x : f) {
        if (x.key == "DES_GAMMA") hasGamma = true;
        if (x.key == "DES_AA") hasAa = true;
        if (x.key == "DES_RENDER_THREAD") hasRenderThread = true;
        if (x.key == "DES_OCCLUSION") hasOcclusion = true;
        if (x.key == "DES_TEXPACK") hasTexpack = true;
        if (x.key == "DES_MODMENU") hasModmenu = true;
        CHECK(x.live, "every exposed des.ini setting is live-wired");
    }
    CHECK(hasGamma, "Brightness / Gamma (DES_GAMMA) is exposed and live");
    CHECK(hasAa && hasRenderThread && hasOcclusion && hasTexpack && hasModmenu,
          "Anti-Aliasing (FXAA), Render Thread, ZPASS Occlusion, HD Texture Packs, and Mod Menu are all exposed");

    /* Verify des.ini merge preserves unknown/custom user keys */
    const std::string merged = DesIniMerge("\xEF\xBB\xBF# mine\nFOO=bar\nTEX_DEPTH=1\n",
                                           {{"TEX_DEPTH", "0"}, {"DES_AA", "fxaa"}, {"DES_RENDER_THREAD", "1"}, {"DES_OCCLUSION", "0"}});
    CHECK(merged == "# mine\nFOO=bar\nTEX_DEPTH=0\nDES_AA=fxaa\nDES_OCCLUSION=0\nDES_RENDER_THREAD=1\n",
          "des.ini merge preserves comments and unknown keys, strips BOM, and updates changed keys");

    UiModel m;
    m.SetDesFile(DesIniValues("DES_RES=invalid\nDES_AA=fxaa\nPS3_NO_SAIL=0\nDES_TEXPACK_MB=2048\n"));
    m.Apply(Action::TabNext); /* Play -> Settings */
    CHECK(m.tab() == Tab::Settings && m.settingsColumn() == 1, "Settings opens directly in the active category's options list");
    const auto rows = m.SettingsRows();
    CHECK(rows.size() == UiModel::kTotalSettingsRows && UiModel::kTotalSettingsRows == 33,
          "Settings exposes all 33 unified rows (11 Graphics + 11 Enhancements & Mods + 6 Controls + 5 Storage)");

    /* Row 0 is DES_RES: invalid falls back to the 1080p first-launch default; Row 5 is DES_AA=FXAA; Right changes immediately and returns SaveDesIni */
    CHECK(rows[0].value == "1080p (1.5x)", "invalid des.ini value falls back to the 1080p first-launch default label");
    CHECK(rows[5].value == "FXAA" && rows[12].value == "2048 MB" && rows[13].value == "Enable",
          "saved DES_AA=fxaa, DES_TEXPACK_MB=2048 and PS3_NO_SAIL=0 load into unified Settings");
    CHECK(m.Apply(Action::Right) == UiModel::Effect::SaveDesIni && m.DesDirty().at("DES_RES") == "1440p",
          "Right on an engine setting updates immediately and triggers atomic des.ini save");
    m.MarkDesSaved();
    CHECK(m.DesDirty().empty(), "MarkDesSaved commits dirty engine settings");

    /* Switch categories via Left/B -> Category Rail -> Controls -> Storage */
    m.Apply(Action::Back);
    CHECK(m.settingsColumn() == 0, "B from options list focuses the left category rail");
    m.Apply(Action::Down);
    CHECK(m.settingsCategory() == SettingCategory::TexturesMod && m.settingsFocus() == 11,
          "Category 2 focuses Enhancements & Mods");
    m.Apply(Action::Down);
    CHECK(m.settingsCategory() == SettingCategory::Controls && m.settingsFocus() == 22,
          "Category 3 focuses Controller & Audio (Stick Deadzone)");
    m.Apply(Action::Right);
    CHECK(m.settingsColumn() == 1, "Right enters Controller & Audio rows");
    CHECK(m.Apply(Action::Right) == UiModel::Effect::SettingsChanged && m.settings().deadzone == 25,
          "Right adjusts Stick Deadzone and persists settings.ini");

    /* Legacy preset= in settings.ini is ignored cleanly without breaking parsing */
    const std::string encoded = "preset=2\n" + SerializeSettings(m.settings());
    const PortSettings decoded = ParseSettings(encoded);
    CHECK(decoded.deadzone == 25 && encoded.find("preset=") == 0 &&
          SerializeSettings(m.settings()).find("preset=") == std::string::npos,
          "dead performancePreset is removed from new saves while legacy files still parse cleanly");

    /* Category 4: Storage & Startup -> Browse USB Folder modal */
    m.Apply(Action::Back);
    m.Apply(Action::Down);
    CHECK(m.settingsCategory() == SettingCategory::BootStorage && m.settingsFocus() == 28,
          "Category 4 focuses Storage & Startup (Game Folder)");
    m.Apply(Action::Select); /* enters column 1 */
    const uint32_t beforeBrowser = m.screenRevision();
    CHECK(m.Apply(Action::Select) == UiModel::Effect::BrowserOpen && m.browserMode(),
          "A on Game Folder opens the inline USB Folder Browser modal");
    CHECK(m.screenRevision() != beforeBrowser, "opening browser modal increments screenRevision");
    m.SetBrowserState("E:\\Games", { {"DemonSouls", "E:\\Games\\DemonSouls", true} }, {});
    CHECK(m.Apply(Action::Select) == UiModel::Effect::BrowserEnter &&
          m.BrowserEntryPath() == "E:\\Games\\DemonSouls",
          "A inside browser modal enters the highlighted folder");
    CHECK(m.Apply(Action::SelectFolder) == UiModel::Effect::ChooseFolder,
          "Y selects the current folder");
    m.CompleteBrowserSelection();
    CHECK(!m.browserMode() && m.tab() == Tab::Settings,
          "completing folder selection closes modal and returns to Settings");
}

static void TestGraphicsRowsScrollAndRoundTrip() {
    std::printf("graphics rows: new post-process fields, focus, scroll and des.ini round trip:\n");
    const auto& f = DesFields();
    int idxAa = -1, idxSharp = -1, idxGamma = -1, idxColor = -1, idxRender = -1;
    for (int i = 0; i < (int)f.size(); ++i) {
        if (f[(size_t)i].key == "DES_AA") idxAa = i;
        if (f[(size_t)i].key == "DES_SHARPEN") idxSharp = i;
        if (f[(size_t)i].key == "DES_GAMMA") idxGamma = i;
        if (f[(size_t)i].key == "DES_COLOR") idxColor = i;
        if (f[(size_t)i].key == "DES_RENDER_THREAD") idxRender = i;
    }
    CHECK(idxAa == 5 && idxSharp == 6 && idxGamma == 7 && idxColor == 8 && idxRender == 9,
          "SHARPEN, GAMMA, COLOR follow DES_AA directly, before the existing Render Thread row");
    const auto& sh = f[(size_t)idxSharp];
    CHECK(sh.defaultValue == "off" && sh.options.size() == 4 && sh.live && sh.options.front().value == "off" &&
          sh.options.back().value == "high", "DES_SHARPEN defaults to off with options off|low|med|high");
    const auto& gm = f[(size_t)idxGamma];
    CHECK(gm.defaultValue == "1.00" && gm.options.size() == 13 && gm.live &&
          gm.options.front().value == "0.80" && gm.options.back().value == "1.40",
          "DES_GAMMA defaults to 1.00 with 13 steps from 0.80 to 1.40 (step 0.05)");
    const auto& cl = f[(size_t)idxColor];
    CHECK(cl.defaultValue == "off" && cl.options.size() == 8 && cl.live && cl.options.back().value == "autumn",
          "DES_COLOR defaults to off with options off|subtle|vivid|remake|noir|sepia|dark|autumn");
    CHECK(cl.options[4].value == "noir" && cl.options[5].value == "sepia" && cl.options[6].value == "dark",
          "DES_COLOR modes 4..6 are noir, sepia, dark");
    int idxFrac = -1;
    for (int i = 0; i < (int)f.size(); i++) if (f[(size_t)i].key == "DES_FRACTURED") idxFrac = i;
    CHECK(idxFrac == 20 && f[20].defaultValue == "0" && f[20].live && f[20].options.size() == 2 &&
          f[20].options[0].value == "0" && f[20].options[1].value == "1",
          "DES_FRACTURED is appended as row 20, defaults to 0, options 0|1");
    CHECK(DesIniValues("DES_FRACTURED=1\n")["DES_FRACTURED"] == "1", "DES_FRACTURED round-trips through des.ini");

    /* Layout: Graphics = DesFields 0..10, TexturesMod = 11..20, Controls = 21..26, Storage = 27..30. */
    CHECK(UiModel::kGraphicsRowCount == 11 && UiModel::kTexturesModRowCount == 11 && UiModel::kControlsRowCount == 6 &&
          UiModel::kBootStorageRowCount == 5, "category row counts are 11 / 11 / 6 / 5");
    CHECK(UiModel::CategoryOfRow(10) == SettingCategory::Graphics && UiModel::CategoryOfRow(11) == SettingCategory::TexturesMod &&
          UiModel::CategoryOfRow(21) == SettingCategory::TexturesMod && UiModel::CategoryOfRow(22) == SettingCategory::Controls &&
          UiModel::CategoryOfRow(27) == SettingCategory::Controls && UiModel::CategoryOfRow(28) == SettingCategory::BootStorage &&
          UiModel::CategoryOfRow(32) == SettingCategory::BootStorage, "category boundaries land on the shifted rows");
    CHECK(UiModel::RowRangeOfCategory(SettingCategory::Graphics) == std::make_pair(0, 11) &&
          UiModel::RowRangeOfCategory(SettingCategory::BootStorage) == std::make_pair(28, 33),
          "category row ranges are contiguous and cover all 33 rows");

    /* Scroll window: 8 rows fit kSetListSlab (784 px tall, rows at y=236 with pitch 82, height 68). */
    CHECK(UiModel::kSettingsVisibleRows == 8, "8 visible rows fit the options slab");
    CHECK(UiModel::ScrollWindowFirst(0, 11, 8) == 0 && UiModel::ScrollWindowFirst(4, 11, 8) == 0 &&
          UiModel::ScrollWindowFirst(5, 11, 8) == 1 && UiModel::ScrollWindowFirst(10, 11, 8) == 3 &&
          UiModel::ScrollWindowFirst(7, 11, 8) == 3, "scroll window keeps the focused row visible and clamps at both ends");
    CHECK(UiModel::ScrollWindowFirst(5, 6, 8) == 0 && UiModel::ScrollWindowFirst(3, 8, 8) == 0,
          "lists that fit the slab never scroll");

    /* Focus navigation: Graphics list is 0..10. Down stops at the last Graphics row, Up at the first. */
    UiModel m;
    m.SetDesFile(DesIniValues(""));
    m.Apply(Action::TabNext);
    CHECK(m.settingsColumn() == 1 && m.settingsFocus() == 0, "Settings opens on the first Graphics row");
    for (int i = 0; i < 12; ++i) m.Apply(Action::Down);
    CHECK(m.settingsFocus() == 10 && m.settingsCategory() == SettingCategory::Graphics,
          "Down stops at the last Graphics row (DES_COLOR is row 8, Graphics ends at row 10)");
    CHECK(m.Apply(Action::Up) == UiModel::Effect::None && m.settingsFocus() == 9, "Up moves to the previous row");
    for (int i = 0; i < 20; ++i) m.Apply(Action::Up);
    CHECK(m.settingsFocus() == 0, "Up clamps at row 0");

    /* Right on DES_SHARPEN steps off -> low, saves, and stores the value in the dirty set. */
    m.Apply(Action::Down); m.Apply(Action::Down); m.Apply(Action::Down); m.Apply(Action::Down); m.Apply(Action::Down);
    m.Apply(Action::Down);
    CHECK(m.settingsFocus() == 6, "row 6 is DES_SHARPEN");
    CHECK(m.Apply(Action::Right) == UiModel::Effect::SaveDesIni && m.DesDirty().at("DES_SHARPEN") == "low",
          "Right on Sharpening steps off -> low and saves des.ini");
    m.MarkDesSaved();

    /* Gamma: 1.00 steps to 1.05 and clamps at 1.40 at the top end. */
    m.Apply(Action::Down);
    CHECK(m.settingsFocus() == 7 && m.Apply(Action::Right) == UiModel::Effect::SaveDesIni &&
          m.DesDirty().at("DES_GAMMA") == "1.05", "Right on Gamma steps 1.00 -> 1.05");
    m.MarkDesSaved();
    m.SetDesFile(DesIniValues("DES_GAMMA=1.40\n"));
    m.Apply(Action::Right);
    CHECK(m.Apply(Action::Right) == UiModel::Effect::None, "Gamma at 1.40 does not step past the top");
    m.SetDesFile(DesIniValues("DES_GAMMA=9.9\n"));
    CHECK(m.SettingsRows()[7].value == "1.00 (Original)", "out-of-range DES_GAMMA loads as the 1.00 default");

    /* Labels reflect the loaded des.ini values. */
    m.SetDesFile(DesIniValues("DES_SHARPEN=high\nDES_COLOR=vivid\nDES_GAMMA=1.25\n"));
    const auto rows = m.SettingsRows();
    CHECK(rows[6].value == "High" && rows[7].value == "1.25" && rows[8].value == "Vivid",
          "saved SHARPEN / GAMMA / COLOR values show in the Graphics rows");

    /* Round trip: writing the three keys keeps the custom user lines and updates only the changed keys. */
    const std::string merged = DesIniMerge("# mine\nFOO=bar\nDES_AA=off\n",
        {{"DES_SHARPEN", "med"}, {"DES_GAMMA", "0.85"}, {"DES_COLOR", "remake"}});
    /* New keys are appended in key order (the updates map is sorted). */
    CHECK(merged == "# mine\nFOO=bar\nDES_AA=off\nDES_COLOR=remake\nDES_GAMMA=0.85\nDES_SHARPEN=med\n",
          "des.ini round trip writes SHARPEN, GAMMA, COLOR and keeps comments and unknown keys");
    const auto back = DesIniValues(merged);
    CHECK(back.at("DES_SHARPEN") == "med" && back.at("DES_GAMMA") == "0.85" && back.at("DES_COLOR") == "remake",
          "des.ini values parse back to the same strings");
}

static void TestEngineQolSettings() {
    std::printf("gameplay & QoL des.ini rows (omniroll, easy, mana regen, button icons):\n");
    auto const& f = DesFields();
    auto find = [&f](char const* key) -> int {
        for (int i = 0; i < (int)f.size(); ++i) if (f[(size_t)i].key == key) return i;
        return -1;
    };
    int const iRoll = find("DES_OMNIROLL"), iEasy = find("DES_EASY");
    int const iMana = find("DES_MANA_REGEN"), iIcons = find("LD_TEX_PAD");
    CHECK(iRoll == 16 && iEasy == 17 && iMana == 18 && iIcons == 19,
          "the four QoL rows follow DES_MODMENU at indices 16..19 (rows 0..15 unchanged)");
    CHECK(f[(size_t)find("DES_MODMENU")].key == "DES_MODMENU" && find("DES_MODMENU") == 15,
          "DES_MODMENU keeps index 15");

    auto const& ro = f[(size_t)iRoll];
    CHECK(ro.label == "Omnidirectional Roll" && ro.defaultValue == "0" && ro.live && ro.options.size() == 2 &&
          ro.options[0].label == "OFF (PS3 4-Way)" && ro.options[1].label == "ON (360-Deg Free Roll)",
          "DES_OMNIROLL: default 0, options OFF (PS3 4-Way) / ON (360-Deg Free Roll)");
    auto const& ea = f[(size_t)iEasy];
    CHECK(ea.label == "Easy Mode (Half Damage)" && ea.defaultValue == "0" && ea.live && ea.options.size() == 2 &&
          ea.options[0].label == "OFF (Original)" && ea.options[1].label == "ON (50% Damage)",
          "DES_EASY: default 0, options OFF (Original) / ON (50% Damage)");
    auto const& ma = f[(size_t)iMana];
    CHECK(ma.label == "Passive Mana Regen" && ma.defaultValue == "0" && ma.live && ma.options.size() == 2 &&
          ma.options[0].label == "OFF (Original)" && ma.options[1].label == "ON (3 MP / sec)",
          "DES_MANA_REGEN: default 0, options OFF (Original) / ON (3 MP / sec)");
    auto const& ic = f[(size_t)iIcons];
    CHECK(ic.label == "Controller Button Icons" && ic.defaultValue == "auto" && ic.live && ic.options.size() == 3 &&
          ic.options[0].value == "auto" && ic.options[0].label == "Auto (Xbox)" &&
          ic.options[1].value == "xbox" && ic.options[1].label == "Xbox (A/B/X/Y)" &&
          ic.options[2].value == "ps3" && ic.options[2].label == "PlayStation (PS3)",
          "LD_TEX_PAD: default auto, options Auto (Xbox) / Xbox (A/B/X/Y) / PlayStation (PS3)");

    bool notesOk = true;
    for (int i : { iRoll, iEasy, iMana, iIcons }) {
        auto const& n = f[(size_t)i].note;
        for (unsigned char c : n) if (c >= 0x80) notesOk = false;
        const std::string tail = "Applies at next launch.";
        if (n.size() < tail.size() || n.compare(n.size() - tail.size(), tail.size(), tail) != 0) notesOk = false;
    }
    CHECK(notesOk, "the four notes are ASCII and end with \"Applies at next launch.\"");

    /* Defaults show through the settings rows, and the Right key steps each row's option. */
    UiModel m;
    m.SetDesFile(DesIniValues(""));
    const auto rows = m.SettingsRows();
    CHECK(rows.size() == 33 && rows[16].value == "OFF (PS3 4-Way)" && rows[17].value == "OFF (Original)" &&
          rows[18].value == "OFF (Original)" && rows[19].value == "Auto (Xbox)",
          "absent keys show their defaults in the settings rows");

    m.Apply(Action::TabNext);
    m.Apply(Action::Back);
    m.Apply(Action::Down);                       /* category rail -> Enhancements & Mods (row 11) */
    CHECK(m.settingsCategory() == SettingCategory::TexturesMod && m.settingsFocus() == 11, "focus enters TexturesMod");
    m.Apply(Action::Right);                      /* list column */
    for (int i = 0; i < 5; ++i) m.Apply(Action::Down);
    CHECK(m.settingsFocus() == 16, "Down reaches DES_OMNIROLL");
    CHECK(m.Apply(Action::Right) == UiModel::Effect::SaveDesIni && m.DesDirty().at("DES_OMNIROLL") == "1",
          "Right on DES_OMNIROLL toggles it ON and saves des.ini");
    m.MarkDesSaved();
    m.Apply(Action::Down);
    CHECK(m.Apply(Action::Right) == UiModel::Effect::SaveDesIni && m.DesDirty().at("DES_EASY") == "1",
          "Right on DES_EASY toggles it ON");
    m.MarkDesSaved();
    m.Apply(Action::Down);
    CHECK(m.Apply(Action::Right) == UiModel::Effect::SaveDesIni && m.DesDirty().at("DES_MANA_REGEN") == "1",
          "Right on DES_MANA_REGEN toggles it ON");
    m.MarkDesSaved();
    m.Apply(Action::Down);
    CHECK(m.settingsFocus() == 19, "Down reaches LD_TEX_PAD");
    CHECK(m.Apply(Action::Right) == UiModel::Effect::SaveDesIni && m.DesDirty().at("LD_TEX_PAD") == "xbox",
          "Right on LD_TEX_PAD steps auto -> xbox");
    m.MarkDesSaved();
    CHECK(m.Apply(Action::Down) == UiModel::Effect::None && m.settingsFocus() == 20,
          "Down reaches DES_FRACTURED, the last TexturesMod row");
    CHECK(m.Apply(Action::Right) == UiModel::Effect::SaveDesIni && m.DesDirty().at("DES_FRACTURED") == "1",
          "Right on DES_FRACTURED turns it ON");
    m.MarkDesSaved();
    CHECK(m.Apply(Action::Down) == UiModel::Effect::None && m.settingsFocus() == 21,
          "Down reaches PS3_LANG, the new last TexturesMod row");
    m.MarkDesSaved();
    CHECK(m.Apply(Action::Down) == UiModel::Effect::None && m.settingsFocus() == 21,
          "Down stops at the last TexturesMod row and does not leak into Controls");

    /* Loaded values show as their labels. */
    m.SetDesFile(DesIniValues("DES_OMNIROLL=1\nDES_EASY=1\nDES_MANA_REGEN=1\nLD_TEX_PAD=ps3\n"));
    const auto loaded = m.SettingsRows();
    CHECK(loaded[16].value == "ON (360-Deg Free Roll)" && loaded[17].value == "ON (50% Damage)" &&
          loaded[18].value == "ON (3 MP / sec)" && loaded[19].value == "PlayStation (PS3)",
          "loaded des.ini values show their option labels");

    /* Round trip: the four keys serialize and parse back unchanged. */
    const std::string merged = DesIniMerge("# keep me\nFOO=bar\n",
        {{"DES_OMNIROLL", "1"}, {"DES_EASY", "1"}, {"DES_MANA_REGEN", "1"}, {"LD_TEX_PAD", "ps3"}});
    CHECK(merged.find("# keep me\nFOO=bar\n") == 0 && merged.find("DES_OMNIROLL=1\n") != std::string::npos &&
          merged.find("DES_EASY=1\n") != std::string::npos && merged.find("DES_MANA_REGEN=1\n") != std::string::npos &&
          merged.find("LD_TEX_PAD=ps3\n") != std::string::npos,
          "DesIniMerge writes the four QoL keys and keeps comments and unknown keys");
    auto const back = DesIniValues(merged);
    CHECK(back.at("DES_OMNIROLL") == "1" && back.at("DES_EASY") == "1" && back.at("DES_MANA_REGEN") == "1" &&
          back.at("LD_TEX_PAD") == "ps3", "the four QoL keys parse back to the same strings");
}

static void TestTexturesScrollAndDiagnosticActions() {
    std::printf("enhancements scroll, diagnostic rows 4-5, and status text:\n");
    /* TexturesMod is 10 rows and the slab shows 8, so the window must scroll. */
    CHECK(UiModel::ScrollWindowFirst(0, 10, 8) == 0 && UiModel::ScrollWindowFirst(4, 10, 8) == 0 &&
          UiModel::ScrollWindowFirst(5, 10, 8) == 1 && UiModel::ScrollWindowFirst(9, 10, 8) == 2,
          "TexturesMod window centres the focused row and clamps at its end (rows 13..20 visible at the bottom)");

    UiModel m;
    m.SetDesFile(DesIniValues(""));
    m.Apply(Action::TabNext);
    m.Apply(Action::Back);
    m.Apply(Action::Down);
    m.Apply(Action::Right);
    for (int i = 0; i < 8; ++i) m.Apply(Action::Down);
    m.Apply(Action::Down);
    CHECK(m.settingsFocus() == 20 && m.settingsCategory() == SettingCategory::TexturesMod,
          "Down in TexturesMod reaches row 20 (DES_FRACTURED) without leaving the category");
    CHECK(m.settingsFocus() - UiModel::RowRangeOfCategory(SettingCategory::TexturesMod).first == 9, "focus local index is 9");

    /* Diagnostic Controls: rows 4 and 5 are the new maintenance actions. */
    UiModel d;
    CHECK(UiModel::kDebugActionCount == 7, "Diagnostic Controls has seven rows");
    d.Apply(Action::TabPrev);
    d.Apply(Action::Right);
    CHECK(d.systemColumn() == 1 && d.debugFocus() == 0, "Diagnostic Controls is focused");
    for (int i = 0; i < 4; ++i) d.Apply(Action::Down);
    CHECK(d.debugFocus() == 4, "Down reaches row 4");
    CHECK(d.Apply(Action::Select) == UiModel::Effect::ClearShaderCache, "Select on row 4 returns ClearShaderCache");
    d.Apply(Action::Down);
    CHECK(d.debugFocus() == 5, "Down reaches row 5");
    CHECK(d.Apply(Action::Select) == UiModel::Effect::BackupSaves, "Select on row 5 returns BackupSaves");
    for (int i = 0; i < 10; ++i) d.Apply(Action::Down);
    CHECK(d.debugFocus() == 6, "debugFocus clamps at row 6");
    d.Apply(Action::Up);
    CHECK(d.debugFocus() == 5, "Up from the clamped end returns to row 5");

    /* Default status text. */
    CHECK(d.ShaderCacheStatus() == "Delete cached DXBC/PSO" && d.SaveBackupStatus() == "Copy saves to backup folder",
          "status rows start with their default text");

    /* Status setters store the text and bump the focus revision. */
    uint32_t r = d.focusRevision();
    d.SetShaderCacheStatus("Cleared 3 cached shader file(s)");
    CHECK(d.focusRevision() != r && d.ShaderCacheStatus() == "Cleared 3 cached shader file(s)",
          "SetShaderCacheStatus stores the text and bumps focusRev_");
    r = d.focusRevision();
    d.SetSaveBackupStatus("Backed up 12 file(s) to USB");
    CHECK(d.focusRevision() != r && d.SaveBackupStatus() == "Backed up 12 file(s) to USB",
          "SetSaveBackupStatus stores the text and bumps focusRev_");

    /* Restore Save Backup (row 6): two presses. The first arms, the second fires, anything else disarms. */
    const std::string restoreDefault = "Copy USB or LocalState backup over saves";
    auto onRestoreRow = [] {
        UiModel u;
        u.Apply(Action::TabPrev);
        u.Apply(Action::Right);
        for (int i = 0; i < 6; ++i) u.Apply(Action::Down);
        return u;
    };
    UiModel rs = onRestoreRow();
    CHECK(rs.debugFocus() == UiModel::kRestoreSavesRow && rs.debugFocus() == 6, "Restore Save Backup is row 6");
    CHECK(rs.RestoreSaveStatus() == restoreDefault && !rs.restoreArmed(), "restore row starts unarmed with its default text");
    CHECK(rs.Apply(Action::Select) == UiModel::Effect::None && rs.restoreArmed(),
          "first Select arms the restore and fires nothing");
    CHECK(rs.RestoreSaveStatus() == "Press A again to overwrite saves", "armed status asks for a second press");
    CHECK(rs.Apply(Action::Select) == UiModel::Effect::RestoreSaves && !rs.restoreArmed(),
          "second Select fires RestoreSaves and disarms");
    CHECK(rs.Apply(Action::Select) == UiModel::Effect::None && rs.restoreArmed(),
          "after a restore, the next Select only arms again");

    /* Every other input disarms: Up, Down (even at the clamp), Left, Right, Back, tab switches. */
    UiModel u1 = onRestoreRow(); u1.Apply(Action::Select); u1.Apply(Action::Up);
    CHECK(!u1.restoreArmed() && u1.RestoreSaveStatus() == restoreDefault && u1.debugFocus() == 5, "Up disarms and returns the text");
    UiModel u2 = onRestoreRow(); u2.Apply(Action::Select); u2.Apply(Action::Down);
    CHECK(!u2.restoreArmed() && u2.debugFocus() == 6 && u2.RestoreSaveStatus() == restoreDefault, "Down at the clamp still disarms");
    UiModel u3 = onRestoreRow(); u3.Apply(Action::Select); u3.Apply(Action::Left);
    CHECK(!u3.restoreArmed() && u3.systemColumn() == 0, "Left disarms");
    UiModel u4 = onRestoreRow(); u4.Apply(Action::Select); u4.Apply(Action::Right);
    CHECK(!u4.restoreArmed() && u4.systemColumn() == 2, "Right disarms");
    UiModel u5 = onRestoreRow(); u5.Apply(Action::Select); u5.Apply(Action::Back);
    CHECK(!u5.restoreArmed() && u5.systemColumn() == 0, "Back disarms");
    UiModel u6 = onRestoreRow(); u6.Apply(Action::Select); u6.Apply(Action::TabNext);
    CHECK(!u6.restoreArmed() && u6.tab() != Tab::System, "a tab switch disarms");
    UiModel u7 = onRestoreRow(); u7.Apply(Action::Select); u7.Apply(Action::TabPrev);
    CHECK(!u7.restoreArmed(), "the other tab switch disarms too");
    /* the armed first press is not kept across a tab trip: back on System, the row is unarmed */
    u6.Apply(Action::TabPrev);
    CHECK(!u6.restoreArmed() && u6.RestoreSaveStatus() == restoreDefault, "unarmed after returning to System");

    /* Restore status setter stores the result text and bumps focusRev_. */
    uint32_t rr = rs.focusRevision();
    rs.SetRestoreSaveStatus("Restored 4 file(s) from USB");
    CHECK(rs.focusRevision() != rr && rs.RestoreSaveStatus() == "Restored 4 file(s) from USB",
          "SetRestoreSaveStatus stores the text and bumps focusRev_");
}

static void TestGuide() {
    std::printf("install guide content:\n");
    auto const& ch = GuideChapters();
    CHECK(ch.size() == 5, "five chapters");
    for (auto const& c : ch)
        for (auto const& l : c.lines)
            if (std::strlen(l.text) > 78) { CHECK(false, "a guide line is wider than 78 characters"); return; }
    CHECK(true, "every guide line fits a 78-column panel");
}

/* Round 68: Arabic launcher UI, PS3_LANG, ui_lang persistence, and the Launcher Language toggle. */
static void TestRound68Localization() {
    std::printf("round 68 localization:\n");
    const auto& f = DesFields();
    CHECK(f.size() == 22 && std::string(f[21].key) == "PS3_LANG" && std::string(f[21].defaultValue) == "auto",
          "PS3_LANG is row 21 with default auto");
    CHECK(f[21].options.size() == 8 && f[21].options[0].value == "auto" && f[21].options[1].value == "en" &&
          f[21].options[2].value == "ar" && f[21].options[3].value == "es" && f[21].options[7].value == "ja",
          "PS3_LANG options are auto/en/ar/es/fr/de/it/ja");
    CHECK(f[21].options[2].label == "Arabic (Built-In)", "the ar option is labelled Arabic (Built-In)");
    CHECK(Tr("Arabic (Built-In)", false) == "Arabic (Built-In)" && Tr("Arabic (Built-In)", true) != "Arabic (Built-In)" &&
          HasArabicUtf8(Tr("Arabic (Built-In)", true)),
          "the ar option label is localized: English unchanged, Arabic when the launcher is in Arabic");
    CHECK(Tr(f[21].note, true) != f[21].note && HasArabicUtf8(Tr(f[21].note, true)) &&
          std::string(f[21].note).find("Arabic (Built-In)") != std::string::npos,
          "the PS3_LANG note names the built-in Arabic overlay and is localized");
    CHECK(DesIniValues("PS3_LANG=fr\n")["PS3_LANG"] == "fr", "PS3_LANG loads a saved language from des.ini");
    CHECK(DesIniValues("PS3_LANG=ar\n")["PS3_LANG"] == "ar", "PS3_LANG loads ar from des.ini");

    PortSettings def;
    CHECK(!def.arabicUi, "arabicUi defaults to false (English)");
    CHECK(SerializeSettings(def).find("ui_lang=en") != std::string::npos, "default serializes ui_lang=en");
    PortSettings ar;
    ar.arabicUi = true;
    CHECK(ParseSettings(SerializeSettings(ar)).arabicUi, "ui_lang=ar round-trips through settings.ini");
    CHECK(!ParseSettings("preset=1\n").arabicUi, "a missing ui_lang key means English");
    CHECK(!ParseSettings(SerializeSettings(def)).arabicUi, "ui_lang=en round-trips to English");

    CHECK(UiModel::kRowLauncherLang == 32 && UiModel::kTotalSettingsRows == 33,
          "Launcher Language is the last row (32 of 33)");
    CHECK(Tr("Play", false) == "Play" && Tr("Play", true) != "Play" && HasArabicUtf8(Tr("Play", true)),
          "Tr returns English unchanged and valid Arabic when enabled");
    CHECK(!HasArabicUtf8("E:\\Games\\EBOOT.elf") && !HasArabicUtf8("Auto (720p Native)"),
          "paths and ASCII values are not classed as Arabic");

    UiModel m;
    m.SetDesFile(DesIniValues(""));
    const std::string enHint = HintBar();
    const std::string enHead = m.StatusHeadline();
    CHECK(!m.arabicUi() && !m.settings().arabicUi, "a fresh model is English");
    m.Apply(Action::TabNext);
    m.Apply(Action::Back);
    for (int i = 0; i < 3; ++i) m.Apply(Action::Down);   /* rail: Graphics -> ... -> Storage & Startup */
    m.Apply(Action::Right);
    CHECK(m.settingsCategory() == SettingCategory::BootStorage && m.settingsFocus() == 28, "Storage category is focused");
    for (int i = 28; i < UiModel::kRowLauncherLang; ++i) m.Apply(Action::Down);
    CHECK(m.settingsFocus() == UiModel::kRowLauncherLang, "Down reaches the Launcher Language row");
    const auto rev = m.focusRevision();
    CHECK(m.Apply(Action::Select) == UiModel::Effect::SettingsChanged && m.arabicUi() && m.focusRevision() != rev,
          "Select toggles Launcher Language to Arabic and returns SettingsChanged");
    CHECK(HasArabicUtf8(m.StatusHeadline()) && HasArabicUtf8(m.PrimaryLabel()) && HasArabicUtf8(m.SettingsRows()[0].label),
          "status, primary label, and settings rows switch to Arabic");
    CHECK(HasArabicUtf8(HintBar(true)) && HasArabicUtf8(TabTitle(Tab::Settings, true)),
          "tab title and hint bar localize");
    CHECK(m.Apply(Action::Left) == UiModel::Effect::SettingsChanged && !m.arabicUi(),
          "Left toggles back to English");
    CHECK(m.StatusHeadline() == enHead && std::string(HintBar()) == enHint && m.SettingsRows()[0].label == DesFields()[0].label,
          "toggling back restores exact English strings");
}

int main() {
    TestTabs();
    TestPlayDeckAndSelect();
    TestRescanEffect();
    TestSystemAndGuide();
    TestInputRouter();
    TestEbootClassification();
    TestRootVerdictsAndScannerRows();
    TestParamSfoAndSystemRows();
    TestUnifiedSettingsAndBrowser();
    TestGraphicsRowsScrollAndRoundTrip();
    TestEngineQolSettings();
    TestTexturesScrollAndDiagnosticActions();
    TestGuide();
    TestRound68Localization();

    /* Dry-run & launch error coverage */
    {
        UiModel m;
        m.SetLaunchError("No lifted PPU code in diagnostic package");
        CHECK(m.tab() == Tab::Play && m.HomeDetail().size() == 2 && m.HomeDetail()[1].text == m.launchError(),
              "rejected launches stay on Play and show the exact reason");
        ScanResult dryReady;
        dryReady.candidates = { Elf("D:/DevelopmentFiles/game/PS3_GAME/USRDIR/EBOOT.elf") };
        ClassifyScan(dryReady);
        m.SetScan(dryReady);
        m.SetDryRunMode(true);
        CHECK(m.PrimaryLabel() == "Run Hardware Dry-Run", "stub Play deck offers Hardware Dry-Run");
        m.SetDryRunResult(true);
        CHECK(m.HomeDetail()[0].tone == Tone::Good, "dry-run pass renders green");
        m.SetDryRunResult(false);
        CHECK(m.HomeDetail()[0].tone == Tone::Bad, "dry-run failure renders red");
    }

    {
        /* Disc-image (PS3_ISO_PATH) launcher support. */
        CHECK(IsIsoFilename("Game.iso"), "IsIsoFilename: lowercase .iso");
        CHECK(IsIsoFilename("GAME.ISO"), "IsIsoFilename: upper-case .ISO");
        CHECK(IsIsoFilename("Dir.v2 Game.Iso"), "IsIsoFilename: mixed case with dots in the stem");
        CHECK(!IsIsoFilename(".iso"), "IsIsoFilename: bare .iso has no stem");
        CHECK(!IsIsoFilename("Game.isox"), "IsIsoFilename: rejects .isox");
        CHECK(!IsIsoFilename("Game.iso.bak"), "IsIsoFilename: rejects .iso.bak");
        CHECK(!IsIsoFilename("EBOOT.elf"), "IsIsoFilename: rejects an ELF");
        CHECK(!IsIsoFilename(""), "IsIsoFilename: empty name");

        auto comp = CompanionEbootPathsForIso("D:/Games/Foo.iso");
        CHECK(comp.size() == 2, "companion: two EBOOT probe paths for an image");
        CHECK(comp.size() == 2 && comp[0] == "D:\\Games\\Foo\\PS3_GAME\\USRDIR\\EBOOT.elf",
              "companion: EBOOT.elf first, slashes normalised");
        CHECK(comp.size() == 2 && comp[1] == "D:\\Games\\Foo\\PS3_GAME\\USRDIR\\EBOOT.BIN",
              "companion: EBOOT.BIN second");
        auto bare = CompanionEbootPathsForIso("Foo.iso");
        CHECK(bare.size() == 2 && bare[0] == "Foo\\PS3_GAME\\USRDIR\\EBOOT.elf",
              "companion: image with no folder");
        CHECK(CompanionEbootPathsForIso("D:\\Games\\Foo.bin").empty(),
              "companion: a non-image yields no paths");

        EbootCandidate fresh;
        ScanResult freshScan;
        CHECK(fresh.isoPath.empty() && fresh.isoNote.empty() && freshScan.isoPath.empty() && freshScan.isoNote.empty(),
              "ISO fields default to empty on candidates and scans");

        EbootCandidate iso = Elf("D:\\Games\\Foo.iso");
        iso.isoPath = "D:\\Games\\Foo.iso";
        iso.isoNote = "PS3_GAME/USRDIR/EBOOT.elf in image";
        ScanResult isoScan;
        isoScan.candidates = { iso };
        ClassifyScan(isoScan);
        AttachIsoToScan(isoScan);
        CHECK(isoScan.status == GameStatus::Ready && isoScan.readyPath == "D:\\Games\\Foo.iso",
              "ISO candidate with ELF magic is Ready with the image as readyPath");
        CHECK(isoScan.isoPath == "D:\\Games\\Foo.iso" && !isoScan.isoNote.empty(),
              "AttachIsoToScan copies the image backing onto the scan");
        ScanResult isoRows = isoScan;
        isoRows.titleId = "BLUS30443";
        {
            UiModel m;
            m.SetScan(isoRows);
            bool sawIso = false;
            for (auto const& r : m.HomeDetail())
                if (r.text.find("[ISO]") != std::string::npos) sawIso = true;
            CHECK(sawIso, "Play card shows the [ISO] indicator for an ISO-backed ready image");
        }

        ScanResult folderScan;
        folderScan.candidates = { Elf("D:\\Games\\Foo\\PS3_GAME\\USRDIR\\EBOOT.elf") };
        ClassifyScan(folderScan);
        AttachIsoToScan(folderScan);
        CHECK(folderScan.status == GameStatus::Ready && folderScan.isoPath.empty() && folderScan.isoNote.empty(),
              "folder EBOOT keeps empty ISO fields");
        {
            UiModel m;
            m.SetScan(folderScan);
            bool sawIso = false;
            for (auto const& r : m.HomeDetail())
                if (r.text.find("[ISO]") != std::string::npos) sawIso = true;
            CHECK(!sawIso, "Play card shows no [ISO] indicator for a folder EBOOT");
        }

        ScanResult encIso;
        EbootCandidate encC = Self("E:\\Games\\Bar.iso");
        encC.isoPath = "E:\\Games\\Bar.iso";
        encC.isoNote = "encrypted SELF in image";
        encIso.candidates = { encC };
        ClassifyScan(encIso);
        AttachIsoToScan(encIso);
        CHECK(encIso.status == GameStatus::Encrypted && encIso.isoPath == "E:\\Games\\Bar.iso",
              "encrypted ISO candidate keeps its image backing");
    }

    /* Round 77: App Mode memory threshold and the Home banner gate. */
    CHECK(!IsAppModeMemoryLimit(0) && IsAppModeMemoryLimit(1024) && IsAppModeMemoryLimit(2047) &&
          !IsAppModeMemoryLimit(2048) && !IsAppModeMemoryLimit(5120),
          "IsAppModeMemoryLimit: 0 unknown and >= 2048 MiB are not warnings; 1024 and 2047 are");
    {
        UiModel a;
        CHECK(!a.appModeWarning() && a.memoryLimitMiB() == 0, "appModeWarning defaults off (Home unchanged)");
        a.SetAppMemoryLimitMiB(5120);
        CHECK(!a.appModeWarning() && a.memoryLimitMiB() == 5120, "5120 MiB limit leaves the warning off");
        a.SetAppMemoryLimitMiB(1024);
        CHECK(a.appModeWarning() && a.memoryLimitMiB() == 1024, "1024 MiB limit turns the warning on");
        CHECK(AppModeBannerDetail(1024, false) == "Memory limit 1024 MiB. In Xbox Dev Home open View Details -> App Type -> Game.",
              "App Mode banner detail, English");
        CHECK(AppModeBannerDetail(1024, true).find("1024") != std::string::npos &&
              HasArabicUtf8(AppModeBannerDetail(1024, true)), "App Mode banner detail, Arabic");
        CHECK(Tr("APP MODE: LOW MEMORY", true) != "APP MODE: LOW MEMORY" && Tr("APP MODE: LOW MEMORY", false) == "APP MODE: LOW MEMORY",
              "App Mode banner title translates only in Arabic");
    }

    if (failures) {
        std::printf("\nUI MODEL TEST FAILED (%d of %d)\n", failures, checks);
        return 1;
    }
    std::printf("\nUI MODEL TEST PASSED (%d checks)\n", checks);
    return 0;
}
