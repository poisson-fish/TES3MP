#include <apps/openmw/mwmechanics/objectmagic.hpp>
#include <components/esm3/loadgmst.hpp>
#include "equipment_runtime.hpp"
#include "stock_actor_script.hpp"
#include "actor_inventory.hpp"
#include "runtime_phases.hpp"
#include <apps/openmw/mwworld/esmstore.hpp>
#include <components/esm3/loadclot.hpp>
#include <apps/openmw/mwclass/armor.hpp>
#include <apps/openmw/mwclass/clothing.hpp>
#include <apps/openmw/mwclass/creature.hpp>
#include <apps/openmw/mwmechanics/npcstats.hpp>
#include <apps/openmw/mwworld/inventoryitem.hpp>

#include <limits>
#include <stdexcept>

namespace TES3MP::Native
{
    std::vector<PlainEquipmentValues> EquipmentRuntime::installedPlayerValues() const
    {
        std::vector<PlainEquipmentValues> result;
        result.reserve(mActors.size());
        for (size_t i = 0; i < mActors.size(); ++i) result.push_back(installedValues(i));
        return result;
    }

    ContainerStore& EquipmentRuntime::storage(size_t owner)
    {
        const size_t players = playerCount();
        if (owner >= players) return *mContainers.at(owner - players)->mStore;
        return mInventories.at(owner);
    }
    const ContainerStore& EquipmentRuntime::storage(size_t owner) const
    {
        const size_t players = playerCount();
        if (owner >= players) return *mContainers.at(owner - players)->mStore;
        return mInventories.at(owner);
    }
    Ptr EquipmentRuntime::ownerPtr(size_t owner) const
    {
        const size_t players = playerCount();
        if (owner >= players) return mContainers.at(owner - players)->mReference->getPtr();
        return mActors.at(owner)->getPtr();
    }
    InventoryStore* EquipmentRuntime::inventoryStorage(size_t owner)
    {
        return dynamic_cast<InventoryStore*>(&storage(owner));
    }
    const InventoryStore* EquipmentRuntime::inventoryStorage(size_t owner) const
    {
        return dynamic_cast<const InventoryStore*>(&storage(owner));
    }
    EquipmentRuntime::ActorEffects& EquipmentRuntime::effects(size_t owner)
    {
        const size_t players = playerCount();
        return owner >= players ? mContainers.at(owner - players)->mEffects : mActorEffects.at(owner);
    }
    const EquipmentRuntime::ActorEffects& EquipmentRuntime::effects(size_t owner) const
    {
        const size_t players = playerCount();
        return owner >= players ? mContainers.at(owner - players)->mEffects : mActorEffects.at(owner);
    }

    void EquipmentRuntime::installStorage(ContainerStore& live, ContainerStore& candidate, bool replaceStorage) noexcept
    {
        candidate.forEachStored([&](auto& node, auto) { node.mWorldModel = &mWorld; });
        const auto swapLists = [&]<size_t... I>(std::index_sequence<I...>) {
            (std::get<I>(candidate.mLists.all()).mList.swap(std::get<I>(live.mLists.all()).mList), ...);
        };
        swapLists(std::make_index_sequence<12>{});
        if (replaceStorage) live.mStorageIdentity.swap(candidate.mStorageIdentity);
        live.mRechargingItems.clear();
        live.mWeightUpToDate = live.mRechargingItemsUpToDate = false;
        live.mModified = true;
        // Retired nodes cannot deregister their replacements.
        candidate.forEachStored([](auto& node, auto) { node.mWorldModel = nullptr; });
    }

    void EquipmentRuntime::installInventory(size_t actor, InventoryStore& candidate,
        const std::vector<ContainerStoreIterator>& slots, ContainerStoreIterator selected, const Ptr& item,
        std::shared_ptr<EquipmentNpcStats>& stats, bool replaceStorage) noexcept
    {
        auto& live = mInventories[actor];
        installStorage(live, candidate, replaceStorage);
        std::copy(slots.begin(), slots.end(), live.mSlots.begin());
        live.mSelectedEnchantItem = selected;
        mItems[actor] = item;
        mNpcStats[actor].swap(stats);
    }

    void EquipmentRuntime::installPrepared(size_t actor, Installation& staged, ContainerStore& candidate) noexcept
    {
        if (actor >= playerCount())
        {
            installStorage(storage(actor), candidate, false);
            if (auto* inventory = inventoryStorage(actor))
            {
                std::copy(staged.mSlots.begin(), staged.mSlots.end(), inventory->mSlots.begin());
                inventory->mSelectedEnchantItem = staged.mSelected;
            }
        }
        else installInventory(actor, static_cast<InventoryStore&>(candidate), staged.mSlots, staged.mSelected, staged.mItem,
            staged.mPrepared.installationNpcStats());
        auto& pending = effects(actor);
        pending.mListener.mCalls = staged.mEffects.mListener.mCalls;
        pending.mListener.mRemovals.swap(staged.mEffects.mListener.mRemovals);
        pending.mInventoryUpdates = staged.mEffects.mInventoryUpdates;
        pending.mNotifications.swap(staged.mEffects.mNotifications);
    }

    PersistenceResult EquipmentRuntime::persistSession(EquipmentSessionValues values, EquipmentFileSink& file,
        EquipmentBytes& bytes, FileFaults& faults) const
    {
        EquipmentBytes staged;
        encodeSession(std::move(values), staged);
        const auto result = file.writeSessionImage(staged, faults);
        if (result == PersistenceResult::Accepted) bytes.swap(staged);
        return result;
    }

    void EquipmentRuntime::encodeSession(EquipmentSessionValues values, EquipmentBytes& bytes,
        std::span<const EquipmentContainerBinding> membership) const
    {
        // Equipment may generate one split in any actor. Other actors keep
        // their own fields and share the resulting registry counter.
        const size_t players = playerCount();
        if (values.mActors.size() != players)
            throw std::invalid_argument("Session player count changed");
        const size_t count = membership.empty() ? ownerCount() : membership.size() + players;
        const auto reference = [&](size_t owner) {
            return owner < players || membership.empty() ? ownerPtr(owner).getCellRef().getRefNum()
                : membership[owner - players].mPlacement->mRefNum;
        };
        if (values.mContainers.empty())
            for (size_t i = players; i < count; ++i) values.mContainers.push_back(installedValues(i));
        if (values.mContainers.size() != count - players)
            throw std::invalid_argument("Session container count changed");
        if (!values.mWorldItems) values.mWorldItems = mWorldItems;
        if (!values.mWorldCells) values.mWorldCells = mWorldCells;
        if (!values.mDoor) values.mDoor = mDoorState;
        auto counter = values.mActors[0].mLastGenerated;
        for (size_t i = 1; i < players; ++i)
        {
            const auto other = values.mActors[i].mLastGenerated;
            if (other.mContentFile < counter.mContentFile
                || (other.mContentFile == counter.mContentFile && other.mIndex > counter.mIndex)) counter = other;
        }
        for (const auto& container : values.mContainers)
        {
            const auto shared = container.mLastGenerated;
            if (shared.mContentFile < counter.mContentFile
                || (shared.mContentFile == counter.mContentFile && shared.mIndex > counter.mIndex)) counter = shared;
        }
        std::vector<ESM::RefId> ids;
        for (size_t i = 0; i < count; ++i)
        {
            auto& actor = i >= players ? values.mContainers[i - players] : values.mActors[i];
            actor.mLastGenerated = counter;
            actor.validate(mStore, reference(i), mScriptLocals.get());
            if (actor.mNpcStats)
            {
                ids.push_back(actor.mNpcStats->mBase);
                for (auto id : actor.mNpcStats->mSpells) if (!id.empty()) ids.push_back(id);
            }
            for (const auto& object : actor.mObjects)
                for (auto id : { object.mRef.mRefID, object.mRef.mOwner, object.mRef.mSoul,
                         object.mRef.mFaction, object.mRef.mKey, object.mRef.mTrap })
                    if (!id.empty()) ids.push_back(id);
        }
        if (values.mWorldItems)
        {
            values.mWorldItems->mLastGenerated = counter;
            for (const auto& object : values.mWorldItems->mObjects)
                for (auto id : {object.mRef.mRefID, object.mRef.mOwner, object.mRef.mSoul,
                         object.mRef.mFaction, object.mRef.mKey, object.mRef.mTrap})
                    if (!id.empty()) ids.push_back(id);
        }
        validateWorldItems(values);
        std::vector<EquipmentEnvelope> envelopes;
        envelopes.reserve(players);
        for (size_t i = 0; i < players; ++i) envelopes.push_back(expectedEnvelope(values.mActors[i].mActor));
        std::vector<EquipmentBindings> bindings;
        bindings.reserve(players);
        for (size_t i = 0; i < players; ++i) bindings.push_back({ envelopes[i], mStore, ids, mScriptLocals });
        std::vector<EquipmentEnvelope> containerEnvelopes;
        for (size_t i = players; i < count; ++i)
            containerEnvelopes.push_back(expectedEnvelope(reference(i)));
        std::vector<EquipmentBindings> containerBindings;
        for (size_t i = 0; i < containerEnvelopes.size(); ++i)
            containerBindings.push_back({containerEnvelopes[i], mStore, ids, mScriptLocals, membership.empty() ? inventoryStorage(i + players) != nullptr
                : mStore.find(membership[i].mBase) != ESM::Container::sRecordId});
        auto worldBinding = bindings[0]; worldBinding.mMaximumItems = mWorldCapacity;
        encodeEquipmentSession(values, bindings, bytes, containerBindings, mWorldItems ? &worldBinding : nullptr,
            mDoorBinding ? &*mDoorBinding : nullptr, mWorldCells.has_value(), mCellCount);
    }

    InventoryTransferCommand EquipmentRuntime::transferCommand(size_t source, InventoryInstanceId item, int quantity,
        size_t destination) const
    {
        const size_t players = playerCount();
        if (destination == SIZE_MAX) destination = players > 1 ? (source + 1) % players : SIZE_MAX;
        if (source >= players || destination >= players || source == destination)
            throw std::invalid_argument("Transfer actor index out of range");
        const auto from = ownedId(mActors[source]->getPtr().getCellRef().getRefNum());
        return { from, ownedId(mActors[destination]->getPtr().getCellRef().getRefNum()), from, item,
            quantity, mWorld.getPtrRegistryRevision() };
    }

    InventoryTransferCommand EquipmentRuntime::containerCommand(size_t actor, bool drop,
        InventoryInstanceId item, int quantity, size_t shared) const
    {
        const size_t players = playerCount();
        if (actor >= players || shared >= mContainers.size())
            throw std::invalid_argument("Container command requires a bound actor and container");
        const auto player = ownedId(ownerPtr(actor).getCellRef().getRefNum());
        const auto container = ownedId(ownerPtr(players + shared).getCellRef().getRefNum());
        return { drop ? player : container, drop ? container : player, player, item,
            quantity, mWorld.getPtrRegistryRevision() };
    }

    PersistenceResult EquipmentRuntime::execute(InventoryTransferCaller caller, InventoryTransferCommand command,
        EquipmentFileSink& file, std::unique_ptr<const InventoryTransferSuccess>& output,
        EquipmentBytes& bytes, FileFaults& faults)
    {
        using namespace Allocations;
        InPhase phase(Phase::Validation);
        if (mFailedClosed || file.failedClosed())
        {
            mFailedClosed = true;
            return PersistenceResult::Uncertain;
        }
        if (!file.session()) throw std::invalid_argument("Transfer requires a session sink");
        auto prepared = prepare(caller, command);
        EquipmentFileCommitter durability(file, faults);
        return commit(prepared, durability, output, bytes);
    }

