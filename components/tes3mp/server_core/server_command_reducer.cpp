#include <tes3mp/character_profile.hpp>
#include <tes3mp/movement_policy.hpp>
#include <tes3mp/server_command_reducer.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <optional>
#include <utility>
#include <variant>

namespace
{
    using namespace TES3MP;

    CommandReductionObservationOutcome observationOutcome(CommandDisposition disposition) noexcept
    {
        switch (disposition)
        {
            case CommandDisposition::Applied:
                return CommandReductionObservationOutcome::Applied;
            case CommandDisposition::UnknownSession:
                return CommandReductionObservationOutcome::UnknownSession;
            case CommandDisposition::SessionGenerationMismatch:
                return CommandReductionObservationOutcome::SessionGenerationMismatch;
            case CommandDisposition::AlreadyFinalized:
                return CommandReductionObservationOutcome::AlreadyFinalized;
            case CommandDisposition::SequenceGap:
                return CommandReductionObservationOutcome::SequenceGap;
            case CommandDisposition::DuplicateCommandId:
                return CommandReductionObservationOutcome::DuplicateCommandId;
            case CommandDisposition::EntityBindingMismatch:
                return CommandReductionObservationOutcome::EntityBindingMismatch;
            case CommandDisposition::EntityRevisionMismatch:
                return CommandReductionObservationOutcome::EntityRevisionMismatch;
            case CommandDisposition::AuthorityEpochMismatch:
                return CommandReductionObservationOutcome::AuthorityEpochMismatch;
            case CommandDisposition::SpatialTickRegression:
                return CommandReductionObservationOutcome::SpatialTickRegression;
            case CommandDisposition::EntityRevisionExhausted:
                return CommandReductionObservationOutcome::EntityRevisionExhausted;
            case CommandDisposition::UnknownCell:
                return CommandReductionObservationOutcome::UnknownCell;
            case CommandDisposition::MotionOutOfRange:
                return CommandReductionObservationOutcome::MotionOutOfRange;
            case CommandDisposition::ObjectInteractionRejected:
                return CommandReductionObservationOutcome::ObjectInteractionRejected;
            case CommandDisposition::InventoryTransactionRejected:
                return CommandReductionObservationOutcome::InventoryTransactionRejected;
            case CommandDisposition::CombatRejected:
                return CommandReductionObservationOutcome::CombatRejected;
            case CommandDisposition::DialogueChoiceRejected:
                return CommandReductionObservationOutcome::DialogueChoiceRejected;
            case CommandDisposition::WaitRestRejected:
                return CommandReductionObservationOutcome::WaitRestRejected;
        }
        return CommandReductionObservationOutcome::CandidateStateInvalid;
    }

    CommandReductionObservationOutcome observationOutcome(CommandBatchReductionError error) noexcept
    {
        switch (error)
        {
            case CommandBatchReductionError::CommandLimitExceeded:
                return CommandReductionObservationOutcome::CommandLimitExceeded;
            case CommandBatchReductionError::EligibleTickMismatch:
                return CommandReductionObservationOutcome::EligibleTickMismatch;
            case CommandBatchReductionError::IngressOrdinalNotStrictlyIncreasing:
                return CommandReductionObservationOutcome::IngressOrdinalNotStrictlyIncreasing;
            case CommandBatchReductionError::StateVersionCapacityExceeded:
                return CommandReductionObservationOutcome::StateVersionCapacityExceeded;
            case CommandBatchReductionError::CandidateStateInvalid:
            case CommandBatchReductionError::None:
                break;
        }
        return CommandReductionObservationOutcome::CandidateStateInvalid;
    }

    MetricDimensionValue metricValue(CommandReductionObservationOutcome outcome) noexcept
    {
        switch (outcome)
        {
            case CommandReductionObservationOutcome::Applied:
            case CommandReductionObservationOutcome::UnknownSession:
            case CommandReductionObservationOutcome::SessionGenerationMismatch:
            case CommandReductionObservationOutcome::AlreadyFinalized:
            case CommandReductionObservationOutcome::SequenceGap:
            case CommandReductionObservationOutcome::DuplicateCommandId:
            case CommandReductionObservationOutcome::EntityBindingMismatch:
            case CommandReductionObservationOutcome::EntityRevisionMismatch:
            case CommandReductionObservationOutcome::AuthorityEpochMismatch:
            case CommandReductionObservationOutcome::SpatialTickRegression:
            case CommandReductionObservationOutcome::EntityRevisionExhausted:
            case CommandReductionObservationOutcome::CommandLimitExceeded:
            case CommandReductionObservationOutcome::EligibleTickMismatch:
            case CommandReductionObservationOutcome::IngressOrdinalNotStrictlyIncreasing:
            case CommandReductionObservationOutcome::CandidateStateInvalid:
            case CommandReductionObservationOutcome::StateVersionCapacityExceeded:
            case CommandReductionObservationOutcome::UnknownCell:
            case CommandReductionObservationOutcome::MotionOutOfRange:
            case CommandReductionObservationOutcome::ObjectInteractionRejected:
            case CommandReductionObservationOutcome::InventoryTransactionRejected:
                return static_cast<MetricDimensionValue>(
                    static_cast<std::uint8_t>(MetricDimensionValue::CommandReductionApplied)
                    + static_cast<std::uint8_t>(outcome));
            case CommandReductionObservationOutcome::CombatRejected:
                return MetricDimensionValue::CommandReductionCombatRejected;
            case CommandReductionObservationOutcome::DialogueChoiceRejected:
                return MetricDimensionValue::CommandReductionDialogueChoiceRejected;
            case CommandReductionObservationOutcome::WaitRestRejected:
                return MetricDimensionValue::CommandReductionWaitRestRejected;
        }
        return MetricDimensionValue::CommandReductionCandidateStateInvalid;
    }

    bool finalizableSequence(const CanonicalSessionProgress& session, CommandSequence sequence) noexcept
    {
        const auto finalized = session.highestContiguousFinalizedCommand();
        if (!finalized)
            return sequence == CommandSequence::initial();
        const auto next = finalized->next();
        return next && sequence == *next;
    }

    CommandDisposition nonFinalSequenceDisposition(
        const CanonicalSessionProgress& session, CommandSequence sequence) noexcept
    {
        const auto finalized = session.highestContiguousFinalizedCommand();
        return finalized && sequence <= *finalized ? CommandDisposition::AlreadyFinalized
                                                   : CommandDisposition::SequenceGap;
    }

