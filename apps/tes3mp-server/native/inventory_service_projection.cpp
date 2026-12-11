#include "inventory_service_internal.hpp"
#include <components/debug/debuglog.hpp>
#include <numeric>

namespace TES3MP::Native
{
    using namespace InventoryDetail;

    std::optional<ServerApp::InventoryInterestDelivery> InventoryService::projectInventory(
        const CanonicalServerState& players, SessionId target, ServerTick tick, CanonicalRevision revision,
        const PreparedNativeInventory* candidate) const
    {
        return projectInventoryImpl(players, target, tick, revision, candidate, false);
    }

    std::optional<ServerApp::InventoryInterestDelivery> InventoryService::projectEquipmentMotion(
        const CanonicalServerState& players, SessionId target, ServerTick tick, CanonicalRevision revision,
        const PreparedNativeInventory* candidate) const
    {
        return projectInventoryImpl(players, target, tick, revision, candidate, true);
    }

    std::optional<ServerApp::InventoryInterestDelivery> InventoryService::projectInventoryImpl(
        const CanonicalServerState& players, SessionId target, ServerTick tick, CanonicalRevision revision,
        const PreparedNativeInventory* candidate, bool equipmentOnly) const
    {
        const auto* scopeCandidate = candidate;
        candidate = unwrapPlayerPhysics(candidate);
        const auto* moving = dynamic_cast<const ActorTransaction*>(candidate);
        if (moving && (&moving->service != this || moving->consumed || moving->beforeGeneration != mActorImageGeneration
            || (moving->actor && !moving->membership
                && !(moving->memberScene ? moving->memberScene : mBinding.mNavigatingActor)->canInstall(*moving->actor)))) return {};
        if (moving) candidate = moving->command.get();
        const auto* areaDoors = candidate;
        if (ownsAreaDoorCandidate(candidate)) candidate = areaDoorCommand(candidate);
        const auto* transaction = dynamic_cast<const Transaction*>(candidate);
        const auto* equipment = dynamic_cast<const EquipmentTransaction*>(candidate);
        const auto* world = dynamic_cast<const WorldTransaction*>(candidate);
        const auto* teleport = dynamic_cast<const TeleportTransaction*>(candidate);
        if (candidate && ((!transaction && !equipment && !world && !teleport && !ownsAreaDoorCandidate(candidate))
                || (teleport && &teleport->service != this)
                || (world && &world->service != this) || (transaction && &transaction->service != this)
                || (equipment && &equipment->service != this))) return std::nullopt;
        const auto& activeBinding = moving && moving->membership ? *moving->membership : mBinding;
        const auto actorState = mBinding.mNavigatingActor ? std::optional(moving
            ? moving->snapshot() : mBinding.mNavigatingActor->snapshot()) : std::nullopt;
        auto actorFrames = moving ? moving->neighborSnapshots() : mBinding.mNavigatingActor
            ? mBinding.mNavigatingActor->neighborSnapshots() : std::vector<ActorSceneSnapshot>{};
        if (actorState) actorFrames.push_back(*actorState);
        auto result = project(players, target, tick, revision, transaction ? &transaction->prepared : nullptr,
            equipment ? &equipment->prepared : nullptr, world ? &world->prepared : nullptr,
            {}, actorState ? &*actorState : nullptr, moving ? std::span<const WeaponWear>(moving->wear) : std::span<const WeaponWear>{},
            moving ? std::span<const ItemCharge>(moving->charges) : std::span<const ItemCharge>{},
            moving && moving->combat ? &*moving->combat : nullptr,
            moving ? moving->respawn.get() : nullptr, moving ? moving->loot.get() : nullptr,
            moving && moving->membership ? moving->membership.get() : nullptr, actorFrames, equipmentOnly);
        if (result && !equipmentOnly)
        {
            for (auto& baseline : result->containers)
            {
                const auto it = std::ranges::find(activeBinding.mContainers, baseline.container,
                    &InventoryContainerBinding::mId);
                if (it == activeBinding.mContainers.end())
                    throw std::invalid_argument("Container is outside the native loaded domain");
                const auto index = size_t(it - activeBinding.mContainers.begin());
                const auto lock = (mBinding.mNavigatingActor && index >= activeBinding.mStaticContainers)
                    ? ContainerLock{0, 1} : areaContainerLock(index, areaDoors);
                baseline.lockLevel = lock.level;
                baseline.contactRevision = lock.revision;
            }
            if (const auto* session = players.findActiveSession(target))
                if (const auto* stories = personalState(scopeCandidate); stories && !result->playerInventory.empty())
                {
                    const auto& header = result->playerInventory.front().header;
                    const auto contRev = ContainerRevision::fromValue(result->playerInventory.front().revision.value()).value();
                    std::vector<CellId> visibleCells;
                    for (const auto& ground : result->groundItems)
                    {
                        visibleCells.push_back(ground.cell);
                        for (const auto& nb : ground.neighbors) visibleCells.push_back(nb.cell);
                    }
                    const auto appendForeignStacks = [&](uint64_t containerRef, std::vector<CanonicalItemStack>& dst) {
                        bool foundState = false;
                        for (size_t sIdx = 0; sIdx < stories->size(); ++sIdx)
                        {
                            const auto& st = (*stories)[sIdx];
                            if (st.last.character != session->playerId().value()) continue;
                            for (const auto& f : st.foreignStates)
                            {
                                if (!f.isContainer || f.reference != containerRef) continue;
                                foundState = true;
                                for (size_t iIdx = 0; iIdx < f.items.size(); ++iIdx)
                                {
                                    if (f.items[iIdx].count <= 0) continue;
                                    const auto protoIt = mItemIds.find(f.items[iIdx].item);
                                    if (protoIt == mItemIds.end()) continue;
                                    dst.push_back({makeForeignStackId(uint32_t(sIdx), uint32_t(iIdx)),
                                        protoIt->second, uint32_t(f.items[iIdx].count), 0xffffffffu, 0, {}});
                                }
                            }
                        }
                        if (foundState) std::ranges::sort(dst, {}, &CanonicalItemStack::stackId);
                        return foundState;
                    };
                    for (auto& baseline : result->containers)
                        (void)appendForeignStacks(baseline.container.value(), baseline.stacks);
                    for (const auto& act : mBinding.mScriptedActivations)
                    {
                        if (std::ranges::find(result->containers, act.mId, &ReliableContainerInventoryBaseline::container)
                            != result->containers.end())
                            continue;
                        if (std::ranges::find(visibleCells, act.mCell) == visibleCells.end())
                            continue;
                        std::vector<CanonicalItemStack> fStacks;
                        if (!appendForeignStacks(act.mId.value(), fStacks)) continue;
                        auto created = ReliableContainerInventoryBaseline::create(
                            header, act.mId, act.mCell, act.mPosition, contRev, 0, std::move(fStacks), {});
                        if (std::holds_alternative<ReliableContainerInventoryBaseline>(created))
                        {
                            auto baseline = std::get<ReliableContainerInventoryBaseline>(std::move(created));
                            baseline.lockLevel = 0;
                            baseline.contactRevision = 1;
                            result->containers.push_back(std::move(baseline));
                        }
                    }
                }
            for (auto& ground : result->groundItems)
            {
                ground.doors = areaDoorSnapshots(ground.cell, areaDoors);
                for (auto& neighbor : ground.neighbors) neighbor.doors = areaDoorSnapshots(neighbor.cell, areaDoors);
            }
        }
        if (result && result->equipment && mBinding.mNavigatingActor)
        {
            const auto* combatRef = moving && moving->combat ? &*moving->combat : mCombat ? &*mCombat : nullptr;
            const auto findAi = [&](uint64_t placementId) -> const ActorAiState* {
                if (!combatRef) return nullptr;
                const auto it = std::ranges::find(combatRef->npcPlacements, placementId);
                if (it == combatRef->npcPlacements.end()) return nullptr;
                const size_t idx = size_t(it - combatRef->npcPlacements.begin());
                return idx < combatRef->actorAi.size() ? &combatRef->actorAi[idx] : nullptr;
            };
            const auto buildMotion = [&](const ActorSceneSnapshot& snap, const std::array<float, 3>& vel) {
                NativeActorMotion m{ snap.mActor, moving ? moving->tick : std::max<uint64_t>(1, mActorTick),
                    snap.mPosition, vel, snap.mYaw };
                m.idleAnim = snap.mIdleAnim;
                if (const auto* ai = findAi(snap.mActor))
                {
                    m.locomotion = ai->locomotion;
                    if (ai->idleAnim >= 2 && ai->idleAnim <= 9)
                        m.idleAnim = ai->idleAnim;
                    m.headTracking = ai->headTracking;
                    m.headYaw = ai->headYaw;
                    m.headPitch = ai->headPitch;
                }
                if (!snap.mGrounded && snap.mInertia[2] > 20.f)
                    m.locomotion = LocomotionMode::Jump;
                return m;
            };
            const auto state = moving ? moving->snapshot() : mBinding.mNavigatingActor->snapshot();
            if (std::ranges::any_of(result->equipment->actors, [&](const auto& owner) { return owner.actor.value() == state.mActor; }))
                result->equipment->motions.push_back(buildMotion(state, moving ? moving->velocity : mActorVelocity));
            {
                const auto neighbors = moving ? moving->neighborSnapshots() : mBinding.mNavigatingActor->neighborSnapshots();
                const auto previous = mBinding.mNavigatingActor->neighborSnapshots();
                for (size_t i = 0; i < neighbors.size(); ++i)
                {
                    const auto& neighbor = neighbors[i];
                    if (std::ranges::none_of(result->equipment->actors, [&](const auto& owner) {
                        return owner.actor.value() == neighbor.mActor;
                    })) continue;
                    std::array<float, 3> velocity{};
                    bool respawned = false;
                    if (moving && combatRef)
                    {
                        const auto nit = std::ranges::find(combatRef->npcPlacements, neighbor.mActor);
                        if (nit != combatRef->npcPlacements.end() && nit != combatRef->npcPlacements.begin())
                        {
                            const size_t nIdx = size_t(nit - combatRef->npcPlacements.begin()) - 1;
                            if (nIdx < moving->neighborLives.size()
                                && moving->neighborLives[nIdx].bornTick == moving->tick)
                                respawned = true;
                        }
                    }
                    if (moving && moving->actor && !respawned)
                    {
                        const auto prior = std::ranges::find(previous, neighbor.mActor, &ActorSceneSnapshot::mActor);
                        if (prior != previous.end()) for (size_t axis = 0; axis < 3; ++axis)
                        {
                            const float raw = (neighbor.mPosition[axis] - prior->mPosition[axis]) * 30.f;
                            velocity[axis] = std::isfinite(raw) ? std::clamp(raw, -4096.f, 4096.f) : 0.f;
                        }
                    }
                    result->equipment->motions.push_back(buildMotion(neighbor, velocity));
                }
            }
            std::ranges::sort(result->equipment->motions, {}, &NativeActorMotion::placement);
        }
        if (result)
        {
            const auto* session = players.findActiveSession(target);
            const auto* player = session ? players.findPlayer(session->playerId()) : nullptr;
            const auto* combatRef = moving && moving->combat ? &*moving->combat : mCombat ? &*mCombat : nullptr;
            if (session && player && combatRef)
            {
                const size_t selfIdx = actor(player->playerId());
                if (selfIdx < combatRef->players.size())
                {
                    const auto& pai = combatRef->players[selfIdx];
                    PlayerCrimeState crime;
                    crime.bounty = std::max(0, pai.bounty);
                    crime.movementLocked = pai.activeArrest.has_value();
                    if (moving)
                        if (const auto fd = moving->forcedDrawStates.find(player->playerId());
                            fd != moving->forcedDrawStates.end())
                            crime.forcedDrawState = fd->second;
                    result->selfCrimeState = crime;
                    // Private pickpocket inventory baseline: only visible to the pickpocketing player.
                    if (!equipmentOnly && pai.pickpocketTarget && !result->playerInventory.empty())
                    {
                        const auto cIt = std::ranges::find(activeBinding.mContainers, pai.pickpocketTarget,
                            [](const auto& c) { return c.mId.value(); });
                        if (cIt != activeBinding.mContainers.end())
                        {
                            const size_t ownerIdx = size_t(cIt - activeBinding.mContainers.begin()) + playerCount();
                            const auto& npcVals = (moving && moving->loot && moving->loot->replaces(ownerIdx))
                                ? moving->loot->values(ownerIdx)
                                : mRuntime.installedValues(ownerIdx);
                            // Filter out equipped items (stock Morrowind prevents pickpocketing equipped gear).
                            PlainEquipmentValues unequipped = npcVals;
                            std::erase_if(unequipped.mObjects, [&](const auto& obj) {
                                return std::ranges::find(npcVals.mSlots, obj.mRef.mRefNum) != npcVals.mSlots.end();
                            });
                            auto ppBaseline = ReliableContainerInventoryBaseline::create(
                                result->playerInventory.front().header, cIt->mId, cIt->mCell, cIt->mPosition,
                                ContainerRevision::fromValue(result->playerInventory.front().revision.value()).value(),
                                0, stacks(unequipped, mItemIds, mRuntime.mStore), {});
                            if (std::holds_alternative<ReliableContainerInventoryBaseline>(ppBaseline))
                            {
                                auto baseline = std::get<ReliableContainerInventoryBaseline>(std::move(ppBaseline));
                                std::erase_if(result->containers, [&](const auto& existing) {
                                    return existing.container == cIt->mId;
                                });
                                result->containers.push_back(std::move(baseline));
                            }
                        }
                    }
                }
                if (moving)
                {
                    if (const auto sk = moving->skillSnapshots.find(player->playerId()); sk != moving->skillSnapshots.end())
                        result->selfAllSkills = sk->second;
                    if (const auto js = moving->jailServed.find(player->playerId()); js != moving->jailServed.end())
                        result->jailServed = js->second;
                    if (const auto nt = moving->notifications.find(player->playerId()); nt != moving->notifications.end())
                        result->notifications = nt->second;
                    if (const auto pp = moving->pickpocketSessions.find(player->playerId()); pp != moving->pickpocketSessions.end())
                        result->pickpocketSession = pp->second;
                    for (const auto& [voiceCell, cue] : moving->voiceCues)
                    {
                        if (sharesGameplayArea(player->transform().cell(), voiceCell)
                            && result->voiceCues.size() < 8)
                            result->voiceCues.push_back(cue);
                    }
                }
            }
        }
        if (result && result->equipment)
        {
            const auto* session = players.findActiveSession(target);
            if (!session) return {};
            auto& view = *result->equipment;
            view.physicalScope = physicalScope(session->playerId(), scopeCandidate);
            const auto* stories = personalState(scopeCandidate);
            const auto* pose = stories ? PersonalScripts::relocation(*stories, session->playerId().value()) : nullptr;
            const bool townDepartureOnly = view.physicalScope != 1 && !pose
                && hasTownDeparture(session->playerId(), scopeCandidate);
            if (!townDepartureOnly)
            {
                std::erase_if(view.members, [&](const auto& member) {
                    return physicalScope(member.player, scopeCandidate) != view.physicalScope
                        && !hasTownDeparture(member.player, scopeCandidate);
                });
                std::erase_if(view.appearances, [&](const auto& member) {
                    return physicalScope(member.player, scopeCandidate) != view.physicalScope
                        && !hasTownDeparture(member.player, scopeCandidate);
                });
            }
            if (view.physicalScope != 1 && !townDepartureOnly)
            {
                uint64_t encounterRef = mBinding.mNavigatingActor->snapshot().mActor;
                if (stories)
                    if (const auto activeStory = std::ranges::find_if(*stories, [&](const auto& s) {
                            return s.last.character == session->playerId().value() && s.encounterLife && !s.encounterReturned;
                        }); activeStory != stories->end() && activeStory->last.sourceReference)
                        encounterRef = activeStory->last.sourceReference;
                if (pose)
                {
                    // Appearance and one inert destination hull only. No public
                    // container access, combat/life simulation or transient cues.
                    std::array<float, 3> velocity{};
                    const auto activity = std::ranges::find_if(*stories, [&](const auto& story) {
                        return story.last.character == session->playerId().value() && story.activity;
                    });
                    const auto* previous = mPersonalScriptState ? PersonalScripts::relocation(*mPersonalScriptState, session->playerId().value()) : nullptr;
                    if (activity != stories->end() && !activity->activity->completed && previous && scopeCandidate)
                        for (size_t axis = 0; axis < 3; ++axis)
                        {
                            const float raw = (pose->position[axis] - previous->position[axis]) * 30.f;
                            velocity[axis] = std::isfinite(raw) ? std::clamp(raw, -4096.f, 4096.f) : 0.f;
                        }
                    std::erase_if(view.actors, [&](const auto& actor) { return actor.actor.value() != encounterRef; });
                    std::erase_if(view.motions, [&](const auto& motion) { return motion.placement != encounterRef; });
                    for (auto& motion : view.motions)
                    { motion.position = pose->position; motion.yaw = pose->yaw; motion.velocity = velocity; }
                    if (view.motions.empty())
                    {
                        const auto* player = players.findPlayer(session->playerId());
                        const auto ownerIt = std::ranges::find(mBinding.mContainers, encounterRef,
                            [](const auto& c) { return c.mId.value(); });
                        if (player && ownerIt != mBinding.mContainers.end())
                        {
                            const auto poseCell = ownerIt->mCell.asExterior()
                                ? CellId::exterior(ownerIt->mCell.asExterior()->worldspace(),
                                      int32_t(std::floor(double(pose->position[0]) / 8192)),
                                      int32_t(std::floor(double(pose->position[1]) / 8192)))
                                : ownerIt->mCell;
                            if (player->transform().cell() == poseCell || player->transform().cell() == ownerIt->mCell)
                            {
                                const size_t ownerIdx = size_t(ownerIt - mBinding.mContainers.begin()) + playerCount();
                                const auto& sharedValues = (moving && moving->loot && moving->loot->replaces(ownerIdx))
                                    ? moving->loot->values(ownerIdx)
                                    : mRuntime.installedValues(ownerIdx);
                                std::array<std::optional<ItemPrototypeId>, static_cast<size_t>(EquipmentSlot::Count)> slots{};
                                for (int slot = 0; slot < InventoryStore::Slots; ++slot)
                                    if (sharedValues.mSlots[slot].isSet())
                                    {
                                        const auto item = std::ranges::find(sharedValues.mObjects, sharedValues.mSlots[slot],
                                            [](const auto& object) { return object.mRef.mRefNum; });
                                        if (item != sharedValues.mObjects.end())
                                            slots[slot] = mItemIds.at(item->mRef.mRefID);
                                    }
                                if (view.actors.empty())
                                    view.actors.push_back({ownerIt->mId, slots});
                                view.motions.push_back({encounterRef,
                                    moving ? moving->tick : std::max<uint64_t>(1, mActorTick),
                                    pose->position, velocity, pose->yaw});
                            }
                        }
                    }
                }
                else
                {
                    view.hiddenActors = {encounterRef};
                    view.actors.clear(); view.motions.clear();
                }
                result->containers.clear();
            }
            else if (stories)
            {
                if (townDepartureOnly)
                {
                    for (const auto& st : *stories)
                        if (st.last.character == session->playerId().value() && st.encounterLife
                            && !st.encounterReturned && !st.relocation && st.last.sourceReference)
                        {
                            if (std::ranges::find(view.hiddenActors, st.last.sourceReference) == view.hiddenActors.end())
                                view.hiddenActors.push_back(st.last.sourceReference);
                            std::erase_if(view.actors, [&](const auto& a) { return a.actor.value() == st.last.sourceReference; });
                            std::erase_if(view.motions, [&](const auto& m) { return m.placement == st.last.sourceReference; });
                        }
                }
                for (size_t sIdx = 0; sIdx < stories->size(); ++sIdx)
                {
                    const auto& st = (*stories)[sIdx];
                    if (st.last.character != session->playerId().value()) continue;
                    for (const auto& f : st.foreignStates)
                    {
                        if (f.isContainer) continue;
                        if (f.disabled)
                        {
                            if (std::ranges::find(view.hiddenActors, f.reference) == view.hiddenActors.end())
                                view.hiddenActors.push_back(f.reference);
                            std::erase_if(view.actors, [&](const auto& a) { return a.actor.value() == f.reference; });
                            std::erase_if(view.motions, [&](const auto& m) { return m.placement == f.reference; });
                        }
                        else if (f.relocation)
                        {
                            std::array<float, 3> velocity{};
                            if (f.activity && !f.activity->completed && mPersonalScriptState && scopeCandidate
                                && sIdx < mPersonalScriptState->size())
                            {
                                const auto prevIt = std::ranges::find((*mPersonalScriptState)[sIdx].foreignStates,
                                    f.reference, &PersonalScripts::Instance::ForeignState::reference);
                                if (prevIt != (*mPersonalScriptState)[sIdx].foreignStates.end() && prevIt->relocation)
                                    for (size_t axis = 0; axis < 3; ++axis)
                                    {
                                        const float raw = (f.relocation->position[axis] - prevIt->relocation->position[axis]) * 30.f;
                                        velocity[axis] = std::isfinite(raw) ? std::clamp(raw, -4096.f, 4096.f) : 0.f;
                                    }
                            }
                            for (auto& motion : view.motions)
                                if (motion.placement == f.reference)
                                {
                                    motion.position = f.relocation->position;
                                    motion.yaw = f.relocation->yaw;
                                    motion.velocity = velocity;
                                }
                        }
                    }
                }
            }
        }
        return result;
    }

