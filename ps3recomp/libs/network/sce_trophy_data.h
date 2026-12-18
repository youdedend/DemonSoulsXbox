/*
 * Trophy definitions from a PS3 game's TROPHY.TRP (read-only, portable C).
 *
 * TROPHY.TRP sits in PS3_GAME/TROPDIR/NPWRxxxxx_00/. It is a container with a
 * big-endian header (magic DCA24D00), an entry count at 0x10, an entry size at
 * 0x14 (64 bytes) and the entries from 0x40: name[32], offset u64, size u64.
 * The entries hold TROPCONF.SFM (structure), TROP.SFM and TROP_01.SFM .. TROP_11.SFM
 * (names and details, one per language; _01 is English), and TROP000.PNG ..
 * TROP049.PNG (icons). Each SFM is XML, optionally preceded by a
 * <!--Sce-Np-Trophy-Signature: ...--> comment.
 *
 * The layout comes from third-party documentation, not from a file we have
 * checked: verify it against a real TROPHY.TRP before relying on it on device.
 */
#ifndef SCE_TROPHY_DATA_H
#define SCE_TROPHY_DATA_H

#include <stddef.h>
#include <stdint.h>

#define SCE_TROPHY_TEXT_MAX   160   /* name, bytes including the NUL */
#define SCE_TROPHY_DETAIL_MAX 384   /* detail, bytes including the NUL */

typedef struct {
    int  id;                              /* trophy id: 0 = platinum */
    char grade;                           /* 'P' platinum, 'G' gold, 'S' silver, 'B' bronze */
    int  hidden;                          /* hidden="yes" */
    char name[SCE_TROPHY_TEXT_MAX];
    char detail[SCE_TROPHY_DETAIL_MAX];
} sce_trophy_info;

/* Find an entry by its name (e.g. "TROP_01.SFM") in a whole TROPHY.TRP image.
 * Returns 1 and sets *data / *size (pointers into buf) on success, 0 otherwise.
 * Every offset and size is bounds-checked against len. */
int sce_trophy_trp_find(const uint8_t* buf, size_t len, const char* name,
                        const uint8_t** data, size_t* size);

/* Parse an SFM (XML) text into trophy records. Writes the game title to title
 * (may be NULL). Returns the number of trophies parsed (at most max), or -1 if
 * the text is not an SFM. Entities in text are decoded (ASCII only). */
int sce_trophy_parse_sfm(const char* xml, size_t len, sce_trophy_info* out, int max,
                         char* title, size_t title_size);

#endif /* SCE_TROPHY_DATA_H */
