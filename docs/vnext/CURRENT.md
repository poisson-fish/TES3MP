# Current state and next action

**Active: M6 ([PLAN.md](PLAN.md#m6---restore-the-world-and-personal-progression)). M5 closed, 2026-12-08 (Slices 1–8 verified); M4 closed, 2026-10-06.**
Route in [DECISIONS.md](DECISIONS.md): **pragmatic co-op scope model (Option B)**
(shared non-destructive town/world state; personal dialogue, journals, acquisition rights
and rewards; physical scoping reserved for genuinely destructive/conflicting outcomes) and
**architectural consolidation** on `native-runtime-1`.

## M5 consolidated runtime, content & live party proof (closed)

`native-runtime-1` carries dynamic N-player state (`1..256`), on-demand cell residency
(65,536 cells / 2,048 actors / 4,096 personal-script instances across 7 decomposed
`inventory_service_*.cpp` files), content-driven story/acquisition admission
(`stories auto` in [content_admission.hpp](../../apps/tes3mp-server/native/content_admission.hpp)),
Option B foreign NPC/container routing via `MWScript::ReferenceStateRouter`, live
capability-gated `MWLua` ([lua_runtime.hpp](../../apps/tes3mp-server/native/lua_runtime.hpp),
`TS3LUA01`), and live opt-in party protocol commands (`MessageKind::ClientPartyCommand = 0x0118`
in [personal_dialogue.hpp](../../components/tes3mp/include/tes3mp/personal_dialogue.hpp)),
while keeping `components/tes3mp` independent of OpenMW, rendering, OpenXR, OS and public
transport types.

**Slice 7 (content & Lua proof) and Slice 8 (party integration) completed:**

- **Unchanged Seyda Neen & Tamriel Rebuilt quests with `stories auto`:** proved
  `MS_FargothRing`, `MS_Nuccius`, full `MS_Lookout` (nighttime `lookoutScript` +
  `ReferenceStateRouter` + foreign stump stash/loot) and `MV_DeadTaxman` (`seyda-auto`),
  plus Tamriel Rebuilt `Duel of Riddles` (`TR_M1_GS_MQ_4`, `tr-auto`) and live rendered
  `.omwscripts` server Lua (`complete` + `restart`) with zero manual quest tables.
- **Live party protocol & client/server wiring (Slice 8):** added `ClientPartyCommand`
  (`Enroll`, `Leave`, `Dissolve`, `Resume`, `TransferController`) across
  [protocol_frame.hpp](../../components/tes3mp/include/tes3mp/protocol_frame.hpp),
  [personal_dialogue.cpp](../../components/tes3mp/protocol/personal_dialogue.cpp),
  [server_command_reducer.cpp](../../components/tes3mp/server_core/server_command_reducer.cpp),
  [connection_session_coordinator.cpp](../../apps/tes3mp-server/connection_session_coordinator.cpp),
  [server_application.cpp](../../apps/tes3mp-server/server_application.cpp),
  [client_session_runtime.cpp](../../components/tes3mp/client_session/client_session_runtime.cpp)
  (raising client story projection cap to 64), and
  [adapter.cpp](../../apps/openmw/tes3mp/adapter.cpp) /
  [client_connection.cpp](../../apps/openmw/tes3mp/client_connection.cpp).
- **Live `stories auto` party mechanics & fixes:** wired mutual opt-in `appendPartyCommand`
  in [inventory_service_stories.cpp](../../apps/tes3mp-server/native/inventory_service_stories.cpp),
  enabled multi-NPC guest speakers in parties and Option B `ownsSharedScope` (keeping
  helpers in shared town scope across terminal town departures) in
  [personal_script.cpp](../../apps/tes3mp-server/native/personal_script.cpp), added
  per-character `%PCName`/tier peer dialogue outputs, synced party member positions/stats/
  clothing/foreign activities, auto-suspended offline party members (clearing controller on
  leader disconnect) in [inventory_service_player.cpp](../../apps/tes3mp-server/native/inventory_service_player.cpp),
  honored `hasTownDeparture` + `isDepartedActorFor` in shared melee/magic/projection and
  multi-story shared kill XP in [inventory_service.cpp](../../apps/tes3mp-server/native/inventory_service.cpp).
- **End-to-end 3-player party proofs (`seyda-party`, `tr-party`):** proved mutual opt-in,
  rollback, controller delegation, late-join incompatibility & helper exclusion, guest NPCs,
  per-character costs/stock rewards & durable `RewardReceipt`s, dissent split (TR
  `Duel of Riddles`), `CellChanged` physical split (`MS_Nuccius`), kick, leader disconnect /
  auto-suspend / controller handoff without retroactive rewards (`MV_DeadTaxman`), dissolve
  (`MS_Lookout`), shared kill XP, and exact restart recovery without duplicate items/rewards.
- **30 Hz movement & tick-budget hardening:** profiled 9-area Seyda Neen steady ticks down
  from **35.35 ms** to **10.74 ms** (budget 33.33 ms) via O(1) spell/enchantment caches
  ([inventory_service_helpers.cpp](../../apps/tes3mp-server/native/inventory_service_helpers.cpp)),
  non-recursive inactive actor retain ([actor_scene.cpp](../../apps/tes3mp-server/native/actor_scene.cpp)),
  guarded dynamic-actor/personal-script prep and motion-only `projectEquipmentMotion`
  ([inventory_service_projection.cpp](../../apps/tes3mp-server/native/inventory_service_projection.cpp)),
  and configurable periodic disk autosave (`save_interval_ms`, default 10 min, atomic flush on
  disconnect/roster-change/shutdown in
  [canonical_persistence_file.cpp](../../apps/tes3mp-server/canonical_persistence_file.cpp)).
  Eliminated client rubberbanding causes by syncing async Bullet physics before reconcile
  ([physicssystem.cpp](../../apps/openmw/mwphysics/physicssystem.cpp),
  [mtphysics.cpp](../../apps/openmw/mwphysics/mtphysics.cpp)), replaying exact 0–2 substeps
  for the latest unacked control ([movement_mapping.cpp](../../apps/openmw/tes3mp/movement_mapping.cpp)),
  caching up to 128 prediction hulls, lifting reducer control intake above 2 players, and
  decoupling equipment-only updates from spatial reconciliation
  ([adapter.cpp](../../apps/openmw/tes3mp/adapter.cpp),
  [desktop_providers.cpp](../../apps/openmw/tes3mp/desktop_providers.cpp)).

- **Dialogue, exterior-border & server-log hardening (`stock-town-dialogue-3`):**
  fixed empty in-game NPC dialogue boxes by computing crime globals and `CharGenState = -1`,
  staging globals across candidate discovered topics, supporting scripted NPCs and read-only
  stock catalogue conditions (`NotCell`, `SameSex`/`SameRace`/`SameFaction`, `Weather`,
  `Item`, `Dead`, `Goodbye`, AI/level/disposition, peer-story/unowned locals), checking
  eye-level counter LOS + hull reach, lifting wire/client topic/quest/journal bounds to 64
  with wire v5 `Goodbye` ([filter.cpp](../../apps/openmw/mwdialogue/filter.cpp),
  [personal_script.cpp](../../apps/tes3mp-server/native/personal_script.cpp),
  [inventory_service_stories.cpp](../../apps/tes3mp-server/native/inventory_service_stories.cpp),
  [personal_dialogue.cpp](../../components/tes3mp/protocol/personal_dialogue.cpp),
  [dialoguemanagerimp.cpp](../../apps/openmw/mwdialogue/dialoguemanagerimp.cpp),
  [dialogue.cpp](../../apps/openmw/mwgui/dialogue.cpp),
  [journalimp.cpp](../../apps/openmw/mwdialogue/journalimp.cpp)); prevented exterior
  cell-border `clear()`/`changeToCell()` thrashing in
  [desktop_providers.cpp](../../apps/openmw/tes3mp/desktop_providers.cpp); and capped server
  OpenMW logs at `Debug::Info` in
  [inventory_host.cpp](../../apps/tes3mp-server/native/inventory_host.cpp).

## Verified evidence

- **Builds (`EXIT=0`):** `tes3mp_server`, `openmw`, `tes3mp_protocol_frame_tests`,
  `openmw_tes3mp_adapter_tests`, `tes3mp_native_dialogue_tests`,
  `tes3mp_native_exploration_tests` (`build/logs/build-dialogue-fixes-4.log`,
  `build/logs/build-disp-fix.log`).
- **Dialogue, codec, journal & Seyda Neen regressions (all `EXIT=0`):**
  `tes3mp_protocol_frame_tests` (`build/logs/test-protocol-frame.log`),
  `openmw_tes3mp_adapter_tests` (`personal-dialogue`, `player-physics`;
  `build/logs/test-adapter-personal-dialogue-3.log`, `build/logs/test-adapter-player-physics.log`),
  `tes3mp_native_dialogue_tests` (`town`, `town-story`, `journal`, `player-stats`, `parties`;
  `build/logs/test-dialogue-*-final.log`), and `tes3mp_native_exploration_tests ... seyda-greetings`
  (10 Seyda Neen NPCs including Fargoth, Arrille across-counter LOS, Socucius Ergalla,
  Imperial guard, and 19 discovered topics; `build/logs/test-exploration-seyda-greetings-final.log`).
- **Retained M5 / movement / Slice 7–8 proofs (all `EXIT=0`):** `seyda-auto`, `tr-auto`,
  `seyda-party`, `tr-party`, `lua`, `2p`, `save-interval`, `player-controls`,
  `player-appearances`, `story-parties`, `story-departure`, `content-admission`,
  `foreign-router`, live desktop `complete` + `restart`.
- **Doc gates:** `test_active_document_set_stays_small_and_unambiguous`
  (`build/logs/docs-budget.log`) and `test_active_local_links_resolve`
  (`build/logs/docs-links.log`).

## Next concrete action

1. Begin **M6 ([PLAN.md](PLAN.md#m6---restore-the-world-and-personal-progression))**:
   consolidate durable persistence on `native-runtime-1` across combined M4 combat + M5
   quests/parties/Lua state, bind saves to content/policy/runtime versions, prove
   interrupted-write, content-mismatch rejection and duplicate-reconnect safety without
   duplicated items/rewards, and retire replaced ad-hoc binary codecs / parallel persistence.
