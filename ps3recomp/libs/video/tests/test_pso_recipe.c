/* test_pso_recipe -- host test for libs/video/rsx_pso_recipe.h (Round 42).
 * Build (ASan+UBSan, -Werror):
 *   cc -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
 *      -fno-sanitize-recover=undefined -I.. test_pso_recipe.c -o test_pso_recipe
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rsx_pso_recipe.h"

static int g_fail = 0, g_checks = 0;
#define CHECK(c, msg) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s (line %d)\n", msg, __LINE__); } } while (0)

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void)
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
    return g_rng;
}

static RsxPsoRecipe rand_recipe(void)
{
    RsxPsoRecipe r;
    memset(&r, 0, sizeof r);
    r.vs_key = rnd() | 1u;                 /* nonzero: a recipe without a VS key is never recorded */
    r.ps_key = rnd() | 1u;
    r.zs = rnd();
    r.po = rnd() & 0xFFFFFFFFFFFFull;
    r.blend = (uint32_t)rnd();
    r.rtfmt = (uint32_t)(rnd() % 80u);
    r.nrt = (uint8_t)(rnd() % 5u);
    r.cmask = (uint8_t)(rnd() & 0xF);
    r.cull = (uint8_t)(rnd() & 7);
    r.vbkt = (uint8_t)(rnd() % 3u);
    return r;
}

static void test_hash_eq_sensitivity(void)
{
    RsxPsoRecipe base = rand_recipe();
    const uint64_t h0 = rsx_pso_recipe_hash(&base);
    CHECK(rsx_pso_recipe_eq(&base, &base), "eq reflexive");
    CHECK(h0 == rsx_pso_recipe_hash(&base), "hash deterministic");
    RsxPsoRecipe c = base;
    CHECK(rsx_pso_recipe_eq(&base, &c), "eq of a copy");

#define FIELD_CASE(field, val, name) do { \
        RsxPsoRecipe m = base; m.field = (val); \
        CHECK(!rsx_pso_recipe_eq(&base, &m), "eq sensitive to " name); \
        CHECK(rsx_pso_recipe_hash(&m) != h0, "hash sensitive to " name); \
    } while (0)
    FIELD_CASE(vs_key, base.vs_key ^ 1u, "vs_key");
    FIELD_CASE(ps_key, base.ps_key ^ 1u, "ps_key");
    FIELD_CASE(zs, base.zs ^ (1ull << 40), "zs");
    FIELD_CASE(po, base.po ^ (1ull << 33), "po");
    FIELD_CASE(blend, base.blend ^ 0x80000000u, "blend");
    FIELD_CASE(rtfmt, base.rtfmt ^ 0x100u, "rtfmt");
    FIELD_CASE(nrt, (uint8_t)(base.nrt ^ 1u), "nrt");
    FIELD_CASE(cmask, (uint8_t)(base.cmask ^ 8u), "cmask");
    FIELD_CASE(cull, (uint8_t)(base.cull ^ 2u), "cull");
    FIELD_CASE(vbkt, (uint8_t)(base.vbkt ^ 1u), "vbkt");
#undef FIELD_CASE
}

static void test_round_trip(void)
{
    for (int i = 0; i < 2000; i++) {
        RsxPsoRecipe r = rand_recipe();
        uint8_t rec[RSX_PSO_RECIPE_BYTES];
        rsx_pso_recipe_encode(&r, rec);
        RsxPsoRecipe back;
        memset(&back, 0xA5, sizeof back);
        CHECK(rsx_pso_recipe_decode(rec, &back), "decode of a fresh encode");
        CHECK(rsx_pso_recipe_eq(&r, &back), "round trip fields equal");
        CHECK(rsx_pso_recipe_hash(&r) == rsx_pso_recipe_hash(&back), "round trip hash equal");
    }
    /* Layout is fixed: 64 bytes, magic first. */
    RsxPsoRecipe r = rand_recipe();
    uint8_t rec[RSX_PSO_RECIPE_BYTES];
    rsx_pso_recipe_encode(&r, rec);
    CHECK(rec[0] == 'P' && rec[1] == 'S' && rec[2] == 'O' && rec[3] == 'R', "file bytes start with PSOR");
}

