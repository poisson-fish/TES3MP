#include "server_application.hpp"
#include "actor_interest_projection.hpp"
#include "combat_interest_projection.hpp"
#include "interactive_object_interest_projection.hpp"
#include "interest_projection.hpp"
#include "inventory_interest_projection.hpp"
#include "tes3mp/canonical_resync.hpp"
#include "weather_projection.hpp"
#include "world_time_projection.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <iterator>
#include <ranges>

namespace TES3MP::ServerApp
{
    namespace
    {
        constexpr std::uint64_t RejectionDrainNanoseconds = 250'000'000;
        constexpr std::size_t MaximumRetainedDialogueChoiceResults
            = MaximumCanonicalActiveSessions * MaximumFinalizedCommandHistory;

        bool supportsPose(const ServerSessionStateMachine& session) noexcept
        {
            const auto& hello = session.negotiatedHello();
            return hello
                && std::binary_search(
                    hello->negotiatedCapabilities().begin(), hello->negotiatedCapabilities().end(), vrPoseCapability());
        }

        CombatSimulationPolicy combatSimulationPolicy(std::uint64_t tickMilliseconds, std::int16_t difficulty) noexcept
        {
            const auto ticksFor = [tickMilliseconds](std::uint64_t milliseconds) {
                return std::max<std::uint64_t>(1, (milliseconds + tickMilliseconds - 1) / tickMilliseconds);
            };
            return { ticksFor(1000), ticksFor(30000), static_cast<float>(tickMilliseconds) / 1000.f, difficulty };
        }
    }

    ServerApplication::ServerApplication(TransportRuntime& transport, const ServerConfig& config) noexcept
        : mTransport(transport)
        , mConfig(config)
    {
    }

    ServerApplication::ServerApplication(
        TransportRuntime& transport, const ServerConfig& config, ServerApplicationWiring wiring) noexcept
        : mTransport(transport)
        , mConfig(config)
        , mWiring(wiring)
    {
    }

    ServerApplication::~ServerApplication()
    {
        stop();
    }

    bool ServerApplication::supportsActors(TransportConnectionId connection) const noexcept
    {
        if (!mWiring)
            return false;
        const auto* session = mWiring->sessions.session(connection);
        if (!session || session->state() != ServerSessionState::Established || !session->sessionId())
            return false;
        const auto& hello = session->negotiatedHello();
        return hello && std::ranges::binary_search(hello->negotiatedCapabilities(), actorReplicationCapability());
    }

    bool ServerApplication::supportsInteractiveObjects(TransportConnectionId connection) const noexcept
    {
        if (!mWiring)
            return false;
        const auto* session = mWiring->sessions.session(connection);
        if (!session || session->state() != ServerSessionState::Established || !session->sessionId())
            return false;
        const auto& hello = session->negotiatedHello();
        return hello
            && std::ranges::binary_search(hello->negotiatedCapabilities(), interactiveObjectReplicationCapability());
    }

    bool ServerApplication::supportsInventory(TransportConnectionId connection) const noexcept
    {
        if (!mWiring)
            return false;
        const auto* session = mWiring->sessions.session(connection);
        if (!session || session->state() != ServerSessionState::Established || !session->sessionId())
            return false;
        const auto& hello = session->negotiatedHello();
        return hello && std::ranges::binary_search(hello->negotiatedCapabilities(), inventoryReplicationCapability());
    }

    bool ServerApplication::supportsCombat(TransportConnectionId connection) const noexcept
    {
        if (!mWiring)
            return false;
        const auto* session = mWiring->sessions.session(connection);
        if (!session || session->state() != ServerSessionState::Established || !session->sessionId())
            return false;
        const auto& hello = session->negotiatedHello();
        return hello && std::ranges::binary_search(hello->negotiatedCapabilities(), combatReplicationCapability());
    }

    bool ServerApplication::supportsCharacterCreation(TransportConnectionId connection) const noexcept
    {
        if (!mWiring)
            return false;
        const auto* state = mWiring->sessions.session(connection);
        if (!state)
            return false;
        const auto& hello = state->negotiatedHello();
        return hello && std::ranges::binary_search(hello->negotiatedCapabilities(), characterCreationCapability());
    }

    bool ServerApplication::supportsDialogueChoices(TransportConnectionId connection) const noexcept
    {
        if (!mWiring)
            return false;
        const auto* session = mWiring->sessions.session(connection);
        if (!session || session->state() != ServerSessionState::Established || !session->sessionId())
            return false;
        const auto& hello = session->negotiatedHello();
        return hello && std::ranges::binary_search(hello->negotiatedCapabilities(), dialogueChoiceCapability());
    }

    bool ServerApplication::supportsWeather(TransportConnectionId connection) const noexcept
    {
        if (!mWiring)
            return false;
        const auto* session = mWiring->sessions.session(connection);
        if (!session || session->state() != ServerSessionState::Established || !session->sessionId())
            return false;
        const auto& hello = session->negotiatedHello();
        return hello && std::ranges::binary_search(hello->negotiatedCapabilities(), weatherReplicationCapability());
    }

    bool ServerApplication::supportsWorldTime(TransportConnectionId connection) const noexcept
    {
        if (!mWiring)
            return false;
        const auto* session = mWiring->sessions.session(connection);
        if (!session || session->state() != ServerSessionState::Established || !session->sessionId())
            return false;
        const auto& hello = session->negotiatedHello();
        return hello && std::ranges::binary_search(hello->negotiatedCapabilities(), worldTimeReplicationCapability());
    }

    bool ServerApplication::supportsWaitRest(TransportConnectionId connection) const noexcept
    {
        if (!supportsWorldTime(connection) || !supportsCombat(connection))
            return false;
        const auto* session = mWiring->sessions.session(connection);
        const auto& hello = session->negotiatedHello();
        return hello && hello->selectedVersion().major == 1 && hello->selectedVersion().minor >= 8
            && std::ranges::binary_search(hello->negotiatedCapabilities(), authoritativeWaitRestCapability());
    }

    bool ServerApplication::start() noexcept
    {
        if (mRunning || mListener)
        {
            mFailure = "server already started";
            return false;
        }
        const auto admitted = mTransport.startListener(mConfig.endpoint);
        if (admitted.result != TransportResult::Accepted || !admitted.id)
        {
            mFailure = "listener start rejected";
            mTransport.shutdown();
            return false;
        }
        mListener = admitted.id;
        mRunning = true;
        mFailure = {};
        return true;
    }

    bool ServerApplication::pump() noexcept
    {
        return pump(ServerTick::initial());
    }

    bool ServerApplication::failConnection(TransportConnectionId connection, std::string_view failure) noexcept
    {
        // Fixed server-owned labels only: make production admission failures
        // observable without logging credentials or client-controlled payloads.
        std::fprintf(stderr, "connection closed: %.*s\n", static_cast<int>(failure.size()), failure.data());
        mRejectedCloseDeadlines.erase(connection);
        if (mWiring)
        {
            if (auto* session = mWiring->sessions.session(connection); session && session->sessionId())
            {
                mLatestPoses.erase(*session->sessionId());
                mLatestControls.erase(*session->sessionId());
            }
            (void)mWiring->sessions.close(connection);
        }
        (void)mTransport.close(connection, TransportCloseMode::Abort);
        mFailure = failure;
        return true;
    }

    bool ServerApplication::disconnectConnection(TransportConnectionId connection, ServerTick tick) noexcept
    {
        return disconnectConnections(std::span<const TransportConnectionId>(&connection, 1), tick);
    }

    bool ServerApplication::disconnectConnections(
        std::span<const TransportConnectionId> connections, ServerTick tick) noexcept
    {
        std::vector<SessionId> sessionIds;
        std::vector<TransportConnectionId> knownConnections;
        sessionIds.reserve(connections.size());
        knownConnections.reserve(connections.size());
        for (const auto connection : connections)
        {
            auto* session = mWiring->sessions.session(connection);
            if (!session)
                continue;
            knownConnections.push_back(connection);
            if (session->sessionId())
                sessionIds.push_back(*session->sessionId());
        }
        if (knownConnections.empty())
            return true;
        if (sessionIds.empty())
        {
            for (const auto connection : knownConnections)
                if (mWiring->sessions.close(connection) != ConnectionSessionResult::Accepted)
                    return false;
            return true;
        }
        // Sends can fail after pump has committed several catch-up ticks. The
        // disconnect barrier must not precede the world it will persist.
        tick = std::max(tick, mWiring->reducer.checkpointTick());
        const auto before = mWiring->reducer.state();
        auto prepared = mWiring->lifecycle.prepareDisconnectBatch(sessionIds, mWiring->clock.now(), tick);
        auto* lifecycle = std::get_if<ServerLifecycleBatchPreparation>(&prepared);
        if (!lifecycle)
            return false;
        const auto cancel = [this, id = lifecycle->id]() noexcept { (void)mWiring->lifecycle.cancel(id); };
        const auto* candidate = mWiring->lifecycle.candidateState(lifecycle->id);
        const auto revision = mWiring->lifecycle.candidateRevision(lifecycle->id);
        auto projected
            = candidate && revision ? projectInterestChanges(before, *candidate, tick, *revision, mWiring->nativeInventory && mWiring->nativeInventory->streamsPlayerAreas()) : std::nullopt;
        if (!projected)
        {
            cancel();
            return false;
        }
        std::vector<std::pair<TransportConnectionId, InterestDelivery>> routed;
        routed.reserve(projected->size());
        for (auto& delivery : *projected)
        {
            auto target = mWiring->sessions.connectionForSession(delivery.targetSession);
            if (!target || std::ranges::find(knownConnections, *target) != knownConnections.end())
            {
                cancel();
                return false;
            }
            routed.emplace_back(*target, std::move(delivery));
        }
        std::vector<PlayerId> players;
        players.reserve(lifecycle->entries.size());
        for (const auto& entry : lifecycle->entries)
            players.push_back(entry.player);
        if (!mWiring->joins.persistPlayers(players))
        {
            cancel();
            return false;
        }
        if (!admitInterestChangesAtomically(mWiring->queues, routed))
        {
            cancel();
            return false;
        }
        if (!mWiring->lifecycle.commit(lifecycle->id))
            return false;
        if (mWiring->nativeInventory && mWiring->nativeInventory->hasActorMotion())
            std::fprintf(stderr, "native actor disconnect committed: tick=%llu active_sessions=%zu\n",
                static_cast<unsigned long long>(tick.value()), mWiring->reducer.state().activeSessions().size());
        for (const auto connection : knownConnections)
            if (mWiring->sessions.close(connection) != ConnectionSessionResult::Accepted)
                return false;
        for (const auto session : sessionIds)
        {
            mLatestPoses.erase(session);
            mLatestControls.erase(session);
        }
        return true;
    }