    std::optional<LatestWinsCombatSnapshot> InventoryService::projectCombat(
        const CanonicalServerState& players, SessionId target, ServerTick tick, CanonicalRevision revision,
        const PreparedNativeInventory* candidate) const
    try
    {
        if (!mCombat || mRuntime.mFailedClosed)
        {
            Log(Debug::Warning) << "projectCombat failed: mCombat=" << bool(mCombat)
                << " failedClosed=" << mRuntime.mFailedClosed;
            return {};
        }
        const auto* session = players.findActiveSession(target);
        const auto* player = session ? players.findPlayer(session->playerId()) : nullptr;
        if (!player)
        {
            Log(Debug::Warning) << "projectCombat failed: missing session/player target=" << target.value();
            return {};
        }
        const auto* moving = dynamic_cast<const ActorTransaction*>(unwrapPlayerPhysics(candidate));
        const auto& binding = moving && moving->membership ? *moving->membership : mBinding;
        if (candidate && (!moving || &moving->service != this || moving->consumed || moving->beforeGeneration != mActorImageGeneration))
        {
            Log(Debug::Warning) << "projectCombat failed: candidate invalid moving=" << bool(moving)
                << " sameService=" << (moving && &moving->service == this)
                << " consumed=" << (moving && moving->consumed)
                << " beforeGen=" << (moving ? moving->beforeGeneration : 0)
                << " curGen=" << mActorImageGeneration;
            return {};
        }
        const auto& combat = moving && moving->combat ? *moving->combat : *mCombat;
        const size_t playersCount = binding.mPlayers.size();
        const CombatPlayerCount combatPlayers{playersCount};
        const std::span<const ActorCampaignTimedEffect> effects = moving ? moving->timedEffects : mTimedEffects;
        const auto combatRevision = CombatRevision::fromValue(std::max<uint64_t>(1,
            moving ? moving->tick : mActorTick)).value();
        const size_t selfIndex = actor(player->playerId());
        const auto self = loadCombatStats(mRuntime.mStore, combat.actors[selfIndex], effects, selfIndex, combatPlayers,
            combat.players[selfIndex].werewolf);
        const auto knockout = [&](size_t index) -> KnockoutSnapshot {
            return {uint8_t(combat.knockedDown[index] ? (combat.hitKnockdown[index] ? 3 : 2) : 1),
                uint16_t(combat.knockoutFrame[index]),
                combat.actors[index][8][2] > 0 && hasParalysis(effects, index)};
        };
        const auto snapshot = [&](const auto& stats, auto id) {
            return PlayerCombatSnapshot{id, combatRevision, stats.getHealth().getCurrent(),
                stats.getHealth().getModified(), stats.getFatigue().getCurrent(),
                stats.getFatigue().getModified(), stats.getMagicka().getCurrent(),
                stats.getMagicka().getModified(), stats.getHealth().getCurrent() <= 0, knockout(actor(id))};
        };
        const bool inSharedScope = physicalScope(player->playerId(), candidate) == 1
            || hasTownDeparture(player->playerId(), candidate);
        const auto observerPos = player->transform().position();
        const std::array<float, 3> observerPoint{float(double(observerPos.x()) / 1024),
            float(double(observerPos.y()) / 1024), float(double(observerPos.z()) / 1024)};
        const auto observerDistSq = [&](const std::array<float, 3>& pt) {
            const float dx = pt[0] - observerPoint[0], dy = pt[1] - observerPoint[1], dz = pt[2] - observerPoint[2];
            return dx * dx + dy * dy + dz * dz;
        };
        std::vector<PlayerCombatSnapshot> others;
        for (size_t index = 0; index < playersCount; ++index)
            if (index != selfIndex)
            {
                const auto* other = players.findPlayer(binding.mPlayers[index]);
                if (!other) continue;
                const bool otherShared = physicalScope(other->playerId(), candidate) == 1
                    || hasTownDeparture(other->playerId(), candidate);
                const bool sameScope = (inSharedScope && otherShared)
                    || physicalScope(other->playerId(), candidate) == physicalScope(player->playerId(), candidate);
                if (sameScope && sharesGameplayArea(other->transform().cell(), player->transform().cell()))
                    others.push_back(snapshot(loadCombatStats(mRuntime.mStore, combat.actors[index],
                        effects, index, combatPlayers, combat.players[index].werewolf), other->playerId()));
            }
        std::vector<PlayerSwingSnapshot> swings;
        if (!binding.mPlayerMelee.empty() && binding.mPlayerMelee[0])
            for (size_t index = 0; index < playersCount; ++index)
            {
                const auto owner = binding.mPlayers[index];
                if (index != selfIndex && std::ranges::none_of(others,
                        [&](const auto& other) { return other.playerId == owner; })) continue;
                PlayerSwingSnapshot projected{owner};
                if (const auto& swing = combat.swings[index])
                {
                    const auto* weapon = swing->weapon.empty() ? nullptr
                        : mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(swing->weapon));
                    const std::array<std::string_view, 3> directions{"chop", "slash", "thrust"};
                    auto clip = binding.mPlayerMelee[index](weapon, directions[swing->direction]);
                    clip.restore(swing->state);
                    // Presentation requires a nonzero life; world shots carry no
                    // target life in the durable swing and never use this value.
                    projected = {owner, swing->command, swing->source,
                        swing->targetLife ? swing->targetLife : 1,
                        uint8_t(swing->direction), uint8_t(unsigned(swing->state.mPhase) + 1),
                        uint8_t(swing->interruption), swing->strength, clip.phaseCompletion(), clip.group()};
                }
                swings.push_back(std::move(projected));
            }
        std::ranges::sort(swings, {}, &PlayerSwingSnapshot::playerId);
        std::vector<ActorCombatSnapshot> visible;
        std::vector<float> visibleDistances;
        const auto scene = moving ? moving->snapshot() : binding.mNavigatingActor->snapshot();
        if (inSharedScope)
        {
            if (sharesGameplayArea(actorCell(scene, &binding), player->transform().cell())
                && !isDepartedActorFor(player->playerId(), scene.mActor, candidate))
            {
            const auto npc = loadCombatStats(mRuntime.mStore, combat.actors[playersCount], effects, playersCount, combatPlayers);
            visible.push_back({ActorId::fromValue(scene.mActor).value(), combatRevision,
                npc.getHealth().getCurrent(), npc.getHealth().getModified(),
                npc.getFatigue().getCurrent(), npc.getFatigue().getModified(),
                npc.getMagicka().getCurrent(), npc.getMagicka().getModified(),
                npc.getHealth().getCurrent() <= 0});
            visible.back().knockout = knockout(playersCount);
            visibleDistances.push_back(observerDistSq(scene.mPosition));
            const auto& casting = moving ? moving->casting : mNpcCast;
            if (casting)
            {
                const auto timing = binding.mBoundCasts->ranges[casting->range];
                auto& projected = visible.back();
                projected.castId = casting->cast; projected.castPhase = uint8_t(casting->phase);
                projected.castRange = uint8_t(casting->range); projected.castElapsed = uint16_t(casting->elapsed);
                projected.castRelease = uint16_t(timing.releaseTicks); projected.castStop = uint16_t(timing.stopTicks);
            }
            }
            if (combat.actors.size() > playersCount + 1)
            {
                const auto neighbors = moving ? moving->neighborSnapshots() : binding.mNavigatingActor->neighborSnapshots();
                if (neighbors.size() + 1 != combat.npcPlacements.size())
                    throw std::invalid_argument("Native projected combat neighbor differs from placement");
                for (size_t i = 0; i < neighbors.size(); ++i)
                {
                    if (combat.npcPlacements[i + 1] != neighbors[i].mActor)
                        throw std::invalid_argument("Native projected neighbor placement changed");
                    if (!sharesGameplayArea(actorCell(neighbors[i], &binding), player->transform().cell())
                        || isDepartedActorFor(player->playerId(), neighbors[i].mActor, candidate)) continue;
                    const auto stats = loadCombatStats(mRuntime.mStore, combat.actors[i + playersCount + 1], effects, i + playersCount + 1, combatPlayers);
                    visible.push_back({ActorId::fromValue(neighbors[i].mActor).value(), combatRevision,
                        stats.getHealth().getCurrent(), stats.getHealth().getModified(),
                        stats.getFatigue().getCurrent(), stats.getFatigue().getModified(),
                        stats.getMagicka().getCurrent(), stats.getMagicka().getModified(),
                        stats.getHealth().getCurrent() <= 0});
                    visible.back().knockout = knockout(i + playersCount + 1);
                    visibleDistances.push_back(observerDistSq(neighbors[i].mPosition));
                }
            }
        }
        if (visible.size() > MaximumCombatSnapshotActors)
        {
            std::vector<size_t> order(visible.size());
            std::iota(order.begin(), order.end(), 0);
            std::partial_sort(order.begin(), order.begin() + MaximumCombatSnapshotActors, order.end(),
                [&](size_t a, size_t b) {
                    if (visible[a].dead != visible[b].dead) return !visible[a].dead;
                    if (visibleDistances[a] != visibleDistances[b]) return visibleDistances[a] < visibleDistances[b];
                    return visible[a].actorId < visible[b].actorId;
                });
            std::vector<ActorCombatSnapshot> capped;
            capped.reserve(MaximumCombatSnapshotActors);
            for (size_t i = 0; i < MaximumCombatSnapshotActors; ++i)
                capped.push_back(std::move(visible[order[i]]));
            visible = std::move(capped);
        }
        std::ranges::sort(visible, {}, &ActorCombatSnapshot::actorId);
        const auto* physTx = dynamic_cast<const PlayerPhysicsTransaction*>(candidate);
        const auto& playerFrames = physTx ? physTx->states : mPlayerFrames;
        std::vector<ActorPresentationSnapshot> presentation;
        {
            for (size_t index = 0; index < combat.actors.size(); ++index)
            {
                if (index < playersCount && index != selfIndex && std::ranges::none_of(others,
                        [&](const auto& other) { return other.playerId == binding.mPlayers[index]; })) continue;
                if (index >= playersCount && std::ranges::none_of(visible, [&](const auto& value) {
                    const auto placement = combat.npcPlacements.empty() ? scene.mActor
                        : combat.npcPlacements[index - playersCount];
                    return value.actorId.value() == placement;
                })) continue;
                ActorPresentationSnapshot p;
                p.id = index < playersCount ? binding.mPlayers[index].value()
                    : combat.npcPlacements.empty() ? scene.mActor : combat.npcPlacements[index - playersCount];
                p.kind = index < playersCount ? 1 : 2;
                p.life = index < playersCount ? combat.playerLives[index].generation : (index > playersCount && !true) ? 1 : index == playersCount
                    ? (moving && moving->life ? moving->life->generation : mLife->generation)
                    : (moving ? moving->neighborLives : mNeighborLives).at(index - (playersCount + 1)).generation;
                p.dead = combat.actors[index][8][2] <= 0;
                p.movementOwned = true;
                const std::array visibleEffects{ESM::MagicEffect::Invisibility, ESM::MagicEffect::Chameleon,
                    ESM::MagicEffect::Light, ESM::MagicEffect::NightEye, ESM::MagicEffect::DetectAnimal,
                    ESM::MagicEffect::DetectEnchantment, ESM::MagicEffect::DetectKey,
                    ESM::MagicEffect::Charm};
                const std::array movementEffects{ESM::MagicEffect::WaterBreathing, ESM::MagicEffect::SwiftSwim,
                    ESM::MagicEffect::WaterWalking, ESM::MagicEffect::Burden, ESM::MagicEffect::Feather,
                    ESM::MagicEffect::Jump, ESM::MagicEffect::Levitate, ESM::MagicEffect::SlowFall};
                for (const auto& effect : effects)
                    if (effect.actor == index)
                    {
                        if (!p.dead && effect.effectIndex < ESM::MagicEffect::Length)
                        {
                            const auto* visual = mRuntime.mStore.get<ESM::MagicEffect>().search(
                                ESM::MagicEffect::indexToRefId(int(effect.effectIndex)));
                            if (visual && (visual->mData.mFlags & ESM::MagicEffect::ContinuousVfx))
                                p.visualEffects.push_back(uint16_t(effect.effectIndex));
                        }
                        for (size_t i = 0; i < visibleEffects.size(); ++i)
                            if (effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(visibleEffects[i])))
                                p.visibility[i] += effect.magnitude;
                        if (!p.dead
                            && effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Telekinesis)))
                            p.telekinesis += effect.magnitude;
                        if (true)
                            for (size_t i = 0; i < movementEffects.size(); ++i)
                                if ((i != 6 || combat.levitationEnabled)
                                    && effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(movementEffects[i])))
                                    p.movement[i] += effect.magnitude;
                    }
                std::ranges::sort(p.visualEffects);
                p.visualEffects.erase(std::unique(p.visualEffects.begin(), p.visualEffects.end()), p.visualEffects.end());
                const auto setSwing = [&](const MeleeAnimation& clip, uint64_t action) {
                    p.action = action; p.group = clip.group(); p.phase = uint8_t(unsigned(clip.snapshot().mPhase) + 1);
                    p.direction = uint8_t(clip.direction()); p.strength = clip.snapshot().mStrength;
                    p.completion = clip.phaseCompletion(); p.rate = clip.phaseRate();
                };
                if (!p.dead && index < playersCount && combat.swings[index] && !combat.swings[index]->interruption)
                {
                    const auto& swing = *combat.swings[index];
                    const auto* weapon = swing.weapon.empty() ? nullptr
                        : mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(swing.weapon));
                    const std::array<std::string_view, 3> directions{"chop", "slash", "thrust"};
                    auto clip = binding.mPlayerMelee[index](weapon, directions[swing.direction]);
                    clip.restore(swing.state); setSwing(clip, swing.command);
                    p.strength = swing.strength;
                }
                if (!p.dead && index == playersCount)
                {
                    const auto& clip = moving ? moving->melee : mMelee;
                    const auto target = moving ? moving->target : mMeleeTarget;
                    if (clip && target) setSwing(*clip, combat.npcAction);
                }
                if (!p.dead && index > playersCount)
                {
                    const auto& attack = combat.neighborAttacks.at(index - (playersCount + 1));
                    if (attack.target)
                    {
                        const auto* weapon = attack.weapon.empty() ? nullptr
                            : mRuntime.mStore.get<ESM::Weapon>().find(ESM::RefId::stringRefId(attack.weapon));
                        const std::array<std::string_view, 3> directions{"chop", "slash", "thrust"};
                        auto clip = binding.mNeighborMeleeSet.at(index - (playersCount + 1))(weapon, rangedWeapon(weapon, true) ? "shoot" : directions.at(attack.direction));
                        clip.restore(attack.state); setSwing(clip, attack.action);
                    }
                }
                p.bodyAction = combat.bodyAction[index];
                if (p.dead)
                {
                    const auto& body = combat.deathBodies.at(index);
                    const auto& clips = (*binding.mBoundHits)[index].deaths;
                    const unsigned group = body.action && body.group ? body.group : 1;
                    p.group = MWMechanics::DeathAnimationGroups[group - 1];
                    p.bodyAction = body.action;
                    p.bodyStop = uint16_t(std::max(1u, clips[group - 1]));
                    p.bodyFrame = body.action ? float(body.frame) : float(p.bodyStop);
                }
                if (!p.dead && combat.knockedDown[index])
                {
                    p.bodyState = combat.hitKnockdown[index] ? 3 : 2;
                    const auto& bound = (*binding.mBoundHits)[index];
                    const auto timing = combat.hitKnockdown[index] ? bound.knockdown : bound.knockout;
                    p.bodyFrame = float(combat.knockoutFrame[index]); p.bodyStop = uint16_t(timing.stop);
                    p.loopStart = uint16_t(timing.loopStart); p.loopStop = uint16_t(timing.loopStop);
                }
                else if (!p.dead && combat.hitRecoveryTicks[index] && combat.hitGroup[index])
                {
                    p.bodyState = 4; p.hitGroup = uint8_t(combat.hitGroup[index]);
                    p.bodyStop = uint16_t((*binding.mBoundHits)[index].animations.ticks[p.hitGroup - 1]);
                    p.bodyFrame = float(p.bodyStop - combat.hitRecoveryTicks[index]);
                }
                std::optional<ActorCampaignCast> dynamicCast;
                if (index > playersCount)
                    if (const auto body = std::ranges::find(binding.mDynamicActors.bodies, p.id,
                            [](const auto& body) { return body.collision.actor; }); body != binding.mDynamicActors.bodies.end())
                        dynamicCast = body->casting;
                const auto& pending = index < playersCount ? combat.playerCasts[index]
                    : index == playersCount ? (moving ? moving->casting : mNpcCast)
                    : index - (playersCount + 1) < combat.neighborCasts.size() ? combat.neighborCasts[index - (playersCount + 1)] : dynamicCast;
                if (pending && !p.dead && p.bodyState == 1)
                {
                    const BoundCastAnimations* castSet = index < playersCount ? &binding.mPlayerCasts[index]
                        : index == playersCount ? (binding.mBoundCasts ? &*binding.mBoundCasts : nullptr)
                        : (binding.mDynamicCasts.find(p.id) != binding.mDynamicCasts.end()
                            ? &binding.mDynamicCasts.at(p.id) : nullptr);
                    if (castSet)
                    {
                        const auto timing = castSet->ranges[pending->range];
                        p.cast = pending->cast; p.castPhase = uint8_t(pending->phase); p.castRange = uint8_t(pending->range);
                        p.castElapsed = uint16_t(pending->elapsed); p.castRelease = uint16_t(timing.releaseTicks);
                        p.castStop = uint16_t(timing.stopTicks);
                    }
                }
                if (index < playersCount)
                    p.werewolf = combat.players[index].werewolf;
                if (!p.dead && index < playersCount && p.bodyState == 1 && p.cast == 0
                    && !(p.phase >= 1 && p.phase <= 3) && index < playerFrames.size())
                {
                    const auto& frame = playerFrames[index];
                    if (frame.heldAttackIntent >= 1 && frame.heldAttackIntent <= 5
                        && frame.heldWindupTicks > 0 && !frame.heldChargeGroup.empty())
                    {
                        if (p.phase == 4)
                        {
                            p.action = 0; p.phase = 0; p.direction = 0;
                            p.strength = 0.f; p.completion = 0.f; p.rate = 0.f;
                        }
                        p.group = frame.heldChargeGroup;
                        p.chargeState = frame.heldAttackIntent;
                        if (frame.heldAttackIntent == 5)
                            p.chargeCompletion = std::clamp(
                                std::fmod(float(frame.heldWindupTicks - 1u), 18.f) / 18.f, 0.f, 1.f);
                        else
                            p.chargeCompletion = frame.heldChargeDuration > 0.f
                                ? std::clamp((float(frame.heldWindupTicks) / 30.f) / frame.heldChargeDuration, 0.f, 1.f)
                                : 1.f;
                    }
                }
                if (p.dead)
                    p.drawState = 0;
                else if (p.cast != 0)
                    p.drawState = uint8_t(MWMechanics::DrawState::Spell);
                else if ((p.phase >= 1 && p.phase <= 3) || p.chargeState != 0)
                    p.drawState = uint8_t(MWMechanics::DrawState::Weapon);
                else if (index < playersCount)
                    p.drawState = uint8_t(std::min<uint64_t>(combat.players[index].drawState, 2));
                else if (index == playersCount)
                    p.drawState = (moving ? moving->target : mMeleeTarget)
                        ? uint8_t(MWMechanics::DrawState::Weapon) : uint8_t(MWMechanics::DrawState::Nothing);
                else
                    p.drawState = combat.neighborAttacks.at(index - (playersCount + 1)).target
                        ? uint8_t(MWMechanics::DrawState::Weapon) : uint8_t(MWMechanics::DrawState::Nothing);
                presentation.push_back(std::move(p));
            }
            std::ranges::sort(presentation, [](const auto& a, const auto& b) {
                return std::pair(a.kind, a.id) < std::pair(b.kind, b.id); });
        }
        const std::array skillIds{ESM::Skill::Block, ESM::Skill::ShortBlade, ESM::Skill::LongBlade,
            ESM::Skill::BluntWeapon, ESM::Skill::Axe, ESM::Skill::Spear, ESM::Skill::HandToHand,
            ESM::Skill::LightArmor, ESM::Skill::MediumArmor, ESM::Skill::HeavyArmor,
            ESM::Skill::Unarmored, ESM::Skill::Security, ESM::Skill::Alteration,
            ESM::Skill::Conjuration, ESM::Skill::Destruction, ESM::Skill::Illusion,
            ESM::Skill::Mysticism, ESM::Skill::Restoration, ESM::Skill::Enchant};
        const auto* selfNpc = mRuntime.ownerPtr(selfIndex).get<ESM::NPC>();
        const auto* selfClass = selfNpc && !selfNpc->mBase->mClass.empty()
            ? mRuntime.mStore.get<ESM::Class>().search(selfNpc->mBase->mClass) : nullptr;
        const auto& skillGmst = mRuntime.mStore.get<ESM::GameSetting>();
        const auto skillProgressRequirement = [&](ESM::RefId skillId) {
            float req = 1.f + self.getSkill(skillId).getBase();
            const auto* skill = mRuntime.mStore.get<ESM::Skill>().search(skillId);
            if (selfClass && skill)
            {
                float typeFactor = skillGmst.find("fMiscSkillBonus")->mValue.getFloat();
                const int idx = ESM::Skill::refIdToIndex(skill->mId);
                for (const auto& pair : selfClass->mData.mSkills)
                {
                    if (pair[0] == idx) { typeFactor = skillGmst.find("fMinorSkillBonus")->mValue.getFloat(); break; }
                    if (pair[1] == idx) { typeFactor = skillGmst.find("fMajorSkillBonus")->mValue.getFloat(); break; }
                }
                if (typeFactor > 0.f) req *= typeFactor;
                if (skill->mData.mSpecialization == selfClass->mData.mSpecialization)
                {
                    const float spec = skillGmst.find("fSpecialSkillBonus")->mValue.getFloat();
                    if (spec > 0.f) req *= spec;
                }
            }
            return std::max(1.f, req);
        };
        std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> skills{};
        for (size_t index = 0; index < skills.size(); ++index)
        {
            const auto& stat = combat.actors[selfIndex][11 + ESM::Skill::refIdToIndex(skillIds[index])];
            const float normalized = std::clamp(stat[4] / skillProgressRequirement(skillIds[index]),
                0.f, std::nextafter(1.f, 0.f));
            skills[index] = {static_cast<ReplicatedCombatSkill>(index),
                self.getSkill(skillIds[index]).getModified(), normalized};
        }
        std::vector<PhysicalProjectileSnapshot> projectiles;
        std::vector<MagicProjectileSnapshot> magicProjectiles;
        if (inSharedScope)
        {
            projectiles.reserve(combat.arrows.size());
            for (const auto& arrow : combat.arrows)
                if ((arrow.cell && sharesGameplayArea(*arrow.cell, player->transform().cell())))
                projectiles.push_back({uint8_t(arrow.casterKind), uint8_t(arrow.terminal),
                    arrow.caster, arrow.casterLife, arrow.command, arrow.releaseTick, arrow.ammoRecord,
                    arrow.position, arrow.velocity});
            if (projectiles.size() > MaximumReplicatedPhysicalProjectiles)
            {
                std::partial_sort(projectiles.begin(), projectiles.begin() + MaximumReplicatedPhysicalProjectiles, projectiles.end(),
                    [&](const auto& a, const auto& b) {
                        if ((a.terminal == 0) != (b.terminal == 0)) return a.terminal == 0;
                        return observerDistSq(a.position) < observerDistSq(b.position);
                    });
                projectiles.resize(MaximumReplicatedPhysicalProjectiles);
            }
            std::ranges::sort(projectiles, [](const auto& a, const auto& b) {
                return std::tuple(a.casterKind, a.caster, a.casterLife, a.command)
                    < std::tuple(b.casterKind, b.caster, b.casterLife, b.command);
            });
        }
        if (inSharedScope)
        {
            const auto& flights = moving ? moving->projectiles : mProjectiles;
            magicProjectiles.reserve(flights.size());
            for (const auto& flight : flights)
                if ((flight.cell && sharesGameplayArea(*flight.cell, player->transform().cell())))
                magicProjectiles.push_back({uint8_t(flight.casterKind == 2 ? 2 : 1), uint8_t(flight.sourceKind),
                    flight.caster, std::max<uint64_t>(1, flight.casterLife), flight.commandId,
                    magicVisualRecord(flight.sourceKind, flight.effectSource),
                    flight.position, {flight.step[0] * 30.f, flight.step[1] * 30.f, flight.step[2] * 30.f}});
            if (magicProjectiles.size() > MaximumReplicatedMagicProjectiles)
            {
                std::partial_sort(magicProjectiles.begin(), magicProjectiles.begin() + MaximumReplicatedMagicProjectiles, magicProjectiles.end(),
                    [&](const auto& a, const auto& b) {
                        return observerDistSq(a.position) < observerDistSq(b.position);
                    });
                magicProjectiles.resize(MaximumReplicatedMagicProjectiles);
            }
            std::ranges::sort(magicProjectiles, [](const auto& a, const auto& b) {
                return std::tuple(a.casterKind, a.caster, a.casterLife, a.command)
                    < std::tuple(b.casterKind, b.caster, b.casterLife, b.command);
            });
        }
        auto created = LatestWinsCombatSnapshot::create(target, session->sessionGeneration(), tick, revision,
            player->playerId(), combatRevision, self.getHealth().getCurrent(), self.getHealth().getModified(),
            self.getFatigue().getCurrent(), self.getFatigue().getModified(), self.getMagicka().getCurrent(),
            self.getMagicka().getModified(), self.getHealth().getCurrent() <= 0,
            visible, skills, others, {}, swings, knockout(selfIndex), presentation, projectiles, magicProjectiles);
        auto* value = std::get_if<LatestWinsCombatSnapshot>(&created);
        if (!value)
        {
            const auto& err = std::get<CombatReplicationDecodeError>(created);
            Log(Debug::Warning) << "projectCombat failed: LatestWinsCombatSnapshot::create code="
                << int(err.code) << " observed=" << err.observed << " limit=" << err.limit
                << " index=" << err.index << " tick=" << tick.value()
                << " visible=" << visible.size() << " presentation=" << presentation.size()
                << " projectiles=" << projectiles.size() << " magicProjectiles=" << magicProjectiles.size();
            return std::nullopt;
        }
        return std::optional<LatestWinsCombatSnapshot>(std::move(*value));
    }
    catch (const std::exception& e)
    {
        Log(Debug::Warning) << "projectCombat threw std::exception: " << e.what();
        return {};
    }
    catch (...)
    {
        Log(Debug::Warning) << "projectCombat threw unknown exception";
        return {};
    }

    std::optional<ReliableCombatEventBatch> InventoryService::projectCombatEvents(
        const CanonicalServerState& players, SessionId target, ServerTick tick, CanonicalRevision revision,
        const PreparedNativeInventory* candidate) const
    try
    {
        if (!candidate) return {};
        const auto* staged = dynamic_cast<const ActorTransaction*>(unwrapPlayerPhysics(candidate));
        const auto* session = players.findActiveSession(target);
        if (!staged || &staged->service != this || staged->consumed || staged->beforeGeneration != mActorImageGeneration
            || !session || staged->tick != tick.value()
            || (staged->playerHits.empty() && staged->actorHits.empty() && staged->playerVsPlayerHits.empty()
                && staged->spellCasts.empty() && staged->magicImpactCues.empty())) return {};
        const auto* observer = players.findPlayer(session->playerId());
        const auto& binding = staged->membership ? *staged->membership : mBinding;
        const auto scene = staged->snapshot();
        if (!observer) return {};
        const bool observerShared = physicalScope(observer->playerId(), candidate) == 1
            || hasTownDeparture(observer->playerId(), candidate);
        const bool actorVisible = observerShared && sharesGameplayArea(observer->transform().cell(), actorCell(scene, &binding));
        if (!actorVisible && !true) return {};
        const auto playerVisible = [&](uint64_t id) {
            const auto player = PlayerId::fromValue(id);
            const auto* caster = player ? players.findPlayer(*player) : nullptr;
            const bool casterShared = caster && (physicalScope(caster->playerId(), candidate) == 1
                || hasTownDeparture(caster->playerId(), candidate));
            const bool sameScope = caster && ((observerShared && casterShared)
                || physicalScope(caster->playerId(), candidate) == physicalScope(observer->playerId(), candidate));
            return sameScope && (caster->playerId() == observer->playerId()
                || sharesGameplayArea(caster->transform().cell(), observer->transform().cell()));
        };
        const auto npcVisible = [&](uint64_t id) {
            if (!observerShared || isDepartedActorFor(observer->playerId(), id, candidate)) return false;
            if (id == scene.mActor) return sharesGameplayArea(observer->transform().cell(), actorCell(scene, &binding));
            const auto frames = staged->neighborSnapshots();
            const auto frame = std::ranges::find(frames, id, &ActorSceneSnapshot::mActor);
            return frame != frames.end() && sharesGameplayArea(observer->transform().cell(), actorCell(*frame, &binding));
        };
        auto actorEvents = staged->actorHits;
        auto playerHits = staged->playerHits;
        auto playerVsPlayerHits = staged->playerVsPlayerHits;
        auto magicEvents = staged->spellCasts;
        auto cues = staged->magicImpactCues;
        {
            if (true)
            {
                std::erase_if(actorEvents, [&](const auto& event) {
                    return !npcVisible(event.attackerActorId.value()) || !playerVisible(event.targetPlayerId.value());
                });
                std::erase_if(playerHits, [&](const auto& event) {
                    return !npcVisible(event.targetActorId.value()) || !playerVisible(event.attackerPlayerId.value());
                });
                std::erase_if(playerVsPlayerHits, [&](const auto& event) {
                    return !playerVisible(event.attackerPlayerId.value()) || !playerVisible(event.targetPlayerId.value());
                });
            }
            else if (!actorVisible) { actorEvents.clear(); playerHits.clear(); playerVsPlayerHits.clear(); }
            std::erase_if(magicEvents, [&](const auto& event) {
                return event.actorCaster() ? !npcVisible(event.casterId()) : !playerVisible(event.casterId());
            });
            std::erase_if(cues, [&](const auto& cue) {
                {
                    for (const auto& flights : {std::span<const ActorCampaignProjectile>(mProjectiles),
                            std::span<const ActorCampaignProjectile>(staged->projectiles)})
                        for (const auto& flight : flights)
                            if (flight.casterKind == cue.casterKind && flight.caster == cue.caster
                                && flight.commandId == cue.command && flight.cell)
                                return !observerShared || !sharesGameplayArea(*flight.cell, observer->transform().cell());
                }
                return cue.casterKind == 2 ? !npcVisible(cue.caster) : !playerVisible(cue.caster);
            });
        }
        if (playerHits.empty() && actorEvents.empty() && playerVsPlayerHits.empty()
            && magicEvents.empty() && cues.empty()) return {};
        auto created = ReliableCombatEventBatch::create(target, session->sessionGeneration(), tick,
            revision, playerHits, actorEvents, magicEvents, {}, cues, playerVsPlayerHits);
        auto* value = std::get_if<ReliableCombatEventBatch>(&created);
        return value ? std::optional<ReliableCombatEventBatch>(std::move(*value)) : std::nullopt;
    }
    catch (...) { return {}; }

    std::optional<ServerApp::InventoryInterestDelivery> InventoryService::project(const CanonicalServerState& players,
        SessionId target, ServerTick tick, CanonicalRevision revision, const PreparedCommand* candidate,
        const EquipmentRuntime::PreparedEquipment* equipped, const EquipmentRuntime::PreparedWorldTransfer* world,
        std::optional<CellId> area,
        const ActorSceneSnapshot* moving, std::span<const WeaponWear> wear,
        std::span<const ItemCharge> charges,
        const ActorCampaignCombat* stagedCombat,
        const EquipmentRuntime::PreparedRespawn* respawn,
        const EquipmentRuntime::PreparedProjectileLoot* loot, const InventoryServiceBinding* stagedBinding,
        std::span<const ActorSceneSnapshot> actorFrames, bool equipmentOnly) const
    try
    {
        const auto& binding = stagedBinding ? *stagedBinding : mBinding;
        const size_t playersCount = binding.mPlayers.size();
        if (mRuntime.mRestartActor || mRuntime.mFailedClosed) return std::nullopt;
        const auto* session = players.findActiveSession(target);
        const auto* player = session ? players.findPlayer(session->playerId()) : nullptr;
        if (!player) return std::nullopt;
        const auto visibleCell = area.value_or(player->transform().cell());
        const auto index = actor(player->playerId());
        const auto values = [&](size_t owner) {
            auto state = loot && loot->replaces(owner) ? loot->values(owner)
                : respawn && respawn->owner() == owner ? respawn->values()
                : world ? mRuntime.preparedValues(*world, owner)
                : equipped ? mRuntime.preparedValues(*equipped, owner)
                : candidate ? mRuntime.preparedValues(candidate->mTransfer, owner) : mRuntime.installedValues(owner);
            for (const auto& change : wear) if (!loot && owner == change.owner)
            {
                const auto item = std::ranges::find(state.mObjects, change.before.mItem,
                    [](const auto& object) { return object.mRef.mRefNum; });
                if (item == state.mObjects.end()) throw std::invalid_argument("Native melee projection lost weapon identity");
                item->mRef.mChargeInt = change.condition;
                if (change.condition == 0) state.mSlots[change.slot] = {};
            }
            for (const auto& charge : charges) if (!loot && owner == charge.owner)
            {
                const auto item = std::ranges::find(state.mObjects, charge.item,
                    [](const auto& object) { return object.mRef.mRefNum; });
                if (item == state.mObjects.end() || item->mRef.mEnchantmentCharge != charge.before)
                    throw std::invalid_argument("Native magic projection lost item identity");
                if (charge.consume)
                {
                    if (item->mRef.mCount <= 0)
                        throw std::invalid_argument("Native magic projection lost consumable count");
                    --item->mRef.mCount;
                    if (item->mRef.mCount == 0)
                        for (auto& slot : state.mSlots) if (slot == charge.item) slot = {};
                }
                else item->mRef.mEnchantmentCharge = charge.after;
            }
            return state;
        };
        const auto commandVersion = loot ? loot->revision() : respawn ? respawn->revision()
            : world ? world->revision() : equipped ? equipped->candidate().mRevision
            : candidate ? candidate->candidate().mRevision : mWorld.getPtrRegistryRevision();
        const auto version = commandVersion + (loot ? 0 : wear.size() + charges.size());
        const InventoryBaselineHeader header{ target, session->sessionGeneration(), tick, revision, 0, 1 };
        ServerApp::InventoryInterestDelivery result{ .targetSession = target };
        if (!equipmentOnly)
        {
            const auto installed = values(index);
            const auto items = stacks(installed, mItemIds, mRuntime.mStore);
            std::vector<EquipmentBinding> equipment;
            static_assert(static_cast<int>(EquipmentSlot::Count) == InventoryStore::Slots);
            for (int slot = 0; slot < InventoryStore::Slots; ++slot)
                if (installed.mSlots[slot].isSet())
                    equipment.push_back({static_cast<EquipmentSlot>(slot), wireId(installed.mSlots[slot])});
            auto inventory = ReliablePlayerInventoryBaseline::create(header, player->playerId(),
                InventoryRevision::fromValue(version).value(), items, equipment);
            if (!std::holds_alternative<ReliablePlayerInventoryBaseline>(inventory)) return std::nullopt;
            result.playerInventory.push_back(std::get<ReliablePlayerInventoryBaseline>(std::move(inventory)));
        }
        const auto publicSlots = [&](const PlainEquipmentValues& state) {
            std::array<std::optional<ItemPrototypeId>, static_cast<size_t>(EquipmentSlot::Count)> slots{};
            for (int slot = 0; slot < InventoryStore::Slots; ++slot)
                if (state.mSlots[slot].isSet())
                {
                    const auto item = std::ranges::find(state.mObjects, state.mSlots[slot],
                        [](const auto& object) { return object.mRef.mRefNum; });
                    if (item == state.mObjects.end()) throw std::logic_error("Public equipment item missing");
                    slots[slot] = mItemIds.at(item->mRef.mRefID);
                }
            return slots;
        };
        std::vector<CellId> neighborCells;
        std::vector<CellId> visibleCells{ visibleCell };
        if (!area && visibleCell.asExterior())
        {
            for (const auto* domain : binding.worldDomains())
            {
                const auto* exterior = domain->mCell.asExterior();
                if (!exterior || domain->mCell == visibleCell
                    || exterior->worldspace() != visibleCell.asExterior()->worldspace()
                    || std::abs(int64_t(exterior->gridX()) - visibleCell.asExterior()->gridX()) > 1
                    || std::abs(int64_t(exterior->gridY()) - visibleCell.asExterior()->gridY()) > 1)
                    continue;
                neighborCells.push_back(domain->mCell);
                visibleCells.push_back(domain->mCell);
            }
        }
        const auto inVisible = [&](const CellId& cell) {
            return std::ranges::find(visibleCells, cell) != visibleCells.end();
        };

        std::vector<PublicActorEquipmentMember> actors;
        std::vector<ActorSceneSnapshot> installedFrames;
        if (actorFrames.empty() && binding.mNavigatingActor)
        {
            installedFrames = binding.mNavigatingActor->neighborSnapshots();
            installedFrames.push_back(binding.mNavigatingActor->snapshot());
            actorFrames = installedFrames;
        }
        const auto* life = stagedCombat ? stagedCombat : mCombat ? &*mCombat : nullptr;
        for (size_t i = 0; i < binding.mContainers.size(); ++i)
        {
            const auto& shared = binding.mContainers[i];
            const bool deadActor = combatCorpse(shared.mId.value(), life);
            const auto frame = std::ranges::find(actorFrames, shared.mId.value(), &ActorSceneSnapshot::mActor);
            const auto selectedPosition = frame != actorFrames.end() ? std::optional(*frame)
                : deadActor ? std::optional(moving && i + playersCount == mCombatNpcOwner ? *moving
                    : binding.mNavigatingActor->forActor(shared.mId.value()).snapshot()) : std::nullopt;
            const auto sharedCell = selectedPosition && shared.mCell.asExterior()
                ? CellId::exterior(shared.mCell.asExterior()->worldspace(),
                    int32_t(std::floor(double(selectedPosition->mPosition[0])/8192)),
                    int32_t(std::floor(double(selectedPosition->mPosition[1])/8192))) : shared.mCell;
            const auto sharedPosition = selectedPosition
                ? Position3(int64_t(std::llround(double(selectedPosition->mPosition[0]) * 1024)),
                    int64_t(std::llround(double(selectedPosition->mPosition[1]) * 1024)),
                    int64_t(std::llround(double(selectedPosition->mPosition[2]) * 1024))) : shared.mPosition;
            // Keep the authored placement controlled while its origin is visible,
            // too: otherwise a late observer could render its local frozen copy.
            // V20's fixed neighborhood always retains that origin cell.
            const bool ownerActor = mRuntime.mStore.find(shared.mBase) == ESM::NPC::sRecordId
                || mRuntime.mStore.find(shared.mBase) == ESM::Creature::sRecordId;
            const bool corpse = i + playersCount < mRuntime.ownerCount() && initialCorpse(mRuntime.ownerPtr(i + playersCount));
            const bool inPrimary = (sharedCell == visibleCell);
            const bool inNeighborhood = inPrimary || inVisible(sharedCell);
            const bool originVisible = ownerActor && !corpse && !deadActor && inVisible(shared.mCell);
            if (!inNeighborhood && !originVisible) continue;
            if (equipmentOnly && !deadActor && !(ownerActor && !corpse)) continue;
            if (!inPrimary && !deadActor && !(ownerActor && !corpse)) continue;
            const auto sharedValues = values(i + playersCount);
            if (deadActor)
                actors.push_back({shared.mId, publicSlots(sharedValues)});
            if (ownerActor && !corpse && !deadActor)
            {
                // Appearance only: no private stacks, counts or transfer revision.
                // Empty slots also suppress any locally selected starting gear.
                actors.push_back({shared.mId, publicSlots(sharedValues)});
                continue;
            }
            if (equipmentOnly || !inPrimary) continue;
            std::vector<EquipmentBinding> slots;
            for (int slot = 0; slot < InventoryStore::Slots; ++slot)
                if (sharedValues.mSlots[slot].isSet())
                    slots.push_back({static_cast<EquipmentSlot>(slot), wireId(sharedValues.mSlots[slot])});
            auto baseline = ReliableContainerInventoryBaseline::create(header, shared.mId, sharedCell,
                sharedPosition, ContainerRevision::fromValue(version).value(), 0,
                stacks(sharedValues, mItemIds, mRuntime.mStore), slots);
            if (!std::holds_alternative<ReliableContainerInventoryBaseline>(baseline)) return std::nullopt;
            result.containers.push_back(std::get<ReliableContainerInventoryBaseline>(std::move(baseline)));
        }
        if (!equipmentOnly)
        {
            std::optional<decltype(MWWorld::actorRecords(mRuntime.mStore))> cachedActorRecords;
            const auto buildGroundCell = [&](CellId cell) -> std::optional<ReliableGroundItemBaseline> {
                std::vector<GroundItemInterestMember> groundItems;
                std::vector<uint64_t> placements;
                std::vector<GroundItemPresentation> presentation;
                const auto* domain = worldDomain(cell);
                if (domain)
                {
                    for (const auto& [id, ref] : domain->mPlacements) placements.push_back(id);
                    const auto state = cellWorldValues(cell, world);
                    for (const auto& stack : stacks(state, mItemIds, mRuntime.mStore, domain))
                    {
                        const auto& ref = std::ranges::find_if(state.mObjects, [&](const auto& value) {
                            return worldId(value.mRef.mRefNum, *domain) == stack.stackId;
                        })->mRef;
                        groundItems.push_back({stack, worldPosition(ref), WorldItemRevision::fromValue(version).value()});
                        presentation.push_back({stack.stackId, {ref.mPos.rot[0], ref.mPos.rot[1], ref.mPos.rot[2]}, ref.mScale});
                    }
                }
                std::vector<uint64_t> teleports;
                if (binding.mTeleportDoors)
                    for (const auto& teleport : *binding.mTeleportDoors)
                        if (teleport.mCell == cell) teleports.push_back(teleport.mId);
                std::ranges::sort(teleports);
                std::vector<NativeActorSpawn> spawns = domain ? domain->mActorSpawns : std::vector<NativeActorSpawn>{};
                if (binding.mNavigatingActor && !binding.mDynamicActors.bodies.empty())
                {
                    if (!cachedActorRecords)
                        cachedActorRecords = MWWorld::actorRecords(mRuntime.mStore);
                    for (const auto& body : binding.mDynamicActors.bodies)
                    {
                        const auto owner = std::ranges::find(binding.mContainers, body.collision.actor,
                            [](const auto& entry) { return entry.mId.value(); });
                        if (owner == binding.mContainers.end()) continue;
                        CellId bodyCell = owner->mCell;
                        if (bodyCell.asExterior())
                        {
                            const auto frame = std::ranges::find(actorFrames, body.collision.actor, &ActorSceneSnapshot::mActor);
                            if (frame != actorFrames.end())
                                bodyCell = CellId::exterior(bodyCell.asExterior()->worldspace(),
                                    int32_t(std::floor(double(frame->mPosition[0]) / 8192)),
                                    int32_t(std::floor(double(frame->mPosition[1]) / 8192)));
                        }
                        if (bodyCell != cell) continue;
                        const auto record = std::ranges::find(*cachedActorRecords, body.collision.record,
                            [](const auto& entry) { return entry.second; });
                        if (record == cachedActorRecords->end())
                            throw std::invalid_argument("Dynamic actor record absent from loadout");
                        spawns.push_back({body.collision.actor, record->first});
                    }
                    std::ranges::sort(spawns, {}, &NativeActorSpawn::placement);
                }
                auto ground = ReliableGroundItemBaseline::create(header, cell, groundItems, placements, presentation,
                    domain != nullptr, teleports, {}, {}, spawns);
                if (!std::holds_alternative<ReliableGroundItemBaseline>(ground)) return std::nullopt;
                return std::get<ReliableGroundItemBaseline>(std::move(ground));
            };
            auto primaryGround = buildGroundCell(visibleCell);
            if (!primaryGround) return std::nullopt;
            for (const auto& nbCell : neighborCells)
            {
                auto neighbor = buildGroundCell(nbCell);
                if (!neighbor) return std::nullopt;
                primaryGround->neighbors.push_back(std::move(*neighbor));
            }
            if (!primaryGround->neighbors.empty())
                std::ranges::sort(primaryGround->neighbors, {}, &ReliableGroundItemBaseline::cell);
            result.groundItems.push_back(std::move(*primaryGround));
        }
        std::vector<PublicEquipmentMember> visible;
        std::vector<PublicPlayerAppearance> appearances;
        for (size_t i = 0; i < playersCount; ++i)
            if (const auto* other = players.findPlayer(binding.mPlayers[i]);
                other && inVisible(other->transform().cell()))
            {
                visible.push_back({other->playerId(), publicSlots(values(i))});
                if (binding.mNavigatingActor && binding.mCharacters[i])
                    appearances.push_back({other->playerId(), *binding.mCharacters[i]->appearance()});
            }
        std::ranges::sort(visible, {}, &PublicEquipmentMember::player);
        std::ranges::sort(appearances, {}, &PublicPlayerAppearance::player);
        std::ranges::sort(actors, {}, &PublicActorEquipmentMember::actor);
        actors.erase(std::unique(actors.begin(), actors.end(), [](const auto& a, const auto& b) {
            return a.actor == b.actor;
        }), actors.end());
        auto publicEquipment = LatestWinsEquipmentSnapshot::create(target, session->sessionGeneration(), tick, revision,
            visible, actors, {}, appearances, bool(binding.mNavigatingActor));
        if (!std::holds_alternative<LatestWinsEquipmentSnapshot>(publicEquipment)) return std::nullopt;
        result.equipment = std::get<LatestWinsEquipmentSnapshot>(std::move(publicEquipment));
        return result;
    }
    catch (...) { return std::nullopt; }

}
