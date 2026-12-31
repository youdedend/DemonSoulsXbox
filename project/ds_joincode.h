/* Co-op join codes (docs/COOP.md): the host's internet address as four easy words, e.g. "amber-tiger-lake-moon".
 * Each word is one byte of the IPv4 address (256 words, each with its own first three letters), so no server is
 * needed to look a code up: the joiner's game turns it back into the address. Plain C API: the game
 * (ds_coop.cpp), and the Windows and Mac launchers use it; linux/native/launcher.py has the same list in Python. */
#ifndef DS_JOINCODE_H
#define DS_JOINCODE_H
#ifdef __cplusplus
extern "C" {
#endif

/* "a.b.c.d" -> "word-word-word-word". 1 on success. */
int ds_joincode_encode(const char* ipv4, char* out, unsigned cap);

/* A code (any case; words separated by '-', ' ', '_' or ','; a word may be given by its first three letters)
 * -> "a.b.c.d". 1 when `in` is a code; 0 when it is not (an address or a host name -- anything with a '.', digit or
 * ':', or four words of which fewer than three are code words -- use it as it is); -1 when three of four words are
 * code words and one is not (a typo). */
int ds_joincode_decode(const char* in, char* ipv4_out, unsigned cap);

/* The word for byte n (0-255), for tests and for the Python launcher's copy of the list. */
const char* ds_joincode_word(unsigned n);

#ifdef __cplusplus
}
#endif
#endif
