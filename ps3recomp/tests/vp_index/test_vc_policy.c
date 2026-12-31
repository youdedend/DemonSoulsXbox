/* Round 38 host test: VCACHE_ADMIT2 sighting ring, VC_SKIPHASH epoch rules, and the gcm_3d_acts
 * 2048-bit table (rsx_gcm_acts.h). Built with ASan+UBSan and -Werror by xbox/ci_check.py and the
 * host ASan gate.
 *
 * The reference for the table is a copy of cellGcmSys.c's gcm_3d_acts (the switch and the three
 * extra methods). xbox/ci_check.py reads the case list from cellGcmSys.c and fails when it differs
 * from the list here, so this copy cannot drift from the source unnoticed. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rsx_vc_policy.h"
#include "rsx_vp_const_range.h"
#include "rsx_gcm_acts.h"

static int g_checks = 0, g_fail = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* Verbatim behaviour of cellGcmSys.c gcm_legacy_method_has_effect + gcm_3d_acts. */
static int ref_legacy_has_effect(uint32_t m)
{
    switch (m) {
    case 0x0050u: case 0x0104u: case 0x0180u: case 0x01A4u:
    case 0x1D6Cu: case 0x1D70u: case 0x1D74u:
        return 1;
    default:
        return 0;
    }
}
static int ref_gcm_3d_acts(uint32_t m)
{
    return ref_legacy_has_effect(m) || m == 0x0050u || m == 0x01A8u || m == 0x1800u;
}

static uint64_t rng_state = 0x243F6A8885A308D3ull;
static uint64_t rng(void)
{
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17;
    return rng_state;
}

/* Two signatures that land in the same ring slot, with `b` different from `a`. */
static uint64_t same_slot_partner(uint64_t a)
{
    const uint32_t ia = rsx_vc_sight_index(a);
    for (;;) {
        const uint64_t b = rsx_vc_sight_sig(rng(), rng(), (uint32_t)(rng() & 3), (uint32_t)rng(),
                                            (uint32_t)(rng() & 0xFFFF), (uint32_t)rng(), (uint32_t)rng());
        if (b != a && rsx_vc_sight_index(b) == ia) return b;
    }
}

static void test_admit_second_sighting(void)
{
    rsx_vc_sight_ring* r = calloc(1, sizeof *r);
    CHECK(r != NULL);
    if (!r) return;
    const uint64_t a = rsx_vc_sight_sig(0x1000, 0x20, 1, 0, 300, 0, 299);
    CHECK(rsx_vc_sight_admit(r, a) == 0);   /* first sighting: rejected and recorded */
    CHECK(rsx_vc_sight_admit(r, a) == 1);   /* second sighting: admitted */
    CHECK(rsx_vc_sight_admit(r, a) == 1);   /* stays admitted while its record stands */
    free(r);
}

static void test_eviction_by_same_slot(void)
{
    rsx_vc_sight_ring* r = calloc(1, sizeof *r);
    CHECK(r != NULL);
    if (!r) return;
    const uint64_t a = rsx_vc_sight_sig(0x2000, 0x40, 0, 0, 90, 0, 89);
    const uint64_t b = same_slot_partner(a);
    CHECK(rsx_vc_sight_admit(r, a) == 0);
    CHECK(rsx_vc_sight_admit(r, b) == 0);   /* b evicts a's record */
    CHECK(rsx_vc_sight_admit(r, a) == 0);   /* a is a first sighting again */
    CHECK(rsx_vc_sight_admit(r, a) == 1);
    free(r);
}

/* Round 39: a 4,000-key frame (the Nexus draw count) keeps its sightings in a 16384-slot ring. Each key
 * is sighted once, then again the next frame. Count the second-frame admissions: the ring must keep most
 * of them (2048 slots kept ~14%: the thrash that cost 12 ms/frame). */
static void test_frame_of_4000_keys_survives_ring(void)
{
    enum { NKEYS = 4000 };
    rsx_vc_sight_ring* r = calloc(1, sizeof *r);
    uint64_t* keys = calloc(NKEYS, sizeof *keys);
    CHECK(r != NULL && keys != NULL);
    if (!r || !keys) { free(r); free(keys); return; }
    for (uint32_t i = 0; i < NKEYS; i++)
        keys[i] = rsx_vc_sight_sig(0x100000u + i * 0x40u, i, 1, i * 3u, 120u, 0, 119u);
    for (uint32_t i = 0; i < NKEYS; i++) CHECK(rsx_vc_sight_admit(r, keys[i]) == 0);   /* frame 1: all first */
    int admitted = 0;
    for (uint32_t i = 0; i < NKEYS; i++) admitted += rsx_vc_sight_admit(r, keys[i]);   /* frame 2 */
    CHECK(admitted >= 3000);     /* measured 3143 at 16384 slots; the 2048-slot ring gives 566 */
    free(keys);
    free(r);
}

