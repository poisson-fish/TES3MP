#include "authenticated_join_composition.hpp"
#include "canonical_persistence_file.hpp"
#include "connection_session_coordinator.hpp"
#include "interest_projection.hpp"
#include "inventory_interest_projection.hpp"
#include "native_inventory_service.hpp"
#include "player_identity_file.hpp"
#include "queue_telemetry.hpp"
#include "resume_token_context.hpp"
#include "server_application.hpp"
#include "server_config.hpp"
#include "server_protocol_profile.hpp"
#include "weather_projection.hpp"
#include "world_content.hpp"
#include "world_time_projection.hpp"

#include <tes3mp/character_creation_protocol.hpp>
#include <tes3mp/combat_replication.hpp>
#include <tes3mp/compact_wire.hpp>
#include <tes3mp/inventory_replication.hpp>
#include <tes3mp/personal_dialogue.hpp>
#include <tes3mp/test_support/test_runner.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <string>
#include <variant>
#include <vector>

namespace
{
    using namespace TES3MP;

    template <class Value>
    Value id(std::uint64_t value)
    {
        return Value::fromValue(value).value();
    }

    CellId interiorCell(std::uint64_t raw = 7)
    {
        return CellId::interior(id<CellSpaceId>(DerivedInteriorCellSpaceTag | raw));
    }

    std::string validConfigText()
    {
        return "bind_address = 127.0.0.1\n"
               "port = 25565\n"
               "tick_interval_ms = 16\n"
               "disconnect_grace_ms = 30000\n"
               "join_password_file = password.txt\n"
               "content_manifest_id = 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\n"
               "spawn_cell = interior:"
            + std::to_string(DerivedInteriorCellSpaceTag | 7ull)
            + "\n"
              "default_appearance_id = 2\n"
              "spawn_positions = -10:20:30;40:50:60\n"
              "movement_profile = sneak:1024;walk:4097;run:8192;jump:4096\n"
              "player_identity_file = players.txt\n"
              "native_inventory_file = native-world.t3p\n";
    }

    class FakeRuntime final : public TransportRuntime
    {
    public:
        TransportAdmission<ListenerId> startListener(const ListenerEndpoint&) override
        {
            calls += 'L';
            if (rejectListen)
                return { TransportResult::AtCapacity, std::nullopt };
            return { TransportResult::Accepted, ListenerId::initial() };
        }
        TransportResult stopListener(ListenerId) override
        {
            calls += 'S';
            return TransportResult::Accepted;
        }
        TransportAdmission<ConnectAttemptId> connect(const ConnectionEndpoint&) override
        {
            return { TransportResult::InvalidInput, std::nullopt };
        }
        TransportResult cancelConnect(ConnectAttemptId) override { return TransportResult::UnknownId; }
        TransportResult send(
            TransportConnectionId connection, TransportChannel channel, std::span<const std::byte> bytes) override
        {
            if (std::ranges::find(failedSends, connection) != failedSends.end())
                return TransportResult::UnknownId;
            sentConnections.push_back(connection);
            sentChannels.push_back(channel);
            sent.emplace_back(bytes.begin(), bytes.end());
            return TransportResult::Accepted;
        }
        TransportReceiveResult receive(
            TransportConnectionId connection, std::span<TransportMessage> output) override
        {
            if (receiveResult != TransportResult::Accepted)
                return { receiveResult, 0 };
            auto& source = incomingByConnection.contains(connection) ? incomingByConnection[connection] : incoming;
            const auto count = std::min(output.size(), source.size());
            for (std::size_t index = 0; index < count; ++index)
                output[index] = std::move(source[index]);
            source.erase(source.begin(), source.begin() + static_cast<std::ptrdiff_t>(count));
            return { TransportResult::Accepted, count };
        }
        TransportResult close(TransportConnectionId, TransportCloseMode) override
        {
            ++closes;
            return TransportResult::Accepted;
        }
        TransportPollResult poll(std::span<TransportEvent> output) override
        {
            calls += 'P';
            const auto count = std::min(output.size(), events.size());
            for (std::size_t index = 0; index < count; ++index)
                output[index] = events[index];
            events.erase(events.begin(), events.begin() + static_cast<std::ptrdiff_t>(count));
            return { pollResult, count };
        }
        TransportResult shutdown() override
        {
            calls += 'X';
            return TransportResult::Accepted;
        }

        void clearSent()
        {
            sent.clear();
            sentConnections.clear();
            sentChannels.clear();
        }

        bool rejectListen = false;
        TransportResult pollResult = TransportResult::Accepted;
        TransportResult receiveResult = TransportResult::Accepted;
        std::string calls;
        std::vector<std::vector<std::byte>> sent;
        std::vector<TransportConnectionId> sentConnections;
        std::vector<TransportChannel> sentChannels;
        std::vector<TransportEvent> events;
        std::vector<TransportMessage> incoming;
        std::map<TransportConnectionId, std::vector<TransportMessage>> incomingByConnection;
        std::size_t closes = 0;
        std::vector<TransportConnectionId> failedSends;
    };

    class WeatherDurabilityProbe final : public CanonicalDurabilityPort
    {
    public:
        CanonicalDurabilityResult commit(const std::shared_ptr<const CanonicalStatePublication>&, CanonicalRevision,
            std::span<const DurableCommandOrder>, const CanonicalWorldState*,
            std::span<const std::byte>) noexcept override
        {
            ++commits;
            if (!runtime)
                return CanonicalDurabilityResult::Failed;
            for (const auto& bytes : runtime->sent)
            {
                const auto decoded = decodeProtocolFrame(bytes);
                const auto* frame = std::get_if<DecodedFrame>(&decoded);
                if (frame && frame->messageKind() == MessageKind::ReliableWeatherState)
                    weatherSentBeforeAcknowledgement = true;
            }
            return result;
        }

        FakeRuntime* runtime = nullptr;
        CanonicalDurabilityResult result = CanonicalDurabilityResult::Committed;
        std::size_t commits = 0;
        bool weatherSentBeforeAcknowledgement = false;
    };

    class AcceptedOperation final : public AuthenticationOperation
    {
    public:
        AcceptedOperation(AuthenticationAttempt attempt, PrincipalId principal)
            : mAttempt(attempt)
            , mPrincipal(principal)
        {
        }
        AuthenticationPollResult poll() noexcept override
        {
            return AuthenticationCompletion{ mAttempt, AuthenticatedAdmission::initial(mPrincipal) };
        }
        void cancel() noexcept override {}

    private:
        AuthenticationAttempt mAttempt;
        PrincipalId mPrincipal;
    };

    class FakeAuthentication final : public ServerAuthenticationService
    {
    public:
        std::unique_ptr<AuthenticationOperation> begin(
            AuthenticationAttempt attempt, ServerAuthenticationSubmission) noexcept override
        {
            const auto principal = id<PrincipalId>(nextPrincipal++);
            return std::make_unique<AcceptedOperation>(attempt, principal);
        }

        ResumeTokenIssueResult issueInitial(
            PrincipalId, SessionId, SessionGeneration, ResumeTokenContext) noexcept override
        {
            ++issues;
            if (reject)
                return ResumeTokenStoreError::RandomUnavailable;
            std::array<std::byte, ResumeTokenBytes> bytes{};
            auto token = ResumeToken::create(bytes);
            return std::move(
                *AuthenticationAcceptedMessage::create(std::move(*token), MinimumResumeTokenLifetimeMilliseconds));
        }

        bool reject = false;
        std::size_t issues = 0;
        std::uint64_t nextPrincipal = 9;
    };

    class RejectedOperation final : public AuthenticationOperation
    {
    public:
        explicit RejectedOperation(AuthenticationAttempt attempt)
            : mAttempt(attempt)
        {
        }
        AuthenticationPollResult poll() noexcept override
        {
            return AuthenticationCompletion{ mAttempt,
                AuthenticationRejected{ AuthenticationRejectionReason::Denied } };
        }
        void cancel() noexcept override {}

    private:
        AuthenticationAttempt mAttempt;
    };

    class RejectingAuthentication final : public ServerAuthenticationService
    {
    public:
        std::unique_ptr<AuthenticationOperation> begin(
            AuthenticationAttempt attempt, ServerAuthenticationSubmission) noexcept override
        {
            return std::make_unique<RejectedOperation>(attempt);
        }
        ResumeTokenIssueResult issueInitial(
            PrincipalId, SessionId, SessionGeneration, ResumeTokenContext) noexcept override
        {
            return ResumeTokenStoreError::Denied;
        }
    };

    class FixedClock final : public MonotonicClock
    {
    public:
        MonotonicInstant now() const noexcept override { return MonotonicInstant::fromNanoseconds(nanoseconds); }
        std::uint64_t nanoseconds = 0;
    };

    class RecordingCrypto final : public CredentialCrypto
    {
    public:
        bool randomBytes(std::span<std::byte> destination) noexcept override
        {
            for (auto& byte : destination)
                byte = static_cast<std::byte>(++nextRandom);
            return true;
        }
        bool sha256(std::span<const std::byte> source, CredentialDigest& destination) noexcept override
        {
            inputs.emplace_back(source.begin(), source.end());
            if (failOnCall == inputs.size())
                return false;
            std::byte folded{};
            for (const auto byte : source)
                folded ^= byte;
            destination.bytes.fill(folded);
            destination.bytes[0] = static_cast<std::byte>(source.size() & 0xff);
            return true;
        }
        bool constantTimeEqual(std::span<const std::byte> left, std::span<const std::byte> right) noexcept override
        {
            return left.size() == right.size() && std::ranges::equal(left, right);
        }

        std::size_t failOnCall = 0;
        std::uint8_t nextRandom = 0;
        std::vector<std::vector<std::byte>> inputs;
    };

    CapabilityOffer baseOffer()
    {
        return std::get<CapabilityOffer>(CapabilityOffer::create(currentProtocolVersionRange(), {}, {}));
    }

    CapabilityOffer poseOffer()
    {
        const std::array capabilities{ vrPoseCapability() };
        return std::get<CapabilityOffer>(CapabilityOffer::create(currentProtocolVersionRange(), capabilities, {}));
    }

    AdmissionScopeId scope(std::byte value)
    {
        std::array<std::byte, AdmissionScopeIdBytes> bytes{};
        bytes.fill(value);
        return *AdmissionScopeId::create(bytes);
    }

    class FakeJoinQueue final : public ServerApp::JoinResponseQueue
    {
    public:
        bool enqueueJoinResponses(std::span<const std::byte> authentication, std::span<const std::byte> snapshot,
            const CanonicalServerState&, const CanonicalServerState&, const AuthenticatedJoinResult& join, ServerTick,
            CanonicalStateVersion) noexcept override
        {
            ++attempts;
            if (reject)
                return false;
            auto authenticationFrame = decodeProtocolFrame(authentication);
            auto snapshotFrame = decodeProtocolFrame(snapshot);
            valid = std::holds_alternative<DecodedFrame>(authenticationFrame)
                && std::get<DecodedFrame>(authenticationFrame).messageKind() == MessageKind::AuthenticationAccepted
                && std::holds_alternative<DecodedFrame>(snapshotFrame)
                && std::get<DecodedFrame>(snapshotFrame).messageKind() == MessageKind::LatestWinsSnapshot;
            if (valid)
            {
                auto accepted = decodeAuthenticationAccepted(std::get<DecodedFrame>(authenticationFrame).payload());
                if (const auto* value = std::get_if<AuthenticationAcceptedMessage>(&accepted))
                    authenticationIncludedPlayerCredential = value->hasPlayerCredential();
                else
                    valid = false;
            }
            revisions.push_back(join.initialSnapshot.header().canonicalRevision());
            return valid;
        }

        bool reject = false;
        bool valid = false;
        bool authenticationIncludedPlayerCredential = false;
        std::size_t attempts = 0;
        std::vector<CanonicalRevision> revisions;
    };

    AuthenticatedJoinCoordinator joinCoordinator(CanonicalCommandReducer& reducer)
    {
        const auto zero = Turn32::fromValue(0);
        const Transform spawn(interiorCell(), Position3(10, 20, 30), Orientation3(zero, zero, zero));
        return *AuthenticatedJoinCoordinator::create(
            spawn, id<AppearanceId>(1), { id<SessionId>(1), id<PlayerId>(1), id<EntityId>(1) }, reducer);
    }

    struct JoinFixture
    {
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability{ metrics, events };
        CanonicalCommandReducer reducer{ std::get<CanonicalServerState>(createCanonicalServerState({}, {})),
            observability, testContentManifest() };
        AuthenticatedJoinCoordinator joins{ joinCoordinator(reducer) };
    };

    ServerApp::ServerConfig parsedConfig()
    {
        auto result = ServerApp::parseServerConfig(validConfigText());
        TES3MP_REQUIRE(std::holds_alternative<ServerApp::ServerConfig>(result));
        return std::get<ServerApp::ServerConfig>(std::move(result));
    }

    CanonicalServerState fixtureState(
        bool secondExterior, SessionGeneration firstGeneration = SessionGeneration::initial())
    {
        const auto zero = Turn32::fromValue(0);
        const auto interior = interiorCell();
        const auto exterior = CellId::exterior(id<CellSpaceId>(8), 0, 0);
        std::vector<CanonicalPlayerEntityState> players{
            { id<PlayerId>(1), id<EntityId>(1), id<AppearanceId>(1),
                Transform(interior, Position3(1, 0, 0), Orientation3(zero, zero, zero)), LinearVelocity3(0, 0, 0),
                id<EntityRevision>(2), AuthorityEpoch::initial(), id<ServerTick>(4) },
            { id<PlayerId>(2), id<EntityId>(2), id<AppearanceId>(1),
                Transform(secondExterior ? exterior : interior, Position3(2, 0, 0), Orientation3(zero, zero, zero)),
                LinearVelocity3(0, 0, 0), id<EntityRevision>(secondExterior ? 2 : 1), AuthorityEpoch::initial(),
                id<ServerTick>(4) }
        };
        std::vector<CanonicalSessionProgress> sessions{
            { id<SessionId>(1), firstGeneration, id<PlayerId>(1), id<EntityId>(1), std::nullopt },
            { id<SessionId>(2), SessionGeneration::initial(), id<PlayerId>(2), id<EntityId>(2), std::nullopt }
        };
        return std::get<CanonicalServerState>(createCanonicalServerState(players, sessions));
    }

    CanonicalWorldState fixtureWeatherWorld()
    {
        const std::array weatherIds{ id<WeatherId>(1), id<WeatherId>(2) };
        const std::array regions{ WeatherRegionCatalogEntry{
            id<WeatherRegionId>(1), id<WeatherId>(1), 6, 3, { id<WeatherId>(1), id<WeatherId>(2) } } };
        const auto weatherCatalog = WeatherCatalog::create(testContentManifestId(), weatherIds, regions).value();
        const auto random
            = Xoshiro256StarStar::fromWorldSeed(99, *RandomStreamKey::fromValues(0x5745415448455231ULL, 0));
        return CanonicalWorldState::initial(CanonicalWorldTimeState{}, weatherCatalog, random.snapshot()).value();
    }

