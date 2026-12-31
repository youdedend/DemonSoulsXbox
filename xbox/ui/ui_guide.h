// ui_guide.h -- the complete Install Guide, as data.
//
// Five chapters, shown inside the app on the Install Guide tab so a player
// never has to leave the console. The text is plain ASCII, one screen line per
// entry (the renderer does not wrap; keep lines under ~78 characters). Paths
// are written the way they appear on the Xbox, so the player copies them as
// they read them.
#pragma once

#include <cstddef>
#include <vector>

namespace xbox::ui {

enum class LineKind { Heading, Body, Code, Bullet, Muted, Gap };

struct GuideLine {
    LineKind    kind;
    const char* text;
};

struct GuideChapter {
    const char* title;
    std::vector<GuideLine> lines;
};

inline const std::vector<GuideChapter>& GuideChapters() {
    static const std::vector<GuideChapter> chapters = {
        { "1. Game Files", {
            { LineKind::Body,    "You need a PS3 copy of Demon's Souls. Three editions exist:" },
            { LineKind::Bullet,  "BLUS30443  US" },
            { LineKind::Bullet,  "BLES00932  EU" },
            { LineKind::Bullet,  "BCJS30022  JP" },
            { LineKind::Gap,     "" },
            { LineKind::Heading, "Folder layout you need" },
            { LineKind::Code,    "PS3_GAME\\USRDIR\\EBOOT.BIN      (or EBOOT.elf after decrypting)" },
            { LineKind::Code,    "PS3_GAME\\USRDIR\\dvdbnd0.bhd5 .. dvdbnd3.bhd5" },
            { LineKind::Code,    "PS3_GAME\\USRDIR\\dvdbnd0.bdt  .. dvdbnd3.bdt" },
            { LineKind::Code,    "PS3_GAME\\PARAM.SFO" },
            { LineKind::Code,    "PS3_GAME\\TROPDIR\\" },
            { LineKind::Gap,     "" },
            { LineKind::Muted,   "Have a .iso? Two ways to use it:" },
            { LineKind::Bullet,  "Decrypted EBOOT .iso: copy it to E:\\DemonsSouls\\ on USB." },
            { LineKind::Bullet,  "Retail .iso: add the .dkey and a decrypted EBOOT.elf" },
            { LineKind::Bullet,  "beside it, in the same folder or in LocalState." },
            { LineKind::Muted,   "Loose folders still work." },
        } },
        { "2. Decrypt", {
            { LineKind::Body,    "The disc copy's EBOOT.BIN is encrypted. The port needs the plain ELF." },
            { LineKind::Gap,     "" },
            { LineKind::Heading, "How to tell which one you have" },
            { LineKind::Bullet,  "Encrypted SELF starts with 53 43 45 00 (\"SCE\")." },
            { LineKind::Bullet,  "Decrypted ELF starts with 7F 45 4C 46." },
            { LineKind::Gap,     "" },
            { LineKind::Heading, "Decrypt with RPCS3" },
            { LineKind::Bullet,  "RPCS3: File -> Decrypt PS3 Binaries, then pick EBOOT.BIN." },
            { LineKind::Bullet,  "Or from a command prompt: rpcs3 --decrypt EBOOT.BIN" },
            { LineKind::Bullet,  "Copy the output, named EBOOT.elf, beside EBOOT.BIN." },
            { LineKind::Gap,     "" },
            { LineKind::Muted,   "Keep EBOOT.BIN too. The scanner accepts either name." },
        } },
        { "3. USB Drive", {
            { LineKind::Body,    "Put the game in any folder on USB or app storage." },
            { LineKind::Body,    "Open Options > Current Game Folder to browse and select it." },
            { LineKind::Body,    "Game root, PS3_GAME, and USRDIR are all accepted." },
            { LineKind::Gap,     "" },
            { LineKind::Heading, "Format" },
            { LineKind::Bullet,  "NTFS is required. FAT32 and exFAT are not read." },
            { LineKind::Gap,     "" },
            { LineKind::Heading, "Permissions (the Access Denied fix)" },
            { LineKind::Bullet,  "Right-click the game folder, Properties, Security." },
            { LineKind::Bullet,  "Edit, Add, type ALL APPLICATION PACKAGES, OK." },
            { LineKind::Bullet,  "Tick Full Control, Apply. Repeat for the drive root if needed." },
            { LineKind::Gap,     "" },
            { LineKind::Heading, "Where the scanner looks (every press of X)" },
            { LineKind::Bullet,  "E:\\ (any folder, up to 3 levels deep)" },
            { LineKind::Bullet,  "D:\\DevelopmentFiles\\ (up to 3 levels deep)" },
            { LineKind::Bullet,  "A USB folder named DemonsSouls" },
            { LineKind::Bullet,  "The app's own folder: LocalState\\game\\PS3_GAME\\USRDIR\\" },
            { LineKind::Gap,     "" },
            { LineKind::Muted,   "File Scanner lists every root it probed, and why each one passed or failed." },
        } },
        { "4. Dev Mode", {
            { LineKind::Body,    "The app has to be installed as a Game in Dev Home." },
            { LineKind::Gap,     "" },
            { LineKind::Heading, "Set the app type" },
            { LineKind::Bullet,  "Open Dev Home on the console and find the app." },
            { LineKind::Bullet,  "View -> View details -> App type: Game." },
            { LineKind::Gap,     "" },
            { LineKind::Heading, "Where the data lives" },
            { LineKind::Code,    "Save data: LocalState\\hdd0\\home\\00000001\\savedata\\" },
            { LineKind::Code,    "Boot log:  LocalState\\ds_boot.log" },
            { LineKind::Bullet,  "Device Portal exposes LocalState, so the log can be pulled there." },
            { LineKind::Gap,     "" },
            { LineKind::Muted,   "ds_boot.log keeps history across launches. Send it with any bug report." },
        } },
        { "5. Controller Map", {
            { LineKind::Body,    "A DualShock 3 maps onto an Xbox Series X|S controller like this." },
            { LineKind::Gap,     "" },
            { LineKind::Code,    "DualShock 3        Xbox Series X|S" },
            { LineKind::Code,    "Cross (X)          A" },
            { LineKind::Code,    "Circle             B" },
            { LineKind::Code,    "Square             X" },
            { LineKind::Code,    "Triangle           Y" },
            { LineKind::Code,    "L1 / R1            LB / RB" },
            { LineKind::Code,    "L2 / R2            LT / RT" },
            { LineKind::Code,    "L3 / R3            Left / Right stick click" },
            { LineKind::Code,    "D-Pad              D-Pad" },
            { LineKind::Code,    "Start              Menu" },
            { LineKind::Code,    "Select             View" },
            { LineKind::Code,    "PS button          Xbox button" },
            { LineKind::Gap,     "" },
            { LineKind::Muted,   "Menus here use the same mapping: LB/RB switch tabs, B goes back." },
        } },
    };
    return chapters;
}

} // namespace xbox::ui
