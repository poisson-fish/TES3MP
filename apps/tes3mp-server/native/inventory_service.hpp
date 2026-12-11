#ifndef TES3MP_NATIVE_INVENTORY_SERVICE_HPP
#define TES3MP_NATIVE_INVENTORY_SERVICE_HPP

#include "door_codec.hpp"
#include "equipment_runtime.hpp"
#include <tes3mp/character_profile.hpp>
#include <apps/openmw/mwscript/compilercontext.hpp>
#include <apps/openmw/mwscript/scriptmanagerimp.hpp>
#include "actor_spawns.hpp"
#include "actor_scene.hpp"
#include "actor_campaign.hpp"
#include "dynamic_actor_set.hpp"
#include "world_script.hpp"
#include "personal_script.hpp"
#include "lua_runtime.hpp"
#include "sparse_world_save.hpp"
#include "../inventory_command_binding.hpp"
#include "../inventory_interest_projection.hpp"
#include "../native_inventory_service.hpp"

namespace TES3MP::Native
{
    // Trusted server execution input, never decoded from player packets. The
    // scheduler owns castId; placement/life and source are revalidated at launch.
    struct ActorMagicCast
    {
        uint64_t actorId, life, castId;
        MagicUseSourceKind sourceKind;
        uint64_t sourceId;
        MagicUseTargetKind targetKind;
        uint64_t targetId;
    };

    // Trusted composition for the loaded placed inventory domain. Bindings
    // come from server startup, never first arrival/client fields.
    struct InventoryContainerBinding
    {
        ContainerId mId;
        CellId mCell;
        Position3 mPosition;
        ESM::RefId mBase;
        std::optional<ESM::CellRef> mPlacement;
    };

    struct InventoryServiceBinding
    {
        struct QuestItemSource
        {
            uint64_t story = 0, container = 0;
            ESM::RefId item;
            int count = 0;
        };
        struct WorldItems
        {
            CellId mCell;
            std::vector<std::pair<uint64_t, ESM::CellRef>> mPlacements;
            // Trusted composition. The query reads the committed world and never mutates it.
            std::function<ESM::Position(const ESM::Position&, const MWWorld::Ptr&,
                const DropPlacementView&, std::span<const ESM::ObjectState>)> mPlacement;
            std::vector<NativeActorSpawn> mActorSpawns;
            ESM::RefId mSunRegion;
            bool mSunExposed = false;
            std::optional<float> mWaterLevel;
        };
        struct TeleportDoor
        {
            uint64_t mId;
            CellId mCell;
            Position3 mPosition;
            Transform mDestination;
        };
        struct OrdinaryDoorPlacement
        {
            uint64_t mId;
            CellId mCell;
            ESM::CellRef mRef;
        };
        struct CrimeWitness
        {
            uint64_t placement = 0;
            CellId cell;
            Position3 position;
            ESM::RefId base;
            float yaw = 0;
        };
        struct DiscoveredCell
        {
            CellId wireCell = CellId::exterior(CellSpaceId::fromValue(1).value(), 0, 0);
            ESM::RefId engineCell;
            WorldItems world;
            std::vector<InventoryContainerBinding> containers; // living actors, corpses, and containers
            std::vector<size_t> livingActorIndices; // indices into `containers` that are living NPCs/creatures
            std::vector<InventoryContainerBinding> allContainers; // includes scripted containers for story admission
            std::vector<InventoryContainerBinding> activators;
            std::vector<OrdinaryDoorPlacement> doors;
            std::vector<TeleportDoor> teleportDoors;
            std::vector<CrimeWitness> crimeWitnesses;
            std::vector<ActorSpawnSelection> actorSpawns;
        };
        struct SceneCellAddition
        {
            std::shared_ptr<InteriorActorScene> scene;
            std::vector<BoundHitAnimations> newHits;
            std::vector<std::function<MeleeAnimation(const ESM::Weapon*, std::string_view)>> newMelee;
            std::map<uint64_t, BoundCastAnimations> newCasts;
        };
        struct StoriesCellAddition
        {
            std::shared_ptr<const PersonalScripts> personalScripts;
            std::vector<QuestItemSource> newQuestItemSources;
            std::vector<InventoryContainerBinding> newScriptedActivations;
            std::vector<InventoryContainerBinding> newScriptedActivators;
        };
        struct PlayerEnrollmentResources
        {
            BoundCastAnimations casts;
            BoundHitAnimations hits;
            std::function<MeleeAnimation(const ESM::Weapon*, std::string_view)> melee;
            std::shared_ptr<const PersonalScripts> personalScripts;
        };

