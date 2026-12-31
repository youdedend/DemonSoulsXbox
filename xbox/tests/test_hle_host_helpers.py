"""Host-only helpers must never be exposed as guest firmware imports."""
import importlib.util
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / 'ps3recomp' / 'tools'
sys.path.insert(0, str(TOOLS))
spec = importlib.util.spec_from_file_location('gen_hle_nids', TOOLS / 'gen_hle_nids.py')
gen = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gen)


class HostHelpersTest(unittest.TestCase):
    def test_audio_dry_run_is_not_a_guest_export(self):
        names = {name for _, name in gen.scan(ROOT / 'ps3recomp/libs/audio/cellAudio.c')}
        self.assertNotIn('cellAudioHardwareDryRun', names)
        self.assertIn('cellAudioInit', names)


if __name__ == '__main__':
    unittest.main()
