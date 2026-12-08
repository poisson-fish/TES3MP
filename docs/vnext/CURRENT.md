# Current state and next action

**Active: M5 ([PLAN.md](PLAN.md)). M4 closed, 2026-10-06.**
Route updated in [DECISIONS.md](DECISIONS.md): **pragmatic co-op scope model (Option B)**
(shared non-destructive town/world state; personal dialogue, journals, acquisition rights
and rewards; physical scoping reserved for genuinely destructive/conflicting outcomes) and
**architectural consolidation** before adding further ad-hoc V99+ persistence.

## Live server end-to-end (verified)

- **M4 / V79 physics & combat:** 60 Hz physics / 30 Hz commits
  ([inventory_host.hpp](../../apps/tes3mp-server/native/inventory_host.hpp)).
  `build/m4-user-acceptance-player-v79-20261006-live-01/operator-acceptance.json`,
  `build/player-physics-desktop-{impaired-16,restart-04}/result.json`. TR remains appearance-only.
- **Connected Seyda Neen town (V97/V98):** nine exterior/interior areas, authored stock AI
  routines, stock town greetings/topics, 30 Hz player control cadence and review safety guards
  (closing local dialogue fallback, loose pickup, unadmitted takes, mixed Take All, helmet
  consumption, unsupported scripts, animated ground collision).
  `build/logs/connected-town-startup-03.log`, `build/town-ai-{desktop-08,restart-04}/result.json`,
  `build/connected-interiors-{desktop-03,restart-05}/connected-interiors.json`,
  `build/town-dialogue-{desktop-11,restart-01}/town-dialogue.json`,
  `build/town-player-after-01/movement.json`, `build/logs/m5-review-{dialogue-fallback,dialogue-client,quest-rights,quest-transfer,scene-admission}.log`.
- **Live rendered town quests (via manual V98 `native.txt` switches):**
  - **Fargoth's Ring (`--fargoth-ring`):** non-depleting barrel acquisition, surrender, recovery
    and independent B completion (`build/m5-town-ring-{desktop-14,restart-03}/result.json`).
  - **Vodunius Nuccius (`--nuccius`):** purchase, private departure, recovery and B completion
    (`build/m5-town-nuccius-{desktop-12,restart-08}/result.json`).
  - **Generic container activation & Lookout checkpoint (`--lookout-stump`, seeded stage 20 /
    `fargothwalk=2`):** arbitrary placed empty containers bind authored scripts; A40/B20,
    recovery and independent B40 (`build/m5-generic-activation-{stock-desktop,stock-restart,desktop-02}/result.json`,
    `build/logs/m5-generic-activation-native.log`).
- **Bounded target dispatch:**
  [ReferenceStateRouter](../../apps/openmw/mwscript/referencestaterouter.hpp) routes up to 64
  staged targets while preserving caller `ExecutionContext`, wired into dialogue/scheduled banks
  (currently binding `source`/`player` only; `build/logs/m5-reference-effects{,-npc-banks,-source-waits}.log`).

## Verified at engine/unit seam only (not yet live in town server)

- **Scoped `MWLua`:** context, storage, events, timers and rollback/recovery pass
  `build/logs/m5-script-context-lua-{context,rollback,stock}.log`, **not yet wired into
  `InventoryHost` or `InventoryService`**.
- **Additional unchanged content records:** `MV_DeadTaxman`, `MV_TraderAbandoned` (Pemenie)
  and TR *Duel of Riddles* pass standalone `PersonalScripts` harnesses
  (`build/logs/m5-town-lookout-quest-content.log`, `build/logs/m5-tr-quest-preflight.log`),
  not yet live rendered town/world sessions.
- **M5 mechanics harnesses (V85–V96):** stock dialogue/journals/disposition (`build/m5-dialogue-ui-01/agent-signoff.json`),
  Disable/return/Enable (`build/m5-{encounter-restart-recheck-03,return-desktop-recheck-02,enable-desktop-02}/result.json`),
  relocation/return (`build/m5-relocation-return-{desktop,restart}-01/result.json`),
  foreign-death waits/`OnDeath` cursors/reservations (`build/m5-wait-v{92,93}-restart-credit-01/result.json`),
  escort/travel/wander (`build/m5-quest-banks-{desktop,restart}-02/result.json`) and
  V96 opt-in parties (`build/logs/m5-closeout-story-{activities,npc-banks,parties}.log`)
  are proven in dedicated fixtures and need integration into the consolidated town runtime.

## Known runtime ceilings and debt

- **Hardcoded 2-player arrays** (`InventoryServiceBinding`, `EquipmentRuntime`, `InventoryHost`).
- **Static startup world bounds:** `≤256` cells, `≤37` actors/summons, `16` personal-script
  instances (8 stories across 2 players).
- **Manual per-quest `native.txt` admission** (`personal_scripts`, `acquisitions`,
  `container_activation`) instead of content-driven runtime discovery.
- **Unretired V3–V98 scaffolding:** 74 `descriptorVersion` branches in `inventory_host.cpp`,
  ~65 feature booleans in `inventory_service.hpp`, and 14.6k-line `inventory_service.cpp`.
- **Host beast-profile derivation** remains open.

## Next concrete actions

1. **Start M5 Slice 6 consolidation cutover** ([PLAN.md](PLAN.md)): retire superseded
   V3–V96 descriptor/feature-flag paths into one canonical runtime layout, design and lift
   the 2-player / static-cell / 16-instance ceilings, and replace manual `native.txt` quest
   tables with content-driven runtime admission.
2. **Bind foreign actor/container state under Option B** through `ReferenceStateRouter`
   (arbitrary-name fixtures first, no quest-name handlers), then prove full unchanged
   `MS_Lookout` (nighttime stash + Hrisskar turn-in) and a live TR quest end-to-end.
