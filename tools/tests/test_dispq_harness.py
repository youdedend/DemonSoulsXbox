#!/usr/bin/env python3
"""Round 51a: the synthetic 15-function dispatcher fixture and its scenario driver (tools/tests/dispq/).

The fixture (spu_recomp_fixture.c) is hand-written in the statement shapes tools/spu_lifter.py emits for the matched
TU after pass_dispq_wait and pass_wrch_light. It is not game code. The driver runs nine scenarios on the lifted path
(DES_DISPQ_NATIVE=0 equivalent): it checks the handler order, polls, handoff pc, tail and MFC op count, and prints a
digest per scenario. Round 51b adds the native path and compares its digests to these.

Gates run here: the fixture defines all 15 functions; host cc with ASan+UBSan and -Werror builds and passes the nine
scenarios; the Zig 0.17.1 Windows-gnu UWP compile (-DPS3RECOMP_UWP=1) of all three files has no diagnostics. The Zig
step is skipped when the ziglang package is not importable.
"""
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
DISPQ = os.path.join(HERE, "dispq")
SOURCES = ["dispq_rt.c", "spu_recomp_fixture.c", "dispq_driver.c"]
FIXTURE_FUNCTIONS = [
    "00004808", "00004618", "00004694", "00005120", "00004804", "00004958", "000049C0", "00004A08",
    "00003C90", "00003D18", "0000C358", "0000C438", "0000C490", "0000C408", "0000C418",
]
SCENARIOS = 9


def _host_cc():
    return shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")


class DispqHarness(unittest.TestCase):
    def test_fixture_defines_all_15_functions(self):
        with open(os.path.join(DISPQ, "spu_recomp_fixture.c"), encoding="utf-8") as f:
            text = f.read()
        for name in FIXTURE_FUNCTIONS:
            self.assertIn(f"void spu_func_{name}(spu_context* ctx) {{", text, name)
        self.assertIn("void spu_recomp_register(void) {", text)

    def test_host_asan_ubsan_scenarios_pass(self):
        cc = _host_cc()
        if cc is None:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory(prefix="dispq_") as tmp:
            exe = os.path.join(tmp, "dispq")
            build = subprocess.run(
                [cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
                + [os.path.join(DISPQ, s) for s in SOURCES] + ["-o", exe],
                capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr[:800])
            run = subprocess.run([exe], capture_output=True, text=True, timeout=300)
        self.assertEqual(run.returncode, 0, run.stdout[-800:] + run.stderr[-800:])
        self.assertNotIn("FAIL", run.stdout)
        self.assertEqual(run.stdout.count("PASS dispq "), SCENARIOS, run.stdout)
        self.assertIn("dispq_driver: PASS", run.stdout)

    def test_zig_windows_gnu_uwp_compile_clean(self):
        if importlib.util.find_spec("ziglang") is None:
            self.skipTest("ziglang not importable (Zig 0.17.1 gate runs where it is installed)")
        with tempfile.TemporaryDirectory(prefix="dispq_zig_") as tmp:
            env = dict(os.environ,
                       ZIG_LOCAL_CACHE_DIR=os.path.join(tmp, "l"), ZIG_GLOBAL_CACHE_DIR=os.path.join(tmp, "g"))
            for src in SOURCES:
                obj = os.path.join(tmp, os.path.splitext(src)[0] + ".obj")
                r = subprocess.run(
                    [sys.executable, "-m", "ziglang", "cc", "-target", "x86_64-windows-gnu",
                     "-DPS3RECOMP_UWP=1", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-c",
                     os.path.join(DISPQ, src), "-o", obj],
                    capture_output=True, text=True, env=env, cwd=DISPQ)
                self.assertEqual(r.returncode, 0, f"{src}: {r.stderr[:800]}")
                self.assertNotIn("warning:", r.stderr, src)
                self.assertNotIn("error:", r.stderr, src)


if __name__ == "__main__":
    unittest.main()
