// Host tests for xbox/arabic_patcher.h: the arabic_pack.bin reader, inflate / zlib, DCX (EDGE, DFLT, DCP-DFLT),
// BND3 and FMG round trips, shaping (arshape.py golden strings), the CCM / TPF font patch, menu.drb and menu.tpf,
// the overlay over a loose folder and a disc image (ppu_iso.h), and deterministic fuzzing of every parser.
//
// Build and run (ASan + UBSan):
//   g++ -std=c++17 -g -fsanitize=address,undefined -Wall -Wextra -Werror -pedantic -I<repo>
//       <repo>/xbox/tests/test_arabic_patcher.cpp -o t && ./t <repo>/xbox/Assets/arabic/arabic_pack.bin
#include "ps3recomp/runtime/ppu/ppu_iso.h"   // before the patcher: its PS3RECOMP_PPU_ISO_H section adds MakeIsoSourceReader
#include "xbox/arabic_patcher.h"

#include <cstdio>
#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <string>

using namespace xbox::arabic;

static int failures = 0;
static int checks = 0;

#define CHECK(cond, what)                                                       \
    do {                                                                        \
        ++checks;                                                               \
        if (!(cond)) {                                                          \
            ++failures;                                                         \
            std::printf("  [FAIL] %s  (%s:%d)\n", what, __FILE__, __LINE__);    \
        } else {                                                                \
            std::printf("  [PASS] %s\n", what);                                 \
        }                                                                       \
    } while (0)

// deterministic generator: fuzzing and payloads are reproducible
static uint64_t g_state = 0x243F6A8885A308D3ull;
static uint32_t Rnd() {
    g_state ^= g_state << 13;
    g_state ^= g_state >> 7;
    g_state ^= g_state << 17;
    return uint32_t(g_state >> 11);
}

