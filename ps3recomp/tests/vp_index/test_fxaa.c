/* Host ASan/UBSan check for the DES_AA=fxaa path (rsx_post.h, Round 28).
 * Build & run (not part of CMake):
 *   gcc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *       -Ips3recomp/libs/video -o test_fxaa ps3recomp/tests/vp_index/test_fxaa.c -lm && ./test_fxaa
 * Checks:
 *   - DES_AA parses to FXAA only for "fxaa" / "FXAA"; unset, empty, "off", and unknown values are off;
 *   - the fullscreen-triangle vertex shader uses SV_VertexID and SV_Position;
 *   - the FXAA pixel shader (composed from the FXAA core) binds t0/s0, returns SV_Target, and contains
 *     the quality-12 edge search, the edge thresholds and the sub-pixel trim;
 *   - no pipeline library or completed-value query, and balanced brackets, in both shaders. */
#include <stdio.h>
#include <string.h>
#include "rsx_post.h"

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static int has(const char* hay, const char* needle) { return strstr(hay, needle) != NULL; }

static int count_char(const char* s, char c)
{
    int n = 0;
    for (; *s; s++) if (*s == c) n++;
    return n;
}

static char fxaa_ps[16384];

int main(void)
{
    CHECK(rsx_post_parse_aa(NULL) == 0);
    CHECK(rsx_post_parse_aa("") == 0);
    CHECK(rsx_post_parse_aa("off") == 0);
    CHECK(rsx_post_parse_aa("msaa") == 0);
    CHECK(rsx_post_parse_aa("1") == 0);
    CHECK(rsx_post_parse_aa("fxaa") == 1);
    CHECK(rsx_post_parse_aa("FXAA") == 1);

    CHECK(has(RSX_POST_VS, "SV_VertexID") && has(RSX_POST_VS, "SV_Position"));
    CHECK(has(RSX_POST_VS, "float4 main("));
    CHECK(strlen(RSX_POST_VS) == sizeof RSX_POST_VS - 1);

    const size_t n = rsx_post_compose_ps(fxaa_ps, sizeof fxaa_ps, RSX_POST_V_FXAA);
    CHECK(n > 0 && n == strlen(fxaa_ps));
    CHECK(has(fxaa_ps, "Texture2D<float4> src : register(t0)"));
    CHECK(has(fxaa_ps, "SamplerState lin : register(s0)"));
    CHECK(has(fxaa_ps, "float4 main(float4 pos : SV_Position) : SV_Target"));
    CHECK(has(fxaa_ps, "src.GetDimensions(w, h)"));
    CHECK(has(fxaa_ps, "float4 FxaaTap(float4 pos) {"));
    CHECK(has(fxaa_ps, "[loop] for (int i = 2; i < 12; i++)"));          /* FXAA quality-12 search */
    CHECK(has(fxaa_ps, "if (range < max(0.0312, rangeMax * 0.125))"));  /* edge thresholds */
    CHECK(has(fxaa_ps, "* 0.75;"));                                       /* sub-pixel trim */
    CHECK(!has(fxaa_ps, "PipelineLibrary") && !has(fxaa_ps, "GetCompletedValue"));

    CHECK(count_char(RSX_POST_VS, '{') == count_char(RSX_POST_VS, '}'));
    CHECK(count_char(RSX_POST_VS, '(') == count_char(RSX_POST_VS, ')'));
    CHECK(count_char(fxaa_ps, '{') == count_char(fxaa_ps, '}'));
    CHECK(count_char(fxaa_ps, '(') == count_char(fxaa_ps, ')'));
    CHECK(count_char(fxaa_ps, '[') == count_char(fxaa_ps, ']'));

    printf("%s: %d checks, %d failures\n", __FILE__, checks, fails);
    return fails != 0;
}