    std::variant<CanonicalServerState, CanonicalStateError> replacementState(const CanonicalServerState& current,
        std::size_t sessionIndex, FinalizedCommandRecord finalizedCommand, std::optional<std::size_t> playerIndex,
        std::optional<CanonicalPlayerEntityState> playerReplacement)
    {
        std::vector<CanonicalPlayerEntityState> players(current.players().begin(), current.players().end());
        std::vector<CanonicalSessionProgress> sessions(
            current.activeSessions().begin(), current.activeSessions().end());

        const CanonicalSessionProgress& session = sessions[sessionIndex];
        std::vector<FinalizedCommandRecord> history(
            session.finalizedCommandHistory().begin(), session.finalizedCommandHistory().end());
        if (history.size() == MaximumFinalizedCommandHistory)
            history.erase(history.begin());
        history.push_back(finalizedCommand);
        auto replacementSession = createCanonicalSessionProgress(session.sessionId(), session.sessionGeneration(),
            session.playerId(), session.entityId(), finalizedCommand.commandSequence(), history);
        if (const auto* error = std::get_if<CanonicalSessionHistoryError>(&replacementSession))
            return CanonicalStateError{ CanonicalStateErrorCode::FinalizedHistoryNotStrictlyOrdered, sessionIndex,
                error->value, error->relatedValue };
        sessions[sessionIndex] = std::get<CanonicalSessionProgress>(std::move(replacementSession));
        if (playerIndex && playerReplacement)
            players[*playerIndex] = *playerReplacement;

        return createCanonicalServerState(players, sessions);
    }
}

namespace TES3MP
{
    CanonicalCommandReducer::CanonicalCommandReducer(
        CanonicalServerState initialState, Observability& observability, ContentManifest contentManifest)
        : mState(std::make_shared<CanonicalServerState>(std::move(initialState)))
        , mLatestPublication(std::shared_ptr<const CanonicalStatePublication>(
              new CanonicalStatePublication(mStateVersion, mCheckpointTick, mState, {})))
        , mObservability(observability)
        , mContentManifest(std::move(contentManifest))
    {
    }

    CanonicalCommandReducer::CanonicalCommandReducer(CanonicalServerState restoredState,
        CanonicalStateVersion restoredStateVersion, CanonicalRevision restoredCanonicalRevision,
        ServerTick restoredCheckpointTick, Observability& observability, ContentManifest contentManifest)
        : mState(std::make_shared<CanonicalServerState>(std::move(restoredState)))
        , mStateVersion(restoredStateVersion)
        , mCanonicalRevision(restoredCanonicalRevision)
        , mCheckpointTick(restoredCheckpointTick)
        , mLatestPublication(std::shared_ptr<const CanonicalStatePublication>(
              new CanonicalStatePublication(restoredStateVersion, restoredCheckpointTick, mState, {})))
        , mObservability(observability)
        , mContentManifest(std::move(contentManifest))
    {
    }

    bool CanonicalCommandReducer::configureDurability(CanonicalDurabilityPort& durability, CanonicalWorldState* world,
        NativeInventoryAuthority* nativeInventory) noexcept
    {
        if (mDurability != nullptr || (nativeInventory && nativeInventory->inventoryImage().empty()))
            return false;
        mDurability = &durability;
        mNativeInventory = nativeInventory;
        mDurableWorld = world;
        return true;
    }

    std::shared_ptr<const CanonicalStatePublication> CanonicalCommandReducer::latestPublication() const noexcept
    {
        return std::atomic_load_explicit(&mLatestPublication, std::memory_order_acquire);
    }

    std::optional<CanonicalCommandReducer::PreparedJoin> CanonicalCommandReducer::prepareJoin(
        CanonicalPlayerEntityState player, CanonicalSessionProgress session, ServerTick tick)
    {
        if (!mStateVersion.next() || !mCanonicalRevision.next())
            return std::nullopt;
        std::vector<CanonicalPlayerEntityState> players(mState->players().begin(), mState->players().end());
        std::vector<CanonicalSessionProgress> sessions(
            mState->activeSessions().begin(), mState->activeSessions().end());
        const auto existing
            = std::ranges::lower_bound(players, player.playerId(), {}, &CanonicalPlayerEntityState::playerId);
        if (existing == players.end() || existing->playerId() != player.playerId())
            players.insert(existing, player);
        else if (*existing != player)
        {
            const auto nextRevision = existing->entityRevision().next();
            const auto nextAuthority = existing->authorityEpoch().next();
            if (!nextRevision || !nextAuthority || player.entityId() != existing->entityId()
                || player.appearanceId() != existing->appearanceId() || player.entityRevision() != *nextRevision
                || player.authorityEpoch() != *nextAuthority
                || std::ranges::any_of(sessions, [&](const auto& value) { return value.playerId() == player.playerId(); }))
                return std::nullopt;
            *existing = player;
        }
        sessions.push_back(session);
        auto candidate = createCanonicalServerState(players, sessions);
        auto* state = std::get_if<CanonicalServerState>(&candidate);
        if (!state)
            return std::nullopt;
        PreparedJoin prepared;
        prepared.mBaseVersion = mStateVersion;
        prepared.mStateVersion = *mStateVersion.next();
        prepared.mBaseCanonicalRevision = mCanonicalRevision;
        prepared.mCanonicalRevision = *mCanonicalRevision.next();
        prepared.mCheckpointTick = tick;
        prepared.mState = std::make_shared<CanonicalServerState>(std::move(*state));
        prepared.mPublication = std::shared_ptr<CanonicalStatePublication>(
            new CanonicalStatePublication(mStateVersion, tick, mState, {}));
        prepared.mPublication->mJoinedSessions.push_back({ prepared.mStateVersion, tick, session, player });
        return prepared;
    }