static Bytes ReadFile(const char* path) {
    Bytes out;
    std::FILE* f = std::fopen(path, "rb");
    if (!f) return out;
    uint8_t buf[65536];
    size_t got = 0;
    while ((got = std::fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + got);
    std::fclose(f);
    return out;
}

// payload with both long repeats and noise, so inflate sees matches and literals
static Bytes MakePayload(size_t n) {
    Bytes p(n);
    for (size_t i = 0; i < n; ++i) {
        const uint32_t r = Rnd();
        p[i] = (r & 3) ? uint8_t("DemonSoulsArabic"[(i / 37) % 16]) : uint8_t(r >> 8);
    }
    return p;
}

static void Put(Bytes& b, size_t off, const char* s, size_t len) { std::memcpy(b.data() + off, s, len); }

// ---- DCX container templates (layouts as souls_formats.py reads them)

// EDGE: DCX/DCS/DCP/DCA/EgdT header with an empty block table; head = bytes up to the table (0x58)
static DcxInfo EdgeInfo() {
    DcxInfo info;
    info.kind = DcxKind::Edge;
    info.head.assign(0x58, 0);
    Put(info.head, 0x00, "DCX\0", 4);
    detail::PutBE32(info.head, 0x04, 0x11000000);
    detail::PutBE32(info.head, 0x08, 0x18);
    detail::PutBE32(info.head, 0x0C, 0x24);
    detail::PutBE32(info.head, 0x10, 0x2C);
    detail::PutBE32(info.head, 0x14, 0x58);
    Put(info.head, 0x18, "DCS\0", 4);
    Put(info.head, 0x24, "DCP\0", 4);
    Put(info.head, 0x28, "EDGE", 4);
    Put(info.head, 0x2C, "DCA\0", 4);
    detail::PutBE32(info.head, 0x30, 0x2C);
    Put(info.head, 0x34, "EgdT", 4);
    detail::PutBE32(info.head, 0x44, 0x10000);
    detail::PutBE32(info.head, 0x48, 0);
    detail::PutBE32(info.head, 0x4C, 0x24);
    detail::PutBE32(info.head, 0x50, 0);
    return info;
}

static DcxInfo DfltInfo() {
    DcxInfo info;
    info.kind = DcxKind::Dflt;
    info.head.assign(0x34, 0);
    Put(info.head, 0x00, "DCX\0", 4);
    detail::PutBE32(info.head, 0x04, 0x11000000);
    detail::PutBE32(info.head, 0x10, 0x2C);
    Put(info.head, 0x18, "DCS\0", 4);
    Put(info.head, 0x24, "DCP\0", 4);
    Put(info.head, 0x28, "DFLT", 4);
    Put(info.head, 0x2C, "DCA\0", 4);
    detail::PutBE32(info.head, 0x30, 8);
    return info;
}

static DcxInfo DcpInfo() {
    DcxInfo info;
    info.kind = DcxKind::DcpDflt;
    info.head = {'D', 'C', 'P', 0, 'D', 'F', 'L', 'T', 0, 0, 0, 0};
    info.tail = {'D', 'C', 'A', 0, 0, 0, 0, 8};
    return info;
}

// ---- pack

static void TestPack(const Bytes& pack) {
    std::printf("arabic_pack.bin:\n");
    ArabicPack p;
    std::string err;
    CHECK(!pack.empty(), "pack file is readable");
    CHECK(ArabicPack::Load(pack.data(), pack.size(), p, &err), "pack loads: magic, version, CRC32 and sections");
    CHECK(p.strings.size() >= 9950, "pack has the upstream string table (9950 + EXTRA)");
    CHECK(p.CountGlyphs(0) == 139 && p.CountGlyphs(1) == 139, "129 Arabic forms + 10 digits per font style");
    size_t digits = 0;
    for (const PackGlyph& g : p.glyphs) digits += g.isDigit ? 1 : 0;
    CHECK(digits == 20, "20 Arabic-Indic digit glyphs (10 per style)");
    CHECK(p.titleBc1.size() == kTitleBc1Bytes, "title TTL0 is 512 KiB of BC1 (mip 0 of the 1024x1024 Title)");
    CHECK(p.meta.find("ab036f7fea3d7f4d93d7d7e5ccfbf31fe7dd6351") != std::string::npos,
          "META records the upstream commit");

    const PackString* extra = p.FindString(0, 70, 6104);
    CHECK(extra && (extra->flags & kPackFlagExtra) && !extra->text.empty(), "EXTRA string menu/70/6104 is present");
    const PackString* usOnly = p.FindString(0, 77, 30101);
    CHECK(usOnly && (usOnly->flags & kPackFlagUsOnly), "US_ONLY flag on menu/77/30101");

    size_t rewrap = 0;
    std::vector<uint32_t> rewrapFmgs;
    for (const auto& s : p.strings)
        if (s.flags & kPackFlagRewrap) {
            ++rewrap;
            const uint32_t key = (uint32_t(s.bnd) << 16) | s.fmg;
            bool seen = false;
            for (uint32_t k : rewrapFmgs) seen = seen || k == key;
            if (!seen) rewrapFmgs.push_back(key);
        }
    CHECK(rewrap > 0 && rewrapFmgs.size() == 12, "REWRAP marks the 12 long-text FMGs");

    // no stored string is English: a string with more ASCII letters than Arabic letters would be a leak
    // game control tags such as <?select?> are not text: skip them before counting
    size_t englishLed = 0, withArabic = 0;
    for (const auto& s : p.strings) {
        size_t ascii = 0, arabic = 0;
        bool inTag = false;
        for (size_t k = 0; k < s.text.size(); ++k) {
            const char16_t c = s.text[k];
            if (!inTag && c == '<' && k + 1 < s.text.size() && s.text[k + 1] == '?') { inTag = true; ++k; continue; }
            if (inTag) {
                if (c == '?' && k + 1 < s.text.size() && s.text[k + 1] == '>') { inTag = false; ++k; }
                continue;
            }
            ascii += (c < 0x80 && ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) ? 1 : 0;
            arabic += (c >= 0x0600 && c <= 0x06FF) || (c >= 0xFB50 && c <= 0xFEFF) ? 1 : 0;
        }
        englishLed += ascii > arabic ? 1 : 0;
        withArabic += arabic > 0 ? 1 : 0;
    }
    CHECK(englishLed == 0, "no stored string is English-led (no game text in the pack)");
    CHECK(withArabic == p.strings.size(), "every stored string carries Arabic script");

    // corruption and truncation are rejected, never accepted or crashed on
    Bytes bad = pack;
    bad[300] ^= 0x40;
    CHECK(!ArabicPack::Load(bad.data(), bad.size(), p, &err) && err.find("CRC") != std::string::npos,
          "one flipped byte is caught by the CRC32");
    CHECK(!ArabicPack::Load(pack.data(), pack.size() - 1, p, &err), "a truncated pack is rejected");
    Bytes magic = pack;
    magic[0] = 'X';
    CHECK(!ArabicPack::Load(magic.data(), magic.size(), p, &err) && err.find("magic") != std::string::npos,
          "bad magic is rejected");
    // version 2 with a correct CRC: rejected for the version alone
    Bytes ver = pack;
    ver[4] = 2;
    const uint32_t crc2 = Crc32(ver.data() + 0x10, ver.size() - 0x10);
    detail::PutLE32(ver, 12, crc2);
    CHECK(!ArabicPack::Load(ver.data(), ver.size(), p, &err) && err.find("version") != std::string::npos,
          "unsupported version is rejected even with a valid CRC");
    CHECK(!ArabicPack::Load(pack.data(), 8, p, &err), "a buffer shorter than the header is rejected");
}

// ---- inflate / zlib

static void TestInflate() {
    std::printf("inflate / zlib:\n");
    static const uint8_t kFixedZlib[] = {0x78, 0xda, 0x4b, 0x4c, 0x4a, 0x4e, 0x84, 0x21, 0x00,
                                         0x1d, 0xe0, 0x04, 0x99};   // zlib.compress(b"abcabcabcabc", 9)
    Bytes out;
    std::string err;
    CHECK(InflateZlib(kFixedZlib, sizeof kFixedZlib, out, 64, &err) && out.size() == 12 &&
              std::memcmp(out.data(), "abcabcabcabc", 12) == 0,
          "fixed-Huffman zlib stream from Python decodes");
    Bytes small;
    CHECK(!InflateZlib(kFixedZlib, sizeof kFixedZlib, small, 4, &err), "output limit stops inflate early");
    Bytes badAdler(kFixedZlib, kFixedZlib + sizeof kFixedZlib);
    badAdler.back() ^= 1;
    Bytes o2;
    CHECK(!InflateZlib(badAdler.data(), badAdler.size(), o2, 64, &err), "a wrong Adler-32 is rejected");

    Bytes payload = MakePayload(70000);
    Bytes z = ZlibStored(payload.data(), payload.size());
    Bytes back;
    CHECK(InflateZlib(z.data(), z.size(), back, payload.size(), &err) && back == payload,
          "stored zlib writer round-trips a multi-block payload");
    // a stored block with a corrupted NLEN is rejected
    Bytes badStored = z;
    badStored[4] ^= 0xFF;   // LEN high byte no longer matches NLEN
    Bytes o3;
    CHECK(!InflateZlib(badStored.data(), badStored.size(), o3, 1 << 20, &err), "bad stored NLEN is rejected");
}

// ---- DCX

static void CheckDcxRoundTrip(const char* label, DcxInfo info, size_t n) {
    Bytes payload = MakePayload(n);
    Bytes file, back, outPayload;
    std::string err;
    CHECK(DcxCompress(payload, info, file, &err), (std::string(label) + ": compress").c_str());
    DcxInfo got;
    CHECK(DcxDecompress(file, back, got, &err) && back == payload,
          (std::string(label) + ": decompresses back to the same bytes").c_str());
    CHECK(got.kind == info.kind, (std::string(label) + ": container kind is kept").c_str());
}

static void TestDcx() {
    std::printf("DCX containers:\n");
    CheckDcxRoundTrip("EDGE comp=0, 200000 bytes (4 blocks)", EdgeInfo(), 200000);
    CheckDcxRoundTrip("EDGE comp=0, empty payload", EdgeInfo(), 0);
    CheckDcxRoundTrip("DFLT, 200000 bytes", DfltInfo(), 200000);
    CheckDcxRoundTrip("DCP-DFLT, 200000 bytes", DcpInfo(), 200000);

    // the EDGE writer produces 64 KiB blocks, comp=0, with the block count and sizes rewritten
    Bytes payload = MakePayload(200000), file;
    std::string err;
    DcxCompress(payload, EdgeInfo(), file, &err);
    uint32_t count = 0, usize = 0;
    detail::RdBE32(file.data(), file.size(), 0x50, count);
    detail::RdBE32(file.data(), file.size(), 0x1C, usize);
    CHECK(count == 4 && usize == 200000, "EDGE table: 4 blocks and DCS usize match the payload");
    uint32_t comp0 = 1;
    detail::RdBE32(file.data(), file.size(), 0x58 + 12, comp0);
    CHECK(comp0 == 0, "EDGE blocks are stored (comp=0)");

    // a real raw-deflate block from Python's zlib (comp=1) inside an EDGE container
    static const uint8_t kEdgeRaw[] = {
        0x73, 0x49, 0xcd, 0xcd, 0xcf, 0x53, 0x2f, 0x56, 0x08, 0xce, 0x2f, 0xcd, 0x29, 0x56, 0x70, 0x2c,
        0x4a, 0x4c, 0xca, 0x4c, 0x56, 0x28, 0x49, 0x2d, 0x2e, 0x51, 0x48, 0xca, 0xc9, 0x4f, 0xce, 0xd6,
        0x53, 0x70, 0x19, 0x55, 0x30, 0xaa, 0x60, 0x54, 0xc1, 0xa8, 0x82, 0x91, 0xad, 0x00, 0x00};
    DcxInfo tpl = EdgeInfo();
    Bytes comp1 = tpl.head;
    detail::PutBE32(comp1, 0x1C, 1320);                     // DCS usize
    detail::PutBE32(comp1, 0x20, uint32_t(sizeof kEdgeRaw));  // DCS csize
    detail::PutBE32(comp1, 0x30, 0x2C + 16);                 // DCA size = 8 + table size (0x24 + 16)
    detail::PutBE32(comp1, 0x4C, 0x24 + 16);
    detail::PutBE32(comp1, 0x50, 1);
    Bytes entry;
    detail::PushBE32(entry, 0);
    detail::PushBE32(entry, 0);
    detail::PushBE32(entry, uint32_t(sizeof kEdgeRaw));
    detail::PushBE32(entry, 1);
    comp1.insert(comp1.end(), entry.begin(), entry.end());
    comp1.insert(comp1.end(), kEdgeRaw, kEdgeRaw + sizeof kEdgeRaw);
    Bytes want;
    for (int i = 0; i < 40; ++i) {
        const char* s = "Demon's Souls Arabic test block. ";   // 33 bytes; 40 x 33 = 1320
        want.insert(want.end(), s, s + 33);
    }
    Bytes got;
    DcxInfo gi;
    CHECK(DcxDecompress(comp1, got, gi, &err) && got.size() == 1320 && got == want,
          "EDGE comp=1 block (Python raw deflate) decompresses");

    // limits: an output cap and a truncated block table are refused
    Bytes small;
    CHECK(!DcxDecompress(file, small, gi, &err, 1000), "DCX output cap is enforced");
    Bytes cut(file.begin(), file.begin() + 0x80);
    CHECK(!DcxDecompress(cut, small, gi, &err), "truncated EDGE table is rejected");
}

// ---- BND3 and FMG

static Bnd3 SampleBnd3(const Bytes& menuFmg, const Bytes& itemFmg) {
    Bnd3 b;
    std::memcpy(b.version, "2010    ", 8);
    b.fmt = 0x26;                               // id + name + usize
    b.head4[0] = 0x26;
    b.head4[1] = 0xFF;                          // big-endian
    b.align = 16;
    Bnd3Entry e1;
    e1.hasId = true; e1.id = 0;
    e1.hasName = true; e1.name = {'M', 'E', 'N', 'U', '.', 'f', 'm', 'g'};
    e1.hasUsize = true; e1.usize = uint32_t(menuFmg.size());
    e1.data = menuFmg;
    Bnd3Entry e2;
    e2.flags = 0x40;
    e2.hasId = true; e2.id = 1;
    e2.hasName = true; e2.name = {'I', 'T', 'E', 'M', '.', 'f', 'm', 'g'};
    e2.hasUsize = true; e2.usize = uint32_t(itemFmg.size());
    e2.data = itemFmg;
    b.entries = {e1, e2};
    return b;
}

static void TestBnd3AndFmg(const Bytes& pack) {
    std::printf("BND3 and FMG:\n");
    ArabicPack p;
    std::string err;
    ArabicPack::Load(pack.data(), pack.size(), p, &err);

    // FMG: the pack's own strings, grouped per file, through FmgWrite and FmgRead
    FmgMap menu, item;
    for (const auto& s : p.strings) {
        if (s.bnd == 0 && s.fmg == 70) menu[s.id] = s.text;
        if (s.bnd == 0 && s.fmg == 77) menu[s.id] = s.text;
        if (s.bnd == 1 && s.fmg == 16) item[s.id] = s.text;
    }
    menu[12345] = std::nullopt;                      // an empty slot is kept
    Bytes menuFmg = FmgWrite(menu);
    Bytes itemFmg = FmgWrite(item);
    FmgMap back;
    CHECK(FmgRead(menuFmg, back, &err) && back == menu, "FMG round-trips Arabic UTF-16BE text, EXTRA and US_ONLY ids");
    CHECK(back.count(6104) == 1 && back.at(6104) && back.at(6104)->size() > 3, "EXTRA 6104 reads back as Arabic text");
    CHECK(back.count(30101) == 1 && back.at(30101), "US_ONLY 30101 reads back");
    CHECK(back.count(12345) == 1 && !back.at(12345), "an empty FMG slot round-trips as empty");
    CHECK(FmgWrite(back) == menuFmg, "FMG write is stable after a read");

    // BND3: write, parse, rebuild identically; replace one payload; the other entries keep their data
    Bnd3 arch = SampleBnd3(menuFmg, itemFmg);
    Bytes file = Bnd3Rebuild(arch);
    Bnd3 parsed;
    CHECK(Bnd3Parse(file, parsed, &err), "BND3 parses what it wrote");
    CHECK(parsed.entries.size() == 2 && parsed.entries[0].id == 0 && parsed.entries[1].id == 1 &&
              parsed.entries[0].name == arch.entries[0].name && parsed.entries[1].flags == 0x40,
          "BND3 keeps ids, names and flags");
    CHECK(Bnd3Rebuild(parsed) == file, "BND3 rebuild of an unchanged parse is byte-identical");
    CHECK(parsed.version[0] == '2' && parsed.big, "BND3 keeps version and endianness");

    FmgMap edited = back;
    edited[6104] = std::u16string(u"\u0639\u0646\u0627\u0635\u0631");   // a changed EXTRA string
    parsed.entries[0].data = FmgWrite(edited);
    parsed.entries[0].usize = uint32_t(parsed.entries[0].data.size());
    Bytes file2 = Bnd3Rebuild(parsed);
    Bnd3 again;
    CHECK(Bnd3Parse(file2, again, &err), "BND3 with a replaced FMG parses");
    FmgMap got;
    CHECK(FmgRead(again.entries[0].data, got, &err) && got.at(6104) && *got.at(6104) == edited.at(6104).value(),
          "replaced FMG payload is the one that reads back");
    CHECK(again.entries[1].data == itemFmg, "the untouched BND3 entry keeps its bytes");

    // malformed BND3 and FMG are refused
    Bytes badBnd(file.begin(), file.begin() + 0x30);
    Bnd3 x;
    CHECK(!Bnd3Parse(badBnd, x, &err), "truncated BND3 is rejected");
    Bytes badFmg(menuFmg.begin(), menuFmg.begin() + 0x20);
    FmgMap y;
    CHECK(!FmgRead(badFmg, y, &err), "truncated FMG is rejected");
}

// ---- fuzzing: every parser survives random and truncated input (zero crashes under ASan/UBSan)

static void TestFuzz(const Bytes& pack) {
    std::printf("fuzzing (deterministic):\n");
    int accepted = 0;
    ArabicPack p;
    std::string err;
    // truncations at many cut points
    for (size_t cut = 0; cut < pack.size(); cut += 997) {
        if (ArabicPack::Load(pack.data(), cut, p, &err)) ++accepted;
    }
    CHECK(accepted == 0, "pack: every truncation is rejected");

    // mutated bodies with a correct CRC exercise inflate and the section parsers
    accepted = 0;
    for (int it = 0; it < 400; ++it) {
        Bytes m = pack;
        const int flips = 1 + int(Rnd() % 8);
        for (int k = 0; k < flips; ++k) m[0x10 + Rnd() % (m.size() - 0x10)] = uint8_t(Rnd());
        detail::PutLE32(m, 12, Crc32(m.data() + 0x10, m.size() - 0x10));
        if (ArabicPack::Load(m.data(), m.size(), p, &err)) ++accepted;
    }
    std::printf("  pack CRC-valid mutations: %d accepted of 400\n", accepted);
    CHECK(true, "pack: CRC-valid mutations never crash the reader");

    // DCX: random mutation and truncation of valid containers of each kind
    const DcxInfo infos[3] = {EdgeInfo(), DfltInfo(), DcpInfo()};
    for (const DcxInfo& info : infos) {
        Bytes payload = MakePayload(9000);
        Bytes file;
        DcxCompress(payload, info, file, &err);
        for (int it = 0; it < 300; ++it) {
            Bytes m = file;
            if (it % 3 == 0) m.resize(Rnd() % m.size());
            else for (int k = 0; k < 1 + int(Rnd() % 6); ++k) if (!m.empty()) m[Rnd() % m.size()] = uint8_t(Rnd());
            Bytes out;
            DcxInfo got;
            DcxDecompress(m, out, got, &err, 1 << 20);
        }
    }
    CHECK(true, "DCX: mutated and truncated containers never crash the decoder");

    // inflate on random streams
    for (int it = 0; it < 300; ++it) {
        Bytes junk(1 + Rnd() % 400);
        for (auto& b : junk) b = uint8_t(Rnd());
        Bytes out;
        InflateZlib(junk.data(), junk.size(), out, 1 << 16, &err);
        size_t used = 0;
        Bytes raw;
        InflateRaw(junk.data(), junk.size(), raw, 1 << 16, used, &err);
    }
    CHECK(true, "inflate: random streams never crash");

    // BND3 and FMG mutations
    Bytes fmg = FmgWrite(FmgMap{{1, std::u16string(u"abc")}, {2, std::nullopt}, {3, std::u16string(u"\u0627")}});
    Bnd3 arch = SampleBnd3(fmg, fmg);
    Bytes arc = Bnd3Rebuild(arch);
    for (int it = 0; it < 400; ++it) {
        Bytes m = (it & 1) ? arc : fmg;
        if (it % 4 == 0) m.resize(Rnd() % m.size());
        else for (int k = 0; k < 1 + int(Rnd() % 6); ++k) if (!m.empty()) m[Rnd() % m.size()] = uint8_t(Rnd());
        Bnd3 b;
        Bnd3Parse(m, b, &err);
        FmgMap f;
        FmgRead(m, f, &err);
    }
    CHECK(true, "BND3 and FMG: mutated and truncated files never crash the parsers");
}

// ===================================================================== Round 69b: fonts, DRB, menu.tpf, overlay
//
// Every synthetic input below is built here from the formats in the header. No game bytes are used.

#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

// PS3 TPF (platform 2, flag2 0): 28-byte entries, then names, then 16-byte aligned texture data
struct TestTex {
    const char* name;
    uint8_t fmt, mips;
    uint16_t w, h;
    Bytes data;
};

static Bytes BuildTpf(const std::vector<TestTex>& texs) {
    const size_t n = texs.size(), head = 0x10 + 28 * n;
    Bytes names;
    std::vector<size_t> nameOff, off;
    for (const TestTex& t : texs) {
        nameOff.push_back(head + names.size());
        const size_t len = std::strlen(t.name);
        names.insert(names.end(), t.name, t.name + len);
        names.push_back(0);
    }
    size_t o = (head + names.size() + 15) & ~size_t(15);
    for (const TestTex& t : texs) {
        off.push_back(o);
        o = (o + t.data.size() + 15) & ~size_t(15);
    }
    Bytes out(o, 0);
    std::memcpy(out.data(), "TPF\0", 4);
    PutBeU32(out, 8, uint32_t(n));
    out[0x0C] = 2;
    for (size_t i = 0; i < n; ++i) {
        const TestTex& t = texs[i];
        const size_t e = 0x10 + 28 * i;
        PutBeU32(out, e, uint32_t(off[i]));
        PutBeU32(out, e + 4, uint32_t(t.data.size()));
        out[e + 8] = t.fmt;
        out[e + 10] = t.mips;
        PutBe16(out, e + 12, t.w);
        PutBe16(out, e + 14, t.h);
        PutBeU32(out, e + 20, uint32_t(nameOff[i]));
        std::memcpy(out.data() + off[i], t.data.data(), t.data.size());
    }
    std::memcpy(out.data() + head, names.data(), names.size());
    return out;
}

// 4x4 blocks of an alpha image (w x h, a multiple of 4) -> BC3 with the given colour block
static Bytes EncodeBc3Alpha(const std::vector<int>& alpha, uint32_t w, uint32_t h, const uint8_t colour[8]) {
    Bytes out;
    for (uint32_t by = 0; by < h / 4; ++by)
        for (uint32_t bx = 0; bx < w / 4; ++bx) {
            int a[16];
            for (int i = 0; i < 16; ++i) a[i] = alpha[(by * 4 + size_t(i >> 2)) * w + bx * 4 + (i & 3)];
            uint8_t blk[16];
            EncAlphaBlock(a, blk);
            std::memcpy(blk + 8, colour, 8);
            out.insert(out.end(), blk, blk + 16);
        }
    return out;
}

// ---- a synthetic dsfont24: 95 ASCII glyphs in 26-px cells (cell rows 1-6), BC3 page 512x512, one mip

static Ccm SyntheticFont() {
    Ccm c;
    c.ver = 0x20;
    c.h = kCellH;
    c.tw = 512;
    c.th = 512;
    c.groups.push_back(CcmGroup{0x20, 0x7E, 0});
    for (uint32_t cp = 0x20; cp <= 0x7E; ++cp) {
        const uint32_t j = cp - 0x20, col = j % 16, row = j / 16 + 1;
        CcmGlyph g;
        const float x0 = float(col * 26), y0 = float(row * 26);
        g.v[0] = x0 / 512;
        g.v[1] = y0 / 512;
        g.v[2] = (x0 + 12) / 512;
        g.v[3] = (y0 + 26) / 512;
        g.s[0] = 0;
        g.s[1] = 8;
        g.s[2] = 9;
        g.s[3] = 0;
        c.glyphs.push_back(g);
    }
    return c;
}

static std::vector<int> SyntheticFontAlpha() {
    std::vector<int> a(512 * 512, 0);
    for (uint32_t j = 0; j < 95; ++j) {
        const uint32_t col = j % 16, row = j / 16 + 1;
        for (uint32_t y = row * 26 + 4; y < row * 26 + 22; ++y)
            for (uint32_t x = col * 26 + 1; x < col * 26 + 7; ++x) a[y * 512 + x] = (x + y) % 3 ? 255 : 90;
    }
    return a;
}

// A BC3 texture with its full mip chain down to 1x1 (the lower levels are blank), as BcLevels requires
static Bytes WithMipChain(Bytes top, uint32_t w, uint32_t h) {
    uint32_t ww = std::max<uint32_t>(1, w / 2), hh = std::max<uint32_t>(1, h / 2);
    for (;;) {
        top.insert(top.end(), size_t(std::max<uint32_t>(1, (ww + 3) / 4)) * std::max<uint32_t>(1, (hh + 3) / 4) * 16, 0);
        if (ww == 1 && hh == 1) break;
        ww = std::max<uint32_t>(1, ww / 2);
        hh = std::max<uint32_t>(1, hh / 2);
    }
    return top;
}

static Bytes FontTexture() { return WithMipChain(EncodeBc3Alpha(SyntheticFontAlpha(), 512, 512, kWhiteBc3Colour), 512, 512); }
static Bytes FontTpf() { return BuildTpf({TestTex{"font_0", 5, 10, 512, 512, FontTexture()}}); }

static void TestFontPatch(const ArabicPack& pack) {
    const Ccm font = SyntheticFont();
    const Bytes ccmIn = CcmWrite(font);
    const Bytes tex = FontTexture();
    const Bytes tpfIn = FontTpf();
    std::string err;

    Ccm back;
    CHECK(CcmParse(ccmIn, back, &err) && back.glyphs.size() == 95 && back.groups.size() == 1,
          "CCM: a synthetic font written by CcmWrite parses back");

    std::set<uint32_t> used;
    for (uint32_t cp = 0x20; cp <= 0x7E; ++cp) used.insert(cp);
    FontResult r;
    const bool fontOk = PatchFont(ccmIn, tpfIn, pack.glyphs, 0, used, true, r, &err);
    if (!fontOk) std::printf("   PatchFont: %s\n", err.c_str());
    CHECK(fontOk, "PatchFont on the synthetic font succeeds");
    CHECK(r.letters == 129 && r.spare <= 129, "129 Arabic forms are added to the font");

    Ccm out;
    CHECK(CcmParse(r.ccm, out, &err), "patched CCM parses");
    size_t present = 0, forms = 0;
    for (const PackGlyph& g : pack.glyphs) {
        if (g.style != 0 || g.isDigit) continue;
        ++forms;
        present += out.Index(g.cp) ? 1 : 0;
    }
    CHECK(forms == 129 && present == forms, "every new glyph code point is in the CCM");

    Tpf tp, tpOut;
    CHECK(TpfParse(tpfIn, tp, &err) && TpfParse(r.tpf, tpOut, &err) && tp.tex.size() == tpOut.tex.size() &&
              tpOut.tex[0].size == tp.tex[0].size,
          "patched TPF parses with the same texture table");
    const size_t top = 128 * 128 * 16;   // level 0 of the 512x512 BC3 page (128x128 blocks)
    const Bytes data0(tex.begin(), tex.begin() + top);
    const Bytes data1(r.tpf.begin() + tpOut.tex[0].off, r.tpf.begin() + tpOut.tex[0].off + top);
    size_t changedBlocks = 0;
    const size_t totalBlocks = top / 16;
    for (size_t b = 0; b < totalBlocks; ++b)
        changedBlocks += std::memcmp(&data0[b * 16], &data1[b * 16], 16) != 0 ? 1 : 0;
    CHECK(changedBlocks > 0 && changedBlocks < totalBlocks / 2, "only some BC3 blocks are re-encoded (dirty blocks)");
    const size_t farBlock = (120 * 128 + 120) * 16;   // texel (480, 480): no glyph or form is placed there
    CHECK(std::memcmp(&data0[farBlock], &data1[farBlock], 16) == 0, "an untouched block is byte-identical");

    // digits are drawn again in their ASCII cells ('0' is cell (0, row 2))
    bool digitChanged = false;
    for (uint32_t y = 2 * 26; y < 3 * 26 && !digitChanged; ++y)
        for (uint32_t x = 0; x < 12 && !digitChanged; ++x) {
            const size_t b = ((y / 4) * 128 + x / 4) * 16;
            digitChanged = std::memcmp(&data0[b], &data1[b], 16) != 0;
        }
    CHECK(digitChanged, "the ASCII digit cells are redrawn as Arabic-Indic digits");

    // a new glyph has ink where the CCM says it is
    const std::vector<int> alphaOut = [&] {
        std::vector<uint8_t> a8;
        Bc3Alpha(data1.data(), top, 512, 512, a8, &err);
        return std::vector<int>(a8.begin(), a8.end());
    }();
    const auto gi = out.Index(pack.glyphs[0].cp);
    bool inked = false;
    if (gi && *gi < out.glyphs.size()) {
        const CcmGlyph& g = out.glyphs[*gi];
        const int x = int(g.v[0] * 512 + 2), y = int(g.v[1] * 512 + 2);
        for (int yy = y; yy < y + 20; ++yy)
            for (int xx = x; xx < x + 8; ++xx) inked = inked || alphaOut[size_t(yy) * 512 + xx] > 128;
    }
    CHECK(inked, "a new form has ink in its cell");

    // malformed inputs are refused, not crashed on
    Bytes shortTex = tpfIn;
    shortTex.resize(shortTex.size() - 100);
    CHECK(!PatchFont(ccmIn, shortTex, pack.glyphs, 0, used, true, r, &err), "PatchFont refuses a truncated TPF");
}

// ---- a synthetic menu.drb with the shapes the patch looks at (the layout drb_rtl.py reads)

static Bytes DrbSection(const char* tag, const Bytes& data, uint32_t count) {
    Bytes out;
    const size_t n = std::strlen(tag);
    for (size_t i = 0; i < 4; ++i) out.push_back(i < n ? uint8_t(tag[n - 1 - i]) : 0);
    detail::PushBE32(out, uint32_t(data.size()));
    detail::PushBE32(out, count);
    out.insert(out.end(), 4, 0);
    out.insert(out.end(), data.begin(), data.end());
    while (out.size() % 16) out.push_back(0);
    return out;
}

static Bytes DrbRecord(int16_t l, int16_t t, int16_t r, int16_t b, uint8_t f16, uint8_t f17, uint32_t cat, uint32_t sid) {
    Bytes rec(0x40, 0);
    PutBe16(rec, 0, uint16_t(l));
    PutBe16(rec, 2, uint16_t(t));
    PutBe16(rec, 4, uint16_t(r));
    PutBe16(rec, 6, uint16_t(b));
    rec[0x16] = f16;
    rec[0x17] = f17;
    PutBeU32(rec, 0x1C, cat);
    PutBeU32(rec, 0x20, sid);
    return rec;
}

static Bytes BuildDrb(uint32_t* literalStr = nullptr) {
    const char16_t* names[] = {u"Text", u"Image", u"HUD\u8868\u793A", u"ABCD", u"EFGH"};
    Bytes str;
    std::vector<uint32_t> off;
    for (const char16_t* s : names) {
        off.push_back(uint32_t(str.size()));
        for (const char16_t* p = s; *p; ++p) {
            str.push_back(uint8_t(*p >> 8));
            str.push_back(uint8_t(*p));
        }
        str.push_back(0);
        str.push_back(0);
    }
    const uint32_t textOff = off[0], imageOff = off[1], hudOff = off[2];
    if (literalStr) *literalStr = hudOff;
    struct Rec {
        uint32_t typeOff;
        Bytes rec;
    };
    std::vector<Rec> recs = {
        {textOff, DrbRecord(10, 10, 200, 30, 0, 1, 5, 0)},        // 0: flip
        {textOff, DrbRecord(10, 40, 200, 60, 0, 1, 76, 1000)},    // 1: KEEP_FMG
        {textOff, DrbRecord(226, 483, 506, 505, 0, 2, 0, 0)},     // 2: keep box 1
        {textOff, DrbRecord(12, 70, 336, 90, 0, 1, 77, 32001)},   // 3: KEEP_ROW label
        {textOff, DrbRecord(12, 70, 336, 90, 0, 1, 77, 32005)},   // 4: flip (other row id)
        {textOff, DrbRecord(0, 0, 10, 10, 1, 1, 9, 9)},           // 5: already right-aligned
        {imageOff, DrbRecord(0, 0, 0, 0, 0, 0, 0, 0)},            // 6: not a Text
        {textOff, DrbRecord(5, 5, 300, 25, 0, 0, 0xFFFFFFFFu, 0)}, // 7: flip; literal "HUD表示" (retarget)
        {textOff, DrbRecord(227, 649, 507, 671, 0, 2, 0, 0)},     // 8: keep box 2
        {textOff, DrbRecord(1, 2, 3, 4, 0, 1, 5, 0)},             // 9: flip
    };
    Bytes shpr, shap;
    for (size_t i = 0; i < recs.size(); ++i) {
        if (i == 7) PutBeU32(recs[i].rec, 0x1C, hudOff);   // the literal's string offset (flag17 0 reads it)
        const uint32_t recOff = uint32_t(shpr.size());
        shpr.insert(shpr.end(), recs[i].rec.begin(), recs[i].rec.end());
        detail::PushBE32(shap, recs[i].typeOff);
        detail::PushBE32(shap, recOff);
    }
    Bytes out(0x10, 0);
    const Bytes sec1 = DrbSection("STR", str, uint32_t(off.size()));
    const Bytes sec2 = DrbSection("SHPR", shpr, uint32_t(recs.size()));
    const Bytes sec3 = DrbSection("SHAP", shap, uint32_t(recs.size()));
    const Bytes sec4 = DrbSection("END", Bytes(), 0);
    for (const Bytes* s : {&sec1, &sec2, &sec3, &sec4}) out.insert(out.end(), s->begin(), s->end());
    return out;
}

static void TestDrbPatch() {
    uint32_t hudOff = 0;
    const Bytes drb = BuildDrb(&hudOff);
    Bytes out;
    size_t flipped = 0;
    std::string err;
    CHECK(PatchMenuDrb(drb, out, flipped, &err), "PatchMenuDrb on the synthetic DRB");
    CHECK(flipped == 4, "four text boxes are right-aligned (0, 4, 7, 9)");
    CHECK(out.size() == drb.size(), "the DRB keeps its size");
    DrbFile f;
    CHECK(DrbParse(out, f, &err) && f.shapes.size() == 10, "the patched DRB still parses (10 shapes)");
    auto flagsOf = [&](size_t i) { return out[f.shapes[i].off + 0x16]; };
    CHECK((flagsOf(0) & 1) && (flagsOf(4) & 1) && (flagsOf(7) & 1) && (flagsOf(9) & 1), "flip flags set on 0, 4, 7, 9");
    CHECK(!(flagsOf(1) & 1) && !(flagsOf(2) & 1) && !(flagsOf(3) & 1) && !(flagsOf(8) & 1),
          "KEEP_FMG, KEEP_ROW and KEEP_BOXES records stay left-aligned");
    CHECK(BeU32(&out[f.shapes[3].off + 0x1C]) == kDrbKeepRowFmg, "KEEP_ROW record keeps FMG 77");
    const size_t o7 = f.shapes[7].off;
    CHECK(out[o7 + 0x17] == 1 && BeU32(&out[o7 + 0x1C]) == 70 && BeU32(&out[o7 + 0x20]) == 6104,
          "the literal \"HUD表示\" is retargeted to (70, 6104)");
    size_t flippedAgain = 99;
    Bytes out2;
    PatchMenuDrb(out, out2, flippedAgain, &err);
    CHECK(flippedAgain == 0 && out2 == out, "a second PatchMenuDrb changes nothing (idempotent)");
    Bytes bad(drb.begin(), drb.begin() + 0x40);
    CHECK(!PatchMenuDrb(bad, out, flipped, &err), "a truncated DRB is refused");
}

// ---- a synthetic menu.tpf with Title, Menu08 (BC3, HUD labels) and Menu14-18 (BC1 banners)

// Menu00 (the L1/R1/L2/R2 and face cells of the start menu): BC3 512x512, a checker of alpha, all mips.
static Bytes XboxMenu00Texture() {
    std::vector<int> a(512 * 512);
    for (size_t i = 0; i < a.size(); ++i) a[i] = (((i % 512) ^ (i / 512)) & 1) ? 255 : 0;
    return WithMipChain(EncodeBc3Alpha(a, 512, 512, kWhiteBc3Colour), 512, 512);
}

static Bytes BuildMenuTpf(bool withMenu00 = false) {
    // Title: any BC1 (the patch overwrites mip 0)
    Bytes title(512 * 1024, 0x55);
    // Menu08: dark box, cream letters in both label cells (79,404) and (102,404), BC3 512x512
    Bytes menu08;
    {
        std::vector<uint8_t> rgba(512 * 512 * 4, 0);
        for (size_t i = 0; i < 512 * 512; ++i) {
            rgba[i * 4] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = 20;
            rgba[i * 4 + 3] = 255;
        }
        for (int x0 : {79, 102})
            for (int y = 404 + 5; y < 404 + 14; ++y)
                for (int x = x0 + 6; x < x0 + 13; ++x) {
                    uint8_t* p = &rgba[(size_t(y) * 512 + x) * 4];
                    p[0] = 226;
                    p[1] = 214;
                    p[2] = 180;
                }
        for (uint32_t by = 0; by < 128; ++by)
            for (uint32_t bx = 0; bx < 128; ++bx) {
                uint8_t px[16][3];
                int al[16];
                for (int i = 0; i < 16; ++i) {
                    const uint8_t* p = &rgba[((by * 4 + size_t(i >> 2)) * 512 + bx * 4 + (i & 3)) * 4];
                    px[i][0] = p[0];
                    px[i][1] = p[1];
                    px[i][2] = p[2];
                    al[i] = p[3];
                }
                uint8_t blk[16];
                EncAlphaBlock(al, blk);
                Bc1EncodeBlock(px, blk + 8);
                menu08.insert(menu08.end(), blk, blk + 16);
            }
    }
    // Menu14-18: 1024x128 BC1, one flat colour in four bars (the English lettering the patch replaces)
    const uint8_t colours[5][3] = {{200, 40, 30}, {220, 200, 40}, {40, 200, 60}, {60, 120, 230}, {180, 60, 200}};
    std::vector<TestTex> texs = {TestTex{"Title", 0, 1, 1024, 1024, title},
                                 TestTex{"Menu08", 5, 1, 512, 512, menu08}};
    const char* bannerNames[5] = {"Menu14", "Menu15", "Menu16", "Menu17", "Menu18"};
    for (int k = 0; k < 5; ++k) {
        std::vector<uint8_t> rgb(1024 * 128 * 3, 0);
        for (int bar = 0; bar < 4; ++bar)
            for (int y = 40; y < 72; ++y)
                for (int x = 120 + bar * 200; x < 270 + bar * 200; ++x)
                    for (int c = 0; c < 3; ++c) rgb[(size_t(y) * 1024 + x) * 3 + c] = colours[k][c];
        Bytes enc(1024 * 128 / 2, 0);
        Bc1EncodeMips(rgb, 1024, 128, 1, enc, nullptr);
        texs.push_back(TestTex{bannerNames[k], 0, 1, 1024, 128, enc});
    }
    Bytes other(32);
    for (size_t i = 0; i < other.size(); ++i) other[i] = uint8_t(i * 7 + 3);
    texs.push_back(TestTex{"Other", 0, 1, 16, 16, other});
    if (withMenu00) texs.push_back(TestTex{"Menu00", 5, 10, 512, 512, XboxMenu00Texture()});
    return BuildTpf(texs);
}

static void TestMenuTpf(const ArabicPack& pack) {
    const Bytes in = BuildMenuTpf();
    Bytes out;
    std::string err;
    CHECK(PatchMenuTpf(pack, in, out, &err), "PatchMenuTpf on the synthetic menu.tpf");
    CHECK(out.size() == in.size(), "menu.tpf keeps its size");
    Tpf a, b;
    TpfParse(in, a, &err);
    TpfParse(out, b, &err);
    size_t t = 0;
    for (; t < a.tex.size(); ++t) {
        const TpfTex& x = a.tex[t];
        if (x.name == "Title") break;
    }
    const TpfTex& title = b.tex[t];
    CHECK(std::memcmp(out.data() + title.off, pack.titleBc1.data(), kTitleBc1Bytes) == 0,
          "Title is the TTL0 logo (BC1 mip 0)");
    bool otherSame = true;
    for (size_t i = 0; i < a.tex.size(); ++i)
        if (a.tex[i].name == "Other")
            otherSame = std::memcmp(&in[a.tex[i].off], &out[b.tex[i].off], a.tex[i].size) == 0;
    CHECK(otherSame, "an unrelated texture is byte-identical");

    // Menu08: only the blocks that touch a label cell change, and the cream letter is drawn
    size_t mi = 0;
    for (size_t i = 0; i < a.tex.size(); ++i)
        if (a.tex[i].name == "Menu08") mi = i;
    std::vector<uint8_t> rgbaIn, rgbaOut;
    Bc3DecodeImage(&in[a.tex[mi].off], a.tex[mi].size, 512, 512, rgbaIn, &err);
    Bc3DecodeImage(&out[b.tex[mi].off], b.tex[mi].size, 512, 512, rgbaOut, &err);
    bool onlyCells = true, letterDrawn = false;
    for (uint32_t y = 0; y < 512; ++y)
        for (uint32_t x = 0; x < 512; ++x) {
            const size_t p = (size_t(y) * 512 + x) * 4;
            if (std::memcmp(&rgbaIn[p], &rgbaOut[p], 4) == 0) continue;
            const uint32_t bx = x / 4 * 4, by = y / 4 * 4;   // the 4x4 block of the changed pixel
            bool touches = false;
            for (int x0 : {79, 102})
                touches = touches || (bx < uint32_t(x0 + 19) && bx + 4 > uint32_t(x0) && by < 423 && by + 4 > 404u);
            onlyCells = onlyCells && touches;
        }
    // Scan the whole 19x19 label cell: a single probe pixel depends on the exact glyph shape (Round 78 Amiri-Bold).
    for (int x0 : {79, 102})
        for (uint32_t y = 404; y < 423; ++y)
            for (uint32_t x = uint32_t(x0); x < uint32_t(x0 + 19); ++x) {
                const size_t p = (size_t(y) * 512 + x) * 4;
                letterDrawn = letterDrawn || (rgbaOut[p] > 150 && rgbaOut[p + 2] > 120);
            }
    CHECK(onlyCells, "Menu08: only the blocks around the two HUD label cells change");
    CHECK(letterDrawn, "Menu08: the Arabic label letters are drawn in the cream colour");

    // Menu14: inside the area the banner is the mask times the English colour (200, 40, 30)
    size_t bi = 0;
    for (size_t i = 0; i < a.tex.size(); ++i)
        if (a.tex[i].name == "Menu14") bi = i;
    std::vector<uint8_t> banner;
    Bc1DecodeImage(&out[b.tex[bi].off], b.tex[bi].size, 1024, 128, banner, &err);
    const PackBanner* pb = FindBanner(pack, "Menu14");
    bool colourOk = pb != nullptr;
    size_t hits = 0, zeros = 0;
    for (uint32_t y = 0; y < 128 && pb; ++y)
        for (uint32_t x = 0; x < 1024; ++x) {
            const uint8_t m = pb->alpha[size_t(y) * 1024 + x];
            const uint8_t* p = &banner[(size_t(y) * 1024 + x) * 3];
            if (m == 255) {
                ++hits;
                colourOk = colourOk && std::abs(p[0] - 200) <= 12 && std::abs(p[1] - 40) <= 12 && std::abs(p[2] - 30) <= 12;
            } else if (m == 0) {
                ++zeros;
                colourOk = colourOk && p[0] <= 12 && p[1] <= 12 && p[2] <= 12;
            }
        }
    CHECK(colourOk && hits > 0 && zeros > 0, "Menu14: full-mask pixels are the English colour, empty ones are black");

    Bytes bad(in.begin(), in.begin() + 0x30);
    CHECK(!PatchMenuTpf(pack, bad, out, &err), "PatchMenuTpf refuses a truncated menu.tpf");
}

// ---- the overlay over a loose folder and over a disc image, and the DCX rules

using Files = std::map<std::string, Bytes>;   // paths relative to PS3_GAME/USRDIR

static std::string ParentOf(const std::string& p) {
    const size_t s = p.rfind('/');
    return s == std::string::npos ? std::string() : p.substr(0, s);
}

// English that matches a pack string: the same tags, the same line count, Latin words
static std::string EnglishFor(const std::u16string& text) {
    const std::u32string vis = ToU32(text);
    std::u32string plain;
    const std::vector<std::u32string> tags = TagsOf(vis, &plain);
    std::string out;
    size_t lines = 1;
    for (char16_t c : text) lines += c == u'\n' ? 1 : 0;
    for (size_t i = 0; i < lines; ++i) {
        if (i) out += "\n";
        if (i == 0)
            for (const std::u32string& t : tags) {
                for (char32_t c : t) out += char(c);
                out += " ";
            }
        out += "Lorem ipsum dolor";
        for (size_t w = 0; w < (i * 7) % 11; ++w) out += " sit amet";
    }
    return out;
}

// The USRDIR of a US disc in miniature: the synthetic fonts and menu, and text archives whose English matches the
// pack's keys. A subset of the pack keeps the test quick: every REWRAP string of two FMGs, every 37th string, and
// the EXTRA string.
static Files BuildUsrdir(const ArabicPack& pack, ArabicPack& subset) {
    subset = pack;
    subset.strings.clear();
    const std::set<std::pair<uint8_t, uint16_t>> rewrapFmgs = {{0, 1}, {1, 16}};
    for (size_t i = 0; i < pack.strings.size(); ++i) {
        const PackString& s = pack.strings[i];
        if (rewrapFmgs.count({s.bnd, s.fmg}) || i % 37 == 0 || (s.flags & kPackFlagExtra)) subset.strings.push_back(s);
    }
    Files f;
    const Bytes ccm = CcmWrite(SyntheticFont());
    const Bytes tpf = FontTpf();
    for (const char* n : {"dsfont24", "talkfont24"}) {
        f[std::string("FONT/NA_ENGLISH/") + n + ".ccm"] = ccm;
        f[std::string("FONT/NA_ENGLISH/") + n + ".tpf"] = tpf;
    }
    for (uint8_t bnd = 0; bnd < 2; ++bnd) {
        std::map<uint16_t, FmgMap> byFmg;
        for (const PackString& s : subset.strings) {
            if (s.bnd != bnd) continue;
            const std::string e = EnglishFor(s.text);
            byFmg[s.fmg][s.id] = std::u16string(e.begin(), e.end());
        }
        for (auto& kv : byFmg) {
            kv.second[9999] = std::nullopt;                  // an empty slot
            kv.second[777] = std::u16string(u"Extra English");   // a string the patch does not touch
        }
        Bnd3 arc;
        std::memcpy(arc.version, "2007\0\0\0\0", 8);
        arc.head4[0] = 0x02;
        arc.head4[1] = 0x01;
        arc.big = true;
        arc.fmt = 0x02;
        arc.align = 16;
        for (const auto& kv : byFmg) {
            Bnd3Entry e;
            e.hasId = true;
            e.id = kv.first;
            e.data = FmgWrite(kv.second);
            arc.entries.push_back(e);
        }
        uint32_t maxFmg = 0;                                 // an FMG the translation does not have
        for (const PackString& s : subset.strings) maxFmg = std::max<uint32_t>(maxFmg, s.fmg);
        Bnd3Entry untouched;
        untouched.hasId = true;
        untouched.id = maxFmg + 1000;
        untouched.data = FmgWrite(FmgMap{{1, std::u16string(u"Plain English")}, {2, std::nullopt}});
        arc.entries.push_back(untouched);
        std::sort(arc.entries.begin(), arc.entries.end(),
                  [](const Bnd3Entry& a, const Bnd3Entry& b) { return a.id < b.id; });
        f[std::string("MSG/NA_ENGLISH/") + (bnd ? "item" : "menu") + ".msgbnd"] = Bnd3Rebuild(arc);
    }
    f["MENU/menu.drb"] = BuildDrb();
    f["MENU/menu.tpf"] = BuildMenuTpf();
    return f;
}

static std::string Last(const std::string& p) {
    const size_t s = p.rfind('/');
    return s == std::string::npos ? p : p.substr(s + 1);
}

// ---- ISO9660 image (plain, one PVD) of a file set, as test_ppu_iso.c lays them out

static void PutLe32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
    p[2] = uint8_t(v >> 16);
    p[3] = uint8_t(v >> 24);
}
static void PutBeN32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24);
    p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);
    p[3] = uint8_t(v);
}

