# Current state and next action

**Active: M7 ([PLAN.md](PLAN.md#m7---establish-the-supported-modded-release)). M6 closed, 2026-12-09; M5 closed, 2026-12-08; M4 closed, 2026-10-06.**
Route in [DECISIONS.md](DECISIONS.md): **pragmatic co-op scope model (Option B)**
and **open-world `native-runtime-1`** with sparse cell-keyed persistence (`TS3WLD01`),
Protocol v2.0, persistence format v7, and consolidated CTest suites.

## Breaking cleanup, CMake & test consolidation (completed, 2026-12-10)

Completed the breaking release cleanup across protocol, server, native runtime,
OpenMW adapter, CMake, tests, scripts, and registries:

- **Protocol v2.0 & persistence v7:** Collapsed 38 legacy capability flags into
  `ProtocolVersion(2, 0)` plus optional `vrPoseCapability()`. Removed non-scalable
  and pre-physics wire fallbacks; `CompactPlayerControls`, MTU-chunked
  `CompactWorldSnapshotChunk`, and scoped door/cell/equipment updates are the sole
  wire path. Persistence format v7 drops retired non-native gameplay worlds (legacy
  globals, quests, factions, inventory, combat, interactive-object, actor, and script
  worlds) while retaining `TS3WLD01` sparse native world state.
- **Open-world-only runtime & legacy retirement:** Retired non-native bounded-gameplay
  worlds, static `areas N` / `T3AREAS2` / `ActorCampaign` codecs, legacy CLI static
  mapping flags, `apps/tes3mp-headless-client`, baked `files/data/tes3mp/vanilla-*`
  packs, unused spell-presentation trace hooks, and obsolete Phase 1–13 / V46–V79
  capture/probe scripts. Preserved OpenMW 0.51 upstream code and VR pose interfaces.
- **CMake & CTest organization:** Added `TES3MP_BUILD_TESTS` (default `ON`),
  `enable_testing()`, `testPresets` in both [`CMakePresets.json`](../../CMakePresets.json)
  and [`components/tes3mp/CMakePresets.json`](../../components/tes3mp/CMakePresets.json),
  and consolidated per-layer test executables using zero-dependency
  [`test_runner.hpp`](../../components/tes3mp/include/tes3mp/test_support/test_runner.hpp)
  (`--list`, `--filter`, `--verify-corpus`). Fixed macOS bundle output inheritance
  (`OpenMW.app/Contents/MacOS`), `magic_runtime.cpp` passive-self attribute/skill
  matching, and `CanonicalCommandReducer::stageWorldCandidate` checkpoint-tick
  advancement.
- **Summon spells, respawn menu UI & profile appearances (2026-12-10):** Lifted stale
  `!hasStoryEncounters()` summon gates and restart rejection under `stories auto`,
  guarded optional summon cast-animation binding for non-casting bipedal creatures,
  tracked dynamic summon exterior cells in `actorSpawns` projection, and flushed
  dynamic spawn presentation immediately on ground-patch updates. Fixed multiplayer
  death/respawn menu l10n (`setCaptionWithReplacing`), font sizing (`Gui::TextBox`/
  `Gui::Button`), and framed panel rendering (`BlackBG` + `MW_Box_Overlay`). Added
  optional appearance persistence to `PlayerProfileManager` (`profiles.json`) and
  an `Appearance` (`RaceDialog`) editor inside main-menu `ProfileDialog` (rendered
  via dedicated `Mask_CharacterPreview` with neutral portrait fill while the world scene is
  disabled); new multiplayer characters run full ship-to-Seyda-Neen chargen with local
  chargen NPC AI/dialogue, silently submit saved profile appearance after name
  confirmation (skipping `GM_Race` on the dock or falling back on rejection), keep
  class/birthsign/review server-confirmed, and hand off locally acquired quest items
  (`ring_keley` from `chargen barrel fatigue`) through `PersonalScripts::prepareQuestItemAcquisition`
  on `CompleteCharacterCreation`. Enabled `0`-player open-world startup (`players auto`) and
  atomic on-join dynamic player enrollment/rollback in `apps/tes3mp-server` (reserving
  player ref slots `1..256` ahead of the `{257, -1}` world anchor so sparse `TS3WLD01`
  persistence and join envelopes stay invariant across `0->N` joins and restarts).
  Player death now clears that player's provoked `engagements` (plus fleeing/cast/summon
  targets), and Guard kills clear `bounty` and `crimeDisposition` when
  `clear_bounty_on_guard_death` is enabled in `server.cfg` (default `true`).
- **Generalized networked AI, guards, crime, jail, persuasion & pickpocket (2026-12-11):**
  Unified per-actor `ActorAiState` across all loaded ESM content (dynamic AI settings,
  per-player aggro/pursuit/disposition, combat potions, werewolf fear, guard-vs-creature
  and ally siding, crowd avoidance, door opening, torch/shield lighting, ambient `idle2`–
  `idle9`, head tracking, voice cues, and scoped MWScript AI/crime opcodes) persisted in
  `TS3WLD01` v2. Wired full guard crime/arrest/jail behavior (assault, murder, theft,
  trespass, pickpocket, guard `AiPursue`, death-warrant kill-on-sight, movement-locked
  forced arrest greeting with `Function_Alarmed` full fine vs voluntary turn-in, Resist
  Arrest on close/interrupt, shared `"stolen_goods"` lock-50 evidence chest confiscation,
  closest `prisonmarker` teleport, 27-skill jail progression, solo-only world clock advance,
  server-authoritative `JailScreen`), plus live persuasion (`@persuade` + disposition bar)
  and sneaking pickpocket (`@pickpocket_open`/`@pickpocket_close`). Fixed neighbor NPC
  respawn velocity clamping, `compact_wire` `wideVelocity` decoding, and pre-seed
  delta-only `selfSpatial` handling/repeats across session resume.

## Verified evidence

- Combat skips absent player entities. Stock Eye of Fear hits the dock guard along the caster's facing
  after the focused peer disconnects. Demoralize Humanoid persists and replicates. Submerged casts
  retain the cooldown and suppress the bolt. Verified with dynamic enrollment and self-range summons
  (`build/logs/eye-of-fear-impact.log`, `build/logs/eye-of-fear-summon.log`).
- **Standalone tree (`build/tes3mp-standalone`, 12/12 CTests `EXIT=0`):**
  `protocol` (`tes3mp_protocol_tests`, 22/22 cases), `corpus` (6/6 golden fuzz corpora),
  `transport` (`tes3mp_transport_tests`), `client-session` (`tes3mp_client_session_tests`),
  `server-core` (`tes3mp_server_core_tests`, 14 cases), `server-app`
  (`tes3mp_server_app_tests`, 17/17 cases including 32-player scalable wire), and
  `adapter` (`openmw_tes3mp_adapter_tests`, 14/14 cases including profile appearance persistence).
- **Full product tree (`build/vnext-product`, macOS arm64, `EXIT=0`):**
  - Shipping binaries linked into `OpenMW.app/Contents/MacOS/`: `openmw`,
    `tes3mp_server`, `tes3mp_native_bootstrap` (`build/logs/vnext_relink_bundle.log`).
  - `tes3mp_transport_gns_tests` (`transport-gns`) and `tes3mp_server_core_tests`
    with OpenSSL `credential_crypto_tests` (`build/logs/vnext_sc_ctest.log`).
  - `tes3mp_native_unit_tests` (`native-unit`, 88/88 cases).
  - `tes3mp_native_integration_tests` (`native-integration`, 33/33 cases against
    Morrowind + Tribunal + Bloodmoon): `loadout.*` (6/6), `door.*` (4/4),
    `environment.*` (5/5), `placement.*` (2/2), `presentation.*` (5/5),
    `actor_regions.*` (4/4), and `exploration.*` (8/8: `open_world`,
    `open_world_east`, `open_world_m6`, `combat_swings`, `summon_spells`,
    `dynamic_player_enrollment`, `death_hostility_reset`, `guard_arrest_jail_ai`;
    `build/logs/step7_*.log`).
  - Windows x64 (`build/vnext-product`, 2026-12-11, `EXIT=0`): `openmw.exe` linked;
    targeted passes across `tes3mp_protocol_tests --filter protocol.compact_wire` (1/1),
    `tes3mp_transport_tests` (4/4), `tes3mp_client_session_tests` (5/5),
    `tes3mp_server_app_tests` (17/17),
    `openmw_tes3mp_adapter_tests` (`personal_dialogue`, `remote_locomotion_coordinates`),
    `tes3mp_native_unit_tests --filter native.unit.ai_magic.` (20/20), and
    `tes3mp_native_integration_tests` (`death_hostility_reset`, `guard_arrest_jail_ai`).
- **Python gates (`EXIT=0`):** `test_run_tes3mp_runtime_safety.py` (10/10),
  `test_product_build_presets.py` (10/10), `test_tes3mp_target_boundaries.py` (18/18),
  `test_ci_workflow.py` (2/2), `test_actor_presentation_evidence.py` (3/3),
  `test_inventory_contract.py` (3/3), `test_interactive_object_contract.py` (2/2),
  `test_wait_rest_contract.py` (3/3), `test_replicated_actor_contract.py` (8/8),
  `test_verify_vnext_legacy_exclusion.py` (8/8), `verify_openmw_patch_registry.py` +
  `test_openmw_patch_registry.py` (3/3), `test_vnext_documentation.py`, and
  `test_verify_vnext_baseline.py`.

## Next concrete action

1. Continue **M7 ([PLAN.md](PLAN.md#m7---establish-the-supported-modded-release))**:
   run a repeatable Tamriel Rebuilt open-world (`areas auto` / `TS3WLD01`) exploration,
   quest, combat, and restart proof, define and enforce gameplay vs visual-only client
   resource classification (allowing client graphics/mesh/texture mods while rejecting
   gameplay loadout mismatches), and measure active-cell work, memory/RSS, queue
   depths, and long-session stability across platforms to set performance and player limits.
