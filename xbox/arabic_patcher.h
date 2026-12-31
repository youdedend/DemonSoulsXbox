#pragma once
// Built-in Arabic translation: the open asset pack reader and the codecs the patcher needs.
//
//   ArabicPack     arabic_pack.bin (magic DSAR, version 1, CRC32, zlib sections; see tools/build_arabic_pack.py)
//   Inflate*/Zlib  RFC 1951 inflate and RFC 1950 zlib, self-contained (no stb symbols, no zlib link)
//   DcxDecompress  EDGE (raw deflate or stored blocks), DFLT and DCP-DFLT containers
//   DcxCompress    EDGE with comp=0 64 KiB blocks, DFLT and DCP-DFLT with stored zlib blocks (lossless)
//   Bnd3Parse / Bnd3Rebuild   BND3 archives: header, flags, ids, names and alignment preserved
//   FmgRead / FmgWrite        big-endian v1 FMG string tables (UTF-16BE)
//   Shape / Visual / WrapArabicToWidth / ToGameText   arshape.py: presentation forms, bidi, wrap
//   CcmParse / CcmWrite       ccm.py font tables;   TpfParse / TpfRebuild   souls_formats.Tpf (in place)
//   PatchFont                 make_ar_font.build: glyph cells, digits, dirty BC3 blocks only
//   PatchMenuDrb              drb_rtl.py: right alignment and the "HUD表示" retarget (size unchanged)
//
// Pure C++17. No Windows or WinRT headers, no exceptions, no macros. Every parser bounds-checks each offset,
// size and count against the buffer length before it reads or writes. The layouts follow
// tools/souls_formats.py and translations/arabic/fmg.py in timboat/demons-souls-recomp.
//
// Not in this part (Round 69c): the menu TPF patch (Title, HUD labels, banners), DetectRelease, the callback
// overlay entry point (BuildArabicOverlay) and the ISO source helper (MakeIsoSourceReader).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <set>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace xbox::arabic {

using Bytes = std::vector<uint8_t>;
inline constexpr size_t kNpos = static_cast<size_t>(-1);

namespace detail {

inline bool Fail(std::string* err, const char* msg) {
    if (err) *err = msg;
    return false;
}

inline bool Has(size_t size, size_t off, size_t len) { return off <= size && len <= size - off; }

inline bool RdBE32(const uint8_t* p, size_t size, size_t off, uint32_t& v) {
    if (!Has(size, off, 4)) return false;
    v = (uint32_t(p[off]) << 24) | (uint32_t(p[off + 1]) << 16) | (uint32_t(p[off + 2]) << 8) | uint32_t(p[off + 3]);
    return true;
}
inline bool RdLE32(const uint8_t* p, size_t size, size_t off, uint32_t& v) {
    if (!Has(size, off, 4)) return false;
    v = uint32_t(p[off]) | (uint32_t(p[off + 1]) << 8) | (uint32_t(p[off + 2]) << 16) | (uint32_t(p[off + 3]) << 24);
    return true;
}
inline bool RdLE16(const uint8_t* p, size_t size, size_t off, uint16_t& v) {
    if (!Has(size, off, 2)) return false;
    v = uint16_t(p[off] | (p[off + 1] << 8));
    return true;
}
// endian-aware 32-bit read for BND3 (big = true for big-endian files)
inline bool RdU32(const uint8_t* p, size_t size, size_t off, bool big, uint32_t& v) {
    return big ? RdBE32(p, size, off, v) : RdLE32(p, size, off, v);
}
inline void PutBE32(Bytes& b, size_t off, uint32_t v) {
    b[off] = uint8_t(v >> 24); b[off + 1] = uint8_t(v >> 16); b[off + 2] = uint8_t(v >> 8); b[off + 3] = uint8_t(v);
}
inline void PutLE32(Bytes& b, size_t off, uint32_t v) {
    b[off] = uint8_t(v); b[off + 1] = uint8_t(v >> 8); b[off + 2] = uint8_t(v >> 16); b[off + 3] = uint8_t(v >> 24);
}
inline void PutU32(Bytes& b, size_t off, uint32_t v, bool big) { big ? PutBE32(b, off, v) : PutLE32(b, off, v); }
inline void PushBE32(Bytes& b, uint32_t v) {
    b.push_back(uint8_t(v >> 24)); b.push_back(uint8_t(v >> 16)); b.push_back(uint8_t(v >> 8)); b.push_back(uint8_t(v));
}
inline void PushLE32(Bytes& b, uint32_t v) {
    b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8)); b.push_back(uint8_t(v >> 16)); b.push_back(uint8_t(v >> 24));
}

inline size_t FindTag(const Bytes& d, const char* tag4, size_t from) {
    for (size_t i = from; i + 4 <= d.size(); ++i)
        if (std::memcmp(d.data() + i, tag4, 4) == 0) return i;
    return kNpos;
}

}  // namespace detail

// ------------------------------------------------------------------------------------------- checksums

inline uint32_t Crc32(const uint8_t* p, size_t n) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

