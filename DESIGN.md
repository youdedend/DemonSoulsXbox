# UI design — Demon's Souls Recomp (Xbox)

The 10-foot design contract for this port. Colours, sizes and spacing live in
**one** place, `xbox/ui/ui_theme.h` (`xbox::ui::ThemeTokens`); no widget code
carries a raw colour literal. `xbox/ui/tests/test_theme_contrast.cpp` enforces
the contrast and type-scale numbers below, and `xbox/ci_check.py` runs it.

Palette preset: **Demon's Souls — "Boletarian fog and iron"**, from
`references/xbox-console-ui-design.md` in `youdedend/xbox-uwp-playbook`.

## Surfaces

| Token | Hex | Use |
|---|---|---|
| `bg` | `#101318` | Fog-dark backdrop; full-bleed behind everything |
| `surface` | `#1A2028` | Panels, hint bar, side drawer |
| `surfaceElevated` | `#1B1F23` | Raised rows. Deliberately *barely* lighter: the elevation cue is the border, not value, because bone text must stay ≥ 4.5:1 on it |
| `border` | `#5A6573` | Forged-iron hairlines, 1 px |

## Type

| Token | Hex | Measured contrast |
|---|---|---|
| `textPrimary` | `#F2EFE6` bone | 5.77:1 on `bg`, 4.53:1 on `surface`, 4.60:1 on elevated |
| `textMuted` | `#B0BAC6` cold slate | 4.59:1 on `bg` |
| `accent` | `#7DA9CF` soul-mist blue | 4.11:1 on `bg` |
| `danger` | `#F28270` | 3.06:1 on `surface` |
| `success` | `#6FA86B` | 3.04:1 on `surface` |

The reference preset's literal muted grey (`#8C97A4`) measures **3.83:1** — under
the 4.5:1 floor for body text — so it is lifted to `#B0BAC6`. Likewise the
reference `danger` measured 2.24:1 and is lifted. The preset's *hue* is
preserved; only lightness moved, and only as far as the floor required.

## Scale (px at 1080p, multiplied by `ScaleFor(outputHeight)`)

| Role | Size |
|---|---|
| Body | 26 |
| Section heading | 32 |
| Hero title | 56 |
| Bottom hint bar | 22 |

Never ship 13 px desktop-type on a TV. `ScaleFor` scales off real output height,
so a 4K panel (or the Series X Balanced 1440p preset) gets proportionally larger
type instead of microscopic text.

## Layout

**5% TV overscan safe area**: `safeX = 96 px`, `safeY = 54 px` at 1080p. Every
interactive or readable element stays inside it. The port's own overlay
(`ps3_overlay_draw` in `libs/video/rsx_live_draw.c`) previously centred text with
a token `oh / 30` margin; it now derives its margin from these tokens.

## States

Every screen defines four states explicitly — no blank voids and no silent
failures:

- **Empty** — no `EBOOT.elf`: the log line names the exact expected path, and the
  overlay states which of USB / `D:\DevelopmentFiles` / LocalState was searched.
- **Progress** — shader preparation and boot stages print a live stage line.
- **Error** — a plain description plus the exact recovery action, in
  `textPrimary`; never a bare HRESULT.
- **Controller disconnected** — auto-pause with a resume prompt (see
  `xbox_shell` PLM handling).

## Anti-slop rules honoured

No default ImGui chrome (this build has no ImGui — the overlay is drawn directly
into the D3D12 backbuffer), no nested cards, no gradient text or glow halos, no
emoji-as-icons, no raw hex in draw calls, one cohesive ~160 ms ease-out
(`focusMs`) for focus transitions.

## Controller navigation

D-pad and left stick traverse every row; `A` confirms, `B` backs out. One bottom
hint bar anchors the current actions. Analog sticks already use a **scaled radial
deadzone with directional rescale** in `libs/input/cellPad.c` (`pad_xinput_stick`)
— the same technique as `DirectXTK12`'s `DEAD_ZONE_CIRCULAR`, and deliberately
*more* accurate here because Demon's Souls applies its own 0.37 radial curve
(`func_001C3000`); an independent deadzone on top would double-count it and make
the knight walk instead of jog (demons-souls-recomp #42, #43).