    struct ChargenNativeFixture final : ServerApp::NativeInventoryService
    {
        std::array<std::byte, 2> image{ std::byte{ 1 }, std::byte{ 1 } };
        mutable unsigned projected = 0;
        bool rejectProjection = false;
        bool captureControls = false;
        std::vector<std::uint64_t> appliedControls;

        struct Candidate final : PreparedNativeInventory
        {
            ChargenNativeFixture& service;
            std::array<std::byte, 2> before;
            std::array<std::byte, 2> after;
            bool consumed = false;
            std::vector<std::uint64_t> controls;
            Candidate(ChargenNativeFixture& value, PlayerId player, bool completion = true)
                : service(value)
                , before(value.image)
                , after(value.image)
                , mChangesInventory(completion)
            {
                if (completion)
                    after.at(player.value() - 1) = std::byte{ 2 };
            }
            bool changesInventory() const noexcept override { return mChangesInventory; }
            bool mChangesInventory = true;
            CanonicalDurabilityResult commit(const NativeInventoryCommit& persist) noexcept override
            {
                if (consumed || before != service.image)
                    return CanonicalDurabilityResult::Rejected;
                const auto result = persist(after);
                if (result == CanonicalDurabilityResult::Committed)
                {
                    service.image = after;
                    consumed = true;
                    service.appliedControls.insert(
                        service.appliedControls.end(), controls.begin(), controls.end());
                }
                return result;
            }
        };

        std::unique_ptr<PreparedNativeInventory> prepareInventory(
            const CanonicalServerState&, const ServerCommandProposal&) override
        {
            return {};
        }
        std::unique_ptr<PreparedNativeInventory> prepareCharacterCompletion(
            const CanonicalServerState&, PlayerId player, const CharacterProfile&, ServerTick,
            std::span<const ItemPrototypeId> = {}) override
        {
            return std::make_unique<Candidate>(*this, player);
        }
        std::span<const std::byte> inventoryImage() const noexcept override { return image; }
        std::unique_ptr<PreparedNativeInventory> prepareNativeTick(const CanonicalServerState&, ServerTick, float,
            std::unique_ptr<PreparedNativeInventory> command, const CanonicalWorldState*,
            std::optional<WaitRestRequest>, std::span<const ServerCommandProposal> controls) override
        {
            if (command)
                return command;
            auto candidate = std::make_unique<Candidate>(*this, id<PlayerId>(1), false);
            if (captureControls)
            {
                TES3MP_REQUIRE(controls.size() <= 2);
                for (const auto& control : controls)
                    candidate->controls.push_back(control.commandSequence().value());
            }
            return candidate;
        }
        const std::array<std::byte, 2>& values(const PreparedNativeInventory* candidate) const
        {
            const auto* staged = dynamic_cast<const Candidate*>(candidate);
            TES3MP_REQUIRE(!candidate || (staged && &staged->service == this && !staged->consumed && staged->before == image));
            if (staged)
                ++projected;
            return staged ? staged->after : image;
        }
        std::optional<ServerApp::InventoryInterestDelivery> projectInventory(const CanonicalServerState& players,
            SessionId target, ServerTick tick, CanonicalRevision revision,
            const PreparedNativeInventory* candidate = nullptr) const override
        {
            if (candidate && rejectProjection)
                return {};
            const auto* session = players.findActiveSession(target);
            if (!session)
                return {};
            const auto selected = std::to_integer<std::uint64_t>(values(candidate).at(session->playerId().value() - 1));
            return ServerApp::InventoryInterestDelivery{ target,
                { { { target, session->sessionGeneration(), tick, revision }, session->playerId(),
                    id<InventoryRevision>(selected), {}, {} } },
                {}, {},
                std::get<LatestWinsEquipmentSnapshot>(
                    LatestWinsEquipmentSnapshot::create(target, session->sessionGeneration(), tick, revision, {})) };
        }
        std::optional<LatestWinsCombatSnapshot> projectCombat(const CanonicalServerState& players, SessionId target,
            ServerTick tick, CanonicalRevision revision,
            const PreparedNativeInventory* candidate = nullptr) const override
        {
            const auto* session = players.findActiveSession(target);
            if (!session)
                return {};
            const auto selected = std::to_integer<std::uint64_t>(values(candidate).at(session->playerId().value() - 1));
            std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> skills{};
            for (std::size_t i = 0; i < skills.size(); ++i)
                skills[i].skill = static_cast<ReplicatedCombatSkill>(i);
            auto result = LatestWinsCombatSnapshot::create(target, session->sessionGeneration(), tick, revision,
                session->playerId(), id<CombatRevision>(selected), static_cast<float>(selected), 2, 1, 1, 1, 1, false,
                {}, skills);
            return std::get<LatestWinsCombatSnapshot>(std::move(result));
        }
    };