    bool CanonicalCommandReducer::commit(PreparedJoin&& prepared)
    {
        if ((mNativeInventory && mNativeInventory->inventoryImage().empty()) || prepared.mBaseVersion != mStateVersion
            || prepared.mBaseCanonicalRevision != mCanonicalRevision || !prepared.mState || !prepared.mPublication)
            return false;
        prepared.mPublication->mStateVersion = prepared.mStateVersion;
        prepared.mPublication->mCheckpointTick = prepared.mCheckpointTick;
        prepared.mPublication->mState = prepared.mState;
        prepared.mPublication->mChecksum
            = canonicalStateChecksumV2(prepared.mStateVersion, prepared.mCheckpointTick, *prepared.mState);
        if (mDurability
            && mDurability->commit(prepared.mPublication, prepared.mCanonicalRevision, {}, mDurableWorld,
                   mNativeInventory ? mNativeInventory->inventoryImage() : std::span<const std::byte>{})
                != CanonicalDurabilityResult::Committed)
            return false;
        mState = std::move(prepared.mState);
        mStateVersion = prepared.mStateVersion;
        mCanonicalRevision = prepared.mCanonicalRevision;
        mCheckpointTick = prepared.mCheckpointTick;
        std::shared_ptr<const CanonicalStatePublication> committed = std::move(prepared.mPublication);
        std::atomic_store_explicit(&mLatestPublication, committed, std::memory_order_release);
        return true;
    }

    std::optional<CanonicalCommandReducer::PreparedLifecycle> CanonicalCommandReducer::prepareLifecycleState(
        std::vector<CanonicalPlayerEntityState> players, std::vector<CanonicalSessionProgress> sessions,
        CanonicalSessionLifecycleKind kind, SessionId session, PlayerId player, SessionGeneration generation,
        ServerTick tick)
    {
        auto candidate = createCanonicalServerState(players, sessions);
        auto* state = std::get_if<CanonicalServerState>(&candidate);
        if (!state || !mStateVersion.next() || !mCanonicalRevision.next())
            return std::nullopt;
        PreparedLifecycle prepared;
        prepared.mBaseVersion = mStateVersion;
        prepared.mStateVersion = *mStateVersion.next();
        prepared.mBaseCanonicalRevision = mCanonicalRevision;
        prepared.mCanonicalRevision = *mCanonicalRevision.next();
        prepared.mCheckpointTick = tick;
        prepared.mState = std::make_shared<CanonicalServerState>(std::move(*state));
        prepared.mPublication = std::shared_ptr<CanonicalStatePublication>(
            new CanonicalStatePublication(mStateVersion, tick, mState, {}));
        prepared.mPublication->mSessionLifecycle.push_back(
            { prepared.mStateVersion, tick, kind, session, player, generation });
        return prepared;
    }

    std::optional<CanonicalCommandReducer::PreparedLifecycle> CanonicalCommandReducer::prepareDisconnect(
        SessionId sessionId, ServerTick tick)
    {
        std::vector<CanonicalPlayerEntityState> players(mState->players().begin(), mState->players().end());
        std::vector<CanonicalSessionProgress> sessions(
            mState->activeSessions().begin(), mState->activeSessions().end());
        const auto found = std::find_if(sessions.begin(), sessions.end(),
            [sessionId](const auto& value) { return value.sessionId() == sessionId; });
        if (found == sessions.end())
            return std::nullopt;
        const auto player = found->playerId();
        const auto generation = found->sessionGeneration();
        sessions.erase(found);
        return prepareLifecycleState(std::move(players), std::move(sessions),
            CanonicalSessionLifecycleKind::Disconnected, sessionId, player, generation, tick);
    }

    std::optional<CanonicalCommandReducer::PreparedLifecycle> CanonicalCommandReducer::prepareDisconnectBatch(
        std::span<const SessionId> sessionIds, ServerTick tick)
    {
        if (sessionIds.empty() || !mStateVersion.next() || !mCanonicalRevision.next())
            return std::nullopt;
        std::vector<CanonicalPlayerEntityState> players(mState->players().begin(), mState->players().end());
        std::vector<CanonicalSessionProgress> sessions(
            mState->activeSessions().begin(), mState->activeSessions().end());
        std::vector<CanonicalSessionProgress> removed;
        removed.reserve(sessionIds.size());
        for (const auto sessionId : sessionIds)
        {
            const auto found = std::find_if(sessions.begin(), sessions.end(),
                [sessionId](const auto& value) { return value.sessionId() == sessionId; });
            if (found == sessions.end())
                return std::nullopt;
            removed.push_back(*found);
            sessions.erase(found);
        }
        auto candidate = createCanonicalServerState(players, sessions);
        auto* state = std::get_if<CanonicalServerState>(&candidate);
        if (!state)
            return std::nullopt;
        PreparedLifecycle prepared;
        prepared.mBaseVersion = mStateVersion;
        prepared.mStateVersion = *mStateVersion.next();
        prepared.mBaseCanonicalRevision = mCanonicalRevision;
        prepared.mCanonicalRevision = *mCanonicalRevision.next();
        prepared.mCheckpointTick = tick;
        prepared.mState = std::make_shared<CanonicalServerState>(std::move(*state));
        prepared.mPublication = std::shared_ptr<CanonicalStatePublication>(
            new CanonicalStatePublication(mStateVersion, tick, mState, {}));
        for (const auto& session : removed)
            prepared.mPublication->mSessionLifecycle.push_back(
                { prepared.mStateVersion, tick, CanonicalSessionLifecycleKind::Disconnected, session.sessionId(),
                    session.playerId(), session.sessionGeneration() });
        return prepared;
    }

    std::optional<CanonicalCommandReducer::PreparedLifecycle> CanonicalCommandReducer::prepareResume(
        CanonicalSessionProgress session, ServerTick tick)
    {
        std::vector<CanonicalPlayerEntityState> players(mState->players().begin(), mState->players().end());
        if (!mState->findPlayer(session.playerId()) || mState->findActiveSession(session.sessionId()))
            return std::nullopt;
        std::vector<CanonicalSessionProgress> sessions(
            mState->activeSessions().begin(), mState->activeSessions().end());
        sessions.push_back(session);
        std::sort(sessions.begin(), sessions.end(),
            [](const auto& a, const auto& b) { return a.sessionId() < b.sessionId(); });
        return prepareLifecycleState(std::move(players), std::move(sessions), CanonicalSessionLifecycleKind::Resumed,
            session.sessionId(), session.playerId(), session.sessionGeneration(), tick);
    }

