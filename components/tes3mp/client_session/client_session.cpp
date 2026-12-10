#include <tes3mp/client_session.hpp>

#include <algorithm>
#include <cstdlib>
#include <type_traits>
#include <utility>

namespace
{
    constexpr std::uint32_t PlayerInventoryChunkLimit
        = (TES3MP::MaximumPlayerInventoryStacks + TES3MP::MaximumInventoryBaselineChunkStacks - 1)
        / TES3MP::MaximumInventoryBaselineChunkStacks;
    constexpr std::uint32_t ContainerInventoryChunkLimit
        = (TES3MP::MaximumContainerStacks + TES3MP::MaximumInventoryBaselineChunkStacks - 1)
        / TES3MP::MaximumInventoryBaselineChunkStacks;
    constexpr std::uint32_t GroundItemChunkLimit
        = (TES3MP::MaximumWorldItemStacks + TES3MP::MaximumGroundItemBaselineChunkItems - 1)
        / TES3MP::MaximumGroundItemBaselineChunkItems;

    TES3MP::ClientSessionEventKind eventKind(const TES3MP::ClientSessionEvent& event) noexcept
    {
        return std::visit(
            [](const auto& value) {
                using Event = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<Event, TES3MP::ClientEncryptedTransportReady>)
                    return TES3MP::ClientSessionEventKind::EncryptedTransportReady;
                else if constexpr (std::is_same_v<Event, TES3MP::ClientServerHelloReceived>)
                    return TES3MP::ClientSessionEventKind::ServerHelloReceived;
                else if constexpr (std::is_same_v<Event, TES3MP::ClientSessionRejectedReceived>)
                    return TES3MP::ClientSessionEventKind::SessionRejectedReceived;
                else if constexpr (std::is_same_v<Event, TES3MP::ClientAuthenticationSubmitted>)
                    return TES3MP::ClientSessionEventKind::AuthenticationSubmitted;
                else if constexpr (std::is_same_v<Event, TES3MP::ClientAuthenticationAccepted>)
                    return TES3MP::ClientSessionEventKind::AuthenticationAccepted;
                else if constexpr (std::is_same_v<Event, TES3MP::ClientAuthenticationRejected>)
                    return TES3MP::ClientSessionEventKind::AuthenticationRejected;
                else if constexpr (std::is_same_v<Event, TES3MP::ClientCheckTimeout>)
                    return TES3MP::ClientSessionEventKind::CheckTimeout;
                else if constexpr (std::is_same_v<Event, TES3MP::ClientCancel>)
                    return TES3MP::ClientSessionEventKind::Cancel;
                else
                    return TES3MP::ClientSessionEventKind::Close;
            },
            event);
    }
}

namespace TES3MP
{
    ClientSessionCreateResult ClientSessionStateMachine::create(
        MonotonicClock& clock, SessionTimeoutPolicy timeoutPolicy, SessionGeneration generation)
    {
        const auto deadline
            = sessionDeadline(clock.now(), timeoutPolicy.duration(SessionStage::TransportAndNegotiation));
        if (!deadline)
        {
            return SessionTransitionError{ SessionTransitionErrorCode::DeadlineOverflow,
                static_cast<std::uint16_t>(ClientSessionState::AwaitingEncryptedTransport), 0,
                SessionStage::TransportAndNegotiation };
        }
        return std::unique_ptr<ClientSessionStateMachine>(
            new ClientSessionStateMachine(clock, timeoutPolicy, generation, *deadline));
    }

    ClientSessionStateMachine::ClientSessionStateMachine(MonotonicClock& clock, SessionTimeoutPolicy timeoutPolicy,
        SessionGeneration generation, MonotonicInstant deadline) noexcept
        : mClock(clock)
        , mTimeoutPolicy(timeoutPolicy)
        , mGeneration(generation)
        , mDeadline(deadline)
    {
    }

    ClientSessionTransition ClientSessionStateMachine::illegal(ClientSessionEventKind event) const noexcept
    {
        const SessionStage stage = mState == ClientSessionState::AwaitingAuthenticationInput
            ? SessionStage::AuthenticationInput
            : (mState == ClientSessionState::AwaitingAuthenticationResult ? SessionStage::AuthenticationProvider
                                                                          : SessionStage::TransportAndNegotiation);
        return { ClientSessionAction::None,
            SessionTransitionError{ SessionTransitionErrorCode::IllegalTransition, static_cast<std::uint16_t>(mState),
                static_cast<std::uint16_t>(event), stage } };
    }

    ClientSessionTransition ClientSessionStateMachine::deadlineOverflow(
        ClientSessionEventKind event, SessionStage stage) const noexcept
    {
        return { ClientSessionAction::None,
            SessionTransitionError{ SessionTransitionErrorCode::DeadlineOverflow, static_cast<std::uint16_t>(mState),
                static_cast<std::uint16_t>(event), stage } };
    }

    bool ClientSessionStateMachine::prepareDeadline(SessionStage stage, MonotonicInstant& result) const noexcept
    {
        const auto deadline = sessionDeadline(mClock.now(), mTimeoutPolicy.duration(stage));
        if (!deadline)
            return false;
        result = *deadline;
        return true;
    }

    ClientSessionTransition ClientSessionStateMachine::handle(ClientSessionEvent event) noexcept
    {
        const auto kind = eventKind(event);

        if (std::holds_alternative<ClientClose>(event))
        {
            if (mState == ClientSessionState::Closed)
                return {};
            mState = ClientSessionState::Closed;
            mDeadline.reset();
            return { ClientSessionAction::SessionClosed, std::nullopt };
        }

        if (std::holds_alternative<ClientCancel>(event))
        {
            if (mState == ClientSessionState::Cancelled || mState == ClientSessionState::Rejected
                || mState == ClientSessionState::TimedOut || mState == ClientSessionState::Closed)
                return {};
            mState = ClientSessionState::Cancelled;
            mDeadline.reset();
            return { ClientSessionAction::SessionCancelled, std::nullopt };
        }

        if (std::holds_alternative<ClientCheckTimeout>(event))
        {
            if (!mDeadline || mState == ClientSessionState::Established || mState == ClientSessionState::Rejected
                || mState == ClientSessionState::TimedOut || mState == ClientSessionState::Cancelled
                || mState == ClientSessionState::Closed)
                return {};
            if (mClock.now() < *mDeadline)
                return {};
            mState = ClientSessionState::TimedOut;
            mDeadline.reset();
            return { ClientSessionAction::SessionTimedOut, std::nullopt };
        }

        if (std::holds_alternative<ClientEncryptedTransportReady>(event))
        {
            if (mState != ClientSessionState::AwaitingEncryptedTransport)
                return illegal(kind);
            MonotonicInstant deadline = mClock.now();
            if (!prepareDeadline(SessionStage::TransportAndNegotiation, deadline))
                return deadlineOverflow(kind, SessionStage::TransportAndNegotiation);
            mState = ClientSessionState::AwaitingServerHello;
            mDeadline = deadline;
            return { ClientSessionAction::SendClientHello, std::nullopt };
        }

        if (auto* hello = std::get_if<ClientServerHelloReceived>(&event))
        {
            if (mState != ClientSessionState::AwaitingServerHello)
                return illegal(kind);
            MonotonicInstant deadline = mClock.now();
            if (!prepareDeadline(SessionStage::AuthenticationInput, deadline))
                return deadlineOverflow(kind, SessionStage::AuthenticationInput);
            mNegotiatedHello = std::move(hello->hello);
            mState = ClientSessionState::AwaitingAuthenticationInput;
            mDeadline = deadline;
            return { ClientSessionAction::AuthenticationInputReady, std::nullopt };
        }

        if (auto* rejection = std::get_if<ClientSessionRejectedReceived>(&event))
        {
            if (mState != ClientSessionState::AwaitingServerHello)
                return illegal(kind);
            mProtocolRejection = std::move(rejection->rejection);
            mState = ClientSessionState::Rejected;
            mDeadline.reset();
            return { ClientSessionAction::SessionRejected, std::nullopt };
        }

        if (std::holds_alternative<ClientAuthenticationSubmitted>(event))
        {
            if (mState != ClientSessionState::AwaitingAuthenticationInput)
                return illegal(kind);
            MonotonicInstant deadline = mClock.now();
            if (!prepareDeadline(SessionStage::AuthenticationProvider, deadline))
                return deadlineOverflow(kind, SessionStage::AuthenticationProvider);
            mState = ClientSessionState::AwaitingAuthenticationResult;
            mDeadline = deadline;
            return { ClientSessionAction::AuthenticationSubmitted, std::nullopt };
        }

        if (std::holds_alternative<ClientAuthenticationAccepted>(event))
        {
            if (mState != ClientSessionState::AwaitingAuthenticationResult)
                return illegal(kind);
            mState = ClientSessionState::Established;
            mDeadline.reset();
            return { ClientSessionAction::SessionEstablished, std::nullopt };
        }

        if (const auto* rejected = std::get_if<ClientAuthenticationRejected>(&event))
        {
            if (mState != ClientSessionState::AwaitingAuthenticationResult)
                return illegal(kind);
            mAuthenticationRejection = rejected->reason;
            mState = ClientSessionState::Rejected;
            mDeadline.reset();
            return { ClientSessionAction::SessionRejected, std::nullopt };
        }

        return illegal(kind);
    }

