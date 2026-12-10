# Implementation plan

Sole roadmap; CURRENT.md holds status/next action. Advance verified slices.

## M1 - Prove the native loadout and runtime seam

**Outcome/exit:** headless OpenMW loading, winning records and plain/scripted/
enchanted inventories; atomic bounded diagnostics, real-loadout operations and
stock calculation parity under changed skills/settings. Keep startup/RSS,
dependencies, player assumptions, broad-link removal conditions and TR gaps in
ignored `build/`. Refactor unresolved coupling; loading alone is insufficient.

**Retire:** baker semantics after consumer coverage; retain hash/pack/malformed-input checks.

## M2 - Make engine mutations safe for two player contexts

**Outcome/exit:** two explicit players share native take/split/drop/equip and
enchanted/scripted mechanics, preserving identity, locals, soul, condition,
charge, equipment and dynamic records; separate presentation. Prove actor
isolation, coherent recovery and durable acknowledgments; stale input,
contention and failed writes leak no mutation, script effects or success.

**Retire:** independent inventory writers/client rebuilds after cutover; retain
identity/validation/failure tests. M6 generalizes persistence.

## M3 - Connect two clients to a shared modded world

**Outcome/exit:** two authenticated desktops share references/actors/containers/
doors/time/weather with bounded interest, identities/revisions, baselines,
commits and unload. Named TR graphical evidence covers containers/doors/weather,
late join/reconnect, contact expiry/reversal, disconnect/latency before M4's
server physics/NPC obstruction.

**Retire:** hand-enumerated cells/references and fixture-only production bootstrap;
retain small fixtures.

## M4 - Fight together using OpenMW mechanics

