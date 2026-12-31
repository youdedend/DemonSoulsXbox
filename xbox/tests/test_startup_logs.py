#!/usr/bin/env python3
"""Compile the production rotation helper with a stateful FromApp mock."""
from pathlib import Path
from test_guest_boot_guards import run_fixture

root = Path(__file__).resolve().parents[2]
helper = (root / 'xbox/log_rotation.h').read_text().replace('#pragma once', '')
run_fixture('startup_rotation', r'''
#include <string>
#include <map>
#include <cassert>
using DWORD=unsigned long;
constexpr DWORD ERROR_ALREADY_EXISTS=183, ERROR_FILE_EXISTS=80;
constexpr DWORD ERROR_FILE_NOT_FOUND=2, ERROR_PATH_NOT_FOUND=3;
static std::map<std::wstring,std::string> files;
static DWORD error=0, injected=0;
static DWORD GetLastError() { return error; }
static bool MoveFileFromAppW(const wchar_t* src,const wchar_t* dst) {
    if (injected) { error=injected; return false; }
    if (!files.count(src)) { error=2; return false; }
    if (files.count(dst)) { error=183; return false; }
    files[dst]=files[src]; files.erase(src); return true;
}
static bool ReplaceFileFromAppW(const wchar_t* dst,const wchar_t* src,void*,int,void*,void*) {
    assert(files.count(dst) && files.count(src));
    files[dst]=files[src]; files.erase(src); return true;
}
''' + helper + r'''
int main() {
    unsigned long errors[2];
    const std::wstring dir=L"LocalState";
    auto boot=dir+L"\\ds_boot.log", prev=dir+L"\\ds_boot_prev.log";
    auto runtime=dir+L"\\ds_runtime.log", runtimePrev=dir+L"\\ds_runtime_prev.log";
    xbox::logs::RotateStartupLogs(dir,errors);
    assert(errors[0]==0 && errors[1]==0); // first install
    files[boot]="session1"; files[runtime]="runtime1";
    xbox::logs::RotateStartupLogs(dir,errors);
    assert(!files.count(boot) && !files.count(runtime));
    assert(files[prev]=="session1" && files[runtimePrev]=="runtime1");
    files[boot]="session2"; files[runtime]="runtime2";
    xbox::logs::RotateStartupLogs(dir,errors);
    assert(files[prev]=="session2" && files[runtimePrev]=="runtime2");
    files[boot]="keep-on-sharing-error"; injected=32;
    xbox::logs::RotateStartupLogs(dir,errors);
    assert(errors[0]==32 && errors[1]==32);
    assert(files[boot]=="keep-on-sharing-error" && files[prev]=="session2");
    puts("startup FromApp log rotation: first install / replacement / sharing failure PASS");
}
''')
shell = (root / 'xbox/XboxShell.cpp').read_text()
assert 'static std::once_flag rotateOnce;' in shell
assert 'std::call_once(rotateOnce' in shell
assert shell.index('xbox::logs::RotateStartupLogs(local, errors)') < shell.index('if (open_locked(local, OPEN_ALWAYS))')
# No rotation at guest launch/runtime redirect: resume/relaunch keep this session.
assert 'RotateStartupLogs' not in shell[shell.index('void XboxShell::begin_launch'):]
assert 'if (m_dryRunAttempted)' in shell
assert shell.index('if (m_dryRunAttempted)') < shell.index('if (setup_filesystem_and_env(eboot) != 0)')
# The rejected repeat launch must log its outcome: bootlog is write-through, so
# a silent guard makes the log end at "launch requested" and read as a crash.
_guard = shell[shell.index('if (m_dryRunAttempted)'):shell.index('_putenv_s("PS3_HARDWARE_DRY_RUN"')]
assert 'bootlog(' in _guard, 'repeat-launch rejection must write an outcome line to the boot log'
assert 'return;' in _guard
# Sink 2 (crash handlers) must be armed in wWinMain itself: SEH faults, abort,
# std::terminate, and the CRT fail-fast defaults before the first Launch press
# are process deaths too, and installing at begin_launch/run_boot_thread alone
# leaves that whole window silent.
_w = shell[shell.index('int WINAPI wWinMain'):shell.index('int rc = 0;')]
for _h in ('SetUnhandledExceptionFilter(boot_seh_filter)',
           'signal(SIGABRT, boot_abort_signal)',
           'std::set_terminate(boot_terminate_handler)',
           '_set_purecall_handler(boot_purecall_handler)',
           '_set_invalid_parameter_handler(boot_invalid_parameter_handler)'):
    assert _h in _w, f'wWinMain must install {_h} before anything can fault'
# Round 55 (Task 1): the crash log must carry the op, the faulting thread, the
# containing function, the register dump, the bytes at RIP and the guest context.
# All of it is UWP-safe: no ReadProcessMemory, no SymFromAddr, no heap or CRT
# stream calls in the filter body.
_xs = shell
_fbody = _xs[_xs.index("static LONG boot_seh_filter"):]
_fbody = _fbody[:_fbody.index("/* Bootstrap GUI FILE")] if "/* Bootstrap GUI FILE" in _fbody else _fbody
for _field in ("[crash] op=", "tid=", "fn_rva=", "regs RAX=", "[crash] code_at_rip=", "ppu_crash_diag_line"):
    assert _field in _xs, f"crash log missing field {_field}"
for _api in ("VirtualQuery", "RtlLookupFunctionEntry", "GetCurrentThreadId", "FlushFileBuffers"):
    assert _api in _xs, f"crash log must use {_api}"
for _bad in ("ReadProcessMemory", "SymFromAddr", "fflush(", "std::lock_guard", "malloc(", "std::string"):
    assert _bad not in _fbody, f"boot_seh_filter must not use {_bad}"
_loader_src = (root / 'ps3recomp/runtime/ppu/ppu_loader.cpp').read_text()
assert 'extern "C" int ppu_crash_diag_line(char* out, size_t cap)' in _loader_src, \
    "ppu_crash_diag_line must be exported extern C from ppu_loader.cpp"
_diag_src = (root / 'ps3recomp/runtime/ppu/ppu_crash_diag.h').read_text()
for _f in ("guest_tid=", "cia=", "lr=", "r3=", "r6=", "vm_base=", "caller="):
    assert _f in _diag_src, f"guest context line missing {_f}"
print("crash log carries op/tid/fn_rva/regs/code_at_rip and guest context, UWP-safe PASS")
print('startup once-only rotation and pre-setup repeat-launch guard PASS')
print('wWinMain installs the full crash-handler set before the first fault window PASS')