inline uint32_t Adler32(const uint8_t* p, size_t n) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; ++i) {
        a = (a + p[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

// ------------------------------------------------------------------------------------------- inflate

namespace detail {

struct BitReader {
    const uint8_t* p;
    size_t n;
    size_t pos = 0;
    uint32_t buf = 0;
    unsigned cnt = 0;

    // Reads `need` (0..16) bits, least significant first. Bytes are loaded only when needed, so after any
    // read fewer than 8 bits are buffered and `pos` is the first byte not yet used.
    bool Bits(unsigned need, uint32_t& v) {
        while (cnt < need) {
            if (pos >= n) return false;
            buf |= uint32_t(p[pos++]) << cnt;
            cnt += 8;
        }
        v = buf & ((1u << need) - 1u);
        buf >>= need;
        cnt -= need;
        return true;
    }
    void AlignByte() { buf = 0; cnt = 0; }
};

struct Huff {
    uint16_t count[16];
    uint16_t symbol[288];
};

// 0 = complete, > 0 = incomplete (allowed for distance codes), < 0 = over-subscribed (rejected)
inline int BuildHuff(Huff& h, const uint8_t* len, unsigned n) {
    for (auto& c : h.count) c = 0;
    for (unsigned s = 0; s < n; ++s) h.count[len[s]]++;
    if (h.count[0] == n) return 0;
    int left = 1;
    for (unsigned l = 1; l < 16; ++l) {
        left <<= 1;
        left -= h.count[l];
        if (left < 0) return left;
    }
    uint16_t offs[16];
    offs[1] = 0;
    for (unsigned l = 1; l < 15; ++l) offs[l + 1] = uint16_t(offs[l] + h.count[l]);
    for (unsigned s = 0; s < n; ++s)
        if (len[s] != 0) h.symbol[offs[len[s]]++] = uint16_t(s);
    return left;
}

inline bool DecodeSym(BitReader& br, const Huff& h, unsigned& sym) {
    int code = 0, first = 0, index = 0;
    for (unsigned l = 1; l <= 15; ++l) {
        uint32_t bit;
        if (!br.Bits(1, bit)) return false;
        code |= int(bit);
        const int count = h.count[l];
        if (code - count < first) {
            if (code - first < 0) return false;
            const size_t idx = size_t(index) + size_t(code - first);
            if (idx >= 288) return false;
            sym = h.symbol[idx];
            return true;
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return false;
}

inline constexpr uint16_t kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27,
                                          31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
inline constexpr uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                          2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
inline constexpr uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                           193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193,
                                           12289, 16385, 24577};
inline constexpr uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
                                           6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

inline bool InflateCodes(BitReader& br, const Huff& lit, const Huff& dist, Bytes& out, size_t maxOut,
                         std::string* err) {
    for (;;) {
        unsigned sym;
        if (!DecodeSym(br, lit, sym)) return Fail(err, "inflate: bad literal/length code");
        if (sym < 256) {
            if (out.size() >= maxOut) return Fail(err, "inflate: output limit");
            out.push_back(uint8_t(sym));
            continue;
        }
        if (sym == 256) return true;
        sym -= 257;
        if (sym >= 29) return Fail(err, "inflate: bad length symbol");
        uint32_t e = 0;
        if (!br.Bits(kLenExtra[sym], e)) return Fail(err, "inflate: truncated");
        const size_t len = size_t(kLenBase[sym]) + e;
        unsigned ds = 0;
        if (!DecodeSym(br, dist, ds) || ds >= 30) return Fail(err, "inflate: bad distance code");
        if (!br.Bits(kDistExtra[ds], e)) return Fail(err, "inflate: truncated");
        const size_t d = size_t(kDistBase[ds]) + e;
        if (d > out.size()) return Fail(err, "inflate: distance before start");
        if (len > maxOut - out.size()) return Fail(err, "inflate: output limit");
        const size_t from = out.size() - d;
        for (size_t i = 0; i < len; ++i) {
            const uint8_t b = out[from + i];
            out.push_back(b);
        }
    }
}

}  // namespace detail

// Raw deflate (RFC 1951). Appends to `out`; out.size() never exceeds maxOut. `consumed` = input bytes used.
inline bool InflateRaw(const uint8_t* in, size_t inLen, Bytes& out, size_t maxOut, size_t& consumed,
                       std::string* err) {
    if (out.size() > maxOut) return detail::Fail(err, "inflate: output limit");
    detail::BitReader br{in, inLen};
    bool last = false;
    while (!last) {
        uint32_t v = 0;
        if (!br.Bits(1, v)) return detail::Fail(err, "inflate: truncated");
        last = v != 0;
        if (!br.Bits(2, v)) return detail::Fail(err, "inflate: truncated");
        if (v == 0) {
            br.AlignByte();
            uint32_t len = 0, nlen = 0;
            if (!br.Bits(16, len) || !br.Bits(16, nlen)) return detail::Fail(err, "inflate: truncated stored");
            if ((len ^ 0xFFFFu) != nlen) return detail::Fail(err, "inflate: stored length check");
            if (len > inLen - br.pos) return detail::Fail(err, "inflate: truncated stored");
            if (len > maxOut - out.size()) return detail::Fail(err, "inflate: output limit");
            out.insert(out.end(), in + br.pos, in + br.pos + len);
            br.pos += len;
        } else if (v == 1) {
            detail::Huff lit, dist;
            uint8_t lens[288];
            for (unsigned i = 0; i < 144; ++i) lens[i] = 8;
            for (unsigned i = 144; i < 256; ++i) lens[i] = 9;
            for (unsigned i = 256; i < 280; ++i) lens[i] = 7;
            for (unsigned i = 280; i < 288; ++i) lens[i] = 8;
            detail::BuildHuff(lit, lens, 288);
            for (unsigned i = 0; i < 30; ++i) lens[i] = 5;
            detail::BuildHuff(dist, lens, 30);
            if (!detail::InflateCodes(br, lit, dist, out, maxOut, err)) return false;
        } else if (v == 2) {
            uint32_t hlit = 0, hdist = 0, hclen = 0;
            if (!br.Bits(5, hlit) || !br.Bits(5, hdist) || !br.Bits(4, hclen))
                return detail::Fail(err, "inflate: truncated header");
            const unsigned nlen = hlit + 257, ndist = hdist + 1, ncode = hclen + 4;
            if (nlen > 286 || ndist > 30) return detail::Fail(err, "inflate: bad table sizes");
            static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            uint8_t lengths[320];
            std::memset(lengths, 0, sizeof lengths);
            for (unsigned i = 0; i < ncode; ++i) {
                uint32_t x = 0;
                if (!br.Bits(3, x)) return detail::Fail(err, "inflate: truncated header");
                lengths[order[i]] = uint8_t(x);
            }
            detail::Huff lencode;
            if (detail::BuildHuff(lencode, lengths, 19) != 0) return detail::Fail(err, "inflate: bad code-length code");
            std::memset(lengths, 0, sizeof lengths);
            unsigned index = 0;
            const unsigned total = nlen + ndist;
            while (index < total) {
                unsigned sym = 0;
                if (!detail::DecodeSym(br, lencode, sym)) return detail::Fail(err, "inflate: bad length code");
                if (sym < 16) {
                    lengths[index++] = uint8_t(sym);
                    continue;
                }
                uint8_t fill = 0;
                uint32_t rep = 0;
                if (sym == 16) {
                    if (index == 0) return detail::Fail(err, "inflate: repeat with no previous length");
                    fill = lengths[index - 1];
                    if (!br.Bits(2, rep)) return detail::Fail(err, "inflate: truncated");
                    rep += 3;
                } else if (sym == 17) {
                    if (!br.Bits(3, rep)) return detail::Fail(err, "inflate: truncated");
                    rep += 3;
                } else {
                    if (!br.Bits(7, rep)) return detail::Fail(err, "inflate: truncated");
                    rep += 11;
                }
                if (rep > total - index) return detail::Fail(err, "inflate: length repeat overflow");
                while (rep--) lengths[index++] = fill;
            }
            if (lengths[256] == 0) return detail::Fail(err, "inflate: no end-of-block code");
            detail::Huff lit, dist;
            if (detail::BuildHuff(lit, lengths, nlen) < 0) return detail::Fail(err, "inflate: bad literal code");
            if (detail::BuildHuff(dist, lengths + nlen, ndist) < 0) return detail::Fail(err, "inflate: bad distance code");
            if (!detail::InflateCodes(br, lit, dist, out, maxOut, err)) return false;
        } else {
            return detail::Fail(err, "inflate: block type 3");
        }
    }
    consumed = br.pos;
    return true;
}

// zlib stream (RFC 1950): 2-byte header, raw deflate, big-endian Adler-32 trailer.
inline bool InflateZlib(const uint8_t* in, size_t n, Bytes& out, size_t maxOut, std::string* err) {
    if (n < 6) return detail::Fail(err, "zlib: too short");
    const uint8_t cmf = in[0], flg = in[1];
    if ((cmf & 0x0F) != 8 || (cmf >> 4) > 7 || ((unsigned(cmf) << 8) | flg) % 31u != 0 || (flg & 0x20))
        return detail::Fail(err, "zlib: bad header");
    const size_t start = out.size();
    size_t consumed = 0;
    if (!InflateRaw(in + 2, n - 2, out, maxOut, consumed, err)) return false;
    const size_t p = 2 + consumed;
    uint32_t want = 0;
    if (!detail::RdBE32(in, n, p, want)) return detail::Fail(err, "zlib: missing checksum");
    if (Adler32(out.data() + start, out.size() - start) != want) return detail::Fail(err, "zlib: checksum mismatch");
    return true;
}

// zlib stream with stored (uncompressed) blocks only. Lossless; valid RFC 1950 / 1951.
inline Bytes ZlibStored(const uint8_t* p, size_t n) {
    Bytes o;
    o.reserve(n + n / 65535 * 5 + 16);
    o.push_back(0x78);
    o.push_back(0x01);
    size_t off = 0;
    do {
        const uint32_t len = uint32_t(n - off < 65535 ? n - off : 65535);
        const bool last = off + len == n;
        o.push_back(last ? 1 : 0);
        o.push_back(uint8_t(len));
        o.push_back(uint8_t(len >> 8));
        o.push_back(uint8_t(~len));
        o.push_back(uint8_t((~len) >> 8));
        o.insert(o.end(), p + off, p + off + len);
        off += len;
    } while (off < n);
    detail::PushBE32(o, Adler32(p, n));
    return o;
}

// ------------------------------------------------------------------------------------------- DCX

enum class DcxKind { Edge, Dflt, DcpDflt };

// What DcxCompress needs to write the same container back: the header bytes before the payload, and for
// DCP-DFLT the trailer after the zlib stream.
struct DcxInfo {
    DcxKind kind = DcxKind::Edge;
    Bytes head;
    Bytes tail;
};

// Decompresses a DCX container. out receives the payload (exactly the DCS usize bytes).
inline bool DcxDecompress(const Bytes& d, Bytes& out, DcxInfo& info, std::string* err,
                          size_t maxOut = size_t(1) << 28) {
    out.clear();
    const uint8_t* p = d.data();
    const size_t n = d.size();
    if (n >= 4 && std::memcmp(p, "DCP\0", 4) == 0) {   // bare DCP container: DFLT body after a DCS header
        const size_t dcs = detail::FindTag(d, "DCS\0", 0);
        uint32_t usize = 0, csize = 0;
        if (dcs == kNpos || !detail::RdBE32(p, n, dcs + 4, usize) || !detail::RdBE32(p, n, dcs + 8, csize))
            return detail::Fail(err, "dcx: bad DCP header");
        if (!detail::Has(n, dcs + 12, csize)) return detail::Fail(err, "dcx: truncated DCP stream");
        if (usize > maxOut) return detail::Fail(err, "dcx: output limit");
        if (!InflateZlib(p + dcs + 12, csize, out, usize, err)) return false;
        if (out.size() != usize) return detail::Fail(err, "dcx: size mismatch");
        info.kind = DcxKind::DcpDflt;
        info.head.assign(d.begin(), d.begin() + long(dcs));
        info.tail.assign(d.begin() + long(dcs + 12 + csize), d.end());
        return true;
    }
    if (n < 4 || std::memcmp(p, "DCX\0", 4) != 0) return detail::Fail(err, "dcx: not a DCX file");
    const size_t dcs = detail::FindTag(d, "DCS\0", 0);
    uint32_t usize = 0;
    if (dcs == kNpos || !detail::RdBE32(p, n, dcs + 4, usize)) return detail::Fail(err, "dcx: no DCS");
    if (usize > maxOut) return detail::Fail(err, "dcx: output limit");
    const size_t dcp = detail::FindTag(d, "DCP\0", 0);
    if (dcp == kNpos || !detail::Has(n, dcp + 4, 4)) return detail::Fail(err, "dcx: no DCP");
    const char* kind = reinterpret_cast<const char*>(p + dcp + 4);
    const size_t dca = detail::FindTag(d, "DCA\0", dcp);
    uint32_t dcaSize = 0;
    if (dca == kNpos || !detail::RdBE32(p, n, dca + 4, dcaSize)) return detail::Fail(err, "dcx: no DCA");
    if (dcaSize > n - dca) return detail::Fail(err, "dcx: DCA past end");
    const size_t body = dca + dcaSize;

    if (std::memcmp(kind, "DFLT", 4) == 0) {
        if (!InflateZlib(p + body, n - body, out, usize, err)) return false;
        if (out.size() != usize) return detail::Fail(err, "dcx: size mismatch");
        info.kind = DcxKind::Dflt;
        info.head.assign(d.begin(), d.begin() + long(body));
        info.tail.clear();
        return true;
    }
    if (std::memcmp(kind, "EDGE", 4) != 0) return detail::Fail(err, "dcx: unsupported kind");

    const size_t egdt = dca + 8;
    if (!detail::Has(n, egdt, 0x24) || std::memcmp(p + egdt, "EgdT", 4) != 0)
        return detail::Fail(err, "dcx: EDGE without EgdT table");
    uint32_t blockCount = 0;
    if (!detail::RdBE32(p, n, egdt + 0x1C, blockCount)) return detail::Fail(err, "dcx: bad block count");
    if (blockCount > (n - egdt - 0x24) / 16) return detail::Fail(err, "dcx: block table past end");
    for (uint32_t i = 0; i < blockCount; ++i) {
        const size_t e = egdt + 0x24 + size_t(i) * 16;
        uint32_t off = 0, size = 0, comp = 0, unused = 0;
        if (!detail::RdBE32(p, n, e, unused) || !detail::RdBE32(p, n, e + 4, off) ||
            !detail::RdBE32(p, n, e + 8, size) || !detail::RdBE32(p, n, e + 12, comp))
            return detail::Fail(err, "dcx: bad block entry");
        if (!detail::Has(n, body, off) || !detail::Has(n, body + off, size))
            return detail::Fail(err, "dcx: block past end");
        const uint8_t* blk = p + body + off;
        if (comp) {
            size_t consumed = 0;
            if (!InflateRaw(blk, size, out, usize, consumed, err)) return false;
        } else {
            if (size > usize - out.size()) return detail::Fail(err, "dcx: output limit");
            out.insert(out.end(), blk, blk + size);
        }
    }
    if (out.size() < usize) return detail::Fail(err, "dcx: short payload");
    out.resize(usize);
    info.kind = DcxKind::Edge;
    info.head.assign(d.begin(), d.begin() + long(egdt + 0x24));
    info.tail.clear();
    return true;
}

// Writes `payload` as the same container kind as `info`. EDGE: 64 KiB blocks stored with comp=0 (no
// deflate), the header copied and its sizes and block table rewritten as souls_formats.py does. DFLT and
// DCP-DFLT: stored zlib blocks. The result decompresses back to `payload` exactly.
inline bool DcxCompress(const Bytes& payload, const DcxInfo& info, Bytes& out, std::string* err) {
    out.clear();
    if (info.kind == DcxKind::Edge) {
        Bytes head = info.head;
        const size_t egdt = detail::FindTag(head, "EgdT", 0);
        if (egdt == kNpos || !detail::Has(head.size(), egdt, 0x24)) return detail::Fail(err, "dcx: header lacks EgdT");
        uint32_t block = 0;
        detail::RdBE32(head.data(), head.size(), egdt + 0x10, block);
        if (block == 0) block = 0x10000;
        Bytes table, body;
        size_t blocks = 0;
        for (size_t o = 0; o < payload.size(); o += block, ++blocks) {
            const size_t len = payload.size() - o < block ? payload.size() - o : block;
            detail::PushBE32(table, 0);
            detail::PushBE32(table, uint32_t(body.size()));
            detail::PushBE32(table, uint32_t(len));
            detail::PushBE32(table, 0);   // comp = 0: stored
            body.insert(body.end(), payload.begin() + long(o), payload.begin() + long(o + len));
            while (body.size() % 16) body.push_back(0);
        }
        const uint32_t egdtSize = uint32_t(0x24 + table.size());
        const size_t last = blocks ? payload.size() - (blocks - 1) * block : 0;
        detail::PutBE32(head, egdt + 0x14, uint32_t(last));
        detail::PutBE32(head, egdt + 0x18, egdtSize);
        detail::PutBE32(head, egdt + 0x1C, uint32_t(blocks));
        const size_t dca = detail::FindTag(head, "DCA\0", 0);
        if (dca == kNpos || !detail::Has(head.size(), dca, 8)) return detail::Fail(err, "dcx: header lacks DCA");
        detail::PutBE32(head, dca + 4, 8 + egdtSize);
        uint32_t hdr10 = 0;
        if (!detail::RdBE32(head.data(), head.size(), 0x10, hdr10) || head.size() < 0x18)
            return detail::Fail(err, "dcx: header too short");
        detail::PutBE32(head, 0x14, hdr10 + 8 + egdtSize);
        const size_t dcs = detail::FindTag(head, "DCS\0", 0);
        if (dcs == kNpos || !detail::Has(head.size(), dcs, 12)) return detail::Fail(err, "dcx: header lacks DCS");
        detail::PutBE32(head, dcs + 4, uint32_t(payload.size()));
        detail::PutBE32(head, dcs + 8, uint32_t(body.size()));
        out = head;
        out.insert(out.end(), table.begin(), table.end());
        out.insert(out.end(), body.begin(), body.end());
        return true;
    }
    if (info.kind == DcxKind::Dflt) {
        Bytes head = info.head;
        const size_t dcs = detail::FindTag(head, "DCS\0", 0);
        if (dcs == kNpos || !detail::Has(head.size(), dcs, 12)) return detail::Fail(err, "dcx: header lacks DCS");
        const Bytes z = ZlibStored(payload.data(), payload.size());
        detail::PutBE32(head, dcs + 4, uint32_t(payload.size()));
        detail::PutBE32(head, dcs + 8, uint32_t(z.size()));
        out = head;
        out.insert(out.end(), z.begin(), z.end());
        return true;
    }
    // DCP-DFLT
    const Bytes z = ZlibStored(payload.data(), payload.size());
    out = info.head;
    out.insert(out.end(), {'D', 'C', 'S', 0});
    detail::PushBE32(out, uint32_t(payload.size()));
    detail::PushBE32(out, uint32_t(z.size()));
    out.insert(out.end(), z.begin(), z.end());
    out.insert(out.end(), info.tail.begin(), info.tail.end());
    return true;
}

// ------------------------------------------------------------------------------------------- BND3

struct Bnd3Entry {
    uint8_t flags = 0;
    uint8_t pad[3] = {0, 0, 0};
    bool hasId = false;
    uint32_t id = 0;
    bool hasName = false;
    Bytes name;             // raw name bytes (Shift-JIS), without the terminating NUL
    bool hasUsize = false;
    uint32_t usize = 0;
    Bytes data;
};

struct Bnd3 {
    uint8_t version[8] = {0};
    uint8_t head4[4] = {0};  // bytes 12..15: format, endianness byte and two more
    bool big = true;         // endianness (data[13] != 0 means big-endian, as souls_formats.py reads it)
    uint8_t unk18[8] = {0};
    uint32_t headerSize = 0;
    uint8_t fmt = 0;
    uint8_t align = 1;
    std::vector<Bnd3Entry> entries;
    Bytes tail;
};

inline bool Bnd3Parse(const Bytes& d, Bnd3& out, std::string* err) {
    const uint8_t* p = d.data();
    const size_t n = d.size();
    if (n < 0x20 || std::memcmp(p, "BND3", 4) != 0) return detail::Fail(err, "bnd3: not a BND3 archive");
    std::memcpy(out.version, p + 4, 8);
    std::memcpy(out.head4, p + 12, 4);
    out.fmt = p[12];
    out.big = p[13] != 0;
    std::memcpy(out.unk18, p + 0x18, 8);
    uint32_t count = 0, headerSize = 0;
    if (!detail::RdU32(p, n, 0x10, out.big, count) || !detail::RdU32(p, n, 0x14, out.big, headerSize))
        return detail::Fail(err, "bnd3: truncated header");
    out.headerSize = headerSize;
    const bool hasId = out.fmt & 0x02, hasName = out.fmt & 0x0C, hasUsize = out.fmt & 0x20;
    const size_t esize = 12 + (hasId ? 4 : 0) + (hasName ? 4 : 0) + (hasUsize ? 4 : 0);
    if (count > (n - 0x20) / esize) return detail::Fail(err, "bnd3: entry table past end");
    out.entries.clear();
    out.entries.reserve(count);
    size_t o = 0x20;
    size_t dataEnd = o + size_t(count) * esize;
    for (uint32_t i = 0; i < count; ++i, o += esize) {
        Bnd3Entry e;
        e.flags = p[o];
        std::memcpy(e.pad, p + o + 1, 3);
        uint32_t csize = 0, off = 0;
        if (!detail::RdU32(p, n, o + 4, out.big, csize) || !detail::RdU32(p, n, o + 8, out.big, off))
            return detail::Fail(err, "bnd3: bad entry");
        size_t q = o + 12;
        if (hasId) {
            e.hasId = true;
            if (!detail::RdU32(p, n, q, out.big, e.id)) return detail::Fail(err, "bnd3: bad entry id");
            q += 4;
        }
        if (hasName) {
            uint32_t no = 0;
            if (!detail::RdU32(p, n, q, out.big, no) || no >= n) return detail::Fail(err, "bnd3: bad name offset");
            size_t z = no;
            while (z < n && p[z] != 0) ++z;
            if (z >= n) return detail::Fail(err, "bnd3: unterminated name");
            e.hasName = true;
            e.name.assign(p + no, p + z);
            q += 4;
        }
        if (hasUsize) {
            e.hasUsize = true;
            if (!detail::RdU32(p, n, q, out.big, e.usize)) return detail::Fail(err, "bnd3: bad usize");
        }
        if (!detail::Has(n, off, csize)) return detail::Fail(err, "bnd3: entry data past end");
        e.data.assign(p + off, p + off + csize);
        if (csize) dataEnd = dataEnd > size_t(off) + csize ? dataEnd : size_t(off) + csize;
        out.entries.push_back(std::move(e));
    }
    out.tail.assign(d.begin() + long(dataEnd < n ? dataEnd : n), d.end());
    // data alignment as the original laid it out: the largest of 16 / 4 / 2 / 1 that divides every data offset
    out.align = 1;
    for (uint8_t a : {uint8_t(16), uint8_t(4), uint8_t(2)}) {
        bool ok = true;
        for (size_t i = 0; i < out.entries.size() && ok; ++i) {
            if (out.entries[i].data.empty()) continue;
            uint32_t off = 0;
            detail::RdU32(p, n, 0x20 + i * esize + 8, out.big, off);
            ok = off % a == 0;
        }
        if (ok) {
            out.align = a;
            break;
        }
    }
    return true;
}

// Rebuilds the archive from `in` (after a caller replaced some entries' data). Version, format, flags,
// endianness, ids, names and padding bytes are kept; sizes and offsets are recomputed.
inline Bytes Bnd3Rebuild(const Bnd3& in) {
    const bool big = in.big;
    const size_t esize = 12 + (in.fmt & 0x02 ? 4 : 0) + (in.fmt & 0x0C ? 4 : 0) + (in.fmt & 0x20 ? 4 : 0);
    Bytes out;
    out.insert(out.end(), {'B', 'N', 'D', '3'});
    out.insert(out.end(), in.version, in.version + 8);
    out.insert(out.end(), in.head4, in.head4 + 4);
    out.resize(0x20, 0);
    detail::PutU32(out, 0x10, uint32_t(in.entries.size()), big);
    std::memcpy(out.data() + 0x18, in.unk18, 8);
    const size_t table = out.size();
    out.resize(table + esize * in.entries.size(), 0);
    std::vector<uint32_t> nameOffs(in.entries.size(), 0);
    for (size_t i = 0; i < in.entries.size(); ++i) {
        const Bnd3Entry& e = in.entries[i];
        if (e.hasName) {
            nameOffs[i] = uint32_t(out.size());
            out.insert(out.end(), e.name.begin(), e.name.end());
            out.push_back(0);
        }
    }
    const uint32_t headerSize = in.entries.empty() ? in.headerSize : uint32_t(out.size());
    detail::PutU32(out, 0x14, headerSize, big);
    const size_t a = in.align ? in.align : 1;
    std::vector<uint32_t> offs(in.entries.size(), 0);
    for (size_t i = 0; i < in.entries.size(); ++i) {
        const Bnd3Entry& e = in.entries[i];
        if (!e.data.empty())
            while (out.size() % a) out.push_back(0);
        offs[i] = uint32_t(out.size());
        out.insert(out.end(), e.data.begin(), e.data.end());
    }
    out.insert(out.end(), in.tail.begin(), in.tail.end());
    for (size_t i = 0; i < in.entries.size(); ++i) {
        const Bnd3Entry& e = in.entries[i];
        const size_t o = table + i * esize;
        out[o] = e.flags;
        std::memcpy(out.data() + o + 1, e.pad, 3);
        detail::PutU32(out, o + 4, uint32_t(e.data.size()), big);
        detail::PutU32(out, o + 8, offs[i], big);
        size_t q = o + 12;
        if (in.fmt & 0x02) { detail::PutU32(out, q, e.id, big); q += 4; }
        if (in.fmt & 0x0C) { detail::PutU32(out, q, nameOffs[i], big); q += 4; }
        if (in.fmt & 0x20) { detail::PutU32(out, q, uint32_t(e.data.size()), big); q += 4; }
    }
    return out;
}

// ------------------------------------------------------------------------------------------- FMG

// Entry id -> UTF-16 text; nullopt is an empty slot (stored as offset 0).
using FmgMap = std::map<uint32_t, std::optional<std::u16string>>;

inline bool FmgRead(const Bytes& d, FmgMap& out, std::string* err) {
    out.clear();
    const uint8_t* p = d.data();
    const size_t n = d.size();
    if (n < 0x1C || p[1] != 1 || p[8] != 1) return detail::Fail(err, "fmg: not a v1 FMG");
    uint32_t groups = 0, soff = 0;
    if (!detail::RdBE32(p, n, 0x0C, groups) || !detail::RdBE32(p, n, 0x14, soff))
        return detail::Fail(err, "fmg: truncated header");
    if (groups > (n - 0x1C) / 12) return detail::Fail(err, "fmg: group table past end");
    for (uint32_t g = 0; g < groups; ++g) {
        uint32_t first = 0, a = 0, b = 0;
        const size_t go = 0x1C + size_t(g) * 12;
        if (!detail::RdBE32(p, n, go, first) || !detail::RdBE32(p, n, go + 4, a) || !detail::RdBE32(p, n, go + 8, b))
            return detail::Fail(err, "fmg: bad group");
        if (b < a || b - a >= (1u << 20)) return detail::Fail(err, "fmg: bad id range");
        for (uint32_t id = a; id <= b; ++id) {
            const uint64_t slot = uint64_t(first) + (id - a);
            const uint64_t at = uint64_t(soff) + slot * 4;
            if (at + 4 > n) return detail::Fail(err, "fmg: string offset past end");
            uint32_t o = 0;
            detail::RdBE32(p, n, size_t(at), o);
            if (o == 0) {
                out[id] = std::nullopt;
                continue;
            }
            if (o >= n) return detail::Fail(err, "fmg: string offset past end");
            std::u16string s;
            size_t e = o;
            for (;;) {
                if (!detail::Has(n, e, 2)) return detail::Fail(err, "fmg: unterminated string");
                const uint16_t cu = uint16_t((uint16_t(p[e]) << 8) | p[e + 1]);   // big-endian code unit
                if (cu == 0) break;
                s.push_back(char16_t(cu));
                e += 2;
            }
            out[id] = std::move(s);
        }
    }
    return true;
}

// Writes entries (ids ascending, consecutive ids grouped) in the layout fmg.py writes.
inline Bytes FmgWrite(const FmgMap& entries, const uint8_t head4[4] = nullptr) {
    static const uint8_t kHead[4] = {0x00, 0x01, 0x00, 0x00};
    const uint8_t* head = head4 ? head4 : kHead;
    std::vector<std::array<uint32_t, 3>> groups;   // {first slot, first id, last id}
    uint32_t slots = 0;
    for (const auto& kv : entries) {
        if (!groups.empty() && groups.back()[2] + 1 == kv.first) {
            groups.back()[2] = kv.first;
        } else {
            groups.push_back({slots, kv.first, kv.first});
        }
        ++slots;
    }
    const size_t hdr = 0x1C;
    const size_t soff = hdr + groups.size() * 12;
    Bytes data(soff + size_t(slots) * 4, 0);
    std::vector<uint32_t> offs;
    offs.reserve(entries.size());
    for (const auto& kv : entries) {
        if (!kv.second) {
            offs.push_back(0);
            continue;
        }
        offs.push_back(uint32_t(data.size()));
        for (char16_t cu : *kv.second) {
            data.push_back(uint8_t(uint16_t(cu) >> 8));
            data.push_back(uint8_t(uint16_t(cu)));
        }
        data.push_back(0);
        data.push_back(0);
    }
    std::memcpy(data.data(), head, 4);
    detail::PutBE32(data, 4, uint32_t(data.size()));
    data[8] = 0x01;
    data[9] = 0xFF;
    data[10] = 0x00;
    data[11] = 0x00;
    detail::PutBE32(data, 0x0C, uint32_t(groups.size()));
    detail::PutBE32(data, 0x10, slots);
    detail::PutBE32(data, 0x14, uint32_t(soff));
    for (size_t k = 0; k < groups.size(); ++k) {
        detail::PutBE32(data, hdr + k * 12, groups[k][0]);
        detail::PutBE32(data, hdr + k * 12 + 4, groups[k][1]);
        detail::PutBE32(data, hdr + k * 12 + 8, groups[k][2]);
    }
    for (size_t k = 0; k < offs.size(); ++k) detail::PutBE32(data, soff + k * 4, offs[k]);
    return data;
}

// ------------------------------------------------------------------------------------------- pack

// arabic_pack.bin, version 1 (layout in tools/build_arabic_pack.py).
inline constexpr uint8_t kPackFlagUsOnly = 1;
inline constexpr uint8_t kPackFlagRewrap = 2;
inline constexpr uint8_t kPackFlagExtra = 4;
inline constexpr uint32_t kTitleBc1Bytes = 1024u * 1024u / 2u;   // BC1 mip 0 of the 1024x1024 "Title" texture
inline constexpr uint32_t kCellH = 26;                           // glyph cell height in the CCM pages

// bidi classes of arshape.py (the BIDI section stores one per code point)
enum BidiClass : uint8_t {
    kBcL = 0, kBcR, kBcAL, kBcEN, kBcES, kBcET, kBcAN, kBcCS, kBcNSM, kBcBN, kBcB, kBcS, kBcWS, kBcON,
    kBcNone = 255
};
using BidiMap = std::map<uint32_t, uint8_t>;

struct PackString {
    uint8_t bnd = 0;        // 0 menu, 1 item
    uint16_t fmg = 0;
    uint32_t id = 0;
    uint8_t flags = 0;
    std::u16string text;    // visual order (pre-shaped) unless kPackFlagRewrap (logical order)
};

struct PackGlyph {
    uint32_t cp = 0;
    uint8_t style = 0;      // 0 dsfont24, 1 talkfont24
    uint8_t isDigit = 0;
    uint8_t width = 0;
    uint8_t height = 0;
    uint8_t advance = 0;    // the CCM advance (width - 1 for joining-right forms)
    int8_t pre = 0;
    int8_t bearingY = 0;
    Bytes alpha;            // width * height, 8-bit
};

struct PackArea {
    uint16_t x0 = 0, x1 = 0;
    std::u16string text;
};

struct PackBanner {
    std::string name;       // "Menu14" .. "Menu18"
    uint16_t w = 0, h = 0;  // 1024 x 128
    std::vector<PackArea> areas;
    Bytes alpha;            // w * h, 8-bit, the areas composed
};

struct PackHud {
    uint16_t x0 = 0, y0 = 0, w = 0, h = 0;   // 19 x 19 cell on the menu08 texture
    std::u16string text;
    Bytes alpha;
};

struct PackXboxCell {
    uint16_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;   // cell box on the atlas
    uint8_t flags = 0;                          // 1 = Menu08 HUD label (skipped when the Arabic HUD is applied)
    Bytes rgba;                                 // (x1 - x0) * (y1 - y0) * 4, straight alpha
};

struct PackXboxAtlas {
    std::string name;                           // "DSFont24_1000", "Menu00", "Menu08"
    std::vector<PackXboxCell> cells;
};

class ArabicPack {
public:
    static constexpr uint16_t kVersion = 1;
    static constexpr size_t kMaxRaw = size_t(16) << 20;

    // Validates magic, version, total size and CRC32, inflates every section and parses all required sections
    // (STR0, GLY0, TTL0, HUD0, BAN0, BIDI). Every count, size and offset is bounds-checked.
    static bool Load(const uint8_t* d, size_t n, ArabicPack& out, std::string* err) {
        out = ArabicPack{};
        if (!detail::Has(n, 0, 0x10) || std::memcmp(d, "DSAR", 4) != 0) return detail::Fail(err, "pack: bad magic");
        uint16_t version = 0, count = 0;
        uint32_t total = 0, crc = 0;
        detail::RdLE16(d, n, 4, version);
        detail::RdLE16(d, n, 6, count);
        detail::RdLE32(d, n, 8, total);
        detail::RdLE32(d, n, 12, crc);
        if (version != kVersion) return detail::Fail(err, "pack: unsupported version");
        if (total != n) return detail::Fail(err, "pack: size mismatch (truncated or padded)");
        if (count == 0 || count > 16) return detail::Fail(err, "pack: bad section count");
        if (Crc32(d + 0x10, n - 0x10) != crc) return detail::Fail(err, "pack: CRC32 mismatch");
        if (!detail::Has(n, 0x10, size_t(count) * 16)) return detail::Fail(err, "pack: section table past end");

        bool haveStr = false, haveGly = false, haveTtl = false, haveHud = false, haveBan = false, haveBidi = false,
             haveXbx = false;
        for (uint16_t i = 0; i < count; ++i) {
            const size_t e = 0x10 + size_t(i) * 16;
            const std::string tag(reinterpret_cast<const char*>(d + e), 4);
            uint32_t raw = 0, comp = 0, off = 0;
            detail::RdLE32(d, n, e + 4, raw);
            detail::RdLE32(d, n, e + 8, comp);
            detail::RdLE32(d, n, e + 12, off);
            if (raw > kMaxRaw || !detail::Has(n, off, comp)) return detail::Fail(err, "pack: section out of range");
            Bytes body;
            if (!InflateZlib(d + off, comp, body, raw, err)) return false;
            if (body.size() != raw) return detail::Fail(err, "pack: section size mismatch");
            if (tag == "STR0") {
                if (!ParseStrings(body, out.strings, err)) return false;
                haveStr = true;
            } else if (tag == "GLY0") {
                if (!ParseGlyphs(body, out.glyphs, err)) return false;
                haveGly = true;
            } else if (tag == "TTL0") {
                if (body.size() != kTitleBc1Bytes) return detail::Fail(err, "pack: title is not 512 KiB of BC1");
                out.titleBc1 = std::move(body);
                haveTtl = true;
            } else if (tag == "HUD0") {
                if (!ParseHud(body, out.hud, err)) return false;
                haveHud = true;
            } else if (tag == "BAN0") {
                if (!ParseBanners(body, out.banners, err)) return false;
                haveBan = true;
            } else if (tag == "BIDI") {
                if (!ParseBidi(body, out.bidi, err)) return false;
                haveBidi = true;
            } else if (tag == "XBX0") {
                if (!ParseXbox(body, out.xbox, err)) return false;
                haveXbx = true;
            } else if (tag == "META") {
                out.meta.assign(reinterpret_cast<const char*>(body.data()), body.size());
            }   // unknown sections are skipped
        }
        if (!haveStr || !haveGly || !haveTtl || !haveHud || !haveBan || !haveBidi || !haveXbx)
            return detail::Fail(err, "pack: missing required section");
        for (const char* nm : {"DSFont24_1000", "Menu00", "Menu08"}) {
            bool found = false;
            for (const auto& a : out.xbox) found = found || a.name == nm;
            if (!found) return detail::Fail(err, "pack: XBX0 without an atlas");
        }
        return true;
    }

    const PackXboxAtlas* FindXbox(const char* name) const {
        for (const auto& a : xbox)
            if (a.name == name) return &a;
        return nullptr;
    }

    const PackString* FindString(uint8_t bnd, uint16_t fmg, uint32_t id) const {
        for (const auto& s : strings)
            if (s.bnd == bnd && s.fmg == fmg && s.id == id) return &s;
        return nullptr;
    }
    size_t CountGlyphs(uint8_t style) const {
        size_t c = 0;
        for (const auto& g : glyphs) c += g.style == style ? 1 : 0;
        return c;
    }

    std::vector<PackString> strings;
    std::vector<PackGlyph> glyphs;
    Bytes titleBc1;
    std::vector<PackHud> hud;
    std::vector<PackBanner> banners;
    std::vector<PackXboxAtlas> xbox;
    BidiMap bidi;
    std::string meta;

private:
    static bool ReadUnits(const Bytes& b, size_t& o, uint32_t units, std::u16string& out, std::string* err) {
        if (units > (b.size() - o) / 2) return detail::Fail(err, "pack: text past end");
        out.resize(units);
        for (uint32_t k = 0; k < units; ++k) {
            uint16_t cu = 0;
            detail::RdLE16(b.data(), b.size(), o + size_t(k) * 2, cu);
            out[k] = char16_t(cu);
        }
        o += size_t(units) * 2;
        return true;
    }

    static bool ParseStrings(const Bytes& b, std::vector<PackString>& out, std::string* err) {
        uint32_t count = 0;
        if (!detail::RdLE32(b.data(), b.size(), 0, count)) return detail::Fail(err, "pack: bad string count");
        size_t o = 4;
        for (uint32_t i = 0; i < count; ++i) {
            if (!detail::Has(b.size(), o, 12)) return detail::Fail(err, "pack: string record past end");
            PackString s;
            s.bnd = b[o];
            detail::RdLE16(b.data(), b.size(), o + 1, s.fmg);
            detail::RdLE32(b.data(), b.size(), o + 3, s.id);
            s.flags = b[o + 7];
            uint32_t units = 0;
            detail::RdLE32(b.data(), b.size(), o + 8, units);
            o += 12;
            if (!ReadUnits(b, o, units, s.text, err)) return false;
            out.push_back(std::move(s));
        }
        if (o != b.size()) return detail::Fail(err, "pack: trailing bytes in STR0");
        return true;
    }

    static bool ParseGlyphs(const Bytes& b, std::vector<PackGlyph>& out, std::string* err) {
        uint32_t count = 0;
        if (!detail::RdLE32(b.data(), b.size(), 0, count)) return detail::Fail(err, "pack: bad glyph count");
        size_t o = 4;
        for (uint32_t i = 0; i < count; ++i) {
            if (!detail::Has(b.size(), o, 12)) return detail::Fail(err, "pack: glyph record past end");
            PackGlyph g;
            detail::RdLE32(b.data(), b.size(), o, g.cp);
            g.style = b[o + 4];
            g.isDigit = b[o + 5];
            g.width = b[o + 6];
            g.height = b[o + 7];
            g.advance = b[o + 8];
            g.pre = static_cast<int8_t>(b[o + 9]);
            g.bearingY = static_cast<int8_t>(b[o + 10]);
            o += 12;
            if (g.height != kCellH || g.width == 0) return detail::Fail(err, "pack: glyph cell size");
            const size_t alpha = size_t(g.width) * g.height;
            if (!detail::Has(b.size(), o, alpha)) return detail::Fail(err, "pack: glyph bitmap past end");
            g.alpha.assign(b.begin() + long(o), b.begin() + long(o + alpha));
            o += alpha;
            out.push_back(std::move(g));
        }
        if (o != b.size()) return detail::Fail(err, "pack: trailing bytes in GLY0");
        return true;
    }

    static bool ParseHud(const Bytes& b, std::vector<PackHud>& out, std::string* err) {
        uint32_t count = 0;
        if (!detail::RdLE32(b.data(), b.size(), 0, count) || count > 16) return detail::Fail(err, "pack: bad HUD count");
        size_t o = 4;
        for (uint32_t i = 0; i < count; ++i) {
            if (!detail::Has(b.size(), o, 10)) return detail::Fail(err, "pack: HUD record past end");
            PackHud h;
            detail::RdLE16(b.data(), b.size(), o, h.x0);
            detail::RdLE16(b.data(), b.size(), o + 2, h.y0);
            detail::RdLE16(b.data(), b.size(), o + 4, h.w);
            detail::RdLE16(b.data(), b.size(), o + 6, h.h);
            uint16_t units = 0;
            detail::RdLE16(b.data(), b.size(), o + 8, units);
            o += 10;
            if (h.w == 0 || h.h == 0 || h.w > 64 || h.h > 64) return detail::Fail(err, "pack: HUD cell size");
            if (!ReadUnits(b, o, units, h.text, err)) return false;
            const size_t n = size_t(h.w) * h.h;
            if (!detail::Has(b.size(), o, n)) return detail::Fail(err, "pack: HUD bitmap past end");
            h.alpha.assign(b.begin() + long(o), b.begin() + long(o + n));
            o += n;
            out.push_back(std::move(h));
        }
        if (o != b.size()) return detail::Fail(err, "pack: trailing bytes in HUD0");
        return true;
    }

    static bool ParseBanners(const Bytes& b, std::vector<PackBanner>& out, std::string* err) {
        uint32_t count = 0;
        if (!detail::RdLE32(b.data(), b.size(), 0, count) || count > 16) return detail::Fail(err, "pack: bad banner count");
        size_t o = 4;
        for (uint32_t i = 0; i < count; ++i) {
            if (!detail::Has(b.size(), o, 1)) return detail::Fail(err, "pack: banner past end");
            const uint8_t nl = b[o];
            o += 1;
            if (!detail::Has(b.size(), o, size_t(nl) + 6)) return detail::Fail(err, "pack: banner header past end");
            PackBanner bn;
            bn.name.assign(reinterpret_cast<const char*>(b.data() + o), nl);
            o += nl;
            uint16_t areas = 0;
            detail::RdLE16(b.data(), b.size(), o, bn.w);
            detail::RdLE16(b.data(), b.size(), o + 2, bn.h);
            detail::RdLE16(b.data(), b.size(), o + 4, areas);
            o += 6;
            if (bn.w == 0 || bn.h == 0 || bn.w > 2048 || bn.h > 512) return detail::Fail(err, "pack: banner size");
            for (uint16_t a = 0; a < areas; ++a) {
                if (!detail::Has(b.size(), o, 6)) return detail::Fail(err, "pack: banner area past end");
                PackArea ar;
                uint16_t units = 0;
                detail::RdLE16(b.data(), b.size(), o, ar.x0);
                detail::RdLE16(b.data(), b.size(), o + 2, ar.x1);
                detail::RdLE16(b.data(), b.size(), o + 4, units);
                o += 6;
                if (ar.x0 >= ar.x1 || ar.x1 > bn.w) return detail::Fail(err, "pack: banner area bounds");
                if (!ReadUnits(b, o, units, ar.text, err)) return false;
                bn.areas.push_back(std::move(ar));
            }
            const size_t n = size_t(bn.w) * bn.h;
            if (!detail::Has(b.size(), o, n)) return detail::Fail(err, "pack: banner bitmap past end");
            bn.alpha.assign(b.begin() + long(o), b.begin() + long(o + n));
            o += n;
            out.push_back(std::move(bn));
        }
        if (o != b.size()) return detail::Fail(err, "pack: trailing bytes in BAN0");
        return true;
    }

    static bool ParseXbox(const Bytes& b, std::vector<PackXboxAtlas>& out, std::string* err) {
        uint32_t count = 0;
        if (!detail::RdLE32(b.data(), b.size(), 0, count) || count == 0 || count > 8)
            return detail::Fail(err, "pack: bad XBX0 atlas count");
        size_t o = 4;
        for (uint32_t i = 0; i < count; ++i) {
            if (!detail::Has(b.size(), o, 1)) return detail::Fail(err, "pack: XBX0 atlas past end");
            const uint8_t nl = b[o];
            o += 1;
            if (!detail::Has(b.size(), o, size_t(nl) + 2)) return detail::Fail(err, "pack: XBX0 atlas header past end");
            PackXboxAtlas atlas;
            atlas.name.assign(reinterpret_cast<const char*>(b.data() + o), nl);
            o += nl;
            uint16_t cells = 0;
            detail::RdLE16(b.data(), b.size(), o, cells);
            o += 2;
            for (uint16_t c = 0; c < cells; ++c) {
                if (!detail::Has(b.size(), o, 9)) return detail::Fail(err, "pack: XBX0 cell past end");
                PackXboxCell cl;
                detail::RdLE16(b.data(), b.size(), o, cl.x0);
                detail::RdLE16(b.data(), b.size(), o + 2, cl.y0);
                detail::RdLE16(b.data(), b.size(), o + 4, cl.x1);
                detail::RdLE16(b.data(), b.size(), o + 6, cl.y1);
                cl.flags = b[o + 8];
                o += 9;
                if (cl.x1 <= cl.x0 || cl.y1 <= cl.y0 || cl.x1 - cl.x0 > 512 || cl.y1 - cl.y0 > 512)
                    return detail::Fail(err, "pack: XBX0 cell box");
                const size_t n = size_t(cl.x1 - cl.x0) * size_t(cl.y1 - cl.y0) * 4;
                if (!detail::Has(b.size(), o, n)) return detail::Fail(err, "pack: XBX0 pixels past end");
                cl.rgba.assign(b.begin() + long(o), b.begin() + long(o + n));
                o += n;
                atlas.cells.push_back(std::move(cl));
            }
            out.push_back(std::move(atlas));
        }
        if (o != b.size()) return detail::Fail(err, "pack: trailing bytes in XBX0");
        return true;
    }

    static bool ParseBidi(const Bytes& b, BidiMap& out, std::string* err) {
        uint32_t count = 0;
        if (!detail::RdLE32(b.data(), b.size(), 0, count)) return detail::Fail(err, "pack: bad bidi count");
        size_t o = 4;
        for (uint32_t i = 0; i < count; ++i) {
            if (!detail::Has(b.size(), o, 5)) return detail::Fail(err, "pack: bidi record past end");
            uint32_t cp = 0;
            detail::RdLE32(b.data(), b.size(), o, cp);
            const uint8_t cls = b[o + 4];
            if (cls > kBcON) return detail::Fail(err, "pack: bidi class");
            out[cp] = cls;
            o += 5;
        }
        if (o != b.size()) return detail::Fail(err, "pack: trailing bytes in BIDI");
        return true;
    }
};

// ------------------------------------------------------------------------------------- text (UTF-32)

using U32 = std::u32string;
using WidthFn = std::function<int(const U32&)>;

inline U32 ToU32(const std::u16string& s) {
    U32 out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        const char32_t c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            out.push_back(0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00));
            ++i;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

inline std::u16string ToU16(const U32& s) {
    std::u16string out;
    out.reserve(s.size());
    for (char32_t c : s) {
        if (c >= 0x10000) {
            const char32_t v = c - 0x10000;
            out.push_back(char16_t(0xD800 + (v >> 10)));
            out.push_back(char16_t(0xDC00 + (v & 0x3FF)));
        } else {
            out.push_back(char16_t(c));
        }
    }
    return out;
}

inline bool IsDecimalDigit(char32_t c) {   // Unicode Nd, the ones Python's \d matches that matter here
    return (c >= 0x30 && c <= 0x39) || (c >= 0x660 && c <= 0x669) || (c >= 0x6F0 && c <= 0x6F9) ||
           (c >= 0x966 && c <= 0x96F) || (c >= 0xFF10 && c <= 0xFF19);
}

// One atomic unit: a single code point, or a game tag / upgrade level (tok).
struct Unit {
    U32 s;
    bool tok = false;
};

// TOKENS = r'<\?[^?>]*\?>|\+\d+' (apply_ar.py), scanned left to right.
inline std::vector<Unit> Tokenize(const U32& t) {
    std::vector<Unit> out;
    const size_t n = t.size();
    size_t i = 0;
    while (i < n) {
        size_t end = 0;
        if (t[i] == U'<' && i + 1 < n && t[i + 1] == U'?') {
            size_t j = i + 2;
            while (j < n && t[j] != U'?' && t[j] != U'>') ++j;
            if (j + 1 < n && t[j] == U'?' && t[j + 1] == U'>') end = j + 2;
        }
        if (!end && t[i] == U'+' && i + 1 < n && IsDecimalDigit(t[i + 1])) {
            size_t j = i + 1;
            while (j < n && IsDecimalDigit(t[j])) ++j;
            end = j;
        }
        if (end) {
            out.push_back(Unit{U32(t.begin() + long(i), t.begin() + long(end)), true});
            i = end;
        } else {
            out.push_back(Unit{U32(1, t[i]), false});
            ++i;
        }
    }
    return out;
}

// ----------------------------------------------------------------------- shaping tables (generated)

// Shaping tables, generated from translations/arabic/arshape.py by the Round 69b tooling.
// Generated from translations/arabic/arshape.py (timboat/demons-souls-recomp ab036f7). Do not edit by hand.
struct FormRow { char32_t base, iso, fin, ini, med; };
inline constexpr FormRow kForms[] = {
    {0x0621, 0xFE80, 0x0000, 0x0000, 0x0000},
    {0x0622, 0xFE81, 0xFE82, 0x0000, 0x0000},
    {0x0623, 0xFE83, 0xFE84, 0x0000, 0x0000},
    {0x0624, 0xFE85, 0xFE86, 0x0000, 0x0000},
    {0x0625, 0xFE87, 0xFE88, 0x0000, 0x0000},
    {0x0626, 0xFE89, 0xFE8A, 0xFE8B, 0xFE8C},
    {0x0627, 0xFE8D, 0xFE8E, 0x0000, 0x0000},
    {0x0628, 0xFE8F, 0xFE90, 0xFE91, 0xFE92},
    {0x0629, 0xFE93, 0xFE94, 0x0000, 0x0000},
    {0x062A, 0xFE95, 0xFE96, 0xFE97, 0xFE98},
    {0x062B, 0xFE99, 0xFE9A, 0xFE9B, 0xFE9C},
    {0x062C, 0xFE9D, 0xFE9E, 0xFE9F, 0xFEA0},
    {0x062D, 0xFEA1, 0xFEA2, 0xFEA3, 0xFEA4},
    {0x062E, 0xFEA5, 0xFEA6, 0xFEA7, 0xFEA8},
    {0x062F, 0xFEA9, 0xFEAA, 0x0000, 0x0000},
    {0x0630, 0xFEAB, 0xFEAC, 0x0000, 0x0000},
    {0x0631, 0xFEAD, 0xFEAE, 0x0000, 0x0000},
    {0x0632, 0xFEAF, 0xFEB0, 0x0000, 0x0000},
    {0x0633, 0xFEB1, 0xFEB2, 0xFEB3, 0xFEB4},
    {0x0634, 0xFEB5, 0xFEB6, 0xFEB7, 0xFEB8},
    {0x0635, 0xFEB9, 0xFEBA, 0xFEBB, 0xFEBC},
    {0x0636, 0xFEBD, 0xFEBE, 0xFEBF, 0xFEC0},
    {0x0637, 0xFEC1, 0xFEC2, 0xFEC3, 0xFEC4},
    {0x0638, 0xFEC5, 0xFEC6, 0xFEC7, 0xFEC8},
    {0x0639, 0xFEC9, 0xFECA, 0xFECB, 0xFECC},
    {0x063A, 0xFECD, 0xFECE, 0xFECF, 0xFED0},
    {0x0641, 0xFED1, 0xFED2, 0xFED3, 0xFED4},
    {0x0642, 0xFED5, 0xFED6, 0xFED7, 0xFED8},
    {0x0643, 0xFED9, 0xFEDA, 0xFEDB, 0xFEDC},
    {0x0644, 0xFEDD, 0xFEDE, 0xFEDF, 0xFEE0},
    {0x0645, 0xFEE1, 0xFEE2, 0xFEE3, 0xFEE4},
    {0x0646, 0xFEE5, 0xFEE6, 0xFEE7, 0xFEE8},
    {0x0647, 0xFEE9, 0xFEEA, 0xFEEB, 0xFEEC},
    {0x0648, 0xFEED, 0xFEEE, 0x0000, 0x0000},
    {0x0649, 0xFEEF, 0xFEF0, 0xFBE8, 0xFBE9},
    {0x064A, 0xFEF1, 0xFEF2, 0xFEF3, 0xFEF4},
    {0x0671, 0xFB50, 0xFB51, 0x0000, 0x0000},
    {0x067E, 0xFB56, 0xFB57, 0xFB58, 0xFB59},
    {0x0686, 0xFB7A, 0xFB7B, 0xFB7C, 0xFB7D},
    {0x06A4, 0xFB6A, 0xFB6B, 0xFB6C, 0xFB6D},
    {0x06AF, 0xFB92, 0xFB93, 0xFB94, 0xFB95},
    {0x06CC, 0xFBFC, 0xFBFD, 0xFBFE, 0xFBFF},
};
struct LamAlef { char32_t alef, iso, fin; };
inline constexpr LamAlef kLamAlef[] = {
    {0x0622, 0xFEF5, 0xFEF6},
    {0x0623, 0xFEF7, 0xFEF8},
    {0x0625, 0xFEF9, 0xFEFA},
    {0x0627, 0xFEFB, 0xFEFC},
};
inline constexpr char32_t kRightJoining[] = {0x0622, 0x0623, 0x0624, 0x0625, 0x0627, 0x0629, 0x062F, 0x0630, 0x0631, 0x0632, 0x0648, 0x0671};
inline constexpr char32_t kMirror[][2] = {{0x0028, 0x0029}, {0x0029, 0x0028}, {0x005B, 0x005D}, {0x005D, 0x005B}, {0x007B, 0x007D}, {0x007D, 0x007B}, {0x003C, 0x003E}, {0x003E, 0x003C}, {0x00AB, 0x00BB}, {0x00BB, 0x00AB}, {0x2039, 0x203A}, {0x203A, 0x2039}};

inline constexpr char32_t kLam = 0x0644;
inline constexpr int kIso = 0, kFin = 1, kIni = 2, kMed = 3;   // arshape ISO, FIN, INI, MED

inline const FormRow* FindForm(char32_t cp) {
    for (const auto& r : kForms)
        if (r.base == cp) return &r;
    return nullptr;
}

inline bool IsRightJoining(char32_t cp) {
    for (char32_t c : kRightJoining)
        if (c == cp) return true;
    return false;
}

inline bool IsTransparent(char32_t cp) {   // arshape._is_transparent
    return (cp >= 0x064B && cp <= 0x0652) || (cp >= 0x0610 && cp <= 0x061A) || (cp >= 0x0653 && cp <= 0x065F) ||
           cp == 0x0670 || (cp >= 0x06D6 && cp <= 0x06DC) || (cp >= 0x06DF && cp <= 0x06E4) || cp == 0x06E7 ||
           cp == 0x06E8 || (cp >= 0x06EA && cp <= 0x06ED);
}

// 'D' dual, 'R' right, 'C' join causing, 'T' transparent, 'U' non joining (arshape.joining_type)
inline char JoinType(const Unit& u) {
    if (u.tok || u.s.size() != 1) return 'U';
    const char32_t cp = u.s[0];
    if (IsTransparent(cp)) return 'T';
    if (IsRightJoining(cp)) return 'R';
    if (cp == 0x0640 || cp == 0x200D) return 'C';
    if (cp == 0x0621 || cp == 0x200C) return 'U';
    if (FindForm(cp) || (cp >= 0x063B && cp <= 0x063F)) return 'D';
    return 'U';
}

// arshape.shape(text) with keep_harakat=False. The text must already be NFC (the pack stores NFC).
inline U32 ShapeArabic(const U32& text) {
    const std::vector<Unit> units = Tokenize(text);
    const size_t n = units.size();
    constexpr size_t kNone = size_t(-1);
    std::vector<char> jt(n);
    for (size_t i = 0; i < n; ++i) jt[i] = JoinType(units[i]);
    std::vector<size_t> prevNt(n, kNone), nextNt(n, kNone);
    size_t last = kNone;
    for (size_t i = 0; i < n; ++i) {
        prevNt[i] = last;
        if (jt[i] != 'T') last = i;
    }
    last = kNone;
    for (size_t i = n; i-- > 0;) {
        nextNt[i] = last;
        if (jt[i] != 'T') last = i;
    }
    std::vector<int> form(n, -1);
    for (size_t i = 0; i < n; ++i) {
        if (jt[i] == 'T' || jt[i] == 'U') continue;
        const size_t p = prevNt[i], q = nextNt[i];
        const bool jp = p != kNone && (jt[p] == 'D' || jt[p] == 'C') &&
                        (jt[i] == 'D' || jt[i] == 'R' || jt[i] == 'C');
        const bool jn = q != kNone && (jt[i] == 'D' || jt[i] == 'C') &&
                        (jt[q] == 'D' || jt[q] == 'R' || jt[q] == 'C');
        form[i] = (jp && jn) ? kMed : jp ? kFin : jn ? kIni : kIso;
    }
    U32 out;
    size_t i = 0;
    while (i < n) {
        const Unit& u = units[i];
        const char t = jt[i];
        if (t == 'T') {
            ++i;
            continue;
        }
        if (u.tok || (t == 'U' && !FindForm(u.s[0]))) {
            out += u.s;
            ++i;
            continue;
        }
        const char32_t cp = u.s[0];
        const size_t q = nextNt[i];
        if (cp == kLam && q != kNone && !units[q].tok && (form[i] == kIni || form[i] == kMed)) {
            bool found = false;
            for (const auto& la : kLamAlef) {
                if (la.alef != units[q].s[0]) continue;
                out.push_back(form[i] == kMed ? la.fin : la.iso);
                found = true;
                break;
            }
            if (found) {
                i = q + 1;
                continue;
            }
        }
        const FormRow* fr = FindForm(cp);
        if (!fr) {
            out.push_back(cp);
        } else {
            const int f = form[i] >= 0 ? form[i] : kIso;
            const char32_t forms[4] = {fr->iso, fr->fin, fr->ini, fr->med};
            char32_t g = forms[f];
            if (!g) g = (f == kMed && fr->fin) ? fr->fin : fr->iso;
            out.push_back(g);
        }
        ++i;
    }
    return out;
}

// arshape.tokenize-based bidi class; a code point the map lacks falls back to its script family.
inline uint8_t BidiOf(const BidiMap& m, const Unit& u) {
    if (u.tok) return kBcON;
    const char32_t c = u.s[0];
    const auto it = m.find(uint32_t(c));
    if (it != m.end()) return it->second;
    if (c == 0x20) return kBcWS;
    if (c >= 0x30 && c <= 0x39) return kBcEN;
    if (c < 0x80) return ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) ? kBcL : kBcON;
    return kBcL;
}

inline char32_t MirrorOf(char32_t c) {
    for (const auto& p : kMirror)
        if (p[0] == c) return p[1];
    return c;
}

// arshape._visual_units for one line (base 'rtl'): the simplified UAX #9 steps of arshape.py.
inline std::vector<Unit> VisualUnits(const std::vector<Unit>& in, const BidiMap& bidi) {
    std::vector<Unit> units;
    std::vector<uint8_t> types;
    for (const auto& u : in) {
        const uint8_t t = BidiOf(bidi, u);
        if (t == kBcBN) continue;
        units.push_back(u);
        types.push_back(t);
    }
    const size_t n = units.size();
    if (n == 0) return {};
    const std::vector<uint8_t> orig = types;
    const uint8_t para = 1, e = kBcR, sos = kBcR, eos = kBcR;
    (void)eos;
    // W1 NSM -> previous type
    uint8_t prev = sos;
    for (size_t i = 0; i < n; ++i) {
        if (types[i] == kBcNSM) types[i] = prev;
        prev = types[i];
    }
    // W2 EN after AL -> AN
    uint8_t lastStrong = sos;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t t = types[i];
        if (t == kBcL || t == kBcR || t == kBcAL) lastStrong = t;
        else if (t == kBcEN && lastStrong == kBcAL) types[i] = kBcAN;
    }
    // W3 AL -> R
    for (auto& t : types)
        if (t == kBcAL) t = kBcR;
    // W4 single separators between numbers
    for (size_t i = 1; i + 1 < n; ++i) {
        const uint8_t a = types[i - 1], t = types[i], b = types[i + 1];
        if (t == kBcES && a == kBcEN && b == kBcEN) types[i] = kBcEN;
        else if (t == kBcCS && a == b && (a == kBcEN || a == kBcAN)) types[i] = a;
    }
    // W5 ET sequences adjacent to EN -> EN
    for (size_t i = 0; i < n;) {
        if (types[i] != kBcET) {
            ++i;
            continue;
        }
        size_t j = i;
        while (j < n && types[j] == kBcET) ++j;
        if ((i > 0 && types[i - 1] == kBcEN) || (j < n && types[j] == kBcEN))
            for (size_t k = i; k < j; ++k) types[k] = kBcEN;
        i = j;
    }
    // W6 other separators / terminators -> ON
    for (auto& t : types)
        if (t == kBcES || t == kBcET || t == kBcCS) t = kBcON;
    // W7 EN after L (or L sos) -> L
    lastStrong = sos;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t t = types[i];
        if (t == kBcL || t == kBcR) lastStrong = t;
        else if (t == kBcEN && lastStrong == kBcL) types[i] = kBcL;
    }
    // N1 / N2 neutrals
    auto neutral = [](uint8_t t) { return t == kBcB || t == kBcS || t == kBcWS || t == kBcON; };
    auto strongDir = [](uint8_t t) -> uint8_t {
        if (t == kBcL) return kBcL;
        if (t == kBcR || t == kBcEN || t == kBcAN) return kBcR;
        return kBcNone;
    };
    for (size_t i = 0; i < n;) {
        if (!neutral(types[i])) {
            ++i;
            continue;
        }
        size_t j = i;
        while (j < n && neutral(types[j])) ++j;
        const uint8_t left = i > 0 ? strongDir(types[i - 1]) : sos;
        const uint8_t right = j < n ? strongDir(types[j]) : eos;
        const uint8_t d = left == right ? left : e;
        for (size_t k = i; k < j; ++k) types[k] = d;
        i = j;
    }
    // I1 levels (base level 1)
    std::vector<int> levels(n);
    for (size_t i = 0; i < n; ++i) {
        const uint8_t t = types[i];
        levels[i] = (t == kBcL || t == kBcEN || t == kBcAN) ? 2 : 1;
    }
    // L1 trailing whitespace and segment separators -> paragraph level
    for (size_t i = n; i-- > 0;) {
        if (orig[i] == kBcWS || orig[i] == kBcS || orig[i] == kBcB) levels[i] = para;
        else break;
    }
    for (size_t i = 0; i < n; ++i) {
        if (orig[i] == kBcS || orig[i] == kBcB) {
            levels[i] = para;
            for (size_t k = i; k-- > 0 && orig[k] == kBcWS;) levels[k] = para;
        }
    }
    // L2 reverse runs from the highest level down to the lowest odd level
    std::vector<size_t> order(n);
    for (size_t i = 0; i < n; ++i) order[i] = i;
    int hi = 0;
    for (int l : levels) hi = l > hi ? l : hi;
    int loOdd = hi + 1;
    for (int l : levels)
        if ((l & 1) && l < loOdd) loOdd = l;
    for (int lev = hi; lev >= loOdd; --lev) {
        for (size_t i = 0; i < n;) {
            if (levels[order[i]] < lev) {
                ++i;
                continue;
            }
            size_t j = i;
            while (j < n && levels[order[j]] >= lev) ++j;
            std::reverse(order.begin() + long(i), order.begin() + long(j));
            i = j;
        }
    }
    std::vector<Unit> out;
    out.reserve(n);
    for (size_t idx : order) {
        Unit u = units[idx];
        if ((levels[idx] & 1) && !u.tok && u.s.size() == 1) u.s[0] = MirrorOf(u.s[0]);
        out.push_back(std::move(u));
    }
    return out;
}

// arshape.visual(line): logical (already shaped) text -> visual left-to-right order, '\n' lines kept.
inline U32 VisualArabic(const U32& text, const BidiMap& bidi) {
    U32 out;
    size_t start = 0;
    for (size_t i = 0; i <= text.size(); ++i) {
        if (i < text.size() && text[i] != U'\n') continue;
        const U32 line(text.begin() + long(start), text.begin() + long(i));
        for (const auto& u : VisualUnits(Tokenize(line), bidi)) out += u.s;
        if (i < text.size()) out.push_back(U'\n');
        start = i + 1;
    }
    return out;
}

inline std::vector<U32> SplitLines(const U32& text) {
    std::vector<U32> out;
    U32 cur;
    for (char32_t c : text) {
        if (c == U'\n') {
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    out.push_back(cur);
    return out;
}

inline U32 StripSpaces(const U32& s) {
    size_t a = 0, b = s.size();
    while (a < b && s[a] == U' ') ++a;
    while (b > a && s[b - 1] == U' ') --b;
    return U32(s.begin() + long(a), s.begin() + long(b));
}

// arshape.wrap(text, width_fn, max_width): shape, break at spaces in logical order, then visual order per line.
inline std::vector<U32> WrapArabicToWidth(const U32& text, const WidthFn& width, int maxWidth, const BidiMap& bidi) {
    const U32 s = ShapeArabic(text);
    std::vector<U32> lines;
    for (const U32& para : SplitLines(s)) {
        std::vector<U32> words;
        U32 cur;
        const std::vector<Unit> pu = Tokenize(para);
        for (const Unit& u : pu) {
            if (!u.tok && u.s[0] == U' ') {
                words.push_back(cur);
                cur.clear();
            } else {
                cur += u.s;
            }
        }
        words.push_back(cur);
        bool have = false;
        U32 line;
        for (const U32& w : words) {
            if (!have) {
                line = w;
                have = true;
                continue;
            }
            const U32 cand = line + U' ' + w;
            if (width(VisualArabic(cand, bidi)) > maxWidth) {
                lines.push_back(line);
                line = w;
            } else {
                line = cand;
            }
        }
        lines.push_back(have ? line : U32());
    }
    std::vector<U32> out;
    for (const U32& l : lines) out.push_back(VisualArabic(l, bidi));
    return out;
}

// apply_ar.to_game(text, width, max_w): per line, wrapped when a width function is given, else shaped; visual order.
inline U32 ToGameText(const U32& text, const WidthFn* width, int maxWidth, const BidiMap& bidi) {
    U32 out;
    bool first = true;
    for (const U32& raw : SplitLines(text)) {
        const U32 line = StripSpaces(raw);
        std::vector<U32> pieces;
        if (width && !line.empty()) pieces = WrapArabicToWidth(line, *width, maxWidth, bidi);
        else pieces.push_back(VisualArabic(ShapeArabic(line), bidi));
        for (const U32& p : pieces) {
            if (!first) out.push_back(U'\n');
            out += p;
            first = false;
        }
    }
    return out;
}

// ------------------------------------------------------------------------------------------ CCM

struct CcmGlyph {
    float v[4] = {0, 0, 0, 0};    // x0, y0, x1, y1 on the page (0..1)
    int16_t s[4] = {0, 0, 0, 0};  // pre, width, advance, texture index
};
struct CcmGroup {
    uint32_t a = 0, b = 0, i = 0;  // code points a..b map to glyph i + cp - a
};
struct Ccm {
    uint32_t ver = 0, h = 0;
    uint16_t tw = 0, th = 0, u0e = 0;
    uint8_t tail[4] = {0, 0, 0, 0};
    std::vector<CcmGroup> groups;
    std::vector<CcmGlyph> glyphs;

    // glyph index of a code point, nullopt when the font has none
    std::optional<size_t> Index(uint32_t cp) const {
        for (const auto& g : groups)
            if (g.a <= cp && cp <= g.b) return size_t(g.i) + (cp - g.a);
        return std::nullopt;
    }
};

inline uint32_t BeU32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
inline void PutBeU32(Bytes& b, size_t off, uint32_t v) { detail::PutBE32(b, off, v); }
inline float BeFloat(const uint8_t* p) {
    const uint32_t u = BeU32(p);
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}
inline void PutBeFloat(Bytes& b, size_t off, float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    detail::PutBE32(b, off, u);
}
inline void PutBe16(Bytes& b, size_t off, uint16_t v) {
    b[off] = uint8_t(v >> 8);
    b[off + 1] = uint8_t(v);
}

// ccm.Ccm: header 0x20, groups (12 bytes each) at 0x20, glyphs (24 bytes each) after them. Big endian.
inline bool CcmParse(const Bytes& d, Ccm& out, std::string* err) {
    if (!detail::Has(d.size(), 0, 0x20)) return detail::Fail(err, "ccm: short header");
    const uint8_t* p = d.data();
    const size_t n = d.size();
    out = Ccm{};
    uint32_t size = BeU32(p + 4);
    out.ver = BeU32(p);
    out.h = (uint32_t(p[8]) << 8) | p[9];
    out.tw = uint16_t((p[10] << 8) | p[11]);
    out.th = uint16_t((p[12] << 8) | p[13]);
    out.u0e = uint16_t((p[14] << 8) | p[15]);
    const uint32_t ng = uint32_t((p[16] << 8) | p[17]);
    const uint32_t nglyph = uint32_t((p[18] << 8) | p[19]);
    const uint32_t goff = BeU32(p + 20), gloff = BeU32(p + 24);
    std::memcpy(out.tail, p + 0x1C, 4);
    if (size != n) return detail::Fail(err, "ccm: size field differs from the file");
    if (goff != 0x20 || gloff != goff + ng * 12u) return detail::Fail(err, "ccm: unexpected table layout");
    if (!detail::Has(n, gloff, size_t(nglyph) * 24) || gloff + nglyph * 24u != n)
        return detail::Fail(err, "ccm: glyph table size");
    if (!detail::Has(n, goff, size_t(ng) * 12)) return detail::Fail(err, "ccm: group table past end");
    out.groups.resize(ng);
    for (uint32_t i = 0; i < ng; ++i) {
        const uint8_t* g = p + goff + size_t(i) * 12;
        out.groups[i] = CcmGroup{BeU32(g), BeU32(g + 4), BeU32(g + 8)};
    }
    out.glyphs.resize(nglyph);
    for (uint32_t i = 0; i < nglyph; ++i) {
        const uint8_t* g = p + gloff + size_t(i) * 24;
        CcmGlyph& e = out.glyphs[i];
        for (int k = 0; k < 4; ++k) e.v[k] = BeFloat(g + 4 * k);
        for (int k = 0; k < 4; ++k) e.s[k] = int16_t((g[16 + 2 * k] << 8) | g[17 + 2 * k]);
    }
    return true;
}

inline Bytes CcmWrite(const Ccm& c) {
    const uint32_t ng = uint32_t(c.groups.size()), nglyph = uint32_t(c.glyphs.size());
    const uint32_t goff = 0x20, gloff = goff + ng * 12;
    Bytes out(gloff + size_t(nglyph) * 24, 0);
    PutBeU32(out, 0, c.ver);
    PutBeU32(out, 4, uint32_t(out.size()));
    PutBe16(out, 8, uint16_t(c.h));
    PutBe16(out, 10, c.tw);
    PutBe16(out, 12, c.th);
    PutBe16(out, 14, c.u0e);
    PutBe16(out, 16, uint16_t(ng));
    PutBe16(out, 18, uint16_t(nglyph));
    PutBeU32(out, 20, goff);
    PutBeU32(out, 24, gloff);
    std::memcpy(out.data() + 0x1C, c.tail, 4);
    for (uint32_t k = 0; k < ng; ++k) {
        PutBeU32(out, goff + size_t(k) * 12, c.groups[k].a);
        PutBeU32(out, goff + size_t(k) * 12 + 4, c.groups[k].b);
        PutBeU32(out, goff + size_t(k) * 12 + 8, c.groups[k].i);
    }
    for (uint32_t k = 0; k < nglyph; ++k) {
        const size_t o = gloff + size_t(k) * 24;
        for (int j = 0; j < 4; ++j) PutBeFloat(out, o + 4 * j, c.glyphs[k].v[j]);
        for (int j = 0; j < 4; ++j) PutBe16(out, o + 16 + 2 * j, uint16_t(c.glyphs[k].s[j]));
    }
    return out;
}

// apply_ar.width_fn: pixel width of a visual string as the engine steps it (advance + pre per glyph; a tag = 26 px)
inline int ArabicWidth(const U32& visual, const Ccm& f) {
    constexpr int kIconW = 26;
    int w = 0;
    for (const Unit& u : Tokenize(visual)) {
        if (u.tok && u.s.size() >= 2 && u.s[0] == U'<' && u.s[1] == U'?') {
            w += kIconW;
            continue;
        }
        for (char32_t c : u.s) {
            const auto gi = f.Index(uint32_t(c));
            if (gi && *gi < f.glyphs.size()) w += f.glyphs[*gi].s[2] + f.glyphs[*gi].s[0];
        }
    }
    return w;
}

// ------------------------------------------------------------------------------------------ TPF

struct TpfTex {
    std::string name;
    uint8_t fmt = 0, typ = 0, mips = 0;
    uint16_t w = 0, h = 0;
    uint32_t off = 0, size = 0, remap = 0;
};
struct Tpf {
    std::vector<TpfTex> tex;
};

// souls_formats.Tpf for PS3 TPFs (platform 2). Names are read as their NUL-terminated bytes.
inline bool TpfParse(const Bytes& d, Tpf& out, std::string* err) {
    out = Tpf{};
    if (!detail::Has(d.size(), 0, 0x10) || std::memcmp(d.data(), "TPF\0", 4) != 0) return detail::Fail(err, "tpf: magic");
    if (d[0x0C] != 2) return detail::Fail(err, "tpf: not a PS3 TPF");
    const uint32_t n = BeU32(d.data() + 8);
    const bool flag2 = d[0x0D] != 0;
    if (n > 65536) return detail::Fail(err, "tpf: texture count");
    size_t o = 0x10;
    for (uint32_t i = 0; i < n; ++i) {
        if (!detail::Has(d.size(), o, 20)) return detail::Fail(err, "tpf: entry past end");
        TpfTex t;
        t.off = BeU32(&d[o]);
        t.size = BeU32(&d[o + 4]);
        t.fmt = d[o + 8];
        t.typ = d[o + 9];
        t.mips = d[o + 10];
        t.w = uint16_t((d[o + 12] << 8) | d[o + 13]);
        t.h = uint16_t((d[o + 14] << 8) | d[o + 15]);
        size_t p = o + 20;
        if (flag2) {
            if (!detail::Has(d.size(), p, 4)) return detail::Fail(err, "tpf: entry past end");
            t.remap = BeU32(&d[p]);
            p += 4;
        }
        if (!detail::Has(d.size(), p, 8)) return detail::Fail(err, "tpf: entry past end");
        const uint32_t nameOff = BeU32(&d[p]);
        p += 8;
        if (!detail::Has(d.size(), t.off, t.size)) return detail::Fail(err, "tpf: texture data past end");
        if (nameOff >= d.size()) return detail::Fail(err, "tpf: name past end");
        size_t e = nameOff;
        while (e < d.size() && d[e] != 0) ++e;
        if (e >= d.size()) return detail::Fail(err, "tpf: unterminated name");
        t.name.assign(reinterpret_cast<const char*>(&d[nameOff]), e - nameOff);
        out.tex.push_back(std::move(t));
        o = p;
    }
    return true;
}

// Writes the replacement textures in place. A replacement must have the texture's size, so every other byte of
// the file is kept as it was (souls_formats writes textures the same way).
inline bool TpfRebuild(const Bytes& raw, const Tpf& t, const std::map<size_t, Bytes>& repl, Bytes& out,
                       std::string* err) {
    out = raw;
    for (const auto& kv : repl) {
        if (kv.first >= t.tex.size()) return detail::Fail(err, "tpf: texture index");
        const TpfTex& tx = t.tex[kv.first];
        if (kv.second.size() != tx.size) return detail::Fail(err, "tpf: replacement size differs");
        if (!detail::Has(out.size(), tx.off, tx.size)) return detail::Fail(err, "tpf: texture data past end");
        std::memcpy(out.data() + tx.off, kv.second.data(), tx.size);
    }
    return true;
}

// ------------------------------------------------------------------------------------- BC1 / BC3

struct BcLevel {
    uint32_t w = 0, h = 0, off = 0, n = 0;
};

// Mip levels of a block-compressed texture (make_font.bc3_levels). Fails unless the levels use the whole data.
inline bool BcLevels(size_t dataSize, uint32_t w, uint32_t h, size_t blockBytes, std::vector<BcLevel>& out,
                     std::string* err) {
    out.clear();
    if (w == 0 || h == 0 || w > 16384 || h > 16384) return detail::Fail(err, "bc: texture size");
    size_t o = 0;
    for (;;) {
        const size_t bw = std::max<uint32_t>(1, (w + 3) / 4), bh = std::max<uint32_t>(1, (h + 3) / 4);
        const size_t n = bw * bh * blockBytes;
        if (o > dataSize || n > dataSize - o) return detail::Fail(err, "bc: mip levels past end");
        out.push_back(BcLevel{w, h, uint32_t(o), uint32_t(n)});
        o += n;
        if (w == 1 && h == 1) break;
        w = std::max<uint32_t>(1, w / 2);
        h = std::max<uint32_t>(1, h / 2);
    }
    if (o != dataSize) return detail::Fail(err, "bc: mip levels do not cover the data");
    return true;
}

// Alpha of a BC3 level-0 block run (make_font.alpha_of / souls_formats.decode_bc kind 3).
inline bool Bc3Alpha(const uint8_t* blocks, size_t nbytes, uint32_t w, uint32_t h, std::vector<uint8_t>& out,
                     std::string* err) {
    const size_t bw = std::max<uint32_t>(1, (w + 3) / 4), bh = std::max<uint32_t>(1, (h + 3) / 4);
    if (nbytes < bw * bh * 16) return detail::Fail(err, "bc3: blocks past end");
    out.assign(size_t(w) * h, 0);
    for (size_t by = 0; by < bh; ++by)
        for (size_t bx = 0; bx < bw; ++bx) {
            const uint8_t* b = blocks + (by * bw + bx) * 16;
            const int a0 = b[0], a1 = b[1];
            int ap[8];
            ap[0] = a0;
            ap[1] = a1;
            if (a0 > a1) {
                for (int k = 1; k <= 6; ++k) ap[k + 1] = ((7 - k) * a0 + k * a1 + 3) / 7;
            } else {
                for (int k = 1; k <= 4; ++k) ap[k + 1] = ((5 - k) * a0 + k * a1 + 2) / 5;
                ap[6] = 0;
                ap[7] = 255;
            }
            uint64_t ab = 0;
            for (int k = 0; k < 6; ++k) ab |= uint64_t(b[2 + k]) << (8 * k);
            for (size_t i = 0; i < 16; ++i) {
                const size_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x >= w || y >= h) continue;
                out[y * w + x] = uint8_t(ap[(ab >> (3 * i)) & 7]);
            }
        }
    return true;
}

// make_font.enc_alpha_block: 4x4 alpha values (row major) -> 8-byte BC3 alpha block.
inline void EncAlphaBlock(const int a[16], uint8_t out[8]) {
    int hi = a[0], lo = a[0];
    for (int i = 1; i < 16; ++i) {
        hi = std::max(hi, a[i]);
        lo = std::min(lo, a[i]);
    }
    if (hi == lo) {
        out[0] = uint8_t(hi);
        out[1] = uint8_t(lo);
        std::memset(out + 2, 0, 6);
        return;
    }
    int pal[8];
    pal[0] = hi;
    pal[1] = lo;
    for (int k = 1; k <= 6; ++k) pal[k + 1] = ((7 - k) * hi + k * lo + 3) / 7;
    uint64_t bits = 0;
    for (int i = 0; i < 16; ++i) {
        int best = 0, bestD = 1 << 30;
        for (int j = 0; j < 8; ++j) {
            const int d = std::abs(pal[j] - a[i]);
            if (d < bestD) {
                bestD = d;
                best = j;
            }
        }
        bits |= uint64_t(best) << (3 * i);
    }
    out[0] = uint8_t(hi);
    out[1] = uint8_t(lo);
    for (int k = 0; k < 6; ++k) out[2 + k] = uint8_t(bits >> (8 * k));
}

inline const uint8_t kWhiteBc3Colour[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0};

// ---------------------------------------------------------------------- font patch (make_ar_font)

// make_font.bc3 page encode for one texture: the level-0 alpha as it is now, its mip chain re-averaged, and only
// the 4x4 blocks with a changed pixel re-encoded (white colour, as make_ar_font does). Other blocks are kept.
struct FontPage {
    size_t tex = 0;
    uint32_t w = 0, h = 0;
    std::vector<BcLevel> levels;
    Bytes orig;                    // the texture's data, as it was
    std::vector<uint8_t> page;     // level-0 alpha of orig
    std::vector<uint8_t> nw;       // level-0 alpha being drawn
    struct Rect {
        int x, y, w;
    };
    std::vector<Rect> rects, reuse;

    uint8_t& at(std::vector<uint8_t>& a, int x, int y) { return a[size_t(y) * w + size_t(x)]; }

    // a free cell w pixels wide and H tall: (x, y), or false when the page has none
    bool Place(int cw, int H, int& x, int& y) {
        for (auto& r : rects) {
            if (r.w >= cw) {
                x = r.x;
                y = r.y;
                r.x += cw + 2;
                r.w -= cw + 2;
                return true;
            }
        }
        for (size_t k = 0; k < reuse.size(); ++k) {
            if (reuse[k].w >= cw) {
                for (int yy = reuse[k].y; yy < reuse[k].y + H; ++yy)
                    for (int xx = reuse[k].x; xx < reuse[k].x + reuse[k].w; ++xx) at(nw, xx, yy) = 0;
                x = reuse[k].x;
                y = reuse[k].y;
                reuse.erase(reuse.begin() + long(k));
                return true;
            }
        }
        return false;
    }

    bool Encode(Bytes& data, std::string* err) const {
        data = orig;
        // dirty grid at the current level; an empty grid marks nothing (as numpy's empty slice does)
        std::vector<uint8_t> dirty(nw.size());
        for (size_t i = 0; i < nw.size(); ++i) dirty[i] = nw[i] != page[i];
        uint32_t dw = w, dh = h;
        std::vector<uint8_t> lvl = nw;
        uint32_t lw = w, lh = h;
        for (size_t li = 0; li < levels.size(); ++li) {
            if (li > 0) {
                if (lh > 1 && lw > 1) {
                    const uint32_t nh = lh / 2, nwd = lw / 2;
                    std::vector<uint8_t> nl(size_t(nh) * nwd);
                    for (uint32_t y = 0; y < nh; ++y)
                        for (uint32_t x = 0; x < nwd; ++x) {
                            const size_t a = size_t(2 * y) * lw + 2 * x;
                            nl[size_t(y) * nwd + x] = uint8_t((lvl[a] + lvl[a + lw] + lvl[a + 1] + lvl[a + lw + 1] + 2) / 4);
                        }
                    lvl = std::move(nl);
                    lw = nwd;
                    lh = nh;
                }
                if (dh >= 2 && dw >= 2) {
                    const uint32_t nh = dh / 2, nwd = dw / 2;
                    std::vector<uint8_t> nd(size_t(nh) * nwd, 0);
                    for (uint32_t y = 0; y < nh; ++y)
                        for (uint32_t x = 0; x < nwd; ++x) {
                            const size_t a = size_t(2 * y) * dw + 2 * x;
                            nd[size_t(y) * nwd + x] = dirty[a] | dirty[a + dw] | dirty[a + 1] | dirty[a + dw + 1];
                        }
                    dirty = std::move(nd);
                    dw = nwd;
                    dh = nh;
                } else {
                    dirty.clear();
                    dw = dh = 0;
                }
            }
            const BcLevel& L = levels[li];
            const size_t bw = std::max<uint32_t>(1, (L.w + 3) / 4), bh = std::max<uint32_t>(1, (L.h + 3) / 4);
            for (size_t by = 0; by < bh; ++by)
                for (size_t bx = 0; bx < bw; ++bx) {
                    bool any = false;
                    for (size_t y = by * 4; y < by * 4 + 4 && y < dh; ++y)
                        for (size_t x = bx * 4; x < bx * 4 + 4 && x < dw; ++x) any = any || dirty[y * dw + x];
                    if (!any) continue;
                    int blk[16];
                    for (size_t y = 0; y < 4; ++y)
                        for (size_t x = 0; x < 4; ++x) {
                            const size_t sx = bx * 4 + x, sy = by * 4 + y;
                            blk[y * 4 + x] = (sx < lw && sy < lh) ? lvl[sy * lw + sx] : 0;
                        }
                    const size_t off = L.off + (by * bw + bx) * 16;
                    if (off + 16 > data.size()) return detail::Fail(err, "font: block past end");
                    uint8_t enc[8];
                    EncAlphaBlock(blk, enc);
                    std::memcpy(data.data() + off, enc, 8);
                    std::memcpy(data.data() + off + 8, kWhiteBc3Colour, 8);
                }
        }
        return true;
    }
};

// REUSE_BLOCKS of make_ar_font.py: cells of characters the English text never uses (Cyrillic, Greek, ...).
inline bool ReuseBlock(uint32_t blk) {
    if (blk == 0x03 || blk == 0x04 || blk == 0xFF || blk == 0x30 || blk == 0x31 || blk == 0x32) return true;
    return blk >= 0x4E && blk <= 0x9F;
}

// make_ar_font.Page.__init__: free rows below the ink, and cells of characters the text never uses.
inline bool InitPage(FontPage& p, const Ccm& c, const Tpf& tpf, size_t texIdx, const Bytes& texData,
                     const std::set<uint32_t>& used, std::string* err) {
    p.tex = texIdx;
    p.w = tpf.tex[texIdx].w;
    p.h = tpf.tex[texIdx].h;
    p.orig = texData;
    if (!BcLevels(texData.size(), p.w, p.h, 16, p.levels, err)) return false;
    if (!Bc3Alpha(texData.data(), texData.size(), p.w, p.h, p.page, err)) return false;
    p.nw = p.page;
    const int H = int(kCellH);
    int bottom = 0;
    for (uint32_t y = 0; y < p.h; ++y)
        for (uint32_t x = 0; x < p.w; ++x)
            if (p.page[size_t(y) * p.w + x] > 0) bottom = std::max(bottom, int(y) + 1);
    if (bottom == 0) return detail::Fail(err, "font: empty text page");
    for (int y = (bottom + 4 + 3) / 4 * 4; y + H <= int(p.h); y += H + 2) p.rects.push_back({1, y, int(p.w) - 2});
    std::set<std::pair<int, int>> seen;
    for (const auto& g : c.groups) {
        for (uint32_t cp = g.a; cp <= g.b; ++cp) {
            const size_t gi = size_t(g.i) + (cp - g.a);
            if (gi >= c.glyphs.size()) return detail::Fail(err, "font: group past glyphs");
            const CcmGlyph& e = c.glyphs[gi];
            if (e.s[3] != int16_t(texIdx) || used.count(cp) || !ReuseBlock(cp >> 8)) continue;
            const int x = int(std::nearbyint(double(e.v[0]) * p.w)), yy = int(std::nearbyint(double(e.v[1]) * p.h));
            const int x2 = int(std::nearbyint(double(e.v[2]) * p.w)), y2 = int(std::nearbyint(double(e.v[3]) * p.h));
            if (seen.count({x, yy}) || y2 - yy != H) continue;
            seen.insert({x, yy});
            p.reuse.push_back({x, yy, x2 - x});
        }
    }
    std::set<std::pair<int, int>> usedRects;
    for (const auto& g : c.groups) {
        for (uint32_t cp = g.a; cp <= g.b; ++cp) {
            const size_t gi = size_t(g.i) + (cp - g.a);
            if (gi >= c.glyphs.size()) return detail::Fail(err, "font: group past glyphs");
            const CcmGlyph& e = c.glyphs[gi];
            if (used.count(cp) && e.s[3] == int16_t(texIdx))
                usedRects.insert({int(std::nearbyint(double(e.v[0]) * p.w)), int(std::nearbyint(double(e.v[1]) * p.h))});
        }
    }
    std::vector<FontPage::Rect> keep;
    for (const auto& r : p.reuse)
        if (!usedRects.count({r.x, r.y})) keep.push_back(r);
    std::stable_sort(keep.begin(), keep.end(), [](const FontPage::Rect& a, const FontPage::Rect& b) { return a.w < b.w; });
    p.reuse = std::move(keep);
    return true;
}

// make_ar_font.digit_cell: the pack's Arabic-Indic digit, cropped to its ink and centred in the ASCII digit's cell.
inline bool DigitCell(const PackGlyph& g, int H, int w, std::vector<uint8_t>& cell, std::string* err) {
    const int gw = g.width;
    int x0 = gw, x1 = -1;
    for (int x = 0; x < gw; ++x)
        for (int y = 0; y < H; ++y)
            if (g.alpha[size_t(y) * gw + x] > 8) {
                x0 = std::min(x0, x);
                x1 = std::max(x1, x);
            }
    if (x1 < 0) return detail::Fail(err, "font: empty digit");
    const int aw = x1 - x0 + 1;
    std::vector<uint8_t> a(size_t(aw) * H);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < aw; ++x) a[size_t(y) * aw + x] = g.alpha[size_t(y) * gw + x0 + x];
    int cw = aw;
    if (aw > w) {                       // resize to the cell width (box filter; upstream uses LANCZOS)
        cw = w;
        std::vector<uint8_t> r(size_t(w) * H);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < w; ++x) {
                const int sa = x * aw / w, sb = std::max(sa + 1, (x + 1) * aw / w);
                unsigned sum = 0;
                for (int s = sa; s < sb; ++s) sum += a[size_t(y) * aw + s];
                r[size_t(y) * w + x] = uint8_t(sum / unsigned(sb - sa));
            }
        a = std::move(r);
    }
    cell.assign(size_t(w) * H, 0);
    const int xo = (w - cw) / 2;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < cw; ++x) cell[size_t(y) * w + xo + x] = a[size_t(y) * cw + x];
    return true;
}

