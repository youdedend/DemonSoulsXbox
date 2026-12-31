/*
 * ps3recomp - cellPamf HLE implementation
 *
 * Parses PAMF container headers to extract stream information for titles
 * that drive cellDmux/cellVdec/cellAdec themselves, and for cellSail's PAMF
 * "database" (Demon's Souls, which never calls cellPamfReaderInitialize).
 *
 * Demon's Souls NOTES fix 71: the old parser read an invented layout (stream
 * table offset at 0x10, count at 0x14, 24-byte entries, raw types 1..6) and
 * reported 0 streams for every real file. The layout below is read off the
 * game's own movies (ds_title.pam, ds_opening.pam, ds_advertise.pam) and
 * agrees with RPCS3's PamfHeader.
 */

#include "cellPamf.h"
#include "../../runtime/ppu/ppu_memory.h"   /* GUEST_PTR, vm_write*: guest EA -> host pointer */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------------------
 * PAMF file header layout (big-endian on disc; identical in all six DeS
 * movies apart from the sizes and the end PTS)
 *
 * Offset  Size  Description
 * 0x00    4     Magic "PAMF"
 * 0x04    4     Version, ASCII ("0041")
 * 0x08    4     Data offset in 2048-byte units (1: mux data starts at 0x800)
 * 0x0C    4     Data size in 2048-byte units
 * 0x10    64    reserved (zero)
 * 0x50    4     Table size, counted from 0x54
 * 0x56    2+4   Presentation start PTS: be16 high bits, be32 low bits (90 kHz)
 * 0x5C    2+4   Presentation end PTS, same split
 * 0x62    4     Mux rate max, 50 bytes/s units (120000 = 48 Mbit/s)
 * 0x66    4     Mux rate min
 * 0x6D    1     Stream count
 * 0x70    4     Table data size
 * 0x74    12    Start/end PTS again
 * 0x86    2     Stream count again
 * 0x88    0x30  Stream entries, one per stream:
 *                 +0x00 u8   raw type (0x1B AVC, 0x02 M2V, 0xDC ATRAC3+,
 *                            0x80 LPCM, 0x81 AC3, 0xDD user data)
 *                 +0x04 u8   PES stream id   (0xE0.. video, 0xBD private 1)
 *                 +0x05 u8   private sub-id  (0x40.. LPCM, 0x30.. AC3,
 *                            0x20.. user data, 0x00.. ATRAC3+)
 *                 +0x08 be32 EP table byte offset, +0x0C be32 EP count
 *                 +0x10 32   codec info (see GetStreamInfo)
 *
 * The 48-bit PTS fields are not 4-byte aligned, which is why everything is
 * read through byte helpers rather than a packed struct.
 * -----------------------------------------------------------------------*/

#define PAMF_OFF_MAGIC            0x00
#define PAMF_OFF_VERSION          0x04
#define PAMF_OFF_DATA_OFFSET      0x08
#define PAMF_OFF_DATA_SIZE        0x0C
#define PAMF_OFF_START_PTS_HI     0x56
#define PAMF_OFF_START_PTS_LO     0x58
#define PAMF_OFF_END_PTS_HI       0x5C
#define PAMF_OFF_END_PTS_LO       0x5E
#define PAMF_OFF_MUX_RATE_MAX     0x62
#define PAMF_OFF_MUX_RATE_MIN     0x66
#define PAMF_OFF_STREAM_COUNT     0x6D
#define PAMF_OFF_STREAMS          0x88

#define PAMF_STREAM_ENTRY_SIZE    0x30
#define PAMF_STREAM_INFO_OFF      0x10   /* codec info within an entry */
#define PAMF_SECTOR               2048u
#define PAMF_EP_ENTRY_SIZE        12     /* be16 value0, be16 pts hi, be32 pts lo, be32 rpn */

/* ---------------------------------------------------------------------------
 * Endian helpers (PAMF is big-endian)
 * -----------------------------------------------------------------------*/
static u32 be32(const void* p)
{
    const u8* b = (const u8*)p;
    return ((u32)b[0] << 24) | ((u32)b[1] << 16) | ((u32)b[2] << 8) | b[3];
}

static u16 be16(const void* p)
{
    const u8* b = (const u8*)p;
    return (u16)(((u16)b[0] << 8) | b[1]);
}

static void put16(u8* b, u16 v) { b[0] = (u8)(v >> 8); b[1] = (u8)v; }
static void put32(u8* b, u32 v)
{
    b[0] = (u8)(v >> 24); b[1] = (u8)(v >> 16); b[2] = (u8)(v >> 8); b[3] = (u8)v;
}

/* Store a struct already laid out big-endian in b. Byte stores keep the
 * SPU-coherence and write-watch hooks that a raw memcpy to GUEST_PTR would
 * skip; the structs here are at most 32 bytes. */
