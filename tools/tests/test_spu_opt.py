"""Unit tests for tools/spu_opt.py (post-lift SPU optimizer). Synthetic trees only; no lifted game code."""

import contextlib
import hashlib
import io
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent
sys.path.insert(0, str(TOOLS))

import spu_opt  # noqa: E402

HERE_TESTS = Path(__file__).resolve().parent

COUNT_RE = re.compile(
    r"^spu_opt: files=\d+ lr_wait=\d+ dispq_wait=\d+ wrch_light=\d+ synth2_ramp=\d+ synth2_mix=\d+ "
    r"synth2_resample=\d+ synth2_clear=\d+ poll_wait=\d+ dispq_native=\d+(?: dispq_skip=[a-z_A-Z0-9]+)?$")
ZERO = {"lr_wait": 0, "dispq_wait": 0, "wrch_light": 0, "synth2_ramp": 0, "synth2_mix": 0, "synth2_resample": 0,
        "synth2_clear": 0, "poll_wait": 0, "dispq_native": 0}

# Names as spu_program_pipeline.py makes them: spu_ + sha256 of the image.
SHA_SYNTH = "spu_" + hashlib.sha256(b"synth2").hexdigest()
SHA_DISPATCH = "spu_" + hashlib.sha256(b"dispatch").hexdigest()
SHA_HAVOK = ["spu_" + hashlib.sha256(f"havok{i}".encode()).hexdigest() for i in range(6)]
SHA_OTHER = "spu_" + hashlib.sha256(b"other").hexdigest()

HEADER = '#pragma once\n#include "spu_context.h"\n'  # build_spu_workloads.py: bare include

SYNTH_BODY = """#include "spu_helpers.h"
#include "spu_recomp.h"
void spu_func_00002000(spu_context* ctx) {
loc_00002C20:
    ctx->gpr[8] = spu_ls_read32(ctx, 4);
loc_000063C8:
    ctx->gpr[9] = spu_ls_read128(ctx, 16);
}
"""

# Fix 59: the byte-clear loop at 00000AC4 (the lifted loop label sits after the prologue).
CLEAR_BODY = """#include "spu_helpers.h"
#include "spu_recomp.h"
void spu_func_00000AC4(spu_context* ctx) {
    ctx->gpr[6] = spu_ai(ctx->gpr[6], 1);
loc_00000AC4:
    ctx->gpr[5] = spu_ai(ctx->gpr[5], 1);
    if (ctx->gpr[5]._u32[0] != 112) goto loc_00000AC4;
}
"""

# The 1090 resampler entry (spu_func_00001090 in the real image): its first statement is the lifted shli of r88.
SYNTH_1090_BODY = SYNTH_BODY + """void spu_func_00001090(spu_context* ctx) {
    ctx->gpr[23] = spu_shli(ctx->gpr[88], 2);
    ctx->gpr[8] = spu_a(ctx->gpr[23], ctx->gpr[90]);
}
"""

def havok_body(pc, goto=False):
    """Round 58: a Fix 144 read whose back-edge targets pc, as SPU_DIRECT(...) or, when the chunk is merged, goto loc_."""
    edge = f"    goto loc_{pc:08X};" if goto else f"    SPU_DIRECT(ctx, 0x{pc:X}, spu_func_{pc:08X});"
    return ('#include "spu_recomp.h"\nvoid spu_func_00000100(spu_context* ctx) {\n'
            '    ctx->gpr[28] = spu_rdch(ctx, SPU_RdEventStat);\n'
            '    spu_wrch(ctx, SPU_WrEventAck, ctx->gpr[28]);\n'
            f'{edge}\n'
            '    ctx->gpr[3] = spu_rdch(ctx, MFC_RdAtomicStat);\n}\n')


HAVOK_BODY = havok_body(0x1781C)     # hkpIntegrate: site 0

# A decoy: the same RdEventStat read without the ack and the SPU_DIRECT that make the Fix 144 site.
HAVOK_DECOY = """#include "spu_recomp.h"
void spu_func_00000300(spu_context* ctx) {
    ctx->gpr[28] = spu_rdch(ctx, SPU_RdEventStat);
    ctx->gpr[4] = spu_rdch(ctx, 29);
}
"""

DISPATCH_BODY = """#include "spu_recomp.h"
void spu_func_00005120(spu_context* ctx) {
    ctx->gpr[2] = spu_rdch(ctx, SPU_RdEventStat);
    spu_wrch(ctx, SPU_WrEventAck, ctx->gpr[5]);
    ctx->gpr[6] = spu_il(180);
    spu_wrch(ctx, MFC_Cmd, ctx->gpr[6]);
    ctx->gpr[2] = spu_rdch(ctx, MFC_RdAtomicStat);
    spu_wrch(ctx, SPU_WrOutMbox, ctx->gpr[6]);
}
void spu_func_00000900(spu_context* ctx) {
    ctx->gpr[2] = spu_rdch(ctx, SPU_RdEventStat);
    spu_wrch(ctx, SPU_WrEventAck, ctx->gpr[5]);
    ctx->gpr[6] = spu_il(181);
    spu_wrch(ctx, MFC_Cmd, ctx->gpr[6]);
    ctx->gpr[2] = spu_rdch(ctx, MFC_RdAtomicStat);
}
"""

# Fix 145 through the loc_ label: the read is within 6 lines of the label.
DISPATCH_LABEL_BODY = """#include "spu_recomp.h"
void spu_func_00004000(spu_context* ctx) {
loc_00005120:
    ctx->gpr[7] = spu_ls_read32(ctx, 4);
    ctx->gpr[2] = spu_rdch(ctx, SPU_RdEventStat);
    spu_wrch(ctx, SPU_WrEventAck, ctx->gpr[5]);
}
"""


# Fix 245: the Havok ticket-lock back-edge, as the lifter emits it (four statements; the branch is the last).
POLL_BODY = """#include "spu_recomp.h"
void spu_func_00000500(spu_context* ctx) {
loc_00000510:
    ctx->gpr[33] = spu_ai(ctx->gpr[7], 14);
    ctx->gpr[31] = spu_rotqby(ctx->gpr[32], ctx->gpr[33]);
    ctx->gpr[30] = spu_ceqh(ctx->gpr[31], ctx->gpr[14]);
    if (ctx->gpr[30]._u16[0] == 0) goto loc_00000510;
    ctx->gpr[2] = spu_rdch(ctx, MFC_RdAtomicStat);
}
"""

# A decoy: the same ai, but the compare reads another register, so it is not the ticket lock.
POLL_DECOY = POLL_BODY.replace("spu_ceqh(ctx->gpr[31], ctx->gpr[14])", "spu_ceqh(ctx->gpr[31], ctx->gpr[15])")


def write(path: Path, text: str):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def registry_line(sha, func="spu_func_00000000", extra="0"):
    return f'    spu_workload_register_img(0x0123456789ABCDEFULL, {func}, {extra}, "{sha}");\n'


def make_tree(root: Path, images, registry_lines=None):
    """A lifted tree: one spu_workloads.c (when registry_lines is given) plus one directory per image."""
    if registry_lines is not None:
        write(root / "spu_workloads.c", "/* registry */\n" + "".join(registry_lines))
    for name, body in images.items():
        write(root / name / "spu_recomp.h", HEADER)
        write(root / name / "spu_recomp.c", body)
    return root


def snapshot(root: Path):
    out = {}
    for p in sorted(root.rglob("*")):
        if p.is_file():
            out[p.relative_to(root).as_posix()] = hashlib.sha256(p.read_bytes()).hexdigest()
    return out


