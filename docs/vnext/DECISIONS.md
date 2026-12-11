# Durable decisions

## Product, authority and reuse

**OpenMW gameplay:** reuse content/mechanics/scripts, including TR; no independent
formulas/catalogs/quest language. Keep baseline 0.51.0; evidence gates compatibility.

**Boundaries:** portable `components/tes3mp`; app-local OpenMW runtime and dependency checks.
OpenMW resolves plugins/scripts/settings/resources bound to campaign identity.
Python packages/hashes, never interprets ESM. Unsupported behavior rejects closed.

**Authority:** server owns actors/objects/resources/time/outcomes. Clients submit
authenticated intent and present commits. Menus never pause scheduling; no NPC leases.

**M3 doors:** stock activation/reversal; contact expires after ten ticks or reconnect/reversal.

**Presentation is separate.** Clients own UI/visuals/audio. Bind gameplay identity
and bounded script contexts; never persist pointers, rendering or sessions.

## M4 actor simulation

**Runtime and ticks.** App-local OpenMW owns AI/physics/combat/loot. Stage intents,
resources, effects, wear, deaths, loot, RNG and receipts; persist atomically before
publication. Door contact precedes physics; avoidance persists. Simulate occupied areas
once; saturation pauses substeps and offline players freeze.

**Gameplay animation and collision.** CPU movement, hit/release keys and Bullet/navigation
collision survive null presentation. Durable ground-item membership/transforms drive
physics, projectiles, visibility and navigation before simulation; animated ground hulls
reject. Recovery never replays cues or rerolls active clips.

**Combat, magic and actor lifecycles.** Retain caster/target placement and life identity
through flight, timed/passive effects, diseases, wear, death and respawn. Payment commits
at release; death cancels active flights. Abilities/constants share ordered non-rerolling
rolls; bound equipment owns temporary identities and acyclic restoration links; summons
retain acyclic owner/source/life links and never respawn. Player deaths increment life
generation, clear that player's provoked `engagements` (and clear bounty/crime disposition
on Guard kills when `clear_bounty_on_guard_death` is enabled, default `true`), preserve
ordinary inventory/social/Mark state and reject stale-life requests.

**Movement, travel and AI.** Stock physics commits water, landing/drowning damage,
paralysis and levitation rules. Intervention, Mark/Recall, Lock/Open and soul capture
share durability. Authored AI routines use shared stock wander/travel/pathfinding with
durable origins/queues/clocks/RNG; combat and Command interrupt without resetting routines.
Unified per-actor `ActorAiState` generalizes singleplayer OpenMW AI across all ESM content
(dynamic `hello`/`fight`/`flee`/`alarm`, per-player hostility/alarm/pursuit/disposition,
tactical combat movement, potion use, werewolf fear, crowd avoidance, ambient idles/head
tracking/voice cues, guard-vs-creature and ally siding, and scoped MWScript AI/crime opcodes)
persisted in `TS3WLD01` v2. Multiplayer crime/guard/social boundaries:
- **Jail clock (A1):** Personal sentence (`JailScreen`, closest `prisonmarker`, stolen-item
  confiscation, personal rest + corprus worsening skip, stock 27-skill progression); shared
  world clock advances only when jailed solo.
- **Crime & evidence chests (A2):** Per-player bounty/aggro/pursuit on shared NPCs; stolen
  goods confiscate into the shared `"stolen_goods"` evidence chest (locked 50).
- **Unpaused forced arrest (A3):** Offender movement locks while mandatory guard arrest choices
  are open; closing dialogue, combat interruption, guard death, or disconnect resolves as
  Resist Arrest (bounty preserved).
- **Shared AI & social scope (A4/A5):** Authored ESM AI, combat, guards, crime, pickpocketing
  (`@pickpocket_open`/`@pickpocket_close`), and persuasion (`@persuade`) execute authoritatively
  on shared world NPCs; M5 private encounter scopes remain reserved for destructive/conflicting
  quest mutations.