    struct EquipmentRuntime::PreparedTransfer::State
    {
        const EquipmentRuntime* mOwner;
        std::weak_ptr<const void> mLifetime;
        std::shared_ptr<const ESM::DoorState> mDoor;
        size_t mInitiator;
        std::array<size_t, 2> mOwners;
        std::array<std::unique_ptr<Installation>, 2> mStaged;
        PtrRegistry::Index mRegistry;
        std::unique_ptr<const InventoryTransferSuccess> mSuccess;
        EquipmentBytes mImage;
    };
    EquipmentRuntime::PreparedTransfer::PreparedTransfer(std::unique_ptr<State> state) : mState(std::move(state)) {}
    EquipmentRuntime::PreparedTransfer::PreparedTransfer(PreparedTransfer&&) noexcept = default;
    EquipmentRuntime::PreparedTransfer& EquipmentRuntime::PreparedTransfer::operator=(PreparedTransfer&&) noexcept = default;
    EquipmentRuntime::PreparedTransfer::~PreparedTransfer() = default;
    const InventoryTransferSuccess& EquipmentRuntime::PreparedTransfer::candidate() const
    {
        if (!mState || !mState->mSuccess) throw std::invalid_argument("Consumed transfer preparation");
        return *mState->mSuccess;
    }
    std::span<const char> EquipmentRuntime::PreparedTransfer::image() const
    {
        (void)candidate();
        return mState->mImage;
    }

    PlainEquipmentValues EquipmentRuntime::preparedValues(const PreparedTransfer& prepared, size_t owner) const
    {
        (void)prepared.candidate();
        const auto& state = *prepared.mState;
        if (state.mOwner != this || state.mLifetime.lock() != mLifetime || state.mDoor != mDoorState
            || state.mSuccess->mCommand.mExpectedRevision != mWorld.getPtrRegistryRevision())
            throw std::invalid_argument("Native projection candidate is stale or foreign");
        for (size_t i = 0; i < 2; ++i)
            if (state.mOwners[i] == owner) return state.mStaged[i]->mSaved;
        return installedValues(owner);
    }

    float EquipmentRuntime::preparedWeight(const PreparedTransfer& prepared, size_t owner) const
    {
        (void)preparedValues(prepared, owner); // Same lifetime/revision validation as projection.
        const auto& state = *prepared.mState;
        for (size_t i = 0; i < 2; ++i) if (state.mOwners[i] == owner)
            return state.mStaged[i]->mPrepared.installationCandidate(
                preparationContext(owner, state.mInitiator), storage(owner)).getWeight();
        return storage(owner).getWeight();
    }

    EquipmentRuntime::PreparedTransfer EquipmentRuntime::prepare(InventoryTransferCaller caller,
        InventoryTransferCommand command, std::optional<size_t> newlyDeadOwner)
    {
        using namespace Allocations;
        InPhase phase(Phase::Validation);
        const auto id = [](InventoryInstanceId value) { return ESM::RefNum{ value.mIndex, value.mContentFile }; };
        if (mFailedClosed || !mConnected || mRestartActor
            || command.mExpectedRevision >= std::numeric_limits<size_t>::max() - 1
            || mWorld.mPtrRegistry.mIndex.size() > registryBound())
            throw std::invalid_argument("Transfer persistence, recovery, revision or registry bound invalid");
        const auto index = [&](InventoryInstanceId value) {
            for (size_t i = 0; i < ownerCount(); ++i)
                if (ownedId(ownerPtr(i).getCellRef().getRefNum()) == value) return i;
            throw std::invalid_argument("Transfer owner is not bound to this runtime");
        };
        const size_t players = playerCount();
        const size_t source = index(command.mSourceOwner), destination = index(command.mDestinationOwner);
        const size_t initiator = index(caller.mInitiator);
        if (command.mTakeAll && (source < players || destination != initiator || command.mQuantity != 1))
            throw std::invalid_argument("Take All requires a shared source and participating player");
        if (initiator >= players || (source >= players && destination != initiator)
            || (destination >= players && source != initiator))
            throw std::invalid_argument("Container intent requires its participating actor as trusted caller");
        const auto corpse = [&](size_t owner) {
            return initialCorpse(ownerPtr(owner)) || newlyDeadOwner == owner;
        };
        for (const auto owner : {source, destination})
            if (owner >= players && actorInventory(ownerPtr(owner)) && !corpse(owner))
                throw std::invalid_argument("Living actor inventory access requires gameplay services");
        validateInventoryTransferIntent(caller, command, { command.mSourceOwner, command.mDestinationOwner },
            mWorld.getPtrRegistryRevision(), ownedId(mWorld.getLastGeneratedRefNum()));
        for (size_t i = 0; i < ownerCount(); ++i)
            validateCaller(i, mWorld.getPtr(ownerPtr(i).getCellRef().getRefNum()));
        const auto item = mWorld.getPtr(id(command.mItem));
        if (!item.hasLiveReference() || item.getContainerStore() != &storage(source))
            throw std::invalid_argument("Transfer item is not owned by the source");
        const std::array owners{ source, destination };
        const std::array contexts{ preparationContext(source, initiator), preparationContext(destination, initiator) };
        phase.set(Phase::Preparation);
        auto prepared = PreparedPlainEquipment::prepareTransfer(
            { ContainerStoreResolution(storage(source), ownerPtr(source)),
                ContainerStoreResolution(storage(destination), ownerPtr(destination)) },
            item, id(command.mItem), command.mExpectedRevision, command.mQuantity, contexts,
            source >= players && corpse(source), command.mTakeAll);
        std::array<std::unique_ptr<Installation>, 2> staged;
        auto registry = mWorld.mPtrRegistry.mIndex;
        EquipmentSessionValues values{ installedPlayerValues() };
        for (size_t i = players; i < ownerCount(); ++i) values.mContainers.push_back(installedValues(i));
        for (size_t i = 0; i < 2; ++i)
        {
            const auto owner = owners[i];
            staged[i] = stageInstallation(owner, ownerPtr(owner), std::move(prepared[i]), initiator);
            (void)staged[i]->mPrepared.installationCandidate(contexts[i], storage(owner));
            storage(owner).forEachStored([&](const auto& ref, auto) { registry.erase(ref.mRef.getRefNum()); });
            for (const auto& object : staged[i]->mSaved.mObjects)
                registry.insert_or_assign(object.mRef.mRefNum, staged[i]->mRegistry.at(object.mRef.mRefNum));
            if (owner >= players) values.mContainers[owner - players] = staged[i]->mSaved;
            else values.mActors[owner] = staged[i]->mSaved;
        }
        const auto revision = staged[1]->mRevision;
        values.mRevision = revision;
        const auto& from = staged[0]->mPrepared.result();
        const auto& to = staged[1]->mPrepared.result();
        const auto count = [](const PlainEquipmentValues& values, ESM::RefNum identity) {
            for (const auto& object : values.mObjects) if (object.mRef.mRefNum == identity) return object.mRef.mCount;
            throw std::logic_error("Transfer result identity missing");
        };
        phase.set(Phase::Result);
        auto success = std::make_unique<InventoryTransferSuccess>(inventoryTransferSuccess(command,
            ownedId(to.mTransferred), count(staged[0]->mSaved, from.mTransferred),
            count(staged[1]->mSaved, to.mTransferred), revision,
            ownedId(from.mSelected), ownedId(to.mSelected), true, true));
        if (command.mTakeAll) success->mNotifications = {};
        for (const auto& transfer : from.mBulkTransfers)
        {
            auto itemCommand = command;
            itemCommand.mItem = ownedId(transfer.mSource);
            itemCommand.mQuantity = transfer.mCount;
            const auto item = inventoryTransferSuccess(itemCommand, ownedId(transfer.mDestination), 0,
                count(staged[1]->mSaved, transfer.mDestination), revision,
                ownedId(from.mSelected), ownedId(to.mSelected), true, true);
            for (const auto& notification : item.mNotifications)
                if (notification) success->mBulkNotifications.push_back(*notification);
        }
        phase.set(Phase::Revalidation);
        for (size_t i = 0; i < 2; ++i) staged[i]->mPrepared.validate(contexts[i]);
        EquipmentBytes encoded;
        encodeSession(std::move(values), encoded);
        auto state = std::make_unique<PreparedTransfer::State>();
        state->mOwner = this;
        state->mLifetime = mLifetime;
        state->mDoor = mDoorState;
        state->mInitiator = initiator;
        state->mOwners = owners;
        state->mStaged = std::move(staged);
        state->mRegistry = std::move(registry);
        state->mSuccess = std::move(success);
        state->mImage = std::move(encoded);
        return PreparedTransfer(std::move(state));
    }

    PersistenceResult EquipmentRuntime::commit(PreparedTransfer& prepared, EquipmentSessionCommitter& durability,
        std::unique_ptr<const InventoryTransferSuccess>& output, EquipmentBytes& bytes)
    {
        using namespace Allocations;
        InPhase phase(Phase::Validation);
        if (mFailedClosed) return PersistenceResult::Uncertain;
        if (!prepared.mState || prepared.mState->mOwner != this
            || prepared.mState->mLifetime.lock() != mLifetime || prepared.mState->mDoor != mDoorState || !prepared.mState->mSuccess || mRestartActor)
            throw std::invalid_argument("Transfer preparation does not belong to this live runtime");
        auto& state = *prepared.mState;
        const auto& command = state.mSuccess->mCommand;
        if (mWorld.getPtrRegistryRevision() != command.mExpectedRevision)
            throw std::invalid_argument("Transfer preparation is stale");
        for (size_t i = 0; i < ownerCount(); ++i)
            validateCaller(i, mWorld.getPtr(ownerPtr(i).getCellRef().getRefNum()));
        std::array<ContainerStore*, 2> candidates;
        phase.set(Phase::Revalidation);
        for (size_t i = 0; i < 2; ++i)
        {
            const auto owner = state.mOwners[i];
            const auto context = preparationContext(owner, state.mInitiator);
            state.mStaged[i]->mPrepared.validate(context);
            candidates[i] = &state.mStaged[i]->mPrepared.installationCandidate(context, storage(owner));
        }
        const auto revision = state.mSuccess->mRevision;
        const auto counter = state.mStaged[1]->mPrepared.result().mLastGenerated;
        phase.set(Phase::Persistence);
        const auto result = durability.commit(state.mImage);
        if (result != PersistenceResult::Accepted)
        {
            mFailedClosed = result == PersistenceResult::Uncertain;
            return result;
        }
        const auto install = [&]() noexcept {
            phase.set(Phase::Installation);
            for (size_t i = 0; i < 2; ++i) installPrepared(state.mOwners[i], *state.mStaged[i], *candidates[i]);
            mWorld.mPtrRegistry.mIndex.swap(state.mRegistry);
            mWorld.mPtrRegistry.mRevision = revision;
            mWorld.mPtrRegistry.mLastGenerated = counter;
            phase.set(Phase::Publication);
            output.swap(state.mSuccess);
            bytes.swap(state.mImage);
        };
        install();
        phase.set(Phase::Retirement);
        prepared.mState.reset();
        return result;
    }

