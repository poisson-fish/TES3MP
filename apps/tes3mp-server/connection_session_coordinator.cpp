#include "connection_session_coordinator.hpp"
#include "authenticated_join_composition.hpp"
#include "combat_interest_projection.hpp"
#include "inventory_interest_projection.hpp"
#include "inventory_command_binding.hpp"
#include "resume_token_context.hpp"

#include "tes3mp/authentication.hpp"
#include "tes3mp/character_creation_protocol.hpp"
#include "tes3mp/combat_replication.hpp"
#include "tes3mp/interactive_object_replication.hpp"
#include "tes3mp/inventory_replication.hpp"
#include "tes3mp/protocol_frame.hpp"
#include "tes3mp/protocol_handshake.hpp"

#include <algorithm>
#include <cstdio>
#include <variant>

namespace TES3MP::ServerApp
{
    ConnectionSessionResult ConnectionSessionCoordinator::dispatch(TransportConnectionId connection,
        const TransportMessage& message, AuthenticatedJoinCoordinator& joins, CredentialCrypto& crypto,
        ServerTick tick) noexcept
    {
        try
        {
            ServerCommandIntakeCoordinator unused(
                mClock, mObservability, mClock.now(), tick, IngressOrdinal::initial());
            return dispatch(connection, message, joins, crypto, unused, tick);
        }
        catch (...)
        {
            return ConnectionSessionResult::SessionRejected;
        }
    }

    ConnectionSessionCoordinator::ConnectionSessionCoordinator(MonotonicClock& clock, Observability& observability,
        SessionTimeoutPolicy timeouts, CapabilityOffer offer, ServerAuthenticationService& authentication,
        OutboundQueueSet& queues, std::size_t capacity, const CanonicalActorWorld* actors,
        const CanonicalInteractiveObjectWorld* objects, CanonicalInventoryWorld* inventory,
        CanonicalCombatWorld* combat, const CanonicalPlayerCombatTemplate* playerCombatTemplate,
        const ItemPrototypeCatalog* itemCatalog, const CharacterContentCatalog* characterContent,
        const CanonicalWorldState* world, NativeInventoryService* nativeInventory) noexcept
        : mClock(clock)
        , mObservability(observability)
        , mTimeouts(timeouts)
        , mOffer(std::move(offer))
        , mAuthentication(authentication)
        , mQueues(queues)
        , mCapacity(capacity)
        , mActors(actors)
        , mObjects(objects)
        , mInventory(inventory)
        , mNativeInventory(nativeInventory)
        , mCombat(combat)
        , mPlayerCombatTemplate(playerCombatTemplate)
        , mItemCatalog(itemCatalog)
        , mCharacterContent(characterContent)
        , mWorld(world)
    {
    }

    ConnectionSessionResult ConnectionSessionCoordinator::accept(
        TransportConnectionId connection, AdmissionScopeId scope) noexcept
    {
        if (mConnections.contains(connection))
            return ConnectionSessionResult::Duplicate;
        if (mConnections.size() >= mCapacity)
            return ConnectionSessionResult::AtCapacity;
        if (mQueues.attach(connection) != TransportResult::Accepted)
            return ConnectionSessionResult::QueueRejected;

        try
        {
            auto created = ServerSessionStateMachine::create(
                mClock, mObservability, mTimeouts, SessionGeneration::initial(), mOffer, mAuthentication);
            if (!std::holds_alternative<std::unique_ptr<ServerSessionStateMachine>>(created))
            {
                (void)mQueues.detach(connection);
                return ConnectionSessionResult::SessionRejected;
            }
            auto state = std::get<std::unique_ptr<ServerSessionStateMachine>>(std::move(created));
            if (!state->handle(ServerEncryptedTransportReady{}).accepted())
            {
                (void)mQueues.detach(connection);
                return ConnectionSessionResult::SessionRejected;
            }
            mConnections.emplace(connection, Connection{ std::move(scope), std::move(state) });
            return ConnectionSessionResult::Accepted;
        }
        catch (...)
        {
            (void)mQueues.detach(connection);
            return ConnectionSessionResult::SessionRejected;
        }
    }

    ConnectionSessionResult ConnectionSessionCoordinator::close(TransportConnectionId connection) noexcept
    {
        const auto found = mConnections.find(connection);
        if (found == mConnections.end())
            return ConnectionSessionResult::UnknownConnection;
        (void)found->second.session->handle(ServerClose{});
        mConnections.erase(found);
        (void)mQueues.detach(connection);
        return ConnectionSessionResult::Accepted;
    }

    ServerSessionStateMachine* ConnectionSessionCoordinator::session(TransportConnectionId connection) noexcept
    {
        const auto found = mConnections.find(connection);
        return found == mConnections.end() ? nullptr : found->second.session.get();
    }

    const AdmissionScopeId* ConnectionSessionCoordinator::admissionScope(
        TransportConnectionId connection) const noexcept
    {
        const auto found = mConnections.find(connection);
        return found == mConnections.end() ? nullptr : &found->second.scope;
    }

    std::vector<TransportConnectionId> ConnectionSessionCoordinator::connections() const
    {
        std::vector<TransportConnectionId> result;
        result.reserve(mConnections.size());
        for (const auto& [connection, ignored] : mConnections)
        {
            (void)ignored;
            result.push_back(connection);
        }
        return result;
    }

