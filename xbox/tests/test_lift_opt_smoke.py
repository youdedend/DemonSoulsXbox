#!/usr/bin/env python3
"""Smoke test for tools/lift_opt.py as this tree runs it (drain,mem,cs,cr,vscr,vbyte,nan,tail).

Input is the lifter's real SOURCE_PREAMBLE and HEADER_PREAMBLE (ps3recomp/tools/ppu_lifter.py) plus two functions in its
output format: a compare feeding a branch with a DRAIN_TRAMPOLINE call, and a _cs_ register-save frame. Checks:
  * the default pass set excludes noalias (hangs clang-cl boot), and noalias/so are refused on the command line
  * the transforms land (drain rewrite, cr fusion, cs save removal) and the summary line is printed
  * the output is byte-identical across runs and across -j values (sccache needs that)
  * the output compiles with -fsyntax-only (clang++ or g++; the chunks are C++ because of extern "C")

Stdlib only. Run: python3 -m unittest discover -s xbox/tests -p "test_lift_opt_smoke.py"
"""
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
LIFT_OPT = os.path.join(ROOT, 'tools', 'lift_opt.py')
LIFTER_DIR = os.path.join(ROOT, 'ps3recomp', 'tools')
# the preamble includes the real runtime headers (ppu_vmx.h, ...), so their directories are on the include path
RUNTIME_INCLUDES = [os.path.join(ROOT, 'ps3recomp', 'runtime', 'ppu'), os.path.join(ROOT, 'ps3recomp', 'include')]

FUNC_CR_DRAIN = '''void func_00002000(ppu_context* ctx);
void func_00001000(ppu_context* ctx) {
        ctx->lr = 0x00001004; func_00002000(ctx); DRAIN_TRAMPOLINE(ctx);
        { int64_t a = (int32_t)ctx->gpr[3]; int64_t b = (int64_t)0; uint32_t cr_val = ((a < b) ? 8 : (a > b) ? 4 : 2); ctx->cr = (ctx->cr & ~(0xFu << 0)) | (cr_val << 0); }
        if (((ctx->cr >> 1) & 1)) goto loc_00001010;
loc_00001010:
        return;
}
void func_00002000(ppu_context* ctx) { (void)ctx; }
'''

FUNC_CS = '''void func_00003000(ppu_context* ctx) {
        PPU_MM_SNAP
        uint64_t _cs_26 = ctx->gpr[26];
        uint64_t _cs_31 = ctx->gpr[31];
        vm_write64(ctx->gpr[1] + -0xE0, ctx->gpr[1]); ctx->gpr[1] += -0xE0;
        ctx->gpr[0] = ctx->lr;
        vm_write64(ctx->gpr[1] + 0xB0, ctx->gpr[26]);
        vm_write64(ctx->gpr[1] + 0xD8, ctx->gpr[31]);
        ctx->gpr[26] = _cs_26;
        ctx->gpr[31] = _cs_31;
        ctx->gpr[1] = ctx->gpr[1] + (int64_t)(0xE0);
        return;
}
'''


def load_lift_opt():
    spec = importlib.util.spec_from_file_location('lift_opt', LIFT_OPT)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def compiler():
    for name in ('clang++', 'g++'):
        path = shutil.which(name)
        if path:
            return path
    return None


class LiftOptSmokeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        sys.path.insert(0, LIFTER_DIR)
        import ppu_lifter  # the real preamble, so a lifter change that breaks the drain match shows up here
        cls.preamble = ppu_lifter.SOURCE_PREAMBLE    # the chunk preamble (DRAIN_TRAMPOLINE, g_trampoline_fn, ...)
        cls.header = ppu_lifter.HEADER_PREAMBLE      # the header it includes (ppu_context, ppu_mm, vm_*)
        cls.lo = load_lift_opt()

    def setUp(self):
        self.td = tempfile.mkdtemp(prefix='lift_opt_smoke_')
        self.src = os.path.join(self.td, 'src')
        os.makedirs(self.src)
        with open(os.path.join(self.src, 'ppu_recomp.h'), 'w') as f:
            f.write(self.header)
        self.chunk = self.preamble + '\n' + FUNC_CR_DRAIN + '\n' + FUNC_CS
        with open(os.path.join(self.src, 'ppu_recomp_000.cpp'), 'w') as f:
            f.write(self.chunk)
        with open(os.path.join(self.src, 'ppu_recomp_table.cpp'), 'w') as f:
            f.write('/* table */\n')

    def tearDown(self):
        shutil.rmtree(self.td, ignore_errors=True)

    def run_lift(self, dst, extra=(), cwd=None):
        cmd = [sys.executable, LIFT_OPT, self.src, dst, *extra]
        return subprocess.run(cmd, capture_output=True, text=True, timeout=120, cwd=cwd)

    # --- defaults and refusals -------------------------------------------------------------------------------

    def test_default_passes_are_drain_cs_cr_and_never_noalias(self):
        self.assertEqual(tuple(self.lo.DEFAULT_PASSES), ('drain', 'mem', 'cs', 'cr', 'vscr', 'vbyte', 'nan', 'tail'))
        self.assertNotIn('noalias', self.lo.DEFAULT_PASSES)
        self.assertNotIn('noalias', self.lo.ALLOWED_PASSES)

    def test_noalias_and_so_are_refused(self):
        for p in ('noalias', 'so'):
            with self.subTest(pass_=p):
                r = self.run_lift(os.path.join(self.td, 'dst_' + p), ['--passes', p])
                self.assertNotEqual(r.returncode, 0)
                self.assertIn('not enabled for this tree', r.stderr)
                self.assertFalse(os.path.exists(os.path.join(self.td, 'dst_' + p, 'ppu_recomp_000.cpp')))

    # --- transforms -------------------------------------------------------------------------------------------

    def test_transforms_land_and_summary_is_printed(self):
        dst = os.path.join(self.td, 'dst')
        r = self.run_lift(dst)
        self.assertEqual(r.returncode, 0, r.stderr)
        m = re.search(r'lift_opt: (\d+) files, (\d+) written \((.*?)\); drain: (\d+) DRAIN_TRAMPOLINE macros rewritten; '
                      r'cs/cr: (\d+) lines removed', r.stdout)
        self.assertIsNotNone(m, r.stdout)
        self.assertEqual(m.group(1), '3')
        self.assertEqual(m.group(3), 'cr,cs,drain,mem,nan,tail,vbyte,vscr')
        self.assertEqual(m.group(4), '1')
        self.assertGreater(int(m.group(5)), 0)
        with open(os.path.join(dst, 'ppu_recomp_000.cpp')) as f:
            out = f.read()
        self.assertIn('ppu_drain_slow', out)                     # drain: out-of-line slow path
        self.assertNotIn('cr_val', out)                           # cr: compare fused into the branch
        self.assertNotIn('vm_write64(ctx->gpr[1] + 0xB0', out)    # cs: dead register save removed
        self.assertNotIn('vm_write64(ctx->gpr[1] + 0xD8', out)
        self.assertIn('vm_write64(ctx->gpr[1] + -0xE0', out)      # the stdu itself is not a register save
        self.assertTrue(os.path.exists(os.path.join(dst, 'ppu_opt_rt.cpp')))
        with open(os.path.join(dst, 'lift_opt_tail.h')) as f:      # tail: header written, no trampoline writes left
            self.assertIn('#define LIFT_OPT_TAIL_NODRAIN 1', f.read())

    # --- determinism ------------------------------------------------------------------------------------------

    def test_output_is_deterministic_across_runs_and_job_counts(self):
        outs = []
        for name, extra in (('a', ['-j', '1']), ('b', ['-j', '1']), ('c', ['-j', '2'])):
            dst = os.path.join(self.td, name)
            r = self.run_lift(dst, extra)
            self.assertEqual(r.returncode, 0, r.stderr)
            snap = {}
            for n in sorted(os.listdir(dst)):
                with open(os.path.join(dst, n), 'rb') as f:
                    snap[n] = f.read()
            outs.append(snap)
        self.assertEqual(outs[0], outs[1])
        self.assertEqual(outs[0], outs[2])

    # --- syntax -----------------------------------------------------------------------------------------------

    def test_output_compiles_with_fsyntax_only(self):
        cc = compiler()
        if cc is None:
            self.skipTest('no clang++ or g++ on PATH')
        dst = os.path.join(self.td, 'dst')
        r = self.run_lift(dst)
        self.assertEqual(r.returncode, 0, r.stderr)
        for n in ('ppu_recomp_000.cpp', 'ppu_opt_rt.cpp'):
            with self.subTest(file=n):
                path = os.path.join(dst, n)
                if not os.path.exists(path):
                    self.fail('%s missing from output' % n)
                cmd = [cc, '-fsyntax-only', '-std=c++17', '-Wall', '-Wno-unused-function', '-I', self.src,
                       '-I', dst, *sum((['-I', d] for d in RUNTIME_INCLUDES), []), path]
                p = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
                self.assertEqual(p.returncode, 0, p.stderr[-2000:])

    def test_unoptimised_control_compiles_too(self):
        cc = compiler()
        if cc is None:
            self.skipTest('no clang++ or g++ on PATH')
        p = subprocess.run([cc, '-fsyntax-only', '-std=c++17', '-I', self.src,
                            *sum((['-I', d] for d in RUNTIME_INCLUDES), []),
                            os.path.join(self.src, 'ppu_recomp_000.cpp')],
                           capture_output=True, text=True, timeout=300)
        self.assertEqual(p.returncode, 0, p.stderr[-2000:])


if __name__ == '__main__':
    unittest.main()