    struct EquipmentRuntime::PreparedEquipment::State
    {
        const EquipmentRuntime* mOwner;
        std::weak_ptr<const void> mLifetime;
        std::shared_ptr<const ESM::DoorState> mDoor;
        size_t mActor;
        std::unique_ptr<Installation> mStaged;
        std::unique_ptr<const EquipmentSuccess> mSuccess;
        EquipmentBytes mImage;
    };
    EquipmentRuntime::PreparedEquipment::PreparedEquipment(std::unique_ptr<State> state) : mState(std::move(state)) {}
    EquipmentRuntime::PreparedEquipment::PreparedEquipment(PreparedEquipment&&) noexcept = default;
    EquipmentRuntime::PreparedEquipment& EquipmentRuntime::PreparedEquipment::operator=(PreparedEquipment&&) noexcept = default;
    EquipmentRuntime::PreparedEquipment::~PreparedEquipment() = default;
    const EquipmentSuccess& EquipmentRuntime::PreparedEquipment::candidate() const
    {
        if (!mState || !mState->mSuccess) throw std::invalid_argument("Consumed equipment preparation");
        return *mState->mSuccess;
    }
    std::span<const char> EquipmentRuntime::PreparedEquipment::image() const
    {
        (void)candidate();
        return mState->mImage;
    }
    PlainEquipmentValues EquipmentRuntime::preparedValues(const PreparedEquipment& prepared, size_t owner) const
    {
        (void)prepared.candidate();
        const auto& state = *prepared.mState;
        if (state.mOwner != this || state.mLifetime.lock() != mLifetime || state.mDoor != mDoorState
            || state.mSuccess->mCommand.mExpectedRevision != mWorld.getPtrRegistryRevision())
            throw std::invalid_argument("Equipment projection candidate is stale or foreign");
        return owner == state.mActor ? state.mStaged->mSaved : installedValues(owner);
    }
    EquipmentRuntime::PreparedEquipment EquipmentRuntime::prepare(EquipmentCaller caller, EquipmentCommand command)
    {
        return prepareEquipment(validateCommand(caller, command), command);
    }

    EquipmentRuntime::PreparedEquipment EquipmentRuntime::prepareNpcEquipment(size_t owner, ESM::RefNum item, int slot)
    {
        if (owner < playerCount() || owner >= ownerCount() || !inventoryStorage(owner))
            throw std::invalid_argument("Native AI equipment owner invalid");
        if (slot != InventoryStore::Slot_CarriedRight && slot != InventoryStore::Slot_Ammunition)
            throw std::invalid_argument("Native AI equipment slot invalid");
        return prepareEquipment(owner, {ownedId(ownerPtr(owner).getCellRef().getRefNum()), ownedId(item),
            mWorld.getPtrRegistryRevision(), EquipmentRequestedState::Equipped, slot});
    }

    float EquipmentRuntime::preparedWeight(const PreparedEquipment& prepared, size_t owner) const
    {
        (void)preparedValues(prepared, owner);
        const auto& state = *prepared.mState;
        return owner == state.mActor ? state.mStaged->mPrepared.installationCandidate(
            preparationContext(owner), storage(owner)).getWeight() : storage(owner).getWeight();
    }

    EquipmentRuntime::PreparedEquipment EquipmentRuntime::prepareEquipment(size_t actor, EquipmentCommand command)
    {
        using namespace Allocations;
        InPhase phase(Phase::Validation);
        if (mFailedClosed || !mConnected || mRestartActor
            || command.mExpectedRevision >= std::numeric_limits<size_t>::max() - 1)
            throw std::invalid_argument("Equipment persistence, recovery or revision mode invalid");
        for (size_t i = 0; i < ownerCount(); ++i) validateCaller(i, ownerPtr(i));
        const size_t players = playerCount();
        const ESM::RefNum item{command.mItem.mIndex, command.mItem.mContentFile};
        phase.set(Phase::Preparation);
        auto input = PreparedPlainEquipment::prepare(ContainerStoreResolution(storage(actor), ownerPtr(actor)),
            mWorld.getPtr(item), item, command.mExpectedRevision,
            command.mState == EquipmentRequestedState::Equipped, preparationContext(actor), command.mSlot);
        auto staged = stageInstallation(actor, ownerPtr(actor), std::move(input), actor < players ? actor : 0);
        // Slot changes invalidate stale commands even when no stack was split.
        staged->mRevision = std::max(staged->mRevision, size_t(command.mExpectedRevision) + 1);
        const auto& result = staged->mPrepared.result();
        auto success = std::make_unique<const EquipmentSuccess>(EquipmentSuccess{command,
            ownedId(result.mSlots[InventoryStore::Slot_Shirt]), ownedId(result.mSelected),
            ownedId(result.mLastGenerated), staged->mRevision, result.mLuck, result.mSkipped});
        EquipmentSessionValues values{installedPlayerValues(), staged->mRevision};
        if (actor < players) values.mActors[actor] = staged->mSaved;
        for (size_t i = players; i < ownerCount(); ++i)
            values.mContainers.push_back(i == actor ? staged->mSaved : installedValues(i));
        EquipmentBytes image;
        encodeSession(std::move(values), image);
        auto state = std::make_unique<PreparedEquipment::State>();
        state->mOwner = this;
        state->mLifetime = mLifetime;
        state->mDoor = mDoorState;
        state->mActor = actor;
        state->mStaged = std::move(staged);
        state->mSuccess = std::move(success);
        state->mImage = std::move(image);
        return PreparedEquipment(std::move(state));
    }
    PersistenceResult EquipmentRuntime::commit(PreparedEquipment& prepared, EquipmentSessionCommitter& durability,
        std::unique_ptr<const EquipmentSuccess>& output, EquipmentBytes& bytes)
    {
        using namespace Allocations;
        InPhase phase(Phase::Validation);
        if (mFailedClosed) return PersistenceResult::Uncertain;
        if (!prepared.mState || prepared.mState->mOwner != this || prepared.mState->mLifetime.lock() != mLifetime || prepared.mState->mDoor != mDoorState
            || !prepared.mState->mSuccess || mRestartActor)
            throw std::invalid_argument("Equipment preparation does not belong to this live runtime");
        auto& state = *prepared.mState;
        const auto& command = state.mSuccess->mCommand;
        if (state.mActor < playerCount() ? validateCommand({command.mActor}, command) != state.mActor
            : command.mActor != ownedId(ownerPtr(state.mActor).getCellRef().getRefNum())
                || command.mExpectedRevision != mWorld.getPtrRegistryRevision())
            throw std::invalid_argument("Equipment preparation actor changed");
        for (size_t i = 0; i < ownerCount(); ++i) validateCaller(i, ownerPtr(i));
        phase.set(Phase::Revalidation);
        auto& staged = *state.mStaged;
        auto& candidate = staged.mPrepared.installationCandidate(preparationContext(state.mActor), storage(state.mActor));
        phase.set(Phase::Persistence);
        const auto outcome = durability.commit(state.mImage);
        if (outcome != PersistenceResult::Accepted)
        {
            mFailedClosed = outcome == PersistenceResult::Uncertain;
            return outcome;
        }
        const auto install = [&]() noexcept {
            phase.set(Phase::Installation);
            installPrepared(state.mActor, staged, candidate);
            mWorld.mPtrRegistry.mIndex.swap(staged.mRegistry);
            mWorld.mPtrRegistry.mRevision = staged.mRevision;
            mWorld.mPtrRegistry.mLastGenerated = staged.mSaved.mLastGenerated;
            phase.set(Phase::Publication);
            output.swap(state.mSuccess);
            bytes.swap(state.mImage);
        };
        install();
        phase.set(Phase::Retirement);
        prepared.mState.reset();
        return outcome;
    }

    FileReadResult EquipmentRuntime::restartSession(const std::filesystem::path& path,
        std::span<const ESM::RefId> referenceIds, std::unique_ptr<const EquipmentSessionValues>& output,
        EquipmentBytes& bytes, FileFaults& faults)
    {
        EquipmentBytes accepted;
        const auto result = readBoundedFile(path, MaxEquipmentSessionBytes, accepted, faults);
        if (result != FileReadResult::Read) return result;
        restoreSession(std::move(accepted), referenceIds, output, bytes);
        return result;
    }

    void EquipmentRuntime::restoreSession(EquipmentBytes accepted, std::span<const ESM::RefId> referenceIds,
        std::unique_ptr<const EquipmentSessionValues>& output, EquipmentBytes& bytes,
        const std::function<void(const EquipmentSessionValues&)>& validate)
    {
        using namespace Allocations;
        InPhase phase(Phase::Validation);
        const size_t players = playerCount();
        if (!mConnected || !mRestartActor || *mRestartActor != players || mFailedClosed)
            throw std::invalid_argument("Session recovery requires a fresh connected runtime");
        std::vector<EquipmentEnvelope> envelopes;
        envelopes.reserve(players);
        for (size_t i = 0; i < players; ++i)
            envelopes.push_back(expectedEnvelope(mActors[i]->getPtr().getCellRef().getRefNum()));
        std::vector<EquipmentBindings> bindings;
        bindings.reserve(players);
        for (size_t i = 0; i < players; ++i)
            bindings.push_back({ envelopes[i], mStore, referenceIds, mScriptLocals });
        auto fresh = restartBindings(mWorld.getLastGeneratedRefNum());
        for (size_t i = 0; i < players; ++i) validateRestart(i, mActors[i]->getPtr(), bindings[i], fresh);
        if (fresh.mRegistry.size() != ownerCount())
            throw std::invalid_argument("Session recovery requires exactly its registered owners");
        phase.set(Phase::Preparation);
        EquipmentSessionValues values;
        std::vector<EquipmentEnvelope> containerEnvelopes;
        for (size_t i = players; i < ownerCount(); ++i)
            containerEnvelopes.push_back(expectedEnvelope(ownerPtr(i).getCellRef().getRefNum()));
        std::vector<EquipmentBindings> containerBindings;
        for (size_t i = 0; i < containerEnvelopes.size(); ++i)
            containerBindings.push_back({containerEnvelopes[i], mStore, referenceIds, mScriptLocals, inventoryStorage(i + players) != nullptr});
        auto worldBinding = bindings[0]; worldBinding.mMaximumItems = mWorldCapacity;
        decodeEquipmentSession(accepted, bindings, values, containerBindings, mWorldItems ? &worldBinding : nullptr,
            mDoorBinding ? &*mDoorBinding : nullptr, mWorldCells.has_value(), mCellCount);
        validateWorldItems(values);
        EquipmentBytes canonical;
        encodeEquipmentSession(values, bindings, canonical, containerBindings, mWorldItems ? &worldBinding : nullptr,
            mDoorBinding ? &*mDoorBinding : nullptr, mWorldCells.has_value(), mCellCount);
        if (canonical != accepted) throw std::invalid_argument("Noncanonical equipment session image");
        if (validate) validate(values); // Cross-subsystem invariants precede all installation.
        fresh.mSavedCounter = values.mActors[0].mLastGenerated;
        std::vector<std::unique_ptr<RestartInstallation>> staged(players);
        std::vector<InventoryStore*> candidates(players);
        auto registry = fresh.mRegistry;
        for (size_t i = 0; i < players; ++i)
        {
            std::unique_ptr<const RestoredPlainEquipment> restored = std::make_unique<RestoredPlainEquipment>(
                RestoredPlainEquipment::restore(values.mActors[i], mStore, envelopes[i].mActor, mScriptLocals));
            staged[i] = stageRestart(i, mActors[i]->getPtr(), bindings[i], fresh, restored);
            candidates[i] = &staged[i]->mRestored->installationCandidate(mStore, envelopes[i].mActor, fresh.mSavedCounter);
            for (const auto& object : values.mActors[i].mObjects)
                if (!registry.emplace(object.mRef.mRefNum, staged[i]->mRegistry.at(object.mRef.mRefNum)).second)
                    throw std::invalid_argument("Session recovery registry identity collision");
        }
        std::vector<std::unique_ptr<RestoredPlainEquipment>> containers;
        std::vector<ContainerStore*> sharedCandidates;
        std::vector<std::vector<ContainerStoreIterator>> sharedSlots;
        std::vector<ContainerStoreIterator> sharedSelected;
        for (size_t i = 0; i < values.mContainers.size(); ++i)
        {
            containers.push_back(std::make_unique<RestoredPlainEquipment>(RestoredPlainEquipment::restore(
                values.mContainers[i], mStore, ownerPtr(i + players).getCellRef().getRefNum(), mScriptLocals,
                inventoryStorage(i + players) == nullptr)));
            auto& candidate = containers.back()->installationStorage(
                mStore, ownerPtr(i + players).getCellRef().getRefNum(), fresh.mSavedCounter);
            sharedCandidates.push_back(&candidate);
            auto& live = storage(i + players);
            sharedSlots.emplace_back(InventoryStore::Slots, live.end());
            sharedSelected.push_back(live.end());
            candidate.forEachStored([&](auto& node, auto it) {
                it.mContainer = &live;
                Ptr ptr(&node, nullptr);
                ptr.mContainerStore = &live;
                for (int slot = 0; slot < InventoryStore::Slots; ++slot)
                    if (node.mRef.getRefNum() == values.mContainers[i].mSlots[slot]) sharedSlots[i][slot] = it;
                if (node.mRef.getRefNum() == values.mContainers[i].mSelected) sharedSelected[i] = it;
                if (!registry.emplace(node.mRef.getRefNum(), ptr).second)
                    throw std::invalid_argument("Container recovery identity collision");
            });
        }
        phase.set(Phase::Result);
        auto restoredWorld = values.mWorldItems;
        auto restoredCells = values.mWorldCells;
        auto restoredDoor = values.mDoor;
        auto saved = std::make_unique<const EquipmentSessionValues>(std::move(values));
        phase.set(Phase::Revalidation);
        for (size_t i = 0; i < players; ++i) validateRestart(i, mActors[i]->getPtr(), bindings[i], fresh);
        const auto install = [&]() noexcept {
            phase.set(Phase::Installation);
            for (size_t i = 0; i < players; ++i)
                installInventory(i, *candidates[i], staged[i]->mSlots, staged[i]->mSelected, staged[i]->mItem, staged[i]->mNpcStats, true);
            mWorld.mPtrRegistry.mIndex.swap(registry);
            for (size_t i = 0; i < sharedCandidates.size(); ++i)
            {
                installStorage(storage(i + players), *sharedCandidates[i], true);
                if (auto* inventory = inventoryStorage(i + players))
                {
                    std::copy(sharedSlots[i].begin(), sharedSlots[i].end(), inventory->mSlots.begin());
                    inventory->mSelectedEnchantItem = sharedSelected[i];
                }
            }
            mWorld.mPtrRegistry.mRevision = saved->mRevision;
            mWorld.mPtrRegistry.mLastGenerated = fresh.mSavedCounter;
            mWorldItems.swap(restoredWorld);
            mWorldCells.swap(restoredCells);
            mDoorState.swap(restoredDoor);
            mRestartActor.reset();
            phase.set(Phase::Publication);
            output.swap(saved);
            bytes.swap(accepted);
        };
        install();
        phase.set(Phase::Retirement);
    }