    bool ServerApplication::receivePlayerControls(TransportConnectionId connection, const TransportMessage& message) noexcept
    try
    {
        if (!mWiring || !mWiring->nativeInventory || !mWiring->nativeInventory->ownsPlayerPhysics()
            || message.channel != TransportChannel::PlayerControlLatest) return false;
        const auto* session = mWiring->sessions.session(connection);
        if (!session || session->state() != ServerSessionState::Established || !session->sessionId()
            || !session->negotiatedHello() || !std::ranges::binary_search(
                session->negotiatedHello()->negotiatedCapabilities(), playerPhysicsCapability())) return false;
        const auto decoded = decodeProtocolFrame(message.bytes);
        const auto* frame = std::get_if<DecodedFrame>(&decoded);
        if (!frame || frame->messageKind() != MessageKind::ClientPlayerControls) return false;
        auto payload = decodeReliableOperation(frame->payload());
        auto* sample = std::get_if<ReliableOperation>(&payload);
        if (!sample || !sample->header().entityPrecondition()) return false;
        const auto& header = sample->header().commandHeader();
        const auto* input = std::get_if<PlayerLocomotionInput>(&sample->body());
        if (!input || !input->intent().controls() || header.sessionId() != *session->sessionId()
            || header.sessionGeneration() != session->generation()
            || header.commandSequence().value() != input->inputSequence().value()) return false;
        const auto& canonical = mWiring->reducer.state();
        const auto* progress = canonical.findActiveSession(header.sessionId());
        const auto* player = progress ? canonical.findPlayer(progress->playerId()) : nullptr;
        if (!player || progress->sessionGeneration() != header.sessionGeneration()
            || player->entityId() != sample->header().entityPrecondition()->entityId()) return false;
        // Controls already in flight across a teleport/respawn are harmless.
        if (player->authorityEpoch() != sample->header().entityPrecondition()->expectedAuthorityEpoch()) return true;
        const auto* profile = mWiring->joins.characterProfile(player->playerId());
        if (!profile || profile->lifecycle() != CharacterLifecycle::EstablishedCharacter) return false;
        const auto previous = mLatestControls.find(header.sessionId());
        if (previous != mLatestControls.end())
        {
            const auto& prior = previous->second.sample;
            if (header.commandSequence() < prior.header().commandHeader().commandSequence()) return true;
            if (header.commandSequence() == prior.header().commandHeader().commandSequence()) return *sample == prior;
            const auto& previousInput = std::get<PlayerLocomotionInput>(prior.body());
            if (input->inputTick() <= previousInput.inputTick()) return false;
        }
        else if (mLatestControls.size() >= canonical.players().size()) return false;
        mLatestControls.insert_or_assign(header.sessionId(), RetainedControls{std::move(*sample), true});
        return true;
    }
    catch (...) { return false; }

    bool ServerApplication::relayPose(TransportConnectionId connection, const TransportMessage& message) noexcept
    try
    {
        if (!mWiring || message.channel != TransportChannel::PresentationLatest)
            return false;
        auto* sourceState = mWiring->sessions.session(connection);
        if (!sourceState || sourceState->state() != ServerSessionState::Established || !sourceState->sessionId()
            || !supportsPose(*sourceState))
            return false;
        auto decodedFrame = decodeProtocolFrame(message.bytes);
        auto* frame = std::get_if<DecodedFrame>(&decodedFrame);
        if (!frame || frame->messageClass() != MessageClass::PresentationSample
            || frame->messageKind() != MessageKind::ClientVrPoseSample)
            return false;
        auto decodedPose = decodeClientVrPoseSample(frame->payload());
        auto* pose = std::get_if<ClientVrPoseSample>(&decodedPose);
        if (!pose || pose->sourceSessionId() != *sourceState->sessionId()
            || pose->sourceSessionGeneration() != sourceState->generation())
            return false;

        const auto& canonical = mWiring->reducer.state();
        const auto* sourceSession = canonical.findActiveSession(*sourceState->sessionId());
        const auto* sourcePlayer = sourceSession ? canonical.findPlayer(sourceSession->playerId()) : nullptr;
        if (!sourceSession || !sourcePlayer || sourceSession->sessionGeneration() != pose->sourceSessionGeneration()
            || sourceSession->entityId() != pose->rootEntityId() || sourcePlayer->entityId() != pose->rootEntityId()
            || sourcePlayer->authorityEpoch() != pose->rootAuthorityEpoch())
            return false;

        const auto retained = mLatestPoses.find(pose->sourceSessionId());
        if (retained != mLatestPoses.end())
        {
            const auto recency
                = classifyPoseSample(retained->second.sample, retained->second.payload, *pose, frame->payload());
            if (recency == PoseSampleRecency::Duplicate || recency == PoseSampleRecency::Stale)
                return true;
            if (recency == PoseSampleRecency::ConflictingDuplicate)
                return false;
        }

        std::vector<std::vector<std::byte>> ownedFrames;
        std::vector<OutboundQueueSet::AtomicMessage> messages;
        ownedFrames.reserve(mWiring->sessions.size());
        messages.reserve(mWiring->sessions.size());
        for (const auto targetConnection : mWiring->sessions.connections())
        {
            if (targetConnection == connection)
                continue;
            auto* targetState = mWiring->sessions.session(targetConnection);
            if (!targetState || targetState->state() != ServerSessionState::Established || !targetState->sessionId()
                || !supportsPose(*targetState))
                continue;
            if (!sharesInterest(canonical, *targetState->sessionId(), *sourceState->sessionId(), mWiring->nativeInventory && mWiring->nativeInventory->streamsPlayerAreas(), mWiring->nativeInventory))
                continue;
            ServerVrPoseSnapshot snapshot(*targetState->sessionId(), targetState->generation(),
                sourcePlayer->playerId(), pose->sourceSessionId(), pose->sourceSessionGeneration(),
                pose->rootEntityId(), pose->rootAuthorityEpoch(), pose->sampleSequence(), pose->head(),
                pose->leftHand(), pose->rightHand());
            auto encoded = encodeProtocolFrame(MessageClass::PresentationSample, MessageKind::ServerVrPoseSnapshot,
                encodeServerVrPoseSnapshot(snapshot));
            auto* bytes = std::get_if<std::vector<std::byte>>(&encoded);
            if (!bytes)
                return false;
            ownedFrames.emplace_back(std::move(*bytes));
            messages.push_back({ targetConnection, TransportChannel::PresentationLatest, ownedFrames.back() });
        }
        if (!messages.empty() && mWiring->queues.enqueueMessagesAtomically(messages) != TransportResult::Accepted)
            return false;
        mLatestPoses.insert_or_assign(pose->sourceSessionId(),
            RetainedPose{ std::move(*pose), std::vector<std::byte>(frame->payload().begin(), frame->payload().end()) });
        return true;
    }
    catch (...)
    {
        return false;
    }

