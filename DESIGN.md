# UI Design — Demon's Souls Recomp (Xbox Series X|S)

The **Nexus Obsidian Liquid Glass** 10-foot design contract for the Xbox Series X|S shell, In-Game Mod Menu (`SELECT + L3`), and In-Game Telemetry HUD / Quick Menu (`L3 + R3`).

Colours, optical glass materials, sizes, and TV safe-area spacing live in **one** source of truth: `xbox/ui/ui_theme.h` (`xbox::ui::ThemeTokens`), mirrored automatically for C modules in `xbox/ui/ui_theme_c.h` via `xbox/ui/gen_theme_c.py`. `xbox/ui/tests/test_theme_contrast.cpp` enforces the palette, WCAG AA contrast floor, 10-foot type scale, and 5% safe margins on every CI run.

## Nexus Obsidian Liquid Glass Material System

Every surface is built from five physical layers:
1. **Atmospheric Key-Art Backdrop (`#0E1014` + `Assets\ui\boletaria_backdrop.jpg`):** Full-bleed Boletaria Palace vista darkened for legibility, layered with slow-drifting golden Nexus mist and an edge vignette.
2. **Optical Frosted Refraction (`Assets\ui\boletaria_frosted.jpg`):** Each glass slab clips the matched screen-space region of a pre-computed 26px Gaussian-frosted plate (`PushLayer` rounded geometry) for true optical refraction at near-zero GPU cost on `SraKmd_arden`.
3. **Smoked Obsidian Glass Body (`surface` `#171A20` / `surfaceElevated` `#1E2229` at 72–84% opacity):** Preserves ≥ 7:1 WCAG AA text legibility across bright and dark backdrop regions.
4. **Upper-Third Specular Curvature Sheen (`glassSheen`):** Soft vertical ivory wash across the upper glass curvature.
5. **Dual-Tone Specular Rim (`glassRimTop` + `border` / `accent`):** Luminous top ivory/gold crest paired with crisp lateral refraction borders and an ambient contact shadow (`glassShadow`).

## Verified Base Palette & Contrast Floor

| Token | Hex | Role & Measured Contrast |
|---|---|---|
| `bg` | `#0E1014` | Fog-dark obsidian backdrop |
| `surface` | `#171A20` | Smoked Liquid Glass slab tint |
| `surfaceElevated` | `#1E2229` | Floating nav capsules, pills, and elevated rows |
| `accentSoft` | `#3A3020` | Translucent antique-gold glass wash behind focused rows |
| `border` | `#3A404A` | Outer glass edge hairline |
| `textPrimary` | `#F2EFE9` | Warm bone headings & values (`16.59:1` on `bg`, `15.19:1` on `surface`) |
| `textMuted` | `#B4B0A8` | Secondary labels & hints (`8.81:1` on `bg`, `8.06:1` on `surface`) |
| `accent` / `focusRing` | `#D4A44A` | Antique Boletaria gold (`8.35:1` on `bg`, `7.64:1` on `surface`) |
| `success` | `#7FBF7A` | `READY TO PLAY` & `VALID ELF` (`8.00:1` on `surface`) |
| `danger` | `#E8705F` | `GAME FOLDER REQUIRED` & ACL errors (`5.74:1` on `surface`) |

## 10-Foot Scale & 5% TV Safe Area

Authored on a `1920×1080` canvas and scaled uniformly from true HDMI output height (`ScaleFor(outputHeight)`):
- **5% TV Overscan Safe Area:** `safeX = 96 px`, `safeY = 54 px` at 1080p.
- **Type Scale:** Hero `56 px`, Section Heading `32 px`, Body `26 px`, Floating Prompt Dock `22 px`.
- **Bundled Typography:** `Cinzel-VF.ttf` (headings, titles, capsules) and `SourceSans3-VF.ttf` (body, settings, inspector), loaded strictly from in-memory `CreateFile2FromAppW` streams (`Landmine #56`).

## Hyper-Focused 3-Tab Information Architecture

All redundant tabs, hidden sub-pages, and dead/unwired settings have been eliminated:

1. **`Play`:**
   - Hero Liquid Glass launch slab with antique-gold *Demon's Souls* wordmark, status badge (`READY TO PLAY` / `DECRYPTION REQUIRED` / `GAME FOLDER REQUIRED`), ELF magic verification, and 3 streamlined actions (`Launch`, `Browse USB & Change Game Folder`, `Graphics & Controls`).
   - Right-hand live **Storage Discovery** card (`[X]` Rescan) and **Active Engine Profile** summary card.
   - **Inline USB Folder Browser Modal (`[Y]` or `View` from anywhere):** Floats directly over the current view to pick any folder on `E:\`, `D:\`, `D:\DevelopmentFiles`, or `LocalState`.

2. **`Settings` (Zero-Bloat Unified Hub — 22 Live-Wired Options, 0 Dead Rows):**
   - Left **Category Rail**, Center **Options List** (`< Value >`), and Right **Live Inspector** (explaining every setting plus HDMI output and save path).
   - **Graphics & Performance (7 live `des.ini` options):** `Internal Resolution` (`Auto` / `720p` / `1080p` / `1440p` / `4K`), `Frame Rate Target` (`30 FPS` / `60 FPS`), `Vertical Sync`, `Shadow Quality` (`2048px PCF`), `Anisotropic Filtering` (`Auto`..`16x`), `Multi-Core Render Thread` (`DES_RENDER_THREAD`), `ZPASS Occlusion Culling` (`DES_OCCLUSION`).
   - **Enhancements & Mods (5 live `des.ini` options):** `HD Texture Packs`, `Texture Pack VRAM Cap` (`512`..`2048 MB`), `Intro & FMV Cutscenes`, `Performance Telemetry HUD` (`OFF` / `FPS Pill Only` / `Full Telemetry`), `In-Game Mod Menu` (`SELECT + L3`).
   - **Controller & Audio (6 live `settings.ini` options):** `Stick Deadzone`, `Camera Sensitivity`, `Invert Camera Y-Axis`, `Invert Camera X-Axis`, `Vibration & Rumble`, `Mute Game Audio`.
   - **Storage & Startup (4 live options):** `Game Folder`, `Reset Saved Folder`, `Direct Boot into Game`, `Safe Mode on Next Launch`.
   - *Removed dead/useless rows:* Unwired `Performance Preset`, unimplemented `DES_GAMMA`, and 7 non-interactive read-only filler rows.

3. **`System & Guide`:**
   - Combines **Diagnostics & Logs** (Console tier, `SraKmd_arden` adapter, HDMI mode, 5,120 MiB RAM budget, Verbose Logging, Safe Mode toggle, Log Export, Hardware Dry-Run, and live `ds_boot.log` stream) with the **5-Chapter Install & DualShock 3 → Xbox Series X|S Controller Guide** in one clean left-rail layout.

## In-Game Liquid Glass Overlays

- **In-Game Mod Menu (`SELECT + L3`, `project/ds_modmenu_ui.*`):** Rendered onto a rounded smoked-obsidian Liquid Glass slab (`524 px` wide, `16 px` corner radius) with an upper specular wash, antique-gold header divider, and gold-rimmed focus capsules.
- **In-Game Telemetry HUD & Quick Menu (`L3 + R3`, `ps3recomp/libs/video/rsx_hud.c`):** Cohesive top-left Liquid Glass telemetry card (or compact FPS pill when `DES_HUD=1`) with an antique-gold spine and top specular crest. Holding `L3 + R3` opens a dedicated floating Liquid Glass Quick Menu card even when `DES_HUD=0`.
