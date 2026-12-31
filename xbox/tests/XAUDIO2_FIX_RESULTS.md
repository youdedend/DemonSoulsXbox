# Xbox XAudio2 initialization hardening

Date: 2026-12-08. Hardware input: the latest attempt in the supplied `df9ab29`
logs passes VM reservation/commit, ELF readback, cellFs and three RSX frames,
then reports `XAudio2Create failed: 0x00000000`. Earlier appended attempts in
that same runtime log include an RSX failure; they are not the passing attempt.

## Diagnosis limits

The previous source already included `<xaudio2.h>`, linked `xaudio2.lib` and
called `XAudio2Create` directly. Its dry-run already initialized COM MTA.
The boot worker itself did not initialize COM. A standard `FAILED(hr)` check
cannot take its failure branch for a stored HRESULT of zero, so the supplied
line does **not** establish the actual HRESULT or a definitive root cause.

Modern SDK headers have a desktop inline `XAudio2Create` loader as well as an
App-family direct import. Our UWP loader stand-ins return NULL; that desktop
inline is not a valid Xbox path. The audio TU now explicitly selects the App
family before the force-included Windows headers and rejects a desktop
partition at compile time. The Windows audit requires an actual undefined `__imp_XAudio2Create` (or
versioned SDK equivalent) in `cellAudio.c.obj` plus `XAUDIO2_9.dll` in the final
PE. This supports SDK import-by-ordinal, not just a library in the link command.
This eliminates the dynamic-loader hazard; it does not prove the old binary
used that path. Downloading the old diagnostics artifact was blocked by the
artifact storage connection, so that binary was not inspected locally.

## Changed behavior

- Initialize COM MTA on the `ds_boot_main` worker and balance S_OK/S_FALSE on
  normal and C++ exception exits; fail closed if apartment initialization fails.
- Log the captured HRESULT and output pointer for engine/master/source creation,
  and real Start/SubmitSourceBuffer results through the shared boot logger.
  Reject success-with-NULL results; release every partially created object.
- Supply all seven callback methods (no NULL function slots). Callbacks do not
  perform logging or blocking I/O. Record voice errors atomically for dry-run
  failure reporting. Keep the existing two-second completion deadline.
- Try suspend Trim on the overlay's actual D3D11On12 DXGI device. After overlay
  shutdown, log the unsupported D3D12-only case once without a bogus D3D12 QI.
- Preserve desktop backend selection, bounded no-VEH Xbox memory, launcher assets,
  shared runtime stream, public stub/full-input selection and rolling release.

## Host validation

- `python3 scripts/xbox_preflight_audit.py --root . --manifest xbox/Package.appxmanifest --scorecard`: PASS, 19/19 (existing advisory warnings remain).
- `python3 xbox/ci_check.py`: PASS, including the new executable backend fixture.
- `python3 xbox/tests/test_xaudio2_backend.py`: PASS. Compiles actual production
  backend code against C SDK mocks: success, all five creation/start/submit
  failure points with retry, three success-with-NULL results, all seven callback
  slots, timeout, asynchronous voice error, COM failure and S_FALSE balance,
  idempotent shutdown/init, failed mixer submit accounting and preserved HRESULTs.
- `git diff --check`: PASS.

The host gates now run in a Linux Actions job required by the rolling publisher;
the separate real Windows build/package/sign/import audit remains required.
Host mocks do not validate SDK ABI, console audio, suspend behavior or gameplay.
A new Series S run is required to confirm that the final hardware dry-run passes.

## Windows compile follow-up

The first Actions attempt (`48022099974`, `26964ae`) passed the Linux gates but
caught a missing direct `<objbase.h>` include in the shell under
`WIN32_LEAN_AND_MEAN` (COINIT_MULTITHREADED / CoUninitialize declarations).
The follow-up adds that SDK include explicitly and guards it in `ci_check.py`.
No package was published from the failed attempt.

The second attempt (`48023143784`, `e91bedf`) compiled, packaged and signed, but
the initial name-only import assertion failed. The final audit checks the audio
COFF object's undefined direct-import reference and the final SDK DLL together,
so SDK ordinal imports are accepted without accepting a dynamic loader. Seven
fixture regressions cover named/versioned/ordinal imports and reject absent,
defined-local, loader-only and malformed evidence. Both symbol and PE dumps
are retained as diagnostics, and successful evidence is emitted as an annotation.
