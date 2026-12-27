#!/usr/bin/env python3
"""Run real UWP bootstrap/commit bodies with mmap-backed FromApp mocks.

No VEH symbol exists in this fixture: any accidental UWP dependency fails to
compile. Touch each committed window; verify holes/guard stay inaccessible.
"""
from pathlib import Path
import sys
if not sys.platform.startswith('linux'):
    print('SKIP: explicit UWP mmap-backed fixture needs Linux mmap/fork')
    raise SystemExit(0)
from test_guest_boot_guards import run_fixture

ROOT = Path(__file__).resolve().parents[2]
vm = (ROOT / 'ps3recomp/runtime/memory/vm.h').read_text()
runner = (ROOT / 'project/main.cpp').read_text()


def function(text, signature):
    start = text.index(signature + '\n{')
    brace = text.index('{', start)
    end, depth = brace + 1, 1
    while depth:
        depth += {'{': 1, '}': -1}.get(text[end], 0)
        end += 1
    return text[start:end]


constants = vm[vm.index('#define VM_TOTAL_SIZE'):vm.index('/* The HOST page size')]
commit = function(vm, 'static inline int32_t vm_commit(uint32_t addr, uint32_t size)')
boot = function(vm, 'static inline int32_t vm_uwp_commit_boot_regions(void)')
init = function(vm, 'static inline int32_t vm_init(void)')
shutdown = function(vm, 'static inline void vm_shutdown(void)')
allocate = function(runner, 'static bool alloc_guest_vm(void)')
stack = function(vm, 'static inline uint32_t vm_stack_allocate(vm_stack_alloc* sa, uint32_t stack_size)')

