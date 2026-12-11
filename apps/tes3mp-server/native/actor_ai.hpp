#ifndef TES3MP_NATIVE_ACTOR_AI_HPP
#define TES3MP_NATIVE_ACTOR_AI_HPP

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <components/esm/refid.hpp>
#include <components/esm3/aipackage.hpp>
#include <components/esm3/loaddial.hpp>
#include <tes3mp/canonical_state.hpp>
#include <tes3mp/spatial_types.hpp>

namespace ESM
{
    struct Creature;
    struct NPC;
}

namespace MWWorld
{
    class ESMStore;
}

namespace TES3MP::Native
{
    inline constexpr size_t MaximumActorAiPackages = 16;
    inline constexpr size_t MaximumActorAiPerPlayer = 64;
    inline constexpr size_t MaximumActorHostilePeers = 16;
    inline constexpr size_t MaximumStolenItemEntries = 256;
    inline constexpr uint64_t AwarenessCacheTicks = 150; // 5 seconds at 30 Hz (stock OpenMW awareness timer)
    inline constexpr uint8_t FriendlyHitHostileThreshold = 4; // Stock iFightFriendlyHit = 4

    enum class AiPackageKind : uint8_t
    {
        Wander = 0,
        Travel = 1,
        InternalTravel = 2, // Return-to-post saved when Combat or Pursue begins.
        Escort = 3,
        Follow = 4,
        Activate = 5,
        Combat = 6,
        Pursue = 7, // Guard arrest pursuit.
        Cast = 8,
        Face = 9,
        Breathe = 10,
        AvoidDoor = 11,
    };

    struct AiPackageEntry
    {
        AiPackageKind kind = AiPackageKind::Wander;
        uint64_t targetId = 0; // playerId (targetKind=1) or placement/objectId (targetKind=2)
        uint8_t targetKind = 0; // 0 none, 1 player, 2 actor/object
        uint64_t targetLife = 0;
        std::array<float, 3> destination{};
        ESM::RefId destCell;
        ESM::RefId targetRecord; // Authored Follow/Escort/Activate record id
        ESM::RefId spellId; // Scripted AiCast spell id
        float durationHours = 0.f;
        float elapsedHours = 0.f;
        float faceYaw = 0.f;
        bool repeat = false;
        bool fromScript = false;
        bool completed = false;
        bool operator==(const AiPackageEntry&) const = default;
    };

    struct PerPlayerAiState
    {
        uint64_t player = 0;
        int32_t crimeId = -1; // Witnessed crime id; calmed when <= player.paidCrimeId
        int32_t dispositionDelta = 0; // Persistent per-player disposition delta (persuasion, crime)
        int32_t tempDisposition = 0; // Temporary disposition delta during active dialogue
        int32_t fightBoost = 0; // Provocation / taunt / crime fight boost against this player
        uint8_t friendlyHits = 0; // Stock mFriendlyHits (turns hostile at >= 4)
        bool alarmed = false;
        bool attackedBy = false;
        bool pursuing = false; // Guard actively pursuing this player for arrest
        bool greeted = false;
        int32_t awarenessRoll = -1; // Cached 5s sneak-detection roll (0..99)
        uint64_t awarenessUntilTick = 0;
        uint64_t lastHelloTick = 0;
        bool operator==(const PerPlayerAiState&) const = default;
    };

    struct ActorAiState
    {
        uint64_t placement = 0;
        int32_t hello = 30;
        int32_t fight = 30;
        int32_t flee = 30;
        int32_t alarm = 0;
        bool settingsInitialized = false;

        std::vector<AiPackageEntry> packages;

        uint64_t fleeTarget = 0;
        uint8_t fleeTargetKind = 0; // 1 player, 2 actor
        uint64_t fleeUntil = 0;
        std::array<float, 3> fleeDestination{};

        uint64_t combatTarget = 0;
        uint8_t combatTargetKind = 0; // 1 player, 2 actor
        uint64_t combatTargetLife = 0;

        uint64_t hitAttemptActor = 0;
        uint8_t hitAttemptKind = 0; // 1 player, 2 actor
        uint64_t hitAttemptTick = 0;
        bool attacked = false;
        uint8_t combatMoveMode = 0; // 0 approach, 1 sidestep left, 2 sidestep right, 3 ranged backup
        uint64_t combatMoveUntil = 0;
        uint64_t potionCooldownTick = 0;
        std::optional<std::array<float, 3>> returnPost;

        std::vector<uint64_t> hostileActors;
        std::vector<PerPlayerAiState> players;