    void runChargenVisibility(bool native, bool reverse, bool controls)
    {
        using namespace TES3MP::ServerApp;
        const auto config = parsedConfig();
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        RecordingCrypto crypto;
        struct Identities final : PlayerIdentityPersistence
        {
            bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; }
        } persistence;
        auto registered = PlayerIdentityRegistry::create(crypto, persistence, {});
        auto identities = std::move(std::get<std::unique_ptr<PlayerIdentityRegistry>>(registered));
        const auto zero = Turn32::fromValue(0);
        const Transform spawn(interiorCell(), Position3(0, 0, 0), Orientation3(zero, zero, zero));
        const Transform outside(CellId::exterior(id<CellSpaceId>(8), 0, 0), Position3(100, 200, 300),
            Orientation3(zero, zero, zero));
        const CharacterAppearance appearance{
            id<RaceRecordId>(1), id<HeadRecordId>(2), id<HairRecordId>(3), CharacterSex::Female };
        CharacterRaceDefinition race{ id<RaceRecordId>(1), { appearance } };
        race.femaleAttributes.fill(40);
        race.maleAttributes.fill(40);
        const CharacterClassDefinition characterClass{
            id<ClassRecordId>(1), ClassSpecialization::Combat, { 0, 1 }, { 2, 3, 4, 5, 6 }, { 7, 8, 9, 10, 11 } };
        const CharacterBirthsignDefinition birthsign{ id<BirthsignRecordId>(1), {} };
        const auto characters = CharacterContentCatalog::create(testContentManifestId(), spawn, outside,
            std::span(&race, 1), std::span(&characterClass, 1), std::span(&birthsign, 1), {}).value();
        CanonicalCommandReducer reducer(
            std::get<CanonicalServerState>(createCanonicalServerState({}, {})), observability, testContentManifest());
        ChargenNativeFixture engine;
        engine.captureControls = controls;
        struct Durability final : CanonicalDurabilityPort
        {
            CanonicalDurabilityResult commit(const std::shared_ptr<const CanonicalStatePublication>&, CanonicalRevision,
                std::span<const DurableCommandOrder>, const CanonicalWorldState*,
                std::span<const std::byte> bytes) noexcept override
            {
                return bytes.size() == 2 ? CanonicalDurabilityResult::Committed : CanonicalDurabilityResult::Rejected;
            }
        } campaign;
        if (native)
            TES3MP_REQUIRE(reducer.configureDurability(campaign, nullptr, &engine));
        auto joins = AuthenticatedJoinCoordinator::create(
            spawn, testContentManifest(), id<SessionId>(1), *identities, reducer).value();
        auto queuePolicy = OutboundQueuePolicy{};
        if (native)
            queuePolicy.latestRateBurst = 4;
        auto queues = OutboundQueueSet::create(queuePolicy, 2).value();
        FakeAuthentication authentication;
        const auto offer = baseOffer();
        ConnectionSessionCoordinator sessions(clock, observability,
            SessionTimeoutPolicy::create(30'000'000'000, 30'000'000'000, 30'000'000'000).value(), offer,
            authentication, queues, 2, &characters, nullptr, native ? &engine : nullptr);
        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial(), TickEpoch::NextTick);
        auto lifecycle = ServerLifecycleCoordinator::create(30'000'000'000, reducer).value();
        FakeRuntime runtime;
        ServerApplicationWiring wiring{ sessions, joins, crypto, queues, clock, intake, reducer, lifecycle };
        wiring.nativeInventory = native ? &engine : nullptr;
        ServerApplication application(runtime, config, wiring);
        TES3MP_REQUIRE(application.start());

        const auto send = [&](std::uint64_t connection, MessageClass category, MessageKind kind,
                              std::vector<std::byte> payload) {
            runtime.incomingByConnection[id<TransportConnectionId>(connection)].push_back({
                TransportChannel::ReliableOrdered,
                std::get<std::vector<std::byte>>(encodeProtocolFrame(category, kind, payload)) });
        };

        for (std::uint64_t player : { 1, 2 })
        {
            runtime.events.push_back({ TransportEventKind::ConnectionAccepted, TransportFailure::None, {}, {},
                id<TransportConnectionId>(player), {}, TransportSecurity::EncryptedUnauthenticated,
                scope(static_cast<std::byte>(player)) });
            send(player, MessageClass::SessionControl, MessageKind::ClientHello,
                encodeClientHello(ClientHello::fromOffer(offer)));
            TES3MP_REQUIRE(application.pump(intake.nextTick()));
            send(player, MessageClass::SessionControl, MessageKind::AuthenticationRequest,
                encodeAuthenticationRequest(AuthenticationRequest::join(AuthenticationMaterial::create({}).value())));
            TES3MP_REQUIRE(application.pump(intake.nextTick()));
            const auto apply = [&](CharacterCreationChoice choice) {
                TES3MP_REQUIRE(identities->characterProfile(id<PlayerId>(player)) != nullptr);
                auto result = joins.applyCharacterCreation(id<PlayerId>(player), characters,
                    { identities->characterProfile(id<PlayerId>(player))->revision(), std::move(choice) },
                    intake.nextTick());
                TES3MP_REQUIRE(std::holds_alternative<CharacterProfile>(result));
            };
            apply(SetCharacterName{ "Participant" });
            apply(SetCharacterAppearance{ appearance });
            apply(SetCharacterClass{ id<ClassRecordId>(1) });
            apply(SetCharacterBirthsign{ id<BirthsignRecordId>(1) });
        }

        for (std::uint64_t completedCount : { 1, 2 })
        {
            const auto player = reverse ? 3 - completedCount : completedCount;
            runtime.clearSent();
            clock.nanoseconds = completedCount == 1 ? 1'000'000 : 35'000'000;
            const auto before = reducer.canonicalRevision();
            const ClientCharacterCreationCommand complete{ id<SessionId>(player), SessionGeneration::initial(),
                CommandSequence::initial(), id<CommandId>(1), before,
                { identities->characterProfile(id<PlayerId>(player))->revision(), CompleteCharacterCreation{} } };
            if (native)
            {
                engine.rejectProjection = true;
                const auto encoded = std::get<std::vector<std::byte>>(encodeProtocolFrame(
                    MessageClass::ReliableOperation, MessageKind::ClientCharacterCreationCommand,
                    encodeClientCharacterCreationCommand(complete)));
                const auto failed = sessions.dispatch(id<TransportConnectionId>(player),
                    { TransportChannel::ReliableOrdered, encoded }, joins, crypto, intake, intake.nextTick());
                TES3MP_REQUIRE(failed == ConnectionSessionResult::ProtocolRejected);
                TES3MP_REQUIRE(reducer.canonicalRevision() == before);
                TES3MP_REQUIRE(engine.image.at(player - 1) == std::byte{ 1 });
                TES3MP_REQUIRE(identities->characterProfile(id<PlayerId>(player))->lifecycle()
                    == CharacterLifecycle::CreatingCharacter);
                engine.rejectProjection = false;
            }
            send(player, MessageClass::ReliableOperation, MessageKind::ClientCharacterCreationCommand,
                encodeClientCharacterCreationCommand(complete));
            TES3MP_REQUIRE(application.pump(intake.nextTick()));
            TES3MP_REQUIRE(identities->characterProfile(id<PlayerId>(player))->lifecycle()
                == CharacterLifecycle::EstablishedCharacter);
            TES3MP_REQUIRE(reducer.state().findPlayer(id<PlayerId>(player))->transform() == outside);
            if (native)
            {
                clock.nanoseconds += 5'000'000;
                TES3MP_REQUIRE(application.pump(intake.nextTick()));
                bool inventory = false;
                bool combat = false;
                bool profile = false;
                for (std::size_t i = 0; i < runtime.sent.size(); ++i)
                {
                    if (runtime.sentConnections[i].value() != player)
                        continue;
                    const auto frame = std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[i]));
                    if (frame.messageKind() == MessageKind::ReliablePlayerInventoryBaseline)
                        inventory = std::get<ReliablePlayerInventoryBaseline>(
                                        decodeReliablePlayerInventoryBaseline(frame.payload()))
                                        .revision.value()
                            == 2;
                    if (frame.messageKind() == MessageKind::ReliableCharacterProfile)
                    {
                        const auto confirmed
                            = std::get<ReliableCharacterProfile>(decodeReliableCharacterProfile(frame.payload()));
                        profile = confirmed.canonicalRevision == before.next()
                            && confirmed.profile.lifecycle() == CharacterLifecycle::EstablishedCharacter;
                    }
                    if (frame.messageKind() == MessageKind::LatestWinsCombatSnapshot)
                        combat = std::get<LatestWinsCombatSnapshot>(decodeLatestWinsCombatSnapshot(frame.payload()))
                                     .selfHealth()
                            == 2;
                }
                TES3MP_REQUIRE(inventory && combat && profile && engine.image.at(player - 1) == std::byte{ 2 }
                    && engine.projected >= 4);
            }
            ++clock.nanoseconds;
            TES3MP_REQUIRE(application.pump(intake.nextTick()));
            runtime.clearSent();
            clock.nanoseconds = completedCount == 1 ? 34'000'000 : 67'000'000;
            TES3MP_REQUIRE(application.pump(intake.nextTick()));
            std::array<bool, 2> views{};
            std::array<bool, 2> observations{};
            for (std::size_t index = 0; index < runtime.sent.size(); ++index)
            {
                const auto frame = std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[index]));
                const auto target = runtime.sentConnections[index].value() - 1;
                if (frame.messageKind() == MessageKind::CompactWorldSnapshotChunk)
                {
                    const auto chunk = decodeCompactWorldSnapshotChunk(frame.payload());
                    TES3MP_REQUIRE(chunk && chunk->canonicalRevision > before);
                    views.at(target) = true;
                }
                if (frame.messageKind() == MessageKind::ReliableObservationBatch)
                {
                    const auto batch = std::get<ReliableObservationBatch>(
                        decodeReliableObservationBatch(frame.payload()));
                    TES3MP_REQUIRE(batch.changes().size() == 1
                        && batch.changes().front().kind
                            == (completedCount == 1 ? ObservationChangeKind::Leave : ObservationChangeKind::Enter));
                    observations.at(target) = true;
                }
            }
            TES3MP_REQUIRE(views[0] && views[1] && observations[0] && observations[1]);
        }

        if (controls)
        {
            const auto sample = [&](std::uint32_t sequence, std::uint64_t player = 1, bool staleEpoch = false) {
                const auto* entity = reducer.state().findPlayer(id<PlayerId>(player));
                CompactPlayerControls payload;
                payload.observedCanonicalRevision = reducer.canonicalRevision().value();
                payload.expectedAuthorityEpoch
                    = staleEpoch ? entity->authorityEpoch().next()->value() : entity->authorityEpoch().value();
                payload.samples.push_back(CompactControlInput{
                    sequence, sequence, LocomotionMode::Walk, zero, PlayerMovementControls{} });
                return std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::PlayerControlSample,
                    MessageKind::CompactPlayerControls, encodeCompactPlayerControls(payload)));
            };
            const auto first = sample(9);
            const auto last = sample(12);
            auto& incoming = runtime.incomingByConnection[id<TransportConnectionId>(1)];
            incoming.push_back({ TransportChannel::PlayerControlLatest, first });
            incoming.push_back({ TransportChannel::PlayerControlLatest, last });
            incoming.push_back({ TransportChannel::PlayerControlLatest, first });
            TES3MP_REQUIRE(application.pump(intake.nextTick()) && engine.appliedControls.empty());
            clock.nanoseconds = 101'000'000;
            TES3MP_REQUIRE(
                application.pump(intake.nextTick()) && engine.appliedControls == std::vector<std::uint64_t>{ 12 });
            incoming.push_back({ TransportChannel::PlayerControlLatest, last });
            incoming.push_back({ TransportChannel::PlayerControlLatest, sample(13, 1, true) });
            const auto* entity = reducer.state().findPlayer(id<PlayerId>(1));
            const auto reliable = ReliableOperation::create(
                ReliableOperationHeader(ClientCommandHeader(id<SessionId>(1), SessionGeneration::initial(),
                                            CommandSequence::initial(), id<CommandId>(1), reducer.canonicalRevision()),
                    EntityPrecondition(entity->entityId(), entity->entityRevision(), entity->authorityEpoch())),
                PlayerRespawnRequest{ 1 });
            send(1, MessageClass::ReliableOperation, MessageKind::ReliableOperation,
                encodeReliableOperation(std::get<ReliableOperation>(reliable)));
            clock.nanoseconds = 134'000'000;
            TES3MP_REQUIRE(
                application.pump(intake.nextTick()) && engine.appliedControls == std::vector<std::uint64_t>{ 12 });
            TES3MP_REQUIRE(reducer.state().findActiveSession(id<SessionId>(1))->highestContiguousFinalizedCommand()
                == CommandSequence::initial());
            // Sending CompactPlayerControls with regressed inputTick rejects and closes the connection.
            entity = reducer.state().findPlayer(id<PlayerId>(1));
            TES3MP_REQUIRE(entity != nullptr);
            CompactPlayerControls regressed;
            regressed.observedCanonicalRevision = reducer.canonicalRevision().value();
            regressed.expectedAuthorityEpoch = entity->authorityEpoch().value();
            regressed.samples.push_back(
                CompactControlInput{ 13, 10, LocomotionMode::Walk, zero, PlayerMovementControls{} });
            incoming.push_back({ TransportChannel::PlayerControlLatest,
                std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::PlayerControlSample,
                    MessageKind::CompactPlayerControls, encodeCompactPlayerControls(regressed))) });
            TES3MP_REQUIRE(application.pump(intake.nextTick()) && !sessions.session(id<TransportConnectionId>(1))
                && !reducer.state().findActiveSession(id<SessionId>(1)));
            // Wrong channel on connection 2 also disconnects cleanly.
            runtime.incomingByConnection[id<TransportConnectionId>(2)].push_back(
                { TransportChannel::PresentationLatest, sample(14, 2) });
            TES3MP_REQUIRE(
                application.pump(intake.nextTick()) && sessions.size() == 0 && reducer.state().activeSessions().empty());
        }
        TES3MP_REQUIRE(application.stop());
    }

    struct ScalableMockNativeService final : ServerApp::NativeInventoryService
    {
        struct State
        {
            std::map<PlayerId, std::vector<CanonicalItemStack>> playerStacks;
            std::map<PlayerId, std::uint64_t> playerRevisions;
            std::map<ContainerId, std::vector<CanonicalItemStack>> containerStacks;
            std::map<ContainerId, std::uint64_t> containerRevisions;
            std::vector<GroundItemInterestMember> groundItems;
            std::uint64_t groundRevision = 1;
            std::byte marker = std::byte{ 1 };
        };

        CellId cell = interiorCell();
        State current;
        std::array<std::byte, 1> imageBytes{ std::byte{ 1 } };

        ScalableMockNativeService()
        {
            current.containerStacks[id<ContainerId>(1)] = {
                CanonicalItemStack{ id<ItemStackId>(10), id<ItemPrototypeId>(1), 1, 0, 0, std::nullopt },
                CanonicalItemStack{ id<ItemStackId>(11), id<ItemPrototypeId>(2), 1, 0, 0, std::nullopt },
            };
            current.containerRevisions[id<ContainerId>(1)] = 1;
            current.containerStacks[id<ContainerId>(2)] = {};
            current.containerRevisions[id<ContainerId>(2)] = 1;
        }

        struct Candidate final : PreparedNativeInventory
        {
            ScalableMockNativeService& service;
            State next;
            std::vector<NativePlayerMotion> motions;
            bool invChanged = false;
            std::array<std::byte, 1> nextBytes{};

            Candidate(ScalableMockNativeService& owner, State state, bool inventoryMutated)
                : service(owner)
                , next(std::move(state))
                , invChanged(inventoryMutated)
            {
                next.marker = static_cast<std::byte>(std::to_integer<std::uint8_t>(next.marker) + 1);
                nextBytes[0] = next.marker;
            }
            bool changesInventory() const noexcept override { return invChanged; }
            std::span<const NativePlayerMotion> playerMotions() const override { return motions; }
            CanonicalDurabilityResult commit(const NativeInventoryCommit& persist) noexcept override
            {
                const auto result = persist(nextBytes);
                if (result == CanonicalDurabilityResult::Committed)
                {
                    service.current = std::move(next);
                    service.imageBytes = nextBytes;
                }
                return result;
            }
        };

        std::span<const std::byte> inventoryImage() const noexcept override { return imageBytes; }

        std::unique_ptr<PreparedNativeInventory> prepareInventory(
            const CanonicalServerState& players, const ServerCommandProposal& command) override
        {
            const auto* invCmd = std::get_if<InventoryCommandProposal>(&command.payload());
            if (!invCmd)
                return {};
            const auto* session = players.findActiveSession(command.sessionId());
            if (!session)
                return {};
            const auto& tx = invCmd->command();
            const PlayerId playerId = session->playerId();
            State next = current;
            if (tx.kind == InventoryTransactionKind::TakeFromContainer && tx.containerId)
            {
                auto& stacks = next.containerStacks[*tx.containerId];
                const auto it = std::ranges::find_if(
                    stacks, [&](const auto& s) { return tx.stackId && s.stackId == *tx.stackId; });
                if (it == stacks.end())
                    return {};
                next.playerStacks[playerId].push_back(*it);
                stacks.erase(it);
                next.playerRevisions[playerId] = std::max<std::uint64_t>(1, next.playerRevisions[playerId]) + 1;
                next.containerRevisions[*tx.containerId] += 1;
                return std::make_unique<Candidate>(*this, std::move(next), true);
            }
            if (tx.kind == InventoryTransactionKind::DropItem)
            {
                auto& stacks = next.playerStacks[playerId];
                const auto it = std::ranges::find_if(
                    stacks, [&](const auto& s) { return tx.stackId && s.stackId == *tx.stackId; });
                if (it == stacks.end())
                    return {};
                next.groundRevision += 1;
                next.groundItems.push_back(GroundItemInterestMember{
                    *it, tx.interactionOrigin, id<WorldItemRevision>(next.groundRevision) });
                stacks.erase(it);
                next.playerRevisions[playerId] = std::max<std::uint64_t>(1, next.playerRevisions[playerId]) + 1;
                return std::make_unique<Candidate>(*this, std::move(next), true);
            }
            return {};
        }

        std::unique_ptr<PreparedNativeInventory> prepareNativeTick(const CanonicalServerState& players, ServerTick,
            float, std::unique_ptr<PreparedNativeInventory> command, const CanonicalWorldState*,
            std::optional<WaitRestRequest>, std::span<const ServerCommandProposal> controls) override
        {
            std::unique_ptr<Candidate> cand;
            if (command)
                cand.reset(dynamic_cast<Candidate*>(command.release()));
            if (!cand)
                cand = std::make_unique<Candidate>(*this, current, false);
            for (const auto& proposal : controls)
            {
                const auto* session = players.findActiveSession(proposal.sessionId());
                const auto* p = session ? players.findPlayer(session->playerId()) : nullptr;
                if (!p)
                    continue;
                const auto pos = p->transform().position();
                const Transform moved(p->transform().cell(), Position3(pos.x() + 1024, pos.y(), pos.z()),
                    p->transform().orientation());
                cand->motions.push_back(NativePlayerMotion{
                    p->playerId(), moved, LinearVelocity3(1024, 0, 0), LocomotionMode::Walk, PlayerPhysicsBaseline{} });
            }
            return cand;
        }

        std::optional<ServerApp::InventoryInterestDelivery> projectInventory(const CanonicalServerState& players,
            SessionId target, ServerTick tick, CanonicalRevision revision,
            const PreparedNativeInventory* candidate = nullptr) const override
        {
            const auto* session = players.findActiveSession(target);
            if (!session)
                return {};
            const auto* staged = dynamic_cast<const Candidate*>(candidate);
            const State& st = staged ? staged->next : current;
            const PlayerId self = session->playerId();
            const InventoryBaselineHeader header{ target, session->sessionGeneration(), tick, revision };

            const auto prIt = st.playerRevisions.find(self);
            std::vector<CanonicalItemStack> selfStacks;
            if (const auto psIt = st.playerStacks.find(self); psIt != st.playerStacks.end())
                selfStacks = psIt->second;
            ReliablePlayerInventoryBaseline selfInv{
                header, self, id<InventoryRevision>(prIt != st.playerRevisions.end() ? prIt->second : 1),
                std::move(selfStacks), {} };

            std::vector<ReliableContainerInventoryBaseline> containers;
            for (const auto& [cid, stacks] : st.containerStacks)
            {
                containers.push_back(ReliableContainerInventoryBaseline{ header, cid, cell,
                    Position3(cid.value() == 1 ? 20 : 40, 20, 30), id<ContainerRevision>(st.containerRevisions.at(cid)),
                    0, stacks });
            }

            std::vector<ReliableGroundItemBaseline> ground{
                ReliableGroundItemBaseline{ header, cell, st.groundItems } };

            std::vector<PublicEquipmentMember> members;
            for (const auto& s : players.activeSessions())
                members.push_back(PublicEquipmentMember{ s.playerId(), {} });
            auto equipment = std::get<LatestWinsEquipmentSnapshot>(LatestWinsEquipmentSnapshot::create(
                target, session->sessionGeneration(), tick, revision, members));
            return ServerApp::InventoryInterestDelivery{
                target, { std::move(selfInv) }, std::move(containers), std::move(ground), std::move(equipment) };
        }

        std::optional<LatestWinsCombatSnapshot> projectCombat(const CanonicalServerState& players, SessionId target,
            ServerTick tick, CanonicalRevision revision, const PreparedNativeInventory* = nullptr) const override
        {
            const auto* session = players.findActiveSession(target);
            if (!session)
                return {};
            std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> skills{};
            for (std::size_t i = 0; i < skills.size(); ++i)
                skills[i].skill = static_cast<ReplicatedCombatSkill>(i);
            auto result = LatestWinsCombatSnapshot::create(target, session->sessionGeneration(), tick, revision,
                session->playerId(), CombatRevision::initial(), 50.f, 50.f, 100.f, 100.f, 50.f, 50.f, false, {},
                skills);
            return std::get<LatestWinsCombatSnapshot>(std::move(result));
        }
    };
}

