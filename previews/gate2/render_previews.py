"""Regenerate five static 1920x1080 Nexus Obsidian Liquid Glass previews and contact sheet.
Uses the exact bundled fonts, CC0 Xbox Series controller icons, Boletaria backdrop,
and optical frosted refraction plates packaged inside xbox/Assets/.
"""
from PIL import Image, ImageDraw, ImageFont
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OUT = Path(__file__).resolve().parent
ASSETS = ROOT / "xbox" / "Assets"

BACKDROP = Image.open(ASSETS / "ui" / "boletaria_backdrop.jpg").convert("RGBA")
FROSTED = Image.open(ASSETS / "ui" / "boletaria_frosted.jpg").convert("RGBA")
WORDMARK = Image.open(ASSETS / "ui" / "wordmark_gold.png").convert("RGBA")

DISPLAY = ASSETS / "fonts" / "Cinzel-VF.ttf"
BODY = ASSETS / "fonts" / "SourceSans3-VF.ttf"
MONO = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"
ICONS = {
    n: Image.open(ASSETS / "icons" / f"xbox_{n}.png").convert("RGBA")
    for n in ("a", "b", "x", "y", "lb", "rb", "dpad", "view", "menu")
}

C = {
    "bg": (14, 16, 20),
    "surface": (23, 26, 32),
    "elev": (30, 34, 41),
    "border": (58, 64, 74),
    "gold": (212, 164, 74),
    "goldsoft": (58, 48, 32),
    "primary": (242, 239, 233),
    "muted": (180, 176, 168),
    "green": (127, 191, 122),
    "red": (232, 112, 95),
}


def font(sz, bold=False, mono=False, display=False):
    f = ImageFont.truetype(MONO if mono else str(DISPLAY if display else BODY), sz)
    if not mono:
        f.set_variation_by_axes([700 if bold else 400])
    return f


def make_canvas():
    im = Image.new("RGBA", (1920, 1080), C["bg"] + (255,))
    art = BACKDROP.copy()
    art.putalpha(188)
    im = Image.alpha_composite(im, art)
    shade = Image.new("RGBA", (1920, 1080), (14, 16, 20, 88))
    im = Image.alpha_composite(im, shade)
    # Soft vignette & warm golden Nexus haze upper-right
    ov = Image.new("RGBA", (1920, 1080), (0, 0, 0, 0))
    od = ImageDraw.Draw(ov)
    od.ellipse((860, -80, 1960, 740), fill=(212, 164, 74, 24))
    im = Image.alpha_composite(im, ov)
    return im


def glass_slab(im, box, r=22, tint_alpha=194, elevated=False, gold_rim=False):
    l, t, rr, b = [int(v) for v in box]
    w, h = rr - l, b - t
    if w <= 0 or h <= 0:
        return

    # 1. Ambient drop shadow
    sh = Image.new("RGBA", (1920, 1080), (0, 0, 0, 0))
    sd = ImageDraw.Draw(sh)
    sd.rounded_rectangle((l + 2, t + 8, rr + 2, b + 12), radius=r + 2, fill=(4, 6, 9, 115))
    im.alpha_composite(sh)

    # 2. Clipped optical frosted refraction plate
    mask = Image.new("L", (w, h), 0)
    md = ImageDraw.Draw(mask)
    md.rounded_rectangle((0, 0, w - 1, h - 1), radius=r, fill=255)
    frost_crop = FROSTED.crop((l, t, rr, b)).copy()
    im.paste(frost_crop, (l, t), mask)

    # 3. Smoked obsidian glass tint + smooth vertical gradient sheen + top ivory crest
    layer = Image.new("RGBA", (1920, 1080), (0, 0, 0, 0))
    ld = ImageDraw.Draw(layer)
    base_rgb = C["elev"] if elevated else C["surface"]
    ld.rounded_rectangle((l, t, rr, b), radius=r, fill=base_rgb + (tint_alpha,))

    # Smooth vertical gradient sheen clipped by the rounded slab mask (matches D2D LinearGradientBrush)
    sheen_h = min(170, int(h * 0.52))
    if sheen_h > 10:
        grad = Image.new("RGBA", (w, h), (0, 0, 0, 0))
        gd = ImageDraw.Draw(grad)
        for yy in range(sheen_h):
            alpha = int(23 * ((1.0 - yy / float(sheen_h)) ** 1.6))
            if alpha > 0:
                gd.line((0, yy, w - 1, yy), fill=(255, 250, 240, alpha))
        clipped_sheen = Image.new("RGBA", (w, h), (0, 0, 0, 0))
        clipped_sheen.paste(grad, (0, 0), mask)
        layer.alpha_composite(clipped_sheen, (l, t))

    # Rim & top specular highlight
    rim_col = C["gold"] + (215,) if gold_rim else (140, 154, 174, 96)
    ld.rounded_rectangle((l, t, rr, b), radius=r, outline=rim_col, width=2 if gold_rim else 1)
    inset = max(int(r * 0.85), 14)
    if rr - l > inset * 2:
        crest = C["gold"] + (175,) if gold_rim else (255, 250, 238, 86)
        ld.line((l + inset, t + 1, rr - inset, t + 1), fill=crest, width=2)

    im.alpha_composite(layer)