run_fixture('explicit_uwp_memory', r'''
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cstdarg>
#include <cassert>
#include <map>
#include <vector>
#include <csignal>
#define _WIN32 1
#define PS3RECOMP_UWP 1
using SIZE_T=size_t;
using DWORD=unsigned long;
constexpr int CELL_OK=0,CELL_ENOMEM=-1,CELL_EFAULT=-2,CELL_EINVAL=-3;
constexpr unsigned MEM_RESERVE=1,MEM_COMMIT=2,MEM_RELEASE=4,PAGE_NOACCESS=1,PAGE_READWRITE=2;
static uint8_t* vm_base=nullptr;
static uint32_t ppu_vm_size=0;
extern "C" { uint32_t ppu_hle_inject_base=0x20000000; }
static int pgclsRebuilds=0;   /* ppu_loader.cpp classifies the page table: counted here */
extern "C" void ppu_pgcls_rebuild(void){ pgclsRebuilds++; }
#define VM_READY (vm_base!=nullptr)
#define VM_SIZE 0x100010000ull
#define VM_ALIGN_UP(v,a) (((v)+(a)-1)&~((a)-1))
static std::map<void*,size_t> reservations;
struct Commit { uintptr_t ea; size_t size; };
static std::vector<Commit> committed;
static int commitCalls=0,failCommit=0,failReserve=0;
static bool failProtect=false;
static unsigned long GetLastError() { return 8; }
static void ds_boot_log_c(const char*,...) {}
static void* VirtualAllocFromApp(void* addr,size_t bytes,unsigned type,unsigned prot) {
    if(type==MEM_RESERVE) {
        assert(prot==PAGE_NOACCESS);
        if(failReserve) return nullptr;
        void* p=mmap(addr,bytes,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS|(addr?MAP_FIXED_NOREPLACE:0),-1,0);
        if(p==MAP_FAILED)return nullptr;
        reservations[p]=bytes;return p;
    }
    assert(type==MEM_COMMIT && prot==PAGE_READWRITE && bytes<=64ull*1024*1024);
    ++commitCalls;
    if(commitCalls==failCommit)return nullptr;
    assert(mprotect(addr,bytes,PROT_READ|PROT_WRITE)==0);
    committed.push_back({(uintptr_t)addr-(uintptr_t)vm_base,bytes});return addr;
}
#define PS3_ALLOC VirtualAllocFromApp
static int VirtualFree(void* ptr,size_t,unsigned kind) {
    assert(kind==MEM_RELEASE && reservations.count(ptr));
    assert(munmap(ptr,reservations[ptr])==0);reservations.erase(ptr);return 1;
}
static inline int32_t vm_commit(uint32_t,uint32_t);
static inline int32_t vm_uwp_commit_boot_regions(void);
static inline void vm_shutdown(void);
static unsigned vm_host_page_size(){return 4096;}
static int vm_protect(uint32_t a,uint32_t n,int,int,int) {
    if(failProtect)return CELL_EFAULT;
    return mprotect(vm_base+a,n,PROT_NONE)==0?CELL_OK:CELL_EFAULT;
}
struct vm_stack_alloc { uint32_t next_addr,region_end; };
''' + constants + '\n' + commit + '\n' + boot + '\n' + shutdown + '\n' + init + '\n' + allocate + '\n' + stack + r'''
static void reset() {
    vm_shutdown();assert(reservations.empty());
    committed.clear();commitCalls=failCommit=failReserve=0;failProtect=false;
}
static void check_windows() {
    uint64_t total=0;
    for(auto r:committed){
        assert(r.size && r.ea+r.size<=0x100000000ull);
        vm_base[r.ea]=0xAA;vm_base[r.ea+r.size-1]=0xBB;total+=r.size;
    }
    assert(total==563ull*1024*1024+65536 && total<650ull*1024*1024);
    assert(((uintptr_t)vm_base&0xFFFFFFFFull)==0);
}
static void inaccessible(uint64_t ea) {
    pid_t child=fork();assert(child>=0);
    if(!child) { volatile uint8_t value=vm_base[ea];(void)value;_exit(0); }
    int status;waitpid(child,&status,0);
    assert(WIFSIGNALED(status) && (WTERMSIG(status)==SIGSEGV||WTERMSIG(status)==SIGBUS));
}
int main() {
    failReserve=1;assert(!alloc_guest_vm() && !vm_base && reservations.empty());reset();
    assert(alloc_guest_vm());check_windows();assert(pgclsRebuilds==1);
    const int chunks=commitCalls;assert(chunks==14);
    inaccessible(0x40000000u);inaccessible(0x100000000ull);
    // Allocation beyond the initial stack window must still commit explicitly.
    vm_stack_alloc sa{VM_STACK_BASE+0x02000000u,VM_CB_STACK_BASE};
    uint32_t before=sa.next_addr;failCommit=commitCalls+1;
    assert(!vm_stack_allocate(&sa,0x100000) && sa.next_addr==before);
    failCommit=0;failProtect=true;assert(!vm_stack_allocate(&sa,0x100000) && sa.next_addr==before);
    failProtect=false;uint32_t base=vm_stack_allocate(&sa,0x100000);
    assert(base==before+4096);vm_base[base]=7;vm_base[base+0xFFFFF]=8;inaccessible(before);
    reset();
    for(int f=1;f<=chunks;++f){
        failCommit=f;assert(!alloc_guest_vm() && !vm_base && reservations.empty());reset();
        failCommit=f;assert(vm_init()==CELL_ENOMEM && !vm_base && reservations.empty());reset();
    }
    assert(vm_init()==CELL_OK);check_windows();reset();
    std::puts("PASS explicit UWP memory: runner + vm_init, no VEH symbol, 563 MiB + 64 KiB startup, all 14 failure points cleaned, stack commits, holes/guard inaccessible");
}
''')

