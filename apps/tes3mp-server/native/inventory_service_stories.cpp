#include "inventory_service_internal.hpp"
#include <apps/openmw/mwworld/regionalweather.hpp>
#include <components/esm3/loadacti.hpp>

namespace TES3MP::Native
{
    using namespace InventoryDetail;

    bool InventoryService::appendScriptedActivation(const CanonicalServerState& players,
        const ServerCommandProposal& proposal, std::unique_ptr<PreparedNativeInventory>& candidate,
        const CanonicalWorldState* world)
    {
        const auto* input = std::get_if<InteractiveObjectCommandProposal>(&proposal.payload());
        if (!input || mBinding.mScriptedActivations.empty())
            return false;
        const auto source = std::ranges::find(mBinding.mScriptedActivations, input->objectId().value(),
            [](const auto& binding) { return binding.mId.value(); });
        if (source == mBinding.mScriptedActivations.end() || !hasPersonalDialogue() || !mCombat || inventoryImage().empty())
            return false;
        const auto* session = players.findActiveSession(proposal.sessionId());
        const auto* player = session ? players.findPlayer(session->playerId()) : nullptr;
        if (!player || session->sessionGeneration() != proposal.sessionGeneration()
            || proposal.entityPrecondition().entityId() != player->entityId()
            || proposal.entityPrecondition().expectedAuthorityEpoch() != player->authorityEpoch()
            || input->kind() != ObjectInteractionKind::Activate || input->requestedKey() || input->requestedTool()
            || input->expectedInventoryRevision() || input->expectedCombatRevision()
            || input->expectedRevision() != ObjectRevision::initial()
            || !world || !world->time().daysPassed || *world->time().daysPassed > INT32_MAX)
            return false;
        auto* prior = dynamic_cast<DialogueTransaction*>(candidate.get());
        if (candidate && (!prior || &prior->service != this || prior->beforeGeneration != mActorImageGeneration))
            return false;
        try
        {
            const auto self = actor(player->playerId());
            if (!mBinding.mCharacters[self] || mCombat->actors[self][8][2] <= 0
                || (prior && (prior->containerActivations[self] || prior->invocations >= 4)))
                return false;
            // Legacy campaigns can also project this placement as an inventory owner.
            const auto inventoryOwner = std::ranges::find(mBinding.mContainers, source->mId, &InventoryContainerBinding::mId);
            const bool isCorpseOwner = inventoryOwner != mBinding.mContainers.end()
                && actorInventory(mRuntime.ownerPtr(size_t(inventoryOwner - mBinding.mContainers.begin()) + playerCount()));
            if (inventoryOwner != mBinding.mContainers.end()
                && areaContainerLock(size_t(inventoryOwner - mBinding.mContainers.begin())).level)
                return false;
            const auto& transform = player->transform();
            const auto reach = interactionReach(player->playerId(), true);
            if (transform.cell() != source->mCell || input->cell() != source->mCell
                || !positionsWithinReach(transform.position(), source->mPosition, reach)
                || !positionsWithinReach(input->interactionOrigin(), source->mPosition, reach)
                || !positionsWithinReach(transform.position(), input->interactionOrigin(),
                    interactionReach(player->playerId(), false))
                || (!isCorpseOwner && !interactionVisible(transform, source->mId.value())))
                return false;
            const auto& state = prior ? prior->state : *mPersonalScriptState;
            const MWScript::DialogueState::Stamp stamp{int(*world->time().daysPassed),
                int(world->time().month), int(world->time().day)};
            auto prepared = mBinding.mPersonalScripts->prepareContainerActivation(state, player->playerId().value(),
                source->mId.value(), mRuntime.mStore, 4 - (prior ? prior->invocations : 0), stamp);
            if (!prepared.result.executed || prepared.result.outcome != SharedWorldScript::Outcome::Committed)
                return false;
            if (!prior)
            {
                auto fresh = std::make_unique<DialogueTransaction>(*this);
                prior = fresh.get();
                candidate = std::move(fresh);
            }
            prior->state = std::move(prepared.state);
            prior->stateModified = true;
            prior->invocations += prepared.invocations;
            prior->containerActivations[self] = true;
            return true;
        }
        catch (const std::invalid_argument&)
        {
            return false;
        }
    }