    bool ServerApplication::resumeConnection(TransportConnectionId connection, ServerTick tick) noexcept
    {
        auto* session = mWiring->sessions.session(connection);
        if (!session || !session->principal() || !session->sessionId() || !session->preparedResumeId())
            return false;
        const auto before = mWiring->reducer.state();
        auto prepared = mWiring->lifecycle.prepareResume(
            *session->principal(), *session->sessionId(), mWiring->clock.now(), tick);
        auto* lifecycle = std::get_if<ServerLifecyclePreparation>(&prepared);
        if (!lifecycle || lifecycle->generation != session->generation())
        {
            if (lifecycle)
                (void)mWiring->lifecycle.cancel(lifecycle->id);
            (void)session->cancelPreparedResume();
            return false;
        }
        const auto cancel = [&]() noexcept {
            (void)mWiring->lifecycle.cancel(lifecycle->id);
            (void)session->cancelPreparedResume();
        };
        const auto* candidate = mWiring->lifecycle.candidateState(lifecycle->id);
        const auto revision = mWiring->lifecycle.candidateRevision(lifecycle->id);
        const auto stateVersion = mWiring->lifecycle.candidateStateVersion(lifecycle->id);
        auto baseline = candidate && revision && stateVersion
            ? projectInterestBaseline(*candidate, *session->sessionId(), tick, *revision, *stateVersion, mWiring->nativeInventory && mWiring->nativeInventory->streamsPlayerAreas(), mWiring->nativeInventory)
            : std::nullopt;
        auto observations
            = candidate && revision ? projectInterestChanges(before, *candidate, tick, *revision, mWiring->nativeInventory && mWiring->nativeInventory->streamsPlayerAreas()) : std::nullopt;
        auto accepted = session->takeAuthenticationAccepted();
        const auto* resumedSession = candidate ? candidate->findActiveSession(*session->sessionId()) : nullptr;
        const auto* resumedProfile
            = resumedSession ? mWiring->joins.characterProfile(resumedSession->playerId()) : nullptr;
        if (accepted && resumedProfile)
        {
            auto withCharacterState
                = AuthenticationAcceptedMessage::create(accepted->takeToken(), accepted->lifetimeMilliseconds(),
                    std::nullopt, resumedProfile->lifecycle(), resumedProfile->revision());
            if (!withCharacterState)
            {
                cancel();
                return false;
            }
            accepted = std::move(*withCharacterState);
        }
        auto actorBaseline = candidate && mWiring->actors && supportsActors(connection)
            ? projectActorInterestBaseline(*candidate, *mWiring->actors, *session->sessionId(), tick, *revision)
            : std::optional<ActorInterestBaselineDelivery>{};
        auto objectBaseline = candidate && mWiring->interactiveObjects && supportsInteractiveObjects(connection)
            ? projectInteractiveObjectInterestBaseline(
                  *candidate, *mWiring->interactiveObjects, *session->sessionId(), tick, *revision)
            : std::optional<InteractiveObjectInterestBaselineDelivery>{};
        auto inventoryBaseline = candidate && (mWiring->inventory || mWiring->nativeInventory) && supportsInventory(connection)
            ? (mWiring->nativeInventory
                ? mWiring->nativeInventory->projectInventory(*candidate, *session->sessionId(), tick, *revision)
                : projectInventoryInterestBaseline(*candidate, *mWiring->inventory, *session->sessionId(), tick, *revision))
            : std::optional<InventoryInterestDelivery>{};
        auto combatSnapshot = candidate && revision && supportsCombat(connection)
            ? (mWiring->nativeInventory && mWiring->nativeInventory->hasNativeCombat()
                ? mWiring->nativeInventory->projectCombat(*candidate, *session->sessionId(), tick, *revision)
                : mWiring->combat && mWiring->actors
                    ? projectCombatSnapshot(*candidate, *mWiring->actors, *mWiring->combat,
                        *session->sessionId(), tick, *revision)
                    : std::optional<LatestWinsCombatSnapshot>{})
            : std::optional<LatestWinsCombatSnapshot>{};
        auto weatherBaseline = candidate && revision && mWiring->world && supportsWeather(connection)
            ? projectWeatherBaseline(*candidate, *mWiring->world, *session->sessionId(), tick, *revision)
            : std::optional<WeatherStateDelivery>{};
        auto worldTimeBaseline = candidate && revision && mWiring->world && supportsWorldTime(connection)
            ? projectWorldTimeBaseline(*candidate, *mWiring->world, *session->sessionId(), tick, *revision)
            : std::optional<ReliableWorldTimeState>{};
        if (!candidate || !baseline || !observations || !accepted || (supportsActors(connection) && !actorBaseline)
            || (supportsInteractiveObjects(connection) && !objectBaseline)
            || (supportsInventory(connection) && !inventoryBaseline) || (supportsCombat(connection) && !combatSnapshot)
            || (supportsWeather(connection) && !weatherBaseline)
            || (supportsWorldTime(connection) && !worldTimeBaseline))
        {
            cancel();
            return false;
        }

        try
        {
            std::vector<std::vector<std::byte>> frames;
            const auto weatherFrames = weatherBaseline ? weatherBaseline->chunks.size() : 0;
            const auto inventoryFrames = inventoryBaseline ? inventoryBaseline->playerInventory.size()
                    + inventoryBaseline->containers.size() + inventoryBaseline->groundItems.size() + 1
                                                           : 0;
            const auto frameCapacity = 9 + observations->size() * 2 + weatherFrames + inventoryFrames;
            frames.reserve(frameCapacity);
            auto addFrame = [&](MessageClass messageClass, MessageKind kind, std::vector<std::byte> payload) {
                auto encoded = encodeProtocolFrame(messageClass, kind, payload);
                if (!std::holds_alternative<std::vector<std::byte>>(encoded))
                    return false;
                frames.push_back(std::get<std::vector<std::byte>>(std::move(encoded)));
                return true;
            };
            if (!addFrame(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
                    encodeAuthenticationAccepted(*accepted))
                || !addFrame(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
                    encodeReliableInterestBaseline(baseline->baseline))
                || !addFrame(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
                    encodeLatestWinsSnapshot(baseline->view)))
            {
                cancel();
                return false;
            }
            const bool characterCapable = supportsCharacterCreation(connection);
            if (characterCapable
                && !addFrame(MessageClass::ReliableOperation, MessageKind::ReliableCharacterProfile,
                    encodeReliableCharacterProfile({ *session->sessionId(), session->generation(),
                        resumedSession->playerId(), CharacterConfirmationResult::Confirmed, *resumedProfile,
                        baseline->view.header().canonicalRevision() })))
            {
                cancel();
                return false;
            }
            if (actorBaseline
                && (!addFrame(MessageClass::ReliableOperation, MessageKind::ReliableActorInterestBaseline,
                        encodeReliableActorInterestBaseline(actorBaseline->baseline))
                    || !addFrame(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsActorSnapshot,
                        encodeLatestWinsActorSnapshot(actorBaseline->view))))
            {
                cancel();
                return false;
            }
            if (objectBaseline
                && !addFrame(MessageClass::ReliableOperation, MessageKind::ReliableInteractiveObjectInterestBaseline,
                    encodeReliableInteractiveObjectInterestBaseline(objectBaseline->baseline)))
            {
                cancel();
                return false;
            }
            if (combatSnapshot
                && !addFrame(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsCombatSnapshot,
                    encodeLatestWinsCombatSnapshot(*combatSnapshot)))
            {
                cancel();
                return false;
            }

            std::vector<OutboundQueueSet::AtomicMessage> messages;
            messages.reserve(frameCapacity);
            std::size_t nextFrameIdx = 0;
            messages.push_back({ connection, TransportChannel::ReliableOrdered, frames[nextFrameIdx++] });
            messages.push_back({ connection, TransportChannel::ReliableOrdered, frames[nextFrameIdx++] });
            messages.push_back({ connection, TransportChannel::LatestWins, frames[nextFrameIdx++] });
            if (characterCapable)
                messages.push_back({ connection, TransportChannel::ReliableOrdered, frames[nextFrameIdx++] });
            if (actorBaseline)
            {
                messages.push_back({ connection, TransportChannel::ReliableOrdered, frames[nextFrameIdx++] });
                messages.push_back({ connection, TransportChannel::LatestWins, frames[nextFrameIdx++] });
            }
            if (objectBaseline)
            {
                messages.push_back({ connection, TransportChannel::ReliableOrdered, frames[nextFrameIdx++] });
            }
            if (combatSnapshot)
                messages.push_back({ connection, TransportChannel::LatestWins, frames[nextFrameIdx++] });
            if (weatherBaseline && !appendWeatherMessages(frames, messages, connection, *weatherBaseline))
            {
                cancel();
                return false;
            }
            if (worldTimeBaseline && !appendWorldTimeMessage(frames, messages, connection, *worldTimeBaseline))
            {
                cancel();
                return false;
            }
            for (const auto& delivery : *observations)
            {
                auto target = mWiring->sessions.connectionForSession(delivery.targetSession);
                if (!target
                    || !addFrame(MessageClass::ReliableOperation, MessageKind::ReliableObservationBatch,
                        encodeReliableObservationBatch(delivery.observations))
                    || !addFrame(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
                        encodeLatestWinsSnapshot(delivery.view)))
                {
                    cancel();
                    return false;
                }
                messages.push_back({ *target, TransportChannel::ReliableOrdered, frames[frames.size() - 2] });
                messages.push_back({ *target, TransportChannel::LatestWins, frames.back() });
            }
            if (inventoryBaseline && !appendInventoryInterestMessages(frames, messages, connection, *inventoryBaseline))
            {
                cancel();
                return false;
            }
            if (mWiring->queues.enqueueMessagesAtomically(messages) != TransportResult::Accepted)
            {
                cancel();
                return false;
            }
        }
        catch (...)
        {
            cancel();
            return false;
        }

        if (!session->commitPreparedResume())
        {
            (void)mWiring->lifecycle.cancel(lifecycle->id);
            return false;
        }
        if (!mWiring->lifecycle.commit(lifecycle->id))
        {
            (void)session->rollbackPreparedResume();
            return false;
        }
        return session->finalizePreparedResume();
    }

    bool ServerApplication::resyncConnection(TransportConnectionId connection, ServerTick tick) noexcept
    {
        auto request = mWiring->sessions.takeResyncRequest(connection);
        if (!request)
            return true;
        const auto resolved = resolveCanonicalResync(*request, mWiring->reducer.latestPublication());
        if (resolved.disposition() != CanonicalResyncDisposition::SnapshotRequired || !resolved.publication())
            return false;
        auto delivery = projectInterestBaseline(resolved.publication()->state(), request->sessionId(),
            resolved.publication()->checkpointTick(), mWiring->reducer.canonicalRevision(),
            resolved.publication()->stateVersion(), mWiring->nativeInventory && mWiring->nativeInventory->streamsPlayerAreas(), mWiring->nativeInventory);
        if (!delivery)
            return false;
        const bool wantActors = supportsActors(connection);
        const bool wantObjects = supportsInteractiveObjects(connection);
        const bool wantInventory = supportsInventory(connection);
        const bool wantCombat = supportsCombat(connection);
        const bool wantWeather = supportsWeather(connection);
        const bool wantWorldTime = supportsWorldTime(connection);
        if (!wantActors && !wantObjects && !wantInventory && !wantCombat && !wantWeather && !wantWorldTime)
            return admitInterestBaseline(mWiring->queues, connection, *delivery);
        if (wantActors && !mWiring->actors)
            return false;
        if (wantObjects && !mWiring->interactiveObjects)
            return false;
        if (wantInventory && !mWiring->inventory && !mWiring->nativeInventory)
            return false;
        if (wantCombat && (!mWiring->combat || !mWiring->actors)
            && !(mWiring->nativeInventory && mWiring->nativeInventory->hasNativeCombat()))
            return false;
        if (wantWeather && !mWiring->world)
            return false;
        if (wantWorldTime && !mWiring->world)
            return false;
        auto actorDelivery = wantActors
            ? projectActorInterestBaseline(resolved.publication()->state(), *mWiring->actors, request->sessionId(),
                  tick, mWiring->reducer.canonicalRevision())
            : std::nullopt;
        if (wantActors && !actorDelivery)
            return false;
        auto objectDelivery = wantObjects
            ? projectInteractiveObjectInterestBaseline(resolved.publication()->state(), *mWiring->interactiveObjects,
                  request->sessionId(), tick, mWiring->reducer.canonicalRevision())
            : std::nullopt;
        if (wantObjects && !objectDelivery)
            return false;
        auto inventoryDelivery = wantInventory
            ? (mWiring->nativeInventory
                ? mWiring->nativeInventory->projectInventory(resolved.publication()->state(), request->sessionId(), tick, mWiring->reducer.canonicalRevision())
                : projectInventoryInterestBaseline(resolved.publication()->state(), *mWiring->inventory,
                  request->sessionId(), tick, mWiring->reducer.canonicalRevision()))
            : std::nullopt;
        if (wantInventory && !inventoryDelivery)
            return false;
        auto combatDelivery = wantCombat
            ? (mWiring->nativeInventory && mWiring->nativeInventory->hasNativeCombat()
                ? mWiring->nativeInventory->projectCombat(resolved.publication()->state(), request->sessionId(),
                    tick, mWiring->reducer.canonicalRevision())
                : projectCombatSnapshot(resolved.publication()->state(), *mWiring->actors, *mWiring->combat,
                    request->sessionId(), tick, mWiring->reducer.canonicalRevision()))
            : std::nullopt;
        if (wantCombat && !combatDelivery)
            return false;
        auto weatherDelivery = wantWeather ? projectWeatherBaseline(resolved.publication()->state(), *mWiring->world,
                                                 request->sessionId(), tick, mWiring->reducer.canonicalRevision())
                                           : std::nullopt;
        if (wantWeather && !weatherDelivery)
            return false;
        auto worldTimeDelivery = wantWorldTime
            ? projectWorldTimeBaseline(resolved.publication()->state(), *mWiring->world, request->sessionId(), tick,
                  mWiring->reducer.canonicalRevision())
            : std::nullopt;
        if (wantWorldTime && !worldTimeDelivery)
            return false;
        try
        {
            std::vector<std::vector<std::byte>> frames;
            std::size_t frameCount = 8 + (weatherDelivery ? weatherDelivery->chunks.size() : 0);
            if (inventoryDelivery)
                frameCount += inventoryDelivery->playerInventory.size() + inventoryDelivery->containers.size()
                    + inventoryDelivery->groundItems.size() + 1;
            frames.reserve(frameCount);
            const auto add = [&](MessageClass messageClass, MessageKind kind, std::vector<std::byte> payload) {
                auto frame = encodeProtocolFrame(messageClass, kind, payload);
                if (!std::holds_alternative<std::vector<std::byte>>(frame))
                    return false;
                frames.push_back(std::get<std::vector<std::byte>>(std::move(frame)));
                return true;
            };
            if (!add(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
                    encodeReliableInterestBaseline(delivery->baseline))
                || !add(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
                    encodeLatestWinsSnapshot(delivery->view)))
                return false;
            if (wantActors
                && (!add(MessageClass::ReliableOperation, MessageKind::ReliableActorInterestBaseline,
                        encodeReliableActorInterestBaseline(actorDelivery->baseline))
                    || !add(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsActorSnapshot,
                        encodeLatestWinsActorSnapshot(actorDelivery->view))))
                return false;
            if (wantObjects
                && !add(MessageClass::ReliableOperation, MessageKind::ReliableInteractiveObjectInterestBaseline,
                    encodeReliableInteractiveObjectInterestBaseline(objectDelivery->baseline)))
                return false;
            if (wantCombat
                && !add(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsCombatSnapshot,
                    encodeLatestWinsCombatSnapshot(*combatDelivery)))
                return false;
            std::vector<OutboundQueueSet::AtomicMessage> messages;
            messages.reserve(frameCount);
            std::size_t nextIdx = 0;
            messages.push_back({ connection, TransportChannel::ReliableOrdered, frames[nextIdx++] });
            messages.push_back({ connection, TransportChannel::LatestWins, frames[nextIdx++] });
            if (wantActors)
            {
                messages.push_back({ connection, TransportChannel::ReliableOrdered, frames[nextIdx++] });
                messages.push_back({ connection, TransportChannel::LatestWins, frames[nextIdx++] });
            }
            if (wantObjects)
            {
                messages.push_back({ connection, TransportChannel::ReliableOrdered, frames[nextIdx++] });
            }
            if (wantCombat)
                messages.push_back({ connection, TransportChannel::LatestWins, frames[nextIdx++] });
            if (wantInventory && !appendInventoryInterestMessages(frames, messages, connection, *inventoryDelivery))
                return false;
            if (wantWeather && !appendWeatherMessages(frames, messages, connection, *weatherDelivery))
                return false;
            if (wantWorldTime && !appendWorldTimeMessage(frames, messages, connection, *worldTimeDelivery))
                return false;
            return mWiring->queues.enqueueMessagesAtomically(messages) == TransportResult::Accepted;
        }
        catch (...)
        {
            return false;
        }
    }