    struct EquipmentRuntime::PreparedRespawn::State
    {
        EquipmentRuntime* runtime;
        size_t owner;
        size_t beforeRevision;
        ESM::RefNum counter;
        std::unique_ptr<RestoredPlainEquipment> restored;
        ContainerStore* candidate;
        PtrRegistry::Index registry;
        std::vector<ContainerStoreIterator> slots;
        ContainerStoreIterator selected;
        EquipmentBytes image;
        PlainEquipmentValues values;
        Ptr playerItem;
        State(EquipmentRuntime& ownerRuntime, size_t ownerIndex, ContainerStore& live)
            : runtime(&ownerRuntime), owner(ownerIndex), beforeRevision(ownerRuntime.mWorld.getPtrRegistryRevision()),
              slots(InventoryStore::Slots, live.end()), selected(live.end()) {}
    };
    EquipmentRuntime::PreparedRespawn::PreparedRespawn(std::unique_ptr<State> state) : mState(std::move(state)) {}
    EquipmentRuntime::PreparedRespawn::~PreparedRespawn() = default;
    std::span<const char> EquipmentRuntime::PreparedRespawn::image() const { return mState->image; }
    size_t EquipmentRuntime::PreparedRespawn::owner() const { return mState->owner; }
    const PlainEquipmentValues& EquipmentRuntime::PreparedRespawn::values() const { return mState->values; }
    size_t EquipmentRuntime::PreparedRespawn::revision() const { return mState->beforeRevision + 1; }

    std::unique_ptr<EquipmentRuntime::PreparedRespawn> EquipmentRuntime::prepareInventoryReplacement(
        size_t owner, const PlainEquipmentValues& baseline, ESM::RefNum candidateCounter)
    {
        if (!mConnected || mRestartActor || mFailedClosed || owner >= ownerCount()
            || mWorld.getPtrRegistryRevision() >= std::numeric_limits<size_t>::max() - 1)
            throw std::invalid_argument("NPC respawn owner or runtime invalid");
        const auto actorId = ownerPtr(owner).getCellRef().getRefNum();
        baseline.validate(mStore, actorId, mScriptLocals.get());
        auto replacement = baseline;
        auto counter = mWorld.getLastGeneratedRefNum();
        if (candidateCounter.isSet())
        {
            if (candidateCounter.mContentFile != -1 || candidateCounter.mIndex < counter.mIndex)
                throw std::invalid_argument("NPC respawn candidate counter invalid");
            counter = candidateCounter;
        }
        if (counter.mContentFile != -1 || replacement.mObjects.size() > UINT32_MAX - counter.mIndex)
            throw std::invalid_argument("NPC respawn item identity counter exhausted");
        std::map<ESM::RefNum, ESM::RefNum> identities;
        for (auto& object : replacement.mObjects)
        {
            const auto prior = object.mRef.mRefNum;
            const ESM::RefNum fresh{++counter.mIndex, -1};
            identities.emplace(prior, fresh);
            object.mRef.mRefNum = fresh;
        }
        for (auto& slot : replacement.mSlots)
            if (slot.isSet()) slot = identities.at(slot);
        if (replacement.mSelected.isSet()) replacement.mSelected = identities.at(replacement.mSelected);
        replacement.mLastGenerated = counter;
        const size_t players = playerCount();
        EquipmentSessionValues values{installedPlayerValues(),
            mWorld.getPtrRegistryRevision() + 1};
        for (size_t i = players; i < ownerCount(); ++i)
            values.mContainers.push_back(i == owner ? replacement : installedValues(i));
        if (owner < players) values.mActors[owner] = replacement;
        auto& live = storage(owner);
        auto staged = std::make_unique<PreparedRespawn::State>(*this, owner, live);
        staged->counter = counter;
        staged->values = replacement;
        encodeSession(std::move(values), staged->image);
        staged->restored = std::make_unique<RestoredPlainEquipment>(RestoredPlainEquipment::restore(
            replacement, mStore, actorId, mScriptLocals, !inventoryStorage(owner)));
        auto& candidate = staged->restored->installationStorage(mStore, actorId, counter);
        staged->candidate = &candidate;
        staged->registry = mWorld.mPtrRegistry.mIndex;
        for (const auto& object : installedValues(owner).mObjects)
            staged->registry.erase(object.mRef.mRefNum);
        candidate.forEachStored([&](auto& node, auto it) {
            it.mContainer = &live;
            Ptr ptr(&node, nullptr);
            ptr.mContainerStore = &live;
            const auto id = node.mRef.getRefNum();
            for (int slot = 0; slot < InventoryStore::Slots; ++slot)
                if (id == replacement.mSlots[slot]) staged->slots[slot] = it;
            if (id == replacement.mSelected) staged->selected = it;
            if (!staged->registry.emplace(id, ptr).second)
                throw std::invalid_argument("NPC respawn item identity collision");
        });
        if (staged->registry.size() > registryBound())
            throw std::invalid_argument("NPC respawn registry bound exceeded");
        return std::unique_ptr<PreparedRespawn>(new PreparedRespawn(std::move(staged)));
    }

    std::unique_ptr<EquipmentRuntime::PreparedRespawn> EquipmentRuntime::prepareRespawn(
        size_t owner, const PlainEquipmentValues& baseline, ESM::RefNum candidateCounter)
    {
        if (owner < playerCount()) throw std::invalid_argument("NPC respawn cannot replace a player inventory");
        return prepareInventoryReplacement(owner, baseline, candidateCounter);
    }

    std::unique_ptr<EquipmentRuntime::PreparedRespawn> EquipmentRuntime::prepareCharacterInventory(
        size_t owner, const PlainEquipmentValues& baseline)
    {
        if (owner >= playerCount() || mNpcStats[owner] || baseline.mNpcStats)
            throw std::invalid_argument("Character inventory requires the actor campaign stat owner");
        return prepareInventoryReplacement(owner, baseline, {});
    }

    std::unique_ptr<EquipmentRuntime::PreparedRespawn> EquipmentRuntime::prepareWerewolfEquipment(
        size_t owner, bool transformed)
    {
        const size_t players = playerCount();
        if (!mConnected || mRestartActor || mFailedClosed || owner >= players
            || mWorld.getPtrRegistryRevision() >= std::numeric_limits<size_t>::max() - 1)
            throw std::invalid_argument("Werewolf equipment owner or runtime invalid");
        const auto robeId = ESM::RefId::stringRefId("werewolfrobe");
        if (!mStore.get<ESM::Clothing>().search(robeId))
            throw std::invalid_argument("Werewolf robe is absent from the bound loadout");
        const auto actorId = ownerPtr(owner).getCellRef().getRefNum();
        auto replacement = installedValues(owner);
        auto counter = mWorld.getLastGeneratedRefNum();
        if (counter.mContentFile != -1) throw std::invalid_argument("Werewolf item counter invalid");
        if (transformed)
        {
            if (replacement.mObjects.size() >= PlainEquipmentValues::MaxItems || counter.mIndex == UINT32_MAX)
                throw std::invalid_argument("Werewolf robe exceeds inventory capacity");
            replacement.mSlots.fill({});
            ESM::ObjectState robe;
            robe.blank();
            robe.mRef.mRefID = robeId;
            robe.mRef.mRefNum = {++counter.mIndex, -1};
            robe.mRef.mCount = 1;
            robe.mEnabled = 1;
            robe.mHasCustomState = false;
            replacement.mObjects.push_back(std::move(robe));
            replacement.mSlots[InventoryStore::Slot_Robe] = counter;
        }
        else
        {
            const auto equipped = replacement.mSlots[InventoryStore::Slot_Robe];
            const auto robe = std::ranges::find(replacement.mObjects, equipped,
                [](const auto& object) { return object.mRef.mRefNum; });
            if (robe == replacement.mObjects.end() || robe->mRef.mRefID != robeId)
                throw std::invalid_argument("Werewolf robe identity changed");
            replacement.mObjects.erase(robe);
            replacement.mSlots[InventoryStore::Slot_Robe] = {};
        }
        replacement.mLastGenerated = counter;
        replacement.validate(mStore, actorId, mScriptLocals.get());
        EquipmentSessionValues values{installedPlayerValues(),
            mWorld.getPtrRegistryRevision() + 1};
        values.mActors[owner] = replacement;
        for (size_t i = players; i < ownerCount(); ++i) values.mContainers.push_back(installedValues(i));
        auto& live = storage(owner);
        auto staged = std::make_unique<PreparedRespawn::State>(*this, owner, live);
        staged->counter = counter;
        staged->values = replacement;
        encodeSession(std::move(values), staged->image);
        staged->restored = std::make_unique<RestoredPlainEquipment>(RestoredPlainEquipment::restore(
            replacement, mStore, actorId, mScriptLocals));
        auto& candidate = staged->restored->installationStorage(mStore, actorId, counter);
        staged->candidate = &candidate;
        staged->registry = mWorld.mPtrRegistry.mIndex;
        for (const auto& object : installedValues(owner).mObjects)
            staged->registry.erase(object.mRef.mRefNum);
        const auto playerItemId = mItems[owner].isEmpty() ? ESM::RefNum{} : mItems[owner].getCellRef().getRefNum();
        candidate.forEachStored([&](auto& node, auto it) {
            it.mContainer = &live;
            Ptr ptr(&node, nullptr);
            ptr.mContainerStore = &live;
            const auto id = node.mRef.getRefNum();
            for (int slot = 0; slot < InventoryStore::Slots; ++slot)
                if (id == replacement.mSlots[slot]) staged->slots[slot] = it;
            if (id == replacement.mSelected) staged->selected = it;
            if (id == playerItemId) staged->playerItem = ptr;
            if (!staged->registry.emplace(id, ptr).second)
                throw std::invalid_argument("Werewolf item identity collision");
        });
        if (staged->registry.size() > registryBound())
            throw std::invalid_argument("Werewolf registry capacity exceeded");
        return std::unique_ptr<PreparedRespawn>(new PreparedRespawn(std::move(staged)));
    }

