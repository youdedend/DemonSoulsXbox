<div align="center">

# Demon's Souls — Xbox Series X|S Port

**Native Static Recompilation of *Demon's Souls* (PS3) for Xbox Series X|S Developer Mode (UWP / Direct3D 12)**

[![Platform](https://img.shields.io/badge/Platform-Xbox%20Series%20X%7CS%20Dev%20Mode-107C10?style=for-the-badge&logo=xbox&logoColor=white)](#installation-xbox-series-xs-dev-mode)
[![Renderer](https://img.shields.io/badge/Renderer-Direct3D%2012-0078D4?style=for-the-badge&logo=windows&logoColor=white)](#architecture--highlights)
[![Audio](https://img.shields.io/badge/Audio-XAudio2%202.9-5C2D91?style=for-the-badge)](#architecture--highlights)
[![Release](https://img.shields.io/github/v/release/youdedend/DemonSoulsXbox?include_prereleases&label=Rolling%20Build&style=for-the-badge&color=orange)](https://github.com/youdedend/DemonSoulsXbox/releases/tag/xbox-rolling)

<br/>

<img src="docs/media/boletaria_xbox_series_s.png" alt="Demon's Souls running natively on Xbox Series S Dev Mode in Boletarian Palace 1-1" width="900"/>

*Captured directly on **Xbox Series S (Dev Mode)** — Boletarian Palace 1-1 running natively via Direct3D 12 & XAudio2.*

</div>

---

## Overview

**DemonSoulsXbox** is an experimental **Xbox Series X|S UWP** port of *Demon's Souls* (PlayStation 3), built on top of static PPU/SPU recompilation and the `ps3recomp` HLE runtime. Rather than running a traditional dynamic emulator, the original PS3 PowerPC (PPU) and Cell SPU binaries are statically recompiled to native x86-64 code and paired with a custom **Direct3D 12** RSX backend and **XAudio2 2.9** audio engine tailored for Xbox Dev Mode's AppContainer sandbox.

> [!IMPORTANT]
> **No copyrighted game files are included in this repository or its releases.**
> You must supply your own legal dump of *Demon's Souls* (PS3, `BLUS30443`).

---

## Architecture & Highlights

| Subsystem | Implementation & Status |
|---|---|
| **Graphics (RSX → D3D12)** | Native Direct3D 12 backend (`rsx_d3d12_backend`), NV40 vertex/fragment shader decompilation to HLSL/DXBC, asynchronous PSO compilation (`DES_ASYNC_PSO`), **multi-core pipelined Render Thread (`DES_RENDER_THREAD`)**, 2048px PCF shadows, anisotropic filtering (up to 16×), **internal resolution scaling (`720p` / `1080p` / `1440p` / `4K`)**, GPU vertex-cache arena (`DES_VCACHE`), per-bank SRV descriptor deduplication, and VP constant-bank generation reuse. |
| **HD Texture Packs** | Built-in **DDS Texture Replacement (`DES_TEXPACK`)** supporting `BC1`/`BC2`/`BC3`/`BC7` (DX10) & `RGBA8`/`BGRA8` packs from `LocalState\textures\<hash16>.dds` with configurable VRAM budget (`DES_TEXPACK_MB`, default `1024 MB`), optional `DES_TEXDUMP=1` dumper, and zero overhead when the folder is empty. |
| **Audio (CellAudio → XAudio2)** | Native XAudio2 2.9 backend + `SPU_FAST_AUDIO_FLOAT` / MXCSR fast-path for `synth2` SPU audio mixing — real-time 187.5 blocks/s with zero underruns and zero looping artifacts. |
| **Frame Pacing** | Original **30 FPS** pacing or experimental adaptive **60 FPS** (`DES_60FPS=1`) with guest-flip-driven timestep smoothing (`1.00×` real-time speed). |
| **Xbox Launcher UI** | Built-in controller-driven UWP shell with automatic USB / `LocalState` game discovery, live `des.ini` settings editor (10 rows including Resolution & HD Texture Packs), and optional FPS / performance HUD. |
| **Memory Footprint** | Runs comfortably within Xbox Series S Dev Mode's **5 GiB** Game Mode budget (~2.4 GiB peak commit). |

### Active Roadmap
- **SPU / PPU Speedups:** Profiling and accelerating `SpursTaskCommandDispatcher` and `HighGraphics` on Zen 2 (`x86-64-v3`) to push dense areas (6,500+ draws/frame) to higher sustained frame rates.
- **Brightness / Gamma Pass:** Dedicated post-process display pass for `DES_GAMMA`.

---

## Installation (Xbox Series X|S Dev Mode)

### 1. Download the Latest Rolling Build
Grab the latest CI-built package and signing certificate from the [Rolling Xbox Pre-release](https://github.com/youdedend/DemonSoulsXbox/releases/tag/xbox-rolling):
- [`DemonSoulsXbox.msix`](https://github.com/youdedend/DemonSoulsXbox/releases/download/xbox-rolling/DemonSoulsXbox.msix)
- [`DemonSoulsXbox.cer`](https://github.com/youdedend/DemonSoulsXbox/releases/download/xbox-rolling/DemonSoulsXbox.cer)

### 2. Install via Xbox Device Portal
1. Switch your Xbox Series X|S to **Developer Mode** and open **Xbox Device Portal** in your browser.
2. Under **My games & apps**, click **Add**, select `DemonSoulsXbox.msix`, and attach `DemonSoulsXbox.cer` if prompted.
3. **CRITICAL:** Once installed, open the app's **View details** menu on Xbox Dev Home and change **App Type** from `App` to **`Game`**, then restart Dev Home if prompted.
   > Running in `App` mode severely restricts CPU cores and RAM and will cause crashes or poor performance.

### 3. Provide Your Legal Game Files
Copy your decrypted *Demon's Souls* (`BLUS30443`) dump (`PS3_GAME/USRDIR/...`) to either:
- An external **USB drive** (NTFS formatted with proper Xbox read permissions), **or**
- The app's `LocalState` folder via **Device Portal → File Explorer → LocalAppData → DemonSoulsXbox → LocalState**.

*(Optional)* To use an **HD Texture Pack**, place `<16-hex-hash>.dds` files (`BC1`/`BC2`/`BC3`/`BC7`/`RGBA8`) inside `LocalState\textures\` and ensure **HD Texture Packs** is enabled in **Options → Game Settings**.

Launch **Demon's Souls** from Dev Home, select your game folder in the built-in launcher, and play.

---

## Configuration (`des.ini`)

Settings can be configured directly from the in-app **Options → Game Settings** menu, or manually in `LocalState\des.ini` (`KEY=VALUE`, one per line):

| Key | Values | Default | Description |
|---|---|---|---|
| `DES_60FPS` | `0` / `1` | `0` | `0` = Original 30 FPS pacing, `1` = Experimental adaptive 60 FPS. |
| `DES_RES` | `auto`, `720p`, `1080p`, `1440p`, `4k` | `auto` | Internal D3D12 render-target resolution (`1.0×` / `1.5×` / `2.0×` / `3.0×`). |
| `TEX_DEPTH` | `1` / `0` | `1` | `1` = 2048px PCF shadow map, `0` = Shadows off (faster). |
| `DES_VSYNC` | `1` / `0` | `1` | Wait for display VSync before presenting. |
| `DES_ANISO` | `auto`, `1`, `4`, `8`, `16` | `auto` | Anisotropic texture filtering quality. |
| `DES_HUD` | `0` / `1` / `2` | `2` | `0` = Off, `1` = FPS Only, `2` = Full Debug HUD. |
| `PS3_NO_SAIL` | `1` / `0` | `1` | `1` = Skip FMV cutscenes, `0` = Enable cutscenes. |
| `DES_TEXPACK` | `1` / `0` | `1` | Enable custom DDS HD texture packs from `LocalState\textures\`. |
| `DES_TEXPACK_MB` | `512`, `1024`, `1536`, `2048` | `1024` | VRAM budget cap for HD texture packs (keep ≤ 1024 MB on Series S). |
| `DES_RENDER_THREAD` | `1` / `0` | `1` | Run D3D12 `render_frame` on a dedicated second CPU core. |

---

## Troubleshooting & Logs

Every launch writes two diagnostic logs to the package's `LocalState` directory (accessible via Xbox Device Portal → File Explorer):
- `ds_boot.log` — Startup sequence, HDMI display mode, D3D12/XAudio2 initialization, memory telemetry, and loaded `des.ini` keys.
- `ds_runtime.log` — Per-window FPS/CPU breakdown (`[GUEST-PROF]`, `[VCACHE]`, `[HUDDIAG]`, `[DES60]`, `[audio-rate]`).

If you encounter a bug or performance regression, please attach both `ds_boot.log` and `ds_runtime.log` when reporting an issue.

---

## Credits & Legal

- Upstream recompilation & `ps3recomp` foundation: [**timboat/demons-souls-recomp**](https://github.com/timboat/demons-souls-recomp)
- *Demon's Souls* is a trademark of Sony Interactive Entertainment / FromSoftware. This project is an independent, non-commercial technical research & preservation effort and is not affiliated with or endorsed by Sony Interactive Entertainment, FromSoftware, Atlus, or Microsoft.