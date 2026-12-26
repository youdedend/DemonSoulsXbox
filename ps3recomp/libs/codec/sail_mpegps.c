/*
 * ps3recomp - MPEG-2 Program Stream demuxer for cellSail's PAMF player
 *
 * Demon's Souls NOTES fix 71. See sail_mpegps.h for the contract. Layout of
 * the game's PAMF payload (checked on ds_title.pam / ds_opening.pam):
 *
 *   pack  00 00 01 BA, 14-byte MPEG-2 pack header (+ b13 & 7 stuffing),
 *         every pack exactly 2048 bytes
 *   BB    system header, once per GOP                       -> skipped
 *   BF    private stream 2, per-GOP picture size table     -> skipped (we
 *         split on start codes, which needs no trust in that table)
 *   BE    padding                                           -> skipped
 *   E0    video PES: 81 C1 + 13-byte header with PTS/DTS on the first PES of
 *         a GOP, 81 00 00 everywhere else; payload = MPEG-2 ES
 *   BD    private stream 1: payload "40 31 HH LL" + LPCM (2016 or 2013 bytes)
 *
 * Only helpers named sail_ps_* live here: gen_hle_nids.py registers every
 * non-static cell* / sys* / sce* function it finds, so none may appear.
 */

#include "sail_mpegps.h"

#include <stdlib.h>
#include <string.h>

#define PS_PACK_SIZE   2048u
/* A 1280x720 MPEG-2 picture at 30 Mbit/s is ~125 KB, an I picture rarely
 * above 1 MB. Anything near this cap means we lost the picture start codes;
 * drop the buffer rather than grow without bound on a corrupt file. */
#define PS_AU_MAX      (16u * 1024u * 1024u)
#define PS_SEQ_MAX     1024u
#define PS_NO_OFF      ((size_t)-1)

struct sail_ps {
    sail_ps_cb cb;
    int        audio_subid;

    /* partial pack carried between feeds */
    uint8_t    pack[PS_PACK_SIZE];
    size_t     pack_fill;

    /* video access unit being built */
    uint8_t*   au;
    size_t     au_len, au_cap;
    size_t     scan;          /* next au index to look for a start code at */
    uint64_t   au_base;       /* ES byte position of au[0] */
    uint64_t   es_pos;        /* ES bytes appended so far (== au_base + au_len) */
    int        seen_pic;      /* au holds a picture start code */
    int64_t    au_pts;        /* PTS of that picture, -1 none */

    /* PTS of the last PES that had one, waiting for the first picture start
     * code that begins at or after that PES's payload (ISO 13818-1 2.4.3.7:
     * the PTS belongs to the first AU whose start code commences in it). */
    int64_t    pend_pts;
    uint64_t   pend_pos;

    /* first sequence header + extensions */
    uint8_t    seq[PS_SEQ_MAX];
    size_t     seq_len;
    int        have_seq;
    size_t     seq_cap_off;   /* au index of the B3 being captured, or PS_NO_OFF */
    int        frame_rate_code;
};

/* ---------------------------------------------------------------------------
 * Video: start-code splitter
 * -----------------------------------------------------------------------*/

/* Hand au[0..p) out as one picture and slide the rest to the front. The
 * remainder is at most the tail of the PES just appended (~2 KB), so the
 * memmove is cheap. */
static void sail_ps_cut(sail_ps* ps, size_t p)
{
    if (p && ps->seen_pic && ps->cb.video_au)
        ps->cb.video_au(ps->cb.user, ps->au, p, ps->au_pts);
    memmove(ps->au, ps->au + p, ps->au_len - p);
    ps->au_len  -= p;
    ps->au_base += p;
    ps->scan     = ps->scan > p ? ps->scan - p : 0;
    if (ps->seq_cap_off != PS_NO_OFF)
        ps->seq_cap_off = ps->seq_cap_off >= p ? ps->seq_cap_off - p : PS_NO_OFF;
    ps->seen_pic = 0;
    ps->au_pts   = -1;
}

/* A start code 00 00 01 <code> begins at au[s]. Returns the index to resume
 * scanning from (just past the 4 start-code bytes, after any shift). */