    std::optional<TransportConnectionId> ConnectionSessionCoordinator::connectionForSession(
        SessionId value) const noexcept
    {
        for (const auto& [connection, state] : mConnections)
            if (state.session->sessionId() == value)
                return connection;
        return std::nullopt;
    }

    std::optional<SessionResyncRequest> ConnectionSessionCoordinator::takeResyncRequest(
        TransportConnectionId connection) noexcept
    {
        const auto found = mConnections.find(connection);
        if (found == mConnections.end())
            return std::nullopt;
        auto result = std::move(found->second.pendingResync);
        found->second.pendingResync.reset();
        return result;
    }

    ConnectionSessionResult ConnectionSessionCoordinator::enqueueProtocolRejection(
        TransportConnectionId connection, const SessionRejected& rejection) noexcept
    try
    {
        auto encoded = encodeProtocolFrame(
            MessageClass::SessionControl, MessageKind::SessionRejected, encodeSessionRejected(rejection));
        auto* bytes = std::get_if<std::vector<std::byte>>(&encoded);
        return bytes
                && mQueues.enqueue(connection, TransportChannel::ReliableOrdered, *bytes) == TransportResult::Accepted
            ? ConnectionSessionResult::SessionRejected
            : ConnectionSessionResult::QueueRejected;
    }
    catch (...)
    {
        return ConnectionSessionResult::QueueRejected;
    }

    ConnectionSessionResult ConnectionSessionCoordinator::enqueueAuthenticationRejection(
        TransportConnectionId connection, AuthenticationRejectionReason reason) noexcept
    try
    {
        const auto publicReason = reason == AuthenticationRejectionReason::Denied
            ? AuthenticationPublicRejection::Denied
            : AuthenticationPublicRejection::TemporarilyUnavailable;
        auto encoded = encodeProtocolFrame(MessageClass::SessionControl, MessageKind::AuthenticationRejected,
            encodeAuthenticationRejected({ publicReason }));
        auto* bytes = std::get_if<std::vector<std::byte>>(&encoded);
        return bytes
                && mQueues.enqueue(connection, TransportChannel::ReliableOrdered, *bytes) == TransportResult::Accepted
            ? ConnectionSessionResult::SessionRejected
            : ConnectionSessionResult::QueueRejected;
    }
    catch (...)
    {
        return ConnectionSessionResult::QueueRejected;
    }

    ConnectionSessionResult ConnectionSessionCoordinator::checkTimeout(TransportConnectionId connection) noexcept
    {
        auto* state = session(connection);
        if (!state)
            return ConnectionSessionResult::UnknownConnection;
        const auto transition = state->handle(ServerCheckTimeout{});
        if (state->state() == ServerSessionState::Established && state->sessionId())
            mAuthentication.keepAlive(*state->sessionId(), state->generation());
        return transition.action == ServerSessionAction::SessionTimedOut ? ConnectionSessionResult::TimedOut
                                                                         : ConnectionSessionResult::Accepted;
    }

