"""Keep Xbox telemetry off the UI path and offline hook behavior explicit."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class TelemetryAndOfflineTests(unittest.TestCase):
    def test_memory_queries_are_confined_to_worker(self):
        text = (ROOT / 'xbox/XboxShell.cpp').read_text()
        start = text.index('static DWORD WINAPI memory_telemetry_thread(')
        end = text.index('void XboxShell::Run()', start)
        worker = text[start:end]
        for name in ('AppMemoryUsage()', 'AppMemoryUsageLimit()'):
            self.assertEqual(text.count(name), 1)
            self.assertIn(name, worker)
        self.assertIn('THREAD_PRIORITY_LOWEST', worker)
        self.assertIn('WaitForSingleObject(stop, 2000)', worker)
        self.assertIn('4096ull', worker)
        self.assertIn('4608ull', worker)
        self.assertIn('m_telemetryThread = CreateThread', text)
        self.assertIn('SetEvent(m_telemetryStop)', text)

    def test_offline_hooks_compile_and_are_inert(self):
        cc = shutil.which('c++')
        if not cc:
            self.skipTest('no host C++ compiler')
        with tempfile.TemporaryDirectory() as tmp:
            fixture = Path(tmp) / 'test.cpp'
            fixture.write_text('''extern "C" {
int br_on(); int br_take_souls(); int coop_mode(); int coop_poll();
unsigned coop_pad_inject(); int coop_souls_fix(int); double coop_lua_query(const char*);
}
int main() {
  return br_on() || br_take_souls() || coop_mode() || coop_poll() ||
         coop_pad_inject() != ~0u || coop_souls_fix(12) != -1 || coop_lua_query("") != 0;
}''')
            exe = Path(tmp) / 'test'
            subprocess.run([cc, str(fixture), str(ROOT / 'project/ds_net_extras_stubs.cpp'),
                            '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    unittest.main()