static size_t sail_ps_on_code(sail_ps* ps, size_t s, uint8_t code)
{
    /* Finish capturing the first sequence header: it runs from its B3 up to
     * the first start code that is not one of its B5 extensions. */
    if (!ps->have_seq && ps->seq_cap_off != PS_NO_OFF && code != 0xB5) {
        size_t n = s - ps->seq_cap_off;
        if (n >= 12 && n <= PS_SEQ_MAX) {
            memcpy(ps->seq, ps->au + ps->seq_cap_off, n);
            ps->seq_len = n;
            ps->have_seq = 1;
            /* byte 7: aspect_ratio_information(4) | frame_rate_code(4) */
            ps->frame_rate_code = ps->seq[7] & 0x0F;
        }
        ps->seq_cap_off = PS_NO_OFF;
    }

    switch (code) {
    case 0x00: /* picture_start_code */
        if (ps->seen_pic) {
            sail_ps_cut(ps, s);
            s = 0;
        }
        ps->seen_pic = 1;
        if (ps->pend_pts >= 0 && ps->au_base + s >= ps->pend_pos) {
            ps->au_pts = ps->pend_pts;
            ps->pend_pts = -1;
        }
        break;
    case 0xB3: /* sequence_header_code */
    case 0xB8: /* group_start_code */
        /* Headers after slice data start the next picture's AU. */
        if (ps->seen_pic) {
            sail_ps_cut(ps, s);
            s = 0;
        }
        if (code == 0xB3 && !ps->have_seq)
            ps->seq_cap_off = s;
        break;
    case 0xB7: /* sequence_end_code: stays on the last AU, flushes it */
        sail_ps_cut(ps, s + 4);
        return 0;
    default:   /* slices, B2 user data, B5 extensions: part of the current AU */
        break;
    }
    return s + 4;
}

/* Scan au[scan..] for start codes. A code needs its 4th byte present, so the
 * last 3 bytes stay unscanned until more data arrives. */
static void sail_ps_scan(sail_ps* ps)
{
    size_t i = ps->scan;
    while (i + 3 < ps->au_len) {
        /* look for the 0x01 of 00 00 01 at j = i+2 .. au_len-2 */
        const uint8_t* hit = (const uint8_t*)memchr(ps->au + i + 2, 0x01,
                                                    ps->au_len - 1 - (i + 2));
        if (!hit) {
            i = ps->au_len - 3;
            break;
        }
        size_t j = (size_t)(hit - ps->au);
        if (ps->au[j - 1] == 0 && ps->au[j - 2] == 0) {
            i = sail_ps_on_code(ps, j - 2, ps->au[j + 1]);
        } else {
            i = j - 1; /* next window starts its 0x01 search at j+1 */
        }
    }
    ps->scan = i;
}

static int sail_ps_video(sail_ps* ps, const uint8_t* p, size_t n)
{
    int rc = 0;
    if (!n)
        return 0;
    if (ps->au_len + n > ps->au_cap) {
        size_t cap = ps->au_cap ? ps->au_cap : 256u * 1024u;
        while (cap < ps->au_len + n)
            cap *= 2;
        if (cap > PS_AU_MAX + 4096u) {
            /* runaway AU: no picture boundary in 16 MB. Drop it. */
            ps->au_base += ps->au_len;
            ps->au_len = 0;
            ps->scan = 0;
            ps->seen_pic = 0;
            ps->au_pts = -1;
            ps->seq_cap_off = PS_NO_OFF;
            rc = SAIL_PS_ERR_AU;
            if (n > ps->au_cap)
                return rc;
        } else {
            uint8_t* nb = (uint8_t*)realloc(ps->au, cap);
            if (!nb)
                return SAIL_PS_ERR_AU;
            ps->au = nb;
            ps->au_cap = cap;
        }
    }
    memcpy(ps->au + ps->au_len, p, n);
    ps->au_len += n;
    ps->es_pos += n;
    sail_ps_scan(ps);
    return rc;
}

/* ---------------------------------------------------------------------------
 * Packs and PES packets
 * -----------------------------------------------------------------------*/

static int64_t sail_ps_read_ts(const uint8_t* b)
{
    return ((int64_t)((b[0] >> 1) & 7) << 30) | ((int64_t)b[1] << 22) |
           ((int64_t)(b[2] >> 1) << 15) | ((int64_t)b[3] << 7) | (b[4] >> 1);
}