        std::vector<PlayerId> mPlayers;
        std::vector<EquipmentActorBinding> mActors;
        ESM::RefId mDefaultPlayerActorBase;
        bool mDynamicPlayers = false;
        std::array<unsigned char, 32> mContent{};
        std::vector<InventoryContainerBinding> mContainers;
        int mLootLevel = 1;
        uint32_t mLootSeed = 0;
        std::vector<WorldItems> mAreas;
        std::optional<std::vector<TeleportDoor>> mTeleportDoors;
        std::vector<OrdinaryDoorPlacement> mDoors;
        std::array<unsigned char, 32> mPolicyContentHash{};
        std::function<std::optional<DiscoveredCell>(CellId)> mDiscoverCell;
        std::function<SceneCellAddition(
            std::span<const ESM::RefId> newEngineCells,
            std::span<const CellId> newWireCells,
            std::span<const std::pair<uint64_t, ESM::RefId>> newLivingActors,
            std::span<const std::pair<uint64_t, ESM::RefId>> newLivingBases,
            std::span<const uint64_t> newDoorIds,
            const DynamicActorSet& dynamicActors,
            const ActorSceneWorld& world,
            std::span<const ActorSceneDoor> activeDoors,
            const std::map<uint64_t, std::vector<char>>& restoredActorImages)> mRebuildSceneForCells;
        std::function<std::optional<StoriesCellAddition>(
            std::span<const DiscoveredCell> newlyAdmitted,
            const std::shared_ptr<const PersonalScripts>& existingScripts,
            std::span<const QuestItemSource> existingSources,
            std::span<const InventoryContainerBinding> existingActivations,
            std::span<const InventoryContainerBinding> existingActivators,
            std::span<const PlayerId> currentPlayers)> mExtendPersonalScripts;
        std::function<PlayerEnrollmentResources(PlayerId player, ESM::RefId actorBase,
            const std::shared_ptr<const PersonalScripts>& existingScripts)> mEnrollPlayerResources;
        std::function<std::shared_ptr<InteriorActorScene>(
            std::span<const CellId> evictedWireCells,
            std::span<const ESM::RefId> evictedEngineCells,
            std::span<const uint64_t> evictedLivingActors,
            std::span<const uint64_t> evictedDoorIds,
            const DynamicActorSet& dynamicActors,
            const ActorSceneWorld& world,
            std::span<const ActorSceneDoor> activeDoors)> mRebuildSceneAfterEviction;
        std::function<std::shared_ptr<const PersonalScripts>(
            std::vector<PersonalScripts::Definition> survivingDefs)> mPrunePersonalScripts;
        std::set<CellId> mPinnedLuaCells;
        std::optional<SparseWorldSave> mInitialSparseSave;
        std::function<void(const std::vector<bool>&)> mAreaActivity;
        std::optional<std::vector<ActorSpawnSelection>> mActorSelections;
        std::shared_ptr<InteriorActorScene> mNavigatingActor;
        std::optional<std::array<float, 3>> mTravelDestination;
        std::optional<BoundMeleeAnimation> mBoundMelee;
        bool mClassicReflectedAbsorb = false;
        bool mLevitationEnabled = true;
        bool mAuthoredAi = false;
        std::map<CellId, ESM::RefId> mEngineCells;
        DynamicActorSet mDynamicActors;
        size_t mStaticContainers = 0, mStaticNeighbors = 0;
        std::map<uint64_t, BoundCastAnimations> mDynamicCasts;
        std::function<std::shared_ptr<InteriorActorScene>(std::span<const DynamicActorBody>)> mCreateActorSet;
        std::function<void(InteriorActorScene&, std::span<const DynamicActorBody>)> mBindPhysicsPlayers;
        std::function<std::unique_ptr<InteriorActorScene::StagedPlayers>(InteriorActorScene&,
            std::span<const DynamicActorBody>, std::span<const ActorSceneDoor>,
            std::span<const std::span<const char>>, std::span<const uint64_t>)> mPrepareStagedPlayers;
        std::vector<CellId> mCollisionCells;
        std::function<std::optional<Transform>(const Transform&, ESM::RefId)> mIntervention;
        struct PrisonDestination
        {
            Transform marker;
            std::optional<ContainerId> evidenceChest;
            CellId evidenceCell = CellId::exterior(CellSpaceId::fromValue(1).value(), 0, 0);
        };
        std::function<std::optional<PrisonDestination>(const Transform&)> mPrisonMarker;
        std::vector<ESM::Dialogue> mVoiceDialogues;
        std::vector<ESM::Dialogue> mPersuasionDialogues;
        size_t mNeighborLimit = MaximumCampaignActors;
        std::vector<CrimeWitness> mCrimeWitnesses;
        std::vector<BoundCastAnimations> mPlayerCasts;
        std::optional<BoundCastAnimations> mBoundCasts;
        // Combat slots follow the bounded placement domain, never inventory-owner indices.
        std::optional<std::vector<BoundHitAnimations>> mBoundHits;
        std::function<MeleeAnimation(const ESM::Weapon*, std::string_view)> mWeaponMelee;
        std::vector<std::function<MeleeAnimation(const ESM::Weapon*, std::string_view)>> mNeighborMeleeSet;
        std::vector<std::function<MeleeAnimation(const ESM::Weapon*, std::string_view)>> mPlayerMelee;
        bool mOnlyAppropriateAmmunitionBypassesResistance = false;
        bool mEnchantedWeaponsAreMagical = false;
        bool mUncappedDamageFatigue = false;
        uint64_t mNpcRespawnDelayTicks = 27'000;
        bool mClearBountyOnGuardDeath = true;
        float mNavigationSpeed = 120;
        std::function<void(bool, const DynamicActorSet&, const ActorSceneWorld&)> mNavigationActivity;
        std::function<void(const std::vector<bool>&, const DynamicActorSet&,
            const ActorSceneWorld&, std::span<const ActorSceneDoor>,
            std::span<const std::span<const char>>)> mGeometryActivity;
        std::shared_ptr<const SharedWorldScript> mSharedScript;
        std::shared_ptr<const PersonalScripts> mPersonalScripts;
        std::shared_ptr<NativeLuaRuntime> mLuaRuntime;
        // Explicit content-bound acquisition routes; never supplied by a client.
        std::vector<QuestItemSource> mQuestItemSources;
        std::vector<InventoryContainerBinding> mScriptedActivations;
        std::vector<InventoryContainerBinding> mScriptedActivators;
        std::vector<StartingItem> mStartingInventory;
        std::vector<std::optional<CharacterProfile>> mCharacters;
        std::vector<std::string> mCharacterResources;

