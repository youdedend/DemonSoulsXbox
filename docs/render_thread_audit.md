# Render thread: shared-state audit (Round 5 groundwork)

Status: **audit and protocol only. The backend is NOT wired to the render thread yet.**
`DES_RENDER_THREAD` does not exist in the code, and default behaviour is unchanged.

Scope: `ps3recomp/libs/video/rsx_d3d12_backend.c` at `1526870`. `render_frame()` is at
lines 6808–8883. All counts are from `grep` over that file, not from a run.

## 1. What runs where today

Everything runs on the thread that calls the flip or clear handler. `render_frame()` is
called synchronously from three places: `d3d12_present` (clear boundary), `rsx_d3d12_backend_present`
(flip), and the batch path near line 12146. There is no render thread.

`render_frame()` also performs the per-frame reset at its tail (lines 8450–8457): it zeroes
`vb_offset`, `vp_vb_offset`, `vp_ib_offset`, clears `draws[].indexed` and `draw_count`, calls
`cbd_frame_begin()`, and flips `vp_parity`. Recording depends on all of these, so they have to move
with the bank when the work is split.

## 2. Shared state, classified

### 2a. Written by recording, read by render (must be banked or snapshotted)

| State | Recording writers | render_frame readers | Plan |
|---|---|---|---|
| `s_d3d.draws[MAX_DRAWS]`, `draw_count` | `d3d12_draw_arrays` (23 refs), `d3d12_draw_indexed` (4), `d3d12_clear` (3) | 36 + 43 refs | Two banks indexed by parity. |
| `s_d3d.vb_offset`, `vp_vb_offset`, `vp_ib_offset` | lines 9204, 9227, 9828, 10300, 10331 | 2 + 1 + 1 | Per-bank. Also reset by `rsx_d3d12_backend_present` (line 9098), a second reset site. |
| `s_d3d.vp_parity` | recording reads (lines 5333–5691, 10555, 10909) | render reads (7793, 7978, 8157–8208) | Flipped only by the producer. The render side gets the bank's parity as a parameter. Today the flip sits in `render_frame`'s tail (8457). |
| `s_d3d.current_rsx_state` (`const rsx_state*`) | 109 refs, includes `vp_get_vs` (11181, 11326, 11525) and `compile_vp` (2799) | 4 refs | **Pointer into live guest state.** The render side must read a snapshot, not this pointer. |
| `s_d3d.clear_color`, `s_last_clear_*`, `s_present_this_frame` | clear and flip handlers | `render_frame` | Snapshot into the job. |
| `vc_vb_used` / `vc_ib_used` (VCACHE arenas) | `vc_arena_frame_end` is called only from `render_frame` (8630) | render | The arena wrap is the drain point. |
| `s_vpg` (VP bank memo), `s_fpk_layout` (FP layout cache) | recording | none found | Recording-only. They stay on the producer thread. |
| `s_d3d.vp_vs[]` | `vp_get_vs` (2993, 3079–3083) | none found in `render_frame` | Recording-only. Eviction is safe as long as render never reads it. Confirm `vp_get_fp_pso` (render-only) does not read it. |

### 2b. Owned by render only (move with the consumer, no locking needed)

`off_rt_get`, `off_ds_get`, `off_rt_find`, `off_ds_find`, `off_rt_transition`, `off_ds_transition`,
`ds_convert`, `vp_get_fp_pso`, `vp_upload_tex_slot`, `srv_write`, `srv_pend_flush`, `srv_pend_hash`,
`srv_private_win`, `vc_arena_frame_end`, `cbd_frame_begin`, `rsx_capture_frame`.

Verified: the callers of each are inside `render_frame()` or its helpers. The exceptions I checked:
`off_rt_find` at 2723–2724 is inside `rsx_capture_frame`, which `render_frame` calls. `off_rt_find`
at 5810–5834 is inside `off_rt_get`. Recording does not reach the registry. Each claim should be
re-checked when the split is made, because helper call graphs are easy to get wrong.

### 2c. Diagnostic counters

`s_hud_*`, `s_perf_*`, `s_fs_*`, `s_srv_*`, `s_vim_*`, `s_vpg_*`, `s_fpk_*`, `s_vc_*`, `s_vdup_*`,
`s_gpx_*`, `s_flip1_n`, `s_draw_peak_win`. Written by both sides and read by the `[*]` print blocks.
Plan: each window's producer counters are snapshotted into the job, and only the consumer prints
them. Or they become per-thread accumulators that the producer sums at the window print. Either
way, no torn lines. This is not implemented.

