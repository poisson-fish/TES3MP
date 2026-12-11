#include "inventory_service_internal.hpp"

namespace TES3MP::Native
{
    using namespace InventoryDetail;

    const PreparedNativeInventory* InventoryService::unwrapPlayerPhysics(const PreparedNativeInventory* candidate) const
    {
        const auto* physics = dynamic_cast<const PlayerPhysicsTransaction*>(candidate);
        return physics ? physics->native.get() : candidate;
    }

    const PersonalScripts::State* InventoryService::personalState(const PreparedNativeInventory* candidate) const
    {
        candidate = unwrapPlayerPhysics(candidate);
        if (const auto* dialogue = dynamic_cast<const DialogueTransaction*>(candidate))
        {
            if (&dialogue->service != this || dialogue->beforeGeneration != mActorImageGeneration)
                throw std::invalid_argument("Stale encounter candidate");
            return &dialogue->state;
        }
        if (const auto* transaction = dynamic_cast<const ActorTransaction*>(candidate))
        {
            if (&transaction->service != this || transaction->consumed || transaction->beforeGeneration != mActorImageGeneration)
                throw std::invalid_argument("Stale encounter candidate");
            if (transaction->personalScripts) return &transaction->personalScripts->state;
        }
        return mPreparingPersonalState ? mPreparingPersonalState : mPersonalScriptState ? &*mPersonalScriptState : nullptr;
    }


    std::optional<PlayerPhysicsBaseline> InventoryService::projectPlayerPhysics(
        const CanonicalServerState& players, PlayerId player, const PreparedNativeInventory* candidate) const
    {
        if (candidate)
        {
            for (const auto& motion : candidate->playerMotions())
                if (motion.player == player) return motion.physics;
            const auto* prepared = dynamic_cast<const PlayerPhysicsTransaction*>(candidate);
            const size_t index = actor(player);
            if (!prepared || !prepared->states[index].root || !prepared->scene
                || !prepared->scene->hasPlayer(PlayerHullBase + index)) return {};
            const auto frame = prepared->steps[index] ? prepared->steps[index]->snapshot()
                : prepared->scene->forPlayer(PlayerHullBase + index).snapshot();
            const auto* native = dynamic_cast<const ActorTransaction*>(prepared->native.get());
            const bool blocked = native && native->combat
                && (native->combat->actors[index][8][2] <= 0 || native->combat->knockedDown[index]
                    || native->combat->hitRecoveryTicks[index] || hasParalysis(native->timedEffects, index));
            return PlayerPhysicsBaseline{frame.mInertia, frame.mLastStuckPosition, frame.mFallHeight, frame.mBreath,
                frame.mStuckFrames, frame.mGrounded, frame.mSlope, frame.mWalkingOnWater, prepared->states[index].sequence,
                prepared->states[index].controls.jump, blocked};
        }
        const size_t index = actor(player);
        const auto& state = mPlayerFrames[index];
        const auto* canonical = players.findPlayer(player);
        if (!state.root || !canonical || state.root != canonical->transform() || state.epoch != canonical->authorityEpoch().value()
            || !mBinding.mNavigatingActor->hasPlayer(PlayerHullBase + index)) return {};
        const auto frame = mBinding.mNavigatingActor->forPlayer(PlayerHullBase + index).snapshot();
        const auto session = std::ranges::find_if(players.activeSessions(),
            [&](const auto& entry) { return entry.playerId() == player; });
        const uint64_t sequence = session != players.activeSessions().end()
            && session->sessionId().value() == state.session && session->sessionGeneration().value() == state.generation
            ? state.sequence : 0;
        return PlayerPhysicsBaseline{frame.mInertia, frame.mLastStuckPosition, frame.mFallHeight, frame.mBreath,
            frame.mStuckFrames, frame.mGrounded, frame.mSlope, frame.mWalkingOnWater, sequence, state.controls.jump,
            mCombat && (mCombat->actors[index][8][2] <= 0 || mCombat->knockedDown[index]
                || mCombat->hitRecoveryTicks[index] || hasParalysis(mTimedEffects, index))};
    }

