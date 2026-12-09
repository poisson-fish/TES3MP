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
- **Server, transport, doorway & movement-parity hardening:** profiled 9-area Seyda Neen
  down to **4.99 ms** avg steady ticks (max **5.62 ms**, budget 33.33 ms), **1.01 s** startup,
  **50.7 ms** cold / **5.6 ms** warm Tradehouse entry, and **4.9 ms** exterior exit
  (`build/logs/profile-seyda-v5.log`). Removed GNS 256 KiB/s localhost pacing, enabled
  `ReliableNoNagle` + lane priorities, high-res Windows server wait timer (`main.cpp`),
  touched-only outbound staging (`transport.cpp`), pre-receive client callback pumping
  (`client_session_runtime.cpp`), targeted door-only replication (`server_application.cpp`),
  cached `Loadout::contentFingerprint()` + mesh hashes + nav settings, lazy `DetourNavigator`
  + per-region incremental `applyGeometryDemand` + 4-slot warm interior LRU + in-place
  `StagedPlayers` + shared parent `identities()` (`actor_scene.cpp`, `inventory_service*.cpp`),
  and O(1) actor-image generation + constant/passive effect caches. Eliminated join/movement
  rubberbanding and doorway stalls via initial join `playerPhysics` snapshot, seamless
  same-worldspace exterior borders (`spatial_types.hpp`, `server_command_reducer.cpp`,
  `client_locomotion.cpp`, `remote_motion.cpp`), cylinder/strafe/stance/root-motion/swim/jump
  client-server physics parity (`physicssystem.cpp`, `mtphysics.cpp`, `character.cpp`,
  `npc.cpp`, `actor.cpp`, `desktop_providers.cpp`), and revision-checked doorway readiness +
  250 ms resync grace + deduplicated `applyInventory` (`adapter.cpp`).
- **Authoritative per-speaker dialogue topics (wire v6):** replaced client-side static topic
  guesses and `(story N)` UI labels with server-computed `speakerTopics`
  (`PersonalScripts::computeSpeakerTopics`, canonical `ESM::Dialogue::mInfo` priority,
  `TopicType::Specific` flags, `fullPlayerContext` for `Function_PcLevel` etc. on town
  quest stories, post-result `choice = -1` discovery, case-insensitive choice follow-ups,
  multi-update live delivery in `adapter.cpp`, clean close/greeting-wait isolation in
  `dialoguemanagerimp.cpp` / `dialogue.cpp`, and non-locking dialogue route pause + smooth
  facing (`ActorMovement::faceYaw`, `StockDialogueOpen`/`StockDialogueClose` lifecycle,
  atomic `mActiveDialogues` staging/pruning on disconnect/range/combat across shared and
  scoped routes).

## Verified evidence

- **Builds (`EXIT=0`):** `tes3mp_server`, `openmw`, `openmw_tes3mp_adapter_tests`,
  `tes3mp_native_actor_region_tests`, `tes3mp_native_dialogue_tests`,
  `tes3mp_native_exploration_tests`, `tes3mp_server_app_tests`
  (`build/logs/build-dialogue-pause.log`, `build/logs/build-seyda-fix.log`).
- **Focused regressions (all `EXIT=0`):** `openmw_tes3mp_adapter_tests` (`personal-dialogue`),
  `tes3mp_native_actor_region_tests` (`routines`), `tes3mp_native_dialogue_tests` (`client`),
  `tes3mp_native_exploration_tests` (`seyda-greetings`, `seyda-auto`),
  `tes3mp_server_app_tests`, plus retained M5/transport/physics checks
  (`tes3mp_transport_queue_tests`, `tes3mp_transport_gns_tests`,
  `tes3mp_client_locomotion_tests`, `tes3mp_server_command_reducer_tests`,
  `tes3mp_canonical_persistence_file_tests`, `tes3mp_native_actor_region_tests`).
- **Retained M5 / Slice 7–8 proofs (all `EXIT=0`):** `seyda-auto`, `tr-auto`,
  `seyda-party`, `tr-party`, `lua`, `save-interval`, `player-controls`,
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