    std::optional<CanonicalCommandReducer::PreparedLifecycle> CanonicalCommandReducer::preparePlayerSafePoint(
        PlayerId playerId, Transform transform, ServerTick tick)
    {
        if (!mContentManifest.contains(transform.cell()) || !mStateVersion.next() || !mCanonicalRevision.next())
            return std::nullopt;
        std::vector<CanonicalPlayerEntityState> players(mState->players().begin(), mState->players().end());
        const auto found = std::find_if(
            players.begin(), players.end(), [playerId](const auto& value) { return value.playerId() == playerId; });
        if (found == players.end()
            || !std::ranges::any_of(
                mState->activeSessions(), [playerId](const auto& session) { return session.playerId() == playerId; }))
            return std::nullopt;
        auto advanced
            = advanceCanonicalSpatialState(*found, tick, transform, LinearVelocity3(0, 0, 0), LocomotionMode::Walk);
        auto* replacement = std::get_if<CanonicalPlayerEntityState>(&advanced);
        if (!replacement)
            return std::nullopt;
        *found = *replacement;
        std::vector<CanonicalSessionProgress> sessions(
            mState->activeSessions().begin(), mState->activeSessions().end());
        auto candidate = createCanonicalServerState(players, sessions);
        auto* state = std::get_if<CanonicalServerState>(&candidate);
        if (!state)
            return std::nullopt;
        PreparedLifecycle prepared;
        prepared.mBaseVersion = mStateVersion;
        prepared.mStateVersion = *mStateVersion.next();
        prepared.mBaseCanonicalRevision = mCanonicalRevision;
        prepared.mCanonicalRevision = *mCanonicalRevision.next();
        prepared.mCheckpointTick = tick;
        prepared.mState = std::make_shared<CanonicalServerState>(std::move(*state));
        prepared.mPublication = std::shared_ptr<CanonicalStatePublication>(
            new CanonicalStatePublication(mStateVersion, tick, mState, {}));
        prepared.mPublication->mSpatialTicks.push_back({ prepared.mStateVersion, tick, *replacement });
        return prepared;
    }

    std::optional<CanonicalCommandReducer::PreparedLifecycle> CanonicalCommandReducer::prepareCharacterCompletion(
        PlayerId player, Transform transform, const CharacterProfile& profile, ServerTick tick,
        std::span<const ItemPrototypeId> acquiredQuestItems)
    {
        if (profile.lifecycle() != CharacterLifecycle::EstablishedCharacter || tick < mCheckpointTick)
            return {};
        auto prepared = preparePlayerSafePoint(player, transform, tick);
        if (prepared && mNativeInventory)
        {
            prepared->mNativeInventory = mNativeInventory->prepareCharacterCompletion(
                prepared->candidateState(), player, profile, tick, acquiredQuestItems);
            if (!prepared->mNativeInventory)
                return {};
        }
        return prepared;
    }

    std::optional<CanonicalCommandReducer::PreparedLifecycle> CanonicalCommandReducer::prepareExpiration(
        PlayerId playerId, SessionId sessionId, SessionGeneration generation, ServerTick tick)
    {
        std::vector<CanonicalPlayerEntityState> players(mState->players().begin(), mState->players().end());
        const auto found = std::find_if(
            players.begin(), players.end(), [playerId](const auto& value) { return value.playerId() == playerId; });
        if (found == players.end())
            return std::nullopt;
        players.erase(found);
        std::vector<CanonicalSessionProgress> sessions(
            mState->activeSessions().begin(), mState->activeSessions().end());
        if (std::any_of(sessions.begin(), sessions.end(),
                [playerId](const auto& value) { return value.playerId() == playerId; }))
            return std::nullopt;
        return prepareLifecycleState(std::move(players), std::move(sessions), CanonicalSessionLifecycleKind::Expired,
            sessionId, playerId, generation, tick);
    }

    bool CanonicalCommandReducer::commit(PreparedLifecycle&& prepared)
    {
        if ((mNativeInventory && mNativeInventory->inventoryImage().empty()) || prepared.mBaseVersion != mStateVersion
            || prepared.mBaseCanonicalRevision != mCanonicalRevision || !prepared.mState || !prepared.mPublication)
            return false;
        prepared.mPublication->mStateVersion = prepared.mStateVersion;
        prepared.mPublication->mCheckpointTick = prepared.mCheckpointTick;
        prepared.mPublication->mState = prepared.mState;
        prepared.mPublication->mChecksum
            = canonicalStateChecksumV2(prepared.mStateVersion, prepared.mCheckpointTick, *prepared.mState);
        const auto persist = [&](std::span<const std::byte> nativeImage) noexcept {
            if (mNativeInventory && nativeImage.empty())
                return CanonicalDurabilityResult::Rejected;
            return mDurability ? mDurability->commit(prepared.mPublication, prepared.mCanonicalRevision,
                       prepared.mDurableCommands, mDurableWorld, nativeImage)
                               : CanonicalDurabilityResult::Committed;
        };
        CanonicalDurabilityResult durable;
        try
        {
            durable = prepared.mNativeInventory ? prepared.mNativeInventory->commit(persist)
                : persist(mNativeInventory ? mNativeInventory->inventoryImage() : std::span<const std::byte>{});
        }
        catch (...)
        {
            return false;
        }
        if (durable != CanonicalDurabilityResult::Committed)
            return false;
        mState = std::move(prepared.mState);
        mStateVersion = prepared.mStateVersion;
        mCanonicalRevision = prepared.mCanonicalRevision;
        mCheckpointTick = prepared.mCheckpointTick;
        std::shared_ptr<const CanonicalStatePublication> committed = std::move(prepared.mPublication);
        std::atomic_store_explicit(&mLatestPublication, committed, std::memory_order_release);
        return true;
    }

    void CanonicalCommandReducer::publish(std::shared_ptr<CanonicalStatePublication> publication) noexcept
    {
        if (publication->mChanges.empty() && publication->mJoinedSessions.empty() && publication->mSpatialTicks.empty()
            && publication->mSessionLifecycle.empty() && publication->mWeatherChanges.empty())
            return;
        publication->mStateVersion = mStateVersion;
        publication->mCheckpointTick = mCheckpointTick;
        publication->mState = mState;
        publication->mChecksum = canonicalStateChecksumV2(mStateVersion, mCheckpointTick, *mState);
        std::shared_ptr<const CanonicalStatePublication> committed = std::move(publication);
        std::atomic_store_explicit(&mLatestPublication, committed, std::memory_order_release);
    }

