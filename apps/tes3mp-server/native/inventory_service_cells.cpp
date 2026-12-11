#include "inventory_service_internal.hpp"
#include <apps/openmw/mwworld/cellspaceid.hpp>
#include <apps/openmw/mwworld/inventoryrecordid.hpp>
#include <apps/openmw/mwworld/placedrefid.hpp>
#include <set>

namespace TES3MP::Native
{
    using namespace InventoryDetail;

    namespace
    {
        constexpr uint64_t SceneNeighborMagic = 0x31524f424847494eull;

        std::map<uint64_t, std::vector<char>> splitSceneActorImages(
            std::span<const char> bytes, std::span<const uint64_t> placements)
        {
            std::map<uint64_t, std::vector<char>> result;
            if (bytes.empty() || placements.empty())
                return result;
            std::span<const char> rest = bytes;
            for (size_t i = 0; i < placements.size(); ++i)
            {
                if (i + 1 == placements.size())
                {
                    result.emplace(placements[i], std::vector<char>(rest.begin(), rest.end()));
                    break;
                }
                if (rest.size() < 24)
                    throw std::invalid_argument("Scene actor image truncated during sparse split");
                size_t off = 0;
                if (getAreaWord(rest, off) != SceneNeighborMagic)
                    throw std::invalid_argument("Scene actor image neighbor header invalid");
                const auto first = getAreaWord(rest, off);
                const auto second = getAreaWord(rest, off);
                if (!first || !second || first > rest.size() - off || second != rest.size() - off - first)
                    throw std::invalid_argument("Scene actor image split bounds invalid");
                const auto head = rest.subspan(off, size_t(first));
                result.emplace(placements[i], std::vector<char>(head.begin(), head.end()));
                rest = rest.subspan(off + size_t(first), size_t(second));
            }
            return result;
        }

        std::vector<ESM::RefId> collectValueRefs(const PlainEquipmentValues& values)
        {
            std::vector<ESM::RefId> ids;
            if (values.mNpcStats)
            {
                ids.push_back(values.mNpcStats->mBase);
                for (auto id : values.mNpcStats->mSpells)
                    if (!id.empty()) ids.push_back(id);
            }
            for (const auto& obj : values.mObjects)
                for (auto id : { obj.mRef.mRefID, obj.mRef.mOwner, obj.mRef.mSoul,
                         obj.mRef.mFaction, obj.mRef.mKey, obj.mRef.mTrap })
                    if (!id.empty()) ids.push_back(id);
            return ids;
        }

        std::vector<ESM::RefId> allStoreRefs(const MWWorld::ESMStore& store,
            std::span<const EquipmentActorBinding> actors,
            std::span<const InventoryContainerBinding> containers,
            std::span<const InventoryServiceBinding::WorldItems> areas,
            std::span<const InventoryServiceBinding::DiscoveredCell> extra = {})
        {
            std::vector<ESM::RefId> refs;
            for (const auto& a : actors) if (!a.mBase.empty()) refs.push_back(a.mBase);
            for (const auto& c : containers) if (!c.mBase.empty()) refs.push_back(c.mBase);
            for (const auto& [id, rec] : MWWorld::inventoryRecords(store)) refs.push_back(rec);
            for (const auto& [id, rec] : MWWorld::inventorySoulRecords(store)) refs.push_back(rec);
            for (const auto& npc : store.get<ESM::NPC>()) refs.push_back(npc.mId);
            for (const auto& crea : store.get<ESM::Creature>()) refs.push_back(crea.mId);
            for (const auto& fac : store.get<ESM::Faction>()) refs.push_back(fac.mId);
            for (const auto& sp : store.get<ESM::Spell>()) refs.push_back(sp.mId);
            for (const auto& area : areas)
                for (const auto& [pid, ref] : area.mPlacements)
                    for (auto id : { ref.mRefID, ref.mOwner, ref.mSoul, ref.mFaction, ref.mKey, ref.mTrap })
                        if (!id.empty()) refs.push_back(id);
            for (const auto& cell : extra)
            {
                for (const auto& c : cell.containers)
                {
                    if (!c.mBase.empty()) refs.push_back(c.mBase);
                    if (c.mPlacement)
                        for (auto id : { c.mPlacement->mRefID, c.mPlacement->mOwner, c.mPlacement->mSoul,
                                 c.mPlacement->mFaction, c.mPlacement->mKey, c.mPlacement->mTrap })
                            if (!id.empty()) refs.push_back(id);
                }
                for (const auto& [pid, ref] : cell.world.mPlacements)
                    for (auto id : { ref.mRefID, ref.mOwner, ref.mSoul, ref.mFaction, ref.mKey, ref.mTrap })
                        if (!id.empty()) refs.push_back(id);
            }
            return refs;
        }

        std::vector<char> encodePlainValues(const PlainEquipmentValues& values, const EquipmentEnvelope& envelope,
            const MWWorld::ESMStore& store, std::shared_ptr<const MWWorld::EquipmentScriptLocals> locals,
            bool isInventory, size_t maxItems = PlainEquipmentValues::MaxItems)
        {
            const auto ids = collectValueRefs(values);
            EquipmentBindings bindings{ envelope, store, ids, std::move(locals), isInventory, maxItems };
            EquipmentBytes out;
            encodeEquipment(values, bindings, out);
            return out;
        }

        PlainEquipmentValues decodePlainValues(std::span<const char> bytes, const EquipmentEnvelope& envelope,
            const MWWorld::ESMStore& store, std::span<const ESM::RefId> refs,
            std::shared_ptr<const MWWorld::EquipmentScriptLocals> locals, bool isInventory,
            size_t maxItems = PlainEquipmentValues::MaxItems)
        {
            EquipmentBindings bindings{ envelope, store, refs, std::move(locals), isInventory, maxItems };
            PlainEquipmentValues values;
            decodeEquipment(bytes, bindings, values);
            return values;
        }

        std::vector<char> joinSceneActorImages(std::span<const std::vector<char>> images)
        {
            if (images.empty()) return {};
            auto combined = images.back();
            for (size_t i = images.size() - 1; i-- > 0; )
            {
                const auto& head = images[i];
                std::vector<char> joined;
                joined.reserve(24 + head.size() + combined.size());
                putAreaWord(joined, SceneNeighborMagic);
                putAreaWord(joined, head.size());
                putAreaWord(joined, combined.size());
                joined.insert(joined.end(), head.begin(), head.end());
                joined.insert(joined.end(), combined.begin(), combined.end());
                combined = std::move(joined);
            }
            return combined;
        }

        void shiftCombatActorIndex(uint64_t& idx, uint64_t threshold, uint64_t delta) noexcept
        {
            if (idx >= threshold) idx += delta;
        }
    }