static void guest_store(u32 ea, const u8* b, u32 n)
{
    for (u32 i = 0; i < n; i++)
        vm_write8(ea + i, b[i]);
}

static u32 ea_of(const void* guest_ptr) { return (u32)(uintptr_t)guest_ptr; }

/* ---------------------------------------------------------------------------
 * Raw-type to SDK-type conversion
 * -----------------------------------------------------------------------*/
static s8 raw_type_to_sdk(u8 rawType)
{
    switch (rawType) {
    case CELL_PAMF_CODEC_TYPE_AVC:        return CELL_PAMF_STREAM_TYPE_AVC;
    case CELL_PAMF_CODEC_TYPE_M2V:        return CELL_PAMF_STREAM_TYPE_M2V;
    case CELL_PAMF_CODEC_TYPE_ATRAC3PLUS: return CELL_PAMF_STREAM_TYPE_ATRAC3PLUS;
    case CELL_PAMF_CODEC_TYPE_LPCM:       return CELL_PAMF_STREAM_TYPE_PAMF_LPCM;
    case CELL_PAMF_CODEC_TYPE_AC3:        return CELL_PAMF_STREAM_TYPE_AC3;
    case CELL_PAMF_CODEC_TYPE_USER_DATA:  return CELL_PAMF_STREAM_TYPE_USER_DATA;
    default:                              return -1;
    }
}

static int sdk_is_video(s8 t) { return t == CELL_PAMF_STREAM_TYPE_AVC || t == CELL_PAMF_STREAM_TYPE_M2V; }
static int sdk_is_audio(s8 t)
{
    return t == CELL_PAMF_STREAM_TYPE_ATRAC3PLUS || t == CELL_PAMF_STREAM_TYPE_PAMF_LPCM ||
           t == CELL_PAMF_STREAM_TYPE_AC3;
}

/* Does a stream of SDK type `have` satisfy a query for `want`? `want` may be
 * one of the wildcards: Demon's Souls asks for 0x15 "any audio" and expects
 * its LPCM stream (func_00FDAD08, 089:9412). */
static int type_matches(s8 have, u8 want)
{
    if (have < 0)
        return 0;
    if (want == CELL_PAMF_STREAM_TYPE_VIDEO) return sdk_is_video(have);
    if (want == CELL_PAMF_STREAM_TYPE_AUDIO) return sdk_is_audio(have);
    return have == (s8)want;
}

static const char* sdk_type_name(s8 t)
{
    switch (t) {
    case CELL_PAMF_STREAM_TYPE_AVC:        return "AVC";
    case CELL_PAMF_STREAM_TYPE_M2V:        return "M2V";
    case CELL_PAMF_STREAM_TYPE_ATRAC3PLUS: return "ATRAC3+";
    case CELL_PAMF_STREAM_TYPE_PAMF_LPCM:  return "LPCM";
    case CELL_PAMF_STREAM_TYPE_AC3:        return "AC3";
    case CELL_PAMF_STREAM_TYPE_USER_DATA:  return "USERDATA";
    default:                               return "?";
    }
}

/* ---------------------------------------------------------------------------
 * Header parse (pure host code; the unit test drives it directly)
 * -----------------------------------------------------------------------*/
