#ifndef TES3MP_NATIVE_INVENTORY_HOST_HPP
#define TES3MP_NATIVE_INVENTORY_HOST_HPP
#include <tes3mp/character_profile.hpp>
#include "../native_inventory_service.hpp"
#include "../native_environment_service.hpp"
#include <tes3mp/player_identity.hpp>
#include <filesystem>

namespace TES3MP::Native
{
    // V98 combines explicit NPC story/acquisition banks with V97 town dialogue,
    // authored routines and connected cells in one personal-state owner. The
    // catalogue stays stopped and cannot borrow a story's item/quest services.
    // Only explicitly configured scripts run. Fresh campaigns; no dummy clock.
    // V97 town dialogue binds a stock actor-filtered catalogue and compiles only
    // the selected unchanged result against existing scoped services. Greetings,
    // discovered topics, relationships and receipts share player durability.
    // A distinct personal-on-physics envelope needs no dummy shared script.
    // NPC scripts, item/scene changes and unavailable filters retain admission.
    // This fresh-campaign policy never upgrades V79/V96 saves implicitly.
    // V96 (`native-inventory-96`) adds opt-in party enrollment, live encounter
    // scope sharing, delegated controller choices, dissenting choice splits,
    // helper roles, per-character costs/rewards, durable reward receipts,
    // offline suspension/leader loss, controller reselection and leave/kick/rejoin
    // on top of V95.
    // V94 adds source-only AiTravel/AiEscort player in the single dry interior.
    // Stock AI policy/navigation/physics advance two private frames at most;
    // progress, pose, story banks and gameplay share durability. Offline owners
    // suspend; arrival retains its destination without credit, loot or new lives.
    // Nonrepeating zero-duration packages only; banks/other scene writes freeze.
    // Fresh images, capability 42; broader mutable/cross-cell AI remains closed.
    // V92 adds bounded attributed stock OnDeath cursors to V91 source banks.
    // V93 reserves the oldest wait's next canonical life until eligible credit;
    // combat admission/impacts and NPC targeting protect it without new loot/lives.
    // Both require fresh images, retain capability 41 and silent recovery.
    // Source health/ratio reads and journal wait/reservation status are admitted;
    // live parties/summons remain closed.
    // V91 persists one foreign-death source wait per story with unchanged banks,
    // pending invocation and a paused 30 Hz story clock. Named source queries
    // resume only on a newer living canonical life; no death-credit API.
    // Fresh images; existing private views restore silently.
    // V90 returns relocated scopes at a grounded quiescent boundary clear of
    // original/destination NPC and shared peer hulls. Occupancy commits with
    // gameplay; the private inert pose/origin/bank/receipts remain dormant.
    // Fresh images, unchanged capability 42; V94 separately admits bounded activities.
    // V89 admits source-only stock Position/PositionCell within the admitted
    // interior. Durable terminal poses own inert visibility/collision; no new
    // AI/combat/loot writer. Relocated scopes stay occupied until return is proven.
    // Fresh images, capability 42 and existing motion/suppression fields.
    // V88 executes bounded stock Enable on the detached disabled source at the
    // V87 safe-return boundary. Restoration/occupancy persist together while
    // terminal story state stays frozen. Only the living original life admits;
    // fresh images, unchanged capability 41 and presentation views.
    // V87 retains V86's terminal outcome as a dormant story. Grounded, living
    // online characters rejoin shared exploration beyond the NPC/peer hull
    // separation boundary during a quiescent durable tick. Fresh images only;
    // capability 41 already carries the unchanged suppression/replica views.
    // V78 optionally appends starting_items COUNT followed by quoted record,
    // quantity and equipment slot (-1 for unequipped), at most 64 entries.
    // The explicit campaign policy joins saved identity and grants once at
    // completion; omission preserves empty inventories in existing campaigns.
    // V76 wraps V75: unbound Target flight follows authoritative release facing;
    // collision selects recipients, retaining caster/recipient lives and object revisions.
    // Expanded sources retain bounded dimensions and capability-35 ordinal cues.
    // V72 composes player death attribution, life generations, owned-effect cleanup
    // and respawn with canonical spatial epochs. First bound position/configured
    // stats own respawn; ordinary inventory survives. Capability 32 clients required.
    // V70 owns bound-item instances and restoration links per actor/effect source.
    // V71 composes owned summon bodies, collision, inventories and actor/life targets.
    // Equipment, effect lifecycle, derived constants and generated IDs share the
    // existing actor/inventory commit; prior descriptors retain their layouts.
    // V80 opts a fresh V79 campaign into one context-free shared script:
    // `shared_script "record" globals COUNT "global"...` (0..16 owned globals).
    // Winning content and policy bind admission; one invocation per world tick
    // joins actor/inventory durability and committed ambient presentation.
    // Fresh campaign; desktop acceptance remains separate from headless checks.
    // V81 admits trusted personal calls; V82 schedules online characters/stories.
    // V83: personal_scripts COUNT story ID scripts COUNT script "record" running 0|1 ...
    // globals COUNT "global"...; 1..4 members/story, 16 mirrored instances total.
    // Ordered bank locals/running flags/ordinals and one global writer/story
    // join gameplay durability. Prior versions retain their single-script layouts.
    // V69 uses stock intervention selection with explicit player context and bound
    // destinations, stock object reach, Target/mixed Lock/Open and death-owned
    // soul capture. It retains V68 fields with a new discriminator; fresh campaign.
    // T3D2/capability 30 projects Telekinesis into stock client focus selection.
    // V68 persists stock Enable/DisableTeleporting through the bounded world-rule
    // script seam. Mark/Recall still pay when disabled or Recall has no Mark.
    // V67 stores independent player Marks and atomically stages paid Recall.
    // V66 binds four neighbors after shared placement/life-aware AI targeting.
    // V63 binds three neighboring NPCs to the collision scene and composed
    // actor/inventory tick. Player spells and physical projectiles resolve by
    // placement and life, including durable restart and respawn boundaries.
    // V62 gives each neighbor stock melee, effects, death and respawn state.
    // V61 binds combat stat/body slots to placement IDs in the actor campaign.
    // V60 binds the first neighboring NPC witness to another stock navigation
    // frame in the selected actor's collision world. Both frames join one
    // actor image and commit;
    // engagement drives pursuit. Combat still has one NPC slot.
    // V58 persists bounded, content-bound player AI context and selected source
    // with the actor campaign for trusted updates and stock aggression/Flee reach.
    // V57 persists the selected actor's Flee interval and destination, admits
    // bounded passive AI abilities and constant AI effects, and projects Charm
    // in T3D1/capability 29. Fresh campaigns required; older layouts remain.
    // V54 adds durable common disease/blight/curse membership and source effects.
    // V53 persists both players' bound cast resources, source/target life,
    // wind-up/release/recovery and cancellation in the same atomic actor image.
    // Payment occurs only at the release key; inactive scheduling pauses casts.
    // T3C8/capability 26 samples all casters through one presentation timeline.
    // Fresh campaigns required; V52 and older retain their layouts.
    // V52 persists NPC action IDs and body action/clip identities for timestamped
    // actor presentation. Requires a fresh campaign; older domains retain their layouts.
    // Owns loaded content/readers before the persistent inventory service.
    // The trusted startup descriptor is bounded text, in this exact order:
    // native-inventory-8
    // manifest HEX
    // config "OpenMW configuration directory"
    // players PLAYER_ID PLAYER_ID (already registered established characters)
    // actors "NPC_BASE" "NPC_BASE"
    // loot LEVEL SEED (trusted fresh-campaign leveled-loot inputs)
    // interior "INTERIOR_NAME"
    // cell interior:SPACE_ID
    // V50 retains participant-bound knockout/knockdown animation clocks through
    // their authored get-up tails, even after fatigue becomes nonnegative.
    // Stock health-hit knockdown rolls and recovery gate attacks/casts; inactive
    // participants pause. Death/respawn clear the body clocks atomically.
    // Requires a fresh campaign. Desktop knockout poses remain pending.
    // V49 advances player physical projectiles at 60 Hz against the selected NPC
    // and retained world/door collision scene. Velocity, substep age, launch
    // condition and terminal outcome persist with damage, wear, RNG and resources.
    // Launches survive disconnect/restart; fresh campaigns required. Eight records
    // bound simultaneous flight/receipts, not campaign shots. Terminal receipts
    // retire after the 64-tick input window once no saved swing references them.
    // NPC execution, player contacts, ammunition recovery and desktop remain pending.
    // V48 extends V47 bow/arrow release to crossbow/bolt and thrown weapons.
    // Stock weapon flags distinguish condition from consumable thrown sources;
    // zero-length wind-up uses shared stock random strength, saved with the RNG.
    // Bound shoot-release keys consume one projectile and persist its launch record
    // with fatigue and animation progress. V47/V48 retain their eight frozen launches.
    // V64 carries scripted and enchanted ranged sources through durable flight;
    // item scripts remain closed until contextual execution is available.
    // V46 schedules both players' melee intents through participant-bound
    // wind-up, release, KF hit and follow-through. Direction, requested strength,
    // weapon instance/record, target life and interruption persist atomically.
    // An intent requests a strength; the server advances to it before release.
    // Inactive/saturated areas pause. Active disconnect, source change, target
    // loss and hit recovery cancel; recovery never re-equips or rerolls a hit.
    // Fresh campaign required. T3C4/capability 22 projects committed player
    // swing sections and terminal interruptions without changing this save layout.
    // V45 selects each NPC melee direction with stock damage-weighted RNG
    // (uniform when unarmed). Selection RNG and the directional clip commit
    // together; recovery binds that clip without rerolling. Same image layout
    // as V44, distinct descriptor fingerprint; fresh campaign required.
    // The descriptor direction remains the idle sentinel. Player swing timing
    // uses the inherited immediate-hit path in V45 and older campaigns.
    // V44 equips selected carried melee weapons and repeats NPC swings using
    // their layered group/fallback and record speed. The descriptor still
    // chooses the direction. A distinct campaign saves the pre-release target
    // and clip recipe; recovery never re-equips. Fresh campaign required.
    // V43 binds each player's and the NPC's hit groups to their own layered
    // animation resources. The descriptor fingerprint owns those identities;
    // saved recovery must fit that participant's authored durations.
    // V42 persists Selected/Prepared/WindUp/Released/Recovery against bound KF
    // release keys, with immutable source/life/target and inactive-area pause.
    // Revalidation precedes payment; two distinct player casts compose with
    // the NPC in one tick. Timed attribute/skill arguments and mixed ranges
    // share the contact/effect path. T3C3 snapshots require capability 21.
    // V41 compares all carried/equipped weapon classes and compatible ammo,
    // admits equipped WhenUsed, and filters targets through server visibility.
    // V40 adds equipped melee weapon competition to automatic spell selection.
    // Shares stock damage/condition/hit/speed rating arithmetic; equipped
    // WhenUsed scheduling and ranged weapon selection remain pending.
    // Keeps V38 image layout; descriptor identity requires a fresh campaign.
    // V39 enables automatic known-spell selection for the unarmed selected NPC.
    // Nearest active living player, stock spell ratings, eight-tick admission,
    // one NPC flight at a time. Shared immediate launch; animation timing,
    // weapon competition and equipped WhenUsed scheduling remain pending.
    // Keeps V38 image layout; descriptor identity requires a fresh campaign.
    // V38 persists caster kind and life through projectiles, timed/constant
    // effects and NPC death history. Before V72, players retain life 1 across reconnect;
    // NPC placement/life attribution survives respawn on other targets.
    // Requires a fresh campaign; V37 and older retain their recovery layouts.
    // Trusted NPC spells/WhenUsed share player launch/contact/effect execution.
    // T3C2 publishes typed cast events; V39 adds automatic known-spell selection.
    // V37 adds constant effect arguments/ordinals, variable rolls, multiple sources
    // and all equipment slots. Attribute/skill fortification and six resistances
    // are supported; other constant behaviors reject. Maximum 512 instances.
    // Unchanged item instances retain rolls; respawn rolls fresh identities.
    // Requires a fresh campaign; V36 and older descriptors retain recovery.
    // V36 derives fixed Fortify Luck shirt instances from candidate equipment.
    // Item identity and caster survive restart; indefinite effects leave with
    // unequip/replacement. V36 requires a fresh campaign.
    // V35 carries bounded actor effect instances with source/caster identity,
    // rolled magnitude, resistance and active duration in the composed image.
    // Timed elemental/resource effects accrue on active ticks; timed resistance
    // feeds shared OpenMW melee/magic rules. Fresh campaign required.
    // V33 saves fatigue knockout for both players and the selected NPC. Active
    // actors recover fatigue at the stock combat rate; knocked actors cannot
    // attack, and unarmed hits then damage health. Fresh campaign required.
    // V32 retains up to eight independently identified projectiles in one actor
    // tick/image, resolving concurrent contacts and deduplicating pending casts.
    // It requires a fresh campaign under native-inventory-32.
    // V31 adds direct player targets using server position contact and durable
    // target kind. It requires a fresh campaign under native-inventory-31.
    // V30 adds bounded Target area effects centered on server projectile
    // contact, with one committed outcome per affected actor. Fresh campaign.
    // V29 retains bounded one-second to one-hour Resist Magicka effects for
    // either caster or selected NPC. Expiry uses composed ticks and pauses for
    // offline players or inactive NPCs. It requires a fresh campaign.
    // V28 adds a source-tagged projectile and durable WhenUsed item charge.
    // It requires a fresh campaign under native-inventory-28.
    // V27 adds one durable, server-contacted Target spell projectile under
    // native-inventory-27 and requires a fresh campaign. Its launch cost,
    // in-flight state and resolved effect share composed actor ticks.
    // V26 uses V25's image under native-inventory-26 and requires a fresh
    // campaign. It admits base-known, Always Succeeds, fixed, zero-duration
    // Self Restore Health/Magicka/Fatigue spells through the composed combat tick.
    // V24 uses V23's image under native-inventory-24 and requires a fresh
    // campaign. At the selected NPC's KF hit key, detached OpenMW stats and
    // dedicated RNG resolve accuracy, fatigue and physical weapon damage.
    // The same durable tick includes condition in the nested inventory image;
    // a rejected write installs none of them. A player inventory intent at the
    // hit key composes with NPC weapon wear into one durable candidate.
    // Authenticated player weapon attacks resolve on that tick too. NPC death
    // is durable health state and opens the selected actor's corpse inventory.
    // V23 uses V22's fields under native-inventory-23 and requires a fresh
    // campaign. Its actor wrapper saves OpenMW-initialized combat attributes,
    // resources and skills for both players and the selected NPC, plus a
    // dedicated combat RNG. Equipped weapon condition remains in the nested
    // inventory image and is sampled from that owner during tick preparation.
    // V23 does not apply damage, costs, wear or death.
    // V22 uses V21's descriptor and adds server-owned release/target and
    // contact at the authored hit key. It requires a fresh campaign.
    // V21 uses native-inventory-21 with V20 fields, then adds
    // melee "ANIMATION_GROUP" "DIRECTION" SPEED. It binds the resolved KF
    // identity and saves the selected NPC's swing snapshot with each actor
    // tick. V21 requires a fresh campaign; contacts and combat are pending.
    // V20 uses native-inventory-20 with V19 fields and a fresh campaign. It
    // accepts one dry interior or 1..9 exterior cells within the first cell's
    // 3x3 neighborhood; the first cell owns the single selected NPC. Collision
    // references are deduplicated across cells, with stock LAND heightfields.
    // The declared neighborhood is retained as one scene until completion.
    // Physics positions determine exterior crossings, including signed edges.
    // Append `processing CELLS STEPS` after destination: 0..9 cells, 0..2
    // physics steps admitted per tick. Inadequate capacity pauses the complete
    // actor step, retaining destination/path/completion. These policy limits
    // may change on restart without changing the content-bound campaign.
    // Diagnostics report running, idle, cell/step saturation, dry-domain edge
    // and unavailable path; 256 nav tiles/2048 path points remain hard bounds.
    // An unavailable route stays pending. Source and destination appearances
    // coalesce to one actor; origin interest suppresses the authored local copy.
    // Beyond-domain travel, water, teleports and sliding neighborhoods await
    // later slices. V16..V19 retain their prior domains.
    // V19 uses native-inventory-19 with V18 fields and a fresh campaign. One
    // selected traveler sustains the bound interior independently of player
    // interest. The player/traveler union runs the existing composed tick once:
    // two 60 Hz steps, at most 8192 collision references, 256 navigation tiles
    // and 2048 path points. Unavailable paths retain demand and destination.
    // Completion releases an unoccupied scene; reload validates fresh resources
    // and restores the exact committed path, avoidance/RNG and collision frame.
    // Restart retains active/completed travel, with no wall-clock catch-up.
    // Cross-cell travel, general AI and multiple travelers remain unsupported.
    // V18 uses native-inventory-18 with V17 fields and a fresh campaign. The
    // selected NPC uses shared AiAvoidDoor timer/stuck/direction and steering
    // logic, then resumes its retained destination. Avoidance and its random
    // stream commit with physics, inventory and doors. Navigator geometry is a
    // derived cache synchronized to the queried angle image; rotation and the
    // end of avoidance rebuild the path. Background actors remain frozen; no
    // neighbor propagation, automatic door activation or general AI packages.
    // V17 uses native-inventory-17 with V16 fields and a fresh campaign. Bind
    // 1..128 automatically discovered ordinary doors to the same collision scene.
    // Each 30 Hz tick stages door proposals against all retained NPC hulls, then
    // two NPC physics steps against those door angles, alongside an inventory
    // intent. The existing area image is the sole durable door-angle owner.
    // Authenticated player reports still supplement server NPC contacts. Recovery
    // restores actor/path and door collision transforms together. Background NPCs
    // stay frozen; V17 retains contact-only behavior and authored navigation.
    // Unsupported doors remain frozen obstacles. Teleports remain unavailable.
    // V16 uses native-inventory-16 with V15 fields, one dry interior and a fresh
    // campaign. After `areas 1`, append `npc "NPC_BASE" "NAV_SETTINGS_FILE"`
    // and `destination X Y Z SPEED`. Exactly one living unscripted, nonleveled
    // NPC of that base is bound. Stock NPC hulls use base_anim/base_animkna;
    // resource bytes and navigation settings join the campaign fingerprint.
    // Frozen background geometry/actors remain collision obstacles; background
    // inventories, pickups/drops, doors and teleports are unavailable in V16.
    // Its owner inventory, physics frame, remaining engine path, contacts and
    // motion tick commit together, including one ordered inventory intent.
    // Two 60 Hz physics steps run per 30 Hz tick while either player occupies
    // the cell. Both leaving freezes the path. Recovery preserves it exactly.
    // Requires native-actor-motion capability; clients render committed motion
    // through the existing interpolation buffer. Player movement is unchanged.
    // V15 uses native-inventory-15 with V14 fields and a fresh campaign. The
    // initial campaign level and a separate seed stream drive OpenMW leveled
    // actor selection. Persist chosen records and chance-none in the area image;
    // recovery never rolls. Clients require native-leveled-actors capability.
    // Initially living unscripted actors only; AI/respawn/leveled corpses remain
    // unsupported. Marker identities own the chosen actors; at most 1024 markers
    // per campaign and 128 appearances/markers per neighborhood.
    // V14 uses native-inventory-14 and replaces the selected door with `doors auto`.
    // After the first wire cell comes `areas COUNT`, then COUNT-1 selector/cell
    // pairs. COUNT is 1..256. OpenMW discovers ordinary/teleport doors, shared
    // stores and placed items; tes3mp_native_bootstrap exports this descriptor
    // and matching manifest/client mappings from the real configuration.
    // Active scenes are the union of occupied interiors and player 3x3 exterior
    // neighborhoods. State survives resource release without rerolling loot.
    // Exterior position updates cross adjacent bound cells; interior travel
    // still uses committed teleports. Ground/doors and nearby player appearance
    // share neighborhood baselines. V14 requires the native-streaming capability
    // and a fresh campaign; its outer image saves every discovered ordinary door.
    // Bounds: 1024 shared stores, 8192 ground references, 192 ground references
    // per cell, 128 ordinary doors per cell / 4096 total, 32 teleports per cell.
    // Initial publication additionally limits each cell to 128 shared owners
    // and each player neighborhood to 128 actor appearances.
    // V13 uses native-inventory-13 with V12 fields and a fresh campaign. Either
    // interior selector may instead be `exterior X Y`, with the matching wire
    // `cell exterior:WORLDSPACE_ID:X:Y`. TES3 coordinates are bounded to
    // [-32768,32767]. OpenMW resolves winning/moved references and teleport
    // destinations; terrain queries reuse ESMTerrain vertices and stock triangles.
    // Two occupied cells pin their scenes; empty cells release scene/terrain
    // resources without reloading loot. The existing campaign-wide reference
    // budgets, selected ordinary door and door-only traversal still apply.
    // Drops crossing a bound exterior edge reject before mutation. This is not
    // adjacent-cell streaming or an automatically discovered world bootstrap.
    // V12 uses native-inventory-12 with V11 fields and a new campaign. OpenMW
    // globals initialize shared time; winning REGN records and imported weather
    // fallbacks initialize regional weather. One coherent world transaction saves
    // clock, selection timer, queued transitions and a dedicated OpenMW RNG stream.
    // All loaded regions advance at 30 Hz, including empty/interior-only sessions.
    // Legacy world-file time/weather fields no longer drive this domain.
    // V10 uses native-inventory-10, the V9 fields, then appends:
    // interior "SECOND_INTERIOR_NAME"
    // cell interior:SECOND_SPACE_ID
    // Both engine cells and wire IDs must be distinct. One bound ordinary door
    // remains in the first cell; 32 shared inventories / 64 world items are total
    // budgets across both. Active sessions pin the union of occupied interiors.
    // Empty cells release their OpenMW CellStores/query scenes and freeze door
    // motion. Canonical inventories/items/door and drop-cell membership survive
    // unloading in one session-format-6 image; returning never reloads loot.
    // V10 requires a new campaign. Existing V8/V9 identities remain unchanged.
    // V11 uses native-inventory-11 with the same fields. Discover at most 32
    // winning unscripted, unlocked, untrapped teleport doors connecting the two
    // interiors through OpenMW. Exterior/unbound/unsupported doors cannot activate.
    // Activation validates authenticated caller, cell, placement, revision and
    // reach; persists only that player's resolved destination and a new authority
    // epoch with the native image, then publishes the destination baseline.
    // Direct client cell changes are rejected; prior-epoch motion cannot undo
    // the teleport. Requires native-teleport-capable clients and a new campaign.
    // V8/V9/V10 remain unchanged; immutable teleport data needs no new save format.
    // V9 adds exactly one ordinary door to the coherent durable session. Use
    // native-inventory-9 and insert, between interior and cell:
    // door "ORIGIN_PLUGIN" REFERENCE_INDEX
    // The winning placement and descriptor version join content identity.
    // V8 campaigns remain V8; V9 requires a new campaign (no implicit upgrade).
    // Requires native-door-capable clients. The server commits activation and
    // motion; each client reports only contact with its local player. Reports
    // expire after ten observed server ticks and never supply door positions.
    // The item-placement scene still uses authored geometry for its floor rays.
    // V7 also binds 0..64 winning unscripted placed items. Their complete active
    // membership shares the inventory image; recovery never reloads placements.
    // Pickup consumes a whole world reference; drops split unequipped inventory
    // stacks. V8 resolves stock cursor/floor queries and item bounds on a headless
    // OpenMW scene, then commits the stationary position with the inventory image.
    // Model bytes join the saved content binding; camera input is bounded, without
    // additional reach, supporting-surface or overlap rules. The scene contains
    // initial unscripted non-actor geometry and committed world items in one interior.
    // V7 retains its earlier drop at the authoritative player position.
    // V7 permits an interior without shared stores; V6 retains its old domain.
    // V6 discovers winning containers, NPCs and creatures in one interior
    // (1..32 total shared inventories), sorted together by stable identity.
    // NPCs and weapon-bearing creatures auto-equip ordinary gear. Content-defined
    // corpses support take/put and replicated equipment; living access requires
    // unavailable theft/companion services. No AI, scripts, death transitions,
    // leveled actor spawning or corpse disposal are activated by inventory binding.
    // Any unsupported placement rejects the whole bootstrap with a diagnostic.
    // V5 retains container-only discovery. V5/v6 initialize player inventories
    // from their winning NPC bases, then shared owners, through one loot stream.
    // They auto-equip ordinary starting gear using stock NPC selection, without
    // importing character saves or running chargen/actor/item scripts. A script-free
    // WhenStrikes weapon may equip; other enchanted gear needs effect services.
    // Recovery never auto-equips.
    // Existing native-inventory-4 uses the legacy actor lines:
    // actors "NPC_BASE" COUNT "NPC_BASE" COUNT
    // shirt "CLOTHING_BASE"
    // Existing native-inventory-3 also remains supported by
    // replacing the interior line with:
    // container "INTERIOR_NAME" "ORIGIN_PLUGIN" REFERENCE_INDEX
    // Changing descriptor versions changes saved identity and requires a new campaign or
    // explicit migration; startup never discards a mismatched campaign.
    // Fresh contents use OpenMW fixed/leveled inventory loading. Recovery never
    // runs loot loading. Scripts, locks and traps require unavailable services.
    class InventoryHost
    {
        struct Impl;
        std::unique_ptr<Impl> mImpl;
    public:
        InventoryHost(const std::filesystem::path& descriptor, const ContentManifest& manifest,
            const PlayerIdentityRegistry& players, CredentialCrypto& crypto, std::span<const std::byte> restored);
        ~InventoryHost();
        std::optional<CharacterContentCatalog> characterContent(ContentManifestId manifest,
            Transform creation, Transform completion) const;
        ServerApp::NativeInventoryService& service() noexcept;
        ServerApp::NativeEnvironmentService* environment() noexcept;
    };
}
#endif
