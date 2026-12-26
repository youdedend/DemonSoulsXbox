/* Pure path rules for the USB mods override (DES_MODS_DIR). Header-only, no runtime dependencies, so a host
 * test can drive it without a guest or a window (ps3recomp/runtime/ppu/tests/test_mods_path.c).
 *
 * A guest path "<anything>/USRDIR/<rel>" (or "USRDIR/<rel>") maps to "<DES_MODS_DIR>/<rel>". The override is
 * used only when that host file exists; otherwise the caller keeps the original game file. Traversal ("..",
 * absolute paths, drive colons, empty names) is rejected before anything is looked up. */
#ifndef PS3RECOMP_PPU_MODS_PATH_H
#define PS3RECOMP_PPU_MODS_PATH_H

#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* Extracts <rel> from a guest USRDIR path. Backslashes in <rel> fold to '/'. Returns 1 on success. */
static int mods_rel_from_guest(const char* guest, char* rel, size_t cap)
{
    static const char tag[] = "USRDIR/";
    const size_t tag_n = sizeof tag - 1;
    const char* p = NULL;
    if (!guest || !rel || cap == 0) return 0;
    if (strncmp(guest, tag, tag_n) == 0) {
        p = guest;                                   /* "USRDIR/<rel>" */
    } else {
        const char* q = strstr(guest, "/USRDIR/");   /* "/dev_bdvd/PS3_GAME/USRDIR/<rel>" */
        if (q) p = q + 1;
    }
    if (!p) return 0;
    p += tag_n;

    size_t n = 0;
    for (; *p; p++) {
        char c = (*p == '\\') ? '/' : *p;
        if (c == ':') return 0;                      /* drive letter or stream syntax */
        if (n + 1 >= cap) return 0;
        rel[n++] = c;
    }
    rel[n] = '\0';
    if (n == 0 || rel[0] == '/' || rel[n - 1] == '/') return 0;

    /* Reject any ".." component. */
    {
        const char* s = rel;
        for (;;) {
            const char* e = strchr(s, '/');
            size_t len = e ? (size_t)(e - s) : strlen(s);
            if (len == 2 && s[0] == '.' && s[1] == '.') return 0;
            if (!e) break;
            s = e + 1;
        }
    }
    return 1;
}

/* Returns 1 if <host_path> names an existing regular file. Supplied by the caller, so the rules are testable. */
typedef int (*mods_is_file_fn)(const char* host_path, void* ud);

/* Resolves a guest path against the mods root. Returns 1 and writes the override path to <out> only when the
 * override file exists; returns 0 (and leaves the caller on the original file) in every other case: root unset
 * or empty, not under USRDIR, traversal, too long, or missing. <rel> receives the relative path for logging. */
static int mods_resolve(const char* root, const char* guest,
                        char* out, size_t out_cap,
                        char* rel, size_t rel_cap,
                        mods_is_file_fn is_file, void* ud)
{
    char cand[1100];
    int n;
    if (!root || !*root || !out || out_cap == 0 || !is_file) return 0;
    if (!mods_rel_from_guest(guest, rel, rel_cap)) return 0;
    n = snprintf(cand, sizeof cand, "%s/%s", root, rel);
    if (n < 0 || (size_t)n >= sizeof cand || (size_t)n >= out_cap) return 0;
    for (char* p = cand; *p; p++) if (*p == '\\') *p = '/';
    if (!is_file(cand, ud)) return 0;
    memcpy(out, cand, (size_t)n + 1);
    return 1;
}

/* Returns 1 when <root> holds at least one override file (checked by the caller, which can cache it). */
typedef int (*mods_has_files_fn)(const char* root, void* ud);

/* Demon's Souls copies the parts/<name>.partsbnd.dcx files into /dev_hdd1/cache/<md5> and reads those copies, which would bypass the
 * USRDIR override. While DES_MODS_DIR is set and holds files, a read-only open or stat of a cache copy must fail with
 * ENOENT, so the game rebuilds from the USRDIR file that the override then serves. Returns 1 when the caller must
 * refuse. Unset, empty or file-less roots return 0 and the cache is untouched. The original game files are never
 * modified or deleted. */
static int mods_cache_refused(const char* root, const char* guest,
                              mods_has_files_fn has_files, void* ud)
{
    static const char cache[] = "/dev_hdd1/cache/";
    if (!root || !*root || !guest || !has_files) return 0;
    if (strncmp(guest, cache, sizeof cache - 1) != 0) return 0;
    return has_files(root, ud) ? 1 : 0;
}

#endif /* PS3RECOMP_PPU_MODS_PATH_H */