s32 pamf_header_parse(const uint8_t* hdr, size_t n, PamfHeaderInfo* out)
{
    if (!out)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    if (!hdr || n < PAMF_OFF_STREAMS)
        return (s32)CELL_PAMF_ERROR_INVALID_PAMF;
    if (be32(hdr + PAMF_OFF_MAGIC) != CELL_PAMF_MAGIC)
        return (s32)CELL_PAMF_ERROR_INVALID_PAMF;

    u32 dataOffSectors = be32(hdr + PAMF_OFF_DATA_OFFSET);
    /* A header bigger than 4 GB is garbage; refuse it rather than wrap. */
    if (dataOffSectors > 0x1FFFFFu)
        return (s32)CELL_PAMF_ERROR_INVALID_PAMF;

    out->version    = be32(hdr + PAMF_OFF_VERSION);
    out->headerSize = dataOffSectors * PAMF_SECTOR;
    out->dataSize   = (u64)be32(hdr + PAMF_OFF_DATA_SIZE) * PAMF_SECTOR;
    out->startPts   = ((u64)be16(hdr + PAMF_OFF_START_PTS_HI) << 32) | be32(hdr + PAMF_OFF_START_PTS_LO);
    out->endPts     = ((u64)be16(hdr + PAMF_OFF_END_PTS_HI) << 32) | be32(hdr + PAMF_OFF_END_PTS_LO);
    out->muxRateMax = be32(hdr + PAMF_OFF_MUX_RATE_MAX);
    out->muxRateMin = be32(hdr + PAMF_OFF_MUX_RATE_MIN);
    out->numStreams = hdr[PAMF_OFF_STREAM_COUNT];

    /* Entries past the header proper (data offset) are mux data, not table;
     * entries past n were not given to us. Either way stop there. */
    size_t limit = n;
    if (out->headerSize && out->headerSize < limit)
        limit = out->headerSize;

    u32 i;
    for (i = 0; i < out->numStreams; i++) {
        size_t off = PAMF_OFF_STREAMS + (size_t)i * PAMF_STREAM_ENTRY_SIZE;
        if (i >= PAMF_HOST_MAX_STREAMS || off + PAMF_STREAM_ENTRY_SIZE > limit) {
            printf("[cellPamf] header states %u streams, only %u fit (%zu bytes given)\n",
                   out->numStreams, i, n);
            break;
        }
        const u8* e  = hdr + off;
        const u8* ci = e + PAMF_STREAM_INFO_OFF;
        PamfStreamDesc* d = &out->streams[i];
        d->rawType     = e[0];
        d->sdkType     = raw_type_to_sdk(e[0]);
        d->fidMajor    = e[4];
        d->fidMinor    = e[5];
        d->epOffset    = be32(e + 0x08);
        d->epNum       = be32(e + 0x0C);
        d->entryOffset = (u32)off;
        if (sdk_is_video(d->sdkType)) {
            /* Video: the channel is the PES id's low nibble (0xE0 + ch). */
            d->channel       = d->fidMajor & 0x0F;
            d->frameRateCode = ci[2] & 0x0F;
            if (d->sdkType == CELL_PAMF_STREAM_TYPE_M2V) {
                d->width  = be16(ci + 0x0C);   /* horizontal_size_value */
                d->height = be16(ci + 0x0E);
            } else {
                /* AVC stores only macroblock counts (low byte); cropping is
                 * left to the GetStreamInfo consumer. */
                d->width  = (u16)(ci[0x09] * 16);
                d->height = (u16)(ci[0x0B] * 16);
            }
        } else if (d->sdkType >= 0) {
            /* Audio and user data: the private sub-id's low nibble. */
            d->channel = d->fidMinor & 0x0F;
            if (sdk_is_audio(d->sdkType)) {
                d->audioChannels = ci[2];
                d->audioFsCode   = ci[3];
                d->audioBitsCode = ci[4];
            }
        } else {
            d->channel = 0xFF;
        }
    }
    out->numParsed = (u8)i;
    return CELL_OK;
}

static void log_header(const char* who, u32 ea, const PamfHeaderInfo* h)
{
    char ver[5];
    for (int k = 0; k < 4; k++) {
        u8 c = (u8)(h->version >> (24 - 8 * k));
        ver[k] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
    }
    ver[4] = 0;
    printf("[cellPamf] %s(reader=0x%08X): v%s %u streams, data @0x%X (+%llu bytes), "
           "pts %llu..%llu, muxRate=%u\n",
           who, ea, ver, h->numParsed, h->headerSize, (unsigned long long)h->dataSize,
           (unsigned long long)h->startPts, (unsigned long long)h->endPts, h->muxRateMax);
    for (u32 i = 0; i < h->numParsed; i++) {
        const PamfStreamDesc* d = &h->streams[i];
        if (sdk_is_audio(d->sdkType))
            printf("[cellPamf]   stream[%u]: raw 0x%02X %s ch%u id %02X/%02X, %u channels "
                   "fs code %u bits code 0x%02X\n",
                   i, d->rawType, sdk_type_name(d->sdkType), d->channel, d->fidMajor,
                   d->fidMinor, d->audioChannels, d->audioFsCode, d->audioBitsCode);
        else
            printf("[cellPamf]   stream[%u]: raw 0x%02X %s ch%u id %02X/%02X, %ux%u frc %u\n",
                   i, d->rawType, sdk_type_name(d->sdkType), d->channel, d->fidMajor,
                   d->fidMinor, d->width, d->height, d->frameRateCode);
    }
}

/* ---------------------------------------------------------------------------
 * Reader state lives HOST-side, keyed by the guest EA.
 *
 * The SDK's CellPamfReader is 128 opaque guest bytes (Demon's Souls sizes its
 * cellSail database at 0x80 for exactly that). Our state holds host pointers
 * and a parsed table, so it cannot live in those bytes; key off the EA
 * instead and never write the guest's copy -- titles treat it as opaque.
 *
 * A slot is claimed only by ReaderInitialize / pamf_reader_bind_host. Queries
 * on an EA nobody set up fail with INVALID_ARG; they used to claim a zeroed
 * slot and dereference its NULL header.
 *
 * When every slot is taken the least recently claimed one is recycled, so a
 * title (or cellSail) that never destroys its readers cannot wedge the table.
 * Not thread-safe: setup and queries come from the guest thread that owns
 * the movie, as on hardware where the reader is plain memory.
 * -----------------------------------------------------------------------*/
