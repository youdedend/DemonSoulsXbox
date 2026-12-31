#!/usr/bin/env python3
"""Post-lift SPU optimizer: copy a lifted SPU tree, then apply exact rewrites to the copy.

    spu_opt.py <src_spu_dir> <dst_spu_dir>

The source tree is never modified. The copy is deterministic (sorted walk, bytes written as read), so a second
run on the same input yields identical bytes.

Lifted image directories are named spu_<sha256> (ps3recomp/tools/spu_program_pipeline.py), so no pass depends on
the directory name. Every pass matches the statements the lifter emits (tools/spu_lifter.py) and the
spu_workloads.c registrations (tools/build_spu_workloads.py), and touches nothing else.

  synth2     the image named by a synth2 key on its spu_workload_register_img(...) line (the same keys as
             project/CMakeLists.txt): the quoted directory on that line. Fallback without a registry match:
             directory names spu_0010 / *synth2*. In that image:
               - #include "<prefix>spu_synth2_fast.h" after #include "spu_helpers.h" (or the last include)
               - spu_synth2_ramp_passes(ctx); after loc_00002C20: (past a merged-chunk interrupt preamble), so a
                 goto into the label runs it; the header of void <prefix>spu_func_00002C20(spu_context* ctx) {
                 also gets it when the label is not inside that function. No label: after the header only.
               - spu_synth2_mix_passes(ctx); before loc_000063C8:, else after the header of
                 void <prefix>spu_func_000063C8(spu_context* ctx) {
               - spu_synth2_resample_passes(ctx); /* SYNTH2_RESAMPLE */ after loc_00001090: (past a merged-chunk
                 interrupt preamble) when that label exists, and first in void <prefix>spu_func_00001090(spu_context* ctx) {
                 when the label is not inside it (no return after it)
  lr_wait    Havok semaphore P() (Fix 144): in any image, the statement pair
               ctx->gpr[28] = spu_rdch(ctx, SPU_RdEventStat);
               spu_wrch(ctx, SPU_WrEventAck, ctx->gpr[28]);     (SPU_DIRECT( within the next two lines)
             -> the rdch becomes spu_rdch_lr_wait(ctx, site). At most 4 images; site = order of the images, 0..3.
  dispq      dispatcher (Fix 145): the pair
               ctx->gpr[2] = spu_rdch(ctx, SPU_RdEventStat);
               spu_wrch(ctx, SPU_WrEventAck, ctx->gpr[5]);
             inside void <prefix>spu_func_00005120(spu_context* ctx) { ... } or within 6 lines after loc_00005120:
             -> the rdch becomes spu_rdch_dispq_wait(ctx).
  wrch_light Fix 111, in the dispatcher images (the Fix 145 images, or the registry line with key 526173636):
               ctx->gpr[6] = spu_il(180);
               spu_wrch(ctx, MFC_Cmd, ctx->gpr[6]);
               ctx->gpr[2] = spu_rdch(ctx, MFC_RdAtomicStat);   (within the next two lines)
             -> the wrch becomes spu_wrch_light(ctx, MFC_Cmd, ctx->gpr[6]).

Each pass is idempotent (its rewritten statements no longer match) and leaves a non-matching tree unchanged.

Output: one count line on stdout, nothing else on success:
    spu_opt: files=<N> lr_wait=<A> dispq_wait=<B> wrch_light=<C> synth2_ramp=<D> synth2_mix=<E> synth2_resample=<R>
             synth2_clear=<K> poll_wait=<F> dispq_native=<G>
    [ dispq_skip=<reason> ]   only when dispq_native=0 and a dispatcher image declined; <reason> is a fixed code
No paths or symbol names are printed. Failures print one generic line to stderr and exit 1.
"""

import argparse
import re
import sys
from pathlib import Path

LR_WAIT_MAX_IMAGES = 16
# Round 58: the lr_wait site is the loop target PC (the back-edge of the Fix 144 semaphore read), never the directory
# order. The four Havok targets have fixed sites; site 3 is hkaSpu anim sampling, the only site gated by SPU_LR_WAIT_IMG9
# (spu_channels.c). Any other target gets the next extra site from LR_WAIT_EXTRA_FIRST, clamped to LR_WAIT_EXTRA_LAST,
# so an unknown PC can never land on site 3. Site 16 is the dispatcher's read, reserved in the runtime (LRW_DISPQ_SITE).
LR_WAIT_KNOWN_SITES = {0x1781C: 0, 0x11B5C: 1, 0x13E7C: 2, 0xB49C: 3}
LR_WAIT_EXTRA_FIRST = 4
LR_WAIT_EXTRA_LAST = 15
RUNTIME_INCLUDE_DEFAULT = "../../runtime/spu/"

SYNTH2_KEY_RE = re.compile(r"(^|[^0-9a-f])(7185893d626b4efe|336828688|14139910)([^0-9a-f]|$)", re.IGNORECASE)
DISPATCH_KEY_RE = re.compile(r"(^|[^0-9])526173636([^0-9]|$)")
REGISTER_RE = re.compile(r"spu_workload_register_img\(")
QUOTED_RE = re.compile(r'"([^"]+)"')
FALLBACK_SYNTH2_NAME_RE = re.compile(r"spu_0010(_at_[0-9A-Fa-f]+)?|.*synth2.*", re.IGNORECASE)

RDEVENT_LR = "ctx->gpr[28] = spu_rdch(ctx, SPU_RdEventStat);"
ACK_LR = "spu_wrch(ctx, SPU_WrEventAck, ctx->gpr[28]);"
RDEVENT_DISPQ = "ctx->gpr[2] = spu_rdch(ctx, SPU_RdEventStat);"
ACK_DISPQ = "spu_wrch(ctx, SPU_WrEventAck, ctx->gpr[5]);"
IL_PUTLLC_RE = re.compile(r"^\s*ctx->gpr\[6\] = spu_il\((180|0xB4|0xb4)\);\s*$")
WR_MFC_CMD = "spu_wrch(ctx, MFC_Cmd, ctx->gpr[6]);"
RDATOMIC = "ctx->gpr[2] = spu_rdch(ctx, MFC_RdAtomicStat);"
DISPQ_FN_RE = re.compile(r"^void \w*spu_func_00005120\(spu_context\* ctx\) \{$")
DISPQ_LABEL_RE = re.compile(r"^loc_00005120:")
RAMP_LABEL_RE = re.compile(r"^loc_00002C20:")
MIX_LABEL_RE = re.compile(r"^loc_000063C8:")
RAMP_FN_RE = re.compile(r"^void \w*spu_func_00002C20\(spu_context\* ctx\) \{$")
MIX_FN_RE = re.compile(r"^void \w*spu_func_000063C8\(spu_context\* ctx\) \{$")
INCLUDE_RE = re.compile(r'^\s*#\s*include\s+"')
HELPERS_INCLUDE_RE = re.compile(r'^\s*#\s*include\s+"spu_helpers\.h"')
CONTEXT_INCLUDE_RE = re.compile(r'#\s*include\s+"([^"]*)spu_context\.h"')

POLL_WAIT_MAX_IMAGES = 16
POLL_WAIT_FIRST_SITE = 6          # Fix 245 sites 6..21 (16 images). Separate namespace from lr_wait sites 0..15.
POLL_AI_RE = re.compile(r"^\s*ctx->gpr\[33\] = spu_ai\(ctx->gpr\[7\], 14\);\s*$")
POLL_ROTQBY = "ctx->gpr[31] = spu_rotqby(ctx->gpr[32], ctx->gpr[33]);"
POLL_CEQH = "ctx->gpr[30] = spu_ceqh(ctx->gpr[31], ctx->gpr[14]);"
POLL_BRANCH_RE = re.compile(r"^(\s*)if \(ctx->gpr\[30\]\._u16\[0\] == 0\) goto (loc_[0-9A-Fa-f]+);\s*$")