def glass_row(im, box, r=14, focused=False, primary_cta=False):
    l, t, rr, b = [int(v) for v in box]
    layer = Image.new("RGBA", (1920, 1080), (0, 0, 0, 0))
    ld = ImageDraw.Draw(layer)
    if primary_cta and focused:
        ld.rounded_rectangle((l, t + 3, rr, b + 5), radius=r, fill=(4, 6, 9, 115))
        ld.rounded_rectangle((l, t, rr, b), radius=r, fill=C["gold"] + (245,))
        ld.line((l + r, t + 2, rr - r, t + 2), fill=(255, 253, 245, 130), width=2)
    elif focused:
        ld.rounded_rectangle((l, t, rr, b), radius=r, fill=C["goldsoft"] + (205,), outline=C["gold"] + (245,), width=2)
        ld.line((l + r, t + 2, rr - r, t + 2), fill=(255, 250, 238, 72), width=1)
    else:
        ld.rounded_rectangle((l, t, rr, b), radius=r, fill=C["elev"] + (120,), outline=C["border"] + (115,), width=1)
    im.alpha_composite(layer)


def icon(im, name, x, y, size=36):
    sprite = ICONS[name].resize((size, size), Image.Resampling.LANCZOS)
    im.alpha_composite(sprite, (int(x), int(y)))


def text(d, xy, s, sz=24, color=C["primary"], bold=False, mono=False, display=False, right_x=None, center_w=None):
    f = font(sz, bold, mono, display)
    bbox = d.textbbox((0, 0), s, font=f)
    tw = bbox[2] - bbox[0]
    x, y = xy
    if right_x is not None:
        x = right_x - tw
    elif center_w is not None:
        x = x + (center_w - tw) / 2
    d.text((x, y), s, font=f, fill=color)