#define PAMF_MAX_READERS 16
typedef struct PamfSlot {
    u32            ea;
    int            in_use;
    u32            stamp;    /* claim order, for recycling */
    u8*            owned;    /* host header copy (bind), freed on reuse */
    CellPamfReader r;
} PamfSlot;
static PamfSlot s_readers[PAMF_MAX_READERS];
static u32      s_stamp;

static PamfSlot* pamf_slot_find(u32 ea)
{
    if (!ea)
        return NULL;
    for (int i = 0; i < PAMF_MAX_READERS; i++)
        if (s_readers[i].in_use && s_readers[i].ea == ea)
            return &s_readers[i];
    return NULL;
}

static void pamf_slot_release(PamfSlot* s)
{
    free(s->owned);
    memset(s, 0, sizeof(*s));
}

/* Find or claim the slot for ea, emptied and ready to fill. */
static PamfSlot* pamf_slot_claim(u32 ea)
{
    PamfSlot* s = pamf_slot_find(ea);
    if (!s) {
        for (int i = 0; i < PAMF_MAX_READERS && !s; i++)
            if (!s_readers[i].in_use)
                s = &s_readers[i];
    }
    if (!s) {
        s = &s_readers[0];
        for (int i = 1; i < PAMF_MAX_READERS; i++)
            if (s_readers[i].stamp < s->stamp)
                s = &s_readers[i];
        printf("[cellPamf] reader table full; recycling the slot of 0x%08X for 0x%08X\n",
               s->ea, ea);
    }
    pamf_slot_release(s);
    s->in_use = 1;
    s->ea     = ea;
    s->stamp  = ++s_stamp;
    return s;
}

static CellPamfReader* pamf_host(CellPamfReader* guest_ea)
{
    PamfSlot* s = pamf_slot_find(ea_of(guest_ea));
    return s ? &s->r : NULL;
}

static const PamfStreamDesc* cur_desc(const CellPamfReader* r)
{
    if (!r || r->currentStream >= r->info.numParsed)
        return NULL;
    return &r->info.streams[r->currentStream];
}

/* ---------------------------------------------------------------------------
 * Host binding (cellSail's PAMF database)
 * -----------------------------------------------------------------------*/
s32 pamf_reader_bind_host(uint32_t reader_ea, const uint8_t* hdr, size_t n)
{
    if (!reader_ea || !hdr)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    /* Parse before claiming, so a bad header leaves an existing binding be. */
    PamfHeaderInfo tmp;
    s32 rc = pamf_header_parse(hdr, n, &tmp);
    if (rc != CELL_OK) {
        printf("[cellPamf] bind_host(0x%08X): not a PAMF header (%zu bytes)\n", reader_ea, n);
        return rc;
    }

    /* Only the header is needed; the caller may hand over more. */
    size_t keep = n;
    if (tmp.headerSize && tmp.headerSize < keep)
        keep = tmp.headerSize;
    u8* copy = (u8*)malloc(keep);
    if (!copy)
        return (s32)CELL_PAMF_ERROR_NOT_AVAILABLE;
    memcpy(copy, hdr, keep);

    PamfSlot* s = pamf_slot_claim(reader_ea);
    s->owned        = copy;
    s->r.hdr        = copy;
    s->r.hdrSize    = (u32)keep;
    s->r.fileSize   = (u64)tmp.headerSize + tmp.dataSize;
    s->r.currentStream = 0;
    s->r.info       = tmp;
    log_header("bind_host", reader_ea, &s->r.info);
    return CELL_OK;
}

void pamf_reader_unbind_host(uint32_t reader_ea)
{
    PamfSlot* s = pamf_slot_find(reader_ea);
    if (s)
        pamf_slot_release(s);
}

const CellPamfReader* pamf_reader_lookup_host(uint32_t reader_ea)
{
    PamfSlot* s = pamf_slot_find(reader_ea);
    return s ? &s->r : NULL;
}

/* ---------------------------------------------------------------------------
 * Reader lifecycle
 * -----------------------------------------------------------------------*/

