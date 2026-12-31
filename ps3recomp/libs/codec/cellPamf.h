/*
 * ps3recomp - cellPamf HLE
 *
 * PAMF (PlayStation AV Media File) container parser. A PAMF file is a
 * 2048-byte-aligned header followed by an MPEG-2 Program Stream carrying
 * AVC or MPEG-2 video and ATRAC3plus, LPCM or AC3 audio. Titles use it for
 * cutscenes and FMVs, either through cellPamfReader* directly or through the
 * "database" cellSail hands out for a PAMF descriptor (Demon's Souls).
 *
 * Demon's Souls NOTES fix 71: the header layout, raw type codes, error codes
 * and info structs here used to be invented; they now follow the SDK and the
 * bytes of the game's own .pam files (header fields at 0x50-0x87, 0x30-byte
 * stream entries from 0x88).
 */

#ifndef PS3RECOMP_CELL_PAMF_H
#define PS3RECOMP_CELL_PAMF_H

#include "ps3emu/ps3types.h"
#include "ps3emu/error_codes.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------------
 * Error codes (SDK values, the 0x8061_05xx block).
 *
 * These used to be 0x8061_03xx, which is cellAtrac's block
 * (CELL_ATRAC_ERROR_API_FAIL is 0x80610301) -- invented, like cellAdec's were.
 * -----------------------------------------------------------------------*/
#define CELL_PAMF_ERROR_STREAM_NOT_FOUND     0x80610501
#define CELL_PAMF_ERROR_INVALID_PAMF         0x80610502
#define CELL_PAMF_ERROR_INVALID_ARG          0x80610503
#define CELL_PAMF_ERROR_UNKNOWN_TYPE         0x80610504
#define CELL_PAMF_ERROR_UNSUPPORTED_VERSION  0x80610505
#define CELL_PAMF_ERROR_UNKNOWN_STREAM       0x80610506
#define CELL_PAMF_ERROR_EP_NOT_FOUND         0x80610507
#define CELL_PAMF_ERROR_NOT_AVAILABLE        0x80610508
/* The old name for a bad header; kept so nothing that used it breaks. */
#define CELL_PAMF_ERROR_INVALID_HEADER       CELL_PAMF_ERROR_INVALID_PAMF

/* ---------------------------------------------------------------------------
 * Stream types (SDK numbering, what the cellPamfReader API takes and returns)
 * -----------------------------------------------------------------------*/
#define CELL_PAMF_STREAM_TYPE_AVC            0   /* H.264/AVC video */
#define CELL_PAMF_STREAM_TYPE_M2V            1   /* MPEG-2 video */
#define CELL_PAMF_STREAM_TYPE_ATRAC3PLUS     2   /* ATRAC3plus audio */
#define CELL_PAMF_STREAM_TYPE_PAMF_LPCM      3   /* LPCM audio */
#define CELL_PAMF_STREAM_TYPE_AC3            4   /* AC3 audio */
#define CELL_PAMF_STREAM_TYPE_USER_DATA      5   /* User data */
/* Wildcards: "any video" / "any audio". Demon's Souls counts and selects its
 * audio stream with 0x15 (func_00FDAD08, 089:9412). */
#define CELL_PAMF_STREAM_TYPE_VIDEO          0x14
#define CELL_PAMF_STREAM_TYPE_AUDIO          0x15

/* Raw stream type codes as stored in the PAMF stream table (entry byte 0) */
#define CELL_PAMF_CODEC_TYPE_AVC             0x1B
#define CELL_PAMF_CODEC_TYPE_M2V             0x02
#define CELL_PAMF_CODEC_TYPE_ATRAC3PLUS      0xDC
#define CELL_PAMF_CODEC_TYPE_LPCM            0x80
#define CELL_PAMF_CODEC_TYPE_AC3             0x81
#define CELL_PAMF_CODEC_TYPE_USER_DATA       0xDD

/* Audio info codes (CellPamf*Info.samplingFrequency / bitsPerSample) */
#define CELL_PAMF_FS_48K                     1
#define CELL_PAMF_BIT_LENGTH_16              1
#define CELL_PAMF_BIT_LENGTH_24              3

/* CellPamfM2vInfo.profileAndLevelIndication */
#define CELL_PAMF_M2V_MP_ML                  1
#define CELL_PAMF_M2V_MP_H14                 2
#define CELL_PAMF_M2V_MP_HL                  3
#define CELL_PAMF_M2V_UNKNOWN                255

/* cellPamfReaderInitialize attribute */
#define CELL_PAMF_ATTRIBUTE_VERIFY_ON        1

/* ---------------------------------------------------------------------------
 * PAMF header magic
 * -----------------------------------------------------------------------*/
#define CELL_PAMF_MAGIC         0x50414D46   /* "PAMF" */

