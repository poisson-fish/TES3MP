#ifndef TES3MP_NATIVE_EQUIPMENT_RUNTIME_H
#define TES3MP_NATIVE_EQUIPMENT_RUNTIME_H

#include "equipment_command.hpp"
#include <apps/openmw/mwmechanics/boundequipment.hpp>
#include "inventory_transfer_command.hpp"
#include "equipment_file.hpp"
#include "session_commit.hpp"
#include <deque>
#include <functional>
#include <apps/openmw/mwworld/inventorystore.hpp>
#include <apps/openmw/mwworld/manualref.hpp>
#include <apps/openmw/mwworld/worldmodel.hpp>

namespace TES3MP::Native
{
    using namespace MWWorld;

    // Trusted startup inputs, never command fields. Content/services must outlive
    // the nonmovable runtime. No other writer may install these actors' state.
    struct EquipmentActorBinding
    {
        ESM::RefId mBase, mShirt;
        int mCount = 0;
        bool mNpcStats = false;
        // Explicit startup mode; an empty base inventory is valid. Legacy
        // diagnostics/descriptors retain their seed and saved owner identities.
        // Fresh base inventories auto-equip; recovery always retains saved slots.
        bool mBaseInventory = false;
        std::shared_ptr<const ESM::NPC> mCharacterBody;
        bool mEmptyInventory = false;
    };

    struct EquipmentContainerBinding
    {
        // Shared storage: container, NPC or creature. Actors require a placement.
        ESM::RefId mBase;
        std::optional<ESM::CellRef> mPlacement;
        bool mDynamicActor = false;
    };

    class EquipmentRuntime
    {
        friend class InventoryService; // Read-only wire projection; runtime remains the only writer.
        friend class MWWorld::Testing::PlainEquipmentFixture; // Seed/inspect/fault injection only.
        friend PersistenceResult executeEquipment(EquipmentRuntime&, EquipmentCaller, EquipmentCommand,
            EquipmentFileSink&, const EquipmentBindings&, std::unique_ptr<const EquipmentSuccess>&,
            std::vector<char>&, FileFaults&);
        struct Listener final : InventoryStoreListener, ContainerStoreListener
        {
            int mCalls = 0;
            std::vector<std::pair<ESM::RefNum, int>> mRemovals;
            void equipmentChanged() override { ++mCalls; }
            void itemAdded(const ConstPtr&, int) override { ++mCalls; }
            void itemRemoved(const ConstPtr& item, int count) override
            {
                mRemovals.emplace_back(item.getCellRef().getRefNum(), count);
                ++mCalls;
            }
        };
        const ESMStore& mStore;
        WorldModel& mWorld;
        LocalScripts& mScripts;
        const std::string mRuntime;
        const std::array<unsigned char, 32> mContent;
        std::vector<std::shared_ptr<const ESM::NPC>> mCharacterBodies;
        std::vector<std::unique_ptr<ManualRef>> mActors;
        // Stable addresses keep registry pointers and listener bindings valid.
        std::deque<InventoryStore> mInventories;
        std::vector<Ptr> mItems;
        // The runtime is the sole writer of each bound stock NPC stat context.
        // No NPC custom-data or global player is installed alongside it.
        std::vector<std::shared_ptr<EquipmentNpcStats>> mNpcStats;
        std::shared_ptr<const EquipmentScriptLocals> mScriptLocals;

