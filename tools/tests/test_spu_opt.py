"""Unit tests for tools/spu_opt.py (post-lift SPU optimizer). Synthetic trees only; no lifted game code."""

import hashlib
import os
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

COUNT_RE = re.compile(
    r"^spu_opt: files=\d+ lr_wait=\d+ dispq_wait=\d+ wrch_light=\d+ synth2_ramp=\d+ synth2_mix=\d+$")

HEADER = """#pragma once
#include "../../runtime/spu/spu_context.h"
"""

LR_BODY = """#include "spu_recomp.h"
void spu_func_00000100(spu_context* ctx) {
    ctx->gpr[3] = spu_rdch(ctx, MFC_RdAtomicStat);
    ctx->gpr[4] = spu_rdch(ctx, 29);
}
"""

DISPATCH_BODY = """#include "spu_recomp.h"
void spu_func_00005000(spu_context* ctx) {
loc_00005120:
    ctx->gpr[4] = spu_rdch(ctx, SPU_RdEventStat);
    spu_wrch(ctx, MFC_Cmd, ctx->gpr[5]);
    spu_wrch(ctx, SPU_WrOutMbox, ctx->gpr[6]);
    ctx->gpr[7] = spu_rdch(ctx, SPU_RdEventStat);
}
"""

SYNTH_BODY = """#include "spu_recomp.h"
void spu_func_00002000(spu_context* ctx) {
loc_00002C20:
    ctx->gpr[8] = spu_ls_read32(ctx, 4);
loc_000063C8:
    ctx->gpr[9] = spu_ls_read128(ctx, 16);
}
"""


def write(path: Path, text: str):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def make_tree(root: Path, images=None):
    """A lifted tree with the registry and one directory per image (name -> body)."""
    write(root / "spu_workloads.c", "/* registry */\n")
    for name, body in (images or {}).items():
        write(root / name / "spu_recomp.h", HEADER)
        write(root / name / "spu_recomp.c", body)
    return root


def snapshot(root: Path):
    out = {}
    for p in sorted(root.rglob("*")):
        if p.is_file():
            out[p.relative_to(root).as_posix()] = hashlib.sha256(p.read_bytes()).hexdigest()
    return out


class SpuOptTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.mkdtemp(prefix="spu_opt_test_")
        self.tmp = Path(self._tmp)

    def tearDown(self):
        shutil.rmtree(self._tmp, ignore_errors=True)

    def _run(self, src, dst):
        return spu_opt.optimize(src, dst)

    def test_lr_wait_sites_map_to_image_index_and_cap_at_four(self):
        bodies = {f"spu_000{n}_at_0000{n}A0": LR_BODY for n in (6, 7, 8, 9)}
        bodies["spu_0006_at_00000B00"] = LR_BODY  # a fifth site: over the cap, left as is
        src = make_tree(self.tmp / "src", bodies)
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["lr_wait"], 4)
        total = 0
        for name in sorted(p.name for p in dst.iterdir() if p.is_dir()):
            text = (dst / name / "spu_recomp.c").read_text()
            found = re.findall(r"spu_rdch_lr_wait\(ctx, (\d)\)", text)
            total += len(found)
            for site in found:
                self.assertEqual(int(site), int(name[4:8]) - 6, name)  # site = image index - 6
            if found:
                self.assertIn("int site);", text)  # prototype added
            # The non-atomic channel read (29) is never touched.
            self.assertIn("spu_rdch(ctx, 29)", text)
        self.assertEqual(total, 4)

    def test_lr_wait_ignores_other_images(self):
        src = make_tree(self.tmp / "src", {"spu_0003_at_00000C00": LR_BODY, "spu_0010_at_00000D00": LR_BODY})
        c = self._run(src, self.tmp / "dst")
        self.assertEqual(c["lr_wait"], 0)
        self.assertNotIn("spu_rdch_lr_wait", (self.tmp / "dst/spu_0003_at_00000C00/spu_recomp.c").read_text())

    def test_dispatch_pass_rewrites_fix145_block_and_light_mfc_cmd_only(self):
        src = make_tree(self.tmp / "src", {"spu_0001_at_0176C200": DISPATCH_BODY})
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual(c["dispq_wait"], 1)
        self.assertEqual(c["wrch_light"], 1)
        text = (dst / "spu_0001_at_0176C200/spu_recomp.c").read_text()
        self.assertIn("ctx->gpr[4] = spu_rdch_dispq_wait(ctx);", text)
        # The second RdEventStat read is not at the label block: unchanged.
        self.assertIn("ctx->gpr[7] = spu_rdch(ctx, SPU_RdEventStat);", text)
        self.assertIn("spu_wrch_light(ctx, MFC_Cmd, ctx->gpr[5]);", text)
        self.assertIn("spu_wrch(ctx, SPU_WrOutMbox, ctx->gpr[6]);", text)
        self.assertIn("u128 spu_rdch_dispq_wait(spu_context* ctx);", text)
        self.assertIn("void spu_wrch_light(spu_context* ctx, uint32_t channel, u128 value);", text)

    def test_synth2_pass_adds_include_and_two_calls(self):
        src = make_tree(self.tmp / "src", {"spu_0010_at_01818080": SYNTH_BODY})
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual((c["synth2_ramp"], c["synth2_mix"]), (1, 1))
        text = (dst / "spu_0010_at_01818080/spu_recomp.c").read_text()
        self.assertIn('#include "../../runtime/spu/spu_synth2_fast.h"', text)
        self.assertIn("    spu_synth2_ramp_passes(ctx);\nloc_00002C20:", text)
        self.assertIn("    spu_synth2_mix_passes(ctx);\nloc_000063C8:", text)

    def test_synth2_include_follows_the_image_context_prefix(self):
        root = self.tmp / "src"
        make_tree(root, {"spu_0010_at_01818080": SYNTH_BODY})
        write(root / "spu_0010_at_01818080" / "spu_recomp.h",
              '#pragma once\n#include "../../../runtime/spu/spu_context.h"\n')
        dst = self.tmp / "dst"
        self._run(root, dst)
        text = (dst / "spu_0010_at_01818080/spu_recomp.c").read_text()
        self.assertIn('#include "../../../runtime/spu/spu_synth2_fast.h"', text)

    def test_non_matching_tree_is_copied_unchanged_with_zero_edits(self):
        other = "#include \"spu_recomp.h\"\nvoid spu_func_00000000(spu_context* ctx) { }\n"
        src = make_tree(self.tmp / "src", {"spu_0003_at_00000C00": other, "spu_0042": other})
        dst = self.tmp / "dst"
        c = self._run(src, dst)
        self.assertEqual({k: v for k, v in c.items() if k != "files"},
                         {"lr_wait": 0, "dispq_wait": 0, "wrch_light": 0, "synth2_ramp": 0, "synth2_mix": 0})
        self.assertEqual(c["files"], len(snapshot(src)))
        self.assertEqual(snapshot(src), snapshot(dst))

    def test_idempotent_second_pass_finds_nothing(self):
        src = make_tree(self.tmp / "src", {
            "spu_0006_at_00000001": LR_BODY,
            "spu_0001_at_0176C200": DISPATCH_BODY,
            "spu_0010_at_01818080": SYNTH_BODY,
        })
        first = self.tmp / "first"
        second = self.tmp / "second"
        c1 = self._run(src, first)
        self.assertGreater(c1["lr_wait"] + c1["dispq_wait"] + c1["wrch_light"] + c1["synth2_ramp"], 0)
        c2 = self._run(first, second)
        self.assertEqual({k: v for k, v in c2.items() if k != "files"},
                         {"lr_wait": 0, "dispq_wait": 0, "wrch_light": 0, "synth2_ramp": 0, "synth2_mix": 0})
        self.assertEqual(snapshot(first), snapshot(second))

    def test_deterministic_output(self):
        src = make_tree(self.tmp / "src", {
            "spu_0007_at_00000002": LR_BODY,
            "spu_0001_at_0176C200": DISPATCH_BODY,
            "spu_0010_at_01818080": SYNTH_BODY,
        })
        a = self.tmp / "a"
        b = self.tmp / "b"
        self.assertEqual(self._run(src, a), self._run(src, b))
        self.assertEqual(snapshot(a), snapshot(b))

    def test_source_tree_is_never_modified(self):
        src = make_tree(self.tmp / "src", {"spu_0010_at_01818080": SYNTH_BODY,
                                           "spu_0001_at_0176C200": DISPATCH_BODY})
        before = snapshot(src)
        self._run(src, self.tmp / "dst")
        self.assertEqual(before, snapshot(src))

    def test_cli_prints_only_the_count_line(self):
        src = make_tree(self.tmp / "src", {"spu_0010_at_01818080": SYNTH_BODY})
        proc = subprocess.run([sys.executable, str(TOOLS / "spu_opt.py"), str(src), str(self.tmp / "dst")],
                              capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        lines = proc.stdout.splitlines()
        self.assertEqual(len(lines), 1)
        self.assertRegex(lines[0], COUNT_RE)
        self.assertNotIn(str(self.tmp), proc.stdout)
        self.assertIn("synth2_ramp=1 synth2_mix=1", lines[0])

    def test_cli_failure_is_generic_and_nonzero(self):
        missing = self.tmp / "does_not_exist"
        proc = subprocess.run([sys.executable, str(TOOLS / "spu_opt.py"), str(missing), str(self.tmp / "dst")],
                              capture_output=True, text=True)
        self.assertNotEqual(proc.returncode, 0)
        self.assertEqual(proc.stdout, "")
        self.assertNotIn(str(missing), proc.stderr)

    def test_refuses_destination_inside_source(self):
        src = make_tree(self.tmp / "src", {"spu_0010_at_01818080": SYNTH_BODY})
        proc = subprocess.run([sys.executable, str(TOOLS / "spu_opt.py"), str(src), str(src / "out")],
                              capture_output=True, text=True)
        self.assertNotEqual(proc.returncode, 0)
        self.assertEqual(proc.stdout, "")


if __name__ == "__main__":
    unittest.main()
