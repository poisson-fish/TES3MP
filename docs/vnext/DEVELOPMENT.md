# Development and fresh-session workflow

## Working loop

Follow [AGENTS.md](../../AGENTS.md). Use focused checks and reviewed diffs.
Commit when authorized. Keep evidence in ignored `build/`, outside tracked files.
Exclude assets, credentials, saves and local paths.

## Dependency and migration rules

Keep `components/tes3mp` independently buildable; exclude engine/rendering/OpenXR/OS/public
transport types. Preserve owned interfaces/dependency checks.

`apps/tes3mp-server` owns OpenMW commands/IDs/snapshots/persistence/dependencies.
Production headless targets prove runtime boundaries.

Separate engine context/presentation; share single-player logic. Null UI/listeners
must preserve gameplay. Plain items cannot prove scripts/constants.

After replacement/failure proof, retire obsolete code/build/schema/hooks; redirect tests.
Preserve one canonical writer per subsystem. Update touched provenance/registries
(`OPENMW_PATCH_REGISTRY.json`, `BASELINE_PROVENANCE.json`).

## Building and CMake presets

- **macOS / Linux:** [`./build.sh`](../../build.sh) `<target>` (`product`, `client`,
  `server`, `tests`, `checks`, `standalone`, `protocol`, `server-logic`, `adapter-tests`,
  `desktop-evidence`, `doctor`, `baseline`; `--clean`, `--verbose`, `--config`).
- **Windows:** [`build_windows.bat`](../../build_windows.bat) `-Target <target>`
  (delegates to [`build_windows.ps1`](../../build_windows.ps1) with automatic MSVC setup).
- **Provisioning:** [`scripts/provision_vnext_transport.py`](../../scripts/provision_vnext_transport.py)
  builds verified static OpenSSL/Protobuf/Abseil/GNS/c-ares inputs and writes
  `build/vnext-transport-dependencies/manifest.json`. On macOS/Windows,
  `python3 scripts/run_vnext_baseline.py provision --vcpkg-only` provisions
  `deps/openmw-deps` and cached `deps/{flatbuffers-25.12.19,recastnavigation,yaml-cpp}`.
- **CMake Presets / VSCode:** [`CMakePresets.json`](../../CMakePresets.json) provides
  symmetric configure/build/test presets for `windows`, `linux`, and `macos`
  (`vnext-product-<os>`, `vnext-product-{client,server,tests,checks}-<os>`,
  `vnext-desktop-evidence-<os>`, `vnext-{protocol-contracts,server-logic,adapter-tests}-<os>`).
  [`components/tes3mp/CMakePresets.json`](../../components/tes3mp/CMakePresets.json)
  exposes standalone presets (`tes3mp-standalone`, `tes3mp-protocol-contracts`,
  `tes3mp-server-logic`, `tes3mp-adapter-tests`, `tes3mp-safety-{asan-ubsan,tsan}`).
  [`cmake/TES3MPPlatformDefaults.cmake`](../../cmake/TES3MPPlatformDefaults.cmake)
  resolves local `deps/` paths automatically. Product builds inherit OpenMW's runtime
  output directory (`OpenMW.app/Contents/MacOS` on macOS, `${CMAKE_BINARY_DIR}` elsewhere).

## Narrow verification and CTest

Broad gates (`baseline`/`full`, unfiltered suites) require authorization. Write outputs
to `build/logs` and stop on first failure; source-contract failures report mismatches only.
All C++ test executables use `test_runner.hpp` (`--list`, `--filter <substr>`,
`--verify-corpus <name> <dir>`) and gate behind `-DTES3MP_BUILD_TESTS=ON` (default `ON`):

- **Independent CTest labels (`build/tes3mp-standalone` or `build/vnext-product`):**
  `protocol` (`tes3mp_protocol_tests`), `corpus` (6 golden fuzz corpora),
  `transport` (`tes3mp_transport_tests`), `transport-gns` (`tes3mp_transport_gns_tests`),
  `client-session` (`tes3mp_client_session_tests`), `server-core` (`tes3mp_server_core_tests`),
  `server-app` (`tes3mp_server_app_tests`), `adapter` (`openmw_tes3mp_adapter_tests`).
- **Native unit CTest (`native-unit`):** `tes3mp_native_unit_tests` (88 cases:
  `actor_physics`, `ai_magic`, `character`, `dialogue`, `dynamic_actor`, `melee`,
  `script_context`, `world_script`; no ESM files required).
- **Native integration CTest (`native-integration`):** `tes3mp_native_integration_tests
  --config <openmw-cfg-dir> [--filter <substr>]` (30 cases: `loadout`, `door`, `environment`,
  `placement`, `presentation`, `actor_regions`, `exploration.{open_world,open_world_east,open_world_m6,combat_swings}`).
  Registered in CTest automatically when `-DTES3MP_OPENMW_CFG_DIR=<dir>` contains `openmw.cfg`.
- **Documentation & registry checks (run separately):**
  `python3 -m unittest scripts/tests/test_vnext_documentation.py`,
  `python3 scripts/verify_openmw_patch_registry.py`,
  `python3 scripts/verify_vnext_baseline.py`.

## Active town playtests and captures

Bootstrap fresh open-world (`areas auto`) campaigns with:

```text
tes3mp_native_bootstrap CONFIG_DIR NEW_OUTPUT_DIR START PLAYER_ACTOR auto X:Y:Z NAV_SETTINGS [player-physics|town]
```

- [`scripts/setup_fresh_seyda_playtest.py`](../../scripts/setup_fresh_seyda_playtest.py)
  prepares an open-world Seyda Neen town campaign (`native-runtime-1`, `areas auto`,
  `authored_ai 1`, `stories auto`, `--starting-clothes`, `--starting-gold N`).
- Town captures (`scripts/capture_native_town_desktop.py`,
  `scripts/capture_native_town_dialogue_desktop.py`,
  `scripts/capture_native_dialogue_desktop.py`) share
  [`scripts/desktop_capture_support.py`](../../scripts/desktop_capture_support.py).

## Documentation contract

Five active files: README, CURRENT (≤850 words), PLAN (sole roadmap, ≤1,500),
DEVELOPMENT, DECISIONS; combined ≤5,000. Dependency proofs are exempt.
Replace handoffs; keep links/evidence. No duplicate trackers/plans/diaries/reports.
