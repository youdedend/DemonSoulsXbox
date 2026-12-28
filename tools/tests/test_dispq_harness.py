#!/usr/bin/env python3
"""Round 51a/51b: the synthetic 15-function dispatcher fixture, its native pop (tools/spu_opt.py pass_dispq_native) and
the scenario driver (tools/tests/dispq/).

The fixture (spu_recomp_fixture.c) is hand-written in the statement shapes tools/spu_lifter.py emits for the matched
TU after pass_dispq_wait and pass_wrch_light. It is not game code. The driver runs nine scenarios on the lifted build
(its full digests are the 51a goldens) and on the native build (the fixture after pass_dispq_native, -DDQ_NATIVE_BUILD).

Equivalence (approved definition, Round 51b):
  - lifted: full digest per scenario equals the 51a golden.
  - native, DES_DISPQ_BATCH=0 and 1: observable state equals the lifted run (queue and cursor memory, handler
    sequence, polls, handoff pc, tail).
  - native, DES_DISPQ_BATCH=3 (verify): observable state equal, and the trace (every record but the dispatch 'D'
    records) equal to the lifted trace; 0 mismatches over every verified entry.
  - DES_DISPQ_BATCH=1 strictly reduces GETLLAR + entry GET ops on same-line-batch and burst-300 and leaves the
    fallback scenarios unchanged; burst-300 hands off at 256 commands in native mode; gate-closed declines to the
    lifted path (its full digest is the golden).
  - DES_DISPQ_NATIVE=0 on the native build is the lifted run (golden digests).

Gates run here: the fixture defines all 15 functions; host cc with ASan+UBSan and -Werror builds both binaries; the
Zig 0.17.1 Windows-gnu UWP compile (-DPS3RECOMP_UWP=1) of the generated fixture and driver files has no diagnostics. The
Zig step is skipped when the ziglang package is not importable.
"""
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

RT_SOURCES = ["dispq_rt.c"]
FIXTURE_FUNCTIONS = [
    "00004808", "00004618", "00004694", "00005120", "00004804", "00004958", "000049C0", "00004A08",
    "00003C90", "00003D18", "0000C358", "0000C438", "0000C490", "0000C408", "0000C418",
]
SCENARIOS = 9
SCEN_NAMES = ["same-line-batch", "cmd8-chain", "cross-line", "rare-35", "no-free-slot", "burst-300",
              "idle-100-then-publish", "external-indirect-7000", "gate-closed"]
PASS_RE = re.compile(r"^PASS dispq ([a-z0-9-]+): .*? mfc=(\d+) nd=(\d+) obs=([0-9a-f]{16}) trace=([0-9a-f]{16}) "
                     r"digest=([0-9a-f]{16})$", re.M)
STATS_RE = re.compile(r"\[dispq-batch\] full passes (\d+), batched (\d+), verified (\d+), mismatches (\d+)")
CFLAGS = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fsanitize=address,undefined",
          "-fno-sanitize-recover=all"]


def _host_cc():
    return shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")


def _fixture_text():
    with open(os.path.join(DISPQ, "spu_recomp_fixture.c"), encoding="utf-8") as f:
        return f.read()