static size_t IsoRecord(uint8_t* p, uint32_t lba, uint32_t size, bool dir, const std::string& name) {
    const size_t nl = name.size();
    const size_t len = 33 + nl + (nl % 2 == 0 ? 1 : 0);
    std::memset(p, 0, len);
    p[0] = uint8_t(len);
    PutLe32(p + 2, lba);
    PutBeN32(p + 6, lba);
    PutLe32(p + 10, size);
    PutBeN32(p + 14, size);
    p[25] = dir ? 2 : 0;
    p[28] = 1;
    p[31] = 1;
    p[32] = uint8_t(nl);
    std::memcpy(p + 33, name.data(), nl);
    return len;
}

static Bytes BuildIso(const Files& files) {
    std::set<std::string> dirs = {std::string()};
    for (const auto& kv : files)
        for (std::string d = ParentOf(kv.first); !d.empty(); d = ParentOf(d)) dirs.insert(d);
    std::map<std::string, uint32_t> dirLba, fileLba;
    uint32_t next = 18;
    for (const std::string& d : dirs) dirLba[d] = next++;
    for (const auto& kv : files) {
        fileLba[kv.first] = next;
        next += uint32_t(std::max<size_t>(1, (kv.second.size() + 2047) / 2048));
    }
    Bytes img(size_t(next) * 2048, 0);
    uint8_t* pvd = img.data() + 16 * 2048;
    pvd[0] = 1;
    std::memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    PutLe32(pvd + 80, next);
    PutBeN32(pvd + 84, next);
    pvd[128] = 0x00;
    pvd[129] = 0x08;   // logical block size 2048 (little-endian)
    IsoRecord(pvd + 156, dirLba[std::string()], 2048, true, std::string(1, '\0'));
    uint8_t* term = img.data() + 17 * 2048;
    term[0] = 255;
    std::memcpy(term + 1, "CD001", 5);
    term[6] = 1;
    for (const std::string& d : dirs) {
        uint8_t* s = img.data() + size_t(dirLba[d]) * 2048;
        size_t off = 0;
        off += IsoRecord(s, dirLba[d], 2048, true, std::string(1, '\0'));
        off += IsoRecord(s + off, dirLba[ParentOf(d)], 2048, true, std::string(1, '\1'));
        for (const std::string& e : dirs)
            if (!e.empty() && ParentOf(e) == d) off += IsoRecord(s + off, dirLba[e], 2048, true, Last(e));
        for (const auto& kv : files)
            if (ParentOf(kv.first) == d)
                off += IsoRecord(s + off, fileLba[kv.first], uint32_t(kv.second.size()), false, Last(kv.first) + ";1");
    }
    for (const auto& kv : files)
        if (!kv.second.empty()) std::memcpy(img.data() + size_t(fileLba[kv.first]) * 2048, kv.second.data(), kv.second.size());
    return img;
}