    ClientSessionBindingResult ClientSessionStateMachine::bindEstablishedSession(SessionId sessionId) noexcept
    {
        if (mState != ClientSessionState::Established)
            return ClientSessionBindingResult::NotEstablished;
        if (mSessionId)
            return ClientSessionBindingResult::AlreadyBound;
        mSessionId = sessionId;
        return ClientSessionBindingResult::Bound;
    }

    LatestWinsSnapshotReceiveResult ClientSessionStateMachine::receiveLatestWinsSnapshot(LatestWinsSnapshot snapshot)
    {
        if (mState != ClientSessionState::Established)
            return LatestWinsSnapshotReceiveResult::NotEstablished;
        if (!mSessionId)
            return LatestWinsSnapshotReceiveResult::SessionNotBound;
        if (snapshot.header().targetSessionId() != *mSessionId)
            return LatestWinsSnapshotReceiveResult::SessionMismatch;
        if (snapshot.header().targetSessionGeneration() != mGeneration)
            return LatestWinsSnapshotReceiveResult::GenerationMismatch;
        const auto target = std::ranges::find_if(snapshot.view().entries(), [&](const auto& entry) {
            return entry.playerId() == snapshot.header().targetPlayerId()
                && entry.entityId() == snapshot.header().targetEntityId();
        });
        if (target == snapshot.view().entries().end())
            return LatestWinsSnapshotReceiveResult::TargetBindingMissing;
        if ((mTargetPlayerId && *mTargetPlayerId != snapshot.header().targetPlayerId())
            || (mTargetEntityId && *mTargetEntityId != snapshot.header().targetEntityId()))
            return LatestWinsSnapshotReceiveResult::TargetBindingMismatch;
        if (mConfirmedPlayerInventoryBaseline
            && mConfirmedPlayerInventoryBaseline->player != snapshot.header().targetPlayerId())
            return LatestWinsSnapshotReceiveResult::TargetBindingMismatch;

        if (mConfirmedSnapshot)
        {
            const auto currentTick = mConfirmedSnapshot->header().canonicalRevision();
            const auto incomingTick = snapshot.header().canonicalRevision();
            if (incomingTick < currentTick)
                return LatestWinsSnapshotReceiveResult::StaleTick;
            if (incomingTick == currentTick)
            {
                // A resync may resample the same committed view at another
                // server tick. Only sampling time may differ at this revision.
                const bool same = snapshot.header() == mConfirmedSnapshot->header()
                    && snapshot.playerPhysics() == mConfirmedSnapshot->playerPhysics()
                    && std::ranges::equal(snapshot.view().entries(), mConfirmedSnapshot->view().entries(),
                        [](const auto& incoming, const auto& current) {
                            return SpatialEntitySnapshot(current.serverTick(), incoming.playerId(), incoming.entityId(),
                                incoming.appearanceId(), incoming.entityRevision(), incoming.authorityEpoch(),
                                incoming.transform(), incoming.linearVelocity(), incoming.locomotionMode()) == current;
                        });
                return same ? LatestWinsSnapshotReceiveResult::IdenticalDuplicate
                            : LatestWinsSnapshotReceiveResult::ContradictorySameTick;
            }

            const auto& currentAcknowledgement = mConfirmedSnapshot->header().acknowledgedCommandSequence();
            const auto& incomingAcknowledgement = snapshot.header().acknowledgedCommandSequence();
            if (currentAcknowledgement
                && (!incomingAcknowledgement || *incomingAcknowledgement < *currentAcknowledgement))
            {
                return LatestWinsSnapshotReceiveResult::RegressingAcknowledgement;
            }
        }

        mTargetPlayerId = snapshot.header().targetPlayerId();
        mTargetEntityId = snapshot.header().targetEntityId();
        mConfirmedSnapshot = std::move(snapshot);
        return LatestWinsSnapshotReceiveResult::Applied;
    }

    ReliableObservationReceiveResult ClientSessionStateMachine::receiveReliableObservationBatch(
        ReliableObservationBatch batch)
    {
        if (mState != ClientSessionState::Established)
            return ReliableObservationReceiveResult::NotEstablished;
        if (!mSessionId)
            return ReliableObservationReceiveResult::SessionNotBound;
        if (batch.targetSessionId() != *mSessionId)
            return ReliableObservationReceiveResult::SessionMismatch;
        if (batch.targetSessionGeneration() != mGeneration)
            return ReliableObservationReceiveResult::GenerationMismatch;
        if (!mConfirmedInterestBaseline)
            return ReliableObservationReceiveResult::BaselineMissing;

        if (mConfirmedObservationBatch)
        {
            if (batch.canonicalRevision() < mConfirmedObservationBatch->canonicalRevision())
                return ReliableObservationReceiveResult::StaleTick;
            if (batch.canonicalRevision() == mConfirmedObservationBatch->canonicalRevision())
                return batch == *mConfirmedObservationBatch ? ReliableObservationReceiveResult::IdenticalDuplicate
                                                            : ReliableObservationReceiveResult::ContradictorySameTick;
        }

        auto next = mObservedPlayers;
        for (const auto& change : batch.changes())
        {
            const auto found = std::ranges::lower_bound(next, change.playerId, {}, &ObservedPlayer::playerId);
            if (change.kind == ObservationChangeKind::Enter)
            {
                if (found != next.end() && found->playerId == change.playerId)
                    return ReliableObservationReceiveResult::ContradictoryChange;
                next.insert(found, ObservedPlayer{ change.playerId, change.entityId });
            }
            else
            {
                if (found == next.end() || found->playerId != change.playerId || found->entityId != change.entityId)
                    return ReliableObservationReceiveResult::ContradictoryChange;
                next.erase(found);
            }
        }
        mObservedPlayers = std::move(next);
        mConfirmedObservationBatch = std::move(batch);
        return ReliableObservationReceiveResult::Applied;
    }

    ReliableInterestBaselineReceiveResult ClientSessionStateMachine::receiveReliableInterestBaseline(
        ReliableInterestBaseline baseline)
    {
        if (mState != ClientSessionState::Established)
            return ReliableInterestBaselineReceiveResult::NotEstablished;
        if (!mSessionId)
            return ReliableInterestBaselineReceiveResult::SessionNotBound;
        if (baseline.targetSessionId() != *mSessionId)
            return ReliableInterestBaselineReceiveResult::SessionMismatch;
        if (baseline.targetSessionGeneration() != mGeneration)
            return ReliableInterestBaselineReceiveResult::GenerationMismatch;
        if (mConfirmedInterestBaseline)
        {
            if (baseline.canonicalRevision() < mConfirmedInterestBaseline->canonicalRevision())
                return ReliableInterestBaselineReceiveResult::StaleRevision;
            if (baseline.canonicalRevision() == mConfirmedInterestBaseline->canonicalRevision())
                return baseline == *mConfirmedInterestBaseline
                    ? ReliableInterestBaselineReceiveResult::IdenticalDuplicate
                    : ReliableInterestBaselineReceiveResult::ContradictorySameRevision;
        }
        mObservedPlayers.assign(baseline.members().begin(), baseline.members().end());
        mConfirmedObservationBatch.reset();
        mConfirmedInterestBaseline = std::move(baseline);
        return ReliableInterestBaselineReceiveResult::Applied;
    }

    bool ClientSessionStateMachine::interestBaselineComplete() const noexcept
    {
        return mConfirmedInterestBaseline && mConfirmedSnapshot
            && mConfirmedSnapshot->header().canonicalRevision() >= mConfirmedInterestBaseline->canonicalRevision();
    }

