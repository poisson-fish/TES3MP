#include <tes3mp/canonical_persistence.hpp>
#include <tes3mp/server_command_reducer.hpp>
#include <tes3mp/test_support/test_runner.hpp>

#include <array>
#include <iostream>
#include <memory>
#include <variant>

namespace
{
    using namespace TES3MP;

    template <class T>
    T id(std::uint64_t value)
    {
        return T::fromValue(value).value();
    }

    struct TestClock final : MonotonicClock
    {
        MonotonicInstant now() const noexcept override { return MonotonicInstant::fromNanoseconds(nanoseconds); }
        std::uint64_t nanoseconds = 0;
    };

    CanonicalPlayerEntityState player(std::int64_t position, std::uint64_t revision = 1)
    {
        const auto zero = Turn32::fromValue(0);
        return CanonicalPlayerEntityState(id<PlayerId>(1), id<EntityId>(10), id<AppearanceId>(20),
            Transform(CellId::interior(id<CellSpaceId>(DerivedInteriorCellSpaceTag | 30)), Position3(position, 2, 3),
                Orientation3(zero, zero, zero)),
            LinearVelocity3(0, 0, 0), id<EntityRevision>(revision), id<AuthorityEpoch>(1), id<ServerTick>(revision),
            LocomotionMode::Walk);
    }

    CanonicalPersistenceIdentity identity(std::uint64_t configuration = 1, std::uint64_t seedDomain = 7)
    {
        std::array<std::byte, 32> configurationBytes{};
        configurationBytes[0] = static_cast<std::byte>(configuration);
        const std::array seeds{ PersistenceSeed{ seedDomain, { 1, 2, 3, 4 } } };
        return CanonicalPersistenceIdentity::create(
            testContentManifestId(), ServerConfigurationId::fromBytes(configurationBytes).value(), seeds)
            .value();
    }

    DurableCommandOrder client(std::uint64_t tick, std::uint64_t ingress)
    {
        return { DurableCommandSource::Client, { tick, ingress, 1, 1, ingress, 100 + ingress, 0, 0, 0 }, 0 };
    }

    CanonicalDurablePrefix prefix()
    {
        const std::array firstPlayers{ player(10) };
        const std::array firstCommands{ client(1, 1) };
        auto first = CanonicalDurableTick::create(
            id<CanonicalStateVersion>(1), id<CanonicalRevision>(1), id<ServerTick>(1), firstPlayers, firstCommands)
                         .value();
        const std::array secondPlayers{ player(20, 2) };
        const std::array secondCommands{ client(2, 2) };
        auto second = CanonicalDurableTick::create(id<CanonicalStateVersion>(2), id<CanonicalRevision>(2),
            id<ServerTick>(2), secondPlayers, secondCommands, first.transactionChecksum())
                          .value();
        return CanonicalDurablePrefix::create(identity(), { std::move(first), std::move(second) }).value();
    }

    CanonicalWorldState world(std::int32_t value, std::uint64_t tick)
    {
        CanonicalWorldTimeState time;
        time.day = static_cast<std::uint8_t>(value);
        time.month = 6;
        time.year = 427;
        time.millisecondsSinceMidnight = static_cast<std::uint32_t>(value) * 1000;
        time.timeScaleUnits = static_cast<std::uint32_t>(value) * WorldTimeScaleUnitsPerOne;
        time.revision = id<WorldTimeRevision>(tick);
        time.lastChangeTick = id<ServerTick>(tick);
        time.lastAdvanceTick = id<ServerTick>(tick);
        const std::array weatherIds{ id<WeatherId>(1), id<WeatherId>(2) };
        const std::array weatherRegions{ WeatherRegionCatalogEntry{
            id<WeatherRegionId>(1), id<WeatherId>(1), 3, 3, { id<WeatherId>(1), id<WeatherId>(2) } } };
        const auto weatherCatalog = WeatherCatalog::create(testContentManifestId(), weatherIds, weatherRegions).value();
        const auto random
            = Xoshiro256StarStar::fromWorldSeed(44, *RandomStreamKey::fromValues(0x5745415448455231ULL, 0));
        CanonicalWeatherState weather{ {}, random.snapshot(), id<ServerTick>(tick) };
        weather.regions.push_back(
            { id<WeatherRegionId>(1), id<WeatherId>(1), tick > 1 ? id<WeatherId>(2) : id<WeatherId>(1),
                id<ServerTick>(tick), id<ServerTick>(tick > 1 ? tick + 3 : tick),
                id<ServerTick>(tick > 1 ? tick + 6 : tick + 3), id<WeatherRevision>(tick), id<ServerTick>(tick) });
        return CanonicalWorldState::create(time, weatherCatalog, std::move(weather)).value();
    }

