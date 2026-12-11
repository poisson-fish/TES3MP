#include "inventory_service_internal.hpp"
#include <components/debug/debuglog.hpp>

namespace TES3MP::Native
{
    using namespace InventoryDetail;

    static_assert(MaximumNativeMagicSourceEffects == TES3MP::MaximumMagicSourceEffects);
    static_assert(MaxEquipmentActors == MaximumCanonicalPlayerEntities);
    static_assert(InteriorActorScene::MaximumPlayers == MaximumCanonicalPlayerEntities);

    InventoryService::InventoryService(MWWorld::ESMStore& content, ESM::ReadersCache& readers,
        InventoryServiceBinding binding, bool recovering)
        : mBinding(std::move(binding)), mWorld(content, readers, 1), mScripts(content),
          mCompilerContext(MWScript::CompilerContext::Type_Full),
          mScriptManager(content, mCompilerContext, 1),
          mRuntime(content, mWorld, mScripts, identity(mBinding, content), mBinding.mContent, mBinding.mActors,
              std::make_shared<const MWWorld::EquipmentScriptLocals>(mScriptManager), &mScriptManager,
              recovering ? std::optional<size_t>{ mBinding.mPlayers.size() } : std::nullopt, true, containers(mBinding),
              mBinding.mLootLevel, mBinding.mLootSeed, worldItems(mBinding),
              worldCells(mBinding), mBinding.mAreas.size(),
              PlainEquipmentValues::MaxWorldItems, bool(mBinding.mNavigatingActor), mBinding.mDynamicPlayers),
          mPlayerFrames(mBinding.mPlayers.size())
    {
        for (size_t i = 0; i < mBinding.mPlayers.size(); ++i)
            mPlayerIndices.emplace(mBinding.mPlayers[i], i);
        if (mBinding.mCharacters.empty()) mBinding.mCharacters.resize(playerCount());
        if (mBinding.mCharacterResources.empty()) mBinding.mCharacterResources.resize(playerCount());
        if (mBinding.mCharacters.size() != playerCount() || mBinding.mCharacterResources.size() != playerCount())
            throw std::invalid_argument("Native character binding count differs from players");
        if (mBinding.mSharedScript)
        {
            static_assert(SharedWorldScript::MaximumImageBytes == MaximumWorldScriptImageBytes);
            if (!mBinding.mNavigatingActor)
                throw std::invalid_argument("Shared scripts require canonical actor simulation");
            mSharedScriptState = mBinding.mSharedScript->initial();
            mSharedScriptImage = mBinding.mSharedScript->encode(*mSharedScriptState);
        }
        if (mBinding.mPersonalScripts)
        {
            static_assert(PersonalScripts::MaximumImageBytes == MaximumPersonalScriptImageBytes);
            if (!mBinding.mNavigatingActor)
                throw std::invalid_argument("Personal scripts require canonical actor simulation");
            mPersonalScriptState = mBinding.mPersonalScripts->initial();
            for (const auto& entry : *mPersonalScriptState)
                if (std::ranges::none_of(mBinding.mPlayers, [&](PlayerId player) { return player.value() == entry.last.character; }))
                    throw std::invalid_argument("Personal state has an unbound character");
            mPersonalScriptImage = mBinding.mPersonalScripts->encode(*mPersonalScriptState);
        }
        if (mBinding.mLuaRuntime)
        {
            static_assert(NativeLuaRuntime::MaximumImageBytes == MaximumLuaRuntimeImageBytes);
            if (!mBinding.mNavigatingActor)
                throw std::invalid_argument("Server Lua scripts require canonical actor simulation");
            mLuaRuntimeImage = mBinding.mLuaRuntime->initial();
        }
        if (mBinding.mQuestItemSources.size() > PersonalScripts::MaximumItemReceiptsPerStory)
            throw std::invalid_argument("Quest acquisition route budget exceeded");
        for (size_t i = 0; i < mBinding.mQuestItemSources.size(); ++i)
        {
            const auto& route = mBinding.mQuestItemSources[i];
            if ((!mPersonalScriptState && !(mBinding.mPlayers.empty() && mBinding.mDynamicPlayers)) || route.count <= 0
                || route.count > PersonalScripts::MaximumItemTransferCount
                || std::ranges::any_of(std::span(mBinding.mQuestItemSources).first(i), [&](const auto& prior) {
                       return prior.container == route.container && prior.item == route.item;
                   }))
                throw std::invalid_argument("Quest acquisition ownership invalid or ambiguous");
            for (const auto player : mBinding.mPlayers)
                if (std::ranges::none_of(*mPersonalScriptState, [&](const auto& story) {
                        return story.last.character == player.value() && story.last.story == route.story;
                    }))
                    throw std::invalid_argument("Quest acquisition story unbound");
            const auto found = std::ranges::find(mBinding.mContainers, route.container,
                [](const auto& value) { return value.mId.value(); });
            const auto ownerPtr = found == mBinding.mContainers.end()
                ? MWWorld::Ptr{}
                : mRuntime.ownerPtr(playerCount() + size_t(found - mBinding.mContainers.begin()));
            const bool validContainer = !ownerPtr.isEmpty() && ownerPtr.getType() == ESM::Container::sRecordId;
            const bool validCorpse = !ownerPtr.isEmpty() && ownerPtr.getType() == ESM::NPC::sRecordId && initialCorpse(ownerPtr);
            if (found == mBinding.mContainers.end() || !found->mPlacement || (!validContainer && !validCorpse))
                throw std::invalid_argument("Quest acquisition requires an authored container or corpse placement");
            const auto& authored = validContainer
                ? mRuntime.mStore.get<ESM::Container>().find(found->mBase)->mInventory.mList
                : mRuntime.mStore.get<ESM::NPC>().find(found->mBase)->mInventory.mList;
            const auto entry = std::ranges::find(authored, route.item, &ESM::ContItem::mItem);
            if (std::ranges::count(authored, route.item, &ESM::ContItem::mItem) != 1 || entry->mCount != route.count)
                throw std::invalid_argument("Quest acquisition source item/count unavailable or ambiguous");
            const auto record = MWWorld::inventoryItemRecord(mRuntime.mStore, route.item);
            if (!record.mScript.empty() && !MWWorld::requiresQuestItemAcquisition(record))
                throw std::invalid_argument("Quest acquisition item script unsupported");
        }
        mRuntime.mPreserveIdentity = [this](ESM::RefNum item) {
            if (mBinding.mPersonalScripts && item.isSet())
            {
                const auto ptr = mWorld.getPtr(item);
                if (!ptr.isEmpty())
                {
                    const auto refId = ptr.getCellRef().getRefId();
                    for (const auto player : mBinding.mPlayers)
                        if (hasLockedQuestProvenance(player, refId))
                            return true;
                }
            }
            return std::ranges::any_of(mTimedEffects, [&](const auto& effect) {
                return std::ranges::any_of(effect.boundItems, [&](const auto& bound) { return bound.item.isSet() && bound.item == item; });
            });
        };
        if (mBinding.mNavigatingActor)
        {
            if (!mBinding.mBoundMelee || !mBinding.mBoundCasts || !mBinding.mBoundHits
                || !mBinding.mWeaponMelee
                || mBinding.mPlayerMelee.size() != playerCount()
                || mBinding.mPlayerCasts.size() != playerCount()
                || std::ranges::any_of(mBinding.mPlayerMelee, [](const auto& fn) { return !fn; }))
                throw std::invalid_argument("Canonical actor simulation requires complete animation bindings");
            for (const auto& bound : mBinding.mPlayerCasts)
            {
                if (bound.resourceIdentity.empty() || bound.resourceIdentity.size() > 1024)
                    throw std::invalid_argument("Native player cast resources invalid");
                for (const auto timing : bound.ranges)
                    if (!timing.releaseTicks || timing.releaseTicks >= timing.stopTicks || timing.stopTicks > 1800)
                        throw std::invalid_argument("Native player cast timing invalid");
            }
            if (mBinding.mBoundHits->size() != playerCount() + 1u + mBinding.mNeighborMeleeSet.size())
                throw std::invalid_argument("Participant hit resources differ from bound placements");
            for (const auto& hit : *mBinding.mBoundHits)
            {
                if (hit.resourceIdentity.empty() || hit.resourceIdentity.size() > MaximumHitResourceIdentity
                    || hit.animations.count > hit.animations.ticks.size())
                    throw std::invalid_argument("Native participant hit binding invalid");
                for (size_t i = 0; i < hit.animations.ticks.size(); ++i)
                    if (i < hit.animations.count ? (!hit.animations.ticks[i] || hit.animations.ticks[i] > 1800)
                                                : hit.animations.ticks[i] != 0)
                        throw std::invalid_argument("Native participant hit timing invalid");
            }
            const auto id = mBinding.mNavigatingActor->actorId();
            const auto owner = std::ranges::find_if(mBinding.mContainers,
                [id](const auto& value) { return value.mId.value() == id; });
            if (owner == mBinding.mContainers.end() || !actorInventory(mRuntime.ownerPtr(size_t(owner - mBinding.mContainers.begin()) + playerCount())))
                throw std::invalid_argument("Native combat stat owner must be the selected NPC");
            mCombatNpcOwner = size_t(owner - mBinding.mContainers.begin()) + playerCount();
            const auto neighbors = mBinding.mNavigatingActor->neighborSnapshots();
            if (neighbors.size() > mBinding.mNeighborLimit)
                throw std::invalid_argument("Native neighboring NPC count invalid");
            for (const auto& neighbor : neighbors)
                if (std::ranges::none_of(mBinding.mContainers, [&](const auto& value) {
                    return value.mId.value() == neighbor.mActor && value.mPlacement.has_value() && value.mId != owner->mId;
                }))
                    throw std::invalid_argument("Native neighboring NPC has no authoritative placement");
            const auto selected = mRuntime.ownerPtr(mCombatNpcOwner);
            const bool creatureSpellsSupported = std::ranges::all_of(actorSpells(selected, &mRuntime.mStore).mList,
                [&](const ESM::RefId& spellId) {
                    const auto* spell = content.get<ESM::Spell>().search(spellId);
                    return spell && preparePassiveActorEffects(*spell, content, true, true).has_value();
                });
            if (selected.getType() == ESM::Creature::sRecordId
                && (!creatureSpellsSupported || mRuntime.equippedWeaponCondition(mCombatNpcOwner)))
                throw std::invalid_argument("Creature timeline requires an unarmed biped with supported passive spell sources");
            std::vector<ESM::RefId> combatBases;
            combatBases.reserve(playerCount() + 1 + neighbors.size());
            for (const auto& playerActor : mBinding.mActors) combatBases.push_back(playerActor.mBase);
            combatBases.push_back(owner->mBase);
            std::vector<uint64_t> placements{owner->mId.value()};
            for (const auto& neighbor : neighbors)
            {
                const auto adjacent = std::ranges::find_if(mBinding.mContainers, [&](const auto& value) {
                    return value.mId.value() == neighbor.mActor;
                });
                if (adjacent == mBinding.mContainers.end())
                    throw std::invalid_argument("Native placement combat neighbor absent");
                placements.push_back(adjacent->mId.value());
                combatBases.push_back(adjacent->mBase);
            }
            mCombat = initialCombat(combatBases, playerCount(), content, mBinding.mLootSeed, true, placements);
            if (mBinding.mNavigatingActor && !mCombat->actorAi.empty())
            {
                seedActorAiFromRecord(mCombat->actorAi[0], placements[0], content, combatBases[playerCount()],
                    mBinding.mNavigatingActor->authoredPackages());
                for (size_t i = 1; i < mCombat->actorAi.size(); ++i)
                    seedActorAiFromRecord(mCombat->actorAi[i], placements[i], content, combatBases[playerCount() + i],
                        mBinding.mNavigatingActor->neighborAuthoredPackages(i - 1));
            }
            for (size_t i = 0; i < playerCount(); ++i)
                if (mBinding.mCharacters[i])
                {
                    const auto character = constructNativeCharacter(*mBinding.mCharacters[i],
                        *content.get<ESM::NPC>().find(mBinding.mActors[i].mBase), content);
                    saveCombatStats(mCombat->actors[i], character.stats);
                }
            mCombat->deathBodies.resize(combatBases.size());
            mCombat->neighborCasts.resize(mBinding.mStaticNeighbors);
            for (size_t i = 0; i < playerCount(); ++i)
            {
                mCombat->playerLives[i].player = mBinding.mPlayers[i].value();
                mCombat->playerLives[i].spawnStats = mCombat->actors[i];
            }
            mCombat->levitationEnabled = mBinding.mLevitationEnabled;
            if (mBinding.mNeighborMeleeSet.size() != placements.size() - 1)
                throw std::invalid_argument("Native neighbor melee resource count invalid");
            for (const auto& melee : mBinding.mNeighborMeleeSet)
            {
                auto idle = melee(nullptr, "chop");
                mCombat->neighborAttacks.push_back({idle.identity(), {}, idle.snapshot(), 0, 0, 0, 0, false});
            }
            (void)mRuntime.equippedWeaponCondition(mCombatNpcOwner);
            if (mBinding.mBoundMelee->mResourceIdentity.empty() || mBinding.mBoundMelee->mResourceIdentity.size() > 512)
                throw std::invalid_argument("Native melee binding invalid");
            mMelee = mBinding.mWeaponMelee(nullptr, {});
            mIdleMelee = mMelee;
        }
        initializeAreaDoors();
        for (const auto& [id, record] : MWWorld::inventoryRecords(content))
            mItemIds.emplace(record, ItemPrototypeId::fromValue(id).value());
        if (!recovering)
        {
            mRuntime.encodeSession({mRuntime.installedPlayerValues(),
                mWorld.getPtrRegistryRevision()}, mImage);
            mCoreImage = mImage;
            mImage = sealInventory(mCoreImage);
        }
        if (!recovering && mBinding.mNavigatingActor)
        {
            const auto id = mBinding.mNavigatingActor->snapshot().mActor;
            if (std::ranges::none_of(mBinding.mContainers,
                    [id](const auto& owner) { return owner.mId.value() == id && owner.mPlacement.has_value(); }))
                throw std::invalid_argument("Navigating NPC has no authoritative inventory owner");
            const size_t selectedNpc = playerCount();
            if (!mCombat || mCombat->actors[selectedNpc][8][2] <= 0 || !mBinding.mNpcRespawnDelayTicks
                || mBinding.mNpcRespawnDelayTicks > 30ull * 60 * 60 * 24)
                throw std::invalid_argument("Native NPC lifecycle requires a living placed actor and bounded delay");
            mRespawnInventory = mRuntime.installedValues(mCombatNpcOwner);
            std::vector<ESM::RefId> ids;
            for (const auto& object : mRespawnInventory.mObjects)
                for (auto ref : {object.mRef.mRefID, object.mRef.mOwner, object.mRef.mSoul,
                         object.mRef.mFaction, object.mRef.mKey, object.mRef.mTrap})
                    if (!ref.empty()) ids.push_back(ref);
            const auto envelope = mRuntime.expectedEnvelope(mRespawnInventory.mActor);
            ActorCampaignLife life;
            life.spawnStats = mCombat->actors[selectedNpc];
            life.spawnActor = mBinding.mNavigatingActor->selectedImage();
            encodeEquipment(mRespawnInventory, {envelope, mRuntime.mStore, ids, mRuntime.mScriptLocals, true},
                life.spawnInventory);
            mLife = std::move(life);
            for (size_t i = 1; i < mCombat->npcPlacements.size(); ++i)
            {
                const auto placementId = mCombat->npcPlacements[i];
                const auto found = std::ranges::find_if(mBinding.mContainers, [placementId](const auto& owner) {
                    return owner.mId.value() == placementId;
                });
                if (found == mBinding.mContainers.end())
                    throw std::invalid_argument("Neighbor life owner missing");
                const size_t neighborOwner = size_t(found - mBinding.mContainers.begin()) + playerCount();
                mNeighborRespawnInventory.push_back(mRuntime.installedValues(neighborOwner));
                const auto& inventory = mNeighborRespawnInventory.back();
                std::vector<ESM::RefId> neighborIds;
                for (const auto& object : inventory.mObjects)
                    for (auto ref : {object.mRef.mRefID, object.mRef.mOwner, object.mRef.mSoul,
                             object.mRef.mFaction, object.mRef.mKey, object.mRef.mTrap})
                        if (!ref.empty()) neighborIds.push_back(ref);
                ActorCampaignLife adjacent;
                adjacent.spawnStats = mCombat->actors.at(i + playerCount());
                adjacent.spawnActor = mBinding.mNavigatingActor->neighborImage(i - 1);
                encodeEquipment(inventory, {mRuntime.expectedEnvelope(inventory.mActor),
                    mRuntime.mStore, neighborIds, mRuntime.mScriptLocals, true}, adjacent.spawnInventory);
                mNeighborLives.push_back(std::move(adjacent));
            }
            mLastSceneImage = mBinding.mNavigatingActor->image();
            mActorImage = sealActor(mImage, mLastSceneImage, mActorTick, mActorVelocity,
                mMelee, mMeleeTarget, mMeleeContacted, mCombat, mLife, mNeighborLives, mProjectiles, mTimedEffects);
            ++mActorImageGeneration;
            installActorPosition();
        }
        if (mImage.size() > MaximumNativeInventoryImageBytes)
            throw std::invalid_argument("Native inventory image exceeds canonical record budget");
        if (mBinding.mNavigatingActor)
        {
            const auto remember = [&](uint64_t kind, ESM::RefId id) {
                const auto source = spellRecordId(id);
                if (!source) return;
                const auto [entry, inserted] = mMagicVisualRecords.emplace(
                    std::pair(kind, source), std::string(id.getRefIdString()));
                if (!inserted) entry->second.clear();
            };
            for (const auto& spell : content.get<ESM::Spell>())
                remember(uint64_t(MagicUseSourceKind::Spell), spell.mId);
            for (const auto& enchantment : content.get<ESM::Enchantment>())
                remember(uint64_t(MagicUseSourceKind::EnchantedItem), enchantment.mId);
        }
    }

    std::string InventoryService::magicVisualRecord(uint64_t sourceKind, uint64_t effectSource) const
    {
        const auto record = mMagicVisualRecords.find({sourceKind, effectSource});
        if (record == mMagicVisualRecords.end() || record->second.empty())
            throw std::invalid_argument("Native magic visual source missing or ambiguous");
        return record->second;
    }

    std::optional<size_t> InventoryService::findPlayerIndex(PlayerId player) const noexcept
    {
        const auto found = mPlayerIndices.find(player);
        return found == mPlayerIndices.end() ? std::nullopt : std::optional(found->second);
    }

    size_t InventoryService::actor(PlayerId player) const
    {
        if (const auto index = findPlayerIndex(player)) return *index;
        throw std::invalid_argument("Authenticated player has no native actor binding");
    }

    const InventoryServiceBinding::WorldItems* InventoryService::worldDomain(CellId cell) const
    {
        for (const auto& domain : mBinding.mAreas)
            if (domain.mCell == cell) return &domain;
        return nullptr;
    }

    uint32_t InventoryService::worldIndex(CellId cell) const
    {
        for (size_t i = 0; i < mBinding.mAreas.size(); ++i)
            if (mBinding.mAreas[i].mCell == cell) return static_cast<uint32_t>(i);
        throw std::invalid_argument("Cell outside native world domain");
    }

    bool InventoryService::allowsPlayerMovement(PlayerId player) const
    {
        if (!mBinding.mNavigatingActor) return true;
        const size_t idx = actor(player);
        return mBinding.mCharacters[idx].has_value()
            && mCombat && mCombat->actors[idx][8][2] > 0
            && !hasParalysis(mTimedEffects, idx)
            && !(idx < mCombat->players.size() && mCombat->players[idx].activeArrest.has_value());
    }

    std::optional<CellId> InventoryService::movementCell(CellId current, Position3 position) const
    {
        if (!worldDomain(current)) return {};
        const auto* exterior = current.asExterior();
        if (!exterior) return current;
        constexpr int64_t size = 8192 * 1024;
        const auto grid = [](int64_t value) { return value / size - (value % size < 0); };
        const auto x = grid(position.x()), y = grid(position.y());
        if (x < -32768 || x > 32767 || y < -32768 || y > 32767
            || std::abs(x - exterior->gridX()) > 1 || std::abs(y - exterior->gridY()) > 1) return {};
        return CellId::exterior(exterior->worldspace(), int32_t(x), int32_t(y));
    }

    PlainEquipmentValues InventoryService::cellWorldValues(CellId cell, const EquipmentRuntime::PreparedWorldTransfer* prepared) const
    {
        auto result = mRuntime.worldValues(prepared);
        const auto index = worldIndex(cell);
        std::erase_if(result.mObjects, [&](const auto& object) { return mRuntime.worldCell(object.mRef.mRefNum, prepared) != index; });
        return result;
    }

    ActorSceneWorld InventoryService::collisionWorld(const PlainEquipmentValues& values,
        const std::optional<EquipmentSessionValues::WorldCells>& cells) const
    {
        ActorSceneWorld result;
        const auto domains = mBinding.worldDomains();
        for (const auto* domain : domains)
            if (std::ranges::find(mBinding.mCollisionCells, domain->mCell) != mBinding.mCollisionCells.end())
                for (const auto& [id, ref] : domain->mPlacements) result.placements.push_back(id);
        for (const auto& state : values.mObjects)
        {
            const auto cell = cells ? cells->at(state.mRef.mRefNum) : uint8_t(0);
            if (cell >= domains.size()) throw std::invalid_argument("Collision item cell outside bound domain");
            if (std::ranges::find(mBinding.mCollisionCells, domains[cell]->mCell) != mBinding.mCollisionCells.end())
            {
                result.objects.emplace_back(worldId(state.mRef.mRefNum, *domains[cell]).value(), state);
                result.cells.emplace(result.objects.back().first,
                    mBinding.mEngineCells.at(domains[cell]->mCell));
            }
        }
        return result;
    }

    ActorSceneWorld InventoryService::collisionWorld(const EquipmentRuntime::PreparedWorldTransfer* prepared) const
    {
        return collisionWorld(mRuntime.worldValues(prepared),
            prepared ? mRuntime.preparedWorldCells(*prepared) : mRuntime.mWorldCells);
    }

    std::shared_ptr<InteriorActorScene> InventoryService::prepareCollisionWorld(const ActorSceneWorld& world,
        std::span<const char> image, std::span<const ActorSceneDoor> doors, bool replan) const
    {
        std::vector<DynamicActorBody> bodies;
        for (const auto& body : mBinding.mDynamicActors.bodies) bodies.push_back(body.collision);
        auto fresh = mBinding.mCreateActorSet(bodies);
        if (fresh->fingerprint() != mBinding.mNavigatingActor->fingerprint())
            throw std::invalid_argument("Collision resources changed during world preparation");
        fresh->replaceWorld(world);
        auto removed = world.placements;
        for (const auto& [id, state] : collisionWorld().objects) removed.push_back(id);
        std::erase_if(removed, [&](uint64_t id) {
            return std::ranges::any_of(world.objects, [id](const auto& entry) { return entry.first == id; });
        });
        bindPhysicsPlayers(*fresh, mPlayerFrames, removed);
        auto restored = fresh->prepareRestore(image, doors, removed);
        fresh->install(*restored);
        if (replan) fresh->rebuildTravel();
        return fresh;
    }

    void InventoryService::bindPhysicsPlayers(InteriorActorScene& scene,
        std::span<const PlayerPhysicsState> states, std::span<const uint64_t> removed,
        std::span<const ActorSceneDoor> doorsOverride) const
    {
        if (!mBinding.mBindPhysicsPlayers || states.size() != playerCount())
            throw std::invalid_argument("Player collision factory unavailable");
        std::vector<DynamicActorBody> bodies;
        for (size_t i = 0; i < states.size(); ++i) if (states[i].root)
        {
            const auto& root = *states[i].root;
            const auto& position = root.position();
            auto body = mBinding.mActors[i].mCharacterBody;
            if (!body) throw std::invalid_argument("Player physics requires committed character body");
            const auto cell = mBinding.mEngineCells.find(root.cell());
            if (cell == mBinding.mEngineCells.end()) throw std::invalid_argument("Player physics cell is unbound");
            bodies.push_back({PlayerHullBase + i, mBinding.mActors[i].mBase,
                {float(double(position.x()) / 1024), float(double(position.y()) / 1024), float(double(position.z()) / 1024)},
                float(-double(std::bit_cast<int32_t>(root.orientation().z().value()))
                    / 4294967296.0 * 6.283185307179586), cell->second, body});
        }
        mBinding.mBindPhysicsPlayers(scene, bodies);
        const auto defaultDoors = doorsOverride.empty() ? actorDoorFrames() : std::vector<ActorSceneDoor>{};
        const auto doors = doorsOverride.empty() ? std::span<const ActorSceneDoor>(defaultDoors) : doorsOverride;
        for (size_t i = 0; i < states.size(); ++i) if (states[i].root && !states[i].image.empty())
        {
            auto& player = scene.forPlayer(PlayerHullBase + i);
            auto restored = player.prepareRestore(states[i].image, doors, removed);
            player.install(*restored);
        }
    }

    void InventoryService::synchronizeCells(const CanonicalServerState& players)
    {
        {
            std::vector<CellId> needed;
            for (const auto& session : players.activeSessions())
            {
                const auto* player = players.findPlayer(session.playerId());
                if (player && std::ranges::find(mBinding.mPlayers, player->playerId()) != mBinding.mPlayers.end()
                    && (!mBinding.mNavigatingActor || mBinding.mCharacters[actor(player->playerId())]))
                {
                    const auto cell = player->transform().cell();
                    needed.push_back(cell);
                    if (const auto* ext = cell.asExterior())
                        for (int dy = -1; dy <= 1; ++dy)
                            for (int dx = -1; dx <= 1; ++dx)
                            {
                                const int64_t gx = int64_t(ext->gridX()) + dx;
                                const int64_t gy = int64_t(ext->gridY()) + dy;
                                if (gx >= -32768 && gx <= 32767 && gy >= -32768 && gy <= 32767)
                                    needed.push_back(CellId::exterior(ext->worldspace(), int32_t(gx), int32_t(gy)));
                            }
                }
            }
            if (mBinding.mNavigatingActor)
            {
                for (const auto& flight : mProjectiles) if (flight.cell) needed.push_back(*flight.cell);
                if (mCombat) for (const auto& flight : mCombat->arrows)
                    if (!flight.terminal && flight.cell) needed.push_back(*flight.cell);
            }
            if (!needed.empty()) admitCells(needed);
        }
        std::vector<bool> active(mBinding.mAreas.size());
        for (const auto& session : players.activeSessions())
        {
            const auto* player = players.findPlayer(session.playerId());
            if (player && std::ranges::find(mBinding.mPlayers, player->playerId()) != mBinding.mPlayers.end()
                && (!mBinding.mNavigatingActor || mBinding.mCharacters[actor(player->playerId())])
                && worldDomain(player->transform().cell()))
            {
                const auto cell = player->transform().cell();
                active[worldIndex(cell)] = true;
                if (cell.asExterior())
                    for (size_t i = 0; i < mBinding.mAreas.size(); ++i)
                        if (sharesCellNeighborhood(cell, mBinding.mAreas[i].mCell))
                            active[i] = true;
            }
        }
        if (mBinding.mNavigatingActor)
        {
            for (const auto& flight : mProjectiles) if (flight.cell) active[worldIndex(*flight.cell)] = true;
            if (mCombat) for (const auto& flight : mCombat->arrows)
                if (!flight.terminal && flight.cell) active[worldIndex(*flight.cell)] = true;
        }
        std::vector<bool> geometry = active;
        const bool anyActive = std::ranges::any_of(active, [](bool v) { return v; });
        if (mBinding.mNavigatingActor && mBinding.mGeometryActivity)
        {
            for (size_t i = 0; i < mBinding.mAreas.size(); ++i) if (active[i] && mBinding.mAreas[i].mCell.asExterior())
                for (size_t j = 0; j < mBinding.mAreas.size(); ++j)
                    if (sharesCellNeighborhood(mBinding.mAreas[i].mCell, mBinding.mAreas[j].mCell)) geometry[j] = true;
            if (!anyActive)
                mWarmInteriors.clear();
            else
            {
                // Keep up to 4 recently visited interiors warm in Bullet/Detour
                // while players remain online (0 terrain heightfields; cleared
                // completely on all-disconnect) so entering/exiting buildings is
                // instantaneous instead of rebuilding meshes on every doorway.
                constexpr size_t MaxWarmInteriors = 4;
                for (size_t i = 0; i < mBinding.mAreas.size(); ++i)
                    if (active[i] && mBinding.mAreas[i].mCell.asInterior())
                    {
                        std::erase(mWarmInteriors, i);
                        mWarmInteriors.insert(mWarmInteriors.begin(), i);
                    }
                if (mWarmInteriors.size() > MaxWarmInteriors)
                    mWarmInteriors.resize(MaxWarmInteriors);
                size_t activeGeometryCount = 0;
                for (bool v : geometry) if (v) ++activeGeometryCount;
                for (size_t idx : mWarmInteriors)
                {
                    if (idx < geometry.size() && !geometry[idx] && activeGeometryCount < 96)
                    {
                        geometry[idx] = true;
                        ++activeGeometryCount;
                    }
                }
            }
        }
        const bool areasUnchanged = (active == mActiveAreas);
        const bool geometryUnchanged = (geometry == mActiveGeometry)
            && (!mBinding.mNavigatingActor
                || (anyActive ? mBinding.mNavigatingActor->loaded() : !mBinding.mNavigatingActor->loaded()));
        if (!geometryUnchanged && mBinding.mNavigatingActor)
        {
            if (mBinding.mGeometryActivity)
            {
                const auto doors = actorDoorFrames();
                std::vector<std::span<const char>> activityImages;
                if (const auto* stories = personalState(nullptr))
                    for (const auto& story : *stories)
                    {
                        if (story.activity && !story.activity->actorImage.empty())
                            activityImages.push_back(story.activity->actorImage);
                        for (const auto& foreign : story.foreignStates)
                            if (!foreign.isContainer && foreign.activity && !foreign.activity->actorImage.empty())
                                activityImages.push_back(foreign.activity->actorImage);
                    }
                mBinding.mGeometryActivity(geometry, mBinding.mDynamicActors, collisionWorld(), doors, activityImages);
            }
            else if (mBinding.mNavigationActivity)
                mBinding.mNavigationActivity(anyActive, mBinding.mDynamicActors, collisionWorld());
        }
        if (!areasUnchanged && mBinding.mAreaActivity) mBinding.mAreaActivity(active);
        for (size_t i = 0; i < mAreaDoors.size(); ++i)
            if (!mAreaDoors[i].reports.empty())
                std::erase_if(mAreaDoors[i].reports, [&](const auto& entry) {
                    const auto& report = entry.second;
                    const auto* session = players.findActiveSession(report.session);
                    const auto* player = session ? players.findPlayer(session->playerId()) : nullptr;
                    return !player || session->sessionGeneration() != report.generation
                        || player->transform().cell() != mBinding.mDoors[i].mCell;
                });
        mActiveAreas = std::move(active);
        mActiveGeometry = std::move(geometry);
        if (mCellLastActiveTick.size() < mBinding.mAreas.size())
            mCellLastActiveTick.resize(mBinding.mAreas.size(), mActorTick);
        for (size_t i = 0; i < mBinding.mAreas.size(); ++i)
            if ((i < mActiveAreas.size() && mActiveAreas[i]) || (i < mActiveGeometry.size() && mActiveGeometry[i]))
                mCellLastActiveTick[i] = mActorTick;
        maybeEvictColdCells(false);
    }

    size_t InventoryService::container(std::optional<ContainerId> id) const
    {
        for (size_t i = 0; i < mBinding.mContainers.size(); ++i)
            if (mBinding.mContainers[i].mId == id) return i;
        throw std::invalid_argument("Container is outside the native loaded domain");
    }

    uint32_t InventoryService::interactionReach(PlayerId player, bool telekinesisAllowed) const
    {
        if (!mBinding.mNavigatingActor) return 384 * 1024;
        float magnitude = 0.f;
        for (const auto& effect : mTimedEffects)
            if (effect.actor == actor(player)
                && effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Telekinesis)))
                magnitude += effect.magnitude;
        const float reach = MWMechanics::activationReach(
            float(mRuntime.mStore.get<ESM::GameSetting>().find("iMaxActivateDist")->mValue.getInteger()), magnitude,
            telekinesisAllowed);
        if (!std::isfinite(reach) || reach < 0 || double(reach) * 1024 > UINT32_MAX)
            throw std::invalid_argument("Interaction reach outside wire bounds");
        return uint32_t(reach * 1024);
    }

    bool InventoryService::interactionVisible(const Transform& player, uint64_t object) const
    {
        if (!mBinding.mNavigatingActor) return true;
        const auto center = collisionScene(player.cell()).objectCenter(object);
        if (!center) return false;
        const auto position = player.position();
        return collisionScene(player.cell()).lineOfSightToObject(
            {float(double(position.x()) / 1024), float(double(position.y()) / 1024),
                float(double(position.z()) / 1024) + 64.f}, *center, object);
    }

    void InventoryService::validate(const CanonicalServerState& players, const ServerApp::InventoryCommandBinding& bound) const
    {
        // Desktop positions are fixed-point quanta (1024 per OpenMW unit).
        // V69 uses stock activation reach; older descriptors retain their radius.
        const uint32_t originReach = interactionReach(bound.player(), false);
        const uint32_t ReachQuanta = interactionReach(bound.player(), true);
        if (!bound.current(players)) throw std::invalid_argument("Inventory session binding is no longer current");
        const auto& command = bound.transaction();
        if (mBinding.mNavigatingActor && !mBinding.mCreateActorSet && (command.kind == InventoryTransactionKind::PickupItem
                || command.kind == InventoryTransactionKind::DropItem))
            throw std::invalid_argument("Actor collision world factory is unavailable");
        (void)actor(bound.player());
        if (command.placement && (command.kind != InventoryTransactionKind::DropItem
            || !validDropPlacementView(*command.placement)))
            throw std::invalid_argument("Invalid placement command shape");
        const bool pickup = command.kind == InventoryTransactionKind::PickupItem;
        const bool drop = command.kind == InventoryTransactionKind::DropItem;
        if (pickup || drop)
        {
            const auto* player = players.findPlayer(bound.player());
            const auto* domain = player ? worldDomain(player->transform().cell()) : nullptr;
            if (!domain || !command.stackId || command.containerId || command.slot
                || command.expectedContainerRevision || command.player != bound.player() || command.count == 0
                || command.count > MaximumTransferCount
                || command.expectedInventoryRevision.value() != mWorld.getPtrRegistryRevision()
                || !positionsWithinReach(player->transform().position(), command.interactionOrigin, originReach))
                throw std::invalid_argument("World item command shape, cell or revision invalid");
            if (pickup)
            {
                const auto state = cellWorldValues(player->transform().cell());
                const auto& items = state.mObjects;
                const auto object = std::ranges::find_if(items, [&](const auto& value) {
                    return worldId(value.mRef.mRefNum, *domain) == command.stackId;
                });
                if (object == items.end() || !command.expectedWorldItemRevision
                    || command.expectedWorldItemRevision->value() != mWorld.getPtrRegistryRevision()
                    || command.count != object->mRef.mCount || mItemIds.at(object->mRef.mRefID) != command.prototypeId
                    || !positionsWithinReach(player->transform().position(), worldPosition(object->mRef), ReachQuanta)
                    || !positionsWithinReach(command.interactionOrigin, worldPosition(object->mRef), ReachQuanta))
                    throw std::invalid_argument("World pickup missing, stale or out of reach");
            }
            else
            {
                if (cellWorldValues(player->transform().cell()).mObjects.size() >= MaximumGroundItemBaselineChunkItems)
                    throw std::invalid_argument("Native cell ground-item budget exhausted");
                if (domain->mPlacement && !command.placement)
                    throw std::invalid_argument("Stock drop requires placement view input");
                const auto native = nativeId(*command.stackId);
                const auto item = mWorld.getPtr({native.mIndex, native.mContentFile});
                if (command.expectedWorldItemRevision || item.isEmpty()
                    || item.getContainerStore() != &mRuntime.storage(actor(bound.player()))
                    || mItemIds.at(item.getCellRef().getRefId()) != command.prototypeId)
                    throw std::invalid_argument("World drop ownership or prototype invalid");
                if (hasLockedQuestProvenance(bound.player(), item.getCellRef().getRefId()))
                    throw std::invalid_argument("Quest provenance item rejects world drop");
            }
            return;
        }
        const auto item = command.stackId ? mWorld.getPtr({uint32_t(command.stackId->value()),
            std::bit_cast<int32_t>(uint32_t(command.stackId->value() >> 32))}) : MWWorld::Ptr{};
        const auto prototype = item.isEmpty() ? mItemIds.end() : mItemIds.find(item.getCellRef().getRefId());
        if (prototype == mItemIds.end() || prototype->second != command.prototypeId)
            throw std::invalid_argument("Native stack and item prototype identities disagree");
        if (command.kind == InventoryTransactionKind::EquipItem || command.kind == InventoryTransactionKind::UnequipItem)
        {
            if (command.player != bound.player() || !command.slot || command.count != 1
                || static_cast<unsigned>(*command.slot) >= static_cast<unsigned>(EquipmentSlot::Count)
                || command.containerId || command.expectedContainerRevision || command.expectedWorldItemRevision
                || command.expectedInventoryRevision.value() != mWorld.getPtrRegistryRevision()
                || item.getContainerStore() != &mRuntime.storage(actor(bound.player())))
                throw std::invalid_argument("Native equipment command shape, revision or ownership invalid");
            return;
        }
        const auto sharedIndex = container(command.containerId);
        const auto& shared = mBinding.mContainers[sharedIndex];
        const auto sharedOwner = mRuntime.ownerPtr(sharedIndex + playerCount());
        if (std::ranges::find(mBinding.mScriptedActivations, shared.mId, &InventoryContainerBinding::mId)
                != mBinding.mScriptedActivations.end()
            && !(actorInventory(sharedOwner) && initialCorpse(sharedOwner)))
            throw std::invalid_argument("Scripted activation container rejects inventory transfer");
        if (areaContainerLock(sharedIndex).level)
            throw std::invalid_argument("Locked native container rejects inventory transfer");
        const bool deadActor = combatCorpse(shared.mId.value(), mCombat ? &*mCombat : nullptr);
        const bool activePickpocket = !deadActor && actorInventory(sharedOwner) && !initialCorpse(sharedOwner)
            && command.kind == InventoryTransactionKind::TakeFromContainer
            && mCombat && mCombat->players[actor(bound.player())].pickpocketTarget == shared.mId.value();
        if (actorInventory(sharedOwner) && !initialCorpse(sharedOwner) && !deadActor && !activePickpocket)
            throw std::invalid_argument("Living actor inventory access requires theft/companion services");
        if (activePickpocket)
        {
            const auto& npcVals = mRuntime.installedValues(sharedIndex + playerCount());
            if (std::ranges::find(npcVals.mSlots, item.getCellRef().getRefNum()) != npcVals.mSlots.end())
                throw std::invalid_argument("Equipped items cannot be pickpocketed");
        }
        const auto& player = *players.findPlayer(bound.player());
        const auto revision = mWorld.getPtrRegistryRevision();
        CellId sharedCell = shared.mCell;
        Position3 sharedPosition = shared.mPosition;
        if (deadActor || activePickpocket)
        {
            const auto state = mBinding.mNavigatingActor->forActor(shared.mId.value()).snapshot();
            sharedCell = actorCell(state);
            sharedPosition = Position3(int64_t(std::llround(double(state.mPosition[0]) * 1024)),
                int64_t(std::llround(double(state.mPosition[1]) * 1024)),
                int64_t(std::llround(double(state.mPosition[2]) * 1024)));
        }
        if (command.player != bound.player()
            || !command.stackId || command.slot
            || command.expectedWorldItemRevision || command.count == 0 || command.count > MaximumTransferCount
            || (command.kind == InventoryTransactionKind::TakeAllFromContainer && command.count != 1)
            || command.expectedInventoryRevision.value() != revision || !command.expectedContainerRevision
            || command.expectedContainerRevision->value() != revision
            || (command.kind != InventoryTransactionKind::PutIntoContainer
                && command.kind != InventoryTransactionKind::TakeFromContainer
                && command.kind != InventoryTransactionKind::TakeAllFromContainer)
            || player.transform().cell() != sharedCell
            || !positionsWithinReach(player.transform().position(), sharedPosition, interactionReach(bound.player(), !actorInventory(sharedOwner)))
            || !positionsWithinReach(command.interactionOrigin, sharedPosition, interactionReach(bound.player(), !actorInventory(sharedOwner)))
            || !positionsWithinReach(player.transform().position(), command.interactionOrigin, originReach)
            || (!actorInventory(sharedOwner) && !interactionVisible(player.transform(), shared.mId.value())))
            throw std::invalid_argument("Native container command shape, revision, identity or reach invalid");
        if (command.kind == InventoryTransactionKind::PutIntoContainer
            && hasLockedQuestProvenance(bound.player(), item.getCellRef().getRefId()))
            throw std::invalid_argument("Quest provenance item rejects container transfer");
        if (command.kind == InventoryTransactionKind::PutIntoContainer && !actorInventory(sharedOwner))
        {
            const auto* base = mRuntime.ownerPtr(sharedIndex + playerCount()).get<ESM::Container>()->mBase;
            if (MWWorld::checkContainerPut((base->mFlags & ESM::Container::Organic) != 0,
                    base->mWeight, mRuntime.storage(sharedIndex + playerCount()).getWeight(), item.getClass().getWeight(item), int(command.count))
                != MWWorld::ContainerPutCheck::Allowed)
                throw std::invalid_argument("Native container rejects organic or over-capacity put");
        }
    }

    InventoryService::PreparedCommand InventoryService::prepare(const CanonicalServerState& players,
        const ServerApp::InventoryCommandBinding& bound)
    {
        validate(players, bound); // Bound all external fields before engine allocation.
        const auto index = actor(bound.player());
        const auto& input = bound.transaction();
        const auto sharedIndex = container(input.containerId);
        if (input.kind != InventoryTransactionKind::PutIntoContainer
            && std::ranges::any_of(mBinding.mQuestItemSources, [&](const auto& route) {
                   const auto identity = nativeId(*input.stackId);
                   const auto item = mWorld.getPtr({identity.mIndex, identity.mContentFile});
                   return route.container == input.containerId->value()
                       && (input.kind == InventoryTransactionKind::TakeAllFromContainer
                           || (!item.isEmpty() && route.item == item.getCellRef().getRefId()));
               }))
            throw std::invalid_argument("Quest source requires a receipted acquisition transaction");
        auto command = mRuntime.containerCommand(index, input.kind == InventoryTransactionKind::PutIntoContainer,
            nativeId(*input.stackId), int32_t(input.count), sharedIndex);
        command.mTakeAll = input.kind == InventoryTransactionKind::TakeAllFromContainer;
        const bool openedLivingPickpocket = mCombat
            && mCombat->players[index].pickpocketTarget == mBinding.mContainers[sharedIndex].mId.value();
        const auto openedCorpse = (combatCorpse(mBinding.mContainers[sharedIndex].mId.value(), mCombat ? &*mCombat : nullptr)
                || openedLivingPickpocket)
            ? std::optional(sharedIndex + playerCount()) : std::nullopt;
        return PreparedCommand(bound, mRuntime.prepare({ command.mInitiator }, command, openedCorpse));
    }

    PersistenceResult InventoryService::commit(const CanonicalServerState& players, PreparedCommand& command,
        EquipmentSessionCommitter& durability, std::unique_ptr<const InventoryTransferSuccess>& success,
        EquipmentBytes& bytes)
    {
        validate(players, command.mBinding);
        const auto image = command.image();
        if (image.size() > MaximumNativeInventoryImageBytes)
            throw std::invalid_argument("Native inventory image exceeds canonical record budget");
        auto retained = sealInventory(image);
        EquipmentBytes core(image.begin(), image.end());
        SealedCommitter sealed(durability, retained);
        const auto result = mRuntime.commit(command.mTransfer, sealed, success, bytes);
        if (result == PersistenceResult::Accepted)
        {
            mImage.swap(retained);
            mCoreImage.swap(core);
            retireCommittedEffects();
        }
        return result;
    }

    void InventoryService::retireCommittedEffects() noexcept
    {
        // This service publishes the committed image as baselines. The runtime's
        // diagnostic notifications have no further consumer here; retaining them
        // would turn the per-command bound into a lifetime transfer limit.
        for (size_t owner = 0; owner < mRuntime.ownerCount(); ++owner)
        {
            auto& effects = mRuntime.effects(owner);
            effects.mListener.mCalls = 0;
            effects.mListener.mRemovals.clear();
            effects.mInventoryUpdates = 0;
            effects.mNotifications.clear();
        }
        mConstantReconciled.clear();
    }


    std::unique_ptr<PreparedNativeInventory> InventoryService::prepareDoorActivation(
        const CanonicalServerState& players, const ServerCommandProposal& proposal)
    {
        constexpr uint32_t ReachQuanta = 384 * 1024;
        const auto* input = std::get_if<InteractiveObjectCommandProposal>(&proposal.payload());
        const auto* session = players.findActiveSession(proposal.sessionId());
        const auto* player = session ? players.findPlayer(session->playerId()) : nullptr;
        const bool scoped = player && physicalScope(player->playerId()) != 1;
        // A terminal town outcome can traverse bound, immutable teleport doors.
        // The public door state and the private outcome are both retained.
        if (scoped && !hasTownDeparture(player->playerId())) return {};
        if (input && player && !scoped)
        {
            for (size_t i = 0; i < mBinding.mDoors.size(); ++i)
            {
                const auto& placed = mBinding.mDoors[i];
                if (placed.mId != input->objectId().value()) continue;
                if (session->sessionGeneration() != proposal.sessionGeneration()
                    || proposal.entityPrecondition().entityId() != player->entityId()
                    || proposal.entityPrecondition().expectedAuthorityEpoch() != player->authorityEpoch()
                    || input->kind() != ObjectInteractionKind::Activate || input->requestedKey() || input->requestedTool()
                    || input->expectedInventoryRevision() || input->expectedCombatRevision()
                    || input->expectedRevision().value() != mAreaDoors[i].motion
                    || player->transform().cell() != placed.mCell || input->cell() != placed.mCell
                    || !positionsWithinReach(player->transform().position(), worldPosition(placed.mRef), std::max(ReachQuanta, interactionReach(player->playerId(), true)))
                    || !positionsWithinReach(input->interactionOrigin(), worldPosition(placed.mRef), std::max(ReachQuanta, interactionReach(player->playerId(), true)))
                    || !positionsWithinReach(player->transform().position(), input->interactionOrigin(),
                        interactionReach(player->playerId(), false))
                    || !interactionVisible(player->transform(), placed.mId)) return {};
                try { (void)actor(player->playerId()); return prepareAreaDoor(i, true, players, ServerTick::initial(), 0); }
                catch (const std::invalid_argument&) { return {}; }
            }
        }
        if (mBinding.mTeleportDoors && input && player)
        {
            const auto found = std::ranges::find(*mBinding.mTeleportDoors, input->objectId().value(),
                &InventoryServiceBinding::TeleportDoor::mId);
            if (found != mBinding.mTeleportDoors->end())
            {
                if (inventoryImage().empty() || session->sessionGeneration() != proposal.sessionGeneration()
                    || proposal.entityPrecondition().entityId() != player->entityId()
                    || proposal.entityPrecondition().expectedAuthorityEpoch() != player->authorityEpoch()
                    || input->kind() != ObjectInteractionKind::Activate || input->requestedKey() || input->requestedTool()
                    || input->expectedInventoryRevision() || input->expectedCombatRevision()
                    || input->expectedRevision() != ObjectRevision::initial() || input->cell() != found->mCell
                    || player->transform().cell() != found->mCell
                    || !positionsWithinReach(player->transform().position(), found->mPosition, std::max(ReachQuanta, interactionReach(player->playerId(), false)))
                    || !positionsWithinReach(input->interactionOrigin(), found->mPosition, std::max(ReachQuanta, interactionReach(player->playerId(), false)))
                    || !positionsWithinReach(player->transform().position(), input->interactionOrigin(),
                        interactionReach(player->playerId(), false))) return {};
                try
                {
                    (void)actor(player->playerId());
                    const Transform destination = found->mDestination;
                    if (!worldDomain(destination.cell()))
                        admitCellNeighborhood(destination.cell());
                    return std::make_unique<TeleportTransaction>(*this, destination);
                }
                catch (const std::invalid_argument& error)
                {
                    Log(Debug::Warning) << "Teleport door activation rejected: " << error.what();
                    return {};
                }
            }
        }
        return {};
    }

    void InventoryService::reportDoorObstruction(
        const CanonicalServerState&, const ClientDoorObstruction&, ServerTick)
    {
        // Authoritative player physics owns door contacts directly.
    }

    std::unique_ptr<PreparedNativeInventory> InventoryService::prepareDoorStep(
        const CanonicalServerState& players, ServerTick tick, float seconds)
    {
        if (!std::isfinite(seconds) || seconds <= 0 || seconds > OrdinaryDoor::MaxStepSeconds)
            throw std::invalid_argument("Native door tick outside bounds");
        mDoorStepSeconds = seconds;
        return prepareAreaDoor(0, false, players, tick, seconds);
    }

    std::unique_ptr<PreparedNativeInventory> InventoryService::prepareInventory(
        const CanonicalServerState& players, const ServerCommandProposal& proposal)
    {
        const auto binding = ServerApp::InventoryCommandBinding::fromProposal(players, proposal);
        if (!binding || (physicalScope(binding->player()) != 1 && !hasTownDeparture(binding->player()))) return {};
        try
        {
            const auto& input = binding->transaction();
            if (input.kind == InventoryTransactionKind::TakeFromContainer)
            {
                if (input.stackId && isForeignStackId(*input.stackId))
                    return prepareForeignContainerPickup(players, *binding);
                validate(players, *binding);
                const auto item = mWorld.getPtr({nativeId(*input.stackId).mIndex, nativeId(*input.stackId).mContentFile});
                if (std::ranges::any_of(mBinding.mQuestItemSources, [&](const auto& route) {
                        return route.container == input.containerId->value() && route.item == item.getCellRef().getRefId();
                    }))
                    return prepareQuestItemPickup(players, *binding);
            }
            if (hasStoryEncounters() && !(mBinding.mPersonalScripts)
                && (input.kind == InventoryTransactionKind::DropItem
                    || input.kind == InventoryTransactionKind::PickupItem)) return {};
            // A custom projectile's recoverable state lives on its consumed
            // source stack until contact. Keep that state frozen while flying.
            if (mCombat && std::ranges::any_of(mCombat->arrows, [&](const auto& arrow) {
                    if (arrow.terminal || arrow.casterKind != 1
                        || arrow.caster != binding->player().value()) return false;
                    const auto* ammo = mRuntime.mStore.get<ESM::Weapon>().search(
                        ESM::RefId::stringRefId(arrow.ammoRecord));
                    return ammo && (!ammo->mScript.empty() || !ammo->mEnchant.empty())
                        && ((input.stackId && input.stackId->value() == arrow.ammunition)
                            || ((input.kind == InventoryTransactionKind::EquipItem
                                    || input.kind == InventoryTransactionKind::UnequipItem)
                                && input.slot && (*input.slot == EquipmentSlot::Ammunition
                                    || *input.slot == EquipmentSlot::CarriedRight)));
                })) return {};
            if (input.kind == InventoryTransactionKind::PickupItem || input.kind == InventoryTransactionKind::DropItem)
            {
                validate(players, *binding);
                const auto& origin = players.findPlayer(binding->player())->transform().position();
                ESM::Position position{};
                position.pos[0] = float(double(origin.x()) / 1024);
                position.pos[1] = float(double(origin.y()) / 1024);
                position.pos[2] = float(double(origin.z()) / 1024);
                std::function<ESM::Position(const ESM::ObjectState&)> placement;
                const auto cell = players.findPlayer(binding->player())->transform().cell();
                const auto& domain = *worldDomain(cell);
                const auto world = cellWorldValues(cell);
                if (input.kind == InventoryTransactionKind::DropItem && domain.mPlacement)
                {
                    const auto& transform = players.findPlayer(binding->player())->transform();
                    position.rot[2] = -float(double(transform.orientation().z().value()) / 4294967296.0 * 2 * std::numbers::pi);
                    placement = [&](const ESM::ObjectState& state) {
                        // Query the actual resulting world model (including stock gold piles),
                        // after detached inventory preparation and before image encoding.
                        MWWorld::ManualRef reference(mRuntime.mStore, state.mRef.mRefID);
                        auto ptr = reference.getPtr();
                        ptr.getCellRef() = MWWorld::CellRef(state.mRef);
                        return domain.mPlacement(position, ptr, *input.placement, world.mObjects);
                    };
                }
                auto item = nativeId(*input.stackId);
                std::optional<StagedCrimeTrigger> worldCrime;
                if (input.kind == InventoryTransactionKind::PickupItem)
                    for (const auto& object : world.mObjects)
                        if (worldId(object.mRef.mRefNum, domain) == input.stackId)
                        {
                            item = EquipmentRuntime::ownedId(object.mRef.mRefNum);
                            if (!object.mRef.mOwner.empty() || !object.mRef.mFaction.empty())
                            {
                                const int unitVal = MWWorld::visitInventoryRecord(mRuntime.mStore, object.mRef.mRefID,
                                    [](const auto& rec) { return int(rec.mData.mValue); });
                                worldCrime = StagedCrimeTrigger{ binding->player(), MWMechanics::CrimeOffense::Theft,
                                    object.mRef.mOwner, object.mRef.mFaction, object.mRef.mFactionRank,
                                    object.mRef.mRefID, std::max(0, unitVal), input.count, 0, false, false };
                            }
                        }
                auto prepared = mRuntime.prepareWorldTransfer(actor(binding->player()), item,
                    int(input.count), input.kind == InventoryTransactionKind::PickupItem, position,
                    input.expectedInventoryRevision.value(), placement, worldIndex(cell));
                if (prepared.image().size() > MaximumNativeInventoryImageBytes)
                    throw std::invalid_argument("Native world image exceeds canonical budget");
                return std::make_unique<WorldTransaction>(*this, players, *binding, std::move(prepared), std::move(worldCrime));
            }
            if (input.kind == InventoryTransactionKind::EquipItem || input.kind == InventoryTransactionKind::UnequipItem)
            {
                validate(players, *binding);
                if (mCombat && mCombat->players[actor(binding->player())].werewolf)
                    return {};
                const auto owner = EquipmentRuntime::ownedId(mRuntime.ownerPtr(actor(binding->player())).getCellRef().getRefNum());
                EquipmentCommand command{owner, nativeId(*input.stackId), input.expectedInventoryRevision.value(),
                    input.kind == InventoryTransactionKind::EquipItem ? EquipmentRequestedState::Equipped : EquipmentRequestedState::Unequipped,
                    static_cast<int>(*input.slot)};
                auto prepared = mRuntime.prepare(EquipmentCaller{owner}, command);
                if (prepared.image().size() > MaximumNativeInventoryImageBytes)
                    throw std::invalid_argument("Native equipment image exceeds canonical record budget");
                return std::make_unique<EquipmentTransaction>(*this, players, *binding, std::move(prepared));
            }
            std::optional<StagedCrimeTrigger> containerCrime;
            if ((input.kind == InventoryTransactionKind::TakeFromContainer
                    || input.kind == InventoryTransactionKind::TakeAllFromContainer)
                && input.containerId && input.stackId)
            {
                const size_t sharedIndex = container(input.containerId);
                const auto& shared = mBinding.mContainers[sharedIndex];
                const size_t pIdx = actor(binding->player());
                const auto itemPtr = mWorld.getPtr({ uint32_t(input.stackId->value()),
                    std::bit_cast<int32_t>(uint32_t(input.stackId->value() >> 32)) });
                const ESM::RefId itemId = itemPtr.isEmpty() ? ESM::RefId{} : itemPtr.getCellRef().getRefId();
                const int unitVal = itemId.empty() ? 0 : MWWorld::visitInventoryRecord(mRuntime.mStore, itemId,
                    [](const auto& rec) { return int(rec.mData.mValue); });
                const uint32_t takenCount = input.kind == InventoryTransactionKind::TakeAllFromContainer
                    ? uint32_t(std::max(1, itemPtr.isEmpty() ? 1 : itemPtr.getCellRef().getCount()))
                    : input.count;
                const bool isPickpocket = mCombat && mCombat->players[pIdx].pickpocketTarget == shared.mId.value();
                const bool isEvidence = Misc::StringUtils::ciEqual(shared.mBase.getRefIdString(), "stolen_goods");
                if (isPickpocket)
                {
                    const auto* npcRec = mRuntime.mStore.get<ESM::NPC>().search(shared.mBase);
                    containerCrime = StagedCrimeTrigger{ binding->player(), MWMechanics::CrimeOffense::Pickpocket,
                        shared.mBase, npcRec ? npcRec->mFaction : ESM::RefId{}, 0,
                        itemId, std::max(0, unitVal), takenCount, shared.mId.value(), true, false };
                }
                else if (isEvidence || (shared.mPlacement
                    && (!shared.mPlacement->mOwner.empty() || !shared.mPlacement->mFaction.empty())))
                {
                    containerCrime = StagedCrimeTrigger{ binding->player(), MWMechanics::CrimeOffense::Theft,
                        shared.mPlacement ? shared.mPlacement->mOwner : ESM::RefId{},
                        shared.mPlacement ? shared.mPlacement->mFaction : ESM::RefId{},
                        shared.mPlacement ? shared.mPlacement->mFactionRank : 0,
                        itemId, std::max(0, unitVal), takenCount, 0, false, isEvidence };
                }
            }
            return std::make_unique<Transaction>(*this, players, prepare(players, *binding), std::move(containerCrime));
        }
        catch (const std::invalid_argument& error)
        {
            // Bound diagnostics; no credentials or complete input/source dumps.
            std::fprintf(stderr, "Native inventory rejected: player=%llu kind=%u stack=%llu revision=%llu reason=%.200s\n",
                static_cast<unsigned long long>(binding->player().value()), unsigned(binding->transaction().kind),
                static_cast<unsigned long long>(binding->transaction().stackId ? binding->transaction().stackId->value() : 0),
                static_cast<unsigned long long>(binding->transaction().expectedInventoryRevision.value()), error.what());
            return {};
        }
    }


    InventoryService::MagicCasterContext InventoryService::magicCaster(size_t index) const
    {
        const size_t players = playerCount();
        if (index < players) return {index, index, {mBinding.mPlayers[index].value(),
            1u, mCombat->playerLives[index].generation}};
        const auto owner = combatOwner(index);
        const auto life = index == players ? &*mLife : &mNeighborLives.at(index - (players + 1));
        return {index, owner, {mCombat->npcPlacements.empty() ? mBinding.mNavigatingActor->actorId()
                    : mCombat->npcPlacements.at(index - players),
            2u, life->generation}};
    }

    bool InventoryService::combatCorpse(uint64_t placement, const ActorCampaignCombat* combat) const
    {
        if (!combat) return false;
        const size_t players = playerCount();
        const auto found = std::ranges::find(combat->npcPlacements, placement);
        const size_t index = found != combat->npcPlacements.end()
            ? size_t(found - combat->npcPlacements.begin()) + players
            : mBinding.mNavigatingActor && placement == mBinding.mNavigatingActor->actorId() ? players : SIZE_MAX;
        return index < combat->actors.size() && combat->actors[index][8][2] <= 0;
    }

    size_t InventoryService::combatOwner(size_t index) const
    {
        const size_t players = playerCount();
        if (index < players) return index;
        if (!mCombat || index >= mCombat->actors.size() || !mBinding.mNavigatingActor)
            throw std::invalid_argument("Native combat owner index invalid");
        if (index == players) return mCombatNpcOwner;
        const auto placement = mCombat->npcPlacements.at(index - players);
        const auto found = std::ranges::find_if(mBinding.mContainers, [placement](const auto& owner) {
            return owner.mId.value() == placement;
        });
        if (found == mBinding.mContainers.end())
            throw std::invalid_argument("Native combat placement has no inventory owner");
        return size_t(found - mBinding.mContainers.begin()) + players;
    }


    std::unique_ptr<PreparedNativeInventory> InventoryService::prepareMagicUse(
        const CanonicalServerState& players, const ServerCommandProposal& proposal, ServerTick tick)
    {
        if (!mCombat || !mBinding.mNavigatingActor) return {};
        const auto* input = std::get_if<MagicUseCommandProposal>(&proposal.payload());
        if (!input) return {};
        const auto& use = input->command();
        if (use.targetKind == MagicUseTargetKind::Player)
        {
            const auto target = PlayerId::fromValue(use.targetId);
            if (!target || (physicalScope(*target) != 1 && !hasTownDeparture(*target))) return {};
        }
        const auto* session = players.findActiveSession(proposal.sessionId());
        if (session && physicalScope(session->playerId()) != 1 && !hasTownDeparture(session->playerId())) return {};
        if (session && use.targetKind == MagicUseTargetKind::Actor && isDepartedActorFor(session->playerId(), use.targetId))
            return {};
        const auto* player = session ? players.findPlayer(session->playerId()) : nullptr;
        const size_t playersCount = playerCount();
        std::optional<size_t> npcTarget;
        if (use.targetKind == MagicUseTargetKind::Actor && mBinding.mNavigatingActor)
        {
            const auto found = std::ranges::find(mCombat->npcPlacements, use.targetId);
            if (found != mCombat->npcPlacements.end())
                npcTarget = size_t(found - mCombat->npcPlacements.begin()) + playersCount;
            else if (use.targetId == mBinding.mNavigatingActor->actorId()) npcTarget = playersCount;
        }
        if (npcTarget == playersCount && player && !sourceOpportunityAllows(player->playerId().value())) return {};
        const ActorCampaignLife* targetLife = npcTarget == playersCount ? (mLife ? &*mLife : nullptr)
            : npcTarget && *npcTarget > playersCount && *npcTarget - (playersCount + 1) < mNeighborLives.size()
                ? &mNeighborLives[*npcTarget - (playersCount + 1)] : nullptr;
        const auto doorTarget = std::ranges::find(mBinding.mDoors, use.targetId,
            &InventoryServiceBinding::OrdinaryDoorPlacement::mId);
        const auto containerTarget = std::ranges::find_if(mBinding.mContainers, [&](const auto& value) {
            return value.mId.value() == use.targetId && value.mPlacement
                && mRuntime.mStore.get<ESM::Container>().search(value.mBase);
        });
        const bool objectTarget = use.targetKind == MagicUseTargetKind::Door
            || use.targetKind == MagicUseTargetKind::Container;
        const bool validDoor = use.targetKind == MagicUseTargetKind::Door && player
            && doorTarget != mBinding.mDoors.end()
            && sharesGameplayArea(player->transform().cell(), doorTarget->mCell)
            && mActiveAreas.size() > worldIndex(doorTarget->mCell)
            && mActiveAreas[worldIndex(doorTarget->mCell)]
            && use.expectedTargetRevision.value()
                == doorContactRevision(*mAreaDoors[size_t(doorTarget - mBinding.mDoors.begin())].state)
            && [&] {
                const auto& position = player->transform().position();
                const std::array<float, 3> origin{float(double(position.x()) / 1024),
                    float(double(position.y()) / 1024), float(double(position.z()) / 1024) + 64.f};
                const auto& door = *mAreaDoors[size_t(doorTarget - mBinding.mDoors.begin())].state;
                const std::array<float, 3> endpoint{door.mPosition.pos[0], door.mPosition.pos[1],
                    door.mPosition.pos[2] + 64.f};
                const float reach = true ? 2048.f : mRuntime.mStore.get<ESM::GameSetting>()
                    .find("fCombatDistance")->mValue.getFloat();
                float distance = 0;
                for (size_t axis = 0; axis < 3; ++axis)
                    distance += (origin[axis] - endpoint[axis]) * (origin[axis] - endpoint[axis]);
                return distance <= reach * reach
                    && collisionScene(player->transform().cell()).lineOfSightToDoor(origin, endpoint, use.targetId);
            }();
        const bool validContainer = use.targetKind == MagicUseTargetKind::Container && player
            && containerTarget != mBinding.mContainers.end()
            && sharesGameplayArea(player->transform().cell(), containerTarget->mCell)
            && mActiveAreas.size() > worldIndex(containerTarget->mCell)
            && mActiveAreas[worldIndex(containerTarget->mCell)]
            && use.expectedTargetRevision.value()
                == areaContainerLock(size_t(containerTarget - mBinding.mContainers.begin())).revision
            && [&] {
                const auto& position = player->transform().position();
                const std::array<float, 3> origin{float(double(position.x()) / 1024),
                    float(double(position.y()) / 1024), float(double(position.z()) / 1024) + 64.f};
                const auto& ref = *containerTarget->mPlacement;
                const std::array<float, 3> endpoint{ref.mPos.pos[0], ref.mPos.pos[1], ref.mPos.pos[2] + 64.f};
                const float reach = true ? 2048.f : mRuntime.mStore.get<ESM::GameSetting>()
                    .find("fCombatDistance")->mValue.getFloat();
                float distance = 0;
                for (size_t axis = 0; axis < 3; ++axis)
                    distance += (origin[axis] - endpoint[axis]) * (origin[axis] - endpoint[axis]);
                return distance <= reach * reach && collisionScene(player->transform().cell()).lineOfSight(origin, endpoint);
            }();
        if (!player || session->sessionGeneration() != proposal.sessionGeneration()
            || use.sessionId != proposal.sessionId() || use.sessionGeneration != proposal.sessionGeneration()
            || std::ranges::find(mBinding.mPlayers, player->playerId()) == mBinding.mPlayers.end()
            || (mCombat->players[actor(player->playerId())].werewolf)
            || (player->transform().cell() != actorCell(mBinding.mNavigatingActor->snapshot())
                && !worldDomain(player->transform().cell()))
            || ((mCombat->playerCasts[actor(player->playerId())]
                || (mCombat->swings[actor(player->playerId())] && mCombat->swings[actor(player->playerId())]->pending())))
            || hasParalysis(mTimedEffects, actor(player->playerId()))
            || (mCombat->knockedDown[actor(player->playerId())])
            || (mCombat->hitRecoveryTicks[actor(player->playerId())])
            || (use.sourceKind != MagicUseSourceKind::Spell
                && (use.sourceKind != MagicUseSourceKind::EnchantedItem))
            || !use.sourceId || (!use.commandId.value())
            || (true
                ? ((use.targetKind != MagicUseTargetKind::Self && !objectTarget
                        && mProjectiles.size() >= MaximumActorProjectiles)
                    || std::ranges::any_of(mProjectiles, [&](const auto& pending) {
                        return pending.caster == player->playerId().value()
                            && ((pending.casterKind == 1 && pending.casterLife == mCombat->playerLives[actor(player->playerId())].generation))
                            && pending.commandId == use.commandId.value();
                    }))
                : !mProjectiles.empty())
            || (use.targetKind != MagicUseTargetKind::Self
                && (!mLife
                    || (use.targetKind == MagicUseTargetKind::Actor
                        ? (!targetLife || targetLife->respawnTick || mCombat->actors[*npcTarget][8][2] <= 0
                            || use.sourceServerTick.value() < targetLife->bornTick
                            || use.expectedTargetRevision.value() < targetLife->bornTick)
                        : (objectTarget ? !(validDoor || validContainer)
                            : (use.targetKind != MagicUseTargetKind::Player
                            || use.targetId == player->playerId().value()
                            || std::ranges::none_of(mBinding.mPlayers, [&](PlayerId id) {
                                const auto* target = players.findPlayer(id);
                                return id.value() == use.targetId && target
                                    && sharesGameplayArea(target->transform().cell(), player->transform().cell())
                                    && std::ranges::any_of(players.activeSessions(), [&](const auto& active) {
                                        return active.playerId() == id;
                                    }) && mCombat->actors[actor(id)][8][2] > 0;
                            }))))))
            || (use.targetKind == MagicUseTargetKind::Self && use.targetId)
            || use.sourceServerTick.value() > tick.value()
            || tick.value() - use.sourceServerTick.value() > 64
            || (use.targetKind == MagicUseTargetKind::Self
                && use.expectedCasterRevision != use.expectedTargetRevision)
            || use.expectedCasterRevision.value() > tick.value()
            || (!objectTarget
                && use.expectedTargetRevision.value() > tick.value())
            || ((use.sourceServerTick.value() < mCombat->playerLives[actor(player->playerId())].bornTick
                || use.expectedCasterRevision.value() < mCombat->playerLives[actor(player->playerId())].bornTick
                || (use.targetKind == MagicUseTargetKind::Player && std::ranges::any_of(mBinding.mPlayers,
                    [&](PlayerId target) { return target.value() == use.targetId
                        && (use.sourceServerTick.value() < mCombat->playerLives[actor(target)].bornTick
                            || use.expectedTargetRevision.value() < mCombat->playerLives[actor(target)].bornTick); }))))
            || mCombat->actors[actor(player->playerId())][8][2] <= 0)
            return {};
        if (use.sourceKind == MagicUseSourceKind::EnchantedItem
            && use.expectedInventoryRevision.value() != mWorld.getPtrRegistryRevision()) return {};
        auto prepared = preparePlayerMagicSource(player->playerId(), use, *mCombat, mTimedEffects);
        if (prepared && objectTarget && !prepared->spell.effects.hasRange(ESM::RT_Target))
        {
            const auto& position = player->transform().position();
            const auto endpoint = validDoor ? doorTarget->mRef.mPos : containerTarget->mPlacement->mPos;
            float distance = 0;
            const std::array<float, 3> origin{float(double(position.x()) / 1024),
                float(double(position.y()) / 1024), float(double(position.z()) / 1024)};
            for (size_t axis = 0; axis < 3; ++axis) distance += std::pow(origin[axis] - endpoint.pos[axis], 2);
            const float reach = mRuntime.mStore.get<ESM::GameSetting>().find("fCombatDistance")->mValue.getFloat();
            if (distance > reach * reach) return {};
        }
        if (!true && player->transform().cell() != actorCell(mBinding.mNavigatingActor->snapshot())
            && (!prepared || !playerTravelEffects(prepared->spell.effects))) return {};
        return prepared;
    }

    std::unique_ptr<InventoryService::SpellTransaction> InventoryService::preparePlayerMagicSource(
        PlayerId player, const ClientMagicUseCommand& use, const ActorCampaignCombat& combat,
        std::span<const ActorCampaignTimedEffect> effectsState, const PreparedNativeInventory* inventory)
    {
        const bool objectTarget = use.targetKind == MagicUseTargetKind::Door
            || use.targetKind == MagicUseTargetKind::Container;
        const auto acceptsObjectTarget = [&](const PreparedInstantEffects& effects) {
            const auto objectEffect = [](const ESM::ENAMstruct& effect) {
                return effect.mEffectID == ESM::MagicEffect::Lock
                    || effect.mEffectID == ESM::MagicEffect::Open;
            };
            if (!true && std::ranges::any_of(effects.effects, [](const auto& effect) {
                    return effect.mEffectID == ESM::MagicEffect::Telekinesis || effect.mEffectID == ESM::MagicEffect::Soultrap
                        || effect.mEffectID == ESM::MagicEffect::DivineIntervention
                        || effect.mEffectID == ESM::MagicEffect::AlmsiviIntervention;
                })) return false;
            if (use.targetKind == MagicUseTargetKind::Door || use.targetKind == MagicUseTargetKind::Container)
                return true || std::ranges::any_of(effects.effects, [&](const auto& effect) {
                    return objectEffect(effect) && (effect.mRange == ESM::RT_Touch
                        || (effect.mRange == ESM::RT_Target));
                }) && (true || (effects.effects.size() == 1
                    && effects.effects.front().mRange == ESM::RT_Touch
                    && effects.effects.front().mArea == 0 && effects.effects.front().mDuration == 0));
            // Stock ignores Lock/Open on actors and travel on non-players;
            // other ordinals in the same source must still execute.
            return true || std::ranges::none_of(effects.effects, objectEffect);
        };
        if (use.sourceKind == MagicUseSourceKind::EnchantedItem)
        {
            const auto context = magicCaster(actor(player));
            const auto values = combatEquipmentValues(context.combatIndex, inventory);
            const auto item = std::ranges::find_if(values.mObjects, [&](const auto& object) {
                return object.mRef.mCount > 0 && wireId(object.mRef.mRefNum).value() == use.sourceId;
            });
            if (item == values.mObjects.end()) return {};
            MWWorld::ManualRef reference(mRuntime.mStore, item->mRef.mRefID);
            auto ptr = reference.getPtr();
            const auto enchantId = ptr.getClass().getEnchantment(ptr);
            const auto* enchantment = enchantId.empty() ? nullptr : mRuntime.mStore.get<ESM::Enchantment>().search(enchantId);
            if (!enchantment || (enchantment->mData.mType != ESM::Enchantment::WhenUsed
                    && enchantment->mData.mType != ESM::Enchantment::CastOnce)) return {};
            const uint64_t effectSource = spellRecordId(enchantId);
            if (!effectSource || enchantmentBySource(mRuntime.mStore, effectSource) != enchantment) return {};
            const auto caster = loadCombatStats(mRuntime.mStore, combat.actors[context.combatIndex],
                effectsState, context.combatIndex, CombatPlayerCount{playerCount()});
            auto prepared = prepareEnchantmentCast(*enchantment, caster, item->mRef.mEnchantmentCharge, mRuntime.mStore,
                true);
            if (!prepared || !prepared->affordable || !acceptsObjectTarget(prepared->effects)) return {};
            const auto& effects = prepared->effects;
            if (std::ranges::any_of(effects.effects,
                    [&](const auto& effect) { return (!true && (!effect.mAttribute.empty() || !effect.mSkill.empty()))
                        || (effect.mArea != 0 && ((!true && effect.mRange != ESM::RT_Target))); })
                || (!true && std::ranges::any_of(effects.effects,
                    [](const auto& effect) { return effect.mDuration != 0; }))
                || (use.targetKind == MagicUseTargetKind::Self
                    ? (!true ? !effects.onlyRange(ESM::RT_Self) : (!true && effects.hasRange(ESM::RT_Target)))
                    : (!effects.hasRange(ESM::RT_Target) && !(effects.hasRange(ESM::RT_Touch)))
                        || (!true && effects.hasRange(ESM::RT_Touch)))) return {};
            // CastOnce consumes one item; its pending effects retain record identity.
            if (prepared->consume && !ptr.getClass().getScript(ptr).empty()) return {};
            return std::make_unique<SpellTransaction>(use, player,
                PreparedInstantSpell{0, std::move(prepared->effects)},
                ItemCharge{context.inventoryOwner, item->mRef.mRefNum, item->mRef.mEnchantmentCharge,
                    prepared->chargeAfter, prepared->consume}, effectSource, combat.playerLives[actor(player)].generation);
        }
        const auto& known = actorSpells(mRuntime.ownerPtr(actor(player)), &mRuntime.mStore).mList;
        const ESM::Spell* selected = nullptr;
        for (const auto& id : known)
            if (!id.empty() && spellRecordId(id) == use.sourceId)
            {
                if (selected) return {}; // Hash collision cannot grant another spell.
                selected = mRuntime.mStore.get<ESM::Spell>().search(id);
            }
        if (!selected) return {};
        auto prepared = prepareInstantSpell(*selected, mRuntime.mStore, true, true);
        if (!prepared || (selected->mData.mType == ESM::Spell::ST_Power
                && std::ranges::any_of(combat.powers, [&](const auto& power) { return power.actor == actor(player) && power.source == use.sourceId; }))
            || !acceptsObjectTarget(prepared->effects)
            || std::ranges::any_of(prepared->effects.effects,
                [&](const auto& effect) { return (!true && (!effect.mAttribute.empty() || !effect.mSkill.empty()))
                    || (effect.mArea != 0 && ((!true && effect.mRange != ESM::RT_Target))); })
            || (!true && std::ranges::any_of(prepared->effects.effects,
                [](const auto& effect) { return effect.mDuration != 0; }))
            || (use.targetKind == MagicUseTargetKind::Self
                ? (!true ? !prepared->effects.onlyRange(ESM::RT_Self) : (!true && prepared->effects.hasRange(ESM::RT_Target)))
                : (!prepared->effects.hasRange(ESM::RT_Target) && !(prepared->effects.hasRange(ESM::RT_Touch)))
                    || (!true && prepared->effects.hasRange(ESM::RT_Touch)))
            || combat.actors[actor(player)][9][2] < prepared->cost) return {};
        return std::make_unique<SpellTransaction>(use, player, std::move(*prepared), std::nullopt, 0, combat.playerLives[actor(player)].generation);
    }

    bool InventoryService::appendMagicUse(const CanonicalServerState& players,
        const ServerCommandProposal& proposal, ServerTick tick, PreparedNativeInventory& candidate)
    {
        auto* firstSpell = dynamic_cast<SpellTransaction*>(&candidate);
        auto* firstAttack = dynamic_cast<AttackTransaction*>(&candidate);
        if (!firstSpell && !firstAttack) return false;
        auto next = prepareMagicUse(players, proposal, tick);
        auto* second = dynamic_cast<SpellTransaction*>(next.get());
        if (!second) return false;
        size_t projectiles = mProjectiles.size() + size_t(second->spell.effects.hasRange(ESM::RT_Target));
        const auto* attackChain = firstAttack ? firstAttack : firstSpell->concurrentAttacks.get();
        for (const auto* attack = attackChain; attack; attack = attack->concurrent.get())
            if (attack->attacker == second->caster) return false;
        SpellTransaction* head = firstSpell ? firstSpell : firstAttack->concurrentSpells.get();
        if (!head)
        {
            if (projectiles > MaximumActorProjectiles) return false;
            firstAttack->concurrentSpells.reset(static_cast<SpellTransaction*>(next.release()));
            return true;
        }
        auto* tail = head;
        for (;;)
        {
            if (tail->caster == second->caster) return false;
            projectiles += size_t(tail->spell.effects.hasRange(ESM::RT_Target));
            if (!tail->concurrent) break;
            tail = tail->concurrent.get();
        }
        if (projectiles > MaximumActorProjectiles) return false;
        tail->concurrent.reset(static_cast<SpellTransaction*>(next.release()));
        return true;
    }

    bool InventoryService::appendMeleeAttack(const CanonicalServerState& players,
        const ServerCommandProposal& proposal, ServerTick tick, PreparedNativeInventory& candidate)
    {
        auto* firstAttack = dynamic_cast<AttackTransaction*>(&candidate);
        auto* firstSpell = dynamic_cast<SpellTransaction*>(&candidate);
        if (!firstAttack && !firstSpell) return false;
        auto next = prepareMeleeAttack(players, proposal, tick);
        auto* second = dynamic_cast<AttackTransaction*>(next.get());
        if (!second) return false;
        const auto* spellChain = firstSpell ? firstSpell : firstAttack->concurrentSpells.get();
        for (const auto* cast = spellChain; cast; cast = cast->concurrent.get())
            if (cast->caster == second->attacker) return false;
        size_t arrows = (mCombat ? mCombat->arrows.size() : 0) + size_t(second->attack.aimPoint.has_value());
        AttackTransaction* head = firstAttack ? firstAttack : firstSpell->concurrentAttacks.get();
        if (!head)
        {
            if (arrows > MaximumActorProjectiles) return false;
            firstSpell->concurrentAttacks.reset(static_cast<AttackTransaction*>(next.release()));
            return true;
        }
        auto* tail = head;
        for (;;)
        {
            if (tail->attacker == second->attacker) return false;
            arrows += size_t(tail->attack.aimPoint.has_value());
            if (!tail->concurrent) break;
            tail = tail->concurrent.get();
        }
        if (arrows > MaximumActorProjectiles) return false;
        tail->concurrent.reset(static_cast<AttackTransaction*>(next.release()));
        return true;
    }

    std::unique_ptr<PreparedNativeInventory> InventoryService::prepareMeleeAttack(
        const CanonicalServerState& players, const ServerCommandProposal& proposal, ServerTick tick)
    try
    {
        if (!mCombat || !mBinding.mNavigatingActor) return {};
        const auto* input = std::get_if<MeleeAttackCommandProposal>(&proposal.payload());
        if (!input) return {};
        const auto& attack = input->command();
        const auto* session = players.findActiveSession(proposal.sessionId());
        if (session && physicalScope(session->playerId()) != 1 && !hasTownDeparture(session->playerId())) return {};
        if (session && attack.targetActorId && isDepartedActorFor(session->playerId(), attack.targetActorId->value()))
            return {};
        const auto* player = session ? players.findPlayer(session->playerId()) : nullptr;
        if (!player || session->sessionGeneration() != proposal.sessionGeneration()
            || attack.sessionId != proposal.sessionId() || attack.sessionGeneration != proposal.sessionGeneration()
            || std::ranges::find(mBinding.mPlayers, player->playerId()) == mBinding.mPlayers.end()
            || (attack.targetActorId && attack.targetPlayerId)
            || (attack.attackType != MeleeAttackType::Chop && attack.attackType != MeleeAttackType::Slash
                && attack.attackType != MeleeAttackType::Thrust)
            || !std::isfinite(attack.attackStrength) || attack.attackStrength < 0 || attack.attackStrength > 1
            || (tick.value() <= mActorTick)
            || attack.sourceServerTick.value() > tick.value()
            || tick.value() - attack.sourceServerTick.value() > PhysicalAttackRetryTicks)
            return {};
        const size_t owner = actor(player->playerId());
        if ((mCombat->actors[owner][8][2] <= 0
            || attack.sourceServerTick.value() < mCombat->playerLives[owner].bornTick
            || attack.expectedAttackerRevision.value() < mCombat->playerLives[owner].bornTick)) return {};
        const size_t playersCount = playerCount();
        std::optional<size_t> targetIndex;
        if (attack.targetPlayerId)
        {
            const auto found = std::ranges::find(mBinding.mPlayers, *attack.targetPlayerId);
            if (found == mBinding.mPlayers.end()) return {};
            const size_t victimIdx = size_t(found - mBinding.mPlayers.begin());
            if (victimIdx == owner) return {};
            const auto* defenderPlayer = players.findPlayer(*attack.targetPlayerId);
            if (!defenderPlayer || std::ranges::none_of(players.activeSessions(),
                    [&](const auto& active) { return active.playerId() == *attack.targetPlayerId; }))
                return {};
            const bool attackerShared = physicalScope(player->playerId()) == 1
                || hasTownDeparture(player->playerId());
            const bool defenderShared = physicalScope(*attack.targetPlayerId) == 1
                || hasTownDeparture(*attack.targetPlayerId);
            if (!((attackerShared && defenderShared)
                    || physicalScope(player->playerId()) == physicalScope(*attack.targetPlayerId)))
                return {};
            if (!sharesGameplayArea(player->transform().cell(), defenderPlayer->transform().cell()))
                return {};
            const auto& defenderLife = mCombat->playerLives[victimIdx];
            if (attack.sourceServerTick.value() < defenderLife.bornTick
                || attack.expectedTargetRevision.value() < defenderLife.bornTick
                || defenderLife.respawnTick)
                return {};
            targetIndex = victimIdx;
        }
        if (attack.targetActorId && attack.targetActorId->value() == mBinding.mNavigatingActor->actorId())
            targetIndex = playersCount;
        if (!targetIndex && attack.targetActorId)
        {
            const auto neighbors = mBinding.mNavigatingActor->neighborSnapshots();
            const auto found = std::ranges::find(neighbors, attack.targetActorId->value(),
                &ActorSceneSnapshot::mActor);
            if (found != neighbors.end()) targetIndex = size_t(found - neighbors.begin()) + playersCount + 1;
        }
        if (attack.targetActorId && !targetIndex) return {};
        if (targetIndex == playersCount && !sourceOpportunityAllows(player->playerId().value())) return {};
        if (targetIndex && *targetIndex >= playersCount && ([&] {
                const auto& life = *targetIndex == playersCount ? *mLife : mNeighborLives.at(*targetIndex - (playersCount + 1));
                return attack.sourceServerTick.value() < life.bornTick
                    || attack.expectedTargetRevision.value() < life.bornTick || life.respawnTick;
            }()))
            return {};
        if (std::ranges::any_of(mCombat->arrows, [&](const auto& arrow) {
                return arrow.caster == player->playerId().value() && arrow.command == attack.commandId.value();
            })) return {};
        if (mBinding.mPlayerMelee[owner] && (mCombat->hitRecoveryTicks[owner]
                || (mCombat->playerCasts[owner])
                || (mCombat->swings[owner] && (mCombat->swings[owner]->pending()
                    || mCombat->swings[owner]->command == attack.commandId.value())))) return {};
        if (mCombat->actors[owner][8][2] <= 0 || (targetIndex && mCombat->actors[*targetIndex][8][2] <= 0)
            || hasParalysis(mTimedEffects, owner)
            || (mCombat->knockedDown[owner]))
            return {};
        const auto held = mRuntime.equippedWeaponCondition(owner);
        if (targetIndex && *targetIndex >= playersCount)
        {
            if (!sharesGameplayArea(player->transform().cell(), actorCell(*targetIndex == playersCount
                    ? mBinding.mNavigatingActor->snapshot()
                    : mBinding.mNavigatingActor->neighborSnapshots().at(*targetIndex - (playersCount + 1)))))
                return {};
        }
        else if (!targetIndex && !worldDomain(player->transform().cell()))
            return {};
        const ESM::Weapon* weapon = nullptr;
        {
            const auto values = mRuntime.installedValues(owner);
            const auto rightSlot = values.mSlots[MWWorld::InventoryStore::Slot_CarriedRight];
            if (rightSlot.isSet() && !held)
                return {}; // Non-weapon tool (e.g. Lockpick or Probe) equipped in right hand.
            if (held)
            {
                const auto item = std::ranges::find(values.mObjects, held->mItem,
                    [](const auto& object) { return object.mRef.mRefNum; });
                if (item == values.mObjects.end() || mRuntime.mStore.find(item->mRef.mRefID) != ESM::Weapon::sRecordId)
                    return {};
                weapon = mRuntime.mStore.get<ESM::Weapon>().find(item->mRef.mRefID);
            }
        }
        if (held && held->mCondition <= 0
            && (!true
                || (MWMechanics::getWeaponType(weapon->mData.mType)->mFlags & ESM::WeaponType::HasHealth))) return {};
        const bool bow = rangedWeapon(weapon, true);
        if (!targetIndex && !bow && !mBinding.mPlayerMelee[owner]) return {};
        if ((bow != attack.aimPoint.has_value())) return {};
        if (bow && (!attack.commandId.value()
                || mCombat->arrows.size() >= MaximumActorProjectiles
                || !equippedAmmunition(mRuntime.installedValues(owner), mRuntime.mStore, *weapon,
                    mBinding))) return {};
        if (mBinding.mPlayerMelee[owner])
        {
            const std::array<std::string_view, 3> directions{"chop", "slash", "thrust"};
            (void)mBinding.mPlayerMelee[owner](weapon, directions[size_t(attack.attackType)]);
        }
        const auto& position = player->transform().position();
        const osg::Vec3f origin(float(double(position.x()) / 1024), float(double(position.y()) / 1024),
            float(double(position.z()) / 1024));
        if (attack.aimPoint)
        {
            const auto& aim = *attack.aimPoint;
            if (std::ranges::any_of(aim, [](float v) { return !std::isfinite(v) || std::abs(v) > 10'000'000.f; }))
                return {};
            const osg::Vec3f direction(aim[0] - origin.x(), aim[1] - origin.y(), aim[2] - origin.z() - 110.f);
            if (!std::isfinite(direction.length2()) || direction.length2() < 1.f
                || direction.length2() > 16384.f * 16384.f) return {};
        }
        if (!bow && targetIndex)
        {
            osg::Vec3f target;
            float targetHull = 0.f;
            if (*targetIndex < playersCount)
            {
                const auto* defenderPlayer = players.findPlayer(mBinding.mPlayers[*targetIndex]);
                if (!defenderPlayer) return {};
                const auto& defenderPos = defenderPlayer->transform().position();
                target = osg::Vec3f(float(double(defenderPos.x()) / 1024),
                    float(double(defenderPos.y()) / 1024), float(double(defenderPos.z()) / 1024));
                targetHull = mBinding.mNavigatingActor->hasPlayer(PlayerHullBase + *targetIndex)
                    ? mBinding.mNavigatingActor->forPlayer(PlayerHullBase + *targetIndex).selectedActorHalfExtentY() : 0.f;
            }
            else
            {
                const auto scene = *targetIndex == playersCount ? mBinding.mNavigatingActor->snapshot()
                    : mBinding.mNavigatingActor->neighborSnapshots().at(*targetIndex - (playersCount + 1));
                target = osg::Vec3f(scene.mPosition[0], scene.mPosition[1], scene.mPosition[2]);
                targetHull = mBinding.mNavigatingActor->forActor(scene.mActor).selectedActorHalfExtentY();
            }
            const float playerHull = mBinding.mNavigatingActor->hasPlayer(PlayerHullBase + owner)
                ? mBinding.mNavigatingActor->forPlayer(PlayerHullBase + owner).selectedActorHalfExtentY() : 0.f;
            if (!MWMechanics::isInMeleeReach(origin, target, playerHull, targetHull,
                    MWMechanics::getMeleeWeaponReach(mRuntime.mStore, weapon, true)))
                return {};
        }
        return std::make_unique<AttackTransaction>(attack, player->playerId(), mCombat->playerLives[actor(player->playerId())].generation);
    }
    catch (const std::invalid_argument&) { return {}; }

    std::span<const std::byte> InventoryService::inventoryImage() const noexcept
    {
        return mRuntime.mFailedClosed || mRuntime.mRestartActor ? std::span<const std::byte>{}
            : std::as_bytes(std::span(mBinding.mNavigatingActor ? mActorImage : mImage));
    }


    void InventoryService::installActorPosition() noexcept
    {
        // Both simulated identities are existing engine inventory owners.
        const size_t playersCount = playerCount();
        const auto install = [&](const ActorSceneSnapshot& state) {
            for (size_t i = 0; i < mBinding.mContainers.size(); ++i)
                if (mBinding.mContainers[i].mId.value() == state.mActor)
                {
                    auto position = mRuntime.ownerPtr(i + playersCount).getRefData().getPosition();
                    std::copy_n(state.mPosition.begin(), 3, position.pos);
                    position.rot[2] = state.mYaw;
                    mRuntime.ownerPtr(i + playersCount).getRefData().setPosition(position);
                    return;
                }
            std::terminate();
        };
        install(mBinding.mNavigatingActor->snapshot());
        for (const auto& neighbor : mBinding.mNavigatingActor->neighborSnapshots()) install(neighbor);
    }

    bool InventoryService::sharesGameplayArea(CellId first, CellId second) const noexcept
    { return true ? sharesCellNeighborhood(first, second) : first == second; }

    CellId InventoryService::actorCell(const ActorSceneSnapshot& state, const InventoryServiceBinding* binding) const
    {
        const auto& containers = binding ? binding->mContainers : mBinding.mContainers;
        const auto owner = std::ranges::find_if(containers,
            [&](const auto& value) { return value.mId.value() == state.mActor; });
        if (owner == containers.end()) throw std::invalid_argument("Actor has no canonical cell owner");
        if (const auto* exterior = owner->mCell.asExterior(); exterior)
        {
            const auto x = std::floor(double(state.mPosition[0]) / 8192);
            const auto y = std::floor(double(state.mPosition[1]) / 8192);
            if (x < -32768 || x > 32767 || y < -32768 || y > 32767)
                throw std::invalid_argument("Traveler position outside cell coordinate bounds");
            const auto cell = CellId::exterior(exterior->worldspace(), int32_t(x), int32_t(y));
            if (!worldDomain(cell)) throw std::invalid_argument("Traveler outside processing neighborhood");
            return cell;
        }
        return owner->mCell;
    }

    const InteriorActorScene& InventoryService::collisionScene(CellId cell) const
    {
        return true ? mBinding.mNavigatingActor->forCell(mBinding.mEngineCells.at(cell))
            : *mBinding.mNavigatingActor;
    }

    float InventoryService::meleeReach() const
    {
        const auto id = mBinding.mNavigatingActor->actorId();
        const auto owner = std::ranges::find_if(mBinding.mContainers,
            [id](const auto& value) { return value.mId.value() == id; });
        if (owner == mBinding.mContainers.end()) throw std::invalid_argument("Native melee actor has no inventory");
        const size_t npcOwner = size_t(owner - mBinding.mContainers.begin()) + playerCount();
        const auto values = mRuntime.installedValues(npcOwner);
        const auto equipped = values.mSlots[MWWorld::InventoryStore::Slot_CarriedRight];
        const ESM::Weapon* weapon = nullptr;
        if (equipped.isSet())
        {
            const auto item = std::ranges::find(values.mObjects, equipped,
                [](const auto& object) { return object.mRef.mRefNum; });
            if (item == values.mObjects.end()) throw std::invalid_argument("Native melee weapon identity missing");
            if (mRuntime.mStore.find(item->mRef.mRefID) == ESM::Weapon::sRecordId)
                weapon = mRuntime.mStore.get<ESM::Weapon>().find(item->mRef.mRefID);
        }
        return MWMechanics::getMeleeWeaponReach(mRuntime.mStore, weapon,
            mRuntime.ownerPtr(npcOwner).getType() == ESM::NPC::sRecordId);
    }

    uint64_t InventoryService::meleeContact(const CanonicalServerState& players,
        const ActorSceneSnapshot& actor, uint64_t requested, float reach) const
    {
        const auto cell = actorCell(actor);
        const osg::Vec3f origin(actor.mPosition[0], actor.mPosition[1], actor.mPosition[2]);
        uint64_t result = 0;
        float nearest = std::numeric_limits<float>::infinity();
        for (const auto& session : players.activeSessions())
        {
            const auto* player = players.findPlayer(session.playerId());
            if (!player || std::ranges::find(mBinding.mPlayers, player->playerId()) == mBinding.mPlayers.end()
                || (requested && player->playerId().value() != requested)
                || !sharesGameplayArea(player->transform().cell(), cell)) continue;
            const auto position = player->transform().position();
            const osg::Vec3f target(float(double(position.x()) / 1024),
                float(double(position.y()) / 1024), float(double(position.z()) / 1024));
            const float sourceHull = true
                ? mBinding.mNavigatingActor->forActor(actor.mActor).selectedActorHalfExtentY() : 0.f;
            const size_t index = size_t(std::ranges::find(mBinding.mPlayers, player->playerId()) - mBinding.mPlayers.begin());
            const float playerHull = mBinding.mNavigatingActor->hasPlayer(PlayerHullBase + index)
                ? mBinding.mNavigatingActor->forPlayer(PlayerHullBase + index).selectedActorHalfExtentY() : 0.f;
            if (!MWMechanics::isInMeleeReach(origin, target, sourceHull, playerHull, reach)) continue;
            const float distance = (target - origin).length2();
            if (distance < nearest || (distance == nearest && player->playerId().value() < result))
            { nearest = distance; result = player->playerId().value(); }
        }
        return result;
    }

    PlainEquipmentValues InventoryService::combatEquipmentValues(size_t owner, const PreparedNativeInventory* command) const
    {
        command = areaDoorCommand(command);
        if (const auto* transfer = dynamic_cast<const Transaction*>(command))
            return mRuntime.preparedValues(transfer->prepared.mTransfer, owner);
        if (const auto* equipment = dynamic_cast<const EquipmentTransaction*>(command))
            return mRuntime.preparedValues(equipment->prepared, owner);
        if (const auto* world = dynamic_cast<const WorldTransaction*>(command))
            return mRuntime.preparedValues(world->prepared, owner);
        return mRuntime.installedValues(owner);
    }


    std::optional<ServerApp::NativeTravelDiagnostics> InventoryService::travelDiagnostics() const
    {
        if (!mBinding.mNavigatingActor) return {};
        auto result = mTravelDiagnostics;
        result.tick = mActorTick;
        result.position = mBinding.mNavigatingActor->snapshot().mPosition;
        result.completed = mBinding.mNavigatingActor->arrived();
        result.cellLimit = mBinding.mAreas.size();
        result.stepLimit = 2;
        return result;
    }

    bool InventoryService::validPlayerAiState(size_t index, const ActorCampaignCombat::PlayerAi& state,
        const PreparedNativeInventory* inventory) const
    {
        if (state.factions.size() > 256 || state.bounty < 0 || state.bounty > 10'000'000
            || std::abs(int64_t(state.crimeDisposition)) > 1'000'000 || state.drawState > 2)
            return false;
        {
            if (state.normalSkills.has_value() != state.werewolf
                || state.normalAttributes.has_value() != state.werewolf) return false;
            const auto validStats = [](const auto& values) {
                return std::ranges::all_of(values, [](float value) {
                    return std::isfinite(value) && std::abs(value) <= 1'000'000.f;
                });
            };
            if (state.werewolf && (!validStats(*state.normalSkills)
                || !validStats(*state.normalAttributes))) return false;
            if (state.werewolf && (state.drawState == uint64_t(MWMechanics::DrawState::Spell)
                || !state.selectedSpell.empty() || state.selectedEnchantedItem)) return false;
            if (state.engagements.size() > 128) return false;
            uint64_t previousWitness = 0;
            for (const auto& entry : state.engagements)
            {
                if (!entry.witness || entry.witness <= previousWitness || !entry.tick
                    || entry.tick > mActorTick || entry.fight < 0 || entry.fight > 100
                    || (std::ranges::none_of(mBinding.mCrimeWitnesses, [&](const auto& witness) {
                        return witness.placement == entry.witness;
                    }) && (!mCombat || DynamicActorOwnership::dynamic(entry.witness)
                        || std::ranges::find(mCombat->npcPlacements, entry.witness) == mCombat->npcPlacements.end())))
                    return false;
                previousWitness = entry.witness;
            }
        }
        ESM::RefId previous;
        for (const auto& faction : state.factions)
        {
            if (faction.id.empty() || faction.rank < 0 || faction.rank > 9
                || faction.id.serializeText().size() > 256
                || !mRuntime.mStore.get<ESM::Faction>().search(faction.id)
                || (!previous.empty() && !(previous < faction.id))) return false;
            previous = faction.id;
        }
        if (!state.selectedSpell.empty())
        {
            const auto& spells = actorSpells(mRuntime.ownerPtr(index), &mRuntime.mStore).mList;
            if (state.selectedSpell.serializeText().size() > 256
                || !mRuntime.mStore.get<ESM::Spell>().search(state.selectedSpell)
                || std::ranges::find(spells, state.selectedSpell) == spells.end()) return false;
        }
        if (state.selectedEnchantedItem && std::ranges::none_of(combatEquipmentValues(index, inventory).mObjects,
            [&](const auto& item) {
                if (item.mRef.mCount <= 0 || wireId(item.mRef.mRefNum).value() != state.selectedEnchantedItem)
                    return false;
                const auto record = MWWorld::inventoryItemRecord(mRuntime.mStore, item.mRef.mRefID);
                return !record.mEnchant.empty()
                    && mRuntime.mStore.get<ESM::Enchantment>().search(record.mEnchant);
            })) return false;
        return true;
    }


    std::unique_ptr<PreparedNativeInventory> InventoryService::prepareNativeTick(const CanonicalServerState& inputPlayers,
        ServerTick tick, float seconds, std::unique_ptr<PreparedNativeInventory> command,
        std::optional<ActorMagicCast> actorCast, const CanonicalWorldState* world,
        std::span<const PlayerAiUpdate> playerAiUpdates,
        std::span<const PlayerSocialAction> socialActions,
        std::optional<FactionScriptRequest> factionScript,
        std::optional<MovementRuleScriptRequest> movementRuleScript, std::optional<WaitRestRequest> waitRest,
        std::span<const std::pair<size_t, ActorSceneSnapshot>> controlledPlayers,
        std::span<const std::pair<size_t, uint8_t>> playerDrawStates)
    try
    {
        const size_t playersCount = playerCount();
        if (!mPreparingSharedCollision && hasStoryEncounters())
        {
            std::vector<uint64_t> hidden;
            for (size_t i = 0; i < playersCount; ++i)
                if (physicalScope(mBinding.mPlayers[i], command.get()) != 1
                    && !hasTownDeparture(mBinding.mPlayers[i], command.get())
                    && mBinding.mNavigatingActor->hasPlayer(PlayerHullBase + i))
                    hidden.push_back(PlayerHullBase + i);
            struct Restore { bool& flag; ~Restore() { flag = false; } } restore{mPreparingSharedCollision};
            mPreparingSharedCollision = true;
            std::unique_ptr<PreparedNativeInventory> result;
            mBinding.mNavigatingActor->withHiddenActors(hidden, [&] {
                result = prepareNativeTick(inputPlayers, tick, seconds, std::move(command), actorCast, world,
                    playerAiUpdates, socialActions, factionScript, movementRuleScript, waitRest, controlledPlayers,
                    playerDrawStates);
            });
            return result;
        }
        std::unique_ptr<DialogueTransaction> dialogue;
        if (auto* value = dynamic_cast<DialogueTransaction*>(command.get()))
        {
            command.release();
            dialogue.reset(value);
            if (&value->service != this || value->beforeGeneration != mActorImageGeneration)
                return {};
        }
        struct ScopeRestore
        {
            InventoryService& service;
            const PersonalScripts::State* previous;
            ~ScopeRestore() { service.mPreparingPersonalState = previous; }
        } scopeRestore{*this, mPreparingPersonalState};
        if (dialogue) mPreparingPersonalState = &dialogue->state;
        std::optional<CanonicalServerState> establishedPlayers;
        if (mBinding.mNavigatingActor)
        {
            auto sessions = std::vector(inputPlayers.activeSessions().begin(), inputPlayers.activeSessions().end());
            std::erase_if(sessions, [&](const auto& session) {
                return !mBinding.mCharacters[actor(session.playerId())]
                    || (physicalScope(session.playerId()) != 1 && !hasTownDeparture(session.playerId()));
            });
            auto state = createCanonicalServerState(inputPlayers.players(), sessions);
            if (!std::holds_alternative<CanonicalServerState>(state)) return {};
            establishedPlayers = std::get<CanonicalServerState>(std::move(state));
        }
        const auto& players = establishedPlayers ? *establishedPlayers : inputPlayers;
        const auto sharedPlayer = [&](PlayerId id) -> const CanonicalPlayerEntityState* {
            return (physicalScope(id) == 1 || hasTownDeparture(id)) ? players.findPlayer(id) : nullptr;
        };
        if (mRuntime.mFailedClosed || mRuntime.mRestartActor) return {};
        if (actorCast && !mBinding.mNavigatingActor)
            throw std::invalid_argument("Native actor cast requires a bound scene");
        if (!mBinding.mNavigatingActor) return command ? std::move(command) : prepareDoorStep(players, tick, seconds);
        if (!std::isfinite(seconds) || std::abs(seconds - 1.f/30.f) > 1e-6f || tick.value() <= mActorTick)
            throw std::invalid_argument("Native actor requires increasing 30 Hz durable ticks");
        std::unique_ptr<PreparedNativeInventory> respawnCommand;
        const auto respawnRequest = command ? command->requestedPlayerRespawn() : std::nullopt;
        if (respawnRequest) respawnCommand = std::move(command);
        // All tick consumers query detached collision; publication follows durability.
        struct RestoreScene
        {
            InventoryServiceBinding& binding;
            std::shared_ptr<InteriorActorScene> previous;
            ~RestoreScene() { binding.mNavigatingActor = std::move(previous); }
        } restoreScene{mBinding, mBinding.mNavigatingActor};
        std::shared_ptr<InteriorActorScene> worldScene;
        const auto* worldTransfer = dynamic_cast<const WorldTransaction*>(areaDoorCommand(command.get()));
        if (worldTransfer)
        {
            worldScene = prepareCollisionWorld(collisionWorld(&worldTransfer->prepared),
                mBinding.mNavigatingActor->image(), actorDoorFrames(command.get()), true);
            mBinding.mNavigatingActor = worldScene;
        }
        const auto [aiNpc, aiUndead] = aiActorKind(mRuntime.ownerPtr(mCombatNpcOwner));
        // One scheduler admission: menu time changes effect/game clocks, never
        // authoritative action, respawn or simulation ticks.
        if (waitRest)
        {
            bool allowed = world && mCombat && !players.activeSessions().empty()
                && !actorCast && !mNpcCast && mProjectiles.empty()
                && !dynamic_cast<const SpellTransaction*>(command.get())
                && !dynamic_cast<const AttackTransaction*>(command.get())
                && std::ranges::none_of(mCombat->swings, [](const auto& swing) { return swing && swing->pending(); })
                && std::ranges::none_of(mCombat->playerCasts, [](const auto& cast) { return bool(cast); })
                && std::ranges::none_of(mCombat->arrows, [](const auto& arrow) { return !arrow.terminal; });
            if (allowed) for (const auto& session : players.activeSessions())
            {
                const auto* player = sharedPlayer(session.playerId());
                allowed &= player && mCombat->actors[actor(session.playerId())][8][2] > 0;
                if (!player) continue;
                const auto pCell = player->transform().cell();
                if (mCombat->actors[playersCount][8][2] > 0 && mMeleeTarget == session.playerId().value()
                    && sharesGameplayArea(pCell, actorCell(mBinding.mNavigatingActor->snapshot()))) allowed = false;
                const auto neighborFrames = mBinding.mNavigatingActor->neighborSnapshots();
                for (size_t i = 0; i < mCombat->neighborAttacks.size(); ++i)
                    if (mCombat->actors[i + playersCount + 1][8][2] > 0 && mCombat->neighborAttacks[i].targetKind == 1
                        && mCombat->neighborAttacks[i].target == session.playerId().value()
                        && i < neighborFrames.size() && sharesGameplayArea(pCell, actorCell(neighborFrames[i])))
                        allowed = false;
            }
            if (!allowed) waitRest.reset();
        }
        const double timeScale = world && world->time().timeScale() != 0 ? world->time().timeScale() : 1.0;
        const double skipSeconds = waitRest ? double(waitRest->hours()) * 3600.0 / timeScale : 0.0;
        const double skipTicks = skipSeconds * 30.0;
        if (!std::isfinite(skipTicks) || skipTicks < 0 || skipTicks >= double(UINT64_MAX))
            throw std::invalid_argument("Native elapsed effect clock outside bounds");
        const uint64_t skippedTicks = uint64_t(skipTicks);
        const uint64_t gameNowMs = (true ? gameTimeMilliseconds(world) : 0)
            + (waitRest ? uint64_t(waitRest->hours()) * 3600000 : 0);
        std::unique_ptr<AttackTransaction> playerAttacks;
        std::unique_ptr<SpellTransaction> playerCasts;
        if (dynamic_cast<SpellTransaction*>(command.get()))
        {
            playerCasts.reset(static_cast<SpellTransaction*>(command.release()));
            playerAttacks = std::move(playerCasts->concurrentAttacks);
        }
        else if (dynamic_cast<AttackTransaction*>(command.get()))
        {
            playerAttacks.reset(static_cast<AttackTransaction*>(command.release()));
            playerCasts = std::move(playerAttacks->concurrentSpells);
        }
        if (true)
            for (auto* use = playerCasts.get(); use; use = use->concurrent.get())
                if (use->life != mCombat->playerLives[actor(use->caster)].generation
                    || mCombat->actors[actor(use->caster)][8][2] <= 0) return {};
        if (true)
            for (auto* attack = playerAttacks.get(); attack; attack = attack->concurrent.get())
                if (attack->life != mCombat->playerLives[actor(attack->attacker)].generation
                    || mCombat->actors[actor(attack->attacker)][8][2] <= 0) return {};
        const auto occupiedNpc = [&](const ActorSceneSnapshot& frame, const InventoryServiceBinding* binding = nullptr) {
            return std::ranges::any_of(players.activeSessions(), [&](const auto& session) {
                const auto* player = sharedPlayer(session.playerId());
                return player && sharesCellNeighborhood(player->transform().cell(), actorCell(frame, binding));
            });
        };
        const bool dueRespawn = mLife && mLife->respawnTick && tick.value() >= mLife->respawnTick && !command
            && occupiedNpc(mBinding.mNavigatingActor->snapshot());
        std::optional<size_t> dueNeighborRespawn;
        if (!dueRespawn && !command)
            for (size_t i = 0; i < mNeighborLives.size(); ++i)
                if ((i < mBinding.mStaticNeighbors)
                    && mNeighborLives[i].respawnTick && tick.value() >= mNeighborLives[i].respawnTick
                    && occupiedNpc(mBinding.mNavigatingActor->neighborSnapshots().at(i)))
                { dueNeighborRespawn = i; break; }
        if (!dueRespawn && !dueNeighborRespawn)
        {
            if (!mBinding.mDoors.empty()) command = prepareAreaDoor(0, false, players, tick, seconds, std::move(command));
            else if (!command) command = prepareDoorStep(players, tick, seconds);
        }
        const auto before = mBinding.mNavigatingActor->snapshot();
        const auto beforeNeighbors = mBinding.mNavigatingActor->neighborSnapshots();
        bool active = false;
        for (const auto& session : players.activeSessions())
            if (const auto* player = sharedPlayer(session.playerId()); player
                && (actorCell(before).asExterior()
                    ? sharesCellNeighborhood(player->transform().cell(), actorCell(before))
                    : player->transform().cell() == actorCell(before))) active = true;
        const auto npcAreaActive = [&](size_t index) {
            const auto& frame = index == playersCount ? before : beforeNeighbors.at(index - (playersCount + 1));
            return occupiedNpc(frame);
        };
        const bool anyNpcAreaActive = std::ranges::any_of(players.activeSessions(), [&](const auto& session) {
            const auto* player = sharedPlayer(session.playerId());
            return player && worldDomain(player->transform().cell());
        });
        const CombatPlayerCount combatPlayers{playersCount};
        const auto combatCell = [&](size_t index) {
            return index < playersCount ? inputPlayers.findPlayer(mBinding.mPlayers[index])->transform().cell()
                : actorCell(index == playersCount ? before : beforeNeighbors.at(index - (playersCount + 1)));
        };
        const auto sceneForIndex = [&](size_t index) -> const InteriorActorScene& {
            if (index < playersCount) return collisionScene(inputPlayers.findPlayer(mBinding.mPlayers[index])->transform().cell());
            return mBinding.mNavigatingActor->forActor(index == playersCount ? before.mActor
                : beforeNeighbors.at(index - (playersCount + 1)).mActor);
        };
        if (mCombat && std::ranges::none_of(std::span(mCombat->actors).subspan(playersCount),
                [](const auto& stats) { return stats[8][2] > 0; })) active = false;
        using Diagnostics = ServerApp::NativeTravelDiagnostics;
        Diagnostics report;
        report.status = active ? Diagnostics::Status::Running : Diagnostics::Status::Idle;
        report.demandedCells = active ? 1 : 0;
        const auto doors = actorDoorFrames(command.get());
        auto combat = mCombat;
        {
            if (gameNowMs < combat->powerClockMs) throw std::invalid_argument("Native power clock reversed");
            combat->powerClockMs = gameNowMs;
            std::erase_if(combat->powers, [&](const auto& use) { return use.expiresMs <= gameNowMs; });
        }
        auto timedEffects = mTimedEffects;
        std::vector<std::pair<CellId, ActorVoiceCue>> tickVoiceCues;
        std::map<PlayerId, JailServedCue> tickJailServed;
        std::map<PlayerId, std::vector<std::string>> tickNotifications;
        std::map<PlayerId, PickpocketSessionCue> tickPickpocketSessions;
        std::map<PlayerId, uint8_t> tickForcedDrawStates;
        std::map<PlayerId, std::array<AllSkillSnapshot, ReplicatedAllSkillCount>> tickSkillSnapshots;
        std::vector<ReliablePersonalDialogue> tickForcedDialogues;
        std::optional<double> soloJailAdvanceHours;
        const float currentGameHour = world
            ? float(double(world->time().millisecondsSinceMidnight) / 3600000.0)
            : 12.f;
        const bool isNightTime = currentGameHour < 6.f || currentGameHour >= 20.f;
        if (combat)
        {
            if (combat->actorAi.size() < combat->npcPlacements.size())
            {
                const size_t prevSize = combat->actorAi.size();
                combat->actorAi.resize(combat->npcPlacements.size());
                for (size_t k = prevSize; k < combat->actorAi.size(); ++k)
                {
                    const auto base = mRuntime.ownerPtr(combatOwner(playersCount + k)).getCellRef().getRefId();
                    seedActorAiFromRecord(combat->actorAi[k], combat->npcPlacements[k], mRuntime.mStore, base,
                        mBinding.mNavigatingActor
                            ? (k == 0 ? mBinding.mNavigatingActor->authoredPackages()
                                      : mBinding.mNavigatingActor->neighborAuthoredPackages(k - 1))
                            : std::span<const ESM::AIPackage>{});
                }
            }
            else if (combat->actorAi.size() > combat->npcPlacements.size())
                combat->actorAi.resize(combat->npcPlacements.size());
        }
        const auto emitVoiceCue = [&](size_t npcCombatIdx, const ActorSceneSnapshot& snap,
                                      std::string_view topic, int disposition, uint64_t cooldownTicks = 90) {
            if (!combat || mBinding.mVoiceDialogues.empty() || tickVoiceCues.size() >= 16)
                return;
            if (npcCombatIdx < playersCount || npcCombatIdx - playersCount >= combat->actorAi.size())
                return;
            auto& ai = combat->actorAi[npcCombatIdx - playersCount];
            if (tick.value() < ai.lastVoiceTick + cooldownTicks)
                return;
            const auto ptr = mRuntime.ownerPtr(combatOwner(npcCombatIdx));
            const auto* npc = ptr.getType() == ESM::NPC::sRecordId ? ptr.get<ESM::NPC>()->mBase : nullptr;
            if (!npc)
                return;
            if (const auto line = selectActorVoiceLine(npc, mBinding.mVoiceDialogues, topic, disposition, combat->rng))
            {
                ai.lastVoiceTick = tick.value();
                const uint8_t topicKind = Misc::StringUtils::ciEqual(topic, "Hello") ? 0
                    : Misc::StringUtils::ciEqual(topic, "Idle") ? 1
                    : Misc::StringUtils::ciEqual(topic, "Attack") ? 2
                    : Misc::StringUtils::ciEqual(topic, "Hit") ? 3
                    : Misc::StringUtils::ciEqual(topic, "Flee") ? 4
                    : Misc::StringUtils::ciEqual(topic, "Thief") ? 5 : 6;
                const uint64_t voiceLife = (npcCombatIdx == playersCount)
                    ? (mLife ? mLife->generation : 1)
                    : (npcCombatIdx - (playersCount + 1) < mNeighborLives.size()
                        ? mNeighborLives[npcCombatIdx - (playersCount + 1)].generation : 1);
                tickVoiceCues.push_back({ actorCell(snap),
                    ActorVoiceCue{ snap.mActor, voiceLife, topicKind, line->soundPath, line->subtitle } });
            }
        };
        struct PendingAssault
        {
            size_t offender = 0;
            size_t victimNpcIdx = 0;
            bool killed = false;
        };
        std::vector<PendingAssault> pendingAssaults;
        std::vector<std::pair<size_t, size_t>> pendingMurders;
        std::vector<std::pair<size_t, std::vector<StolenItemEntry>>> pendingConfiscations;
        struct PendingForcedGreeting
        {
            size_t playerIdx = 0;
            size_t npcIdx = 0;
            bool lockMovement = false;
        };
        std::vector<PendingForcedGreeting> pendingForcedGreetings;
        std::optional<PersonalScripts::State> forcedDialogueState;
        std::vector<bool> playerCombatInterrupted(playersCount, false);
        auto activeDialogues = dialogue ? dialogue->activeDialogues : mActiveDialogues;
        if (!activeDialogues.empty())
        {
            const auto* stories = personalState();
            for (auto it = activeDialogues.begin(); it != activeDialogues.end();)
            {
                const auto pid = PlayerId::fromValue(it->first);
                const bool online = pid && std::ranges::any_of(inputPlayers.activeSessions(),
                    [&](const auto& s) { return s.playerId() == *pid; });
                const auto* player = online ? inputPlayers.findPlayer(*pid) : nullptr;
                const auto pIt = pid ? std::ranges::find(mBinding.mPlayers, *pid) : mBinding.mPlayers.end();
                const size_t pIdx = pIt != mBinding.mPlayers.end() ? size_t(pIt - mBinding.mPlayers.begin()) : SIZE_MAX;
                if (!player || pIdx == SIZE_MAX || !mBinding.mCharacters[pIdx] || !combat
                    || combat->actors[pIdx][8][2] <= 0 || !mLife)
                {
                    it = activeDialogues.erase(it);
                    continue;
                }
                const auto placement = std::ranges::find(combat->npcPlacements, it->second.speaker);
                if (placement == combat->npcPlacements.end())
                {
                    it = activeDialogues.erase(it);
                    continue;
                }
                const size_t npcIdx = playersCount + size_t(placement - combat->npcPlacements.begin());
                if (npcIdx > playersCount
                    && (npcIdx - (playersCount + 1) >= mNeighborLives.size()
                        || npcIdx - (playersCount + 1) >= beforeNeighbors.size()))
                {
                    it = activeDialogues.erase(it);
                    continue;
                }
                const auto& npcLife = npcIdx == playersCount ? *mLife : mNeighborLives.at(npcIdx - (playersCount + 1));
                if (npcLife.generation != it->second.life || npcLife.respawnTick
                    || combat->actors[npcIdx][8][2] <= 0)
                {
                    it = activeDialogues.erase(it);
                    continue;
                }
                auto npcFrame = npcIdx == playersCount ? before : beforeNeighbors.at(npcIdx - (playersCount + 1));
                bool departed = false;
                bool relocated = false;
                if (stories)
                {
                    for (const auto& s : *stories)
                    {
                        if (s.last.character != it->first) continue;
                        if (s.encounterLife && !s.encounterReturned && s.last.sourceReference == it->second.speaker)
                        {
                            if (s.relocation && s.encounterLife == it->second.life)
                            {
                                npcFrame.mPosition = s.relocation->position;
                                npcFrame.mYaw = s.relocation->yaw;
                                relocated = true;
                            }
                            else if (!s.relocation)
                                departed = true;
                        }
                        for (const auto& f : s.foreignStates)
                            if (!f.isContainer && f.reference == it->second.speaker)
                            {
                                if (f.disabled) departed = true;
                                else if (f.relocation)
                                {
                                    npcFrame.mPosition = f.relocation->position;
                                    npcFrame.mYaw = f.relocation->yaw;
                                    relocated = true;
                                }
                            }
                    }
                }
                if (departed && !relocated)
                {
                    it = activeDialogues.erase(it);
                    continue;
                }
                const uint64_t scope = physicalScope(*pid);
                if (scope != 1 && !hasTownDeparture(*pid) && !relocated)
                {
                    it = activeDialogues.erase(it);
                    continue;
                }
                if (!sharesGameplayArea(player->transform().cell(), actorCell(npcFrame)))
                {
                    it = activeDialogues.erase(it);
                    continue;
                }
                const auto pos = player->transform().position();
                const double dx = double(pos.x()) / 1024 - npcFrame.mPosition[0];
                const double dy = double(pos.y()) / 1024 - npcFrame.mPosition[1];
                const double dz = double(pos.z()) / 1024 - npcFrame.mPosition[2];
                const double holdReach = double(interactionReach(*pid, false)) / 1024 + 128.0;
                if (dx * dx + dy * dy + dz * dz > holdReach * holdReach)
                {
                    it = activeDialogues.erase(it);
                    continue;
                }
                ++it;
            }
        }
        const auto dialogueFaceYawFor = [&](uint64_t npcPlacement, uint64_t npcLife,
            const ActorSceneSnapshot& npcFrame) -> std::optional<float> {
            const CanonicalPlayerEntityState* chosen = nullptr;
            uint64_t bestTick = 0;
            uint64_t bestPlayer = 0;
            for (const auto& [playerVal, entry] : activeDialogues)
            {
                if (entry.speaker != npcPlacement || entry.life != npcLife)
                    continue;
                const auto pid = PlayerId::fromValue(playerVal);
                if (!pid) continue;
                const auto* player = sharedPlayer(*pid);
                if (!player || !sharesGameplayArea(player->transform().cell(), actorCell(npcFrame)))
                    continue;
                if (!chosen || entry.lastTick > bestTick
                    || (entry.lastTick == bestTick && playerVal < bestPlayer))
                {
                    chosen = player;
                    bestTick = entry.lastTick;
                    bestPlayer = playerVal;
                }
            }
            if (!chosen) return std::nullopt;
            const auto pos = chosen->transform().position();
            const float dx = float(double(pos.x()) / 1024.0) - npcFrame.mPosition[0];
            const float dy = float(double(pos.y()) / 1024.0) - npcFrame.mPosition[1];
            if (dx * dx + dy * dy <= 1e-4f)
                return npcFrame.mYaw;
            return std::atan2(dx, dy);
        };
        if (true)
            for (size_t i = 0; i < playersCount; ++i)
                if (!combat->playerLives[i].spawn)
                    if (const auto* player = sharedPlayer(mBinding.mPlayers[i]))
                        combat->playerLives[i].spawn = player->transform();
        std::optional<std::pair<uint64_t, uint8_t>> jumpControl;
        if (movementRuleScript)
        {
            if (!combat) return {};
            auto source = before;
            size_t sourceIndex = playersCount;
            if (movementRuleScript->actor && movementRuleScript->actor != before.mActor)
            {
                const auto neighbors = mBinding.mNavigatingActor->neighborSnapshots();
                const auto found = std::ranges::find(neighbors, movementRuleScript->actor, &ActorSceneSnapshot::mActor);
                if (found == neighbors.end()) return {};
                sourceIndex = size_t(found - neighbors.begin()) + playersCount + 1;
                source = *found;
            }
            if (movementRuleScript->actor && (movementRuleScript->life !=
                    (sourceIndex == playersCount ? mLife->generation : mNeighborLives[sourceIndex - (playersCount + 1)].generation)
                || combat->actors[sourceIndex][8][2] <= 0.f)) return {};
            if (!movementRuleScript->actor && movementRuleScript->life) return {};
            const auto rules = runMovementRuleScript(mRuntime.mStore,
                movementRuleScript->script, mRuntime.ownerPtr(combatOwner(sourceIndex)),
                {combat->levitationEnabled, combat->teleportingEnabled,
                    bool(source.mJumpFlags & 1), bool(source.mJumpFlags & 2)},
                true, movementRuleScript->actor != 0);
            if (movementRuleScript->actor)
                jumpControl = {source.mActor, uint8_t(unsigned(rules.forceJump) | (unsigned(rules.forceMoveJump) << 1))};
            combat->levitationEnabled = rules.levitationEnabled;
            combat->teleportingEnabled = rules.teleportingEnabled;
            if (!combat->levitationEnabled)
                std::erase_if(timedEffects, [](const auto& effect) {
                    return effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(
                        ESM::MagicEffect::Levitate));
                });
        }
        if (jumpControl && !active) return {};
        const bool levitationEnabled = true
            ? combat->levitationEnabled : mBinding.mLevitationEnabled;
        const auto commandedDestination = [&](size_t index, const ActorSceneSnapshot& source,
            uint64_t generation) -> std::optional<std::array<float, 3>> {
            if (!combat || !generation || combat->actors[index][8][2] <= 0.f) return {};
            const auto actorPtr = mRuntime.ownerPtr(combatOwner(index));
            const bool npc = actorPtr.getType() == ESM::NPC::sRecordId;
            const int level = npc ? actorPtr.get<ESM::NPC>()->mBase->mNpdt.mLevel
                : actorPtr.get<ESM::Creature>()->mBase->mData.mLevel;
            const auto commandIndex = uint64_t(ESM::MagicEffect::refIdToIndex(npc
                ? ESM::MagicEffect::CommandHumanoid : ESM::MagicEffect::CommandCreature));
            const ActorCampaignTimedEffect* controlling = nullptr;
            for (const auto& effect : timedEffects)
                if (effect.actor == index && effect.effectIndex == commandIndex
                    && effect.magnitude >= level && effect.expiresTick > tick.value()
                    && (effect.casterKind == 1 || effect.casterKind == 2)
                    && (!controlling || effect.startTick > controlling->startTick
                        || (effect.startTick == controlling->startTick && effect.source > controlling->source)))
                    controlling = &effect;
            if (!controlling) return {};
            std::optional<std::array<float, 3>> follow;
            if (controlling->casterKind == 1)
            {
                const auto casterId = PlayerId::fromValue(controlling->caster);
                const auto* caster = casterId ? sharedPlayer(*casterId) : nullptr;
                const auto casterBinding = casterId
                    ? std::ranges::find(mBinding.mPlayers, *casterId) : mBinding.mPlayers.end();
                if (!caster || !sharesGameplayArea(caster->transform().cell(), actorCell(source))
                    || casterBinding == mBinding.mPlayers.end()
                    || combat->actors[size_t(casterBinding - mBinding.mPlayers.begin())][8][2] <= 0
                    || controlling->casterLife != combat->playerLives[size_t(casterBinding - mBinding.mPlayers.begin())].generation
                    || std::ranges::none_of(players.activeSessions(), [&](const auto& session) {
                        return session.playerId() == *casterId;
                    })) return {};
                const auto& position = caster->transform().position();
                follow = {float(double(position.x()) / 1024),
                    float(double(position.y()) / 1024), float(double(position.z()) / 1024)};
            }
            else if (controlling->casterKind == 2)
            {
                const auto placement = std::ranges::find(combat->npcPlacements, controlling->caster);
                if (placement == combat->npcPlacements.end()) return {};
                const size_t casterIndex = size_t(placement - combat->npcPlacements.begin()) + playersCount;
                if (casterIndex == index || combat->actors[casterIndex][8][2] <= 0) return {};
                const auto& casterLife = casterIndex == playersCount ? *mLife : mNeighborLives.at(casterIndex - (playersCount + 1));
                if (casterLife.respawnTick || controlling->casterLife != casterLife.generation) return {};
                const auto casterBody = casterIndex == playersCount ? mBinding.mNavigatingActor->snapshot()
                    : mBinding.mNavigatingActor->neighborSnapshots().at(casterIndex - (playersCount + 1));
                if (!sharesGameplayArea(actorCell(casterBody), actorCell(source))) return {};
                follow = casterBody.mPosition;
            }
            if (!follow) return {};
            if (!mBinding.mNavigatingActor->contains(*follow)) return {};
            return follow;
        };
        ActorMovement movement;
        movement.gameHour = currentGameHour;
        movement.breatheUp = true;
        auto navigationDestination = mBinding.mTravelDestination;
        std::optional<std::array<float, 3>> blindFleeEnemy;
        bool selectedFollowing = false;
        bool selectedPursuing = false;
        bool selectedWantsRun = false;
        std::optional<float> selectedGreetingYaw;
        if (active && combat)
        {
            auto& selAi = combat->actorAi[0];
            if (const auto follow = commandedDestination(playersCount, before,
                    mLife && !mLife->respawnTick ? mLife->generation : 0))
            {
                navigationDestination = *follow;
                selectedFollowing = true;
            }
            else if (combat->fleeTarget
                && (combat->fleeDestination != std::array<float, 3>{}
                    || combat->fleeUntil > tick.value()))
            {
                const auto fleeingFrom = PlayerId::fromValue(combat->fleeTarget);
                const auto* player = fleeingFrom ? sharedPlayer(*fleeingFrom) : nullptr;
                if (player && sharesGameplayArea(player->transform().cell(), actorCell(before)))
                {
                    if (combat->fleeDestination == std::array<float, 3>{})
                    {
                        const auto position = player->transform().position();
                        blindFleeEnemy = {float(double(position.x()) / 1024),
                            float(double(position.y()) / 1024), float(double(position.z()) / 1024)};
                    }
                    else if (mBinding.mNavigatingActor->contains(combat->fleeDestination))
                        navigationDestination = combat->fleeDestination;
                    selectedWantsRun = true;
                }
            }
            else if (mBinding.mAuthoredAi && combat->actors[playersCount][8][2] > 0
                && (!mLife || !mLife->respawnTick) && !combat->knockedDown[playersCount]
                && !hasParalysis(timedEffects, playersCount))
            {
                const auto disp = committedDisposition(mRuntime.mStore,
                    mRuntime.ownerPtr(mCombatNpcOwner).getCellRef().getRefId(), timedEffects, playersCount, &selAi);
                if (!disp.calm)
                {
                    float bestDistSq = 2048.f * 2048.f;
                    std::optional<std::array<float, 3>> chaseTarget;
                    for (const auto& session : players.activeSessions())
                    {
                        const auto* player = sharedPlayer(session.playerId());
                        if (!player || !sharesGameplayArea(player->transform().cell(), actorCell(before))
                            || std::ranges::find(mBinding.mPlayers, player->playerId()) == mBinding.mPlayers.end()) continue;
                        const size_t pIdx = actor(player->playerId());
                        if (combat->actors[pIdx][8][2] <= 0) continue;
                        const auto* pp = selAi.findPlayer(player->playerId().value());
                        const bool pursuingPlayer = pp && pp->pursuing;
                        const bool engaged = mMeleeTarget == player->playerId().value()
                            || (pp && (pp->attackedBy || effectiveFight(selAi, player->playerId().value()) >= 100))
                            || std::ranges::any_of(combat->players[pIdx].engagements,
                                [&](const auto& e) { return e.witness == before.mActor && e.fight >= 100; });
                        if (!engaged && !pursuingPlayer) continue;
                        const auto p = player->transform().position();
                        const std::array<float, 3> pt{float(double(p.x()) / 1024),
                            float(double(p.y()) / 1024), float(double(p.z()) / 1024)};
                        const float dx = pt[0] - before.mPosition[0], dy = pt[1] - before.mPosition[1], dz = pt[2] - before.mPosition[2];
                        const float d2 = dx * dx + dy * dy + dz * dz;
                        if (d2 < bestDistSq && mBinding.mNavigatingActor->contains(pt))
                        {
                            bestDistSq = d2;
                            chaseTarget = pt;
                        }
                    }
                    if (chaseTarget)
                    {
                        if (!selAi.returnPost) selAi.returnPost = before.mPosition;
                        navigationDestination = *chaseTarget;
                        selectedPursuing = true;
                        selectedWantsRun = true;
                    }
                    else if (!selAi.packages.empty())
                    {
                        auto& top = selAi.packages.back();
                        if (top.kind == AiPackageKind::Face)
                        {
                            selectedGreetingYaw = top.faceYaw;
                            selAi.packages.pop_back();
                        }
                        else if (top.kind == AiPackageKind::Follow || top.kind == AiPackageKind::Escort)
                        {
                            std::optional<std::array<float, 3>> targetPos;
                            if (top.targetKind == 1 && top.targetId)
                            {
                                if (const auto pid = PlayerId::fromValue(top.targetId))
                                    if (const auto* pl = sharedPlayer(*pid))
                                        if (sharesGameplayArea(pl->transform().cell(), actorCell(before)))
                                        {
                                            const auto p = pl->transform().position();
                                            targetPos = {float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024)};
                                        }
                            }
                            else if (!top.targetRecord.empty() && top.targetRecord == "player")
                            {
                                for (const auto& s : players.activeSessions())
                                    if (const auto* pl = sharedPlayer(s.playerId()); pl && sharesGameplayArea(pl->transform().cell(), actorCell(before)))
                                    {
                                        const auto p = pl->transform().position();
                                        targetPos = {float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024)};
                                        break;
                                    }
                            }
                            if (top.kind == AiPackageKind::Follow && targetPos && mBinding.mNavigatingActor->contains(*targetPos))
                            {
                                const float dx = (*targetPos)[0] - before.mPosition[0];
                                const float dy = (*targetPos)[1] - before.mPosition[1];
                                const float d2 = dx * dx + dy * dy;
                                if (d2 > 140.f * 140.f)
                                {
                                    navigationDestination = *targetPos;
                                    selectedFollowing = true;
                                    selectedWantsRun = d2 > 320.f * 320.f;
                                }
                            }
                            else if (top.kind == AiPackageKind::Escort && mBinding.mNavigatingActor->contains(top.destination))
                            {
                                const float destDx = top.destination[0] - before.mPosition[0];
                                const float destDy = top.destination[1] - before.mPosition[1];
                                if (destDx * destDx + destDy * destDy <= 128.f * 128.f)
                                    selAi.packages.pop_back();
                                else
                                {
                                    bool targetNear = !targetPos.has_value();
                                    if (targetPos)
                                    {
                                        const float tdx = (*targetPos)[0] - before.mPosition[0];
                                        const float tdy = (*targetPos)[1] - before.mPosition[1];
                                        targetNear = (tdx * tdx + tdy * tdy) <= 1500.f * 1500.f;
                                    }
                                    if (targetNear)
                                    {
                                        navigationDestination = top.destination;
                                        selectedFollowing = true;
                                    }
                                }
                            }
                        }
                    }
                    else if (selAi.returnPost && mBinding.mNavigatingActor->contains(*selAi.returnPost))
                    {
                        const float dx = (*selAi.returnPost)[0] - before.mPosition[0];
                        const float dy = (*selAi.returnPost)[1] - before.mPosition[1];
                        if (dx * dx + dy * dy <= 64.f * 64.f)
                            selAi.returnPost.reset();
                        else
                        {
                            navigationDestination = *selAi.returnPost;
                            selectedFollowing = true;
                        }
                    }
                }
            }
        }
        if (active)
        {
            if (!combat) throw std::logic_error("NPC movement requires committed actor stats");
            const auto stats = loadCombatStats(mRuntime.mStore, combat->actors[playersCount], timedEffects, playersCount, combatPlayers);
            const auto magnitude = [&](ESM::RefId id) {
                if (id == ESM::MagicEffect::Levitate && !levitationEnabled) return 0.f;
                const auto index = uint64_t(ESM::MagicEffect::refIdToIndex(id));
                float result = 0.f;
                for (const auto& effect : timedEffects)
                    if (effect.actor == playersCount && effect.effectIndex == index) result += effect.magnitude;
                return result;
            };
            const auto& settings = mRuntime.mStore.get<ESM::GameSetting>();
            const auto setting = [&](const char* name) { return settings.find(name)->mValue.getFloat(); };
            const float strength = stats.getAttribute(ESM::Attribute::Strength).getModified();
            const float speed = stats.getAttribute(ESM::Attribute::Speed).getModified();
            const float athletics = stats.getSkill(ESM::Skill::Athletics).getModified();
            const float acrobatics = stats.getSkill(ESM::Skill::Acrobatics).getModified();
            const float weight = std::max(0.f, mRuntime.storage(mCombatNpcOwner).getWeight()
                - magnitude(ESM::MagicEffect::Feather) + magnitude(ESM::MagicEffect::Burden));
            const float encumbrance = MWClass::normalizedEncumbrance(weight,
                strength * setting("fEncumbranceStrMult"));
            const auto selPtr = mRuntime.ownerPtr(mCombatNpcOwner);
            const float walk = selPtr.getClass().isNpc()
                ? MWClass::npcWalkSpeed(speed, encumbrance,
                    setting("fMinWalkSpeed"), setting("fMaxWalkSpeed"), setting("fEncumberedMoveEffect"))
                : MWClass::creatureWalkSpeed(speed, setting("fMinWalkSpeedCreature"), setting("fMaxWalkSpeedCreature"));
            const bool inert = encumbrance > 1.f || magnitude(ESM::MagicEffect::Paralyze) > 0.f
                || combat->knockedDown[playersCount] || combat->actors[playersCount][8][2] <= 0;
            movement.enabled = true;
            const bool fleeing = combat->fleeTarget
                && (combat->fleeDestination != std::array<float, 3>{}
                    || combat->fleeUntil > tick.value())
                && (blindFleeEnemy || navigationDestination == combat->fleeDestination);
            const bool shouldRun = fleeing || selectedWantsRun;
            const float runSpeed = selPtr.getClass().isNpc()
                ? MWClass::npcRunSpeed(walk, athletics, setting("fAthleticsRunBonus"), setting("fBaseRunMultiplier"))
                : walk * setting("fBaseRunMultiplier");
            movement.walkSpeed = inert ? 0.f : (shouldRun ? runSpeed : walk);
            if (!combat->actorAi.empty())
                combat->actorAi[0].locomotion = (!inert && shouldRun) ? LocomotionMode::Run : LocomotionMode::Walk;
            movement.swimSpeed = inert ? 0.f : MWClass::npcSwimSpeed(walk,
                magnitude(ESM::MagicEffect::SwiftSwim), athletics,
                setting("fSwimRunBase"), setting("fSwimRunAthleticsMult"));
            movement.flySpeed = inert ? 0.f : MWClass::npcFlySpeed(speed,
                magnitude(ESM::MagicEffect::Levitate), encumbrance,
                setting("fMinFlySpeed"), setting("fMaxFlySpeed"), setting("fEncumberedMoveEffect"));
            movement.jumpSpeed = inert ? 0.f : MWClass::npcJumpSpeed(encumbrance, acrobatics,
                magnitude(ESM::MagicEffect::Jump), stats.getFatigueTerm(mRuntime.mStore), false,
                setting("fJumpEncumbranceBase"), setting("fJumpEncumbranceMultiplier"),
                setting("fJumpAcrobaticsBase"), setting("fJumpAcroMultiplier"),
                setting("fJumpRunMultiplier"), Constants::GravityConst * Constants::UnitsPerMeter);
            movement.airControl = std::clamp(setting("fJumpMoveBase") + setting("fJumpMoveMult") * acrobatics / 100.f, 0.f, 1.f);
            if (jumpControl && jumpControl->first == before.mActor) movement.jumpFlags = jumpControl->second;
            movement.slowFall = MWClass::npcSlowFall(magnitude(ESM::MagicEffect::SlowFall));
            movement.levitating = magnitude(ESM::MagicEffect::Levitate) > 0.f;
            movement.waterWalking = magnitude(ESM::MagicEffect::WaterWalking) > 0.f;
            movement.waterBreathing = magnitude(ESM::MagicEffect::WaterBreathing) > 0.f;
            movement.unconscious = combat->knockedDown[playersCount];
        }
        if (mBinding.mAuthoredAi)
        {
            movement.authoredAi = !selectedFollowing && !selectedPursuing && !blindFleeEnemy && !mMeleeTarget
                && (!combat || (!combat->fleeTarget && !combat->knockedDown[playersCount]));
            if (world) movement.timeScale = float(world->time().timeScaleUnits) / WorldTimeScaleUnitsPerOne;
        }
        if (active && combat && mLife && !selectedFollowing && !selectedPursuing && !blindFleeEnemy && !mMeleeTarget
            && !combat->fleeTarget && !combat->knockedDown[playersCount]
            && combat->actors[playersCount][8][2] > 0 && !mLife->respawnTick
            && !hasParalysis(timedEffects, playersCount))
        {
            if (const auto yaw = dialogueFaceYawFor(before.mActor, mLife->generation, before))
            {
                movement.authoredAi = false;
                movement.faceYaw = *yaw;
                if (!mBinding.mAuthoredAi && navigationDestination == mBinding.mTravelDestination)
                    navigationDestination.reset();
            }
            else if (selectedGreetingYaw)
            {
                movement.authoredAi = false;
                movement.faceYaw = *selectedGreetingYaw;
            }
        }
        auto step = active ? (true
            ? blindFleeEnemy ? mBinding.mNavigatingActor->prepareBlindRun(movement, doors, *blindFleeEnemy)
                : mBinding.mNavigatingActor->prepareNavigation(movement, doors, navigationDestination)
            : mBinding.mNavigatingActor->prepareNavigation(mBinding.mNavigationSpeed, doors)) : nullptr;

        if (active && !step) report.status = Diagnostics::Status::Boundary;
        else if (step && step->pathUnavailable()) report.status = Diagnostics::Status::NoPath;
        auto after = step ? step->snapshot() : before;
        const std::function<float(size_t)> sunExposure = [&](size_t index) {
            if (!world)
                throw std::invalid_argument("Native SunDamage requires a world snapshot");
            const auto cell = index >= playersCount ? actorCell(index == playersCount ? after : mBinding.mNavigatingActor->neighborSnapshots().at(index - (playersCount + 1)))
                : inputPlayers.findPlayer(mBinding.mPlayers[index])->transform().cell();
            const auto* domain = worldDomain(cell);
            if (!domain) throw std::invalid_argument("Native SunDamage cell is not bound");
            if (!domain->mSunExposed) return 0.f;
            if (!mSunDamageScale)
                throw std::invalid_argument("Native SunDamage weather is not bound");
            return mSunDamageScale(*world, domain->mSunRegion);
        };
        auto melee = mMelee;
        std::optional<PlayerAiUpdate> scriptedFactionUpdate;
        if (factionScript)
        {
            if (!combat || !playerAiUpdates.empty() || !socialActions.empty())
                return {};
            const auto found = std::ranges::find(mBinding.mPlayers, factionScript->player);
            if (found == mBinding.mPlayers.end()) return {};
            const size_t owner = size_t(found - mBinding.mPlayers.begin());
            scriptedFactionUpdate.emplace(PlayerAiUpdate{factionScript->player,
                runFactionScript(mRuntime.mStore, factionScript->script,
                    mRuntime.ownerPtr(mCombatNpcOwner), mRuntime.ownerPtr(owner), combat->players[owner])});
            playerAiUpdates = std::span<const PlayerAiUpdate>(&*scriptedFactionUpdate, 1);
        }
        std::vector<std::optional<bool>> requestedWerewolf(playersCount);
        if (!socialActions.empty())
        {
            if (!combat || !playerAiUpdates.empty()
                || socialActions.size() > 32) return {};
            for (const auto& action : socialActions)
            {
                const auto found = std::ranges::find(mBinding.mPlayers, action.player);
                if (found == mBinding.mPlayers.end()) return {};
                const size_t index = size_t(found - mBinding.mPlayers.begin());
                auto& state = combat->players[index];
                auto faction = std::ranges::find(state.factions, action.faction,
                    &ActorCampaignCombat::PlayerAi::Faction::id);
                const bool factionAction = action.kind == PlayerSocialAction::Kind::JoinFaction
                    || action.kind == PlayerSocialAction::Kind::SetFactionRank
                    || action.kind == PlayerSocialAction::Kind::SetFactionExpelled;
                if (factionAction)
                {
                    if (action.faction.empty() || action.faction.serializeText().size() > 256
                        || !mRuntime.mStore.get<ESM::Faction>().search(action.faction)) return {};
                }
                else if (!action.faction.empty()) return {};
                switch (action.kind)
                {
                    case PlayerSocialAction::Kind::JoinFaction:
                        if (action.value != 0 || faction != state.factions.end()
                            || state.factions.size() >= 256) return {};
                        state.factions.insert(std::lower_bound(state.factions.begin(), state.factions.end(),
                            action.faction, [](const auto& entry, const ESM::RefId& id) {
                                return entry.id < id;
                            }), {action.faction, 0, false});
                        break;
                    case PlayerSocialAction::Kind::SetFactionRank:
                        if (faction == state.factions.end() || action.value < 0 || action.value > 9)
                            return {};
                        faction->rank = action.value;
                        break;
                    case PlayerSocialAction::Kind::SetFactionExpelled:
                        if (faction == state.factions.end() || (action.value != 0 && action.value != 1))
                            return {};
                        faction->expelled = action.value != 0;
                        break;
                    case PlayerSocialAction::Kind::ReportCrime:
                        if (action.value <= 0 || action.value > 10'000'000 - state.bounty) return {};
                        state.bounty += action.value;
                        break;
                    case PlayerSocialAction::Kind::ClearBounty:
                        if (action.value != 0) return {};
                        state.bounty = 0;
                        break;
                    case PlayerSocialAction::Kind::SetCrimeDisposition:
                        if (std::abs(int64_t(action.value)) > 1'000'000) return {};
                        state.crimeDisposition = action.value;
                        break;
                    case PlayerSocialAction::Kind::SetWerewolf:
                        if (action.value != 0 && action.value != 1) return {};
                        if (true)
                        {
                            if (requestedWerewolf[index] || playerAttacks || playerCasts)
                                return {};
                            requestedWerewolf[index] = action.value != 0;
                        }
                        else
                        {
                            state.werewolf = action.value != 0;
                            if (state.werewolf && state.drawState == uint64_t(MWMechanics::DrawState::Spell))
                                state.drawState = uint64_t(MWMechanics::DrawState::Nothing);
                        }
                        break;
                    case PlayerSocialAction::Kind::SetKnownWerewolf:
                        if (action.value != 0 && action.value != 1) return {};
                        state.knownWerewolf = action.value != 0;
                        break;
                    default: return {};
                }
            }
            for (size_t index = 0; index < playersCount; ++index)
                if (!validPlayerAiState(index, combat->players[index], command.get())) return {};
        }
        if (!playerAiUpdates.empty())
        {
            if (!combat || playerAiUpdates.size() > playersCount) return {};
            std::vector<bool> seen(playersCount);
            for (const auto& update : playerAiUpdates)
            {
                const auto found = std::ranges::find(mBinding.mPlayers, update.player);
                if (found == mBinding.mPlayers.end()) return {};
                const size_t index = size_t(found - mBinding.mPlayers.begin());
                if (seen[index] || !validPlayerAiState(index, update.state, command.get())
                    || (update.state.mark != combat->players[index].mark)
                    || (true
                        && (update.state.werewolf != combat->players[index].werewolf
                            || update.state.normalSkills != combat->players[index].normalSkills
                            || update.state.normalAttributes != combat->players[index].normalAttributes
                            || update.state.engagements != combat->players[index].engagements))) return {};
                seen[index] = true;
                combat->players[index] = update.state;
            }
        }
        if (combat)
        {
            for (const auto& [index, requestedDraw] : playerDrawStates)
                if (index < playersCount && requestedDraw <= 2
                    && combat->actors[index][8][2] > 0
                    && !combat->knockedDown[index] && !hasParalysis(timedEffects, index)
                    && !(combat->players[index].werewolf && requestedDraw == uint8_t(MWMechanics::DrawState::Spell)))
                    combat->players[index].drawState = requestedDraw;
            // Accepted gameplay commands are the producer for draw and source state.
            // Keep them in the staged campaign so a failed write cannot publish them.
            for (auto* attack = playerAttacks.get(); attack; attack = attack->concurrent.get())
                combat->players[actor(attack->attacker)].drawState = uint64_t(MWMechanics::DrawState::Weapon);
            for (auto* cast = playerCasts.get(); cast; cast = cast->concurrent.get())
            {
                auto& selection = combat->players[actor(cast->caster)];
                selection.drawState = uint64_t(MWMechanics::DrawState::Spell);
                if (cast->use.sourceKind == MagicUseSourceKind::Spell)
                {
                    const auto& known = actorSpells(mRuntime.ownerPtr(actor(cast->caster)), &mRuntime.mStore).mList;
                    const auto found = std::ranges::find_if(known, [&](const ESM::RefId& id) {
                        return spellRecordId(id) == cast->use.sourceId;
                    });
                    if (found == known.end()) throw std::invalid_argument("Accepted player spell source disappeared");
                    selection.selectedSpell = *found;
                    selection.selectedEnchantedItem = 0;
                }
                else
                {
                    selection.selectedSpell = {};
                    selection.selectedEnchantedItem = cast->charge && cast->charge->consume
                        ? 0 : cast->use.sourceId;
                }
            }
            if (const auto* equipment = dynamic_cast<const EquipmentTransaction*>(areaDoorCommand(command.get())))
                if (equipment->binding)
                {
                    const size_t index = actor(equipment->binding->player());
                    const auto beforeRight = mRuntime.installedValues(index)
                        .mSlots[MWWorld::InventoryStore::Slot_CarriedRight];
                    const auto afterRight = combatEquipmentValues(index, command.get())
                        .mSlots[MWWorld::InventoryStore::Slot_CarriedRight];
                    if (beforeRight != afterRight)
                    {
                        auto& draw = combat->players[index].drawState;
                        if (afterRight.isSet()) draw = uint64_t(MWMechanics::DrawState::Weapon);
                        else if (draw == uint64_t(MWMechanics::DrawState::Weapon))
                            draw = uint64_t(MWMechanics::DrawState::Nothing);
                    }
                }
        }
        if (combat)
            for (size_t index = 0; index < playersCount; ++index)
            {
                auto& selected = combat->players[index].selectedEnchantedItem;
                if (!selected) continue;
                const auto values = combatEquipmentValues(index, command.get());
                if (std::ranges::none_of(values.mObjects, [&](const auto& item) {
                    return item.mRef.mCount > 0 && wireId(item.mRef.mRefNum).value() == selected;
                })) selected = 0;
            }
        const auto fleeOutOfSight = [&] {
            if (!combat || !combat->fleeTarget || combat->fleeDestination == std::array<float, 3>{})
                return false;
            const auto id = PlayerId::fromValue(combat->fleeTarget);
            const auto* enemy = id ? sharedPlayer(*id) : nullptr;
            if (!enemy || !sharesGameplayArea(enemy->transform().cell(), actorCell(before))) return false;
            const auto place = enemy->transform().position();
            const std::array<float, 3> from{before.mPosition[0], before.mPosition[1], before.mPosition[2] + 110.f};
            const std::array<float, 3> to{float(double(place.x()) / 1024),
                float(double(place.y()) / 1024), float(double(place.z()) / 1024) + 110.f};
            const float dx = to[0] - from[0], dy = to[1] - from[1], dz = to[2] - from[2];
            const float fleeDistance = mRuntime.mStore.get<ESM::GameSetting>()
                .find("fFleeDistance")->mValue.getFloat();
            if (!std::isfinite(fleeDistance) || fleeDistance < 0.f || fleeDistance > 1e7f)
                throw std::invalid_argument("Native flee distance outside bounds");
            return dx*dx + dy*dy + dz*dz > fleeDistance * fleeDistance
                && !mBinding.mNavigatingActor->lineOfSight(from, to);
        };
        if (combat && active && combat->fleeTarget && combat->fleeDestination != std::array<float, 3>{}
            && ((navigationDestination == combat->fleeDestination && step && step->pathCompleted())
                || fleeOutOfSight()))
        { combat->fleeTarget = combat->fleeUntil = 0; combat->fleeDestination = {}; }
        if (combat && combat->fleeTarget
            && ((combat->fleeDestination == std::array<float, 3>{}
                    && combat->fleeUntil <= tick.value()) || combat->actors[playersCount][8][2] <= 0
                || !std::ranges::any_of(players.activeSessions(), [&](const auto& session) {
                    return session.playerId().value() == combat->fleeTarget;
                })))
        { combat->fleeTarget = combat->fleeUntil = 0; combat->fleeDestination = {}; }
        if (combat && active && step && combat->fleeTarget
            && combat->fleeDestination != std::array<float, 3>{})
        {
            if (tick.value() > UINT64_MAX - 30)
                throw std::invalid_argument("Native flee deadline exhausted");
            combat->fleeUntil = tick.value() + 30;
        }
        if (combat)
            std::erase_if(combat->arrows, [&](const auto& arrow) {
                // Retain a receipt throughout the accepted input window. Once
                // the release is older than that window, its original intent
                // is necessarily stale, including after restart. The campaign
                // tick and removal commit together; rejected writes keep both.
                if (!arrow.terminal || tick.value() <= arrow.releaseTick
                    || tick.value() - arrow.releaseTick <= PhysicalAttackRetryTicks) return false;
                for (size_t owner = 0; owner < combat->swings.size(); ++owner)
                    if (mBinding.mPlayers[owner].value() == arrow.caster && combat->swings[owner]
                        && combat->swings[owner]->command == arrow.command) return false;
                return true;
            });
        auto life = mLife;
        auto neighborLives = mNeighborLives;
        auto dynamicActors = mBinding.mDynamicActors;
        const auto candidateCasterIdentity = [&](size_t index) {
            auto identity = magicCaster(index).identity;
            if (true)
                identity.life = index < playersCount ? combat->playerLives[index].generation
                    : index == playersCount ? life->generation : neighborLives.at(index - (playersCount + 1)).generation;
            return identity;
        };
        auto projectiles = mProjectiles;
        std::unique_ptr<EquipmentRuntime::PreparedRespawn> respawn;
        std::vector<bool> transformedNow(playersCount), changingWerewolfEquipment(playersCount);
        auto casting = mNpcCast;
        std::vector<WeaponWear> wear;
        std::vector<ItemCharge> charges;
        std::vector<ProjectileRecovery> recoveries;
        std::vector<std::pair<PlayerId, Transform>> relocations;
        std::optional<EquipmentSessionValues> equipmentValues;
        std::vector<ActorCampaignTimedEffect> equipmentSources;
        for (const auto& effect : mTimedEffects)
            if (effect.equipmentApplied) equipmentSources.push_back(effect);
        const auto sourceKey = [](const ActorCampaignTimedEffect& effect) {
            return std::tuple(effect.actor, effect.effectIndex, effect.caster, effect.casterKind,
                effect.casterLife, effect.source, effect.sourceKind, effect.startTick, effect.ordinal);
        };
        const auto candidateEquipmentValues = [&](size_t owner) {
            if (equipmentValues) return owner < playersCount ? equipmentValues->mActors[owner] : equipmentValues->mContainers.at(owner - playersCount);
            if (respawn && respawn->owner() == owner) return respawn->values();
            return combatEquipmentValues(owner, command.get());
        };
        const auto weaponCondition = [&](size_t owner) -> std::optional<EquipmentRuntime::EquippedWeaponCondition> {
            std::optional<EquipmentRuntime::EquippedWeaponCondition> result;
            if (!equipmentValues) result = mRuntime.equippedWeaponCondition(owner);
            else
            {
                const auto values = candidateEquipmentValues(owner);
                const auto selected = values.mSlots[MWWorld::InventoryStore::Slot_CarriedRight];
                const auto item = std::ranges::find(values.mObjects, selected,
                    [](const auto& value) { return value.mRef.mRefNum; });
                if (!selected.isSet() || item == values.mObjects.end()
                    || mRuntime.mStore.find(item->mRef.mRefID) != ESM::Weapon::sRecordId) return {};
                const auto* weapon = mRuntime.mStore.get<ESM::Weapon>().find(item->mRef.mRefID);
                if (!(MWMechanics::getWeaponType(weapon->mData.mType)->mFlags & ESM::WeaponType::HasHealth))
                    result = EquipmentRuntime::EquippedWeaponCondition{selected, 0};
                else result = equippedCandidateCondition(values, MWWorld::InventoryStore::Slot_CarriedRight, mRuntime.mStore)->item;
            }
            if (result)
                for (const auto& entry : wear)
                    if (entry.owner == owner && entry.slot == MWWorld::InventoryStore::Slot_CarriedRight
                        && entry.before.mItem == result->mItem)
                        result->mCondition = entry.condition;
            return result;
        };
        const auto candidateArmorCondition = [&](size_t owner, int slot) {
            if (!equipmentValues) return mRuntime.equippedArmorCondition(owner, slot);
            const auto item = equippedCandidateCondition(candidateEquipmentValues(owner), slot, mRuntime.mStore);
            return item ? std::optional(item->item) : std::optional<EquipmentRuntime::EquippedWeaponCondition>{};
        };
        const auto flushEquipmentWear = [&] {
            if (!equipmentValues) return;
            // Ordered effects can replace the worn slot before the tick ends.
            // Apply wear to its instance before any ownership/equipment change.
            for (const auto& change : wear)
            {
                auto& values = change.owner < playersCount ? equipmentValues->mActors[change.owner]
                    : equipmentValues->mContainers.at(change.owner - playersCount);
                const auto item = std::ranges::find(values.mObjects, change.before.mItem,
                    [](const auto& object) { return object.mRef.mRefNum; });
                if (item == values.mObjects.end() || change.condition < 0 || change.condition > change.before.mCondition)
                    throw std::invalid_argument("Equipment lifecycle wear identity invalid");
                item->mRef.mChargeInt = change.condition;
                if (change.remainder) item->mRef.mChargeIntRemainder = *change.remainder;
                if (!change.condition && values.mSlots.at(change.slot) == change.before.mItem)
                    values.mSlots[change.slot] = {};
            }
            wear.clear();
        };
        const auto composeRespawnEquipment = [&] {
            if (!equipmentValues || !respawn) return;
            flushEquipmentWear();
            const size_t owner = respawn->owner();
            (owner < playersCount ? equipmentValues->mActors[owner] : equipmentValues->mContainers.at(owner - playersCount)) = respawn->values();
            const auto counter = respawn->values().mLastGenerated;
            for (auto& value : equipmentValues->mActors) value.mLastGenerated = counter;
            for (auto& value : equipmentValues->mContainers) value.mLastGenerated = counter;
            if (equipmentValues->mWorldItems) equipmentValues->mWorldItems->mLastGenerated = counter;
        };
        const auto stageEquipmentMagic = [&](ActorCampaignTimedEffect& effect, bool removing) {
            if (!combat) return false;
            const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
            const size_t index = size_t(effect.actor), owner = combatOwner(index);
            if (!mRuntime.inventoryStorage(owner)) return false;
            if (!equipmentValues)
            {
                equipmentValues.emplace();
                (void)stagedWeaponCore({}, command.get(), {}, respawn.get(), {}, &*equipmentValues, nullptr, false);
            }
            flushEquipmentWear();
            const bool alive = combat->actors[index][8][2] > 0;
            const bool werewolf = index < playersCount && combat->players[index].werewolf;
            if (!removing && (!alive || werewolf) && (effect.sourceKind == 3 || effect.sourceKind == 5))
            {
                effect.equipmentApplied = true;
                effect.boundItems = {};
                equipmentSources.push_back(effect);
                return true;
            }
            const auto stats = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
            const bool extraRemains = std::ranges::any_of(timedEffects, [&](const auto& active) {
                return active.actor == index && active.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::ExtraSpell))
                    && sourceKey(active) != sourceKey(effect) && active.expiresTick > tick.value();
            });
            bool equipped = mRuntime.stageEquipmentMagic(*equipmentValues, owner, id, effect.boundItems, removing,
                alive, werewolf, stats, [&] {
                    if (index < playersCount) combat->players[index].drawState = uint64_t(MWMechanics::DrawState::Weapon);
                }, extraRemains);
            if (removing)
            {
                // Splice expired sources out of restoration chains. B must not
                // restore an already expired A when their shared slot overlaps.
                for (const auto& item : effect.boundItems)
                    if (item.item.isSet())
                        for (auto* list : {&timedEffects, &equipmentSources})
                            for (auto& active : *list)
                                if (active.actor == effect.actor && sourceKey(active) != sourceKey(effect))
                                    for (auto& link : active.boundItems)
                                        if (link.previous == item.item)
                                        { link.previous = item.previous; link.previousRecord = item.previousRecord; }
                std::erase_if(equipmentSources, [&](const auto& active) { return sourceKey(active) == sourceKey(effect); });
                return true;
            }
            effect.equipmentApplied = true;
            // Stock singles expire immediately after failed equip; gloves retain
            // both attempts until their source expires, even if one cannot equip.
            if (!equipped && id != ESM::MagicEffect::BoundGloves && id != ESM::MagicEffect::ExtraSpell)
            {
                mRuntime.stageEquipmentMagic(*equipmentValues, owner, id, effect.boundItems, true,
                    alive, werewolf, stats, [] {}, extraRemains);
                if (effect.sourceKind == 3 || effect.sourceKind == 5)
                {
                    effect.boundItems = {};
                    equipmentSources.push_back(effect);
                    return true;
                }
                return false;
            }
            equipmentSources.push_back(effect);
            return true;
        };
        const auto syncEquipmentMagic = [&] {
            if (!combat) return;
            std::erase_if(timedEffects, [&](const auto& effect) {
                return MWMechanics::equipmentMagicEffect(ESM::MagicEffect::indexToRefId(int(effect.effectIndex)))
                    && combat->actors.at(size_t(effect.actor))[8][2] <= 0
                    && effect.sourceKind != 3 && effect.sourceKind != 5;
            });
            for (auto& effect : timedEffects)
                if (effect.equipmentApplied && combat->actors.at(size_t(effect.actor))[8][2] <= 0
                    && std::ranges::any_of(effect.boundItems, [](const auto& item) { return item.item.isSet(); }))
                {
                    auto removed = effect;
                    stageEquipmentMagic(removed, true);
                    effect.boundItems = {};
                    equipmentSources.push_back(effect);
                }
            const auto previous = equipmentSources;
            for (const auto& prior : previous)
                if (std::ranges::none_of(timedEffects, [&](const auto& active) { return sourceKey(active) == sourceKey(prior); }))
                {
                    // Earlier removals may already have spliced this source's
                    // links (including simultaneous expiry/death of a chain).
                    const auto found = std::ranges::find_if(equipmentSources,
                        [&](const auto& active) { return sourceKey(active) == sourceKey(prior); });
                    if (found != equipmentSources.end())
                    { auto effect = *found; stageEquipmentMagic(effect, true); }
                }
            std::erase_if(timedEffects, [&](auto& effect) {
                if (!MWMechanics::equipmentMagicEffect(ESM::MagicEffect::indexToRefId(int(effect.effectIndex)))
                    || effect.equipmentApplied) return false;
                return !stageEquipmentMagic(effect, false);
            });
        };
        const auto stageDisintegrate = [&](size_t recipient, ESM::RefId effect, float magnitude) {
            if (recipient < playersCount && changingWerewolfEquipment[recipient]) return;
            if (!std::isfinite(magnitude) || magnitude < 0.f || magnitude > 100000.f)
                throw std::invalid_argument("Native disintegration magnitude invalid");
            const size_t owner = combatOwner(recipient);
            const auto values = candidateEquipmentValues(owner);
            const auto applySlot = [&](int slot) {
                const auto selected = equippedCandidateCondition(values, slot, mRuntime.mStore);
                if (!selected) return false;
                auto staged = std::ranges::find_if(wear, [&](const auto& change) {
                    return change.owner == owner && change.before.mItem == selected->item.mItem;
                });
                const int beforeCondition = staged == wear.end() ? selected->item.mCondition : staged->condition;
                if (!beforeCondition) return false;
                const float remainder = staged != wear.end() && staged->remainder
                    ? *staged->remainder : selected->remainder;
                const auto afterCondition = MWMechanics::disintegrateCondition(beforeCondition, remainder, magnitude);
                if (staged == wear.end())
                    wear.push_back({owner, selected->item, afterCondition.condition, slot, afterCondition.remainder});
                else
                {
                    staged->condition = afterCondition.condition;
                    staged->remainder = afterCondition.remainder;
                }
                return true;
            };
            if (effect == ESM::MagicEffect::DisintegrateWeapon)
            { applySlot(MWWorld::InventoryStore::Slot_CarriedRight); return; }
            constexpr std::array priorities{
                MWWorld::InventoryStore::Slot_CarriedLeft, MWWorld::InventoryStore::Slot_Cuirass,
                MWWorld::InventoryStore::Slot_LeftPauldron, MWWorld::InventoryStore::Slot_RightPauldron,
                MWWorld::InventoryStore::Slot_LeftGauntlet, MWWorld::InventoryStore::Slot_RightGauntlet,
                MWWorld::InventoryStore::Slot_Helmet, MWWorld::InventoryStore::Slot_Greaves,
                MWWorld::InventoryStore::Slot_Boots};
            for (const int slot : priorities) if (applySlot(slot)) break;
        };
        uint64_t target = mMeleeTarget;
        bool contact = mMeleeContacted;
        if (target
            && mCombat->npcTargetLife != combat->playerLives[actor(PlayerId::fromValue(target).value())].generation)
        { target = 0; contact = false; melee = mIdleMelee; }
        std::vector<std::pair<bool, bool>> actorKinds;
        if (combat)
        {
            actorKinds.reserve(combat->actors.size());
            for (size_t i = 0; i < combat->actors.size(); ++i)
                actorKinds.push_back(aiActorKind(mRuntime.ownerPtr(combatOwner(i))));
        }
        const auto reservedOwner = sourceOpportunityOwner();
        const auto opportunityAllows = [&](size_t index, ActorCasterIdentity cause) {
            if (reservedOwner && cause.kind == 2 && cause.id == before.mActor && index < playersCount)
                return sourceOpportunityAllows(mBinding.mPlayers[index].value());
            return index != playersCount || !reservedOwner || (cause.kind == 1 && sourceOpportunityAllows(cause.id))
                || (cause.kind == 2 && cause.id == before.mActor);
        };
        const auto recordActorDeath = [&](size_t index, ActorCasterIdentity killer, bool retainMovement = false) {
            if (!opportunityAllows(index, killer))
                throw std::invalid_argument("Foreign death violated a reserved source opportunity");
            if (index < playersCount)
            {
                auto& value = combat->playerLives[index];
                if (value.respawnTick) return;
                if (!value.spawn || tick.value() > UINT64_MAX - mBinding.mNpcRespawnDelayTicks)
                    throw std::invalid_argument("Player death spawn or deadline invalid");
                if (value.deaths.size() >= PersonalScripts::MaximumLifeEvents)
                    value.deaths.erase(value.deaths.begin());
                value.deaths.push_back({value.generation, tick.value(), killer.id, killer.kind, killer.life});
                value.respawnTick = tick.value() + mBinding.mNpcRespawnDelayTicks;
                combat->players[index].engagements.clear();
                if (mBinding.mClearBountyOnGuardDeath && killer.kind == 2)
                {
                    std::optional<size_t> killerIndex;
                    if (killer.id == before.mActor)
                        killerIndex = playersCount;
                    else if (const auto found = std::ranges::find(combat->npcPlacements, killer.id);
                        found != combat->npcPlacements.end())
                        killerIndex = playersCount + size_t(found - combat->npcPlacements.begin());
                    if (killerIndex)
                    {
                        const auto killerPtr = mRuntime.ownerPtr(combatOwner(*killerIndex));
                        if (killerPtr.getClass().isClass(killerPtr, "Guard"))
                        {
                            combat->players[index].bounty = 0;
                            combat->players[index].crimeDisposition = 0;
                            combat->players[index].paidCrimeId = combat->players[index].currentCrimeId;
                        }
                    }
                }
                if (const auto* player = sharedPlayer(mBinding.mPlayers[index]))
                    relocations.emplace_back(mBinding.mPlayers[index], player->transform());
                return;
            }
            auto* victimLife = index == playersCount ? (life ? &*life : nullptr)
                : index - (playersCount + 1) < neighborLives.size() ? &neighborLives[index - (playersCount + 1)] : nullptr;
            if (!victimLife || victimLife->respawnTick) return;
            if (tick.value() > UINT64_MAX - mBinding.mNpcRespawnDelayTicks)
                throw std::invalid_argument("Native effect death deadline exhausted");
            if (victimLife->deaths.size() >= PersonalScripts::MaximumLifeEvents)
                victimLife->deaths.erase(victimLife->deaths.begin());
            victimLife->deaths.push_back({victimLife->generation, tick.value(),
                killer.id, killer.kind, killer.life});
            victimLife->respawnTick = tick.value() + mBinding.mNpcRespawnDelayTicks;
            if (combat) std::erase_if(combat->arrows, [&](const auto& arrow) {
                return arrow.casterKind == 2 && arrow.caster == (index == playersCount ? before.mActor
                    : combat->npcPlacements.at(index - playersCount)) && arrow.casterLife == victimLife->generation;
            });
            if (index == playersCount)
            {
                if (!retainMovement) { step.reset(); after = before; }
                report.status = Diagnostics::Status::Idle;
                casting.reset();
            }
            if (killer.kind == 1 && combat)
            {
                if (const auto killerPid = PlayerId::fromValue(killer.id))
                {
                    const auto kIt = std::ranges::find(mBinding.mPlayers, *killerPid);
                    if (kIt != mBinding.mPlayers.end())
                    {
                        const size_t killerIdx = size_t(kIt - mBinding.mPlayers.begin());
                        const auto ptr = mRuntime.ownerPtr(combatOwner(index));
                        if (ptr.getType() == ESM::NPC::sRecordId)
                            pendingMurders.emplace_back(killerIdx, index);
                    }
                }
            }
        };
        const auto passiveResistance = [&](size_t index, ESM::RefId id, bool noMagnitude, Misc::Rng::Generator& rng) {
            auto victim = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
            addTimedResistance(victim, timedEffects, index);
            return MWMechanics::getEffectResistance(id, victim, 100.f, victim.getFatigueTerm(mRuntime.mStore), noMagnitude, rng);
        };
        const auto stageTravelMagic = [&](size_t recipient, ESM::RefId effect) {
            if (recipient >= playersCount || !true || !combat->teleportingEnabled) return;
            const auto* traveler = sharedPlayer(mBinding.mPlayers[recipient]);
            if (!traveler) throw std::invalid_argument("Player travel recipient disappeared");
            const auto staged = std::ranges::find(relocations, traveler->playerId(),
                &std::pair<PlayerId, Transform>::first);
            const auto origin = staged == relocations.end() ? traveler->transform() : staged->second;
            if (effect == ESM::MagicEffect::Mark) { combat->players[recipient].mark = origin; return; }
            auto destination = effect == ESM::MagicEffect::Recall ? combat->players[recipient].mark
                : mBinding.mIntervention
                    ? mBinding.mIntervention(origin, effect) : std::optional<Transform>{};
            if (!destination) return;
            if (staged == relocations.end()) relocations.emplace_back(traveler->playerId(), *destination);
            else staged->second = *destination;
        };
        std::vector<MagicImpactCue> magicImpactCues;
        const auto resolveEffects = [&](const PreparedInstantEffects& plan, int range, size_t index,
            MWMechanics::NpcStats& victim, uint64_t at, ActorCasterIdentity identity, uint64_t source,
            uint64_t kind, Misc::Rng::Generator& rng, const MWWorld::ESMStore& content,
            std::vector<ActorCampaignTimedEffect>& effects, bool lifecycle, bool uncapped,
            std::span<const uint64_t> ordinals = {}, MWMechanics::NpcStats* casterStats = nullptr,
            uint64_t presentationCommand = 0) {
            std::vector<ActorCasterIdentity> identities;
            identities.reserve(combat->actors.size());
            for (size_t i = 0; i < playersCount; ++i)
                identities.push_back({mBinding.mPlayers[i].value(), 1, combat->playerLives[i].generation});
            identities.push_back({mBinding.mNavigatingActor->actorId(), 2, life->generation});
            for (size_t i = 0; i + playersCount + 1 < combat->actors.size(); ++i)
                identities.push_back({combat->npcPlacements.at(i + 1), 2,
                    i < neighborLives.size() ? neighborLives[i].generation : 1});
            auto result = resolveExpandedEffects(plan, range, index, victim, identity, source, kind, at,
                *combat, effects, identities, content, rng, uncapped, mBinding.mClassicReflectedAbsorb,
                actorKinds, ordinals, casterStats, false, sunExposure, stageDisintegrate,
                [&](size_t recipient, ESM::RefId effect) {
                    if (effect == ESM::MagicEffect::Levitate) return levitationEnabled;
                    if (effect == ESM::MagicEffect::WaterWalking)
                    {
                        if (recipient >= playersCount)
                            return sceneForIndex(recipient).waterWalkingCastable(identities[recipient].id);
                        const auto* player = inputPlayers.findPlayer(mBinding.mPlayers[recipient]);
                        if (!player) throw std::invalid_argument("WaterWalking player context missing");
                        const auto& position = player->transform().position();
                        const auto ptr = mRuntime.ownerPtr(recipient);
                        const auto* npc = ptr.get<ESM::NPC>();
                        return collisionScene(player->transform().cell()).waterWalkingCastable(
                            {float(double(position.x()) / 1024), float(double(position.y()) / 1024),
                                float(double(position.z()) / 1024)}, npc->mBase->mRace,
                            ptr.getCellRef().getScale());
                    }
                    return !MWMechanics::equipmentMagicEffect(effect) || true;
                }, stageEquipmentMagic, stageTravelMagic,
                [&](size_t recipient, uint64_t ordinal, uint8_t outcome) {
                    if (kind > 2) return;
                    if (magicImpactCues.size() >= MaximumReplicatedMagicImpactCues) return;
                    const auto& target = identities[recipient];
                    MagicImpactCue cue{uint8_t(identity.kind), uint8_t(kind == 0 ? 0 : 1), identity.id,
                        std::max<uint64_t>(1, identity.life), presentationCommand ? presentationCommand : at, magicVisualRecord(kind == 0 ? 0 : 1, source), {}, uint8_t(range)};
                    cue.presentation = 1; cue.targetKind = uint8_t(target.kind); cue.target = target.id;
                    cue.targetLife = target.life; cue.ordinal = uint16_t(ordinal); cue.outcome = outcome;
                    magicImpactCues.push_back(std::move(cue));
                });
            for (size_t i = 0; i < result.deaths.size(); ++i)
                if (result.deaths[i]) recordActorDeath(i, *result.deaths[i]);
            for (size_t i = 0; i < combat->actors.size(); ++i)
            {
                const auto stats = loadCombatStats(content, combat->actors[i], effects, i, combatPlayers);
                combat->knockedDown[i] = stats.getHealth().getCurrent() > 0
                    && (fatigueKnockout(stats, true) || combat->knockedDown[i]);
            }
            return result.target;
        };
        const auto recordEffectDeath = [&](ActorCasterIdentity killer) { recordActorDeath(playersCount, killer); };
        const auto updateResources = [&](size_t index, const auto& previous, const auto& current, bool retainKnockout) {
            const auto death = updateEffectResources(*combat, index, mRuntime.mStore, previous, current, retainKnockout);
            if (death) recordActorDeath(index, *death);
        };
        if (combat)
            for (size_t index = 0; index < requestedWerewolf.size(); ++index)
            {
                if (!requestedWerewolf[index] || *requestedWerewolf[index] == combat->players[index].werewolf)
                    continue;
                if (respawn || dueRespawn || command && dynamic_cast<const EquipmentTransaction*>(areaDoorCommand(command.get())))
                    return {};
                auto& social = combat->players[index];
                const bool transformed = *requestedWerewolf[index];
                respawn = mRuntime.prepareWerewolfEquipment(index, transformed);
                changingWerewolfEquipment[index] = true;
                combat->swings[index].reset();
                const auto previous = timedEffects;
                std::erase_if(timedEffects, [index](const auto& effect) {
                    return effect.actor == index && effect.sourceKind <= 2;
                });
                updateResources(index, previous, timedEffects, true);
                {
                    Misc::Rng::Generator rng{combat->rng};
                    const auto beforeEquipment = timedEffects;
                    if (reconcileConstants(respawn->values(), index,
                            {mBinding.mPlayers[index].value(), 1, combat->playerLives[index].generation}, tick.value(), mRuntime.mStore,
                            true, timedEffects, &rng, true,
                            true, true,
                            true, false, false, levitationEnabled, true,
                            true, true, true, passiveResistance))
                        updateResources(index, beforeEquipment, timedEffects, true);
                    combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                }
                auto stats = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
                if (transformed)
                {
                    const float multiplier = mRuntime.mStore.get<ESM::GameSetting>()
                        .find("fWereWolfHealth")->mValue.getFloat();
                    if (!std::isfinite(multiplier) || multiplier <= 0.f
                        || stats.getHealth().getBase() <= 0.f)
                        throw std::invalid_argument("Werewolf health setting or base invalid");
                    const auto saved = MWMechanics::saveWerewolfStats(stats);
                    social.normalSkills = saved.skills;
                    social.normalAttributes = saved.attributes;
                    MWMechanics::applyWerewolfStats(stats, mRuntime.mStore);
                    social.drawState = uint64_t(MWMechanics::DrawState::Nothing);
                    social.selectedSpell = {};
                    social.selectedEnchantedItem = 0;
                    combat->playerCasts[index].reset();
                }
                else
                {
                    if (!social.normalSkills || !social.normalAttributes)
                        throw std::invalid_argument("Werewolf normal stats absent");
                    MWMechanics::restoreWerewolfStats(stats, mRuntime.mStore,
                        {*social.normalSkills, *social.normalAttributes});
                    social.normalSkills.reset();
                    social.normalAttributes.reset();
                }
                social.werewolf = transformed;
                transformedNow[index] = transformed;
                saveCombatStats(combat->actors[index], stats, timedEffects, index);
            }
        const auto awarenessPlayer = [&](size_t index, const MWMechanics::NpcStats& observer,
            const std::array<float, 3>& observerPosition, float yaw, ActorAiState* observerAi = nullptr) {
            const auto* player = sharedPlayer(mBinding.mPlayers[index]);
            if (!player || observer.isDead()) return false;
            auto victim = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
            addTimedResistance(victim, timedEffects, index);
            MWMechanics::AwarenessContext context;
            context.sneaking = player->locomotionMode() == LocomotionMode::Sneak;
            context.targetSneak = victim.getSkill(ESM::Skill::Sneak).getModified();
            context.observerSneak = observer.getSkill(ESM::Skill::Sneak).getModified();
            const auto position = player->transform().position();
            context.targetPosition = {float(double(position.x()) / 1024),
                float(double(position.y()) / 1024), float(double(position.z()) / 1024)};
            context.observerPosition = {observerPosition[0], observerPosition[1], observerPosition[2]};
            context.observerDirection = osg::Vec3f(std::sin(yaw), std::cos(yaw), 0.f);
            if (context.sneaking)
            {
                // Canonical locomotion supplies the explicit sneak stance.
                const auto equipment = candidateEquipmentValues(index);
                const auto boots = equipment.mSlots[MWWorld::InventoryStore::Slot_Boots];
                const auto item = std::ranges::find(equipment.mObjects, boots,
                    [](const auto& value) { return value.mRef.mRefNum; });
                if (boots.isSet() && item != equipment.mObjects.end())
                    context.bootWeight = MWWorld::visitInventoryRecord(mRuntime.mStore, item->mRef.mRefID,
                        [](const auto& record) { return record.mData.mWeight; });
            }
            const float targetScore = MWMechanics::awarenessTarget(mRuntime.mStore, victim, observer, context);
            const int detectChance = std::clamp(100 - static_cast<int>(targetScore), 0, 100);
            if (observerAi)
            {
                auto& pp = observerAi->ensurePlayer(mBinding.mPlayers[index].value());
                return checkCachedAwareness(pp, detectChance, tick.value(), combat->rng);
            }
            Misc::Rng::Generator rng{combat->rng};
            const bool detected = Misc::Rng::roll0to99(rng) >= targetScore;
            combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
            return detected;
        };
        const auto npcDetects = [&](size_t index, size_t observerIndex, const ActorSceneSnapshot& source) {
            auto observer = loadCombatStats(mRuntime.mStore, combat->actors[observerIndex], timedEffects, observerIndex, combatPlayers);
            addTimedResistance(observer, timedEffects, observerIndex);
            ActorAiState* ai = (observerIndex >= playersCount && observerIndex - playersCount < combat->actorAi.size())
                ? &combat->actorAi[observerIndex - playersCount] : nullptr;
            return awarenessPlayer(index, observer, source.mPosition, source.mYaw, ai);
        };
        const auto crimeWitnesses = [&](size_t index, bool includeSelectedOutsideRadius,
            const auto& observe) {
            const auto* player = sharedPlayer(mBinding.mPlayers[index]);
            if (!player) return;
            const auto& settings = mRuntime.mStore.get<ESM::GameSetting>();
            const float radius = settings.find("fAlarmRadius")->mValue.getFloat();
            if (!std::isfinite(radius) || radius < 0.f || radius > 1e7f)
                throw std::invalid_argument("Native crime alarm radius invalid");
            const auto position = player->transform().position();
            const std::array<float, 3> target{float(double(position.x()) / 1024),
                float(double(position.y()) / 1024), float(double(position.z()) / 1024) + 64.f};
            for (const auto& witness : mBinding.mCrimeWitnesses)
            {
                if (witness.cell != player->transform().cell()) continue;
                const bool selected = witness.placement == before.mActor;
                const auto neighbors = true
                    ? mBinding.mNavigatingActor->neighborSnapshots() : std::vector<ActorSceneSnapshot>{};
                const auto neighbor = std::ranges::find(neighbors, witness.placement, &ActorSceneSnapshot::mActor);
                const bool simulatedNeighbor = neighbor != neighbors.end();
                if (simulatedNeighbor)
                {
                    const size_t adjacent = size_t(neighbor - neighbors.begin());
                    if (neighborLives[adjacent].respawnTick || combat->actors[adjacent + playersCount + 1][8][2] <= 0.f)
                        continue;
                }
                if (selected && (life->respawnTick || combat->knockedDown[playersCount]
                    || combat->actors[playersCount][8][2] <= 0.f)) continue;
                const auto* npc = mRuntime.mStore.get<ESM::NPC>().search(witness.base);
                if (!npc) continue;
                const std::array<float, 3> from{selected ? before.mPosition[0]
                        : simulatedNeighbor ? neighbor->mPosition[0]
                        : float(double(witness.position.x()) / 1024),
                    selected ? before.mPosition[1] : simulatedNeighbor ? neighbor->mPosition[1]
                        : float(double(witness.position.y()) / 1024),
                    (selected ? before.mPosition[2]
                        : simulatedNeighbor ? neighbor->mPosition[2]
                        : float(double(witness.position.z()) / 1024)) + 64.f};
                float distance2 = 0.f;
                for (size_t axis = 0; axis < 3; ++axis)
                    distance2 += (target[axis] - from[axis]) * (target[axis] - from[axis]);
                if (distance2 > radius * radius && !(selected && includeSelectedOutsideRadius)) continue;
                if (!collisionScene(witness.cell).lineOfSight(from, target)) continue;
                bool aware;
                if (selected) aware = npcDetects(index, playersCount, before);
                else if (simulatedNeighbor)
                    aware = npcDetects(index, size_t(neighbor - neighbors.begin()) + playersCount + 1, *neighbor);
                else
                {
                    MWWorld::ManualRef reference(mRuntime.mStore, witness.base);
                    const auto ptr = reference.getPtr();
                    aware = awarenessPlayer(index, ptr.getClass().getNpcStats(ptr),
                        {from[0], from[1], from[2] - 64.f}, witness.yaw);
                }
                if (!aware) continue;
                observe(witness, *npc, selected, std::sqrt(distance2));
            }
        };
        const auto isOwnedByOther = [&](size_t offenderIdx, const ESM::RefId& ownerId,
            const ESM::RefId& ownerFaction, int ownerFactionRank) -> bool {
            if (ownerId.empty() && ownerFaction.empty())
                return false;
            if (!ownerFaction.empty())
            {
                const auto fIt = std::ranges::find(combat->players[offenderIdx].factions,
                    ownerFaction, &ActorCampaignCombat::PlayerAi::Faction::id);
                if (fIt != combat->players[offenderIdx].factions.end()
                    && !fIt->expelled && fIt->rank >= ownerFactionRank)
                    return false;
                return true;
            }
            return ownerId != "player";
        };
        const auto addStolenItem = [&](size_t offenderIdx, const ESM::RefId& itemId,
            const ESM::RefId& ownerId, uint32_t count) {
            if (!combat || itemId.empty() || count == 0 || offenderIdx >= combat->players.size()) return;
            auto& stolen = combat->players[offenderIdx].stolenItems;
            for (auto& e : stolen)
            {
                if (e.itemId == itemId && e.ownerId == ownerId)
                {
                    e.count = uint32_t(std::min<uint64_t>(uint64_t(e.count) + count, 10'000'000u));
                    return;
                }
            }
            if (stolen.size() < MaximumStolenItemEntries)
                stolen.push_back({ itemId, ownerId, count });
        };
        const auto buildAllSkillsSnapshot = [&](size_t pIdx) -> std::array<AllSkillSnapshot, ReplicatedAllSkillCount> {
            std::array<AllSkillSnapshot, ReplicatedAllSkillCount> out{};
            const auto stats = loadCombatStats(mRuntime.mStore, combat->actors[pIdx], timedEffects, pIdx, combatPlayers);
            for (int si = 0; si < ESM::Skill::Length && si < int(ReplicatedAllSkillCount); ++si)
            {
                const auto& sk = stats.getSkill(ESM::Skill::indexToRefId(si));
                out[si] = AllSkillSnapshot{ sk.getBase(), sk.getProgress() };
            }
            return out;
        };
        const auto calmWitnessesForPaidCrime = [&](size_t pIdx) {
            if (!combat || pIdx >= combat->players.size()) return;
            auto& pai = combat->players[pIdx];
            const uint64_t pidVal = mBinding.mPlayers[pIdx].value();
            pai.bounty = 0;
            pai.crimeDisposition = 0;
            pai.paidCrimeId = pai.currentCrimeId;
            pai.activeArrest.reset();
            std::erase_if(pai.engagements, [&](const auto& e) {
                const auto pit = std::ranges::find(combat->npcPlacements, e.witness);
                if (pit == combat->npcPlacements.end()) return true;
                const size_t k = size_t(pit - combat->npcPlacements.begin());
                if (k >= combat->actorAi.size()) return true;
                const auto base = mRuntime.ownerPtr(combatOwner(playersCount + k)).getCellRef().getRefId();
                if (isGuardRef(mRuntime.mStore, base)) return true;
                const auto* pp = combat->actorAi[k].findPlayer(pidVal);
                return !pp || (pp->crimeId >= 0 && pp->crimeId <= pai.paidCrimeId);
            });
            for (size_t k = 0; k < combat->actorAi.size(); ++k)
            {
                auto& ai = combat->actorAi[k];
                const auto base = mRuntime.ownerPtr(combatOwner(playersCount + k)).getCellRef().getRefId();
                const bool guard = isGuardRef(mRuntime.mStore, base);
                if (auto* pp = ai.findPlayer(pidVal))
                {
                    if (guard || (pp->crimeId >= 0 && pp->crimeId <= pai.paidCrimeId))
                    {
                        pp->pursuing = false;
                        pp->alarmed = false;
                        pp->attackedBy = false;
                        pp->fightBoost = 0;
                        pp->friendlyHits = 0;
                        ai.clearPackagesOfKind(AiPackageKind::Pursue);
                        if (ai.combatTargetKind == 1 && ai.combatTarget == pidVal)
                        {
                            ai.combatTarget = 0;
                            ai.combatTargetKind = 0;
                            ai.combatTargetLife = 0;
                        }
                    }
                }
            }
        };
        const auto escalateGuardsForResistArrest = [&](size_t pIdx, uint64_t guardPlacement) {
            if (!combat || pIdx >= combat->players.size()) return;
            auto& pai = combat->players[pIdx];
            const uint64_t pidVal = mBinding.mPlayers[pIdx].value();
            pai.activeArrest.reset();
            activeDialogues.erase(pidVal);
            const auto engageGuard = [&](size_t k) {
                if (k >= combat->npcPlacements.size() || k >= combat->actorAi.size()) return;
                const uint64_t placementId = combat->npcPlacements[k];
                auto& ai = combat->actorAi[k];
                auto& pp = ai.ensurePlayer(pidVal);
                pp.pursuing = false;
                pp.attackedBy = true;
                pp.fightBoost = std::max(pp.fightBoost, 100 - ai.fight);
                ai.clearPackagesOfKind(AiPackageKind::Pursue);
                if (std::ranges::none_of(pai.engagements, [&](const auto& e) { return e.witness == placementId; })
                    && pai.engagements.size() < 128)
                    pai.engagements.insert(std::lower_bound(pai.engagements.begin(), pai.engagements.end(),
                        placementId, [](const auto& e, uint64_t id) { return e.witness < id; }),
                        { placementId, tick.value(), 100 });
            };
            for (size_t k = 0; k < combat->actorAi.size(); ++k)
            {
                const uint64_t pl = combat->npcPlacements[k];
                const auto base = mRuntime.ownerPtr(combatOwner(playersCount + k)).getCellRef().getRefId();
                if (!isGuardRef(mRuntime.mStore, base)) continue;
                const auto* pp = combat->actorAi[k].findPlayer(pidVal);
                if (pl == guardPlacement || (pp && pp->pursuing))
                    engageGuard(k);
            }
        };
        const auto reportCrime = [&](size_t offenderIdx, MWMechanics::CrimeOffense offense,
            uint64_t victimPlacement, int valueArg, const ESM::RefId& ownerId,
            const ESM::RefId& ownerFaction, int ownerFactionRank, bool victimAlwaysAware = false) -> bool {
            if (!combat || offenderIdx >= combat->players.size()) return false;
            const auto* player = sharedPlayer(mBinding.mPlayers[offenderIdx]);
            if (!player) return false;
            const auto& settings = mRuntime.mStore.get<ESM::GameSetting>();
            const auto tariff = MWMechanics::crimeTariff(settings, offense, valueArg);
            const uint64_t pidVal = mBinding.mPlayers[offenderIdx].value();
            auto& pai = combat->players[offenderIdx];
            const int32_t candidateCrimeId = pai.currentCrimeId + 1;
            bool reported = false;
            std::vector<uint64_t> processedWitnesses;
            const auto voiceTopic = (offense == MWMechanics::CrimeOffense::Theft
                || offense == MWMechanics::CrimeOffense::Pickpocket) ? std::string_view("Thief")
                : (offense == MWMechanics::CrimeOffense::Trespassing
                    || offense == MWMechanics::CrimeOffense::SleepingInOwnedBed) ? std::string_view("Intruder")
                : std::string_view("Attack");
            const auto handleWitness = [&](uint64_t witnessPlacement, const ESM::NPC& npc,
                bool isVictim, float distance) {
                if (std::ranges::find(processedWitnesses, witnessPlacement) != processedWitnesses.end())
                    return;
                processedWitnesses.push_back(witnessPlacement);
                ActorAiState* wAi = nullptr;
                size_t wNpcIdx = SIZE_MAX;
                const auto pit = std::ranges::find(combat->npcPlacements, witnessPlacement);
                if (pit != combat->npcPlacements.end())
                {
                    const size_t k = size_t(pit - combat->npcPlacements.begin());
                    wNpcIdx = playersCount + k;
                    if (k < combat->actorAi.size()) wAi = &combat->actorAi[k];
                }
                const int alarm = wAi ? effectiveAlarm(*wAi) : std::clamp(int(npc.mAiData.mAlarm), 0, 100);
                const int baseFight = wAi ? effectiveFight(*wAi, pidVal) : std::clamp(int(npc.mAiData.mFight), 0, 100);
                const bool isGuard = isGuardRecord(&npc);
                if (alarm >= 100 || (isGuard && alarm > 0))
                    reported = true;
                const float disp = float(npc.mNpdt.mDisposition)
                    + MWMechanics::crimeDisposition(pai.crimeDisposition, pai.bounty,
                        settings.find("fDispCrimeMod")->mValue.getFloat());
                const float distBias = MWMechanics::fightDistanceBias(distance,
                    settings.find("iFightDistanceBase")->mValue.getInteger(),
                    settings.find("fFightDistanceMultiplier")->mValue.getFloat());
                const float dispBias = MWMechanics::fightDispositionBias(disp,
                    settings.find("fFightDispMult")->mValue.getFloat());
                const int provocation = isVictim ? tariff.victimFight : tariff.bystanderFight;
                const int boost = MWMechanics::witnessFightBoost(baseFight, alarm, provocation, distBias, dispBias);
                if (wAi)
                {
                    auto& pp = wAi->ensurePlayer(pidVal);
                    pp.alarmed = true;
                    pp.crimeId = candidateCrimeId;
                    if (tariff.appliesDisp)
                    {
                        const int dispDelta = isVictim ? tariff.victimDisp : tariff.bystanderDisp;
                        pp.dispositionDelta = std::clamp(pp.dispositionDelta + dispDelta, -100, 100);
                    }
                    if (isVictim && (offense == MWMechanics::CrimeOffense::Assault
                        || offense == MWMechanics::CrimeOffense::Pickpocket))
                    {
                        wAi->attacked = true;
                        pp.attackedBy = true;
                        pp.fightBoost = std::max(pp.fightBoost, std::max(0, 100 - wAi->fight));
                    }
                    else
                    {
                        pp.fightBoost = std::min(100, pp.fightBoost + boost);
                    }
                    const int finalFight = effectiveFight(*wAi, pidVal);
                    if (finalFight >= 100 && !isGuard)
                    {
                        if (std::ranges::none_of(pai.engagements,
                                [&](const auto& e) { return e.witness == witnessPlacement; })
                            && pai.engagements.size() < 128)
                            pai.engagements.insert(std::lower_bound(pai.engagements.begin(), pai.engagements.end(),
                                witnessPlacement, [](const auto& e, uint64_t id) { return e.witness < id; }),
                                { witnessPlacement, tick.value(), finalFight });
                    }
                    else if (isGuard && (isVictim || offense == MWMechanics::CrimeOffense::Murder))
                    {
                        // Guard victim of assault or witnessing murder immediately responds.
                        if (isVictim && offense == MWMechanics::CrimeOffense::Assault)
                        {
                            if (std::ranges::none_of(pai.engagements,
                                    [&](const auto& e) { return e.witness == witnessPlacement; })
                                && pai.engagements.size() < 128)
                                pai.engagements.insert(std::lower_bound(pai.engagements.begin(), pai.engagements.end(),
                                    witnessPlacement, [](const auto& e, uint64_t id) { return e.witness < id; }),
                                    { witnessPlacement, tick.value(), 100 });
                        }
                    }
                    if (wNpcIdx != SIZE_MAX)
                    {
                        const auto snap = wNpcIdx == playersCount ? before
                            : mBinding.mNavigatingActor->neighborSnapshots().at(wNpcIdx - (playersCount + 1));
                        emitVoiceCue(wNpcIdx, snap, voiceTopic, int(disp), 90);
                    }
                }
                else if (baseFight + boost >= 100 && !isGuard)
                {
                    if (std::ranges::none_of(pai.engagements,
                            [&](const auto& e) { return e.witness == witnessPlacement; })
                        && pai.engagements.size() < 128)
                        pai.engagements.insert(std::lower_bound(pai.engagements.begin(), pai.engagements.end(),
                            witnessPlacement, [](const auto& e, uint64_t id) { return e.witness < id; }),
                            { witnessPlacement, tick.value(), baseFight + boost });
                }
            };
            crimeWitnesses(offenderIdx, victimPlacement == before.mActor, [&](const auto& witness,
                const ESM::NPC& npc, bool, float distance) {
                const bool isVictim = victimPlacement != 0 && witness.placement == victimPlacement;
                handleWitness(witness.placement, npc, isVictim, distance);
            });
            // Victim of assault/pickpocket is aware even outside fAlarmRadius (stock OpenMW).
            if (victimAlwaysAware && victimPlacement != 0
                && std::ranges::find(processedWitnesses, victimPlacement) == processedWitnesses.end())
            {
                const auto pit = std::ranges::find(combat->npcPlacements, victimPlacement);
                if (pit != combat->npcPlacements.end())
                {
                    const size_t k = size_t(pit - combat->npcPlacements.begin());
                    const size_t vIdx = playersCount + k;
                    const bool alive = combat->actors[vIdx][8][2] > 0.f && !combat->knockedDown[vIdx]
                        && (k == 0 ? (!life || !life->respawnTick) : !neighborLives[k - 1].respawnTick);
                    if (alive)
                    {
                        const auto ptr = mRuntime.ownerPtr(combatOwner(vIdx));
                        if (ptr.getType() == ESM::NPC::sRecordId)
                            handleWitness(victimPlacement, *ptr.get<ESM::NPC>()->mBase, true, 0.f);
                    }
                }
            }
            if (!reported)
                return false;
            pai.currentCrimeId = candidateCrimeId;
            const int addedBounty = std::max(0, tariff.bounty);
            if (addedBounty > 10'000'000 - pai.bounty)
                pai.bounty = 10'000'000;
            else
                pai.bounty += addedBounty;
            // Faction expulsion when assaulting/murdering/stealing from a member or faction property.
            const auto expelIfFaction = [&](const ESM::RefId& fac) {
                if (fac.empty()) return;
                const auto fIt = std::ranges::find(pai.factions, fac, &ActorCampaignCombat::PlayerAi::Faction::id);
                if (fIt != pai.factions.end()) fIt->expelled = true;
            };
            expelIfFaction(ownerFaction);
            if (victimPlacement != 0)
            {
                if (const auto pit = std::ranges::find(combat->npcPlacements, victimPlacement);
                    pit != combat->npcPlacements.end())
                {
                    const auto ptr = mRuntime.ownerPtr(combatOwner(playersCount + size_t(pit - combat->npcPlacements.begin())));
                    if (ptr.getType() == ESM::NPC::sRecordId)
                        expelIfFaction(ptr.get<ESM::NPC>()->mBase->mFaction);
                }
            }
            if (!ownerId.empty())
                if (const auto* ownerNpc = mRuntime.mStore.get<ESM::NPC>().search(ownerId))
                    expelIfFaction(ownerNpc->mFaction);
            const auto* msgGmst = settings.search("sCrimeMessage");
            const std::string crimeMsg = msgGmst ? msgGmst->mValue.getString() : std::string("Your crime has been reported.");
            auto& notes = tickNotifications[mBinding.mPlayers[offenderIdx]];
            if (notes.size() < 4 && std::ranges::find(notes, crimeMsg) == notes.end())
                notes.push_back(crimeMsg);
            return true;
        };
        if (combat)
            for (size_t index = 0; index < transformedNow.size(); ++index)
            {
                if (!transformedNow[index]) continue;
                bool detected = false, reported = false;
                crimeWitnesses(index, false, [&](const auto&, const ESM::NPC& npc, bool, float) {
                    detected = true;
                    reported |= npc.mAiData.mAlarm > 0;
                });
                if (!detected) continue;
                auto& social = combat->players[index];
                social.knownWerewolf = true;
                if (reported)
                {
                    const int bounty = mRuntime.mStore.get<ESM::GameSetting>()
                        .find("iWereWolfBounty")->mValue.getInteger();
                    if (bounty < 0 || bounty > 10'000'000 - social.bounty)
                        throw std::invalid_argument("Native werewolf bounty outside bounds");
                    social.bounty += bounty;
                }
            }
        const auto breakInvisibility = [&](size_t index) {
            const auto previous = timedEffects;
            const auto invisibility = uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Invisibility));
            std::erase_if(timedEffects, [&](const auto& effect) {
                return effect.actor == index && effect.sourceKind != 3 && effect.sourceKind != 5 && effect.effectIndex == invisibility;
            });
            // Stock purges the applied passive effect while retaining its source.
            // Reconciliation must not reinstall it or reroll other source ordinals.
            for (auto& effect : timedEffects)
                if (effect.actor == index && (effect.sourceKind == 3 || effect.sourceKind == 5) && effect.effectIndex == invisibility)
                    effect.magnitude = 0.f;
            if (timedEffects != previous)
                updateResources(index, previous, timedEffects, true);
        };
        const auto retaliate = [&](MWMechanics::NpcStats& attacker, const MWMechanics::NpcStats& victim,
            size_t attackerIndex, size_t victimIndex, Misc::Rng::Generator& rng) {
            float destruction = attacker.getSkill(ESM::Skill::Destruction).getModified();
            if (attackerIndex >= playersCount)
            {
                const auto ptr = mRuntime.ownerPtr(combatOwner(attackerIndex));
                if (ptr.getType() == ESM::Creature::sRecordId) destruction = ptr.get<ESM::Creature>()->mBase->mData.mMagic;
            }
            const bool alive = attacker.getHealth().getCurrent() > 0;
            const MWWorld::TimeStamp deathTime{};
            for (const auto damage : MWMechanics::elementalShieldDamage(mRuntime.mStore, attacker, destruction, victim, rng))
                if (damage)
                {
                    if (!std::isfinite(*damage) || *damage < 0 || *damage > 1'000'000)
                        throw std::invalid_argument("Native elemental shield damage invalid");
                    MWMechanics::adjustDynamicStatValue(attacker, 0, -*damage, false, false, &deathTime);
                }
            combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
            if (alive && attacker.getHealth().getCurrent() <= 0)
                recordActorDeath(attackerIndex, magicCaster(victimIndex).identity);
        };
        if (combat && hasParalysis(timedEffects, playersCount))
        { step.reset(); after = before; melee = mIdleMelee; target = 0; contact = false; }
        if (combat)
        {
            for (size_t index = 0; index < combat->actors.size(); ++index)
            {
                const bool awake = index >= playersCount ? npcAreaActive(index) : std::ranges::any_of(inputPlayers.activeSessions(), [&](const auto& session) {
                        return session.playerId() == mBinding.mPlayers[index];
                    });
                if (!awake || combat->actors[index][8][2] <= 0) continue;
                if (combat->hitRecoveryTicks[index])
                    --combat->hitRecoveryTicks[index];
                auto stats = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
                MWMechanics::restoreCombatFatigue(stats, mRuntime.mStore, seconds);
                for (const auto& [owner, frame] : controlledPlayers) if (owner == index)
                {
                    auto fatigue = stats.getFatigue();
                    fatigue.setCurrent(fatigue.getCurrent() - frame.mFatigueCost, fatigue.getCurrent() < 0.f);
                    stats.setFatigue(fatigue);
                }
                if (combat->knockedDown[index] && !hasParalysis(timedEffects, index))
                {
                    const auto& bound = (*mBinding.mBoundHits)[index];
                    const auto& clip = combat->hitKnockdown[index] ? bound.knockdown : bound.knockout;
                    auto& frame = combat->knockoutFrame[index];
                    frame = clip.advance(frame, !combat->hitKnockdown[index] && fatigueKnockout(stats, true));
                    if (frame == clip.stop)
                    { frame = 0; combat->knockedDown[index] = false; combat->hitKnockdown[index] = false; }
                }
                combat->knockedDown[index] = stats.getHealth().getCurrent() > 0
                    && (fatigueKnockout(stats, true)
                        || (combat->knockedDown[index]));
                saveCombatStats(combat->actors[index], stats, timedEffects, index);
            }
            if (combat->knockedDown[playersCount] || hasParalysis(timedEffects, playersCount))
            {
                step.reset(); after = before; report.status = Diagnostics::Status::Idle;
                melee = mIdleMelee;
                target = 0; contact = false;
            }
        }
        const auto effectiveEncumbrance = [&](size_t idx, const MWMechanics::NpcStats& actorStats) {
            const float capacity = actorStats.getAttribute(ESM::Attribute::Strength).getModified()
                * mRuntime.mStore.get<ESM::GameSetting>().find("fEncumbranceStrMult")->mValue.getFloat();
            float feather = 0.f, burden = 0.f;
            const auto featherIdx = uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Feather));
            const auto burdenIdx = uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Burden));
            for (const auto& eff : timedEffects)
                if (eff.actor == idx)
                {
                    if (eff.effectIndex == featherIdx) feather += eff.magnitude;
                    else if (eff.effectIndex == burdenIdx) burden += eff.magnitude;
                }
            const float weight = std::max(0.f, mRuntime.storage(combatOwner(idx)).getWeight() - feather + burden);
            return weight == 0.f ? 0.f : capacity <= 0.f ? 1.f + 1e-6f : weight / capacity;
        };
        if (waitRest)
            for (size_t index = 0; index < combat->actors.size(); ++index)
            {
                const bool participant = index < playersCount && std::ranges::any_of(players.activeSessions(),
                    [&](const auto& session) { return session.playerId() == mBinding.mPlayers[index]; });
                // Stock waiting restores fatigue for nearby actors; sleeping
                // restores health/magicka for the resting participants only.
                if ((!participant && (!npcAreaActive(index) || waitRest->mode() == WaitRestMode::Rest))
                    || combat->actors[index][8][2] <= 0) continue;
                auto stats = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers,
                    index < playersCount && combat->players[index].werewolf);
                double magickaHours = waitRest->hours();
                if (waitRest->mode() == WaitRestMode::Rest)
                    for (const auto& effect : timedEffects)
                    {
                        if (effect.actor != index || effect.magnitude <= 0 || effect.effectIndex
                            != uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::StuntedMagicka))) continue;
                        if (effect.expiresTick == UINT64_MAX) { magickaHours = 0; break; }
                        const auto remaining = effect.expiresTick > tick.value() ? effect.expiresTick - tick.value() : 0;
                        magickaHours = std::min(magickaHours, std::max(0.0,
                            double(waitRest->hours()) - double(remaining) * timeScale / (30.0 * 3600.0)));
                    }
                const float encumbrance = effectiveEncumbrance(index, stats);
                MWMechanics::restoreWaitRestStats(stats, mRuntime.mStore, waitRest->hours(),
                    waitRest->mode() == WaitRestMode::Rest, encumbrance, magickaHours);
                saveCombatStats(combat->actors[index], stats, timedEffects, index);
                if (!command && skipSeconds > 0.0)
                {
                    const auto* rate = mRuntime.mStore.get<ESM::GameSetting>().search("fMagicItemRechargePerSecond");
                    const double gain = rate ? double(rate->mValue.getFloat()) * skipSeconds : 0.0;
                    if (std::isfinite(gain) && gain > 0.0)
                    {
                        const size_t owner = combatOwner(index);
                        for (const auto& item : candidateEquipmentValues(owner).mObjects)
                        {
                            if (item.mRef.mCount <= 0 || item.mRef.mEnchantmentCharge < 0.f) continue;
                            const auto record = MWWorld::inventoryItemRecord(mRuntime.mStore, item.mRef.mRefID);
                            if (record.mEnchant.empty()) continue;
                            const auto* ench = mRuntime.mStore.get<ESM::Enchantment>().search(record.mEnchant);
                            if (!ench || (ench->mData.mType != ESM::Enchantment::WhenUsed
                                && ench->mData.mType != ESM::Enchantment::WhenStrikes)) continue;
                            const float maxCharge = float(ench->mData.mCharge);
                            if (maxCharge <= 0.f || item.mRef.mEnchantmentCharge >= maxCharge) continue;
                            const float after = float(std::min<double>(maxCharge, double(item.mRef.mEnchantmentCharge) + gain));
                            if (after > item.mRef.mEnchantmentCharge
                                && std::ranges::none_of(charges, [&](const auto& c) { return c.item == item.mRef.mRefNum; }))
                                charges.push_back(ItemCharge{owner, item.mRef.mRefNum, item.mRef.mEnchantmentCharge, after, false});
                        }
                    }
                }
            }
        const uint64_t elapsedTicks = tick.value() - mActorTick;
        for (auto& effect : timedEffects)
        {
            const auto id = effect.effectIndex || effect.source
                ? ESM::MagicEffect::indexToRefId(int(effect.effectIndex))
                : ESM::MagicEffect::ResistMagicka;
            if ((effect.sourceKind == 3 || effect.sourceKind == 5) && !timedRestore(id)
                && !permanentStatEffect(id) && id != ESM::MagicEffect::DisintegrateWeapon
                && id != ESM::MagicEffect::DisintegrateArmor && !(timedDamage(id))
                && !(absorbDynamic(id) >= 0))
                continue; // Equipped and authored passive sources are timeless overlays.
            bool paused = effect.actor >= playersCount && !npcAreaActive(size_t(effect.actor));
            if (effect.actor < playersCount)
                paused = std::ranges::none_of(players.activeSessions(), [&](const auto& session) {
                    return session.playerId() == mBinding.mPlayers[size_t(effect.actor)];
                });
            if (paused)
            {
                if (effect.sourceKind == 3 || effect.sourceKind == 4 || effect.sourceKind == 5) continue;
                if (effect.expiresTick > UINT64_MAX - elapsedTicks)
                    throw std::invalid_argument("Paused native timed effect deadline exhausted");
                effect.expiresTick += elapsedTicks;
            }
            else if (combat && (effect.effectIndex || effect.source))
            {
                const auto* source = (effect.sourceKind == 4 || (effect.sourceKind == 5))
                    ? spellBySource(mRuntime.mStore, effect.source) : nullptr;
                const bool corprusOnce = true
                    && ((source && MWMechanics::Spells::hasCorprusEffect(source))
                        || (effect.sourceKind == 3
                            && std::ranges::any_of(timedEffects, [&](const auto& marker) {
                                return marker.actor == effect.actor && marker.sourceKind == effect.sourceKind
                                    && marker.source == effect.source && marker.effectIndex
                                        == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Corprus));
                            })))
                    && (mRuntime.mStore.get<ESM::MagicEffect>().find(id)->mData.mFlags & ESM::MagicEffect::AppliedOnce);
                if (!corprusOnce && (timedDamage(id) || timedRestore(id) || absorbDynamic(id) >= 0
                    || permanentStatEffect(id) || id == ESM::MagicEffect::DisintegrateWeapon
                    || id == ESM::MagicEffect::DisintegrateArmor)
                    && combat->actors[size_t(effect.actor)][8][2] > 0)
                {
                    const uint64_t from = std::max(mActorTick, effect.startTick);
                    const uint64_t until = std::min(tick.value(), effect.expiresTick);
                    const double duration = double(until > from ? until - from : 0) / 30.0
                        + (waitRest ? std::min(skipSeconds, double(effect.expiresTick > tick.value()
                            ? effect.expiresTick - tick.value() : 0) / 30.0) : 0.0);
                    if (duration > 0)
                    {
                        auto victim = loadCombatStats(mRuntime.mStore, combat->actors[size_t(effect.actor)],
                            timedEffects, size_t(effect.actor), combatPlayers);
                        const int stat = absorbDynamic(id) >= 0 ? absorbDynamic(id) : id == ESM::MagicEffect::DamageMagicka
                                || id == ESM::MagicEffect::RestoreMagicka ? 1
                            : id == ESM::MagicEffect::DamageFatigue
                                || id == ESM::MagicEffect::RestoreFatigue ? 2 : 0;
                        const float amount = effect.magnitude * float(duration)
                            * (id == ESM::MagicEffect::SunDamage ? sunExposure(size_t(effect.actor)) : 1.f);
                        if (id == ESM::MagicEffect::DisintegrateWeapon
                            || id == ESM::MagicEffect::DisintegrateArmor)
                            stageDisintegrate(size_t(effect.actor), id, amount);
                        else if (permanentStatEffect(id))
                        {
                            ESM::ENAMstruct entry{}; entry.mEffectID = id;
                            if (effect.argument <= 8) entry.mAttribute = ESM::Attribute::indexToRefId(int(effect.argument) - 1);
                            else entry.mSkill = ESM::Skill::indexToRefId(int(effect.argument) - 9);
                            applySafePermanentStatEffect(victim, entry, amount, mRuntime.mStore, timedEffects,
                                size_t(effect.actor), effect.sourceKind == 5, size_t(effect.actor) < playersCount);
                        }
                        else if (absorbDynamic(id) >= 0)
                        {
                            const auto recipient = effect.beneficiary ? size_t(effect.beneficiary - 1) : combat->actors.size();
                            const bool available = recipient < combat->actors.size() && combat->actors[recipient][8][2] > 0
                                && (recipient >= playersCount ? npcAreaActive(recipient) : std::ranges::any_of(players.activeSessions(),
                                    [&](const auto& session) { return session.playerId() == mBinding.mPlayers[recipient]; }));
                            const MWWorld::TimeStamp deathTime{};
                            if (available && recipient != effect.actor)
                            {
                                auto caster = loadCombatStats(mRuntime.mStore, combat->actors[recipient], timedEffects, recipient, combatPlayers);
                                MWMechanics::absorbDynamicStat(victim, &caster, stat, amount, &deathTime);
                                saveCombatStats(combat->actors[recipient], caster, timedEffects, recipient);
                            }
                            else MWMechanics::absorbDynamicStat(victim, available ? &victim : nullptr, stat, amount, &deathTime);
                        }
                        else if (timedRestore(id))
                        {
                            if (stat == 0) MWMechanics::restoreHealth(victim, amount);
                            else MWMechanics::restoreDynamicStat(victim, stat, amount);
                        }
                        else
                        {
                            // The composed life image owns the authoritative death tick.
                            const MWWorld::TimeStamp deathTime{};
                            MWMechanics::adjustDynamicStatValue(victim, stat, -amount,
                                stat == 2 && mBinding.mUncappedDamageFatigue, false, &deathTime);
                        }
                        if (absorbDynamic(id) == 0 && victim.isDead() && victim.getHealth().getCurrent() > 0)
                            victim.setHealth(MWMechanics::DynamicStat<float>(0.f), MWWorld::TimeStamp{});
                        saveCombatStats(combat->actors[size_t(effect.actor)], victim, timedEffects,
                            size_t(effect.actor));
                        if (true)
                            combat->knockedDown[size_t(effect.actor)] = victim.getHealth().getCurrent() > 0
                                && (fatigueKnockout(victim, true)
                                    || (combat->knockedDown[size_t(effect.actor)]));
                        if (victim.getHealth().getCurrent() <= 0)
                            recordActorDeath(size_t(effect.actor),
                                {effect.caster, effect.casterKind, effect.casterLife});
                    }
                }
            }
        }
        if (waitRest)
        {
            for (auto& effect : timedEffects)
            {
                const bool awake = effect.actor >= playersCount ? npcAreaActive(size_t(effect.actor)) : std::ranges::any_of(players.activeSessions(),
                    [&](const auto& session) { return session.playerId() == mBinding.mPlayers[size_t(effect.actor)]; });
                if (!awake || effect.expiresTick == UINT64_MAX) continue;
                const auto remaining = effect.expiresTick > tick.value() ? effect.expiresTick - tick.value() : 0;
                effect.expiresTick = remaining <= skippedTicks ? tick.value() : effect.expiresTick - skippedTicks;
            }
            if (combat)
                for (size_t k = 0; k < combat->actorAi.size(); ++k)
                    if (npcAreaActive(playersCount + k))
                        fastForwardActorAi(combat->actorAi[k], float(waitRest->hours()));
        }
        const bool hadTimedEffects = !timedEffects.empty();
        std::vector<ActorCampaignTimedEffect> beforeExpiry;
        std::vector<uint8_t> expiredActors;
        bool anyExpired = false;
        if (hadTimedEffects)
        {
            const bool willExpire = std::ranges::any_of(timedEffects, [tick](const auto& effect) {
                return effect.expiresTick <= tick.value();
            });
            if (willExpire)
            {
                beforeExpiry = timedEffects;
                expiredActors.assign(combat ? combat->actors.size() : 0, 0);
                for (const auto& effect : timedEffects)
                    if (effect.expiresTick <= tick.value())
                    {
                        if (effect.actor < expiredActors.size()) expiredActors[effect.actor] = 1;
                        if (effect.beneficiary && effect.beneficiary - 1 < expiredActors.size())
                            expiredActors[effect.beneficiary - 1] = 1;
                    }
                std::erase_if(timedEffects, [tick](const auto& effect) { return effect.expiresTick <= tick.value(); });
                anyExpired = true;
            }
        }
        const size_t effectsBeforeSync = timedEffects.size();
        syncEquipmentMagic();
        const bool equipmentMagicChanged = anyExpired || (timedEffects.size() != effectsBeforeSync);
        if (combat && anyExpired)
            for (size_t actor = 0; actor < combat->actors.size(); ++actor)
                if (expiredActors[actor])
                    updateResources(actor, beforeExpiry, timedEffects, true);
        const bool levitationChanged = combat && mCombat && combat->levitationEnabled != mCombat->levitationEnabled;
        const bool inventoryMaybeChanged = (command && !command->changesDoorsOnly()) || !wear.empty()
            || !charges.empty() || bool(respawn) || equipmentMagicChanged || levitationChanged;
        std::vector<uint8_t> nextConstantReconciled = (inventoryMaybeChanged || mConstantReconciled.size() != (combat ? combat->actors.size() : 0))
            ? std::vector<uint8_t>(combat ? combat->actors.size() : 0, 0) : mConstantReconciled;
        if (combat)
        {
            for (size_t actorIndex = 0; actorIndex < combat->actors.size(); ++actorIndex)
            {
                if (actorIndex < playersCount && ((!mBinding.mCharacters[actorIndex])
                    || (combat->actors[actorIndex][8][2] <= 0)))
                {
                    nextConstantReconciled[actorIndex] = 0;
                    continue;
                }
                if (nextConstantReconciled[actorIndex])
                    continue;
                const size_t owner = combatOwner(actorIndex);
                auto values = candidateEquipmentValues(owner);
                for (const auto& change : wear)
                    if (change.owner == owner && !change.condition)
                        values.mSlots[change.slot] = {};
                Misc::Rng::Generator rng{combat->rng};
                const auto initialRng = rng;
                const auto previous = timedEffects;
                if (reconcileConstants(values, actorIndex, candidateCasterIdentity(actorIndex), tick.value(), mRuntime.mStore,
                        true, timedEffects, &rng, true,
                        true, true,
                        true, actorKinds[actorIndex].first,
                        actorKinds[actorIndex].second, levitationEnabled, true,
                        true, true, true, passiveResistance))
                    updateResources(actorIndex, previous, timedEffects, true);
                if (rng != initialRng)
                    combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                nextConstantReconciled[actorIndex] = 1;
            }
        }
        const bool conditionsChanged = combat && mCombat && combat->conditions != mCombat->conditions;
        std::vector<uint8_t> nextPassiveReconciled = (conditionsChanged || levitationChanged || mPassiveReconciled.size() != (combat ? combat->actors.size() : 0))
            ? std::vector<uint8_t>(combat ? combat->actors.size() : 0, 0) : mPassiveReconciled;
        if ((true || true) && combat)
            for (size_t actorIndex = 0; actorIndex < combat->actors.size(); ++actorIndex)
            {
                if (actorIndex < playersCount && ((!mBinding.mCharacters[actorIndex])
                    || (combat->actors[actorIndex][8][2] <= 0)))
                {
                    nextPassiveReconciled[actorIndex] = 0;
                    continue;
                }
                if (nextPassiveReconciled[actorIndex])
                    continue;
                Misc::Rng::Generator rng{combat->rng};
                const auto initialRng = rng;
                const auto previous = timedEffects;
                if (reconcilePassiveActorEffects(mRuntime.ownerPtr(combatOwner(actorIndex)),
                        actorIndex, candidateCasterIdentity(actorIndex), tick.value(), mRuntime.mStore,
                        timedEffects, &rng, true, true,
                        actorKinds[actorIndex].first,
                        actorKinds[actorIndex].second, levitationEnabled, true,
                        true, true, true, true))
                    updateResources(actorIndex, previous, timedEffects, true);
                if (rng != initialRng)
                    combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                nextPassiveReconciled[actorIndex] = 1;
            }
        const auto acquireCondition = [&](size_t index, const ESM::Spell& spell, Misc::Rng::Generator& rng,
            bool authored, MWMechanics::NpcStats* contactStats = nullptr) {
            ActorCampaignCombat::ConditionSource member{index, spellRecordId(spell.mId)};
            if (std::ranges::any_of(combat->conditions, [&](const auto& condition) {
                    return sameCondition(condition, index, member.source);
                })) return;
            const auto plan = preparePersistentEffects(spell, mRuntime.mStore, true);
            if (!plan || !member.source || spellBySource(mRuntime.mStore, member.source) != &spell)
                throw std::invalid_argument("Native persistent condition unsupported");
            if (combat->conditions.size() >= ActorCampaignCombat::MaximumConditionSources)
                throw std::invalid_argument("Native condition source capacity exhausted");
            if (MWMechanics::Spells::hasCorprusEffect(&spell))
            {
                if (gameNowMs > UINT64_MAX - 86400000)
                    throw std::invalid_argument("Native Corprus deadline exhausted");
                member.nextWorseningMs = gameNowMs + 86400000;
                member.lastObservedMs = gameNowMs;
            }
            auto stats = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
            addTimedResistance(stats, timedEffects, index);
            auto& victim = contactStats ? *contactStats : stats;
            std::vector<ActorCasterIdentity> identities;
            identities.reserve(combat->actors.size());
            for (size_t i = 0; i < playersCount; ++i)
                identities.push_back({mBinding.mPlayers[i].value(), 1, combat->playerLives[i].generation});
            identities.push_back({mBinding.mNavigatingActor->actorId(), 2, life->generation});
            for (size_t i = 0; i + playersCount + 1 < combat->actors.size(); ++i)
                identities.push_back({combat->npcPlacements.at(i + 1), 2,
                    i < neighborLives.size() ? neighborLives[i].generation : 1});
            combat->conditions.push_back(member);
            const auto outcome = resolveExpandedEffects(*plan, ESM::RT_Self, index, victim, identities[index], member.source,
                4, tick.value(), *combat, timedEffects, identities, mRuntime.mStore, rng,
                mBinding.mUncappedDamageFatigue, mBinding.mClassicReflectedAbsorb,
                actorKinds, {}, nullptr, authored, sunExposure, stageDisintegrate);
            if (member.nextWorseningMs && std::ranges::none_of(timedEffects, [&](const auto& effect) {
                    return effect.actor == index && effect.sourceKind == 4 && effect.source == member.source
                        && effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Corprus));
                }))
            {
                auto& stored = combat->conditions.back();
                stored.nextWorseningMs = stored.lastObservedMs = 0;
            }
            for (size_t i = 0; i < outcome.deaths.size(); ++i)
                if (outcome.deaths[i]) recordActorDeath(i, *outcome.deaths[i]);
        };
        const auto initializeConditions = [&](size_t index) {
            if ((index < playersCount && !mBinding.mCharacters[index])) return;
            const auto ptr = mRuntime.ownerPtr(combatOwner(index));
            Misc::Rng::Generator rng{combat->rng};
            for (const auto id : actorSpells(ptr, &mRuntime.mStore).mList)
            {
                const auto* spell = mRuntime.mStore.get<ESM::Spell>().find(id);
                if (spell->mData.mType == ESM::Spell::ST_Disease || spell->mData.mType == ESM::Spell::ST_Blight
                    || spell->mData.mType == ESM::Spell::ST_Curse)
                    acquireCondition(index, *spell, rng, true);
            }
            const bool commonDisease = std::ranges::any_of(combat->conditions, [&](const auto& condition) {
                return condition.actor == index
                    && spellBySource(mRuntime.mStore, condition.source)->mData.mType == ESM::Spell::ST_Disease;
            });
            if (const auto disease = stockActorSpawnDisease(ptr.getClass().getScript(ptr), mRuntime.mStore);
                !disease.empty() && !commonDisease)
                acquireCondition(index, *mRuntime.mStore.get<ESM::Spell>().find(disease), rng, true);
            combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
        };
        if (!mActorTick)
            for (size_t index = 0; index < combat->actors.size(); ++index)
                initializeConditions(index);
        if (mActorTick)
            for (size_t index = playersCount + 1; index < combat->actors.size(); ++index)
                if (DynamicActorOwnership::dynamic(combat->npcPlacements[index - playersCount])
                    && neighborLives[index - (playersCount + 1)].bornTick == mActorTick) initializeConditions(index);
        std::set<std::tuple<uint64_t, uint64_t, uint64_t, uint64_t>> initializedPassiveClocks;
        const auto processPassiveSources = [&] {
            if (!combat) return;
            const auto awake = [&](size_t index) {
                return combat->actors[index][8][2] > 0 && (index >= playersCount ? npcAreaActive(index)
                    : std::ranges::any_of(players.activeSessions(), [&](const auto& session) {
                        return session.playerId() == mBinding.mPlayers[index];
                    }));
            };
            // Remove clocks with their source. Worsened reversible modifiers must
            // be removed before dropping the last source witness.
            std::erase_if(combat->passiveCorprus, [&](const auto& clock) {
                return std::ranges::none_of(timedEffects, [&](const auto& effect) {
                    return effect.actor == clock.actor && effect.source == clock.source && effect.sourceKind == clock.kind;
                });
            });
            for (const auto& effect : timedEffects)
            {
                if ((effect.sourceKind != 3 && effect.sourceKind != 5)
                    || effect.effectIndex != uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Corprus))) continue;
                if (effect.startTick > mActorTick && initializedPassiveClocks.emplace(effect.actor, effect.source,
                        effect.sourceKind, effect.startTick).second)
                    std::erase_if(combat->passiveCorprus, [&](const auto& old) {
                        return old.actor == effect.actor && old.source == effect.source && old.kind == effect.sourceKind;
                    });
                auto clock = std::ranges::find_if(combat->passiveCorprus, [&](const auto& value) {
                    return value.actor == effect.actor && value.source == effect.source && value.kind == effect.sourceKind;
                });
                if (clock == combat->passiveCorprus.end())
                {
                    if (gameNowMs > UINT64_MAX - 86400000 || combat->passiveCorprus.size() >= MaximumActorTimedEffects)
                        throw std::invalid_argument("Native passive Corprus clock exhausted");
                    combat->passiveCorprus.push_back({effect.actor, effect.source, effect.sourceKind,
                        effect.magnitude > 0 ? gameNowMs + 86400000 : 0, effect.magnitude > 0 ? gameNowMs : 0, 0});
                    auto victim = loadCombatStats(mRuntime.mStore, combat->actors[effect.actor], timedEffects, effect.actor, combatPlayers);
                    for (const auto& sibling : timedEffects)
                        if (sibling.actor == effect.actor && sibling.source == effect.source && sibling.sourceKind == effect.sourceKind
                            && (mRuntime.mStore.get<ESM::MagicEffect>().find(ESM::MagicEffect::indexToRefId(int(sibling.effectIndex)))->mData.mFlags
                                & ESM::MagicEffect::AppliedOnce))
                            applyCorprusOnce(victim, sibling, mRuntime.mStore, mBinding.mUncappedDamageFatigue,
                                timedEffects, effect.actor, effect.actor < playersCount);
                    saveCombatStats(combat->actors[effect.actor], victim, timedEffects, effect.actor);
                }
            }
            std::erase_if(combat->passiveApplications, [&](const auto& application) {
                return std::ranges::none_of(timedEffects, [&](const auto& effect) {
                    return effect.actor == application.actor && effect.source == application.source && effect.sourceKind == application.kind
                        && effect.ordinal == application.ordinal && effect.startTick == application.startTick;
                });
            });
            const auto snapshot = timedEffects;
            for (const auto& effect : snapshot)
            {
                if ((effect.sourceKind != 3 && effect.sourceKind != 5) || !awake(effect.actor)) continue;
                const auto current = std::ranges::find_if(timedEffects, [&](const auto& value) {
                    return value.actor == effect.actor && value.source == effect.source
                        && value.sourceKind == effect.sourceKind && value.ordinal == effect.ordinal;
                });
                if (current == timedEffects.end() || current->magnitude == 0) continue;
                const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
                const auto* magic = mRuntime.mStore.get<ESM::MagicEffect>().find(id);
                if (passiveActionEffect(id))
                {
                    if (magic->mData.mFlags & ESM::MagicEffect::AppliedOnce)
                    {
                        ActorCampaignCombat::PassiveApplication application{effect.actor, effect.source, effect.sourceKind, effect.ordinal, effect.startTick};
                        if (std::ranges::find(combat->passiveApplications, application) != combat->passiveApplications.end()) continue;
                        if (combat->passiveApplications.size() >= MaximumActorTimedEffects)
                            throw std::invalid_argument("Native passive application capacity exhausted");
                        combat->passiveApplications.push_back(application);
                    }
                    ESM::ENAMstruct entry{id, {}, {}, ESM::RT_Self, 0, 0, int(effect.magnitude), int(effect.magnitude)};
                    auto victim = loadCombatStats(mRuntime.mStore, combat->actors[effect.actor], timedEffects, effect.actor, combatPlayers);
                    std::vector<ActorCasterIdentity> identities;
                    for (size_t index = 0; index < combat->actors.size(); ++index) identities.push_back(candidateCasterIdentity(index));
                    Misc::Rng::Generator rng{combat->rng};
                    const auto outcome = resolveExpandedEffects(PreparedInstantEffects{{entry}}, ESM::RT_Self, effect.actor, victim,
                        identities[effect.actor], effect.source, effect.sourceKind, tick.value(), *combat,
                        timedEffects, identities, mRuntime.mStore, rng, mBinding.mUncappedDamageFatigue,
                        mBinding.mClassicReflectedAbsorb, actorKinds, {}, nullptr, true, sunExposure,
                        stageDisintegrate, {}, {}, stageTravelMagic);
                    combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                    for (size_t index = 0; index < outcome.deaths.size(); ++index)
                        if (outcome.deaths[index]) recordActorDeath(index, *outcome.deaths[index]);
                }
            }
            for (auto& clock : combat->passiveCorprus)
            {
                if (!clock.nextMs) continue;
                if (gameNowMs < clock.observedMs) throw std::invalid_argument("Native passive Corprus clock reversed");
                if (!awake(clock.actor))
                {
                    const auto elapsed = gameNowMs - clock.observedMs;
                    if (clock.nextMs > UINT64_MAX - elapsed) throw std::invalid_argument("Paused passive clock exhausted");
                    clock.nextMs += elapsed;
                }
                else
                {
                    unsigned steps = 0;
                    while (gameNowMs >= clock.nextMs)
                    {
                        if (++steps > 32 || clock.worsenings >= 100000 || clock.nextMs > UINT64_MAX - 86400000)
                            throw std::invalid_argument("Native passive Corprus worsening exhausted");
                        auto victim = loadCombatStats(mRuntime.mStore, combat->actors[clock.actor], timedEffects, clock.actor, combatPlayers);
                        for (const auto& effect : timedEffects)
                            if (effect.actor == clock.actor && effect.source == clock.source && effect.sourceKind == clock.kind)
                            {
                                const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
                                if (id == ESM::MagicEffect::Corprus || !(mRuntime.mStore.get<ESM::MagicEffect>().find(id)->mData.mFlags
                                        & ESM::MagicEffect::AppliedOnce)) continue;
                                if (corprusStatOverlay(id)) applyEffectStats(victim, mRuntime.mStore, {&effect, 1}, clock.actor, 1.f, combatPlayers);
                                applyCorprusOnce(victim, effect, mRuntime.mStore, mBinding.mUncappedDamageFatigue,
                                    timedEffects, clock.actor, clock.actor < playersCount);
                            }
                        saveCombatStats(combat->actors[clock.actor], victim, timedEffects, clock.actor);
                        if (victim.getHealth().getCurrent() <= 0)
                            recordActorDeath(clock.actor, candidateCasterIdentity(clock.actor));
                        ++clock.worsenings; clock.nextMs += 86400000;
                    }
                }
                clock.observedMs = gameNowMs;
            }
            syncEquipmentMagic();
        };
        processPassiveSources();
        if (combat)
            for (size_t index = 0; index < combat->actors.size(); ++index)
                if (combat->actors[index][8][2] <= 0)
                {
                    combat->knockedDown[index] = false;
                    combat->hitKnockdown[index] = false;
                    combat->knockoutFrame[index] = 0;
                    combat->hitRecoveryTicks[index] = 0;
                }
        const auto diseaseContact = [&](size_t index, MWMechanics::NpcStats& stats, Misc::Rng::Generator& rng, size_t sourceIndex = SIZE_MAX) {
            if (sourceIndex == SIZE_MAX) sourceIndex = playersCount;
            if (index == sourceIndex || stats.getHealth().getCurrent() <= 0) return;
            const float chance = mRuntime.mStore.get<ESM::GameSetting>().find("fDiseaseXferChance")->mValue.getFloat();
            if (!std::isfinite(chance) || chance < 0 || chance > 100)
                throw std::invalid_argument("Native disease transfer chance invalid");
            const auto sources = combat->conditions;
            for (const auto& carrier : sources)
            {
                if (carrier.actor != sourceIndex || std::ranges::any_of(combat->conditions, [&](const auto& condition) {
                        return sameCondition(condition, index, carrier.source);
                    })) continue;
                const auto* spell = spellBySource(mRuntime.mStore, carrier.source);
                const auto multiplier = MWMechanics::getDiseaseContactMultiplier(*spell, stats.getMagicEffects());
                if (!multiplier) continue;
                const float threshold = chance * 100.f * *multiplier;
                if (!std::isfinite(threshold) || threshold < float(INT_MIN) || threshold >= float(INT_MAX))
                    throw std::invalid_argument("Native disease transfer threshold invalid");
                if (Misc::Rng::rollDice(10000, rng) < int(threshold)) acquireCondition(index, *spell, rng, false, &stats);
            }
        };
        if (true)
            for (auto& condition : combat->conditions)
            {
                if (!condition.nextWorseningMs) continue; // Cured sources retain membership.
                const auto* source = spellBySource(mRuntime.mStore, condition.source);
                if (!source || !MWMechanics::Spells::hasCorprusEffect(source)
                    || gameNowMs < condition.lastObservedMs)
                    throw std::invalid_argument("Native Corprus clock or source invalid");
                const bool awake = condition.actor >= playersCount ? npcAreaActive(size_t(condition.actor))
                    : std::ranges::any_of(players.activeSessions(), [&](const auto& session) {
                        return session.playerId() == mBinding.mPlayers[size_t(condition.actor)];
                    });
                if (!awake)
                {
                    const uint64_t elapsed = gameNowMs - condition.lastObservedMs;
                    if (condition.nextWorseningMs > UINT64_MAX - elapsed)
                        throw std::invalid_argument("Paused Corprus deadline exhausted");
                    condition.nextWorseningMs += elapsed;
                }
                else
                {
                    const auto marker = std::ranges::find_if(timedEffects, [&](const auto& effect) {
                        return effect.actor == condition.actor && effect.sourceKind == 4
                            && effect.source == condition.source
                            && effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Corprus));
                    });
                    if (marker == timedEffects.end())
                        throw std::invalid_argument("Active Corprus source lacks its marker");
                    uint64_t steps = 0;
                    while (gameNowMs >= condition.nextWorseningMs)
                    {
                        if (++steps > 32 || condition.worsenings >= 100000
                            || condition.nextWorseningMs > UINT64_MAX - 86400000)
                            throw std::invalid_argument("Native Corprus worsening bound exhausted");
                        auto victim = loadCombatStats(mRuntime.mStore,
                            combat->actors[size_t(condition.actor)], timedEffects, size_t(condition.actor), combatPlayers);
                        for (const auto& effect : timedEffects)
                            if (effect.actor == condition.actor && effect.sourceKind == 4
                                && effect.source == condition.source
                                && effect.effectIndex != marker->effectIndex)
                            {
                                const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
                                const auto* magic = mRuntime.mStore.get<ESM::MagicEffect>().find(id);
                                if (magic->mData.mFlags & ESM::MagicEffect::AppliedOnce)
                                {
                                    if (corprusStatOverlay(id))
                                        applyEffectStats(victim, mRuntime.mStore, {&effect, 1},
                                            size_t(condition.actor), 1.f, combatPlayers);
                                    applyCorprusOnce(victim, effect, mRuntime.mStore, mBinding.mUncappedDamageFatigue,
                                        timedEffects, size_t(condition.actor), size_t(condition.actor) < playersCount);
                                }
                            }
                        saveCombatStats(combat->actors[size_t(condition.actor)], victim, timedEffects,
                            size_t(condition.actor));
                        if (victim.getHealth().getCurrent() <= 0)
                            recordActorDeath(size_t(condition.actor), {marker->caster, marker->casterKind, marker->casterLife});
                        ++condition.worsenings;
                        condition.nextWorseningMs += 86400000;
                    }
                }
                condition.lastObservedMs = gameNowMs;
            }
        std::vector<MeleeCombatEvent> playerHits;
        std::vector<ActorMeleeCombatEvent> actorHits;
        std::vector<PlayerMeleeCombatEvent> playerVsPlayerHits;
        std::vector<MagicUseCombatEvent> spellCasts;
        EquipmentBytes wornCore;
        const auto victimLife = [&](size_t index) -> ActorCampaignLife& {
            return index == playersCount ? *life : neighborLives.at(index - (playersCount + 1));
        };
        const auto victimScene = [&](size_t index) -> ActorSceneSnapshot {
            if (index < playersCount)
            {
                const auto* player = sharedPlayer(mBinding.mPlayers[index]);
                const auto& position = player->transform().position();
                return {player->playerId().value(), {float(double(position.x()) / 1024),
                    float(double(position.y()) / 1024), float(double(position.z()) / 1024)}};
            }
            return index == playersCount ? after : mBinding.mNavigatingActor->neighborSnapshots().at(index - (playersCount + 1));
        };
        const auto distanceSquared = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
            float distance = 0.f;
            for (size_t axis = 0; axis < 3; ++axis) distance += (a[axis] - b[axis]) * (a[axis] - b[axis]);
            return distance;
        };
        const auto applyStrike = [&](MagicCasterContext context, const EquipmentRuntime::EquippedWeaponCondition& held,
            const ESM::Weapon& weapon, MWMechanics::NpcStats& attacker, MWMechanics::NpcStats& victim,
            size_t victimIndex, Misc::Rng::Generator& rng) {
            if (!opportunityAllows(victimIndex, context.identity)) return;
            if (weapon.mEnchant.empty()) return;
            const auto* enchantment = mRuntime.mStore.get<ESM::Enchantment>().search(weapon.mEnchant);
            if (!enchantment || enchantment->mData.mType != ESM::Enchantment::WhenStrikes) return;
            const auto values = candidateEquipmentValues(context.inventoryOwner);
            const auto item = std::ranges::find(values.mObjects, held.mItem,
                [](const auto& object) { return object.mRef.mRefNum; });
            if (item == values.mObjects.end())
                throw std::invalid_argument("Native strike weapon identity missing");
            const float beforeCharge = item->mRef.mEnchantmentCharge;
            const auto prepared = prepareEnchantmentCast(*enchantment, attacker, beforeCharge, mRuntime.mStore, true);
            if (!prepared)
                throw std::invalid_argument("Native strike enchantment source invalid");
            if (!prepared->affordable) return;
            charges.push_back(ItemCharge{context.inventoryOwner, held.mItem, beforeCharge, prepared->chargeAfter});
            const uint64_t sourceId = spellRecordId(weapon.mEnchant);
            if (!sourceId || enchantmentBySource(mRuntime.mStore, sourceId) != enchantment)
                throw std::invalid_argument("Native strike enchantment source collision");
            resolveEffects(prepared->effects, ESM::RT_Self, context.combatIndex, attacker, tick.value(), context.identity,
                sourceId, 2, rng, mRuntime.mStore, timedEffects, true,
                mBinding.mUncappedDamageFatigue, {}, &attacker);
            const auto vFrame = victimScene(victimIndex);
            const std::array<float, 3> impact{vFrame.mPosition[0], vFrame.mPosition[1],
                vFrame.mPosition[2] + (victimIndex < playersCount ? 64.f : 55.f)};
            for (const int range : {ESM::RT_Touch, ESM::RT_Target})
                for (size_t index = 0; index < combat->actors.size(); ++index)
                {
                    if (index != victimIndex && (index == context.combatIndex || combat->actors[index][8][2] <= 0)) continue;
                    if (!opportunityAllows(index, context.identity)) continue;
                    std::array<float, 3> pos{};
                    if (index != victimIndex)
                    {
                        if (index < playersCount)
                        {
                            const auto* player = sharedPlayer(mBinding.mPlayers[index]);
                            if (!player || !sharesGameplayArea(player->transform().cell(), combatCell(victimIndex))
                                || std::ranges::none_of(players.activeSessions(), [&](const auto& session) {
                                    return session.playerId() == player->playerId();
                                })) continue;
                            const auto place = player->transform().position();
                            pos = {float(double(place.x()) / 1024), float(double(place.y()) / 1024),
                                float(double(place.z()) / 1024) + 64.f};
                        }
                        else
                        {
                            if (victimLife(index).respawnTick || !sharesGameplayArea(combatCell(index), combatCell(victimIndex))) continue;
                            const auto scene = victimScene(index);
                            pos = {scene.mPosition[0], scene.mPosition[1], scene.mPosition[2] + 55.f};
                        }
                    }
                    PreparedInstantEffects selected;
                    std::vector<uint64_t> ordinals;
                    for (size_t ordinal = 0; ordinal < prepared->effects.effects.size(); ++ordinal)
                    {
                        const auto& effect = prepared->effects.effects[ordinal];
                        if (effect.mRange != range || (index != victimIndex
                                && (!effect.mArea || distanceSquared(pos, impact)
                                    > std::pow(effect.mArea * 22.f, 2)))) continue;
                        selected.effects.push_back(effect);
                        ordinals.push_back(ordinal);
                    }
                    if (selected.effects.empty()) continue;
                    auto other = index != victimIndex
                        ? std::optional(loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers,
                            index < playersCount && combat->players[index].werewolf))
                        : std::nullopt;
                    auto& targetStats = index == victimIndex ? victim : *other;
                    if (other) addTimedResistance(targetStats, timedEffects, index);
                    resolveEffects(selected, range, index, targetStats, tick.value(), context.identity,
                        sourceId, 2, rng, mRuntime.mStore, timedEffects, true,
                        mBinding.mUncappedDamageFatigue, ordinals, &attacker);
                    if (other)
                    {
                        saveCombatStats(combat->actors[index], targetStats, timedEffects, index);
                        combat->knockedDown[index] = targetStats.getHealth().getCurrent() > 0
                            && (fatigueKnockout(targetStats, true) || combat->knockedDown[index]);
                        if (targetStats.getHealth().getCurrent() <= 0) recordActorDeath(index, context.identity);
                    }
                }
            combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
        };
        const auto applyProjectileStrike = [&](ActorCasterIdentity caster, uint64_t command, size_t casterIndex,
            const ESM::Weapon& ammunition, const std::array<float, 3>& impact,
            MWMechanics::NpcStats& attacker, MWMechanics::NpcStats& victim, size_t victimIndex,
            Misc::Rng::Generator& rng) {
            if (ammunition.mEnchant.empty()) return false;
            const auto* enchantment = mRuntime.mStore.get<ESM::Enchantment>().search(ammunition.mEnchant);
            if (enchantment && enchantment->mData.mType != ESM::Enchantment::WhenStrikes) return false;
            const auto effects = enchantment && enchantment->mData.mType == ESM::Enchantment::WhenStrikes
                ? prepareInstantEffects(enchantment->mEffects, mRuntime.mStore, true)
                : std::nullopt;
            const uint64_t source = spellRecordId(ammunition.mEnchant);
            if (!effects || !source || enchantmentBySource(mRuntime.mStore, source) != enchantment)
                throw std::invalid_argument("Native projectile enchantment source invalid");
            for (const int range : {ESM::RT_Self, ESM::RT_Touch, ESM::RT_Target})
                if (std::ranges::any_of(effects->effects, [&](const auto& effect) {
                        return effect.mRange == range && (range == ESM::RT_Target || effect.mArea > 0);
                    }))
                {
                    if (magicImpactCues.size() < MaximumReplicatedMagicImpactCues)
                    {
                        magicImpactCues.push_back({uint8_t(caster.kind == 2 ? 2 : 1),
                            uint8_t(MagicUseSourceKind::EnchantedItem), caster.id,
                            std::max<uint64_t>(1, caster.life), std::max<uint64_t>(1, command),
                            magicVisualRecord(uint64_t(MagicUseSourceKind::EnchantedItem), source),
                            impact, uint8_t(range)});
                        magicImpactCues.back().actorHit = true;
                        magicImpactCues.back().fromProjectile = true;
                    }
                }
            // OpenMW casts projectile Self effects on the impact victim. Projectile
            // WhenStrikes ignores charge, and the consumed item is never recovered.
            for (const int range : {ESM::RT_Self, ESM::RT_Touch, ESM::RT_Target})
                for (size_t index = 0; index < combat->actors.size(); ++index)
                {
                    if (!opportunityAllows(index, caster)) continue;
                    if (index != victimIndex && combat->actors[index][8][2] <= 0) continue;
                    std::array<float, 3> position{};
                    if (index != victimIndex)
                    {
                        if (index < playersCount)
                        {
                            const auto* player = sharedPlayer(mBinding.mPlayers[index]);
                            if (!player || !sharesGameplayArea(player->transform().cell(), combatCell(victimIndex))
                                || std::ranges::none_of(players.activeSessions(), [&](const auto& session) {
                                    return session.playerId() == player->playerId();
                                })) continue;
                            const auto place = player->transform().position();
                            position = {float(double(place.x()) / 1024), float(double(place.y()) / 1024),
                                float(double(place.z()) / 1024) + 64.f};
                        }
                        else
                        {
                            if (victimLife(index).respawnTick || !sharesGameplayArea(combatCell(index), combatCell(victimIndex))) continue;
                            const auto scene = victimScene(index);
                            position = {scene.mPosition[0], scene.mPosition[1], scene.mPosition[2] + 55.f};
                        }
                    }
                    PreparedInstantEffects selected;
                    std::vector<uint64_t> ordinals;
                    for (size_t ordinal = 0; ordinal < effects->effects.size(); ++ordinal)
                    {
                        const auto& effect = effects->effects[ordinal];
                        if (effect.mRange != range || (index != victimIndex
                                && (!effect.mArea || distanceSquared(position, impact)
                                    > std::pow(effect.mArea * 22.f, 2)))) continue;
                        selected.effects.push_back(effect);
                        ordinals.push_back(ordinal);
                    }
                    if (selected.effects.empty()) continue;
                    auto other = index != victimIndex && index != casterIndex
                        ? std::optional(loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers))
                        : std::nullopt;
                    auto& targetStats = index == victimIndex ? victim
                        : index == casterIndex ? attacker : *other;
                    if (other) addTimedResistance(targetStats, timedEffects, index);
                    resolveEffects(selected, range, index, targetStats, tick.value(), caster,
                        source, 2, rng, mRuntime.mStore, timedEffects, true,
                        mBinding.mUncappedDamageFatigue, ordinals, &attacker);
                    if (other) saveCombatStats(combat->actors[index], targetStats, timedEffects, index);
                    if (targetStats.getHealth().getCurrent() <= 0)
                        recordActorDeath(index, caster);
                }
            return true;
        };
        const auto& gmst = mRuntime.mStore.get<ESM::GameSetting>();
        const bool hasPlayerMelee = !mBinding.mPlayerMelee.empty() && bool(mBinding.mPlayerMelee[0]);
        const auto armorCondition = [&](size_t owner, int slot) {
            if (owner < playersCount && changingWerewolfEquipment[owner])
                return std::optional<EquipmentRuntime::EquippedWeaponCondition>{};
            auto result = candidateArmorCondition(owner, slot);
            if (result && hasPlayerMelee)
                for (const auto& change : wear)
                    if (change.owner == owner && change.slot == slot)
                    {
                        result->mCondition = change.condition;
                        if (!change.condition) result.reset();
                        break;
                    }
            return result;
        };
        const auto wearArmor = [&](size_t owner, int slot, int condition) {
            if (hasPlayerMelee)
                for (auto& change : wear)
                    if (change.owner == owner && change.slot == slot)
                    { change.condition = condition; return; }
            wear.push_back({owner, *candidateArmorCondition(owner, slot), condition, slot});
        };
        const auto armorRating = [&](size_t owner, const MWMechanics::NpcStats& stats) {
            if (mRuntime.ownerPtr(owner).getType() == ESM::Creature::sRecordId)
                return stats.getMagicEffects().getOrDefault(ESM::MagicEffect::Shield).getMagnitude();
            const auto* inventory = mRuntime.inventoryStorage(owner);
            if (!inventory) throw std::invalid_argument("Native armor defender has no inventory");
            const float skill = stats.getSkill(ESM::Skill::Unarmored).getModified();
            const float unarmored = gmst.find("fUnarmoredBase1")->mValue.getFloat() * skill
                * gmst.find("fUnarmoredBase2")->mValue.getFloat() * skill;
            constexpr std::array slots{
                std::pair{MWWorld::InventoryStore::Slot_Cuirass, .30f},
                std::pair{MWWorld::InventoryStore::Slot_CarriedLeft, .10f},
                std::pair{MWWorld::InventoryStore::Slot_Helmet, .10f},
                std::pair{MWWorld::InventoryStore::Slot_Greaves, .10f},
                std::pair{MWWorld::InventoryStore::Slot_Boots, .10f},
                std::pair{MWWorld::InventoryStore::Slot_LeftPauldron, .10f},
                std::pair{MWWorld::InventoryStore::Slot_RightPauldron, .10f},
                std::pair{MWWorld::InventoryStore::Slot_LeftGauntlet, .05f},
                std::pair{MWWorld::InventoryStore::Slot_RightGauntlet, .05f}};
            float rating = stats.getMagicEffects().getOrDefault(ESM::MagicEffect::Shield).getMagnitude();
            for (const auto& [slot, weight] : slots)
            {
                float part = unarmored;
                const auto rate = [&](const MWWorld::ConstPtr& item) {
                    const auto& armor = static_cast<const MWClass::Armor&>(item.getClass());
                    part = armor.getSkillAdjustedArmorRating(item,
                        stats.getSkill(armor.getEquipmentSkill(item, mRuntime.mStore)).getModified(),
                        mRuntime.mStore);
                    if (item.getClass().hasItemHealth(item))
                        part *= hasPlayerMelee
                            ? float(armorCondition(owner, slot)->mCondition) / std::max(1, item.getClass().getItemMaxHealth(item))
                            : item.getClass().getItemNormalizedHealth(item);
                };
                if (equipmentValues)
                {
                    const auto values = candidateEquipmentValues(owner);
                    if (const auto condition = armorCondition(owner, slot))
                    {
                        const auto selected = std::ranges::find(values.mObjects, condition->mItem,
                            [](const auto& item) { return item.mRef.mRefNum; });
                        if (selected == values.mObjects.end()) throw std::invalid_argument("Candidate armor rating item missing");
                        MWWorld::ManualRef reference(mRuntime.mStore, selected->mRef.mRefID);
                        rate(reference.getPtr());
                    }
                }
                else
                {
                    const auto selected = inventory->getSlot(slot);
                    if (selected != inventory->end() && selected->getType() == ESM::Armor::sRecordId
                        && (!hasPlayerMelee || armorCondition(owner, slot))) rate(*selected);
                }
                rating += part * weight;
            }
            if (!std::isfinite(rating) || rating < 0 || rating > 1'000'000)
                throw std::invalid_argument("Native armor rating invalid");
            return rating;
        };
        const auto defendHit = [&](size_t defender, MWMechanics::NpcStats& victim,
            const MWMechanics::NpcStats& attacker, const ESM::Weapon* weapon, float strength,
            float attackerWeight, float attackerSkill, const std::array<float, 3>& attackerPosition,
            const std::array<float, 3>& defenderPosition, float defenderYaw, bool movingForward,
            float& damage, Misc::Rng::Generator& rng, bool projectile = false,
            MeleeDamageStat damagedStat = MeleeDamageStat::Health, bool unarmedCreature = false) {
            if (!std::isfinite(damage) || damage < 0 || damage > 1'000'000)
                throw std::invalid_argument("Native melee damage invalid before defense");
            if (MWMechanics::isNormalWeapon(weapon, mBinding.mEnchantedWeaponsAreMagical))
                damage = MWMechanics::applyNormalWeaponResistance(victim, damage);
            if (!std::isfinite(damage) || damage < 0 || damage > 1'000'000)
                throw std::invalid_argument("Native resisted melee damage invalid");
            bool blocked = false;
            const auto owner = combatOwner(defender);
            const auto shield = armorCondition(owner, MWWorld::InventoryStore::Slot_CarriedLeft);
            // CharacterController::isReadyToBlock requires carried-left to be
            // visible. The loaded actor has an animation; a two-handed weapon
            // hides the shield in OpenMW's NpcAnimation.
            bool readyToBlock = true;
            if (shield)
            {
                const auto* inventory = mRuntime.inventoryStorage(owner);
                if (!inventory) throw std::invalid_argument("Native block defender has no inventory");
                if (equipmentValues)
                {
                    const auto values = candidateEquipmentValues(owner);
                    if (const auto held = weaponCondition(owner))
                    {
                        const auto right = std::ranges::find(values.mObjects, held->mItem,
                            [](const auto& item) { return item.mRef.mRefNum; });
                        const auto& equipped = mRuntime.mStore.get<ESM::Weapon>().find(right->mRef.mRefID)->mData;
                        readyToBlock = carriedLeftVisibleForWeapon(equipped.mType);
                    }
                }
                else
                {
                    const auto right = inventory->getSlot(MWWorld::InventoryStore::Slot_CarriedRight);
                    if (right != inventory->end() && right->getType() == ESM::Weapon::sRecordId)
                    {
                        const auto& equipped = mRuntime.mStore.get<ESM::Weapon>().find(right->getCellRef().getRefId())->mData;
                        readyToBlock = carriedLeftVisibleForWeapon(equipped.mType);
                    }
                }
            }
            if (!projectile && shield && shield->mCondition > 0 && !victim.getKnockedDown()
                && readyToBlock && (!combat->hitRecoveryTicks[defender])
                && victim.getMagicEffects().getOrDefault(ESM::MagicEffect::Paralyze).getMagnitude() <= 0)
            {
                const float dx = attackerPosition[0] - defenderPosition[0];
                const float dy = attackerPosition[1] - defenderPosition[1];
                const float forwardX = std::sin(defenderYaw), forwardY = std::cos(defenderYaw);
                const float angle = std::atan2(dx * forwardY - dy * forwardX,
                    dx * forwardX + dy * forwardY) * 180.f / std::numbers::pi_v<float>;
                if (angle >= gmst.find("fCombatBlockLeftAngle")->mValue.getFloat()
                    && angle <= gmst.find("fCombatBlockRightAngle")->mValue.getFloat())
                {
                    TES3MP::OpenMwMeleeSettings settings;
                    settings.swingBlockMultiplier = gmst.find("fSwingBlockMult")->mValue.getFloat();
                    settings.swingBlockBase = gmst.find("fSwingBlockBase")->mValue.getFloat();
                    settings.blockStillBonus = gmst.find("fBlockStillBonus")->mValue.getFloat();
                    settings.blockMinimumChance = float(gmst.find("iBlockMinChance")->mValue.getInteger());
                    settings.blockMaximumChance = float(gmst.find("iBlockMaxChance")->mValue.getInteger());
                    TES3MP::OpenMwMeleeAttacker blockerValues, attackerValues;
                    blockerValues.agility = victim.getAttribute(ESM::Attribute::Agility).getModified();
                    blockerValues.luck = victim.getAttribute(ESM::Attribute::Luck).getModified();
                    blockerValues.fatigueTerm = victim.getFatigueTerm(mRuntime.mStore);
                    attackerValues.agility = attacker.getAttribute(ESM::Attribute::Agility).getModified();
                    attackerValues.luck = attacker.getAttribute(ESM::Attribute::Luck).getModified();
                    attackerValues.weaponSkill = attackerSkill;
                    attackerValues.fatigueTerm = attacker.getFatigueTerm(mRuntime.mStore);
                    const float chance = TES3MP::openMwMeleeBlockChance(settings,
                        victim.getSkill(ESM::Skill::Block).getModified(), blockerValues, attackerValues,
                        strength, !movingForward);
                    blocked = Misc::Rng::roll0to99(rng) < chance;
                    if (blocked)
                    {
                        const int shieldLoss = std::min(shield->mCondition, int(damage));
                        if (shieldLoss)
                            wearArmor(owner, MWWorld::InventoryStore::Slot_CarriedLeft, shield->mCondition - shieldLoss);
                        settings.fatigueBlockBase = gmst.find("fFatigueBlockBase")->mValue.getFloat();
                        settings.fatigueBlockMultiplier = gmst.find("fFatigueBlockMult")->mValue.getFloat();
                        settings.weaponFatigueBlockMultiplier = gmst.find("fWeaponFatigueBlockMult")->mValue.getFloat();
                        std::optional<TES3MP::OpenMwMeleeWeapon> weaponValues;
                        if (weapon) { weaponValues.emplace(); weaponValues->weight = attackerWeight; }
                        const float cost = TES3MP::openMwMeleeBlockFatigueCost(settings,
                            effectiveEncumbrance(defender, victim),
                            weaponValues, strength);
                        auto fatigue = victim.getFatigue();
                        fatigue.setCurrent(fatigue.getCurrent() - cost);
                        victim.setFatigue(fatigue);
                        victim.setBlock(true);
                        damage = 0;
                    }
                }
            }
            if (!blocked && damage > 0 && damagedStat == MeleeDamageStat::Health)
            {
                TES3MP::OpenMwMeleeSettings settings;
                settings.combatArmorMinimumMultiplier = gmst.find("fCombatArmorMinMult")->mValue.getFloat();
                const float original = damage;
                const float adjusted = TES3MP::openMwArmorAdjustedDamage(settings, damage, armorRating(owner, victim));
                damage = std::max(1.f, adjusted);
                if (!unarmedCreature)
                {
                    const int roll = Misc::Rng::roll0to99(rng);
                    int slot = MWWorld::InventoryStore::Slot_Cuirass;
                    if (roll >= 90) slot = MWWorld::InventoryStore::Slot_CarriedLeft;
                    else if (roll >= 85) slot = MWWorld::InventoryStore::Slot_RightGauntlet;
                    else if (roll >= 80) slot = MWWorld::InventoryStore::Slot_LeftGauntlet;
                    else if (roll >= 70) slot = MWWorld::InventoryStore::Slot_RightPauldron;
                    else if (roll >= 60) slot = MWWorld::InventoryStore::Slot_LeftPauldron;
                    else if (roll >= 50) slot = MWWorld::InventoryStore::Slot_Boots;
                    else if (roll >= 40) slot = MWWorld::InventoryStore::Slot_Greaves;
                    else if (roll >= 30) slot = MWWorld::InventoryStore::Slot_Helmet;
                    if (slot == MWWorld::InventoryStore::Slot_CarriedLeft
                        && !armorCondition(owner, slot))
                        slot = roll >= 95 ? MWWorld::InventoryStore::Slot_Cuirass
                            : MWWorld::InventoryStore::Slot_LeftPauldron;
                    if (const auto armor = armorCondition(owner, slot))
                    {
                        const int loss = std::min(armor->mCondition, int(std::ceil(std::max(0.f, original - adjusted))));
                        if (loss) wearArmor(owner, slot, armor->mCondition - loss);
                    }
                }
            }
            combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
            return blocked;
        };
        const auto startHitRecovery = [&](size_t defender, const MWMechanics::NpcStats& victim,
            const MWMechanics::HitDamageResult& applied, float damage, bool blocked, Misc::Rng::Generator& rng) {
            if (blocked || damage <= 0) return;
            {
                const bool knock = applied.mHasHealthDamage
                    && MWMechanics::rollHitKnockdown(mRuntime.mStore, victim, applied.mHealthDamage, rng);
                if (!combat->knockedDown[defender] && knock)
                {
                    combat->knockedDown[defender] = true;
                    combat->hitKnockdown[defender] = true;
                    combat->knockoutFrame[defender] = 0;
                }
                if (combat->knockedDown[defender])
                { combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng))); return; }
            }
            const auto* bound = mBinding.mBoundHits ? &(*mBinding.mBoundHits)[defender].animations : nullptr;
            const auto groups = bound ? bound->count : mBinding.mBoundMelee->mAnimation.hitRecoveryGroupCount();
            // With no hit clip, CharacterController clears recovery on its next
            // update. Otherwise it selects one of the consecutive hit groups.
            const auto selected = groups ? Misc::Rng::rollDice(int(groups), rng) : 0;
            { combat->bodyAction[defender] = tick.value(); combat->hitGroup[defender] = groups ? selected + 1 : 0; }
            combat->hitRecoveryTicks[defender] = groups
                ? (bound ? bound->ticks[size_t(selected)] : mBinding.mBoundMelee->mAnimation.hitRecoveryTicks(unsigned(selected))) : 1;
            combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
        };
        if (dueRespawn)
        {
            if (life->generation == UINT32_MAX) throw std::invalid_argument("NPC life generation exhausted");
            respawn = mRuntime.prepareRespawn(mCombatNpcOwner, mRespawnInventory,
                equipmentValues ? sessionLastGenerated(*equipmentValues, mWorld.getLastGeneratedRefNum()) : ESM::RefNum{});
            composeRespawnEquipment();
            step = mBinding.mNavigatingActor->prepareSelectedRestore(life->spawnActor, doors);
            after = step->snapshot();
            combat->actors[playersCount] = life->spawnStats;
            std::erase_if(combat->powers, [playersCount](const auto& power) { return power.actor == playersCount; });
            combat->knockedDown[playersCount] = life->spawnStats[8][2] > 0
                && MWMechanics::isFatigueKnockout(life->spawnStats[10][0], life->spawnStats[10][2]);
            combat->hitRecoveryTicks[playersCount] = 0;
            combat->knockoutFrame[playersCount] = 0;
            combat->hitKnockdown[playersCount] = false;
            melee = mIdleMelee;
            target = 0; contact = false;
            std::erase_if(projectiles, [&, placement = before.mActor](const auto& pending) {
                return !true && pending.targetKind == uint64_t(MagicUseTargetKind::Actor)
                    && pending.target == placement;
            });
            const auto previousBodyEffects = timedEffects;
            std::erase_if(timedEffects, [playersCount](const auto& effect) { return effect.actor == playersCount; });
            for (auto& effect : timedEffects) if (effect.beneficiary == playersCount + 1) effect.beneficiary = 0;
            if (true)
                for (size_t i = 0; i < playersCount; ++i)
                    updateResources(i, previousBodyEffects, timedEffects, true);
            {
                Misc::Rng::Generator rng{combat->rng};
                const auto previous = timedEffects;
                if (reconcileConstants(respawn->values(), playersCount, {before.mActor,
                        2u, life->generation + 1}, tick.value(), mRuntime.mStore,
                        true, timedEffects, &rng, true,
                        true, true,
                        true, aiNpc, aiUndead, levitationEnabled, true,
                        true, true, true, passiveResistance))
                    updateResources(playersCount, previous, timedEffects, true);
                combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
            }
            if (true || true)
            {
                Misc::Rng::Generator rng{combat->rng};
                const auto previous = timedEffects;
                if (reconcilePassiveActorEffects(mRuntime.ownerPtr(mCombatNpcOwner), playersCount,
                        {before.mActor, 2, life->generation + 1}, tick.value(), mRuntime.mStore,
                        timedEffects, &rng, true, true,
                        aiNpc, aiUndead, levitationEnabled, true,
                        true, true, true, true))
                    updateResources(playersCount, previous, timedEffects, true);
                combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
            }
            ++life->generation;
            life->bornTick = tick.value();
            life->respawnTick = 0;
            std::erase_if(combat->conditions, [playersCount](const auto& condition) { return condition.actor == playersCount; });
            for (auto& social : combat->players)
                std::erase_if(social.engagements, [id = before.mActor](const auto& entry) { return entry.witness == id; });
            initializeConditions(playersCount);
        }
        if (dueNeighborRespawn)
        {
            const size_t i = *dueNeighborRespawn, index = i + playersCount + 1;
            combat->neighborCasts.at(i).reset();
            auto& adjacentLife = neighborLives.at(i);
            if (adjacentLife.generation == UINT32_MAX)
                throw std::invalid_argument("Neighbor life generation exhausted");
            const size_t owner = combatOwner(index);
            respawn = mRuntime.prepareRespawn(owner, mNeighborRespawnInventory.at(i),
                equipmentValues ? sessionLastGenerated(*equipmentValues, mWorld.getLastGeneratedRefNum()) : ESM::RefNum{});
            composeRespawnEquipment();
            step = mBinding.mNavigatingActor->prepareNeighborRestore(i, adjacentLife.spawnActor, doors);
            after = step->snapshot();
            combat->actors[index] = adjacentLife.spawnStats;
            std::erase_if(combat->powers, [index](const auto& power) { return power.actor == index; });
            combat->knockedDown[index] = adjacentLife.spawnStats[8][2] > 0
                && MWMechanics::isFatigueKnockout(adjacentLife.spawnStats[10][0],
                    adjacentLife.spawnStats[10][2]);
            combat->hitRecoveryTicks[index] = 0;
            combat->knockoutFrame[index] = 0;
            combat->hitKnockdown[index] = false;
            const auto idle = mBinding.mNeighborMeleeSet.at(i)(nullptr, "chop");
            combat->neighborAttacks[i] = {idle.identity(), {}, idle.snapshot(), 0, 0, 0, 0, false};
            std::erase_if(projectiles, [&, placement = combat->npcPlacements.at(i + 1)](const auto& pending) {
                return !true && pending.targetKind == uint64_t(MagicUseTargetKind::Actor)
                    && pending.target == placement;
            });
            const auto previousBodyEffects = timedEffects;
            std::erase_if(timedEffects, [index](const auto& effect) { return effect.actor == index; });
            for (auto& effect : timedEffects)
                if (effect.beneficiary == index + 1) effect.beneficiary = 0;
            if (true)
                for (size_t playerIndex = 0; playerIndex < playersCount; ++playerIndex)
                    updateResources(playerIndex, previousBodyEffects, timedEffects, true);
            const auto [neighborNpc, neighborUndead] = aiActorKind(mRuntime.ownerPtr(owner));
            {
                Misc::Rng::Generator rng{combat->rng};
                const auto previous = timedEffects;
                if (reconcileConstants(respawn->values(), index,
                        {combat->npcPlacements.at(i + 1), 2, adjacentLife.generation + 1},
                        tick.value(), mRuntime.mStore, true, timedEffects, &rng,
                        true, true, true,
                        true, neighborNpc, neighborUndead, levitationEnabled, true,
                        true, true, true, passiveResistance))
                    updateResources(index, previous, timedEffects, true);
                combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
            }
            if (true || true)
            {
                Misc::Rng::Generator rng{combat->rng};
                const auto previous = timedEffects;
                if (reconcilePassiveActorEffects(mRuntime.ownerPtr(owner), index,
                        {combat->npcPlacements.at(i + 1), 2, adjacentLife.generation + 1},
                        tick.value(), mRuntime.mStore, timedEffects, &rng,
                        true, true,
                        neighborNpc, neighborUndead, levitationEnabled, true,
                        true, true, true, true))
                    updateResources(index, previous, timedEffects, true);
                combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
            }
            ++adjacentLife.generation;
            adjacentLife.bornTick = tick.value();
            adjacentLife.respawnTick = 0;
            std::erase_if(combat->conditions, [index](const auto& condition) { return condition.actor == index; });
            for (auto& social : combat->players)
                std::erase_if(social.engagements, [id = combat->npcPlacements.at(i + 1)](const auto& entry) { return entry.witness == id; });
            initializeConditions(index);
        }
        struct PlayerHitRequest
        {
            size_t owner, victim; MeleeAttackType direction; float strength; bool contact;
            std::optional<BowProjectile> projectile;
        };
        const auto npcVictim = [&](uint64_t placement) -> size_t {
            const auto found = std::ranges::find(combat->npcPlacements, placement);
            return found == combat->npcPlacements.end() ? 0
                : size_t(found - combat->npcPlacements.begin()) + playersCount;
        };
        const auto swingVictim = [&](const PlayerSwing& swing) -> std::optional<size_t> {
            if (!swing.target) return std::nullopt;
            if (swing.targetKind == 1)
            {
                const auto pid = PlayerId::fromValue(swing.target);
                if (!pid) return std::nullopt;
                const auto found = std::ranges::find(mBinding.mPlayers, *pid);
                if (found == mBinding.mPlayers.end()) return std::nullopt;
                return size_t(found - mBinding.mPlayers.begin());
            }
            const size_t idx = npcVictim(swing.target);
            return idx ? std::optional<size_t>(idx) : std::nullopt;
        };
        std::vector<PlayerHitRequest> playerContacts;
        std::vector<std::pair<BowProjectile, size_t>> npcProjectileContacts;
        if (hasPlayerMelee && combat)
        {
            const std::array<std::string_view, 3> directions{"chop", "slash", "thrust"};
            for (auto* attackEntry = playerAttacks.get(); attackEntry; attackEntry = attackEntry->concurrent.get())
            {
                const auto& attackCmd = attackEntry->attack;
                const auto attackPlayer = attackEntry->attacker;
                const auto owner = actor(attackPlayer);
                const auto held = weaponCondition(owner);
                const auto values = candidateEquipmentValues(owner);
                const ESM::Weapon* weapon = nullptr;
                if (held)
                {
                    const auto item = std::ranges::find(values.mObjects, held->mItem,
                        [](const auto& item) { return item.mRef.mRefNum; });
                    if (item == values.mObjects.end()) throw std::invalid_argument("Player swing source missing");
                    weapon = mRuntime.mStore.get<ESM::Weapon>().find(item->mRef.mRefID);
                }
                auto clip = mBinding.mPlayerMelee[owner](weapon, directions[size_t(attackCmd.attackType)]);
                // Fast-forward wind-up strictly by genuine server-observed held charge ticks.
                if (owner < mPlayerFrames.size())
                {
                    const auto& frame = mPlayerFrames[owner];
                    const uint8_t expectedIntent = rangedWeapon(weapon, true)
                        ? 4 : uint8_t(size_t(attackCmd.attackType) + 1);
                    const uint64_t currentSource = held ? wireId(held->mItem).value() : 0;
                    if (frame.carryAttackIntent == expectedIntent
                        && frame.carryWeaponSource == currentSource
                        && frame.carryWindupTicks > 0)
                        clip.fastForwardWindUp(float(frame.carryWindupTicks) / 30.f, attackCmd.attackStrength);
                }
                std::optional<size_t> victim;
                uint64_t targetId = 0;
                uint64_t targetKind = 2;
                uint64_t targetLifeGen = 0;
                if (attackCmd.targetPlayerId)
                {
                    const auto found = std::ranges::find(mBinding.mPlayers, *attackCmd.targetPlayerId);
                    if (found == mBinding.mPlayers.end())
                        throw std::invalid_argument("Player swing target player missing");
                    victim = size_t(found - mBinding.mPlayers.begin());
                    targetId = attackCmd.targetPlayerId->value();
                    targetKind = 1;
                    targetLifeGen = combat->playerLives[*victim].generation;
                }
                else if (attackCmd.targetActorId)
                {
                    const size_t idx = npcVictim(attackCmd.targetActorId->value());
                    if (!idx) throw std::invalid_argument("Player swing target placement changed");
                    victim = idx;
                    targetId = attackCmd.targetActorId->value();
                    targetKind = 2;
                    targetLifeGen = victimLife(idx).generation;
                }
                combat->swings[owner] = PlayerSwing{attackCmd.commandId.value(),
                    held ? wireId(held->mItem).value() : 0, targetLifeGen,
                    uint64_t(attackCmd.attackType),
                    PlayerSwing::None, attackCmd.attackStrength,
                    weapon ? std::string(weapon->mId.getRefIdString()) : std::string{}, clip.identity(), clip.snapshot()};
                combat->swings[owner]->target = targetId;
                combat->swings[owner]->targetKind = targetKind;
                if (rangedWeapon(weapon, true))
                {
                    const auto* ammo = equippedAmmunition(values, mRuntime.mStore, *weapon,
                        mBinding);
                    if (!ammo) throw std::invalid_argument("Bow release ammunition missing");
                    combat->swings[owner]->ammunition = wireId(ammo->mRef.mRefNum).value();
                    combat->swings[owner]->ammoRecord = std::string(ammo->mRef.mRefID.getRefIdString());
                    {
                        const auto* shooter = sharedPlayer(attackPlayer);
                        const auto position = shooter->transform().position();
                        osg::Vec3f aim((*attackCmd.aimPoint)[0] - float(double(position.x()) / 1024),
                            (*attackCmd.aimPoint)[1] - float(double(position.y()) / 1024),
                            (*attackCmd.aimPoint)[2] - float(double(position.z()) / 1024) - 110.f);
                        if (aim.normalize() == 0) throw std::invalid_argument("Player aim direction invalid");
                        combat->swings[owner]->aim = {aim.x(), aim.y(), aim.z()};
                    }
                }
            }
            for (size_t owner = 0; owner < combat->swings.size(); ++owner)
            {
                auto& pending = combat->swings[owner];
                if (!pending || !pending->pending()) continue;
                auto& swing = *pending;
                const std::optional<size_t> victim = swingVictim(swing);
                const bool untargeted = !swing.target;
                if (!victim && !untargeted) { swing.interruption = PlayerSwing::TargetLost; continue; }
                const bool playerVictim = victim && *victim < playersCount;
                const auto* defenderPlayer = playerVictim ? sharedPlayer(mBinding.mPlayers[*victim]) : nullptr;
                if (playerVictim && !defenderPlayer) { swing.interruption = PlayerSwing::TargetLost; continue; }
                const auto targetScene = victim ? victimScene(*victim) : after;
                const CellId targetCell = playerVictim ? defenderPlayer->transform().cell()
                    : victim ? actorCell(targetScene) : actorCell(after);
                const auto* weapon = swing.weapon.empty() ? nullptr
                    : mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(swing.weapon));
                if (combat->actors[owner][8][2] <= 0 || combat->knockedDown[owner] || hasParalysis(timedEffects, owner) || combat->hitRecoveryTicks[owner])
                { swing.interruption = PlayerSwing::Incapacitated; continue; }
                // Equipment still commits when simulation is paused. Cancel in
                // that transaction so the saved wind-up keeps a valid source.
                if (!swing.state.mHit)
                {
                    const auto values = candidateEquipmentValues(owner);
                    const auto slot = values.mSlots[MWWorld::InventoryStore::Slot_CarriedRight];
                    const auto held = weaponCondition(owner);
                    if (swing.source != (slot.isSet() ? wireId(slot).value() : 0)
                        || (held && held->mCondition <= 0 && weapon
                            && (MWMechanics::getWeaponType(weapon->mData.mType)->mFlags & ESM::WeaponType::HasHealth)))
                    { swing.interruption = PlayerSwing::SourceChanged; continue; }
                    if (swing.ammunition)
                    {
                        const auto* ammo = equippedAmmunition(values, mRuntime.mStore, *weapon,
                            mBinding);
                        if (!ammo || wireId(ammo->mRef.mRefNum).value() != swing.ammunition
                            || ammo->mRef.mRefID != ESM::RefId::stringRefId(swing.ammoRecord))
                        { swing.interruption = PlayerSwing::SourceChanged; continue; }
                    }
                }
                // All-offline areas retain a restartable image. If a peer keeps
                // the encounter active, the departing player's swing cancels.
                const bool recoveryActive = victim && swing.state.mHit && combat->actors[*victim][8][2] <= 0
                    && std::ranges::any_of(players.activeSessions(), [&](const auto& session) {
                        const auto* peer = sharedPlayer(session.playerId());
                        return peer && sharesGameplayArea(peer->transform().cell(), targetCell);
                    });
                const auto* player = sharedPlayer(mBinding.mPlayers[owner]);
                if (!((victim && !playerVictim) ? npcAreaActive(*victim) : (player && worldDomain(player->transform().cell()))) && !recoveryActive) continue;
                if (std::ranges::none_of(players.activeSessions(), [&](const auto& session) {
                        return session.playerId() == mBinding.mPlayers[owner];
                    })) { swing.interruption = PlayerSwing::Disconnected; continue; }
                if (!swing.state.mHit)
                {
                    const uint64_t currentTargetLife = !victim ? 0
                        : playerVictim ? combat->playerLives[*victim].generation
                        : victimLife(*victim).generation;
                    if (!player || (victim ? !sharesGameplayArea(player->transform().cell(), targetCell)
                            : !worldDomain(player->transform().cell()))
                        || (victim && (currentTargetLife != swing.targetLife
                            || combat->actors[*victim][8][2] <= 0
                            || (playerVictim && std::ranges::none_of(players.activeSessions(), [&](const auto& s) {
                                return s.playerId() == mBinding.mPlayers[*victim]; })))))
                    { swing.interruption = PlayerSwing::TargetLost; continue; }
                    const auto position = player->transform().position();
                    if (victim && !swing.ammunition && !collisionScene(player->transform().cell()).lineOfSight(
                            {float(double(position.x()) / 1024), float(double(position.y()) / 1024),
                                float(double(position.z()) / 1024) + 110.f},
                            {targetScene.mPosition[0], targetScene.mPosition[1], targetScene.mPosition[2] + 110.f}))
                    { swing.interruption = PlayerSwing::TargetLost; continue; }
                }
                if (swing.ammunition && !swing.state.mHit && combat->arrows.size() >= MaximumActorProjectiles)
                    continue;
                auto clip = mBinding.mPlayerMelee[owner](weapon, directions[swing.direction]);
                clip.restore(swing.state);
                if (!swing.state.mReleased && (clip.windUp() >= swing.strength
                        || (clip.windUp() == -1.f && clip.phaseCompletion() == 1.f)))
                {
                    if (clip.windUp() == -1.f)
                    {
                        Misc::Rng::Generator rng;
                        Misc::Rng::deserialize(std::to_string(combat->rng), rng);
                        swing.strength = MWMechanics::resolveAttackStrength(-1.f, rng);
                        combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                    }
                    clip.release(swing.strength);
                    breakInvisibility(owner);
                }
                const auto hit = clip.advance(seconds);
                swing.state = clip.snapshot();
                if (hit)
                {
                    const auto position = player->transform().position();
                    const osg::Vec3f origin(float(double(position.x()) / 1024), float(double(position.y()) / 1024),
                        float(double(position.z()) / 1024));
                    if (swing.ammunition)
                    {
                        const auto values = candidateEquipmentValues(owner);
                        const auto* ammo = equippedAmmunition(values, mRuntime.mStore, *weapon,
                            mBinding);
                        if (!ammo) throw std::invalid_argument("Bow release lost ammunition");
                        // Temporary server body-center launch proxy, shared with
                        // spell targeting. Flight will replace this with bound geometry.
                        osg::Vec3f direction = true
                            ? osg::Vec3f(swing.aim[0], swing.aim[1], swing.aim[2])
                            : osg::Vec3f(targetScene.mPosition[0] - origin.x(),
                                targetScene.mPosition[1] - origin.y(), targetScene.mPosition[2] - origin.z());
                        if (direction.normalize() == 0) throw std::invalid_argument("Bow launch direction invalid");
                        combat->arrows.push_back({mBinding.mPlayers[owner].value(), swing.command, swing.source,
                            swing.ammunition, swing.target, swing.targetLife, tick.value(),
                            swing.strength, swing.weapon, swing.ammoRecord,
                            {origin.x(), origin.y(), origin.z() + 110.f},
                            {direction.x(), direction.y(), direction.z()}});
                        combat->arrows.back().casterLife = combat->playerLives[owner].generation;
                        combat->arrows.back().targetKind = swing.targetKind;
                        {
                            auto& arrow = combat->arrows.back();
                            arrow.cell = combatCell(owner);
                            const float speed = MWMechanics::projectileLaunchSpeed(mRuntime.mStore,
                                weapon->mData.mType == ESM::Weapon::MarksmanThrown, swing.strength);
                            if (!std::isfinite(speed) || speed <= 0 || speed > 50000)
                                throw std::invalid_argument("Native projectile launch speed invalid");
                            for (size_t axis = 0; axis < 3; ++axis) arrow.velocity[axis] = arrow.direction[axis] * speed;
                            const auto held = weaponCondition(owner);
                            arrow.condition = (MWMechanics::getWeaponType(weapon->mData.mType)->mFlags & ESM::WeaponType::HasHealth)
                                && weapon->mData.mHealth && held
                                ? std::clamp(float(held->mCondition) / weapon->mData.mHealth, 0.f, 1.f) : 1.f;
                        }
                        charges.push_back({owner, ammo->mRef.mRefNum, ammo->mRef.mEnchantmentCharge, 0, true});
                        auto attacker = loadCombatStats(mRuntime.mStore, combat->actors[owner], timedEffects, owner, combatPlayers,
                            combat->players[owner].werewolf);
                        MWMechanics::applyFatigueLoss(attacker, mRuntime.mStore, weapon->mData.mWeight, swing.strength,
                            effectiveEncumbrance(owner, attacker));
                        saveCombatStats(combat->actors[owner], attacker, timedEffects, owner);
                        continue;
                    }
                    if (!victim)
                    {
                        auto attacker = loadCombatStats(mRuntime.mStore, combat->actors[owner], timedEffects, owner, combatPlayers,
                            combat->players[owner].werewolf);
                        MWMechanics::applyFatigueLoss(attacker, mRuntime.mStore,
                            weapon ? weapon->mData.mWeight : 0.f, swing.strength, effectiveEncumbrance(owner, attacker));
                        combat->knockedDown[owner] = attacker.getHealth().getCurrent() > 0
                            && (fatigueKnockout(attacker, true) || combat->knockedDown[owner]);
                        saveCombatStats(combat->actors[owner], attacker, timedEffects, owner);
                        continue;
                    }
                    const float playerHull = mBinding.mNavigatingActor->hasPlayer(PlayerHullBase + owner)
                        ? mBinding.mNavigatingActor->forPlayer(PlayerHullBase + owner).selectedActorHalfExtentY() : 0.f;
                    const float targetHull = playerVictim
                        ? (mBinding.mNavigatingActor->hasPlayer(PlayerHullBase + *victim)
                            ? mBinding.mNavigatingActor->forPlayer(PlayerHullBase + *victim).selectedActorHalfExtentY() : 0.f)
                        : mBinding.mNavigatingActor->forActor(targetScene.mActor).selectedActorHalfExtentY();
                    const bool contact = MWMechanics::isInMeleeReach(origin,
                        osg::Vec3f(targetScene.mPosition[0], targetScene.mPosition[1], targetScene.mPosition[2]), playerHull, targetHull,
                        MWMechanics::getMeleeWeaponReach(mRuntime.mStore, weapon, true));
                    playerContacts.push_back({owner, *victim, MeleeAttackType(swing.direction), swing.strength, contact});
                }
            }
        }
        else if (playerAttacks && combat)
        {
            for (auto* attackEntry = playerAttacks.get(); attackEntry; attackEntry = attackEntry->concurrent.get())
            {
                breakInvisibility(actor(attackEntry->attacker));
                playerContacts.push_back({actor(attackEntry->attacker), playersCount,
                    attackEntry->attack.attackType, attackEntry->attack.attackStrength, true});
            }
        }
        if (combat
            )
            for (auto& arrow : combat->arrows)
            {
                if (arrow.terminal || arrow.releaseTick == tick.value()) continue;
                if (arrow.casterKind == 2)
                {
                    const size_t casterIndex = npcVictim(arrow.caster);
                    if (!casterIndex || victimLife(casterIndex).generation != arrow.casterLife
                        || victimLife(casterIndex).respawnTick || combat->actors[casterIndex][8][2] <= 0)
                        throw std::invalid_argument("NPC projectile caster life changed");
                }
                // The collision scene is retained by flight demand, including after disconnect.
                // Age counts simulated substeps, never wall-clock downtime.
                for (unsigned substep = 0; substep < 2 && !arrow.terminal; ++substep)
                {
                    const auto velocity = MWMechanics::advanceProjectileVelocity(
                        {arrow.velocity[0], arrow.velocity[1], arrow.velocity[2]}, 1.f / 60);
                    std::array<float, 3> endpoint;
                    for (size_t axis = 0; axis < 3; ++axis)
                    {
                        arrow.velocity[axis] = velocity[axis];
                        endpoint[axis] = arrow.position[axis] + velocity[axis] / 60;
                    }
                    const auto hit = (arrow.cell ? collisionScene(*arrow.cell) : *mBinding.mNavigatingActor).projectileContact(arrow.position, endpoint,
                        arrow.casterKind == 2 ? arrow.caster : true
                            ? PlayerHullBase + actor(PlayerId::fromValue(arrow.caster).value()) : 0);
                    std::optional<size_t> playerImpact;
                    std::array<float, 3> playerPosition{};
                    if (hit && hit->actor >= PlayerHullBase && hit->actor < PlayerHullBase + playersCount)
                    { playerImpact = size_t(hit->actor - PlayerHullBase); playerPosition = hit->position; }
                    if (arrow.casterKind == 2 && !true)
                    {
                        const osg::Vec3f from(arrow.position[0], arrow.position[1], arrow.position[2]);
                        const osg::Vec3f to(endpoint[0], endpoint[1], endpoint[2]);
                        const auto segment = to - from;
                        const float length = segment.length2();
                        float first = hit ? (osg::Vec3f(hit->position[0], hit->position[1], hit->position[2]) - from).length2() : length;
                        if (length > 0)
                            for (size_t index = 0; index < mBinding.mPlayers.size(); ++index)
                            {
                                const auto* player = sharedPlayer(mBinding.mPlayers[index]);
                                if (!player || !sharesGameplayArea(player->transform().cell(), arrow.cell.value_or(actorCell(before)))
                                    || combat->actors[index][8][2] <= 0
                                    || std::ranges::none_of(players.activeSessions(), [&](const auto& session) {
                                        return session.playerId() == player->playerId();
                                    })) continue;
                                const auto position = player->transform().position();
                                const osg::Vec3f center(float(double(position.x()) / 1024),
                                    float(double(position.y()) / 1024), float(double(position.z()) / 1024) + 64.f);
                                const auto offset = from - center;
                                const float projection = -(offset * segment) / length;
                                const float closest = std::clamp(projection, 0.f, 1.f);
                                if ((offset + segment * closest).length2() > 32.f * 32.f) continue;
                                const float distance = std::max(0.f, closest -
                                    std::sqrt(std::max(0.f, 32.f * 32.f - (offset + segment * closest).length2()) / length));
                                if (distance * distance * length > first) continue;
                                first = distance * distance * length;
                                playerImpact = index;
                                const auto impact = from + segment * distance;
                                playerPosition = {impact.x(), impact.y(), impact.z()};
                            }
                    }
                    ++arrow.steps;
                    arrow.position = playerImpact ? playerPosition : hit ? hit->position : endpoint;
                    if (!playerImpact && !hit && arrow.cell && arrow.cell->asExterior())
                    {
                        const auto nextCell = CellId::exterior(arrow.cell->asExterior()->worldspace(),
                            int32_t(std::floor(arrow.position[0] / 8192.f)),
                            int32_t(std::floor(arrow.position[1] / 8192.f)));
                        if (worldDomain(nextCell)) arrow.cell = nextCell;
                    }
                    if (playerImpact)
                    {
                        arrow.terminal = 1;
                        if (arrow.casterKind == 2) npcProjectileContacts.emplace_back(arrow, *playerImpact);
                        else if (arrow.casterKind == 1)
                        {
                            const size_t shooter = actor(PlayerId::fromValue(arrow.caster).value());
                            if (*playerImpact != shooter && combat->actors[*playerImpact][8][2] > 0
                                && !combat->playerLives[*playerImpact].respawnTick
                                && (arrow.targetKind != 1 || mBinding.mPlayers[*playerImpact].value() != arrow.target
                                    || arrow.targetLife == combat->playerLives[*playerImpact].generation))
                                playerContacts.push_back({shooter, *playerImpact,
                                    MeleeAttackType::Chop, arrow.strength, true, arrow});
                        }
                    }
                    else if (hit)
                    {
                        arrow.terminal = 1;
                        // The target in the launch intent fixes aim, not the impact victim.
                        // The first server-owned hull in the sweep owns a physical hit.
                        const size_t victim = npcVictim(hit->actor);
                        if (arrow.casterKind == 2 && victim && !victimLife(victim).respawnTick
                            && combat->actors[victim][8][2] > 0 && (hit->actor != arrow.target
                                || arrow.targetLife == victimLife(victim).generation))
                            npcProjectileContacts.emplace_back(arrow, victim);
                        if (arrow.casterKind == 1 && victim && !victimLife(victim).respawnTick && combat->actors[victim][8][2] > 0
                            && (hit->actor != arrow.target
                                || arrow.targetLife == victimLife(victim).generation))
                            playerContacts.push_back({actor(PlayerId::fromValue(arrow.caster).value()), victim,
                                MeleeAttackType::Chop, arrow.strength, true, arrow});
                    }
                    else if (arrow.steps == 3600) arrow.terminal = 2;
                }
            }
        const auto recoverProjectile = [&](const BowProjectile& flight, size_t defender, size_t owner,
            bool appliedEnchantment, Misc::Rng::Generator& rng) {
            if (defender < playersCount) return; // Existing projectile loot writer owns native actor inventories.
            if (appliedEnchantment) return;
            const auto record = ESM::RefId::stringRefId(flight.ammoRecord);
            const float storeChance = gmst.find("fProjectileThrownStoreChance")->mValue.getFloat();
            if (!std::isfinite(storeChance) || std::abs(storeChance) > 10000.f)
                throw std::invalid_argument("Native projectile recovery chance invalid");
            if (Misc::Rng::rollProbability(rng) < storeChance / 100.f)
                recoveries.push_back({combatOwner(defender), record, owner,
                    ESM::RefNum{uint32_t(flight.ammunition),
                        std::bit_cast<int32_t>(uint32_t(flight.ammunition >> 32))}});
        };
        const auto awardSkillUse = [&](size_t playerIndex, ESM::RefId skillId, float gain, MWMechanics::NpcStats* liveStats = nullptr) {
            const int skillIndex = ESM::Skill::refIdToIndex(skillId);
            if (skillIndex < 0 || skillIndex >= ESM::Skill::Length) return;
            const auto* npc = mRuntime.ownerPtr(playerIndex).get<ESM::NPC>();
            const auto* npcClass = npc && !npc->mBase->mClass.empty()
                ? mRuntime.mStore.get<ESM::Class>().search(npc->mBase->mClass) : nullptr;
            const auto& skillGmst = mRuntime.mStore.get<ESM::GameSetting>();
            const auto* skillRec = mRuntime.mStore.get<ESM::Skill>().search(skillId);
            const auto requirement = [&](float base) {
                float req = 1.f + base;
                if (npcClass && skillRec)
                {
                    float typeFactor = skillGmst.find("fMiscSkillBonus")->mValue.getFloat();
                    for (const auto& pair : npcClass->mData.mSkills)
                    {
                        if (pair[0] == skillIndex) { typeFactor = skillGmst.find("fMinorSkillBonus")->mValue.getFloat(); break; }
                        if (pair[1] == skillIndex) { typeFactor = skillGmst.find("fMajorSkillBonus")->mValue.getFloat(); break; }
                    }
                    if (typeFactor > 0.f) req *= typeFactor;
                    if (skillRec->mData.mSpecialization == npcClass->mData.mSpecialization)
                    {
                        const float spec = skillGmst.find("fSpecialSkillBonus")->mValue.getFloat();
                        if (spec > 0.f) req *= spec;
                    }
                }
                return std::max(1.f, req);
            };
            if (liveStats)
            {
                auto& skillStat = liveStats->getSkill(skillId);
                float progress = skillStat.getProgress() + gain;
                float base = skillStat.getBase();
                while (base < 100.f)
                {
                    const float req = requirement(base);
                    if (progress < req) break;
                    progress -= req;
                    base = std::min(100.f, base + 1.f);
                }
                skillStat.setBase(base);
                skillStat.setProgress(progress);
            }
            else
            {
                const size_t statIdx = ESM::Attribute::Length + 3 + size_t(skillIndex);
                auto& field = combat->actors[playerIndex][statIdx];
                float progress = field[4] + gain;
                float base = field[0];
                while (base < 100.f)
                {
                    const float req = requirement(base);
                    if (progress < req) break;
                    progress -= req;
                    base = std::min(100.f, base + 1.f);
                }
                field[0] = base;
                field[4] = progress;
            }
        };
        for (const auto& request : playerContacts)
        {
            const size_t owner = request.owner;
            const size_t defender = request.victim;
            if (defender < playersCount && !sharedPlayer(mBinding.mPlayers[defender])) continue;
            const auto targetScene = victimScene(defender);
            const auto playerAttacker = mBinding.mPlayers[owner];
            if (!opportunityAllows(defender, {playerAttacker.value(), 1, combat->playerLives[owner].generation})) continue;
            if (combat->actors[defender][8][2] <= 0)
            {
                if (combat->swings[owner] && (!request.projectile || combat->swings[owner]->command == request.projectile->command))
                    combat->swings[owner]->interruption = PlayerSwing::TargetLost;
                continue;
            }
            auto attacker = loadCombatStats(mRuntime.mStore, combat->actors[owner], timedEffects, owner, combatPlayers,
                combat->players[owner].werewolf);
            auto victim = loadCombatStats(mRuntime.mStore, combat->actors[defender], timedEffects, defender, combatPlayers,
                defender < playersCount && combat->players[defender].werewolf);
            victim.setKnockedDown(combat->knockedDown[defender]);
            addTimedResistance(attacker, timedEffects, owner);
            addTimedResistance(victim, timedEffects, defender);
            const auto held = weaponCondition(owner);
            if ((!request.projectile && held && held->mCondition <= 0) || victim.getHealth().getCurrent() <= 0)
                throw std::invalid_argument("Native player attack became stale before tick composition");
            const ESM::Weapon* weapon = nullptr;
            if (request.projectile)
                weapon = mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(request.projectile->weapon));
            else if (held)
            {
                const auto values = candidateEquipmentValues(owner);
                const auto item = std::ranges::find(values.mObjects, held->mItem,
                    [](const auto& object) { return object.mRef.mRefNum; });
                if (item == values.mObjects.end() || mRuntime.mStore.find(item->mRef.mRefID) != ESM::Weapon::sRecordId)
                    throw std::invalid_argument("Native player weapon identity missing");
                weapon = mRuntime.mStore.get<ESM::Weapon>().find(item->mRef.mRefID);
            }
            const float strength = request.strength;
            const bool hasWeaponHealth = weapon && weapon->mData.mHealth
                && (!request.projectile || (MWMechanics::getWeaponType(weapon->mData.mType)->mFlags & ESM::WeaponType::HasHealth));
            const float encumbrance = effectiveEncumbrance(owner, attacker);
            if (!request.projectile) MWMechanics::applyFatigueLoss(attacker, mRuntime.mStore,
                weapon ? weapon->mData.mWeight : 0.f, strength, encumbrance);
            const auto skill = weapon ? MWMechanics::getWeaponType(weapon->mData.mType)->mSkill
                : ESM::Skill::HandToHand;
            const bool paralyzed = victim.getMagicEffects()
                .getOrDefault(ESM::MagicEffect::Paralyze).getMagnitude() > 0;
            const float chance = MWMechanics::getHitChance(mRuntime.mStore, attacker, victim,
                int(attacker.getSkill(skill).getModified()), false, paralyzed);
            Misc::Rng::Generator rng;
            Misc::Rng::deserialize(std::to_string(combat->rng), rng);
            const bool success = request.contact && Misc::Rng::roll0to99(rng) < chance;
            combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
            float damage = 0;
            bool blocked = false;
            const bool werewolfClaw = !weapon && attacker.isWerewolf();
            const bool healthUnarmed = werewolfClaw || ((victim.getKnockedDown() || paralyzed));
            const auto damagedStat = weapon || healthUnarmed ? MeleeDamageStat::Health : MeleeDamageStat::Fatigue;
            if (success && weapon)
            {
                const auto& range = request.direction == MeleeAttackType::Chop ? weapon->mData.mChop
                    : request.direction == MeleeAttackType::Slash ? weapon->mData.mSlash : weapon->mData.mThrust;
                damage = range[0] + (range[1] - range[0]) * strength;
                if (request.projectile) damage = MWMechanics::projectileBaseDamage(*weapon,
                    *mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(request.projectile->ammoRecord)), strength);
                TES3MP::OpenMwMeleeSettings settings;
                const auto& gmst = mRuntime.mStore.get<ESM::GameSetting>();
                settings.damageStrengthBase = gmst.find("fDamageStrengthBase")->mValue.getFloat();
                settings.damageStrengthMultiplier = gmst.find("fDamageStrengthMult")->mValue.getFloat();
                damage = TES3MP::openMwAdjustedWeaponDamage(settings,
                    attacker.getAttribute(ESM::Attribute::Strength).getModified(),
                    request.projectile ? request.projectile->condition
                        : weapon->mData.mHealth ? float(held->mCondition) / weapon->mData.mHealth : 1.f,
                    hasWeaponHealth, damage);
            }
            else if (success && werewolfClaw)
            {
                TES3MP::OpenMwMeleeSettings settings;
                settings.minimumHandToHandMultiplier = gmst.find("fMinHandToHandMult")->mValue.getFloat();
                settings.maximumHandToHandMultiplier = gmst.find("fMaxHandToHandMult")->mValue.getFloat();
                settings.handToHandHealthPercent = gmst.find("fHandtoHandHealthPer")->mValue.getFloat();
                const auto* clawGlobal = mRuntime.mStore.get<ESM::Global>().search(ESM::RefId::stringRefId("werewolfclawmult"));
                const float clawMult = clawGlobal ? clawGlobal->mValue.getFloat() : 1.f;
                damage = TES3MP::openMwHandToHandDamage(settings,
                    attacker.getSkill(ESM::Skill::HandToHand).getModified(),
                    attacker.getAttribute(ESM::Attribute::Strength).getModified(),
                    strength, false, true, clawMult, true);
            }
            else if (success)
            {
                damage = healthUnarmed
                    ? MWMechanics::getUnarmedHealthDamage(mRuntime.mStore, attacker,
                        attacker.getSkill(ESM::Skill::HandToHand).getModified(), strength)
                    : MWMechanics::getUnarmedFatigueDamage(mRuntime.mStore, attacker,
                        attacker.getSkill(ESM::Skill::HandToHand).getModified(), strength);
            }
            const float weaponDamage = damage;
            const auto* silverCheckWeapon = request.projectile
                ? mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(request.projectile->ammoRecord))
                : weapon;
            if (success && silverCheckWeapon && victim.isWerewolf()
                && (silverCheckWeapon->mData.mFlags & ESM::Weapon::Silver))
                if (const auto* silverMult = gmst.search("fWereWolfSilverWeaponDamageMult"))
                    damage *= silverMult->mValue.getFloat();
            if (success && (!std::isfinite(damage) || damage < 0 || damage > 1'000'000))
                throw std::invalid_argument("Native player melee damage invalid");
            if (success)
                damage = MWMechanics::applyKnockoutDamageMultiplier(mRuntime.mStore, victim, damage);
            if (success && (!std::isfinite(damage) || damage < 0 || damage > 1'000'000))
                throw std::invalid_argument("Native player knockout damage invalid");
            if (success && !request.projectile)
            {
                if (weapon) applyStrike(magicCaster(owner), *held, *weapon, attacker, victim, defender, rng);
                retaliate(attacker, victim, owner, defender, rng);
            }
            if (success && damage > 0)
            {
                std::array<float, 3> attackerPosition;
                if (request.projectile) attackerPosition = request.projectile->position;
                else
                {
                    const auto* player = sharedPlayer(playerAttacker);
                    const auto position = player->transform().position();
                    attackerPosition = {float(double(position.x()) / 1024),
                        float(double(position.y()) / 1024), float(double(position.z()) / 1024)};
                }
                const auto* resistanceWeapon = request.projectile
                    && (mBinding.mOnlyAppropriateAmmunitionBypassesResistance
                        || MWMechanics::isNormalWeapon(weapon, mBinding.mEnchantedWeaponsAreMagical))
                    ? mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(request.projectile->ammoRecord)) : weapon;
                blocked = defendHit(defender, victim, attacker, resistanceWeapon, strength,
                    weapon ? weapon->mData.mWeight : 0.f, attacker.getSkill(skill).getModified(),
                    attackerPosition, targetScene.mPosition, targetScene.mYaw,
                    defender == playersCount && ((after.mPosition[0] - before.mPosition[0]) * std::sin(after.mYaw)
                        + (after.mPosition[1] - before.mPosition[1]) * std::cos(after.mYaw) > 0),
                    damage, rng, bool(request.projectile), damagedStat, false);
                const auto applied = MWMechanics::applyHitDamage(victim, {{damagedStat == MeleeDamageStat::Health ? "health" : "fatigue",
                    damage}}, MWWorld::TimeStamp{});
                if (victim.getHealth().getCurrent() > 0) startHitRecovery(defender, victim, applied, damage, blocked, rng);
                else combat->hitRecoveryTicks[defender] = 0;
            }
            bool projectileEnchantmentApplied = false;
            if (success && request.projectile)
                projectileEnchantmentApplied = applyProjectileStrike(magicCaster(owner).identity, request.projectile->command, owner,
                    *mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(request.projectile->ammoRecord)),
                    request.projectile->position, attacker, victim, defender, rng);
            if (hasWeaponHealth && held
                && (!request.projectile || wireId(held->mItem).value() == request.projectile->source))
            {
                const float multiplier = mRuntime.mStore.get<ESM::GameSetting>()
                    .find("fWeaponDamageMult")->mValue.getFloat();
                const auto previous = std::ranges::find_if(wear, [&](const auto& entry) {
                    return entry.owner == owner && entry.slot == MWWorld::InventoryStore::Slot_CarriedRight;
                });
                const int condition = MWMechanics::weaponConditionAfterHit(
                    previous == wear.end() ? held->mCondition : previous->condition, weaponDamage, success, multiplier);
                if (previous == wear.end()) wear.push_back({owner, *held, condition});
                else previous->condition = condition;
            }
            if (success && weapon && !request.projectile && !true) applyStrike(magicCaster(owner), *held, *weapon, attacker, victim, defender, rng);
            if (success && request.projectile)
                recoverProjectile(*request.projectile, defender, owner, projectileEnchantmentApplied, rng);
            if (success && mBinding.mPersonalScripts)
                awardSkillUse(owner, skill, 1.f, &attacker);
            combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
            saveCombatStats(combat->actors[owner], attacker, timedEffects, owner);
            saveCombatStats(combat->actors[defender], victim, timedEffects, defender);
            {
                combat->knockedDown[owner] = attacker.getHealth().getCurrent() > 0
                    && (fatigueKnockout(attacker, true)
                        || (combat->knockedDown[owner]));
                combat->knockedDown[defender] = victim.getHealth().getCurrent() > 0
                    && (fatigueKnockout(victim, true)
                        || (combat->knockedDown[defender]));
                if (defender == playersCount && (combat->knockedDown[defender] || hasParalysis(timedEffects, defender)))
                {
                    step.reset(); after = before; report.status = Diagnostics::Status::Idle;
                    melee = mIdleMelee;
                    target = 0; contact = false;
                }
            }
            // Generalized assault contact across ALL NPCs (primary and neighbors) with
            // stock friendly-fire tolerance (iFightFriendlyHit = 4) for allies/followers.
            if (defender >= playersCount && request.contact && (!request.projectile || success)
                && combat && !combat->knockedDown[defender])
            {
                const auto npcPtr = mRuntime.ownerPtr(combatOwner(defender));
                const auto* npc = npcPtr.getType() == ESM::NPC::sRecordId
                    ? npcPtr.get<ESM::NPC>() : nullptr;
                const size_t k = defender - playersCount;
                const bool livingBefore = k == 0 ? (life && !life->respawnTick)
                    : (k - 1 < neighborLives.size() && !neighborLives[k - 1].respawnTick);
                if (npc && livingBefore && !victim.isWerewolf()
                    && victim.getMagicEffects().getOrDefault(ESM::MagicEffect::Vampirism).getMagnitude() <= 0)
                {
                    bool forgiveFriendlyHit = false;
                    if (k < combat->actorAi.size())
                    {
                        auto& ai = combat->actorAi[k];
                        auto& pp = ai.ensurePlayer(playerAttacker.value());
                        const bool isAlly = (!ai.packages.empty()
                            && (ai.packages.back().kind == AiPackageKind::Follow
                                || ai.packages.back().kind == AiPackageKind::Escort))
                            || (!pp.attackedBy && effectiveFight(ai, playerAttacker.value()) < 80
                                && npc->mBase->mNpdt.mDisposition + pp.dispositionDelta >= 70);
                        if (isAlly && victim.getHealth().getCurrent() > 0)
                        {
                            ++pp.friendlyHits;
                            if (pp.friendlyHits < FriendlyHitHostileThreshold)
                            {
                                forgiveFriendlyHit = true;
                                emitVoiceCue(defender, targetScene, "Hit", 50, 60);
                            }
                        }
                    }
                    if (!forgiveFriendlyHit)
                        pendingAssaults.push_back({ owner, defender, victim.getHealth().getCurrent() <= 0 });
                }
                else if (!npc && victim.getHealth().getCurrent() > 0 && !DynamicActorOwnership::dynamic(targetScene.mActor))
                {
                    // Creatures still engage the attacking player directly.
                    auto& engagements = combat->players[owner].engagements;
                    if (std::ranges::none_of(engagements, [&](const auto& e) { return e.witness == targetScene.mActor; })
                        && engagements.size() < 128)
                        engagements.insert(std::lower_bound(engagements.begin(), engagements.end(), targetScene.mActor,
                            [](const auto& e, uint64_t id) { return e.witness < id; }), {targetScene.mActor, tick.value(), 100});
                }
            }
            if (defender < playersCount)
                playerCombatInterrupted[defender] = true;
            if (defender < playersCount)
                playerVsPlayerHits.push_back(PlayerMeleeCombatEvent{playerAttacker,
                    mBinding.mPlayers[defender],
                    CombatRevision::fromValue(tick.value()).value(),
                    CombatRevision::fromValue(tick.value()).value(),
                    damage, damagedStat, success, blocked,
                    victim.getHealth().getCurrent() <= 0});
            else
                playerHits.push_back(MeleeCombatEvent{playerAttacker,
                    ActorId::fromValue(targetScene.mActor).value(),
                    CombatRevision::fromValue(tick.value()).value(),
                    CombatRevision::fromValue(tick.value()).value(),
                    damage, damagedStat, success, blocked,
                    victim.getHealth().getCurrent() <= 0});
            if (victim.getHealth().getCurrent() <= 0)
            {
                recordActorDeath(defender, {playerAttacker.value(), 1, combat->playerLives[owner].generation});
                if (defender == playersCount)
                {
                    step.reset();
                    after = before;
                    report.status = Diagnostics::Status::Idle;
                }
                else if (defender > playersCount)
                {
                    auto& attack = combat->neighborAttacks.at(defender - (playersCount + 1));
                    const auto idle = mBinding.mNeighborMeleeSet.at(defender - (playersCount + 1))(nullptr, "chop");
                    attack = {idle.identity(), {}, idle.snapshot(), 0, 0, 0, 0, false};
                    combat->knockedDown[defender] = false;
                    combat->hitRecoveryTicks[defender] = 0;
                    combat->knockoutFrame[defender] = 0;
                    combat->hitKnockdown[defender] = false;
                }
            }
        }
        for (const auto& [flight, defender] : npcProjectileContacts)
        {
            const size_t attackerIndex = npcVictim(flight.caster);
            if (!attackerIndex || victimLife(attackerIndex).generation != flight.casterLife
                || victimLife(attackerIndex).respawnTick || combat->actors[attackerIndex][8][2] <= 0
                || combat->actors[defender][8][2] <= 0) continue;
            auto attacker = loadCombatStats(mRuntime.mStore, combat->actors[attackerIndex], timedEffects, attackerIndex, combatPlayers);
            auto victim = loadCombatStats(mRuntime.mStore, combat->actors[defender], timedEffects, defender, combatPlayers,
                defender < playersCount && combat->players[defender].werewolf);
            victim.setKnockedDown(combat->knockedDown[defender]);
            addTimedResistance(attacker, timedEffects, attackerIndex);
            addTimedResistance(victim, timedEffects, defender);
            const auto* weapon = mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(flight.weapon));
            const auto* ammunition = mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(flight.ammoRecord));
            const auto skill = MWMechanics::getWeaponType(weapon->mData.mType)->mSkill;
            const bool paralyzed = victim.getMagicEffects().getOrDefault(ESM::MagicEffect::Paralyze).getMagnitude() > 0;
            const float chance = MWMechanics::getHitChance(mRuntime.mStore, attacker, victim,
                int(attacker.getSkill(skill).getModified()), false, paralyzed);
            Misc::Rng::Generator rng{combat->rng};
            const bool success = Misc::Rng::roll0to99(rng) < chance;
            float damage = 0.f;
            float weaponDamage = 0.f;
            bool blocked = false;
            const auto owner = combatOwner(attackerIndex);
            const auto held = weaponCondition(owner);
            if (success)
            {
                damage = MWMechanics::projectileBaseDamage(*weapon, *ammunition, flight.strength);
                TES3MP::OpenMwMeleeSettings settings;
                settings.damageStrengthBase = gmst.find("fDamageStrengthBase")->mValue.getFloat();
                settings.damageStrengthMultiplier = gmst.find("fDamageStrengthMult")->mValue.getFloat();
                const bool weaponHealth = MWMechanics::getWeaponType(weapon->mData.mType)->mFlags & ESM::WeaponType::HasHealth;
                damage = TES3MP::openMwAdjustedWeaponDamage(settings,
                    attacker.getAttribute(ESM::Attribute::Strength).getModified(), flight.condition,
                    weaponHealth && weapon->mData.mHealth, damage);
                weaponDamage = damage;
                if (victim.isWerewolf() && (ammunition->mData.mFlags & ESM::Weapon::Silver))
                    if (const auto* silverMult = gmst.search("fWereWolfSilverWeaponDamageMult"))
                        damage *= silverMult->mValue.getFloat();
                if (!std::isfinite(damage) || damage < 0 || damage > 1'000'000)
                    throw std::invalid_argument("NPC projectile damage invalid");
                    damage = MWMechanics::applyKnockoutDamageMultiplier(mRuntime.mStore, victim, damage);
                if (damage > 0)
                {
                    std::array<float, 3> defenderPosition{};
                    float yaw = 0;
                    if (defender >= playersCount) { const auto frame = victimScene(defender); defenderPosition = frame.mPosition; yaw = frame.mYaw; }
                    else
                    {
                        const auto* player = sharedPlayer(mBinding.mPlayers[defender]);
                        const auto position = player->transform().position();
                        defenderPosition = {float(double(position.x()) / 1024), float(double(position.y()) / 1024), float(double(position.z()) / 1024)};
                        yaw = -float(double(std::bit_cast<int32_t>(player->transform().orientation().z().value())) * (2.0 * std::numbers::pi_v<double> / 4294967296.0));
                    }
                    const auto* resistanceWeapon = mBinding.mOnlyAppropriateAmmunitionBypassesResistance
                        || MWMechanics::isNormalWeapon(weapon, mBinding.mEnchantedWeaponsAreMagical)
                            ? ammunition : weapon;
                    blocked = defendHit(defender, victim, attacker, resistanceWeapon, flight.strength,
                        weapon->mData.mWeight, attacker.getSkill(skill).getModified(), flight.position,
                        defenderPosition, yaw, false, damage, rng, true);
                    const auto applied = MWMechanics::applyHitDamage(victim, {{"health", damage}}, MWWorld::TimeStamp{});
                    if (victim.getHealth().getCurrent() > 0)
                        startHitRecovery(defender, victim, applied, damage, blocked, rng);
                    else combat->hitRecoveryTicks[defender] = 0;
                }
                const bool appliedEnchantment = applyProjectileStrike({flight.caster, flight.casterKind, flight.casterLife}, flight.command, attackerIndex,
                    *ammunition, flight.position, attacker, victim, defender, rng);
                recoverProjectile(flight, defender, owner, appliedEnchantment, rng);
            }
            if (held && wireId(held->mItem).value() == flight.source && weapon->mData.mHealth
                && (MWMechanics::getWeaponType(weapon->mData.mType)->mFlags & ESM::WeaponType::HasHealth))
            {
                const auto prior = std::ranges::find_if(wear, [owner](const auto& entry) {
                    return entry.owner == owner && entry.slot == MWWorld::InventoryStore::Slot_CarriedRight;
                });
                const int condition = MWMechanics::weaponConditionAfterHit(
                    prior == wear.end() ? held->mCondition : prior->condition,
                    success ? weaponDamage : 0.f, success,
                    gmst.find("fWeaponDamageMult")->mValue.getFloat());
                if (prior == wear.end()) wear.push_back({owner, *held, condition});
                else prior->condition = condition;
            }
            combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
            saveCombatStats(combat->actors[attackerIndex], attacker, timedEffects, attackerIndex);
            saveCombatStats(combat->actors[defender], victim, timedEffects, defender);
            if (defender < playersCount) actorHits.push_back({ActorId::fromValue(flight.caster).value(), mBinding.mPlayers[defender],
                CombatRevision::fromValue(tick.value()).value(), CombatRevision::fromValue(tick.value()).value(),
                damage, MeleeDamageStat::Health, success, blocked, victim.getHealth().getCurrent() <= 0});
            if (victim.getHealth().getCurrent() <= 0)
                recordActorDeath(defender, {flight.caster, flight.casterKind, flight.casterLife});
        }
        const size_t flyingCount = projectiles.size();
        struct Cast
        {
            MagicCasterContext context;
            MagicUseSourceKind sourceKind;
            uint64_t sourceId;
            MagicUseTargetKind targetKind;
            uint64_t targetId, commandId;
            PreparedInstantSpell record;
            std::optional<ItemCharge> charge;
            uint64_t effectSource;
        };
        std::vector<Cast> casts;
        if (combat) for (auto* use = playerCasts.get(); use; use = use->concurrent.get())
        {
            const size_t owner = actor(use->caster);
            if (true)
            {
                if (combat->playerCasts[owner]) throw std::invalid_argument("Player already casting");
                breakInvisibility(owner);
                const auto& input = use->use;
                combat->playerCasts[owner] = ActorCampaignCast{use->caster.value(), combat->playerLives[owner].generation, input.commandId.value(),
                    uint64_t(input.sourceKind), input.sourceId, uint64_t(input.targetKind), input.targetId,
                    uint64_t(use->spell.effects.effects.front().mRange), 0, ActorCampaignCast::Selected,
                    input.targetKind == MagicUseTargetKind::Actor
                        ? victimLife(npcVictim(input.targetId)).generation
                        : input.targetKind == MagicUseTargetKind::Door
                            ? doorContactRevision(*mAreaDoors[size_t(std::ranges::find(mBinding.mDoors, input.targetId,
                                &InventoryServiceBinding::OrdinaryDoorPlacement::mId) - mBinding.mDoors.begin())].state)
                        : input.targetKind == MagicUseTargetKind::Container
                            ? areaContainerLock(container(ContainerId::fromValue(input.targetId))).revision
                        : combat->playerLives[input.targetKind == MagicUseTargetKind::Self ? owner
                            : actor(PlayerId::fromValue(input.targetId).value())].generation};
            }
            else
            {
                breakInvisibility(owner);
                casts.push_back({magicCaster(owner), use->use.sourceKind, use->use.sourceId,
                    use->use.targetKind, use->use.targetId, use->use.commandId.value(),
                    use->spell, use->charge, use->effectSource});
            }
        }
        const auto playerPosition = [&](size_t index, bool travel = false) -> std::optional<std::array<float, 3>> {
            const auto* player = sharedPlayer(mBinding.mPlayers[index]);
            if (!player || (travel ? !worldDomain(player->transform().cell())
                                  : (true ? !worldDomain(player->transform().cell()) : player->transform().cell() != actorCell(before)))
                || std::ranges::none_of(players.activeSessions(), [&](const auto& session) {
                    return session.playerId() == player->playerId(); })) return {};
            const auto p = player->transform().position();
            return std::array<float, 3>{float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024) + 64.f};
        };
        const auto playerTargetValid = [&](const ActorCampaignCast& state, const PreparedInstantEffects& effects) {
            const auto origin = playerPosition(actor(PlayerId::fromValue(state.actor).value()),
                playerTravelEffects(effects));
            if (!origin) return false;
            if (!state.targetKind) return true;
            std::optional<std::array<float, 3>> endpoint;
            if (state.targetKind == uint64_t(MagicUseTargetKind::Actor))
            {
                const size_t victim = npcVictim(state.target);
                if (!victim || state.targetLife != victimLife(victim).generation
                    || victimLife(victim).respawnTick || combat->actors[victim][8][2] <= 0) return false;
                const auto scene = victim == playersCount ? before : victimScene(victim);
                if (!sharesGameplayArea(combatCell(victim), combatCell(actor(PlayerId::fromValue(state.actor).value())))) return false;
                endpoint = {scene.mPosition[0], scene.mPosition[1], scene.mPosition[2] + 55.f};
            }
            else if (state.targetKind == uint64_t(MagicUseTargetKind::Door))
            {
                const auto found = std::ranges::find(mBinding.mDoors, state.target,
                    &InventoryServiceBinding::OrdinaryDoorPlacement::mId);
                if (found == mBinding.mDoors.end()
                    || found->mCell != sharedPlayer(PlayerId::fromValue(state.actor).value())->transform().cell())
                    return false;
                const auto& door = *mAreaDoors[size_t(found - mBinding.mDoors.begin())].state;
                if (state.targetLife != doorContactRevision(door)) return false;
                endpoint = {door.mPosition.pos[0], door.mPosition.pos[1], door.mPosition.pos[2] + 64.f};
            }
            else if (state.targetKind == uint64_t(MagicUseTargetKind::Container))
            {
                const auto index = container(ContainerId::fromValue(state.target));
                const auto& placed = mBinding.mContainers[index];
                if (!placed.mPlacement || state.targetLife != areaContainerLock(index).revision
                    || placed.mCell != sharedPlayer(PlayerId::fromValue(state.actor).value())->transform().cell())
                    return false;
                endpoint = {placed.mPlacement->mPos.pos[0], placed.mPlacement->mPos.pos[1],
                    placed.mPlacement->mPos.pos[2] + 64.f};
            }
            else
            {
                const auto index = actor(PlayerId::fromValue(state.target).value());
                if (combat->actors[index][8][2] <= 0 || state.targetLife != combat->playerLives[index].generation) return false;
                if (!sharesGameplayArea(combatCell(index), combatCell(actor(PlayerId::fromValue(state.actor).value())))) return false;
                endpoint = playerPosition(index);
            }
            if (!endpoint || !(state.targetKind == uint64_t(MagicUseTargetKind::Door)
                    ? sceneForIndex(actor(PlayerId::fromValue(state.actor).value())).lineOfSightToDoor(*origin, *endpoint, state.target)
                    : sceneForIndex(actor(PlayerId::fromValue(state.actor).value())).lineOfSight(*origin, *endpoint))) return false;
            float distance = 0;
            for (size_t axis = 0; axis < 3; ++axis) distance += ((*endpoint)[axis] - (*origin)[axis]) * ((*endpoint)[axis] - (*origin)[axis]);
            const float reach = effects.hasRange(ESM::RT_Target) ? 2048.f
                : mRuntime.mStore.get<ESM::GameSetting>().find("fCombatDistance")->mValue.getFloat();
            return distance <= reach * reach;
        };
        const auto presentWindup = [&](const ActorCampaignCast& pending, uint64_t source, uint8_t casterKind) {
            if (pending.phase != ActorCampaignCast::Selected) return;
            if (magicImpactCues.size() >= MaximumReplicatedMagicImpactCues) return;
            MagicImpactCue cue{casterKind,
                uint8_t(pending.sourceKind), pending.actor, pending.life, pending.cast,
                magicVisualRecord(pending.sourceKind, pending.sourceKind == 0 ? pending.source : source), {}, 3};
            cue.presentation = 3;
            magicImpactCues.push_back(std::move(cue));
        };
        if (combat)
            for (size_t owner = 0; owner < playersCount; ++owner)
            {
                auto& pending = combat->playerCasts[owner];
                if (!pending) continue;
                if (combat->actors[owner][8][2] <= 0 || combat->knockedDown[owner]
                    || hasParalysis(timedEffects, owner) || combat->hitRecoveryTicks[owner]
                    || (pending->phase < ActorCampaignCast::Released && pending->targetKind == 2
                        && (!npcVictim(pending->target)
                            || pending->targetLife != victimLife(npcVictim(pending->target)).generation)))
                { pending.reset(); continue; }
                const auto timing = mBinding.mPlayerCasts[owner].ranges[pending->range];
                // Preserve all-offline/restart and scheduling pauses. A peer keeping
                // the encounter active makes a departing caster cancel independently.
                std::unique_ptr<SpellTransaction> candidate;
                if (pending->phase < ActorCampaignCast::Released)
                {
                    ClientMagicUseCommand use{SessionId::fromValue(1).value(), SessionGeneration::initial(),
                        CommandSequence::initial(), CommandId::fromValue(pending->cast).value(), CanonicalRevision::initial(),
                        MagicUseSourceKind(pending->sourceKind), pending->source, MagicUseTargetKind(pending->targetKind),
                        pending->target, tick};
                    candidate = preparePlayerMagicSource(mBinding.mPlayers[owner], use, *combat, timedEffects, command.get());
                    if (!candidate || uint64_t(candidate->spell.effects.effects.front().mRange) != pending->range)
                    { pending.reset(); continue; }
                }
                // Self travel and already-paid recovery follow their online player,
                // independently of the selected NPC's processing cell.
                const bool travel = pending->phase >= ActorCampaignCast::Released
                    || (candidate && playerTravelEffects(candidate->spell.effects));
                const auto position = playerPosition(owner, travel);
                bool anyPlayerInWorld = false;
                if (combat->actors[playersCount][8][2] <= 0)
                    for (size_t idx = 0; idx < playersCount; ++idx)
                        if (playerPosition(idx)) { anyPlayerInWorld = true; break; }
                const bool castActive = (travel && position) || anyNpcAreaActive || anyPlayerInWorld;
                if (!castActive) continue;
                if (!position || (candidate && !playerTargetValid(*pending, candidate->spell.effects)))
                { pending.reset(); continue; }
                if (candidate && candidate->spell.effects.hasRange(ESM::RT_Target)
                    && projectiles.size() + casts.size() >= MaximumActorProjectiles) continue;
                if (candidate) presentWindup(*pending, candidate->effectSource, 1);
                if (advanceCast(*pending, timing))
                    casts.push_back({magicCaster(owner), candidate->use.sourceKind, candidate->use.sourceId,
                        candidate->use.targetKind, candidate->use.targetId, candidate->use.commandId.value(),
                        candidate->spell, candidate->charge, candidate->effectSource});
                if (pending->elapsed >= timing.stopTicks) pending.reset();
            }
        const auto prepareNpcCast = [&](const ActorMagicCast& use) -> std::optional<Cast>
        {
            const size_t index = npcVictim(use.actorId);
            if (!index) return {};
            const auto& actorLife = victimLife(index);
            const auto frame = victimScene(index);
            if (!true
                || !true || !true || !combat || !life
                || use.life != actorLife.generation || actorLife.respawnTick
                || !use.castId || !use.sourceId || !npcAreaActive(index) || (index == playersCount && respawn) || combat->actors[index][8][2] <= 0
                || combat->knockedDown[index] || hasParalysis(timedEffects, index) || combat->hitRecoveryTicks[index]
                || (use.targetKind != MagicUseTargetKind::Self && use.targetKind != MagicUseTargetKind::Player
                    && !(use.targetKind == MagicUseTargetKind::Actor))
                || ((use.targetKind == MagicUseTargetKind::Self) != (use.targetId == 0))
                || std::ranges::any_of(projectiles, [&](const auto& pending) {
                    return pending.casterKind == 2 && pending.caster == use.actorId
                        && pending.casterLife == use.life && pending.commandId == use.castId;
                })) return {};
            if (use.targetKind == MagicUseTargetKind::Player)
            {
                const auto playerId = PlayerId::fromValue(use.targetId);
                const auto* victim = playerId ? sharedPlayer(*playerId) : nullptr;
                if (!victim || !sharesGameplayArea(victim->transform().cell(), actorCell(frame))
                    || combat->actors[actor(*playerId)][8][2] <= 0
                    || std::ranges::none_of(players.activeSessions(), [&](const auto& session) { return session.playerId() == *playerId; })) return {};
                const auto position = victim->transform().position();
                if (!sceneForIndex(index).lineOfSight(
                    {frame.mPosition[0], frame.mPosition[1], frame.mPosition[2] + 110.f},
                    {float(double(position.x()) / 1024), float(double(position.y()) / 1024), float(double(position.z()) / 1024) + 110.f})) return {};
                if (!npcDetects(actor(*playerId), index, frame)) return {};
            }
            std::optional<std::array<float, 3>> targetPosition;
            if (use.targetKind == MagicUseTargetKind::Actor)
            {
                const auto victim = npcVictim(use.targetId);
                if (!victim || victim == index || victimLife(victim).respawnTick || combat->actors[victim][8][2] <= 0) return {};
                if (!sharesGameplayArea(actorCell(victimScene(victim)), actorCell(frame))) return {};
                targetPosition = victimScene(victim).mPosition;
                if (!sceneForIndex(index).lineOfSight(
                    {frame.mPosition[0], frame.mPosition[1], frame.mPosition[2] + 55.f},
                    {(*targetPosition)[0], (*targetPosition)[1], (*targetPosition)[2] + 55.f})) return {};
            }
            const auto context = magicCaster(index);
            const auto caster = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
            std::optional<PreparedInstantSpell> prepared;
            std::optional<ItemCharge> payment;
            uint64_t effectSource = use.sourceId;
            if (use.sourceKind == MagicUseSourceKind::Spell)
            {
                const auto& known = actorSpells(mRuntime.ownerPtr(context.inventoryOwner), &mRuntime.mStore).mList;
                const ESM::Spell* selected = nullptr;
                for (const auto& id : known) if (!id.empty() && spellRecordId(id) == use.sourceId)
                {
                    if (selected) throw std::invalid_argument("Native actor spell identity ambiguous");
                    selected = mRuntime.mStore.get<ESM::Spell>().search(id);
                }
                if (selected) prepared = prepareInstantSpell(*selected, mRuntime.mStore, true, true);
                if (prepared && (caster.getMagicka().getCurrent() < prepared->cost
                    || std::ranges::any_of(combat->powers, [&](const auto& power) { return power.actor == context.combatIndex && power.source == use.sourceId; }))) prepared.reset();
            }
            else if (use.sourceKind == MagicUseSourceKind::EnchantedItem)
            {
                const auto values = candidateEquipmentValues(context.inventoryOwner);
                const auto item = std::ranges::find_if(values.mObjects, [&](const auto& object) {
                    return object.mRef.mCount > 0 && wireId(object.mRef.mRefNum).value() == use.sourceId;
                });
                if (item != values.mObjects.end() && (!true
                    || std::ranges::find(values.mSlots, item->mRef.mRefNum) != values.mSlots.end()))
                {
                    MWWorld::ManualRef reference(mRuntime.mStore, item->mRef.mRefID);
                    const auto ptr = reference.getPtr();
                    const auto enchantId = ptr.getClass().getEnchantment(ptr);
                    const auto* enchantment = enchantId.empty() ? nullptr : mRuntime.mStore.get<ESM::Enchantment>().search(enchantId);
                    if (enchantment && enchantment->mData.mType == ESM::Enchantment::WhenUsed)
                    {
                        const auto plan = prepareEnchantmentCast(*enchantment, caster, item->mRef.mEnchantmentCharge, mRuntime.mStore, true);
                        effectSource = spellRecordId(enchantId);
                        if (plan && plan->affordable && effectSource
                            && enchantmentBySource(mRuntime.mStore, effectSource) == enchantment)
                        {
                            prepared = PreparedInstantSpell{0, plan->effects};
                            payment = ItemCharge{context.inventoryOwner, item->mRef.mRefNum,
                                item->mRef.mEnchantmentCharge, plan->chargeAfter};
                        }
                    }
                }
            }
            if (!prepared || std::ranges::any_of(prepared->effects.effects, [&](const auto& effect) {
                    return (!true && (!effect.mAttribute.empty() || !effect.mSkill.empty()))
                        || (effect.mArea && ((!true && effect.mRange != ESM::RT_Target)))
                        || (effect.mDuration && !true);
                }) || (use.targetKind == MagicUseTargetKind::Self
                    ? !prepared->effects.onlyRange(ESM::RT_Self)
                    : (!prepared->effects.hasRange(ESM::RT_Target) && !(prepared->effects.hasRange(ESM::RT_Touch)))
                        || (!true && prepared->effects.hasRange(ESM::RT_Touch))))
                return {};
            if (prepared->effects.hasRange(ESM::RT_Touch)
                && !prepared->effects.hasRange(ESM::RT_Target))
            {
                if (!targetPosition)
                {
                    const auto* victim = sharedPlayer(PlayerId::fromValue(use.targetId).value());
                    if (!victim) return {};
                    const auto position = victim->transform().position();
                    targetPosition = {float(double(position.x()) / 1024), float(double(position.y()) / 1024), float(double(position.z()) / 1024)};
                }
                float distance = 0.f;
                const auto endpoint = *targetPosition;
                for (size_t axis = 0; axis < 3; ++axis) distance += std::pow(endpoint[axis] - frame.mPosition[axis], 2);
                const float reach = mRuntime.mStore.get<ESM::GameSetting>().find("fCombatDistance")->mValue.getFloat();
                if (distance > reach * reach) return {};
            }
            return Cast{context, use.sourceKind, use.sourceId, use.targetKind, use.targetId,
                use.castId, std::move(*prepared), payment, effectSource};
        };
        // Known spells compete with the equipped melee weapon in V40.
        // Admission uses the stock AI reaction interval rounded up to server ticks;
        // this is not cast animation timing. The committed tick anchors the cadence
        // across restart and rejected writes, without a second mutable clock.
        constexpr uint64_t reactionTicks = uint64_t(MWMechanics::AI_REACTION_TIME * 30.f + .999f);
        bool automaticCast = bool(casting);
        if (casting)
        {
            auto& state = *casting;
            const auto timing = mBinding.mBoundCasts->ranges[state.range];
            const ActorMagicCast use{state.actor, state.life, state.cast, MagicUseSourceKind(state.sourceKind),
                state.source, MagicUseTargetKind(state.targetKind), state.target};
            if (!life || state.life != life->generation || respawn || !combat
                || (state.targetKind == 1
                    && state.targetLife != combat->playerLives[actor(PlayerId::fromValue(state.target).value())].generation)
                || combat->actors[playersCount][8][2] <= 0
                || combat->knockedDown[playersCount] || hasParalysis(timedEffects, playersCount) || combat->hitRecoveryTicks[playersCount]) casting.reset();
            else if (state.phase >= ActorCampaignCast::Released)
            {
                if (active)
                {
                    advanceCast(state, timing);
                    if (state.elapsed >= timing.stopTicks) casting.reset();
                }
            }
            else if (active)
            {
                // Inactive areas freeze the saved wind-up, including server
                // startup before players rejoin. Revalidate when activity resumes.
                // Rebuild read-only plans from bound content and current source,
                // target/life and visibility before any payment or RNG consumption.
                const auto candidate = prepareNpcCast(use);
                if (!candidate || uint64_t(candidate->record.effects.effects.front().mRange) != state.range)
                    casting.reset();
                else if (candidate->record.effects.hasRange(ESM::RT_Target)
                    && projectiles.size() + casts.size() >= MaximumActorProjectiles) {} // Hold before release; no payment.
                else
                {
                    presentWindup(state, candidate->effectSource, 2);
                    if (advanceCast(state, timing)) casts.push_back(*candidate);
                }
            }
        }
        struct AiActorContext
        {
            size_t index;
            ActorSceneSnapshot placement;
            uint64_t life;
        };
        const AiActorContext selectedContext{playersCount, before, life ? life->generation : 0};
        const auto npcDisposition = combat
            ? committedDisposition(mRuntime.mStore, mRuntime.ownerPtr(mCombatNpcOwner).getCellRef().getRefId(),
                timedEffects, playersCount, !combat->actorAi.empty() ? &combat->actorAi[0] : nullptr)
            : ActorDisposition{};
        if (active && life)
            selectedFollowing = commandedDestination(playersCount, before,
                life->respawnTick ? 0 : life->generation).has_value();
        const bool npcMayAttack = !npcDisposition.calm && !selectedFollowing
            && (true || (npcDisposition.flee < 100
                && (!npcDisposition.fightModified || npcDisposition.fight >= 100)));
        if (combat && !npcMayAttack)
        { combat->fleeTarget = combat->fleeUntil = 0; combat->fleeDestination = {}; }
        const auto aggressiveAgainst = [&](const AiActorContext& source,
            const ActorDisposition& sourceDisposition, const CanonicalPlayerEntityState& player,
            uint64_t retainedTarget) {
            if (source.index == playersCount && reservedOwner && player.playerId().value() != reservedOwner) return false;
            if ((!source.life || combat->actors[source.index][8][2] <= 0.f
                    || (true
                        && combat->npcPlacements.at(source.index - playersCount) != source.placement.mActor)
                    || source.life != (source.index == playersCount ? life->generation
                        : neighborLives.at(source.index - (playersCount + 1)).generation)
                    || (source.index == playersCount ? life->respawnTick != 0
                        : neighborLives.at(source.index - (playersCount + 1)).respawnTick != 0))) return false;
            if (retainedTarget == player.playerId().value()) return true;
            const auto& settings = mRuntime.mStore.get<ESM::GameSetting>();
            const auto actorPtr = mRuntime.ownerPtr(combatOwner(source.index));
            const auto* npc = actorPtr.getType() == ESM::NPC::sRecordId
                ? actorPtr.get<ESM::NPC>() : nullptr;
            float disposition = 50.f;
            const auto& social = combat->players[actor(player.playerId())];
            const ActorAiState* sourceAi = (source.index >= playersCount
                && source.index - playersCount < combat->actorAi.size())
                ? &combat->actorAi[source.index - playersCount] : nullptr;
            const PerPlayerAiState* sourcePp = sourceAi ? sourceAi->findPlayer(player.playerId().value()) : nullptr;
            if (sourcePp && sourcePp->attackedBy)
                return true;
            if (true
                && std::ranges::any_of(social.engagements, [&](const auto& entry) {
                    return entry.witness == source.placement.mActor;
                })) return true;
            if (npc)
            {
                const auto stats = loadCombatStats(mRuntime.mStore,
                    combat->actors[actor(player.playerId())], timedEffects, actor(player.playerId()), combatPlayers);
                disposition = float(npc->mBase->mNpdt.mDisposition
                    + (sourcePp ? (sourcePp->dispositionDelta + sourcePp->tempDisposition) : 0))
                    + sourceDisposition.charm;
                const auto playerPtr = mRuntime.ownerPtr(actor(player.playerId()));
                const auto* playerNpc = playerPtr.getType() == ESM::NPC::sRecordId
                    ? playerPtr.get<ESM::NPC>() : nullptr;
                if (playerNpc && npc->mBase->mRace == playerNpc->mBase->mRace)
                    disposition += settings.find("fDispRaceMod")->mValue.getFloat();
                disposition += settings.find("fDispPersonalityMult")->mValue.getFloat()
                    * (stats.getAttribute(ESM::Attribute::Personality).getModified()
                        - settings.find("fDispPersonalityBase")->mValue.getFloat());
                if (!npc->mBase->mFaction.empty())
                {
                    const auto factionReaction = [&](const ESM::RefId& other) {
                        const auto* faction = mRuntime.mStore.get<ESM::Faction>().find(npc->mBase->mFaction);
                        const auto found = faction->mReactions.find(other);
                        return found == faction->mReactions.end() ? 0 : found->second;
                    };
                    float reaction = 0.f;
                    int rank = 0;
                    const auto same = std::ranges::find_if(social.factions, [&](const auto& entry) {
                        return entry.id == npc->mBase->mFaction;
                    });
                    if (same != social.factions.end())
                    {
                        if (!same->expelled)
                        { reaction = float(factionReaction(same->id)); rank = same->rank; }
                    }
                    else
                        for (size_t i = 0; i < social.factions.size(); ++i)
                        {
                            const auto& entry = social.factions[i];
                            if (entry.expelled) continue;
                            const auto candidate = float(factionReaction(entry.id));
                            if (i == 0 || candidate < reaction)
                            { reaction = candidate; rank = entry.rank; }
                        }
                    disposition += MWMechanics::factionDisposition(rank, reaction,
                        settings.find("fDispFactionRankMult")->mValue.getFloat(),
                        settings.find("fDispFactionRankBase")->mValue.getFloat(),
                        settings.find("fDispFactionMod")->mValue.getFloat());
                }
                {
                    disposition += MWMechanics::crimeDisposition(social.crimeDisposition,
                        social.bounty, settings.find("fDispCrimeMod")->mValue.getFloat());
                    disposition += MWMechanics::weaponDrawnDisposition(
                        social.drawState == uint64_t(MWMechanics::DrawState::Weapon),
                        settings.find("fDispWeaponDrawn")->mValue.getFloat());
                }
                if (std::ranges::any_of(combat->conditions, [&](const auto& condition) {
                    if (condition.actor != actor(player.playerId())) return false;
                    const auto* spell = spellBySource(mRuntime.mStore, condition.source);
                    return spell && (spell->mData.mType == ESM::Spell::ST_Disease
                        || spell->mData.mType == ESM::Spell::ST_Blight);
                })) disposition += settings.find("fDispDiseaseMod")->mValue.getFloat();
                disposition = float(MWMechanics::dispositionWithCharm(disposition, 0.f));
            }
            const auto position = player.transform().position();
            const float dx = float(double(position.x()) / 1024) - source.placement.mPosition[0];
            const float dy = float(double(position.y()) / 1024) - source.placement.mPosition[1];
            const float dz = float(double(position.z()) / 1024) - source.placement.mPosition[2];
            const float distance = std::sqrt(dx*dx + dy*dy + dz*dz);
            const float distanceBias = MWMechanics::fightDistanceBias(distance,
                settings.find("iFightDistanceBase")->mValue.getInteger(),
                settings.find("fFightDistanceMultiplier")->mValue.getFloat());
            const float dispositionBias = MWMechanics::fightDispositionBias(disposition,
                settings.find("fFightDispMult")->mValue.getFloat());
            const int fight = sourceDisposition.fight
                + (sourcePp ? sourcePp->fightBoost : 0)
                + (npc && (social.werewolf || social.knownWerewolf)
                    ? MWMechanics::werewolfFight(social.werewolf, social.knownWerewolf,
                        settings.find("iWerewolfFightMod")->mValue.getInteger()) : 0);
            return MWMechanics::aggressiveAtDistance(fight, distanceBias, dispositionBias);
        };
        if (combat)
        {
            // 1. Consume staged world/container theft and pickpocket item-take crime triggers.
            const auto consumeCrimeTrigger = [&](const std::optional<StagedCrimeTrigger>& trigger) {
                if (!trigger) return;
                const auto pIdxOpt = findPlayerIndex(trigger->offender);
                if (!pIdxOpt) return;
                const size_t pIdx = *pIdxOpt;
                const ESM::RefId effectiveOwner = !trigger->ownerId.empty() ? trigger->ownerId : trigger->ownerFaction;
                if (trigger->isPickpocket)
                {
                    addStolenItem(pIdx, trigger->itemId, effectiveOwner, trigger->itemCount);
                    const auto pit = std::ranges::find(combat->npcPlacements, trigger->victimPlacement);
                    if (pit != combat->npcPlacements.end())
                    {
                        const size_t k = size_t(pit - combat->npcPlacements.begin());
                        const size_t npcIdx = playersCount + k;
                        auto thiefStats = loadCombatStats(mRuntime.mStore, combat->actors[pIdx], timedEffects, pIdx, combatPlayers);
                        auto victimStats = loadCombatStats(mRuntime.mStore, combat->actors[npcIdx], timedEffects, npcIdx);
                        const auto& settings = mRuntime.mStore.get<ESM::GameSetting>();
                        const int minChance = settings.search("iPickMinChance") ? settings.find("iPickMinChance")->mValue.getInteger() : 5;
                        const int maxChance = settings.search("iPickMaxChance") ? settings.find("iPickMaxChance")->mValue.getInteger() : 75;
                        const float valueTerm = float(std::min<uint64_t>(uint64_t(trigger->itemValue) * trigger->itemCount, 100000u));
                        Misc::Rng::Generator rng{ combat->rng };
                        const bool detected = MWMechanics::pickpocketDetected(
                            thiefStats, thiefStats.getFatigueTerm(mRuntime.mStore),
                            victimStats, victimStats.getFatigueTerm(mRuntime.mStore),
                            valueTerm, minChance, maxChance, rng);
                        combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                        if (detected)
                        {
                            (void)reportCrime(pIdx, MWMechanics::CrimeOffense::Pickpocket, trigger->victimPlacement,
                                int(std::min<uint64_t>(uint64_t(trigger->itemValue) * trigger->itemCount, 1000000u)),
                                trigger->ownerId, trigger->ownerFaction, trigger->ownerFactionRank, true);
                            const uint64_t tLife = combat->players[pIdx].pickpocketTargetLife;
                            combat->players[pIdx].pickpocketTarget = 0;
                            combat->players[pIdx].pickpocketTargetLife = 0;
                            tickPickpocketSessions[trigger->offender] = PickpocketSessionCue{ trigger->victimPlacement, tLife, false };
                        }
                        else
                        {
                            awardSkillUse(pIdx, ESM::Skill::Sneak, 1.f);
                            tickSkillSnapshots[trigger->offender] = buildAllSkillsSnapshot(pIdx);
                        }
                    }
                }
                else if (trigger->isEvidenceChest || isOwnedByOther(pIdx, trigger->ownerId, trigger->ownerFaction, trigger->ownerFactionRank))
                {
                    if (!trigger->isEvidenceChest)
                        addStolenItem(pIdx, trigger->itemId, effectiveOwner, trigger->itemCount);
                    const int totalVal = int(std::min<uint64_t>(uint64_t(trigger->itemValue) * trigger->itemCount, 1000000u));
                    (void)reportCrime(pIdx, MWMechanics::CrimeOffense::Theft, 0, totalVal,
                        trigger->ownerId, trigger->ownerFaction, trigger->ownerFactionRank);
                }
            };
            if (const auto* wTx = dynamic_cast<const WorldTransaction*>(areaDoorCommand(command.get())))
                consumeCrimeTrigger(wTx->crimeTrigger);
            else if (const auto* cTx = dynamic_cast<const Transaction*>(areaDoorCommand(command.get())))
                consumeCrimeTrigger(cTx->crimeTrigger);

            // 2. Consume DialogueTransaction world AI mutations, persuasion effects, and pickpocket sessions.
            if (dialogue)
            {
                for (const auto& [pid, cue] : dialogue->pickpocketSessions)
                    tickPickpocketSessions[pid] = cue;
                for (const auto& [pid, notes] : dialogue->notifications)
                    for (const auto& msg : notes)
                        if (tickNotifications[pid].size() < 4)
                            tickNotifications[pid].push_back(msg);
                for (const auto& vc : dialogue->voiceCues)
                    if (tickVoiceCues.size() < 16)
                        tickVoiceCues.push_back(vc);
                for (const auto& ev : dialogue->pickpocketEvents)
                {
                    const auto pIdxOpt = findPlayerIndex(ev.player);
                    if (!pIdxOpt) continue;
                    const size_t pIdx = *pIdxOpt;
                    if (ev.opening)
                    {
                        if (ev.detected)
                        {
                            combat->players[pIdx].pickpocketTarget = 0;
                            combat->players[pIdx].pickpocketTargetLife = 0;
                            ESM::RefId targetRec, targetFac;
                            if (const auto cIt = std::ranges::find(mBinding.mContainers, ev.targetPlacement,
                                    [](const auto& c) { return c.mId.value(); });
                                cIt != mBinding.mContainers.end())
                            {
                                targetRec = cIt->mBase;
                                if (const auto* npcRec = mRuntime.mStore.get<ESM::NPC>().search(cIt->mBase))
                                    targetFac = npcRec->mFaction;
                            }
                            (void)reportCrime(pIdx, MWMechanics::CrimeOffense::Pickpocket, ev.targetPlacement,
                                0, targetRec, targetFac, 0, true);
                        }
                        else
                        {
                            combat->players[pIdx].pickpocketTarget = ev.targetPlacement;
                            combat->players[pIdx].pickpocketTargetLife = ev.targetLife;
                        }
                    }
                    else
                    {
                        combat->players[pIdx].pickpocketTarget = 0;
                        combat->players[pIdx].pickpocketTargetLife = 0;
                    }
                }
                for (const auto& pe : dialogue->persuasionEffects)
                {
                    const auto pIdxOpt = findPlayerIndex(pe.player);
                    if (!pIdxOpt) continue;
                    const size_t pIdx = *pIdxOpt;
                    const auto pit = std::ranges::find(combat->npcPlacements, pe.speakerPlacement);
                    if (pit == combat->npcPlacements.end()) continue;
                    const size_t k = size_t(pit - combat->npcPlacements.begin());
                    if (k >= combat->actorAi.size()) continue;
                    auto& ai = combat->actorAi[k];
                    auto& pp = ai.ensurePlayer(pe.player.value());
                    pp.dispositionDelta = std::clamp(pp.dispositionDelta + pe.permDispDelta, -100, 100);
                    pp.tempDisposition = std::clamp(pp.tempDisposition + pe.tempDispDelta, -100, 100);
                    if (pe.fightDelta != 0)
                        pp.fightBoost = std::clamp(pp.fightBoost + pe.fightDelta, -100, 100);
                    if (pe.fleeDelta != 0)
                        ai.flee = std::clamp(ai.flee + pe.fleeDelta, 0, 100);
                    if (effectiveFight(ai, pe.player.value()) >= 100)
                    {
                        pp.attackedBy = true;
                        auto& engagements = combat->players[pIdx].engagements;
                        if (std::ranges::none_of(engagements, [&](const auto& e) { return e.witness == pe.speakerPlacement; })
                            && engagements.size() < 128)
                            engagements.insert(std::lower_bound(engagements.begin(), engagements.end(),
                                pe.speakerPlacement, [](const auto& e, uint64_t id) { return e.witness < id; }),
                                { pe.speakerPlacement, tick.value(), 100 });
                        const auto snap = k == 0 ? before : mBinding.mNavigatingActor->neighborSnapshots().at(k - 1);
                        emitVoiceCue(playersCount + k, snap, "Attack", 0, 90);
                    }
                    if (pe.speechcraftSuccess)
                    {
                        awardSkillUse(pIdx, pe.isBribe ? ESM::Skill::Mercantile : ESM::Skill::Speechcraft, 1.f);
                        tickSkillSnapshots[pe.player] = buildAllSkillsSnapshot(pIdx);
                    }
                }
                for (const auto& m : dialogue->worldAiMutations)
                {
                    const auto pid = PlayerId::fromValue(m.character);
                    const auto pIdxOpt = pid ? findPlayerIndex(*pid) : std::nullopt;
                    const auto pit = m.actorPlacement
                        ? std::ranges::find(combat->npcPlacements, m.actorPlacement)
                        : combat->npcPlacements.end();
                    const size_t k = pit != combat->npcPlacements.end()
                        ? size_t(pit - combat->npcPlacements.begin()) : SIZE_MAX;
                    using Kind = PersonalScripts::WorldAiMutation::Kind;
                    switch (m.kind)
                    {
                        case Kind::StartCombat:
                        {
                            if (pIdxOpt && (m.targetRecord.empty() || m.targetRecord == "player"))
                            {
                                const size_t pIdx = *pIdxOpt;
                                const bool wasArrestGuard = combat->players[pIdx].activeArrest
                                    && combat->players[pIdx].activeArrest->guardPlacement == m.actorPlacement;
                                const bool speakerIsGuard = k != SIZE_MAX
                                    && isGuardRef(mRuntime.mStore, mRuntime.ownerPtr(combatOwner(playersCount + k)).getCellRef().getRefId());
                                if (wasArrestGuard || speakerIsGuard)
                                    escalateGuardsForResistArrest(pIdx, m.actorPlacement);
                                else if (k != SIZE_MAX && k < combat->actorAi.size())
                                {
                                    auto& ai = combat->actorAi[k];
                                    auto& pp = ai.ensurePlayer(m.character);
                                    pp.attackedBy = true;
                                    pp.fightBoost = std::max(pp.fightBoost, std::max(0, 100 - ai.fight));
                                    auto& eng = combat->players[pIdx].engagements;
                                    if (std::ranges::none_of(eng, [&](const auto& e) { return e.witness == m.actorPlacement; })
                                        && eng.size() < 128)
                                        eng.insert(std::lower_bound(eng.begin(), eng.end(), m.actorPlacement,
                                            [](const auto& e, uint64_t id) { return e.witness < id; }),
                                            { m.actorPlacement, tick.value(), 100 });
                                }
                            }
                            else if (k != SIZE_MAX && k < combat->actorAi.size() && !m.targetRecord.empty())
                            {
                                for (size_t tk = 0; tk < combat->npcPlacements.size(); ++tk)
                                    if (tk != k && mRuntime.ownerPtr(combatOwner(playersCount + tk)).getCellRef().getRefId() == m.targetRecord)
                                    {
                                        combat->actorAi[k].addHostileActor(combat->npcPlacements[tk]);
                                        break;
                                    }
                            }
                            break;
                        }
                        case Kind::StopCombat:
                        {
                            if (k != SIZE_MAX && k < combat->actorAi.size())
                            {
                                auto& ai = combat->actorAi[k];
                                ai.combatTarget = 0; ai.combatTargetKind = 0; ai.combatTargetLife = 0;
                                ai.hostileActors.clear();
                                if (pIdxOpt)
                                {
                                    if (auto* pp = ai.findPlayer(m.character))
                                    {
                                        pp->attackedBy = false;
                                        pp->pursuing = false;
                                        pp->fightBoost = 0;
                                    }
                                    std::erase_if(combat->players[*pIdxOpt].engagements,
                                        [&](const auto& e) { return e.witness == m.actorPlacement; });
                                }
                            }
                            break;
                        }
                        case Kind::SetAiSetting:
                        case Kind::ModAiSetting:
                        {
                            if (k != SIZE_MAX && k < combat->actorAi.size())
                            {
                                auto& ai = combat->actorAi[k];
                                auto& field = m.setting == 0 ? ai.hello : m.setting == 1 ? ai.fight
                                    : m.setting == 2 ? ai.flee : ai.alarm;
                                field = std::clamp(m.kind == Kind::SetAiSetting ? m.value : (field + m.value), 0, 100);
                            }
                            break;
                        }
                        case Kind::ForceGreeting:
                        {
                            if (pIdxOpt && k != SIZE_MAX)
                                pendingForcedGreetings.push_back({ *pIdxOpt, playersCount + k, false });
                            break;
                        }
                        case Kind::AiActivate:
                        {
                            if (k != SIZE_MAX && k < combat->actorAi.size() && !m.targetRecord.empty())
                            {
                                AiPackageEntry pkg{};
                                pkg.kind = AiPackageKind::Activate;
                                pkg.targetRecord = m.targetRecord;
                                pkg.fromScript = true;
                                combat->actorAi[k].pushPackage(std::move(pkg));
                            }
                            break;
                        }
                        case Kind::Face:
                        {
                            if (k != SIZE_MAX && k < combat->actorAi.size())
                            {
                                const auto snap = k == 0 ? before : mBinding.mNavigatingActor->neighborSnapshots().at(k - 1);
                                AiPackageEntry pkg{};
                                pkg.kind = AiPackageKind::Face;
                                pkg.faceYaw = std::atan2(m.x - snap.mPosition[0], m.y - snap.mPosition[1]);
                                pkg.fromScript = true;
                                combat->actorAi[k].pushPackage(std::move(pkg));
                            }
                            break;
                        }
                        case Kind::SetPcCrimeLevel:
                        case Kind::ModPcCrimeLevel:
                        {
                            if (pIdxOpt)
                            {
                                auto& pai = combat->players[*pIdxOpt];
                                pai.bounty = std::clamp(m.kind == Kind::SetPcCrimeLevel ? m.value : (pai.bounty + m.value), 0, 10'000'000);
                            }
                            break;
                        }
                        case Kind::PayFine:
                        case Kind::PayFineThief:
                        {
                            if (pIdxOpt)
                            {
                                const size_t pIdx = *pIdxOpt;
                                const bool confiscate = (m.kind == Kind::PayFine);
                                if (confiscate && !combat->players[pIdx].stolenItems.empty())
                                {
                                    pendingConfiscations.emplace_back(pIdx, std::move(combat->players[pIdx].stolenItems));
                                    combat->players[pIdx].stolenItems.clear();
                                }
                                calmWitnessesForPaidCrime(pIdx);
                                if (confiscate)
                                {
                                    combat->players[pIdx].drawState = uint64_t(MWMechanics::DrawState::Nothing);
                                    tickForcedDrawStates[*pid] = uint8_t(MWMechanics::DrawState::Nothing);
                                    auto& notes = tickNotifications[*pid];
                                    if (notes.size() < 4)
                                        notes.emplace_back("Your fine has been paid and stolen goods confiscated.");
                                }
                                else
                                {
                                    auto& notes = tickNotifications[*pid];
                                    if (notes.size() < 4)
                                        notes.emplace_back("Your bounty has been cleared.");
                                }
                            }
                            break;
                        }
                        case Kind::GoToJail:
                        {
                            if (pIdxOpt)
                            {
                                const size_t pIdx = *pIdxOpt;
                                auto& pai = combat->players[pIdx];
                                const int bountyBefore = std::max(pai.bounty,
                                    pai.activeArrest ? pai.activeArrest->bountyAtStart : 0);
                                const auto thresholds = MWMechanics::crimeGuardThresholds(mRuntime.mStore.get<ESM::GameSetting>());
                                const int days = MWMechanics::jailDaysForBounty(bountyBefore, thresholds.daysInPrisonMod);
                                if (!pai.stolenItems.empty())
                                {
                                    pendingConfiscations.emplace_back(pIdx, std::move(pai.stolenItems));
                                    pai.stolenItems.clear();
                                }
                                calmWitnessesForPaidCrime(pIdx);
                                pai.drawState = uint64_t(MWMechanics::DrawState::Nothing);
                                tickForcedDrawStates[*pid] = uint8_t(MWMechanics::DrawState::Nothing);
                                // Roll stock 27-skill jail progression + full personal rest (skip corprus worsening per A1).
                                auto stats = loadCombatStats(mRuntime.mStore, combat->actors[pIdx], timedEffects, pIdx, combatPlayers);
                                std::array<float, ESM::Skill::Length> baseSkills{};
                                for (int si = 0; si < ESM::Skill::Length; ++si)
                                    baseSkills[si] = stats.getSkill(ESM::Skill::indexToRefId(si)).getBase();
                                Misc::Rng::Generator rng{ combat->rng };
                                const auto skillChanges = MWMechanics::rollJailSkillChanges(days, baseSkills, rng);
                                combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                                for (int si = 0; si < ESM::Skill::Length; ++si)
                                {
                                    const auto skId = ESM::Skill::indexToRefId(si);
                                    auto sk = stats.getSkill(skId);
                                    sk.setBase(baseSkills[si]);
                                    stats.setSkill(skId, sk);
                                }
                                for (int dyn = 0; dyn < 3; ++dyn)
                                {
                                    auto v = stats.getDynamic(dyn);
                                    v.setCurrent(v.getModified());
                                    stats.setDynamic(dyn, v);
                                }
                                saveCombatStats(combat->actors[pIdx], stats, timedEffects, pIdx);
                                tickSkillSnapshots[*pid] = buildAllSkillsSnapshot(pIdx);
                                JailServedCue cue;
                                cue.days = uint32_t(days);
                                for (const auto& sc : skillChanges)
                                {
                                    if (cue.messages.size() >= MaximumReplicatedJailMessages) break;
                                    const auto skId = ESM::Skill::indexToRefId(sc.skillIndex);
                                    const auto* skRec = mRuntime.mStore.get<ESM::Skill>().search(skId);
                                    const std::string skName = skRec && !skRec->mName.empty()
                                        ? skRec->mName : std::string(skId.getRefIdString());
                                    cue.messages.push_back("Your " + skName + " skill "
                                        + (sc.delta > 0 ? "increased" : "decreased")
                                        + " to " + std::to_string(sc.newBase) + ".");
                                }
                                tickJailServed[*pid] = std::move(cue);
                                if (const auto* pl = sharedPlayer(*pid); pl && mBinding.mPrisonMarker)
                                    if (const auto dest = mBinding.mPrisonMarker(pl->transform()))
                                        relocations.emplace_back(*pid, dest->marker);
                                // Decision A1: advance shared world clock only when solo; co-op stays personal.
                                if (players.activeSessions().size() == 1)
                                {
                                    soloJailAdvanceHours = double(days) * 24.0;
                                    for (auto& actorAi : combat->actorAi)
                                        fastForwardActorAi(actorAi, float(days) * 24.f);
                                }
                            }
                            break;
                        }
                    }
                }
            }

            // 3. Generalized Assault and Murder reporting across ALL living NPCs (primary + neighbors).
            for (const auto& assault : pendingAssaults)
            {
                if (assault.offender >= playersCount || assault.victimNpcIdx < playersCount
                    || assault.victimNpcIdx >= combat->actors.size())
                    continue;
                const auto* player = sharedPlayer(mBinding.mPlayers[assault.offender]);
                if (!player) continue;
                const size_t k = assault.victimNpcIdx - playersCount;
                const uint64_t victimPlacement = combat->npcPlacements.at(k);
                const auto victimFrame = k == 0 ? before : mBinding.mNavigatingActor->neighborSnapshots().at(k - 1);
                const uint64_t vLife = k == 0 ? (life ? life->generation : 1) : neighborLives.at(k - 1).generation;
                const auto victimRefId = mRuntime.ownerPtr(combatOwner(assault.victimNpcIdx)).getCellRef().getRefId();
                const auto vDisp = committedDisposition(mRuntime.mStore, victimRefId, timedEffects, assault.victimNpcIdx,
                    k < combat->actorAi.size() ? &combat->actorAi[k] : nullptr);
                const uint64_t retained = (k == 0) ? target
                    : (k - 1 < combat->neighborAttacks.size() && combat->neighborAttacks[k - 1].targetKind == 1
                        ? combat->neighborAttacks[k - 1].target : 0);
                // Self-defense against an already-aggressive actor is not a crime.
                if (aggressiveAgainst({ assault.victimNpcIdx, victimFrame, vLife }, vDisp, *player, retained))
                    continue;
                const auto ptr = mRuntime.ownerPtr(combatOwner(assault.victimNpcIdx));
                const ESM::RefId fac = ptr.getType() == ESM::NPC::sRecordId ? ptr.get<ESM::NPC>()->mBase->mFaction : ESM::RefId{};
                (void)reportCrime(assault.offender, MWMechanics::CrimeOffense::Assault, victimPlacement,
                    0, victimRefId, fac, 0, true);
            }
            for (const auto& [killerIdx, victimNpcIdx] : pendingMurders)
            {
                if (killerIdx >= playersCount || victimNpcIdx < playersCount
                    || victimNpcIdx >= combat->actors.size())
                    continue;
                const auto* player = sharedPlayer(mBinding.mPlayers[killerIdx]);
                if (!player) continue;
                const size_t k = victimNpcIdx - playersCount;
                const uint64_t victimPlacement = combat->npcPlacements.at(k);
                const auto ptr = mRuntime.ownerPtr(combatOwner(victimNpcIdx));
                if (ptr.getType() != ESM::NPC::sRecordId) continue;
                const auto* npcRec = ptr.get<ESM::NPC>()->mBase;
                const bool wasHostile = (k < combat->actorAi.size()
                    && (effectiveFight(combat->actorAi[k], mBinding.mPlayers[killerIdx].value()) >= 100
                        || (combat->actorAi[k].findPlayer(mBinding.mPlayers[killerIdx].value())
                            && combat->actorAi[k].findPlayer(mBinding.mPlayers[killerIdx].value())->attackedBy)))
                    || std::ranges::any_of(combat->players[killerIdx].engagements,
                        [&](const auto& e) { return e.witness == victimPlacement; });
                if (wasHostile) continue;
                (void)reportCrime(killerIdx, MWMechanics::CrimeOffense::Murder, victimPlacement,
                    0, npcRec->mId, npcRec->mFaction, 0, false);
            }
        }
        if (mBinding.mWeaponMelee && target && !npcMayAttack)
        { melee = mIdleMelee; target = 0; contact = false; }
        if (anyNpcAreaActive && combat)
        {
            auto npcCasters = dynamicActors.bodies;
            std::vector<size_t> staticCasterIndices;
            if (true)
                for (size_t i = 0; i < mBinding.mStaticNeighbors; ++i)
                {
                    const size_t index = i + playersCount + 1;
                    if (!npcAreaActive(index)) continue;
                    DynamicActorSet::Body body;
                    const auto& frame = beforeNeighbors.at(i);
                    body.collision = {frame.mActor, mRuntime.ownerPtr(combatOwner(index)).getCellRef().getRefId(), frame.mPosition, frame.mYaw};
                    body.casting = combat->neighborCasts.at(i);
                    const auto disposition = committedDisposition(mRuntime.mStore, body.collision.record, timedEffects, index);
                    float nearest = 2048.f * 2048.f;
                    if (!disposition.calm && !commandedDestination(index, frame, victimLife(index).generation))
                    {
                        for (const auto& session : players.activeSessions())
                        {
                            const auto* player = sharedPlayer(session.playerId());
                            if (!player || !sharesGameplayArea(player->transform().cell(), actorCell(frame))
                                || std::ranges::find(mBinding.mPlayers, player->playerId()) == mBinding.mPlayers.end()
                                || combat->actors[actor(player->playerId())][8][2] <= 0) continue;
                            const auto& p = player->transform().position();
                            const std::array<float, 3> point{float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024)};
                            const auto distance = distanceSquared(frame.mPosition, point);
                            if (distance >= nearest || !aggressiveAgainst({index, frame, victimLife(index).generation}, disposition, *player, 0)
                                || !sceneForIndex(index).lineOfSight({frame.mPosition[0], frame.mPosition[1], frame.mPosition[2] + 110},
                                    {point[0], point[1], point[2] + 110}) || !npcDetects(actor(player->playerId()), index, frame)) continue;
                            nearest = distance;
                            body.enemy = {player->playerId().value(), 1, combat->playerLives[actor(player->playerId())].generation};
                        }
                        for (const auto& summonBody : dynamicActors.bodies)
                        {
                            if (summonBody.enemy.kind != 2 || summonBody.enemy.id != frame.mActor
                                || summonBody.enemy.life != victimLife(index).generation) continue;
                            const size_t summonIdx = npcVictim(summonBody.collision.actor);
                            if (!summonIdx || combat->actors[summonIdx][8][2] <= 0) continue;
                            const auto summonFrame = victimScene(summonIdx);
                            if (!sharesGameplayArea(actorCell(summonFrame), actorCell(frame))) continue;
                            const auto distance = distanceSquared(frame.mPosition, summonFrame.mPosition);
                            if (distance >= nearest
                                || !sceneForIndex(index).lineOfSight({frame.mPosition[0], frame.mPosition[1], frame.mPosition[2] + 110},
                                    {summonFrame.mPosition[0], summonFrame.mPosition[1], summonFrame.mPosition[2] + 55})) continue;
                            nearest = distance;
                            body.enemy = {summonBody.collision.actor, 2, victimLife(summonIdx).generation};
                        }
                    }
                    staticCasterIndices.push_back(i);
                    npcCasters.push_back(std::move(body));
                }
            for (auto& body : npcCasters)
            {
                const auto index = npcVictim(body.collision.actor);
                if (!index) throw std::invalid_argument("Dynamic caster placement absent");
                if (!npcAreaActive(index)) continue;
                const auto timingIt = mBinding.mDynamicCasts.find(body.collision.actor);
                if (timingIt == mBinding.mDynamicCasts.end()) { body.casting.reset(); continue; }
                const auto& timing = timingIt->second;
                const auto disposition = committedDisposition(mRuntime.mStore, body.collision.record, timedEffects, index);
                const bool able = combat->actors[index][8][2] > 0 && !victimLife(index).respawnTick
                    && !combat->knockedDown[index] && !hasParalysis(timedEffects, index)
                    && !combat->hitRecoveryTicks[index] && !disposition.calm;
                if (!able) { body.casting.reset(); continue; }
                if (body.casting)
                {
                    auto& cast = *body.casting;
                    std::optional<Cast> candidate;
                    if (cast.phase < ActorCampaignCast::Released)
                    {
                        if (cast.targetKind)
                        {
                            const auto victim = cast.targetKind == uint64_t(MagicUseTargetKind::Actor)
                                ? npcVictim(cast.target) : actor(PlayerId::fromValue(cast.target).value());
                            if ((cast.targetKind == uint64_t(MagicUseTargetKind::Actor) && !victim)
                                || (victim >= playersCount && victimLife(victim).generation != cast.targetLife)
                                || (cast.targetKind == uint64_t(MagicUseTargetKind::Player)
                                    && (combat->playerLives[victim].generation != cast.targetLife
                                        || combat->playerLives[victim].respawnTick
                                        || combat->actors[victim][8][2] <= 0)))
                            { body.casting.reset(); continue; }
                        }
                        candidate = prepareNpcCast({cast.actor, cast.life, cast.cast, MagicUseSourceKind(cast.sourceKind),
                            cast.source, MagicUseTargetKind(cast.targetKind), cast.target});
                        if (!candidate || uint64_t(candidate->record.effects.effects.front().mRange) != cast.range)
                        { body.casting.reset(); continue; }
                        if (candidate->record.effects.hasRange(ESM::RT_Target)
                            && projectiles.size() + casts.size() >= MaximumActorProjectiles) continue;
                    }
                    if (candidate) presentWindup(cast, candidate->effectSource, 2);
                    if (advanceCast(cast, timing.ranges[cast.range])) casts.push_back(*candidate);
                    if (cast.elapsed >= timing.ranges[cast.range].stopTicks) body.casting.reset();
                    continue;
                }
                if (!body.enemy.id || tick.value() / reactionTicks == mActorTick / reactionTicks
                    || combat->neighborAttacks.at(index - (playersCount + 1)).target) continue;
                const auto enemy = body.enemy.kind == 2 ? npcVictim(body.enemy.id)
                    : actor(PlayerId::fromValue(body.enemy.id).value());
                if ((body.enemy.kind == 2 && (!enemy || victimLife(enemy).generation != body.enemy.life))
                    || combat->actors[enemy][8][2] <= 0) continue;
                auto caster = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
                auto victim = loadCombatStats(mRuntime.mStore, combat->actors[enemy], timedEffects, enemy, combatPlayers,
                    enemy < playersCount && combat->players[enemy].werewolf);
                addTimedResistance(caster, timedEffects, index); addTimedResistance(victim, timedEffects, enemy);
                AiMagicContext selection{caster, &victim};
                selection.summonEffects = true;
                selection.enemyWerewolf = victim.isWerewolf();
                const auto values = candidateEquipmentValues(combatOwner(index));
                const ESM::ObjectState* winningWeapon = nullptr;
                float arrow = 0, bolt = 0;
                for (const auto& item : values.mObjects)
                    if (item.mRef.mCount > 0)
                        if (const auto* weapon = mRuntime.mStore.get<ESM::Weapon>().search(item.mRef.mRefID);
                            weapon && (weapon->mData.mType == ESM::Weapon::Arrow || weapon->mData.mType == ESM::Weapon::Bolt))
                        {
                            const auto rating = rateAiWeapon(selection, *weapon, 0, item.mRef.mEnchantmentCharge,
                                mBinding.mEnchantedWeaponsAreMagical, mRuntime.mStore);
                            auto& best = weapon->mData.mType == ESM::Weapon::Arrow ? arrow : bolt;
                            if (rating) best = std::max(best, *rating);
                        }
                for (const auto& item : values.mObjects)
                    if (item.mRef.mCount > 0)
                        if (const auto* weapon = mRuntime.mStore.get<ESM::Weapon>().search(item.mRef.mRefID);
                            weapon && MWMechanics::getWeaponType(weapon->mData.mType)->mWeaponClass != ESM::WeaponType::Ammo)
                        {
                            const auto rating = rateAiWeapon(selection, *weapon,
                                item.mRef.mChargeInt < 0 ? weapon->mData.mHealth : item.mRef.mChargeInt,
                                item.mRef.mEnchantmentCharge, mBinding.mEnchantedWeaponsAreMagical,
                                mRuntime.mStore, arrow, bolt);
                            if (rating && (*rating > selection.weaponRating || (*rating > 0 && *rating == selection.weaponRating
                                && item.mRef.mRefNum == values.mSlots[MWWorld::InventoryStore::Slot_CarriedRight])))
                            { selection.weaponRating = *rating; winningWeapon = &item; }
                        }
                for (const auto& effect : timedEffects)
                {
                    if (effect.expiresTick != UINT64_MAX && effect.expiresTick <= tick.value() + 90) continue;
                    const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
                    const bool harmful = mRuntime.mStore.get<ESM::MagicEffect>().find(id)->mData.mFlags & ESM::MagicEffect::Harmful;
                    if (harmful && effect.actor == index)
                    {
                        if (id == ESM::MagicEffect::Poison) ++selection.selfCures[0];
                        if (id == ESM::MagicEffect::Paralyze) ++selection.selfCures[1];
                    }
                    if (effect.sourceKind) continue;
                    if (effect.actor == index) ++selection.selfDispel[harmful ? 1 : 0];
                    if (effect.actor == enemy) ++selection.enemyDispel[harmful ? 1 : 0];
                }
                std::vector<AiMagicSpell> spells;
                const auto activeOn = [&](size_t target, ESM::RefId source, uint64_t kind) {
                    return std::ranges::any_of(timedEffects, [&](const auto& effect) {
                        return effect.actor == target && effect.source == spellRecordId(source)
                            && effect.sourceKind == kind && effect.caster == body.collision.actor && effect.casterLife == victimLife(index).generation;
                    });
                };
                const auto& known = actorSpells(mRuntime.ownerPtr(combatOwner(index)), &mRuntime.mStore).mList;
                if (known.size() > 1024 || values.mObjects.size() > 4096)
                    throw std::length_error("Dynamic actor combat choices exceed bounds");
                for (const auto id : known)
                    if (const auto* spell = mRuntime.mStore.get<ESM::Spell>().search(id))
                        spells.push_back({spell, false, activeOn(index, id, 0), activeOn(enemy, id, 0)});
                std::vector<AiMagicItem> items;
                for (const auto& item : values.mObjects)
                {
                    if (item.mRef.mCount <= 0 || std::ranges::find(values.mSlots, item.mRef.mRefNum) == values.mSlots.end()) continue;
                    const auto record = MWWorld::inventoryItemRecord(mRuntime.mStore, item.mRef.mRefID);
                    if (record.mWhenUsed) items.push_back({item.mRef.mRefNum, record.mEnchant,
                        item.mRef.mEnchantmentCharge, true, activeOn(index, record.mEnchant, 1), 0.f});
                }
                const auto selected = prepareAiMagicCast(selection, spells, items, mRuntime.mStore);
                if (!selected)
                {
                    if (!winningWeapon) continue;
                    const auto* weapon = mRuntime.mStore.get<ESM::Weapon>().find(winningWeapon->mRef.mRefID);
                    const auto equip = [&](ESM::RefNum item, int slot) {
                        if (!equipmentValues)
                        {
                            equipmentValues.emplace();
                            (void)stagedWeaponCore({}, command.get(), {}, respawn.get(), {}, &*equipmentValues, nullptr, false);
                        }
                        flushEquipmentWear();
                        if (!mRuntime.stageEquipmentSelection(*equipmentValues, combatOwner(index), item, slot))
                            throw std::invalid_argument("Dynamic actor combat equipment selection failed");
                    };
                    if (winningWeapon->mRef.mRefNum != values.mSlots[MWWorld::InventoryStore::Slot_CarriedRight])
                    {
                        (void)mBinding.mNeighborMeleeSet[index - (playersCount + 1)](weapon, rangedWeapon(weapon, true) ? "shoot" : "chop");
                        equip(winningWeapon->mRef.mRefNum, MWWorld::InventoryStore::Slot_CarriedRight);
                    }
                    if (rangedWeapon(weapon, true) && !equippedAmmunition(values, mRuntime.mStore, *weapon, mBinding)
                        && weapon->mData.mType != ESM::Weapon::MarksmanThrown)
                        for (const auto& item : values.mObjects)
                            if (item.mRef.mCount > 0)
                                if (const auto* ammo = mRuntime.mStore.get<ESM::Weapon>().search(item.mRef.mRefID);
                                    ammo && rangedSources(*weapon, *ammo, mRuntime.mStore, mBinding))
                                { equip(item.mRef.mRefNum, MWWorld::InventoryStore::Slot_Ammunition); break; }
                    continue;
                }
                const bool self = selected->spell.effects.onlyRange(ESM::RT_Self);
                const ActorMagicCast use{body.collision.actor, victimLife(index).generation, tick.value(),
                    selected->payment ? MagicUseSourceKind::EnchantedItem : MagicUseSourceKind::Spell,
                    selected->payment ? wireId(selected->payment->instance).value() : spellRecordId(selected->effectSource),
                    self ? MagicUseTargetKind::Self : body.enemy.kind == 2 ? MagicUseTargetKind::Actor : MagicUseTargetKind::Player,
                    self ? 0 : body.enemy.id};
                if (const auto candidate = prepareNpcCast(use))
                {
                    body.casting = ActorCampaignCast{use.actorId, use.life, use.castId, uint64_t(use.sourceKind), use.sourceId,
                        uint64_t(use.targetKind), use.targetId, uint64_t(candidate->record.effects.effects.front().mRange)};
                    body.casting->targetLife = self ? 0 : body.enemy.life;
                }
            }

            for (size_t i = 0; i < npcCasters.size(); ++i)
                if (i < dynamicActors.bodies.size()) dynamicActors.bodies[i].casting = npcCasters[i].casting;
                else combat->neighborCasts.at(staticCasterIndices.at(i - dynamicActors.bodies.size())) = npcCasters[i].casting;
        }

        if (npcMayAttack && !automaticCast && !actorCast && step && active && !respawn && combat && life
            && !life->respawnTick && combat->actors[playersCount][8][2] > 0
            && !combat->knockedDown[playersCount] && !hasParalysis(timedEffects, playersCount) && !combat->hitRecoveryTicks[playersCount]
            && tick.value() / reactionTicks != mActorTick / reactionTicks
            && (true || !weaponCondition(mCombatNpcOwner))
            && (!melee || (mBinding.mWeaponMelee ? !target : !melee->snapshot().mReleased)
                || melee->snapshot().mPhase == MeleeAnimation::Phase::Complete)
            && std::ranges::none_of(projectiles, [&](const auto& flight) {
                return flight.casterKind == 2 && flight.caster == before.mActor;
            }))
        {
            const CanonicalPlayerEntityState* enemy = nullptr;
            float nearest = std::numeric_limits<float>::infinity();
            for (const auto& playerId : mBinding.mPlayers)
            {
                const auto* player = sharedPlayer(playerId);
                if (!player || !sharesGameplayArea(player->transform().cell(), actorCell(before))
                    || combat->actors[actor(playerId)][8][2] <= 0
                    || std::ranges::none_of(players.activeSessions(), [&](const auto& session) {
                        return session.playerId() == playerId;
                    })) continue;
                const auto place = player->transform().position();
                const float dx = float(double(place.x()) / 1024) - before.mPosition[0];
                const float dy = float(double(place.y()) / 1024) - before.mPosition[1];
                const float dz = float(double(place.z()) / 1024) + 64.f - (before.mPosition[2] + 55.f);
                const float distance = dx*dx + dy*dy + dz*dz;
                if (distance < 8.f*8.f || distance > 2048.f*2048.f) continue;
                if (!aggressiveAgainst(selectedContext, npcDisposition, *player, target)) continue;
                if (!mBinding.mNavigatingActor->lineOfSight(
                    {before.mPosition[0], before.mPosition[1], before.mPosition[2] + 110.f},
                    {float(double(place.x()) / 1024), float(double(place.y()) / 1024),
                        float(double(place.z()) / 1024) + 110.f})) continue;
                if (!npcDetects(actor(playerId), playersCount, before)) continue;
                if (distance < nearest || (distance == nearest && enemy && playerId < enemy->playerId()))
                { enemy = player; nearest = distance; }
            }
            if (enemy)
            {
                auto caster = loadCombatStats(mRuntime.mStore, combat->actors[playersCount], timedEffects, playersCount, combatPlayers);
                auto victim = loadCombatStats(mRuntime.mStore, combat->actors[actor(enemy->playerId())],
                    timedEffects, actor(enemy->playerId()), combatPlayers,
                    combat->players[actor(enemy->playerId())].werewolf);
                addTimedResistance(caster, timedEffects, playersCount);
                addTimedResistance(victim, timedEffects, actor(enemy->playerId()));
                victim.setKnockedDown(combat->knockedDown[actor(enemy->playerId())]);
                // The native player casting lifecycle supplies the authoritative
                // spell activity used by stock Silence/Sound target priorities.
                if (combat->playerCasts[actor(enemy->playerId())])
                    victim.setDrawState(MWMechanics::DrawState::Spell);
                AiMagicContext selection{caster, &victim};
                selection.summonEffects = true;
                for (const auto& effect : timedEffects)
                {
                    if (effect.expiresTick != UINT64_MAX && effect.expiresTick <= tick.value() + 90) continue;
                    const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
                    const bool harmful = mRuntime.mStore.get<ESM::MagicEffect>().find(id)->mData.mFlags & ESM::MagicEffect::Harmful;
                    if (harmful && effect.actor == playersCount)
                    {
                        if (id == ESM::MagicEffect::Poison) ++selection.selfCures[0];
                        if (id == ESM::MagicEffect::Paralyze) ++selection.selfCures[1];
                    }
                    if (effect.sourceKind) continue;
                    if (effect.actor == playersCount) ++selection.selfDispel[harmful ? 1 : 0];
                    if (effect.actor == actor(enemy->playerId())) ++selection.enemyDispel[harmful ? 1 : 0];
                }
                selection.enemyWerewolf = victim.isWerewolf();
                std::optional<float> weaponRating = 0.f;
                const ESM::ObjectState* winningWeapon = nullptr;
                const auto values = candidateEquipmentValues(mCombatNpcOwner);
                float arrowRating = 0.f, boltRating = 0.f;
                {
                    // Player contacts still use the bounded body proxy. Keep its
                    // reach basis consistent with authoritative melee validation.
                    float reach = mRuntime.mStore.get<ESM::GameSetting>().find("fCombatDistance")->mValue.getFloat();
                    const auto enemyValues = candidateEquipmentValues(actor(enemy->playerId()));
                    const auto right = enemyValues.mSlots[MWWorld::InventoryStore::Slot_CarriedRight];
                    const auto held = std::ranges::find(enemyValues.mObjects, right,
                        [](const auto& object) { return object.mRef.mRefNum; });
                    if (held != enemyValues.mObjects.end()
                        && mRuntime.mStore.find(held->mRef.mRefID) == ESM::Weapon::sRecordId)
                        reach *= mRuntime.mStore.get<ESM::Weapon>().find(held->mRef.mRefID)->mData.mReach;
                    selection.outsideEnemyReach = std::sqrt(nearest) - 64.f >= reach;
                    for (const auto& item : values.mObjects)
                    {
                        if (item.mRef.mCount <= 0 || mRuntime.mStore.find(item.mRef.mRefID) != ESM::Weapon::sRecordId) continue;
                        const auto* weapon = mRuntime.mStore.get<ESM::Weapon>().find(item.mRef.mRefID);
                        if (weapon->mData.mType != ESM::Weapon::Arrow && weapon->mData.mType != ESM::Weapon::Bolt) continue;
                        const auto rating = rateAiWeapon(selection, *weapon, 0, item.mRef.mEnchantmentCharge,
                            mBinding.mEnchantedWeaponsAreMagical, mRuntime.mStore);
                        if (!rating) { weaponRating.reset(); break; }
                        auto& best = weapon->mData.mType == ESM::Weapon::Arrow ? arrowRating : boltRating;
                        best = std::max(best, *rating);
                    }
                }
                for (const auto& item : values.mObjects)
                {
                    if (!weaponRating) break;
                    if (item.mRef.mCount <= 0 || mRuntime.mStore.find(item.mRef.mRefID) != ESM::Weapon::sRecordId
                        || (!true && item.mRef.mRefNum != values.mSlots[MWWorld::InventoryStore::Slot_CarriedRight])) continue;
                    const auto* weapon = mRuntime.mStore.get<ESM::Weapon>().find(item.mRef.mRefID);
                    const auto weaponClass = MWMechanics::getWeaponType(weapon->mData.mType)->mWeaponClass;
                    if (weaponClass == ESM::WeaponType::Ammo) continue;
                    if (!true && weaponClass != ESM::WeaponType::Melee)
                    { weaponRating.reset(); break; }
                    const auto rating = rateAiWeapon(selection, *weapon,
                        item.mRef.mChargeInt < 0 ? weapon->mData.mHealth : item.mRef.mChargeInt,
                        item.mRef.mEnchantmentCharge, mBinding.mEnchantedWeaponsAreMagical, mRuntime.mStore,
                        arrowRating, boltRating);
                    if (!rating) { weaponRating.reset(); break; }
                    if (*rating > *weaponRating || (*rating > 0 && *rating == *weaponRating
                            && item.mRef.mRefNum == values.mSlots[MWWorld::InventoryStore::Slot_CarriedRight]))
                    { weaponRating = *rating; winningWeapon = &item; }
                }
                // An unsupported weapon retains the existing combat path.
                // Do not pretend it has zero value and favor magic accidentally.
                selection.weaponRating = weaponRating.value_or(0.f);
                const auto ptr = mRuntime.ownerPtr(mCombatNpcOwner);
                const auto& known = actorSpells(ptr, &mRuntime.mStore).mList;
                if (known.size() > MaximumAiMagicSources)
                    throw std::invalid_argument("Automatic NPC spell budget exceeded");
                const auto* race = ptr.getType() == ESM::NPC::sRecordId
                    ? mRuntime.mStore.get<ESM::Race>().find(ptr.get<ESM::NPC>()->mBase->mRace) : nullptr;
                std::vector<AiMagicSpell> sources;
                sources.reserve(known.size());
                for (const auto& id : known)
                {
                    const auto* spell = mRuntime.mStore.get<ESM::Spell>().search(id);
                    if (!spell) continue;
                    const auto plan = prepareInstantSpell(*spell, mRuntime.mStore, true, true);
                    // Filter whole sources before rating: an unsupported winner
                    // must not hide a lower-ranked executable spell.
                    if (!plan || (plan->effects.hasRange(ESM::RT_Touch) && (!true
                        || (!plan->effects.hasRange(ESM::RT_Target) && nearest > std::pow(mRuntime.mStore.get<ESM::GameSetting>().find("fCombatDistance")->mValue.getFloat(), 2))))
                        || std::ranges::any_of(plan->effects.effects, [&](const auto& effect) {
                            return (!true && (!effect.mAttribute.empty() || !effect.mSkill.empty()))
                        || (effect.mArea && ((!true && effect.mRange != ESM::RT_Target)))
                                || (effect.mDuration && !true);
                        }) || (plan->effects.hasRange(ESM::RT_Target)
                            && projectiles.size() + casts.size() >= MaximumActorProjectiles)) continue;
                    const auto activeOn = [&](size_t index) {
                        return std::ranges::any_of(timedEffects, [&](const auto& effect) {
                            return effect.actor == index && effect.sourceKind == uint64_t(MagicUseSourceKind::Spell)
                                && effect.source == spellRecordId(id) && effect.casterKind == 2
                                && effect.caster == before.mActor && effect.casterLife == life->generation;
                        });
                    };
                    sources.push_back({spell, race && race->mPowers.exists(id), activeOn(playersCount), activeOn(actor(enemy->playerId()))});
                }
                std::vector<AiMagicItem> items;
                for (const auto& item : values.mObjects)
                {
                    if (item.mRef.mCount <= 0 || std::ranges::find(values.mSlots, item.mRef.mRefNum) == values.mSlots.end()) continue;
                    const auto record = MWWorld::inventoryItemRecord(mRuntime.mStore, item.mRef.mRefID);
                    if (!record.mWhenUsed) continue;
                    const auto* enchantment = mRuntime.mStore.get<ESM::Enchantment>().find(record.mEnchant);
                    const auto plan = prepareEnchantmentCast(*enchantment, caster, item.mRef.mEnchantmentCharge, mRuntime.mStore, true);
                    if (!plan || (!true && std::ranges::any_of(plan->effects.effects,
                            [](const auto& effect) { return !effect.mAttribute.empty() || !effect.mSkill.empty(); })) || (plan->effects.hasRange(ESM::RT_Touch) && (!true
                        || (!plan->effects.hasRange(ESM::RT_Target) && nearest > std::pow(mRuntime.mStore.get<ESM::GameSetting>().find("fCombatDistance")->mValue.getFloat(), 2))))
                        || (plan->effects.hasRange(ESM::RT_Target) && projectiles.size() + casts.size() >= MaximumActorProjectiles)) continue;
                    bool activeSelf = false;
                    float enemyDuration = 0.f;
                    for (const auto& effect : timedEffects)
                        if (effect.sourceKind == uint64_t(MagicUseSourceKind::EnchantedItem)
                            && effect.source == spellRecordId(record.mEnchant) && effect.casterKind == 2
                            && effect.caster == before.mActor && effect.casterLife == life->generation)
                        {
                            activeSelf |= effect.actor == playersCount;
                            if (effect.actor == actor(enemy->playerId()))
                                enemyDuration = std::max(enemyDuration, float(effect.expiresTick - tick.value()) / 30.f);
                        }
                    items.push_back({item.mRef.mRefNum, record.mEnchant, item.mRef.mEnchantmentCharge, true, activeSelf, enemyDuration});
                }
                const auto selected = weaponRating
                    ? prepareAiMagicCast(selection, sources, items, mRuntime.mStore) : std::nullopt;
                bool flee = false;
                if (weaponRating)
                {
                    const auto& settings = mRuntime.mStore.get<ESM::GameSetting>();
                    const float distanceBias = MWMechanics::fightDistanceBias(std::sqrt(nearest),
                        settings.find("iFightDistanceBase")->mValue.getInteger(),
                        settings.find("fFightDistanceMultiplier")->mValue.getFloat());
                    const float rating = MWMechanics::fleeRating(npcDisposition.flee,
                        caster.getHealth().getRatio(false),
                        settings.find("fAIFleeHealthMult")->mValue.getFloat(),
                        settings.find("fAIFleeFleeMult")->mValue.getFloat(), distanceBias);
                    flee = MWMechanics::fleeOverAttack(rating,
                        selected ? selected->rating : *weaponRating);
                }
                if (flee)
                {
                    const auto& settings = mRuntime.mStore.get<ESM::GameSetting>();
                    melee = mIdleMelee; target = 0; contact = false;
                    if (tick.value() > UINT64_MAX - 30)
                        throw std::invalid_argument("Native flee deadline exhausted");
                    const auto enemyIndex = actor(enemy->playerId());
                    const auto enemyValues = candidateEquipmentValues(enemyIndex);
                    const auto right = enemyValues.mSlots[MWWorld::InventoryStore::Slot_CarriedRight];
                    const auto held = std::ranges::find_if(enemyValues.mObjects,
                        [&](const auto& item) { return item.mRef.mRefNum == right; });
                    const auto* weapon = held == enemyValues.mObjects.end() ? nullptr
                        : mRuntime.mStore.get<ESM::Weapon>().search(held->mRef.mRefID);
                    float attackDistance = 1.f;
                    const auto targetSpeed = [&](const auto& effects) {
                        for (const auto& effect : effects.mList)
                            if (effect.mData.mRange == ESM::RT_Target)
                                return mRuntime.mStore.get<ESM::MagicEffect>()
                                    .find(effect.mData.mEffectID)->mData.mSpeed;
                        return 1.f;
                    };
                    const auto& selection = combat->players[enemyIndex];
                    if (!weapon && selection.drawState != uint64_t(MWMechanics::DrawState::Spell))
                        attackDistance = settings.find("fHandToHandReach")->mValue.getFloat();
                    else if (selection.drawState == uint64_t(MWMechanics::DrawState::Spell))
                    {
                        if (!selection.selectedSpell.empty())
                            attackDistance = targetSpeed(mRuntime.mStore.get<ESM::Spell>()
                                .find(selection.selectedSpell)->mEffects);
                        else if (selection.selectedEnchantedItem)
                        {
                            const auto item = std::ranges::find_if(enemyValues.mObjects, [&](const auto& value) {
                                return wireId(value.mRef.mRefNum).value() == selection.selectedEnchantedItem;
                            });
                            if (item != enemyValues.mObjects.end())
                            {
                                const auto record = MWWorld::inventoryItemRecord(mRuntime.mStore, item->mRef.mRefID);
                                if (!record.mEnchant.empty())
                                    attackDistance = targetSpeed(mRuntime.mStore.get<ESM::Enchantment>()
                                        .find(record.mEnchant)->mEffects);
                            }
                        }
                        attackDistance *= std::max(1000.f,
                            settings.find("fTargetSpellMaxSpeed")->mValue.getFloat());
                    }
                    else if (!true && combat->playerCasts[enemyIndex])
                    {
                        const auto& cast = combat->playerCasts[enemyIndex];
                        if (cast->sourceKind == uint64_t(MagicUseSourceKind::Spell))
                        {
                            if (const auto* spell = spellBySource(mRuntime.mStore, cast->source))
                                attackDistance = targetSpeed(spell->mEffects);
                        }
                        else if (cast->sourceKind == uint64_t(MagicUseSourceKind::EnchantedItem))
                        {
                            const auto item = std::ranges::find_if(enemyValues.mObjects,
                                [&](const auto& value) { return wireId(value.mRef.mRefNum).value() == cast->source; });
                            if (item != enemyValues.mObjects.end())
                            {
                                const auto record = MWWorld::inventoryItemRecord(mRuntime.mStore, item->mRef.mRefID);
                                if (!record.mEnchant.empty())
                                    if (const auto* enchantment = mRuntime.mStore.get<ESM::Enchantment>()
                                            .search(record.mEnchant))
                                        attackDistance = targetSpeed(enchantment->mEffects);
                            }
                        }
                        attackDistance *= std::max(1000.f,
                            settings.find("fTargetSpellMaxSpeed")->mValue.getFloat());
                    }
                    else if (weapon)
                    {
                        if (MWMechanics::getWeaponType(weapon->mData.mType)->mWeaponClass != ESM::WeaponType::Melee)
                        {
                            attackDistance = settings.find("fProjectileMaxSpeed")->mValue.getFloat();
                            const auto ammoSlot = enemyValues.mSlots[MWWorld::InventoryStore::Slot_Ammunition];
                            const auto ammo = std::ranges::find_if(enemyValues.mObjects,
                                [&](const auto& item) { return item.mRef.mRefNum == ammoSlot; });
                            if (ammo != enemyValues.mObjects.end())
                                if (const auto* record = mRuntime.mStore.get<ESM::Weapon>().search(ammo->mRef.mRefID))
                                    attackDistance *= record->mData.mSpeed;
                        }
                        else if (weapon->mData.mReach > 1) attackDistance = weapon->mData.mReach;
                    }
                    attackDistance = std::max(attackDistance, 1.f);
                    const float combatDistance = settings.find("fCombatDistance")->mValue.getFloat()
                        * ((true ? selection.werewolf : victim.isWerewolf()) ? 1.f
                            + settings.find("fCombatDistanceWerewolfMod")->mValue.getFloat() : 1.f);
                    if (!std::isfinite(attackDistance) || attackDistance > 1e7f
                        || !std::isfinite(combatDistance) || combatDistance <= 0.f
                        || combatDistance > 1e7f)
                        throw std::invalid_argument("Native flee attack distance outside bounds");
                    if (attackDistance < combatDistance) attackDistance *= combatDistance;
                    const auto enemyPlace = enemy->transform().position();
                    const std::array<float, 3> enemyPosition{float(double(enemyPlace.x()) / 1024),
                        float(double(enemyPlace.y()) / 1024), float(double(enemyPlace.z()) / 1024)};
                    const float x = enemyPosition[0] - before.mPosition[0];
                    const float y = enemyPosition[1] - before.mPosition[1];
                    const float z = enemyPosition[2] - before.mPosition[2];
                    const auto enemyPtr = mRuntime.ownerPtr(enemyIndex);
                    const auto* enemyNpc = enemyPtr.get<ESM::NPC>();
                    const bool trigger = MWMechanics::fleeWithinAttackDistance(
                        mBinding.mNavigatingActor->lineOfSight(
                            {before.mPosition[0], before.mPosition[1], before.mPosition[2] + 110.f},
                            {enemyPosition[0], enemyPosition[1], enemyPosition[2] + 110.f}),
                        attackDistance, std::sqrt(x*x + y*y + z*z),
                        mBinding.mNavigatingActor->selectedActorHalfExtentY(),
                        mBinding.mNavigatingActor->npcHalfExtentY(enemyNpc->mBase->mRace,
                            enemyPtr.getCellRef().getScale()));
                    if (trigger && (combat->fleeTarget != enemy->playerId().value()
                        || combat->fleeUntil <= tick.value()))
                    {
                        std::array<float, 3> destination{};
                        const auto fleeingActor = mRuntime.ownerPtr(mCombatNpcOwner);
                        const auto points = fleeingActor.getClass().isPureWaterCreature(fleeingActor)
                            ? std::vector<std::array<float, 3>>{}
                            : mBinding.mNavigatingActor->fleePathgridDestinations();
                        if (!points.empty())
                        {
                            Misc::Rng::Generator rng{combat->rng};
                            destination = points[Misc::Rng::rollDice(points.size(), rng)];
                            combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                        }
                        combat->fleeTarget = enemy->playerId().value();
                        combat->fleeUntil = tick.value() + 30;
                        combat->fleeDestination = destination;
                    }
                    else if (trigger && combat->fleeDestination != std::array<float, 3>{})
                        combat->fleeUntil = tick.value() + 30;
                }
                else if (selected)
                {
                    { combat->fleeTarget = combat->fleeUntil = 0; combat->fleeDestination = {}; }
                    const bool self = selected->spell.effects.onlyRange(ESM::RT_Self);
                    actorCast = ActorMagicCast{before.mActor, life->generation, tick.value(),
                        selected->payment ? MagicUseSourceKind::EnchantedItem : MagicUseSourceKind::Spell,
                        selected->payment ? wireId(selected->payment->instance).value() : spellRecordId(selected->effectSource),
                        self ? MagicUseTargetKind::Self : MagicUseTargetKind::Player,
                        self ? 0 : enemy->playerId().value()};
                    automaticCast = true;
                }
                else if (mBinding.mWeaponMelee && weaponRating)
                {
                    { combat->fleeTarget = combat->fleeUntil = 0; combat->fleeDestination = {}; }
                    // A completed swing returns to selection on the same durable
                    // reaction cadence as casting. Never execute the old weapon
                    // while the winning carried item waits for its equipment tick.
                    melee = mIdleMelee; target = 0; contact = false;
                    const auto* weapon = winningWeapon
                        ? mRuntime.mStore.get<ESM::Weapon>().find(winningWeapon->mRef.mRefID) : nullptr;
                    const bool ranged = rangedWeapon(weapon, true);
                    if (ranged && !true)
                        throw std::invalid_argument("Native NPC ranged selection has unsupported source");
                    if (winningWeapon && winningWeapon->mRef.mRefNum
                        != values.mSlots[MWWorld::InventoryStore::Slot_CarriedRight])
                    {
                        if (!command)
                        {
                            // Validate the executable clip before preparing any equipment.
                            if (ranged)
                                (void)mBinding.mWeaponMelee(weapon, "shoot");
                            else if (true)
                                for (const auto mode : {"chop", "slash", "thrust"})
                                    (void)mBinding.mWeaponMelee(weapon, mode);
                            else (void)mBinding.mWeaponMelee(weapon, {});
                            std::optional<EquipmentRuntime::PreparedEquipment> prepared;
                            PlainEquipmentValues equipped;
                            if (equipmentValues)
                            {
                                flushEquipmentWear();
                                if (!mRuntime.stageEquipmentSelection(*equipmentValues, mCombatNpcOwner,
                                        winningWeapon->mRef.mRefNum, MWWorld::InventoryStore::Slot_CarriedRight))
                                    throw std::invalid_argument("NPC candidate weapon selection failed");
                                equipped = candidateEquipmentValues(mCombatNpcOwner);
                            }
                            else
                            {
                                prepared.emplace(mRuntime.prepareNpcEquipment(mCombatNpcOwner, winningWeapon->mRef.mRefNum));
                                equipped = mRuntime.preparedValues(*prepared, mCombatNpcOwner);
                            }
                            Misc::Rng::Generator rng{combat->rng};
                            const auto previous = timedEffects;
                            if (reconcileConstants(equipped, playersCount, candidateCasterIdentity(playersCount), tick.value(), mRuntime.mStore,
                                    true, timedEffects, &rng, true,
                                    true, true,
                                    true, aiNpc, aiUndead, levitationEnabled, true,
                                    true, true, true, passiveResistance))
                                updateResources(playersCount, previous, timedEffects, true);
                            combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                            if (prepared) command = std::make_unique<EquipmentTransaction>(*this, players, std::nullopt, std::move(*prepared));
                        }
                    }
                    else if (ranged && !equippedAmmunition(values, mRuntime.mStore, *weapon,
                        mBinding)
                        && weapon->mData.mType != ESM::Weapon::MarksmanThrown)
                    {
                        const auto ammunition = std::ranges::find_if(values.mObjects, [&](const auto& item) {
                            if (item.mRef.mCount <= 0 || mRuntime.mStore.find(item.mRef.mRefID) != ESM::Weapon::sRecordId)
                                return false;
                            return rangedSources(*weapon, *mRuntime.mStore.get<ESM::Weapon>().find(item.mRef.mRefID),
                                mRuntime.mStore, mBinding);
                        });
                        if (ammunition != values.mObjects.end() && !command)
                        {
                            if (equipmentValues)
                            {
                                flushEquipmentWear();
                                if (!mRuntime.stageEquipmentSelection(*equipmentValues, mCombatNpcOwner,
                                        ammunition->mRef.mRefNum, MWWorld::InventoryStore::Slot_Ammunition))
                                    throw std::invalid_argument("NPC candidate ammunition selection failed");
                            }
                            else
                            {
                                auto prepared = mRuntime.prepareNpcEquipment(mCombatNpcOwner, ammunition->mRef.mRefNum,
                                    MWWorld::InventoryStore::Slot_Ammunition);
                                command = std::make_unique<EquipmentTransaction>(*this, players, std::nullopt, std::move(prepared));
                            }
                        }
                    }
                    else if (weapon || !values.mSlots[MWWorld::InventoryStore::Slot_CarriedRight].isSet())
                    {
                        Misc::Rng::Generator rng{combat->rng};
                        const auto mode = ranged ? std::string_view("shoot") : true
                            ? MWMechanics::chooseMeleeAttack(weapon, rng) : std::string_view{};
                        melee = mBinding.mWeaponMelee(weapon, mode);
                        if (true || ranged) combat->npcAction = tick.value();
                        combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                        target = enemy->playerId().value();
                    }
                }
            }
        }
        if (actorCast)
        {
            const auto candidate = prepareNpcCast(*actorCast);
            if (!candidate) throw std::invalid_argument("Native actor cast source or target became invalid");
            breakInvisibility(playersCount);
            if (true)
            {
                if (casting) throw std::invalid_argument("Native actor already casting");
                const auto& use = *actorCast;
                casting = ActorCampaignCast{use.actorId, use.life, use.castId, uint64_t(use.sourceKind), use.sourceId,
                    uint64_t(use.targetKind), use.targetId, uint64_t(candidate->record.effects.effects.front().mRange)};
                if (use.targetKind == MagicUseTargetKind::Player)
                    casting->targetLife = combat->playerLives[actor(PlayerId::fromValue(use.targetId).value())].generation;
                automaticCast = true;
            }
            else casts.push_back(*candidate);
        }
        if (mBinding.mWeaponMelee && automaticCast)
        { melee = mIdleMelee; target = 0; contact = false; }
        const auto applyContactEffects = [&](size_t index, const PreparedInstantEffects& effects, int range,
            ActorCasterIdentity identity, MagicUseSourceKind sourceKind, uint64_t source, uint64_t effectSource,
            Misc::Rng::Generator& rng, std::span<const uint64_t> ordinals = {}, uint64_t presentationCommand = 0) {
            if (!opportunityAllows(index, identity)) return;
            auto victim = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
            addTimedResistance(victim, timedEffects, index);
            const auto result = resolveEffects(effects, range,
                index, victim, tick.value(),
                identity, effectSource, uint64_t(sourceKind), rng,
                mRuntime.mStore, timedEffects, true,
                mBinding.mUncappedDamageFatigue, ordinals, nullptr, presentationCommand);
            saveCombatStats(combat->actors[index], victim, timedEffects, index);
            {
                combat->knockedDown[index] = victim.getHealth().getCurrent() > 0
                    && (fatigueKnockout(victim, true)
                        || (combat->knockedDown[index]));
                if (index == playersCount && (combat->knockedDown[playersCount] || hasParalysis(timedEffects, playersCount)))
                {
                    step.reset(); after = before; report.status = Diagnostics::Status::Idle;
                    melee = mIdleMelee;
                    target = 0; contact = false;
                }
            }
            const bool died = victim.getHealth().getCurrent() <= 0;
            if (index < playersCount)
            {
                const bool harmfulToPlayer = std::ranges::any_of(effects.effects, [&](const auto& e) {
                    const auto* mgef = mRuntime.mStore.get<ESM::MagicEffect>().search(e.mEffectID);
                    return mgef && (mgef->mData.mFlags & ESM::MagicEffect::Harmful);
                });
                if (harmfulToPlayer) playerCombatInterrupted[index] = true;
            }
            if (died) recordActorDeath(index, identity);
            else if (index >= playersCount && identity.kind == 1)
            {
                const bool harmful = std::ranges::any_of(effects.effects, [&](const auto& e) {
                    const auto* mgef = mRuntime.mStore.get<ESM::MagicEffect>().search(e.mEffectID);
                    return mgef && (mgef->mData.mFlags & ESM::MagicEffect::Harmful);
                });
                if (harmful)
                    if (const auto casterPlayer = PlayerId::fromValue(identity.id))
                        if (const auto casterIdx = findPlayerIndex(*casterPlayer))
                        {
                            const auto victimPtr = mRuntime.ownerPtr(combatOwner(index));
                            if (victimPtr.getType() == ESM::NPC::sRecordId && !victim.isWerewolf()
                                && victim.getMagicEffects().getOrDefault(ESM::MagicEffect::Vampirism).getMagnitude() <= 0)
                            {
                                pendingAssaults.push_back({ *casterIdx, index, false });
                            }
                            else if (!DynamicActorOwnership::dynamic(combat->npcPlacements.at(index - playersCount)))
                            {
                                const uint64_t witnessId = combat->npcPlacements.at(index - playersCount);
                                auto& engagements = combat->players[*casterIdx].engagements;
                                if (std::ranges::none_of(engagements, [&](const auto& e) { return e.witness == witnessId; })
                                    && engagements.size() < 128)
                                    engagements.insert(std::lower_bound(engagements.begin(), engagements.end(), witnessId,
                                        [](const auto& e, uint64_t id) { return e.witness < id; }), {witnessId, tick.value(), 100});
                            }
                        }
            }
            spellCasts.push_back(MagicUseCombatEvent{wireCaster({identity.id, identity.kind, identity.life}),
                sourceKind, source,
                index >= playersCount ? MagicUseTargetKind::Actor : MagicUseTargetKind::Player,
                index >= playersCount ? (index == playersCount ? before.mActor : combat->npcPlacements.at(index - playersCount))
                    : mBinding.mPlayers[index].value(),
                CombatRevision::fromValue(tick.value()).value(),
                CombatRevision::fromValue(tick.value()).value(), true,
                0.f, 0.f, 0.f, result.health, result.fatigue, result.magicka, died, std::max(uint64_t(1), identity.life)});
        };
        const auto combatPosition = [&](size_t index, bool travel = false) -> std::optional<std::array<float, 3>> {
            if (index == playersCount)
                return std::array<float, 3>{before.mPosition[0], before.mPosition[1], before.mPosition[2] + 55.f};
            if (index > playersCount)
            {
                const auto scene = victimScene(index);
                return std::array<float, 3>{scene.mPosition[0], scene.mPosition[1], scene.mPosition[2] + 55.f};
            }
            const auto* player = sharedPlayer(mBinding.mPlayers[index]);
            if (!player || (travel ? !worldDomain(player->transform().cell())
                                  : (true ? !worldDomain(player->transform().cell()) : player->transform().cell() != actorCell(before)))
                || std::ranges::none_of(players.activeSessions(), [&](const auto& session) { return session.playerId() == player->playerId(); })) return {};
            const auto position = player->transform().position();
            return std::array<float, 3>{float(double(position.x()) / 1024), float(double(position.y()) / 1024), float(double(position.z()) / 1024) + 64.f};
        };
        const auto applyObjectEffects = [&](const PreparedInstantEffects& plan, int range, uint64_t hit,
            const std::array<float, 3>& center, Misc::Rng::Generator& rng, ActorCasterIdentity caster,
            uint64_t sourceKind, uint64_t source, uint64_t cast, const ActorCampaignProjectile* flight = nullptr) {
            for (size_t ordinal = 0; ordinal < plan.effects.size(); ++ordinal)
            {
                const auto& effect = plan.effects[ordinal];
                if (effect.mRange != range) continue;
                const bool lockMagic = effect.mEffectID == ESM::MagicEffect::Lock || effect.mEffectID == ESM::MagicEffect::Open;
                const bool hitVisual = mRuntime.mStore.get<ESM::MagicEffect>().find(effect.mEffectID)->mData.mFlags & ESM::MagicEffect::NoDuration;
                if (!lockMagic && !hitVisual) continue;
                const auto selected = [&](uint64_t id, CellId cell, const ESM::Position& position) {
                    return sharesGameplayArea(cell, (flight && flight->cell ? *flight->cell : caster.kind == 2
                        ? combatCell(npcVictim(caster.id)) : combatCell(actor(PlayerId::fromValue(caster.id).value())))) && (id == hit || (effect.mArea > 0
                        && distanceSquared(center, {position.pos[0], position.pos[1], position.pos[2]})
                            <= std::pow(effect.mArea * 22.f, 2)));
                };
                const auto apply = [&](uint64_t id, uint8_t targetKind) {
                    if (flight && flight->target == id && flight->targetKind == targetKind)
                    {
                        const auto revision = targetKind == 3
                            ? doorContactRevision(*mAreaDoors[size_t(std::ranges::find(mBinding.mDoors, id,
                                &InventoryServiceBinding::OrdinaryDoorPlacement::mId) - mBinding.mDoors.begin())].state)
                            : areaContainerLock(container(ContainerId::fromValue(id))).revision;
                        if (revision != flight->generation) return;
                    }
                    uint8_t sound = 0;
                    if (lockMagic)
                    {
                        const int magnitude = int(MWMechanics::rollEffectMagnitude(float(effect.mMagnMin), float(effect.mMagnMax), rng));
                        if (!(targetKind == 3 ? stageDoorSpell(command, id, effect.mEffectID, magnitude, &sound)
                                              : stageContainerSpell(command, id, effect.mEffectID, magnitude, &sound)))
                            throw std::invalid_argument("Object effect could not join actor transaction");
                        // Casting Open on an owned locked door/container triggers Trespassing when witnessed.
                        if (effect.mEffectID == ESM::MagicEffect::Open && caster.kind == 1 && combat)
                        {
                            if (const auto casterPid = PlayerId::fromValue(caster.id))
                                if (const auto cIdx = findPlayerIndex(*casterPid))
                                {
                                    ESM::RefId ownerId, ownerFac;
                                    int ownerRank = 0;
                                    bool wasLocked = false;
                                    if (targetKind == 3)
                                    {
                                        const auto dIt = std::ranges::find(mBinding.mDoors, id,
                                            &InventoryServiceBinding::OrdinaryDoorPlacement::mId);
                                        if (dIt != mBinding.mDoors.end())
                                        {
                                            ownerId = dIt->mRef.mOwner;
                                            ownerFac = dIt->mRef.mFaction;
                                            ownerRank = dIt->mRef.mFactionRank;
                                            wasLocked = mAreaDoors[size_t(dIt - mBinding.mDoors.begin())].state->mRef.mLockLevel > 0;
                                        }
                                    }
                                    else
                                    {
                                        const auto cIt = std::ranges::find_if(mBinding.mContainers,
                                            [&](const auto& c) { return c.mId.value() == id; });
                                        if (cIt != mBinding.mContainers.end())
                                        {
                                            if (cIt->mPlacement)
                                            {
                                                ownerId = cIt->mPlacement->mOwner;
                                                ownerFac = cIt->mPlacement->mFaction;
                                                ownerRank = cIt->mPlacement->mFactionRank;
                                            }
                                            wasLocked = areaContainerLock(size_t(cIt - mBinding.mContainers.begin())).level > 0;
                                            if (Misc::StringUtils::ciEqual(cIt->mBase.getRefIdString(), "stolen_goods"))
                                                ownerId = ESM::RefId::stringRefId("stolen_goods");
                                        }
                                    }
                                    if (wasLocked && isOwnedByOther(*cIdx, ownerId, ownerFac, ownerRank))
                                        (void)reportCrime(*cIdx, MWMechanics::CrimeOffense::Trespassing, 0, 0, ownerId, ownerFac, ownerRank);
                                }
                        }
                    }
                    if (magicImpactCues.size() >= MaximumReplicatedMagicImpactCues) return;
                    MagicImpactCue cue{uint8_t(caster.kind), uint8_t(sourceKind), caster.id, caster.life,
                        cast, magicVisualRecord(sourceKind, source), center, uint8_t(range)};
                    cue.presentation = 1; cue.targetKind = targetKind; cue.target = id; cue.targetLife = 1;
                    cue.ordinal = uint16_t(ordinal); cue.objectSound = sound;
                    magicImpactCues.push_back(std::move(cue));
                };
                for (const auto& door : mBinding.mDoors)
                    if (selected(door.mId, door.mCell, door.mRef.mPos)) apply(door.mId, 3);
                for (const auto& container : mBinding.mContainers)
                    if (container.mPlacement && mRuntime.mStore.get<ESM::Container>().search(container.mBase)
                        && selected(container.mId.value(), container.mCell, container.mPlacement->mPos)) apply(container.mId.value(), 4);
            }
        };
        for (auto cast : casts)
        {
            const auto& context = cast.context;
            if (context.combatIndex < playersCount)
            {
                ClientMagicUseCommand use{SessionId::fromValue(1).value(), SessionGeneration::initial(),
                    CommandSequence::initial(), CommandId::fromValue(cast.commandId).value(), CanonicalRevision::initial(),
                    cast.sourceKind, cast.sourceId, cast.targetKind, cast.targetId, tick};
                auto current = preparePlayerMagicSource(mBinding.mPlayers[context.combatIndex], use, *combat, timedEffects, command.get());
                if (!current) { combat->playerCasts[context.combatIndex].reset(); continue; }
                cast.record = std::move(current->spell); cast.charge = current->charge; cast.effectSource = current->effectSource;
            }
            const auto& spellRecord = cast.record;
            const auto& spellCharge = cast.charge;
            const auto spellEffectSource = cast.charge ? cast.effectSource : cast.sourceId;
            const size_t owner = context.combatIndex;
            const bool targetDead = owner >= playersCount
                && ((cast.targetKind == MagicUseTargetKind::Player
                        && combat->actors[actor(PlayerId::fromValue(cast.targetId).value())][8][2] <= 0)
                    || (cast.targetKind == MagicUseTargetKind::Actor
                        && (!npcVictim(cast.targetId) || combat->actors[npcVictim(cast.targetId)][8][2] <= 0)));
            if (combat->actors[owner][8][2] <= 0 || combat->knockedDown[owner] || hasParalysis(timedEffects, owner)
                || (combat->hitRecoveryTicks[owner]) || targetDead)
            {
                // Earlier effects or combat can incapacitate an admitted caster.
                // Cancel only this launch: rolling back the tick also erases its
                // cause and unrelated progress, so retries can stall simulation.
                if (owner == playersCount) casting.reset();
                else if (owner < playersCount) combat->playerCasts[owner].reset();
                spellCasts.push_back(MagicUseCombatEvent{wireCaster(context.identity), cast.sourceKind, cast.sourceId,
                    cast.targetKind, cast.targetId, CombatRevision::fromValue(tick.value()).value(),
                    CombatRevision::fromValue(tick.value()).value(), false,
                    0.f, 0.f, 0.f, 0.f, 0.f, 0.f, false, std::max(uint64_t(1), context.identity.life)});
                continue;
            }
            if (owner < playersCount
                && (!combat->playerCasts[owner] || !playerTargetValid(*combat->playerCasts[owner], spellRecord.effects)
                    || (spellRecord.effects.hasRange(ESM::RT_Target) && projectiles.size() >= MaximumActorProjectiles)
                    || combat->actors[owner][9][2] < spellRecord.cost))
            { combat->playerCasts[owner].reset(); continue; }
            auto caster = loadCombatStats(mRuntime.mStore, combat->actors[owner], timedEffects, owner, combatPlayers);
            addTimedResistance(caster, timedEffects, owner);
            Misc::Rng::Generator rng;
            Misc::Rng::deserialize(std::to_string(combat->rng), rng);
            auto launch = spellCharge
                ? InstantSpellLaunch{true, {}}
                : launchInstantSpell(spellRecord, caster, mRuntime.mStore, rng,
                    mBinding.mUncappedDamageFatigue, !true);
            if (!launch.succeeded && spellRecord.source)
            {
                if (magicImpactCues.size() < MaximumReplicatedMagicImpactCues)
                {
                    ESM::RefId school;
                    MWMechanics::getSpellSuccessChance(*spellRecord.source, caster, mRuntime.mStore, true, false, &school);
                    MagicImpactCue cue{uint8_t(context.identity.kind), uint8_t(cast.sourceKind), context.identity.id,
                        context.identity.life, cast.commandId, magicVisualRecord(uint64_t(cast.sourceKind), spellEffectSource), {}, 3};
                    cue.presentation = 2; cue.school = uint8_t(ESM::MagicSchool::skillRefIdToIndex(school));
                    magicImpactCues.push_back(std::move(cue));
                }
            }
            if (launch.succeeded && spellRecord.source && spellRecord.source->mData.mType == ESM::Spell::ST_Power)
            {
                if (combat->powers.size() >= ActorCampaignCombat::MaximumPowerUses
                    || gameNowMs > UINT64_MAX - MWMechanics::PowerCooldownMilliseconds)
                    throw std::invalid_argument("Native power cooldown capacity exhausted");
                combat->powers.push_back({owner, cast.sourceId, gameNowMs + MWMechanics::PowerCooldownMilliseconds});
            }
            if (launch.succeeded)
            {
                if (!spellCharge && !true)
                    stageTimedResistance(spellRecord.effects, ESM::RT_Self, owner,
                        tick.value(), timedEffects);
                else
                {
                    const auto applied = resolveEffects(spellRecord.effects, ESM::RT_Self,
                        owner, caster, tick.value(),
                        context.identity, spellCharge ? spellEffectSource : cast.sourceId,
                        uint64_t(cast.sourceKind), rng, mRuntime.mStore, timedEffects,
                        true, mBinding.mUncappedDamageFatigue, {}, nullptr, cast.commandId);
                    launch.result.health += applied.health;
                    launch.result.magicka += applied.magicka;
                    launch.result.fatigue += applied.fatigue;
                }
            }
            if (spellCharge) charges.push_back(*spellCharge);
            combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
            saveCombatStats(combat->actors[owner], caster, timedEffects, owner);
            if (true)
                combat->knockedDown[owner] = caster.getHealth().getCurrent() > 0
                    && (fatigueKnockout(caster, true)
                        || (combat->knockedDown[owner]));
            if (caster.getHealth().getCurrent() <= 0) recordActorDeath(owner, context.identity);
            spellCasts.push_back(MagicUseCombatEvent{wireCaster(context.identity), cast.sourceKind, cast.sourceId,
                cast.targetKind, cast.targetId, CombatRevision::fromValue(tick.value()).value(),
                CombatRevision::fromValue(tick.value()).value(), launch.succeeded, launch.result.health,
                launch.result.fatigue, launch.result.magicka, 0.f, 0.f, 0.f, false, std::max(uint64_t(1), context.identity.life)});
            if (launch.succeeded)
                if (const auto origin = combatPosition(owner, owner < playersCount
                        && playerTravelEffects(spellRecord.effects)))
                {
                    if (magicImpactCues.size() < MaximumReplicatedMagicImpactCues)
                        magicImpactCues.push_back({uint8_t(context.identity.kind == 2 ? 2 : 1),
                            uint8_t(cast.sourceKind), context.identity.id,
                            std::max<uint64_t>(1, context.identity.life), std::max<uint64_t>(1, cast.commandId),
                            magicVisualRecord(uint64_t(cast.sourceKind), spellEffectSource), *origin, 3});
                }
            if (launch.succeeded && (cast.targetKind == MagicUseTargetKind::Door
                    || cast.targetKind == MagicUseTargetKind::Container))
            {
                const auto origin = combatPosition(owner);
                const auto position = cast.targetKind == MagicUseTargetKind::Door
                    ? mBinding.mDoors[size_t(std::ranges::find(mBinding.mDoors, cast.targetId,
                        &InventoryServiceBinding::OrdinaryDoorPlacement::mId) - mBinding.mDoors.begin())].mRef.mPos
                    : mBinding.mContainers[container(ContainerId::fromValue(cast.targetId))].mPlacement->mPos;
                const std::array<float, 3> endpoint{position.pos[0], position.pos[1], position.pos[2] + 64.f};
                const float reach = mRuntime.mStore.get<ESM::GameSetting>().find("fCombatDistance")->mValue.getFloat();
                if (origin && distanceSquared(*origin, endpoint) <= reach * reach)
                    applyObjectEffects(spellRecord.effects, ESM::RT_Touch, cast.targetId, endpoint, rng,
                        context.identity, uint64_t(cast.sourceKind), spellEffectSource, cast.commandId);
                combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
            }
            if (launch.succeeded && caster.getHealth().getCurrent() > 0)
            {
                const auto origin = combatPosition(owner);
                const bool objectTarget = cast.targetKind == MagicUseTargetKind::Door || cast.targetKind == MagicUseTargetKind::Container;
                const size_t victimIndex = cast.targetKind == MagicUseTargetKind::Self || objectTarget ? owner
                    : cast.targetKind == MagicUseTargetKind::Actor ? npcVictim(cast.targetId)
                    : actor(PlayerId::fromValue(cast.targetId).value());
                if (cast.targetKind == MagicUseTargetKind::Actor && !victimIndex)
                    throw std::invalid_argument("Spell target placement changed");
                auto endpoint = combatPosition(victimIndex);
                if (objectTarget)
                {
                    const auto position = cast.targetKind == MagicUseTargetKind::Door
                        ? mBinding.mDoors[size_t(std::ranges::find(mBinding.mDoors, cast.targetId,
                            &InventoryServiceBinding::OrdinaryDoorPlacement::mId) - mBinding.mDoors.begin())].mRef.mPos
                        : mBinding.mContainers[container(ContainerId::fromValue(cast.targetId))].mPlacement->mPos;
                    endpoint = {position.pos[0], position.pos[1], position.pos[2] + 64.f};
                }
                const float reach = mRuntime.mStore.get<ESM::GameSetting>().find("fCombatDistance")->mValue.getFloat();
                const bool touching = origin && endpoint && (objectTarget || victimIndex != owner)
                    && distanceSquared(*origin, *endpoint) <= reach * reach
                    && (cast.targetKind == MagicUseTargetKind::Door
                        ? sceneForIndex(owner).lineOfSightToDoor(*origin, *endpoint, cast.targetId)
                        : sceneForIndex(owner).lineOfSight(*origin, *endpoint));
                for (const int range : {ESM::RT_Self, ESM::RT_Touch})
                {
                    if (range == ESM::RT_Touch && !touching) continue;
                    const auto center = range == ESM::RT_Self ? origin : endpoint;
                    if (!center) continue;
                    if (std::ranges::any_of(spellRecord.effects.effects, [&](const auto& effect) {
                            return effect.mRange == range;
                        }))
                    {
                        if (magicImpactCues.size() < MaximumReplicatedMagicImpactCues)
                        {
                            magicImpactCues.push_back({uint8_t(context.identity.kind == 2 ? 2 : 1),
                                uint8_t(cast.sourceKind), context.identity.id,
                                std::max<uint64_t>(1, context.identity.life), std::max<uint64_t>(1, cast.commandId),
                                magicVisualRecord(uint64_t(cast.sourceKind), spellEffectSource),
                                *center, uint8_t(range)});
                            magicImpactCues.back().actorHit = range == ESM::RT_Self || !objectTarget;
                        }
                    }
                    for (size_t index = 0; index < combat->actors.size(); ++index)
                    {
                        if (index == owner || combat->actors[index][8][2] <= 0
                            || !sharesGameplayArea(combatCell(index), combatCell(owner))) continue;
                        const auto position = combatPosition(index);
                        if (!position) continue;
                        PreparedInstantEffects selected;
                        std::vector<uint64_t> ordinals;
                        for (size_t ordinal = 0; ordinal < spellRecord.effects.effects.size(); ++ordinal)
                        {
                            const auto& effect = spellRecord.effects.effects[ordinal];
                            if (effect.mRange != range) continue;
                            const bool direct = !objectTarget && range == ESM::RT_Touch && index == victimIndex;
                            if (direct || (effect.mArea > 0 && distanceSquared(*position, *center) <= std::pow(effect.mArea * 22.f, 2)))
                            { selected.effects.push_back(effect); ordinals.push_back(ordinal); }
                        }
                        if (!selected.effects.empty()) applyContactEffects(index, selected, range,
                            context.identity, cast.sourceKind, cast.sourceId, spellEffectSource, rng, ordinals, cast.commandId);
                    }
                }
                combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
            }
            if (launch.succeeded && combat->actors[owner][8][2] > 0
                && (cast.targetKind != MagicUseTargetKind::Self || true)
                && spellRecord.effects.hasRange(ESM::RT_Target))
            {
                const auto* player = owner < playersCount ? sharedPlayer(mBinding.mPlayers[owner]) : nullptr;
                if ((owner < playersCount && !player) || !life || projectiles.size() >= MaximumActorProjectiles)
                    throw std::invalid_argument("Native target spell launch became stale");
                std::array<float, 3> origin = *combatPosition(owner);
                if (player)
                {
                    const auto position = player->transform().position();
                    origin = {float(double(position.x()) / 1024), float(double(position.y()) / 1024),
                        float(double(position.z()) / 1024) + 64.f};
                }
                std::array<float, 3> destination{before.mPosition[0], before.mPosition[1],
                    before.mPosition[2] + 55.f};
                if (cast.targetKind == MagicUseTargetKind::Actor)
                {
                    const size_t victim = npcVictim(cast.targetId);
                    if (!victim || victimLife(victim).respawnTick)
                        throw std::invalid_argument("Native target NPC left before launch");
                    destination = *combatPosition(victim);
                }
                if (cast.targetKind == MagicUseTargetKind::Player)
                {
                    const auto* victim = sharedPlayer(PlayerId::fromValue(cast.targetId).value());
                    if (!victim || !sharesGameplayArea(victim->transform().cell(), combatCell(owner))
                        || combat->actors[actor(victim->playerId())][8][2] <= 0
                        || std::ranges::none_of(players.activeSessions(), [&](const auto& session) {
                            return session.playerId() == victim->playerId();
                        })) throw std::invalid_argument("Native target player left before launch");
                    const auto place = victim->transform().position();
                    destination = {float(double(place.x()) / 1024), float(double(place.y()) / 1024),
                        float(double(place.z()) / 1024) + 64.f};
                }
                if (cast.targetKind == MagicUseTargetKind::Door || cast.targetKind == MagicUseTargetKind::Container)
                {
                    const auto center = sceneForIndex(owner).objectCenter(cast.targetId);
                    if (!center) throw std::invalid_argument("Target object collision geometry missing");
                    destination = *center;
                }
                if (cast.targetKind == MagicUseTargetKind::Self)
                {
                    const auto orientation = player->transform().orientation();
                    const double turn = 2 * std::numbers::pi / 4294967296.0;
                    const double yaw = orientation.z().value() * turn, pitch = orientation.x().value() * turn;
                    destination = {origin[0] - float(std::sin(yaw) * std::cos(pitch)) * 1024.f,
                        origin[1] + float(std::cos(yaw) * std::cos(pitch)) * 1024.f,
                        origin[2] + float(std::sin(pitch)) * 1024.f};
                }
                std::array<float, 3> direction{destination[0] - origin[0],
                    destination[1] - origin[1], destination[2] - origin[2]};
                float distance = std::sqrt(direction[0]*direction[0]
                    + direction[1]*direction[1] + direction[2]*direction[2]);
                if (!std::isfinite(distance) || distance < 1e-3f)
                {
                    if (player)
                    {
                        const auto orientation = player->transform().orientation();
                        const double turn = 2 * std::numbers::pi / 4294967296.0;
                        const double yaw = orientation.z().value() * turn, pitch = orientation.x().value() * turn;
                        direction = {-float(std::sin(yaw) * std::cos(pitch)),
                            float(std::cos(yaw) * std::cos(pitch)), float(std::sin(pitch))};
                    }
                    else
                    {
                        const float yaw = victimScene(owner).mYaw;
                        direction = {std::sin(yaw), std::cos(yaw), 0.f};
                    }
                    distance = 1.f;
                }
                float speed = 0.f;
                size_t targetEffectCount = 0;
                for (const auto& effect : spellRecord.effects.effects)
                    if (effect.mRange == ESM::RT_Target)
                    {
                        speed += mRuntime.mStore.get<ESM::MagicEffect>().find(effect.mEffectID)->mData.mSpeed;
                        ++targetEffectCount;
                    }
                if (targetEffectCount) speed /= float(targetEffectCount);
                speed *= mRuntime.mStore.get<ESM::GameSetting>()
                    .find("fTargetSpellMaxSpeed")->mValue.getFloat() / 30.f;
                if (!std::isfinite(speed)) speed = 1.f;
                speed = std::clamp(speed, 1.f, 1000.f);
                if (tick.value() > UINT64_MAX - 90)
                    throw std::invalid_argument("Native target spell deadline invalid");
                for (float& axis : direction) axis *= speed / distance;
                projectiles.push_back(ActorCampaignProjectile{context.identity.id, cast.sourceId,
                    cast.targetId, cast.targetKind == MagicUseTargetKind::Self ? 0 : cast.targetKind == MagicUseTargetKind::Actor
                        ? victimLife(npcVictim(cast.targetId)).generation
                        : cast.targetKind == MagicUseTargetKind::Door
                            ? doorContactRevision(*mAreaDoors[size_t(std::ranges::find(mBinding.mDoors,
                                cast.targetId, &InventoryServiceBinding::OrdinaryDoorPlacement::mId)
                                - mBinding.mDoors.begin())].state)
                        : cast.targetKind == MagicUseTargetKind::Container
                            ? areaContainerLock(container(ContainerId::fromValue(cast.targetId))).revision
                        : combat->playerLives[actor(PlayerId::fromValue(cast.targetId).value())].generation, tick.value() + 90,
                    uint64_t(cast.sourceKind), spellCharge ? spellEffectSource : cast.sourceId,
                    origin, direction, uint64_t(cast.targetKind),
                    true ? cast.commandId : 0,
                    context.identity.kind, context.identity.life});
                projectiles.back().cell = combatCell(context.combatIndex);
            }
        }
        if (flyingCount && combat)
        {
            std::vector<ActorCampaignProjectile> remaining;
            remaining.reserve(projectiles.size());
            for (size_t flight = 0; flight < flyingCount; ++flight)
            {
                auto pending = projectiles[flight];
                const size_t eventCount = spellCasts.size();
                std::array<float, 3> endpoint;
                for (size_t i = 0; i < 3; ++i) endpoint[i] = pending.position[i] + pending.step[i];
                auto hit = (pending.cell ? collisionScene(*pending.cell) : *mBinding.mNavigatingActor).projectileContact(pending.position, endpoint,
                    pending.casterKind == 2 ? pending.caster : true
                        ? PlayerHullBase + actor(PlayerId::fromValue(pending.caster).value()) : 0);
                size_t hitIndex = hit && hit->actor ? npcVictim(hit->actor) : combat->actors.size();
                if (hit && hit->actor && !hitIndex) hitIndex = combat->actors.size();
                if (hit && hit->actor >= PlayerHullBase && hit->actor < PlayerHullBase + playersCount)
                    hitIndex = size_t(hit->actor - PlayerHullBase);
                if (!true)
                {
                    const float length2 = pending.step[0] * pending.step[0]
                        + pending.step[1] * pending.step[1] + pending.step[2] * pending.step[2];
                    float first = 1.f;
                    if (hit)
                    {
                        float projection = 0.f;
                        for (size_t axis = 0; axis < 3; ++axis)
                            projection += (hit->position[axis] - pending.position[axis]) * pending.step[axis];
                        first = std::clamp(projection / length2, 0.f, 1.f);
                    }
                    for (size_t index = 0; index < mBinding.mPlayers.size(); ++index)
                    {
                        const auto id = mBinding.mPlayers[index];
                        const auto* player = sharedPlayer(id);
                        if ((pending.casterKind != 2 && id.value() == pending.caster) || !player
                            || !sharesGameplayArea(player->transform().cell(), pending.cell.value_or(actorCell(before)))
                            || combat->actors[index][8][2] <= 0
                            || std::ranges::none_of(players.activeSessions(), [&](const auto& session) {
                                return session.playerId() == id;
                            })) continue;
                        const auto place = player->transform().position();
                        const std::array<float, 3> center{float(double(place.x()) / 1024),
                            float(double(place.y()) / 1024), float(double(place.z()) / 1024) + 64.f};
                        float offset = 0.f, origin2 = 0.f;
                        for (size_t axis = 0; axis < 3; ++axis)
                        {
                            const float delta = pending.position[axis] - center[axis];
                            offset += delta * pending.step[axis]; origin2 += delta * delta;
                        }
                        constexpr float radius = 32.f;
                        const float discriminant = offset * offset - length2 * (origin2 - radius * radius);
                        if (discriminant < 0.f) continue;
                        const float fraction = origin2 <= radius * radius ? 0.f
                            : (-offset - std::sqrt(discriminant)) / length2;
                        if (fraction < 0.f || fraction > first) continue;
                        first = fraction;
                        std::array<float, 3> point{};
                        for (size_t axis = 0; axis < 3; ++axis)
                            point[axis] = pending.position[axis] + fraction * pending.step[axis];
                        hit = ActorProjectileContact{id.value(), point};
                        hitIndex = index;
                    }
                }
                const bool timedOut = tick.value() >= pending.expiresTick;
                const auto casterIndex = pending.casterKind == 2 ? npcVictim(pending.caster) : actor(PlayerId::fromValue(pending.caster).value());
                const size_t targetIndex = pending.targetKind == uint64_t(MagicUseTargetKind::Actor)
                    ? npcVictim(pending.target) : 0;
                const bool objectFlight = pending.targetKind == 3 || pending.targetKind == 4;
                const bool validCast = life && (pending.casterKind != 2 || casterIndex) && combat->actors[casterIndex][8][2] > 0
                    && (pending.casterKind != 1
                        || pending.casterLife == combat->playerLives[casterIndex].generation)
                    && (pending.casterKind != 2 || (pending.casterLife == victimLife(casterIndex).generation && !victimLife(casterIndex).respawnTick))
                    && (true || pending.targetKind == uint64_t(MagicUseTargetKind::Player)
                        || (objectFlight) || (targetIndex && victimLife(targetIndex).generation == pending.generation
                            && !victimLife(targetIndex).respawnTick
                            && combat->actors[targetIndex][8][2] > 0));
                if (!hit && !timedOut && validCast)
                {
                    pending.position = endpoint;
                    if (pending.cell && pending.cell->asExterior())
                    {
                        const auto nextCell = CellId::exterior(pending.cell->asExterior()->worldspace(),
                            int32_t(std::floor(pending.position[0] / 8192.f)),
                            int32_t(std::floor(pending.position[1] / 8192.f)));
                        if (worldDomain(nextCell)) pending.cell = nextCell;
                    }
                    remaining.push_back(pending);
                }
                else
                {
                    const auto recipientCurrent = [&](size_t index) {
                        if (index >= combat->actors.size() || combat->actors[index][8][2] <= 0) return false;
                        const auto born = index < playersCount ? combat->playerLives[index].bornTick : victimLife(index).bornTick;
                        if (born > pending.expiresTick - 90) return false;
                        if (index < playersCount) return pending.targetKind != 1 || pending.target != mBinding.mPlayers[index].value()
                            || pending.generation == combat->playerLives[index].generation;
                        return !victimLife(index).respawnTick && (pending.targetKind != 2
                            || pending.target != victimScene(index).mActor || pending.generation == victimLife(index).generation);
                    };
                    const bool directHit = hit && validCast && recipientCurrent(hitIndex)
                        && (true || (!objectFlight
                            && (pending.targetKind == uint64_t(MagicUseTargetKind::Actor)
                                ? hitIndex == targetIndex && hit->actor == pending.target
                                : hitIndex < playersCount && mBinding.mPlayers[hitIndex].value() == pending.target)));
                    if (hit && validCast && (directHit || true))
                    {
                        const auto& known = actorSpells(mRuntime.ownerPtr(combatOwner(casterIndex)), &mRuntime.mStore).mList;
                        std::optional<PreparedInstantEffects> effects;
                        if (pending.sourceKind == uint64_t(MagicUseSourceKind::Spell))
                        {
                            const ESM::Spell* selected = nullptr;
                            for (const auto& id : known)
                                if (!id.empty() && spellRecordId(id) == pending.effectSource)
                                {
                                    if (selected) throw std::invalid_argument("Native projectile spell identity collision");
                                    selected = mRuntime.mStore.get<ESM::Spell>().search(id);
                                }
                            if (!selected) throw std::invalid_argument("Native projectile spell source missing");
                            const auto plan = prepareInstantSpell(*selected, mRuntime.mStore, true, true);
                            if (plan) effects = plan->effects;
                        }
                        else if (const auto* selected = enchantmentBySource(mRuntime.mStore, pending.effectSource);
                            selected && (selected->mData.mType == ESM::Enchantment::WhenUsed
                                || selected->mData.mType == ESM::Enchantment::CastOnce))
                            effects = prepareInstantEffects(selected->mEffects, mRuntime.mStore, true);
                        if (!effects || !effects->hasRange(ESM::RT_Target))
                            throw std::invalid_argument("Native projectile effect plan changed");
                        Misc::Rng::Generator rng{combat->rng};
                        applyObjectEffects(*effects, ESM::RT_Target, hit->object, hit->position, rng,
                            {pending.caster, pending.casterKind, pending.casterLife}, pending.sourceKind, pending.effectSource, pending.commandId, &pending);
                        std::vector<PreparedInstantEffects> selected(combat->actors.size());
                        std::vector<std::vector<uint64_t>> selectedOrdinals(combat->actors.size());
                        for (size_t ordinal = 0; ordinal < effects->effects.size(); ++ordinal)
                        {
                            const auto& effect = effects->effects[ordinal];
                            const auto select = [&](size_t index) {
                                selected[index].effects.push_back(effect);
                                selectedOrdinals[index].push_back(ordinal);
                            };
                            if (effect.mRange != ESM::RT_Target) continue;
                            if (directHit) select(hitIndex);
                            if (!effect.mArea) continue;
                            const float radius = float(effect.mArea) * 22.f;
                            const auto nearby = [&](const std::array<float, 3>& position) {
                                float distance2 = 0.f;
                                for (size_t axis = 0; axis < 3; ++axis)
                                    distance2 += (position[axis] - hit->position[axis])
                                        * (position[axis] - hit->position[axis]);
                                return distance2 <= radius * radius;
                            };
                            // Stock explosion excludes the caster and applies the direct hit once.
                            for (size_t index = 0; index < mBinding.mPlayers.size(); ++index)
                            {
                                const auto playerId = mBinding.mPlayers[index];
                                const auto* player = sharedPlayer(playerId);
                                if ((pending.casterKind != 2 && playerId.value() == pending.caster) || (directHit && index == hitIndex) || !player
                                    || !sharesGameplayArea(player->transform().cell(), pending.cell.value_or(actorCell(before)))
                                    || !recipientCurrent(index)
                                    || std::ranges::none_of(players.activeSessions(), [&](const auto& session) {
                                        return session.playerId() == playerId;
                                    })) continue;
                                const auto position = player->transform().position();
                                if (nearby({float(double(position.x()) / 1024),
                                        float(double(position.y()) / 1024), float(double(position.z()) / 1024) + 64.f}))
                                    select(index);
                            }
                            for (size_t index = playersCount; index < combat->actors.size(); ++index)
                            {
                                if ((pending.casterKind == 2 && pending.caster == (index == playersCount
                                        ? before.mActor : combat->npcPlacements.at(index - playersCount)))
                                    || (directHit && hitIndex == index)
                                    || !recipientCurrent(index) || (pending.cell && !sharesGameplayArea(combatCell(index), *pending.cell))) continue;
                                const auto vPos = victimScene(index).mPosition;
                                if (nearby({vPos[0], vPos[1], vPos[2] + 55.f})) select(index);
                            }
                        }
                        const auto applySelected = [&](size_t index) {
                            if (selected[index].effects.empty()) return;
                            applyContactEffects(index, selected[index], ESM::RT_Target,
                                {pending.caster, pending.casterKind, pending.casterLife}, MagicUseSourceKind(pending.sourceKind),
                                pending.source, pending.effectSource, rng, selectedOrdinals[index], pending.commandId);
                        };
                        for (size_t index = playersCount; index < selected.size(); ++index) applySelected(index);
                        for (size_t index = 0; index < playersCount; ++index) applySelected(index);
                        combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                    }
                    if (hit && validCast && magicImpactCues.size() < MaximumReplicatedMagicImpactCues)
                    {
                        magicImpactCues.push_back({uint8_t(pending.casterKind == 2 ? 2 : 1), uint8_t(pending.sourceKind),
                            pending.caster, std::max<uint64_t>(1, pending.casterLife),
                            std::max<uint64_t>(1, pending.commandId),
                            magicVisualRecord(pending.sourceKind, pending.effectSource), hit->position});
                        magicImpactCues.back().actorHit = directHit;
                    }
                    if (spellCasts.size() == eventCount)
                        spellCasts.push_back(MagicUseCombatEvent{wireCaster({pending.caster, pending.casterKind, pending.casterLife}),
                            MagicUseSourceKind(pending.sourceKind), pending.source,
                            MagicUseTargetKind(pending.targetKind), pending.target,
                            CombatRevision::fromValue(tick.value()).value(),
                            CombatRevision::fromValue(tick.value()).value(), false,
                            0.f, 0.f, 0.f, 0.f, 0.f, 0.f, false, std::max(uint64_t(1), pending.casterLife)});
                }
            }
            remaining.insert(remaining.end(), projectiles.begin() + flyingCount, projectiles.end());
            projectiles = std::move(remaining);
        }
        const auto selectedNpcWeapon = [&]() -> const ESM::Weapon* {
            const auto held = weaponCondition(mCombatNpcOwner);
            if (!held) return nullptr;
            const auto values = candidateEquipmentValues(mCombatNpcOwner);
            const auto item = std::ranges::find(values.mObjects, held->mItem,
                [](const auto& object) { return object.mRef.mRefNum; });
            if (item == values.mObjects.end()) throw std::invalid_argument("Native NPC weapon source missing");
            return mRuntime.mStore.get<ESM::Weapon>().find(item->mRef.mRefID);
        };
        const auto launchActorProjectile = [&](size_t index, const ActorSceneSnapshot& frame,
            size_t victimIndex, const ESM::Weapon* weapon, const PlainEquipmentValues& values,
            const auto& held, float strength, uint64_t action) {
                if (combat->arrows.size() >= MaximumActorProjectiles) throw std::invalid_argument("NPC projectile capacity exceeded");
                const auto* ammo = equippedAmmunition(values, mRuntime.mStore, *weapon,
                    mBinding);
                const auto destination = combatPosition(victimIndex);
                if (!ammo || !held || !destination || combat->actors[index][8][2] <= 0)
                    throw std::invalid_argument("NPC projectile source or target changed before release");
                const osg::Vec3f origin(frame.mPosition[0], frame.mPosition[1], frame.mPosition[2] + 110.f);
                const float speed = MWMechanics::projectileLaunchSpeed(mRuntime.mStore,
                    weapon->mData.mType == ESM::Weapon::MarksmanThrown, strength);
                if (!std::isfinite(speed) || speed <= 0 || speed > 50000)
                    throw std::invalid_argument("NPC projectile launch speed invalid");
                std::array<float, 3> targetVel{};
                if (victimIndex < playersCount)
                    if (const auto* targetPlayer = sharedPlayer(mBinding.mPlayers[victimIndex]))
                    {
                        const auto v = targetPlayer->linearVelocity();
                        targetVel = { float(double(v.x()) / 1024), float(double(v.y()) / 1024), float(double(v.z()) / 1024) };
                    }
                const auto led = MWMechanics::aimDirToMovingTarget(
                    { (*destination)[0] - origin.x(), (*destination)[1] - origin.y(), (*destination)[2] - origin.z() },
                    targetVel, speed);
                osg::Vec3f direction(led[0], led[1], led[2]);
                if (direction.normalize() == 0) throw std::invalid_argument("NPC projectile direction invalid");
                auto& arrow = combat->arrows.emplace_back();
                arrow.cell = combatCell(index);
                arrow.caster = frame.mActor; arrow.casterKind = 2; arrow.casterLife = victimLife(index).generation;
                arrow.command = action; arrow.source = wireId(held->mItem).value();
                arrow.ammunition = wireId(ammo->mRef.mRefNum).value();
                arrow.targetKind = victimIndex < playersCount ? 1 : 2;
                arrow.target = victimIndex < playersCount ? mBinding.mPlayers[victimIndex].value() : combat->npcPlacements.at(victimIndex - playersCount);
                arrow.targetLife = victimIndex < playersCount ? combat->playerLives[victimIndex].generation : victimLife(victimIndex).generation;
                arrow.releaseTick = tick.value(); arrow.strength = strength;
                arrow.weapon = std::string(weapon->mId.getRefIdString());
                arrow.ammoRecord = std::string(ammo->mRef.mRefID.getRefIdString());
                arrow.position = {origin.x(), origin.y(), origin.z()};
                arrow.direction = {direction.x(), direction.y(), direction.z()};
                for (size_t axis = 0; axis < 3; ++axis) arrow.velocity[axis] = arrow.direction[axis] * speed;
                arrow.condition = (MWMechanics::getWeaponType(weapon->mData.mType)->mFlags & ESM::WeaponType::HasHealth)
                    && weapon->mData.mHealth ? std::clamp(float(held->mCondition) / weapon->mData.mHealth, 0.f, 1.f) : 1.f;
                charges.push_back({combatOwner(index), ammo->mRef.mRefNum, ammo->mRef.mEnchantmentCharge, 0, true});
                auto attacker = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
                const float capacity = attacker.getAttribute(ESM::Attribute::Strength).getModified()
                    * mRuntime.mStore.get<ESM::GameSetting>().find("fEncumbranceStrMult")->mValue.getFloat();
                const float weight = std::max(0.f, mRuntime.storage(combatOwner(index)).getWeight());
                MWMechanics::applyFatigueLoss(attacker, mRuntime.mStore, weapon->mData.mWeight, arrow.strength,
                    weight == 0 ? 0.f : capacity == 0 ? 1.f + 1e-6f : weight / capacity);
                saveCombatStats(combat->actors[index], attacker, timedEffects, index);
        };
        const bool npcRanged = target && rangedWeapon(selectedNpcWeapon(), true);
        if (mBinding.mWeaponMelee && target && active)
        {
            const auto index = actor(PlayerId::fromValue(target).value());
            const auto* victim = sharedPlayer(mBinding.mPlayers[index]);
            const auto visible = [&] {
                if (!victim) return false;
                const auto position = victim->transform().position();
                return mBinding.mNavigatingActor->lineOfSight(
                    {after.mPosition[0], after.mPosition[1], after.mPosition[2] + 110.f},
                    {float(double(position.x()) / 1024), float(double(position.y()) / 1024),
                        float(double(position.z()) / 1024) + 110.f}) && npcDetects(index, playersCount, after);
            };
            if (combat->actors[playersCount][8][2] <= 0 || combat->knockedDown[playersCount] || hasParalysis(timedEffects, playersCount) || combat->hitRecoveryTicks[playersCount]
                || combat->actors[index][8][2] <= 0 || !victim || !sharesGameplayArea(victim->transform().cell(), actorCell(after))
                || !visible()
                // A retained target blocks the next AI selection. Give up a
                // fully wound, unreleased swing when that target leaves reach;
                // released swings keep their target and resolve at the hit key.
                || (!npcRanged && !melee->snapshot().mReleased && melee->phaseCompletion() == 1.f
                    && meleeContact(players, after, target, meleeReach()) != target)
                || std::ranges::none_of(players.activeSessions(), [&](const auto& session) {
                    return session.playerId() == mBinding.mPlayers[index];
                }))
            { melee = mIdleMelee; target = 0; contact = false; }
        }
        if (step && target && !respawn)
            if (const auto* victim = sharedPlayer(*PlayerId::fromValue(target)))
            {
                const auto position = victim->transform().position();
                const float dx = float(double(position.x()) / 1024) - after.mPosition[0];
                const float dy = float(double(position.y()) / 1024) - after.mPosition[1];
                if (dx != 0 || dy != 0)
                {
                    mBinding.mNavigatingActor->setFacing(*step, std::atan2(dx, dy));
                    after = step->snapshot();
                }
            }
        if (step && !respawn && !automaticCast && melee && (!mBinding.mWeaponMelee || target)
            && (!combat || (combat->actors[playersCount][8][2] > 0
                && ((!combat->knockedDown[playersCount] && !hasParalysis(timedEffects, playersCount))))))
        {
            if (!melee->snapshot().mReleased && melee->phaseCompletion() == 1.f)
            {
                const auto selected = npcRanged ? target
                    : meleeContact(players, after, mBinding.mWeaponMelee ? target : 0, meleeReach());
                if (selected)
                {
                    float strength = melee->windUp();
                    if (strength == -1.f)
                    {
                        if (!combat) throw std::invalid_argument("Fixed-strength NPC clips require durable combat RNG");
                        Misc::Rng::Generator rng;
                        Misc::Rng::deserialize(std::to_string(combat->rng), rng);
                        strength = MWMechanics::resolveAttackStrength(strength, rng);
                        combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                    }
                    if (melee->release(strength))
                    {
                        target = selected;
                        breakInvisibility(playersCount);
                    }
                }
            }
            const auto hit = (npcRanged && !melee->snapshot().mHit && combat->arrows.size() >= MaximumActorProjectiles)
                ? std::optional<ESM::Weapon::AttackType>{} : melee->advance(seconds);
            if (hit && target && !npcRanged)
                contact = meleeContact(players, after, target, meleeReach()) == target;
            if (hit && combat && npcRanged)
                launchActorProjectile(playersCount, after, actor(PlayerId::fromValue(target).value()), selectedNpcWeapon(),
                    candidateEquipmentValues(mCombatNpcOwner), weaponCondition(mCombatNpcOwner), melee->snapshot().mStrength, combat->npcAction);
            if (hit && combat && !npcRanged)
            {
                bool hitSuccess = false;
                bool hitBlocked = false;
                float hitDamage = 0;
                MeleeDamageStat hitStat = MeleeDamageStat::Health;
                bool targetDied = false;
                auto attacker = loadCombatStats(mRuntime.mStore, combat->actors[playersCount], timedEffects, playersCount, combatPlayers);
                addTimedResistance(attacker, timedEffects, playersCount);
                const auto held = weaponCondition(mCombatNpcOwner);
                const auto values = candidateEquipmentValues(mCombatNpcOwner);
                const ESM::Weapon* weapon = nullptr;
                if (held)
                {
                    const auto item = std::ranges::find(values.mObjects, held->mItem,
                        [](const auto& object) { return object.mRef.mRefNum; });
                    if (item == values.mObjects.end()) throw std::invalid_argument("Native melee weapon identity missing");
                    weapon = mRuntime.mStore.get<ESM::Weapon>().find(item->mRef.mRefID);
                }
                const float strength = melee->snapshot().mStrength;
                MWMechanics::applyFatigueLoss(attacker, mRuntime.mStore,
                    weapon ? weapon->mData.mWeight : 0.f, strength, effectiveEncumbrance(playersCount, attacker));
                if (contact)
                {
                    const size_t victimIndex = actor(PlayerId::fromValue(target).value());
                    auto victim = loadCombatStats(mRuntime.mStore, combat->actors[victimIndex],
                        timedEffects, victimIndex, combatPlayers, combat->players[victimIndex].werewolf);
                        victim.setKnockedDown(combat->knockedDown[victimIndex]);
                    addTimedResistance(victim, timedEffects, victimIndex);
                    const auto skill = weapon ? MWMechanics::getWeaponType(weapon->mData.mType)->mSkill
                        : ESM::Skill::HandToHand;
                    const auto ptr = mRuntime.ownerPtr(mCombatNpcOwner);
                    const auto* creature = ptr.getType() == ESM::Creature::sRecordId ? ptr.get<ESM::Creature>()->mBase : nullptr;
                    const bool creatureAttack = creature && !(creature->mFlags & ESM::Creature::Bipedal);
                    const int skillValue = creature ? creature->mData.mCombat : int(attacker.getSkill(skill).getModified());
                    const bool paralyzed = victim.getMagicEffects()
                        .getOrDefault(ESM::MagicEffect::Paralyze).getMagnitude() > 0;
                    const float chance = MWMechanics::getHitChance(mRuntime.mStore, attacker, victim,
                        skillValue, false, paralyzed);
                    Misc::Rng::Generator rng;
                    Misc::Rng::deserialize(std::to_string(combat->rng), rng);
                    const bool success = Misc::Rng::roll0to99(rng) < chance;
                    hitSuccess = success;
                    combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                    float damage = 0;
                    bool blocked = false;
                    const bool healthUnarmed = true
                        && (victim.getKnockedDown() || paralyzed);
                    const auto damagedStat = weapon || healthUnarmed || creatureAttack ? MeleeDamageStat::Health : MeleeDamageStat::Fatigue;
                    if (success && weapon)
                    {
                        const auto& range = *hit == ESM::Weapon::AT_Chop ? weapon->mData.mChop
                            : *hit == ESM::Weapon::AT_Slash ? weapon->mData.mSlash : weapon->mData.mThrust;
                        damage = range[0] + (range[1] - range[0]) * strength;
                        TES3MP::OpenMwMeleeSettings settings;
                        const auto& gmst = mRuntime.mStore.get<ESM::GameSetting>();
                        settings.damageStrengthBase = gmst.find("fDamageStrengthBase")->mValue.getFloat();
                        settings.damageStrengthMultiplier = gmst.find("fDamageStrengthMult")->mValue.getFloat();
                        damage = TES3MP::openMwAdjustedWeaponDamage(settings,
                            attacker.getAttribute(ESM::Attribute::Strength).getModified(),
                            weapon->mData.mHealth ? float(held->mCondition) / weapon->mData.mHealth : 1.f,
                            weapon->mData.mHealth != 0, damage);
                    }
                    else if (success && creatureAttack)
                        damage = MWMechanics::creatureAttackDamage(*creature, *hit, strength);
                    else if (success)
                    {
                        damage = healthUnarmed
                            ? MWMechanics::getUnarmedHealthDamage(mRuntime.mStore, attacker,
                                attacker.getSkill(ESM::Skill::HandToHand).getModified(), strength)
                            : MWMechanics::getUnarmedFatigueDamage(mRuntime.mStore, attacker,
                                attacker.getSkill(ESM::Skill::HandToHand).getModified(), strength);
                    }
                    const float weaponDamage = damage;
                    if (success && weapon && victim.isWerewolf() && (weapon->mData.mFlags & ESM::Weapon::Silver))
                        if (const auto* silverMult = gmst.search("fWereWolfSilverWeaponDamageMult"))
                            damage *= silverMult->mValue.getFloat();
                    if (success && (!std::isfinite(damage) || damage < 0 || damage > 1'000'000))
                        throw std::invalid_argument("Native NPC melee damage invalid");
                    if (success)
                        damage = MWMechanics::applyKnockoutDamageMultiplier(mRuntime.mStore, victim, damage);
                    if (success && (!std::isfinite(damage) || damage < 0 || damage > 1'000'000))
                        throw std::invalid_argument("Native NPC knockout damage invalid");
                    if (success)
                    {
                        if (weapon) applyStrike(magicCaster(playersCount), *held, *weapon, attacker, victim, victimIndex, rng);
                        retaliate(attacker, victim, playersCount, victimIndex, rng);
                        diseaseContact(victimIndex, victim, rng);
                    }
                    if (success && damage > 0)
                    {
                        const auto* player = sharedPlayer(mBinding.mPlayers[victimIndex]);
                        const auto position = player->transform().position();
                        const std::array<float, 3> defenderPosition{float(double(position.x()) / 1024),
                            float(double(position.y()) / 1024), float(double(position.z()) / 1024)};
                        const float defenderYaw = -float(double(std::bit_cast<int32_t>(player->transform().orientation().z().value()))
                            * (2.0 * std::numbers::pi_v<double> / 4294967296.0));
                        blocked = defendHit(victimIndex, victim, attacker, weapon, strength,
                            weapon ? weapon->mData.mWeight : 0.f, attacker.getSkill(skill).getModified(),
                            after.mPosition, defenderPosition, defenderYaw,
                            double(player->linearVelocity().x()) * std::sin(defenderYaw)
                                + double(player->linearVelocity().y()) * std::cos(defenderYaw) > 0,
                            damage, rng, false, damagedStat, !weapon && creature != nullptr);
                        const auto applied = MWMechanics::applyHitDamage(victim,
                            {{damagedStat == MeleeDamageStat::Health ? "health" : "fatigue", damage}},
                            MWWorld::TimeStamp{});
                        if (victim.getHealth().getCurrent() > 0)
                            startHitRecovery(victimIndex, victim, applied, damage, blocked, rng);
                        else combat->hitRecoveryTicks[victimIndex] = 0;
                    }
                    if (weapon && weapon->mData.mHealth)
                    {
                        const float multiplier = mRuntime.mStore.get<ESM::GameSetting>()
                            .find("fWeaponDamageMult")->mValue.getFloat();
                        const auto prior = std::ranges::find_if(wear, [&](const auto& entry) {
                            return entry.owner == mCombatNpcOwner && entry.slot == MWWorld::InventoryStore::Slot_CarriedRight;
                        });
                        const int condition = MWMechanics::weaponConditionAfterHit(
                            prior == wear.end() ? held->mCondition : prior->condition, weaponDamage, success, multiplier);
                        if (prior == wear.end()) wear.push_back({mCombatNpcOwner, *held, condition});
                        else prior->condition = condition;
                    }
                    if (success && weapon && !true)
                        applyStrike(magicCaster(playersCount), *held, *weapon, attacker, victim, victimIndex, rng);
                    saveCombatStats(combat->actors[victimIndex], victim, timedEffects, victimIndex);
                    if (true)
                        combat->knockedDown[victimIndex] = victim.getHealth().getCurrent() > 0
                            && (fatigueKnockout(victim, true)
                                || (combat->knockedDown[victimIndex]));
                    hitDamage = damage;
                    hitStat = damagedStat;
                    hitBlocked = blocked;
                    targetDied = victim.getHealth().getCurrent() <= 0;
                    if (targetDied) recordActorDeath(victimIndex, candidateCasterIdentity(playersCount));
                }
                saveCombatStats(combat->actors[playersCount], attacker, timedEffects, playersCount);
                if (true)
                    combat->knockedDown[playersCount] = attacker.getHealth().getCurrent() > 0
                        && (fatigueKnockout(attacker, true)
                            || (combat->knockedDown[playersCount]));
                if (target)
                    actorHits.push_back(ActorMeleeCombatEvent{ActorId::fromValue(before.mActor).value(),
                        PlayerId::fromValue(target).value(),
                        CombatRevision::fromValue(tick.value()).value(),
                        CombatRevision::fromValue(tick.value()).value(),
                        hitDamage, hitStat, contact && hitSuccess, hitBlocked, targetDied});
            }
        }
        const auto waterBreathingIndex
            = uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::WaterBreathing));
        if (combat) for (const auto& [index, frame] : controlledPlayers)
        {
            if (!frame.mDrowning || combat->actors[index][8][2] <= 0.f
                || std::ranges::any_of(timedEffects, [&](const auto& effect) {
                    return effect.actor == index && effect.effectIndex == waterBreathingIndex && effect.magnitude > 0.f;
                })) continue;
            auto stats = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
            auto health = stats.getHealth();
            health.setCurrent(health.getCurrent() - mRuntime.mStore.get<ESM::GameSetting>()
                .find("fSuffocationDamage")->mValue.getFloat() * seconds);
            stats.setHealth(health);
            saveCombatStats(combat->actors[index], stats, timedEffects, index);
            if (health.getCurrent() <= 0.f) recordActorDeath(index, {}, true);
        }
        if (combat && step && step->snapshot().mDrowning && combat->actors[playersCount][8][2] > 0
            && std::ranges::none_of(timedEffects, [waterBreathingIndex, playersCount](const auto& effect) {
                return effect.actor == playersCount && effect.effectIndex == waterBreathingIndex && effect.magnitude > 0;
            }))
        {
            auto victim = loadCombatStats(mRuntime.mStore, combat->actors[playersCount], timedEffects, playersCount, combatPlayers);
            auto health = victim.getHealth();
            health.setCurrent(health.getCurrent() - mRuntime.mStore.get<ESM::GameSetting>()
                .find("fSuffocationDamage")->mValue.getFloat() * seconds);
            victim.setHealth(health);
            saveCombatStats(combat->actors[playersCount], victim, timedEffects, playersCount);
            if (victim.getHealth().getCurrent() <= 0)
                recordEffectDeath({before.mActor, 2, life->generation});
        }
        if (combat)
            for (size_t owner = 0; owner < playersCount; ++owner)
                if (combat->playerCasts[owner] && (combat->actors[owner][8][2] <= 0 || combat->knockedDown[owner]
                    || hasParalysis(timedEffects, owner) || combat->hitRecoveryTicks[owner]
                    || (combat->playerCasts[owner]->targetKind == 2
                        && combat->playerCasts[owner]->phase < ActorCampaignCast::Released
                        && (!npcVictim(combat->playerCasts[owner]->target)
                            || combat->playerCasts[owner]->targetLife
                                != victimLife(npcVictim(combat->playerCasts[owner]->target)).generation
                            || victimLife(npcVictim(combat->playerCasts[owner]->target)).respawnTick))))
                    combat->playerCasts[owner].reset();
        if (casting && (!combat || !life || life->generation != casting->life
            || combat->actors[playersCount][8][2] <= 0 || combat->knockedDown[playersCount] || hasParalysis(timedEffects, playersCount) || combat->hitRecoveryTicks[playersCount])) casting.reset();
        if (combat && life)
            std::erase_if(projectiles, [&](const auto& pending) {
                if (pending.casterKind != 2) return false;
                const auto index = npcVictim(pending.caster);
                if (index && pending.casterLife == victimLife(index).generation && !victimLife(index).respawnTick
                    && combat->actors[index][8][2] > 0) return false;
                spellCasts.push_back(MagicUseCombatEvent{wireCaster({pending.caster, pending.casterKind, pending.casterLife}),
                    MagicUseSourceKind(pending.sourceKind), pending.source, MagicUseTargetKind(pending.targetKind), pending.target,
                    CombatRevision::fromValue(tick.value()).value(), CombatRevision::fromValue(tick.value()).value(),
                    false, 0, 0, 0, 0, 0, 0, false, pending.casterLife});
                return true;
            });
        if (combat)
            for (size_t index = 0; index < combat->actors.size(); ++index)
                if (combat->actors[index][8][2] <= 0) combat->hitRecoveryTicks[index] = 0;
        std::array<float,3> velocity;
        for (size_t i=0; i<3; ++i)
        {
            velocity[i] = respawn && respawn->owner() == mCombatNpcOwner
                ? 0 : (after.mPosition[i]-before.mPosition[i])*30;
            // WaterWalking may lift an actor onto the water plane in one frame.
            // Keep its committed position exact while bounding presentation speed.
            velocity[i] = std::clamp(velocity[i], -4096.f, 4096.f);
        }
        if (!true)
            for (auto& effect : timedEffects) if (effect.sourceKind != 3)
            {
                if (effect.argument) throw std::invalid_argument("Timed stat arguments require cast lifecycle campaign");
                effect.ordinal = 0;
            }
        if (mBinding.mWeaponMelee && combat)
            for (size_t index = 0; index < combat->actors.size(); ++index)
            {
                const size_t owner = combatOwner(index);
                if (std::ranges::none_of(wear, [owner](const auto& change) {
                        return change.owner == owner && change.condition == 0;
                    })) continue;
                auto values = candidateEquipmentValues(owner);
                for (const auto& change : wear)
                    if (change.owner == owner && change.condition == 0) values.mSlots[change.slot] = {};
                const auto previous = timedEffects;
                Misc::Rng::Generator rng{combat->rng};
                if (reconcileConstants(values, index, candidateCasterIdentity(index), tick.value(), mRuntime.mStore,
                        true, timedEffects, &rng, true,
                        true, true,
                        true, actorKinds[index].first, actorKinds[index].second,
                        levitationEnabled, true,
                        true, true, true, passiveResistance))
                    updateResources(index, previous, timedEffects, true);
                combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
            }
        if (combat)
            for (size_t index = 0; index < combat->actors.size(); ++index)
            {
                if (combat->knockedDown[index]
                    && (!mCombat->knockedDown[index] || combat->hitKnockdown[index] != mCombat->hitKnockdown[index]))
                    combat->bodyAction[index] = tick.value();
                if (combat->actors[index][8][2] <= 0) combat->knockedDown[index] = false;
                if (!combat->knockedDown[index])
                { combat->knockoutFrame[index] = 0; combat->hitKnockdown[index] = false; }
                else combat->hitRecoveryTicks[index] = 0;
            }
        if (hasPlayerMelee && combat)
            for (size_t i = 0; i < combat->swings.size(); ++i)
            {
                auto& swing = combat->swings[i];
                if (!swing || !swing->pending()) continue;
                if (combat->actors[i][8][2] <= 0 || combat->knockedDown[i] || hasParalysis(timedEffects, i) || combat->hitRecoveryTicks[i])
                    swing->interruption = PlayerSwing::Incapacitated;
                else if (!swing->state.mHit && swing->target)
                {
                    if (swing->targetKind == 1)
                    {
                        const auto pid = PlayerId::fromValue(swing->target);
                        const auto found = pid ? std::ranges::find(mBinding.mPlayers, *pid) : mBinding.mPlayers.end();
                        const size_t victim = found == mBinding.mPlayers.end() ? SIZE_MAX : size_t(found - mBinding.mPlayers.begin());
                        if (victim >= playersCount || combat->actors[victim][8][2] <= 0
                            || swing->targetLife != combat->playerLives[victim].generation)
                            swing->interruption = PlayerSwing::TargetLost;
                    }
                    else
                    {
                        const auto victim = size_t(std::ranges::find(combat->npcPlacements, swing->target)
                                - combat->npcPlacements.begin()) + playersCount;
                        if (victim >= combat->actors.size() || combat->actors[victim][8][2] <= 0
                            || swing->targetLife != (victim == playersCount ? life->generation
                                : neighborLives[victim - (playersCount + 1)].generation))
                            swing->interruption = PlayerSwing::TargetLost;
                    }
                }
            }
        if (std::ranges::any_of(wear, [&](const auto& change) {
                return change.owner < playersCount && changingWerewolfEquipment[change.owner];
        }) || std::ranges::any_of(charges, [&](const auto& change) {
            return change.owner < playersCount && changingWerewolfEquipment[change.owner];
        })) throw std::invalid_argument("Werewolf equipment changed during a concurrent item effect");
        std::vector<uint64_t> neighborTargets(true
            ? mBinding.mNavigatingActor->neighborSnapshots().size() : 0);
        std::vector<uint64_t> neighborTargetKinds(neighborTargets.size(), 1), neighborTargetLives(neighborTargets.size(), 1);
        const auto targetIndex = [&](uint64_t id) -> size_t {
            if (const auto player = PlayerId::fromValue(id))
                if (const auto found = findPlayerIndex(*player)) return *found;
            const auto found = std::ranges::find(combat->npcPlacements, id);
            return found == combat->npcPlacements.end() ? SIZE_MAX : size_t(found - combat->npcPlacements.begin()) + playersCount;
        };
        const auto targetLife = [&](size_t index) {
            return index < playersCount ? combat->playerLives[index].generation : index == playersCount ? life->generation : neighborLives.at(index - (playersCount + 1)).generation;
        };
        auto pendingNeighbors = step ? step->neighborSnapshots() : std::vector<ActorSceneSnapshot>{};
        const auto committedNeighbors = mBinding.mNavigatingActor->neighborSnapshots();
        const auto actorFrame = [&](size_t index) {
            return index == playersCount ? (step ? step->snapshot() : before)
                : index - (playersCount + 1) < pendingNeighbors.size() ? pendingNeighbors[index - (playersCount + 1)] : committedNeighbors.at(index - (playersCount + 1));
        };
        std::vector<bool> neighborFleeing(neighborTargets.size());
        std::vector<bool> neighborFollowing(neighborTargets.size());
        if (combat && anyNpcAreaActive && !dueNeighborRespawn)
        {
            const auto neighbors = mBinding.mNavigatingActor->neighborSnapshots();
            if (neighbors.size() != combat->actors.size() - (playersCount + 1))
                throw std::logic_error("Bound neighboring NPC body set absent");
            std::vector<uint8_t> neighborActive(neighbors.size());
            std::vector<ActorMovement> movements(neighbors.size());
            std::vector<std::optional<std::array<float, 3>>> destinations(neighbors.size());
            std::vector<std::optional<std::array<float, 3>>> fleeEnemies(neighbors.size());
            bool movingNeighbor = false;
            std::vector<std::tuple<uint64_t, std::array<float, 3>, float>> crowdPeers;
            crowdPeers.reserve(neighbors.size() + 1);
            if (active && combat->actors[playersCount][8][2] > 0 && (!life || !life->respawnTick))
                crowdPeers.emplace_back(before.mActor, before.mPosition, 24.f);
            for (size_t k = 0; k < neighbors.size(); ++k)
                if (npcAreaActive(k + playersCount + 1) && combat->actors[k + playersCount + 1][8][2] > 0
                    && !neighborLives[k].respawnTick)
                    crowdPeers.emplace_back(neighbors[k].mActor, neighbors[k].mPosition, 24.f);
            for (size_t i = 0; i < neighbors.size(); ++i)
            {
                const auto& neighbor = neighbors[i];
                const size_t index = i + playersCount + 1;
                neighborActive[i] = npcAreaActive(index);
                if (!neighborActive[i]) continue;
                movingNeighbor = movingNeighbor || true;
                auto& ai = combat->actorAi[i + 1];
                ai.idleAnim = 0;
                const AiActorContext source{index, neighbor,
                    true ? neighborLives[i].generation : 1};
                const auto actorRefId = mRuntime.ownerPtr(combatOwner(index)).getCellRef().getRefId();
                const auto disposition = committedDisposition(mRuntime.mStore, actorRefId, timedEffects, index, &ai);
                bool wantsRun = false;
                bool pursuingCriminal = false;
                std::optional<float> ambientFaceYaw;
                if (disposition.commanded)
                {
                    if (const auto follow = commandedDestination(index, neighbor,
                            neighborLives[i].respawnTick ? 0 : neighborLives[i].generation))
                    {
                        destinations[i] = *follow;
                        neighborFollowing[i] = true;
                        movingNeighbor = true;
                    }
                }
                const auto owned = std::ranges::find(mBinding.mDynamicActors.ownership.entries,
                    neighbor.mActor, &DynamicActorOwnership::Entry::actor);
                const bool summon = owned != mBinding.mDynamicActors.ownership.entries.end();
                const bool sourceActive = summon && std::ranges::any_of(timedEffects, [&](const auto& effect) {
                    return effect.actor < combat->actors.size()
                        && effect.effectIndex == owned->source.effect
                        && effect.source == owned->source.source && effect.sourceKind == owned->source.sourceKind
                        && effect.startTick == owned->source.startTick && effect.ordinal == owned->source.ordinal
                        && (effect.actor < playersCount ? ActorCasterIdentity{mBinding.mPlayers[effect.actor].value(), 1, combat->playerLives[effect.actor].generation}
                            : ActorCasterIdentity{combat->npcPlacements[effect.actor - playersCount], 2, targetLife(effect.actor)})
                                == owned->source.owner;
                });
                if (sourceActive && combat->actors[index][8][2] > 0)
                {
                    const auto owner = owned->source.owner;
                    const size_t leader = targetIndex(owner.id);
                    if (leader != SIZE_MAX && targetLife(leader) == owner.life && combat->actors[leader][8][2] > 0)
                    {
                        auto& body = *std::ranges::find(dynamicActors.bodies, neighbor.mActor,
                            [](const auto& body) { return body.collision.actor; });
                        uint64_t enemy = 0;
                        const size_t retainedEnemy = targetIndex(body.enemy.id);
                        if (retainedEnemy != SIZE_MAX && targetLife(retainedEnemy) == body.enemy.life
                            && combat->actors[retainedEnemy][8][2] > 0) enemy = body.enemy.id;
                        else body.enemy = {};

                        if (leader < playersCount)
                        {
                            const auto& swing = combat->swings[leader];
                            if (!enemy && swing && swing->targetLife
                                && targetIndex(swing->target) != SIZE_MAX
                                && targetLife(targetIndex(swing->target)) == swing->targetLife) enemy = swing->target;
                            if (!enemy && target == owner.id && combat->actors[playersCount][8][2] > 0) enemy = before.mActor;
                            for (size_t other = 0; !enemy && other < combat->neighborAttacks.size(); ++other)
                                if (neighborTargets[other] == owner.id && other != i && combat->actors[other + playersCount + 1][8][2] > 0)
                                    enemy = combat->npcPlacements[other + 1];
                        }
                        else if (!enemy) enemy = leader == playersCount ? target : combat->neighborAttacks[leader - (playersCount + 1)].target;
                        const size_t victim = targetIndex(enemy);
                        if (victim != SIZE_MAX && victim != leader && victim != index && combat->actors[victim][8][2] > 0)
                        {
                            std::array<float, 3> endpoint{};
                            bool available = victim >= playersCount;
                            if (victim >= playersCount) endpoint = actorFrame(victim).mPosition;
                            else if (const auto* player = sharedPlayer(mBinding.mPlayers[victim]))
                            {
                                const auto& p = player->transform().position();
                                endpoint = {float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024)};
                                available = sharesGameplayArea(player->transform().cell(), actorCell(neighbor));
                            }
                            // Retain the owner's combat identity while navigating
                            // around an obstruction. Contact still requires sight.
                            if (available)
                            {
                                destinations[i] = endpoint; neighborTargets[i] = enemy;
                                neighborTargetKinds[i] = victim < playersCount ? 1 : 2; neighborTargetLives[i] = targetLife(victim);
                                body.enemy = {enemy, neighborTargetKinds[i], neighborTargetLives[i]};
                                movingNeighbor = true;
                            }
                        }
                        if (!neighborTargets[i])
                        {
                            std::optional<std::array<float, 3>> endpoint;
                            float extent = 0;
                            if (leader >= playersCount)
                            {
                                endpoint = actorFrame(leader).mPosition;
                                extent = mBinding.mNavigatingActor->actorHalfExtentY(owner.id);
                            }
                            else if (std::ranges::any_of(players.activeSessions(), [&](const auto& session) {
                                return session.playerId() == mBinding.mPlayers[leader];
                            }))
                            {
                                const auto* player = sharedPlayer(mBinding.mPlayers[leader]);
                                if (player && sharesGameplayArea(player->transform().cell(), actorCell(neighbor)))
                                {
                                    const auto& p = player->transform().position();
                                    endpoint = std::array{float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024)};
                                    const auto ptr = mRuntime.ownerPtr(leader);
                                    extent = mBinding.mNavigatingActor->npcHalfExtentY(ptr.get<ESM::NPC>()->mBase->mRace,
                                        ptr.getCellRef().getScale());
                                }
                            }
                            neighborFollowing[i] = true;
                            if (endpoint)
                            {
                                const float follow = MWMechanics::followDistance(extent,
                                    mBinding.mNavigatingActor->actorHalfExtentY(neighbor.mActor));
                                float distance = 0;
                                for (size_t axis = 0; axis < 3; ++axis) distance += std::pow((*endpoint)[axis] - neighbor.mPosition[axis], 2);
                                if (distance > follow * follow) { destinations[i] = endpoint; movingNeighbor = true; }
                            }
                        }
                    }
                }
                const CanonicalPlayerEntityState* pursued = nullptr;
                float nearest = std::numeric_limits<float>::infinity();
                if (!summon) for (const auto playerId : mBinding.mPlayers)
                {
                    const auto* player = sharedPlayer(playerId);
                    if (!player || !sharesGameplayArea(player->transform().cell(), actorCell(neighbor))
                        || combat->actors[actor(playerId)][8][2] <= 0
                        || std::ranges::none_of(players.activeSessions(), [&](const auto& session) {
                            return session.playerId() == playerId;
                        })) continue;
                    const bool engaged = std::ranges::any_of(combat->players[actor(playerId)].engagements,
                        [&](const auto& entry) { return entry.witness == neighbor.mActor && entry.fight >= 100; });
                    const auto& position = player->transform().position();
                    const float dx = float(double(position.x()) / 1024) - neighbor.mPosition[0];
                    const float dy = float(double(position.y()) / 1024) - neighbor.mPosition[1];
                    const float dz = float(double(position.z()) / 1024) - neighbor.mPosition[2];
                    const float distance = dx * dx + dy * dy + dz * dz;
                    if (distance > 2048.f * 2048.f || distance >= nearest) continue;
                    if (disposition.calm || neighborFollowing[i]) continue;
                    if (!engaged && !true) continue;
                    if (!aggressiveAgainst(source, disposition, *player,
                            engaged ? playerId.value() : 0)) continue;
                    if (!sceneForIndex(index).lineOfSight(
                            {neighbor.mPosition[0], neighbor.mPosition[1], neighbor.mPosition[2] + 110.f},
                            {float(double(position.x()) / 1024), float(double(position.y()) / 1024),
                                float(double(position.z()) / 1024) + 110.f})) continue;
                    if (!npcDetects(actor(playerId), index, neighbor)) continue;
                    pursued = player;
                    nearest = distance;
                }
                if (pursued)
                {
                    const auto& position = pursued->transform().position();
                    const std::array<float, 3> enemy{float(double(position.x()) / 1024),
                        float(double(position.y()) / 1024), float(double(position.z()) / 1024)};
                    const auto stats = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
                    const size_t enemyIdx = actor(pursued->playerId());
                    const auto victim = loadCombatStats(mRuntime.mStore,
                        combat->actors[enemyIdx], timedEffects, enemyIdx, combatPlayers);
                    const auto& settings = mRuntime.mStore.get<ESM::GameSetting>();
                    const float rating = MWMechanics::fleeRating(disposition.flee,
                        stats.getHealth().getRatio(false),
                        settings.find("fAIFleeHealthMult")->mValue.getFloat(),
                        settings.find("fAIFleeFleeMult")->mValue.getFloat(),
                        MWMechanics::fightDistanceBias(std::sqrt(nearest),
                            settings.find("iFightDistanceBase")->mValue.getInteger(),
                            settings.find("fFightDistanceMultiplier")->mValue.getFloat()));
                    float attackRating = 0.f;
                    const ESM::Weapon* equippedWeap = nullptr;
                    const auto ownerValues = candidateEquipmentValues(combatOwner(index));
                    if (const auto held = weaponCondition(combatOwner(index)))
                    {
                        const auto item = std::ranges::find(ownerValues.mObjects, held->mItem,
                            [](const auto& value) { return value.mRef.mRefNum; });
                        if (item == ownerValues.mObjects.end())
                            throw std::invalid_argument("Native neighbor flee weapon source missing");
                        if (const auto* weapon = mRuntime.mStore.get<ESM::Weapon>().search(item->mRef.mRefID))
                        {
                            equippedWeap = weapon;
                            AiMagicContext context{stats, &victim};
                            context.summonEffects = true;
                            context.enemyWerewolf = combat->players[enemyIdx].werewolf;
                            const auto scored = rateAiWeapon(context, *weapon, held->mCondition,
                                item->mRef.mEnchantmentCharge,
                                mBinding.mEnchantedWeaponsAreMagical, mRuntime.mStore);
                            if (scored) attackRating = *scored;
                        }
                    }
                    // Include best known spell rating in neighbor flee comparison (matching primary NPC parity).
                    const auto actorPtr = mRuntime.ownerPtr(combatOwner(index));
                    {
                        std::vector<AiMagicSpell> spellSources;
                        const auto known = actorSpells(actorPtr, &mRuntime.mStore);
                        for (const auto& sid : known.mList)
                            if (const auto* sp = mRuntime.mStore.get<ESM::Spell>().search(sid))
                                spellSources.push_back({sp, false, false, false});
                        if (!spellSources.empty())
                        {
                            AiMagicContext magicCtx{stats, &victim};
                            magicCtx.weaponRating = attackRating;
                            magicCtx.enemyWerewolf = combat->players[enemyIdx].werewolf;
                            if (const auto bestSpell = prepareAiMagicCast(magicCtx, spellSources, {}, mRuntime.mStore))
                                attackRating = std::max(attackRating, bestSpell->rating);
                        }
                        // Stock combat potion drinking for low-health / afflicted NPCs.
                        if (tick.value() >= ai.potionCooldownTick
                            && (stats.getHealth().getRatio(false) < 0.5f || stats.getMagicka().getRatio(false) < 0.3f))
                        {
                            std::vector<AiMagicPotion> potions;
                            for (const auto& obj : ownerValues.mObjects)
                                if (obj.mRef.mCount > 0)
                                    if (const auto* pot = mRuntime.mStore.get<ESM::Potion>().search(obj.mRef.mRefID))
                                        potions.push_back({obj.mRef.mRefNum, pot});
                            if (!potions.empty())
                            {
                                AiMagicContext potCtx{stats, &victim};
                                if (const auto chosen = prepareAiPotionUse(potCtx, potions, spellSources, mRuntime.mStore))
                                {
                                    ai.potionCooldownTick = tick.value() + 120;
                                    auto healed = stats;
                                    Misc::Rng::Generator potRng{combat->rng};
                                    (void)resolveEffects(chosen->effects, ESM::RT_Self, index, healed, tick.value(),
                                        {neighbor.mActor, 2, neighborLives[i].generation},
                                        spellRecordId(chosen->recordId), uint64_t(MagicUseSourceKind::EnchantedItem),
                                        potRng, mRuntime.mStore, timedEffects, true, mBinding.mUncappedDamageFatigue);
                                    combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(potRng)));
                                    saveCombatStats(combat->actors[index], healed, timedEffects, index);
                                }
                            }
                        }
                    }
                    // Stock werewolf fear: low-level NPCs flee visible werewolves.
                    const int actorLevel = actorPtr.getType() == ESM::NPC::sRecordId
                        ? int(actorPtr.get<ESM::NPC>()->mBase->mNpdt.mLevel)
                        : int(actorPtr.get<ESM::Creature>()->mBase->mData.mLevel);
                    const bool fearWerewolf = MWMechanics::werewolfFearFlee(actorLevel,
                        combat->players[enemyIdx].werewolf,
                        settings.find("iWereWolfLevelToAttack")->mValue.getInteger());
                    const bool retainedFlee = ai.fleeTarget == pursued->playerId().value()
                        && ai.fleeTargetKind == 1 && ai.fleeUntil > tick.value();
                    neighborFleeing[i] = fearWerewolf || retainedFlee || MWMechanics::fleeOverAttack(rating, attackRating);
                    if (neighborFleeing[i])
                    {
                        fleeEnemies[i] = enemy;
                        wantsRun = true;
                        if (ai.fleeTarget != pursued->playerId().value() || ai.fleeUntil <= tick.value()
                            || ai.fleeDestination == std::array<float, 3>{})
                        {
                            ai.fleeTarget = pursued->playerId().value();
                            ai.fleeTargetKind = 1;
                            ai.fleeUntil = tick.value() + 30;
                            ai.fleeDestination = {};
                            const auto points = actorPtr.getClass().isPureWaterCreature(actorPtr)
                                ? std::vector<std::array<float, 3>>{}
                                : mBinding.mNavigatingActor->neighborFleePathgridDestinations(i);
                            float nearestEscape = std::numeric_limits<float>::infinity();
                            const float fromEnemy = std::pow(neighbor.mPosition[0] - enemy[0], 2)
                                + std::pow(neighbor.mPosition[1] - enemy[1], 2)
                                + std::pow(neighbor.mPosition[2] - enemy[2], 2);
                            for (const auto& point : points)
                            {
                                const float dx = point[0] - enemy[0], dy = point[1] - enemy[1], dz = point[2] - enemy[2];
                                if (dx*dx + dy*dy + dz*dz <= fromEnemy) continue;
                                const float x = point[0] - neighbor.mPosition[0];
                                const float y = point[1] - neighbor.mPosition[1];
                                const float z = point[2] - neighbor.mPosition[2];
                                const float distance = x*x + y*y + z*z;
                                if (distance < nearestEscape)
                                { ai.fleeDestination = point; nearestEscape = distance; }
                            }
                            emitVoiceCue(index, neighbor, "Flee", 50, 120);
                        }
                        if (ai.fleeDestination != std::array<float, 3>{})
                            destinations[i] = ai.fleeDestination;
                    }
                    else
                    {
                        ai.fleeTarget = 0; ai.fleeTargetKind = 0; ai.fleeUntil = 0; ai.fleeDestination = {};
                        if (!summon && !ai.returnPost) ai.returnPost = neighbor.mPosition;
                        const bool hasRanged = equippedWeap && rangedWeapon(equippedWeap, true);
                        if (tick.value() >= ai.combatMoveUntil)
                        {
                            ai.combatMoveUntil = tick.value() + 45;
                            if (hasRanged && nearest < 250.f * 250.f)
                                ai.combatMoveMode = 3;
                            else if (!hasRanged && combat->neighborAttacks[i].target && combat->neighborAttacks[i].state.mHit)
                                ai.combatMoveMode = uint8_t(1 + (tick.value() & 1u));
                            else
                                ai.combatMoveMode = 0;
                        }
                        std::array<float, 3> moveDest = enemy;
                        if (const auto tactical = computeCombatTacticalDestination(neighbor.mPosition, enemy,
                                hasRanged, ai.combatMoveMode, hasRanged ? 260.f : 120.f);
                            tactical && sceneForIndex(index).contains(*tactical))
                            moveDest = *tactical;
                        destinations[i] = moveDest;
                        neighborTargets[i] = pursued->playerId().value();
                        ai.combatTarget = pursued->playerId().value();
                        ai.combatTargetKind = 1;
                        ai.combatTargetLife = combat->playerLives[enemyIdx].generation;
                        wantsRun = true;
                        emitVoiceCue(index, neighbor, "Attack", 50, 150);
                    }
                    movingNeighbor = true;
                }
                else if (!summon && !disposition.calm && !neighborFollowing[i] && !neighborLives[i].respawnTick
                    && combat->actors[index][8][2] > 0)
                {
                    ai.fleeTarget = 0; ai.fleeTargetKind = 0; ai.fleeUntil = 0; ai.fleeDestination = {};
                    // 1. Check guard arrest pursuit (AiPursue) before ambient/peer targeting.
                    const bool isGuard = isGuardRef(mRuntime.mStore, actorRefId);
                    if (isGuard)
                    {
                        float bestPursueDist = 2048.f * 2048.f;
                        for (const auto& pp : ai.players)
                        {
                            if (!pp.pursuing) continue;
                            const auto pid = PlayerId::fromValue(pp.player);
                            const auto* pl = pid ? sharedPlayer(*pid) : nullptr;
                            if (!pl || !sharesGameplayArea(pl->transform().cell(), actorCell(neighbor))) continue;
                            const size_t pIdx = actor(*pid);
                            if (combat->actors[pIdx][8][2] <= 0 || combat->players[pIdx].bounty <= 0) continue;
                            const auto& p = pl->transform().position();
                            const std::array<float, 3> pt{float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024)};
                            const float d2 = distanceSquared(neighbor.mPosition, pt);
                            if (d2 < bestPursueDist && sceneForIndex(index).contains(pt))
                            {
                                bestPursueDist = d2;
                                destinations[i] = pt;
                                pursuingCriminal = true;
                                wantsRun = true;
                                if (!ai.returnPost) ai.returnPost = neighbor.mPosition;
                                movingNeighbor = true;
                            }
                        }
                    }
                    // 2. Check hostile non-player actors: summons attacking us, guards vs creatures/werewolves in combat,
                    //    NPC-vs-NPC / creature-vs-creature aggression, ally siding, and scripted StartCombat targets.
                    float nearestPeer = 2048.f * 2048.f;
                    const float alarmRadius = mRuntime.mStore.get<ESM::GameSetting>().find("fAlarmRadius")->mValue.getFloat();
                    const float alarmRadiusSq = alarmRadius * alarmRadius;
                    const auto selfPtr = mRuntime.ownerPtr(combatOwner(index));
                    const bool selfIsNpc = selfPtr.getClass().isNpc();
                    const ESM::RefId selfFaction = selfIsNpc ? selfPtr.get<ESM::NPC>()->mBase->mFaction : ESM::RefId{};
                    if (!pursuingCriminal)
                    {
                        for (const auto& body : dynamicActors.bodies)
                        {
                            if (body.enemy.kind != 2 || body.enemy.id != neighbor.mActor
                                || body.enemy.life != neighborLives[i].generation) continue;
                            const size_t summonIdx = targetIndex(body.collision.actor);
                            if (summonIdx == SIZE_MAX || combat->actors[summonIdx][8][2] <= 0) continue;
                            const auto summonFrame = actorFrame(summonIdx);
                            if (!sharesGameplayArea(actorCell(summonFrame), actorCell(neighbor))) continue;
                            const float dist = distanceSquared(neighbor.mPosition, summonFrame.mPosition);
                            if (dist >= nearestPeer || !sceneForIndex(index).lineOfSight(
                                {neighbor.mPosition[0], neighbor.mPosition[1], neighbor.mPosition[2] + 110.f},
                                {summonFrame.mPosition[0], summonFrame.mPosition[1], summonFrame.mPosition[2] + 55.f})) continue;
                            nearestPeer = dist;
                            destinations[i] = summonFrame.mPosition;
                            neighborTargets[i] = body.collision.actor;
                            neighborTargetKinds[i] = 2;
                            neighborTargetLives[i] = targetLife(summonIdx);
                            wantsRun = true;
                            movingNeighbor = true;
                        }
                        // Scan living peer actors (primary + other neighbors) for guard-vs-creature, StartCombat, and ally siding.
                        for (size_t peerSlot = 0; peerSlot < combat->npcPlacements.size(); ++peerSlot)
                        {
                            const size_t peerCombatIdx = playersCount + peerSlot;
                            if (peerCombatIdx == index || combat->actors[peerCombatIdx][8][2] <= 0) continue;
                            if (peerSlot == 0 ? (life && life->respawnTick) : neighborLives[peerSlot - 1].respawnTick) continue;
                            const uint64_t peerPlacement = combat->npcPlacements[peerSlot];
                            const auto peerFrame = actorFrame(peerCombatIdx);
                            if (!sharesGameplayArea(actorCell(peerFrame), actorCell(neighbor))) continue;
                            const float dist = distanceSquared(neighbor.mPosition, peerFrame.mPosition);
                            if (dist >= nearestPeer) continue;
                            const auto peerPtr = mRuntime.ownerPtr(combatOwner(peerCombatIdx));
                            const bool peerIsCreature = !peerPtr.getClass().isNpc();
                            const auto& peerAi = combat->actorAi[peerSlot];
                            bool hostilePeer = ai.isHostileToActor(peerPlacement);
                            // Guard vs creature in combat within fAlarmRadius (stock Actors::engageCombat!).
                            if (!hostilePeer && isGuard && peerIsCreature && dist <= alarmRadiusSq)
                            {
                                const bool peerInCombat = (peerSlot == 0 ? (target != 0) : (neighborTargets[peerSlot - 1] != 0))
                                    || peerAi.combatTarget != 0;
                                const bool peerIsFollower = std::ranges::any_of(peerAi.packages, [](const AiPackageEntry& p) {
                                    return p.kind == AiPackageKind::Follow || p.kind == AiPackageKind::Escort;
                                });
                                if (peerInCombat && !peerIsFollower)
                                    hostilePeer = true;
                            }
                            // Ally siding: defend a same-faction or guard ally currently being attacked by peer!
                            if (!hostilePeer && selfIsNpc && !selfFaction.empty() && dist <= alarmRadiusSq
                                && peerAi.combatTargetKind == 2 && peerAi.combatTarget != 0)
                            {
                                const auto victimIt = std::ranges::find(combat->npcPlacements, peerAi.combatTarget);
                                if (victimIt != combat->npcPlacements.end())
                                {
                                    const size_t vIdx = playersCount + size_t(victimIt - combat->npcPlacements.begin());
                                    const auto vPtr = mRuntime.ownerPtr(combatOwner(vIdx));
                                    if (vPtr.getClass().isNpc() && vPtr.get<ESM::NPC>()->mBase->mFaction == selfFaction)
                                        hostilePeer = true;
                                }
                            }
                            // Retaliate if peer is actively fighting us!
                            if (!hostilePeer && peerAi.combatTargetKind == 2 && peerAi.combatTarget == neighbor.mActor)
                                hostilePeer = true;
                            if (!hostilePeer) continue;
                            if (!sceneForIndex(index).lineOfSight(
                                {neighbor.mPosition[0], neighbor.mPosition[1], neighbor.mPosition[2] + 110.f},
                                {peerFrame.mPosition[0], peerFrame.mPosition[1], peerFrame.mPosition[2] + 55.f})) continue;
                            nearestPeer = dist;
                            destinations[i] = peerFrame.mPosition;
                            neighborTargets[i] = peerPlacement;
                            neighborTargetKinds[i] = 2;
                            neighborTargetLives[i] = targetLife(peerCombatIdx);
                            ai.combatTarget = peerPlacement;
                            ai.combatTargetKind = 2;
                            ai.combatTargetLife = neighborTargetLives[i];
                            if (!ai.returnPost) ai.returnPost = neighbor.mPosition;
                            wantsRun = true;
                            movingNeighbor = true;
                        }
                    }
                    // 3. Authored / scripted AI packages (Follow, Escort, Activate, Face) & InternalTravel return-to-post.
                    if (!pursuingCriminal && !neighborTargets[i] && !destinations[i])
                    {
                        ai.combatTarget = 0; ai.combatTargetKind = 0; ai.combatTargetLife = 0;
                        if (!ai.packages.empty())
                        {
                            auto& top = ai.packages.back();
                            if (top.kind == AiPackageKind::Face)
                            {
                                ambientFaceYaw = top.faceYaw;
                                ai.packages.pop_back();
                            }
                            else if (top.kind == AiPackageKind::Follow || top.kind == AiPackageKind::Escort)
                            {
                                std::optional<std::array<float, 3>> tPos;
                                if (top.targetKind == 1 && top.targetId)
                                {
                                    if (const auto pid = PlayerId::fromValue(top.targetId))
                                        if (const auto* pl = sharedPlayer(*pid); pl && sharesGameplayArea(pl->transform().cell(), actorCell(neighbor)))
                                        {
                                            const auto p = pl->transform().position();
                                            tPos = {float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024)};
                                        }
                                }
                                else if (!top.targetRecord.empty())
                                {
                                    if (top.targetRecord == "player")
                                    {
                                        for (const auto& s : players.activeSessions())
                                            if (const auto* pl = sharedPlayer(s.playerId()); pl && sharesGameplayArea(pl->transform().cell(), actorCell(neighbor)))
                                            {
                                                const auto p = pl->transform().position();
                                                tPos = {float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024)};
                                                break;
                                            }
                                    }
                                    else
                                    {
                                        for (size_t k = 0; k < combat->npcPlacements.size(); ++k)
                                            if (mRuntime.ownerPtr(combatOwner(playersCount + k)).getCellRef().getRefId() == top.targetRecord)
                                            {
                                                const auto pf = actorFrame(playersCount + k);
                                                if (sharesGameplayArea(actorCell(pf), actorCell(neighbor)))
                                                    tPos = pf.mPosition;
                                                break;
                                            }
                                    }
                                }
                                if (top.kind == AiPackageKind::Follow && tPos && sceneForIndex(index).contains(*tPos))
                                {
                                    const float d2 = distanceSquared(neighbor.mPosition, *tPos);
                                    neighborFollowing[i] = true;
                                    if (d2 > 140.f * 140.f)
                                    {
                                        destinations[i] = *tPos;
                                        wantsRun = d2 > 320.f * 320.f;
                                        movingNeighbor = true;
                                    }
                                }
                                else if (top.kind == AiPackageKind::Escort && sceneForIndex(index).contains(top.destination))
                                {
                                    if (distanceSquared(neighbor.mPosition, top.destination) <= 128.f * 128.f)
                                        ai.packages.pop_back();
                                    else
                                    {
                                        const bool nearTarget = !tPos || distanceSquared(neighbor.mPosition, *tPos) <= 1500.f * 1500.f;
                                        neighborFollowing[i] = true;
                                        if (nearTarget)
                                        {
                                            destinations[i] = top.destination;
                                            movingNeighbor = true;
                                        }
                                    }
                                }
                            }
                            else if (top.kind == AiPackageKind::Activate)
                            {
                                // Walk toward matching door/container placement and activate upon arrival.
                                for (size_t dIdx = 0; dIdx < mBinding.mDoors.size(); ++dIdx)
                                {
                                    const auto& door = mBinding.mDoors[dIdx];
                                    if (door.mRef.mRefID == top.targetRecord && door.mCell == actorCell(neighbor))
                                    {
                                        const std::array<float, 3> dp{ door.mRef.mPos.pos[0],
                                            door.mRef.mPos.pos[1], door.mRef.mPos.pos[2] };
                                        if (distanceSquared(neighbor.mPosition, dp) <= 140.f * 140.f)
                                            ai.packages.pop_back();
                                        else if (sceneForIndex(index).contains(dp))
                                        {
                                            destinations[i] = dp;
                                            movingNeighbor = true;
                                        }
                                        break;
                                    }
                                }
                            }
                        }
                        else if (ai.returnPost && sceneForIndex(index).contains(*ai.returnPost))
                        {
                            if (distanceSquared(neighbor.mPosition, *ai.returnPost) <= 64.f * 64.f)
                                ai.returnPost.reset();
                            else
                            {
                                destinations[i] = *ai.returnPost;
                                movingNeighbor = true;
                            }
                        }
                    }
                }
                auto& adjacentMovement = movements[i];
                adjacentMovement.gameHour = currentGameHour;
                adjacentMovement.breatheUp = true;
                std::optional<float> dialogueYaw;
                if (!neighborFollowing[i] && !neighborTargets[i] && !destinations[i] && !fleeEnemies[i]
                    && !neighborLives[i].respawnTick && combat->actors[index][8][2] > 0
                    && !combat->knockedDown[index] && !hasParalysis(timedEffects, index))
                {
                    dialogueYaw = dialogueFaceYawFor(neighbor.mActor, neighborLives[i].generation, neighbor);
                    if (!dialogueYaw && ambientFaceYaw)
                        dialogueYaw = ambientFaceYaw;
                    // Stock ambient mHello proximity greeting, idle voice cues, and head tracking.
                    const auto actorPtr = mRuntime.ownerPtr(combatOwner(index));
                    if (actorPtr.getClass().isNpc())
                    {
                        const auto& gmst = mRuntime.mStore.get<ESM::GameSetting>();
                        const int greetMult = gmst.find("iGreetDistanceMultiplier")->mValue.getInteger();
                        const float greetReset = gmst.find("fGreetDistanceReset")->mValue.getFloat();
                        const float helloDist = float(effectiveHello(ai) * greetMult);
                        const CanonicalPlayerEntityState* nearestPlr = nullptr;
                        float nearestPlrDistSq = 600.f * 600.f;
                        for (const auto& s : players.activeSessions())
                        {
                            const auto* pl = sharedPlayer(s.playerId());
                            if (!pl || !sharesGameplayArea(pl->transform().cell(), actorCell(neighbor))) continue;
                            const size_t pIdx = actor(pl->playerId());
                            if (combat->actors[pIdx][8][2] <= 0) continue;
                            const auto p = pl->transform().position();
                            const std::array<float, 3> pt{float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024)};
                            const float d2 = distanceSquared(neighbor.mPosition, pt);
                            if (d2 < nearestPlrDistSq) { nearestPlrDistSq = d2; nearestPlr = pl; }
                            if (auto* pp = ai.findPlayer(pl->playerId().value()); pp && pp->greeted && d2 >= greetReset * greetReset)
                                pp->greeted = false;
                            if (!dialogueYaw && helloDist > 0.f && d2 <= helloDist * helloDist
                                && (ai.greetingState == 0 || tick.value() >= ai.greetingUntilTick))
                            {
                                auto& pp = ai.ensurePlayer(pl->playerId().value());
                                if (!pp.greeted && tick.value() >= pp.lastHelloTick + 300)
                                {
                                    pp.greeted = true;
                                    pp.lastHelloTick = tick.value();
                                    ai.greetingState = 1;
                                    ai.greetingPlayer = pl->playerId().value();
                                    ai.greetingUntilTick = tick.value() + 90;
                                    emitVoiceCue(index, neighbor, "Hello", 50, 90);
                                }
                            }
                        }
                        if (ai.greetingState == 1)
                        {
                            if (tick.value() < ai.greetingUntilTick && !dialogueYaw)
                            {
                                ai.idleAnim = 2; // Stock idle2 greeting animation.
                                if (const auto gpid = PlayerId::fromValue(ai.greetingPlayer))
                                    if (const auto* gpl = sharedPlayer(*gpid))
                                    {
                                        const auto p = gpl->transform().position();
                                        dialogueYaw = std::atan2(float(double(p.x()) / 1024) - neighbor.mPosition[0],
                                            float(double(p.y()) / 1024) - neighbor.mPosition[1]);
                                    }
                            }
                            else
                            {
                                ai.greetingState = 0;
                                ai.greetingPlayer = 0;
                            }
                        }
                        // Periodic ambient "Idle" voice cue for nearby living NPCs.
                        if (nearestPlr && !dialogueYaw && tick.value() >= ai.nextIdleVoiceTick)
                        {
                            ai.nextIdleVoiceTick = tick.value() + 450 + (combat->rng % 450);
                            emitVoiceCue(index, neighbor, "Idle", 50, 300);
                        }
                        // Compute head tracking toward nearest player within 600 units.
                        if (nearestPlr)
                        {
                            const auto p = nearestPlr->transform().position();
                            computeHeadTracking(neighbor.mPosition, neighbor.mYaw,
                                {float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024)},
                                ai.headTracking, ai.headYaw, ai.headPitch);
                        }
                        else { ai.headTracking = false; ai.headYaw = 0.f; ai.headPitch = 0.f; }
                    }
                    else { ai.headTracking = false; ai.headYaw = 0.f; ai.headPitch = 0.f; }
                }
                else { ai.headTracking = false; ai.headYaw = 0.f; ai.headPitch = 0.f; }
                const bool routine = mBinding.mAuthoredAi && !neighborFollowing[i]
                    && !neighborTargets[i] && !destinations[i] && !fleeEnemies[i] && !dialogueYaw;
                const bool traveling = (destinations[i] || fleeEnemies[i] || routine)
                    && (!neighborLives[i].respawnTick);
                adjacentMovement.authoredAi = routine;
                if (world) adjacentMovement.timeScale = float(world->time().timeScaleUnits) / WorldTimeScaleUnitsPerOne;
                adjacentMovement.walkSpeed = traveling ? mBinding.mNavigationSpeed : 0.f;
                {
                    const auto stats = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
                    const auto magnitude = [&](ESM::RefId id) {
                        if (id == ESM::MagicEffect::Levitate && !levitationEnabled) return 0.f;
                        const auto effectIndex = uint64_t(ESM::MagicEffect::refIdToIndex(id));
                        float result = 0.f;
                        for (const auto& effect : timedEffects)
                            if (effect.actor == index && effect.effectIndex == effectIndex)
                                result += effect.magnitude;
                        return result;
                    };
                    const auto& settings = mRuntime.mStore.get<ESM::GameSetting>();
                    const auto setting = [&](const char* name) { return settings.find(name)->mValue.getFloat(); };
                    const float strength = stats.getAttribute(ESM::Attribute::Strength).getModified();
                    const float speed = stats.getAttribute(ESM::Attribute::Speed).getModified();
                    const float athletics = stats.getSkill(ESM::Skill::Athletics).getModified();
                    const float acrobatics = stats.getSkill(ESM::Skill::Acrobatics).getModified();
                    const float weight = std::max(0.f, mRuntime.storage(combatOwner(index)).getWeight()
                        - magnitude(ESM::MagicEffect::Feather) + magnitude(ESM::MagicEffect::Burden));
                    const float encumbrance = MWClass::normalizedEncumbrance(weight,
                        strength * setting("fEncumbranceStrMult"));
                    const auto actorPtr = mRuntime.ownerPtr(combatOwner(index));
                    const float walk = actorPtr.getClass().isNpc() ? MWClass::npcWalkSpeed(speed, encumbrance,
                        setting("fMinWalkSpeed"), setting("fMaxWalkSpeed"), setting("fEncumberedMoveEffect"))
                        : MWClass::creatureWalkSpeed(speed, setting("fMinWalkSpeedCreature"), setting("fMaxWalkSpeedCreature"));
                    const float runSpeed = actorPtr.getClass().isNpc()
                        ? MWClass::npcRunSpeed(walk, athletics, setting("fAthleticsRunBonus"), setting("fBaseRunMultiplier"))
                        : walk * setting("fBaseRunMultiplier");
                    const bool inert = encumbrance > 1.f || magnitude(ESM::MagicEffect::Paralyze) > 0.f
                        || combat->knockedDown[index] || combat->actors[index][8][2] <= 0
                        || (neighborLives[i].respawnTick);
                    adjacentMovement.enabled = true;
                    const bool shouldRun = wantsRun && traveling && !inert;
                    adjacentMovement.walkSpeed = (traveling || dialogueYaw) && !inert ? (shouldRun ? runSpeed : walk) : 0.f;
                    ai.locomotion = shouldRun ? LocomotionMode::Run : LocomotionMode::Walk;
                    if (traveling && !inert && !dialogueYaw)
                        adjacentMovement.crowdAvoidance = computeCrowdAvoidance(
                            neighbor.mActor, neighbor.mPosition, neighbor.mYaw, crowdPeers);
                    adjacentMovement.swimSpeed = traveling && !inert ? MWClass::npcSwimSpeed(walk,
                        magnitude(ESM::MagicEffect::SwiftSwim), athletics,
                        setting("fSwimRunBase"), setting("fSwimRunAthleticsMult")) : 0.f;
                    adjacentMovement.flySpeed = traveling && !inert ? MWClass::npcFlySpeed(speed,
                        magnitude(ESM::MagicEffect::Levitate), encumbrance,
                        setting("fMinFlySpeed"), setting("fMaxFlySpeed"), setting("fEncumberedMoveEffect")) : 0.f;
                    adjacentMovement.jumpSpeed = !inert ? MWClass::npcJumpSpeed(encumbrance, acrobatics,
                        magnitude(ESM::MagicEffect::Jump), stats.getFatigueTerm(mRuntime.mStore), false,
                        setting("fJumpEncumbranceBase"), setting("fJumpEncumbranceMultiplier"),
                        setting("fJumpAcrobaticsBase"), setting("fJumpAcroMultiplier"),
                        setting("fJumpRunMultiplier"), Constants::GravityConst * Constants::UnitsPerMeter) : 0.f;
                    adjacentMovement.airControl = std::clamp(setting("fJumpMoveBase") + setting("fJumpMoveMult") * acrobatics / 100.f, 0.f, 1.f);
                    if (jumpControl && jumpControl->first == neighbor.mActor) adjacentMovement.jumpFlags = jumpControl->second;
                    adjacentMovement.slowFall = MWClass::npcSlowFall(magnitude(ESM::MagicEffect::SlowFall));
                    adjacentMovement.levitating = magnitude(ESM::MagicEffect::Levitate) > 0.f;
                    adjacentMovement.waterWalking = magnitude(ESM::MagicEffect::WaterWalking) > 0.f;
                    adjacentMovement.waterBreathing = magnitude(ESM::MagicEffect::WaterBreathing) > 0.f;
                    adjacentMovement.unconscious = combat->knockedDown[index];
                    if (dialogueYaw)
                        adjacentMovement.faceYaw = *dialogueYaw;
                }
            }
            if (movingNeighbor || step)
            {
                if (!step) step = mBinding.mNavigatingActor->prepareRetained(doors);
                mBinding.mNavigatingActor->prepareNeighborNavigation(*step, movements, doors, destinations, fleeEnemies, neighborActive);
                pendingNeighbors = step->neighborSnapshots();
            }
            // Stock NPC door opening: when a non-wander actor approaches a closed ordinary door,
            // open it authoritatively if unlocked or if the actor holds its key.
            if (!command && step && !mAreaDoors.empty())
            {
                const auto tryNpcOpenDoor = [&](size_t npcCombatIdx, uint64_t doorId) -> bool {
                    if (!doorId) return false;
                    const auto doorIt = std::ranges::find_if(mBinding.mDoors, [&](const auto& d) {
                        return d.mId == doorId;
                    });
                    if (doorIt == mBinding.mDoors.end()) return false;
                    const size_t doorIdx = size_t(doorIt - mBinding.mDoors.begin());
                    if (doorIdx >= mAreaDoors.size()) return false;
                    const auto& st = *mAreaDoors[doorIdx].state;
                    if (st.mDoorState == int(MWWorld::DoorState::Opening)) return false;
                    if (st.mRef.mLockLevel > 0)
                    {
                        const ESM::RefId key = doorIt->mRef.mKey;
                        if (key.empty()) return false;
                        const auto inv = candidateEquipmentValues(combatOwner(npcCombatIdx));
                        if (std::ranges::none_of(inv.mObjects, [&](const auto& obj) {
                                return obj.mRef.mCount > 0 && obj.mRef.mRefID == key;
                            }))
                            return false;
                    }
                    if (auto opened = prepareAreaDoor(doorIdx, true, players, tick, seconds))
                    {
                        command = std::move(opened);
                        return true;
                    }
                    return false;
                };
                bool openedDoor = tryNpcOpenDoor(playersCount, step->snapshot().mBlockingDoor);
                for (size_t i = 0; !openedDoor && i < pendingNeighbors.size(); ++i)
                    openedDoor = tryNpcOpenDoor(playersCount + 1 + i, pendingNeighbors[i].mBlockingDoor);
            }
            // Stock updateEquippedLight: equip carried torches at night and shields at day (1 Hz, 1 NPC/tick cap).
            if (!command && !equipmentValues && mBinding.mAuthoredAi && (tick.value() % 30 == 0))
            {
                for (size_t k = 0; k < combat->actorAi.size(); ++k)
                {
                    const size_t idx = playersCount + k;
                    if (!npcAreaActive(idx) || combat->actors[idx][8][2] <= 0) continue;
                    if (k == 0 ? (life && life->respawnTick) : neighborLives[k - 1].respawnTick) continue;
                    if (DynamicActorOwnership::dynamic(combat->npcPlacements[k])) continue;
                    auto& ai = combat->actorAi[k];
                    if (ai.torchEquipped == isNightTime) continue;
                    const size_t owner = combatOwner(idx);
                    const auto ptr = mRuntime.ownerPtr(owner);
                    if (!ptr.getClass().isNpc()) { ai.torchEquipped = isNightTime; continue; }
                    const auto vals = candidateEquipmentValues(owner);
                    const auto heldLeft = vals.mSlots[MWWorld::InventoryStore::Slot_CarriedLeft];
                    const auto heldLeftObj = std::ranges::find_if(vals.mObjects, [&](const auto& o) {
                        return o.mRef.mRefNum == heldLeft;
                    });
                    const bool holdingLight = heldLeftObj != vals.mObjects.end()
                        && mRuntime.mStore.get<ESM::Light>().search(heldLeftObj->mRef.mRefID) != nullptr;
                    if (isNightTime)
                    {
                        ai.torchEquipped = true;
                        if (holdingLight || ai.combatTarget != 0) continue;
                        const auto torch = std::ranges::find_if(vals.mObjects, [&](const auto& o) {
                            if (o.mRef.mCount <= 0) return false;
                            const auto* l = mRuntime.mStore.get<ESM::Light>().search(o.mRef.mRefID);
                            return l && (l->mData.mFlags & ESM::Light::Carry);
                        });
                        if (torch != vals.mObjects.end())
                        {
                            try
                            {
                                auto eq = mRuntime.prepareNpcEquipment(owner, torch->mRef.mRefNum,
                                    MWWorld::InventoryStore::Slot_CarriedLeft);
                                command = std::make_unique<EquipmentTransaction>(*this, players, std::nullopt, std::move(eq));
                                break;
                            }
                            catch (...) {}
                        }
                    }
                    else
                    {
                        ai.torchEquipped = false;
                        if (!holdingLight) continue;
                        const auto shield = std::ranges::find_if(vals.mObjects, [&](const auto& o) {
                            if (o.mRef.mCount <= 0) return false;
                            const auto* a = mRuntime.mStore.get<ESM::Armor>().search(o.mRef.mRefID);
                            return a && a->mData.mType == ESM::Armor::Shield;
                        });
                        if (shield != vals.mObjects.end())
                        {
                            try
                            {
                                auto eq = mRuntime.prepareNpcEquipment(owner, shield->mRef.mRefNum,
                                    MWWorld::InventoryStore::Slot_CarriedLeft);
                                command = std::make_unique<EquipmentTransaction>(*this, players, std::nullopt, std::move(eq));
                                break;
                            }
                            catch (...) {}
                        }
                    }
                }
            }
        }
        if (combat && step)
        {
            const auto adjacent = step->neighborSnapshots();
            for (size_t i = 0; i < adjacent.size(); ++i)
            {
                const size_t index = i + playersCount + 1;
                if (!adjacent[i].mDrowning || combat->actors[index][8][2] <= 0
                    || neighborLives[i].respawnTick
                    || std::ranges::any_of(timedEffects, [&](const auto& effect) {
                        return effect.actor == index && effect.effectIndex == waterBreathingIndex
                            && effect.magnitude > 0;
                    })) continue;
                auto victim = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
                auto health = victim.getHealth();
                health.setCurrent(health.getCurrent() - mRuntime.mStore.get<ESM::GameSetting>()
                    .find("fSuffocationDamage")->mValue.getFloat() * seconds);
                victim.setHealth(health);
                saveCombatStats(combat->actors[index], victim, timedEffects, index);
                if (victim.getHealth().getCurrent() <= 0)
                    recordActorDeath(index, {adjacent[i].mActor, 2, neighborLives[i].generation});
            }
        }
        if (combat && (step || !controlledPlayers.empty()))
        {
            const auto land = [&](size_t index, const ActorSceneSnapshot& source) {
                if (source.mLandingFall <= 0.f || combat->actors[index][8][2] <= 0.f) return;
                auto stats = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
                const auto setting = [&](const char* name) {
                    return mRuntime.mStore.get<ESM::GameSetting>().find(name)->mValue.getFloat();
                };
                float jumpBonus = 0.f;
                for (const auto& effect : timedEffects)
                    if (effect.actor == index && effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Jump)))
                        jumpBonus += effect.magnitude;
                const float acrobatics = stats.getSkill(ESM::Skill::Acrobatics).getModified();
                const float damage = MWMechanics::fallDamage(source.mLandingFall, acrobatics, jumpBonus,
                    setting("fFallDamageDistanceMin"), setting("fFallAcroBase"), setting("fFallAcroMult"),
                    setting("fFallDistanceBase"), setting("fFallDistanceMult"));
                if (damage <= 0.f) return;
                const float fatigue = stats.getFatigueTerm(mRuntime.mStore);
                const MWWorld::TimeStamp deathTime{};
                MWMechanics::adjustDynamicStatValue(stats, 0, -damage * (1.f - .25f * fatigue), false, false, &deathTime);
                saveCombatStats(combat->actors[index], stats, timedEffects, index);
                if (stats.getHealth().getCurrent() <= 0.f)
                    recordActorDeath(index, index < playersCount ? ActorCasterIdentity{} : ActorCasterIdentity{
                        source.mActor, 2, index == playersCount ? life->generation : neighborLives[index - (playersCount + 1)].generation}, true);
                else if (damage > acrobatics * fatigue)
                {
                    combat->knockedDown[index] = true;
                    combat->hitKnockdown[index] = true;
                    combat->knockoutFrame[index] = 0;
                    combat->hitRecoveryTicks[index] = 0;
                    combat->bodyAction[index] = tick.value();
                }
            };
            // Landing consequences and the grounded frame share the actor commit.
            if (step)
            {
                land(playersCount, step->snapshot());
                const auto neighbors = step->neighborSnapshots();
                    for (size_t i = 0; i < neighbors.size(); ++i) land(i + playersCount + 1, neighbors[i]);
            }
            for (const auto& [index, frame] : controlledPlayers) land(index, frame);
        }
        if (combat && step)
        {
            const auto adjacentSet = step->neighborSnapshots();
            if (adjacentSet.size() != combat->neighborAttacks.size())
                throw std::invalid_argument("Native neighbor attack set changed");
            for (size_t i = 0; i < adjacentSet.size(); ++i)
            {
            const size_t index = i + playersCount + 1;
            auto& attack = combat->neighborAttacks[i];
            if (!npcAreaActive(index) || (i < combat->neighborCasts.size()
                && combat->neighborCasts[i])) continue;
            const auto* adjacent = &adjacentSet[i];
            if (adjacent->mActor != combat->npcPlacements.at(i + 1))
                throw std::invalid_argument("Native neighbor attack placement changed");
            const size_t owner = combatOwner(index);
            const auto values = candidateEquipmentValues(owner);
            const auto held = weaponCondition(owner);
            const ESM::Weapon* weapon = nullptr;
            if (held)
            {
                const auto item = std::ranges::find(values.mObjects, held->mItem,
                    [](const auto& value) { return value.mRef.mRefNum; });
                if (item == values.mObjects.end())
                    throw std::invalid_argument("Native neighbor weapon source missing");
                weapon = mRuntime.mStore.get<ESM::Weapon>().search(item->mRef.mRefID);
            }
            const bool ranged = rangedWeapon(weapon, true) && true;
            const bool meleeWeapon = !weapon
                || MWMechanics::getWeaponType(weapon->mData.mType)->mWeaponClass == ESM::WeaponType::Melee;
            const auto reach = MWMechanics::getMeleeWeaponReach(mRuntime.mStore, weapon,
                mRuntime.ownerPtr(owner).getClass().isNpc());
            const auto disposition = committedDisposition(mRuntime.mStore,
                mRuntime.ownerPtr(owner).getCellRef().getRefId(), timedEffects, index);
            const bool able = !(dueNeighborRespawn && *dueNeighborRespawn == i)
                && !neighborLives[i].respawnTick && combat->actors[index][8][2] > 0
                && !combat->knockedDown[index] && !hasParalysis(timedEffects, index)
                && !combat->hitRecoveryTicks[index] && !disposition.calm && !neighborFollowing[i]
                && !neighborFleeing[i] && neighborTargets[i]
                && (meleeWeapon || (ranged && equippedAmmunition(values, mRuntime.mStore, *weapon, mBinding)))
                && (!held || held->mCondition > 0
                    || (weapon && !(MWMechanics::getWeaponType(weapon->mData.mType)->mFlags & ESM::WeaponType::HasHealth)))
                && !std::ranges::any_of(dynamicActors.bodies, [&](const auto& body) {
                    return body.collision.actor == adjacent->mActor && body.casting.has_value();
                });
            const auto contactAt = [&](uint64_t requested) {
                const size_t victim = targetIndex(requested);
                if (victim == SIZE_MAX || combat->actors[victim][8][2] <= 0) return uint64_t(0);
                if (ranged)
                {
                    const auto endpoint = combatPosition(victim);
                    if (!endpoint) return uint64_t(0);
                    const std::array<float, 3> from{adjacent->mPosition[0], adjacent->mPosition[1], adjacent->mPosition[2] + 110.f};
                    const auto distance = distanceSquared(from, *endpoint);
                    return distance >= 64.f && distance <= 2048.f*2048.f
                        && mBinding.mNavigatingActor->forActor(adjacent->mActor).lineOfSight(from, *endpoint) ? requested : uint64_t(0);
                }
                if (victim < playersCount) return meleeContact(players, *adjacent, requested, reach);
                const auto frame = actorFrame(victim);
                if (!sharesGameplayArea(actorCell(frame), actorCell(*adjacent))) return uint64_t(0);
                const auto& p = frame.mPosition;
                const auto& from = adjacent->mPosition;
                if (!MWMechanics::isInMeleeReach(osg::Vec3f(from[0], from[1], from[2]),
                    osg::Vec3f(p[0], p[1], p[2]),
                    mBinding.mNavigatingActor->actorHalfExtentY(adjacent->mActor),
                    mBinding.mNavigatingActor->actorHalfExtentY(frame.mActor), reach)) return uint64_t(0);
                return mBinding.mNavigatingActor->forActor(adjacent->mActor).lineOfSight({from[0], from[1], from[2] + 110},
                    {p[0], p[1], p[2] + 110}) ? requested : uint64_t(0);
            };
            const auto sourceSlot = values.mSlots[MWWorld::InventoryStore::Slot_CarriedRight];
            const bool sourceChanged = attack.target && !attack.state.mHit
                && (attack.source != (sourceSlot.isSet() ? wireId(sourceSlot).value() : 0)
                    || attack.weapon != (weapon ? weapon->mId.getRefIdString() : std::string{}));
            if (attack.target && (!able || sourceChanged || targetIndex(attack.target) == SIZE_MAX
                || attack.target != neighborTargets[i]
                || ((attack.targetKind != neighborTargetKinds[i]
                    || attack.targetLife != targetLife(targetIndex(attack.target))))
                || combat->actors[targetIndex(attack.target)][8][2] <= 0
                || (!attack.state.mReleased && contactAt(attack.target) != attack.target)))
            {
                auto idle = mBinding.mNeighborMeleeSet[i](nullptr, "chop");
                attack = {idle.identity(), {}, idle.snapshot(), 0, 0, 0, 0, false};
            }
            if (!attack.target && able && tick.value() / reactionTicks != mActorTick / reactionTicks)
            {
                const auto selected = contactAt(neighborTargets[i]);
                const auto victim = targetIndex(selected);
                if (victim != SIZE_MAX && selected == neighborTargets[i] && combat->actors[victim][8][2] > 0)
                {
                    Misc::Rng::Generator rng{combat->rng};
                    const auto mode = MWMechanics::chooseMeleeAttack(weapon, rng);
                    const std::array<std::string_view, 3> modes{"chop", "slash", "thrust"};
                    const auto direction = size_t(std::ranges::find(modes, mode) - modes.begin());
                    if (direction >= modes.size()) throw std::invalid_argument("Native neighbor attack mode invalid");
                    auto clip = mBinding.mNeighborMeleeSet[i](weapon, ranged ? "shoot" : mode);
                    attack = {clip.identity(), weapon ? weapon->mId.getRefIdString() : std::string{},
                        clip.snapshot(), selected, tick.value(),
                        held ? wireId(held->mItem).value() : 0, direction, false};
                    { attack.targetKind = victim < playersCount ? 1 : 2; attack.targetLife = targetLife(victim); }
                    combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                }
            }
            if (attack.target)
            {
                const std::array<std::string_view, 3> modes{"chop", "slash", "thrust"};
                const auto* attackWeapon = attack.weapon.empty() ? nullptr
                    : mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(attack.weapon));
                const bool attackRanged = rangedWeapon(attackWeapon, true);
                auto clip = mBinding.mNeighborMeleeSet[i](attackWeapon, attackRanged ? "shoot" : modes.at(attack.direction));
                if (clip.identity() != attack.identity)
                    throw std::invalid_argument("Native neighbor attack clip changed");
                clip.restore(attack.state);
                if (!clip.snapshot().mReleased && clip.phaseCompletion() == 1.f)
                {
                    Misc::Rng::Generator rng{combat->rng};
                    const float strength = MWMechanics::resolveAttackStrength(clip.windUp(), rng);
                    combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                    if (contactAt(attack.target) == attack.target && clip.release(strength))
                        breakInvisibility(index);
                }
                if (attackRanged && !clip.snapshot().mHit && combat->arrows.size() >= MaximumActorProjectiles) continue;
                const auto hit = clip.advance(seconds);
                attack.state = clip.snapshot();
                if (hit && attackRanged)
                    launchActorProjectile(index, *adjacent, targetIndex(attack.target), attackWeapon, values, held,
                        clip.snapshot().mStrength, attack.action);
                if (hit && !attackRanged)
                {
                    const bool contact = contactAt(attack.target) == attack.target;
                    attack.contact = contact;
                    auto attacker = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers);
                    const auto victimIndex = targetIndex(attack.target);
                    auto victim = loadCombatStats(mRuntime.mStore, combat->actors[victimIndex], timedEffects, victimIndex, combatPlayers,
                        victimIndex < playersCount && combat->players[victimIndex].werewolf);
                    addTimedResistance(attacker, timedEffects, index);
                    addTimedResistance(victim, timedEffects, victimIndex);
                    victim.setKnockedDown(combat->knockedDown[victimIndex]);
                    MWMechanics::applyFatigueLoss(attacker, mRuntime.mStore,
                        attackWeapon ? attackWeapon->mData.mWeight : 0.f,
                        clip.snapshot().mStrength,
                        effectiveEncumbrance(index, attacker));
                    Misc::Rng::Generator rng{combat->rng};
                    const auto skill = attackWeapon
                        ? MWMechanics::getWeaponType(attackWeapon->mData.mType)->mSkill
                        : ESM::Skill::HandToHand;
                    const auto actorPtr = mRuntime.ownerPtr(owner);
                    const auto* creature = actorPtr.getType() == ESM::Creature::sRecordId ? actorPtr.get<ESM::Creature>()->mBase : nullptr;
                    const bool creatureAttack = creature && !(creature->mFlags & ESM::Creature::Bipedal);
                    const int skillValue = creature ? creature->mData.mCombat : int(attacker.getSkill(skill).getModified());
                    const bool paralyzed = hasParalysis(timedEffects, victimIndex);
                    const auto chance = MWMechanics::getHitChance(mRuntime.mStore, attacker, victim,
                        skillValue, false, paralyzed);
                    const bool success = contact && Misc::Rng::roll0to99(rng) < chance;
                    float damage = 0.f;
                    bool blocked = false;
                    const bool healthUnarmed = victim.getKnockedDown() || paralyzed;
                    const auto stat = attackWeapon || healthUnarmed || creatureAttack
                        ? MeleeDamageStat::Health : MeleeDamageStat::Fatigue;
                    if (success && attackWeapon)
                    {
                        const auto& range = *hit == ESM::Weapon::AT_Chop ? attackWeapon->mData.mChop
                            : *hit == ESM::Weapon::AT_Slash ? attackWeapon->mData.mSlash
                            : attackWeapon->mData.mThrust;
                        damage = range[0] + (range[1] - range[0]) * clip.snapshot().mStrength;
                        const auto& gmst = mRuntime.mStore.get<ESM::GameSetting>();
                        TES3MP::OpenMwMeleeSettings settings;
                        settings.damageStrengthBase = gmst.find("fDamageStrengthBase")->mValue.getFloat();
                        settings.damageStrengthMultiplier = gmst.find("fDamageStrengthMult")->mValue.getFloat();
                        damage = TES3MP::openMwAdjustedWeaponDamage(settings,
                            attacker.getAttribute(ESM::Attribute::Strength).getModified(),
                            attackWeapon->mData.mHealth ? float(held->mCondition) / attackWeapon->mData.mHealth : 1.f,
                            attackWeapon->mData.mHealth != 0, damage);
                    }
                    else if (success && creatureAttack)
                        damage = MWMechanics::creatureAttackDamage(*creature, *hit, clip.snapshot().mStrength);
                    else if (success)
                        damage = healthUnarmed
                            ? MWMechanics::getUnarmedHealthDamage(mRuntime.mStore, attacker,
                                attacker.getSkill(ESM::Skill::HandToHand).getModified(), clip.snapshot().mStrength)
                            : MWMechanics::getUnarmedFatigueDamage(mRuntime.mStore, attacker,
                                attacker.getSkill(ESM::Skill::HandToHand).getModified(), clip.snapshot().mStrength);
                    const float weaponDamage = damage;
                    if (success && attackWeapon && victim.isWerewolf() && (attackWeapon->mData.mFlags & ESM::Weapon::Silver))
                        if (const auto* silverMult = gmst.search("fWereWolfSilverWeaponDamageMult"))
                            damage *= silverMult->mValue.getFloat();
                    if (success) damage = MWMechanics::applyKnockoutDamageMultiplier(mRuntime.mStore, victim, damage);
                    if (!std::isfinite(damage) || damage < 0 || damage > 1'000'000)
                        throw std::invalid_argument("Native neighbor attack damage invalid");
                    if (success)
                    {
                        if (attackWeapon) applyStrike(magicCaster(index), *held, *attackWeapon,
                            attacker, victim, victimIndex, rng);
                        retaliate(attacker, victim, index, victimIndex, rng);
                        diseaseContact(victimIndex, victim, rng, index);
                    }
                    if (success && damage > 0)
                    {
                        std::array<float, 3> defenderPosition{};
                        float defenderYaw = 0;
                        if (victimIndex >= playersCount)
                        { const auto frame = actorFrame(victimIndex); defenderPosition = frame.mPosition; defenderYaw = frame.mYaw; }
                        else
                        {
                            const auto* player = sharedPlayer(mBinding.mPlayers[victimIndex]);
                            const auto position = player->transform().position();
                            defenderPosition = {float(double(position.x()) / 1024), float(double(position.y()) / 1024), float(double(position.z()) / 1024)};
                            defenderYaw = -float(double(std::bit_cast<int32_t>(player->transform().orientation().z().value())) * (2.0 * std::numbers::pi / 4294967296.0));
                        }
                        blocked = defendHit(victimIndex, victim, attacker, attackWeapon,
                            clip.snapshot().mStrength, attackWeapon ? attackWeapon->mData.mWeight : 0.f,
                            attacker.getSkill(skill).getModified(), adjacent->mPosition,
                            defenderPosition, defenderYaw, false, damage, rng, false, stat,
                            !attackWeapon && creature != nullptr);
                        const auto applied = MWMechanics::applyHitDamage(victim,
                            {{stat == MeleeDamageStat::Health ? "health" : "fatigue", damage}}, MWWorld::TimeStamp{});
                        if (victim.getHealth().getCurrent() > 0)
                            startHitRecovery(victimIndex, victim, applied, damage, blocked, rng);
                        else combat->hitRecoveryTicks[victimIndex] = 0;
                    }
                    if (attackWeapon && attackWeapon->mData.mHealth)
                    {
                        const float multiplier = mRuntime.mStore.get<ESM::GameSetting>()
                            .find("fWeaponDamageMult")->mValue.getFloat();
                        const auto prior = std::ranges::find_if(wear, [owner](const auto& entry) {
                            return entry.owner == owner && entry.slot == MWWorld::InventoryStore::Slot_CarriedRight;
                        });
                        const int condition = MWMechanics::weaponConditionAfterHit(
                            prior == wear.end() ? held->mCondition : prior->condition, weaponDamage, success, multiplier);
                        if (prior == wear.end()) wear.push_back({owner, *held, condition});
                        else prior->condition = condition;
                    }
                    if (success && attackWeapon && !true)
                        applyStrike(magicCaster(index), *held, *attackWeapon,
                            attacker, victim, victimIndex, rng);
                    saveCombatStats(combat->actors[victimIndex], victim, timedEffects, victimIndex);
                    saveCombatStats(combat->actors[index], attacker, timedEffects, index);
                    combat->knockedDown[victimIndex] = victim.getHealth().getCurrent() > 0
                        && (fatigueKnockout(victim, true)
                            || combat->knockedDown[victimIndex]);
                    combat->knockedDown[index] = attacker.getHealth().getCurrent() > 0
                        && (fatigueKnockout(attacker, true)
                            || combat->knockedDown[index]);
                    for (const size_t body : {victimIndex, index})
                    {
                        if (combat->knockedDown[body] && !mCombat->knockedDown[body])
                            combat->bodyAction[body] = tick.value();
                        if (combat->knockedDown[body]) combat->hitRecoveryTicks[body] = 0;
                        else
                        {
                            combat->knockoutFrame[body] = 0;
                            combat->hitKnockdown[body] = false;
                        }
                    }
                    combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                    if (victim.getHealth().getCurrent() <= 0)
                        recordActorDeath(victimIndex, candidateCasterIdentity(index));
                    if (victimIndex < playersCount) actorHits.push_back({ActorId::fromValue(adjacent->mActor).value(),
                        PlayerId::fromValue(attack.target).value(),
                        CombatRevision::fromValue(tick.value()).value(),
                        CombatRevision::fromValue(tick.value()).value(), damage, stat,
                        contact && success, blocked, victim.getHealth().getCurrent() <= 0});
                }
                if (clip.snapshot().mPhase == MeleeAnimation::Phase::Complete)
                {
                    auto idle = mBinding.mNeighborMeleeSet[i](nullptr, "chop");
                    attack = {idle.identity(), {}, idle.snapshot(), 0, 0, 0, 0, false};
                }
            }
            }
        }
        if (combat) for (size_t i = 0; i < combat->neighborCasts.size(); ++i)
            if (auto& pending = combat->neighborCasts[i]; pending)
            {
                const size_t index = i + playersCount + 1;
                if (pending->life != victimLife(index).generation || victimLife(index).respawnTick
                    || combat->actors[index][8][2] <= 0 || combat->knockedDown[index]
                    || hasParalysis(timedEffects, index) || combat->hitRecoveryTicks[index]) pending.reset();
            }
        for (auto& body : dynamicActors.bodies)
            if (body.casting)
            {
                const auto index = npcVictim(body.collision.actor);
                const auto& cast = *body.casting;
                const auto target = cast.targetKind == uint64_t(MagicUseTargetKind::Actor) ? npcVictim(cast.target) : 0;
                if (!index || combat->actors[index][8][2] <= 0 || combat->knockedDown[index]
                    || hasParalysis(timedEffects, index) || combat->hitRecoveryTicks[index]
                    || (cast.phase < ActorCampaignCast::Released && cast.targetKind == uint64_t(MagicUseTargetKind::Actor)
                        && (!target || victimLife(target).generation != cast.targetLife || victimLife(target).respawnTick)))
                    body.casting.reset();
            }
        if (true)
            for (size_t index = 0; index < playersCount; ++index)
            {
                auto& value = combat->playerLives[index];
                if (combat->actors[index][8][2] <= 0 && !value.respawnTick)
                    recordActorDeath(index, {}); // Explicit environmental cause; never borrow an NPC life.
                if (!value.respawnTick) continue;
                const auto player = mBinding.mPlayers[index].value();
                combat->players[index].engagements.clear();
                combat->players[index].activeArrest.reset();
                combat->players[index].pickpocketTarget = 0;
                combat->players[index].pickpocketTargetLife = 0;
                for (auto& actorAi : combat->actorAi)
                {
                    if (actorAi.fleeTargetKind == 1 && actorAi.fleeTarget == player)
                    { actorAi.fleeTarget = 0; actorAi.fleeTargetKind = 0; actorAi.fleeUntil = 0; actorAi.fleeDestination = {}; }
                    if (actorAi.combatTargetKind == 1 && actorAi.combatTarget == player)
                    { actorAi.combatTarget = 0; actorAi.combatTargetKind = 0; actorAi.combatTargetLife = 0; }
                    if (auto* pp = actorAi.findPlayer(player))
                    {
                        pp->pursuing = false;
                        if (combat->players[index].bounty <= 0)
                            pp->alarmed = false;
                        pp->attackedBy = false;
                        pp->fightBoost = 0;
                        pp->friendlyHits = 0;
                    }
                }
                combat->swings[index].reset();
                combat->playerCasts[index].reset();
                for (auto& cast : combat->playerCasts)
                    if (cast && cast->targetKind == 1 && cast->target == player) cast.reset();
                if (casting && casting->targetKind == 1 && casting->target == player) casting.reset();
                for (auto& cast : combat->neighborCasts)
                    if (cast && cast->targetKind == 1 && cast->target == player) cast.reset();
                for (auto& body : dynamicActors.bodies)
                {
                    if (body.enemy.kind == 1 && body.enemy.id == player) body.enemy = {};
                    if (body.casting && body.casting->targetKind == 1 && body.casting->target == player) body.casting.reset();
                }
                if (combat->fleeTarget == player)
                { combat->fleeTarget = combat->fleeUntil = 0; combat->fleeDestination = {}; }
                if (target == player)
                { target = 0; contact = false; melee = mIdleMelee; }
                for (size_t i = 0; i < combat->neighborAttacks.size(); ++i)
                    if (combat->neighborAttacks[i].targetKind == 1
                        && combat->neighborAttacks[i].target == player)
                    {
                        const auto idle = mBinding.mNeighborMeleeSet.at(i)(nullptr, "chop");
                        combat->neighborAttacks[i] = {idle.identity(), {}, idle.snapshot(), 0, 0, 0, 0, false};
                    }
                combat->knockedDown[index] = false;
                combat->hitKnockdown[index] = false;
                combat->knockoutFrame[index] = 0;
                combat->hitRecoveryTicks[index] = 0;
                combat->bodyAction[index] = value.deaths.back().tick;
                combat->hitGroup[index] = 0;
                std::erase_if(projectiles, [&](const auto& flight) {
                    return (flight.casterKind == 1 && flight.caster == player)
                        || (flight.targetKind == 1 && flight.target == player);
                });
                std::erase_if(combat->arrows, [&](const auto& flight) {
                    return (flight.casterKind == 1 && flight.caster == player)
                        || (flight.targetKind == 1 && flight.target == player);
                });
                const auto previous = timedEffects;
                std::erase_if(timedEffects, [index](const auto& effect) { return effect.actor == index; });
                for (auto& effect : timedEffects) if (effect.beneficiary == index + 1) effect.beneficiary = 0;
                for (size_t recipient = 0; recipient < combat->actors.size(); ++recipient)
                    updateResources(recipient, previous, timedEffects, true);
                syncEquipmentMagic();
                std::erase_if(combat->conditions, [index](const auto& condition) { return condition.actor == index; });
                // Offline players remain dead. Authoritative ticks, not wall time or rest, own the deadline.
                const bool requested = respawnRequest && respawnRequest->first == mBinding.mPlayers[index]
                    && respawnRequest->second == value.generation;
                if (!mCombat->playerLives[index].respawnTick || (!requested && tick.value() < value.respawnTick)
                    || std::ranges::none_of(players.activeSessions(), [&](const auto& session) {
                        return session.playerId() == mBinding.mPlayers[index];
                    })) continue;
                if (value.generation == UINT32_MAX) throw std::invalid_argument("Player life generation exhausted");
                ++value.generation;
                value.bornTick = tick.value();
                value.respawnTick = 0;
                const auto previousStats = combat->actors[index];
                combat->actors[index] = value.spawnStats;
                if (!combat->players[index].werewolf)
                {
                    for (size_t s = 0; s < ESM::Attribute::Length; ++s)
                        combat->actors[index][s][0] = std::max(value.spawnStats[s][0], previousStats[s][0]);
                    for (size_t s = ESM::Attribute::Length + 3; s < ActorCampaignCombat::StatCount; ++s)
                    {
                        combat->actors[index][s][0] = std::max(value.spawnStats[s][0], previousStats[s][0]);
                        combat->actors[index][s][4] = previousStats[s][4];
                    }
                    combat->actors[index][8][0] = std::max(value.spawnStats[8][0], previousStats[8][0]);
                    combat->actors[index][8][2] = combat->actors[index][8][0];
                    const float magickaMult = mRuntime.mStore.get<ESM::GameSetting>().find("fPCbaseMagickaMult")->mValue.getFloat();
                    combat->actors[index][9][0] = combat->actors[index][1][0] * magickaMult;
                    combat->actors[index][9][2] = combat->actors[index][9][0];
                    combat->actors[index][10][0] = combat->actors[index][0][0] + combat->actors[index][2][0]
                        + combat->actors[index][3][0] + combat->actors[index][5][0];
                    combat->actors[index][10][2] = combat->actors[index][10][0];
                }
                if (combat->players[index].werewolf)
                {
                    auto revived = loadCombatStats(mRuntime.mStore, combat->actors[index], timedEffects, index, combatPlayers, true);
                    MWMechanics::applyWerewolfStats(revived, mRuntime.mStore);
                    saveCombatStats(combat->actors[index], revived, timedEffects, index);
                }
                combat->players[index].drawState = uint64_t(MWMechanics::DrawState::Nothing);
                combat->bodyAction[index] = tick.value();
                std::erase_if(relocations, [player](const auto& relocation) { return relocation.first.value() == player; });
                relocations.emplace_back(mBinding.mPlayers[index], *value.spawn);
                Misc::Rng::Generator rng{combat->rng};
                const auto beforeSources = timedEffects;
                reconcileConstants(candidateEquipmentValues(index), index, candidateCasterIdentity(index), tick.value(),
                    mRuntime.mStore, true, timedEffects, &rng, true,
                    true, true, true, true, false,
                    levitationEnabled, true, true, true, true, passiveResistance);
                reconcilePassiveActorEffects(mRuntime.ownerPtr(index), index, candidateCasterIdentity(index),
                    tick.value(), mRuntime.mStore, timedEffects, &rng, true,
                    true, true, false, levitationEnabled, true,
                    true, true, true, true);
                updateResources(index, beforeSources, timedEffects, true);
                combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                initializeConditions(index);
            }
        // Generalized Guard Pursuit, Mandatory Arrest Dialogue, and Resist-Arrest Escalation.
        if (combat)
        {
            for (const auto& ah : actorHits)
                if (ah.hit)
                    if (const auto pIdxOpt = findPlayerIndex(ah.targetPlayerId))
                        playerCombatInterrupted[*pIdxOpt] = true;

            // 1. Calm witnesses whose witnessed crimeId has been paid.
            for (size_t pIdx = 0; pIdx < playersCount && pIdx < combat->players.size(); ++pIdx)
            {
                const auto& pai = combat->players[pIdx];
                if (pai.paidCrimeId < 0) continue;
                const uint64_t pidVal = mBinding.mPlayers[pIdx].value();
                for (auto& ai : combat->actorAi)
                    if (auto* pp = ai.findPlayer(pidVal); pp && pp->crimeId >= 0 && pp->crimeId <= pai.paidCrimeId)
                    {
                        pp->pursuing = false;
                        pp->alarmed = false;
                        pp->attackedBy = false;
                        pp->fightBoost = 0;
                    }
            }

            // 2. Check active arrest interrupts (Decision A3: combat, disconnect, or guard death -> Resist Arrest).
            const auto currentNeighbors = step ? step->neighborSnapshots()
                : mBinding.mNavigatingActor->neighborSnapshots();
            for (size_t pIdx = 0; pIdx < playersCount && pIdx < combat->players.size(); ++pIdx)
            {
                auto& pai = combat->players[pIdx];
                if (!pai.activeArrest) continue;
                const PlayerId pid = mBinding.mPlayers[pIdx];
                const uint64_t guardPlacement = pai.activeArrest->guardPlacement;
                const bool online = std::ranges::any_of(players.activeSessions(),
                    [&](const auto& s) { return s.playerId() == pid; });
                const auto* pl = online ? sharedPlayer(pid) : nullptr;
                const auto gIt = std::ranges::find(combat->npcPlacements, guardPlacement);
                bool guardValid = false;
                if (gIt != combat->npcPlacements.end())
                {
                    const size_t gk = size_t(gIt - combat->npcPlacements.begin());
                    const size_t gIdx = playersCount + gk;
                    const bool gAlive = combat->actors[gIdx][8][2] > 0.f
                        && (gk == 0 ? (!life || !life->respawnTick)
                                    : (gk - 1 < neighborLives.size() && !neighborLives[gk - 1].respawnTick));
                    const auto gSnap = gk == 0 ? after
                        : (gk - 1 < currentNeighbors.size() ? currentNeighbors[gk - 1] : before);
                    guardValid = gAlive && pl && sharesGameplayArea(pl->transform().cell(), actorCell(gSnap));
                }
                if (!online || !pl || combat->actors[pIdx][8][2] <= 0.f || playerCombatInterrupted[pIdx] || !guardValid)
                    escalateGuardsForResistArrest(pIdx, guardPlacement);
            }

            // 3. Scan ALL active living guards (generalized across all ESMs via class == "guard").
            const auto guardThresholds = MWMechanics::crimeGuardThresholds(mRuntime.mStore.get<ESM::GameSetting>());
            for (size_t k = 0; k < combat->npcPlacements.size() && k < combat->actorAi.size(); ++k)
            {
                const size_t gIdx = playersCount + k;
                if (!npcAreaActive(gIdx) || combat->actors[gIdx][8][2] <= 0.f
                    || combat->knockedDown[gIdx] || hasParalysis(timedEffects, gIdx))
                    continue;
                if (k == 0 ? (life && life->respawnTick)
                           : (k - 1 >= neighborLives.size() || neighborLives[k - 1].respawnTick))
                    continue;
                const auto baseRef = mRuntime.ownerPtr(combatOwner(gIdx)).getCellRef().getRefId();
                if (!isGuardRef(mRuntime.mStore, baseRef)) continue;
                const uint64_t guardPlacement = combat->npcPlacements[k];
                const uint64_t guardLife = k == 0 ? (life ? life->generation : 1) : neighborLives[k - 1].generation;
                const auto gSnap = k == 0 ? after
                    : (k - 1 < currentNeighbors.size() ? currentNeighbors[k - 1] : before);
                auto& gAi = combat->actorAi[k];

                for (const auto& session : players.activeSessions())
                {
                    const auto pIdxOpt = findPlayerIndex(session.playerId());
                    if (!pIdxOpt) continue;
                    const size_t pIdx = *pIdxOpt;
                    const auto* pl = sharedPlayer(session.playerId());
                    if (!pl || combat->actors[pIdx][8][2] <= 0.f
                        || !sharesGameplayArea(pl->transform().cell(), actorCell(gSnap)))
                        continue;
                    auto& pai = combat->players[pIdx];
                    const uint64_t pidVal = session.playerId().value();
                    if (pai.bounty <= 0)
                    {
                        if (auto* pp = gAi.findPlayer(pidVal))
                        {
                            pp->pursuing = false;
                            pp->alarmed = false;
                        }
                        continue;
                    }
                    const auto pPos = pl->transform().position();
                    const std::array<float, 3> pWorld{ float(double(pPos.x()) / 1024),
                        float(double(pPos.y()) / 1024), float(double(pPos.z()) / 1024) };
                    const float dx = pWorld[0] - gSnap.mPosition[0];
                    const float dy = pWorld[1] - gSnap.mPosition[1];
                    const float dz = pWorld[2] - gSnap.mPosition[2];
                    const float horizSq = dx * dx + dy * dy;
                    if (horizSq > 2048.f * 2048.f) continue;
                    if (!sceneForIndex(gIdx).lineOfSight(
                            { gSnap.mPosition[0], gSnap.mPosition[1], gSnap.mPosition[2] + 110.f },
                            { pWorld[0], pWorld[1], pWorld[2] + 110.f }))
                        continue;
                    if (!npcDetects(pIdx, gIdx, gSnap)) continue;

                    auto& pp = gAi.ensurePlayer(pidVal);
                    const bool alreadyHostile = pp.attackedBy
                        || std::ranges::any_of(pai.engagements, [&](const auto& e) { return e.witness == guardPlacement; });
                    if (pai.bounty >= guardThresholds.killThreshold)
                    {
                        // Death warrant (bounty >= 5000): kill on sight!
                        pp.pursuing = false;
                        pp.attackedBy = true;
                        pp.fightBoost = std::max(pp.fightBoost, std::max(0, 100 - gAi.fight));
                        if (!alreadyHostile && pai.engagements.size() < 128)
                            pai.engagements.insert(std::lower_bound(pai.engagements.begin(), pai.engagements.end(),
                                guardPlacement, [](const auto& e, uint64_t id) { return e.witness < id; }),
                                { guardPlacement, tick.value(), 100 });
                        emitVoiceCue(gIdx, gSnap, "Attack", 0, 120);
                    }
                    else if (!alreadyHostile && !pai.activeArrest.has_value()
                        && (pai.bounty >= guardThresholds.arrestThreshold || pp.alarmed))
                    {
                        if (horizSq <= 100.f * 100.f && std::abs(dz) <= 100.f)
                        {
                            // Arrived within arrest reach: lock offender movement and force stock arrest greeting!
                            pp.pursuing = false;
                            pp.alarmed = true;
                            pai.activeArrest = ActiveArrestSession{ guardPlacement, guardLife, tick.value(), pai.bounty, true };
                            activeDialogues[pidVal] = ActiveDialogue{ guardPlacement, guardLife, tick.value() };
                            pendingForcedGreetings.push_back({ pIdx, gIdx, true });
                            emitVoiceCue(gIdx, gSnap, "Hello", 30, 90);
                        }
                        else
                        {
                            pp.pursuing = true;
                        }
                    }
                }
            }

            // 4. Evaluate forced greetings (Guard Arrest + scripted ForceGreeting) via PersonalScripts.
            if (!pendingForcedGreetings.empty() && hasPersonalDialogue()
                && mBinding.mPersonalScripts->stockDialogue() && world && world->time().daysPassed
                && *world->time().daysPassed <= INT32_MAX)
            {
                const MWScript::DialogueState::Stamp journalStamp{
                    int(*world->time().daysPassed), int(world->time().month), int(world->time().day) };
                const std::vector<ESM::Global> calGlobals = canonicalCalendarGlobals(world);
                const auto dCounts = currentDeathCounts(&*combat, life ? &*life : nullptr, neighborLives);
                PersonalScripts::State workingState = dialogue ? dialogue->state : *mPersonalScriptState;
                bool anyForcedCommitted = false;

                for (const auto& fg : pendingForcedGreetings)
                {
                    if (fg.playerIdx >= playersCount || fg.npcIdx < playersCount || fg.npcIdx >= combat->actors.size())
                        continue;
                    const PlayerId pid = mBinding.mPlayers[fg.playerIdx];
                    const auto sessionIt = std::ranges::find_if(players.activeSessions(),
                        [&](const auto& s) { return s.playerId() == pid; });
                    const auto* pl = sharedPlayer(pid);
                    if (sessionIt == players.activeSessions().end() || !pl || !mBinding.mCharacters[fg.playerIdx])
                        continue;
                    const size_t gk = fg.npcIdx - playersCount;
                    const uint64_t speakerPlacement = combat->npcPlacements.at(gk);
                    const uint64_t speakerLife = gk == 0 ? (life ? life->generation : 1) : neighborLives.at(gk - 1).generation;
                    const auto gSnap = gk == 0 ? after
                        : (gk - 1 < currentNeighbors.size() ? currentNeighbors[gk - 1] : before);
                    const auto ownerIt = std::ranges::find(mBinding.mContainers, speakerPlacement,
                        [](const auto& c) { return c.mId.value(); });
                    if (ownerIt == mBinding.mContainers.end()) continue;
                    const auto ptr = mRuntime.mContainers.at(size_t(ownerIt - mBinding.mContainers.begin()))->mReference->getPtr();
                    if (!ptr.hasLiveReference() || ptr.getType() != ESM::NPC::sRecordId) continue;

                    const auto stockInst = std::ranges::find_if(workingState, [&](const auto& st) {
                        return st.last.character == pid.value() && st.last.story == StockDialogueStory;
                    });
                    if (stockInst == workingState.end()) continue;
                    const auto engineCell = mBinding.mEngineCells.find(pl->transform().cell());
                    if (engineCell == mBinding.mEngineCells.end()) continue;
                    ESM::Cell fallbackCell; fallbackCell.blank();
                    if (const auto* ext = engineCell->second.getIf<ESM::ESM3ExteriorCellRefId>())
                    { fallbackCell.mData.mX = ext->getX(); fallbackCell.mData.mY = ext->getY(); fallbackCell.mId = engineCell->second; }
                    const auto* cellRec = mRuntime.mStore.get<ESM::Cell>().search(engineCell->second);
                    const MWWorld::Cell mwCell(cellRec ? *cellRec : fallbackCell);

                    MWWorld::ManualRef source(mRuntime.mStore, ptr.getCellRef().getRefId());
                    source.getPtr().getCellRef() = ptr.getCellRef();
                    auto srcPose = ptr.getRefData().getPosition();
                    std::copy(gSnap.mPosition.begin(), gSnap.mPosition.end(), srcPose.pos);
                    srcPose.rot[2] = gSnap.mYaw;
                    source.getPtr().getRefData().setPosition(srcPose);
                    auto pPose = mRuntime.mActors[fg.playerIdx]->getPtr().getRefData().getPosition();
                    const auto plPos = pl->transform().position();
                    pPose.pos[0] = float(double(plPos.x()) / 1024);
                    pPose.pos[1] = float(double(plPos.y()) / 1024);
                    pPose.pos[2] = float(double(plPos.z()) / 1024);
                    mRuntime.mActors[fg.playerIdx]->getPtr().getRefData().setPosition(pPose);

                    struct ForcedResolver final : MWScript::ReferenceResolver
                    {
                        MWScript::ExecutionContext expected;
                        MWWorld::Ptr ptr, player;
                        MWWorld::Ptr resolve(const MWScript::ExecutionContext& exec, const ESM::RefId& id, bool) const override
                        {
                            if (exec != expected || (!id.empty() && id != ptr.getCellRef().getRefId() && id != ESM::RefId::stringRefId("player")))
                                throw std::invalid_argument("Unadmitted forced dialogue reference");
                            return id == ESM::RefId::stringRefId("player") ? player : ptr;
                        }
                    } forcedResolver;
                    forcedResolver.ptr = source.getPtr();
                    forcedResolver.player = mRuntime.mActors[fg.playerIdx]->getPtr();
                    forcedResolver.expected = stockInst->last;
                    ++forcedResolver.expected.invocation;
                    forcedResolver.expected.causalEvent = stockInst->eventCursor + 1;
                    forcedResolver.expected.sourceReference = speakerPlacement;
                    forcedResolver.expected.sourceLife = speakerLife;

                    auto pStats = loadCombatStats(mRuntime.mStore, combat->actors[fg.playerIdx], timedEffects, fg.playerIdx, combatPlayers);
                    const auto& pBody = *forcedResolver.player.get<ESM::NPC>()->mBase;
                    pStats.setLevel(pBody.mNpdt.mLevel);
                    pStats.setReputation(pBody.mNpdt.mReputation);
                    pStats.setBounty(combat->players[fg.playerIdx].bounty);
                    pStats.setDrawState(static_cast<MWMechanics::DrawState>(combat->players[fg.playerIdx].drawState));
                    for (const auto& fac : combat->players[fg.playerIdx].factions)
                    {
                        pStats.joinFaction(fac.id);
                        pStats.setFactionRank(fac.id, fac.rank, mRuntime.mStore);
                        if (fac.expelled) pStats.expell(fac.id, false);
                    }
                    auto gStats = loadCombatStats(mRuntime.mStore, combat->actors[fg.npcIdx], timedEffects, fg.npcIdx);
                    const auto& gBase = *ptr.get<ESM::NPC>()->mBase;
                    gStats.setLevel(gBase.mNpdt.mLevel);
                    gStats.setReputation(gBase.mNpdt.mReputation);
                    PersonalScripts::SpeakerAiContext gAiCtx;
                    const auto& gAi = combat->actorAi[gk];
                    gAiCtx.hello = effectiveHello(gAi);
                    gAiCtx.fight = effectiveFight(gAi, pid.value());
                    gAiCtx.flee = effectiveFlee(gAi);
                    gAiCtx.alarm = effectiveAlarm(gAi);
                    gAiCtx.attacked = gAi.attacked;
                    gAiCtx.shouldAttack = gAiCtx.fight >= 100;
                    int gBaseDisp = gBase.mNpdt.mDisposition;
                    const auto* gpp = gAi.findPlayer(pid.value());
                    if (gpp)
                        gBaseDisp = std::clamp(gBaseDisp + gpp->dispositionDelta + gpp->tempDisposition, 0, 100);
                    gStats.setAiSetting(MWMechanics::AiSetting::Hello, gAiCtx.hello);
                    gStats.setAiSetting(MWMechanics::AiSetting::Fight, gAiCtx.fight);
                    gStats.setAiSetting(MWMechanics::AiSetting::Flee, gAiCtx.flee);
                    gStats.setAiSetting(MWMechanics::AiSetting::Alarm, gAiCtx.alarm);
                    gStats.setAlarmed(combat->players[fg.playerIdx].bounty > 0
                        && (fg.lockMovement || (gpp && (gpp->alarmed || gpp->pursuing))));
                    gStats.setAttacked(gAi.attacked);
                    gStats.setBaseDisposition(gBaseDisp);

                    const auto pInv = extractPersonalPlayerItems(mRuntime.installedValues(fg.playerIdx), mRuntime.mStore, {}, pid.value());
                    int playerGold = 0;
                    for (const auto& bal : pInv)
                        if (bal.item == MWWorld::ContainerStore::sGoldId) playerGold += bal.count;
                    std::optional<int> clothMod;
                    if (const auto* invStore = mRuntime.inventoryStorage(fg.playerIdx))
                        clothMod = MWDialogue::Filter::clothingModifier(*invStore);
                    std::optional<std::string_view> customClass;
                    if (const auto* cc = std::get_if<CustomClassDefinition>(&*mBinding.mCharacters[fg.playerIdx]->characterClass()))
                        customClass = cc->name;

                    // Synthesize the 5 crime globals + greeting globals for stock guard evaluation.
                    std::vector<ESM::Global> roGlobals = calGlobals;
                    const int bountyVal = combat->players[fg.playerIdx].bounty;
                    const auto* dGmst = mRuntime.mStore.get<ESM::GameSetting>().search("fCrimeGoldDiscountMult");
                    const auto* tGmst = mRuntime.mStore.get<ESM::GameSetting>().search("fCrimeGoldTurnInMult");
                    int cDisc = int(bountyVal * (dGmst ? dGmst->mValue.getFloat() : 0.5f));
                    int cTurn = int(bountyVal * (tGmst ? tGmst->mValue.getFloat() : 0.5f));
                    if (bountyVal > 0) { cDisc = std::max(1, cDisc); cTurn = std::max(1, cTurn); }
                    const auto addG = [&](const char* name, ESM::VarType vt, int val) {
                        const auto gid = ESM::RefId::stringRefId(name);
                        if (std::ranges::find(roGlobals, gid, &ESM::Global::mId) != roGlobals.end()) return;
                        ESM::Global g;
                        if (const auto* ex = mRuntime.mStore.get<ESM::Global>().search(gid)) g = *ex;
                        else { g.blank(); g.mId = gid; g.mValue.setType(vt); }
                        g.mValue.setInteger(val);
                        roGlobals.push_back(std::move(g));
                    };
                    addG("PCHasCrimeGold", ESM::VT_Short, (bountyVal <= playerGold) ? 1 : 0);
                    addG("CrimeGoldDiscount", ESM::VT_Long, cDisc);
                    addG("PCHasGoldDiscount", ESM::VT_Short, (cDisc <= playerGold) ? 1 : 0);
                    addG("CrimeGoldTurnIn", ESM::VT_Long, cTurn);
                    addG("PCHasTurnIn", ESM::VT_Short, (cTurn <= playerGold) ? 1 : 0);
                    addG("CharGenState", ESM::VT_Short, -1);
                    const auto defIt = std::ranges::find_if(mBinding.mPersonalScripts->definitions(), [&](const auto& d) {
                        return d.character == pid.value() && d.story == StockDialogueStory;
                    });
                    if (defIt != mBinding.mPersonalScripts->definitions().end())
                        for (const auto& rec : defIt->dialogues)
                            if (rec.mType == ESM::Dialogue::Greeting)
                                for (const auto& info : rec.mInfo)
                                    if (MWDialogue::Filter::matchesActor(forcedResolver.ptr, info))
                                        for (const auto& sel : info.mSelects)
                                            if (sel.mFunction == ESM::DialogueCondition::Function_Global)
                                            {
                                                const auto gid = ESM::RefId::stringRefId(sel.mVariable);
                                                if (std::ranges::find(roGlobals, gid, &ESM::Global::mId) != roGlobals.end()) continue;
                                                if (const auto* g = mRuntime.mStore.get<ESM::Global>().search(gid); g && roGlobals.size() < 1024)
                                                    roGlobals.push_back(*g);
                                            }
                    try
                    {
                        const DialogueIntent forcedReq{ StockDialogueStory, speakerPlacement, speakerLife,
                            stockInst->dialogueRevision, std::string(StockDialogueGreeting), -1 };
                        auto prep = mBinding.mPersonalScripts->prepareIntent(workingState, pid.value(),
                            tick.value(), forcedReq, mwCell.getCellName(mRuntime.mStore), mRuntime.mStore,
                            forcedResolver, 4, &pStats, customClass, &gStats, journalStamp,
                            std::span<const PersonalScripts::ItemBalance>(pInv), {}, clothMod, roGlobals,
                            {}, dCounts, std::nullopt, true, gAiCtx);
                        if (prep.result.outcome == SharedWorldScript::Outcome::Committed && prep.result.executed)
                        {
                            workingState = std::move(prep.state);
                            anyForcedCommitted = true;
                            const auto newInst = std::ranges::find_if(workingState, [&](const auto& st) {
                                return st.last.character == pid.value() && st.last.story == StockDialogueStory;
                            });
                            bool startedCombat = false;
                            for (const auto& m : prep.worldAiMutations)
                                if (m.kind == PersonalScripts::WorldAiMutation::Kind::StartCombat)
                                {
                                    startedCombat = true;
                                    escalateGuardsForResistArrest(fg.playerIdx, speakerPlacement);
                                }
                            if (startedCombat || prep.goodbye)
                                combat->players[fg.playerIdx].activeArrest.reset();
                            ReliablePersonalDialogue out{ sessionIt->sessionId(), sessionIt->sessionGeneration(),
                                ServerTick::initial(), CanonicalRevision::initial() };
                            out.story = StockDialogueStory;
                            out.revision = newInst != workingState.end() ? newInst->dialogueRevision : (forcedReq.revision + 1);
                            out.speaker = speakerPlacement;
                            out.life = speakerLife;
                            out.response = std::move(prep.response);
                            out.messages = std::move(prep.result.presentation);
                            out.goodbye = prep.goodbye;
                            out.forceOpen = true;
                            out.lockMovement = fg.lockMovement && !prep.goodbye && !startedCombat;
                            out.speakerDisposition = MWMechanics::derivedDisposition(
                                gBase, gStats, pBody, pStats, mRuntime.mStore.get<ESM::GameSetting>(),
                                [&](const ESM::RefId& from, const ESM::RefId& to) {
                                    const auto* f = mRuntime.mStore.get<ESM::Faction>().search(from);
                                    if (!f) return 0;
                                    const auto it = f->mReactions.find(to);
                                    return it == f->mReactions.end() ? 0 : it->second;
                                });
                            tickForcedDialogues.push_back(std::move(out));
                        }
                    }
                    catch (const std::exception&) {}
                }
                if (anyForcedCommitted)
                    forcedDialogueState = std::move(workingState);
            }
        }
        flushEquipmentWear();
        syncEquipmentMagic();
        if (equipmentValues && combat)
        {
            for (unsigned pass = 0; pass < 16; ++pass)
            {
                const auto previous = timedEffects;
                Misc::Rng::Generator rng{combat->rng};
                for (size_t index = 0; index < combat->actors.size(); ++index)
                {
                    if (index < playersCount && ((!mBinding.mCharacters[index])
                        || (combat->actors[index][8][2] <= 0))) continue;
                    const auto ptr = mRuntime.ownerPtr(combatOwner(index));
                    const bool npc = ptr.getClass().isNpc();
                    if (reconcileConstants(candidateEquipmentValues(combatOwner(index)), index, candidateCasterIdentity(index),
                            tick.value(), mRuntime.mStore, true, timedEffects, &rng,
                            true, true, true,
                            true, npc, !npc && ptr.get<ESM::Creature>()->mBase->mData.mType == ESM::Creature::Undead,
                            levitationEnabled, true, true, true, true, passiveResistance))
                        updateResources(index, previous, timedEffects, true);
                }
                combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
                syncEquipmentMagic();
                if (timedEffects == previous) break;
                if (pass == 15) throw std::invalid_argument("Bound equipment constant lifecycle did not converge");
            }
        }
        processPassiveSources();
        if (combat)
            for (size_t index = 0; index < combat->actors.size(); ++index)
                if (combat->actors[index][8][2] <= 0)
                {
                    combat->knockedDown[index] = false;
                    combat->hitKnockdown[index] = false;
                    combat->knockoutFrame[index] = 0;
                    combat->hitRecoveryTicks[index] = 0;
                }
        if (mBinding.mPersonalScripts && combat)
        {
            if (const auto* pState = personalState(nullptr))
            {
                for (size_t index = playersCount; index < combat->actors.size(); ++index)
                {
                    const auto& currentLife = index == playersCount ? *life : neighborLives.at(index - (playersCount + 1));
                    const auto& previousLife = index == playersCount ? *mLife : mNeighborLives.at(index - (playersCount + 1));
                    if (!currentLife.respawnTick || previousLife.respawnTick
                        || currentLife.generation != previousLife.generation || currentLife.deaths.empty())
                        continue;
                    const auto& death = currentLife.deaths.back();
                    if (death.killerKind != 1) continue;
                    std::vector<std::pair<uint64_t, uint64_t>> killerParties;
                    for (const auto& s : *pState)
                        if (s.last.character == death.killer && s.party.partyId && !s.party.suspended)
                            killerParties.emplace_back(s.last.story, s.party.partyId);
                    if (killerParties.empty()) continue;
                    const size_t killerIdx = actor(PlayerId::fromValue(death.killer).value());
                    const auto killerValues = candidateEquipmentValues(killerIdx);
                    const auto rightSlot = killerValues.mSlots[MWWorld::InventoryStore::Slot_CarriedRight];
                    const ESM::Weapon* weapon = nullptr;
                    if (rightSlot.isSet())
                    {
                        const auto wObj = std::ranges::find(
                            killerValues.mObjects, rightSlot, [](const auto& o) { return o.mRef.mRefNum; });
                        if (wObj != killerValues.mObjects.end() && wObj->mRef.mCount > 0)
                            weapon = mRuntime.mStore.get<ESM::Weapon>().search(wObj->mRef.mRefID);
                    }
                    const auto skillId
                        = weapon ? MWMechanics::getWeaponType(weapon->mData.mType)->mSkill : ESM::Skill::HandToHand;
                    const int skillIndex = ESM::Skill::refIdToIndex(skillId);
                    if (skillIndex < 0 || skillIndex >= ESM::Skill::Length) continue;
                    for (size_t pIdx = 0; pIdx < mBinding.mPlayers.size(); ++pIdx)
                    {
                        const auto pid = mBinding.mPlayers[pIdx];
                        if (combat->actors[pIdx][8][2] <= 0
                            || std::ranges::none_of(inputPlayers.activeSessions(),
                                [&](const auto& session) { return session.playerId() == pid; }))
                            continue;
                        const bool isMember = pid.value() == death.killer
                            || std::ranges::any_of(*pState, [&](const auto& ps) {
                                   return ps.last.character == pid.value() && !ps.party.suspended
                                       && std::ranges::any_of(killerParties, [&](const auto& kp) {
                                              return ps.last.story == kp.first && ps.party.partyId == kp.second;
                                          });
                               });
                        if (isMember)
                            awardSkillUse(pIdx, skillId, 1.f);
                    }
                }
            }
        }
        struct SoulCapture { size_t owner; ESM::RefId soul; int value; };
        std::vector<std::vector<SoulCapture>> soulCaptures;
        if (combat)
        {
            for (size_t index = playersCount; index < combat->actors.size(); ++index)
            {
                const auto& currentLife = index == playersCount ? *life : neighborLives.at(index - (playersCount + 1));
                const auto& previousLife = index == playersCount ? *mLife : mNeighborLives.at(index - (playersCount + 1));
                if (!currentLife.respawnTick || previousLife.respawnTick || currentLife.generation != previousLife.generation) continue;
                const auto creature = mRuntime.ownerPtr(combatOwner(index));
                if (creature.getType() != ESM::Creature::sRecordId) continue;
                std::vector<SoulCapture> candidates;
                for (const auto& effect : timedEffects)
                {
                    if (effect.actor != index || effect.effectIndex != uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Soultrap))
                        || effect.magnitude <= 0 || effect.expiresTick <= tick.value()) continue;
                    size_t caster = SIZE_MAX;
                    if (effect.casterKind == 1)
                    {
                        const auto found = std::ranges::find_if(mBinding.mPlayers, [&](auto player) { return player.value() == effect.caster; });
                        if (found != mBinding.mPlayers.end()
                            && effect.casterLife == combat->playerLives[size_t(found - mBinding.mPlayers.begin())].generation
                            && combat->actors[size_t(found - mBinding.mPlayers.begin())][8][2] > 0)
                            caster = size_t(found - mBinding.mPlayers.begin());
                    }
                    else
                        for (size_t at = playersCount; at < combat->actors.size(); ++at)
                            if ((at == playersCount ? before.mActor : combat->npcPlacements.at(at - playersCount)) == effect.caster
                                && (at == playersCount ? life->generation : neighborLives.at(at - (playersCount + 1)).generation) == effect.casterLife) caster = at;
                    if (caster == SIZE_MAX) continue;
                    candidates.push_back({combatOwner(caster), creature.getCellRef().getRefId(),
                        creature.get<ESM::Creature>()->mBase->mData.mSoul});
                }
                if (!candidates.empty()) soulCaptures.push_back(std::move(candidates));
            }
        }
        std::unique_ptr<EquipmentRuntime::PreparedProjectileLoot> loot;
        if (!wear.empty() || !charges.empty() || !recoveries.empty() || !soulCaptures.empty() || equipmentValues)
        {
            EquipmentSessionValues stagedValues;
            wornCore = stagedWeaponCore(wear, command.get(), charges, respawn.get(), recoveries,
                (recoveries.empty() && soulCaptures.empty() && !equipmentValues) ? nullptr : &stagedValues,
                equipmentValues ? &*equipmentValues : nullptr);
            bool capturedSoul = false;
            for (const auto& candidates : soulCaptures)
                for (const auto& capture : candidates)
                    if (mRuntime.stageSoulCapture(stagedValues, capture.owner, capture.soul, capture.value))
                    { capturedSoul = true; break; }
            if (capturedSoul)
            {
                if (stagedValues.mRevision == UINT64_MAX) throw std::invalid_argument("Soul capture revision exhausted");
                ++stagedValues.mRevision;
                mRuntime.encodeSession(stagedValues, wornCore);
            }
            if (!recoveries.empty() || capturedSoul || equipmentValues)
            {
                if (dynamic_cast<const WorldTransaction*>(command.get()))
                    throw std::invalid_argument("Projectile recovery cannot share a world transfer tick");
                std::vector<size_t> owners;
                owners.reserve(mRuntime.ownerCount());
                for (size_t owner = 0; owner < mRuntime.ownerCount(); ++owner) owners.push_back(owner);
                loot = mRuntime.prepareProjectileLoot(stagedValues, owners);
            }
        }
        std::unique_ptr<InventoryServiceBinding> membership;
        std::shared_ptr<InteriorActorScene> memberScene = worldScene;
        auto memberBaselines = mNeighborRespawnInventory;
        if (combat)
        {
            auto actors = dynamicActors;
            const auto actorIdentity = [&](size_t index) -> ActorCasterIdentity {
                if (index < playersCount) return {mBinding.mPlayers[index].value(), 1, combat->playerLives[index].generation};
                return {combat->npcPlacements.at(index - playersCount), 2,
                    index == playersCount ? life->generation : neighborLives.at(index - (playersCount + 1)).generation};
            };
            const auto sourceIdentity = [&](const ActorCampaignTimedEffect& effect) {
                return SummonSourceIdentity{actorIdentity(size_t(effect.actor)),
                    {effect.caster, effect.casterKind, effect.casterLife}, effect.source,
                    effect.sourceKind, effect.startTick, effect.ordinal, effect.effectIndex};
            };
            const auto sourceActive = [&](const SummonSourceIdentity& source) {
                return std::ranges::any_of(timedEffects, [&](const auto& effect) {
                    return effect.magnitude > 0.f
                        && MWMechanics::isSummoningEffect(ESM::MagicEffect::indexToRefId(int(effect.effectIndex)))
                        && sourceIdentity(effect) == source;
                });
            };
            const auto living = [&](ActorCasterIdentity owner) {
                for (size_t index = 0; index < combat->actors.size(); ++index)
                    if (actorIdentity(index) == owner) return combat->actors[index][8][2] > 0;
                return false;
            };
            const auto removed = actors.ownership.stageCleanup(sourceActive, living, [&](uint64_t id) {
                const auto at = std::ranges::find(combat->npcPlacements, id);
                return at == combat->npcPlacements.end() || combat->actors[size_t(at - combat->npcPlacements.begin()) + playersCount][8][2] <= 0;
            });
            for (const auto& entry : mBinding.mDynamicActors.ownership.entries)
                if (std::ranges::find(removed, entry.actor) != removed.end())
                    std::erase_if(timedEffects, [&](auto& effect) {
                        if (!MWMechanics::isSummoningEffect(ESM::MagicEffect::indexToRefId(int(effect.effectIndex)))
                            || sourceIdentity(effect) != entry.source) return false;
                        if (effect.sourceKind == 3 || effect.sourceKind == 5)
                        {
                            effect.magnitude = 0.f;
                            return false;
                        }
                        return true;
                    });
            std::erase_if(actors.bodies, [&](const auto& body) {
                return std::ranges::find(removed, body.collision.actor) != removed.end();
            });
            for (auto& body : actors.bodies)
            {
                if (body.enemy.id && !living(body.enemy)) body.enemy = {};
                if (body.casting && body.casting->targetKind && !living({body.casting->target,
                    body.casting->targetKind, body.casting->targetLife})) body.casting.reset();
            }
            // Snapshot sources: a summon cannot cast recursively in its creation tick.
            const auto sources = timedEffects;
            bool anyNewSummon = false;
            for (const auto& effect : sources)
            {
                const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
                if (effect.magnitude <= 0.f || !MWMechanics::isSummoningEffect(id) || !living(actorIdentity(size_t(effect.actor)))) continue;
                const auto source = sourceIdentity(effect);
                if (actors.ownership.find(source)) continue;
                if (!MWMechanics::getSummonedCreature(id, mRuntime.mStore).empty())
                { anyNewSummon = true; break; }
            }
            const bool mayChangeMembership = !removed.empty() || anyNewSummon || !mBinding.mDynamicActors.bodies.empty();
            EquipmentSessionValues values;
            std::map<uint64_t, PlainEquipmentValues> inventories;
            if (!removed.empty() || anyNewSummon)
            {
                (void)stagedWeaponCore(wear, command.get(), charges, respawn.get(), recoveries, &values,
                    equipmentValues ? &*equipmentValues : nullptr, false);
                // Keep the already-composed soul/equipment image when one exists.
                if (loot)
                    for (size_t owner = 0; owner < mRuntime.ownerCount(); ++owner)
                        (owner < playersCount ? values.mActors[owner] : values.mContainers[owner - playersCount]) = loot->values(owner);
                auto counter = sessionLastGenerated(values, mWorld.getLastGeneratedRefNum());
                for (size_t i = 0; i < mBinding.mDynamicActors.bodies.size(); ++i)
                    inventories.emplace(mBinding.mDynamicActors.bodies[i].collision.actor,
                        values.mContainers.at(mBinding.mStaticContainers + i));
                if (anyNewSummon)
                for (const auto& effect : sources)
                {
                    const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
                    if (effect.magnitude <= 0.f || !MWMechanics::isSummoningEffect(id) || !living(actorIdentity(size_t(effect.actor)))) continue;
                    const auto source = sourceIdentity(effect);
                    if (actors.ownership.find(source)) continue;
                    const auto record = MWMechanics::getSummonedCreature(id, mRuntime.mStore);
                    if (record.empty()) continue;
                    actors.ownership.stageSpawn(source, record, [&](uint64_t actor, ESM::RefId selected, ActorCasterIdentity) {
                        uint64_t created = 0;
                        MWMechanics::createSummon<uint64_t>(selected, [&](ESM::RefId base, uint64_t& result) {
                            auto random = combat->rng;
                            auto inventory = mRuntime.stageActorInventory(base, counter, random);
                            std::array<float, 3> origin{};
                            float yaw = 0;
                            if (effect.actor < playersCount)
                            {
                                const auto* player = sharedPlayer(mBinding.mPlayers[effect.actor]);
                                if (!player || (true ? !worldDomain(player->transform().cell())
                                    : player->transform().cell() != actorCell(before)))
                                    throw std::invalid_argument("Summon owner outside bound actor processing cell");
                                const auto& p = player->transform().position();
                                origin = {float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024)};
                                yaw = -float(double(std::bit_cast<int32_t>(player->transform().orientation().z().value())) * (2.0 * std::numbers::pi / 4294967296.0));
                            }
                            else
                            {
                                const auto frame = effect.actor == playersCount ? (step ? step->snapshot() : before)
                                    : step ? step->neighborSnapshots().at(effect.actor - (playersCount + 1))
                                        : mBinding.mNavigatingActor->neighborSnapshots().at(effect.actor - (playersCount + 1));
                                origin = frame.mPosition; yaw = frame.mYaw;
                            }
                            const auto point = MWMechanics::summonSpawnPoint(osg::Vec3f(origin[0], origin[1], origin[2]),
                                yaw, 0, 120.f, true, [&](const osg::Vec3f& to, const osg::Vec3f& from) {
                                    return sceneForIndex(size_t(effect.actor)).lineOfSight(
                                        {from.x(), from.y(), from.z()}, {to.x(), to.y(), to.z()});
                                });
                            DynamicActorSet::Body body{{actor, base, {point.x(), point.y(), point.z()}, yaw}, inventory.mActor};
                            body.collision.cell = mBinding.mEngineCells.at(effect.actor < playersCount
                                ? sharedPlayer(mBinding.mPlayers[size_t(effect.actor)])->transform().cell()
                                : actorCell(effect.actor == playersCount ? before : committedNeighbors.at(size_t(effect.actor) - (playersCount + 1))));
                            // Validate collision/animation resources before remembering a successful body.
                            std::vector<DynamicActorBody> collision;
                            for (const auto& prior : actors.bodies) collision.push_back(prior.collision);
                            collision.push_back(body.collision);
                            auto validation = mBinding.mCreateActorSet(collision);
                            validation->replaceWorld(collisionWorld(worldTransfer ? &worldTransfer->prepared : nullptr));
                            const auto hitResources = validation->bindHitAnimations(base, true);
                            std::istringstream animation(hitResources.resourceIdentity);
                            body.animationResources = Files::getHash("native-summon-animation", animation);
                            validation->validateActorAnimations(base);
                            const auto* creature = mRuntime.mStore.get<ESM::Creature>().search(base);
                            const auto& spells = creature ? creature->mSpells : mRuntime.mStore.get<ESM::NPC>().find(base)->mSpells;
                            if (std::ranges::any_of(spells.mList, [&](auto id) {
                                const auto* spell = mRuntime.mStore.get<ESM::Spell>().search(id);
                                return spell && (spell->mData.mType == ESM::Spell::ST_Spell || spell->mData.mType == ESM::Spell::ST_Power);
                            })) (void)validation->bindCastAnimations(base);
                            for (const auto& item : inventory.mObjects)
                                if (const auto* weapon = mRuntime.mStore.get<ESM::Weapon>().search(item.mRef.mRefID))
                                {
                                    const auto type = MWMechanics::getWeaponType(weapon->mData.mType)->mWeaponClass;
                                    if (type == ESM::WeaponType::Melee)
                                        for (const auto mode : {"chop", "slash", "thrust"}) (void)validation->bindWeaponMeleeAnimation(base, weapon, mode);
                                    else if (type == ESM::WeaponType::Ranged || type == ESM::WeaponType::Thrown)
                                        (void)validation->bindWeaponMeleeAnimation(base, weapon, "shoot");
                                }
                            actors.collisionResources = DynamicActorSet::resources(*validation);
                            actors.bodies.push_back(body);
                            inventories.emplace(actor, std::move(inventory));
                            counter = inventories.at(actor).mLastGenerated;
                            combat->rng = random;
                            result = actor;
                        }, [](uint64_t) {}, [&](uint64_t id) { created = id; }, [](const std::exception& error) {
                            std::fprintf(stderr, "Native summon placement failed: %.180s\n", error.what());
                        });
                        return created != 0;
                    });
                }
                for (auto& value : values.mActors) value.mLastGenerated = counter;
                for (auto& value : values.mContainers) value.mLastGenerated = counter;
                if (values.mWorldItems) values.mWorldItems->mLastGenerated = counter;
            }
            if (mayChangeMembership) actors.validate();
            if (mayChangeMembership && actors.image() != mBinding.mDynamicActors.image())
            {
                auto counter = sessionLastGenerated(values, ESM::RefNum{});
                membership = std::make_unique<InventoryServiceBinding>(mBinding);
                const bool bodiesChanged = !removed.empty() || actors.bodies.size() != mBinding.mDynamicActors.bodies.size();
                if (bodiesChanged) bindDynamicActorSet(*membership, actors);
                else membership->mDynamicActors = actors;
                if (bodiesChanged)
                {
                    std::vector<DynamicActorBody> collision;
                    for (const auto& body : actors.bodies) collision.push_back(body.collision);
                    memberScene = mBinding.mCreateActorSet(collision);
                    memberScene->replaceWorld(collisionWorld(worldTransfer ? &worldTransfer->prepared : nullptr));
                    bindPhysicsPlayers(*memberScene, mPlayerFrames);
                    actors.collisionResources = DynamicActorSet::resources(*memberScene);
                    const auto selected = step ? step->selectedImage() : std::span<const char>(life->spawnActor);
                    // Current selected state is retained even when no navigation ran.
                    auto selectedBytes = step ? std::vector<char>(selected.begin(), selected.end()) : mBinding.mNavigatingActor->selectedImage();
                    auto selectedFrame = memberScene->prepareSelectedRestore(selectedBytes, doors, removed);
                    memberScene->install(*selectedFrame);
                    const auto previous = mBinding.mNavigatingActor->neighborSnapshots();
                    for (size_t i = 0; i < memberScene->neighborSnapshots().size(); ++i)
                    {
                        const auto id = memberScene->neighborSnapshots()[i].mActor;
                        const auto found = std::ranges::find(previous, id, &ActorSceneSnapshot::mActor);
                        if (found == previous.end()) continue;
                        const size_t at = size_t(found - previous.begin());
                        auto retained = step ? std::vector<char>(step->neighborImage(at).begin(), step->neighborImage(at).end())
                            : mBinding.mNavigatingActor->neighborImage(at);
                        auto frame = memberScene->prepareNeighborRestore(i, retained, doors, removed);
                        memberScene->install(*frame);
                    }
                    for (size_t index = combat->actors.size(); index-- > playersCount + 1;)
                    {
                        const auto id = combat->npcPlacements[index - playersCount];
                        if (std::ranges::find(removed, id) == removed.end()) continue;
                        const auto previousRemovalEffects = timedEffects;
                        std::vector<uint8_t> beneficiaryChanged(combat->actors.size(), 0);
                        std::erase_if(timedEffects, [&](const auto& effect) {
                            if (effect.actor != index) return false;
                            if (effect.beneficiary && effect.beneficiary - 1 < beneficiaryChanged.size())
                                beneficiaryChanged[effect.beneficiary - 1] = 1;
                            return true;
                        });
                        for (size_t recipient = 0; recipient < combat->actors.size(); ++recipient)
                            if (recipient != index && beneficiaryChanged[recipient])
                                updateResources(recipient, previousRemovalEffects, timedEffects, true);
                        for (auto& effect : timedEffects)
                        {
                            if (effect.actor > index) --effect.actor;
                            if (effect.beneficiary == index + 1) effect.beneficiary = 0;
                            else if (effect.beneficiary > index + 1) --effect.beneficiary;
                        }
                        std::erase_if(combat->conditions, [&](const auto& source) { return source.actor == index; });
                        for (auto& source : combat->conditions) if (source.actor > index) --source.actor;
                        const auto eraseAt = [index](auto& vector) { vector.erase(vector.begin() + index); };
                        eraseAt(combat->actors); eraseAt(combat->knockedDown); eraseAt(combat->knockoutFrame);
                        eraseAt(combat->hitKnockdown); eraseAt(combat->hitRecoveryTicks); eraseAt(combat->bodyAction); eraseAt(combat->hitGroup);
                        const auto shiftPassive = [&](auto& entries) {
                            std::erase_if(entries, [&](const auto& entry) { return entry.actor == index; });
                            for (auto& entry : entries) if (entry.actor > index) --entry.actor;
                        };
                        shiftPassive(combat->passiveCorprus); shiftPassive(combat->passiveApplications);
                        eraseAt(combat->deathBodies);
                        std::erase_if(combat->powers, [index](const auto& power) { return power.actor == index; });
                        for (auto& power : combat->powers) if (power.actor > index) --power.actor;
                        combat->npcPlacements.erase(combat->npcPlacements.begin() + index - playersCount);
                        if (index - playersCount < combat->actorAi.size())
                            combat->actorAi.erase(combat->actorAi.begin() + index - playersCount);
                        combat->neighborAttacks.erase(combat->neighborAttacks.begin() + index - (playersCount + 1));
                        neighborLives.erase(neighborLives.begin() + index - (playersCount + 1));
                        memberBaselines.erase(memberBaselines.begin() + index - (playersCount + 1));
                        for (auto& swing : combat->swings) if (swing && swing->target == id) swing.reset();
                        for (auto& cast : combat->playerCasts) if (cast && cast->targetKind == 2 && cast->target == id) cast.reset();
                        std::erase_if(projectiles, [id](const auto& shot) { return shot.caster == id || (shot.targetKind == 2 && shot.target == id); });
                        std::erase_if(combat->arrows, [id](const auto& shot) { return shot.caster == id || (shot.targetKind == 2 && shot.target == id); });
                        for (size_t i = 0; i < combat->neighborAttacks.size(); ++i)
                            if (combat->neighborAttacks[i].targetKind == 2 && combat->neighborAttacks[i].target == id)
                            {
                                auto idle = membership->mNeighborMeleeSet[i](nullptr, "chop");
                                combat->neighborAttacks[i] = {idle.identity(), {}, idle.snapshot(), 0, 0, 0, 0, false};
                            }
                        for (auto& body : actors.bodies)
                        {
                            if (body.enemy.kind == 2 && body.enemy.id == id) body.enemy = {};
                            if (body.casting && body.casting->targetKind == 2 && body.casting->target == id) body.casting.reset();
                        }
                    }
                    for (const auto& body : actors.bodies)
                    {
                        if (std::ranges::find(combat->npcPlacements, body.collision.actor) != combat->npcPlacements.end()) continue;
                        const auto baseline = initialCombat(std::array{body.collision.record}, 0, mRuntime.mStore, combat->rng, true);
                        combat->npcPlacements.push_back(body.collision.actor);
                        {
                            ActorAiState dynAi;
                            seedActorAiFromRecord(dynAi, body.collision.actor, mRuntime.mStore, body.collision.record);
                            combat->actorAi.push_back(std::move(dynAi));
                        }
                        combat->actors.push_back(baseline.actors[0]);
                        combat->knockedDown.push_back(baseline.knockedDown[0]); combat->knockoutFrame.push_back(0);
                        combat->hitKnockdown.push_back(false); combat->hitRecoveryTicks.push_back(0);
                        combat->bodyAction.push_back(0); combat->hitGroup.push_back(0);
                        combat->deathBodies.emplace_back();
                        const auto idle = membership->mNeighborMeleeSet[combat->actors.size() - (playersCount + 2)](nullptr, "chop");
                        combat->neighborAttacks.push_back({idle.identity(), {}, idle.snapshot(), 0, 0, 0, 0, false});
                        ActorCampaignLife born;
                        born.bornTick = tick.value(); born.spawnStats = baseline.actors[0];
                        born.spawnActor = memberScene->neighborImage(combat->actors.size() - (playersCount + 2));
                        const auto& inventory = inventories.at(body.collision.actor);
                        std::vector<ESM::RefId> records;
                        for (const auto& object : inventory.mObjects)
                            for (const auto record : {object.mRef.mRefID, object.mRef.mOwner, object.mRef.mSoul,
                                    object.mRef.mFaction, object.mRef.mKey, object.mRef.mTrap})
                                if (!record.empty()) records.push_back(record);
                        encodeEquipment(inventory, {mRuntime.expectedEnvelope(inventory.mActor), mRuntime.mStore,
                            records, mRuntime.mScriptLocals, true}, born.spawnInventory);
                        neighborLives.push_back(std::move(born)); memberBaselines.push_back(inventory);
                    }
                    values.mContainers.resize(mBinding.mStaticContainers);
                    for (const auto& body : actors.bodies) values.mContainers.push_back(inventories.at(body.collision.actor));
                    if (values.mRevision <= mWorld.getPtrRegistryRevision()) values.mRevision = mWorld.getPtrRegistryRevision() + 1;
                    for (auto& value : values.mActors) value.mLastGenerated = counter;
                    for (auto& value : values.mContainers) value.mLastGenerated = counter;
                    if (values.mWorldItems) values.mWorldItems->mLastGenerated = counter;
                    std::vector<EquipmentContainerBinding> all, dynamic;
                    for (size_t i = 0; i < membership->mContainers.size(); ++i)
                    {
                        const auto& owner = membership->mContainers[i];
                        all.push_back({owner.mBase, owner.mPlacement});
                        if (i >= mBinding.mStaticContainers) dynamic.push_back(all.back());
                    }
                    mRuntime.encodeSession(values, wornCore, all);
                    std::vector<size_t> owners;
                    for (size_t i = 0; i < values.mContainers.size() + playersCount; ++i) owners.push_back(i);
                    loot = mRuntime.prepareProjectileLoot(values, owners, mBinding.mStaticContainers, dynamic);
                }
                membership->mDynamicActors = actors;
            }
        }
            combat->npcTargetLife = target ? combat->playerLives[actor(PlayerId::fromValue(target).value())].generation : 0;
        {
            const auto& bound = membership ? *membership : mBinding;
            Misc::Rng::Generator rng{combat->rng};
            for (size_t index = 0; index < combat->actors.size(); ++index)
            {
                auto& body = combat->deathBodies.at(index);
                if (combat->actors[index][8][2] > 0) { body = {}; continue; }
                if (!body.action)
                {
                    size_t previous = index;
                    if (index >= playersCount)
                    {
                        const auto id = combat->npcPlacements.at(index - playersCount);
                        const auto found = std::ranges::find(mCombat->npcPlacements, id);
                        if (found == mCombat->npcPlacements.end()) continue;
                        previous = playersCount + size_t(found - mCombat->npcPlacements.begin());
                    }
                    if (mCombat->actors[previous][8][2] <= 0) continue; // Authored corpse: completed pose.
                    const bool knocked = mCombat->knockedDown[previous];
                    bool swimming = false;
                    const auto scene = memberScene ? memberScene : mBinding.mNavigatingActor;
                    if (index >= playersCount) swimming = scene->isSwimming(combat->npcPlacements.at(index - playersCount));
                    else if (const auto* player = sharedPlayer(mBinding.mPlayers[index]))
                    {
                        const auto& p = player->transform().position();
                        const auto ptr = mRuntime.ownerPtr(index);
                        const auto* domain = worldDomain(player->transform().cell());
                        if (domain && domain->mWaterLevel)
                            swimming = scene->isSwimming({float(double(p.x()) / 1024), float(double(p.y()) / 1024),
                                float(double(p.z()) / 1024)}, ptr.get<ESM::NPC>()->mBase->mRace,
                                ptr.getCellRef().getScale(), *domain->mWaterLevel);
                    }
                    const auto& clips = (*bound.mBoundHits)[index].deaths;
                    body.action = tick.value();
                    body.group = MWMechanics::selectDeathAnimation(knocked && !mCombat->hitKnockdown[previous],
                        knocked && mCombat->hitKnockdown[previous], swimming, swimming,
                        [&](std::string_view group) {
                            const auto at = std::ranges::find(MWMechanics::DeathAnimationGroups, group);
                            return clips[size_t(at - MWMechanics::DeathAnimationGroups.begin())] != 0;
                        }, [&](unsigned count) { return Misc::Rng::rollDice(count, rng); });
                    body.frame = 0;
                }
                else if (body.group && (index >= playersCount ? [&] {
                        const auto id = combat->npcPlacements.at(index - playersCount);
                        const auto& liveScene = memberScene ? *memberScene : *mBinding.mNavigatingActor;
                        if (index == playersCount) return occupiedNpc(liveScene.snapshot(), &bound);
                        const auto frames = liveScene.neighborSnapshots();
                        const auto it = std::ranges::find(frames, id, &ActorSceneSnapshot::mActor);
                        return it != frames.end() && occupiedNpc(*it, &bound);
                    }() : std::ranges::any_of(players.activeSessions(),
                        [&](const auto& session) { return session.playerId() == mBinding.mPlayers[index]; })))
                    body.frame = std::min(body.frame + 1, (*bound.mBoundHits)[index].deaths[body.group - 1]);
            }
            combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
        }
        if (step) (memberScene ? memberScene : mBinding.mNavigatingActor)->prepareSceneryDoors(*step, doors);
        auto transaction = std::make_unique<ActorTransaction>(*this, std::move(command), std::move(step),
            std::move(melee), target, contact, std::move(combat), std::move(life),
            std::move(neighborLives),
            std::move(projectiles), std::move(timedEffects), casting, std::move(respawn), std::move(loot),
            std::move(playerHits), std::move(actorHits), std::move(spellCasts),
            std::move(magicImpactCues),
            std::move(wear), std::move(charges), std::move(wornCore), std::move(relocations),
            tick.value(), velocity, report);
        transaction->membership = std::move(membership);
        transaction->playerVsPlayerHits = std::move(playerVsPlayerHits);
        transaction->memberScene = std::move(memberScene);
        transaction->memberBaselines = std::move(memberBaselines);
        transaction->skippedTime = waitRest.has_value();
        transaction->constantReconciled = std::move(nextConstantReconciled);
        transaction->passiveReconciled = std::move(nextPassiveReconciled);
        transaction->activeDialogues = std::move(activeDialogues);
        transaction->voiceCues = std::move(tickVoiceCues);
        transaction->jailServed = std::move(tickJailServed);
        transaction->notifications = std::move(tickNotifications);
        transaction->pickpocketSessions = std::move(tickPickpocketSessions);
        transaction->forcedDrawStates = std::move(tickForcedDrawStates);
        transaction->skillSnapshots = std::move(tickSkillSnapshots);
        transaction->soloJailAdvanceHoursValue = soloJailAdvanceHours;
        for (auto& fd : tickForcedDialogues)
            transaction->dialogueOutputs.push_back(std::move(fd));
        if (mBinding.mSharedScript)
        {
            transaction->sharedScript = mBinding.mSharedScript->prepare(*mSharedScriptState, mSharedScriptState->tick + 1);
            if (transaction->sharedScript->result.outcome != SharedWorldScript::Outcome::Committed)
            {
                const auto& result = transaction->sharedScript->result;
                std::fprintf(stderr, "shared script rejected: script=%.128s world-tick=%llu occurrence=%llu instruction=%d executed=%zu reason=%.256s\n",
                    result.script.toDebugString().c_str(), static_cast<unsigned long long>(tick.value()),
                    static_cast<unsigned long long>(result.invocationTick), result.trace.instruction,
                    result.trace.executed, result.diagnostic.c_str());
                throw std::invalid_argument(transaction->sharedScript->result.diagnostic);
            }
        }
        if (mBinding.mPersonalScripts && !mPreparingPersonalState)
        {
            std::vector<uint64_t> active;
            active.reserve(playersCount);
            for (const auto player : mBinding.mPlayers)
                if (std::ranges::any_of(players.activeSessions(),
                        [&](const auto& session) { return session.playerId() == player; }))
                    active.push_back(player.value());
            PersonalReferenceResolver resolver;
            std::vector<PersonalScripts::Source> sources;
            std::vector<MWMechanics::NpcStats> sourceStats, privateSourceStats;
            std::vector<std::vector<PersonalScripts::LifeEvent>> lifeEvents;
            {
                if (!transaction->life || !transaction->combat || transaction->combat->npcPlacements.empty())
                    throw std::invalid_argument("Story wait source snapshot absent");
                const size_t nPlacements = transaction->combat->npcPlacements.size();
                std::set<uint64_t> neededPlacements;
                bool needsDefaultSource = false;
                for (const auto& def : mBinding.mPersonalScripts->definitions())
                {
                    if (def.encounter && !def.stockDialogue && !def.containerActivation)
                        neededPlacements.insert(def.encounter->reference);
                    else if (!def.encounter)
                        needsDefaultSource = true;
                }
                if (needsDefaultSource && nPlacements > 0)
                    neededPlacements.insert(transaction->combat->npcPlacements[0]);
                sources.reserve(neededPlacements.size());
                sourceStats.reserve(neededPlacements.size());
                privateSourceStats.reserve(neededPlacements.size());
                lifeEvents.resize(nPlacements);
                const auto neighborFrames = transaction->actor
                    ? transaction->actor->neighborSnapshots()
                    : mBinding.mNavigatingActor->neighborSnapshots();
                for (size_t k = 0; k < nPlacements; ++k)
                {
                    const uint64_t placementId = transaction->combat->npcPlacements[k];
                    if (!neededPlacements.contains(placementId)) continue;
                    const auto ownerIt = std::ranges::find(mBinding.mContainers, placementId,
                        [](const auto& c) { return c.mId.value(); });
                    if (ownerIt == mBinding.mContainers.end())
                        throw std::invalid_argument("Story wait source snapshot absent");
                    const auto& life = k == 0 ? *transaction->life : transaction->neighborLives.at(k - 1);
                    const auto death = life.respawnTick ? life.deaths.back() : ActorDeathEvent{};
                    PersonalScripts::Source src{ownerIt->mId.value(), life.generation, life.respawnTick, ownerIt->mBase,
                        !life.respawnTick && transaction->combat->actors.at(playersCount + k)[8][2] > 0, death.killer, death.killerKind};
                    const auto frame = k == 0
                        ? (transaction->actor ? transaction->actor->snapshot() : mBinding.mNavigatingActor->snapshot())
                        : neighborFrames.at(k - 1);
                    std::copy(frame.mPosition.begin(), frame.mPosition.end(), src.position.pos);
                    src.position.rot[2] = frame.mYaw;
                    sourceStats.push_back(loadCombatStats(mRuntime.mStore, transaction->combat->actors.at(playersCount + k), transaction->timedEffects, playersCount + k));
                    privateSourceStats.push_back(loadCombatStats(mRuntime.mStore, life.spawnStats, {}, playersCount + k));
                    src.stats = &sourceStats.back();
                    src.privateStats = &privateSourceStats.back();
                    {
                        if (life.deaths.size() > PersonalScripts::MaximumLifeEvents)
                            throw std::invalid_argument("Story life-event history capacity exhausted");
                        lifeEvents[k].reserve(life.deaths.size());
                        for (const auto& event : life.deaths)
                            lifeEvents[k].push_back({event.life, event.tick, event.killer, event.killerKind, event.killerLife,
                                event.killerKind == 1 ? event.killer : 0, event.killerKind == 1 ? event.killerLife : 0});
                        src.events = lifeEvents[k];
                    }
                    sources.push_back(src);
                }
                for (const auto& act : mBinding.mScriptedActivators)
                {
                    PersonalScripts::Source src{act.mId.value(), 1, 0, act.mBase, true};
                    src.position.pos[0] = float(double(act.mPosition.x()) / 1024);
                    src.position.pos[1] = float(double(act.mPosition.y()) / 1024);
                    src.position.pos[2] = float(double(act.mPosition.z()) / 1024);
                    sources.push_back(src);
                }
            }
            const auto calendarGlobals = canonicalCalendarGlobals(world);
            const auto deathCounts = currentDeathCounts(
                transaction->combat ? &*transaction->combat : (mCombat ? &*mCombat : nullptr),
                transaction->life ? &*transaction->life : (mLife ? &*mLife : nullptr),
                !transaction->neighborLives.empty() ? std::span<const ActorCampaignLife>(transaction->neighborLives)
                                                    : std::span<const ActorCampaignLife>(mNeighborLives));
            for (auto& src : sources)
            {
                src.calendarGlobals = calendarGlobals;
                src.deathCounts = deathCounts;
            }
            std::vector<PersonalScripts::ForeignTarget> scheduledForeignTargets;
            std::vector<std::vector<PersonalScripts::ItemBalance>> scheduledForeignItems;
            {
                std::set<ESM::RefId> neededForeign;
                for (const auto& def : mBinding.mPersonalScripts->definitions())
                    if (def.script)
                        for (const auto& target : def.script->foreignTargets()) neededForeign.insert(target);
                if (!neededForeign.empty())
                {
                    const auto neighborFrames = transaction->actor
                        ? transaction->actor->neighborSnapshots()
                        : mBinding.mNavigatingActor->neighborSnapshots();
                    std::set<ESM::RefId> seenRecords;
                    const auto addForeign = [&](const InventoryContainerBinding& c, std::optional<size_t> containerIdx) {
                        if (scheduledForeignTargets.size() >= PersonalScripts::MaximumForeignTargetsPerStory) return;
                        if (!neededForeign.contains(c.mBase) || !seenRecords.insert(c.mBase).second) return;
                        const bool isCont = mRuntime.mStore.get<ESM::Container>().search(c.mBase) != nullptr;
                        const bool isNpc = !isCont && mRuntime.mStore.get<ESM::NPC>().search(c.mBase) != nullptr;
                        if (!isCont && !isNpc) return;
                        PersonalScripts::ForeignTarget ft;
                        ft.reference = c.mId.value();
                        ft.record = c.mBase;
                        ft.isContainer = isCont;
                        ft.position.pos[0] = float(double(c.mPosition.x()) / 1024);
                        ft.position.pos[1] = float(double(c.mPosition.y()) / 1024);
                        ft.position.pos[2] = float(double(c.mPosition.z()) / 1024);
                        if (isNpc && transaction->combat)
                        {
                            const auto placeIt = std::ranges::find(transaction->combat->npcPlacements, c.mId.value());
                            if (placeIt != transaction->combat->npcPlacements.end())
                            {
                                const size_t k = size_t(placeIt - transaction->combat->npcPlacements.begin());
                                const auto& nLife = k == 0 ? *transaction->life : transaction->neighborLives.at(k - 1);
                                ft.life = nLife.generation;
                                ft.living = !nLife.respawnTick && transaction->combat->actors.at(playersCount + k)[8][2] > 0;
                                const auto nFrame = k == 0
                                    ? (transaction->actor ? transaction->actor->snapshot() : mBinding.mNavigatingActor->snapshot())
                                    : neighborFrames.at(k - 1);
                                std::copy(nFrame.mPosition.begin(), nFrame.mPosition.end(), ft.position.pos);
                                ft.position.rot[2] = nFrame.mYaw;
                            }
                        }
                        std::vector<PersonalScripts::ItemBalance> items;
                        if (containerIdx)
                        {
                            const auto vals = mRuntime.installedValues(playersCount + *containerIdx);
                            for (const auto& obj : vals.mObjects)
                            {
                                if (obj.mRef.mCount <= 0) continue;
                                auto it = std::ranges::find(items, obj.mRef.mRefID, &PersonalScripts::ItemBalance::item);
                                if (it != items.end()) it->count = std::min(PersonalScripts::MaximumItemTransferCount, it->count + obj.mRef.mCount);
                                else if (items.size() < PersonalScripts::MaximumTrackedItemsPerStory)
                                    items.push_back({obj.mRef.mRefID, std::min(PersonalScripts::MaximumItemTransferCount, obj.mRef.mCount)});
                            }
                        }
                        scheduledForeignItems.push_back(std::move(items));
                        scheduledForeignTargets.push_back(ft);
                    };
                    for (size_t ci = 0; ci < mBinding.mContainers.size(); ++ci)
                        addForeign(mBinding.mContainers[ci], ci);
                    for (const auto& act : mBinding.mScriptedActivations)
                        addForeign(act, std::nullopt);
                    for (size_t fi = 0; fi < scheduledForeignTargets.size(); ++fi)
                        scheduledForeignTargets[fi].initialItems = scheduledForeignItems[fi];
                    for (auto& src : sources) src.foreignTargets = scheduledForeignTargets;
                }
            }
            auto scripts
                = mBinding.mPersonalScripts->prepareScheduled(
                    forcedDialogueState ? *forcedDialogueState : (dialogue ? dialogue->state : *mPersonalScriptState),
                    tick.value(), std::span<const uint64_t>(active), mRuntime.mStore, resolver,
                    sources.empty() ? nullptr : &sources.front(), sources);
            if (scripts.result.outcome != SharedWorldScript::Outcome::Committed)
            {
                const auto& result = scripts.result;
                std::fprintf(stderr, "personal schedule rejected: script=%.128s world-tick=%llu occurrence=%llu instruction=%d executed=%zu reason=%.256s\n",
                    result.script.toDebugString().c_str(), static_cast<unsigned long long>(tick.value()),
                    static_cast<unsigned long long>(result.invocationTick), result.trace.instruction,
                    result.trace.executed, result.diagnostic.c_str());
                throw std::invalid_argument(result.diagnostic);
            }
            if (scripts.result.executed)
            {
                transaction->personalInvocations = scripts.invocations;
                transaction->personalScripts = std::move(scripts);
            }
        }
        if (mBinding.mLuaRuntime)
        {
            std::vector<uint64_t> activePlayers;
            activePlayers.reserve(playersCount);
            for (const auto player : mBinding.mPlayers)
                if (std::ranges::any_of(players.activeSessions(),
                        [&](const auto& session) { return session.playerId() == player; }))
                    activePlayers.push_back(player.value());
            const double gameTimeSec = world ? double(gameTimeMilliseconds(world)) / 1000.0
                : double(tick.value()) * double(seconds);
            auto luaPrep = mBinding.mLuaRuntime->prepareTick(
                mLuaRuntimeImage, tick.value(), double(seconds), gameTimeSec, activePlayers, mRuntime.mStore);
            if (!luaPrep.committed)
            {
                std::fprintf(stderr, "server Lua tick rejected: world-tick=%llu reason=%.256s\n",
                    static_cast<unsigned long long>(tick.value()), luaPrep.diagnostic.c_str());
                throw std::invalid_argument("Server Lua tick rejected: " + luaPrep.diagnostic);
            }
            if (luaPrep.executed)
                transaction->luaRuntime = std::move(luaPrep);
        }
        if (!pendingConfiscations.empty() || (dialogue && !dialogue->itemTransfers.empty()))
        {
            EquipmentSessionValues values;
            std::ignore = stagedWeaponCore(
                transaction->wear, transaction->command.get(), transaction->charges, transaction->respawn.get(), {}, &values, nullptr, false);
            const auto& activeBound = transaction->membership ? *transaction->membership : mBinding;
            if (transaction->membership)
                values.mContainers.resize(activeBound.mContainers.size());
            if (transaction->loot)
                for (size_t i = 0; i < values.mContainers.size() + playersCount; ++i)
                    if (transaction->loot->replaces(i))
                        (i < playersCount ? values.mActors[i] : values.mContainers[i - playersCount]) = transaction->loot->values(i);
            std::vector<size_t> modified;
            if (dialogue && !dialogue->itemTransfers.empty())
                modified = stagePersonalItemTransfers(
                    values, mRuntime.mStore, mBinding.mPlayers, dialogue->itemTransfers, mRuntime.mScriptLocals);
            // Stolen-item confiscation into the shared world "stolen_goods" evidence chest (locked at 50 per A2).
            if (!pendingConfiscations.empty())
            {
                auto counter = sessionLastGenerated(values, mWorld.getLastGeneratedRefNum());
                for (const auto& [pIdx, stolenList] : pendingConfiscations)
                {
                    if (pIdx >= values.mActors.size() || stolenList.empty()) continue;
                    // Locate closest "stolen_goods" container (preferring mPrisonMarker's cell).
                    std::optional<size_t> chestIdx;
                    std::optional<CellId> prisonCell;
                    if (const auto* pl = sharedPlayer(mBinding.mPlayers[pIdx]); pl && mBinding.mPrisonMarker)
                        if (const auto dest = mBinding.mPrisonMarker(pl->transform()))
                            prisonCell = dest->marker.cell();
                    for (size_t ci = 0; ci < mBinding.mContainers.size(); ++ci)
                    {
                        if (!Misc::StringUtils::ciEqual(mBinding.mContainers[ci].mBase.getRefIdString(), "stolen_goods"))
                            continue;
                        if (prisonCell && mBinding.mContainers[ci].mCell == *prisonCell)
                        {
                            chestIdx = ci;
                            break;
                        }
                        if (!chestIdx) chestIdx = ci;
                    }
                    auto& actorInv = values.mActors[pIdx];
                    bool actorChanged = false;
                    bool chestChanged = false;
                    for (const auto& entry : stolenList)
                    {
                        uint32_t remaining = entry.count;
                        for (auto it = actorInv.mObjects.begin(); it != actorInv.mObjects.end() && remaining > 0;)
                        {
                            if (it->mRef.mRefID != entry.itemId || it->mRef.mCount <= 0)
                            {
                                ++it;
                                continue;
                            }
                            const uint32_t take = std::min<uint32_t>(remaining, uint32_t(it->mRef.mCount));
                            remaining -= take;
                            actorChanged = true;
                            if (chestIdx && *chestIdx < values.mContainers.size())
                            {
                                auto moved = *it;
                                moved.mRef.mCount = int(take);
                                ++counter.mIndex;
                                moved.mRef.mRefNum = counter;
                                values.mContainers[*chestIdx].mObjects.push_back(std::move(moved));
                                chestChanged = true;
                            }
                            if (take >= uint32_t(it->mRef.mCount))
                            {
                                for (auto& slot : actorInv.mSlots)
                                    if (slot == it->mRef.mRefNum) slot = ESM::RefNum{};
                                it = actorInv.mObjects.erase(it);
                            }
                            else
                            {
                                it->mRef.mCount -= int(take);
                                ++it;
                            }
                        }
                    }
                    if (actorChanged && std::ranges::find(modified, pIdx) == modified.end())
                        modified.push_back(pIdx);
                    if (chestChanged && chestIdx)
                    {
                        const size_t chestOwnerIdx = playersCount + *chestIdx;
                        if (std::ranges::find(modified, chestOwnerIdx) == modified.end())
                            modified.push_back(chestOwnerIdx);
                        // Lock the evidence chest at 50 (stock Morrowind "stolen_goods" chest).
                        (void)stageContainerSpell(transaction->command, mBinding.mContainers[*chestIdx].mId.value(),
                            ESM::MagicEffect::Lock, 50);
                    }
                }
                for (auto& v : values.mActors) v.mLastGenerated = counter;
                for (auto& v : values.mContainers) v.mLastGenerated = counter;
                if (values.mWorldItems) values.mWorldItems->mLastGenerated = counter;
            }
            if (!modified.empty())
            {
                const auto syncedCounter = sessionLastGenerated(values, mWorld.getLastGeneratedRefNum());
                for (auto& v : values.mActors) v.mLastGenerated = syncedCounter;
                for (auto& v : values.mContainers) v.mLastGenerated = syncedCounter;
                if (values.mWorldItems) values.mWorldItems->mLastGenerated = syncedCounter;
                if (values.mRevision <= mWorld.getPtrRegistryRevision())
                    values.mRevision = mWorld.getPtrRegistryRevision() + 1;
                const auto& bound = transaction->membership ? *transaction->membership : mBinding;
                std::vector<EquipmentContainerBinding> all, dynamic;
                for (size_t i = 0; i < bound.mContainers.size(); ++i)
                {
                    const auto& c = bound.mContainers[i];
                    all.push_back({c.mBase, c.mPlacement});
                    if (i >= mBinding.mStaticContainers) dynamic.push_back(all.back());
                }
                mRuntime.encodeSession(values, transaction->wornCore, all);
                std::vector<size_t> owners;
                for (size_t i = 0; i < values.mContainers.size() + playersCount; ++i)
                    if (transaction->membership || (transaction->loot && transaction->loot->replaces(i))
                        || std::ranges::find(modified, i) != modified.end()
                        || std::ranges::any_of(transaction->wear, [i](const auto& w) { return w.owner == i; })
                        || std::ranges::any_of(transaction->charges, [i](const auto& c) { return c.owner == i; }))
                        owners.push_back(i);
                transaction->loot = transaction->membership
                    ? mRuntime.prepareProjectileLoot(values, owners, mBinding.mStaticContainers, dynamic)
                    : mRuntime.prepareProjectileLoot(values, owners);
            }
        }
        if (forcedDialogueState && !transaction->personalScripts)
        {
            PersonalScripts::Prepared state;
            state.state = std::move(*forcedDialogueState);
            state.image = mBinding.mPersonalScripts->encode(state.state);
            transaction->personalScripts = std::move(state);
        }
        if (dialogue)
        {
            if (!transaction->relocations.empty())
                transaction->retryCommand = std::make_unique<DialogueTransaction>(*dialogue);
            if (transaction->personalInvocations + dialogue->invocations
                > PersonalScripts::MaximumInvocationsPerTransaction)
                throw std::invalid_argument("Dialogue and scheduled invocation budget exceeded");
            transaction->personalInvocations += dialogue->invocations;
            const bool hasPersonalChange = dialogue->stateModified || !dialogue->itemTransfers.empty()
                || !dialogue->outputs.empty() || dialogue->invocations > 0 || dialogue->partyCommands > 0;
            if (!transaction->personalScripts && hasPersonalChange)
            {
                PersonalScripts::Prepared state;
                state.state = std::move(dialogue->state);
                state.image = mBinding.mPersonalScripts->encode(state.state);
                state.itemTransfers = std::move(dialogue->itemTransfers);
                transaction->personalScripts = std::move(state);
            }
            else if (transaction->personalScripts && !dialogue->itemTransfers.empty())
            {
                transaction->personalScripts->itemTransfers.insert(transaction->personalScripts->itemTransfers.begin(),
                    dialogue->itemTransfers.begin(), dialogue->itemTransfers.end());
            }
            for (auto& out : dialogue->outputs)
                transaction->dialogueOutputs.push_back(std::move(out));
            for (const auto& output : transaction->dialogueOutputs)
            {
                const auto* session = inputPlayers.findActiveSession(output.targetSessionId);
                if (!session) throw std::invalid_argument("Dialogue target session disappeared");
                const auto found = std::ranges::find_if(transaction->personalScripts->state, [&](const auto& v) {
                    return v.last.character == session->playerId().value()
                        && v.last.story == output.story;
                });
                if (found == transaction->personalScripts->state.end())
                    throw std::invalid_argument("Dialogue target story disappeared");
                const uint64_t speakerRef = output.speaker ? output.speaker : found->dialogueRequest.speaker;
                const uint64_t speakerLife = output.life ? output.life : found->dialogueRequest.life;
                const auto placement = std::ranges::find(transaction->combat->npcPlacements, speakerRef);
                if (placement == transaction->combat->npcPlacements.end())
                    throw std::invalid_argument("Dialogue speaker disappeared");
                const size_t npc = playersCount + size_t(placement - transaction->combat->npcPlacements.begin());
                const auto& life = npc == playersCount ? *transaction->life : transaction->neighborLives.at(npc - (playersCount + 1));
                if (life.generation != speakerLife || life.respawnTick || transaction->combat->actors[npc][8][2] <= 0)
                    throw std::invalid_argument("Dialogue speaker life changed during tick");
            }
        }
        if (!transaction->relocations.empty() && !transaction->retryCommand)
        {
            if (respawnCommand)
                transaction->retryCommand = std::move(respawnCommand);
            else if (playerCasts)
            {
                playerCasts->concurrentAttacks = std::move(playerAttacks);
                transaction->retryCommand = std::move(playerCasts);
            }
            else if (playerAttacks)
                transaction->retryCommand = std::move(playerAttacks);
        }
        return transaction;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "native travel preparation failed: tick=%llu previous=%llu reason=%s\n",
            static_cast<unsigned long long>(tick.value()), static_cast<unsigned long long>(mActorTick), error.what());
        throw;
    }


}