def header_and_footer(im, active_tab, prompts, modal_active=False):
    d = ImageDraw.Draw(im)
    text(d, (96, 58), "DEMON'S SOULS", 28, C["primary"], True, display=True)
    text(d, (96, 92), "Xbox Series X|S Recompilation", 18, C["muted"])

    # Center floating Liquid Glass navigation capsule (3 tabs)
    nav = (548, 54, 1372, 122)
    glass_slab(im, nav, r=34, tint_alpha=184, elevated=True)
    icon(im, "lb", nav[0] + 18, nav[1] + 16, 36)
    icon(im, "rb", nav[2] - 54, nav[1] + 16, 36)

    tabs = ["Play", "Settings", "System & Guide"]
    d = ImageDraw.Draw(im)
    for i, label in enumerate(tabs):
        lx = nav[0] + 66 + i * 234
        pill = (lx, nav[1] + 8, lx + 228, nav[3] - 8)
        is_act = (not modal_active) and (i == active_tab)
        if is_act:
            glass_row(im, pill, r=26, focused=True)
            d = ImageDraw.Draw(im)
        text(d, (lx, pill[1] + 11), label, 21, C["primary"] if is_act else C["muted"], is_act, display=True, center_w=228)

    # Right hardware capsule
    hw = (1464, 60, 1824, 116)
    glass_slab(im, hw, r=28, tint_alpha=184, elevated=True)
    d = ImageDraw.Draw(im)
    text(d, (hw[0], hw[1] + 15), "Xbox Series X  •  D3D12", 20, C["primary"], True, center_w=hw[2] - hw[0])

    # Bottom floating Liquid Glass controller dock
    dock = (96, 962, 1824, 1026)
    glass_slab(im, dock, r=32, tint_alpha=200, elevated=True)
    d = ImageDraw.Draw(im)
    x = dock[0] + 34
    y = dock[1] + 14
    for glyph, label in prompts:
        icon(im, glyph, x, y, 36)
        x += 44
        if glyph == "lb":
            icon(im, "rb", x - 4, y, 36)
            x += 40
        d = ImageDraw.Draw(im)
        text(d, (x, y + 6), label, 20, C["primary"], True)
        tw = d.textbbox((0, 0), label, font=font(20, True))[2]
        x += tw + 36


def save_rgb(im, name):
    im.convert("RGB").save(OUT / name, format="PNG", optimize=True)


# --------------------------------------------------------- 1. Play Deck (home-1920x1080.png)
im = make_canvas()
header_and_footer(im, 0, [("lb", "Switch Tab"), ("dpad", "Actions"), ("a", "Launch"), ("y", "Browse USB"), ("x", "Rescan Drives"), ("menu", "Settings")])

glass_slab(im, (96, 152, 1144, 936), r=22, tint_alpha=184, gold_rim=True)
wm = WORDMARK.copy()
wm.thumbnail((420, 152), Image.Resampling.LANCZOS)
im.alpha_composite(wm, (144, 188))

# Status pill
layer = Image.new("RGBA", (1920, 1080), (0, 0, 0, 0))
ld = ImageDraw.Draw(layer)
ld.rounded_rectangle((144, 368, 520, 414), radius=23, fill=C["elev"] + (228,), outline=C["green"] + (242,), width=2)
ld.ellipse((162, 383, 178, 399), fill=C["green"] + (255,))
im.alpha_composite(layer)

d = ImageDraw.Draw(im)
text(d, (190, 378), "READY TO PLAY", 21, C["green"], True, display=True)
text(d, (144, 436), "Verified PS3 PPC64 ELF  •  7F 45 4C 46", 25, C["green"], True)
text(d, (144, 480), r"Path      E:\DemonSouls\PS3_GAME\USRDIR\EBOOT.elf", 21, C["primary"], mono=True)
text(d, (144, 522), "Edition   BLUS30443", 24, C["primary"])

glass_row(im, (144, 628, 764, 696), r=16, focused=True, primary_cta=True)
cta_badge = Image.new("RGBA", (1920, 1080), (0, 0, 0, 0))
cbd = ImageDraw.Draw(cta_badge)
cbd.ellipse((168, 643, 206, 681), fill=C["bg"] + (235,))
text(cbd, (168, 649), "A", 21, C["gold"], True, center_w=38)
im.alpha_composite(cta_badge)
glass_row(im, (144, 714, 764, 774), r=14, focused=False)
icon(im, "y", 168, 727, 34)
glass_row(im, (144, 790, 764, 850), r=14, focused=False)
icon(im, "menu", 168, 803, 34)

d = ImageDraw.Draw(im)
text(d, (220, 646), "Launch Demon's Souls", 26, C["bg"], True, display=True)
text(d, (216, 730), "Browse USB & Change Game Folder", 23, C["primary"])
text(d, (216, 806), "Graphics, 60 FPS, HD Textures & Controls", 23, C["primary"])
text(d, (144, 878), "Tip: Hold SELECT + L3 in-game for Mod Menu, or L3 + R3 to toggle Direct Boot.", 19, C["muted"])

