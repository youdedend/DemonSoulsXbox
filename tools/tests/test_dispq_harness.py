#!/usr/bin/env python3
"""Round 51a/51b/51c: the synthetic 15-function dispatcher fixtures, their native pops (tools/spu_opt.py
pass_dispq_native) and the scenario driver (tools/tests/dispq/).

Two fixtures, the same program:
  - spu_recomp_fixture.c: the 51a statement shapes (two-line brsl, three-line computed bi, standalone chunks).
  - spu_recomp_lifter_fixture.c: the REAL lifter's shapes (Round 51c): prefixed names, single-line brsl and computed
    bi (spu_lifter.py:931, :975), chunk-merged groups (3C90 holds 3D18 inline, C358 holds C438..C418 inline, each with
    loc_ labels and the merged-entry check), and the standalone copies.

  - spu_recomp_shapes_fixture (generated here, Round 51d): the lifter fixture with the other statement shapes of the
    emitters: legacy single-line SPU_DRAIN(ctx), a braced SPU_IB_DISPATCH jump, braced SPU_RET, a loc_ label in a
    comment, an int_enable prefix and a conditional computed jump (never taken: the command word is small).

Equivalence (approved definition, Round 51b):
  - lifted: full digest per scenario equals the 51a golden (both fixtures: the same program).
  - native, DES_DISPQ_BATCH=0 and 1: observable state equals the lifted run (queue and cursor memory, handler
    sequence, polls, handoff pc, tail).
  - native, DES_DISPQ_BATCH=3 (verify): observable state and trace (every record but the dispatch 'D' records) equal
    the lifted run; 0 mismatches over every verified entry.
  - DES_DISPQ_BATCH=1 strictly reduces GETLLAR + entry GET ops on same-line-batch and burst-300 and leaves the
    fallback scenarios unchanged; burst-300 hands off at 256 commands; gate-closed runs the lifted path.
  - DES_DISPQ_NATIVE=0 on the native build is the lifted run (golden digests).

Gates run here: host cc with ASan+UBSan and -Werror for both binaries of both fixtures; the Zig 0.17.1 Windows-gnu UWP
compile (-DPS3RECOMP_UWP=1 -Werror) of the lifted and native fixture files and the driver. The Zig step is skipped when
the ziglang package is not importable.
"""
import atexit
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(HERE)
DISPQ = os.path.join(HERE, "dispq")
STUB = os.path.join(DISPQ, "stub")
sys.path.insert(0, TOOLS)

import spu_opt  # noqa: E402

FIXTURE_FUNCTIONS = [
    "00004808", "00004618", "00004694", "00005120", "00004804", "00004958", "000049C0", "00004A08",
    "00003C90", "00003D18", "0000C358", "0000C438", "0000C490", "0000C408", "0000C418",
]
SCENARIOS = 9
SCEN_NAMES = ["same-line-batch", "cmd8-chain", "cross-line", "rare-35", "no-free-slot", "burst-300",
              "idle-100-then-publish", "external-indirect-7000", "gate-closed"]
# name, fixture file, extra define for the lifted and native builds of that fixture
_SHAPES_NAME = "spu_recomp_shapes_fixture.c"   # generated from the lifter fixture (see _shapes_text)
VARIANTS = [
    ("fixture", "spu_recomp_fixture.c", []),
    ("lifter", "spu_recomp_lifter_fixture.c", ["-DDQ_LIFTER_SHAPE"]),
    ("shapes", _SHAPES_NAME, ["-DDQ_LIFTER_SHAPE"]),
]
PASS_RE = re.compile(r"^PASS dispq ([a-z0-9-]+): .*? mfc=(\d+) nd=(\d+) obs=([0-9a-f]{16}) trace=([0-9a-f]{16}) "
                     r"digest=([0-9a-f]{16})$", re.M)
STATS_RE = re.compile(r"\[dispq-batch\] full passes (\d+), batched (\d+), verified (\d+), mismatches (\d+)")
CFLAGS = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fsanitize=address,undefined",
          "-fno-sanitize-recover=all"]