struct FontResult {
    Bytes ccm, tpf;
    size_t letters = 0;     // Arabic glyphs added
    size_t spare = 0;       // reuse cells left
};

// make_ar_font.build for one font (style 0 dsfont24, 1 talkfont24): adds the pack's glyphs to the CCM and TPF.
// The baseline of the Japanese fonts (make_ar_font.style_of) is not applied: pack cells sit on the USA baseline.
inline bool PatchFont(const Bytes& ccmIn, const Bytes& tpfIn, const std::vector<PackGlyph>& glyphs, uint8_t style,
                      const std::set<uint32_t>& used, bool digits, FontResult& out, std::string* err) {
    Ccm c;
    if (!CcmParse(ccmIn, c, err)) return false;
    Tpf tpf;
    if (!TpfParse(tpfIn, tpf, err)) return false;
    if (c.h != kCellH) return detail::Fail(err, "font: cell height is not 26");
    const auto ai = c.Index('e');
    if (!ai || *ai >= c.glyphs.size()) return detail::Fail(err, "font: no 'e' glyph");
    const size_t texI = size_t(c.glyphs[*ai].s[3]);
    if (texI >= tpf.tex.size()) return detail::Fail(err, "font: texture index");
    // pages after the first, emptiest first (by the lowest row of cells), never the *_1000 button-icon pages
    std::map<size_t, double> last;
    for (const auto& g : c.glyphs) {
        const size_t t = size_t(g.s[3]);
        const double y2 = double(g.v[3]);
        if (!last.count(t) || y2 > last[t]) last[t] = y2;
    }
    std::vector<size_t> more;
    for (size_t i = 0; i < tpf.tex.size(); ++i) {
        const std::string& nm = tpf.tex[i].name;
        const bool icon = nm.size() >= 5 && nm.compare(nm.size() - 5, 5, "_1000") == 0;
        if (i != texI && !icon) more.push_back(i);
    }
    std::stable_sort(more.begin(), more.end(), [&](size_t a, size_t b) {
        return (last.count(a) ? last[a] : 0.0) > (last.count(b) ? last[b] : 0.0);
    });
    std::vector<FontPage> pages;
    auto openPage = [&](size_t i) -> bool {
        FontPage p;
        Bytes data(tpf.tex[i].size);
        std::memcpy(data.data(), tpfIn.data() + tpf.tex[i].off, tpf.tex[i].size);
        if (!InitPage(p, c, tpf, i, data, used, err)) return false;
        pages.push_back(std::move(p));
        return true;
    };
    if (!openPage(texI)) return false;
    const int H = int(kCellH);
    const int TW = int(pages[0].w), TH = int(pages[0].h);

    // the Arabic cells (pack order, stable sort by width descending, as make_ar_font.build)
    std::vector<const PackGlyph*> cells;
    std::vector<const PackGlyph*> digitGlyphs(10, nullptr);
    for (const auto& g : glyphs) {
        if (g.style != style || g.height != kCellH) continue;
        if (g.isDigit) {
            if (g.cp >= 0x0660 && g.cp <= 0x0669) digitGlyphs[g.cp - 0x0660] = &g;
        } else {
            cells.push_back(&g);
        }
    }
    std::stable_sort(cells.begin(), cells.end(),
                     [](const PackGlyph* a, const PackGlyph* b) { return a->width > b->width; });

    std::map<uint32_t, CcmGlyph> entries;
    if (digits) {
        for (int k = 0; k < 10; ++k) {
            const auto gi = c.Index(uint32_t(0x30 + k));
            if (!gi || *gi >= c.glyphs.size() || !digitGlyphs[size_t(k)]) return detail::Fail(err, "font: digit");
            const CcmGlyph& g = c.glyphs[*gi];
            if (size_t(g.s[3]) != texI) return detail::Fail(err, "font: digits not on the text page");
            const int x = int(std::nearbyint(double(g.v[0]) * TW)), y = int(std::nearbyint(double(g.v[1]) * TH));
            const int x2 = int(std::nearbyint(double(g.v[2]) * TW)), y2 = int(std::nearbyint(double(g.v[3]) * TH));
            if (y2 - y != H || x2 <= x) return detail::Fail(err, "font: digit cell");
            std::vector<uint8_t> cell;
            if (!DigitCell(*digitGlyphs[size_t(k)], H, x2 - x, cell, err)) return false;
            for (int yy = 0; yy < H; ++yy)
                for (int xx = 0; xx < x2 - x; ++xx) pages[0].nw[size_t(y + yy) * TW + size_t(x + xx)] = cell[size_t(yy) * (x2 - x) + size_t(xx)];
            entries[uint32_t(0x660 + k)] = g;
        }
    }
    for (const PackGlyph* cell : cells) {
        const int w = cell->width;
        size_t k = 0;
        int x = 0, y = 0;
        for (;;) {
            if (k == pages.size()) {
                if (more.empty()) return detail::Fail(err, "font: no room for an Arabic glyph");
                const size_t i = more.back();
                more.pop_back();
                if (!openPage(i)) return false;
            }
            if (pages[k].Place(w, H, x, y)) break;
            ++k;
        }
        FontPage& pg = pages[k];
        for (int yy = 0; yy < H; ++yy)
            for (int xx = 0; xx < w; ++xx) pg.nw[size_t(y + yy) * pg.w + size_t(x + xx)] = cell->alpha[size_t(yy) * w + size_t(xx)];
        CcmGlyph e;
        e.v[0] = float(double(x) / pg.w);
        e.v[1] = float(double(y) / pg.h);
        e.v[2] = float(double(x + w) / pg.w);
        e.v[3] = float(double(y + H) / pg.h);
        e.s[0] = 0;
        e.s[1] = int16_t(w);
        e.s[2] = int16_t(cell->advance);
        e.s[3] = int16_t(pg.tex);
        entries[cell->cp] = e;
    }
    const size_t letters = cells.size();
    // new code groups and glyphs, appended (existing indices unchanged)
    const size_t first = c.glyphs.size();
    size_t k = 0;
    std::vector<CcmGroup> runs;
    for (const auto& kv : entries) {
        if (c.Index(kv.first)) return detail::Fail(err, "font: code point already in the font");
        c.glyphs.push_back(kv.second);
        if (!runs.empty() && runs.back().b + 1 == kv.first) runs.back().b = kv.first;
        else runs.push_back(CcmGroup{kv.first, kv.first, uint32_t(first + k)});
        ++k;
    }
    for (const auto& r : runs) c.groups.push_back(r);
    std::stable_sort(c.groups.begin(), c.groups.end(), [](const CcmGroup& a, const CcmGroup& b) { return a.a < b.a; });

    std::map<size_t, Bytes> repl;
    size_t spare = 0;
    for (const auto& pg : pages) {
        Bytes data;
        if (!pg.Encode(data, err)) return false;
        repl[pg.tex] = std::move(data);
        spare += pg.reuse.size();
    }
    out.ccm = CcmWrite(c);
    if (!TpfRebuild(tpfIn, tpf, repl, out.tpf, err)) return false;
    out.letters = letters;
    out.spare = spare;
    return true;
}