/* A stream of one-shot meshes never reaches a second sighting, so none is admitted. */
static void test_one_shot_flood_admits_nothing(void)
{
    rsx_vc_sight_ring* r = calloc(1, sizeof *r);
    CHECK(r != NULL);
    if (!r) return;
    int admitted = 0;
    for (uint32_t i = 0; i < 20000u; i++) {
        const uint64_t s = rsx_vc_sight_sig(0x9000 + i, i * 7u, 0, i, 3, i, i + 2u);
        admitted += rsx_vc_sight_admit(r, s);
    }
    CHECK(admitted == 0);
    free(r);
}

/* A key drawn on consecutive sightings is admitted on the second, every time. */
static void test_immediate_repeat_admitted(void)
{
    rsx_vc_sight_ring* r = calloc(1, sizeof *r);
    CHECK(r != NULL);
    if (!r) return;
    int bad = 0;
    for (int i = 0; i < 50000; i++) {
        const uint64_t s = rsx_vc_sight_sig(rng(), rng(), (uint32_t)(rng() & 3), (uint32_t)rng(),
                                            (uint32_t)(rng() & 0xFFFF), (uint32_t)rng(), (uint32_t)rng());
        CHECK(s != 0);
        if (rsx_vc_sight_admit(r, s) != 0) bad++;
        if (rsx_vc_sight_admit(r, s) != 1) bad++;
    }
    CHECK(bad == 0);
    free(r);
}

static void test_epoch_rules(void)
{
    CHECK(rsx_vc_epoch_next(1u) == 2u);
    CHECK(rsx_vc_epoch_next(0xFFFFFFFFu) == 1u);   /* wraps past 0 */
    CHECK(rsx_vc_epoch_verified(0u, 0u) == 0);      /* a zeroed entry is never verified */
    CHECK(rsx_vc_epoch_verified(0u, 1u) == 0);
    CHECK(rsx_vc_epoch_verified(1u, 1u) == 1);      /* verified this epoch: skip the hash */
    CHECK(rsx_vc_epoch_verified(1u, 2u) == 0);      /* a flip or invalidate moved the epoch */
}

/* The backend's sequence: an entry verified in epoch E skips the hash until the epoch moves; a frame
 * flip or a vertex-cache invalidate (seq change) moves it, and then the entry is hashed again. */
static void test_epoch_skip_and_invalidation(void)
{
    uint32_t epoch = 1, seen = 0, verified = 0;
    volatile uint32_t inval_seq = 0;
    int hashes = 0;
    /* hash-or-skip, as vc_check does */
#define LOOKUP() do { if (!rsx_vc_epoch_verified(verified, epoch)) { hashes++; verified = epoch; } } while (0)
    /* poll, as vc_sync_poll does */
#define POLL() do { if (inval_seq != seen) { seen = inval_seq; epoch = rsx_vc_epoch_next(epoch); } } while (0)

    POLL(); LOOKUP();           /* first use: hashed */
    POLL(); LOOKUP();           /* same epoch: skipped */
    POLL(); LOOKUP();
    CHECK(hashes == 1);
    epoch = rsx_vc_epoch_next(epoch);   /* frame flip */
    POLL(); LOOKUP();
    CHECK(hashes == 2);
    inval_seq++;                /* 0x1714 seen by the dispatcher */
    POLL(); LOOKUP();           /* the lookup after the invalidate hashes again */
    CHECK(hashes == 3);
    POLL(); LOOKUP();
    CHECK(hashes == 3);
#undef LOOKUP
#undef POLL
}

/* Every method the table claims, and every one it does not, against the reference. */
static void test_acts_table_exhaustive(void)
{
    int table_count = 0;
    for (uint32_t i = 0; i < 2048u; i++) {
        const uint32_t m = i << 2;
        const int want = ref_gcm_3d_acts(m);
        const int got = rsx_gcm_acts_lookup(m);
        CHECK(got == want);          /* table answers, bit-identical */
        if (want) table_count++;
    }
    CHECK(table_count == 9);         /* the nine methods in rsx_gcm_acts.h */
    /* Values the table does not answer go to the function: -1 for each. */
    CHECK(rsx_gcm_acts_lookup(0x0001u) == -1);
    CHECK(rsx_gcm_acts_lookup(0x0002u) == -1);
    CHECK(rsx_gcm_acts_lookup(0x0003u) == -1);
    CHECK(rsx_gcm_acts_lookup(0x2000u) == -1);
    CHECK(rsx_gcm_acts_lookup(0xFFFFFFFCu) == -1);
}


