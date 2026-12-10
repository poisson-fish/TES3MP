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
#include <cmath>
#include <cstdio>
#include <deque>
#include <iterator>
#include <ranges>
#include <set>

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

        bool playerInventorySameContent(
            const ReliablePlayerInventoryBaseline& a, const ReliablePlayerInventoryBaseline& b) noexcept
        {
            return a.player == b.player && a.revision == b.revision && a.stacks == b.stacks
                && a.equipment == b.equipment;
        }

        bool containerSameContent(
            const ReliableContainerInventoryBaseline& a, const ReliableContainerInventoryBaseline& b) noexcept
        {
            return a.container == b.container && a.cell == b.cell && a.position == b.position
                && a.revision == b.revision && a.capacityWeight == b.capacityWeight && a.stacks == b.stacks
                && a.equipment == b.equipment && a.lockLevel == b.lockLevel && a.contactRevision == b.contactRevision;
        }

        ReliableGroundCellPatch groundPatchFromBaseline(
            const ReliableGroundItemBaseline& g, ServerTick tick, CanonicalRevision revision)
        {
            return ReliableGroundCellPatch{ tick, revision, g.cell, g.nativeWorld, g.items, g.nativePlacements,
                g.presentation, g.teleportDoors, g.doors, g.actorSpawns };
        }

        bool groundPatchSameContent(const ReliableGroundCellPatch& a, const ReliableGroundCellPatch& b) noexcept
        {
            return a.cell == b.cell && a.nativeWorld == b.nativeWorld && a.items == b.items
                && a.nativePlacements == b.nativePlacements && a.presentation == b.presentation
                && a.teleportDoors == b.teleportDoors && a.doors == b.doors && a.actorSpawns == b.actorSpawns;
        }

        bool isDefaultIdlePresentation(const ActorPresentationSnapshot& p) noexcept
        {
            const bool zeroVis = std::ranges::all_of(p.visibility, [](float v) { return v == 0.f; });
            const bool zeroMov = std::ranges::all_of(p.movement, [](float v) { return v == 0.f; });
            return p.phase == 0 && p.action == 0 && p.bodyState <= 1 && p.bodyAction == 0 && p.bodyStop == 0
                && p.cast == 0 && p.castPhase == 0 && p.chargeState == 0 && p.hitGroup == 0 && !p.werewolf && !p.dead
                && p.drawState == 0 && p.telekinesis == 0.f && p.visualEffects.empty() && p.group.empty() && zeroVis
                && zeroMov;
        }

        bool isActiveCombatPresentation(const ActorPresentationSnapshot& p) noexcept
        {
            return p.phase != 0 || p.cast != 0 || p.chargeState != 0 || p.bodyState >= 2 || p.dead;
        }

        bool sharesExtendedExteriorRing(CellId a, CellId b) noexcept
        {
            if (sharesCellNeighborhood(a, b))
                return true;
            const auto* ea = a.asExterior();
            const auto* eb = b.asExterior();
            if (!ea || !eb || ea->worldspace() != eb->worldspace())
                return false;
            const auto dx = std::abs(static_cast<std::int64_t>(ea->gridX()) - static_cast<std::int64_t>(eb->gridX()));
            const auto dy = std::abs(static_cast<std::int64_t>(ea->gridY()) - static_cast<std::int64_t>(eb->gridY()));
            return dx <= 2 && dy <= 2;
        }

        double distanceGameUnitsSq(Position3 a, Position3 b) noexcept
        {
            constexpr double invScale = 1.0 / 1024.0;
            const double dx = static_cast<double>(a.x() - b.x()) * invScale;
            const double dy = static_cast<double>(a.y() - b.y()) * invScale;
            const double dz = static_cast<double>(a.z() - b.z()) * invScale;
            return dx * dx + dy * dy + dz * dz;
        }

        double distanceGameUnitsSq(Position3 a, const std::array<float, 3>& b) noexcept
        {
            constexpr double invScale = 1.0 / 1024.0;
            const double dx = static_cast<double>(a.x()) * invScale - static_cast<double>(b[0]);
            const double dy = static_cast<double>(a.y()) * invScale - static_cast<double>(b[1]);
            const double dz = static_cast<double>(a.z()) * invScale - static_cast<double>(b[2]);
            return dx * dx + dy * dy + dz * dz;
        }

        bool tierAllowsTick(double distSq, bool highPriority, std::uint64_t tickValue, std::uint64_t entityKey) noexcept
        {
            constexpr double NearSq = 2048.0 * 2048.0;
            constexpr double MidSq = 6144.0 * 6144.0;
            if (highPriority || distSq < NearSq)
                return true;
            if (distSq < MidSq)
                return ((tickValue + entityKey) % 2u) == 0u;
            return ((tickValue + entityKey) % 6u) == 0u;
        }

        CompactCombatVitalsDelta fullVitalsDelta(std::uint8_t kind, std::uint64_t id, std::uint64_t rev,
            float health, float maxHealth, float fatigue, float maxFatigue, float magicka, float maxMagicka, bool dead,
            const KnockoutSnapshot& knockout)
        {
            CompactCombatVitalsDelta d;
            d.kind = kind;
            d.id = id;
            d.combatRevision = rev;
            d.dead = dead;
            d.health = health;
            d.maximumHealth = maxHealth;
            d.fatigue = fatigue;
            d.maximumFatigue = maxFatigue;
            d.magicka = magicka;
            d.maximumMagicka = maxMagicka;
            if (knockout.state != 0 || knockout.frame != 0.f || knockout.paralyzed)
                d.knockout = knockout;
            return d;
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

    bool ServerApplication::supportsScalableWire(TransportConnectionId connection) const noexcept
    {
        if (!mWiring)
            return false;
        const auto* session = mWiring->sessions.session(connection);
        if (!session || session->state() != ServerSessionState::Established || !session->sessionId())
            return false;
        const auto& hello = session->negotiatedHello();
        return hello && std::ranges::binary_search(hello->negotiatedCapabilities(), scalableWireCapability());
    }

    void ServerApplication::markScalablePeersEquipmentDirty(SessionId changedSession) noexcept
    {
        if (!mWiring)
            return;
        const auto& state = mWiring->reducer.state();
        const bool neighborhoods = mWiring->nativeInventory && mWiring->nativeInventory->streamsPlayerAreas();
        for (const auto& target : state.activeSessions())
        {
            if (target.sessionId() == changedSession)
                continue;
            const auto conn = mWiring->sessions.connectionForSession(target.sessionId());
            if (!conn || !supportsScalableWire(*conn) || !supportsInventory(*conn))
                continue;
            if (sharesInterest(state, target.sessionId(), changedSession, neighborhoods, mWiring->nativeInventory))
                mScalableObservers[target.sessionId()].equipmentSyncNeeded = true;
        }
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
                mScalableObservers.erase(*session->sessionId());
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
        for (const auto& [targetConn, delivery] : routed)
            if (supportsScalableWire(targetConn) && supportsInventory(targetConn))
                mScalableObservers[delivery.targetSession].equipmentSyncNeeded = true;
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
            mScalableObservers.erase(session);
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
        if (!frame) return false;
        const auto& canonical = mWiring->reducer.state();
        if (frame->messageKind() == MessageKind::CompactPlayerControls)
        {
            if (!supportsScalableWire(connection)) return false;
            const auto compact = decodeCompactPlayerControls(frame->payload());
            if (!compact || compact->samples.empty()) return false;
            const auto* progress = canonical.findActiveSession(*session->sessionId());
            const auto* player = progress ? canonical.findPlayer(progress->playerId()) : nullptr;
            if (!player || progress->sessionGeneration() != session->generation()) return false;
            // Controls already in flight across a teleport/respawn are harmless.
            if (player->authorityEpoch().value() != compact->expectedAuthorityEpoch) return true;
            const auto* profile = mWiring->joins.characterProfile(player->playerId());
            if (!profile || profile->lifecycle() != CharacterLifecycle::EstablishedCharacter) return false;
            const auto obsRev = CanonicalRevision::fromValue(compact->observedCanonicalRevision);
            if (!obsRev) return false;

            const auto previous = mLatestControls.find(*session->sessionId());
            const std::uint64_t priorSeq
                = previous != mLatestControls.end()
                ? previous->second.sample.header().commandHeader().commandSequence().value()
                : 0u;
            const std::uint64_t priorTick
                = previous != mLatestControls.end()
                ? std::get<PlayerLocomotionInput>(previous->second.sample.body()).inputTick().value()
                : 0u;

            // Samples are ordered oldest -> newest (1..3 redundant unacked inputs).
            // Pick the newest valid sample with sequence > priorSeq.
            const CompactControlInput* chosen = nullptr;
            for (const auto& s : compact->samples)
            {
                if (s.inputSequence > priorSeq)
                    chosen = &s;
            }
            if (!chosen)
                return true; // Duplicate or out-of-order stale sample.
            if (previous != mLatestControls.end() && chosen->inputTick <= priorTick)
                return false;
            if (previous == mLatestControls.end() && mLatestControls.size() >= canonical.players().size())
                return false;

            const auto seq = CommandSequence::fromValue(chosen->inputSequence);
            const auto cmd = CommandId::fromValue(chosen->inputSequence);
            const auto inTick = LocomotionInputTick::fromValue(chosen->inputTick);
            const auto inSeq = LocomotionInputSequence::fromValue(chosen->inputSequence);
            if (!seq || !cmd || !inTick || !inSeq) return false;
            const ClientCommandHeader header(*session->sessionId(), session->generation(), *seq, *cmd, *obsRev);
            const EntityPrecondition precond(player->entityId(), player->entityRevision(), player->authorityEpoch());
            const PlayerLocomotionInput input(*inTick, *inSeq,
                LocomotionIntent(chosen->mode, chosen->rootFacing, LinearVelocity3(0, 0, 0), std::nullopt,
                    std::nullopt, chosen->controls));
            auto created = ReliableOperation::create(ReliableOperationHeader(header, precond), input);
            auto* op = std::get_if<ReliableOperation>(&created);
            if (!op) return false;
            mLatestControls.insert_or_assign(*session->sessionId(), RetainedControls{ std::move(*op), true });
            return true;
        }
        if (frame->messageKind() != MessageKind::ClientPlayerControls) return false;
        auto payload = decodeReliableOperation(frame->payload());
        auto* sample = std::get_if<ReliableOperation>(&payload);
        if (!sample || !sample->header().entityPrecondition()) return false;
        const auto& header = sample->header().commandHeader();
        const auto* input = std::get_if<PlayerLocomotionInput>(&sample->body());
        if (!input || !input->intent().controls() || header.sessionId() != *session->sessionId()
            || header.sessionGeneration() != session->generation()
            || header.commandSequence().value() != input->inputSequence().value()) return false;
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
            messages.push_back({ targetConnection, TransportChannel::PresentationLatest, ownedFrames.back(),
                sourcePlayer->playerId().value() });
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
        mScalableObservers.erase(*session->sessionId());
        markScalablePeersEquipmentDirty(*session->sessionId());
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
            if (mWiring->queues.enqueueMessagesAtomically(messages) != TransportResult::Accepted)
                return false;
            mScalableObservers.erase(request->sessionId());
            return true;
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
            for (const auto& [targetConn, delivery] : routed)
                if (supportsScalableWire(targetConn) && supportsInventory(targetConn))
                    mScalableObservers[delivery.targetSession].equipmentSyncNeeded = true;
            std::erase_if(mDialogueChoiceResults,
                [expiredSession](const auto& entry) { return entry.first.first == expiredSession; });
            mScalableObservers.erase(expiredSession);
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
                        markScalablePeersEquipmentDirty(*joined->sessionId());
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
                    markScalablePeersEquipmentDirty(*session->sessionId());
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
        std::vector<TransportConnectionId> admissionEvictions;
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
            const bool hadDirectMutation = mDirectMutationBase.has_value();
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
            bool refreshInventoryBaselines = (prepared.candidateNativeInventory()
                && prepared.candidateNativeInventory()->changesInventory() && !doorsOnly)
                || hadDirectMutation;
            bool fullInventoryScopeUnknown = hadDirectMutation
                || (prepared.candidateNativeInventory()
                    && prepared.candidateNativeInventory()->hasAmbientInventoryMutation());
            std::vector<PlayerId> hintedDirtyPlayers;
            std::vector<ContainerId> hintedDirtyContainers;
            std::vector<CellId> hintedDirtyCells;
            bool hintedGroundDirty = false;
            const auto addHintPlayer = [&](PlayerId pid) {
                if (std::ranges::find(hintedDirtyPlayers, pid) == hintedDirtyPlayers.end())
                    hintedDirtyPlayers.push_back(pid);
                if (const auto* p = prepared.candidateState().findPlayer(pid))
                    if (std::ranges::find(hintedDirtyCells, p->transform().cell()) == hintedDirtyCells.end())
                        hintedDirtyCells.push_back(p->transform().cell());
            };
            const auto addHintCell = [&](CellId c) {
                if (std::ranges::find(hintedDirtyCells, c) == hintedDirtyCells.end())
                    hintedDirtyCells.push_back(c);
            };
            if (prepared.candidateNativeInventory())
            {
                for (const auto& [pid, dest] : prepared.candidateNativeInventory()->playerRelocations())
                {
                    addHintPlayer(pid);
                    addHintCell(dest.cell());
                }
            }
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
                {
                    refreshInventoryBaselines = true;
                    addHintCell(interaction->cell());
                    if (const auto* sess = prepared.candidateState().findActiveSession(commands[index].proposal().sessionId()))
                        addHintPlayer(sess->playerId());
                }
                if (const auto* invCmd = std::get_if<InventoryCommandProposal>(&commands[index].proposal().payload()))
                {
                    refreshInventoryBaselines = true;
                    addHintPlayer(invCmd->command().player);
                    if (invCmd->command().containerId)
                    {
                        if (std::ranges::find(hintedDirtyContainers, *invCmd->command().containerId)
                            == hintedDirtyContainers.end())
                            hintedDirtyContainers.push_back(*invCmd->command().containerId);
                    }
                    if (invCmd->command().kind == InventoryTransactionKind::DropItem
                        || invCmd->command().kind == InventoryTransactionKind::PickupItem)
                        hintedGroundDirty = true;
                }
                if (const auto* meleeCmd = std::get_if<MeleeAttackCommandProposal>(&commands[index].proposal().payload());
                    meleeCmd && dispositions[index].disposition() == CommandDisposition::Applied)
                {
                    refreshInventoryBaselines = true;
                    if (const auto* sess = prepared.candidateState().findActiveSession(commands[index].proposal().sessionId()))
                        addHintPlayer(sess->playerId());
                    if (meleeCmd->command().targetPlayerId)
                        addHintPlayer(*meleeCmd->command().targetPlayerId);
                }
                if (std::holds_alternative<MagicUseCommandProposal>(commands[index].proposal().payload())
                    && dispositions[index].disposition() == CommandDisposition::Applied)
                {
                    refreshInventoryBaselines = true;
                    fullInventoryScopeUnknown = true;
                }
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
                const auto dirtyDoorEntries = prepared.candidateNativeInventory()
                    ? prepared.candidateNativeInventory()->changedDoors()
                    : std::span<const DirtyDoorChange>{};
                const auto seesChangedDoor = [&](const CellId& viewerCell) {
                    if (changedDoors.empty())
                        return false;
                    for (const auto& doorCell : changedDoors)
                    {
                        if (sharesCellNeighborhood(viewerCell, doorCell))
                            return true;
                    }
                    return false;
                };
                if (refreshInventoryBaselines && hintedDirtyPlayers.empty() && hintedDirtyCells.empty())
                    fullInventoryScopeUnknown = true;
                std::set<TransportConnectionId> changedCellConnections;
                if (mWiring->inventory || mWiring->nativeInventory)
                    for (const auto& target : prepared.candidateState().activeSessions())
                    {
                        const auto connection = mWiring->sessions.connectionForSession(target.sessionId());
                        const auto* oldSession = before.findActiveSession(target.sessionId());
                        const auto* oldPlayer = oldSession ? before.findPlayer(oldSession->playerId()) : nullptr;
                        const auto* newPlayer = prepared.candidateState().findPlayer(target.playerId());
                        const bool changedCell
                            = oldPlayer && newPlayer && oldPlayer->transform().cell() != newPlayer->transform().cell();
                        if (changedCell && connection)
                            changedCellConnections.insert(*connection);
                        const bool doorRefreshForSession
                            = doorsOnly && newPlayer && seesChangedDoor(newPlayer->transform().cell());
                        if (!connection || !newPlayer || !supportsInventory(*connection))
                            continue;
                        const bool scalable = supportsScalableWire(*connection);
                        const auto obsIt = scalable ? mScalableObservers.find(target.sessionId()) : mScalableObservers.end();
                        const bool invSeeded = (obsIt != mScalableObservers.end() && obsIt->second.inventorySeeded);

                        // For scalable peers:
                        // 1) Pure swinging doors with dirtyDoorEntries NEVER need projectInventory;
                        //    they receive a shared ~40 B ReliableDoorStateUpdate!
                        // 2) Pure scoped inventory commands skip projectInventory completely for
                        //    observers outside the affected player/neighborhood!
                        bool needsFullInventoryProject = changedCell;
                        if (refreshInventoryBaselines && !changedCell)
                        {
                            if (!scalable || fullInventoryScopeUnknown || !invSeeded)
                            {
                                needsFullInventoryProject = true;
                            }
                            else
                            {
                                const bool playerAffected = std::ranges::find(hintedDirtyPlayers, target.playerId())
                                    != hintedDirtyPlayers.end();
                                const bool borderSensitive = hintedGroundDirty || !hintedDirtyContainers.empty();
                                const bool areaAffected = std::ranges::any_of(hintedDirtyCells, [&](const CellId& c) {
                                    return borderSensitive
                                        ? sharesExtendedExteriorRing(newPlayer->transform().cell(), c)
                                        : sharesCellNeighborhood(newPlayer->transform().cell(), c);
                                });
                                needsFullInventoryProject = playerAffected || areaAffected;
                            }
                        }
                        if (doorRefreshForSession && (!scalable || dirtyDoorEntries.empty()))
                            needsFullInventoryProject = true;

                        const bool needsEquipmentSync = scalable && obsIt != mScalableObservers.end()
                            && obsIt->second.equipmentSyncNeeded;
                        const bool needsEquipmentMotion = (mWiring->nativeInventory
                            && mWiring->nativeInventory->hasActorMotion()) || needsEquipmentSync;
                        if (!needsFullInventoryProject && !needsEquipmentMotion)
                            continue;

                        const bool equipmentOnly = !needsFullInventoryProject;
                        const bool groundDoorsOnly = !changedCell && !refreshInventoryBaselines && doorRefreshForSession
                            && !scalable;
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
                        if (scalable && obsIt != mScalableObservers.end())
                            obsIt->second.equipmentSyncNeeded = false;
                        inventoryBaselines.emplace_back(*connection, std::move(*baseline));
                    }
            }
            // Coalesced equipment sync for scalable observers whose peer set changed
            // (e.g. a join/disconnect/resume on a non-native server or idle tick).
            if (mWiring->inventory || mWiring->nativeInventory)
            {
                for (const auto& target : prepared.candidateState().activeSessions())
                {
                    const auto connection = mWiring->sessions.connectionForSession(target.sessionId());
                    if (!connection || !supportsScalableWire(*connection) || !supportsInventory(*connection))
                        continue;
                    const auto obsIt = mScalableObservers.find(target.sessionId());
                    if (obsIt == mScalableObservers.end() || !obsIt->second.equipmentSyncNeeded)
                        continue;
                    obsIt->second.equipmentSyncNeeded = false;
                    const bool alreadyProjected = std::ranges::any_of(
                        inventoryBaselines, [&](const auto& entry) { return entry.first == *connection; });
                    if (alreadyProjected)
                        continue;
                    auto baseline = mWiring->nativeInventory
                        ? mWiring->nativeInventory->projectEquipmentMotion(prepared.candidateState(),
                            target.sessionId(), batch.scheduledTick().value(), prepared.candidateRevision(),
                            prepared.candidateNativeInventory())
                        : projectInventoryInterestBaseline(prepared.candidateState(),
                            prepared.candidateInventory() ? *prepared.candidateInventory() : *mWiring->inventory,
                            target.sessionId(), batch.scheduledTick().value(), prepared.candidateRevision());
                    if (!baseline)
                    {
                        mFailure = "scalable join equipment projection failed";
                        return false;
                    }
                    baseline->playerInventory.clear();
                    baseline->containers.clear();
                    baseline->groundItems.clear();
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
                fullInventoryScopeUnknown = true;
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
            bool anyScalablePeer = false;
            for (const auto& target : prepared.candidateState().activeSessions())
            {
                const auto conn = mWiring->sessions.connectionForSession(target.sessionId());
                if (conn && supportsScalableWire(*conn))
                {
                    anyScalablePeer = true;
                    break;
                }
            }
            if (!anyScalablePeer && !mWiring->nativeInventory)
            {
                if (!admitCombinedInterestTickAtomically(mWiring->queues, routed, routedViews, actorBaselines,
                        actorViews, objectBaselines, inventoryBaselines, combatViews, combatEvents,
                        dialogueChoiceResults, weatherUpdates, worldTimeUpdates, ambient, personal))
                {
                    mFailure = changedObjectCells.empty() ? "tick output admission failed"
                                                          : "interactive object output admission failed";
                    return false;
                }
            }
            else
            {
                const ServerTick tickNow = batch.scheduledTick().value();
                const CanonicalRevision revNow = prepared.candidateRevision();
                const auto dirtyDoorEntries = prepared.candidateNativeInventory()
                    ? prepared.candidateNativeInventory()->changedDoors()
                    : std::span<const DirtyDoorChange>{};

                // Track per-connection cell change (needed for cell-boundary full ground/equipment sync).
                std::set<TransportConnectionId> scalableChangedCells;
                for (const auto& target : prepared.candidateState().activeSessions())
                {
                    const auto conn = mWiring->sessions.connectionForSession(target.sessionId());
                    if (!conn || !supportsScalableWire(*conn))
                        continue;
                    const auto* oldSession = before.findActiveSession(target.sessionId());
                    const auto* oldPlayer = oldSession ? before.findPlayer(oldSession->playerId()) : nullptr;
                    const auto* newPlayer = prepared.candidateState().findPlayer(target.playerId());
                    if (oldPlayer && newPlayer && oldPlayer->transform().cell() != newPlayer->transform().cell())
                        scalableChangedCells.insert(*conn);
                }

                // Build quick per-connection lookups for routedViews, inventoryBaselines, combatViews.
                std::map<TransportConnectionId, const LatestWinsSnapshot*> viewsByConn;
                for (const auto& [conn, view] : routedViews)
                    viewsByConn[conn] = &view;
                std::map<TransportConnectionId, const InventoryInterestDelivery*> invByConn;
                for (const auto& [conn, inv] : inventoryBaselines)
                    invByConn[conn] = &inv;
                std::map<TransportConnectionId, const LatestWinsCombatSnapshot*> combatByConn;
                for (const auto& [conn, combat] : combatViews)
                    combatByConn[conn] = &combat;

                // -----------------------------------------------------------------
                // Shared once-per-tick pre-encoded door update frames (per cell)
                // and pre-encoded entity slices (shared across all 64 observers).
                // -----------------------------------------------------------------
                std::map<CellId, std::vector<NativeDoorSnapshot>> dirtyDoorsByCell;
                for (const auto& entry : dirtyDoorEntries)
                    dirtyDoorsByCell[entry.cell].push_back(entry.door);
                std::map<CellId, std::vector<std::byte>> sharedDoorFrames;
                for (auto& [cell, doorList] : dirtyDoorsByCell)
                {
                    std::ranges::sort(doorList, {}, &NativeDoorSnapshot::placement);
                    const auto payload
                        = encodeReliableDoorStateUpdate(ReliableDoorStateUpdate{ tickNow, revNow, cell, doorList });
                    auto framed = encodeProtocolFrame(
                        MessageClass::ReliableOperation, MessageKind::ReliableDoorStateUpdate, payload);
                    if (auto* bytes = std::get_if<std::vector<std::byte>>(&framed))
                        sharedDoorFrames.emplace(cell, std::move(*bytes));
                }

                // Shared memoized per-entity slices (encoded at most ONCE per tick for the whole server).
                std::map<PlayerId, PreEncodedSlice> sharedPlayerNoMeta;
                std::map<PlayerId, PreEncodedSlice> sharedPlayerWithMeta;
                const auto getSharedPlayerSlice
                    = [&](const SpatialEntitySnapshot& entry, bool includeMeta) -> std::span<const std::byte> {
                    auto& cache = includeMeta ? sharedPlayerWithMeta : sharedPlayerNoMeta;
                    auto it = cache.find(entry.playerId());
                    if (it == cache.end())
                    {
                        CompactPlayerSpatialDelta d;
                        d.playerId = entry.playerId();
                        if (includeMeta)
                        {
                            d.entityId = entry.entityId();
                            d.appearanceId = entry.appearanceId();
                            d.entityRevision = entry.entityRevision();
                            d.authorityEpoch = entry.authorityEpoch();
                            d.cell = entry.transform().cell();
                        }
                        d.position = entry.transform().position();
                        d.orientation = entry.transform().orientation();
                        d.linearVelocity = entry.linearVelocity();
                        d.locomotionMode = entry.locomotionMode();
                        d.exactLocal = false;
                        it = cache.emplace(entry.playerId(), encodeCompactPlayerSpatialSlice(d)).first;
                    }
                    return it->second;
                };

                std::map<std::uint64_t, PreEncodedSlice> sharedNpcMotion;
                const auto getSharedNpcMotionSlice
                    = [&](const NativeActorMotion& m) -> std::span<const std::byte> {
                    auto it = sharedNpcMotion.find(m.placement);
                    if (it == sharedNpcMotion.end())
                    {
                        CompactNpcMotionDelta d{ m.placement, m.tick, m.position, m.velocity, m.yaw };
                        it = sharedNpcMotion.emplace(m.placement, encodeCompactNpcMotionSlice(d, tickNow)).first;
                    }
                    return it->second;
                };

                std::map<PlayerId, PreEncodedSlice> sharedCombatPlayer;
                const auto getSharedCombatPlayerSlice
                    = [&](const PlayerCombatSnapshot& p) -> std::span<const std::byte> {
                    auto it = sharedCombatPlayer.find(p.playerId);
                    if (it == sharedCombatPlayer.end())
                    {
                        const auto d = fullVitalsDelta(1, p.playerId.value(), p.combatRevision.value(), p.health,
                            p.maximumHealth, p.fatigue, p.maximumFatigue, p.magicka, p.maximumMagicka, p.dead,
                            p.knockout);
                        it = sharedCombatPlayer.emplace(p.playerId, encodeCompactCombatVitalsSlice(d, tickNow)).first;
                    }
                    return it->second;
                };

                std::map<ActorId, PreEncodedSlice> sharedCombatActor;
                const auto getSharedCombatActorSlice
                    = [&](const ActorCombatSnapshot& a) -> std::span<const std::byte> {
                    auto it = sharedCombatActor.find(a.actorId);
                    if (it == sharedCombatActor.end())
                    {
                        const auto d = fullVitalsDelta(2, a.actorId.value(), a.combatRevision.value(), a.health,
                            a.maximumHealth, a.fatigue, a.maximumFatigue, a.magicka, a.maximumMagicka, a.dead,
                            a.knockout);
                        it = sharedCombatActor.emplace(a.actorId, encodeCompactCombatVitalsSlice(d, tickNow)).first;
                    }
                    return it->second;
                };

                std::map<std::tuple<std::uint8_t, std::uint64_t, bool>, PreEncodedSlice> sharedPresentation;
                const auto getSharedPresentationSlice
                    = [&](const ActorPresentationSnapshot& p, bool resetToIdle) -> std::span<const std::byte> {
                    const auto key = std::tuple{ p.kind, p.id, resetToIdle };
                    auto it = sharedPresentation.find(key);
                    if (it == sharedPresentation.end())
                    {
                        CompactPresentationDelta d{ resetToIdle, p };
                        it = sharedPresentation.emplace(key, encodeCompactPresentationSlice(d)).first;
                    }
                    return it->second;
                };

                std::deque<std::vector<std::byte>> ownedFrames;
                std::vector<std::vector<std::byte>> helperFrames;
                std::size_t helperCapacity = worldTimeUpdates.size();
                for (const auto& [conn, delivery] : weatherUpdates)
                {
                    (void)conn;
                    helperCapacity += delivery.chunks.size();
                }
                for (const auto& [conn, inv] : inventoryBaselines)
                {
                    if (!supportsScalableWire(conn))
                        helperCapacity
                            += inv.playerInventory.size() + inv.containers.size() + inv.groundItems.size() + 1;
                }
                helperFrames.reserve(helperCapacity);
                std::vector<OutboundQueueSet::AtomicMessage> allMessages;
                std::vector<std::pair<TransportConnectionId, std::vector<std::vector<std::byte>>>> compactLatest;

                const auto addFramed = [&](TransportConnectionId conn, TransportChannel channel,
                                           MessageClass msgClass, MessageKind kind, std::vector<std::byte> payload) {
                    auto frame = encodeProtocolFrame(msgClass, kind, payload);
                    auto* bytes = std::get_if<std::vector<std::byte>>(&frame);
                    if (!bytes)
                        return false;
                    ownedFrames.push_back(std::move(*bytes));
                    allMessages.push_back({ conn, channel, ownedFrames.back() });
                    return true;
                };

                // 1. Common reliable lanes (identical for legacy and scalable sessions).
                for (const auto& [conn, delivery] : routed)
                    if (!addFramed(conn, TransportChannel::ReliableOrdered, MessageClass::ReliableOperation,
                            MessageKind::ReliableObservationBatch,
                            encodeReliableObservationBatch(delivery.observations)))
                        return false;
                for (const auto& [conn, delivery] : actorBaselines)
                {
                    if (!addFramed(conn, TransportChannel::ReliableOrdered, MessageClass::ReliableOperation,
                            MessageKind::ReliableActorInterestBaseline,
                            encodeReliableActorInterestBaseline(delivery.baseline))
                        || !addFramed(conn, TransportChannel::LatestWins, MessageClass::LatestWinsSnapshot,
                            MessageKind::LatestWinsActorSnapshot, encodeLatestWinsActorSnapshot(delivery.view)))
                        return false;
                }
                for (const auto& [conn, view] : actorViews)
                    if (!addFramed(conn, TransportChannel::LatestWins, MessageClass::LatestWinsSnapshot,
                            MessageKind::LatestWinsActorSnapshot, encodeLatestWinsActorSnapshot(view)))
                        return false;
                for (const auto& [conn, delivery] : objectBaselines)
                    if (!addFramed(conn, TransportChannel::ReliableOrdered, MessageClass::ReliableOperation,
                            MessageKind::ReliableInteractiveObjectInterestBaseline,
                            encodeReliableInteractiveObjectInterestBaseline(delivery.baseline)))
                        return false;
                for (const auto& [conn, events] : combatEvents)
                {
                    const bool gameplay = !events.events().empty() || !events.actorEvents().empty()
                        || !events.magicEvents().empty() || !events.magicEffectEvents().empty();
                    if (!gameplay && events.magicImpactCues().empty())
                        continue;
                    auto payload = encodeReliableCombatEventBatch(events);
                    if (payload.size() <= ReliableOperationMaximumPayloadBytes)
                    {
                        if (!addFramed(conn, TransportChannel::ReliableOrdered, MessageClass::ReliableOperation,
                                MessageKind::ReliableCombatEventBatch, std::move(payload)))
                            return false;
                        continue;
                    }
                    const auto emit = [&](std::span<const MagicImpactCue> cues, bool includeGameplay) {
                        const auto built = ReliableCombatEventBatch::create(events.targetSessionId(),
                            events.targetSessionGeneration(), events.serverTick(), events.canonicalRevision(),
                            includeGameplay ? events.events() : std::span<const MeleeCombatEvent>{},
                            includeGameplay ? events.actorEvents() : std::span<const ActorMeleeCombatEvent>{},
                            includeGameplay ? events.magicEvents() : std::span<const MagicUseCombatEvent>{},
                            includeGameplay ? events.magicEffectEvents() : std::span<const MagicEffectCombatEvent>{},
                            cues);
                        const auto* chunk = std::get_if<ReliableCombatEventBatch>(&built);
                        return chunk
                            && addFramed(conn, TransportChannel::ReliableOrdered, MessageClass::ReliableOperation,
                                MessageKind::ReliableCombatEventBatch, encodeReliableCombatEventBatch(*chunk));
                    };
                    if (gameplay && !emit({}, true))
                        return false;
                    for (std::size_t offset = 0; offset < events.magicImpactCues().size(); offset += 32)
                        if (!emit(events.magicImpactCues().subspan(
                                      offset, std::min<std::size_t>(32, events.magicImpactCues().size() - offset)),
                                false))
                            return false;
                }
                for (const auto& [conn, dlgResult] : dialogueChoiceResults)
                    if (!addFramed(conn, TransportChannel::ReliableOrdered, MessageClass::ReliableOperation,
                            MessageKind::ReliableDialogueChoiceResult, encodeReliableDialogueChoiceResult(dlgResult)))
                        return false;
                for (const auto& [conn, delivery] : weatherUpdates)
                    if (!appendWeatherMessages(helperFrames, allMessages, conn, delivery))
                        return false;
                for (const auto& [conn, state] : worldTimeUpdates)
                    if (!appendWorldTimeMessage(helperFrames, allMessages, conn, state))
                        return false;
                for (const auto& [conn, amb] : ambient)
                    if (!validAmbientBatch(amb)
                        || !addFramed(conn, TransportChannel::ReliableOrdered, MessageClass::ReliableOperation,
                            MessageKind::ReliableAmbientBatch, encodeReliableAmbientBatch(amb)))
                        return false;
                for (const auto& [conn, view] : personal)
                    if (!validPersonalDialogue(view)
                        || !addFramed(conn, TransportChannel::ReliableOrdered, MessageClass::ReliableOperation,
                            MessageKind::ReliablePersonalDialogue, encodeReliablePersonalDialogue(view)))
                        return false;

                // 2. Legacy sessions: preserve exact existing LatestWinsSnapshot / Inventory / Combat wire frames.
                for (const auto& [conn, view] : routedViews)
                    if (!supportsScalableWire(conn))
                        if (!addFramed(conn, TransportChannel::LatestWins, MessageClass::LatestWinsSnapshot,
                                MessageKind::LatestWinsSnapshot, encodeLatestWinsSnapshot(view)))
                            return false;
                for (const auto& [conn, inv] : inventoryBaselines)
                    if (!supportsScalableWire(conn))
                        if (!appendInventoryInterestMessages(helperFrames, allMessages, conn, inv))
                            return false;
                for (const auto& [conn, combat] : combatViews)
                    if (!supportsScalableWire(conn))
                        if (!addFramed(conn, TransportChannel::LatestWins, MessageClass::LatestWinsSnapshot,
                                MessageKind::LatestWinsCombatSnapshot, encodeLatestWinsCombatSnapshot(combat)))
                            return false;

                // 3. Scalable sessions: shared doors, scoped inventory/container/ground patches,
                //    event-driven ReliableEquipmentUpdate, and shared distance-tiered MTU chunks.
                for (const auto& target : prepared.candidateState().activeSessions())
                {
                    const auto connOpt = mWiring->sessions.connectionForSession(target.sessionId());
                    if (!connOpt || !supportsScalableWire(*connOpt))
                        continue;
                    const TransportConnectionId conn = *connOpt;
                    const auto* selfPlayer = prepared.candidateState().findPlayer(target.playerId());
                    if (!selfPlayer)
                        continue;
                    auto& obs = mScalableObservers[target.sessionId()];
                    const bool changedCell = scalableChangedCells.contains(conn);
                    const auto viewIt = viewsByConn.find(conn);
                    const LatestWinsSnapshot* view = viewIt != viewsByConn.end() ? viewIt->second : nullptr;
                    const auto invIt = invByConn.find(conn);
                    const InventoryInterestDelivery* inv = invIt != invByConn.end() ? invIt->second : nullptr;
                    const auto combatIt = combatByConn.find(conn);
                    const LatestWinsCombatSnapshot* combat = combatIt != combatByConn.end() ? combatIt->second : nullptr;

                    // 3a. Shared ~40 B ReliableDoorStateUpdate (when doors changed and no full cell ground sent).
                    const bool hasFullGroundInInv = inv && !inv->groundItems.empty();
                    if (!sharedDoorFrames.empty() && !changedCell && !hasFullGroundInInv && supportsInventory(conn))
                    {
                        for (const auto& [doorCell, doorFrame] : sharedDoorFrames)
                        {
                            if (!sharesCellNeighborhood(selfPlayer->transform().cell(), doorCell))
                                continue;
                            allMessages.push_back({ conn, TransportChannel::ReliableOrdered, doorFrame });
                            if (auto gcIt = obs.lastGroundCells.find(doorCell); gcIt != obs.lastGroundCells.end())
                            {
                                for (const auto& d : dirtyDoorsByCell.at(doorCell))
                                {
                                    auto dit = std::ranges::lower_bound(
                                        gcIt->second.doors, d.placement, {}, &NativeDoorSnapshot::placement);
                                    if (dit != gcIt->second.doors.end() && dit->placement == d.placement)
                                        *dit = d;
                                    else
                                        gcIt->second.doors.insert(dit, d);
                                }
                            }
                        }
                    }

                    // 3b. Scoped player inventory, container, and single-cell ground deltas.
                    if (inv && (!inv->playerInventory.empty() || !inv->containers.empty() || !inv->groundItems.empty()))
                    {
                        // Player inventory: only send if stacks/equipment/revision actually changed.
                        if (!inv->playerInventory.empty())
                        {
                            const auto& pi = inv->playerInventory.front();
                            const bool shouldSendPi = (obs.inventorySeeded
                                    ? (!obs.lastPlayerInventory || !playerInventorySameContent(*obs.lastPlayerInventory, pi))
                                    : (fullInventoryScopeUnknown || changedCell
                                        || std::ranges::find(hintedDirtyPlayers, target.playerId())
                                            != hintedDirtyPlayers.end()));
                            if (shouldSendPi)
                            {
                                for (const auto& chunk : inv->playerInventory)
                                    if (!addFramed(conn, TransportChannel::ReliableOrdered,
                                            MessageClass::ReliableOperation,
                                            MessageKind::ReliablePlayerInventoryBaseline,
                                            encodeReliablePlayerInventoryBaseline(chunk)))
                                        return false;
                            }
                            if (inv->playerInventory.size() == 1)
                                obs.lastPlayerInventory = pi;
                            else
                                obs.lastPlayerInventory.reset();
                        }

                        // Containers: full set on cell change; otherwise only changed/new containers
                        // plus reliable removal notices for despawned in-cell containers.
                        std::vector<ContainerId> removedContainers;
                        if (changedCell)
                        {
                            obs.lastContainers.clear();
                            for (const auto& c : inv->containers)
                            {
                                if (!addFramed(conn, TransportChannel::ReliableOrdered, MessageClass::ReliableOperation,
                                        MessageKind::ReliableContainerInventoryBaseline,
                                        encodeReliableContainerInventoryBaseline(c)))
                                    return false;
                                if (c.header.chunkCount == 1)
                                    obs.lastContainers.insert_or_assign(c.container, c);
                            }
                        }
                        else
                        {
                            std::set<ContainerId> curContainers;
                            for (const auto& c : inv->containers)
                            {
                                curContainers.insert(c.container);
                                const auto prevIt = obs.lastContainers.find(c.container);
                                const bool changed = (prevIt != obs.lastContainers.end())
                                    ? !containerSameContent(prevIt->second, c)
                                    : (!obs.inventorySeeded
                                            ? (fullInventoryScopeUnknown
                                                || std::ranges::find(hintedDirtyContainers, c.container)
                                                    != hintedDirtyContainers.end())
                                            : true);
                                if (changed)
                                {
                                    if (!addFramed(conn, TransportChannel::ReliableOrdered,
                                            MessageClass::ReliableOperation,
                                            MessageKind::ReliableContainerInventoryBaseline,
                                            encodeReliableContainerInventoryBaseline(c)))
                                        return false;
                                }
                                if (c.header.chunkCount == 1)
                                    obs.lastContainers.insert_or_assign(c.container, c);
                            }
                            if (obs.inventorySeeded)
                            {
                                for (auto it = obs.lastContainers.begin(); it != obs.lastContainers.end();)
                                {
                                    if (!curContainers.contains(it->first))
                                    {
                                        removedContainers.push_back(it->first);
                                        it = obs.lastContainers.erase(it);
                                    }
                                    else
                                        ++it;
                                }
                                std::ranges::sort(removedContainers);
                            }
                        }

                        // Ground items: full baseline on cell change; otherwise single-cell ReliableGroundCellPatch!
                        if (!inv->groundItems.empty())
                        {
                            const auto& primary = inv->groundItems.front();
                            if (changedCell || inv->groundItems.size() > 1)
                            {
                                obs.lastGroundCells.clear();
                                for (const auto& g : inv->groundItems)
                                    if (!addFramed(conn, TransportChannel::ReliableOrdered,
                                            MessageClass::ReliableOperation, MessageKind::ReliableGroundItemBaseline,
                                            encodeReliableGroundItemBaseline(g)))
                                        return false;
                                if (inv->groundItems.size() == 1)
                                {
                                    obs.lastGroundCells.insert_or_assign(
                                        primary.cell, groundPatchFromBaseline(primary, tickNow, revNow));
                                    for (const auto& nb : primary.neighbors)
                                        obs.lastGroundCells.insert_or_assign(
                                            nb.cell, groundPatchFromBaseline(nb, tickNow, revNow));
                                }
                            }
                            else
                            {
                                const auto maybeSendCellPatch
                                    = [&](const ReliableGroundItemBaseline& cellBaseline, bool attachRemoved) {
                                          auto patch = groundPatchFromBaseline(cellBaseline, tickNow, revNow);
                                          if (attachRemoved && !removedContainers.empty())
                                              patch.removedContainers = removedContainers;
                                          const auto prevIt = obs.lastGroundCells.find(patch.cell);
                                          const bool contentChanged = (prevIt != obs.lastGroundCells.end())
                                              ? !groundPatchSameContent(prevIt->second, patch)
                                              : (!obs.inventorySeeded
                                                      ? (fullInventoryScopeUnknown || hintedGroundDirty
                                                          || !dirtyDoorEntries.empty())
                                                      : true);
                                          const bool changed = contentChanged || !patch.removedContainers.empty();
                                          if (changed)
                                          {
                                              auto encoded = encodeReliableGroundCellPatch(patch);
                                              if (encoded.empty())
                                                  return false;
                                              if (!addFramed(conn, TransportChannel::ReliableOrdered,
                                                      MessageClass::ReliableOperation,
                                                      MessageKind::ReliableGroundCellPatch, std::move(encoded)))
                                                  return false;
                                          }
                                          patch.removedContainers.clear();
                                          obs.lastGroundCells.insert_or_assign(patch.cell, std::move(patch));
                                          return true;
                                      };
                                if (!maybeSendCellPatch(primary, true))
                                    return false;
                                for (const auto& nb : primary.neighbors)
                                    if (!maybeSendCellPatch(nb, false))
                                        return false;
                            }
                        }
                        else if (!removedContainers.empty())
                        {
                            if (const auto gcIt = obs.lastGroundCells.find(selfPlayer->transform().cell());
                                gcIt != obs.lastGroundCells.end())
                            {
                                auto patch = gcIt->second;
                                patch.serverTick = tickNow;
                                patch.canonicalRevision = revNow;
                                patch.removedContainers = std::move(removedContainers);
                                auto encoded = encodeReliableGroundCellPatch(patch);
                                if (encoded.empty()
                                    || !addFramed(conn, TransportChannel::ReliableOrdered,
                                        MessageClass::ReliableOperation, MessageKind::ReliableGroundCellPatch,
                                        std::move(encoded)))
                                    return false;
                            }
                        }
                        obs.inventorySeeded = true;
                    }

                    // 3c. Event-driven ReliableEquipmentUpdate (equipment, appearance, hiddenActors,
                    //     physicalScope, selfSkills, activeEffects) — 0 B/s steady state!
                    if ((inv && inv->equipment) || combat)
                    {
                        const bool hasEquipmentPayload = (inv && inv->equipment.has_value());
                        const bool sendComplete = hasEquipmentPayload && (!obs.equipmentSeeded || changedCell);
                        ReliableEquipmentUpdate eqDelta;
                        eqDelta.serverTick = tickNow;
                        eqDelta.canonicalRevision = revNow;
                        eqDelta.completeBaseline = sendComplete;
                        bool anyEqChange = sendComplete;

                        if (hasEquipmentPayload)
                        {
                            const auto& eq = *inv->equipment;
                            eqDelta.characterBodies = eq.characterBodies;
                            eqDelta.physicalScope = eq.physicalScope;
                            if (sendComplete)
                            {
                                eqDelta.hiddenActorsPresent = !eq.hiddenActors.empty();
                                eqDelta.hiddenActors = eq.hiddenActors;
                                eqDelta.members = eq.members;
                                eqDelta.actors = eq.actors;
                                eqDelta.appearances = eq.appearances;
                                obs.lastCharacterBodies = eq.characterBodies;
                                obs.lastPhysicalScope = eq.physicalScope;
                                obs.lastHiddenActors = eq.hiddenActors;
                                obs.lastEquipmentPlayers.clear();
                                for (const auto& m : eq.members)
                                    obs.lastEquipmentPlayers.insert_or_assign(m.player, m);
                                obs.lastEquipmentActors.clear();
                                for (const auto& a : eq.actors)
                                    obs.lastEquipmentActors.insert_or_assign(a.actor, a);
                                obs.lastAppearances.clear();
                                for (const auto& a : eq.appearances)
                                    obs.lastAppearances.insert_or_assign(a.player, a);
                            }
                            else
                            {
                                if (eq.characterBodies != obs.lastCharacterBodies
                                    || eq.physicalScope != obs.lastPhysicalScope)
                                {
                                    anyEqChange = true;
                                    obs.lastCharacterBodies = eq.characterBodies;
                                    obs.lastPhysicalScope = eq.physicalScope;
                                }
                                if (eq.hiddenActors != obs.lastHiddenActors)
                                {
                                    anyEqChange = true;
                                    eqDelta.hiddenActorsPresent = true;
                                    eqDelta.hiddenActors = eq.hiddenActors;
                                    obs.lastHiddenActors = eq.hiddenActors;
                                }
                                std::set<PlayerId> curPlayers;
                                for (const auto& m : eq.members)
                                {
                                    curPlayers.insert(m.player);
                                    const auto it = obs.lastEquipmentPlayers.find(m.player);
                                    if (it == obs.lastEquipmentPlayers.end() || it->second != m)
                                    {
                                        eqDelta.members.push_back(m);
                                        obs.lastEquipmentPlayers.insert_or_assign(m.player, m);
                                        anyEqChange = true;
                                    }
                                }
                                for (auto it = obs.lastEquipmentPlayers.begin(); it != obs.lastEquipmentPlayers.end();)
                                {
                                    if (!curPlayers.contains(it->first))
                                    {
                                        eqDelta.removedPlayers.push_back(it->first);
                                        obs.lastAppearances.erase(it->first);
                                        it = obs.lastEquipmentPlayers.erase(it);
                                        anyEqChange = true;
                                    }
                                    else
                                        ++it;
                                }
                                for (const auto& a : eq.appearances)
                                {
                                    const auto it = obs.lastAppearances.find(a.player);
                                    if (it == obs.lastAppearances.end() || it->second != a)
                                    {
                                        eqDelta.appearances.push_back(a);
                                        obs.lastAppearances.insert_or_assign(a.player, a);
                                        anyEqChange = true;
                                    }
                                }
                                std::set<ContainerId> curActors;
                                for (const auto& a : eq.actors)
                                {
                                    curActors.insert(a.actor);
                                    const auto it = obs.lastEquipmentActors.find(a.actor);
                                    if (it == obs.lastEquipmentActors.end() || it->second != a)
                                    {
                                        eqDelta.actors.push_back(a);
                                        obs.lastEquipmentActors.insert_or_assign(a.actor, a);
                                        anyEqChange = true;
                                    }
                                }
                                for (auto it = obs.lastEquipmentActors.begin(); it != obs.lastEquipmentActors.end();)
                                {
                                    if (!curActors.contains(it->first))
                                    {
                                        eqDelta.removedActors.push_back(it->first);
                                        it = obs.lastEquipmentActors.erase(it);
                                        anyEqChange = true;
                                    }
                                    else
                                        ++it;
                                }
                            }
                        }
                        else
                        {
                            eqDelta.characterBodies = obs.lastCharacterBodies;
                            eqDelta.physicalScope = obs.lastPhysicalScope;
                        }

                        if (combat)
                        {
                            if (combat->selfSkills().size() == ReplicatedCombatSkillCount)
                            {
                                std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> skills{};
                                std::ranges::copy(combat->selfSkills(), skills.begin());
                                if (sendComplete || !obs.lastSelfSkills || *obs.lastSelfSkills != skills)
                                {
                                    eqDelta.selfSkills = skills;
                                    obs.lastSelfSkills = skills;
                                    anyEqChange = true;
                                }
                            }
                            std::vector<ActiveMagicEffectSnapshot> effects(
                                combat->activeEffects().begin(), combat->activeEffects().end());
                            if (sendComplete || effects != obs.lastActiveEffects)
                            {
                                eqDelta.activeEffects = effects;
                                obs.lastActiveEffects = std::move(effects);
                                anyEqChange = true;
                            }
                        }

                        if (anyEqChange && supportsInventory(conn))
                        {
                            auto encoded = encodeReliableEquipmentUpdate(eqDelta);
                            if (encoded.empty())
                                return false;
                            if (!addFramed(conn, TransportChannel::ReliableOrdered, MessageClass::ReliableOperation,
                                    MessageKind::ReliableEquipmentUpdate, std::move(encoded)))
                                return false;
                            if (hasEquipmentPayload)
                                obs.equipmentSeeded = true;
                        }
                    }

                    // 3d. Shared once-per-tick distance-tiered MTU-chunked CompactWorldSnapshotChunk!
                    if (view || combat || (inv && inv->equipment && !inv->equipment->motions.empty()))
                    {
                        const Position3 observerPos = selfPlayer->transform().position();
                        CompactWorldSelfHeader selfHeader;
                        bool hasSelfHeaderContent = false;
                        std::vector<std::span<const std::byte>> playerSpans;
                        std::vector<std::span<const std::byte>> npcSpans;
                        std::vector<std::span<const std::byte>> combatSpans;
                        std::vector<std::span<const std::byte>> presSpans;

                        // Active-combat lookup for priority tiering (combatants stay 30 Hz).
                        std::set<std::pair<std::uint8_t, std::uint64_t>> highPriorityEntities;
                        if (combat)
                        {
                            for (const auto& p : combat->presentation())
                                if (isActiveCombatPresentation(p))
                                    highPriorityEntities.insert({ p.kind, p.id });
                        }

                        if (view)
                        {
                            if (view->header().acknowledgedCommandSequence())
                            {
                                selfHeader.acknowledgedCommandSequence = view->header().acknowledgedCommandSequence();
                                hasSelfHeaderContent = true;
                            }
                            if (view->playerPhysics())
                            {
                                const bool physicsChanged = !obs.spatialSeeded || obs.lastSelfPhysics != view->playerPhysics();
                                const bool physicsPeriodic = tickNow.value() >= obs.lastSelfPhysicsTick + 15u;
                                if (physicsChanged || obs.selfPhysicsRepeat > 0 || physicsPeriodic)
                                {
                                    selfHeader.selfPhysics = view->playerPhysics();
                                    obs.lastSelfPhysics = view->playerPhysics();
                                    obs.lastSelfPhysicsTick = tickNow.value();
                                    obs.selfPhysicsRepeat = physicsChanged ? 2u
                                        : static_cast<std::uint8_t>(
                                              obs.selfPhysicsRepeat > 0 ? obs.selfPhysicsRepeat - 1u : 0u);
                                    hasSelfHeaderContent = true;
                                }
                            }
                            std::set<PlayerId> curVisiblePlayers;
                            std::vector<const SpatialEntitySnapshot*> stationaryPeers;
                            for (const auto& entry : view->view().entries())
                            {
                                if (entry.playerId() == target.playerId())
                                {
                                    CompactPlayerSpatialDelta selfDelta;
                                    selfDelta.playerId = entry.playerId();
                                    auto& sent = obs.sentPlayers[entry.playerId()];
                                    const bool needMeta = !obs.spatialSeeded || !sent.metadataSent
                                        || sent.cell != entry.transform().cell()
                                        || sent.entityRevision != entry.entityRevision()
                                        || sent.authorityEpoch != entry.authorityEpoch();
                                    if (needMeta)
                                    {
                                        selfDelta.entityId = entry.entityId();
                                        selfDelta.appearanceId = entry.appearanceId();
                                        selfDelta.entityRevision = entry.entityRevision();
                                        selfDelta.authorityEpoch = entry.authorityEpoch();
                                        selfDelta.cell = entry.transform().cell();
                                    }
                                    selfDelta.position = entry.transform().position();
                                    selfDelta.orientation = entry.transform().orientation();
                                    selfDelta.linearVelocity = entry.linearVelocity();
                                    selfDelta.locomotionMode = entry.locomotionMode();
                                    selfDelta.exactLocal = true;
                                    selfHeader.selfSpatial = selfDelta;
                                    hasSelfHeaderContent = true;
                                    sent = { selfDelta.position, selfDelta.orientation, selfDelta.linearVelocity,
                                        selfDelta.locomotionMode, entry.transform().cell(), entry.entityRevision(),
                                        entry.authorityEpoch(), 0, true };
                                    continue;
                                }

                                curVisiblePlayers.insert(entry.playerId());
                                const auto prevIt = obs.sentPlayers.find(entry.playerId());
                                const bool isNew = (prevIt == obs.sentPlayers.end() || !prevIt->second.metadataSent);
                                const bool metaChanged = isNew
                                    || prevIt->second.cell != entry.transform().cell()
                                    || prevIt->second.entityRevision != entry.entityRevision()
                                    || prevIt->second.authorityEpoch != entry.authorityEpoch();
                                const bool moved = isNew
                                    || prevIt->second.position != entry.transform().position()
                                    || prevIt->second.orientation != entry.transform().orientation()
                                    || prevIt->second.velocity != entry.linearVelocity()
                                    || prevIt->second.mode != entry.locomotionMode();

                                const double distSq = distanceGameUnitsSq(observerPos, entry.transform().position());
                                const bool highPrio
                                    = highPriorityEntities.contains({ 1, entry.playerId().value() });

                                bool sendPeer = false;
                                if (metaChanged)
                                {
                                    sendPeer = true;
                                }
                                else if (moved)
                                {
                                    sendPeer = tierAllowsTick(distSq, highPrio, tickNow.value(), entry.playerId().value());
                                }
                                else if (prevIt->second.repeatRemaining > 0)
                                {
                                    sendPeer = true;
                                }
                                else
                                {
                                    stationaryPeers.push_back(&entry);
                                }

                                if (sendPeer)
                                {
                                    playerSpans.push_back(getSharedPlayerSlice(entry, metaChanged));
                                    auto& sent = obs.sentPlayers[entry.playerId()];
                                    const bool stopped = (entry.linearVelocity() == LinearVelocity3(0, 0, 0));
                                    const std::uint8_t nextRepeat = metaChanged ? 2u
                                        : (moved ? (stopped ? 2u : 0u)
                                                 : static_cast<std::uint8_t>(
                                                       sent.repeatRemaining > 0 ? sent.repeatRemaining - 1u : 0u));
                                    sent = { entry.transform().position(), entry.transform().orientation(),
                                        entry.linearVelocity(), entry.locomotionMode(), entry.transform().cell(),
                                        entry.entityRevision(), entry.authorityEpoch(), nextRepeat, true };
                                }
                            }
                            // Round-robin self-healing trickle: 1 stationary peer per tick.
                            if (!stationaryPeers.empty())
                            {
                                const auto* tricklePeer
                                    = stationaryPeers[obs.trickleCursor % stationaryPeers.size()];
                                playerSpans.push_back(getSharedPlayerSlice(*tricklePeer, false));
                            }
                            for (auto it = obs.sentPlayers.begin(); it != obs.sentPlayers.end();)
                            {
                                if (it->first != target.playerId() && !curVisiblePlayers.contains(it->first))
                                    it = obs.sentPlayers.erase(it);
                                else
                                    ++it;
                            }
                        }

                        // NPC motions: distance-tiered + stationary suppression + 3-tick stop repeat + trickle.
                        if (inv && inv->equipment)
                        {
                            std::set<std::uint64_t> curNpcs;
                            std::vector<const NativeActorMotion*> stationaryNpcs;
                            for (const auto& m : inv->equipment->motions)
                            {
                                curNpcs.insert(m.placement);
                                const auto prevIt = obs.sentNpcMotions.find(m.placement);
                                const bool isNew = (prevIt == obs.sentNpcMotions.end());
                                const bool moved = isNew || prevIt->second.position != m.position
                                    || prevIt->second.velocity != m.velocity || prevIt->second.yaw != m.yaw;
                                const double distSq = distanceGameUnitsSq(observerPos, m.position);
                                const bool highPrio = highPriorityEntities.contains({ 2, m.placement });

                                bool sendNpc = false;
                                if (isNew)
                                    sendNpc = true;
                                else if (moved)
                                    sendNpc = tierAllowsTick(distSq, highPrio, tickNow.value(), m.placement);
                                else if (prevIt->second.repeatRemaining > 0)
                                    sendNpc = true;
                                else
                                    stationaryNpcs.push_back(&m);

                                if (sendNpc)
                                {
                                    npcSpans.push_back(getSharedNpcMotionSlice(m));
                                    auto& sent = obs.sentNpcMotions[m.placement];
                                    const bool stopped
                                        = (m.velocity[0] == 0.f && m.velocity[1] == 0.f && m.velocity[2] == 0.f);
                                    const std::uint8_t nextRepeat = isNew ? 2u
                                        : (moved ? (stopped ? 2u : 0u)
                                                 : static_cast<std::uint8_t>(
                                                       sent.repeatRemaining > 0 ? sent.repeatRemaining - 1u : 0u));
                                    sent = { m.position, m.velocity, m.yaw, nextRepeat };
                                }
                            }
                            if (!stationaryNpcs.empty())
                            {
                                const auto* trickleNpc = stationaryNpcs[obs.trickleCursor % stationaryNpcs.size()];
                                npcSpans.push_back(getSharedNpcMotionSlice(*trickleNpc));
                            }
                            for (auto it = obs.sentNpcMotions.begin(); it != obs.sentNpcMotions.end();)
                            {
                                if (!curNpcs.contains(it->first))
                                    it = obs.sentNpcMotions.erase(it);
                                else
                                    ++it;
                            }
                        }

                        // Combat vitals + sparse presentation + projectiles.
                        if (combat)
                        {
                            const auto vitalsChanged = [](const ScalableObserverState::SentCombatVitals& prev,
                                                           std::uint64_t rev, float h, float mh, float f, float mf,
                                                           float m, float mm, bool dead, const KnockoutSnapshot& ko) {
                                return prev.revision != rev || prev.health != h || prev.maximumHealth != mh
                                    || prev.fatigue != f || prev.maximumFatigue != mf || prev.magicka != m
                                    || prev.maximumMagicka != mm || prev.dead != dead || prev.knockout != ko;
                            };

                            // Self combat vitals (3-tick repeat on change + 2 Hz self-healing refresh)
                            const bool selfNew = !obs.sentSelfCombat.has_value();
                            const bool selfChanged = selfNew
                                || vitalsChanged(*obs.sentSelfCombat, combat->selfCombatRevision().value(),
                                    combat->selfHealth(), combat->selfMaximumHealth(), combat->selfFatigue(),
                                    combat->selfMaximumFatigue(), combat->selfMagicka(), combat->selfMaximumMagicka(),
                                    combat->selfDead(), combat->selfKnockout());
                            const bool selfPeriodic = tickNow.value() >= obs.lastSelfCombatTick + 15u;
                            if (selfChanged || (!selfNew && obs.sentSelfCombat->repeatRemaining > 0) || selfPeriodic)
                            {
                                selfHeader.selfCombat = fullVitalsDelta(1, target.playerId().value(),
                                    combat->selfCombatRevision().value(), combat->selfHealth(),
                                    combat->selfMaximumHealth(), combat->selfFatigue(), combat->selfMaximumFatigue(),
                                    combat->selfMagicka(), combat->selfMaximumMagicka(), combat->selfDead(),
                                    combat->selfKnockout());
                                hasSelfHeaderContent = true;
                                const std::uint8_t nextRep = selfChanged ? 2u
                                    : static_cast<std::uint8_t>(
                                          (!selfNew && obs.sentSelfCombat->repeatRemaining > 0)
                                              ? obs.sentSelfCombat->repeatRemaining - 1u
                                              : 0u);
                                obs.sentSelfCombat = { combat->selfCombatRevision().value(), combat->selfHealth(),
                                    combat->selfMaximumHealth(), combat->selfFatigue(), combat->selfMaximumFatigue(),
                                    combat->selfMagicka(), combat->selfMaximumMagicka(), combat->selfDead(),
                                    combat->selfKnockout(), nextRep };
                                obs.lastSelfCombatTick = tickNow.value();
                            }

                            // Remote combat players (3-tick repeat + 1/tick round-robin trickle + 3-tick removal repeat)
                            std::set<PlayerId> curCombatPlayers;
                            std::vector<const PlayerCombatSnapshot*> unchangedCombatPlayers;
                            for (const auto& p : combat->players())
                            {
                                curCombatPlayers.insert(p.playerId);
                                obs.pendingRemovedCombatPlayers.erase(p.playerId);
                                const auto prevIt = obs.sentCombatPlayers.find(p.playerId);
                                const bool isNew = (prevIt == obs.sentCombatPlayers.end());
                                const bool changed = isNew
                                    || vitalsChanged(prevIt->second, p.combatRevision.value(), p.health,
                                        p.maximumHealth, p.fatigue, p.maximumFatigue, p.magicka, p.maximumMagicka,
                                        p.dead, p.knockout);
                                if (changed || prevIt->second.repeatRemaining > 0)
                                {
                                    combatSpans.push_back(getSharedCombatPlayerSlice(p));
                                    const std::uint8_t nextRep = changed ? 2u
                                        : static_cast<std::uint8_t>(
                                              prevIt->second.repeatRemaining > 0
                                                  ? prevIt->second.repeatRemaining - 1u
                                                  : 0u);
                                    obs.sentCombatPlayers[p.playerId] = { p.combatRevision.value(), p.health,
                                        p.maximumHealth, p.fatigue, p.maximumFatigue, p.magicka, p.maximumMagicka,
                                        p.dead, p.knockout, nextRep };
                                }
                                else
                                {
                                    unchangedCombatPlayers.push_back(&p);
                                }
                            }
                            if (!unchangedCombatPlayers.empty())
                            {
                                const auto* trickleCp
                                    = unchangedCombatPlayers[obs.trickleCursor % unchangedCombatPlayers.size()];
                                combatSpans.push_back(getSharedCombatPlayerSlice(*trickleCp));
                            }
                            for (auto it = obs.sentCombatPlayers.begin(); it != obs.sentCombatPlayers.end();)
                            {
                                if (!curCombatPlayers.contains(it->first))
                                {
                                    obs.pendingRemovedCombatPlayers[it->first] = 3u;
                                    obs.sentPresentation.erase({ 1, it->first.value() });
                                    it = obs.sentCombatPlayers.erase(it);
                                }
                                else
                                    ++it;
                            }
                            for (auto it = obs.pendingRemovedCombatPlayers.begin();
                                 it != obs.pendingRemovedCombatPlayers.end();)
                            {
                                selfHeader.removedCombatPlayers.push_back(it->first);
                                hasSelfHeaderContent = true;
                                if (it->second <= 1u)
                                    it = obs.pendingRemovedCombatPlayers.erase(it);
                                else
                                {
                                    --it->second;
                                    ++it;
                                }
                            }

                            // Combat actors (3-tick repeat + 1/tick round-robin trickle + 3-tick removal repeat)
                            std::set<ActorId> curCombatActors;
                            std::vector<const ActorCombatSnapshot*> unchangedCombatActors;
                            for (const auto& a : combat->actors())
                            {
                                curCombatActors.insert(a.actorId);
                                obs.pendingRemovedCombatActors.erase(a.actorId);
                                const auto prevIt = obs.sentCombatActors.find(a.actorId);
                                const bool isNew = (prevIt == obs.sentCombatActors.end());
                                const bool changed = isNew
                                    || vitalsChanged(prevIt->second, a.combatRevision.value(), a.health,
                                        a.maximumHealth, a.fatigue, a.maximumFatigue, a.magicka, a.maximumMagicka,
                                        a.dead, a.knockout);
                                if (changed || prevIt->second.repeatRemaining > 0)
                                {
                                    combatSpans.push_back(getSharedCombatActorSlice(a));
                                    const std::uint8_t nextRep = changed ? 2u
                                        : static_cast<std::uint8_t>(
                                              prevIt->second.repeatRemaining > 0
                                                  ? prevIt->second.repeatRemaining - 1u
                                                  : 0u);
                                    obs.sentCombatActors[a.actorId] = { a.combatRevision.value(), a.health,
                                        a.maximumHealth, a.fatigue, a.maximumFatigue, a.magicka, a.maximumMagicka,
                                        a.dead, a.knockout, nextRep };
                                }
                                else
                                {
                                    unchangedCombatActors.push_back(&a);
                                }
                            }
                            if (!unchangedCombatActors.empty())
                            {
                                const auto* trickleCa
                                    = unchangedCombatActors[obs.trickleCursor % unchangedCombatActors.size()];
                                combatSpans.push_back(getSharedCombatActorSlice(*trickleCa));
                            }
                            for (auto it = obs.sentCombatActors.begin(); it != obs.sentCombatActors.end();)
                            {
                                if (!curCombatActors.contains(it->first))
                                {
                                    obs.pendingRemovedCombatActors[it->first] = 3u;
                                    obs.sentPresentation.erase({ 2, it->first.value() });
                                    it = obs.sentCombatActors.erase(it);
                                }
                                else
                                    ++it;
                            }
                            for (auto it = obs.pendingRemovedCombatActors.begin();
                                 it != obs.pendingRemovedCombatActors.end();)
                            {
                                selfHeader.removedCombatActors.push_back(it->first);
                                hasSelfHeaderContent = true;
                                if (it->second <= 1u)
                                    it = obs.pendingRemovedCombatActors.erase(it);
                                else
                                {
                                    --it->second;
                                    ++it;
                                }
                            }

                            // Sparse/dirty-only presentation deltas + 1/tick self-healing trickle
                            // (recovers dropped resetToIdle or life-generation bumps across burst loss).
                            std::set<std::pair<std::uint8_t, std::uint64_t>> curPresKeys;
                            std::vector<std::pair<const ActorPresentationSnapshot*, bool>> unchangedPres;
                            for (const auto& p : combat->presentation())
                            {
                                const auto key = std::pair{ p.kind, p.id };
                                curPresKeys.insert(key);
                                const bool idle = isDefaultIdlePresentation(p);
                                const auto prevIt = obs.sentPresentation.find(key);
                                const bool isNew = (prevIt == obs.sentPresentation.end());
                                if (isNew && idle && p.life == 1 && !p.movementOwned)
                                {
                                    // Client synthesizes default idle {kind, id, life=1}; omit from initial wire!
                                    obs.sentPresentation[key] = { p, 0 };
                                    unchangedPres.emplace_back(&p, true);
                                    continue;
                                }
                                const bool changed = isNew || prevIt->second.snapshot != p;
                                if (changed || prevIt->second.repeatRemaining > 0)
                                {
                                    const bool resetToIdle = idle && !isNew;
                                    presSpans.push_back(getSharedPresentationSlice(p, resetToIdle));
                                    const std::uint8_t nextRep = changed ? 2u
                                        : static_cast<std::uint8_t>(
                                              prevIt->second.repeatRemaining > 0
                                                  ? prevIt->second.repeatRemaining - 1u
                                                  : 0u);
                                    obs.sentPresentation[key] = { p, nextRep };
                                }
                                else
                                {
                                    unchangedPres.emplace_back(&p, idle);
                                }
                            }
                            if (!unchangedPres.empty())
                            {
                                const auto& [tricklePres, trickleReset]
                                    = unchangedPres[obs.trickleCursor % unchangedPres.size()];
                                presSpans.push_back(getSharedPresentationSlice(*tricklePres, trickleReset));
                            }
                            for (auto it = obs.sentPresentation.begin(); it != obs.sentPresentation.end();)
                            {
                                if (!curPresKeys.contains(it->first))
                                    it = obs.sentPresentation.erase(it);
                                else
                                    ++it;
                            }

                            // Projectiles: omit steady empty lists, but repeat empty-clear for 3 ticks
                            // after the last active projectile ends so UDP loss never leaves a stuck projectile.
                            if (!combat->projectiles().empty())
                            {
                                selfHeader.projectilesPresent = true;
                                selfHeader.projectiles.assign(
                                    combat->projectiles().begin(), combat->projectiles().end());
                                obs.lastHadProjectiles = true;
                                obs.emptyProjectileClearRepeats = 0;
                                hasSelfHeaderContent = true;
                            }
                            else if (obs.lastHadProjectiles || obs.emptyProjectileClearRepeats > 0)
                            {
                                selfHeader.projectilesPresent = true;
                                selfHeader.projectiles.clear();
                                obs.emptyProjectileClearRepeats = obs.lastHadProjectiles
                                    ? 2u
                                    : static_cast<std::uint8_t>(obs.emptyProjectileClearRepeats - 1u);
                                obs.lastHadProjectiles = false;
                                hasSelfHeaderContent = true;
                            }
                            if (!combat->magicProjectiles().empty())
                            {
                                selfHeader.magicProjectilesPresent = true;
                                selfHeader.magicProjectiles.assign(
                                    combat->magicProjectiles().begin(), combat->magicProjectiles().end());
                                obs.lastHadMagicProjectiles = true;
                                obs.emptyMagicProjectileClearRepeats = 0;
                                hasSelfHeaderContent = true;
                            }
                            else if (obs.lastHadMagicProjectiles || obs.emptyMagicProjectileClearRepeats > 0)
                            {
                                selfHeader.magicProjectilesPresent = true;
                                selfHeader.magicProjectiles.clear();
                                obs.emptyMagicProjectileClearRepeats = obs.lastHadMagicProjectiles
                                    ? 2u
                                    : static_cast<std::uint8_t>(obs.emptyMagicProjectileClearRepeats - 1u);
                                obs.lastHadMagicProjectiles = false;
                                hasSelfHeaderContent = true;
                            }
                        }

                        ++obs.trickleCursor;
                        if (hasSelfHeaderContent || !playerSpans.empty() || !npcSpans.empty() || !combatSpans.empty()
                            || !presSpans.empty())
                        {
                            const std::optional<CompactWorldSelfHeader> optSelf
                                = hasSelfHeaderContent ? std::optional(std::move(selfHeader)) : std::nullopt;
                            auto chunkPayloads = packCompactWorldSnapshotChunks(tickNow, revNow, optSelf, playerSpans,
                                npcSpans, combatSpans, presSpans);
                            std::vector<std::vector<std::byte>> framedChunks;
                            framedChunks.reserve(chunkPayloads.size());
                            for (const auto& payload : chunkPayloads)
                            {
                                auto framed = encodeProtocolFrame(MessageClass::LatestWinsSnapshot,
                                    MessageKind::CompactWorldSnapshotChunk, payload);
                                auto* bytes = std::get_if<std::vector<std::byte>>(&framed);
                                if (!bytes)
                                    return false;
                                framedChunks.push_back(std::move(*bytes));
                            }
                            if (!framedChunks.empty())
                                compactLatest.emplace_back(conn, std::move(framedChunks));
                        }
                        if (view)
                            obs.spatialSeeded = true;
                    }
                }

                // 4. Per-connection admission: isolate stalled slow peers instead of crashing the server!
                const auto admitted = mWiring->queues.enqueueMessagesPerConnection(allMessages);
                if (!admitted.failedConnections.empty())
                {
                    bool allLegacyNonNative = !mWiring->nativeInventory;
                    for (const auto failedConn : admitted.failedConnections)
                    {
                        if (supportsScalableWire(failedConn))
                            allLegacyNonNative = false;
                    }
                    if (allLegacyNonNative && !changedObjectCells.empty())
                    {
                        mFailure = "interactive object output admission failed";
                        return false;
                    }
                    for (const auto failedConn : admitted.failedConnections)
                    {
                        if (std::ranges::find(admissionEvictions, failedConn) == admissionEvictions.end())
                            admissionEvictions.push_back(failedConn);
                    }
                }
                for (auto& [conn, framedChunks] : compactLatest)
                {
                    if (std::ranges::find(admitted.failedConnections, conn) != admitted.failedConnections.end())
                        continue;
                    (void)mWiring->queues.replaceCompactLatest(conn, std::move(framedChunks));
                }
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
        std::vector<TransportConnectionId> sendFailures = std::move(admissionEvictions);
        for (const auto connection : mWiring->sessions.connections())
        {
            if (std::ranges::find(sendFailures, connection) != sendFailures.end())
                continue;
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
        mScalableObservers.clear();
        mRejectedCloseDeadlines.clear();
        success = success && (shutDown == TransportResult::Accepted || shutDown == TransportResult::AlreadyFinalized);
        if (!success)
            mFailure = "transport shutdown failed";
        return success;
    }
}
