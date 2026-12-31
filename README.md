<div align="center">

[**English**](#english) · [**العربية**](#العربية)

# Demon's Souls Recomp for Series X|S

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

## English

## Overview

**DemonSoulsXbox** is an experimental **Xbox Series X|S UWP** port of *Demon's Souls* (PlayStation 3). It is built on static PPU/SPU recompilation and the `ps3recomp` HLE runtime. The PS3 PowerPC (PPU) and Cell SPU code is recompiled to native x86-64 ahead of time, and the result runs on a custom **Direct3D 12** RSX backend with an **XAudio2** audio path. No dynamic emulator is involved.

> [!IMPORTANT]
> **No copyrighted game files are included in this repository or its releases.**
> You must supply your own legal dump of *Demon's Souls* (PS3, `BLUS30443`).

## Feature Set

- **Graphics:** Direct3D 12 backend with NV40 shader decompilation to HLSL/DXBC, asynchronous PSO compilation, a pipelined render thread (`DES_RENDER_THREAD`), 2048px PCF shadows, anisotropic filtering up to 16x, internal resolution scaling (720p, 1080p, 1440p, 4K), and a GPU vertex-cache arena.
- **Post-process:** FXAA (`DES_AA`), contrast-adaptive sharpening (`DES_SHARPEN`), gamma (`DES_GAMMA`), colour grades (`DES_COLOR`: Subtle, Vivid, Remake, Noir, Sepia, Dark, Autumn), and Fractured Mode, a left-right mirror (`DES_FRACTURED`). All of these can be changed live from the in-game Display page.
- **Typography:** Cinzel for the English interface (labels, values, headers, buttons and the footer); Amiri (SIL OFL 1.1) for Arabic UI and in-game Arabic text; Source Sans 3 for file paths, boot logs and body text.
- **HD texture packs:** Custom `<hash16>.dds` replacements in `BC1`/`BC2`/`BC3`/`BC7` (DX10) and `RGBA8`/`BGRA8`, loaded from `LocalState\textures\` or USB, with a VRAM cap (`DES_TEXPACK_MB`). An empty folder has no cost.
- **Audio:** Native XAudio2 2.9 backend and a fast float path for SPU audio mixing.
- **Frame pacing:** Original 30 FPS pacing, or adaptive 60 FPS (`DES_60FPS`). First launch defaults to 60 FPS.
- **Fast boot:** The `/dev_hdd1` cache is rebuilt only when its stamp changes, so later boots skip the rebuild.
- **Launcher UI:** A controller-driven UWP shell with automatic discovery of USB, Dev Storage and `LocalState` game folders. It accepts a game root, `PS3_GAME`, or `USRDIR`, and supports `.iso` images and encrypted-file detection. Settings are edited in the unified Settings page, and the System page has hardware dry-run, log export, shader cache clearing, save backup and restore, and force-safe launch.
- **Arabic:** Arabic launcher language, and a built-in Arabic game overlay (`PS3_LANG=ar`), built into `LocalState` automatically.
- **In-game mod menu** (`DES_MODMENU`, opened with SELECT + L3): Player (god mode, easy mode, mana and stamina, heal, souls), Info, Teleport, Items, Enemy Spawn, Display, and Save backups. Save backups are made before any change to your save.
- **Save to des.ini:** The Display page's last row writes the six Display settings to `des.ini`. Comments, unknown keys and key order are kept.
- **App Mode warning:** If the system gives the title less than 2 GiB of memory, Home shows an amber banner. The title is then running in App Mode, not Game Mode. See install step 2.
- **Diagnostics:** Two logs per launch, `ds_boot.log` and `ds_runtime.log`. Per-draw profiling is available with `DES_PERF_DETAIL`.
- **Memory:** Designed to stay within the Xbox Series S Dev Mode **5 GiB** Game Mode budget (about 2.4 GiB peak commit).

### Active Roadmap
- **SPU / PPU speedups:** Profiling and accelerating `SpursTaskCommandDispatcher` and `HighGraphics` on Zen 2 (`x86-64-v3`) for dense areas (6,500+ draws/frame).

---

## Installation (Xbox Series X|S Dev Mode)

### 1. Download the Latest Rolling Build
Get the latest CI-built package and signing certificate from the [Rolling Xbox Pre-release](https://github.com/youdedend/DemonSoulsXbox/releases/tag/xbox-rolling):
- [`DemonSoulsXbox.msix`](https://github.com/youdedend/DemonSoulsXbox/releases/download/xbox-rolling/DemonSoulsXbox.msix)
- [`DemonSoulsXbox.cer`](https://github.com/youdedend/DemonSoulsXbox/releases/download/xbox-rolling/DemonSoulsXbox.cer)

### 2. Install via Xbox Device Portal
1. Switch your Xbox Series X|S to **Developer Mode** and open **Xbox Device Portal** in your browser.
2. Under **My games & apps**, click **Add**, select `DemonSoulsXbox.msix`, and attach `DemonSoulsXbox.cer` if prompted.
3. **Set App -> Game.** After installing, open the app's **View details** menu in Xbox Dev Home and change **App Type** from `App` to **`Game`**. Restart Dev Home if prompted.
   > Running as `App` severely restricts CPU cores and RAM and causes crashes or poor performance. If Home shows the **App Mode** warning, the type is still `App`.

### 3. Provide Your Legal Game Files
Copy your decrypted *Demon's Souls* (`BLUS30443`) dump (`PS3_GAME/USRDIR/...`) to either:
- An external **USB drive** (NTFS, with proper Xbox read permissions), **or**
- The app's `LocalState` folder via **Device Portal → File Explorer → LocalAppData → DemonSoulsXbox → LocalState**.

*(Optional)* For an **HD Texture Pack**, put `<16-hex-hash>.dds` files (`BC1`/`BC2`/`BC3`/`BC7`/`RGBA8`) in `LocalState\textures\`. Turn on **HD Texture Packs** in Settings.

Launch **Demon's Souls** from Dev Home, pick your game folder in the launcher, and play.

---

## Configuration (`des.ini`)

Change settings in the in-app **Settings** page, or edit `LocalState\des.ini` by hand (`KEY=VALUE`, one per line). Settings already in the file always win. The defaults below are used only for keys the file does not set, so a new install starts with 1080p, 60 FPS, the FPS-only HUD and the mod menu on.

| Key | Values | Default | Description |
|---|---|---|---|
| `DES_RES` | `auto`, `720p`, `1080p`, `1440p`, `4k` | `1080p` | Internal Resolution — Internal D3D12 render scale. |
| `DES_60FPS` | `0`, `1` | `1` | Frame Rate Target — 30 FPS matches original PS3 pacing. |
| `DES_VSYNC` | `1`, `0` | `1` | Vertical Sync — Synchronizes frame presentation with your display refresh without tearing. |
| `TEX_DEPTH` | `1`, `0` | `1` | Shadow Quality — ON renders full 2048px PCF soft shadow maps. |
| `DES_ANISO` | `auto`, `1`, `4`, `8`, `16` | `auto` | Anisotropic Filtering — Sharpens ground and wall textures at oblique viewing angles on mipmapped surfaces. |
| `DES_AA` | `off`, `fxaa` | `off` | Anti-Aliasing — FXAA smooths jagged edges in a fast single post-process pass before the HUD. |
| `DES_SHARPEN` | `off`, `low`, `med`, `high` | `off` | Sharpening (CAS) — AMD-style contrast-adaptive sharpening on the final frame: crisper edges with no halos. |
| `DES_GAMMA` | `0.80` … `1.40` (step 0.05) | `1.00` | Brightness / Gamma — Gamma on the final frame: above 1.00 brightens, below 1.00 darkens. |
| `DES_COLOR` | `off`, `subtle`, `vivid`, `remake`, `noir`, `sepia`, `dark`, `autumn` | `off` | Color & Tone — Colour grade on the final frame. |
| `DES_RENDER_THREAD` | `1`, `0` | `1` | Multi-Core Render Thread — Pipelines D3D12 command recording onto a dedicated CPU core for smoother frame pacing in dense areas. |
| `DES_OCCLUSION` | `1`, `0` | `1` | ZPASS Occlusion Culling — Hardware depth-pass visibility queries so occluded geometry and lights skip redundant rendering. |
| `DES_TEXPACK` | `1`, `0` | `1` | HD Texture Packs — Loads custom <hash16>.dds replacements (BC1-BC7, RGBA8) from textures\ on USB or LocalState. |
| `DES_TEXPACK_MB` | `512`, `1024`, `1536`, `2048` | `1024` | Texture Pack VRAM Cap — VRAM budget reserved for HD texture replacements. |
| `PS3_NO_SAIL` | `1`, `0` | `1` | Intro & FMV Cutscenes — Skip bypasses pre-rendered SAIL video streams for instant title entry. |
| `DES_HUD` | `0`, `1`, `2` | `1` | Performance Telemetry HUD — Controls the in-game top-left overlay: OFF for clean immersion, FPS Only for minimal counter, or Full Telemetry. |
| `DES_MODMENU` | `0`, `1` | `1` | In-Game Mod Menu — Hold SELECT + L3 in-game to open the Liquid Glass Mod Menu (World Tendency, Teleport, Items, Enemy Spawn, Cheats). |
| `DES_OMNIROLL` | `0`, `1` | `0` | Omnidirectional Roll — Locked-on rolls follow the left stick in every direction instead of the four PS3 directions. |
| `DES_EASY` | `0`, `1` | `0` | Easy Mode (Half Damage) — Halves the damage the player takes from enemy hits. |
| `DES_MANA_REGEN` | `0`, `1` | `0` | Passive Mana Regen — Gradually regenerates MP over time (3 MP per second of game time). |
| `LD_TEX_PAD` | `auto`, `xbox`, `ps3` | `auto` | Controller Button Icons — Picks the button icon set. |
| `DES_FRACTURED` | `0`, `1` | `0` | Fractured Mode (Mirror) — Mirrors the picture left to right and flips the stick directions to match: the left stick X is inverted and the right stick X is toggled. |
| `PS3_LANG` | `auto`, `en`, `ar`, `es`, `fr`, `de`, `it`, `ja` | `auto` | Game Language (EU Disc / System) — Language the game asks for at boot. |

---

## Troubleshooting & Logs

Each launch writes two logs to the package's `LocalState` folder (Xbox Device Portal → File Explorer):
- `ds_boot.log`: startup sequence, display mode, D3D12/XAudio2 setup, memory telemetry, and the `des.ini` keys that were loaded.
- `ds_runtime.log`: per-window FPS and CPU breakdown.

If you find a bug or a performance regression, attach both logs to the issue.

---

## Credits & Legal

- Upstream recompilation and the `ps3recomp` foundation: [**timboat/demons-souls-recomp**](https://github.com/timboat/demons-souls-recomp). The `ps3recomp/` folder in this repository builds on that work.
- *Demon's Souls* is a trademark of Sony Interactive Entertainment / FromSoftware. This project is an independent, non-commercial technical research and preservation effort. It is not affiliated with or endorsed by Sony Interactive Entertainment, FromSoftware, Atlus, or Microsoft.

---

<a id="العربية"></a>

<div dir="rtl" align="right">

# Demon's Souls Recomp — Series X|S

## العربية

[↑ English](#english)

## نظرة عامة

**DemonSoulsXbox** منفذ تجريبي للعبة *Demon's Souls* (PlayStation 3) على **Xbox Series X|S** بتطبيق UWP. يعتمد المشروع على إعادة الترجمة الثابتة (Static Recompilation) لكود PPU وSPU إلى كود x86-64 أصلي، ومكتبة `ps3recomp`. يعمل الناتج على واجهة رسوم **Direct3D 12** مخصصة، ومسار صوت **XAudio2**. لا يوجد محاكي ديناميكي.

> [!IMPORTANT]
> **لا تحتوي هذه المستودعات أو إصداراتها على أي ملفات لعبة محمية بحقوق النشر.**
> يجب أن تملك نسخة قانونية من *Demon's Souls* (PS3، `BLUS30443`).

## الميزات

- **الرسوميات:** واجهة Direct3D 12 مع فك تشفير شيدرات NV40 إلى HLSL/DXBC، وتجميع PSO غير متزامن، وخيط عرض مستقل (`DES_RENDER_THREAD`)، وظلال PCF بدقة 2048، وفلترة Anisotropic حتى 16x، وتغيير دقة داخلية (720p، 1080p، 1440p، 4K).
- **ما بعد المعالجة:** FXAA (`DES_AA`)، وشحذ CAS (`DES_SHARPEN`)، والجاما (`DES_GAMMA`)، وألوان (`DES_COLOR`)، ووضع Fractured وهو انعكاس أفقي للعالم (`DES_FRACTURED`). كلها قابلة للتغيير مباشرة من صفحة Display داخل اللعبة.
- **حزم الملمس HD:** استبدال ملمس بملفات `<hash16>.dds` بصيغ `BC1` إلى `BC7` و`RGBA8`/`BGRA8`، من `LocalState\textures\` أو من USB، مع حد لذاكرة الفيديو (`DES_TEXPACK_MB`).
- **الصوت:** واجهة XAudio2 2.9 ومسار سريع للأرقام العشرية في خلط صوت SPU.
- **إيقاع الإطارات:** النمط الأصلي 30 FPS، أو 60 FPS التكيفي (`DES_60FPS`). الإعداد الافتراضي عند أول تشغيل هو 60 FPS.
- **إقلاع سريع:** يُعاد بناء ذاكرة `/dev_hdd1` فقط عند تغيّر الختم الخاص بها.
- **واجهة المشغل:** واجهة UWP تُدار بوحدة التحكم، تكتشف مجلدات اللعبة تلقائياً على USB وDev Storage وLocalState، وتقبل جذر اللعبة أو `PS3_GAME` أو `USRDIR`، وتدعم صور `.iso` وكشف الملفات المشفرة. صفحة System تحتوي على تشخيص الأجهزة، وتصدير السجلات، ومسح ذاكرة الشيدرات، والنسخ الاحتياطي للحفظ واستعادته، والتشغيل في الوضع الآمن.
- **الخطوط:** Cinzel لواجهة الإنجليزية (العناوين والقيم والأزرار وتذييل الصفحة)، وAmiri (ترخيص SIL OFL 1.1) للنص العربي في الواجهة وداخل اللعبة، وSource Sans 3 لمسارات الملفات وسجلات الإقلاع والنصوص الطويلة.
- **العربية:** لغة عربية للواجهة، وطبقة عربية مدمجة داخل اللعبة (`PS3_LANG=ar`) تُبنى تلقائياً في `LocalState`.
- **قائمة المود داخل اللعبة** (`DES_MODMENU`، تُفتح بالضغط على SELECT + L3): صفحات Player وInfo وTeleport وItems وEnemy Spawn وDisplay وSave backups. تُنشأ نسخة احتياطية من الحفظ قبل أي تعديل عليه.
- **حفظ في des.ini:** السطر الأخير في صفحة Display يكتب الإعدادات الستة لصفحة Display في `des.ini`، مع الحفاظ على التعليقات والمفاتيح غير المعروفة وترتيب المفاتيح.
- **تنبيه وضع التطبيق:** إذا منح النظام اللعبة أقل من 2 GiB من الذاكرة، تظهر لافتة برتقالية في الصفحة الرئيسية. هذا يعني أن اللعبة تعمل في وضع App وليس Game. راجع خطوة التثبيت 2.
- **التشخيص:** سجلان في كل تشغيل، `ds_boot.log` و`ds_runtime.log`. تحليل الرسم التفصيلي متاح عبر `DES_PERF_DETAIL`.
- **الذاكرة:** مصمم ليبقى ضمن ميزانية Game Mode البالغة **5 GiB** على Xbox Series S Dev Mode (نحو 2.4 GiB كحد أقصى).

---

## التثبيت (Xbox Series X|S Dev Mode)

### 1. تحميل أحدث نسخة
حمّل أحدث حزمة من [Rolling Xbox Pre-release](https://github.com/youdedend/DemonSoulsXbox/releases/tag/xbox-rolling):
- [`DemonSoulsXbox.msix`](https://github.com/youdedend/DemonSoulsXbox/releases/download/xbox-rolling/DemonSoulsXbox.msix)
- [`DemonSoulsXbox.cer`](https://github.com/youdedend/DemonSoulsXbox/releases/download/xbox-rolling/DemonSoulsXbox.cer)

### 2. التثبيت عبر Xbox Device Portal
1. فعّل **Developer Mode** على جهاز Xbox Series X|S وافتح **Xbox Device Portal** في المتصفح.
2. من **My games & apps** اضغط **Add**، واختر `DemonSoulsXbox.msix`، وأرفق `DemonSoulsXbox.cer` إذا طُلب.
3. **اضبط App -> Game.** بعد التثبيت، افتح **View details** للتطبيق في Xbox Dev Home وغيّر **App Type** من `App` إلى **`Game`**، ثم أعد تشغيل Dev Home إذا طُلب. التشغيل بوضع `App` يحدّ بشدة من أنوية المعالج والذاكرة، ويسبب الأعطال وضعف الأداء.

### 3. تجهيز ملفات اللعبة
انسخ نسختك المفكوكة من *Demon's Souls* (`BLUS30443`) (`PS3_GAME/USRDIR/...`) إلى أحد المكانين:
- قرص **USB** خارجي (بتنسيق NTFS وصلاحيات قراءة مناسبة لـ Xbox)، **أو**
- مجلد `LocalState` للتطبيق عبر **Device Portal ← File Explorer ← LocalAppData ← DemonSoulsXbox ← LocalState**.

*(اختياري)* لاستخدام **حزمة ملمس HD**، ضع ملفات `<16-hex-hash>.dds` داخل `LocalState\textures\` وفعّل **HD Texture Packs** من الإعدادات.

شغّل **Demon's Souls** من Dev Home، واختر مجلد اللعبة في المشغل، والعب.

---

## الإعدادات (`des.ini`)

غيّر الإعدادات من صفحة **Settings** داخل التطبيق، أو عدّل `LocalState\des.ini` يدوياً (`KEY=VALUE` في كل سطر). القيم الموجودة في الملف لها الأولوية دائماً. القيم الافتراضية أدناه تُستخدم فقط للمفاتيح غير الموجودة في الملف، لذلك يبدأ التثبيت الجديد بدقة 1080p و60 FPS وHUD بعداد FPS فقط وقائمة المود مفعّلة.

| المفتاح | القيم | الافتراضي | الوصف |
|---|---|---|---|
| `DES_RES` | `auto`, `720p`, `1080p`, `1440p`, `4k` | `1080p` | الدقة الداخلية — مقياس العرض الداخلي لـ D3D12. |
| `DES_60FPS` | `0`, `1` | `1` | هدف معدل الإطارات — 30 FPS يطابق إيقاع PS3 الأصلي. |
| `DES_VSYNC` | `1`, `0` | `1` | المزامنة العمودية — تزامن عرض الإطارات مع تردد الشاشة دون تمزق. |
| `TEX_DEPTH` | `1`, `0` | `1` | جودة الظلال — ON يعرض خرائط الظل الكاملة PCF بدقة 2048 ناعمة الحواف. |
| `DES_ANISO` | `auto`, `1`, `4`, `8`, `16` | `auto` | الفلترة المتباينة الاتجاه (Anisotropic) — تحسّن وضوح الأرضيات والجدران المائلة على الأسطح ذات الـ mipmap. |
| `DES_AA` | `off`, `fxaa` | `off` | مكافحة التعرّج — FXAA تنعّم الحواف المتعرجة في تمريرة سريعة واحدة قبل واجهة HUD. |
| `DES_SHARPEN` | `off`, `low`, `med`, `high` | `off` | الشحذ (CAS) — شحذ متكيف بالتباين بأسلوب AMD على الإطار النهائي: حواف أوضح دون هالات. |
| `DES_GAMMA` | `0.80` … `1.40` (step 0.05) | `1.00` | السطوع / الجاما — الجاما على الإطار النهائي: فوق 1.00 يفتح الصورة، وتحت 1.00 يعتمها. |
| `DES_COLOR` | `off`, `subtle`, `vivid`, `remake`, `noir`, `sepia`, `dark`, `autumn` | `off` | اللون والتدرج — تدرج لوني على الإطار النهائي. |
| `DES_RENDER_THREAD` | `1`, `0` | `1` | خيط العرض متعدد الأنوية — يوجّه تسجيل أوامر D3D12 إلى نواة معالج مخصصة لإيقاع أسلس في المناطق الكثيفة. |
| `DES_OCCLUSION` | `1`, `0` | `1` | إقصاء الحجب ZPASS — استعلامات عمق عتادية تتجاوز الهندسة والأضواء المحجوبة. |
| `DES_TEXPACK` | `1`, `0` | `1` | حزم الملمس HD — تحميل استبدالات <hash16>.dds المخصصة (BC1-BC7، RGBA8) من مجلد textures\ على USB أو LocalState. |
| `DES_TEXPACK_MB` | `512`, `1024`, `1536`, `2048` | `1024` | سقف ذاكرة حزمة الملمس — ميزانية VRAM المخصصة لاستبدالات الملمس HD. |
| `PS3_NO_SAIL` | `1`, `0` | `1` | المقدمات ومقاطع FMV — التخطي يتجاوز فيديوهات SAIL المسبقة الترميز لدخول فوري إلى شاشة العنوان. |
| `DES_HUD` | `0`, `1`, `2` | `1` | عداد الأداء على الشاشة — يتحكم في التراكب أعلى اليسار: OFF لصورة نظيفة، أو FPS Only لعداد مختصر، أو Full Telemetry لكل التفاصيل. |
| `DES_MODMENU` | `0`, `1` | `1` | قائمة المود داخل اللعبة — اضغط SELECT + L3 داخل اللعبة لفتح قائمة Liquid Glass (اتجاه العالم، انتقال، عناصر، إنشاء أعداء، غش). |
| `DES_OMNIROLL` | `0`, `1` | `0` | الدحرجة في كل الاتجاهات — الدحرجة أثناء التثبيت على هدف تتبع العصا اليسرى في كل اتجاه بدلاً من الاتجاهات الأربعة لـ PS3. |
| `DES_EASY` | `0`, `1` | `0` | وضع السهل (نصف الضرر) — يقلل الضرر الذي يتلقاه اللاعب من ضربات الأعداء إلى النصف. |
| `DES_MANA_REGEN` | `0`, `1` | `0` | تجديد المانا السلبي — يعيد تجديد MP تدريجياً مع الوقت (3 MP في كل ثانية من وقت اللعب). |
| `LD_TEX_PAD` | `auto`, `xbox`, `ps3` | `auto` | أيقونات أزرار التحكم — يختار مجموعة أيقونات الأزرار. |
| `DES_FRACTURED` | `0`, `1` | `0` | وضع Fractured (مرآة) — يعكس الصورة من اليسار إلى اليمين ويقلب اتجاه العصيّ لتتوافق: يُعكس المحور X للعصا اليسرى ويُبدَّل المحور X للعصا اليمنى. |
| `PS3_LANG` | `auto`, `en`, `ar`, `es`, `fr`, `de`, `it`, `ja` | `auto` | لغة اللعبة (قرص EU / النظام) — اللغة التي تطلبها اللعبة عند الإقلاع. العربية (مدمجة) تبني الطبقة العربية تلقائياً داخل LocalState، وتعمل على المجلدات وملفات .iso دون أن تمس ملفات اللعبة. أقراص EU تحتوي على نصوص إسبانية وفرنسية وألمانية وإيطالية تُختار هنا مباشرةً. Auto يُبقي الافتراضي للقرص. يُطبَّق عند التشغيل التالي. |

---

## استكشاف الأخطاء والسجلات

يكتب كل تشغيل سجلين في مجلد `LocalState` للحزمة (Xbox Device Portal ← File Explorer):
- `ds_boot.log`: تسلسل الإقلاع، ووضع العرض، وإعداد D3D12/XAudio2، وتتبع الذاكرة، ومفاتيح `des.ini` التي تم تحميلها.
- `ds_runtime.log`: تفصيل FPS والمعالج لكل نافذة زمنية.

إذا وجدت خللاً أو تراجعاً في الأداء، أرفق السجلين مع البلاغ.

---

## الشكر والتنويه القانوني

- إعادة الترجمة الأصلية وأساس `ps3recomp`: [**timboat/demons-souls-recomp**](https://github.com/timboat/demons-souls-recomp). يبني مجلد `ps3recomp/` في هذا المستودع على ذلك العمل.
- *Demon's Souls* علامة تجارية لشركة Sony Interactive Entertainment وFromSoftware. هذا المشروع جهد بحثي وحفظي تقني مستقل وغير تجاري، ولا يتبع أو يحظى بتأييد Sony Interactive Entertainment أو FromSoftware أو Atlus أو Microsoft.

</div>