    bool InventoryService::appendDialogueIntent(const CanonicalServerState& players,
        const ServerCommandProposal& proposal, std::unique_ptr<PreparedNativeInventory>& candidate,
        const CanonicalWorldState* world)
    {
        const auto reject = [&](const char* reason) {
            std::fprintf(stderr, "native dialogue rejected: command=%llu reason=%.256s\n",
                static_cast<unsigned long long>(proposal.commandId().value()), reason);
            return false;
        };
        if (!hasPersonalDialogue() || inventoryImage().empty())
            return reject("authority unavailable");
        auto* prior = dynamic_cast<DialogueTransaction*>(candidate.get());
        if (candidate && (!prior || &prior->service != this || prior->beforeGeneration != mActorImageGeneration))
            return reject("transaction unavailable");
        const auto* payload = std::get_if<DialogueIntentCommandProposal>(&proposal.payload());
        const auto* session = players.findActiveSession(proposal.sessionId());
        if (!payload || !session || session->sessionGeneration() != proposal.sessionGeneration())
            return reject("authentication");
        const auto& request = payload->command.intent;
        if (!validDialogueIntent(request))
            return reject("request invalid");
        if (request.topic == StockDialogueClose)
        {
            if (request.choice != -1)
                return reject("close choice invalid");
            if (!prior)
            {
                auto fresh = std::make_unique<DialogueTransaction>(*this);
                prior = fresh.get();
                candidate = std::move(fresh);
            }
            if (const auto it = prior->activeDialogues.find(session->playerId().value());
                it != prior->activeDialogues.end() && it->second.speaker == request.speaker)
                prior->activeDialogues.erase(it);
            if (mCombat)
            {
                const size_t self = actor(session->playerId());
                if (self < mCombat->players.size() && mCombat->players[self].activeArrest
                    && mCombat->players[self].activeArrest->guardPlacement == request.speaker)
                {
                    // Decision A3: closing a mandatory arrest prompt resolves as Resist Arrest.
                    ESM::RefId guardRecord;
                    if (const auto cIt = std::ranges::find(mBinding.mContainers, request.speaker,
                            [](const auto& c) { return c.mId.value(); });
                        cIt != mBinding.mContainers.end())
                        guardRecord = cIt->mBase;
                    prior->worldAiMutations.push_back({ PersonalScripts::WorldAiMutation::Kind::StartCombat,
                        session->playerId().value(), request.speaker, guardRecord, ESM::RefId::stringRefId("player") });
                }
            }
            return true;
        }
        if (request.topic == StockDialoguePickpocketClose)
        {
            if (request.choice != -1 || !mCombat)
                return reject("pickpocket close invalid");
            const size_t self = actor(session->playerId());
            if (self >= mCombat->players.size())
                return reject("no active pickpocket session");
            if (mCombat->players[self].pickpocketTarget != request.speaker)
            {
                if (mCombat->players[self].pickpocketTarget == 0)
                    return true; // Idempotent close after server-side detection ended the session.
                return reject("no active pickpocket session");
            }
            if (!prior)
            {
                auto fresh = std::make_unique<DialogueTransaction>(*this);
                prior = fresh.get();
                candidate = std::move(fresh);
            }
            prior->pickpocketEvents.push_back({ session->playerId(), request.speaker, request.life, false, false });
            prior->pickpocketSessions[session->playerId()] = PickpocketSessionCue{ request.speaker, request.life, false };
            return true;
        }
        if (request.topic == StockDialoguePickpocketOpen)
        {
            if (request.choice != -1 || !mCombat || !mLife || !mBinding.mNavigatingActor)
                return reject("pickpocket unavailable");
            const size_t self = actor(session->playerId());
            const auto* player = players.findPlayer(session->playerId());
            if (!player || !mBinding.mCharacters[self] || mCombat->actors[self][8][2] <= 0
                || mCombat->players[self].activeArrest.has_value()
                || player->locomotionMode() != LocomotionMode::Sneak)
                return reject("pickpocket requires living sneaking player");
            const auto placement = std::ranges::find(mCombat->npcPlacements, request.speaker);
            if (placement == mCombat->npcPlacements.end())
                return reject("pickpocket target placement");
            const size_t playersCount = playerCount();
            const size_t npc = playersCount + size_t(placement - mCombat->npcPlacements.begin());
            const auto& life = npc == playersCount ? *mLife : mNeighborLives.at(npc - (playersCount + 1));
            if (life.generation != request.life || life.respawnTick || mCombat->actors[npc][8][2] <= 0)
                return reject("pickpocket target dead");
            const auto ownerIt = std::ranges::find(mBinding.mContainers, request.speaker,
                [](const auto& c) { return c.mId.value(); });
            if (ownerIt == mBinding.mContainers.end())
                return reject("pickpocket target inventory");
            const auto ptr = mRuntime.mContainers.at(size_t(ownerIt - mBinding.mContainers.begin()))->mReference->getPtr();
            if (!ptr.hasLiveReference() || ptr.getType() != ESM::NPC::sRecordId)
                return reject("pickpocket requires NPC target");
            const auto frame = npc == playersCount ? mBinding.mNavigatingActor->snapshot()
                                                   : mBinding.mNavigatingActor->neighborSnapshots().at(npc - (playersCount + 1));
            if (!sharesGameplayArea(player->transform().cell(), actorCell(frame)))
                return reject("pickpocket target cell");
            const auto pos = player->transform().position();
            const double dx = double(pos.x()) / 1024 - frame.mPosition[0],
                         dy = double(pos.y()) / 1024 - frame.mPosition[1],
                         dz = double(pos.z()) / 1024 - frame.mPosition[2];
            const double reach = double(interactionReach(session->playerId(), false)) / 1024 + 64.0;
            const std::array<float, 3> pEye{ float(double(pos.x()) / 1024), float(double(pos.y()) / 1024), float(double(pos.z()) / 1024) + 112.f };
            const std::array<float, 3> nEye{ frame.mPosition[0], frame.mPosition[1], frame.mPosition[2] + 112.f };
            if (dx * dx + dy * dy + dz * dz > reach * reach
                || !collisionScene(player->transform().cell()).lineOfSight(pEye, nEye))
                return reject("pickpocket reach or sight");
            // Cannot pickpocket an actor already actively hostile to this player.
            if (std::ranges::any_of(mCombat->players[self].engagements,
                    [&](const auto& e) { return e.witness == request.speaker; }))
                return reject("pickpocket target hostile");
            auto thiefStats = loadCombatStats(mRuntime.mStore, mCombat->actors[self], mTimedEffects, self,
                CombatPlayerCount{playersCount});
            auto victimStats = loadCombatStats(mRuntime.mStore, mCombat->actors[npc], mTimedEffects, npc);
            const auto& gmst = mRuntime.mStore.get<ESM::GameSetting>();
            const int minChance = gmst.search("iPickMinChance") ? gmst.find("iPickMinChance")->mValue.getInteger() : 5;
            const int maxChance = gmst.search("iPickMaxChance") ? gmst.find("iPickMaxChance")->mValue.getInteger() : 75;
            Misc::Rng::Generator rng{ mCombat->rng ^ uint32_t(proposal.commandId().value() * 2654435761u) };
            const bool detected = MWMechanics::pickpocketDetected(
                thiefStats, thiefStats.getFatigueTerm(mRuntime.mStore),
                victimStats, victimStats.getFatigueTerm(mRuntime.mStore),
                0.f, minChance, maxChance, rng);
            if (!prior)
            {
                auto fresh = std::make_unique<DialogueTransaction>(*this);
                prior = fresh.get();
                candidate = std::move(fresh);
            }
            prior->pickpocketEvents.push_back({ session->playerId(), request.speaker, request.life, true, detected });
            prior->pickpocketSessions[session->playerId()] = PickpocketSessionCue{ request.speaker, request.life, !detected };
            return true;
        }
        if (request.topic == StockDialoguePersuade)
        {
            if (request.choice < 0 || request.choice > 5 || !mCombat || !mLife || !mBinding.mNavigatingActor)
                return reject("persuasion invalid");
            const size_t self = actor(session->playerId());
            const auto* player = players.findPlayer(session->playerId());
            if (!player || !mBinding.mCharacters[self] || mCombat->actors[self][8][2] <= 0
                || mCombat->players[self].activeArrest.has_value())
                return reject("persuasion unavailable");
            const auto placement = std::ranges::find(mCombat->npcPlacements, request.speaker);
            if (placement == mCombat->npcPlacements.end())
                return reject("persuasion speaker placement");
            const size_t playersCount = playerCount();
            const size_t npc = playersCount + size_t(placement - mCombat->npcPlacements.begin());
            const auto& life = npc == playersCount ? *mLife : mNeighborLives.at(npc - (playersCount + 1));
            if (life.generation != request.life || life.respawnTick || mCombat->actors[npc][8][2] <= 0)
                return reject("persuasion speaker dead");
            const auto ownerIt = std::ranges::find(mBinding.mContainers, request.speaker,
                [](const auto& c) { return c.mId.value(); });
            if (ownerIt == mBinding.mContainers.end())
                return reject("persuasion speaker inventory");
            const auto ptr = mRuntime.mContainers.at(size_t(ownerIt - mBinding.mContainers.begin()))->mReference->getPtr();
            if (!ptr.hasLiveReference() || ptr.getType() != ESM::NPC::sRecordId)
                return reject("persuasion requires NPC speaker");
            const auto frame = npc == playersCount ? mBinding.mNavigatingActor->snapshot()
                                                   : mBinding.mNavigatingActor->neighborSnapshots().at(npc - (playersCount + 1));
            if (!sharesGameplayArea(player->transform().cell(), actorCell(frame)))
                return reject("persuasion speaker cell");
            const auto pos = player->transform().position();
            const double dx = double(pos.x()) / 1024 - frame.mPosition[0],
                         dy = double(pos.y()) / 1024 - frame.mPosition[1],
                         dz = double(pos.z()) / 1024 - frame.mPosition[2];
            const double reach = double(interactionReach(session->playerId(), false)) / 1024 + 64.0;
            const std::array<float, 3> pEye{ float(double(pos.x()) / 1024), float(double(pos.y()) / 1024), float(double(pos.z()) / 1024) + 112.f };
            const std::array<float, 3> nEye{ frame.mPosition[0], frame.mPosition[1], frame.mPosition[2] + 112.f };
            if (dx * dx + dy * dy + dz * dz > reach * reach
                || !collisionScene(player->transform().cell()).lineOfSight(pEye, nEye))
                return reject("persuasion reach or sight");
            if (std::ranges::any_of(mCombat->players[self].engagements,
                    [&](const auto& e) { return e.witness == request.speaker; }))
                return reject("persuasion speaker hostile");
            const auto kind = static_cast<MWMechanics::PersuasionKind>(request.choice);
            const int32_t goldCost = kind == MWMechanics::PersuasionKind::Bribe10 ? 10
                : kind == MWMechanics::PersuasionKind::Bribe100 ? 100
                : kind == MWMechanics::PersuasionKind::Bribe1000 ? 1000 : 0;
            const bool isBribe = goldCost > 0;
            std::unique_ptr<DialogueTransaction> fresh;
            if (!prior)
            {
                fresh = std::make_unique<DialogueTransaction>(*this);
                prior = fresh.get();
            }
            if (isBribe)
            {
                const auto inv = extractPersonalPlayerItems(mRuntime.installedValues(self), mRuntime.mStore,
                    prior->itemTransfers, session->playerId().value());
                int gold = 0;
                for (const auto& bal : inv)
                    if (bal.item == MWWorld::ContainerStore::sGoldId)
                        gold += bal.count;
                if (gold < goldCost)
                    return reject("insufficient gold for bribe");
            }
            auto pStats = loadCombatStats(mRuntime.mStore, mCombat->actors[self], mTimedEffects, self,
                CombatPlayerCount{playersCount});
            const auto& pBody = *mRuntime.mActors[self]->getPtr().get<ESM::NPC>()->mBase;
            pStats.setLevel(pBody.mNpdt.mLevel);
            pStats.setReputation(pBody.mNpdt.mReputation);
            pStats.setBounty(mCombat->players[self].bounty);
            for (const auto& fac : mCombat->players[self].factions)
            {
                pStats.joinFaction(fac.id);
                pStats.setFactionRank(fac.id, fac.rank, mRuntime.mStore);
                if (fac.expelled) pStats.expell(fac.id, false);
            }
            auto sStats = loadCombatStats(mRuntime.mStore, mCombat->actors[npc], mTimedEffects, npc);
            const auto& sBase = *ptr.get<ESM::NPC>()->mBase;
            sStats.setLevel(sBase.mNpdt.mLevel);
            sStats.setReputation(sBase.mNpdt.mReputation);
            int baseDisp = sBase.mNpdt.mDisposition;
            int priorFight = sBase.mAiData.mFight;
            if (npc - playersCount < mCombat->actorAi.size())
            {
                const auto& ai = mCombat->actorAi[npc - playersCount];
                priorFight = effectiveFight(ai, session->playerId().value());
                if (const auto* pp = ai.findPlayer(session->playerId().value()))
                    baseDisp = std::clamp(baseDisp + pp->dispositionDelta + pp->tempDisposition, 0, 100);
            }
            sStats.setBaseDisposition(baseDisp);
            sStats.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::Charm),
                MWMechanics::EffectParam(committedDisposition(mRuntime.mStore,
                    ptr.getCellRef().getRefId(), mTimedEffects, npc).charm));
            const auto factionReaction = [&](const ESM::RefId& from, const ESM::RefId& to) {
                const auto* f = mRuntime.mStore.get<ESM::Faction>().search(from);
                if (!f) return 0;
                const auto it = f->mReactions.find(to);
                return it == f->mReactions.end() ? 0 : it->second;
            };
            const int currentDisp = MWMechanics::derivedDisposition(
                sBase, sStats, pBody, pStats, mRuntime.mStore.get<ESM::GameSetting>(), factionReaction);
            Misc::Rng::Generator rng{ mCombat->rng ^ uint32_t(proposal.commandId().value() * 2654435761u) };
            const auto eval = MWMechanics::evaluatePersuasion(
                sStats, sStats.getFatigueTerm(mRuntime.mStore),
                pStats, pStats.getFatigueTerm(mRuntime.mStore),
                currentDisp, kind, mRuntime.mStore.get<ESM::GameSetting>(), rng);
            if (isBribe && eval.success)
            {
                PersonalScripts::ItemReceipt receipt{ 1, 1, request.speaker, proposal.commandId().value(),
                    true, false, MWWorld::ContainerStore::sGoldId, goldCost };
                prior->itemTransfers.push_back({ session->playerId().value(), StockDialogueStory, receipt, std::nullopt });
            }
            prior->persuasionEffects.push_back({ session->playerId(), request.speaker, request.life,
                eval.permChange, eval.tempChange, eval.fightDelta, eval.fleeDelta,
                (isBribe && eval.success) ? goldCost : 0, eval.success, isBribe });
            // Look up ESM Persuasion dialogue response text ("Admire Success", "Taunt Fail", etc.).
            const char* infoTopic = [&]() -> const char* {
                switch (kind)
                {
                    case MWMechanics::PersuasionKind::Admire: return eval.success ? "Admire Success" : "Admire Fail";
                    case MWMechanics::PersuasionKind::Intimidate: return eval.success ? "Intimidate Success" : "Intimidate Fail";
                    case MWMechanics::PersuasionKind::Taunt: return eval.success ? "Taunt Success" : "Taunt Fail";
                    case MWMechanics::PersuasionKind::Bribe10:
                    case MWMechanics::PersuasionKind::Bribe100:
                    case MWMechanics::PersuasionKind::Bribe1000: return eval.success ? "Bribe Success" : "Bribe Fail";
                }
                return "Admire Fail";
            }();
            std::string responseText;
            for (const auto& d : mBinding.mPersuasionDialogues)
            {
                if (!Misc::StringUtils::ciEqual(d.mStringId, infoTopic)
                    && !Misc::StringUtils::ciEqual(d.mId.getRefIdString(), infoTopic))
                    continue;
                for (const auto& info : d.mInfo)
                {
                    if (!info.mActor.empty() && info.mActor != sBase.mId) continue;
                    if (!info.mRace.empty() && info.mRace != sBase.mRace) continue;
                    if (!info.mClass.empty() && info.mClass != sBase.mClass) continue;
                    if (!info.mFaction.empty() && info.mFaction != sBase.mFaction) continue;
                    if (info.mData.mGender >= 0 && ((sBase.mFlags & ESM::NPC::Female) ? 1 : 0) != info.mData.mGender) continue;
                    if (info.mData.mDisposition > currentDisp) continue;
                    responseText = info.mResponse;
                    break;
                }
                if (!responseText.empty()) break;
            }
            if (responseText.empty())
                responseText = eval.success ? "Very well." : "I don't think so.";
            const int postDisp = std::clamp(currentDisp + eval.permChange + eval.tempChange, 0, 100);
            const bool provoked = (priorFight + eval.fightDelta) >= 100;
            const auto stockInst = std::ranges::find_if(prior->state, [&](const auto& st) {
                return st.last.character == session->playerId().value() && st.last.story == StockDialogueStory;
            });
            ReliablePersonalDialogue out{ proposal.sessionId(), proposal.sessionGeneration(), ServerTick::initial(),
                CanonicalRevision::initial() };
            out.story = StockDialogueStory;
            out.revision = stockInst != prior->state.end() ? stockInst->dialogueRevision : 0;
            out.speaker = request.speaker;
            out.life = request.life;
            out.response = std::move(responseText);
            out.goodbye = provoked;
            out.speakerDisposition = postDisp;
            prior->outputs.push_back(std::move(out));
            prior->activeDialogues[session->playerId().value()]
                = ActiveDialogue{ request.speaker, request.life, mActorTick + 1 };
            if (fresh) candidate = std::move(fresh);
            return true;
        }
        const auto& currentState = prior ? prior->state : *mPersonalScriptState;
        if (request.topic == StockDialogueOpen)
        {
            if (request.choice != -1 || !mCombat || !mLife || !mBinding.mNavigatingActor)
                return reject("open unavailable");
            const bool ownsStory = request.story == StockDialogueStory
                || std::ranges::any_of(currentState, [&](const auto& story) {
                    return story.last.character == session->playerId().value() && story.last.story == request.story;
                });
            if (!ownsStory)
                return reject("unowned story");
            const size_t self = actor(session->playerId());
            if (!mBinding.mCharacters[self] || mCombat->actors[self][8][2] <= 0)
                return reject("character unavailable");
            const auto placement = std::ranges::find(mCombat->npcPlacements, request.speaker);
            if (placement == mCombat->npcPlacements.end())
                return reject("speaker placement");
            const size_t playersCount = playerCount();
            const size_t npc = playersCount + size_t(placement - mCombat->npcPlacements.begin());
            const auto& life = npc == playersCount ? *mLife : mNeighborLives.at(npc - (playersCount + 1));
            if (life.generation != request.life || life.respawnTick || mCombat->actors[npc][8][2] <= 0)
                return reject("speaker life");
            const auto* player = players.findPlayer(session->playerId());
            auto frame = npc == playersCount ? mBinding.mNavigatingActor->snapshot()
                                  : mBinding.mNavigatingActor->neighborSnapshots().at(npc - (playersCount + 1));
            bool departed = false;
            bool relocated = false;
            for (const auto& s : currentState)
            {
                if (s.last.character != session->playerId().value()) continue;
                if (s.encounterLife && !s.encounterReturned && s.last.sourceReference == request.speaker)
                {
                    if (s.relocation && s.encounterLife == request.life)
                    {
                        frame.mPosition = s.relocation->position;
                        frame.mYaw = s.relocation->yaw;
                        relocated = true;
                    }
                    else if (!s.relocation)
                        departed = true;
                }
                for (const auto& f : s.foreignStates)
                    if (!f.isContainer && f.reference == request.speaker)
                    {
                        if (f.disabled) departed = true;
                        else if (f.relocation)
                        {
                            frame.mPosition = f.relocation->position;
                            frame.mYaw = f.relocation->yaw;
                            relocated = true;
                        }
                    }
            }
            const uint64_t callerScope = PersonalScripts::physicalScope(currentState, session->playerId().value());
            const bool townDeparture = hasTownDeparture(session->playerId(), prior);
            if ((departed && !relocated) || (callerScope != 1 && !townDeparture && !relocated))
                return reject("story encounter source disabled");
            if (!player || !sharesGameplayArea(player->transform().cell(), actorCell(frame)))
                return reject("speaker cell");
            const auto position = player->transform().position();
            const double dx = double(position.x()) / 1024 - frame.mPosition[0],
                         dy = double(position.y()) / 1024 - frame.mPosition[1],
                         dz = double(position.z()) / 1024 - frame.mPosition[2];
            const double reach = double(interactionReach(session->playerId(), false)) / 1024 + 64.0;
            const std::array<float, 3> playerChest{
                float(double(position.x()) / 1024), float(double(position.y()) / 1024),
                float(double(position.z()) / 1024) + 64.f };
            const std::array<float, 3> npcChest{ frame.mPosition[0], frame.mPosition[1], frame.mPosition[2] + 64.f };
            const std::array<float, 3> playerEye{ playerChest[0], playerChest[1], playerChest[2] + 48.f };
            const std::array<float, 3> npcEye{ npcChest[0], npcChest[1], npcChest[2] + 48.f };
            const auto& visibility = collisionScene(player->transform().cell());
            if (dx * dx + dy * dy + dz * dz > reach * reach
                || (!visibility.lineOfSight(playerEye, npcEye) && !visibility.lineOfSight(playerChest, npcChest)))
                return reject("speaker reach or sight");
            if (!prior)
            {
                auto fresh = std::make_unique<DialogueTransaction>(*this);
                prior = fresh.get();
                candidate = std::move(fresh);
            }
            prior->activeDialogues[session->playerId().value()]
                = ActiveDialogue{ request.speaker, request.life, mActorTick + 1 };
            return true;
        }
        if (!world || !world->time().daysPassed || *world->time().daysPassed > INT32_MAX)
            return reject("journal calendar unavailable");
        const MWScript::DialogueState::Stamp journalStamp{int(*world->time().daysPassed),
            int(world->time().month), int(world->time().day)};
        if (!journalStamp.valid()) return reject("journal calendar invalid");
        const auto receipt = std::ranges::find_if(currentState, [&](const auto& story) {
            return story.last.character == session->playerId().value() && story.last.story == request.story;
        });
        if (receipt == currentState.end()) return reject("unowned story");
        if (receipt->dialogueCommand == proposal.commandId().value() && request.revision != receipt->dialogueRevision)
        {
            if (receipt->dialogueRequest != request) return reject("changed replay");
            if (!prior) candidate = std::make_unique<DialogueTransaction>(*this);
            return true; // Terminal disabled sources can acknowledge exact receipts silently.
        }
        const uint64_t callerScope = PersonalScripts::physicalScope(currentState, session->playerId().value());
        const bool townDeparture = hasTownDeparture(session->playerId(), prior);
        const bool speakerDeparted = std::ranges::any_of(currentState, [&](const auto& s) {
            return s.last.character == session->playerId().value() && s.encounterLife
                && !s.encounterReturned && !s.relocation && s.last.sourceReference == request.speaker;
        });
        const bool activeRelocatedSpeaker = receipt->encounterLife
            && receipt->relocation && !receipt->encounterReturned && callerScope != 1
            && receipt->last.sourceReference == request.speaker && receipt->encounterLife == request.life;
        if (speakerDeparted
            || ((receipt->encounterLife || (callerScope != 1 && !townDeparture)) && !activeRelocatedSpeaker))
            return reject("story encounter source disabled");
        if (!validDialogueIntent(request) || !mCombat || !mLife || !mBinding.mNavigatingActor)
            return reject("request or physics unavailable");
        const size_t self = actor(session->playerId());
        if (!mBinding.mCharacters[self] || mCombat->actors[self][8][2] <= 0)
            return reject("character unavailable");
        const auto placement = std::ranges::find(mCombat->npcPlacements, request.speaker);
        if (placement == mCombat->npcPlacements.end())
            return reject("speaker placement");
        const size_t playersCount = playerCount();
        const size_t npc = playersCount + size_t(placement - mCombat->npcPlacements.begin());
        if (hasStoryEncounters()
            && ((npc == playersCount && (mNpcCast || mMeleeTarget))
                || (npc > playersCount && npc - (playersCount + 1) < mCombat->neighborCasts.size()
                    && mCombat->neighborCasts[npc - (playersCount + 1)].has_value())
                || std::ranges::any_of(mProjectiles, [&](const auto& p) {
                    return (p.casterKind == 1 && p.caster == session->playerId().value())
                        || (p.casterKind == 2 && p.caster == request.speaker);
                })
                || std::ranges::any_of(mTimedEffects, [&](const auto& effect) {
                    return (effect.actor == self || effect.actor == npc)
                        && effect.sourceKind != 3 && effect.sourceKind != 5;
                })
                || (mCombat->swings[self] && mCombat->swings[self]->pending())
                || bool(mCombat->playerCasts[self])
                || std::ranges::any_of(mCombat->arrows, [&](const auto& arrow) {
                    return !arrow.terminal && ((arrow.casterKind == 1 && arrow.caster == session->playerId().value())
                        || (arrow.casterKind == 2 && arrow.caster == request.speaker));
                })))
            return reject("encounter dependency busy");
        const auto& life = npc == playersCount ? *mLife : mNeighborLives.at(npc - (playersCount + 1));
        if (life.generation != request.life || life.respawnTick || mCombat->actors[npc][8][2] <= 0)
            return reject("speaker life");
        const auto owner
            = std::ranges::find(mBinding.mContainers, request.speaker, [](const auto& v) { return v.mId.value(); });
        if (owner == mBinding.mContainers.end())
            return reject("speaker inventory");
        const auto* player = players.findPlayer(session->playerId());
        auto frame = npc == playersCount ? mBinding.mNavigatingActor->snapshot()
                              : mBinding.mNavigatingActor->neighborSnapshots().at(npc - (playersCount + 1));
        if (activeRelocatedSpeaker)
        {
            frame.mPosition = receipt->relocation->position;
            frame.mYaw = receipt->relocation->yaw;
        }
        else
        {
            for (const auto& s : currentState)
            {
                if (s.last.character != session->playerId().value()) continue;
                bool matched = false;
                if (s.encounterLife == request.life && !s.encounterReturned && s.relocation
                    && s.last.sourceReference == request.speaker)
                {
                    frame.mPosition = s.relocation->position;
                    frame.mYaw = s.relocation->yaw;
                    matched = true;
                }
                else
                    for (const auto& f : s.foreignStates)
                        if (!f.isContainer && !f.disabled && f.relocation && f.reference == request.speaker)
                        {
                            frame.mPosition = f.relocation->position;
                            frame.mYaw = f.relocation->yaw;
                            matched = true;
                            break;
                        }
                if (matched) break;
            }
        }
        if (!player || !sharesGameplayArea(player->transform().cell(), actorCell(frame)))
            return reject("speaker cell");
        const auto position = player->transform().position();
        const double dx = double(position.x()) / 1024 - frame.mPosition[0],
                     dy = double(position.y()) / 1024 - frame.mPosition[1],
                     dz = double(position.z()) / 1024 - frame.mPosition[2];
        // Stock activation distance is content-owned; client coordinates never authorize access.
        // Client activation measures camera-to-bounds while server coordinates are actor origins;
        // allow combined actor hull radii (~64 units) and check eye-level LOS first so counters/desks don't block talk.
        const double reach = double(interactionReach(session->playerId(), false)) / 1024 + 64.0;
        const std::array<float, 3> playerChest{
            float(double(position.x()) / 1024), float(double(position.y()) / 1024),
            float(double(position.z()) / 1024) + 64.f };
        const std::array<float, 3> npcChest{ frame.mPosition[0], frame.mPosition[1], frame.mPosition[2] + 64.f };
        const std::array<float, 3> playerEye{ playerChest[0], playerChest[1], playerChest[2] + 48.f };
        const std::array<float, 3> npcEye{ npcChest[0], npcChest[1], npcChest[2] + 48.f };
        const auto& visibility = collisionScene(player->transform().cell());
        if (dx * dx + dy * dy + dz * dz > reach * reach
            || (!visibility.lineOfSight(playerEye, npcEye) && !visibility.lineOfSight(playerChest, npcChest)))
            return reject("speaker reach or sight");
        const auto ptr = mRuntime.mContainers.at(size_t(owner - mBinding.mContainers.begin()))->mReference->getPtr();
        if (!ptr.hasLiveReference() || ptr.getType() != ESM::NPC::sRecordId
            || (!ptr.getClass().getScript(ptr).empty()
                && !mRuntime.mStore.get<ESM::Script>().search(ptr.getClass().getScript(ptr))))
            return reject("speaker content");
        struct Resolver final : MWScript::ReferenceResolver
        {
            MWScript::ExecutionContext expected;
            MWWorld::Ptr ptr, player;
            MWWorld::Ptr resolve(const MWScript::ExecutionContext& execution, const ESM::RefId& id, bool) const override
            {
                if (execution != expected || (!id.empty() && id != ptr.getCellRef().getRefId() && id != ESM::RefId::stringRefId("player")))
                    throw std::invalid_argument("Unadmitted dialogue reference");
                return id == ESM::RefId::stringRefId("player") ? player : ptr;
            }
        } resolver;
        MWWorld::ManualRef source(mRuntime.mStore, ptr.getCellRef().getRefId());
        source.getPtr().getCellRef() = ptr.getCellRef();
        auto sourcePose = ptr.getRefData().getPosition();
        std::copy(frame.mPosition.begin(), frame.mPosition.end(), sourcePose.pos);
        sourcePose.rot[2] = frame.mYaw;
        source.getPtr().getRefData().setPosition(sourcePose);
        auto playerPose = mRuntime.mActors[self]->getPtr().getRefData().getPosition();
        playerPose.pos[0] = float(double(position.x()) / 1024);
        playerPose.pos[1] = float(double(position.y()) / 1024);
        playerPose.pos[2] = float(double(position.z()) / 1024);
        mRuntime.mActors[self]->getPtr().getRefData().setPosition(playerPose);
        resolver.ptr = source.getPtr();
        resolver.player = mRuntime.mActors[self]->getPtr();
        const auto& current = prior ? prior->state : *mPersonalScriptState;
        const auto owned = std::ranges::find_if(current, [&](const auto& state) {
            return state.last.character == session->playerId().value() && state.last.story == request.story;
        });
        if (owned == current.end())
            return reject("unowned story");
        std::unique_ptr<DialogueTransaction> fresh;
        if (!prior)
        {
            fresh = std::make_unique<DialogueTransaction>(*this);
            prior = fresh.get();
        }
        const bool replay = std::ranges::any_of(prior->state, [&](const auto& state) {
            return state.last.character == session->playerId().value() && state.last.story == request.story
                && state.dialogueCommand == proposal.commandId().value();
        });
        if (!replay && (prior->invocations >= (hasStoryEncounters() ? 4u : 2u) || std::ranges::any_of(prior->outputs, [&](const auto& output) {
                return output.targetSessionId == proposal.sessionId();
            })))
            return reject("transaction budget");
        const auto instance = std::ranges::find_if(prior->state, [&](const auto& state) {
            return state.last.character == session->playerId().value() && state.last.story == request.story;
        });
        if (instance == prior->state.end())
            return reject("unowned story");
        if (instance->last.invocation == UINT64_MAX || instance->eventCursor == UINT64_MAX)
            return reject("invocation capacity");
        resolver.expected = instance->last;
        ++resolver.expected.invocation;
        resolver.expected.causalEvent = instance->eventCursor + 1;
        resolver.expected.sourceReference = request.speaker;
        resolver.expected.sourceLife = request.life;
        auto stats = loadCombatStats(mRuntime.mStore, mCombat->actors[self], mTimedEffects, self,
            CombatPlayerCount{playersCount});
        const auto& playerBody = *resolver.player.get<ESM::NPC>()->mBase;
        stats.setLevel(playerBody.mNpdt.mLevel);
        stats.setReputation(playerBody.mNpdt.mReputation);
        stats.setBounty(mCombat->players[self].bounty);
        stats.setDrawState(static_cast<MWMechanics::DrawState>(mCombat->players[self].drawState));
        for (const auto& condition : mCombat->conditions)
            if (condition.actor == self)
            {
                const auto* spell = spellBySource(mRuntime.mStore, condition.source);
                if (!spell) return reject("character condition content");
                stats.getSpells().add(spell, false);
            }
        for (const auto& faction : mCombat->players[self].factions)
        {
            stats.joinFaction(faction.id);
            stats.setFactionRank(faction.id, faction.rank, mRuntime.mStore);
            if (faction.expelled) stats.expell(faction.id, false);
        }
        const auto engineCell = mBinding.mEngineCells.find(player->transform().cell());
        if (engineCell == mBinding.mEngineCells.end())
            return reject("speaker cell content");
        ESM::Cell fallbackExteriorCell;
        fallbackExteriorCell.blank();
        if (const auto* ext = engineCell->second.getIf<ESM::ESM3ExteriorCellRefId>())
        {
            fallbackExteriorCell.mData.mX = ext->getX();
            fallbackExteriorCell.mData.mY = ext->getY();
            fallbackExteriorCell.mId = engineCell->second;
        }
        const auto* cellRecord = mRuntime.mStore.get<ESM::Cell>().search(engineCell->second);
        const MWWorld::Cell cell(cellRecord ? *cellRecord : fallbackExteriorCell);
        std::optional<std::string_view> customClassName;
        if (const auto* custom = std::get_if<CustomClassDefinition>(&*mBinding.mCharacters[self]->characterClass()))
            customClassName = custom->name;
        auto speakerStats = loadCombatStats(mRuntime.mStore, mCombat->actors[npc], mTimedEffects, npc);
        const auto& speakerBase = *ptr.get<ESM::NPC>()->mBase;
        speakerStats.setLevel(speakerBase.mNpdt.mLevel);
        speakerStats.setReputation(speakerBase.mNpdt.mReputation);
        PersonalScripts::SpeakerAiContext speakerAiCtx;
        speakerAiCtx.hello = speakerBase.mAiData.mHello;
        speakerAiCtx.fight = speakerBase.mAiData.mFight;
        speakerAiCtx.flee = speakerBase.mAiData.mFlee;
        speakerAiCtx.alarm = speakerBase.mAiData.mAlarm;
        int effectiveSpeakerBaseDisp = speakerBase.mNpdt.mDisposition;
        if (npc >= playersCount && npc - playersCount < mCombat->actorAi.size())
        {
            const auto& ai = mCombat->actorAi[npc - playersCount];
            speakerAiCtx.hello = effectiveHello(ai);
            speakerAiCtx.fight = effectiveFight(ai, session->playerId().value());
            speakerAiCtx.flee = effectiveFlee(ai);
            speakerAiCtx.alarm = effectiveAlarm(ai);
            speakerAiCtx.attacked = ai.attacked;
            speakerAiCtx.combatTargetIsPlayer = (ai.combatTargetKind == 1 && ai.combatTarget == session->playerId().value());
            if (ai.combatTargetKind == 2 && ai.combatTarget)
                if (const auto tc = std::ranges::find(mBinding.mContainers, ai.combatTarget,
                        [](const auto& c) { return c.mId.value(); });
                    tc != mBinding.mContainers.end())
                    speakerAiCtx.combatTargetRecord = tc->mBase;
            const auto* pp = ai.findPlayer(session->playerId().value());
            if (pp)
                effectiveSpeakerBaseDisp = std::clamp(effectiveSpeakerBaseDisp + pp->dispositionDelta + pp->tempDisposition, 0, 100);
            speakerStats.setAlarmed(mCombat->players[self].bounty > 0
                && ((mCombat->players[self].activeArrest
                        && mCombat->players[self].activeArrest->guardPlacement == request.speaker)
                    || (pp && (pp->alarmed || pp->pursuing))));
            speakerStats.setAttacked(ai.attacked);
            speakerAiCtx.shouldAttack = speakerAiCtx.fight >= 100
                || (pp && pp->attackedBy)
                || std::ranges::any_of(mCombat->players[self].engagements,
                    [&](const auto& e) { return e.witness == request.speaker; });
        }
        speakerStats.setAiSetting(MWMechanics::AiSetting::Hello, speakerAiCtx.hello);
        speakerStats.setAiSetting(MWMechanics::AiSetting::Fight, speakerAiCtx.fight);
        speakerStats.setAiSetting(MWMechanics::AiSetting::Flee, speakerAiCtx.flee);
        speakerStats.setAiSetting(MWMechanics::AiSetting::Alarm, speakerAiCtx.alarm);
        // PersonalScripts restores the story-owned base into this detached
        // snapshot. Public combat/Charm and NPC crime reactions keep their writer.
        speakerStats.setBaseDisposition(effectiveSpeakerBaseDisp);
        speakerStats.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::Charm),
            MWMechanics::EffectParam(committedDisposition(mRuntime.mStore,
                ptr.getCellRef().getRefId(), mTimedEffects, npc,
                (npc >= playersCount && npc - playersCount < mCombat->actorAi.size())
                    ? &mCombat->actorAi[npc - playersCount] : nullptr).charm));
        std::vector<PersonalScripts::ItemBalance> playerInventory;
        std::optional<std::span<const PersonalScripts::ItemBalance>> stagedPlayerInventory;
        std::vector<std::vector<PersonalScripts::ItemBalance>> partyPlayerInventories(playersCount);
        std::vector<std::optional<MWMechanics::NpcStats>> partyPlayerStats(playersCount);
        std::vector<std::optional<std::string_view>> partyCustomClasses(playersCount);
        std::vector<PersonalScripts::ParticipantContext> partyParticipants;
        {
            for (size_t i = 0; i < prior->state.size(); ++i)
            {
                const auto& s = prior->state[i];
                if (s.last.story != request.story || !s.party.partyId || s.party.suspended) continue;
                const bool online = std::ranges::any_of(players.activeSessions(), [&](const auto& sess) {
                    return sess.playerId().value() == s.last.character;
                });
                if (!online)
                {
                    auto disconnected = mBinding.mPersonalScripts->preparePartyDisconnect(
                        prior->state, request.story, s.last.character);
                    if (disconnected.result.outcome != SharedWorldScript::Outcome::Committed
                        || !disconnected.result.executed)
                        return reject(disconnected.result.diagnostic.c_str());
                    prior->state = std::move(disconnected.state);
                }
            }
        }
        {
            try
            {
                playerInventory = extractPersonalPlayerItems(mRuntime.installedValues(self), mRuntime.mStore,
                    prior->itemTransfers, session->playerId().value());
                stagedPlayerInventory = std::span<const PersonalScripts::ItemBalance>(playerInventory);
                {
                    for (size_t pIdx = 0; pIdx < playersCount; ++pIdx)
                    {
                        if (!mBinding.mCharacters[pIdx]) continue;
                        if (const auto* peerEntity = players.findPlayer(mBinding.mPlayers[pIdx]))
                        {
                            auto peerPose = mRuntime.mActors[pIdx]->getPtr().getRefData().getPosition();
                            const auto pp = peerEntity->transform().position();
                            peerPose.pos[0] = float(double(pp.x()) / 1024);
                            peerPose.pos[1] = float(double(pp.y()) / 1024);
                            peerPose.pos[2] = float(double(pp.z()) / 1024);
                            mRuntime.mActors[pIdx]->getPtr().getRefData().setPosition(peerPose);
                        }
                        partyPlayerInventories[pIdx] = extractPersonalPlayerItems(mRuntime.installedValues(pIdx),
                            mRuntime.mStore, prior->itemTransfers, mBinding.mPlayers[pIdx].value());
                        auto pStats = loadCombatStats(mRuntime.mStore, mCombat->actors[pIdx], mTimedEffects, pIdx,
                            CombatPlayerCount{playersCount});
                        const auto& peerBody = *mRuntime.mActors[pIdx]->getPtr().get<ESM::NPC>()->mBase;
                        pStats.setLevel(peerBody.mNpdt.mLevel);
                        pStats.setReputation(peerBody.mNpdt.mReputation);
                        pStats.setBounty(mCombat->players[pIdx].bounty);
                        pStats.setDrawState(static_cast<MWMechanics::DrawState>(mCombat->players[pIdx].drawState));
                        for (const auto& condition : mCombat->conditions)
                            if (condition.actor == pIdx)
                                if (const auto* spell = spellBySource(mRuntime.mStore, condition.source))
                                    pStats.getSpells().add(spell, false);
                        for (const auto& faction : mCombat->players[pIdx].factions)
                        {
                            pStats.joinFaction(faction.id);
                            pStats.setFactionRank(faction.id, faction.rank, mRuntime.mStore);
                            if (faction.expelled) pStats.expell(faction.id, false);
                        }
                        partyPlayerStats[pIdx].emplace(std::move(pStats));
                        if (const auto* custom = std::get_if<CustomClassDefinition>(&*mBinding.mCharacters[pIdx]->characterClass()))
                            partyCustomClasses[pIdx] = custom->name;
                        std::optional<int> pClothing;
                        if (const auto* pInvStore = mRuntime.inventoryStorage(pIdx))
                            pClothing = MWDialogue::Filter::clothingModifier(*pInvStore);
                        partyParticipants.push_back({mBinding.mPlayers[pIdx].value(), &*partyPlayerStats[pIdx],
                            partyCustomClasses[pIdx],
                            std::span<const PersonalScripts::ItemBalance>(partyPlayerInventories[pIdx]),
                            mRuntime.mActors[pIdx]->getPtr(), pClothing});
                    }
                }
            }
            catch (const std::exception& error)
            {
                return reject(error.what());
            }
        }
        std::optional<int> clothingModifier;
        if (mBinding.mPersonalScripts->stockDialogue())
            if (const auto* inventory = mRuntime.inventoryStorage(self))
                clothingModifier = MWDialogue::Filter::clothingModifier(*inventory);
        const std::vector<ESM::Global> calendarGlobals = canonicalCalendarGlobals(world);
        std::vector<ESM::Global> readOnlyGlobals = calendarGlobals;
        const auto buildStockReadOnlyGlobals = [&](const PersonalScripts::State& st, uint64_t charId, int bounty,
            int playerGold, bool includeGreetings, std::vector<ESM::Global>& out, const char*& errReason) -> bool {
            out = calendarGlobals;
            const auto& definitions = mBinding.mPersonalScripts->definitions();
            const auto definition = std::ranges::find_if(definitions, [&](const auto& value) {
                return value.character == charId && value.story == StockDialogueStory;
            });
            if (definition == definitions.end())
            {
                errReason = "town definition unavailable";
                return false;
            }
            const auto* discGmst = mRuntime.mStore.get<ESM::GameSetting>().search("fCrimeGoldDiscountMult");
            const auto* turnGmst = mRuntime.mStore.get<ESM::GameSetting>().search("fCrimeGoldTurnInMult");
            const float discountMult = discGmst ? discGmst->mValue.getFloat() : 0.5f;
            const float turnInMult = turnGmst ? turnGmst->mValue.getFloat() : 0.5f;
            int crimeDiscount = static_cast<int>(bounty * discountMult);
            int crimeTurnIn = static_cast<int>(bounty * turnInMult);
            if (bounty > 0)
            {
                crimeDiscount = std::max(1, crimeDiscount);
                crimeTurnIn = std::max(1, crimeTurnIn);
            }
            // Unconditionally expose the 5 engine crime globals so Guard/Thieves Guild
            // result scripts (e.g. `Player->RemoveItem Gold_001 CrimeGoldTurnIn`) always resolve.
            const auto addCrimeGlobal = [&](const char* name, ESM::VarType vt, int val) {
                const auto gid = ESM::RefId::stringRefId(name);
                if (std::ranges::find(out, gid, &ESM::Global::mId) != out.end()) return;
                ESM::Global g;
                if (const auto* existing = mRuntime.mStore.get<ESM::Global>().search(gid))
                    g = *existing;
                else
                {
                    g.blank();
                    g.mId = gid;
                    g.mValue.setType(vt);
                }
                g.mValue.setInteger(val);
                if (out.size() < 1024) out.push_back(std::move(g));
            };
            addCrimeGlobal("PCHasCrimeGold", ESM::VT_Short, (bounty <= playerGold) ? 1 : 0);
            addCrimeGlobal("CrimeGoldDiscount", ESM::VT_Long, crimeDiscount);
            addCrimeGlobal("PCHasGoldDiscount", ESM::VT_Short, (crimeDiscount <= playerGold) ? 1 : 0);
            addCrimeGlobal("CrimeGoldTurnIn", ESM::VT_Long, crimeTurnIn);
            addCrimeGlobal("PCHasTurnIn", ESM::VT_Short, (crimeTurnIn <= playerGold) ? 1 : 0);
            const auto findStoryGlobal = [&](const ESM::RefId& id) -> const ESM::Global* {
                for (const auto& peer : st)
                {
                    if (peer.last.character != charId || peer.last.story == StockDialogueStory)
                        continue;
                    const auto g = std::ranges::find(peer.runtime.runtime.globals, id, &ESM::Global::mId);
                    if (g != peer.runtime.runtime.globals.end())
                        return &*g;
                }
                return nullptr;
            };
            for (const auto& record : definition->dialogues)
            {
                if (record.mType != ESM::Dialogue::Greeting && record.mType != ESM::Dialogue::Topic) continue;
                if (record.mType == ESM::Dialogue::Greeting && !includeGreetings) continue;
                for (const auto& info : record.mInfo)
                {
                    if (!MWDialogue::Filter::matchesActor(resolver.ptr, info)) continue;
                    for (const auto& select : info.mSelects)
                    {
                        if (select.mFunction != ESM::DialogueCondition::Function_Global) continue;
                        const auto id = ESM::RefId::stringRefId(select.mVariable);
                        if (std::ranges::find(out, id, &ESM::Global::mId) != out.end()) continue;
                        const auto* global = mRuntime.mStore.get<ESM::Global>().search(id);
                        if (!global) continue;
                        if (out.size() == 1024)
                        {
                            errReason = "town global read budget";
                            return false;
                        }
                        auto value = *global;
                        if (const auto* ownedGlobal = findStoryGlobal(id))
                            value = *ownedGlobal;
                        else if (id == "pchascrimegold")
                            value.mValue.setInteger((bounty <= playerGold) ? 1 : 0);
                        else if (id == "pchasgolddiscount")
                            value.mValue.setInteger((crimeDiscount <= playerGold) ? 1 : 0);
                        else if (id == "crimegolddiscount")
                            value.mValue.setInteger(crimeDiscount);
                        else if (id == "crimegoldturnin")
                            value.mValue.setInteger(crimeTurnIn);
                        else if (id == "pchasturnin")
                            value.mValue.setInteger((crimeTurnIn <= playerGold) ? 1 : 0);
                        else if (id == "chargenstate")
                            value.mValue.setInteger(-1);
                        if (value.mValue.getType() == ESM::VT_Float && !std::isfinite(value.mValue.getFloat()))
                        {
                            errReason = "town global is nonfinite";
                            return false;
                        }
                        out.push_back(std::move(value));
                    }
                }
            }
            return true;
        };
        if (mBinding.mPersonalScripts->stockDialogue(request.story))
        {
            if (mBinding.mSharedScript)
                return reject("town global writer unavailable");
            const auto* inventory = mRuntime.inventoryStorage(self);
            if (!inventory) return reject("character equipment unavailable");
            clothingModifier = MWDialogue::Filter::clothingModifier(*inventory);
            const char* errReason = nullptr;
            if (!buildStockReadOnlyGlobals(prior->state, session->playerId().value(), stats.getBounty(),
                    inventory->count(MWWorld::ContainerStore::sGoldId), request.topic == StockDialogueGreeting,
                    readOnlyGlobals, errReason))
                return reject(errReason ? errReason : "town globals unavailable");
        }
        std::vector<PersonalScripts::ForeignTarget> foreignTargets;
        std::vector<std::vector<PersonalScripts::ItemBalance>> foreignItemStorage;
        {
            const auto& definitions = mBinding.mPersonalScripts->definitions();
            const auto defIt = std::ranges::find_if(definitions, [&](const auto& d) {
                return d.character == session->playerId().value() && d.story == request.story;
            });
            const auto& admittedForeign = (defIt != definitions.end() && defIt->script)
                ? defIt->script->foreignTargets() : std::vector<ESM::RefId>{};
            const auto neighborFrames = mBinding.mNavigatingActor->neighborSnapshots();
            std::vector<ESM::RefId> seenRecords;
            const auto addForeign = [&](const InventoryContainerBinding& c, std::optional<size_t> containerIdx) {
                if (foreignTargets.size() >= PersonalScripts::MaximumForeignTargetsPerStory) return;
                if (c.mId.value() == request.speaker) return;
                const bool isCont = mRuntime.mStore.get<ESM::Container>().search(c.mBase) != nullptr;
                const bool isNpc = !isCont && mRuntime.mStore.get<ESM::NPC>().search(c.mBase) != nullptr;
                if (!isCont && !isNpc) return;
                const bool explicitlyAdmitted = std::ranges::find(admittedForeign, c.mBase) != admittedForeign.end();
                if (!explicitlyAdmitted && c.mCell != player->transform().cell()) return;
                if (std::ranges::find(seenRecords, c.mBase) != seenRecords.end()) return;
                seenRecords.push_back(c.mBase);
                PersonalScripts::ForeignTarget ft;
                ft.reference = c.mId.value();
                ft.record = c.mBase;
                ft.isContainer = isCont;
                ft.position.pos[0] = float(double(c.mPosition.x()) / 1024);
                ft.position.pos[1] = float(double(c.mPosition.y()) / 1024);
                ft.position.pos[2] = float(double(c.mPosition.z()) / 1024);
                if (isNpc)
                {
                    const auto placeIt = std::ranges::find(mCombat->npcPlacements, c.mId.value());
                    if (placeIt != mCombat->npcPlacements.end())
                    {
                        const size_t k = size_t(placeIt - mCombat->npcPlacements.begin());
                        const auto& nLife = k == 0 ? *mLife : mNeighborLives.at(k - 1);
                        ft.life = nLife.generation;
                        ft.living = !nLife.respawnTick && mCombat->actors.at(playersCount + k)[8][2] > 0;
                        const auto nFrame = k == 0 ? mBinding.mNavigatingActor->snapshot() : neighborFrames.at(k - 1);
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
                foreignItemStorage.push_back(std::move(items));
                foreignTargets.push_back(ft);
            };
            for (size_t ci = 0; ci < mBinding.mContainers.size(); ++ci)
                addForeign(mBinding.mContainers[ci], ci);
            for (const auto& act : mBinding.mScriptedActivations)
                addForeign(act, std::nullopt);
            for (size_t fi = 0; fi < foreignTargets.size(); ++fi)
                foreignTargets[fi].initialItems = foreignItemStorage[fi];
        }
        const auto deathCounts = currentDeathCounts(
            mCombat ? &*mCombat : nullptr, mLife ? &*mLife : nullptr, mNeighborLives);
        std::optional<int> weatherScriptId;
        if (cell.isExterior() || cell.isQuasiExterior())
        {
            int resolvedWeather = 0;
            if (!cell.getRegion().empty())
                if (const auto regionId = WeatherRegionId::fromValue(MWWorld::environmentRecordId(cell.getRegion())))
                    if (const auto* regionWeather = world->findWeather(*regionId))
                        for (size_t wi = 0; wi < MWWorld::WeatherNames.size(); ++wi)
                            if (regionWeather->currentWeather.value()
                                == MWWorld::environmentRecordId(ESM::RefId::stringRefId(MWWorld::WeatherNames[wi])))
                            {
                                resolvedWeather = static_cast<int>(wi);
                                break;
                            }
            weatherScriptId = resolvedWeather;
        }
        auto prepared = mBinding.mPersonalScripts->prepareIntent(prior->state, session->playerId().value(),
            proposal.commandId().value(), request, cell.getCellName(mRuntime.mStore), mRuntime.mStore, resolver,
            PersonalScripts::MaximumInvocationsPerTransaction - prior->invocations, &stats, customClassName, &speakerStats,
            journalStamp, stagedPlayerInventory, partyParticipants, clothingModifier, readOnlyGlobals, foreignTargets,
            deathCounts, weatherScriptId, true, speakerAiCtx);
        if (prepared.result.outcome != SharedWorldScript::Outcome::Committed)
            return reject(prepared.result.diagnostic.c_str());
        if (prepared.result.executed && !prepared.itemTransfers.empty())
        {
            try
            {
                EquipmentSessionValues testValues;
                std::ignore = stagedWeaponCore({}, nullptr, {}, nullptr, {}, &testValues);
                auto combined = prior->itemTransfers;
                combined.insert(combined.end(), prepared.itemTransfers.begin(), prepared.itemTransfers.end());
                const auto owners = stagePersonalItemTransfers(
                    testValues, mRuntime.mStore, mBinding.mPlayers, combined, mRuntime.mScriptLocals);
                for (const size_t idx : owners)
                    testValues.mActors[idx].validate(
                        mRuntime.mStore, testValues.mActors[idx].mActor, mRuntime.mScriptLocals.get());
            }
            catch (const std::exception& error)
            {
                return reject(error.what());
            }
        }
        if (prepared.result.executed)
        {
            auto& story = *std::ranges::find_if(prepared.state, [&](const auto& value) {
                return value.last.character == session->playerId().value() && value.last.story == request.story;
            });
            if (story.activity && story.activity->actorImage.empty())
            {
                if (mCombat->knockedDown[npc] || mCombat->hitRecoveryTicks[npc]
                    || hasParalysis(mTimedEffects, npc)
                    || std::ranges::any_of(mTimedEffects, [&](const auto& effect) {
                        return effect.actor == npc && effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Levitate))
                            && effect.magnitude > 0;
                    }))
                    return reject("activity source effects/recovery unavailable");
                const auto& settings = mRuntime.mStore.get<ESM::GameSetting>();
                const auto setting = [&](const char* name) { return settings.find(name)->mValue.getFloat(); };
                const auto magnitude = [&](ESM::RefId effect) {
                    const auto value = speakerStats.getMagicEffects().get(MWMechanics::EffectKey(effect));
                    return value ? value->getMagnitude() : 0.f;
                };
                const float weight = std::max(0.f, mRuntime.storage(playersCount + size_t(owner - mBinding.mContainers.begin())).getWeight()
                    - magnitude(ESM::MagicEffect::Feather) + magnitude(ESM::MagicEffect::Burden));
                const float encumbrance = MWClass::normalizedEncumbrance(weight,
                    speakerStats.getAttribute(ESM::Attribute::Strength).getModified() * setting("fEncumbranceStrMult"));
                if (encumbrance > 1.f) return reject("activity source overencumbered");
                story.activity->walkSpeed = MWClass::npcWalkSpeed(speakerStats.getAttribute(ESM::Attribute::Speed).getModified(),
                    encumbrance, setting("fMinWalkSpeed"), setting("fMaxWalkSpeed"), setting("fEncumberedMoveEffect"));
                story.activity->actorImage = mBinding.mNavigatingActor->forActor(request.speaker).selectedImage();
                story.activity->validate();
                for (auto& other : prepared.state)
                    if (other.last.story == request.story && other.activity && other.activity->actorImage.empty())
                    {
                        other.activity->walkSpeed = story.activity->walkSpeed;
                        other.activity->actorImage = story.activity->actorImage;
                        other.activity->validate();
                    }
            }
            for (auto& st : prepared.state)
            {
                if (st.last.story != request.story) continue;
                for (auto& foreign : st.foreignStates)
                {
                    if (foreign.isContainer || !foreign.activity || !foreign.activity->actorImage.empty()) continue;
                    const auto fOwner = std::ranges::find(mBinding.mContainers, foreign.reference,
                        [](const auto& c) { return c.mId.value(); });
                    const auto fPlace = std::ranges::find(mCombat->npcPlacements, foreign.reference);
                    if (fOwner == mBinding.mContainers.end() || fPlace == mCombat->npcPlacements.end()) continue;
                    const size_t fNpcIdx = playersCount + size_t(fPlace - mCombat->npcPlacements.begin());
                    const auto fStats = loadCombatStats(mRuntime.mStore, mCombat->actors.at(fNpcIdx), mTimedEffects, fNpcIdx);
                    const auto& settings = mRuntime.mStore.get<ESM::GameSetting>();
                    const auto setting = [&](const char* name) { return settings.find(name)->mValue.getFloat(); };
                    const float fWeight = std::max(0.f, mRuntime.storage(playersCount + size_t(fOwner - mBinding.mContainers.begin())).getWeight());
                    const float fEnc = MWClass::normalizedEncumbrance(fWeight,
                        fStats.getAttribute(ESM::Attribute::Strength).getModified() * setting("fEncumbranceStrMult"));
                    if (fEnc > 1.f) continue;
                    foreign.activity->walkSpeed = MWClass::npcWalkSpeed(fStats.getAttribute(ESM::Attribute::Speed).getModified(),
                        fEnc, setting("fMinWalkSpeed"), setting("fMaxWalkSpeed"), setting("fEncumberedMoveEffect"));
                    foreign.activity->actorImage = mBinding.mNavigatingActor->forActor(foreign.reference).selectedImage();
                    foreign.activity->validate();
                }
            }
        }
        if (prepared.result.executed)
            if (const auto* pose = PersonalScripts::relocation(prepared.state, session->playerId().value()))
            {
                bool clear = false;
                std::vector<uint64_t> hidden;
                const uint64_t selfScope = PersonalScripts::physicalScope(prepared.state, session->playerId().value());
                for (size_t i = 0; i < playersCount; ++i)
                    if (i != self && mBinding.mNavigatingActor->hasPlayer(PlayerHullBase + i)
                        && (!true
                            || PersonalScripts::physicalScope(prepared.state, mBinding.mPlayers[i].value()) != selfScope))
                        hidden.push_back(PlayerHullBase + i);
                mBinding.mNavigatingActor->withHiddenActors(hidden, [&] {
                    clear = mBinding.mNavigatingActor->actorPoseClear(request.speaker, pose->position, pose->yaw);
                });
                if (!clear) return reject("relocated source overlaps scoped geometry/body");
            }
        if (prepared.result.executed)
        {
            const auto priorState = prior->state;
            prior->state = std::move(prepared.state);
            prior->stateModified = true;
            prior->activeDialogues[session->playerId().value()]
                = ActiveDialogue{ request.speaker, request.life, mActorTick + 1 };
            prior->invocations += prepared.invocations;
            prior->itemTransfers.insert(prior->itemTransfers.end(),
                prepared.itemTransfers.begin(), prepared.itemTransfers.end());
            prior->worldAiMutations.insert(prior->worldAiMutations.end(),
                prepared.worldAiMutations.begin(), prepared.worldAiMutations.end());
            // Ensure closest prison cell & "stolen_goods" evidence chest are admitted before
            // prepareNativeTick runs PayFine confiscation or GoToJail teleportation.
            const bool needsPrisonCell = std::ranges::any_of(prepared.worldAiMutations, [](const auto& m) {
                return m.kind == PersonalScripts::WorldAiMutation::Kind::PayFine
                    || m.kind == PersonalScripts::WorldAiMutation::Kind::GoToJail;
            });
            if (needsPrisonCell && mBinding.mPrisonMarker && player)
            {
                if (const auto dest = mBinding.mPrisonMarker(player->transform()))
                    if (!worldDomain(dest->marker.cell()))
                        admitCellNeighborhood(dest->marker.cell());
            }
            const auto buildSpeakerTopicsFor = [&](uint64_t charId, size_t actorIdx,
                const MWMechanics::NpcStats& charStats, std::optional<std::string_view> charCustomClass,
                MWWorld::Ptr charPtr, std::optional<int> charClothing)
                -> std::optional<std::vector<DialogueAvailableTopic>> {
                try
                {
                    auto postInv = extractPersonalPlayerItems(mRuntime.installedValues(actorIdx), mRuntime.mStore,
                        prior->itemTransfers, charId);
                    int postGold = 0;
                    for (const auto& bal : postInv)
                        if (bal.item == MWWorld::ContainerStore::sGoldId)
                            postGold += bal.count;
                    std::vector<ESM::Global> postStockGlobals;
                    if (mBinding.mPersonalScripts->stockDialogue() && !mBinding.mSharedScript)
                    {
                        const char* ignoredErr = nullptr;
                        if (!buildStockReadOnlyGlobals(prior->state, charId, charStats.getBounty(), postGold, false,
                                postStockGlobals, ignoredErr))
                            postStockGlobals = calendarGlobals;
                    }
                    auto computed = mBinding.mPersonalScripts->computeSpeakerTopics(prior->state, charId,
                        request.speaker, request.life, resolver.ptr, charPtr, cell.getCellName(mRuntime.mStore),
                        mRuntime.mStore, &charStats, charCustomClass, &speakerStats,
                        std::span<const PersonalScripts::ItemBalance>(postInv), charClothing,
                        calendarGlobals, postStockGlobals, deathCounts, weatherScriptId, true, speakerAiCtx);
                    return computed;
                }
                catch (const std::exception&)
                {
                    return std::nullopt;
                }
            };
            const auto fitWireSpeakerTopics = [&](const PersonalScripts::Instance& st,
                ReliablePersonalDialogue& out) {
                if (!out.speakerTopics)
                    return;
                auto probe = PersonalScripts::view(st, out.targetSessionId, out.targetSessionGeneration,
                    ServerTick::initial(), CanonicalRevision::initial());
                probe.response = out.response;
                probe.messages = out.messages;
                probe.goodbye = out.goodbye;
                probe.speakerTopics = out.speakerTopics;
                const auto fits = [&]() {
                    const auto bytes = encodeReliablePersonalDialogue(probe);
                    return !bytes.empty() && bytes.size() + 256 <= MaximumPersonalDialogueBytes;
                };
                while (!fits() && !probe.speakerTopics->empty())
                    probe.speakerTopics->pop_back();
                if (!fits())
                    out.speakerTopics.reset();
                else
                    out.speakerTopics = std::move(probe.speakerTopics);
            };
            const std::string callerResponse = std::move(prepared.response);
            const std::vector<std::string> callerMessages = std::move(prepared.result.presentation);
            const bool callerGoodbye = prepared.goodbye;
            ReliablePersonalDialogue output{ proposal.sessionId(), proposal.sessionGeneration(), ServerTick::initial(),
                CanonicalRevision::initial() };
            output.story = request.story;
            output.revision = request.revision + 1;
            output.response = callerResponse;
            output.messages = callerMessages;
            output.goodbye = callerGoodbye;
            const bool arrestEnding = std::ranges::any_of(prepared.worldAiMutations, [](const auto& m) {
                return m.kind == PersonalScripts::WorldAiMutation::Kind::PayFine
                    || m.kind == PersonalScripts::WorldAiMutation::Kind::PayFineThief
                    || m.kind == PersonalScripts::WorldAiMutation::Kind::GoToJail
                    || m.kind == PersonalScripts::WorldAiMutation::Kind::StartCombat;
            });
            output.lockMovement = mCombat->players[self].activeArrest.has_value() && !arrestEnding && !callerGoodbye;
            output.speakerDisposition = MWMechanics::derivedDisposition(
                speakerBase, speakerStats, playerBody, stats, mRuntime.mStore.get<ESM::GameSetting>(),
                [&](const ESM::RefId& from, const ESM::RefId& to) {
                    const auto* f = mRuntime.mStore.get<ESM::Faction>().search(from);
                    if (!f) return 0;
                    const auto it = f->mReactions.find(to);
                    return it == f->mReactions.end() ? 0 : it->second;
                });
            output.speakerTopics = buildSpeakerTopicsFor(session->playerId().value(), self, stats, customClassName,
                resolver.player, clothingModifier);
            if (const auto callerIt = std::ranges::find_if(prior->state, [&](const auto& s) {
                    return s.last.character == session->playerId().value() && s.last.story == request.story;
                }); callerIt != prior->state.end())
                fitWireSpeakerTopics(*callerIt, output);
            prior->outputs.push_back(std::move(output));
            {
                for (size_t i = 0; i < prior->state.size(); ++i)
                {
                    if (prior->state[i].last.character == session->playerId().value()
                        || prior->state[i].last.story != request.story
                        || prior->state[i].dialogueRevision == priorState[i].dialogueRevision)
                        continue;
                    const auto peerSession = std::ranges::find_if(players.activeSessions(), [&](const auto& s) {
                        return s.playerId().value() == prior->state[i].last.character;
                    });
                    if (peerSession != players.activeSessions().end())
                    {
                        ReliablePersonalDialogue peerOutput{peerSession->sessionId(), peerSession->sessionGeneration(),
                            ServerTick::initial(), CanonicalRevision::initial()};
                        peerOutput.story = request.story;
                        peerOutput.revision = prior->state[i].dialogueRevision;
                        const auto ownOut = std::ranges::find(prepared.peerOutputs,
                            prior->state[i].last.character, &PersonalScripts::Prepared::PeerOutput::character);
                        if (ownOut != prepared.peerOutputs.end())
                        {
                            peerOutput.response = ownOut->response;
                            peerOutput.messages = ownOut->messages;
                            peerOutput.goodbye = ownOut->goodbye;
                        }
                        else
                        {
                            peerOutput.response = callerResponse;
                            peerOutput.messages = callerMessages;
                            peerOutput.goodbye = callerGoodbye;
                        }
                        const auto peerCtx = std::ranges::find(partyParticipants, prior->state[i].last.character,
                            &PersonalScripts::ParticipantContext::character);
                        if (peerCtx != partyParticipants.end() && peerCtx->playerStats)
                        {
                            const size_t peerActorIdx = actor(peerSession->playerId());
                            peerOutput.speakerTopics = buildSpeakerTopicsFor(prior->state[i].last.character,
                                peerActorIdx, *peerCtx->playerStats, peerCtx->customClassName, peerCtx->playerPtr,
                                peerCtx->clothingModifier);
                            fitWireSpeakerTopics(prior->state[i], peerOutput);
                        }
                        prior->outputs.push_back(std::move(peerOutput));
                    }
                }
            }
        }
        if (fresh)
            candidate = std::move(fresh);
        return true;
    }

    bool InventoryService::appendPartyCommand(const CanonicalServerState& players,
        const ServerCommandProposal& proposal, std::unique_ptr<PreparedNativeInventory>& candidate)
    {
        const auto reject = [&](const char* reason) {
            std::fprintf(stderr, "native party rejected: command=%llu reason=%.256s\n",
                static_cast<unsigned long long>(proposal.commandId().value()), reason);
            return false;
        };
        if (!hasPersonalDialogue() || !mPersonalScriptState || mRuntime.mFailedClosed || inventoryImage().empty())
            return reject("authority unavailable");
        auto* prior = dynamic_cast<DialogueTransaction*>(candidate.get());
        if (candidate && (!prior || &prior->service != this || prior->beforeGeneration != mActorImageGeneration))
            return reject("transaction unavailable");
        if (prior && prior->partyCommands >= 8)
            return reject("party command tick budget");
        const auto* payload = std::get_if<PartyCommandProposal>(&proposal.payload());
        const auto* session = players.findActiveSession(proposal.sessionId());
        if (!payload || !session || session->sessionGeneration() != proposal.sessionGeneration())
            return reject("authentication");
        const auto& intent = payload->command.intent;
        if (!validPartyIntent(intent))
            return reject("invalid party intent");
        const size_t self = actor(session->playerId());
        if (!mBinding.mCharacters[self])
            return reject("character unavailable");
        const uint64_t caller = session->playerId().value();
        auto working = prior ? prior->state : *mPersonalScriptState;
        const auto isOnline = [&](uint64_t character) {
            return std::ranges::any_of(players.activeSessions(), [&](const auto& s) {
                return s.playerId().value() == character;
            });
        };
        // Suspend any offline party member on this story first so leadership and
        // resumption checks always reflect live session membership.
        for (size_t i = 0; i < working.size(); ++i)
        {
            const auto& s = working[i];
            if (s.last.story != intent.story || !s.party.partyId || s.party.suspended) continue;
            if (!isOnline(s.last.character))
            {
                auto disconnected = mBinding.mPersonalScripts->preparePartyDisconnect(
                    working, intent.story, s.last.character);
                if (disconnected.result.outcome != SharedWorldScript::Outcome::Committed
                    || !disconnected.result.executed)
                    return reject(disconnected.result.diagnostic.c_str());
                working = std::move(disconnected.state);
            }
        }
        PersonalScripts::Prepared prepared;
        switch (intent.kind)
        {
            case PartyCommandKind::Enroll:
            {
                if (intent.controller == caller && intent.targetPlayer == caller)
                {
                    prepared = mBinding.mPersonalScripts->preparePartyEnroll(
                        working, intent.story, intent.partyId, caller, caller, false);
                }
                else if (intent.targetPlayer == caller && intent.controller != caller)
                {
                    if (!isOnline(intent.controller))
                        return reject("party controller offline");
                    const auto ctrlIt = std::ranges::find_if(working, [&](const auto& s) {
                        return s.last.story == intent.story && s.last.character == intent.controller
                            && s.party.partyId == intent.partyId && s.party.controller == intent.controller
                            && !s.party.suspended && !s.party.helper;
                    });
                    if (ctrlIt == working.end())
                        return reject("target party does not exist or controller inactive");
                    prepared = mBinding.mPersonalScripts->preparePartyEnroll(
                        working, intent.story, intent.partyId, intent.controller, caller, intent.helper);
                }
                else
                    return reject("enrollment requires self creation or opt-in join");
                break;
            }
            case PartyCommandKind::Leave:
            {
                prepared = mBinding.mPersonalScripts->preparePartyLeave(
                    working, intent.story, caller, intent.targetPlayer, false);
                break;
            }
            case PartyCommandKind::Dissolve:
            {
                prepared = mBinding.mPersonalScripts->preparePartyLeave(
                    working, intent.story, caller, caller, true);
                break;
            }
            case PartyCommandKind::Resume:
            {
                prepared = mBinding.mPersonalScripts->preparePartyResume(
                    working, intent.story, caller, intent.helper);
                break;
            }
            case PartyCommandKind::TransferController:
            {
                if (!isOnline(intent.controller))
                    return reject("new controller offline");
                const auto cIt = std::ranges::find_if(working, [&](const auto& s) {
                    return s.last.story == intent.story && s.last.character == caller;
                });
                const auto tIt = std::ranges::find_if(working, [&](const auto& s) {
                    return s.last.story == intent.story && s.last.character == intent.controller;
                });
                if (cIt == working.end() || tIt == working.end()
                    || !cIt->party.partyId || cIt->party.suspended || cIt->party.helper
                    || tIt->party.partyId != cIt->party.partyId)
                    return reject("controller transfer requires active party membership");
                const bool allowed = (cIt->party.controller == caller)
                    || (cIt->party.controller == 0 && intent.controller == caller);
                if (!allowed)
                    return reject("controller transfer unauthorized");
                prepared = mBinding.mPersonalScripts->preparePartyController(
                    working, intent.story, intent.controller);
                break;
            }
        }
        if (prepared.result.outcome != SharedWorldScript::Outcome::Committed || !prepared.result.executed)
            return reject(prepared.result.diagnostic.c_str());
        if (!prior)
        {
            auto fresh = std::make_unique<DialogueTransaction>(*this);
            prior = fresh.get();
            candidate = std::move(fresh);
        }
        prior->state = std::move(prepared.state);
        prior->stateModified = true;
        ++prior->partyCommands;
        return true;
    }


    uint64_t InventoryService::physicalScope(PlayerId player, const PreparedNativeInventory* candidate) const
    {
        const auto* state = personalState(candidate);
        return state ? PersonalScripts::physicalScope(*state, player.value()) : 1;
    }

    bool InventoryService::hasTownDeparture(PlayerId player, const PreparedNativeInventory* candidate) const
    {
        if (!mBinding.mPersonalScripts || !mBinding.mPersonalScripts->stockDialogue())
            return false;
        const auto* stories = personalState(candidate);
        if (!stories) return false;
        if (PersonalScripts::relocation(*stories, player.value())) return false;
        return std::ranges::any_of(*stories, [&](const auto& story) {
            if (story.last.character != player.value()) return false;
            if (story.encounterLife && !story.encounterReturned && !story.relocation) return true;
            if (story.party.partyId && !story.party.suspended && story.party.sharedScope > 1)
                return std::ranges::any_of(*stories, [&](const auto& peer) {
                    return peer.last.story == story.last.story && peer.party.partyId == story.party.partyId
                        && !peer.party.suspended && peer.encounterLife && !peer.encounterReturned && !peer.relocation;
                });
            return false;
        });
    }

    bool InventoryService::isDepartedActorFor(PlayerId player, uint64_t actorRef,
        const PreparedNativeInventory* candidate) const
    {
        if (!actorRef) return false;
        const auto* stories = personalState(candidate);
        return stories && std::ranges::any_of(*stories, [&](const auto& s) {
            return s.last.character == player.value() && s.encounterLife
                && !s.encounterReturned && !s.relocation && s.last.sourceReference == actorRef;
        });
    }

    uint64_t InventoryService::sourceOpportunityOwner() const
    {
        if (!mBinding.mPersonalScripts || !mLife) return 0;
        const auto* state = personalState(nullptr);
        return state ? PersonalScripts::reservationOwner(*state, mLife->generation + bool(mLife->respawnTick)) : 0;
    }

    bool InventoryService::sourceOpportunityAllows(uint64_t player) const
    {
        if (!mBinding.mPersonalScripts || !mLife) return true;
        const auto* state = personalState(nullptr);
        if (!state) return true;
        const uint64_t life = mLife->generation + bool(mLife->respawnTick);
            return PersonalScripts::reservationAllows(*state, life, player);
        const uint64_t owner = PersonalScripts::reservationOwner(*state, life);
        return !owner || owner == player;
    }


    bool InventoryService::applyPartyEnrollment(uint64_t story, uint64_t partyId, PlayerId controller,
        PlayerId character, bool helper, const NativeInventoryCommit& persist)
    {
        if (!mBinding.mPersonalScripts || !mPersonalScriptState
            || mRuntime.mFailedClosed || inventoryImage().empty())
            return false;
        const auto prepared = mBinding.mPersonalScripts->preparePartyEnroll(
            *mPersonalScriptState, story, partyId, controller.value(), character.value(), helper);
        const bool committed = commitPersonalPartyChange(prepared, mBinding, mPersonalScriptState, mPersonalScriptImage, mActorImage,
            mRuntime.mFailedClosed, persist, [this](const PersonalScripts::State& s) { return collectPersonalStories(&s); });
        if (committed) ++mActorImageGeneration;
        return committed;
    }

    bool InventoryService::applyPartyLeave(uint64_t story, PlayerId actorPlayer, PlayerId targetPlayer, bool dissolve,
        const NativeInventoryCommit& persist)
    {
        if (!mBinding.mPersonalScripts || !mPersonalScriptState
            || mRuntime.mFailedClosed || inventoryImage().empty())
            return false;
        const auto prepared = mBinding.mPersonalScripts->preparePartyLeave(
            *mPersonalScriptState, story, actorPlayer.value(), targetPlayer.value(), dissolve);
        const bool committed = commitPersonalPartyChange(prepared, mBinding, mPersonalScriptState, mPersonalScriptImage, mActorImage,
            mRuntime.mFailedClosed, persist, [this](const PersonalScripts::State& s) { return collectPersonalStories(&s); });
        if (committed) ++mActorImageGeneration;
        return committed;
    }

    bool InventoryService::applyPartyDisconnect(uint64_t story, PlayerId player, const NativeInventoryCommit& persist)
    {
        if (!mBinding.mPersonalScripts || !mPersonalScriptState
            || mRuntime.mFailedClosed || inventoryImage().empty())
            return false;
        const auto prepared
            = mBinding.mPersonalScripts->preparePartyDisconnect(*mPersonalScriptState, story, player.value());
        const bool committed = commitPersonalPartyChange(prepared, mBinding, mPersonalScriptState, mPersonalScriptImage, mActorImage,
            mRuntime.mFailedClosed, persist, [this](const PersonalScripts::State& s) { return collectPersonalStories(&s); });
        if (committed) ++mActorImageGeneration;
        return committed;
    }

    bool InventoryService::applyPartyResume(uint64_t story, PlayerId player, bool asHelper,
        const NativeInventoryCommit& persist)
    {
        if (!mBinding.mPersonalScripts || !mPersonalScriptState
            || mRuntime.mFailedClosed || inventoryImage().empty())
            return false;
        const auto prepared
            = mBinding.mPersonalScripts->preparePartyResume(*mPersonalScriptState, story, player.value(), asHelper);
        const bool committed = commitPersonalPartyChange(prepared, mBinding, mPersonalScriptState, mPersonalScriptImage, mActorImage,
            mRuntime.mFailedClosed, persist, [this](const PersonalScripts::State& s) { return collectPersonalStories(&s); });
        if (committed) ++mActorImageGeneration;
        return committed;
    }

    bool InventoryService::applyPartyController(uint64_t story, PlayerId newController,
        const NativeInventoryCommit& persist)
    {
        if (!mBinding.mPersonalScripts || !mPersonalScriptState
            || mRuntime.mFailedClosed || inventoryImage().empty())
            return false;
        const auto prepared
            = mBinding.mPersonalScripts->preparePartyController(*mPersonalScriptState, story, newController.value());
        const bool committed = commitPersonalPartyChange(prepared, mBinding, mPersonalScriptState, mPersonalScriptImage, mActorImage,
            mRuntime.mFailedClosed, persist, [this](const PersonalScripts::State& s) { return collectPersonalStories(&s); });
        if (committed) ++mActorImageGeneration;
        return committed;
    }

    bool InventoryService::hasLockedQuestProvenance(PlayerId player, const ESM::RefId& item) const
    {
        if (!mBinding.mPersonalScripts || item.empty()) return false;
        const auto* state = personalState(nullptr);
        if (!state) return false;
        for (const auto& inst : *state)
        {
            if (inst.last.character != player.value()) continue;
            for (const auto& r : inst.itemReceipts)
                if (r.playerTarget && r.addition && r.item == item) return true;
            for (const auto& r : inst.rewardReceipts)
                if (r.item == item) return true;
        }
        return false;
    }

    std::unique_ptr<PreparedNativeInventory> InventoryService::prepareQuestItemPickup(
        const CanonicalServerState& players, const ServerApp::InventoryCommandBinding& bound)
    {
        validate(players, bound);
        if (!mBinding.mPersonalScripts || !mPersonalScriptState
            || mRuntime.mFailedClosed || inventoryImage().empty())
            return {};
        const auto& input = bound.transaction();
        if (input.kind != InventoryTransactionKind::TakeFromContainer || !input.containerId || !input.stackId)
            return {};
        const auto source = container(input.containerId) + playerCount();
        const auto identity = nativeId(*input.stackId);
        const auto item = mWorld.getPtr({identity.mIndex, identity.mContentFile});
        if (item.isEmpty() || item.getContainerStore() != &mRuntime.storage(source))
            throw std::invalid_argument("Quest acquisition stack does not belong to source");
        const auto route = std::ranges::find_if(mBinding.mQuestItemSources, [&](const auto& value) {
            return value.container == input.containerId->value() && value.item == item.getCellRef().getRefId();
        });
        if (route == mBinding.mQuestItemSources.end() || input.count != uint32_t(route->count)
            || item.getCellRef().getCount() != route->count
            || (physicalScope(bound.player()) != 1 && !hasTownDeparture(bound.player()))
            || !mBinding.mCharacters[actor(bound.player())] || !mCombat
            || mCombat->actors[actor(bound.player())][8][2] <= 0)
            throw std::invalid_argument("Quest acquisition source/count or character right invalid");
        auto prepared = mBinding.mPersonalScripts->prepareQuestItemAcquisition(*mPersonalScriptState,
            route->story, bound.player().value(), route->container, route->item, route->count, mRuntime.mStore);
        if (prepared.result.outcome != SharedWorldScript::Outcome::Committed || !prepared.result.executed
            || prepared.itemTransfers.size() != 1)
            return {};
        const auto values = mRuntime.installedValues(source);
        const auto object = std::ranges::find(values.mObjects, item.getCellRef().getRefNum(),
            [](const auto& value) { return value.mRef.mRefNum; });
        if (object == values.mObjects.end())
            throw std::invalid_argument("Quest acquisition source state unavailable");
        prepared.itemTransfers.front().acquiredItem = *object;
        auto transaction = std::make_unique<DialogueTransaction>(*this);
        transaction->state = std::move(prepared.state);
        transaction->stateModified = true;
        transaction->itemTransfers = std::move(prepared.itemTransfers);
        // The normal actor/player tick owns the only durable grant and receipt.
        return transaction;
    }

    std::vector<ESM::Global> InventoryService::canonicalCalendarGlobals(const CanonicalWorldState* world) const
    {
        std::vector<ESM::Global> globals;
        if (!world || !world->time().daysPassed || *world->time().daysPassed > INT32_MAX) return globals;
        const auto& time = world->time();
        const auto add = [&](const char* name, auto setter) {
            if (const auto* g = mRuntime.mStore.get<ESM::Global>().search(ESM::RefId::stringRefId(name)))
            {
                auto copy = *g;
                setter(copy.mValue);
                if (copy.mValue.getType() != ESM::VT_Float || std::isfinite(copy.mValue.getFloat()))
                    globals.push_back(std::move(copy));
            }
        };
        add("gamehour", [&](ESM::Variant& v) { v.setFloat(float(time.hour())); });
        add("timescale", [&](ESM::Variant& v) { v.setFloat(float(time.timeScale())); });
        add("day", [&](ESM::Variant& v) { v.setInteger(time.day); });
        add("month", [&](ESM::Variant& v) { v.setInteger(time.month); });
        add("year", [&](ESM::Variant& v) { v.setInteger(time.year); });
        add("dayspassed", [&](ESM::Variant& v) { v.setInteger(*time.daysPassed); });
        return globals;
    }

    std::vector<PersonalScripts::DeathCount> InventoryService::currentDeathCounts(
        const ActorCampaignCombat* combat, const ActorCampaignLife* primaryLife,
        std::span<const ActorCampaignLife> neighborLives) const
    {
        std::vector<PersonalScripts::DeathCount> counts;
        const auto addCount = [&](const ESM::RefId& record, int delta) {
            if (record.empty() || delta <= 0) return;
            auto it = std::ranges::find(counts, record, &PersonalScripts::DeathCount::record);
            if (it != counts.end()) it->count = std::min(INT32_MAX / 2, it->count + delta);
            else counts.push_back({record, delta});
        };
        const size_t playersCount = playerCount();
        for (size_t i = 0; i < mBinding.mContainers.size(); ++i)
        {
            const auto ptr = mRuntime.ownerPtr(playersCount + i);
            if (actorInventory(ptr) && initialCorpse(ptr))
                addCount(mBinding.mContainers[i].mBase, 1);
        }
        if (combat && primaryLife)
        {
            for (size_t k = 0; k < combat->npcPlacements.size(); ++k)
            {
                if (k > 0 && k - 1 >= neighborLives.size()) continue;
                const auto& life = k == 0 ? *primaryLife : neighborLives[k - 1];
                if (life.deaths.empty()) continue;
                const auto ownerIt = std::ranges::find(mBinding.mContainers, combat->npcPlacements[k],
                    [](const auto& c) { return c.mId.value(); });
                if (ownerIt != mBinding.mContainers.end())
                    addCount(ownerIt->mBase, int(std::min<size_t>(life.deaths.size(), 10000)));
            }
        }
        return counts;
    }

    std::unique_ptr<PreparedNativeInventory> InventoryService::prepareForeignContainerPickup(
        const CanonicalServerState& players, const ServerApp::InventoryCommandBinding& bound)
    {
        if (!mBinding.mPersonalScripts || !mPersonalScriptState || mRuntime.mFailedClosed || inventoryImage().empty())
            return {};
        const auto& input = bound.transaction();
        if (input.kind != InventoryTransactionKind::TakeFromContainer || !input.containerId || !input.stackId
            || !isForeignStackId(*input.stackId) || input.player != bound.player() || input.slot
            || input.count == 0 || input.count > uint32_t(PersonalScripts::MaximumItemTransferCount)
            || input.expectedWorldItemRevision || !input.expectedContainerRevision
            || input.expectedInventoryRevision.value() != mWorld.getPtrRegistryRevision()
            || input.expectedContainerRevision->value() != mWorld.getPtrRegistryRevision()
            || (physicalScope(bound.player()) != 1 && !hasTownDeparture(bound.player())))
            throw std::invalid_argument("Foreign personal container transfer shape or revision invalid");
        const size_t self = actor(bound.player());
        if (!mBinding.mCharacters[self] || !mCombat || mCombat->actors[self][8][2] <= 0)
            throw std::invalid_argument("Foreign personal container character unavailable");
        const InventoryContainerBinding* target = nullptr;
        if (const auto it = std::ranges::find(mBinding.mContainers, *input.containerId, &InventoryContainerBinding::mId);
            it != mBinding.mContainers.end())
        {
            if (areaContainerLock(size_t(it - mBinding.mContainers.begin())).level)
                throw std::invalid_argument("Locked container rejects personal transfer");
            target = &*it;
        }
        else if (const auto actIt = std::ranges::find(mBinding.mScriptedActivations, *input.containerId, &InventoryContainerBinding::mId);
                 actIt != mBinding.mScriptedActivations.end())
        {
            target = &*actIt;
        }
        if (!target)
            throw std::invalid_argument("Foreign personal container placement absent");
        const auto* player = players.findPlayer(bound.player());
        const auto reach = interactionReach(bound.player(), true);
        if (!player || player->transform().cell() != target->mCell
            || !positionsWithinReach(player->transform().position(), target->mPosition, reach)
            || !interactionVisible(player->transform(), target->mId.value()))
            throw std::invalid_argument("Foreign personal container unreachable");
        const auto [storyIdx, itemIdx] = decodeForeignStackId(*input.stackId);
        if (storyIdx >= mPersonalScriptState->size())
            throw std::invalid_argument("Foreign personal stack story out of range");
        const auto& story = (*mPersonalScriptState)[storyIdx];
        if (story.last.character != bound.player().value())
            throw std::invalid_argument("Foreign personal stack ownership mismatch");
        const auto fIt = std::ranges::find_if(story.foreignStates, [&](const auto& f) {
            return f.isContainer && f.reference == target->mId.value();
        });
        if (fIt == story.foreignStates.end() || itemIdx >= fIt->items.size())
            throw std::invalid_argument("Foreign personal container stack absent");
        const auto& entry = fIt->items[itemIdx];
        const auto protoIt = mItemIds.find(entry.item);
        if (protoIt == mItemIds.end() || protoIt->second != input.prototypeId || entry.count < int(input.count))
            throw std::invalid_argument("Foreign personal container item or count mismatch");
        auto prepared = mBinding.mPersonalScripts->prepareForeignContainerTake(*mPersonalScriptState,
            story.last.story, bound.player().value(), target->mId.value(), entry.item, int(input.count), mRuntime.mStore);
        if (prepared.result.outcome != SharedWorldScript::Outcome::Committed || !prepared.result.executed
            || prepared.itemTransfers.size() != 1)
            return {};
        auto transaction = std::make_unique<DialogueTransaction>(*this);
        transaction->state = std::move(prepared.state);
        transaction->stateModified = true;
        transaction->itemTransfers = std::move(prepared.itemTransfers);
        return transaction;
    }

    SharedWorldScript::Result InventoryService::stagePersonalScript(PreparedNativeInventory& candidate,
        const MWScript::ExecutionContext& execution)
    {
        PersonalReferenceResolver resolver;
        return stagePersonalInvocation(candidate, execution, resolver, nullptr);
    }

    SharedWorldScript::Result InventoryService::stagePersonalDialogue(PreparedNativeInventory& candidate,
        const MWScript::ExecutionContext& execution, const PersonalScripts::DialogueCall& call,
        const MWScript::ReferenceResolver& resolver)
    { return stagePersonalInvocation(candidate, execution, resolver, &call); }

    SharedWorldScript::Result InventoryService::stagePersonalInvocation(PreparedNativeInventory& candidate,
        const MWScript::ExecutionContext& execution, const MWScript::ReferenceResolver& resolver,
        const PersonalScripts::DialogueCall* dialogue)
    {
        auto* transaction = dynamic_cast<ActorTransaction*>(&candidate);
        if (auto* physics = dynamic_cast<PlayerPhysicsTransaction*>(&candidate))
            transaction = dynamic_cast<ActorTransaction*>(physics->native.get());
        SharedWorldScript::Result rejected;
        rejected.invocationTick = execution.invocation;
        rejected.diagnostic = "Personal invocation lacks a current admitted host transaction";
        if (!transaction || &transaction->service != this) return rejected;
        if (transaction->consumed || transaction->personalInvalid || transaction->beforeGeneration != mActorImageGeneration
            || inventoryImage().empty() || !mBinding.mPersonalScripts
            || (dialogue))
        { transaction->personalInvalid = true; return rejected; }
        const auto& binding = transaction->membership ? *transaction->membership : mBinding;
        const auto player = std::ranges::find_if(binding.mPlayers,
            [&](PlayerId value) { return value.value() == execution.character; });
        if (player == binding.mPlayers.end() || !binding.mCharacters[size_t(player - binding.mPlayers.begin())])
        { transaction->personalInvalid = true; return rejected; }
        struct RejectUnfinished
        {
            bool& invalid;
            bool finished = false;
            ~RejectUnfinished() { if (!finished) invalid = true; }
        } guard{transaction->personalInvalid};
        const auto& before = transaction->personalScripts ? transaction->personalScripts->state : *mPersonalScriptState;
        if (transaction->personalInvocations >= PersonalScripts::MaximumInvocationsPerTransaction
            && std::ranges::none_of(before, [&](const auto& entry) { return entry.last == execution; })) return rejected;
        const auto budget = PersonalScripts::MaximumInvocationsPerTransaction - transaction->personalInvocations;
        std::optional<MWMechanics::NpcStats> dialogueStats;
        if (dialogue && transaction->combat)
        {
            const size_t self = size_t(player - binding.mPlayers.begin());
            dialogueStats.emplace(loadCombatStats(mRuntime.mStore, transaction->combat->actors[self],
                transaction->timedEffects, self, CombatPlayerCount{playerCount()}));
        }
        auto prepared = dialogue ? mBinding.mPersonalScripts->prepareDialogue(before, execution, dialogue->topic,
            dialogue->choice, dialogue->disposition, dialogue->talkedToPlayer, dialogue->cellName,
            mRuntime.mStore, resolver, budget, dialogueStats ? &*dialogueStats : nullptr)
            : mBinding.mPersonalScripts->prepare(before, execution, mRuntime.mStore, resolver, budget);
        auto result = prepared.result;
        if (result.outcome != SharedWorldScript::Outcome::Committed)
            transaction->personalInvalid = true;
        else if (result.executed)
        {
            transaction->personalInvocations += prepared.invocations;
            if (transaction->personalInvocations > PersonalScripts::MaximumInvocationsPerTransaction)
            { transaction->personalInvalid = true; return rejected; }
            transaction->personalScripts = std::move(prepared);
        }
        guard.finished = true;
        return result;
    }

    std::optional<SharedWorldScript::Result> InventoryService::projectSharedScript(
        const PreparedNativeInventory* candidate) const
    {
        const auto* transaction = dynamic_cast<const ActorTransaction*>(unwrapPlayerPhysics(candidate));
        if (!transaction || &transaction->service != this || transaction->consumed || transaction->personalInvalid
            || transaction->beforeGeneration != mActorImageGeneration || !transaction->sharedScript) return {};
        return transaction->sharedScript->result;
    }

    std::optional<ReliableAmbientBatch> InventoryService::projectAmbient(const CanonicalServerState& players,
        SessionId target, ServerTick tick, CanonicalRevision revision, const PreparedNativeInventory* candidate) const
    {
        const auto output = projectSharedScript(candidate);
        const auto sessions = players.activeSessions();
        const auto session = std::ranges::find_if(sessions, [&](const auto& entry) { return entry.sessionId() == target; });
        if (session == sessions.end() || !output || output->outcome != SharedWorldScript::Outcome::Committed
            || !output->executed || output->presentation.empty()) return {};
        static_assert(MWScript::WorldScript::MaximumMessages == ReliableAmbientBatch::MaximumMessages);
        static_assert(MWScript::WorldScript::MaximumMessageBytes == ReliableAmbientBatch::MaximumMessageBytes);
        ReliableAmbientBatch batch{target, session->sessionGeneration(), tick, revision,
            output->invocationTick, output->script.toString(), output->presentation};
        if (!validAmbientBatch(batch)) throw std::invalid_argument("Invalid staged ambient output");
        return batch;
    }

    std::vector<ReliablePersonalDialogue> InventoryService::projectPersonalDialogue(const CanonicalServerState& players,
        SessionId target, ServerTick tick, CanonicalRevision revision, const PreparedNativeInventory* candidate) const
    {
        std::vector<ReliablePersonalDialogue> result;
        if (!hasPersonalDialogue())
            return result;
        const auto* session = players.findActiveSession(target);
        if (!session)
            return result;
        const auto* staged = dynamic_cast<const ActorTransaction*>(unwrapPlayerPhysics(candidate));
        if (candidate
            && (!staged || &staged->service != this || staged->consumed || staged->personalInvalid
                || staged->beforeGeneration != mActorImageGeneration))
            return result;
        const auto& state = staged && staged->personalScripts ? staged->personalScripts->state : *mPersonalScriptState;
        for (const auto& instance : state)
            if (instance.last.character == session->playerId().value())
            {
                auto view = PersonalScripts::view(instance, target, session->sessionGeneration(), tick, revision);
                if (view.encounter)
                {
                    const auto containerIt = std::ranges::find(mBinding.mContainers, view.encounter->reference,
                        [](const auto& c) { return c.mId.value(); });
                    const auto actIt = std::ranges::find(mBinding.mScriptedActivations, view.encounter->reference,
                        [](const auto& c) { return c.mId.value(); });
                    const auto srcIt = std::ranges::find(mBinding.mScriptedActivators, view.encounter->reference,
                        [](const auto& c) { return c.mId.value(); });
                    const ESM::RefId base = containerIt != mBinding.mContainers.end() ? containerIt->mBase
                        : (actIt != mBinding.mScriptedActivations.end() ? actIt->mBase
                            : (srcIt != mBinding.mScriptedActivators.end() ? srcIt->mBase
                                : mBinding.mContainers.front().mBase));
                    std::string displayName;
                    if (const auto* npc = mRuntime.mStore.get<ESM::NPC>().search(base)) displayName = npc->mName;
                    else if (const auto* cont = mRuntime.mStore.get<ESM::Container>().search(base)) displayName = cont->mName;
                    else if (const auto* act = mRuntime.mStore.get<ESM::Activator>().search(base)) displayName = act->mName;
                    else throw std::invalid_argument("Story source display name invalid");
                    if (displayName.size() > 128) throw std::invalid_argument("Story source display name invalid");
                    view.encounter->sourceName = std::move(displayName);
                }
                if (staged)
                    for (const auto& output : staged->dialogueOutputs)
                        if (output.targetSessionId == target && output.story == view.story
                            && output.revision == view.revision)
                        {
                            if (output.speaker) view.speaker = output.speaker;
                            if (output.life) view.life = output.life;
                            if (!output.choices.empty()) view.choices = output.choices;
                            view.response = output.response;
                            view.messages = output.messages;
                            view.goodbye = output.goodbye;
                            view.speakerTopics = output.speakerTopics;
                            view.forceOpen = output.forceOpen;
                            view.lockMovement = output.lockMovement;
                            view.speakerDisposition = output.speakerDisposition;
                        }
                result.push_back(std::move(view));
            }
        return result;
    }


}