    bool ServerApplication::expireSessions(ServerTick tick) noexcept
    {
        while (true)
        {
            const auto before = mWiring->reducer.state();
            auto prepared = mWiring->lifecycle.prepareNextExpiration(mWiring->clock.now(), tick);
            if (const auto* error = std::get_if<ServerLifecycleError>(&prepared))
            {
                if (*error == ServerLifecycleError::DeadlineReached)
                    return true;
                return false;
            }
            auto* lifecycle = std::get_if<ServerLifecyclePreparation>(&prepared);
            if (!lifecycle)
                return false;
            const auto cancel = [this, id = lifecycle->id]() noexcept { (void)mWiring->lifecycle.cancel(id); };
            const auto* candidate = mWiring->lifecycle.candidateState(lifecycle->id);
            const auto revision = mWiring->lifecycle.candidateRevision(lifecycle->id);
            auto projected
                = candidate && revision ? projectInterestChanges(before, *candidate, tick, *revision, mWiring->nativeInventory && mWiring->nativeInventory->streamsPlayerAreas()) : std::nullopt;
            if (!projected)
            {
                cancel();
                return false;
            }
            std::vector<std::pair<TransportConnectionId, InterestDelivery>> routed;
            try
            {
                routed.reserve(projected->size());
                for (auto& delivery : *projected)
                {
                    auto target = mWiring->sessions.connectionForSession(delivery.targetSession);
                    if (!target)
                    {
                        cancel();
                        return false;
                    }
                    routed.emplace_back(*target, std::move(delivery));
                }
            }
            catch (...)
            {
                cancel();
                return false;
            }
            if (!admitInterestChangesAtomically(mWiring->queues, routed))
            {
                cancel();
                return false;
            }
            const auto expiredSession = lifecycle->session;
            if (!mWiring->lifecycle.commit(lifecycle->id) || !mWiring->joins.releasePrincipal(lifecycle->principal))
                return false;
            std::erase_if(mDialogueChoiceResults,
                [expiredSession](const auto& entry) { return entry.first.first == expiredSession; });
        }
    }