    CanonicalDurablePrefix domainPrefix()
    {
        const std::array firstPlayers{ player(10) };
        const std::array firstCommands{ client(1, 1) };
        const std::array firstImage{ std::byte{ 'T' }, std::byte{ 'S' }, std::byte{ '3' }, std::byte{ 1 } };
        auto first = CanonicalDurableTick::create(id<CanonicalStateVersion>(1), id<CanonicalRevision>(1),
            id<ServerTick>(1), firstPlayers, firstCommands, CanonicalChecksum(0), world(1, 1), firstImage)
                         .value();
        const std::array secondPlayers{ player(20, 2) };
        const std::array secondCommands{ client(2, 2) };
        const std::array secondImage{ std::byte{ 'T' }, std::byte{ 'S' }, std::byte{ '3' }, std::byte{ 2 } };
        auto second = CanonicalDurableTick::create(id<CanonicalStateVersion>(2), id<CanonicalRevision>(2),
            id<ServerTick>(2), secondPlayers, secondCommands, first.transactionChecksum(), world(2, 2), secondImage)
                          .value();
        return CanonicalDurablePrefix::create(identity(), { std::move(first), std::move(second) }).value();
    }

    bool round_trip_preserves_identity_roots_versions_seeds_and_order()
    {
        const auto original = prefix();
        const auto bytes = encodeCanonicalDurablePrefixV2(original);
        const auto decoded = decodeCanonicalDurablePrefix(bytes, identity());
        const auto* restored = std::get_if<CanonicalDurablePrefix>(&decoded);
        return restored && *restored == original && restored->latest()->players().front() == player(20, 2)
            && restored->latest()->stateVersion().value() == 2 && restored->latest()->canonicalRevision().value() == 2
            && restored->latest()->checkpointTick().value() == 2
            && restored->transactions().front().commands().size() == 1
            && restored->transactions().front().commands()[0].source == DurableCommandSource::Client
            && restored->identity().seeds().front().words[3] == 4;
    }

    bool malformed_inputs_and_identity_mismatches_reject_atomically()
    {
        auto bytes = encodeCanonicalDurablePrefixV2(prefix());
        auto truncated = bytes;
        truncated.pop_back();
        if (!std::holds_alternative<CanonicalPersistenceDecodeError>(
                decodeCanonicalDurablePrefix(truncated, identity())))
            return false;
        auto corrupted = bytes;
        corrupted[corrupted.size() / 2] ^= std::byte{ 0x40 };
        if (std::get<CanonicalPersistenceDecodeError>(decodeCanonicalDurablePrefix(corrupted, identity()))
            != CanonicalPersistenceDecodeError::Corrupted)
            return false;
        return std::get<CanonicalPersistenceDecodeError>(decodeCanonicalDurablePrefix(bytes, identity(2)))
            == CanonicalPersistenceDecodeError::IdentityMismatch
            && std::get<CanonicalPersistenceDecodeError>(decodeCanonicalDurablePrefix(bytes, identity(1, 8)))
            == CanonicalPersistenceDecodeError::IdentityMismatch;
    }

    std::variant<CanonicalReplayState, CanonicalChecksum> replayStep(
        const CanonicalReplayState&, std::span<const DurableCommandOrder> commands, ServerTick)
    {
        if (commands.empty() || commands.front().source != DurableCommandSource::Client)
            return CanonicalChecksum(0);
        const auto ingress = commands.front().fields[1];
        const std::array players{ ingress == 1 ? player(10) : player(20, 2) };
        auto state = createCanonicalServerState(players, {});
        if (auto* value = std::get_if<CanonicalServerState>(&state))
            return CanonicalReplayState{ std::move(*value), std::nullopt, {} };
        return CanonicalChecksum(0);
    }

    bool replayed_command_stream_reaches_each_recorded_checksum()
    {
        return replayCanonicalDurablePrefix(prefix(), &replayStep);
    }