s32 cellPamfReaderInitialize(CellPamfReader* reader, void* pamfAddr,
                              u64 fileSize, u32 attribute)
{
    u32 rea = ea_of(reader), pea = ea_of(pamfAddr);

    printf("[cellPamf] ReaderInitialize(reader=0x%08X, addr=0x%08X, size=%llu, attr=%u)\n",
           rea, pea, (unsigned long long)fileSize, attribute);

    /* fileSize 0 is legal: the SDK then takes the size from the header. */
    if (!rea || !pea || (fileSize && fileSize < PAMF_OFF_STREAMS))
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    const u8* base = GUEST_PTR(pamfAddr, const u8*);
    u32 magic = be32(base + PAMF_OFF_MAGIC);
    if (magic != CELL_PAMF_MAGIC) {
        printf("[cellPamf] Invalid PAMF magic: 0x%08X\n", magic);
        return (s32)CELL_PAMF_ERROR_INVALID_PAMF;
    }

    /* The header proper is data_offset sectors; read no further than that,
     * the caller's size, or the end of the 4 GB guest space. */
    u64 n = (u64)be32(base + PAMF_OFF_DATA_OFFSET) * PAMF_SECTOR;
    if (n < PAMF_SECTOR || n > 0x10000000ull)
        n = PAMF_SECTOR;
    if (fileSize && fileSize < n)
        n = fileSize;
    if ((u64)pea + n > 0x100000000ull)
        n = 0x100000000ull - pea;

    PamfHeaderInfo tmp;
    s32 rc = pamf_header_parse(base, (size_t)n, &tmp);
    if (rc != CELL_OK)
        return rc;

    PamfSlot* s = pamf_slot_claim(rea);
    s->r.hdr      = base;        /* guest memory, valid while the title keeps it */
    s->r.hdrSize  = (u32)n;
    s->r.fileSize = fileSize ? fileSize : (u64)tmp.headerSize + tmp.dataSize;
    s->r.currentStream = 0;
    s->r.info     = tmp;
    log_header("ReaderInitialize", rea, &s->r.info);
    return CELL_OK;
}

/* CellCodecTimeStamp is {be32 upper, be32 lower}: the 48-bit PTS split. */
static s32 write_timestamp(void* pTimeStamp, u64 pts)
{
    u32 ea = ea_of(pTimeStamp);
    if (!ea)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    vm_write32(ea + 0, (u32)(pts >> 32));
    vm_write32(ea + 4, (u32)pts);
    return CELL_OK;
}

s32 cellPamfReaderGetPresentationStartTime(CellPamfReader* reader, void* pTimeStamp)
{
    reader = pamf_host(reader);
    if (!reader)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    return write_timestamp(pTimeStamp, reader->info.startPts);
}

s32 cellPamfReaderGetPresentationEndTime(CellPamfReader* reader, void* pTimeStamp)
{
    reader = pamf_host(reader);
    if (!reader)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    return write_timestamp(pTimeStamp, reader->info.endPts);
}

u32 cellPamfReaderGetMuxRateBound(CellPamfReader* reader)
{
    reader = pamf_host(reader);
    if (!reader)
        return 0;
    return reader->info.muxRateMax;
}

/* ---------------------------------------------------------------------------
 * Stream queries
 * -----------------------------------------------------------------------*/

s32 cellPamfReaderGetNumberOfStreams(CellPamfReader* reader)
{
    reader = pamf_host(reader);
    if (!reader)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    return reader->info.numParsed;
}

s32 cellPamfReaderGetNumberOfSpecificStreams(CellPamfReader* reader, u8 streamType)
{
    reader = pamf_host(reader);
    if (!reader)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    s32 count = 0;
    for (u32 i = 0; i < reader->info.numParsed; i++)
        if (type_matches(reader->info.streams[i].sdkType, streamType))
            count++;
    return count;
}

/* Select the streamIndex-th stream matching streamType (wildcards allowed).
 * Returns the absolute index, or a negative CELL_PAMF_ERROR_*. */
static s32 select_by_type_and_index(CellPamfReader* r, u8 streamType, u32 streamIndex)
{
    if (streamType > CELL_PAMF_STREAM_TYPE_USER_DATA &&
        streamType != CELL_PAMF_STREAM_TYPE_VIDEO && streamType != CELL_PAMF_STREAM_TYPE_AUDIO)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    u32 found = 0;
    for (u32 i = 0; i < r->info.numParsed; i++) {
        if (!type_matches(r->info.streams[i].sdkType, streamType))
            continue;
        if (found == streamIndex) {
            r->currentStream = (u8)i;
            return (s32)i;
        }
        found++;
    }
    return (s32)CELL_PAMF_ERROR_STREAM_NOT_FOUND;
}

/* Not an SDK export (no title imports it); kept for anything in-tree that
 * used it. Same as SetStreamWithTypeAndIndex but returns CELL_OK. */
s32 cellPamfReaderSetStreamWithType(CellPamfReader* reader, u8 streamType, u32 streamIndex)
{
    reader = pamf_host(reader);
    if (!reader)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    s32 rc = select_by_type_and_index(reader, streamType, streamIndex);
    return rc < 0 ? rc : CELL_OK;
}

/* NID 0x28B4E2C1. Demon's Souls: SetStreamWithTypeAndIndex(rd, 0x15, i) to
 * pick its audio stream. Returns the absolute stream index on success. */