struct MemImage {
    const Bytes* b;
};

static int64_t MemPread(void* user, uint64_t off, void* dst, size_t len) {
    const Bytes& b = *static_cast<MemImage*>(user)->b;
    if (off >= b.size()) return 0;
    const size_t n = std::min<size_t>(len, b.size() - size_t(off));
    std::memcpy(dst, b.data() + off, n);
    return int64_t(n);
}

static SourceReader MapReader(const Files& f) {
    SourceReader s;
    s.read = [&f](const std::string& rel, Bytes& out) {
        auto it = f.find(rel);
        if (it == f.end()) return false;
        out = it->second;
        return true;
    };
    s.exists = [&f](const std::string& rel) { return f.count(rel) != 0; };
    return s;
}

// ---- loose folders on disk

static void WriteTree(const fs::path& root, const Files& f) {
    for (const auto& kv : f) {
        const fs::path p = root / kv.first;
        fs::create_directories(p.parent_path());
        std::ofstream o(p, std::ios::binary);
        o.write(reinterpret_cast<const char*>(kv.second.data()), std::streamsize(kv.second.size()));
    }
}

static Files ReadTree(const fs::path& root) {
    Files f;
    std::error_code ec;
    if (!fs::exists(root, ec)) return f;
    for (const auto& e : fs::recursive_directory_iterator(root, ec)) {
        if (!e.is_regular_file()) continue;
        const std::string rel = fs::relative(e.path(), root).generic_string();
        std::ifstream i(e.path(), std::ios::binary);
        f[rel] = Bytes(std::istreambuf_iterator<char>(i), std::istreambuf_iterator<char>());
    }
    return f;
}

static SourceReader FolderReader(const fs::path& root) {
    SourceReader s;
    s.read = [root](const std::string& rel, Bytes& out) {
        std::ifstream i(root / rel, std::ios::binary);
        if (!i) return false;
        out.assign(std::istreambuf_iterator<char>(i), std::istreambuf_iterator<char>());
        return true;
    };
    s.exists = [root](const std::string& rel) {
        std::error_code ec;
        return fs::is_regular_file(root / rel, ec);
    };
    return s;
}

static bool RunOverlay(const ArabicPack& pack, const SourceReader& src, Files& out, PatchResult& res, std::string& err) {
    out.clear();
    OverlayWriter w = [&out](const std::string& rel, const Bytes& d) {
        out[rel] = d;
        return true;
    };
    return BuildArabicOverlay(pack, src, w, PatchOptions{}, res, &err);
}

static bool RunOverlayOpts(const ArabicPack& pack, const SourceReader& src, const PatchOptions& opt, Files& out,
                           PatchResult& res, std::string& err) {
    out.clear();
    OverlayWriter w = [&out](const std::string& rel, const Bytes& d) {
        out[rel] = d;
        return true;
    };
    return BuildArabicOverlay(pack, src, w, opt, res, &err);
}