// -------------------------------------------------------------------------------------------- DRB

// drbparse.parse: the sections of menu.drb and its shapes (type name and record offset per shape).
struct DrbShape {
    size_t i = 0;
    std::u16string type;
    size_t off = 0;     // record offset in the file
};
struct DrbFile {
    std::vector<DrbShape> shapes;
    size_t strBase = 0;
};

inline bool DrbParse(const Bytes& d, DrbFile& out, std::string* err) {
    out = DrbFile{};
    std::map<std::string, std::pair<size_t, uint32_t>> secs;   // tag -> (data offset, count)
    size_t o = 0x10;
    while (o + 16 <= d.size()) {
        std::string tag;
        for (int k = 3; k >= 0; --k) tag.push_back(char(d[o + size_t(k)]));
        while (!tag.empty() && tag.back() == '\0') tag.pop_back();   // python: .strip('\0') on both ends
        while (!tag.empty() && tag.front() == '\0') tag.erase(tag.begin());
        const uint32_t size = BeU32(&d[o + 4]), count = BeU32(&d[o + 8]);
        secs[tag] = {o + 16, count};
        if (size > d.size()) return detail::Fail(err, "drb: section size");
        o = (o + 16 + size + 15) & ~size_t(15);
        if (tag == "END") break;
    }
    if (!secs.count("STR") || !secs.count("SHPR") || !secs.count("SHAP")) return detail::Fail(err, "drb: sections");
    const size_t str0 = secs["STR"].first, shpr0 = secs["SHPR"].first, shap0 = secs["SHAP"].first;
    const uint32_t n = secs["SHAP"].second;
    out.strBase = str0;
    auto str = [&](uint32_t off, std::u16string& s) -> bool {
        size_t e = str0 + off;
        if (e >= d.size()) return false;
        while (e + 1 < d.size() && !(d[e] == 0 && d[e + 1] == 0)) e += 2;
        if (e + 1 >= d.size()) return false;
        s.clear();
        for (size_t p = str0 + off; p < e; p += 2) s.push_back(char16_t(uint16_t((d[p] << 8) | d[p + 1])));
        return true;
    };
    for (uint32_t i = 0; i < n; ++i) {
        if (!detail::Has(d.size(), shap0 + size_t(i) * 8, 8)) return detail::Fail(err, "drb: shape table past end");
        const uint32_t t = BeU32(&d[shap0 + size_t(i) * 8]), po = BeU32(&d[shap0 + size_t(i) * 8 + 4]);
        DrbShape s;
        s.i = i;
        if (!str(t, s.type)) return detail::Fail(err, "drb: shape type");
        s.off = shpr0 + po;
        out.shapes.push_back(std::move(s));
    }
    return true;
}

