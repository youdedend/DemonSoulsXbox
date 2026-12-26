/*
 * ps3recomp - MPEG-2 video decoder through Windows Media Foundation
 *
 * cellSail's movie engine (sail_engine.c) needs one video decoder: every
 * Demon's Souls movie is MPEG-2 Main@High 1280x720 at 29.97 fps in a PAMF
 * program stream (Demon's Souls NOTES fix 71). FFmpeg is not part of the
 * shipped build, but every desktop Windows has the MPEG-2 decoder MFT
 * (msmpeg2vdec.dll), so this file drives it from C with COBJMACROS -- the
 * libs/codec glob only picks up .c files.
 *
 * Usage: open with the stream's sequence header, feed one picture access
 * unit (sequence/GOP headers ride with the picture that follows them) per
 * vdec_mf_decode, and receive decoded frames in DISPLAY order through the
 * callback. The MFT holds frames for reordering, so an AU may produce no
 * frame and a later one may produce two; vdec_mf_drain hands out the rest at
 * the end of the stream, vdec_mf_flush drops them for a rewind.
 *
 * Threads: every function may be called from any thread, one at a time per
 * decoder (no internal lock). COM must be initialised on the calling thread;
 * each entry point does CoInitializeEx(COINIT_MULTITHREADED) itself the
 * first time a thread calls in (a thread-local flag), and a thread that is
 * already an STA is fine too because the MFT is free-threaded and we call
 * it through raw pointers. MFStartup runs once per process and is never
 * undone (Media Foundation stays up for the life of the process).
 *
 * On non-Windows hosts every call fails: probe 0, open NULL.
 */

#ifndef PS3RECOMP_VDEC_MF_H
#define PS3RECOMP_VDEC_MF_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct vdec_mf vdec_mf;

/* One decoded frame as I420 planes (y is w x h, u and v (w+1)/2 x (h+1)/2).
 * The pointers are valid only during the call: they may point straight into
 * the MFT's locked output buffer. pts90k is the frame's presentation time in
 * 90 kHz ticks (see vdec_mf_decode for where it comes from). */
typedef void (*vdec_mf_frame_fn)(void* user, const uint8_t* y, const uint8_t* u,
                                 const uint8_t* v, int ystride, int cstride,
                                 int w, int h, int64_t pts90k);

/* 1 if an MPEG-2 decoder MFT can be created and accepts an MPEG-2 input
 * type, else 0 (no Media Foundation, a Windows "N" edition without the Media
 * Feature Pack, non-Windows). The answer is computed once and cached. */
int vdec_mf_probe(void);

/* A decoder for a w x h stream. seq_hdr/seq_n are the stream's first
 * sequence header and its extensions (the bytes from 00 00 01 B3 up to the
 * GOP header or first picture), passed to the MFT as
 * MF_MT_MPEG_SEQUENCE_HEADER; NULL/0 is allowed because the headers are
 * also in-band. frame_rate_code is the sequence header's 4-bit code
 * (4 = 30000/1001); 0 or an unknown code means 30000/1001. NULL on failure. */
vdec_mf* vdec_mf_open(int w, int h, const uint8_t* seq_hdr, size_t seq_n,
                      int frame_rate_code);

/* Feed one picture AU. pts90k is that picture's presentation time in 90 kHz
 * ticks, or negative when unknown. Frames that become ready are passed to fn
 * in display order before the call returns. Returns the number of frames
 * emitted (>= 0), or a negative HRESULT when the MFT rejected the data; the
 * decoder stays usable after an error.
 *
 * Output PTS: the MFT's sample times are converted back to 90 kHz when it
 * keeps them (pts90k is passed in as 100 ns units). Frames that come out
 * without a time, or every frame when no input had a pts, are numbered
 * sequentially: last emitted pts + one frame at frame_rate_code (or the
 * first input pts, or 0, for the first frame). */
int vdec_mf_decode(vdec_mf* d, const uint8_t* au, size_t n, int64_t pts90k,
                   vdec_mf_frame_fn fn, void* user);

/* End of stream: emit every frame the MFT still holds, then leave the
 * decoder ready for a new stream (the next AU should start with a sequence
 * header and a closed GOP, as a rewind does). Returns frames emitted or a
 * negative HRESULT. */
int vdec_mf_drain(vdec_mf* d, vdec_mf_frame_fn fn, void* user);

/* Rewind / abort: drop every frame held and every queued input without
 * emitting anything. The next AU is marked as a discontinuity. */
void vdec_mf_flush(vdec_mf* d);

void vdec_mf_close(vdec_mf* d);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_VDEC_MF_H */