TES3MP_TEST_CASE("server_app.config_and_password")
{
    using namespace TES3MP::ServerApp;
    const auto cfgText = validConfigText();
    auto result = parseServerConfig(cfgText);
    TES3MP_REQUIRE(std::holds_alternative<ServerConfig>(result));
    const auto& config = std::get<ServerConfig>(result);
    TES3MP_REQUIRE(config.endpoint.address() == "127.0.0.1" && config.endpoint.port() == 25565);
    TES3MP_REQUIRE(config.tickIntervalMilliseconds == 16 && config.disconnectGraceMilliseconds == 30000);
    TES3MP_REQUIRE(config.playerIdentityFile == std::filesystem::path("players.txt"));
    TES3MP_REQUIRE(config.nativeInventoryFile == std::filesystem::path("native-world.t3p"));
    TES3MP_REQUIRE(config.saveIntervalMilliseconds == 600'000 && config.maxConnections == 64
        && config.clearBountyOnGuardDeath);
    const std::vector<Position3> expectedSpawns{ Position3(-10, 20, 30), Position3(40, 50, 60) };
    TES3MP_REQUIRE(config.spawnPositions == expectedSpawns);
    TES3MP_REQUIRE(config.contentManifest.movementProfile().speed(LocomotionMode::Sneak) == 1024
        && config.contentManifest.movementProfile().speed(LocomotionMode::Jump) == 4096);

    for (const auto& invalid : { std::string{}, std::string("unknown = x\n"), cfgText + "port = 2\n",
             std::string("bind_address = host\nport = 1\ntick_interval_ms = 1\n"
                         "disconnect_grace_ms = 0\njoin_password_file = p\n"),
             std::string("bind_address = 127.0.0.1 # no inline comment\nport = 1\n"
                         "tick_interval_ms = 1\ndisconnect_grace_ms = 0\njoin_password_file = p\n") })
        TES3MP_REQUIRE(std::holds_alternative<ConfigError>(parseServerConfig(invalid)));

    TES3MP_REQUIRE(std::holds_alternative<ConfigError>(parseServerConfig(std::string(MaximumConfigBytes + 1, 'x'))));
    TES3MP_REQUIRE(std::holds_alternative<ConfigError>(parseServerConfig(std::string(MaximumConfigLineBytes + 1, 'x'))));
    TES3MP_REQUIRE(std::holds_alternative<ConfigError>(parseServerConfig(std::string("\xc0\x80", 2))));

    auto invalidMovement = cfgText;
    invalidMovement.replace(invalidMovement.find("sneak:1024;walk:4097;run:8192;jump:4096"),
        std::string("sneak:1024;walk:4097;run:8192;jump:4096").size(), "sneak:4097;walk:1024;run:8192;jump:4096");
    TES3MP_REQUIRE(std::holds_alternative<ConfigError>(parseServerConfig(invalidMovement)));

    auto invalidSpawns = cfgText;
    invalidSpawns.replace(invalidSpawns.find("-10:20:30;40:50:60"), std::string("-10:20:30;40:50:60").size(), "1:2");
    TES3MP_REQUIRE(std::holds_alternative<ConfigError>(parseServerConfig(invalidSpawns)));

    TES3MP_REQUIRE(std::holds_alternative<ConfigError>(parseServerConfig(cfgText + "max_connections = 0\n")));
    const auto customMax = parseServerConfig(cfgText + "max_connections = 32\n");
    TES3MP_REQUIRE(
        std::holds_alternative<ServerConfig>(customMax) && std::get<ServerConfig>(customMax).maxConnections == 32);

    const auto clearOffFalse = parseServerConfig(cfgText + "clear_bounty_on_guard_death = false\n");
    TES3MP_REQUIRE(std::holds_alternative<ServerConfig>(clearOffFalse)
        && !std::get<ServerConfig>(clearOffFalse).clearBountyOnGuardDeath);
    const auto clearOffZero = parseServerConfig(cfgText + "clear_bounty_on_guard_death = 0\n");
    TES3MP_REQUIRE(std::holds_alternative<ServerConfig>(clearOffZero)
        && !std::get<ServerConfig>(clearOffZero).clearBountyOnGuardDeath);
    const auto clearOnTrue = parseServerConfig(cfgText + "clear_bounty_on_guard_death = true\n");
    TES3MP_REQUIRE(std::holds_alternative<ServerConfig>(clearOnTrue)
        && std::get<ServerConfig>(clearOnTrue).clearBountyOnGuardDeath);
    const auto clearOnOne = parseServerConfig(cfgText + "clear_bounty_on_guard_death = 1\n");
    TES3MP_REQUIRE(std::holds_alternative<ServerConfig>(clearOnOne)
        && std::get<ServerConfig>(clearOnOne).clearBountyOnGuardDeath);
    TES3MP_REQUIRE(
        std::holds_alternative<ConfigError>(parseServerConfig(cfgText + "clear_bounty_on_guard_death = maybe\n")));
    TES3MP_REQUIRE(std::holds_alternative<ConfigError>(
        parseServerConfig(cfgText + "clear_bounty_on_guard_death = true\nclear_bounty_on_guard_death = false\n")));

    const auto temporary = std::filesystem::temp_directory_path() / "tes3mp-server-password-test";
    {
        std::ofstream stream(temporary, std::ios::binary);
        stream << "secret\r\n";
    }
    auto password = loadJoinPassword(temporary);
    TES3MP_REQUIRE(std::holds_alternative<AuthenticationMaterial>(password)
        && std::get<AuthenticationMaterial>(password).size() == 6);
    {
        std::ofstream stream(temporary, std::ios::binary);
    }
    auto emptyPassword = loadJoinPassword(temporary);
    TES3MP_REQUIRE(std::holds_alternative<AuthenticationMaterial>(emptyPassword)
        && std::get<AuthenticationMaterial>(emptyPassword).empty());
    std::filesystem::remove(temporary);
    TES3MP_REQUIRE(std::holds_alternative<ConfigError>(loadJoinPassword(temporary)));
}

TES3MP_TEST_CASE("server_app.player_identity_file")
{
    using namespace TES3MP::ServerApp;
    const auto identityPath = std::filesystem::temp_directory_path() / "tes3mp-server-player-identities-test";
    std::filesystem::remove(identityPath);
    auto identityFileResult = PlayerIdentityFile::open(identityPath);
    TES3MP_REQUIRE(std::holds_alternative<std::unique_ptr<PlayerIdentityFile>>(identityFileResult));
    auto identityFile = std::move(std::get<std::unique_ptr<PlayerIdentityFile>>(identityFileResult));
    CredentialDigest identityDigest;
    identityDigest.bytes.fill(std::byte{ 0x4a });
    const auto zeroTurn = Turn32::fromValue(0);
    const CanonicalPlayerEntityState savedIdentityPlayer(id<PlayerId>(3), id<EntityId>(5), id<AppearanceId>(7),
        Transform(interiorCell(), Position3(100, 200, 300), Orientation3(zeroTurn, zeroTurn, zeroTurn)),
        LinearVelocity3(1, 2, 3), id<EntityRevision>(4), id<AuthorityEpoch>(2), id<ServerTick>(8), LocomotionMode::Run);
    CharacterDerivedState savedDerived;
    savedDerived.attributes.fill(40);
    savedDerived.skills.fill(5);
    savedDerived.startingSpells = { id<SpellRecordId>(41) };
    auto savedCharacter = CharacterProfile::restore(CharacterLifecycle::EstablishedCharacter,
        CharacterCreationPhase::Complete, "Nerevar",
        CharacterAppearance{ id<RaceRecordId>(11), id<HeadRecordId>(12), id<HairRecordId>(13), CharacterSex::Male },
        CharacterClass{ id<ClassRecordId>(21) }, id<BirthsignRecordId>(31), std::move(savedDerived),
        std::vector<StartingItem>{ { id<ItemPrototypeId>(51), 1, 3 } }, id<CharacterProfileRevision>(6));
    TES3MP_REQUIRE(savedCharacter.has_value());
    const std::array identityRecords{ PersistedPlayerIdentity{
        { id<PlayerId>(3), id<EntityId>(5), id<AppearanceId>(7), testContentManifestId() }, identityDigest,
        savedIdentityPlayer, *savedCharacter, "Nerevar" } };
    TES3MP_REQUIRE(identityFile->replace(identityRecords));
    auto identityTemporaryPath = identityPath;
    identityTemporaryPath += ".tmp";
    TES3MP_REQUIRE(!std::filesystem::exists(identityTemporaryPath));
    auto reopenedResult = PlayerIdentityFile::open(identityPath);
    TES3MP_REQUIRE(std::holds_alternative<std::unique_ptr<PlayerIdentityFile>>(reopenedResult));
    auto reopened = std::move(std::get<std::unique_ptr<PlayerIdentityFile>>(reopenedResult));
    TES3MP_REQUIRE(reopened->records().size() == 1 && reopened->records()[0] == identityRecords[0]);

    auto unsafeIdentity = identityRecords[0];
    unsafeIdentity.characterProfile = CharacterProfile::fresh();
    TES3MP_REQUIRE(!identityFile->replace(std::span<const PersistedPlayerIdentity>(&unsafeIdentity, 1)));
    auto unchangedResult = PlayerIdentityFile::open(identityPath);
    TES3MP_REQUIRE(std::holds_alternative<std::unique_ptr<PlayerIdentityFile>>(unchangedResult)
        && std::get<std::unique_ptr<PlayerIdentityFile>>(unchangedResult)->records()[0] == identityRecords[0]);

    for (const auto* badHeader : { "TES3MP_PLAYER_IDENTITIES_V1\n", "TES3MP_PLAYER_IDENTITIES_V4\n",
             "TES3MP_PLAYER_IDENTITIES_V6\n" })
    {
        std::ofstream stream(identityPath, std::ios::binary | std::ios::trunc);
        stream << badHeader;
        stream.close();
        TES3MP_REQUIRE(std::get<PlayerIdentityFileError>(PlayerIdentityFile::open(identityPath))
            == PlayerIdentityFileError::UnsupportedVersion);
    }
    {
        std::ofstream stream(identityPath, std::ios::binary | std::ios::trunc);
        stream << "TES3MP_PLAYER_IDENTITIES_V5\n";
    }
    TES3MP_REQUIRE(std::holds_alternative<std::unique_ptr<PlayerIdentityFile>>(PlayerIdentityFile::open(identityPath)));
    std::filesystem::remove(identityPath);
}

TES3MP_TEST_CASE("server_app.queue_telemetry_and_protocol_profile")
{
    using namespace TES3MP::ServerApp;
    QueueDrainTelemetry telemetry;
    const auto record = [&](TransportTelemetryKind kind, TransportChannel channel, std::uint64_t value) {
        TES3MP_REQUIRE(telemetry.tryRecord({ kind, TransportTelemetryDirection::Outbound, channel, value })
            == TransportTelemetryResult::Accepted);
    };
    record(TransportTelemetryKind::QueuedMessages, TransportChannel::ReliableOrdered, 3);
    record(TransportTelemetryKind::QueuedBytes, TransportChannel::ReliableOrdered, 30);
    record(TransportTelemetryKind::QueuedMessages, TransportChannel::LatestWins, 1);
    record(TransportTelemetryKind::QueuedBytes, TransportChannel::LatestWins, 10);
    TES3MP_REQUIRE(!telemetry.takeDrainEvidence());
    record(TransportTelemetryKind::QueuedMessages, TransportChannel::ReliableOrdered, 0);
    record(TransportTelemetryKind::QueuedBytes, TransportChannel::ReliableOrdered, 0);
    record(TransportTelemetryKind::QueuedMessages, TransportChannel::LatestWins, 0);
    record(TransportTelemetryKind::QueuedBytes, TransportChannel::LatestWins, 0);
    const auto evidence = telemetry.takeDrainEvidence();
    TES3MP_REQUIRE(evidence && evidence->reliableHighWaterMessages == 3 && evidence->reliableHighWaterBytes == 30
        && evidence->latestHighWaterMessages == 1 && evidence->latestHighWaterBytes == 10
        && !telemetry.takeDrainEvidence());

    static_assert(ServerProtocolMajor == CurrentProtocolMajor && ServerProtocolMinor == CurrentProtocolMinor);
    static_assert(SourceAuthenticationBurst == 8 && GlobalAuthenticationBurst == 128
        && AuthenticationRefillMilliseconds == 1'000 && DefaultConnectionCapacity == 64);
    static_assert(!disconnectGraceAccepted(MinimumResumeTokenLifetimeMilliseconds - 1));
    static_assert(disconnectGraceAccepted(MinimumResumeTokenLifetimeMilliseconds));
    static_assert(disconnectGraceAccepted(MaximumResumeTokenLifetimeMilliseconds));
    static_assert(!disconnectGraceAccepted(MaximumResumeTokenLifetimeMilliseconds + 1));
}

TES3MP_TEST_CASE("server_app.interest_and_resume_context")
{
    using namespace TES3MP::ServerApp;
    const auto before = fixtureState(false);
    const auto after = fixtureState(true);
    auto baseline = projectInterestBaseline(
        before, id<SessionId>(1), id<ServerTick>(4), id<CanonicalRevision>(4), id<CanonicalStateVersion>(4));
    TES3MP_REQUIRE(baseline && baseline->baseline.members().size() == 2 && baseline->view.view().entries().size() == 2);
    TES3MP_REQUIRE(sharesInterest(before, id<SessionId>(1), id<SessionId>(2)));
    TES3MP_REQUIRE(!sharesInterest(after, id<SessionId>(1), id<SessionId>(2)));

    auto projected = projectInterestChanges(before, after, id<ServerTick>(4), id<CanonicalRevision>(4));
    TES3MP_REQUIRE(projected && projected->size() == 2);
    TES3MP_REQUIRE((*projected)[0].targetSession == id<SessionId>(1));
    TES3MP_REQUIRE((*projected)[0].observations.changes().size() == 1
        && (*projected)[0].observations.changes()[0]
            == ObservationChange{ id<PlayerId>(2), id<EntityId>(2), ObservationChangeKind::Leave });
    TES3MP_REQUIRE((*projected)[0].view.view().entries().size() == 1
        && (*projected)[0].view.view().entries()[0].playerId() == id<PlayerId>(1));
    TES3MP_REQUIRE((*projected)[1].observations.changes().size() == 1
        && (*projected)[1].observations.changes()[0]
            == ObservationChange{ id<PlayerId>(1), id<EntityId>(1), ObservationChangeKind::Leave });
    TES3MP_REQUIRE(projectInterestChanges(after, after, id<ServerTick>(5), id<CanonicalRevision>(5))->empty());

    const std::array remainingPlayers{ before.players()[0] };
    const std::array remainingSessions{ before.activeSessions()[0] };
    const auto expired = std::get<CanonicalServerState>(createCanonicalServerState(remainingPlayers, remainingSessions));
    auto expirationOutput = projectInterestChanges(before, expired, id<ServerTick>(5), id<CanonicalRevision>(5));
    TES3MP_REQUIRE(expirationOutput && expirationOutput->size() == 1
        && (*expirationOutput)[0].targetSession == id<SessionId>(1)
        && (*expirationOutput)[0].observations.changes().size() == 1
        && (*expirationOutput)[0].observations.changes()[0]
            == ObservationChange{ id<PlayerId>(2), id<EntityId>(2), ObservationChangeKind::Leave });

    auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 1);
    const auto connection = TransportConnectionId::initial();
    TES3MP_REQUIRE(queues && queues->attach(connection) == TransportResult::Accepted);
    TES3MP_REQUIRE(admitInterestChange(*queues, connection, (*projected)[0]));
    FakeRuntime runtime;
    TES3MP_REQUIRE(queues->pump(runtime, connection, 0) == OutboundPumpResult::Progress);
    TES3MP_REQUIRE(runtime.sent.size() == 2);
    TES3MP_REQUIRE(std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[0])).messageKind()
        == MessageKind::ReliableObservationBatch);
    TES3MP_REQUIRE(std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[1])).messageKind()
        == MessageKind::LatestWinsSnapshot);

    auto blockedPolicy = OutboundQueuePolicy{};
    blockedPolicy.reliableMessages = 0;
    auto blocked = OutboundQueueSet::create(blockedPolicy, 1);
    TES3MP_REQUIRE(blocked->attach(connection) == TransportResult::Accepted);
    TES3MP_REQUIRE(!admitInterestChange(*blocked, connection, (*projected)[0]));
    TES3MP_REQUIRE(blocked->pump(runtime, connection, 1) == OutboundPumpResult::Idle);

    const auto negotiated = std::get<ServerHello>(negotiateClientHello(ClientHello::fromOffer(baseOffer()), baseOffer()));
    RecordingCrypto first;
    RecordingCrypto second;
    const auto firstContext = makeResumeTokenContext(negotiated, first);
    const auto secondContext = makeResumeTokenContext(negotiated, second);
    TES3MP_REQUIRE(firstContext && secondContext && *firstContext == *secondContext);
    TES3MP_REQUIRE(first.inputs.size() == 2);
    const auto expectedContent = negotiated.contentManifest().bytes();
    TES3MP_REQUIRE(first.inputs[1] == std::vector<std::byte>(expectedContent.begin(), expectedContent.end()));

    const auto withPose = std::get<ServerHello>(negotiateClientHello(ClientHello::fromOffer(poseOffer()), poseOffer()));
    RecordingCrypto changed;
    const auto changedContext = makeResumeTokenContext(withPose, changed);
    TES3MP_REQUIRE(
        changedContext && changedContext->protocol != firstContext->protocol && changedContext->content == firstContext->content);

    RecordingCrypto failed;
    failed.failOnCall = 2;
    TES3MP_REQUIRE(!makeResumeTokenContext(negotiated, failed));
}

