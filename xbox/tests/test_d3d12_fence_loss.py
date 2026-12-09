"""Host-side sentinel check plus guard against bypassing the fenced read."""
import pathlib
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


class FenceLossTest(unittest.TestCase):
    def test_sentinel(self):
        cc = shutil.which('cc')
        if not cc:
            self.skipTest('no host C compiler')
        with tempfile.TemporaryDirectory() as tmp:
            source = pathlib.Path(tmp) / 'test.c'
            source.write_text('''#include "rsx_fence_status.h"
int main(void) {
    return !rsx_fence_device_removed(UINT64_MAX) ||
           rsx_fence_device_removed(UINT64_MAX - 1) || rsx_fence_device_removed(0);
}''')
            exe = pathlib.Path(tmp) / 'test'
            subprocess.run([cc, '-std=c11', '-I', str(ROOT / 'ps3recomp/libs/video'),
                            str(source), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_production_helper_latches_and_logs_once(self):
        from test_guest_boot_guards import run_fixture
        text = (ROOT / 'ps3recomp/libs/video/rsx_d3d12_backend.c').read_text()
        start = text.index('static int fence_completed(')
        end = text.index('\nstatic void wait_for_gpu', start)
        helper = text[start:end]
        run_fixture('fence_removal', r'''#include <stdint.h>
#include <cassert>
#include <cstdarg>
using u64=uint64_t; using HRESULT=long;
static long InterlockedCompareExchange(volatile long* p, long x, long c) { long old=*p; if(old==c)*p=x; return old; }
static int logs=0, reads=0, reasons=0;
static void D3D_LOG(const char*,...) { ++logs; }
static int rsx_fence_device_removed(uint64_t value) { return value == UINT64_MAX; }
struct Fence; struct Device;
struct FV { u64 (*GetCompletedValue)(Fence*); }; struct DV { HRESULT (*GetDeviceRemovedReason)(Device*); };
struct Fence { FV* lpVtbl; }; struct Device { DV* lpVtbl; };
static u64 value=0;
static u64 get(Fence*) { ++reads; return value; }
static HRESULT reason(Device*) { ++reasons; return -1; }
static FV fv{get}; static DV dv{reason}; static Fence fence{&fv}; static Device device{&dv};
static struct { volatile long fence_device_lost; Fence* fence; Device* device; } s_d3d{0,&fence,&device};
''' + helper + r'''int main() {
    u64 completed=0; value=8; assert(fence_completed(&completed) && completed==8);
    value=UINT64_MAX; assert(!fence_completed(&completed));
    assert(s_d3d.fence_device_lost && logs==1 && reasons==1 && reads==2);
    assert(!fence_completed(&completed)); assert(logs==1 && reasons==1 && reads==2);
}
''')

    def test_all_reads_use_latched_helper(self):
        text = (ROOT / 'ps3recomp/libs/video/rsx_d3d12_backend.c').read_text()
        self.assertEqual(text.count('->GetCompletedValue('), 1)
        self.assertIn('rsx_fence_device_removed(*completed)', text)
        self.assertIn('InterlockedCompareExchange(&s_d3d.fence_device_lost', text)


if __name__ == '__main__':
    unittest.main()