### 2d. GPU lifetime

`wait_for_gpu()` and `move_to_next_frame()` use `s_d3d.frame_index`, `fence_values[]`, and
`fence_event`. These are shared today and must be owned by the consumer. The producer may only
write a bank after the consumer has finished the job that last used it (invariant I2 in
`rsx_render_pipe.h`). Whether the GPU has finished that job's uploads is a separate question
that `wait_for_gpu` answers. The protocol alone does not guarantee it.

## 3. Open items (not done)

1. **Result flow-back.** `render_frame` can return early on device loss, leaving `draw_count` set.
   `mark_flip_presented()` then depends on that. Under async execution the producer cannot see
   the result without a drain. Needs a per-job result field.
2. **`flip_batch_ready()` reads `draw_count`** on the producer. It must be evaluated against the
   bank being recorded, not the bank being executed.
3. **`current_rsx_state` snapshot.** The render side needs the fields it reads (VP constants,
   viewport, blend, etc.) copied per job. `render_frame` reads 4 direct references and calls
   helpers that read more. Not enumerated.
4. **Device verification.** Nothing here has run on Xbox. The harness covers the protocol only.

## 4. Protocol verification

`ps3recomp/tests/vp_index/render_thread_harness.c` (TSan clean, ASan/UBSan clean, mutant detected):
12,000 frames per configuration, random producer and consumer jitter, flip-holds, drains, 60
restart cycles, synchronous mode, and a negative control with the I1 wait disabled.

## Round 5: render-thread split (this commit)

Implemented in `rsx_d3d12_backend.c`:

- **Banks.** `FrameBank s_banks[2]` (static) holds `draws[]`, `draw_count`, `vb_offset`,
  `vp_vb_offset`, `vp_ib_offset`, `vp_parity` (== bank index), and `present_this_frame`.
  `BK` selects the consumer's bank while a job runs and the producer's bank otherwise.
- **Snapshot.** `RenderJob` holds a full copy of `current_rsx_state` (about 25 KB, `vp_ucode`
  included) and a texture snapshot. The render side reads only the copy (`CUR_RST`).
  This is wider than the four fields in the spec; a full copy is cheap and avoids missing a
  field the render path reads.
- **Textures.** The producer writes `tex_bound`, `tex_src_offset`, `tex_w`, `tex_h`, and
  `tex_gen` (bumped on each B8 bind). The consumer owns `tex_ready`, `tex_done_gen`, and
  `tex_res_w/h`. This replaces the shared `tex_dirty` flag, which had two writers.
- **Flow-back.** The consumer writes `presented` / `device_lost` into the job. The producer
  applies `mark_flip_presented()` in `rt_sync_flow()` (before `flip_batch_ready()` and before
  each submit). Flip globals are written only by the producer.
- **Drains (producer only).** VCACHE arena wrap (`vc_wrap_pending`); `vp_vs` insert/evict;
  `compile_vp`; the first legacy `vb` write each frame; RSX_CAP arm; shutdown
  (`rp_shutdown`).
- **Slot discipline.** Job k uses slot (k-1)&1. `rt_wait_slot` waits for job k-1 before the
  producer fills the slot.

Deviations from the spec and known gaps:

1. **Device loss drops the frame** in both modes. The old synchronous path kept the batch
   pending for a retry. A bank has already been handed off and reset by then, so the
   retry cannot be kept without a second copy. `[RTHREAD] render job N lost the device`
   is logged (rate-limited).
2. The clear-path reset that used to run after `render_frame()` is removed. The producer
   reset in `rt_submit` now covers it. One extra `vb_peak_sample()` and `vdup_frame_end()`
   call per clear is gone. This changes diagnostic counters and the `vdup` generation
   count, not the output.
3. Diagnostic counters (`g_gp_*`, `frame_count`, `s_lock_*`) still cross threads
   without atomics. They are not correctness-bearing. The backend is Win32-only and was not
   run under TSan.
4. The apso worker thread (pre-existing) is unchanged.
5. Nothing here has run on a device. The harnesses cover the pipe protocol only.

## Round 6: flip-number attribution (8c1dd01 regression)