    ActorReplicationReceiveResult ClientSessionStateMachine::receiveLatestWinsActorSnapshot(
        LatestWinsActorSnapshot snapshot)
    {
        if (mState != ClientSessionState::Established)
            return ActorReplicationReceiveResult::NotEstablished;
        if (!mNegotiatedHello
            || !std::ranges::binary_search(mNegotiatedHello->negotiatedCapabilities(), actorReplicationCapability()))
            return ActorReplicationReceiveResult::CapabilityNotNegotiated;
        if (!mSessionId)
            return ActorReplicationReceiveResult::SessionNotBound;
        if (snapshot.targetSessionId() != *mSessionId)
            return ActorReplicationReceiveResult::SessionMismatch;
        if (snapshot.targetSessionGeneration() != mGeneration)
            return ActorReplicationReceiveResult::GenerationMismatch;
        if (mConfirmedActorSnapshot)
        {
            if (snapshot.serverTick() < mConfirmedActorSnapshot->serverTick()
                || snapshot.canonicalRevision() < mConfirmedActorSnapshot->canonicalRevision())
                return ActorReplicationReceiveResult::StaleTick;
            // Join/resume baselines and the following simulation commit can
            // share a tick while advancing the canonical revision.
            if (snapshot.serverTick() == mConfirmedActorSnapshot->serverTick()
                && snapshot.canonicalRevision() == mConfirmedActorSnapshot->canonicalRevision())
                return snapshot == *mConfirmedActorSnapshot ? ActorReplicationReceiveResult::IdenticalDuplicate
                                                            : ActorReplicationReceiveResult::ContradictorySameTick;
        }
        mConfirmedActorSnapshot = std::move(snapshot);
        return ActorReplicationReceiveResult::Applied;
    }

    ActorReplicationReceiveResult ClientSessionStateMachine::receiveReliableActorInterestBaseline(
        ReliableActorInterestBaseline baseline)
    {
        if (mState != ClientSessionState::Established)
            return ActorReplicationReceiveResult::NotEstablished;
        if (!mNegotiatedHello
            || !std::ranges::binary_search(mNegotiatedHello->negotiatedCapabilities(), actorReplicationCapability()))
            return ActorReplicationReceiveResult::CapabilityNotNegotiated;
        if (!mSessionId)
            return ActorReplicationReceiveResult::SessionNotBound;
        if (baseline.targetSessionId() != *mSessionId)
            return ActorReplicationReceiveResult::SessionMismatch;
        if (baseline.targetSessionGeneration() != mGeneration)
            return ActorReplicationReceiveResult::GenerationMismatch;
        if (mConfirmedActorInterestBaseline)
        {
            if (baseline.canonicalRevision() < mConfirmedActorInterestBaseline->canonicalRevision())
                return ActorReplicationReceiveResult::StaleTick;
            if (baseline.canonicalRevision() == mConfirmedActorInterestBaseline->canonicalRevision())
                return baseline.members().size() == mConfirmedActorInterestBaseline->members().size()
                        && std::ranges::equal(baseline.members(), mConfirmedActorInterestBaseline->members())
                    ? ActorReplicationReceiveResult::IdenticalDuplicate
                    : ActorReplicationReceiveResult::ContradictorySameTick;
            if (baseline.serverTick() < mConfirmedActorInterestBaseline->serverTick())
                return ActorReplicationReceiveResult::StaleTick;
        }
        mObservedActors.assign(baseline.members().begin(), baseline.members().end());
        mConfirmedActorInterestBaseline = std::move(baseline);
        return ActorReplicationReceiveResult::Applied;
    }

    bool ClientSessionStateMachine::actorInterestBaselineComplete() const noexcept
    {
        return mConfirmedActorInterestBaseline && mConfirmedActorSnapshot
            && mConfirmedActorSnapshot->canonicalRevision() >= mConfirmedActorInterestBaseline->canonicalRevision();
    }

    InteractiveObjectReplicationReceiveResult
    ClientSessionStateMachine::receiveReliableInteractiveObjectInterestBaseline(
        ReliableInteractiveObjectInterestBaseline baseline)
    {
        if (mState != ClientSessionState::Established)
            return InteractiveObjectReplicationReceiveResult::NotEstablished;
        if (!mNegotiatedHello
            || !std::ranges::binary_search(
                mNegotiatedHello->negotiatedCapabilities(), interactiveObjectReplicationCapability()))
            return InteractiveObjectReplicationReceiveResult::CapabilityNotNegotiated;
        if (!mSessionId)
            return InteractiveObjectReplicationReceiveResult::SessionNotBound;
        if (baseline.targetSessionId() != *mSessionId)
            return InteractiveObjectReplicationReceiveResult::SessionMismatch;
        if (baseline.targetSessionGeneration() != mGeneration)
            return InteractiveObjectReplicationReceiveResult::GenerationMismatch;
        if (mConfirmedInteractiveObjectInterestBaseline)
        {
            if (baseline.canonicalRevision() < mConfirmedInteractiveObjectInterestBaseline->canonicalRevision())
                return InteractiveObjectReplicationReceiveResult::StaleTick;
            if (baseline.canonicalRevision() == mConfirmedInteractiveObjectInterestBaseline->canonicalRevision())
                return baseline.members().size() == mConfirmedInteractiveObjectInterestBaseline->members().size()
                        && std::ranges::equal(
                            baseline.members(), mConfirmedInteractiveObjectInterestBaseline->members())
                    ? InteractiveObjectReplicationReceiveResult::IdenticalDuplicate
                    : InteractiveObjectReplicationReceiveResult::ContradictorySameTick;
            if (baseline.serverTick() < mConfirmedInteractiveObjectInterestBaseline->serverTick())
                return InteractiveObjectReplicationReceiveResult::StaleTick;
            for (const auto& member : baseline.members())
            {
                const auto previous = std::ranges::lower_bound(mConfirmedInteractiveObjectInterestBaseline->members(),
                    member.objectId, {}, &InteractiveObjectInterestMember::objectId);
                if (previous == mConfirmedInteractiveObjectInterestBaseline->members().end()
                    || previous->objectId != member.objectId)
                    continue;
                if (member.revision < previous->revision)
                    return InteractiveObjectReplicationReceiveResult::StaleTick;
                if (member.revision == previous->revision && member != *previous)
                    return InteractiveObjectReplicationReceiveResult::ContradictorySameTick;
            }
        }
        mObservedInteractiveObjects.assign(baseline.members().begin(), baseline.members().end());
        mConfirmedInteractiveObjectInterestBaseline = std::move(baseline);
        return InteractiveObjectReplicationReceiveResult::Applied;
    }

    bool ClientSessionStateMachine::interactiveObjectInterestBaselineComplete() const noexcept
    {
        return mConfirmedInteractiveObjectInterestBaseline && mConfirmedSnapshot
            && mConfirmedSnapshot->header().canonicalRevision()
            >= mConfirmedInteractiveObjectInterestBaseline->canonicalRevision();
    }

    InventoryReplicationReceiveResult ClientSessionStateMachine::receiveReliablePlayerInventoryBaseline(
        ReliablePlayerInventoryBaseline baseline)
    {
        if (mState != ClientSessionState::Established)
            return InventoryReplicationReceiveResult::NotEstablished;
        if (!mNegotiatedHello
            || !std::ranges::binary_search(
                mNegotiatedHello->negotiatedCapabilities(), inventoryReplicationCapability()))
            return InventoryReplicationReceiveResult::CapabilityNotNegotiated;
        if (!mSessionId)
            return InventoryReplicationReceiveResult::SessionNotBound;
        if (baseline.header.targetSessionId != *mSessionId)
            return InventoryReplicationReceiveResult::SessionMismatch;
        if (baseline.header.targetSessionGeneration != mGeneration)
            return InventoryReplicationReceiveResult::GenerationMismatch;
        if (baseline.header.chunkCount == 0 || baseline.header.chunkCount > PlayerInventoryChunkLimit
            || baseline.header.chunkIndex >= baseline.header.chunkCount)
            return InventoryReplicationReceiveResult::InvalidChunkSequence;
        if (mTargetPlayerId && baseline.player != *mTargetPlayerId)
            return InventoryReplicationReceiveResult::SessionMismatch;
        if (mConfirmedPlayerInventoryBaseline
            && baseline.header.canonicalRevision < mConfirmedPlayerInventoryBaseline->header.canonicalRevision)
            return InventoryReplicationReceiveResult::StaleTick;

        const auto sameSeries = [&](const PlayerInventoryChunks& chunks) {
            return chunks.header.targetSessionId == baseline.header.targetSessionId
                && chunks.header.targetSessionGeneration == baseline.header.targetSessionGeneration
                && chunks.header.serverTick == baseline.header.serverTick
                && chunks.header.canonicalRevision == baseline.header.canonicalRevision
                && chunks.header.chunkCount == baseline.header.chunkCount && chunks.player == baseline.player
                && chunks.revision == baseline.revision;
        };
        if (!mPendingPlayerInventory || !sameSeries(*mPendingPlayerInventory))
        {
            if (mPendingPlayerInventory
                && baseline.header.canonicalRevision <= mPendingPlayerInventory->header.canonicalRevision)
                return InventoryReplicationReceiveResult::ContradictorySameTick;
            mPendingPlayerInventory = PlayerInventoryChunks{ baseline.header, baseline.player, baseline.revision,
                std::vector<std::optional<ReliablePlayerInventoryBaseline>>(baseline.header.chunkCount) };
        }
        auto& slot = mPendingPlayerInventory->chunks[baseline.header.chunkIndex];
        if (slot)
            return *slot == baseline ? InventoryReplicationReceiveResult::IdenticalDuplicate
                                     : InventoryReplicationReceiveResult::ContradictorySameTick;
        slot = std::move(baseline);
        if (!std::ranges::all_of(mPendingPlayerInventory->chunks, [](const auto& value) { return value.has_value(); }))
            return InventoryReplicationReceiveResult::ChunkAccepted;

        std::vector<CanonicalItemStack> stacks;
        std::vector<EquipmentBinding> equipment;
        for (const auto& chunk : mPendingPlayerInventory->chunks)
        {
            stacks.insert(stacks.end(), chunk->stacks.begin(), chunk->stacks.end());
            equipment.insert(equipment.end(), chunk->equipment.begin(), chunk->equipment.end());
        }
        auto header = mPendingPlayerInventory->header;
        header.chunkIndex = 0;
        header.chunkCount = 1;
        auto created = ReliablePlayerInventoryBaseline::create(
            header, mPendingPlayerInventory->player, mPendingPlayerInventory->revision, stacks, equipment);
        auto* complete = std::get_if<ReliablePlayerInventoryBaseline>(&created);
        if (!complete)
            return InventoryReplicationReceiveResult::InvalidChunkSequence;
        if (mConfirmedPlayerInventoryBaseline
            && complete->header.canonicalRevision == mConfirmedPlayerInventoryBaseline->header.canonicalRevision)
        {
            // Resync can sample the same committed image on a later server tick.
            // The canonical revision still requires identical inventory contents.
            complete->header.serverTick = mConfirmedPlayerInventoryBaseline->header.serverTick;
            const bool identical = *complete == *mConfirmedPlayerInventoryBaseline;
            mPendingPlayerInventory.reset();
            return identical ? InventoryReplicationReceiveResult::IdenticalDuplicate
                             : InventoryReplicationReceiveResult::ContradictorySameTick;
        }
        mConfirmedPlayerInventoryBaseline = std::move(*complete);
        mPendingPlayerInventory.reset();
        return InventoryReplicationReceiveResult::Applied;
    }

