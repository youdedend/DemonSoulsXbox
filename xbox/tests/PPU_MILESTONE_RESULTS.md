# Post-19fc65d milestone: startup hygiene and supported static PPU route

## Hardware evidence supplied by the user

Series S at **19fc65d** passed its complete hardware dry-run, returned 0 and
recreated/presented the overlay without a logged removal in the latest session.
The uploaded logs are cumulative: old VEH/device/audio failures are not the
latest result. Audio evidence is silent-buffer completion, not audible output.
No game code ran (`lifted_functions=0`).

## This change's host validation

- `python3 scripts/xbox_preflight_audit.py --root . --manifest xbox/Package.appxmanifest --scorecard`
- `python3 xbox/ci_check.py` (existing UI/settings/browser/memory/audio/graphics
  fault-injection regressions plus new gates)
- `python3 ps3recomp/tools/check_ppu_scaffold.py` (six translation units, zero
  host syntax errors; baseline ratchet, not console execution)
- `git diff --check`

New executable tests:

- `test_startup_logs.py`: production FromApp rotation helper against a stateful
  filesystem mock: first install, old log → previous, previous replacement,
  sharing failure with no data loss. Structural once-only/startup ordering and
  repeat-launch rejection before filesystem setup.
- `test_prepare_recomp.py`: real offline loader → real lifter with OPD/functions
  and HLE import analysis → host compiler → execution via generated table. The
  synthetic entry sets r3=42; synthetic import dispatch sets r3=123. Also keeps
  private archive path/link/size safety and trusted-event/full-mode tests.
- `test_ppu_milestones.py`: production first-module helper, bounded repeated
  calls, context and generic lookup, fatal missing-NID and missing-syscall
  diagnostics with nonzero stop codes.
- UI model: diagnostic action in a full build requires a valid ELF and does
  not replace Home's real Launch label.

## Explicit remaining boundary

There is no runtime **PPU** interpreter. The repository's SPU interpreter is a
different CPU and does not provide one. The supported phone-only route is CI
static recompilation from private input. The earlier private ELF flow lacked
`--hle-stubs` and could lift unpatched firmware trampolines literally; it now
analyzes imports and OPDs before lifting, and refuses empty OPD analysis.

No retail ELF or lifted retail sources were available. No real PPU-entry,
first-game-frame, gameplay, full SPU/PRX/HLE coverage or performance claim is
made. The Windows CI release identifies full-static-ppu vs hardware-dry-run;
only a private nonempty input can produce the former. The exact matching ELF
must remain on the console; changing scanner selection is not recompilation.

New code still needs Series S validation: startup rotation/previous files,
explicit diagnostic menu item, and (after private full build) PPU milestones.
