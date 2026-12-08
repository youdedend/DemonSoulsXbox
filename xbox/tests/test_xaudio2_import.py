#!/usr/bin/env python3
"""Named/ordinal SDK imports pass; loader, absent and malformed evidence fail."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
from check_xaudio2_import import verify


class ImportAuditTests(unittest.TestCase):
    symbols = "00A 00000000 UNDEF notype () External | __imp_XAudio2Create\n"
    ordinal = "Section contains the following imports:\r\n\r\n    XAUDIO2_9.dll\r\n       7 [NONAME]\r\n"

    def test_sdk_ordinal(self):
        self.assertIn("ordinal", verify(self.symbols, self.ordinal))

    def test_sdk_named(self):
        self.assertIn("named", verify(self.symbols, self.ordinal + " 7 XAudio2Create\n"))

    def test_sdk_versioned(self):
        self.assertIn("WithVersionInfo", verify(self.symbols.replace("XAudio2Create", "XAudio2CreateWithVersionInfo"), self.ordinal))

    def test_loader_is_not_direct_import(self):
        with self.assertRaises(ValueError):
            verify("00A UNDEF notype External | __imp_LoadLibraryExW\n", self.ordinal)

    def test_defined_local_function_is_not_import(self):
        with self.assertRaises(ValueError):
            verify(self.symbols.replace("UNDEF", "SECT3"), self.ordinal)

    def test_empty_or_non_audio_pe_rejected(self):
        for imports in ("", "KERNEL32.dll\n", "xaudio2_8.dll\n", "just a string mentioning xaudio2_9.dll here"):
            with self.subTest(imports=imports), self.assertRaises(ValueError):
                verify(self.symbols, imports)

    def test_truncated_or_string_symbol_rejected(self):
        for symbols in ("", "XAudio2Create", self.symbols.replace("__imp_", "")):
            with self.subTest(symbols=symbols), self.assertRaises(ValueError):
                verify(symbols, self.ordinal)


if __name__ == "__main__":
    unittest.main()