    InventoryReplicationReceiveResult ClientSessionStateMachine::receiveReliableContainerInventoryBaseline(
        ReliableContainerInventoryBaseline baseline)
    {
        if (mState != ClientSessionState::Established)
            return InventoryReplicationReceiveResult::NotEstablished;
        if (!mNegotiatedHello
            || !std::ranges::binary_search(
                mNegotiatedHello->negotiatedCapabilities(), inventoryReplicationCapability()))
            return InventoryReplicationReceiveResult::CapabilityNotNegotiated;
        if (!mSessionId)
            return InventoryReplicationReceiveResult::SessionNotBound;
        if (baseline.header.targetSessionId != *mSessionId)
            return InventoryReplicationReceiveResult::SessionMismatch;
        if (baseline.header.targetSessionGeneration != mGeneration)
            return InventoryReplicationReceiveResult::GenerationMismatch;
        if (baseline.header.chunkCount == 0 || baseline.header.chunkCount > ContainerInventoryChunkLimit
            || baseline.header.chunkIndex >= baseline.header.chunkCount)
            return InventoryReplicationReceiveResult::InvalidChunkSequence;
        const auto confirmed = std::ranges::lower_bound(mConfirmedContainerInventoryBaselines, baseline.container, {},
            &ReliableContainerInventoryBaseline::container);
        if (confirmed != mConfirmedContainerInventoryBaselines.end() && confirmed->container == baseline.container
            && baseline.header.canonicalRevision < confirmed->header.canonicalRevision)
            return InventoryReplicationReceiveResult::StaleTick;

        auto pending = mPendingContainerInventories.find(baseline.container);
        const auto sameSeries = [&](const ContainerInventoryChunks& chunks) {
            return chunks.header.targetSessionId == baseline.header.targetSessionId
                && chunks.header.targetSessionGeneration == baseline.header.targetSessionGeneration
                && chunks.header.serverTick == baseline.header.serverTick
                && chunks.header.canonicalRevision == baseline.header.canonicalRevision
                && chunks.header.chunkCount == baseline.header.chunkCount && chunks.container == baseline.container
                && chunks.cell == baseline.cell && chunks.position == baseline.position
                && chunks.revision == baseline.revision && chunks.capacityWeight == baseline.capacityWeight
                && chunks.lockLevel == baseline.lockLevel
                && chunks.contactRevision == baseline.contactRevision;
        };
        if (pending == mPendingContainerInventories.end() || !sameSeries(pending->second))
        {
            if (pending != mPendingContainerInventories.end()
                && baseline.header.canonicalRevision <= pending->second.header.canonicalRevision)
                return InventoryReplicationReceiveResult::ContradictorySameTick;
            if (pending == mPendingContainerInventories.end()
                && mPendingContainerInventories.size() >= MaximumInventoryContainers)
                return InventoryReplicationReceiveResult::InvalidChunkSequence;
            auto [inserted, unused] = mPendingContainerInventories.insert_or_assign(baseline.container,
                ContainerInventoryChunks{ baseline.header, baseline.container, baseline.cell, baseline.position,
                    baseline.revision, baseline.capacityWeight, baseline.lockLevel, baseline.contactRevision,
                    std::vector<std::optional<ReliableContainerInventoryBaseline>>(baseline.header.chunkCount) });
            (void)unused;
            pending = inserted;
        }
        auto& slot = pending->second.chunks[baseline.header.chunkIndex];
        if (slot)
            return *slot == baseline ? InventoryReplicationReceiveResult::IdenticalDuplicate
                                     : InventoryReplicationReceiveResult::ContradictorySameTick;
        slot = std::move(baseline);
        if (!std::ranges::all_of(pending->second.chunks, [](const auto& value) { return value.has_value(); }))
            return InventoryReplicationReceiveResult::ChunkAccepted;
        std::vector<CanonicalItemStack> stacks;
        for (const auto& chunk : pending->second.chunks)
            stacks.insert(stacks.end(), chunk->stacks.begin(), chunk->stacks.end());
        std::vector<EquipmentBinding> equipment;
        for (const auto& chunk : pending->second.chunks)
            equipment.insert(equipment.end(), chunk->equipment.begin(), chunk->equipment.end());
        std::ranges::sort(equipment, {}, &EquipmentBinding::slot);
        auto header = pending->second.header;
        header.chunkIndex = 0;
        header.chunkCount = 1;
        auto created
            = ReliableContainerInventoryBaseline::create(header, pending->second.container, pending->second.cell,
                pending->second.position, pending->second.revision, pending->second.capacityWeight, stacks, equipment,
                pending->second.lockLevel, pending->second.contactRevision);
        auto* complete = std::get_if<ReliableContainerInventoryBaseline>(&created);
        if (!complete)
            return InventoryReplicationReceiveResult::InvalidChunkSequence;
        const auto current = std::ranges::lower_bound(mConfirmedContainerInventoryBaselines, complete->container, {},
            &ReliableContainerInventoryBaseline::container);
        if (current != mConfirmedContainerInventoryBaselines.end() && current->container == complete->container)
        {
            if (current->header.canonicalRevision == complete->header.canonicalRevision)
            {
                complete->header.serverTick = current->header.serverTick;
                const bool identical = *current == *complete;
                mPendingContainerInventories.erase(pending);
                return identical ? InventoryReplicationReceiveResult::IdenticalDuplicate
                                 : InventoryReplicationReceiveResult::ContradictorySameTick;
            }
            *current = std::move(*complete);
        }
        else
            mConfirmedContainerInventoryBaselines.insert(current, std::move(*complete));
        mPendingContainerInventories.erase(pending);
        return InventoryReplicationReceiveResult::Applied;
    }