LR_PROTO = "u128 spu_rdch_lr_wait(spu_context* ctx, int site);"
# Round 58: the lr_wait back-edge target, as the lifter writes it on the line after ACK_LR: SPU_DIRECT(ctx, 0x..., f), or,
# when the chunk was merged, a goto to the loc_ label of the same PC (8 hex digits, zero-padded).
LR_TARGET_DIRECT_RE = re.compile(r"SPU_DIRECT\(ctx, (0x[0-9A-Fa-f]+)u?, ")
LR_TARGET_GOTO_RE = re.compile(r"^\s*goto loc_([0-9A-Fa-f]+);\s*$")
DISPQ_PROTO = "u128 spu_rdch_dispq_wait(spu_context* ctx);"
LIGHT_PROTO = "void spu_wrch_light(spu_context* ctx, uint32_t channel, u128 value);"
POLL_PROTO = "void spu_getllar_poll_wait(spu_context* ctx, int site, uint32_t my_ticket, uint32_t lock_ea);"
RAMP_CALL = "spu_synth2_ramp_passes(ctx);"
MIX_CALL = "spu_synth2_mix_passes(ctx);"
RESAMPLE_CALL = "spu_synth2_resample_passes(ctx); /* SYNTH2_RESAMPLE */"
RESAMPLE_LABEL_RE = re.compile(r"^loc_00001090:")
RESAMPLE_FN_RE = re.compile(r"^void \w*spu_func_00001090\(spu_context\* ctx\) \{$")
CLEAR_CALL = "spu_synth2_clear_passes(ctx);"
CLEAR_LABEL_RE = re.compile(r"^loc_00000AC4:")
CLEAR_FN_RE = re.compile(r"^void \w*spu_func_00000AC4\(spu_context\* ctx\) \{$")


def _indent(line):
    return line[: len(line) - len(line.lstrip())]


def _is(line, text):
    return line.strip() == text


def copy_tree(src: Path, dst: Path):
    """Deterministic copy: sorted walk, bytes written as read. Returns the list of copied relative paths."""
    if dst.exists():
        _remove_tree(dst)
    dst.mkdir(parents=True)
    copied = []
    for path in sorted(src.rglob("*")):
        rel = path.relative_to(src)
        target = dst / rel
        if path.is_dir():
            target.mkdir(parents=True, exist_ok=True)
        elif path.is_file():
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(path.read_bytes())
            copied.append(rel)
    return copied


def _remove_tree(path: Path):
    for child in sorted(path.rglob("*"), key=lambda p: len(p.parts), reverse=True):
        if child.is_dir() and not child.is_symlink():
            child.rmdir()
        else:
            child.unlink()
    path.rmdir()


def registry_dirs(root: Path):
    """Read every spu_workloads.c under root. Returns (synth2 dir names, dispatcher dir names)."""
    synth2, dispatch = set(), set()
    for registry in sorted(root.rglob("spu_workloads.c")):
        for line in registry.read_text(encoding="utf-8", errors="replace").splitlines():
            if not REGISTER_RE.search(line):
                continue
            quoted = QUOTED_RE.findall(line)
            if not quoted:
                continue
            name = quoted[-1]
            if SYNTH2_KEY_RE.search(line):
                synth2.add(name)
            if DISPATCH_KEY_RE.search(line):
                dispatch.add(name)
    return synth2, dispatch


def runtime_prefix(image_dir: Path):
    """Include prefix used for spu_context.h in this image, so the new header resolves the same way."""
    for candidate in sorted(image_dir.glob("*.[ch]")):
        m = CONTEXT_INCLUDE_RE.search(candidate.read_text(encoding="utf-8", errors="replace"))
        if m:
            return m.group(1)
    return RUNTIME_INCLUDE_DEFAULT


def insert_include(lines, include_line):
    """After #include "spu_helpers.h" when present, else after the last #include, else at the top."""
    for i, line in enumerate(lines):
        if HELPERS_INCLUDE_RE.match(line):
            lines.insert(i + 1, include_line)
            return
    last = -1
    for i, line in enumerate(lines):
        if INCLUDE_RE.match(line):
            last = i
    lines.insert(last + 1, include_line)


def ensure_proto(lines, proto):
    if proto not in lines:
        last = -1
        for i, line in enumerate(lines):
            if INCLUDE_RE.match(line):
                last = i
        lines.insert(last + 1, proto)


def _lr_target(lines, i, n):
    """The back-edge target PC of the RdEventStat read at line i: searched on lines i+1..i+2 (the ACK, then the next
    line, as the original window), SPU_DIRECT or goto loc_. None if absent."""
    for j in range(i + 1, min(i + 3, n)):
        m = LR_TARGET_DIRECT_RE.search(lines[j])
        if m:
            return int(m.group(1), 16)
        m = LR_TARGET_GOTO_RE.match(lines[j])
        if m:
            return int(m.group(1), 16)
    return None


def lr_wait_site(target, state):
    """The lr_wait site for a target PC. state is [next_extra], shared by the images of one run.

    Known Havok targets have fixed sites. Any other target takes the next extra site, clamped to LR_WAIT_EXTRA_LAST,
    and never 3 (the SPU_LR_WAIT_IMG9 site)."""
    if target in LR_WAIT_KNOWN_SITES:
        return LR_WAIT_KNOWN_SITES[target]
    site = min(state[0], LR_WAIT_EXTRA_LAST)
    state[0] = site + 1
    return site


def pass_lr_wait(lines, state):
    """Rewrite the Fix 144 semaphore read in one image. Returns the number of replacements.

    The site comes from the matched target PC (lr_wait_site), never from the order the images are visited in."""
    done = 0
    n = len(lines)
    for i in range(n - 1):
        if not (_is(lines[i], RDEVENT_LR) and _is(lines[i + 1], ACK_LR)):
            continue
        target = _lr_target(lines, i, n)
        if target is None:
            continue
        site = lr_wait_site(target, state)
        lines[i] = f"{_indent(lines[i])}ctx->gpr[28] = spu_rdch_lr_wait(ctx, {site});"
        done += 1
    if done:
        ensure_proto(lines, LR_PROTO)
    return done


def _dispq_sites(lines):
    """Indices of the Fix 145 rdch: inside the 00005120 function, or within 6 lines after its label."""
    n = len(lines)
    spans = []
    for i, line in enumerate(lines):
        if DISPQ_FN_RE.match(line):
            end = next((j for j in range(i + 1, n) if lines[j] == "}"), n)
            spans.append((i, end))
    labels = [k for k, line in enumerate(lines) if DISPQ_LABEL_RE.match(line)]
    sites = []
    for i in range(n - 1):
        if not (_is(lines[i], RDEVENT_DISPQ) and _is(lines[i + 1], ACK_DISPQ)):
            continue
        in_fn = any(a < i < b for a, b in spans)
        after_label = any(k < i <= k + 6 for k in labels)
        if in_fn or after_label:
            sites.append(i)
    return sites


def pass_dispq(lines):
    """Fix 145 in one image. Returns the number of replacements."""
    sites = _dispq_sites(lines)
    for i in sites:
        lines[i] = f"{_indent(lines[i])}ctx->gpr[2] = spu_rdch_dispq_wait(ctx);"
    if sites:
        ensure_proto(lines, DISPQ_PROTO)
    return len(sites)


def pass_wrch_light(lines):
    """Fix 111 in one dispatcher image. Returns the number of replacements."""
    n = len(lines)
    done = 0
    for i in range(n - 1):
        if not (IL_PUTLLC_RE.match(lines[i]) and _is(lines[i + 1], WR_MFC_CMD)):
            continue
        if not any(_is(lines[j], RDATOMIC) for j in range(i + 2, min(i + 4, n))):
            continue
        lines[i + 1] = f"{_indent(lines[i + 1])}spu_wrch_light(ctx, MFC_Cmd, ctx->gpr[6]);"
        done += 1
    if done:
        ensure_proto(lines, LIGHT_PROTO)
    return done