    bool ServerApplication::pump(ServerTick tick) noexcept
    {
        mHasOverdueTicks = false;
        if (!mRunning)
            return false;
        if (mWiring && mWiring->scripts && !mWiring->scripts->healthy())
        {
            mFailure = "server script delivery failed";
            return false;
        }
        std::array<TransportEvent, 128> events{};
        const auto result = mTransport.poll(events);
        if (result.result != TransportResult::Accepted)
        {
            mFailure = "transport poll failed";
            stop();
            return false;
        }
        if (!mWiring)
            return true;

        std::vector<TransportConnectionId> closedConnections;
        closedConnections.reserve(result.events);
        for (std::size_t index = 0; index < result.events; ++index)
        {
            const auto& event = events[index];
            if (event.kind == TransportEventKind::ConnectionAccepted)
            {
                if (!event.connection || !event.admissionScope
                    || mWiring->sessions.accept(*event.connection, *event.admissionScope)
                        != ConnectionSessionResult::Accepted)
                {
                    if (event.connection)
                    {
                        (void)failConnection(*event.connection, "connection admission rejected");
                        continue;
                    }
                    mFailure = "invalid connection event";
                    return false;
                }
            }
            else if (event.kind == TransportEventKind::ConnectionClosed && event.connection)
            {
                mRejectedCloseDeadlines.erase(*event.connection);
                closedConnections.push_back(*event.connection);
            }
            else if (event.kind == TransportEventKind::RuntimeFailed)
            {
                mFailure = "transport runtime failed";
                stop();
                return false;
            }
        }
        if (!closedConnections.empty() && !disconnectConnections(closedConnections, tick))
        {
            mFailure = "disconnect lifecycle failed";
            return false;
        }

        for (const auto connection : mWiring->sessions.connections())
        {
            const auto* session = mWiring->sessions.session(connection);
            if (session && session->state() == ServerSessionState::Rejected)
                continue;
            const auto timeout = mWiring->sessions.checkTimeout(connection);
            if (timeout == ConnectionSessionResult::TimedOut)
                (void)failConnection(connection, "connection timed out");
            else if (timeout != ConnectionSessionResult::Accepted)
            {
                mFailure = "session timeout check failed";
                return false;
            }
        }

        if (!expireSessions(tick))
        {
            mFailure = "expiration lifecycle failed";
            return false;
        }

        std::array<TransportMessage, TransportRuntime::MaxMessagesPerReceive> messages{};
        for (const auto connection : mWiring->sessions.connections())
        {
            const auto* currentSession = mWiring->sessions.session(connection);
            if (currentSession && currentSession->state() == ServerSessionState::Rejected)
                continue;
            bool closed = false;
            bool resyncRequested = false;
            for (int receivePass = 0; receivePass < 4 && !closed; ++receivePass)
            {
                const auto received = mTransport.receive(connection, messages);
                if (received.result != TransportResult::Accepted)
                {
                    (void)failConnection(connection, "transport receive failed");
                    closed = true;
                    break;
                }
                if (received.messages == 0)
                    break;
                for (std::size_t index = 0; index < received.messages; ++index)
                {
                    if (messages[index].channel == TransportChannel::PlayerControlLatest)
                    {
                        if (!receivePlayerControls(connection, messages[index]))
                        {
                            if (!disconnectConnection(connection, tick))
                            {
                                mFailure = "rejected player controls disconnect failed";
                                return false;
                            }
                            (void)failConnection(connection, "player controls rejected");
                            closed = true;
                            break;
                        }
                        continue;
                    }
                    if (messages[index].channel == TransportChannel::PresentationLatest)
                    {
                        if (!relayPose(connection, messages[index]))
                        {
                            if (!disconnectConnection(connection, tick))
                            {
                                mFailure = "rejected pose disconnect failed";
                                return false;
                            }
                            (void)failConnection(connection, "pose relay rejected");
                            closed = true;
                            break;
                        }
                        continue;
                    }
                    const auto* dispatchSession = mWiring->sessions.session(connection);
                    const auto* dispatchActive = dispatchSession && dispatchSession->sessionId()
                        ? mWiring->reducer.state().findActiveSession(*dispatchSession->sessionId())
                        : nullptr;
                    const auto* dispatchProfile
                        = dispatchActive ? mWiring->joins.characterProfile(dispatchActive->playerId()) : nullptr;
                    const bool needsDirectMutationSnapshot = !mDirectMutationBase
                        && (!dispatchProfile || dispatchProfile->lifecycle() != CharacterLifecycle::EstablishedCharacter);
                    std::optional<CanonicalServerState> beforeDispatch;
                    if (needsDirectMutationSnapshot)
                        beforeDispatch.emplace(mWiring->reducer.state());
                    const auto revisionBeforeDispatch = mWiring->reducer.canonicalRevision();
                    const auto dispatched = mWiring->sessions.dispatch(
                        connection, messages[index], mWiring->joins, mWiring->crypto, mWiring->intake, tick);
                    if (dispatched == ConnectionSessionResult::CommandSubmitted && beforeDispatch
                        && mWiring->reducer.canonicalRevision() != revisionBeforeDispatch)
                    {
                        mDirectMutationBase = std::move(*beforeDispatch);
                        mDirectMutationBaseRevision = revisionBeforeDispatch;
                    }
                    if (dispatched == ConnectionSessionResult::ProtocolRejected
                        || dispatched == ConnectionSessionResult::QueueRejected
                        || dispatched == ConnectionSessionResult::UnknownConnection)
                    {
                        // Retire the canonical session before discarding its connection.
                        // Otherwise its sensor report and interest target outlive eviction.
                        if (!disconnectConnection(connection, tick))
                        {
                            mFailure = "rejected connection disconnect failed";
                            return false;
                        }
                        (void)failConnection(connection, "connection dispatch rejected");
                        closed = true;
                        break;
                    }
                    if (dispatched == ConnectionSessionResult::ResyncRequested
                        || dispatched == ConnectionSessionResult::ResyncCoalesced)
                        resyncRequested = true;
                    if (dispatched == ConnectionSessionResult::Joined)
                    {
                        auto* joined = mWiring->sessions.session(connection);
                        if (!joined || !joined->principal() || !joined->sessionId()
                            || !mWiring->lifecycle.registerJoined(*joined->principal(), *joined->sessionId()))
                        {
                            (void)failConnection(connection, "lifecycle registration failed");
                            closed = true;
                            break;
                        }
                    }
                    else if (dispatched == ConnectionSessionResult::ResumePrepared)
                    {
                        if (!resumeConnection(connection, tick))
                        {
                            (void)failConnection(connection, "resume composition failed");
                            closed = true;
                            break;
                        }
                    }
                }
                if (received.messages < messages.size())
                    break;
            }
            if (closed)
                continue;
            if (resyncRequested && !resyncConnection(connection, tick))
            {
                (void)failConnection(connection, "resync composition failed");
                continue;
            }
            auto* session = mWiring->sessions.session(connection);
            if (session != nullptr && session->state() == ServerSessionState::AuthenticationPending)
            {
                const auto advanced
                    = mWiring->sessions.pollAuthentication(connection, mWiring->joins, mWiring->crypto, tick);
                if (advanced != ConnectionSessionResult::AuthenticationPending
                    && advanced != ConnectionSessionResult::Joined
                    && advanced != ConnectionSessionResult::ResumePrepared
                    && advanced != ConnectionSessionResult::SessionRejected)
                {
                    (void)failConnection(connection, "authentication rejected");
                    continue;
                }
                if (advanced == ConnectionSessionResult::Joined)
                {
                    session = mWiring->sessions.session(connection);
                    if (!session || !session->principal() || !session->sessionId()
                        || !mWiring->lifecycle.registerJoined(*session->principal(), *session->sessionId()))
                    {
                        (void)failConnection(connection, "lifecycle registration failed");
                        continue;
                    }
                }
                else if (advanced == ConnectionSessionResult::ResumePrepared && !resumeConnection(connection, tick))
                {
                    (void)failConnection(connection, "resume composition failed");
                    continue;
                }
            }
        }
        if ((mWiring->actorCatalog || mWiring->actors || mWiring->actorCollision)
            && (!mWiring->actorCatalog || !mWiring->actors || !mWiring->actorCollision))
        {
            mFailure = "actor composition incomplete";
            return false;
        }
        if ((mWiring->interactiveObjectCatalog || mWiring->interactiveObjects)
            && (!mWiring->interactiveObjectCatalog || !mWiring->interactiveObjects))
        {
            mFailure = "interactive object composition incomplete";
            return false;
        }
        if ((mWiring->nativeInventory && (mWiring->inventory || mWiring->itemCatalog))
            || mWiring->nativeInventory != mWiring->sessions.nativeInventoryService()
            || mWiring->nativeInventory != mWiring->reducer.nativeInventoryAuthority()
            || ((mWiring->itemCatalog || mWiring->inventory) && (!mWiring->itemCatalog || !mWiring->inventory)))
        {
            mFailure = "inventory composition incomplete";
            return false;
        }
        if ((mWiring->globalCatalog || mWiring->world) && (!mWiring->globalCatalog || !mWiring->world))
        {
            mFailure = "world content wiring is incomplete";
            return false;
        }
        if ((mWiring->scriptStateCatalog || mWiring->scriptState)
            && (!mWiring->scriptStateCatalog || !mWiring->scriptState))
        {
            mFailure = "script state wiring is incomplete";
            return false;
        }
        const bool anyCombat = mWiring->combat || mWiring->meleeWeapons || mWiring->playerCombatTemplate
            || mWiring->meleeSettings || mWiring->meleePolicy || mWiring->meleeContact || mWiring->directMagic
            || mWiring->securitySettings;
        if (anyCombat
            && (!mWiring->combat || !mWiring->actors || !mWiring->meleeSettings || !mWiring->inventory
                || !mWiring->itemCatalog || !mWiring->meleeWeapons || !mWiring->playerCombatTemplate
                || !mWiring->meleePolicy || !mWiring->meleeContact || !mWiring->directMagic
                || !mWiring->securitySettings))
        {
            mFailure = "combat composition incomplete";
            return false;
        }
        if (mWiring->meleePolicy && mWiring->meleePolicy->difficulty != mConfig.combatDifficulty)
        {
            mFailure = "combat difficulty composition mismatch";
            return false;
        }
        if (mWiring->meleeContactHistory && (mWiring->meleeContact != mWiring->meleeContactHistory || !mWiring->actors))
        {
            mFailure = "melee contact history composition incomplete";
            return false;
        }
        if (mWiring->scripts && !mWiring->scripts->healthy())
        {
            mFailure = "server script delivery failed";
            return false;
        }
        const auto pumpedCommands = mWiring->intake.pump(mWiring->nativeInventory
            ? TickPumpMode::SingleTick : TickPumpMode::CatchUpBatch);
        if (!pumpedCommands)
        {
            mFailure = "command intake failed";
            return false;
        }
        mHasOverdueTicks = pumpedCommands.dueTickLag() > 1;
        for (const auto& batch : pumpedCommands.batches())
        {
            ServerScriptPumpResult pumpedScripts;
            if (mWiring->scripts)
            {
                pumpedScripts = mWiring->scripts->pump(batch.scheduledTick().value());
                if (!pumpedScripts)
                {
                    mFailure = "server script command pump failed";
                    return false;
                }
            }
            const auto before = mDirectMutationBase ? *mDirectMutationBase : mWiring->reducer.state();
            const auto revisionBefore = mDirectMutationBaseRevision.value_or(mWiring->reducer.canonicalRevision());
            if (mWiring->nativeInventory) mWiring->nativeInventory->synchronizeCells(mWiring->reducer.state());
            mDirectMutationBase.reset();
            mDirectMutationBaseRevision.reset();
            CanonicalCommandWorlds commandWorlds{ .interactiveObjects = mWiring->interactiveObjects,
                .interactiveObjectCatalog = mWiring->interactiveObjectCatalog,
                .inventory = mWiring->inventory,
                .itemCatalog = mWiring->itemCatalog,
                .combat = mWiring->combat,
                .actors = mWiring->actors,
                .meleeWeapons = mWiring->meleeWeapons,
                .meleeSettings = mWiring->meleeSettings,
                .meleePolicy = mWiring->meleePolicy,
                .meleeContact = mWiring->meleeContact,
                .directMagic = mWiring->directMagic,
                .securitySettings = mWiring->securitySettings };
            commandWorlds.world = mWiring->world;
            commandWorlds.globalCatalog = mWiring->globalCatalog;
            commandWorlds.scriptState = mWiring->scriptState;
            commandWorlds.scriptStateCatalog = mWiring->scriptStateCatalog;
            auto prepared = mWiring->reducer.prepareTick(batch, commandWorlds, pumpedScripts.commands());
            if (!prepared.result())
            {
                mFailure = "command reduction failed: tick=" + std::to_string(batch.scheduledTick().value().value())
                    + " preparation=" + std::to_string(static_cast<unsigned>(prepared.result().error()));
                return false;
            }
            std::vector<std::pair<TransportConnectionId, InterestDelivery>> routed;
            std::vector<std::pair<TransportConnectionId, LatestWinsSnapshot>> routedViews;
            std::vector<std::pair<TransportConnectionId, ActorInterestBaselineDelivery>> actorBaselines;
            std::vector<std::pair<TransportConnectionId, InteractiveObjectInterestBaselineDelivery>> objectBaselines;
            std::vector<std::pair<TransportConnectionId, InventoryInterestDelivery>> inventoryBaselines;
            std::vector<std::pair<TransportConnectionId, WeatherStateDelivery>> weatherUpdates;
            std::vector<std::pair<TransportConnectionId, ReliableWorldTimeState>> worldTimeUpdates;
            std::vector<CellId> changedObjectCells;
            const auto dispositions = prepared.result().dispositions();
            const auto commands = batch.commands();
            auto waitRestConsentsCandidate = mWaitRestConsents;
            std::erase_if(waitRestConsentsCandidate, [&](const auto& entry) {
                const auto* active = prepared.candidateState().findActiveSession(entry.first);
                const auto connection = active ? mWiring->sessions.connectionForSession(entry.first) : std::nullopt;
                return !active || active->sessionGeneration() != entry.second.generation || !connection
                    || !supportsWaitRest(*connection);
            });
            for (std::size_t index = 0; index < dispositions.size(); ++index)
            {
                const auto* waitRest = std::get_if<WaitRestCommandProposal>(&commands[index].proposal().payload());
                if (waitRest && dispositions[index].disposition() == CommandDisposition::Applied)
                {
                    const auto& proposal = commands[index].proposal();
                    waitRestConsentsCandidate.insert_or_assign(proposal.sessionId(),
                        RetainedWaitRestConsent{ proposal.sessionGeneration(), waitRest->request() });
                }
            }
            std::optional<WaitRestRequest> waitRestCommit;
            if (!prepared.candidateState().activeSessions().empty()
                && waitRestConsentsCandidate.size() == prepared.candidateState().activeSessions().size())
            {
                const auto& first = waitRestConsentsCandidate.begin()->second.request;
                const bool unanimous = std::ranges::all_of(
                    prepared.candidateState().activeSessions(), [&](const CanonicalSessionProgress& active) {
                        const auto found = waitRestConsentsCandidate.find(active.sessionId());
                        return found != waitRestConsentsCandidate.end()
                            && found->second.generation == active.sessionGeneration() && found->second.request == first;
                    });
                if (unanimous)
                    waitRestCommit = first;
            }
            std::vector<ServerCommandProposal> playerControls;
            for (const auto& [session, retained] : mLatestControls) if (retained.pending)
            {
                const auto& sample = retained.sample;
                const auto& header = sample.header().commandHeader();
                const auto& input = std::get<PlayerLocomotionInput>(sample.body());
                playerControls.emplace_back(header.sessionId(), header.sessionGeneration(), header.commandSequence(),
                    header.commandId(), header.observedCanonicalRevision(), *sample.header().entityPrecondition(),
                    PlayerLocomotionCommandProposal(input.inputTick(), input.inputSequence(), input.intent()));
            }
            if (!mWiring->reducer.stageNativeDoorStep(prepared, batch.scheduledTick().value(),
                    1.f / ServerTicksPerSecond, waitRestCommit, playerControls))
            {
                mFailure = "native tick scheduling failed";
                return false;
            }
            const bool doorsOnly = prepared.candidateNativeInventory()
                && prepared.candidateNativeInventory()->changesDoorsOnly();
            bool refreshInventoryBaselines = prepared.candidateNativeInventory()
                && prepared.candidateNativeInventory()->changesInventory() && !doorsOnly;
            auto dialogueChoiceResultsCandidate = mDialogueChoiceResults;
            std::erase_if(dialogueChoiceResultsCandidate, [&prepared](const auto& entry) {
                const auto* active = prepared.candidateState().findActiveSession(entry.first.first);
                return active && !active->containsFinalizedCommandId(entry.first.second);
            });
            std::vector<std::pair<TransportConnectionId, ReliableDialogueChoiceResult>> dialogueChoiceResults;
            for (std::size_t index = 0; index < dispositions.size(); ++index)
            {
                const auto* interaction
                    = std::get_if<InteractiveObjectCommandProposal>(&commands[index].proposal().payload());
                if (interaction && dispositions[index].disposition() == CommandDisposition::Applied
                    && std::ranges::find(changedObjectCells, interaction->cell()) == changedObjectCells.end())
                    changedObjectCells.push_back(interaction->cell());
                if (interaction && dispositions[index].disposition() == CommandDisposition::Applied
                    && (interaction->kind() == ObjectInteractionKind::PickLock
                        || interaction->kind() == ObjectInteractionKind::DisarmTrap))
                    refreshInventoryBaselines = true;
                if (std::holds_alternative<InventoryCommandProposal>(commands[index].proposal().payload()))
                    refreshInventoryBaselines = true;
                if (std::holds_alternative<MeleeAttackCommandProposal>(commands[index].proposal().payload())
                    && dispositions[index].disposition() == CommandDisposition::Applied)
                    refreshInventoryBaselines = true;
                if (std::holds_alternative<MagicUseCommandProposal>(commands[index].proposal().payload())
                    && dispositions[index].disposition() == CommandDisposition::Applied)
                    refreshInventoryBaselines = true;
                const auto* dialogue
                    = std::get_if<DialogueChoiceCommandProposal>(&commands[index].proposal().payload());
                if (!dialogue)
                    continue;
                const auto& proposal = commands[index].proposal();
                const auto key = std::pair{ proposal.sessionId(), proposal.commandId() };
                const bool duplicate = dispositions[index].disposition() == CommandDisposition::DuplicateCommandId
                    || dispositions[index].disposition() == CommandDisposition::AlreadyFinalized;
                DialogueChoiceDisposition dialogueDisposition = DialogueChoiceDisposition::Rejected;
                if (duplicate)
                {
                    const auto retained = dialogueChoiceResultsCandidate.find(key);
                    if (retained != dialogueChoiceResultsCandidate.end()
                        && retained->second.choice == dialogue->choice())
                        dialogueDisposition = retained->second.disposition;
                }
                else
                {
                    switch (dispositions[index].disposition())
                    {
                        case CommandDisposition::Applied:
                            dialogueDisposition = DialogueChoiceDisposition::Committed;
                            break;
                        case CommandDisposition::UnknownDialogueChoice:
                            dialogueDisposition = DialogueChoiceDisposition::UnknownChoice;
                            break;
                        case CommandDisposition::DialogueChoiceIneligible:
                            dialogueDisposition = DialogueChoiceDisposition::Ineligible;
                            break;
                        default:
                            dialogueDisposition = DialogueChoiceDisposition::Rejected;
                            break;
                    }
                    if (dispositions[index].acknowledgementAdvanced())
                    {
                        if (!dialogueChoiceResultsCandidate.contains(key)
                            && dialogueChoiceResultsCandidate.size() >= MaximumRetainedDialogueChoiceResults)
                        {
                            mFailure = "dialogue choice result capacity exceeded";
                            return false;
                        }
                        dialogueChoiceResultsCandidate.insert_or_assign(
                            key, RetainedDialogueChoiceResult{ dialogue->choice(), dialogueDisposition });
                    }
                }
                const auto connection = mWiring->sessions.connectionForSession(proposal.sessionId());
                if (!connection || !supportsDialogueChoices(*connection))
                {
                    mFailure = "dialogue choice result target missing";
                    return false;
                }
                dialogueChoiceResults.emplace_back(*connection,
                    ReliableDialogueChoiceResult{ proposal.sessionId(), proposal.sessionGeneration(),
                        proposal.commandSequence(), proposal.commandId(), dialogue->choice(), dialogueDisposition,
                        duplicate, prepared.candidateRevision() });
            }
            if (prepared.candidateRevision() != revisionBefore)
            {
                auto projected = projectInterestChanges(
                    before, prepared.candidateState(), batch.scheduledTick().value(), prepared.candidateRevision(),
                    mWiring->nativeInventory && mWiring->nativeInventory->streamsPlayerAreas(),
                    mWiring->nativeInventory, prepared.candidateNativeInventory());
                if (!projected)
                {
                    mFailure = "observation projection failed";
                    return false;
                }
                routed.reserve(projected->size());
                for (auto& delivery : *projected)
                {
                    auto connection = mWiring->sessions.connectionForSession(delivery.targetSession);
                    if (!connection)
                    {
                        mFailure = "observation target missing";
                        return false;
                    }
                    routed.emplace_back(*connection, std::move(delivery));
                }
                auto views = projectInterestViews(
                    prepared.candidateState(), batch.scheduledTick().value(), prepared.candidateRevision(),
                    mWiring->nativeInventory && mWiring->nativeInventory->streamsPlayerAreas(),
                    mWiring->nativeInventory, prepared.candidateNativeInventory());
                if (!views)
                {
                    mFailure = "movement view projection failed";
                    return false;
                }
                routedViews.reserve(views->size());
                for (auto& delivery : *views)
                {
                    auto connection = mWiring->sessions.connectionForSession(delivery.first);
                    if (!connection)
                    {
                        mFailure = "movement view target missing";
                        return false;
                    }
                    routedViews.emplace_back(*connection, std::move(delivery.second));
                }
                if (mWiring->actors && !(mWiring->nativeInventory && mWiring->actors->actors().empty()))
                    for (const auto& target : prepared.candidateState().activeSessions())
                    {
                        const auto connection = mWiring->sessions.connectionForSession(target.sessionId());
                        const auto* oldSession = before.findActiveSession(target.sessionId());
                        const auto* oldPlayer = oldSession ? before.findPlayer(oldSession->playerId()) : nullptr;
                        const auto* newPlayer = prepared.candidateState().findPlayer(target.playerId());
                        if (!connection || !oldPlayer || !newPlayer
                            || oldPlayer->transform().cell() == newPlayer->transform().cell()
                            || !supportsActors(*connection))
                            continue;
                        auto baseline = projectActorInterestBaseline(prepared.candidateState(), *mWiring->actors,
                            target.sessionId(), batch.scheduledTick().value(), prepared.candidateRevision());
                        if (!baseline)
                        {
                            mFailure = "actor baseline projection failed";
                            return false;
                        }
                        actorBaselines.emplace_back(*connection, std::move(*baseline));
                    }
                if (mWiring->interactiveObjects)
                    for (const auto& target : prepared.candidateState().activeSessions())
                    {
                        const auto connection = mWiring->sessions.connectionForSession(target.sessionId());
                        const auto* oldSession = before.findActiveSession(target.sessionId());
                        const auto* oldPlayer = oldSession ? before.findPlayer(oldSession->playerId()) : nullptr;
                        const auto* newPlayer = prepared.candidateState().findPlayer(target.playerId());
                        const bool changedCell
                            = oldPlayer && newPlayer && oldPlayer->transform().cell() != newPlayer->transform().cell();
                        const bool objectChangedInCell = newPlayer
                            && std::ranges::find(changedObjectCells, newPlayer->transform().cell())
                                != changedObjectCells.end();
                        if (!connection || !newPlayer || (!changedCell && !objectChangedInCell)
                            || !supportsInteractiveObjects(*connection))
                            continue;
                        const auto& projectedObjects = prepared.candidateInteractiveObjects()
                            ? *prepared.candidateInteractiveObjects()
                            : *mWiring->interactiveObjects;
                        auto baseline
                            = projectInteractiveObjectInterestBaseline(prepared.candidateState(), projectedObjects,
                                target.sessionId(), batch.scheduledTick().value(), prepared.candidateRevision());
                        if (!baseline)
                        {
                            mFailure = "interactive object baseline projection failed";
                            return false;
                        }
                        objectBaselines.emplace_back(*connection, std::move(*baseline));
                    }
                const auto changedDoors = prepared.candidateNativeInventory()
                    ? prepared.candidateNativeInventory()->changedDoorCells()
                    : std::span<const CellId>{};
                const auto seesChangedDoor = [&](const CellId& viewerCell) {
                    if (changedDoors.empty())
                        return false;
                    for (const auto& doorCell : changedDoors)
                    {
                        if (doorCell == viewerCell)
                            return true;
                        const auto* viewerExt = viewerCell.asExterior();
                        const auto* doorExt = doorCell.asExterior();
                        if (viewerExt && doorExt && viewerExt->worldspace() == doorExt->worldspace()
                            && std::abs(static_cast<std::int64_t>(viewerExt->gridX()) - doorExt->gridX()) <= 1
                            && std::abs(static_cast<std::int64_t>(viewerExt->gridY()) - doorExt->gridY()) <= 1)
                            return true;
                    }
                    return false;
                };
                if (mWiring->inventory || mWiring->nativeInventory)
                    for (const auto& target : prepared.candidateState().activeSessions())
                    {
                        const auto connection = mWiring->sessions.connectionForSession(target.sessionId());
                        const auto* oldSession = before.findActiveSession(target.sessionId());
                        const auto* oldPlayer = oldSession ? before.findPlayer(oldSession->playerId()) : nullptr;
                        const auto* newPlayer = prepared.candidateState().findPlayer(target.playerId());
                        const bool changedCell
                            = oldPlayer && newPlayer && oldPlayer->transform().cell() != newPlayer->transform().cell();
                        const bool doorRefreshForSession
                            = doorsOnly && newPlayer && seesChangedDoor(newPlayer->transform().cell());
                        if (!connection || !newPlayer
                            || (!changedCell && !refreshInventoryBaselines && !doorRefreshForSession
                                && !(mWiring->nativeInventory && mWiring->nativeInventory->hasActorMotion()))
                            || !supportsInventory(*connection))
                            continue;
                        const bool equipmentOnly = !changedCell && !refreshInventoryBaselines && !doorRefreshForSession
                            && mWiring->nativeInventory && mWiring->nativeInventory->hasActorMotion();
                        const bool groundDoorsOnly = !changedCell && !refreshInventoryBaselines && doorRefreshForSession;
                        auto baseline = mWiring->nativeInventory
                            ? (equipmentOnly
                                ? mWiring->nativeInventory->projectEquipmentMotion(prepared.candidateState(), target.sessionId(),
                                    batch.scheduledTick().value(), prepared.candidateRevision(), prepared.candidateNativeInventory())
                                : mWiring->nativeInventory->projectInventory(prepared.candidateState(), target.sessionId(),
                                    batch.scheduledTick().value(), prepared.candidateRevision(), prepared.candidateNativeInventory()))
                            : projectInventoryInterestBaseline(prepared.candidateState(),
                                prepared.candidateInventory() ? *prepared.candidateInventory() : *mWiring->inventory,
                                target.sessionId(), batch.scheduledTick().value(), prepared.candidateRevision());
                        if (!baseline)
                        {
                            mFailure = "inventory baseline projection failed";
                            return false;
                        }
                        if (equipmentOnly)
                        { baseline->playerInventory.clear(); baseline->containers.clear(); baseline->groundItems.clear(); }
                        else if (groundDoorsOnly)
                        { baseline->containers.clear(); }
                        inventoryBaselines.emplace_back(*connection, std::move(*baseline));
                    }
            }
            std::optional<CanonicalCombatWorld> combatCandidate;
            std::optional<CanonicalInventoryWorld> combatInventoryCandidate;
            std::vector<AuthoritativeActorMeleeEvent> authoritativeActorEvents;
            std::vector<AuthoritativeMagicEffectEvent> authoritativeMagicEffectEvents(
                prepared.magicEffectEvents().begin(), prepared.magicEffectEvents().end());
            if (mWiring->combat)
            {
                const auto& baseCombat = prepared.candidateCombat() ? *prepared.candidateCombat() : *mWiring->combat;
                const auto& baseInventory
                    = prepared.candidateInventory() ? *prepared.candidateInventory() : *mWiring->inventory;
                auto advancedCombat = advanceAuthoritativeCombat(baseCombat, baseInventory, *mWiring->itemCatalog,
                    *mWiring->meleeWeapons, prepared.candidateState(), *mWiring->actors, *mWiring->meleeSettings,
                    combatSimulationPolicy(mConfig.tickIntervalMilliseconds, mWiring->meleePolicy->difficulty),
                    batch.scheduledTick().value(), mWiring->directMagic);
                auto* step = std::get_if<CombatSimulationStep>(&advancedCombat);
                if (!step)
                {
                    mFailure = "combat simulation failed";
                    return false;
                }
                combatCandidate.emplace(std::move(step->combat));
                if (step->inventory)
                    combatInventoryCandidate.emplace(std::move(*step->inventory));
                authoritativeActorEvents = std::move(step->events);
                authoritativeMagicEffectEvents.insert(authoritativeMagicEffectEvents.end(),
                    std::make_move_iterator(step->magicEffectEvents.begin()),
                    std::make_move_iterator(step->magicEffectEvents.end()));
            }
            std::optional<CanonicalActorWorld> actorCandidate;
            std::vector<std::pair<TransportConnectionId, LatestWinsActorSnapshot>> actorViews;
            if (mWiring->actors && !(mWiring->nativeInventory && mWiring->actors->actors().empty()))
            {
                auto advanced = combatCandidate
                    ? advanceActorSimulation(*mWiring->actors, *mWiring->actorCatalog, prepared.candidateState(),
                          *combatCandidate, batch.scheduledTick().value(), mConfig.contentManifest.movementProfile(),
                          *mWiring->actorCollision)
                    : advanceActorSimulation(*mWiring->actors, *mWiring->actorCatalog, prepared.candidateState(),
                          batch.scheduledTick().value(), mConfig.contentManifest.movementProfile(),
                          *mWiring->actorCollision);
                auto* candidate = std::get_if<CanonicalActorWorld>(&advanced);
                if (!candidate)
                {
                    mFailure = "actor simulation failed";
                    return false;
                }
                actorCandidate.emplace(std::move(*candidate));
                for (const auto& target : prepared.candidateState().activeSessions())
                {
                    const auto connection = mWiring->sessions.connectionForSession(target.sessionId());
                    if (!connection || !supportsActors(*connection))
                        continue;
                    auto view = projectActorInterestView(prepared.candidateState(), *actorCandidate, target.sessionId(),
                        batch.scheduledTick().value(), prepared.candidateRevision());
                    if (!view)
                    {
                        mFailure = "actor view projection failed";
                        return false;
                    }
                    actorViews.emplace_back(*connection, std::move(*view));
                }
            }
            bool waitRestApplied = false;
            if (waitRestCommit)
            {
                if (mWiring->nativeInventory && mWiring->nativeInventory->hasNativeCombat())
                {
                    if (!mWiring->world)
                    {
                        mFailure = "native wait/rest requires world time";
                        return false;
                    }
                    waitRestApplied = prepared.candidateNativeInventory()
                        && prepared.candidateNativeInventory()->waitRestApplied();
                }
                else
                {
                    if (!mWiring->combat || !mWiring->actors || !mWiring->meleeSettings)
                    {
                        mFailure = "wait/rest composition incomplete";
                        return false;
                    }
                    const auto& baseCombat = combatCandidate ? *combatCandidate : *mWiring->combat;
                    const auto& baseActors = actorCandidate ? *actorCandidate : *mWiring->actors;
                    auto recovered = applyAuthoritativeWaitRestRecovery(baseCombat, prepared.candidateState(), baseActors,
                        *mWiring->meleeSettings, waitRestCommit->hours(), waitRestCommit->mode());
                    if (auto* value = std::get_if<CanonicalCombatWorld>(&recovered))
                    {
                        combatCandidate = std::move(*value);
                        waitRestApplied = true;
                    }
                }
                if (!waitRestApplied)
                {
                    waitRestCommit.reset();
                    waitRestConsentsCandidate.clear();
                }
            }
            std::optional<CanonicalWorldState> worldCandidate;
            if (mWiring->world)
            {
                const auto& baseWorld = prepared.candidateWorld() ? *prepared.candidateWorld() : *mWiring->world;
                if (mWiring->nativeEnvironment)
                {
                    try
                    {
                        worldCandidate = mWiring->nativeEnvironment->advance(baseWorld,
                            batch.scheduledTick().value(), waitRestApplied ? waitRestCommit->hours() : 0);
                    }
                    catch (const std::exception& error)
                    {
                        std::fprintf(stderr, "native environment advance failed: %.256s\n", error.what());
                        mFailure = "native environment advance failed";
                        return false;
                    }
                }
                else
                {
                    auto advancedWorld = advanceCanonicalWorldTime(
                        baseWorld, batch.scheduledTick().value(), mConfig.tickIntervalMilliseconds);
                    auto* worldValue = std::get_if<CanonicalWorldState>(&advancedWorld);
                    if (!worldValue)
                    {
                        mFailure = "world time simulation failed";
                        return false;
                    }
                    auto advancedWeather = advanceCanonicalWeather(*worldValue, batch.scheduledTick().value());
                    auto* weatherValue = std::get_if<CanonicalWorldState>(&advancedWeather);
                    if (!weatherValue)
                    {
                        mFailure = "weather simulation failed";
                        return false;
                    }
                    if (waitRestApplied)
                    {
                        auto advancedWaitRest = advanceCanonicalWorldTimeByHours(
                            *weatherValue, batch.scheduledTick().value(), waitRestCommit->hours());
                        auto* waitedWorld = std::get_if<CanonicalWorldState>(&advancedWaitRest);
                        if (!waitedWorld)
                        {
                            mFailure = "wait/rest world time advance failed";
                            return false;
                        }
                        worldCandidate.emplace(std::move(*waitedWorld));
                    }
                    else
                        worldCandidate.emplace(std::move(*weatherValue));
                }
            }
            std::vector<std::pair<TransportConnectionId, LatestWinsCombatSnapshot>> combatViews;
            std::vector<std::pair<TransportConnectionId, ReliableCombatEventBatch>> combatEvents;
            if (mWiring->nativeInventory && mWiring->nativeInventory->hasNativeCombat())
            {
                for (const auto& target : prepared.candidateState().activeSessions())
                {
                    const auto connection = mWiring->sessions.connectionForSession(target.sessionId());
                    if (!connection || !supportsCombat(*connection)) continue;
                    auto view = mWiring->nativeInventory->projectCombat(prepared.candidateState(),
                        target.sessionId(), batch.scheduledTick().value(), prepared.candidateRevision(),
                        prepared.candidateNativeInventory());
                    if (!view) { mFailure = "native combat projection failed"; return false; }
                    combatViews.emplace_back(*connection, std::move(*view));
                    auto events = mWiring->nativeInventory->projectCombatEvents(prepared.candidateState(),
                        target.sessionId(), batch.scheduledTick().value(), prepared.candidateRevision(),
                        prepared.candidateNativeInventory());
                    if (events)
                    {
                        const auto* session = mWiring->sessions.session(*connection);
                        const auto& hello = session->negotiatedHello();
                        const bool applications = hello && std::ranges::binary_search(
                            hello->negotiatedCapabilities(), spellApplicationPresentationCapability());
                        const bool extended = hello && std::ranges::binary_search(
                            hello->negotiatedCapabilities(), extendedSpellSourcesCapability());
                        auto cues = std::vector<MagicImpactCue>(events->magicImpactCues().begin(), events->magicImpactCues().end());
                        std::erase_if(cues, [applications, extended](const auto& cue) {
                            if (!extended && cue.ordinal >= 8) return true;
                            return applications ? (cue.presentation == 0 && cue.range == 3) : cue.presentation != 0;
                        });
                        auto filtered = ReliableCombatEventBatch::create(events->targetSessionId(),
                            events->targetSessionGeneration(), events->serverTick(), events->canonicalRevision(),
                            events->events(), events->actorEvents(), events->magicEvents(), events->magicEffectEvents(), cues);
                        auto* value = std::get_if<ReliableCombatEventBatch>(&filtered);
                        if (!value) { mFailure = "native spell presentation projection failed"; return false; }
                        combatEvents.emplace_back(*connection, std::move(*value));
                    }
                }
            }
            else if (mWiring->combat)
            {
                const auto& projectedCombat = combatCandidate ? *combatCandidate : *mWiring->combat;
                const auto& projectedActors = actorCandidate ? *actorCandidate : *mWiring->actors;
                for (const auto& target : prepared.candidateState().activeSessions())
                {
                    const auto connection = mWiring->sessions.connectionForSession(target.sessionId());
                    if (!connection || !supportsCombat(*connection))
                        continue;
                    auto view = projectCombatSnapshot(prepared.candidateState(), projectedActors, projectedCombat,
                        target.sessionId(), batch.scheduledTick().value(), prepared.candidateRevision());
                    auto eventBatch = projectCombatEvents(prepared.candidateState(), projectedActors,
                        target.sessionId(), batch.scheduledTick().value(), prepared.candidateRevision(),
                        prepared.combatEvents(), authoritativeActorEvents, prepared.magicEvents(),
                        authoritativeMagicEffectEvents);
                    if (!view || !eventBatch)
                    {
                        mFailure = "combat projection failed";
                        return false;
                    }
                    combatViews.emplace_back(*connection, std::move(*view));
                    combatEvents.emplace_back(*connection, std::move(*eventBatch));
                }
            }
            if (combatInventoryCandidate)
            {
                for (const auto& target : prepared.candidateState().activeSessions())
                {
                    const auto connection = mWiring->sessions.connectionForSession(target.sessionId());
                    if (!connection || !supportsInventory(*connection))
                        continue;
                    auto baseline
                        = projectInventoryInterestBaseline(prepared.candidateState(), *combatInventoryCandidate,
                            target.sessionId(), batch.scheduledTick().value(), prepared.candidateRevision());
                    if (!baseline)
                    {
                        mFailure = "combat inventory projection failed";
                        return false;
                    }
                    const auto existing = std::ranges::find(inventoryBaselines, *connection,
                        &std::pair<TransportConnectionId, InventoryInterestDelivery>::first);
                    if (existing == inventoryBaselines.end())
                        inventoryBaselines.emplace_back(*connection, std::move(*baseline));
                    else
                        existing->second = std::move(*baseline);
                }
            }
            if (!mWiring->reducer.stageSimulationCandidates(prepared, mWiring->inventory,
                    std::move(combatInventoryCandidate), mWiring->combat, std::move(combatCandidate), mWiring->actors,
                    std::move(actorCandidate), mWiring->world, std::move(worldCandidate)))
            {
                mFailure = "simulation candidate staging failed";
                return false;
            }
            if (prepared.candidateWorld())
            {
                for (const auto& target : prepared.candidateState().activeSessions())
                {
                    const auto connection = mWiring->sessions.connectionForSession(target.sessionId());
                    if (!connection || !supportsWeather(*connection))
                        continue;
                    auto delivery
                        = projectWeatherUpdate(*mWiring->world, *prepared.candidateWorld(), target.sessionId(),
                            target.sessionGeneration(), batch.scheduledTick().value(), prepared.candidateRevision());
                    if (!delivery)
                    {
                        mFailure = "weather projection failed";
                        return false;
                    }
                    if (!delivery->chunks.empty())
                        weatherUpdates.emplace_back(*connection, std::move(*delivery));
                }
                const auto ticksPerSecond = std::max<std::uint64_t>(
                    1, (1000 + mConfig.tickIntervalMilliseconds - 1) / mConfig.tickIntervalMilliseconds);
                if (waitRestApplied || batch.scheduledTick().value().value() % ticksPerSecond == 0)
                {
                    for (const auto& target : prepared.candidateState().activeSessions())
                    {
                        const auto connection = mWiring->sessions.connectionForSession(target.sessionId());
                        if (!connection || !supportsWorldTime(*connection))
                            continue;
                        auto state = projectWorldTimeUpdate(*prepared.candidateWorld(), target.sessionId(),
                            target.sessionGeneration(), batch.scheduledTick().value(), prepared.candidateRevision());
                        if (!state)
                        {
                            mFailure = "world time projection failed";
                            return false;
                        }
                        worldTimeUpdates.emplace_back(*connection, std::move(*state));
                    }
                }
            }
            std::vector<std::pair<TransportConnectionId, ReliableAmbientBatch>> ambient;
            if (mWiring->nativeInventory && mWiring->nativeInventory->hasSharedScript())
                for (const auto& target : prepared.candidateState().activeSessions())
                {
                    const auto connection = mWiring->sessions.connectionForSession(target.sessionId());
                    const auto* session = connection ? mWiring->sessions.session(*connection) : nullptr;
                    if (!session || !session->negotiatedHello() || !std::ranges::binary_search(
                            session->negotiatedHello()->negotiatedCapabilities(), ambientPresentationCapability())) continue;
                    auto output = mWiring->nativeInventory->projectAmbient(prepared.candidateState(), target.sessionId(),
                        batch.scheduledTick().value(), prepared.candidateRevision(), prepared.candidateNativeInventory());
                    if (output) ambient.emplace_back(*connection, std::move(*output));
                }
            auto personalViewsCandidate = mPersonalDialogueViews;
            std::erase_if(personalViewsCandidate, [&](const auto& entry) {
                const auto id = SessionId::fromValue(entry.first.first);
                const auto* session = id ? prepared.candidateState().findActiveSession(*id) : nullptr;
                return !session || session->sessionGeneration() != entry.second.targetSessionGeneration;
            });
            std::vector<SessionId> dialogueFeedback;
            for (size_t i = 0; i < dispositions.size(); ++i)
                if (dispositions[i].acknowledgementAdvanced())
                {
                    if (const auto* dialogue = std::get_if<DialogueIntentCommandProposal>(&commands[i].proposal().payload()))
                    {
                        if (dialogue->command.intent.topic != StockDialogueOpen
                            && dialogue->command.intent.topic != StockDialogueClose)
                            dialogueFeedback.push_back(commands[i].proposal().sessionId());
                    }
                    else if (std::holds_alternative<PartyCommandProposal>(commands[i].proposal().payload()))
                        dialogueFeedback.push_back(commands[i].proposal().sessionId());
                }
            std::vector<std::pair<TransportConnectionId, ReliablePersonalDialogue>> personal;
            if (mWiring->nativeInventory && mWiring->nativeInventory->hasPersonalDialogue())
                for (const auto& target : prepared.candidateState().activeSessions())
                {
                    const auto connection = mWiring->sessions.connectionForSession(target.sessionId());
                    const auto* session = connection ? mWiring->sessions.session(*connection) : nullptr;
                    if (!session || !session->negotiatedHello()
                        || !std::ranges::binary_search(
                            session->negotiatedHello()->negotiatedCapabilities(), personalDialogueCapability()))
                        continue;
                    for (auto& view : mWiring->nativeInventory->projectPersonalDialogue(prepared.candidateState(),
                             target.sessionId(), batch.scheduledTick().value(), prepared.candidateRevision(),
                             prepared.candidateNativeInventory()))
                    {
                        const auto key = std::pair{ target.sessionId().value(), view.story };
                        const auto found = personalViewsCandidate.find(key);
                        auto stable = view;
                        stable.response.clear();
                        stable.messages.clear();
                        stable.goodbye = false;
                        stable.speakerTopics.reset();
                        auto comparison = stable;
                        if (found != personalViewsCandidate.end())
                        {
                            comparison.serverTick = found->second.serverTick;
                            comparison.canonicalRevision = found->second.canonicalRevision;
                        }
                        const bool feedback
                            = std::ranges::find(dialogueFeedback, target.sessionId()) != dialogueFeedback.end();
                        if (found == personalViewsCandidate.end() || comparison != found->second
                            || !view.response.empty() || !view.messages.empty() || view.goodbye
                            || view.speakerTopics.has_value() || feedback)
                        {
                            personalViewsCandidate.insert_or_assign(key, std::move(stable));
                            personal.emplace_back(*connection, std::move(view));
                        }
                    }
                }
            if (!admitCombinedInterestTickAtomically(mWiring->queues, routed, routedViews, actorBaselines, actorViews,
                    objectBaselines, inventoryBaselines, combatViews, combatEvents, dialogueChoiceResults,
                    weatherUpdates, worldTimeUpdates, ambient, personal))
            {
                mFailure = changedObjectCells.empty() ? "tick output admission failed"
                                                      : "interactive object output admission failed";
                return false;
            }
            const bool committed = mWiring->reducer.commit(std::move(prepared), commandWorlds);
            if (!committed)
            {
                mFailure = "canonical commit failed";
                mRunning = false;
                return false;
            }
            mDialogueChoiceResults = std::move(dialogueChoiceResultsCandidate);
            mPersonalDialogueViews = std::move(personalViewsCandidate);
            for (auto& [session, retained] : mLatestControls) retained.pending = false;
            if (mWiring->nativeInventory) mWiring->nativeInventory->synchronizeCells(mWiring->reducer.state());
            if (waitRestApplied)
                waitRestConsentsCandidate.clear();
            mWaitRestConsents = std::move(waitRestConsentsCandidate);
            if (mWiring->scripts && !mWiring->scripts->healthy())
            {
                mFailure = "server script delivery failed";
                return false;
            }
        }
        if (mWiring->meleeContactHistory
            && !mWiring->meleeContactHistory->capture(tick, mWiring->reducer.state(), *mWiring->actors))
        {
            mFailure = "melee contact history capture failed";
            return false;
        }
        std::vector<TransportConnectionId> sendFailures;
        for (const auto connection : mWiring->sessions.connections())
        {
            const auto now = mWiring->clock.now().nanoseconds() / 1'000'000;
            const auto pumped = mWiring->queues.pump(mTransport, connection, now);
            if (!pumped || *pumped == OutboundPumpResult::TransportFailed || *pumped == OutboundPumpResult::InvalidTime
                || *pumped == OutboundPumpResult::SlowPeerEvicted)
            {
                std::fprintf(stderr, "connection queue pump failed: result=%d tick=%llu\n",
                    pumped ? static_cast<int>(*pumped) : -1, static_cast<unsigned long long>(tick.value()));
                // A send may fail before the transport's closed event arrives.
                // Keep session ownership until canonical disconnect is committed;
                // erasing it here leaves a live lifecycle binding that cannot resume.
                sendFailures.push_back(connection);
                continue;
            }
            auto* session = mWiring->sessions.session(connection);
            if (!session || session->state() != ServerSessionState::Rejected)
                continue;
            const auto pending = mWiring->queues.hasPending(connection);
            if (!pending)
            {
                (void)failConnection(connection, "rejection queue state missing");
                continue;
            }
            if (*pending)
            {
                mRejectedCloseDeadlines.erase(connection);
                continue;
            }
            auto deadline = mRejectedCloseDeadlines.find(connection);
            if (deadline == mRejectedCloseDeadlines.end())
            {
                const auto value = sessionDeadline(mWiring->clock.now(), RejectionDrainNanoseconds);
                if (!value)
                {
                    (void)failConnection(connection, "rejection drain deadline overflow");
                    continue;
                }
                mRejectedCloseDeadlines.emplace(connection, *value);
                continue;
            }
            if (mWiring->clock.now() < deadline->second)
                continue;
            mRejectedCloseDeadlines.erase(deadline);
            (void)mWiring->sessions.close(connection);
            (void)mTransport.close(connection, TransportCloseMode::Graceful);
        }
        if (!sendFailures.empty())
        {
            // Both peers can disconnect in one pump. Project their removal as one
            // transaction, without routing leave messages through a failed peer.
            if (!disconnectConnections(sendFailures, tick))
            {
                mFailure = "send failure disconnect lifecycle failed";
                return false;
            }
            for (const auto connection : sendFailures)
                (void)failConnection(connection, "connection send failed");
        }
        return true;
    }

    bool ServerApplication::stop() noexcept
    {
        if (!mRunning && !mListener)
            return true;
        mRunning = false;
        bool success = true;
        if (mWiring && !mWiring->reducer.state().players().empty())
        {
            std::vector<PlayerId> players;
            players.reserve(mWiring->reducer.state().players().size());
            for (const auto& player : mWiring->reducer.state().players())
                players.push_back(player.playerId());
            success = mWiring->joins.persistPlayers(players);
        }
        if (mListener)
        {
            const auto stopped = mTransport.stopListener(*mListener);
            success = stopped == TransportResult::Accepted || stopped == TransportResult::AlreadyFinalized;
            mListener.reset();
        }
        const auto shutDown = mTransport.shutdown();
        mLatestPoses.clear();
        mLatestControls.clear();
        mRejectedCloseDeadlines.clear();
        success = success && (shutDown == TransportResult::Accepted || shutDown == TransportResult::AlreadyFinalized);
        if (!success)
            mFailure = "transport shutdown failed";
        return success;
    }
}
