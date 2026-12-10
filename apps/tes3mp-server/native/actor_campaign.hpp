#ifndef TES3MP_NATIVE_ACTOR_CAMPAIGN_HPP
#define TES3MP_NATIVE_ACTOR_CAMPAIGN_HPP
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
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace TES3MP::Native
{
    inline constexpr uint64_t CanonicalActorCampaignMagic = 0x5243415433535354;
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

    struct ActorCampaign
    {
        std::span<const char> inventory, actor;
        uint64_t tick = 0;
        std::array<float, 3> velocity{};
        std::optional<ActorCampaignMelee> melee;
        std::optional<ActorCampaignCombat> combat;
        std::optional<ActorCampaignLife> life;
        std::vector<ActorCampaignLife> neighborLives;
        std::vector<ActorCampaignProjectile> projectiles;
        std::vector<ActorCampaignTimedEffect> timedEffects;
        std::string castResource;
        std::optional<ActorCampaignCast> casting;
        std::span<const char> dynamicActors;
        std::vector<uint64_t> characterPlayers;
        std::vector<std::span<const char>> characterProfiles, characterResources;
        std::vector<PlayerPhysicsState> playerFrames;
        std::span<const char> sharedScript;
        std::span<const char> luaRuntime;
        std::span<const char> personalScripts;
    };

    inline constexpr size_t CanonicalActorCampaignHeaderBytes = 12 * 8;

    inline std::vector<char> replaceActorCampaignPlayerPhysics(std::span<const char> bytes,
        std::span<const PlayerPhysicsState> states)
    {
        if (bytes.size() < CanonicalActorCampaignHeaderBytes || bytes.size() > MaximumNativeInventoryImageBytes)
            throw std::invalid_argument("Actor campaign size invalid");
        size_t offset = 0;
        if (getAreaWord(bytes, offset) != CanonicalActorCampaignMagic)
            throw std::invalid_argument("Actor campaign version mismatch");
        offset = 11 * 8;
        const auto oldSize = getAreaWord(bytes, offset);
        if (oldSize > bytes.size() - offset)
            throw std::invalid_argument("Actor campaign player physics slice invalid");
        std::vector<char> encoded;
        putPlayerPhysicsStates(encoded, states);
        const size_t tailSize = bytes.size() - offset - size_t(oldSize);
        if (encoded.size() > MaximumNativeInventoryImageBytes - CanonicalActorCampaignHeaderBytes
            || tailSize > MaximumNativeInventoryImageBytes - CanonicalActorCampaignHeaderBytes - encoded.size())
            throw std::invalid_argument("Actor campaign exceeds budget");
        std::vector<char> result;
        result.reserve(CanonicalActorCampaignHeaderBytes + encoded.size() + tailSize);
        result.insert(result.end(), bytes.begin(), bytes.begin() + 11 * 8);
        putAreaWord(result, encoded.size());
        result.insert(result.end(), encoded.begin(), encoded.end());
        result.insert(result.end(), bytes.begin() + offset + size_t(oldSize), bytes.end());
        return result;
    }

    inline std::vector<char> replaceActorCampaignPersonalScripts(std::span<const char> bytes,
        std::span<const char> personal)
    {
        if (bytes.size() < CanonicalActorCampaignHeaderBytes || bytes.size() > MaximumNativeInventoryImageBytes)
            throw std::invalid_argument("Actor campaign size invalid");
        if (personal.empty() || personal.size() > MaximumPersonalScriptImageBytes)
            throw std::invalid_argument("Personal script image size invalid");
        size_t offset = 0;
        if (getAreaWord(bytes, offset) != CanonicalActorCampaignMagic)
            throw std::invalid_argument("Actor campaign version mismatch");
        offset = 9 * 8;
        const auto oldSize = getAreaWord(bytes, offset);
        if (oldSize > bytes.size() - CanonicalActorCampaignHeaderBytes)
            throw std::invalid_argument("Actor campaign personal script slice invalid");
        const size_t prefixSize = bytes.size() - size_t(oldSize);
        if (personal.size() > MaximumNativeInventoryImageBytes - prefixSize)
            throw std::invalid_argument("Actor campaign exceeds budget");
        std::vector<char> result;
        result.reserve(prefixSize + personal.size());
        result.insert(result.end(), bytes.begin(), bytes.begin() + 9 * 8);
        putAreaWord(result, personal.size());
        result.insert(result.end(), bytes.begin() + 10 * 8, bytes.begin() + prefixSize);
        result.insert(result.end(), personal.begin(), personal.end());
        return result;
    }

    inline ActorCampaign readActorCampaign(std::span<const char> bytes)
    {
        if (bytes.size() > MaximumNativeInventoryImageBytes)
            throw std::invalid_argument("Native actor campaign exceeds image budget");
        size_t offset = 0;
        if (getAreaWord(bytes, offset) != CanonicalActorCampaignMagic)
            throw std::invalid_argument("Native actor campaign version invalid");
        const auto tick = getAreaWord(bytes, offset);
        const auto readFloat = [&](const char* error) {
            const auto bits = getAreaWord(bytes, offset);
            const float value = std::bit_cast<float>(uint32_t(bits));
            if (bits > UINT32_MAX || !std::isfinite(value)) throw std::invalid_argument(error);
            return value;
        };
        std::array<float, 3> velocity{};
        for (float& value : velocity)
        {
            value = readFloat("Native actor velocity invalid");
            if (std::abs(value) > 4096) throw std::invalid_argument("Native actor velocity invalid");
        }
        const auto inventorySize = getAreaWord(bytes, offset);
        const auto actorSize = getAreaWord(bytes, offset);
        const auto dynamicActorsSize = getAreaWord(bytes, offset);
        const auto sharedScriptSize = getAreaWord(bytes, offset);
        const auto personalScriptsSize = getAreaWord(bytes, offset);
        const auto luaRuntimeSize = getAreaWord(bytes, offset);
        const auto playerPhysicsSize = getAreaWord(bytes, offset);
        if (!inventorySize || !actorSize || actorSize > MaximumActorSceneImageBytes
            || dynamicActorsSize > 1024 * 1024
            || sharedScriptSize > MaximumWorldScriptImageBytes
            || personalScriptsSize > MaximumPersonalScriptImageBytes
            || luaRuntimeSize > MaximumLuaRuntimeImageBytes
            || playerPhysicsSize > bytes.size() - offset)
            throw std::invalid_argument("Native actor campaign header bounds invalid");

        // 1. Player physics frames (fixed offset slice for O(1) patching).
        const size_t physicsEnd = offset + size_t(playerPhysicsSize);
        auto playerFrames = getPlayerPhysicsStates(bytes.subspan(0, physicsEnd), offset);
        if (offset != physicsEnd)
            throw std::invalid_argument("Native player physics slice length mismatch");
        const size_t playerCount = playerFrames.size();
        for (const auto& state : playerFrames)
            if (state.root && state.inputTick > tick)
                throw std::invalid_argument("Player physics command clock invalid");

        // 2. Character profiles & resources.
        const auto characterCount = getAreaWord(bytes, offset);
        if (characterCount != playerCount)
            throw std::invalid_argument("Character player count mismatch");
        std::vector<uint64_t> characterPlayers(playerCount);
        std::vector<std::span<const char>> characterProfiles(playerCount), characterResources(playerCount);
        std::set<uint64_t> seenPlayers;
        for (size_t i = 0; i < playerCount; ++i)
        {
            characterPlayers[i] = getAreaWord(bytes, offset);
            if (!characterPlayers[i] || !seenPlayers.insert(characterPlayers[i]).second)
                throw std::invalid_argument("Character player domain invalid");
            for (auto* field : {&characterProfiles[i], &characterResources[i]})
            {
                const auto length = getAreaWord(bytes, offset);
                if (length > 32768 || length > bytes.size() - offset)
                    throw std::invalid_argument("Character field exceeds bound");
                *field = bytes.subspan(offset, size_t(length));
                offset += size_t(length);
            }
            if (characterProfiles[i].empty() != characterResources[i].empty())
                throw std::invalid_argument("Character resource binding absent");
        }

        // 3. Player lives (decoded early so caster/target player generations are available in one pass).
        ActorCampaignCombat state;
        const auto lifeCount = getAreaWord(bytes, offset);
        if (lifeCount != playerCount)
            throw std::invalid_argument("Player life count mismatch");
        state.playerLives.resize(playerCount);
        for (size_t idx = 0; idx < playerCount; ++idx)
        {
            auto& value = state.playerLives[idx];
            value.player = getAreaWord(bytes, offset);
            value.generation = getAreaWord(bytes, offset);
            value.bornTick = getAreaWord(bytes, offset);
            value.respawnTick = getAreaWord(bytes, offset);
            const auto present = getAreaWord(bytes, offset);
            if (value.player != characterPlayers[idx] || !value.generation || value.generation > UINT32_MAX || present > 1)
                throw std::invalid_argument("Player life identity invalid");
            if (present)
            {
                const auto cell = getActorProcessingCell(bytes, offset);
                std::array<int64_t, 3> position;
                for (auto& axis : position) axis = std::bit_cast<int64_t>(getAreaWord(bytes, offset));
                std::array<uint32_t, 3> rotation;
                for (auto& axis : rotation)
                {
                    const auto bits = getAreaWord(bytes, offset);
                    if (bits > UINT32_MAX) throw std::invalid_argument("Player spawn rotation invalid");
                    axis = uint32_t(bits);
                }
                value.spawn.emplace(cell, Position3(position[0], position[1], position[2]),
                    Orientation3(Turn32::fromValue(rotation[0]), Turn32::fromValue(rotation[1]),
                        Turn32::fromValue(rotation[2])));
            }
            for (auto& stat : value.spawnStats)
                for (float& number : stat)
                {
                    number = readFloat("Player spawn stat invalid");
                    if (std::abs(number) > 1e7f) throw std::invalid_argument("Player spawn stat invalid");
                }
            const auto count = getAreaWord(bytes, offset);
            if (count != value.generation - (value.respawnTick ? 0 : 1) || count > (bytes.size() - offset) / 40)
                throw std::invalid_argument("Player death history bound invalid");
            value.deaths.reserve(size_t(count));
            for (uint64_t i = 0; i < count; ++i)
            {
                ActorDeathEvent event{getAreaWord(bytes, offset), getAreaWord(bytes, offset),
                    getAreaWord(bytes, offset), getAreaWord(bytes, offset), getAreaWord(bytes, offset)};
                if (event.life != i + 1 || !event.tick
                    || (!value.deaths.empty() && event.tick <= value.deaths.back().tick)
                    || (event.killer ? (event.killerKind < 1 || event.killerKind > 2 || !event.killerLife)
                        : event.killerKind || event.killerLife))
                    throw std::invalid_argument("Player attributed death invalid");
                value.deaths.push_back(event);
            }
        }
        const auto playerGeneration = [&](uint64_t id) -> uint64_t {
            for (const auto& value : state.playerLives) if (value.player == id) return value.generation;
            return 0;
        };
        const auto validateCaster = [&](ActorCasterIdentity caster, uint64_t generation) {
            validateActorCaster(caster, generation, playerGeneration(caster.id));
        };

        // 4. Selected NPC melee state.
        ActorCampaignMelee melee;
        {
            const auto length = getAreaWord(bytes, offset);
            if (!length || length > 512 || length > bytes.size() - offset)
                throw std::invalid_argument("Native melee resource identity length invalid");
            melee.identity.assign(bytes.data() + offset, size_t(length));
            offset += size_t(length);
            if (melee.identity.find('\0') != std::string::npos)
                throw std::invalid_argument("Native melee resource identity invalid");
            const auto phase = getAreaWord(bytes, offset);
            if (phase > uint64_t(MeleeAnimation::Phase::Complete))
                throw std::invalid_argument("Native melee phase invalid");
            melee.state.mPhase = MeleeAnimation::Phase(phase);
            melee.state.mTime = readFloat("Native melee state nonfinite");
            melee.state.mStrength = readFloat("Native melee state nonfinite");
            const auto released = getAreaWord(bytes, offset), hit = getAreaWord(bytes, offset);
            if (released > 1 || hit > 1) throw std::invalid_argument("Native melee state bits invalid");
            melee.state.mReleased = bool(released);
            melee.state.mHit = bool(hit);
            melee.target = getAreaWord(bytes, offset);
            const auto contact = getAreaWord(bytes, offset);
            if (contact > 1 || (contact && (!melee.target || !melee.state.mHit))
                || (melee.state.mReleased && !melee.target))
                throw std::invalid_argument("Native melee contact state invalid");
            melee.contact = bool(contact);
            melee.targetLife = getAreaWord(bytes, offset);
            if (melee.target ? melee.targetLife != playerGeneration(melee.target) : melee.targetLife != 0)
                throw std::invalid_argument("NPC melee player target life invalid");
        }

        // 5. Combat state.
        const auto rng = getAreaWord(bytes, offset);
        if (rng < 1 || rng > 2147483646) throw std::invalid_argument("Native combat RNG state invalid");
        state.rng = uint32_t(rng);
        const auto levitation = getAreaWord(bytes, offset), teleporting = getAreaWord(bytes, offset);
        if (levitation > 1 || teleporting > 1) throw std::invalid_argument("Native world movement/travel rule invalid");
        state.levitationEnabled = levitation != 0;
        state.teleportingEnabled = teleporting != 0;
        {
            const auto count = getAreaWord(bytes, offset);
            if (count < 1 || count > MaximumCampaignActors || count > (bytes.size() - offset) / 8)
                throw std::invalid_argument("Native NPC placement count invalid");
            state.npcPlacements.reserve(size_t(count));
            for (uint64_t i = 0; i < count; ++i)
            {
                const auto placement = getAreaWord(bytes, offset);
                if (!placement || std::ranges::find(state.npcPlacements, placement) != state.npcPlacements.end())
                    throw std::invalid_argument("Native NPC placement identity invalid");
                state.npcPlacements.push_back(placement);
            }
            const size_t slots = playerCount + size_t(count);
            state.actors.resize(slots);
            state.knockedDown.resize(slots);
            state.knockoutFrame.resize(slots);
            state.hitKnockdown.resize(slots);
            state.hitRecoveryTicks.resize(slots);
            state.bodyAction.resize(slots);
            state.hitGroup.resize(slots);
        }
        for (auto& actor : state.actors)
            for (auto& stat : actor)
                for (float& value : stat)
                {
                    value = readFloat("Native combat stat invalid");
                    if (std::abs(value) > 1'000'000) throw std::invalid_argument("Native combat stat invalid");
                }
        // Validate player life chronology now that player health is decoded.
        for (size_t i = 0; i < playerCount; ++i)
        {
            const auto& value = state.playerLives[i];
            if (value.bornTick > tick || (!value.spawn && (value.generation != 1 || value.respawnTick))
                || (value.generation == 1 ? value.bornTick != 0
                    : value.bornTick <= value.deaths.at(size_t(value.generation - 2)).tick)
                || (value.respawnTick && value.bornTick > value.deaths.back().tick)
                || (value.spawnStats[8][2] <= 0)
                || ((state.actors[i][8][2] <= 0) != bool(value.respawnTick))
                || (!value.deaths.empty() && (value.deaths.back().tick > tick
                    || (value.respawnTick ? value.respawnTick <= value.deaths.back().tick
                        : value.bornTick <= value.deaths.back().tick))))
                throw std::invalid_argument("Player life chronology or body invalid");
        }
        for (size_t actor = 0; actor < state.knockedDown.size(); ++actor)
        {
            const auto value = getAreaWord(bytes, offset);
            const bool expected = state.actors[actor][8][2] > 0
                && MWMechanics::isFatigueKnockout(state.actors[actor][10][0], state.actors[actor][10][2]);
            if (value > 1 || (expected && !value) || (state.actors[actor][8][2] <= 0 && value))
                throw std::invalid_argument("Native knockout state invalid");
            state.knockedDown[actor] = value != 0;
        }
        for (size_t actor = 0; actor < state.hitRecoveryTicks.size(); ++actor)
        {
            const auto value = getAreaWord(bytes, offset);
            if (value > 1800 || (state.actors[actor][8][2] <= 0 && value))
                throw std::invalid_argument("Native hit recovery state invalid");
            state.hitRecoveryTicks[actor] = uint32_t(value);
        }
        for (size_t actor = 0; actor < state.knockoutFrame.size(); ++actor)
        {
            const auto frame = getAreaWord(bytes, offset);
            if (frame >= 1800 || (!state.knockedDown[actor] && frame)
                || (state.knockedDown[actor] && state.hitRecoveryTicks[actor]))
                throw std::invalid_argument("Native knockout animation state invalid");
            state.knockoutFrame[actor] = uint32_t(frame);
        }
        for (size_t actor = 0; actor < state.hitKnockdown.size(); ++actor)
        {
            const auto value = getAreaWord(bytes, offset);
            if (value > 1 || (value && !state.knockedDown[actor]))
                throw std::invalid_argument("Native hit knockdown state invalid");
            state.hitKnockdown[actor] = value != 0;
        }
        state.npcAction = getAreaWord(bytes, offset);
        if (state.npcAction > tick) throw std::invalid_argument("Future NPC action");
        for (auto& action : state.bodyAction)
        {
            action = getAreaWord(bytes, offset);
            if (action > tick) throw std::invalid_argument("Future body action");
        }
        for (auto& group : state.hitGroup)
        {
            group = getAreaWord(bytes, offset);
            if (group > 16) throw std::invalid_argument("Invalid hit group");
        }
        // Death bodies.
        {
            const auto count = getAreaWord(bytes, offset);
            if (count != state.actors.size() || count > (bytes.size() - offset) / 24)
                throw std::invalid_argument("Native death body count invalid");
            state.deathBodies.reserve(size_t(count));
            for (size_t i = 0; i < count; ++i)
            {
                const auto action = getAreaWord(bytes, offset), group = getAreaWord(bytes, offset), frame = getAreaWord(bytes, offset);
                if (group > 10 || frame >= 1800 || (!action && (group || frame)) || (!group && frame)
                    || action > tick || (action && state.actors[i][8][2] > 0))
                    throw std::invalid_argument("Native death body invalid");
                state.deathBodies.push_back({action, uint32_t(group), uint32_t(frame)});
            }
        }
        // Neighbor attacks.
        state.neighborAttacks.reserve(state.npcPlacements.size() - 1);
        for (size_t i = 1; i < state.npcPlacements.size(); ++i)
        {
            ActorCampaignCombat::NeighborAttack attack;
            const auto length = getAreaWord(bytes, offset);
            if (!length || length > 512 || length > bytes.size() - offset)
                throw std::invalid_argument("Native neighbor attack resource invalid");
            attack.identity.assign(bytes.data() + offset, size_t(length));
            offset += size_t(length);
            if (attack.identity.find('\0') != std::string::npos)
                throw std::invalid_argument("Native neighbor attack identity invalid");
            const auto weaponLength = getAreaWord(bytes, offset);
            if (weaponLength > 256 || weaponLength > bytes.size() - offset)
                throw std::invalid_argument("Native neighbor weapon identity length invalid");
            attack.weapon.assign(bytes.data() + offset, size_t(weaponLength));
            offset += size_t(weaponLength);
            if (attack.weapon.find('\0') != std::string::npos)
                throw std::invalid_argument("Native neighbor weapon identity invalid");
            const auto phase = getAreaWord(bytes, offset);
            const float time = readFloat("Native neighbor attack number invalid");
            const float strength = readFloat("Native neighbor attack number invalid");
            const auto released = getAreaWord(bytes, offset), hit = getAreaWord(bytes, offset);
            attack.target = getAreaWord(bytes, offset);
            const auto contact = getAreaWord(bytes, offset);
            attack.action = getAreaWord(bytes, offset);
            attack.source = getAreaWord(bytes, offset);
            attack.direction = getAreaWord(bytes, offset);
            attack.targetKind = getAreaWord(bytes, offset);
            attack.targetLife = getAreaWord(bytes, offset);
            if (phase > uint64_t(MeleeAnimation::Phase::Complete) || released > 1 || hit > 1 || contact > 1
                || attack.action > tick || attack.direction > 2
                || (attack.source == 0) != attack.weapon.empty()
                || (contact && (!attack.target || !hit)) || (released && !attack.target)
                || (attack.target ? (attack.targetKind < 1 || attack.targetKind > 2 || !attack.targetLife)
                    : (attack.targetKind || attack.targetLife)))
                throw std::invalid_argument("Native neighbor attack state invalid");
            attack.state = {MeleeAnimation::Phase(phase), time, strength, bool(released), bool(hit)};
            attack.contact = bool(contact);
            state.neighborAttacks.push_back(std::move(attack));
        }
        // Neighbor casts.
        {
            const auto count = getAreaWord(bytes, offset);
            if (count > MaximumCampaignActors || count > state.npcPlacements.size() - 1 || count > (bytes.size() - offset) / 8)
                throw std::invalid_argument("Cell actor cast count invalid");
            state.neighborCasts.reserve(size_t(count));
            for (size_t i = 0; i < count; ++i)
            {
                const auto present = getAreaWord(bytes, offset);
                if (present > 1) throw std::invalid_argument("Cell actor cast presence invalid");
                state.neighborCasts.emplace_back();
                if (!present) continue;
                ActorCampaignCast cast;
                for (auto* value : {&cast.actor, &cast.life, &cast.cast, &cast.sourceKind, &cast.source,
                        &cast.targetKind, &cast.target, &cast.range, &cast.elapsed, &cast.phase, &cast.targetLife})
                    *value = getAreaWord(bytes, offset);
                if (cast.actor != state.npcPlacements[i + 1] || !cast.life || !cast.cast || !cast.source
                    || cast.sourceKind > 1 || cast.targetKind > 2 || cast.range > 2 || cast.elapsed > 1800
                    || cast.phase < ActorCampaignCast::Selected || cast.phase > ActorCampaignCast::Recovery
                    || (cast.targetKind == 0 ? cast.target || cast.targetLife : !cast.target || !cast.targetLife))
                    throw std::invalid_argument("Cell actor cast invalid");
                state.neighborCasts.back() = cast;
            }
        }
        // Flee state.
        state.fleeTarget = getAreaWord(bytes, offset);
        state.fleeUntil = getAreaWord(bytes, offset);
        for (float& value : state.fleeDestination)
        {
            value = readFloat("Native flee destination invalid");
            if (std::abs(value) > 1e7f) throw std::invalid_argument("Native flee destination invalid");
        }
        if ((!state.fleeTarget && (state.fleeUntil || state.fleeDestination != std::array<float, 3>{}))
            || (state.fleeTarget && (!state.fleeUntil || (state.fleeUntil > tick && state.fleeUntil - tick > 30))))
            throw std::invalid_argument("Native flee state invalid");
        // Player AI state.
        state.players.resize(playerCount);
        for (auto& player : state.players)
        {
            const auto count = getAreaWord(bytes, offset);
            if (count > 256 || count > (bytes.size() - offset) / 24)
                throw std::invalid_argument("Native player faction count invalid");
            player.factions.reserve(size_t(count));
            for (uint64_t i = 0; i < count; ++i)
            {
                const auto length = getAreaWord(bytes, offset);
                if (!length || length > 256 || length > bytes.size() - offset)
                    throw std::invalid_argument("Native player faction identity invalid");
                const auto id = ESM::RefId::deserializeText(std::string_view(bytes.data() + offset, size_t(length)));
                offset += size_t(length);
                const auto rank = getAreaWord(bytes, offset), expelled = getAreaWord(bytes, offset);
                if (id.empty() || rank > 9 || expelled > 1
                    || std::ranges::any_of(player.factions, [&](const auto& entry) { return entry.id == id; }))
                    throw std::invalid_argument("Native player faction state invalid");
                player.factions.push_back({id, int(rank), bool(expelled)});
            }
            const auto bounty = getAreaWord(bytes, offset), crime = getAreaWord(bytes, offset);
            player.drawState = getAreaWord(bytes, offset);
            const auto werewolf = getAreaWord(bytes, offset), known = getAreaWord(bytes, offset);
            const auto spellLength = getAreaWord(bytes, offset);
            if (bounty > INT32_MAX || crime > UINT32_MAX || player.drawState > 2
                || werewolf > 1 || known > 1 || spellLength > 256 || spellLength > bytes.size() - offset)
                throw std::invalid_argument("Native player AI state invalid");
            player.bounty = int(bounty);
            player.crimeDisposition = std::bit_cast<int32_t>(uint32_t(crime));
            player.werewolf = bool(werewolf);
            player.knownWerewolf = bool(known);
            if (spellLength)
                player.selectedSpell = ESM::RefId::deserializeText(std::string_view(bytes.data() + offset, size_t(spellLength)));
            offset += size_t(spellLength);
            player.selectedEnchantedItem = getAreaWord(bytes, offset);
            const auto marked = getAreaWord(bytes, offset);
            if (marked > 1) throw std::invalid_argument("Native player mark flag invalid");
            if (marked)
            {
                const auto cell = getActorProcessingCell(bytes, offset);
                std::array<int64_t, 3> position;
                for (auto& axis : position) axis = std::bit_cast<int64_t>(getAreaWord(bytes, offset));
                std::array<uint32_t, 3> rotation;
                for (auto& axis : rotation)
                {
                    const auto value = getAreaWord(bytes, offset);
                    if (value > UINT32_MAX) throw std::invalid_argument("Native player mark rotation invalid");
                    axis = uint32_t(value);
                }
                player.mark.emplace(cell, Position3(position[0], position[1], position[2]),
                    Orientation3(Turn32::fromValue(rotation[0]), Turn32::fromValue(rotation[1]),
                        Turn32::fromValue(rotation[2])));
            }
            if (player.werewolf)
            {
                auto& skills = player.normalSkills.emplace();
                auto& attributes = player.normalAttributes.emplace();
                for (float& value : skills)
                {
                    value = readFloat("Native werewolf skill invalid");
                    if (std::abs(value) > 1'000'000.f) throw std::invalid_argument("Native werewolf skill invalid");
                }
                for (float& value : attributes)
                {
                    value = readFloat("Native werewolf attribute invalid");
                    if (std::abs(value) > 1'000'000.f) throw std::invalid_argument("Native werewolf attribute invalid");
                }
            }
            const auto engagements = getAreaWord(bytes, offset);
            if (engagements > 128 || engagements > (bytes.size() - offset) / 24)
                throw std::invalid_argument("Native crime engagement count invalid");
            player.engagements.reserve(size_t(engagements));
            for (uint64_t i = 0; i < engagements; ++i)
            {
                const auto witness = getAreaWord(bytes, offset), at = getAreaWord(bytes, offset), fight = getAreaWord(bytes, offset);
                if (!witness || !at || at > tick || fight > 100
                    || (!player.engagements.empty() && player.engagements.back().witness >= witness))
                    throw std::invalid_argument("Native crime engagement invalid");
                player.engagements.push_back({witness, at, int(fight)});
            }
        }
        // Powers.
        state.powerClockMs = getAreaWord(bytes, offset);
        {
            const auto count = getAreaWord(bytes, offset);
            if (count > ActorCampaignCombat::MaximumPowerUses || count > (bytes.size() - offset) / 24)
                throw std::invalid_argument("Native power count invalid");
            state.powers.reserve(size_t(count));
            for (size_t i = 0; i < count; ++i)
            {
                ActorCampaignCombat::PowerUse use{getAreaWord(bytes, offset), getAreaWord(bytes, offset), getAreaWord(bytes, offset)};
                if (use.actor >= state.actors.size() || !use.source || use.expiresMs <= state.powerClockMs
                    || use.expiresMs - state.powerClockMs > MWMechanics::PowerCooldownMilliseconds
                    || std::ranges::any_of(state.powers, [&](const auto& old) { return old.actor == use.actor && old.source == use.source; }))
                    throw std::invalid_argument("Native power cooldown invalid");
                state.powers.push_back(use);
            }
        }
        // Passive Corprus clocks & passive applications.
        {
            const auto count = getAreaWord(bytes, offset);
            if (count > MaximumActorTimedEffects || count > (bytes.size() - offset) / 48)
                throw std::invalid_argument("Native passive clock count invalid");
            state.passiveCorprus.reserve(size_t(count));
            for (size_t i = 0; i < count; ++i)
            {
                ActorCampaignCombat::PassiveCorprus clock{getAreaWord(bytes, offset), getAreaWord(bytes, offset),
                    getAreaWord(bytes, offset), getAreaWord(bytes, offset), getAreaWord(bytes, offset), getAreaWord(bytes, offset)};
                if (clock.actor >= state.actors.size() || !clock.source || (clock.kind != 3 && clock.kind != 5)
                    || clock.worsenings > 100000
                    || (clock.nextMs && (clock.nextMs <= clock.observedMs || clock.nextMs - clock.observedMs > 86400000))
                    || std::ranges::any_of(state.passiveCorprus, [&](const auto& old) {
                        return old.actor == clock.actor && old.source == clock.source && old.kind == clock.kind;
                    }))
                    throw std::invalid_argument("Native passive clock invalid");
                state.passiveCorprus.push_back(clock);
            }
            const auto applicationsCount = getAreaWord(bytes, offset);
            if (applicationsCount > MaximumActorTimedEffects || applicationsCount > (bytes.size() - offset) / 40)
                throw std::invalid_argument("Native passive application count invalid");
            state.passiveApplications.reserve(size_t(applicationsCount));
            for (size_t i = 0; i < applicationsCount; ++i)
            {
                ActorCampaignCombat::PassiveApplication application{getAreaWord(bytes, offset), getAreaWord(bytes, offset),
                    getAreaWord(bytes, offset), getAreaWord(bytes, offset), getAreaWord(bytes, offset)};
                if (application.actor >= state.actors.size() || !application.source
                    || (application.kind != 3 && application.kind != 5)
                    || application.ordinal >= MaximumNativeMagicSourceEffects || application.startTick > tick
                    || std::ranges::find(state.passiveApplications, application) != state.passiveApplications.end())
                    throw std::invalid_argument("Native passive application invalid");
                state.passiveApplications.push_back(application);
            }
        }
        // Condition sources.
        {
            const auto count = getAreaWord(bytes, offset);
            if (count > ActorCampaignCombat::MaximumConditionSources || count > (bytes.size() - offset) / 40)
                throw std::invalid_argument("Native condition source count invalid");
            state.conditions.reserve(size_t(count));
            for (size_t i = 0; i < count; ++i)
            {
                ActorCampaignCombat::ConditionSource value{getAreaWord(bytes, offset), getAreaWord(bytes, offset),
                    getAreaWord(bytes, offset), getAreaWord(bytes, offset), getAreaWord(bytes, offset)};
                if (value.actor >= state.actors.size() || !value.source || value.worsenings > 100000
                    || (value.nextWorseningMs && (!value.lastObservedMs || value.nextWorseningMs <= value.lastObservedMs
                        || value.nextWorseningMs - value.lastObservedMs > 86400000))
                    || (!value.nextWorseningMs && (value.lastObservedMs || value.worsenings))
                    || std::ranges::any_of(state.conditions, [&](const auto& prior) {
                        return prior.actor == value.actor && prior.source == value.source;
                    }))
                    throw std::invalid_argument("Native condition source identity invalid");
                state.conditions.push_back(value);
            }
        }

        // 6. Selected NPC life and neighbor lives.
        const auto readNpcLife = [&](bool expectPlacement, uint64_t expectedPlacement) {
            if (expectPlacement && getAreaWord(bytes, offset) != expectedPlacement)
                throw std::invalid_argument("Native neighbor life placement invalid");
            ActorCampaignLife npcLife;
            npcLife.generation = getAreaWord(bytes, offset);
            npcLife.bornTick = getAreaWord(bytes, offset);
            npcLife.respawnTick = getAreaWord(bytes, offset);
            if (!npcLife.generation || npcLife.generation > UINT32_MAX || npcLife.bornTick > tick)
                throw std::invalid_argument("Native NPC life generation or deadline invalid");
            for (auto& stat : npcLife.spawnStats)
                for (float& value : stat)
                {
                    value = readFloat("Native NPC spawn stat invalid");
                    if (std::abs(value) > 1'000'000) throw std::invalid_argument("Native NPC spawn stat invalid");
                }
            const auto actorLength = getAreaWord(bytes, offset), inventoryLength = getAreaWord(bytes, offset);
            if (!actorLength || actorLength > 65536 || !inventoryLength || inventoryLength > 2 * 1024 * 1024
                || actorLength > bytes.size() - offset || inventoryLength > bytes.size() - offset - actorLength)
                throw std::invalid_argument("Native NPC spawn image length invalid");
            npcLife.spawnActor.assign(bytes.data() + offset, bytes.data() + offset + actorLength);
            offset += size_t(actorLength);
            npcLife.spawnInventory.assign(bytes.data() + offset, bytes.data() + offset + inventoryLength);
            offset += size_t(inventoryLength);
            const auto deaths = getAreaWord(bytes, offset);
            if (deaths != npcLife.generation - (npcLife.respawnTick ? 0 : 1) || deaths > (bytes.size() - offset) / 40)
                throw std::invalid_argument("Native NPC death history bound invalid");
            npcLife.deaths.reserve(size_t(deaths));
            for (size_t d = 0; d < deaths; ++d)
            {
                ActorDeathEvent event{getAreaWord(bytes, offset), getAreaWord(bytes, offset),
                    getAreaWord(bytes, offset), getAreaWord(bytes, offset), getAreaWord(bytes, offset)};
                validateCaster({event.killer, event.killerKind, event.killerLife}, UINT32_MAX);
                if (event.life != d + 1 || !event.tick || event.tick > tick
                    || (!npcLife.deaths.empty() && event.tick <= npcLife.deaths.back().tick))
                    throw std::invalid_argument("Native NPC death history invalid");
                npcLife.deaths.push_back(event);
            }
            if (!npcLife.deaths.empty() && (npcLife.respawnTick
                    ? npcLife.respawnTick <= npcLife.deaths.back().tick
                    : npcLife.bornTick <= npcLife.deaths.back().tick))
                throw std::invalid_argument("Native NPC life chronology invalid");
            return npcLife;
        };
        auto life = readNpcLife(false, 0);
        std::vector<ActorCampaignLife> neighborLives;
        {
            const auto count = getAreaWord(bytes, offset);
            if (count != state.npcPlacements.size() - 1)
                throw std::invalid_argument("Native neighbor life count differs from placements");
            neighborLives.reserve(size_t(count));
            for (size_t i = 0; i < count; ++i)
                neighborLives.push_back(readNpcLife(true, state.npcPlacements[i + 1]));
        }
        uint64_t maximumNpcLife = life.generation;
        for (const auto& adjacent : neighborLives)
            maximumNpcLife = std::max(maximumNpcLife, adjacent.generation);
        const auto npcGeneration = [&](uint64_t placement) -> uint64_t {
            const auto found = std::ranges::find(state.npcPlacements, placement);
            if (found == state.npcPlacements.end()) return 0;
            const size_t idx = size_t(found - state.npcPlacements.begin());
            return idx == 0 ? life.generation : neighborLives[idx - 1].generation;
        };

        // 7. Spell projectiles (with inline processing cell).
        std::vector<ActorCampaignProjectile> projectiles;
        {
            const auto count = getAreaWord(bytes, offset);
            if (count > MaximumActorProjectiles) throw std::invalid_argument("Native projectile count invalid");
            projectiles.reserve(size_t(count));
            for (size_t i = 0; i < count; ++i)
            {
                ActorCampaignProjectile value;
                value.caster = getAreaWord(bytes, offset); value.source = getAreaWord(bytes, offset);
                value.target = getAreaWord(bytes, offset); value.generation = getAreaWord(bytes, offset);
                value.expiresTick = getAreaWord(bytes, offset);
                value.sourceKind = getAreaWord(bytes, offset); value.effectSource = getAreaWord(bytes, offset);
                value.targetKind = getAreaWord(bytes, offset); value.commandId = getAreaWord(bytes, offset);
                if (value.sourceKind > 1 || !value.effectSource
                    || (value.sourceKind == 0 && value.effectSource != value.source)
                    || value.targetKind > 4 || !value.commandId)
                    throw std::invalid_argument("Native projectile identity invalid");
                for (float& component : value.position)
                {
                    component = readFloat("Native projectile position invalid");
                    if (std::abs(component) > 1e7f) throw std::invalid_argument("Native projectile position invalid");
                }
                float length2 = 0;
                for (float& component : value.step)
                {
                    component = readFloat("Native projectile step invalid");
                    if (std::abs(component) > 1000.f) throw std::invalid_argument("Native projectile step invalid");
                    length2 += component * component;
                }
                value.casterKind = getAreaWord(bytes, offset);
                value.casterLife = getAreaWord(bytes, offset);
                validateCaster({value.caster, value.casterKind, value.casterLife}, maximumNpcLife);
                value.cell = getActorProcessingCell(bytes, offset);
                const auto targetGen = value.targetKind == 2 ? npcGeneration(value.target) : 1;
                if (!value.caster || !value.source
                    || (value.targetKind == 0 ? (value.target || value.generation) : (!value.target || !value.generation))
                    || (value.targetKind == 2 && (!targetGen || value.generation > targetGen))
                    || value.expiresTick <= tick || value.expiresTick < 90 || value.expiresTick - tick > 90
                    || length2 < 1.f || length2 > 1e6f)
                    throw std::invalid_argument("Native projectile identity or lifetime invalid");
                if (std::ranges::any_of(projectiles, [&](const auto& previous) {
                        return previous.commandId == value.commandId && previous.caster == value.caster
                            && previous.casterKind == value.casterKind && previous.casterLife == value.casterLife;
                    }))
                    throw std::invalid_argument("Native duplicate pending cast identity");
                projectiles.push_back(value);
            }
        }

        // 8. Timed/constant effects.
        std::vector<ActorCampaignTimedEffect> timedEffects;
        {
            const auto count = getAreaWord(bytes, offset);
            if (count > MaximumActorTimedEffects || count > (bytes.size() - offset) / 192)
                throw std::invalid_argument("Native timed effect count invalid");
            timedEffects.reserve(size_t(count));
            for (size_t i = 0; i < count; ++i)
            {
                ActorCampaignTimedEffect effect;
                effect.actor = getAreaWord(bytes, offset);
                effect.magnitude = readFloat("Native timed effect magnitude invalid");
                effect.expiresTick = getAreaWord(bytes, offset);
                effect.effectIndex = getAreaWord(bytes, offset);
                effect.caster = getAreaWord(bytes, offset);
                effect.source = getAreaWord(bytes, offset);
                effect.sourceKind = getAreaWord(bytes, offset);
                effect.resistance = readFloat("Native effect resistance invalid");
                effect.startTick = getAreaWord(bytes, offset);
                effect.durationTicks = getAreaWord(bytes, offset);
                effect.argument = getAreaWord(bytes, offset);
                effect.ordinal = getAreaWord(bytes, offset);
                effect.casterKind = getAreaWord(bytes, offset);
                effect.casterLife = getAreaWord(bytes, offset);
                effect.beneficiary = getAreaWord(bytes, offset);
                validateCaster({effect.caster, effect.casterKind, effect.casterLife}, maximumNpcLife);
                if (effect.argument > 35 || effect.ordinal >= MaximumNativeMagicSourceEffects
                    || effect.beneficiary > state.actors.size() || effect.effectIndex > 255
                    || !effect.caster || !effect.source || effect.sourceKind > 5u
                    || effect.resistance < -20000 || effect.resistance > 100
                    || effect.startTick > tick
                    || (effect.sourceKind >= 3
                        ? (effect.durationTicks != 0 || effect.expiresTick != UINT64_MAX)
                        : (!effect.durationTicks || effect.durationTicks > uint64_t(MaximumMagicDuration) * 30)))
                    throw std::invalid_argument("Native effect identity or duration invalid");
                const auto applied = getAreaWord(bytes, offset);
                if (applied > 1) throw std::invalid_argument("Native equipment application flag invalid");
                effect.equipmentApplied = applied != 0;
                for (auto& item : effect.boundItems)
                {
                    const auto identity = getAreaWord(bytes, offset), previous = getAreaWord(bytes, offset);
                    const auto slot = getAreaWord(bytes, offset), length = getAreaWord(bytes, offset);
                    if (identity > UINT32_MAX || previous > UINT32_MAX || slot > MWWorld::InventoryStore::Slots
                        || length > 256 || length > bytes.size() - offset)
                        throw std::invalid_argument("Native bound item identity or restoration invalid");
                    item.item = {uint32_t(identity), -1}; item.previous = {uint32_t(previous), -1};
                    item.slot = int(slot) - 1;
                    item.previousRecord = ESM::RefId::deserializeText(std::string_view(bytes.data() + offset, size_t(length)));
                    offset += size_t(length);
                    if (!identity && (previous || slot || !item.previousRecord.empty()))
                        throw std::invalid_argument("Native empty bound item carries restoration state");
                }
                if (effect.equipmentApplied && !MWMechanics::equipmentMagicEffect(
                        ESM::MagicEffect::indexToRefId(int(effect.effectIndex))))
                    throw std::invalid_argument("Native equipment source application mismatch");
                if (effect.actor >= state.actors.size()
                    || (effect.magnitude < 0 || (effect.magnitude == 0 && effect.sourceKind < 3))
                    || effect.magnitude > (effect.effectIndex ? 100000 : 1000)
                    || effect.expiresTick <= tick
                    || (effect.sourceKind < 3 && effect.expiresTick - tick > uint64_t(MaximumMagicDuration) * 30))
                    throw std::invalid_argument("Native timed effect state invalid");
                timedEffects.push_back(effect);
            }
        }

        // 9. Selected NPC cast lifecycle.
        std::string castResource;
        std::optional<ActorCampaignCast> casting;
        {
            const auto size = getAreaWord(bytes, offset);
            if (!size || size > 1024 || size > bytes.size() - offset)
                throw std::invalid_argument("Native cast resource identity invalid");
            castResource.assign(bytes.data() + offset, size_t(size));
            offset += size_t(size);
            const auto count = getAreaWord(bytes, offset);
            if (count > 1) throw std::invalid_argument("Native pending cast count invalid");
            if (count)
            {
                ActorCampaignCast value;
                for (auto* field : {&value.actor, &value.life, &value.cast, &value.sourceKind, &value.source,
                        &value.targetKind, &value.target, &value.range, &value.elapsed, &value.phase, &value.targetLife})
                    *field = getAreaWord(bytes, offset);
                if ((value.targetKind ? value.targetLife != playerGeneration(value.target) : value.targetLife != 0)
                    || !value.actor || value.life != life.generation || !value.cast || value.cast > tick
                    || !value.source || value.sourceKind > 1 || value.targetKind > 1
                    || ((value.targetKind == 0) != (value.target == 0))
                    || value.range > 2 || value.elapsed > 1800 || value.phase < 1 || value.phase > 5
                    || (value.phase <= ActorCampaignCast::Prepared && value.elapsed))
                    throw std::invalid_argument("Native pending cast state invalid");
                casting = value;
            }
        }

        // 10. Player cast lifecycles.
        state.playerCastResources.resize(playerCount);
        state.playerCasts.resize(playerCount);
        for (size_t i = 0; i < playerCount; ++i)
        {
            const auto size = getAreaWord(bytes, offset);
            if (!size || size > 1024 || size > bytes.size() - offset)
                throw std::invalid_argument("Native player cast resource invalid");
            state.playerCastResources[i].assign(bytes.data() + offset, size_t(size));
            offset += size_t(size);
            const auto present = getAreaWord(bytes, offset);
            if (present > 1) throw std::invalid_argument("Native player cast presence invalid");
            if (!present) continue;
            ActorCampaignCast value;
            for (auto* field : {&value.actor, &value.life, &value.cast, &value.sourceKind, &value.source,
                    &value.targetKind, &value.target, &value.range, &value.elapsed, &value.phase, &value.targetLife})
                *field = getAreaWord(bytes, offset);
            const auto targetGen = value.targetKind == 2 ? npcGeneration(value.target) : 1;
            if (!value.actor || value.life != state.playerLives[i].generation || !value.cast || !value.source
                || value.sourceKind > 1 || value.targetKind > 4 || ((value.targetKind == 0) != (value.target == 0))
                || (value.targetKind == 2 ? (!targetGen || !value.targetLife || value.targetLife > targetGen
                    || (value.phase < ActorCampaignCast::Released && value.targetLife != targetGen))
                    : value.targetKind == 3 || value.targetKind == 4 ? !value.targetLife
                    : value.targetLife != playerGeneration(value.targetKind ? value.target : value.actor))
                || value.range > 2 || value.elapsed > 1800 || value.phase < 1 || value.phase > 5
                || (value.phase <= ActorCampaignCast::Prepared && value.elapsed))
                throw std::invalid_argument("Native player cast state invalid");
            state.playerCasts[i] = value;
        }

        // 11. Player swings.
        state.swings.resize(playerCount);
        for (auto& swing : state.swings)
        {
            const auto present = getAreaWord(bytes, offset);
            if (present > 1) throw std::invalid_argument("Native player swing presence invalid");
            if (!present) continue;
            auto& value = swing.emplace();
            for (auto* field : {&value.command, &value.source, &value.targetLife, &value.direction, &value.interruption, &value.target})
                *field = getAreaWord(bytes, offset);
            value.strength = readFloat("Native player swing number invalid");
            for (auto* text : {&value.weapon, &value.identity})
            {
                const auto size = getAreaWord(bytes, offset);
                if (size > 512 || size > bytes.size() - offset)
                    throw std::invalid_argument("Native player swing identity length invalid");
                text->assign(bytes.data() + offset, size_t(size));
                offset += size_t(size);
                if (text->find('\0') != std::string::npos)
                    throw std::invalid_argument("Native player swing identity invalid");
            }
            const auto phase = getAreaWord(bytes, offset);
            value.state.mTime = readFloat("Native player swing number invalid");
            value.state.mStrength = readFloat("Native player swing number invalid");
            const auto released = getAreaWord(bytes, offset), hit = getAreaWord(bytes, offset);
            value.state.mPhase = MeleeAnimation::Phase(phase);
            value.state.mReleased = bool(released);
            value.state.mHit = bool(hit);
            value.ammunition = getAreaWord(bytes, offset);
            const auto ammoSize = getAreaWord(bytes, offset);
            if (ammoSize > 256 || ammoSize > bytes.size() - offset)
                throw std::invalid_argument("Native arrow identity length invalid");
            value.ammoRecord.assign(bytes.data() + offset, size_t(ammoSize));
            offset += size_t(ammoSize);
            if (bool(value.ammunition) != !value.ammoRecord.empty() || value.ammoRecord.find('\0') != std::string::npos)
                throw std::invalid_argument("Native arrow identity invalid");
            for (auto& axis : value.aim) axis = readFloat("Native player aim invalid");
            value.targetKind = getAreaWord(bytes, offset);
            const bool untargeted = !value.target;
            const auto playerGeneration = [&](uint64_t id) -> uint64_t {
                for (const auto& life : state.playerLives)
                    if (life.player == id) return life.generation;
                return 0;
            };
            const auto targetGen = untargeted ? 0
                : value.targetKind == 1 ? playerGeneration(value.target)
                : value.targetKind == 2 ? npcGeneration(value.target) : 0;
            if (!value.command || (value.targetKind != 1 && value.targetKind != 2)
                || (untargeted ? value.targetLife != 0
                    : !value.targetLife || !targetGen || value.targetLife > targetGen)
                || value.direction > 2 || value.interruption > PlayerSwing::TargetLost
                || value.strength < 0 || value.strength > 1 || value.identity.empty()
                || bool(value.source) != !value.weapon.empty()
                || phase > uint64_t(MeleeAnimation::Phase::Complete) || released > 1 || hit > 1)
                throw std::invalid_argument("Native player swing state invalid");
            const float norm = std::sqrt(value.aim[0] * value.aim[0] + value.aim[1] * value.aim[1] + value.aim[2] * value.aim[2]);
            if ((value.ammunition && std::abs(norm - 1.f) > .001f) || (!value.ammunition && norm != 0.f))
                throw std::invalid_argument("Native player aim invalid");
        }

        // 12. Physical arrows/bolts/thrown projectiles (with inline processing cell).
        {
            const auto count = getAreaWord(bytes, offset);
            if (count > MaximumActorProjectiles) throw std::invalid_argument("Native arrow capacity exceeded");
            state.arrows.reserve(size_t(count));
            for (uint64_t i = 0; i < count; ++i)
            {
                BowProjectile value;
                for (auto* field : {&value.caster, &value.command, &value.source, &value.ammunition,
                        &value.target, &value.targetLife, &value.releaseTick})
                    *field = getAreaWord(bytes, offset);
                value.strength = readFloat("Native arrow number invalid");
                for (auto* text : {&value.weapon, &value.ammoRecord})
                {
                    const auto size = getAreaWord(bytes, offset);
                    if (!size || size > 256 || size > bytes.size() - offset)
                        throw std::invalid_argument("Native arrow source length invalid");
                    text->assign(bytes.data() + offset, size_t(size));
                    offset += size_t(size);
                    if (text->find('\0') != std::string::npos)
                        throw std::invalid_argument("Native arrow source invalid");
                }
                for (auto& v : value.position) v = readFloat("Native arrow number invalid");
                for (auto& v : value.direction) v = readFloat("Native arrow number invalid");
                for (auto& v : value.velocity) v = readFloat("Native arrow number invalid");
                value.condition = readFloat("Native arrow number invalid");
                value.steps = getAreaWord(bytes, offset);
                value.terminal = getAreaWord(bytes, offset);
                value.casterKind = getAreaWord(bytes, offset);
                value.casterLife = getAreaWord(bytes, offset);
                value.targetKind = getAreaWord(bytes, offset);
                value.cell = getActorProcessingCell(bytes, offset);
                if (value.condition < 0 || value.condition > 1 || value.steps > 3600 || value.terminal > 2
                    || (value.steps == 3600 && !value.terminal)
                    || (value.terminal == 2 && value.steps != 3600)
                    || std::ranges::any_of(value.position, [](float v) { return std::abs(v) > 10'000'000; })
                    || std::ranges::any_of(value.velocity, [](float v) { return std::abs(v) > 100000; }))
                    throw std::invalid_argument("Native physical flight state invalid");
                float norm = 0; for (float v : value.direction) norm += v * v;
                const bool worldShot = value.casterKind == 1 && value.targetKind == 2 && !value.target && !value.targetLife;
                const auto targetGen = value.targetKind == 1 ? playerGeneration(value.target)
                    : worldShot ? 0 : npcGeneration(value.target);
                const auto casterGen = value.casterKind == 2 ? npcGeneration(value.caster) : 0;
                if (!value.caster || !value.command || !value.source || !value.ammunition
                    || (!worldShot && (!value.target || !value.targetLife || !targetGen || value.targetLife > targetGen))
                    || !((value.casterKind == 1 && (value.targetKind == 2 || (value.targetKind == 1 && value.target != value.caster)))
                        || (value.casterKind == 2 && (value.targetKind == 1
                            || (value.targetKind == 2 && value.target != value.caster))))
                    || (value.casterKind == 1 ? (!value.casterLife || value.casterLife > playerGeneration(value.caster))
                        : value.casterKind != 2 || !casterGen || value.casterLife > casterGen)
                    || !value.releaseTick || value.releaseTick > tick || value.strength < 0 || value.strength > 1
                    || std::abs(norm - 1.f) > .001f
                    || std::ranges::any_of(state.arrows, [&](const auto& prior) {
                        return prior.casterKind == value.casterKind && prior.caster == value.caster
                            && prior.casterLife == value.casterLife && prior.command == value.command;
                    }))
                    throw std::invalid_argument("Native arrow state invalid");
                state.arrows.push_back(std::move(value));
            }
        }

        // 13. Trailing byte slices: dynamicActors, sharedScript, luaRuntime, inventory, actor, personalScripts.
        const auto takeSlice = [&](uint64_t length, const char* error) {
            if (length > bytes.size() - offset) throw std::invalid_argument(error);
            const auto slice = bytes.subspan(offset, size_t(length));
            offset += size_t(length);
            return slice;
        };
        const auto dynamicActors = takeSlice(dynamicActorsSize, "Dynamic actor slice length invalid");
        const auto sharedScript = takeSlice(sharedScriptSize, "Shared script slice length invalid");
        const auto luaRuntime = takeSlice(luaRuntimeSize, "Lua runtime slice length invalid");
        const auto inventory = takeSlice(inventorySize, "Inventory slice length invalid");
        const auto actor = takeSlice(actorSize, "Actor slice length invalid");
        const auto personalScripts = takeSlice(personalScriptsSize, "Personal script slice length invalid");
        if (offset != bytes.size())
            throw std::invalid_argument("Trailing native actor campaign bytes");

        ActorCampaign result;
        result.inventory = inventory;
        result.actor = actor;
        result.tick = tick;
        result.velocity = velocity;
        result.melee = std::move(melee);
        result.combat = std::move(state);
        result.life = std::move(life);
        result.neighborLives = std::move(neighborLives);
        result.projectiles = std::move(projectiles);
        result.timedEffects = std::move(timedEffects);
        result.castResource = std::move(castResource);
        result.casting = casting;
        result.dynamicActors = dynamicActors;
        result.characterPlayers = std::move(characterPlayers);
        result.characterProfiles = std::move(characterProfiles);
        result.characterResources = std::move(characterResources);
        result.playerFrames = std::move(playerFrames);
        result.sharedScript = sharedScript;
        result.luaRuntime = luaRuntime;
        result.personalScripts = personalScripts;
        return result;
    }
}
#endif