// drb_rtl.py constants (the same on the USA, European and Asian menus)
inline constexpr uint32_t kDrbKeepFmg = 76;
inline constexpr uint32_t kDrbKeepRowFmg = 77;
inline constexpr uint32_t kDrbKeepRowIds[3] = {32000, 32001, 32002};

struct DrbBox {
    int16_t l, t, r, b;
};
inline bool DrbRect(const Bytes& d, size_t o, DrbBox& r) {
    if (!detail::Has(d.size(), o, 8)) return false;
    r.l = int16_t((d[o] << 8) | d[o + 1]);
    r.t = int16_t((d[o + 2] << 8) | d[o + 3]);
    r.r = int16_t((d[o + 4] << 8) | d[o + 5]);
    r.b = int16_t((d[o + 6] << 8) | d[o + 7]);
    return true;
}

// drb_rtl.main + drb_rtl.retarget. Only bytes SHPR+0x16 and SHPR+0x1C.. change: the size stays the same.
// Text shapes are right-aligned (bit 0 of SHPR+0x16) unless they are a stat label (FMG 76), a Status tab row label
// (FMG 77, ids 32000-32002, box 12..336) or a HUD name box; the literal "HUD表示" is retargeted to (70, 6104).
inline bool PatchMenuDrb(const Bytes& in, Bytes& out, size_t& flipped, std::string* err) {
    out = in;
    flipped = 0;
    DrbFile f;
    if (!DrbParse(in, f, err)) return false;
    std::vector<const DrbShape*> texts;
    for (const auto& s : f.shapes)
        if (s.type == u"Text") texts.push_back(&s);
    auto isRowLabel = [&](size_t o) {
        if (!detail::Has(out.size(), o, 0x24) || out[o + 0x17] != 1) return false;
        const uint32_t cat = BeU32(&out[o + 0x1C]), sid = BeU32(&out[o + 0x20]);
        DrbBox r;
        DrbRect(out, o, r);
        bool id = false;
        for (uint32_t k : kDrbKeepRowIds) id = id || sid == k;
        return cat == kDrbKeepRowFmg && id && r.l == 12 && r.r == 336;
    };
    for (const DrbShape* t : texts) {
        const size_t o = t->off;
        if (!detail::Has(out.size(), o, 0x24)) return detail::Fail(err, "drb: text record past end");
        if (out[o + 0x16] & 3) continue;
        const uint32_t cat = out[o + 0x17] == 1 ? BeU32(&out[o + 0x1C]) : 0xFFFFFFFFu;
        DrbBox r;
        DrbRect(out, o, r);
        const bool box1 = r.l == 226 && r.t == 483 && r.r == 506 && r.b == 505;
        const bool box2 = r.l == 227 && r.t == 649 && r.r == 507 && r.b == 671;
        const bool keepBox = out[o + 0x17] == 2 && (box1 || box2);
        if (cat == kDrbKeepFmg || isRowLabel(o) || keepBox) continue;
        out[o + 0x16] |= 1;
        ++flipped;
    }
    // retarget the literal "HUD表示" (H U D 8868 793A) to (70, 6104)
    const char16_t lit[] = {u'H', u'U', u'D', 0x8868, 0x793A};
    for (const DrbShape* t : texts) {
        if (!detail::Has(out.size(), t->off, 0x24)) return detail::Fail(err, "drb: text record past end");
        const size_t o = t->off;
        if (out[o + 0x17] != 0) continue;
        if (!detail::Has(out.size(), o, 0x24)) return detail::Fail(err, "drb: text record past end");
        const uint32_t sOff = BeU32(&out[o + 0x1C]);
        std::u16string s;
        size_t e = f.strBase + sOff;
        if (e >= out.size()) continue;
        bool ok = true;
        size_t k = 0;
        for (;; ++k) {
            if (e + 1 >= out.size()) {
                ok = false;
                break;
            }
            const uint16_t u = uint16_t((out[e] << 8) | out[e + 1]);
            if (u == 0) break;
            if (k >= 5 || u != uint16_t(lit[k])) ok = false;
            e += 2;
        }
        if (!ok || k != 5) continue;
        out[o + 0x17] = 1;
        PutBeU32(out, o + 0x1C, 70);      // FMG 70 (options menu)
        PutBeU32(out, o + 0x20, 6104);    // string 6104 ("عناصر الشاشة", see EXTRA in the pack)
    }
    return true;
}

