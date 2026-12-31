/* Co-op join codes: see ds_joincode.h. */
#include "ds_joincode.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* Never reorder or change: a code made by one version must mean the same address to every other version. */
static const char* const WORDS[256] = {
    "acorn", "actor", "adult", "album", "alien", "alley", "amber", "anchor", "angel", "ankle", "apple", "apron",
    "arena", "armor", "arrow", "atlas", "attic", "autumn", "bacon", "badge", "bagel", "baker", "bamboo", "banjo",
    "barrel", "basin", "beach", "berry", "bison", "blade", "bloom", "board", "bonus", "booth", "bottle", "bread",
    "brick", "bronze", "brush", "bubble", "bucket", "bugle", "butter", "cabin", "cactus", "camel", "candle", "carpet",
    "castle", "cedar", "cello", "chalk", "cherry", "chief", "circle", "clock", "cobra", "comet", "copper", "coral",
    "cotton", "cougar", "crayon", "cricket", "crown", "crystal", "cuckoo", "cupcake", "curtain", "daisy", "dancer", "delta",
    "denim", "desert", "diamond", "dinner", "dolphin", "donkey", "dragon", "dream", "drum", "eagle", "earth", "echo",
    "eclipse", "elbow", "ember", "emerald", "engine", "falcon", "feather", "fern", "fiddle", "finch", "flame", "flute",
    "fog", "forest", "fossil", "fox", "frost", "fudge", "galaxy", "garden", "gecko", "ghost", "giant", "ginger",
    "glacier", "globe", "goat", "gold", "gorilla", "grape", "guitar", "hammer", "harbor", "hawk", "hazel", "helmet",
    "hero", "hippo", "hockey", "honey", "hornet", "hotel", "husky", "iceberg", "igloo", "indigo", "island", "ivory",
    "jacket", "jaguar", "jelly", "jewel", "jigsaw", "jungle", "kayak", "kettle", "kite", "koala", "ladder", "lagoon",
    "lake", "lantern", "lemon", "leopard", "lettuce", "lily", "lion", "lizard", "lobster", "lotus", "magnet", "mango",
    "maple", "marble", "meadow", "melon", "mirror", "mitten", "monkey", "moon", "motor", "muffin", "mushroom", "nectar",
    "needle", "nest", "noodle", "nutmeg", "oak", "oasis", "ocean", "olive", "onion", "orbit", "orchid", "otter",
    "owl", "oyster", "paddle", "panda", "paper", "parrot", "peach", "pebble", "pencil", "pepper", "piano", "pickle",
    "pigeon", "pillow", "pirate", "planet", "plum", "pocket", "polar", "pony", "poppy", "potato", "prism", "puffin",
    "pumpkin", "puzzle", "quail", "quilt", "rabbit", "radar", "rainbow", "raven", "rhino", "ribbon", "river", "robin",
    "rocket", "rose", "ruby", "saddle", "salmon", "sandal", "saturn", "scarf", "seal", "shark", "shell", "silver",
    "sketch", "sled", "snail", "spider", "spoon", "squid", "statue", "stone", "sugar", "summer", "sunset", "swan",
    "tablet", "tango", "temple", "thunder", "tiger", "tomato", "topaz", "torch", "tulip", "turtle", "umbrella", "unicorn",
    "valley", "velvet", "violin", "vulture",
};

const char* ds_joincode_word(unsigned n) { return n < 256 ? WORDS[n] : ""; }

int ds_joincode_encode(const char* ipv4, char* out, unsigned cap)
{
    unsigned b[4];
    char tail;
    if (!ipv4 || sscanf(ipv4, "%u.%u.%u.%u%c", &b[0], &b[1], &b[2], &b[3], &tail) != 4) return 0;
    for (int i = 0; i < 4; i++) if (b[i] > 255) return 0;
    const int n = snprintf(out, cap, "%s-%s-%s-%s", WORDS[b[0]], WORDS[b[1]], WORDS[b[2]], WORDS[b[3]]);
    return n > 0 && (unsigned)n < cap;
}

