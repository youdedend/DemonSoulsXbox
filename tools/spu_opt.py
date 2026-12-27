#!/usr/bin/env python3
"""Post-lift SPU optimizer: copy a lifted SPU tree, then apply three exact rewrites to the copy.

    spu_opt.py <src_spu_dir> <dst_spu_dir>

The source tree is never modified. The copy is deterministic (sorted walk, content written byte for byte), so a
second run on the same input yields identical bytes and sccache-friendly output.

Passes (image roles come from the lifted image directory name, `spu_NNNN` or `spu_NNNN_at_XXXXXXXX`):

  lr_wait    Havok images spu_0006..spu_0009: `rdch(MFC_RdAtomicStat)` -> `spu_rdch_lr_wait(ctx, N-6)`
             (Fix 144, NOTES; the four lifted sites). At most 4 replacements in total.
  dispq      dispatcher image spu_0001: the RdEventStat read in the block at label `loc_00005120` ->
             `spu_rdch_dispq_wait(ctx)` (Fix 145; its fallback is exactly that rdch). In the same image every
             `wrch(MFC_Cmd, ...)` -> `spu_wrch_light(...)` (Fix 111, the dispatcher's PUTLLC). Light is exact for
             every command: spu_wrch_light falls back to spu_wrch for anything but PUTLLC.
  synth2     image spu_0010: `#include` of spu_synth2_fast.h, and one call before each of the labels
             `loc_00002C20:` (gain ramp, spu_synth2_ramp_passes) and `loc_000063C8:` (voice mixer,
             spu_synth2_mix_passes). Each call runs all passes but the last; the lifted loop runs that one.

Every pass is idempotent: a second run finds nothing left to rewrite. A tree that matches none of the roles is
copied unchanged and reports zero edits.

Output: one count line on stdout, nothing else on success:
    spu_opt: files=<N> lr_wait=<A> dispq_wait=<B> wrch_light=<C> synth2_ramp=<D> synth2_mix=<E>
No paths or symbol names are printed. Failures print one generic line to stderr and exit 1.
"""

import argparse
import re
import sys
from pathlib import Path

LR_WAIT_BUDGET = 4
RUNTIME_INCLUDE_DEFAULT = "../../runtime/spu/"

# Channel operands are either the macro name the lifter emits, or the number it emits for a bare `chN`.
RDEVENT_CH = {"SPU_RdEventStat", "0", "0x0"}
RDATOMIC_CH = {"MFC_RdAtomicStat", "27", "0x1b", "0x1B"}
MFCCMD_CH = {"MFC_Cmd", "21", "0x15"}

RDCH_RE = re.compile(
    r"^(?P<pre>\s*(?:loc_[0-9A-Fa-f]+:\s*)?)(?P<lhs>[^=\n;]+?) = spu_rdch\(ctx, (?P<ch>\w+)\);(?P<post>.*)$")
WRCH_RE = re.compile(r"\bspu_wrch\(ctx, (?P<ch>\w+), ")
LABEL_RE = re.compile(r"^\s*loc_(?P<addr>[0-9A-Fa-f]+):")
INCLUDE_RE = re.compile(r'^\s*#\s*include\s+"')
CONTEXT_INCLUDE_RE = re.compile(r'#\s*include\s+"([^"]*)spu_context\.h"')

DISPQ_LABEL = "00005120"
MIX_LABEL = "000063C8"
RAMP_LABEL = "00002C20"

LR_PROTO = "u128 spu_rdch_lr_wait(spu_context* ctx, int site);"
DISPQ_PROTO = "u128 spu_rdch_dispq_wait(spu_context* ctx);"
LIGHT_PROTO = "void spu_wrch_light(spu_context* ctx, uint32_t channel, u128 value);"


def image_role(name):
    """Return (role, site) for a lifted image directory name, or (None, 0)."""
    m = re.fullmatch(r"spu_(\d{4})(?:_at_[0-9A-Fa-f]+)?", name)
    if not m:
        return None, 0
    num = int(m.group(1))
    if 6 <= num <= 9:
        return "lr_wait", num - 6
    if num == 1:
        return "dispatch", 0
    if num == 10:
        return "synth2", 0
    return None, 0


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


def runtime_prefix(image_dir: Path):
    """Include prefix used for spu_context.h in this image, so the new header resolves the same way."""
    for candidate in sorted(image_dir.glob("*.[ch]")):
        m = CONTEXT_INCLUDE_RE.search(candidate.read_text(encoding="utf-8", errors="replace"))
        if m:
            return m.group(1)
    return RUNTIME_INCLUDE_DEFAULT


