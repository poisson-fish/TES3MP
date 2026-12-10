#include "inventory_service_internal.hpp"

namespace TES3MP::Native
{
    using namespace InventoryDetail;

    FileReadResult InventoryService::recover(const std::filesystem::path& path, std::span<const ESM::RefId> references,
        EquipmentBytes& bytes, FileFaults& faults)
    {
        if (mBinding.mStreamExteriors)
        {
            EquipmentBytes image;
            const auto read = readBoundedFile(path, MaximumNativeInventoryImageBytes, image, faults);
            if (read != FileReadResult::Read) return read;
            recover(std::as_bytes(std::span(image)), references);
            bytes.swap(image);
            return FileReadResult::Read;
        }
        std::unique_ptr<const EquipmentSessionValues> values;
        EquipmentBytes image;
        const auto result = readBoundedFile(path, MaximumNativeInventoryImageBytes, image, faults);
        if (result != FileReadResult::Read) return result;
        EquipmentBytes retained = image;
        mRuntime.restoreSession(std::move(image), references, values, bytes);
        mImage.swap(retained);
        return result;
    }


    void InventoryService::recover(std::span<const std::byte> image, std::span<const ESM::RefId> references)
    {
        if (image.empty() || image.size() > MaximumNativeInventoryImageBytes)
            throw std::invalid_argument("Native inventory recovery image bound invalid");
        if (isSparseWorldSave(image))
        {
            recoverSparseWorld(image, references);
            return;
        }
        if (mBinding.mNavigatingActor)
        {
            auto decoded = readActorCampaign({reinterpret_cast<const char*>(image.data()), image.size()});
            if (bool(mBinding.mPersonalScripts) != !decoded.personalScripts.empty())
                throw std::invalid_argument("Personal script admission differs from campaign");
            auto personalState = mBinding.mPersonalScripts
                ? std::optional{mBinding.mPersonalScripts->restore(decoded.personalScripts)} : std::nullopt;
            if (personalState && std::ranges::any_of(*personalState,
                    [&](const auto& entry) { return entry.scheduledTick > decoded.tick; }))
                throw std::invalid_argument("Personal schedule exceeds durable world tick");
            const auto storySourceLife = [&](size_t storyIdx, uint64_t fallbackRef = 0) -> const ActorCampaignLife* {
                if (!decoded.life || !decoded.combat || decoded.combat->npcPlacements.empty()) return nullptr;
                const auto& defs = mBinding.mPersonalScripts->definitions();
                const uint64_t ref = (storyIdx < defs.size() && defs[storyIdx].encounter)
                    ? defs[storyIdx].encounter->reference
                    : (fallbackRef ? fallbackRef : decoded.combat->npcPlacements.front());
                const auto placement = std::ranges::find(decoded.combat->npcPlacements, ref);
                if (placement == decoded.combat->npcPlacements.end()) return nullptr;
                const size_t idx = size_t(placement - decoded.combat->npcPlacements.begin());
                return idx ? (idx - 1 < decoded.neighborLives.size() ? &decoded.neighborLives[idx - 1] : nullptr) : &*decoded.life;
            };
            if (personalState && true)
                for (size_t s = 0; s < personalState->size(); ++s)
                {
                    const auto& def = mBinding.mPersonalScripts->definitions()[s];
                    if (def.containerActivation) continue;
                    if (def.activatorSource)
                    {
                        if ((*personalState)[s].last.sourceLife > 1)
                            throw std::invalid_argument("Activator story source receipt exceeds fixed life");
                        continue;
                    }
                    const uint64_t speakerRef = (*personalState)[s].last.sourceReference;
                    const auto* life = speakerRef
                        ? [&]() -> const ActorCampaignLife* {
                            if (!decoded.life || !decoded.combat) return nullptr;
                            const auto pl = std::ranges::find(decoded.combat->npcPlacements, speakerRef);
                            if (pl == decoded.combat->npcPlacements.end()) return storySourceLife(s, speakerRef);
                            const size_t idx = size_t(pl - decoded.combat->npcPlacements.begin());
                            return idx ? (idx - 1 < decoded.neighborLives.size() ? &decoded.neighborLives[idx - 1] : nullptr)
                                       : &*decoded.life;
                        }()
                        : storySourceLife(s, 0);
                    if (!life || (*personalState)[s].last.sourceLife > life->generation)
                        throw std::invalid_argument("Story source receipt exceeds canonical life");
                }
            if (personalState && true)
                for (size_t s = 0; s < personalState->size(); ++s)
                {
                    const auto& def = mBinding.mPersonalScripts->definitions()[s];
                    if (def.containerActivation) continue;
                    const auto& story = (*personalState)[s];
                    if (def.activatorSource)
                    {
                        if (story.deathCursor || story.reservedLife)
                            throw std::invalid_argument("Activator story cannot carry death cursor or reservation");
                        continue;
                    }
                    const auto* life = storySourceLife(s, story.last.sourceReference);
                    if (!life || life->deaths.size() > PersonalScripts::MaximumLifeEvents
                        || story.deathCursor > life->deaths.size())
                        throw std::invalid_argument("Story cursor exceeds canonical death history");
                    if (story.deathCursor)
                    {
                        const auto& death = life->deaths[size_t(story.deathCursor - 1)];
                        const bool allowedKiller = death.killer == story.last.character
                            || (true && !story.party.helper
                                && std::ranges::find(story.party.helperLives, story.deathCursor)
                                    == story.party.helperLives.end()
                                && std::ranges::any_of(mBinding.mPlayers, [&](PlayerId p) {
                                       return p.value() == death.killer;
                                   }));
                        if (death.killerKind != 1 || !allowedKiller || death.tick > story.scheduledTick)
                            throw std::invalid_argument("Story cursor lacks an eligible causal death");
                    }
                    if (story.reservedLife && (story.reservedLife > life->generation + bool(life->respawnTick)
                        || story.reservedLife < 2 || story.reservedLife - 1 > life->deaths.size()
                        || !story.reservationTick || story.reservationTick > decoded.tick))
                        throw std::invalid_argument("Story reservation exceeds canonical next opportunity");
                    if (story.reservedLife)
                    {
                        const auto& blocked = life->deaths[size_t(story.reservedLife - 2)];
                        if (blocked.tick > story.reservationTick || (blocked.killerKind == 1 && blocked.killer == story.last.character))
                            throw std::invalid_argument("Story reservation lacks a foreign source occurrence");
                    }
                }
            if (personalState && true)
                for (const auto& story : *personalState)
                {
                    for (const auto& entry : story.playerItems)
                        if (const auto record = MWWorld::inventoryItemRecord(mRuntime.mStore, entry.item);
                            !record.mScript.empty() && !MWWorld::requiresQuestItemAcquisition(record))
                            throw std::invalid_argument("Story player item record invalid");
                    for (const auto& entry : story.npcItems)
                        if (const auto record = MWWorld::inventoryItemRecord(mRuntime.mStore, entry.item);
                            !record.mScript.empty() && !MWWorld::requiresQuestItemAcquisition(record))
                            throw std::invalid_argument("Story NPC item record invalid");
                    for (const auto& receipt : story.itemReceipts)
                    {
                        if (const auto record = MWWorld::inventoryItemRecord(mRuntime.mStore, receipt.item);
                            !record.mScript.empty() && !MWWorld::requiresQuestItemAcquisition(record))
                            throw std::invalid_argument("Story provenance receipt item record invalid");
                        if (receipt.sourceKind == 3 && std::ranges::none_of(mBinding.mQuestItemSources, [&](const auto& route) {
                                return route.story == story.last.story && route.container == receipt.sourceId
                                    && route.item == receipt.item && route.count == receipt.count;
                            }))
                            throw std::invalid_argument("Story acquisition receipt has no admitted source");
                        if (receipt.sourceKind == 4
                            && std::ranges::none_of(mBinding.mContainers, [&](const auto& c) { return c.mId.value() == receipt.sourceId; })
                            && std::ranges::none_of(mBinding.mScriptedActivations, [&](const auto& c) { return c.mId.value() == receipt.sourceId; }))
                            throw std::invalid_argument("Story foreign container receipt has no admitted source");
                    }
                    for (const auto& receipt : story.rewardReceipts)
                        if (const auto record = MWWorld::inventoryItemRecord(mRuntime.mStore, receipt.item);
                            !record.mScript.empty() && !MWWorld::requiresQuestItemAcquisition(record))
                            throw std::invalid_argument("Story reward receipt item record invalid");
                }
            if (personalState) for (size_t s = 0; s < personalState->size(); ++s) if ((*personalState)[s].sourceWait)
            {
                const auto& story = (*personalState)[s];
                const auto& wait = *story.sourceWait;
                const auto& defs = mBinding.mPersonalScripts->definitions();
                const uint64_t expectedRef = (s < defs.size() && defs[s].encounter)
                    ? defs[s].encounter->reference
                    : (decoded.combat && !decoded.combat->npcPlacements.empty() ? decoded.combat->npcPlacements.front() : 0);
                const auto* life = storySourceLife(s, wait.invocation.sourceReference);
                if (!life || !decoded.combat || wait.invocation.sourceReference != expectedRef
                    || wait.invocation.sourceLife > life->deaths.size()
                    || wait.sinceTick > decoded.tick)
                    throw std::invalid_argument("Story wait differs from canonical source history");
                const auto& death = life->deaths.at(size_t(wait.invocation.sourceLife - 1));
                if (!death.killer || (death.killerKind == 1 && death.killer == story.last.character)
                    || death.tick > story.scheduledTick
                    || wait.respawnTick <= death.tick
                    || (wait.invocation.sourceLife == life->generation
                        && wait.respawnTick != life->respawnTick))
                    throw std::invalid_argument("Story wait lacks a foreign respawning death");
            }
            EquipmentBytes personalImage(decoded.personalScripts.begin(), decoded.personalScripts.end());
            if (bool(mBinding.mSharedScript) != !decoded.sharedScript.empty())
                throw std::invalid_argument("Shared script admission differs from campaign");
            auto scriptState = mBinding.mSharedScript
                ? std::optional{mBinding.mSharedScript->restore(decoded.sharedScript)} : std::nullopt;
            if (scriptState && scriptState->tick > decoded.tick)
                throw std::invalid_argument("Shared script occurrence exceeds world clock");
            EquipmentBytes scriptImage(decoded.sharedScript.begin(), decoded.sharedScript.end());
            if (bool(mBinding.mLuaRuntime) != !decoded.luaRuntime.empty())
                throw std::invalid_argument("Server Lua admission differs from campaign");
            struct RestoreLua
            {
                NativeLuaRuntime* runtime;
                EquipmentBytes previous;
                bool accepted = false;
                ~RestoreLua()
                {
                    if (runtime && !accepted && !previous.empty())
                        try { runtime->restore(previous); } catch (...) {}
                }
            } restoreLua{mBinding.mLuaRuntime.get(), mLuaRuntimeImage};
            EquipmentBytes luaImage(decoded.luaRuntime.begin(), decoded.luaRuntime.end());
            if (mBinding.mLuaRuntime)
                mBinding.mLuaRuntime->restore(decoded.luaRuntime);
            struct RestorePlayerFrames
            {
                std::vector<PlayerPhysicsState>& frames;
                std::vector<PlayerPhysicsState> previous;
                bool accepted = false;
                ~RestorePlayerFrames() { if (!accepted) frames.swap(previous); }
            } restoreFrames{mPlayerFrames, mPlayerFrames};
            const size_t playersCount = playerCount();
            if (decoded.playerFrames.size() != playersCount || decoded.characterPlayers.size() != playersCount
                || !decoded.combat || decoded.combat->playerLives.size() != playersCount
                || decoded.combat->players.size() != playersCount
                || decoded.combat->swings.size() != playersCount
                || decoded.combat->playerCasts.size() != playersCount
                || decoded.combat->playerCastResources.size() != playersCount)
                throw std::invalid_argument("Native actor campaign player count differs from binding");
            for (size_t i = 0; i < playersCount; ++i)
            {
                if (decoded.playerFrames[i].root && (decoded.playerFrames[i].player != mBinding.mPlayers[i].value()
                    || !mBinding.mCharacters[i] || !worldDomain(decoded.playerFrames[i].root->cell())))
                    throw std::invalid_argument("Recovered player physics binding invalid");
                if (decoded.characterPlayers[i] != mBinding.mPlayers[i].value()
                    || decoded.characterProfiles[i].empty() != !mBinding.mCharacters[i]
                    || (mBinding.mCharacters[i] && decodeNativeCharacterProfile(mBinding.mPlayers[i], decoded.characterProfiles[i]) != *mBinding.mCharacters[i])
                    || !std::ranges::equal(decoded.characterResources[i], mBinding.mCharacterResources[i]))
                    throw std::invalid_argument("Native character recovery binding mismatch");
            }
            mPlayerFrames = decoded.playerFrames;

            const auto [aiNpc, aiUndead] = aiActorKind(mRuntime.ownerPtr(mCombatNpcOwner));
            if (bool(decoded.melee) != bool(mMelee)
                || (decoded.melee && !mBinding.mWeaponMelee && decoded.melee->identity != mBinding.mBoundMelee->mResourceIdentity))
                throw std::invalid_argument("Native melee resource binding differs from campaign");
            if (bool(decoded.combat) != true)
                throw std::invalid_argument("Native combat campaign version differs from binding");
            if (true)
            {
                const auto neighbors = mBinding.mNavigatingActor->neighborSnapshots();
                std::vector<uint64_t> placements{mBinding.mNavigatingActor->actorId()};
                for (const auto& neighbor : neighbors) placements.push_back(neighbor.mActor);
                if (!decoded.combat || decoded.combat->npcPlacements != placements)
                    throw std::invalid_argument("Native combat placements differ from bound actors");
            }
            if (personalState) for (size_t s = 0; s < personalState->size(); ++s) if ((*personalState)[s].encounterLife)
            {
                const auto& story = (*personalState)[s];
                const auto& defs = mBinding.mPersonalScripts->definitions();
                const uint64_t expectedRef = (s < defs.size() && defs[s].encounter)
                    ? defs[s].encounter->reference
                    : (decoded.combat && !decoded.combat->npcPlacements.empty() ? decoded.combat->npcPlacements.front() : 0);
                const auto* life = storySourceLife(s, story.last.sourceReference);
                if (!decoded.combat || !life || story.encounterLife > life->generation
                    || story.last.sourceReference != expectedRef)
                    throw std::invalid_argument("Encounter origin differs from durable NPC placement/life");
                if (story.activity)
                {
                    if (story.activity->tick > decoded.tick || story.activity->actorImage.empty())
                        throw std::invalid_argument("Activity clock/frame differs from durable gameplay");
                    const auto activityFrame = mBinding.mNavigatingActor->forActor(story.last.sourceReference)
                        .prepareSelectedRestore(story.activity->actorImage, actorDoorFrames(), {}, true);
                    if (activityFrame->snapshot().mPosition != story.relocation->position
                        || activityFrame->snapshot().mYaw != story.relocation->yaw
                        || (story.activity->steps && activityFrame->scriptedWander() != story.activity->wander)
                        || (story.activity->steps
                            && (story.activity->effectivePackageType() == 1 || story.activity->effectivePackageType() == 2)
                            && activityFrame->destination() != story.activity->destination))
                        throw std::invalid_argument("Activity frame differs from scoped pose");
                }
                if (story.relocation && !mBinding.mNavigatingActor->actorPoseClear(story.last.sourceReference,
                        story.relocation->position, story.relocation->yaw))
                    throw std::invalid_argument("Encounter relocation overlaps admitted geometry");
            }
            if (personalState) for (const auto& story : *personalState) for (const auto& foreign : story.foreignStates)
            {
                if (foreign.isContainer || !foreign.activity) continue;
                if (foreign.activity->tick > decoded.tick)
                    throw std::invalid_argument("Foreign activity clock differs from durable gameplay");
                if (!foreign.activity->actorImage.empty())
                {
                    const auto activityFrame = mBinding.mNavigatingActor->forActor(foreign.reference)
                        .prepareSelectedRestore(foreign.activity->actorImage, actorDoorFrames(), {}, true);
                    if (foreign.relocation
                        && (activityFrame->snapshot().mPosition != foreign.relocation->position
                            || activityFrame->snapshot().mYaw != foreign.relocation->yaw))
                        throw std::invalid_argument("Foreign activity frame differs from scoped pose");
                }
            }
            if (personalState) for (const auto& story : *personalState) for (const auto& npc : story.npcs)
            {
                if (!npc.reference)
                {
                    if (!mRuntime.mStore.get<ESM::NPC>().search(npc.record))
                        throw std::invalid_argument("Story NPC record absent on recovery");
                    continue;
                }
                if (!decoded.combat || !decoded.life)
                    throw std::invalid_argument("Story NPC lacks durable physical source");
                const auto placement = std::ranges::find(decoded.combat->npcPlacements, npc.reference);
                const auto owner = std::ranges::find(mBinding.mContainers, npc.reference,
                    [](const auto& value) { return value.mId.value(); });
                if (placement == decoded.combat->npcPlacements.end() || owner == mBinding.mContainers.end())
                    throw std::invalid_argument("Story NPC placement absent on recovery");
                const size_t index = size_t(placement - decoded.combat->npcPlacements.begin());
                const auto& sourceLife = index ? decoded.neighborLives.at(index - 1) : *decoded.life;
                const auto ptr = mRuntime.mContainers.at(size_t(owner - mBinding.mContainers.begin()))->mReference->getPtr();
                if (!ptr.hasLiveReference() || ptr.getType() != ESM::NPC::sRecordId
                    || ptr.getCellRef().getRefId() != npc.record
                    || (!ptr.getClass().getScript(ptr).empty()
                        && !mRuntime.mStore.get<ESM::Script>().search(ptr.getClass().getScript(ptr)))
                    || npc.life > sourceLife.generation)
                    throw std::invalid_argument("Story NPC record/life differs from physical source");
            }
            if (decoded.combat && decoded.combat->fleeTarget
                && std::ranges::none_of(mBinding.mPlayers, [&](PlayerId player) {
                    return player.value() == decoded.combat->fleeTarget;
                }))
                throw std::invalid_argument("Native flee target differs from bound players");
            if (decoded.combat && mBinding.mBoundHits)
                for (size_t i = 0; i < mBinding.mBoundHits->size(); ++i)
                {
                    const auto& hit = (*mBinding.mBoundHits)[i].animations;
                    const unsigned maximum = hit.count ? *std::max_element(hit.ticks.begin(), hit.ticks.end()) : 1;
                    if (true
                        && decoded.combat->knockoutFrame[i] >= (decoded.combat->hitKnockdown[i]
                            ? (*mBinding.mBoundHits)[i].knockdown.stop : (*mBinding.mBoundHits)[i].knockout.stop))
                        throw std::invalid_argument("Native knockout exceeds participant resource");
                    if (decoded.combat->hitRecoveryTicks[i] > maximum)
                        throw std::invalid_argument("Native hit recovery exceeds participant resource");
                    if (true)
                    {
                        const auto group = decoded.combat->hitGroup[i];
                        if (group > hit.count || (group && decoded.combat->hitRecoveryTicks[i] > hit.ticks[group - 1])
                            || ((decoded.combat->knockedDown[i] || (group && decoded.combat->hitRecoveryTicks[i]))
                                && !decoded.combat->bodyAction[i]))
                            throw std::invalid_argument("Native body recipe differs from participant resource");
                    }
                }
            if (!decoded.life || !decoded.combat || decoded.dynamicActors.empty()
                || decoded.combat->neighborCasts.size() != mBinding.mStaticNeighbors)
                throw std::invalid_argument("Native actor campaign domain differs from binding");
            for (const auto& flight : decoded.projectiles)
                if (!flight.cell || !worldDomain(*flight.cell))
                    throw std::invalid_argument("Saved bolt cell outside campaign");
            for (const auto& flight : decoded.combat->arrows)
                if (!flight.cell || !worldDomain(*flight.cell))
                    throw std::invalid_argument("Saved arrow cell outside campaign");
            for (const auto& use : decoded.combat->powers)
            {
                const auto* source = spellBySource(mRuntime.mStore, use.source);
                if (!source || source->mData.mType != ESM::Spell::ST_Power)
                    throw std::invalid_argument("Native power cooldown source invalid");
            }
            for (size_t i = 0; i < decoded.combat->deathBodies.size(); ++i)
            {
                const auto& body = decoded.combat->deathBodies[i];
                if (body.group && (!(*mBinding.mBoundHits)[i].deaths[body.group - 1]
                        || body.frame > (*mBinding.mBoundHits)[i].deaths[body.group - 1]))
                    throw std::invalid_argument("Native death body exceeds participant resource");
            }
            if (decoded.castResource != mBinding.mBoundCasts->resourceIdentity)
                throw std::invalid_argument("Native cast timing resource differs from binding");
            for (size_t i = 0; i < playersCount; ++i)
            {
                if (decoded.combat->playerCastResources[i] != mBinding.mPlayerCasts[i].resourceIdentity)
                    throw std::invalid_argument("Native player cast resources differ from binding");
                const auto& cast = decoded.combat->playerCasts[i];
                if (!cast) continue;
                const auto timing = mBinding.mPlayerCasts[i].ranges[cast->range];
                if (cast->actor != mBinding.mPlayers[i].value() || cast->elapsed >= timing.stopTicks
                    || (cast->phase < ActorCampaignCast::Released ? cast->elapsed >= timing.releaseTicks : cast->elapsed < timing.releaseTicks)
                    || decoded.combat->actors[i][8][2] <= 0 || decoded.combat->knockedDown[i]
                    || decoded.combat->hitRecoveryTicks[i] || hasParalysis(decoded.timedEffects, i)
                    || (cast->targetKind == 2 && std::ranges::find(decoded.combat->npcPlacements, cast->target)
                        == decoded.combat->npcPlacements.end())
                    || (cast->targetKind == 1 && (cast->target == cast->actor || std::ranges::none_of(mBinding.mPlayers,
                        [&](auto player) { return player.value() == cast->target; }))))
                    throw std::invalid_argument("Native player cast timing or participant invalid");
            }
            if (decoded.casting)
            {
                const auto& cast = *decoded.casting;
                const auto timing = mBinding.mBoundCasts->ranges[cast.range];
                if (cast.actor != mBinding.mNavigatingActor->actorId()
                    || cast.elapsed >= timing.stopTicks
                    || (cast.phase < ActorCampaignCast::Released ? cast.elapsed >= timing.releaseTicks : cast.elapsed < timing.releaseTicks))
                    throw std::invalid_argument("Native cast stage is outside bound animation");
            }
            PlainEquipmentValues baseline;
            std::vector<PlainEquipmentValues> neighborBaselines;
            if (decoded.life)
            {
                const auto envelope = mRuntime.expectedEnvelope(mRuntime.ownerPtr(mCombatNpcOwner).getCellRef().getRefNum());
                decodeEquipment(decoded.life->spawnInventory,
                    {envelope, mRuntime.mStore, references, mRuntime.mScriptLocals, true}, baseline);
                if (baseline.mObjects.size() > PlainEquipmentValues::MaxItems
                    || decoded.life->spawnStats[8][2] <= 0)
                    throw std::invalid_argument("Native NPC respawn baseline invalid");
                (void)mBinding.mNavigatingActor->prepareSelectedRestore(decoded.life->spawnActor, actorDoorFrames());
            }
            if (true)
            {
                const auto neighbors = mBinding.mNavigatingActor->neighborSnapshots();
                if (decoded.neighborLives.size() != neighbors.size()
                    || decoded.combat->neighborAttacks.size() != neighbors.size()
                    || mBinding.mNeighborMeleeSet.size() != neighbors.size())
                    throw std::invalid_argument("Native neighbor life/attack domain invalid");
                for (size_t i = 0; i < neighbors.size(); ++i)
                {
                    const auto found = std::ranges::find_if(mBinding.mContainers, [&](const auto& owner) {
                        return owner.mId.value() == neighbors[i].mActor;
                    });
                    if (found == mBinding.mContainers.end())
                        throw std::invalid_argument("Native neighbor owner absent on recovery");
                    const size_t owner = size_t(found - mBinding.mContainers.begin()) + playersCount;
                    PlainEquipmentValues inventory;
                    decodeEquipment(decoded.neighborLives[i].spawnInventory,
                        {mRuntime.expectedEnvelope(mRuntime.ownerPtr(owner).getCellRef().getRefNum()),
                            mRuntime.mStore, references, mRuntime.mScriptLocals, true}, inventory);
                    if (inventory.mObjects.size() > PlainEquipmentValues::MaxItems
                        || decoded.neighborLives[i].spawnStats[8][2] <= 0)
                        throw std::invalid_argument("Native neighbor respawn baseline invalid");
                    (void)mBinding.mNavigatingActor->prepareNeighborRestore(
                        i, decoded.neighborLives[i].spawnActor, actorDoorFrames());
                    const auto& attack = decoded.combat->neighborAttacks[i];
                    if (attack.target && std::ranges::none_of(mBinding.mPlayers,
                            [&](auto player) { return player.value() == attack.target; })
                        && (!true || attack.targetKind != 2
                            || std::ranges::find(decoded.combat->npcPlacements, attack.target) == decoded.combat->npcPlacements.end()))
                        throw std::invalid_argument("Native neighbor attack target invalid");
                    const ESM::Weapon* weapon = attack.weapon.empty() ? nullptr
                        : mRuntime.mStore.get<ESM::Weapon>().search(ESM::RefId::stringRefId(attack.weapon));
                    if (!attack.weapon.empty() && !weapon)
                        throw std::invalid_argument("Native neighbor attack weapon absent");
                    if (attack.source && !weapon)
                        throw std::invalid_argument("Native neighbor attack source lacks weapon");
                    const std::array<std::string_view, 3> modes{"chop", "slash", "thrust"};
                    auto clip = mBinding.mNeighborMeleeSet[i](weapon, rangedWeapon(weapon, true) ? "shoot" : modes[attack.direction]);
                    if (attack.identity != clip.identity())
                        throw std::invalid_argument("Native neighbor attack animation differs from binding");
                    clip.restore(attack.state);
                    neighborBaselines.push_back(std::move(inventory));
                }
            }
            auto restoredMelee = mMelee;
            if (decoded.melee && !mBinding.mWeaponMelee) restoredMelee->restore(decoded.melee->state);
            if (decoded.melee && decoded.melee->target
                && std::ranges::none_of(mBinding.mPlayers,
                    [&](PlayerId player) { return player.value() == decoded.melee->target; }))
                throw std::invalid_argument("Native melee target outside bound players");
            if (decoded.combat) for (size_t index = 0; index < playersCount; ++index)
            {
                const auto& value = decoded.combat->playerLives[index];
                if (true != bool(value.player)
                    || (true && (value.player != mBinding.mPlayers[index].value()
                        || value.spawnStats != mCombat->playerLives[index].spawnStats
                        || (value.spawn && !worldDomain(value.spawn->cell())))))
                    throw std::invalid_argument("Player life campaign differs from binding");
            }
            const auto knownCaster = [&](ActorCasterIdentity caster) {
                if (caster.kind == 1)
                    return caster.life && std::ranges::any_of(mBinding.mPlayers,
                        [&](PlayerId player) { return player.value() == caster.id
                            && caster.life <= decoded.combat->playerLives[actor(player)].generation; });
                if (caster.kind != 2 || !caster.life) return false;
                if (true && DynamicActorOwnership::dynamic(caster.id))
                    return caster.life == 1 && (caster.id & DynamicActorOwnership::CounterLimit) != 0
                        && (caster.id & DynamicActorOwnership::CounterLimit) <= mBinding.mDynamicActors.ownership.lastActor;
                if (caster.id == mBinding.mNavigatingActor->actorId())
                    return caster.life <= decoded.life->generation;
                for (size_t i = 0; i < decoded.neighborLives.size(); ++i)
                    if (caster.id == decoded.combat->npcPlacements[i + 1])
                        return caster.life <= decoded.neighborLives[i].generation;
                return false;
            };
            if (true)
                for (const auto& value : decoded.combat->playerLives)
                    for (const auto& event : value.deaths)
                        if (event.killer && !knownCaster({event.killer, event.killerKind, event.killerLife}))
                            throw std::invalid_argument("Player death caster outside bound actors");
            if (true)
            {
                const auto identity = [&](size_t index) -> ActorCasterIdentity {
                    if (index < playersCount) return {mBinding.mPlayers[index].value(), 1, decoded.combat->playerLives[index].generation};
                    return {decoded.combat->npcPlacements.at(index - playersCount), 2,
                        index == playersCount ? decoded.life->generation : decoded.neighborLives.at(index - (playersCount + 1)).generation};
                };
                const auto current = [&](ActorCasterIdentity value, bool alive = true) {
                    for (size_t i = 0; i < decoded.combat->actors.size(); ++i)
                        if (identity(i) == value) return !alive || decoded.combat->actors[i][8][2] > 0;
                    return false;
                };
                for (const auto& entry : mBinding.mDynamicActors.ownership.entries)
                    if (!current(entry.source.owner) || !knownCaster(entry.source.caster)
                        || MWMechanics::getSummonedCreature(ESM::MagicEffect::indexToRefId(int(entry.source.effect)),
                            mRuntime.mStore) != entry.record
                        || std::ranges::none_of(decoded.timedEffects, [&](const auto& effect) {
                            return SummonSourceIdentity{identity(size_t(effect.actor)),
                                {effect.caster, effect.casterKind, effect.casterLife}, effect.source,
                                effect.sourceKind, effect.startTick, effect.ordinal, effect.effectIndex} == entry.source;
                        }))
                        throw std::invalid_argument("Summon ownership source/life differs from actor campaign");
                for (const auto& body : mBinding.mDynamicActors.bodies)
                {
                    if (body.casting && body.casting->targetKind
                        && !current({body.casting->target, body.casting->targetKind, body.casting->targetLife},
                            body.casting->phase < ActorCampaignCast::Released))
                        throw std::invalid_argument("Summon cast target life differs from actor campaign");
                    if (body.enemy.id && (!current(body.enemy) || body.enemy.id == body.collision.actor
                        || body.enemy == std::ranges::find(mBinding.mDynamicActors.ownership.entries,
                            body.collision.actor, &DynamicActorOwnership::Entry::actor)->source.owner))
                        throw std::invalid_argument("Summon enemy life differs from actor campaign");
                }
                for (const auto& attack : decoded.combat->neighborAttacks)
                    if (attack.target && !current({attack.target, attack.targetKind, attack.targetLife}, false))
                        throw std::invalid_argument("Neighbor attack target life differs from actor campaign");
            }
            if (true)
                for (const auto& death : decoded.life->deaths)
                    if (!knownCaster({death.killer, death.killerKind, death.killerLife}))
                        throw std::invalid_argument("Native death caster outside bound actors");
            if (true)
                for (const auto& adjacent : decoded.neighborLives)
                    for (const auto& death : adjacent.deaths)
                        if (!knownCaster({death.killer, death.killerKind, death.killerLife}))
                            throw std::invalid_argument("Native neighbor death caster outside bound actors");
            for (const auto& pending : decoded.projectiles)
            {
                const auto npcCasterValid = [&] {
                    if (pending.casterKind != 2) return true;
                    const auto it = std::ranges::find(decoded.combat->npcPlacements, pending.caster);
                    if (it == decoded.combat->npcPlacements.end()) return false;
                    const size_t k = size_t(it - decoded.combat->npcPlacements.begin());
                    const size_t cIdx = playersCount + k;
                    const auto& cLife = k == 0 ? *decoded.life : decoded.neighborLives.at(k - 1);
                    return pending.casterLife == cLife.generation && !cLife.respawnTick
                        && decoded.combat->actors[cIdx][8][2] > 0
                        && pending.expiresTick >= 90 && pending.expiresTick - 90 >= cLife.bornTick
                        && (pending.targetKind == 1 || pending.targetKind == 2);
                };
                if (true && (!knownCaster({pending.caster, pending.casterKind, pending.casterLife})
                    || !npcCasterValid()
                    || (pending.targetKind == 1 && (!PlayerId::fromValue(pending.target)
                        || std::ranges::none_of(mBinding.mPlayers, [&](PlayerId player) {
                            return player.value() == pending.target && (true
                                ? pending.generation <= decoded.combat->playerLives[actor(player)].generation
                                : pending.generation == decoded.combat->playerLives[actor(player)].generation)
                                && (true || decoded.combat->actors[actor(player)][8][2] > 0);
                        })))
                    || (pending.casterKind == 1 && std::ranges::none_of(mBinding.mPlayers, [&](PlayerId player) {
                        return player.value() == pending.caster && pending.casterLife
                            == decoded.combat->playerLives[actor(player)].generation
                            && decoded.combat->actors[actor(player)][8][2] > 0;
                    }))))
                    throw std::invalid_argument("Native projectile caster or target life unsupported");
                const auto caster = std::ranges::find_if(mBinding.mPlayers,
                    [&](PlayerId player) { return player.value() == pending.caster; });
                if ((pending.casterKind != 2 && caster == mBinding.mPlayers.end())
                    || (pending.targetKind == uint64_t(MagicUseTargetKind::Actor)
                        ? (true
                            ? std::ranges::find(decoded.combat->npcPlacements, pending.target)
                                == decoded.combat->npcPlacements.end()
                            : pending.target != mBinding.mNavigatingActor->actorId())
                        : pending.targetKind == 3 ? (!true || std::ranges::none_of(mBinding.mDoors, [&](const auto& door) { return door.mId == pending.target; }))
                        : pending.targetKind == 4 ? (!true || std::ranges::none_of(mBinding.mContainers, [&](const auto& container) { return container.mId.value() == pending.target; }))
                        : pending.targetKind == 0 ? (!true || pending.target || pending.generation)
                        : (!true || std::ranges::none_of(mBinding.mPlayers,
                            [&](PlayerId id) { return id.value() == pending.target && (pending.casterKind == 2 || id.value() != pending.caster); }))))
                    throw std::invalid_argument("Native projectile identities outside bound actors");
                if (pending.sourceKind == uint64_t(MagicUseSourceKind::Spell))
                {
                    size_t casterOwner = size_t(caster - mBinding.mPlayers.begin());
                    if (pending.casterKind == 2)
                    {
                        const auto found = std::ranges::find_if(mBinding.mContainers,
                            [&](const auto& owner) { return owner.mId.value() == pending.caster; });
                        if (found == mBinding.mContainers.end()) throw std::invalid_argument("Saved projectile caster owner absent");
                        casterOwner = size_t(found - mBinding.mContainers.begin()) + playersCount;
                    }
                    const auto& known = actorSpells(mRuntime.ownerPtr(casterOwner), true ? &mRuntime.mStore : nullptr).mList;
                    size_t matches = 0;
                    for (const auto& id : known)
                        if (!id.empty() && spellRecordId(id) == pending.source)
                        {
                            const auto* selected = mRuntime.mStore.get<ESM::Spell>().search(id);
                            const auto plan = selected ? prepareInstantSpell(*selected, mRuntime.mStore, true, true, true, true, true, true, true, (true && !hasStoryEncounters()), true) : std::nullopt;
                            if (!plan || !plan->effects.hasRange(ESM::RT_Target)
                                || (!true && plan->effects.hasRange(ESM::RT_Touch)))
                                throw std::invalid_argument("Native projectile spell source invalid");
                            if (!true && std::ranges::any_of(plan->effects.effects,
                                    [](const auto& effect) { return effect.mArea != 0; }))
                                throw std::invalid_argument("Native projectile area unsupported by campaign");
                            ++matches;
                        }
                    if (matches != 1) throw std::invalid_argument("Native projectile spell identity ambiguous");
                }
                else
                {
                    const auto* selected = enchantmentBySource(mRuntime.mStore, pending.effectSource);
                    const auto effects = selected && (selected->mData.mType == ESM::Enchantment::WhenUsed
                        || selected->mData.mType == ESM::Enchantment::CastOnce)
                        ? prepareInstantEffects(selected->mEffects, mRuntime.mStore, true, true, false, true, true, true, true, true, (true && !hasStoryEncounters())) : std::nullopt;
                    if (!effects || !effects->hasRange(ESM::RT_Target) || (!true && effects->hasRange(ESM::RT_Touch))
                        || (!true && std::ranges::any_of(effects->effects,
                            [](const auto& effect) { return effect.mArea != 0; })))
                        throw std::invalid_argument("Native projectile enchantment source invalid");
                }
            }
            if (true)
                for (const auto& condition : decoded.combat->conditions)
                {
                    const auto* spell = spellBySource(mRuntime.mStore, condition.source);
                    if (!decoded.tick || !spell || !preparePersistentEffects(*spell, mRuntime.mStore,
                            true,
                            true, (true && !hasStoryEncounters())))
                        throw std::invalid_argument("Native saved condition source unsupported");
                    if (true && condition.nextWorseningMs
                        && !MWMechanics::Spells::hasCorprusEffect(spell))
                        throw std::invalid_argument("Native non-Corprus condition carries a worsening clock");
                }
            std::set<std::tuple<uint64_t, uint64_t, uint64_t>> conditionEffects;
            const auto recoveredOwner = [&](size_t index) {
                if (index < playersCount) return index;
                const auto placement = decoded.combat->npcPlacements.empty()
                    ? mBinding.mNavigatingActor->actorId() : decoded.combat->npcPlacements.at(index - playersCount);
                const auto found = std::ranges::find_if(mBinding.mContainers,
                    [placement](const auto& owner) { return owner.mId.value() == placement; });
                if (found == mBinding.mContainers.end())
                    throw std::invalid_argument("Native effect owner placement missing");
                return size_t(found - mBinding.mContainers.begin()) + playersCount;
            };
            const auto recoveredLife = [&](size_t index) -> const ActorCampaignLife& {
                return index == playersCount ? *decoded.life : decoded.neighborLives.at(index - (playersCount + 1));
            };
            const auto recoveredPlacement = [&](size_t index) {
                return decoded.combat->npcPlacements.empty() ? mBinding.mNavigatingActor->actorId()
                    : decoded.combat->npcPlacements.at(index - playersCount);
            };
            if (true)
                for (const auto& effect : decoded.timedEffects)
                {
                    const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
                    if (aiDispositionEffect(id))
                    {
                        const auto selected = mRuntime.ownerPtr(recoveredOwner(effect.actor));
                        const bool npc = effect.actor < playersCount || selected.getType() == ESM::NPC::sRecordId;
                        const bool undead = effect.actor >= playersCount && !npc
                            && selected.get<ESM::Creature>()->mBase->mData.mType == ESM::Creature::Undead;
                        if (!MWMechanics::validAiEffectTarget(id, npc, effect.actor < playersCount, undead, true))
                            throw std::invalid_argument("Native saved AI effect target invalid");
                    }
                    if ((!true && (movementEffect(id) || aiDispositionEffect(id)))
                        || (!true && (id == ESM::MagicEffect::SunDamage
                        || id == ESM::MagicEffect::ResistCorprusDisease
                        || id == ESM::MagicEffect::WeaknessToCorprusDisease
                        || id == ESM::MagicEffect::CureCorprusDisease)))
                        throw std::invalid_argument("Native saved special effect requires V55");
                    if (!(true && (effect.sourceKind == 3 || effect.sourceKind == 5))
                        && !timedDamage(id) && !timedRestore(id) && !supportedTimedStatus(id)
                        && !(true && expandedCombatEffect(id))
                        && !(true && (movementEffect(id) || aiDispositionEffect(id)))
                        && !(true && (id == ESM::MagicEffect::Telekinesis || id == ESM::MagicEffect::Soultrap))
                        && !(true && MWMechanics::equipmentMagicEffect(id))
                        && !(true && MWMechanics::isSummoningEffect(id))
                        && !(true && (id == ESM::MagicEffect::Corprus
                            || id == ESM::MagicEffect::Vampirism))
                        && !((true || (true && effect.sourceKind == 3))
                            && (id == ESM::MagicEffect::FortifyAttribute || id == ESM::MagicEffect::FortifySkill))
                        && !(true && (id == ESM::MagicEffect::DrainAttribute
                            || id == ESM::MagicEffect::DrainSkill)))
                        throw std::invalid_argument("Native saved actor effect unsupported: "
                            + std::string(id.getRefIdString()) + " source=" + std::to_string(effect.sourceKind)
                            + " duration=" + std::to_string(effect.durationTicks));
                    const bool casterKnown = true
                        ? knownCaster({effect.caster, effect.casterKind, effect.casterLife})
                        : effect.caster == mBinding.mNavigatingActor->actorId()
                        || std::ranges::any_of(mBinding.mPlayers,
                            [&](const auto& player) { return player.value() == effect.caster; });
                    const auto matchesEffect = [&](const ESM::EffectList& list) {
                        for (size_t ordinal = 0; ordinal < list.mList.size(); ++ordinal)
                        {
                            const auto& entry = list.mList[ordinal].mData;
                            const auto argument = !entry.mAttribute.empty() ? uint64_t(ESM::Attribute::refIdToIndex(entry.mAttribute) + 1)
                                : !entry.mSkill.empty() ? uint64_t(ESM::Skill::refIdToIndex(entry.mSkill) + 9) : 0;
                            if (entry.mEffectID == id && (true ? std::max(uint64_t(1), uint64_t(entry.mDuration) * 30) : uint64_t(entry.mDuration) * 30) == effect.durationTicks
                                && (!true || (effect.ordinal == ordinal && effect.argument == argument))) return true;
                        }
                        return false;
                    };
                    bool sourceKnown = false;
                    if (effect.sourceKind == 3)
                        sourceKnown = true
                            && effect.durationTicks == 0 && effect.expiresTick == UINT64_MAX
                            && (true || effect.resistance == 0);
                    else if (effect.sourceKind == 4)
                    {
                        const auto* spell = spellBySource(mRuntime.mStore, effect.source);
                        const auto plan = spell ? preparePersistentEffects(*spell, mRuntime.mStore,
                            true,
                            true, (true && !hasStoryEncounters())) : std::nullopt;
                        if (plan && effect.ordinal < plan->effects.size())
                        {
                            const auto& entry = plan->effects[effect.ordinal];
                            const auto argument = !entry.mAttribute.empty() ? uint64_t(ESM::Attribute::refIdToIndex(entry.mAttribute) + 1)
                                : !entry.mSkill.empty() ? uint64_t(ESM::Skill::refIdToIndex(entry.mSkill) + 9) : 0;
                            const bool noMagnitude = mRuntime.mStore.get<ESM::MagicEffect>().find(id)->mData.mFlags & ESM::MagicEffect::NoMagnitude;
                            const float scale = 1.f - effect.resistance / 100.f;
                            sourceKnown = true && entry.mEffectID == id
                                && entry.mRange == ESM::RT_Self && effect.argument == argument && effect.durationTicks == 0 && effect.expiresTick == UINT64_MAX
                                && (noMagnitude ? effect.magnitude == 1.f
                                    : effect.magnitude >= entry.mMagnMin * scale && effect.magnitude <= entry.mMagnMax * scale)
                                && std::ranges::any_of(decoded.combat->conditions, [&](const auto& condition) {
                                    return sameCondition(condition, effect.actor, effect.source);
                                })
                                && conditionEffects.emplace(effect.actor, effect.source, effect.ordinal).second;
                        }
                    }
                    else if (effect.sourceKind == 5)
                    {
                        const auto* spell = spellBySource(mRuntime.mStore, effect.source);
                        const auto plan = spell ? preparePassiveActorEffects(*spell, mRuntime.mStore,
                            true, true, true,
                            true, (true && !hasStoryEncounters()), true) : std::nullopt;
                        const auto ptr = mRuntime.ownerPtr(recoveredOwner(effect.actor));
                        if (plan && effect.ordinal < plan->effects.size())
                        {
                            const auto& entry = plan->effects[effect.ordinal];
                            const bool noMagnitude = mRuntime.mStore.get<ESM::MagicEffect>().find(id)->mData.mFlags
                                & ESM::MagicEffect::NoMagnitude;
                            sourceKnown = (true || true)
                                && entry.mEffectID == id
                                && actorSpells(ptr, true ? &mRuntime.mStore : nullptr).exists(spell->mId)
                                && (!aiDispositionEffect(id) || MWMechanics::validAiEffectTarget(id,
                                    effect.actor < playersCount || ptr.getType() == ESM::NPC::sRecordId, effect.actor < playersCount,
                                    effect.actor >= playersCount && ptr.getType() == ESM::Creature::sRecordId
                                        && ptr.get<ESM::Creature>()->mBase->mData.mType == ESM::Creature::Undead, true))
                                && effect.caster == (effect.actor >= playersCount
                                    ? recoveredPlacement(effect.actor)
                                    : mBinding.mPlayers[size_t(effect.actor)].value())
                                && effect.resistance == 0.f && effect.argument == (!entry.mAttribute.empty()
                                    ? uint64_t(ESM::Attribute::refIdToIndex(entry.mAttribute) + 1)
                                    : !entry.mSkill.empty() ? uint64_t(ESM::Skill::refIdToIndex(entry.mSkill) + 9) : 0)
                                && effect.durationTicks == 0 && effect.expiresTick == UINT64_MAX
                                && (noMagnitude ? (effect.magnitude == 1.f
                                        || ((true || id == ESM::MagicEffect::Invisibility) && effect.magnitude == 0.f))
                                    : (true && effect.magnitude == 0.f) || effect.magnitude >= entry.mMagnMin
                                        && effect.magnitude <= entry.mMagnMax);
                        }
                    }
                    else if (effect.sourceKind == 0)
                    {
                        for (const auto& spell : mRuntime.mStore.get<ESM::Spell>())
                            if ((spell.mData.mType == ESM::Spell::ST_Spell
                                    || true && spell.mData.mType == ESM::Spell::ST_Power)
                                && spellRecordId(spell.mId) == effect.source)
                                sourceKnown |= matchesEffect(spell.mEffects);
                    }
                    else if (const auto* enchantment = enchantmentBySource(mRuntime.mStore, effect.source);
                        enchantment && (effect.sourceKind == 2
                            ? enchantment->mData.mType == ESM::Enchantment::WhenStrikes
                            : enchantment->mData.mType == ESM::Enchantment::WhenUsed
                                || enchantment->mData.mType == ESM::Enchantment::CastOnce))
                        sourceKnown |= matchesEffect(enchantment->mEffects);
                    const bool constantCaster = !true || effect.sourceKind < 3
                        || (effect.actor >= playersCount
                            ? effect.casterKind == 2 && effect.caster == recoveredPlacement(effect.actor)
                                && effect.casterLife == recoveredLife(effect.actor).generation
                            : effect.casterKind == 1 && effect.caster == mBinding.mPlayers[effect.actor].value()
                                && effect.casterLife == decoded.combat->playerLives[effect.actor].generation);
                    bool launchLifeKnown = true;
                    if (true && casterKnown && effect.casterKind == 2)
                    {
                        std::optional<size_t> casterIndex;
                        for (size_t i = playersCount; i < decoded.combat->actors.size(); ++i)
                            if (recoveredPlacement(i) == effect.caster) casterIndex = i;
                        if (!casterIndex) launchLifeKnown = true
                            && DynamicActorOwnership::dynamic(effect.caster) && knownCaster({effect.caster, 2, effect.casterLife});
                        else
                        {
                            const auto& life = recoveredLife(*casterIndex);
                            launchLifeKnown = effect.casterLife == life.generation
                                ? effect.startTick >= life.bornTick
                                : effect.casterLife < life.generation
                                    && effect.startTick <= life.deaths.at(size_t(effect.casterLife - 1)).tick;
                            if (effect.casterLife > 1 && effect.casterLife - 2 < life.deaths.size())
                                launchLifeKnown &= effect.startTick > life.deaths.at(size_t(effect.casterLife - 2)).tick;
                        }
                    }
                    if (true && casterKnown && effect.casterKind == 1)
                    {
                        const auto& value = decoded.combat->playerLives[actor(PlayerId::fromValue(effect.caster).value())];
                        launchLifeKnown = effect.casterLife == value.generation
                            ? effect.startTick >= value.bornTick
                            : effect.startTick <= value.deaths.at(size_t(effect.casterLife - 1)).tick;
                        if (effect.casterLife > 1)
                            launchLifeKnown &= effect.startTick > value.deaths.at(size_t(effect.casterLife - 2)).tick;
                    }
                    if (true)
                    {
                        uint64_t expected = 0;
                        if (absorbStat(id) || absorbDynamic(id) >= 0)
                        {
                            if (effect.casterKind == 2)
                            {
                                for (size_t i = playersCount; i < decoded.combat->actors.size(); ++i)
                                    if (effect.caster == recoveredPlacement(i)
                                        && effect.casterLife == recoveredLife(i).generation
                                        && decoded.combat->actors[i][8][2] > 0) expected = i + 1;
                            }
                            else if (effect.casterKind == 1)
                                for (size_t i = 0; i < mBinding.mPlayers.size(); ++i)
                                    if (mBinding.mPlayers[i].value() == effect.caster
                                        && effect.casterLife == decoded.combat->playerLives[i].generation
                                        && (!true || decoded.combat->actors[i][8][2] > 0)) expected = i + 1;
                        }
                        if (effect.beneficiary != expected)
                            throw std::invalid_argument("Native absorb beneficiary life invalid");
                    }
                    if (!casterKnown || !sourceKnown || !constantCaster || !launchLifeKnown
                        || (!(true ? decoded.combat->levitationEnabled
                                : mBinding.mLevitationEnabled) && id == ESM::MagicEffect::Levitate))
                        throw std::invalid_argument("Native saved actor effect source invalid: " + id.toDebugString()
                            + " kind=" + std::to_string(effect.sourceKind) + " actor=" + std::to_string(effect.actor)
                            + " known=" + std::to_string(sourceKnown) + " caster=" + std::to_string(casterKnown)
                            + " constant=" + std::to_string(constantCaster) + " launch=" + std::to_string(launchLifeKnown));
                }
            if (true)
            {
                for (const auto& application : decoded.combat->passiveApplications)
                {
                    const auto effect = std::ranges::find_if(decoded.timedEffects, [&](const auto& value) {
                        return value.actor == application.actor && value.source == application.source && value.sourceKind == application.kind
                            && value.ordinal == application.ordinal && value.startTick == application.startTick;
                    });
                    if (effect == decoded.timedEffects.end()) throw std::invalid_argument("Native saved passive application source missing");
                    const auto id = ESM::MagicEffect::indexToRefId(int(effect->effectIndex));
                    if (!passiveActionEffect(id) || !(mRuntime.mStore.get<ESM::MagicEffect>().find(id)->mData.mFlags & ESM::MagicEffect::AppliedOnce))
                        throw std::invalid_argument("Native saved passive application behavior invalid");
                }
                for (const auto& clock : decoded.combat->passiveCorprus)
                {
                    const auto marker = std::ranges::find_if(decoded.timedEffects, [&](const auto& effect) {
                        return effect.actor == clock.actor && effect.source == clock.source && effect.sourceKind == clock.kind
                            && effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Corprus));
                    });
                    if (marker == decoded.timedEffects.end() || bool(clock.nextMs) != (marker->magnitude > 0)
                        || clock.observedMs > decoded.combat->powerClockMs)
                        throw std::invalid_argument("Native saved passive Corprus source invalid");
                }
                for (const auto& effect : decoded.timedEffects)
                    if ((effect.sourceKind == 3 || effect.sourceKind == 5) && effect.effectIndex
                            == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Corprus))
                        && std::ranges::none_of(decoded.combat->passiveCorprus, [&](const auto& clock) {
                            return effect.actor == clock.actor && effect.source == clock.source && effect.sourceKind == clock.kind;
                        })) throw std::invalid_argument("Native saved passive Corprus clock missing");
            }
            EquipmentBytes retained(reinterpret_cast<const char*>(image.data()), reinterpret_cast<const char*>(image.data()+image.size()));
            recoverAreas(std::as_bytes(decoded.inventory), references, decoded.actor,
                [&](const EquipmentSessionValues& session) {
                for (const auto& route : mBinding.mQuestItemSources)
                {
                    const auto index = container(ContainerId::fromValue(route.container));
                    const auto& objects = session.mContainers.at(index).mObjects;
                    const auto source = std::ranges::find(objects, route.item,
                        [](const auto& object) { return object.mRef.mRefID; });
                    if (std::ranges::count(objects, route.item,
                            [](const auto& object) { return object.mRef.mRefID; }) != 1
                        || source->mRef.mCount != route.count)
                        throw std::invalid_argument("Saved quest acquisition source depleted or ambiguous");
                }
                if (true)
                {
                    std::set<ESM::RefNum> owned;
                    std::map<ESM::RefNum, std::pair<size_t, MWMechanics::BoundEquipmentItem>> links;
                    for (const auto& effect : decoded.timedEffects)
                    {
                        const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
                        const auto settings = MWMechanics::boundEquipmentSettings(id);
                        const size_t owner = recoveredOwner(size_t(effect.actor));
                        const auto& values = owner < playersCount ? session.mActors[owner] : session.mContainers.at(owner - playersCount);
                        if (decoded.combat->actors[effect.actor][8][2] <= 0
                            && std::ranges::any_of(effect.boundItems, [](const auto& item) { return item.item.isSet(); }))
                            throw std::invalid_argument("Saved dead actor retains equipment magic");
                        for (size_t i = 0; i < effect.boundItems.size(); ++i)
                        {
                            const auto& bound = effect.boundItems[i];
                            // Permanent sources retain a completed failed attempt,
                            // matching stock invalid effects until their source is
                            // replaced. They must not allocate/retry every frame.
                            if (effect.equipmentApplied && (effect.sourceKind == 3 || effect.sourceKind == 5)
                                && std::ranges::none_of(effect.boundItems, [](const auto& item) { return item.item.isSet(); }))
                                continue;
                            if (!effect.equipmentApplied || i >= settings.size())
                            {
                                if (bound.item.isSet()) throw std::invalid_argument("Saved equipment source owns unexpected item");
                                continue;
                            }
                            const auto item = std::ranges::find(values.mObjects, bound.item,
                                [](const auto& value) { return value.mRef.mRefNum; });
                            const auto expected = ESM::RefId::stringRefId(mRuntime.mStore.get<ESM::GameSetting>().find(settings[i])->mValue.getString());
                            if (!bound.item.isSet() || !owned.insert(bound.item).second || item == values.mObjects.end()
                                || item->mRef.mRefID != expected || item->mRef.mCount != 1)
                                throw std::invalid_argument("Saved bound item ownership differs from inventory");
                            const auto record = MWWorld::inventoryItemRecord(mRuntime.mStore, expected);
                            if (bound.slot < 0 || !record.mSlots.contains(bound.slot)
                                || bound.previous == bound.item || (bound.previous.isSet() != !bound.previousRecord.empty()))
                                throw std::invalid_argument("Saved bound restoration link invalid");
                            if (!bound.previousRecord.empty()
                                && !MWWorld::inventoryItemRecord(mRuntime.mStore, bound.previousRecord).mSlots.contains(bound.slot))
                                throw std::invalid_argument("Saved bound restoration slot differs from record");
                            const auto previous = std::ranges::find(values.mObjects, bound.previous,
                                [](const auto& value) { return value.mRef.mRefNum; });
                            if (previous != values.mObjects.end() && previous->mRef.mRefID != bound.previousRecord)
                                throw std::invalid_argument("Saved bound restoration record changed");
                            links.emplace(bound.item, std::pair{owner, bound});
                        }
                    }
                    for (const auto& [identity, link] : links)
                    {
                        std::set<ESM::RefNum> visited{identity};
                        auto previous = link.second.previous;
                        for (auto found = links.find(previous); found != links.end(); found = links.find(previous))
                        {
                            if (!visited.insert(previous).second || found->second.first != link.first
                                || found->second.second.slot != link.second.slot)
                                throw std::invalid_argument("Saved bound restoration chain invalid");
                            previous = found->second.second.previous;
                        }
                    }
                }
                if (true)
                    for (size_t i = 0; i < playersCount; ++i)
                    {
                        const auto& social = decoded.combat->players[i];
                        ESM::RefId previous;
                        for (const auto& faction : social.factions)
                        {
                            if (!mRuntime.mStore.get<ESM::Faction>().search(faction.id)
                                || (!previous.empty() && !(previous < faction.id)))
                                throw std::invalid_argument("Saved player faction differs from content");
                            previous = faction.id;
                        }
                        if (!social.selectedSpell.empty()
                            && (!mRuntime.mStore.get<ESM::Spell>().search(social.selectedSpell)
                                || !actorSpells(mRuntime.ownerPtr(i), true ? &mRuntime.mStore : nullptr).exists(social.selectedSpell)))
                            throw std::invalid_argument("Saved player selected spell differs from content");
                        if (social.selectedEnchantedItem && std::ranges::none_of(session.mActors[i].mObjects,
                            [&](const auto& item) {
                                if (item.mRef.mCount <= 0
                                    || wireId(item.mRef.mRefNum).value() != social.selectedEnchantedItem) return false;
                                const auto record = MWWorld::inventoryItemRecord(mRuntime.mStore, item.mRef.mRefID);
                                return !record.mEnchant.empty()
                                    && mRuntime.mStore.get<ESM::Enchantment>().search(record.mEnchant);
                            }))
                            throw std::invalid_argument("Saved player selected item differs from inventory");
                        if (true && social.mark
                            && !worldDomain(social.mark->cell()))
                            throw std::invalid_argument("Saved player mark outside bound world");
                        if (true)
                        {
                            if (social.werewolf != social.normalSkills.has_value()
                                || social.werewolf != social.normalAttributes.has_value())
                                throw std::invalid_argument("Saved werewolf stat state invalid");
                            const auto& inventory = session.mActors[i];
                            if (social.werewolf)
                            {
                                const auto robe = inventory.mSlots[MWWorld::InventoryStore::Slot_Robe];
                                const auto item = std::ranges::find(inventory.mObjects, robe,
                                    [](const auto& object) { return object.mRef.mRefNum; });
                                if (!robe.isSet() || item == inventory.mObjects.end()
                                    || item->mRef.mRefID != ESM::RefId::stringRefId("werewolfrobe")
                                    || std::ranges::any_of(inventory.mSlots, [robe](ESM::RefNum slot) {
                                        return slot.isSet() && slot != robe;
                                    })) throw std::invalid_argument("Saved werewolf equipment invalid");
                            }
                            for (const auto& engagement : social.engagements)
                                if (std::ranges::none_of(mBinding.mCrimeWitnesses, [&](const auto& witness) {
                                    return witness.placement == engagement.witness;
                                }) && (DynamicActorOwnership::dynamic(engagement.witness)
                                    || std::ranges::find(decoded.combat->npcPlacements, engagement.witness)
                                        == decoded.combat->npcPlacements.end()))
                                    throw std::invalid_argument("Saved crime witness differs from content");
                        }
                    }
                if (decoded.combat) for (const auto& arrow : decoded.combat->arrows)
                {
                    const auto* weapon = mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(arrow.weapon));
                    const auto* ammo = mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(arrow.ammoRecord));
                    const auto caster = arrow.casterKind == 2
                        ? size_t(std::ranges::find(decoded.combat->npcPlacements, arrow.caster)
                            - decoded.combat->npcPlacements.begin()) + playersCount : 0;
                    if ((arrow.casterKind == 1
                            ? std::ranges::none_of(mBinding.mPlayers, [&](PlayerId id) { return id.value() == arrow.caster
                                && arrow.casterLife <= decoded.combat->playerLives[actor(id)].generation
                                && (arrow.terminal || (arrow.casterLife == decoded.combat->playerLives[actor(id)].generation
                                    && (!true || decoded.combat->actors[actor(id)][8][2] > 0))); })
                            : caster >= decoded.combat->actors.size()
                                || arrow.casterLife > (caster == playersCount ? decoded.life->generation
                                    : decoded.neighborLives.at(caster - (playersCount + 1)).generation))
                        || (true && arrow.casterKind == 1
                            && !arrow.target && !arrow.targetLife ? false : arrow.targetKind == 1
                            ? std::ranges::none_of(mBinding.mPlayers, [&](PlayerId id) { return id.value() == arrow.target
                                && arrow.targetLife <= decoded.combat->playerLives[actor(id)].generation
                                && (arrow.terminal || arrow.targetLife == decoded.combat->playerLives[actor(id)].generation); })
                            : true
                            ? std::ranges::find(decoded.combat->npcPlacements, arrow.target)
                                == decoded.combat->npcPlacements.end()
                            : arrow.target != mBinding.mNavigatingActor->actorId())
                        || (arrow.casterKind == 2 && !arrow.terminal
                            && (arrow.casterLife != (caster == playersCount ? decoded.life->generation
                                    : decoded.neighborLives.at(caster - (playersCount + 1)).generation)
                                || (caster == playersCount ? decoded.life->respawnTick
                                    : decoded.neighborLives.at(caster - (playersCount + 1)).respawnTick)
                                || decoded.combat->actors[caster][8][2] <= 0))
                        || (arrow.source == arrow.ammunition) != (weapon->mData.mType == ESM::Weapon::MarksmanThrown)
                        || !rangedWeapon(weapon, true)
                        || !rangedSources(*weapon, *ammo, mRuntime.mStore, mBinding))
                        throw std::invalid_argument("Saved bow projectile source invalid");
                    if (true)
                    {
                        const float speed = MWMechanics::projectileLaunchSpeed(mRuntime.mStore,
                            weapon->mData.mType == ESM::Weapon::MarksmanThrown, arrow.strength);
                        if (!std::isfinite(speed) || speed <= 0 || speed > 50000
                            || arrow.steps / 2 + arrow.steps % 2 > decoded.tick - arrow.releaseTick
                            || (arrow.terminal && !arrow.steps))
                            throw std::invalid_argument("Saved physical flight clock invalid");
                        osg::Vec3f velocity(arrow.direction[0] * speed, arrow.direction[1] * speed, arrow.direction[2] * speed);
                        for (uint64_t i = 0; i < arrow.steps; ++i)
                            velocity = MWMechanics::advanceProjectileVelocity(velocity, 1.f / 60);
                        for (size_t axis = 0; axis < 3; ++axis)
                            if (velocity[axis] != arrow.velocity[axis])
                                throw std::invalid_argument("Saved physical projectile velocity changed");
                    }
                }
                if (!mBinding.mPlayerMelee.empty() && mBinding.mPlayerMelee[0])
                    for (size_t i = 0; i < decoded.combat->swings.size(); ++i)
                    {
                        if (!decoded.combat->swings[i]) continue;
                        const auto& swing = *decoded.combat->swings[i];
                        const auto* weapon = swing.weapon.empty() ? nullptr
                            : mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(swing.weapon));
                        const std::array<std::string_view, 3> directions{"chop", "slash", "thrust"};
                        auto clip = mBinding.mPlayerMelee[i](weapon, directions[swing.direction]);
                        if (clip.identity() != swing.identity
                            || (swing.state.mReleased && swing.state.mStrength != swing.strength))
                            throw std::invalid_argument("Saved player swing clip differs from bound source");
                        clip.restore(swing.state);
                        if (true)
                        {
                            const bool bow = rangedWeapon(weapon, true);
                            if (bow != bool(swing.ammunition))
                                throw std::invalid_argument("Saved bow ammunition binding missing");
                            if (bow)
                            {
                                const auto* ammo = mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(swing.ammoRecord));
                                if (!rangedSources(*weapon, *ammo, mRuntime.mStore, mBinding)
                                    || (swing.source == swing.ammunition) != (weapon->mData.mType == ESM::Weapon::MarksmanThrown))
                                    throw std::invalid_argument("Saved bow source is unsupported");
                            }
                            const auto arrow = std::ranges::find_if(decoded.combat->arrows, [&](const auto& value) {
                                return value.caster == mBinding.mPlayers[i].value() && value.command == swing.command;
                            });
                            if ((bow && swing.state.mHit) != (arrow != decoded.combat->arrows.end())
                                || (arrow != decoded.combat->arrows.end()
                                    && (arrow->source != swing.source || arrow->ammunition != swing.ammunition
                                        || arrow->weapon != swing.weapon || arrow->ammoRecord != swing.ammoRecord
                                        || arrow->targetLife != swing.targetLife || arrow->strength != swing.strength)))
                                throw std::invalid_argument("Saved bow release and projectile disagree");
                        }
                        if (!swing.pending()) continue;
                        if (!swing.state.mHit)
                        {
                            const auto& values = session.mActors[i];
                            if (swing.ammunition)
                            {
                                const auto* ammo = equippedAmmunition(values, mRuntime.mStore, *weapon,
                                    mBinding);
                                if (!ammo || wireId(ammo->mRef.mRefNum).value() != swing.ammunition
                                    || ammo->mRef.mRefID != ESM::RefId::stringRefId(swing.ammoRecord))
                                    throw std::invalid_argument("Saved bow ammunition changed before release");
                            }
                            const auto slot = values.mSlots[MWWorld::InventoryStore::Slot_CarriedRight];
                            if (swing.source != (slot.isSet() ? wireId(slot).value() : 0))
                                throw std::invalid_argument("Saved player swing source is no longer equipped");
                            if (swing.source && std::ranges::none_of(values.mObjects, [&](const auto& item) {
                                    return item.mRef.mRefNum == slot && item.mRef.mCount > 0
                                        && item.mRef.mRefID == weapon->mId;
                                })) throw std::invalid_argument("Saved player swing weapon identity changed");
                            const bool untargeted = !swing.target;
                            const auto victim = untargeted ? size_t(0)
                                : size_t(std::ranges::find(decoded.combat->npcPlacements, swing.target)
                                    - decoded.combat->npcPlacements.begin()) + playersCount;
                            if (!untargeted && (victim >= decoded.combat->actors.size()
                                || swing.targetLife != (victim == playersCount ? decoded.life->generation
                                    : decoded.neighborLives[victim - (playersCount + 1)].generation)
                                || decoded.combat->actors[victim][8][2] <= 0))
                                throw std::invalid_argument("Saved player swing target life invalid");
                        }
                        if (decoded.combat->actors[i][8][2] <= 0 || decoded.combat->knockedDown[i]
                            || hasParalysis(decoded.timedEffects, i)
                            || decoded.combat->hitRecoveryTicks[i])
                            throw std::invalid_argument("Saved player swing is incapacitated");
                    }
                if (mBinding.mWeaponMelee)
                {
                    const auto& values = session.mContainers.at(mCombatNpcOwner - playersCount);
                    restoredMelee = mIdleMelee;
                    if (!decoded.melee->target && (decoded.melee->identity != restoredMelee->identity()
                            || decoded.melee->state != restoredMelee->snapshot()))
                        throw std::invalid_argument("Saved idle weapon swing is not at rest");
                    if (decoded.melee->target)
                    {
                        const auto match = [&](const ESM::Weapon* weapon) {
                            if (rangedWeapon(weapon, true))
                            {
                                auto animation = mBinding.mWeaponMelee(weapon, "shoot");
                                if (animation.identity() != decoded.melee->identity) return false;
                                restoredMelee = std::move(animation); return true;
                            }
                            const std::array<std::string_view, 3> modes{"chop", "slash", "thrust"};
                            for (size_t i = 0; i < (true ? modes.size() : 1); ++i)
                            {
                                auto animation = mBinding.mWeaponMelee(weapon,
                                    true ? modes[i] : std::string_view{});
                                if (animation.identity() != decoded.melee->identity) continue;
                                restoredMelee = std::move(animation); return true;
                            }
                            return false;
                        };
                        bool found = (decoded.melee->state.mHit
                            || !values.mSlots[MWWorld::InventoryStore::Slot_CarriedRight].isSet()) && match(nullptr);
                        for (const auto& item : values.mObjects)
                        {
                            if (found) break;
                            if (item.mRef.mCount <= 0 || mRuntime.mStore.find(item.mRef.mRefID) != ESM::Weapon::sRecordId
                                || (!decoded.melee->state.mHit && item.mRef.mRefNum != values.mSlots[MWWorld::InventoryStore::Slot_CarriedRight])) continue;
                            const auto* weapon = mRuntime.mStore.get<ESM::Weapon>().find(item.mRef.mRefID);
                            if (MWMechanics::getWeaponType(weapon->mData.mType)->mWeaponClass != ESM::WeaponType::Melee
                                && !rangedWeapon(weapon, true)) continue;
                            found = match(weapon);
                        }
                        if (!found) throw std::invalid_argument("Saved native swing has no bound weapon source");
                    }
                    restoredMelee->restore(decoded.melee->state);
                }
                {
                    const auto neighbors = mBinding.mNavigatingActor->neighborSnapshots();
                    for (size_t i = 0; i < neighbors.size(); ++i)
                    {
                        const auto& attack = decoded.combat->neighborAttacks[i];
                        if (!attack.source || attack.state.mHit) continue;
                        const auto* weapon = mRuntime.mStore.get<ESM::Weapon>().search(ESM::RefId::stringRefId(attack.weapon));
                        const auto found = std::ranges::find_if(mBinding.mContainers, [&](const auto& owner) {
                            return owner.mId.value() == neighbors[i].mActor;
                        });
                        const auto& liveObjects = session.mContainers.at(size_t(found - mBinding.mContainers.begin())).mObjects;
                        if (!weapon || (std::ranges::none_of(liveObjects, [&](const auto& item) {
                                return wireId(item.mRef.mRefNum).value() == attack.source
                                    && item.mRef.mRefID == weapon->mId;
                            }) && std::ranges::none_of(neighborBaselines[i].mObjects, [&](const auto& item) {
                                return wireId(item.mRef.mRefNum).value() == attack.source
                                    && item.mRef.mRefID == weapon->mId;
                            })))
                            throw std::invalid_argument("Native neighbor attack source changed");
                    }
                }
                if (true)
                {
                    for (size_t actorIndex = 0; actorIndex < decoded.combat->actors.size(); ++actorIndex)
                    {
                        if (actorIndex < playersCount && ((true && !mBinding.mCharacters[actorIndex])
                            || (true && decoded.combat->actors[actorIndex][8][2] <= 0))) continue;
                        const size_t recOwner = recoveredOwner(actorIndex);
                        const auto& values = actorIndex < playersCount ? session.mActors[actorIndex]
                            : session.mContainers.at(recOwner - playersCount);
                        const auto [isNpc, isUndead] = actorIndex < playersCount
                            ? std::pair{false, false} : aiActorKind(mRuntime.ownerPtr(recOwner));
                        reconcileConstants(values, actorIndex, {actorIndex >= playersCount
                            ? recoveredPlacement(actorIndex) : mBinding.mPlayers[actorIndex].value(),
                            actorIndex >= playersCount ? 2u : 1u,
                            actorIndex >= playersCount ? recoveredLife(actorIndex).generation
                                : decoded.combat->playerLives[actorIndex].generation},
                            decoded.tick, mRuntime.mStore, true, decoded.timedEffects, nullptr,
                            true, true, true,
                            true, isNpc, isUndead,
                            true ? decoded.combat->levitationEnabled
                                : mBinding.mLevitationEnabled, true,
                                true, (true && !hasStoryEncounters()), true);
                    }
                }
                if (true || true)
                    for (size_t actorIndex = 0; actorIndex < decoded.combat->actors.size(); ++actorIndex)
                        if ((actorIndex >= playersCount || !true || mBinding.mCharacters[actorIndex])
                            && (!true || actorIndex >= playersCount || decoded.combat->actors[actorIndex][8][2] > 0))
                        {
                            const size_t recOwner = recoveredOwner(actorIndex);
                            const auto [isNpc, isUndead] = actorIndex < playersCount
                                ? std::pair{false, false} : aiActorKind(mRuntime.ownerPtr(recOwner));
                            reconcilePassiveActorEffects(mRuntime.ownerPtr(recOwner),
                                actorIndex, {actorIndex >= playersCount ? recoveredPlacement(actorIndex)
                                        : mBinding.mPlayers[actorIndex].value(), actorIndex >= playersCount ? 2u : 1u,
                                    actorIndex >= playersCount ? recoveredLife(actorIndex).generation
                                        : decoded.combat->playerLives[actorIndex].generation}, decoded.tick,
                                mRuntime.mStore, decoded.timedEffects, nullptr,
                                true, true,
                                isNpc, isUndead,
                                true ? decoded.combat->levitationEnabled
                                    : mBinding.mLevitationEnabled, true,
                                true, (true && !hasStoryEncounters()), true, true);
                        }
                if (true)
                    for (size_t i = 0; i < playersCount; ++i)
                    {
                        const auto& pending = decoded.combat->playerCasts[i];
                        if (!pending) continue;
                        const auto& cast = *pending;
                        std::optional<PreparedInstantEffects> effects;
                        if (cast.sourceKind == uint64_t(MagicUseSourceKind::Spell))
                        {
                            for (const auto& id : actorSpells(mRuntime.ownerPtr(i), true ? &mRuntime.mStore : nullptr).mList)
                                if (spellRecordId(id) == cast.source)
                                {
                                    if (effects) throw std::invalid_argument("Saved player spell identity ambiguous");
                                    const auto* spell = mRuntime.mStore.get<ESM::Spell>().search(id);
                                    const auto plan = spell ? prepareInstantSpell(*spell, mRuntime.mStore, true, true,
                                        true,
                                        true,
                                        (cast.targetKind == uint64_t(MagicUseTargetKind::Door)
                                            || cast.targetKind == uint64_t(MagicUseTargetKind::Container) || true),
                                        true,
                                        true, (true && !hasStoryEncounters()), true) : std::nullopt;
                                    if (plan) effects = plan->effects;
                                }
                        }
                        else if (cast.phase < ActorCampaignCast::Released)
                        {
                            for (const auto& item : session.mActors[i].mObjects)
                                if (item.mRef.mCount > 0 && wireId(item.mRef.mRefNum).value() == cast.source)
                                {
                                    MWWorld::ManualRef reference(mRuntime.mStore, item.mRef.mRefID);
                                    const auto ptr = reference.getPtr();
                                    const auto* enchantment = mRuntime.mStore.get<ESM::Enchantment>().search(ptr.getClass().getEnchantment(ptr));
                                    if (enchantment && (enchantment->mData.mType == ESM::Enchantment::WhenUsed
                                            || (enchantment->mData.mType == ESM::Enchantment::CastOnce && ptr.getClass().getScript(ptr).empty())))
                                        effects = prepareInstantEffects(enchantment->mEffects, mRuntime.mStore, true,
                                            true,
                                            false,
                                            true,
                                            true,
                                            (cast.targetKind == uint64_t(MagicUseTargetKind::Door)
                                                || cast.targetKind == uint64_t(MagicUseTargetKind::Container) || true),
                                            true,
                                            true, (true && !hasStoryEncounters()));
                                }
                        }
                        else continue; // Released items may have been consumed or transferred.
                        if (!effects || uint64_t(effects->effects.front().mRange) != cast.range
                            || (cast.targetKind == uint64_t(MagicUseTargetKind::Self)
                                ? (true ? (!true && effects->hasRange(ESM::RT_Target)) : !effects->onlyRange(ESM::RT_Self))
                                : effects->onlyRange(ESM::RT_Self)))
                            throw std::invalid_argument("Saved player cast source/range invalid");
                        if ((cast.targetKind == uint64_t(MagicUseTargetKind::Door)
                                || cast.targetKind == uint64_t(MagicUseTargetKind::Container))
                            && ((cast.targetKind == uint64_t(MagicUseTargetKind::Door)
                                    ? std::ranges::none_of(mBinding.mDoors, [&](const auto& door) {
                                        return door.mId == cast.target;
                                    })
                                    : std::ranges::none_of(mBinding.mContainers, [&](const auto& container) {
                                        return container.mId.value() == cast.target && container.mPlacement
                                            && mRuntime.mStore.get<ESM::Container>().search(container.mBase);
                                    })) || (!true && (effects->effects.size() != 1
                                || (effects->effects.front().mEffectID != ESM::MagicEffect::Lock
                                    && effects->effects.front().mEffectID != ESM::MagicEffect::Open)
                                || effects->effects.front().mRange != ESM::RT_Touch
                                || effects->effects.front().mArea || effects->effects.front().mDuration))))
                            throw std::invalid_argument("Saved door cast source/target invalid");
                    }
                const auto validateCast = [&](const ActorCampaignCast& cast, size_t index, size_t owner) {
                if (true && index > playersCount && index - (playersCount + 1) < mBinding.mStaticNeighbors)
                {
                    const auto timing = mBinding.mDynamicCasts.at(cast.actor).ranges.at(cast.range);
                    if (cast.life != recoveredLife(index).generation || cast.elapsed >= timing.stopTicks
                        || (cast.phase >= ActorCampaignCast::Released
                            ? cast.elapsed < timing.releaseTicks : cast.elapsed >= timing.releaseTicks))
                        throw std::invalid_argument("Saved cell actor cast clock/life invalid");
                }
                if (recoveredLife(index).respawnTick || decoded.combat->actors[index][8][2] <= 0
                    || hasParalysis(decoded.timedEffects, index)
                    || decoded.combat->knockedDown[index] || decoded.combat->hitRecoveryTicks[index]
                    || (cast.targetKind == uint64_t(MagicUseTargetKind::Player)
                        && std::ranges::none_of(mBinding.mPlayers, [&](auto id) { return id.value() == cast.target; })))
                    throw std::invalid_argument("Native saved cast life/target invalid");
                std::optional<PreparedInstantEffects> effects;
                if (cast.sourceKind == uint64_t(MagicUseSourceKind::Spell))
                {
                    const auto& known = actorSpells(mRuntime.ownerPtr(owner), true ? &mRuntime.mStore : nullptr).mList;
                    for (const auto& id : known) if (spellRecordId(id) == cast.source)
                    {
                        if (effects) throw std::invalid_argument("Native saved cast source ambiguous");
                        const auto* source = mRuntime.mStore.get<ESM::Spell>().search(id);
                        const auto plan = source ? prepareInstantSpell(*source, mRuntime.mStore, true, true, true, true, true, true, true, (true && !hasStoryEncounters()), true) : std::nullopt;
                        if (plan) effects = plan->effects;
                    }
                }
                else
                {
                    const auto& values = session.mContainers.at(owner - playersCount);
                    for (const auto& item : values.mObjects)
                        if (item.mRef.mCount > 0 && wireId(item.mRef.mRefNum).value() == cast.source
                            && std::ranges::find(values.mSlots, item.mRef.mRefNum) != values.mSlots.end())
                        {
                            MWWorld::ManualRef reference(mRuntime.mStore, item.mRef.mRefID);
                            const auto ptr = reference.getPtr();
                            const auto* enchantment = mRuntime.mStore.get<ESM::Enchantment>().search(ptr.getClass().getEnchantment(ptr));
                            if (enchantment && enchantment->mData.mType == ESM::Enchantment::WhenUsed)
                                effects = prepareInstantEffects(enchantment->mEffects, mRuntime.mStore, true, true, false, true, true, true, true, true, (true && !hasStoryEncounters()));
                        }
                }
                if (!effects || uint64_t(effects->effects.front().mRange) != cast.range
                    || ((cast.targetKind == uint64_t(MagicUseTargetKind::Self)) != effects->onlyRange(ESM::RT_Self)))
                    throw std::invalid_argument("Native saved cast source/range invalid");
                };
                if (decoded.casting) validateCast(*decoded.casting, playersCount, mCombatNpcOwner);
                if (decoded.combat) for (size_t i = 0; i < decoded.combat->neighborCasts.size(); ++i)
                    if (decoded.combat->neighborCasts[i]) validateCast(*decoded.combat->neighborCasts[i], i + playersCount + 1, recoveredOwner(i + playersCount + 1));
                for (const auto& body : mBinding.mDynamicActors.bodies)
                    if (body.casting)
                    {
                        const auto at = std::ranges::find(decoded.combat->npcPlacements, body.collision.actor);
                        const auto owner = std::ranges::find_if(mBinding.mContainers,
                            [&](const auto& owner) { return owner.mId.value() == body.collision.actor; });
                        if (at == decoded.combat->npcPlacements.end() || owner == mBinding.mContainers.end())
                            throw std::invalid_argument("Dynamic saved cast actor absent");
                        validateCast(*body.casting, size_t(at - decoded.combat->npcPlacements.begin()) + playersCount,
                            size_t(owner - mBinding.mContainers.begin()) + playersCount);
                    }
            });
            mMelee = std::move(restoredMelee);
            mMeleeTarget = decoded.melee ? decoded.melee->target : 0;
            mMeleeContacted = decoded.melee && decoded.melee->contact;
            mCombat = decoded.combat;
            if (true) mCombat->npcTargetLife = decoded.melee->targetLife;
            mLife = decoded.life;
            mNeighborLives = std::move(decoded.neighborLives);
            mProjectiles = decoded.projectiles;
            mTimedEffects = std::move(decoded.timedEffects);
            mNpcCast = decoded.casting;
            mRespawnInventory.swap(baseline);
            mNeighborRespawnInventory.swap(neighborBaselines);
            mActorTick = decoded.tick; mActorVelocity = decoded.velocity; mActorImage.swap(retained);
            ++mActorImageGeneration;
            mConstantReconciled.clear();
            mPassiveReconciled.clear();
            mWarmInteriors.clear();
            mActiveGeometry.clear();
            mActiveDialogues.clear();
            mSharedScriptState.swap(scriptState); mSharedScriptImage.swap(scriptImage);
            mPersonalScriptState.swap(personalState); mPersonalScriptImage.swap(personalImage);
            mLuaRuntimeImage.swap(luaImage);
            restoreLua.accepted = true;
            restoreFrames.accepted = true;
            installActorPosition();
            return;
        }
        if (mBinding.mStreamExteriors) { recoverAreas(image, references); return; }
        EquipmentBytes accepted(reinterpret_cast<const char*>(image.data()), reinterpret_cast<const char*>(image.data()+image.size()));
        std::unique_ptr<const EquipmentSessionValues> values;
        EquipmentBytes output;
        mRuntime.restoreSession(std::move(accepted), references, values, output);
        mCoreImage = output;
        mImage.swap(output);
    }

    EquipmentBytes InventoryService::sealActor(std::span<const char> core, std::span<const char> actor,
        uint64_t tick, const std::array<float, 3>& velocity, const std::optional<MeleeAnimation>& melee,
        uint64_t target, bool contact, const std::optional<ActorCampaignCombat>& combat,
        const std::optional<ActorCampaignLife>& life,
        std::span<const ActorCampaignLife> neighborLives,
        std::span<const ActorCampaignProjectile> projectiles,
        std::span<const ActorCampaignTimedEffect> timedEffects,
        const std::optional<ActorCampaignCast>& casting, const DynamicActorSet* dynamicActors,
        const InventoryServiceBinding* characterBinding, std::span<const char> sharedScript,
        std::span<const char> personalScripts, std::span<const char> luaRuntime,
        const PersonalScripts::State* stagedPersonalState) const
    {
        if (mBinding.mDynamicCells && combat && life)
        {
            return sealSparseFromActor(core, actor, tick, velocity, melee, target, contact, *combat, *life,
                neighborLives, projectiles, timedEffects, casting, dynamicActors, characterBinding,
                sharedScript, personalScripts, luaRuntime, stagedPersonalState);
        }
        const auto& resources = characterBinding ? *characterBinding : mBinding;
        if (!melee || !combat || !life || !mBinding.mNavigatingActor || !mBinding.mBoundCasts
            || core.empty() || actor.empty() || actor.size() > MaximumActorSceneImageBytes
            || timedEffects.size() > MaximumActorTimedEffects
            || projectiles.size() > MaximumActorProjectiles
            || combat->arrows.size() > MaximumActorProjectiles
            || combat->conditions.size() > ActorCampaignCombat::MaximumConditionSources)
            throw std::invalid_argument("Native actor campaign exceeds canonical bounds");
        const size_t playersCount = playerCount();
        const size_t actorSlots = combat->actors.size();
        if (actorSlots < playersCount + 1u || actorSlots > playersCount + MaximumCampaignActors
            || combat->playerLives.size() != playersCount || combat->players.size() != playersCount
            || combat->swings.size() != playersCount || combat->playerCasts.size() != playersCount
            || resources.mPlayers.size() != playersCount || resources.mCharacters.size() != playersCount
            || resources.mCharacterResources.size() != playersCount || resources.mPlayerCasts.size() != playersCount
            || mPlayerFrames.size() != playersCount
            || combat->npcPlacements.size() != actorSlots - playersCount
            || combat->npcPlacements.front() != mBinding.mNavigatingActor->actorId()
            || combat->knockedDown.size() != actorSlots || combat->knockoutFrame.size() != actorSlots
            || combat->hitKnockdown.size() != actorSlots || combat->hitRecoveryTicks.size() != actorSlots
            || combat->bodyAction.size() != actorSlots || combat->hitGroup.size() != actorSlots
            || combat->deathBodies.size() != actorSlots
            || combat->neighborAttacks.size() != actorSlots - (playersCount + 1)
            || neighborLives.size() != actorSlots - (playersCount + 1))
            throw std::invalid_argument("Native combat placement domain invalid");

        const auto dynamicBytes = (dynamicActors ? *dynamicActors : mBinding.mDynamicActors).image();
        const std::span<const char> sharedBytes = mBinding.mSharedScript
            ? (sharedScript.empty() ? std::span<const char>(mSharedScriptImage) : sharedScript)
            : std::span<const char>{};
        const std::span<const char> personalBytes = mBinding.mPersonalScripts
            ? (personalScripts.empty() ? std::span<const char>(mPersonalScriptImage) : personalScripts)
            : std::span<const char>{};
        const std::span<const char> luaBytes = mBinding.mLuaRuntime
            ? (luaRuntime.empty() ? std::span<const char>(mLuaRuntimeImage) : luaRuntime)
            : std::span<const char>{};
        std::vector<char> physicsBytes;
        putPlayerPhysicsStates(physicsBytes, mPlayerFrames);

        EquipmentBytes result;
        result.reserve(CanonicalActorCampaignHeaderBytes + physicsBytes.size() + dynamicBytes.size()
            + sharedBytes.size() + luaBytes.size() + core.size() + actor.size() + personalBytes.size() + 4096);

        // Header (12 words = 96 bytes).
        putAreaWord(result, CanonicalActorCampaignMagic);
        putAreaWord(result, tick);
        for (float value : velocity) putAreaWord(result, std::bit_cast<uint32_t>(value));
        putAreaWord(result, core.size());
        putAreaWord(result, actor.size());
        putAreaWord(result, dynamicBytes.size());
        putAreaWord(result, sharedBytes.size());
        putAreaWord(result, personalBytes.size());
        putAreaWord(result, luaBytes.size());
        putAreaWord(result, physicsBytes.size());

        // 1. Player physics frames.
        result.insert(result.end(), physicsBytes.begin(), physicsBytes.end());

        // 2. Character profiles & resources.
        putAreaWord(result, playersCount);
        for (size_t i = 0; i < playersCount; ++i)
        {
            putAreaWord(result, resources.mPlayers[i].value());
            const auto profile = resources.mCharacters[i]
                ? encodeNativeCharacterProfile(resources.mPlayers[i], *resources.mCharacters[i]) : EquipmentBytes{};
            for (const auto field : {std::span<const char>(profile), std::span<const char>(resources.mCharacterResources[i])})
            {
                if (field.size() > 32768) throw std::invalid_argument("Character field exceeds bound");
                putAreaWord(result, field.size());
                result.insert(result.end(), field.begin(), field.end());
            }
        }

        // 3. Player lives.
        putAreaWord(result, combat->playerLives.size());
        for (const auto& value : combat->playerLives)
        {
            for (uint64_t word : {value.player, value.generation, value.bornTick, value.respawnTick, uint64_t(bool(value.spawn))})
                putAreaWord(result, word);
            if (value.spawn)
            {
                const auto& spawn = *value.spawn;
                putActorProcessingCell(result, spawn.cell());
                for (auto axis : {spawn.position().x(), spawn.position().y(), spawn.position().z()})
                    putAreaWord(result, std::bit_cast<uint64_t>(axis));
                for (auto axis : {spawn.orientation().x(), spawn.orientation().y(), spawn.orientation().z()})
                    putAreaWord(result, axis.value());
            }
            for (const auto& stat : value.spawnStats)
                for (float number : stat) putAreaWord(result, std::bit_cast<uint32_t>(number));
            putAreaWord(result, value.deaths.size());
            for (const auto& event : value.deaths)
                for (auto word : {event.life, event.tick, event.killer, event.killerKind, event.killerLife})
                    putAreaWord(result, word);
        }

        // 4. Selected NPC melee state.
        {
            const auto& identity = melee->identity();
            const auto& state = melee->snapshot();
            putAreaWord(result, identity.size());
            result.insert(result.end(), identity.begin(), identity.end());
            putAreaWord(result, uint64_t(state.mPhase));
            putAreaWord(result, std::bit_cast<uint32_t>(state.mTime));
            putAreaWord(result, std::bit_cast<uint32_t>(state.mStrength));
            putAreaWord(result, state.mReleased);
            putAreaWord(result, state.mHit);
            putAreaWord(result, target);
            putAreaWord(result, contact);
            putAreaWord(result, combat->npcTargetLife);
        }

        // 5. Combat state.
        putAreaWord(result, combat->rng);
        putAreaWord(result, combat->levitationEnabled);
        putAreaWord(result, combat->teleportingEnabled);
        putAreaWord(result, combat->npcPlacements.size());
        for (auto placement : combat->npcPlacements) putAreaWord(result, placement);
        for (const auto& actorStats : combat->actors)
            for (const auto& stat : actorStats)
                for (float value : stat) putAreaWord(result, std::bit_cast<uint32_t>(value));
        for (bool value : combat->knockedDown) putAreaWord(result, value);
        for (uint32_t value : combat->hitRecoveryTicks) putAreaWord(result, value);
        for (uint32_t value : combat->knockoutFrame) putAreaWord(result, value);
        for (bool value : combat->hitKnockdown) putAreaWord(result, value);
        putAreaWord(result, combat->npcAction);
        for (auto v : combat->bodyAction) putAreaWord(result, v);
        for (auto v : combat->hitGroup) putAreaWord(result, v);
        putAreaWord(result, combat->deathBodies.size());
        for (const auto& body : combat->deathBodies)
            for (uint64_t word : {body.action, uint64_t(body.group), uint64_t(body.frame)})
                putAreaWord(result, word);
        for (const auto& attack : combat->neighborAttacks)
        {
            if (attack.identity.empty() || attack.identity.size() > 512)
                throw std::invalid_argument("Native neighbor attack resource invalid");
            putAreaWord(result, attack.identity.size());
            result.insert(result.end(), attack.identity.begin(), attack.identity.end());
            putAreaWord(result, attack.weapon.size());
            result.insert(result.end(), attack.weapon.begin(), attack.weapon.end());
            putAreaWord(result, uint64_t(attack.state.mPhase));
            putAreaWord(result, std::bit_cast<uint32_t>(attack.state.mTime));
            putAreaWord(result, std::bit_cast<uint32_t>(attack.state.mStrength));
            putAreaWord(result, attack.state.mReleased);
            putAreaWord(result, attack.state.mHit);
            putAreaWord(result, attack.target);
            putAreaWord(result, attack.contact);
            putAreaWord(result, attack.action);
            putAreaWord(result, attack.source);
            putAreaWord(result, attack.direction);
            putAreaWord(result, attack.targetKind);
            putAreaWord(result, attack.targetLife);
        }
        putAreaWord(result, combat->neighborCasts.size());
        for (const auto& cast : combat->neighborCasts)
        {
            putAreaWord(result, bool(cast));
            if (cast)
                for (auto value : {cast->actor, cast->life, cast->cast, cast->sourceKind, cast->source,
                        cast->targetKind, cast->target, cast->range, cast->elapsed, cast->phase, cast->targetLife})
                    putAreaWord(result, value);
        }
        putAreaWord(result, combat->fleeTarget);
        putAreaWord(result, combat->fleeUntil);
        for (float value : combat->fleeDestination) putAreaWord(result, std::bit_cast<uint32_t>(value));
        for (const auto& player : combat->players)
        {
            if (player.factions.size() > 256 || player.bounty < 0 || player.drawState > 2 || player.engagements.size() > 128)
                throw std::invalid_argument("Native player AI state exceeds bounds");
            putAreaWord(result, player.factions.size());
            for (const auto& faction : player.factions)
            {
                const auto id = faction.id.serializeText();
                if (id.empty() || id.size() > 256 || faction.rank < 0 || faction.rank > 9)
                    throw std::invalid_argument("Native player faction state invalid");
                putAreaWord(result, id.size());
                result.insert(result.end(), id.begin(), id.end());
                putAreaWord(result, faction.rank);
                putAreaWord(result, faction.expelled);
            }
            const auto spell = player.selectedSpell.serializeText();
            if (spell.size() > 256) throw std::invalid_argument("Native player spell identity exceeds bound");
            putAreaWord(result, player.bounty);
            putAreaWord(result, std::bit_cast<uint32_t>(int32_t(player.crimeDisposition)));
            putAreaWord(result, player.drawState);
            putAreaWord(result, player.werewolf);
            putAreaWord(result, player.knownWerewolf);
            putAreaWord(result, spell.size());
            result.insert(result.end(), spell.begin(), spell.end());
            putAreaWord(result, player.selectedEnchantedItem);
            putAreaWord(result, bool(player.mark));
            if (player.mark)
            {
                const auto& value = *player.mark;
                putActorProcessingCell(result, value.cell());
                for (const auto axis : {value.position().x(), value.position().y(), value.position().z()})
                    putAreaWord(result, std::bit_cast<uint64_t>(axis));
                for (const auto axis : {value.orientation().x(), value.orientation().y(), value.orientation().z()})
                    putAreaWord(result, axis.value());
            }
            if (player.werewolf)
            {
                if (!player.normalSkills || !player.normalAttributes)
                    throw std::invalid_argument("Native werewolf missing saved normal stats");
                for (float value : *player.normalSkills) putAreaWord(result, std::bit_cast<uint32_t>(value));
                for (float value : *player.normalAttributes) putAreaWord(result, std::bit_cast<uint32_t>(value));
            }
            putAreaWord(result, player.engagements.size());
            for (const auto& entry : player.engagements)
            { putAreaWord(result, entry.witness); putAreaWord(result, entry.tick); putAreaWord(result, entry.fight); }
        }
        putAreaWord(result, combat->powerClockMs);
        putAreaWord(result, combat->powers.size());
        for (const auto& use : combat->powers)
            for (auto word : {use.actor, use.source, use.expiresMs}) putAreaWord(result, word);
        putAreaWord(result, combat->passiveCorprus.size());
        for (const auto& clock : combat->passiveCorprus)
            for (auto word : {clock.actor, clock.source, clock.kind, clock.nextMs, clock.observedMs, clock.worsenings})
                putAreaWord(result, word);
        putAreaWord(result, combat->passiveApplications.size());
        for (const auto& application : combat->passiveApplications)
            for (auto word : {application.actor, application.source, application.kind, application.ordinal, application.startTick})
                putAreaWord(result, word);
        putAreaWord(result, combat->conditions.size());
        for (const auto& condition : combat->conditions)
            for (auto word : {condition.actor, condition.source, condition.nextWorseningMs, condition.lastObservedMs, condition.worsenings})
                putAreaWord(result, word);

        // 6. Selected NPC life and neighbor lives.
        const auto putNpcLife = [&](const ActorCampaignLife& npcLife) {
            putAreaWord(result, npcLife.generation);
            putAreaWord(result, npcLife.bornTick);
            putAreaWord(result, npcLife.respawnTick);
            for (const auto& stat : npcLife.spawnStats)
                for (float value : stat) putAreaWord(result, std::bit_cast<uint32_t>(value));
            putAreaWord(result, npcLife.spawnActor.size());
            putAreaWord(result, npcLife.spawnInventory.size());
            result.insert(result.end(), npcLife.spawnActor.begin(), npcLife.spawnActor.end());
            result.insert(result.end(), npcLife.spawnInventory.begin(), npcLife.spawnInventory.end());
            putAreaWord(result, npcLife.deaths.size());
            for (const auto& death : npcLife.deaths)
                for (auto word : {death.life, death.tick, death.killer, death.killerKind, death.killerLife})
                    putAreaWord(result, word);
        };
        putNpcLife(*life);
        putAreaWord(result, neighborLives.size());
        for (size_t i = 0; i < neighborLives.size(); ++i)
        {
            putAreaWord(result, combat->npcPlacements[i + 1]);
            putNpcLife(neighborLives[i]);
        }

        // 7. Spell projectiles (with inline processing cell).
        putAreaWord(result, projectiles.size());
        for (const auto& projectile : projectiles)
        {
            if (!projectile.cell || !worldDomain(*projectile.cell))
                throw std::invalid_argument("Bolt processing cell absent");
            for (auto word : {projectile.caster, projectile.source, projectile.target, projectile.generation,
                    projectile.expiresTick, projectile.sourceKind, projectile.effectSource,
                    projectile.targetKind, projectile.commandId})
                putAreaWord(result, word);
            for (float value : projectile.position) putAreaWord(result, std::bit_cast<uint32_t>(value));
            for (float value : projectile.step) putAreaWord(result, std::bit_cast<uint32_t>(value));
            putAreaWord(result, projectile.casterKind);
            putAreaWord(result, projectile.casterLife);
            putActorProcessingCell(result, *projectile.cell);
        }

        // 8. Timed/constant effects.
        putAreaWord(result, timedEffects.size());
        for (const auto& effect : timedEffects)
        {
            putAreaWord(result, effect.actor);
            putAreaWord(result, std::bit_cast<uint32_t>(effect.magnitude));
            putAreaWord(result, effect.expiresTick);
            putAreaWord(result, effect.effectIndex);
            putAreaWord(result, effect.caster);
            putAreaWord(result, effect.source);
            putAreaWord(result, effect.sourceKind);
            putAreaWord(result, std::bit_cast<uint32_t>(effect.resistance));
            putAreaWord(result, effect.startTick);
            putAreaWord(result, effect.durationTicks);
            putAreaWord(result, effect.argument);
            putAreaWord(result, effect.ordinal);
            putAreaWord(result, effect.casterKind);
            putAreaWord(result, effect.casterLife);
            putAreaWord(result, effect.beneficiary);
            putAreaWord(result, effect.equipmentApplied);
            for (const auto& item : effect.boundItems)
            {
                const auto text = item.previousRecord.serializeText();
                if (text.size() > 256) throw std::invalid_argument("Bound restoration record exceeds budget");
                for (const auto value : {uint64_t(item.item.mIndex), uint64_t(item.previous.mIndex),
                        uint64_t(item.slot + 1), uint64_t(text.size())})
                    putAreaWord(result, value);
                result.insert(result.end(), text.begin(), text.end());
            }
        }

        // 9. Selected NPC cast lifecycle.
        {
            const auto& identity = mBinding.mBoundCasts->resourceIdentity;
            putAreaWord(result, identity.size());
            result.insert(result.end(), identity.begin(), identity.end());
            putAreaWord(result, casting ? 1 : 0);
            if (casting)
                for (const auto value : {casting->actor, casting->life, casting->cast, casting->sourceKind,
                        casting->source, casting->targetKind, casting->target, casting->range, casting->elapsed,
                        casting->phase, casting->targetLife})
                    putAreaWord(result, value);
        }

        // 10. Player cast lifecycles.
        for (size_t i = 0; i < playersCount; ++i)
        {
            const auto& identity = resources.mPlayerCasts[i].resourceIdentity;
            putAreaWord(result, identity.size());
            result.insert(result.end(), identity.begin(), identity.end());
            const auto& cast = combat->playerCasts[i];
            putAreaWord(result, bool(cast));
            if (cast)
                for (const auto value : {cast->actor, cast->life, cast->cast, cast->sourceKind, cast->source,
                        cast->targetKind, cast->target, cast->range, cast->elapsed, cast->phase, cast->targetLife})
                    putAreaWord(result, value);
        }

        // 11. Player swings.
        for (const auto& swing : combat->swings)
        {
            putAreaWord(result, bool(swing));
            if (!swing) continue;
            for (const auto value : {swing->command, swing->source, swing->targetLife, swing->direction,
                    swing->interruption, swing->target})
                putAreaWord(result, value);
            putAreaWord(result, std::bit_cast<uint32_t>(swing->strength));
            for (const auto* value : {&swing->weapon, &swing->identity})
            { putAreaWord(result, value->size()); result.insert(result.end(), value->begin(), value->end()); }
            putAreaWord(result, uint64_t(swing->state.mPhase));
            putAreaWord(result, std::bit_cast<uint32_t>(swing->state.mTime));
            putAreaWord(result, std::bit_cast<uint32_t>(swing->state.mStrength));
            putAreaWord(result, swing->state.mReleased);
            putAreaWord(result, swing->state.mHit);
            putAreaWord(result, swing->ammunition);
            putAreaWord(result, swing->ammoRecord.size());
            result.insert(result.end(), swing->ammoRecord.begin(), swing->ammoRecord.end());
            for (float axis : swing->aim) putAreaWord(result, std::bit_cast<uint32_t>(axis));
            putAreaWord(result, swing->targetKind);
        }

        // 12. Physical arrows/bolts/thrown projectiles (with inline processing cell).
        putAreaWord(result, combat->arrows.size());
        for (const auto& arrow : combat->arrows)
        {
            if (!arrow.cell || !worldDomain(*arrow.cell))
                throw std::invalid_argument("Arrow processing cell absent");
            for (const auto v : {arrow.caster, arrow.command, arrow.source, arrow.ammunition,
                    arrow.target, arrow.targetLife, arrow.releaseTick})
                putAreaWord(result, v);
            putAreaWord(result, std::bit_cast<uint32_t>(arrow.strength));
            for (const auto* text : {&arrow.weapon, &arrow.ammoRecord})
            { putAreaWord(result, text->size()); result.insert(result.end(), text->begin(), text->end()); }
            for (float v : arrow.position) putAreaWord(result, std::bit_cast<uint32_t>(v));
            for (float v : arrow.direction) putAreaWord(result, std::bit_cast<uint32_t>(v));
            for (float v : arrow.velocity) putAreaWord(result, std::bit_cast<uint32_t>(v));
            putAreaWord(result, std::bit_cast<uint32_t>(arrow.condition));
            putAreaWord(result, arrow.steps);
            putAreaWord(result, arrow.terminal);
            putAreaWord(result, arrow.casterKind);
            putAreaWord(result, arrow.casterLife);
            putAreaWord(result, arrow.targetKind);
            putActorProcessingCell(result, *arrow.cell);
        }

        // 13. Trailing slices: dynamicActors, sharedScript, luaRuntime, inventory, actor, personalScripts.
        const size_t trailing = dynamicBytes.size() + sharedBytes.size() + luaBytes.size() + core.size() + actor.size() + personalBytes.size();
        if (result.size() > MaximumNativeInventoryImageBytes || trailing > MaximumNativeInventoryImageBytes - result.size())
            throw std::invalid_argument("Native actor campaign exceeds canonical image budget");
        result.insert(result.end(), dynamicBytes.begin(), dynamicBytes.end());
        result.insert(result.end(), sharedBytes.begin(), sharedBytes.end());
        result.insert(result.end(), luaBytes.begin(), luaBytes.end());
        result.insert(result.end(), core.begin(), core.end());
        result.insert(result.end(), actor.begin(), actor.end());
        result.insert(result.end(), personalBytes.begin(), personalBytes.end());
        return result;
    }

    EquipmentBytes InventoryService::stagedWeaponCore(std::span<const WeaponWear> wear,
        const PreparedNativeInventory* command, std::span<const ItemCharge> charges,
        const EquipmentRuntime::PreparedRespawn* respawn,
        std::span<const ProjectileRecovery> recoveries, EquipmentSessionValues* stagedValues,
        const EquipmentSessionValues* equipmentEffects, bool encodeCore) const
    {
        const size_t playersCount = playerCount();
        if (wear.size() > mRuntime.ownerCount() * MWWorld::InventoryStore::Slots
            || charges.size() > mRuntime.ownerCount() * PlainEquipmentValues::MaxItems || (wear.empty() && charges.empty() && recoveries.empty() && !stagedValues)
            || mWorld.getPtrRegistryRevision() >= std::numeric_limits<size_t>::max()
                - wear.size() - charges.size() - recoveries.size())
            throw std::invalid_argument("Native melee weapon wear candidate invalid");
        command = areaDoorCommand(command);
        const auto* transfer = dynamic_cast<const Transaction*>(command);
        const auto* equipment = dynamic_cast<const EquipmentTransaction*>(command);
        const auto* world = dynamic_cast<const WorldTransaction*>(command);
        const auto candidateValues = [&](size_t owner) {
            return equipmentEffects ? (owner < playersCount ? equipmentEffects->mActors[owner]
                    : equipmentEffects->mContainers.at(owner - playersCount))
                : respawn && respawn->owner() == owner ? respawn->values() : combatEquipmentValues(owner, command);
        };
        const uint64_t revision = transfer ? transfer->prepared.candidate().mRevision
            : equipment ? equipment->prepared.candidate().mRevision
            : world ? world->prepared.revision() : mWorld.getPtrRegistryRevision();
        if (revision >= std::numeric_limits<size_t>::max()
                - wear.size() - charges.size() - recoveries.size() - size_t(bool(respawn)) - size_t(equipmentEffects != nullptr))
            throw std::invalid_argument("Native melee inventory revision exhausted");
        std::vector<PlainEquipmentValues> actorValues;
        actorValues.reserve(playersCount);
        for (size_t i = 0; i < playersCount; ++i) actorValues.push_back(candidateValues(i));
        EquipmentSessionValues values{std::move(actorValues),
            revision + wear.size() + charges.size() + recoveries.size() + size_t(bool(respawn))
                + size_t(equipmentEffects != nullptr)};
        for (size_t i = playersCount; i < mRuntime.ownerCount(); ++i)
            values.mContainers.push_back(candidateValues(i));
        if (world)
        {
            values.mWorldItems = mRuntime.worldValues(&world->prepared);
            values.mWorldCells = mRuntime.preparedWorldCells(world->prepared);
        }
        for (size_t index = 0; index < wear.size(); ++index)
        {
            const auto& change = wear[index];
            if (change.owner >= mRuntime.ownerCount())
                throw std::invalid_argument("Native melee weapon wear owner invalid");
            if (respawn && change.owner == respawn->owner())
                throw std::invalid_argument("Respawning actor cannot wear a weapon in the same tick");
            const auto selected = equippedCandidateCondition(candidateValues(change.owner), change.slot, mRuntime.mStore);
            if (change.condition < 0
                || change.condition > change.before.mCondition
                || change.slot < 0 || change.slot >= MWWorld::InventoryStore::Slots
                || std::ranges::any_of(wear.first(index), [&](const auto& earlier) {
                    return earlier.owner == change.owner && earlier.slot == change.slot;
                })
                || !selected || selected->item != change.before
                || (change.remainder && (!std::isfinite(*change.remainder)
                    || *change.remainder <= -1.f || *change.remainder >= 1.f)))
                throw std::invalid_argument("Native melee weapon wear owner invalid");
            auto& owner = change.owner < playersCount ? values.mActors[change.owner] : values.mContainers.at(change.owner - playersCount);
            if (owner.mSlots[change.slot] != change.before.mItem)
                throw std::invalid_argument("Native melee weapon slot changed");
            const auto item = std::ranges::find(owner.mObjects, change.before.mItem,
                [](const auto& object) { return object.mRef.mRefNum; });
            if (item == owner.mObjects.end()) throw std::invalid_argument("Native melee weapon missing");
            item->mRef.mChargeInt = change.condition;
            if (change.remainder) item->mRef.mChargeIntRemainder = *change.remainder;
            if (change.condition == 0) owner.mSlots[change.slot] = {};
        }
        for (size_t index = 0; index < charges.size(); ++index)
        {
            const auto& charge = charges[index];
            if (std::ranges::any_of(charges.first(index), [&](const auto& earlier) {
                    return earlier.item == charge.item;
                })) throw std::invalid_argument("Duplicate native item charge source");
            if (charge.owner >= mRuntime.ownerCount()
                || (respawn && charge.owner == respawn->owner())
                || (!charge.consume && (!std::isfinite(charge.after) || charge.after < 0)))
                throw std::invalid_argument("Native item charge candidate invalid");
            auto& owner = charge.owner < playersCount ? values.mActors[charge.owner]
                : values.mContainers.at(charge.owner - playersCount);
            const auto item = std::ranges::find(owner.mObjects, charge.item,
                [](const auto& object) { return object.mRef.mRefNum; });
            if (item == owner.mObjects.end() || item->mRef.mEnchantmentCharge != charge.before)
                throw std::invalid_argument("Native item charge source changed");
            if (charge.consume)
            {
                if (item->mRef.mCount <= 0) throw std::invalid_argument("Native consumed item stack changed");
                --item->mRef.mCount;
                if (item->mRef.mCount == 0)
                    for (auto& slot : owner.mSlots) if (slot == charge.item) slot = {};
            }
            else item->mRef.mEnchantmentCharge = charge.after;
        }
        if (!recoveries.empty())
        {
            if (recoveries.size() > MaximumActorProjectiles)
                throw std::invalid_argument("Native projectile recovery capacity exceeded");
            auto counter = values.mActors[0].mLastGenerated;
            if (counter.mContentFile != -1 || recoveries.size() > UINT32_MAX - counter.mIndex)
                throw std::invalid_argument("Native projectile recovery identity exhausted");
            for (const auto& recovery : recoveries)
            {
                if (recovery.owner < playersCount || recovery.owner >= mRuntime.ownerCount())
                    throw std::invalid_argument("Native projectile recovery victim invalid");
                const auto* record = mRuntime.mStore.get<ESM::Weapon>().search(recovery.record);
                if (!record || (!record->mEnchant.empty()
                        && mRuntime.mStore.get<ESM::Enchantment>().find(record->mEnchant)->mData.mType
                            == ESM::Enchantment::WhenStrikes))
                    throw std::invalid_argument("Native projectile recovery source invalid");
                auto& recipient = values.mContainers.at(recovery.owner - playersCount);
                if (recipient.mObjects.size() >= PlainEquipmentValues::MaxItems)
                    throw std::invalid_argument("Native projectile recovery inventory full");
                ESM::ObjectState item;
                if (record->mScript.empty() && record->mEnchant.empty())
                {
                    item.blank();
                    item.mRef.mRefID = recovery.record;
                    item.mEnabled = 1;
                    item.mHasCustomState = false;
                }
                else
                {
                    if (recovery.sourceOwner >= mRuntime.ownerCount() || !recovery.source.isSet())
                        throw std::invalid_argument("Native scripted projectile source owner invalid");
                    const auto& source = recovery.sourceOwner < playersCount ? values.mActors[recovery.sourceOwner]
                        : values.mContainers.at(recovery.sourceOwner - playersCount);
                    const auto original = std::ranges::find(source.mObjects, recovery.source,
                        [](const auto& object) { return object.mRef.mRefNum; });
                    if (original == source.mObjects.end() || original->mRef.mRefID != recovery.record)
                        throw std::invalid_argument("Native scripted projectile source changed");
                    item = *original;
                }
                item.mRef.mRefNum = {++counter.mIndex, -1};
                item.mRef.mCount = 1;
                recipient.mObjects.push_back(std::move(item));
            }
            for (auto& actor : values.mActors) actor.mLastGenerated = counter;
            for (auto& recipient : values.mContainers) recipient.mLastGenerated = counter;
            if (values.mWorldItems) values.mWorldItems->mLastGenerated = counter;
        }
        EquipmentBytes core;
        auto counter = values.mActors[0].mLastGenerated;
        for (const auto& value : values.mActors) counter.mIndex = std::max(counter.mIndex, value.mLastGenerated.mIndex);
        for (const auto& value : values.mContainers) counter.mIndex = std::max(counter.mIndex, value.mLastGenerated.mIndex);
        for (auto& value : values.mActors) value.mLastGenerated = counter;
        for (auto& value : values.mContainers) value.mLastGenerated = counter;
        if (values.mWorldItems) values.mWorldItems->mLastGenerated = counter;
        if (stagedValues) *stagedValues = encodeCore ? values : std::move(values);
        if (encodeCore) mRuntime.encodeSession(std::move(values), core);
        return core;
    }


}