        struct ActorEffects
        {
            // Stock transfer emits two updates per stack, including Take All.
            static constexpr size_t MaxPending = 2 * PreparedPlainEquipment::MaxItems;
            Listener mListener;
            size_t mInventoryUpdates = 0;
            std::vector<ESM::RefNum> mNotifications;
        };
        std::deque<ActorEffects> mActorEffects;
        struct SharedInventory
        {
            std::unique_ptr<ManualRef> mReference;
            std::unique_ptr<ContainerStore> mStore;
            ActorEffects mEffects;
        };
        // Stable addresses keep registry pointers and listener bindings valid.
        std::vector<std::unique_ptr<SharedInventory>> mContainers;
        std::optional<PlainEquipmentValues> mWorldItems;
        std::vector<ESM::CellRef> mPlacedItems;
        std::optional<EquipmentSessionValues::WorldCells> mWorldCells;
        EquipmentSessionValues::WorldCells mPlacedItemCells;
        size_t mCellCount = 1;
        size_t mWorldCapacity = PreparedPlainEquipment::MaxItems;
        std::optional<DoorBinding> mDoorBinding;
        std::shared_ptr<const ESM::DoorState> mDoorState;
        uint64_t mDoorMotion = 1; // Volatile: reconnect/restart establishes a new session generation.
        bool mDoorBlocked = false;
        void validateWorldItems(const EquipmentSessionValues& values) const;
        bool mFailedClosed = false;
        const bool mConnected;
        const bool mConstantEffects;
        const std::shared_ptr<const void> mLifetime = std::make_shared<const char>(0);
        // Actor diagnostics recover 0..playerCount()-1; a connected session uses
        // playerCount() to authorize only recovery of the complete actor set.
        // Never a command field. Only construction can authorize restart.
        // Consumption closes this mode; an ordinary or uncertain runtime can
        // never opt back into it.
        std::optional<size_t> mRestartActor;

        // Private borrowed relocation data never leaves this runtime.
        // Destruction order keeps candidate nodes alive until registry/views die.
        struct Installation
        {
            PreparedPlainEquipment mPrepared;
            PtrRegistry::Index mRegistry;
            size_t mRevision = 0;
            PlainEquipmentValues mSaved;
            std::unique_ptr<const PlainEquipmentResult> mResult;
            ActorEffects mEffects;
            std::vector<ContainerStoreIterator> mSlots;
            ContainerStoreIterator mSelected;
            Ptr mItem;

            Installation(PreparedPlainEquipment prepared, ContainerStore& target)
                : mPrepared(std::move(prepared))
                , mSlots(InventoryStore::Slots, target.end())
                , mSelected(target.end())
            {
            }
        };

        struct RestartBindings
        {
            const EquipmentRuntime* mOwner;
            std::vector<const InventoryStore*> mStores;
            std::vector<std::weak_ptr<const void>> mLifetimes;
            std::vector<std::shared_ptr<const void>> mStorage;
            std::weak_ptr<const void> mScripts;
            PtrRegistry::Index mRegistry;
            size_t mRevision;
            ESM::RefNum mCounter, mSavedCounter;
            std::vector<std::shared_ptr<const EquipmentNpcStats>> mNpcStats;
            std::vector<std::optional<EquipmentNpcStatsValues>> mStatValues;
            std::shared_ptr<const EquipmentScriptLocals> mScriptLocals;
            std::vector<ContainerStoreResolution> mContainers;
        };

        struct RestartInstallation
        {
            // Registry/iterators die before the owned detached nodes.
            std::unique_ptr<const RestoredPlainEquipment> mRestored;
            RestartBindings mFresh;
            PtrRegistry::Index mRegistry;
            std::unique_ptr<const PlainEquipmentValues> mValues;
            std::vector<ContainerStoreIterator> mSlots;
            ContainerStoreIterator mSelected;
            Ptr mItem;
            std::shared_ptr<EquipmentNpcStats> mNpcStats;

            RestartInstallation(const RestartBindings& fresh, InventoryStore& target)
                : mFresh(fresh)
                , mSlots(InventoryStore::Slots, target.end())
                , mSelected(target.end())
            {
            }
        };

