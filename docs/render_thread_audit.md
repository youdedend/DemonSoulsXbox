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
