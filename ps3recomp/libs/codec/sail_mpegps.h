/*
 * ps3recomp - MPEG-2 Program Stream demuxer for cellSail's PAMF player
 *
 * Demon's Souls NOTES fix 71: the game's movies (*.pam) are PAMF files
 * whose payload is a plain MPEG-2 Program Stream of 2048-byte packs:
 * MPEG-2 video in PES 0xE0 and 16-bit big-endian LPCM in private stream 1
 * (0xBD, sub-id 0x40). The game imports no cellDmux/cellVdec/cellAdec, so
 * cellSail has to split the stream itself; this file does only that.
 *
 * Pure C: no globals, no guest memory, no threads. The caller reads the
 * file (from the PAMF data offset, be32 @0x08 * 2048) and feeds packs in
 * order; the demuxer calls back with
 *   - one video access unit per coded picture, in coded (decode) order.
 *     Sequence header, sequence/display extensions, user data and GOP header
 *     travel with the picture that follows them, so an AU is always
 *     decodable on its own as far as headers go; a sequence end code (B7)
 *     stays on the AU it ends and flushes it at once.
 *     pts90k is the PES PTS whose packet holds this picture's start code,
 *     or -1. PAMF carries one PTS per GOP (on the I picture, display time),
 *     so the player derives the rest at 90000/frame-rate ticks per frame.
 *   - LPCM payload bytes with the 4-byte "40 31 HH LL" private header
 *     removed, in stream order. These chunks are NOT sample aligned (a
 *     packet with a P-STD extension carries 2013 bytes, the others 2016),
 *     so n may be odd: the receiver must treat them as one byte stream and
 *     concatenate them before cutting samples or frames.
 *
 * Both callbacks run inside sail_ps_feed / sail_ps_flush on the caller's
 * thread; the buffers are only valid for the duration of the call.
 */

#ifndef PS3RECOMP_SAIL_MPEGPS_H
#define PS3RECOMP_SAIL_MPEGPS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sail_ps sail_ps;

typedef struct {
    /* One coded picture (plus the headers before it). pts90k = -1 when no
     * PTS belongs to this picture. */
    void (*video_au)(void* user, const uint8_t* au, size_t n, int64_t pts90k);
    /* LPCM bytes, big-endian 16-bit interleaved, header stripped; any n. */
    void (*lpcm)(void* user, const uint8_t* pcm_be16, size_t n);
    void* user;
} sail_ps_cb;

/* sail_ps_feed results below 0 */
#define SAIL_PS_ERR_SYNC    (-1)  /* a pack did not start with 00 00 01 BA */
#define SAIL_PS_ERR_PACKET  (-2)  /* a packet header was malformed / overran its pack */
#define SAIL_PS_ERR_AU      (-3)  /* video AU grew past the sanity cap; dropped */
#define SAIL_PS_ERR_ARG     (-4)

/* audio_subid: the private stream 1 sub-id to pass through (0x40 = first
 * LPCM stream, as PAMF's stream table at +0x0D says). Callbacks may be NULL.
 * Returns NULL on allocation failure. The cb struct is copied. */
sail_ps* sail_ps_create(const sail_ps_cb* cb, int audio_subid);

/* Feed stream bytes in order. Meant for whole 2048-byte packs (any number),
 * but a partial pack is kept and completed by the next call, so any chunking
 * works. Returns 0 when every pack parsed, else the first error seen; the
 * demuxer resynchronises on the next pack either way. */
int sail_ps_feed(sail_ps* ps, const uint8_t* data, size_t n);

/* End of data: emit the last pending picture AU (one not closed by a B7). */
void sail_ps_flush(sail_ps* ps);

/* The first sequence header (B3) plus the extensions right behind it (B5:
 * sequence extension, sequence display extension), start codes included -
 * what MF_MT_MPEG_SEQUENCE_HEADER wants. NULL (and *n = 0) until seen. */
const uint8_t* sail_ps_seq_header(const sail_ps* ps, size_t* n);

/* frame_rate_code from that sequence header (4 = 29.97, 3003 ticks/frame);
 * 0 until seen. */
int sail_ps_frame_rate_code(const sail_ps* ps);

/* Forget everything partial (pack carry, half-built AU, pending PTS) so the
 * stream can be fed again from its first pack (rewind / loop). The captured
 * sequence header and frame rate code are kept: they are stream properties
 * and the first AU repeats them anyway. */
void sail_ps_reset(sail_ps* ps);

void sail_ps_destroy(sail_ps* ps);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SAIL_MPEGPS_H */
