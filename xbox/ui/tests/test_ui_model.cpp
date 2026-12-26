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
    CHECK(f.size() == 16, "des.ini table exposes 16 live engine settings (13 + Sharpening, Gamma, Color)");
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
    CHECK(rows.size() == UiModel::kTotalSettingsRows && UiModel::kTotalSettingsRows == 26,
          "Settings exposes all 26 unified rows (11 Graphics + 5 Enhancements + 6 Controls + 4 Storage)");

    /* Row 0 is DES_RES: invalid falls back to Auto (720p Native); Row 5 is DES_AA=FXAA; Right changes immediately and returns SaveDesIni */
    CHECK(rows[0].value == "Auto (720p Native)", "invalid des.ini value falls back to clean default label");
    CHECK(rows[5].value == "FXAA" && rows[12].value == "2048 MB" && rows[13].value == "Enable",
          "saved DES_AA=fxaa, DES_TEXPACK_MB=2048 and PS3_NO_SAIL=0 load into unified Settings");
    CHECK(m.Apply(Action::Right) == UiModel::Effect::SaveDesIni && m.DesDirty().at("DES_RES") == "720p",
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
    CHECK(m.settingsCategory() == SettingCategory::Controls && m.settingsFocus() == 16,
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
    CHECK(m.settingsCategory() == SettingCategory::BootStorage && m.settingsFocus() == 22,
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
    CHECK(cl.defaultValue == "off" && cl.options.size() == 4 && cl.live && cl.options.back().value == "remake",
          "DES_COLOR defaults to off with options off|subtle|vivid|remake");

    /* Layout: Graphics = DesFields 0..10, TexturesMod = 11..15, Controls = 16..21, Storage = 22..25. */
    CHECK(UiModel::kGraphicsRowCount == 11 && UiModel::kTexturesModRowCount == 5 && UiModel::kControlsRowCount == 6 &&
          UiModel::kBootStorageRowCount == 4, "category row counts are 11 / 5 / 6 / 4");
    CHECK(UiModel::CategoryOfRow(10) == SettingCategory::Graphics && UiModel::CategoryOfRow(11) == SettingCategory::TexturesMod &&
          UiModel::CategoryOfRow(15) == SettingCategory::TexturesMod && UiModel::CategoryOfRow(16) == SettingCategory::Controls &&
          UiModel::CategoryOfRow(21) == SettingCategory::Controls && UiModel::CategoryOfRow(22) == SettingCategory::BootStorage &&
          UiModel::CategoryOfRow(25) == SettingCategory::BootStorage, "category boundaries land on the shifted rows");
    CHECK(UiModel::RowRangeOfCategory(SettingCategory::Graphics) == std::make_pair(0, 11) &&
          UiModel::RowRangeOfCategory(SettingCategory::BootStorage) == std::make_pair(22, 26),
          "category row ranges are contiguous and cover all 26 rows");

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

static void TestGuide() {
    std::printf("install guide content:\n");
    auto const& ch = GuideChapters();
    CHECK(ch.size() == 5, "five chapters");
    for (auto const& c : ch)
        for (auto const& l : c.lines)
            if (std::strlen(l.text) > 78) { CHECK(false, "a guide line is wider than 78 characters"); return; }
    CHECK(true, "every guide line fits a 78-column panel");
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
    TestGuide();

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

    if (failures) {
        std::printf("\nUI MODEL TEST FAILED (%d of %d)\n", failures, checks);
        return 1;
    }
    std::printf("\nUI MODEL TEST PASSED (%d checks)\n", checks);
    return 0;
}