static void TestOverlay(const ArabicPack& pack) {
    ArabicPack subset;
    const Files usr = BuildUsrdir(pack, subset);
    std::string err;

    // detection: EU first, then US, Asia, Japan; nothing when no menu.msgbnd is there
    Files eu, jp, none, asia;
    eu["MSG/UK_ENGLISH/menu.msgbnd"] = Bytes{1};
    eu["MSG/NA_ENGLISH/menu.msgbnd"] = Bytes{1};
    jp["MSG/menu.msgbnd.dcx"] = Bytes{1};
    asia["MSG/ASIA_ENGLISH/menu.msgbnd"] = Bytes{1};
    CHECK(DetectRelease(MapReader(eu)) == ReleaseKind::EU, "DetectRelease: EU wins when every folder is there");
    CHECK(DetectRelease(MapReader(jp)) == ReleaseKind::Japan, "DetectRelease: Japan is MSG/menu.msgbnd(.dcx)");
    CHECK(DetectRelease(MapReader(asia)) == ReleaseKind::Asia, "DetectRelease: Asia");
    CHECK(DetectRelease(MapReader(none)) == ReleaseKind::Unknown, "DetectRelease: unknown without menu.msgbnd");
    Files nothing;
    PatchResult r0;
    CHECK(!RunOverlay(pack, MapReader(none), nothing, r0, err) && nothing.empty(),
          "BuildArabicOverlay refuses a source with no game text");

    // a loose folder: the source is read only, the outputs are written to the other folder
    const fs::path base = fs::temp_directory_path() / "arabic_patcher_round69b";
    std::error_code ec;
    fs::remove_all(base, ec);
    const fs::path src = base / "in", dst = base / "out";
    WriteTree(src, usr);
    OverlayWriter toDisk = [&dst](const std::string& rel, const Bytes& d) {
        const fs::path p = dst / rel;
        fs::create_directories(p.parent_path());
        std::ofstream o(p, std::ios::binary);
        o.write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
        return bool(o);
    };
    PatchResult res;
    const bool ok = BuildArabicOverlay(subset, FolderReader(src), toDisk, PatchOptions{}, res, &err);
    CHECK(ok, "BuildArabicOverlay over a loose folder succeeds");
    CHECK(res.release == ReleaseKind::US, "the folder is the USA release");
    CHECK(ReadTree(src) == usr, "the source folder is not modified");
    const Files looseOut = ReadTree(dst);
    CHECK(looseOut.count("FONT/NA_ENGLISH/dsfont24.ccm") && looseOut.count("FONT/NA_ENGLISH/talkfont24.tpf") &&
              looseOut.count("MSG/NA_ENGLISH/menu.msgbnd") && looseOut.count("MSG/NA_ENGLISH/item.msgbnd") &&
              looseOut.count("MENU/menu.drb") && looseOut.count("MENU/menu.tpf"),
          "the overlay writes both fonts, both text archives, menu.drb and menu.tpf");
    size_t wantMenu = 0, wantItem = 0;
    for (const PackString& s : subset.strings) {
        if (s.flags & kPackFlagExtra) continue;
        (s.bnd ? wantItem : wantMenu) += 1;
    }
    CHECK(res.strChanged[0] + res.strKept[0] + res.strSkipped[0] == wantMenu,
          "menu: every string is changed, kept or skipped exactly once");
    CHECK(res.strChanged[1] + res.strKept[1] + res.strSkipped[1] == wantItem,
          "item: every string is changed, kept or skipped exactly once");
    CHECK(res.strChanged[0] > 0 && res.strChanged[1] > 0, "some strings are changed in both archives");
    CHECK(res.drbFlipped == 4 && res.fontLetters[0] == 129 && res.fontLetters[1] == 129,
          "menu.drb flips four boxes; both fonts get the 129 forms");

    // a non-REWRAP string reads back exactly as the pack has it
    size_t exact = 0;
    {
        Bnd3 arc;
        Bnd3Parse(looseOut.at("MSG/NA_ENGLISH/menu.msgbnd"), arc, &err);
        for (const PackString& s : subset.strings) {
            if (s.bnd != 0 || (s.flags & (kPackFlagRewrap | kPackFlagExtra))) continue;
            for (const auto& e : arc.entries) {
                FmgMap m;
                if (!e.hasId || e.id != s.fmg || !FmgRead(e.data, m, &err)) continue;
                auto it = m.find(s.id);
                exact += it != m.end() && it->second && *it->second == s.text ? 1 : 0;
            }
        }
    }
    CHECK(exact > 0, "menu strings in the output equal the pack's text where they were changed");

    // the untouched FMG keeps its bytes, the EXTRA string is set, Title is the TTL0 logo
    {
        Bnd3 arc;
        Bnd3Parse(looseOut.at("MSG/NA_ENGLISH/menu.msgbnd"), arc, &err);
        bool extraSet = false, untouchedSame = true;
        for (const auto& e : arc.entries) {
            if (e.hasId && e.id == 70) {
                FmgMap m;
                FmgRead(e.data, m, &err);
                extraSet = m.count(6104) && m.at(6104) && !m.at(6104)->empty();
            }
            if (e.hasId && e.id > 1000) untouchedSame = e.data == FmgWrite(FmgMap{{1, std::u16string(u"Plain English")}, {2, std::nullopt}});
        }
        CHECK(extraSet, "the EXTRA string menu/70/6104 is set");
        CHECK(untouchedSame, "an FMG the translation does not have keeps its bytes");
    }
    {
        Tpf t;
        TpfParse(looseOut.at("MENU/menu.tpf"), t, &err);
        size_t ti = 0;
        FindTex(t, "Title", ti);
        const Bytes& tf = looseOut.at("MENU/menu.tpf");
        CHECK(std::memcmp(&tf[t.tex[ti].off], pack.titleBc1.data(), kTitleBc1Bytes) == 0, "Title in the output is the TTL0 logo");
    }

    // the same source as a disc image (ppu_iso.h): the same outputs
    Files isoFiles;
    for (const auto& kv : usr) isoFiles["PS3_GAME/USRDIR/" + kv.first] = kv.second;
    isoFiles["PS3_GAME/USRDIR/EBOOT.BIN"] = Bytes{0x7F, 'E', 'L', 'F', 0, 0, 0, 0};
    const Bytes img = BuildIso(isoFiles);
    MemImage mi{&img};
    ppu_iso iso;
    std::memset(&iso, 0, sizeof iso);
    const int st = ppu_iso_open_stream(&iso, MemPread, &mi, img.size(), nullptr);
    CHECK(st == PPU_ISO_OK, "the synthetic disc image opens");
    Files isoOut;
    PatchResult isoRes;
    CHECK(RunOverlay(subset, MakeIsoSourceReader(&iso), isoOut, isoRes, err) && isoRes.release == ReleaseKind::US &&
              isoOut == looseOut,
          "BuildArabicOverlay over the disc image gives the same files as the folder");
    ppu_iso_close(&iso);

    // a source that has only .dcx files: the outputs get a .dcx too, and it decompresses to the plain output
    Files dcxUsr = usr;
    Bytes z;
    std::string dcxErr;
    CHECK(DcxCompress(usr.at("MSG/NA_ENGLISH/item.msgbnd"), EdgeInfo(), z, &dcxErr), "DCX: compress the item archive");
    dcxUsr.erase("MSG/NA_ENGLISH/item.msgbnd");
    dcxUsr["MSG/NA_ENGLISH/item.msgbnd.dcx"] = z;
    Files dcxOut;
    PatchResult dcxRes;
    CHECK(RunOverlay(subset, MapReader(dcxUsr), dcxOut, dcxRes, err), "BuildArabicOverlay reads a .dcx-only source");
    CHECK(dcxOut.count("MSG/NA_ENGLISH/item.msgbnd") && dcxOut.count("MSG/NA_ENGLISH/item.msgbnd.dcx"),
          "a .dcx in the source gives a .dcx in the output, and a plain file too");
    Bytes back;
    DcxInfo bi;
    CHECK(DcxDecompress(dcxOut.at("MSG/NA_ENGLISH/item.msgbnd.dcx"), back, bi, &err) &&
              back == dcxOut.at("MSG/NA_ENGLISH/item.msgbnd"),
          "the output .dcx decompresses to the plain output");
    CHECK(dcxOut.at("MSG/NA_ENGLISH/item.msgbnd") == looseOut.at("MSG/NA_ENGLISH/item.msgbnd"),
          "the .dcx source gives the same archive as the plain source");
    fs::remove_all(base, ec);
}

// ---- fuzzing: mutated and truncated inputs must not crash or read out of bounds

static Bytes Mutate(const Bytes& src, int it) {
    Bytes m = src;
    if (it % 4 == 0) {
        m.resize(Rnd() % (m.size() + 1));
    } else {
        for (int k = 0; k < 1 + int(Rnd() % 6); ++k)
            if (!m.empty()) m[Rnd() % m.size()] = uint8_t(Rnd());
    }
    return m;
}

static void TestFuzzRound69b(const ArabicPack& pack) {
    std::string err;
    const Bytes ccm = CcmWrite(SyntheticFont());
    const Bytes tpf = FontTpf();
    const Bytes drb = BuildDrb();
    const Bytes menu = BuildMenuTpf();
    for (int it = 0; it < 600; ++it) {
        Ccm c;
        CcmParse(Mutate(ccm, it), c, &err);
        Tpf t;
        TpfParse(Mutate(tpf, it), t, &err);
        Bytes out;
        size_t flipped = 0;
        PatchMenuDrb(Mutate(drb, it), out, flipped, &err);
        DrbFile f;
        DrbParse(Mutate(drb, it), f, &err);
    }
    CHECK(true, "CCM, TPF and DRB: mutated and truncated inputs never crash or read out of bounds");
    for (int it = 0; it < 160; ++it) {
        Bytes out;
        PatchMenuTpf(pack, Mutate(menu, it), out, &err);
    }
    CHECK(true, "menu.tpf: mutated and truncated textures never crash or read out of bounds");
}

static void TestSections(const ArabicPack& pack) {
    CHECK(pack.hud.size() == 2 && pack.hud[0].x0 == 79 && pack.hud[0].y0 == 404 && pack.hud[1].x0 == 102,
          "HUD0: the two 19x19 Menu08 label masks at (79,404) and (102,404)");
    static const char* const kNames[5] = {"Menu14", "Menu15", "Menu16", "Menu17", "Menu18"};
    bool names = pack.banners.size() == 5;
    for (size_t i = 0; names && i < 5; ++i) names = pack.banners[i].name == kNames[i] && pack.banners[i].w == 1024 && pack.banners[i].h == 128;
    CHECK(names, "BAN0: the five 1024x128 banners Menu14 to Menu18");
    CHECK(!pack.bidi.empty(), "BIDI: the bidi classes are in the pack");
}

// ---- shaping: arshape.py output for 60 non-REWRAP strings of ar_text.json (STR0 holds exactly these shapes)

struct GoldenPair {
    int bnd;
    int fmg;
    const char16_t* logical;
    const char16_t* visual;
};

