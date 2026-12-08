#!/usr/bin/env python3
"""Execute the actual redirect and VM commit bodies against fault-injectable host mocks."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def run_fixture(name, source):
    compiler = os.environ.get("CXX") or shutil.which("g++") or shutil.which("clang++")
    if not compiler:
        raise RuntimeError("C++ compiler required for guest boot regression tests")
    with tempfile.TemporaryDirectory(prefix="ds-boot-") as temp:
        src = Path(temp) / (name + ".cpp")
        exe = Path(temp) / name
        src.write_text(source)
        subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-pedantic", str(src), "-o", str(exe)], check=True, timeout=30)
        subprocess.run([str(exe)], check=True, timeout=10)


def main():
    shell = (ROOT / "xbox/XboxShell.cpp").read_text()
    redirect = shell[shell.index("bool redirect_runtime_log("):shell.index("\n/* A default:")]
    run_fixture("redirect", r'''
#include <string>
#include <cstdint>
#include <cerrno>
#include <cassert>
#include <cstdio>
struct Stream { int fd = -2; };
#define FILE Stream
using HANDLE = intptr_t;
using DWORD = unsigned long;
using errno_t = int;
constexpr HANDLE INVALID_HANDLE_VALUE = -1;
constexpr int FILE_ATTRIBUTE_NORMAL=1, FILE_FLAG_WRITE_THROUGH=2, FILE_APPEND_DATA=4;
constexpr int FILE_SHARE_READ=1, FILE_SHARE_WRITE=2, FILE_SHARE_DELETE=4, OPEN_ALWAYS=4;
constexpr int _O_WRONLY=1, _O_APPEND=2, _O_TEXT=4, _IONBF_MOCK=0;
struct CREATEFILE2_EXTENDED_PARAMETERS { unsigned dwSize{},dwFileAttributes{},dwFileFlags{}; };
static int nextFd=5, closedFd=-99, dupCalls=0, closeHandles=0, reopenCalls=0;
static bool failReopen=false, failDup=false, failOpen=false, failWrite=false;
static std::wstring s2w(std::string const& s) { return {s.begin(),s.end()}; }
static void bootlog(const char*, ...) {}
static int _fileno(Stream* s) { return s->fd; }
static int _wfreopen_s(Stream** out,const wchar_t*,const wchar_t*,Stream* s) {
    ++reopenCalls; if(failReopen) return EACCES; s->fd=1; *out=s; return 0;
}
static int _get_doserrno(unsigned long* e) { *e=0; return 0; }
static HANDLE CreateFile2FromAppW(const wchar_t*,int,int,int,CREATEFILE2_EXTENDED_PARAMETERS*) { return failOpen ? -1 : 42; }
static unsigned long GetLastError() { return 5; }
static int _open_osfhandle(intptr_t,int) { return nextFd; }
static void CloseHandle(HANDLE) { ++closeHandles; }
static int _dup2(int,int) { ++dupCalls; return failDup ? -1 : 0; }
static void _close(int fd) { closedFd=fd; }
static int fflush(Stream*) { return 0; }
static void clearerr(Stream*) {}
static int setvbuf(Stream*,void*,int,int) { return 0; }
static int fprintf(Stream*,const char*,...) { return failWrite ? -1 : 1; }
''' + redirect + r'''
int main() {
    Stream s;
    assert(redirect_runtime_log("LocalState\\ds_runtime.log", &s));
    assert(reopenCalls==1 && dupCalls==1 && closedFd==5 && s.fd==1);
    nextFd=1; closedFd=-99; dupCalls=0;
    assert(redirect_runtime_log("log", &s));
    assert(dupCalls==0 && closedFd==-99); // never close the destination itself
    nextFd=-1;
    assert(!redirect_runtime_log("log", &s) && closeHandles==1);
    nextFd=5; failDup=true;
    assert(!redirect_runtime_log("log", &s) && closedFd==5);
    failDup=false; s.fd=-2; failReopen=true;
    assert(!redirect_runtime_log("log", &s));
    failReopen=false; s.fd=1; failOpen=true;
    assert(!redirect_runtime_log("log", &s));
    failOpen=false; failWrite=true;
    assert(!redirect_runtime_log("log", &s));
    std::puts("PASS runtime redirect: no-console, self-dup, CRT/Win32/write failures");
}
''')
    vm = (ROOT / "ps3recomp/runtime/memory/vm.h").read_text()
    commit = vm[vm.index("static inline int32_t vm_commit("):vm.index("\nstatic inline int32_t vm_protect")]
    run_fixture("commit", r'''
#include <cstdint>
#include <cstddef>
#include <cassert>
#include <cstdio>
#define PS3RECOMP_UWP 1
#define VM_TOTAL_SIZE 0x100000000ull
#define VM_PAGE_SIZE 4096u
#define VM_READY (vm_base != nullptr)
constexpr int CELL_OK=0,CELL_EFAULT=-1,CELL_EINVAL=-2,CELL_ENOMEM=-3;
constexpr unsigned MEM_COMMIT=0x1000,PAGE_READWRITE=4;
using SIZE_T=size_t;
static uint8_t* vm_base = nullptr;
static int calls=0, failAt=0;
static size_t maxBytes=0;
static void ds_boot_log_c(const char*,...) {}
static void* PS3_ALLOC(void* p,size_t bytes,unsigned type,unsigned protect) {
    ++calls;
    assert(type==MEM_COMMIT && protect==PAGE_READWRITE);
    if(bytes>maxBytes)maxBytes=bytes;
    if(failAt==calls) return nullptr;
    return p;
}
''' + commit + r'''
int main() {
    assert(vm_commit(0x10000,0x1000)==CELL_EFAULT);
    vm_base=reinterpret_cast<uint8_t*>(0x100000000ull);
    assert(vm_commit(0,0)==CELL_EINVAL);
    assert(vm_commit(0xFFFFFFF0u,0x100)==CELL_EINVAL && calls==0);
    assert(vm_commit(0,0x40000000)==CELL_OK && calls==16 && maxBytes==64ull*1024*1024);
    calls=0;failAt=2;
    assert(vm_commit(0,0x40000000)==CELL_ENOMEM && calls==2);
    calls=0;failAt=0;
    assert(vm_commit(0xFFFE0000,0x20000)==CELL_OK && calls==1);
    assert(vm_commit(0x10001,1)==CELL_OK);
    std::puts("PASS VM commit: 4 GiB bounds, 64 MiB chunks, RW-only, failed-allocation early return");
}
''')


if __name__ == "__main__":
    main()