_GEN_DIR = tempfile.mkdtemp(prefix="dispq_gen_")
atexit.register(shutil.rmtree, _GEN_DIR, True)


def _shapes_text():
    """The lifter fixture rewritten in the other emitter shapes (see the module docstring). Same program."""
    with open(os.path.join(DISPQ, "spu_recomp_lifter_fixture.c"), encoding="utf-8") as f:
        t = f.read()

    def sub(old, new, count=1):
        nonlocal t
        assert t.count(old) == count, old[:70]
        t = t.replace(old, new)

    sub('#include "dispq_rt.h"\n', '#include "dispq_rt.h"\n'
        "/* emitter macros of the real lifter preamble (spu_lifter.py): the dispatch selector, and the legacy drain */\n"
        "#define SPU_IB_DISPATCH spu_indirect_branch\n"
        "#define SPU_DRAIN(c) spu_drain_call((c), 0x4818u)\n")
    sub("    ctx->gpr[0] = spu_link(0x4818); { int32_t _si", "    /* loc_00001234 */ ctx->gpr[0] = spu_link(0x4818); { int _si")
    sub("spu_drain_call(ctx, 0x4818); ctx->host_depth--;", "SPU_DRAIN(ctx); ctx->host_depth--;")
    sub("    SPU_RET(ctx);", "    { SPU_RET(ctx); }", count=4)   # 3D18 and C418, inline and standalone
    sub("    ctx->pc = ctx->gpr[2]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;",
        "    if (ctx->gpr[5]._u32[0] == 0xFFFFFFFFu) { ctx->int_enable = 1; ctx->pc = ctx->gpr[2]._u32[0]; "
        "g_spu_trampoline_fn = spu_indirect_branch; return; }\n"
        "    { ctx->pc = ctx->gpr[2]._u32[0]; g_spu_trampoline_fn = SPU_IB_DISPATCH; return; }")
    return t


def _source(name):
    """A fixture file: the checked-in ones, and the generated shapes variant."""
    if name == _SHAPES_NAME:
        path = os.path.join(_GEN_DIR, name)
        if not os.path.exists(path):
            with open(path, "w", encoding="utf-8") as f:
                f.write(_shapes_text())
        return path
    return os.path.join(DISPQ, name)


def _host_cc():
    return shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")


def _read(name):
    with open(_source(name), encoding="utf-8") as f:
        return f.read()


def _native_text(fixture_name):
    lines = _read(fixture_name).split("\n")
    assert spu_opt.pass_dispq_native(lines, "fixture", "") == 1
    return "\n".join(lines)


def _parse(stdout):
    rows = {}
    for m in PASS_RE.finditer(stdout):
        rows[m.group(1)] = dict(mfc=int(m.group(2)), nd=int(m.group(3)), obs=m.group(4), trace=m.group(5),
                                digest=m.group(6))
    return rows