        std::vector<const WorldItems*> worldDomains() const
        {
            std::vector<const WorldItems*> result;
            result.reserve(mAreas.size());
            for (const auto& area : mAreas) result.push_back(&area);
            return result;
        }
    };

    // Derive transient lookup/resource bindings from the durable owned body set.
    // The caller installs this binding only with its actor/inventory transaction.
    void bindCharacterResources(InventoryServiceBinding& binding, size_t index,
        std::shared_ptr<const ESM::NPC> body);

    void bindDynamicActorSet(InventoryServiceBinding& binding, const DynamicActorSet& actors);

    // One long-lived engine service group for all shared inventories. Loaded
    // content/readers outlive this object; registry/scripts precede the runtime
    // and die after it. There is no CanonicalInventoryWorld or shadow writer.
    class InventoryService final : public ServerApp::NativeInventoryService
    {
        InventoryServiceBinding mBinding;
        std::map<PlayerId, size_t> mPlayerIndices;
        std::map<ESM::RefId, ItemPrototypeId> mItemIds;
        MWWorld::WorldModel mWorld;
        MWWorld::LocalScripts mScripts;
        MWScript::CompilerContext mCompilerContext;
        MWScript::ScriptManager mScriptManager;
        EquipmentRuntime mRuntime;
        std::map<std::pair<uint64_t, uint64_t>, std::string> mMagicVisualRecords;
        std::string magicVisualRecord(uint64_t sourceKind, uint64_t effectSource) const;
        EquipmentBytes mImage;
        EquipmentBytes mActorImage;
        uint64_t mActorImageGeneration = 0;
        std::vector<uint8_t> mConstantReconciled;
        std::vector<uint8_t> mPassiveReconciled;
        std::optional<SharedWorldScript::State> mSharedScriptState;
        EquipmentBytes mSharedScriptImage;
        std::optional<PersonalScripts::State> mPersonalScriptState;
        const PersonalScripts::State* mPreparingPersonalState = nullptr;
        bool mPreparingSharedCollision = false;
        EquipmentBytes mPersonalScriptImage;
        struct ActiveDialogue
        {
            uint64_t speaker = 0;
            uint64_t life = 0;
            uint64_t lastTick = 0;
        };
        std::map<uint64_t, ActiveDialogue> mActiveDialogues;
        EquipmentBytes mLuaRuntimeImage;
        std::vector<PlayerPhysicsState> mPlayerFrames;
        std::map<PlayerId, std::pair<uint64_t, uint64_t>> mPlayerControlBindings;
        struct PendingEnrollmentRollback
        {
            PlayerId player;
            size_t priorRevision = 0;
            std::shared_ptr<const PersonalScripts> priorPersonalScripts;
            std::optional<PersonalScripts::State> priorPersonalState;
            EquipmentBytes priorPersonalImage;
            EquipmentBytes priorCoreImage;
            EquipmentBytes priorImage;
            EquipmentBytes priorActorImage;
            EquipmentBytes priorLastSceneImage;
            uint64_t priorActorImageGeneration = 0;
            std::vector<uint8_t> priorConstantReconciled;
            std::vector<uint8_t> priorPassiveReconciled;
        };
        std::optional<PendingEnrollmentRollback> mPendingEnrollmentRollback;
        void bindPhysicsPlayers(InteriorActorScene&, std::span<const PlayerPhysicsState>,
            std::span<const uint64_t> removed = {}, std::span<const ActorSceneDoor> doorsOverride = {}) const;
        class PlayerPhysicsTransaction;
        class DialogueTransaction;
        std::unique_ptr<PreparedNativeInventory> prepareQuestItemPickup(
            const CanonicalServerState&, const ServerApp::InventoryCommandBinding&);
        std::unique_ptr<PreparedNativeInventory> prepareForeignContainerPickup(
            const CanonicalServerState&, const ServerApp::InventoryCommandBinding&);
        std::vector<ESM::Global> canonicalCalendarGlobals(const CanonicalWorldState* world) const;
        std::vector<PersonalScripts::DeathCount> currentDeathCounts(
            const ActorCampaignCombat* combat, const ActorCampaignLife* primaryLife,
            std::span<const ActorCampaignLife> neighborLives) const;
        const PreparedNativeInventory* unwrapPlayerPhysics(const PreparedNativeInventory*) const;
        const PersonalScripts::State* personalState(const PreparedNativeInventory* = nullptr) const;
        bool hasTownDeparture(PlayerId, const PreparedNativeInventory* = nullptr) const;
        bool isDepartedActorFor(PlayerId, uint64_t, const PreparedNativeInventory* = nullptr) const;
        class Transaction;
        class EquipmentTransaction;
        class WorldTransaction;
        class TeleportTransaction;
        class AreaDoorTransaction;
        class ActorTransaction;
        bool validPlayerAiState(size_t index, const ActorCampaignCombat::PlayerAi& state,
            const PreparedNativeInventory* inventory = nullptr) const;
        class AttackTransaction;
        class SpellTransaction;
        std::unique_ptr<SpellTransaction> preparePlayerMagicSource(PlayerId player,
            const ClientMagicUseCommand& use, const ActorCampaignCombat& combat,
            std::span<const ActorCampaignTimedEffect> effects, const PreparedNativeInventory* inventory = nullptr);
        struct MagicCasterContext
        {
            size_t combatIndex;
            size_t inventoryOwner;
            ActorCasterIdentity identity;
        };
        MagicCasterContext magicCaster(size_t combatIndex) const;
        size_t combatOwner(size_t combatIndex) const;
        bool combatCorpse(uint64_t placement, const ActorCampaignCombat* combat) const;
        struct WeaponWear
        {
            size_t owner;
            EquipmentRuntime::EquippedWeaponCondition before;
            int condition;
            int slot = MWWorld::InventoryStore::Slot_CarriedRight;
            std::optional<float> remainder;
        };
        struct ItemCharge
        {
            size_t owner;
            ESM::RefNum item;
            float before;
            float after;
            bool consume = false;
        };
        struct ProjectileRecovery
        {
            size_t owner;
            ESM::RefId record;
            size_t sourceOwner;
            ESM::RefNum source;
        };
        uint64_t mActorTick = 0;
        std::array<float, 3> mActorVelocity{};
        std::optional<MeleeAnimation> mMelee;
        std::optional<MeleeAnimation> mIdleMelee;
        uint64_t mMeleeTarget = 0;
        bool mMeleeContacted = false;
        std::optional<ActorCampaignCombat> mCombat;
        std::optional<ActorCampaignLife> mLife;
        std::vector<ActorCampaignLife> mNeighborLives;
        std::vector<ActorCampaignProjectile> mProjectiles;
        std::vector<ActorCampaignTimedEffect> mTimedEffects;
        std::function<float(const CanonicalWorldState&, ESM::RefId)> mSunDamageScale;
        std::optional<ActorCampaignCast> mNpcCast;
        PlainEquipmentValues mRespawnInventory;
        std::vector<PlainEquipmentValues> mNeighborRespawnInventory;
        size_t mCombatNpcOwner = 0;
        EquipmentBytes sealActor(std::span<const char> core, std::span<const char> actor,
            uint64_t tick, const std::array<float, 3>& velocity,
            const std::optional<MeleeAnimation>& melee, uint64_t target, bool contact,
            const std::optional<ActorCampaignCombat>& combat,
            const std::optional<ActorCampaignLife>& life,
            std::span<const ActorCampaignLife> neighborLives,
            std::span<const ActorCampaignProjectile> projectiles,
            std::span<const ActorCampaignTimedEffect> timedEffects,
            const std::optional<ActorCampaignCast>& casting = {},
            const DynamicActorSet* dynamicActors = nullptr,
            const InventoryServiceBinding* characterBinding = nullptr,
            std::span<const char> sharedScript = {}, std::span<const char> personalScripts = {},
            std::span<const char> luaRuntime = {},
            const PersonalScripts::State* stagedPersonalState = nullptr) const;
        void installActorPosition() noexcept;
        CellId actorCell(const ActorSceneSnapshot& state, const InventoryServiceBinding* binding = nullptr) const;
        bool sharesGameplayArea(CellId first, CellId second) const noexcept;
        const InteriorActorScene& collisionScene(CellId cell) const;
        float meleeReach() const;
        uint64_t meleeContact(const CanonicalServerState& players, const ActorSceneSnapshot& actor,
            uint64_t requested, float reach) const;
        EquipmentBytes stagedWeaponCore(std::span<const WeaponWear> wear, const PreparedNativeInventory* command,
            std::span<const ItemCharge> charges = {},
            const EquipmentRuntime::PreparedRespawn* respawn = nullptr,
            std::span<const ProjectileRecovery> recoveries = {},
            EquipmentSessionValues* stagedValues = nullptr, const EquipmentSessionValues* equipmentEffects = nullptr,
            bool encodeCore = true) const;
        PlainEquipmentValues combatEquipmentValues(size_t owner, const PreparedNativeInventory* command) const;
        EquipmentBytes replaceAreaCore(std::span<const char> area, std::span<const char> core) const;
        ServerApp::NativeTravelDiagnostics mTravelDiagnostics;
        struct AreaDoor
        {
            DoorBinding binding;
            std::shared_ptr<const ESM::DoorState> state;
            uint64_t motion = 1;
            bool blocked = false;
            std::map<PlayerId, ClientDoorObstruction> reports;
        };
        std::vector<AreaDoor> mAreaDoors;
        struct ContainerLock
        {
            uint16_t level = 0;
            uint64_t revision = 1;
            friend bool operator==(const ContainerLock&, const ContainerLock&) = default;
        };
        std::vector<ContainerLock> mContainerLocks;
        EquipmentBytes mCoreImage;
        EquipmentBytes sealInventory(std::span<const char> core,
            std::span<const std::shared_ptr<const ESM::DoorState>> doors = {},
            std::span<const ContainerLock> locks = {}) const;
        void initializeAreaDoors();
        std::unique_ptr<PreparedNativeInventory> prepareAreaDoor(size_t index, bool activation,
            const CanonicalServerState& players, ServerTick tick, float seconds,
            std::unique_ptr<PreparedNativeInventory> command = {});
        std::vector<NativeDoorSnapshot> areaDoorSnapshots(CellId cell, const PreparedNativeInventory* candidate) const;
        ContainerLock areaContainerLock(size_t index, const PreparedNativeInventory* candidate = nullptr) const;
        const PreparedNativeInventory* areaDoorCommand(const PreparedNativeInventory* candidate) const;
        std::vector<ActorSceneDoor> actorDoorFrames(const PreparedNativeInventory* candidate = nullptr) const;
        bool ownsAreaDoorCandidate(const PreparedNativeInventory* candidate) const;
        bool stageDoorSpell(std::unique_ptr<PreparedNativeInventory>& candidate,
            uint64_t placement, ESM::RefId effect, int magnitude, uint8_t* sound = nullptr);
        bool stageContainerSpell(std::unique_ptr<PreparedNativeInventory>& candidate,
            uint64_t placement, ESM::RefId effect, int magnitude, uint8_t* sound = nullptr);
        float mDoorStepSeconds = 1.f / 30.f;
        std::vector<bool> mActiveAreas;
        std::vector<bool> mActiveGeometry;
        std::vector<uint64_t> mCellLastActiveTick;
        std::vector<size_t> mWarmInteriors;
        size_t mEvictionSoftCellLimit = 36;
        size_t mEvictionTargetCellLimit = 24;
        size_t mEvictionSoftContainerLimit = 2048;
        size_t mEvictionSoftActorLimit = 512;
        uint64_t mEvictionCooldownTicks = 900;
        std::map<CellId, std::vector<char>> mDormantSavedCells;
        std::map<std::pair<uint64_t, uint64_t>, SavedPersonalStory> mDormantSavedStories;
        std::set<ESM::RefId> mStockDialogueSpeakers;
        EquipmentBytes mLastSceneImage;
        bool admitCells(std::span<const CellId> requested);
        bool admitCellNeighborhood(CellId center);
        void maybeEvictColdCells(bool urgent = false);
        size_t evictSelectedCells(std::span<const size_t> victimAreaIndices);
        std::vector<SavedPersonalStory> collectPersonalStories(const PersonalScripts::State* state = nullptr) const;
        SavedCellState captureAdmittedCell(size_t areaIdx, const ActorCampaignCombat& combat,
            const ActorCampaignLife& primaryLife, std::span<const ActorCampaignLife> neighborLives,
            std::span<const ActorCampaignTimedEffect> timedEffects,
            const std::map<uint64_t, std::vector<char>>& actorSceneImages,
            const EquipmentSessionValues* stagedEquip = nullptr,
            std::span<const std::shared_ptr<const ESM::DoorState>> stagedDoors = {},
            std::span<const ContainerLock> stagedLocks = {}) const;
        EquipmentBytes encodeSparseWorld(std::span<const char> actorImage, uint64_t tick,
            const std::array<float, 3>& velocity, const std::optional<MeleeAnimation>& melee,
            uint64_t target, bool contact, const ActorCampaignCombat& combat,
            const ActorCampaignLife& primaryLife, std::span<const ActorCampaignLife> neighborLives,
            std::span<const ActorCampaignProjectile> projectiles,
            std::span<const ActorCampaignTimedEffect> timedEffects,
            const std::optional<ActorCampaignCast>& casting, const DynamicActorSet* dynamicActors,
            const InventoryServiceBinding* characterBinding, std::span<const char> sharedScript,
            const PersonalScripts::State* stagedPersonalState, std::span<const char> luaRuntime,
            const EquipmentSessionValues* stagedEquip = nullptr,
            std::span<const std::shared_ptr<const ESM::DoorState>> stagedDoors = {},
            std::span<const ContainerLock> stagedLocks = {}) const;
        EquipmentBytes sealSparseFromActor(std::span<const char> sealedAreaCore,
            std::span<const char> actorImage, uint64_t tick, const std::array<float, 3>& velocity,
            const std::optional<MeleeAnimation>& melee, uint64_t target, bool contact,
            const ActorCampaignCombat& combat, const ActorCampaignLife& primaryLife,
            std::span<const ActorCampaignLife> neighborLives,
            std::span<const ActorCampaignProjectile> projectiles,
            std::span<const ActorCampaignTimedEffect> timedEffects,
            const std::optional<ActorCampaignCast>& casting, const DynamicActorSet* dynamicActors,
            const InventoryServiceBinding* characterBinding, std::span<const char> sharedScript,
            std::span<const char> personalScripts, std::span<const char> luaRuntime,
            const PersonalScripts::State* stagedPersonalState = nullptr) const;
        void recoverSparseWorld(std::span<const std::byte> image, std::span<const ESM::RefId> references);
        const InventoryServiceBinding::WorldItems* worldDomain(CellId cell) const;
        uint32_t worldIndex(CellId cell) const;
        PlainEquipmentValues cellWorldValues(CellId cell,
            const EquipmentRuntime::PreparedWorldTransfer* prepared = nullptr) const;
        ActorSceneWorld collisionWorld(const PlainEquipmentValues& values,
            const std::optional<EquipmentSessionValues::WorldCells>& cells) const;
        ActorSceneWorld collisionWorld(const EquipmentRuntime::PreparedWorldTransfer* prepared = nullptr) const;
        std::shared_ptr<InteriorActorScene> prepareCollisionWorld(const ActorSceneWorld& world,
            std::span<const char> image, std::span<const ActorSceneDoor> doors, bool replan = false) const;
        size_t playerCount() const noexcept { return mBinding.mPlayers.size(); }
        std::optional<size_t> findPlayerIndex(PlayerId player) const noexcept;
        size_t actor(PlayerId player) const;
        size_t container(std::optional<ContainerId> id) const;
        uint32_t interactionReach(PlayerId player, bool telekinesisAllowed) const;
        bool interactionVisible(const Transform& player, uint64_t object) const;
        void validate(const CanonicalServerState& players, const ServerApp::InventoryCommandBinding& command) const;
        void retireCommittedEffects() noexcept;
        SharedWorldScript::Result stagePersonalInvocation(PreparedNativeInventory&, const MWScript::ExecutionContext&,
            const MWScript::ReferenceResolver&, const PersonalScripts::DialogueCall*);