heap = (ROOT / 'ps3recomp/libs/system/sysPrxForUser.c').read_text()
rsx = (ROOT / 'ps3recomp/libs/video/sys_rsx.c').read_text()
run_fixture('explicit_uwp_allocators', r'''
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cassert>
#include <vector>
#define PS3RECOMP_UWP 1
using u32=uint32_t;
constexpr int CELL_OK=0,CELL_ENOMEM=-1,CELL_EINVAL=-2;
constexpr uint64_t VM_TOTAL_SIZE=0x100000000ull;
constexpr u32 VM_RSX_LOCAL_BASE=0xC0000000u,VM_RSX_LOCAL_SIZE=0x10000000u;
constexpr u32 VM_HLE_HEAP_SIZE=0x08000000u,YZ_HEAP_BASE=0x50000000u,YZ_HEAP_END=0x58000000u,YZ_HEAP_MAGIC=0x595A4850;
constexpr u32 YZ_BINS=32,RSX_MEM_HANDLE=0x55;
static u32 s_heap_bump=0,s_heap_bin[YZ_BINS]={};
static int locks=0,writes=0,maps=0,bringups=0,commits=0;
static bool fail=false;
static u32 lastAddr=0,lastSize=0;
struct ppu_context{uint64_t gpr[32]{};};
static void ds_boot_log_c(const char*,...){}
#define PS3_LOG_FIRST(n,limit) ((n)++<(limit))
static int rsx_dbg(){return 0;}
static void slot_lock(){++locks;}
static void slot_unlock(){--locks;}
static u32 vm_read32(u32){return 0;}
static void vm_write32(u32,u32){++writes;}
static void vm_write64(u32,uint64_t){++writes;}
static int vm_commit(u32 a,u32 n){++commits;lastAddr=a;lastSize=n;return fail?CELL_ENOMEM:CELL_OK;}
static void cellGcm_syscall_iomap(u32,u32,u32){++maps;}
static u32 cellGcm_syscall_bringup(u32){++bringups;return VM_RSX_LOCAL_BASE;}
static void rsx_driver_info_init(u32){}
''' + function(heap, 'static u32 yz_bin_for(u32 need)') + '\n' + function(heap, 'static u32 yz_heap_alloc(u32 size, u32 align)') + '\n' + function(rsx, 'static int64_t sc_rsx_context_iomap(ppu_context* ctx)') + '\n' + function(rsx, 'static int64_t sc_rsx_memory_allocate(ppu_context* ctx)') + r'''
int main(){
    fail=true;assert(yz_heap_alloc(256,16)==0 && s_heap_bump==YZ_HEAP_BASE && writes==0 && locks==0);
    fail=false;u32 user=yz_heap_alloc(256,16);assert(user>=YZ_HEAP_BASE+16 && writes==3 && locks==0);
    assert(lastAddr==YZ_HEAP_BASE && lastSize==512);
    u32 bump=s_heap_bump;assert(yz_heap_alloc(0xFFFFFFF0u,0x10)==0 && s_heap_bump==bump);
    assert(yz_heap_alloc(16,17)==0 && s_heap_bump==bump);
    ppu_context c{};c.gpr[4]=0x100000;c.gpr[5]=0x40000000;c.gpr[6]=0x200000;
    fail=true;assert(sc_rsx_context_iomap(&c)!=CELL_OK && maps==0);
    fail=false;assert(sc_rsx_context_iomap(&c)==CELL_OK && maps==1 && lastAddr==0x40000000 && lastSize==0x200000);
    c.gpr[5]=0xFFF00000;c.gpr[6]=0x200000;int calls=commits;
    assert(sc_rsx_context_iomap(&c)!=CELL_OK && commits==calls && maps==1);
    c={};c.gpr[3]=4;c.gpr[4]=8;c.gpr[5]=0x10000000;
    int before=writes;fail=true;
    assert(sc_rsx_memory_allocate(&c)!=CELL_OK && bringups==0 && writes==before);
    fail=false;assert(sc_rsx_memory_allocate(&c)==CELL_OK && bringups==1 && writes==before+2);
    assert(lastAddr==VM_RSX_LOCAL_BASE && lastSize==VM_RSX_LOCAL_SIZE);
    c.gpr[5]=0x20000000;calls=commits;
    assert(sc_rsx_memory_allocate(&c)!=CELL_OK && commits==calls);
    std::puts("PASS actual HLE heap/RSX iomap/local VRAM allocators: commit failures publish no address/table state or writes; bounds checked");
}
''')