def _insert_call_before_label_or_after_fn(lines, label_re, fn_re, call):
    """One call per image: before the loop label when present, else after the function header. Returns 0 or 1."""
    call_line = f"    {call}"
    for i, line in enumerate(lines):
        if label_re.match(line):
            if i > 0 and _is(lines[i - 1], call):
                return 0
            lines.insert(i, call_line)
            return 1
    for i, line in enumerate(lines):
        if fn_re.match(line):
            if i + 1 < len(lines) and _is(lines[i + 1], call):
                return 0
            lines.insert(i + 1, call_line)
            return 1
    return 0


# The lifter's merged-chunk entry check (spu_lifter.py): one line right after the chunk's loc_ label. It hands a
# pending interrupt back to the drain and returns, so the entry hook goes after it, not between the two.
INT_PREAMBLE_RE = re.compile(r"^\s*if \(ctx->int_enable && \(ctx->event_status & ctx->event_mask\)\) \{ "
                             r"ctx->pc = 0x[0-9A-Fa-f]+; g_spu_trampoline_fn = \w*spu_func_[0-9A-Fa-f]+; return; \}\s*$")


def _label_index(lines, label_re):
    for i, line in enumerate(lines):
        if label_re.match(line):
            return i
    return None


def _fn_span(lines, fn_re):
    """(header index, closing-brace index) of the first function whose header matches fn_re, or None."""
    for i, line in enumerate(lines):
        if fn_re.match(line):
            for k in range(i + 1, len(lines)):
                if lines[k] == "}":
                    return i, k
            return i, len(lines)
    return None


def _insert_hook(lines, label_re, fn_re, call):
    """A synth2 entry hook. Returns the number of calls inserted (0 when already there: idempotent).

    A label present in the image: the call goes right after it, past a merged-chunk interrupt preamble, so every goto
    into the label runs it (a call placed before the label is jumped over). The function header also gets the call
    when the label is not inside that function, because the header's own entry never passes through the label. No
    label: the call goes after the function header, as before."""
    li = _label_index(lines, label_re)
    span = _fn_span(lines, fn_re)
    inside = li is not None and span is not None and span[0] < li < span[1]
    n = 0
    if li is not None:
        j = li + 1
        if j < len(lines) and INT_PREAMBLE_RE.match(lines[j]):
            j += 1
        if not (j < len(lines) and _is(lines[j], call)):
            lines.insert(j, f"    {call}")
            n += 1
    if span is not None and (li is None or not inside):
        span = _fn_span(lines, fn_re)          # the label insert above may have moved the header
        fi = span[0]
        if not (fi + 1 < len(lines) and _is(lines[fi + 1], call)):
            lines.insert(fi + 1, f"    {call}")
            n += 1
    return n


def pass_synth2(lines, include_line):
    """Include plus the ramp and mixer calls in the synth2 image. Returns (ramp, mix)."""
    if not any("spu_synth2_fast.h" in line and INCLUDE_RE.match(line) for line in lines):
        insert_include(lines, include_line)
    ramp = _insert_hook(lines, RAMP_LABEL_RE, RAMP_FN_RE, RAMP_CALL)
    mix = _insert_call_before_label_or_after_fn(lines, MIX_LABEL_RE, MIX_FN_RE, MIX_CALL)
    return ramp, mix


def pass_synth2_clear(lines):
    """Fix 59: the byte-clear loop at 00000AC4 in the synth2 TU. The call goes before the loop label (after the
    prologue, so r4 / r5 / r7 are set), else after the function header. Returns 0 or 1; idempotent."""
    return _insert_call_before_label_or_after_fn(lines, CLEAR_LABEL_RE, CLEAR_FN_RE, CLEAR_CALL)


def pass_synth2_resample(lines):
    """The resampler call (1090 -> 1120 loop): after loc_00001090: (past a merged-chunk preamble) when that label
    exists, and at the head of spu_func_00001090 when the label is not inside it. Returns the number of calls
    inserted (0 or more; 0 on a re-run). No return follows a call: the lifted body runs after it."""
    return _insert_hook(lines, RESAMPLE_LABEL_RE, RESAMPLE_FN_RE, RESAMPLE_CALL)


def pass_poll_wait(lines, site):
    """Fix 245: the Havok ticket-lock back-edge in one image. Returns the number of replacements (0 or 1).

    The four lines the lifter emits for `if (ticket != now_serving) goto loc` (the spin): ai / rotqby / ceqh, then the
    branch on gpr[30]. The branch becomes a call to spu_getllar_poll_wait (it spins, or parks, and never changes a
    guest register) followed by the same goto. A site number per image, from POLL_WAIT_FIRST_SITE."""
    n = len(lines)
    done = 0
    for i in range(n - 3):
        if not POLL_AI_RE.match(lines[i]):
            continue
        if not (_is(lines[i + 1], POLL_ROTQBY) and _is(lines[i + 2], POLL_CEQH)):
            continue
        m = POLL_BRANCH_RE.match(lines[i + 3])
        if not m:
            continue
        indent, target = m.group(1), m.group(2)
        lines[i + 3] = (f"{indent}if (ctx->gpr[30]._u16[0] == 0) {{ spu_getllar_poll_wait(ctx, {site}, "
                        f"ctx->gpr[14]._u16[0], ctx->gpr[7]._u32[0]); goto {target}; }}")
        done += 1
        break   # one back-edge per image: the first Havok ticket spin in it
    if done:
        ensure_proto(lines, POLL_PROTO)
    return done


# ---- Round 51b: pass_dispq_native (Fix 112 + Fix 150) ------------------------------------------------------------
# The native pop is the bodies of the 15 chain functions, copied from the matched TU after pass_dispq_wait and
# pass_wrch_light, with the transfers between them rewritten to gotos. The batch template (DES_DISPQ_BATCH) needs
# the queue's local-store layout, which differs between the real image and the synthetic harness fixture; that
# is the only per-file input, given as a named layout.

DISPQ_CHAIN = (0x4808, 0x4618, 0x4694, 0x5120, 0x4804, 0x4958, 0x49C0, 0x4A08,
               0x3C90, 0x3D18, 0xC358, 0xC438, 0xC490, 0xC408, 0xC418)
DISPQ_HOOK_FN_ADDR = 0x4808
DISPQ_INLINE_CALLS = {0x4818: 0x3C90, 0x4734: 0xC358}   # link address -> inlined callee (the R_ label returns there)
# Chain members whose SPU_RET goes to an R_ label. The lifter merges chunks (spu_lifter.py merge_chunk_groups): 3C90
# contains 3D18 inline, C358 contains C438/C490/C408/C418 inline, so every function in those groups returns to the
# call site that entered the group (4818 for 3C90, 4734 for C358).
DISPQ_TAIL_RETURN = {0x3C90: 0x4818, 0x3D18: 0x4818,
                     0xC358: 0x4734, 0xC438: 0x4734, 0xC490: 0x4734, 0xC408: 0x4734, 0xC418: 0x4734}
# Entries the native pop is entered at (4808 from the hook, 4958 and 49C0 from the DISPATCH tail). A chain segment is
# emitted only when a goto from an emitted segment reaches it: unreachable ones would carry unused labels.
DISPQ_ROOTS = (0x4808, 0x4958, 0x49C0)
DISPQ_IMPOSSIBLE_IN_3C90 = (0x3D68, 0x4130)              # 3C90's rare exits, tested before the entry (des_dispq_rare)
DISPQ_RET_BLOCK_NATIVE = ("{ ctx->pc = ctx->gpr[0]._u32[0]; if (ctx->host_depth == 0) "
                          "g_spu_trampoline_fn = spu_indirect_branch; return 1; }")
