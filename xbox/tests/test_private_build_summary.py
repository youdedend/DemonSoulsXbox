"""Private build summaries never reproduce compiler diagnostics."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / 'summarize_private_build.py'


class PrivateSummaryTest(unittest.TestCase):
    def test_only_fixed_labels_and_counts_are_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / 'compiler.log'
            log.write_text('FAILED: private_game_name.cpp.o\n'
                           'secret.cpp:3: fatal error: file not found\n'
                           'private.obj: unresolved external symbol hidden_game_symbol\n'
                           'ninja: build stopped: subcommand failed.\n', encoding='utf-8')
            result = subprocess.run([sys.executable, str(SCRIPT), str(log)],
                                    check=True, capture_output=True, text=True)
        self.assertEqual(result.stderr, '')
        self.assertEqual(result.stdout.strip(),
            '::notice::Private build summary (counts only): failed_commands=1 '
            'compiler_errors=1 linker_errors=1 memory_exhaustion=0 missing_files=1 '
            'undeclared_identifier=0 unknown_type=0 syntax_error=0 type_mismatch=0 '
            'compiler_crash=0 ninja_stopped=1')
        for secret in ('private_game_name', 'secret.cpp', 'hidden_game_symbol'):
            self.assertNotIn(secret, result.stdout)

    def test_known_error_types_use_fixed_counts(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / 'log'
            log.write_text("private: error: use of undeclared identifier 'secret'\n"
                           "private: error: unknown type name 'secret_type'\n"
                           "private: error: expected ';'\n"
                           "private: error: invalid operands to binary expression\n", encoding='utf-8')
            output = subprocess.check_output([sys.executable, str(SCRIPT), str(log)], text=True)
        for category in ('undeclared_identifier', 'unknown_type', 'syntax_error', 'type_mismatch'):
            self.assertIn(category + '=1', output)
        self.assertNotIn('secret', output)

    def test_missing_log_does_not_expose_path(self):
        result = subprocess.run([sys.executable, str(SCRIPT), '/missing/secret-name'],
                                check=True, capture_output=True, text=True)
        self.assertNotIn('secret-name', result.stdout + result.stderr)
        self.assertIn('summary unavailable', result.stdout)


if __name__ == '__main__':
    unittest.main()
