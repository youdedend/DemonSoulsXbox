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
    const uint32_t ia = (uint32_t)((a * 0x9e3779b97f4a7c15ull) >> 53);
    for (;;) {
        const uint64_t b = rsx_vc_sight_sig(rng(), rng(), (uint32_t)(rng() & 3), (uint32_t)rng(),
                                            (uint32_t)(rng() & 0xFFFF), (uint32_t)rng(), (uint32_t)rng());
        if (b != a && (uint32_t)((b * 0x9e3779b97f4a7c15ull) >> 53) == ia) return b;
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

int main(void)
{
    test_admit_second_sighting();
    test_eviction_by_same_slot();
    test_one_shot_flood_admits_nothing();
    test_immediate_repeat_admitted();
    test_epoch_rules();
    test_epoch_skip_and_invalidation();
    test_acts_table_exhaustive();
    printf("test_vc_policy: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