    public:
        struct PlayerAiUpdate
        {
            PlayerId player;
            ActorCampaignCombat::PlayerAi state;
        };
        struct FactionScriptRequest
        {
            PlayerId player;
            ESM::RefId script;
        };
        struct MovementRuleScriptRequest
        {
            ESM::RefId script;
            uint64_t actor = 0, life = 0;
        };
        struct PlayerSocialAction
        {
            enum class Kind : uint8_t
            {
                JoinFaction, SetFactionRank, SetFactionExpelled,
                ReportCrime, ClearBounty, SetCrimeDisposition,
                SetWerewolf, SetKnownWerewolf
            };
            PlayerId player;
            Kind kind;
            ESM::RefId faction;
            int value = 0;
        };
        class PreparedCommand
        {
            friend class InventoryService;
            ServerApp::InventoryCommandBinding mBinding;
            EquipmentRuntime::PreparedTransfer mTransfer;
            PreparedCommand(ServerApp::InventoryCommandBinding binding, EquipmentRuntime::PreparedTransfer transfer)
                : mBinding(std::move(binding)), mTransfer(std::move(transfer)) {}
        public:
            const InventoryTransferSuccess& candidate() const { return mTransfer.candidate(); }
            std::span<const char> image() const { return mTransfer.image(); }
        };
        InventoryService(MWWorld::ESMStore& content, ESM::ReadersCache& readers,
            InventoryServiceBinding binding, bool recovering = false);
        bool characterCreationEnabled() const { return bool(mBinding.mNavigatingActor); }
        std::optional<SharedWorldScript::Result> projectSharedScript(const PreparedNativeInventory*) const;
        bool hasSharedScript() const override { return bool(mBinding.mSharedScript); }
        bool hasPersonalDialogue() const override { return bool(mBinding.mPersonalScripts); }
        const NativeLuaRuntime* luaRuntime() const noexcept { return mBinding.mLuaRuntime.get(); }
        bool appendDialogueIntent(const CanonicalServerState&, const ServerCommandProposal&,
            std::unique_ptr<PreparedNativeInventory>&, const CanonicalWorldState* = nullptr) override;
        bool appendPartyCommand(const CanonicalServerState&, const ServerCommandProposal&,
            std::unique_ptr<PreparedNativeInventory>&) override;
        bool appendScriptedActivation(const CanonicalServerState&, const ServerCommandProposal&,
            std::unique_ptr<PreparedNativeInventory>&, const CanonicalWorldState*) override;
        std::vector<ReliablePersonalDialogue> projectPersonalDialogue(const CanonicalServerState&, SessionId,
            ServerTick, CanonicalRevision, const PreparedNativeInventory* = nullptr) const override;
        std::optional<ReliableAmbientBatch> projectAmbient(const CanonicalServerState&,
            SessionId, ServerTick, CanonicalRevision, const PreparedNativeInventory*) const override;
        const InventoryServiceBinding& characterBinding() const { return mBinding; }
        SharedWorldScript::Result stagePersonalScript(PreparedNativeInventory&, const MWScript::ExecutionContext&);
        SharedWorldScript::Result stagePersonalDialogue(PreparedNativeInventory&, const MWScript::ExecutionContext&,
            const PersonalScripts::DialogueCall&, const MWScript::ReferenceResolver&);
        InventoryService(const InventoryService&) = delete;
        InventoryService& operator=(const InventoryService&) = delete;
        PreparedCommand prepare(const CanonicalServerState& players, const ServerApp::InventoryCommandBinding& command);
        PersistenceResult commit(const CanonicalServerState& players, PreparedCommand& command,
            EquipmentSessionCommitter& durability, std::unique_ptr<const InventoryTransferSuccess>& success,
            EquipmentBytes& bytes);
        void recover(std::span<const std::byte> image, std::span<const ESM::RefId> references);
        std::unique_ptr<PreparedNativeInventory> preparePlayerRespawn(
            const CanonicalServerState&, const ServerCommandProposal&) override;
        std::unique_ptr<PreparedNativeInventory> prepareCharacterCompletion(
            const CanonicalServerState& players, PlayerId player, const CharacterProfile& profile, ServerTick tick,
            std::span<const ItemPrototypeId> acquiredQuestItems = {}) override;
        std::unique_ptr<PreparedNativeInventory> prepareInventory(
            const CanonicalServerState& players, const ServerCommandProposal& command) override;
        std::unique_ptr<PreparedNativeInventory> prepareMeleeAttack(
            const CanonicalServerState& players, const ServerCommandProposal& command, ServerTick tick) override;
        std::unique_ptr<PreparedNativeInventory> prepareMagicUse(
            const CanonicalServerState& players, const ServerCommandProposal& command, ServerTick tick) override;
        bool appendMagicUse(const CanonicalServerState& players, const ServerCommandProposal& command,
            ServerTick tick, PreparedNativeInventory& candidate) override;
        bool appendMeleeAttack(const CanonicalServerState& players, const ServerCommandProposal& command,
            ServerTick tick, PreparedNativeInventory& candidate) override;
        std::span<const std::byte> inventoryImage() const noexcept override;
        void synchronizeCells(const CanonicalServerState& players) override;
        bool hasEnrolledPlayer(PlayerId player) const noexcept override;
        bool enrollPlayer(PlayerId player) override;
        void unenrollLastPlayer(PlayerId player) noexcept override;
        const std::vector<bool>& activeAreas() const noexcept { return mActiveAreas; }
        size_t admittedCellCount() const noexcept { return mBinding.mAreas.size(); }
        size_t dormantCellCount() const noexcept { return mDormantSavedCells.size(); }
        size_t admittedContainerCount() const noexcept { return mBinding.mStaticContainers; }
        size_t admittedLivingActorCount() const noexcept { return mCombat ? mCombat->npcPlacements.size() : 0; }
        bool hasAdmittedCell(CellId cell) const noexcept { return mBinding.mEngineCells.contains(cell); }
        size_t evictColdCells(size_t maxRetainedCells = 0, bool ignoreCooldown = true);
        void setColdCellEvictionPolicy(size_t softCells, size_t targetCells, uint64_t cooldownTicks) noexcept
        {
            mEvictionSoftCellLimit = softCells;
            mEvictionTargetCellLimit = targetCells;
            mEvictionCooldownTicks = cooldownTicks;
        }
        bool ownsNativeDoor(InteractiveObjectId id) const noexcept override
        {
            for (const auto& door : mBinding.mDoors) if (door.mId == id.value()) return true;
            if (mBinding.mTeleportDoors)
                for (const auto& door : *mBinding.mTeleportDoors)
                    if (door.mId == id.value()) return true;
            return false;
        }
        uint64_t physicalScope(PlayerId, const PreparedNativeInventory* = nullptr) const override;
        uint64_t sourceOpportunityOwner() const;
        bool sourceOpportunityAllows(uint64_t player) const;
        bool applyPartyEnrollment(uint64_t story, uint64_t partyId, PlayerId controller, PlayerId character,
            bool helper, const NativeInventoryCommit& persist);
        bool applyPartyLeave(uint64_t story, PlayerId actorPlayer, PlayerId targetPlayer, bool dissolve,
            const NativeInventoryCommit& persist);
        bool applyPartyDisconnect(uint64_t story, PlayerId player, const NativeInventoryCommit& persist);
        bool applyPartyResume(uint64_t story, PlayerId player, bool asHelper, const NativeInventoryCommit& persist);
        bool applyPartyController(uint64_t story, PlayerId newController, const NativeInventoryCommit& persist);
        bool hasLockedQuestProvenance(PlayerId player, const ESM::RefId& item) const;
        bool hasStoryEncounters() const { return mBinding.mPersonalScripts && mBinding.mPersonalScripts->encounters(); }
        std::optional<PlayerPhysicsBaseline> projectPlayerPhysics(const CanonicalServerState&, PlayerId,
            const PreparedNativeInventory* = nullptr) const override;
        std::optional<ServerApp::NativeTravelDiagnostics> travelDiagnostics() const override;
        size_t activeActorCollisionBodies() const
        { return mBinding.mNavigatingActor ? mBinding.mNavigatingActor->bodyCount() : 0; }
        const InteriorActorScene& actorCollisionScene() const { return *mBinding.mNavigatingActor; }
        std::optional<int> selectedNpcWeaponCondition() const
        {
            if (!mCombat) return {};
            const auto weapon = mRuntime.equippedWeaponCondition(mCombatNpcOwner);
            return weapon ? std::optional{weapon->mCondition} : std::nullopt;
        }
        std::optional<int> selectedNpcArmorCondition(int slot) const
        {
            if (!mCombat) return {};
            const auto armor = mRuntime.equippedArmorCondition(mCombatNpcOwner, slot);
            return armor ? std::optional{armor->mCondition} : std::nullopt;
        }
        std::optional<float> selectedNpcWeaponCharge() const
        {
            if (!mCombat) return {};
            const auto weapon = mRuntime.equippedWeaponCondition(mCombatNpcOwner);
            if (!weapon) return {};
            return selectedNpcItemCharge(weapon->mItem);
        }
        std::optional<float> selectedNpcItemCharge(ESM::RefNum instance) const
        {
            if (!mCombat) return {};
            for (const auto& item : mRuntime.installedValues(mCombatNpcOwner).mObjects)
                if (item.mRef.mRefNum == instance) return item.mRef.mEnchantmentCharge;
            return {};
        }
        std::vector<ESM::RefNum> selectedNpcItemIdentities() const
        {
            std::vector<ESM::RefNum> result;
            if (!mCombat) return result;
            for (const auto& item : mRuntime.installedValues(mCombatNpcOwner).mObjects)
                result.push_back(item.mRef.mRefNum);
            return result;
        }
        std::unique_ptr<PreparedNativeInventory> prepareNativeTick(const CanonicalServerState& players,
            ServerTick tick, float seconds, std::unique_ptr<PreparedNativeInventory> command,
            const CanonicalWorldState* world = nullptr,
            std::optional<WaitRestRequest> waitRest = {},
            std::span<const ServerCommandProposal> playerControls = {}) override;
        std::unique_ptr<PreparedNativeInventory> prepareNativeTick(const CanonicalServerState& players,
            ServerTick tick, float seconds, std::unique_ptr<PreparedNativeInventory> command,
            std::optional<ActorMagicCast> actorCast, const CanonicalWorldState* world = nullptr,
            std::span<const PlayerAiUpdate> playerAiUpdates = {},
            std::span<const PlayerSocialAction> socialActions = {},
            std::optional<FactionScriptRequest> factionScript = {},
            std::optional<MovementRuleScriptRequest> movementRuleScript = {},
            std::optional<WaitRestRequest> waitRest = {},
            std::span<const std::pair<size_t, ActorSceneSnapshot>> controlledPlayers = {},
            std::span<const std::pair<size_t, uint8_t>> playerDrawStates = {});
        void bindSunDamageScale(std::function<float(const CanonicalWorldState&, ESM::RefId)> callback)
        { mSunDamageScale = std::move(callback); }
        bool allowsPlayerMovement(PlayerId player) const override;
        std::optional<CellId> movementCell(CellId current, Position3 position) const;
        std::unique_ptr<PreparedNativeInventory> prepareDoorActivation(
            const CanonicalServerState& players, const ServerCommandProposal& command) override;
        std::unique_ptr<PreparedNativeInventory> prepareDoorStep(
            const CanonicalServerState& players, ServerTick tick, float seconds);
        void reportDoorObstruction(const CanonicalServerState& players,
            const ClientDoorObstruction& report, ServerTick tick) override;
        std::optional<ServerApp::InventoryInterestDelivery> projectInventory(const CanonicalServerState& players,
            SessionId target, ServerTick tick, CanonicalRevision revision,
            const PreparedNativeInventory* candidate = nullptr) const override;
        std::optional<ServerApp::InventoryInterestDelivery> projectEquipmentMotion(const CanonicalServerState& players,
            SessionId target, ServerTick tick, CanonicalRevision revision,
            const PreparedNativeInventory* candidate = nullptr) const override;
        std::optional<ServerApp::InventoryInterestDelivery> projectInventoryImpl(const CanonicalServerState& players,
            SessionId target, ServerTick tick, CanonicalRevision revision,
            const PreparedNativeInventory* candidate, bool equipmentOnly) const;
        std::optional<LatestWinsCombatSnapshot> projectCombat(const CanonicalServerState& players,
            SessionId target, ServerTick tick, CanonicalRevision revision,
            const PreparedNativeInventory* candidate = nullptr) const override;
        std::optional<ReliableCombatEventBatch> projectCombatEvents(const CanonicalServerState& players,
            SessionId target, ServerTick tick, CanonicalRevision revision,
            const PreparedNativeInventory* candidate) const override;
        std::optional<ServerApp::InventoryInterestDelivery> project(const CanonicalServerState& players,
            SessionId target, ServerTick tick, CanonicalRevision revision,
            const PreparedCommand* candidate = nullptr,
            const EquipmentRuntime::PreparedEquipment* equipment = nullptr,
            const EquipmentRuntime::PreparedWorldTransfer* world = nullptr,
            std::optional<CellId> area = {},
            const ActorSceneSnapshot* moving = nullptr, std::span<const WeaponWear> wear = {},
            std::span<const ItemCharge> charges = {},
            const ActorCampaignCombat* stagedCombat = nullptr,
            const EquipmentRuntime::PreparedRespawn* respawn = nullptr,
            const EquipmentRuntime::PreparedProjectileLoot* loot = nullptr,
            const InventoryServiceBinding* stagedBinding = nullptr,
            std::span<const ActorSceneSnapshot> actorFrames = {},
            bool equipmentOnly = false) const;
    };
}
#endif