// ------------------------------------------------------------------- BC1 / BC3 colour (menu.tpf, HUD)

inline constexpr size_t kMaxTexPixels = size_t(1) << 22;   // 4 Mpx: the largest texture the patcher decodes

inline void Bc565Expand(uint16_t v, int c[3]) {
    c[0] = ((v >> 11) & 31) * 255 / 31;
    c[1] = ((v >> 5) & 63) * 255 / 63;
    c[2] = (v & 31) * 255 / 31;
}

// One BC1 colour block (8 bytes) -> 16 RGB pixels, row major. Four-colour mode when c0 > c1; otherwise
// three-colour mode with index 3 = black.
inline void Bc1DecodeBlock(const uint8_t* b, uint8_t rgb[16][3]) {
    const uint16_t c0 = uint16_t(b[0] | (b[1] << 8)), c1 = uint16_t(b[2] | (b[3] << 8));
    int p[4][3];
    Bc565Expand(c0, p[0]);
    Bc565Expand(c1, p[1]);
    for (int k = 0; k < 3; ++k) {
        if (c0 > c1) {
            p[2][k] = (2 * p[0][k] + p[1][k] + 1) / 3;
            p[3][k] = (p[0][k] + 2 * p[1][k] + 1) / 3;
        } else {
            p[2][k] = (p[0][k] + p[1][k] + 1) / 2;
            p[3][k] = 0;
        }
    }
    const uint32_t bits = uint32_t(b[4]) | uint32_t(b[5]) << 8 | uint32_t(b[6]) << 16 | uint32_t(b[7]) << 24;
    for (int i = 0; i < 16; ++i) {
        const int idx = int((bits >> (2 * i)) & 3);
        for (int k = 0; k < 3; ++k) rgb[i][k] = uint8_t(p[idx][k]);
    }
}

// BC1 level (w x h, 8 bytes per 4x4 block) -> RGB, w*h*3 bytes. Partial edge blocks are read whole and clipped.
inline bool Bc1DecodeImage(const uint8_t* blocks, size_t n, uint32_t w, uint32_t h, std::vector<uint8_t>& rgb,
                           std::string* err) {
    if (w == 0 || h == 0 || size_t(w) * h > kMaxTexPixels) return detail::Fail(err, "bc1: texture size");
    const size_t bw = (w + 3) / 4, bh = (h + 3) / 4;
    if (n < bw * bh * 8) return detail::Fail(err, "bc1: blocks past end");
    rgb.assign(size_t(w) * h * 3, 0);
    for (size_t by = 0; by < bh; ++by)
        for (size_t bx = 0; bx < bw; ++bx) {
            uint8_t px[16][3];
            Bc1DecodeBlock(blocks + (by * bw + bx) * 8, px);
            for (size_t i = 0; i < 16; ++i) {
                const size_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x >= w || y >= h) continue;
                for (int k = 0; k < 3; ++k) rgb[(y * w + x) * 3 + k] = px[i][k];
            }
        }
    return true;
}

// BC3 level -> RGBA (alpha from the BC3 alpha block, colour from the BC1 part). Same bounds as Bc1DecodeImage.
inline bool Bc3DecodeImage(const uint8_t* blocks, size_t n, uint32_t w, uint32_t h, std::vector<uint8_t>& rgba,
                           std::string* err) {
    if (w == 0 || h == 0 || size_t(w) * h > kMaxTexPixels) return detail::Fail(err, "bc3: texture size");
    std::vector<uint8_t> alpha;
    if (!Bc3Alpha(blocks, n, w, h, alpha, err)) return false;
    const size_t bw = (w + 3) / 4, bh = (h + 3) / 4;
    rgba.assign(size_t(w) * h * 4, 0);
    for (size_t by = 0; by < bh; ++by)
        for (size_t bx = 0; bx < bw; ++bx) {
            uint8_t px[16][3];
            Bc1DecodeBlock(blocks + (by * bw + bx) * 16 + 8, px);
            for (size_t i = 0; i < 16; ++i) {
                const size_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x >= w || y >= h) continue;
                uint8_t* o = &rgba[(y * w + x) * 4];
                o[0] = px[i][0];
                o[1] = px[i][1];
                o[2] = px[i][2];
                o[3] = alpha[y * w + x];
            }
        }
    return true;
}

// One 4x4 block -> BC1 colour (8 bytes). Endpoints are the brightest and darkest pixel (BT.601-style integer luma),
// quantised to 565; 4-colour mode, nearest palette entry. A flat block is encoded exactly (index 0 = its colour;
// black uses c0 = 1, c1 = 0 with index 1).
inline void Bc1EncodeBlock(const uint8_t px[16][3], uint8_t out[8]) {
    int hiI = 0, loI = 0, hiL = -1, loL = 1 << 30;
    for (int i = 0; i < 16; ++i) {
        const int l = 299 * px[i][0] + 587 * px[i][1] + 114 * px[i][2];
        if (l > hiL) {
            hiL = l;
            hiI = i;
        }
        if (l < loL) {
            loL = l;
            loI = i;
        }
    }
    auto pack565 = [](const uint8_t* c) {
        const int r = (c[0] * 31 + 127) / 255, g = (c[1] * 63 + 127) / 255, b = (c[2] * 31 + 127) / 255;
        return uint16_t((r << 11) | (g << 5) | b);
    };
    auto expand = [](uint16_t v, double e[3]) {
        e[0] = ((v >> 11) & 31) * 255.0 / 31;
        e[1] = ((v >> 5) & 63) * 255.0 / 63;
        e[2] = (v & 31) * 255.0 / 31;
    };
    uint16_t c0 = pack565(px[hiI]), c1 = pack565(px[loI]);
    double e0[3], e1[3];
    expand(c0, e0);
    expand(c1, e1);
    if (c0 < c1) {
        std::swap(c0, c1);
        for (int k = 0; k < 3; ++k) std::swap(e0[k], e1[k]);
    }
    double pal[4][3];
    for (int k = 0; k < 3; ++k) {
        pal[0][k] = e0[k];
        pal[1][k] = e1[k];
        pal[2][k] = (2 * e0[k] + e1[k]) / 3;
        pal[3][k] = (e0[k] + 2 * e1[k]) / 3;
    }
    uint32_t bits = 0;
    const bool flat = c0 == c1;
    for (int i = 0; i < 16; ++i) {
        int best = 0;
        double bestD = 1e300;
        for (int j = 0; j < 4; ++j) {
            double d = 0;
            for (int k = 0; k < 3; ++k) {
                const double t = px[i][k] - pal[j][k];
                d += t * t;
            }
            if (d < bestD) {
                bestD = d;
                best = j;
            }
        }
        bits |= uint32_t(best) << (2 * i);
    }
    if (flat) {
        if (c0 > 0) {
            c1 = uint16_t(c0 - 1);
            bits = 0;                         // index 0 = c0, its exact colour
        } else {
            c0 = 1;
            c1 = 0;
            bits = 0x55555555u;               // index 1 = c1 = black
        }
    }
    out[0] = uint8_t(c0 & 255);
    out[1] = uint8_t(c0 >> 8);
    out[2] = uint8_t(c1 & 255);
    out[3] = uint8_t(c1 >> 8);
    out[4] = uint8_t(bits);
    out[5] = uint8_t(bits >> 8);
    out[6] = uint8_t(bits >> 16);
    out[7] = uint8_t(bits >> 24);
}

// RGB level -> BC1 blocks for a w x h level (edge blocks padded by clamping the coordinates).
inline void Bc1EncodeImage(const std::vector<uint8_t>& rgb, uint32_t w, uint32_t h, uint8_t* out) {
    const size_t bw = (w + 3) / 4, bh = (h + 3) / 4;
    for (size_t by = 0; by < bh; ++by)
        for (size_t bx = 0; bx < bw; ++bx) {
            uint8_t px[16][3];
            for (size_t i = 0; i < 16; ++i) {
                const size_t x = std::min<size_t>(bx * 4 + (i & 3), w - 1), y = std::min<size_t>(by * 4 + (i >> 2), h - 1);
                for (int k = 0; k < 3; ++k) px[i][k] = rgb[(y * w + x) * 3 + k];
            }
            Bc1EncodeBlock(px, out + (by * bw + bx) * 8);
        }
}

