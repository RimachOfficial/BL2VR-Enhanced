# Agent instructions

Instructions for coding agents (and humans) working on BL2VR Enhanced. Read this, then
[CONTRIBUTING.md](CONTRIBUTING.md) and [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), before
changing anything.

## What this repo is

A Windows x64 DLL-proxy mod for Borderlands 2 VR. `openvr_proxy/` builds `openvr_api.dll`
(forwards to the game's original DLL and MinHooks the Oculus runtime's tracking call);
`tools/imguipanel/` builds the `bl2vr_panel.exe` launcher/config panel. `tools/ovr_proxy_legacy/`
is an abandoned first attempt, kept as reference only.

## Build and test

| What | Command | Needs |
|---|---|---|
| Mod DLL | `openvr_proxy\build.bat` | MSVC x64 (Windows) |
| Panel | `tools\imguipanel\build.bat` | MSVC x64 (Windows) |
| Unit tests | `tests\run_tests.bat` | MSVC x64 (Windows); also runs in CI |
| Filter bench | `g++ -O2 -std=c++17 -I openvr_proxy tools/filter_bench.cpp -o filter_bench` | any C++17 compiler |

The hook itself can only be exercised in the game with a headset (see
[docs/TESTING.md](docs/TESTING.md)). Never claim an in-game or headset check passed unless the
owner ran it; say which checks you ran and which you could not.

## Design rules (do not break)

- No game files, Valve/Meta/Virtual Desktop binaries, or decompiled code in the repo.
- No speed/error thresholds in the filter path; no sub-1 Hz default cutoffs; `predict_ms` stays 0.
- Any change to `openvr_proxy/src/filters.h` reports before/after numbers from
  `tools/filter_bench.cpp` ([docs/METRICS.md](docs/METRICS.md)).
- `DefaultCfg()` in `ovrhook.cpp` is the single source of defaults; the shipped
  `bl2vr_grip.ini` and the panel's Default profile must match it (a unit test checks this).
- Hook state is touched only under `g_fcs`.
- No new dependencies; MinHook and Dear ImGui are vendored. Keep
  [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) in sync if a vendored library changes.
- Every number in the docs must come from a measurement or tool in this repo.

## Git and releases

- Commit straight to `main` with [Conventional Commits](https://www.conventionalcommits.org/)
  (`fix(vr): ...`, `docs: ...`, `ci: ...`). No branches or pull requests unless the owner asks.
- Author and committer: `RimachOfficial <141048757+RimachOfficial@users.noreply.github.com>`.
  No AI co-author trailers, session links, or "generated with" lines in commits, PRs or release
  notes.
- Releases: bump the version in `tools/imguipanel/ui.h` (About page) and `CHANGELOG.md`, write
  `docs/releases/vX.Y.Z.md` (first line `# title`, the rest is the notes), then the owner runs
  Actions > Build > Run workflow with `release_tag=vX.Y.Z`. CI builds, zips, checksums, tags
  and publishes.
