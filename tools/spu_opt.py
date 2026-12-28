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
               - spu_synth2_ramp_passes(ctx); before loc_00002C20:, else after the header of
                 void <prefix>spu_func_00002C20(spu_context* ctx) {
               - spu_synth2_mix_passes(ctx); before loc_000063C8:, else after the header of
                 void <prefix>spu_func_000063C8(spu_context* ctx) {
               - spu_synth2_resample_passes(ctx); /* SYNTH2_RESAMPLE */ as the first statement of
                 void <prefix>spu_func_00001090(spu_context* ctx) { (no return after it)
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
             synth2_clear=<K> poll_wait=<F>
No paths or symbol names are printed. Failures print one generic line to stderr and exit 1.
"""

import argparse
import re
import sys
from pathlib import Path

LR_WAIT_MAX_IMAGES = 4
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

POLL_WAIT_MAX_IMAGES = 4
POLL_WAIT_FIRST_SITE = 6          # lr_wait uses sites 0..3; poll_wait uses 6..9 (Fix 245)
POLL_AI_RE = re.compile(r"^\s*ctx->gpr\[33\] = spu_ai\(ctx->gpr\[7\], 14\);\s*$")
POLL_ROTQBY = "ctx->gpr[31] = spu_rotqby(ctx->gpr[32], ctx->gpr[33]);"
POLL_CEQH = "ctx->gpr[30] = spu_ceqh(ctx->gpr[31], ctx->gpr[14]);"
POLL_BRANCH_RE = re.compile(r"^(\s*)if \(ctx->gpr\[30\]\._u16\[0\] == 0\) goto (loc_[0-9A-Fa-f]+);\s*$")

LR_PROTO = "u128 spu_rdch_lr_wait(spu_context* ctx, int site);"
DISPQ_PROTO = "u128 spu_rdch_dispq_wait(spu_context* ctx);"
LIGHT_PROTO = "void spu_wrch_light(spu_context* ctx, uint32_t channel, u128 value);"
POLL_PROTO = "void spu_getllar_poll_wait(spu_context* ctx, int site, uint32_t my_ticket, uint32_t lock_ea);"
RAMP_CALL = "spu_synth2_ramp_passes(ctx);"
MIX_CALL = "spu_synth2_mix_passes(ctx);"
RESAMPLE_CALL = "spu_synth2_resample_passes(ctx); /* SYNTH2_RESAMPLE */"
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


def pass_lr_wait(lines, site):
    """Rewrite the Fix 144 semaphore read in one image. Returns the number of replacements."""
    done = 0
    n = len(lines)
    for i in range(n - 1):
        if not (_is(lines[i], RDEVENT_LR) and _is(lines[i + 1], ACK_LR)):
            continue
        if not any("SPU_DIRECT(" in lines[j] for j in range(i + 1, min(i + 3, n))):
            continue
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


def pass_synth2(lines, include_line):
    """Include plus the ramp and mixer calls in the synth2 image. Returns (ramp, mix)."""
    if not any("spu_synth2_fast.h" in line and INCLUDE_RE.match(line) for line in lines):
        insert_include(lines, include_line)
    ramp = _insert_call_before_label_or_after_fn(lines, RAMP_LABEL_RE, RAMP_FN_RE, RAMP_CALL)
    mix = _insert_call_before_label_or_after_fn(lines, MIX_LABEL_RE, MIX_FN_RE, MIX_CALL)
    return ramp, mix


_NEVER_RE = re.compile(r"(?!)")   # no label: the resampler call goes after the function header


def pass_synth2_clear(lines):
    """Fix 59: the byte-clear loop at 00000AC4 in the synth2 TU. The call goes before the loop label (after the
    prologue, so r4 / r5 / r7 are set), else after the function header. Returns 0 or 1; idempotent."""
    return _insert_call_before_label_or_after_fn(lines, CLEAR_LABEL_RE, CLEAR_FN_RE, CLEAR_CALL)


def pass_synth2_resample(lines):
    """The resampler call (1090 -> 1120 loop) as the first statement of spu_func_00001090. Returns 0 or 1.

    No return follows the call: the lifted body runs after it, so the passes it does not take run unchanged.
    Idempotent: a call already on the first line of the function is left alone."""
    return _insert_call_before_label_or_after_fn(lines, _NEVER_RE, RESAMPLE_FN_RE, RESAMPLE_CALL)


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


def optimize(src: Path, dst: Path):
    """Copy src to dst and apply the passes. Returns the counts dict."""
    copied = copy_tree(src, dst)
    counts = {"files": len(copied), "lr_wait": 0, "dispq_wait": 0, "wrch_light": 0,
              "synth2_ramp": 0, "synth2_mix": 0, "synth2_resample": 0, "synth2_clear": 0, "poll_wait": 0}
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

    # lr_wait: any image, at most LR_WAIT_MAX_IMAGES images; site = order among the matched images.
    used = 0
    for image in images:
        if used >= LR_WAIT_MAX_IMAGES:
            break
        source = image / "spu_recomp.c"
        text = source.read_text(encoding="utf-8")
        lines = text.split("\n")
        done = pass_lr_wait(lines, used)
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
          f"synth2_resample={c['synth2_resample']} synth2_clear={c['synth2_clear']} poll_wait={c['poll_wait']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
