# UI design — Demon's Souls Recomp (Xbox)

The 10-foot design contract for the Xbox Series X|S shell. Colours, sizes and
spacing live in **one** place, `xbox/ui/ui_theme.h` (`xbox::ui::ThemeTokens`).
No draw code carries a raw colour literal. `xbox/ui/tests/test_theme_contrast.cpp`
enforces the palette, contrast, type-scale and safe-margin numbers below, and
`xbox/ci_check.py` runs it on every push.

The palette is the owner's brief: **`#0E1014` background, `#D4A44A` accent,
`#F2EFE9` primary text, `#B4B0A8` secondary text**, with a subtle fog and vignette
behind everything. The playbook's `references/xbox-console-ui-design.md` lists a
different preset (`#101318`, `#7DA9CF`). The owner's palette governs this port.

## Surfaces

| Token | Hex | Use |
|---|---|---|
| `bg` | `#0E1014` | Fog-dark backdrop; full-bleed, with a radial fog and edge vignette |
| `surface` | `#171A20` | Status card, panels, hint bar |
| `surfaceElevated` | `#1E2229` | Focused tile fill |
| `accentSoft` | `#3A3020` | Gold wash behind the focused row |
| `border` | `#3A404A` | Hairlines, 1 px. Decorative only (1.82:1 on `bg`) |

## Text and state colours

Every pair below is at least WCAG AA (4.5:1) for body text.

| Token | Hex | Measured contrast |
|---|---|---|
| `textPrimary` | `#F2EFE9` | 16.59:1 on `bg`, 15.19:1 on `surface`, 13.90:1 on `surfaceElevated` |
| `textMuted` | `#B4B0A8` | 8.81:1 on `bg`, 8.06:1 on `surface`, 7.38:1 on `surfaceElevated` |
| `accent` | `#D4A44A` | 8.35:1 on `bg`, 7.64:1 on `surface` |
| `focusRing` | `#D4A44A` | 8.35:1 on `bg` |
| `danger` (CRIMSON state) | `#E8705F` | 5.74:1 on `surface` |
| `success` (READY state) | `#7FBF7A` | 8.00:1 on `surface` |
| `bg` on `accent` (primary button) | `#0E1014` on `#D4A44A` | 8.35:1 |
| `textPrimary` on `accentSoft` | `#F2EFE9` on `#3A3020` | 11.27:1 |

The contrast numbers are checked by the test, not only stated here.

## Scale (px at 1080p, multiplied by `ScaleFor(outputHeight)`)

| Role | Size |
|---|---|
| Body | 26 (floor 26) |
| Section heading | 32 (floor 28) |
| Hero title | 56 (floor 48) |
| Bottom hint bar | 22 (floor 20) |

Never ship 13 px desktop type on a TV. `ScaleFor` scales from the real HDMI
output height, so a 4K panel gets proportionally larger type.

## Layout

**5% TV safe area**: `safeX = 96 px`, `safeY = 54 px` at 1080p, scaled for 4K.
Every interactive or readable element stays inside it.

Top bar: `DEMON'S SOULS — XBOX EDITION`, a hardware pill (`Xbox Series S` or
`Xbox Series X` • `D3D12`), and four tabs: `1. Home`, `2. Install Guide`,
`3. File Scanner`, `4. System & Logs`. The bottom hint bar is always visible:

`[LB/RB] Switch Tab   [D-Pad] Navigate / Scroll   [A] Select   [X] Rescan USB   [B] Back`

Home stays uncluttered: one status card and four quick-nav cards. The complete
setup guide lives in the Install Guide tab (five chapters in a left column, a
scrollable panel on the right).

## Controls

- **LB / RB** switch tabs. The keyboard fallback is PageUp / PageDown.
- **D-Pad or left stick** move focus and scroll. Held input repeats after 400 ms,
  then every 120 ms. The stick counts as a D-Pad direction past 0.6.
- **A** selects, launches, or expands.
- **X** rescans USB and local storage live. No restart is needed.
- **B** returns to Home.

The focus ring is an animated gold outline. It eases over `focusMs` (160 ms) on
the Home cards and the guide chapter list. The guide's right panel scrolls with
no ring.

## States

Home shows one of three states, decided by the EBOOT scan (`xbox/ui/ui_model.h`):

- **READY** (green): a valid `EBOOT.elf` (magic `7F 45 4C 46`). Shows the path,
  the Title ID from `PARAM.SFO` when present, and `[A] Launch Demon's Souls`,
  focused by default.
- **ENCRYPTED** (amber): an encrypted SELF (magic `53 43 45 00`, "SCE") is found
  and no ELF exists. Shows the exact path, a two-line summary (decrypt to
  `EBOOT.elf`), and `[A] Open Step-by-Step Setup Guide`.
- **NOT FOUND** (crimson): no image in the scanned roots (`E:\`, `D:\`,
  `LocalState`, and the others listed in the File Scanner). Shows the same two
  actions, plus `[X] Rescan USB`.

Every error gives a plain description and the exact recovery step, never a bare
HRESULT. An `Access Denied (GetLastError=5)` root names the ACL fix. Nothing in
the setup UI exits the process, and nothing is shown in a system popup: the
Windows message dialog is not used.

## Anti-slop rules honoured

No default ImGui chrome (the overlay draws with Direct2D and DirectWrite onto the
D3D12 swap chain). No nested cards, no gradient text, no glow halos, no
emoji-as-icons, and no raw hex in draw calls.

## Controller stick deadzone

The game sticks use a scaled radial deadzone with directional rescale in
`libs/input/cellPad.c` (`pad_xinput_stick`), the same technique as DirectXTK12's
`DEAD_ZONE_CIRCULAR`. It is deliberately not applied to the setup UI's
navigation, and it is never stacked on Demon's Souls' own 0.37 radial curve
(`func_001C3000`). Stacking them makes the knight walk instead of jog
(demons-souls-recomp #42, #43).