    void CanonicalCommandReducer::observe(CommandDisposition disposition, ServerTick tick) noexcept
    {
        const auto outcome = observationOutcome(disposition);
        const std::array dimensions{
            MetricDimension{ MetricDimensionKey::CommandReductionOutcome, metricValue(outcome) },
        };
        if (const auto metric
            = MetricObservation::create(MetricKey::CommandReductionOutcomes, CounterAddition{ 1 }, dimensions))
            (void)mObservability.metrics().tryRecord(*metric);

        const EventSeverity severity = disposition == CommandDisposition::Applied ? EventSeverity::Info
            : disposition == CommandDisposition::AlreadyFinalized || disposition == CommandDisposition::SequenceGap
            ? EventSeverity::Debug
            : EventSeverity::Warning;
        if (const auto event = StructuredEvent::create(severity, tick, CommandReductionEvent{ outcome, 1 }))
            (void)mObservability.events().tryRecord(*event);
    }

    void CanonicalCommandReducer::observe(
        CommandBatchReductionError error, ServerTick tick, std::uint64_t processedCommands) noexcept
    {
        const auto outcome = observationOutcome(error);
        const std::array dimensions{
            MetricDimension{ MetricDimensionKey::CommandReductionOutcome, metricValue(outcome) },
        };
        if (const auto metric
            = MetricObservation::create(MetricKey::CommandReductionOutcomes, CounterAddition{ 1 }, dimensions))
            (void)mObservability.metrics().tryRecord(*metric);
        if (const auto event
            = StructuredEvent::create(EventSeverity::Error, tick, CommandReductionEvent{ outcome, processedCommands }))
            (void)mObservability.events().tryRecord(*event);
    }