    InventoryReplicationReceiveResult ClientSessionStateMachine::receiveReliableGroundItemBaseline(
        ReliableGroundItemBaseline baseline)
    {
        if (mState != ClientSessionState::Established)
            return InventoryReplicationReceiveResult::NotEstablished;
        if (!mNegotiatedHello
            || !std::ranges::binary_search(
                mNegotiatedHello->negotiatedCapabilities(), inventoryReplicationCapability()))
            return InventoryReplicationReceiveResult::CapabilityNotNegotiated;
        if (!mSessionId)
            return InventoryReplicationReceiveResult::SessionNotBound;
        if (baseline.header.targetSessionId != *mSessionId)
            return InventoryReplicationReceiveResult::SessionMismatch;
        if (baseline.header.targetSessionGeneration != mGeneration)
            return InventoryReplicationReceiveResult::GenerationMismatch;
        if (baseline.header.chunkCount == 0 || baseline.header.chunkCount > GroundItemChunkLimit
            || baseline.header.chunkIndex >= baseline.header.chunkCount)
            return InventoryReplicationReceiveResult::InvalidChunkSequence;
        if (mConfirmedGroundItemBaseline
            && baseline.header.canonicalRevision < mConfirmedGroundItemBaseline->header.canonicalRevision)
            return InventoryReplicationReceiveResult::StaleTick;
        const auto sameSeries = [&](const GroundItemChunks& chunks) {
            return chunks.header.targetSessionId == baseline.header.targetSessionId
                && chunks.header.targetSessionGeneration == baseline.header.targetSessionGeneration
                && chunks.header.serverTick == baseline.header.serverTick
                && chunks.header.canonicalRevision == baseline.header.canonicalRevision
                && chunks.header.chunkCount == baseline.header.chunkCount && chunks.cell == baseline.cell;
        };
        if (!mPendingGroundItems || !sameSeries(*mPendingGroundItems))
        {
            if (mPendingGroundItems
                && baseline.header.canonicalRevision <= mPendingGroundItems->header.canonicalRevision)
                return InventoryReplicationReceiveResult::ContradictorySameTick;
            mPendingGroundItems = GroundItemChunks{ baseline.header, baseline.cell,
                std::vector<std::optional<ReliableGroundItemBaseline>>(baseline.header.chunkCount) };
        }
        auto& slot = mPendingGroundItems->chunks[baseline.header.chunkIndex];
        if (slot)
            return *slot == baseline ? InventoryReplicationReceiveResult::IdenticalDuplicate
                                     : InventoryReplicationReceiveResult::ContradictorySameTick;
        slot = std::move(baseline);
        if (!std::ranges::all_of(mPendingGroundItems->chunks, [](const auto& value) { return value.has_value(); }))
            return InventoryReplicationReceiveResult::ChunkAccepted;
        std::vector<GroundItemInterestMember> items;
        for (const auto& chunk : mPendingGroundItems->chunks)
            items.insert(items.end(), chunk->items.begin(), chunk->items.end());
        auto header = mPendingGroundItems->header;
        header.chunkIndex = 0;
        header.chunkCount = 1;
        if (mPendingGroundItems->chunks.size() != 1 && std::ranges::any_of(mPendingGroundItems->chunks,
                [](const auto& chunk) { return chunk->nativeWorld || !chunk->nativePlacements.empty() || !chunk->presentation.empty(); }))
            return InventoryReplicationReceiveResult::InvalidChunkSequence;
        const auto& native = *mPendingGroundItems->chunks.front();
        auto created = ReliableGroundItemBaseline::create(header, mPendingGroundItems->cell, items,
            native.nativePlacements, native.presentation, native.nativeWorld, native.door, native.teleportDoors, native.doors, native.neighbors, native.actorSpawns);
        auto* complete = std::get_if<ReliableGroundItemBaseline>(&created);
        if (!complete)
            return InventoryReplicationReceiveResult::InvalidChunkSequence;
        if (mConfirmedGroundItemBaseline
            && complete->header.canonicalRevision == mConfirmedGroundItemBaseline->header.canonicalRevision)
        {
            complete->header.serverTick = mConfirmedGroundItemBaseline->header.serverTick;
            const bool identical = *complete == *mConfirmedGroundItemBaseline;
            mPendingGroundItems.reset();
            return identical ? InventoryReplicationReceiveResult::IdenticalDuplicate
                             : InventoryReplicationReceiveResult::ContradictorySameTick;
        }
        const CellId completedCell = complete->cell;
        const CanonicalRevision completedRevision = complete->header.canonicalRevision;
        std::erase_if(mConfirmedContainerInventoryBaselines, [&](const auto& container) {
            return container.cell != completedCell || container.header.canonicalRevision != completedRevision;
        });
        std::erase_if(mPendingContainerInventories, [&](const auto& container) {
            return container.second.cell != completedCell
                || container.second.header.canonicalRevision != completedRevision;
        });
        mConfirmedGroundItemBaseline = std::move(*complete);
        mConfirmedDoorRevision.reset();
        mPendingGroundItems.reset();
        return InventoryReplicationReceiveResult::Applied;
    }

    InventoryReplicationReceiveResult ClientSessionStateMachine::receiveLatestWinsEquipmentSnapshot(
        LatestWinsEquipmentSnapshot snapshot)
    {
        if (mState != ClientSessionState::Established)
            return InventoryReplicationReceiveResult::NotEstablished;
        if (!mNegotiatedHello
            || !std::ranges::binary_search(
                mNegotiatedHello->negotiatedCapabilities(), inventoryReplicationCapability()))
            return InventoryReplicationReceiveResult::CapabilityNotNegotiated;
        if (!mSessionId)
            return InventoryReplicationReceiveResult::SessionNotBound;
        if (snapshot.characterBodies && !std::ranges::binary_search(
                mNegotiatedHello->negotiatedCapabilities(), playerAppearanceCapability()))
            return InventoryReplicationReceiveResult::CapabilityNotNegotiated;
        if (snapshot.targetSessionId != *mSessionId)
            return InventoryReplicationReceiveResult::SessionMismatch;
        if (snapshot.targetSessionGeneration != mGeneration)
            return InventoryReplicationReceiveResult::GenerationMismatch;
        if (mConfirmedEquipmentSnapshot)
        {
            if (snapshot.serverTick < mConfirmedEquipmentSnapshot->serverTick
                || snapshot.canonicalRevision < mConfirmedEquipmentSnapshot->canonicalRevision)
                return InventoryReplicationReceiveResult::StaleTick;
            // A join baseline and the following native simulation commit can
            // share a tick. Canonical revision orders those distinct commits.
            if (snapshot.serverTick == mConfirmedEquipmentSnapshot->serverTick
                && snapshot.canonicalRevision == mConfirmedEquipmentSnapshot->canonicalRevision)
                return snapshot == *mConfirmedEquipmentSnapshot
                    ? InventoryReplicationReceiveResult::IdenticalDuplicate
                    : InventoryReplicationReceiveResult::ContradictorySameTick;
        }
        mConfirmedEquipmentSnapshot = std::move(snapshot);
        return InventoryReplicationReceiveResult::Applied;
    }

    bool ClientSessionStateMachine::scalableWireNegotiated() const noexcept
    {
        return mNegotiatedHello
            && std::ranges::binary_search(mNegotiatedHello->negotiatedCapabilities(), scalableWireCapability());
    }

    InventoryReplicationReceiveResult ClientSessionStateMachine::receiveReliableDoorStateUpdate(
        ReliableDoorStateUpdate update)
    {
        if (mState != ClientSessionState::Established)
            return InventoryReplicationReceiveResult::NotEstablished;
        if (!scalableWireNegotiated()
            || !std::ranges::binary_search(
                mNegotiatedHello->negotiatedCapabilities(), inventoryReplicationCapability()))
            return InventoryReplicationReceiveResult::CapabilityNotNegotiated;
        if (!mSessionId)
            return InventoryReplicationReceiveResult::SessionNotBound;
        if (!mConfirmedGroundItemBaseline)
            return InventoryReplicationReceiveResult::StaleTick;
        const auto minDoorRev = mConfirmedDoorRevision
            ? std::max(*mConfirmedDoorRevision, mConfirmedGroundItemBaseline->header.canonicalRevision)
            : mConfirmedGroundItemBaseline->header.canonicalRevision;
        if (update.canonicalRevision < minDoorRev)
            return InventoryReplicationReceiveResult::StaleTick;

        std::vector<NativeDoorSnapshot>* targetDoors = nullptr;
        const bool isPrimaryCell = (update.cell == mConfirmedGroundItemBaseline->cell);
        if (isPrimaryCell)
            targetDoors = &mConfirmedGroundItemBaseline->doors;
        else
        {
            const auto found = std::ranges::find(
                mConfirmedGroundItemBaseline->neighbors, update.cell, &ReliableGroundItemBaseline::cell);
            if (found != mConfirmedGroundItemBaseline->neighbors.end())
                targetDoors = &found->doors;
        }
        if (!targetDoors)
            return InventoryReplicationReceiveResult::IdenticalDuplicate;

        bool changed = false;
        for (const auto& door : update.doors)
        {
            const auto it = std::ranges::lower_bound(*targetDoors, door.placement, {}, &NativeDoorSnapshot::placement);
            if (it != targetDoors->end() && it->placement == door.placement)
            {
                if (*it != door)
                {
                    *it = door;
                    changed = true;
                }
            }
            else
            {
                targetDoors->insert(it, door);
                changed = true;
            }
            if (isPrimaryCell && mConfirmedGroundItemBaseline->door
                && mConfirmedGroundItemBaseline->door->placement == door.placement)
                mConfirmedGroundItemBaseline->door = door;
        }
        if (update.serverTick > mConfirmedGroundItemBaseline->header.serverTick)
            mConfirmedGroundItemBaseline->header.serverTick = update.serverTick;
        if (!mConfirmedDoorRevision || update.canonicalRevision > *mConfirmedDoorRevision)
            mConfirmedDoorRevision = update.canonicalRevision;
        return changed ? InventoryReplicationReceiveResult::Applied
                       : InventoryReplicationReceiveResult::IdenticalDuplicate;
    }

