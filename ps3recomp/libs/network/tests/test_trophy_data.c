/* Synthetic TROPHY.TRP + SFM fixtures (no game files). Build: gcc -Wall -Wextra -I.. test_trophy_data.c ../sce_trophy_data.c */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "../sce_trophy_data.h"

static int fails = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static void be32w(uint8_t* p, uint32_t v) { p[0]=v>>24; p[1]=v>>16; p[2]=v>>8; p[3]=(uint8_t)v; }
static void be64w(uint8_t* p, uint64_t v) { be32w(p, (uint32_t)(v>>32)); be32w(p+4, (uint32_t)v); }

/* Build a TRP image holding the given (name, data) entries. */
static size_t build_trp(uint8_t* buf, size_t cap, const char* const* names, const char* const* datas, int n)
{
    memset(buf, 0, cap);
    be32w(buf, 0xDCA24D00u);
    be32w(buf + 0x10, (uint32_t)n);
    be32w(buf + 0x14, 64);
    size_t data_at = 0x40 + (size_t)n * 64;
    for (int i = 0; i < n; i++) {
        uint8_t* e = buf + 0x40 + (size_t)i * 64;
        strncpy((char*)e, names[i], 31);
        size_t sz = strlen(datas[i]);
        be64w(e + 32, data_at);
        be64w(e + 40, sz);
        memcpy(buf + data_at, datas[i], sz);
        data_at += sz;
    }
    return data_at;
}

static const char* SFM =
    "<!--Sce-Np-Trophy-Signature: AAAA-->\n"
    "<?xml version=\"1.0\"?>\n"
    "<trophy-conf>\n"
    "<title-name>Demo &amp; Game</title-name>\n"
    "<trophy id=\"0\" ttype=\"P\" hidden=\"no\">\n<name>Platinum</name>\n<detail>Get all</detail>\n</trophy>\n"
    "<trophy id=\"12\" ttype=\"G\" hidden=\"yes\">\n<name>Gold  one</name>\n<detail>Do &quot;it&quot;\n  now &#39;ok&#39;</detail>\n</trophy>\n"
    "<trophy hidden=\"no\" ttype=\"B\" id=\"3\"><name>Bronze</name><detail>&lt;x&gt;</detail></trophy>\n"
    "</trophy-conf>\n";

int main(void)
{
    /* SFM parse */
    sce_trophy_info t[8];
    char title[64];
    int n = sce_trophy_parse_sfm(SFM, strlen(SFM), t, 8, title, sizeof title);
    CHECK(n == 3);
    CHECK(strcmp(title, "Demo & Game") == 0);
    CHECK(t[0].id == 0 && t[0].grade == 'P' && t[0].hidden == 0);
    CHECK(strcmp(t[0].name, "Platinum") == 0 && strcmp(t[0].detail, "Get all") == 0);
    CHECK(t[1].id == 12 && t[1].grade == 'G' && t[1].hidden == 1);
    CHECK(strcmp(t[1].name, "Gold one") == 0);
    CHECK(strcmp(t[1].detail, "Do \"it\" now 'ok'") == 0);
    CHECK(t[2].id == 3 && t[2].grade == 'B' && t[2].hidden == 0);
    CHECK(strcmp(t[2].detail, "<x>") == 0);

    /* max limits output */
    CHECK(sce_trophy_parse_sfm(SFM, strlen(SFM), t, 2, NULL, 0) == 2);
    /* not an SFM: zero trophies, no error */
    CHECK(sce_trophy_parse_sfm("hello", 5, t, 8, NULL, 0) == 0);
    /* a truncated trophy (no close tag) is skipped */
    const char* bad = "<trophy id=\"5\" ttype=\"S\"><name>X</name>";
    CHECK(sce_trophy_parse_sfm(bad, strlen(bad), t, 8, NULL, 0) == 0);

    /* TRP container */
    const char* names[] = { "TROPCONF.SFM", "TROP_01.SFM", "TROP000.PNG" };
    const char* datas[] = { "CONF", SFM, "PNGDATA" };
    uint8_t img[4096];
    size_t len = build_trp(img, sizeof img, names, datas, 3);
    const uint8_t* d = NULL; size_t sz = 0;
    CHECK(sce_trophy_trp_find(img, len, "TROP_01.SFM", &d, &sz) == 1);
    CHECK(sz == strlen(SFM) && memcmp(d, SFM, sz) == 0);
    CHECK(sce_trophy_trp_find(img, len, "TROP000.PNG", &d, &sz) == 1 && sz == 7);
    CHECK(sce_trophy_trp_find(img, len, "NOPE.SFM", &d, &sz) == 0);

    /* corrupt inputs: wrong magic, short file, entry pointing past the end */
    uint8_t bad_img[4096];
    memcpy(bad_img, img, len);
    bad_img[0] ^= 0xFF;
    CHECK(sce_trophy_trp_find(bad_img, len, "TROPCONF.SFM", &d, &sz) == 0);
    CHECK(sce_trophy_trp_find(img, 0x20, "TROPCONF.SFM", &d, &sz) == 0);
    memcpy(bad_img, img, len);
    be64w(bad_img + 0x40 + 32, (uint64_t)len + 10);   /* first entry offset past EOF */
    CHECK(sce_trophy_trp_find(bad_img, len, "TROPCONF.SFM", &d, &sz) == 0);
    memcpy(bad_img, img, len);
    be32w(bad_img + 0x10, 0x7fffffffu);                /* absurd entry count */
    CHECK(sce_trophy_trp_find(bad_img, len, "TROPCONF.SFM", &d, &sz) == 0);

    if (fails) { fprintf(stderr, "%d failure(s)\n", fails); return 1; }
    printf("test_trophy_data: all checks passed\n");
    return 0;
}
