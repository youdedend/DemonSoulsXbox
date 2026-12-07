# Gate 2 UI previews

Static 1920×1080 design previews for the Gate 2 screens. These are layout mockups, **not Xbox runtime captures**; values and paths are illustrative. The supplied wallpaper and wordmark remain the art sources.

The renderer uses the same bundled Cinzel and Source Sans 3 variable fonts and Kenney CC0 Xbox Series prompt PNGs as the Xbox overlay. Asset provenance and license texts are in `xbox/Assets/ASSET_PROVENANCE.md`.

Regenerate all screens and the contact sheet from the repository root with:

```bash
python3 previews/gate2/render_previews.py
```

Copy the supplied `background.jpg` and `wordmark.png` files stay with the script as design-preview inputs. This script requires Pillow. It emits five 1920×1080 PNGs and a non-overlapping five-screen `contact-sheet.png`.

- [Home](home-1920x1080.png)
- [Install Guide — Chapter 5 controller map](install-guide-1920x1080.png)
- [USB browser / scanner](usb-browser-1920x1080.png)
- [Options / Settings](options-settings-1920x1080.png)
- [Debug / System & Logs](debug-system-logs-1920x1080.png)
- [Contact sheet](contact-sheet.png)
