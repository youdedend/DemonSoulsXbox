/* Host ASan/UBSan check for the DES_AA=fxaa header (rsx_fxaa.h).
 * Build & run (not part of CMake):
 *   gcc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *       -Ips3recomp/libs/video -o test_fxaa ps3recomp/tests/vp_index/test_fxaa.c && ./test_fxaa
 * Checks:
 *   - DES_AA parses to FXAA only for "fxaa" / "FXAA"; unset, empty, "off", and unknown values are off (the default);
 *   - the vertex shader is a SV_VertexID fullscreen triangle with SV_Position;
 *   - the pixel shader binds the source at t0 and the static sampler at s0, returns SV_Target, and
 *     contains the FXAA edge loop;
 *   - both shader strings are complete C strings with balanced brackets (the D3DCompile text is what the
 *     backend hands over, so a truncated or unbalanced string would only fail on device). */
#include <stdio.h>
#include <string.h>
#include "rsx_fxaa.h"

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static int has(const char* hay, const char* needle) { return strstr(hay, needle) != NULL; }

/* Count of c in s (the shader is ASCII, so bytes are characters). */
static int count_char(const char* s, char c)
{
    int n = 0;
    for (; *s; s++) if (*s == c) n++;
    return n;
}

int main(void)
{
    /* DES_AA parser: the default and every non-"fxaa" value is off */
    CHECK(rsx_fxaa_parse(NULL) == 0);
    CHECK(rsx_fxaa_parse("") == 0);
    CHECK(rsx_fxaa_parse("off") == 0);
    CHECK(rsx_fxaa_parse("msaa") == 0);
    CHECK(rsx_fxaa_parse("1") == 0);
    CHECK(rsx_fxaa_parse("fxaa") == 1);
    CHECK(rsx_fxaa_parse("FXAA") == 1);

    /* vertex shader: fullscreen triangle from the vertex id */
    CHECK(has(RSX_FXAA_VS, "SV_VertexID") && has(RSX_FXAA_VS, "SV_Position"));
    CHECK(has(RSX_FXAA_VS, "float4 main("));
    CHECK(strlen(RSX_FXAA_VS) == sizeof RSX_FXAA_VS - 1);

    /* pixel shader: bindings and entry point the backend relies on */
    CHECK(has(RSX_FXAA_PS, "Texture2D<float4> src : register(t0)"));
    CHECK(has(RSX_FXAA_PS, "SamplerState lin : register(s0)"));
    CHECK(has(RSX_FXAA_PS, "float4 main(float4 pos : SV_Position) : SV_Target"));
    CHECK(has(RSX_FXAA_PS, "src.GetDimensions(w, h)"));
    CHECK(has(RSX_FXAA_PS, "[loop] for (int i = 2; i < 12; i++)"));   /* FXAA quality-12 search */
    CHECK(has(RSX_FXAA_PS, "if (range < max(0.0312, rangeMax * 0.125))"));   /* edge thresholds */
    CHECK(has(RSX_FXAA_PS, "* 0.75;"));                                  /* sub-pixel trim */
    CHECK(strlen(RSX_FXAA_PS) == sizeof RSX_FXAA_PS - 1);

    /* no pipeline library or completed-value query anywhere in the shader text */
    CHECK(!has(RSX_FXAA_PS, "PipelineLibrary") && !has(RSX_FXAA_PS, "GetCompletedValue"));

    /* brackets balance in both shaders */
    CHECK(count_char(RSX_FXAA_VS, '{') == count_char(RSX_FXAA_VS, '}'));
    CHECK(count_char(RSX_FXAA_VS, '(') == count_char(RSX_FXAA_VS, ')'));
    CHECK(count_char(RSX_FXAA_PS, '{') == count_char(RSX_FXAA_PS, '}'));
    CHECK(count_char(RSX_FXAA_PS, '(') == count_char(RSX_FXAA_PS, ')'));
    CHECK(count_char(RSX_FXAA_PS, '[') == count_char(RSX_FXAA_PS, ']'));

    printf("%s: %d checks, %d failures\n", __FILE__, checks, fails);
    return fails != 0;
}
