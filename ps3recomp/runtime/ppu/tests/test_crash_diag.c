/* Host test for ppu_crash_diag_format (Round 55, Task 1A). Build with ASan+UBSan and -Werror. */
#include <stdio.h>
#include <string.h>
#include "../ppu_crash_diag.h"

static int fails;
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", msg); fails++; } } while (0)

int main(void)
{
    char buf[256];
    const uint32_t r[4] = { 0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u };
    int n = ppu_crash_diag_format(buf, sizeof buf, 1, 7, 0x00821000ull, 0x00821234ull, r, (const void*)0x1000, "func_00821000+0x10");
    CHECK(n > 0, "ctx line returned 0");
    CHECK((size_t)n == strlen(buf), "return value != strlen");
    CHECK(strstr(buf, "guest_tid=7") != NULL, "missing guest_tid");
    CHECK(strstr(buf, "cia=0x00821000") != NULL, "missing cia");
    CHECK(strstr(buf, "lr=0x00821234") != NULL, "missing lr");
    CHECK(strstr(buf, "r3=0x11111111") != NULL && strstr(buf, "r6=0x44444444") != NULL, "missing r3..r6");
    CHECK(strstr(buf, "caller=func_00821000+0x10") != NULL, "missing caller");
    CHECK(strstr(buf, "vm_base=") != NULL, "missing vm_base");

    n = ppu_crash_diag_format(buf, sizeof buf, 0, 0, 0, 0, r, (const void*)0x2000, "ignored");
    CHECK(n > 0, "none line returned 0");
    CHECK(strncmp(buf, "guest=none vm_base=", 19) == 0, "no-context form wrong");
    CHECK(strstr(buf, "ignored") == NULL, "no-context form leaked caller");

    /* Truncation: a tiny buffer must stay NUL-terminated and report what was kept. */
    char small[12];
    n = ppu_crash_diag_format(small, sizeof small, 1, 1, 2, 3, r, NULL, "x");
    CHECK(n == (int)strlen(small) && n <= (int)sizeof small - 1, "truncated return/termination wrong");

    /* Bad arguments return 0 and never write. */
    CHECK(ppu_crash_diag_format(NULL, 10, 1, 0, 0, 0, r, NULL, "x") == 0, "NULL out not rejected");
    CHECK(ppu_crash_diag_format(buf, 0, 1, 0, 0, 0, r, NULL, "x") == 0, "zero cap not rejected");

    /* Null caller pointer falls back to "?". */
    n = ppu_crash_diag_format(buf, sizeof buf, 1, 0, 0, 0, r, NULL, NULL);
    CHECK(strstr(buf, "caller=?") != NULL, "null caller not defaulted");

    if (fails) { fprintf(stderr, "test_crash_diag: %d failure(s)\n", fails); return 1; }
    printf("test_crash_diag PASS\n");
    return 0;
}
