# Current state and next action

**Active: M5 ([PLAN.md](PLAN.md)). M4 closed, 2026-10-06.**
Route in [DECISIONS.md](DECISIONS.md): **pragmatic co-op scope model (Option B)**
(shared non-destructive town/world state; personal dialogue, journals, acquisition rights
and rewards; physical scoping reserved for genuinely destructive/conflicting outcomes) and
**architectural consolidation** on one canonical runtime layout before M6 persistence.

## M5 Slice 6 ceilings lifted on `native-runtime-1` (verified)

Phase 1 retired the V3–V98 descriptor ladder, ~57 legacy feature-flag booleans, 16-magic
`PersonalScripts` flag ladder, 50+ stacked actor-campaign magics, `world_script_campaign.hpp`
and >18k lines of V3–V77 legacy tests (>21k net lines removed). Slices 1–3 lifted all
remaining prototype ceilings on `native-runtime-1` while keeping `components/tes3mp`
independent of OpenMW, rendering, OpenXR, OS and transport libraries (only
`MaximumContentCellSpaces`/`MaximumContentCells` raised in
[content_identity.hpp](../../components/tes3mp/include/tes3mp/content_identity.hpp)):

- **Slice 1 — Dynamic N-player state (`1..256` keyed by `PlayerId`):** replaced hardcoded
  2-player arrays (`std::array<..., 2>`, `0`/`1` slots, `2 + npcIndex` offsets) across
  `apps/tes3mp-server/native/` onto `native-runtime-1` (`players auto`, `actors "BASE"`),
  `TS3SESN1` ([equipment_session.hpp](../../apps/tes3mp-server/native/equipment_session.hpp)),
  12-word `CanonicalActorCampaignMagic`
  ([actor_campaign.hpp](../../apps/tes3mp-server/native/actor_campaign.hpp)) and
  `PersonalScripts::CanonicalMagic`
  ([personal_script.hpp](../../apps/tes3mp-server/native/personal_script.hpp)). Fixed
  `PreparedPlainEquipment::State::capture` vector-reallocation hazard and regionless
  wilderness loading.
- **Slice 2 — On-demand cell residency, lifted world caps & service decomposition:**
  split monolithic [inventory_service.cpp](../../apps/tes3mp-server/native/inventory_service.cpp)
  into 7 subsystem files (`inventory_service{_internal.hpp,_helpers,_recovery,_stories,_player,_projection,.cpp}`).
  Lifted startup bounds to 65,536 cells (`MaxActiveProcessingCells = 512`), 2,048 campaign
  actors, 256 dynamic actors, 8,192 containers, 256 active characters, 512 stories and
  4,096 personal-script instances (`8 MiB` image). Implemented demand-filtered
  `InteriorActorScene` & lazy `PlacementScene` residency with shared `DetourNavigator`
  recenter hysteresis (`4096` units), shared-child `ActorMeta` reuse and saved-witness
  restart demand ([actor_scene.hpp](../../apps/tes3mp-server/native/actor_scene.hpp),
  [inventory_host.cpp](../../apps/tes3mp-server/native/inventory_host.cpp)).
- **Slice 3A — Content-driven story/quest admission:** added
  [content_admission.hpp](../../apps/tes3mp-server/native/content_admission.hpp)
  (`stories auto|none` in [inventory_host.hpp](../../apps/tes3mp-server/native/inventory_host.hpp)
  and [bootstrap.cpp](../../apps/tes3mp-server/native/bootstrap.cpp)) to discover scripted
  NPC stories, `OnActivate` container activations, companion script banks and container
  quest-item acquisitions directly from ESM content gated by OpenMW's `SharedWorldScript`
  compiler. Retired manual Seyda Neen quest tables from
  [setup_fresh_seyda_playtest.py](../../scripts/setup_fresh_seyda_playtest.py).
