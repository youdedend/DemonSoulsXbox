# PORT_STATE — Living Ledger for This Xbox UWP Port

> Keep this file at the repo root (or `docs/`). Every agent/human session that touches the port
> READS this first and UPDATES it last. It is the continuity contract between sessions
> (see `references/port-state-and-resume.md` in the `xbox-uwp-playbook` skill).
> Last updated: **2026-12-10** (session `arena/8063d55e-demonsoulsxbox`).

## 1. Identity

- **Project / upstream:** `youdedend/DemonSoulsXbox` — PS3 static recomp port of Demon's Souls
  (BLUS-30443) built on the vendored `ps3recomp` tree, wrapped in a UWP Xbox Dev Mode shell.
  This session branch fast-forwarded from `main` (`5b8edde`) to `8eacb2d` (= tip of
  `arena/7cd065a3-demonsoulsxbox`, the newest branch) because `main` carries only the README —
  the code lives on the `arena/*` lines (landmine #10: always work from the latest verified line).
- **Port class:** emulator/recomp (static PPU/SPU recompilation — **zero JIT**, no W^X lane).
- **Target consoles:** Xbox Series S (floor, the dev unit on hand), Series X.
- **Intake answers:** not yet run through `scripts/xbox_port_intake.py` (next session should run
  it and paste the resulting `PORT_CHECKLIST.md` here; class = emulator/recomp).

## 2. Stack Decisions (decided once; change only with a note here)

- **Renderer lane:** native D3D12 (`rsx_d3d12_backend.c`) → `SraKmd_arden` FL 11.0 / SM 6.4
  (full G-guard set applies) + **D3D11On12 / Direct2D / DirectWrite** UI overlay
  (`xbox/ui/ui_d3d12.cpp`, landmine #65 flow: text-free Frame 1, PRESENT→RT barrier, per-buffer fences).
- **Audio:** native XAudio2 2.9 static link (`xaudio2.lib`, `__imp_XAudio2Create` import audit),
  `CoInitializeEx(MTA)` on every worker (landmines #17/#61).
- **UI:** custom 10-foot D2D overlay per `DESIGN.md` (not XAML/ImGui); input via cached
  `Windows.Gaming.Input.Gamepad` + keyboard (landmine #63: no per-frame `Gamepad::Gamepads()` poll).
- **Entry point:** C++/WinRT shell — `xbox/XboxShell.cpp` `wWinMain` → `IFrameworkView`-style
  `CreateView/Initialize/SetWindow/Load/Run`; boot worker thread runs `ds_boot_main`
  (8 MiB reserved stack, `STACK_SIZE_PARAM_IS_A_RESERVATION`).
- **Signing:** ONE committed Dev Mode test cert `xbox/signing/dev-signing.pfx` + `.cer`
  (CI prefers GitHub Secrets when set); version auto-increments via `github.run_number`.
- **Big storage:** auto-scan `D:\DevelopmentFiles` (3 levels) + USB `E:\` + `LocalState` fallback;
  all access through `*FromApp` APIs (`xbox/uwp_fs.c`), never WinRT `StorageFolder`.
- **Port base decision:** this repo IS the port base (original ps3recomp, vendored + local patch
  `patches/ps3recomp-local.patch`). No community base swap. **Gameplay requires a private
  full-static-ppu build** (`Actions → UWP Build → recomp_mode: full` with private EBOOT input);
  public builds are hardware-dry-run-only by construction (`xbox/prepare_recomp.py:288`).
- **Build timings + caches:** CI-only for the packaged MSIX (GitHub `UWP Build & Package CI`);
  host gates are Python (`xbox/ci_check.py` ≈ 10 s, preflight ≈ 1 s). No local MSVC in this sandbox.

## 3. Gate Status (tick when implemented AND verified — not when "coded")

| Gate | Status | Evidence (CI run / hardware test / commit) |
|---|---|---|
| A1 boot log line-1 + logging-contract smoke test | ☑ | write-through proven: `write_locked` = WriteFile+FlushFileBuffers per line (`XboxShell.cpp:130-136`), `FILE_FLAG_WRITE_THROUGH` open; `ci_check.py` crash-stdio test (42/42) |
| A2 safe WinRT entry / heap App | ☑ | audit PASS (`winrt::make`/`MTAThread` check) |
| A3 Frame 1 before heavy init | ☑ | boot log: Frame 1 Present S_OK at +1.4 s from `wWinMain`, before scan |
| A4 compile-time D3D12 #error | ☑ | audit PASS |
| A5 startup D3D12 self-test | ☑ | audit PASS; console log shows FL 11_0 adapter + init complete |
| A6 CI import audit | ☑ | `ci_check` "workflow runs the dumpbin import gate" + local fail-closed checks retained in `scripts/xbox_preflight_audit.py` |
| A7 stable .pfx + auto-version | ☑ | audit PASS (committed pfx + run_number) |
| B1 leaf-first CreateDirectories | ☑ | audit PASS (`make_dirs_leaf_first`) |
| B2 W^X helper (WAIVED: no JIT) | ☑ | static recomp — no executable guest pages; scorecard PASS |
| B3 5,120 MiB clamp (WAIVED for dry-run; NEEDED for full build) | ☐ | guest RAM is 512 MiB class — clamp not yet exercised; the full build now exists (`48492075468`) so the console exercise is finally possible |
| B4 renderer guard set (D3D12 G-guard) | ☐ | console shows no `GetCachedBlob`/`CreatePipelineLibrary`/reserved-resource use, but only dry-run frames have run; full-game GPU load unverified |
| B5 zero I/O under mutexes | ☑ | audit + bootlog flushes under `g_log_mutex` are bounded writes |
| B6 D:\DevelopmentFiles + USB scan | ☑ | console log: scan found EBOOT.elf under `D:\DevelopmentFiles\...` (244 folders) |
| C1–C4 CI first-try-green items | ☑ | full build GREEN 2026-12-10: run `48492075468` (head `7ea3bef`) — dry-run green since `48466791810`, private full recomp green after the `far`-macro fix (issues #40–#43 still open: the sandbox token lacks issues-write — close them manually or reconnect GitHub) |

Full machine scorecard: `python3 scripts/xbox_preflight_audit.py --root . --scorecard` →
**19/19 PASS, 0 issues** (2026-12-10, playbook `9f7ecff` synced).

## 4. Landmine Mitigations Applied

- **#16 tearing:** swapchain created `flags=0x0` on console (boot log), `D3D12_VSYNC=1` forced in
  `persist_preferences()`; audit still files 5 advisory warnings on desktop-side `ALLOW_TEARING`
  sites in `rsx_d3d12_backend.c`/`rsx_live_draw.c` (not taken on the UWP path).
- **#20 Device Portal live log downloads:** share-all handles + flush per line (see A1).
- **#28 B-button exit:** `SystemNavigationManager BackRequested` registered at startup (boot log).
- **#59 VEH unavailable on UWP:** explicit `MEM_COMMIT` boot regions, no VEH registration (boot log).
- **#60 shared stdout/stderr runtime log:** one `CreateFile2FromAppW` handle + `_dup2` (boot log).
- **#61 XAudio2 static link + MTA on workers:** `[cellAudio] XAudio2Create [SDK import]` (boot log).
- **#65 D3D11On12 overlay first-frame contract:** text-free Frame 1, packaged font memory streams
  (boot log), fence/teardown fixes at `19fc65d`/`084f40a`.
- **#66 startup log rotation:** `xbox/log_rotation.h` `RotateStartupLogs`, once at first LocalState
  access; never on resume/export/launch (`test_startup_logs.py`).
- **Playbook sync:** `.xbox_playbook_sha` = `9f7ecff7ec13db15fe1e291d3ebbc28a88de6088`;
  `docs/XBOX_LANDMINES.md` refreshed to the 70-rule catalog (repo-specific section preserved),
  `scripts/xbox_preflight_audit.py` re-merged (upstream `--json`/scorecard + local fail-closed
  PE import checks).

## 5. Open Problems

### 5.1 "App crashes when I launch the game" (2026-12-10 report) — DIAGNOSED: silent launch rejection, not a logged crash

Uploaded evidence: `ds_boot.log.txt` + `ds_runtime.log.txt` (Series S). Every claim below is
traceable:

1. **The installed package cannot execute game code — "launch" runs the hardware dry-run only.**
   - Log: `[boot] ds_boot_main entry argc=2 lifted_functions=0` and
     `[dry-run] BEGIN real ELF / VFS / RSX / XAudio2 / XInput; NO PPU dispatch`.
   - Code: `project/main.cpp:497` (`dry_run = function_table_count == 0 || …`);
     dry-run packages link `xbox/ci_stub_recomp/ci_stub_recomp.c:22` (`function_table_count = 0`);
     `xbox/prepare_recomp.py:288` selects kind `hardware-dry-run` without private input.
2. **Launch #1 succeeded completely — no crash in either log.**
   - `ds_runtime.log.txt`: all dry-run stages PASS → `Hardware Dry-Run PASSED` → Scope line.
   - `ds_boot.log.txt`: `ds_boot_main returned 0`, log export, overlay restored
     (`UI overlay up`, `Frame 1 Present S_OK`, fonts loaded). Every HRESULT `0x00000000`.
   - `python3 …/xbox_log_triage.py` on both logs → "No known Xbox landmine signatures matched".
3. **Launch #2 — the last flushed line — is a silent early-return, which is why the log ends
   exactly at `launch requested` (the crash signature in the report).**
   - Log tail: `[12961109 ms] ds_boot: launch requested -> …EBOOT.elf` and nothing after.
   - Logging is strictly write-through (`XboxShell.cpp:130-136` `write_locked` = WriteFile +
     `FlushFileBuffers`, file opened `FILE_FLAG_WRITE_THROUGH`) — no later line can be "lost".
   - Code path after that line: `XboxShell.cpp:1401` logs → `:1404-1413` one-shot guard
     `if (m_dryRunAttempted) { …bootlog…; SetLaunchError(…); return; }` (pre-fix: **no log line**).
     The flag is set exactly once (`:1456`, `if (m_dryRun)` — true, per
     `Full Hardware Dry-Run selected`) and never reset (grep: 1 set / 1 check / member init).
   - **No crash records exist:** no `[crash] SEH …` (filter installed at `:1436` during Launch #1,
     writes through the same log) and no `[crash] CRT abort …` (`boot_abort_signal`), no
     `overlay frame failed`, no `dispatcher threw`, no `Run leaving`, no `Suspending`.
     An SEH fault or CRT abort after Launch #1 would have left a flushed line.
4. **The silence is new relative to the last hardware-verified build.** At `19fc65d`
   (`PPU_MILESTONE_RESULTS.md`) the guard sat *after* `setup_filesystem_and_env`, so a blocked
   repeat launch logged `LocalFolder = …` / `launch cancelled …`. Commit `1652197` moved the guard
   directly under `launch requested`, ahead of all setup logging → blocked launches emit one line
   then silence.
5. **What the logs cannot show:** whether the process also terminated after the guard (the reached
   path — `ds_boot_lifted_function_count()` → guard → `SetLaunchError` (string assign,
   `ui_model.h:555`) → return → `DrawFrame`, which was succeeding continuously — contains no call
   that can fault; both exit sites in the shell log first). A repeat of the scenario with the
   fixed build is the deciding experiment — and because the app's own log cannot settle a
   crash that beat the handlers (user, 2026-12-10), settlement runs from OS-side sources
   independent of app logging: **§8**.

**Fix applied this session (smallest change on the evidenced path):**
- `xbox/XboxShell.cpp` guard now writes an outcome line before returning
  (`ds_boot: launch blocked -- one-shot dry-run already attempted (lifted_functions=…)`),
  so the write-through log can no longer end at `launch requested` for a deliberate block.
- `xbox/tests/test_startup_logs.py` now fails if the guard block lacks a `bootlog(` call
  (rule: every check enforced by a script).
- Gates re-run green: `test_startup_logs.py` PASS, `xbox/ci_check.py` PASS,
  preflight scorecard 19/19 PASS, `git diff --check` clean (2026-12-10).
- **CI run `48466791810` on this branch: success (8m49s)** — the fix compiles and
  packages green (the #40–42 red runs are the separate private full-build jobs).

### 5.2 CI private full build: GREEN since 2026-12-10 (root cause = `far` macro)

- **History:** runs `48253939748`/`48261412971`/`48482644068` failed at `Build (compile + link)`
  with 14 FAILED commands = every SPU `spu_recomp.c` (issues #40–#43; raw lines in #43).
- **Root cause:** `spu_helpers.h`'s AVX2-gated `spu__x8_fa_fix` used a local named `far`;
  full-mode SPU files carry `-mavx2` (project/CMakeLists `DS_SPU_OPTS`) so that region
  parses, and `far` is an empty legacy macro in the Windows SDK headers clang-cl uses
  (errors landed exactly at the `far` tokens: `expected identifier or '('` @1138:23,
  `expected expression` @1142:37). Dry-run never parses it — the runtime target carries
  only `-msse4.1`.
- **Fix:** `7ea3bef` renamed the local to `far_dist` (two tokens, no behavior change).
- **Verified:** run `48492075468` (head `7ea3bef`) — all 4 jobs green including Build,
  Package, Sign, gates, and Publish. Issues #40–#43 remain open — the sandbox `GH_TOKEN`
  can read but not write issues (`Resource not accessible by integration`); close them
  manually or reconnect GitHub with issues scope.
- **Artifact:** `xbox-rolling` release → `DemonSoulsXbox.msix` **93,022,353 B** + `.cer`
  (first full-static package ever produced). Console install **with the matching ELF** still
  pending — that is §9 step 3 and unlocks §3 B3/B4.
- **Release channels (fixed after incident):** full builds publish to `xbox-rolling`,
  hardware-dry-run builds to `xbox-dryrun` — a dry-run push can no longer overwrite the
  gameplay package. Incident: run `48504024215` (docs push `b24db13`) re-published the
  6,396,475 B stub over the 93 MB msix; restored by the next `ci-private-full-build:` run.

### 5.3 Advisory audit warnings (accepted for now)

- 5 × ALLOW_TEARING warnings in `rsx_d3d12_backend.c:978,6119` and `rsx_live_draw.c`
  (desktop-side paths; console swapchain desc shows `flags=0x0`). Not suppressed — revisit if
  the UWP present path ever sets tearing.

### 5.4 First full-game boot (2026-12-10): PPU dispatch live; one missing HLE NID

- Installed `xbox-rolling` msix (93,022,362 B rebuild) on the Series S with the EBOOT
  already at `D:\DevelopmentFiles\apps\Demon's Souls (USA)\PS3_GAME\USRDIR`:
  `static PPU execution selected lifted_functions=94017` → ELF loaded (2 PT_LOAD,
  entry 0x01916138) → HLE init → `[ppu] executing entry OPD=0x01916138` → real
  syscalls, cellSysmodule/cellGcm/SPURS tasksets + threads running. The full static
  recomp path works end to end.
- **Stop (the reported "crash"):** `[ppu] FATAL unimplemented NID=0xA121A224
  lr=0x00A314C4 tid=4; stopping (exit 4)` — fail-closed HLE dispatch, not a native
  crash. NID = `cellSpursTaskAttributeSetExitCodeContainer` (compute_nid verified
  = 0xA121A224), called right after `_TaskAttributeInitialize` on the HighGraphics
  thread (runtime log).
- **Fix:** setter added in `libs/spurs/cellSpurs.c` (+ header decl): 2-arg
  (attr, 128-byte container); validation order null 0x80410911 → alignment
  0x80410910 → backing 0x8041090D → revision≠1 0x80410902; stores container EA
  as guest BE64 at attr+0x40. Semantics adopted from upstream ps3recomp exit-code
  work (sp00nznet/ps3recomp#283 lineage, tekulvw draft PR #3). gen_hle_nids emits
  `ps3_hle_register(0xA121A224u, …)` (verified locally); gcc -fsyntax-only,
  ci_check, preflight 19/19, pytest 30/30 green.
  **Verified: run `48588599445` (head `6102da3`) all 4 jobs green** — new package
  `xbox-rolling` → `DemonSoulsXbox.msix` **94,557,119 B** (mode full-static-ppu-spu;
  grew ~1.5 MB with `/Z7`+`/DEBUG`).
- **Known-next (deliberately NOT stubbed — fail-closed stays the oracle):**
  `cellSpursTaskExitCodeGet` (0x13AE18F3) / `TryGet` (0xE717AC73) and container
  binding inside `CreateTaskWithAttribute` (upstream draft PR #3 — needs
  ppu_ldarx/ppu_stdcx helpers this vendor lacks). If the game imports them next,
  the FATAL line names them; adopt upstream then.
- **Build speed (skill CI rule 23):** sccache 0.21.0 installed by direct download,
  `SCCACHE_DIR` persisted via `actions/cache@v4` (cross-branch restore key),
  `CMAKE_*_COMPILER_LAUNCHER=sccache`, `/Z7` (never `/Zi`) + linker `/DEBUG`
  (rule 26 — PDBs for .dmp symbolication, task 3a). Expectation: the run carrying
  this change still pays ~1 h (cold cache); every later full build should collapse
  to unchanged-TU cache hits + link/pack. A `sccache --show-stats` step records
  hit-rate evidence each run. **Measured:** the sccache-carrying run
  `48588599445` took **1 h 37 m** total (16:06:50→17:43:32Z) — cold cache + first
  `/Z7` build + cache upload; the cache is now saved, so subsequent full builds
  should be link/pack-dominated. **Verified:** the next full build `48625207713`
  (commit `4c38aa1`) completed the whole run in **19 m 06 s** (19:11:43→19:30:49Z)
  — uwp-build job 18 m 21 s, Build (compile+link) ≈ **12 m 20 s**, vs ≈97 m cold:
  warm-cache sccache proven. The `Show sccache stats` step ran; its text needs the
  job-log channel (EOF-blocked), so step/job timings are the available evidence.
  Two earlier
  attempts died inside the new install step itself (IWR variant `48582571015`,
  non-flat zip `48586354851`) — fixed via the workflow's curl pattern +  recursive exe locate.

### 5.5 Second boot stop (2026-12-10): NP invitation-count NID — fix green (run 48625207713)

- **Evidence (user console run, package `48588599445`):** much deeper boot — first
  lifted SPU workload dispatch, **first RSX flip → present**, `milestones=0xF`,
  `ds_boot: healthy for 15 s` (crash guard disarmed), cellPadInit, cellAudio
  XAudio2 master+source voices started (hr=0), flashATRAC.pic ENOENT (expected),
  cellNetCtl init offline, cellSysmodule SYSUTIL_NP22, sceNp Init, matching2
  offline, ManagerRegisterCallback, `ManagerGetStatus() -> OFFLINE` — then
  `FATAL unimplemented NID=0xAF505DEF lr=0x00E491C4 tid=1` (≈40,790 s uptime).
- **ID:** `sceNpBasicGetMatchingInvitationEntryCount` — two independent public NID
  tables agree (`clienthax/Ps3GhidraScripts` data/nids.txt, `zecoxao/sce_symbols`);
  our `compute_nid` reproduces the NID exactly; the DemonSoulsNX port doc cites
  the same call site (0x00E491C4) and fakes CELL_OK for it + 0x36D0C2C5 — "the
  game goes on to its title screen past both".
- **Fix:** sibling list-count pattern (null → `SCE_NP_BASIC_ERROR_INVALID_ARGUMENT`;
  offline → write 0, `CELL_OK`; no sceNpBasicInit required) in
  `ps3recomp/libs/network/sceNpBasic.c` + decl in `sceNpBasic.h`. The rest of
  that RPCS3 call sequence (`GetNpId`, `GetOnlineName`, `GetAvatarUrl`) already
  exists in this vendor — verified, untouched.
- **Gates:** gen_hle_nids emits `ps3_hle_register(0xAF505DEFu, …)`; gcc
  `-fsyntax-only` OK; `xbox/ci_check.py` OK; preflight 0 issues; pytest 30+16 green.
- **CI green:** run `48625207713` (commit `4c38aa1`) all 4 jobs success;
  `DemonSoulsXbox.msix` **94,557,339 B** (release body: Commit `4c38aa1`,
  workflow run 48625207713) — install this package; boot should now pass NP
  init (the rest of that RPCS3 call sequence was verified already present).

### 5.6 Third boot stop (2026-12-10): SPURS queue detaches — fix green locally

- **Evidence (user console run, package `4c38aa1`):** the `0xAF505DEF` fix held —
  boot passed NP init, `healthy for 15 s` (guard disarmed), `milestones=0xF`,
  first RSX flip → present, XAudio2 up; the game then loaded assets (DCX magic
  reads, hdd1 cache opens) and stopped at
  `FATAL unimplemented NID=0x73E06F91 lr=0x00C98A9C tid=6` — tid=6 is the
  game's **`Core.Res.Decompressor`** thread.
- **ID:** `cellSpursLFQueueDetachLv2EventQueue` — three sources agree
  (`n-delic/decompdecomp` nids.json, `JonathanDC64/Soulbrandt` docs, the
  `Grey0ne-dev/demons-souls-switch` boot plan); `compute_nid` reproduces both
  NIDs exactly. All eight queue functions this title imports are now present
  (Soulbrandt's LLE-only list `011EE38B,1656D49F,8A85674D,73E06F91,082BFB09,
  E5443BE7,039D70B7,91066667` maps onto this vendor one-for-one).
- **Fix:** both family detaches added in `cellSpurs.c` + decls in `cellSpurs.h` —
  `cellSpursLFQueueDetachLv2EventQueue` (0x73E06F91) and, pre-emptively,
  `cellSpursQueueDetachLv2EventQueue` (0x039D70B7, the same list's eighth,
  certain to be imported next). Contract mirrors this file's Attach stubs:
  the attach binds no lv2 queue, so detach unbinds nothing, never writes the
  line (+0x20 stays as the SPU side owns it) and answers `CELL_OK` — the path
  hardware gives after a successful attach (libsre trace on this title: 202
  init/attach pairs, 201 detaches). Oracle: Soulbrandt PR #249 `spurs_lfq_
  detach` (their attach does create the lv2 events; ours does not, so their
  port-clear has nothing to clear here).
- **Gates:** gen_hle_nids emits both `ps3_hle_register(0x73E06F91u, …)` and
  `(0x039D70B7u, …)` (83 handlers); gcc `-fsyntax-only` OK (no new warnings);
  `xbox/ci_check.py` OK; preflight 0 issues; pytest 30+16 green.
- **CI green:** run `48632514177` (commit `a437d1c`) all 4 jobs success,
  uwp-build 20 m 22 s (warm sccache again); `DemonSoulsXbox.msix`
  **94,556,367 B** (release body: Commit `a437d1c`, run 48632514177) —
  install this package.

### 5.7 Optimisation phase opened (2026-12-11): game renders —4 issues triaged

- **Evidence:** user run (logs `ds_boot.log-5` / `ds_runtime.log-5` + two
  screenshots): the game boots to the Maiden-in-Black intro and the Create
  Profile screen; saves/edat decrypt; audio at real-time cadence. User
  reports: (1) no performance display on screen, (2) not full screen,
  (3) <1 fps, (4) graphics glitches in the character maker.
- **Diagnosis:**
  - (2) confirmed from screenshots: 720p content top-left (~2/3 of the
    screen). Mechanism: the per-draw D3D viewport takes the guest's rect
    (0,0,1280,720 = its surface clip) on the 1920x1080 swapchain; x/y
    posscale is identity, so that rect IS the frame's screen placement.
  - (3) needs measurement — the backend's `[PERF]` buckets (tex / vtx /
    render_frame / prepass[srv|pso] / guest, PSO MISS counts) existed but
    were env-gated off, so no run has carried them.
  - (4) `[FP] PSO FAIL (fp=0x014B4A01, hr=0x80070057 E_INVALIDARG)` during
    the character-maker phase — that guest fragment program's pipeline state
    is rejected every attempt; its draws are the visible corruption.
  - (1) the D2D overlay exists only pre-launch (released when the game
    starts); the backend has no HUD path yet.
- **Shipped in this build:** (a) fullscreen — display-target viewports scale
  by swapchain/surface (1.5x here; both 16:9, no distortion; sub-viewport
  passes such as reflections scale proportionally; offscreen targets keep
  guest pixels); (b) PSO-fail diagnostics — full state recipe logged
  (cap 64) plus the first 8 failing translations dumped as `fp_fail_NN.hlsl`;
  (c) `PERF` defaults ON so every future log carries `[PERF]` lines
  (`PERF=0` restores the old behaviour).
- **Next:** on-screen HUD (fps + the [PERF] buckets) on the backend present
  path; then fix whatever the breakdown names as the frame cost; root-cause
  the E_INVALIDARG from the dumped HLSL.

### 5.8 Miss-storm fix + HUD (2026-12-11): log-6 root causes closed

- **Evidence (log-6, `[PERF]` ×247 flowing after `ece7501`):** menus
  25–29 fps with `guest 98%`; gameplay **0.16–0.21 fps** with
  `render_frame 96–100%`, **`pso` 50–63 s per 20-frame window** and
  **1654–2160 PSO MISS per 20 frames (~83 recompiles per frame)**,
  hashed 4.9–6.4 MB/20f — every gameplay frame re-ran ~83 full
  decompile+D3DCompile cycles. `[VP] pipeline ready` appears exactly once,
  so `vp_gen` is stable in steady state; the storm is cache **capacity
  plus FIFO**: at `VP_FP_CACHE=256` the gameplay working set exceeds the
  cap and the rotate evicts entries that are still drawing (menus fit and
  miss nothing — same code path). The `[FP] PSO FAIL` recipe is identical
  across all 64 (capped) hits (`fp=0x014B4A01 hr=0x80070057 nrt=1
  rtfmt=28 … uhash=558964F6`): D3DCompile succeeds, so
  `CreateGraphicsPipelineState` rejects the pair — static analysis points
  at resource bindings: the decompiled PS declares/samples units from a
  16-unit field while `vp_root_sig` covers t0–s3 only (a sample at unit
  ≥4 ⇒ E_INVALIDARG ⇒ no cache insert ⇒ recompile every frame ⇒ the
  draw falls back to `vpso` = the visible glitch).
- **Shipped in this build:**
  1. **PSO cache LRU + 4x size:** `VP_FP_CACHE` 256→1024, `last` LRU stamp
     on hit/insert, least-recently-hit eviction (releases the evicted PSO);
     `[PERF]` line gains `fp=<entries>` to watch capacity next run.
  2. **HUD (issue 1):** new `ps3recomp/libs/video/rsx_hud.c` + `rsx_hud.h`
     draws FPS / PSO-miss / guest% into the frame at present time (hooked
     after `guest_fb_present(fi); composite_present(fi);`, still in
     RENDER_TARGET, before the PRESENT barrier). Own heap/root-sig/PSO/VB,
     lazy init, `HUD=0` disables (default on). Text comes from
     `rsx_hud_font.h` — baked offline by `tools/gen_hud_font.c` (gcc +
     `libs/font/stb_truetype.h` + `Assets/fonts/SourceSans3-VF.ttf`), so
     the package loads no TTF at runtime.
  3. **PSO-fail self-diagnosis:** on failure the backend now logs
     `[FP] PSO FAIL tex-units=0x…` — the mask of texture units the
     translated program actually samples (source declarations don't count:
     all16 are declared either way). Bits ≥4 confirm the root-sig theory
     from the log alone, no console file pull needed.
- **Gates:** added-line paren/brace balance (net 0 vs HEAD); `ci_check`,
  preflight, pytest, `gen_hle_nids` as usual; D3D12 C compiles only in CI.
- **Next:** read the next log's `tex-units` mask — if ≥0x10, widen
  `vp_root_sig` (SRV table + sampler tables to 16, per-draw window 4→16,
  defaults for unbound units) and re-test the character maker; re-measure
  `[PERF]` `fp=`/MISS after the LRU change (target: gameplay misses ≈ 0
  after warmup). Ask the user to confirm issue 2 (fullscreen) is resolved.

### 5.9 Log-7: fullscreen confirmed; HUD compile bug + unit-4 root cause

- **Evidence (log-7, run with `0009ed5`):** user confirms **issue 2
  (fullscreen) solved** — the §5.7 viewport scaling works. Remaining:
  (1) HUD absent — `[HUD] D3DCompile(ps_5_0) failed ... X3503: 'main':
  function return value missing semantics` (the HUD pixel shader entry
  lacked `: SV_Target`, so init failed and the HUD disabled itself);
  (4) character-maker glitch — **`[FP] PSO FAIL tex-units=0x1B`** =
  units 0,1,3,**4** sampled,4601 fails/run: the decompiled PS samples
  t4 but `vp_root_sig` covered t0–s3 only → `CreateGraphicsPipelineState`
  E_INVALIDARG every attempt → no cache insert (per-draw recompile) →
  fallback `vpso` (wrong shader = the visible glitch). Issue 3 is only
  partly better: menus 27–30 fps at **0 MISS / fp=12** (the LRU cache
  works where the working set fits), but the FAIL storm keeps gameplay
  windows at 0.14–0.42 fps with 566–1890 MISS (fp=38).
- **Shipped in this build:**
  1. **HUD fixed:** `: SV_Target` on `rsx_hud.c`'s PS entry (one line;
     the init-failure path did its job — logged once, no retry storm).
  2. **16-unit texture path (the #4 fix):** root signature widened
     (SRV table t0–t15, sampler tables s0–s15, 19 root params — root
     cost 19 DWORDs, well under the 64 limit); per-draw SRV window
     4→16 (`SRV_HEAP_SIZE`, `d*16` fill/bind strides); draw record
     `tex/tex_rt/tex_ds[16]`, `cur_texs[16]`, capture loops ×3,
     `SET_TEXTURE` gate `unit<16`, cube-mask/retarget loops, ds-touch /
     ds-convert / RT-transition loops, sampler bind loop, `samp_bound[16]`
     — unbound units get the existing null-SRV / default-sampler path.
     Texture uploads for units 4–15 ride the same `vp_upload_tex_slot`
     (VP_TEX_SLOTS=192, frame-evicted).
  3. **Log hygiene:** the now-unconditional `tex-units` line is capped
     at 16 (`PS3_LOG_FIRST`); the stale "t0-t3" comments updated.
- **Gates:** net added/removed paren+brace balance 0 vs HEAD; ci_check,
  preflight, pytest, gen_hle_nids green (D3D12 C compiles only in CI).
- **Next:** console run — expect `[HUD] initialized` + visible FPS
  overlay, **zero** `[FP] PSO FAIL`, character maker correct; gameplay
  `[PERF]` MISS should collapse to warmup-only (menus already 0). If a
  PSO still fails, the recipe + tex-units line now carry the cause.

### 5.10 Log-8: PSO-fallback cause disproved; HUD detail + VP diagnostics

- **Evidence (log-8, run with `7cd2d50`, 5 screenshots + video):** user
  verdict — "FPS is good" (menus 40–45, `0 MISS`, `fp=108`), HUD visible
  but "need more details", fullscreen fine, **character maker still
  broken and visually unchanged from log-7** → **`[FP] PSO FAIL` = 0 in
  log-8, so the fallback-as-visual-cause theory is disproved**; the
  breakage is elsewhere (silent VP decompiler skips and wrong vertex
  layouts are the open leads; record-time constants, index runs, input
  ATTR layout and o[]→TEXCOORD mapping were audited and are correct).
- **Fix/enabler:** HUD now prints FPS+frame ms, guest%/pso/miss/fp,
  tex calls+time/draws/verts, render ms and resolution (4 lines, new
  stats fields in `rsx_hud_stats`). Vertex diagnostics default ON:
  `vp_attrs_dbg` dedupes by layout signature (mask+stride+offset,
  `VP_ATTRS=0` to disable) and is called from `set_vertex_attribs` so
  every draw path reports; `vp_get_vs` logs `[VP] decompile FAIL` (was
  silent → draw fell back to the 2-instruction primary VS = exploded
  mesh); the decompiler prints skipped op counts and the exact
  unhandled vec/scalar opcode ids (was `(void)`-discarded).
- **Gates:** balance deltas vs HEAD 0; ci_check, preflight, pytest
  30+16, gen_hle_nids 83; gcc -Wall clean for decompiler + guarded TU.

### 5.11 Repo public by owner decision; three public-repo gates removed

- **Context:** the private Actions-minutes quota ran out mid-run (runs
  48822766538+ got no runners:2–5 s instant failures), so the owner
  flipped `youdedend/DemonSoulsXbox` to **public** (free minutes) and
  directed: keep it public, start the build. The repo was private for
  every earlier full build.
- **Change (owner-authorized, documented inline):** three gates that
  fail-closed on public repos now proceed with a notice instead —
  (1) `uwp-port.yml` "Enforce private storage" no longer
  `core.setFailed`, (2) the publish script no longer returns before
  uploading the rolling release, (3) `prepare_recomp.py`
  `download_private_release` no longer raises on a public repo. Test
  updated: public repo proceeds to the release asset checks (still
  requires published release + exactly one `EBOOT.elf`).
- **Gates:** ci_check, preflight PASSED, pytest 30+16, YAML parses.
- **Result:** run **48876728747** green **4/4** (uwp-build,
  host-regressions, host-boot-smoke, **Publish ✓** — the first publish
  since the repo went public); msix **94,558,926 B** @21:52 UTC replaces
  the `d15c1e8`-era asset. The `private-eboot` release (28,222,408 B,
  published) was restored by the owner after the first attempt failed at
  "Select recomp sources" (release not found). Auto-issues #47/#48 were
  closed once the token's issue-write was re-verified (the old "cannot
  write issues" note was stale).

### 5.12 Log-9: load profile measured; VPFB heuristic retired; diagnostics gaps closed

- **Evidence (log-9, build `291d6ad`):** HUD's four detail lines work
  (user-visible); graphics "a bit better" (right class-preview knight now
  correct, center character preview still flesh-garbled; gameplay has
  floating gray shards); **load long**. Measured: launch→first flip
  10.5 s (fine); the slow phase is **~50 s at ~9.8 fps with guest=100%**
  (PERF windows at lines 673–6214) plus content hitches where fp jumps
  13→62→99 (cold PSO compiles) — guest-bound, PS3-class, root cause not
  yet isolated → SPU pool stats added (below). No `[VP] decompile FAIL`,
  char-maker VSs compile (slots 4/5 = 67/72 instrs); layouts where
  visible are uniform (stride 32, f32 xyz + f32 uv).
- **Fixes:** (1) **VPFB garbage-projection heuristic default OFF** —
  log-9 showed 6+ draws/frame with legitimate `c00=300` getting their
  constants c0–c3 replaced by vkcube's hardcoded projection (exploded
  geometry); `VP_FIXPROJ=1` forces, `VP_FIXPROJ_AUTO=1` restores the old
  auto behaviour. (2) `vp_attrs_dbg` signature now includes the fp —
  the arena reuses vertex addresses across scenes, so offset-only
  dedupe hid every layout after the menus (log-9: zero VPATTR past
  line 6120). (3) HUD `vtx` line: perf counters added to the indexed
  cont path (showed 0k — it never counted). (4) SPU pool health:
  `[spu] async dispatches/pool_hit/pool_miss` aggregate every 500
  dispatches (load investigation). (5) decompiler summary message made
  neutral (the "cond" counter is predicated-ops, stores are
  condition-emitted).
- **Open:** char-maker center preview (issue 4) — no root cause yet;
  next log carries per-fp layouts + SPU stats.
- **Gates:** balance vs HEAD 0; ci_check, preflight, pytest 30+16,
  gen_hle_nids 83; gcc -Wall for host TUs.

### 5.13 Direct-boot option + L3+R3 in-game menu; VPFB heuristic restored

- **Owner requests (2026-12-12):** (1) an option to run the game directly
  (skip the launcher at startup, persisted); (2) an in-game menu on
  **L3+R3** (XInput LEFT_THUMB + RIGHT_THUMB) that turns that option off.
  The DSU/jadex item from the same message was withdrawn by the owner
  ("meant for another agent") and is out of scope.
- **Direct boot:** `PortSettings.directBoot` persisted as `direct_boot=`
  in settings.ini; new **"Boot Directly" row appended at index 17** of
  Options (deliberately appended: AdjustSetting cases 0–16, the
  `settingsFocus_` clamp and the Select() browser/clear indices are
  index-bound — the test's row count moved 17→18). After Frame 1 loads
  preferences and scans, `XboxShell::Run` calls `begin_launch()` straight
  away when the option is on and the scan is Ready — the launcher never
  shows. `UiModel::DisableDirectBoot()` returns true only on a real
  change so the shell persists exactly once.
- **In-game menu:** the chord is detected in `cellPad.c`'s
  `pad_poll_xinput` (hold both thumbs ≥600 ms on the pad behind port 0).
  State lives in the new dep-free header `ps3recomp/libs/video/rsx_menu.h`
  (`g_rsx_menu` + `g_ds_menu_direct_boot_off_request`), written by
  cellPad (host + UWP TU) and drawn by `rsx_hud.c` (Windows TU; two rows
  under the stats: "Turn off direct boot" / "Close"). While the menu is
  open every port feeds the guest a **neutral pad** (buttons, sticks,
  triggers, pressures) so menu presses never reach the game; the chord
  itself is stripped from the game's L3/R3 too. Nav = D-pad rows, A
  confirms, B closes. Confirming row 0 raises the request flag; the
  **shell's frame loop** applies + persists it (no file IO in cellPad,
  settings.ini stays the single source of truth; effective next launch).
  A 5-case behavioural harness (chord timing, strip, neutral mask, nav,
  row actions, port-0-slot scoping) passes locally; cellPad's XInput
  section is Windows-only, so CI (clang-cl) remains its compile oracle.
- **Graphics (log-10 follow-up):** the owner tested build `45c1c6a`
  (VPFB heuristic OFF) and reported **more graphic glitches** than log-9
  (ON, "a bit better") — the heuristic is therefore **restored ON by
  default** (`apply = (garbage && uses_c03) || VP_FIXPROJ`; the
  `VP_FIXPROJ_AUTO` switch is dropped). Legitimate `c00=300` clobbering
  remains a suspect for the leftover glitches — position dumps help
  separate the causes: **`VTX_POS` now defaults ON, once per fragment
  program** (first fetched position per fp; `VTX_POS=<N>` caps,
  `VTX_POS=0` disables — same console-no-env rule as VP_ATTRS).
- **Log-10 analysis (context):** SPU pool hit ≈99.3% (threading not the
  load bottleneck); the ~39 s slow phase (fps≈10, guest 100%) plus PSO
  hitches (fp 16→63, 86→104) still account for the long load; VPFB-off
  confirmed (0 lines); no FAILs; VPATTR still stops early (arena offset
  reuse + the same fp defeats the per-fp key; divider_op=12 < 24 cap so
  not cap-limited).
- **Gates:** ci_check PASSED; preflight PASSED (0); pytest 30 passed +
  16 subtests; `g++ test_ui_model` 184 checks PASS (row count 18);
  chord harness 12/12; header/global harness PASS; strip-code balance
  0/0 vs HEAD on all seven files; gen_hle_nids 83.

## 6. Hardware Test Log

- **2026-12-10 · build-only, no console contact:** crash-handler fix build `d9694fb`
  green on CI `48472256954` (all four jobs); agent-side deploy + §8 procedure blocked
  in the sandbox (egress/no-address evidence in §8's execution-status note) — console
  run still pending.

- **2026-12-10 · Series S · build bracketed ∈ {1652197, 465f99b}** (log lacks `[telemetry]` lines
  that ≥660c62f must emit; has guard-before-setup that <1652197 lacks) · dry-run Launch #1 PASS
  end-to-end; Launch #2 blocked silently at the one-shot guard (log ends at `launch requested`).
  Diagnosis + fix in §5.1 — **fix not yet re-verified on console.**
- **2026-12-08 · Series S · `19fc65d`** · complete hardware dry-run PASS, overlay recreated,
  no device removal (`xbox/tests/PPU_MILESTONE_RESULTS.md`).
- **2026-12-08 · Series S · `df9ab29`** · XAudio2 init hardening verified
  (`xbox/tests/XAUDIO2_FIX_RESULTS.md`).

## 7. Termination-Path Audit — every way this process can die (task 2)

Question answered: which paths kill the process **without writing a boot-log line**?
(Playbook `logging-and-diagnostics.md` §1: no silent failures.)

| Death path | Was it silent? | Disposition |
|---|---|---|
| SEH fault before the first Launch press | **YES** — `SetUnhandledExceptionFilter` installed only in `begin_launch` (now `XboxShell.cpp:1463`) | **FIXED**: installed in `wWinMain` `:1964` |
| `abort()`/SIGABRT before the boot worker starts | **YES** — `signal(SIGABRT,…)` only in `run_boot_thread` (now `:1493`) | **FIXED**: installed in `wWinMain` `:1965` |
| CRT invalid parameter → `0xC0000409` fail-fast (bypasses any SEH filter) | **YES** — default `_invoke_watson` (the exact code `AGENTS.md` records from an earlier session) | **FIXED**: logging handler `:427`, installed `:1968` |
| CRT purecall → fail-fast | **YES** | **FIXED**: logging handler `:422`, installed `:1967` |
| `std::terminate` (uncaught C++ exception on a thread with no catch) | default → abort; pre-launch silent | **FIXED**: logging handler `:417`, installed `:1966` |
| `new` OOM → `bad_alloc` | no — `wWinMain`/`Run`/boot-thread `catch`es log it; the new terminate handler backstops threads without one | covered; no new handler (smallest change) |
| guest `exit()` — `ppu_loader.cpp` :3056/:3086/:3605, `ppu_hle.cpp` :788, `cellSysutil.c` :798/:825, `sysPrxForUser.c` :175→:201, `cellGameExec.c` :61→:68 | no — each logs before `exit()` (`ds_boot_log_c`/`printf`) | verified, no change |
| `abort()` at `spu_coherency.c` :156/:158/:339, `spu_workload.c` :387/:542/:1350/:1352/:1478, `cellFiber.c` :228/:229/:286 | the site itself writes no line, but the SIGABRT handler (now armed from `wWinMain`) writes `[crash] CRT abort/SIGABRT requested` | covered; per-site context is a residual, documented |
| shell `TerminateProcess` `:1488` (boot-thread FATAL) and `:1534` (after SEH filter) | no — log first | verified |
| `rsx_null_backend.c:42` `TerminateProcess(0)` 3 s after window close | desktop-only: under `PS3RECOMP_UWP` the D3D12 `d3d12_wndproc` (which arms it on `WM_CLOSE`/`WM_DESTROY`) is not compiled — the UWP branch of the `#ifdef` (`rsx_d3d12_backend.c:680-750`) has no HWND/wndproc | out of scope for UWP |
| OS kills: PLM suspend/kill, OOM/quotas, watchdog | **inherently app-log-blind** — no in-process code runs | sink 3: Device Portal crash dumps (§8) |
| `__fastfail` from heap corruption / other UCRT internals | uncatchable by design | sink 3 (§8) |

**Fix (smallest change, same discipline as the §5.1 guard fix):** three handlers
added right after `boot_seh_filter` (`xbox/XboxShell.cpp:411-434` — terminate /
purecall / invalid-parameter; each writes a `bootlog` FATAL then `abort()`s, which
runs the SIGABRT path), and the full five-piece set installed in `wWinMain`
immediately after `bootlog("ds_boot: wWinMain")` (`:1964-1968`) — before the first
statement that can fault. The pre-existing installs in `begin_launch`/`run_boot_thread`
stay (idempotent, same function pointers). `ps3_stdio_init`'s later install chains to
them via `s_prev_filter`/`s_prev_abort` (`ps3recomp/runtime/platform/ps3_stdio.c:78-91`,
:144-145) — and on UWP it never gets there anyway (`PS3_STDIO_UNBUFFERED=1` early
return, `:113-118`). `<exception>` include added for `std::set_terminate`.

**Gates (2026-12-10):** `test_startup_logs.py` PASS — new block asserts all five
installs occur inside `wWinMain` before `int rc = 0;`; `xbox/ci_check.py` PASS
(incl. 42/42 crash-stdio); preflight scorecard 19/19 PASS; `git diff --check` clean.

## 8. Crash-vs-No-Crash Settlement Procedure (task 1) — run on the console

> **Execution status 2026-12-10 (attempted from the agent sandbox — BLOCKED):**
> - **Build: DONE.** CI run `48472256954` (head `d9694fb`, the crash-handler fix)
>   `conclusion=success` (5m40s); jobs `host-boot-smoke`/`host-regressions`/
>   `uwp-build`/`Publish rolling Xbox Pre-release` all success; run artifacts
>   `uwp-release` (6,389,732 B) + `uwp-diagnostics` (2,732,402 B) exist per the
>   Actions API.
> - **Deploy + procedure: NOT RUNNABLE from this sandbox** (three independent
>   evidences): (1) no console address or portal credential exists anywhere in
>   the workspace or environment (grep for `11443`/`XBOX_IP`/portal config → only
>   this file; `env` → nothing); (2) network egress is restricted —
>   `curl https://example.com` → `SSL_ERROR_SYSCALL` (blocked), and any
>   `:11443` endpoint times out (`curl https://192.168.0.1:11443` → exit 28),
>   so a LAN Device Portal is unreachable by construction; (3) even GitHub's
>   own artifact bytes cannot be pulled in — `gh run download` → EOF on
>   `productionresultssa1.blob.core.windows.net`, `gh release download` → EOF on
>   `release-assets.githubusercontent.com` (both non-whitelisted hosts).
>   Rerun paths also refused: `gh run rerun` → "cannot be rerun",
>   `gh workflow run` → HTTP 403 (integration lacks workflow scope).
> - **Therefore the three alive/gone answers, the Crash data pane result, any
>   `.dmp`, and the five LocalState pulls are UNAVAILABLE from here and were
>   NOT fabricated (§0b).** §8 below is the ready-to-run procedure; execute it
>   on a machine that can reach the console (steps 1-7), or paste the results
>   back and the next session continues at §9 step 1.
> - **Provenance note:** the rolling release asset `DemonSoulsXbox.msix`
>   (6,396,387 B) was created `2026-12-10T04:36:49Z` inside the *docs* run
>   `48472233535` publish window (04:36:40–04:36:53), i.e. from `3eb6aef` —
>   **without** the handler fix; the fix build's own publish had run earlier
>   (04:34:14–04:34:32). **Resolved:** run `48475196942` (head `48b5a7d`,
>   `d9694fb` is an ancestor; tree contains `boot_terminate_handler`) published
>   04:58:03–04:58:14 → asset refreshed to `DemonSoulsXbox.msix` 6,396,463 B
>   (`created_at 04:58:11`, inside that window). Every push to this branch
>   re-publishes its mode's channel (`xbox-dryrun` for hardware-dry-run builds,
>   `xbox-rolling` for `ci-private-full-build:` builds — separated after the
>   `48504024215` clobber).


The app's own log cannot settle whether the process also crashed (user, 2026-12-10).
The independent source is the **OS-written crash dump**: Device Portal crash-dump
collection is performed by the console's OS, outside the process, so it witnesses a
death even when the app flushed nothing (playbook `logging-and-diagnostics.md` §1
sink 3 + §4 retrieval map; `dbghelp`/`MiniDumpWriteDump` cannot load in AppContainer,
so this is the *only* minidump source — `xbox_boot_log.h:115-116`). Microsoft names
the exact UI: the **Crash data page** — Crash data pane = "set the type of crash
dump to collect for the console", Crash dumps pane = "view any collected crash dumps"
(https://docs.xbox.com/tools/tools-console/wdp/windows-device-portal-on-xbox-crash-data).

**Enable (once):**
1. Open `https://<xbox-ip>:11443` (self-signed cert → Continue; Basic auth if enabled).
2. **Crash data** page → **Crash data** pane → set the crash-dump type so the console
   collects dumps (minidump).

**Reproduce — record alive/gone at each step (the observation is itself evidence):**
3. Fully quit DemonSoulsXbox from Dev Home (do not leave it suspended); reopen it and
   sit on the Home screen **without pressing A**; wait ~10 s → alive / gone?
4. Press **A once** (dry-run #1; the log ends with `Hardware Dry-Run PASSED`) → alive / gone?
5. Press **A a second time** (the launch the one-shot guard rejects) → alive / gone?

**Pull:**
6. **Crash data** page → **Crash dumps** pane → download any `.dmp` for the package.
   An empty pane is a finding too — report it as "no dumps listed".
7. Logs — Device Portal **File explorer** → the package's `LocalState` → download all
   five: `ds_boot.log`, `ds_boot_prev.log`, `ds_runtime.log`, `ds_runtime_prev.log`,
   `ds_boot_export.log`. Or scripted from the playbook:
   ```bash
   python3 /tmp/xbox-uwp-playbook/scripts/xbox_deploy.py \
     --host <xbox-ip> --user <portal-user> --password <portal-pass> --list
   # prints PackageFullName; then, per file:
   python3 /tmp/xbox-uwp-playbook/scripts/xbox_deploy.py \
     --host <xbox-ip> --user <portal-user> --password <portal-pass> \
     --pull-pfn <PackageFullName> --pull-file ds_boot.log --out ds_boot.log
   ```

**Paste back:** the three alive/gone answers (steps 3-5); whether any `.dmp` appeared
(and the dump itself if so — the `minidump` parser is installed in this sandbox and
can extract the faulting stack offline); the contents of `ds_boot.log` and
`ds_runtime.log`.

**Decision rules (playbook FAQ retrieval order, adapted):**
- **`.dmp` present** → it really crashed → task 3a: diagnose from the dump + log tail.
- **No `.dmp`, app alive after step 5** → no crash; the silent guard rejection was the
  whole story → task 3b: continue the port per §9.
- **No `.dmp`, app gone** → OS-side death (PLM/OOM/quota — app-log-blind by nature):
  check Dev Home → Manage app → memory, and confirm Dev Home settings →
  **"Treat UWP apps as games by default"** is ON (landmine #33: App Mode 1 GB vs
  Game 5,120 MiB; an OOM kill leaves no in-app line).

## 9. Next Steps

1. **Run §8 on the console and paste the results back** — settles task 1 and selects
   task 3a (crash diagnosis) or 3b (continue the port). While there, also confirm the
   §5.1 guard line `ds_boot: launch blocked -- one-shot dry-run already attempted …`
   appears after `launch requested`. **Status 2026-12-10: build for this is green
   (CI `48472256954`, head `d9694fb`; deploy attempted from the sandbox and blocked
   — evidence in §8's execution-status note); waiting on a console-side run.**
2. **Run the intake:** `python3 scripts/xbox_port_intake.py` → paste checklist into §1.
3. **Re-install the fixed full package and push past the first stop:** the first
   install (93,022,362 B) proved the full path — `lifted_functions=94017`, PPU
   dispatch `OPD=0x01916138`, cellGcm + SPURS tasksets live — then stopped
   fail-closed at missing NID `0xA121A224`
   (`cellSpursTaskAttributeSetExitCodeContainer`, §5.4), now fixed in
   `libs/spurs/cellSpurs.c` and **verified green: run `48588599445`,
   `xbox-rolling` msix 94,557,119 B (commit `6102da3`)**. Download it from the
   rolling release, install over the old one (EBOOT already in place on
   console), and re-test. Capture `ds_boot.log` + `ds_runtime.log` again — the
   next FATAL (if any) names the following missing NID.
4. **Clear the ALLOW_TEARING advisories** with `// xbox-audit-ignore` (desktop-only justification)
   or guards, once the UWP present path is confirmed tearing-free on hardware.