On device, `8c1dd01` halved the presented rate (60 -> 30 fps). Cause: `mark_flip_presented()`
read the live guest flip counter at completion time. The guest had already moved to N+1
while job N ran, so flip N+1 was marked presented and the next flip was held.

Fix: `RenderJob.fc` snapshots `cellGcm_flip_request_count()` at submit. `mark_flip_presented(fc)`
marks the job's own flip. `s_last_submitted_flip` (producer-only) refuses to submit a flip
already in flight. A lost device clears it so the flip can be retried. In the synchronous
path the job completes inline, so `s_last_submitted_flip` is equivalent to the existing
`s_last_clear_presented_flip` guard and the behaviour is unchanged.

Verification: `render_thread_harness` section "Flip attribution" models the bookkeeping on the
real pipe. It checks that job N marks N, that a flip is not submitted twice in flight, and
that N+1 is not rejected. A live-counter negative control must be detected. The backend
itself is not run on Linux (Win32-only); it is covered by the Windows cross-compile.

## Round 7: [PPU-PROF] diagnostics and internal resolution scale groundwork

Question: on `3494779` the user's Xbox Series S report shows `main-loop-sleep` rising from 1.31 ms to 8.7–13.1 ms, Core 1 finishing about 10 ms early, and the bottleneck moving to the Guest PPU (~28–34 ms/frame). Round 7 adds measurement to confirm or refute that. It changes no guest behaviour.

**[PPU-PROF]** (`ps3emu/ppu_wait_prof.h`, `sys_ppu_thread.c`). Each guest wait point is wrapped as `ppu_wait_begin` / `ppu_wait_end(kind)`, with the original body unchanged: `sys_timer_usleep`, `sys_event_queue_receive`, `sys_mutex_lock`, `sys_cond_wait`, `sys_semaphore_wait`, `sys_lwmutex_lock`, `cellSpursWaitForWorkloadShutdown`, `cellGcmSetWaitFlip` (`flip_wait_ms`), and `ppu_gcm_pump`. Only the outermost wait on each thread is counted, so nested waits are not double-counted. A Windows-only thread prints once per 5 s window: CPU share of the main guest thread and of any worker above 5%, plus per-frame wall time in each wait kind (frames = guest flips in the window).
- Default on under `PS3RECOMP_UWP`, off on desktop. `DES_PPU_PROF=1` forces it on, `DES_PPU_PROF=0` turns it off everywhere.
- Open question this answers: UWP skips `timeBeginPeriod(1)` (`project/main.cpp`), so `Sleep(1)` in `cellGcmSetWaitFlip` may run at the ~15.6 ms default tick. The `flip_wait_ms` line tests that directly. Not yet verified on device.

**Internal resolution scale** (`libs/video/rsx_res_scale.h`, `rsx_d3d12_backend.c`). `DES_RES_SCALE` (fallback `LD_RES_SCALE`) is parsed and clamped to [1, 3], then logged once at backend init. The target rules match `rsx_live_draw.c`: a target is scaled only when it is 128 to 1280×720 and not a float readback. Shadow maps, tiny luminance targets and oversized targets stay 1x.
- **Not yet done:** the render-target, viewport, scissor, copy and present wiring. The backend creates all surfaces at guest size, so the scale is reported but has no visual effect. Deferred to a dedicated round, because it cannot be verified visually here.

Verification: `res_scale_harness` (181 checks, ASan/UBSan); `vcache_raw_harness` (47122); `fp_layout_harness` (870); `render_thread_harness` (222, TSan); `vp_index_harness` (negative control detected); zig Windows cross-compile of the 9 touched files plus the backend (no new warnings against `HEAD`); `xbox/ci_check.py`; `xbox_preflight_audit.py`.

## Round 8: GPU lifetime of recording banks (flashing geometry under DES_RENDER_THREAD=1)

Symptom (Xbox Series S, `a358d5a`): geometry shapes flash and explode in and out. Cause: the
CPU pipe (I1/I2) proves only that the render thread has finished a job. The GPU can still be
reading that job's bank. Each job's `ExecuteCommandLists` is queued on `cmd_queue` and runs
asynchronously, so bank `b` (used by job K-2) can be rewritten while job K-1's GPU reads run.
`move_to_next_frame()` waited only on the new swap-chain buffer's value, not on the job's
own work, so it did not gate the banks.