static int sail_ps_pack(sail_ps* ps, const uint8_t* pk)
{
    int rc = 0;
    if (pk[0] != 0 || pk[1] != 0 || pk[2] != 1 || pk[3] != 0xBA)
        return SAIL_PS_ERR_SYNC;
    /* MPEG-2 pack header ('01' marker bits); an MPEG-1 one would be 12 bytes */
    if ((pk[4] & 0xC0) != 0x40)
        return SAIL_PS_ERR_SYNC;
    size_t off = 14u + (pk[13] & 7u);

    while (off + 6 <= PS_PACK_SIZE) {
        const uint8_t* h = pk + off;
        if (h[0] != 0 || h[1] != 0 || h[2] != 1)
            return rc ? rc : SAIL_PS_ERR_PACKET;
        uint8_t id = h[3];
        if (id == 0xB9) /* program end */
            break;
        size_t len = ((size_t)h[4] << 8) | h[5];
        size_t end = off + 6 + len;
        if (end > PS_PACK_SIZE || len == 0)
            return SAIL_PS_ERR_PACKET;

        if (id == 0xE0 || id == 0xBD) {
            /* MPEG-2 PES header: '10' flags1, flags2 (PTS_DTS in 0xC0),
             * header_data_length; payload follows it. */
            if (len < 3 || (h[6] & 0xC0) != 0x80) {
                rc = SAIL_PS_ERR_PACKET;
            } else {
                size_t hdr = 9u + h[8];
                if (off + hdr > end) {
                    rc = SAIL_PS_ERR_PACKET;
                } else {
                    const uint8_t* pl = h + hdr;
                    size_t pn = end - (off + hdr);
                    if (id == 0xE0) {
                        if ((h[7] & 0x80) && h[8] >= 5) {
                            ps->pend_pts = sail_ps_read_ts(h + 9);
                            ps->pend_pos = ps->es_pos;
                        }
                        int vr = sail_ps_video(ps, pl, pn);
                        if (vr && !rc)
                            rc = vr;
                    } else if (pn >= 4 && pl[0] == (uint8_t)ps->audio_subid) {
                        /* skip "40 31 HH LL"; HHLL points at the first 960-byte
                         * audio unit, which a byte-stream consumer ignores */
                        if (ps->cb.lpcm && pn > 4)
                            ps->cb.lpcm(ps->cb.user, pl + 4, pn - 4);
                    }
                }
            }
        }
        /* BB system header, BE padding, BF private 2, other streams: skip */
        off = end;
    }
    return rc;
}

/* ---------------------------------------------------------------------------
 * Public API
 * -----------------------------------------------------------------------*/

sail_ps* sail_ps_create(const sail_ps_cb* cb, int audio_subid)
{
    sail_ps* ps = (sail_ps*)calloc(1, sizeof(*ps));
    if (!ps)
        return NULL;
    if (cb)
        ps->cb = *cb;
    ps->audio_subid = audio_subid;
    ps->au_pts = -1;
    ps->pend_pts = -1;
    ps->seq_cap_off = PS_NO_OFF;
    return ps;
}

int sail_ps_feed(sail_ps* ps, const uint8_t* data, size_t n)
{
    int rc = 0, r;
    if (!ps || (!data && n))
        return SAIL_PS_ERR_ARG;

    /* complete a pack left over from the previous call */
    if (ps->pack_fill) {
        size_t take = PS_PACK_SIZE - ps->pack_fill;
        if (take > n)
            take = n;
        memcpy(ps->pack + ps->pack_fill, data, take);
        ps->pack_fill += take;
        data += take;
        n -= take;
        if (ps->pack_fill < PS_PACK_SIZE)
            return 0;
        ps->pack_fill = 0;
        r = sail_ps_pack(ps, ps->pack);
        if (r && !rc)
            rc = r;
    }
    while (n >= PS_PACK_SIZE) {
        r = sail_ps_pack(ps, data);
        if (r && !rc)
            rc = r;
        data += PS_PACK_SIZE;
        n -= PS_PACK_SIZE;
    }
    if (n) {
        memcpy(ps->pack, data, n);
        ps->pack_fill = n;
    }
    return rc;
}

void sail_ps_flush(sail_ps* ps)
{
    if (!ps)
        return;
    /* A trailing partial pack cannot be parsed; the game's files end on a
     * whole pack, so it is simply dropped. */
    ps->pack_fill = 0;
    /* The bytes still unscanned (< 3) can hold no start code that matters. */
    /* emits only when the AU holds a picture; bare headers are discarded */
    sail_ps_cut(ps, ps->au_len);
    ps->scan = 0;
    ps->seq_cap_off = PS_NO_OFF;
    ps->pend_pts = -1;
}

const uint8_t* sail_ps_seq_header(const sail_ps* ps, size_t* n)
{
    if (!ps || !ps->have_seq) {
        if (n)
            *n = 0;
        return NULL;
    }
    if (n)
        *n = ps->seq_len;
    return ps->seq;
}

int sail_ps_frame_rate_code(const sail_ps* ps)
{
    return ps ? ps->frame_rate_code : 0;
}

void sail_ps_reset(sail_ps* ps)
{
    if (!ps)
        return;
    ps->pack_fill = 0;
    ps->au_len = 0;
    ps->scan = 0;
    ps->au_base = 0;
    ps->es_pos = 0;
    ps->seen_pic = 0;
    ps->au_pts = -1;
    ps->pend_pts = -1;
    ps->pend_pos = 0;
    ps->seq_cap_off = PS_NO_OFF;
}

void sail_ps_destroy(sail_ps* ps)
{
    if (!ps)
        return;
    free(ps->au);
    free(ps);
}
