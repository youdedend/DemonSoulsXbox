/* Host test: raw-byte strip key and index-span contiguity (rsx_raw_strip.h). Round 32, Task 1.
 * Determinism; every field of the key changes it; byte changes are seen by the full key and by
 * the sampled key in its sampled bytes; the contiguity helper; unaligned input under ASan. */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "rsx_raw_strip.h"

static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static rsx_raw_strip_fields base_fields(void)
{
    rsx_raw_strip_fields f;
    f.ea = 0x00412340u; f.sixteen = 0; f.rst = 1; f.restart_index = 0xFFFFFFFFu;
    f.fan = 0; f.run_open = 1; f.run_seg = 5; f.run_last0 = 11; f.run_last1 = 12;
    f.run_apex = 7; f.count = 300;
    return f;
}

int main(void)
{
    uint8_t* buf = malloc(4096 + 8);
    for (unsigned i = 0; i < 4096 + 8; i++) buf[i] = (uint8_t)rnd();
    const uint64_t nb = 300 * 4;               /* 300 u32 indices: the sampled path (> 256 B) */

    /* Determinism. */
    rsx_raw_strip_fields f = base_fields();
    const uint64_t k0 = rsx_raw_strip_key(buf, nb, &f, 0);
    CHECK(k0 == rsx_raw_strip_key(buf, nb, &f, 0));
    CHECK(k0 == rsx_raw_strip_key(buf, nb, &f, 0));

    /* Each field changes the key (restart, fan/strip, carry-in run, width, address, count). */
    struct { const char* name; uint32_t* p; uint32_t v; } mut[] = {
        { "ea",            &f.ea,            0x00412341u },
        { "sixteen",       &f.sixteen,       1u },
        { "rst",           &f.rst,           0u },
        { "restart_index", &f.restart_index, 0xFFFFu },
        { "fan",           &f.fan,           1u },
        { "run_open",      &f.run_open,      0u },
        { "run_seg",       &f.run_seg,       6u },
        { "run_last0",     &f.run_last0,     13u },
        { "run_last1",     &f.run_last1,     14u },
        { "run_apex",      &f.run_apex,      8u },
        { "count",         &f.count,         299u },
    };
    for (unsigned m = 0; m < sizeof mut / sizeof mut[0]; m++) {
        rsx_raw_strip_fields g = base_fields();
        *(uint32_t*)((uint8_t*)&g + ((uint8_t*)mut[m].p - (uint8_t*)&f)) = mut[m].v;
        const uint64_t km = rsx_raw_strip_key(buf, nb, &g, 0);
        if (km == k0) { fails++; printf("FAIL field %s does not change the key\n", mut[m].name); }
        checks++;
    }

    /* A byte change inside the sampled bytes (head, tail, and the first and last byte of the
     * interior windows) changes the key; the full key sees every byte. */
    int sampled_ok = 1, full_ok = 1;
    const unsigned n = (unsigned)nb;
    unsigned pos[64 + 64 + 12];
    unsigned np = 0;
    for (unsigned i = 0; i < 64; i++) pos[np++] = i;
    for (unsigned i = n - 64; i < n; i++) pos[np++] = i;
    for (unsigned k = 0; k < 6; k++) {
        const unsigned st = 64 + (unsigned)(((uint64_t)(n - 160) * k) / 5);
        pos[np++] = st; pos[np++] = st + 31;
    }
    const uint64_t ks = rsx_raw_strip_key(buf, nb, &f, 0);
    const uint64_t kf = rsx_raw_strip_key(buf, nb, &f, 1);
    for (unsigned j = 0; j < np; j++) {
        buf[pos[j]] ^= 0x10;
        if (rsx_raw_strip_key(buf, nb, &f, 0) == ks) sampled_ok = 0;
        if (rsx_raw_strip_key(buf, nb, &f, 1) == kf) full_ok = 0;
        buf[pos[j]] ^= 0x10;
    }
    CHECK(sampled_ok);
    CHECK(full_ok);
    /* On a 2000-byte span the windows are 64..95, 432..463, 800..831, 1168..1199, 1536..1567,
     * 1904..1935 (tail 1936..1999): byte 200 is outside every sampled range. The full key sees it,
     * the sampled key does not (the documented limit of the sampled key). */
    {
        const uint64_t long_nb = 2000;
        const uint64_t ksl = rsx_raw_strip_key(buf, long_nb, &f, 0);
        const uint64_t kfl = rsx_raw_strip_key(buf, long_nb, &f, 1);
        buf[200] ^= 0x01;
        CHECK(rsx_raw_strip_key(buf, long_nb, &f, 1) != kfl);
        CHECK(rsx_raw_strip_key(buf, long_nb, &f, 0) == ksl);
        buf[200] ^= 0x01;
    }

    /* Unaligned input under ASan: every odd start, short and long spans, both key modes. */
    int ua_ok = 1;
    for (unsigned off = 0; off < 8; off++)
        for (unsigned len = 4; len <= 2000; len += 52) {
            uint8_t* copy = malloc(len);
            memcpy(copy, buf + off, len);
            rsx_raw_strip_fields g = base_fields();
            g.count = len / 4;
            if (rsx_raw_strip_key(buf + off, len, &g, 0) != rsx_raw_strip_key(copy, len, &g, 0)) ua_ok = 0;
            if (rsx_raw_strip_key(buf + off, len, &g, 1) != rsx_raw_strip_key(copy, len, &g, 1)) ua_ok = 0;
            free(copy);
        }
    CHECK(ua_ok);

    /* Contiguity: linear spans pass; any gap, reversal, or wrong length fails. */
    CHECK(rsx_idx_span_contiguous(0x1000, 0x1000, 40, 40));                   /* one byte */
    CHECK(rsx_idx_span_contiguous(0x1000, 0x10FF, 40, 40 + 0xFF));            /* linear run */
    CHECK(!rsx_idx_span_contiguous(0x1000, 0x20FF, 40, 40 + 0xFF));           /* EA jump (page split) */
    CHECK(!rsx_idx_span_contiguous(0x1000, 0x0FFF, 40, 40 + 0xFF));           /* EA reversed */
    CHECK(!rsx_idx_span_contiguous(0x1000, 0x10FE, 40, 40 + 0xFF));           /* one byte short */
    CHECK(!rsx_idx_span_contiguous(0x1000, 0x1100, 40, 40 + 0xFF));           /* one byte long */
    CHECK(!rsx_idx_span_contiguous(0x1000, 0x1000, 41, 40));                  /* offsets reversed */
    CHECK(rsx_idx_span_contiguous(0xFFFFF000u, 0xFFFFFFFFu, 0, 0xFFFu));      /* top of EA range */

    printf("test_raw_strip_key: %d checks, %d failures\n", checks, fails);
    free(buf);
    return fails ? 1 : 0;
}
