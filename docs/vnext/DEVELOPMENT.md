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
Preserve one migration writer.

Update touched proof/JSON; repair provenance for specific checks.

## Building and CMake presets

- **macOS / Linux:** [`./build.sh`](../../build.sh) `<target>` (`product`, `client`,
  `server`, `headless`, `checks`, `protocol`, `server-logic`, `adapter-tests`,
  `desktop-evidence`, `doctor`, `baseline`; `--clean`, `--verbose`, `--config`).
- **Windows:** [`build_windows.bat`](../../build_windows.bat) `-Target <target>`
  (delegates to [`build_windows.ps1`](../../build_windows.ps1) with automatic MSVC setup).
- **Provisioning:** [`scripts/provision_vnext_transport.py`](../../scripts/provision_vnext_transport.py)
  builds verified static OpenSSL/Protobuf/Abseil/GNS/c-ares inputs and writes
  `build/vnext-transport-dependencies/manifest.json`. On macOS/Windows,
  `python3 scripts/run_vnext_baseline.py provision --vcpkg-only` provisions
  `deps/openmw-deps` and cached `deps/{flatbuffers-25.12.19,recastnavigation,yaml-cpp}`.
- **VSCode / CMake:** [`CMakePresets.json`](../../CMakePresets.json) provides
  symmetric presets for `windows`, `linux`, and `macos` (`vnext-product-<os>`,
  `vnext-product-{client,server,headless,checks}-<os>`, `vnext-desktop-evidence-<os>`,
  `vnext-{protocol-contracts,server-logic,adapter-tests}-<os>`).
  [`cmake/TES3MPPlatformDefaults.cmake`](../../cmake/TES3MPPlatformDefaults.cmake)
  resolves `VNEXT_VCPKG_ROOT`, `VNEXT_VCPKG_TRIPLET`, `VNEXT_QT_ROOT`, and local
  `FetchContent` directories automatically when presets are activated directly in VSCode.

## Narrow verification

Broad gates (`baseline`/`checks`/`full`, unfiltered discovery, default standalone
presets) require authorization. Inspect `build/logs` exits/short tails;
source-contract failures report mismatches only. Builds do not prove gameplay.

Documentation checks, separately; stop on failure:

```sh
mkdir -p build/logs
python3 -m unittest scripts.tests.test_vnext_documentation.VnextDocumentationTests.test_active_document_set_stays_small_and_unambiguous > build/logs/docs-budget.log 2>&1
python3 -m unittest scripts.tests.test_vnext_documentation.VnextDocumentationTests.test_active_local_links_resolve > build/logs/docs-links.log 2>&1
```

Build owning targets/dependencies in an existing tree; run one filter at a time, never `_tests_run`.

## Active town playtests and captures

Bootstrap fresh campaigns with:

```text
tes3mp_native_bootstrap CONFIG_DIR NEW_OUTPUT_DIR START NPC_A NPC_B RADIUS X:Y:Z NAV_SETTINGS [player-physics|town]
```

- `scripts/setup_fresh_seyda_playtest.py` prepares a connected Seyda Neen town campaign
  (V97/V98, radius `0` by default; `single` is explicit; 60s cold-load timeout;
  `--no-select` avoids changing the current launcher).
- `--starting-clothes` grants/equips basic shirt/pants once at character completion
  (otherwise stock nudity greetings may offer no topics); `--starting-gold N` grants drakes once.
- Current V98 manual story switches (migration scaffolding pending content-driven admission):
  - `--fargoth-ring`: admits stock `LocalState`, `ring`/`MS_FargothRing` and the authored
    barrel acquisition route; capture via `scripts/capture_native_dialogue_desktop.py --town-acquisition`.
  - `--nuccius`: adds `voduniusScript` and `MS_Nuccius`; capture `--town-nuccius` uses both
    admissions, `Morrowind.esm` only, `--starting-clothes --starting-gold 100 --spawn=-8398:-69510:760`.
  - `--lookout-stump`: emits `container_activation STORY PLACEMENT STAGE GLOBAL_VALUE`
    (`0 0` uses content defaults; placement mapped via `tes3mp-content-interactive-object-map`);
    capture `--town-lookout` uses `--lookout-stump --spawn=-12638:-71012:-165` with stock expansions.
  - Restart recovery captures pass `--recover-from FIRST/result.json`.
- Town captures: `scripts/capture_native_town_desktop.py` (AI/routines, instrumented client +
  product server) and `scripts/capture_native_town_dialogue_desktop.py` (V97 greetings/topics).
  Desktop captures emit `player_appearance_sample` across join/reentry/reconnect/restart.

## Focused native test filters

- **Town & AI:** `tes3mp_native_actor_region_tests` (`routines`, `scripted-routines`);
  `tes3mp_native_dialogue_tests` (`town`, `town-story`, `quest-acquisition`).
- **Script context & Lua seam:** `tes3mp_native_script_context_tests` (`lookup`, `rollback`,
  `stock`, `cross-script`, `reference-effects`, `lua-context`, `lua-rollback`, `lua-stock`).
- **M5 mechanics & seams:** `tes3mp_native_dialogue_tests` (`encounter`, `enable`,
  `relocation-return`, `source-waits`, `life-events`, `opportunities`, `health`,
  `activities`, `npc-banks`, `parties`); `tes3mp_native_loadout_tests` (`story-` prefix for
  corresponding host checks, plus `story-wander`, `story-departure`);
  `tes3mp_native_world_script_tests` (`script-banks`, `quest-audit`, `quest-content`, `tr-quest-content`).
- **Legacy descriptors (V3–V96):** retained temporarily for existing tests until retired during
  the M5 consolidation cutover; see [inventory_host.hpp](../../apps/tes3mp-server/native/inventory_host.hpp)
  for historical descriptor layouts. Policy/schema changes require fresh campaigns, never silent upgrades.

## Documentation contract

Five active files: README, CURRENT (≤850 words), PLAN (sole roadmap, ≤1,500),
DEVELOPMENT, DECISIONS; combined ≤5,000. Dependency proofs are exempt.
Replace handoffs; keep links/evidence. No duplicate trackers/plans/diaries/reports.
