# Current state and next action

**Active: M5 ([PLAN.md](PLAN.md)). M4 closed, 2026-10-06.**
Route in [DECISIONS.md](DECISIONS.md): **pragmatic co-op scope model (Option B)**
(shared non-destructive town/world state; personal dialogue, journals, acquisition rights
and rewards; physical scoping reserved for genuinely destructive/conflicting outcomes) and
**architectural consolidation** on one canonical runtime layout before M6 persistence.

## M5 Slice 6 consolidation cutover — Phase 1 complete (verified)

Retired the V3–V98 descriptor version ladder, ~57 legacy feature-flag booleans, 16-magic
`PersonalScripts` flag ladder, 50+ stacked actor-campaign magics, 12x per-tick wrapper
copies, `world_script_campaign.hpp`, `capture_native_inventory_desktop.py` and >18k lines
of V3–V77 legacy tests (>21k net lines removed). `components/tes3mp` boundaries are untouched.

- **One canonical layout:** `native-runtime-1` ([inventory_host.hpp](../../apps/tes3mp-server/native/inventory_host.hpp),
  [bootstrap.cpp](../../apps/tes3mp-server/native/bootstrap.cpp)),
  flat `CanonicalActorCampaignMagic` with O(1) slice patching
  ([actor_campaign.hpp](../../apps/tes3mp-server/native/actor_campaign.hpp),
  [player_physics.hpp](../../apps/tes3mp-server/native/player_physics.hpp)) and
  unified `PersonalScripts::CanonicalMagic` ([personal_script.hpp](../../apps/tes3mp-server/native/personal_script.hpp)).
- **Fixes landed with cutover:** Argonian beast-race derived footwear check passes in
  `chargen-installer`, and regionless exterior wilderness cells load cleanly without startup
  rejection (runtime `SunDamage` still fails closed when a weather region is absent).
- **Verified consolidated build & narrow tests:**
  - Builds: `tes3mp_server`, `tes3mp_native_bootstrap`, `tes3mp_native_melee_tests`,
    `tes3mp_native_exploration_tests`, `tes3mp_native_loadout_tests`,
    `tes3mp_native_dialogue_tests`, `tes3mp_native_world_script_tests`
    (`build/logs/step3-build-core2.log`, `build/logs/step5-build-tests2.log`,
    `build/logs/step5-build-fix5.log`).
  - Narrow runs: `tes3mp_native_world_script_tests` (`script-banks`),
    `tes3mp_native_dialogue_tests` (15/15 filters), `tes3mp_native_melee_tests` (3/3 filters;
    `build/logs/step3-melee-*.log`), `tes3mp_native_loadout_tests` (`placed-containers`,
    `chargen-installer`, `player-physics`, `shared-script`, `dialogue-intents`,
    `story-encounter`, `story-relocation-return`, `story-npc-banks`, `quest-acquisition`,
    `story-parties`; `build/logs/step5-*.log`), `tes3mp_native_bootstrap` Seyda Neen `town`
    smoke export (`build/logs/step5-bootstrap-smoke.log`) and `tes3mp_native_exploration_tests`
    (`build/logs/step5-exploration2.log`).

## Prior end-to-end desktop & seam baselines

- **M4 / V79 physics & combat:** 60 Hz physics / 30 Hz commits
  (`build/m4-user-acceptance-player-v79-20261006-live-01/operator-acceptance.json`,
  `build/player-physics-desktop-{impaired-16,restart-04}/result.json`). TR remains appearance-only.
- **Connected Seyda Neen town & rendered quests (pre-cutover captures; scripts updated to `native-runtime-1`):**
  nine areas, authored AI, town dialogue, Fargoth's Ring, Vodunius Nuccius and Lookout stump
  (`build/town-ai-{desktop-08,restart-04}/result.json`,
  `build/connected-interiors-{desktop-03,restart-05}/connected-interiors.json`,
  `build/town-dialogue-{desktop-11,restart-01}/town-dialogue.json`,
  `build/m5-town-{ring,nuccius}-desktop-*/result.json`,
  `build/m5-generic-activation-{stock-desktop,stock-restart,desktop-02}/result.json`).
- **Engine/unit seams not yet live in town server:**
  - [ReferenceStateRouter](../../apps/openmw/mwscript/referencestaterouter.hpp) (currently binds `source`/`player` only;
    `build/logs/m5-reference-effects{,-npc-banks,-source-waits}.log`).
  - Scoped `MWLua` (`build/logs/m5-script-context-lua-{context,rollback,stock}.log`), not yet
    wired into `InventoryHost` or `InventoryService`.
  - Unchanged `MV_DeadTaxman`, `MV_TraderAbandoned` and TR *Duel of Riddles* pass standalone
    `PersonalScripts` harnesses (`build/logs/m5-town-lookout-quest-content.log`,
    `build/logs/m5-tr-quest-preflight.log`).

## Known runtime ceilings and debt

- **Hardcoded 2-player arrays** (`InventoryServiceBinding`, `EquipmentRuntime`,
  `InventoryHost`, `actor_campaign.hpp`).
- **Static startup world bounds:** `≤256` cells, `≤37` actors/summons, `16` personal-script
  instances.
- **Manual per-quest `native.txt` admission** (`personal_scripts`, `acquisitions`,
  `container_activation`) instead of content-driven runtime discovery.
- **Monolithic `inventory_service.cpp`** (~14k lines) awaiting decomposition alongside the
  N-player and dynamic-cell refactor.

## Next concrete actions

1. **Lift prototype scale ceilings on the consolidated `native-runtime-1` base** ([PLAN.md](PLAN.md)):
   replace hardcoded 2-player arrays with dynamic N-player state, replace static startup
   cell/actor/instance caps with on-demand cell residency and bounded dynamic tables, and
   replace manual `native.txt` quest tables with content-driven runtime admission.
2. **Bind foreign actor/container state under Option B** via `ReferenceStateRouter` and wire
   admitted `MWLua` into `InventoryHost`/`InventoryService`, then re-verify live desktop town
   captures (`MS_FargothRing`, `MS_Nuccius`, full unchanged `MS_Lookout` and a live TR quest).