# Right Top Storage Card
glass_slab(im, (1176, 152, 1824, 560), r=22, tint_alpha=194)
icon(im, "x", 1654, 176, 30)
d = ImageDraw.Draw(im)
text(d, (1206, 176), "Storage Discovery", 27, C["primary"], True, display=True)
text(d, (1692, 179), "Rescan", 20, C["gold"], True)
roots = [("USB Auto-Discovery (E:\\)", "READY", C["green"]), ("D:\\DevelopmentFiles", "READY", C["green"]), ("LocalState App Storage", "READY", C["green"]), ("D:\\ Volume Root", "ABSENT", C["muted"])]
for idx, (rname, rstat, rcol) in enumerate(roots):
    ry = 236 + idx * 66
    glass_row(im, (1202, ry, 1798, ry + 54), r=12, focused=False)
    d = ImageDraw.Draw(im)
    text(d, (1222, ry + 14), rname, 21, C["primary"] if rstat == "READY" else C["muted"], rstat == "READY")
    text(d, (0, ry + 15), rstat, 19, rcol, True, right_x=1778)

# Right Bottom Active Engine Profile Card
glass_slab(im, (1176, 584, 1824, 936), r=22, tint_alpha=194)
d = ImageDraw.Draw(im)
text(d, (1206, 608), "Active Engine Profile", 27, C["primary"], True, display=True)
specs = [("Internal Resolution", "1440p (2.0x)"), ("Frame Rate Target", "60 FPS (Adaptive)"), ("Shadow Quality", "ON (2048px PCF)"), ("Multi-Core Render Thread", "ON (Pipelined)"), ("HD Texture Packs", "ON (LocalState\\textures)")]
for idx, (k, v) in enumerate(specs):
    sy = 668 + idx * 48
    text(d, (1206, sy), k, 21, C["muted"])
    text(d, (0, sy), v, 21, C["gold"], True, right_x=1794)

save_rgb(im, "home-1920x1080.png")


# --------------------------------------------------------- 2. Unified Settings (options-settings-1920x1080.png)
im = make_canvas()
header_and_footer(im, 1, [("lb", "Switch Tab"), ("dpad", "Select Row / Adjust Value"), ("a", "Cycle Option"), ("b", "Categories"), ("y", "Browse USB")])

glass_slab(im, (96, 152, 472, 936), r=22, tint_alpha=198)
glass_slab(im, (498, 152, 1304, 936), r=22, tint_alpha=198, gold_rim=True)
glass_slab(im, (1330, 152, 1824, 936), r=22, tint_alpha=198)

cats = ["Graphics & Performance", "Enhancements & Mods", "Controller & Audio", "Storage & Startup"]
for i, cname in enumerate(cats):
    cy = 236 + i * 82
    glass_row(im, (118, cy, 450, cy + 68), r=14, focused=(i == 0))
    d = ImageDraw.Draw(im)
    text(d, (138, cy + 20), cname, 21, C["primary"] if i == 0 else C["muted"], i == 0)

d = ImageDraw.Draw(im)
text(d, (124, 178), "Categories", 27, C["primary"], True, display=True)
text(d, (124, 836), "Every setting here is live-wired.", 19, C["muted"])
text(d, (124, 864), "Zero dead placeholder rows.", 19, C["muted"])

text(d, (528, 178), "Graphics & Performance", 28, C["gold"], True, display=True)
g_rows = [
    ("Internal Resolution", "<  1440p (2.0x)  >"),
    ("Frame Rate Target", "<  60 FPS (Adaptive)  >"),
    ("Vertical Sync", "<  ON  >"),
    ("Shadow Quality", "<  ON (2048px PCF)  >"),
    ("Anisotropic Filtering", "<  16x  >"),
    ("Anti-Aliasing", "<  FXAA  >"),
    ("Multi-Core Render Thread", "<  ON (Pipelined)  >"),
    ("ZPASS Occlusion Culling", "<  ON (Hardware ZPASS)  >"),
]
for i, (rlab, rval) in enumerate(g_rows):
    ry = 236 + i * 82
    glass_row(im, (522, ry, 1280, ry + 68), r=14, focused=(i == 0))
    d = ImageDraw.Draw(im)
    text(d, (544, ry + 19), rlab, 23, C["primary"], i == 0)
    text(d, (0, ry + 20), rval, 21, C["gold"] if i == 0 else C["primary"], True, right_x=1256)