// Every mip level of a BC1 texture (the texture's own mip count): level 0 is `rgb`, each next level a 2x2 box
// average of the one before. `data` holds the texture's bytes on entry and the encoded levels on return; bytes past
// the last level are kept as they were.
inline bool Bc1EncodeMips(std::vector<uint8_t> rgb, uint32_t w, uint32_t h, uint32_t mips, Bytes& data,
                          std::string* err) {
    if (mips == 0 || mips > 16) return detail::Fail(err, "bc1: mip count");
    size_t off = 0;
    uint32_t cw = w, ch = h;
    for (uint32_t k = 0; k < mips; ++k) {
        const size_t n = size_t(std::max<uint32_t>(1, (cw + 3) / 4)) * std::max<uint32_t>(1, (ch + 3) / 4) * 8;
        if (off > data.size() || n > data.size() - off) return detail::Fail(err, "bc1: mip levels past end");
        Bc1EncodeImage(rgb, cw, ch, data.data() + off);
        off += n;
        if (k + 1 < mips) {
            const uint32_t nw = std::max<uint32_t>(1, cw / 2), nh = std::max<uint32_t>(1, ch / 2);
            std::vector<uint8_t> nx(size_t(nw) * nh * 3);
            for (uint32_t y = 0; y < nh; ++y)
                for (uint32_t x = 0; x < nw; ++x)
                    for (int c = 0; c < 3; ++c) {
                        unsigned s = 0, cnt = 0;
                        for (uint32_t dy = 0; dy < 2; ++dy)
                            for (uint32_t dx = 0; dx < 2; ++dx) {
                                const uint32_t sx = std::min(x * 2 + dx, cw - 1), sy = std::min(y * 2 + dy, ch - 1);
                                s += rgb[(size_t(sy) * cw + sx) * 3 + c];
                                ++cnt;
                            }
                        nx[(size_t(y) * nw + x) * 3 + c] = uint8_t((s + cnt / 2) / cnt);
                    }
            rgb.swap(nx);
            cw = nw;
            ch = nh;
        }
    }
    return true;
}

// ----------------------------------------------------------------- statistics for make_ar_* parity

// numpy.median over doubles (mean of the two middle values for an even count). False when empty.
inline bool MedianOf(std::vector<double> v, double& out) {
    if (v.empty()) return false;
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    out = n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
    return true;
}

// numpy.percentile(v, p) with linear interpolation. False when empty.
inline bool PercentileOf(std::vector<double> v, double p, double& out) {
    if (v.empty()) return false;
    std::sort(v.begin(), v.end());
    const double pos = p / 100.0 * double(v.size() - 1);
    const size_t lo = size_t(std::floor(pos));
    const size_t hi = std::min(lo + 1, v.size() - 1);
    out = v[lo] + (v[hi] - v[lo]) * (pos - double(lo));
    return true;
}

// ------------------------------------------------------------------ HUD labels (make_ar_hud.draw_label)

// Replaces the cream letter in a 19x19 Menu08 label cell with the pack's mask, drawn in the letter's own
// cream on the cell's box colour. The colours and the box come from the disc's texture.
inline bool HudApply(std::vector<uint8_t>& rgba, uint32_t W, uint32_t H, const PackHud& hud, std::string* err) {
    if (hud.w == 0 || hud.h == 0 || hud.alpha.size() != size_t(hud.w) * hud.h)
        return detail::Fail(err, "hud: mask size");
    if (size_t(hud.x0) + hud.w > W || size_t(hud.y0) + hud.h > H) return detail::Fail(err, "hud: cell past texture");
    const size_t n = size_t(hud.w) * hud.h;
    std::vector<double> dark[3], ink[3], darkA;
    std::vector<uint8_t> inside(n, 0);
    for (size_t i = 0; i < n; ++i) {
        const size_t x = hud.x0 + i % hud.w, y = hud.y0 + i / hud.w;
        const uint8_t* p = &rgba[(y * W + x) * 4];
        const double lum = (p[0] + p[1] + p[2]) / 3.0;
        inside[i] = p[3] > 180;
        if (!inside[i]) continue;
        if (lum < 40) {
            for (int k = 0; k < 3; ++k) dark[k].push_back(p[k]);
            darkA.push_back(p[3]);
        }
        if (lum > 150)
            for (int k = 0; k < 3; ++k) ink[k].push_back(p[k]);
    }
    double box[3], ink3[3], boxA;
    for (int k = 0; k < 3; ++k) {
        if (!MedianOf(dark[k], box[k]) || !MedianOf(ink[k], ink3[k])) return detail::Fail(err, "hud: no box or letter");
    }
    if (!MedianOf(darkA, boxA)) return detail::Fail(err, "hud: no box");
    for (size_t i = 0; i < n; ++i) {
        const size_t x = hud.x0 + i % hud.w, y = hud.y0 + i / hud.w;
        uint8_t* p = &rgba[(y * W + x) * 4];
        double c[4] = {double(p[0]), double(p[1]), double(p[2]), double(p[3])};
        if (inside[i])
            for (int k = 0; k < 3; ++k) c[k] = box[k];
        if (inside[i]) c[3] = boxA;
        const double m = inside[i] ? hud.alpha[i] / 255.0 : 0.0;
        for (int k = 0; k < 3; ++k) c[k] = c[k] * (1 - m) + ink3[k] * m;
        c[3] = c[3] * (1 - m) + 255.0 * m;
        for (int k = 0; k < 4; ++k) p[k] = uint8_t(std::floor(std::min(255.0, std::max(0.0, c[k] + 0.5))));
    }
    return true;
}

// ----------------------------------------------------------------- menu.tpf (make_ar_title / _hud / _banners)

inline const PackBanner* FindBanner(const ArabicPack& pack, const char* name) {
    for (const auto& b : pack.banners)
        if (b.name == name) return &b;
    return nullptr;
}

inline bool FindTex(const Tpf& t, const char* name, size_t& idx) {
    for (size_t i = 0; i < t.tex.size(); ++i)
        if (t.tex[i].name == name) {
            idx = i;
            return true;
        }
    return false;
}

// menu.tpf: the title logo ("Title", BC1 mip 0), the two HUD hand labels (Menu08, BC3) and the five centre
// banners (Menu14-18, BC1, tinted per area). Every other texture stays byte for byte. Each replaced texture keeps
// its size, so TpfRebuild writes it in place.
inline bool PatchMenuTpf(const ArabicPack& pack, const Bytes& in, Bytes& out, std::string* err) {
    Tpf t;
    if (!TpfParse(in, t, err)) return false;
    std::map<size_t, Bytes> repl;
    auto texData = [&](size_t i) {
        const TpfTex& tx = t.tex[i];
        return Bytes(in.begin() + tx.off, in.begin() + tx.off + tx.size);
    };

    size_t ti = 0;
    if (!FindTex(t, "Title", ti)) return detail::Fail(err, "tpf: no Title texture");
    {
        const TpfTex& tx = t.tex[ti];
        if (tx.fmt != 0 || tx.w != 1024 || tx.h != 1024 || pack.titleBc1.size() != kTitleBc1Bytes ||
            tx.size < kTitleBc1Bytes)
            return detail::Fail(err, "tpf: Title is not a 1024x1024 BC1 texture");
        Bytes d = texData(ti);
        std::memcpy(d.data(), pack.titleBc1.data(), kTitleBc1Bytes);
        repl[ti] = std::move(d);
    }

    size_t hi = 0;
    if (!FindTex(t, "Menu08", hi)) return detail::Fail(err, "tpf: no Menu08 texture");
    if (!pack.hud.empty()) {
        const TpfTex& tx = t.tex[hi];
        if (tx.fmt != 5 || tx.mips != 1 || tx.w % 4 || tx.h % 4 || size_t(tx.w) * tx.h > kMaxTexPixels)
            return detail::Fail(err, "tpf: Menu08 is not a BC3 texture of one mip");
        Bytes d = texData(hi);
        std::vector<uint8_t> rgba;
        if (!Bc3DecodeImage(d.data(), d.size(), tx.w, tx.h, rgba, err)) return false;
        std::vector<uint8_t> nw = rgba;
        for (const PackHud& h : pack.hud)
            if (!HudApply(nw, tx.w, tx.h, h, err)) return false;
        const size_t bw = tx.w / 4;
        for (size_t by = 0; by < tx.h / 4; ++by)
            for (size_t bx = 0; bx < bw; ++bx) {
                bool dirty = false;
                for (size_t i = 0; i < 16 && !dirty; ++i) {
                    const size_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                    dirty = std::memcmp(&nw[(y * tx.w + x) * 4], &rgba[(y * tx.w + x) * 4], 4) != 0;
                }
                if (!dirty) continue;
                int a[16];
                uint8_t px[16][3];
                for (size_t i = 0; i < 16; ++i) {
                    const size_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                    const uint8_t* p = &nw[(y * tx.w + x) * 4];
                    a[i] = p[3];
                    for (int k = 0; k < 3; ++k) px[i][k] = p[k];
                }
                uint8_t* blk = d.data() + (by * bw + bx) * 16;
                EncAlphaBlock(a, blk);
                Bc1EncodeBlock(px, blk + 8);
            }
        repl[hi] = std::move(d);
    }

    static const char* const kBanners[5] = {"Menu14", "Menu15", "Menu16", "Menu17", "Menu18"};
    for (const char* name : kBanners) {
        size_t bi = 0;
        if (!FindTex(t, name, bi)) return detail::Fail(err, "tpf: missing banner texture");
        const TpfTex& tx = t.tex[bi];
        const PackBanner* pb = FindBanner(pack, name);
        if (!pb || tx.fmt != 0 || tx.w != 1024 || tx.h != 128 || tx.mips != 1 || pb->w != 1024 || pb->h != 128 ||
            pb->alpha.size() != size_t(1024) * 128)
            return detail::Fail(err, "tpf: banner is not a 1024x128 BC1 texture of one mip");
        Bytes d = texData(bi);
        std::vector<uint8_t> rgb;
        if (!Bc1DecodeImage(d.data(), d.size(), 1024, 128, rgb, err)) return false;
        std::vector<uint8_t> nw(rgb.size());
        for (size_t i = 0; i < rgb.size(); ++i) nw[i] = rgb[i];
        // make_ar_banners.draw_area: colour at full brightness from the original English in each area, then the
        // mask times that colour in place of the English.
        for (const PackArea& ar : pb->areas) {
            if (ar.x0 >= ar.x1 || ar.x1 > 1024) return detail::Fail(err, "tpf: banner area");
            std::vector<double> lum;
            std::vector<double> cr[3];
            double lumMax = 0;
            for (uint32_t y = 0; y < 128; ++y)
                for (uint32_t x = ar.x0; x < ar.x1; ++x) {
                    const uint8_t* p = &rgb[(size_t(y) * 1024 + x) * 3];
                    const double l = std::max({double(p[0]), double(p[1]), double(p[2])});
                    lum.push_back(l);
                    lumMax = std::max(lumMax, l);
                }
            std::vector<double> onL;
            std::vector<double> onC[3];
            size_t j = 0;
            for (uint32_t y = 0; y < 128; ++y)
                for (uint32_t x = ar.x0; x < ar.x1; ++x, ++j)
                    if (lum[j] > 0.5 * lumMax) {
                        const uint8_t* p = &rgb[(size_t(y) * 1024 + x) * 3];
                        onL.push_back(lum[j]);
                        for (int k = 0; k < 3; ++k) onC[k].push_back(p[k]);
                    }
            double medL = 0, p90 = 0;
            if (!MedianOf(onL, medL) || !PercentileOf(onL, 90, p90)) return detail::Fail(err, "tpf: banner area is empty");
            double col[3];
            for (int k = 0; k < 3; ++k) {
                double md = 0;
                MedianOf(onC[k], md);
                col[k] = md / std::max(1e-6, medL) * p90;
            }
            for (uint32_t y = 0; y < 128; ++y)
                for (uint32_t x = ar.x0; x < ar.x1; ++x) {
                    const double m = pb->alpha[size_t(y) * 1024 + x] / 255.0;
                    for (int k = 0; k < 3; ++k) {
                        const double v = m * col[k] + 0.5;
                        nw[(size_t(y) * 1024 + x) * 3 + k] = uint8_t(std::floor(std::min(255.0, std::max(0.0, v))));
                    }
                }
        }
        Bytes enc = texData(bi);
        if (!Bc1EncodeMips(nw, 1024, 128, tx.mips, enc, err)) return false;
        repl[bi] = std::move(enc);
    }
    return TpfRebuild(in, t, repl, out, err);
}

// ----------------------------------------------------------------- Xbox pad button sprites (XBX0)

// src-over of one straight-alpha pixel onto another (integer, rounded). A cleared destination (alpha 0) takes the
// source colour exactly, so painting a sprite over a cleared cell is a copy.
inline void OverPixel(uint8_t* d, const uint8_t* s) {
    const int sa = s[3], da = d[3];
    if (sa == 0) return;
    const int oa = sa + da * (255 - sa) / 255;
    for (int k = 0; k < 3; ++k) d[k] = uint8_t((s[k] * sa + d[k] * da * (255 - sa) / 255 + oa / 2) / oa);
    d[3] = uint8_t(oa);
}

// One BC3 texture (its mip chain, every level in turn): clears and paints the atlas's Xbox cells on level 0,
// then carries the change down the chain (a mip pixel is averaged from its 2x2 children only where a child
// changed). A 4x4 block is re-encoded only when its colour or its alpha changed: an untouched block keeps its
// bytes.
inline bool PatchBc3CellsTex(const PackXboxAtlas& atlas, bool skipHud, const TpfTex& tx, Bytes& data,
                             std::string* err) {
    if (tx.fmt != 5 || tx.w % 4 || tx.h % 4 || size_t(tx.w) * tx.h > kMaxTexPixels)
        return detail::Fail(err, "xbox: atlas is not a BC3 texture of whole 4x4 blocks");
    // The levels in the data. mips > 0 declares that many levels (Menu08 has one), at most 16, stopping at 1x1.
    // mips == 0 is the full chain down to 1x1 (the retail dsfont24 case, as BcLevels reads it): the walk takes
    // levels until the data is used up or 1x1 is reached. A declared count that leaves data over is retried as the
    // full chain, which some TPFs store despite the header. Trailing bytes shorter than the next level (alignment
    // padding) are left as they are. Anything else fails with the details, so the failure names its own cause.
    std::vector<BcLevel> levels;
    size_t covered = 0;
    auto walk = [&](uint32_t maxLevels, bool stopWhenFull, std::vector<BcLevel>& lv, size_t& end) -> bool {
        lv.clear();
        size_t o = 0;
        uint32_t w = tx.w, h = tx.h;
        for (uint32_t k = 0; k < maxLevels; ++k) {
            const size_t n = std::max<size_t>(1, (w + 3) / 4) * std::max<size_t>(1, (h + 3) / 4) * 16;
            if (o > data.size() || n > data.size() - o) { end = o; return false; }
            lv.push_back(BcLevel{w, h, uint32_t(o), uint32_t(n)});
            o += n;
            if (stopWhenFull && o == data.size()) break;
            if (w == 1 && h == 1) break;
            w = std::max<uint32_t>(1, w / 2);
            h = std::max<uint32_t>(1, h / 2);
        }
        end = o;
        return true;
    };
    const std::string where = "xbox: atlas " + atlas.name + " " + std::to_string(tx.w) + "x" +
                              std::to_string(tx.h) + ", mips " + std::to_string(tx.mips) + ", data " +
                              std::to_string(data.size()) + " bytes";
    if (!walk(tx.mips == 0 ? 16u : uint32_t(tx.mips), tx.mips == 0, levels, covered))
        return detail::Fail(err, (where + ": mip levels past end, covered " + std::to_string(covered)).c_str());
    if (covered != data.size() && tx.mips > 0) {
        std::vector<BcLevel> full;
        size_t fullEnd = 0;
        if (walk(16, false, full, fullEnd) && fullEnd == data.size()) {
            levels = std::move(full);
            covered = fullEnd;
        }
    }
    if (covered != data.size()) {
        const BcLevel& last = levels.back();
        const bool more = !(last.w == 1 && last.h == 1);
        const size_t nextN = more ? std::max<size_t>(1, (std::max<uint32_t>(1, last.w / 2) + 3) / 4) *
                                        std::max<size_t>(1, (std::max<uint32_t>(1, last.h / 2) + 3) / 4) * 16
                                  : 0;
        const size_t rest = data.size() - covered;
        if (!more || rest >= nextN)
            return detail::Fail(err, (where + ": mip levels do not cover the texture data, covered " +
                                      std::to_string(covered) + " bytes in " + std::to_string(levels.size()) +
                                      " levels").c_str());
    }
    std::vector<uint8_t> prev, prevDirty;   // the previous level's new RGBA and its changed pixels
    uint32_t pw = 0, ph = 0;
    for (size_t k = 0; k < levels.size(); ++k) {
        const BcLevel& L = levels[k];
        std::vector<uint8_t> orig, cur;
        if (!Bc3DecodeImage(data.data() + L.off, L.n, L.w, L.h, orig, err)) return false;
        cur = orig;
        std::vector<uint8_t> dirty(size_t(L.w) * L.h, 0);
        if (k == 0) {
            for (const PackXboxCell& c : atlas.cells) {
                if (skipHud && (c.flags & 1)) continue;
                if (c.x1 > L.w || c.y1 > L.h) return detail::Fail(err, "xbox: cell outside its atlas");
                const uint32_t cw = c.x1 - c.x0;
                for (uint32_t y = c.y0; y < c.y1; ++y)
                    for (uint32_t x = c.x0; x < c.x1; ++x) {
                        uint8_t* d = &cur[(size_t(y) * L.w + x) * 4];
                        const uint8_t* src = &c.rgba[(size_t(y - c.y0) * cw + (x - c.x0)) * 4];
                        d[0] = d[1] = d[2] = d[3] = 0;          // clear to transparent black, then composite
                        OverPixel(d, src);
                    }
            }
        } else {
            for (uint32_t y = 0; y < L.h; ++y)
                for (uint32_t x = 0; x < L.w; ++x) {
                    bool any = false;
                    int sum[4] = {0, 0, 0, 0}, n = 0;
                    for (uint32_t dy = 0; dy < 2; ++dy)
                        for (uint32_t dx = 0; dx < 2; ++dx) {
                            const uint32_t cx = std::min(2 * x + dx, pw - 1), cy = std::min(2 * y + dy, ph - 1);
                            any = any || prevDirty[size_t(cy) * pw + cx];
                            for (int q = 0; q < 4; ++q) sum[q] += prev[(size_t(cy) * pw + cx) * 4 + q];
                            ++n;
                        }
                    if (!any) continue;
                    for (int q = 0; q < 4; ++q) cur[(size_t(y) * L.w + x) * 4 + q] = uint8_t((sum[q] + n / 2) / n);
                }
        }
        for (size_t i = 0; i < dirty.size(); ++i)
            dirty[i] = std::memcmp(&cur[i * 4], &orig[i * 4], 4) != 0;
        const size_t bw = std::max<uint32_t>(1, (L.w + 3) / 4), bh = std::max<uint32_t>(1, (L.h + 3) / 4);
        for (size_t by = 0; by < bh; ++by)
            for (size_t bx = 0; bx < bw; ++bx) {
                bool colChanged = false, alphaChanged = false;
                int a[16];
                uint8_t px[16][3];
                for (size_t i = 0; i < 16; ++i) {
                    const size_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                    if (x >= L.w || y >= L.h) {   // outside the level: as the encoder pads it, zero
                        a[i] = 0;
                        px[i][0] = px[i][1] = px[i][2] = 0;
                        continue;
                    }
                    const size_t o = (y * L.w + x) * 4;
                    a[i] = cur[o + 3];
                    for (int q = 0; q < 3; ++q) px[i][q] = cur[o + q];
                    colChanged = colChanged || std::memcmp(&cur[o], &orig[o], 3) != 0;
                    alphaChanged = alphaChanged || cur[o + 3] != orig[o + 3];
                }
                if (!colChanged && !alphaChanged) continue;
                uint8_t* blk = data.data() + L.off + (by * bw + bx) * 16;
                if (alphaChanged) EncAlphaBlock(a, blk);
                if (colChanged) Bc1EncodeBlock(px, blk + 8);
            }
        prev = std::move(cur);
        prevDirty = std::move(dirty);
        pw = L.w;
        ph = L.h;
    }
    return true;
}

