#include "../xbox_paths.h"

#include <cstdio>
#include <string>

static int failures;

static void check(bool condition, char const* label) {
    if (condition) {
        std::printf("  [PASS] %s\n", label);
    } else {
        std::printf("  [FAIL] %s\n", label);
        ++failures;
    }
}

int main() {
    using xbox::paths::IsPathWithin;
    using xbox::paths::SelectStorageRootForEboot;
    using xbox::paths::StorageRootForSelection;
    using xbox::paths::VfsRootForEboot;

    check(StorageRootForSelection("E:/Custom/PS3_GAME/") == "E:\\Custom",
          "PS3_GAME selection stores data beside the disc root");
    check(StorageRootForSelection("E:/Custom/PS3_GAME/USRDIR/") == "E:\\Custom",
          "USRDIR selection stores data beside PS3_GAME, not under USRDIR");
    check(StorageRootForSelection("E:/Custom/") == "E:\\Custom",
          "generic game-folder selection keeps the selected folder as its storage root");
    check(SelectStorageRootForEboot("E:\\Custom\\PS3_GAME", "F:\\DemonsSouls",
                                    "C:\\LocalState", "E:\\Custom\\PS3_GAME\\USRDIR\\EBOOT.elf")
              == "E:\\Custom",
          "matching custom selection wins and stores outside PS3_GAME");
    check(SelectStorageRootForEboot("E:\\Other", "F:\\DemonsSouls",
                                    "C:\\LocalState", "F:\\DemonsSouls\\EBOOT.elf")
              == "F:\\DemonsSouls",
          "an unrelated custom folder cannot capture a fallback USB game's saves");
    check(SelectStorageRootForEboot("", "F:/DemonsSouls/", "C:\\LocalState",
                                    "f:\\DemonsSouls\\USRDIR\\EBOOT.BIN")
              == "F:\\DemonsSouls",
          "USB auto-discovery is used when it contains the selected EBOOT");
    check(SelectStorageRootForEboot("E:\\Other", "F:\\DemonsSouls", "C:/LocalState/",
                                    "H:\\Game\\EBOOT.elf")
              == "C:\\LocalState",
          "LocalState is the final fallback when neither game root contains the EBOOT");
    check(IsPathWithin("E:\\Games", "e:\\games\\EBOOT.elf")
              && !IsPathWithin("E:\\Games", "E:\\GamesBackup\\EBOOT.elf"),
          "root matching is case-insensitive and respects component boundaries");

    check(VfsRootForEboot("E:\\DemonsSouls\\PS3_GAME\\USRDIR\\EBOOT.elf") ==
              "E:\\DemonsSouls",
          "standard PS3_GAME/USRDIR EBOOT maps to the disc root");
    check(VfsRootForEboot("E:/Custom/USRDIR/EBOOT.BIN") == "E:\\Custom",
          "flattened USRDIR EBOOT maps to the containing root");
    check(VfsRootForEboot("E:\\Custom\\EBOOT.elf") == "E:\\Custom",
          "direct EBOOT selection maps to its containing folder");
    check(VfsRootForEboot("E:\\PS3_GAME\\USRDIR\\EBOOT.elf") == "E:\\",
          "game tree at the drive root preserves the drive separator");
    check(VfsRootForEboot("PS3_GAME\\USRDIR\\EBOOT.elf") == "."
              && VfsRootForEboot("USRDIR\\EBOOT.elf") == ".",
          "relative game trees stay rooted at the current working directory");

    std::printf("xbox_paths: %d failed\n", failures);
    return failures;
}
