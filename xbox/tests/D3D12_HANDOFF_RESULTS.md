# Series S launcher / RSX handoff regression fix

Hardware evidence supplied for `89755aa`: a ~3-second pre-frame scan, Frame 1
D2D EndDraw `0x8899000C`, then repeated wrapped-resource `0x887A0005` errors;
launch later encounters device reason `0x887A0007` and never reaches audio.
This patch is not hardware-verified; the next console run remains required.

## Corrected sequencing

- Resync the actual swapchain index at the RSX begin-frame callback, at the
  start of render_frame before selecting any allocator/fence/target, before
  each diagnostic frame, and explicitly after overlay Shutdown at handoff.
- Correct the overlay resource-state contract: record PRESENT -> RENDER_TARGET
  on the shared DIRECT queue, then acquire a wrapper declared RT -> PRESENT.
  ReleaseWrappedResources/Flush supplies the return to PRESENT. Simply changing
  the wrapper's InState without a real incoming transition would also be wrong.
  This follows Microsoft's D3D1211On12 sample's state/ownership sequence.
- Per-backbuffer allocators/lists are fenced after D2D Flush, before Present;
  allocator reuse and handoff wait for actual retirement, bounded to two seconds.
  UINT64_MAX is failure, never completion. A failed drain forbids handoff.
- Bootstrap Present is text-free. Packaged font streams load only after that
  Present; subsequent text requires the packaged collections and local-only
  fallback. Georgia/Segoe UI/Consolas resolution is removed from this path.
- Load no longer reads preferences or scans EBOOT roots. Run does that only
  after bootstrap Present succeeds, with an explicit ordering milestone.
- A failed overlay frame latches Ready=false and logs device reason once;
  no tight-loop wrapped-buffer recreation. The shell permits one recovery.

## Recovery / failure behavior

Recovery is serialized on the CoreWindow UI thread, before releasing the worker
and again via a bounded worker/UI preflight immediately before the three RSX
frames. DEVICE_RESET gets one rebuild, with the old overlay released first and
CoreWindow retained. Reset teardown performs no GPU wait, Flush or Unmap; it
releases the launcher startup uploads instead of leaking another ~250 MiB copy.
This explicit RESET recovery is intentionally narrower than normal desktop
teardown. It must be tested on SraKmd_arden; host mocks cannot prove driver safety.

HUNG/unknown removal is not destructed/recreated. Failed recovery, failed drain
or a second failure stops rendering and blocks launch. The dispatcher remains
alive, automatic LocalState/ds_boot_export.log export runs, and View can refresh
it even if the graphics UI is unavailable. No blind launch is allowed.

If loss races the UI preflight, test_frames checks health before submitting and
fails closed. RSX failure no longer short-circuits the independent XAudio2 and
XInput checks; overall dry-run still FAILS unless every stage passes. The shell
automatically exports the completed dry-run log before returning to Home.

## Playbook sync

Synced main `ba2dac5aa5760c08cffd4b6b6e3fb19ff2463bf4` (new rules 56–63).
Upstream audit script did not change in this sync. Local audit additions remain.
Gamepad enumeration is now event-cached instead of performed every ASTA frame.
Logging remains in LocalState, not synchronous per-line USB mirroring. No artwork,
fonts, icons, native-audio behavior, explicit guest-memory policy, private-input
selection or signing/release layout was changed.

## Host validation

- Preflight with manifest + scorecard: PASS, 19/19 (existing advisory warnings).
- ci_check.py: PASS, including all prior host gates and the new executable tests.
- test_d3d12_handoff.py executes actual production function bodies against mocks:
  10,000 odd/even handoffs, invalid indices/null devices, pre-existing and mid-test
  loss, RESET success/failure retry caps, unknown removal refusal, exact incoming
  barrier, allocator/list/Close failures, fence retirement/timeout/UINT64_MAX,
  10,000 failed-frame retry opportunities yielding one log, and worker/UI recovery,
  acknowledgment, timeout and duplicate-request behavior.
- test_hardware_dry_run.py: updated seven failure cases confirm RSX/preflight
  failure still reaches audio/pad without falsely declaring overall success.
- git diff --check: PASS.

Windows/UWP compile, package, signing, SDK COFF+PE audio import audit, and rolling
publication must also pass. Neither those gates nor these mocks establish that
the console now presents or completes XAudio2; fresh hardware logs do.