- **Slice 3B — Option B foreign actor/container routing:** extended
  [worldscript.hpp](../../apps/openmw/mwscript/worldscript.hpp) (`MaximumForeignTargets = 62`),
  [personal_script.hpp](../../apps/tes3mp-server/native/personal_script.hpp) and
  [inventory_service_stories.cpp](../../apps/tes3mp-server/native/inventory_service_stories.cpp)
  to bind admitted foreign NPCs and containers via `MWScript::ReferenceStateRouter` in both
  dialogue and scheduled ticks, with per-character isolation, container capability gating
  and durable encode/restore.
- **Slice 3C — Live host `MWLua` runtime:** added
  [lua_runtime.hpp](../../apps/tes3mp-server/native/lua_runtime.hpp) (`TS3LUA01`),
  wired capability-gated `MWLua` (`GLOBAL`/`NPC`/`CONTAINER`/`CUSTOM`, skipping client
  `PLAYER`/`MENU`/`LOAD`) into `InventoryHost`, `InventoryService` and `ActorCampaign` with
  deterministic server clocks/timers, local object event routing, strict fail-closed API
  rejection, atomic rollback on durability/runtime failure and exact save/restart recovery.

## Verified evidence

- **Builds:** `tes3mp_server`, `tes3mp_native_bootstrap`, `tes3mp_native_exploration_tests`,
  `tes3mp_native_world_script_tests`, `tes3mp_native_loadout_tests`,
  `tes3mp_native_script_context_tests`, `tes3mp_native_dialogue_tests`
  (`build/logs/slice3c-build-all.log`, `build/logs/slice3c-relink.log`).
- **Narrow tests (all `EXIT=0`):**
  - Slice 3C live host `MWLua`: `tes3mp_native_exploration_tests ... lua` (2 scripts, 2 local
    NPCs, skipped `PLAYER` UI script, durability rollback, timer + local events, exact restart
    & runtime error rollback, fail-closed `openmw.ui` / mixed-flag rejection;
    `build/logs/slice3c-lua.log`), `script_context_tests` (`lua-context`, `lua-rollback`,
    `cross-script`; `build/logs/slice3c-*.log`).
  - Slice 3A/3B: `world_script_tests` (`content-admission` on vanilla Seyda Neen: 3 stories,
    1 acquisition, 1 scripted container, 2 CharGen scripts skipped; `foreign-router`;
    `build/logs/slice3c-content-admission.log`, `build/logs/slice3c-foreign-router.log`),
    `tes3mp_native_bootstrap` Seyda Neen `town` smoke export (`build/logs/slice3a-bootstrap.log`).
  - Slice 2 scale & Slice 1 N-player regressions: `exploration_tests` (`scale`: 300 cells,
    48 actors, 24 personal-script instances, on-demand terrain `0->57->62 << 300`, exact
    unload/restart; `3p`; `build/logs/slice2-scale.log`, `build/logs/slice3c-3p.log`),
    `world_script_tests` (`personal-scheduling`, `script-banks`), `actor_region_tests`,
    `loadout_tests` (`door-codec`, `story-encounter`), `dialogue_tests` (`recovery`).
- **Prior desktop baselines (pre-cutover captures):** M4 physics/combat
  (`build/m4-user-acceptance-player-v79-20261006-live-01/operator-acceptance.json`),
  connected Seyda Neen town & quests (`build/town-ai-{desktop-08,restart-04}/result.json`,
  `build/m5-town-{ring,nuccius}-desktop-*/result.json`,
  `build/m5-generic-activation-desktop-02/result.json`).

## Next concrete actions

1. Re-run live rendered desktop Seyda Neen town capture on `native-runtime-1` with
   `stories auto` (`MS_FargothRing`, `MS_Nuccius`, unchanged `MS_Lookout`, restart) and
   verify a live Tamriel Rebuilt quest + `.omwscripts` mod on desktop.
2. Begin **M6 ([PLAN.md](PLAN.md))**: versioned SQLite/durable campaign store, crash-safe
   recovery and live-server operations on the consolidated `native-runtime-1` layout.
