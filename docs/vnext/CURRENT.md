# Current state and next action

**Active: M5 Slice 7 verified; ready to close M5 and start M6 ([PLAN.md](PLAN.md)). M4 closed, 2026-10-06.**
Route in [DECISIONS.md](DECISIONS.md): **pragmatic co-op scope model (Option B)**
(shared non-destructive town/world state; personal dialogue, journals, acquisition rights
and rewards; physical scoping reserved for genuinely destructive/conflicting outcomes) and
**architectural consolidation** on `native-runtime-1` before M6 persistence.

## M5 consolidated runtime & end-to-end content proof (verified)

`native-runtime-1` carries dynamic N-player state (`1..256`), on-demand cell residency
(65,536 cells / 2,048 actors / 4,096 personal-script instances across 7 decomposed
`inventory_service_*.cpp` files), content-driven story/acquisition admission
(`stories auto` in [content_admission.hpp](../../apps/tes3mp-server/native/content_admission.hpp)),
Option B foreign NPC/container routing via `MWScript::ReferenceStateRouter`, and live
capability-gated `MWLua` ([lua_runtime.hpp](../../apps/tes3mp-server/native/lua_runtime.hpp),
`TS3LUA01`), while keeping `components/tes3mp` independent of OpenMW, rendering, OpenXR,
OS and public transport types.

**Slice 7 end-to-end proofs & runtime fixes completed:**

- **Unchanged Seyda Neen quests with `stories auto` (`seyda-auto`):** proved
  `MS_FargothRing`, `MS_Nuccius`, full `MS_Lookout` (Hrisskar -> nighttime `lookoutScript`
  stepping `Fargoth->ForceSneak`/`AiTravel` via `ReferenceStateRouter` -> foreign stump
  stash -> `treestumpScript` activation -> foreign loot -> Hrisskar turn-in) and
  `MV_DeadTaxman` (Processus Vitellius corpse activation + non-depleting
  `bk_seydaneentaxrecord` + Socucius/Darvame/Thavere/Foryn multi-NPC chain, Choice 5 & 6)
  on one 21-cell `native-runtime-1` host with A/B isolation, durability rollback and exact
  save/restart recovery — zero manual quest tables.
- **Unchanged Tamriel Rebuilt quest with `stories auto` (`tr-auto`):** proved
  `Duel of Riddles` (`TR_M1_GS_MQ_4`, `TR_m1_Ultern` + `TR_m1_T_Eldale` in
  `"Gah Sadrith, Tel Darys: Upper Tower"`) on `Tamriel_Data.esm` + `TR_Mainland.esm` with
  concurrent A/B isolation, wrong-answer rollback and mid-quest + final restart recovery.
  Confirmed TR's client-mixed `Tamriel_Data.omwscripts` fails closed cleanly under
  capability gating.
- **Live `.omwscripts` server Lua + rendered desktop (`complete` & `restart`):** proved
  live `tes3mp_server.exe` + two rendered `openmw.exe` desktop clients bootstrapped with
  `tes3mp_native_bootstrap ... town` (`stories auto`) and a live `.omwscripts` mod
  (`GLOBAL` + `NPC` local + skipped `PLAYER`) through chargen, stock town dialogue,
  reconnect, crash-stop `.world-v2` persistence and restart recovery
  (`tick=0 bytes=4161` -> restored `tick=733 bytes=4230` -> `tick=1497`, zero Lua errors).
- **Engine/server gaps fixed & dead scaffolding retired:** fixed headless
  [containerstore.cpp](../../apps/openmw/mwworld/containerstore.cpp) enchantment-store
  null dereference; isolated terminal town departures (`MS_Nuccius` `Disable`) from
  blocking other stories in [personal_script.cpp](../../apps/tes3mp-server/native/personal_script.cpp);
  pinned `story.activity`/`foreign.activity` collision witnesses across cell unload/restart
  in [actor_scene.cpp](../../apps/tes3mp-server/native/actor_scene.cpp); initialized script
  locals on foreign quest-item pickups; enabled authored corpse activation in
  [inventory_service_stories.cpp](../../apps/tes3mp-server/native/inventory_service_stories.cpp)
  and [desktop_providers.cpp](../../apps/openmw/tes3mp/desktop_providers.cpp); admitted
  authored `AI_Follow`/`AI_Escort`/`AI_Activate` packages; filtered `StockDialogueStory`
  journals to referenced records (`MaximumCatalogueRecords = 8192`); allowed `.omwscripts`
  in [bootstrap.cpp](../../apps/tes3mp-server/native/bootstrap.cpp); fixed
  `prepareNativePlayerTick` skipping `mLuaRuntime` when personal scripts were present;
  retired obsolete `container_activation`, `ActivationSeed`, `--town-lookout` and
  `scripts/native_town_lookout_capture.py`.

## Verified evidence

- **Builds:** `tes3mp_server`, `tes3mp_native_bootstrap`, `tes3mp_native_exploration_tests`,
  `tes3mp_native_world_script_tests`, `tes3mp_native_dialogue_tests` (`build/logs/s7-build-final.log`),
  `openmw` product & desktop-evidence (`build/logs/s7-build-live.log`, `build/logs/s7-build-evidence-openmw.log`).
- **End-to-end & narrow tests (all `EXIT=0`):**
  - `tes3mp_native_exploration_tests ... seyda-auto` (`build/logs/s7-seyda-auto.log`).
  - `tes3mp_native_exploration_tests ... tr-auto` (`build/logs/s7-final-tr-auto.log`).
  - `tes3mp_native_exploration_tests ... lua` (`build/logs/s7-final-exp-lua.log`).
  - Live desktop `capture_native_town_dialogue_desktop.py` `complete` + `restart` with
    `stories auto` + `s7_live_mod.omwscripts` (`build/logs/s7-live-lua-complete.log`,
    `build/logs/s7-live-lua-restart.log`).
  - Regressions: `tes3mp_native_world_script_tests` (`content-admission`, `foreign-router`;
    `build/logs/s7-final-ca.log`, `build/logs/s7-final-fr.log`),
    `tes3mp_native_dialogue_tests` (`town-story`, `npc-banks`;
    `build/logs/s7-final-dt-town.log`, `build/logs/s7-final-dt-npcbanks.log`).
- **Doc gates:** `test_active_document_set_stays_small_and_unambiguous`
  (`build/logs/docs-budget.log`) and `test_active_local_links_resolve`
  (`build/logs/docs-links.log`).

## Next concrete action

1. Begin **M6 ([PLAN.md](PLAN.md))**: versioned SQLite/durable campaign store, atomic
   snapshot/WAL checkpoints, crash-safe recovery and live-server operations on the
   consolidated `native-runtime-1` layout (and retire remaining synthetic manual
   `personal_scripts`/`acquisitions` descriptor paths as M6 migrates fixtures).