static const GoldenPair kGolden[] = {
    {1, 21, u"\u0627\u0644\u0646\u0648\u0639: \u0642\u0648\u0633", u"\uFEB1\uFEEE\uFED7 :\uFEC9\uFEEE\uFEE8\uFEDF\uFE8D"},
    {0, 77, u"\u0644\u0627 \u062A\u0648\u062C\u062F \u0628\u064A\u0627\u0646\u0627\u062A \u0645\u0644\u0641 \u0634\u062E\u0635\u064A.", u".\uFEF2\uFEBC\uFEA8\uFEB7 \uFED2\uFEE0\uFEE3 \uFE95\uFE8E\uFEE7\uFE8E\uFEF4\uFE91 \uFEAA\uFE9F\uFEEE\uFE97 \uFEFB"},
    {0, 80, u"\u0636\u0628\u0637 \u0643\u0644 \u0625\u0639\u062F\u0627\u062F \u0639\u0644\u0649 \u062D\u062F\u0629.", u".\uFE93\uFEAA\uFEA3 \uFEF0\uFEE0\uFECB \uFEA9\uFE8D\uFEAA\uFECB\uFE87 \uFEDE\uFEDB \uFEC2\uFE92\uFEBF"},
    {0, 2, u"\u0643\u0645\u064A\u0646", u"\uFEE6\uFEF4\uFEE4\uFEDB"},
    {0, 77, u"\u0639\u0631\u0636 \u0627\u0644\u0648\u062C\u0646\u062A\u064A\u0646", u"\uFEE6\uFEF4\uFE98\uFEE8\uFE9F\uFEEE\uFEDF\uFE8D \uFEBD\uFEAE\uFECB"},
    {1, 21, u"\u0627\u0644\u0646\u0648\u0639: \u0641\u0623\u0633 \u0643\u0628\u064A\u0631\u0629", u"\uFE93\uFEAE\uFEF4\uFE92\uFEDB \uFEB1\uFE84\uFED3 :\uFEC9\uFEEE\uFEE8\uFEDF\uFE8D"},
    {1, 11, u"\u0645\u0639\u0648\u0644 \u062D\u0631\u0628+3", u"+3\uFE8F\uFEAE\uFEA3 \uFEDD\uFEEE\uFECC\uFEE3"},
    {1, 11, u"\u0641\u0623\u0633 \u0639\u0638\u064A\u0645\u0629 \u0645\u062A\u0642\u0646\u0629+2", u"+2\uFE94\uFEE8\uFED8\uFE98\uFEE3 \uFE94\uFEE4\uFEF4\uFEC8\uFECB \uFEB1\uFE84\uFED3"},
    {1, 21, u"\u0627\u0644\u0646\u0648\u0639: \u0633\u064A\u0641 \u0643\u0628\u064A\u0631", u"\uFEAE\uFEF4\uFE92\uFEDB \uFED2\uFEF4\uFEB3 :\uFEC9\uFEEE\uFEE8\uFEDF\uFE8D"},
    {1, 11, u"\u062A\u0631\u0633 \u0635\u063A\u064A\u0631 \u0635\u0627\u062F+5", u"+5\uFEA9\uFE8E\uFEBB \uFEAE\uFEF4\uFED0\uFEBB \uFEB1\uFEAE\uFE97"},
    {1, 18, u"\u062A\u0644\u0645\u064A\u0630 \u0641\u0631\u064A\u0643", u"\uFEDA\uFEF3\uFEAE\uFED3 \uFEAC\uFEF4\uFEE4\uFEE0\uFE97"},
    {1, 11, u"\u062A\u0631\u0633 \u0627\u0644\u0641\u0627\u0631\u0633+5", u"+5\uFEB1\uFEAD\uFE8E\uFED4\uFEDF\uFE8D \uFEB1\uFEAE\uFE97"},
    {1, 21, u"\u0627\u0644\u0646\u0648\u0639: \u0633\u064A\u0641 \u0645\u0639\u0642\u0648\u0641", u"\uFED1\uFEEE\uFED8\uFECC\uFEE3 \uFED2\uFEF4\uFEB3 :\uFEC9\uFEEE\uFEE8\uFEDF\uFE8D"},
    {1, 12, u"\u0642\u0646\u0627\u0639 \u0627\u0644\u0642\u0627\u062A\u0644 \u0627\u0644\u0645\u0623\u062C\u0648\u0631", u"\uFEAD\uFEEE\uFE9F\uFE84\uFEE4\uFEDF\uFE8D \uFEDE\uFE97\uFE8E\uFED8\uFEDF\uFE8D \uFEC9\uFE8E\uFEE8\uFED7"},
    {1, 21, u"\u0627\u0644\u0646\u0648\u0639: \u0633\u064A\u0641 \u0645\u0633\u062A\u0642\u064A\u0645", u"\uFEE2\uFEF4\uFED8\uFE98\uFEB4\uFEE3 \uFED2\uFEF4\uFEB3 :\uFEC9\uFEEE\uFEE8\uFEDF\uFE8D"},
    {1, 11, u"\u0641\u0623\u0633 \u062D\u0631\u0628+7", u"+7\uFE8F\uFEAE\uFEA3 \uFEB1\uFE84\uFED3"},
    {1, 21, u"\u0627\u0644\u0646\u0648\u0639: \u0633\u064A\u0641 \u0631\u0641\u064A\u0639", u"\uFECA\uFEF4\uFED3\uFEAD \uFED2\uFEF4\uFEB3 :\uFEC9\uFEEE\uFEE8\uFEDF\uFE8D"},
    {1, 21, u"\u0627\u0644\u0646\u0648\u0639: \u0633\u064A\u0641 \u0645\u0633\u062A\u0642\u064A\u0645", u"\uFEE2\uFEF4\uFED8\uFE98\uFEB4\uFEE3 \uFED2\uFEF4\uFEB3 :\uFEC9\uFEEE\uFEE8\uFEDF\uFE8D"},
    {1, 12, u"\u062B\u064A\u0627\u0628 \u0627\u0644\u0634\u0627\u0645\u0627\u0646", u"\uFEE5\uFE8E\uFEE3\uFE8E\uFEB8\uFEDF\uFE8D \uFE8F\uFE8E\uFEF4\uFE9B"},
    {0, 2, u"\u062D\u0631\u0628 \u0627\u0633\u062A\u0646\u0632\u0627\u0641", u"\uFED1\uFE8D\uFEB0\uFEE8\uFE98\uFEB3\uFE8D \uFE8F\uFEAE\uFEA3"},
    {1, 11, u"\u0642\u0648\u0633 \u0627\u0644\u062D\u0645\u0645", u"\uFEE2\uFEE4\uFEA4\uFEDF\uFE8D \uFEB1\uFEEE\uFED7"},
    {1, 11, u"\u0642\u0628\u0636\u0627\u062A \u062D\u062F\u064A\u062F\u064A\u0629 \u0642\u0645\u0631\u064A\u0629+3", u"+3\uFE94\uFEF3\uFEAE\uFEE4\uFED7 \uFE94\uFEF3\uFEAA\uFEF3\uFEAA\uFEA3 \uFE95\uFE8E\uFEC0\uFE92\uFED7"},
    {0, 77, u"\u0644\u0644\u0623\u0639\u0644\u0649", u"\uFEF0\uFEE0\uFECB\uFEF8\uFEDF"},
    {1, 11, u"\u062A\u0631\u0633 \u0635\u063A\u064A\u0631 \u0635\u0627\u062F+4", u"+4\uFEA9\uFE8E\uFEBB \uFEAE\uFEF4\uFED0\uFEBB \uFEB1\uFEAE\uFE97"},
    {1, 11, u"\u0633\u064A\u0641 \u0625\u064A\u0628\u064A\u0647+2", u"+2\uFEEA\uFEF4\uFE92\uFEF3\uFE87 \uFED2\uFEF4\uFEB3"},
    {0, 2, u"\u062A\u0631\u0633", u"\uFEB1\uFEAE\uFE97"},
    {0, 2, u"\u0623\u0648\u062C\u064A\u062A \u0627\u0644\u0647\u062F\u0627\u064A\u0629", u"\uFE94\uFEF3\uFE8D\uFEAA\uFEEC\uFEDF\uFE8D \uFE96\uFEF4\uFE9F\uFEED\uFE83"},
    {0, 2, u"\u0633\u0644\u0645 \u0647\u0627\u0628\u0637", u"\uFEC2\uFE91\uFE8E\uFEEB \uFEE2\uFEE0\uFEB3"},
    {1, 11, u"\u0641\u0627\u0644\u0634\u0646 \u0647\u0644\u0627\u0644\u064A+5", u"+5\uFEF2\uFEDF\uFEFC\uFEEB \uFEE6\uFEB8\uFEDF\uFE8E\uFED3"},
    {1, 10, u"\u0634\u0638\u064A\u0629 \u062D\u062C\u0631 \u0627\u0644\u062A\u0646\u064A\u0646", u"\uFEE6\uFEF4\uFEE8\uFE98\uFEDF\uFE8D \uFEAE\uFEA0\uFEA3 \uFE94\uFEF4\uFEC8\uFEB7"},
    {1, 21, u"\u0627\u0644\u0646\u0648\u0639: \u062A\u0631\u0633", u"\uFEB1\uFEAE\uFE97 :\uFEC9\uFEEE\uFEE8\uFEDF\uFE8D"},
    {1, 21, u"\u0627\u0644\u0646\u0648\u0639: \u0623\u062F\u0627\u0629 \u0633\u062D\u0631", u"\uFEAE\uFEA4\uFEB3 \uFE93\uFE8D\uFEA9\uFE83 :\uFEC9\uFEEE\uFEE8\uFEDF\uFE8D"},
    {1, 28, u"\u064A\u0634\u0641\u064A \u0645\u0646 \u0627\u0644\u0633\u0645", u"\uFEE2\uFEB4\uFEDF\uFE8D \uFEE6\uFEE3 \uFEF2\uFED4\uFEB8\uFEF3"},
    {1, 21, u"\u0627\u0644\u0646\u0648\u0639: \u0633\u064A\u0641 \u0631\u0641\u064A\u0639", u"\uFECA\uFEF4\uFED3\uFEAD \uFED2\uFEF4\uFEB3 :\uFEC9\uFEEE\uFEE8\uFEDF\uFE8D"},
    {1, 10, u"\u0631\u0648\u062D \u0628\u0637\u0644 \u0630\u0627\u0626\u0639 \u0627\u0644\u0635\u064A\u062A", u"\uFE96\uFEF4\uFEBC\uFEDF\uFE8D \uFECA\uFE8B\uFE8D\uFEAB \uFEDE\uFEC4\uFE91 \uFEA1\uFEED\uFEAD"},
    {0, 80, u"\u0627\u0636\u0628\u0637 \u0639\u0638\u0645 \u0627\u0644\u062D\u0627\u062C\u0628 \u0648\u0627\u0644\u062D\u0627\u062C\u0628\u064A\u0646.", u".\uFEE6\uFEF4\uFE92\uFE9F\uFE8E\uFEA4\uFEDF\uFE8D\uFEED \uFE90\uFE9F\uFE8E\uFEA4\uFEDF\uFE8D \uFEE2\uFEC8\uFECB \uFEC2\uFE92\uFEBF\uFE8D"},
    {0, 80, u"\u0627\u062E\u062A\u0631 \u0627\u0644\u0645\u0639\u0644\u0648\u0645\u0627\u062A \u0627\u0644\u062A\u064A \u062A\u0648\u062F \u0645\u0631\u0627\u062C\u0639\u062A\u0647\u0627.", u".\uFE8E\uFEEC\uFE98\uFECC\uFE9F\uFE8D\uFEAE\uFEE3 \uFEA9\uFEEE\uFE97 \uFEF2\uFE98\uFEDF\uFE8D \uFE95\uFE8E\uFEE3\uFEEE\uFEE0\uFECC\uFEE4\uFEDF\uFE8D \uFEAE\uFE98\uFEA7\uFE8D"},
    {1, 11, u"\u0645\u062D\u0641\u0632 \u0641\u0636\u064A \u0633\u0627\u062D\u0642+3", u"+3\uFED6\uFEA3\uFE8E\uFEB3 \uFEF2\uFEC0\uFED3 \uFEB0\uFED4\uFEA4\uFEE3"},
    {1, 21, u"\u0627\u0644\u0646\u0648\u0639: \u0645\u0637\u0631\u0642\u0629", u"\uFE94\uFED7\uFEAE\uFEC4\uFEE3 :\uFEC9\uFEEE\uFEE8\uFEDF\uFE8D"},
    {0, 77, u"\u0639\u0631\u064A\u0636", u"\uFEBE\uFEF3\uFEAE\uFECB"},
    {1, 11, u"\u0643\u0644\u0627\u064A\u0645\u0648\u0631 \u0633\u0627\u062D\u0642+4", u"+4\uFED6\uFEA3\uFE8E\uFEB3 \uFEAD\uFEEE\uFEE4\uFEF3\uFEFC\uFEDB"},
    {1, 28, u"\u0633\u062A\u0627\u0631 \u0645\u0646 \u0627\u0644\u0645\u0627\u0621 \u064A\u0631\u0641\u0639 \u0645\u0642\u0627\u0648\u0645\u0629 \u0627\u0644\u0646\u0627\u0631", u"\uFEAD\uFE8E\uFEE8\uFEDF\uFE8D \uFE94\uFEE3\uFEED\uFE8E\uFED8\uFEE3 \uFECA\uFED3\uFEAE\uFEF3 \uFE80\uFE8E\uFEE4\uFEDF\uFE8D \uFEE6\uFEE3 \uFEAD\uFE8E\uFE98\uFEB3"},
    {1, 21, u"\u0627\u0644\u0646\u0648\u0639: \u0641\u0623\u0633 \u0643\u0628\u064A\u0631\u0629", u"\uFE93\uFEAE\uFEF4\uFE92\uFEDB \uFEB1\uFE84\uFED3 :\uFEC9\uFEEE\uFEE8\uFEDF\uFE8D"},
    {1, 11, u"\u0645\u0646\u062C\u0644 \u062D\u0631\u0628\u064A+10", u"+10\uFEF2\uFE91\uFEAE\uFEA3 \uFEDE\uFEA0\uFEE8\uFEE3"},
    {0, 77, u"\u0627\u0644\u0634\u0631\u0642", u"\uFED5\uFEAE\uFEB8\uFEDF\uFE8D"},
    {0, 77, u"\u0644\u0644\u0623\u0639\u0644\u0649", u"\uFEF0\uFEE0\uFECB\uFEF8\uFEDF"},
    {0, 80, u"\u0627\u062E\u062A\u0631 \u063A\u0631\u0636\u0627.", u".\uFE8E\uFEBF\uFEAE\uFECF \uFEAE\uFE98\uFEA7\uFE8D"},
    {1, 11, u"\u062E\u0646\u062C\u0631 \u0642\u0627\u062A\u0644+1", u"+1\uFEDE\uFE97\uFE8E\uFED7 \uFEAE\uFEA0\uFEE8\uFEA7"},
    {0, 76, u"\u062A\u0642\u0644\u064A\u0644 \u0646\u0627\u0631\u064A \u2500", u"\u2500 \uFEF1\uFEAD\uFE8E\uFEE7 \uFEDE\uFEF4\uFEE0\uFED8\uFE97"},
    {0, 2, u"\u0645\u0645\u0631 \u0636\u064A\u0642", u"\uFED6\uFEF4\uFEBF \uFEAE\uFEE4\uFEE3"},
    {1, 11, u"\u0641\u0644\u0627\u0645\u0628\u064A\u0631\u062C", u"\uFE9D\uFEAE\uFEF4\uFE92\uFEE3\uFEFC\uFED3"},
    {1, 11, u"\u0633\u064A\u0641 \u0639\u0631\u064A\u0636 \u0642\u0645\u0631\u064A+2", u"+2\uFEF1\uFEAE\uFEE4\uFED7 \uFEBE\uFEF3\uFEAE\uFECB \uFED2\uFEF4\uFEB3"},
    {1, 11, u"\u0633\u064A\u0641 \u0641\u0627\u0631\u0633 \u0633\u0627\u062D\u0642+3", u"+3\uFED6\uFEA3\uFE8E\uFEB3 \uFEB1\uFEAD\uFE8E\uFED3 \uFED2\uFEF4\uFEB3"},
    {0, 2, u"\u0627\u0644\u0635\u062D\u0629 \u0627\u0644\u0645\u062A\u0628\u0642\u064A\u0629", u"\uFE94\uFEF4\uFED8\uFE92\uFE98\uFEE4\uFEDF\uFE8D \uFE94\uFEA4\uFEBC\uFEDF\uFE8D"},
    {1, 20, u"\u062A\u0633\u062A\u0639\u064A\u062F \u0628\u0639\u0636\u0627 \u0645\u0646 \u0646\u0642\u0627\u0637 \u0635\u062D\u0629 \u0627\u0644\u0645\u0633\u062A\u062E\u062F\u0645", u"\uFEE1\uFEAA\uFEA8\uFE98\uFEB4\uFEE4\uFEDF\uFE8D \uFE94\uFEA4\uFEBB \uFEC1\uFE8E\uFED8\uFEE7 \uFEE6\uFEE3 \uFE8E\uFEC0\uFECC\uFE91 \uFEAA\uFEF4\uFECC\uFE98\uFEB4\uFE97"},
    {1, 21, u"\u0627\u0644\u0646\u0648\u0639: \u0645\u0637\u0631\u0642\u0629", u"\uFE94\uFED7\uFEAE\uFEC4\uFEE3 :\uFEC9\uFEEE\uFEE8\uFEDF\uFE8D"},
    {0, 79, u"<?selectLR?>:\u0627\u062E\u062A\u064A\u0627\u0631 <?conclusion?>:\u062A\u0646\u0641\u064A\u0630 <?cancel?>:\u0625\u063A\u0644\u0627\u0642", u"\uFED5\uFEFC\uFECF\uFE87:<?cancel?> \uFEAC\uFEF4\uFED4\uFEE8\uFE97:<?conclusion?> \uFEAD\uFE8E\uFEF4\uFE98\uFEA7\uFE8D:<?selectLR?>"},
    {1, 21, u"\u0627\u0644\u0646\u0648\u0639: \u062A\u0631\u0633", u"\uFEB1\uFEAE\uFE97 :\uFEC9\uFEEE\uFEE8\uFEDF\uFE8D"},
    {1, 11, u"\u0641\u0623\u0633 \u0639\u0638\u064A\u0645\u0629 \u0645\u062A\u0642\u0646\u0629+5", u"+5\uFE94\uFEE8\uFED8\uFE98\uFEE3 \uFE94\uFEE4\uFEF4\uFEC8\uFECB \uFEB1\uFE84\uFED3"},
    {1, 21, u"\u0627\u0644\u0646\u0648\u0639: \u0645\u0637\u0631\u0642\u0629 \u0643\u0628\u064A\u0631\u0629", u"\uFE93\uFEAE\uFEF4\uFE92\uFEDB \uFE94\uFED7\uFEAE\uFEC4\uFEE3 :\uFEC9\uFEEE\uFEE8\uFEDF\uFE8D"},
};