# Inspector
d = ImageDraw.Draw(im)
text(d, (1358, 178), "Inspector", 27, C["primary"], True, display=True)
text(d, (1358, 242), "Internal Resolution", 26, C["gold"], True)
glass_row(im, (1358, 288, 1796, 340), r=12, focused=False)
d = ImageDraw.Draw(im)
text(d, (1376, 300), "1440p (2.0x)", 22, C["primary"], True)
note_lines = [
    "Internal D3D12 render scale.",
    "Auto keeps native 720p (1.0x).",
    "1080p (1.5x), 1440p (2.0x) and",
    "4K (3.0x) upscale 3D rendering",
    "cleanly while preserving UI &",
    "shadow map targets.",
]
for idx, ln in enumerate(note_lines):
    text(d, (1358, 368 + idx * 32), ln, 21, C["primary"])

d.line((1358, 716, 1796, 716), fill=C["border"], width=1)
text(d, (1358, 740), "HDMI Output: 3840 x 2160 @ 120 Hz", 20, C["muted"], True)
text(d, (1358, 778), "Auto-Saved to LocalState\\des.ini", 19, C["green"])
text(d, (1358, 822), "Save Data Location:", 18, C["muted"], True)
text(d, (1358, 852), r"LocalState\hdd0\home\00000001\savedata", 17, C["muted"], mono=True)

save_rgb(im, "options-settings-1920x1080.png")


# --------------------------------------------------------- 3. Inline USB Folder Browser Modal (usb-browser-1920x1080.png)
im = make_canvas()
header_and_footer(im, 0, [("dpad", "Navigate Folders"), ("a", "Open Folder"), ("y", "Use This Folder"), ("b", "Up / Close"), ("x", "Rescan Drives")], modal_active=True)

shade = Image.new("RGBA", (1920, 1080), (14, 16, 20, 128))
im.alpha_composite(shade)

modal = (136, 156, 1784, 932)
glass_slab(im, modal, r=26, tint_alpha=216, elevated=True, gold_rim=True)

badge = (modal[2] - 460, modal[1] + 28, modal[2] - 36, modal[1] + 80)
layer = Image.new("RGBA", (1920, 1080), (0, 0, 0, 0))
ld = ImageDraw.Draw(layer)
ld.rounded_rectangle(badge, radius=26, fill=C["elev"] + (232,), outline=C["green"] + (245,), width=2)
im.alpha_composite(layer)

d = ImageDraw.Draw(im)
text(d, (modal[0] + 36, modal[1] + 26), "USB & Storage Folder Browser", 31, C["primary"], True, display=True)
text(d, (modal[0] + 36, modal[1] + 74), r"E:\Games\DemonsSouls_BLUS30443", 22, C["muted"], mono=True)
text(d, (modal[0] + 36, modal[1] + 108), r"Detected: E:\Games\DemonsSouls_BLUS30443\PS3_GAME\USRDIR\EBOOT.elf", 19, C["green"], mono=True)
text(d, (badge[0], badge[1] + 13), "VALID ELF  •  7F 45 4C 46", 20, C["green"], True, center_w=badge[2] - badge[0])

folders = ["PS3_GAME", "USRDIR", "textures  (HD DDS Texture Pack)", "mods  (File Overrides)", "savedata_backup"]
for i, fname in enumerate(folders):
    ry = modal[1] + 154 + i * 68
    row = (modal[0] + 32, ry, modal[2] - 36, ry + 58)
    glass_row(im, row, r=14, focused=(i == 0))
    icon(im, "a", row[2] - 190, ry + 12, 34)
    d = ImageDraw.Draw(im)
    text(d, (row[0] + 24, ry + 14), fname, 24, C["primary"], i == 0)
    text(d, (row[2] - 146, ry + 17), "OPEN", 20, C["gold"] if i == 0 else C["muted"], True)