// The named atlases of an XBX0 pack painted on one TPF (every other texture stays byte for byte).
inline bool PatchXboxTpf(const ArabicPack& pack, const Bytes& in, const std::vector<const char*>& atlases,
                         bool skipHud, Bytes& out, std::string* err) {
    Tpf t;
    if (!TpfParse(in, t, err)) return false;
    std::map<size_t, Bytes> repl;
    for (const char* name : atlases) {
        const PackXboxAtlas* atlas = pack.FindXbox(name);
        size_t ti = 0;
        if (!atlas) return detail::Fail(err, "xbox: atlas missing from the pack");
        if (!FindTex(t, name, ti)) return detail::Fail(err, (std::string("tpf: no ") + name + " texture").c_str());
        const TpfTex& tx = t.tex[ti];
        if (tx.size > in.size() || tx.off > in.size() - tx.size) return detail::Fail(err, "tpf: texture past end");
        Bytes d(in.begin() + long(tx.off), in.begin() + long(tx.off + tx.size));
        if (!PatchBc3CellsTex(*atlas, skipHud, tx, d, err)) return false;
        repl[ti] = std::move(d);
    }
    return TpfRebuild(in, t, repl, out, err);
}

// ----------------------------------------------------------------- source, overlay and release

enum class ReleaseKind { Unknown, US, EU, Asia, Japan };

struct PatchOptions {
    bool applyArabic = true;    // the Arabic text, font, HUD, banners and title (false: Xbox buttons only)
    bool xboxButtons = false;   // the Xbox pad's button sprites on DSFont24_1000, Menu00 and Menu08
    bool latinDigits = false;   // keep 0-9 as they are (default: Arabic-Indic digits)
};

// Reads a file by its path relative to PS3_GAME/USRDIR (e.g. "MSG/NA_ENGLISH/menu.msgbnd"). `exists` tells whether a
// file is there; reads never modify the source.
struct SourceReader {
    std::function<bool(const std::string&, Bytes&)> read;
    std::function<bool(const std::string&)> exists;
};

// Writes a file at a relative path under the output folder. Returns false on failure.
using OverlayWriter = std::function<bool(const std::string&, const Bytes&)>;

struct PatchResult {
    ReleaseKind release = ReleaseKind::Unknown;
    size_t fontLetters[2] = {0, 0};   // dsfont24, talkfont24: Arabic glyphs added
    size_t fontSpare[2] = {0, 0};     // reuse cells left
    size_t strChanged[2] = {0, 0};    // menu, item
    size_t strKept[2] = {0, 0};
    size_t strSkipped[2] = {0, 0};    // left as the disc has them (tags, lines, glyphs differ)
    size_t drbFlipped = 0;
    std::vector<std::string> written;
};

struct ReleaseFolders {
    ReleaseKind kind;
    const char* msg;       // MSG/<msg>, "" for MSG (Japan)
    const char* font;      // FONT/<font>, "" for FONT
    const char* fontFrom;  // the font the patch reads when it differs (EU reads NA_ENGLISH), else ""
};

// gamefiles.py RELEASES. DetectRelease tries them in this order (EU first: that disc has every folder).
inline constexpr ReleaseFolders kReleases[] = {
    {ReleaseKind::EU, "UK_ENGLISH", "EU", "NA_ENGLISH"},
    {ReleaseKind::US, "NA_ENGLISH", "NA_ENGLISH", ""},
    {ReleaseKind::Asia, "ASIA_ENGLISH", "ASIA_ENGLISH", ""},
    {ReleaseKind::Japan, "", "", ""},
};

inline const ReleaseFolders& FoldersOf(ReleaseKind k) {
    for (const auto& r : kReleases)
        if (r.kind == k) return r;
    return kReleases[1];
}

inline std::string MsgDirOf(const ReleaseFolders& r) { return r.msg[0] ? std::string("MSG/") + r.msg : "MSG"; }
inline std::string FontDirOf(const ReleaseFolders& r) { return r.font[0] ? std::string("FONT/") + r.font : "FONT"; }
inline std::string FontFromOf(const ReleaseFolders& r) {
    return r.fontFrom[0] ? std::string("FONT/") + r.fontFrom : FontDirOf(r);
}

// The release whose files are in this source (gamefiles.release_of): EU, US, ASIA, JAPAN, each told by its
// menu.msgbnd (plain or .dcx). Unknown when none is there.
inline ReleaseKind DetectRelease(const SourceReader& src) {
    if (!src.exists) return ReleaseKind::Unknown;
    for (const auto& r : kReleases) {
        const std::string p = MsgDirOf(r) + "/menu.msgbnd";
        if (src.exists(p) || src.exists(p + ".dcx")) return r.kind;
    }
    return ReleaseKind::Unknown;
}

// A source file, decompressed when its .dcx exists (gamefiles.load); hadDcx keeps the template for writing back.
struct SrcFile {
    Bytes data;
    bool hadDcx = false;
    DcxInfo info;
};

inline bool LoadSrc(const SourceReader& src, const std::string& rel, SrcFile& f, std::string* err) {
    f = SrcFile{};
    if (!src.read) return detail::Fail(err, "source: no reader");
    Bytes raw;
    if (src.read(rel + ".dcx", raw)) {
        f.hadDcx = true;
        return DcxDecompress(raw, f.data, f.info, err);
    }
    if (!src.read(rel, f.data)) return detail::Fail(err, ("source: missing " + rel).c_str());
    return true;
}

// apply_ar.save(): the plain file, and its .dcx (same container settings as the source) when the source had one.
inline bool SaveOut(const OverlayWriter& dst, const std::string& rel, const Bytes& payload, const SrcFile& tpl,
                    PatchResult& res, std::string* err) {
    if (!dst(rel, payload)) return detail::Fail(err, ("write failed: " + rel).c_str());
    res.written.push_back(rel);
    if (!tpl.hadDcx) return true;
    Bytes z;
    if (!DcxCompress(payload, tpl.info, z, err)) return false;
    Bytes back;
    DcxInfo ii;
    if (!DcxDecompress(z, back, ii, err) || back != payload) return detail::Fail(err, "dcx: round trip");
    if (!dst(rel + ".dcx", z)) return detail::Fail(err, ("write failed: " + rel + ".dcx").c_str());
    res.written.push_back(rel + ".dcx");
    return true;
}

// ----------------------------------------------------------------- menu text (apply_ar.main, per entry)

// TAG = <\?[^?]*\?>  (apply_ar.TAG): the game's placeholders
inline std::vector<std::u32string> TagsOf(const std::u32string& s, std::u32string* without = nullptr) {
    std::vector<std::u32string> tags;
    std::u32string rest;
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == U'<' && i + 1 < s.size() && s[i + 1] == U'?') {
            size_t j = i + 2;
            while (j < s.size() && s[j] != U'?') ++j;
            if (j + 1 < s.size() && s[j + 1] == U'>') {
                tags.push_back(s.substr(i, j + 2 - i));
                i = j + 2;
                continue;
            }
        }
        rest.push_back(s[i]);
        ++i;
    }
    if (without) *without = rest;
    return tags;
}

inline size_t CountNewlines(const std::u32string& s) { return size_t(std::count(s.begin(), s.end(), U'\n')); }

// REWRAP (apply_ar.REWRAP): the FMGs whose long text is re-wrapped against the widest original line, and the font
// that draws it. (bnd: 0 menu, 1 item; fmg)
struct RewrapInfo {
    uint8_t bnd;
    uint16_t fmg;
    uint8_t font;   // 0 dsfont24, 1 talkfont24
};
inline constexpr RewrapInfo kRewrap[] = {
    {0, 1, 1}, {0, 3, 1}, {0, 30, 0}, {0, 78, 0}, {1, 16, 0}, {1, 17, 0},
    {1, 23, 0}, {1, 24, 0}, {1, 25, 0}, {1, 26, 0}, {1, 27, 0}, {1, 29, 0},
};

inline const RewrapInfo* RewrapOf(uint8_t bnd, uint16_t fmg) {
    for (const auto& r : kRewrap)
        if (r.bnd == bnd && r.fmg == fmg) return &r;
    return nullptr;
}

// apply_ar.US_ONLY and EXTRA are carried by the pack's flags (kPackFlagUsOnly, kPackFlagExtra).

struct StringStats {
    size_t changed = 0, kept = 0, skipped = 0;
};

// Applies the pack's Arabic strings of one BND3 (menu = 0, item = 1) to its FMG entries, in apply_ar.main's order:
// per entry: string by string (kept / skipped / changed), then EXTRA, then the FMG is written back.
inline bool PatchBndStrings(const ArabicPack& pack, uint8_t bnd, Bnd3& archive, ReleaseKind rel,
                            const Ccm newFont[2], const Ccm origFont[2], StringStats& st, std::string* err) {
    for (auto& e : archive.entries) {
        if (!e.hasId) continue;
        const uint16_t fmgId = uint16_t(e.id);
        std::vector<const PackString*> list;
        for (const auto& s : pack.strings)
            if (s.bnd == bnd && s.fmg == fmgId) list.push_back(&s);
        if (list.empty()) continue;
        FmgMap m;
        if (!FmgRead(e.data, m, err)) return false;

        // widest original English line for a REWRAP FMG, measured with the original font
        const RewrapInfo* rw = RewrapOf(bnd, fmgId);
        int maxW = 600;
        if (rw) {
            bool any = false;
            int w = 0;
            for (const auto& kv : m) {
                if (!kv.second || kv.second->empty()) continue;
                const std::u32string en = ToU32(*kv.second);
                size_t a = 0;
                for (size_t i = 0; i <= en.size(); ++i)
                    if (i == en.size() || en[i] == U'\n') {
                        const std::u32string line = en.substr(a, i - a);
                        const int lw = ArabicWidth(line, origFont[rw->font]);
                        w = any ? std::max(w, lw) : lw;
                        any = true;
                        a = i + 1;
                    }
            }
            if (any) maxW = w;
        }

        for (const PackString* s : list) {
            const uint32_t k = s->id;
            if (s->flags & kPackFlagExtra) {   // apply_ar.EXTRA: set after the FMG's own strings, not counted
                m[k] = s->text;
                continue;
            }
            if (rel != ReleaseKind::US && (s->flags & kPackFlagUsOnly)) {
                ++st.kept;
                continue;
            }
            auto it = m.find(k);
            if (it == m.end() || !it->second) {
                ++st.kept;
                continue;
            }
            const std::u32string en = ToU32(*it->second);
            std::u32string g;
            if (rw) {
                const int font = rw->font;
                const WidthFn width = [&newFont, font](const U32& line) { return ArabicWidth(line, newFont[font]); };
                g = ToGameText(ToU32(s->text), &width, maxW, pack.bidi);
            } else {
                g = ToU32(s->text);
            }
            std::u32string plain;
            const std::vector<std::u32string> gTags = TagsOf(g, &plain);
            std::vector<std::u32string> eTags = TagsOf(en);
            std::vector<std::u32string> a = gTags, b = eTags;
            std::sort(a.begin(), a.end());
            std::sort(b.begin(), b.end());
            bool ok = a == b;
            if (ok && !rw && rel == ReleaseKind::US && CountNewlines(g) != CountNewlines(en)) ok = false;
            if (ok) {
                for (char32_t ch : plain) {
                    if (ch == U'\n' || en.find(ch) != std::u32string::npos) continue;
                    for (int f = 0; f < 2 && ok; ++f)
                        if (!newFont[f].Index(uint32_t(ch))) ok = false;
                    if (!ok) break;
                }
            }
            if (!ok) {
                ++st.skipped;
                continue;
            }
            m[k] = ToU16(g);
            ++st.changed;
        }
        e.data = FmgWrite(m);
    }
    return true;
}

// apply_ar.main for one release: fonts, the two text archives, menu.drb and menu.tpf. Reads only from src and
// writes only through dst. Every output with a .dcx in the source gets one too.
// Xbox buttons only (no Arabic text): dsfont24.tpf (DSFont24_1000) and menu.tpf (Menu00, Menu08) carry the button
// sprites. The .ccm, the messages, menu.drb and talkfont24 stay as they are on the disc.
inline bool BuildXboxOnly(const ArabicPack& pack, const SourceReader& src, const OverlayWriter& dst,
                          const ReleaseFolders& R, PatchResult& res, std::string* err) {
    SrcFile font;
    if (!LoadSrc(src, FontFromOf(R) + "/dsfont24.tpf", font, err)) return false;
    Bytes fontOut;
    if (!PatchXboxTpf(pack, font.data, {"DSFont24_1000"}, false, fontOut, err)) return false;
    if (!SaveOut(dst, FontDirOf(R) + "/dsfont24.tpf", fontOut, font, res, err)) return false;
    SrcFile menu;
    if (!LoadSrc(src, "MENU/menu.tpf", menu, err)) return false;
    Bytes menuOut;
    if (!PatchXboxTpf(pack, menu.data, {"Menu00", "Menu08"}, false, menuOut, err)) return false;
    return SaveOut(dst, "MENU/menu.tpf", menuOut, menu, res, err);
}

inline bool BuildArabicOverlay(const ArabicPack& pack, const SourceReader& src, const OverlayWriter& dst,
                               const PatchOptions& opt, PatchResult& res, std::string* err) {
    res = PatchResult{};
    res.release = DetectRelease(src);
    if (res.release == ReleaseKind::Unknown) return detail::Fail(err, "no game text (MSG/.../menu.msgbnd) in source");
    const ReleaseFolders& R = FoldersOf(res.release);
    if (!opt.applyArabic) {
        if (!opt.xboxButtons) return detail::Fail(err, "nothing to build: no Arabic text and no Xbox buttons");
        return BuildXboxOnly(pack, src, dst, R, res, err);
    }
    const std::string mdir = MsgDirOf(R), fdir = FontDirOf(R), ffrom = FontFromOf(R);
    static const char* const kFontNames[2] = {"dsfont24", "talkfont24"};

    // code points of the game's own English (make_ar_font.used_codepoints)
    std::set<uint32_t> used;
    for (const char* b : {"menu", "item"}) {
        SrcFile f;
        if (!LoadSrc(src, mdir + "/" + b + ".msgbnd", f, err)) return false;
        Bnd3 arc;
        if (!Bnd3Parse(f.data, arc, err)) return false;
        for (const auto& e : arc.entries) {
            FmgMap m;
            if (!FmgRead(e.data, m, nullptr)) continue;
            for (const auto& kv : m)
                if (kv.second)
                    for (char32_t c : ToU32(*kv.second)) used.insert(uint32_t(c));
        }
    }

    Ccm newFont[2], origFont[2];
    for (int i = 0; i < 2; ++i) {
        SrcFile ccm, tpf;
        const std::string base = ffrom + "/" + kFontNames[i];
        if (!LoadSrc(src, base + ".ccm", ccm, err) || !LoadSrc(src, base + ".tpf", tpf, err)) return false;
        FontResult r;
        if (!PatchFont(ccm.data, tpf.data, pack.glyphs, uint8_t(i), used, !opt.latinDigits, r, err)) return false;
        if (!CcmParse(ccm.data, origFont[i], err) || !CcmParse(r.ccm, newFont[i], err)) return false;
        Bytes tpfOut = r.tpf;   // dsfont24 carries the Xbox button cells on top of the Arabic glyphs
        if (opt.xboxButtons && i == 0 && !PatchXboxTpf(pack, r.tpf, {"DSFont24_1000"}, false, tpfOut, err))
            return false;
        const std::string out = fdir + "/" + kFontNames[i];
        if (!SaveOut(dst, out + ".ccm", r.ccm, ccm, res, err) || !SaveOut(dst, out + ".tpf", tpfOut, tpf, res, err))
            return false;
        res.fontLetters[i] = r.letters;
        res.fontSpare[i] = r.spare;
    }

    for (uint8_t b = 0; b < 2; ++b) {
        const char* bn = b == 0 ? "menu" : "item";
        SrcFile f;
        if (!LoadSrc(src, mdir + "/" + bn + ".msgbnd", f, err)) return false;
        Bnd3 arc;
        if (!Bnd3Parse(f.data, arc, err)) return false;
        StringStats st;
        if (!PatchBndStrings(pack, b, arc, res.release, newFont, origFont, st, err)) return false;
        res.strChanged[b] = st.changed;
        res.strKept[b] = st.kept;
        res.strSkipped[b] = st.skipped;
        if (!SaveOut(dst, mdir + "/" + bn + ".msgbnd", Bnd3Rebuild(arc), f, res, err)) return false;
    }

    SrcFile drb;
    if (!LoadSrc(src, "MENU/menu.drb", drb, err)) return false;
    Bytes drbOut;
    size_t flipped = 0;
    if (!PatchMenuDrb(drb.data, drbOut, flipped, err)) return false;
    res.drbFlipped = flipped;
    if (!SaveOut(dst, "MENU/menu.drb", drbOut, drb, res, err)) return false;

    SrcFile tpf;
    if (!LoadSrc(src, "MENU/menu.tpf", tpf, err)) return false;
    Bytes tpfOut;
    if (!PatchMenuTpf(pack, tpf.data, tpfOut, err)) return false;
    if (opt.xboxButtons) {
        Bytes withXbox;
        if (!PatchXboxTpf(pack, tpfOut, {"Menu00", "Menu08"}, !pack.hud.empty(), withXbox, err)) return false;
        tpfOut = std::move(withXbox);
    }
    return SaveOut(dst, "MENU/menu.tpf", tpfOut, tpf, res, err);
}

#ifdef PS3RECOMP_PPU_ISO_H
// A SourceReader over a disc image opened with ppu_iso.h: MSG/, FONT/ and MENU/ map to /PS3_GAME/USRDIR/.
// The image must stay open for as long as the reader is used.
inline bool IsoMapPath(const std::string& rel, std::string& iso) {
    static const char* const kRoots[3] = {"MSG/", "FONT/", "MENU/"};
    if (rel.find("..") != std::string::npos) return false;
    for (const char* r : kRoots)
        if (rel.compare(0, std::strlen(r), r) == 0) {
            iso = "/PS3_GAME/USRDIR/" + rel;
            return true;
        }
    return false;
}

inline SourceReader MakeIsoSourceReader(const ppu_iso* iso) {
    constexpr uint64_t kMaxFile = uint64_t(64) << 20;   // text, fonts and menu textures are far smaller
    SourceReader s;
    s.exists = [iso](const std::string& rel) {
        std::string p;
        if (!iso || !IsoMapPath(rel, p)) return false;
        const ppu_iso_entry* e = ppu_iso_find(iso, p.c_str());
        return e != nullptr && !e->is_dir;
    };
    s.read = [iso](const std::string& rel, Bytes& out) {
        std::string p;
        if (!iso || !IsoMapPath(rel, p)) return false;
        const ppu_iso_entry* e = ppu_iso_find(iso, p.c_str());
        if (!e || e->is_dir || e->size > kMaxFile) return false;
        out.assign(static_cast<size_t>(e->size), 0);
        size_t done = 0;
        while (done < out.size()) {
            const int64_t n = ppu_iso_read(iso, e, done, out.data() + done, out.size() - done);
            if (n <= 0) return false;
            done += static_cast<size_t>(n);
        }
        return true;
    };
    return s;
}
#endif

}  // namespace xbox::arabic
