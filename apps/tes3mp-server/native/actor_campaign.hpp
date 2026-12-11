#ifndef TES3MP_NATIVE_ACTOR_CAMPAIGN_HPP
#define TES3MP_NATIVE_ACTOR_CAMPAIGN_HPP
#include "actor_ai.hpp"
#include "actor_spawns.hpp"
#include "magic_runtime.hpp"
#include "melee_animation.hpp"
#include "cast_animation.hpp"
#include "player_physics.hpp"
#include <apps/openmw/mwmechanics/boundequipment.hpp>
#include <apps/openmw/mwmechanics/meleestate.hpp>
#include <apps/openmw/mwmechanics/powercooldown.hpp>
#include <components/esm/attr.hpp>
#include <components/esm3/loadskil.hpp>
#include <tes3mp/spatial_types.hpp>
#include <array>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace TES3MP::Native
{
    inline constexpr size_t MaximumCampaignActors = 2048;
    inline constexpr size_t MaximumActorSceneImageBytes = 4 * 1024 * 1024;
    inline constexpr size_t MaximumWorldScriptImageBytes = 32768;
    inline constexpr size_t MaximumPersonalScriptImageBytes = 8 * 1024 * 1024;
    inline constexpr size_t MaximumLuaRuntimeImageBytes = 4 * 1024 * 1024;
    inline constexpr size_t MaximumActorProjectiles = 64;
    inline constexpr size_t MaximumActorTimedEffects = 2048;

    // Kind 1 is a durable player identity and life; kind 2 is a content placement and life.
    struct ActorCasterIdentity
    {
        uint64_t id = 0, kind = 0, life = 0;
        bool operator==(const ActorCasterIdentity&) const = default;
    };

    inline void validateActorCaster(ActorCasterIdentity caster, uint64_t generation, uint64_t playerGeneration = 1)
    {
        if (!caster.id || (caster.kind != 1 && caster.kind != 2) || !caster.life
            || caster.life > (caster.kind == 1 ? playerGeneration : generation))
            throw std::invalid_argument("Native caster kind or life invalid");
    }

    struct PlayerSwing
    {
        enum Interruption : uint64_t { None, Disconnected, SourceChanged, Incapacitated, TargetLost };
        uint64_t command = 0, source = 0, targetLife = 0, direction = 0, interruption = None;
        float strength = 0;
        std::string weapon, identity;
        MeleeAnimation::Snapshot state;
        uint64_t ammunition = 0;
        std::string ammoRecord;
        uint64_t target = 0;
        std::array<float, 3> aim{};
        uint64_t targetKind = 2; // 1 player, 2 NPC.
        bool pending() const { return interruption == None && state.mPhase != MeleeAnimation::Phase::Complete; }
        bool operator==(const PlayerSwing&) const = default;
    };

    struct BowProjectile
    {
        uint64_t caster = 0, command = 0, source = 0, ammunition = 0;
        uint64_t target = 0, targetLife = 0, releaseTick = 0;
        float strength = 0;
        std::string weapon, ammoRecord;
        std::array<float, 3> position{}, direction{};
        std::array<float, 3> velocity{};
        float condition = 1;
        uint64_t steps = 0, terminal = 0; // 0 flying, 1 collided, 2 expired.
        uint64_t casterKind = 1, casterLife = 1;
        uint64_t targetKind = 2; // Player targets use kind 1.
        std::optional<CellId> cell;
        bool operator==(const BowProjectile&) const = default;
    };

    struct ActorCampaignCast
    {
        enum Phase : uint64_t { Selected = 1, Prepared, WindUp, Released, Recovery };
        uint64_t actor = 0, life = 0, cast = 0, sourceKind = 0, source = 0;
        uint64_t targetKind = 0, target = 0, range = 0, elapsed = 0, phase = Selected;
        uint64_t targetLife = 0;
        bool operator==(const ActorCampaignCast&) const = default;
    };

    inline bool advanceCast(ActorCampaignCast& cast, const CastAnimation& timing)
    {
        if (cast.phase >= ActorCampaignCast::Released)
        { ++cast.elapsed; cast.phase = ActorCampaignCast::Recovery; }
        else if (cast.phase == ActorCampaignCast::Selected) cast.phase = ActorCampaignCast::Prepared;
        else if (cast.phase == ActorCampaignCast::Prepared) cast.phase = ActorCampaignCast::WindUp;
        else if (++cast.elapsed >= timing.releaseTicks)
        { cast.phase = ActorCampaignCast::Released; return true; }
        return false;
    }

    struct ActorDeathEvent
    {
        uint64_t life = 0;
        uint64_t tick = 0;
        uint64_t killer = 0;
        uint64_t killerKind = 0, killerLife = 0;
        bool operator==(const ActorDeathEvent&) const = default;
    };

    struct ActorCampaignCombat
    {
        struct NeighborAttack
        {
            std::string identity;
            std::string weapon;
            MeleeAnimation::Snapshot state;
            uint64_t target = 0, action = 0, source = 0, direction = 0;
            bool contact = false;
            uint64_t targetKind = 0, targetLife = 0;
            bool operator==(const NeighborAttack&) const = default;
        };
        struct PlayerAi
        {
            struct Faction
            {
                ESM::RefId id;
                int rank = 0;
                bool expelled = false;
                bool operator==(const Faction&) const = default;
            };
            std::vector<Faction> factions;
            int bounty = 0, crimeDisposition = 0;
            uint64_t drawState = 0;
            bool werewolf = false, knownWerewolf = false;
            std::optional<std::array<float, ESM::Skill::Length>> normalSkills;
            std::optional<std::array<float, ESM::Attribute::Length>> normalAttributes;
            struct CrimeEngagement
            {
                uint64_t witness = 0, tick = 0;
                int fight = 0;
                bool operator==(const CrimeEngagement&) const = default;
            };
            std::vector<CrimeEngagement> engagements;
            ESM::RefId selectedSpell;
            uint64_t selectedEnchantedItem = 0;
            std::optional<Transform> mark;
            int32_t currentCrimeId = 0;
            int32_t paidCrimeId = -1;
            std::vector<StolenItemEntry> stolenItems;
            std::optional<ActiveArrestSession> activeArrest;
            uint64_t pickpocketTarget = 0;
            uint64_t pickpocketTargetLife = 0;
            bool operator==(const PlayerAi&) const = default;
        };
        std::vector<PlayerAi> players;
        struct PowerUse
        {
            uint64_t actor = 0, source = 0, expiresMs = 0;
            bool operator==(const PowerUse&) const = default;
        };
        uint64_t powerClockMs = 0;
        static constexpr size_t MaximumPowerUses = 1024;
        std::vector<PowerUse> powers;
        std::vector<std::optional<ActorCampaignCast>> neighborCasts;
        struct PassiveCorprus
        {
            uint64_t actor = 0, source = 0, kind = 0;
            uint64_t nextMs = 0, observedMs = 0, worsenings = 0;
            bool operator==(const PassiveCorprus&) const = default;
        };
        std::vector<PassiveCorprus> passiveCorprus;
        struct PassiveApplication
        {
            uint64_t actor = 0, source = 0, kind = 0, ordinal = 0, startTick = 0;
            bool operator==(const PassiveApplication&) const = default;
        };
        std::vector<PassiveApplication> passiveApplications;
        struct ConditionSource
        {
            uint64_t actor = 0, source = 0;
            uint64_t nextWorseningMs = 0, lastObservedMs = 0, worsenings = 0;
            bool operator==(const ConditionSource&) const = default;
        };
        static constexpr size_t MaximumConditionSources = 128;
        std::vector<ConditionSource> conditions;
        static constexpr size_t StatCount = 8 + 3 + 27;
        using Stats = std::array<std::array<float, 5>, StatCount>;
        struct PlayerLife
        {
            uint64_t player = 0, generation = 1, bornTick = 0, respawnTick = 0;
            std::optional<Transform> spawn;
            Stats spawnStats{};
            std::vector<ActorDeathEvent> deaths;
            bool operator==(const PlayerLife&) const = default;
        };
        std::vector<PlayerLife> playerLives;
        std::vector<uint64_t> npcPlacements;
        std::vector<NeighborAttack> neighborAttacks;
        std::vector<Stats> actors;
        uint32_t rng = 1;
        bool levitationEnabled = true;
        bool teleportingEnabled = true;
        std::vector<bool> knockedDown;
        std::vector<uint32_t> knockoutFrame;
        std::vector<bool> hitKnockdown;
        std::vector<uint32_t> hitRecoveryTicks;
        std::vector<std::optional<PlayerSwing>> swings;
        std::vector<BowProjectile> arrows;
        std::vector<std::optional<ActorCampaignCast>> playerCasts;
        std::vector<std::string> playerCastResources;
        uint64_t npcAction = 0, npcTargetLife = 0;
        uint64_t fleeTarget = 0, fleeUntil = 0;
        std::array<float, 3> fleeDestination{};
        std::vector<uint64_t> bodyAction, hitGroup;
        struct DeathBody
        {
            uint64_t action = 0;
            uint32_t group = 0, frame = 0;
            bool operator==(const DeathBody&) const = default;
        };
        std::vector<DeathBody> deathBodies;
        std::vector<ActorAiState> actorAi; // Parallel to npcPlacements: uniform per-actor AI/crime/package state.
        size_t playerCount() const noexcept { return playerLives.size(); }
        bool operator==(const ActorCampaignCombat&) const = default;
    };

    struct ActorCampaignMelee
    {
        std::string identity;
        MeleeAnimation::Snapshot state;
        uint64_t target = 0, targetLife = 0;
        bool contact = false;
    };

    struct ActorCampaignLife
    {
        uint64_t generation = 1;
        uint64_t bornTick = 0;
        uint64_t respawnTick = 0;
        std::array<std::array<float, 5>, ActorCampaignCombat::StatCount> spawnStats{};
        std::vector<char> spawnActor;
        std::vector<char> spawnInventory;
        std::vector<ActorDeathEvent> deaths;
    };

    struct ActorCampaignProjectile
    {
        uint64_t caster = 0, source = 0, target = 0, generation = 0, expiresTick = 0;
        uint64_t sourceKind = 0, effectSource = 0;
        std::array<float, 3> position{}, step{};
        uint64_t targetKind = 2;
        uint64_t commandId = 0;
        uint64_t casterKind = 0, casterLife = 0;
        std::optional<CellId> cell;
        bool operator==(const ActorCampaignProjectile&) const = default;
    };

    struct ActorCampaignTimedEffect
    {
        uint64_t actor = 0;
        float magnitude = 0;
        uint64_t expiresTick = 0;
        // sourceKind: 0 cast spell, 1 used item, 2 strike item, 3 equipment, 4 condition, 5 authored passive ability.
        uint64_t effectIndex = 0, caster = 0, source = 0, sourceKind = 0;
        float resistance = 0;
        uint64_t startTick = 0, durationTicks = 0;
        // 0: no argument; 1..8: attribute; 9..35: skill. Ordinal preserves duplicate effects.
        uint64_t argument = 0, ordinal = 0;
        uint64_t casterKind = 0, casterLife = 0;
        uint64_t beneficiary = 0;
        bool equipmentApplied = false;
        std::array<MWMechanics::BoundEquipmentItem, 2> boundItems{};
        bool operator==(const ActorCampaignTimedEffect&) const = default;
    };
}
#endif
