# Current state and next action

**Active: M5 [PLAN.md](PLAN.md), bounded story encounters. M4 closed, 2026-10-06.**
[Host](../../apps/tes3mp-server/native/inventory_host.hpp): 60 Hz physics/30 Hz commits; preserve V77-85.

**M4/V79 split/regroup/recovery:** `build/m4-user-acceptance-player-v79-20261006-live-01/operator-acceptance.json`;
impaired movement/recovery: `build/player-physics-desktop-{impaired-16,restart-04}/result.json`.
TR remains appearance-only; scripts await M5 content proof.

**M5 execution:** contexts/banks commit with gameplay; unavailable services reject/defer,
offline suspends, recovery is silent. V80/V85 desktop proof:
`build/m5-ambient-desktop-{02,restart-01,ui-01}/result.json`,
`build/m5-dialogue-desktop-{06,restart-02}/result.json`.

**V85/capability 40:** authenticated stock dialogue/relationships/journals transact with banks. Accepted
2026-10-07: `build/m5-dialogue-ui-01/agent-signoff.json` and
`build/logs/m5-dialogue-operator-restart-01.log`. Rendered substitutions/disposition/journal UI:
`build/m5-dialogue-substitutions-{desktop-05,restart-02}/result.json`,
`build/m5-dialogue-disposition-{desktop-03,restart-02}/result.json`. NPC relationships/atomic recovery:
`build/logs/m5-npc-state{,-host}.log`; journal: `build/logs/m5-journal-host.log`.

**V86–88/capability 41:** one dry interior/NPC; rollback/retry Disable/return/Enable preserve
original lives, frozen outcomes and loot across visibility/physics/combat and silent recovery.
Native: `build/logs/m5-encounter-state-recheck-01.log`,
`build/logs/m5-encounter-{host,wire,stock}.log`,
`build/logs/m5-return-host-recheck-03.log`, `build/logs/m5-enable-{state,host-02,stock}.log`.
Rendered: `build/m5-encounter-restart-recheck-03/result.json`,
`build/m5-return-{desktop,restart}-recheck-02/result.json`,
`build/m5-enable-{desktop-02,restart-01}/result.json`.
GUI lifetime guard closes removed replicas.

**V89–90:** capability 42; [bounded stock relocation](DEVELOPMENT.md). Grounded
return clears original/destination/peer hulls, preserving original lives,
dormant outcomes and B's opportunity; recovery is silent.
Native: `build/logs/m5-relocation-return-{state,host-02,v89-state,enable-regression}.log`.
Rendered: `build/m5-relocation-return-{desktop,restart}-01/result.json`.

**V91-93:** durable foreign-death waits/paused clocks; newer-life wake
(`build/logs/m5-source-wait-{state,host-09}.log`). Attributed OnDeath and oldest-wait reservations
preserve own/pre-quest credit and B's opportunity without renewed loot/lives; stale/foreign/helper
credit rejects. Summons remain closed (`build/logs/m5-{life-event-{state,host-03,stock},opportunity-{state,host-03}}.log`).
Staged health reads/wait UI: `build/logs/m5-{health-{state-final,host-03},wait-adapter}.log`,
`build/m5-wait-v{92,93}-restart-credit-01/result.json`.

**V94–96 (#5–7):** independent stock escort/travel, multi-cell NPC banks, provenance locks,
party/helper choices, individual receipts and recovery. Scoped Lua rolls back/persists
state/storage/lifetimes. Unchanged content: Seyda Neen ring/Nuccius/lookout/taxman,
Pemenie and TR Duel of Riddles.
Native: `build/logs/m5-{activity-host,departure-host,activity-state}-final.log`,
`build/logs/m5-npc-bank-{state,script}.log`, `build/logs/m5-{npc-state,dialogue-stock,quest-audit,multi-cell-build}.log`,
`build/logs/m5-dialogue-{activities,npc-banks,parties,stock}.log`, `build/logs/m5-parties-{adapter,dialogue,all-dialogue}.log`,
`build/logs/m5-closeout-story-{activities,npc-banks,parties}.log`,
`build/logs/m5-{lua-build,script-context-lua-{context,rollback,stock}}.log`,
`build/logs/m5-{world-script-quest-audit,seyda-quest-preflight,tr-quest-preflight,seyda-content-preflight-final}.log`.
Rendered: `build/m5-quest-banks-{desktop,restart}-02/result.json`,
`build/logs/m5-quest-banks-{fixture,desktop,restart}-02.log`.

**Town/interiors:** fresh `town` (V97, AI policy 4): nine connected exterior/interior areas
(`build/logs/connected-town-startup-03.log`); unadmitted interactions closed.
Routines: `build/logs/town-ai-state-11.log`, `build/town-ai-{desktop-08,restart-04}/result.json`.
Scoped wander/pathgrid/clocks/RNG/private frames, replacement and A/B rollback/recovery:
`build/logs/m5-scripted-wander-{state-02,host-10}.log`; content: `build/logs/m5-wander-quest-content.log`.
Rendered activation/split/regroup/baselines/reconnect/restart:
`build/connected-interiors-{desktop-03,restart-05}/connected-interiors.json`.
Cold joins allow 60s; V95/96 personal images require fresh campaigns.
30 Hz control phase survives render rounding; native intake polls every ≤5ms:
`build/logs/town-player-cadence.log`, `build/town-player-after-01/movement.json`.
Bulk checksums/two retained saves: `build/logs/town-jitter-{native-persistence,crc}.log`.
V97 stock greetings/topics, scoped snapshots/frozen globals, closed quest writes:
`build/town-dialogue-{desktop-11,restart-01}/town-dialogue.json`;
rollback/recovery: `build/logs/town-dialogue-state.log`. Starter clothes grant once.

**Acquisition / V98 town:** `--fargoth-ring` explicitly admits unchanged `LocalState`, `ring_keley`,
`ring`/`MS_FargothRing` and the authored barrel route through existing story/acquisition/stock UI
transactions. Other NPC scripts stay closed. Single-stack copies retain the full source;
spent rights never renew. Native: `build/logs/m5-town-ring-{state-05,acquisition-host-02,client-routing-02,guards}.log`.
Rendered direct semantic UI, fresh nine-area town:
`build/m5-town-ring-{desktop-14,restart-03}/result.json` (A acquisition/surrender, spent
reconnect/restart, independent B completion, office transfers and coherent routines).
Detached inventories preserve stock non-item omission; unsupported scripts reject.
Prior fixture: `build/m5-acquisition-{desktop-09,restart-02}/result.json`.
Loose pickup/mixed Take All remain closed.

**Review safety:** no local dialogue fallback. Unadmitted ring take/mixed Take All,
helmet-consumption shortcuts, arbitrary placement scripts and animated object collision reject.
Checks: `build/logs/m5-acquisition-guards.log`,
`build/logs/m5-review-{dialogue-fallback,dialogue-client,quest-rights,quest-transfer,scene-admission}.log`.

**V98 Nuccius:** `--nuccius` admits Darvame/Nuccius dialogue, `MS_Nuccius` and `voduniusScript`.
`build/m5-town-nuccius-{desktop-12,restart-08}/result.json` proves purchase, cell-change
departure, recovery and B's independent completion. Private departures retain authored teleports
and restrict mutable interactions.
Native: `build/logs/m5-town-nuccius-town-story-03.log`.

**Next:** stock lookout in town. Broader host beast-profile derivation remains open.
