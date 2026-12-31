#!/usr/bin/env python3
"""Regenerate xbox/ui/ui_theme_c.h from xbox/ui/ui_theme.h (the source of truth).

The C++ theme header carries the palette; the C overlay needs the same values.
This keeps them in one place: edit the header, run this, and ci_check.py
verifies that the generated file is still in sync.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HDR = ROOT / "xbox/ui/ui_theme.h"
OUT = ROOT / "xbox/ui/ui_theme_c.h"

def main() -> int:
    src = HDR.read_text(encoding="utf-8")

    palette = {}
    for m in re.finditer(r"Rgba8\s+(\w+)\s*\{\s*0x([0-9A-Fa-f]{2}),\s*0x([0-9A-Fa-f]{2}),\s*0x([0-9A-Fa-f]{2})", src):
        name = m.group(1)
        palette[name] = tuple(int(m.group(i), 16) for i in (2, 3, 4))

    ints = {}
    for m in re.finditer(r"int\s+(\w+)\s*=\s*(\d+);", src):
        ints[m.group(1)] = int(m.group(2))

    # The C names, and which C++ token each mirrors.
    want = {
        "LD_THEME_BG": "bg",
        "LD_THEME_SURFACE": "surface",
        "LD_THEME_TEXT": "textPrimary",
        "LD_THEME_MUTED": "textMuted",
        "LD_THEME_ACCENT": "accent",
        "LD_THEME_ACCENT_SOFT": "accentSoft",
        "LD_THEME_SURFACE_ELEVATED": "surfaceElevated",
        "LD_THEME_FOCUS": "focusRing",
        "LD_THEME_DANGER": "danger",
        "LD_THEME_SUCCESS": "success",
        "LD_THEME_BORDER": "border",
    }
    lines = []
    for cname, token in want.items():
        if token not in palette:
            print(f"gen_theme_c: token '{token}' missing from ui_theme.h", file=sys.stderr)
            return 1
        r, g, b = palette[token]
        hexs = f"#{r:02X}{g:02X}{b:02X}"
        lines.append(
            f"static const float {cname}[4] = {{ {r/255:.4f}f, {g/255:.4f}f, {b/255:.4f}f, 1.0f }};  /* {hexs} */"
        )

    body = "\n".join(lines)
    old = OUT.read_text(encoding="utf-8") if OUT.exists() else ""
    new = re.sub(
        r"static const float LD_THEME_BG\[4\].*?LD_THEME_BORDER\[4\][^\n]*\n",
        body + "\n",
        old,
        flags=re.S,
    ) if old else None

    if not new:
        print("gen_theme_c: template ui_theme_c.h is missing", file=sys.stderr)
        return 1

    # Safe area / type scale constants.
    new = re.sub(r"#define LD_THEME_SAFE_X \d+", f"#define LD_THEME_SAFE_X {ints.get('safeX', 96)}", new)
    new = re.sub(r"#define LD_THEME_SAFE_Y \d+", f"#define LD_THEME_SAFE_Y {ints.get('safeY', 54)}", new)
    new = re.sub(r"#define LD_THEME_BODY_PX\s+\d+", f"#define LD_THEME_BODY_PX    {ints.get('bodyPx', 26)}", new)
    new = re.sub(r"#define LD_THEME_HINTBAR_PX \d+", f"#define LD_THEME_HINTBAR_PX {ints.get('hintBarPx', 22)}", new)

    if new != old:
        OUT.write_text(new, encoding="utf-8")
        print(f"gen_theme_c: updated {OUT.relative_to(ROOT)}")
    else:
        print("gen_theme_c: already in sync")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