        void installInventory(size_t actor, InventoryStore& candidate, const std::vector<ContainerStoreIterator>& slots,
            ContainerStoreIterator selected, const Ptr& item, std::shared_ptr<EquipmentNpcStats>& stats, bool replaceStorage = false) noexcept;
        void installStorage(ContainerStore& live, ContainerStore& candidate, bool replaceStorage) noexcept;
        void installPrepared(size_t owner, Installation& staged, ContainerStore& candidate) noexcept;
        ContainerStore& storage(size_t owner);
        const ContainerStore& storage(size_t owner) const;
        InventoryStore* inventoryStorage(size_t owner);
        const InventoryStore* inventoryStorage(size_t owner) const;
        Ptr ownerPtr(size_t owner) const;
        ActorEffects& effects(size_t owner);
        const ActorEffects& effects(size_t owner) const;
        size_t playerCount() const noexcept { return mActors.size(); }
        size_t ownerCount() const noexcept { return mActors.size() + mContainers.size(); }
        size_t registryBound() const { return ownerCount() * (PlainEquipmentValues::MaxItems + 1); }
        std::vector<PlainEquipmentValues> installedPlayerValues() const;
        PersistenceResult persistSession(EquipmentSessionValues values, EquipmentFileSink& file,
            EquipmentBytes& bytes, FileFaults& faults) const;
        void encodeSession(EquipmentSessionValues values, EquipmentBytes& bytes,
            std::span<const EquipmentContainerBinding> membership = {}) const;
        void bindEffects(size_t actor);
        void initializeStartingEquipment(size_t actor);
        void initializeStartingEquipment(const Ptr& actor, InventoryStore& inventory,
            WorldModel& world, ActorEffects& effects) const;
        void validateCaller(size_t actor, const Ptr& caller) const;
        RestartBindings restartBindings(ESM::RefNum savedCounter) const;
        static bool sameReference(const ConstPtr& a, const ConstPtr& b);
        void validateRestart(size_t actor, const Ptr& caller, const EquipmentBindings& bindings,
            const RestartBindings& fresh) const;
        std::unique_ptr<RestartInstallation> stageRestart(size_t actor, const Ptr& caller,
            const EquipmentBindings& bindings, const RestartBindings& fresh,
            std::unique_ptr<const RestoredPlainEquipment>& input);
        void installRestart(size_t actor, const Ptr& caller, const EquipmentBindings& bindings,
            std::unique_ptr<RestartInstallation>& staged, EquipmentBytes& accepted,
            std::unique_ptr<const PlainEquipmentValues>& output, EquipmentBytes& bytes);
        FileReadResult restartEquipment(size_t actor, const Ptr& caller, const std::filesystem::path& path,
            const EquipmentBindings& bindings, const RestartBindings& fresh,
            std::unique_ptr<const PlainEquipmentValues>& output, EquipmentBytes& bytes, FileFaults& faults);
        std::unique_ptr<Installation> stageInstallation(size_t actor, const Ptr& caller, PreparedPlainEquipment input,
            size_t initiator = 0);
        PersistenceResult commitEquipment(size_t actor, const Ptr& caller, PreparedPlainEquipment input,
            EquipmentFileSink& file, const EquipmentBindings& bindings,
            std::unique_ptr<const PlainEquipmentResult>& output, EquipmentBytes& bytes, FileFaults& faults);
        PlainEquipmentValues installedValues(size_t actor) const;
        PlainEquipmentContext preparationContext(size_t owner, size_t initiator = 0) const;
        static auto cellValues(const ESM::CellRef& ref);
        static bool sameCellRef(const ESM::CellRef& a, const ESM::CellRef& b);
        static bool sameObject(const ESM::ObjectState& a, const ESM::ObjectState& b);
        static bool sameValues(const PlainEquipmentValues& a, const PlainEquipmentValues& b);
        static InventoryInstanceId ownedId(ESM::RefNum id);
        size_t validateCommand(EquipmentCaller caller, const EquipmentCommand& command) const;
        PersistenceResult execute(EquipmentCaller caller, EquipmentCommand command, EquipmentFileSink& file,
            const EquipmentBindings& bindings, std::unique_ptr<const EquipmentSuccess>& output,
            EquipmentBytes& bytes, FileFaults& faults);

        EquipmentEnvelope expectedEnvelope(ESM::RefNum actor) const;