def read(root: Path, name: str) -> str:
    return (root / name / "spu_recomp.c").read_text()


class SpuOptTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.mkdtemp(prefix="spu_opt_test_")
        self.tmp = Path(self._tmp)

    def tearDown(self):
        shutil.rmtree(self._tmp, ignore_errors=True)

    def _tree(self, images, registry=None, name="src"):
        return make_tree(self.tmp / name, images, registry)

    def _run(self, src, dst):
        return spu_opt.optimize(src, dst)

    # --- synth2: identified by the registry key, directory is a sha256 name -------------------------------

    def test_synth2_found_by_registry_key_with_sha256_directory(self):
        reg = [registry_line(SHA_SYNTH, "spu_func_00002000", "0x14139910"),
               registry_line(SHA_OTHER, "spu_func_00000000", "7")]
        src = self._tree({SHA_SYNTH: SYNTH_BODY, SHA_OTHER: SYNTH_BODY}, reg)
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual((c["synth2_ramp"], c["synth2_mix"]), (1, 1))
        text = read(dst, SHA_SYNTH)
        self.assertIn('#include "spu_synth2_fast.h"', text)  # bare include: empty prefix
        self.assertIn("loc_00002C20:\n    spu_synth2_ramp_passes(ctx);\n", text)   # after the label: a goto runs it
        self.assertNotIn("    spu_synth2_ramp_passes(ctx);\nloc_00002C20:", text)
        self.assertIn("    spu_synth2_mix_passes(ctx);\nloc_000063C8:", text)
        # the include lands after spu_helpers.h
        lines = text.split("\n")
        self.assertEqual(lines.index('#include "spu_synth2_fast.h"'), lines.index('#include "spu_helpers.h"') + 1)
        # the other image is not synth2: untouched
        self.assertEqual(read(src, SHA_OTHER), read(dst, SHA_OTHER))

    def test_synth2_keys_match_case_insensitively_and_by_decimal_id(self):
        reg = [registry_line(SHA_SYNTH, "spu_func_00002000", "336828688")]
        src = self._tree({SHA_SYNTH: SYNTH_BODY}, reg)
        c = self._run(src, self.tmp / "dst")
        self.assertEqual((c["synth2_ramp"], c["synth2_mix"]), (1, 1))

    def test_synth2_directory_name_fallback_without_registry(self):
        src = self._tree({"spu_0010_at_01818080": SYNTH_BODY, SHA_OTHER: SYNTH_BODY})
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual((c["synth2_ramp"], c["synth2_mix"]), (1, 1))
        self.assertIn("spu_synth2_ramp_passes(ctx);", read(dst, "spu_0010_at_01818080"))
        self.assertNotIn("spu_synth2", read(dst, SHA_OTHER))

    def test_synth2_function_header_anchors_when_no_label(self):
        body = ('#include "spu_helpers.h"\n'
                'void spu_func_00002C20(spu_context* ctx) {\n'
                '    ctx->gpr[8] = spu_ls_read32(ctx, 4);\n'
                '}\n'
                'void spu_func_000063C8(spu_context* ctx) {\n'
                '    ctx->gpr[9] = spu_ls_read128(ctx, 16);\n'
                '}\n')
        reg = [registry_line(SHA_SYNTH, "spu_func_00002C20", "0x14139910")]
        src = self._tree({SHA_SYNTH: body}, reg)
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual((c["synth2_ramp"], c["synth2_mix"]), (1, 1))
        text = read(dst, SHA_SYNTH)
        self.assertIn("void spu_func_00002C20(spu_context* ctx) {\n    spu_synth2_ramp_passes(ctx);\n", text)
        self.assertIn("void spu_func_000063C8(spu_context* ctx) {\n    spu_synth2_mix_passes(ctx);\n", text)

    def test_synth2_include_uses_the_context_prefix_of_the_image(self):
        src = self._tree({"spu_0010_at_01818080": SYNTH_BODY})
        write(src / "spu_0010_at_01818080" / "spu_recomp.h",
              '#pragma once\n#include "../../../runtime/spu/spu_context.h"\n')
        dst = self.tmp / "dst"
        self._run(src, dst)
        self.assertIn('#include "../../../runtime/spu/spu_synth2_fast.h"',
                      read(dst, "spu_0010_at_01818080"))

    # --- synth2 entry hooks after their labels (Round 52, Task 4) ------------------------------------------

    PREAMBLE = ("    if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) "
                "{ ctx->pc = 0x2C20; g_spu_trampoline_fn = spu_func_00002C20; return; }\n")
    RS_PREAMBLE = PREAMBLE.replace("0x2C20", "0x1090").replace("spu_func_00002C20", "spu_func_00001090")

    def _synth_counts(self, body):
        reg = [registry_line(SHA_SYNTH, "spu_func_00002000", "0x14139910")]
        src = self._tree({SHA_SYNTH: body}, reg)
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        return c, read(dst, SHA_SYNTH), dst, src

    def test_ramp_after_label_past_the_merged_chunk_preamble(self):
        body = ('#include "spu_helpers.h"\n'
                'void spu_func_00002000(spu_context* ctx) {\n'
                'loc_00002C20:\n' + self.PREAMBLE +
                '    ctx->gpr[8] = spu_ls_read32(ctx, 4);\n'
                '}\n')
        c, text, _, _ = self._synth_counts(body)
        self.assertEqual(c["synth2_ramp"], 1)
        self.assertIn("loc_00002C20:\n" + self.PREAMBLE + "    spu_synth2_ramp_passes(ctx);\n"
                      "    ctx->gpr[8] = spu_ls_read32(ctx, 4);\n", text)

    def test_ramp_label_inside_its_function_gets_one_call_not_two(self):
        body = ('#include "spu_helpers.h"\n'
                'void spu_func_00002C20(spu_context* ctx) {\n'
                'loc_00002C20:\n'
                '    ctx->gpr[8] = spu_ls_read32(ctx, 4);\n'
                '}\n')
        c, text, _, _ = self._synth_counts(body)
        self.assertEqual(c["synth2_ramp"], 1)
        self.assertEqual(text.count("spu_synth2_ramp_passes(ctx);"), 1)
        self.assertIn("loc_00002C20:\n    spu_synth2_ramp_passes(ctx);\n", text)
        self.assertNotIn("void spu_func_00002C20(spu_context* ctx) {\n    spu_synth2_ramp_passes", text)

    def test_ramp_label_outside_its_function_gets_the_header_too(self):
        body = ('#include "spu_helpers.h"\n'
                'void spu_func_00002C20(spu_context* ctx) {\n'
                '    ctx->gpr[8] = spu_ls_read32(ctx, 4);\n'
                '}\n'
                'void spu_func_00002000(spu_context* ctx) {\n'
                'loc_00002C20:\n'
                '    ctx->gpr[9] = spu_ls_read32(ctx, 8);\n'
                '}\n')
        c, text, _, _ = self._synth_counts(body)
        self.assertEqual(c["synth2_ramp"], 2)
        self.assertIn("void spu_func_00002C20(spu_context* ctx) {\n    spu_synth2_ramp_passes(ctx);\n", text)
        self.assertIn("loc_00002C20:\n    spu_synth2_ramp_passes(ctx);\n", text)

    def test_resample_after_label_past_preamble_and_header_when_label_is_elsewhere(self):
        body = (SYNTH_1090_BODY
                + 'void spu_func_00003000(spu_context* ctx) {\n'
                  'loc_00001090:\n' + self.RS_PREAMBLE +
                  '    ctx->gpr[9] = spu_a(ctx->gpr[9], ctx->gpr[9]);\n'
                  '}\n')
        c, text, _, _ = self._synth_counts(body)
        self.assertEqual(c["synth2_resample"], 2)
        self.assertIn("loc_00001090:\n" + self.RS_PREAMBLE + "    spu_synth2_resample_passes(ctx); /* SYNTH2_RESAMPLE */\n",
                      text)
        self.assertIn("void spu_func_00001090(spu_context* ctx) {\n"
                      "    spu_synth2_resample_passes(ctx); /* SYNTH2_RESAMPLE */\n", text)
        self.assertEqual(text.count("/* SYNTH2_RESAMPLE */"), 2)

    def test_resample_label_inside_fn_1090_gets_one_call(self):
        body = ('void spu_func_00001090(spu_context* ctx) {\n'
                '    ctx->gpr[23] = spu_shli(ctx->gpr[88], 2);\n'
                'loc_00001090:\n'
                '    ctx->gpr[8] = spu_a(ctx->gpr[23], ctx->gpr[90]);\n'
                '}\n')
        c, text, _, _ = self._synth_counts(body)
        self.assertEqual(c["synth2_resample"], 1)
        self.assertEqual(text.count("/* SYNTH2_RESAMPLE */"), 1)
        self.assertIn("loc_00001090:\n    spu_synth2_resample_passes(ctx); /* SYNTH2_RESAMPLE */\n", text)

    def test_entry_hooks_are_idempotent_and_the_counts_are_exact(self):
        body = ('#include "spu_helpers.h"\n'
                'void spu_func_00002000(spu_context* ctx) {\n'
                'loc_00002C20:\n' + self.PREAMBLE +
                '    ctx->gpr[8] = spu_ls_read32(ctx, 4);\n'
                'loc_00001090:\n' + self.RS_PREAMBLE +
                '    ctx->gpr[9] = spu_a(ctx->gpr[9], ctx->gpr[9]);\n'
                '}\n')
        reg = [registry_line(SHA_SYNTH, "spu_func_00002000", "0x14139910")]
        src = self._tree({SHA_SYNTH: body}, reg)
        first, second = self.tmp / "first", self.tmp / "second"
        c1 = self._run(src, first)
        self.assertEqual((c1["synth2_ramp"], c1["synth2_resample"]), (1, 1))
        c2 = self._run(first, second)
        self.assertEqual((c2["synth2_ramp"], c2["synth2_resample"]), (0, 0))
        self.assertEqual(snapshot(first), snapshot(second))

    # --- synth2 resampler: SYNTH2_RESAMPLE call first in spu_func_00001090 -------------------------------

    def test_resample_call_is_first_statement_of_fn_1090_and_nothing_returns(self):
        reg = [registry_line(SHA_SYNTH, "spu_func_00002000", "0x14139910")]
        src = self._tree({SHA_SYNTH: SYNTH_1090_BODY}, reg)
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["synth2_resample"], 1)
        text = read(dst, SHA_SYNTH)
        self.assertIn("void spu_func_00001090(spu_context* ctx) {\n"
                      "    spu_synth2_resample_passes(ctx); /* SYNTH2_RESAMPLE */\n"
                      "    ctx->gpr[23] = spu_shli(ctx->gpr[88], 2);\n", text)
        self.assertEqual(text.count("/* SYNTH2_RESAMPLE */"), 1)
        # the hook is a call only: no return statement is added anywhere
        self.assertNotIn("return", text)
        self.assertEqual(c["synth2_ramp"], 1)
        self.assertEqual(c["synth2_mix"], 1)
        self.assertIn('#include "spu_synth2_fast.h"', text)

    def test_resample_is_idempotent(self):
        reg = [registry_line(SHA_SYNTH, "spu_func_00002000", "0x14139910")]
        src = self._tree({SHA_SYNTH: SYNTH_1090_BODY}, reg)
        first = self.tmp / "first"
        second = self.tmp / "second"
        self._run(src, first)
        c2 = self._run(first, second)
        self.assertEqual(c2["synth2_resample"], 0)
        self.assertEqual(read(second, SHA_SYNTH).count("/* SYNTH2_RESAMPLE */"), 1)
        self.assertEqual(snapshot(first), snapshot(second))

    def test_resample_absent_without_fn_1090_or_outside_the_synth2_image(self):
        reg = [registry_line(SHA_SYNTH, "spu_func_00002000", "0x14139910")]
        src = self._tree({SHA_SYNTH: SYNTH_BODY, SHA_OTHER: SYNTH_1090_BODY}, reg)
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["synth2_resample"], 0)
        self.assertNotIn("SYNTH2_RESAMPLE", read(dst, SHA_SYNTH))
        self.assertNotIn("SYNTH2_RESAMPLE", read(dst, SHA_OTHER))
        self.assertEqual(read(src, SHA_OTHER), read(dst, SHA_OTHER))

    def test_resample_fallback_directory_name_and_count_line(self):
        src = self._tree({"spu_0010_at_01818080": SYNTH_1090_BODY})
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["synth2_resample"], 1)
        self.assertIn("spu_synth2_resample_passes(ctx); /* SYNTH2_RESAMPLE */", read(dst, "spu_0010_at_01818080"))

    # --- synth2 Fix 59 clear: spu_synth2_clear_passes before the 00000AC4 loop label -----------------------

    def test_synth2_clear_call_goes_before_the_loop_label(self):
        reg = [registry_line(SHA_SYNTH, "spu_func_00002000", "0x14139910")]
        src = self._tree({SHA_SYNTH: CLEAR_BODY}, reg)
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["synth2_clear"], 1)
        text = read(dst, SHA_SYNTH)
        self.assertIn("    ctx->gpr[6] = spu_ai(ctx->gpr[6], 1);\n    spu_synth2_clear_passes(ctx);\nloc_00000AC4:\n", text)
        self.assertEqual(text.count("spu_synth2_clear_passes(ctx);"), 1)
        self.assertIn('#include "spu_synth2_fast.h"', text)
        # the loop's back-edge still targets the label, so the clear call runs once, at entry
        self.assertIn("goto loc_00000AC4;", text)

    def test_synth2_clear_not_applied_outside_the_synth2_image(self):
        src = self._tree({SHA_OTHER: CLEAR_BODY})
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["synth2_clear"], 0)
        self.assertNotIn("spu_synth2_clear_passes", read(dst, SHA_OTHER))
        self.assertEqual(read(src, SHA_OTHER), read(dst, SHA_OTHER))

    def test_synth2_clear_is_idempotent(self):
        reg = [registry_line(SHA_SYNTH, "spu_func_00002000", "0x14139910")]
        src = self._tree({SHA_SYNTH: CLEAR_BODY}, reg)
        first = self.tmp / "first"
        second = self.tmp / "second"
        self._run(src, first)
        c2 = self._run(first, second)
        self.assertEqual(c2["synth2_clear"], 0)
        self.assertEqual(read(second, SHA_SYNTH).count("spu_synth2_clear_passes(ctx);"), 1)
        self.assertEqual(snapshot(first), snapshot(second))

    # --- lr_wait: Fix 144, structural, exact SPU_RdEventStat ----------------------------------------------

    def test_lr_wait_rewrites_only_the_semaphore_read_and_keeps_mfc_rdatomicstat(self):
        src = self._tree({SHA_HAVOK[0]: HAVOK_BODY, SHA_HAVOK[1]: HAVOK_DECOY})
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["lr_wait"], 1)
        text = read(dst, SHA_HAVOK[0])
        self.assertIn("    ctx->gpr[28] = spu_rdch_lr_wait(ctx, 0);", text)
        self.assertIn("ctx->gpr[3] = spu_rdch(ctx, MFC_RdAtomicStat);", text)   # not touched
        self.assertNotIn("spu_rdch_lr_wait(ctx, 0);\n    spu_wrch(ctx, SPU_WrEventAck", text.replace(
            "    ctx->gpr[28] = spu_rdch_lr_wait(ctx, 0);\n    spu_wrch(ctx, SPU_WrEventAck", "X"))
        self.assertIn("u128 spu_rdch_lr_wait(spu_context* ctx, int site);", text)
        self.assertEqual(read(dst, SHA_HAVOK[1]), HAVOK_DECOY)                  # decoy untouched

    def _sites(self, dst, names):
        out = []
        for name in names:
            out += re.findall(r"spu_rdch_lr_wait\(ctx, (\d+)\)", read(dst, name))
        return out

    def test_lr_wait_caps_at_sixteen_images(self):
        images = {"spu_" + (f"{i:x}" * 64)[:64]: havok_body(0x20000 + i * 0x100) for i in range(17)}
        src = self._tree(images)
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["lr_wait"], 16)
        names = sorted(images)
        self.assertEqual(len(self._sites(dst, names[:16])), 16)
        self.assertEqual(read(dst, names[16]), images[names[16]])   # the seventeenth image is left as it was

    def test_lr_wait_known_pcs_get_their_fixed_sites_whatever_the_directory_order(self):
        # Reverse SHA order: the low-named image holds the hkaSpu site (0xB49C), the high-named one hkpIntegrate.
        low, high = "spu_" + "0" * 64, "spu_" + "f" * 64
        src = self._tree({low: havok_body(0xB49C), high: havok_body(0x1781C)})
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["lr_wait"], 2)
        self.assertEqual(self._sites(dst, [low]), ["3"])
        self.assertEqual(self._sites(dst, [high]), ["0"])

    def test_lr_wait_all_known_pcs_map_to_their_sites(self):
        known = {0x1781C: "0", 0x11B5C: "1", 0x13E7C: "2", 0xB49C: "3"}
        images = {f"spu_{i:064x}": havok_body(pc) for i, pc in enumerate(known)}
        src = self._tree(images)
        dst = self.tmp / "dst"
        self.assertEqual(self._run(src, dst)["lr_wait"], 4)
        for name, (pc, site) in zip(sorted(images), known.items()):
            self.assertEqual(self._sites(dst, [name]), [site], hex(pc))

    def test_lr_wait_unknown_pcs_take_extra_sites_from_four_and_never_three(self):
        # 16 images, all with unknown targets: sites 4..15, then the last site repeats (clamped to 15). Never 3.
        images = {f"spu_{i:064x}": havok_body(0x30000 + i * 0x40) for i in range(16)}
        src = self._tree(images)
        dst = self.tmp / "dst"
        self.assertEqual(self._run(src, dst)["lr_wait"], 16)
        sites = self._sites(dst, sorted(images))
        self.assertEqual(sites, [str(s) for s in range(4, 16)] + ["15"] * 4)
        self.assertNotIn("3", sites)
        self.assertTrue(all(int(x) >= 4 for x in sites))

    def test_lr_wait_unknown_pc_is_never_site_three_even_when_listed_first(self):
        src = self._tree({"spu_" + "0" * 64: havok_body(0x40000), "spu_" + "f" * 64: havok_body(0xB49C)})
        dst = self.tmp / "dst"
        self.assertEqual(self._run(src, dst)["lr_wait"], 2)
        self.assertEqual(self._sites(dst, ["spu_" + "0" * 64]), ["4"])
        self.assertEqual(self._sites(dst, ["spu_" + "f" * 64]), ["3"])

    def test_lr_wait_goto_loc_form_after_ack_matches_and_keeps_its_site(self):
        src = self._tree({"spu_" + "a" * 64: havok_body(0x1781C, goto=True),
                          "spu_" + "b" * 64: havok_body(0xB49C, goto=True)})
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["lr_wait"], 2)
        self.assertEqual(self._sites(dst, ["spu_" + "a" * 64]), ["0"])
        self.assertEqual(self._sites(dst, ["spu_" + "b" * 64]), ["3"])
        self.assertIn("goto loc_0001781C;", read(dst, "spu_" + "a" * 64))   # the guest branch stays

    def test_lr_wait_is_idempotent_for_both_target_forms(self):
        src = self._tree({"spu_" + "a" * 64: havok_body(0x1781C), "spu_" + "b" * 64: havok_body(0x11B5C, goto=True)})
        first, second = self.tmp / "first", self.tmp / "second"
        self.assertEqual(self._run(src, first)["lr_wait"], 2)
        self.assertEqual(self._run(first, second)["lr_wait"], 0)
        self.assertEqual(snapshot(first), snapshot(second))

    # --- dispq native (Round 51b): Fix 112 + Fix 150 --------------------------------------------------------

    def test_dispq_native_regex_and_zero_match_the_count_line(self):
        line = ("spu_opt: files=3 lr_wait=0 dispq_wait=0 wrch_light=0 synth2_ramp=0 synth2_mix=0 "
                "synth2_resample=0 synth2_clear=0 poll_wait=0 dispq_native=1")
        self.assertRegex(line, COUNT_RE)
        self.assertRegex(line.replace(" dispq_native=1", ""), r"^spu_opt: .*poll_wait=\d+$")
        self.assertNotRegex(line.replace(" dispq_native=1", ""), COUNT_RE)
        self.assertEqual(set(ZERO), {"lr_wait", "dispq_wait", "wrch_light", "synth2_ramp", "synth2_mix",
                                     "synth2_resample", "synth2_clear", "poll_wait", "dispq_native"})

    def test_dispq_native_applies_to_the_dispatcher_image_with_the_full_chain(self):
        reg = [registry_line(SHA_DISPATCH, "spu_func_00005120", "526173636")]
        src = self._tree({SHA_DISPATCH: DISPATCH_BODY}, reg)
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["dispq_native"], 0)     # DISPATCH_BODY has no 15-function chain: fail-safe, nothing added
        self.assertNotIn("des_dispq_native", read(dst, SHA_DISPATCH))

    def test_dispq_native_fixture_chain_is_generated_once_and_is_idempotent(self):
        fixture = (HERE_TESTS / "dispq" / "spu_recomp_fixture.c").read_text(encoding="utf-8")
        lines = fixture.split("\n")
        self.assertEqual(spu_opt.pass_dispq_native(lines, "fixture", ""), 1)
        text = "\n".join(lines)
        # the forward declaration and the definition both carry the signature; exactly one definition
        self.assertEqual(text.count("static int des_dispq_native(spu_context* ctx, int entry)\n{"), 1)
        self.assertIn("if (des_dispq_on() && des_dispq_native(ctx, 1)) return;", text)
        self.assertNotIn("ps3_hot_thread", text)
        before = list(lines)
        self.assertEqual(spu_opt.pass_dispq_native(lines, "fixture", ""), 0)
        self.assertEqual(lines, before)

    def test_dispq_native_leaves_a_non_dispatcher_tree_unchanged(self):
        # A TU with no 15-function chain: the native pass never fires and the rest of the tree is copied as before.
        other = '#include "spu_recomp.h"\nvoid spu_func_00000000(spu_context* ctx) { }\n'
        src = self._tree({SHA_OTHER: other, SHA_HAVOK[0]: HAVOK_BODY},
                         [registry_line(SHA_OTHER, "spu_func_00000000", "7")])
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["dispq_native"], 0)
        self.assertNotIn("des_dispq_native", read(dst, SHA_OTHER))
        self.assertEqual(read(dst, SHA_OTHER), other)     # no edit at all: the non-dispatcher text is preserved

    def test_dispq_native_missing_function_fails_safe_with_lines_untouched(self):
        fixture = (HERE_TESTS / "dispq" / "spu_recomp_fixture.c").read_text(encoding="utf-8")
        for name in ("00004804", "0000C418", "00004808"):
            lines = fixture.split("\n")
            kept = []
            drop = False
            for ln in lines:
                if ln.startswith(f"void spu_func_{name}(spu_context* ctx) {{"):
                    drop = True
                if not drop:
                    kept.append(ln)
                elif ln == "}":
                    drop = False
            self.assertLess(len(kept), len(lines))
            before = list(kept)
            self.assertEqual(spu_opt.pass_dispq_native(kept, "fixture", ""), 0, name)
            self.assertEqual(kept, before, name)

    # --- dispq native: emitter shapes and fixed skip codes (Round 51d) -------------------------------------

    def _shape_lines(self, *edits):
        text = (HERE_TESTS / "dispq" / "spu_recomp_lifter_fixture.c").read_text(encoding="utf-8")
        for old, new in edits:
            assert text.count(old) >= 1, old[:60]
            text = text.replace(old, new)
        return text.split("\n")

    def test_legacy_single_line_drain_is_native_without_a_skip(self):
        lines = self._shape_lines(("spu_drain_call(ctx, 0x4818); ctx->host_depth--;", "SPU_DRAIN(ctx); ctx->host_depth--;"),
                                  ("int32_t _si = (int32_t)ctx->image_id; ctx->host_depth++; spu_0001_at_0176C200_spu_func_00003C90",
                                   "int _si = (int32_t)ctx->image_id; ctx->host_depth++; spu_0001_at_0176C200_spu_func_00003C90"))
        self.assertEqual(spu_opt._pass_dispq_native(lines, "real", ""), (1, None))
        self.assertIn("R_4818: ctx->image_id", "\n".join(lines))

    def test_braced_spu_ib_dispatch_jump_is_native_without_a_skip(self):
        lines = self._shape_lines(("ctx->pc = ctx->gpr[2]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;",
                                   "{ ctx->pc = ctx->gpr[2]._u32[0]; g_spu_trampoline_fn = SPU_IB_DISPATCH; return; }"))
        self.assertEqual(spu_opt._pass_dispq_native(lines, "real", ""), (1, None))
        self.assertIn("ctx->pc = ctx->gpr[2]._u32[0]; goto DISPATCH;", "\n".join(lines))

    def test_braced_spu_ret_is_native_without_a_skip(self):
        lines = self._shape_lines(("    SPU_RET(ctx);", "    { SPU_RET(ctx); }"))
        self.assertEqual(spu_opt._pass_dispq_native(lines, "real", ""), (1, None))

    def test_loc_label_in_a_comment_is_not_a_leftover(self):
        lines = self._shape_lines(("ctx->gpr[0] = spu_link(0x4818);", "ctx->gpr[0] = spu_link(0x4818); /* loc_00001234 */"),
                                  ("    /* HALT-ASSERT", "    /* loc_00005678 HALT-ASSERT"))
        self.assertEqual(spu_opt._pass_dispq_native(lines, "real", ""), (1, None))
        body = "\n".join(lines).split("static int des_dispq_native(spu_context* ctx, int entry)\n{", 1)[1]
        code = "\n".join(spu_opt._code_view(body.split("\n")))
        self.assertNotRegex(code, r"\bloc_[0-9A-Fa-f]{8}\b")   # the native body's code has no lifter label

    def test_int_enable_prefix_and_conditional_jump_keep_their_guard(self):
        lines = self._shape_lines(("    ctx->pc = ctx->gpr[2]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;",
                                   "    if (ctx->gpr[5]._u32[0] == 0xFFFFFFFFu) { ctx->int_enable = 1; ctx->pc = ctx->gpr[2]._u32[0]; "
                                   "g_spu_trampoline_fn = spu_indirect_branch; return; }"))
        self.assertEqual(spu_opt._pass_dispq_native(lines, "real", ""), (1, None))
        text = "\n".join(lines)
        self.assertIn("if (ctx->gpr[5]._u32[0] == 0xFFFFFFFFu) { ctx->int_enable = 1; ctx->pc = ctx->gpr[2]._u32[0]; "
                      "goto DISPATCH; }", text)

    def test_c438_external_call_returns_to_0xC48C_as_the_real_lifter_emits(self):
        # the brsl at 0xC488 links and drains at 0xC48C (spu_lifter.py: addr + 4); the native body keeps the impossible stop
        lines = self._shape_lines()
        self.assertEqual(spu_opt._pass_dispq_native(lines, "real", ""), (1, None))
        text = "\n".join(lines)
        self.assertIn("des_dispq_impossible(ctx, 0xC48Cu); return 1;", text)
        self.assertNotIn("des_dispq_impossible(ctx, 0xC488u)", text)

    def test_51a_fixture_external_call_at_0xC488_is_still_native(self):
        # the 51a fixture links at 0xC488 (two-line form): both return addresses are accepted
        lines = (HERE_TESTS / "dispq" / "spu_recomp_fixture.c").read_text(encoding="utf-8").split("\n")
        self.assertEqual(spu_opt._pass_dispq_native(lines, "real", ""), (1, None))
        self.assertIn("des_dispq_impossible(ctx, 0xC488u); return 1;", "\n".join(lines))

    def test_external_brsl_is_kept_verbatim_with_any_link_register(self):
        # the rare call in 3C90 (to 129F0, return 0x3CA0) is not a chain member and not the C438 call: copied as lifted
        raw = ("ctx->gpr[0] = spu_link(0x3CA0); { int32_t _si = (int32_t)ctx->image_id; ctx->host_depth++; "
               "spu_0001_at_0176C200_spu_func_000129F0(ctx); spu_drain_call(ctx, 0x3CA0); ctx->host_depth--; "
               "spu_img_restore(ctx, _si); }")
        lines = self._shape_lines()
        self.assertEqual(spu_opt._pass_dispq_native(lines, "real", ""), (1, None))
        body = "\n".join(lines).split("static int des_dispq_native(spu_context* ctx, int entry)\n{", 1)[1]
        self.assertIn(raw, body)
        self.assertNotIn("des_dispq_impossible(ctx, 0x3CA0u)", body)
        # the same call linking through another register is still a complete statement: kept as well
        lines = self._shape_lines(("ctx->gpr[0] = spu_link(0x3CA0);", "ctx->gpr[5] = spu_link(0x3CA0);"))
        self.assertEqual(spu_opt._pass_dispq_native(lines, "real", ""), (1, None))
        body = "\n".join(lines).split("static int des_dispq_native(spu_context* ctx, int entry)\n{", 1)[1]
        self.assertIn(raw.replace("gpr[0]", "gpr[5]"), body)

    def test_external_brsl_with_a_wrong_drain_is_refused_before_the_copy(self):
        lines = self._shape_lines(("spu_drain_call(ctx, 0x3CA0)", "spu_drain_call(ctx, 0x3CA4)"))
        before = list(lines)
        self.assertEqual(spu_opt._pass_dispq_native(lines, "real", ""), (0, "call_mismatch"))
        self.assertEqual(lines, before)

    def test_legacy_drain_inside_a_validated_external_call_is_kept(self):
        lines = self._shape_lines(("spu_drain_call(ctx, 0x3CA0)", "SPU_DRAIN(ctx)"))
        self.assertEqual(spu_opt._pass_dispq_native(lines, "real", ""), (1, None))
        body = "\n".join(lines).split("static int des_dispq_native(spu_context* ctx, int entry)\n{", 1)[1]
        self.assertIn("SPU_DRAIN(ctx);", body)

    def test_chain_member_with_a_non_r0_link_is_refused(self):
        lines = self._shape_lines(("ctx->gpr[0] = spu_link(0x4734);", "ctx->gpr[5] = spu_link(0x4734);"))
        self.assertEqual(spu_opt._pass_dispq_native(lines, "real", ""), (0, "unexpected_chain_call"))

    def test_unexpected_call_is_no_longer_a_code_and_the_split_codes_exist(self):
        self.assertNotIn("unexpected_call", spu_opt.DISPQ_SKIP_CODES)
        self.assertIn("unexpected_chain_call", spu_opt.DISPQ_SKIP_CODES)
        self.assertIn("unexpected_ext_call", spu_opt.DISPQ_SKIP_CODES)
        self.assertEqual(spu_opt.DISPQ_INLINE_CALLS, {0x4818: 0x3C90, 0x4734: 0xC358})   # strict: no other inline callee
        self.assertEqual(spu_opt.DISPQ_EXTERNAL_CALLS, {0xC488: 0x129F0, 0xC48C: 0x129F0})

    def test_every_declined_shape_reports_one_fixed_code_and_changes_nothing(self):
        cases = {
            "unmatched_ret": (("    SPU_RET(ctx);", "    SPU_RET_REG(ctx, 5);"),),
            "unmatched_indirect": (("    ctx->pc = ctx->gpr[2]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;",
                                    "    spu_indirect_branch(ctx);"),),
            "call_mismatch": (("spu_drain_call(ctx, 0x4818);", "spu_drain_call(ctx, 0x4819);"),),
            "unknown_indirect": (("    ctx->pc = ctx->gpr[2]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;",
                                  "    ctx->pc = ctx->gpr[5]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;"),),
            "unexpected_chain_call": (("spu_link(0x4734);", "spu_link(0x4738);"),
                                      ("spu_drain_call(ctx, 0x4734)", "spu_drain_call(ctx, 0x4738)")),
            "unexpected_ext_call": (("ctx->gpr[0] = spu_link(0xC48C);", "ctx->gpr[5] = spu_link(0xC48C);"),),
            "missing_R_4734": (("    ctx->gpr[0] = spu_link(0x4734); { int32_t _si = (int32_t)ctx->image_id; ctx->host_depth++; "
                                "spu_0001_at_0176C200_spu_func_0000C358(ctx); spu_drain_call(ctx, 0x4734); "
                                "ctx->host_depth--; spu_img_restore(ctx, _si); }", "    /* gone */"),),
            "undef_goto": (("goto loc_00005120;", "goto loc_00009999;"),),
            "batch_anchor": (("    ctx->gpr[53] = spu_il(0xD0u);\n    spu_wrch(ctx, MFC_Cmd, ctx->gpr[53]);", "    /* none */"),),
        }
        for code, edits in cases.items():
            with self.subTest(code=code):
                lines = self._shape_lines(*edits)
                before = list(lines)
                done, reason = spu_opt._pass_dispq_native(lines, "real", "")
                self.assertEqual((done, reason), (0, code))
                self.assertIn(code, spu_opt.DISPQ_SKIP_CODES)
                self.assertEqual(lines, before)

    def test_printed_line_carries_a_fixed_skip_code_only(self):
        # a dispatcher image whose 4808 has an unknown return: the TU is declined, the line names the fixed code
        bad = (HERE_TESTS / "dispq" / "spu_recomp_lifter_fixture.c").read_text(encoding="utf-8").replace(
            "    SPU_RET(ctx);", "    SPU_RET_REG(ctx, 5);", 1)
        src = self._tree({SHA_DISPATCH: bad}, [registry_line(SHA_DISPATCH, "spu_func_00005120", "526173636")])
        dst = self.tmp / "dst"
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = spu_opt.main([str(src), str(dst)])
        self.assertEqual(rc, 0)
        line = out.getvalue().strip()
        self.assertRegex(line, COUNT_RE)
        self.assertTrue(line.endswith(" dispq_native=0 dispq_skip=unmatched_ret"), line)
        for leak in (str(self.tmp), "spu_func", "spu_0001", SHA_DISPATCH, "0x"):
            self.assertNotIn(leak, line)

    def test_printed_line_without_a_decline_has_no_skip_suffix(self):
        src = self._tree({SHA_DISPATCH: (HERE_TESTS / "dispq" / "spu_recomp_lifter_fixture.c").read_text(encoding="utf-8")},
                         [registry_line(SHA_DISPATCH, "spu_func_00005120", "526173636")])
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            spu_opt.main([str(src), str(self.tmp / "dst")])
        line = out.getvalue().strip()
        self.assertRegex(line, COUNT_RE)
        self.assertIn(" dispq_native=1", line)
        self.assertNotIn("dispq_skip", line)

    # --- dispq native, real lifter shapes (Round 51c) -----------------------------------------------------

    def _lifter_lines(self):
        return (HERE_TESTS / "dispq" / "spu_recomp_lifter_fixture.c").read_text(encoding="utf-8").split("\n")

    def _native(self, lines):
        before = list(lines)
        rc = spu_opt.pass_dispq_native(lines, "fixture", "")
        if rc == 0:
            self.assertEqual(lines, before)           # a refusal leaves the lines untouched
        return rc, "\n".join(lines)

    def test_lifter_shape_single_line_brsl_and_indirect_are_rewritten(self):
        rc, text = self._native(self._lifter_lines())
        self.assertEqual(rc, 1)
        self.assertIn("ctx->gpr[0] = spu_link(0x4818u); si_4818 = (int32_t)ctx->image_id; goto L_3C90;", text)
        self.assertIn("ctx->gpr[0] = spu_link(0x4734u); si_4734 = (int32_t)ctx->image_id; goto L_C358;", text)
        self.assertIn("R_4818: ctx->image_id", text)
        self.assertIn("R_4734: ctx->image_id", text)
        self.assertIn("ctx->pc = ctx->gpr[2]._u32[0]; goto DISPATCH;", text)
        self.assertNotIn("g_spu_trampoline_fn = spu_indirect_branch; return 1;\n    ", text.split("DISPATCH:")[0])

    def test_two_line_brsl_and_three_line_indirect_still_match(self):
        fixture = (HERE_TESTS / "dispq" / "spu_recomp_fixture.c").read_text(encoding="utf-8")
        rc, text = self._native(fixture.split("\n"))
        self.assertEqual(rc, 1)
        self.assertIn("R_4818: ctx->image_id", text)
        self.assertIn("R_4734: ctx->image_id", text)
        self.assertIn("ctx->pc = ctx->gpr[2]._u32[0]; goto DISPATCH;", text)

    def test_single_line_brsl_accepts_u_suffix_and_whitespace(self):
        for link, drain in (("0x4818", "0x4818"), ("0x4818u", "0x4818u"), ("0x4818u", "0x4818"),
                            ("0x4818", "0x4818u")):
            with self.subTest(link=link, drain=drain):
                lines = self._lifter_lines()
                i = next(k for k, ln in enumerate(lines) if "spu_link(0x4818);" in ln)
                lines[i] = (f"   ctx->gpr[0] = spu_link( {link} );  {{ int32_t _si = (int32_t)ctx->image_id; "
                            f"ctx->host_depth++; spu_0001_at_0176C200_spu_func_00003C90(ctx); "
                            f"spu_drain_call(ctx,  {drain} ); ctx->host_depth--; spu_img_restore(ctx, _si); }}  ")
                rc, text = self._native(lines)
                self.assertEqual(rc, 1)
                self.assertIn("R_4818: ctx->image_id", text)

    def test_namespaced_labels_never_collide_with_chain_entries(self):
        rc, text = self._native(self._lifter_lines())
        self.assertEqual(rc, 1)
        self.assertIn("L_3C90_3D18:", text)
        self.assertIn("L_C358_C438:", text)
        self.assertIn("L_C358_C418:", text)
        self.assertNotIn("L_3D18:", text)                       # the standalone chunk is unreachable: not emitted
        self.assertNotIn("L_C438:", text)
        body = text.split("static int des_dispq_native(spu_context* ctx, int entry)\n{", 1)[1]
        self.assertNotIn("loc_", body)
        lines = [ln for ln in text.split("\n") if ln.startswith("L_") or ln.startswith("R_")]
        names = [ln.split(":")[0] for ln in lines]
        self.assertEqual(len(names), len(set(names)))

    def test_tail_return_covers_the_merged_callee_subgraphs(self):
        rc, text = self._native(self._lifter_lines())
        self.assertEqual(rc, 1)
        body = text.split("L_3C90:", 1)[1].split("L_C358:", 1)[0]     # 3C90 and its inline 3D18
        self.assertIn("goto R_4818; }", body)
        self.assertNotIn("des_dispq_impossible(ctx, 0x3D18u)", body)
        tail = text.split("L_C358:", 1)[1].split("DISPATCH:", 1)[0]    # C358 with C438..C418 inline
        self.assertGreaterEqual(tail.count("goto R_4734; }"), 1)
        self.assertNotIn("des_dispq_impossible(ctx, 0xC358u)", tail.split("goto R_4734; }", 1)[0])

    def test_reachability_drops_chain_segments_nothing_jumps_to(self):
        rc, text = self._native(self._lifter_lines())
        self.assertEqual(rc, 1)
        for dead in ("L_4804:", "L_3D18:", "L_C438:", "L_C490:", "L_C408:", "L_C418:"):
            self.assertNotIn(dead, text, dead)
        for live in ("L_4808:", "L_4618:", "L_4694:", "L_5120:", "L_4958:", "L_49C0:", "L_4A08:", "L_3C90:",
                     "L_C358:", "DISPATCH:", "HANDOFF_4808:"):
            self.assertIn(live, text, live)

    def test_lifter_shape_native_references_only_prefixed_symbols(self):
        rc, text = self._native(self._lifter_lines())
        self.assertEqual(rc, 1)
        body = text.split("static int des_dispq_native(spu_context* ctx, int entry)\n{", 1)[1]
        self.assertIn("spu_0001_at_0176C200_spu_func_00004958", body)
        self.assertNotRegex(body, r"(?<!_)spu_func_[0-9A-Fa-f]{8}\b")

    def test_conditional_bi_return_is_matched(self):
        lines = self._lifter_lines()
        start = next(k for k, ln in enumerate(lines) if ln == "loc_0000C418:")    # the inline C418 in the C358 group
        i = next(k for k in range(start, len(lines)) if lines[k].strip() == "SPU_RET(ctx);")
        lines[i] = "    if (ctx->gpr[2]._u32[0] != 0u) { SPU_RET(ctx); }"
        rc, text = self._native(lines)
        self.assertEqual(rc, 1)
        self.assertIn("if (ctx->gpr[2]._u32[0] != 0u) { { ctx->pc = ctx->gpr[0]._u32[0]; goto R_4734; } }", text)

    def test_unknown_indirect_branch_shape_is_refused_untouched(self):
        lines = self._lifter_lines()
        i = next(k for k, ln in enumerate(lines) if "spu_indirect_branch; return;" in ln and "gpr[2]" in ln)
        lines[i] = "    ctx->pc = ctx->gpr[2]._u32[0]; ctx->int_enable = 1; g_spu_trampoline_fn = spu_indirect_branch; return;"
        rc, _ = self._native(lines)
        self.assertEqual(rc, 0)

    def test_missing_call_return_label_is_refused(self):
        # a drop of the R_4734 definition makes the goto undefined: validation refuses the whole pass
        with self.assertRaises(spu_opt._DispqNoMatch):
            spu_opt._validate_native(["L_4808:", "    goto R_4818;", "R_4818: x;", "DISPATCH:", "    goto DISPATCH;"])
        with self.assertRaises(spu_opt._DispqNoMatch):
            spu_opt._validate_native(["L_4808:", "R_4818: x;", "R_4734: y;", "DISPATCH:", "    goto DISPATCH;",
                                      "L_4808:"])
        with self.assertRaises(spu_opt._DispqNoMatch):
            spu_opt._validate_native(["R_4818: x;", "R_4734: y;", "DISPATCH:", "    goto DISPATCH;", "    goto L_4618;"])
        spu_opt._validate_native(["R_4818: x;", "R_4734: y;", "DISPATCH:", "    goto DISPATCH;"])

    def test_leftover_lifter_label_is_refused(self):
        with self.assertRaises(spu_opt._DispqNoMatch):
            spu_opt._validate_native(["R_4818: x;", "R_4734: y;", "DISPATCH:", "    goto DISPATCH;", "loc_00001234:"])

    # --- dispq: Fix 145 (function 00005120 or a loc_ label) and Fix 111 (PUTLLC wrch) ----------------------

    def test_dispq_rewrites_the_fn_00005120_read_and_the_exact_putllc_wrch(self):
        reg = [registry_line(SHA_DISPATCH, "spu_func_00005120", "526173636")]
        src = self._tree({SHA_DISPATCH: DISPATCH_BODY}, reg)
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual((c["dispq_wait"], c["wrch_light"]), (1, 1))
        text = read(dst, SHA_DISPATCH)
        self.assertIn("    ctx->gpr[2] = spu_rdch_dispq_wait(ctx);\n    spu_wrch(ctx, SPU_WrEventAck", text)
        self.assertIn("spu_wrch_light(ctx, MFC_Cmd, ctx->gpr[6]);", text)
        self.assertIn("spu_wrch(ctx, MFC_Cmd, ctx->gpr[6]);", read(dst, SHA_DISPATCH).split("spu_func_00000900")[1])
        self.assertIn("spu_wrch(ctx, SPU_WrOutMbox, ctx->gpr[6]);", text)     # other channels untouched
        self.assertIn("u128 spu_rdch_dispq_wait(spu_context* ctx);", text)
        self.assertIn("void spu_wrch_light(spu_context* ctx, uint32_t channel, u128 value);", text)

    def test_dispq_decoy_function_without_the_00005120_header_is_untouched(self):
        # DISPATCH_BODY's second function has the same read and ack but no 00005120 header and no label.
        body = DISPATCH_BODY.split("void spu_func_00000900")[0].rsplit("}", 1)[0] + "}\n"
        decoy = ('#include "spu_recomp.h"\n'
                 'void spu_func_00000900(spu_context* ctx) {\n'
                 '    ctx->gpr[2] = spu_rdch(ctx, SPU_RdEventStat);\n'
                 '    spu_wrch(ctx, SPU_WrEventAck, ctx->gpr[5]);\n'
                 '}\n')
        src = self._tree({"spu_0001_at_0176C200": body, SHA_OTHER: decoy})
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["dispq_wait"], 1)
        self.assertEqual(read(dst, SHA_OTHER), decoy)

    def test_dispq_matches_through_the_loc_00005120_label(self):
        src = self._tree({SHA_OTHER: DISPATCH_LABEL_BODY})
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["dispq_wait"], 1)
        self.assertIn("    ctx->gpr[2] = spu_rdch_dispq_wait(ctx);", read(dst, SHA_OTHER))

    def test_wrch_light_needs_the_rdatomicstat_after_the_putllc(self):
        decoy = ('#include "spu_recomp.h"\n'
                 'void spu_func_00004444(spu_context* ctx) {\n'
                 '    ctx->gpr[6] = spu_il(180);\n'
                 '    spu_wrch(ctx, MFC_Cmd, ctx->gpr[6]);\n'
                 '    ctx->gpr[2] = spu_rdch(ctx, SPU_RdEventStat);\n'
                 '}\n')
        reg = [registry_line(SHA_DISPATCH, "spu_func_00005120", "526173636")]
        src = self._tree({SHA_DISPATCH: decoy}, reg)
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["wrch_light"], 0)
        self.assertEqual(read(dst, SHA_DISPATCH), decoy)

    # --- whole-tree behaviour ----------------------------------------------------------------------------

    # --- poll_wait: Fix 245, the Havok ticket-lock back-edge ---------------------------------------------

    def test_poll_wait_wraps_the_back_edge_branch_with_the_guest_goto_kept(self):
        src = self._tree({SHA_HAVOK[0]: POLL_BODY, SHA_HAVOK[1]: POLL_DECOY})
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["poll_wait"], 1)
        text = read(dst, SHA_HAVOK[0])
        self.assertIn("    if (ctx->gpr[30]._u16[0] == 0) { spu_getllar_poll_wait(ctx, 6, "
                      "ctx->gpr[14]._u16[0], ctx->gpr[7]._u32[0]); goto loc_00000510; }", text)
        self.assertIn("void spu_getllar_poll_wait(spu_context* ctx, int site, uint32_t my_ticket, uint32_t lock_ea);",
                      text)
        # the three compare lines are untouched, so the guest's registers are the same as before
        self.assertIn("    ctx->gpr[30] = spu_ceqh(ctx->gpr[31], ctx->gpr[14]);\n", text)
        self.assertEqual(read(dst, SHA_HAVOK[1]), POLL_DECOY)

    def test_poll_wait_sites_are_distinct_and_capped_at_sixteen_images(self):
        images = {f"spu_{i:064x}": POLL_BODY for i in range(17)}
        src = self._tree(images)
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["poll_wait"], 16)
        sites = []
        for name in sorted(images):
            sites += re.findall(r"spu_getllar_poll_wait\(ctx, (\d+),", read(dst, name))
        self.assertEqual(sites, [str(s) for s in range(6, 22)])      # 6..21, all distinct
        self.assertEqual(read(dst, sorted(images)[16]), POLL_BODY)

    def test_poll_wait_is_idempotent(self):
        src = self._tree({SHA_HAVOK[0]: POLL_BODY})
        first, second = self.tmp / "first", self.tmp / "second"
        self.assertEqual(self._run(src, first)["poll_wait"], 1)
        self.assertEqual(self._run(first, second)["poll_wait"], 0)
        self.assertEqual(snapshot(first), snapshot(second))

    def test_non_matching_tree_is_copied_unchanged_with_zero_edits(self):
        other = '#include "spu_recomp.h"\nvoid spu_func_00000000(spu_context* ctx) { }\n'
        src = self._tree({SHA_OTHER: other, "spu_0042": other},
                         [registry_line(SHA_OTHER, "spu_func_00000000", "7")])
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual({k: v for k, v in c.items() if k not in ("files", "dispq_skip")}, ZERO)
        self.assertIsNone(c["dispq_skip"])          # no dispatcher registry key: no dispatcher TU was attempted
        self.assertEqual(c["files"], len(snapshot(src)))
        self.assertEqual(snapshot(src), snapshot(dst))

    def test_idempotent_second_pass_finds_nothing(self):
        reg = [registry_line(SHA_SYNTH, "spu_func_00002000", "0x14139910"),
               registry_line(SHA_DISPATCH, "spu_func_00005120", "526173636")]
        src = self._tree({SHA_SYNTH: SYNTH_BODY, SHA_DISPATCH: DISPATCH_BODY, SHA_HAVOK[0]: HAVOK_BODY}, reg)
        first = self.tmp / "first"
        second = self.tmp / "second"
        c1 = self._run(src, first)
        self.assertEqual({k: v for k, v in c1.items() if k not in ("files", "dispq_skip")},
                         {"lr_wait": 1, "dispq_wait": 1, "wrch_light": 1, "synth2_ramp": 1, "synth2_mix": 1,
                          "synth2_resample": 0, "synth2_clear": 0, "poll_wait": 0, "dispq_native": 0})
        self.assertEqual(c1["dispq_skip"], "missing_fn")   # the fixture dispatcher has only 5120: a fixed code
        c2 = self._run(first, second)
        self.assertEqual({k: v for k, v in c2.items() if k not in ("files", "dispq_skip")}, ZERO)
        self.assertEqual(c2["dispq_skip"], "missing_fn")   # the same decline on the second pass
        self.assertEqual(snapshot(first), snapshot(second))

    def test_deterministic_output(self):
        reg = [registry_line(SHA_SYNTH, "spu_func_00002000", "0x14139910"),
               registry_line(SHA_DISPATCH, "spu_func_00005120", "526173636")]
        src = self._tree({SHA_SYNTH: SYNTH_BODY, SHA_DISPATCH: DISPATCH_BODY, SHA_HAVOK[0]: HAVOK_BODY}, reg)
        a = self.tmp / "a"
        b = self.tmp / "b"
        self.assertEqual(self._run(src, a), self._run(src, b))
        self.assertEqual(snapshot(a), snapshot(b))

    def test_source_tree_is_never_modified(self):
        reg = [registry_line(SHA_SYNTH, "spu_func_00002000", "0x14139910")]
        src = self._tree({SHA_SYNTH: SYNTH_BODY, SHA_HAVOK[0]: HAVOK_BODY}, reg)
        before = snapshot(src)
        self._run(src, self.tmp / "dst")
        self.assertEqual(before, snapshot(src))

    def test_cli_prints_only_the_count_line(self):
        reg = [registry_line(SHA_SYNTH, "spu_func_00002000", "0x14139910")]
        src = self._tree({SHA_SYNTH: SYNTH_BODY}, reg)
        proc = subprocess.run([sys.executable, str(TOOLS / "spu_opt.py"), str(src), str(self.tmp / "dst")],
                              capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        lines = proc.stdout.splitlines()
        self.assertEqual(len(lines), 1)
        self.assertRegex(lines[0], COUNT_RE)
        self.assertNotIn(str(self.tmp), proc.stdout)
        self.assertIn("synth2_ramp=1 synth2_mix=1 synth2_resample=0 synth2_clear=0 poll_wait=0", lines[0])

    def test_cli_failure_is_generic_and_nonzero(self):
        missing = self.tmp / "does_not_exist"
        proc = subprocess.run([sys.executable, str(TOOLS / "spu_opt.py"), str(missing), str(self.tmp / "dst")],
                              capture_output=True, text=True)
        self.assertNotEqual(proc.returncode, 0)
        self.assertEqual(proc.stdout, "")
        self.assertNotIn(str(missing), proc.stderr)

    def test_refuses_destination_inside_source(self):
        src = self._tree({SHA_SYNTH: SYNTH_BODY})
        proc = subprocess.run([sys.executable, str(TOOLS / "spu_opt.py"), str(src), str(src / "out")],
                              capture_output=True, text=True)
        self.assertNotEqual(proc.returncode, 0)
        self.assertEqual(proc.stdout, "")


if __name__ == "__main__":
    unittest.main()