        // Ambient & presentation projection fields (projected into NativeActorMotion / Voice cues).
        LocomotionMode locomotion = LocomotionMode::Walk;
        uint8_t idleAnim = 0;
        bool headTracking = false;
        float headYaw = 0.f;
        float headPitch = 0.f;
        uint8_t greetingState = 0; // 0 None, 1 InProgress, 2 Done
        uint64_t greetingPlayer = 0;
        uint64_t greetingUntilTick = 0;
        uint64_t nextIdleVoiceTick = 0;
        uint64_t lastVoiceTick = 0;
        bool torchEquipped = false;
        bool authoredSeeded = false;

        PerPlayerAiState* findPlayer(uint64_t playerId) noexcept;
        const PerPlayerAiState* findPlayer(uint64_t playerId) const noexcept;
        PerPlayerAiState& ensurePlayer(uint64_t playerId);
        void erasePlayer(uint64_t playerId) noexcept;
        bool isHostileToActor(uint64_t otherPlacement) const noexcept;
        void addHostileActor(uint64_t otherPlacement);
        void removeHostileActor(uint64_t otherPlacement) noexcept;
        void pushPackage(AiPackageEntry entry);
        void clearPackagesOfKind(AiPackageKind kind) noexcept;
        const AiPackageEntry* topPackage() const noexcept;
        AiPackageEntry* topPackage() noexcept;
        bool operator==(const ActorAiState&) const = default;
    };

    struct StolenItemEntry
    {
        ESM::RefId itemId;
        ESM::RefId ownerId; // Original NPC or Faction RefId
        uint32_t count = 0;
        bool operator==(const StolenItemEntry&) const = default;
    };

    struct ActiveArrestSession
    {
        uint64_t guardPlacement = 0;
        uint64_t guardLife = 0;
        uint64_t startedTick = 0;
        int32_t bountyAtStart = 0;
        bool dialoguePushed = false;
        bool operator==(const ActiveArrestSession&) const = default;
    };

    struct SelectedVoiceLine
    {
        std::string soundPath;
        std::string subtitle;
    };

    // Generalized across all ESMs/mods: stock OpenMW identifies guards by class == "guard".
    bool isGuardRecord(const ESM::NPC* npc) noexcept;
    bool isGuardRef(const MWWorld::ESMStore& store, ESM::RefId base) noexcept;

    void seedActorAiFromRecord(ActorAiState& state, uint64_t placement, const MWWorld::ESMStore& store,
        ESM::RefId base, std::span<const ESM::AIPackage> authoredPackages = {});

    int32_t effectiveFight(const ActorAiState& state, uint64_t playerId) noexcept;
    int32_t effectiveFlee(const ActorAiState& state) noexcept;
    int32_t effectiveHello(const ActorAiState& state) noexcept;
    int32_t effectiveAlarm(const ActorAiState& state) noexcept;

    // 5-second per-observer awareness cache matching stock OpenMW stealth detection.
    bool checkCachedAwareness(PerPlayerAiState& pp, int detectChance, uint64_t tick, uint32_t& rngSeed) noexcept;

    // Computes head-tracking yaw/pitch offsets (radians) toward a world target point.
    void computeHeadTracking(const std::array<float, 3>& actorPos, float actorYaw,
        const std::array<float, 3>& targetPos, bool& tracking, float& headYaw, float& headPitch) noexcept;

    // 2D crowd collision avoidance (stock predictAndAvoidCollisions approximation in local actor axes).
    std::optional<std::array<float, 2>> computeCrowdAvoidance(uint64_t selfId, const std::array<float, 3>& selfPos,
        float selfYaw, std::span<const std::tuple<uint64_t, std::array<float, 3>, float>> peers) noexcept;

    // Combat tactical offset: ranged backup when enemy closes in, or melee sidestep during recovery.
    std::optional<std::array<float, 3>> computeCombatTacticalDestination(const std::array<float, 3>& selfPos,
        const std::array<float, 3>& targetPos, bool rangedWeapon, uint8_t moveMode, float desiredRange) noexcept;

    // Fast-forwards timed AI packages & resets ambient greeting cooldowns when game time jumps.
    void fastForwardActorAi(ActorAiState& state, float elapsedHours) noexcept;

    // Generalized ESM::Dialogue::Voice selection ("Hello", "Idle", "Attack", "Hit", "Flee", "Thief", "Intruder").
    std::optional<SelectedVoiceLine> selectActorVoiceLine(const ESM::NPC* npc,
        std::span<const ESM::Dialogue> voiceDialogues, std::string_view topicName, int disposition,
        uint32_t& rngSeed);
}

#endif
