#!/usr/bin/env python3
"""No-network tests for source selection and private archive safety."""
import importlib.util
import io
import os
from pathlib import Path
import struct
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
        with patch.dict(os.environ, {'GITHUB_EVENT_NAME': 'workflow_dispatch', 'RECOMP_MODE': 'full'}, clear=True):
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

    def test_eboot_runs_real_lifter(self):
        # Synthetic PPC64 prologue/epilogue only, no copyrighted game data.
        with tempfile.TemporaryDirectory() as tmp:
            envfile = Path(tmp) / 'env'
            def download(url, dest):
                code = bytes.fromhex('7c0802a6 f8010010 f821ff81 38210080 e8010010 7c0803a6 4e800020')
                elf = bytearray(0x1000)
                elf[:16] = b'\x7fELF\x02\x02\x01' + bytes(9)
                struct.pack_into('>HHIQQQIHHHHHH', elf, 16, 2, 21, 1, 0x10000, 64, 0, 0, 64, 56, 1, 0, 0, 0)
                struct.pack_into('>IIQQQQQQ', elf, 64, 1, 5, 0x1000, 0x10000, 0x10000, len(code), len(code), 0x1000)
                dest.write_bytes(elf + code)
            with patch.dict(os.environ, {'GITHUB_EVENT_NAME': 'workflow_dispatch', 'RECOMP_MODE': 'full',
                    'RECOMP_ARCHIVE_URL': '', 'RECOMP_EBOOT_URL': 'https://private',
                    'RUNNER_TEMP': tmp, 'GITHUB_ENV': str(envfile)}, clear=False), patch.object(p, 'download', download):
                p.main()
            self.assertIn('RECOMP_BUILD_KIND=full', envfile.read_text())
            self.assertFalse((Path(tmp) / 'ds-private-recomp/input').exists())


if __name__ == '__main__':
    unittest.main()
