# Bundled UI assets and licenses

- `fonts/Cinzel-VF.ttf` — Cinzel variable font, Google Fonts `ofl/cinzel` at source revision `1179807583d55291a13604e30b6affd988d08bb4`, SIL Open Font License 1.1. License: `licenses/Cinzel-OFL.txt`.
- `fonts/SourceSans3-VF.ttf` — Source Sans 3 variable font, Google Fonts `ofl/sourcesans3` at source revision `1179807583d55291a13604e30b6affd988d08bb4`, SIL Open Font License 1.1. License: `licenses/SourceSans3-OFL.txt`.
- `icons/*.png` — Xbox Series controller prompts from Kenney, Input Prompts 1.5A, Xbox Series / Default. CC0 1.0; see `licenses/Kenney-CC0.txt`. Attribution is not required; asset set is pinned to source commit `68c6f1b4f08d23d966d8ba92eb058cb15cdd54f6` in `Maaack/Kenney-Input-Prompts`.
- `ui/boletaria_backdrop.jpg`, `ui/boletaria_frosted.jpg`, `ui/wordmark_gold.png` — Pre-baked 1080p Nexus Obsidian Liquid Glass backdrop, 26px Gaussian-frosted refraction plate, and antique-gold title wordmark derived from `previews/gate2/{background.jpg,wordmark.png}` and loaded via `CreateFile2FromAppW` WIC memory streams after Frame 1 presents.

Preview renderer (`previews/gate2/render_previews.py`) loads these exact bundled font files, controller icons, and Liquid Glass plates. The rendered screens are static design previews, not captures from Xbox hardware.