/* ---------------------------------------------------------------------------
 * Guest (SDK) struct sizes. Everything the API writes into guest memory is
 * big-endian and stored field by field with vm_write*, at these layouts:
 *
 *   CellPamfAvcInfo (32)        u8 profileIdc, levelIdc, frameMbsOnlyFlag,
 *                               videoSignalInfoFlag, frameRateInfo,
 *                               aspectRatioIdc; be16 sarWidth @6, sarHeight @8,
 *                               horizontalSize @10, verticalSize @12,
 *                               frameCropLeft/Right/Top/Bottom @14..20;
 *                               u8 videoFormat @22, videoFullRangeFlag,
 *                               colourPrimaries, transferCharacteristics,
 *                               matrixCoefficients, entropyCodingModeFlag,
 *                               deblockingFilterFlag, minNumSlicePerPictureIdc,
 *                               nfwIdc, maxMeanBitrate @31
 *   CellPamfM2vInfo (24)        u8 profileAndLevelIndication, progressiveSequence,
 *                               videoSignalInfoFlag, frameRateInfo,
 *                               aspectRatioIdc; be16 sarWidth @6, sarHeight @8,
 *                               horizontalSize @10, verticalSize @12,
 *                               horizontalSizeValue @14, verticalSizeValue @16;
 *                               u8 videoFormat @18, videoFullRangeFlag,
 *                               colourPrimaries, transferCharacteristics,
 *                               matrixCoefficients @22
 *   CellPamfLpcmInfo (8)        be32 samplingFrequency, u8 numberOfChannels @4,
 *                               be16 bitsPerSample @6
 *   CellPamfAtrac3plusInfo (8)  be32 samplingFrequency, u8 numberOfChannels @4
 *   CellPamfAc3Info (8)         be32 samplingFrequency, u8 numberOfChannels @4
 *   CellPamfEp (24)             be32 indexN, be32 nThRefPictureOffset,
 *                               be32 pts.upper, be32 pts.lower, be64 rpnOffset
 *   CellCodecTimeStamp (8)      be32 upper, be32 lower
 *   CellCodecEsFilterId (16)    be32 filterIdMajor, filterIdMinor,
 *                               supplementalInfo1, supplementalInfo2
 *   CellPamfReader (128)        opaque to the title; never written (see the
 *                               host reader table in cellPamf.c)
 * -----------------------------------------------------------------------*/
#define CELL_PAMF_AVC_INFO_SIZE          32
#define CELL_PAMF_M2V_INFO_SIZE          24
#define CELL_PAMF_LPCM_INFO_SIZE         8
#define CELL_PAMF_ATRAC3PLUS_INFO_SIZE   8
#define CELL_PAMF_AC3_INFO_SIZE          8
#define CELL_PAMF_EP_SIZE                24

/* ---------------------------------------------------------------------------
 * Host-side parse of a PAMF header (pure; no guest memory involved)
 * -----------------------------------------------------------------------*/

/* Stream entries kept per header. A 2048-byte header holds at most 40; a
 * header with more streams parses the first PAMF_HOST_MAX_STREAMS and logs. */
#define PAMF_HOST_MAX_STREAMS 64

typedef struct PamfStreamDesc {
    u8  rawType;      /* entry +0x00: 0x1B / 0x02 / 0xDC / 0x80 / 0x81 / 0xDD */
    s8  sdkType;      /* CELL_PAMF_STREAM_TYPE_* 0..5, or -1 for an unknown code */
    u8  channel;      /* video: fidMajor & 0xF; audio and user data: fidMinor & 0xF */
    u8  fidMajor;     /* entry +0x04: PES stream id (0xE0.. video, 0xBD private 1) */
    u8  fidMinor;     /* entry +0x05: private sub-id (0x40.. LPCM, 0x30.. AC3, ...) */
    u32 epOffset;     /* entry +0x08: byte offset of this stream's EP table */
    u32 epNum;        /* entry +0x0C: EP count */
    u32 entryOffset;  /* header offset of the entry; codec info starts at +0x10 */
    /* Decoded codec info, for host consumers (the cellSail engine). */
    u16 width, height;        /* video: horizontal/vertical size value (1280x720) */
    u8  frameRateCode;        /* video: raw low nibble of info +2 (4 = 29.97) */
    u8  audioChannels;        /* audio: info +2 (2, 6 or 8) */
    u8  audioFsCode;          /* audio: info +3 (1 = 48 kHz) */
    u8  audioBitsCode;        /* LPCM: info +4 (0x40 = 16-bit, 0x80 = 24-bit) */
} PamfStreamDesc;

typedef struct PamfHeaderInfo {
    u32 version;        /* 0x04, ASCII as a be32 ("0041" = 0x30303431) */
    u32 headerSize;     /* be32(0x08) * 2048: the mux data starts here */
    u64 dataSize;       /* be32(0x0C) * 2048 bytes of mux data */
    u64 startPts;       /* be16(0x56) << 32 | be32(0x58), 90 kHz */
    u64 endPts;         /* be16(0x5C) << 32 | be32(0x5E), 90 kHz */
    u32 muxRateMax;     /* 0x62, in 50 bytes/s units (120000 = 48 Mbit/s) */
    u32 muxRateMin;     /* 0x66 */
    u8  numStreams;     /* byte 0x6D, as the header states it */
    u8  numParsed;      /* entries actually parsed (fit in the bytes given) */
    PamfStreamDesc streams[PAMF_HOST_MAX_STREAMS];
} PamfHeaderInfo;