text(d, (modal[0] + 36, modal[3] - 42), "Press Y at any level to set the current folder as your Demon's Souls game directory.", 20, C["muted"])
save_rgb(im, "usb-browser-1920x1080.png")


# --------------------------------------------------------- 4. System & Guide — Controller Map (install-guide-1920x1080.png)
im = make_canvas()
header_and_footer(im, 2, [("lb", "Switch Tab"), ("dpad", "Navigate / Scroll"), ("a", "Select / Toggle"), ("y", "Browse USB"), ("b", "Back to Play")])

glass_slab(im, (96, 152, 472, 936), r=22, tint_alpha=198)
glass_slab(im, (498, 152, 1824, 936), r=22, tint_alpha=198, gold_rim=True)

sections = ["Diagnostics & Logs", "1. Game Files", "2. Decrypt EBOOT", "3. USB Permissions", "4. Xbox Dev Mode", "5. Controller Map"]
for i, sname in enumerate(sections):
    sy = 236 + i * 78
    glass_row(im, (118, sy, 450, sy + 64), r=14, focused=(i == 5))
    d = ImageDraw.Draw(im)
    text(d, (138, sy + 18), sname, 22, C["primary"] if i == 5 else C["muted"], i == 5)

d = ImageDraw.Draw(im)
text(d, (122, 178), "System & Guide", 26, C["primary"], True, display=True)
text(d, (534, 178), "5. Controller Map  —  DualShock 3 to Xbox Series X|S", 29, C["gold"], True, display=True)
text(d, (534, 232), "Every PlayStation 3 button maps cleanly to Xbox Series X|S prompts.", 23, C["primary"])
text(d, (552, 286), "PlayStation 3 Input", 20, C["muted"], True)
text(d, (1114, 286), "Xbox Series X|S Control", 20, C["muted"], True)

mrows = [("Cross (X)", "a", "A"), ("Circle", "b", "B"), ("Square", "x", "X"), ("Triangle", "y", "Y"), ("L1", "lb", "LB"), ("R1", "rb", "RB"), ("L2 / R2", None, "LT / RT"), ("D-Pad", "dpad", "D-Pad"), ("Start", "menu", "Menu"), ("Select", "view", "View")]
for i, (src, sp, dst) in enumerate(mrows):
    ry = 326 + i * 54
    glass_row(im, (534, ry, 1786, ry + 46), r=10, focused=False)
    if sp:
        icon(im, sp, 1118, ry + 5, 36)
    d = ImageDraw.Draw(im)
    text(d, (556, ry + 9), src, 22, C["primary"])
    text(d, (1166, ry + 9), dst, 22, C["gold"], True)

save_rgb(im, "install-guide-1920x1080.png")


# --------------------------------------------------------- 5. System & Guide — Diagnostics & Logs (debug-system-logs-1920x1080.png)
im = make_canvas()
header_and_footer(im, 2, [("lb", "Switch Tab"), ("dpad", "Navigate / Scroll"), ("a", "Select / Toggle"), ("y", "Export Logs"), ("b", "Sections")])

glass_slab(im, (96, 152, 472, 936), r=22, tint_alpha=198)
glass_slab(im, (498, 152, 1110, 936), r=22, tint_alpha=198, gold_rim=True)
glass_slab(im, (1136, 152, 1824, 936), r=22, tint_alpha=204)

for i, sname in enumerate(sections):
    sy = 236 + i * 78
    glass_row(im, (118, sy, 450, sy + 64), r=14, focused=(i == 0))
    d = ImageDraw.Draw(im)
    text(d, (138, sy + 18), sname, 22, C["primary"] if i == 0 else C["muted"], i == 0)

d = ImageDraw.Draw(im)
text(d, (122, 178), "System & Guide", 26, C["primary"], True, display=True)
text(d, (526, 178), "Hardware Telemetry", 28, C["primary"], True, display=True)