s32 cellPamfReaderSetStreamWithTypeAndIndex(CellPamfReader* reader, u8 streamType, u8 streamIndex)
{
    reader = pamf_host(reader);
    if (!reader)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    return select_by_type_and_index(reader, streamType, streamIndex);
}

/* Select the stream of an exact type (no wildcards, as in the SDK) whose
 * channel is `channel`. Used to forward to SetStreamWithType, which treated
 * the channel as an index; real files number channels from 0 in order, so
 * that only differed for sparse channel numbers. Returns the index. */
s32 cellPamfReaderSetStreamWithTypeAndChannel(CellPamfReader* reader, u8 streamType, u8 channel)
{
    reader = pamf_host(reader);
    if (!reader)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    if (streamType > CELL_PAMF_STREAM_TYPE_USER_DATA)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    for (u32 i = 0; i < reader->info.numParsed; i++) {
        const PamfStreamDesc* d = &reader->info.streams[i];
        if (d->sdkType == (s8)streamType && d->channel == channel) {
            reader->currentStream = (u8)i;
            return (s32)i;
        }
    }
    return (s32)CELL_PAMF_ERROR_STREAM_NOT_FOUND;
}

s32 cellPamfReaderSetStreamWithIndex(CellPamfReader* reader, u8 streamIndex)
{
    reader = pamf_host(reader);
    if (!reader)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    if (streamIndex >= reader->info.numParsed)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    reader->currentStream = streamIndex;
    return (s32)streamIndex;
}

/* NID 0x9AB20793. Writes the selected stream's SDK type and channel as u8s;
 * Demon's Souls branches on type 3 (LPCM) next (089:9751). */
s32 cellPamfReaderGetStreamTypeAndChannel(CellPamfReader* reader, u8* pType, u8* pCh)
{
    reader = pamf_host(reader);
    if (!reader)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    const PamfStreamDesc* d = cur_desc(reader);
    if (!d)
        return (s32)CELL_PAMF_ERROR_STREAM_NOT_FOUND;

    if (ea_of(pType))
        vm_write8(ea_of(pType), (u8)d->sdkType);   /* 0xFF for an unknown raw type */
    if (ea_of(pCh))
        vm_write8(ea_of(pCh), d->channel);
    return CELL_OK;
}

static u8 m2v_profile_level(u8 pli)
{
    /* MPEG-2 profile_and_level_indication: Main profile (4) with level
     * Main (8) / High-1440 (6) / High (4). DeS movies are 0x44, Main@High. */
    switch (pli) {
    case 0x48: return CELL_PAMF_M2V_MP_ML;
    case 0x46: return CELL_PAMF_M2V_MP_H14;
    case 0x44: return CELL_PAMF_M2V_MP_HL;
    default:   return CELL_PAMF_M2V_UNKNOWN;
    }
}

/* SDK frameRateInfo counts from 0 at 24000/1001; the stream's code (as in
 * MPEG-2 frame_rate_code) counts from 1. DeS: code 4 -> 3 = 30000/1001. */
static u8 frame_rate_info(u8 x2) { u8 c = x2 & 0x0F; return c ? (u8)(c - 1) : 0; }

/* ---------------------------------------------------------------------------
 * Stream info. Codec info sits at entry +0x10; layouts per type:
 *
 *   AVC   +0 profileIdc  +1 levelIdc  +2 frameMbsOnly(b7) videoSignalInfo(b6)
 *         frameRate(b3..0)  +3 aspectRatioIdc  +4/+6 be16 sarW/sarH
 *         +8/+0xA be16 width/height in macroblocks (low byte)
 *         +0xC..+0x13 be16 crop L/R/T/B  +0x14 videoFormat(b7..5)
 *         fullRange(b4)  +0x15..0x17 colour primaries/transfer/matrix
 *         +0x18 entropy(b7) deblock(b6) minSlice(b5..4) nfw(b1..0)
 *         +0x19 maxMeanBitrate
 *   M2V   +0 profile_and_level  +2 progressive(b7) videoSignalInfo(b6)
 *         frameRate(b3..0)  +3 aspectRatioIdc  +4/+6 be16 sarW/sarH
 *         +8/+0xA be16 width/height in macroblocks (low byte)
 *         +0xC/+0xE be16 horizontal/vertical_size_value (1280/720)
 *         +0x14..0x17 as AVC
 *   audio +2 channels (2, 6, 8)  +3 fs code (1 = 48 kHz)
 *         +4 LPCM bits (0x40 = 16, 0x80 = 24)
 *
 * The outputs are SDK structs written big-endian (sizes in cellPamf.h); the
 * old code filled host structs host-endian and had no M2V case at all.
 * -----------------------------------------------------------------------*/