DISPQ_LAYOUTS = {
    # Real image: the cursor word at LS 0x13400 (word 0), the producer word of the control line at LS 0x13480,
    # the cursor is an EA, the entry is 16 bytes (the spu_lifter.py statement shapes, Fix 112 Round 50c notes).
    "real": (
        "#define DES_DQ_LINE(c) ((c) & ~127u)\n"
        "#define DES_DQ_OFF(c) ((c) & 127u)\n"
        "#define DES_DQ_ESIZE 16u\n"
        "#define DES_DQ_CUR(ctx) des_dispq_ls32((ctx), 0x13400u)\n"
        "#define DES_DQ_PROD(ctx) des_dispq_ls32((ctx), 0x13480u)\n"),
    # Synthetic harness fixture (tools/tests/dispq/spu_recomp_fixture.c): tail at LS 0x13400, head at LS 0x13404,
    # 4-byte entries in the ring at EA 0x20080, counts (not EAs) as the cursor.
    "fixture": (
        "#define DES_DQ_LINE(c) ((0x20080u + 4u * ((c) & 511u)) & ~127u)\n"
        "#define DES_DQ_OFF(c) ((0x20080u + 4u * ((c) & 511u)) & 127u)\n"
        "#define DES_DQ_ESIZE 4u\n"
        "#define DES_DQ_CUR(ctx) des_dispq_ls32((ctx), 0x13400u)\n"
        "#define DES_DQ_PROD(ctx) des_dispq_ls32((ctx), 0x13404u)\n"),
}

DISPQ_HELPERS = r'''/* PORT PATCH (Demon's Souls NOTES fix 112): a native queue pop for the command dispatcher (Round 51b).
 * des_dispq_native (end of this file) is the bodies of the 15 functions of the chain 4808 -> 4618 -> 4694 -> the
 * jump table, copied by tools/spu_opt.py (pass_dispq_native). Only the transfers changed: tail calls inside the chain
 * are gotos; the two inlined calls (3C90 at 0x4818, C358 at 0x4734) return to labels and restore the image id as
 * spu_img_restore does; every channel and MFC operation is still spu_wrch / spu_rdch. It hands back where the lifted
 * code would itself transfer: at 4808 (every DES_DISPQ_BURST commands), at 5120 (after DES_DISPQ_IDLE empty polls),
 * and at every handler but 4958 and 49C0 (the indirect branch, as before). It runs only while the tail-call path
 * would be taken anyway: direct transfers on, a step counted, interrupts off, lockstep off, no stack-reset hint on
 * these entries. DES_DISPQ_NATIVE=0 turns it off.
 *   DES_DISPQ_BATCH=1  a same-line entry below the producer of the last full pass skips its GETLLAR and entry GET
 *                      (the cached line is what the GET would bring; the PUTLLC still runs)
 *   DES_DISPQ_BATCH=3  verify: run every MFC op and compare each entry a batch would take with the GET's bytes
 *   DES_DISPQ_BATCH_STATS=1  print the counts at exit (always on in mode 3). */
#include "@PRE@spu_lockstep.h"
#include "@PRE@spu_interp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DES_DISPQ_BURST 256u
#define DES_DISPQ_IDLE 64u
@LAYOUT@

static int des_dispq_native(spu_context* ctx, int entry);

static int des_dispq_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("DES_DISPQ_NATIVE"); on = !(e && *e == '0'); }
    return on;
}

static uint32_t des_dispq_ls32(const spu_context* ctx, uint32_t a)
{
    const uint8_t* q = ctx->ls + a;
    return ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | (uint32_t)q[3];
}

static int des_dispq_gate(spu_context* ctx)
{   /* the 15 entries' stack-reset hints, folded again only when the registration count moves (published after the hint) */
    static const uint16_t pcs[] = { 0x4808, 0x4618, 0x4694, 0x5120, 0x4804, 0x4958, 0x49C0, 0x4A08,
                                    0x3C90, 0x3D18, 0xC358, 0xC438, 0xC490, 0xC408, 0xC418 };
    static SPU_THREAD_LOCAL unsigned t_n = ~0u;
    static SPU_THREAD_LOCAL int t_hint;
    if (g_spu_direct < 0) spu_direct_init();
    if (!(g_spu_direct > 0 && ctx->steps && !ctx->int_enable && g_yz_lockstep_on <= 0)) return 0;
    const unsigned n = __atomic_load_n(&g_spu_stack_reset_count, __ATOMIC_ACQUIRE);
    if (n != t_n) {
        t_hint = 0;
        for (unsigned i = 0; i < sizeof pcs / sizeof pcs[0]; i++) t_hint |= g_spu_stack_reset_hint[(pcs[i] >> 2) & 1023u];
        t_n = n;
    }
    return !t_hint;
}

/* The indirect branch to a command handler is a plain lookup (nothing spu_indirect_branch does besides finding the
 * function applies to this image), so DISPATCH may enter 4958 / 49C0 directly. */
static int des_dispq_plain(spu_context* ctx, uint32_t pc, spu_lifted_fn want)
{
    static int diag = -1;
    if (diag < 0) diag = (getenv("SPU_POLLTRACE") || getenv("SPU_IBCOV") || getenv("SPU_JOBTRACE")) ? 1 : 0;
    return !diag && !ctx->policy_mode && !ctx->resident_task && !ctx->resident_ovl && !ctx->module_img_a00 &&
           spu_lifted_lookup(ctx, pc) == want;
}

/* 3C90's branches out of the inlined call: 3D68 when LS[0x13384] <= LS[0x13388] (no free slot), 4130 for command
 * 35 (0x9023, the done words). Both depend only on local store and r5 as they stand at the entry. */
static int des_dispq_rare(spu_context* ctx)
{
    return !(des_dispq_ls32(ctx, 0x13384u) > des_dispq_ls32(ctx, 0x13388u)) ||
           (ctx->gpr[5]._u32[0] & 255u) == 35u;
}

static void des_dispq_impossible(spu_context* ctx, uint32_t where)
{
    fprintf(stderr, "[dispq] native pop left its paths at 0x%05X (pc=0x%05X img=%d) -- a bug, halting\n",
            (unsigned)where, (unsigned)ctx->pc, (int)ctx->image_id);
    fflush(stderr);
    ctx->status = SPU_STATUS_STOPPED_BY_HALT;
    spu_halt(ctx);
}

/* Fix 150, the batch: one full pass records its line (the GET's bytes), the producer it saw, and the first entry. */
typedef struct { int ok, skip, verify; uint32_t ea, c0, prod; uint8_t line[128]; } des_dq_bt;
static unsigned long long s_dqb_full, s_dqb_hit, s_dqb_chk, s_dqb_mis;

static void des_dispq_batch_report(void)
{
    fprintf(stderr, "[dispq-batch] full passes %llu, batched %llu, verified %llu, mismatches %llu\n",
            s_dqb_full, s_dqb_hit, s_dqb_chk, s_dqb_mis);
}

static int des_dispq_batch_mode(void)
{
    static int m = -1;
    if (m < 0) {
        const char* e = getenv("DES_DISPQ_BATCH");
        const char* st = getenv("DES_DISPQ_BATCH_STATS");
        m = (e && (e[0] == '1' || e[0] == '3') && !e[1]) ? e[0] - '0' : 0;
        if (m == 3 || (st && st[0] == '1')) atexit(des_dispq_batch_report);
    }
    return m;
}

static void des_dispq_bt_pre(des_dq_bt* b, spu_context* ctx, int mode)
{
    b->skip = b->verify = 0;
    if (!mode || !b->ok) return;
    const uint32_t c = DES_DQ_CUR(ctx);
    if (DES_DQ_LINE(c) == b->ea && c >= b->c0 && c < b->prod) {
        if (mode == 3) b->verify = 1; else b->skip = 1;
    } else {
        b->ok = 0;
    }
}

static void des_dispq_bt_got(des_dq_bt* b, spu_context* ctx, int mode, uint32_t c, const uint8_t* got)
{
    if (b->verify) {
        s_dqb_chk++;
        if (memcmp(got + DES_DQ_OFF(c), b->line + DES_DQ_OFF(c), DES_DQ_ESIZE) != 0) {
            if (s_dqb_mis < 16) fprintf(stderr, "[dispq-batch] MISMATCH cursor %u line 0x%08X\n", (unsigned)c, (unsigned)b->ea);
            s_dqb_mis++;
        }
    } else if (mode && !b->skip) {
        s_dqb_full++;
        b->ok = 1;
        b->ea = DES_DQ_LINE(c);
        b->c0 = c;
        b->prod = DES_DQ_PROD(ctx);
        memcpy(b->line, got, sizeof b->line);
    }
}
'''