def insert_after_includes(lines, new_line):
    """Insert new_line after the last leading #include, or at the top when there is none."""
    last = -1
    for i, line in enumerate(lines):
        if INCLUDE_RE.match(line):
            last = i
    lines.insert(last + 1, new_line)


def ensure_proto(lines, proto):
    if proto not in lines:
        insert_after_includes(lines, proto)


def pass_lr_wait(lines, site, budget):
    """Rewrite MFC_RdAtomicStat reads in one Havok image. Returns (replacements, budget_left)."""
    done = 0
    for i, line in enumerate(lines):
        if budget <= 0:
            break
        m = RDCH_RE.match(line)
        if m and m.group("ch") in RDATOMIC_CH:
            lines[i] = f"{m.group('pre')}{m.group('lhs')} = spu_rdch_lr_wait(ctx, {site});{m.group('post')}"
            done += 1
            budget -= 1
    if done:
        ensure_proto(lines, LR_PROTO)
    return done, budget


def pass_dispatch(lines):
    """Fix 145 at the loc_00005120 block, and Fix 111 light wrch for MFC_Cmd. Returns (dispq, wrch_light)."""
    dispq = 0
    for i, line in enumerate(lines):
        lm = LABEL_RE.match(line)
        if not lm or lm.group("addr").upper() != DISPQ_LABEL:
            continue
        for j in range(i, min(i + 4, len(lines))):
            m = RDCH_RE.match(lines[j])
            if m and m.group("ch") in RDEVENT_CH:
                lines[j] = f"{m.group('pre')}{m.group('lhs')} = spu_rdch_dispq_wait(ctx);{m.group('post')}"
                dispq += 1
                break
    light = 0
    for i, line in enumerate(lines):
        def sub(m):
            nonlocal light
            if m.group("ch") not in MFCCMD_CH:
                return m.group(0)
            light += 1
            return f"spu_wrch_light(ctx, {m.group('ch')}, "
        new = WRCH_RE.sub(sub, line)
        lines[i] = new
    if dispq:
        ensure_proto(lines, DISPQ_PROTO)
    if light:
        ensure_proto(lines, LIGHT_PROTO)
    return dispq, light


def pass_synth2(lines, include_line):
    """Include plus one call before each Fix 152 loop label. Returns (ramp, mix)."""
    if not any(INCLUDE_RE.match(line) and "spu_synth2_fast.h" in line for line in lines):
        insert_after_includes(lines, include_line)
    counts = {}
    for label, call in ((RAMP_LABEL, "spu_synth2_ramp_passes(ctx);"),
                        (MIX_LABEL, "spu_synth2_mix_passes(ctx);")):
        idx = None
        for i, line in enumerate(lines):
            lm = LABEL_RE.match(line)
            if lm and lm.group("addr").upper() == label:
                idx = i
                break
        if idx is None:
            counts[label] = 0
            continue
        already = idx > 0 and lines[idx - 1].strip() == call
        if already:
            counts[label] = 0
            continue
        lines.insert(idx, f"    {call}")
        counts[label] = 1
    return counts[RAMP_LABEL], counts[MIX_LABEL]


def optimize(src: Path, dst: Path):
    """Copy src to dst and apply the passes. Returns the counts dict."""
    copied = copy_tree(src, dst)
    counts = {"files": len(copied), "lr_wait": 0, "dispq_wait": 0, "wrch_light": 0,
              "synth2_ramp": 0, "synth2_mix": 0}
    budget = LR_WAIT_BUDGET
    for image in sorted(p for p in dst.iterdir() if p.is_dir()):
        role, site = image_role(image.name)
        if role is None:
            continue
        source = image / "spu_recomp.c"
        if not source.is_file():
            continue
        text = source.read_text(encoding="utf-8")
        lines = text.split("\n")
        if role == "lr_wait":
            done, budget = pass_lr_wait(lines, site, budget)
            counts["lr_wait"] += done
        elif role == "dispatch":
            dispq, light = pass_dispatch(lines)
            counts["dispq_wait"] += dispq
            counts["wrch_light"] += light
        elif role == "synth2":
            include = f'#include "{runtime_prefix(image)}spu_synth2_fast.h"'
            ramp, mix = pass_synth2(lines, include)
            counts["synth2_ramp"] += ramp
            counts["synth2_mix"] += mix
        new_text = "\n".join(lines)
        if new_text != text:
            source.write_text(new_text, encoding="utf-8")
    return counts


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
          f"wrch_light={c['wrch_light']} synth2_ramp={c['synth2_ramp']} synth2_mix={c['synth2_mix']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