**Player physics.** Protocol v2.0 admits independently sequenced latest-wins
controls/acknowledgements while inventory/combat remain reliable. Two stock 60 Hz steps
run per 30 Hz commit; bursts buy no simulation and inputs expire after 12 ticks. Clients
sync pending async physics worker results before restoring frames, replay bounded input
through stock physics (matching the latest unacked control's elapsed 0–2 substeps) against
cached live and inert hulls (up to 128), and decouple equipment-only updates from spatial
reconciliation. Blend 67ms; snap at 256 units or epoch changes. At 100ms ±25ms/10% loss,
reconciliation budgets allow max 35 / mean 8 units with one fixed-step tolerance
(excluding discontinuities).

## M5 implementation contract

Shared cooperative world with independent personal progression. Others may temporarily
interrupt opportunities, never permanently consume them. Personal choices retain
consequences. Unchanged scripts use proven OpenMW APIs; quest-specific names belong
only in proof fixtures, never in engine or server handlers.
[PLAN](PLAN.md#m5---complete-scripted-quests-independently-and-together) owns sequencing.

### Ownership and physical scope (pragmatic co-op model)

| Scope | Canonical state |
|---|---|
| Shared world | Exploration, NPC lives/combat, public loot, time/weather, and non-destructive town/world NPC routines, schedules and ordinary world state. |
| Character / personal | Journals/topics/choices, NPC disposition/relationships, personal script locals and owned story globals, attributed life-event cursors, non-depleting quest-item acquisition rights, provenance locks and reward receipts. |
| Scoped physical encounter | Reserved for genuinely destructive or mutually exclusive physical mutations: actor `Disable`/removal, persistent departure/relocation, long-lived escort/follow divergence, or exclusive access/scene changes. |

Each physical instance has one server writer; characters occupy one physical scope and
clients present committed state. Do **not** fork parallel pocket worlds for ordinary
shared town routines, dialogue checks or non-destructive world interactions—keep those
shared so co-op players inhabit one coherent town while personal dialogue, journals,
acquisition rights and rewards remain isolated per character.

Allocate a scoped physical encounter only when a story's destructive or conflicting
mutation would otherwise deny another player's opportunity (or on mid-invocation
conflict discovery via rollback and retry). Fork from validated committed state and
proven source reconstruction; never rewind live public combat. Persist A's departed or
escorted outcome without moving B's public opportunity or merging scoped mutations back
into public state. Lookup, dialogue, collision and combat respect scope boundaries;
forbid cross-scope hits/transfers/blockers. Creation, unload and rejoin never renew loot.
Safe return preserves committed personal consequences and player inventory identities.

### Scripted quest execution and runtime admission

Carry campaign/story/physical-scope, character, source reference/life, invocation and
causal-event identities through calls, callbacks, dialogue, timers and bounded target
routing (`ReferenceStateRouter`). Personal access without context rejects; never fall
back to the single-player protagonist. Run shared scripts once per scheduled instance,
independent of observer count.

Results are **committed**, **deferred**, or **rejected**. Stage locals/globals,
inventories/effects, RNG, events/cursors, timers and presentation together; discard
everything on defer/rejection and persist before publication. Retries consume neither
costs nor events twice. Prove Lua storage/state/effect rollback before wiring Lua into
the live host runtime.

Discover dependencies during execution; persist wake conditions and revalidate.
Distinguish temporary unavailability from absence caused by this character's own outcome.
Never deactivate waiting scripts or invent health/existence. Pause affected deadlines
during system waits while shared time continues; unsupported clock arithmetic rejects.

**Content-driven runtime admission:** Manual per-quest campaign tables in `native.txt`
(`personal_scripts`, `acquisitions`, `container_activation`) are migration scaffolding
for bounded proofs and do not scale to Morrowind or Tamriel Rebuilt. Transition to
automatic content-driven runtime discovery/admission gated strictly by proven OpenMW API
capabilities and declared numeric bounds (instructions, allocations, scopes, queues,
diagnostics). Unsupported opcodes, ambiguous origins or unbounded dependencies still
reject atomically.

### Acquisition, rewards and death

Public loot remains shared. Finite quest items use evidenced routes and durable
per-character rights keyed by character and source origin/occurrence, not item name or
absence. Loose/container quest items mint per-player rights on pickup/take while staying
available for others. Provenance locks quest items against drop and container/player
transfer while ordinary items stay droppable; scripted `RemoveItem` remains available.
Sale, consumption or surrender spends the right; restart, parties and scopes never
refresh it. Preserve provenance through stack/split and supported conversions; reject
ambiguous routes and unsupported conversions. Copied encounter loot creates no extra
public items; committed scripted rewards persist with `RewardReceipt`s.

M4 placement/life/death/corpse/deadline identity remains authoritative. Stock respawn
restores initially living placements while preserving story locals; authored corpses,
summons, deleted placements and scripted spawns never become public respawn sources.
Personal `OnDeath` cursors consume attributed history only on commit. Own failures
persist; foreign deaths wait. Credit requires causal participation or encounter
enrollment (preserving summon ownership, environmental attribution and eligible
pre-quest events); help-only events never advance the helper's story. Reserve a waiting
story's next eligible opportunity to prevent endless obstruction by repeated foreign kills.

### Activities and party addition

Reservations serialize short conflicting operations with fair bounded acquisition and
deadlock prevention; long activities belong to durable scopes, not global locks. Package
completion is not quest completion. Solo owner disconnect suspends coherently; resume
never resets progress, costs or rewards.

**Opt-in parties:** Persistent membership coordinates compatible personal stories in one
encounter without merging histories. Validate compatibility before enrollment;
incompatible players catch up independently or join as helpers (real resources/gear, no
story advancement or reward). Enrollment delegates shared choices to a controller;
dissenters withdraw or split safely before commitment. Freeze participants and
membership revision per causal step: execute shared physical outcomes once, evaluate
personal conditions/costs/progression/rewards separately per eligible member (shared kill
XP, individual stock-context rewards, never a split pool), and commit atomically with
per-character `RewardReceipt`s. Late join grants no past rewards; disconnect suspends
future participation while preserving earned rewards; leave/kick/dissolve preserves
independent continuation without duplicating items or scenes.

### Recovery and proof obligations

Persist scopes, origins, lives, acquisition/depletion, waits, reservations, clocks/RNG,
script state, party revisions and reward receipts coherently with gameplay. Bind content,
policy and runtime versions; exclude pointers and sessions. Stage and validate recovery
before installation; require explicit migration or fresh campaigns, never silent reset.
Prove contracts with arbitrary-name fixtures before unchanged-content acceptance,
including late mutation failure, waits, contention, isolation and retry/restart.
[PLAN](PLAN.md#m5---complete-scripted-quests-independently-and-together) owns acceptance.

Refactor owning [context](../../apps/openmw/mwscript/interpretercontext.cpp),
[dialogue](../../apps/openmw/mwscript/dialogueextensions.cpp),
[filters](../../apps/openmw/mwdialogue/filter.cpp),
[references](../../apps/openmw/mwscript/ref.cpp),
[queries](../../apps/openmw/mwscript/statsextensions.cpp),
[items](../../apps/openmw/mwscript/containerextensions.cpp),
[world operations](../../apps/openmw/mwscript/miscextensions.cpp) and
[scheduler](../../apps/openmw/mwscript/scriptmanagerimp.cpp). Preserve stock callers,
native authority and engine-independent networking.

## Consolidation, integrity and boundaries

**Retire prototype ladders before M6 persistence.** The V3–V98 descriptor versions,
boolean feature-flag matrices and ad-hoc layered codecs in
[inventory_host.hpp](../../apps/tes3mp-server/native/inventory_host.hpp) and
`inventory_service.cpp` were incremental stepping stones, not production save formats.
Consolidate onto one canonical runtime layout and retire superseded legacy versions once
regression coverage moves over; keep explicit versioned-domain checks so changed schemas
require fresh campaigns or explicit migration, never silent upgrades.

**Lift prototype scale ceilings before freezing M6 saves.** Replace hardcoded 2-player
arrays, static startup cell/actor caps (`256` cells / `37` actors) and fixed `16`-instance
personal-script tables with dynamic cell loading, N-player support and content-driven
script/dialogue admission so M6 generalized OpenMW-native persistence does not cement
two-player test limits.

**Open-world addressing and sparse `TS3WLD01` persistence.** Open-world campaigns derive
interior cell-space IDs deterministically from the loaded ESM (`apps/openmw/mwworld/cellspaceid.hpp`)
while `components/tes3mp` validates `ContentManifest::createOpenWorld(...)` without OpenMW
dependencies. Cells, actors, containers, doors, stories (FNV-1a IDs independent of visit
order) and stock dialogue catalogues admit on demand. Open-world story discovery derives
script uniqueness, foreign targets, linked containers, guest dialogue and claimed journals
from the full ESM store so `SharedWorldScript` identities remain invariant when explored
interiors preload on restart; open-world local server Lua objects bind to the deterministic
spawn neighborhood. `TS3WLD01` binds saves to a visit-independent `contentPolicyHash` and
persists only visited/mutated cells keyed by `CellId` + `placedRefId`; legacy static
`T3AREAS1`/`T3AREAS2` codecs are retired and rejected on load. Unpinned
cold cells evict live into `mDormantSavedCells` + `mDormantSavedStories` under LRU soft
watermarks or capacity pressure (and stay dormant across restarts) until lazy hydration on
revisit.

**Breaking Protocol v2.0, persistence v7, and legacy retirement.** Because vNext had no
prior production users, legacy migration baggage was retired in one breaking release:
- Protocol v2.0 (`ProtocolVersion(2, 0)`) replaces the 38-capability ladder with one
  optional capability (`vrPoseCapability()`), requiring compact scalable wire
  (`CompactPlayerControls`, MTU-chunked `CompactWorldSnapshotChunk`, scoped door/cell/equipment
  updates) and native-authoritative runtime only.
- Persistence format v7 drops retired non-native gameplay worlds (legacy globals, quests,
  factions, inventory, combat, interactive-object, actor, and script worlds) and retains
  canonical players, time/weather, and `TS3WLD01` native world state. Static `areas N`
  modes, legacy CLI mapping flags, `apps/tes3mp-headless-client`, baked `files/data/tes3mp/vanilla-*`
  packs, and obsolete Phase 1–13 / V46–V79 capture/probe scaffolding are removed.
- **CMake & CTest consolidation:** Per-layer test binaries (`tes3mp_protocol_tests`,
  `tes3mp_transport_tests`, `tes3mp_transport_gns_tests`, `tes3mp_server_core_tests`,
  `tes3mp_client_session_tests`, `tes3mp_server_app_tests`, `openmw_tes3mp_adapter_tests`,
  `tes3mp_native_unit_tests`, `tes3mp_native_integration_tests`) share the zero-dependency
  C++20 runner (`test_runner.hpp`, `--list`/`--filter`/`--verify-corpus`), gate behind
  `TES3MP_BUILD_TESTS`, register with CTest labels and `testPresets`, and inherit OpenMW's
  platform `CMAKE_RUNTIME_OUTPUT_DIRECTORY` (macOS `OpenMW.app/Contents/MacOS` bundle layout).

**Runtime integrity invariants:**
- Borrowed references retain destruction witnesses; validate lifetime and ownership before installation.
- Commit session, ordered intent, actor tick and wear together; recover inventories without rerolls or re-equipping.
- Time and regional weather advance at 30 Hz from OpenMW globals/REGN/fallbacks without downtime catch-up.
- Leveled actors select deterministically in placement order and persist without recovery rerolls; clients suppress local spawning.
- Container locks/contact and stack revisions stay separate; normalize unlocked FLTV to zero while preserving other authored bytes.
- Profile revisions bind coherent character installation; motion cannot raise inventory floors; live bindings renew resume-token expiry while disconnect stops renewal.
- Native 30 Hz commits buffer in memory between periodic atomic flushes (`save_interval_ms`, default `600000` ms / 10 min; `0` flushes every tick) and flush atomically on initial save creation, player disconnect, established roster change, and clean shutdown.
- Preserve session authentication, stale/retry rejection, bounded traffic and secret-free evidence. Direct-IP encryption lacks server identity authentication.
