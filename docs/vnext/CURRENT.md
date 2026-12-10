# Current state and next action

**Active: M7 ([PLAN.md](PLAN.md#m7---establish-the-supported-modded-release)). M6 closed, 2026-12-09; M5 closed, 2026-12-08; M4 closed, 2026-10-06.**
Route in [DECISIONS.md](DECISIONS.md): **pragmatic co-op scope model (Option B)**
and **architectural consolidation** on open-world `native-runtime-1` with sparse
cell-keyed persistence (`TS3WLD01`).

## Open-world runtime & M6 persistence (closed, 2026-12-09)

`native-runtime-1` runs full open-world exploration, M4 combat, M5 quests/parties,
server Lua, Recall/Intervention travel, and durable `TS3WLD01` restart across the
loaded ESM without static cell allowlists, while keeping `components/tes3mp`
independent of OpenMW, rendering, OpenXR, OS and public transport types:

- **Loadout-derived addressing & dynamic admission:** shared
  [cellspaceid.hpp](../../apps/openmw/mwworld/cellspaceid.hpp) derives deterministic
  interior cell-space IDs (`0x8000000000000000..0xbfffffffffffffff`) and default
  exterior worldspace (`1`) identically on server and client.
  [content_identity.hpp](../../components/tes3mp/include/tes3mp/content_identity.hpp)
  defines `ContentManifest::createOpenWorld(...)`; `server_config.cpp`, `main.cpp`,
  `desktop_providers.cpp`, `bootstrap.cpp` (`RADIUS=auto`) and
  [setup_fresh_seyda_playtest.py](../../scripts/setup_fresh_seyda_playtest.py) use
  `world_mode=open` / `areas auto`. Players cross exterior seams, enter any ESM
  teleport door, or cast Mark/Recall/Divine/Almsivi Intervention across unadmitted,
  dormant, or geometry-unloaded cells while
  [inventory_service_cells.cpp](../../apps/tes3mp-server/native/inventory_service_cells.cpp),
  [inventory_service_player.cpp](../../apps/tes3mp-server/native/inventory_service_player.cpp),
  [actor_scene.cpp](../../apps/tes3mp-server/native/actor_scene.cpp) (including
  underwater exterior spawns) and [inventoryitem.hpp](../../apps/openmw/mwworld/inventoryitem.hpp)
  (`OrdinatorUniform`) admit cells, 3x3 neighborhoods, and destination geometry on demand.
- **Growable/evictable runtime & ESM-invariant admission:**
  `EquipmentRuntime::admitStaticCells` / `evictStaticCells`
  ([connected_runtime.cpp](../../apps/tes3mp-server/native/connected_runtime.cpp))
  and `InventoryService::evictColdCells` fold unpinned cold cells live into
  `mDormantSavedCells` + `mDormantSavedStories` under LRU soft watermarks
  (36→24 cells / 2,048 containers / 512 actors, 30 s cooldown) or capacity pressure.
  [content_admission.cpp](../../apps/tes3mp-server/native/content_admission.cpp)
  computes open-world story metadata (`discoveredForeign`, guest dialogue, linked
  containers, script uniqueness, claimed journals) deterministically from the ESM
  store so `SharedWorldScript` identities stay invariant across dynamic interior
  preloading on restart; [inventory_host.cpp](../../apps/tes3mp-server/native/inventory_host.cpp)
  binds open-world local server Lua objects to the deterministic spawn neighborhood.
- **Sparse `TS3WLD01` persistence & codec retirement:**
  [sparse_world_save.hpp](../../apps/tes3mp-server/native/sparse_world_save.hpp) /
  [sparse_world_save.cpp](../../apps/tes3mp-server/native/sparse_world_save.cpp)
  bind saves to `contentPolicyHash`, persist visited cells by `CellId` + `placedRefId`
  (64 MiB budget in [canonical_persistence.hpp](../../components/tes3mp/include/tes3mp/canonical_persistence.hpp)),
  keep unoccupied visited cells dormant across restarts until lazy hydration, validate
  player/script/Lua recovery atomically (rolling back Lua on failure), and preserve
  `StockDialogueStory` speaker history. The superseded static `T3AREAS1` codec is
  retired from [area_doors.cpp](../../apps/tes3mp-server/native/area_doors.cpp) and
  [inventory_service_cells.cpp](../../apps/tes3mp-server/native/inventory_service_cells.cpp)
  and rejected on load.
- **Scalable wire protocol & 32–64 player transport capacity (`ScalableWireCapability = 43`):**
  [compact_wire.hpp](../../components/tes3mp/include/tes3mp/compact_wire.hpp) /
  [compact_wire.cpp](../../components/tes3mp/protocol/compact_wire.cpp) add
  capability-gated `CompactPlayerControls` (1–3 redundant unacked inputs),
  scoped `ReliableDoorStateUpdate` (~40 B) and single-cell `ReliableGroundCellPatch`
  (with in-cell `removedContainers`), event-driven sparse `ReliableEquipmentUpdate`
  (equipment, appearances, `selfSkills`, `activeEffects`), and shared once-per-tick
  distance-tiered (30/15/5 Hz, 3-tick repeats + round-robin spatial/combat/presentation
  trickles + 2 Hz `selfPhysics`/`selfCombat` refresh) MTU-chunked (`<= 1,150 B` framed)
  `CompactWorldSnapshotChunk`s reconstructed with reliable combat cross-pruning inside
  [client_session.cpp](../../components/tes3mp/client_session/client_session.cpp)
  and [client_session_runtime.cpp](../../components/tes3mp/client_session/client_session_runtime.cpp).
  [transport.hpp](../../components/tes3mp/include/tes3mp/transport.hpp) /
  [transport.cpp](../../components/tes3mp/transport/transport.cpp) /
  [transport_gns.cpp](../../components/tes3mp/transport/transport_gns.cpp) lift
  connection limits (`max_connections` default 64, ceiling 128), remove per-tick
  queue deep copies, isolate stalled slow-peer evictions per connection, throttle
  `sampleLanePressure()` to 5 Hz, and batch GNS sends with explicit `flush()`;
  [inventory_service_projection.cpp](../../apps/tes3mp-server/native/inventory_service_projection.cpp)
  uses single-pass exterior neighborhood projection and
  [authenticated_join_composition.cpp](../../apps/tes3mp-server/authenticated_join_composition.cpp)
  suppresses O(N) join-time full inventory broadcasts to existing scalable peers.

## Verified evidence

- **Builds (`EXIT=0`):** `tes3mp_server`, `openmw`, `tes3mp_native_bootstrap`,
  `tes3mp_native_exploration_tests`, `tes3mp_native_world_script_tests`,
  `tes3mp_server_app_tests`, `tes3mp_canonical_persistence_file_tests` in
  `build/vnext-product`, plus `openmw` in `build/vnext-desktop-evidence`
  (`build/logs/m6-targets-build.log`, `build/logs/m6-evidence-openmw-build.log`,
  `build/logs/m6-story-invariance-build.log`).
- **Combined M6 open-world proofs (`EXIT=0`):**
  - `tes3mp_native_exploration_tests ... open-world-m6`
    (`build/logs/m6-reverify-open-world-m6.log`): combined M4 combat (active timed
    self-buff + melee kill/respawn/corpse loot across cold eviction), M5 opt-in
    parties (`MS_Nuccius` `RewardReceipt`s + active `MS_FargothRing` party continuing
    across restart), server Lua (`GLOBAL` + local NPC storage/timer/rollback/restart),
    Mark/Recall/Divine+Almsivi Intervention (Pelagiad, Vivec Temple, dormant Arrille's
    Tradehouse, geometry-unloaded Pelagiad), native `Environment` time/weather,
    durable `CanonicalPersistenceFile` `TS3WLD01` restart, tamper/truncation/policy-mismatch/retired-`T3AREAS1`
    rejection, and post-restart stale/duplicate replay safety.
  - `tes3mp_native_exploration_tests ... open-world` (`build/logs/m6-reverify-open-world.log`)
    and `lua` (`build/logs/m6-exploration-lua.log`).
  - **Live two-client open-world restart playtest (`EXIT=0`):** real `tes3mp_server.exe`
    + two rendered `openmw.exe` clients (`build/logs/m6-live-playtest.log`,
    `build/logs/m6-live-playtest/result.json`): fresh `world_mode=open` / `stories auto`
    chargen, Alice seamless exterior crossing `#-2 -9 -> #-1 -9`, Bob dynamic entry into
    `Seyda Neen, Arrille's Tradehouse` (`authority_cell=12213257736340452208`) + stock
    Arrille greeting/topic dialogue, clean `TS3WLD01` restart restoring split cells &
    exact inventories without duplication, and Alice crossing back to regroup with Bob
    inside Arrille's Tradehouse with verified peer appearance rendering.
- **Focused regressions (`EXIT=0`):** `tes3mp_native_world_script_tests content-admission`
  (`build/logs/m6-content-admission.log`), `tes3mp_server_app_tests` including
  32-player `scalable-wire` (max chunk `1,053 B`, steady `101 B/peer`, `0`
  steady-state equipment updates, slow-peer isolation, join/expiration equipment
  deltas; `build/logs/wire-hardening-server-full.log`),
  `tes3mp_compact_wire_tests` (64-player hub `1,595 B` across 2 MTU chunks +
  `removedContainers`; `build/logs/wire-hardening-compact.log`),
  `tes3mp_headless_client_tests` (including dropped-UDP reliable pruning +
  in-cell container removal; `build/logs/wire-hardening-headless.log`),
  `openmw_tes3mp_adapter_tests snapshot-publications`
  (`build/logs/wire-hardening-adapter.log`), `tes3mp_transport_queue_tests` /
  `tes3mp_transport_lifecycle_tests` / `tes3mp_transport_gns_tests` /
  `tes3mp_protocol_frame_tests` / `tes3mp_protocol_handshake_tests` /
  `tes3mp_combat_interest_projection_tests`, and `tes3mp_canonical_persistence_file_tests`
  (`build/logs/m6-persistence-file-tests.log`).
- **Doc gates:** `test_active_document_set_stays_small_and_unambiguous`
  (`build/logs/docs-budget.log`) and `test_active_local_links_resolve`
  (`build/logs/docs-links.log`).

## Next concrete action

1. Start **M7 ([PLAN.md](PLAN.md#m7---establish-the-supported-modded-release))**:
   run a repeatable Tamriel Rebuilt open-world (`areas auto` / `TS3WLD01`) exploration,
   quest, combat, and restart proof, define and enforce gameplay vs visual-only client
   resource classification (allowing client graphics/mesh/texture mods while rejecting
   gameplay loadout mismatches), and measure active-cell work, memory/RSS, queue
   depths, and long-session stability to agree performance/player limits and retire
   remaining unused legacy static-area switches/code.