DISPQ_DISPATCH_TAIL = r'''DISPATCH:
    idle = 0;
    if (ctx->pc == 0x4958u && des_dispq_gate(ctx) && des_dispq_plain(ctx, 0x4958u, @P@spu_func_00004958)) goto L_4958;
    if (ctx->pc == 0x49C0u && des_dispq_gate(ctx) && des_dispq_plain(ctx, 0x49C0u, @P@spu_func_000049C0)) goto L_49C0;
    g_spu_trampoline_fn = spu_indirect_branch;
    return 1;
HANDOFF_4808:
    ctx->pc = 0x4808u;
    g_spu_trampoline_fn = @P@spu_func_00004808;
    return 1;'''

DISPQ_PRELUDE = {
    0x4808: ("    if (!des_dispq_gate(ctx)) { if (entry) return 0; goto HANDOFF_4808; }\n"
             "    if (iter && ++iter > DES_DISPQ_BURST) goto HANDOFF_4808;\n"
             "    if (!iter) iter = 1;\n"
             "    if (des_dispq_rare(ctx)) { if (entry) return 0; goto HANDOFF_4808; }\n"
             "    entry = 0;"),
    0x4618: "    des_dispq_bt_pre(&bt, ctx, bt_mode);",
    0x4694: "    bt_cur = DES_DQ_CUR(ctx);",
    0x5120: ("    bt.ok = bt.skip = bt.verify = 0;\n"
             "    if (++idle > DES_DISPQ_IDLE || !des_dispq_gate(ctx)) { ctx->pc = 0x5120u; "
             "g_spu_trampoline_fn = @P@spu_func_00005120; return 1; }"),
}

FN_HEADER_RE = re.compile(r"^void (\w*)spu_func_([0-9A-Fa-f]{8})\(spu_context\* ctx\) \{$")
DISPQ_HOOK_LINE = "        if (des_dispq_on() && des_dispq_native(ctx, 1)) return;   /* PORT PATCH fix 112 */"
DISPQ_LABEL_LOC_RE = re.compile(r"^(\s*)loc_([0-9A-Fa-f]{8}):\s*$")
DISPQ_GOTO_LOC_RE = re.compile(r"\bloc_([0-9A-Fa-f]{8})\b")
# Statement shapes emitted by spu_lifter.py and older emitters. Matched on CODE only (comments removed first).
# A single-line brsl: link, then a braced call block (spu_drain_call(ctx, 0x..) or legacy SPU_DRAIN(ctx); the
# image save/restore may be int or int32_t, with or without spu_img_restore). The callee is checked by _inline_call.
DISPQ_CALL1_RE = re.compile(
    r"^(\s*)ctx->gpr\[(\d+)\]\s*=\s*spu_link\(\s*(0x[0-9A-Fa-f]+)u?\s*\);\s*\{[^}]*\b(\w*spu_func_[0-9A-Fa-f]{8})\(ctx\);[^}]*\}\s*$")
# The two-line brsl: the link statement, then the call block on the next line.
DISPQ_LINK_RE = re.compile(r"^(\s*)ctx->gpr\[(\d+)\]\s*=\s*spu_link\(\s*(0x[0-9A-Fa-f]+)u?\s*\);\s*$")
DISPQ_CALL_BLOCK_RE = re.compile(r"^\s*\{[^}]*\b(\w*spu_func_[0-9A-Fa-f]{8})\(ctx\);[^}]*\}\s*$")
DISPQ_DRAIN_RE = re.compile(r"\bspu_drain_call\(ctx,\s*(0x[0-9A-Fa-f]+)u?\s*\)")
DISPQ_DRAIN_LEGACY_RE = re.compile(r"\bSPU_DRAIN\(ctx\)")
# A computed bi (spu_lifter.py:975 and the braced / _ied-prefixed variants): pc, trampoline, return. Groups: indent,
# the optional int_enable prefix, the register. Trampoline may be spu_indirect_branch[_mt] or SPU_IB_DISPATCH.
_IB_TRAMP = r"(?:spu_indirect_branch(?:_mt)?|SPU_IB_DISPATCH)"
_IE_PRE = r"(?P<pre>(?:ctx->int_enable\s*=\s*\d+;\s*)?)"
DISPQ_INDIRECT1_RE = re.compile(
    r"^(\s*)(?:\{\s*)?" + _IE_PRE + r"ctx->pc\s*=\s*ctx->gpr\[(\d+)\]\._u32\[0\];\s*"
    r"g_spu_trampoline_fn\s*=\s*" + _IB_TRAMP + r";\s*return;\s*(?:\}\s*)?$")
# The same under a condition (spu_lifter.py biz/binz/bihz/bihnz): if (COND) { ...; return; }. Groups: indent, cond, pre, reg.
DISPQ_COND_IND_RE = re.compile(
    r"^(\s*)(if \(.+\)) \{\s*" + _IE_PRE + r"ctx->pc\s*=\s*ctx->gpr\[(\d+)\]\._u32\[0\];\s*"
    r"g_spu_trampoline_fn\s*=\s*" + _IB_TRAMP + r";\s*return;\s*\}\s*$")
# A bi $0 return under a condition: if (COND) { SPU_RET(ctx); } (optionally with the int_enable prefix). Groups: indent, cond, pre.
DISPQ_COND_RET_RE = re.compile(r"^(\s*)(if \(.+\)) \{\s*" + _IE_PRE + r"SPU_RET\(ctx\);\s*\}\s*$")
# A plain return: SPU_RET(ctx); with optional braces and int_enable prefix. Groups: indent, pre.
DISPQ_SPU_RET_RE = re.compile(r"^(\s*)(?:\{\s*)?" + _IE_PRE + r"SPU_RET\(ctx\);\s*(?:\}\s*)?$")
DISPQ_LABEL_DEF_RE = re.compile(r"^\s*([A-Za-z_]\w*):(?!:)")
DISPQ_GOTO_RE = re.compile(r"\bgoto (\w+);")
DISPQ_SPU_DIRECT_RE = re.compile(r"SPU_DIRECT\(ctx, (0x[0-9A-Fa-f]+)u?, (\w+)\);")
DISPQ_RETPC_RE = re.compile(r"^(\s*)ctx->pc = ctx->gpr\[(\d+)\]\._u32\[0\];\s*$")
DISPQ_TRAMP_RE = re.compile(r"^\s*g_spu_trampoline_fn\s*=\s*" + _IB_TRAMP + r";\s*$")
DISPQ_RETURN_RE = re.compile(r"^(\s*)return;\s*$")
# Any return or indirect or drain construct left on a code line after every matcher: the pass refuses the image.
DISPQ_UNMATCHED_RE = re.compile(r"\bSPU_RET(?:_REG)?\(|\bspu_indirect_branch(?:_mt)?\b|\bSPU_IB_DISPATCH\b|\bSPU_DRAIN\b")
# The C438 call to 129F0 (not inlined): impossible on this path. Keyed by the link (return) address: the lifter
# links addr + 4, so the brsl at 0xC488 of spu_0001_at_0176C200 returns to 0xC48C; the 51a fixture uses 0xC488.
DISPQ_EXTERNAL_CALLS = {0xC488: 0x129F0, 0xC48C: 0x129F0}
# Fixed reason codes for a declined image (printed as dispq_skip=<code>). Never paths, symbols, or guest data.
DISPQ_SKIP_CODES = ("dup_fn", "unclosed_fn", "missing_fn", "mixed_prefix", "call_mismatch", "unexpected_chain_call",
                    "unexpected_ext_call",
                    "unmatched_ret", "unmatched_indirect", "unknown_indirect", "batch_anchor", "dup_label",
                    "undef_goto", "missing_R_4818", "missing_R_4734", "missing_DISPATCH", "no_dispatch",
                    "leftover_loc", "internal")


class _DispqNoMatch(ValueError):
    """A statement shape the pass does not know: the whole image is left as it was. str(exc) is a DISPQ_SKIP_CODES
    member, the only thing that is ever reported."""