static void TestShaping(const ArabicPack& pack) {
    size_t bad = 0;
    for (const GoldenPair& g : kGolden) {
        const std::u32string logical = ToU32(std::u16string(g.logical));
        const std::u16string got = ToU16(ToGameText(logical, nullptr, 0, pack.bidi));
        if (got != std::u16string(g.visual)) ++bad;
    }
    CHECK(bad == 0, "ShapeArabic / VisualArabic: 60 arshape.py golden strings match exactly (0 mismatches)");
    // arshape.shape(u"\u0627\u0644\u0644\u0627\u0645") = FE8D FEDF FEFC FEE1 (alef, lam, lam-alef ligature, meem)
    const std::u32string joined = ShapeArabic(ToU32(std::u16string(u"\u0627\u0644\u0644\u0627\u0645")));
    CHECK(joined == U"\uFE8D\uFEDF\uFEFC\uFEE1", "ShapeArabic joins letters and forms lam-alef as arshape.py does");
}

static void TestWrap(const ArabicPack& pack) {
    // every piece fits the width (a character is 10 px here); the text is broken, not dropped
    const WidthFn width = [](const U32& s) { return int(s.size()) * 10; };
    const U32 text = ToU32(std::u16string(kGolden[7].logical));
    const std::vector<U32> lines = WrapArabicToWidth(text, width, 120, pack.bidi);
    bool fits = true;
    size_t chars = 0;
    for (const U32& l : lines) {
        fits = fits && width(l) <= 120;
        chars += l.size();
    }
    CHECK(lines.size() >= 2 && fits, "WrapArabicToWidth: every piece is within the maximum width");
    CHECK(chars >= text.size() / 2, "WrapArabicToWidth: the text is kept (no line is dropped)");
}

// ---- Xbox pad button sprites (XBX0): the section, the BC3 cell painter and the two overlay modes

static Bytes XboxFontTpf() { return BuildTpf({TestTex{"DSFont24_1000", 5, 10, 512, 512, FontTexture()}}); }

// The source of a US disc whose dsfont24 and menu.tpf carry the Xbox atlases' textures by their game names.
static Files BuildXboxUsrdir(const ArabicPack& pack, ArabicPack& subset) {
    Files f = BuildUsrdir(pack, subset);
    f["FONT/NA_ENGLISH/dsfont24.tpf"] = XboxFontTpf();
    f["MENU/menu.tpf"] = BuildMenuTpf(true);
    return f;
}

// Blocks whose pixels are more than 8 px (Chebyshev) from every cell, scaled to each mip level, must keep their
// bytes. Returns how many such blocks differ between a and b; checked counts the far blocks compared.
static size_t FarBlockMismatches(const Bytes& a, const Bytes& b, uint32_t w, uint32_t h, uint32_t mips,
                                 const PackXboxAtlas& at, size_t& checked) {
    std::vector<BcLevel> lv;
    size_t o = 0;
    uint32_t lw = w, lh = h;
    for (uint32_t k = 0; k < mips && k < 16; ++k) {
        const size_t n = std::max<size_t>(1, (lw + 3) / 4) * std::max<size_t>(1, (lh + 3) / 4) * 16;
        if (o + n > a.size()) return size_t(-1);
        lv.push_back(BcLevel{lw, lh, uint32_t(o), uint32_t(n)});
        o += n;
        if (lw == 1 && lh == 1) break;
        lw = std::max<uint32_t>(1, lw / 2);
        lh = std::max<uint32_t>(1, lh / 2);
    }
    if (a.size() != b.size() || o != a.size()) return size_t(-1);
    size_t bad = 0;
    for (size_t k = 0; k < lv.size(); ++k) {
        const BcLevel& L = lv[k];
        const int sc = 1 << k;
        const size_t bw = std::max<uint32_t>(1, (L.w + 3) / 4), bh = std::max<uint32_t>(1, (L.h + 3) / 4);
        for (size_t by = 0; by < bh; ++by)
            for (size_t bx = 0; bx < bw; ++bx) {
                const int px0 = int(bx * 4), py0 = int(by * 4), px1 = px0 + 4, py1 = py0 + 4;
                bool far = true;
                for (const PackXboxCell& c : at.cells) {
                    const int cx0 = c.x0 / sc, cy0 = c.y0 / sc, cx1 = (c.x1 + sc - 1) / sc, cy1 = (c.y1 + sc - 1) / sc;
                    const int dx = std::max(0, std::max(cx0 - px1, px0 - cx1));
                    const int dy = std::max(0, std::max(cy0 - py1, py0 - cy1));
                    if (std::max(dx, dy) <= 8) far = false;
                }
                if (!far) continue;
                ++checked;
                const size_t off = L.off + (by * bw + bx) * 16;
                if (std::memcmp(&a[off], &b[off], 16) != 0) ++bad;
            }
    }
    return bad;
}

// Mean alpha error of the decoded level 0 against a cell's sprite (BC3 is lossy; the sprites are mostly 0 / 255).
static double MeanAlphaError(const std::vector<uint8_t>& dec, uint32_t w, const PackXboxCell& c) {
    const uint32_t cw = c.x1 - c.x0;
    double sum = 0;
    size_t n = 0;
    for (uint32_t y = c.y0; y < c.y1; ++y)
        for (uint32_t x = c.x0; x < c.x1; ++x, ++n) {
            const int got = dec[(size_t(y) * w + x) * 4 + 3];
            const int want = c.rgba[(size_t(y - c.y0) * cw + (x - c.x0)) * 4 + 3];
            sum += std::abs(got - want);
        }
    return n ? sum / double(n) : 1e9;
}

static Bytes TexOf(const Bytes& tpf, const char* name, TpfTex& tx) {
    Tpf t;
    std::string e;
    size_t i = 0;
    if (!TpfParse(tpf, t, &e) || !FindTex(t, name, i)) return Bytes();
    tx = t.tex[i];
    return Bytes(tpf.begin() + long(tx.off), tpf.begin() + long(tx.off + tx.size));
}

static void TestXboxSection(const ArabicPack& pack) {
    CHECK(pack.xbox.size() == 3, "XBX0: three atlases (DSFont24_1000, Menu00, Menu08)");
    const PackXboxAtlas* f = pack.FindXbox("DSFont24_1000");
    const PackXboxAtlas* m0 = pack.FindXbox("Menu00");
    const PackXboxAtlas* m8 = pack.FindXbox("Menu08");
    CHECK(f && m0 && m8, "XBX0: each atlas is found by its game name");
    if (!f || !m0 || !m8) return;
    CHECK(f->cells.size() == 14 && m0->cells.size() == 10 && m8->cells.size() == 3,
          "XBX0: 14 font cells, 10 Menu00 cells, 3 Menu08 cells");
    size_t hud = 0;
    bool xAtSquare = false;
    for (const PackXboxCell& c : m8->cells) {
        hud += (c.flags & 1) ? 1 : 0;
        xAtSquare = xAtSquare || (c.x0 == 79 && c.y0 == 426 && c.x1 == 98 && c.y1 == 445 && !(c.flags & 1));
    }
    CHECK(hud == 2 && xAtSquare, "XBX0: the L and R HUD cells are flagged, the Square cell at (79,426) is not");
    bool sized = true;
    for (const PackXboxAtlas* a : {f, m0, m8})
        for (const PackXboxCell& c : a->cells) sized = sized && c.rgba.size() == size_t(c.x1 - c.x0) * (c.y1 - c.y0) * 4;
    CHECK(sized, "XBX0: every cell holds (x1-x0)*(y1-y0)*4 RGBA bytes");

    // the cell painter on a synthetic dsfont24: every cell shows its sprite, far blocks keep their bytes
    const Bytes tpf = XboxFontTpf();
    Tpf t;
    std::string err;
    CHECK(TpfParse(tpf, t, &err) && t.tex.size() == 1, "synthetic DSFont24_1000 TPF parses");
    const Bytes orig = TexOf(tpf, "DSFont24_1000", t.tex[0]);
    Bytes d = orig;
    CHECK(PatchBc3CellsTex(*f, false, t.tex[0], d, &err), "PatchBc3CellsTex paints the font cells");
    CHECK(d.size() == orig.size() && d != orig, "the font texture changes inside the cells");
    std::vector<uint8_t> dec;
    Bc3DecodeImage(d.data(), d.size(), 512, 512, dec, &err);
    bool close = true;
    for (const PackXboxCell& c : f->cells) close = close && MeanAlphaError(dec, 512, c) < 40.0;
    CHECK(close, "every font cell decodes to its sprite (mean alpha error < 40 of 255)");
    size_t checked = 0;
    CHECK(FarBlockMismatches(orig, d, 512, 512, 10, *f, checked) == 0 && checked > 1000,
          "font: every block far from the cells keeps its bytes, on all 10 mips");

    // skipHud: the flagged Menu08 cells are left as they are
    const Bytes menu = BuildMenuTpf(true);
    TpfTex mt;
    const Bytes m08 = TexOf(menu, "Menu08", mt);
    Bytes m08out = m08;
    CHECK(PatchBc3CellsTex(*m8, true, mt, m08out, &err), "PatchBc3CellsTex paints Menu08 with the HUD cells skipped");
    std::vector<uint8_t> a8, b8;
    Bc3DecodeImage(m08.data(), m08.size(), 512, 512, a8, &err);
    Bc3DecodeImage(m08out.data(), m08out.size(), 512, 512, b8, &err);
    bool hudSame = true;
    for (const PackXboxCell& c : m8->cells)
        if (c.flags & 1)
            for (uint32_t y = c.y0; y < c.y1; ++y)
                for (uint32_t x = c.x0; x < c.x1; ++x)
                    hudSame = hudSame && std::memcmp(&a8[(size_t(y) * 512 + x) * 4], &b8[(size_t(y) * 512 + x) * 4], 4) == 0;
    CHECK(hudSame, "Menu08 with skipHud: the Arabic HUD cells decode exactly as before");
    CHECK(MeanAlphaError(b8, 512, m8->cells[2]) < 40.0, "Menu08 with skipHud: the Square cell is painted");
}