TES3MP_TEST_CASE("server_app.weather_and_world_time")
{
    using namespace TES3MP::ServerApp;
    {
        const auto resumedGeneration = *SessionGeneration::initial().next();
        const auto players = fixtureState(false, resumedGeneration);
        const auto initial = fixtureWeatherWorld();
        auto baseline
            = projectWeatherBaseline(players, initial, id<SessionId>(1), id<ServerTick>(4), id<CanonicalRevision>(7));
        TES3MP_REQUIRE(baseline && baseline->chunks.size() == 1);
        const auto& baselineChunk = baseline->chunks.front();
        TES3MP_REQUIRE(baselineChunk.header().completeBaseline
            && baselineChunk.header().targetSessionGeneration == resumedGeneration
            && baselineChunk.header().canonicalRevision == id<CanonicalRevision>(7)
            && baselineChunk.regions().size() == 1 && baselineChunk.regions()[0].currentWeather == id<WeatherId>(1));

        auto timeBaseline
            = projectWorldTimeBaseline(players, initial, id<SessionId>(1), id<ServerTick>(4), id<CanonicalRevision>(7));
        TES3MP_REQUIRE(timeBaseline && timeBaseline->completeBaseline
            && timeBaseline->targetSessionGeneration == resumedGeneration && timeBaseline->time == initial.time());
        auto timeUpdate = projectWorldTimeUpdate(
            initial, id<SessionId>(1), resumedGeneration, id<ServerTick>(5), id<CanonicalRevision>(8));
        TES3MP_REQUIRE(timeUpdate && !timeUpdate->completeBaseline && timeUpdate->time == initial.time());

        auto changedValue = setCanonicalWeather(
            initial, id<WeatherRegionId>(1), WeatherRevision::initial(), id<WeatherId>(2), id<ServerTick>(5));
        const auto* changed = std::get_if<CanonicalWorldState>(&changedValue);
        TES3MP_REQUIRE(changed != nullptr);
        auto update = projectWeatherUpdate(
            initial, *changed, id<SessionId>(1), resumedGeneration, id<ServerTick>(5), id<CanonicalRevision>(8));
        TES3MP_REQUIRE(update && update->chunks.size() == 1 && !update->chunks[0].header().completeBaseline
            && update->chunks[0].regions().size() == 1
            && update->chunks[0].regions()[0].targetWeather == id<WeatherId>(2)
            && update->chunks[0].regions()[0].transitionStartTick == id<ServerTick>(5)
            && update->chunks[0].regions()[0].transitionEndTick == id<ServerTick>(8));

        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 1);
        const auto connection = TransportConnectionId::initial();
        TES3MP_REQUIRE(queues && queues->attach(connection) == TransportResult::Accepted);
        const std::array<std::byte, 1> filler{};
        for (std::size_t index = 0; index < OutboundQueuePolicy::MaxReliableMessages; ++index)
            TES3MP_REQUIRE(queues->enqueue(connection, TransportChannel::ReliableOrdered, filler) == TransportResult::Accepted);
        std::vector<std::vector<std::byte>> frames;
        std::vector<OutboundQueueSet::AtomicMessage> messages;
        frames.reserve(update->chunks.size());
        messages.reserve(update->chunks.size());
        TES3MP_REQUIRE(appendWeatherMessages(frames, messages, connection, *update));
        TES3MP_REQUIRE(queues->enqueueMessagesAtomically(messages) == TransportResult::WouldBlock);
        FakeRuntime runtime;
        std::size_t drained = 0;
        while (queues->hasPending(connection) == true)
        {
            TES3MP_REQUIRE(queues->pump(runtime, connection, drained) == OutboundPumpResult::Progress);
            ++drained;
        }
        TES3MP_REQUIRE(runtime.sent.size() == OutboundQueuePolicy::MaxReliableMessages);
    }
    {
        const auto config = parsedConfig();
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        FakeAuthentication authentication;
        RecordingCrypto crypto;
        FakeRuntime runtime;
        WeatherDurabilityProbe durability;
        durability.runtime = &runtime;
        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 1);
        auto timeouts = *SessionTimeoutPolicy::create(1'000'000'000, 1'000'000'000, 1'000'000'000);
        auto world = fixtureWeatherWorld();
        CanonicalCommandReducer reducer(
            std::get<CanonicalServerState>(createCanonicalServerState({}, {})), observability, testContentManifest());
        TES3MP_REQUIRE(reducer.configureDurability(durability, &world));
        auto joins = joinCoordinator(reducer);
        ConnectionSessionCoordinator sessions(
            clock, observability, timeouts, baseOffer(), authentication, *queues, 1, nullptr, &world);
        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
        auto lifecycle = ServerLifecycleCoordinator::create(config.disconnectGraceMilliseconds * 1'000'000, reducer);
        TES3MP_REQUIRE(lifecycle.has_value());
        ServerApplicationWiring wiring{ sessions, joins, crypto, *queues, clock, intake, reducer, *lifecycle };
        wiring.world = &world;
        ServerApplication application(runtime, config, wiring);
        const auto connection = TransportConnectionId::initial();
        runtime.events.push_back({ TransportEventKind::ConnectionAccepted, TransportFailure::None, std::nullopt,
            std::nullopt, connection, std::nullopt, TransportSecurity::EncryptedUnauthenticated, scope(std::byte{ 11 }) });
        runtime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ClientHello,
                encodeClientHello(ClientHello::fromOffer(baseOffer())))) });
        TES3MP_REQUIRE(application.start());
        TES3MP_REQUIRE(application.pump(ServerTick::initial()));
        auto material = AuthenticationMaterial::create({});
        runtime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
                MessageKind::AuthenticationRequest,
                encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material))))) });
        TES3MP_REQUIRE(application.pump(ServerTick::initial()));
        bool sawJoinBaseline = false;
        for (const auto& bytes : runtime.sent)
        {
            const auto decoded = decodeProtocolFrame(bytes);
            const auto* frame = std::get_if<DecodedFrame>(&decoded);
            sawJoinBaseline = sawJoinBaseline || (frame && frame->messageKind() == MessageKind::ReliableWeatherState);
        }
        TES3MP_REQUIRE(sawJoinBaseline && durability.commits != 0 && !durability.weatherSentBeforeAcknowledgement);

        runtime.clearSent();
        durability.weatherSentBeforeAcknowledgement = false;
        clock.nanoseconds = 200'000'000;
        TES3MP_REQUIRE(application.pump(id<ServerTick>(5)));
        TES3MP_REQUIRE(application.pump(id<ServerTick>(6)));
        bool sawRevisionedUpdate = false;
        for (const auto& bytes : runtime.sent)
        {
            const auto decoded = decodeProtocolFrame(bytes);
            const auto* frame = std::get_if<DecodedFrame>(&decoded);
            if (!frame || frame->messageKind() != MessageKind::ReliableWeatherState)
                continue;
            const auto weather = decodeReliableWeatherState(frame->payload());
            const auto* state = std::get_if<ReliableWeatherState>(&weather);
            sawRevisionedUpdate = sawRevisionedUpdate
                || (state && !state->header().completeBaseline
                    && state->header().canonicalRevision == reducer.canonicalRevision()
                    && state->regions()[0].revision > WeatherRevision::initial());
        }
        TES3MP_REQUIRE(sawRevisionedUpdate && !durability.weatherSentBeforeAcknowledgement);
    }
}