    bool InventoryService::admitCellNeighborhood(CellId center)
    {
        std::vector<CellId> wanted;
        wanted.push_back(center);
        if (const auto* ext = center.asExterior())
        {
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx)
                {
                    const int64_t gx = int64_t(ext->gridX()) + dx;
                    const int64_t gy = int64_t(ext->gridY()) + dy;
                    if (gx >= -32768 && gx <= 32767 && gy >= -32768 && gy <= 32767)
                        wanted.push_back(CellId::exterior(ext->worldspace(), int32_t(gx), int32_t(gy)));
                }
        }
        return admitCells(wanted);
    }

    bool InventoryService::admitCells(std::span<const CellId> requested)
    {
        if (!mBinding.mDiscoverCell || !mBinding.mRebuildSceneForCells
            || !mBinding.mNavigatingActor || !mCombat || !mLife)
            return false;

        std::vector<CellId> pending;
        std::set<CellId> seen;
        for (const auto& cell : requested)
        {
            if (mBinding.mEngineCells.contains(cell) || !seen.insert(cell).second)
                continue;
            pending.push_back(cell);
        }
        if (pending.empty())
            return false;

        // 1. Read-only discovery of all requested cells before any mutation.
        std::vector<InventoryServiceBinding::DiscoveredCell> discovered;
        discovered.reserve(pending.size());
        std::vector<std::optional<SavedCellState>> dormantStates(pending.size());
        for (size_t i = 0; i < pending.size(); ++i)
        {
            auto info = mBinding.mDiscoverCell(pending[i]);
            if (!info)
                throw std::invalid_argument("Requested dynamic cell does not exist in loaded content");
            if (const auto dormant = mDormantSavedCells.find(pending[i]); dormant != mDormantSavedCells.end())
            {
                auto saved = decodeSavedCellState(dormant->second);
                if (saved.wireCell != pending[i] || saved.engineCell != info->engineCell)
                    throw std::invalid_argument("Dormant saved cell identity differs from loaded content");
                dormantStates[i] = std::move(saved);
            }
            discovered.push_back(std::move(*info));
        }

        // 2. Check campaign capacity bounds before mutating anything.
        size_t totalNewContainers = 0;
        size_t totalNewLivingActors = 0;
        size_t totalNewDoors = 0;
        size_t totalNewTeleports = 0;
        for (const auto& cell : discovered)
        {
            totalNewContainers += cell.containers.size();
            totalNewLivingActors += cell.livingActorIndices.size();
            totalNewDoors += cell.doors.size();
            totalNewTeleports += cell.teleportDoors.size();
        }
        if (mBinding.mAreas.size() + discovered.size() > MaxEquipmentCells
            || mBinding.mContainers.size() + totalNewContainers > MaxEquipmentContainers
            || mCombat->npcPlacements.size() + totalNewLivingActors > MaximumCampaignActors
            || mBinding.mDoors.size() + totalNewDoors > 16384
            || (mBinding.mTeleportDoors && mBinding.mTeleportDoors->size() + totalNewTeleports > 65536))
        {
            maybeEvictColdCells(true);
            if (mBinding.mAreas.size() + discovered.size() > MaxEquipmentCells
                || mBinding.mContainers.size() + totalNewContainers > MaxEquipmentContainers
                || mCombat->npcPlacements.size() + totalNewLivingActors > MaximumCampaignActors
                || mBinding.mDoors.size() + totalNewDoors > 16384
                || (mBinding.mTeleportDoors && mBinding.mTeleportDoors->size() + totalNewTeleports > 65536))
                throw std::invalid_argument("Dynamic cell admission exceeds campaign capacity");
        }

        // 3. Stage EquipmentRuntime cell inventory admission (atomic on failure!).
        const auto refs = allStoreRefs(mRuntime.mStore, mBinding.mActors, mBinding.mContainers, mBinding.mAreas, discovered);
        std::vector<EquipmentRuntime::AdmittedCellInventory> runtimeBatch;
        runtimeBatch.reserve(discovered.size());
        const size_t baseAreaIdx = mBinding.mAreas.size();
        std::map<uint64_t, std::vector<char>> restoredActorImages;
        std::map<uint64_t, SavedNpcState> restoredNpcStates;
        std::map<uint64_t, SavedContainerState> restoredContainerStates;
        std::map<uint64_t, std::shared_ptr<const ESM::DoorState>> restoredDoorStates;

        for (size_t i = 0; i < discovered.size(); ++i)
        {
            const auto& cell = discovered[i];
            const auto* saved = dormantStates[i] ? &*dormantStates[i] : nullptr;

            std::map<uint64_t, const SavedContainerState*> savedContById;
            std::map<uint64_t, const SavedNpcState*> savedNpcById;
            std::map<uint64_t, const SavedDoorState*> savedDoorById;
            if (saved)
            {
                for (const auto& c : saved->containers) savedContById.emplace(c.placementId, &c);
                for (const auto& n : saved->npcs) savedNpcById.emplace(n.placementId, &n);
                for (const auto& d : saved->doors) savedDoorById.emplace(d.placementId, &d);
            }

            EquipmentRuntime::AdmittedCellInventory batchItem;
            batchItem.cellIndex = uint32_t(baseAreaIdx + i);
            batchItem.lootLevel = mBinding.mLootLevel;
            batchItem.lootSeed = mBinding.mLootSeed;
            batchItem.containers.reserve(cell.containers.size());
            batchItem.restoredContainers.resize(cell.containers.size());

            for (size_t c = 0; c < cell.containers.size(); ++c)
            {
                const auto& cont = cell.containers[c];
                batchItem.containers.push_back({ cont.mBase, cont.mPlacement, false });
                if (!saved) continue;
                const auto ownerRef = cont.mPlacement->mRefNum;
                const auto env = mRuntime.expectedEnvelope(ownerRef);
                const bool isActorRec = mRuntime.mStore.find(cont.mBase) == ESM::NPC::sRecordId
                    || mRuntime.mStore.find(cont.mBase) == ESM::Creature::sRecordId;
                if (const auto it = savedNpcById.find(cont.mId.value()); it != savedNpcById.end())
                {
                    if (!it->second->inventoryBytes.empty())
                        batchItem.restoredContainers[c] = decodePlainValues(it->second->inventoryBytes, env,
                            mRuntime.mStore, refs, mRuntime.mScriptLocals, true);
                    restoredNpcStates.emplace(cont.mId.value(), *it->second);
                    if (!it->second->actorSceneImage.empty())
                        restoredActorImages.emplace(cont.mId.value(), it->second->actorSceneImage);
                }
                else if (const auto it = savedContById.find(cont.mId.value()); it != savedContById.end())
                {
                    if (!it->second->inventoryBytes.empty())
                        batchItem.restoredContainers[c] = decodePlainValues(it->second->inventoryBytes, env,
                            mRuntime.mStore, refs, mRuntime.mScriptLocals, isActorRec);
                    restoredContainerStates.emplace(cont.mId.value(), *it->second);
                }
            }

            for (const auto& [pid, ref] : cell.world.mPlacements)
                batchItem.placedWorldItems.push_back(ref);
            if (saved && !saved->worldItemsBytes.empty())
            {
                const auto anchor = mRuntime.worldAnchorRefNum();
                const auto env = mRuntime.expectedEnvelope(anchor);
                batchItem.restoredWorldItems = decodePlainValues(saved->worldItemsBytes, env,
                    mRuntime.mStore, refs, nullptr, false, mRuntime.mWorldCapacity);
            }

            for (const auto& door : cell.doors)
            {
                if (const auto it = savedDoorById.find(door.mId); it != savedDoorById.end() && !it->second->doorBytes.empty())
                {
                    DoorBinding db(*mRuntime.mStore.get<ESM::Door>().find(door.mRef.mRefID), door.mRef);
                    db.preflight(it->second->doorBytes);
                    restoredDoorStates.emplace(door.mId, decodeDoor(it->second->doorBytes, db));
                }
            }
            runtimeBatch.push_back(std::move(batchItem));
        }

        // 4. Prepare scene addition and new actor combat/animation bindings BEFORE mutating mRuntime.
        std::vector<ESM::RefId> newEngineCells;
        std::vector<CellId> newWireCells;
        std::vector<std::pair<uint64_t, ESM::RefId>> newLivingActors;
        std::vector<std::pair<uint64_t, ESM::RefId>> newLivingBases;
        std::vector<uint64_t> newDoorIds;
        for (const auto& cell : discovered)
        {
            newEngineCells.push_back(cell.engineCell);
            newWireCells.push_back(cell.wireCell);
            for (size_t idx : cell.livingActorIndices)
            {
                const auto& actorBind = cell.containers[idx];
                newLivingActors.emplace_back(actorBind.mId.value(), cell.engineCell);
                newLivingBases.emplace_back(actorBind.mId.value(), actorBind.mBase);
            }
            for (const auto& door : cell.doors)
                newDoorIds.push_back(door.mId);
        }

        // Prepare new ordinary doors and validate them before mutating anything.
        std::vector<AreaDoor> stagedNewDoors;
        stagedNewDoors.reserve(totalNewDoors);
        std::vector<ActorSceneDoor> stagedActiveDoors = actorDoorFrames();
        for (const auto& cell : discovered)
        {
            for (const auto& door : cell.doors)
            {
                DoorBinding binding(*mRuntime.mStore.get<ESM::Door>().find(door.mRef.mRefID), door.mRef);
                auto stateIt = restoredDoorStates.find(door.mId);
                auto state = stateIt != restoredDoorStates.end()
                    ? stateIt->second : std::make_shared<const ESM::DoorState>(binding.door().initialState());
                stagedActiveDoors.push_back({ door.mId, state->mPosition.rot[2], state->mDoorState != 0, false });
                stagedNewDoors.push_back({ std::move(binding), std::move(state) });
            }
        }

        // Build extended PersonalScripts if callback installed.
        std::optional<InventoryServiceBinding::StoriesCellAddition> stagedStories;
        std::optional<PersonalScripts::State> stagedPersonalState;
        EquipmentBytes stagedPersonalImage;
        if (mBinding.mExtendPersonalScripts)
        {
            stagedStories = mBinding.mExtendPersonalScripts(discovered, mBinding.mPersonalScripts,
                mBinding.mQuestItemSources, mBinding.mScriptedActivations, mBinding.mScriptedActivators,
                mBinding.mPlayers);
            if (stagedStories && stagedStories->personalScripts)
            {
                std::map<std::pair<uint64_t, uint64_t>, size_t> oldIndex;
                if (mBinding.mPersonalScripts && mPersonalScriptState)
                {
                    const auto& oldDefs = mBinding.mPersonalScripts->definitions();
                    for (size_t i = 0; i < oldDefs.size(); ++i)
                        oldIndex.emplace(std::pair{ oldDefs[i].character, oldDefs[i].story }, i);
                }
                auto freshState = stagedStories->personalScripts->initial();
                const auto& newDefs = stagedStories->personalScripts->definitions();
                for (size_t i = 0; i < newDefs.size(); ++i)
                {
                    const auto key = std::pair{ newDefs[i].character, newDefs[i].story };
                    if (const auto it = oldIndex.find(key); it != oldIndex.end())
                        freshState[i] = (*mPersonalScriptState)[it->second];
                    else if (const auto dormIt = mDormantSavedStories.find(key); dormIt != mDormantSavedStories.end())
                        freshState[i] = stagedStories->personalScripts->restoreInstance(dormIt->second.instanceBytes, i);
                }
                stagedPersonalImage = stagedStories->personalScripts->encode(freshState);
                stagedPersonalState = std::move(freshState);
            }
        }

        // 5. Build staged ActorSceneWorld and rebuild scene BEFORE mutating mRuntime (strong exception safety).
        ActorSceneWorld stagedCollisionWorld = collisionWorld();
        for (size_t i = 0; i < discovered.size(); ++i)
        {
            const auto& cell = discovered[i];
            const auto& batchItem = runtimeBatch[i];
            for (const auto& [pid, ref] : cell.world.mPlacements)
                stagedCollisionWorld.placements.push_back(pid);
            if (batchItem.restoredWorldItems)
            {
                for (const auto& obj : batchItem.restoredWorldItems->mObjects)
                {
                    const auto id = worldId(obj.mRef.mRefNum, cell.world).value();
                    stagedCollisionWorld.objects.emplace_back(id, obj);
                    stagedCollisionWorld.cells.emplace(id, cell.engineCell);
                }
            }
            else
            {
                for (const auto& [pid, ref] : cell.world.mPlacements)
                {
                    ESM::ObjectState obj; obj.blank(); obj.mRef = ref; obj.mPosition = ref.mPos; obj.mHasCustomState = false;
                    stagedCollisionWorld.objects.emplace_back(pid, std::move(obj));
                    stagedCollisionWorld.cells.emplace(pid, cell.engineCell);
                }
            }
        }
        auto sceneUpdate = mBinding.mRebuildSceneForCells(newEngineCells, newWireCells,
            newLivingActors, newLivingBases, newDoorIds, mBinding.mDynamicActors,
            stagedCollisionWorld, stagedActiveDoors, restoredActorImages);

        // Commit EquipmentRuntime admission (atomic: throws on failure with zero mutation).
        const size_t insertContainerAt = mBinding.mStaticContainers;
        mRuntime.admitStaticCells(insertContainerAt, runtimeBatch, &mScriptManager);

        // Append newly admitted cell domains now that both scene and runtime succeeded.
        for (size_t i = 0; i < discovered.size(); ++i)
        {
            auto& cell = discovered[i];
            mBinding.mAreas.push_back(std::move(cell.world));
            mBinding.mEngineCells.emplace(cell.wireCell, cell.engineCell);
            mBinding.mCollisionCells.push_back(cell.wireCell);
            mActiveAreas.push_back(false);
            mActiveGeometry.push_back(false);
            mCellLastActiveTick.push_back(mActorTick);
        }

        // 6. Install containers, locks, doors, teleport doors, crime witnesses, and actor spawns.
        const size_t playersCount = playerCount();
        std::vector<InventoryContainerBinding> flatNewContainers;
        std::vector<ContainerLock> flatNewLocks;
        flatNewContainers.reserve(totalNewContainers);
        flatNewLocks.reserve(totalNewContainers);
        for (const auto& cell : discovered)
        {
            for (const auto& cont : cell.containers)
            {
                flatNewContainers.push_back(cont);
                if (const auto it = restoredContainerStates.find(cont.mId.value()); it != restoredContainerStates.end())
                    flatNewLocks.push_back({ it->second.lockLevel, it->second.lockRevision });
                else
                {
                    const auto* placed = cont.mPlacement ? &*cont.mPlacement : nullptr;
                    flatNewLocks.push_back({ uint16_t(placed ? placed->mLockLevel : 0), 1 });
                }
            }
            for (const auto& door : cell.doors) mBinding.mDoors.push_back(door);
            if (mBinding.mTeleportDoors)
                for (const auto& td : cell.teleportDoors) mBinding.mTeleportDoors->push_back(td);
            for (const auto& cw : cell.crimeWitnesses) mBinding.mCrimeWitnesses.push_back(cw);
            if (mBinding.mActorSelections)
                for (const auto& sp : cell.actorSpawns) mBinding.mActorSelections->push_back(sp);
        }
        if (mBinding.mActorSelections)
            std::ranges::sort(*mBinding.mActorSelections, {}, &ActorSpawnSelection::mPlacement);

        mBinding.mContainers.insert(mBinding.mContainers.begin() + insertContainerAt,
            flatNewContainers.begin(), flatNewContainers.end());
        mContainerLocks.insert(mContainerLocks.begin() + insertContainerAt,
            flatNewLocks.begin(), flatNewLocks.end());
        mBinding.mStaticContainers += flatNewContainers.size();

        for (auto& ad : stagedNewDoors) mAreaDoors.push_back(std::move(ad));

        // 7. Install newly admitted living NPCs into combat, lives, respawn baselines, hits, melee, casts.
        if (totalNewLivingActors > 0)
        {
            const size_t oldStaticNeighbors = mBinding.mStaticNeighbors;
            const size_t insertCombatAt = playersCount + 1 + oldStaticNeighbors;
            const size_t insertNeighborAt = oldStaticNeighbors;

            // Shift any existing dynamic-summon combat indices past the newly inserted static actors.
            const uint64_t shiftThreshold = insertCombatAt;
            const uint64_t shiftDelta = totalNewLivingActors;
            for (auto& ef : mTimedEffects)
            {
                shiftCombatActorIndex(ef.actor, shiftThreshold, shiftDelta);
                if (ef.beneficiary && ef.beneficiary - 1 >= shiftThreshold)
                    ef.beneficiary += shiftDelta;
            }
            for (auto& pw : mCombat->powers) shiftCombatActorIndex(pw.actor, shiftThreshold, shiftDelta);
            for (auto& cp : mCombat->passiveCorprus) shiftCombatActorIndex(cp.actor, shiftThreshold, shiftDelta);
            for (auto& pa : mCombat->passiveApplications) shiftCombatActorIndex(pa.actor, shiftThreshold, shiftDelta);
            for (auto& cd : mCombat->conditions) shiftCombatActorIndex(cd.actor, shiftThreshold, shiftDelta);

            // Compute baseline combat stats for each newly admitted living actor.
            std::vector<ESM::RefId> newBasesOnly;
            newBasesOnly.reserve(totalNewLivingActors);
            std::vector<uint64_t> newPlacementsOnly;
            newPlacementsOnly.reserve(totalNewLivingActors);
            for (const auto& [pid, base] : newLivingBases)
            {
                newPlacementsOnly.push_back(pid);
                newBasesOnly.push_back(base);
            }
            // initialCombat requires at least 1 player base + actors; use a single player placeholder + newBasesOnly.
            std::vector<ESM::RefId> tempBases;
            tempBases.reserve(1 + newBasesOnly.size());
            tempBases.push_back(!mBinding.mActors.empty() ? mBinding.mActors.front().mBase : mBinding.mDefaultPlayerActorBase);
            tempBases.insert(tempBases.end(), newBasesOnly.begin(), newBasesOnly.end());
            const auto tempCombat = initialCombat(tempBases, 1, mRuntime.mStore, mBinding.mLootSeed, true, newPlacementsOnly);

            std::vector<ActorCampaignCombat::Stats> newStats;
            std::vector<bool> newKnocked(totalNewLivingActors, false);
            std::vector<uint32_t> newKnockoutFrame(totalNewLivingActors, 0);
            std::vector<bool> newHitKnock(totalNewLivingActors, false);
            std::vector<uint32_t> newHitRec(totalNewLivingActors, 0);
            std::vector<uint64_t> newBodyAct(totalNewLivingActors, 0);
            std::vector<uint64_t> newHitGrp(totalNewLivingActors, 0);
            std::vector<ActorCampaignCombat::DeathBody> newDeathBody(totalNewLivingActors);
            std::vector<ActorCampaignCombat::NeighborAttack> newAttacks;
            std::vector<std::optional<ActorCampaignCast>> newCasts(totalNewLivingActors);
            std::vector<ActorCampaignLife> newLives;
            std::vector<PlainEquipmentValues> newRespawnInvs;
            newStats.reserve(totalNewLivingActors);
            newAttacks.reserve(totalNewLivingActors);
            newLives.reserve(totalNewLivingActors);
            newRespawnInvs.reserve(totalNewLivingActors);

            for (size_t k = 0; k < totalNewLivingActors; ++k)
            {
                const uint64_t pid = newPlacementsOnly[k];
                const size_t neighborIdxInScene = insertNeighborAt + k;
                const auto ownerIt = std::ranges::find_if(mBinding.mContainers,
                    [pid](const auto& c) { return c.mId.value() == pid; });
                const size_t ownerIdx = size_t(ownerIt - mBinding.mContainers.begin()) + playersCount;
                const auto restoredIt = restoredNpcStates.find(pid);

                auto stats = restoredIt != restoredNpcStates.end()
                    ? restoredIt->second.stats : tempCombat.actors[1 + k];
                newStats.push_back(stats);

                auto idle = sceneUpdate.newMelee[k](nullptr, "chop");
                ActorCampaignCombat::NeighborAttack attack{ idle.identity(), {}, idle.snapshot(), 0, 0, 0, 0, false };
                if (restoredIt != restoredNpcStates.end())
                {
                    newKnocked[k] = restoredIt->second.knockedDown;
                    newKnockoutFrame[k] = restoredIt->second.knockoutFrame;
                    newHitKnock[k] = restoredIt->second.hitKnockdown;
                    newHitRec[k] = restoredIt->second.hitRecoveryTicks;
                    newBodyAct[k] = restoredIt->second.bodyAction;
                    newHitGrp[k] = restoredIt->second.hitGroup;
                    newDeathBody[k] = restoredIt->second.deathBody;
                    newCasts[k] = restoredIt->second.cast;
                    if (restoredIt->second.attack) attack = *restoredIt->second.attack;
                }
                newAttacks.push_back(std::move(attack));

                if (restoredIt != restoredNpcStates.end())
                {
                    newLives.push_back(restoredIt->second.life);
                    if (!restoredIt->second.life.spawnInventory.empty())
                    {
                        const auto ownerRef = ownerIt->mPlacement->mRefNum;
                        newRespawnInvs.push_back(decodePlainValues(restoredIt->second.life.spawnInventory,
                            mRuntime.expectedEnvelope(ownerRef), mRuntime.mStore, refs, mRuntime.mScriptLocals, true));
                    }
                    else
                        newRespawnInvs.push_back(mRuntime.installedValues(ownerIdx));
                }
                else
                {
                    const auto inv = mRuntime.installedValues(ownerIdx);
                    newRespawnInvs.push_back(inv);
                    ActorCampaignLife life;
                    life.spawnStats = stats;
                    life.spawnActor = sceneUpdate.scene->neighborImage(neighborIdxInScene);
                    life.spawnInventory = encodePlainValues(inv, mRuntime.expectedEnvelope(inv.mActor),
                        mRuntime.mStore, mRuntime.mScriptLocals, true);
                    newLives.push_back(std::move(life));
                }

                // Restore per-NPC timed effects / corprus / passive apps / conditions mapped to new live combat index!
                if (restoredIt != restoredNpcStates.end())
                {
                    const uint64_t liveCombatIdx = insertCombatAt + k;
                    for (auto ef : restoredIt->second.timedEffects) { ef.actor = liveCombatIdx; mTimedEffects.push_back(std::move(ef)); }
                    for (auto cp : restoredIt->second.passiveCorprus) { cp.actor = liveCombatIdx; mCombat->passiveCorprus.push_back(cp); }
                    for (auto pa : restoredIt->second.passiveApplications) { pa.actor = liveCombatIdx; mCombat->passiveApplications.push_back(pa); }
                    for (auto cd : restoredIt->second.conditions) { cd.actor = liveCombatIdx; mCombat->conditions.push_back(cd); }
                }
            }

            std::vector<ActorAiState> newActorAi;
            newActorAi.reserve(totalNewLivingActors);
            for (size_t k = 0; k < totalNewLivingActors; ++k)
            {
                const size_t neighborIdxInScene = insertNeighborAt + k;
                if (const auto restoredIt = restoredNpcStates.find(newPlacementsOnly[k]);
                    restoredIt != restoredNpcStates.end() && restoredIt->second.ai.settingsInitialized)
                {
                    newActorAi.push_back(restoredIt->second.ai);
                }
                else
                {
                    ActorAiState aiState;
                    seedActorAiFromRecord(aiState, newPlacementsOnly[k], mRuntime.mStore,
                        newLivingBases[k].second,
                        sceneUpdate.scene->neighborAuthoredPackages(neighborIdxInScene));
                    newActorAi.push_back(std::move(aiState));
                }
            }
            mCombat->npcPlacements.insert(mCombat->npcPlacements.begin() + 1 + insertNeighborAt,
                newPlacementsOnly.begin(), newPlacementsOnly.end());
            if (mCombat->actorAi.size() < mCombat->npcPlacements.size() - newPlacementsOnly.size())
                mCombat->actorAi.resize(mCombat->npcPlacements.size() - newPlacementsOnly.size());
            mCombat->actorAi.insert(mCombat->actorAi.begin() + 1 + insertNeighborAt,
                std::make_move_iterator(newActorAi.begin()), std::make_move_iterator(newActorAi.end()));
            mCombat->actors.insert(mCombat->actors.begin() + insertCombatAt, newStats.begin(), newStats.end());
            mCombat->knockedDown.insert(mCombat->knockedDown.begin() + insertCombatAt, newKnocked.begin(), newKnocked.end());
            mCombat->knockoutFrame.insert(mCombat->knockoutFrame.begin() + insertCombatAt, newKnockoutFrame.begin(), newKnockoutFrame.end());
            mCombat->hitKnockdown.insert(mCombat->hitKnockdown.begin() + insertCombatAt, newHitKnock.begin(), newHitKnock.end());
            mCombat->hitRecoveryTicks.insert(mCombat->hitRecoveryTicks.begin() + insertCombatAt, newHitRec.begin(), newHitRec.end());
            mCombat->bodyAction.insert(mCombat->bodyAction.begin() + insertCombatAt, newBodyAct.begin(), newBodyAct.end());
            mCombat->hitGroup.insert(mCombat->hitGroup.begin() + insertCombatAt, newHitGrp.begin(), newHitGrp.end());
            mCombat->deathBodies.insert(mCombat->deathBodies.begin() + insertCombatAt, newDeathBody.begin(), newDeathBody.end());
            mCombat->neighborAttacks.insert(mCombat->neighborAttacks.begin() + insertNeighborAt,
                std::make_move_iterator(newAttacks.begin()), std::make_move_iterator(newAttacks.end()));
            mCombat->neighborCasts.insert(mCombat->neighborCasts.begin() + insertNeighborAt,
                newCasts.begin(), newCasts.end());
            mNeighborLives.insert(mNeighborLives.begin() + insertNeighborAt,
                std::make_move_iterator(newLives.begin()), std::make_move_iterator(newLives.end()));
            mNeighborRespawnInventory.insert(mNeighborRespawnInventory.begin() + insertNeighborAt,
                std::make_move_iterator(newRespawnInvs.begin()), std::make_move_iterator(newRespawnInvs.end()));

            mBinding.mBoundHits->insert(mBinding.mBoundHits->begin() + insertCombatAt,
                std::make_move_iterator(sceneUpdate.newHits.begin()), std::make_move_iterator(sceneUpdate.newHits.end()));
            mBinding.mNeighborMeleeSet.insert(mBinding.mNeighborMeleeSet.begin() + insertNeighborAt,
                std::make_move_iterator(sceneUpdate.newMelee.begin()), std::make_move_iterator(sceneUpdate.newMelee.end()));
            for (auto& [pid, cast] : sceneUpdate.newCasts)
                mBinding.mDynamicCasts.insert_or_assign(pid, std::move(cast));
            mBinding.mStaticNeighbors += totalNewLivingActors;
            mConstantReconciled.clear();
            mPassiveReconciled.clear();
        }

        // 8. Install updated PersonalScripts & stories.
        if (stagedStories)
        {
            for (const auto& q : stagedStories->newQuestItemSources)
                mBinding.mQuestItemSources.push_back(q);
            for (const auto& sa : stagedStories->newScriptedActivations)
                mBinding.mScriptedActivations.push_back(sa);
            for (const auto& sv : stagedStories->newScriptedActivators)
                mBinding.mScriptedActivators.push_back(sv);
            if (stagedStories->personalScripts && stagedPersonalState)
            {
                mBinding.mPersonalScripts = std::move(stagedStories->personalScripts);
                mPersonalScriptState = std::move(*stagedPersonalState);
                mPersonalScriptImage = std::move(stagedPersonalImage);
                for (const auto& def : mBinding.mPersonalScripts->definitions())
                    mDormantSavedStories.erase({ def.character, def.story });
            }
        }

        // 9. Install updated InteriorActorScene and erase hydrated dormant cells.
        sceneUpdate.scene->transferExteriorNavigatorsFrom(*mBinding.mNavigatingActor);
        mBinding.mNavigatingActor->installActorSet(*sceneUpdate.scene);
        if (!mBinding.mDynamicActors.bodies.empty())
            mBinding.mDynamicActors.collisionResources = DynamicActorSet::resources(*mBinding.mNavigatingActor);
        for (const auto& cell : discovered)
            mDormantSavedCells.erase(cell.wireCell);

        // 10. Re-encode committed images so subsequent transactions see consistent baselines.
        mRuntime.encodeSession({ mRuntime.installedPlayerValues(), mWorld.getPtrRegistryRevision() }, mCoreImage);
        mImage = sealInventory(mCoreImage);
        mLastSceneImage = mBinding.mNavigatingActor->image();
        mActorImage = encodeSparseWorld(mLastSceneImage, mActorTick, mActorVelocity, mMelee, mMeleeTarget,
            mMeleeContacted, *mCombat, *mLife, mNeighborLives, mProjectiles, mTimedEffects, mNpcCast,
            &mBinding.mDynamicActors, &mBinding, mSharedScriptImage,
            mPersonalScriptState ? &*mPersonalScriptState : nullptr, mLuaRuntimeImage);
        ++mActorImageGeneration;
        installActorPosition();
        return true;
    }

    void InventoryService::maybeEvictColdCells(bool urgent)
    {
        if (!mBinding.mRebuildSceneAfterEviction || !mBinding.mNavigatingActor
            || !mCombat || !mLife)
            return;
        const bool overSoftCells = mBinding.mAreas.size() > mEvictionSoftCellLimit;
        const bool overSoftContainers = mBinding.mStaticContainers > mEvictionSoftContainerLimit;
        const bool overSoftActors = mCombat->npcPlacements.size() > mEvictionSoftActorLimit;
        const bool overHardPressure = mBinding.mStaticContainers > (MaxEquipmentContainers * 3) / 4
            || mCombat->npcPlacements.size() > (MaximumCampaignActors * 3) / 4
            || mBinding.mDoors.size() > 12288;
        if (!urgent && !overSoftCells && !overSoftContainers && !overSoftActors && !overHardPressure)
            return;
        const size_t targetCells = urgent ? 1 : mEvictionTargetCellLimit;
        (void)evictColdCells(targetCells, urgent || overHardPressure);
    }

    size_t InventoryService::evictColdCells(size_t maxRetainedCells, bool ignoreCooldown)
    {
        if (!mBinding.mRebuildSceneAfterEviction || !mBinding.mNavigatingActor
            || !mCombat || !mLife || mBinding.mAreas.size() <= 1)
            return 0;
        const size_t areaCount = mBinding.mAreas.size();
        if (mCellLastActiveTick.size() < areaCount)
            mCellLastActiveTick.resize(areaCount, mActorTick);

        std::vector<bool> pinned(areaCount, false);
        pinned[0] = true; // Spawn cell / primary actor slot 0 is permanently pinned.
        const auto pinWireCell = [&](CellId cell) {
            for (size_t i = 0; i < areaCount; ++i)
                if (mBinding.mAreas[i].mCell == cell) { pinned[i] = true; return; }
        };
        const auto pinEngineCell = [&](ESM::RefId eng) {
            for (size_t i = 0; i < areaCount; ++i)
            {
                const auto it = mBinding.mEngineCells.find(mBinding.mAreas[i].mCell);
                if (it != mBinding.mEngineCells.end() && it->second == eng) { pinned[i] = true; return; }
            }
        };
        const auto pinPlacement = [&](uint64_t placementId) {
            if (!placementId) return;
            for (const auto& cont : mBinding.mContainers)
                if (cont.mId.value() == placementId) { pinWireCell(cont.mCell); return; }
        };

        for (size_t i = 0; i < areaCount; ++i)
        {
            const bool activeArea = i < mActiveAreas.size() && mActiveAreas[i];
            const bool activeGeom = i < mActiveGeometry.size() && mActiveGeometry[i];
            const bool pinWarmGeom = activeGeom && (!ignoreCooldown || mBinding.mAreas[i].mCell.asExterior());
            if (activeArea || pinWarmGeom || mBinding.mPinnedLuaCells.contains(mBinding.mAreas[i].mCell))
                pinned[i] = true;
        }
        for (const auto& frame : mPlayerFrames)
        {
            if (!frame.root) continue;
            const auto pCell = frame.root->cell();
            for (size_t i = 0; i < areaCount; ++i)
                if (mBinding.mAreas[i].mCell == pCell || sharesCellNeighborhood(pCell, mBinding.mAreas[i].mCell))
                    pinned[i] = true;
        }
        for (const auto& body : mBinding.mDynamicActors.bodies)
            pinEngineCell(body.collision.cell);
        {
            const auto snap0 = mBinding.mNavigatingActor->snapshot();
            pinWireCell(actorCell(snap0));
            const auto nbFrames = mBinding.mNavigatingActor->neighborSnapshots();
            for (const auto& nb : nbFrames)
            {
                if (DynamicActorOwnership::dynamic(nb.mActor))
                {
                    pinWireCell(actorCell(nb));
                    pinPlacement(nb.mActor);
                    continue;
                }
                const auto cur = actorCell(nb);
                for (size_t c = 0; c < mBinding.mStaticContainers; ++c)
                {
                    if (mBinding.mContainers[c].mId.value() == nb.mActor)
                    {
                        if (cur != mBinding.mContainers[c].mCell)
                        {
                            pinWireCell(cur);
                            pinWireCell(mBinding.mContainers[c].mCell);
                        }
                        break;
                    }
                }
            }
        }
        for (const auto& flight : mProjectiles)
        {
            if (flight.cell) pinWireCell(*flight.cell);
            if (flight.casterKind == 2) pinPlacement(flight.caster);
            if (flight.targetKind == 2) pinPlacement(flight.target);
        }
        for (const auto& arrow : mCombat->arrows)
            if (!arrow.terminal)
            {
                if (arrow.cell) pinWireCell(*arrow.cell);
                if (arrow.casterKind == 2) pinPlacement(arrow.caster);
                if (arrow.targetKind == 2) pinPlacement(arrow.target);
            }
        for (const auto& swing : mCombat->swings)
            if (swing && swing->pending() && swing->target) pinPlacement(swing->target);
        for (const auto& cast : mCombat->playerCasts)
            if (cast && cast->targetKind == 2 && cast->target) pinPlacement(cast->target);
        for (const auto& nbCast : mCombat->neighborCasts)
            if (nbCast)
            {
                pinPlacement(nbCast->actor);
                if (nbCast->targetKind == 2) pinPlacement(nbCast->target);
            }
        for (const auto& nbAtk : mCombat->neighborAttacks)
            if (nbAtk.target && nbAtk.targetKind == 2) pinPlacement(nbAtk.target);
        for (const auto& [ch, dlg] : mActiveDialogues)
            pinPlacement(dlg.speaker);
        pinPlacement(mMeleeTarget);
        pinPlacement(mCombat->fleeTarget);

        // Protect any PersonalScripts story with an active scoped encounter/party/wait/activity
        // AND any earlier story index so higher active encounters keep their exact (index + 2) scope.
        if (mBinding.mPersonalScripts && mPersonalScriptState)
        {
            const auto& defs = mBinding.mPersonalScripts->definitions();
            const auto& state = *mPersonalScriptState;
            size_t highestActiveScopeIdx = 0;
            bool hasActiveScope = false;
            for (size_t d = 0; d < defs.size() && d < state.size(); ++d)
            {
                const auto& inst = state[d];
                const bool activeEnc = inst.encounterLife != 0 || inst.party.partyId != 0
                    || inst.sourceWait.has_value() || inst.reservedLife != 0
                    || inst.activity.has_value() || inst.relocation.has_value();
                if (activeEnc)
                {
                    highestActiveScopeIdx = d;
                    hasActiveScope = true;
                }
            }
            for (size_t d = 0; d < defs.size(); ++d)
            {
                if (!defs[d].encounter || defs[d].stockDialogue) continue;
                if (!mBinding.mPrunePersonalScripts || (hasActiveScope && d <= highestActiveScopeIdx))
                    pinEngineCell(defs[d].encounter->cell);
            }
        }

        // Collect unpinned cold cells sorted oldest-active first (LRU).
        std::vector<std::pair<uint64_t, size_t>> candidates;
        candidates.reserve(areaCount);
        for (size_t i = 1; i < areaCount; ++i)
        {
            if (pinned[i]) continue;
            if (!ignoreCooldown && mActorTick < mCellLastActiveTick[i] + mEvictionCooldownTicks)
                continue;
            candidates.emplace_back(mCellLastActiveTick[i], i);
        }
        if (candidates.empty()) return 0;
        std::ranges::sort(candidates);

        // Pre-count per-cell containers and living actors to stop cleanly once below soft watermarks.
        std::vector<size_t> cellContCounts(areaCount, 0);
        std::vector<size_t> cellNpcCounts(areaCount, 0);
        std::map<CellId, size_t> cellToIdx;
        for (size_t i = 0; i < areaCount; ++i) cellToIdx.emplace(mBinding.mAreas[i].mCell, i);
        std::set<uint64_t> livingSet(mCombat->npcPlacements.begin(), mCombat->npcPlacements.end());
        for (size_t c = 0; c < mBinding.mStaticContainers; ++c)
        {
            if (const auto it = cellToIdx.find(mBinding.mContainers[c].mCell); it != cellToIdx.end())
            {
                ++cellContCounts[it->second];
                if (livingSet.contains(mBinding.mContainers[c].mId.value()))
                    ++cellNpcCounts[it->second];
            }
        }

        size_t remCells = areaCount;
        size_t remConts = mBinding.mStaticContainers;
        size_t remActors = mCombat->npcPlacements.size();
        const size_t targetConts = (mEvictionSoftContainerLimit * 3) / 4;
        const size_t targetActors = (mEvictionSoftActorLimit * 3) / 4;

        std::vector<size_t> victims;
        victims.reserve(candidates.size());
        for (const auto& [touched, idx] : candidates)
        {
            if (maxRetainedCells > 0 && remCells <= maxRetainedCells
                && remConts <= targetConts && remActors <= targetActors)
                break;
            victims.push_back(idx);
            --remCells;
            remConts -= cellContCounts[idx];
            remActors -= cellNpcCounts[idx];
        }
        if (victims.empty()) return 0;
        return evictSelectedCells(victims);
    }

    size_t InventoryService::evictSelectedCells(std::span<const size_t> victimAreaIndices)
    {
        if (victimAreaIndices.empty()) return 0;
        const size_t oldAreaCount = mBinding.mAreas.size();
        const size_t playersCount = playerCount();

        std::vector<uint8_t> evictAreaMask(oldAreaCount, 0);
        std::vector<CellId> evictedWireCells;
        std::vector<ESM::RefId> evictedEngineCells;
        std::set<CellId> evictWireSet;
        std::set<ESM::RefId> evictEngineSet;
        for (size_t idx : victimAreaIndices)
        {
            if (idx == 0 || idx >= oldAreaCount || evictAreaMask[idx])
                throw std::invalid_argument("Invalid cold-cell victim index");
            evictAreaMask[idx] = 1;
            const auto wire = mBinding.mAreas[idx].mCell;
            const auto eng = mBinding.mEngineCells.at(wire);
            evictedWireCells.push_back(wire);
            evictedEngineCells.push_back(eng);
            evictWireSet.insert(wire);
            evictEngineSet.insert(eng);
        }

        std::vector<uint32_t> areaRemap(oldAreaCount, UINT32_MAX);
        uint32_t newAreaCount = 0;
        for (size_t i = 0; i < oldAreaCount; ++i)
            if (!evictAreaMask[i]) areaRemap[i] = newAreaCount++;

        std::set<uint64_t> evictedSpawnIds;
        for (size_t idx : victimAreaIndices)
            for (const auto& sp : mBinding.mAreas[idx].mActorSpawns)
                evictedSpawnIds.insert(sp.placement);

        // Identify evicted static containers and map surviving container indices.
        const size_t oldStaticContainers = mBinding.mStaticContainers;
        std::vector<uint8_t> evictStaticContainerMask(oldStaticContainers, 0);
        std::vector<size_t> staticContRemap(oldStaticContainers, SIZE_MAX);
        std::set<uint64_t> evictPlacementSet;
        size_t newStaticContainers = 0;
        for (size_t c = 0; c < oldStaticContainers; ++c)
        {
            if (evictWireSet.contains(mBinding.mContainers[c].mCell))
            {
                evictStaticContainerMask[c] = 1;
                evictPlacementSet.insert(mBinding.mContainers[c].mId.value());
            }
            else
                staticContRemap[c] = newStaticContainers++;
        }

        // Identify evicted static living NPCs (never primary slot 0, never dynamic summons).
        const size_t oldNpcCount = mCombat->npcPlacements.size();
        const size_t oldStaticNeighbors = mBinding.mStaticNeighbors;
        const size_t oldCombatCount = mCombat->actors.size();
        std::vector<uint8_t> evictNpcMask(oldNpcCount, 0);
        std::vector<uint64_t> evictedLivingActors;
        for (size_t k = 1; k <= oldStaticNeighbors && k < oldNpcCount; ++k)
        {
            const uint64_t pid = mCombat->npcPlacements[k];
            if (evictPlacementSet.contains(pid))
            {
                evictNpcMask[k] = 1;
                evictedLivingActors.push_back(pid);
            }
        }
        std::vector<size_t> combatRemap(oldCombatCount, SIZE_MAX);
        for (size_t i = 0; i <= playersCount; ++i) combatRemap[i] = i;
        size_t nextCombatSlot = playersCount + 1;
        for (size_t k = 1; k < oldNpcCount; ++k)
            if (!evictNpcMask[k]) combatRemap[playersCount + k] = nextCombatSlot++;

        // Identify evicted ordinary doors.
        std::vector<uint8_t> evictDoorMask(mBinding.mDoors.size(), 0);
        std::vector<uint64_t> evictedDoorIds;
        std::set<uint64_t> evictDoorIdSet;
        for (size_t d = 0; d < mBinding.mDoors.size(); ++d)
        {
            if (evictWireSet.contains(mBinding.mDoors[d].mCell))
            {
                evictDoorMask[d] = 1;
                evictedDoorIds.push_back(mBinding.mDoors[d].mId);
                evictDoorIdSet.insert(mBinding.mDoors[d].mId);
            }
        }

        // 1. Snapshot all evicted cells into dormant SavedCellState blobs BEFORE any mutation!
        const auto actorSceneImages = splitSceneActorImages(mBinding.mNavigatingActor->image(), mCombat->npcPlacements);
        std::map<CellId, std::vector<char>> stagedDormantCells;
        for (size_t idx : victimAreaIndices)
        {
            const auto saved = captureAdmittedCell(idx, *mCombat, *mLife, mNeighborLives, mTimedEffects, actorSceneImages);
            stagedDormantCells.emplace(saved.wireCell, encodeSavedCellState(saved));
        }

        // Preserve any StockDialogueStory speaker bases from evicted containers so restart/revisit never loses them.
        std::set<ESM::RefId> stagedStockSpeakers = mStockDialogueSpeakers;
        if (mBinding.mPersonalScripts && mPersonalScriptState)
        {
            const auto& defs = mBinding.mPersonalScripts->definitions();
            const auto& state = *mPersonalScriptState;
            const auto addSpeaker = [&](uint64_t refId) {
                if (!refId || !evictPlacementSet.contains(refId)) return;
                for (size_t c = 0; c < oldStaticContainers; ++c)
                    if (mBinding.mContainers[c].mId.value() == refId)
                    { stagedStockSpeakers.insert(mBinding.mContainers[c].mBase); return; }
            };
            for (size_t i = 0; i < defs.size() && i < state.size(); ++i)
            {
                if (!defs[i].stockDialogue) continue;
                for (const auto& npc : state[i].npcs)
                    if (!npc.record.empty()) stagedStockSpeakers.insert(npc.record);
                for (uint64_t sp : state[i].talkedSpeakers) addSpeaker(sp);
                addSpeaker(state[i].dialogueRequest.speaker);
                addSpeaker(state[i].last.sourceReference);
            }
        }

        // 2. Stage PersonalScripts pruning for any non-stock stories owned by evicted cells.
        bool pruneStories = false;
        std::shared_ptr<const PersonalScripts> stagedPrunedScripts;
        PersonalScripts::State stagedPrunedState;
        EquipmentBytes stagedPrunedImage;
        std::map<std::pair<uint64_t, uint64_t>, SavedPersonalStory> stagedDormantStories;
        if (mBinding.mPersonalScripts && mPersonalScriptState && mBinding.mPrunePersonalScripts)
        {
            const auto& defs = mBinding.mPersonalScripts->definitions();
            const auto& state = *mPersonalScriptState;
            std::vector<PersonalScripts::Definition> survivingDefs;
            survivingDefs.reserve(defs.size());
            stagedPrunedState.reserve(state.size());
            for (size_t i = 0; i < defs.size() && i < state.size(); ++i)
            {
                if (defs[i].encounter && !defs[i].stockDialogue && evictEngineSet.contains(defs[i].encounter->cell))
                {
                    pruneStories = true;
                    SavedPersonalStory dormant;
                    dormant.character = defs[i].character;
                    dormant.story = defs[i].story;
                    for (size_t idx : victimAreaIndices)
                        if (mBinding.mEngineCells.at(mBinding.mAreas[idx].mCell) == defs[i].encounter->cell)
                        { dormant.sourceCell = mBinding.mAreas[idx].mCell; break; }
                    dormant.instanceBytes = mBinding.mPersonalScripts->encodeInstance(state[i], i);
                    stagedDormantStories.insert_or_assign({ defs[i].character, defs[i].story }, std::move(dormant));
                }
                else
                {
                    survivingDefs.push_back(defs[i]);
                    stagedPrunedState.push_back(state[i]);
                }
            }
            if (pruneStories)
            {
                stagedPrunedScripts = mBinding.mPrunePersonalScripts(std::move(survivingDefs));
                if (stagedPrunedScripts)
                    stagedPrunedImage = stagedPrunedScripts->encode(stagedPrunedState);
            }
        }

        // 3. Build staged surviving ActorSceneWorld and ActorSceneDoors BEFORE mutating mRuntime!
        ActorSceneWorld stagedWorld;
        {
            const auto fullWorld = collisionWorld();
            std::set<uint64_t> evictedPlacementIds;
            for (size_t idx : victimAreaIndices)
                for (const auto& [pid, ref] : mBinding.mAreas[idx].mPlacements)
                    evictedPlacementIds.insert(pid);
            for (uint64_t pid : fullWorld.placements)
                if (!evictedPlacementIds.contains(pid)) stagedWorld.placements.push_back(pid);
            for (const auto& [id, obj] : fullWorld.objects)
            {
                const auto cellIt = fullWorld.cells.find(id);
                if (cellIt != fullWorld.cells.end() && evictEngineSet.contains(cellIt->second)) continue;
                stagedWorld.objects.emplace_back(id, obj);
                if (cellIt != fullWorld.cells.end()) stagedWorld.cells.emplace(id, cellIt->second);
            }
        }
        std::vector<ActorSceneDoor> stagedActiveDoors;
        for (const auto& d : actorDoorFrames())
            if (!evictDoorIdSet.contains(d.mId)) stagedActiveDoors.push_back(d);

        // 4. Rebuild scene BEFORE mutating EquipmentRuntime (strong exception safety).
        auto freshScene = mBinding.mRebuildSceneAfterEviction(evictedWireCells, evictedEngineCells,
            evictedLivingActors, evictedDoorIds, mBinding.mDynamicActors, stagedWorld, stagedActiveDoors);

        // 5. Atomically evict containers and world items from EquipmentRuntime.
        mRuntime.evictStaticCells(areaRemap, newAreaCount, evictStaticContainerMask);

        // 6. Non-throwing installation of compacted InventoryService state!
        freshScene->transferExteriorNavigatorsFrom(*mBinding.mNavigatingActor);
        mBinding.mNavigatingActor->installActorSet(*freshScene);
        if (!mBinding.mDynamicActors.bodies.empty())
            mBinding.mDynamicActors.collisionResources = DynamicActorSet::resources(*mBinding.mNavigatingActor);

        // Compact areas, activity flags, LRU timestamps, warm interior indices, and cell maps.
        {
            std::vector<InventoryServiceBinding::WorldItems> newAreas;
            std::vector<bool> newActiveAreas, newActiveGeom;
            std::vector<uint64_t> newLastActive;
            newAreas.reserve(newAreaCount);
            newActiveAreas.reserve(newAreaCount);
            newActiveGeom.reserve(newAreaCount);
            newLastActive.reserve(newAreaCount);
            for (size_t i = 0; i < oldAreaCount; ++i)
            {
                if (evictAreaMask[i])
                {
                    mBinding.mEngineCells.erase(mBinding.mAreas[i].mCell);
                    continue;
                }
                newAreas.push_back(std::move(mBinding.mAreas[i]));
                newActiveAreas.push_back(i < mActiveAreas.size() ? mActiveAreas[i] : false);
                newActiveGeom.push_back(i < mActiveGeometry.size() ? mActiveGeometry[i] : false);
                newLastActive.push_back(i < mCellLastActiveTick.size() ? mCellLastActiveTick[i] : mActorTick);
            }
            mBinding.mAreas.swap(newAreas);
            mActiveAreas.swap(newActiveAreas);
            mActiveGeometry.swap(newActiveGeom);
            mCellLastActiveTick.swap(newLastActive);
            std::erase_if(mBinding.mCollisionCells, [&](CellId c) { return evictWireSet.contains(c); });
            std::vector<size_t> newWarm;
            for (size_t oldIdx : mWarmInteriors)
                if (oldIdx < oldAreaCount && areaRemap[oldIdx] != UINT32_MAX)
                    newWarm.push_back(areaRemap[oldIdx]);
            mWarmInteriors.swap(newWarm);
        }

        // Compact containers & locks (preserving dynamic summons at tail) and remap mCombatNpcOwner.
        {
            const size_t oldPrimaryStaticIdx = mCombatNpcOwner - playersCount;
            if (oldPrimaryStaticIdx < staticContRemap.size() && staticContRemap[oldPrimaryStaticIdx] != SIZE_MAX)
                mCombatNpcOwner = playersCount + staticContRemap[oldPrimaryStaticIdx];

            std::vector<InventoryContainerBinding> newContainers;
            std::vector<ContainerLock> newLocks;
            newContainers.reserve(newStaticContainers + (mBinding.mContainers.size() - oldStaticContainers));
            newLocks.reserve(newContainers.capacity());
            for (size_t c = 0; c < oldStaticContainers; ++c)
            {
                if (evictStaticContainerMask[c]) continue;
                newContainers.push_back(std::move(mBinding.mContainers[c]));
                if (c < mContainerLocks.size()) newLocks.push_back(mContainerLocks[c]);
            }
            for (size_t c = oldStaticContainers; c < mBinding.mContainers.size(); ++c)
            {
                newContainers.push_back(std::move(mBinding.mContainers[c]));
                if (c < mContainerLocks.size()) newLocks.push_back(mContainerLocks[c]);
            }
            mBinding.mContainers.swap(newContainers);
            mContainerLocks.swap(newLocks);
            mBinding.mStaticContainers = newStaticContainers;
        }

        // Compact ordinary doors, teleport doors, crime witnesses, actor spawns, and quest bindings.
        {
            std::vector<InventoryServiceBinding::OrdinaryDoorPlacement> newDoors;
            std::vector<AreaDoor> newAreaDoors;
            newDoors.reserve(mBinding.mDoors.size() - evictedDoorIds.size());
            newAreaDoors.reserve(mAreaDoors.size() - evictedDoorIds.size());
            for (size_t d = 0; d < mBinding.mDoors.size(); ++d)
            {
                if (evictDoorMask[d]) continue;
                newDoors.push_back(std::move(mBinding.mDoors[d]));
                if (d < mAreaDoors.size()) newAreaDoors.push_back(std::move(mAreaDoors[d]));
            }
            mBinding.mDoors.swap(newDoors);
            mAreaDoors.swap(newAreaDoors);

            if (mBinding.mTeleportDoors)
                std::erase_if(*mBinding.mTeleportDoors, [&](const auto& td) { return evictWireSet.contains(td.mCell); });
            std::erase_if(mBinding.mCrimeWitnesses, [&](const auto& cw) { return evictWireSet.contains(cw.cell); });
            if (mCombat)
                for (auto& social : mCombat->players)
                    std::erase_if(social.engagements, [&](const auto& e) { return evictPlacementSet.contains(e.witness); });
            if (mBinding.mActorSelections)
                std::erase_if(*mBinding.mActorSelections, [&](const auto& sp) { return evictedSpawnIds.contains(sp.mPlacement); });
            std::erase_if(mBinding.mQuestItemSources, [&](const auto& q) { return evictPlacementSet.contains(q.container); });
            std::erase_if(mBinding.mScriptedActivations, [&](const auto& sa) { return evictWireSet.contains(sa.mCell); });
            std::erase_if(mBinding.mScriptedActivators, [&](const auto& sv) { return evictWireSet.contains(sv.mCell); });
        }

        // Compact combat, lives, respawn inventories, animations, and remap actor-indexed effects/conditions!
        if (!evictedLivingActors.empty())
        {
            const auto compactByCombat = [&](auto& vec) {
                std::remove_reference_t<decltype(vec)> out;
                out.reserve(vec.size() - evictedLivingActors.size());
                for (size_t i = 0; i < vec.size(); ++i)
                    if (i < combatRemap.size() && combatRemap[i] != SIZE_MAX)
                        out.push_back(std::move(vec[i]));
                vec.swap(out);
            };
            const auto compactByNeighbor = [&](auto& vec) {
                std::remove_reference_t<decltype(vec)> out;
                out.reserve(vec.size() - evictedLivingActors.size());
                for (size_t n = 0; n < vec.size(); ++n)
                    if (n + 1 < evictNpcMask.size() && !evictNpcMask[n + 1])
                        out.push_back(std::move(vec[n]));
                vec.swap(out);
            };

            {
                std::vector<uint64_t> newPlacements;
                std::vector<ActorAiState> newActorAi;
                newPlacements.reserve(oldNpcCount - evictedLivingActors.size());
                newActorAi.reserve(oldNpcCount - evictedLivingActors.size());
                for (size_t k = 0; k < oldNpcCount; ++k)
                    if (!evictNpcMask[k])
                    {
                        newPlacements.push_back(mCombat->npcPlacements[k]);
                        if (k < mCombat->actorAi.size())
                            newActorAi.push_back(std::move(mCombat->actorAi[k]));
                        else
                            newActorAi.emplace_back();
                    }
                mCombat->npcPlacements.swap(newPlacements);
                mCombat->actorAi.swap(newActorAi);
            }
            compactByCombat(mCombat->actors);
            compactByCombat(mCombat->knockedDown);
            compactByCombat(mCombat->knockoutFrame);
            compactByCombat(mCombat->hitKnockdown);
            compactByCombat(mCombat->hitRecoveryTicks);
            compactByCombat(mCombat->bodyAction);
            compactByCombat(mCombat->hitGroup);
            compactByCombat(mCombat->deathBodies);
            compactByCombat(*mBinding.mBoundHits);

            compactByNeighbor(mCombat->neighborAttacks);
            compactByNeighbor(mCombat->neighborCasts);
            compactByNeighbor(mNeighborLives);
            compactByNeighbor(mNeighborRespawnInventory);
            compactByNeighbor(mBinding.mNeighborMeleeSet);

            for (uint64_t pid : evictedLivingActors)
                mBinding.mDynamicCasts.erase(pid);
            mBinding.mStaticNeighbors -= evictedLivingActors.size();

            const auto remapActorVec = [&](auto& vec) {
                std::erase_if(vec, [&](auto& entry) {
                    if (entry.actor >= combatRemap.size() || combatRemap[entry.actor] == SIZE_MAX) return true;
                    entry.actor = combatRemap[entry.actor];
                    return false;
                });
            };
            remapActorVec(mTimedEffects);
            for (auto& ef : mTimedEffects)
                if (ef.beneficiary)
                {
                    const size_t oldIdx = size_t(ef.beneficiary - 1);
                    ef.beneficiary = (oldIdx < combatRemap.size() && combatRemap[oldIdx] != SIZE_MAX)
                        ? combatRemap[oldIdx] + 1 : 0;
                }
            remapActorVec(mCombat->powers);
            remapActorVec(mCombat->passiveCorprus);
            remapActorVec(mCombat->passiveApplications);
            remapActorVec(mCombat->conditions);
            mConstantReconciled.clear();
            mPassiveReconciled.clear();
        }

        // Install pruned personal scripts and store dormant blobs & stock speakers.
        if (pruneStories)
        {
            mBinding.mPersonalScripts = std::move(stagedPrunedScripts);
            if (mBinding.mPersonalScripts)
            {
                mPersonalScriptState = std::move(stagedPrunedState);
                mPersonalScriptImage = std::move(stagedPrunedImage);
            }
            else
            {
                mPersonalScriptState.reset();
                mPersonalScriptImage.clear();
            }
            for (auto& [k, v] : stagedDormantStories)
                mDormantSavedStories.insert_or_assign(k, std::move(v));
        }
        for (auto& [cid, blob] : stagedDormantCells)
            mDormantSavedCells.insert_or_assign(cid, std::move(blob));
        mStockDialogueSpeakers = std::move(stagedStockSpeakers);

        // Re-encode committed images so subsequent transactions and saves match the compacted domain.
        mRuntime.encodeSession({ mRuntime.installedPlayerValues(), mWorld.getPtrRegistryRevision() }, mCoreImage);
        mImage = sealInventory(mCoreImage);
        mLastSceneImage = mBinding.mNavigatingActor->image();
        mActorImage = encodeSparseWorld(mLastSceneImage, mActorTick, mActorVelocity, mMelee, mMeleeTarget,
            mMeleeContacted, *mCombat, *mLife, mNeighborLives, mProjectiles, mTimedEffects, mNpcCast,
            &mBinding.mDynamicActors, &mBinding, mSharedScriptImage,
            mPersonalScriptState ? &*mPersonalScriptState : nullptr, mLuaRuntimeImage);
        ++mActorImageGeneration;
        installActorPosition();
        return victimAreaIndices.size();
    }

    std::vector<SavedPersonalStory> InventoryService::collectPersonalStories(const PersonalScripts::State* state) const
    {
        std::vector<SavedPersonalStory> out;
        std::set<std::pair<uint64_t, uint64_t>> emitted;
        const auto* liveState = state ? state : (mPersonalScriptState ? &*mPersonalScriptState : nullptr);
        if (mBinding.mPersonalScripts && liveState)
        {
            const auto& defs = mBinding.mPersonalScripts->definitions();
            out.reserve(defs.size() + mDormantSavedStories.size());
            for (size_t i = 0; i < defs.size() && i < liveState->size(); ++i)
            {
                const auto& def = defs[i];
                SavedPersonalStory entry;
                entry.character = def.character;
                entry.story = def.story;
                if (def.encounter)
                {
                    for (const auto& [wire, eng] : mBinding.mEngineCells)
                        if (eng == def.encounter->cell) { entry.sourceCell = wire; break; }
                }
                if (def.stockDialogue)
                {
                    std::set<ESM::RefId> bases = mStockDialogueSpeakers;
                    const auto addPlacementBase = [&](uint64_t refId) {
                        if (!refId) return;
                        for (const auto& cont : mBinding.mContainers)
                            if (cont.mId.value() == refId) { bases.insert(cont.mBase); return; }
                    };
                    for (const auto& npc : (*liveState)[i].npcs)
                        if (!npc.record.empty()) bases.insert(npc.record);
                    for (uint64_t sp : (*liveState)[i].talkedSpeakers)
                        addPlacementBase(sp);
                    addPlacementBase((*liveState)[i].dialogueRequest.speaker);
                    addPlacementBase((*liveState)[i].last.sourceReference);
                    entry.speakerBases.assign(bases.begin(), bases.end());
                    if (entry.speakerBases.size() > 256) entry.speakerBases.resize(256);
                }
                entry.instanceBytes = mBinding.mPersonalScripts->encodeInstance((*liveState)[i], i);
                emitted.emplace(def.character, def.story);
                out.push_back(std::move(entry));
            }
        }
        for (const auto& [k, v] : mDormantSavedStories)
            if (!emitted.contains(k))
                out.push_back(v);
        return out;
    }

    SavedCellState InventoryService::captureAdmittedCell(size_t areaIdx, const ActorCampaignCombat& combat,
        const ActorCampaignLife& primaryLife, std::span<const ActorCampaignLife> neighborLives,
        std::span<const ActorCampaignTimedEffect> timedEffects,
        const std::map<uint64_t, std::vector<char>>& actorSceneImages,
        const EquipmentSessionValues* stagedEquip,
        std::span<const std::shared_ptr<const ESM::DoorState>> stagedDoors,
        std::span<const ContainerLock> stagedLocks) const
    {
        const size_t playersCount = playerCount();
        const auto& area = mBinding.mAreas.at(areaIdx);
        SavedCellState saved;
        saved.wireCell = area.mCell;
        saved.engineCell = mBinding.mEngineCells.at(area.mCell);

        for (const auto& sp : area.mActorSpawns)
            saved.actorSpawns.push_back({ sp.placement, sp.record });

        // Index combat NPCs by placementId.
        std::map<uint64_t, size_t> npcCombatSlot;
        for (size_t k = 0; k < combat.npcPlacements.size(); ++k)
            npcCombatSlot.emplace(combat.npcPlacements[k], k);

        // Capture containers & living NPCs in this cell.
        for (size_t c = 0; c < mBinding.mStaticContainers; ++c)
        {
            const auto& cont = mBinding.mContainers[c];
            if (cont.mCell != area.mCell) continue;
            const auto invValues = stagedEquip ? stagedEquip->mContainers.at(c) : mRuntime.installedValues(playersCount + c);
            const auto env = mRuntime.expectedEnvelope(invValues.mActor);
            const auto npcIt = npcCombatSlot.find(cont.mId.value());
            if (npcIt != npcCombatSlot.end())
            {
                const size_t npcIdx = npcIt->second;
                const size_t combatIdx = playersCount + npcIdx;
                SavedNpcState n;
                n.placementId = cont.mId.value();
                n.baseRecord = cont.mBase;
                n.inventoryBytes = encodePlainValues(invValues, env, mRuntime.mStore, mRuntime.mScriptLocals, true);
                n.stats = combat.actors.at(combatIdx);
                n.life = npcIdx == 0 ? primaryLife : neighborLives[npcIdx - 1];
                if (const auto imgIt = actorSceneImages.find(n.placementId); imgIt != actorSceneImages.end())
                    n.actorSceneImage = imgIt->second;
                n.knockedDown = combat.knockedDown.at(combatIdx);
                n.knockoutFrame = combat.knockoutFrame.at(combatIdx);
                n.hitKnockdown = combat.hitKnockdown.at(combatIdx);
                n.hitRecoveryTicks = combat.hitRecoveryTicks.at(combatIdx);
                n.bodyAction = combat.bodyAction.at(combatIdx);
                n.hitGroup = combat.hitGroup.at(combatIdx);
                n.deathBody = combat.deathBodies.at(combatIdx);
                if (npcIdx > 0)
                {
                    if (npcIdx - 1 < combat.neighborCasts.size()) n.cast = combat.neighborCasts[npcIdx - 1];
                    if (npcIdx - 1 < combat.neighborAttacks.size()) n.attack = combat.neighborAttacks[npcIdx - 1];
                }
                for (const auto& ef : timedEffects)
                    if (ef.actor == combatIdx) { auto copy = ef; copy.actor = 0; n.timedEffects.push_back(std::move(copy)); }
                for (const auto& cp : combat.passiveCorprus)
                    if (cp.actor == combatIdx) { auto copy = cp; copy.actor = 0; n.passiveCorprus.push_back(copy); }
                for (const auto& pa : combat.passiveApplications)
                    if (pa.actor == combatIdx) { auto copy = pa; copy.actor = 0; n.passiveApplications.push_back(copy); }
                for (const auto& cd : combat.conditions)
                    if (cd.actor == combatIdx) { auto copy = cd; copy.actor = 0; n.conditions.push_back(copy); }
                if (npcIdx < combat.actorAi.size())
                    n.ai = combat.actorAi[npcIdx];
                saved.npcs.push_back(std::move(n));
            }
            else
            {
                const bool isInv = mRuntime.inventoryStorage(playersCount + c) != nullptr;
                const auto lock = c < stagedLocks.size() ? stagedLocks[c] : mContainerLocks.at(c);
                SavedContainerState cs;
                cs.placementId = cont.mId.value();
                cs.baseRecord = cont.mBase;
                cs.lockLevel = lock.level;
                cs.lockRevision = lock.revision;
                cs.inventoryBytes = encodePlainValues(invValues, env, mRuntime.mStore, mRuntime.mScriptLocals, isInv);
                saved.containers.push_back(std::move(cs));
            }
        }

        // Capture active ground world items belonging to this cell.
        PlainEquipmentValues cellItems;
        const auto& allWorld = (stagedEquip && stagedEquip->mWorldItems) ? *stagedEquip->mWorldItems : mRuntime.worldValues();
        const auto& allCells = (stagedEquip && stagedEquip->mWorldCells) ? *stagedEquip->mWorldCells : *mRuntime.mWorldCells;
        cellItems.mActor = allWorld.mActor;
        cellItems.mLastGenerated = allWorld.mLastGenerated;
        for (const auto& obj : allWorld.mObjects)
        {
            const auto it = allCells.find(obj.mRef.mRefNum);
            if (it != allCells.end() && it->second == areaIdx)
                cellItems.mObjects.push_back(obj);
        }
        saved.worldItemsBytes = encodePlainValues(cellItems, mRuntime.expectedEnvelope(cellItems.mActor),
            mRuntime.mStore, nullptr, false, mRuntime.mWorldCapacity);

        // Capture ordinary doors belonging to this cell.
        for (size_t d = 0; d < mBinding.mDoors.size(); ++d)
        {
            if (mBinding.mDoors[d].mCell != area.mCell) continue;
            EquipmentBytes doorEncoded;
            const auto& dState = d < stagedDoors.size() ? *stagedDoors[d] : *mAreaDoors[d].state;
            encodeDoor(dState, mAreaDoors[d].binding, doorEncoded);
            saved.doors.push_back({ mBinding.mDoors[d].mId, std::move(doorEncoded) });
        }
        return saved;
    }

    EquipmentBytes InventoryService::encodeSparseWorld(std::span<const char> actorImage, uint64_t tick,
        const std::array<float, 3>& velocity, const std::optional<MeleeAnimation>& melee,
        uint64_t target, bool contact, const ActorCampaignCombat& combat,
        const ActorCampaignLife& primaryLife, std::span<const ActorCampaignLife> neighborLives,
        std::span<const ActorCampaignProjectile> projectiles,
        std::span<const ActorCampaignTimedEffect> timedEffects,
        const std::optional<ActorCampaignCast>& casting, const DynamicActorSet* dynamicActors,
        const InventoryServiceBinding* characterBinding, std::span<const char> sharedScript,
        const PersonalScripts::State* stagedPersonalState, std::span<const char> luaRuntime,
        const EquipmentSessionValues* stagedEquip,
        std::span<const std::shared_ptr<const ESM::DoorState>> stagedDoors,
        std::span<const ContainerLock> stagedLocks) const
    {
        const auto& resources = characterBinding ? *characterBinding : mBinding;
        const size_t playersCount = playerCount();
        SparseWorldSave save;
        save.contentPolicyHash = mBinding.mPolicyContentHash;
        save.playerFrames = mPlayerFrames;

        const auto actorSceneImages = splitSceneActorImages(actorImage, combat.npcPlacements);

        // Players.
        save.players.reserve(playersCount);
        for (size_t i = 0; i < playersCount; ++i)
        {
            SavedPlayerState p;
            p.playerId = resources.mPlayers[i].value();
            const auto invValues = stagedEquip ? stagedEquip->mActors.at(i) : mRuntime.installedValues(i);
            p.inventoryBytes = encodePlainValues(invValues, mRuntime.expectedEnvelope(invValues.mActor),
                mRuntime.mStore, mRuntime.mScriptLocals, true);
            if (resources.mCharacters[i])
                p.characterProfileBytes = encodeNativeCharacterProfile(resources.mPlayers[i], *resources.mCharacters[i]);
            p.characterResources = resources.mCharacterResources[i];
            p.life = combat.playerLives.at(i);
            p.ai = combat.players.at(i);
            p.stats = combat.actors.at(i);
            p.knockedDown = combat.knockedDown.at(i);
            p.knockoutFrame = combat.knockoutFrame.at(i);
            p.hitKnockdown = combat.hitKnockdown.at(i);
            p.hitRecoveryTicks = combat.hitRecoveryTicks.at(i);
            p.bodyAction = combat.bodyAction.at(i);
            p.hitGroup = combat.hitGroup.at(i);
            p.deathBody = combat.deathBodies.at(i);
            p.swing = combat.swings.at(i);
            p.cast = combat.playerCasts.at(i);
            p.castResource = i < combat.playerCastResources.size() ? combat.playerCastResources[i] : std::string{};
            for (const auto& ef : timedEffects) if (ef.actor == i) p.timedEffects.push_back(ef);
            for (const auto& cp : combat.passiveCorprus) if (cp.actor == i) p.passiveCorprus.push_back(cp);
            for (const auto& pa : combat.passiveApplications) if (pa.actor == i) p.passiveApplications.push_back(pa);
            for (const auto& cd : combat.conditions) if (cd.actor == i) p.conditions.push_back(cd);
            save.players.push_back(std::move(p));
        }

        // Global state.
        auto& g = save.global;
        g.tick = tick;
        g.registryRevision = stagedEquip ? stagedEquip->mRevision : mWorld.getPtrRegistryRevision();
        g.lastGeneratedRefNum = stagedEquip ? sessionLastGenerated(*stagedEquip, mWorld.getLastGeneratedRefNum()) : mWorld.getLastGeneratedRefNum();
        g.combatRng = combat.rng;
        g.powerClockMs = combat.powerClockMs;
        g.levitationEnabled = combat.levitationEnabled;
        g.teleportingEnabled = combat.teleportingEnabled;
        g.primaryVelocity = velocity;
        if (melee)
            g.primaryMelee = ActorCampaignMelee{ melee->identity(), melee->snapshot(), target, combat.npcTargetLife, contact };
        g.primaryCast = casting;
        g.primaryCastResource = mBinding.mBoundCasts ? mBinding.mBoundCasts->resourceIdentity : std::string{};
        g.primaryNpcAction = combat.npcAction;
        g.primaryNpcTargetLife = combat.npcTargetLife;
        g.fleeTarget = combat.fleeTarget;
        g.fleeUntil = combat.fleeUntil;
        g.fleeDestination = combat.fleeDestination;
        g.powers = combat.powers;
        g.arrows = combat.arrows;
        g.projectiles.assign(projectiles.begin(), projectiles.end());

        // Dynamic summoned actors (if any).
        const auto& dynSet = dynamicActors ? *dynamicActors : mBinding.mDynamicActors;
        save.dynamicActorsBytes = dynSet.image();
        for (size_t d = 0; d < dynSet.bodies.size(); ++d)
        {
            const uint64_t actorId = dynSet.bodies[d].collision.actor;
            const size_t npcIdx = 1 + mBinding.mStaticNeighbors + d;
            const size_t combatIdx = playersCount + npcIdx;
            const size_t contIdx = mBinding.mStaticContainers + d;
            if (combatIdx >= combat.actors.size() || contIdx >= resources.mContainers.size()) break;
            SavedDynamicActorState ds;
            ds.actorId = actorId;
            const auto invValues = stagedEquip ? stagedEquip->mContainers.at(contIdx) : mRuntime.installedValues(playersCount + contIdx);
            ds.inventoryBytes = encodePlainValues(invValues, mRuntime.expectedEnvelope(invValues.mActor),
                mRuntime.mStore, mRuntime.mScriptLocals, true);
            ds.stats = combat.actors[combatIdx];
            if (npcIdx - 1 < neighborLives.size()) ds.life = neighborLives[npcIdx - 1];
            if (const auto imgIt = actorSceneImages.find(actorId); imgIt != actorSceneImages.end())
                ds.actorSceneImage = imgIt->second;
            ds.knockedDown = combat.knockedDown[combatIdx];
            ds.knockoutFrame = combat.knockoutFrame[combatIdx];
            ds.hitKnockdown = combat.hitKnockdown[combatIdx];
            ds.hitRecoveryTicks = combat.hitRecoveryTicks[combatIdx];
            ds.bodyAction = combat.bodyAction[combatIdx];
            ds.hitGroup = combat.hitGroup[combatIdx];
            ds.deathBody = combat.deathBodies[combatIdx];
            if (npcIdx - 1 < combat.neighborAttacks.size()) ds.attack = combat.neighborAttacks[npcIdx - 1];
            for (const auto& ef : timedEffects)
                if (ef.actor == combatIdx) { auto copy = ef; copy.actor = 0; ds.timedEffects.push_back(std::move(copy)); }
            if (npcIdx < combat.actorAi.size())
                ds.ai = combat.actorAi[npcIdx];
            g.dynamicActorStates.push_back(std::move(ds));
        }

        // Scripts & Lua.
        if (mBinding.mSharedScript)
        {
            const auto span = sharedScript.empty() ? std::span<const char>(mSharedScriptImage) : sharedScript;
            save.sharedScriptBytes.assign(span.begin(), span.end());
        }
        if (mBinding.mLuaRuntime)
        {
            const auto span = luaRuntime.empty() ? std::span<const char>(mLuaRuntimeImage) : luaRuntime;
            save.luaRuntimeBytes.assign(span.begin(), span.end());
        }
        save.personalStories = collectPersonalStories(stagedPersonalState);

        // Sparse visited cells: start with dormant blobs, then overwrite/insert live admitted cells.
        save.cellBlobs = mDormantSavedCells;
        for (size_t areaIdx = 0; areaIdx < mBinding.mAreas.size(); ++areaIdx)
        {
            const auto cellState = captureAdmittedCell(areaIdx, combat, primaryLife, neighborLives, timedEffects,
                actorSceneImages, stagedEquip, stagedDoors, stagedLocks);
            save.cellBlobs.insert_or_assign(cellState.wireCell, encodeSavedCellState(cellState));
        }

        return encodeSparseWorldSave(save);
    }

    EquipmentBytes InventoryService::sealSparseFromActor(std::span<const char> sealedAreaCore,
        std::span<const char> actorImage, uint64_t tick, const std::array<float, 3>& velocity,
        const std::optional<MeleeAnimation>& melee, uint64_t target, bool contact,
        const ActorCampaignCombat& combat, const ActorCampaignLife& primaryLife,
        std::span<const ActorCampaignLife> neighborLives,
        std::span<const ActorCampaignProjectile> projectiles,
        std::span<const ActorCampaignTimedEffect> timedEffects,
        const std::optional<ActorCampaignCast>& casting, const DynamicActorSet* dynamicActors,
        const InventoryServiceBinding* characterBinding, std::span<const char> sharedScript,
        std::span<const char> personalScripts, std::span<const char> luaRuntime,
        const PersonalScripts::State* stagedPersonalState) const
    {
        const auto& resources = characterBinding ? *characterBinding : mBinding;
        std::optional<PersonalScripts::State> decodedPersonal;
        const PersonalScripts::State* effectivePersonal = stagedPersonalState;
        if (!effectivePersonal && mBinding.mPersonalScripts && !personalScripts.empty()
            && !std::ranges::equal(personalScripts, std::span<const char>(mPersonalScriptImage)))
        {
            decodedPersonal = mBinding.mPersonalScripts->restore(personalScripts);
            effectivePersonal = &*decodedPersonal;
        }

        // Only unpack the staged area/session core when inventory, doors, or locks
        // actually changed in this transaction; on unchanged ticks read live state directly.
        std::optional<EquipmentSessionValues> stagedEquip;
        std::vector<std::shared_ptr<const ESM::DoorState>> stagedDoors;
        std::vector<ContainerLock> stagedLocks;
        if (!sealedAreaCore.empty() && !std::ranges::equal(sealedAreaCore, std::span<const char>(mImage)))
        {
            size_t offset = 0;
            const auto magic = getAreaWord(sealedAreaCore, offset);
            if (!mBinding.mActorSelections || magic != SpawnAreaMagic)
                throw std::invalid_argument("Sparse staged inventory area header invalid");
            (void)readActorSpawns(sealedAreaCore, offset);
            const auto coreSize = getAreaWord(sealedAreaCore, offset);
            const auto doorCount = getAreaWord(sealedAreaCore, offset);
            if (!coreSize || coreSize > sealedAreaCore.size() - offset || doorCount != mAreaDoors.size())
                throw std::invalid_argument("Sparse staged inventory lengths invalid");
            const auto coreSpan = sealedAreaCore.subspan(offset, size_t(coreSize));
            offset += size_t(coreSize);

            stagedDoors.reserve(size_t(doorCount));
            for (size_t i = 0; i < doorCount; ++i)
            {
                const auto id = getAreaWord(sealedAreaCore, offset);
                const auto sz = getAreaWord(sealedAreaCore, offset);
                if (id != mBinding.mDoors[i].mId || !sz || sz > MaxDoorBytes || sz > sealedAreaCore.size() - offset)
                    throw std::invalid_argument("Sparse staged door entry invalid");
                const auto doorSpan = sealedAreaCore.subspan(offset, size_t(sz));
                offset += size_t(sz);
                stagedDoors.push_back(decodeDoor(doorSpan, mAreaDoors[i].binding));
            }
            const auto lockCount = getAreaWord(sealedAreaCore, offset);
            if (lockCount != mContainerLocks.size())
                throw std::invalid_argument("Sparse staged lock count invalid");
            stagedLocks.reserve(size_t(lockCount));
            for (size_t i = 0; i < lockCount; ++i)
            {
                const auto id = getAreaWord(sealedAreaCore, offset);
                const auto lvl = getAreaWord(sealedAreaCore, offset);
                const auto rev = getAreaWord(sealedAreaCore, offset);
                if (id != mBinding.mContainers[i].mId.value() || lvl > 1000 || !rev)
                    throw std::invalid_argument("Sparse staged lock entry invalid");
                stagedLocks.push_back({ uint16_t(lvl), rev });
            }

            if (!std::ranges::equal(coreSpan, std::span<const char>(mCoreImage)))
            {
                const auto refs = allStoreRefs(mRuntime.mStore, resources.mActors, resources.mContainers, resources.mAreas);
                const size_t playersCount = playerCount();
                std::vector<EquipmentEnvelope> envelopes;
                envelopes.reserve(playersCount);
                for (size_t i = 0; i < playersCount; ++i)
                    envelopes.push_back(mRuntime.expectedEnvelope(mRuntime.ownerPtr(i).getCellRef().getRefNum()));
                std::vector<EquipmentBindings> bindings;
                bindings.reserve(playersCount);
                for (size_t i = 0; i < playersCount; ++i)
                    bindings.push_back({ envelopes[i], mRuntime.mStore, refs, mRuntime.mScriptLocals });
                std::vector<EquipmentEnvelope> contEnvelopes;
                contEnvelopes.reserve(resources.mContainers.size());
                for (size_t i = 0; i < resources.mContainers.size(); ++i)
                {
                    const auto refNum = resources.mContainers[i].mPlacement
                        ? resources.mContainers[i].mPlacement->mRefNum
                        : mRuntime.ownerPtr(playersCount + i).getCellRef().getRefNum();
                    contEnvelopes.push_back(mRuntime.expectedEnvelope(refNum));
                }
                std::vector<EquipmentBindings> contBindings;
                contBindings.reserve(resources.mContainers.size());
                for (size_t i = 0; i < resources.mContainers.size(); ++i)
                    contBindings.push_back({ contEnvelopes[i], mRuntime.mStore, refs, mRuntime.mScriptLocals,
                        mRuntime.mStore.find(resources.mContainers[i].mBase) != ESM::Container::sRecordId });
                const auto worldEnvelope = mRuntime.expectedEnvelope(mRuntime.worldAnchorRefNum());
                EquipmentBindings worldBinding{ worldEnvelope, mRuntime.mStore, refs, mRuntime.mScriptLocals, true, mRuntime.mWorldCapacity };
                stagedEquip.emplace();
                decodeEquipmentSession(coreSpan, bindings, *stagedEquip, contBindings,
                    mRuntime.mWorldItems ? &worldBinding : nullptr,
                    mRuntime.mWorldCells.has_value(), mRuntime.mCellCount);
            }
        }

        return encodeSparseWorld(actorImage, tick, velocity, melee, target, contact, combat, primaryLife,
            neighborLives, projectiles, timedEffects, casting, dynamicActors, characterBinding, sharedScript,
            effectivePersonal, luaRuntime, stagedEquip ? &*stagedEquip : nullptr, stagedDoors, stagedLocks);
    }

    void InventoryService::recoverSparseWorld(std::span<const std::byte> image, std::span<const ESM::RefId> references)
    {
        const std::span bytes(reinterpret_cast<const char*>(image.data()), image.size());
        auto save = decodeSparseWorldSave(bytes, mBinding.mPolicyContentHash);
        const size_t playersCount = playerCount();
        if (save.players.size() != playersCount || save.playerFrames.size() != playersCount)
            throw std::invalid_argument("Sparse save player count differs from bound campaign");
        for (size_t i = 0; i < playersCount; ++i)
        {
            if (save.players[i].playerId != mBinding.mPlayers[i].value())
                throw std::invalid_argument("Sparse save player identity order mismatch");
            if (save.playerFrames[i].root && (save.playerFrames[i].player != mBinding.mPlayers[i].value()
                || !mBinding.mCharacters[i] || !worldDomain(save.playerFrames[i].root->cell())))
                throw std::invalid_argument("Sparse save player physics binding invalid");
            if (save.players[i].characterProfileBytes.empty() != !mBinding.mCharacters[i]
                || (mBinding.mCharacters[i]
                    && decodeNativeCharacterProfile(mBinding.mPlayers[i], save.players[i].characterProfileBytes)
                        != *mBinding.mCharacters[i])
                || save.players[i].characterResources != mBinding.mCharacterResources[i])
                throw std::invalid_argument("Sparse save character recovery binding mismatch");
        }

        // Decode every admitted cell's SavedCellState (cells not admitted at boot stay dormant!).
        std::map<CellId, SavedCellState> admittedSaved;
        std::map<CellId, std::vector<char>> dormantBlobs;
        for (auto& [cid, blob] : save.cellBlobs)
        {
            if (mBinding.mEngineCells.contains(cid))
            {
                auto decoded = decodeSavedCellState(blob);
                if (decoded.engineCell != mBinding.mEngineCells.at(cid))
                    throw std::invalid_argument("Sparse save admitted cell mapping mismatch");
                admittedSaved.emplace(cid, std::move(decoded));
            }
            else
                dormantBlobs.emplace(cid, std::move(blob));
        }

        // Build complete EquipmentSessionValues for currently admitted cells + players + dynamic actors.
        EquipmentSessionValues sessionValues;
        sessionValues.mRevision = save.global.registryRevision;
        sessionValues.mActors.reserve(playersCount);
        for (size_t i = 0; i < playersCount; ++i)
        {
            const auto ownerRef = mRuntime.ownerPtr(i).getCellRef().getRefNum();
            auto pv = decodePlainValues(save.players[i].inventoryBytes, mRuntime.expectedEnvelope(ownerRef),
                mRuntime.mStore, references, mRuntime.mScriptLocals, true);
            pv.mLastGenerated = save.global.lastGeneratedRefNum;
            sessionValues.mActors.push_back(std::move(pv));
        }

        // Index admitted saved containers, NPCs, doors.
        std::map<uint64_t, const SavedContainerState*> savedConts;
        std::map<uint64_t, const SavedNpcState*> savedNpcs;
        std::map<uint64_t, const SavedDoorState*> savedDoors;
        for (const auto& [cid, cs] : admittedSaved)
        {
            for (const auto& c : cs.containers) savedConts.emplace(c.placementId, &c);
            for (const auto& n : cs.npcs) savedNpcs.emplace(n.placementId, &n);
            for (const auto& d : cs.doors) savedDoors.emplace(d.placementId, &d);
        }
        std::map<uint64_t, const SavedDynamicActorState*> savedDyn;
        for (const auto& d : save.global.dynamicActorStates) savedDyn.emplace(d.actorId, &d);

        sessionValues.mContainers.reserve(mBinding.mContainers.size());
        std::vector<ContainerLock> restoredLocks(mContainerLocks.size());
        for (size_t c = 0; c < mBinding.mContainers.size(); ++c)
        {
            const auto& cont = mBinding.mContainers[c];
            const auto ownerRef = mRuntime.ownerPtr(playersCount + c).getCellRef().getRefNum();
            const bool isInv = mRuntime.inventoryStorage(playersCount + c) != nullptr;
            const auto env = mRuntime.expectedEnvelope(ownerRef);
            PlainEquipmentValues pv;
            pv.mActor = ownerRef;
            pv.mLastGenerated = save.global.lastGeneratedRefNum;
            if (const auto it = savedNpcs.find(cont.mId.value()); it != savedNpcs.end())
            {
                pv = decodePlainValues(it->second->inventoryBytes, env, mRuntime.mStore, references, mRuntime.mScriptLocals, true);
                if (c < restoredLocks.size()) restoredLocks[c] = mContainerLocks[c];
            }
            else if (const auto it = savedConts.find(cont.mId.value()); it != savedConts.end())
            {
                pv = decodePlainValues(it->second->inventoryBytes, env, mRuntime.mStore, references, mRuntime.mScriptLocals, isInv);
                if (c < restoredLocks.size()) restoredLocks[c] = { it->second->lockLevel, it->second->lockRevision };
            }
            else if (const auto it = savedDyn.find(cont.mId.value()); it != savedDyn.end())
            {
                pv = decodePlainValues(it->second->inventoryBytes, env, mRuntime.mStore, references, mRuntime.mScriptLocals, true);
                if (c < restoredLocks.size()) restoredLocks[c] = mContainerLocks[c];
            }
            else
            {
                // Freshly admitted cell not yet present in save: preserve initialized ESM/loot inventory and default lock.
                pv = mRuntime.installedValues(playersCount + c);
                if (c < restoredLocks.size()) restoredLocks[c] = mContainerLocks[c];
            }
            pv.mLastGenerated = save.global.lastGeneratedRefNum;
            sessionValues.mContainers.push_back(std::move(pv));
        }

        // Reassemble admitted ground world items.
        sessionValues.mWorldItems.emplace();
        sessionValues.mWorldItems->mActor = mRuntime.worldAnchorRefNum();
        sessionValues.mWorldItems->mLastGenerated = save.global.lastGeneratedRefNum;
        sessionValues.mWorldCells.emplace();
        for (size_t areaIdx = 0; areaIdx < mBinding.mAreas.size(); ++areaIdx)
        {
            const auto& area = mBinding.mAreas[areaIdx];
            if (const auto it = admittedSaved.find(area.mCell); it != admittedSaved.end() && !it->second.worldItemsBytes.empty())
            {
                const auto env = mRuntime.expectedEnvelope(sessionValues.mWorldItems->mActor);
                auto cellWorld = decodePlainValues(it->second.worldItemsBytes, env, mRuntime.mStore, references,
                    nullptr, false, mRuntime.mWorldCapacity);
                for (auto& obj : cellWorld.mObjects)
                {
                    sessionValues.mWorldCells->emplace(obj.mRef.mRefNum, uint32_t(areaIdx));
                    sessionValues.mWorldItems->mObjects.push_back(std::move(obj));
                }
            }
            else
            {
                for (const auto& [pid, ref] : area.mPlacements)
                {
                    ESM::ObjectState obj; obj.blank(); obj.mRef = ref; obj.mPosition = ref.mPos; obj.mHasCustomState = false;
                    sessionValues.mWorldCells->emplace(ref.mRefNum, uint32_t(areaIdx));
                    sessionValues.mWorldItems->mObjects.push_back(std::move(obj));
                }
            }
        }

        // Restore ordinary door states.
        std::vector<std::shared_ptr<const ESM::DoorState>> restoredDoorStates;
        restoredDoorStates.reserve(mAreaDoors.size());
        std::vector<ActorSceneDoor> sceneDoors;
        sceneDoors.reserve(mAreaDoors.size());
        for (size_t d = 0; d < mAreaDoors.size(); ++d)
        {
            std::shared_ptr<const ESM::DoorState> st = mAreaDoors[d].state;
            if (const auto it = savedDoors.find(mBinding.mDoors[d].mId); it != savedDoors.end() && !it->second->doorBytes.empty())
            {
                mAreaDoors[d].binding.preflight(it->second->doorBytes);
                st = decodeDoor(it->second->doorBytes, mAreaDoors[d].binding);
            }
            sceneDoors.push_back({ mBinding.mDoors[d].mId, st->mPosition.rot[2], st->mDoorState != 0, false });
            restoredDoorStates.push_back(std::move(st));
        }

        // Stage combat, lives, respawn baselines, and timed effects.
        auto combat = *mCombat;
        combat.rng = save.global.combatRng;
        combat.powerClockMs = save.global.powerClockMs;
        combat.levitationEnabled = save.global.levitationEnabled;
        combat.teleportingEnabled = save.global.teleportingEnabled;
        combat.npcAction = save.global.primaryNpcAction;
        combat.npcTargetLife = save.global.primaryNpcTargetLife;
        combat.fleeTarget = save.global.fleeTarget;
        combat.fleeUntil = save.global.fleeUntil;
        combat.fleeDestination = save.global.fleeDestination;
        combat.powers = save.global.powers;
        combat.arrows = save.global.arrows;
        combat.passiveCorprus.clear();
        combat.passiveApplications.clear();
        combat.conditions.clear();

        std::vector<ActorCampaignTimedEffect> restoredEffects;
        combat.playerCastResources.resize(playersCount);
        for (size_t i = 0; i < playersCount; ++i)
        {
            const auto& p = save.players[i];
            combat.playerLives[i] = p.life;
            combat.players[i] = p.ai;
            combat.actors[i] = p.stats;
            combat.knockedDown[i] = p.knockedDown;
            combat.knockoutFrame[i] = p.knockoutFrame;
            combat.hitKnockdown[i] = p.hitKnockdown;
            combat.hitRecoveryTicks[i] = p.hitRecoveryTicks;
            combat.bodyAction[i] = p.bodyAction;
            combat.hitGroup[i] = p.hitGroup;
            combat.deathBodies[i] = p.deathBody;
            combat.swings[i] = p.swing;
            combat.playerCasts[i] = p.cast;
            combat.playerCastResources[i] = p.castResource;
            for (const auto& ef : p.timedEffects) restoredEffects.push_back(ef);
            for (const auto& cp : p.passiveCorprus) combat.passiveCorprus.push_back(cp);
            for (const auto& pa : p.passiveApplications) combat.passiveApplications.push_back(pa);
            for (const auto& cd : p.conditions) combat.conditions.push_back(cd);
        }

        ActorCampaignLife restoredPrimaryLife;
        PlainEquipmentValues restoredPrimaryRespawnInv;
        std::vector<ActorCampaignLife> restoredNeighborLives(combat.npcPlacements.size() - 1);
        std::vector<PlainEquipmentValues> restoredNeighborRespawnInvs(combat.npcPlacements.size() - 1);
        std::map<uint64_t, std::vector<char>> perActorSceneImages;

        for (size_t k = 0; k < combat.npcPlacements.size(); ++k)
        {
            const uint64_t pid = combat.npcPlacements[k];
            const size_t combatIdx = playersCount + k;
            const auto contIt = std::ranges::find_if(mBinding.mContainers,
                [pid](const auto& c) { return c.mId.value() == pid; });
            const size_t contIdx = size_t(contIt - mBinding.mContainers.begin());
            const auto ownerRef = mRuntime.ownerPtr(playersCount + contIdx).getCellRef().getRefNum();

            if (const auto it = savedNpcs.find(pid); it != savedNpcs.end())
            {
                const auto& n = *it->second;
                combat.actors[combatIdx] = n.stats;
                combat.knockedDown[combatIdx] = n.knockedDown;
                combat.knockoutFrame[combatIdx] = n.knockoutFrame;
                combat.hitKnockdown[combatIdx] = n.hitKnockdown;
                combat.hitRecoveryTicks[combatIdx] = n.hitRecoveryTicks;
                combat.bodyAction[combatIdx] = n.bodyAction;
                combat.hitGroup[combatIdx] = n.hitGroup;
                combat.deathBodies[combatIdx] = n.deathBody;
                if (k > 0)
                {
                    if (k - 1 < combat.neighborCasts.size()) combat.neighborCasts[k - 1] = n.cast;
                    if (n.attack && k - 1 < combat.neighborAttacks.size()) combat.neighborAttacks[k - 1] = *n.attack;
                }
                if (!n.actorSceneImage.empty()) perActorSceneImages.emplace(pid, n.actorSceneImage);
                for (auto ef : n.timedEffects) { ef.actor = combatIdx; restoredEffects.push_back(std::move(ef)); }
                for (auto cp : n.passiveCorprus) { cp.actor = combatIdx; combat.passiveCorprus.push_back(cp); }
                for (auto pa : n.passiveApplications) { pa.actor = combatIdx; combat.passiveApplications.push_back(pa); }
                for (auto cd : n.conditions) { cd.actor = combatIdx; combat.conditions.push_back(cd); }
                const auto respawnInv = !n.life.spawnInventory.empty()
                    ? decodePlainValues(n.life.spawnInventory, mRuntime.expectedEnvelope(ownerRef),
                        mRuntime.mStore, references, mRuntime.mScriptLocals, true)
                    : sessionValues.mContainers[contIdx];
                if (k == 0) { restoredPrimaryLife = n.life; restoredPrimaryRespawnInv = respawnInv; }
                else { restoredNeighborLives[k - 1] = n.life; restoredNeighborRespawnInvs[k - 1] = respawnInv; }
                if (k < combat.actorAi.size() && n.ai.settingsInitialized)
                    combat.actorAi[k] = n.ai;
            }
            else if (const auto dit = savedDyn.find(pid); dit != savedDyn.end())
            {
                const auto& d = *dit->second;
                combat.actors[combatIdx] = d.stats;
                combat.knockedDown[combatIdx] = d.knockedDown;
                combat.knockoutFrame[combatIdx] = d.knockoutFrame;
                combat.hitKnockdown[combatIdx] = d.hitKnockdown;
                combat.hitRecoveryTicks[combatIdx] = d.hitRecoveryTicks;
                combat.bodyAction[combatIdx] = d.bodyAction;
                combat.hitGroup[combatIdx] = d.hitGroup;
                combat.deathBodies[combatIdx] = d.deathBody;
                if (k > 0 && d.attack && k - 1 < combat.neighborAttacks.size()) combat.neighborAttacks[k - 1] = *d.attack;
                if (!d.actorSceneImage.empty()) perActorSceneImages.emplace(pid, d.actorSceneImage);
                for (auto ef : d.timedEffects) { ef.actor = combatIdx; restoredEffects.push_back(std::move(ef)); }
                if (k > 0) { restoredNeighborLives[k - 1] = d.life; restoredNeighborRespawnInvs[k - 1] = sessionValues.mContainers[contIdx]; }
                if (k < combat.actorAi.size() && d.ai.settingsInitialized)
                    combat.actorAi[k] = d.ai;
            }
            else
            {
                ActorCampaignLife freshLife;
                freshLife.spawnStats = combat.actors[combatIdx];
                freshLife.spawnActor = k == 0 ? mBinding.mNavigatingActor->selectedImage()
                    : mBinding.mNavigatingActor->neighborImage(k - 1);
                freshLife.spawnInventory = encodePlainValues(sessionValues.mContainers[contIdx],
                    mRuntime.expectedEnvelope(ownerRef), mRuntime.mStore, mRuntime.mScriptLocals, true);
                if (k == 0) { restoredPrimaryLife = std::move(freshLife); restoredPrimaryRespawnInv = sessionValues.mContainers[contIdx]; }
                else { restoredNeighborLives[k - 1] = std::move(freshLife); restoredNeighborRespawnInvs[k - 1] = sessionValues.mContainers[contIdx]; }
            }
        }

        // Recompute 1-based absorb beneficiaries from durable (caster, casterKind, casterLife)
        // so cell eviction/re-admission ordering changes cannot misdirect active absorbs.
        for (auto& ef : restoredEffects)
        {
            const auto effId = ESM::MagicEffect::indexToRefId(int(ef.effectIndex));
            if (!absorbStat(effId) && absorbDynamic(effId) < 0)
            {
                ef.beneficiary = 0;
                continue;
            }
            uint64_t expected = 0;
            if (ef.casterKind == 1)
            {
                for (size_t i = 0; i < playersCount; ++i)
                    if (mBinding.mPlayers[i].value() == ef.caster
                        && combat.playerLives[i].generation == ef.casterLife
                        && combat.actors[i][8][2] > 0)
                    { expected = i + 1; break; }
            }
            else if (ef.casterKind == 2)
            {
                for (size_t k = 0; k < combat.npcPlacements.size(); ++k)
                {
                    const size_t idx = playersCount + k;
                    const uint64_t gen = k == 0 ? restoredPrimaryLife.generation : restoredNeighborLives[k - 1].generation;
                    if (combat.npcPlacements[k] == ef.caster && gen == ef.casterLife && combat.actors[idx][8][2] > 0)
                    { expected = idx + 1; break; }
                }
            }
            ef.beneficiary = expected;
        }
        std::erase_if(combat.powers, [&](const auto& pw) { return pw.actor >= combat.actors.size(); });

        // Validate & stage shared script, Lua runtime, and personal scripts BEFORE installing anything.
        std::optional<SharedWorldScript::State> restoredShared;
        if (mBinding.mSharedScript)
        {
            if (save.sharedScriptBytes.empty()) throw std::invalid_argument("Sparse save missing shared script state");
            restoredShared = mBinding.mSharedScript->restore(save.sharedScriptBytes);
            if (restoredShared->tick > save.global.tick)
                throw std::invalid_argument("Sparse save shared script occurrence exceeds world clock");
        }
        else if (!save.sharedScriptBytes.empty())
            throw std::invalid_argument("Sparse save carries unexpected shared script state");

        std::optional<PersonalScripts::State> restoredPersonal;
        EquipmentBytes restoredPersonalImage;
        std::map<std::pair<uint64_t, uint64_t>, SavedPersonalStory> dormantStories;
        std::set<ESM::RefId> restoredStockSpeakers;
        for (const auto& st : save.personalStories)
            for (const auto& base : st.speakerBases)
                if (!base.empty()) restoredStockSpeakers.insert(base);
        if (mBinding.mPersonalScripts)
        {
            const auto& defs = mBinding.mPersonalScripts->definitions();
            auto pState = mBinding.mPersonalScripts->initial();
            std::map<std::pair<uint64_t, uint64_t>, size_t> defIdx;
            for (size_t i = 0; i < defs.size(); ++i)
                defIdx.emplace(std::pair{ defs[i].character, defs[i].story }, i);
            for (auto& st : save.personalStories)
            {
                const auto key = std::pair{ st.character, st.story };
                if (const auto it = defIdx.find(key); it != defIdx.end())
                    pState[it->second] = mBinding.mPersonalScripts->restoreInstance(st.instanceBytes, it->second);
                else
                    dormantStories.emplace(key, std::move(st));
            }
            restoredPersonalImage = mBinding.mPersonalScripts->encode(pState);
            restoredPersonal = std::move(pState);
        }
        else if (!save.personalStories.empty())
        {
            if (mBinding.mExtendPersonalScripts)
            {
                for (auto& st : save.personalStories)
                    dormantStories.emplace(std::pair{ st.character, st.story }, std::move(st));
            }
            else
                throw std::invalid_argument("Sparse save carries unexpected personal stories");
        }

        // Stage scene restoration (world items + doors + per-NPC actor images + player frames) in O(N).
        const auto stagedWorld = collisionWorld(*sessionValues.mWorldItems, sessionValues.mWorldCells);
        std::vector<DynamicActorBody> dynBodies;
        for (const auto& body : mBinding.mDynamicActors.bodies) dynBodies.push_back(body.collision);
        auto freshScene = mBinding.mCreateActorSet(dynBodies);
        freshScene->replaceWorld(stagedWorld);
        auto removedWorld = stagedWorld.placements;
        std::erase_if(removedWorld, [&](uint64_t id) {
            return std::ranges::any_of(stagedWorld.objects, [id](const auto& e) { return e.first == id; });
        });
        if (!perActorSceneImages.empty() && !combat.npcPlacements.empty())
        {
            std::vector<std::vector<char>> combinedImages;
            combinedImages.reserve(combat.npcPlacements.size());
            for (size_t k = 0; k < combat.npcPlacements.size(); ++k)
            {
                if (const auto it = perActorSceneImages.find(combat.npcPlacements[k]); it != perActorSceneImages.end())
                    combinedImages.push_back(it->second);
                else
                    combinedImages.push_back(k == 0 ? freshScene->selectedImage() : freshScene->neighborImage(k - 1));
            }
            const auto joined = joinSceneActorImages(combinedImages);
            auto prep = freshScene->prepareRestore(joined, sceneDoors, removedWorld);
            freshScene->install(*prep);
        }
        bindPhysicsPlayers(*freshScene, save.playerFrames, removedWorld, sceneDoors);

        // Validate Lua restore with RAII rollback guard so any subsequent failure stays atomic.
        struct RestoreLuaGuard
        {
            NativeLuaRuntime* runtime;
            EquipmentBytes previous;
            bool accepted = false;
            ~RestoreLuaGuard()
            {
                if (runtime && !accepted && !previous.empty())
                    try { runtime->restore(previous); } catch (...) {}
            }
        } restoreLua{ mBinding.mLuaRuntime.get(), mLuaRuntimeImage };
        if (mBinding.mLuaRuntime)
        {
            if (save.luaRuntimeBytes.empty()) throw std::invalid_argument("Sparse save missing Lua state");
            mBinding.mLuaRuntime->restore(save.luaRuntimeBytes);
        }
        else if (!save.luaRuntimeBytes.empty())
            throw std::invalid_argument("Sparse save carries unexpected Lua state");

        // Atomically restore EquipmentRuntime inventories & world items!
        mRuntime.restoreSparseSession(sessionValues);
        restoreLua.accepted = true;

        // Non-throwing installation of all staged state.
        for (size_t d = 0; d < mAreaDoors.size(); ++d) mAreaDoors[d].state.swap(restoredDoorStates[d]);
        mContainerLocks.swap(restoredLocks);
        mBinding.mNavigatingActor->installActorSet(*freshScene);
        mCombat = std::move(combat);
        mLife = std::move(restoredPrimaryLife);
        mRespawnInventory = std::move(restoredPrimaryRespawnInv);
        mNeighborLives = std::move(restoredNeighborLives);
        mNeighborRespawnInventory = std::move(restoredNeighborRespawnInvs);
        mProjectiles = std::move(save.global.projectiles);
        mTimedEffects = std::move(restoredEffects);
        mNpcCast = save.global.primaryCast;
        mActorTick = save.global.tick;
        mActorVelocity = save.global.primaryVelocity;
        if (save.global.primaryMelee && mMelee && save.global.primaryMelee->identity == mMelee->identity())
        {
            mMeleeTarget = save.global.primaryMelee->target;
            mMeleeContacted = save.global.primaryMelee->contact;
            mMelee->restore(save.global.primaryMelee->state);
        }
        else
        {
            mMelee = mIdleMelee;
            mMeleeTarget = 0;
            mMeleeContacted = false;
        }
        mConstantReconciled.clear();
        mPassiveReconciled.clear();
        mWarmInteriors.clear();
        mActiveGeometry.clear();
        mActiveDialogues.clear();
        mPlayerControlBindings.clear();
        mPlayerFrames = std::move(save.playerFrames);
        if (restoredShared)
        {
            mSharedScriptState = std::move(restoredShared);
            mSharedScriptImage = std::move(save.sharedScriptBytes);
        }
        if (restoredPersonal)
        {
            mPersonalScriptState = std::move(restoredPersonal);
            mPersonalScriptImage = std::move(restoredPersonalImage);
        }
        if (mBinding.mLuaRuntime)
            mLuaRuntimeImage = std::move(save.luaRuntimeBytes);
        mDormantSavedCells = std::move(dormantBlobs);
        mDormantSavedStories = std::move(dormantStories);
        mStockDialogueSpeakers = std::move(restoredStockSpeakers);

        mRuntime.encodeSession({ mRuntime.installedPlayerValues(), mWorld.getPtrRegistryRevision() }, mCoreImage);
        mImage = sealInventory(mCoreImage);
        mLastSceneImage = mBinding.mNavigatingActor->image();
        mActorImage.assign(bytes.begin(), bytes.end());
        ++mActorImageGeneration;
        installActorPosition();
    }
}
