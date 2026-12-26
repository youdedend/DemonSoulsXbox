"""Full private builds cap compiler parallelism while dry-run stays unchanged."""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]


class PrivateBuildParallelTest(unittest.TestCase):
    def test_full_build_retains_bounded_parallelism_and_keep_going(self):
        workflow = (ROOT / '.github/workflows/uwp-port.yml').read_text()
        self.assertIn('cmake --build build --config Release --parallel 2 -- -k 0 > build-output.log 2>&1', workflow)
        self.assertIn('cmake --build build --config Release -- -k 0 2>&1 | tee build-output.log', workflow)


if __name__ == '__main__':
    unittest.main()