/* Round 39 (Task 2): the constant slots a program reads, from its HLSL. The cbuffer declaration is not a read. */
static void test_vp_const_slots(void)
{
    static const char decl_only[] =
        "cbuffer VPConst : register(b0) {\n    float4 vp_c[512];\n    float4 vp_posscale;\n}\n"
        "float4 _p = float4(dot(vp_c[0], input.a0), 0, 0, 0);\n";
    CHECK(rsx_vp_const_slots_needed(decl_only) == 4);          /* reads c0 only: floor of 4 */
    static const char rd_high[] = "float4 r = vp_c[300] + vp_c[17];\n float4 q = vp_c[260];";
    CHECK(rsx_vp_const_slots_needed(rd_high) == 301);          /* highest literal 300 */
    static const char rd_last[] = "x = vp_c[511];";
    CHECK(rsx_vp_const_slots_needed(rd_last) == 512);
    static const char rd_rel[] = "x = vp_c[(12u + a0.x) & 511u] + vp_c[2];";
    CHECK(rsx_vp_const_slots_needed(rd_rel) == 512);           /* relative: the whole bank */
    static const char rd_idx[] = "x = vp_c[5]; y = vp_c[ 9 ];";
    CHECK(rsx_vp_const_slots_needed(rd_idx) == 512);           /* space after the bracket: not classified, copy all */
    CHECK(rsx_vp_const_slots_needed("") == 4);
    CHECK(rsx_vp_const_slots_needed(NULL) == 512);
    static const char rd_dup[] = "vp_c[3] vp_c[3] vp_c[7] vp_c[7]";
    CHECK(rsx_vp_const_slots_needed(rd_dup) == 8);
}

/* Round 54 (TASK 4A): rsx_vc_stagger_skip. 1 = skip the sample hash this frame, 0 = full check. */
static void test_stagger_skip(void)
{
    /* kind 0 is never staggered, whatever the stable count or mask */
    for (uint32_t st = 0; st < 256; st++)
        for (uint32_t f = 0; f < 16; f++)
            CHECK(rsx_vc_stagger_skip(0u, st, 3u, f, 15u) == 0);
    /* stable 0..3: not yet stable, always a full check */
    for (uint32_t st = 0; st < 4; st++)
        for (uint32_t f = 0; f < 16; f++)
            CHECK(rsx_vc_stagger_skip(2u, st, 3u, f, 15u) == 0);
    /* stable 4..7: mask min(stable_mask, 7). With 15 that is one full check in 8 */
    for (uint32_t st = 4; st < 8; st++) {
        int full = 0;
        for (uint32_t f = 0; f < 64; f++) full += rsx_vc_stagger_skip(1u, st, 0u, f, 15u) == 0;
        CHECK(full == 8);
        CHECK(rsx_vc_stagger_skip(1u, st, 0u, 0u, 15u) == 0);     /* (0+0)&7 == 0: full check */
        CHECK(rsx_vc_stagger_skip(1u, st, 0u, 1u, 15u) == 1);     /* skip */
        CHECK(rsx_vc_stagger_skip(1u, st, 0u, 8u, 15u) == 0);     /* 8&7 == 0: full again */
        int full7 = 0;
        for (uint32_t f = 0; f < 64; f++) full7 += rsx_vc_stagger_skip(1u, st, 0u, f, 7u) == 0;
        CHECK(full7 == 8);
        int full3 = 0;
        for (uint32_t f = 0; f < 64; f++) full3 += rsx_vc_stagger_skip(1u, st, 0u, f, 3u) == 0;
        CHECK(full3 == 16);                                        /* min(3,7)=3: one in 4 */
        for (uint32_t f = 0; f < 64; f++) CHECK(rsx_vc_stagger_skip(1u, st, 0u, f, 0u) == 0);
    }
    /* stable >= 8: the mask itself. 15 -> one in 16, 7 -> one in 8, 0 -> stagger off */
    for (uint32_t st = 8; st < 256; st += 37) {
        int full = 0;
        for (uint32_t f = 0; f < 64; f++) full += rsx_vc_stagger_skip(1u, st, 0u, f, 15u) == 0;
        CHECK(full == 4);
        int full7 = 0;
        for (uint32_t f = 0; f < 64; f++) full7 += rsx_vc_stagger_skip(1u, st, 0u, f, 7u) == 0;
        CHECK(full7 == 8);
        for (uint32_t f = 0; f < 64; f++) CHECK(rsx_vc_stagger_skip(1u, st, 0u, f, 0u) == 0);
    }
    /* 1 in 16 exactly over 64 frames, for every slot, with the slot index moving the phase */
    for (uint32_t slot = 0; slot < 32; slot++) {
        int full = 0;
        for (uint32_t f = 0; f < 64; f++) {
            const int skip = rsx_vc_stagger_skip(1u, 8u, slot, f, 15u);
            full += skip == 0;
            CHECK(skip == (((slot + f) & 15u) != 0u));
        }
        CHECK(full == 4);
    }
    /* stable 8+ does not fall back to the 1-in-8 rate */
    CHECK(rsx_vc_stagger_skip(1u, 8u, 0u, 8u, 15u) == 1);
    CHECK(rsx_vc_stagger_skip(1u, 8u, 1u, 15u, 15u) == 0);         /* (1+15)&15 == 0 */
}

int main(void)
{
    test_admit_second_sighting();
    test_eviction_by_same_slot();
    test_one_shot_flood_admits_nothing();
    test_frame_of_4000_keys_survives_ring();
    test_vp_const_slots();
    test_immediate_repeat_admitted();
    test_epoch_rules();
    test_epoch_skip_and_invalidation();
    test_acts_table_exhaustive();
    test_stagger_skip();
    printf("test_vc_policy: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