s32 cellPamfReaderGetStreamInfo(CellPamfReader* reader, void* info, u32 infoSize)
{
    reader = pamf_host(reader);
    u32 out = ea_of(info);
    if (!reader || !out)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    const PamfStreamDesc* d = cur_desc(reader);
    if (!d)
        return (s32)CELL_PAMF_ERROR_STREAM_NOT_FOUND;

    const u8* ci = reader->hdr + d->entryOffset + PAMF_STREAM_INFO_OFF;
    u8 b[32];
    memset(b, 0, sizeof(b));

    switch (d->sdkType) {
    case CELL_PAMF_STREAM_TYPE_AVC: {
        if (infoSize < CELL_PAMF_AVC_INFO_SIZE)
            return (s32)CELL_PAMF_ERROR_INVALID_ARG;
        u8 vsi = (ci[2] >> 6) & 1;
        b[0] = ci[0];
        b[1] = ci[1];
        b[2] = (ci[2] >> 7) & 1;
        b[3] = vsi;
        b[4] = frame_rate_info(ci[2]);
        b[5] = ci[3];
        if (ci[3] == 0xFF) {                 /* Extended_SAR: explicit ratio */
            put16(b + 6, be16(ci + 4));
            put16(b + 8, be16(ci + 6));
        }
        put16(b + 10, (u16)(ci[0x09] * 16));
        put16(b + 12, (u16)(ci[0x0B] * 16));
        put16(b + 14, be16(ci + 0x0C));
        put16(b + 16, be16(ci + 0x0E));
        put16(b + 18, be16(ci + 0x10));
        put16(b + 20, be16(ci + 0x12));
        if (vsi) {
            b[22] = ci[0x14] >> 5;
            b[23] = (ci[0x14] >> 4) & 1;
            b[24] = ci[0x15];
            b[25] = ci[0x16];
            b[26] = ci[0x17];
        }
        b[27] = (ci[0x18] >> 7) & 1;
        b[28] = (ci[0x18] >> 6) & 1;
        b[29] = (ci[0x18] >> 4) & 3;
        b[30] = ci[0x18] & 3;
        b[31] = ci[0x19];
        guest_store(out, b, CELL_PAMF_AVC_INFO_SIZE);
        printf("[cellPamf] AVC info: profile=%u level=%u %ux%u frameRateInfo=%u aspect=%u\n",
               b[0], b[1], be16(b + 10), be16(b + 12), b[4], b[5]);
        break;
    }

    case CELL_PAMF_STREAM_TYPE_M2V: {
        if (infoSize < CELL_PAMF_M2V_INFO_SIZE)
            return (s32)CELL_PAMF_ERROR_INVALID_ARG;
        u8 vsi = (ci[2] >> 6) & 1;
        b[0] = m2v_profile_level(ci[0]);
        b[1] = (ci[2] >> 7) & 1;
        b[2] = vsi;
        b[3] = frame_rate_info(ci[2]);
        b[4] = ci[3];
        if (ci[3] == 0xFF) {
            put16(b + 6, be16(ci + 4));
            put16(b + 8, be16(ci + 6));
        }
        put16(b + 10, (u16)(ci[0x09] * 16));
        put16(b + 12, (u16)(ci[0x0B] * 16));
        put16(b + 14, be16(ci + 0x0C));
        put16(b + 16, be16(ci + 0x0E));
        if (vsi) {
            b[18] = ci[0x14] >> 5;
            b[19] = (ci[0x14] >> 4) & 1;
            b[20] = ci[0x15];
            b[21] = ci[0x16];
            b[22] = ci[0x17];
        }
        guest_store(out, b, CELL_PAMF_M2V_INFO_SIZE);
        printf("[cellPamf] M2V info: pl=%u %ux%u (%ux%u) progressive=%u frameRateInfo=%u aspect=%u\n",
               b[0], be16(b + 14), be16(b + 16), be16(b + 10), be16(b + 12), b[1], b[3], b[4]);
        break;
    }

    case CELL_PAMF_STREAM_TYPE_PAMF_LPCM:
        if (infoSize < CELL_PAMF_LPCM_INFO_SIZE)
            return (s32)CELL_PAMF_ERROR_INVALID_ARG;
        /* {be32 fs, u8 ch @+4, be16 bits @+6}: Demon's Souls passes 8 and
         * reads the channel count at +4 to pick its 2/6/8-ch voice
         * (089:9751-9761). 48 kHz is the only rate PAMF defines. */
        put32(b + 0, CELL_PAMF_FS_48K);
        b[4] = ci[2];
        put16(b + 6, ci[4] == 0x80 ? CELL_PAMF_BIT_LENGTH_24 : CELL_PAMF_BIT_LENGTH_16);
        guest_store(out, b, CELL_PAMF_LPCM_INFO_SIZE);
        printf("[cellPamf] LPCM info: %u ch, fs code %u, bits code 0x%02X\n",
               ci[2], ci[3], ci[4]);
        break;

    case CELL_PAMF_STREAM_TYPE_ATRAC3PLUS:
    case CELL_PAMF_STREAM_TYPE_AC3:
        /* CellPamfAtrac3plusInfo / CellPamfAc3Info: {be32 fs, u8 ch @+4} */
        if (infoSize < CELL_PAMF_ATRAC3PLUS_INFO_SIZE)
            return (s32)CELL_PAMF_ERROR_INVALID_ARG;
        put32(b + 0, CELL_PAMF_FS_48K);
        b[4] = ci[2];
        guest_store(out, b, CELL_PAMF_ATRAC3PLUS_INFO_SIZE);
        printf("[cellPamf] %s info: %u ch\n", sdk_type_name(d->sdkType), ci[2]);
        break;

    case CELL_PAMF_STREAM_TYPE_USER_DATA:
        /* The SDK has no info struct for user data. */
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    default:
        return (s32)CELL_PAMF_ERROR_UNKNOWN_TYPE;
    }

    return CELL_OK;
}