**Fix (`rsx_d3d12_backend.c`):**
- One monotonic fence sequence (`gpu_fence_signal`, `InterlockedIncrement64`). Every `Signal`
  on `cmd_queue` takes its value from it, so the completed value only moves forward. Before this,
  `wait_for_gpu_body` and `move_to_next_frame` signalled per-buffer values that could go backwards.
- `rt_run_job` signals after the job's whole `render_frame_body` (after its `ExecuteCommandLists`
  and Present) and stores `s_parity_fence[b]` before the pipe marks the job done. The signal also
  runs when the job returns early (device lost), so the value always exists.
- `rt_submit(seq)` calls `gpu_wait_parity(seq & 1)` before it resets bank `seq & 1`, the bank that
  job seq-1 used. The wait uses a producer-owned event (`s_prod_fence_event`), never
  `s_d3d.fence_event`. Steady state returns at once (job is 2 frames old). A stall is counted in
  `gpu_par_wait` on `[RTHREAD]`, along with the number of blocked waits.
- `move_to_next_frame` marks the buffer this frame used with a fresh value, then waits for the new
  buffer's previous value. When the index does not change (no Present), this matches the old wait.

**Audit of other resources written by the producer or the render thread:**

| Resource | Writer | GPU lifetime status |
|---|---|---|
| `vp_vb`, `vp_ib`, `vp_cb`, `vp_fpcb` | producer (recording), banked by `vp_parity` | Fixed by the per-bank fence. |
| `cbd` (VP/FP constant dedup) | producer, per bank, `cbd_frame_begin` resets cache state only | Safe: cache is CPU state, data lives in the banked `vp_cb`. |
| `vc_vb_arena` / `vc_ib_arena` | producer, bump allocation; wrap only in `vc_arena_frame_end` | Safe: the wrap calls `wait_for_gpu()` (full GPU drain) after `rp_drain`. Bump allocation never overwrites live data before the wrap. |
| legacy `vb` (`s_d3d.vb`, `upload_vertices_from_rsx`, `upload_quads_from_rsx`) | producer, **not banked** | Fixed by waiting for the latest job's GPU fence after the existing `rp_drain` guard. **Perf risk:** when a title uses this path every frame, the producer waits for the GPU of the previous frame. The `legacy_vb N` counter on `[RTHREAD]` shows how often. Banking it (per-bank halves) is the proper fix; it needs a capacity decision. |
| `srv_heap` draw windows (`DRAW_SRV_BASE + d*16`, `srv_write` / `srv_pend_flush`) | render thread, during job K | **CLOSED in round 9.** Draw windows are banked: `SRV_BANK_WINS = MAX_DRAWS + SRV_SPARE_WINS`, `SRV_HEAP_SIZE = DRAW_SRV_BASE + 2 * SRV_BANK_WINS * 16`. Every window index (`s_srv_cache`, `srv_pend_flush`, `srv_pend_equals_win`, `srv_private_win`, the execute-pass `gh.ptr`) goes through `srv_win_base()` with `s_frame_bank`. Job K writes only its bank, and bank `b` is GPU-fenced by `s_parity_fence[b]` before reuse. Render-target SRVs remain open (next row). |
| `srv_heap` render-target SRVs (`off_rt_get` writes `RT_SRV_BASE + i`) | render thread | Same class as above (open). Descriptor creation during `off_rt_get` is preceded by `wait_for_gpu()` only when the target is recreated. |
| `samp_heap` | init only (`CreateSampler`) | Safe: never rewritten after init. |
| RT/DS resources (`off_rt_get`, `off_ds_get`) | render thread | Safe for recreation: `wait_for_gpu()` runs before a resource is released or replaced. |
| VP / FP caches (`vp_vs`, `vp_root_sig`) | producer | Safe: `rp_drain` before compile writes; PSOs and root signatures are immutable once created. |

**Parity-fence harness** (`render_thread_harness.c`, `test_gpu_fence`): a simulated GPU queue with
random lag, using the same fence publish/wait order as the backend. At every bank write it checks
that job K-1 is complete on the CPU (`done >= K-1`) and on the GPU (`gpu_completed >= fence[b]`).
The GPU checks that each job still finds its seq in the bank it read. With the gate: 0 stale GPU
reads and 0 invariant violations over 12000 frames, threaded and sync. Negative control (gate
skipped): ~5-8 thousand stale GPU reads and invariant violations, detected.