    void EquipmentRuntime::installRespawn(PreparedRespawn& prepared) noexcept
    {
        auto& staged = *prepared.mState;
        assert(staged.runtime == this && staged.beforeRevision == mWorld.getPtrRegistryRevision());
        auto& live = storage(staged.owner);
        installStorage(live, *staged.candidate, true);
        if (auto* equipped = inventoryStorage(staged.owner))
        {
            std::copy(staged.slots.begin(), staged.slots.end(), equipped->mSlots.begin());
            equipped->mSelectedEnchantItem = staged.selected;
        }
        if (staged.owner < playerCount()) mItems[staged.owner] = staged.playerItem;
        mWorld.mPtrRegistry.mIndex.swap(staged.registry);
        mWorld.mPtrRegistry.mRevision = staged.beforeRevision + 1;
        mWorld.mPtrRegistry.mLastGenerated = staged.counter;
    }

    struct EquipmentRuntime::PreparedProjectileLoot::State
    {
        struct Replacement
        {
            size_t owner;
            std::unique_ptr<RestoredPlainEquipment> restored;
            ContainerStore* candidate = nullptr;
            std::vector<ContainerStoreIterator> slots;
            ContainerStoreIterator selected;
            Ptr playerItem;
            Replacement(size_t index, ContainerStore& live)
                : owner(index), slots(InventoryStore::Slots, live.end()), selected(live.end()) {}
        };
        EquipmentRuntime* runtime;
        size_t beforeRevision;
        uint64_t revision;
        ESM::RefNum counter;
        PtrRegistry::Index registry;
        std::vector<Replacement> replacements;
        std::optional<size_t> staticContainers;
        std::unique_ptr<WorldModel> dynamicWorld;
        std::vector<std::unique_ptr<SharedInventory>> dynamic;
        std::vector<std::unique_ptr<SharedInventory>> installed;
        State(EquipmentRuntime& value, const EquipmentSessionValues& values)
            : runtime(&value), beforeRevision(value.mWorld.getPtrRegistryRevision()),
              revision(values.mRevision), counter(values.mActors[0].mLastGenerated),
              registry(value.mWorld.mPtrRegistry.mIndex) {}
    };
    EquipmentRuntime::PreparedProjectileLoot::PreparedProjectileLoot(std::unique_ptr<State> state)
        : mState(std::move(state)) {}
    EquipmentRuntime::PreparedProjectileLoot::~PreparedProjectileLoot() = default;
    bool EquipmentRuntime::PreparedProjectileLoot::replaces(size_t owner) const noexcept
    {
        return std::ranges::any_of(mState->replacements,
            [owner](const auto& replacement) { return replacement.owner == owner; });
    }
    uint64_t EquipmentRuntime::PreparedProjectileLoot::beforeRevision() const noexcept
    { return mState->beforeRevision; }

    uint64_t EquipmentRuntime::PreparedProjectileLoot::revision() const noexcept { return mState->revision; }
    PlainEquipmentValues EquipmentRuntime::PreparedProjectileLoot::values(size_t owner) const
    {
        const auto found = std::ranges::find(mState->replacements, owner, &State::Replacement::owner);
        if (found == mState->replacements.end()) throw std::invalid_argument("Inventory replacement owner missing");
        PlainEquipmentValues result;
        found->restored->exportValues(result);
        result.mLastGenerated = mState->counter;
        return result;
    }

    std::unique_ptr<EquipmentRuntime::PreparedProjectileLoot> EquipmentRuntime::prepareProjectileLoot(
        const EquipmentSessionValues& values, std::span<const size_t> owners,
        std::optional<size_t> staticContainers, std::span<const EquipmentContainerBinding> dynamic)
    {
        const size_t players = playerCount();
        const size_t count = staticContainers ? players + *staticContainers + dynamic.size() : ownerCount();
        if (staticContainers && (*staticContainers > mContainers.size() || dynamic.size() > 32))
            throw std::invalid_argument("Dynamic inventory membership capacity invalid");
        if (!mConnected || mRestartActor || mFailedClosed || owners.empty()
            || owners.size() > count || values.mRevision <= mWorld.getPtrRegistryRevision()
            || values.mActors.size() != players || values.mContainers.size() != count - players)
            throw std::invalid_argument("Projectile loot replacement boundary invalid");
        auto staged = std::make_unique<PreparedProjectileLoot::State>(*this, values);
        staged->replacements.reserve(owners.size());
        staged->staticContainers = staticContainers;
        if (staticContainers)
        {
            staged->installed.resize(*staticContainers + dynamic.size());
            staged->dynamicWorld = std::make_unique<WorldModel>(mWorld.mStore, mWorld.mReaders, 1);
            staged->dynamicWorld->setLastGeneratedRefNum(staged->counter);
            for (size_t at = *staticContainers; at < mContainers.size(); ++at)
            {
                const auto& old = *mContainers[at];
                staged->registry.erase(old.mReference->getPtr().getCellRef().getRefNum());
                old.mStore->forEachStored([&](const auto& item, auto) { staged->registry.erase(item.mRef.getRefNum()); });
            }
            for (const auto& binding : dynamic)
            {
                if (!binding.mPlacement || binding.mPlacement->mRefID != binding.mBase)
                    throw std::invalid_argument("Dynamic inventory reference invalid");
                auto shared = std::make_unique<SharedInventory>();
                shared->mReference = std::make_unique<ManualRef>(mStore, binding.mBase);
                auto ptr = shared->mReference->getPtr();
                if (!ptr.getClass().isActor() || (!ptr.getClass().getScript(ptr).empty()
                    && stockActorSpawnDisease(ptr.getClass().getScript(ptr), mStore).empty()))
                    throw std::invalid_argument("Dynamic inventory actor unsupported");
                ptr.getCellRef() = CellRef(*binding.mPlacement);
                ptr.getRefData().setPosition(binding.mPlacement->mPos);
                shared->mStore = std::make_unique<InventoryStore>();
                staged->dynamicWorld->registerPtr(ptr);
                shared->mStore->setPtr(ptr, *staged->dynamicWorld);
                Misc::Rng::Generator unused{0};
                shared->mStore->fill({}, {}, unused);
                shared->mStore->setContListener(&shared->mEffects.mListener);
                static_cast<InventoryStore&>(*shared->mStore).setInvListener(&shared->mEffects.mListener);
                if (!staged->registry.emplace(ptr.getCellRef().getRefNum(), ptr).second)
                    throw std::invalid_argument("Dynamic inventory actor identity collision");
                staged->dynamic.push_back(std::move(shared));
            }
        }
        const auto target = [&](size_t owner) -> ContainerStore& {
            return staticContainers && owner >= players + *staticContainers
                ? *staged->dynamic.at(owner - players - *staticContainers)->mStore : storage(owner);
        };
        const auto reference = [&](size_t owner) {
            return staticContainers && owner >= players + *staticContainers
                ? staged->dynamic.at(owner - players - *staticContainers)->mReference->getPtr() : ownerPtr(owner);
        };
        for (size_t owner : owners)
        {
            if (owner >= count || std::ranges::any_of(staged->replacements,
                    [owner](const auto& entry) { return entry.owner == owner; }))
                throw std::invalid_argument("Projectile loot replacement owner invalid");
            auto& live = target(owner);
            const auto& replacement = owner < players ? values.mActors[owner] : values.mContainers[owner - players];
            replacement.validate(mStore, reference(owner).getCellRef().getRefNum(), mScriptLocals.get());
            live.forEachStored([&](const auto& item, auto) { staged->registry.erase(item.mRef.getRefNum()); });
            staged->replacements.emplace_back(owner, live);
            auto& entry = staged->replacements.back();
            entry.restored = std::make_unique<RestoredPlainEquipment>(RestoredPlainEquipment::restore(
                replacement, mStore, reference(owner).getCellRef().getRefNum(), mScriptLocals));
            auto& candidate = entry.restored->installationStorage(mStore,
                reference(owner).getCellRef().getRefNum(), staged->counter);
            entry.candidate = &candidate;
            const auto playerItem = owner < players && !mItems[owner].isEmpty()
                ? mItems[owner].getCellRef().getRefNum() : ESM::RefNum{};
            candidate.forEachStored([&](auto& node, auto iterator) {
                iterator.mContainer = &live;
                Ptr ptr(&node, nullptr);
                ptr.mContainerStore = &live;
                const auto id = node.mRef.getRefNum();
                for (int slot = 0; slot < InventoryStore::Slots; ++slot)
                    if (id == replacement.mSlots[slot]) entry.slots[slot] = iterator;
                if (id == replacement.mSelected) entry.selected = iterator;
                if (owner < players && id == playerItem) entry.playerItem = ptr;
                if (!staged->registry.emplace(id, ptr).second)
                    throw std::invalid_argument("Projectile loot identity collision");
            });
        }
        if (staged->registry.size() > count * (PlainEquipmentValues::MaxItems + 1))
            throw std::invalid_argument("Projectile loot registry capacity exceeded");
        return std::unique_ptr<PreparedProjectileLoot>(new PreparedProjectileLoot(std::move(staged)));
    }