    public:
        struct EquippedWeaponCondition
        {
            ESM::RefNum mItem;
            int mCondition;
            bool operator==(const EquippedWeaponCondition&) const = default;
        };
        // Read the selected stock inventory slot and effective item health.
        // The inventory image remains the only durable writer of condition.
        std::optional<EquippedWeaponCondition> equippedWeaponCondition(size_t owner) const;
        std::optional<EquippedWeaponCondition> equippedArmorCondition(size_t owner, int slot) const;
        // Called only after the enclosing actor image has been durably accepted.
        void installWeaponWear(size_t owner, ESM::RefNum item, int condition,
            std::optional<float> remainder = {}) noexcept;
        void installArmorWear(size_t owner, int slot, ESM::RefNum item, int condition,
            std::optional<float> remainder = {}) noexcept;
        void installEnchantmentCharge(size_t owner, ESM::RefNum item, float charge) noexcept;
        void installConsumedMagicItem(size_t owner, ESM::RefNum item) noexcept;
        class PreparedRespawn
        {
            friend class EquipmentRuntime;
            struct State;
            std::unique_ptr<State> mState;
            explicit PreparedRespawn(std::unique_ptr<State> state);
        public:
            ~PreparedRespawn();
            std::span<const char> image() const;
            size_t owner() const;
            const PlainEquipmentValues& values() const;
            size_t revision() const;
        };
    private:
        std::unique_ptr<PreparedRespawn> prepareInventoryReplacement(size_t owner,
            const PlainEquipmentValues& baseline, ESM::RefNum candidateCounter);
    public:
        // Rebuild one placed actor's starting inventory with fresh item identities.
        // The caller persists image() with the actor life and frame before install.
        std::unique_ptr<PreparedRespawn> prepareRespawn(size_t owner, const PlainEquipmentValues& baseline,
            ESM::RefNum candidateCounter = {});
        std::unique_ptr<PreparedRespawn> prepareCharacterInventory(size_t owner,
            const PlainEquipmentValues& baseline);
        // Replace a player's slots and transformation robe in one detached image.
        // Ordinary item identities and their object state are retained.
        std::unique_ptr<PreparedRespawn> prepareWerewolfEquipment(size_t owner, bool transformed);
        void installRespawn(PreparedRespawn& prepared) noexcept;
        class PreparedProjectileLoot
        {
            friend class EquipmentRuntime;
            struct State;
            std::unique_ptr<State> mState;
            explicit PreparedProjectileLoot(std::unique_ptr<State> state);
        public:
            ~PreparedProjectileLoot();
            bool replaces(size_t owner) const noexcept;
            uint64_t beforeRevision() const noexcept;
            uint64_t revision() const noexcept;
            PlainEquipmentValues values(size_t owner) const;
        };
        std::unique_ptr<PreparedProjectileLoot> prepareProjectileLoot(
            const EquipmentSessionValues& values, std::span<const size_t> owners,
            std::optional<size_t> staticContainers = {},
            std::span<const EquipmentContainerBinding> dynamic = {});
        void installProjectileLoot(PreparedProjectileLoot& prepared) noexcept;
        PlainEquipmentValues stageActorInventory(ESM::RefId record, ESM::RefNum counter,
            uint32_t& rng) const;
        std::function<bool(ESM::RefNum)> mPreserveIdentity;
        bool stageEquipmentMagic(EquipmentSessionValues& values, size_t owner, ESM::RefId effect,
            std::array<MWMechanics::BoundEquipmentItem, 2>& items, bool removing,
            bool alive, bool werewolf, const MWMechanics::NpcStats& stats,
            const std::function<void()>& drawWeapon, bool extraSpellRemains = false);
        bool stageEquipmentSelection(EquipmentSessionValues& values, size_t owner, ESM::RefNum item, int slot);
        bool stageSoulCapture(EquipmentSessionValues& values, size_t owner, ESM::RefId soul, int value);
        class PreparedDoor
        {
            friend class EquipmentRuntime;
            const EquipmentRuntime* mOwner;
            std::weak_ptr<const void> mLifetime;
            std::shared_ptr<const ESM::DoorState> mBefore, mAfter;
            uint64_t mRegistryRevision, mMotion;
            bool mBlocked;
            EquipmentBytes mImage;
            PreparedDoor(const EquipmentRuntime& owner, PreparedDoorChange change, bool activation, bool blocked);
        public:
            std::span<const char> image() const { return mImage; }
            const ESM::DoorState& state() const { return *mAfter; }
            uint64_t motion() const { return mMotion; }
            bool blocked() const { return mBlocked; }
        };
        PreparedDoor prepareDoor(bool activation, float seconds, bool blocked);
        PersistenceResult commit(PreparedDoor& prepared, EquipmentSessionCommitter& durability, EquipmentBytes& bytes);