    InventoryReplicationReceiveResult ClientSessionStateMachine::receiveReliableGroundCellPatch(
        ReliableGroundCellPatch patch)
    {
        if (mState != ClientSessionState::Established)
            return InventoryReplicationReceiveResult::NotEstablished;
        if (!scalableWireNegotiated()
            || !std::ranges::binary_search(
                mNegotiatedHello->negotiatedCapabilities(), inventoryReplicationCapability()))
            return InventoryReplicationReceiveResult::CapabilityNotNegotiated;
        if (!mSessionId)
            return InventoryReplicationReceiveResult::SessionNotBound;
        if (!mConfirmedGroundItemBaseline)
            return InventoryReplicationReceiveResult::StaleTick;
        if (patch.canonicalRevision < mConfirmedGroundItemBaseline->header.canonicalRevision)
            return InventoryReplicationReceiveResult::StaleTick;

        if (patch.cell == mConfirmedGroundItemBaseline->cell)
        {
            mConfirmedGroundItemBaseline->nativeWorld = patch.nativeWorld;
            mConfirmedGroundItemBaseline->items = std::move(patch.items);
            mConfirmedGroundItemBaseline->nativePlacements = std::move(patch.nativePlacements);
            mConfirmedGroundItemBaseline->presentation = std::move(patch.presentation);
            mConfirmedGroundItemBaseline->teleportDoors = std::move(patch.teleportDoors);
            mConfirmedGroundItemBaseline->doors = std::move(patch.doors);
            mConfirmedGroundItemBaseline->actorSpawns = std::move(patch.actorSpawns);
            if (!mConfirmedGroundItemBaseline->doors.empty())
                mConfirmedGroundItemBaseline->door = mConfirmedGroundItemBaseline->doors.front();
            else
                mConfirmedGroundItemBaseline->door.reset();
        }
        else
        {
            const auto found = std::ranges::find(
                mConfirmedGroundItemBaseline->neighbors, patch.cell, &ReliableGroundItemBaseline::cell);
            if (found != mConfirmedGroundItemBaseline->neighbors.end())
            {
                found->items = std::move(patch.items);
                found->nativePlacements = std::move(patch.nativePlacements);
                found->presentation = std::move(patch.presentation);
                found->teleportDoors = std::move(patch.teleportDoors);
                found->doors = std::move(patch.doors);
                found->actorSpawns = std::move(patch.actorSpawns);
            }
            else if (sharesCellNeighborhood(patch.cell, mConfirmedGroundItemBaseline->cell))
            {
                ReliableGroundItemBaseline neighbor{ mConfirmedGroundItemBaseline->header, patch.cell,
                    std::move(patch.items), std::move(patch.nativePlacements), std::move(patch.presentation),
                    patch.nativeWorld, std::nullopt, std::move(patch.teleportDoors), std::move(patch.doors), {},
                    std::move(patch.actorSpawns) };
                if (!neighbor.doors.empty())
                    neighbor.door = neighbor.doors.front();
                const auto insertAt = std::ranges::lower_bound(
                    mConfirmedGroundItemBaseline->neighbors, neighbor.cell, {}, &ReliableGroundItemBaseline::cell);
                mConfirmedGroundItemBaseline->neighbors.insert(insertAt, std::move(neighbor));
            }
            else
            {
                return InventoryReplicationReceiveResult::IdenticalDuplicate;
            }
        }
        if (!patch.removedContainers.empty())
        {
            std::erase_if(mConfirmedContainerInventoryBaselines, [&](const auto& container) {
                return std::ranges::binary_search(patch.removedContainers, container.container);
            });
            std::erase_if(mPendingContainerInventories, [&](const auto& entry) {
                return std::ranges::binary_search(patch.removedContainers, entry.first);
            });
        }
        if (patch.serverTick > mConfirmedGroundItemBaseline->header.serverTick)
            mConfirmedGroundItemBaseline->header.serverTick = patch.serverTick;
        if (patch.canonicalRevision > mConfirmedGroundItemBaseline->header.canonicalRevision)
            mConfirmedGroundItemBaseline->header.canonicalRevision = patch.canonicalRevision;
        return InventoryReplicationReceiveResult::Applied;
    }

    InventoryReplicationReceiveResult ClientSessionStateMachine::receiveReliableEquipmentUpdate(
        ReliableEquipmentUpdate update)
    {
        if (mState != ClientSessionState::Established)
            return InventoryReplicationReceiveResult::NotEstablished;
        if (!scalableWireNegotiated()
            || !std::ranges::binary_search(
                mNegotiatedHello->negotiatedCapabilities(), inventoryReplicationCapability()))
            return InventoryReplicationReceiveResult::CapabilityNotNegotiated;
        if (!mSessionId)
            return InventoryReplicationReceiveResult::SessionNotBound;
        if (update.characterBodies
            && !std::ranges::binary_search(mNegotiatedHello->negotiatedCapabilities(), playerAppearanceCapability()))
            return InventoryReplicationReceiveResult::CapabilityNotNegotiated;
        if (mConfirmedEquipmentSnapshot
            && update.canonicalRevision < mConfirmedEquipmentSnapshot->canonicalRevision)
            return InventoryReplicationReceiveResult::StaleTick;

        if (!mConfirmedEquipmentSnapshot)
        {
            mConfirmedEquipmentSnapshot = LatestWinsEquipmentSnapshot{ *mSessionId, mGeneration, update.serverTick,
                update.canonicalRevision, {}, {}, {}, {}, update.characterBodies, {}, update.physicalScope };
        }
        auto& eq = *mConfirmedEquipmentSnapshot;
        const bool scopeChanged = (eq.physicalScope != update.physicalScope);
        eq.physicalScope = update.physicalScope;
        eq.characterBodies = update.characterBodies;

        if (update.completeBaseline)
        {
            eq.members = std::move(update.members);
            std::ranges::sort(eq.members, {}, &PublicEquipmentMember::player);
            eq.actors = std::move(update.actors);
            std::ranges::sort(eq.actors, {}, &PublicActorEquipmentMember::actor);
            eq.appearances = std::move(update.appearances);
            std::ranges::sort(eq.appearances, {}, &PublicPlayerAppearance::player);
            if (update.hiddenActorsPresent)
            {
                eq.hiddenActors = std::move(update.hiddenActors);
                std::ranges::sort(eq.hiddenActors);
            }
            else
            {
                eq.hiddenActors.clear();
            }
            if (scopeChanged)
                eq.motions.clear();
        }
        else
        {
            if (update.hiddenActorsPresent)
            {
                eq.hiddenActors = std::move(update.hiddenActors);
                std::ranges::sort(eq.hiddenActors);
            }
            if (scopeChanged)
                eq.motions.clear();
            if (!update.removedPlayers.empty())
            {
                std::erase_if(eq.members, [&](const auto& m) {
                    return std::ranges::find(update.removedPlayers, m.player) != update.removedPlayers.end();
                });
                std::erase_if(eq.appearances, [&](const auto& a) {
                    return std::ranges::find(update.removedPlayers, a.player) != update.removedPlayers.end();
                });
            }
            if (!update.removedActors.empty())
            {
                std::erase_if(eq.actors, [&](const auto& a) {
                    return std::ranges::find(update.removedActors, a.actor) != update.removedActors.end();
                });
                std::erase_if(eq.motions, [&](const auto& m) {
                    return std::ranges::any_of(update.removedActors,
                        [&](ContainerId id) { return id.value() == m.placement; });
                });
            }
            for (auto& m : update.members)
            {
                const auto it = std::ranges::lower_bound(eq.members, m.player, {}, &PublicEquipmentMember::player);
                if (it != eq.members.end() && it->player == m.player)
                    *it = std::move(m);
                else
                    eq.members.insert(it, std::move(m));
            }
            for (auto& a : update.actors)
            {
                const auto it = std::ranges::lower_bound(eq.actors, a.actor, {}, &PublicActorEquipmentMember::actor);
                if (it != eq.actors.end() && it->actor == a.actor)
                    *it = std::move(a);
                else
                    eq.actors.insert(it, std::move(a));
            }
            for (auto& app : update.appearances)
            {
                const auto it
                    = std::ranges::lower_bound(eq.appearances, app.player, {}, &PublicPlayerAppearance::player);
                if (it != eq.appearances.end() && it->player == app.player)
                    *it = std::move(app);
                else
                    eq.appearances.insert(it, std::move(app));
            }
        }
        if (update.serverTick > eq.serverTick)
            eq.serverTick = update.serverTick;
        if (update.canonicalRevision > eq.canonicalRevision)
            eq.canonicalRevision = update.canonicalRevision;
        return InventoryReplicationReceiveResult::Applied;
    }