    std::unique_ptr<PreparedNativeInventory> InventoryService::prepareNativeTick(
        const CanonicalServerState& inputPlayers, ServerTick tick, float seconds,
        std::unique_ptr<PreparedNativeInventory> command, const CanonicalWorldState* world,
        std::optional<WaitRestRequest> waitRest, std::span<const ServerCommandProposal> controls)
    {
        if (!mBinding.mNavigatingActor)
            return prepareNativeTick(inputPlayers, tick, seconds, std::move(command), {}, world, {}, {}, {}, {}, waitRest);
        std::unique_ptr<DialogueTransaction> dialogue;
        if (auto* value = dynamic_cast<DialogueTransaction*>(command.get()))
        {
            if (&value->service != this || value->beforeGeneration != mActorImageGeneration || inventoryImage().empty())
                return {};
            command.release();
            dialogue.reset(value);
        }
        struct ScopeRestore
        {
            InventoryService& service;
            const PersonalScripts::State* previous;
            ~ScopeRestore() { service.mPreparingPersonalState = previous; }
        } scopeRestore{*this, mPreparingPersonalState};
        mPreparingPersonalState = dialogue ? &dialogue->state : mPersonalScriptState ? &*mPersonalScriptState : nullptr;
        if (!mBinding.mNavigatingActor || !mCombat || controls.size() > MaximumServerCommandsPerTick
            || !std::isfinite(seconds) || std::abs(seconds - 1.f / 30.f) > 1e-6f)
            throw std::invalid_argument("Player physics authority unavailable");
        const size_t playersCount = playerCount();
        // When a teleport door or join changed a player's cell during
        // prepareCommands, load the destination region BEFORE binding player
        // hulls so the player enters loaded geometry with zero redundant rebuild.
        {
            bool needsCellSync = !mBinding.mNavigatingActor->loaded();
            for (const auto& session : inputPlayers.activeSessions())
            {
                const auto* player = inputPlayers.findPlayer(session.playerId());
                if (!player || std::ranges::find(mBinding.mPlayers, player->playerId()) == mBinding.mPlayers.end()
                    || !mBinding.mCharacters[actor(player->playerId())])
                    continue;
                const auto playerCell = player->transform().cell();
                if (!worldDomain(playerCell))
                {
                    needsCellSync = true;
                    break;
                }
                const size_t idx = worldIndex(playerCell);
                if (idx >= mActiveAreas.size() || !mActiveAreas[idx])
                {
                    needsCellSync = true;
                    break;
                }
                if (const auto* ext = playerCell.asExterior())
                {
                    for (int dy = -1; dy <= 1 && !needsCellSync; ++dy)
                        for (int dx = -1; dx <= 1; ++dx)
                        {
                            const int64_t gx = int64_t(ext->gridX()) + dx;
                            const int64_t gy = int64_t(ext->gridY()) + dy;
                            if (gx >= -32768 && gx <= 32767 && gy >= -32768 && gy <= 32767
                                && !worldDomain(CellId::exterior(ext->worldspace(), int32_t(gx), int32_t(gy))))
                            {
                                needsCellSync = true;
                                break;
                            }
                        }
                    if (needsCellSync) break;
                }
            }
            if (needsCellSync)
                synchronizeCells(inputPlayers);
        }
        auto transaction = std::make_unique<PlayerPhysicsTransaction>(*this);
        transaction->states = mPlayerFrames;
        transaction->bindings = mPlayerControlBindings;
        auto players = std::vector(inputPlayers.players().begin(), inputPlayers.players().end());
        bool rebuildPlayers = false;
        std::vector<bool> relocatedThisTick(playersCount, false);
        std::vector<uint64_t> removedPlayers;
        for (size_t i = 0; i < playersCount; ++i)
        {
            const auto* player = inputPlayers.findPlayer(mBinding.mPlayers[i]);
            auto& state = transaction->states[i];
            if (!player || !mBinding.mCharacters[i])
            {
                if (state.root)
                {
                    state = {};
                    transaction->bindings.erase(mBinding.mPlayers[i]);
                    removedPlayers.push_back(PlayerHullBase + i);
                    rebuildPlayers = true;
                }
                continue;
            }
            const bool cellChanged = state.root && state.root->cell() != player->transform().cell();
            const bool seamlessExterior = cellChanged
                && sameExteriorWorldspace(state.root->cell(), player->transform().cell());
            const bool epochChanged = state.root && state.epoch != player->authorityEpoch().value();
            const bool missingHull = !mBinding.mNavigatingActor->hasPlayer(PlayerHullBase + i);
            if (!state.root || epochChanged || (cellChanged && !seamlessExterior) || missingHull)
            {
                if (!state.root || epochChanged || (cellChanged && !seamlessExterior))
                    relocatedThisTick[i] = true;
                state = PlayerPhysicsState{};
                state.player = player->playerId().value(); state.epoch = player->authorityEpoch().value();
                state.root = player->transform();
                rebuildPlayers = true;
            }
            else if (seamlessExterior)
                state.root = player->transform();
        }
        // Factories and temporary candidates see the same staged player frame
        // domain. Neither this scope nor preparation installs live gameplay.
        struct Restore
        {
            InventoryService& owner;
            std::shared_ptr<InteriorActorScene> scene;
            std::vector<PlayerPhysicsState> frames;
            bool active = true;
            ~Restore() { if (!active) return; owner.mBinding.mNavigatingActor = std::move(scene); owner.mPlayerFrames.swap(frames); }
        } restore{*this, mBinding.mNavigatingActor, mPlayerFrames};
        mPlayerFrames = transaction->states;
        auto scene = mBinding.mNavigatingActor;
        bool fullSceneRebuilt = false;
        const auto buildPlayerBodies = [&](std::span<const PlayerPhysicsState> states,
            std::vector<DynamicActorBody>& outBodies, std::vector<std::span<const char>>& outImages) {
            outBodies.clear();
            outImages.clear();
            for (size_t i = 0; i < states.size(); ++i) if (states[i].root)
            {
                const auto& root = *states[i].root;
                const auto& pos = root.position();
                auto body = mBinding.mActors[i].mCharacterBody;
                if (!body) throw std::invalid_argument("Player physics requires committed character body");
                const auto cell = mBinding.mEngineCells.find(root.cell());
                if (cell == mBinding.mEngineCells.end()) throw std::invalid_argument("Player physics cell is unbound");
                outBodies.push_back({PlayerHullBase + i, mBinding.mActors[i].mBase,
                    {float(double(pos.x()) / 1024), float(double(pos.y()) / 1024), float(double(pos.z()) / 1024)},
                    float(-double(std::bit_cast<int32_t>(root.orientation().z().value()))
                        / 4294967296.0 * 6.283185307179586), cell->second, body});
                outImages.push_back(states[i].image);
            }
        };
        if (rebuildPlayers)
        {
            if (mBinding.mPrepareStagedPlayers && scene->loaded())
            {
                std::vector<DynamicActorBody> bodies;
                std::vector<std::span<const char>> images;
                buildPlayerBodies(transaction->states, bodies, images);
                transaction->stagedPlayers = mBinding.mPrepareStagedPlayers(
                    *scene, bodies, actorDoorFrames(), images, removedPlayers);
            }
            else
            {
                std::vector<DynamicActorBody> bodies;
                for (const auto& body : mBinding.mDynamicActors.bodies) bodies.push_back(body.collision);
                scene = mBinding.mCreateActorSet(bodies);
                scene->replaceWorld(collisionWorld());
                bindPhysicsPlayers(*scene, transaction->states, removedPlayers);
                auto actors = scene->prepareRestore(mBinding.mNavigatingActor->image(), actorDoorFrames(), removedPlayers);
                scene->install(*actors);
                mBinding.mNavigatingActor = scene;
                fullSceneRebuilt = true;
            }
        }
        std::optional<ActorSceneWorld> committedWorldForRestore;
        if (const auto* transfer = dynamic_cast<const WorldTransaction*>(areaDoorCommand(command.get())))
        {
            if (scene->loaded() && !fullSceneRebuilt)
            {
                committedWorldForRestore = collisionWorld();
                transaction->candidateWorld = collisionWorld(&transfer->prepared);
            }
            else
            {
                scene = prepareCollisionWorld(collisionWorld(&transfer->prepared), scene->image(),
                    actorDoorFrames(command.get()));
                mBinding.mNavigatingActor = scene;
                fullSceneRebuilt = true;
            }
        }
        std::vector<std::pair<uint64_t, const InteriorActorScene::Prepared*>> hulls;
        std::vector<std::pair<size_t, ActorSceneSnapshot>> controlledFrames;
        std::vector<std::pair<size_t, uint8_t>> playerDrawStates;
        const auto runPhysicsAndNativeTick = [&] {
        for (size_t i = 0; i < playersCount; ++i)
        {
            const auto* player = inputPlayers.findPlayer(mBinding.mPlayers[i]);
            auto& state = transaction->states[i];
            if (!state.root || !player) continue;
            const auto session = std::ranges::find_if(inputPlayers.activeSessions(),
                [&](const auto& value) { return value.playerId() == player->playerId(); });
            if (session == inputPlayers.activeSessions().end())
            {
                state.controls = {};
                state.heldAttackIntent = 0; state.heldWindupTicks = 0; state.heldWeaponSource = 0;
                state.heldChargeGroup.clear(); state.heldChargeDuration = 0.f;
                state.carryAttackIntent = 0; state.carryWindupTicks = 0; state.carryWeaponSource = 0;
                state.image = scene->forPlayer(PlayerHullBase + i).image();
                continue;
            }
            const auto binding = std::pair{session->sessionId().value(), session->sessionGeneration().value()};
            const auto boundIt = transaction->bindings.find(player->playerId());
            if (state.session != binding.first || state.generation != binding.second
                || boundIt == transaction->bindings.end() || boundIt->second != binding)
            {
                state.session = session->sessionId().value(); state.generation = session->sessionGeneration().value();
                state.controls = {}; state.inputTick = 0; state.sequence = 0;
                state.heldAttackIntent = 0; state.heldWindupTicks = 0; state.heldWeaponSource = 0;
                state.heldChargeGroup.clear(); state.heldChargeDuration = 0.f;
                state.carryAttackIntent = 0; state.carryWindupTicks = 0; state.carryWeaponSource = 0;
            }
            const uint8_t prevHeldIntent = state.heldAttackIntent;
            const uint16_t prevHeldTicks = state.heldWindupTicks;
            const uint64_t prevHeldSource = state.heldWeaponSource;
            state.carryAttackIntent = 0;
            state.carryWindupTicks = 0;
            state.carryWeaponSource = 0;
            bool jump = false;
            bool hasFreshControl = false;
            bool hadSessionControl = state.sequence != 0;
            std::optional<uint8_t> requestedDrawState;
            for (const auto& proposal : controls) if (proposal.sessionId() == session->sessionId())
            {
                if (proposal.sessionGeneration() != session->sessionGeneration()
                    || proposal.entityPrecondition().entityId() != player->entityId()
                    || proposal.entityPrecondition().expectedAuthorityEpoch() != player->authorityEpoch()) continue;
                const auto* input = std::get_if<PlayerLocomotionCommandProposal>(&proposal.payload());
                if (!input) throw std::invalid_argument("Player control shape invalid");
                const uint8_t prevDraw = state.controls.drawState;
                jump |= input->intent().controls().jump && !state.controls.jump;
                state.controls = input->intent().controls(); state.facing = input->intent().rootFacing();
                state.mode = input->intent().mode(); state.inputTick = tick.value();
                state.sequence = proposal.commandSequence().value();
                if ((hadSessionControl && state.controls.drawState != prevDraw)
                    || (!hadSessionControl && state.controls.drawState != 0))
                    requestedDrawState = state.controls.drawState;
                hadSessionControl = true;
                transaction->bindings[player->playerId()] = binding;
                hasFreshControl = true;
            }
            if (requestedDrawState)
                playerDrawStates.emplace_back(i, *requestedDrawState);
            const auto activeBound = transaction->bindings.find(player->playerId());
            if (activeBound == transaction->bindings.end() || activeBound->second != binding)
            { state.image = scene->forPlayer(PlayerHullBase + i).image(); continue; }
            if (relocatedThisTick[i] && !hasFreshControl)
            {
                // Preserve exact teleport/spawn arrival pose on the transition
                // tick instead of applying stale controls or gravity substeps.
                auto& body = scene->forPlayer(PlayerHullBase + i);
                auto step = body.prepareRetained(actorDoorFrames(command.get()));
                auto after = step->snapshot();
                after.mFatigueCost = 0.f;
                controlledFrames.emplace_back(i, after);
                state.image.assign(step->image().begin(), step->image().end());
                transaction->motions.push_back({player->playerId(), *state.root, LinearVelocity3(0, 0, 0), LocomotionMode::Walk,
                    {after.mInertia, after.mLastStuckPosition, after.mFallHeight, after.mBreath,
                        after.mStuckFrames, after.mGrounded, after.mSlope, after.mWalkingOnWater, state.sequence, false, false}});
                hulls.emplace_back(PlayerHullBase + i, step.get());
                transaction->steps[i] = std::move(step);
                continue;
            }
            if (mCombat->actors[i][8][2] <= 0)
            {
                state.controls = {};
                state.heldAttackIntent = 0; state.heldWindupTicks = 0; state.heldWeaponSource = 0;
                state.heldChargeGroup.clear(); state.heldChargeDuration = 0.f;
                state.image = scene->forPlayer(PlayerHullBase + i).image();
                continue;
            }
            if (tick.value() < state.inputTick) throw std::invalid_argument("Player input clock reversed");
            if (!state.sequence || tick.value() - state.inputTick >= PlayerControlExpiryTicks)
            {
                state.controls.right = state.controls.forward = state.controls.vertical = 0;
                state.controls.jump = false; state.controls.attackIntent = 0; jump = false;
            }
            // Track genuine server-observed windup / pickprobe ticks while held.
            {
                const bool busyCombat = hasParalysis(mTimedEffects, i) || mCombat->knockedDown[i]
                    || mCombat->hitRecoveryTicks[i] != 0
                    || (mCombat->swings[i] && mCombat->swings[i]->pending())
                    || mCombat->playerCasts[i].has_value();
                const auto equipValues = combatEquipmentValues(i, command.get());
                const auto rightSlot = equipValues.mSlots[MWWorld::InventoryStore::Slot_CarriedRight];
                const uint64_t currentSource = rightSlot.isSet() ? wireId(rightSlot).value() : 0;
                const ESM::ObjectState* rightItem = nullptr;
                if (rightSlot.isSet())
                {
                    const auto foundItem = std::ranges::find(equipValues.mObjects, rightSlot,
                        [](const auto& object) { return object.mRef.mRefNum; });
                    if (foundItem != equipValues.mObjects.end()) rightItem = &*foundItem;
                }
                const uint64_t effectiveDraw = requestedDrawState
                    ? uint64_t(*requestedDrawState) : mCombat->players[i].drawState;
                const uint8_t intent = state.controls.attackIntent;
                if (busyCombat)
                {
                    state.heldAttackIntent = 0; state.heldWindupTicks = 0; state.heldWeaponSource = 0;
                    state.heldChargeGroup.clear(); state.heldChargeDuration = 0.f;
                }
                else if (intent == 0)
                {
                    if (prevHeldIntent >= 1 && prevHeldIntent <= 4 && prevHeldTicks > 0
                        && prevHeldSource == currentSource)
                    {
                        state.carryAttackIntent = prevHeldIntent;
                        state.carryWindupTicks = prevHeldTicks;
                        state.carryWeaponSource = prevHeldSource;
                    }
                    state.heldAttackIntent = 0; state.heldWindupTicks = 0; state.heldWeaponSource = 0;
                    state.heldChargeGroup.clear(); state.heldChargeDuration = 0.f;
                }
                else if (intent >= 1 && intent <= 4
                    && (effectiveDraw == uint64_t(MWMechanics::DrawState::Weapon) || state.controls.drawState == 1)
                    && !mBinding.mPlayerMelee.empty() && mBinding.mPlayerMelee[i])
                {
                    const int recType = rightItem ? mRuntime.mStore.find(rightItem->mRef.mRefID) : 0;
                    const ESM::Weapon* weap = recType == ESM::Weapon::sRecordId
                        ? mRuntime.mStore.get<ESM::Weapon>().search(rightItem->mRef.mRefID) : nullptr;
                    const bool isRanged = rangedWeapon(weap, true);
                    const bool validSlot = (!rightItem && intent <= 3)
                        || (weap && ((intent == 4) == isRanged));
                    if (validSlot)
                    {
                        const std::array<std::string_view, 3> dirs{"chop", "slash", "thrust"};
                        try
                        {
                            const auto clip = mBinding.mPlayerMelee[i](weap, intent == 4 ? "shoot" : dirs[intent - 1]);
                            if (prevHeldIntent == intent && prevHeldSource == currentSource)
                                state.heldWindupTicks = uint16_t(std::min<uint32_t>(prevHeldTicks + 1u, 600u));
                            else
                            {
                                state.heldAttackIntent = intent;
                                state.heldWindupTicks = 1;
                                state.heldWeaponSource = currentSource;
                            }
                            state.heldChargeGroup = clip.group();
                            state.heldChargeDuration = clip.windUpDuration();
                            state.carryAttackIntent = state.heldAttackIntent;
                            state.carryWindupTicks = state.heldWindupTicks;
                            state.carryWeaponSource = state.heldWeaponSource;
                        }
                        catch (...)
                        {
                            state.heldAttackIntent = 0; state.heldWindupTicks = 0; state.heldWeaponSource = 0;
                            state.heldChargeGroup.clear(); state.heldChargeDuration = 0.f;
                        }
                    }
                    else
                    {
                        state.heldAttackIntent = 0; state.heldWindupTicks = 0; state.heldWeaponSource = 0;
                        state.heldChargeGroup.clear(); state.heldChargeDuration = 0.f;
                    }
                }
                else if (intent == 5
                    && (effectiveDraw == uint64_t(MWMechanics::DrawState::Weapon) || state.controls.drawState == 1)
                    && rightItem)
                {
                    const int recType = mRuntime.mStore.find(rightItem->mRef.mRefID);
                    if (recType == ESM::Lockpick::sRecordId || recType == ESM::Probe::sRecordId)
                    {
                        if (prevHeldIntent == 5 && prevHeldSource == currentSource)
                            state.heldWindupTicks = uint16_t(std::min<uint32_t>(prevHeldTicks + 1u, 600u));
                        else
                        {
                            state.heldAttackIntent = 5;
                            state.heldWindupTicks = 1;
                            state.heldWeaponSource = currentSource;
                        }
                        state.heldChargeGroup = "pickprobe";
                        state.heldChargeDuration = 0.6f;
                    }
                    else
                    {
                        state.heldAttackIntent = 0; state.heldWindupTicks = 0; state.heldWeaponSource = 0;
                        state.heldChargeGroup.clear(); state.heldChargeDuration = 0.f;
                    }
                }
                else
                {
                    state.heldAttackIntent = 0; state.heldWindupTicks = 0; state.heldWeaponSource = 0;
                    state.heldChargeGroup.clear(); state.heldChargeDuration = 0.f;
                }
            }
            const auto stats = loadCombatStats(mRuntime.mStore, mCombat->actors[i], mTimedEffects, i, CombatPlayerCount{playersCount});
            const auto magnitude = [&](ESM::RefId id) {
                if (id == ESM::MagicEffect::Levitate && !mCombat->levitationEnabled) return 0.f;
                const auto index = uint64_t(ESM::MagicEffect::refIdToIndex(id));
                float result = 0.f;
                for (const auto& effect : mTimedEffects)
                    if (effect.actor == i && effect.effectIndex == index) result += effect.magnitude;
                return result;
            };
            const auto setting = [&](const char* id) { return mRuntime.mStore.get<ESM::GameSetting>().find(id)->mValue.getFloat(); };
            const float strength = stats.getAttribute(ESM::Attribute::Strength).getModified();
            const float speed = stats.getAttribute(ESM::Attribute::Speed).getModified();
            const float athletics = stats.getSkill(ESM::Skill::Athletics).getModified();
            const float acrobatics = stats.getSkill(ESM::Skill::Acrobatics).getModified();
            const auto* equipmentCommand = areaDoorCommand(command.get());
            const auto inventoryWeight = [&] {
                if (const auto* transfer = dynamic_cast<const Transaction*>(equipmentCommand))
                    return mRuntime.preparedWeight(transfer->prepared.mTransfer, i);
                if (const auto* equipment = dynamic_cast<const EquipmentTransaction*>(equipmentCommand))
                    return mRuntime.preparedWeight(equipment->prepared, i);
                if (const auto* ground = dynamic_cast<const WorldTransaction*>(equipmentCommand))
                    return mRuntime.preparedWeight(ground->prepared, i);
                return mRuntime.storage(i).getWeight();
            };
            const float weight = std::max(0.f, inventoryWeight()
                - magnitude(ESM::MagicEffect::Feather) + magnitude(ESM::MagicEffect::Burden));
            const float encumbrance = MWClass::normalizedEncumbrance(weight, strength * setting("fEncumbranceStrMult"));
            const bool inert = encumbrance > 1.f || hasParalysis(mTimedEffects, i)
                || mCombat->knockedDown[i] || mCombat->hitRecoveryTicks[i] != 0;
            const bool running = state.mode == LocomotionMode::Run;
            const auto profile = MWClass::npcMovementProfile(speed, athletics, acrobatics, encumbrance,
                stats.getFatigueTerm(mRuntime.mStore), magnitude(ESM::MagicEffect::SwiftSwim),
                magnitude(ESM::MagicEffect::Levitate), magnitude(ESM::MagicEffect::Jump), running,
                state.mode == LocomotionMode::Sneak, mCombat->players[i].werewolf && running
                    && mCombat->players[i].drawState == uint64_t(MWMechanics::DrawState::Nothing), inert, setting,
                Constants::GravityConst * Constants::UnitsPerMeter);
            ActorMovement movement{.enabled = true, .walkSpeed = profile.walk, .swimSpeed = profile.swim,
                .flySpeed = profile.fly, .jumpSpeed = profile.jump,
                .slowFall = MWClass::npcSlowFall(magnitude(ESM::MagicEffect::SlowFall)),
                .levitating = magnitude(ESM::MagicEffect::Levitate) > 0,
                .waterWalking = magnitude(ESM::MagicEffect::WaterWalking) > 0,
                .waterBreathing = magnitude(ESM::MagicEffect::WaterBreathing) > 0,
                // A retained short-press pulse fires once; a held up/jump axis
                // preserves stock held-button jumping.
                .unconscious = mCombat->knockedDown[i],
                .jumpRequested = (jump || (state.controls.jump && state.controls.vertical > 0)) && !inert,
                .sneaking = state.mode == LocomotionMode::Sneak,
                .airControl = profile.airControl, .xyScale = scene->playerMovementScale(PlayerHullBase + i)};
            const auto radians = [](Turn32 turn) { return float(-double(std::bit_cast<int32_t>(turn.value()))
                / 4294967296.0 * 6.283185307179586); };
            auto& body = scene->forPlayer(PlayerHullBase + i);
            const auto previous = body.snapshot();
            std::unique_ptr<InteriorActorScene::Prepared> step;
            if (dialogue)
            {
                if (command)
                    throw std::invalid_argument("Dialogue command composition");
                command = std::move(dialogue);
            }
            std::vector<uint64_t> hidden;
            const auto scope = physicalScope(player->playerId());
            const auto* stories = personalState();
            const auto* pose = stories ? PersonalScripts::relocation(*stories, player->playerId().value()) : nullptr;
            uint64_t encounterRef = scene->snapshot().mActor;
            if (stories)
                if (const auto activeStory = std::ranges::find_if(*stories, [&](const auto& s) {
                        return s.last.character == player->playerId().value() && s.encounterLife && !s.encounterReturned;
                    }); activeStory != stories->end() && activeStory->last.sourceReference)
                    encounterRef = activeStory->last.sourceReference;
            if (scope != 1 && !pose) hidden.push_back(encounterRef);
            for (size_t peer = 0; peer < playersCount; ++peer)
                if (peer != i && scene->hasPlayer(PlayerHullBase + peer)
                    && physicalScope(mBinding.mPlayers[peer]) != scope) hidden.push_back(PlayerHullBase + peer);
            scene->withPlayerHulls(hulls, [&] {
                scene->withHiddenActors(hidden, [&] {
                    const auto prepare = [&] { step = body.prepareControlled(movement,
                        {float(state.controls.right) / 1024, float(state.controls.forward) / 1024, float(state.controls.vertical) / 1024},
                        radians(state.controls.pitch), radians(state.facing), actorDoorFrames(command.get())); };
                    if (pose) scene->withActorPose(encounterRef, pose->position, pose->yaw, prepare);
                    else prepare();
                });
            });
            auto after = step->snapshot();
            const auto quanta = [](float value) { return int64_t(std::llround(double(value) * 1024)); };
            Position3 position(quanta(after.mPosition[0]), quanta(after.mPosition[1]), quanta(after.mPosition[2]));
            auto cell = movementCell(state.root->cell(), position);
            bool boundaryBlocked = false;
            if (!cell)
            {
                if (!worldDomain(state.root->cell()))
                    throw std::invalid_argument("Player moved outside bound exploration domain");
                boundaryBlocked = true;
                auto heldMovement = movement;
                heldMovement.jumpRequested = false;
                scene->withPlayerHulls(hulls, [&] {
                    scene->withHiddenActors(hidden, [&] {
                        const auto prepare = [&] { step = body.prepareControlled(heldMovement,
                            {0.f, 0.f, 0.f}, radians(state.controls.pitch), radians(state.facing),
                            actorDoorFrames(command.get())); };
                        if (pose) scene->withActorPose(encounterRef, pose->position, pose->yaw, prepare);
                        else prepare();
                    });
                });
                after = step->snapshot();
                position = Position3(quanta(after.mPosition[0]), quanta(after.mPosition[1]), quanta(after.mPosition[2]));
                cell = movementCell(state.root->cell(), position);
                if (!cell)
                {
                    step = body.prepareRetained(actorDoorFrames(command.get()));
                    after = step->snapshot();
                    position = Position3(quanta(after.mPosition[0]), quanta(after.mPosition[1]), quanta(after.mPosition[2]));
                    cell = state.root->cell();
                }
            }
            const bool swimming = body.isSwimming(PlayerHullBase + i);
            const float vertical = swimming || movement.levitating ? float(state.controls.vertical) : 0.f;
            const float speedFactor = std::min(1.f, std::sqrt(float(state.controls.right) * state.controls.right
                + float(state.controls.forward) * state.controls.forward + vertical * vertical) / 1024.f);
            after.mFatigueCost = (inert || boundaryBlocked) ? 0.f : MWClass::movementFatigueCost(encumbrance,
                state.mode == LocomotionMode::Sneak, swimming, running,
                speedFactor, seconds, setting);
            if (!boundaryBlocked && movement.jumpRequested && previous.mGrounded && !movement.levitating
                && !swimming && movement.jumpSpeed > 0.f)
                after.mFatigueCost += MWClass::jumpFatigueCost(encumbrance, setting);
            controlledFrames.emplace_back(i, after);
            state.root = Transform(*cell, position, Orientation3(state.controls.pitch, Turn32::fromValue(0), state.facing));
            if (*cell != player->transform().cell() && !sameExteriorWorldspace(*cell, player->transform().cell()))
                ++state.epoch;
            state.image.assign(step->image().begin(), step->image().end());
            const LinearVelocity3 velocity(quanta(after.mPosition[0] - previous.mPosition[0]),
                quanta(after.mPosition[1] - previous.mPosition[1]), quanta(after.mPosition[2] - previous.mPosition[2]));
            const auto physicalMode = !after.mGrounded && !movement.levitating && !swimming
                ? LocomotionMode::Jump : state.mode;
            transaction->motions.push_back({player->playerId(), *state.root, velocity, physicalMode,
                {after.mInertia, after.mLastStuckPosition, after.mFallHeight, after.mBreath,
                    after.mStuckFrames, after.mGrounded, after.mSlope, after.mWalkingOnWater, state.sequence, state.controls.jump,
                    inert || boundaryBlocked}});
            auto found = std::ranges::find(players, player->playerId(), &CanonicalPlayerEntityState::playerId);
            *found = CanonicalPlayerEntityState(player->playerId(), player->entityId(), player->appearanceId(),
                *state.root, velocity, player->entityRevision(), player->authorityEpoch(), tick, physicalMode);
            hulls.emplace_back(PlayerHullBase + i, step.get());
            transaction->steps[i] = std::move(step);
        }
        mPlayerFrames = transaction->states;
        const auto staged = createCanonicalServerState(players, inputPlayers.activeSessions());
        if (!std::holds_alternative<CanonicalServerState>(staged)) throw std::invalid_argument("Player motion state invalid");
        if (dialogue)
        {
            if (command)
                throw std::invalid_argument("Dialogue command composition");
            command = std::move(dialogue);
        }
        std::vector<uint64_t> hiddenShared;
        for (size_t i = 0; i < playersCount; ++i)
            if (scene->hasPlayer(PlayerHullBase + i) && physicalScope(mBinding.mPlayers[i]) != 1
                && !hasTownDeparture(mBinding.mPlayers[i]))
                hiddenShared.push_back(PlayerHullBase + i);
        scene->withPlayerHulls(hulls, [&] {
            scene->withHiddenActors(hiddenShared, [&] {
                transaction->native = prepareNativeTick(std::get<CanonicalServerState>(staged), tick, seconds,
                    std::move(command), {}, world, {}, {}, {}, {}, waitRest, controlledFrames, playerDrawStates);
            });
        });
        mPreparingPersonalState = scopeRestore.previous;
        };
        const auto runWithWorld = [&] {
            if (transaction->candidateWorld && committedWorldForRestore)
            {
                struct RestoreWorld
                {
                    InteriorActorScene& target;
                    const ActorSceneWorld& prior;
                    ~RestoreWorld() { try { target.replaceWorld(prior); } catch (...) {} }
                } restoreWorld{*scene, *committedWorldForRestore};
                scene->replaceWorld(*transaction->candidateWorld);
                runPhysicsAndNativeTick();
            }
            else
                runPhysicsAndNativeTick();
        };
        if (transaction->stagedPlayers)
            scene->withStagedPlayers(*transaction->stagedPlayers, runWithWorld);
        else
            runWithWorld();
        auto* native = dynamic_cast<ActorTransaction*>(transaction->native.get());
        if (!native) throw std::invalid_argument("Player physics tick requires actor transaction");
        if (native->combat)
        {
            for (size_t i = 0; i < playersCount; ++i)
            {
                auto& st = transaction->states[i];
                st.carryAttackIntent = 0; st.carryWindupTicks = 0; st.carryWeaponSource = 0;
                if (native->combat->actors[i][8][2] <= 0 || native->combat->knockedDown[i]
                    || native->combat->hitRecoveryTicks[i] || hasParalysis(native->timedEffects, i)
                    || (native->combat->swings[i] && native->combat->swings[i]->pending())
                    || native->combat->playerCasts[i])
                {
                    st.heldAttackIntent = 0; st.heldWindupTicks = 0; st.heldWeaponSource = 0;
                    st.heldChargeGroup.clear(); st.heldChargeDuration = 0.f;
                }
            }
            for (auto& motion : transaction->motions)
            {
                const size_t index = actor(motion.player);
                motion.physics.blocked |= native->combat->actors[index][8][2] <= 0
                    || native->combat->knockedDown[index] || native->combat->hitRecoveryTicks[index]
                    || hasParalysis(native->timedEffects, index);
            }
        }
        if (!native->memberScene && fullSceneRebuilt) native->memberScene = scene;
        transaction->scene = native->memberScene ? native->memberScene : scene;
        if (native->memberScene && transaction->stagedPlayers)
        {
            // Dynamic actor membership built a replacement scene; player hulls
            // were already bound inside native->memberScene.
            transaction->stagedPlayers.reset();
            transaction->candidateWorld.reset();
        }
        // Resource swaps restore the candidate player images before durability.
        if (transaction->scene != scene)
            for (size_t i = 0; i < playersCount; ++i) if (transaction->steps[i])
                transaction->steps[i] = transaction->scene->forPlayer(PlayerHullBase + i)
                    .prepareRestore(transaction->states[i].image, actorDoorFrames());
        for (const auto& relocation : native->relocations)
        {
            const size_t index = actor(relocation.first);
            auto& state = transaction->states[index];
            state = {};
            state.player = relocation.first.value();
            state.epoch = inputPlayers.findPlayer(relocation.first)->authorityEpoch().value() + 1;
            state.root = relocation.second;
            transaction->bindings.erase(relocation.first);
            transaction->steps[index].reset();
            std::erase_if(transaction->motions, [&](const auto& motion) { return motion.player == relocation.first; });
        }
        if (!native->relocations.empty())
        {
            std::vector<CellId> missingCells;
            std::vector<CellId> relocationCells;
            for (const auto& relocation : native->relocations)
            {
                const CellId destCell = relocation.second.cell();
                relocationCells.push_back(destCell);
                if (!worldDomain(destCell))
                    missingCells.push_back(destCell);
            }
            bool needsGeometry = false;
            if (mBinding.mGeometryActivity && missingCells.empty())
            {
                for (const auto& destCell : relocationCells)
                {
                    if (!worldDomain(destCell)) continue;
                    const size_t idx = worldIndex(destCell);
                    if (idx >= mActiveGeometry.size() || !mActiveGeometry[idx])
                    { needsGeometry = true; break; }
                }
            }
            if (!missingCells.empty() || needsGeometry)
            {
                // Unwind temporary staged state before admitting destination cells / loading
                // destination collision geometry so prepareStagedPlayers finds live hulls.
                std::unique_ptr<PreparedNativeInventory> reCommand = native->retryCommand
                    ? std::move(native->retryCommand)
                    : dialogue
                        ? std::unique_ptr<PreparedNativeInventory>(std::move(dialogue))
                        : std::move(native->command);
                mBinding.mNavigatingActor = std::move(restore.scene);
                mPlayerFrames.swap(restore.frames);
                restore.active = false;
                transaction.reset();
                mPreparingPersonalState = scopeRestore.previous;
                for (const auto& cell : missingCells)
                    admitCellNeighborhood(cell);
                if (auto* retryDialogue = dynamic_cast<DialogueTransaction*>(reCommand.get()))
                    retryDialogue->beforeGeneration = mActorImageGeneration;
                if (mBinding.mGeometryActivity)
                {
                    std::vector<bool> geometry = mActiveGeometry;
                    if (geometry.size() < mBinding.mAreas.size())
                        geometry.resize(mBinding.mAreas.size(), false);
                    for (const auto& destCell : relocationCells)
                    {
                        if (!worldDomain(destCell)) continue;
                        geometry[worldIndex(destCell)] = true;
                        if (destCell.asExterior())
                            for (size_t i = 0; i < mBinding.mAreas.size(); ++i)
                                if (sharesCellNeighborhood(destCell, mBinding.mAreas[i].mCell))
                                    geometry[i] = true;
                    }
                    if (geometry != mActiveGeometry || !mBinding.mNavigatingActor->loaded())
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
                        mActiveGeometry = std::move(geometry);
                    }
                }
                return prepareNativeTick(inputPlayers, tick, seconds, std::move(reCommand), world, waitRest, controls);
            }
            std::vector<uint64_t> removed;
            for (const auto& relocation : native->relocations) removed.push_back(PlayerHullBase + actor(relocation.first));
            if (!native->memberScene && mBinding.mPrepareStagedPlayers && transaction->scene->loaded())
            {
                // Relocate player hulls in-place via StagedPlayers without
                // rebuilding all regional collision worlds and navmeshes.
                std::vector<DynamicActorBody> bodies;
                std::vector<std::span<const char>> images;
                buildPlayerBodies(transaction->states, bodies, images);
                transaction->stagedPlayers = mBinding.mPrepareStagedPlayers(
                    *transaction->scene, bodies, actorDoorFrames(native->command.get()), images, removed);
                transaction->scene->withStagedPlayers(*transaction->stagedPlayers, [&] {
                    for (size_t i = 0; i < playersCount; ++i) if (transaction->states[i].root)
                    {
                        auto& player = transaction->scene->forPlayer(PlayerHullBase + i);
                        transaction->states[i].image = player.image();
                        transaction->steps[i] = player.prepareRestore(transaction->states[i].image, actorDoorFrames());
                    }
                });
            }
            else
            {
                // Teleports and death/respawn relocate physical hulls in the same
                // durable transaction as their canonical epoch and life changes.
                const auto priorScene = transaction->scene;
                const auto& binding = native->membership ? *native->membership : mBinding;
                std::vector<DynamicActorBody> bodies;
                for (const auto& body : binding.mDynamicActors.bodies) bodies.push_back(body.collision);
                auto fresh = binding.mCreateActorSet(bodies);
                const auto* transfer = dynamic_cast<const WorldTransaction*>(areaDoorCommand(native->command.get()));
                fresh->replaceWorld(collisionWorld(transfer ? &transfer->prepared : nullptr));
                bindPhysicsPlayers(*fresh, transaction->states, removed);
                const auto image = native->actor && priorScene->canInstall(*native->actor)
                    ? EquipmentBytes(native->actor->image().begin(), native->actor->image().end()) : priorScene->image();
                native->actor = fresh->prepareRestore(image, actorDoorFrames(native->command.get()), removed);
                fresh->prepareSceneryDoors(*native->actor, actorDoorFrames(native->command.get()));
                for (size_t i = 0; i < playersCount; ++i) if (transaction->states[i].root)
                {
                    auto& player = fresh->forPlayer(PlayerHullBase + i);
                    transaction->states[i].image = player.image();
                    transaction->steps[i] = player.prepareRestore(transaction->states[i].image, actorDoorFrames());
                }
                native->memberScene = fresh;
                transaction->scene = std::move(fresh);
                transaction->stagedPlayers.reset();
                transaction->candidateWorld.reset();
            }
        }
        if (mBinding.mPersonalScripts)
        {
            const auto* current = personalState(transaction.get());
            auto stories = *current;
            bool changed = false;
            for (size_t s = 0; s < stories.size(); ++s)
            {
                if (!stories[s].party.partyId || stories[s].party.suspended) continue;
                const uint64_t memberChar = stories[s].last.character;
                const bool online = std::ranges::any_of(inputPlayers.activeSessions(),
                    [&](const auto& session) { return session.playerId().value() == memberChar; });
                if (!online)
                {
                    auto disconnected = mBinding.mPersonalScripts->preparePartyDisconnect(
                        stories, stories[s].last.story, memberChar);
                    if (disconnected.result.outcome == SharedWorldScript::Outcome::Committed
                        && disconnected.result.executed)
                    {
                        stories = std::move(disconnected.state);
                        changed = true;
                    }
                }
            }
            auto& room = *transaction->scene;
            const auto scopedDialogueFaceYawFor = [&](uint64_t ownerScope, uint64_t npcRef, uint64_t npcLife,
                const std::array<float, 3>& npcPos, float npcYaw) -> std::optional<float> {
                const CanonicalPlayerEntityState* chosen = nullptr;
                uint64_t bestTick = 0;
                uint64_t bestPlayer = 0;
                for (const auto& [playerVal, entry] : native->activeDialogues)
                {
                    if (entry.speaker != npcRef || (npcLife && entry.life != npcLife))
                        continue;
                    if (PersonalScripts::physicalScope(stories, playerVal) != ownerScope)
                        continue;
                    const auto pid = PlayerId::fromValue(playerVal);
                    if (!pid) continue;
                    const size_t pIdx = actor(*pid);
                    if (!transaction->states[pIdx].root) continue;
                    const auto* peer = inputPlayers.findPlayer(*pid);
                    if (!peer) continue;
                    if (!chosen || entry.lastTick > bestTick
                        || (entry.lastTick == bestTick && playerVal < bestPlayer))
                    {
                        chosen = peer;
                        bestTick = entry.lastTick;
                        bestPlayer = playerVal;
                    }
                }
                if (!chosen) return std::nullopt;
                const auto pos = transaction->states[actor(chosen->playerId())].root->position();
                const float dx = float(double(pos.x()) / 1024.0) - npcPos[0];
                const float dy = float(double(pos.y()) / 1024.0) - npcPos[1];
                if (dx * dx + dy * dy <= 1e-4f)
                    return npcYaw;
                return std::atan2(dx, dy);
            };
            std::vector<std::pair<uint64_t, const InteriorActorScene::Prepared*>> activityHulls;
            for (size_t i = 0; i < playersCount; ++i)
                if (transaction->steps[i]) activityHulls.emplace_back(PlayerHullBase + i, transaction->steps[i].get());
            for (size_t s = 0; s < stories.size(); ++s)
            {
                auto& story = stories[s];
                const auto owner = PlayerId::fromValue(story.last.character).value();
                const size_t index = actor(owner);
                const auto* player = inputPlayers.findPlayer(owner);
                const bool ownerReady = player && transaction->states[index].root && room.hasPlayer(PlayerHullBase + index)
                    && std::ranges::any_of(inputPlayers.activeSessions(), [&](const auto& session) { return session.playerId() == owner; })
                    && native->combat && native->combat->actors[index][8][2] > 0;
                const auto stepForeignActivities = [&]() {
                    if (!ownerReady) return;
                    const auto& settings = mRuntime.mStore.get<ESM::GameSetting>();
                    const float sneakMult = settings.find("fSneakSpeedMultiplier")->mValue.getFloat();
                    const auto p = transaction->states[index].root->position();
                    const osg::Vec3f follower(float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024));
                    std::vector<uint64_t> hidden;
                    const uint64_t ownerScope = PersonalScripts::physicalScope(stories, owner.value());
                    for (size_t peer = 0; peer < playersCount; ++peer)
                        if (peer != index && room.hasPlayer(PlayerHullBase + peer)
                            && PersonalScripts::physicalScope(stories, mBinding.mPlayers[peer].value()) != ownerScope)
                            hidden.push_back(PlayerHullBase + peer);
                    for (auto& foreign : story.foreignStates)
                    {
                        if (foreign.isContainer || foreign.disabled || !foreign.activity || !foreign.relocation
                            || foreign.activity->completed || foreign.activity->tick >= tick.value()
                            || foreign.activity->actorImage.empty())
                            continue;
                        const auto fContIt = std::ranges::find(mBinding.mContainers, foreign.reference,
                            [](const auto& c) { return c.mId.value(); });
                        if (fContIt == mBinding.mContainers.end()) continue;
                        auto& fRoom = room.forActor(foreign.reference);
                        if ((transaction->states[index].root->cell() != fContIt->mCell
                                && !sharesGameplayArea(transaction->states[index].root->cell(), fContIt->mCell)
                                && !fRoom.sharesCollisionWorld(room.forPlayer(PlayerHullBase + index)))
                            || !fRoom.contains(foreign.relocation->position))
                            continue;
                        auto& activity = *foreign.activity;
                        const auto& pose = *foreign.relocation;
                        const osg::Vec3f leader(pose.position[0], pose.position[1], pose.position[2]);
                        const auto extents = fRoom.selectedActorHalfExtents();
                        const float maxExtent = std::max({extents[0], extents[1], extents[2]});
                        const int pkgType = activity.effectivePackageType();
                        std::array<float, 3> navTarget = activity.destination;
                        bool moving = false;
                        if (pkgType == 0) { moving = true; navTarget = pose.position; }
                        else if (pkgType == 1) moving = true;
                        else if (pkgType == 2) moving = MWMechanics::AiEscort::followerInRange(leader, follower, activity.followDistance);
                        else if (pkgType == 3)
                        {
                            constexpr float followDist = 186.f;
                            moving = (follower - leader).length2() > followDist * followDist;
                            const std::array<float, 3> followerPos{follower.x(), follower.y(), follower.z()};
                            navTarget = fRoom.contains(followerPos) ? followerPos : pose.position;
                        }
                        const auto dialogueYaw = scopedDialogueFaceYawFor(
                            ownerScope, foreign.reference, 0, pose.position, pose.yaw);
                        const float effectiveSpeed = moving
                            ? (foreign.forceSneak ? activity.walkSpeed * sneakMult : activity.walkSpeed)
                            : 0.f;
                        std::unique_ptr<InteriorActorScene::Prepared> step;
                        room.withPlayerHulls(activityHulls, [&] { room.withHiddenActors(hidden, [&] {
                            step = fRoom.prepareScopedNavigation(activity.actorImage,
                                ActorMovement{.enabled = true,
                                    .timeScale = world ? float(world->time().timeScaleUnits) / WorldTimeScaleUnitsPerOne : 30.f,
                                    .wander = activity.wander, .resetRoutine = activity.steps == 0,
                                    .walkSpeed = dialogueYaw ? activity.walkSpeed : effectiveSpeed,
                                    .faceYaw = dialogueYaw}, navTarget);
                        }); });
                        const auto frame = step->snapshot();
                        const osg::Vec3f destination(activity.destination[0], activity.destination[1], activity.destination[2]);
                        if (!dialogueYaw)
                        {
                            if (pkgType == 0)
                                activity.completed = step->routineCompleted();
                            else if (pkgType == 2)
                            {
                                activity.completed = moving && (step->pathCompleted()
                                    || (osg::Vec3f(frame.mPosition[0], frame.mPosition[1], frame.mPosition[2]) - destination).length2() <= maxExtent * maxExtent);
                                activity.followDistance = MWMechanics::AiEscort::followDistance(maxExtent, moving);
                            }
                            else if (pkgType == 3)
                            {
                                constexpr float followDist = 186.f;
                                activity.completed = (osg::Vec3f(frame.mPosition[0], frame.mPosition[1], frame.mPosition[2]) - destination).length2() <= followDist * followDist;
                            }
                            else activity.completed = MWMechanics::AiTravel::destinationReached(
                                {frame.mPosition[0], frame.mPosition[1], frame.mPosition[2]}, destination, extents[2], effectiveSpeed,
                                1.f / 30, step->pathCompleted(), activity.destinationTimer);
                        }
                        foreign.relocation->position = frame.mPosition;
                        foreign.relocation->yaw = frame.mYaw;
                        foreign.relocation->validate(true);
                        activity.actorImage.assign(step->image().begin(), step->image().end());
                        activity.tick = tick.value(); ++activity.steps; changed = true;
                    }
                };
                stepForeignActivities();
                if (!story.activity || story.encounterReturned || story.activity->completed || story.activity->tick >= tick.value()) continue;
                if (story.party.partyId)
                {
                    if (story.party.suspended || story.party.helper || !story.party.controller) continue;
                    if (story.party.sharedScope > 1 && story.party.controller != story.last.character) continue;
                }
                const auto& defs = mBinding.mPersonalScripts->definitions();
                const uint64_t sourceRef = (s < defs.size() && defs[s].encounter)
                    ? defs[s].encounter->reference : story.last.sourceReference;
                const auto containerIt = std::ranges::find(mBinding.mContainers, sourceRef,
                    [](const auto& c) { return c.mId.value(); });
                if (!ownerReady || containerIt == mBinding.mContainers.end())
                    continue; // Offline/absent owners suspend; never catch up or reset.
                auto& actorRoom = room.forActor(sourceRef);
                if ((transaction->states[index].root->cell() != containerIt->mCell
                        && !sharesGameplayArea(transaction->states[index].root->cell(), containerIt->mCell)
                        && !actorRoom.sharesCollisionWorld(room.forPlayer(PlayerHullBase + index)))
                    || !actorRoom.contains(story.relocation->position))
                    continue;
                auto& activity = *story.activity;
                const auto& pose = *story.relocation;
                const auto p = transaction->states[index].root->position();
                const osg::Vec3f follower(float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024));
                const osg::Vec3f leader(pose.position[0], pose.position[1], pose.position[2]);
                const auto extents = actorRoom.selectedActorHalfExtents();
                const float maxExtent = std::max({extents[0], extents[1], extents[2]});
                const int pkgType = activity.effectivePackageType();
                std::array<float, 3> navTarget = activity.destination;
                bool moving = false;
                if (pkgType == 0)
                {
                    moving = true;
                    navTarget = pose.position;
                }
                else if (pkgType == 1)
                    moving = true;
                else if (pkgType == 2)
                    moving = MWMechanics::AiEscort::followerInRange(leader, follower, activity.followDistance);
                else if (pkgType == 3)
                {
                    constexpr float followDist = 186.f;
                    moving = (follower - leader).length2() > followDist * followDist;
                    const std::array<float, 3> followerPos{follower.x(), follower.y(), follower.z()};
                    navTarget = actorRoom.contains(followerPos) ? followerPos : pose.position;
                }
                std::vector<uint64_t> hidden;
                const uint64_t ownerScope = PersonalScripts::physicalScope(stories, owner.value());
                for (size_t peer = 0; peer < playersCount; ++peer)
                    if (peer != index && room.hasPlayer(PlayerHullBase + peer)
                        && (!true
                            || PersonalScripts::physicalScope(stories, mBinding.mPlayers[peer].value()) != ownerScope))
                        hidden.push_back(PlayerHullBase + peer);
                const auto dialogueYaw = scopedDialogueFaceYawFor(
                    ownerScope, sourceRef, story.encounterLife, pose.position, pose.yaw);
                std::unique_ptr<InteriorActorScene::Prepared> step;
                room.withPlayerHulls(activityHulls, [&] { room.withHiddenActors(hidden, [&] {
                    step = actorRoom.prepareScopedNavigation(activity.actorImage,
                        ActorMovement{.enabled = true,
                            .timeScale = world ? float(world->time().timeScaleUnits) / WorldTimeScaleUnitsPerOne : 30.f,
                            .wander = activity.wander, .resetRoutine = activity.steps == 0,
                            .walkSpeed = (moving || dialogueYaw) ? activity.walkSpeed : 0.f,
                            .faceYaw = dialogueYaw}, navTarget);
                }); });
                const auto frame = step->snapshot();
                const osg::Vec3f destination(activity.destination[0], activity.destination[1], activity.destination[2]);
                bool inTargetCell = true;
                if (!activity.destinationCell.empty())
                {
                    const auto frameCell = actorCell(frame);
                    const auto engineCellIt = mBinding.mEngineCells.find(frameCell);
                    if (engineCellIt == mBinding.mEngineCells.end())
                        inTargetCell = false;
                    else
                    {
                        const auto* cellRecord = mRuntime.mStore.get<ESM::Cell>().search(engineCellIt->second);
                        const std::string cellName = cellRecord ? std::string(MWWorld::Cell(*cellRecord).getCellName(mRuntime.mStore)) : std::string{};
                        inTargetCell = Misc::StringUtils::ciEqual(
                            cellName, activity.destinationCell.getRefIdString());
                    }
                }
                // Use stock package completion and escort distance hysteresis. No journal/reward effect follows arrival.
                if (!dialogueYaw)
                {
                    if (pkgType == 0)
                        activity.completed = step->routineCompleted();
                    else if (pkgType == 2)
                    {
                        activity.completed = inTargetCell && moving && (step->pathCompleted() || (osg::Vec3f(frame.mPosition[0], frame.mPosition[1], frame.mPosition[2]) - destination).length2() <= maxExtent * maxExtent);
                        activity.followDistance = MWMechanics::AiEscort::followDistance(maxExtent, moving);
                    }
                    else if (pkgType == 3)
                    {
                        constexpr float followDist = 186.f;
                        activity.completed = inTargetCell
                            && (osg::Vec3f(frame.mPosition[0], frame.mPosition[1], frame.mPosition[2]) - destination).length2()
                                <= followDist * followDist;
                    }
                    else activity.completed = MWMechanics::AiTravel::destinationReached(
                        {frame.mPosition[0], frame.mPosition[1], frame.mPosition[2]}, destination, extents[2], activity.walkSpeed,
                        1.f/30, step->pathCompleted(), activity.destinationTimer);
                }
                story.relocation->position = frame.mPosition; story.relocation->yaw = frame.mYaw;
                story.relocation->validate(true);
                activity.actorImage.assign(step->image().begin(), step->image().end());
                activity.tick = tick.value(); ++activity.steps; changed = true;
                if (story.party.partyId && story.party.sharedScope > 1)
                {
                    for (size_t m = 0; m < stories.size(); ++m)
                        if (m != s && stories[m].last.story == story.last.story
                            && stories[m].party.partyId == story.party.partyId && !stories[m].party.suspended
                            && !stories[m].party.helper && stories[m].party.sharedScope == story.party.sharedScope
                            && stories[m].activity)
                        {
                            stories[m].relocation = story.relocation;
                            stories[m].activity = story.activity;
                        }
                }
            }
            if (changed)
            {
                if (!native->personalScripts) native->personalScripts.emplace();
                native->personalScripts->state = std::move(stories);
                native->personalScripts->image = mBinding.mPersonalScripts->encode(native->personalScripts->state);
            }
            {
                std::vector<uint64_t> active;
                active.reserve(playersCount);
                for (size_t i = 0; i < playersCount; ++i)
                    if (mBinding.mCharacters[i]
                        && std::ranges::any_of(inputPlayers.activeSessions(),
                            [&](const auto& session) { return session.playerId() == mBinding.mPlayers[i]; }))
                        active.push_back(mBinding.mPlayers[i].value());
                PersonalReferenceResolver resolver;
                std::vector<PersonalScripts::Source> sources;
                std::vector<MWMechanics::NpcStats> sourceStats, privateSourceStats;
                std::vector<std::vector<PersonalScripts::LifeEvent>> lifeEvents;
                std::vector<std::vector<PersonalScripts::ItemBalance>> playerItemStorage(playersCount);
                std::vector<PersonalScripts::PlayerInventory> playerInventories;
                std::vector<std::string> playerCellNameStorage(playersCount);
                std::vector<PersonalScripts::PlayerLocation> playerLocations;
                {
                    if (!native->life || !native->combat || native->combat->npcPlacements.empty())
                        throw std::invalid_argument("Story wait source snapshot absent");
                    if (true)
                        for (size_t i = 0; i < playersCount; ++i)
                        {
                            const auto values = native->loot && native->loot->replaces(i)
                                ? native->loot->values(i)
                                : combatEquipmentValues(i, native->command.get());
                            playerItemStorage[i] = extractPersonalPlayerItems(values, mRuntime.mStore);
                            playerInventories.push_back({mBinding.mPlayers[i].value(), playerItemStorage[i]});
                            const auto* plr = inputPlayers.findPlayer(mBinding.mPlayers[i]);
                            const std::optional<Transform> rootTransform = transaction->states[i].root
                                ? transaction->states[i].root
                                : (plr ? std::optional(plr->transform()) : std::nullopt);
                            std::array<float, 3> plrPos{};
                            if (rootTransform)
                            {
                                const auto p = rootTransform->position();
                                plrPos = {
                                    float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024)};
                                const auto engineCellIt = mBinding.mEngineCells.find(rootTransform->cell());
                                if (engineCellIt != mBinding.mEngineCells.end())
                                {
                                    if (const auto* cellRecord = mRuntime.mStore.get<ESM::Cell>().search(engineCellIt->second))
                                        playerCellNameStorage[i] = MWWorld::Cell(*cellRecord).getCellName(mRuntime.mStore);
                                }
                            }
                            const auto& previousRoot = restore.frames[i].root;
                            const bool cellChanged = previousRoot && rootTransform
                                && previousRoot->cell() != rootTransform->cell();
                            playerLocations.push_back({mBinding.mPlayers[i].value(), plrPos, playerCellNameStorage[i], cellChanged});
                        }
                    const size_t nPlacements = native->combat->npcPlacements.size();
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
                        neededPlacements.insert(native->combat->npcPlacements[0]);
                    sources.reserve(neededPlacements.size());
                    sourceStats.reserve(neededPlacements.size());
                    privateSourceStats.reserve(neededPlacements.size());
                    lifeEvents.resize(nPlacements);
                    const auto neighborFrames = native->actor
                        ? native->actor->neighborSnapshots()
                        : mBinding.mNavigatingActor->neighborSnapshots();
                    for (size_t k = 0; k < nPlacements; ++k)
                    {
                        const uint64_t placementId = native->combat->npcPlacements[k];
                        if (!neededPlacements.contains(placementId)) continue;
                        const auto ownerIt = std::ranges::find(mBinding.mContainers, placementId,
                            [](const auto& c) { return c.mId.value(); });
                        if (ownerIt == mBinding.mContainers.end())
                            throw std::invalid_argument("Story wait source snapshot absent");
                        const auto& life = k == 0 ? *native->life : native->neighborLives.at(k - 1);
                        const auto death = life.respawnTick ? life.deaths.back() : ActorDeathEvent{};
                        PersonalScripts::Source src{ownerIt->mId.value(), life.generation, life.respawnTick, ownerIt->mBase,
                            !life.respawnTick && native->combat->actors.at(playersCount + k)[8][2] > 0, death.killer, death.killerKind};
                        const auto frame = k == 0
                            ? (native->actor ? native->actor->snapshot() : mBinding.mNavigatingActor->snapshot())
                            : neighborFrames.at(k - 1);
                        std::copy(frame.mPosition.begin(), frame.mPosition.end(), src.position.pos);
                        src.position.rot[2] = frame.mYaw;
                        sourceStats.push_back(loadCombatStats(mRuntime.mStore, native->combat->actors.at(playersCount + k), native->timedEffects, playersCount + k));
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
                        {
                            src.playerInventories = playerInventories;
                            src.playerLocations = playerLocations;
                        }
                        sources.push_back(src);
                    }
                    for (const auto& act : mBinding.mScriptedActivators)
                    {
                        PersonalScripts::Source src{act.mId.value(), 1, 0, act.mBase, true};
                        src.position.pos[0] = float(double(act.mPosition.x()) / 1024);
                        src.position.pos[1] = float(double(act.mPosition.y()) / 1024);
                        src.position.pos[2] = float(double(act.mPosition.z()) / 1024);
                        src.playerInventories = playerInventories;
                        src.playerLocations = playerLocations;
                        sources.push_back(src);
                    }
                }
                const auto calendarGlobals = canonicalCalendarGlobals(world);
                const auto deathCounts = currentDeathCounts(
                    native->combat ? &*native->combat : (mCombat ? &*mCombat : nullptr),
                    native->life ? &*native->life : (mLife ? &*mLife : nullptr),
                    !native->neighborLives.empty() ? std::span<const ActorCampaignLife>(native->neighborLives)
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
                        const auto neighborFrames = native->actor
                            ? native->actor->neighborSnapshots()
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
                            if (isNpc && native->combat)
                            {
                                const auto placeIt = std::ranges::find(native->combat->npcPlacements, c.mId.value());
                                if (placeIt != native->combat->npcPlacements.end())
                                {
                                    const size_t k = size_t(placeIt - native->combat->npcPlacements.begin());
                                    const auto& nLife = k == 0 ? *native->life : native->neighborLives.at(k - 1);
                                    ft.life = nLife.generation;
                                    ft.living = !nLife.respawnTick && native->combat->actors.at(playersCount + k)[8][2] > 0;
                                    const auto nFrame = k == 0
                                        ? (native->actor ? native->actor->snapshot() : mBinding.mNavigatingActor->snapshot())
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
                    = mBinding.mPersonalScripts->prepareScheduled(*personalState(transaction.get()),
                        tick.value(), std::span(active), mRuntime.mStore, resolver,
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
                    {
                        bool seededActivity = false;
                        const auto& defs = mBinding.mPersonalScripts->definitions();
                        const auto seedActorActivity = [&](uint64_t srcRef, PersonalScripts::Instance::Activity& act) {
                            const auto placementIt = std::ranges::find(native->combat->npcPlacements, srcRef);
                            const size_t npcIdx = playersCount + (placementIt == native->combat->npcPlacements.end()
                                ? 0 : size_t(placementIt - native->combat->npcPlacements.begin()));
                            const auto ownerIt = std::ranges::find(mBinding.mContainers, srcRef,
                                [](const auto& c) { return c.mId.value(); });
                            if (ownerIt == mBinding.mContainers.end())
                                throw std::invalid_argument("Scheduled activity source absent");
                            const auto spkStats = loadCombatStats(mRuntime.mStore, native->combat->actors.at(npcIdx),
                                native->timedEffects, npcIdx);
                            const auto& settings = mRuntime.mStore.get<ESM::GameSetting>();
                            const auto setting = [&](const char* name) { return settings.find(name)->mValue.getFloat(); };
                            const float weight = std::max(0.f, mRuntime.storage(playersCount + size_t(ownerIt - mBinding.mContainers.begin())).getWeight());
                            const float encumbrance = MWClass::normalizedEncumbrance(weight,
                                spkStats.getAttribute(ESM::Attribute::Strength).getModified() * setting("fEncumbranceStrMult"));
                            if (encumbrance > 1.f) throw std::invalid_argument("Scheduled activity source overencumbered");
                            act.walkSpeed = MWClass::npcWalkSpeed(
                                spkStats.getAttribute(ESM::Attribute::Speed).getModified(),
                                encumbrance, setting("fMinWalkSpeed"), setting("fMaxWalkSpeed"), setting("fEncumberedMoveEffect"));
                            act.actorImage = room.forActor(srcRef).selectedImage();
                            act.validate();
                            seededActivity = true;
                        };
                        for (size_t s = 0; s < scripts.state.size(); ++s)
                        {
                            auto& st = scripts.state[s];
                            if (st.activity && st.activity->actorImage.empty())
                            {
                                const uint64_t srcRef = (s < defs.size() && defs[s].encounter)
                                    ? defs[s].encounter->reference
                                    : st.last.sourceReference;
                                seedActorActivity(srcRef, *st.activity);
                            }
                            for (auto& f : st.foreignStates)
                                if (!f.isContainer && f.activity && f.activity->actorImage.empty())
                                    seedActorActivity(f.reference, *f.activity);
                        }
                        if (seededActivity)
                            scripts.image = mBinding.mPersonalScripts->encode(scripts.state);
                    }
                    if (native->personalInvocations + scripts.invocations
                        > PersonalScripts::MaximumInvocationsPerTransaction)
                        throw std::invalid_argument("Dialogue and scheduled invocation budget exceeded");
                    if (!scripts.itemTransfers.empty())
                    {
                        EquipmentSessionValues values;
                        std::ignore = stagedWeaponCore(
                            native->wear, native->command.get(), native->charges, native->respawn.get(), {}, &values, nullptr, false);
                        const auto& bound = native->membership ? *native->membership : mBinding;
                        if (native->membership)
                            values.mContainers.resize(bound.mContainers.size());
                        if (native->loot)
                            for (size_t i = 0; i < values.mContainers.size() + playersCount; ++i)
                                if (native->loot->replaces(i))
                                    (i < playersCount ? values.mActors[i] : values.mContainers[i - playersCount]) = native->loot->values(i);
                        const auto modified
                            = stagePersonalItemTransfers(values, mRuntime.mStore, mBinding.mPlayers, scripts.itemTransfers,
                                mRuntime.mScriptLocals);
                        if (!modified.empty())
                        {
                            const auto syncedCounter = sessionLastGenerated(values, mWorld.getLastGeneratedRefNum());
                            for (auto& v : values.mActors) v.mLastGenerated = syncedCounter;
                            for (auto& v : values.mContainers) v.mLastGenerated = syncedCounter;
                            if (values.mWorldItems) values.mWorldItems->mLastGenerated = syncedCounter;
                            if (values.mRevision <= mWorld.getPtrRegistryRevision())
                                values.mRevision = mWorld.getPtrRegistryRevision() + 1;
                            std::vector<EquipmentContainerBinding> all, dynamic;
                            for (size_t i = 0; i < bound.mContainers.size(); ++i)
                            {
                                const auto& c = bound.mContainers[i];
                                all.push_back({c.mBase, c.mPlacement});
                                if (i >= mBinding.mStaticContainers) dynamic.push_back(all.back());
                            }
                            mRuntime.encodeSession(values, native->wornCore,
                                native->membership ? std::span<const EquipmentContainerBinding>(all)
                                                   : std::span<const EquipmentContainerBinding>{});
                            std::vector<size_t> owners;
                            for (size_t i = 0; i < values.mContainers.size() + playersCount; ++i)
                                if (native->membership || (native->loot && native->loot->replaces(i))
                                    || std::ranges::find(modified, i) != modified.end()
                                    || std::ranges::any_of(native->wear, [i](const auto& w) { return w.owner == i; })
                                    || std::ranges::any_of(native->charges, [i](const auto& c) { return c.owner == i; }))
                                    owners.push_back(i);
                            native->loot = native->membership
                                ? mRuntime.prepareProjectileLoot(values, owners, mBinding.mStaticContainers, dynamic)
                                : mRuntime.prepareProjectileLoot(values, owners);
                        }
                    }
                    if (native->personalScripts && !native->personalScripts->itemTransfers.empty())
                        scripts.itemTransfers.insert(scripts.itemTransfers.begin(),
                            native->personalScripts->itemTransfers.begin(),
                            native->personalScripts->itemTransfers.end());
                    native->personalInvocations += scripts.invocations;
                    native->personalScripts = std::move(scripts);
                }
            }
        }
        // V87 returns a dormant terminal encounter to shared exploration only
        // from a grounded, living, authenticated body clear of every shared hull.
        // V88 additionally stages stock source Enable against the living original
        // life. V90 also clears the private destination hull and retains its pose
        // dormant, without Enable or a source move. Completed banks stay frozen.
        if (mBinding.mPersonalScripts && native->combat && native->relocations.empty())
        {
            for (size_t i = 0; i < playersCount; ++i)
            {
                const auto player = mBinding.mPlayers[i];
                const auto& body = transaction->states[i];
                if (physicalScope(player, transaction.get()) == 1 || !body.root || !transaction->steps[i]
                    || !transaction->steps[i]->snapshot().mGrounded || native->combat->actors[i][8][2] <= 0
                    || native->combat->knockedDown[i] || native->combat->hitRecoveryTicks[i]
                    || std::ranges::none_of(inputPlayers.activeSessions(), [&](const auto& session) { return session.playerId() == player; }))
                    continue;
                if (hasTownDeparture(player, transaction.get())) continue;
                const auto* stories = personalState(transaction.get());
                const auto activeStory = std::ranges::find_if(*stories, [&](const auto& story) {
                    return story.last.character == player.value() && story.encounterLife && !story.encounterReturned;
                });
                const uint64_t sourceRef = (activeStory != stories->end() && activeStory->last.sourceReference)
                    ? activeStory->last.sourceReference : mBinding.mNavigatingActor->snapshot().mActor;
                const auto placementIt = std::ranges::find(native->combat->npcPlacements, sourceRef);
                const size_t npcIndex = placementIt == native->combat->npcPlacements.end()
                    ? 0 : size_t(placementIt - native->combat->npcPlacements.begin());
                const size_t npcActorIndex = playersCount + npcIndex;
                if ((npcIndex == 0 && (native->casting || native->target))
                    || std::ranges::any_of(native->projectiles, [&](const auto& p) {
                        return (p.casterKind == 1 && p.caster == player.value()) || (p.casterKind == 2 && p.caster == sourceRef);
                    })
                    || std::ranges::any_of(native->timedEffects, [&](const auto& effect) {
                        return (effect.actor == i || effect.actor == npcActorIndex)
                            && effect.sourceKind != 3 && effect.sourceKind != 5;
                    })
                    || (native->combat->swings[i] && native->combat->swings[i]->pending())
                    || bool(native->combat->playerCasts[i])
                    || std::ranges::any_of(native->combat->arrows, [&](const auto& arrow) {
                        return !arrow.terminal && ((arrow.casterKind == 1 && arrow.caster == player.value())
                            || (arrow.casterKind == 2 && arrow.caster == sourceRef));
                    }))
                    continue;
                const auto* storyLife = !native->life ? nullptr
                    : (npcIndex == 0 ? &*native->life : &native->neighborLives.at(npcIndex - 1));
                if ((true || true)
                    && (!storyLife || native->combat->actors.at(playersCount + npcIndex)[8][2] <= 0))
                    continue;
                const auto source = mBinding.mNavigatingActor->forActor(sourceRef).snapshot();
                const auto p = body.root->position();
                const double x = double(p.x()) / 1024, y = double(p.y()) / 1024;
                const double selfRadius = transaction->scene->forPlayer(PlayerHullBase + i).selectedActorHorizontalRadius();
                const double npcDistance = std::max(256.,
                    selfRadius + transaction->scene->forActor(sourceRef).selectedActorHorizontalRadius() + 32.);
                if (std::hypot(x - source.mPosition[0], y - source.mPosition[1]) < npcDistance) continue;
                const auto* pose = PersonalScripts::relocation(*stories, player.value());
                if (pose && std::hypot(x - pose->position[0], y - pose->position[1]) < npcDistance) continue;
                bool peerTooClose = false;
                for (size_t peerIdx = 0; peerIdx < playersCount; ++peerIdx)
                {
                    if (peerIdx == i) continue;
                    const auto& peer = transaction->states[peerIdx];
                    if (peer.root && peer.root->cell() == body.root->cell()
                        && physicalScope(mBinding.mPlayers[peerIdx], transaction.get()) == 1)
                    {
                        const auto q = peer.root->position();
                        const double peerDistance = std::max(128., selfRadius
                            + transaction->scene->forPlayer(PlayerHullBase + peerIdx).selectedActorHorizontalRadius() + 32.);
                        if (std::hypot(x - double(q.x()) / 1024, y - double(q.y()) / 1024) < peerDistance)
                        {
                            peerTooClose = true;
                            break;
                        }
                    }
                }
                if (peerTooClose) continue;
                const auto invocations = native->personalScripts ? native->personalScripts->invocations : 0;
                if (true
                    && invocations >= PersonalScripts::MaximumInvocationsPerTransaction) continue;
                if (std::ranges::any_of(*stories, [&](const auto& story) {
                    return story.last.character == player.value() && story.encounterLife
                        && (story.activity || story.encounterLife != storyLife->generation);
                })) continue;
                auto returned = mBinding.mPersonalScripts->prepareReturn(*stories, player.value(),
                    &mRuntime.mStore, storyLife ? storyLife->generation : 0);
                if (returned.result.executed)
                {
                    returned.invocations += invocations;
                    native->personalScripts = std::move(returned);
                }
            }
        }
        return transaction;
    }

    std::unique_ptr<PreparedNativeInventory> InventoryService::preparePlayerRespawn(
        const CanonicalServerState& players, const ServerCommandProposal& proposal)
    {
        const auto* request = std::get_if<PlayerRespawnCommandProposal>(&proposal.payload());
        const auto* session = players.findActiveSession(proposal.sessionId());
        if (!request || !session || session->sessionGeneration() != proposal.sessionGeneration()
            || !mCombat || mRuntime.mFailedClosed) return {};
        const auto index = actor(session->playerId());
        const auto& life = mCombat->playerLives[index];
        if (!request->request.life || request->request.life != life.generation || !life.respawnTick
            || !life.spawn || mCombat->actors[index][8][2] > 0
            || (!mBinding.mCharacters[index])) return {};
        struct Request final : PreparedNativeInventory
        {
            std::pair<PlayerId, uint64_t> value;
            explicit Request(PlayerId player, uint64_t life) : value(player, life) {}
            std::optional<std::pair<PlayerId, uint64_t>> requestedPlayerRespawn() const override { return value; }
            // Only the composed simulation candidate can commit this intent.
            CanonicalDurabilityResult commit(const NativeInventoryCommit&) noexcept override
            { return CanonicalDurabilityResult::Rejected; }
        };
        return std::make_unique<Request>(session->playerId(), life.generation);
    }

    std::unique_ptr<PreparedNativeInventory> InventoryService::prepareCharacterCompletion(
        const CanonicalServerState& players, PlayerId player, const CharacterProfile& profile, ServerTick tick,
        std::span<const ItemPrototypeId> acquiredQuestItems)
    try
    {
        const auto index = actor(player);
        if (mBinding.mCharacters[index] || !players.findPlayer(player)
            || !mCombat || mRuntime.mFailedClosed || tick.value() < mActorTick
            || acquiredQuestItems.size() > MaximumCompletionQuestItems)
            return {};
        auto constructed = constructNativeCharacter(profile,
            *mRuntime.mStore.get<ESM::NPC>().find(mBinding.mActors[index].mBase), mRuntime.mStore);
        auto binding = std::make_unique<InventoryServiceBinding>(mBinding);
        binding->mCharacters[index] = profile;
        auto body = std::make_shared<const ESM::NPC>(std::move(constructed.body));
        bindCharacterResources(*binding, index, body);
        MWWorld::ManualRef candidate(mRuntime.mStore, body->mId);
        candidate.getPtr().get<ESM::NPC>()->mBase = body.get();
        MWWorld::InventoryStore emptyInventory;
        auto inventory = mRuntime.installedValues(index);
        inventory.mObjects.clear(); inventory.mSlots.fill({}); inventory.mSelected = {};
        uint32_t identity = mWorld.getLastGeneratedRefNum().mIndex;
        if (profile.startingInventory().size() + acquiredQuestItems.size() > UINT32_MAX - identity)
            throw std::invalid_argument("Character starting item identity counter exhausted");
        for (const auto& item : profile.startingInventory())
        {
            const auto record = std::ranges::find_if(mItemIds, [&](const auto& entry) { return entry.second == item.prototype; });
            if (record == mItemIds.end() || !item.count || item.count > MaximumTransferCount)
                throw std::invalid_argument("Character starting item absent or outside count bound");
            MWWorld::ManualRef reference(mRuntime.mStore, record->first);
            const auto script = reference.getPtr().getClass().getScript(reference.getPtr());
            if (!script.empty() && !MWWorld::passiveScriptedItem(reference.getPtr()))
                throw std::invalid_argument("Character starting item script services unavailable");
            ESM::ObjectState object; object.blank(); object.mHasCustomState = false;
            object.mRef.mRefID = record->first; object.mRef.mCount = int(item.count);
            object.mRef.mRefNum = {++identity, -1}; object.mEnabled = 1;
            if (!script.empty())
            {
                if (!mRuntime.mScriptLocals)
                    throw std::invalid_argument("Character starting item script services unavailable");
                const auto& declarations = mRuntime.mScriptLocals->declarations(mRuntime.mStore, script);
                object.mHasLocals = 1;
                for (char type : { 's', 'l', 'f' })
                    for (const auto& name : declarations.get(type))
                    {
                        ESM::Variant value;
                        if (type == 'f') { value.setType(ESM::VT_Float); value.setFloat(0.f); }
                        else { value.setType(ESM::VT_Int); value.setInteger(0); }
                        object.mLocals.mVariables.emplace_back(name, value);
                    }
            }
            if (item.equipmentSlot)
            {
                if (*item.equipmentSlot >= inventory.mSlots.size() || inventory.mSlots[*item.equipmentSlot].isSet())
                    throw std::invalid_argument("Character starting equipment slot invalid");
                const auto ptr = reference.getPtr();
                const auto slots = ptr.getClass().getEquipmentSlots(ptr).first;
                if (std::ranges::find(slots, int(*item.equipmentSlot)) == slots.end())
                    throw std::invalid_argument("Character starting equipment incompatible with selected body");
                const bool canEquipOnBody = (ptr.getType() != ESM::Clothing::sRecordId
                        || static_cast<const MWClass::Clothing&>(ptr.getClass()).canBeEquipped(ptr, candidate.getPtr(), mRuntime.mStore).first)
                    && (ptr.getType() != ESM::Armor::sRecordId
                        || static_cast<const MWClass::Armor&>(ptr.getClass()).canBeEquipped(ptr, candidate.getPtr(), mRuntime.mStore, emptyInventory).first);
                if (canEquipOnBody)
                    inventory.mSlots[*item.equipmentSlot] = object.mRef.mRefNum;
            }
            inventory.mObjects.push_back(std::move(object));
        }
        std::optional<PersonalScripts::Prepared> stagedPersonal;
        if (!acquiredQuestItems.empty())
        {
            for (size_t i = 0; i < acquiredQuestItems.size(); ++i)
                for (size_t j = i + 1; j < acquiredQuestItems.size(); ++j)
                    if (acquiredQuestItems[i] == acquiredQuestItems[j])
                        throw std::invalid_argument("Duplicate character completion quest item");
            PersonalScripts::State personalState;
            bool personalModified = false;
            if (mBinding.mPersonalScripts && mPersonalScriptState)
                personalState = *mPersonalScriptState;
            for (const auto prototype : acquiredQuestItems)
            {
                const auto record = std::ranges::find_if(mItemIds, [&](const auto& entry) { return entry.second == prototype; });
                if (record == mItemIds.end())
                    throw std::invalid_argument("Character completion quest item absent from content");
                const auto info = MWWorld::inventoryItemRecord(mRuntime.mStore, record->first);
                if (!MWWorld::requiresQuestItemAcquisition(info))
                    throw std::invalid_argument("Character completion item does not use quest acquisition");
                const auto route = std::ranges::find_if(mBinding.mQuestItemSources, [&](const auto& value) {
                    return value.item == record->first;
                });
                if (route == mBinding.mQuestItemSources.end() || !mBinding.mPersonalScripts || !mPersonalScriptState)
                    continue;
                const auto sourceContainerId = ContainerId::fromValue(route->container);
                if (!sourceContainerId)
                    throw std::invalid_argument("Character completion quest source container invalid");
                const auto source = container(sourceContainerId) + playerCount();
                const auto sourceValues = mRuntime.installedValues(source);
                const auto sourceObject = std::ranges::find_if(sourceValues.mObjects, [&](const ESM::ObjectState& value) {
                    return value.mRef.mRefID == route->item && value.mRef.mCount == route->count;
                });
                if (sourceObject == sourceValues.mObjects.end())
                    throw std::invalid_argument("Character completion quest item absent from source container");
                auto acquired = mBinding.mPersonalScripts->prepareQuestItemAcquisition(personalState,
                    route->story, player.value(), route->container, route->item, route->count, mRuntime.mStore);
                if (acquired.result.outcome != SharedWorldScript::Outcome::Committed || !acquired.result.executed
                    || acquired.itemTransfers.size() != 1)
                    throw std::invalid_argument("Character completion quest item acquisition rejected");
                if (inventory.mObjects.size() >= PlainEquipmentValues::MaxItems || identity == UINT32_MAX)
                    throw std::invalid_argument("Character completion quest item exceeds inventory capacity");
                personalState = std::move(acquired.state);
                personalModified = true;
                ESM::ObjectState object = *sourceObject;
                object.mRef.mRefID = route->item;
                object.mRef.mRefNum = {++identity, -1};
                object.mRef.mCount = route->count;
                object.mEnabled = 1;
                object.mHasCustomState = false;
                inventory.mObjects.push_back(std::move(object));
            }
            if (personalModified)
            {
                PersonalScripts::Prepared preparedScripts;
                preparedScripts.image = mBinding.mPersonalScripts->encode(personalState);
                preparedScripts.state = std::move(personalState);
                preparedScripts.result.outcome = SharedWorldScript::Outcome::Committed;
                preparedScripts.result.executed = true;
                stagedPersonal = std::move(preparedScripts);
            }
        }
        inventory.mLastGenerated = {identity, -1};
        auto replacement = mRuntime.prepareCharacterInventory(index, inventory);
        auto combat = mCombat;
        saveCombatStats(combat->actors[index], constructed.stats);
        combat->playerLives[index].spawnStats = combat->actors[index];
        combat->playerLives[index].spawn = players.findPlayer(player)->transform();
        auto previousEffects = mTimedEffects;
        std::erase_if(previousEffects, [index](const auto& effect) { return effect.actor == index; });
        auto effects = previousEffects;
        Misc::Rng::Generator rng{combat->rng};
        const ActorCasterIdentity caster{player.value(), 1, combat->playerLives[index].generation};
        const auto passiveResistance = [&](size_t actorIdx, ESM::RefId id, bool noMagnitude, Misc::Rng::Generator& rollRng) {
            auto victim = loadCombatStats(mRuntime.mStore, combat->actors[actorIdx], effects, actorIdx, {combat->playerCount()});
            addTimedResistance(victim, effects, actorIdx);
            return MWMechanics::getEffectResistance(id, victim, 100.f, victim.getFatigueTerm(mRuntime.mStore), noMagnitude, rollRng);
        };
        // Completion installs a body between scheduler batches. Only the 30 Hz
        // scheduler advances the actor clock; the next batch can have this same
        // lifecycle tick. Source clocks belong to the last simulated image.
        reconcilePassiveActorEffects(candidate.getPtr(), index, caster, mActorTick, mRuntime.mStore, effects, &rng,
            true, true, true, false, combat->levitationEnabled,
            true, true, true, true, true);
        reconcileConstants(replacement->values(), index, caster, mActorTick, mRuntime.mStore,
            true, effects, &rng, true, true,
            true, true, true, false, combat->levitationEnabled,
            true, true, true, true, passiveResistance);
        if (updateEffectResources(*combat, index, mRuntime.mStore, previousEffects, effects, true))
            throw std::invalid_argument("Character starting sources produce a dead body");
        // Chargen fills the resulting maxima after applying the selected sources,
        // without discarding starting Fortify or Drain dynamic effects.
        for (size_t i = 8; i < 11; ++i)
        {
            const int dyn = int(i - 8);
            const bool drained = std::ranges::any_of(effects, [&](const auto& e) {
                return e.actor == index && drainDynamic(ESM::MagicEffect::indexToRefId(int(e.effectIndex))) == dyn && e.magnitude > 0;
            });
            if (!drained)
                combat->actors[index][i][2] = std::max(combat->actors[index][i][2],
                    combat->actors[index][i][0] + combat->actors[index][i][1]);
        }
        combat->rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
        auto prepared = std::make_unique<ActorTransaction>(*this, nullptr, nullptr, mMelee,
            mMeleeTarget, mMeleeContacted, std::move(combat), mLife, mNeighborLives, mProjectiles,
            std::move(effects), mNpcCast, std::move(replacement), nullptr,
            std::vector<MeleeCombatEvent>{}, std::vector<ActorMeleeCombatEvent>{}, std::vector<MagicUseCombatEvent>{},
            std::vector<MagicImpactCue>{}, std::vector<WeaponWear>{}, std::vector<ItemCharge>{}, EquipmentBytes{},
            std::vector<std::pair<PlayerId, Transform>>{}, mActorTick, mActorVelocity, mTravelDiagnostics);
        prepared->membership = std::move(binding);
        prepared->memberBaselines = mNeighborRespawnInventory;
        if (stagedPersonal)
            prepared->personalScripts = std::move(stagedPersonal);
        return prepared;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "Native character preparation rejected: %.240s\n", error.what());
        return {};
    }

    bool InventoryService::hasEnrolledPlayer(PlayerId player) const noexcept
    {
        return mPlayerIndices.contains(player);
    }

    bool InventoryService::enrollPlayer(PlayerId player)
    try
    {
        if (mPlayerIndices.contains(player))
            return true;
        const size_t P = mBinding.mPlayers.size();
        if (!mBinding.mDynamicPlayers || mBinding.mDefaultPlayerActorBase.empty()
            || !mBinding.mEnrollPlayerResources || P >= MaximumCanonicalPlayerEntities
            || (!mBinding.mPlayers.empty() && !(player > mBinding.mPlayers.back()))
            || mRuntime.mFailedClosed || mRuntime.mRestartActor
            || !mCombat || !mLife || !mBinding.mNavigatingActor || !mBinding.mBoundHits
            || mBinding.mContainers.empty() || mCombatNpcOwner < P
            || mCombatNpcOwner - P >= mBinding.mContainers.size())
            return false;

        // 1. Stage read-only stats, animation bindings, and PersonalScripts before any mutation.
        const ESM::RefId actorBase = mBinding.mDefaultPlayerActorBase;
        const ESM::RefId primaryNpcBase = mBinding.mContainers[mCombatNpcOwner - P].mBase;
        const std::array<ESM::RefId, 2> tempBases{ actorBase, primaryNpcBase };
        const auto tempCombat = initialCombat(tempBases, 1, mRuntime.mStore, mBinding.mLootSeed, true);
        const auto playerStats = tempCombat.actors[0];
        const bool playerKnockedDown = tempCombat.knockedDown[0];

        auto res = mBinding.mEnrollPlayerResources(player, actorBase, mBinding.mPersonalScripts);
        if (!res.melee || res.casts.resourceIdentity.empty() || res.casts.resourceIdentity.size() > 1024
            || res.hits.resourceIdentity.empty() || res.hits.resourceIdentity.size() > MaximumHitResourceIdentity
            || res.hits.animations.count > res.hits.animations.ticks.size())
            return false;
        for (const auto timing : res.casts.ranges)
            if (!timing.releaseTicks || timing.releaseTicks >= timing.stopTicks || timing.stopTicks > 1800)
                return false;
        for (size_t i = 0; i < res.hits.animations.ticks.size(); ++i)
            if (i < res.hits.animations.count ? (!res.hits.animations.ticks[i] || res.hits.animations.ticks[i] > 1800)
                                              : res.hits.animations.ticks[i] != 0)
                return false;

        std::optional<PersonalScripts::State> stagedPersonalState;
        EquipmentBytes stagedPersonalImage;
        if (res.personalScripts)
        {
            std::map<std::pair<uint64_t, uint64_t>, size_t> oldIndex;
            if (mBinding.mPersonalScripts && mPersonalScriptState)
            {
                const auto& oldDefs = mBinding.mPersonalScripts->definitions();
                for (size_t i = 0; i < oldDefs.size(); ++i)
                    oldIndex.emplace(std::pair{ oldDefs[i].character, oldDefs[i].story }, i);
            }
            auto freshState = res.personalScripts->initial();
            const auto& newDefs = res.personalScripts->definitions();
            for (size_t i = 0; i < newDefs.size(); ++i)
            {
                const auto key = std::pair{ newDefs[i].character, newDefs[i].story };
                if (const auto it = oldIndex.find(key); it != oldIndex.end())
                    freshState[i] = (*mPersonalScriptState)[it->second];
                else if (const auto dormIt = mDormantSavedStories.find(key); dormIt != mDormantSavedStories.end())
                    freshState[i] = res.personalScripts->restoreInstance(dormIt->second.instanceBytes, i);
            }
            stagedPersonalImage = res.personalScripts->encode(freshState);
            stagedPersonalState = std::move(freshState);
        }

        // 2. Capture rollback state before mutating live runtime/service.
        PendingEnrollmentRollback rollback{
            player,
            mWorld.getPtrRegistryRevision(),
            mBinding.mPersonalScripts,
            mPersonalScriptState,
            mPersonalScriptImage,
            mCoreImage,
            mImage,
            mActorImage,
            mLastSceneImage,
            mActorImageGeneration,
            mConstantReconciled,
            mPassiveReconciled
        };

        const EquipmentActorBinding actorBinding{ actorBase, {}, 0, false, true, {}, true };
        mRuntime.enrollPlayer(actorBinding);

        bool vectorsMutated = false;
        try
        {
            const auto shiftUp = [P](uint64_t& idx) noexcept {
                if (idx >= P) ++idx;
            };

            mBinding.mPlayers.push_back(player);
            mBinding.mActors.push_back(actorBinding);
            mBinding.mCharacters.emplace_back();
            mBinding.mCharacterResources.emplace_back();
            mBinding.mPlayerCasts.push_back(std::move(res.casts));
            mBinding.mPlayerMelee.push_back(std::move(res.melee));
            mBinding.mBoundHits->insert(mBinding.mBoundHits->begin() + static_cast<std::ptrdiff_t>(P), std::move(res.hits));
            mPlayerIndices.emplace(player, P);
            mPlayerFrames.emplace_back();
            ++mCombatNpcOwner;

            mCombat->players.emplace_back();
            ActorCampaignCombat::PlayerLife life;
            life.player = player.value();
            life.generation = 1;
            life.bornTick = mActorTick;
            life.spawnStats = playerStats;
            mCombat->playerLives.push_back(std::move(life));
            mCombat->swings.emplace_back();
            mCombat->playerCasts.emplace_back();
            mCombat->playerCastResources.push_back(mBinding.mPlayerCasts[P].resourceIdentity);

            const auto pos = static_cast<std::ptrdiff_t>(P);
            mCombat->actors.insert(mCombat->actors.begin() + pos, playerStats);
            mCombat->knockedDown.insert(mCombat->knockedDown.begin() + pos, playerKnockedDown);
            mCombat->knockoutFrame.insert(mCombat->knockoutFrame.begin() + pos, 0);
            mCombat->hitKnockdown.insert(mCombat->hitKnockdown.begin() + pos, false);
            mCombat->hitRecoveryTicks.insert(mCombat->hitRecoveryTicks.begin() + pos, 0);
            mCombat->bodyAction.insert(mCombat->bodyAction.begin() + pos, 0);
            mCombat->hitGroup.insert(mCombat->hitGroup.begin() + pos, 0);
            mCombat->deathBodies.insert(mCombat->deathBodies.begin() + pos, ActorCampaignCombat::DeathBody{});

            for (auto& ef : mTimedEffects)
            {
                shiftUp(ef.actor);
                if (ef.beneficiary && ef.beneficiary - 1 >= P) ++ef.beneficiary;
            }
            for (auto& pw : mCombat->powers) shiftUp(pw.actor);
            for (auto& cp : mCombat->passiveCorprus) shiftUp(cp.actor);
            for (auto& pa : mCombat->passiveApplications) shiftUp(pa.actor);
            for (auto& cd : mCombat->conditions) shiftUp(cd.actor);
            mConstantReconciled.clear();
            mPassiveReconciled.clear();
            vectorsMutated = true;

            if (res.personalScripts && stagedPersonalState)
            {
                mBinding.mPersonalScripts = std::move(res.personalScripts);
                mPersonalScriptState = std::move(*stagedPersonalState);
                mPersonalScriptImage = std::move(stagedPersonalImage);
            }

            EquipmentBytes nextCore;
            mRuntime.encodeSession({ mRuntime.installedPlayerValues(), mWorld.getPtrRegistryRevision() }, nextCore);
            EquipmentBytes nextImage = sealInventory(nextCore);
            if (nextImage.size() > MaximumNativeInventoryImageBytes)
                throw std::invalid_argument("Dynamic player enrollment exceeds canonical image budget");
            const auto sceneImg = mBinding.mNavigatingActor->loaded()
                ? mBinding.mNavigatingActor->image()
                : mLastSceneImage;
            EquipmentBytes nextActor = encodeSparseWorld(sceneImg, mActorTick, mActorVelocity, mMelee, mMeleeTarget,
                mMeleeContacted, *mCombat, *mLife, mNeighborLives, mProjectiles, mTimedEffects, mNpcCast,
                &mBinding.mDynamicActors, &mBinding, mSharedScriptImage,
                mPersonalScriptState ? &*mPersonalScriptState : nullptr, mLuaRuntimeImage);
            if (nextActor.size() > MaximumNativeInventoryImageBytes)
                throw std::invalid_argument("Dynamic player enrollment exceeds sparse save budget");

            mCoreImage = std::move(nextCore);
            mImage = std::move(nextImage);
            mLastSceneImage = sceneImg;
            mActorImage = std::move(nextActor);
            ++mActorImageGeneration;
            mPendingEnrollmentRollback = std::move(rollback);
            return true;
        }
        catch (...)
        {
            if (vectorsMutated)
            {
                mPendingEnrollmentRollback = std::move(rollback);
                unenrollLastPlayer(player);
            }
            else
            {
                mRuntime.rollbackEnrolledPlayer(rollback.priorRevision);
            }
            throw;
        }
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "Dynamic player enrollment rejected: %.240s\n", error.what());
        return false;
    }

    void InventoryService::unenrollLastPlayer(PlayerId player) noexcept
    {
        if (!mPendingEnrollmentRollback || mPendingEnrollmentRollback->player != player
            || mBinding.mPlayers.empty() || mBinding.mPlayers.back() != player)
            return;
        const size_t P = mBinding.mPlayers.size() - 1;
        const auto shiftDown = [P](uint64_t& idx) noexcept {
            if (idx > P) --idx;
        };
        for (auto& ef : mTimedEffects)
        {
            shiftDown(ef.actor);
            if (ef.beneficiary && ef.beneficiary - 1 > P) --ef.beneficiary;
        }
        if (mCombat)
        {
            for (auto& pw : mCombat->powers) shiftDown(pw.actor);
            for (auto& cp : mCombat->passiveCorprus) shiftDown(cp.actor);
            for (auto& pa : mCombat->passiveApplications) shiftDown(pa.actor);
            for (auto& cd : mCombat->conditions) shiftDown(cd.actor);
            const auto pos = static_cast<std::ptrdiff_t>(P);
            mCombat->actors.erase(mCombat->actors.begin() + pos);
            mCombat->knockedDown.erase(mCombat->knockedDown.begin() + pos);
            mCombat->knockoutFrame.erase(mCombat->knockoutFrame.begin() + pos);
            mCombat->hitKnockdown.erase(mCombat->hitKnockdown.begin() + pos);
            mCombat->hitRecoveryTicks.erase(mCombat->hitRecoveryTicks.begin() + pos);
            mCombat->bodyAction.erase(mCombat->bodyAction.begin() + pos);
            mCombat->hitGroup.erase(mCombat->hitGroup.begin() + pos);
            mCombat->deathBodies.erase(mCombat->deathBodies.begin() + pos);
            mCombat->playerCastResources.pop_back();
            mCombat->playerCasts.pop_back();
            mCombat->swings.pop_back();
            mCombat->playerLives.pop_back();
            mCombat->players.pop_back();
        }
        if (mBinding.mBoundHits)
            mBinding.mBoundHits->erase(mBinding.mBoundHits->begin() + static_cast<std::ptrdiff_t>(P));
        --mCombatNpcOwner;
        mPlayerFrames.pop_back();
        mPlayerIndices.erase(player);
        mBinding.mPlayerMelee.pop_back();
        mBinding.mPlayerCasts.pop_back();
        mBinding.mCharacterResources.pop_back();
        mBinding.mCharacters.pop_back();
        mBinding.mActors.pop_back();
        mBinding.mPlayers.pop_back();

        mRuntime.rollbackEnrolledPlayer(mPendingEnrollmentRollback->priorRevision);
        mBinding.mPersonalScripts = std::move(mPendingEnrollmentRollback->priorPersonalScripts);
        mPersonalScriptState = std::move(mPendingEnrollmentRollback->priorPersonalState);
        mPersonalScriptImage = std::move(mPendingEnrollmentRollback->priorPersonalImage);
        mCoreImage = std::move(mPendingEnrollmentRollback->priorCoreImage);
        mImage = std::move(mPendingEnrollmentRollback->priorImage);
        mActorImage = std::move(mPendingEnrollmentRollback->priorActorImage);
        mLastSceneImage = std::move(mPendingEnrollmentRollback->priorLastSceneImage);
        mActorImageGeneration = mPendingEnrollmentRollback->priorActorImageGeneration;
        mConstantReconciled = std::move(mPendingEnrollmentRollback->priorConstantReconciled);
        mPassiveReconciled = std::move(mPendingEnrollmentRollback->priorPassiveReconciled);
        mPendingEnrollmentRollback.reset();
    }


}