Also fixed in the harness: `FlipW.hold` was a plain `volatile int` written by the main thread
without synchronisation (a real TSan race). It is now `atomic_int`.

**[PPU-PROF] fixes (`sys_ppu_thread.c`, `cellGcmSys.c`):**
- `frames=0`: the frame source was set only inside `cellGcmSetWaitFlip`. A title that never calls
  it left the count at 0. It is now set in `cellGcmInit`. The count is the guest flip counter
  (`cellGcm_flip_request_count`), and the first window rebases so the start is not counted.
- Per-thread lines: `main` and `HighGraphics` (tagged at guest thread entry) each print their own
  per-frame ms for usleep, flip_wait, evq, sync, spurs and gcm_pump. The all-threads line is kept
  and labelled as a background sum.

Verification: `render_thread_harness` (TSan x3 clean; ASan/UBSan clean; mutant detected),
`vp_index_harness`, `vcache_raw_harness`, `fp_layout_harness`, `res_scale_harness`, zig 0.17.1
Windows cross-compile with a fresh cache (touched files at `a358d5a` warning counts), `ci_check.py`,
`xbox_preflight_audit.py`, `test_xaudio2_backend.py`. Not yet verified on device.

## Round 9: draw SRV banks and DES_RES scaling status

- `srv_heap` draw windows: CLOSED (see the Round 8 table above). `vp_index_harness` passes (5,130,770 checks, 0 failures).
- `DES_RES` (Resolution row) is now read by the backend (`d3d12_res_scale`). Named 720p/1080p/1440p/4k map to 1.0/1.5/2.0/3.0. Auto or unset keeps 1.0x. Safe mode forces `auto`. `XboxShell::apply_quality_settings` no longer derives the scale from the quality preset, which would have set Series X Balanced to 1.5x by default.
- Scaled targets: RT and DS are host-sized with guest-keyed lookup, and the per-draw viewport and scissor are scaled and clamped. `res_scale_harness` covers the rect maths at 1.0/1.5/2.0/3.0 (262 checks).
- Still open for scaled targets (scale > 1.0 only, default unaffected): `fp_alpha.y` (WPOS window height) stays 0 and needs the host height; the copy and capture sites `ds_convert`, `RTT_SAVERT`, `guest_fb_present`, `subvp_capture`, and `screen_copy_capture` are not yet audited for guest-box versus host-resource mismatch. Treat `DES_RES` above 720p as experimental until these are checked on hardware.

## Round 10: copy-site audit at scale > 1.0 and DES_GAMMA status

Copy and capture sites that were open after round 9:

| Site | Source / destination | Result |
| --- | --- | --- |
| `ds_convert` | colour RT (`dr->tex_rt`) and DS (`off_ds[i]`) | **Fixed.** The convert draw covers the whole colour RT and samples the DS, so both need one host size. A pair that differs (a float colour RT stays at guest size while its DS is scaled) is skipped, logged once as `[DSCONV] skip`. Unscaled pairs are unchanged. |
| `RTT_SAVERT` | offscreen RT to readback | Safe. Uses host `r->w/h` for footprint, pitch and the saved BMP. Only the debug image is larger. |
| `subvp_capture` | backbuffer to subvp target | Safe. Source is the backbuffer (host size, never scaled). |
| `screen_copy_capture` | backbuffer to screen copy | Safe. Both sides are backbuffer size. |
| `guest_fb_present` | guest memory to backbuffer | Safe. Writes the backbuffer; its guest-side box is guest memory, not a scaled host resource. |
| `fp_alpha.y` (WPOS height) | per-draw constant | Still open for scaled targets. Stays 0 (host position). It needs the target's host height, which must be known at record time. |

DES_GAMMA: deferred. The only gamma pass is the picture-options present in `rsx_live_draw.c` (`ld_post_gamma`, `PS3_DISPLAY_GAMMA`). Under `PS3RECOMP_UWP` that file takes the no-op stub branch (`xbox/ci_check.py` checks this), so the Xbox present never runs it. The D3D12 present is a box or copy with no shader pass to hook. Adding one is a new root signature, PSO and swapchain pass. That is not low-risk, and it cannot be tested without hardware, so `DES_GAMMA` stays `live = false`.

HD texture packs (DES_TEXPACK): see `docs/texture_packs.md`. The bind path's texpack step is one branch on the indexed count, with no hashing or I/O when no packs are present.