/* Parse the first n bytes of a PAMF file. Returns CELL_OK, or
 * CELL_PAMF_ERROR_INVALID_PAMF for a missing magic or a header shorter than
 * its fixed part (0x88 bytes). Streams whose 0x30-byte entry does not fit in
 * n are dropped (numParsed < numStreams) rather than read out of bounds. */
s32 pamf_header_parse(const uint8_t* hdr, size_t n, PamfHeaderInfo* out);

/* ---------------------------------------------------------------------------
 * Host reader state. One per guest CellPamfReader EA, kept in a table in
 * cellPamf.c; the guest's own 128-byte struct is never touched.
 * -----------------------------------------------------------------------*/
typedef struct CellPamfReader {
    const u8*      hdr;           /* header bytes: guest memory (ReaderInitialize)
                                     or a host copy (pamf_reader_bind_host) */
    u32            hdrSize;       /* bytes of hdr that may be read */
    u64            fileSize;      /* as passed to ReaderInitialize, or header-derived */
    u8             currentStream; /* absolute stream index selected */
    u8             reserved[7];
    PamfHeaderInfo info;
} CellPamfReader;

/* Bind a host copy of a PAMF header to the guest CellPamfReader at reader_ea.
 * cellSailDescriptorCreateDatabase uses this: for a PAMF descriptor the
 * "database" IS a CellPamfReader, and Demon's Souls queries it with
 * GetNumberOfSpecificStreams / SetStreamWithTypeAndIndex /
 * GetStreamTypeAndChannel / GetStreamInfo without ever calling
 * cellPamfReaderInitialize. The bytes are copied, so hdr can be freed after.
 * Rebinding the same EA replaces the old copy and resets the selection.
 * Returns CELL_OK or a CELL_PAMF_ERROR_* (bad header, no slot, no memory). */
s32 pamf_reader_bind_host(uint32_t reader_ea, const uint8_t* hdr, size_t n);

/* Drop the reader bound to reader_ea (cellSailDescriptorDestroyDatabase).
 * Unknown EAs are ignored. */
void pamf_reader_unbind_host(uint32_t reader_ea);

/* The host reader for reader_ea, or NULL if none is bound/initialised. For
 * host consumers (the cellSail engine reading the selected stream). */
const CellPamfReader* pamf_reader_lookup_host(uint32_t reader_ea);

/* ---------------------------------------------------------------------------
 * Guest API. Pointer parameters are raw guest EAs (ppu_hle passes the PPC
 * registers through); every store goes through vm_write*.
 * -----------------------------------------------------------------------*/

/* Reader lifecycle */
s32 cellPamfReaderInitialize(CellPamfReader* reader, void* pamfAddr,
                              u64 fileSize, u32 attribute);
s32 cellPamfReaderGetPresentationStartTime(CellPamfReader* reader, void* pTimeStamp);
s32 cellPamfReaderGetPresentationEndTime(CellPamfReader* reader, void* pTimeStamp);
u32 cellPamfReaderGetMuxRateBound(CellPamfReader* reader);

/* Stream queries */
s32 cellPamfReaderGetNumberOfStreams(CellPamfReader* reader);
s32 cellPamfReaderGetNumberOfSpecificStreams(CellPamfReader* reader, u8 streamType);
s32 cellPamfReaderSetStreamWithType(CellPamfReader* reader, u8 streamType, u32 streamIndex);
s32 cellPamfReaderSetStreamWithTypeAndChannel(CellPamfReader* reader, u8 streamType, u8 channel);
s32 cellPamfReaderSetStreamWithTypeAndIndex(CellPamfReader* reader, u8 streamType, u8 streamIndex);
s32 cellPamfReaderSetStreamWithIndex(CellPamfReader* reader, u8 streamIndex);
s32 cellPamfReaderGetStreamTypeAndChannel(CellPamfReader* reader, u8* pType, u8* pCh);
s32 cellPamfReaderGetStreamInfo(CellPamfReader* reader, void* info, u32 infoSize);
s32 cellPamfReaderGetStreamIndex(CellPamfReader* reader);

/* Stream type queries */
s32 cellPamfStreamTypeToEsFilterId(u8 streamType, u8 channel, void* pEsFilterId);

/* Entry point navigation */
u32 cellPamfReaderGetNumberOfEp(CellPamfReader* reader);
s32 cellPamfReaderGetEp(CellPamfReader* reader, u32 epIndex, void* pEp);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_CELL_PAMF_H */
