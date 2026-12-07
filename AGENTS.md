## MANDATORY PRE-TASK PLAYBOOK SYNC (Before Every Task)

Before starting ANY new task or code change:

1. Check the latest commit on `https://github.com/youdedend/xbox-uwp-playbook` (`main`), e.g. via `git ls-remote https://github.com/youdedend/xbox-uwp-playbook.git refs/heads/main` or `gh api repos/youdedend/xbox-uwp-playbook/commits/main --jq '.sha'`.

2. Compare it against the last synced SHA recorded in `.xbox_playbook_sha` (or your previous check).

3. If there are NEW commits: fetch/read the changed files (`git log` / diff on `xbox-uwp-playbook`), update local `scripts/xbox_preflight_audit.py` and `docs/XBOX_LANDMINES.md` if changed, save the new SHA to `.xbox_playbook_sha`, and apply any new rules before writing code.

4. If the SHA is unchanged, skip re-reading and proceed immediately.

# AGENTS.md

Instructions for anyone — human or AI — changing this repository.

## Read this first

**[`docs/XBOX_LANDMINES.md`](docs/XBOX_LANDMINES.md) is mandatory reading.** It is the verified catalog of things that crash an Xbox Series X|S UWP title on real hardware, or burn a CI run. Every rule in it was confirmed on a console, not inferred. Read it end to end before writing code here.

## The gate

> **Gates A, B and C, and all 15 rules in `docs/XBOX_LANDMINES.md`, must pass.**

No change is complete until:

```bash
python3 xbox/ci_check.py                                        # structural integrity
python3 scripts/xbox_preflight_audit.py --root . --scorecard    # landmine audit
```

both exit 0. CI runs the audit as a gate (`.github/workflows/uwp-port.yml`), so a violation fails the build rather than the console.

## What this is

A PS3 emulator and static recompiler (original PS3Recomp) carrying a UWP / Xbox Dev Mode port of **Demon's Souls**. The desktop path is the primary target; the Xbox path is a platform layer, not a fork.

```
xbox/              UWP shell, filesystem layer, manifest, signing, UI theme
ps3recomp/         emulator core, HLE libraries (do not restructure)
ps3recomp/libs/    guest-facing HLE modules (cellSaveData, cellPad, video)
scripts/           the pre-flight landmine audit
docs/              XBOX_LANDMINES.md — the mandatory checklist
project/           desktop launcher
DESIGN.md          the 10-foot UI contract (tokens, contrast, safe area)
```

## Rules of engagement

1. **Do not refactor `ps3recomp/runtime/`, `ps3recomp/libs/video/`, or the recompiler because it "looks cleaner".** These are a working emulator. If hardware cannot be tested right now, the change is not verified.
2. **Fix forward, tiny and reversible.** One behaviour per commit.
3. **Every check must be enforced by a script**, not by a comment claiming the property holds. If a rule matters, add it to `xbox/ci_check.py` or the audit.
4. **A comment that says a thing is done is not evidence it is done.** Measure: the overlay contrast floor is computed (`xbox/ui/tests/test_theme_contrast.cpp`), the theme mirror is regenerated and compared (`xbox/ui/gen_theme_c.py`), and the preset scale round-trips through the backend's own parser.
5. **`xbox-audit-ignore` must sit on the same line as the token it excuses**, with a reason that a reviewer can check. It is not a mute button for `tests/`. The script does not read standalone preceding lines.
6. **Never invent an environment variable or API.** Grep for the consumer first; an ignored setting is worse than no setting, because it looks wired.

## Things that will bite you

See `docs/XBOX_LANDMINES.md` for the full list. The ones that cost the most time:

- `PAGE_EXECUTE_READWRITE` is forbidden in an AppContainer. Use the W^X helper.
- Desktop `VCRUNTIME140.dll` in a package = instant rejection. Must be `_APP`.
- Never `signtool /td` without `/tr`.
- `Package.appxmanifest` element order is strict; `rescap` capabilities last.
- Ninja needs `-k 0`, or one failure hides the rest.
- The overlay is drawn with `ClearRenderTargetView`: **one rect per call**. A 58-rect clear fast-failed `0xC0000409` on the swap-chain buffer.
- Xbox memory ceiling is 5,120 MiB. Clamp and test both shrink and equal-ceiling.

## Testing without a console

Everything that can be checked on a host machine is checked in CI. For the rest, `xbox/ci_check.py` asserts the structure is right and `docs/XBOX_LANDMINES.md` Gate B lists what must be verified on hardware. Report what you could not test rather than implying it works.