def _dispq_functions(lines):
    """addr -> (prefix, header index, closing-brace index) for the 15 chain functions; raises when any is missing."""
    found = {}
    for i, line in enumerate(lines):
        m = FN_HEADER_RE.match(line)
        if not m:
            continue
        addr = int(m.group(2), 16)
        if addr in found:
            raise _DispqNoMatch("dup_fn")
        end = next((j for j in range(i + 1, len(lines)) if lines[j] == "}"), None)
        if end is None:
            raise _DispqNoMatch("unclosed_fn")
        found[addr] = (m.group(1), i, end)
    if any(a not in found for a in DISPQ_CHAIN):
        raise _DispqNoMatch("missing_fn")
    prefixes = {found[a][0] for a in DISPQ_CHAIN}
    if len(prefixes) != 1:
        raise _DispqNoMatch("mixed_prefix")
    return found


def _local_label(addr, target):
    """The namespaced name of a function-local label: L_<function>_<target> (never a top-level L_<function>)."""
    return f"L_{addr:04X}_{target:04X}"


def _ret_block(addr, indent):
    """A bi $r0 return: the tail return to the call site of the group, or the native return block."""
    if addr in DISPQ_TAIL_RETURN:
        return f"{indent}{{ ctx->pc = ctx->gpr[0]._u32[0]; goto R_{DISPQ_TAIL_RETURN[addr]:X}; }}"
    return f"{indent}{DISPQ_RET_BLOCK_NATIVE}"


def _code_view(lines):
    """The code of each line with /* ... */ and // comments removed (state carried across lines). Same length."""
    out, in_block = [], False
    for ln in lines:
        code, i = "", 0
        while i < len(ln):
            if in_block:
                j = ln.find("*/", i)
                if j < 0:
                    break
                in_block, i = False, j + 2
                continue
            if ln.startswith("/*", i):
                in_block, i = True, i + 2
                continue
            if ln.startswith("//", i):
                break
            code += ln[i]
            i += 1
        out.append(code)
    return out


def _balanced(code):
    return code.count("{") == code.count("}")


def _call_ok(code, ret):
    """The drain of a call block names the link's return address (or is the legacy SPU_DRAIN(ctx))."""
    m = DISPQ_DRAIN_RE.search(code)
    if m:
        if int(m.group(1), 16) != ret:
            raise _DispqNoMatch("call_mismatch")
    elif not DISPQ_DRAIN_LEGACY_RE.search(code):
        raise _DispqNoMatch("call_mismatch")


def _inline_call(ind, ret, callee):
    """The brsl of a chain member: it returns to an R_ label, so the callee is the one inlined there (strict)."""
    if DISPQ_INLINE_CALLS.get(ret) != callee:
        raise _DispqNoMatch("unexpected_chain_call")
    return [f"{ind}ctx->gpr[0] = spu_link(0x{ret:X}u); si_{ret:X} = (int32_t)ctx->image_id; goto L_{callee:04X};",
            f"R_{ret:X}: ctx->image_id = ctx->module_img_a00 ? ctx->module_img_a00 : si_{ret:X};"]


def _call_stmt(ind, reg, ret, callee, raw):
    """One brsl, after its drain was checked. raw: the lifted text of its line(s), kept verbatim.

    - a chain member: link through gpr[0] and inline it (strict, see _inline_call);
    - the C438 call to 129F0 (DISPQ_EXTERNAL_CALLS): impossible on this path, halt if it is ever reached;
    - any other call: a complete, self-contained statement (the callee is declared where the chain already calls it,
      and spu_drain_call restores host_depth and the image id before the next statement): kept verbatim, any link reg.
    """
    if callee in DISPQ_CHAIN:
        if reg != 0:
            raise _DispqNoMatch("unexpected_chain_call")
        return _inline_call(ind, ret, callee)
    if DISPQ_EXTERNAL_CALLS.get(ret) == callee:
        if reg != 0:
            raise _DispqNoMatch("unexpected_ext_call")
        return [f"{ind}des_dispq_impossible(ctx, 0x{ret:X}u); return 1;"]
    return list(raw)


def _dispatch_stmt(addr, indent, pre, reg):
    """A computed jump of one statement: a bi $0 return (tail or native block), or the dispatcher for $2."""
    if reg == 0:
        return _ret_block(addr, f"{indent}{pre}")
    if reg == 2:
        return f"{indent}{pre}ctx->pc = ctx->gpr[2]._u32[0]; goto DISPATCH;"
    raise _DispqNoMatch("unknown_indirect")


def _dispq_segment(body, addr):
    """Rewrite one function body into native statements. Returns the new lines (no entry label, no fall-off guard).

    Matching is on the code view (comments removed); a line without code is kept as it was.
    Function-local labels are namespaced L_<addr>_<target> so they cannot collide with the entry labels of the chain
    (the lifter emits the same loc_ label for an inline chunk and for its standalone function).
    """
    code = _code_view(body)
    out = []
    i, n = 0, len(body)
    while i < n:
        line = code[i]
        if not line.strip():
            out.append(body[i])
            i += 1
            continue
        m = DISPQ_LABEL_LOC_RE.match(line)
        if m:
            target = int(m.group(2), 16)
            if target != addr:
                out.append(f"{_local_label(addr, target)}:")
            i += 1
            continue
        m = DISPQ_CALL1_RE.match(line)
        if m:
            reg, ret = int(m.group(2)), int(m.group(3), 16)
            _call_ok(line, ret)
            out.extend(_call_stmt(m.group(1), reg, ret, int(m.group(4)[-8:], 16), [body[i]]))
            i += 1
            continue
        m = DISPQ_LINK_RE.match(line)
        if m and i + 1 < n and DISPQ_CALL_BLOCK_RE.match(code[i + 1]):
            reg, ret = int(m.group(2)), int(m.group(3), 16)
            _call_ok(code[i + 1], ret)
            callee = int(DISPQ_CALL_BLOCK_RE.match(code[i + 1]).group(1)[-8:], 16)
            out.extend(_call_stmt(m.group(1), reg, ret, callee, [body[i], body[i + 1]]))
            i += 2
            continue
        m = DISPQ_INDIRECT1_RE.match(line)
        if m and _balanced(line):
            out.append(_dispatch_stmt(addr, m.group(1), m.group(2), int(m.group(3))))
            i += 1
            continue
        m = DISPQ_COND_IND_RE.match(line)
        if m and _balanced(line):
            stmt = _dispatch_stmt(addr, "", m.group(3), int(m.group(4))).strip()
            out.append(f"{m.group(1)}{m.group(2)} {{ {stmt} }}")
            i += 1
            continue
        m = DISPQ_RETPC_RE.match(line)
        if m and i + 2 < n and DISPQ_TRAMP_RE.match(code[i + 1]) and DISPQ_RETURN_RE.match(code[i + 2]):
            out.append(_dispatch_stmt(addr, m.group(1), "", int(m.group(2))))
            i += 3
            continue
        m = DISPQ_SPU_RET_RE.match(line)
        if m and _balanced(line):
            out.append(_ret_block(addr, m.group(1) + m.group(2)))
            i += 1
            continue
        m = DISPQ_COND_RET_RE.match(line)
        if m and _balanced(line):
            out.append(f"{m.group(1)}{m.group(2)} {{ {m.group(3)}{_ret_block(addr, '').strip()} }}")
            i += 1
            continue
        if DISPQ_UNMATCHED_RE.search(line):
            if "SPU_RET" in line:
                raise _DispqNoMatch("unmatched_ret")
            if "SPU_DRAIN" in line:
                raise _DispqNoMatch("call_mismatch")
            raise _DispqNoMatch("unmatched_indirect")
        m = DISPQ_SPU_DIRECT_RE.search(line)
        if m:
            target = int(m.group(1), 16)
            fn = m.group(2)
            if target in DISPQ_CHAIN:
                repl = f"ctx->pc = 0x{target:X}u; goto L_{target:04X};"
            elif addr == 0x3C90 and target in DISPQ_IMPOSSIBLE_IN_3C90:
                repl = f"des_dispq_impossible(ctx, 0x{target:X}u); return 1;"
            else:
                repl = f"ctx->pc = 0x{target:X}u; g_spu_trampoline_fn = {fn}; return 1;"
            line = line[:m.start()] + repl + line[m.end():]
        line = re.sub(r"\breturn;", "return 1;", line)   # HALT-ASSERT lines, also inside braces
        line = DISPQ_GOTO_LOC_RE.sub(
            lambda g: f"L_{addr:04X}" if int(g.group(1), 16) == addr else _local_label(addr, int(g.group(1), 16)), line)
        out.append(line)
        i += 1
    return out