TES3MP_TEST_CASE("server_app.application_lifecycle_and_vr_pose")
{
    using namespace TES3MP::ServerApp;
    const auto config = parsedConfig();
    {
        FakeRuntime runtime;
        ServerApplication application(runtime, config);
        TES3MP_REQUIRE(application.start() && application.pump() && application.stop());
        TES3MP_REQUIRE(runtime.calls == "LPSX");
        TES3MP_REQUIRE(application.stop() && runtime.calls == "LPSX");

        FakeRuntime rejected;
        rejected.rejectListen = true;
        ServerApplication rejectedApplication(rejected, config);
        TES3MP_REQUIRE(!rejectedApplication.start());
        TES3MP_REQUIRE(rejected.calls == "LX");

        FakeRuntime failed;
        ServerApplication failedApplication(failed, config);
        TES3MP_REQUIRE(failedApplication.start());
        failed.pollResult = TransportResult::RuntimeFailed;
        TES3MP_REQUIRE(!failedApplication.pump());
        TES3MP_REQUIRE(failed.calls == "LPSX");
    }
    {
        JoinFixture joinFixture;
        FakeAuthentication authentication;
        FakeJoinQueue responses;
        AuthenticatedJoinComposition composition(joinFixture.joins, authentication, responses);
        TES3MP_REQUIRE(composition.join(id<PrincipalId>(1), SessionGeneration::initial(), ServerTick::initial(),
                                      ResumeTokenContext{})
                           .result
            == JoinCompositionResult::Committed);
        TES3MP_REQUIRE(composition.join(id<PrincipalId>(2), SessionGeneration::initial(), ServerTick::initial(),
                                      ResumeTokenContext{})
                           .result
            == JoinCompositionResult::Committed);
        TES3MP_REQUIRE(authentication.issues == 2 && responses.attempts == 2 && responses.valid
            && responses.revisions.size() == 2 && responses.revisions[0] < responses.revisions[1]);
        TES3MP_REQUIRE(joinFixture.joins.liveBindings() == 2 && joinFixture.joins.state().players().size() == 2);
    }
    {
        const auto identityPath = std::filesystem::temp_directory_path() / "tes3mp-server-profile-registration-test";
        std::filesystem::remove(identityPath);
        auto identityFileResult = PlayerIdentityFile::open(identityPath);
        TES3MP_REQUIRE(std::holds_alternative<std::unique_ptr<PlayerIdentityFile>>(identityFileResult));
        auto identityFile = std::move(std::get<std::unique_ptr<PlayerIdentityFile>>(identityFileResult));
        RecordingCrypto crypto;
        auto registryResult = PlayerIdentityRegistry::create(crypto, *identityFile, {});
        TES3MP_REQUIRE(std::holds_alternative<std::unique_ptr<PlayerIdentityRegistry>>(registryResult));
        auto registry = std::move(std::get<std::unique_ptr<PlayerIdentityRegistry>>(registryResult));
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(
            std::get<CanonicalServerState>(createCanonicalServerState({}, {})), observability, testContentManifest());
        const auto zero = Turn32::fromValue(0);
        const Transform spawn(interiorCell(), Position3(10, 20, 30), Orientation3(zero, zero, zero));
        auto joins = *AuthenticatedJoinCoordinator::create(
            spawn, testContentManifest(), id<SessionId>(1), *registry, reducer);
        FakeAuthentication authentication;
        FakeJoinQueue responses;
        AuthenticatedJoinComposition composition(joins, authentication, responses);
        std::array<std::byte, PlayerCredentialBytes> credentialBytes{};
        credentialBytes[0] = std::byte{ 42 };
        auto credential = PlayerCredential::create(credentialBytes);
        auto joined = composition.join(id<PrincipalId>(9), SessionGeneration::initial(), ServerTick::initial(),
            ResumeTokenContext{}, std::nullopt, std::move(credential), "Jiub");
        TES3MP_REQUIRE(joined.result == JoinCompositionResult::Committed && joined.committed && responses.valid
            && !responses.authenticationIncludedPlayerCredential && registry->hasUsername("Jiub"));
        std::filesystem::remove(identityPath);
    }
    {
        JoinFixture joinFixture;
        FakeAuthentication authentication;
        FakeJoinQueue responses;
        AuthenticatedJoinComposition composition(joinFixture.joins, authentication, responses);
        authentication.reject = true;
        TES3MP_REQUIRE(composition.join(id<PrincipalId>(3), SessionGeneration::initial(), ServerTick::initial(),
                                      ResumeTokenContext{})
                           .result
            == JoinCompositionResult::TokenRejected);
        TES3MP_REQUIRE(joinFixture.joins.liveBindings() == 0 && joinFixture.joins.state().players().empty());
        authentication.reject = false;
        responses.reject = true;
        TES3MP_REQUIRE(composition.join(id<PrincipalId>(3), SessionGeneration::initial(), ServerTick::initial(),
                                      ResumeTokenContext{})
                           .result
            == JoinCompositionResult::QueueRejected);
        TES3MP_REQUIRE(joinFixture.joins.liveBindings() == 0 && joinFixture.joins.state().players().empty());
        responses.reject = false;
        TES3MP_REQUIRE(composition.join(id<PrincipalId>(3), SessionGeneration::initial(), ServerTick::initial(),
                                      ResumeTokenContext{})
                           .result
            == JoinCompositionResult::Committed);
        TES3MP_REQUIRE(joinFixture.joins.liveBindings() == 1);
    }
    {
        auto queues = OutboundQueueSet::create(*OutboundQueuePolicy::create(1, 64 * 1024, 4, 2, 4, 1, 1, 1, 3, 100), 1);
        const auto connection = TransportConnectionId::initial();
        TES3MP_REQUIRE(queues && queues->attach(connection) == TransportResult::Accepted);
        TransportJoinResponseQueue responses(*queues, connection);
        JoinFixture joinFixture;
        FakeAuthentication authentication;
        AuthenticatedJoinComposition composition(joinFixture.joins, authentication, responses);
        auto joined = composition.join(
            id<PrincipalId>(4), SessionGeneration::initial(), ServerTick::initial(), ResumeTokenContext{});
        TES3MP_REQUIRE(joined.result == JoinCompositionResult::Committed && joined.committed
            && joined.committed->session == id<SessionId>(1) && joinFixture.joins.liveBindings() == 1);

        JoinFixture rejectedJoinFixture;
        TransportJoinResponseQueue missing(*queues, *connection.next());
        AuthenticatedJoinComposition rejectedComposition(rejectedJoinFixture.joins, authentication, missing);
        TES3MP_REQUIRE(rejectedComposition.join(id<PrincipalId>(5), SessionGeneration::initial(), ServerTick::initial(),
                                              ResumeTokenContext{})
                           .result
            == JoinCompositionResult::QueueRejected);
        TES3MP_REQUIRE(
            rejectedJoinFixture.joins.liveBindings() == 0 && rejectedJoinFixture.joins.state().players().empty());
    }
    {
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        FakeAuthentication authentication;
        RecordingCrypto crypto;
        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 2);
        auto timeouts = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
        ConnectionSessionCoordinator sessions(clock, observability, timeouts, baseOffer(), authentication, *queues, 1);
        const auto first = TransportConnectionId::initial();
        const auto second = *first.next();
        TES3MP_REQUIRE(sessions.accept(first, scope(std::byte{ 1 })) == ConnectionSessionResult::Accepted);
        TES3MP_REQUIRE(sessions.size() == 1 && queues->connections() == 1);
        TES3MP_REQUIRE(sessions.session(first)->state() == ServerSessionState::AwaitingClientHello);
        TES3MP_REQUIRE(*sessions.admissionScope(first) == scope(std::byte{ 1 }));
        TES3MP_REQUIRE(sessions.accept(first, scope(std::byte{ 2 })) == ConnectionSessionResult::Duplicate);
        TES3MP_REQUIRE(sessions.accept(second, scope(std::byte{ 2 })) == ConnectionSessionResult::AtCapacity);
        TES3MP_REQUIRE(sessions.checkTimeout(first) == ConnectionSessionResult::Accepted);
        clock.nanoseconds = 1'000'000;
        TES3MP_REQUIRE(sessions.checkTimeout(first) == ConnectionSessionResult::TimedOut);
        TES3MP_REQUIRE(sessions.session(first)->state() == ServerSessionState::TimedOut);
        TES3MP_REQUIRE(sessions.close(first) == ConnectionSessionResult::Accepted);
        TES3MP_REQUIRE(sessions.size() == 0 && queues->connections() == 0);
        TES3MP_REQUIRE(sessions.close(first) == ConnectionSessionResult::UnknownConnection);
        TES3MP_REQUIRE(sessions.accept(second, scope(std::byte{ 2 })) == ConnectionSessionResult::Accepted);

        auto incompatibleVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 0, 0));
        auto incompatibleOffer
            = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(incompatibleVersions), {}, {}));
        auto incompatibleHello = std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
            MessageKind::ClientHello, encodeClientHello(ClientHello::fromOffer(std::move(incompatibleOffer)))));
        JoinFixture fixture;
        TES3MP_REQUIRE(sessions.dispatch(second, { TransportChannel::ReliableOrdered, incompatibleHello }, fixture.joins,
                           crypto, ServerTick::initial())
            == ConnectionSessionResult::SessionRejected);
        FakeRuntime drain;
        TES3MP_REQUIRE(queues->pump(drain, second, 0) == OutboundPumpResult::Progress && drain.sent.size() == 1);
        const auto decodedRejectionFrame = std::get<DecodedFrame>(decodeProtocolFrame(drain.sent.front()));
        TES3MP_REQUIRE(decodedRejectionFrame.messageKind() == MessageKind::SessionRejected);
        TES3MP_REQUIRE(std::get<SessionRejected>(decodeSessionRejected(decodedRejectionFrame.payload())).reason()
            == SessionRejectionReason::ProtocolMajorMismatch);
    }
    {
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        RejectingAuthentication authentication;
        RecordingCrypto crypto;
        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 1);
        auto timeouts = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
        ConnectionSessionCoordinator sessions(clock, observability, timeouts, baseOffer(), authentication, *queues, 1);
        const auto connection = TransportConnectionId::initial();
        JoinFixture fixture;
        TES3MP_REQUIRE(sessions.accept(connection, scope(std::byte{ 4 })) == ConnectionSessionResult::Accepted);
        const auto hello = std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
            MessageKind::ClientHello, encodeClientHello(ClientHello::fromOffer(baseOffer()))));
        TES3MP_REQUIRE(sessions.dispatch(connection, { TransportChannel::ReliableOrdered, hello }, fixture.joins, crypto,
                           ServerTick::initial())
            == ConnectionSessionResult::Accepted);
        FakeRuntime drain;
        TES3MP_REQUIRE(queues->pump(drain, connection, 0) == OutboundPumpResult::Progress);
        drain.clearSent();
        auto material = AuthenticationMaterial::create({});
        const auto request = std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
            MessageKind::AuthenticationRequest,
            encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material)))));
        TES3MP_REQUIRE(sessions.dispatch(connection, { TransportChannel::ReliableOrdered, request }, fixture.joins,
                           crypto, ServerTick::initial())
            == ConnectionSessionResult::SessionRejected);
        TES3MP_REQUIRE(queues->pump(drain, connection, 1) == OutboundPumpResult::Progress && drain.sent.size() == 1);
        const auto decodedRejectionFrame = std::get<DecodedFrame>(decodeProtocolFrame(drain.sent.front()));
        TES3MP_REQUIRE(decodedRejectionFrame.messageKind() == MessageKind::AuthenticationRejected);
        TES3MP_REQUIRE(
            std::get<AuthenticationRejectedMessage>(decodeAuthenticationRejected(decodedRejectionFrame.payload())).reason
            == AuthenticationPublicRejection::Denied);
    }
    {
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        FakeAuthentication authentication;
        RecordingCrypto crypto;
        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 2);
        auto timeouts = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
        ChargenNativeFixture native;
        ConnectionSessionCoordinator sessions(
            clock, observability, timeouts, baseOffer(), authentication, *queues, 2, nullptr, nullptr, &native);
        JoinFixture joinFixture;
        const auto connection = TransportConnectionId::initial();
        TES3MP_REQUIRE(sessions.accept(connection, scope(std::byte{ 4 })) == ConnectionSessionResult::Accepted);
        const auto helloFrame = std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
            MessageKind::ClientHello, encodeClientHello(ClientHello::fromOffer(baseOffer()))));
        TES3MP_REQUIRE(sessions.dispatch(connection, { TransportChannel::ReliableOrdered, helloFrame }, joinFixture.joins,
                           crypto, ServerTick::initial())
            == ConnectionSessionResult::Accepted);
        auto material = AuthenticationMaterial::create({});
        const auto authFrame = std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
            MessageKind::AuthenticationRequest,
            encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material)))));
        TES3MP_REQUIRE(sessions.dispatch(connection, { TransportChannel::ReliableOrdered, authFrame }, joinFixture.joins,
                           crypto, ServerTick::initial())
            == ConnectionSessionResult::Joined);

        FakeRuntime runtime;
        TES3MP_REQUIRE(queues->pump(runtime, connection, 0) == OutboundPumpResult::Progress && runtime.sent.size() >= 4);
        const auto hasKind = [&](MessageKind kind) {
            return std::ranges::any_of(runtime.sent, [&](const auto& bytes) {
                const auto frame = decodeProtocolFrame(bytes);
                return std::holds_alternative<DecodedFrame>(frame)
                    && std::get<DecodedFrame>(frame).messageKind() == kind;
            });
        };
        TES3MP_REQUIRE(hasKind(MessageKind::ServerHello) && hasKind(MessageKind::AuthenticationAccepted)
            && hasKind(MessageKind::ReliableInterestBaseline) && hasKind(MessageKind::LatestWinsSnapshot));

        const SessionResyncRequest resync(id<SessionId>(1), SessionGeneration::initial(), ResyncReason::LocalFeedGap,
            joinFixture.reducer.stateVersion());
        const auto resyncFrame = std::get<std::vector<std::byte>>(encodeProtocolFrame(
            MessageClass::SessionControl, MessageKind::SessionResyncRequest, encodeSessionResyncRequest(resync)));
        TES3MP_REQUIRE(sessions.dispatch(connection, { TransportChannel::ReliableOrdered, resyncFrame },
                           joinFixture.joins, crypto, ServerTick::initial())
            == ConnectionSessionResult::ResyncRequested);
        TES3MP_REQUIRE(sessions.dispatch(connection, { TransportChannel::ReliableOrdered, resyncFrame },
                           joinFixture.joins, crypto, ServerTick::initial())
            == ConnectionSessionResult::ResyncCoalesced);
        TES3MP_REQUIRE(sessions.takeResyncRequest(connection) == resync && !sessions.takeResyncRequest(connection));

        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
        const ReliableOperationHeader operationHeader(
            ClientCommandHeader(id<SessionId>(1), SessionGeneration::initial(), CommandSequence::initial(),
                id<CommandId>(1), id<CanonicalRevision>(1)),
            EntityPrecondition(id<EntityId>(1), EntityRevision::initial(), AuthorityEpoch::initial()));
        const auto operation
            = std::get<ReliableOperation>(ReliableOperation::create(operationHeader, PlayerRespawnRequest{ 1 }));
        const auto operationFrame = std::get<std::vector<std::byte>>(encodeProtocolFrame(
            MessageClass::ReliableOperation, MessageKind::ReliableOperation, encodeReliableOperation(operation)));
        TES3MP_REQUIRE(sessions.dispatch(connection, { TransportChannel::ReliableOrdered, operationFrame },
                           joinFixture.joins, crypto, intake, ServerTick::initial())
            == ConnectionSessionResult::CommandSubmitted);
        const ReliableOperationHeader mismatchedHeader(
            ClientCommandHeader(id<SessionId>(2), SessionGeneration::initial(), CommandSequence::initial(),
                id<CommandId>(2), id<CanonicalRevision>(1)),
            EntityPrecondition(id<EntityId>(1), EntityRevision::initial(), AuthorityEpoch::initial()));
        const auto mismatchedOperation
            = std::get<ReliableOperation>(ReliableOperation::create(mismatchedHeader, PlayerRespawnRequest{ 1 }));
        const auto mismatchedFrame = std::get<std::vector<std::byte>>(encodeProtocolFrame(
            MessageClass::ReliableOperation, MessageKind::ReliableOperation, encodeReliableOperation(mismatchedOperation)));
        TES3MP_REQUIRE(sessions.dispatch(connection, { TransportChannel::ReliableOrdered, mismatchedFrame },
                           joinFixture.joins, crypto, intake, ServerTick::initial())
            == ConnectionSessionResult::ProtocolRejected);
        TES3MP_REQUIRE(sessions.dispatch(connection, { TransportChannel::LatestWins, { std::byte{ 1 } } },
                           joinFixture.joins, crypto, ServerTick::initial())
            == ConnectionSessionResult::ProtocolRejected);
    }
    {
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        FakeAuthentication authentication;
        RecordingCrypto crypto;
        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 2);
        auto timeouts = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
        ConnectionSessionCoordinator sessions(clock, observability, timeouts, poseOffer(), authentication, *queues, 2);
        JoinFixture joinFixture;
        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
        auto lifecycle
            = ServerLifecycleCoordinator::create(config.disconnectGraceMilliseconds * 1'000'000, joinFixture.reducer);
        TES3MP_REQUIRE(lifecycle.has_value());
        FakeRuntime runtime;
        const auto first = id<TransportConnectionId>(1);
        const auto second = id<TransportConnectionId>(2);
        runtime.events = {
            { TransportEventKind::ConnectionAccepted, TransportFailure::None, std::nullopt, std::nullopt, first,
                std::nullopt, TransportSecurity::EncryptedUnauthenticated, scope(std::byte{ 1 }) },
            { TransportEventKind::ConnectionAccepted, TransportFailure::None, std::nullopt, std::nullopt, second,
                std::nullopt, TransportSecurity::EncryptedUnauthenticated, scope(std::byte{ 2 }) }
        };
        const auto hello = TransportMessage{ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ClientHello,
                encodeClientHello(ClientHello::fromOffer(poseOffer())))) };
        runtime.incomingByConnection[first].push_back(hello);
        runtime.incomingByConnection[second].push_back(hello);
        ServerApplication application(runtime, config,
            ServerApplicationWiring{
                sessions, joinFixture.joins, crypto, *queues, clock, intake, joinFixture.reducer, *lifecycle });
        TES3MP_REQUIRE(application.start() && application.pump(ServerTick::initial()));

        const auto authFrame = std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
            MessageKind::AuthenticationRequest,
            encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*AuthenticationMaterial::create({}))))));
        runtime.incomingByConnection[first].push_back({ TransportChannel::ReliableOrdered, authFrame });
        runtime.incomingByConnection[second].push_back({ TransportChannel::ReliableOrdered, authFrame });
        runtime.clearSent();
        TES3MP_REQUIRE(application.pump(ServerTick::initial()));

        std::size_t firstSnapshots = 0;
        for (std::size_t index = 0; index < runtime.sent.size(); ++index)
        {
            if (runtime.sentConnections[index] != first || runtime.sentChannels[index] != TransportChannel::LatestWins)
                continue;
            const auto frame = decodeProtocolFrame(runtime.sent[index]);
            TES3MP_REQUIRE(std::holds_alternative<DecodedFrame>(frame));
            const auto snapshot = decodeLatestWinsSnapshot(std::get<DecodedFrame>(frame).payload());
            TES3MP_REQUIRE(std::holds_alternative<LatestWinsSnapshot>(snapshot));
            TES3MP_REQUIRE(std::get<LatestWinsSnapshot>(snapshot).view().entries().size() == 2);
            ++firstSnapshots;
        }
        TES3MP_REQUIRE(firstSnapshots == 1);

        runtime.clearSent();
        const auto zero = Turn32::fromValue(0);
        const auto tracked = VrTrackedTransform(*VrPoseOffset3::create(10, 20, 30), Orientation3(zero, zero, zero));
        const auto sample = ClientVrPoseSample(id<SessionId>(1), SessionGeneration::initial(), id<EntityId>(1),
            AuthorityEpoch::initial(), PoseSampleSequence::initial(), tracked, std::nullopt, std::nullopt);
        runtime.incomingByConnection[first].push_back({ TransportChannel::PresentationLatest,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::PresentationSample,
                MessageKind::ClientVrPoseSample, encodeClientVrPoseSample(sample))) });
        TES3MP_REQUIRE(application.pump(id<ServerTick>(1)));
        std::size_t relayed = 0;
        for (std::size_t index = 0; index < runtime.sent.size(); ++index)
        {
            if (runtime.sentConnections[index] != second
                || runtime.sentChannels[index] != TransportChannel::PresentationLatest)
                continue;
            const auto poseFrame = std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[index]));
            const auto value = std::get<ServerVrPoseSnapshot>(decodeServerVrPoseSnapshot(poseFrame.payload()));
            TES3MP_REQUIRE(value.targetSessionId() == id<SessionId>(2) && value.sourcePlayerId() == id<PlayerId>(1)
                && value.rootEntityId() == id<EntityId>(1) && value.sampleSequence() == PoseSampleSequence::initial());
            ++relayed;
        }
        TES3MP_REQUIRE(relayed == 1);

        // Disconnect first connection and verify grace window expiration.
        runtime.events.push_back({ TransportEventKind::ConnectionClosed, TransportFailure::None, std::nullopt,
            std::nullopt, first, std::nullopt, TransportSecurity::EncryptedUnauthenticated, std::nullopt });
        TES3MP_REQUIRE(application.pump(id<ServerTick>(2)));
        TES3MP_REQUIRE(lifecycle->liveCount() == 1 && lifecycle->hiddenCount() == 1);
        clock.nanoseconds = config.disconnectGraceMilliseconds * 1'000'000 - 1;
        TES3MP_REQUIRE(application.pump(id<ServerTick>(3)));
        TES3MP_REQUIRE(lifecycle->hiddenCount() == 1 && joinFixture.reducer.state().players().size() == 2);
        clock.nanoseconds = config.disconnectGraceMilliseconds * 1'000'000;
        TES3MP_REQUIRE(application.pump(id<ServerTick>(4)));
        TES3MP_REQUIRE(lifecycle->hiddenCount() == 0 && joinFixture.reducer.state().players().size() == 1);
        const auto pub = joinFixture.reducer.latestPublication();
        TES3MP_REQUIRE(pub && pub->sessionLifecycle().size() == 1
            && pub->sessionLifecycle()[0].kind == CanonicalSessionLifecycleKind::Expired);
    }
}