    bool EquipmentRuntime::stageEquipmentMagic(EquipmentSessionValues& values, size_t owner, ESM::RefId effect,
        std::array<MWMechanics::BoundEquipmentItem, 2>& items, bool removing,
        bool alive, bool werewolf, const MWMechanics::NpcStats& stats,
        const std::function<void()>& drawWeapon, bool extraSpellRemains)
    {
        const size_t players = playerCount();
        if (owner >= ownerCount() || !inventoryStorage(owner)) return false;
        auto& saved = owner < players ? values.mActors[owner] : values.mContainers.at(owner - players);
        auto counter = values.mActors[0].mLastGenerated;
        const auto settings = MWMechanics::boundEquipmentSettings(effect);
        std::array<ESM::RefId, 2> records;
        if (!removing)
        {
            if (saved.mObjects.size() + settings.size() > PlainEquipmentValues::MaxItems
                || settings.size() > UINT32_MAX - counter.mIndex || counter.mContentFile != -1)
                throw std::invalid_argument("Bound equipment item budget exhausted");
            for (size_t i = 0; i < settings.size(); ++i)
            {
                const auto& name = mStore.get<ESM::GameSetting>().find(settings[i])->mValue.getString();
                if (name.empty() || name.size() > 256)
                    throw std::invalid_argument("Bound equipment GMST record exceeds budget");
                const auto record = records[i] = ESM::RefId::stringRefId(name);
                const auto info = inventoryItemRecord(mStore, record);
                if ((info.mType != ESM::Armor::sRecordId && info.mType != ESM::Weapon::sRecordId)
                    || !info.mScript.empty())
                    throw std::invalid_argument("Bound equipment requires a supported unscripted weapon or armor record");
                ESM::ObjectState object; object.blank();
                object.mRef.mRefID = record; object.mRef.mRefNum = {++counter.mIndex, -1};
                object.mRef.mCount = 1; object.mEnabled = 1; object.mHasCustomState = false;
                items[i].item = object.mRef.mRefNum;
                saved.mObjects.push_back(std::move(object));
            }
        }
        // No node is installed before the enclosing durable actor/inventory write.
        saved.mLastGenerated = counter;
        auto restored = RestoredPlainEquipment::restore(saved, mStore, saved.mActor, mScriptLocals);
        auto& inventory = restored.installationCandidate(mStore, saved.mActor, saved.mLastGenerated);
        const auto actor = ownerPtr(owner);
        const auto find = [&](ESM::RefNum id) {
            return std::find_if(inventory.begin(), inventory.end(), [&](const auto& item) {
                return item.getCellRef().getRefNum() == id;
            });
        };
        const auto canEquip = [&](const ConstPtr& item) {
            if (item.getType() == ESM::Armor::sRecordId)
                return static_cast<const MWClass::Armor&>(item.getClass()).canBeEquipped(item, actor, mStore, inventory).first != 0;
            if (item.getType() == ESM::Clothing::sRecordId)
                return static_cast<const MWClass::Clothing&>(item.getClass()).canBeEquipped(item, actor, mStore).first != 0;
            return item.getClass().canBeEquipped(item, actor).first != 0;
        };
        ContainerStoreStackContext split{mStore,
            [&](const Ptr& item) {
                if (counter.mIndex == UINT32_MAX || inventory.storedSize() > PlainEquipmentValues::MaxItems)
                    throw std::invalid_argument("Bound restoration split budget exhausted");
                item.getCellRef().setRefNum({++counter.mIndex, -1});
            },
            [](const Ptr& item, int count) { item.getCellRef() = item.getCellRef().copyWithCount(item.getCellRef().getCount() - count); },
            [](const Ptr& item) { item.getCellRef() = item.getCellRef().copyWithCount(0); },
            [](ESM::RefNum) { return true; }};
        // Preserve identities throughout effect-owned operations, including
        // displaced items which later become another source's restoration link.
        InventoryStoreEquipmentContext equipContext{split, actor, owner < players ? actor : Ptr{},
            [&](const Ptr& item, const ESM::RefId& script) {
                if (script.empty() || owner >= players) return;
                const auto record = inventoryItemRecord(mStore, item.getCellRef().getRefId());
                if (!passiveScriptedItem(record) && !scriptedRangedItem(record))
                    throw std::invalid_argument("Bound equipment scripted unequip unavailable");
                if (mScriptLocals)
                    item.getRefData().getLocals().setVar(mScriptLocals->declarations(mStore, script), "onpcequip", 0);
            }, [](const Ptr&) {}};
        const auto equip = [&](const Ptr& item) {
            if (!alive || werewolf || !canEquip(item)) return;
            const auto [slots, stackable] = item.getClass().getEquipmentSlots(item);
            if (!stackable && item.getCellRef().getCount() > 1 && inventory.storedSize() >= PlainEquipmentValues::MaxItems)
                throw std::invalid_argument("Bound restoration split budget exhausted");
            if (!slots.empty()) inventory.equip(slots.front(), find(item.getCellRef().getRefNum()), equipContext);
        };
        const auto skill = [&](ESM::RefId id) {
            return actor.getClass().isNpc() ? stats.getSkill(id).getModified()
                : static_cast<const MWClass::Creature&>(actor.getClass()).getSkill(actor, id, mStore);
        };
        const auto autoEquip = [&] {
            if (!alive || werewolf) return;
            inventory.autoEquip({mStore, actor.getClass().isNpc(), actor.getClass().isNpc() ? 0
                    : actor.get<ESM::Creature>()->mBase->mAiData.mServices, skill,
                [&](const ConstPtr& item) {
                    const auto& armor = static_cast<const MWClass::Armor&>(item.getClass());
                    return armor.getSkillAdjustedArmorRating(item, skill(armor.getEquipmentSkill(item, mStore)), mStore);
                }, canEquip, [&](const Ptr& item) {
                    if (inventory.storedSize() >= PlainEquipmentValues::MaxItems)
                        throw std::invalid_argument("Bound auto-equipment split budget exhausted");
                    inventory.unstack(item, 1, split);
                }, [] {}});
        };
        size_t addedIndex = 0;
        MWMechanics::BoundEquipmentContext context{inventory, owner < players, !alive, werewolf,
            [&](ESM::RefId record) {
                const auto it = find(items.at(addedIndex++).item);
                if (it != inventory.end() && it->getCellRef().getRefId() == record) return *it;
                throw std::logic_error("Bound item creation lost its identity");
            }, equip,
            [&](const Ptr& item) {
                item.getCellRef() = item.getCellRef().copyWithCount(0);
                inventory.unequipRemovedItem(item, equipContext);
            },
            [&](const MWMechanics::BoundEquipmentItem& item) {
                const auto exact = find(item.previous);
                if (exact != inventory.end() && exact->getCellRef().getRefId() == item.previousRecord) return *exact;
                for (const auto& candidate : inventory)
                    if (candidate.getCellRef().getRefId() == item.previousRecord && canEquip(candidate)
                        && (!mPreserveIdentity || !mPreserveIdentity(candidate.getCellRef().getRefNum()))) return candidate;
                return Ptr{};
            }, autoEquip, drawWeapon};
        bool equipped = true;
        if (effect == ESM::MagicEffect::ExtraSpell)
        {
            if (!removing) MWMechanics::applyExtraSpell(inventory, owner < players,
                [&](int slot) { inventory.unequipSlot(slot, equipContext); });
            else if (owner >= players && !extraSpellRemains) autoEquip();
        }
        else for (size_t i = 0; i < settings.size(); ++i)
        {
            if (removing) MWMechanics::removeBoundEquipment(items[settings.size() - 1 - i], context);
            else
            {
                equipped &= MWMechanics::addBoundEquipment(records[i], items[i], context);
            }
        }
        restored.exportValues(saved);
        if (removing) std::erase_if(saved.mObjects, [&](const auto& object) {
            return std::ranges::any_of(items, [&](const auto& item) { return item.item.isSet() && item.item == object.mRef.mRefNum; });
        });
        for (auto& value : values.mActors) value.mLastGenerated = counter;
        for (auto& value : values.mContainers) value.mLastGenerated = counter;
        if (values.mWorldItems) values.mWorldItems->mLastGenerated = counter;
        return equipped;
    }

    bool EquipmentRuntime::stageEquipmentSelection(EquipmentSessionValues& values, size_t owner,
        ESM::RefNum selected, int slot)
    {
        const size_t players = playerCount();
        if (owner >= ownerCount() || !inventoryStorage(owner)) return false;
        auto& saved = owner < players ? values.mActors[owner] : values.mContainers.at(owner - players);
        auto counter = values.mActors[0].mLastGenerated;
        auto restored = RestoredPlainEquipment::restore(saved, mStore, saved.mActor, mScriptLocals);
        auto& inventory = restored.installationCandidate(mStore, saved.mActor, saved.mLastGenerated);
        const auto item = std::find_if(inventory.begin(), inventory.end(), [&](const auto& value) {
            return value.getCellRef().getRefNum() == selected;
        });
        if (item == inventory.end()) return false;
        const auto actor = ownerPtr(owner);
        const auto slots = item->getClass().getEquipmentSlots(*item).first;
        if (std::ranges::find(slots, slot) == slots.end()) return false;
        const auto allowed = item->getType() == ESM::Armor::sRecordId
            ? static_cast<const MWClass::Armor&>(item->getClass()).canBeEquipped(*item, actor, mStore, inventory)
            : item->getType() == ESM::Clothing::sRecordId
                ? static_cast<const MWClass::Clothing&>(item->getClass()).canBeEquipped(*item, actor, mStore)
                : item->getClass().canBeEquipped(*item, actor);
        if (!allowed.first) return false;
        if (!item->getClass().getEquipmentSlots(*item).second && item->getCellRef().getCount() > 1
            && inventory.storedSize() >= PlainEquipmentValues::MaxItems)
            throw std::invalid_argument("Equipment selection split budget exhausted");
        ContainerStoreStackContext split{mStore,
            [&](const Ptr& value) {
                if (counter.mIndex == UINT32_MAX || inventory.storedSize() >= PlainEquipmentValues::MaxItems)
                    throw std::invalid_argument("Equipment selection split budget exhausted");
                value.getCellRef().setRefNum({++counter.mIndex, -1});
            },
            [](const Ptr& value, int count) {
                value.getCellRef() = value.getCellRef().copyWithCount(value.getCellRef().getCount() - count);
            }, [](const Ptr& value) { value.getCellRef() = value.getCellRef().copyWithCount(0); },
            [](ESM::RefNum) { return true; }};
        inventory.equip(slot, item, {split, actor, owner < players ? actor : Ptr{},
            [&](const Ptr& unequipped, ESM::RefId script) {
                if (script.empty() || owner >= players) return;
                const auto record = inventoryItemRecord(mStore, unequipped.getCellRef().getRefId());
                if (!passiveScriptedItem(record) && !scriptedRangedItem(record))
                    throw std::invalid_argument("Equipment selection scripted unequip unavailable");
                if (mScriptLocals)
                    unequipped.getRefData().getLocals().setVar(mScriptLocals->declarations(mStore, script), "onpcequip", 0);
            }, [](const Ptr&) {}});
        restored.exportValues(saved);
        for (auto& value : values.mActors) value.mLastGenerated = counter;
        for (auto& value : values.mContainers) value.mLastGenerated = counter;
        if (values.mWorldItems) values.mWorldItems->mLastGenerated = counter;
        return saved.mSlots[slot] == selected;
    }

    bool EquipmentRuntime::stageSoulCapture(EquipmentSessionValues& values, size_t owner, ESM::RefId soul, int value)
    {
        const size_t players = playerCount();
        if (owner >= ownerCount() || value <= 0) return false;
        auto& inventory = owner < players ? values.mActors[owner] : values.mContainers.at(owner - players);
        auto counter = values.mActors[0].mLastGenerated;
        auto restored = RestoredPlainEquipment::restore(inventory, mStore, inventory.mActor, mScriptLocals,
            !inventoryStorage(owner));
        auto& candidate = restored.installationStorage(mStore, inventory.mActor, counter);
        const float multiplier = mStore.get<ESM::GameSetting>().find("fSoulgemMult")->mValue.getFloat();
        const auto gem = MWMechanics::soulGem(candidate, value, multiplier);
        if (gem == candidate.end()) return false;
        if (gem->getCellRef().getCount() > 1
            && (inventory.mObjects.size() >= PlainEquipmentValues::MaxItems || counter.mIndex == UINT32_MAX))
            throw std::invalid_argument("Soul capture inventory budget exhausted");
        const ContainerStoreStackContext context{mStore,
            [&](const Ptr& item) { item.getCellRef().setRefNum({++counter.mIndex, -1}); },
            [](const Ptr& item, int count) { item.getCellRef() = item.getCellRef().copyWithCount(item.getCellRef().getCount() - count); },
            [](const Ptr& item) { item.getCellRef() = item.getCellRef().copyWithCount(0); }};
        if (!MWMechanics::captureSoul(candidate, soul, value,
                multiplier, &context)) return false;
        restored.exportValues(inventory);
        for (auto& actor : values.mActors) actor.mLastGenerated = counter;
        for (auto& container : values.mContainers) container.mLastGenerated = counter;
        if (values.mWorldItems) values.mWorldItems->mLastGenerated = counter;
        return true;
    }

