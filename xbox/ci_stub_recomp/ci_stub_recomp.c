/*
 * xbox/ci_stub_recomp/ci_stub_recomp.c -- CI-only stub of the lifter's
 * generated lifted PPU sources (ppu_recomp_*.cpp).
 *
 * The real build compiles hundreds of lifted translation units from
 * project/recompiled/, each defining func_* symbols and the function_table[]
 * array that ppu_loader.cpp's ppu_recomp_register() iterates. For the UWP CI
 * job -- which must compile, link and package the runtime + project + shell
 * without the lifted game code -- this single stub defines the function_table
 * symbol with zero entries, so the link succeeds and ppu_recomp_register()
 * is a no-op.
 *
 * This is NOT used by any real build.
 */
#include "ppu_recomp.h"

/* Empty function table: the CI build links but runs no lifted code. */
const func_entry function_table[] = {
    /* sentinel terminator (not counted) */
    { 0, NULL, NULL }   /* this is C: nullptr is spelled NULL */
};
const uint64_t function_table_count = 0;