class DispqHarness(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.mkdtemp(prefix="dispq_build_")
        cls.cc = _host_cc()
        cls.exe = {}      # variant -> (lifted exe or None, native exe or None)
        cls.build_err = ""
        if cls.cc is None:
            return
        rt = os.path.join(DISPQ, "dispq_rt.c")
        drv = os.path.join(DISPQ, "dispq_driver.c")
        inc = ["-I", DISPQ, "-I", STUB]
        for name, fixture, extra in VARIANTS:
            native_src = os.path.join(cls._tmp, f"native_{name}.c")
            with open(native_src, "w", encoding="utf-8") as f:
                f.write(_native_text(fixture))
            lifted_exe = os.path.join(cls._tmp, f"lifted_{name}")
            native_exe = os.path.join(cls._tmp, f"native_{name}")
            b1 = subprocess.run([cls.cc] + CFLAGS + extra + inc + [rt, _source(fixture), drv, "-o",
                                                                   lifted_exe], capture_output=True, text=True)
            b2 = subprocess.run([cls.cc] + CFLAGS + ["-DDQ_NATIVE_BUILD"] + extra + inc + [rt, native_src, drv,
                                                                                         "-o", native_exe],
                                capture_output=True, text=True)
            cls.build_err += (b1.stderr + b2.stderr)[:1500]
            cls.exe[name] = (lifted_exe if b1.returncode == 0 else None, native_exe if b2.returncode == 0 else None)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls._tmp, ignore_errors=True)

    def _run(self, exe, env_extra=None):
        env = dict(os.environ)
        for k in ("DES_DISPQ_NATIVE", "DES_DISPQ_BATCH", "DES_DISPQ_BATCH_STATS"):
            env.pop(k, None)
        env.update(env_extra or {})
        run = subprocess.run([exe], capture_output=True, text=True, timeout=300, env=env)
        return run, _parse(run.stdout)

    def _binaries(self, name):
        if self.cc is None:
            self.skipTest("no host C compiler")
        lifted, native = self.exe[name]
        self.assertIsNotNone(lifted, self.build_err)
        self.assertIsNotNone(native, self.build_err)
        return lifted, native

    # --- static gates -------------------------------------------------------------------------------------

    def test_fixtures_define_all_15_functions_with_their_image_prefix(self):
        text = _read("spu_recomp_fixture.c")
        for name in FIXTURE_FUNCTIONS:
            self.assertIn(f"void spu_func_{name}(spu_context* ctx) {{", text, name)
        lift = _read("spu_recomp_lifter_fixture.c")
        for name in FIXTURE_FUNCTIONS:
            self.assertIn(f"void spu_0001_at_0176C200_spu_func_{name}(spu_context* ctx) {{", lift, name)

    def test_lifter_fixture_has_the_real_shapes(self):
        lift = _read("spu_recomp_lifter_fixture.c")
        self.assertIn("ctx->gpr[0] = spu_link(0x4818); { int32_t _si", lift)     # single-line brsl, spu_lifter.py:931
        self.assertIn("ctx->gpr[0] = spu_link(0x4734); { int32_t _si", lift)
        self.assertIn("ctx->pc = ctx->gpr[2]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;", lift)
        for lbl in ("loc_00003D18:", "loc_0000C438:", "loc_0000C490:", "loc_0000C408:", "loc_0000C418:"):
            self.assertIn(lbl, lift)                                             # merged chunks inline

    def test_native_pass_on_each_fixture_is_applied_once_and_is_idempotent(self):
        for fixture in ("spu_recomp_fixture.c", "spu_recomp_lifter_fixture.c", _SHAPES_NAME):
            lines = _read(fixture).split("\n")
            self.assertEqual(spu_opt.pass_dispq_native(lines, "fixture", ""), 1, fixture)
            text = "\n".join(lines)
            self.assertEqual(text.count("static int des_dispq_native(spu_context* ctx, int entry)\n{"), 1)
            self.assertIn("if (des_dispq_on() && des_dispq_native(ctx, 1)) return;", text)
            self.assertNotIn("ps3_hot_thread", text)
            before = list(lines)
            self.assertEqual(spu_opt.pass_dispq_native(lines, "fixture", ""), 0, fixture)
            self.assertEqual(lines, before, fixture)

    def test_native_body_has_no_lifter_return_or_label_left(self):
        for fixture in ("spu_recomp_fixture.c", "spu_recomp_lifter_fixture.c", _SHAPES_NAME):
            body = _native_text(fixture).split("static int des_dispq_native(spu_context* ctx, int entry)\n{", 1)[1]
            self.assertNotRegex(body, r"\breturn;")
            self.assertNotIn("loc_", body)
            self.assertNotIn("spu_indirect_branch;", body.split("DISPATCH:", 1)[0])
            self.assertIn("goto DISPATCH;", body)
            self.assertIn("R_4818:", body)
            self.assertIn("R_4734:", body)

    def test_zig_windows_gnu_uwp_compile_of_the_fixtures_is_clean(self):
        if importlib.util.find_spec("ziglang") is None:
            self.skipTest("ziglang not importable (Zig 0.17.1 gate runs where it is installed)")
        tmp = tempfile.mkdtemp(prefix="dispq_zig_")
        try:
            env = dict(os.environ, ZIG_LOCAL_CACHE_DIR=os.path.join(tmp, "l"),
                       ZIG_GLOBAL_CACHE_DIR=os.path.join(tmp, "g"))
            jobs = [("dispq_rt.c", os.path.join(DISPQ, "dispq_rt.c"), [])]
            for name, fixture, extra in VARIANTS:
                native_path = os.path.join(tmp, f"native_{name}.c")
                with open(native_path, "w", encoding="utf-8") as f:
                    f.write(_native_text(fixture))
                jobs.append((f"lifted_{name}.c", _source(fixture), extra))
                jobs.append((f"native_{name}.c", native_path, extra))
                jobs.append((f"driver_{name}.c", os.path.join(DISPQ, "dispq_driver.c"), extra))
            for label, path, extra in jobs:
                r = subprocess.run(
                    [sys.executable, "-m", "ziglang", "cc", "-target", "x86_64-windows-gnu", "-DPS3RECOMP_UWP=1",
                     "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I", DISPQ, "-I", STUB] + extra +
                    ["-c", path, "-o", os.path.join(tmp, os.path.splitext(label)[0] + ".obj")],
                    capture_output=True, text=True, env=env, cwd=tmp)
                self.assertEqual(r.returncode, 0, f"{label}: {r.stderr[:800]}")
                self.assertNotIn("warning:", r.stderr, label)
                self.assertNotIn("error:", r.stderr, label)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)

    # --- dynamic gates (host ASan + UBSan, -Werror) --------------------------------------------------------

    def test_lifted_matches_51a_goldens_on_both_fixtures(self):
        for name, _, _ in VARIANTS:
            with self.subTest(fixture=name):
                lifted, _ = self._binaries(name)
                run, rows = self._run(lifted)
                self.assertEqual(run.returncode, 0, run.stdout[-800:] + run.stderr[-800:])
                self.assertEqual(run.stdout.count("PASS dispq "), SCENARIOS, run.stdout)
                self.assertIn("dispq_driver: PASS (9 scenarios, lifted path)", run.stdout)
                self.assertEqual(sorted(rows), sorted(SCEN_NAMES))

    def test_shapes_variant_is_the_same_program_as_the_lifter_fixture(self):
        """The emitter-shape rewrites (legacy drain, braced dispatch and return, int_enable, conditional jump) keep
        every observable: the lifted run of the shapes file gives the lifter fixture's digests, and its native pops
        match it in every batch mode."""
        lifter_lifted, _ = self._binaries("lifter")
        shapes_lifted, shapes_native = self._binaries("shapes")
        _, ref = self._run(lifter_lifted)
        _, lifted = self._run(shapes_lifted)
        self.assertEqual(sorted(lifted), sorted(SCEN_NAMES))
        for scen in SCEN_NAMES:
            self.assertEqual(lifted[scen]["digest"], ref[scen]["digest"], scen)
            self.assertEqual(lifted[scen]["obs"], ref[scen]["obs"], scen)
        for mode in ("0", "1", "3"):
            with self.subTest(mode=mode):
                _, rows = self._run(shapes_native, {"DES_DISPQ_BATCH": mode})
                for scen in SCEN_NAMES:
                    self.assertEqual(rows[scen]["obs"], ref[scen]["obs"], scen)

    def test_native_passes_its_own_checks_in_every_batch_mode_on_both_fixtures(self):
        for name, _, _ in VARIANTS:
            _, native = self._binaries(name)
            for mode in ("0", "1", "3"):
                with self.subTest(fixture=name, mode=mode):
                    run, _ = self._run(native, {"DES_DISPQ_BATCH": mode})
                    self.assertEqual(run.returncode, 0, run.stdout[-800:] + run.stderr[-800:])
                    self.assertNotIn("FAIL", run.stdout)
                    self.assertIn("dispq_driver: PASS (9 scenarios, native path)", run.stdout)
                    self.assertIn("PASS handoff dispq burst-300 native: handoff at H=256", run.stdout)

    def test_native_observable_state_equals_lifted_in_every_mode_on_both_fixtures(self):
        for name, _, _ in VARIANTS:
            lifted, native = self._binaries(name)
            _, ref = self._run(lifted)
            for mode in ("0", "1", "3"):
                with self.subTest(fixture=name, mode=mode):
                    _, rows = self._run(native, {"DES_DISPQ_BATCH": mode})
                    self.assertEqual(sorted(rows), sorted(SCEN_NAMES))
                    for scen in SCEN_NAMES:
                        self.assertEqual(rows[scen]["obs"], ref[scen]["obs"], scen)

    def test_native_trace_equals_lifted_in_modes_0_and_3_on_both_fixtures(self):
        for name, _, _ in VARIANTS:
            lifted, native = self._binaries(name)
            _, ref = self._run(lifted)
            for mode in ("0", "3"):
                with self.subTest(fixture=name, mode=mode):
                    _, rows = self._run(native, {"DES_DISPQ_BATCH": mode})
                    for scen in SCEN_NAMES:
                        self.assertEqual(rows[scen]["trace"], ref[scen]["trace"], scen)
            _, rows0 = self._run(native, {"DES_DISPQ_BATCH": "0"})
            # the native pop dispatches 4958 / 49C0 directly: fewer 'D' records where a command was handled
            for scen in SCEN_NAMES[:3] + SCEN_NAMES[5:6]:
                self.assertLess(rows0[scen]["nd"], ref[scen]["nd"], scen)
            self.assertEqual(rows0["gate-closed"]["nd"], ref["gate-closed"]["nd"])

    def test_batch_mode_1_reduces_mfc_ops_on_batch_scenarios_only_on_both_fixtures(self):
        for name, _, _ in VARIANTS:
            lifted, native = self._binaries(name)
            _, ref = self._run(lifted)
            _, b1 = self._run(native, {"DES_DISPQ_BATCH": "1"})
            for scen in ("same-line-batch", "cmd8-chain", "cross-line", "burst-300"):
                self.assertLess(b1[scen]["mfc"], ref[scen]["mfc"], f"{name} {scen}")
            for scen in ("rare-35", "no-free-slot", "idle-100-then-publish", "external-indirect-7000", "gate-closed"):
                self.assertEqual(b1[scen]["mfc"], ref[scen]["mfc"], f"{name} {scen}")

    def test_batch_mode_3_verifies_every_entry_with_zero_mismatches_on_both_fixtures(self):
        for name, _, _ in VARIANTS:
            _, native = self._binaries(name)
            with self.subTest(fixture=name):
                run, _ = self._run(native, {"DES_DISPQ_BATCH": "3"})
                self.assertEqual(run.returncode, 0, run.stderr[-800:])
                m = STATS_RE.search(run.stderr)
                self.assertIsNotNone(m, run.stderr[-800:])
                full, batched, verified, mismatches = (int(x) for x in m.groups())
                self.assertGreater(verified, 0)
                self.assertEqual(mismatches, 0)
                self.assertEqual(batched, 0)          # mode 3 runs every op; the batched count is mode 1's

    def test_gate_closed_declines_to_the_lifted_run_on_both_fixtures(self):
        for name, _, _ in VARIANTS:
            lifted, native = self._binaries(name)
            _, ref = self._run(lifted)
            _, rows = self._run(native, {"DES_DISPQ_BATCH": "1"})
            self.assertEqual(rows["gate-closed"]["digest"], ref["gate-closed"]["digest"])
            self.assertEqual(rows["gate-closed"]["trace"], ref["gate-closed"]["trace"])

    def test_kill_switch_des_dispq_native_0_is_the_lifted_run_on_both_fixtures(self):
        for name, _, _ in VARIANTS:
            lifted, native = self._binaries(name)
            _, ref = self._run(lifted)
            run, rows = self._run(native, {"DES_DISPQ_NATIVE": "0"})
            self.assertEqual(run.returncode, 0, run.stderr[-800:])
            for scen in SCEN_NAMES:
                self.assertEqual(rows[scen]["digest"], ref[scen]["digest"], f"{name} {scen}")


if __name__ == "__main__":
    unittest.main()