    void EquipmentRuntime::installProjectileLoot(PreparedProjectileLoot& prepared) noexcept
    {
        auto& staged = *prepared.mState;
        assert(staged.runtime == this);
        if (staged.staticContainers)
        {
            for (size_t i = 0; i < *staged.staticContainers; ++i)
                staged.installed[i] = std::move(mContainers[i]);
            for (size_t i = 0; i < staged.dynamic.size(); ++i)
            {
                staged.dynamic[i]->mReference->getPtr().mRef->mWorldModel = &mWorld;
                staged.installed[*staged.staticContainers + i] = std::move(staged.dynamic[i]);
            }
            mContainers.swap(staged.installed);
        }
        for (auto& entry : staged.replacements)
        {
            auto& live = storage(entry.owner);
            installStorage(live, *entry.candidate, true);
            if (auto* equipped = inventoryStorage(entry.owner))
            {
                std::copy(entry.slots.begin(), entry.slots.end(), equipped->mSlots.begin());
                equipped->mSelectedEnchantItem = entry.selected;
            }
            if (entry.owner < playerCount()) mItems[entry.owner] = entry.playerItem;
        }
        auto& registry = mWorld.mPtrRegistry;
        registry.mIndex.swap(staged.registry);
        registry.mRevision = staged.revision;
        registry.mLastGenerated = staged.counter;
    }

    void EquipmentRuntime::admitStaticCells(size_t insertAt, std::span<const AdmittedCellInventory> cells,
        MWBase::ScriptManager* declarations)
    {
        if (!mConnected || mRestartActor || mFailedClosed || insertAt > mContainers.size() || !mWorldItems || !mWorldCells)
            throw std::invalid_argument("Dynamic cell admission requires live connected streaming runtime");
        if (cells.empty())
            return;

        size_t totalNewContainers = 0;
        size_t maxCellIndex = mCellCount;
        for (const auto& cell : cells)
        {
            if (cell.cellIndex < mCellCount || cell.cellIndex >= MaxEquipmentCells)
                throw std::invalid_argument("Dynamic cell index outside bounds");
            if (!cell.restoredContainers.empty() && cell.restoredContainers.size() != cell.containers.size())
                throw std::invalid_argument("Restored cell container count mismatch");
            totalNewContainers += cell.containers.size();
            maxCellIndex = std::max(maxCellIndex, size_t(cell.cellIndex) + 1);
        }
        if (mContainers.size() + totalNewContainers > MaxEquipmentContainers || maxCellIndex > MaxEquipmentCells)
            throw std::invalid_argument("Dynamic cell container or area capacity exceeded");

        auto stagedRegistry = mWorld.mPtrRegistry.mIndex;
        auto stagedCounter = mWorld.getLastGeneratedRefNum();
        auto stagedWorldItems = *mWorldItems;
        auto stagedWorldCells = *mWorldCells;
        auto stagedPlacedItems = mPlacedItems;
        auto stagedPlacedItemCells = mPlacedItemCells;

        auto detachedWorld = std::make_unique<WorldModel>(mWorld.mStore, mWorld.mReaders, 1);
        detachedWorld->setLastGeneratedRefNum(stagedCounter);

        std::vector<std::unique_ptr<SharedInventory>> stagedContainers;
        stagedContainers.reserve(totalNewContainers);
        std::vector<std::unique_ptr<RestoredPlainEquipment>> stagedRestorations;
        struct InstalledRestore
        {
            size_t containerIdx = 0;
            ContainerStore* candidate = nullptr;
            std::vector<ContainerStoreIterator> slots;
            std::optional<ContainerStoreIterator> selected;
        };
        std::vector<InstalledRestore> installedRestores;

        const auto bindRangedLocals = [&](ContainerStore& inventory) {
            inventory.forEachStored([&](auto& ref, auto) {
                const auto record = inventoryItemRecord(mStore, ref.mRef.getRefId());
                if (!scriptedRangedItem(record) && !passiveScriptedItem(record)) return;
                if (!mScriptLocals || !declarations)
                    throw std::invalid_argument("Scripted ranged source requires declaration services");
                mScriptLocals->declarations(mStore, record.mScript);
                ref.mData.setLocals(*mStore.get<ESM::Script>().find(record.mScript), *declarations);
            });
        };

        std::set<ESM::RefNum> existingWorldRefs;
        for (const auto& obj : stagedWorldItems.mObjects)
            existingWorldRefs.insert(obj.mRef.mRefNum);

        for (const auto& cell : cells)
        {
            for (size_t cIdx = 0; cIdx < cell.containers.size(); ++cIdx)
            {
                const auto& binding = cell.containers[cIdx];
                if (!binding.mPlacement || !binding.mPlacement->mRefNum.hasContentFile()
                    || binding.mPlacement->mRefID != binding.mBase || !binding.mPlacement->mTrap.empty())
                    throw std::invalid_argument("Dynamic cell container binding invalid");
                auto shared = std::make_unique<SharedInventory>();
                shared->mReference = std::make_unique<ManualRef>(mStore, binding.mBase);
                auto ptr = shared->mReference->getPtr();
                if ((!actorInventory(ptr) && ptr.getType() != ESM::Container::sRecordId)
                    || (!ptr.getClass().getScript(ptr).empty()
                        && !passiveScriptedContainer(ptr.getClass().getScript(ptr))
                        && !(ptr.getType() == ESM::NPC::sRecordId
                            && mStore.get<ESM::Script>().search(ptr.getClass().getScript(ptr)))))
                    throw std::invalid_argument("Dynamic cell shared inventory requires supported container or actor");
                ptr.getCellRef() = CellRef(*binding.mPlacement);
                ptr.getRefData().setPosition(binding.mPlacement->mPos);
                detachedWorld->registerPtr(ptr);
                shared->mStore = ptr.getClass().hasInventoryStore(ptr)
                    ? std::make_unique<InventoryStore>() : std::make_unique<ContainerStore>();
                shared->mStore->setPtr(ptr, *detachedWorld);
                if (!stagedRegistry.emplace(ptr.getCellRef().getRefNum(), ptr).second)
                    throw std::invalid_argument("Dynamic cell owner identity collision");

                const bool hasRestored = cIdx < cell.restoredContainers.size() && cell.restoredContainers[cIdx].has_value();
                if (hasRestored)
                {
                    const auto& saved = *cell.restoredContainers[cIdx];
                    const auto ownerRef = ptr.getCellRef().getRefNum();
                    saved.validate(mStore, ownerRef, mScriptLocals.get());
                    if (saved.mLastGenerated.mContentFile == -1
                        && saved.mLastGenerated.mIndex > stagedCounter.mIndex)
                    {
                        stagedCounter = saved.mLastGenerated;
                        detachedWorld->setLastGeneratedRefNum(stagedCounter);
                    }
                    Misc::Rng::Generator emptyRng{ 0 };
                    shared->mStore->fill({}, {}, emptyRng);
                    auto restored = std::make_unique<RestoredPlainEquipment>(
                        RestoredPlainEquipment::restore(saved, mStore, ownerRef, mScriptLocals,
                            !ptr.getClass().hasInventoryStore(ptr)));
                    auto& candidate = restored->installationStorage(mStore, ownerRef, stagedCounter);
                    detachedWorld->setLastGeneratedRefNum(stagedCounter);
                    InstalledRestore entry;
                    entry.containerIdx = stagedContainers.size();
                    entry.candidate = &candidate;
                    auto& liveStore = *shared->mStore;
                    entry.slots.assign(InventoryStore::Slots, liveStore.end());
                    entry.selected = liveStore.end();
                    candidate.forEachStored([&](auto& node, auto iterator) {
                        iterator.mContainer = &liveStore;
                        Ptr itemPtr(&node, nullptr);
                        itemPtr.mContainerStore = &liveStore;
                        const auto id = node.mRef.getRefNum();
                        if (id.mContentFile == -1 && id.mIndex > stagedCounter.mIndex)
                            stagedCounter = id;
                        for (int slot = 0; slot < InventoryStore::Slots; ++slot)
                            if (id == saved.mSlots[slot]) entry.slots[slot] = iterator;
                        if (id == saved.mSelected) entry.selected = iterator;
                        if (!stagedRegistry.emplace(id, itemPtr).second)
                            throw std::invalid_argument("Dynamic cell restored item identity collision");
                    });
                    stagedRestorations.push_back(std::move(restored));
                    installedRestores.push_back(entry);
                }
                else
                {
                    const uint32_t placementSeed = cell.lootSeed
                        ^ (binding.mPlacement->mRefNum.mIndex * 2654435761u)
                        ^ uint32_t(binding.mPlacement->mRefNum.mContentFile * 40503);
                    Misc::Rng::Generator rng{ placementSeed };
                    const auto& items = ptr.getType() == ESM::NPC::sRecordId ? ptr.get<ESM::NPC>()->mBase->mInventory
                        : ptr.getType() == ESM::Creature::sRecordId ? ptr.get<ESM::Creature>()->mBase->mInventory
                        : ptr.get<ESM::Container>()->mBase->mInventory;
                    shared->mStore->fill(items, actorInventory(ptr) ? binding.mBase : ESM::RefId{}, rng,
                        { mStore, *detachedWorld, cell.lootLevel });
                    bindRangedLocals(*shared->mStore);
                    if (auto* inv = dynamic_cast<InventoryStore*>(shared->mStore.get()))
                        initializeStartingEquipment(ptr, *inv, *detachedWorld, shared->mEffects);
                    stagedCounter = detachedWorld->getLastGeneratedRefNum();
                    shared->mStore->forEachStored([&](auto& node, auto) {
                        Ptr itemPtr(&node, nullptr);
                        itemPtr.mContainerStore = shared->mStore.get();
                        if (!stagedRegistry.emplace(node.mRef.getRefNum(), itemPtr).second)
                            throw std::invalid_argument("Dynamic cell generated item identity collision");
                    });
                }
                shared->mStore->setContListener(&shared->mEffects.mListener);
                if (auto* inv = dynamic_cast<InventoryStore*>(shared->mStore.get()))
                    inv->setInvListener(&shared->mEffects.mListener);
                stagedContainers.push_back(std::move(shared));
            }

            for (const auto& placed : cell.placedWorldItems)
            {
                if (!placed.mRefNum.hasContentFile() || placed.mCount <= 0
                    || !inventoryItemRecord(mStore, placed.mRefID).mScript.empty()
                    || !stagedPlacedItemCells.emplace(placed.mRefNum, cell.cellIndex).second)
                    throw std::invalid_argument("Dynamic cell world item placement invalid or duplicate");
                stagedPlacedItems.push_back(placed);
            }
            if (cell.restoredWorldItems)
            {
                const auto& restoredWorld = *cell.restoredWorldItems;
                if (restoredWorld.mLastGenerated.mContentFile == -1
                    && restoredWorld.mLastGenerated.mIndex > stagedCounter.mIndex)
                    stagedCounter = restoredWorld.mLastGenerated;
                for (const auto& obj : restoredWorld.mObjects)
                {
                    if (obj.mRef.mRefNum.mContentFile == -1 && obj.mRef.mRefNum.mIndex > stagedCounter.mIndex)
                        stagedCounter = obj.mRef.mRefNum;
                    if (!existingWorldRefs.insert(obj.mRef.mRefNum).second
                        || stagedRegistry.contains(obj.mRef.mRefNum))
                        throw std::invalid_argument("Dynamic cell restored world item identity collision");
                    stagedWorldItems.mObjects.push_back(obj);
                    stagedWorldCells.emplace(obj.mRef.mRefNum, cell.cellIndex);
                }
            }
            else
            {
                for (const auto& placed : cell.placedWorldItems)
                {
                    if (!existingWorldRefs.insert(placed.mRefNum).second
                        || stagedRegistry.contains(placed.mRefNum))
                        throw std::invalid_argument("Dynamic cell world item identity collision");
                    ESM::ObjectState object;
                    object.blank();
                    object.mRef = placed;
                    object.mPosition = placed.mPos;
                    object.mHasCustomState = false;
                    stagedWorldItems.mObjects.push_back(std::move(object));
                    stagedWorldCells.emplace(placed.mRefNum, cell.cellIndex);
                }
            }
        }

        if (stagedWorldItems.mObjects.size() > mWorldCapacity)
            throw std::invalid_argument("Dynamic cell world item capacity exceeded");
        stagedWorldItems.mLastGenerated = stagedCounter;
        stagedWorldItems.validate(mStore, stagedWorldItems.mActor, nullptr, mWorldCapacity);

        const size_t newOwnerCount = playerCount() + mContainers.size() + stagedContainers.size();
        if (stagedRegistry.size() > newOwnerCount * (PlainEquipmentValues::MaxItems + 1))
            throw std::invalid_argument("Dynamic cell registry capacity exceeded");

        // Non-throwing installation into live runtime.
        for (const auto& entry : installedRestores)
        {
            auto& live = *stagedContainers[entry.containerIdx]->mStore;
            installStorage(live, *entry.candidate, true);
            if (auto* equipped = dynamic_cast<InventoryStore*>(&live))
            {
                std::copy(entry.slots.begin(), entry.slots.end(), equipped->mSlots.begin());
                equipped->mSelectedEnchantItem = *entry.selected;
            }
        }
        for (auto& shared : stagedContainers)
        {
            shared->mReference->getPtr().mRef->mWorldModel = &mWorld;
            shared->mStore->forEachStored([&](auto& node, auto) {
                node.mWorldModel = &mWorld;
            });
            shared->mEffects.mListener.mCalls = 0;
            shared->mEffects.mListener.mRemovals.clear();
            shared->mEffects.mInventoryUpdates = 0;
            shared->mEffects.mNotifications.clear();
        }
        std::vector<std::unique_ptr<SharedInventory>> merged;
        merged.reserve(mContainers.size() + stagedContainers.size());
        for (size_t i = 0; i < insertAt; ++i)
            merged.push_back(std::move(mContainers[i]));
        for (auto& added : stagedContainers)
            merged.push_back(std::move(added));
        for (size_t i = insertAt; i < mContainers.size(); ++i)
            merged.push_back(std::move(mContainers[i]));
        mContainers.swap(merged);

        mPlacedItems.swap(stagedPlacedItems);
        mPlacedItemCells.swap(stagedPlacedItemCells);
        mWorldItems->swap(stagedWorldItems);
        mWorldCells->swap(stagedWorldCells);
        mCellCount = maxCellIndex;
        auto& registry = mWorld.mPtrRegistry;
        registry.mIndex.swap(stagedRegistry);
        registry.mLastGenerated = stagedCounter;
        ++registry.mRevision;
    }

