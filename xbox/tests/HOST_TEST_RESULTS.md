# Explicit-commit UWP fix: host regression results

Date: 2026-12-08. Linux host; baseline: `c67028f` (read-only `git archive`, no branch switch).

## Required gates

- Xbox preflight: PASS, 19/19.
- `python3 xbox/ci_check.py`: PASS, including 180 UI checks and fault-injected UWP memory tests.
- Loaded-image, loader330/337 and user/mmapper allocation regressions: PASS.
- `git diff --check`: PASS.

## Explicit-commit executable coverage

`python3 xbox/tests/test_explicit_uwp_memory.py` compiles actual production function bodies:
- Runner and `vm_init`, using mmap-backed FromApp mocks with **no VEH symbol declared**.
- Touch all fixed windows; assert startup requests total 563 MiB + 64 KiB, each <=64 MiB, RW only.
- Fail all 14 startup commit calls in both entry paths; assert reservation released and base reset.
- Unowned hole and end guard remain inaccessible (child processes must fault).
- Extra worker-stack commitment, failed-commit/guard cursor rollback, guard remains inaccessible.
- HLE heap, RSX iomap and RSX-local-memory failures publish no mapping/address/write; success and bounds checks.

## Broad host discovery

Attempted all 119 `ps3recomp/tools/test_*.py`, four `xbox/tests/test_*.py`, and `tools/tests/test_make_mods.py` (124 entry points).
Of these, 69 passed, five explicitly skipped (CMake absent or macOS-only), and 50 returned nonzero.
Every nonzero entry was rerun against baseline `c67028f`; **all 50 also return nonzero there**.
This is not an all-green host suite. Failures include stale standalone fixture link dependencies, existing assertions,
missing SDL2 tools, and the mod integration test needing four arguments/private regional game data.
No unrelated production/runtime behavior was changed to mask those baseline failures.

Reproduction: invoke each discovered Python entry point with the current Python interpreter, no arguments,
from repository root; allow up to 180 seconds per entry. The argument-requiring mod integration test
cannot be completed without its external inputs. CTest was unavailable here (no CMake/SDL2 development tools).

### Nonzero entries (same nonzero status on baseline)

- `ps3recomp/tools/test_edat_guest_klicensee.py`
- `ps3recomp/tools/test_gcm_flip_stream.py`
- `ps3recomp/tools/test_gcm_get_on_jump.py`
- `ps3recomp/tools/test_gcm_get_on_release.py`
- `ps3recomp/tools/test_gcm_io_alloc.py`
- `ps3recomp/tools/test_gcm_legacy_state_filter.py`
- `ps3recomp/tools/test_gcm_nop_runs.py`
- `ps3recomp/tools/test_gcm_park_reuse.py`
- `ps3recomp/tools/test_gcm_resync_labels.py`
- `ps3recomp/tools/test_gcm_walker_prof.py`
- `ps3recomp/tools/test_http_response_getters.py`
- `ps3recomp/tools/test_http_uri_path.py`
- `ps3recomp/tools/test_lift_jobmods_verified.py`
- `ps3recomp/tools/test_live_draw_sampler_key.py`
- `ps3recomp/tools/test_np_basic_after_np_init.py`
- `ps3recomp/tools/test_np_manager_offline.py`
- `ps3recomp/tools/test_pad_file_reports.py`
- `ps3recomp/tools/test_ppu_entry_arguments.py`
- `ps3recomp/tools/test_ppu_fs_aio.py`
- `ps3recomp/tools/test_ppu_fs_imports.py`
- `ps3recomp/tools/test_ppu_fs_large_file.py`
- `ps3recomp/tools/test_ppu_fs_rw_switch.py`
- `ps3recomp/tools/test_ppu_prio_start.py`
- `ps3recomp/tools/test_ppu_stack_info.py`
- `ps3recomp/tools/test_ppu_thread_slots.py`
- `ps3recomp/tools/test_rsx_immediate_vertices.py`
- `ps3recomp/tools/test_sail_boot_callback.py`
- `ps3recomp/tools/test_savedata_user_autosave.py`
- `ps3recomp/tools/test_socket_sigpipe.py`
- `ps3recomp/tools/test_spu_context_registries.py`
- `ps3recomp/tools/test_spu_decrementer.py`
- `ps3recomp/tools/test_spu_direct.py`
- `ps3recomp/tools/test_spu_dma_repeat.py`
- `ps3recomp/tools/test_spu_drain_launch.py`
- `ps3recomp/tools/test_spu_event_ack_sn.py`
- `ps3recomp/tools/test_spu_event_producers.py`
- `ps3recomp/tools/test_spu_float_rz_mode.py`
- `ps3recomp/tools/test_spu_interpreter_handoff.py`
- `ps3recomp/tools/test_spu_interpreter_interrupt_branches.py`
- `ps3recomp/tools/test_spu_irqwait_diag.py`
- `ps3recomp/tools/test_spu_machine_status.py`
- `ps3recomp/tools/test_spu_mfc_lookup_cache.py`
- `ps3recomp/tools/test_spu_program_pipeline.py`
- `ps3recomp/tools/test_spu_raw_runcntl_stop.py`
- `ps3recomp/tools/test_spu_sdcrz.py`
- `ps3recomp/tools/test_spu_taskset_elf_flags.py`
- `ps3recomp/tools/test_spu_workload_masked.py`
- `ps3recomp/tools/test_sys_net.py`
- `ps3recomp/tools/test_voice_port_control.py`
- `tools/tests/test_make_mods.py`

The new Xbox memory policy still requires fresh Series S logs. Host mocks and Windows build success do not prove console execution.
