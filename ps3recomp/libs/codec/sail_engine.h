/*
 * ps3recomp - host playback engine behind cellSail (Demon's Souls NOTES fix 71)
 *
 * Plays a PAMF movie (MPEG-2 video + LPCM audio, the PS3 SDK's movie container):
 * a reader thread demuxes the program stream (sail_mpegps), a decoder thread runs
 * the pictures through the Media Foundation MPEG-2 decoder (vdec_mf) into a small
 * ring of RGBA frames, and the LPCM bytes go into a PCM ring. cellSail.c hands the
 * frames to the title's graphics adapter as they come due on a clock, and the PCM
 * to its sound adapter as the title pulls it. No guest memory is touched here
 * except through sail_engine_take_frame's destination.
 */
#ifndef PS3RECOMP_SAIL_ENGINE_H
#define PS3RECOMP_SAIL_ENGINE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sail_movie_info {
    char     path[512];       /* host path of the .pam */
    uint64_t data_off;        /* first pack (header be32 0x08 * 2048) */
    uint64_t data_size;
    int64_t  start_pts;       /* 90 kHz (header 0x56..) */
    int64_t  end_pts;
    int      width, height;   /* from the stream table (1280x720 here) */
    int      audio_channels;  /* first LPCM stream's channels; 0 = no audio */
    int      audio_subid;     /* its private-stream-1 sub id (0x40) */
} sail_movie_info;

/* Read a PAMF header from `host_path` (the first 2048 bytes are copied to hdr when
 * hdr != NULL). 1 = a PAMF this engine can play, 0 = not (other container / codec). */
int sail_movie_probe(const char* host_path, sail_movie_info* out, uint8_t* hdr2048);

/* Whether a decoder for the movies exists on this machine (cached). */
int sail_engine_decoder_available(void);

typedef struct sail_engine sail_engine;

sail_engine* sail_engine_create(const sail_movie_info* mi);
/* (Re)start from the first frame: joins running threads, clears every queue. */
void sail_engine_start(sail_engine* e);
/* Abort the threads (fast) and drop everything queued; sail_engine_start rewinds. */
void sail_engine_stop(sail_engine* e);
void sail_engine_destroy(sail_engine* e);

/* The next frame due at `clock90k`: frames more than one frame late are dropped
 * (when a newer one is ready), and one due within half a frame is copied as
 * tightly packed RGBA rows (`pitch` bytes apart) to guest memory at dst_ea.
 * Returns 1 with its PTS, 0 when none is due yet. */
int sail_engine_take_frame(sail_engine* e, int64_t clock90k, uint32_t dst_ea, uint32_t pitch,
                           int64_t* pts_out);
/* Up to `frames` interleaved sample frames (channels from the movie) as host s16;
 * returns how many were real -- the rest of `out` is filled with silence. */
int sail_engine_pull_pcm(sail_engine* e, int16_t* out, int frames);
/* Everything demuxed, decoded and handed out, and the audio drained -- or the
 * decoder failed to open (nothing will ever come). */
int sail_engine_finished(sail_engine* e);
/* Every video frame handed out (audio may still be buffered). */
int sail_engine_video_done(sail_engine* e);
/* Frame duration in 90 kHz ticks (3003 for 29.97 fps). */
int sail_engine_frame_ticks(const sail_engine* e);
/* Counters for the PS3_SAIL_LOG line. */
void sail_engine_stats(sail_engine* e, unsigned* shown, unsigned* dropped, unsigned* queued,
                       unsigned* pcm_ms, unsigned* underruns);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SAIL_ENGINE_H */