s32 cellPamfReaderGetStreamIndex(CellPamfReader* reader)
{
    reader = pamf_host(reader);
    if (!reader)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    return reader->currentStream;
}

/* CellCodecEsFilterId {be32 major, minor, supplementalInfo1, 2} for a type
 * and channel: the PES ids the demuxer filters on. The old version stored
 * two bytes through the raw guest EA as a host pointer. */
s32 cellPamfStreamTypeToEsFilterId(u8 streamType, u8 channel, void* pEsFilterId)
{
    u32 out = ea_of(pEsFilterId);
    if (!out || channel >= 16)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    u32 major, minor = 0, sup1 = 0;
    switch (streamType) {
    case CELL_PAMF_STREAM_TYPE_AVC:        major = 0xE0 + channel; sup1 = 1; break;
    case CELL_PAMF_STREAM_TYPE_M2V:        major = 0xE0 + channel; break;
    case CELL_PAMF_STREAM_TYPE_ATRAC3PLUS: major = 0xBD; minor = 0x00 + channel; break;
    case CELL_PAMF_STREAM_TYPE_PAMF_LPCM:  major = 0xBD; minor = 0x40 + channel; break;
    case CELL_PAMF_STREAM_TYPE_AC3:        major = 0xBD; minor = 0x30 + channel; break;
    case CELL_PAMF_STREAM_TYPE_USER_DATA:  major = 0xBD; minor = 0x20 + channel; break;
    default:
        return (s32)CELL_PAMF_ERROR_UNKNOWN_TYPE;
    }
    vm_write32(out + 0x0, major);
    vm_write32(out + 0x4, minor);
    vm_write32(out + 0x8, sup1);
    vm_write32(out + 0xC, 0);
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Entry point navigation (per selected stream). None of the DeS movies has
 * an EP table (count 0 everywhere).
 * -----------------------------------------------------------------------*/

/* The SDK returns the count; the old version took an out-pointer, which a
 * title calling it with one argument would have written through r4 garbage. */
u32 cellPamfReaderGetNumberOfEp(CellPamfReader* reader)
{
    reader = pamf_host(reader);
    const PamfStreamDesc* d = cur_desc(reader);
    return d ? d->epNum : 0;
}

/* CellPamfEp {be32 indexN, be32 nThRefPictureOffset, CellCodecTimeStamp pts,
 * be64 rpnOffset}, from 12-byte table entries at the stream's EP offset. */
s32 cellPamfReaderGetEp(CellPamfReader* reader, u32 epIndex, void* pEp)
{
    reader = pamf_host(reader);
    u32 out = ea_of(pEp);
    if (!reader || !out)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    const PamfStreamDesc* d = cur_desc(reader);
    if (!d)
        return (s32)CELL_PAMF_ERROR_STREAM_NOT_FOUND;
    if (epIndex >= d->epNum)
        return (s32)CELL_PAMF_ERROR_EP_NOT_FOUND;

    u64 off = (u64)d->epOffset + (u64)epIndex * PAMF_EP_ENTRY_SIZE;
    if (off + PAMF_EP_ENTRY_SIZE > reader->hdrSize)
        return (s32)CELL_PAMF_ERROR_NOT_AVAILABLE;

    const u8* e = reader->hdr + off;
    u16 v0 = be16(e);
    vm_write32(out + 0x00, (u32)(v0 >> 14) + 1);
    vm_write32(out + 0x04, (u32)(v0 & 0x3FFF) * PAMF_SECTOR);
    vm_write32(out + 0x08, be16(e + 2));
    vm_write32(out + 0x0C, be32(e + 4));
    vm_write64(out + 0x10, (u64)be32(e + 8) * PAMF_SECTOR);
    return CELL_OK;
}