static int word_index(const char* w, size_t len)
{
    if (len < 3) return -1;
    for (int i = 0; i < 256; i++) {
        const size_t wl = strlen(WORDS[i]);
        if (len <= wl && strncmp(WORDS[i], w, len) == 0) return i;   /* the word, or a prefix of 3+ letters */
    }
    return -1;
}

int ds_joincode_decode(const char* in, char* ipv4_out, unsigned cap)
{
    if (!in) return 0;
    char words[4][16];
    int n = 0;
    size_t len = 0;
    for (const char* p = in;; p++) {
        const char ch = *p;
        if (ch && isalpha((unsigned char)ch)) {
            if (n == 4 || len >= sizeof words[0] - 1) return 0;   /* five words or a long one: not a code */
            words[n][len++] = (char)tolower((unsigned char)ch);
            continue;
        }
        if (ch && !strchr("- _,\t", ch)) return 0;   /* a digit, '.', ':' or the like: an address or a host name */
        if (len) { words[n][len] = 0; n++; len = 0; }
        if (!ch) break;
    }
    if (n != 4) return 0;
    int b[4], known = 0;
    for (int i = 0; i < 4; i++) {
        b[i] = word_index(words[i], strlen(words[i]));
        known += b[i] >= 0;
    }
    /* three code words and one that is not: a typo. Fewer: a host name made of four words ("big-red-gaming-pc") */
    if (known < 4) return known >= 3 ? -1 : 0;
    const int k = snprintf(ipv4_out, cap, "%d.%d.%d.%d", b[0], b[1], b[2], b[3]);
    return k > 0 && (unsigned)k < cap ? 1 : 0;
}

#ifdef DS_JOINCODE_MAIN
/* self-test: every byte round-trips, prefixes and separators work, addresses are left alone */
int main(void)
{
    char code[96], ip[32];
    int bad = 0;
    for (unsigned v = 0; v < 256; v++) {
        char a[32];
        snprintf(a, sizeof a, "%u.%u.%u.%u", v, 255 - v, (v * 7) & 255, (v * 13 + 5) & 255);
        if (!ds_joincode_encode(a, code, sizeof code) || ds_joincode_decode(code, ip, sizeof ip) != 1 || strcmp(a, ip))
            { printf("FAIL %s -> %s -> %s\n", a, code, ip); bad++; }
    }
    const struct { const char* in; int rc; const char* ip; } t[] = {
        {"amber-tiger-lake-moon", 1, 0}, {"AMBER Tiger lake moon", 1, 0}, {"amb tig_lak,moo", 1, 0},
        {"my-pc.example.com", 0, 0}, {"a-b-c-d", 0, 0}, {"big-red-gaming-pc", 0, 0}, {"amber.tiger.lake.moon", 0, 0},
        {"192.168.1.20", 0, 0}, {"host.example:36100", 0, 0}, {"amber-tiger-lake", 0, 0},
        {"amber-tiger-lake-moon-oak", 0, 0}, {"amber-tiger-lake-zzz", -1, 0}, {"am-tiger-lake-moon", -1, 0},
        {"amber-zzz-lake-qqq", 0, 0},
    };
    char ref[32] = "";
    ds_joincode_decode("amber-tiger-lake-moon", ref, sizeof ref);
    for (auto& c : t) {
        const int rc = ds_joincode_decode(c.in, ip, sizeof ip);
        if (rc != c.rc || (rc == 1 && strcmp(ip, ref))) { printf("FAIL decode '%s' -> %d %s\n", c.in, rc, rc == 1 ? ip : ""); bad++; }
    }
    printf("%s (amber-tiger-lake-moon = %s)\n", bad ? "FAILED" : "PASS", ref);
    return bad != 0;
}
#endif