    CanonicalCommandReducer::PreparedBatch CanonicalCommandReducer::prepare(
        const ServerTickCommandBatch& batch, const CanonicalWorldState* world)
    {
        PreparedBatch prepared;
        prepared.mBaseVersion = mStateVersion;
        prepared.mStateVersion = mStateVersion;
        prepared.mBaseCanonicalRevision = mCanonicalRevision;
        prepared.mCanonicalRevision = mCanonicalRevision;
        prepared.mCheckpointTick = mCheckpointTick;
        prepared.mState = mState;
        auto& result = prepared.mResult;
        const auto commands = batch.commands();
        if (mNativeInventory && mNativeInventory->inventoryImage().empty())
        {
            result.mError = CommandBatchReductionError::CandidateStateInvalid;
            return prepared;
        }
        const ServerTick tick = batch.scheduledTick().value();
        auto publication = std::shared_ptr<CanonicalStatePublication>(
            new CanonicalStatePublication(prepared.mStateVersion, tick, prepared.mState, {}));
        prepared.mPublication = publication;
        if (commands.size() > MaximumServerCommandsPerTick)
        {
            result.mError = CommandBatchReductionError::CommandLimitExceeded;
            return prepared;
        }
        for (std::size_t index = 0; index < commands.size(); ++index)
        {
            if (commands[index].stamp().eligibleServerTick() != tick)
            {
                result.mError = CommandBatchReductionError::EligibleTickMismatch;
                return prepared;
            }
            if (index != 0 && commands[index - 1].stamp().ingressOrdinal() >= commands[index].stamp().ingressOrdinal())
            {
                result.mError = CommandBatchReductionError::IngressOrdinalNotStrictlyIncreasing;
                return prepared;
            }
        }
        if (!canReserveCanonicalStateVersions(prepared.mStateVersion, commands.size()))
        {
            result.mError = CommandBatchReductionError::StateVersionCapacityExceeded;
            return prepared;
        }

        result.mDispositions.reserve(commands.size());
        publication->mChanges.reserve(commands.size());

        for (const StampedServerCommand& command : commands)
        {
            const ServerCommandProposal& proposal = command.proposal();
            CommandDisposition disposition = CommandDisposition::UnknownSession;
            bool acknowledgementAdvanced = false;
            bool playerStateChanged = false;

            const CanonicalSessionProgress* session = prepared.mState->findActiveSession(proposal.sessionId());
            if (session != nullptr)
            {
                if (session->sessionGeneration() != proposal.sessionGeneration())
                    disposition = CommandDisposition::SessionGenerationMismatch;
                else if (!finalizableSequence(*session, proposal.commandSequence()))
                    disposition = nonFinalSequenceDisposition(*session, proposal.commandSequence());
                else
                {
                    const std::size_t sessionIndex
                        = static_cast<std::size_t>(session - prepared.mState->activeSessions().data());
                    std::optional<std::size_t> playerIndex;
                    std::optional<CanonicalPlayerEntityState> playerReplacement;

                    if (session->containsFinalizedCommandId(proposal.commandId()))
                        disposition = CommandDisposition::DuplicateCommandId;
                    else
                    {
                        const EntityPrecondition precondition = proposal.entityPrecondition();
                        if (precondition.entityId() != session->entityId())
                            disposition = CommandDisposition::EntityBindingMismatch;
                        else
                        {
                            const CanonicalPlayerEntityState* player
                                = prepared.mState->findPlayer(session->playerId());
                            playerIndex = static_cast<std::size_t>(player - prepared.mState->players().data());
                            if (precondition.expectedAuthorityEpoch() != player->authorityEpoch())
                                disposition = CommandDisposition::AuthorityEpochMismatch;
                            else if (const auto* locomotion
                                = std::get_if<PlayerLocomotionCommandProposal>(&proposal.payload()))
                            {
                                const auto& intent = locomotion->intent();
                                if (!intent.controls().valid()
                                    || (mNativeInventory && !mNativeInventory->allowsPlayerMovement(player->playerId())))
                                    disposition = CommandDisposition::MotionOutOfRange;
                                else
                                {
                                    prepared.mPlayerMovementCommands.push_back(proposal);
                                    disposition = CommandDisposition::Applied;
                                }
                            }
                            else if (const auto* interaction
                                = std::get_if<InteractiveObjectCommandProposal>(&proposal.payload()))
                            {
                                if (mNativeInventory && mNativeInventory->ownsNativeDoor(interaction->objectId()))
                                {
                                    if (prepared.mNativeInventory)
                                        disposition = CommandDisposition::ObjectInteractionRejected;
                                    else
                                    {
                                        prepared.mNativeInventory
                                            = mNativeInventory->prepareDoorActivation(*prepared.mState, proposal);
                                        disposition = prepared.mNativeInventory
                                            ? CommandDisposition::Applied
                                            : CommandDisposition::ObjectInteractionRejected;
                                        if (prepared.mNativeInventory)
                                        {
                                            if (const auto destination = prepared.mNativeInventory->playerDestination())
                                            {
                                                const auto epoch = player->authorityEpoch().next();
                                                auto relocated = advanceCanonicalSpatialState(*player, tick,
                                                    *destination, LinearVelocity3(0, 0, 0), LocomotionMode::Walk);
                                                const auto* value = std::get_if<CanonicalPlayerEntityState>(&relocated);
                                                if (!epoch || !value || !mContentManifest.contains(destination->cell()))
                                                {
                                                    prepared.mNativeInventory.reset();
                                                    disposition = CommandDisposition::ObjectInteractionRejected;
                                                }
                                                else
                                                {
                                                    playerReplacement.emplace(value->playerId(), value->entityId(),
                                                        value->appearanceId(), value->transform(),
                                                        value->linearVelocity(), value->entityRevision(), *epoch, tick,
                                                        value->locomotionMode());
                                                    playerStateChanged = true;
                                                }
                                            }
                                        }
                                    }
                                }
                                else if (mNativeInventory
                                    && mNativeInventory->appendScriptedActivation(
                                        *prepared.mState, proposal, prepared.mNativeInventory, world))
                                    disposition = CommandDisposition::Applied;
                                else
                                    disposition = CommandDisposition::ObjectInteractionRejected;
                            }
                            else if (std::holds_alternative<InventoryCommandProposal>(proposal.payload()))
                            {
                                if (!mNativeInventory || prepared.mNativeInventory)
                                    disposition = CommandDisposition::InventoryTransactionRejected;
                                else
                                {
                                    prepared.mNativeInventory
                                        = mNativeInventory->prepareInventory(*prepared.mState, proposal);
                                    disposition = prepared.mNativeInventory
                                        ? CommandDisposition::Applied
                                        : CommandDisposition::InventoryTransactionRejected;
                                }
                            }
                            else if (std::holds_alternative<MagicUseCommandProposal>(proposal.payload()))
                            {
                                if (!mNativeInventory)
                                    disposition = CommandDisposition::CombatRejected;
                                else if (prepared.mNativeInventory)
                                    disposition = mNativeInventory->appendMagicUse(
                                                      *prepared.mState, proposal, tick, *prepared.mNativeInventory)
                                        ? CommandDisposition::Applied
                                        : CommandDisposition::CombatRejected;
                                else
                                {
                                    prepared.mNativeInventory
                                        = mNativeInventory->prepareMagicUse(*prepared.mState, proposal, tick);
                                    disposition = prepared.mNativeInventory ? CommandDisposition::Applied
                                                                            : CommandDisposition::CombatRejected;
                                }
                            }
                            else if (std::holds_alternative<DialogueIntentCommandProposal>(proposal.payload()))
                            {
                                disposition = mNativeInventory
                                        && mNativeInventory->appendDialogueIntent(
                                            *prepared.mState, proposal, prepared.mNativeInventory, world)
                                    ? CommandDisposition::Applied
                                    : CommandDisposition::DialogueChoiceRejected;
                            }
                            else if (std::holds_alternative<PartyCommandProposal>(proposal.payload()))
                            {
                                disposition = mNativeInventory
                                        && mNativeInventory->appendPartyCommand(
                                            *prepared.mState, proposal, prepared.mNativeInventory)
                                    ? CommandDisposition::Applied
                                    : CommandDisposition::DialogueChoiceRejected;
                            }
                            else if (std::holds_alternative<PlayerRespawnCommandProposal>(proposal.payload()))
                            {
                                if (mNativeInventory && !prepared.mNativeInventory)
                                {
                                    prepared.mNativeInventory
                                        = mNativeInventory->preparePlayerRespawn(*prepared.mState, proposal);
                                    disposition = prepared.mNativeInventory ? CommandDisposition::Applied
                                                                            : CommandDisposition::CombatRejected;
                                }
                                else
                                    disposition = CommandDisposition::CombatRejected;
                            }
                            else if (std::holds_alternative<WaitRestCommandProposal>(proposal.payload()))
                            {
                                disposition = world && mNativeInventory ? CommandDisposition::Applied
                                                                        : CommandDisposition::WaitRestRejected;
                            }
                            else if (std::holds_alternative<MeleeAttackCommandProposal>(proposal.payload()))
                            {
                                if (!mNativeInventory)
                                    disposition = CommandDisposition::CombatRejected;
                                else if (prepared.mNativeInventory)
                                    disposition = mNativeInventory->appendMeleeAttack(
                                                      *prepared.mState, proposal, tick, *prepared.mNativeInventory)
                                        ? CommandDisposition::Applied
                                        : CommandDisposition::CombatRejected;
                                else
                                {
                                    prepared.mNativeInventory
                                        = mNativeInventory->prepareMeleeAttack(*prepared.mState, proposal, tick);
                                    disposition = prepared.mNativeInventory ? CommandDisposition::Applied
                                                                            : CommandDisposition::CombatRejected;
                                }
                            }
                        }
                    }

                    auto candidate = replacementState(*prepared.mState, sessionIndex,
                        FinalizedCommandRecord(proposal.commandSequence(), proposal.commandId(), disposition),
                        playerIndex, playerReplacement);
                    if (std::holds_alternative<CanonicalServerState>(candidate))
                    {
                        const CanonicalStateVersion nextVersion = *prepared.mStateVersion.next();
                        CanonicalServerState& candidateState = std::get<CanonicalServerState>(candidate);
                        const CanonicalSessionProgress sessionReplacement
                            = candidateState.activeSessions()[sessionIndex];
                        std::optional<CanonicalPlayerEntityState> committedPlayerReplacement;
                        if (playerReplacement)
                            committedPlayerReplacement = candidateState.players()[*playerIndex];

                        CanonicalStateChangeRecord change(nextVersion, command.stamp(), proposal.sessionId(),
                            proposal.sessionGeneration(), proposal.commandSequence(), proposal.commandId(),
                            disposition, sessionReplacement, committedPlayerReplacement);
                        auto nextState = std::make_shared<CanonicalServerState>(std::move(candidateState));
                        publication->mChanges.push_back(std::move(change));
                        prepared.mState = std::move(nextState);
                        prepared.mStateVersion = nextVersion;
                        if (prepared.mCanonicalRevision == prepared.mBaseCanonicalRevision)
                        {
                            const auto nextRevision = prepared.mCanonicalRevision.next();
                            if (!nextRevision)
                            {
                                result.mError = CommandBatchReductionError::StateVersionCapacityExceeded;
                                prepared.mPublication = std::move(publication);
                                return prepared;
                            }
                            prepared.mCanonicalRevision = *nextRevision;
                        }
                        prepared.mCheckpointTick = tick;
                        acknowledgementAdvanced = true;
                    }
                    else
                    {
                        result.mError = CommandBatchReductionError::CandidateStateInvalid;
                        prepared.mPublication = std::move(publication);
                        return prepared;
                    }
                }
            }

            result.mDispositions.emplace_back(command.stamp(), proposal.sessionId(), proposal.sessionGeneration(),
                proposal.commandSequence(), proposal.commandId(), disposition, acknowledgementAdvanced,
                playerStateChanged);
        }

        prepared.mDurableCommands.reserve(result.mDispositions.size());
        for (std::size_t index = 0; index < result.mDispositions.size(); ++index)
        {
            const auto& record = result.mDispositions[index];
            DurableCommandOrder order;
            order.source = DurableCommandSource::Client;
            order.fields = { record.stamp().eligibleServerTick().value(), record.stamp().ingressOrdinal().value(),
                record.sessionId().value(), record.sessionGeneration().value(), record.commandSequence().value(),
                record.commandId().value(), 0, 0, 0 };
            if (const auto* waitRest = std::get_if<WaitRestCommandProposal>(&commands[index].proposal().payload()))
            {
                order.fields[6] = waitRest->request().hours();
                order.fields[7] = static_cast<std::uint8_t>(waitRest->request().mode());
            }
            if (const auto* interaction
                = std::get_if<InteractiveObjectCommandProposal>(&commands[index].proposal().payload()))
            {
                order.fields[6] = interaction->objectId().value();
                order.fields[7] = static_cast<std::uint8_t>(interaction->kind());
                order.fields[8] = interaction->requestedTool() ? interaction->requestedTool()->value() : 0;
            }
            if (const auto* respawn = std::get_if<PlayerRespawnCommandProposal>(&commands[index].proposal().payload()))
                order.fields[6] = respawn->request.life;
            order.disposition = static_cast<std::uint8_t>(record.disposition());
            prepared.mDurableCommands.push_back(order);
        }
        prepared.mPublication = std::move(publication);
        return prepared;
    }

