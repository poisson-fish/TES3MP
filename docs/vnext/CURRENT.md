# Current state and next action

**Active: M6 ([PLAN.md](PLAN.md#m6---restore-the-world-and-personal-progression)). M5 closed, 2026-12-08; M4 closed, 2026-10-06.**
Route in [DECISIONS.md](DECISIONS.md): **pragmatic co-op scope model (Option B)**
and **architectural consolidation** on open-world `native-runtime-1` with sparse
cell-keyed persistence (`TS3WLD01`).

## Open-world dynamic cell loading & M6 sparse persistence (in progress)

`native-runtime-1` supports full open-world exploration across the loaded ESM without
static cell allowlists or interior pre-binding, while keeping `components/tes3mp`
independent of OpenMW, rendering, OpenXR, OS and public transport types:

- **Loadout-derived cell addressing (Slice 1):** shared
  [cellspaceid.hpp](../../apps/openmw/mwworld/cellspaceid.hpp) derives deterministic
  interior cell-space IDs (`0x8000000000000000..0xbfffffffffffffff`) and default
  exterior worldspace (`1`) identically on server and client.
  [content_identity.hpp](../../components/tes3mp/include/tes3mp/content_identity.hpp)
  adds `ContentManifest::createOpenWorld(...)`; `server_config.cpp`, `main.cpp`,
  `desktop_providers.cpp`, `bootstrap.cpp` (`RADIUS=auto`) and
  [setup_fresh_seyda_playtest.py](../../scripts/setup_fresh_seyda_playtest.py) emit and
  consume `world_mode=open` / `cell_spaces=auto` / `allowed_cells=auto` / `areas auto`
  without `tes3mp-content-cell-space-map` or `tes3mp-content-interactive-object-map`.
- **On-demand cell discovery & admission (Slice 2):** removed exterior border blocking
  (`boundaryBlocked`) in open-world mode; players walk across exterior cell seams,
  enter any ESM teleport door, or relocate via Recall/Intervention while
  [inventory_service_cells.cpp](../../apps/tes3mp-server/native/inventory_service_cells.cpp)
  and [inventory_host.cpp](../../apps/tes3mp-server/native/inventory_host.cpp) admit
  cells and 3x3 exterior neighborhoods on demand and safely handle empty ocean cells.
- **Growable & evictable cell-keyed runtime state (Slice 3 + cold-cell eviction):**
  `EquipmentRuntime::admitStaticCells` and `evictStaticCells`
  ([connected_runtime.cpp](../../apps/tes3mp-server/native/connected_runtime.cpp))
  admit and evict static containers/actors/world items with pointer stability and strong
  exception safety. `InventoryService::evictColdCells` folds unpinned cold cells back into
  `mDormantSavedCells` + `mDormantSavedStories` live during uptime (default soft watermark
  36→24 cells / 2,048 containers / 512 actors with 30 s LRU cooldown, plus urgent pressure
  eviction before admission), while `InteriorActorScene` rebuilds O(N) joined actor images,
  `content_admission.cpp` hashes deterministic story IDs, and `mExtendPersonalScripts` /
  `mPrunePersonalScripts` grow and prune stories cleanly.
- **Sparse cell-keyed M6 persistence (`TS3WLD01`, Slice 4):**
  [sparse_world_save.hpp](../../apps/tes3mp-server/native/sparse_world_save.hpp) /
  [sparse_world_save.cpp](../../apps/tes3mp-server/native/sparse_world_save.cpp)
  bind saves to `contentPolicyHash` (loadout + policy + Lua + runtime version,
  independent of visited cells) and persist visited cells individually by `CellId` +
  `placedRefId` alongside players, global state, dynamic actors, scripts and Lua
  (64 MiB native image budget in
  [canonical_persistence.hpp](../../components/tes3mp/include/tes3mp/canonical_persistence.hpp)).
  Unoccupied previously visited cells stay dormant on restart and hydrate lazily with
  exact post-mutation inventories, locks, doors, ground items and NPC state on revisit.
  `StockDialogueStory` preserves talked-to speaker bases across restarts.

## Verified evidence

- **Builds (`EXIT=0`):** `tes3mp_server`, `openmw`, `tes3mp_native_bootstrap`,
  `tes3mp_native_exploration_tests`, `tes3mp_server_app_tests`,
  `openmw_tes3mp_adapter_tests`, `tes3mp_canonical_persistence_file_tests`,
  `tes3mp_native_world_script_tests` (`build/logs/final-targets-build.log`,
  `build/logs/persist-fix-build.log`).
- **Open-world & M6 proofs (`EXIT=0`):**
  - `tes3mp_native_exploration_tests ... open-world` (`build/logs/exploration-eviction.log`):
    open-world manifest + `areas auto` boot (only 9 spawn cells), seamless exterior
    crossing `(-2,-9)->(-2,-8)->(-2,-7)` with zero `boundaryBlocked`, dynamic interior
    teleport doors (`Arrille's Tradehouse` + `Terurise Girvayne's House`), incremental
    `StockDialogueStory` greeting & auto-story admission, container loot, live runtime
    cold-cell eviction + live re-hydration + automatic `synchronizeCells` soft-budget
    eviction, durable `CanonicalPersistenceFile` commit/reload of `TS3WLD01`,
    truncated/corrupted/policy-mismatch rejection, server restart preserving
    inventory/dialogue without duplication, dormant interior retention & lazy hydration
    on revisit, and stale replay rejection.
  - Open-world playtest bootstrap + live `tes3mp_server.exe` UDP port smoke boot
    (`build/logs/playtest-bootstrap.log`, `build/logs/live-openworld-server.out.log`).
- **Focused regressions (`EXIT=0`):** `tes3mp_server_app_tests`,
  `tes3mp_canonical_persistence_file_tests`, `tes3mp_native_world_script_tests`
  (`content-admission`), `tes3mp_headless_client_tests` (`player-controls-backpressure`,
  dropped-control recovery), `tes3mp_native_exploration_tests` (`open-world-east`
  150-tick Seyda Neen→Pelagiad per-cell navmesh cache & latency proof, `seyda-auto`,
  `seyda-party`).
- **Doc gates:** `test_active_document_set_stays_small_and_unambiguous`
  (`build/logs/docs-budget.log`) and `test_active_local_links_resolve`
  (`build/logs/docs-links.log`).

## Next concrete action

1. Close **M6 ([PLAN.md](PLAN.md#m6---restore-the-world-and-personal-progression))**:
   extend `open-world` / live multi-client soak coverage to combined M4 combat +
   M5 parties + server Lua + Recall/Intervention restart on `TS3WLD01`, verify two-client
   live playtest across cell seams and restarts, and retire the superseded static
   `T3AREAS1` codec once remaining legacy static-area fixtures migrate.