def _gpr_value(seg, idx, reg, depth=0):
    """The constant an ctx->gpr[reg] holds at seg[idx] (spu_il, or spu_ori(x, 0) of one), or None."""
    if depth > 4:
        return None
    il_re = re.compile(rf"^\s*ctx->gpr\[{reg}\] = spu_il\((0x[0-9A-Fa-f]+|\d+)[uU]?\);")
    ori_re = re.compile(rf"^\s*ctx->gpr\[{reg}\] = spu_ori\(ctx->gpr\[(\d+)\], 0\);")
    for j in range(idx - 1, -1, -1):
        if not re.search(rf"ctx->gpr\[{reg}\] = ", seg[j]):
            continue
        m = il_re.match(seg[j])
        if m:
            return int(m.group(1), 0)
        m = ori_re.match(seg[j])
        if m:
            return _gpr_value(seg, j, int(m.group(1)), depth + 1)
        return None
    return None


def _wrch_regs(seg, idx, channel):
    """The register of the last spu_wrch(ctx, channel, ctx->gpr[R]) before idx: (R, line index) or None."""
    pat = re.compile(rf"^\s*spu_wrch\(ctx, {channel}, ctx->gpr\[(\d+)\]\);\s*$")
    for j in range(idx - 1, -1, -1):
        m = pat.match(seg[j])
        if m:
            return int(m.group(1)), j
    return None


def _wrap_batch(seg, addr):
    """Fix 150 wraps in the 4618 (GETLLAR) and 4694 (entry GET) bodies. Raises when an anchor is not unique."""
    if addr == 0x4618:
        pat = re.compile(r"^(\s*)spu_wrch\(ctx, MFC_Cmd, ctx->gpr\[(\d+)\]\);\s*$")
        hits = []
        for j, line in enumerate(seg):
            m = pat.match(line)
            if m and _gpr_value(seg, j, int(m.group(2))) == 0xD0:
                hits.append((j, m))
        if len(hits) != 1:
            raise _DispqNoMatch("batch_anchor")
        j, m = hits[0]
        seg[j] = f"{m.group(1)}if (!bt.skip) spu_wrch(ctx, MFC_Cmd, ctx->gpr[{m.group(2)}]);"
        return
    if addr == 0x4694:
        pat = re.compile(r"^(\s*)spu_wrch\(ctx, MFC_Cmd, ctx->gpr\[(\d+)\]\);\s*$")
        hits = []
        for j, line in enumerate(seg):
            m = pat.match(line)
            if m and _gpr_value(seg, j, int(m.group(2))) == 0x40:
                hits.append((j, m))
        if len(hits) != 1:
            raise _DispqNoMatch("batch_anchor")
        j, m = hits[0]
        lsa = _wrch_regs(seg, j, "MFC_LSA")
        size = _wrch_regs(seg, j, "MFC_Size")
        if lsa is None or size is None or _gpr_value(seg, size[1], size[0]) != 128:
            raise _DispqNoMatch("batch_anchor")
        reg_lsa, at = lsa
        for k in range(at + 1, j):
            if re.search(rf"ctx->gpr\[{reg_lsa}\] = ", seg[k]):
                raise _DispqNoMatch("batch_anchor")
        ind, reg_get = m.group(1), int(m.group(2))
        seg[j] = (
            f"{ind}{{ const uint32_t bt_lsa = ctx->gpr[{reg_lsa}]._u32[0] & 0x3FFFFu;\n"
            f"{ind}  if (bt.skip && bt_lsa <= 0x3FF80u) {{ memcpy(ctx->ls + bt_lsa, bt.line, sizeof bt.line); s_dqb_hit++; }}\n"
            f"{ind}  else {{ spu_wrch(ctx, MFC_Cmd, ctx->gpr[{reg_get}]); des_dispq_bt_got(&bt, ctx, bt_mode, bt_cur, ctx->ls + bt_lsa); }} }}")


def _validate_native(text_lines):
    """Fail-safe check of the generated body before anything is written: every goto has one definition, no label is
    defined twice, the two call-return labels and the dispatcher exist, and no lifter label is left (comments do not
    count). Raises _DispqNoMatch with a fixed reason code."""
    code = _code_view(text_lines)
    defs = {}
    gotos = set()
    for ln in code:
        m = DISPQ_LABEL_DEF_RE.match(ln)
        if m:
            defs[m.group(1)] = defs.get(m.group(1), 0) + 1
        gotos.update(DISPQ_GOTO_RE.findall(ln))
    if any(v > 1 for v in defs.values()):
        raise _DispqNoMatch("dup_label")
    if any(g not in defs for g in gotos):
        raise _DispqNoMatch("undef_goto")
    for need in ("R_4818", "R_4734", "DISPATCH"):
        if need not in defs:
            raise _DispqNoMatch("missing_" + need)
    if "DISPATCH" not in gotos:
        raise _DispqNoMatch("no_dispatch")
    if any(re.search(r"\bloc_[0-9A-Fa-f]{8}\b", ln) for ln in code):
        raise _DispqNoMatch("leftover_loc")


def _native_lines(lines, prefix, layout):
    """The full text of des_dispq_native, built from the chain functions in lines. Raises _DispqNoMatch."""
    found = _dispq_functions(lines)
    segs = {}
    for addr in DISPQ_CHAIN:
        _, fi, end = found[addr]
        body = _dispq_segment(lines[fi + 1:end], addr)
        if addr in (0x4618, 0x4694):
            _wrap_batch(body, addr)
        segs[addr] = body
    prelude = {a: DISPQ_PRELUDE.get(a, "").replace("@P@", prefix) for a in DISPQ_CHAIN}
    dispatch_text = DISPQ_DISPATCH_TAIL.replace("@P@", prefix)
    # Reachability from the roots: a segment is emitted when a goto from an emitted segment (or the dispatcher) names it.
    top_ref = re.compile(r"goto L_([0-9A-F]{4});")
    refs = {a: {int(x, 16) for x in top_ref.findall("\n".join(segs[a] + [prelude[a]]))} for a in DISPQ_CHAIN}
    reach = set()
    work = list(DISPQ_ROOTS) + [int(x, 16) for x in top_ref.findall(dispatch_text)]
    while work:
        a = work.pop()
        if a in reach or a not in segs:
            continue
        reach.add(a)
        work.extend(refs[a])
    head = [
        "/* GENERATED by tools/spu_opt.py pass_dispq_native from this file's own chain functions (Round 51b). */",
        "static int des_dispq_native(spu_context* ctx, int entry)",
        "{",
        "    unsigned iter = 0, idle = 0;",
        "    des_dq_bt bt;",
        "    uint32_t bt_cur = 0;",
        "    const int bt_mode = des_dispq_batch_mode();",
        "    int32_t si_4818 = 0, si_4734 = 0;",
        "    memset(&bt, 0, sizeof bt);",
    ]
    body = []
    for addr in DISPQ_CHAIN:
        if addr not in reach:
            continue
        body.append(f"L_{addr:04X}:")
        if prelude[addr]:
            body.append(prelude[addr])
        body.extend(segs[addr])
        body.append(f"    des_dispq_impossible(ctx, 0x{addr:X}u); return 1;   /* fell off 0x{addr:05X} */")
    body.append(dispatch_text)
    text = "\n".join(head + body + ["}"])
    # Labels nothing jumps to are dropped (a standalone label line goes; a label before a statement loses its name).
    all_refs = set(re.findall(r"goto (\w+);", text))
    out = []
    for ln in text.split("\n"):
        m = re.match(r"^(\s*)(L_[0-9A-F_]+|R_[0-9A-F]+|DISPATCH|HANDOFF_4808):(.*)$", ln)
        if m and m.group(2) not in all_refs:
            if m.group(3).strip() == "":
                continue
            ln = f"{m.group(1)}{m.group(3).lstrip()}"
        out.append(ln)
    _validate_native(out)
    return out, prefix


