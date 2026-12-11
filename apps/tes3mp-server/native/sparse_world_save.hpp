#ifndef TES3MP_NATIVE_SPARSE_WORLD_SAVE_HPP
#define TES3MP_NATIVE_SPARSE_WORLD_SAVE_HPP

#include "actor_campaign.hpp"
#include "actor_spawns.hpp"
#include "player_physics.hpp"
#include <components/esm/refid.hpp>
#include <components/esm3/refnum.hpp>
#include <tes3mp/spatial_types.hpp>
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace TES3MP::Native
{
    inline constexpr uint64_t SparseWorldSaveMagic = 0x3130444C57335354ull; // "TS3WLD01"
    inline constexpr uint64_t SparseWorldSaveVersion = 2;
    inline constexpr size_t MaximumSparseSavedCells = 65536;
    inline constexpr size_t MaximumSparseCellBytes = 4 * 1024 * 1024;
    inline constexpr size_t MaximumSparseSaveBytes = MaximumNativeInventoryImageBytes;

    struct SavedContainerState
    {
        uint64_t placementId = 0;
        ESM::RefId baseRecord;
        uint16_t lockLevel = 0;
        uint64_t lockRevision = 1;
        std::vector<char> inventoryBytes;
    };

    struct SavedDoorState
    {
        uint64_t placementId = 0;
        std::vector<char> doorBytes;
    };

    struct SavedNpcState
    {
        uint64_t placementId = 0;
        ESM::RefId baseRecord;
        std::vector<char> inventoryBytes;
        ActorCampaignCombat::Stats stats{};
        ActorCampaignLife life;
        std::vector<char> actorSceneImage;
        bool knockedDown = false;
        uint32_t knockoutFrame = 0;
        bool hitKnockdown = false;
        uint32_t hitRecoveryTicks = 0;
        uint64_t bodyAction = 0;
        uint64_t hitGroup = 0;
        ActorCampaignCombat::DeathBody deathBody;
        std::optional<ActorCampaignCast> cast;
        std::optional<ActorCampaignCombat::NeighborAttack> attack;
        std::vector<ActorCampaignTimedEffect> timedEffects;
        std::vector<ActorCampaignCombat::PassiveCorprus> passiveCorprus;
        std::vector<ActorCampaignCombat::PassiveApplication> passiveApplications;
        std::vector<ActorCampaignCombat::ConditionSource> conditions;
        ActorAiState ai;
    };

    struct SavedCellState
    {
        CellId wireCell = CellId::exterior(CellSpaceId::fromValue(1).value(), 0, 0);
        ESM::RefId engineCell;
        std::vector<ActorSpawnSelection> actorSpawns;
        std::vector<SavedContainerState> containers;
        std::vector<char> worldItemsBytes;
        std::vector<SavedDoorState> doors;
        std::vector<SavedNpcState> npcs;
    };

    struct SavedPlayerState
    {
        uint64_t playerId = 0;
        std::vector<char> inventoryBytes;
        std::vector<char> characterProfileBytes;
        std::string characterResources;
        ActorCampaignCombat::PlayerLife life;
        ActorCampaignCombat::PlayerAi ai;
        ActorCampaignCombat::Stats stats{};
        bool knockedDown = false;
        uint32_t knockoutFrame = 0;
        bool hitKnockdown = false;
        uint32_t hitRecoveryTicks = 0;
        uint64_t bodyAction = 0;
        uint64_t hitGroup = 0;
        ActorCampaignCombat::DeathBody deathBody;
        std::optional<PlayerSwing> swing;
        std::optional<ActorCampaignCast> cast;
        std::string castResource;
        std::vector<ActorCampaignTimedEffect> timedEffects;
        std::vector<ActorCampaignCombat::PassiveCorprus> passiveCorprus;
        std::vector<ActorCampaignCombat::PassiveApplication> passiveApplications;
        std::vector<ActorCampaignCombat::ConditionSource> conditions;
    };

    struct SavedDynamicActorState
    {
        uint64_t actorId = 0;
        std::vector<char> inventoryBytes;
        ActorCampaignCombat::Stats stats{};
        ActorCampaignLife life;
        std::vector<char> actorSceneImage;
        bool knockedDown = false;
        uint32_t knockoutFrame = 0;
        bool hitKnockdown = false;
        uint32_t hitRecoveryTicks = 0;
        uint64_t bodyAction = 0;
        uint64_t hitGroup = 0;
        ActorCampaignCombat::DeathBody deathBody;
        std::optional<ActorCampaignCombat::NeighborAttack> attack;
        std::vector<ActorCampaignTimedEffect> timedEffects;
        ActorAiState ai;
    };

    struct SavedPersonalStory
    {
        uint64_t character = 0;
        uint64_t story = 0;
        std::optional<CellId> sourceCell;
        std::vector<ESM::RefId> speakerBases;
        std::vector<char> instanceBytes;
    };

    struct SparseGlobalState
    {
        uint64_t tick = 0;
        uint64_t registryRevision = 1;
        ESM::RefNum lastGeneratedRefNum{};
        uint32_t combatRng = 1;
        uint64_t powerClockMs = 0;
        bool levitationEnabled = true;
        bool teleportingEnabled = true;
        std::array<float, 3> primaryVelocity{};
        std::optional<ActorCampaignMelee> primaryMelee;
        std::optional<ActorCampaignCast> primaryCast;
        std::string primaryCastResource;
        uint64_t primaryNpcAction = 0;
        uint64_t primaryNpcTargetLife = 0;
        uint64_t fleeTarget = 0;
        uint64_t fleeUntil = 0;
        std::array<float, 3> fleeDestination{};
        std::vector<ActorCampaignCombat::PowerUse> powers;
        std::vector<BowProjectile> arrows;
        std::vector<ActorCampaignProjectile> projectiles;
        std::vector<SavedDynamicActorState> dynamicActorStates;
    };

    struct SparseWorldSave
    {
        std::array<unsigned char, 32> contentPolicyHash{};
        std::vector<PlayerPhysicsState> playerFrames;
        std::vector<SavedPlayerState> players;
        SparseGlobalState global;
        std::vector<char> dynamicActorsBytes;
        std::vector<char> sharedScriptBytes;
        std::vector<char> luaRuntimeBytes;
        std::vector<SavedPersonalStory> personalStories;
        // Keyed by CellId; each value is an encoded SavedCellState blob so dormant
        // visited cells stay compact and splice without re-encoding.
        std::map<CellId, std::vector<char>> cellBlobs;
    };

    bool isSparseWorldSave(std::span<const char> bytes) noexcept;
    bool isSparseWorldSave(std::span<const std::byte> bytes) noexcept;

    std::vector<char> encodeSavedCellState(const SavedCellState& cell);
    SavedCellState decodeSavedCellState(std::span<const char> bytes);

    std::vector<char> encodePersonalStoriesSection(std::span<const SavedPersonalStory> stories);
    std::vector<SavedPersonalStory> decodePersonalStoriesSection(std::span<const char> bytes);

    std::vector<char> encodeSparseWorldSave(const SparseWorldSave& save);
    SparseWorldSave decodeSparseWorldSave(std::span<const char> bytes,
        std::optional<std::array<unsigned char, 32>> expectedHash = std::nullopt);

    std::vector<char> replaceSparseWorldPlayerPhysics(std::span<const char> bytes,
        std::span<const PlayerPhysicsState> states);
    std::vector<char> replaceSparseWorldPersonalStories(std::span<const char> bytes,
        std::span<const SavedPersonalStory> stories);
}

#endif