    LatestWinsSnapshotReceiveResult ClientSessionStateMachine::receiveCompactWorldSpatial(ServerTick serverTick,
        CanonicalRevision canonicalRevision, const std::optional<CompactWorldSelfHeader>& selfHeader,
        std::span<const CompactPlayerSpatialDelta> players, std::span<const CompactNpcMotionDelta> npcMotions,
        bool& equipmentMotionsUpdated)
    {
        equipmentMotionsUpdated = false;
        if (mState != ClientSessionState::Established)
            return LatestWinsSnapshotReceiveResult::NotEstablished;
        if (!scalableWireNegotiated())
            return LatestWinsSnapshotReceiveResult::TargetBindingMismatch;
        if (!mSessionId)
            return LatestWinsSnapshotReceiveResult::SessionNotBound;

        if (mConfirmedSnapshot)
        {
            const auto currentRev = mConfirmedSnapshot->header().canonicalRevision();
            if (canonicalRevision < currentRev)
                return LatestWinsSnapshotReceiveResult::StaleTick;
            if (canonicalRevision == currentRev && !mConfirmedSnapshot->view().entries().empty())
            {
                const auto selfIt = std::ranges::find(mConfirmedSnapshot->view().entries(),
                    mConfirmedSnapshot->header().targetPlayerId(), &SpatialEntitySnapshot::playerId);
                if (selfIt != mConfirmedSnapshot->view().entries().end() && serverTick <= selfIt->serverTick())
                    return LatestWinsSnapshotReceiveResult::StaleTick;
            }
            if (selfHeader && selfHeader->acknowledgedCommandSequence)
            {
                const auto& currentAck = mConfirmedSnapshot->header().acknowledgedCommandSequence();
                if (currentAck && *selfHeader->acknowledgedCommandSequence < *currentAck)
                    return LatestWinsSnapshotReceiveResult::RegressingAcknowledgement;
            }
        }

        // Start from cached entries (if any) and drop players no longer in observed interest.
        std::vector<SpatialEntitySnapshot> entries;
        if (mConfirmedSnapshot)
        {
            const auto existing = mConfirmedSnapshot->view().entries();
            entries.reserve(existing.size() + players.size() + 1);
            for (const auto& e : existing)
            {
                const bool isSelf = mTargetPlayerId && e.playerId() == *mTargetPlayerId;
                const bool observed = isSelf || mObservedPlayers.empty()
                    || std::ranges::any_of(mObservedPlayers,
                        [&](const auto& obs) { return obs.playerId == e.playerId(); });
                if (observed)
                    entries.push_back(e);
            }
        }

        const auto upsertDelta = [&](const CompactPlayerSpatialDelta& delta, bool isSelfDelta) -> bool {
            const auto existingIt = std::ranges::find(entries, delta.playerId, &SpatialEntitySnapshot::playerId);
            std::optional<EntityId> entityId = delta.entityId;
            if (!entityId && existingIt != entries.end())
                entityId = existingIt->entityId();
            if (!entityId)
            {
                const auto obsIt = std::ranges::find(mObservedPlayers, delta.playerId, &ObservedPlayer::playerId);
                if (obsIt != mObservedPlayers.end())
                    entityId = obsIt->entityId;
            }
            if (!entityId && isSelfDelta)
                entityId = mTargetEntityId;

            std::optional<AppearanceId> appearanceId = delta.appearanceId;
            if (!appearanceId && existingIt != entries.end())
                appearanceId = existingIt->appearanceId();
            else if (!appearanceId && entityId)
                appearanceId = AppearanceId::fromValue(1);

            std::optional<EntityRevision> entityRev = delta.entityRevision;
            if (!entityRev && existingIt != entries.end())
                entityRev = existingIt->entityRevision();
            else if (!entityRev)
                entityRev = EntityRevision::initial();

            std::optional<AuthorityEpoch> epoch = delta.authorityEpoch;
            if (!epoch && existingIt != entries.end())
                epoch = existingIt->authorityEpoch();
            else if (!epoch)
                epoch = AuthorityEpoch::initial();

            std::optional<CellId> cell = delta.cell;
            if (!cell && existingIt != entries.end())
                cell = existingIt->transform().cell();
            else if (!cell && mConfirmedSnapshot)
            {
                const auto selfIt = std::ranges::find(entries,
                    mConfirmedSnapshot->header().targetPlayerId(), &SpatialEntitySnapshot::playerId);
                if (selfIt != entries.end())
                    cell = selfIt->transform().cell();
            }

            if (!entityId || !appearanceId || !entityRev || !epoch || !cell)
                return false;

            SpatialEntitySnapshot updated(serverTick, delta.playerId, *entityId, *appearanceId, *entityRev, *epoch,
                Transform(*cell, delta.position, delta.orientation), delta.linearVelocity, delta.locomotionMode);
            if (existingIt != entries.end())
                *existingIt = updated;
            else
                entries.push_back(updated);
            return true;
        };

        std::optional<PlayerId> targetPlayer = mTargetPlayerId;
        std::optional<EntityId> targetEntity = mTargetEntityId;
        if (selfHeader && selfHeader->selfSpatial)
        {
            if (targetPlayer && *targetPlayer != selfHeader->selfSpatial->playerId)
                return LatestWinsSnapshotReceiveResult::TargetBindingMismatch;
            if (targetEntity && selfHeader->selfSpatial->entityId
                && *targetEntity != *selfHeader->selfSpatial->entityId)
                return LatestWinsSnapshotReceiveResult::TargetBindingMismatch;
            if (!upsertDelta(*selfHeader->selfSpatial, true))
                return LatestWinsSnapshotReceiveResult::TargetBindingMissing;
            targetPlayer = selfHeader->selfSpatial->playerId;
            const auto selfIt = std::ranges::find(entries, *targetPlayer, &SpatialEntitySnapshot::playerId);
            if (selfIt == entries.end())
                return LatestWinsSnapshotReceiveResult::TargetBindingMissing;
            targetEntity = selfIt->entityId();
        }
        for (const auto& delta : players)
        {
            if (targetPlayer && delta.playerId == *targetPlayer)
                continue;
            (void)upsertDelta(delta, false);
        }

        if (!targetPlayer || !targetEntity)
            return LatestWinsSnapshotReceiveResult::TargetBindingMissing;
        if (mConfirmedPlayerInventoryBaseline && mConfirmedPlayerInventoryBaseline->player != *targetPlayer)
            return LatestWinsSnapshotReceiveResult::TargetBindingMismatch;

        std::ranges::sort(entries, {}, &SpatialEntitySnapshot::entityId);
        auto viewResult = SpatialWorldView::create(entries);
        auto* view = std::get_if<SpatialWorldView>(&viewResult);
        if (!view)
            return LatestWinsSnapshotReceiveResult::TargetBindingMissing;

        const auto ackSeq = (selfHeader && selfHeader->acknowledgedCommandSequence)
            ? selfHeader->acknowledgedCommandSequence
            : (mConfirmedSnapshot ? mConfirmedSnapshot->header().acknowledgedCommandSequence() : std::nullopt);
        const auto physics = (selfHeader && selfHeader->selfPhysics)
            ? selfHeader->selfPhysics
            : (mConfirmedSnapshot ? mConfirmedSnapshot->playerPhysics() : std::nullopt);

        LatestWinsSnapshotHeader header(
            *mSessionId, mGeneration, *targetPlayer, *targetEntity, canonicalRevision, ackSeq);
        mTargetPlayerId = *targetPlayer;
        mTargetEntityId = *targetEntity;
        mConfirmedSnapshot = LatestWinsSnapshot(header, std::move(*view), physics);

        if (mConfirmedEquipmentSnapshot)
        {
            auto& eq = *mConfirmedEquipmentSnapshot;
            if (selfHeader && !selfHeader->removedCombatActors.empty())
            {
                const auto erased = std::erase_if(eq.motions, [&](const NativeActorMotion& m) {
                    return std::ranges::any_of(selfHeader->removedCombatActors,
                        [&](ActorId id) { return id.value() == m.placement; });
                });
                if (erased > 0)
                    equipmentMotionsUpdated = true;
            }
            for (const auto& delta : npcMotions)
            {
                NativeActorMotion motion{ delta.placement, delta.tick, delta.position, delta.velocity, delta.yaw };
                const auto it = std::ranges::lower_bound(eq.motions, motion.placement, {}, &NativeActorMotion::placement);
                if (it != eq.motions.end() && it->placement == motion.placement)
                {
                    if (*it != motion)
                    {
                        *it = motion;
                        equipmentMotionsUpdated = true;
                    }
                }
                else
                {
                    eq.motions.insert(it, motion);
                    equipmentMotionsUpdated = true;
                }
            }
            if (equipmentMotionsUpdated)
            {
                if (serverTick > eq.serverTick)
                    eq.serverTick = serverTick;
                if (canonicalRevision > eq.canonicalRevision)
                    eq.canonicalRevision = canonicalRevision;
            }
        }
        return LatestWinsSnapshotReceiveResult::Applied;
    }

