#!/usr/bin/env python3
"""No-network tests for source selection and private archive safety."""
import importlib.util
import hashlib
import io
import os
from pathlib import Path
import struct
import subprocess
import shutil
import tarfile
import tempfile
import unittest
from unittest.mock import patch
import zipfile

spec = importlib.util.spec_from_file_location('prepare', Path(__file__).parents[1] / 'prepare_recomp.py')
p = importlib.util.module_from_spec(spec)
spec.loader.exec_module(p)


class PrepareTests(unittest.TestCase):
    def test_archive_paths(self):
        for bad in ('../escape', '/absolute', 'C:/escape', 'dir/../../file', '..\\escape'):
            with self.assertRaises(ValueError):
                p.safe_name(bad)

    def test_zip_and_tar(self):
        for kind in ('zip', 'tar'):
            with self.subTest(kind=kind), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                files = {'lift/ppu_recomp.h': b'header',
                         'lift/table.c': b'const uint64_t function_table_count = 17;'}
                archive = root / 'archive'
                if kind == 'zip':
                    with zipfile.ZipFile(archive, 'w') as z:
                        for name, data in files.items():
                            z.writestr(name, data)
                else:
                    with tarfile.open(archive, 'w') as t:
                        for name, data in files.items():
                            info = tarfile.TarInfo(name); info.size = len(data)
                            t.addfile(info, io.BytesIO(data))
                p.unpack(archive, root / 'out')
                self.assertEqual(p.validate_sources(root / 'out'), root / 'out/lift')
                (root / 'out/lift/table.c').write_text('const uint64_t function_table_count = 0;')
                with self.assertRaises(ValueError):
                    p.validate_sources(root / 'out')

    def test_spu_detection_and_partial_rejection(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.assertIsNone(p.validate_spu(root))
            (root / 'spu').mkdir()
            (root / 'spu/spu_workloads.c').write_text('registry')
            with self.assertRaises(ValueError):
                p.validate_spu(root)
            (root / 'spu/image').mkdir()
            (root / 'spu/image/spu_recomp.c').write_text('lifted')
            self.assertEqual(p.validate_spu(root), root / 'spu')
            (root / 'other/image').mkdir(parents=True)
            (root / 'other/image/spu_recomp.c').write_text('lifted')
            with self.assertRaises(ValueError):
                p.validate_spu(root)

    def test_private_archive_spu_selection(self):
        with tempfile.TemporaryDirectory() as tmp:
            envfile, out = Path(tmp) / 'env', Path(tmp) / 'output'
            def download(url, dest):
                with zipfile.ZipFile(dest, 'w') as z:
                    z.writestr('ppu/ppu_recomp.h', 'header')
                    z.writestr('ppu/table.c', 'const uint64_t function_table_count = 3;')
                    z.writestr('spu/spu_workloads.c', 'registry')
                    z.writestr('spu/image/spu_recomp.c', 'source')
            with patch.dict(os.environ, {'GITHUB_EVENT_NAME': 'workflow_dispatch', 'RECOMP_MODE': 'full',
                    'RECOMP_ARCHIVE_URL': 'https://private', 'RUNNER_TEMP': tmp,
                    'GITHUB_ENV': str(envfile), 'GITHUB_OUTPUT': str(out)}, clear=True), patch.object(p, 'download', download):
                p.main()
            self.assertIn('RECOMP_BUILD_KIND=full-static-ppu-spu', envfile.read_text())
            self.assertIn('PORT_ENABLE_SPU=ON', envfile.read_text())
            self.assertIn('kind=full-static-ppu-spu', out.read_text())

    def test_raw_spu_job_validation_fails_closed(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            payload = root / 'input'
            payload.write_bytes(b'12345678')
            for jobs in [[(0, 8, '0000000000000000')], [(4, 8, '0000000000000000')]]:
                with self.subTest(jobs=jobs), self.assertRaises(ValueError):
                    p.write_raw_spu_jobs(payload, jobs, root / 'out')
                self.assertFalse((root / 'out').exists())

    def test_reject_links_and_oversize(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            with tarfile.open(root / 'tar', 'w') as t:
                link = tarfile.TarInfo('link'); link.type = tarfile.SYMTYPE; link.linkname = '/escape'
                t.addfile(link)
            with self.assertRaises(ValueError):
                p.unpack(root / 'tar', root / 'out')
            with zipfile.ZipFile(root / 'zip', 'w') as z:
                z.writestr('large', 'abc')
            with patch.object(p, 'MAX_EXTRACT', 2), self.assertRaises(ValueError):
                p.unpack(root / 'zip', root / 'out2')

    def test_selection(self):
        for event, mode, url, expected in [('push', 'auto', '', 'hardware-dry-run'),
                                         ('pull_request', 'auto', 'https://private', 'hardware-dry-run'),
                                         ('workflow_dispatch', 'stub', 'https://private', 'hardware-dry-run')]:
            with tempfile.TemporaryDirectory() as tmp, self.subTest(event=event, mode=mode):
                envfile = Path(tmp) / 'env'
                with patch.dict(os.environ, {'GITHUB_EVENT_NAME': event, 'RECOMP_MODE': mode,
                        'RECOMP_ARCHIVE_URL': url, 'RECOMP_EBOOT_URL': '', 'GITHUB_ENV': str(envfile)}, clear=True), \
                        patch.object(p, 'download', side_effect=AssertionError('network unexpected')):
                    p.main()
                self.assertIn('RECOMP_BUILD_KIND=' + expected, envfile.read_text())
        with patch.dict(os.environ, {'GITHUB_EVENT_NAME': 'pull_request', 'RECOMP_MODE': 'full'}, clear=True):
            with self.assertRaises(ValueError):
                p.main()

    def test_private_archive_selection(self):
        with tempfile.TemporaryDirectory() as tmp:
            envfile = Path(tmp) / 'env'
            def download(url, dest):
                with zipfile.ZipFile(dest, 'w') as z:
                    z.writestr('ppu_recomp.h', 'header')
                    z.writestr('table.cpp', 'const uint64_t function_table_count = 42;')
            with patch.dict(os.environ, {'GITHUB_EVENT_NAME': 'workflow_dispatch', 'RECOMP_MODE': 'full',
                    'RECOMP_ARCHIVE_URL': 'https://private', 'RECOMP_EBOOT_URL': '',
                    'RUNNER_TEMP': tmp, 'GITHUB_ENV': str(envfile)}, clear=True), patch.object(p, 'download', download):
                p.main()
            self.assertIn('RECOMP_BUILD_KIND=full', envfile.read_text())
            self.assertFalse((Path(tmp) / 'ds-private-recomp/input').exists())

    def test_private_release_download_allows_public_and_requires_exact_asset(self):
        import json
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            env = {'GITHUB_REPOSITORY': 'owner/repo', 'GH_TOKEN': 'not-a-real-token'}
            def fake_run(args, **kwargs):
                if args[1:3] == ['repo', 'view']:
                    return subprocess.CompletedProcess(args, 0, stdout=b'{"isPrivate":true}')
                if args[1:3] == ['release', 'view']:
                    body = {'isDraft': False, 'assets': [{'name': 'EBOOT.elf', 'size': 4}]}
                    return subprocess.CompletedProcess(args, 0, stdout=json.dumps(body).encode())
                self.assertEqual(args[1:3], ['release', 'download'])
                self.assertIn('EBOOT.elf', args)
                (root / 'input').write_bytes(b'test')
                return subprocess.CompletedProcess(args, 0)
            with patch.dict(os.environ, env, clear=True), patch.object(p.subprocess, 'run', fake_run):
                p.download_private_release(root / 'input', root)
                self.assertEqual((root / 'input').read_bytes(), b'test')
            # Owner decision 2026-12-11: a public repository is allowed (the
            # private Actions minutes quota ran out); the release must still be
            # published and carry exactly one EBOOT.elf asset of valid size.
            def fake_public(args, **kwargs):
                if args[1:3] == ['repo', 'view']:
                    return subprocess.CompletedProcess(args, 0, stdout=b'{"isPrivate":false}')
                if args[1:3] == ['release', 'view']:
                    body = {'isDraft': False, 'assets': [{'name': 'other.bin', 'size': 4}]}
                    return subprocess.CompletedProcess(args, 0, stdout=json.dumps(body).encode())
                self.fail('unexpected download without an EBOOT.elf asset')
            with patch.dict(os.environ, env, clear=True), patch.object(p.subprocess, 'run',
                    side_effect=fake_public) as call:
                with self.assertRaises(ValueError):
                    p.download_private_release(root / 'input', root)
                self.assertEqual(call.call_count, 2)

    def test_private_release_not_used_on_pr_or_stub(self):
        for event, mode in [('pull_request', 'auto'), ('workflow_dispatch', 'stub')]:
            with tempfile.TemporaryDirectory() as tmp, self.subTest(event=event, mode=mode):
                envfile = Path(tmp) / 'env'
                with patch.dict(os.environ, {'GITHUB_EVENT_NAME': event, 'RECOMP_MODE': mode,
                        'RECOMP_PRIVATE_RELEASE': '1', 'GITHUB_ENV': str(envfile)}, clear=True), \
                        patch.object(p, 'download_private_release', side_effect=AssertionError('unexpected download')):
                    p.main()
                self.assertIn('RECOMP_BUILD_KIND=hardware-dry-run', envfile.read_text())

    def test_eboot_with_spu_runs_both_pipelines(self):
        self.test_eboot_runs_real_lifter(with_spu=True)

    def test_pc_recipe_lifts_reviewed_raw_jobs(self):
        self.test_eboot_runs_real_lifter(with_spu=True, with_recipe=True)

    def test_eboot_runs_real_lifter(self, with_spu=False, with_recipe=False):
        # Synthetic PPC64 prologue/epilogue only, no copyrighted game data.
        with tempfile.TemporaryDirectory() as tmp:
            envfile = Path(tmp) / 'env'
            def download(url, dest):
                code = bytes.fromhex('3860002a 4e800020') + bytes(56)  # li r3,42; blr
                # Real ELFv1 entry OPD, text+data segments and OPD section.
                elf = bytearray(0x2200)
                elf[:16] = b'\x7fELF\x02\x02\x01' + bytes(9)
                struct.pack_into('>HHIQQQIHHHHHH', elf, 16, 2, 21, 1, 0x20000, 64, 0x200, 0, 64, 56, 3, 64, 2, 0)
                struct.pack_into('>IIQQQQQQ', elf, 64, 1, 5, 0x1000, 0x10000, 0x10000, len(code), len(code), 0x1000)
                struct.pack_into('>IIQQQQQQ', elf, 120, 1, 6, 0x2000, 0x20000, 0x20000, 0x200, 0x200, 0x1000)
                struct.pack_into('>IIQQQQIIQQ', elf, 0x240, 0, 1, 3, 0x20000, 0x2000, 8, 0, 0, 8, 0)
                elf[0x1000:0x1000+len(code)] = code
                struct.pack_into('>II', elf, 0x2000, 0x10000, 0x20008)
                struct.pack_into('>IIQQQQQQ', elf, 176, 0x60000002, 4, 0x2100, 0x20100, 0x20100, 32, 32, 4)
                struct.pack_into('>IIIIIIII', elf, 0x2100, 32, 0x1B434CEC, 0, 0, 0, 0, 0x20120, 0x20140)
                elf[0x2120] = 32
                struct.pack_into('>H', elf, 0x2126, 1)
                struct.pack_into('>III', elf, 0x2130, 0x20150, 0x20170, 0x20180)
                elf[0x2150:0x2157] = b'cellFs\0'
                struct.pack_into('>I', elf, 0x2170, 0x12345678)
                struct.pack_into('>I', elf, 0x2180, 0x10020)
                if with_spu:
                    fixture_path = Path(__file__).resolve().parents[2] / 'ps3recomp/tools/test_spu_program_pipeline.py'
                    fixture_spec = importlib.util.spec_from_file_location('spu_fixture', fixture_path)
                    fixture = importlib.util.module_from_spec(fixture_spec)
                    fixture_spec.loader.exec_module(fixture)
                    elf.extend(fixture.elf())
                if with_recipe:
                    # Synthetic SPU il r3,7; bi r0, not a game asset.
                    job = bytes.fromhex('40800383 35000000')
                    offset = len(elf)
                    elf.extend(job)
                    fingerprint = 1469598103934665603
                    for byte in job:
                        fingerprint = ((fingerprint ^ byte) * 1099511628211) & 0xffffffffffffffff
                    digest = hashlib.sha256(elf).hexdigest()
                    p.PC_REGIONS[digest] = (0x10040, [(offset, len(job), f'{fingerprint:016X}')])
                    self.addCleanup(p.PC_REGIONS.pop, digest, None)
                dest.write_bytes(elf)
            with patch.dict(os.environ, {'GITHUB_EVENT_NAME': 'workflow_dispatch', 'RECOMP_MODE': 'full',
                    'RECOMP_ARCHIVE_URL': '', 'RECOMP_EBOOT_URL': 'https://private',
                    'RUNNER_TEMP': tmp, 'GITHUB_ENV': str(envfile)}, clear=False), patch.object(p, 'download', download):
                p.main()
            self.assertIn('RECOMP_BUILD_KIND=' + ('full-static-ppu-spu' if with_spu else 'full-static-ppu'), envfile.read_text())
            self.assertIn('PORT_ENABLE_SPU=' + ('ON' if with_spu else 'OFF'), envfile.read_text())
            self.assertFalse((Path(tmp) / 'ds-private-recomp/input').exists())
            if with_recipe:
                self.assertTrue((Path(tmp) / 'ds-private-recomp/spu/jobmods_register.c').exists())
                self.assertTrue(list((Path(tmp) / 'ds-private-recomp/spu').glob('job_*/spu_recomp.c')))
            # Execute the real lifter output through its generated function table.
            # Synthetic fixture only: this is NOT evidence of a retail game boot.
            compiler = shutil.which('c++')
            if compiler and not with_recipe:
                sources = Path(tmp) / 'ds-private-recomp/sources'
                harness = sources / 'harness.cpp'
                harness.write_text('''#include "ppu_recomp.h"
#include <cassert>
extern "C" void ps3_hle_call(uint32_t nid, ppu_context* ctx) {
    assert(nid == 0x12345678);
    ctx->gpr[3] = 123;
}
int main() {
    assert(function_table_count >= 2);
    bool entry=false, hle=false;
    ppu_context ctx{};
    ctx.gpr[2] = 0x20008;
    for (uint64_t i=0; i<function_table_count; ++i) {
        if (function_table[i].addr == 0x10000) {
            function_table[i].func(&ctx);
            assert(ctx.gpr[3] == 42);
            entry=true;
        }
        if (function_table[i].addr == 0x10020) {
            function_table[i].func(&ctx);
            assert(ctx.gpr[3] == 123);
            hle=true;
        }
    }
    return entry && hle ? 0 : 1;
}
''')
                exe = Path(tmp) / 'lifted-entry'
                subprocess.run([compiler, '-std=c++20', '-O2', '-I'+str(sources), '-I'+str(Path(__file__).resolve().parents[2] / 'ps3recomp/runtime/ppu'),
                                *map(str, sources.glob('*.c')), *map(str, sources.glob('*.cpp')),
                                '-o', str(exe)], check=True)
                subprocess.run([str(exe)], check=True, timeout=10)


    def test_run_spu_opt_counts_private_log_and_opt_out(self):
        import contextlib
        import io
        repo = Path(__file__).resolve().parents[2]
        body = ('#include "spu_recomp.h"\n'
                'void spu_func_00002000(spu_context* ctx) {\n'
                'loc_00002C20:\n    ctx->gpr[8] = spu_ls_read32(ctx, 4);\n'
                'loc_000063C8:\n    ctx->gpr[9] = spu_ls_read128(ctx, 16);\n}\n')
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'spu'
            image = root / 'spu_0010_at_01818080'
            image.mkdir(parents=True)
            (root / 'spu_workloads.c').write_text('/* registry */\n')
            (image / 'spu_recomp.h').write_text('#pragma once\n#include "../../runtime/spu/spu_context.h"\n')
            (image / 'spu_recomp.c').write_text(body)
            work = Path(tmp) / 'work'
            work.mkdir()
            out = io.StringIO()
            with patch.dict(os.environ, {'DES_SPU_OPT': '1'}), contextlib.redirect_stdout(out):
                result = p.run_spu_opt(root, repo, work)
            self.assertEqual(result, work / 'spu_opt')
            lines = out.getvalue().splitlines()
            self.assertTrue(lines and all(line.startswith('spu_opt: ') for line in lines), lines)
            counts = [line for line in lines if line.startswith('spu_opt: files=')]
            self.assertEqual(len(counts), 1)
            self.assertIn('synth2_ramp=1 synth2_mix=1', counts[0])
            self.assertNotIn(str(root), out.getvalue())
            log = (work / 'spu_opt-private.log').read_text()
            self.assertIn('spu_opt: files=', log)
            self.assertIn('spu_synth2_ramp_passes(ctx);', (work / 'spu_opt/spu_0010_at_01818080/spu_recomp.c').read_text())
            self.assertEqual(body, (image / 'spu_recomp.c').read_text())  # source never modified

            opt_out = Path(tmp) / 'opt_out'
            opt_out.mkdir()
            out2 = io.StringIO()
            with patch.dict(os.environ, {'DES_SPU_OPT': '0'}), contextlib.redirect_stdout(out2):
                self.assertEqual(p.run_spu_opt(root, repo, opt_out), root)
            self.assertFalse((opt_out / 'spu_opt').exists())
            self.assertFalse((opt_out / 'spu_opt-private.log').exists())
            self.assertTrue(out2.getvalue().startswith('spu_opt: DES_SPU_OPT=0'))

    def _stub_header_dir(self, tmp):
        """A lifted-layout directory holding the CI stub ppu_recomp.h (its struct matches the lifter's)."""
        stub = Path(__file__).resolve().parents[1] / 'ci_stub_recomp' / 'ppu_recomp.h'
        d = Path(tmp) / 'lifted'
        d.mkdir()
        shutil.copy(stub, d / 'ppu_recomp.h')
        return d

    def test_ppu_resv_filter_injects_once_and_is_idempotent(self):
        import contextlib
        import io
        with tempfile.TemporaryDirectory() as tmp, patch.dict(os.environ, {'DES_PPU_RESV_FILTER': '1'}):
            d = self._stub_header_dir(tmp)
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(p.ensure_ppu_resv_filter(d), 'injected')
            self.assertEqual(out.getvalue().strip(), 'ppu_resv_filter: injected')
            text = (d / 'ppu_recomp.h').read_text()
            self.assertIn('PPU_RESV_ADDR_T reserve_addr;', text)
            self.assertNotIn('uint64_t reserve_addr;', text)
            # the block sits before the struct, and the struct's own definition is unchanged otherwise
            self.assertLess(text.index('struct ppu_resv_addr {'), text.index('typedef struct ppu_context {'))
            self.assertLess(text.index('#ifndef PPU_RESV_FILTER_WORDS'), text.index('typedef struct ppu_context {'))
            self.assertIn('static_assert(sizeof(ppu_resv_addr) == sizeof(uint64_t), "ppu_resv_addr size");', text)
            self.assertIn('#define PPU_RESV_FILTER_WORDS 1024', text)
            # second run: no change, present
            before = (d / 'ppu_recomp.h').read_bytes()
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(p.ensure_ppu_resv_filter(d), 'present')
            self.assertEqual(out.getvalue().strip(), 'ppu_resv_filter: present')
            self.assertEqual((d / 'ppu_recomp.h').read_bytes(), before)

    def test_ppu_resv_filter_opt_out_and_unknown_struct(self):
        import contextlib
        import io
        with tempfile.TemporaryDirectory() as tmp:
            d = self._stub_header_dir(tmp)
            before = (d / 'ppu_recomp.h').read_bytes()
            out = io.StringIO()
            with patch.dict(os.environ, {'DES_PPU_RESV_FILTER': '0'}), contextlib.redirect_stdout(out):
                self.assertEqual(p.ensure_ppu_resv_filter(d), 'skipped')
            self.assertEqual(out.getvalue().strip(), 'ppu_resv_filter: skipped')
            self.assertEqual((d / 'ppu_recomp.h').read_bytes(), before)
            # no reserve_addr inside the struct: nothing is injected
            (d / 'ppu_recomp.h').write_text('typedef struct ppu_context {\n    uint64_t lr;\n} ppu_context;\n')
            with patch.dict(os.environ, {'DES_PPU_RESV_FILTER': '1'}), contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(p.ensure_ppu_resv_filter(d), 'skipped')
            self.assertNotIn('PPU_RESV_ADDR_T', (d / 'ppu_recomp.h').read_text())

    def test_ppu_resv_filter_cpp_marks_the_filter(self):
        import contextlib
        import io
        compiler = shutil.which('c++') or shutil.which('g++') or shutil.which('clang++')
        if compiler is None:
            self.skipTest('no host C++ compiler')
        with tempfile.TemporaryDirectory() as tmp:
            d = self._stub_header_dir(tmp)
            with patch.dict(os.environ, {'DES_PPU_RESV_FILTER': '1'}), contextlib.redirect_stdout(io.StringIO()):
                p.ensure_ppu_resv_filter(d)
            src = Path(tmp) / 'check.cpp'
            src.write_text(
                '#include "ppu_recomp.h"\n'
                '#include <cstdio>\n'
                'uint64_t g_ppu_resv_filter[PPU_RESV_FILTER_WORDS];\n'
                'static_assert(sizeof(PPU_RESV_ADDR_T) == 8, "size");\n'
                'int main() {\n'
                '    ppu_context c{};\n'
                '    c.reserve_addr = 0x40080ull;\n'
                '    int marked = ppu_resv_filter_test(0x40080u);\n'
                '    c.reserve_addr = 0;\n'
                '    int zero_clear = ppu_resv_filter_test(0u);\n'
                '    return (sizeof(c.reserve_addr) == 8 && marked == 1 && zero_clear == 0) ? 0 : 1;\n'
                '}\n')
            exe = Path(tmp) / 'check'
            r = subprocess.run([compiler, '-std=c++17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                                '-I', str(d), str(src), '-o', str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr[-800:])
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)



if __name__ == '__main__':
    unittest.main()
