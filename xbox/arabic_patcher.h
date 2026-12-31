#pragma once
// Built-in Arabic translation, part 1: the open asset pack reader and the file codecs the patcher needs.
//
//   ArabicPack     arabic_pack.bin (magic DSAR, version 1, CRC32, zlib sections; see tools/build_arabic_pack.py)
//   Inflate*/Zlib  RFC 1951 inflate and RFC 1950 zlib, self-contained (no stb symbols, no zlib link)
//   DcxDecompress  EDGE (raw deflate or stored blocks), DFLT and DCP-DFLT containers
//   DcxCompress    EDGE with comp=0 64 KiB blocks, DFLT and DCP-DFLT with stored zlib blocks (lossless)
//   Bnd3Parse / Bnd3Rebuild   BND3 archives: header, flags, ids, names and alignment preserved
//   FmgRead / FmgWrite        big-endian v1 FMG string tables (UTF-16BE)
//
// Pure C++17. No Windows or WinRT headers, no exceptions, no macros. Every parser bounds-checks each offset,
// size and count against the buffer length before it reads or writes. The layouts follow
// tools/souls_formats.py and translations/arabic/fmg.py in timboat/demons-souls-recomp.
//
// Not in this part (later parts): the CCM / BC3 font patch, DRB right-alignment, the menu TPF patch, the
// callback overlay entry point (BuildArabicOverlay) and the ISO source helper.

#include <array>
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

// arabic_pack.bin, version 1 (see tools/build_arabic_pack.py for the layout and the flags).
inline constexpr uint8_t kPackFlagUsOnly = 1;
inline constexpr uint8_t kPackFlagRewrap = 2;
inline constexpr uint8_t kPackFlagExtra = 4;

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
    uint8_t advance = 0;
    int8_t pre = 0;
    int8_t bearingY = 0;
    Bytes alpha;            // width * height, 8-bit
};

class ArabicPack {
public:
    static constexpr uint16_t kVersion = 1;
    static constexpr size_t kMaxRaw = size_t(16) << 20;

    // Validates magic, version, total size and CRC32, inflates every section and parses the three required
    // sections (STR0, GLY0, TTL0). Returns false with a message on any malformed or truncated input.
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

        bool haveStr = false, haveGly = false, haveTtl = false;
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
                if (body.size() < 8 || std::memcmp(body.data(), "\x89PNG\r\n\x1a\n", 8) != 0)
                    return detail::Fail(err, "pack: logo is not a PNG");
                out.logoPng = std::move(body);
                haveTtl = true;
            } else if (tag == "META") {
                out.meta.assign(reinterpret_cast<const char*>(body.data()), body.size());
            }   // unknown sections are skipped
        }
        if (!haveStr || !haveGly || !haveTtl) return detail::Fail(err, "pack: missing required section");
        return true;
    }

    // Lookups used by the tests and by the installer.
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
    size_t CountDigits() const {
        size_t c = 0;
        for (const auto& g : glyphs) c += g.isDigit ? 1 : 0;
        return c;
    }

    std::vector<PackString> strings;
    std::vector<PackGlyph> glyphs;
    Bytes logoPng;
    std::string meta;

private:
    static bool ParseStrings(const Bytes& b, std::vector<PackString>& out, std::string* err) {
        uint32_t count = 0;
        if (!detail::RdLE32(b.data(), b.size(), 0, count)) return detail::Fail(err, "pack: bad string count");
        size_t o = 4;
        out.reserve(count);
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
            if (units > (b.size() - o) / 2) return detail::Fail(err, "pack: string text past end");
            s.text.resize(units);
            for (uint32_t k = 0; k < units; ++k) {
                uint16_t cu = 0;
                detail::RdLE16(b.data(), b.size(), o + size_t(k) * 2, cu);
                s.text[k] = char16_t(cu);
            }
            o += size_t(units) * 2;
            out.push_back(std::move(s));
        }
        if (o != b.size()) return detail::Fail(err, "pack: trailing bytes in STR0");
        return true;
    }

    static bool ParseGlyphs(const Bytes& b, std::vector<PackGlyph>& out, std::string* err) {
        uint32_t count = 0;
        if (!detail::RdLE32(b.data(), b.size(), 0, count)) return detail::Fail(err, "pack: bad glyph count");
        size_t o = 4;
        out.reserve(count);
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
            const size_t alpha = size_t(g.width) * g.height;
            if (!detail::Has(b.size(), o, alpha)) return detail::Fail(err, "pack: glyph bitmap past end");
            g.alpha.assign(b.begin() + long(o), b.begin() + long(o + alpha));
            o += alpha;
            out.push_back(std::move(g));
        }
        if (o != b.size()) return detail::Fail(err, "pack: trailing bytes in GLY0");
        return true;
    }
};

}  // namespace xbox::arabic
