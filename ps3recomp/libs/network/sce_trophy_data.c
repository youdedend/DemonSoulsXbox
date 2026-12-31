/*
 * Trophy definitions from a PS3 game's TROPHY.TRP. See sce_trophy_data.h.
 * Portable C: no platform calls, every read is bounds-checked.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "sce_trophy_data.h"

#define TRP_MAGIC      0xDCA24D00u
#define TRP_HDR_SIZE   0x40u
#define TRP_ENTRY_MIN  64u     /* entry stride, at least 64 bytes */

static uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static uint64_t be64(const uint8_t* p)
{
    return ((uint64_t)be32(p) << 32) | be32(p + 4);
}

int sce_trophy_trp_find(const uint8_t* buf, size_t len, const char* name,
                        const uint8_t** data, size_t* size)
{
    if (!buf || !name || !data || !size || len < TRP_HDR_SIZE) return 0;
    if (be32(buf) != TRP_MAGIC) return 0;

    uint32_t count = be32(buf + 0x10);
    uint32_t stride = be32(buf + 0x14);
    if (stride < TRP_ENTRY_MIN) stride = TRP_ENTRY_MIN;

    /* The table must fit in the file: count entries of stride bytes after the header. */
    if ((size_t)count > (len - TRP_HDR_SIZE) / stride) return 0;

    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* e = buf + TRP_HDR_SIZE + (size_t)i * stride;
        char ename[33];
        memcpy(ename, e, 32);
        ename[32] = '\0';
        if (strcmp(ename, name) != 0) continue;

        uint64_t off = be64(e + 32);
        uint64_t sz = be64(e + 40);
        if (off > (uint64_t)len || sz > (uint64_t)len - off) return 0;
        *data = buf + (size_t)off;
        *size = (size_t)sz;
        return 1;
    }
    return 0;
}

/* ---- XML helpers ------------------------------------------------------------ */

/* Decode the XML entities we expect; non-ASCII code points become '?'. Collapses
 * runs of whitespace (newlines included) to one space and trims both ends. */
static void decode_text(const char* s, const char* end, char* out, size_t cap)
{
    size_t o = 0;
    int pending_space = 0;
    if (cap == 0) return;
    while (s < end && isspace((unsigned char)*s)) s++;
    while (end > s && isspace((unsigned char)end[-1])) end--;
    for (; s < end && o + 1 < cap; s++) {
        char c = *s;
        if (isspace((unsigned char)c)) { pending_space = 1; continue; }
        if (pending_space) { out[o++] = ' '; pending_space = 0; if (o + 1 >= cap) break; }
        if (c == '&') {
            const char* semi = s;
            while (semi < end && *semi != ';' && semi - s < 10) semi++;
            if (semi < end && *semi == ';') {
                size_t n = (size_t)(semi - s - 1);
                const char* ent = s + 1;
                char ch = '?';
                if (n == 3 && !memcmp(ent, "amp", 3)) ch = '&';
                else if (n == 2 && !memcmp(ent, "lt", 2)) ch = '<';
                else if (n == 2 && !memcmp(ent, "gt", 2)) ch = '>';
                else if (n == 4 && !memcmp(ent, "quot", 4)) ch = '"';
                else if (n == 4 && !memcmp(ent, "apos", 4)) ch = '\'';
                else if (n >= 2 && ent[0] == '#') {
                    unsigned long v = 0;
                    if (ent[1] == 'x' || ent[1] == 'X') v = strtoul(ent + 2, NULL, 16);
                    else v = strtoul(ent + 1, NULL, 10);
                    ch = (v >= 0x20 && v < 0x7f) ? (char)v : '?';
                }
                out[o++] = ch;
                s = semi;
                continue;
            }
        }
        out[o++] = c;
    }
    out[o] = '\0';
}

/* Find the value of attribute attr inside [s, e) of a tag; writes it raw (no quotes). */
static int get_attr(const char* s, const char* e, const char* attr,
                    char* out, size_t cap)
{
    size_t al = strlen(attr);
    for (const char* p = s; p + al + 2 < e; p++) {
        if ((p == s || isspace((unsigned char)p[-1])) && !memcmp(p, attr, al) && p[al] == '=') {
            const char* q = p + al + 1;
            if (*q != '"' && *q != '\'') return 0;
            char quote = *q++;
            const char* vend = q;
            while (vend < e && *vend != quote) vend++;
            if (vend >= e) return 0;
            size_t n = (size_t)(vend - q);
            if (n >= cap) n = cap - 1;
            memcpy(out, q, n);
            out[n] = '\0';
            return 1;
        }
    }
    return 0;
}

/* Text of <tag>...</tag> inside [s, e). Returns 1 and decodes it into out. */
static int get_element(const char* s, const char* e, const char* tag,
                       char* out, size_t cap)
{
    char open[64], close[64];
    if (snprintf(open, sizeof open, "<%s>", tag) >= (int)sizeof open) return 0;
    if (snprintf(close, sizeof close, "</%s>", tag) >= (int)sizeof close) return 0;
    size_t ol = strlen(open), cl = strlen(close);
    for (const char* p = s; p + ol <= e; p++) {
        if (!memcmp(p, open, ol)) {
            const char* body = p + ol;
            for (const char* q = body; q + cl <= e; q++) {
                if (!memcmp(q, close, cl)) {
                    decode_text(body, q, out, cap);
                    return 1;
                }
            }
            return 0;
        }
    }
    return 0;
}

int sce_trophy_parse_sfm(const char* xml, size_t len, sce_trophy_info* out, int max,
                         char* title, size_t title_size)
{
    if (!xml || (!out && max > 0)) return -1;
    if (title && title_size) title[0] = '\0';

    /* Work on a NUL-terminated copy: the signature comment and the search use strchr/strstr. */
    char* text = (char*)malloc(len + 1);
    if (!text) return -1;
    memcpy(text, xml, len);
    text[len] = '\0';

    const char* p = text;
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF)
        p += 3;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!strncmp(p, "<!--", 4)) {
        const char* endc = strstr(p, "-->");
        if (endc) p = endc + 3;
    }
    const char* tend = text + len;

    if (title && title_size) {
        const char* tt = strstr(p, "<title-name>");
        if (tt && tt < tend) get_element(tt, tend, "title-name", title, title_size);
    }

    int n = 0;
    const char* cur = p;
    while (cur < tend) {
        const char* t = strstr(cur, "<trophy ");
        if (!t || t >= tend) break;
        const char* close = strstr(t, "</trophy>");
        const char* head_end = strchr(t, '>');
        if (!close || close >= tend || !head_end || head_end > close) { cur = t + 8; continue; }

        if (n < max) {
            sce_trophy_info* r = &out[n];
            memset(r, 0, sizeof *r);
            char num[16] = "";
            char ttype[8] = "";
            char hid[8] = "";
            if (get_attr(t, head_end, "id", num, sizeof num)) r->id = atoi(num);
            if (get_attr(t, head_end, "ttype", ttype, sizeof ttype)) r->grade = ttype[0];
            if (get_attr(t, head_end, "hidden", hid, sizeof hid)) r->hidden = !strcmp(hid, "yes");
            get_element(head_end, close, "name", r->name, sizeof r->name);
            get_element(head_end, close, "detail", r->detail, sizeof r->detail);
            n++;
        }
        cur = close + 9;
    }

    free(text);
    return n;
}