TES3MP_TEST_CASE("server_app.chargen_visibility_and_controls")
{
    runChargenVisibility(false, false, false);
    runChargenVisibility(true, false, false);
    runChargenVisibility(true, true, false);
    runChargenVisibility(true, false, true);
}

TES3MP_TEST_CASE("server_app.personal_dialogue_and_party_ingress")
{
    using namespace TES3MP::ServerApp;
    FixedClock clock;
    NullMetricSink metrics;
    NullStructuredEventSink events;
    Observability observability(metrics, events);
    FakeAuthentication authentication;
    RecordingCrypto crypto;
    JoinFixture fixture;
    auto queues = *OutboundQueueSet::create(OutboundQueuePolicy{}, 2);
    const auto offer = baseOffer();
    ChargenNativeFixture native;
    ConnectionSessionCoordinator sessions(clock, observability,
        *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000), offer, authentication, queues, 2, nullptr,
        nullptr, &native);
    ServerCommandIntakeCoordinator intake(
        clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
    const auto dispatch = [&](std::uint64_t connection, MessageKind kind, std::vector<std::byte> payload) {
        const auto messageClass = messageDescriptor(kind)->messageClass;
        const auto bytes = std::get<std::vector<std::byte>>(encodeProtocolFrame(messageClass, kind, payload));
        return sessions.dispatch(id<TransportConnectionId>(connection), { TransportChannel::ReliableOrdered, bytes },
            fixture.joins, crypto, intake, ServerTick::initial());
    };
    ClientDialogueIntent command{ id<SessionId>(1), SessionGeneration::initial(), CommandSequence::initial(),
        id<CommandId>(101), CanonicalRevision::initial(), { 71, 41, 3, 0, "arbitrary passage", -1 } };
    TES3MP_REQUIRE(
        sessions.accept(id<TransportConnectionId>(1), scope(std::byte{ 4 })) == ConnectionSessionResult::Accepted);
    TES3MP_REQUIRE(dispatch(1, MessageKind::ClientDialogueIntent, encodeClientDialogueIntent(command))
        == ConnectionSessionResult::ProtocolRejected);
    TES3MP_REQUIRE(intake.pendingCount() == 0);

    const auto join = [&](std::uint64_t connection) {
        TES3MP_REQUIRE(dispatch(connection, MessageKind::ClientHello, encodeClientHello(ClientHello::fromOffer(offer)))
            == ConnectionSessionResult::Accepted);
        auto material = AuthenticationMaterial::create({});
        TES3MP_REQUIRE(dispatch(connection, MessageKind::AuthenticationRequest,
                           encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material))))
            == ConnectionSessionResult::Joined);
    };
    join(1);
    TES3MP_REQUIRE(dispatch(1, MessageKind::ClientDialogueIntent, encodeClientDialogueIntent(command))
        == ConnectionSessionResult::CommandSubmitted);
    TES3MP_REQUIRE(intake.pendingCount() == 1);
    command.sessionId = id<SessionId>(2);
    TES3MP_REQUIRE(dispatch(1, MessageKind::ClientDialogueIntent, encodeClientDialogueIntent(command))
        == ConnectionSessionResult::ProtocolRejected);
    command.sessionId = id<SessionId>(1);
    command.sessionGeneration = id<SessionGeneration>(2);
    TES3MP_REQUIRE(dispatch(1, MessageKind::ClientDialogueIntent, encodeClientDialogueIntent(command))
        == ConnectionSessionResult::ProtocolRejected);

    TES3MP_REQUIRE(
        sessions.accept(id<TransportConnectionId>(2), scope(std::byte{ 5 })) == ConnectionSessionResult::Accepted);
    join(2);
    command.sessionId = id<SessionId>(2);
    command.sessionGeneration = SessionGeneration::initial();
    TES3MP_REQUIRE(dispatch(2, MessageKind::ClientDialogueIntent, encodeClientDialogueIntent(command))
        == ConnectionSessionResult::CommandSubmitted);
    TES3MP_REQUIRE(intake.pendingCount() == 2);
    clock.nanoseconds = 33'333'334;
    const auto pumped = intake.pump();
    TES3MP_REQUIRE(pumped);
    std::size_t admitted = 0;
    for (const auto& batch : pumped.batches())
        for (const auto& stamped : batch.commands())
        {
            const auto* value = std::get_if<DialogueIntentCommandProposal>(&stamped.proposal().payload());
            const auto* owner = fixture.joins.state().findActiveSession(stamped.proposal().sessionId());
            TES3MP_REQUIRE(value && owner && owner->playerId().value() == stamped.proposal().sessionId().value()
                && stamped.proposal().entityPrecondition().entityId() == owner->entityId()
                && value->command.intent.story == 71);
            ++admitted;
        }
    TES3MP_REQUIRE(admitted == 2);

    ClientPartyCommand partyCmd{ id<SessionId>(1), SessionGeneration::initial(), *CommandSequence::initial().next(),
        id<CommandId>(201), CanonicalRevision::initial(), { 71, 501, 1, 1, PartyCommandKind::Enroll, false } };
    TES3MP_REQUIRE(dispatch(1, MessageKind::ClientPartyCommand, encodeClientPartyCommand(partyCmd))
        == ConnectionSessionResult::CommandSubmitted);
    partyCmd.sessionId = id<SessionId>(2);
    TES3MP_REQUIRE(dispatch(1, MessageKind::ClientPartyCommand, encodeClientPartyCommand(partyCmd))
        == ConnectionSessionResult::ProtocolRejected);
    partyCmd.sessionId = id<SessionId>(1);
    partyCmd.sessionGeneration = id<SessionGeneration>(2);
    TES3MP_REQUIRE(dispatch(1, MessageKind::ClientPartyCommand, encodeClientPartyCommand(partyCmd))
        == ConnectionSessionResult::ProtocolRejected);
    TES3MP_REQUIRE(dispatch(1, MessageKind::ClientPartyCommand, std::vector<std::byte>{ std::byte{ 1 }, std::byte{ 2 } })
        == ConnectionSessionResult::ProtocolRejected);
    partyCmd.sessionId = id<SessionId>(2);
    partyCmd.sessionGeneration = SessionGeneration::initial();
    partyCmd.intent = { 71, 501, 1, 2, PartyCommandKind::Enroll, false };
    TES3MP_REQUIRE(dispatch(2, MessageKind::ClientPartyCommand, encodeClientPartyCommand(partyCmd))
        == ConnectionSessionResult::CommandSubmitted);
    clock.nanoseconds = 66'666'668;
    const auto partyPumped = intake.pump();
    TES3MP_REQUIRE(partyPumped);
    std::size_t partyAdmitted = 0;
    for (const auto& batch : partyPumped.batches())
        for (const auto& stamped : batch.commands())
        {
            const auto* value = std::get_if<PartyCommandProposal>(&stamped.proposal().payload());
            const auto* owner = fixture.joins.state().findActiveSession(stamped.proposal().sessionId());
            TES3MP_REQUIRE(value && owner && owner->playerId().value() == stamped.proposal().sessionId().value()
                && value->command.intent.story == 71 && value->command.intent.partyId == 501);
            ++partyAdmitted;
        }
    TES3MP_REQUIRE(partyAdmitted == 2);
}

