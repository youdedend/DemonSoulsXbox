/* Host test for the USB mods override rules (ppu_mods_path.h). No guest, no filesystem: the existence check is
 * a fake set of host files. Build: cc -std=c11 -Wall -Wextra -I ps3recomp/runtime/ppu test_mods_path.c */
#include <stdio.h>
#include <string.h>
#include "ppu_mods_path.h"

static int fails = 0;
#define CHECK(cond, msg) do { if (cond) printf("PASS %s\n", msg); else { printf("FAIL %s\n", msg); fails++; } } while (0)

struct fake { const char* files[8]; int calls; };

static int fake_is_file(const char* p, void* ud)
{
    struct fake* f = (struct fake*)ud;
    f->calls++;
    for (int i = 0; i < 8 && f->files[i]; i++)
        if (strcmp(f->files[i], p) == 0) return 1;
    return 0;
}

#define ROOT "E:/mods"
#define PARTS "/dev_bdvd/PS3_GAME/USRDIR/parts/am_a_8020.partsbnd.dcx"

struct probe { int calls; int has; };
static const char CACHE[] = "/dev_hdd1/cache/3f9c0a6e2b1d4e77a8c5d0e1f2a3b4c5";
static int probe_has(const char* root, void* ud)
{
    struct probe* p = (struct probe*)ud;
    p->calls++;
    return root && *root && p->has;
}

int main(void)
{
    char out[1100], rel[512];
    struct fake f;

    /* 1. An existing override wins: the host path is returned and the rel path names the file. */
    memset(&f, 0, sizeof f);
    f.files[0] = ROOT "/parts/am_a_8020.partsbnd.dcx";
    CHECK(mods_resolve(ROOT, PARTS, out, sizeof out, rel, sizeof rel, fake_is_file, &f) == 1
          && strcmp(out, ROOT "/parts/am_a_8020.partsbnd.dcx") == 0
          && strcmp(rel, "parts/am_a_8020.partsbnd.dcx") == 0,
          "existing override wins and maps to <root>/<rel>");

    /* 2. A missing override falls back: 0 is returned and the caller keeps the original USRDIR file. */
    memset(&f, 0, sizeof f);
    CHECK(mods_resolve(ROOT, "/dev_bdvd/PS3_GAME/USRDIR/chr/c0000.chrbnd", out, sizeof out, rel, sizeof rel,
                       fake_is_file, &f) == 0 && f.calls == 1,
          "missing override falls back to the original file");

    /* 3. Traversal is rejected before any lookup. */
    memset(&f, 0, sizeof f);
    CHECK(mods_resolve(ROOT, "/dev_bdvd/PS3_GAME/USRDIR/../../secret.txt", out, sizeof out, rel, sizeof rel,
                       fake_is_file, &f) == 0 && f.calls == 0,
          "'..' traversal rejected, no lookup");
    CHECK(mods_resolve(ROOT, "/dev_bdvd/PS3_GAME/USRDIR/a\\..\\..\\b", out, sizeof out, rel, sizeof rel,
                       fake_is_file, &f) == 0 && f.calls == 0,
          "backslash '..' traversal rejected");
    CHECK(mods_resolve(ROOT, "/dev_bdvd/PS3_GAME/USRDIR/..", out, sizeof out, rel, sizeof rel,
                       fake_is_file, &f) == 0 && f.calls == 0,
          "bare '..' rejected");
    CHECK(mods_resolve(ROOT, "/dev_bdvd/PS3_GAME/USRDIR/C:/x", out, sizeof out, rel, sizeof rel,
                       fake_is_file, &f) == 0 && f.calls == 0,
          "drive colon rejected");

    /* 4. Unset (NULL) or empty DES_MODS_DIR is a no-op: nothing is looked up. */
    memset(&f, 0, sizeof f);
    f.files[0] = ROOT "/parts/am_a_8020.partsbnd.dcx";
    CHECK(mods_resolve(NULL, PARTS, out, sizeof out, rel, sizeof rel, fake_is_file, &f) == 0 && f.calls == 0,
          "unset DES_MODS_DIR (NULL) is a no-op");
    CHECK(mods_resolve("", PARTS, out, sizeof out, rel, sizeof rel, fake_is_file, &f) == 0 && f.calls == 0,
          "empty DES_MODS_DIR is a no-op");

    /* 5. Paths outside USRDIR never map. */
    CHECK(mods_resolve(ROOT, "/dev_hdd0/game/x/PARAM.SFO", out, sizeof out, rel, sizeof rel,
                       fake_is_file, &f) == 0 && f.calls == 0,
          "path outside USRDIR never maps");

    /* 6. Backslashes in the relative part fold to '/' (a guest may use either). */
    memset(&f, 0, sizeof f);
    f.files[0] = ROOT "/chr/c0000.chrbnd";
    CHECK(mods_resolve(ROOT, "USRDIR/chr\\c0000.chrbnd", out, sizeof out, rel, sizeof rel,
                       fake_is_file, &f) == 1 && strcmp(out, ROOT "/chr/c0000.chrbnd") == 0,
          "backslash in rel folds to '/' and resolves");

    /* 7. /dev_hdd1/cache bypass: active only while DES_MODS_DIR is set and holds files. */
    {
        struct probe pr;
        memset(&pr, 0, sizeof pr); pr.has = 1;
        CHECK(mods_cache_refused(ROOT, CACHE, probe_has, &pr) == 1 && pr.calls == 1,
              "DES_MODS_DIR set with files: /dev_hdd1/cache/<md5> is refused");
    }
    {
        struct probe pr;
        memset(&pr, 0, sizeof pr); pr.has = 1;
        CHECK(mods_cache_refused(NULL, CACHE, probe_has, &pr) == 0 && pr.calls == 0,
              "DES_MODS_DIR unset: cache copy untouched, no probe");
        CHECK(mods_cache_refused("", CACHE, probe_has, &pr) == 0 && pr.calls == 0,
              "DES_MODS_DIR empty: cache copy untouched, no probe");
    }
    {
        struct probe pr;
        memset(&pr, 0, sizeof pr); pr.has = 0;
        CHECK(mods_cache_refused(ROOT, CACHE, probe_has, &pr) == 0 && pr.calls == 1,
              "DES_MODS_DIR set but file-less: cache copy untouched");
    }
    {
        struct probe pr;
        memset(&pr, 0, sizeof pr); pr.has = 1;
        CHECK(mods_cache_refused(ROOT, "/dev_hdd1/save/game.sav", probe_has, &pr) == 0,
              "non-cache path is never refused");
    }

    printf(fails ? "FAILED %d\n" : "ok all mods path checks\n", fails);
    return fails ? 1 : 0;
}