sys_rows = [
    "Console        Xbox Series X",
    "D3D12 adapter  AMD Custom GPU (SraKmd_arden)",
    "Output         3840 x 2160 @ 120 Hz",
    "RAM budget     5120 MiB",
    "Safe-mode crash counter  0",
    r"Boot log       LocalState\ds_boot.log",
]
for i, sr in enumerate(sys_rows):
    text(d, (526, 236 + i * 42), sr, 20, C["primary"] if i < 5 else C["muted"], mono=(i == 5))

text(d, (526, 554), "Diagnostic Controls", 26, C["gold"], True, display=True)
d_actions = [("Verbose Runtime Logging", "OFF"), ("Safe Mode on Next Boot", "OFF"), ("Export Boot Log Snapshot", "Save ds_boot_export.log"), ("Run Hardware Dry-Run", "Test Without PPU")]
for i, (alab, aval) in enumerate(d_actions):
    ay = 602 + i * 74
    glass_row(im, (522, ay, 1086, ay + 62), r=12, focused=(i == 0))
    d = ImageDraw.Draw(im)
    text(d, (542, ay + 17), alab, 21, C["primary"], i == 0)
    text(d, (0, ay + 19), aval, 18, C["gold"] if i == 0 else C["muted"], True, right_x=1066)

text(d, (1164, 178), "Live Boot Log (ds_boot.log)", 26, C["primary"], True, display=True)
logs = [
    "=== BOOT SESSION START ===",
    "ds_boot: Initialize (no CoreWindow yet)",
    "ds_boot: hardware tier = Xbox Series X",
    "ds_boot: PLM handlers registered",
    "ds_boot: TrySetDisableLayoutScaling(true) = 1",
    "ds_boot: D3D12 backend up at 3840x2160",
    "[overlay] Frame 1 Present S_OK; loading FromApp fonts",
    "[overlay] packaged font collections: 0x00000000",
    "ds_boot: UI overlay up on SraKmd_arden",
    "ds_boot: scan -- READY, 3 root(s), 1 game image",
    "ds_boot: EBOOT magic 7F 45 4C 46 (PS3 PPC64 ELF)",
    "ds_boot: des.ini: DES_RES=1440p DES_60FPS=1",
    "ds_boot: des.ini: DES_RENDER_THREAD=1 DES_OCCLUSION=1",
    "ds_boot: boot guard healthy; safe mode disarmed",
]
for i, ln in enumerate(logs):
    col = C["gold"] if "SAFE" in ln else C["muted"]
    text(d, (1164, 238 + i * 36), ln, 17, col, mono=True)

save_rgb(im, "debug-system-logs-1920x1080.png")


# --------------------------------------------------------- Contact Sheet (contact-sheet.png)
files = [
    ("1. PLAY DECK (LIQUID GLASS HERO)", "home-1920x1080.png"),
    ("2. UNIFIED LIVE SETTINGS & INSPECTOR", "options-settings-1920x1080.png"),
    ("3. INLINE USB FOLDER BROWSER MODAL", "usb-browser-1920x1080.png"),
    ("4. SYSTEM & GUIDE — DIAGNOSTICS & LOGS", "debug-system-logs-1920x1080.png"),
    ("5. SYSTEM & GUIDE — CONTROLLER MAP", "install-guide-1920x1080.png"),
]
thumb_w, thumb_h = 620, 349
gap = 26
margin = 28
title_h = 54
cell_h = title_h + thumb_h + 22
sheet = Image.new("RGB", (margin * 2 + thumb_w * 3 + gap * 2, margin * 2 + cell_h * 2 + gap), C["bg"])
sd = ImageDraw.Draw(sheet)
for i, (title, name) in enumerate(files):
    row, col = divmod(i, 3)
    x = margin + col * (thumb_w + gap)
    y = margin + row * (cell_h + gap)
    sd.text((x, y + 7), title, font=font(22, True, display=True), fill=C["gold"])
    shot = Image.open(OUT / name).convert("RGB").resize((thumb_w, thumb_h), Image.Resampling.LANCZOS)
    sheet.paste(shot, (x, y + title_h))
sheet.save(OUT / "contact-sheet.png", optimize=True)
print("Generated 5 Liquid Glass 1080p previews + contact-sheet.png")