**Closed, 2026-10-06:** owner sign-off includes combined encounters and V79 player
cutover. [CURRENT](CURRENT.md) retains evidence/bounds/attribution; older open
captures predate closure. Accepted native melee/ranged/magic, NPC navigation/
collision/doors, effects/wear, lives/respawn/corpse loot and coherent recovery.
Exploration preserves adjacent combat, split/regroup/unload/reentry/reconnect/restart
without duplicate simulation. V79 meets [reconciliation budgets](DECISIONS.md#m4-actor-simulation);
older campaigns retain migration.

**Retain as regression contract:** stock weapon/attack modes, unarmed
fatigue/knockout/health, armor/block/resistances, spell sources/ranges/areas/order,
143 selectors/141 lifecycles including ExtraSpell and stock placeholders,
enchantments, AI, projectiles/ammunition, equipment/summons, presentation and
actor/life identity. Preserve stock restrictions, single writers, bounded input,
atomic failed writes and durable resources/RNG/effects/deaths/loot together.

Combined acceptance covers sustained overlapping melee/ranged/magic, two desktops/NPCs, varied vanilla/TR equipment,
latency/jitter/loss, simultaneous impacts, interruption/death/loot contention/respawn,
disconnect/restart during flight/effects/get-up and convergence without duplicate
costs/damage/loot. Retain stock-speed body/casting/recovery sampling, callback
suppression and shared collision. Captures prove exercised paths; owner acceptance
closes combined encounters.

**Boundary:** M5 owns general scripts, full AI packages and personal quest
credit/rewards; M7 broadens compatibility. Authored corpses/summons never become
permanent spawns. Preserve the accepted bounded runtime and shared calculations;
retire replaced independent writers only after replacement evidence.

## M5 - Complete scripted quests independently and together

**Outcome:** unchanged engine scripts support shared cooperative exploration,
independent personal progression and optional parties with individual rewards.
**Closed, 2026-12-08:** Slices 1–8 verified on `native-runtime-1`; M4 closed, 2026-10-06. The [M5 contract](DECISIONS.md#m5-implementation-contract)
defines the pragmatic co-op scope model (shared non-destructive town/world state;
personal dialogue, journals, disposition, acquisition rights and rewards; physical
scoping reserved for genuinely destructive/conflicting outcomes). Sequence bounded slices:

1. **Shared world first:** one context-free engine script executes once across two
   desktops with atomic failure, presentation separation and reentry/restart.
2. **Context and transactions:** scope `InterpreterContext`, reference lookup,
   dialogue filters, journals/topics and cross-script state with committed/deferred/rejected
   outcomes.
3. **Waits and death:** persist foreign-death waits, attributed `OnDeath` cursors,
   paused story clocks and oldest-wait reservations preventing repeated foreign-kill lockout.
4. **Physical scope and acquisition:** implement reservations, scoped destructive
   outcomes (disable/return/enable, persistent relocation/departure, escorts),
   non-depleting quest-item acquisition rights and provenance drop/transfer locks.
5. **Lua seam and rollback:** carry explicit context through `MWLua` bindings,
   storage, events and timers with atomic rollback/recovery at the engine seam
   before live-host admission.
6. **Consolidation and runtime admission:** retire superseded V3–V96
   descriptor/feature-flag scaffolding in `apps/tes3mp-server/native`, lift prototype
   2-player, static 256-cell/37-actor and 16-instance ceilings into one canonical
   runtime, replace manual `native.txt` quest tables with content-driven runtime
   discovery/admission, bind foreign actor/container effects under Option B via
   `ReferenceStateRouter`, and wire admitted `MWLua` into the live host.
7. **End-to-end content proof:** prove reusable services with arbitrary-name fixtures,
   then prove unchanged Seyda Neen (`MS_FargothRing`, `MS_Nuccius`, full `MS_Lookout`
   nighttime stash/turn-in, `MV_DeadTaxman`) and Tamriel Rebuilt quests live on the
   consolidated server with A/B isolation, concurrent dialogue, rollback, restart and
   retained M4 behavior.
8. **Party integration:** connect proven V96 opt-in party enrollment, controller
   delegation, dissent splits, helper roles, per-character stock rewards, shared kill XP
   and durable `RewardReceipt`s to live town/TR quests (late join, offline/leader
   handoff, leave/kick/rejoin and independent continuation).

**Acceptance:** satisfy the contract's proof obligations using arbitrary-name fixtures
and unchanged live content; no mutation leaks, duplicate public loot/spawns/rewards or
authored-corpse revival. Run stock script harnesses and filtered native tests individually.

**Retire:** bespoke quests, manual `native.txt` quest tables, superseded V3–V96
descriptor ladders/flags and unscoped callers after replacement evidence; retain
engine serialization and unsupported-API diagnostics.

## M6 - Restore the world and personal progression

**Closed, 2026-12-09:** sparse cell-keyed `TS3WLD01` persistence verified across
combined M4 combat, M5 opt-in parties, server Lua, Recall/Intervention travel,
Environment time/weather, cold-cell eviction, tamper/policy/retired-`T3AREAS1`
rejection, and a live two-client open-world desktop playtest across exterior seams,
dynamic interior entry, dialogue, and restart ([CURRENT](CURRENT.md)).

Persist dynamic definitions, references, actor/AI/effects, inventories, personal
quest/journal/faction state, reward receipts, scoped encounters, respawn
deadlines/generations, scripts, time/weather and RNG. Bind saves to content/policy/runtime
versions; exclude pointers/sessions. Reuse OpenMW serializers; stage and validate before
installing coherent recovery.

**Exit:** save/restart after M4 combat and M5 quests restores all clients' views.
Interrupted writes, mismatched content and duplicate reconnect requests preserve a
complete prior/new state and never duplicate rewards or items.

**Retire:** replaced ad-hoc binary codecs (`T3AREAS1` retired) and parallel persistence. Require explicit
resets or migrations; never maintain two worlds or silently drop progress.

## M7 - Establish the supported modded release

**Active:** breaking cleanup complete (Protocol v2.0, persistence v7, retired non-native worlds/static-area codecs/headless client/legacy scripts, CMake & CTest consolidation). Next: repeatable TR exploration/quests/combat with graphical mods and
restart; gameplay/visual resource classification. Test transitions, separate
regions, late joins, loadout mismatch and save continuation. Measure content size,
active-cell work, memory, queues and long-session stability across affected
platforms; agree performance/player limits. Publish evidenced compatibility.