    void EquipmentRuntime::evictStaticCells(std::span<const uint32_t> areaRemap, size_t newCellCount,
        std::span<const uint8_t> evictStaticContainerMask)
    {
        if (!mWorldItems || !mWorldCells || areaRemap.size() != mCellCount
            || newCellCount == 0 || newCellCount > mCellCount || evictStaticContainerMask.size() > mContainers.size()
            || areaRemap[0] != 0)
            throw std::invalid_argument("Invalid cold-cell eviction domain");
        for (uint32_t mapped : areaRemap)
            if (mapped != UINT32_MAX && mapped >= newCellCount)
                throw std::invalid_argument("Cold-cell eviction area remap out of range");

        auto stagedRegistry = mWorld.mPtrRegistry.mIndex;
        size_t survivingStatic = 0;
        for (size_t c = 0; c < evictStaticContainerMask.size(); ++c)
        {
            if (evictStaticContainerMask[c])
            {
                const auto& shared = *mContainers[c];
                stagedRegistry.erase(shared.mReference->getPtr().getCellRef().getRefNum());
                shared.mStore->forEachStored([&](auto& node, auto) {
                    stagedRegistry.erase(node.mRef.getRefNum());
                });
            }
            else
                ++survivingStatic;
        }

        PlainEquipmentValues stagedWorldItems;
        stagedWorldItems.mActor = mWorldItems->mActor;
        stagedWorldItems.mLastGenerated = mWorldItems->mLastGenerated;
        EquipmentSessionValues::WorldCells stagedWorldCells;
        stagedWorldItems.mObjects.reserve(mWorldItems->mObjects.size());
        for (const auto& obj : mWorldItems->mObjects)
        {
            const auto it = mWorldCells->find(obj.mRef.mRefNum);
            if (it == mWorldCells->end() || it->second >= areaRemap.size())
                throw std::invalid_argument("World item cell index out of range during eviction");
            const uint32_t mapped = areaRemap[it->second];
            if (mapped != UINT32_MAX)
            {
                stagedWorldItems.mObjects.push_back(obj);
                stagedWorldCells.emplace(obj.mRef.mRefNum, mapped);
            }
            else
                stagedRegistry.erase(obj.mRef.mRefNum);
        }

        std::vector<ESM::CellRef> stagedPlacedItems;
        EquipmentSessionValues::WorldCells stagedPlacedItemCells;
        stagedPlacedItems.reserve(mPlacedItems.size());
        for (const auto& placed : mPlacedItems)
        {
            const auto it = mPlacedItemCells.find(placed.mRefNum);
            if (it == mPlacedItemCells.end() || it->second >= areaRemap.size())
                throw std::invalid_argument("Placed world item cell index out of range during eviction");
            const uint32_t mapped = areaRemap[it->second];
            if (mapped != UINT32_MAX)
            {
                stagedPlacedItems.push_back(placed);
                stagedPlacedItemCells.emplace(placed.mRefNum, mapped);
            }
        }

        stagedWorldItems.validate(mStore, stagedWorldItems.mActor, nullptr, mWorldCapacity);

        const size_t dynamicCount = mContainers.size() - evictStaticContainerMask.size();
        std::vector<std::unique_ptr<SharedInventory>> merged;
        merged.reserve(survivingStatic + dynamicCount);
        std::vector<std::unique_ptr<SharedInventory>> discarded;
        discarded.reserve(evictStaticContainerMask.size() - survivingStatic);

        // Non-throwing installation into live runtime (surviving ContainerStore* addresses preserved).
        for (size_t c = 0; c < evictStaticContainerMask.size(); ++c)
        {
            if (evictStaticContainerMask[c])
                discarded.push_back(std::move(mContainers[c]));
            else
                merged.push_back(std::move(mContainers[c]));
        }
        for (size_t c = evictStaticContainerMask.size(); c < mContainers.size(); ++c)
            merged.push_back(std::move(mContainers[c]));
        mContainers.swap(merged);

        mPlacedItems.swap(stagedPlacedItems);
        mPlacedItemCells.swap(stagedPlacedItemCells);
        mWorldItems->swap(stagedWorldItems);
        mWorldCells->swap(stagedWorldCells);
        mCellCount = newCellCount;
        auto& registry = mWorld.mPtrRegistry;
        registry.mIndex.swap(stagedRegistry);
        ++registry.mRevision;
    }

    void EquipmentRuntime::restoreSparseSession(const EquipmentSessionValues& values,
        const std::function<void(const EquipmentSessionValues&)>& validate)
    {
        if (!mConnected || !mRestartActor || *mRestartActor != playerCount() || mFailedClosed)
            throw std::invalid_argument("Sparse session recovery requires fresh connected restart runtime");
        const size_t players = playerCount();
        if (values.mActors.size() != players || values.mContainers.size() != mContainers.size()
            || !values.mWorldItems || !values.mWorldCells || values.mRevision == 0)
            throw std::invalid_argument("Sparse session values do not match admitted domain");

        const auto savedCounter = values.mActors[0].mLastGenerated;
        auto fresh = restartBindings(savedCounter);
        const size_t count = players + mContainers.size();
        std::vector<std::unique_ptr<RestoredPlainEquipment>> restored(count);
        std::vector<ContainerStore*> candidates(count, nullptr);
        std::vector<std::vector<ContainerStoreIterator>> slots(count);
        std::vector<std::optional<ContainerStoreIterator>> selected(count);
        std::vector<Ptr> playerItems(players);
        std::vector<std::shared_ptr<EquipmentNpcStats>> stats(players);
        auto stagedRegistry = fresh.mRegistry;

        for (size_t i = 0; i < count; ++i)
        {
            const auto& saved = i < players ? values.mActors[i] : values.mContainers[i - players];
            const auto ownerRef = ownerPtr(i).getCellRef().getRefNum();
            saved.validate(mStore, ownerRef, mScriptLocals.get());
            auto& live = storage(i);
            slots[i].assign(InventoryStore::Slots, live.end());
            selected[i] = live.end();
            restored[i] = std::make_unique<RestoredPlainEquipment>(
                RestoredPlainEquipment::restore(saved, mStore, ownerRef, mScriptLocals, !inventoryStorage(i)));
            auto& candidate = restored[i]->installationStorage(mStore, ownerRef, savedCounter);
            candidates[i] = &candidate;
            candidate.forEachStored([&](auto& node, auto it) {
                it.mContainer = &live;
                Ptr ptr(&node, nullptr);
                ptr.mContainerStore = &live;
                const auto id = node.mRef.getRefNum();
                for (int slot = 0; slot < InventoryStore::Slots; ++slot)
                    if (id == saved.mSlots[slot]) slots[i][slot] = it;
                if (id == saved.mSelected) selected[i] = it;
                if (i < players && playerItems[i].isEmpty()) playerItems[i] = ptr;
                if (!stagedRegistry.emplace(id, ptr).second)
                    throw std::invalid_argument("Sparse session recovery item identity collision");
            });
            if (i < players && saved.mNpcStats)
            {
                stats[i] = std::make_shared<EquipmentNpcStats>(ownerPtr(i), mStore);
                stats[i]->restore(*saved.mNpcStats, static_cast<const InventoryStore&>(candidate));
            }
        }
        auto restoredWorld = *values.mWorldItems;
        restoredWorld.validate(mStore, restoredWorld.mActor, nullptr, mWorldCapacity);
        for (const auto& obj : restoredWorld.mObjects)
            if (stagedRegistry.contains(obj.mRef.mRefNum))
                throw std::invalid_argument("Sparse session recovery world item identity collision");
        auto restoredCells = *values.mWorldCells;
        if (restoredCells.size() != restoredWorld.mObjects.size())
            throw std::invalid_argument("Sparse session recovery world cell membership mismatch");
        for (const auto& obj : restoredWorld.mObjects)
        {
            const auto it = restoredCells.find(obj.mRef.mRefNum);
            if (it == restoredCells.end() || it->second >= mCellCount)
                throw std::invalid_argument("Sparse session recovery world cell index invalid");
        }
        if (validate) validate(values);

        // Non-throwing installation.
        for (size_t i = 0; i < count; ++i)
        {
            auto& live = storage(i);
            installStorage(live, *candidates[i], true);
            if (auto* equipped = inventoryStorage(i))
            {
                std::copy(slots[i].begin(), slots[i].end(), equipped->mSlots.begin());
                equipped->mSelectedEnchantItem = *selected[i];
            }
            if (i < players)
            {
                mItems[i] = playerItems[i];
                if (stats[i]) mNpcStats[i] = stats[i];
            }
        }
        mWorldItems->swap(restoredWorld);
        mWorldCells->swap(restoredCells);
        auto& registry = mWorld.mPtrRegistry;
        registry.mIndex.swap(stagedRegistry);
        registry.mRevision = values.mRevision;
        registry.mLastGenerated = savedCounter;
        mRestartActor.reset();
    }
}