def pass_dispq_native(lines, layout="real", prefix=RUNTIME_INCLUDE_DEFAULT):
    """Fix 112 + Fix 150 in the matched dispatcher TU. Returns 1 when the native pop was added, else 0 (lines untouched).

    Run after pass_dispq_wait and pass_wrch_light. Idempotent: an image that already has des_dispq_native returns 0.
    Fail-safe: any missing chain function, anchor or unknown statement shape returns 0 with lines unchanged.
    """
    return _pass_dispq_native(lines, layout, prefix)[0]


def _pass_dispq_native(lines, layout, prefix):
    """(1, None) when added; (0, None) when already native; (0, code) when declined with a fixed reason code."""
    if any("static int des_dispq_native(" in ln for ln in lines):
        return 0, None
    if layout not in DISPQ_LAYOUTS:
        raise ValueError("layout")
    try:
        found = _dispq_functions(lines)
        prefix_name = found[DISPQ_HOOK_FN_ADDR][0]
        native_body, _ = _native_lines(lines, prefix_name, layout)
        _, hook_fi, _ = found[DISPQ_HOOK_FN_ADDR]
        helpers = DISPQ_HELPERS.replace("@PRE@", prefix).replace("@LAYOUT@", DISPQ_LAYOUTS[layout]).split("\n")
        new = list(lines)
        # hook first (highest index), then the native body at the end, then the helper block after the includes.
        new.insert(hook_fi + 1, DISPQ_HOOK_LINE)
        while new and new[-1] == "":
            new.pop()
        new.append("")
        new.extend(native_body)
        new.append("")
        last_inc = max((k for k, ln in enumerate(new[:80]) if INCLUDE_RE.match(ln)), default=-1)
        new[last_inc + 1:last_inc + 1] = helpers
    except _DispqNoMatch as exc:
        code = str(exc)
        return 0, (code if code in DISPQ_SKIP_CODES else "internal")
    lines[:] = new
    return 1, None


def optimize(src: Path, dst: Path):
    """Copy src to dst and apply the passes. Returns the counts dict."""
    copied = copy_tree(src, dst)
    counts = {"files": len(copied), "lr_wait": 0, "dispq_wait": 0, "wrch_light": 0, "dispq_native": 0,
              "synth2_ramp": 0, "synth2_mix": 0, "synth2_resample": 0, "synth2_clear": 0, "poll_wait": 0,
              "dispq_skip": None}
    synth2_keys, dispatch_keys = registry_dirs(dst)
    images = sorted(p.parent for p in dst.glob("*/spu_recomp.c"))

    # synth2: registry key first, then directory names (synthetic trees without a registry).
    if synth2_keys:
        synth2_images = [d for d in images if d.name in synth2_keys]
    else:
        synth2_images = [d for d in images if FALLBACK_SYNTH2_NAME_RE.fullmatch(d.name)]
    for image in synth2_images:
        source = image / "spu_recomp.c"
        text = source.read_text(encoding="utf-8")
        lines = text.split("\n")
        include = f'#include "{runtime_prefix(image)}spu_synth2_fast.h"'
        ramp, mix = pass_synth2(lines, include)
        counts["synth2_ramp"] += ramp
        counts["synth2_mix"] += mix
        counts["synth2_resample"] += pass_synth2_resample(lines)
        counts["synth2_clear"] += pass_synth2_clear(lines)
        _write_if_changed(source, text, lines)

    # lr_wait: any image, at most LR_WAIT_MAX_IMAGES images. The site is the matched target PC (lr_wait_site).
    used = 0
    extra_state = [LR_WAIT_EXTRA_FIRST]
    for image in images:
        if used >= LR_WAIT_MAX_IMAGES:
            break
        source = image / "spu_recomp.c"
        text = source.read_text(encoding="utf-8")
        lines = text.split("\n")
        done = pass_lr_wait(lines, extra_state)
        if done:
            counts["lr_wait"] += done
            used += 1
            _write_if_changed(source, text, lines)

    # poll_wait (Fix 245): the Havok ticket-lock back-edge, in at most POLL_WAIT_MAX_IMAGES images.
    used = 0
    for image in images:
        if used >= POLL_WAIT_MAX_IMAGES:
            break
        source = image / "spu_recomp.c"
        text = source.read_text(encoding="utf-8")
        lines = text.split("\n")
        done = pass_poll_wait(lines, POLL_WAIT_FIRST_SITE + used)
        if done:
            counts["poll_wait"] += done
            used += 1
            _write_if_changed(source, text, lines)

    # dispq (Fix 145) in any image; Fix 111 in the dispatcher images (Fix 145 matches, or registry key 526173636).
    dispatch_images = []
    for image in images:
        source = image / "spu_recomp.c"
        text = source.read_text(encoding="utf-8")
        lines = text.split("\n")
        done = pass_dispq(lines)
        if done:
            counts["dispq_wait"] += done
            dispatch_images.append(image)
            _write_if_changed(source, text, lines)
    for image in images:
        if image.name not in dispatch_keys or image in dispatch_images:
            continue
        dispatch_images.append(image)
    for image in dispatch_images:
        source = image / "spu_recomp.c"
        text = source.read_text(encoding="utf-8")
        lines = text.split("\n")
        done = pass_wrch_light(lines)
        if done:
            counts["wrch_light"] += done
            _write_if_changed(source, text, lines)

    # dispq_native (Fix 112 + Fix 150): the matched dispatcher TU only, after pass_dispq_wait and pass_wrch_light.
    for image in images:
        if image.name not in dispatch_keys:
            continue
        source = image / "spu_recomp.c"
        text = source.read_text(encoding="utf-8")
        lines = text.split("\n")
        done, reason = _pass_dispq_native(lines, "real", runtime_prefix(image))
        if done:
            counts["dispq_native"] += done
            _write_if_changed(source, text, lines)
        elif reason and counts["dispq_skip"] is None:
            counts["dispq_skip"] = reason
    return counts


def _write_if_changed(path, text, lines):
    new_text = "\n".join(lines)
    if new_text != text:
        path.write_text(new_text, encoding="utf-8")


def main(argv=None):
    ap = argparse.ArgumentParser(description="Post-lift SPU optimizer (copy, then exact rewrites)")
    ap.add_argument("src", type=Path, help="lifted SPU directory (read only)")
    ap.add_argument("dst", type=Path, help="output directory (replaced)")
    args = ap.parse_args(argv)
    try:
        if not args.src.is_dir():
            raise FileNotFoundError("source")
        if args.dst.resolve() == args.src.resolve() or args.src.resolve() in args.dst.resolve().parents:
            raise ValueError("destination")
        c = optimize(args.src, args.dst)
    except Exception as exc:  # generic line: the caller keeps the detail in its private log
        print(f"spu_opt: failed ({type(exc).__name__})", file=sys.stderr)
        return 1
    print(f"spu_opt: files={c['files']} lr_wait={c['lr_wait']} dispq_wait={c['dispq_wait']} "
          f"wrch_light={c['wrch_light']} synth2_ramp={c['synth2_ramp']} synth2_mix={c['synth2_mix']} "
          f"synth2_resample={c['synth2_resample']} synth2_clear={c['synth2_clear']} poll_wait={c['poll_wait']} "
          f"dispq_native={c['dispq_native']}"
          + (f" dispq_skip={c['dispq_skip']}" if c["dispq_native"] == 0 and c.get("dispq_skip") else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