    bool CanonicalCommandReducer::stageNativeTick(PreparedBatch& prepared, ServerTick tick, float seconds,
        std::optional<WaitRestRequest> waitRest, std::span<const ServerCommandProposal> playerControls) noexcept
    try
    {
        if (!prepared.result() || prepared.mBaseVersion != mStateVersion)
            return false;
        if (!mNativeInventory)
            return true;
        const bool hadCommand = static_cast<bool>(prepared.mNativeInventory);
        if (playerControls.size() > MaximumCanonicalPlayerEntities
            || (!playerControls.empty() && !prepared.mPlayerMovementCommands.empty()))
            return false;
        auto step = mNativeInventory->prepareNativeTick(*prepared.mState, tick, seconds,
            std::move(prepared.mNativeInventory), prepared.mWorld ? &*prepared.mWorld : mDurableWorld, waitRest,
            playerControls.empty() ? std::span<const ServerCommandProposal>(prepared.mPlayerMovementCommands)
                                   : playerControls);
        if (!step)
            return false;
        const auto motions = step->playerMotions();
        if (!motions.empty())
        {
            auto players = std::vector(prepared.mState->players().begin(), prepared.mState->players().end());
            if (motions.size() > players.size())
                return false;
            std::vector<PlayerId> seen;
            for (const auto& motion : motions)
            {
                if (std::ranges::find(seen, motion.player) != seen.end())
                    return false;
                seen.push_back(motion.player);
                auto found = std::ranges::find(players, motion.player, &CanonicalPlayerEntityState::playerId);
                if (found == players.end() || !mContentManifest.contains(motion.root.cell()))
                    return false;
                const bool sameCellOrExterior = found->transform().cell() == motion.root.cell()
                    || sameExteriorWorldspace(found->transform().cell(), motion.root.cell());
                const auto epoch
                    = sameCellOrExterior ? std::optional(found->authorityEpoch()) : found->authorityEpoch().next();
                const auto version = prepared.mStateVersion.next();
                const auto advanced
                    = advanceCanonicalSpatialState(*found, tick, motion.root, motion.velocity, motion.mode);
                const auto* value = std::get_if<CanonicalPlayerEntityState>(&advanced);
                if (!epoch || !version || !value)
                    return false;
                *found = CanonicalPlayerEntityState(value->playerId(), value->entityId(), value->appearanceId(),
                    value->transform(), value->linearVelocity(), value->entityRevision(), *epoch, tick,
                    value->locomotionMode());
                prepared.mStateVersion = *version;
                prepared.mPublication->mSpatialTicks.push_back({ *version, tick, *found });
            }
            auto state = createCanonicalServerState(players, prepared.mState->activeSessions());
            if (!std::holds_alternative<CanonicalServerState>(state))
                return false;
            prepared.mState = std::make_shared<CanonicalServerState>(std::get<CanonicalServerState>(std::move(state)));
        }
        const auto destinations = step->playerRelocations();
        if (!destinations.empty())
        {
            std::vector<CanonicalPlayerEntityState> players(
                prepared.mState->players().begin(), prepared.mState->players().end());
            if (destinations.size() > players.size())
                return false;
            std::vector<CanonicalSpatialTickRecord> relocations;
            auto version = prepared.mStateVersion;
            for (const auto& [id, destination] : destinations)
            {
                if (std::ranges::any_of(relocations,
                        [id](const auto& previous) { return previous.player.playerId() == id; }))
                    return false;
                const auto found = std::ranges::find(players, id, &CanonicalPlayerEntityState::playerId);
                if (found == players.end() || !mContentManifest.contains(destination.cell()))
                    return false;
                const auto epoch = found->authorityEpoch().next();
                const auto nextVersion = version.next();
                const auto advanced = advanceCanonicalSpatialState(
                    *found, tick, destination, LinearVelocity3(0, 0, 0), LocomotionMode::Walk);
                const auto* value = std::get_if<CanonicalPlayerEntityState>(&advanced);
                if (!epoch || !nextVersion || !value)
                    return false;
                *found = CanonicalPlayerEntityState(value->playerId(), value->entityId(), value->appearanceId(),
                    value->transform(), value->linearVelocity(), value->entityRevision(), *epoch, tick,
                    value->locomotionMode());
                version = *nextVersion;
                relocations.push_back({ version, tick, *found });
            }
            auto candidate = createCanonicalServerState(players, prepared.mState->activeSessions());
            const auto* state = std::get_if<CanonicalServerState>(&candidate);
            if (!state)
                return false;
            prepared.mState = std::make_shared<CanonicalServerState>(*state);
            prepared.mStateVersion = version;
            prepared.mPublication->mSpatialTicks.insert(
                prepared.mPublication->mSpatialTicks.end(), relocations.begin(), relocations.end());
        }
        if (hadCommand)
        {
            prepared.mNativeInventory = std::move(step);
            return true;
        }
        const auto version
            = destinations.empty() ? prepared.mStateVersion.next() : std::optional(prepared.mStateVersion);
        const auto revision = prepared.mCanonicalRevision.next();
        if (!version || !revision)
            return false;
        prepared.mNativeInventory = std::move(step);
        prepared.mStateVersion = *version;
        prepared.mCanonicalRevision = *revision;
        prepared.mCheckpointTick = tick;
        return true;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "native tick rejected: %.256s\n", error.what());
        return false;
    }
    catch (...)
    {
        return false;
    }

    bool CanonicalCommandReducer::stageWorldCandidate(
        PreparedBatch& prepared, const CanonicalWorldState& baseWorld, CanonicalWorldState world) noexcept
    try
    {
        if ((mNativeInventory && mNativeInventory->inventoryImage().empty()) || prepared.mBaseVersion != mStateVersion
            || prepared.mBaseCanonicalRevision != mCanonicalRevision)
            return false;
        const CanonicalWorldState* priorWorld = prepared.mWorld ? &*prepared.mWorld : &baseWorld;
        std::size_t weatherChanges = 0;
        if (priorWorld->weather() && world.weather())
        {
            if (priorWorld->weather()->regions.size() != world.weather()->regions.size())
                return false;
            for (std::size_t index = 0; index < world.weather()->regions.size(); ++index)
                if (priorWorld->weather()->regions[index].revision != world.weather()->regions[index].revision)
                    ++weatherChanges;
        }
        else if (priorWorld->weather().has_value() != world.weather().has_value())
            return false;
        if (!canReserveCanonicalStateVersions(prepared.mStateVersion, weatherChanges))
            return false;
        if (!prepared.mBaseWorld)
            prepared.mBaseWorld = baseWorld;
        else if (*prepared.mBaseWorld != baseWorld)
            return false;
        if (world.weather())
        {
            for (std::size_t index = 0; index < world.weather()->regions.size(); ++index)
            {
                if (priorWorld->weather()->regions[index].revision == world.weather()->regions[index].revision)
                    continue;
                const auto nextVersion = prepared.mStateVersion.next();
                if (!nextVersion)
                    return false;
                prepared.mStateVersion = *nextVersion;
                if (prepared.mCanonicalRevision == prepared.mBaseCanonicalRevision)
                {
                    const auto nextRevision = prepared.mCanonicalRevision.next();
                    if (!nextRevision)
                        return false;
                    prepared.mCanonicalRevision = *nextRevision;
                }
                prepared.mPublication->mWeatherChanges.push_back({ prepared.mStateVersion,
                    world.weather()->regions[index].lastChangeTick, world.weather()->regions[index] });
            }
        }
        if (world.time().lastAdvanceTick > prepared.mCheckpointTick)
            prepared.mCheckpointTick = world.time().lastAdvanceTick;
        if (world.time().lastChangeTick > prepared.mCheckpointTick)
            prepared.mCheckpointTick = world.time().lastChangeTick;
        if (world.weather() && world.weather()->lastAdvanceTick > prepared.mCheckpointTick)
            prepared.mCheckpointTick = world.weather()->lastAdvanceTick;
        prepared.mWorld = std::move(world);
        return true;
    }
    catch (...)
    {
        return false;
    }

    bool CanonicalCommandReducer::commit(PreparedBatch&& prepared, CanonicalWorldState* world)
    {
        if ((mNativeInventory && mNativeInventory->inventoryImage().empty()) || prepared.mBaseVersion != mStateVersion
            || prepared.mBaseCanonicalRevision != mCanonicalRevision || !prepared.mState || !prepared.mPublication
            || (prepared.mWorld && world == nullptr)
            || (prepared.mBaseWorld && (!world || *world != *prepared.mBaseWorld)))
            return false;
        prepared.mPublication->mStateVersion = prepared.mStateVersion;
        prepared.mPublication->mCheckpointTick = prepared.mCheckpointTick;
        prepared.mPublication->mState = prepared.mState;
        prepared.mPublication->mChecksum
            = canonicalStateChecksumV2(prepared.mStateVersion, prepared.mCheckpointTick, *prepared.mState);
        if (mDurability || prepared.mNativeInventory)
        {
            const NativeInventoryCommit persist = [&](std::span<const std::byte> image) noexcept {
                if (mNativeInventory && image.empty())
                    return CanonicalDurabilityResult::Rejected;
                return mDurability ? mDurability->commit(prepared.mPublication, prepared.mCanonicalRevision,
                           prepared.mDurableCommands, prepared.mWorld ? &*prepared.mWorld : mDurableWorld, image)
                                   : CanonicalDurabilityResult::Committed;
            };
            prepared.mResult.mDurabilityResult = prepared.mNativeInventory
                ? prepared.mNativeInventory->commit(persist)
                : persist(mNativeInventory ? mNativeInventory->inventoryImage() : std::span<const std::byte>{});
            if (prepared.mResult.mDurabilityResult != CanonicalDurabilityResult::Committed)
                return false;
        }
        mState = std::move(prepared.mState);
        if (prepared.mWorld)
            *world = std::move(*prepared.mWorld);
        mStateVersion = prepared.mStateVersion;
        mCanonicalRevision = prepared.mCanonicalRevision;
        mCheckpointTick = prepared.mCheckpointTick;
        for (const auto& record : prepared.mResult.mDispositions)
            observe(record.disposition(), mCheckpointTick);
        if (prepared.mResult.mError != CommandBatchReductionError::None)
            observe(prepared.mResult.mError, mCheckpointTick, prepared.mResult.mDispositions.size());
        publish(std::move(prepared.mPublication));
        return true;
    }

    CommandBatchReductionResult CanonicalCommandReducer::apply(const ServerTickCommandBatch& batch)
    {
        auto prepared = prepare(batch);
        if (commit(std::move(prepared)))
            return std::move(prepared.mResult);
        prepared.mResult.mError = CommandBatchReductionError::CandidateStateInvalid;
        return std::move(prepared.mResult);
    }
}