static void test_dedup_and_stream(void)
{
    RsxPsoRecipe a = rand_recipe(), b = rand_recipe(), c = rand_recipe();
    RsxPsoRecipe seq[5] = { a, b, a, c, b };   /* two duplicates */
    uint8_t* buf = (uint8_t*)malloc(sizeof seq / sizeof seq[0] * RSX_PSO_RECIPE_BYTES);
    CHECK(buf != NULL, "alloc");
    for (int i = 0; i < 5; i++) rsx_pso_recipe_encode(&seq[i], buf + i * RSX_PSO_RECIPE_BYTES);
    RsxPsoRecipe out[8];
    size_t rej = 99;
    size_t n = rsx_pso_recipe_stream_load(buf, 5 * RSX_PSO_RECIPE_BYTES, out, 8, &rej);
    CHECK(n == 3, "dedup keeps three unique recipes");
    CHECK(rej == 0, "duplicates are not counted as rejected");
    CHECK(rsx_pso_recipe_eq(&out[0], &a) && rsx_pso_recipe_eq(&out[1], &b) && rsx_pso_recipe_eq(&out[2], &c),
          "dedup keeps first occurrences in order");

    /* cap is respected */
    n = rsx_pso_recipe_stream_load(buf, 5 * RSX_PSO_RECIPE_BYTES, out, 2, &rej);
    CHECK(n == 2, "cap of 2 writes two recipes");
    free(buf);

    /* empty stream */
    n = rsx_pso_recipe_stream_load((const uint8_t*)"", 0, out, 8, &rej);
    CHECK(n == 0 && rej == 0, "empty stream: nothing, nothing rejected");
}

static void test_corruption_and_truncation(void)
{
    RsxPsoRecipe a = rand_recipe(), b = rand_recipe(), c = rand_recipe();
    const size_t R = RSX_PSO_RECIPE_BYTES;
    uint8_t* buf = (uint8_t*)malloc(3 * R);
    rsx_pso_recipe_encode(&a, buf);
    rsx_pso_recipe_encode(&b, buf + R);
    rsx_pso_recipe_encode(&c, buf + 2 * R);

    /* Each single-byte flip in the record body breaks the checksum (or the magic). */
    for (size_t k = 0; k < R; k++) {
        uint8_t rec[RSX_PSO_RECIPE_BYTES];
        memcpy(rec, buf, R);
        rec[k] ^= 0x01;
        RsxPsoRecipe r;
        CHECK(!rsx_pso_recipe_decode(rec, &r), "a corrupted record fails to decode");
    }

    /* A corrupt middle record: the loader recovers the other two, counts one rejected. */
    buf[R + 20] ^= 0xFF;
    RsxPsoRecipe out[4];
    size_t rej = 0;
    size_t n = rsx_pso_recipe_stream_load(buf, 3 * R, out, 4, &rej);
    CHECK(n == 2, "corrupt middle record: two recovered");
    CHECK(rej == 1, "corrupt middle record: one rejected");
    CHECK(rsx_pso_recipe_eq(&out[0], &a) && rsx_pso_recipe_eq(&out[1], &c), "recovered records are a and c");

    /* Truncation at every byte inside the last record: the two whole records survive, the tail is rejected. */
    rsx_pso_recipe_encode(&b, buf + R);   /* undo the corruption */
    for (size_t cut = 2 * R + 1; cut < 3 * R; cut++) {
        rej = 0;
        n = rsx_pso_recipe_stream_load(buf, cut, out, 4, &rej);
        CHECK(n == 2, "truncated tail: two whole records kept");
        CHECK(rej == 1, "truncated tail: one rejected");
    }
    /* Truncation exactly on a record boundary is not corruption. */
    rej = 99;
    n = rsx_pso_recipe_stream_load(buf, 2 * R, out, 4, &rej);
    CHECK(n == 2 && rej == 0, "clean boundary: no rejection");

    /* Wrong version / magic */
    uint8_t rec[RSX_PSO_RECIPE_BYTES];
    rsx_pso_recipe_encode(&a, rec);
    rec[4] ^= 0x02;
    RsxPsoRecipe r;
    CHECK(!rsx_pso_recipe_decode(rec, &r), "wrong version rejected");
    rsx_pso_recipe_encode(&a, rec);
    rec[0] ^= 0x10;
    CHECK(!rsx_pso_recipe_decode(rec, &r), "wrong magic rejected");

    free(buf);
}

int main(void)
{
    test_hash_eq_sensitivity();
    test_round_trip();
    test_dedup_and_stream();
    test_corruption_and_truncation();
    if (g_fail) {
        fprintf(stderr, "test_pso_recipe: %d of %d checks FAILED\n", g_fail, g_checks);
        return 1;
    }
    printf("test_pso_recipe: PASS (%d checks)\n", g_checks);
    return 0;
}