        class PreparedWorldTransfer
        {
            friend class EquipmentRuntime;
            struct State;
            std::unique_ptr<State> mState;
            explicit PreparedWorldTransfer(std::unique_ptr<State> state);
        public:
            PreparedWorldTransfer(PreparedWorldTransfer&&) noexcept;
            ~PreparedWorldTransfer();
            std::span<const char> image() const;
            uint64_t revision() const;
        };
        PreparedWorldTransfer prepareWorldTransfer(size_t actor, InventoryInstanceId item, int count,
            bool pickup, ESM::Position dropPosition, uint64_t expectedRevision,
            const std::function<ESM::Position(const ESM::ObjectState&)>& placement = {}, uint32_t cell = 0);
        PersistenceResult commit(PreparedWorldTransfer& prepared, EquipmentSessionCommitter& durability,
            EquipmentBytes& bytes);
        // Detached preparation is not a published success. Content/services must
        // outlive it. No engine views escape; commit rechecks its exact runtime
        // lifetime and current state before calling the trusted durability port.
        class PreparedTransfer
        {
            friend class EquipmentRuntime;
            struct State;
            std::unique_ptr<State> mState;
            explicit PreparedTransfer(std::unique_ptr<State> state);
        public:
            PreparedTransfer(PreparedTransfer&&) noexcept;
            PreparedTransfer& operator=(PreparedTransfer&&) noexcept;
            ~PreparedTransfer();
            const InventoryTransferSuccess& candidate() const;
            std::span<const char> image() const;
        };
        PreparedTransfer prepare(InventoryTransferCaller caller, InventoryTransferCommand command,
            std::optional<size_t> newlyDeadOwner = {});
        PersistenceResult commit(PreparedTransfer& prepared, EquipmentSessionCommitter& durability,
            std::unique_ptr<const InventoryTransferSuccess>& output, EquipmentBytes& bytes);

        class PreparedEquipment
        {
            friend class EquipmentRuntime;
            struct State;
            std::unique_ptr<State> mState;
            explicit PreparedEquipment(std::unique_ptr<State> state);
        public:
            PreparedEquipment(PreparedEquipment&&) noexcept;
            PreparedEquipment& operator=(PreparedEquipment&&) noexcept;
            ~PreparedEquipment();
            const EquipmentSuccess& candidate() const;
            std::span<const char> image() const;
        };
        PreparedEquipment prepare(EquipmentCaller caller, EquipmentCommand command);
        // Trusted AI equipment; client commands still authorize player owners only.
        PreparedEquipment prepareNpcEquipment(size_t owner, ESM::RefNum item,
            int slot = InventoryStore::Slot_CarriedRight);
    private:
        PreparedEquipment prepareEquipment(size_t owner, EquipmentCommand command);
    public:
        PersistenceResult commit(PreparedEquipment& prepared, EquipmentSessionCommitter& durability,
            std::unique_ptr<const EquipmentSuccess>& output, EquipmentBytes& bytes);

        // connected fixes this owner's persistence mode for its lifetime. Both
        // transfer and equipment then require a session sink; restartActor == actors.size()
        // means fresh coherent recovery, with commands blocked until all owners install.
        // Shared inventories include placed actors with their stock storage type.
        // They load stock loot once, in binding order. Recovery
        // constructs empty storage and retains placed reference identity/state.
        EquipmentRuntime(const ESMStore& content, WorldModel& world, LocalScripts& scripts,
            std::string runtime, std::array<unsigned char, 32> contentIdentity,
            std::span<const EquipmentActorBinding> actors,
            std::shared_ptr<const EquipmentScriptLocals> locals = {},
            MWBase::ScriptManager* declarations = nullptr,
            std::optional<size_t> restartActor = {}, bool connected = false,
            std::vector<EquipmentContainerBinding> containers = {}, int lootLevel = 1, uint32_t lootSeed = 0,
            std::optional<std::vector<ESM::CellRef>> worldItems = {}, std::optional<ESM::CellRef> door = {},
            std::optional<EquipmentSessionValues::WorldCells> cells = {}, size_t cellCount = 2,
            size_t worldCapacity = PreparedPlainEquipment::MaxItems, bool constantEffects = false);
        // Diagnostic convenience; delegates to the same multi-owner runtime.
        EquipmentRuntime(const ESMStore& content, WorldModel& world, LocalScripts& scripts,
            std::string runtime, std::array<unsigned char, 32> contentIdentity,
            std::span<const EquipmentActorBinding> actors,
            std::shared_ptr<const EquipmentScriptLocals> locals, MWBase::ScriptManager* declarations,
            std::optional<size_t> restartActor, bool connected, ESM::RefId container);
        EquipmentRuntime(const EquipmentRuntime&) = delete;
        EquipmentRuntime& operator=(const EquipmentRuntime&) = delete;