    bool ClientSessionStateMachine::inventoryReplicationComplete() const noexcept
    {
        if (!mConfirmedSnapshot || !mConfirmedPlayerInventoryBaseline || !mConfirmedGroundItemBaseline
            || !mConfirmedEquipmentSnapshot)
            return false;
        if (scalableWireNegotiated())
        {
            const auto baselineMin = mConfirmedInterestBaseline
                ? mConfirmedInterestBaseline->canonicalRevision()
                : CanonicalRevision::initial();
            return mConfirmedGroundItemBaseline->header.canonicalRevision >= baselineMin
                && mConfirmedEquipmentSnapshot->canonicalRevision >= baselineMin
                && mConfirmedSnapshot->header().canonicalRevision() >= baselineMin;
        }
        const auto revision = mConfirmedPlayerInventoryBaseline->header.canonicalRevision;
        return mConfirmedGroundItemBaseline->header.canonicalRevision == revision
            && mConfirmedEquipmentSnapshot->canonicalRevision >= revision
            && mConfirmedSnapshot->header().canonicalRevision() >= revision;
    }

    WeatherReplicationReceiveResult ClientSessionStateMachine::receiveReliableWeatherState(
        ReliableWeatherState state)
    try
    {
        if (mState != ClientSessionState::Established)
            return WeatherReplicationReceiveResult::NotEstablished;
        if (!mNegotiatedHello
            || !std::ranges::binary_search(
                mNegotiatedHello->negotiatedCapabilities(), weatherReplicationCapability()))
            return WeatherReplicationReceiveResult::CapabilityNotNegotiated;
        if (!mSessionId)
            return WeatherReplicationReceiveResult::SessionNotBound;
        const auto& header = state.header();
        if (header.targetSessionId != *mSessionId)
            return WeatherReplicationReceiveResult::SessionMismatch;
        if (header.targetSessionGeneration != mGeneration)
            return WeatherReplicationReceiveResult::GenerationMismatch;
        if (!header.completeBaseline && !mWeatherBaselineComplete)
            return WeatherReplicationReceiveResult::BaselineMissing;
        if (mWeatherCanonicalRevision && header.canonicalRevision < *mWeatherCanonicalRevision)
            return WeatherReplicationReceiveResult::StaleRevision;
        if (mWeatherCanonicalRevision && header.canonicalRevision == *mWeatherCanonicalRevision
            && !header.completeBaseline)
        {
            for (const auto& incoming : state.regions())
            {
                const auto found = std::ranges::lower_bound(
                    mConfirmedWeather, incoming.region, {}, &WeatherRegionSnapshot::region);
                if (found == mConfirmedWeather.end() || found->region != incoming.region || *found != incoming)
                    return WeatherReplicationReceiveResult::ContradictorySameRevision;
            }
            return WeatherReplicationReceiveResult::IdenticalDuplicate;
        }
        if (mWeatherServerTick && header.serverTick < *mWeatherServerTick)
            return WeatherReplicationReceiveResult::StaleRevision;

        const auto sameGroup = [&](const WeatherStateHeader& value) {
            return value.targetSessionId == header.targetSessionId
                && value.targetSessionGeneration == header.targetSessionGeneration
                && value.serverTick == header.serverTick
                && value.canonicalRevision == header.canonicalRevision
                && value.chunkCount == header.chunkCount
                && value.completeBaseline == header.completeBaseline;
        };
        if (!mPendingWeather)
            mPendingWeather.emplace(PendingWeatherState{ header,
                std::vector<std::optional<ReliableWeatherState>>(header.chunkCount) });
        else if (!sameGroup(mPendingWeather->header))
            return WeatherReplicationReceiveResult::InvalidChunkSequence;
        auto& slot = mPendingWeather->chunks[header.chunkIndex];
        if (slot)
            return *slot == state ? WeatherReplicationReceiveResult::ChunkAccepted
                                  : WeatherReplicationReceiveResult::InvalidChunkSequence;
        slot = std::move(state);
        if (std::ranges::any_of(mPendingWeather->chunks, [](const auto& chunk) { return !chunk.has_value(); }))
            return WeatherReplicationReceiveResult::ChunkAccepted;

        std::vector<WeatherRegionSnapshot> assembled;
        for (const auto& chunk : mPendingWeather->chunks)
        {
            for (const auto& region : chunk->regions())
            {
                if (!assembled.empty() && assembled.back().region >= region.region)
                {
                    mPendingWeather.reset();
                    return WeatherReplicationReceiveResult::InvalidChunkSequence;
                }
                assembled.push_back(region);
            }
        }
        if (header.completeBaseline)
        {
            if (mWeatherCanonicalRevision && header.canonicalRevision == *mWeatherCanonicalRevision)
            {
                if (assembled != mConfirmedWeather)
                {
                    mPendingWeather.reset();
                    return WeatherReplicationReceiveResult::ContradictorySameRevision;
                }
                if (mWeatherServerTick && header.serverTick == *mWeatherServerTick)
                {
                    mPendingWeather.reset();
                    return WeatherReplicationReceiveResult::IdenticalDuplicate;
                }
            }
            mConfirmedWeather = std::move(assembled);
            mWeatherBaselineComplete = true;
        }
        else
        {
            auto next = mConfirmedWeather;
            for (const auto& incoming : assembled)
            {
                const auto found = std::ranges::lower_bound(next, incoming.region, {}, &WeatherRegionSnapshot::region);
                if (found == next.end() || found->region != incoming.region)
                {
                    mPendingWeather.reset();
                    return WeatherReplicationReceiveResult::ContradictorySameRevision;
                }
                const auto expected = found->revision.next();
                if (!expected || incoming.revision != *expected)
                {
                    mPendingWeather.reset();
                    return incoming.revision <= found->revision ? WeatherReplicationReceiveResult::StaleRevision
                                                                : WeatherReplicationReceiveResult::RevisionGap;
                }
                *found = incoming;
            }
            mConfirmedWeather = std::move(next);
        }
        mWeatherCanonicalRevision = header.canonicalRevision;
        mWeatherServerTick = header.serverTick;
        mPendingWeather.reset();
        return WeatherReplicationReceiveResult::Applied;
    }
    catch (...)
    {
        mPendingWeather.reset();
        return WeatherReplicationReceiveResult::InvalidChunkSequence;
    }

    WorldTimeReplicationReceiveResult ClientSessionStateMachine::receiveReliableWorldTimeState(
        ReliableWorldTimeState state)
    {
        if (mState != ClientSessionState::Established)
            return WorldTimeReplicationReceiveResult::NotEstablished;
        if (!mNegotiatedHello
            || !std::ranges::binary_search(
                mNegotiatedHello->negotiatedCapabilities(), worldTimeReplicationCapability()))
            return WorldTimeReplicationReceiveResult::CapabilityNotNegotiated;
        if (!mSessionId)
            return WorldTimeReplicationReceiveResult::SessionNotBound;
        if (state.targetSessionId != *mSessionId)
            return WorldTimeReplicationReceiveResult::SessionMismatch;
        if (state.targetSessionGeneration != mGeneration)
            return WorldTimeReplicationReceiveResult::GenerationMismatch;
        if (!state.completeBaseline && !mWorldTimeBaselineComplete)
            return WorldTimeReplicationReceiveResult::BaselineMissing;
        if (mConfirmedWorldTime)
        {
            if (state.serverTick < mConfirmedWorldTime->serverTick
                || state.canonicalRevision < mConfirmedWorldTime->canonicalRevision
                || state.time.revision < mConfirmedWorldTime->time.revision)
                return WorldTimeReplicationReceiveResult::StaleRevision;
            if (state.serverTick == mConfirmedWorldTime->serverTick)
            {
                if (state.canonicalRevision == mConfirmedWorldTime->canonicalRevision
                    && state.time.revision == mConfirmedWorldTime->time.revision)
                    return state.time == mConfirmedWorldTime->time
                        ? WorldTimeReplicationReceiveResult::IdenticalDuplicate
                        : WorldTimeReplicationReceiveResult::ContradictorySameRevision;
            }
        }
        mWorldTimeBaselineComplete = mWorldTimeBaselineComplete || state.completeBaseline;
        mConfirmedWorldTime = std::move(state);
        return WorldTimeReplicationReceiveResult::Applied;
    }
}
