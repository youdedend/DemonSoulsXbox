#!/usr/bin/env python3
"""Execute the production UWP milestone and fail-closed snippets, no game data."""
from pathlib import Path
from test_guest_boot_guards import run_fixture

root = Path(__file__).resolve().parents[2]
hle = (root / 'ps3recomp/runtime/ppu/ppu_hle.cpp').read_text()
loader = (root / 'ps3recomp/runtime/ppu/ppu_loader.cpp').read_text()
helper = hle.split('static void xbox_hle_milestone', 1)[1].split('#endif', 1)[0]
missing_hle = hle.split('    if (!e || !e->handler) {', 1)[1].split('#ifdef PS3RECOMP_UWP', 1)[1].split('#endif', 1)[0]
missing_sc = loader.split('#ifdef PS3RECOMP_UWP\n        ds_boot_log_c("[ppu] FATAL unimplemented syscall=', 1)[1].split('#endif', 1)[0]
missing_sc = 'ds_boot_log_c("[ppu] FATAL unimplemented syscall=' + missing_sc
run_fixture('ppu_milestones', r'''
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cassert>
#include <string>
#include <vector>
struct ppu_context { uint64_t lr=0x1234, thread_id=1; };
struct ps3_nid_entry { const char* name; };
static struct { uint32_t nid; const char* name; } g_ctx[]={{1,"cellSysmoduleLoadModule"}};
static uint32_t g_ctx_count=1;
static bool g_hle_inited=true;
static int g_hle_nids;
static ps3_nid_entry entries[]={{"cellFsOpen"},{"cellGcmInitBody"},{"cellAudioInit"},{"cellPadInit"}};
static ps3_nid_entry* ps3_nid_table_find(int*,uint32_t nid) {
    return nid>=2 && nid<=5 ? &entries[nid-2] : nullptr;
}
static std::vector<std::string> lines;
static void ds_boot_log_c(const char* fmt,...) {
    char b[1024]; va_list ap; va_start(ap,fmt); vsnprintf(b,sizeof b,fmt,ap); va_end(ap);
    lines.emplace_back(b);
}
struct Stop { int code; };
static void fail_exit(int code) { throw Stop{code}; }
#define exit fail_exit
static void xbox_hle_milestone''' + helper + '\nstatic void missing_hle(ppu_context* ctx,uint32_t nid) {\n' + missing_hle + '\n}\nstatic void missing_syscall(ppu_context* ctx,uint64_t num) {\n' + missing_sc + r'''
}
int main() {
    xbox_hle_milestone(99); assert(lines.empty());
    for(int i=0;i<100;++i) for(uint32_t nid=1;nid<=5;++nid) xbox_hle_milestone(nid);
    assert(lines.size()==5);
    assert(lines[0].find("cellSysmoduleLoadModule")!=std::string::npos);
    assert(lines[4].find("cellPadInit")!=std::string::npos);
    ppu_context ctx;
    try { missing_hle(&ctx,0xdeadbeef); assert(false); }
    catch(Stop s) { assert(s.code==4); }
    assert(lines.back().find("NID=0xDEADBEEF")!=std::string::npos);
    try { missing_syscall(&ctx,9999); assert(false); }
    catch(Stop s) { assert(s.code==5); }
    assert(lines.back().find("syscall=9999")!=std::string::npos);
    puts("PPU first-module milestones and fatal NID/syscall diagnostics PASS");
}
''')
# Logging occurs before the fast path; fatal diagnostics are UWP-only.
assert hle.index('xbox_hle_milestone(nid);') < hle.index('if (const hle_fast_fn f = hle_fast(nid))')
entry = loader.split('extern "C" int ppu_run(', 1)[1]
assert entry.index('ppu_resv_register(&ctx);') < entry.index('[ppu] executing entry OPD=') < entry.index('    fn(&ctx);')
print('real static-PPU entry and fast-HLE instrumentation ordering PASS')