def _native_text():
    lines = _fixture_text().split("\n")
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
        cls.lifted = cls.native = None
        if cls.cc is None:
            return
        srcs = [os.path.join(DISPQ, s) for s in RT_SOURCES] + [os.path.join(DISPQ, "dispq_driver.c")]
        native_src = os.path.join(cls._tmp, "spu_recomp_native.c")
        with open(native_src, "w", encoding="utf-8") as f:
            f.write(_native_text())
        inc = ["-I", DISPQ, "-I", STUB]
        lifted_exe = os.path.join(cls._tmp, "dispq_lifted")
        native_exe = os.path.join(cls._tmp, "dispq_native")
        b1 = subprocess.run([cls.cc] + CFLAGS + inc + srcs + [os.path.join(DISPQ, "spu_recomp_fixture.c"), "-o",
                                                              lifted_exe], capture_output=True, text=True)
        b2 = subprocess.run([cls.cc] + CFLAGS + ["-DDQ_NATIVE_BUILD"] + inc + srcs + [native_src, "-o", native_exe],
                            capture_output=True, text=True)
        cls.build_err = (b1.stderr + b2.stderr)[:1500]
        cls.lifted = lifted_exe if b1.returncode == 0 else None
        cls.native = native_exe if b2.returncode == 0 else None

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls._tmp, ignore_errors=True)

    def _run(self, exe, env_extra=None):
        env = dict(os.environ)
        env.pop("DES_DISPQ_NATIVE", None)
        env.pop("DES_DISPQ_BATCH", None)
        env.pop("DES_DISPQ_BATCH_STATS", None)
        env.update(env_extra or {})
        run = subprocess.run([exe], capture_output=True, text=True, timeout=300, env=env)
        return run, _parse(run.stdout)

    def _need_binaries(self):
        if self.cc is None:
            self.skipTest("no host C compiler")
        self.assertIsNotNone(self.lifted, self.build_err)
        self.assertIsNotNone(self.native, self.build_err)

    # --- static gates -------------------------------------------------------------------------------------

    def test_fixture_defines_all_15_functions(self):
        text = _fixture_text()
        for name in FIXTURE_FUNCTIONS:
            self.assertIn(f"void spu_func_{name}(spu_context* ctx) {{", text, name)
        self.assertIn("void spu_recomp_register(void) {", text)

    def test_native_pass_on_fixture_is_applied_once_and_is_idempotent(self):
        lines = _fixture_text().split("\n")
        self.assertEqual(spu_opt.pass_dispq_native(lines, "fixture", ""), 1)
        text = "\n".join(lines)
        self.assertIn("static int des_dispq_native(spu_context* ctx, int entry)", text)
        self.assertIn("if (des_dispq_on() && des_dispq_native(ctx, 1)) return;", text)
        self.assertNotIn("ps3_hot_thread", text)
        self.assertNotIn("return;\n}", text.split("static int des_dispq_native(spu_context* ctx, int entry)\n{")[1])
        again = list(lines)
        self.assertEqual(spu_opt.pass_dispq_native(lines, "fixture", ""), 0)
        self.assertEqual(lines, again)

    def test_native_build_has_no_lifted_return_inside_the_native_body(self):
        body = _native_text().split("static int des_dispq_native(spu_context* ctx, int entry)\n{", 1)[1]
        self.assertNotRegex(body, r"\breturn;")
        self.assertIn("goto DISPATCH;", body)
        self.assertIn("HANDOFF_4808:", body)

    def test_zig_windows_gnu_uwp_compile_of_the_generated_fixture_is_clean(self):
        if importlib.util.find_spec("ziglang") is None:
            self.skipTest("ziglang not importable (Zig 0.17.1 gate runs where it is installed)")
        tmp = tempfile.mkdtemp(prefix="dispq_zig_")
        try:
            srcs = {"spu_recomp_native.c": _native_text(), "dispq_driver.c": None}
            with open(os.path.join(tmp, "spu_recomp_native.c"), "w", encoding="utf-8") as f:
                f.write(srcs["spu_recomp_native.c"])
            env = dict(os.environ, ZIG_LOCAL_CACHE_DIR=os.path.join(tmp, "l"),
                       ZIG_GLOBAL_CACHE_DIR=os.path.join(tmp, "g"))
            files = [("spu_recomp_native.c", os.path.join(tmp, "spu_recomp_native.c")),
                     ("dispq_rt.c", os.path.join(DISPQ, "dispq_rt.c")),
                     ("dispq_driver.c", os.path.join(DISPQ, "dispq_driver.c"))]
            for name, path in files:
                r = subprocess.run(
                    [sys.executable, "-m", "ziglang", "cc", "-target", "x86_64-windows-gnu", "-DPS3RECOMP_UWP=1",
                     "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I", DISPQ, "-I", STUB, "-c", path,
                     "-o", os.path.join(tmp, os.path.splitext(name)[0] + ".obj")],
                    capture_output=True, text=True, env=env, cwd=tmp)
                self.assertEqual(r.returncode, 0, f"{name}: {r.stderr[:800]}")
                self.assertNotIn("warning:", r.stderr, name)
                self.assertNotIn("error:", r.stderr, name)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)

    # --- dynamic gates (host ASan + UBSan, -Werror) --------------------------------------------------------

    def test_lifted_host_asan_ubsan_matches_51a_goldens(self):
        self._need_binaries()
        run, rows = self._run(self.lifted)
        self.assertEqual(run.returncode, 0, run.stdout[-800:] + run.stderr[-800:])
        self.assertEqual(run.stdout.count("PASS dispq "), SCENARIOS, run.stdout)
        self.assertIn("dispq_driver: PASS (9 scenarios, lifted path)", run.stdout)
        self.assertEqual(sorted(rows), sorted(SCEN_NAMES))

    def test_native_host_asan_ubsan_passes_its_own_checks(self):
        self._need_binaries()
        for mode in ("0", "1", "3"):
            run, _ = self._run(self.native, {"DES_DISPQ_BATCH": mode})
            self.assertEqual(run.returncode, 0, f"mode {mode}: " + run.stdout[-800:] + run.stderr[-800:])
            self.assertNotIn("FAIL", run.stdout, mode)
            self.assertIn("dispq_driver: PASS (9 scenarios, native path)", run.stdout, mode)
            self.assertIn("PASS handoff dispq burst-300 native: handoff at H=256", run.stdout, mode)

    def test_native_observable_state_equals_lifted_for_every_scenario_and_batch_mode(self):
        self._need_binaries()
        _, lifted = self._run(self.lifted)
        self.assertEqual(sorted(lifted), sorted(SCEN_NAMES))
        for mode in ("0", "1", "3"):
            _, rows = self._run(self.native, {"DES_DISPQ_BATCH": mode})
            self.assertEqual(sorted(rows), sorted(SCEN_NAMES), mode)
            for name in SCEN_NAMES:
                self.assertEqual(rows[name]["obs"], lifted[name]["obs"], f"obs mode {mode} {name}")

    def test_native_trace_equals_lifted_except_dispatch_records_in_modes_0_and_3(self):
        self._need_binaries()
        _, lifted = self._run(self.lifted)
        for mode in ("0", "3"):
            _, rows = self._run(self.native, {"DES_DISPQ_BATCH": mode})
            for name in SCEN_NAMES:
                self.assertEqual(rows[name]["trace"], lifted[name]["trace"], f"trace mode {mode} {name}")
        # The native pop dispatches 4958 / 49C0 directly: its 'D' records are fewer, and it did run on the
        # scenarios where a command was handled (gate-closed is the lifted run, so it keeps every 'D').
        _, rows0 = self._run(self.native, {"DES_DISPQ_BATCH": "0"})
        for name in SCEN_NAMES[:3] + SCEN_NAMES[5:6]:
            self.assertLess(rows0[name]["nd"], lifted[name]["nd"], name)
        self.assertEqual(rows0["gate-closed"]["nd"], lifted["gate-closed"]["nd"])

    def test_batch_mode_1_hits_and_reduces_mfc_ops_on_batch_scenarios_only(self):
        self._need_binaries()
        _, lifted = self._run(self.lifted)
        _, b1 = self._run(self.native, {"DES_DISPQ_BATCH": "1"})
        for name in ("same-line-batch", "cmd8-chain", "cross-line", "burst-300"):
            self.assertLess(b1[name]["mfc"], lifted[name]["mfc"], name)
        for name in ("rare-35", "no-free-slot", "idle-100-then-publish", "external-indirect-7000", "gate-closed"):
            self.assertEqual(b1[name]["mfc"], lifted[name]["mfc"], name)

    def test_batch_mode_3_verifies_every_batched_entry_with_zero_mismatches(self):
        self._need_binaries()
        run, _ = self._run(self.native, {"DES_DISPQ_BATCH": "3"})
        self.assertEqual(run.returncode, 0, run.stderr[-800:])
        m = STATS_RE.search(run.stderr)
        self.assertIsNotNone(m, run.stderr[-800:])
        full, batched, verified, mismatches = (int(x) for x in m.groups())
        self.assertGreater(verified, 0)
        self.assertEqual(mismatches, 0)
        self.assertEqual(batched, 0)          # mode 3 runs every op; the batched count is mode 1's

    def test_gate_closed_declines_to_the_lifted_run_with_its_golden_digest(self):
        self._need_binaries()
        _, lifted = self._run(self.lifted)
        _, rows = self._run(self.native, {"DES_DISPQ_BATCH": "1"})
        self.assertEqual(rows["gate-closed"]["digest"], lifted["gate-closed"]["digest"])
        self.assertEqual(rows["gate-closed"]["trace"], lifted["gate-closed"]["trace"])

    def test_kill_switch_des_dispq_native_0_is_the_lifted_run(self):
        self._need_binaries()
        _, lifted = self._run(self.lifted)
        run, rows = self._run(self.native, {"DES_DISPQ_NATIVE": "0"})
        self.assertEqual(run.returncode, 0, run.stderr[-800:])
        for name in SCEN_NAMES:
            self.assertEqual(rows[name]["digest"], lifted[name]["digest"], name)


if __name__ == "__main__":
    unittest.main()