static void TestXboxOverlay(const ArabicPack& pack) {
    ArabicPack subset;
    const Files usr = BuildXboxUsrdir(pack, subset);
    std::string err;

    // English + Xbox buttons only: exactly the two files, every far block byte-identical, no text written
    Files xo;
    PatchResult rx;
    PatchOptions oX;
    oX.applyArabic = false;
    oX.xboxButtons = true;
    CHECK(RunOverlayOpts(subset, MapReader(usr), oX, xo, rx, err), "Xbox-only overlay builds");
    CHECK(rx.release == ReleaseKind::US, "Xbox-only: US release");
    std::set<std::string> keys;
    for (const auto& kv : xo) keys.insert(kv.first);
    const std::set<std::string> want = {"FONT/NA_ENGLISH/dsfont24.tpf", "MENU/menu.tpf"};
    CHECK(keys == want,
          "Xbox-only writes only dsfont24.tpf and menu.tpf");
    TpfTex fx, mx;
    const Bytes fontSrc = TexOf(usr.at("FONT/NA_ENGLISH/dsfont24.tpf"), "DSFont24_1000", fx);
    const Bytes fontOut = TexOf(xo.at("FONT/NA_ENGLISH/dsfont24.tpf"), "DSFont24_1000", fx);
    const PackXboxAtlas* f = pack.FindXbox("DSFont24_1000");
    const PackXboxAtlas* m0 = pack.FindXbox("Menu00");
    const PackXboxAtlas* m8 = pack.FindXbox("Menu08");
    size_t far = 0;
    CHECK(f && FarBlockMismatches(fontSrc, fontOut, 512, 512, 10, *f, far) == 0 && far > 1000 && fontOut != fontSrc,
          "Xbox-only font: changed only inside the cells, the rest byte-identical");
    const Bytes menuSrc = usr.at("MENU/menu.tpf");
    const Bytes menuOut = xo.at("MENU/menu.tpf");
    const Bytes m0src = TexOf(menuSrc, "Menu00", mx), m0out = TexOf(menuOut, "Menu00", mx);
    const Bytes m8src = TexOf(menuSrc, "Menu08", mx), m8out = TexOf(menuOut, "Menu08", mx);
    far = 0;
    CHECK(m0 && FarBlockMismatches(m0src, m0out, 512, 512, 10, *m0, far) == 0 && far > 1000,
          "Xbox-only Menu00: far blocks byte-identical");
    far = 0;
    CHECK(m8 && FarBlockMismatches(m8src, m8out, 512, 512, 1, *m8, far) == 0 && far > 1000,
          "Xbox-only Menu08: far blocks byte-identical (HUD cells included: no Arabic here)");
    CHECK(TexOf(menuOut, "Menu14", mx) == TexOf(menuSrc, "Menu14", mx) &&
              TexOf(menuOut, "Title", mx) == TexOf(menuSrc, "Title", mx),
          "Xbox-only: Title and the banners are untouched");
    CHECK(TexOf(menuOut, "Other", mx) == TexOf(menuSrc, "Other", mx), "Xbox-only: other textures are untouched");

    // Arabic + Xbox buttons, on a loose folder and on a disc image: the same files
    PatchOptions oAX;
    oAX.xboxButtons = true;
    PatchOptions oA;   // Arabic only, the reference for the text cells
    Files ao, ax, axIso;
    PatchResult ra, rax, raIso;
    CHECK(RunOverlayOpts(subset, MapReader(usr), oA, ao, ra, err), "Arabic-only overlay builds (reference)");
    CHECK(RunOverlayOpts(subset, MapReader(usr), oAX, ax, rax, err), "Arabic + Xbox overlay builds");

    const fs::path base = fs::temp_directory_path() / "arabic_patcher_round71";
    std::error_code ec;
    fs::remove_all(base, ec);
    WriteTree(base / "in", usr);
    Files axFolder;
    PatchResult rf;
    CHECK(RunOverlayOpts(subset, FolderReader(base / "in"), oAX, axFolder, rf, err) && axFolder == ax,
          "Arabic + Xbox over a loose folder gives the same files as over the map");
    Files isoFiles;
    for (const auto& kv : usr) isoFiles["PS3_GAME/USRDIR/" + kv.first] = kv.second;
    isoFiles["PS3_GAME/USRDIR/EBOOT.BIN"] = Bytes{0x7F, 'E', 'L', 'F', 0, 0, 0, 0};
    const Bytes img = BuildIso(isoFiles);
    MemImage mi{&img};
    ppu_iso iso;
    std::memset(&iso, 0, sizeof iso);
    CHECK(ppu_iso_open_stream(&iso, MemPread, &mi, img.size(), nullptr) == PPU_ISO_OK, "the Xbox test disc image opens");
    CHECK(RunOverlayOpts(subset, MakeIsoSourceReader(&iso), oAX, axIso, raIso, err) && axIso == ax,
          "Arabic + Xbox over the disc image gives the same files as the map");
    ppu_iso_close(&iso);
    fs::remove_all(base, ec);

    // Arabic text is kept: the font differs from the Arabic-only build only inside the cells
    const Bytes fontA = TexOf(ao.at("FONT/NA_ENGLISH/dsfont24.tpf"), "DSFont24_1000", fx);
    const Bytes fontAX = TexOf(ax.at("FONT/NA_ENGLISH/dsfont24.tpf"), "DSFont24_1000", fx);
    far = 0;
    CHECK(f && FarBlockMismatches(fontA, fontAX, 512, 512, 10, *f, far) == 0 && far > 1000 && fontAX != fontA,
          "Arabic + Xbox font: the Arabic glyphs outside the cells are unchanged");
    CHECK(ax.count("FONT/NA_ENGLISH/dsfont24.ccm") && ax.at("FONT/NA_ENGLISH/dsfont24.ccm") == ao.at("FONT/NA_ENGLISH/dsfont24.ccm"),
          "Arabic + Xbox: the glyph table is the Arabic one");
    const Bytes menuAX = ax.at("MENU/menu.tpf");
    TpfTex hx;
    const Bytes m8AX = TexOf(menuAX, "Menu08", hx), m8A = TexOf(ao.at("MENU/menu.tpf"), "Menu08", hx);
    std::vector<uint8_t> dA, dAX, dX;
    Bc3DecodeImage(m8A.data(), m8A.size(), 512, 512, dA, &err);
    Bc3DecodeImage(m8AX.data(), m8AX.size(), 512, 512, dAX, &err);
    Bc3DecodeImage(m8out.data(), m8out.size(), 512, 512, dX, &err);
    bool hudKept = true, squareX = true, m0Same = true;
    for (const PackXboxCell& c : m8->cells) {
        if (c.flags & 1) {
            for (uint32_t y = c.y0; y < c.y1; ++y)
                for (uint32_t x = c.x0; x < c.x1; ++x)
                    hudKept = hudKept && std::memcmp(&dA[(size_t(y) * 512 + x) * 4], &dAX[(size_t(y) * 512 + x) * 4], 4) == 0;
        } else {
            for (uint32_t y = c.y0; y < c.y1; ++y)
                for (uint32_t x = c.x0; x < c.x1; ++x)
                    squareX = squareX && std::memcmp(&dX[(size_t(y) * 512 + x) * 4], &dAX[(size_t(y) * 512 + x) * 4], 4) == 0;
        }
    }
    CHECK(hudKept, "Arabic + Xbox: the Arabic L and R HUD labels decode exactly as in the Arabic-only build");
    CHECK(squareX, "Arabic + Xbox: the Xbox Square sits in Menu08 exactly as in the Xbox-only build");
    const Bytes m0AX = TexOf(menuAX, "Menu00", hx), m0X = TexOf(menuOut, "Menu00", hx);
    std::vector<uint8_t> d0AX, d0X;
    Bc3DecodeImage(m0AX.data(), m0AX.size(), 512, 512, d0AX, &err);
    Bc3DecodeImage(m0X.data(), m0X.size(), 512, 512, d0X, &err);
    for (const PackXboxCell& c : m0->cells)
        for (uint32_t y = c.y0; y < c.y1; ++y)
            for (uint32_t x = c.x0; x < c.x1; ++x)
                m0Same = m0Same && std::memcmp(&d0X[(size_t(y) * 512 + x) * 4], &d0AX[(size_t(y) * 512 + x) * 4], 4) == 0;
    CHECK(m0Same, "Arabic + Xbox: Menu00 carries the Xbox cells, as in the Xbox-only build");
    CHECK(TexOf(menuAX, "Menu14", hx) == TexOf(ao.at("MENU/menu.tpf"), "Menu14", hx) &&
              TexOf(menuAX, "Title", hx) == TexOf(ao.at("MENU/menu.tpf"), "Title", hx),
          "Arabic + Xbox: the Arabic title and banners are the Arabic-only ones");
    CHECK(ax.count("MENU/menu.drb") && ax.count("MSG/NA_ENGLISH/menu.msgbnd") && ax.count("MSG/NA_ENGLISH/item.msgbnd"),
          "Arabic + Xbox: the messages and menu.drb are written too");

    // Xbox-only must not change when Arabic is also refused of nothing: both off is an error
    Files none;
    PatchResult rn;
    PatchOptions oNone;
    oNone.applyArabic = false;
    CHECK(!RunOverlayOpts(subset, MapReader(usr), oNone, none, rn, err) && none.empty(),
          "Arabic and Xbox both off: BuildArabicOverlay refuses");
}

// ---- BC3 mip-chain declarations (round 73). Retail dsfont24 declares mips == 0 with the full chain down to 1x1
// (that is what BcLevels reads); Menu08 declares one level. A truncated chain must still fail, with its details.

static void TestXboxMipChains(const ArabicPack& pack) {
    const PackXboxAtlas* f = pack.FindXbox("DSFont24_1000");
    const PackXboxAtlas* m8 = pack.FindXbox("Menu08");
    CHECK(f && m8, "mip chains: DSFont24_1000 and Menu08 are both in the pack");
    if (!f || !m8) return;
    const size_t level0 = 128 * 128 * 16;                     // BC3 bytes of the 512x512 level 0
    const size_t level1 = 64 * 64 * 16;
    const Bytes full = FontTexture();                         // 10 levels, down to 1x1
    const Bytes top(full.begin(), full.begin() + long(level0));   // level 0 alone
    std::string err;

    // (a) mips == 0 with the full chain: success, level 0 painted, level 1 updated, far blocks byte-identical
    {
        const Bytes tpf = BuildTpf({TestTex{"DSFont24_1000", 5, 0, 512, 512, full}});
        Bytes out;
        CHECK(PatchXboxTpf(pack, tpf, {"DSFont24_1000"}, false, out, &err),
              ("mips 0, full chain: the Xbox font patch succeeds (" + err + ")").c_str());
        TpfTex mt;
        const Bytes orig = TexOf(tpf, "DSFont24_1000", mt);
        const Bytes now = TexOf(out, "DSFont24_1000", mt);
        if (now.size() != full.size() || orig.size() != full.size()) {
            CHECK(false, "mips 0, full chain: the patched texture keeps its size");
        } else {
            std::vector<uint8_t> dec;
            Bc3DecodeImage(now.data(), level0, 512, 512, dec, &err);
            bool painted = true;
            for (const PackXboxCell& c : f->cells) painted = painted && MeanAlphaError(dec, 512, c) < 40.0;
            CHECK(painted, "mips 0, full chain: every font cell is painted on level 0");
            CHECK(std::memcmp(&orig[level0], &now[level0], level1) != 0,
                  "mips 0, full chain: level 1 carries the change (lower mips updated)");
        }
        size_t checked = 0;
        CHECK(now.size() == full.size() && FarBlockMismatches(orig, now, 512, 512, 10, *f, checked) == 0 && checked > 1000,
              "mips 0, full chain: far blocks keep their bytes on all 10 mips");
    }

    // (b) mips == 0 with a single level (only level 0 bytes): success, level 0 painted
    {
        const Bytes tpf = BuildTpf({TestTex{"DSFont24_1000", 5, 0, 512, 512, top}});
        Bytes out;
        CHECK(PatchXboxTpf(pack, tpf, {"DSFont24_1000"}, false, out, &err),
              ("mips 0, single level: the Xbox font patch succeeds (" + err + ")").c_str());
        TpfTex mt;
        const Bytes now = TexOf(out, "DSFont24_1000", mt);
        const Bytes orig = TexOf(tpf, "DSFont24_1000", mt);
        if (now.size() != top.size()) {
            CHECK(false, "mips 0, single level: the patched texture keeps its size");
        } else {
            std::vector<uint8_t> dec;
            Bc3DecodeImage(now.data(), level0, 512, 512, dec, &err);
            bool painted = true;
            for (const PackXboxCell& c : f->cells) painted = painted && MeanAlphaError(dec, 512, c) < 40.0;
            CHECK(painted, "mips 0, single level: every font cell is painted");
            size_t checked = 0;
            CHECK(FarBlockMismatches(orig, now, 512, 512, 1, *f, checked) == 0 && checked > 1000,
                  "mips 0, single level: far blocks keep their bytes");
        }
    }

    // (c) mips == 1 with a single level, as Menu08 stores it: success, level 0 painted
    {
        const Bytes tpf = BuildTpf({TestTex{"Menu08", 5, 1, 512, 512, top}});
        Bytes out;
        CHECK(PatchXboxTpf(pack, tpf, {"Menu08"}, false, out, &err),
              ("mips 1, single level (Menu08): the Xbox patch succeeds (" + err + ")").c_str());
        TpfTex mt;
        const Bytes now = TexOf(out, "Menu08", mt);
        if (now.size() != top.size()) {
            CHECK(false, "mips 1, single level (Menu08): the patched texture keeps its size");
        } else {
            std::vector<uint8_t> dec;
            Bc3DecodeImage(now.data(), level0, 512, 512, dec, &err);
            bool painted = true;
            for (const PackXboxCell& c : m8->cells) painted = painted && MeanAlphaError(dec, 512, c) < 40.0;
            CHECK(painted, "mips 1, single level (Menu08): every Menu08 cell is painted");
        }
    }

    // (d) genuine truncation and mismatch still fail, and the message names the atlas and the numbers
    {
        const Bytes cut(full.begin(), full.end() - 4);        // the chain ends 4 bytes into its last level
        const Bytes tpfA = BuildTpf({TestTex{"DSFont24_1000", 5, 10, 512, 512, cut}});
        Bytes outA;
        std::string eA;
        const bool okA = PatchXboxTpf(pack, tpfA, {"DSFont24_1000"}, false, outA, &eA);
        CHECK(!okA, "truncated chain, mips 10: the patch fails");
        CHECK(!okA && eA.find("DSFont24_1000") != std::string::npos && eA.find("512x512") != std::string::npos &&
                  eA.find("mips 10") != std::string::npos && eA.find("past end") != std::string::npos,
              ("truncated chain, mips 10: the message names the atlas, size, mips and cover (" + eA + ")").c_str());

        const Bytes tpfB = BuildTpf({TestTex{"DSFont24_1000", 5, 0, 512, 512, cut}});
        Bytes outB;
        std::string eB;
        const bool okB = PatchXboxTpf(pack, tpfB, {"DSFont24_1000"}, false, outB, &eB);
        CHECK(!okB && eB.find("mips 0") != std::string::npos,
              ("truncated chain, mips 0: fails, and the message carries the declared mips (" + eB + ")").c_str());

        const Bytes prefix(full.begin(), full.begin() + long(349184));   // levels 0-4, exact
        Bytes extra = prefix;
        extra.insert(extra.end(), 300, uint8_t(0));                     // 300 bytes more than the chain uses
        const Bytes tpfC = BuildTpf({TestTex{"DSFont24_1000", 5, 5, 512, 512, extra}});
        Bytes outC;
        std::string eC;
        const bool okC = PatchXboxTpf(pack, tpfC, {"DSFont24_1000"}, false, outC, &eC);
        CHECK(!okC && eC.find("do not cover") != std::string::npos && eC.find("covered 349184") != std::string::npos,
              ("mismatch, mips 5 with 300 extra bytes: fails, names what was covered (" + eC + ")").c_str());
    }

    // (e) trailing alignment padding shorter than the next level is left alone
    {
        const Bytes prefix(full.begin(), full.begin() + long(349184));
        Bytes padded = prefix;
        padded.insert(padded.end(), 4, uint8_t(0));
        const Bytes tpf = BuildTpf({TestTex{"DSFont24_1000", 5, 5, 512, 512, padded}});
        Bytes out;
        CHECK(PatchXboxTpf(pack, tpf, {"DSFont24_1000"}, false, out, &err),
              ("mips 5 with 4 bytes of padding: the patch succeeds (" + err + ")").c_str());
    }
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // keep the log complete if a sanitizer aborts the run
    const char* packPath = argc > 1 ? argv[1] : "xbox/Assets/arabic/arabic_pack.bin";
    const Bytes pack = ReadFile(packPath);
    ArabicPack loaded;
    std::string err;
    if (!ArabicPack::Load(pack.data(), pack.size(), loaded, &err)) {
        std::printf("  [FAIL] pack does not load: %s\n", err.c_str());
        return 1;
    }
    TestPack(pack);
    TestInflate();
    TestDcx();
    TestBnd3AndFmg(pack);
    TestSections(loaded);
    TestShaping(loaded);
    TestWrap(loaded);
    TestFontPatch(loaded);
    TestDrbPatch();
    TestMenuTpf(loaded);
    TestOverlay(loaded);
    TestFuzz(pack);
    TestFuzzRound69b(loaded);
    TestXboxSection(loaded);
    TestXboxOverlay(loaded);
    TestXboxMipChains(loaded);
    if (failures) {
        std::printf("\nARABIC PATCHER TEST FAILED (%d of %d)\n", failures, checks);
        return 1;
    }
    std::printf("\nARABIC PATCHER TEST PASSED (%d checks)\n", checks);
    return 0;
}
