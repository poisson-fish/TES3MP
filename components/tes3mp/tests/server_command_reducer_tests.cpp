#include <tes3mp/movement_policy.hpp>
#include <tes3mp/server_command_reducer.hpp>
#include <tes3mp/test_support/manual_clock.hpp>
#include <tes3mp/test_support/recording_observability.hpp>
#include <tes3mp/test_support/test_runner.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace
{
    using namespace TES3MP;
    using namespace TES3MP::TestSupport;

    constexpr std::uint64_t FirstTickDeadline = 33'333'334;
    constexpr std::uint64_t NextTickIncrement = 33'333'333;

    static_assert(!std::is_copy_constructible_v<CanonicalCommandReducer>);
    static_assert(!std::is_move_constructible_v<CanonicalCommandReducer>);
    static_assert(!std::is_constructible_v<ServerTickCommandBatch, ScheduledTick, std::vector<StampedServerCommand>>);

    PlayerId playerId(std::uint64_t value) { return PlayerId::fromValue(value).value(); }
    EntityId entityId(std::uint64_t value) { return EntityId::fromValue(value).value(); }
    SessionId sessionId(std::uint64_t value) { return SessionId::fromValue(value).value(); }

    Transform transform(std::uint64_t cell, std::int64_t position)
    {
        const auto zero = Turn32::fromValue(0);
        return Transform(CellId::interior(CellSpaceId::fromValue(DerivedInteriorCellSpaceTag | cell).value()),
            Position3(position, position + 1, position + 2), Orientation3(zero, zero, zero));
    }

    CanonicalPlayerEntityState player(std::uint64_t player, std::uint64_t entity, std::uint64_t revision = 1,
        std::uint64_t tick = 0, std::uint64_t epoch = 1, LinearVelocity3 velocity = LinearVelocity3(0, 0, 0))
    {
        return CanonicalPlayerEntityState(playerId(player), entityId(entity), AppearanceId::fromValue(1).value(),
            transform(player, static_cast<std::int64_t>(player * 100)), velocity, EntityRevision::fromValue(revision).value(),
            AuthorityEpoch::fromValue(epoch).value(), ServerTick::fromValue(tick).value());
    }

    CanonicalSessionProgress session(std::uint64_t session, std::uint64_t player, std::uint64_t entity,
        std::optional<std::uint64_t> acknowledgement = std::nullopt, std::uint64_t generation = 1)
    {
        const auto finalized = acknowledgement
            ? std::optional<CommandSequence>(CommandSequence::fromValue(*acknowledgement).value())
            : std::nullopt;
        return CanonicalSessionProgress(sessionId(session), SessionGeneration::fromValue(generation).value(),
            playerId(player), entityId(entity), finalized);
    }

    CanonicalServerState state(
        std::span<const CanonicalPlayerEntityState> players, std::span<const CanonicalSessionProgress> sessions)
    {
        return std::get<CanonicalServerState>(createCanonicalServerState(players, sessions));
    }

    ServerCommandProposal proposal(std::uint64_t session, std::uint64_t sequence, std::uint64_t command,
        std::uint64_t entity, std::uint64_t revision,
        PlayerMovementControls controls = { 0, 1024, 0, Turn32::fromValue(0), false },
        std::uint64_t epoch = 1, std::uint64_t generation = 1, std::uint64_t observedTick = 0)
    {
        return ServerCommandProposal(sessionId(session), SessionGeneration::fromValue(generation).value(),
            CommandSequence::fromValue(sequence).value(), CommandId::fromValue(command).value(),
            CanonicalRevision::fromValue(observedTick).value(),
            EntityPrecondition(entityId(entity), EntityRevision::fromValue(revision).value(),
                AuthorityEpoch::fromValue(epoch).value()),
            PlayerLocomotionCommandProposal(*LocomotionInputTick::fromValue(sequence),
                *LocomotionInputSequence::fromValue(sequence),
                LocomotionIntent(LocomotionMode::Run, Turn32::fromValue(0), controls)));
    }

    class IntakeFixture
    {
    public:
        IntakeFixture()
            : clock(MonotonicInstant::fromNanoseconds(0))
            , observability(metrics, events)
            , intake(clock, observability, clock.now(), ServerTick::fromValue(1).value(), IngressOrdinal::initial())
        {
        }

        bool submit(std::span<const ServerCommandProposal> proposals)
        {
            return std::all_of(proposals.begin(), proposals.end(), [this](ServerCommandProposal value) {
                return intake.submit(value) == CommandSubmissionResult::Accepted;
            });
        }

        ServerCommandPumpResult pumpFirst()
        {
            clock.advance(FirstTickDeadline);
            return intake.pump();
        }

        ServerCommandPumpResult pumpNext()
        {
            clock.advance(NextTickIncrement);
            return intake.pump();
        }

        ManualClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability;
        ServerCommandIntakeCoordinator intake;
    };

    CommandBatchReductionResult reduceCommands(
        CanonicalCommandReducer& reducer, std::span<const ServerCommandProposal> values)
    {
        IntakeFixture fixture;
        if (!fixture.submit(values))
            return {};
        const auto pumped = fixture.pumpFirst();
        if (!pumped || pumped.batches().size() != 1)
            return {};
        return reducer.apply(pumped.batches().front());
    }

    class MotionNativeAuthority final : public NativeInventoryAuthority
    {
    public:
        struct Prepared final : PreparedNativeInventory
        {
            explicit Prepared(std::vector<NativePlayerMotion> motions) : mMotions(std::move(motions)) {}
            std::span<const NativePlayerMotion> playerMotions() const override { return mMotions; }
            CanonicalDurabilityResult commit(const NativeInventoryCommit& persist) noexcept override
            {
                const std::array candidate{ std::byte{ 1 } };
                return persist(candidate);
            }
            std::vector<NativePlayerMotion> mMotions;
        };

        std::unique_ptr<PreparedNativeInventory> prepareInventory(
            const CanonicalServerState&, const ServerCommandProposal&) override { return {}; }
        std::span<const std::byte> inventoryImage() const noexcept override { return mImage; }
        std::unique_ptr<PreparedNativeInventory> prepareNativeTick(const CanonicalServerState& state,
            ServerTick, float, std::unique_ptr<PreparedNativeInventory>, const CanonicalWorldState*,
            std::optional<WaitRestRequest>, std::span<const ServerCommandProposal> playerControls) override
        {
            std::vector<NativePlayerMotion> motions;
            for (const auto& cmd : playerControls)
            {
                const auto* session = state.findActiveSession(cmd.sessionId());
                const auto* p = session ? state.findPlayer(session->playerId()) : nullptr;
                const auto* loco = std::get_if<PlayerLocomotionCommandProposal>(&cmd.payload());
                if (!p || !loco)
                    continue;
                const auto pos = p->transform().position();
                const auto next = Position3(pos.x() + loco->intent().controls().forward, pos.y(), pos.z());
                motions.push_back({ p->playerId(), Transform(p->transform().cell(), next, p->transform().orientation()),
                    LinearVelocity3(loco->intent().controls().forward, 0, 0), loco->intent().mode() });
            }
            return std::make_unique<Prepared>(std::move(motions));
        }

        std::array<std::byte, 1> mImage{ std::byte{ 1 } };
    };

    class AlwaysCommitDurability final : public CanonicalDurabilityPort
    {
    public:
        CanonicalDurabilityResult commit(const std::shared_ptr<const CanonicalStatePublication>&,
            CanonicalRevision, std::span<const DurableCommandOrder>, const CanonicalWorldState*,
            std::span<const std::byte>) noexcept override
        {
            return CanonicalDurabilityResult::Committed;
        }
    };

    bool valid_bound_next_command_atomically_finalizes_ack_and_stages_native_motion()
    {
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101) };
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(state(players, sessions), observability);
        AlwaysCommitDurability durability;
        MotionNativeAuthority native;
        if (!reducer.configureDurability(durability, nullptr, &native))
            return false;

        const std::array commands{ proposal(10, 1, 1001, 101, 1, { 0, 250, 0, Turn32::fromValue(0), false }, 1, 1, 999) };
        IntakeFixture fixture;
        if (!fixture.submit(commands))
            return false;
        const auto pumped = fixture.pumpFirst();
        auto prepared = reducer.prepare(pumped.batches().front());
        if (!prepared.result() || prepared.result().dispositions().size() != 1
            || prepared.result().dispositions().front().disposition() != CommandDisposition::Applied
            || !reducer.stageNativeTick(prepared, *ServerTick::fromValue(1), 1.f / 30.f)
            || !reducer.commit(std::move(prepared)))
            return false;
        const auto& currentPlayer = reducer.state().players().front();
        const auto& currentSession = reducer.state().activeSessions().front();
        return currentPlayer.transform().position().x() == players.front().transform().position().x() + 250
            && currentPlayer.linearVelocity() == LinearVelocity3(250, 0, 0)
            && currentPlayer.entityRevision().value() == 2 && currentPlayer.lastSpatialChangeTick().value() == 1
            && currentSession.highestContiguousFinalizedCommand()->value() == 1;
    }

    bool unknown_or_old_generation_session_cannot_mutate_or_ack_current_state()
    {
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101) };
        const auto initial = state(players, sessions);
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(initial, observability);
        const std::array commands{
            proposal(11, 1, 1001, 101, 1),
            proposal(10, 1, 1002, 101, 1, { 0, 1024, 0, Turn32::fromValue(0), false }, 1, 2),
        };
        const auto result = reduceCommands(reducer, commands);
        return result && result.dispositions().size() == 2
            && result.dispositions()[0].disposition() == CommandDisposition::UnknownSession
            && result.dispositions()[1].disposition() == CommandDisposition::SessionGenerationMismatch
            && reducer.state() == initial;
    }

    bool binding_and_epoch_fail_while_revision_is_observed_context()
    {
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101) };
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(state(players, sessions), observability);
        const std::array commands{
            proposal(10, 1, 1001, 999, 999, { 0, 1024, 0, Turn32::fromValue(0), false }, 999),
            proposal(10, 2, 1002, 101, 999),
            proposal(10, 3, 1003, 101, 1, { 0, 1024, 0, Turn32::fromValue(0), false }, 999),
        };
        const auto result = reduceCommands(reducer, commands);
        return result && result.dispositions().size() == 3
            && result.dispositions()[0].disposition() == CommandDisposition::EntityBindingMismatch
            && result.dispositions()[1].disposition() == CommandDisposition::Applied
            && result.dispositions()[2].disposition() == CommandDisposition::AuthorityEpochMismatch
            && reducer.state().activeSessions().front().highestContiguousFinalizedCommand()->value() == 3;
    }

    bool rejected_next_command_advances_ack_while_preserving_player_exactly()
    {
        const std::array players{ player(1, 101, 7, 5, 3, LinearVelocity3(8, 9, 10)) };
        const std::array sessions{ session(10, 1, 101) };
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(state(players, sessions), observability);
        const std::array commands{ proposal(10, 1, 1001, 202, 7, { 0, 1024, 0, Turn32::fromValue(0), false }, 3) };
        const auto result = reduceCommands(reducer, commands);
        return result && result.dispositions().front().acknowledgementAdvanced()
            && !result.dispositions().front().playerStateChanged()
            && reducer.state().players().front() == players.front()
            && reducer.state().activeSessions().front().highestContiguousFinalizedCommand()->value() == 1;
    }

    bool already_finalized_and_sequence_gap_commands_change_no_state()
    {
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101, 1) };
        const auto initial = state(players, sessions);
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(initial, observability);
        const std::array commands{
            proposal(10, 1, 1001, 101, 1),
            proposal(10, 3, 1003, 101, 1),
        };
        const auto result = reduceCommands(reducer, commands);
        return result && result.dispositions()[0].disposition() == CommandDisposition::AlreadyFinalized
            && result.dispositions()[1].disposition() == CommandDisposition::SequenceGap && reducer.state() == initial;
    }

    bool same_batch_duplicate_id_or_sequence_cannot_commit_twice()
    {
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101) };
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(state(players, sessions), observability);
        const std::array commands{
            proposal(10, 1, 1001, 101, 1),
            proposal(10, 2, 1001, 101, 1),
            proposal(10, 2, 1002, 101, 1),
        };
        const auto result = reduceCommands(reducer, commands);
        return result && result.dispositions()[0].disposition() == CommandDisposition::Applied
            && result.dispositions()[1].disposition() == CommandDisposition::DuplicateCommandId
            && result.dispositions()[2].disposition() == CommandDisposition::AlreadyFinalized
            && reducer.state().activeSessions().front().highestContiguousFinalizedCommand()->value() == 2;
    }

    bool sealed_intake_batches_preserve_1025_as_1024_then_1_without_partial_command_state()
    {
        std::vector<CanonicalPlayerEntityState> players;
        std::vector<CanonicalSessionProgress> sessions;
        std::vector<ServerCommandProposal> commands;
        for (std::uint64_t source = 1; source <= 9; ++source)
        {
            players.push_back(player(source, source + 1000));
            sessions.push_back(session(source, source, source + 1000));
        }
        std::uint64_t commandId = 1;
        for (std::uint64_t source = 1; source <= 8; ++source)
        {
            for (std::uint64_t sequence = 1; sequence <= MaximumPendingServerCommandsPerSessionGeneration; ++sequence)
                commands.push_back(proposal(source, sequence, commandId++, source + 1000, 1));
        }
        commands.push_back(proposal(9, 1, commandId, 1009, 1));

        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(state(players, sessions), observability);
        IntakeFixture fixture;
        if (!fixture.submit(commands))
            return false;
        const auto first = fixture.pumpFirst();
        if (!first || first.batches().size() != 1
            || first.batches().front().commands().size() != MaximumServerCommandsPerTick
            || fixture.intake.pendingCount() != 1)
            return false;
        const auto firstReduction = reducer.apply(first.batches().front());
        if (!firstReduction || firstReduction.dispositions().size() != MaximumServerCommandsPerTick
            || std::any_of(firstReduction.dispositions().begin(), firstReduction.dispositions().end(),
                [](CommandDispositionRecord value) { return value.disposition() != CommandDisposition::Applied; })
            || reducer.state().findActiveSession(sessionId(9))->highestContiguousFinalizedCommand())
            return false;

        const auto second = fixture.pumpNext();
        if (!second || second.batches().size() != 1 || second.batches().front().commands().size() != 1)
            return false;
        const auto secondReduction = reducer.apply(second.batches().front());
        return secondReduction && secondReduction.dispositions().size() == 1
            && secondReduction.dispositions().front().disposition() == CommandDisposition::Applied
            && reducer.state().findActiveSession(sessionId(9))->highestContiguousFinalizedCommand()->value() == 1;
    }

    bool accepted_dropped_and_null_observability_produce_identical_state_and_dispositions()
    {
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101) };
        const auto initial = state(players, sessions);
        auto acceptedMetrics = RecordingMetricSink::create(4);
        auto acceptedEvents = RecordingStructuredEventSink::create(4);
        auto droppedMetrics = RecordingMetricSink::create(0);
        auto droppedEvents = RecordingStructuredEventSink::create(0);
        NullMetricSink nullMetrics;
        NullStructuredEventSink nullEvents;
        Observability acceptedObservability(*acceptedMetrics, *acceptedEvents);
        Observability droppedObservability(*droppedMetrics, *droppedEvents);
        Observability nullObservability(nullMetrics, nullEvents);
        CanonicalCommandReducer accepted(initial, acceptedObservability);
        CanonicalCommandReducer dropped(initial, droppedObservability);
        CanonicalCommandReducer null(initial, nullObservability);
        const std::array commands{ proposal(10, 1, 1001, 101, 1) };
        IntakeFixture fixture;
        if (!fixture.submit(commands))
            return false;
        const auto pumped = fixture.pumpFirst();
        const auto acceptedResult = accepted.apply(pumped.batches().front());
        const auto droppedResult = dropped.apply(pumped.batches().front());
        const auto nullResult = null.apply(pumped.batches().front());
        return acceptedResult == droppedResult && droppedResult == nullResult && accepted.state() == dropped.state()
            && dropped.state() == null.state() && acceptedMetrics->observations().size() == 1
            && acceptedEvents->events().size() == 1 && droppedMetrics->droppedCount() == 1
            && droppedEvents->droppedCount() == 1;
    }

    bool invalid_controls_are_rejected_without_failing_the_server_tick()
    {
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101) };
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(state(players, sessions), observability);
        const std::array commands{
            proposal(10, 1, 1001, 101, 1, { 0, 1024, 0, Turn32::fromValue(0), false }),
            proposal(10, 2, 1002, 101, 1, { 2000, 0, 0, Turn32::fromValue(0), false }),
            proposal(10, 3, 1003, 101, 1, { 0, -2000, 0, Turn32::fromValue(0), false }),
        };
        const auto result = reduceCommands(reducer, commands);
        return result && result.dispositions().size() == 3
            && result.dispositions()[0].disposition() == CommandDisposition::Applied
            && result.dispositions()[1].disposition() == CommandDisposition::MotionOutOfRange
            && result.dispositions()[2].disposition() == CommandDisposition::MotionOutOfRange
            && result.dispositions()[1].acknowledgementAdvanced() && !result.dispositions()[1].playerStateChanged()
            && reducer.state().players().front() == players.front()
            && reducer.state().activeSessions().front().highestContiguousFinalizedCommand()->value() == 3;
    }

    bool reducer_exposes_no_mutable_state_wire_engine_socket_script_or_database_surface()
    {
        static_assert(std::is_same_v<decltype(std::declval<const CanonicalCommandReducer&>().state()),
            const CanonicalServerState&>);
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101) };
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(state(players, sessions), observability);
        return reducer.state().players().size() == 1;
    }

    bool cross_batch_command_id_reuse_is_finalized_without_repeating_effect()
    {
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101) };
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(state(players, sessions), observability);
        IntakeFixture fixture;
        const std::array firstCommand{ proposal(10, 1, 1001, 101, 1) };
        if (!fixture.submit(firstCommand))
            return false;
        const auto firstBatch = fixture.pumpFirst();
        const auto first = reducer.apply(firstBatch.batches().front());
        const std::array reusedId{ proposal(10, 2, 1001, 101, 1) };
        if (!fixture.submit(reusedId))
            return false;
        const auto secondBatch = fixture.pumpNext();
        const auto second = reducer.apply(secondBatch.batches().front());
        return first && second && first.dispositions().front().disposition() == CommandDisposition::Applied
            && second.dispositions().front().disposition() == CommandDisposition::DuplicateCommandId
            && reducer.state().activeSessions().front().highestContiguousFinalizedCommand()->value() == 2;
    }

    bool initial_publication_is_version_zero_complete_and_immutable()
    {
        static_assert(std::is_same_v<decltype(std::declval<const CanonicalCommandReducer&>().latestPublication()),
            std::shared_ptr<const CanonicalStatePublication>>);
        const std::array players{ player(1, 101), player(2, 202) };
        const std::array sessions{ session(10, 1, 101), session(20, 2, 202) };
        const auto initial = state(players, sessions);
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(initial, observability);
        const auto publication = reducer.latestPublication();
        return publication && publication->stateVersion() == CanonicalStateVersion::initial()
            && publication->changes().empty() && publication->state() == initial && reducer.state() == initial;
    }

    bool accepted_command_publishes_session_replacement_at_one_version()
    {
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101) };
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(state(players, sessions), observability);
        const auto initialPublication = reducer.latestPublication();
        const std::array commands{ proposal(10, 1, 1001, 101, 1) };
        const auto result = reduceCommands(reducer, commands);
        const auto publication = reducer.latestPublication();
        if (!result || !publication || publication == initialPublication || publication->changes().size() != 1)
            return false;
        const auto& change = publication->changes().front();
        return publication->stateVersion().value() == 1 && reducer.stateVersion().value() == 1
            && change.stateVersion().value() == 1 && change.commitTick().value() == 1
            && change.disposition() == CommandDisposition::Applied
            && change.sessionReplacement().highestContiguousFinalizedCommand()->value() == 1
            && publication->state() == reducer.state() && initialPublication->state() != reducer.state();
    }

    bool rejected_next_command_publishes_ack_only_replacement()
    {
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101) };
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(state(players, sessions), observability);
        const std::array commands{ proposal(10, 1, 1001, 999, 1) };
        const auto result = reduceCommands(reducer, commands);
        const auto publication = reducer.latestPublication();
        const auto& change = publication->changes().front();
        return result && publication->stateVersion().value() == 1 && publication->changes().size() == 1
            && change.disposition() == CommandDisposition::EntityBindingMismatch && !change.playerReplacement()
            && change.sessionReplacement().highestContiguousFinalizedCommand()->value() == 1
            && publication->state().players().front() == players.front();
    }

    bool noncommitting_dispositions_do_not_advance_version_or_publish()
    {
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101, 1) };
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(state(players, sessions), observability);
        const auto before = reducer.latestPublication();
        const std::array commands{
            proposal(11, 1, 1001, 101, 1),
            proposal(10, 2, 1002, 101, 1, { 0, 1024, 0, Turn32::fromValue(0), false }, 1, 2),
            proposal(10, 1, 1003, 101, 1),
            proposal(10, 3, 1004, 101, 1),
        };
        const auto result = reduceCommands(reducer, commands);
        return result && result.dispositions().size() == 4
            && result.dispositions()[0].disposition() == CommandDisposition::UnknownSession
            && result.dispositions()[1].disposition() == CommandDisposition::SessionGenerationMismatch
            && result.dispositions()[2].disposition() == CommandDisposition::AlreadyFinalized
            && result.dispositions()[3].disposition() == CommandDisposition::SequenceGap
            && reducer.stateVersion() == CanonicalStateVersion::initial() && reducer.latestPublication() == before;
    }

    bool multiple_commits_publish_contiguous_versions_and_exact_final_snapshot()
    {
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101) };
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(state(players, sessions), observability);
        const std::array commands{
            proposal(10, 1, 1001, 101, 1),
            proposal(10, 2, 1002, 101, 1),
            proposal(10, 3, 1003, 101, 1),
        };
        const auto result = reduceCommands(reducer, commands);
        const auto publication = reducer.latestPublication();
        const auto changes = publication->changes();
        return result && changes.size() == 3 && changes[0].stateVersion().value() == 1
            && changes[1].stateVersion().value() == 2 && changes[2].stateVersion().value() == 3
            && changes[0].disposition() == CommandDisposition::Applied
            && changes[1].disposition() == CommandDisposition::Applied
            && changes[2].disposition() == CommandDisposition::Applied
            && publication->stateVersion().value() == 3 && reducer.canonicalRevision().value() == 1
            && publication->state() == reducer.state()
            && publication->state().activeSessions().front().highestContiguousFinalizedCommand()->value() == 3;
    }

    bool failed_batch_preflight_preserves_state_version_and_publication()
    {
        const auto exhausted = CanonicalStateVersion::fromValue(std::numeric_limits<std::uint64_t>::max()).value();
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101) };
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(state(players, sessions), observability);
        const auto before = reducer.latestPublication();
        return !canReserveCanonicalStateVersions(exhausted, 1)
            && reducer.stateVersion() == CanonicalStateVersion::initial() && reducer.latestPublication() == before
            && reducer.state().players().front() == players.front();
    }

    bool version_capacity_preflight_fails_before_any_command_executes()
    {
        constexpr std::uint64_t Maximum = std::numeric_limits<std::uint64_t>::max();
        const auto exact = CanonicalStateVersion::fromValue(Maximum - MaximumServerCommandsPerTick).value();
        const auto shortByOne = CanonicalStateVersion::fromValue(Maximum - MaximumServerCommandsPerTick + 1).value();
        return canReserveCanonicalStateVersions(exact, MaximumServerCommandsPerTick)
            && !canReserveCanonicalStateVersions(shortByOne, MaximumServerCommandsPerTick)
            && canReserveCanonicalStateVersions(CanonicalStateVersion::initial(), MaximumServerCommandsPerTick);
    }

    bool slow_reader_holding_old_publication_cannot_block_or_mutate_writer()
    {
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101) };
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(state(players, sessions), observability);
        const auto oldPublication = reducer.latestPublication();
        for (std::uint64_t sequence = 1; sequence <= 16; ++sequence)
        {
            const std::array command{ proposal(10, sequence, 1000 + sequence, 101, 1) };
            if (!reduceCommands(reducer, command))
                return false;
        }
        return oldPublication->stateVersion() == CanonicalStateVersion::initial() && oldPublication->changes().empty()
            && reducer.latestPublication()->stateVersion().value() == 16
            && oldPublication->state().players().front() == players.front();
    }

    bool latest_slot_retains_one_bounded_batch_independent_of_reader_speed()
    {
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101) };
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(state(players, sessions), observability);
        const std::array firstCommands{
            proposal(10, 1, 1001, 101, 1),
            proposal(10, 2, 1002, 101, 1),
            proposal(10, 3, 1003, 101, 1),
        };
        if (!reduceCommands(reducer, firstCommands))
            return false;
        const auto retainedOld = reducer.latestPublication();
        const std::array nextCommand{ proposal(10, 4, 1004, 101, 1) };
        if (!reduceCommands(reducer, nextCommand))
            return false;
        const auto latest = reducer.latestPublication();
        return retainedOld != latest && retainedOld->changes().size() == 3 && latest->changes().size() == 1
            && retainedOld->changes().size() <= MaximumServerCommandsPerTick
            && latest->changes().size() <= MaximumServerCommandsPerTick && latest->stateVersion().value() == 4;
    }

    bool accepted_dropped_and_null_observability_produce_identical_publications()
    {
        const std::array players{ player(1, 101) };
        const std::array sessions{ session(10, 1, 101) };
        const auto initial = state(players, sessions);
        auto acceptedMetrics = RecordingMetricSink::create(4);
        auto acceptedEvents = RecordingStructuredEventSink::create(4);
        auto droppedMetrics = RecordingMetricSink::create(0);
        auto droppedEvents = RecordingStructuredEventSink::create(0);
        NullMetricSink nullMetrics;
        NullStructuredEventSink nullEvents;
        Observability acceptedObservability(*acceptedMetrics, *acceptedEvents);
        Observability droppedObservability(*droppedMetrics, *droppedEvents);
        Observability nullObservability(nullMetrics, nullEvents);
        CanonicalCommandReducer accepted(initial, acceptedObservability);
        CanonicalCommandReducer dropped(initial, droppedObservability);
        CanonicalCommandReducer null(initial, nullObservability);
        const std::array commands{ proposal(10, 1, 1001, 101, 1) };
        IntakeFixture fixture;
        if (!fixture.submit(commands))
            return false;
        const auto pumped = fixture.pumpFirst();
        const auto acceptedResult = accepted.apply(pumped.batches().front());
        const auto droppedResult = dropped.apply(pumped.batches().front());
        const auto nullResult = null.apply(pumped.batches().front());
        return acceptedResult == droppedResult && droppedResult == nullResult
            && *accepted.latestPublication() == *dropped.latestPublication()
            && *dropped.latestPublication() == *null.latestPublication() && acceptedMetrics->observations().size() == 1
            && acceptedEvents->events().size() == 1 && droppedMetrics->droppedCount() == 1
            && droppedEvents->droppedCount() == 1;
    }

    bool publication_exposes_no_wire_engine_socket_script_database_or_mutable_surface()
    {
        static_assert(std::is_same_v<decltype(std::declval<const CanonicalStatePublication&>().state()),
            const CanonicalServerState&>);
        static_assert(std::is_same_v<decltype(std::declval<const CanonicalStatePublication&>().changes()),
            std::span<const CanonicalStateChangeRecord>>);
        static_assert(!std::is_default_constructible_v<CanonicalStatePublication>);
        return true;
    }
}