    std::variant<CanonicalReplayState, CanonicalChecksum> replayDomains(
        const CanonicalReplayState&, std::span<const DurableCommandOrder> commands, ServerTick tick)
    {
        if (commands.size() != 1 || commands.front().fields[1] != 2 || tick != id<ServerTick>(2))
            return CanonicalChecksum(0);
        const std::array players{ player(20, 2) };
        auto state = createCanonicalServerState(players, {});
        const std::vector<std::byte> secondImage{
            std::byte{ 'T' }, std::byte{ 'S' }, std::byte{ '3' }, std::byte{ 2 } };
        if (auto* value = std::get_if<CanonicalServerState>(&state))
            return CanonicalReplayState{ std::move(*value), world(2, 2), secondImage };
        return CanonicalChecksum(0);
    }

    bool replay_restores_world_weather_native_image_and_checksum()
    {
        const auto original = domainPrefix();
        const auto decoded = decodeCanonicalDurablePrefix(encodeCanonicalDurablePrefixV2(original), identity());
        const auto* restored = std::get_if<CanonicalDurablePrefix>(&decoded);
        if (!restored || !restored->latest()->world() || restored->latest()->nativeInventory().size() != 4)
            return false;
        const auto& latest = *restored->latest();
        auto restartedAtCompletion = advanceCanonicalWeather(*latest.world(), id<ServerTick>(5));
        auto uninterruptedAtCompletion = advanceCanonicalWeather(world(2, 2), id<ServerTick>(5));
        auto* restartedWorld = std::get_if<CanonicalWorldState>(&restartedAtCompletion);
        auto* uninterruptedWorld = std::get_if<CanonicalWorldState>(&uninterruptedAtCompletion);
        if (!restartedWorld || !uninterruptedWorld || *restartedWorld != *uninterruptedWorld)
            return false;
        auto restartedAtSelection = advanceCanonicalWeather(*restartedWorld, id<ServerTick>(8));
        auto uninterruptedAtSelection = advanceCanonicalWeather(*uninterruptedWorld, id<ServerTick>(8));
        if (!std::get_if<CanonicalWorldState>(&restartedAtSelection)
            || restartedAtSelection != uninterruptedAtSelection)
            return false;
        return latest.world()->time().day == 2
            && latest.world()->weatherCatalog() && latest.world()->weather()
            && latest.world()->weatherCatalog()->regions().size() == 1
            && latest.world()->weather()->regions.front().currentWeather == id<WeatherId>(1)
            && latest.world()->weather()->regions.front().targetWeather == id<WeatherId>(2)
            && latest.world()->weather()->regions.front().transitionEndTick == id<ServerTick>(5)
            && latest.nativeInventory().back() == std::byte{ 2 }
            && latest.canonicalChecksum()
                == canonicalDurableStateChecksumV1(latest.stateVersion(), latest.checkpointTick(), latest.players(),
                    latest.world(), latest.nativeInventory())
            && replayCanonicalDurablePrefix(*restored, &replayDomains);
    }

    class ProbeDurability final : public CanonicalDurabilityPort
    {
    public:
        CanonicalDurabilityResult commit(const std::shared_ptr<const CanonicalStatePublication>& candidate,
            CanonicalRevision, std::span<const DurableCommandOrder>, const CanonicalWorldState* world,
            std::span<const std::byte>) noexcept override
        {
            called = true;
            sawCandidate = candidate && candidate->state().players().size() == 1;
            installedBeforeAcknowledgement = reducer && !reducer->state().players().empty();
            if (expectedWorld)
            {
                sawStagedWorld = world && *world == *expectedWorld;
                worldInstalledBeforeAcknowledgement = currentWorld && *currentWorld == *expectedWorld;
            }
            return result;
        }
        CanonicalCommandReducer* reducer = nullptr;
        CanonicalDurabilityResult result = CanonicalDurabilityResult::Rejected;
        bool called = false;
        bool sawCandidate = false;
        bool installedBeforeAcknowledgement = false;
        const CanonicalWorldState* currentWorld = nullptr;
        const CanonicalWorldState* expectedWorld = nullptr;
        bool sawStagedWorld = false;
        bool worldInstalledBeforeAcknowledgement = false;
    };