TES3MP_TEST_CASE("server_app.save_interval_persistence")
{
    using namespace TES3MP::ServerApp;
    const auto cfgText = validConfigText();
    const auto base = parseServerConfig(cfgText);
    TES3MP_REQUIRE(std::holds_alternative<ServerConfig>(base));
    TES3MP_REQUIRE(std::get<ServerConfig>(base).saveIntervalMilliseconds == 600'000);

    const auto custom = parseServerConfig(cfgText + "save_interval_ms = 120000\n");
    TES3MP_REQUIRE(
        std::holds_alternative<ServerConfig>(custom) && std::get<ServerConfig>(custom).saveIntervalMilliseconds == 120'000);
    const auto zeroInterval = parseServerConfig(cfgText + "save_interval_ms = 0\n");
    TES3MP_REQUIRE(std::holds_alternative<ServerConfig>(zeroInterval)
        && std::get<ServerConfig>(zeroInterval).saveIntervalMilliseconds == 0);
    TES3MP_REQUIRE(std::holds_alternative<ConfigError>(parseServerConfig(cfgText + "save_interval_ms = 86400001\n")));

    const auto dir = std::filesystem::temp_directory_path() / "tes3mp-save-interval-test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);
    const auto savePath = dir / "world-v7";
    std::array<std::byte, 32> cfgBytes{};
    cfgBytes[0] = std::byte{ 7 };
    const auto identity = CanonicalPersistenceIdentity::create(
        testContentManifestId(), ServerConfigurationId::fromBytes(cfgBytes).value(), {}).value();
    auto opened = CanonicalPersistenceFile::open(savePath, identity);
    TES3MP_REQUIRE(std::holds_alternative<std::unique_ptr<CanonicalPersistenceFile>>(opened));
    auto file = std::move(std::get<std::unique_ptr<CanonicalPersistenceFile>>(opened));
    file->setFlushIntervalMilliseconds(600'000);

    NullMetricSink metrics;
    NullStructuredEventSink events;
    Observability observability(metrics, events);
    const auto cell = interiorCell();
    const auto zero = Turn32::fromValue(0);
    const auto manifest = std::get<ServerConfig>(base).contentManifest;
    const auto makePub = [&](std::uint64_t tick, bool activeSession) {
        std::vector<CanonicalPlayerEntityState> players{ CanonicalPlayerEntityState(id<PlayerId>(1), id<EntityId>(1),
            id<AppearanceId>(2),
            Transform(cell, Position3(static_cast<std::int64_t>(tick) * 1024, 0, 0), Orientation3(zero, zero, zero)),
            LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), id<ServerTick>(tick)) };
        std::vector<CanonicalSessionProgress> sessions;
        if (activeSession)
            sessions.emplace_back(
                id<SessionId>(1), SessionGeneration::initial(), id<PlayerId>(1), id<EntityId>(1), std::nullopt);
        auto state = std::get<CanonicalServerState>(createCanonicalServerState(players, sessions));
        CanonicalCommandReducer reducer(std::move(state), id<CanonicalStateVersion>(tick), id<CanonicalRevision>(tick),
            id<ServerTick>(tick), observability, manifest);
        return reducer.latestPublication();
    };
    const auto world = fixtureWeatherWorld();
    const std::vector<std::byte> img1(64, std::byte{ 0x11 });
    const std::vector<std::byte> img2(64, std::byte{ 0x22 });
    const std::vector<std::byte> img3(64, std::byte{ 0x33 });

    TES3MP_REQUIRE(file->commit(makePub(1, true), id<CanonicalRevision>(1), {}, &world, img1)
        == CanonicalDurabilityResult::Committed);
    TES3MP_REQUIRE(std::filesystem::exists(savePath));
    TES3MP_REQUIRE(file->prefix().latest() && file->prefix().latest()->checkpointTick() == id<ServerTick>(1));

    TES3MP_REQUIRE(file->commit(makePub(2, true), id<CanonicalRevision>(2), {}, &world, img2)
        == CanonicalDurabilityResult::Committed);
    TES3MP_REQUIRE(file->prefix().latest()->checkpointTick() == id<ServerTick>(1));

    TES3MP_REQUIRE(file->flush());
    TES3MP_REQUIRE(file->prefix().latest()->checkpointTick() == id<ServerTick>(2));
    {
        auto reopened = CanonicalPersistenceFile::open(savePath, identity);
        TES3MP_REQUIRE(std::holds_alternative<std::unique_ptr<CanonicalPersistenceFile>>(reopened));
        const auto& r = *std::get<std::unique_ptr<CanonicalPersistenceFile>>(reopened);
        TES3MP_REQUIRE(r.restoredCheckpointTick() == id<ServerTick>(2));
        TES3MP_REQUIRE(std::ranges::equal(r.prefix().latest()->nativeInventory(), img2));
    }

    TES3MP_REQUIRE(file->commit(makePub(3, false), id<CanonicalRevision>(3), {}, &world, img3)
        == CanonicalDurabilityResult::Committed);
    TES3MP_REQUIRE(file->prefix().latest()->checkpointTick() == id<ServerTick>(3));
    {
        auto reopened = CanonicalPersistenceFile::open(savePath, identity);
        TES3MP_REQUIRE(std::holds_alternative<std::unique_ptr<CanonicalPersistenceFile>>(reopened));
        const auto& r = *std::get<std::unique_ptr<CanonicalPersistenceFile>>(reopened);
        TES3MP_REQUIRE(r.restoredCheckpointTick() == id<ServerTick>(3));
        TES3MP_REQUIRE(std::ranges::equal(r.prefix().latest()->nativeInventory(), img3));
    }
    std::filesystem::remove_all(dir, ec);
}

TES3MP_TEST_CASE("server_app.scalable_wire_32p")
{
    using namespace TES3MP::ServerApp;
    auto config = parsedConfig();
    TES3MP_REQUIRE(config.maxConnections == 64);
    config.disconnectGraceMilliseconds = 16;

    FixedClock clock;
    NullMetricSink metrics;
    NullStructuredEventSink events;
    Observability observability(metrics, events);
    FakeAuthentication authentication;
    RecordingCrypto crypto;
    constexpr std::size_t PlayerCount = 32;
    auto outboundPolicy = OutboundQueuePolicy{};
    outboundPolicy.latestRateBurst = 16;
    auto queues = OutboundQueueSet::create(outboundPolicy, 64);
    TES3MP_REQUIRE(queues.has_value());
    auto timeouts = *SessionTimeoutPolicy::create(5'000'000, 5'000'000, 5'000'000);

    ScalableMockNativeService native;
    struct AlwaysCommitDurability final : CanonicalDurabilityPort
    {
        CanonicalDurabilityResult commit(const std::shared_ptr<const CanonicalStatePublication>&, CanonicalRevision,
            std::span<const DurableCommandOrder>, const CanonicalWorldState*,
            std::span<const std::byte>) noexcept override
        {
            return CanonicalDurabilityResult::Committed;
        }
    } durability;

    const auto offer = baseOffer();
    ConnectionSessionCoordinator sessions(
        clock, observability, timeouts, offer, authentication, *queues, 64, nullptr, nullptr, &native);
    JoinFixture fixture;
    TES3MP_REQUIRE(fixture.reducer.configureDurability(durability, nullptr, &native));
    ServerCommandIntakeCoordinator intake(
        clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
    auto lifecycle = ServerLifecycleCoordinator::create(config.disconnectGraceMilliseconds * 1'000'000, fixture.reducer);
    TES3MP_REQUIRE(lifecycle.has_value());
    FakeRuntime runtime;
    ServerApplicationWiring wiring{ sessions, fixture.joins, crypto, *queues, clock, intake, fixture.reducer, *lifecycle };
    wiring.nativeInventory = &native;
    ServerApplication application(runtime, config, wiring);
    TES3MP_REQUIRE(application.start());

    const auto helloFrame = std::get<std::vector<std::byte>>(encodeProtocolFrame(
        MessageClass::SessionControl, MessageKind::ClientHello, encodeClientHello(ClientHello::fromOffer(offer))));
    std::vector<TransportConnectionId> conns;
    conns.reserve(PlayerCount);
    for (std::size_t i = 0; i < PlayerCount; ++i)
    {
        const auto conn = id<TransportConnectionId>(i + 1);
        conns.push_back(conn);
        runtime.events.push_back({ TransportEventKind::ConnectionAccepted, TransportFailure::None, std::nullopt,
            std::nullopt, conn, std::nullopt, TransportSecurity::EncryptedUnauthenticated,
            scope(static_cast<std::byte>(i + 1)) });
        runtime.incomingByConnection[conn].push_back({ TransportChannel::ReliableOrdered, helloFrame });
    }
    TES3MP_REQUIRE(application.pump(ServerTick::initial()));
    for (std::size_t i = 0; i < PlayerCount; ++i)
    {
        auto material = AuthenticationMaterial::create({});
        const auto authFrame = std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
            MessageKind::AuthenticationRequest,
            encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material)))));
        runtime.incomingByConnection[conns[i]].push_back({ TransportChannel::ReliableOrdered, authFrame });
    }
    TES3MP_REQUIRE(application.pump(ServerTick::initial()));
    TES3MP_REQUIRE(fixture.reducer.state().activeSessions().size() == PlayerCount);
    for (std::size_t step = 0; step < 4; ++step)
        for (const auto conn : conns)
            (void)queues->pump(runtime, conn, 1 + step);

    // Tick 1: Player 1 takes an item from Container 1.
    runtime.clearSent();
    const auto s1 = *sessions.session(conns[0])->sessionId();
    const ClientInventoryTransactionCommand take{ .sessionId = s1,
        .sessionGeneration = SessionGeneration::initial(),
        .commandSequence = id<CommandSequence>(1),
        .commandId = id<CommandId>(1),
        .observedCanonicalRevision = fixture.reducer.canonicalRevision(),
        .kind = InventoryTransactionKind::TakeFromContainer,
        .containerId = id<ContainerId>(1),
        .prototypeId = id<ItemPrototypeId>(1),
        .stackId = id<ItemStackId>(10),
        .count = 1,
        .expectedInventoryRevision = InventoryRevision::initial(),
        .expectedContainerRevision = ContainerRevision::initial(),
        .interactionOrigin = Position3(20, 20, 30) };
    runtime.incomingByConnection[conns[0]].push_back({ TransportChannel::ReliableOrdered,
        std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
            MessageKind::ClientInventoryTransactionCommand, encodeClientInventoryTransactionCommand(take))) });
    clock.nanoseconds = 34'000'000;
    TES3MP_REQUIRE(application.pump(id<ServerTick>(1)));

    std::size_t compactChunkCount = 0;
    std::size_t maxCompactChunkBytes = 0;
    std::size_t legacySnapshotCount = 0;
    std::size_t legacyEquipmentCount = 0;
    std::size_t reliableEqCount = 0;
    std::size_t p1InvCount = 0;
    std::size_t otherInvCount = 0;
    std::size_t container1Count = 0;
    std::size_t container2Count = 0;
    for (std::size_t i = 0; i < runtime.sent.size(); ++i)
    {
        const auto frame = decodeProtocolFrame(runtime.sent[i]);
        const auto* decoded = std::get_if<DecodedFrame>(&frame);
        TES3MP_REQUIRE(decoded != nullptr);
        const auto kind = decoded->messageKind();
        if (kind == MessageKind::CompactWorldSnapshotChunk)
        {
            ++compactChunkCount;
            maxCompactChunkBytes = std::max(maxCompactChunkBytes, runtime.sent[i].size());
            TES3MP_REQUIRE(runtime.sent[i].size() <= ProtocolFrameHeaderBytes + CompactSnapshotMaximumPayloadBytes);
            TES3MP_REQUIRE(decodeCompactWorldSnapshotChunk(decoded->payload()).has_value());
        }
        else if (kind == MessageKind::LatestWinsSnapshot)
            ++legacySnapshotCount;
        else if (kind == MessageKind::LatestWinsEquipmentSnapshot)
            ++legacyEquipmentCount;
        else if (kind == MessageKind::ReliableEquipmentUpdate)
        {
            ++reliableEqCount;
            TES3MP_REQUIRE(decodeReliableEquipmentUpdate(decoded->payload()).has_value());
        }
        else if (kind == MessageKind::ReliablePlayerInventoryBaseline)
        {
            if (runtime.sentConnections[i] == conns[0])
                ++p1InvCount;
            else
                ++otherInvCount;
        }
        else if (kind == MessageKind::ReliableContainerInventoryBaseline)
        {
            auto cb = decodeReliableContainerInventoryBaseline(decoded->payload());
            TES3MP_REQUIRE(std::holds_alternative<ReliableContainerInventoryBaseline>(cb));
            const auto cid = std::get<ReliableContainerInventoryBaseline>(cb).container;
            if (cid == id<ContainerId>(1))
                ++container1Count;
            else if (cid == id<ContainerId>(2))
                ++container2Count;
        }
    }
    TES3MP_REQUIRE(compactChunkCount >= PlayerCount);
    TES3MP_REQUIRE(maxCompactChunkBytes <= 1150);
    TES3MP_REQUIRE(legacySnapshotCount == 0 && legacyEquipmentCount == 0);
    TES3MP_REQUIRE(reliableEqCount == PlayerCount);
    TES3MP_REQUIRE(p1InvCount == 1 && otherInvCount == 0);
    TES3MP_REQUIRE(container1Count == PlayerCount && container2Count == 0);

    // Ticks 2..4: Player 1 moves via CompactPlayerControls (steady-state suppression).
    std::size_t steadyEqCount = 0;
    std::size_t steadyCompactBytes = 0;
    std::size_t steadyCompactChunks = 0;
    for (std::uint32_t step = 0; step < 3; ++step)
    {
        runtime.clearSent();
        const auto* p1 = fixture.reducer.state().findPlayer(id<PlayerId>(1));
        TES3MP_REQUIRE(p1 != nullptr);
        CompactPlayerControls ctrl;
        ctrl.observedCanonicalRevision = fixture.reducer.canonicalRevision().value();
        ctrl.expectedAuthorityEpoch = p1->authorityEpoch().value();
        ctrl.samples.push_back(CompactControlInput{
            2 + step, 2 + step, LocomotionMode::Walk, Turn32::fromValue(0), PlayerMovementControls{} });
        runtime.incomingByConnection[conns[0]].push_back({ TransportChannel::PlayerControlLatest,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::PlayerControlSample,
                MessageKind::CompactPlayerControls, encodeCompactPlayerControls(ctrl))) });
        clock.nanoseconds = (68 + static_cast<std::uint64_t>(step) * 34) * 1'000'000;
        TES3MP_REQUIRE(application.pump(id<ServerTick>(2 + step)));

        steadyEqCount = 0;
        steadyCompactBytes = 0;
        steadyCompactChunks = 0;
        for (std::size_t i = 0; i < runtime.sent.size(); ++i)
        {
            const auto decoded = std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[i]));
            if (decoded.messageKind() == MessageKind::ReliableEquipmentUpdate)
                ++steadyEqCount;
            else if (decoded.messageKind() == MessageKind::CompactWorldSnapshotChunk)
            {
                ++steadyCompactChunks;
                steadyCompactBytes += runtime.sent[i].size();
                TES3MP_REQUIRE(runtime.sent[i].size() <= 1150);
            }
        }
        TES3MP_REQUIRE(steadyEqCount == 0);
    }
    TES3MP_REQUIRE(steadyCompactChunks == PlayerCount);
    TES3MP_REQUIRE((steadyCompactBytes / PlayerCount) < 120);

    // Tick 5: Player 1 drops item on ground while Peer 2's reliable queue is saturated.
    runtime.clearSent();
    const std::array<std::byte, 1> filler{};
    for (std::size_t f = 0; f < OutboundQueuePolicy::MaxReliableMessages; ++f)
        TES3MP_REQUIRE(queues->enqueue(conns[1], TransportChannel::ReliableOrdered, filler) == TransportResult::Accepted);

    const ClientInventoryTransactionCommand drop{ .sessionId = s1,
        .sessionGeneration = SessionGeneration::initial(),
        .commandSequence = id<CommandSequence>(2),
        .commandId = id<CommandId>(5),
        .observedCanonicalRevision = fixture.reducer.canonicalRevision(),
        .kind = InventoryTransactionKind::DropItem,
        .containerId = std::nullopt,
        .prototypeId = id<ItemPrototypeId>(1),
        .stackId = id<ItemStackId>(10),
        .count = 1,
        .expectedInventoryRevision = id<InventoryRevision>(native.current.playerRevisions.at(id<PlayerId>(1))),
        .expectedContainerRevision = std::nullopt,
        .interactionOrigin = fixture.reducer.state().findPlayer(id<PlayerId>(1))->transform().position() };
    runtime.incomingByConnection[conns[0]].push_back({ TransportChannel::ReliableOrdered,
        std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
            MessageKind::ClientInventoryTransactionCommand, encodeClientInventoryTransactionCommand(drop))) });
    clock.nanoseconds = 170'000'000;
    TES3MP_REQUIRE(application.pump(id<ServerTick>(5)));
    TES3MP_REQUIRE(fixture.reducer.state().activeSessions().size() == PlayerCount - 1);
    TES3MP_REQUIRE(sessions.session(conns[1]) == nullptr);
    TES3MP_REQUIRE(sessions.session(conns[0]) != nullptr && sessions.session(conns[2]) != nullptr);

    std::size_t groundPatchCount = 0;
    std::size_t fullGroundBaselineCount = 0;
    std::size_t p1DropInvCount = 0;
    std::size_t otherDropInvCount = 0;
    for (std::size_t i = 0; i < runtime.sent.size(); ++i)
    {
        const auto decoded = std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[i]));
        if (decoded.messageKind() == MessageKind::ReliableGroundCellPatch)
        {
            ++groundPatchCount;
            TES3MP_REQUIRE(decodeReliableGroundCellPatch(decoded.payload()).has_value());
        }
        else if (decoded.messageKind() == MessageKind::ReliableGroundItemBaseline)
            ++fullGroundBaselineCount;
        else if (decoded.messageKind() == MessageKind::ReliablePlayerInventoryBaseline)
        {
            if (runtime.sentConnections[i] == conns[0])
                ++p1DropInvCount;
            else
                ++otherDropInvCount;
        }
    }
    TES3MP_REQUIRE(groundPatchCount == PlayerCount - 1 && fullGroundBaselineCount == 0);
    TES3MP_REQUIRE(p1DropInvCount == 1 && otherDropInvCount == 0);

    // Tick 6: idle tick after Peer 2 disconnect emits delta ReliableEquipmentUpdate removing Peer 2.
    runtime.clearSent();
    clock.nanoseconds = 204'000'000;
    TES3MP_REQUIRE(application.pump(id<ServerTick>(6)));
    std::size_t disconnectEqDeltas = 0;
    for (std::size_t i = 0; i < runtime.sent.size(); ++i)
    {
        const auto decoded = std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[i]));
        if (decoded.messageKind() == MessageKind::ReliableEquipmentUpdate)
        {
            const auto eq = decodeReliableEquipmentUpdate(decoded.payload());
            TES3MP_REQUIRE(
                eq && !eq->completeBaseline && eq->removedPlayers.size() == 1 && eq->removedPlayers[0] == id<PlayerId>(2));
            ++disconnectEqDeltas;
        }
    }
    TES3MP_REQUIRE(disconnectEqDeltas == PlayerCount - 1);

    // Tick 7..8: New Player 33 joins; existing 31 peers receive delta ReliableEquipmentUpdate carrying Player 33.
    const auto conn33 = id<TransportConnectionId>(PlayerCount + 1);
    runtime.events.push_back({ TransportEventKind::ConnectionAccepted, TransportFailure::None, std::nullopt,
        std::nullopt, conn33, std::nullopt, TransportSecurity::EncryptedUnauthenticated,
        scope(static_cast<std::byte>(PlayerCount + 1)) });
    runtime.incomingByConnection[conn33].push_back({ TransportChannel::ReliableOrdered, helloFrame });
    clock.nanoseconds = 238'000'000;
    TES3MP_REQUIRE(application.pump(id<ServerTick>(7)));
    auto mat33 = AuthenticationMaterial::create({});
    runtime.incomingByConnection[conn33].push_back({ TransportChannel::ReliableOrdered,
        std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
            MessageKind::AuthenticationRequest,
            encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*mat33))))) });
    runtime.clearSent();
    clock.nanoseconds = 240'000'000;
    TES3MP_REQUIRE(application.pump(id<ServerTick>(7)));
    TES3MP_REQUIRE(fixture.reducer.state().activeSessions().size() == PlayerCount);
    clock.nanoseconds = 272'000'000;
    TES3MP_REQUIRE(application.pump(id<ServerTick>(8)));
    const auto p33Id = fixture.reducer.state().findActiveSession(*sessions.session(conn33)->sessionId())->playerId();
    std::size_t joinEqDeltas = 0;
    for (std::size_t i = 0; i < runtime.sent.size(); ++i)
    {
        if (runtime.sentConnections[i] == conn33)
            continue;
        const auto decoded = std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[i]));
        if (decoded.messageKind() == MessageKind::ReliableEquipmentUpdate)
        {
            const auto eq = decodeReliableEquipmentUpdate(decoded.payload());
            TES3MP_REQUIRE(eq && !eq->completeBaseline
                && std::ranges::any_of(eq->members, [&](const auto& m) { return m.player == p33Id; }));
            ++joinEqDeltas;
        }
    }
    TES3MP_REQUIRE(joinEqDeltas == PlayerCount - 1);
}