    ConnectionSessionResult ConnectionSessionCoordinator::dispatch(TransportConnectionId connection,
        const TransportMessage& message, AuthenticatedJoinCoordinator& joins, CredentialCrypto& crypto,
        ServerCommandIntakeCoordinator& intake, ServerTick tick) noexcept
    {
        auto* state = session(connection);
        const auto* scope = admissionScope(connection);
        if (state == nullptr || scope == nullptr)
            return ConnectionSessionResult::UnknownConnection;
        if (message.channel != TransportChannel::ReliableOrdered)
            return ConnectionSessionResult::ProtocolRejected;

        auto decoded = decodeProtocolFrame(message.bytes);
        auto* frame = std::get_if<DecodedFrame>(&decoded);
        if (frame == nullptr
            || (frame->messageClass() != MessageClass::SessionControl
                && frame->messageClass() != MessageClass::ReliableOperation))
            return ConnectionSessionResult::ProtocolRejected;

        const bool gameplayCommand = frame->messageKind() == MessageKind::ReliableOperation
            || frame->messageKind() == MessageKind::ClientInteractObjectCommand
            || frame->messageKind() == MessageKind::ClientInventoryTransactionCommand
            || frame->messageKind() == MessageKind::ClientMeleeAttackCommand
            || frame->messageKind() == MessageKind::ClientMagicUseCommand
            || frame->messageKind() == MessageKind::ClientDialogueChoiceCommand;
        if (gameplayCommand && mCharacterContent)
        {
            const auto* progress = state->sessionId() ? joins.state().findActiveSession(*state->sessionId()) : nullptr;
            const auto* profile = progress ? joins.characterProfile(progress->playerId()) : nullptr;
            if (!profile || profile->lifecycle() != CharacterLifecycle::EstablishedCharacter)
                return ConnectionSessionResult::ProtocolRejected;
        }

        if (frame->messageKind() == MessageKind::SessionResyncRequest)
        {
            if (frame->messageClass() != MessageClass::SessionControl
                || state->state() != ServerSessionState::Established || !state->sessionId())
                return ConnectionSessionResult::ProtocolRejected;
            auto decodedRequest = decodeSessionResyncRequest(frame->payload());
            auto* request = std::get_if<SessionResyncRequest>(&decodedRequest);
            if (!request || request->sessionId() != *state->sessionId()
                || request->sessionGeneration() != state->generation())
                return ConnectionSessionResult::ProtocolRejected;
            auto found = mConnections.find(connection);
            if (found->second.pendingResync)
                return ConnectionSessionResult::ResyncCoalesced;
            found->second.pendingResync = std::move(*request);
            return ConnectionSessionResult::ResyncRequested;
        }

        if (frame->messageKind() == MessageKind::ReliableOperation)
        {
            if (frame->messageClass() != MessageClass::ReliableOperation)
                return ConnectionSessionResult::ProtocolRejected;
            if (state->state() != ServerSessionState::Established || !state->sessionId())
                return ConnectionSessionResult::ProtocolRejected;
            auto decodedOperation = decodeReliableOperation(frame->payload());
            auto* operation = std::get_if<ReliableOperation>(&decodedOperation);
            if (!operation || !operation->header().entityPrecondition()
                || operation->header().commandHeader().sessionId() != *state->sessionId()
                || operation->header().commandHeader().sessionGeneration() != state->generation())
                return ConnectionSessionResult::ProtocolRejected;
            const auto& header = operation->header().commandHeader();
            const auto negotiated = state->negotiatedHello()->selectedVersion();
            if (const auto* transition = std::get_if<CellTransition>(&operation->body()))
            {
                ServerCommandProposal proposal(header.sessionId(), header.sessionGeneration(), header.commandSequence(),
                    header.commandId(), header.observedCanonicalRevision(), *operation->header().entityPrecondition(),
                    CellTransitionCommandProposal(transition->requestedCell()));
                return intake.submit(std::move(proposal)) == CommandSubmissionResult::Accepted
                    ? ConnectionSessionResult::CommandSubmitted
                    : ConnectionSessionResult::QueueRejected;
            }
            if (const auto* motion = std::get_if<PlayerMotionIntent>(&operation->body()))
            {
                if (negotiated.major != 1 || negotiated.minor != 2)
                    return ConnectionSessionResult::ProtocolRejected;
                ServerCommandProposal proposal(header.sessionId(), header.sessionGeneration(), header.commandSequence(),
                    header.commandId(), header.observedCanonicalRevision(), *operation->header().entityPrecondition(),
                    PlayerMotionCommandProposal(motion->desiredVelocity()));
                return intake.submit(std::move(proposal)) == CommandSubmissionResult::Accepted
                    ? ConnectionSessionResult::CommandSubmitted
                    : ConnectionSessionResult::QueueRejected;
            }
            if (const auto* locomotion = std::get_if<PlayerLocomotionInput>(&operation->body()))
            {
                if (mNativeInventory && mNativeInventory->ownsPlayerPhysics()) return ConnectionSessionResult::ProtocolRejected;
                if (negotiated.major != 1 || negotiated.minor < 3)
                    return ConnectionSessionResult::ProtocolRejected;
                auto& connectionState = mConnections.find(connection)->second;
                const auto expectedSequence = connectionState.lastLocomotionInputSequence
                    ? connectionState.lastLocomotionInputSequence->next()
                    : std::optional<LocomotionInputSequence>(LocomotionInputSequence::initial());
                if (!expectedSequence || locomotion->inputSequence() != *expectedSequence
                    || (connectionState.lastLocomotionInputTick
                        && locomotion->inputTick() <= *connectionState.lastLocomotionInputTick))
                    return ConnectionSessionResult::ProtocolRejected;
                ServerCommandProposal proposal(header.sessionId(), header.sessionGeneration(), header.commandSequence(),
                    header.commandId(), header.observedCanonicalRevision(), *operation->header().entityPrecondition(),
                    PlayerLocomotionCommandProposal(
                        locomotion->inputTick(), locomotion->inputSequence(), locomotion->intent()));
                if (intake.submit(std::move(proposal)) != CommandSubmissionResult::Accepted)
                    return ConnectionSessionResult::QueueRejected;
                connectionState.lastLocomotionInputTick = locomotion->inputTick();
                connectionState.lastLocomotionInputSequence = locomotion->inputSequence();
                return ConnectionSessionResult::CommandSubmitted;
            }
            if (const auto* respawn = std::get_if<PlayerRespawnRequest>(&operation->body()))
            {
                const auto& capabilities = state->negotiatedHello()->negotiatedCapabilities();
                if (!mNativeInventory || !std::ranges::binary_search(capabilities, playerRespawnCapability())
                    || !std::ranges::binary_search(capabilities, playerLifeReplicationCapability()))
                    return ConnectionSessionResult::ProtocolRejected;
                ServerCommandProposal proposal(header.sessionId(), header.sessionGeneration(), header.commandSequence(),
                    header.commandId(), header.observedCanonicalRevision(), *operation->header().entityPrecondition(),
                    PlayerRespawnCommandProposal{*respawn});
                return intake.submit(std::move(proposal)) == CommandSubmissionResult::Accepted
                    ? ConnectionSessionResult::CommandSubmitted : ConnectionSessionResult::QueueRejected;
            }
            if (const auto* waitRest = std::get_if<WaitRestRequest>(&operation->body()))
            {
                const auto& capabilities = state->negotiatedHello()->negotiatedCapabilities();
                if (negotiated.major != 1 || negotiated.minor < 8 || !mWorld
                    || !((mNativeInventory && mNativeInventory->hasNativeCombat()) || (mCombat && mActors))
                    || !std::ranges::binary_search(capabilities, worldTimeReplicationCapability())
                    || !std::ranges::binary_search(capabilities, combatReplicationCapability())
                    || !std::ranges::binary_search(capabilities, authoritativeWaitRestCapability()))
                    return ConnectionSessionResult::ProtocolRejected;
                ServerCommandProposal proposal(header.sessionId(), header.sessionGeneration(), header.commandSequence(),
                    header.commandId(), header.observedCanonicalRevision(), *operation->header().entityPrecondition(),
                    WaitRestCommandProposal(*waitRest));
                return intake.submit(std::move(proposal)) == CommandSubmissionResult::Accepted
                    ? ConnectionSessionResult::CommandSubmitted
                    : ConnectionSessionResult::QueueRejected;
            }
            return ConnectionSessionResult::ProtocolRejected;
        }

        if (frame->messageKind() == MessageKind::ClientDoorObstruction)
        {
            const auto report = decodeClientDoorObstruction(frame->payload());
            if (!mNativeInventory || state->state() != ServerSessionState::Established || !state->sessionId()
                || !state->negotiatedHello() || !std::ranges::binary_search(
                    state->negotiatedHello()->negotiatedCapabilities(), nativeDoorCapability())
                || !report || report->session != *state->sessionId() || report->generation != state->generation())
                return ConnectionSessionResult::ProtocolRejected;
            // Sensor telemetry is transient and cannot acknowledge a world mutation.
            // Applicability, ordering and freshness are checked by the native owner.
            mNativeInventory->reportDoorObstruction(joins.state(), *report, tick);
            return ConnectionSessionResult::CommandSubmitted;
        }

        if (frame->messageKind() == MessageKind::ClientInteractObjectCommand)
        {
            if (frame->messageClass() != MessageClass::ReliableOperation)
                return ConnectionSessionResult::ProtocolRejected;
            if (state->state() != ServerSessionState::Established || !state->sessionId())
                return ConnectionSessionResult::ProtocolRejected;
            auto decodedCmd = decodeClientInteractObjectCommand(frame->payload());
            auto* cmd = std::get_if<ClientInteractObjectCommand>(&decodedCmd);
            if (!cmd || cmd->sessionId != *state->sessionId() || cmd->sessionGeneration != state->generation())
                return ConnectionSessionResult::ProtocolRejected;
            const auto& hello = state->negotiatedHello();
            if (!hello
                || (!std::ranges::binary_search(hello->negotiatedCapabilities(), interactiveObjectReplicationCapability())
                    && !(mNativeInventory && std::ranges::binary_search(hello->negotiatedCapabilities(), nativeDoorCapability()))))
                return ConnectionSessionResult::ProtocolRejected;
            if ((cmd->kind == ObjectInteractionKind::UnlockWithKey || cmd->kind == ObjectInteractionKind::PickLock
                    || cmd->kind == ObjectInteractionKind::DisarmTrap)
                && !mInventory)
                return ConnectionSessionResult::ProtocolRejected;
            if ((cmd->kind == ObjectInteractionKind::PickLock || cmd->kind == ObjectInteractionKind::DisarmTrap)
                && (hello->selectedVersion().major != 1 || hello->selectedVersion().minor < 10 || !mCombat
                    || !std::ranges::binary_search(hello->negotiatedCapabilities(), authoritativeSecurityCapability())))
                return ConnectionSessionResult::ProtocolRejected;
            const auto* progress = joins.state().findActiveSession(*state->sessionId());
            const auto* player = progress ? joins.state().findPlayer(progress->playerId()) : nullptr;
            if (!progress || !player)
                return ConnectionSessionResult::ProtocolRejected;
            ServerCommandProposal proposal(cmd->sessionId, cmd->sessionGeneration, cmd->commandSequence, cmd->commandId,
                cmd->observedCanonicalRevision,
                EntityPrecondition(progress->entityId(), player->entityRevision(), player->authorityEpoch()),
                InteractiveObjectCommandProposal(cmd->objectId, cmd->targetCell, cmd->interactionOrigin,
                    cmd->expectedRevision, cmd->kind, cmd->requestedKey, cmd->requestedTool,
                    cmd->expectedInventoryRevision, cmd->expectedCombatRevision));
            return intake.submit(std::move(proposal)) == CommandSubmissionResult::Accepted
                ? ConnectionSessionResult::CommandSubmitted
                : ConnectionSessionResult::QueueRejected;
        }

        if (frame->messageKind() == MessageKind::ClientCharacterCreationCommand)
        {
            if (frame->messageClass() != MessageClass::ReliableOperation || !mCharacterContent
                || state->state() != ServerSessionState::Established || !state->sessionId())
                return ConnectionSessionResult::ProtocolRejected;
            const auto& characterHello = state->negotiatedHello();
            if (!characterHello
                || !std::ranges::binary_search(characterHello->negotiatedCapabilities(), characterCreationCapability()))
                return ConnectionSessionResult::ProtocolRejected;
            auto decodedCharacter = decodeClientCharacterCreationCommand(frame->payload());
            auto* command = std::get_if<ClientCharacterCreationCommand>(&decodedCharacter);
            if (!command || command->sessionId != *state->sessionId()
                || command->sessionGeneration != state->generation())
                return ConnectionSessionResult::ProtocolRejected;
            auto& connectionState = mConnections.find(connection)->second;
            const auto expectedSequence = connectionState.lastCharacterCommandSequence
                ? connectionState.lastCharacterCommandSequence->next()
                : std::optional<CommandSequence>(CommandSequence::initial());
            if (!expectedSequence || command->commandSequence != *expectedSequence)
                return ConnectionSessionResult::ProtocolRejected;
            const auto* progress = joins.state().findActiveSession(*state->sessionId());
            if (!progress)
                return ConnectionSessionResult::ProtocolRejected;
            auto prepared = joins.prepareCharacterCreation(progress->playerId(), *mCharacterContent, command->command,
                tick, mInventory, mCombat, mPlayerCombatTemplate, mItemCatalog);
            CharacterConfirmationResult result = CharacterConfirmationResult::Confirmed;
            if (const auto* rejected = std::get_if<CharacterProfileError>(&prepared))
                result = characterConfirmationResult(*rejected);
            auto* pending = std::get_if<PreparedCharacterCreation>(&prepared);
            const auto* profile = pending ? &pending->profile() : joins.characterProfile(progress->playerId());
            if (!profile)
                return ConnectionSessionResult::ProtocolRejected;
            auto encoded = encodeProtocolFrame(MessageClass::ReliableOperation, MessageKind::ReliableCharacterProfile,
                encodeReliableCharacterProfile(
                    { *state->sessionId(), state->generation(), progress->playerId(), result, *profile,
                        pending ? std::optional(pending->candidateRevision()) : std::nullopt }));
            auto* bytes = std::get_if<std::vector<std::byte>>(&encoded);
            if (!bytes)
            {
                if (pending)
                    (void)joins.cancelCharacterCreation(std::move(*pending));
                return ConnectionSessionResult::QueueRejected;
            }
            std::vector<std::vector<std::byte>> owned;
            std::vector<OutboundQueueSet::AtomicMessage> messages;
            owned.reserve(8);
            messages.reserve(8);
            owned.push_back(std::move(*bytes));
            messages.push_back({ connection, TransportChannel::ReliableOrdered, owned.back() });
            if (pending && pending->profile().lifecycle() == CharacterLifecycle::EstablishedCharacter)
            {
                const auto& candidateState = pending->candidateState();
                const auto revision = pending->candidateRevision();
                if (mNativeInventory && pending->candidateNativeInventory())
                {
                    for (const auto& target : candidateState.activeSessions())
                    {
                        const auto targetConnection = connectionForSession(target.sessionId());
                        const auto* targetSession = targetConnection ? session(*targetConnection) : nullptr;
                        if (!targetConnection || !targetSession || !targetSession->negotiatedHello()) continue;
                        const auto& capabilities = targetSession->negotiatedHello()->negotiatedCapabilities();
                        if (std::ranges::binary_search(capabilities, inventoryReplicationCapability()))
                        {
                            auto delivery = mNativeInventory->projectInventory(candidateState, target.sessionId(),
                                tick, revision, pending->candidateNativeInventory());
                            if (!delivery || !appendInventoryInterestMessages(owned, messages, *targetConnection, *delivery))
                            {
                                (void)joins.cancelCharacterCreation(std::move(*pending));
                                return ConnectionSessionResult::ProtocolRejected;
                            }
                        }
                        if (mNativeInventory->hasNativeCombat()
                            && std::ranges::binary_search(capabilities, combatReplicationCapability()))
                        {
                            auto snapshot = mNativeInventory->projectCombat(candidateState, target.sessionId(),
                                tick, revision, pending->candidateNativeInventory());
                            if (!snapshot)
                            {
                                (void)joins.cancelCharacterCreation(std::move(*pending));
                                return ConnectionSessionResult::ProtocolRejected;
                            }
                            auto nativeFrame = encodeProtocolFrame(MessageClass::LatestWinsSnapshot,
                                MessageKind::LatestWinsCombatSnapshot, encodeLatestWinsCombatSnapshot(*snapshot));
                            auto* frameBytes = std::get_if<std::vector<std::byte>>(&nativeFrame);
                            if (!frameBytes)
                            {
                                (void)joins.cancelCharacterCreation(std::move(*pending));
                                return ConnectionSessionResult::ProtocolRejected;
                            }
                            owned.push_back(std::move(*frameBytes));
                            messages.push_back({*targetConnection, TransportChannel::LatestWins, owned.back()});
                        }
                    }
                }
                if (mInventory && pending->candidateInventory())
                {
                    for (const auto& target : candidateState.activeSessions())
                    {
                        const auto targetConnection = connectionForSession(target.sessionId());
                        const auto* targetSession = targetConnection ? session(*targetConnection) : nullptr;
                        const bool capable = targetSession && targetSession->negotiatedHello()
                            && std::ranges::binary_search(targetSession->negotiatedHello()->negotiatedCapabilities(),
                                inventoryReplicationCapability());
                        if (!targetConnection || !capable)
                            continue;
                        auto delivery = projectInventoryInterestBaseline(
                            candidateState, *pending->candidateInventory(), target.sessionId(), tick, revision);
                        if (!delivery
                            || !appendInventoryInterestMessages(owned, messages, *targetConnection, *delivery))
                        {
                            (void)joins.cancelCharacterCreation(std::move(*pending));
                            return ConnectionSessionResult::ProtocolRejected;
                        }
                    }
                }
                if (mCombat && mActors && pending->candidateCombat())
                {
                    for (const auto& target : candidateState.activeSessions())
                    {
                        const auto targetConnection = connectionForSession(target.sessionId());
                        const auto* targetSession = targetConnection ? session(*targetConnection) : nullptr;
                        const bool capable = targetSession && targetSession->negotiatedHello()
                            && std::ranges::binary_search(targetSession->negotiatedHello()->negotiatedCapabilities(),
                                combatReplicationCapability());
                        if (!targetConnection || !capable)
                            continue;
                        auto snapshot = projectCombatSnapshot(
                            candidateState, *mActors, *pending->candidateCombat(), target.sessionId(), tick, revision);
                        if (!snapshot)
                        {
                            (void)joins.cancelCharacterCreation(std::move(*pending));
                            return ConnectionSessionResult::ProtocolRejected;
                        }
                        auto combatFrame = encodeProtocolFrame(MessageClass::LatestWinsSnapshot,
                            MessageKind::LatestWinsCombatSnapshot, encodeLatestWinsCombatSnapshot(*snapshot));
                        auto* frameBytes = std::get_if<std::vector<std::byte>>(&combatFrame);
                        if (!frameBytes)
                        {
                            (void)joins.cancelCharacterCreation(std::move(*pending));
                            return ConnectionSessionResult::ProtocolRejected;
                        }
                        owned.push_back(std::move(*frameBytes));
                        messages.push_back({ *targetConnection, TransportChannel::LatestWins, owned.back() });
                    }
                }
            }
            auto stagedQueues = mQueues;
            if (stagedQueues.enqueueMessagesAtomically(messages) != TransportResult::Accepted)
            {
                if (pending)
                    (void)joins.cancelCharacterCreation(std::move(*pending));
                return ConnectionSessionResult::QueueRejected;
            }
            if (pending && !joins.commitCharacterCreation(std::move(*pending)))
                return ConnectionSessionResult::ProtocolRejected;
            mQueues = std::move(stagedQueues);
            connectionState.lastCharacterCommandSequence = command->commandSequence;
            return ConnectionSessionResult::CommandSubmitted;
        }

        if (frame->messageKind() == MessageKind::ClientInventoryTransactionCommand)
        {
            if (frame->messageClass() != MessageClass::ReliableOperation || (!mInventory && !mNativeInventory)
                || state->state() != ServerSessionState::Established || !state->sessionId())
                return ConnectionSessionResult::ProtocolRejected;
            auto decodedTransaction = decodeClientInventoryTransactionCommand(frame->payload());
            auto* command = std::get_if<ClientInventoryTransactionCommand>(&decodedTransaction);
            if (!command || command->sessionId != *state->sessionId()
                || command->sessionGeneration != state->generation())
                return ConnectionSessionResult::ProtocolRejected;
            const auto& hello = state->negotiatedHello();
            if (!hello
                || !std::ranges::binary_search(hello->negotiatedCapabilities(), inventoryReplicationCapability()))
                return ConnectionSessionResult::ProtocolRejected;
            auto binding = InventoryCommandBinding::resolve(joins.state(), *state->sessionId(), state->generation(), *command);
            if (!binding) return ConnectionSessionResult::ProtocolRejected;
            return intake.submit(binding->proposal()) == CommandSubmissionResult::Accepted
                ? ConnectionSessionResult::CommandSubmitted
                : ConnectionSessionResult::QueueRejected;
        }

        if (frame->messageKind() == MessageKind::ClientDialogueIntent)
        {
            if (frame->messageClass() != MessageClass::ReliableOperation
                || state->state() != ServerSessionState::Established || !state->sessionId() || !state->negotiatedHello()
                || !std::ranges::binary_search(
                    state->negotiatedHello()->negotiatedCapabilities(), personalDialogueCapability()))
                return ConnectionSessionResult::ProtocolRejected;
            auto command = decodeClientDialogueIntent(frame->payload());
            if (!command || command->sessionId != *state->sessionId()
                || command->sessionGeneration != state->generation())
                return ConnectionSessionResult::ProtocolRejected;
            const auto* progress = joins.state().findActiveSession(*state->sessionId());
            const auto* player = progress ? joins.state().findPlayer(progress->playerId()) : nullptr;
            if (!progress || !player)
                return ConnectionSessionResult::ProtocolRejected;
            ServerCommandProposal proposal(command->sessionId, command->sessionGeneration, command->commandSequence,
                command->commandId, command->observedCanonicalRevision,
                EntityPrecondition(progress->entityId(), player->entityRevision(), player->authorityEpoch()),
                DialogueIntentCommandProposal{ *command });
            return intake.submit(std::move(proposal)) == CommandSubmissionResult::Accepted
                ? ConnectionSessionResult::CommandSubmitted
                : ConnectionSessionResult::QueueRejected;
        }

        if (frame->messageKind() == MessageKind::ClientPartyCommand)
        {
            if (frame->messageClass() != MessageClass::ReliableOperation
                || state->state() != ServerSessionState::Established || !state->sessionId() || !state->negotiatedHello()
                || !std::ranges::binary_search(
                    state->negotiatedHello()->negotiatedCapabilities(), personalDialogueCapability()))
                return ConnectionSessionResult::ProtocolRejected;
            auto command = decodeClientPartyCommand(frame->payload());
            if (!command || command->sessionId != *state->sessionId()
                || command->sessionGeneration != state->generation())
                return ConnectionSessionResult::ProtocolRejected;
            const auto* progress = joins.state().findActiveSession(*state->sessionId());
            const auto* player = progress ? joins.state().findPlayer(progress->playerId()) : nullptr;
            if (!progress || !player)
                return ConnectionSessionResult::ProtocolRejected;
            ServerCommandProposal proposal(command->sessionId, command->sessionGeneration, command->commandSequence,
                command->commandId, command->observedCanonicalRevision,
                EntityPrecondition(progress->entityId(), player->entityRevision(), player->authorityEpoch()),
                PartyCommandProposal{ *command });
            return intake.submit(std::move(proposal)) == CommandSubmissionResult::Accepted
                ? ConnectionSessionResult::CommandSubmitted
                : ConnectionSessionResult::QueueRejected;
        }

        if (frame->messageKind() == MessageKind::ClientDialogueChoiceCommand)
        {
            if (frame->messageClass() != MessageClass::ReliableOperation
                || state->state() != ServerSessionState::Established || !state->sessionId())
                return ConnectionSessionResult::ProtocolRejected;
            const auto& hello = state->negotiatedHello();
            if (!hello || !std::ranges::binary_search(hello->negotiatedCapabilities(), dialogueChoiceCapability()))
                return ConnectionSessionResult::ProtocolRejected;
            auto decodedChoice = decodeClientDialogueChoiceCommand(frame->payload());
            auto* command = std::get_if<ClientDialogueChoiceCommand>(&decodedChoice);
            if (!command || command->sessionId != *state->sessionId()
                || command->sessionGeneration != state->generation())
                return ConnectionSessionResult::ProtocolRejected;
            const auto* progress = joins.state().findActiveSession(*state->sessionId());
            const auto* player = progress ? joins.state().findPlayer(progress->playerId()) : nullptr;
            if (!progress || !player)
                return ConnectionSessionResult::ProtocolRejected;
            ServerCommandProposal proposal(command->sessionId, command->sessionGeneration, command->commandSequence,
                command->commandId, command->observedCanonicalRevision,
                EntityPrecondition(progress->entityId(), player->entityRevision(), player->authorityEpoch()),
                DialogueChoiceCommandProposal(command->choiceId));
            return intake.submit(std::move(proposal)) == CommandSubmissionResult::Accepted
                ? ConnectionSessionResult::CommandSubmitted
                : ConnectionSessionResult::QueueRejected;
        }

        if (frame->messageKind() == MessageKind::ClientMeleeAttackCommand)
        {
            if (frame->messageClass() != MessageClass::ReliableOperation
                || state->state() != ServerSessionState::Established || !state->sessionId())
                return ConnectionSessionResult::ProtocolRejected;
            auto decodedCommand = decodeClientMeleeAttackCommand(frame->payload());
            auto* command = std::get_if<ClientMeleeAttackCommand>(&decodedCommand);
            if (!command || command->sessionId != *state->sessionId()
                || command->sessionGeneration != state->generation())
                return ConnectionSessionResult::ProtocolRejected;
            const auto& hello = state->negotiatedHello();
            if (!hello || !std::ranges::binary_search(hello->negotiatedCapabilities(), combatReplicationCapability()))
                return ConnectionSessionResult::ProtocolRejected;
            const auto* progress = joins.state().findActiveSession(*state->sessionId());
            const auto* player = progress ? joins.state().findPlayer(progress->playerId()) : nullptr;
            if (!progress || !player)
                return ConnectionSessionResult::ProtocolRejected;
            ServerCommandProposal proposal(command->sessionId, command->sessionGeneration, command->commandSequence,
                command->commandId, command->observedCanonicalRevision,
                EntityPrecondition(progress->entityId(), player->entityRevision(), player->authorityEpoch()),
                MeleeAttackCommandProposal(*command));
            return intake.submit(std::move(proposal)) == CommandSubmissionResult::Accepted
                ? ConnectionSessionResult::CommandSubmitted
                : ConnectionSessionResult::QueueRejected;
        }

        if (frame->messageKind() == MessageKind::ClientMagicUseCommand)
        {
            if (frame->messageClass() != MessageClass::ReliableOperation
                || state->state() != ServerSessionState::Established || !state->sessionId())
                return ConnectionSessionResult::ProtocolRejected;
            auto decodedCommand = decodeClientMagicUseCommand(frame->payload());
            auto* command = std::get_if<ClientMagicUseCommand>(&decodedCommand);
            if (!command || command->sessionId != *state->sessionId()
                || command->sessionGeneration != state->generation())
                return ConnectionSessionResult::ProtocolRejected;
            const auto& hello = state->negotiatedHello();
            if (!hello
                || !std::ranges::binary_search(hello->negotiatedCapabilities(), authoritativeInstantMagicCapability()))
                return ConnectionSessionResult::ProtocolRejected;
            const auto* progress = joins.state().findActiveSession(*state->sessionId());
            const auto* player = progress ? joins.state().findPlayer(progress->playerId()) : nullptr;
            if (!progress || !player)
                return ConnectionSessionResult::ProtocolRejected;
            ServerCommandProposal proposal(command->sessionId, command->sessionGeneration, command->commandSequence,
                command->commandId, command->observedCanonicalRevision,
                EntityPrecondition(progress->entityId(), player->entityRevision(), player->authorityEpoch()),
                MagicUseCommandProposal(*command));
            return intake.submit(std::move(proposal)) == CommandSubmissionResult::Accepted
                ? ConnectionSessionResult::CommandSubmitted
                : ConnectionSessionResult::QueueRejected;
        }

        if (frame->messageKind() == MessageKind::ClientHello)
        {
            auto hello = decodeClientHello(frame->payload());
            auto* value = std::get_if<ClientHello>(&hello);
            if (!value)
                return ConnectionSessionResult::ProtocolRejected;
            const auto transition = state->handle(ServerClientHelloReceived{ std::move(*value) });
            if (transition.action == ServerSessionAction::SendSessionRejected && state->protocolRejection())
                return enqueueProtocolRejection(connection, *state->protocolRejection());
            if (transition.action != ServerSessionAction::SendServerHello || !state->negotiatedHello())
                return ConnectionSessionResult::ProtocolRejected;
            auto payload = encodeServerHello(*state->negotiatedHello());
            auto encoded = encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ServerHello, payload);
            auto* bytes = std::get_if<std::vector<std::byte>>(&encoded);
            if (bytes == nullptr
                || mQueues.enqueue(connection, TransportChannel::ReliableOrdered, *bytes) != TransportResult::Accepted)
                return ConnectionSessionResult::QueueRejected;
            return ConnectionSessionResult::Accepted;
        }