    bool durability_acknowledgement_precedes_installation_and_publication()
    {
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        auto empty = std::get<CanonicalServerState>(createCanonicalServerState({}, {}));
        CanonicalCommandReducer reducer(std::move(empty), observability, testContentManifest());
        ProbeDurability durability;
        durability.reducer = &reducer;
        if (!reducer.configureDurability(durability))
            return false;
        CanonicalSessionProgress session(
            id<SessionId>(1), id<SessionGeneration>(1), id<PlayerId>(1), id<EntityId>(10), std::nullopt);
        auto rejected = reducer.prepareJoin(player(10), session, id<ServerTick>(1));
        const auto before = reducer.latestPublication();
        if (!rejected || reducer.commit(std::move(*rejected)) || !durability.called || !durability.sawCandidate
            || durability.installedBeforeAcknowledgement || reducer.latestPublication() != before
            || !reducer.state().players().empty())
            return false;
        durability.result = CanonicalDurabilityResult::Committed;
        auto accepted = reducer.prepareJoin(player(10), session, id<ServerTick>(1));
        return accepted && reducer.commit(std::move(*accepted)) && reducer.state().players().size() == 1
            && reducer.latestPublication() != before;
    }

    bool world_time_mutations_are_durable_before_installation()
    {
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        const auto durablePlayer = player(10);
        const std::array players{ durablePlayer };
        const std::array sessions{ CanonicalSessionProgress(id<SessionId>(1), SessionGeneration::initial(),
            durablePlayer.playerId(), durablePlayer.entityId(), std::nullopt) };
        auto state = std::get<CanonicalServerState>(createCanonicalServerState(players, sessions));
        CanonicalCommandReducer reducer(std::move(state), observability, testContentManifest());

        CanonicalWorldTimeState initialTime;
        initialTime.day = 30;
        initialTime.month = 11;
        initialTime.year = 427;
        initialTime.millisecondsSinceMidnight = WorldMillisecondsPerDay - 480;
        auto liveWorld = CanonicalWorldState::create(initialTime).value();
        auto advanced = advanceCanonicalWorldTime(liveWorld, id<ServerTick>(1), 16);
        auto* expected = std::get_if<CanonicalWorldState>(&advanced);
        if (!expected)
            return false;
        const auto expectedWorld = *expected;

        ProbeDurability durability;
        durability.reducer = &reducer;
        durability.currentWorld = &liveWorld;
        durability.expectedWorld = &expectedWorld;
        if (!reducer.configureDurability(durability, &liveWorld))
            return false;

        TestClock clock;
        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), id<ServerTick>(1), IngressOrdinal::initial());
        clock.nanoseconds = 33'333'334;
        const auto pumped = intake.pump();
        if (!pumped || pumped.batches().size() != 1)
            return false;
        auto prepared = reducer.prepare(pumped.batches().front(), &liveWorld);
        if (!reducer.stageWorldCandidate(prepared, liveWorld, expectedWorld))
            return false;
        if (reducer.commit(std::move(prepared), &liveWorld) || !durability.called || !durability.sawStagedWorld
            || durability.worldInstalledBeforeAcknowledgement || liveWorld == expectedWorld)
            return false;

        durability.result = CanonicalDurabilityResult::Committed;
        durability.called = false;
        auto accepted = reducer.prepare(pumped.batches().front(), &liveWorld);
        if (!reducer.stageWorldCandidate(accepted, liveWorld, expectedWorld))
            return false;
        const bool committed = reducer.commit(std::move(accepted), &liveWorld);
        return committed && durability.called && durability.sawStagedWorld
            && !durability.worldInstalledBeforeAcknowledgement && liveWorld == expectedWorld
            && liveWorld.time().year == 428 && liveWorld.time().month == 0 && liveWorld.time().day == 1;
    }

    class TravelAuthority final : public NativeInventoryAuthority
    {
    public:
        struct Prepared final : PreparedNativeInventory
        {
            explicit Prepared(TravelAuthority& owner) : owner(owner) {}
            std::span<const std::pair<PlayerId, Transform>> playerRelocations() const override
            { return owner.relocations; }
            CanonicalDurabilityResult commit(const NativeInventoryCommit& persist) noexcept override
            {
                const std::array candidate{ std::byte{ 2 } };
                const auto result = persist(candidate);
                if (result == CanonicalDurabilityResult::Committed)
                    owner.image = candidate;
                return result;
            }
            TravelAuthority& owner;
        };

        std::unique_ptr<PreparedNativeInventory> prepareInventory(
            const CanonicalServerState&, const ServerCommandProposal&) override { return {}; }
        std::span<const std::byte> inventoryImage() const noexcept override { return image; }
        std::unique_ptr<PreparedNativeInventory> prepareNativeTick(const CanonicalServerState&, ServerTick, float,
            std::unique_ptr<PreparedNativeInventory>, const CanonicalWorldState*,
            std::optional<WaitRestRequest>, std::span<const ServerCommandProposal>) override
        {
            return std::make_unique<Prepared>(*this);
        }
        std::array<std::byte, 1> image{ std::byte{ 1 } };
        std::vector<std::pair<PlayerId, Transform>> relocations;
    };

    bool paid_travel_relocation_commits_with_native_image()
    {
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        const auto start = player(5);
        const std::array players{ start };
        const std::array sessions{ CanonicalSessionProgress(id<SessionId>(1), SessionGeneration::initial(),
            start.playerId(), start.entityId(), std::nullopt) };
        const auto state = std::get<CanonicalServerState>(createCanonicalServerState(players, sessions));
        const auto manifest = ContentManifest::createOpenWorld(
            testContentManifestId(), id<CellSpaceId>(1), id<AppearanceId>(20), testContentManifest().movementProfile());
        if (!manifest)
            return false;
        CanonicalCommandReducer reducer(state, observability, *manifest);
        const auto zero = Turn32::fromValue(0);
        const Transform destination(start.transform().cell(), Position3(100, 200, 300), Orientation3(zero, zero, zero));
        TravelAuthority native;
        native.relocations.emplace_back(start.playerId(), destination);
        class Durability final : public CanonicalDurabilityPort
        {
        public:
            Durability(const Transform& target, const Transform& origin,
                CanonicalCommandReducer& canonical, TravelAuthority& authority)
                : destination(target), start(origin), reducer(&canonical), native(&authority) {}
            CanonicalDurabilityResult commit(const std::shared_ptr<const CanonicalStatePublication>& candidate,
                CanonicalRevision, std::span<const DurableCommandOrder>, const CanonicalWorldState*,
                std::span<const std::byte> image) noexcept override
            {
                observed = candidate && candidate->state().players().front().transform() == destination
                    && candidate->spatialTicks().size() == 1
                    && candidate->spatialTicks().front().player.transform() == destination
                    && image.size() == 1 && image.front() == std::byte{ 2 }
                    && reducer->state().players().front().transform() == start
                    && native->inventoryImage().front() == std::byte{ 1 };
                return result;
            }
            const Transform& destination;
            Transform start;
            CanonicalCommandReducer* reducer;
            TravelAuthority* native;
            CanonicalDurabilityResult result = CanonicalDurabilityResult::Rejected;
            bool observed = false;
        } durability(destination, start.transform(), reducer, native);
        if (!reducer.configureDurability(durability, nullptr, &native))
            return false;
        TestClock clock;
        ServerCommandIntakeCoordinator intake(clock, observability, clock.now(), id<ServerTick>(2),
            IngressOrdinal::initial());
        clock.nanoseconds = 66'666'667;
        const auto pumped = intake.pump();
        if (!pumped || pumped.batches().size() != 1)
            return false;
        auto rejected = reducer.prepare(pumped.batches().front());
        const auto before = reducer.latestPublication();
        if (!reducer.stageNativeTick(rejected, id<ServerTick>(2), 1.f / 30))
            return false;
        if (reducer.commit(std::move(rejected)) || !durability.observed
            || reducer.state().players().front().transform() != start.transform()
            || native.image.front() != std::byte{ 1 } || reducer.latestPublication() != before)
            return false;
        durability.result = CanonicalDurabilityResult::Committed;
        durability.observed = false;
        auto accepted = reducer.prepare(pumped.batches().front());
        if (!reducer.stageNativeTick(accepted, id<ServerTick>(2), 1.f / 30))
            return false;
        if (!reducer.commit(std::move(accepted)) || !durability.observed)
            return false;
        return reducer.state().players().front().transform() == destination
            && reducer.state().players().front().authorityEpoch() == id<AuthorityEpoch>(2)
            && native.image.front() == std::byte{ 2 }
            && reducer.latestPublication()->spatialTicks().size() == 1;
    }
}

TES3MP_TEST_CASE("server_core.canonical_persistence")
{
    TES3MP_REQUIRE(round_trip_preserves_identity_roots_versions_seeds_and_order());
    TES3MP_REQUIRE(malformed_inputs_and_identity_mismatches_reject_atomically());
    TES3MP_REQUIRE(replayed_command_stream_reaches_each_recorded_checksum());
    TES3MP_REQUIRE(replay_restores_world_weather_native_image_and_checksum());
    TES3MP_REQUIRE(durability_acknowledgement_precedes_installation_and_publication());
    TES3MP_REQUIRE(world_time_mutations_are_durable_before_installation());
    TES3MP_REQUIRE(paid_travel_relocation_commits_with_native_image());
}
