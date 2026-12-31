// Host tests for xbox/arabic_patcher.h (Round 69, part 1): the arabic_pack.bin reader, inflate / zlib,
// DCX (EDGE, DFLT, DCP-DFLT), BND3 and FMG round trips, and deterministic fuzzing of every parser.
//
// Build and run (ASan + UBSan):
//   g++ -std=c++17 -g -fsanitize=address,undefined -Wall -Wextra -Werror -pedantic -I<repo>
//       <repo>/xbox/tests/test_arabic_patcher.cpp -o t && ./t <repo>/xbox/Assets/arabic/arabic_pack.bin
#include "xbox/arabic_patcher.h"

#include <cstdio>
#include <cstring>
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
    CHECK(p.CountDigits() == 20, "20 Arabic-Indic digit glyphs (10 per style)");
    CHECK(!p.logoPng.empty() && p.logoPng[1] == 'P' && p.logoPng[2] == 'N' && p.logoPng[3] == 'G',
          "title logo is a PNG (Title sprite source)");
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

int main(int argc, char** argv) {
    const char* packPath = argc > 1 ? argv[1] : "xbox/Assets/arabic/arabic_pack.bin";
    const Bytes pack = ReadFile(packPath);
    TestPack(pack);
    TestInflate();
    TestDcx();
    TestBnd3AndFmg(pack);
    TestFuzz(pack);
    if (failures) {
        std::printf("\nARABIC PATCHER TEST FAILED (%d of %d)\n", failures, checks);
        return 1;
    }
    std::printf("\nARABIC PATCHER TEST PASSED (%d checks)\n", checks);
    return 0;
}