        // Owned intent/observation; no borrowed engine object is published.
        EquipmentCommand command(size_t actor, bool equip) const;
        PersistenceResult execute(EquipmentCaller caller, EquipmentCommand command,
            EquipmentFileSink& file, std::unique_ptr<const EquipmentSuccess>& output,
            EquipmentBytes& bytes, FileFaults& faults);
        InventoryTransferCommand transferCommand(size_t source, InventoryInstanceId item, int quantity,
            size_t destination = SIZE_MAX) const;
        InventoryTransferCommand containerCommand(size_t actor, bool drop, InventoryInstanceId item, int quantity,
            size_t container = 0) const;
        PersistenceResult execute(InventoryTransferCaller caller, InventoryTransferCommand command,
            EquipmentFileSink& file, std::unique_ptr<const InventoryTransferSuccess>& output,
            EquipmentBytes& bytes, FileFaults& faults);
        FileReadResult restartSession(const std::filesystem::path& path, std::span<const ESM::RefId> referenceIds,
            std::unique_ptr<const EquipmentSessionValues>& output, EquipmentBytes& bytes, FileFaults& faults);
        void restoreSession(EquipmentBytes image, std::span<const ESM::RefId> referenceIds,
            std::unique_ptr<const EquipmentSessionValues>& output, EquipmentBytes& bytes,
            const std::function<void(const EquipmentSessionValues&)>& validate = {});
        FileReadResult restart(size_t actor, const std::filesystem::path& path,
            std::span<const ESM::RefId> referenceIds, std::unique_ptr<const PlainEquipmentValues>& output,
            EquipmentBytes& bytes, FileFaults& faults);
        struct AdmittedCellInventory
        {
            uint32_t cellIndex = 0;
            std::vector<EquipmentContainerBinding> containers;
            std::vector<std::optional<PlainEquipmentValues>> restoredContainers;
            std::vector<ESM::CellRef> placedWorldItems;
            std::optional<PlainEquipmentValues> restoredWorldItems;
            int lootLevel = 1;
            uint32_t lootSeed = 0;
        };
        // Atomically admits new static placed actors/containers and ground world items for newly
        // discovered cells. Inserts static containers at `insertAt` (static boundary) without
        // invalidating existing ContainerStore* addresses or live Ptrs.
        void admitStaticCells(size_t insertAt, std::span<const AdmittedCellInventory> cells,
            MWBase::ScriptManager* declarations);
        // Atomically evicts cold static cells (containers, placed ground items, and dropped
        // ground items) while keeping surviving ContainerStore* addresses and live Ptrs valid.
        void evictStaticCells(std::span<const uint32_t> areaRemap, size_t newCellCount,
            std::span<const uint8_t> evictStaticContainerMask);
        // Atomically installs decoded sparse-save inventories (players, admitted containers/actors,
        // and admitted cell world items) into a freshly constructed recovery runtime.
        void restoreSparseSession(const EquipmentSessionValues& values,
            const std::function<void(const EquipmentSessionValues&)>& validate = {});
    private:
        PlainEquipmentValues preparedValues(const PreparedWorldTransfer& prepared, size_t owner) const;
        std::optional<EquipmentSessionValues::WorldCells> preparedWorldCells(const PreparedWorldTransfer& prepared) const;
        const PlainEquipmentValues& worldValues(const PreparedWorldTransfer* prepared = nullptr) const;
        uint32_t worldCell(ESM::RefNum ref, const PreparedWorldTransfer* prepared = nullptr) const;
        PlainEquipmentValues preparedValues(const PreparedTransfer& prepared, size_t owner) const;
        PlainEquipmentValues preparedValues(const PreparedEquipment& prepared, size_t owner) const;
        float preparedWeight(const PreparedTransfer&, size_t owner) const;
        float preparedWeight(const PreparedEquipment&, size_t owner) const;
        float preparedWeight(const PreparedWorldTransfer&, size_t owner) const;
    };
}
#endif