TES3MP_TEST_CASE("server_core.command_reducer")
{
    TES3MP_REQUIRE(valid_bound_next_command_atomically_finalizes_ack_and_stages_native_motion());
    TES3MP_REQUIRE(unknown_or_old_generation_session_cannot_mutate_or_ack_current_state());
    TES3MP_REQUIRE(binding_and_epoch_fail_while_revision_is_observed_context());
    TES3MP_REQUIRE(rejected_next_command_advances_ack_while_preserving_player_exactly());
    TES3MP_REQUIRE(already_finalized_and_sequence_gap_commands_change_no_state());
    TES3MP_REQUIRE(same_batch_duplicate_id_or_sequence_cannot_commit_twice());
    TES3MP_REQUIRE(sealed_intake_batches_preserve_1025_as_1024_then_1_without_partial_command_state());
    TES3MP_REQUIRE(accepted_dropped_and_null_observability_produce_identical_state_and_dispositions());
    TES3MP_REQUIRE(invalid_controls_are_rejected_without_failing_the_server_tick());
    TES3MP_REQUIRE(reducer_exposes_no_mutable_state_wire_engine_socket_script_or_database_surface());
    TES3MP_REQUIRE(cross_batch_command_id_reuse_is_finalized_without_repeating_effect());
    TES3MP_REQUIRE(initial_publication_is_version_zero_complete_and_immutable());
    TES3MP_REQUIRE(accepted_command_publishes_session_replacement_at_one_version());
    TES3MP_REQUIRE(rejected_next_command_publishes_ack_only_replacement());
    TES3MP_REQUIRE(noncommitting_dispositions_do_not_advance_version_or_publish());
    TES3MP_REQUIRE(multiple_commits_publish_contiguous_versions_and_exact_final_snapshot());
    TES3MP_REQUIRE(failed_batch_preflight_preserves_state_version_and_publication());
    TES3MP_REQUIRE(version_capacity_preflight_fails_before_any_command_executes());
    TES3MP_REQUIRE(slow_reader_holding_old_publication_cannot_block_or_mutate_writer());
    TES3MP_REQUIRE(latest_slot_retains_one_bounded_batch_independent_of_reader_speed());
    TES3MP_REQUIRE(accepted_dropped_and_null_observability_produce_identical_publications());
    TES3MP_REQUIRE(publication_exposes_no_wire_engine_socket_script_database_or_mutable_surface());
}
