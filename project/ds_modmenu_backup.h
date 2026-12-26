/* Demon's Souls mod menu: the save backup that must happen before the first persistent edit of a session
 * (project/ds_modmenu.cpp). Header-only, C++17 std::filesystem, no guest access, no host calls: unit-tested against a
 * temp dir in mac/tests/test_modmenu_ui.cpp (no real saves).
 *
 * Where the saves live: <gamedata>/dev_hdd0/home/00000001/savedata/<title folder>/  (cellSaveData; <gamedata> is
 * PS3_GAMEDATA_ROOT, else ./gamedata; the US disc's folder is BLUS30443DEMONSS005). The backup copies the title's
 * folders only (names that start with the title prefix, e.g. BLUS30443) to
 *     <gamedata>/modmenu_backups/<UTC timestamp>/savedata/<title folder>/     (+ WHY.txt)
 * like tools/make_mods.py's mod_backups. It never overwrites: an existing folder name gets _2, _3, ... It is built
 * in a <name>.partial folder and renamed when complete, so a failed copy leaves nothing that looks like a backup. A
 * size cap (default 256 MB; the US saves are about 3.5 MB) stops a wrong path from copying a disk. Nothing is deleted. */
#ifndef DS_MODMENU_BACKUP_H
#define DS_MODMENU_BACKUP_H
#include <filesystem>
#include <string>
#include <vector>
#include <system_error>
#include <fstream>
#include <time.h>
#include <stdint.h>
#include <stdlib.h>

namespace modbackup {
namespace fs = std::filesystem;

struct Result {
    bool ok = false;
    std::string dir;       /* the backup folder (<gamedata>/modmenu_backups/<stamp>) when ok */
    std::string err;       /* why not, when !ok (short, shown in the log) */
    uint64_t bytes = 0;
    int files = 0;
    int skipped = 0;       /* symbolic links inside the save folder that were not copied */
};

inline const char* kSaveRel() { return "dev_hdd0/home/00000001/savedata"; }

inline std::string gamedata_root()
{
    const char* e = getenv("PS3_GAMEDATA_ROOT");
    return e && *e ? std::string(e) : std::string("./gamedata");
}
inline std::string utc_stamp(time_t t)
{
    struct tm tmv;
#ifdef _WIN32
    gmtime_s(&tmv, &t);
#else
    gmtime_r(&t, &tmv);
#endif
    char b[32];
    strftime(b, sizeof b, "%Y-%m-%d_%H-%M-%S", &tmv);
    return b;
}
/* A folder name that does not exist yet under root: <stamp>, then <stamp>_2, <stamp>_3, ... */
inline fs::path unique_dir(const fs::path& root, const std::string& stamp)
{
    std::error_code ec;
    fs::path p = root / stamp;
    for (int n = 2; (fs::exists(p, ec) || fs::exists(fs::path(p.string() + ".partial"), ec)) && n < 1000; n++)
        p = root / (stamp + "_" + std::to_string(n));
    return p;
}
/* The size of every regular file under dir (symbolic links are not followed). */
inline uint64_t tree_size(const fs::path& dir, int* files)
{
    uint64_t total = 0; int n = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (it->is_regular_file(e2) && !it->is_symlink(e2)) { total += (uint64_t)it->file_size(e2); n++; }
    }
    if (files) *files = n;
    return total;
}

/* Copy the title's save folders. title_prefix: the folder-name prefix of this game's saves ("BLUS30443"). */
inline Result backup_saves(const std::string& gamedata, const std::string& title_prefix, const std::string& stamp,
                           uint64_t cap_bytes = 256ull << 20,
                           bool (*unstable)() = nullptr)   /* true after the copy = the folder may have changed meanwhile: discard */
{
    Result r;
    std::error_code ec;
    const fs::path src = fs::path(gamedata) / kSaveRel();
    if (!fs::is_directory(src, ec)) { r.err = "no save folder at " + src.string(); return r; }
    std::vector<fs::path> titles;
    for (fs::directory_iterator it(src, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        const std::string name = it->path().filename().string();
        if (it->is_directory(e2) && name.compare(0, title_prefix.size(), title_prefix) == 0) titles.push_back(it->path());
    }
    if (titles.empty()) { r.err = "no save folder for " + title_prefix + " in " + src.string(); return r; }
    uint64_t total = 0; int files = 0;
    for (const fs::path& t : titles) { int n = 0; total += tree_size(t, &n); files += n; }
    if (files == 0) { r.err = "the save folder is empty"; return r; }
    if (total > cap_bytes) { r.err = "the save folder is bigger than the " + std::to_string(cap_bytes >> 20) + " MB cap"; return r; }

    const fs::path root = fs::path(gamedata) / "modmenu_backups";
    fs::create_directories(root, ec);
    if (ec) { r.err = "cannot create " + root.string() + ": " + ec.message(); return r; }
    const fs::path dst = unique_dir(root, stamp);
    const fs::path part = fs::path(dst.string() + ".partial");
    fs::create_directories(part / "savedata", ec);
    if (ec) { r.err = "cannot create " + part.string() + ": " + ec.message(); return r; }
    for (const fs::path& t : titles) {
        std::error_code e3;
        const fs::path real = fs::canonical(t, e3);   /* a symlinked title folder is followed */
        for (fs::recursive_directory_iterator it(real.empty() ? t : real, ec), end; !ec && it != end; it.increment(ec)) { std::error_code e4; if (it->is_symlink(e4)) r.skipped++; }
        ec.clear();
        fs::copy(real.empty() ? t : real, part / "savedata" / t.filename(), fs::copy_options::recursive | fs::copy_options::skip_symlinks, ec);   /* never overwrites: skip_existing is off, so an existing file is an error */
        if (ec) { const std::string m = ec.message(); fs::remove_all(part, ec); r.err = "copy failed: " + m; return r; }
    }
    if (unstable && unstable()) { fs::remove_all(part, ec); r.err = "a save was running while the folder was copied"; return r; }
    {
        std::ofstream w(part / "WHY.txt", std::ios::binary);
        w << "Copied by the Demon's Souls mod menu before its first change to your save (souls) in this session.\n\n"
             "To go back: close the game and put this savedata folder's contents in place of\n  " << src.string() << "\n";
        if (!w) { fs::remove_all(part, ec); r.err = "cannot write WHY.txt"; return r; }
    }
    fs::rename(part, dst, ec);
    if (ec) { const std::string m = ec.message(); fs::remove_all(part, ec); r.err = "rename failed: " + m; return r; }
    r.ok = true; r.dir = dst.string(); r.bytes = total; r.files = files;
    return r;
}

}   // namespace modbackup
#endif
