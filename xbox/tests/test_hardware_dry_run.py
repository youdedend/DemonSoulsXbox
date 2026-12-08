#!/usr/bin/env python3
"""Compile the real dry-run branch against fault-injected device/loader mocks.

This proves fail-closed control flow, not Xbox device behavior.
"""
from pathlib import Path
from test_guest_boot_guards import run_fixture

ROOT = Path(__file__).resolve().parents[2]


def block(text, marker):
    start = text.index('{', text.index(marker))
    depth = 1
    end = start + 1
    while depth:
        if text[end] == '{': depth += 1
        elif text[end] == '}': depth -= 1
        end += 1
    return text[start:end]


runner = (ROOT / 'project/main.cpp').read_text()
# Use the branch after ELF loading, not the introductory dry_run log line.
body = block(runner, '    if (dry_run) {')
run_fixture('hardware_dry_run', r'''
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cassert>
using DWORD=unsigned long;
constexpr int XUSER_MAX_COUNT=4, ERROR_SUCCESS=0, MEM_COMMIT=1, PAGE_READWRITE=4;
constexpr uint32_t STACK_TOP=0xff00000, WINDOW_WIDTH=1280, WINDOW_HEIGHT=720;
struct XINPUT_STATE { DWORD dwPacketNumber{}; };
static uint8_t* vm_base=reinterpret_cast<uint8_t*>(0x100000000ull);
static const char* ppu_vfs_root="D:/DevelopmentFiles/apps/DemonsSouls";
static uint32_t entry=0x10000;
static int fail=0, stage=0, successes=0, audio_calls=0;
static void ds_boot_log_c(const char* fmt,...) {
    if(std::strstr(fmt,"Hardware Dry-Run PASSED")) ++successes;
}
static unsigned long GetLastError() { return 8; }
static void* VirtualAllocFromApp(void* p,size_t,int,int) { stage=1; return fail==1 ? nullptr : p; }
static int ppu_fs_hardware_dry_run(uint32_t) { stage=2; return fail==2 ? -1 : 0; }
static int ds_boot_prepare_rsx_dry_run() { return fail==7 ? -1 : 0; }
static int rsx_backend_init(unsigned,unsigned,const char*) { stage=3; return fail==3 ? -1 : 0; }
static int rsx_d3d12_backend_test_frames(unsigned n) { assert(n==3); stage=4; return fail==4 ? -1 : 0; }
static int cellAudioHardwareDryRun() { ++audio_calls; stage=5; return fail==5 ? -1 : 0; }
static DWORD XInputGetState(DWORD i,XINPUT_STATE*) { stage=6; return fail==6 || i!=0 ? 1167 : 0; }
static int dry_run()
''' + body + r'''
int main() {
    for(fail=1;fail<=7;++fail) {
        stage=successes=audio_calls=0;
        assert(dry_run()!=0);
        assert(stage==(fail<=2 ? fail : 6) && successes==0);
        assert(audio_calls==(fail<=2 ? 0 : 1));
    }
    fail=0; stage=successes=0;
    assert(dry_run()==0 && stage==6 && successes==1);
    std::puts("PASS actual hardware dry-run branch: commit/cellFs/RSX failure still reaches audio/pad, and overall result fails closed");
}
''')

fs = (ROOT / 'ps3recomp/runtime/ppu/ppu_fs.cpp').read_text()
body = block(fs, 'extern "C" int ppu_fs_hardware_dry_run(')
run_fixture('cellfs_dry_run', r'''
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cassert>
struct ppu_context { uint64_t gpr[32]{}; };
static uint8_t memory[65536];
static uint8_t* vm_base=memory;
static int fail=0, closes=0;
static uint32_t guest_be32(uint32_t a) { return (memory[a]<<24)|(memory[a+1]<<16)|(memory[a+2]<<8)|memory[a+3]; }
static uint64_t guest_be64(uint32_t a) { return ((uint64_t)guest_be32(a)<<32)|guest_be32(a+4); }
static void cellFsOpen(ppu_context* c) {
    assert(std::strcmp((char*)memory+c->gpr[3],"/dev_bdvd/PS3_GAME/USRDIR/EBOOT.elf")==0);
    assert(c->gpr[4]==0);
    memory[c->gpr[5]+3]=7;
    c->gpr[3]=fail==1 ? 1 : 0;
}
static void cellFsRead(ppu_context* c) {
    assert(c->gpr[3]==7 && c->gpr[5]==20);
    uint8_t h[20]={0x7f,'E','L','F',2,2}; h[19]=21;
    if(fail==3) h[19]=62;
    std::memcpy(memory+c->gpr[4],h,20);
    memory[c->gpr[6]+7]=fail==4 ? 19 : 20;
    c->gpr[3]=fail==2 ? 1 : 0;
}
static void cellFsClose(ppu_context* c) { assert(c->gpr[3]==7); ++closes; c->gpr[3]=fail==5 ? 1 : 0; }
static int cellfs_test(uint32_t scratch)
''' + body + r'''
int main() {
    for(fail=1;fail<=5;++fail) {
        closes=0; assert(cellfs_test(0)!=0);
        assert(closes==(fail==1 ? 0 : 1));
    }
    fail=0; closes=0; assert(cellfs_test(0)==0 && closes==1);
    std::puts("PASS actual cellFs dry-run wrapper: guest ABI arguments, bad header, short read, errors, close on failure");
}
''')
