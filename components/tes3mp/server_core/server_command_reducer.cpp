#include <tes3mp/movement_policy.hpp>
#include <tes3mp/server_command_reducer.hpp>
#include <tes3mp/character_profile.hpp>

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
            case CommandDisposition::UnknownDialogueChoice:
                return CommandReductionObservationOutcome::UnknownDialogueChoice;
            case CommandDisposition::DialogueChoiceIneligible:
                return CommandReductionObservationOutcome::DialogueChoiceIneligible;
            case CommandDisposition::DialogueChoiceRejected:
                return CommandReductionObservationOutcome::DialogueChoiceRejected;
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
            case CommandBatchReductionError::ScriptCommandLimitExceeded:
            case CommandBatchReductionError::ScriptEligibleTickMismatch:
            case CommandBatchReductionError::ScriptOrderNotStrictlyIncreasing:
            case CommandBatchReductionError::CandidateStateInvalid:
                return CommandReductionObservationOutcome::CandidateStateInvalid;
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
            case CommandReductionObservationOutcome::UnknownDialogueChoice:
                return MetricDimensionValue::CommandReductionUnknownDialogueChoice;
            case CommandReductionObservationOutcome::DialogueChoiceIneligible:
                return MetricDimensionValue::CommandReductionDialogueChoiceIneligible;
            case CommandReductionObservationOutcome::DialogueChoiceRejected:
                return MetricDimensionValue::CommandReductionDialogueChoiceRejected;
        }
        return MetricDimensionValue::CommandReductionCandidateStateInvalid;
    }

    CanonicalSinkObservationRole observationRole(CanonicalSinkRole role) noexcept
    {
        switch (role)
        {
            case CanonicalSinkRole::Archive:
                return CanonicalSinkObservationRole::Archive;
            case CanonicalSinkRole::Replay:
                return CanonicalSinkObservationRole::Replay;
            case CanonicalSinkRole::Script:
                return CanonicalSinkObservationRole::Script;
            case CanonicalSinkRole::Metrics:
                return CanonicalSinkObservationRole::Metrics;
        }
        return CanonicalSinkObservationRole::Archive;
    }

    CanonicalSinkObservationOutcome observationOutcome(CanonicalSinkDeliveryResult result) noexcept
    {
        switch (result)
        {
            case CanonicalSinkDeliveryResult::Accepted:
                return CanonicalSinkObservationOutcome::Accepted;
            case CanonicalSinkDeliveryResult::Backpressured:
                return CanonicalSinkObservationOutcome::Backpressured;
            case CanonicalSinkDeliveryResult::Failed:
            case CanonicalSinkDeliveryResult::NotConfigured:
                return CanonicalSinkObservationOutcome::Failed;
        }
        return CanonicalSinkObservationOutcome::Failed;
    }

    MetricDimensionValue metricValue(CanonicalSinkRole role) noexcept
    {
        return static_cast<MetricDimensionValue>(
            static_cast<std::uint8_t>(MetricDimensionValue::CanonicalSinkArchive) + static_cast<std::uint8_t>(role));
    }

    MetricDimensionValue metricValue(CanonicalSinkDeliveryResult result) noexcept
    {
        const auto outcome = observationOutcome(result);
        return static_cast<MetricDimensionValue>(static_cast<std::uint8_t>(MetricDimensionValue::CanonicalSinkAccepted)
            + static_cast<std::uint8_t>(outcome));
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
    namespace
    {
        ServerCollisionQuery& compatibilityCollision() noexcept
        {
            static UnobstructedServerCollisionQuery query;
            return query;
        }
    }
    CanonicalCommandReducer::CanonicalCommandReducer(CanonicalServerState initialState, Observability& observability)
        : CanonicalCommandReducer(std::move(initialState), observability, CanonicalSinkBundle{}, testContentManifest())
    {
    }

    CanonicalCommandReducer::CanonicalCommandReducer(
        CanonicalServerState initialState, Observability& observability, ContentManifest contentManifest)
        : CanonicalCommandReducer(
              std::move(initialState), observability, CanonicalSinkBundle{}, contentManifest, compatibilityCollision())
    {
    }

    CanonicalCommandReducer::CanonicalCommandReducer(CanonicalServerState initialState, Observability& observability,
        ContentManifest contentManifest, ServerCollisionQuery& collision)
        : CanonicalCommandReducer(
              std::move(initialState), observability, CanonicalSinkBundle{}, contentManifest, collision)
    {
    }

    CanonicalCommandReducer::CanonicalCommandReducer(
        CanonicalServerState initialState, Observability& observability, CanonicalSinkBundle sinks)
        : CanonicalCommandReducer(std::move(initialState), observability, sinks, testContentManifest())
    {
    }

    CanonicalCommandReducer::CanonicalCommandReducer(CanonicalServerState initialState, Observability& observability,
        CanonicalSinkBundle sinks, ContentManifest contentManifest)
        : CanonicalCommandReducer(
              std::move(initialState), observability, sinks, contentManifest, compatibilityCollision())
    {
    }

    CanonicalCommandReducer::CanonicalCommandReducer(CanonicalServerState initialState, Observability& observability,
        CanonicalSinkBundle sinks, ContentManifest contentManifest, ServerCollisionQuery& collision)
        : mState(std::make_shared<CanonicalServerState>(std::move(initialState)))
        , mLatestPublication(std::shared_ptr<const CanonicalStatePublication>(
              new CanonicalStatePublication(mStateVersion, mCheckpointTick, mState, {})))
        , mObservability(observability)
        , mSinks(sinks)
        , mContentManifest(contentManifest)
        , mCollision(&collision)
    {
    }

    CanonicalCommandReducer::CanonicalCommandReducer(CanonicalServerState restoredState,
        CanonicalStateVersion restoredStateVersion, CanonicalRevision restoredCanonicalRevision,
        ServerTick restoredCheckpointTick, Observability& observability, CanonicalSinkBundle sinks,
        ContentManifest contentManifest, ServerCollisionQuery& collision)
        : mState(std::make_shared<CanonicalServerState>(std::move(restoredState)))
        , mStateVersion(restoredStateVersion)
        , mCanonicalRevision(restoredCanonicalRevision)
        , mCheckpointTick(restoredCheckpointTick)
        , mLatestPublication(std::shared_ptr<const CanonicalStatePublication>(
              new CanonicalStatePublication(restoredStateVersion, restoredCheckpointTick, mState, {})))
        , mObservability(observability)
        , mSinks(sinks)
        , mContentManifest(std::move(contentManifest))
        , mCollision(&collision)
    {
    }

    bool CanonicalCommandReducer::configureDurability(CanonicalDurabilityPort& durability,
        CanonicalInventoryWorld* inventory, CanonicalCombatWorld* combat, CanonicalInteractiveObjectWorld* objects,
        CanonicalActorWorld* actors, CanonicalWorldState* world, CanonicalScriptState* scriptState,
        NativeInventoryAuthority* nativeInventory) noexcept
    {
        if (mDurability != nullptr || (nativeInventory && (inventory || nativeInventory->inventoryImage().empty())))
            return false;
        mDurability = &durability;
        mNativeInventory = nativeInventory;
        mDurableInventory = inventory;
        mDurableCombat = combat;
        mDurableObjects = objects;
        mDurableActors = actors;
        mDurableWorld = world;
        mDurableScriptState = scriptState;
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
        const auto existing = std::ranges::lower_bound(players, player.playerId(), {},
            &CanonicalPlayerEntityState::playerId);
        if (existing == players.end() || existing->playerId() != player.playerId())
            players.insert(existing, player);
        else if (*existing != player)
        {
            const auto nextRevision = existing->entityRevision().next();
            const auto nextAuthority = existing->authorityEpoch().next();
            if (!nextRevision || !nextAuthority || player.entityId() != existing->entityId()
                || player.appearanceId() != existing->appearanceId() || player.entityRevision() != *nextRevision
                || player.authorityEpoch() != *nextAuthority || std::ranges::any_of(sessions, [&](const auto& value) {
                       return value.playerId() == player.playerId();
                   }))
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

    bool CanonicalCommandReducer::commit(
        PreparedJoin&& prepared, const CanonicalInventoryWorld* inventory, const CanonicalCombatWorld* combat)
    {
        if ((mNativeInventory && (inventory || mNativeInventory->inventoryImage().empty()))
            || prepared.mBaseVersion != mStateVersion || prepared.mBaseCanonicalRevision != mCanonicalRevision
            || !prepared.mState || !prepared.mPublication)
            return false;
        prepared.mPublication->mStateVersion = prepared.mStateVersion;
        prepared.mPublication->mCheckpointTick = prepared.mCheckpointTick;
        prepared.mPublication->mState = prepared.mState;
        prepared.mPublication->mChecksum
            = canonicalStateChecksumV2(prepared.mStateVersion, prepared.mCheckpointTick, *prepared.mState);
        if (mDurability
            && mDurability->commit(prepared.mPublication, prepared.mCanonicalRevision, {},
                   inventory ? inventory : mDurableInventory, combat ? combat : mDurableCombat, mDurableObjects,
                   mDurableActors, mDurableWorld, mDurableScriptState,
                   mNativeInventory ? mNativeInventory->inventoryImage() : std::span<const std::byte>{})
                != CanonicalDurabilityResult::Committed)
            return false;
        mState = std::move(prepared.mState);
        mStateVersion = prepared.mStateVersion;
        mCanonicalRevision = prepared.mCanonicalRevision;
        mCheckpointTick = prepared.mCheckpointTick;
        std::shared_ptr<const CanonicalStatePublication> committed = std::move(prepared.mPublication);
        std::atomic_store_explicit(&mLatestPublication, committed, std::memory_order_release);
        (void)deliver(committed);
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
        if (found == players.end() || !std::ranges::any_of(mState->activeSessions(), [playerId](const auto& session) {
                return session.playerId() == playerId;
            }))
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
        PlayerId player, Transform transform, const CharacterProfile& profile, ServerTick tick)
    {
        if (profile.lifecycle() != CharacterLifecycle::EstablishedCharacter || tick < mCheckpointTick)
            return {};
        auto prepared = preparePlayerSafePoint(player, transform, tick);
        if (prepared && mNativeInventory)
        {
            prepared->mNativeInventory = mNativeInventory->prepareCharacterCompletion(
                prepared->candidateState(), player, profile, tick);
            if (!prepared->mNativeInventory) return {};
        }
        return prepared;
    }

    std::optional<CanonicalCommandReducer::PreparedLifecycle> CanonicalCommandReducer::prepareDialogueChoice(
        PlayerId player, DialogueChoiceId choice, const CanonicalWorldState& world, ServerTick tick)
    {
        if (tick < mCheckpointTick || !mStateVersion.next() || !mCanonicalRevision.next() || !mState->findPlayer(player)
            || std::ranges::none_of(
                mState->activeSessions(), [&](const auto& session) { return session.playerId() == player; })
            || validateCanonicalDialogueChoice(world, player, choice))
            return std::nullopt;
        PreparedLifecycle prepared;
        prepared.mBaseVersion = mStateVersion;
        prepared.mStateVersion = *mStateVersion.next();
        prepared.mBaseCanonicalRevision = mCanonicalRevision;
        prepared.mCanonicalRevision = *mCanonicalRevision.next();
        prepared.mCheckpointTick = tick;
        prepared.mState = mState;
        prepared.mPublication = std::shared_ptr<CanonicalStatePublication>(
            new CanonicalStatePublication(mStateVersion, tick, mState, {}));
        prepared.mPublication->mDialogueChoices.push_back({ prepared.mStateVersion, tick, player, choice });
        prepared.mDurableCommands.push_back({ DurableCommandSource::DialogueChoice,
            { tick.value(), player.value(), choice.value(), 0, 0, 0, 0, 0, 0 }, 0 });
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

    bool CanonicalCommandReducer::commit(
        PreparedLifecycle&& prepared, const CanonicalInventoryWorld* inventory, const CanonicalCombatWorld* combat)
    {
        if ((mNativeInventory && (inventory || mNativeInventory->inventoryImage().empty()))
            || prepared.mBaseVersion != mStateVersion || prepared.mBaseCanonicalRevision != mCanonicalRevision
            || !prepared.mState || !prepared.mPublication)
            return false;
        prepared.mPublication->mStateVersion = prepared.mStateVersion;
        prepared.mPublication->mCheckpointTick = prepared.mCheckpointTick;
        prepared.mPublication->mState = prepared.mState;
        prepared.mPublication->mChecksum
            = canonicalStateChecksumV2(prepared.mStateVersion, prepared.mCheckpointTick, *prepared.mState);
        const auto persist = [&](std::span<const std::byte> nativeImage) {
            if (mNativeInventory && nativeImage.empty()) return CanonicalDurabilityResult::Rejected;
            return mDurability ? mDurability->commit(prepared.mPublication, prepared.mCanonicalRevision, prepared.mDurableCommands,
                   inventory ? inventory : mDurableInventory, combat ? combat : mDurableCombat, mDurableObjects,
                   mDurableActors, mDurableWorld, mDurableScriptState,
                   nativeImage) : CanonicalDurabilityResult::Committed;
        };
        CanonicalDurabilityResult durable;
        try
        {
            durable = prepared.mNativeInventory ? prepared.mNativeInventory->commit(persist)
                : persist(mNativeInventory ? mNativeInventory->inventoryImage() : std::span<const std::byte>{});
        }
        catch (...) { return false; } // Callback allocation precedes durability and native installation.
        if (durable != CanonicalDurabilityResult::Committed)
            return false;
        mState = std::move(prepared.mState);
        mStateVersion = prepared.mStateVersion;
        mCanonicalRevision = prepared.mCanonicalRevision;
        mCheckpointTick = prepared.mCheckpointTick;
        for (const auto& item : prepared.mPublication->mSessionLifecycle)
        {
            if (item.kind == CanonicalSessionLifecycleKind::Disconnected
                || item.kind == CanonicalSessionLifecycleKind::Expired)
            {
                std::erase(mClientAuthoritativePlayers, item.player);
            }
        }
        std::shared_ptr<const CanonicalStatePublication> committed = std::move(prepared.mPublication);
        std::atomic_store_explicit(&mLatestPublication, committed, std::memory_order_release);
        (void)deliver(committed);
        return true;
    }

    CanonicalSinkDeliveryReport CanonicalCommandReducer::publish(
        std::shared_ptr<CanonicalStatePublication> publication) noexcept
    {
        if (publication->mChanges.empty() && publication->mJoinedSessions.empty() && publication->mSpatialTicks.empty()
            && publication->mSessionLifecycle.empty() && publication->mDialogueChoices.empty()
            && publication->mWeatherChanges.empty())
            return {};
        publication->mStateVersion = mStateVersion;
        publication->mCheckpointTick = mCheckpointTick;
        publication->mState = mState;
        publication->mChecksum = canonicalStateChecksumV2(mStateVersion, mCheckpointTick, *mState);
        std::shared_ptr<const CanonicalStatePublication> committed = std::move(publication);
        std::atomic_store_explicit(&mLatestPublication, committed, std::memory_order_release);
        return deliver(committed);
    }

    CanonicalSinkDeliveryReport CanonicalCommandReducer::deliver(
        const std::shared_ptr<const CanonicalStatePublication>& publication) noexcept
    {
        CanonicalSinkDeliveryReport report;
        report.markPublicationOffered();
        const auto attempt = [this, &publication, &report](CanonicalSinkRole role, auto* sink) noexcept {
            if (sink == nullptr)
                return;
            CanonicalSinkDeliveryResult result = sink->tryConsume(publication);
            if (result == CanonicalSinkDeliveryResult::NotConfigured)
                result = CanonicalSinkDeliveryResult::Failed;
            report.setResult(role, result);
            observe(role, result, publication->checkpointTick());
        };
        attempt(CanonicalSinkRole::Archive, mSinks.archive());
        attempt(CanonicalSinkRole::Replay, mSinks.replay());
        attempt(CanonicalSinkRole::Script, mSinks.script());
        attempt(CanonicalSinkRole::Metrics, mSinks.metrics());
        return report;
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

    void CanonicalCommandReducer::observe(
        CanonicalSinkRole role, CanonicalSinkDeliveryResult result, ServerTick tick) noexcept
    {
        const std::array dimensions{
            MetricDimension{ MetricDimensionKey::CanonicalSinkRole, metricValue(role) },
            MetricDimension{ MetricDimensionKey::CanonicalSinkDeliveryOutcome, metricValue(result) },
        };
        if (const auto metric
            = MetricObservation::create(MetricKey::CanonicalSinkDeliveries, CounterAddition{ 1 }, dimensions))
            (void)mObservability.metrics().tryRecord(*metric);

        const EventSeverity severity = result == CanonicalSinkDeliveryResult::Accepted ? EventSeverity::Debug
            : result == CanonicalSinkDeliveryResult::Backpressured                     ? EventSeverity::Warning
                                                                                       : EventSeverity::Error;
        if (const auto event = StructuredEvent::create(
                severity, tick, CanonicalSinkDeliveryEvent{ observationRole(role), observationOutcome(result) }))
            (void)mObservability.events().tryRecord(*event);
    }

    CanonicalCommandReducer::PreparedBatch CanonicalCommandReducer::prepareCommands(const ServerTickCommandBatch& batch,
        const CanonicalInteractiveObjectWorld* objects, const InteractiveObjectCatalog* objectCatalog,
        const CanonicalInventoryWorld* inventory, const ItemPrototypeCatalog* itemCatalog,
        const CanonicalCombatWorld* combat, const CanonicalActorWorld* actors, const MeleeWeaponCatalog* meleeWeapons,
        const OpenMwMeleeSettings* meleeSettings, const MeleeAuthorityPolicy* meleePolicy,
        ServerMeleeContactQuery* meleeContact, const DirectMagicCatalog* directMagic,
        const OpenMwSecuritySettings* securitySettings, const CanonicalWorldState* world)
    {
        PreparedBatch prepared;
        prepared.mBaseVersion = mStateVersion;
        prepared.mStateVersion = mStateVersion;
        prepared.mBaseCanonicalRevision = mCanonicalRevision;
        prepared.mCanonicalRevision = mCanonicalRevision;
        prepared.mCheckpointTick = mCheckpointTick;
        prepared.mState = mState;
        prepared.mClientAuthoritativePlayers = mClientAuthoritativePlayers;
        auto& result = prepared.mResult;
        const auto commands = batch.commands();
        if (mNativeInventory && (inventory || mNativeInventory->inventoryImage().empty()))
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
        const bool hasObjectInteraction = std::ranges::any_of(commands, [](const StampedServerCommand& command) {
            return std::holds_alternative<InteractiveObjectCommandProposal>(command.proposal().payload());
        });
        if (hasObjectInteraction && objects != nullptr)
        {
            try
            {
                prepared.mBaseInteractiveObjects = *objects;
                prepared.mInteractiveObjects = *objects;
            }
            catch (...)
            {
                result.mError = CommandBatchReductionError::CandidateStateInvalid;
                return prepared;
            }
        }
        const bool hasInventoryTransaction = std::ranges::any_of(commands, [](const StampedServerCommand& command) {
            return std::holds_alternative<InventoryCommandProposal>(command.proposal().payload());
        });
        const bool hasMeleeAttack = std::ranges::any_of(commands, [](const StampedServerCommand& command) {
            return std::holds_alternative<MeleeAttackCommandProposal>(command.proposal().payload());
        });
        const bool hasMagicUse = std::ranges::any_of(commands, [](const StampedServerCommand& command) {
            return std::holds_alternative<MagicUseCommandProposal>(command.proposal().payload());
        });
        if ((hasInventoryTransaction || hasObjectInteraction || hasMeleeAttack || hasMagicUse) && inventory != nullptr)
        {
            try
            {
                prepared.mBaseInventory = *inventory;
                prepared.mInventory = *inventory;
            }
            catch (...)
            {
                result.mError = CommandBatchReductionError::CandidateStateInvalid;
                return prepared;
            }
        }
        if ((hasMeleeAttack || hasMagicUse || hasInventoryTransaction || hasObjectInteraction) && combat != nullptr)
        {
            try
            {
                prepared.mBaseCombat = *combat;
                prepared.mCombat = *combat;
            }
            catch (...)
            {
                result.mError = CommandBatchReductionError::CandidateStateInvalid;
                return prepared;
            }
        }

        result.mDispositions.reserve(commands.size());
        publication->mChanges.reserve(commands.size());

        try
        {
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
                        std::optional<ObjectInteractionOutcome> objectInteractionOutcome;
                        std::optional<DialogueChoiceId> committedDialogueChoice;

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
                                else
                                {
                                    Transform replacementTransform = player->transform();
                                    LinearVelocity3 replacementVelocity = player->linearVelocity();
                                    LocomotionMode replacementLocomotionMode = player->locomotionMode();
                                    bool requiresSpatialAdvance = true;
                                    if (const auto* motion
                                        = std::get_if<PlayerMotionCommandProposal>(&proposal.payload()))
                                    {
                                        if ((mNativeInventory && mNativeInventory->ownsPlayerPhysics())
                                            || !isLegacyMotionVelocitySafe(motion->desiredVelocity())
                                            || !mContentManifest.movementProfile().allows(
                                                LocomotionMode::Walk, motion->desiredVelocity()))
                                        {
                                            disposition = CommandDisposition::MotionOutOfRange;
                                            requiresSpatialAdvance = false;
                                        }
                                        else
                                        {
                                            replacementVelocity = motion->desiredVelocity();
                                            replacementLocomotionMode = LocomotionMode::Walk;
                                        }
                                    }
                                    else if (const auto* locomotion
                                        = std::get_if<PlayerLocomotionCommandProposal>(&proposal.payload()))
                                    {
                                        const auto& intent = locomotion->intent();
                                        if (mNativeInventory && mNativeInventory->ownsPlayerPhysics())
                                        {
                                            requiresSpatialAdvance = false;
                                            if (!intent.controls() || !intent.controls()->valid() || intent.position()
                                                || intent.orientation() || intent.desiredVelocity() != LinearVelocity3(0, 0, 0)
                                                || !mNativeInventory->allowsPlayerMovement(player->playerId()))
                                                disposition = CommandDisposition::MotionOutOfRange;
                                            else
                                            {
                                                prepared.mPlayerMovementCommands.push_back(proposal);
                                                disposition = CommandDisposition::Applied;
                                            }
                                        }
                                        else if (intent.controls())
                                        {
                                            requiresSpatialAdvance = false;
                                            disposition = CommandDisposition::MotionOutOfRange;
                                        }
                                        else if (intent.position().has_value())
                                        {
                                            const auto currentOrientation = player->transform().orientation();
                                            const auto orientation = intent.orientation().value_or(Orientation3(
                                                currentOrientation.x(), currentOrientation.y(), intent.rootFacing()));
                                            replacementTransform = Transform(
                                                player->transform().cell(), *intent.position(), orientation);
                                            replacementVelocity = intent.desiredVelocity();
                                            replacementLocomotionMode = intent.mode();
                                            if (std::find(prepared.mClientAuthoritativePlayers.begin(),
                                                    prepared.mClientAuthoritativePlayers.end(), session->playerId())
                                                == prepared.mClientAuthoritativePlayers.end())
                                            {
                                                prepared.mClientAuthoritativePlayers.push_back(session->playerId());
                                            }
                                        }
                                        else
                                        {
                                            if (!mContentManifest.movementProfile().allows(
                                                    intent.mode(), intent.desiredVelocity()))
                                            {
                                                disposition = CommandDisposition::MotionOutOfRange;
                                                requiresSpatialAdvance = false;
                                            }
                                            else
                                            {
                                                const auto currentOrientation = player->transform().orientation();
                                                replacementTransform = Transform(player->transform().cell(),
                                                    player->transform().position(),
                                                    Orientation3(currentOrientation.x(), currentOrientation.y(),
                                                        intent.rootFacing()));
                                                replacementVelocity = intent.desiredVelocity();
                                                replacementLocomotionMode = intent.mode();
                                            }
                                        }
                                    }
                                    else if (const auto* transition
                                        = std::get_if<CellTransitionCommandProposal>(&proposal.payload()))
                                    {
                                        const auto& requested = transition->requestedCell();
                                        if (mNativeInventory && mNativeInventory->ownsPlayerPhysics())
                                        {
                                            disposition = CommandDisposition::ObjectInteractionRejected;
                                            requiresSpatialAdvance = false;
                                        }
                                        else if (!mContentManifest.contains(requested))
                                        {
                                            disposition = CommandDisposition::UnknownCell;
                                            requiresSpatialAdvance = false;
                                        }
                                        else if (requested == player->transform().cell())
                                        {
                                            disposition = CommandDisposition::Applied;
                                            requiresSpatialAdvance = false;
                                        }
                                        else if (mNativeInventory && mNativeInventory->requiresDoorTraversal()
                                            && !mNativeInventory->allowsCellTransition(player->transform().cell(),
                                                requested, player->transform().position()))
                                        {
                                            disposition = CommandDisposition::ObjectInteractionRejected;
                                            requiresSpatialAdvance = false;
                                        }
                                        else
                                        {
                                            replacementTransform = Transform(requested, player->transform().position(),
                                                player->transform().orientation());
                                        }
                                    }
                                    else if (const auto* interaction
                                        = std::get_if<InteractiveObjectCommandProposal>(&proposal.payload()))
                                    {
                                        requiresSpatialAdvance = false;
                                        if (mNativeInventory && mNativeInventory->ownsNativeDoor(interaction->objectId()))
                                        {
                                            if (prepared.mNativeInventory)
                                                disposition = CommandDisposition::ObjectInteractionRejected;
                                            else
                                            {
                                                prepared.mNativeInventory = mNativeInventory->prepareDoorActivation(*prepared.mState, proposal);
                                                disposition = prepared.mNativeInventory ? CommandDisposition::Applied
                                                    : CommandDisposition::ObjectInteractionRejected;
                                                if (prepared.mNativeInventory)
                                                {
                                                    if (const auto destination = prepared.mNativeInventory->playerDestination())
                                                    {
                                                        const auto epoch = player->authorityEpoch().next();
                                                        auto relocated = advanceCanonicalSpatialState(*player, tick, *destination,
                                                            LinearVelocity3(0, 0, 0), LocomotionMode::Walk);
                                                        const auto* value = std::get_if<CanonicalPlayerEntityState>(&relocated);
                                                        if (!epoch || !value || !mContentManifest.contains(destination->cell()))
                                                        {
                                                            prepared.mNativeInventory.reset();
                                                            disposition = CommandDisposition::ObjectInteractionRejected;
                                                        }
                                                        else
                                                        {
                                                            // Invalidate in-flight pre-teleport motion/intents, including
                                                            // later commands in this tick, and reset client prediction.
                                                            playerReplacement.emplace(value->playerId(), value->entityId(),
                                                                value->appearanceId(), value->transform(), value->linearVelocity(),
                                                                value->entityRevision(), *epoch, tick, value->locomotionMode());
                                                            playerStateChanged = true;
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                        else if (mNativeInventory && mNativeInventory->appendScriptedActivation(
                                                     *prepared.mState, proposal, prepared.mNativeInventory, world))
                                            disposition = CommandDisposition::Applied;
                                        else if (mNativeInventory && mNativeInventory->requiresDoorTraversal())
                                            disposition = CommandDisposition::ObjectInteractionRejected;
                                        else if (!prepared.mInteractiveObjects || objectCatalog == nullptr)
                                        {
                                            ObjectInteractionOutcome outcome;
                                            outcome.code = ObjectInteractionResultCode::InternalError;
                                            outcome.objectId = interaction->objectId();
                                            objectInteractionOutcome = outcome;
                                            disposition = CommandDisposition::ObjectInteractionRejected;
                                        }
                                        else
                                        {
                                            const InteractObjectCommand objectCommand{
                                                .player = session->playerId(),
                                                .objectId = interaction->objectId(),
                                                .cell = interaction->cell(),
                                                .interactionOrigin = interaction->interactionOrigin(),
                                                .expectedRevision = interaction->expectedRevision(),
                                                .kind = interaction->kind(),
                                                .requestedKey = interaction->requestedKey(),
                                                .requestedTool = interaction->requestedTool(),
                                                .expectedInventoryRevision = interaction->expectedInventoryRevision(),
                                                .expectedCombatRevision = interaction->expectedCombatRevision(),
                                            };
                                            ObjectInteractionValidationContext validation;
                                            std::vector<KeyPrototypeId> verifiedKeys;
                                            if (prepared.mInventory)
                                            {
                                                verifiedKeys
                                                    = prepared.mInventory->collectVerifiedKeys(session->playerId());
                                                validation.verifiedPlayerKeys = verifiedKeys;
                                            }
                                            const bool securityAttempt
                                                = interaction->kind() == ObjectInteractionKind::PickLock
                                                || interaction->kind() == ObjectInteractionKind::DisarmTrap;
                                            if (securityAttempt)
                                            {
                                                ObjectInteractionOutcome outcome;
                                                outcome.objectId = interaction->objectId();
                                                outcome.usedTool = interaction->requestedTool();
                                                const auto* currentObject
                                                    = prepared.mInteractiveObjects->find(interaction->objectId());
                                                if (currentObject)
                                                {
                                                    outcome.newRevision = currentObject->revision();
                                                    outcome.newDoorState = currentObject->doorState();
                                                    outcome.newLockState = currentObject->lockState();
                                                    outcome.newTrapState = currentObject->trapState();
                                                }
                                                if (!prepared.mInventory || !prepared.mCombat || !itemCatalog
                                                    || !securitySettings)
                                                {
                                                    outcome.code = ObjectInteractionResultCode::InternalError;
                                                    disposition = CommandDisposition::ObjectInteractionRejected;
                                                }
                                                else
                                                {
                                                    auto security = prepareAuthoritativeSecurityAttempt(
                                                        *prepared.mInteractiveObjects, *objectCatalog,
                                                        *prepared.mInventory, *itemCatalog, *prepared.mCombat,
                                                        *prepared.mState, objectCommand, *securitySettings, tick,
                                                        validation);
                                                    if (security.applied() && security.objects && security.inventory
                                                        && security.combat)
                                                    {
                                                        prepared.mInteractiveObjects = std::move(*security.objects);
                                                        prepared.mInventory = std::move(*security.inventory);
                                                        prepared.mCombat = std::move(*security.combat);
                                                        const auto* changed = prepared.mInteractiveObjects->find(
                                                            interaction->objectId());
                                                        if (!changed)
                                                        {
                                                            result.mError
                                                                = CommandBatchReductionError::CandidateStateInvalid;
                                                            prepared.mPublication = std::move(publication);
                                                            return prepared;
                                                        }
                                                        outcome.newRevision = changed->revision();
                                                        outcome.newDoorState = changed->doorState();
                                                        outcome.newLockState = changed->lockState();
                                                        outcome.newTrapState = changed->trapState();
                                                        outcome.code = security.succeeded()
                                                            ? ObjectInteractionResultCode::Success
                                                            : interaction->kind() == ObjectInteractionKind::PickLock
                                                            ? ObjectInteractionResultCode::LockpickFailed
                                                            : ObjectInteractionResultCode::ProbeFailed;
                                                        disposition = CommandDisposition::Applied;
                                                    }
                                                    else
                                                    {
                                                        outcome.code
                                                            = ObjectInteractionResultCode::InvalidSecurityAttempt;
                                                        disposition = CommandDisposition::ObjectInteractionRejected;
                                                    }
                                                }
                                                objectInteractionOutcome = outcome;
                                            }
                                            else
                                            {
                                                auto interactionResult = applyObjectInteractionToCandidate(
                                                    *prepared.mInteractiveObjects, *objectCatalog, *prepared.mState,
                                                    objectCommand, tick, validation);
                                                objectInteractionOutcome = interactionResult.outcome;
                                                disposition = interactionResult.outcome.code
                                                            == ObjectInteractionResultCode::Success
                                                        || interactionResult.outcome.code
                                                            == ObjectInteractionResultCode::TrapSprung
                                                    ? CommandDisposition::Applied
                                                    : CommandDisposition::ObjectInteractionRejected;

                                                bool acceptObjectMutation = interactionResult.worldChanged;
                                                if (interactionResult.outcome.sprungTrap && directMagic)
                                                {
                                                    if (!prepared.mCombat || !prepared.mInventory)
                                                    {
                                                        acceptObjectMutation = false;
                                                        disposition = CommandDisposition::ObjectInteractionRejected;
                                                        objectInteractionOutcome->code
                                                            = ObjectInteractionResultCode::InternalError;
                                                    }
                                                    else
                                                    {
                                                        auto trap = prepareAuthoritativeTrapMagic(*prepared.mCombat,
                                                            *prepared.mInventory, *directMagic, session->playerId(),
                                                            *interactionResult.outcome.sprungTrap, tick);
                                                        if (trap.disposition
                                                                == AuthoritativeTrapMagicDisposition::Applied
                                                            && trap.candidate)
                                                            prepared.mCombat = std::move(*trap.candidate);
                                                        else
                                                        {
                                                            acceptObjectMutation = false;
                                                            disposition = CommandDisposition::ObjectInteractionRejected;
                                                            objectInteractionOutcome->code
                                                                = ObjectInteractionResultCode::InternalError;
                                                        }
                                                    }
                                                }
                                                if (interactionResult.outcome.playerTeleport)
                                                {
                                                    const auto& destination = *interactionResult.outcome.playerTeleport;
                                                    auto teleported = advanceCanonicalSpatialState(*player, tick,
                                                        destination.transform, LinearVelocity3(0, 0, 0),
                                                        replacementLocomotionMode);
                                                    if (const auto* value
                                                        = std::get_if<CanonicalPlayerEntityState>(&teleported))
                                                    {
                                                        playerReplacement = *value;
                                                        playerStateChanged = true;
                                                    }
                                                    else
                                                    {
                                                        acceptObjectMutation = false;
                                                        playerReplacement.reset();
                                                        playerStateChanged = false;
                                                        if (std::get<SpatialAdvanceError>(teleported).code
                                                            == SpatialAdvanceErrorCode::TickRegression)
                                                        {
                                                            disposition = CommandDisposition::SpatialTickRegression;
                                                            objectInteractionOutcome->code
                                                                = ObjectInteractionResultCode::TickRegression;
                                                        }
                                                        else
                                                        {
                                                            disposition = CommandDisposition::EntityRevisionExhausted;
                                                            objectInteractionOutcome->code
                                                                = ObjectInteractionResultCode::RevisionExhausted;
                                                        }
                                                        objectInteractionOutcome->playerTeleport.reset();
                                                    }
                                                }
                                                if (!acceptObjectMutation && interactionResult.previousState
                                                    && !restoreInteractiveObjectCandidate(*prepared.mInteractiveObjects,
                                                        *interactionResult.previousState))
                                                {
                                                    result.mError = CommandBatchReductionError::CandidateStateInvalid;
                                                    prepared.mPublication = std::move(publication);
                                                    return prepared;
                                                }
                                            }
                                        }
                                    }
                                    else if (const auto* inventoryProposal
                                        = std::get_if<InventoryCommandProposal>(&proposal.payload()))
                                    {
                                        requiresSpatialAdvance = false;
                                        const auto& proposalCommand = inventoryProposal->command();
                                        if (mNativeInventory)
                                        {
                                            // One native mutation per tick. Further intents are finalized
                                            // in ingress order against the same pre-tick revision and rejected.
                                            if (prepared.mNativeInventory)
                                                disposition = CommandDisposition::InventoryTransactionRejected;
                                            else
                                            {
                                                prepared.mNativeInventory
                                                    = mNativeInventory->prepareInventory(*prepared.mState, proposal);
                                                disposition = prepared.mNativeInventory ? CommandDisposition::Applied
                                                    : CommandDisposition::InventoryTransactionRejected;
                                            }
                                        }
                                        else if (!prepared.mInventory || itemCatalog == nullptr)
                                            disposition = CommandDisposition::InventoryTransactionRejected;
                                        else
                                        {
                                            auto transaction = proposalCommand;
                                            transaction.player = session->playerId();
                                            const auto* beforeInventory
                                                = prepared.mInventory->findPlayer(session->playerId());
                                            const auto* combatPlayer = prepared.mCombat
                                                ? prepared.mCombat->findPlayer(session->playerId())
                                                : nullptr;
                                            const auto oldWeight
                                                = beforeInventory ? beforeInventory->totalWeight(*itemCatalog) : 0;
                                            const auto oldWeapon = beforeInventory
                                                ? beforeInventory
                                                      ->equipment[static_cast<std::size_t>(EquipmentSlot::CarriedRight)]
                                                : std::optional<ItemStackId>{};
                                            if (prepared.mCombat && (!combatPlayer || !combatPlayer->revision.next()))
                                                disposition = CommandDisposition::InventoryTransactionRejected;
                                            else
                                            {
                                                const auto outcome = applyInventoryTransaction(*prepared.mInventory,
                                                    *prepared.mState, transaction, InventoryValidationContext{}, tick);
                                                disposition = outcome.code == InventoryTransactionResultCode::Success
                                                    ? CommandDisposition::Applied
                                                    : CommandDisposition::InventoryTransactionRejected;
                                                const auto* afterInventory = disposition == CommandDisposition::Applied
                                                    ? prepared.mInventory->findPlayer(session->playerId())
                                                    : nullptr;
                                                const auto newWeight = afterInventory
                                                    ? afterInventory->totalWeight(*itemCatalog)
                                                    : oldWeight;
                                                const auto newWeapon = afterInventory
                                                    ? afterInventory->equipment[static_cast<std::size_t>(
                                                          EquipmentSlot::CarriedRight)]
                                                    : oldWeapon;
                                                if (disposition == CommandDisposition::Applied && prepared.mCombat
                                                    && (oldWeight != newWeight || oldWeapon != newWeapon)
                                                    && !prepared.mCombat->advancePlayerInventoryBinding(
                                                        session->playerId(), newWeight))
                                                {
                                                    result.mError = CommandBatchReductionError::CandidateStateInvalid;
                                                    prepared.mPublication = std::move(publication);
                                                    return prepared;
                                                }
                                            }
                                        }
                                    }
                                    else if (const auto* magicUse
                                        = std::get_if<MagicUseCommandProposal>(&proposal.payload()))
                                    {
                                        requiresSpatialAdvance = false;
                                        const auto& magicCommand = magicUse->command();
                                        if (mNativeInventory && mNativeInventory->hasNativeMagicUse())
                                        {
                                            if (prepared.mNativeInventory)
                                                disposition = mNativeInventory->appendMagicUse(*prepared.mState,
                                                    proposal, tick, *prepared.mNativeInventory)
                                                    ? CommandDisposition::Applied : CommandDisposition::CombatRejected;
                                            else
                                            {
                                                prepared.mNativeInventory = mNativeInventory->prepareMagicUse(
                                                    *prepared.mState, proposal, tick);
                                                disposition = prepared.mNativeInventory ? CommandDisposition::Applied
                                                    : CommandDisposition::CombatRejected;
                                            }
                                        }
                                        else if (!prepared.mCombat || !prepared.mInventory || !actors || !directMagic)
                                            disposition = CommandDisposition::CombatRejected;
                                        else
                                        {
                                            const AuthoritativeMagicUse use{ session->playerId(),
                                                magicCommand.sourceKind, magicCommand.sourceId, magicCommand.targetKind,
                                                magicCommand.targetId, magicCommand.sourceServerTick,
                                                magicCommand.expectedCasterRevision,
                                                magicCommand.expectedTargetRevision,
                                                magicCommand.expectedInventoryRevision };
                                            auto magicResult = prepareAuthoritativeMagicUse(*prepared.mCombat,
                                                *prepared.mInventory, *prepared.mState, *actors, *directMagic,
                                                MagicUseAuthorityPolicy{}, tick, use);
                                            if (magicResult.disposition == AuthoritativeMagicUseDisposition::Applied
                                                && magicResult.candidate)
                                            {
                                                prepared.mCombat = std::move(*magicResult.candidate);
                                                if (magicResult.candidateInventory)
                                                    prepared.mInventory = std::move(*magicResult.candidateInventory);
                                                if (magicResult.event)
                                                    prepared.mMagicEvents.push_back(*magicResult.event);
                                                prepared.mMagicEffectEvents.insert(prepared.mMagicEffectEvents.end(),
                                                    magicResult.effectEvents.begin(), magicResult.effectEvents.end());
                                                disposition = CommandDisposition::Applied;
                                            }
                                            else
                                                disposition = CommandDisposition::CombatRejected;
                                        }
                                    }
                                    else if (std::holds_alternative<DialogueIntentCommandProposal>(proposal.payload()))
                                    {
                                        requiresSpatialAdvance = false;
                                        disposition = mNativeInventory
                                                && mNativeInventory->appendDialogueIntent(
                                                    *prepared.mState, proposal, prepared.mNativeInventory, world)
                                            ? CommandDisposition::Applied
                                            : CommandDisposition::DialogueChoiceRejected;
                                    }
                                    else if (std::holds_alternative<PartyCommandProposal>(proposal.payload()))
                                    {
                                        requiresSpatialAdvance = false;
                                        disposition = mNativeInventory
                                                && mNativeInventory->appendPartyCommand(
                                                    *prepared.mState, proposal, prepared.mNativeInventory)
                                            ? CommandDisposition::Applied
                                            : CommandDisposition::DialogueChoiceRejected;
                                    }
                                    else if (const auto* dialogue
                                        = std::get_if<DialogueChoiceCommandProposal>(&proposal.payload()))
                                    {
                                        requiresSpatialAdvance = false;
                                        if (!world)
                                            disposition = CommandDisposition::DialogueChoiceRejected;
                                        else if (const auto invalid = validateCanonicalDialogueChoice(
                                                     *world, session->playerId(), dialogue->choice()))
                                        {
                                            disposition = *invalid == CanonicalWorldMutationError::UnknownDialogueChoice
                                                ? CommandDisposition::UnknownDialogueChoice
                                                : CommandDisposition::DialogueChoiceIneligible;
                                        }
                                        else
                                        {
                                            disposition = CommandDisposition::Applied;
                                            committedDialogueChoice = dialogue->choice();
                                        }
                                    }
                                    else if (std::holds_alternative<PlayerRespawnCommandProposal>(proposal.payload()))
                                    {
                                        requiresSpatialAdvance = false;
                                        if (mNativeInventory && !prepared.mNativeInventory)
                                        {
                                            prepared.mNativeInventory = mNativeInventory->preparePlayerRespawn(*prepared.mState, proposal);
                                            disposition = prepared.mNativeInventory ? CommandDisposition::Applied
                                                : CommandDisposition::CombatRejected;
                                        }
                                        else disposition = CommandDisposition::CombatRejected;
                                    }
                                    else if (std::holds_alternative<WaitRestCommandProposal>(proposal.payload()))
                                    {
                                        requiresSpatialAdvance = false;
                                        disposition = world
                                            && ((mNativeInventory && mNativeInventory->hasNativeCombat())
                                                || (combat && actors && meleeSettings))
                                            ? CommandDisposition::Applied
                                            : CommandDisposition::WaitRestRejected;
                                    }
                                    else
                                    {
                                        requiresSpatialAdvance = false;
                                        const auto& melee
                                            = std::get<MeleeAttackCommandProposal>(proposal.payload()).command();
                                        if (mNativeInventory && mNativeInventory->hasActorMotion())
                                        {
                                            if (prepared.mNativeInventory)
                                                disposition = mNativeInventory->appendMeleeAttack(*prepared.mState,
                                                    proposal, tick, *prepared.mNativeInventory)
                                                    ? CommandDisposition::Applied : CommandDisposition::CombatRejected;
                                            else
                                            {
                                                prepared.mNativeInventory = mNativeInventory->prepareMeleeAttack(
                                                    *prepared.mState, proposal, tick);
                                                disposition = prepared.mNativeInventory ? CommandDisposition::Applied
                                                    : CommandDisposition::CombatRejected;
                                            }
                                        }
                                        else if (melee.targetPlayerId || !prepared.mCombat || !prepared.mInventory || !itemCatalog || !actors
                                            || !meleeWeapons || !meleeSettings || !meleePolicy || !meleeContact)
                                            disposition = CommandDisposition::CombatRejected;
                                        else
                                        {
                                            const AuthoritativeMeleeAttack attack{ session->playerId(),
                                                melee.targetActorId, melee.expectedAttackerRevision,
                                                melee.expectedTargetRevision, melee.sourceServerTick, melee.attackType,
                                                melee.attackStrength };
                                            auto combatResult = prepareAuthoritativeMeleeAttack(*prepared.mCombat,
                                                *prepared.mInventory, *itemCatalog, *meleeWeapons, *prepared.mState,
                                                *actors, *meleeSettings, *meleePolicy, *meleeContact, tick, attack,
                                                directMagic);
                                            if (combatResult.disposition == AuthoritativeMeleeDisposition::Applied
                                                && combatResult.candidate)
                                            {
                                                prepared.mCombat = std::move(*combatResult.candidate);
                                                if (combatResult.candidateInventory)
                                                    prepared.mInventory = std::move(*combatResult.candidateInventory);
                                                if (combatResult.event)
                                                    prepared.mCombatEvents.push_back(*combatResult.event);
                                                disposition = CommandDisposition::Applied;
                                            }
                                            else
                                                disposition = CommandDisposition::CombatRejected;
                                        }
                                    }
                                    if (requiresSpatialAdvance && mNativeInventory
                                        && !mNativeInventory->allowsPlayerMovement(player->playerId()))
                                    {
                                        disposition = CommandDisposition::CombatRejected;
                                        requiresSpatialAdvance = false;
                                    }
                                    if (requiresSpatialAdvance && mNativeInventory)
                                    {
                                        const auto cell = mNativeInventory->movementCell(
                                            replacementTransform.cell(), replacementTransform.position());
                                        if (!cell || !mContentManifest.contains(*cell))
                                        {
                                            disposition = CommandDisposition::UnknownCell;
                                            requiresSpatialAdvance = false;
                                        }
                                        else replacementTransform = Transform(*cell, replacementTransform.position(),
                                            replacementTransform.orientation());
                                    }
                                    const auto advanced = requiresSpatialAdvance
                                        ? std::optional<SpatialAdvanceResult>(
                                              advanceCanonicalSpatialState(*player, tick, replacementTransform,
                                                  replacementVelocity, replacementLocomotionMode))
                                        : std::nullopt;
                                    if (!advanced)
                                    {
                                        // The command is finalized below without a spatial replacement.
                                    }
                                    else if (const auto* value = std::get_if<CanonicalPlayerEntityState>(&*advanced))
                                    {
                                        disposition = CommandDisposition::Applied;
                                        playerReplacement = *value;
                                        playerStateChanged = true;
                                    }
                                    else if (std::get<SpatialAdvanceError>(*advanced).code
                                        == SpatialAdvanceErrorCode::TickRegression)
                                        disposition = CommandDisposition::SpatialTickRegression;
                                    else
                                        disposition = CommandDisposition::EntityRevisionExhausted;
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
                                disposition, sessionReplacement, committedPlayerReplacement,
                                std::move(objectInteractionOutcome));
                            auto nextState = std::make_shared<CanonicalServerState>(std::move(candidateState));
                            publication->mChanges.push_back(std::move(change));
                            if (committedDialogueChoice)
                                publication->mDialogueChoices.push_back(
                                    { nextVersion, tick, sessionReplacement.playerId(), *committedDialogueChoice });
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
        }
        catch (...)
        {
            throw;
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
            if (const auto* dialogue
                = std::get_if<DialogueChoiceCommandProposal>(&commands[index].proposal().payload()))
                order.fields[6] = dialogue->choice().value();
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
            order.disposition = static_cast<std::uint8_t>(record.disposition());
            if (const auto* respawn = std::get_if<PlayerRespawnCommandProposal>(&commands[index].proposal().payload()))
                order.fields[6] = respawn->request.life;
            prepared.mDurableCommands.push_back(order);
        }
        prepared.mPublication = std::move(publication);
        return prepared;
    }

    CanonicalCommandReducer::PreparedBatch CanonicalCommandReducer::prepare(const ServerTickCommandBatch& batch)
    {
        return prepareCommands(batch, nullptr, nullptr, nullptr, nullptr);
    }

    CanonicalCommandReducer::PreparedBatch CanonicalCommandReducer::prepare(const ServerTickCommandBatch& batch,
        const CanonicalInteractiveObjectWorld& objects, const InteractiveObjectCatalog& catalog)
    {
        return prepareCommands(batch, &objects, &catalog, nullptr, nullptr);
    }

    CanonicalCommandReducer::PreparedBatch CanonicalCommandReducer::prepare(const ServerTickCommandBatch& batch,
        const CanonicalInventoryWorld& inventory, const ItemPrototypeCatalog& catalog)
    {
        return prepareCommands(batch, nullptr, nullptr, &inventory, &catalog);
    }

    CanonicalCommandReducer::PreparedBatch CanonicalCommandReducer::prepare(const ServerTickCommandBatch& batch,
        const CanonicalInteractiveObjectWorld& objects, const InteractiveObjectCatalog& objectCatalog,
        const CanonicalInventoryWorld& inventory, const ItemPrototypeCatalog& itemCatalog)
    {
        return prepareCommands(batch, &objects, &objectCatalog, &inventory, &itemCatalog);
    }

    CanonicalCommandReducer::PreparedBatch CanonicalCommandReducer::prepareTickState(
        PreparedBatch prepared, const ServerTickCommandBatch& batch)
    {
        if (!prepared.result())
            return prepared;
        const ServerTick tick = batch.scheduledTick().value();
        const auto players = prepared.mState->players();
        std::size_t moving = 0;
        for (const auto& player : players)
            if (player.linearVelocity() != LinearVelocity3(0, 0, 0))
                ++moving;
        if (!canReserveCanonicalStateVersions(prepared.mStateVersion, moving))
        {
            prepared.mResult.mError = CommandBatchReductionError::StateVersionCapacityExceeded;
            return prepared;
        }
        std::vector<CanonicalPlayerEntityState> replacements(players.begin(), players.end());
        try
        {
            for (std::size_t index = 0; index < replacements.size(); ++index)
            {
                const auto current = replacements[index];
                const auto velocity = current.linearVelocity();
                if (velocity == LinearVelocity3(0, 0, 0))
                    continue;
                // Native simulation owns movement. Published velocity describes
                // its last frame, never a legacy integration-kernel intent.
                // Reconnect/restart can have an active session before its first
                // new pose and without the transient client-authority marker.
                if (mNativeInventory && mNativeInventory->hasActorMotion())
                    continue;
                if (std::find(prepared.mClientAuthoritativePlayers.begin(), prepared.mClientAuthoritativePlayers.end(),
                        current.playerId())
                    != prepared.mClientAuthoritativePlayers.end())
                    continue;
                if (mNativeInventory && !mNativeInventory->allowsPlayerMovement(current.playerId()))
                    continue;
                auto kernel = advanceMovementKernel(mContentManifest.id(), mContentManifest.movementProfile(),
                    current.locomotionMode(), current.entityId(), tick, current.transform(), velocity, *mCollision);
                const auto* step = std::get_if<MovementKernelStep>(&kernel);
                if (!step)
                {
                    prepared.mResult.mError
                        = std::get<MovementKernelError>(kernel) == MovementKernelError::IntegrationOverflow
                        ? CommandBatchReductionError::SpatialIntegrationOverflow
                        : CommandBatchReductionError::CandidateStateInvalid;
                    return prepared;
                }
                auto advanced = advanceCanonicalSpatialState(current, tick, step->root, step->velocity);
                auto* value = std::get_if<CanonicalPlayerEntityState>(&advanced);
                if (!value)
                {
                    prepared.mResult.mError = CommandBatchReductionError::SpatialRevisionExhausted;
                    return prepared;
                }
                replacements[index] = *value;
                prepared.mStateVersion = *prepared.mStateVersion.next();
                if (prepared.mCanonicalRevision == prepared.mBaseCanonicalRevision)
                {
                    const auto nextRevision = prepared.mCanonicalRevision.next();
                    if (!nextRevision)
                    {
                        prepared.mResult.mError = CommandBatchReductionError::StateVersionCapacityExceeded;
                        return prepared;
                    }
                    prepared.mCanonicalRevision = *nextRevision;
                }
                prepared.mPublication->mSpatialTicks.push_back({ prepared.mStateVersion, tick, *value });
            }
            auto candidate = createCanonicalServerState(replacements, prepared.mState->activeSessions());
            auto* state = std::get_if<CanonicalServerState>(&candidate);
            if (!state)
            {
                prepared.mResult.mError = CommandBatchReductionError::CandidateStateInvalid;
                return prepared;
            }
            prepared.mState = std::make_shared<CanonicalServerState>(std::move(*state));
            prepared.mCheckpointTick = tick;
        }
        catch (...)
        {
            prepared.mResult.mError = CommandBatchReductionError::CandidateStateInvalid;
        }
        return prepared;
    }

    CanonicalCommandReducer::PreparedBatch CanonicalCommandReducer::prepareScriptCommands(PreparedBatch prepared,
        const ServerTickCommandBatch& batch, std::span<const QueuedServerScriptCommand> commands,
        const CanonicalWorldState* world, const GlobalVariableCatalog* globalCatalog,
        const CanonicalScriptState* scriptState, const ServerScriptStateCatalog* scriptStateCatalog)
    {
        if (!prepared.result())
            return prepared;
        const ServerTick tick = batch.scheduledTick().value();
        if (commands.size() > MaximumServerScriptCommandsPerTick)
        {
            prepared.mResult.mError = CommandBatchReductionError::ScriptCommandLimitExceeded;
            return prepared;
        }
        for (std::size_t index = 0; index < commands.size(); ++index)
        {
            if (commands[index].order().eligibleTick() != tick)
            {
                prepared.mResult.mError = CommandBatchReductionError::ScriptEligibleTickMismatch;
                return prepared;
            }
            if (index != 0 && commands[index - 1].order() >= commands[index].order())
            {
                prepared.mResult.mError = CommandBatchReductionError::ScriptOrderNotStrictlyIncreasing;
                return prepared;
            }
        }
        if (!canReserveCanonicalStateVersions(prepared.mStateVersion, commands.size()))
        {
            prepared.mResult.mError = CommandBatchReductionError::StateVersionCapacityExceeded;
            return prepared;
        }

        try
        {
            std::vector<CanonicalPlayerEntityState> players(
                prepared.mState->players().begin(), prepared.mState->players().end());
            prepared.mResult.mScriptDispositions.reserve(commands.size());
            bool stateChanged = false;
            const auto recordChange = [&]() -> bool {
                const auto nextStateVersion = prepared.mStateVersion.next();
                if (!nextStateVersion)
                    return false;
                prepared.mStateVersion = *nextStateVersion;
                if (prepared.mCanonicalRevision == prepared.mBaseCanonicalRevision)
                {
                    const auto nextRevision = prepared.mCanonicalRevision.next();
                    if (!nextRevision)
                        return false;
                    prepared.mCanonicalRevision = *nextRevision;
                }
                prepared.mCheckpointTick = tick;
                return true;
            };
            for (const auto& queued : commands)
            {
                ServerScriptCommandDisposition disposition = ServerScriptCommandDisposition::InvalidWorldMutation;
                if (const auto* safePoint = std::get_if<ServerScriptPlayerSafePointCommand>(&queued.payload()))
                {
                    disposition = ServerScriptCommandDisposition::UnknownPlayer;
                    const auto found
                        = std::ranges::find(players, safePoint->player(), &CanonicalPlayerEntityState::playerId);
                    if (found != players.end())
                    {
                        if (!std::ranges::any_of(prepared.mState->activeSessions(),
                                [&](const auto& session) { return session.playerId() == safePoint->player(); }))
                            disposition = ServerScriptCommandDisposition::InactivePlayer;
                        else if (safePoint->precondition().entityId() != found->entityId())
                            disposition = ServerScriptCommandDisposition::EntityBindingMismatch;
                        else if (safePoint->precondition().expectedRevision() != found->entityRevision())
                            disposition = ServerScriptCommandDisposition::EntityRevisionMismatch;
                        else if (safePoint->precondition().expectedAuthorityEpoch() != found->authorityEpoch())
                            disposition = ServerScriptCommandDisposition::AuthorityEpochMismatch;
                        else if (!mContentManifest.contains(safePoint->destination().cell()))
                            disposition = ServerScriptCommandDisposition::UnknownCell;
                        else
                        {
                            auto advanced = advanceCanonicalSpatialState(
                                *found, tick, safePoint->destination(), LinearVelocity3(0, 0, 0), LocomotionMode::Walk);
                            if (const auto* replacement = std::get_if<CanonicalPlayerEntityState>(&advanced))
                            {
                                if (!recordChange())
                                {
                                    prepared.mResult.mError = CommandBatchReductionError::StateVersionCapacityExceeded;
                                    return prepared;
                                }
                                *found = *replacement;
                                prepared.mPublication->mSpatialTicks.push_back(
                                    { prepared.mStateVersion, tick, *replacement });
                                disposition = ServerScriptCommandDisposition::Applied;
                                stateChanged = true;
                            }
                            else if (std::get<SpatialAdvanceError>(advanced).code
                                == SpatialAdvanceErrorCode::TickRegression)
                                disposition = ServerScriptCommandDisposition::SpatialTickRegression;
                            else
                                disposition = ServerScriptCommandDisposition::EntityRevisionExhausted;
                        }
                    }
                }
                else if (const auto* globalCommand = std::get_if<ServerScriptSetGlobalCommand>(&queued.payload()))
                {
                    if (!world || !globalCatalog)
                        disposition = ServerScriptCommandDisposition::UnknownGlobal;
                    else
                    {
                        const auto& base = prepared.mWorld ? *prepared.mWorld : *world;
                        auto changed = setCanonicalGlobal(base, *globalCatalog, globalCommand->id(),
                            globalCommand->expectedRevision(), globalCommand->value(), tick);
                        if (auto* next = std::get_if<CanonicalWorldState>(&changed))
                        {
                            disposition = ServerScriptCommandDisposition::Applied;
                            if (*next != base)
                            {
                                if (!recordChange())
                                {
                                    prepared.mResult.mError = CommandBatchReductionError::StateVersionCapacityExceeded;
                                    return prepared;
                                }
                                if (!prepared.mBaseWorld)
                                    prepared.mBaseWorld = *world;
                                prepared.mWorld = std::move(*next);
                            }
                        }
                        else
                        {
                            switch (std::get<CanonicalWorldMutationError>(changed))
                            {
                                case CanonicalWorldMutationError::UnknownGlobal:
                                    disposition = ServerScriptCommandDisposition::UnknownGlobal;
                                    break;
                                case CanonicalWorldMutationError::TypeMismatch:
                                    disposition = ServerScriptCommandDisposition::GlobalTypeMismatch;
                                    break;
                                case CanonicalWorldMutationError::RevisionMismatch:
                                    disposition = ServerScriptCommandDisposition::GlobalRevisionMismatch;
                                    break;
                                default:
                                    disposition = ServerScriptCommandDisposition::InvalidWorldMutation;
                                    break;
                            }
                        }
                    }
                }
                else if (const auto* timeCommand = std::get_if<ServerScriptSetWorldTimeCommand>(&queued.payload()))
                {
                    if (!world)
                        disposition = ServerScriptCommandDisposition::InvalidWorldMutation;
                    else
                    {
                        const auto& base = prepared.mWorld ? *prepared.mWorld : *world;
                        auto changed = setCanonicalWorldTime(
                            base, timeCommand->expectedRevision(), timeCommand->replacement(), tick);
                        if (auto* next = std::get_if<CanonicalWorldState>(&changed))
                        {
                            if (!recordChange())
                            {
                                prepared.mResult.mError = CommandBatchReductionError::StateVersionCapacityExceeded;
                                return prepared;
                            }
                            if (!prepared.mBaseWorld)
                                prepared.mBaseWorld = *world;
                            prepared.mWorld = std::move(*next);
                            disposition = ServerScriptCommandDisposition::Applied;
                        }
                        else if (std::get<CanonicalWorldMutationError>(changed)
                            == CanonicalWorldMutationError::RevisionMismatch)
                            disposition = ServerScriptCommandDisposition::WorldTimeRevisionMismatch;
                    }
                }
                else if (const auto* questCommand = std::get_if<ServerScriptSetQuestStageCommand>(&queued.payload()))
                {
                    if (std::ranges::none_of(
                            players, [&](const auto& value) { return value.playerId() == questCommand->player(); }))
                        disposition = ServerScriptCommandDisposition::UnknownPlayer;
                    else if (!world)
                        disposition = ServerScriptCommandDisposition::UnknownQuest;
                    else
                    {
                        const auto& base = prepared.mWorld ? *prepared.mWorld : *world;
                        auto changed = setCanonicalQuestStage(base, questCommand->player(), questCommand->quest(),
                            questCommand->expectedRevision(), questCommand->stage(), tick);
                        if (auto* next = std::get_if<CanonicalWorldState>(&changed))
                        {
                            disposition = ServerScriptCommandDisposition::Applied;
                            if (*next != base)
                            {
                                if (!recordChange())
                                {
                                    prepared.mResult.mError = CommandBatchReductionError::StateVersionCapacityExceeded;
                                    return prepared;
                                }
                                if (!prepared.mBaseWorld)
                                    prepared.mBaseWorld = *world;
                                prepared.mWorld = std::move(*next);
                            }
                        }
                        else
                        {
                            switch (std::get<CanonicalWorldMutationError>(changed))
                            {
                                case CanonicalWorldMutationError::UnknownQuest:
                                    disposition = ServerScriptCommandDisposition::UnknownQuest;
                                    break;
                                case CanonicalWorldMutationError::UnknownQuestStage:
                                    disposition = ServerScriptCommandDisposition::UnknownQuestStage;
                                    break;
                                case CanonicalWorldMutationError::QuestRevisionMismatch:
                                    disposition = ServerScriptCommandDisposition::QuestRevisionMismatch;
                                    break;
                                default:
                                    disposition = ServerScriptCommandDisposition::InvalidWorldMutation;
                                    break;
                            }
                        }
                    }
                }
                else if (const auto* journalCommand
                    = std::get_if<ServerScriptAddJournalEntryCommand>(&queued.payload()))
                {
                    if (std::ranges::none_of(
                            players, [&](const auto& value) { return value.playerId() == journalCommand->player(); }))
                        disposition = ServerScriptCommandDisposition::UnknownPlayer;
                    else if (!world)
                        disposition = ServerScriptCommandDisposition::UnknownJournalEntry;
                    else
                    {
                        const auto& base = prepared.mWorld ? *prepared.mWorld : *world;
                        auto changed = addCanonicalJournalEntry(base, journalCommand->player(), journalCommand->quest(),
                            journalCommand->expectedRevision(), journalCommand->entry(), tick);
                        if (auto* next = std::get_if<CanonicalWorldState>(&changed))
                        {
                            disposition = ServerScriptCommandDisposition::Applied;
                            if (*next != base)
                            {
                                if (!recordChange())
                                {
                                    prepared.mResult.mError = CommandBatchReductionError::StateVersionCapacityExceeded;
                                    return prepared;
                                }
                                if (!prepared.mBaseWorld)
                                    prepared.mBaseWorld = *world;
                                prepared.mWorld = std::move(*next);
                            }
                        }
                        else
                        {
                            switch (std::get<CanonicalWorldMutationError>(changed))
                            {
                                case CanonicalWorldMutationError::UnknownQuest:
                                    disposition = ServerScriptCommandDisposition::UnknownQuest;
                                    break;
                                case CanonicalWorldMutationError::UnknownJournalEntry:
                                    disposition = ServerScriptCommandDisposition::UnknownJournalEntry;
                                    break;
                                case CanonicalWorldMutationError::JournalEntryQuestMismatch:
                                    disposition = ServerScriptCommandDisposition::JournalEntryQuestMismatch;
                                    break;
                                case CanonicalWorldMutationError::JournalRevisionMismatch:
                                    disposition = ServerScriptCommandDisposition::JournalRevisionMismatch;
                                    break;
                                case CanonicalWorldMutationError::DuplicateJournalEntry:
                                    disposition = ServerScriptCommandDisposition::JournalEntryAlreadyPresent;
                                    break;
                                default:
                                    disposition = ServerScriptCommandDisposition::InvalidWorldMutation;
                                    break;
                            }
                        }
                    }
                }
                else if (const auto* factionCommand = std::get_if<ServerScriptSetFactionRankCommand>(&queued.payload()))
                {
                    if (std::ranges::none_of(
                            players, [&](const auto& value) { return value.playerId() == factionCommand->player(); }))
                        disposition = ServerScriptCommandDisposition::UnknownPlayer;
                    else if (!world)
                        disposition = ServerScriptCommandDisposition::UnknownFaction;
                    else
                    {
                        const auto& base = prepared.mWorld ? *prepared.mWorld : *world;
                        auto changed
                            = setCanonicalFactionRank(base, factionCommand->player(), factionCommand->faction(),
                                factionCommand->expectedRevision(), factionCommand->rank(), tick);
                        if (auto* next = std::get_if<CanonicalWorldState>(&changed))
                        {
                            disposition = ServerScriptCommandDisposition::Applied;
                            if (*next != base)
                            {
                                if (!recordChange())
                                {
                                    prepared.mResult.mError = CommandBatchReductionError::StateVersionCapacityExceeded;
                                    return prepared;
                                }
                                if (!prepared.mBaseWorld)
                                    prepared.mBaseWorld = *world;
                                prepared.mWorld = std::move(*next);
                            }
                        }
                        else
                        {
                            switch (std::get<CanonicalWorldMutationError>(changed))
                            {
                                case CanonicalWorldMutationError::UnknownFaction:
                                    disposition = ServerScriptCommandDisposition::UnknownFaction;
                                    break;
                                case CanonicalWorldMutationError::UnknownFactionRank:
                                    disposition = ServerScriptCommandDisposition::UnknownFactionRank;
                                    break;
                                case CanonicalWorldMutationError::FactionMembershipRevisionMismatch:
                                    disposition = ServerScriptCommandDisposition::FactionMembershipRevisionMismatch;
                                    break;
                                default:
                                    disposition = ServerScriptCommandDisposition::InvalidWorldMutation;
                                    break;
                            }
                        }
                    }
                }
                else if (const auto* reputationCommand
                    = std::get_if<ServerScriptSetReputationCommand>(&queued.payload()))
                {
                    if (std::ranges::none_of(players,
                            [&](const auto& value) { return value.playerId() == reputationCommand->player(); }))
                        disposition = ServerScriptCommandDisposition::UnknownPlayer;
                    else if (!world)
                        disposition = ServerScriptCommandDisposition::UnknownFaction;
                    else
                    {
                        const auto& base = prepared.mWorld ? *prepared.mWorld : *world;
                        auto changed = setCanonicalFactionReputation(base, reputationCommand->player(),
                            reputationCommand->faction(), reputationCommand->expectedRevision(),
                            reputationCommand->reputation(), tick);
                        if (auto* next = std::get_if<CanonicalWorldState>(&changed))
                        {
                            disposition = ServerScriptCommandDisposition::Applied;
                            if (*next != base)
                            {
                                if (!recordChange())
                                {
                                    prepared.mResult.mError = CommandBatchReductionError::StateVersionCapacityExceeded;
                                    return prepared;
                                }
                                if (!prepared.mBaseWorld)
                                    prepared.mBaseWorld = *world;
                                prepared.mWorld = std::move(*next);
                            }
                        }
                        else if (std::get<CanonicalWorldMutationError>(changed)
                            == CanonicalWorldMutationError::UnknownFaction)
                            disposition = ServerScriptCommandDisposition::UnknownFaction;
                        else if (std::get<CanonicalWorldMutationError>(changed)
                            == CanonicalWorldMutationError::FactionReputationRevisionMismatch)
                            disposition = ServerScriptCommandDisposition::FactionReputationRevisionMismatch;
                    }
                }
                else if (const auto* weatherCommand = std::get_if<ServerScriptSetWeatherCommand>(&queued.payload()))
                {
                    if (!world)
                        disposition = ServerScriptCommandDisposition::UnknownWeatherRegion;
                    else
                    {
                        const auto& base = prepared.mWorld ? *prepared.mWorld : *world;
                        auto changed = setCanonicalWeather(base, weatherCommand->region(),
                            weatherCommand->expectedRevision(), weatherCommand->target(), tick);
                        if (auto* next = std::get_if<CanonicalWorldState>(&changed))
                        {
                            disposition = ServerScriptCommandDisposition::Applied;
                            if (*next != base)
                            {
                                if (!recordChange())
                                {
                                    prepared.mResult.mError = CommandBatchReductionError::StateVersionCapacityExceeded;
                                    return prepared;
                                }
                                if (!prepared.mBaseWorld)
                                    prepared.mBaseWorld = *world;
                                const auto* weather = next->findWeather(weatherCommand->region());
                                if (!weather)
                                {
                                    prepared.mResult.mError = CommandBatchReductionError::CandidateStateInvalid;
                                    return prepared;
                                }
                                prepared.mPublication->mWeatherChanges.push_back(
                                    { prepared.mStateVersion, tick, *weather });
                                prepared.mWorld = std::move(*next);
                            }
                        }
                        else
                        {
                            switch (std::get<CanonicalWorldMutationError>(changed))
                            {
                                case CanonicalWorldMutationError::UnknownWeatherRegion:
                                    disposition = ServerScriptCommandDisposition::UnknownWeatherRegion;
                                    break;
                                case CanonicalWorldMutationError::UnknownWeather:
                                    disposition = ServerScriptCommandDisposition::UnknownWeather;
                                    break;
                                case CanonicalWorldMutationError::WeatherIneligible:
                                    disposition = ServerScriptCommandDisposition::WeatherIneligible;
                                    break;
                                case CanonicalWorldMutationError::WeatherRevisionMismatch:
                                    disposition = ServerScriptCommandDisposition::WeatherRevisionMismatch;
                                    break;
                                default:
                                    disposition = ServerScriptCommandDisposition::InvalidWorldMutation;
                                    break;
                            }
                        }
                    }
                }
                else if (const auto* persistent
                    = std::get_if<ServerScriptCompareAndSetPersistentCommand>(&queued.payload()))
                {
                    if (!scriptState || !scriptStateCatalog)
                        disposition = ServerScriptCommandDisposition::UnknownPersistentVariable;
                    else
                    {
                        const auto& base = prepared.mScriptState ? *prepared.mScriptState : *scriptState;
                        auto changed = compareAndSetCanonicalScriptVariable(base, *scriptStateCatalog,
                            queued.order().packageId(), persistent->id(), persistent->expectedRevision(),
                            persistent->value(), tick);
                        if (auto* next = std::get_if<CanonicalScriptState>(&changed))
                        {
                            disposition = ServerScriptCommandDisposition::Applied;
                            if (*next != base)
                            {
                                if (!recordChange())
                                {
                                    prepared.mResult.mError = CommandBatchReductionError::StateVersionCapacityExceeded;
                                    return prepared;
                                }
                                if (!prepared.mBaseScriptState)
                                    prepared.mBaseScriptState = *scriptState;
                                prepared.mScriptState = std::move(*next);
                            }
                        }
                        else
                        {
                            switch (std::get<CanonicalScriptStateMutationError>(changed))
                            {
                                case CanonicalScriptStateMutationError::UnknownVariable:
                                    disposition = ServerScriptCommandDisposition::UnknownPersistentVariable;
                                    break;
                                case CanonicalScriptStateMutationError::TypeMismatch:
                                    disposition = ServerScriptCommandDisposition::PersistentVariableTypeMismatch;
                                    break;
                                case CanonicalScriptStateMutationError::RevisionMismatch:
                                    disposition = ServerScriptCommandDisposition::PersistentVariableRevisionMismatch;
                                    break;
                                case CanonicalScriptStateMutationError::RevisionExhausted:
                                    disposition = ServerScriptCommandDisposition::PersistentVariableRevisionExhausted;
                                    break;
                                case CanonicalScriptStateMutationError::TickRegression:
                                    disposition = ServerScriptCommandDisposition::PersistentVariableTickRegression;
                                    break;
                                case CanonicalScriptStateMutationError::InvalidValue:
                                    disposition = ServerScriptCommandDisposition::InvalidPersistentVariableValue;
                                    break;
                            }
                        }
                    }
                }
                prepared.mResult.mScriptDispositions.emplace_back(queued.order(), disposition);
            }
            if (stateChanged)
            {
                auto candidate = createCanonicalServerState(players, prepared.mState->activeSessions());
                auto* state = std::get_if<CanonicalServerState>(&candidate);
                if (!state)
                {
                    prepared.mResult.mError = CommandBatchReductionError::CandidateStateInvalid;
                    return prepared;
                }
                prepared.mState = std::make_shared<CanonicalServerState>(std::move(*state));
                prepared.mCheckpointTick = tick;
            }
            for (const auto& record : prepared.mResult.mScriptDispositions)
            {
                const auto value = record.order();
                DurableCommandOrder order;
                order.source = DurableCommandSource::Script;
                order.fields = { value.eligibleTick().value(), value.publicationOrdinal(), value.eventOrdinal(),
                    value.packageLoadOrder(), value.packageId(), value.packageVersion(), value.apiVersion(),
                    value.callbackOrder(), value.commandOrdinal() };
                order.disposition = static_cast<std::uint8_t>(record.disposition());
                prepared.mDurableCommands.push_back(order);
            }
        }
        catch (...)
        {
            prepared.mResult.mError = CommandBatchReductionError::CandidateStateInvalid;
        }
        return prepared;
    }

    CanonicalCommandReducer::PreparedBatch CanonicalCommandReducer::prepareTick(const ServerTickCommandBatch& batch)
    {
        return prepareTickState(prepare(batch), batch);
    }

    CanonicalCommandReducer::PreparedBatch CanonicalCommandReducer::prepareTick(const ServerTickCommandBatch& batch,
        const CanonicalInteractiveObjectWorld& objects, const InteractiveObjectCatalog& catalog)
    {
        return prepareTickState(prepare(batch, objects, catalog), batch);
    }

    CanonicalCommandReducer::PreparedBatch CanonicalCommandReducer::prepareTick(const ServerTickCommandBatch& batch,
        const CanonicalInventoryWorld& inventory, const ItemPrototypeCatalog& catalog)
    {
        return prepareTickState(prepare(batch, inventory, catalog), batch);
    }

    CanonicalCommandReducer::PreparedBatch CanonicalCommandReducer::prepareTick(const ServerTickCommandBatch& batch,
        const CanonicalInteractiveObjectWorld& objects, const InteractiveObjectCatalog& objectCatalog,
        const CanonicalInventoryWorld& inventory, const ItemPrototypeCatalog& itemCatalog)
    {
        return prepareTickState(prepare(batch, objects, objectCatalog, inventory, itemCatalog), batch);
    }

    CanonicalCommandReducer::PreparedBatch CanonicalCommandReducer::prepareTick(
        const ServerTickCommandBatch& batch, CanonicalCommandWorlds worlds)
    {
        return prepareTickState(
            prepareCommands(batch, worlds.interactiveObjects, worlds.interactiveObjectCatalog, worlds.inventory,
                worlds.itemCatalog, worlds.combat, worlds.actors, worlds.meleeWeapons, worlds.meleeSettings,
                worlds.meleePolicy, worlds.meleeContact, worlds.directMagic, worlds.securitySettings, worlds.world),
            batch);
    }

    CanonicalCommandReducer::PreparedBatch CanonicalCommandReducer::prepareTick(const ServerTickCommandBatch& batch,
        CanonicalCommandWorlds worlds, std::span<const QueuedServerScriptCommand> scriptCommands)
    {
        auto prepared
            = prepareCommands(batch, worlds.interactiveObjects, worlds.interactiveObjectCatalog, worlds.inventory,
                worlds.itemCatalog, worlds.combat, worlds.actors, worlds.meleeWeapons, worlds.meleeSettings,
                worlds.meleePolicy, worlds.meleeContact, worlds.directMagic, worlds.securitySettings, worlds.world);
        return prepareTickState(prepareScriptCommands(std::move(prepared), batch, scriptCommands, worlds.world,
                                    worlds.globalCatalog, worlds.scriptState, worlds.scriptStateCatalog),
            batch);
    }

    bool CanonicalCommandReducer::stageNativeDoorStep(PreparedBatch& prepared, ServerTick tick, float seconds,
        std::optional<WaitRestRequest> waitRest, std::span<const ServerCommandProposal> playerControls) noexcept
    try
    {
        if (!prepared.result() || prepared.mBaseVersion != mStateVersion) return false;
        // The native authority composes continuous simulation with the ordered
        // command candidate before one durability callback and publication.
        if (!mNativeInventory) return true;
        const bool hadCommand = static_cast<bool>(prepared.mNativeInventory);
        if (playerControls.size() > MaximumCanonicalPlayerEntities
            || (!playerControls.empty() && !prepared.mPlayerMovementCommands.empty())) return false;
        auto door = mNativeInventory->prepareNativePlayerTick(*prepared.mState, tick, seconds,
            std::move(prepared.mNativeInventory), prepared.mWorld ? &*prepared.mWorld : mDurableWorld, waitRest,
            playerControls.empty() ? std::span<const ServerCommandProposal>(prepared.mPlayerMovementCommands) : playerControls);
        if (!door) return !mNativeInventory->ownsPlayerPhysics();
        const auto motions = door->playerMotions();
        if (!motions.empty())
        {
            auto players = std::vector(prepared.mState->players().begin(), prepared.mState->players().end());
            if (motions.size() > players.size()) return false;
            std::vector<PlayerId> seen;
            for (const auto& motion : motions)
            {
                if (std::ranges::find(seen, motion.player) != seen.end()) return false;
                seen.push_back(motion.player);
                auto found = std::ranges::find(players, motion.player, &CanonicalPlayerEntityState::playerId);
                if (found == players.end() || !mContentManifest.contains(motion.root.cell())) return false;
                const bool sameCellOrExterior = found->transform().cell() == motion.root.cell()
                    || sameExteriorWorldspace(found->transform().cell(), motion.root.cell());
                const auto epoch = sameCellOrExterior
                    ? std::optional(found->authorityEpoch()) : found->authorityEpoch().next();
                const auto version = prepared.mStateVersion.next();
                const auto advanced = advanceCanonicalSpatialState(*found, tick, motion.root, motion.velocity, motion.mode);
                const auto* value = std::get_if<CanonicalPlayerEntityState>(&advanced);
                if (!epoch || !version || !value) return false;
                *found = CanonicalPlayerEntityState(value->playerId(), value->entityId(), value->appearanceId(),
                    value->transform(), value->linearVelocity(), value->entityRevision(), *epoch, tick, value->locomotionMode());
                prepared.mStateVersion = *version;
                prepared.mPublication->mSpatialTicks.push_back({*version, tick, *found});
            }
            auto state = createCanonicalServerState(players, prepared.mState->activeSessions());
            if (!std::holds_alternative<CanonicalServerState>(state)) return false;
            prepared.mState = std::make_shared<CanonicalServerState>(std::get<CanonicalServerState>(std::move(state)));
        }
        const auto destinations = door->playerRelocations();
        if (!destinations.empty())
        {
            std::vector<CanonicalPlayerEntityState> players(
                prepared.mState->players().begin(), prepared.mState->players().end());
            if (destinations.size() > players.size()) return false;
            std::vector<CanonicalSpatialTickRecord> relocations;
            auto version = prepared.mStateVersion;
            for (const auto& [id, destination] : destinations)
            {
                if (std::ranges::any_of(relocations,
                        [id](const auto& previous) { return previous.player.playerId() == id; })) return false;
                const auto found = std::ranges::find(players, id, &CanonicalPlayerEntityState::playerId);
                if (found == players.end() || !mContentManifest.contains(destination.cell())) return false;
                const auto epoch = found->authorityEpoch().next();
                const auto nextVersion = version.next();
                const auto advanced = advanceCanonicalSpatialState(*found, tick, destination,
                    LinearVelocity3(0, 0, 0), LocomotionMode::Walk);
                const auto* value = std::get_if<CanonicalPlayerEntityState>(&advanced);
                if (!epoch || !nextVersion || !value) return false;
                *found = CanonicalPlayerEntityState(value->playerId(), value->entityId(),
                    value->appearanceId(), value->transform(), value->linearVelocity(),
                    value->entityRevision(), *epoch, tick, value->locomotionMode());
                version = *nextVersion;
                relocations.push_back({version, tick, *found});
            }
            auto candidate = createCanonicalServerState(players, prepared.mState->activeSessions());
            const auto* state = std::get_if<CanonicalServerState>(&candidate);
            if (!state) return false;
            prepared.mState = std::make_shared<CanonicalServerState>(*state);
            prepared.mStateVersion = version;
            prepared.mPublication->mSpatialTicks.insert(prepared.mPublication->mSpatialTicks.end(),
                relocations.begin(), relocations.end());
        }
        if (hadCommand)
        {
            prepared.mNativeInventory = std::move(door);
            return true;
        }
        const auto version = destinations.empty()
            ? prepared.mStateVersion.next() : std::optional(prepared.mStateVersion);
        const auto revision = prepared.mCanonicalRevision.next();
        if (!version || !revision) return false;
        prepared.mNativeInventory = std::move(door);
        prepared.mStateVersion = *version;
        prepared.mCanonicalRevision = *revision;
        return true;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "native tick rejected: %.256s\n", error.what());
        return false;
    }
    catch (...) { return false; }

    bool CanonicalCommandReducer::stageSimulationCandidates(PreparedBatch& prepared,
        const CanonicalInventoryWorld* baseInventory, std::optional<CanonicalInventoryWorld> inventory,
        const CanonicalCombatWorld* baseCombat, std::optional<CanonicalCombatWorld> combat,
        const CanonicalActorWorld* baseActors, std::optional<CanonicalActorWorld> actors,
        const CanonicalWorldState* baseWorld, std::optional<CanonicalWorldState> world) noexcept
    try
    {
        if ((mNativeInventory && (inventory || mNativeInventory->inventoryImage().empty()))
            || prepared.mBaseVersion != mStateVersion || prepared.mBaseCanonicalRevision != mCanonicalRevision)
            return false;
        if (inventory)
        {
            if (!baseInventory)
                return false;
            if (!prepared.mBaseInventory)
                prepared.mBaseInventory = *baseInventory;
            prepared.mInventory = std::move(*inventory);
        }
        if (combat)
        {
            if (!baseCombat)
                return false;
            if (!prepared.mBaseCombat)
                prepared.mBaseCombat = *baseCombat;
            prepared.mCombat = std::move(*combat);
        }
        if (actors)
        {
            if (!baseActors)
                return false;
            prepared.mBaseActors = *baseActors;
            prepared.mActors = std::move(*actors);
        }
        if (world)
        {
            if (!baseWorld)
                return false;
            const CanonicalWorldState* priorWorld = prepared.mWorld ? &*prepared.mWorld : baseWorld;
            std::size_t weatherChanges = 0;
            if (priorWorld->weather() && world->weather())
            {
                if (priorWorld->weather()->regions.size() != world->weather()->regions.size())
                    return false;
                for (std::size_t index = 0; index < world->weather()->regions.size(); ++index)
                    if (priorWorld->weather()->regions[index].revision != world->weather()->regions[index].revision)
                        ++weatherChanges;
            }
            else if (priorWorld->weather().has_value() != world->weather().has_value())
                return false;
            if (!canReserveCanonicalStateVersions(prepared.mStateVersion, weatherChanges))
                return false;
            if (!prepared.mBaseWorld)
                prepared.mBaseWorld = *baseWorld;
            else if (*prepared.mBaseWorld != *baseWorld)
                return false;
            if (world->weather())
            {
                for (std::size_t index = 0; index < world->weather()->regions.size(); ++index)
                {
                    if (priorWorld->weather()->regions[index].revision == world->weather()->regions[index].revision)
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
                        world->weather()->regions[index].lastChangeTick, world->weather()->regions[index] });
                }
            }
            prepared.mWorld = std::move(*world);
        }
        return true;
    }
    catch (...)
    {
        return false;
    }

    bool CanonicalCommandReducer::commitPrepared(PreparedBatch&& prepared, CanonicalInteractiveObjectWorld* objects,
        CanonicalInventoryWorld* inventory, CanonicalCombatWorld* combat, CanonicalActorWorld* actors,
        CanonicalWorldState* world, CanonicalScriptState* scriptState)
    {
        if ((mNativeInventory && (inventory || mNativeInventory->inventoryImage().empty()))
            || prepared.mBaseVersion != mStateVersion || prepared.mBaseCanonicalRevision != mCanonicalRevision
            || !prepared.mState || !prepared.mPublication || (prepared.mInteractiveObjects && objects == nullptr)
            || (prepared.mBaseInteractiveObjects && (!objects || *objects != *prepared.mBaseInteractiveObjects))
            || (prepared.mInventory && inventory == nullptr)
            || (prepared.mBaseInventory && (!inventory || *inventory != *prepared.mBaseInventory))
            || (prepared.mCombat && combat == nullptr)
            || (prepared.mBaseCombat && (!combat || *combat != *prepared.mBaseCombat))
            || (prepared.mActors && actors == nullptr)
            || (prepared.mBaseActors && (!actors || *actors != *prepared.mBaseActors))
            || (prepared.mWorld && world == nullptr)
            || (prepared.mBaseWorld && (!world || *world != *prepared.mBaseWorld))
            || (prepared.mScriptState && scriptState == nullptr)
            || (prepared.mBaseScriptState && (!scriptState || *scriptState != *prepared.mBaseScriptState)))
            return false;
        prepared.mPublication->mStateVersion = prepared.mStateVersion;
        prepared.mPublication->mCheckpointTick = prepared.mCheckpointTick;
        prepared.mPublication->mState = prepared.mState;
        prepared.mPublication->mChecksum
            = canonicalStateChecksumV2(prepared.mStateVersion, prepared.mCheckpointTick, *prepared.mState);
        if (mDurability)
        {
            const NativeInventoryCommit persist = [&](std::span<const std::byte> image) noexcept {
                return mDurability->commit(prepared.mPublication, prepared.mCanonicalRevision,
                    prepared.mDurableCommands, prepared.mInventory ? &*prepared.mInventory : mDurableInventory,
                    prepared.mCombat ? &*prepared.mCombat : mDurableCombat,
                    prepared.mInteractiveObjects ? &*prepared.mInteractiveObjects : mDurableObjects,
                    prepared.mActors ? &*prepared.mActors : mDurableActors,
                    prepared.mWorld ? &*prepared.mWorld : mDurableWorld,
                    prepared.mScriptState ? &*prepared.mScriptState : mDurableScriptState, image);
            };
            prepared.mResult.mDurabilityResult = prepared.mNativeInventory
                ? prepared.mNativeInventory->commit(persist)
                : persist(mNativeInventory ? mNativeInventory->inventoryImage() : std::span<const std::byte>{});
            if (prepared.mResult.mDurabilityResult != CanonicalDurabilityResult::Committed)
                return false;
        }
        mState = std::move(prepared.mState);
        if (prepared.mInteractiveObjects)
            *objects = std::move(*prepared.mInteractiveObjects);
        if (prepared.mInventory)
            *inventory = std::move(*prepared.mInventory);
        if (prepared.mCombat)
            *combat = std::move(*prepared.mCombat);
        if (prepared.mActors)
            *actors = std::move(*prepared.mActors);
        if (prepared.mWorld)
            *world = std::move(*prepared.mWorld);
        if (prepared.mScriptState)
            *scriptState = std::move(*prepared.mScriptState);
        mStateVersion = prepared.mStateVersion;
        mCanonicalRevision = prepared.mCanonicalRevision;
        mCheckpointTick = prepared.mCheckpointTick;
        mClientAuthoritativePlayers = std::move(prepared.mClientAuthoritativePlayers);
        for (const auto& record : prepared.mResult.mDispositions)
            observe(record.disposition(), mCheckpointTick);
        if (prepared.mResult.mError != CommandBatchReductionError::None)
            observe(prepared.mResult.mError, mCheckpointTick, prepared.mResult.mDispositions.size());
        prepared.mResult.mSinkDeliveryReport = publish(std::move(prepared.mPublication));
        return true;
    }

    bool CanonicalCommandReducer::commit(PreparedBatch&& prepared)
    {
        return commitPrepared(std::move(prepared), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    }

    bool CanonicalCommandReducer::commit(PreparedBatch&& prepared, CanonicalInteractiveObjectWorld& objects)
    {
        return commitPrepared(std::move(prepared), &objects, nullptr, nullptr, nullptr, nullptr, nullptr);
    }

    bool CanonicalCommandReducer::commit(PreparedBatch&& prepared, CanonicalInventoryWorld& inventory)
    {
        return commitPrepared(std::move(prepared), nullptr, &inventory, nullptr, nullptr, nullptr, nullptr);
    }

    bool CanonicalCommandReducer::commit(
        PreparedBatch&& prepared, CanonicalInteractiveObjectWorld& objects, CanonicalInventoryWorld& inventory)
    {
        return commitPrepared(std::move(prepared), &objects, &inventory, nullptr, nullptr, nullptr, nullptr);
    }

    bool CanonicalCommandReducer::commit(PreparedBatch&& prepared, CanonicalCommandWorlds worlds)
    {
        return commitPrepared(std::move(prepared), worlds.interactiveObjects, worlds.inventory, worlds.combat,
            worlds.actors, worlds.world, worlds.scriptState);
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