        if (frame->messageKind() != MessageKind::AuthenticationRequest || !state->negotiatedHello())
            return ConnectionSessionResult::ProtocolRejected;
        auto request = decodeAuthenticationRequest(frame->payload());
        auto* value = std::get_if<AuthenticationRequest>(&request);
        auto context = makeResumeTokenContext(*state->negotiatedHello(), crypto);
        if (!value || !context)
            return ConnectionSessionResult::ProtocolRejected;
        const auto transition = state->handle(ServerAuthenticationSubmitted{ ServerAuthenticationSubmission(
            std::move(*value), *scope, *context, state->negotiatedHello()->contentManifest()) });
        if (transition.action == ServerSessionAction::AuthenticationRejected && state->authenticationRejection())
            return enqueueAuthenticationRejection(connection, state->authenticationRejection()->reason);
        if (transition.action != ServerSessionAction::AuthenticationStarted)
            return ConnectionSessionResult::ProtocolRejected;
        return pollAuthentication(connection, joins, crypto, tick);
    }

    ConnectionSessionResult ConnectionSessionCoordinator::pollAuthentication(TransportConnectionId connection,
        AuthenticatedJoinCoordinator& joins, CredentialCrypto& crypto, ServerTick tick) noexcept
    {
        auto* state = session(connection);
        if (state == nullptr)
            return ConnectionSessionResult::UnknownConnection;
        const auto transition = state->handle(ServerPollAuthentication{});
        if (transition.action == ServerSessionAction::AuthenticationPending)
            return ConnectionSessionResult::AuthenticationPending;
        if (transition.action == ServerSessionAction::AuthenticationRejected && state->authenticationRejection())
            return enqueueAuthenticationRejection(connection, state->authenticationRejection()->reason);
        if (transition.action != ServerSessionAction::SessionEstablished || !state->principal()
            || !state->negotiatedHello())
            return ConnectionSessionResult::ProtocolRejected;
        if (state->preparedResumeId())
            return ConnectionSessionResult::ResumePrepared;
        auto context = makeResumeTokenContext(*state->negotiatedHello(), crypto);
        if (!context)
            return ConnectionSessionResult::ProtocolRejected;
        TransportJoinResponseQueue responses(mQueues, connection, this, mActors, mObjects, mInventory, mCombat,
            mPlayerCombatTemplate, mItemCatalog, mCharacterContent, mWorld, mNativeInventory);
        AuthenticatedJoinComposition composition(joins, mAuthentication, responses);
        auto outcome = composition.join(*state->principal(), state->generation(), tick, *context, state->playerClaim(),
            state->takePlayerCredential(), state->username());
        if (outcome.result != JoinCompositionResult::Committed || !outcome.committed)
        {
            std::fprintf(stderr, "authenticated join composition failed: %u\n", static_cast<unsigned>(outcome.result));
            return ConnectionSessionResult::ProtocolRejected;
        }
        if (state->bindPreissuedInitialSession(outcome.committed->session)
            != PreissuedInitialSessionBindingResult::Bound)
            return ConnectionSessionResult::ProtocolRejected;
        return ConnectionSessionResult::Joined;
    }
}
