#include "actor_content.hpp"
#include "canonical_persistence_file.hpp"
#include "native_inventory_service.hpp"
#include "actor_interest_projection.hpp"
#include "authenticated_join_composition.hpp"
#include "character_content.hpp"
#include "combat_content.hpp"
#include "connection_session_coordinator.hpp"
#include "content_collision.hpp"
#include "interactive_object_content.hpp"
#include "interactive_object_interest_projection.hpp"
#include "interest_projection.hpp"
#include "inventory_content.hpp"
#include "inventory_interest_projection.hpp"
#include "melee_contact_history.hpp"
#include "phase7_proof_profile.hpp"
#include "phase7_queue_telemetry.hpp"
#include "player_identity_file.hpp"
#include "resume_token_context.hpp"
#include "script_module.hpp"
#include "script_package_content.hpp"
#include "server_application.hpp"
#include "server_config.hpp"
#include "tes3mp/combat_replication.hpp"
#include "tes3mp/compact_wire.hpp"
#include "tes3mp/character_creation_protocol.hpp"
#include "tes3mp/interactive_object_catalog.hpp"
#include "tes3mp/interactive_object_replication.hpp"
#include "tes3mp/interactive_object_world.hpp"
#include "tes3mp/inventory_replication.hpp"
#include "weather_projection.hpp"
#include "world_content.hpp"
#include "world_time_projection.hpp"

#include <array>
#include <cassert>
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

    void require(bool condition, int line)
    {
        if (!condition)
        {
            std::cerr << "server_app_tests failure at line " << line << '\n';
            std::abort();
        }
    }

#undef assert
#define assert(condition) require(static_cast<bool>(condition), __LINE__)

    constexpr std::string_view validConfig
        = "bind_address = 127.0.0.1\nport = 25565\ntick_interval_ms = 16\n"
          "disconnect_grace_ms = 30000\njoin_password_file = password.txt\n"
          "content_manifest_id = 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\n"
          "cell_spaces = interior:7;exterior:8\nallowed_cells = interior:7;exterior:8:0:0\n"
          "spawn_cell = interior:7\ndefault_appearance_id = 1\n"
          "spawn_positions = -10:20:30;40:50:60\n"
          "movement_profile = sneak:1024;walk:4097;run:8192;jump:4096\n"
          "collision_content_file = collision.txt\n"
          "actor_content_file = actors.txt\n"
          "interactive_object_content_file = objects.txt\n"
          "inventory_content_file = inventory.txt\n"
          "combat_content_file = combat.txt\ncombat_difficulty = 25\n"
          "player_identity_file = players.txt\nworld_content_file = world.txt\n"
          "script_package_file = scripts.txt\n";

    class FakeRuntime final : public TES3MP::TransportRuntime
    {
    public:
        TES3MP::TransportAdmission<TES3MP::ListenerId> startListener(const TES3MP::ListenerEndpoint&) override
        {
            calls += 'L';
            if (rejectListen)
                return { TES3MP::TransportResult::AtCapacity, std::nullopt };
            return { TES3MP::TransportResult::Accepted, TES3MP::ListenerId::initial() };
        }
        TES3MP::TransportResult stopListener(TES3MP::ListenerId) override
        {
            calls += 'S';
            return TES3MP::TransportResult::Accepted;
        }
        TES3MP::TransportAdmission<TES3MP::ConnectAttemptId> connect(const TES3MP::ConnectionEndpoint&) override
        {
            return { TES3MP::TransportResult::InvalidInput, std::nullopt };
        }
        TES3MP::TransportResult cancelConnect(TES3MP::ConnectAttemptId) override
        {
            return TES3MP::TransportResult::UnknownId;
        }
        TES3MP::TransportResult send(TES3MP::TransportConnectionId connection, TES3MP::TransportChannel channel,
            std::span<const std::byte> bytes) override
        {
            if (std::ranges::find(failedSends, connection) != failedSends.end())
                return TES3MP::TransportResult::UnknownId;
            sentConnections.push_back(connection);
            sentChannels.push_back(channel);
            sent.emplace_back(bytes.begin(), bytes.end());
            return TES3MP::TransportResult::Accepted;
        }
        TES3MP::TransportReceiveResult receive(
            TES3MP::TransportConnectionId connection, std::span<TES3MP::TransportMessage> output) override
        {
            if (receiveResult != TES3MP::TransportResult::Accepted)
                return { receiveResult, 0 };
            auto& source = incomingByConnection.contains(connection) ? incomingByConnection[connection] : incoming;
            const auto count = std::min(output.size(), source.size());
            for (std::size_t index = 0; index < count; ++index)
                output[index] = std::move(source[index]);
            source.erase(source.begin(), source.begin() + static_cast<std::ptrdiff_t>(count));
            return { TES3MP::TransportResult::Accepted, count };
        }
        TES3MP::TransportResult close(TES3MP::TransportConnectionId, TES3MP::TransportCloseMode) override
        {
            ++closes;
            return TES3MP::TransportResult::Accepted;
        }
        TES3MP::TransportPollResult poll(std::span<TES3MP::TransportEvent> output) override
        {
            calls += 'P';
            const auto count = std::min(output.size(), events.size());
            for (std::size_t index = 0; index < count; ++index)
                output[index] = events[index];
            events.erase(events.begin(), events.begin() + static_cast<std::ptrdiff_t>(count));
            return { pollResult, count };
        }
        TES3MP::TransportResult shutdown() override
        {
            calls += 'X';
            return TES3MP::TransportResult::Accepted;
        }

        bool rejectListen = false;
        TES3MP::TransportResult pollResult = TES3MP::TransportResult::Accepted;
        TES3MP::TransportResult receiveResult = TES3MP::TransportResult::Accepted;
        std::string calls;
        std::vector<std::vector<std::byte>> sent;
        std::vector<TES3MP::TransportConnectionId> sentConnections;
        std::vector<TES3MP::TransportChannel> sentChannels;
        std::vector<TES3MP::TransportEvent> events;
        std::vector<TES3MP::TransportMessage> incoming;
        std::map<TES3MP::TransportConnectionId, std::vector<TES3MP::TransportMessage>> incomingByConnection;
        std::size_t closes = 0;
        std::vector<TES3MP::TransportConnectionId> failedSends;
    };

    class WeatherDurabilityProbe final : public CanonicalDurabilityPort
    {
    public:
        CanonicalDurabilityResult commit(const std::shared_ptr<const CanonicalStatePublication>&, CanonicalRevision,
            std::span<const DurableCommandOrder>, const CanonicalInventoryWorld*, const CanonicalCombatWorld*,
            const CanonicalInteractiveObjectWorld*, const CanonicalActorWorld*, const CanonicalWorldState*,
            const CanonicalScriptState*, std::span<const std::byte>) noexcept override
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
        bool randomBytes(std::span<std::byte>) noexcept override { return false; }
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
        bool constantTimeEqual(std::span<const std::byte>, std::span<const std::byte>) noexcept override
        {
            return false;
        }

        std::size_t failOnCall = 0;
        std::vector<std::vector<std::byte>> inputs;
    };

    CapabilityOffer emptyOffer()
    {
        auto versions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 0, 0));
        return std::get<CapabilityOffer>(CapabilityOffer::create(versions, {}, {}));
    }

    CapabilityOffer poseOffer()
    {
        auto versions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 0, 0));
        const std::array capabilities{ vrPoseCapability() };
        return std::get<CapabilityOffer>(CapabilityOffer::create(versions, capabilities, {}));
    }

    CapabilityOffer actorOffer()
    {
        auto versions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 2, 3));
        const std::array capabilities{ actorReplicationCapability() };
        return std::get<CapabilityOffer>(CapabilityOffer::create(versions, capabilities, {}));
    }

    CapabilityOffer locomotionOffer()
    {
        auto versions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 3, 3));
        return std::get<CapabilityOffer>(CapabilityOffer::create(versions, {}, {}));
    }

    CapabilityOffer objectOffer()
    {
        auto versions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 2, 3));
        const std::array capabilities{ interactiveObjectReplicationCapability() };
        return std::get<CapabilityOffer>(CapabilityOffer::create(versions, capabilities, {}));
    }

    CapabilityOffer inventoryObjectOffer()
    {
        auto versions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 2, 3));
        const std::array capabilities{ interactiveObjectReplicationCapability(), inventoryReplicationCapability() };
        return std::get<CapabilityOffer>(CapabilityOffer::create(versions, capabilities, {}));
    }

    CapabilityOffer combatOffer()
    {
        auto versions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 3, 3));
        const std::array capabilities{ actorReplicationCapability(), inventoryReplicationCapability(),
            combatReplicationCapability() };
        return std::get<CapabilityOffer>(CapabilityOffer::create(versions, capabilities, {}));
    }

    CapabilityOffer weatherOffer()
    {
        auto versions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 7, 7));
        const std::array capabilities{ weatherReplicationCapability() };
        return std::get<CapabilityOffer>(CapabilityOffer::create(versions, capabilities, {}));
    }

    InteractiveObjectCatalog sampleObjectCatalog(const ContentManifest& manifest)
    {
        const auto zero = Turn32::fromValue(0);
        const auto tr7
            = Transform(CellId::interior(id<CellSpaceId>(7)), Position3(100, 20, 30), Orientation3(zero, zero, zero));
        const auto tr8 = Transform(
            CellId::exterior(id<CellSpaceId>(8), 0, 0), Position3(500, 20, 30), Orientation3(zero, zero, zero));
        const std::array entries{ InteractiveObjectCatalogEntry{ id<InteractiveObjectId>(1),
                                      InteractiveObjectKind::StandardDoor, CellId::interior(id<CellSpaceId>(7)), tr7,
                                      std::nullopt, ObjectLockDeclaration{ false, 0, std::nullopt },
                                      ObjectTrapDeclaration{ false, std::nullopt } },
            InteractiveObjectCatalogEntry{ id<InteractiveObjectId>(2), InteractiveObjectKind::StandardDoor,
                CellId::exterior(id<CellSpaceId>(8), 0, 0), tr8, std::nullopt,
                ObjectLockDeclaration{ false, 0, std::nullopt }, ObjectTrapDeclaration{ false, std::nullopt } } };
        auto created = InteractiveObjectCatalog::create(manifest, entries);
        assert(created.has_value());
        return std::move(*created);
    }

    AdmissionScopeId scope(std::byte value)
    {
        std::array<std::byte, AdmissionScopeIdBytes> bytes{};
        bytes.fill(value);
        return *AdmissionScopeId::create(bytes);
    }

    class FakeJoinQueue final : public TES3MP::ServerApp::JoinResponseQueue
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
        auto spawn
            = Transform(CellId::interior(id<CellSpaceId>(7)), Position3(10, 20, 30), Orientation3(zero, zero, zero));
        return *AuthenticatedJoinCoordinator::create(
            spawn, id<AppearanceId>(1), { id<SessionId>(1), id<PlayerId>(1), id<EntityId>(1) }, reducer);
    }

    struct JoinFixture
    {
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability{ metrics, events };
        CanonicalCommandReducer reducer{ std::get<CanonicalServerState>(createCanonicalServerState({}, {})),
            observability };
        AuthenticatedJoinCoordinator joins{ joinCoordinator(reducer) };
    };

    class OverflowingJoinScript final : public ServerScriptCallback
    {
    public:
        ServerScriptCallbackResult onEvent(
            const ServerScriptCallbackInput& input, ServerScriptCommandEmitter& output) noexcept override
        {
            const auto& player = input.event().playerState();
            if (!player)
                return ServerScriptCallbackResult::Failed;
            const EntityPrecondition precondition(
                player->entityId(), player->entityRevision(), player->authorityEpoch());
            for (std::size_t index = 0; index <= MaximumServerScriptCommandsPerCallback; ++index)
            {
                if (output.enqueue(
                        ServerScriptPlayerSafePointCommand(player->playerId(), precondition, player->transform()))
                    != ServerScriptEmitResult::Accepted)
                    break;
            }
            return ServerScriptCallbackResult::Accepted;
        }
    };

    struct ScriptJoinFixture
    {
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability{ metrics, events };
        DeterministicServerScriptRuntime scripts;
        CanonicalCommandReducer reducer{ std::get<CanonicalServerState>(createCanonicalServerState({}, {})),
            observability, CanonicalSinkBundle(nullptr, nullptr, &scripts, nullptr), testContentManifest() };
        AuthenticatedJoinCoordinator joins{ joinCoordinator(reducer) };
    };

    TES3MP::ServerApp::ServerConfig parsedConfig()
    {
        auto result = TES3MP::ServerApp::parseServerConfig(validConfig);
        assert(std::holds_alternative<TES3MP::ServerApp::ServerConfig>(result));
        return std::get<TES3MP::ServerApp::ServerConfig>(std::move(result));
    }

    CanonicalServerState fixtureState(
        bool secondExterior, SessionGeneration firstGeneration = SessionGeneration::initial())
    {
        const auto zero = Turn32::fromValue(0);
        const auto interior = CellId::interior(id<CellSpaceId>(7));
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
        std::vector<CanonicalSessionProgress> sessions{ { id<SessionId>(1), firstGeneration, id<PlayerId>(1),
                                                            id<EntityId>(1), std::nullopt },
            { id<SessionId>(2), SessionGeneration::initial(), id<PlayerId>(2), id<EntityId>(2), std::nullopt } };
        return std::get<CanonicalServerState>(createCanonicalServerState(players, sessions));
    }

    CanonicalWorldState fixtureWeatherWorld()
    {
        const std::array<GlobalVariableCatalogEntry, 0> globals{};
        const std::array<QuestCatalogEntry, 0> quests{};
        const std::array<JournalCatalogEntry, 0> journal{};
        const std::array<FactionCatalogEntry, 0> factions{};
        const std::array<DialogueChoiceCatalogEntry, 0> choices{};
        const std::array weatherIds{ id<WeatherId>(1), id<WeatherId>(2) };
        const std::array regions{ WeatherRegionCatalogEntry{
            id<WeatherRegionId>(1), id<WeatherId>(1), 6, 3, { id<WeatherId>(1), id<WeatherId>(2) } } };
        const auto globalsCatalog = GlobalVariableCatalog::create(globals).value();
        const auto questCatalog = QuestJournalCatalog::create(testContentManifestId(), quests, journal).value();
        const auto factionCatalog = FactionDialogueCatalog::create(testContentManifestId(), factions, choices).value();
        const auto weatherCatalog = WeatherCatalog::create(testContentManifestId(), weatherIds, regions).value();
        const auto random
            = Xoshiro256StarStar::fromWorldSeed(99, *RandomStreamKey::fromValues(0x5745415448455231ULL, 0));
        return CanonicalWorldState::initial(
            CanonicalWorldTimeState{}, globalsCatalog, questCatalog, factionCatalog, weatherCatalog, random.snapshot())
            .value();
    }

    struct ChargenNativeFixture final : TES3MP::ServerApp::NativeInventoryService
    {
        std::array<std::byte, 2> image{std::byte{1}, std::byte{1}};
        mutable unsigned projected = 0;
        bool rejectProjection = false;
        bool playerPhysics = false;
        std::vector<uint64_t> appliedControls;
        struct Candidate final : PreparedNativeInventory
        {
            ChargenNativeFixture& service;
            std::array<std::byte, 2> before, after;
            bool consumed = false;
            std::vector<uint64_t> controls;
            Candidate(ChargenNativeFixture& value, PlayerId player, bool completion = true)
                : service(value), before(value.image), after(value.image)
            { if (completion) after.at(player.value() - 1) = std::byte{2}; }
            CanonicalDurabilityResult commit(const NativeInventoryCommit& persist) noexcept override
            {
                if (consumed || before != service.image) return CanonicalDurabilityResult::Rejected;
                const auto result = persist(after);
                if (result == CanonicalDurabilityResult::Committed)
                {
                    service.image = after; consumed = true;
                    service.appliedControls.insert(service.appliedControls.end(), controls.begin(), controls.end());
                }
                return result;
            }
        };
        std::unique_ptr<PreparedNativeInventory> prepareInventory(
            const CanonicalServerState&, const ServerCommandProposal&) override { return {}; }
        std::unique_ptr<PreparedNativeInventory> prepareCharacterCompletion(
            const CanonicalServerState&, PlayerId player, const CharacterProfile&, ServerTick) override
        { return std::make_unique<Candidate>(*this, player); }
        std::span<const std::byte> inventoryImage() const noexcept override { return image; }
        bool hasNativeCombat() const noexcept override { return true; }
        bool ownsPlayerPhysics() const noexcept override { return playerPhysics; }
        bool allowsPlayerMovement(PlayerId) const override { return !playerPhysics; }
        std::unique_ptr<PreparedNativeInventory> prepareNativePlayerTick(const CanonicalServerState&, ServerTick,
            float, std::unique_ptr<PreparedNativeInventory> command, const CanonicalWorldState*,
            std::optional<WaitRestRequest>, std::span<const ServerCommandProposal> controls) override
        {
            if (!playerPhysics) return command;
            assert(!command && controls.size() <= 2);
            auto candidate = std::make_unique<Candidate>(*this, id<PlayerId>(1), false);
            for (const auto& control : controls) candidate->controls.push_back(control.commandSequence().value());
            return candidate;
        }
        const std::array<std::byte, 2>& values(const PreparedNativeInventory* candidate) const
        {
            const auto* staged = dynamic_cast<const Candidate*>(candidate);
            assert(!candidate || (staged && &staged->service == this && !staged->consumed && staged->before == image));
            if (staged) ++projected;
            return staged ? staged->after : image;
        }
        std::optional<TES3MP::ServerApp::InventoryInterestDelivery> projectInventory(
            const CanonicalServerState& players, SessionId target, ServerTick tick, CanonicalRevision revision,
            const PreparedNativeInventory* candidate = nullptr) const override
        {
            if (candidate && rejectProjection) return {};
            const auto* session = players.findActiveSession(target);
            if (!session) return {};
            const auto selected = std::to_integer<uint64_t>(values(candidate).at(session->playerId().value() - 1));
            return TES3MP::ServerApp::InventoryInterestDelivery{target,
                {{{target, session->sessionGeneration(), tick, revision}, session->playerId(), id<InventoryRevision>(selected), {}, {}}},
                {}, {}, std::get<LatestWinsEquipmentSnapshot>(LatestWinsEquipmentSnapshot::create(
                    target, session->sessionGeneration(), tick, revision, {}))};
        }
        std::optional<LatestWinsCombatSnapshot> projectCombat(const CanonicalServerState& players,
            SessionId target, ServerTick tick, CanonicalRevision revision,
            const PreparedNativeInventory* candidate = nullptr) const override
        {
            const auto* session = players.findActiveSession(target);
            if (!session) return {};
            const auto selected = std::to_integer<uint64_t>(values(candidate).at(session->playerId().value() - 1));
            std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> skills{};
            for (size_t i = 0; i < skills.size(); ++i) skills[i].skill = static_cast<ReplicatedCombatSkill>(i);
            auto result = LatestWinsCombatSnapshot::create(target, session->sessionGeneration(), tick, revision,
                session->playerId(), id<CombatRevision>(selected), float(selected), 2, 1, 1, 1, 1, false, {}, skills);
            return std::get<LatestWinsCombatSnapshot>(std::move(result));
        }
    };
    void chargenVisibilityBetweenTicks(bool native = false, bool reverse = false, bool controls = false)
    {
        using namespace TES3MP::ServerApp;
        const auto config = parsedConfig();
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        auto crypto = makeProductionCredentialCrypto();
        assert(crypto);
        struct Identities final : PlayerIdentityPersistence
        {
            bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; }
        } persistence;
        auto registered = PlayerIdentityRegistry::create(*crypto, persistence, {});
        auto identities = std::move(std::get<std::unique_ptr<PlayerIdentityRegistry>>(registered));
        const auto zero = Turn32::fromValue(0);
        const Transform spawn(CellId::interior(id<CellSpaceId>(7)), Position3(0, 0, 0),
            Orientation3(zero, zero, zero));
        const Transform outside(CellId::exterior(id<CellSpaceId>(8), 0, 0), Position3(100, 200, 300),
            Orientation3(zero, zero, zero));
        const CharacterAppearance appearance{ id<RaceRecordId>(1), id<HeadRecordId>(2), id<HairRecordId>(3),
            CharacterSex::Female };
        CharacterRaceDefinition race{ id<RaceRecordId>(1), { appearance } };
        race.femaleAttributes.fill(40);
        race.maleAttributes.fill(40);
        const CharacterClassDefinition characterClass{ id<ClassRecordId>(1), ClassSpecialization::Combat,
            { 0, 1 }, { 2, 3, 4, 5, 6 }, { 7, 8, 9, 10, 11 } };
        const CharacterBirthsignDefinition birthsign{ id<BirthsignRecordId>(1), {} };
        const auto characters = CharacterContentCatalog::create(testContentManifestId(), spawn, outside,
            std::span(&race, 1), std::span(&characterClass, 1), std::span(&birthsign, 1), {}).value();
        CanonicalCommandReducer reducer(std::get<CanonicalServerState>(createCanonicalServerState({}, {})),
            observability, testContentManifest());
        ChargenNativeFixture engine;
        engine.playerPhysics = controls;
        struct Durability final : CanonicalDurabilityPort
        {
            CanonicalDurabilityResult commit(const std::shared_ptr<const CanonicalStatePublication>&,
                CanonicalRevision, std::span<const DurableCommandOrder>, const CanonicalInventoryWorld*,
                const CanonicalCombatWorld*, const CanonicalInteractiveObjectWorld*, const CanonicalActorWorld*,
                const CanonicalWorldState*, const CanonicalScriptState*, std::span<const std::byte> bytes) noexcept override
            { return bytes.size() == 2 ? CanonicalDurabilityResult::Committed : CanonicalDurabilityResult::Rejected; }
        } campaign;
        if (native) assert(reducer.configureDurability(campaign, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &engine));
        auto joins = AuthenticatedJoinCoordinator::create(
            spawn, testContentManifest(), id<SessionId>(1), *identities, reducer).value();
        auto queuePolicy = OutboundQueuePolicy{};
        if (native) queuePolicy.latestRateBurst = 4;
        auto queues = OutboundQueueSet::create(queuePolicy, 2).value();
        FakeAuthentication authentication;
        std::vector<CapabilityId> capabilities{ characterCreationCapability() };
        if (native) { capabilities.push_back(inventoryReplicationCapability()); capabilities.push_back(combatReplicationCapability()); }
        if (controls) capabilities.push_back(playerPhysicsCapability());
        std::ranges::sort(capabilities);
        auto offer = std::get<CapabilityOffer>(CapabilityOffer::create(
            std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 10, 10)), capabilities, {}));
        ConnectionSessionCoordinator sessions(clock, observability,
            SessionTimeoutPolicy::create(30'000'000'000, 30'000'000'000, 30'000'000'000).value(),
            offer, authentication, queues, 2, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &characters,
            nullptr, native ? &engine : nullptr);
        ServerCommandIntakeCoordinator intake(clock, observability, clock.now(), ServerTick::initial(),
            IngressOrdinal::initial(), TickEpoch::NextTick);
        auto lifecycle = ServerLifecycleCoordinator::create(30'000'000'000, reducer).value();
        FakeRuntime runtime;
        ServerApplicationWiring wiring{sessions, joins, *crypto, queues, clock, intake, reducer, lifecycle};
        wiring.nativeInventory = native ? &engine : nullptr;
        ServerApplication application(runtime, config, wiring);
        assert(application.start());
        const auto send = [&](uint64_t connection, MessageClass category, MessageKind kind,
                              std::vector<std::byte> payload) {
            runtime.incomingByConnection[id<TransportConnectionId>(connection)].push_back({
                TransportChannel::ReliableOrdered,
                std::get<std::vector<std::byte>>(encodeProtocolFrame(category, kind, payload)) });
        };
        const auto clearSent = [&] {
            runtime.sent.clear();
            runtime.sentConnections.clear();
            runtime.sentChannels.clear();
        };
        for (uint64_t player : { 1, 2 })
        {
            runtime.events.push_back({ TransportEventKind::ConnectionAccepted, TransportFailure::None, {}, {},
                id<TransportConnectionId>(player), {}, TransportSecurity::EncryptedUnauthenticated,
                scope(std::byte(player)) });
            send(player, MessageClass::SessionControl, MessageKind::ClientHello,
                encodeClientHello(ClientHello::fromOffer(offer)));
            assert(application.pump(intake.nextTick()));
            send(player, MessageClass::SessionControl, MessageKind::AuthenticationRequest,
                encodeAuthenticationRequest(AuthenticationRequest::join(AuthenticationMaterial::create({}).value())));
            assert(application.pump(intake.nextTick()));
            const auto apply = [&](CharacterCreationChoice choice) {
                assert(identities->characterProfile(id<PlayerId>(player)));
                auto result = joins.applyCharacterCreation(id<PlayerId>(player), characters,
                    { identities->characterProfile(id<PlayerId>(player))->revision(), std::move(choice) },
                    intake.nextTick());
                assert(std::holds_alternative<CharacterProfile>(result));
            };
            apply(SetCharacterName{ "Participant" });
            apply(SetCharacterAppearance{ appearance });
            apply(SetCharacterClass{ id<ClassRecordId>(1) });
            apply(SetCharacterBirthsign{ id<BirthsignRecordId>(1) });
        }
        for (uint64_t completedCount : { 1, 2 })
        {
            const auto player = reverse ? 3 - completedCount : completedCount;
            clearSent();
            clock.nanoseconds = completedCount == 1 ? 1'000'000 : 35'000'000;
            const auto before = reducer.canonicalRevision();
            const ClientCharacterCreationCommand complete{ id<SessionId>(player), SessionGeneration::initial(),
                CommandSequence::initial(), id<CommandId>(1), before,
                { identities->characterProfile(id<PlayerId>(player))->revision(), CompleteCharacterCreation{} } };
            if (native)
            {
                engine.rejectProjection = true;
                const auto encoded = std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                    MessageKind::ClientCharacterCreationCommand, encodeClientCharacterCreationCommand(complete)));
                const auto failed = sessions.dispatch(id<TransportConnectionId>(player),
                    {TransportChannel::ReliableOrdered, encoded}, joins, *crypto, intake, intake.nextTick());
                assert(failed == ConnectionSessionResult::ProtocolRejected
                    && reducer.canonicalRevision() == before && engine.image.at(player - 1) == std::byte{1}
                    && identities->characterProfile(id<PlayerId>(player))->lifecycle() == CharacterLifecycle::CreatingCharacter);
                engine.rejectProjection = false;
            }
            send(player, MessageClass::ReliableOperation, MessageKind::ClientCharacterCreationCommand,
                encodeClientCharacterCreationCommand(complete));
            assert(application.pump(intake.nextTick()));
            assert(identities->characterProfile(id<PlayerId>(player))->lifecycle()
                == CharacterLifecycle::EstablishedCharacter);
            assert(reducer.state().findPlayer(id<PlayerId>(player))->transform() == outside);
            if (native)
            {
                // Refill transport tokens without reaching the next simulation
                // tick; queued candidate combat must retain its completed values.
                clock.nanoseconds += 5'000'000;
                assert(application.pump(intake.nextTick()));
                bool inventory = false, combat = false, profile = false;
                for (size_t i = 0; i < runtime.sent.size(); ++i)
                {
                    if (runtime.sentConnections[i].value() != player) continue;
                    const auto frame = std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[i]));
                    if (frame.messageKind() == MessageKind::ReliablePlayerInventoryBaseline)
                        inventory = std::get<ReliablePlayerInventoryBaseline>(decodeReliablePlayerInventoryBaseline(frame.payload())).revision.value() == 2;
                    if (frame.messageKind() == MessageKind::ReliableCharacterProfile)
                    {
                        const auto confirmed = std::get<ReliableCharacterProfile>(decodeReliableCharacterProfile(frame.payload()));
                        profile = confirmed.canonicalRevision == before.next()
                            && confirmed.profile.lifecycle() == CharacterLifecycle::EstablishedCharacter;
                    }
                    if (frame.messageKind() == MessageKind::LatestWinsCombatSnapshot)
                        combat = std::get<LatestWinsCombatSnapshot>(decodeLatestWinsCombatSnapshot(frame.payload())).selfHealth() == 2;
                }
                if (!inventory || !combat || engine.projected < 4)
                    std::cerr << "native completion delivery: player=" << player << " inventory=" << inventory
                        << " combat=" << combat << " projected=" << engine.projected << '\n';
                assert(inventory && combat && profile && engine.image.at(player - 1) == std::byte{2} && engine.projected >= 4);
            }
            // Another transport pump still precedes the next simulation tick.
            ++clock.nanoseconds;
            assert(application.pump(intake.nextTick()));
            clearSent();
            clock.nanoseconds = completedCount == 1 ? 34'000'000 : 67'000'000;
            assert(application.pump(intake.nextTick()));
            std::array<bool, 2> views{}, observations{};
            for (size_t index = 0; index < runtime.sent.size(); ++index)
            {
                const auto frame = std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[index]));
                const auto target = runtime.sentConnections[index].value() - 1;
                if (frame.messageKind() == MessageKind::LatestWinsSnapshot)
                {
                    const auto view = std::get<LatestWinsSnapshot>(decodeLatestWinsSnapshot(frame.payload()));
                    assert(view.header().canonicalRevision() > before && view.view().entries().size() == completedCount);
                    views.at(target) = true;
                }
                if (frame.messageKind() == MessageKind::ReliableObservationBatch)
                {
                    const auto batch = std::get<ReliableObservationBatch>(decodeReliableObservationBatch(frame.payload()));
                    assert(batch.changes().size() == 1 && batch.changes().front().kind
                        == (completedCount == 1 ? ObservationChangeKind::Leave : ObservationChangeKind::Enter));
                    observations.at(target) = true;
                }
            }
            assert(views[0] && views[1] && observations[0] && observations[1]);
        }
        if (controls)
        {
            const auto sample = [&](uint64_t sequence, uint64_t player = 1, bool staleEpoch = false) {
                const auto* entity = reducer.state().findPlayer(id<PlayerId>(player));
                const auto operation = ReliableOperation::create(ReliableOperationHeader(
                    ClientCommandHeader(id<SessionId>(player), SessionGeneration::initial(), id<CommandSequence>(sequence),
                        id<CommandId>(sequence), reducer.canonicalRevision()),
                    EntityPrecondition(entity->entityId(), entity->entityRevision(), staleEpoch
                        ? entity->authorityEpoch().next().value() : entity->authorityEpoch())),
                    PlayerLocomotionInput(id<LocomotionInputTick>(sequence), id<LocomotionInputSequence>(sequence),
                        LocomotionIntent(LocomotionMode::Walk, zero, LinearVelocity3(0,0,0), {}, {}, PlayerMovementControls{})));
                return std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::PlayerControlSample,
                    MessageKind::ClientPlayerControls, encodeReliableOperation(std::get<ReliableOperation>(operation))));
            };
            const auto first = sample(9), last = sample(12);
            auto& incoming = runtime.incomingByConnection[id<TransportConnectionId>(1)];
            incoming.push_back({TransportChannel::PlayerControlLatest, first});
            incoming.push_back({TransportChannel::PlayerControlLatest, last});
            incoming.push_back({TransportChannel::PlayerControlLatest, first});
            assert(application.pump(intake.nextTick()) && engine.appliedControls.empty());
            clock.nanoseconds = 101'000'000;
            assert(application.pump(intake.nextTick()) && engine.appliedControls == std::vector<uint64_t>{12});
            incoming.push_back({TransportChannel::PlayerControlLatest, last});
            incoming.push_back({TransportChannel::PlayerControlLatest, sample(13, 1, true)});
            const auto* entity = reducer.state().findPlayer(id<PlayerId>(1));
            const auto reliable = ReliableOperation::create(ReliableOperationHeader(
                ClientCommandHeader(id<SessionId>(1), SessionGeneration::initial(), CommandSequence::initial(),
                    id<CommandId>(1), reducer.canonicalRevision()),
                EntityPrecondition(entity->entityId(), entity->entityRevision(), entity->authorityEpoch())),
                CellTransition(entity->transform().cell()));
            send(1, MessageClass::ReliableOperation, MessageKind::ReliableOperation,
                encodeReliableOperation(std::get<ReliableOperation>(reliable)));
            clock.nanoseconds = 134'000'000;
            assert(application.pump(intake.nextTick()) && engine.appliedControls == std::vector<uint64_t>{12});
            assert(reducer.state().findActiveSession(id<SessionId>(1))->highestContiguousFinalizedCommand()
                == CommandSequence::initial());
            incoming.push_back({TransportChannel::PlayerControlLatest, sample(13, 2)});
            assert(application.pump(intake.nextTick()) && !sessions.session(id<TransportConnectionId>(1))
                && !reducer.state().findActiveSession(id<SessionId>(1)));
            runtime.incomingByConnection[id<TransportConnectionId>(2)].push_back(
                {TransportChannel::PresentationLatest, sample(14, 2)});
            assert(application.pump(intake.nextTick()) && sessions.size() == 0 && reducer.state().activeSessions().empty());
            std::cout << "PASS player-controls: latest sample, sequence gaps/stale/duplicate/epoch, reliable ordering and authentication\n";
        }
        assert(application.stop());
        std::cout << (native ? "chargen-native-visibility" : "chargen-visibility")
            << (reverse ? " reverse" : "") << ": two staggered completions publish safe-point views and peer leave/enter\n";
    }
}
namespace
{
    void personalDialogueIngress()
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
        const auto versions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 10, 10));
        const auto offer = std::get<CapabilityOffer>(
            CapabilityOffer::create(versions, std::array{ personalDialogueCapability() }, {}));
        ConnectionSessionCoordinator sessions(clock, observability,
            *SessionTimeoutPolicy::create(1000000, 1000000, 1000000), offer, authentication, queues, 2);
        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
        const auto dispatch = [&](uint64_t connection, MessageKind kind, std::vector<std::byte> payload) {
            const auto messageClass = messageDescriptor(kind)->messageClass;
            const auto bytes = std::get<std::vector<std::byte>>(encodeProtocolFrame(messageClass, kind, payload));
            return sessions.dispatch(id<TransportConnectionId>(connection),
                { TransportChannel::ReliableOrdered, bytes }, fixture.joins, crypto, intake, ServerTick::initial());
        };
        ClientDialogueIntent command{ id<SessionId>(1), SessionGeneration::initial(), CommandSequence::initial(),
            id<CommandId>(101), CanonicalRevision::initial(), { 71, 41, 3, 0, "arbitrary passage", -1 } };
        assert(
            sessions.accept(id<TransportConnectionId>(1), scope(std::byte{ 4 })) == ConnectionSessionResult::Accepted);
        assert(dispatch(1, MessageKind::ClientDialogueIntent, encodeClientDialogueIntent(command))
                == ConnectionSessionResult::ProtocolRejected
            && intake.pendingCount() == 0);
        const auto join = [&](uint64_t connection) {
            assert(dispatch(connection, MessageKind::ClientHello, encodeClientHello(ClientHello::fromOffer(offer)))
                == ConnectionSessionResult::Accepted);
            auto material = AuthenticationMaterial::create({});
            assert(dispatch(connection, MessageKind::AuthenticationRequest,
                       encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material))))
                == ConnectionSessionResult::Joined);
        };
        join(1);
        assert(dispatch(1, MessageKind::ClientDialogueIntent, encodeClientDialogueIntent(command))
            == ConnectionSessionResult::CommandSubmitted);
        assert(intake.pendingCount() == 1);
        command.sessionId = id<SessionId>(2);
        assert(dispatch(1, MessageKind::ClientDialogueIntent, encodeClientDialogueIntent(command))
            == ConnectionSessionResult::ProtocolRejected);
        command.sessionId = id<SessionId>(1);
        command.sessionGeneration = id<SessionGeneration>(2);
        assert(dispatch(1, MessageKind::ClientDialogueIntent, encodeClientDialogueIntent(command))
            == ConnectionSessionResult::ProtocolRejected);
        assert(
            sessions.accept(id<TransportConnectionId>(2), scope(std::byte{ 5 })) == ConnectionSessionResult::Accepted);
        join(2);
        command.sessionId = id<SessionId>(2);
        command.sessionGeneration = SessionGeneration::initial();
        assert(dispatch(2, MessageKind::ClientDialogueIntent, encodeClientDialogueIntent(command))
            == ConnectionSessionResult::CommandSubmitted);
        assert(intake.pendingCount() == 2);
        clock.nanoseconds = 33333334;
        const auto pumped = intake.pump();
        assert(pumped);
        size_t admitted = 0;
        for (const auto& batch : pumped.batches())
            for (const auto& stamped : batch.commands())
            {
                const auto* value = std::get_if<DialogueIntentCommandProposal>(&stamped.proposal().payload());
                const auto* owner = fixture.joins.state().findActiveSession(stamped.proposal().sessionId());
                assert(value && owner && owner->playerId().value() == stamped.proposal().sessionId().value()
                    && stamped.proposal().entityPrecondition().entityId() == owner->entityId()
                    && value->command.intent.story == 71);
                ++admitted;
            }
        assert(admitted == 2);
        // Party command ingress: pre-auth/session/generation/malformed rejection and authenticated multi-peer intake.
        ClientPartyCommand partyCmd{ id<SessionId>(1), SessionGeneration::initial(), *CommandSequence::initial().next(),
            id<CommandId>(201), CanonicalRevision::initial(), { 71, 501, 1, 1, PartyCommandKind::Enroll, false } };
        assert(dispatch(1, MessageKind::ClientPartyCommand, encodeClientPartyCommand(partyCmd))
            == ConnectionSessionResult::CommandSubmitted);
        partyCmd.sessionId = id<SessionId>(2);
        assert(dispatch(1, MessageKind::ClientPartyCommand, encodeClientPartyCommand(partyCmd))
            == ConnectionSessionResult::ProtocolRejected);
        partyCmd.sessionId = id<SessionId>(1);
        partyCmd.sessionGeneration = id<SessionGeneration>(2);
        assert(dispatch(1, MessageKind::ClientPartyCommand, encodeClientPartyCommand(partyCmd))
            == ConnectionSessionResult::ProtocolRejected);
        assert(dispatch(1, MessageKind::ClientPartyCommand, std::vector<std::byte>{ std::byte{ 1 }, std::byte{ 2 } })
            == ConnectionSessionResult::ProtocolRejected);
        partyCmd.sessionId = id<SessionId>(2);
        partyCmd.sessionGeneration = SessionGeneration::initial();
        partyCmd.intent = { 71, 501, 1, 2, PartyCommandKind::Enroll, false };
        assert(dispatch(2, MessageKind::ClientPartyCommand, encodeClientPartyCommand(partyCmd))
            == ConnectionSessionResult::CommandSubmitted);
        clock.nanoseconds = 66666668;
        const auto partyPumped = intake.pump();
        assert(partyPumped);
        size_t partyAdmitted = 0;
        for (const auto& batch : partyPumped.batches())
            for (const auto& stamped : batch.commands())
            {
                const auto* value = std::get_if<PartyCommandProposal>(&stamped.proposal().payload());
                const auto* owner = fixture.joins.state().findActiveSession(stamped.proposal().sessionId());
                assert(value && owner && owner->playerId().value() == stamped.proposal().sessionId().value()
                    && value->command.intent.story == 71 && value->command.intent.partyId == 501);
                ++partyAdmitted;
            }
        assert(partyAdmitted == 2);
        std::cout << "PASS personal dialogue & party ingress: authentication/capability/session generation and two "
                     "server-bound characters\n";
    }
}
#ifdef TES3MP_NATIVE_INVENTORY_SCENARIO
namespace TES3MP::ServerApp::Testing
{
    // Synthetic transport and registered profiles; production authentication,
    // credential matching, scheduling, mutation, join and owned delivery.
    void nativeInventoryApplication(NativeInventoryService& native, CanonicalPersistenceFile& persistence, NativeEnvironmentService* environment)
    {
        auto config = parsedConfig();
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        auto cryptoOwner = makeProductionCredentialCrypto();
        assert(cryptoOwner);
        auto& crypto = *cryptoOwner;
        auto limiter = AuthenticationRateLimiter::create(
            AuthenticationRateLimitPolicy::create(16, 32, 100, 100).value(), clock.now());
        auto password = JoinPasswordAuthenticationProvider::create(crypto, AuthenticationMaterial::create({}).value());
        auto tokens = ResumeTokenStore::create(crypto, 30'000);
        assert(limiter && password && tokens);
        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 2).value();
        const auto catalog = ServerScriptStateCatalog::create({}).value();
        auto scripts = CanonicalScriptState::initial(catalog).value();
        const auto restored = persistence.restoredState();
        std::optional<CanonicalWorldState> world;
        if (environment)
        {
            world = persistence.restoredWorld() ? *persistence.restoredWorld() : environment->initialize(fixtureWeatherWorld());
            environment->validate(*world);
        }
        const auto baseTick = persistence.restoredCheckpointTick().value_or(ServerTick::initial());
        struct Collision final : ServerCollisionQuery
        {
            std::optional<ServerCollisionResult> resolve(const ServerCollisionRequest& request) noexcept override
            { return ServerCollisionResult{request.currentRoot.position(), LinearVelocity3(0, 0, 0)}; }
        } collision;
        CanonicalCommandReducer reducer(restored.value_or(std::get<CanonicalServerState>(createCanonicalServerState({}, {}))),
            persistence.restoredStateVersion().value_or(CanonicalStateVersion::initial()),
            persistence.restoredCanonicalRevision().value_or(CanonicalRevision::initial()), baseTick,
            observability, {}, testContentManifest(), collision);
        assert(reducer.configureDurability(persistence, nullptr, nullptr, nullptr, nullptr, world ? &*world : nullptr, &scripts, &native));
        struct IdentityStorage final : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } identityStorage;
        CharacterDerivedState derived;
        derived.attributes.fill(40); derived.skills.fill(10);
        const auto profile = CharacterProfile::restore(CharacterLifecycle::EstablishedCharacter,
            CharacterCreationPhase::Complete, "Native participant",
            CharacterAppearance{id<RaceRecordId>(1), id<HeadRecordId>(1), id<HairRecordId>(1), CharacterSex::Male},
            CharacterClass{id<ClassRecordId>(1)}, id<BirthsignRecordId>(1), derived, {}, id<CharacterProfileRevision>(2)).value();
        std::array<std::array<std::byte, 32>, 2> credentials;
        std::vector<PersistedPlayerIdentity> records;
        const auto zero = Turn32::fromValue(0);
        const Transform spawn(CellId::interior(id<CellSpaceId>(7)), Position3(0, 0, 0), Orientation3(zero, zero, zero));
        for (uint64_t i : {1, 2})
        {
            credentials[i - 1].fill(std::byte(i));
            CredentialDigest digest;
            assert(crypto.sha256(credentials[i - 1], digest));
            const auto* saved = reducer.state().findPlayer(id<PlayerId>(i));
            records.push_back({{id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(1), testContentManifestId()}, digest,
                saved ? *saved : CanonicalPlayerEntityState(id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(1),
                    spawn, LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial()), profile});
        }
        auto identities = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(crypto, identityStorage, records));
        SharedServerAuthenticationService authentication(*limiter, *password, *tokens, clock, identities.get());
        auto joins = AuthenticatedJoinCoordinator::create(spawn, testContentManifest(), id<SessionId>(1), *identities, reducer).value();
        auto lifecycle = ServerLifecycleCoordinator::create(30'000'000'000, reducer).value();
        const auto versions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 2, 3));
        std::vector capabilities{inventoryReplicationCapability()};
        if (environment)
        {
            capabilities.push_back(weatherReplicationCapability());
            capabilities.push_back(worldTimeReplicationCapability());
            capabilities.push_back(nativeEnvironmentCapability());
        }
        if (native.hasNativeDoor()) capabilities.push_back(nativeDoorCapability());
        auto offer = std::get<CapabilityOffer>(CapabilityOffer::create(versions, capabilities, {}));
        ConnectionSessionCoordinator sessions(clock, observability,
            SessionTimeoutPolicy::create(30'000'000'000, 30'000'000'000, 30'000'000'000).value(),
            offer, authentication, queues, 2, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, world ? &*world : nullptr, &native);
        const auto simulationTick = world ? world->time().lastAdvanceTick.next() : baseTick.next();
        assert(simulationTick);
        ServerCommandIntakeCoordinator intake(clock, observability, clock.now(), *simulationTick,
            IngressOrdinal::initial(), restored ? TickEpoch::NextTick : TickEpoch::Zero);
        FakeRuntime runtime;
        ServerApplicationWiring wiring{sessions, joins, crypto, queues, clock, intake, reducer, lifecycle};
        wiring.nativeInventory = &native;
        wiring.nativeEnvironment = environment;
        wiring.world = world ? &*world : nullptr;
        const auto environmentGlobals = GlobalVariableCatalog::create({}).value();
        wiring.globalCatalog = world ? &environmentGlobals : nullptr;
        ServerApplication application(runtime, config, wiring);
        assert(application.start());
        auto send = [&](uint64_t connection, MessageClass category, MessageKind kind, std::vector<std::byte> body) {
            runtime.incomingByConnection[id<TransportConnectionId>(connection)].push_back({TransportChannel::ReliableOrdered,
                std::get<std::vector<std::byte>>(encodeProtocolFrame(category, kind, body))});
        };
        std::optional<ResumeToken> resumeToken;
        auto join = [&](uint64_t connection) {
            runtime.events.push_back({TransportEventKind::ConnectionAccepted, TransportFailure::None, {}, {},
                id<TransportConnectionId>(connection), {}, TransportSecurity::EncryptedUnauthenticated, scope(std::byte(connection))});
            send(connection, MessageClass::SessionControl, MessageKind::ClientHello, encodeClientHello(ClientHello::fromOffer(offer)));
            assert(application.pump(intake.nextTick()));
            send(connection, MessageClass::SessionControl, MessageKind::AuthenticationRequest,
                encodeAuthenticationRequest(AuthenticationRequest::join(AuthenticationMaterial::create({}).value(),
                    // Registered players can connect in either order. Player 2
                    // deliberately precedes player 1, including after recovery.
                    PlayerCredential::create(credentials[2 - connection]))));
            assert(application.pump(intake.nextTick()));
            assert(sessions.session(id<TransportConnectionId>(connection))
                && sessions.session(id<TransportConnectionId>(connection))->sessionId() == id<SessionId>(connection));
            assert(reducer.state().findActiveSession(id<SessionId>(connection))->playerId() == id<PlayerId>(3 - connection));
            if (connection == 1)
                for (const auto& bytes : runtime.sent)
                {
                    const auto frame = std::get<DecodedFrame>(decodeProtocolFrame(bytes));
                    if (frame.messageKind() == MessageKind::AuthenticationAccepted)
                    {
                        auto accepted = std::get<AuthenticationAcceptedMessage>(decodeAuthenticationAccepted(frame.payload()));
                        resumeToken.emplace(accepted.takeToken());
                    }
                }
            if (environment)
            {
                bool timeReceived = false, weatherReceived = false;
                for (size_t index = 0; index < runtime.sent.size(); ++index)
                {
                    if (runtime.sentConnections[index] != id<TransportConnectionId>(connection)) continue;
                    const auto frame = std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[index]));
                    if (frame.messageKind() == MessageKind::ReliableWorldTimeState)
                    {
                        const auto value = std::get<ReliableWorldTimeState>(decodeReliableWorldTimeState(frame.payload()));
                        timeReceived |= value.completeBaseline && value.time == world->time();
                    }
                    if (frame.messageKind() == MessageKind::ReliableWeatherState)
                    {
                        const auto value = std::get<ReliableWeatherState>(decodeReliableWeatherState(frame.payload()));
                        bool matches = value.header().completeBaseline && value.regions().size() == world->weather()->regions.size();
                        for (const auto& region : value.regions())
                        {
                            const auto* expected = world->findWeather(region.region);
                            matches &= expected && expected->currentWeather == region.currentWeather
                                && expected->targetWeather == region.targetWeather && expected->revision == region.revision
                                && expected->transitionStartTick == region.transitionStartTick
                                && expected->transitionEndTick == region.transitionEndTick;
                        }
                        weatherReceived |= matches;
                    }
                }
                assert(timeReceived && weatherReceived);
            }
        };
        auto command = [&](uint64_t session, bool put, uint32_t count, uint64_t sequence) {
            const auto view = native.projectInventory(reducer.state(), id<SessionId>(session), reducer.checkpointTick(), reducer.canonicalRevision()).value();
            const auto& inventory = view.playerInventory.front();
            const auto& container = view.containers.front();
            const auto& stack = (put ? inventory.stacks : container.stacks).front();
            return ClientInventoryTransactionCommand{id<SessionId>(session), SessionGeneration::initial(),
                id<CommandSequence>(sequence), id<CommandId>(sequence), reducer.canonicalRevision(),
                put ? InventoryTransactionKind::PutIntoContainer : InventoryTransactionKind::TakeFromContainer,
                container.container, stack.prototypeId, stack.stackId, count, {}, inventory.revision, container.revision, {}, Position3(0, 0, 0)};
        };
        auto observe = [&](uint64_t connection, uint32_t count) {
            for (uint64_t now = 0; now < 16; ++now)
                (void)queues.pump(runtime, id<TransportConnectionId>(connection), clock.nanoseconds / 1'000'000);
            bool found = false;
            bool environmentTime = false, environmentWeather = false;
            for (size_t i = 0; i < runtime.sent.size(); ++i)
            {
                if (runtime.sentConnections[i] != id<TransportConnectionId>(connection)) continue;
                const auto frame = std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[i]));
                if (environment && frame.messageKind() == MessageKind::ReliableWorldTimeState)
                {
                    const auto received = std::get<ReliableWorldTimeState>(decodeReliableWorldTimeState(frame.payload()));
                    assert(received.time.daysPassed.has_value());
                    environmentTime = true;
                }
                if (environment && frame.messageKind() == MessageKind::ReliableWeatherState)
                {
                    const auto received = std::get<ReliableWeatherState>(decodeReliableWeatherState(frame.payload()));
                    assert(received.regions().size() == world->weather()->regions.size());
                    environmentWeather = true;
                }
                if (frame.messageKind() != MessageKind::ReliableContainerInventoryBaseline) continue;
                const auto baseline = std::get<ReliableContainerInventoryBaseline>(decodeReliableContainerInventoryBaseline(frame.payload()));
                if ((count == 0 && baseline.stacks.empty())
                    || (baseline.stacks.size() == 1 && baseline.stacks[0].count == count)) found = true;
            }
            assert(found);
            if (environment)
            {
                environment->validate(*world);
                assert(persistence.restoredWorld() && *persistence.restoredWorld() == *world);
                if (environmentTime) assert(environmentWeather);
            }
        };
        if (native.hasNativeDoor())
        {
            const auto door = [&](uint64_t session) {
                return *native.projectInventory(reducer.state(), id<SessionId>(session), reducer.checkpointTick(),
                    reducer.canonicalRevision())->groundItems[0].door;
            };
            const auto pump = [&](uint64_t tick) {
                clock.nanoseconds = tick * 33'333'334;
                const bool result = application.pump(id<ServerTick>(tick));
                if (!result) std::cerr << "door application tick " << tick << ": " << application.failure() << '\n';
                assert(result);
            };
            const auto activate = [&](uint64_t session, uint64_t sequence) {
                const auto current = door(session);
                ClientInteractObjectCommand command{id<SessionId>(session), SessionGeneration::initial(),
                    id<CommandSequence>(sequence), id<CommandId>(sequence), reducer.canonicalRevision(),
                    id<InteractiveObjectId>(current.placement), spawn.cell(), spawn.position(),
                    id<ObjectRevision>(current.motion)};
                send(session, MessageClass::ReliableOperation, MessageKind::ClientInteractObjectCommand,
                    encodeClientInteractObjectCommand(command));
            };
            const auto report = [&](uint64_t connection, uint64_t session, uint64_t sequence, bool blocked, uint64_t tick) {
                const auto current = door(session);
                send(connection, MessageClass::ReliableOperation, MessageKind::ClientDoorObstruction,
                    encodeClientDoorObstruction({id<SessionId>(session), SessionGeneration::initial(), id<ServerTick>(tick),
                        current.placement, current.motion, sequence, blocked}));
            };
            const auto deliveredDoor = [&](uint64_t connection) {
                for (unsigned i = 0; i < 16; ++i)
                    (void)queues.pump(runtime, id<TransportConnectionId>(connection), clock.nanoseconds / 1'000'000);
                std::optional<NativeDoorSnapshot> last;
                for (size_t i = 0; i < runtime.sent.size(); ++i)
                {
                    if (runtime.sentConnections[i] != id<TransportConnectionId>(connection)) continue;
                    const auto frame = std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[i]));
                    if (frame.messageKind() == MessageKind::ReliableGroundItemBaseline)
                        last = std::get<ReliableGroundItemBaseline>(decodeReliableGroundItemBaseline(frame.payload())).door;
                }
                assert(last && *last == door(connection));
            };
            join(1);
            activate(1, 1); pump(1); pump(2);
            const auto moving = door(1);
            assert(moving.direction == 1 && moving.angle > 0);
            join(2); // Actual authenticated late join receives the moving angle.
            deliveredDoor(1); deliveredDoor(2);
            report(1, 1, 1, true, 2); pump(3);
            assert(door(1).blocked && door(1).angle == moving.angle);
            report(2, 2, 1, true, 3); report(1, 1, 2, false, 3); pump(4);
            assert(door(2).blocked && door(2).angle == moving.angle);
            report(2, 2, 2, false, 4); pump(5);
            assert(!door(1).blocked && door(1).angle > moving.angle);
            deliveredDoor(1); deliveredDoor(2);
            // Connection 1 cannot impersonate connection 2's sensor. Rejection
            // disconnects the sender without changing the other player's report.
            report(1, 2, 100, true, 5); pump(6);
            assert(!reducer.state().findActiveSession(id<SessionId>(1)) && !door(2).blocked);
            activate(2, 1); pump(7);
            assert(door(2).direction == 2 && door(2).motion != moving.motion);
            deliveredDoor(2);
            assert(application.stop());
            std::cout << "ServerApplication doors: authentication, late join, combined contacts, spoof rejection and reversal passed\n";
            return;
        }
        if (restored)
        {
            join(1); join(2);
            observe(1, 1); observe(2, 1);
            runtime.sent.clear(); runtime.sentConnections.clear(); runtime.sentChannels.clear();
            const auto take = command(2, false, 1, 1);
            send(2, MessageClass::ReliableOperation, MessageKind::ClientInventoryTransactionCommand,
                encodeClientInventoryTransactionCommand(take));
            const auto tick = id<ServerTick>(baseTick.value() + 2);
            clock.nanoseconds = 33'333'334;
            assert(application.pump(tick));
            observe(1, 0); observe(2, 0);
            assert(application.stop());
            std::cout << "ServerApplication recovery: registered credentials rejoin stable actors; continued take delivered to both\n";
            return;
        }
        join(1);
        const auto put = command(1, true, 2, 1);
        send(1, MessageClass::ReliableOperation, MessageKind::ClientInventoryTransactionCommand, encodeClientInventoryTransactionCommand(put));
        clock.nanoseconds = 34'000'000;
        assert(application.pump(id<ServerTick>(1)));
        observe(1, 2);
        join(2); // Late join observes the already committed container.
        observe(2, 2);
        runtime.sent.clear(); runtime.sentConnections.clear(); runtime.sentChannels.clear();
        const auto take = command(2, false, 1, 1);
        send(2, MessageClass::ReliableOperation, MessageKind::ClientInventoryTransactionCommand, encodeClientInventoryTransactionCommand(take));
        clock.nanoseconds = 67'000'000;
        assert(application.pump(id<ServerTick>(2)));
        observe(1, 1); observe(2, 1);
        send(1, MessageClass::ReliableOperation, MessageKind::ClientInventoryTransactionCommand, encodeClientInventoryTransactionCommand(put));
        clock.nanoseconds = 101'000'000;
        assert(application.pump(id<ServerTick>(3)));
        assert(native.projectInventory(reducer.state(), id<SessionId>(1), id<ServerTick>(3), reducer.canonicalRevision())->containers[0].stacks[0].count == 1);
        runtime.sent.clear(); runtime.sentConnections.clear(); runtime.sentChannels.clear();
        const SessionResyncRequest resync(id<SessionId>(2), SessionGeneration::initial(), ResyncReason::LocalFeedGap, reducer.stateVersion());
        send(2, MessageClass::SessionControl, MessageKind::SessionResyncRequest, encodeSessionResyncRequest(resync));
        assert(application.pump(id<ServerTick>(3)));
        observe(2, 1);
        assert(resumeToken);
        // The socket can stop accepting sends before delivering a closed event.
        // Both peers fail in the same pump; canonical disconnect must happen
        // before session bookkeeping is erased, or the resume below is rejected.
        runtime.failedSends = {id<TransportConnectionId>(1), id<TransportConnectionId>(2)};
        const std::array<std::byte, 1> pending{std::byte{0}};
        for (const auto connection : runtime.failedSends)
            assert(queues.enqueue(connection, TransportChannel::ReliableOrdered, pending) == TransportResult::Accepted);
        assert(application.pump(id<ServerTick>(3)));
        assert(!reducer.state().findActiveSession(id<SessionId>(1))
            && !reducer.state().findActiveSession(id<SessionId>(2)));
        runtime.failedSends.clear();
        runtime.events.push_back({TransportEventKind::ConnectionClosed, TransportFailure::None, {}, {},
            id<TransportConnectionId>(1)});
        assert(application.pump(id<ServerTick>(3)));
        runtime.events.push_back({TransportEventKind::ConnectionAccepted, TransportFailure::None, {}, {},
            id<TransportConnectionId>(3), {}, TransportSecurity::EncryptedUnauthenticated, scope(std::byte{3})});
        send(3, MessageClass::SessionControl, MessageKind::ClientHello, encodeClientHello(ClientHello::fromOffer(offer)));
        assert(application.pump(id<ServerTick>(3)));
        send(3, MessageClass::SessionControl, MessageKind::AuthenticationRequest,
            encodeAuthenticationRequest(AuthenticationRequest::resume(std::move(*resumeToken))));
        assert(application.pump(id<ServerTick>(3)));
        assert(sessions.session(id<TransportConnectionId>(3))
            && sessions.session(id<TransportConnectionId>(3))->sessionId() == id<SessionId>(1)
            && sessions.session(id<TransportConnectionId>(3))->generation() == *SessionGeneration::initial().next());
        observe(3, 1);
        // Cross the existing file journal compaction boundary through the real
        // application pump; unchanged ticks must retain the coherent image.
        for (uint64_t tick = 4; tick <= 36; ++tick)
        {
            clock.nanoseconds = tick * 33'333'334;
            assert(application.pump(id<ServerTick>(tick)));
        }
        if (environment)
        {
            // Catch up first, then fail the socket between scheduled steps.
            // The lifecycle barrier is one tick ahead of the native clock.
            const auto entryTick = intake.nextTick();
            clock.nanoseconds = 40 * 33'333'334ULL;
            assert(application.pump(entryTick));
            assert(reducer.checkpointTick() > entryTick);
            const auto completedTick = world->time().lastAdvanceTick;
            const auto futureTick = intake.nextTick();
            assert(futureTick > completedTick);
            runtime.failedSends = {id<TransportConnectionId>(3)};
            assert(queues.enqueue(runtime.failedSends.front(), TransportChannel::ReliableOrdered, pending)
                == TransportResult::Accepted);
            assert(application.pump(futureTick));
            assert(!reducer.state().findActiveSession(id<SessionId>(1)));
            assert(world->time().lastAdvanceTick == completedTick);
            assert(persistence.restoredWorld() && *persistence.restoredWorld() == *world);
            assert(persistence.restoredCheckpointTick() == futureTick);
            // The second invocation reopens this exact prefix and runs the
            // omitted world step once, preserving RNG/time and inventories.
        }
        assert(application.stop());
        std::cout << "ServerApplication with synthetic transport: production authentication, put/take, late join, two owned deliveries, retry, resync, resume and journal compaction\n";
    }
}
#else
namespace
{
    void saveIntervalPersistence()
    {
        using namespace TES3MP::ServerApp;
        const auto base = parseServerConfig(validConfig);
        assert(std::holds_alternative<ServerConfig>(base));
        assert(std::get<ServerConfig>(base).saveIntervalMilliseconds == 600'000);

        const auto custom = parseServerConfig(std::string(validConfig) + "save_interval_ms = 120000\n");
        assert(std::holds_alternative<ServerConfig>(custom)
            && std::get<ServerConfig>(custom).saveIntervalMilliseconds == 120'000);
        const auto zeroInterval = parseServerConfig(std::string(validConfig) + "save_interval_ms = 0\n");
        assert(std::holds_alternative<ServerConfig>(zeroInterval)
            && std::get<ServerConfig>(zeroInterval).saveIntervalMilliseconds == 0);
        assert(std::holds_alternative<ConfigError>(
            parseServerConfig(std::string(validConfig) + "save_interval_ms = 86400001\n")));

        const auto dir = std::filesystem::temp_directory_path() / "tes3mp-save-interval-test";
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir);
        const auto savePath = dir / "world-v2";
        const auto scriptCatalog = ServerScriptStateCatalog::create({}).value();
        const auto scriptState = CanonicalScriptState::initial(scriptCatalog).value();
        std::array<std::byte, 32> cfgBytes{}; cfgBytes[0] = std::byte{7};
        const auto identity = CanonicalPersistenceIdentity::create(
            testContentManifestId(), ServerConfigurationId::fromBytes(cfgBytes).value(), {}, scriptCatalog, {}).value();
        auto opened = CanonicalPersistenceFile::open(savePath, identity);
        assert(std::holds_alternative<std::unique_ptr<CanonicalPersistenceFile>>(opened));
        auto file = std::move(std::get<std::unique_ptr<CanonicalPersistenceFile>>(opened));
        file->setFlushIntervalMilliseconds(600'000);

        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        const auto cell = CellId::interior(id<CellSpaceId>(7));
        const auto zero = Turn32::fromValue(0);
        const auto manifest = std::get<ServerConfig>(base).contentManifest;
        struct NoopCollision final : ServerCollisionQuery
        {
            std::optional<ServerCollisionResult> resolve(const ServerCollisionRequest& request) noexcept override
            { return ServerCollisionResult{request.currentRoot.position(), LinearVelocity3(0, 0, 0)}; }
        } collision;
        const auto makePub = [&](uint64_t tick, bool activeSession) {
            std::vector<CanonicalPlayerEntityState> players{
                CanonicalPlayerEntityState(id<PlayerId>(1), id<EntityId>(1), id<AppearanceId>(100),
                    Transform(cell, Position3(int64_t(tick) * 1024, 0, 0), Orientation3(zero, zero, zero)),
                    LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), id<ServerTick>(tick))
            };
            std::vector<CanonicalSessionProgress> sessions;
            if (activeSession)
                sessions.emplace_back(id<SessionId>(1), SessionGeneration::initial(), id<PlayerId>(1), id<EntityId>(1), std::nullopt);
            auto state = std::get<CanonicalServerState>(createCanonicalServerState(players, sessions));
            CanonicalCommandReducer reducer(std::move(state), id<CanonicalStateVersion>(tick),
                id<CanonicalRevision>(tick), id<ServerTick>(tick), observability, CanonicalSinkBundle{}, manifest, collision);
            return reducer.latestPublication();
        };
        const auto world = fixtureWeatherWorld();
        const std::vector<std::byte> img1(64, std::byte{0x11});
        const std::vector<std::byte> img2(64, std::byte{0x22});
        const std::vector<std::byte> img3(64, std::byte{0x33});

        // First commit on a brand-new save creates the file immediately.
        assert(file->commit(makePub(1, true), id<CanonicalRevision>(1), {}, nullptr, nullptr, nullptr, nullptr,
            &world, &scriptState, img1) == CanonicalDurabilityResult::Committed);
        assert(std::filesystem::exists(savePath));
        assert(file->prefix().latest() && file->prefix().latest()->checkpointTick() == id<ServerTick>(1));

        // Routine tick within save_interval_ms defers disk I/O in memory.
        assert(file->commit(makePub(2, true), id<CanonicalRevision>(2), {}, nullptr, nullptr, nullptr, nullptr,
            &world, &scriptState, img2) == CanonicalDurabilityResult::Committed);
        assert(file->prefix().latest()->checkpointTick() == id<ServerTick>(1));

        // Explicit flush writes the deferred commit atomically to disk.
        assert(file->flush());
        assert(file->prefix().latest()->checkpointTick() == id<ServerTick>(2));
        {
            auto reopened = CanonicalPersistenceFile::open(savePath, identity);
            assert(std::holds_alternative<std::unique_ptr<CanonicalPersistenceFile>>(reopened));
            const auto& r = *std::get<std::unique_ptr<CanonicalPersistenceFile>>(reopened);
            assert(r.restoredCheckpointTick() == id<ServerTick>(2));
            assert(std::ranges::equal(r.prefix().latest()->nativeInventory(), img2));
        }

        // Player disconnect (active session count drops) flushes immediately.
        assert(file->commit(makePub(3, false), id<CanonicalRevision>(3), {}, nullptr, nullptr, nullptr, nullptr,
            &world, &scriptState, img3) == CanonicalDurabilityResult::Committed);
        assert(file->prefix().latest()->checkpointTick() == id<ServerTick>(3));
        {
            auto reopened = CanonicalPersistenceFile::open(savePath, identity);
            assert(std::holds_alternative<std::unique_ptr<CanonicalPersistenceFile>>(reopened));
            const auto& r = *std::get<std::unique_ptr<CanonicalPersistenceFile>>(reopened);
            assert(r.restoredCheckpointTick() == id<ServerTick>(3));
            assert(std::ranges::equal(r.prefix().latest()->nativeInventory(), img3));
        }
        std::filesystem::remove_all(dir, ec);
        std::cout << "PASS save-interval: config bounds, deferred native ticks, explicit flush, and disconnect flush\n";
    }
}
    void scalableWireEndToEnd()
    {
        using namespace TES3MP::ServerApp;
        auto parsedConfig = parseServerConfig(validConfig);
        assert(std::holds_alternative<ServerConfig>(parsedConfig));
        auto config = std::get<ServerConfig>(std::move(parsedConfig));
        assert(config.maxConnections == 64);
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
        assert(queues);
        auto timeouts = *SessionTimeoutPolicy::create(5'000'000, 5'000'000, 5'000'000);

        const std::array prototypes{
            ItemPrototypeDeclaration{ id<ItemPrototypeId>(1), ItemCategory::Miscellaneous, 1, 1, 0, 0, 0, false,
                std::nullopt },
            ItemPrototypeDeclaration{ id<ItemPrototypeId>(2), ItemCategory::Miscellaneous, 1, 1, 0, 0, 0, false,
                std::nullopt },
        };
        auto catalogValue = ItemPrototypeCatalog::create(config.contentManifest, prototypes);
        assert(catalogValue);
        auto itemCatalog = std::move(*catalogValue);
        const auto spawnCell = CellId::interior(id<CellSpaceId>(7));
        const CanonicalItemStack stack1{ id<ItemStackId>(10), id<ItemPrototypeId>(1), 1, 0, 0, std::nullopt };
        const CanonicalItemStack stack2{ id<ItemStackId>(11), id<ItemPrototypeId>(2), 1, 0, 0, std::nullopt };
        const std::array containers{
            CanonicalContainerInventoryState{ id<ContainerId>(1), spawnCell, Position3(20, 20, 30),
                ContainerRevision::initial(), ServerTick::initial(), 0, { stack1, stack2 } },
            CanonicalContainerInventoryState{ id<ContainerId>(2), spawnCell, Position3(40, 20, 30),
                ContainerRevision::initial(), ServerTick::initial(), 0, {} },
        };
        auto inventoryValue = CanonicalInventoryWorld::create(config.contentManifest, itemCatalog, {}, containers);
        assert(inventoryValue);
        auto inventory = std::move(*inventoryValue);

        auto versions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 3, 3));
        const std::array caps{ inventoryReplicationCapability(), scalableWireCapability() };
        auto offer = std::get<CapabilityOffer>(CapabilityOffer::create(versions, caps, {}));
        ConnectionSessionCoordinator sessions(
            clock, observability, timeouts, offer, authentication, *queues, 64, nullptr, nullptr, &inventory);
        JoinFixture fixture;
        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
        auto lifecycle
            = ServerLifecycleCoordinator::create(config.disconnectGraceMilliseconds * 1'000'000, fixture.reducer);
        assert(lifecycle);
        FakeRuntime runtime;
        ServerApplication application(runtime, config,
            { sessions, fixture.joins, crypto, *queues, clock, intake, fixture.reducer, *lifecycle, nullptr, nullptr,
                nullptr, nullptr, nullptr, &itemCatalog, &inventory });
        assert(application.start());

        // 1. Connect 32 concurrent scalable clients (> old hardcoded 8-connection cap!).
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
        assert(application.pump(ServerTick::initial()));
        for (std::size_t i = 0; i < PlayerCount; ++i)
        {
            auto material = AuthenticationMaterial::create({});
            const auto authFrame = std::get<std::vector<std::byte>>(
                encodeProtocolFrame(MessageClass::SessionControl, MessageKind::AuthenticationRequest,
                    encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material)))));
            runtime.incomingByConnection[conns[i]].push_back({ TransportChannel::ReliableOrdered, authFrame });
        }
        assert(application.pump(ServerTick::initial()));
        assert(fixture.reducer.state().activeSessions().size() == PlayerCount);
        // Drain any remaining multi-peer join observation backlog before Tick 1.
        for (std::size_t step = 0; step < 4; ++step)
            for (const auto conn : conns)
                (void)queues->pump(runtime, conn, 1 + step);

        // 2. Tick 1: Player 1 takes an item from Container 1; verify:
        //    - Every CompactWorldSnapshotChunk framed message <= 1,150 B (single UDP MTU)
        //    - Zero legacy LatestWinsSnapshot / LatestWinsEquipmentSnapshot frames sent
        //    - Only Player 1 receives ReliablePlayerInventoryBaseline (0 to the other 31 peers!)
        //    - Only Container 1 (not untouched Container 2!) is sent to observers
        runtime.sent.clear();
        runtime.sentConnections.clear();
        runtime.sentChannels.clear();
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
        assert(application.pump(id<ServerTick>(1)));

        std::size_t compactChunkCount = 0;
        std::size_t maxCompactChunkBytes = 0;
        std::size_t totalCompactBytes = 0;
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
            assert(decoded);
            const auto kind = decoded->messageKind();
            if (kind == MessageKind::CompactWorldSnapshotChunk)
            {
                ++compactChunkCount;
                maxCompactChunkBytes = std::max(maxCompactChunkBytes, runtime.sent[i].size());
                totalCompactBytes += runtime.sent[i].size();
                assert(runtime.sent[i].size() <= ProtocolFrameHeaderBytes + CompactSnapshotMaximumPayloadBytes);
                assert(decodeCompactWorldSnapshotChunk(decoded->payload()).has_value());
            }
            else if (kind == MessageKind::LatestWinsSnapshot)
                ++legacySnapshotCount;
            else if (kind == MessageKind::LatestWinsEquipmentSnapshot)
                ++legacyEquipmentCount;
            else if (kind == MessageKind::ReliableEquipmentUpdate)
            {
                ++reliableEqCount;
                assert(decodeReliableEquipmentUpdate(decoded->payload()).has_value());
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
                assert(std::holds_alternative<ReliableContainerInventoryBaseline>(cb));
                const auto cid = std::get<ReliableContainerInventoryBaseline>(cb).container;
                if (cid == id<ContainerId>(1))
                    ++container1Count;
                else if (cid == id<ContainerId>(2))
                    ++container2Count;
            }
        }
        assert(compactChunkCount >= PlayerCount);
        assert(maxCompactChunkBytes <= 1150);
        assert(legacySnapshotCount == 0 && legacyEquipmentCount == 0);
        assert(reliableEqCount == PlayerCount); // initial seed once per observer
        assert(p1InvCount == 1 && otherInvCount == 0);
        assert(container1Count == PlayerCount && container2Count == 0);

        // 3. Ticks 2..4: Player 1 moves (no equipment/inventory change);
        //    Ticks 2..3 drain the 3-tick initial transition repeat; Tick 4 is
        //    true steady state with stationary suppression + 1-peer trickle!
        std::size_t steadyEqCount = 0;
        std::size_t steadyCompactBytes = 0;
        std::size_t steadyCompactChunks = 0;
        for (std::uint64_t step = 0; step < 3; ++step)
        {
            runtime.sent.clear();
            runtime.sentConnections.clear();
            runtime.sentChannels.clear();
            const auto* p1 = fixture.reducer.state().findPlayer(id<PlayerId>(1));
            assert(p1);
            const ClientCommandHeader moveHdr(s1, SessionGeneration::initial(), id<CommandSequence>(2 + step),
                id<CommandId>(2 + step), fixture.reducer.canonicalRevision());
            const ReliableOperationHeader moveOpHdr(
                moveHdr, EntityPrecondition(p1->entityId(), p1->entityRevision(), p1->authorityEpoch()));
            const auto moveOp = std::get<ReliableOperation>(ReliableOperation::create(moveOpHdr,
                PlayerLocomotionInput(id<LocomotionInputTick>(2 + step), id<LocomotionInputSequence>(1 + step),
                    LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(0), LinearVelocity3(1024, 0, 0)))));
            runtime.incomingByConnection[conns[0]].push_back({ TransportChannel::ReliableOrdered,
                std::get<std::vector<std::byte>>(encodeProtocolFrame(
                    MessageClass::ReliableOperation, MessageKind::ReliableOperation, encodeReliableOperation(moveOp))) });
            clock.nanoseconds = (68 + step * 34) * 1'000'000;
            assert(application.pump(id<ServerTick>(2 + step)));

            steadyEqCount = 0;
            steadyCompactBytes = 0;
            steadyCompactChunks = 0;
            for (std::size_t i = 0; i < runtime.sent.size(); ++i)
            {
                const auto frame = decodeProtocolFrame(runtime.sent[i]);
                const auto* decoded = std::get_if<DecodedFrame>(&frame);
                assert(decoded);
                if (decoded->messageKind() == MessageKind::ReliableEquipmentUpdate)
                    ++steadyEqCount;
                else if (decoded->messageKind() == MessageKind::CompactWorldSnapshotChunk)
                {
                    ++steadyCompactChunks;
                    steadyCompactBytes += runtime.sent[i].size();
                    assert(runtime.sent[i].size() <= 1150);
                }
            }
            assert(steadyEqCount == 0);
        }
        assert(steadyCompactChunks == PlayerCount);
        const std::size_t avgSteadyBytesPerPeer = steadyCompactBytes / PlayerCount;
        assert(avgSteadyBytesPerPeer < 120);

        // 4. Tick 5: Player 1 drops item on ground + Peer 2's reliable queue is SATURATED!
        //    Verify:
        //    - Single slow-peer queue overflow does NOT halt server (pump returns true!)
        //    - ONLY Peer 2 is disconnected/evicted; all other 31 peers stay connected!
        //    - Healthy peers receive compact ReliableGroundCellPatch (NOT full ReliableGroundItemBaseline)!
        runtime.sent.clear();
        runtime.sentConnections.clear();
        runtime.sentChannels.clear();
        const std::array<std::byte, 1> filler{};
        for (std::size_t f = 0; f < OutboundQueuePolicy::MaxReliableMessages; ++f)
            assert(queues->enqueue(conns[1], TransportChannel::ReliableOrdered, filler) == TransportResult::Accepted);

        const auto invRev = inventory.findPlayer(id<PlayerId>(1))->revision;
        const ClientInventoryTransactionCommand drop{ .sessionId = s1,
            .sessionGeneration = SessionGeneration::initial(),
            .commandSequence = id<CommandSequence>(5),
            .commandId = id<CommandId>(5),
            .observedCanonicalRevision = fixture.reducer.canonicalRevision(),
            .kind = InventoryTransactionKind::DropItem,
            .containerId = std::nullopt,
            .prototypeId = id<ItemPrototypeId>(1),
            .stackId = id<ItemStackId>(10),
            .count = 1,
            .expectedInventoryRevision = invRev,
            .expectedContainerRevision = std::nullopt,
            .interactionOrigin = fixture.reducer.state().findPlayer(id<PlayerId>(1))->transform().position() };
        runtime.incomingByConnection[conns[0]].push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ClientInventoryTransactionCommand, encodeClientInventoryTransactionCommand(drop))) });
        clock.nanoseconds = 170'000'000;
        assert(application.pump(id<ServerTick>(5)));
        assert(fixture.reducer.state().activeSessions().size() == PlayerCount - 1);
        assert(sessions.session(conns[1]) == nullptr);
        assert(sessions.session(conns[0]) != nullptr);
        assert(sessions.session(conns[2]) != nullptr);

        std::size_t groundPatchCount = 0;
        std::size_t fullGroundBaselineCount = 0;
        std::size_t p1DropInvCount = 0;
        std::size_t otherDropInvCount = 0;
        for (std::size_t i = 0; i < runtime.sent.size(); ++i)
        {
            const auto frame = decodeProtocolFrame(runtime.sent[i]);
            const auto* decoded = std::get_if<DecodedFrame>(&frame);
            assert(decoded);
            if (decoded->messageKind() == MessageKind::ReliableGroundCellPatch)
            {
                ++groundPatchCount;
                assert(decodeReliableGroundCellPatch(decoded->payload()).has_value());
            }
            else if (decoded->messageKind() == MessageKind::ReliableGroundItemBaseline)
                ++fullGroundBaselineCount;
            else if (decoded->messageKind() == MessageKind::ReliablePlayerInventoryBaseline)
            {
                if (runtime.sentConnections[i] == conns[0])
                    ++p1DropInvCount;
                else
                    ++otherDropInvCount;
            }
        }
        assert(groundPatchCount == PlayerCount - 1 && fullGroundBaselineCount == 0);
        assert(p1DropInvCount == 1 && otherDropInvCount == 0);

        // 5. Tick 6 (pure idle tick after Peer 2 disconnect): verify all 31 remaining
        //    scalable peers receive a compact delta ReliableEquipmentUpdate removing Peer 2.
        runtime.sent.clear();
        runtime.sentConnections.clear();
        runtime.sentChannels.clear();
        clock.nanoseconds = 204'000'000;
        assert(application.pump(id<ServerTick>(6)));
        std::size_t disconnectEqDeltas = 0;
        for (std::size_t i = 0; i < runtime.sent.size(); ++i)
        {
            const auto frame = decodeProtocolFrame(runtime.sent[i]);
            const auto* decoded = std::get_if<DecodedFrame>(&frame);
            assert(decoded);
            if (decoded->messageKind() == MessageKind::ReliableEquipmentUpdate)
            {
                const auto eq = decodeReliableEquipmentUpdate(decoded->payload());
                assert(eq && !eq->completeBaseline && eq->removedPlayers.size() == 1
                    && eq->removedPlayers[0] == id<PlayerId>(2));
                ++disconnectEqDeltas;
            }
        }
        assert(disconnectEqDeltas == PlayerCount - 1);

        // 6. Tick 7: New Player 33 joins on this non-native server (zero movement/inventory
        //    mutations); verify all 31 existing scalable peers receive a compact delta
        //    ReliableEquipmentUpdate carrying Player 33 on the next tick.
        const auto conn33 = id<TransportConnectionId>(PlayerCount + 1);
        runtime.events.push_back({ TransportEventKind::ConnectionAccepted, TransportFailure::None, std::nullopt,
            std::nullopt, conn33, std::nullopt, TransportSecurity::EncryptedUnauthenticated,
            scope(static_cast<std::byte>(PlayerCount + 1)) });
        runtime.incomingByConnection[conn33].push_back({ TransportChannel::ReliableOrdered, helloFrame });
        clock.nanoseconds = 238'000'000;
        assert(application.pump(id<ServerTick>(7)));
        auto mat33 = AuthenticationMaterial::create({});
        runtime.incomingByConnection[conn33].push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
                MessageKind::AuthenticationRequest,
                encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*mat33))))) });
        runtime.sent.clear();
        runtime.sentConnections.clear();
        runtime.sentChannels.clear();
        clock.nanoseconds = 240'000'000;
        assert(application.pump(id<ServerTick>(7)));
        assert(fixture.reducer.state().activeSessions().size() == PlayerCount);
        clock.nanoseconds = 272'000'000;
        assert(application.pump(id<ServerTick>(8)));
        const auto p33Id = fixture.reducer.state().findActiveSession(*sessions.session(conn33)->sessionId())->playerId();
        std::size_t joinEqDeltas = 0;
        for (std::size_t i = 0; i < runtime.sent.size(); ++i)
        {
            if (runtime.sentConnections[i] == conn33)
                continue;
            const auto frame = decodeProtocolFrame(runtime.sent[i]);
            const auto* decoded = std::get_if<DecodedFrame>(&frame);
            assert(decoded);
            if (decoded->messageKind() == MessageKind::ReliableEquipmentUpdate)
            {
                const auto eq = decodeReliableEquipmentUpdate(decoded->payload());
                assert(eq && !eq->completeBaseline
                    && std::ranges::any_of(eq->members, [&](const auto& m) { return m.player == p33Id; }));
                ++joinEqDeltas;
            }
        }
        assert(joinEqDeltas == PlayerCount - 1);

        std::cout << "PASS scalable-wire 32p: max_chunk=" << maxCompactChunkBytes
                  << "B avg_steady_tick=" << avgSteadyBytesPerPeer
                  << "B/peer steady_eq=0 slow_peer_isolated=ok join_disc_eq_deltas=ok\n";
    }

int main(int argc, char** argv)
{
    using namespace TES3MP::ServerApp;
    if (argc == 2 && std::string_view(argv[1]) == "scalable-wire")
    {
        scalableWireEndToEnd();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "save-interval")
    {
        saveIntervalPersistence();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "personal-dialogue-ingress")
    {
        personalDialogueIngress();
        return 0;
    }
    if (argc > 1)
    {
        assert(argc == 2 && (std::string_view(argv[1]) == "chargen-visibility"
            || std::string_view(argv[1]) == "player-controls"
            || std::string_view(argv[1]) == "chargen-native-visibility"
            || std::string_view(argv[1]) == "chargen-native-visibility-reverse"));
        chargenVisibilityBetweenTicks(std::string_view(argv[1]) != "chargen-visibility",
            std::string_view(argv[1]) == "chargen-native-visibility-reverse", std::string_view(argv[1]) == "player-controls");
        return 0;
    }
    chargenVisibilityBetweenTicks();
    {
        const auto resumedGeneration = *SessionGeneration::initial().next();
        const auto players = fixtureState(false, resumedGeneration);
        const auto initial = fixtureWeatherWorld();
        auto baseline
            = projectWeatherBaseline(players, initial, id<SessionId>(1), id<ServerTick>(4), id<CanonicalRevision>(7));
        assert(baseline && baseline->chunks.size() == 1);
        const auto& baselineChunk = baseline->chunks.front();
        assert(baselineChunk.header().completeBaseline
            && baselineChunk.header().targetSessionGeneration == resumedGeneration
            && baselineChunk.header().canonicalRevision == id<CanonicalRevision>(7)
            && baselineChunk.regions().size() == 1 && baselineChunk.regions()[0].currentWeather == id<WeatherId>(1));
        auto timeBaseline
            = projectWorldTimeBaseline(players, initial, id<SessionId>(1), id<ServerTick>(4), id<CanonicalRevision>(7));
        assert(timeBaseline && timeBaseline->completeBaseline
            && timeBaseline->targetSessionGeneration == resumedGeneration && timeBaseline->time == initial.time());
        auto timeUpdate = projectWorldTimeUpdate(
            initial, id<SessionId>(1), resumedGeneration, id<ServerTick>(5), id<CanonicalRevision>(8));
        assert(timeUpdate && !timeUpdate->completeBaseline && timeUpdate->time == initial.time());

        auto changedValue = setCanonicalWeather(
            initial, id<WeatherRegionId>(1), WeatherRevision::initial(), id<WeatherId>(2), id<ServerTick>(5));
        const auto* changed = std::get_if<CanonicalWorldState>(&changedValue);
        assert(changed);
        auto update = projectWeatherUpdate(
            initial, *changed, id<SessionId>(1), resumedGeneration, id<ServerTick>(5), id<CanonicalRevision>(8));
        assert(update && update->chunks.size() == 1 && !update->chunks[0].header().completeBaseline
            && update->chunks[0].regions().size() == 1
            && update->chunks[0].regions()[0].targetWeather == id<WeatherId>(2)
            && update->chunks[0].regions()[0].transitionStartTick == id<ServerTick>(5)
            && update->chunks[0].regions()[0].transitionEndTick == id<ServerTick>(8));

        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 1);
        const auto connection = TransportConnectionId::initial();
        assert(queues && queues->attach(connection) == TransportResult::Accepted);
        const std::array<std::byte, 1> filler{};
        for (std::size_t index = 0; index < OutboundQueuePolicy::MaxReliableMessages; ++index)
            assert(queues->enqueue(connection, TransportChannel::ReliableOrdered, filler) == TransportResult::Accepted);
        std::vector<std::vector<std::byte>> frames;
        std::vector<OutboundQueueSet::AtomicMessage> messages;
        frames.reserve(update->chunks.size());
        messages.reserve(update->chunks.size());
        assert(appendWeatherMessages(frames, messages, connection, *update));
        assert(queues->enqueueMessagesAtomically(messages) == TransportResult::WouldBlock);
        FakeRuntime runtime;
        std::size_t drained = 0;
        while (queues->hasPending(connection) == true)
        {
            assert(queues->pump(runtime, connection, drained) == OutboundPumpResult::Progress);
            ++drained;
        }
        assert(runtime.sent.size() == OutboundQueuePolicy::MaxReliableMessages);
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
        const std::array<GlobalVariableCatalogEntry, 0> noGlobals{};
        const auto globalCatalog = GlobalVariableCatalog::create(noGlobals).value();
        auto world = fixtureWeatherWorld();
        CanonicalCommandReducer reducer(
            std::get<CanonicalServerState>(createCanonicalServerState({}, {})), observability);
        assert(reducer.configureDurability(durability, nullptr, nullptr, nullptr, nullptr, &world));
        auto joins = joinCoordinator(reducer);
        ConnectionSessionCoordinator sessions(clock, observability, timeouts, weatherOffer(), authentication, *queues,
            1, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &world);
        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
        auto lifecycle = ServerLifecycleCoordinator::create(config.disconnectGraceMilliseconds * 1'000'000, reducer);
        assert(lifecycle);
        ServerApplicationWiring wiring{ sessions, joins, crypto, *queues, clock, intake, reducer, *lifecycle };
        wiring.globalCatalog = &globalCatalog;
        wiring.world = &world;
        ServerApplication application(runtime, config, wiring);
        const auto connection = TransportConnectionId::initial();
        runtime.events.push_back(
            { TransportEventKind::ConnectionAccepted, TransportFailure::None, std::nullopt, std::nullopt, connection,
                std::nullopt, TransportSecurity::EncryptedUnauthenticated, scope(std::byte{ 11 }) });
        runtime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ClientHello,
                encodeClientHello(ClientHello::fromOffer(weatherOffer())))) });
        assert(application.start());
        const bool initialPumped = application.pump(ServerTick::initial());
        if (!initialPumped)
            std::cerr << "weather application initial pump: " << application.failure() << '\n';
        assert(initialPumped);
        auto material = AuthenticationMaterial::create({});
        runtime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(
                encodeProtocolFrame(MessageClass::SessionControl, MessageKind::AuthenticationRequest,
                    encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material))))) });
        assert(application.pump(ServerTick::initial()));
        bool sawJoinBaseline = false;
        for (const auto& bytes : runtime.sent)
        {
            const auto decoded = decodeProtocolFrame(bytes);
            const auto* frame = std::get_if<DecodedFrame>(&decoded);
            sawJoinBaseline = sawJoinBaseline || (frame && frame->messageKind() == MessageKind::ReliableWeatherState);
        }
        assert(sawJoinBaseline && durability.commits != 0 && !durability.weatherSentBeforeAcknowledgement);

        runtime.sent.clear();
        runtime.sentConnections.clear();
        runtime.sentChannels.clear();
        durability.weatherSentBeforeAcknowledgement = false;
        clock.nanoseconds = 200'000'000;
        assert(application.pump(id<ServerTick>(5)));
        assert(application.pump(id<ServerTick>(6)));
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
        if (!sawRevisionedUpdate)
            std::cerr << "weather update missing after " << runtime.sent.size() << " sent frames; revision "
                      << world.weather()->regions[0].revision.value() << '\n';
        assert(sawRevisionedUpdate && !durability.weatherSentBeforeAcknowledgement);
    }
    {
        const auto manifestId
            = ContentManifestId::fromHex("6a36b3a30eb45a8473e4e635880a182045c254657d5931c136aabf3fb5605ea8");
        const auto spaces = parseCellSpaceDeclarations("interior:1;interior:2;interior:3;exterior:4");
        const auto cells = parseContentCells("interior:1;interior:2;interior:3;exterior:4:-2:-9");
        const auto movement = parseMovementProfile("sneak:4;walk:8;run:16;jump:12");
        const auto appearance = AppearanceId::fromValue(100);
        auto manifest = manifestId && spaces && cells && movement && appearance
            ? ContentManifest::create(*manifestId, *spaces, *cells, *appearance, *movement)
            : std::nullopt;
        assert(manifest);
        const auto path = std::filesystem::path(TES3MP_SOURCE_ROOT) / "files/data/tes3mp/vanilla-characters.txt";
        auto loaded = loadCharacterContent(path, *manifest);
        const auto* catalog = std::get_if<CharacterContentCatalog>(&loaded);
        const CharacterAppearance stockMale{ *RaceRecordId::fromValue(*characterRecordId("Dark Elf")),
            *HeadRecordId::fromValue(*characterRecordId("b_n_dark elf_m_head_01")),
            *HairRecordId::fromValue(*characterRecordId("b_n_dark elf_m_hair_01")), CharacterSex::Male };
        const CharacterAppearance stockFemale{ *RaceRecordId::fromValue(*characterRecordId("Dark Elf")),
            *HeadRecordId::fromValue(*characterRecordId("b_n_dark elf_f_head_01")),
            *HairRecordId::fromValue(*characterRecordId("b_n_dark elf_f_hair_01")), CharacterSex::Female };
        const auto* darkElf = catalog ? catalog->find(stockMale.race) : nullptr;
        constexpr std::array vanillaRaces{ "Argonian", "Breton", "Dark Elf", "High Elf", "Imperial", "Khajiit", "Nord",
            "Orc", "Redguard", "Wood Elf" };
        std::size_t packagedAppearanceCount = 0;
        for (const std::string_view raceName : vanillaRaces)
        {
            const auto raceId = characterRecordId(raceName);
            const auto* race = raceId ? catalog->find(*RaceRecordId::fromValue(*raceId)) : nullptr;
            assert(race);
            packagedAppearanceCount += race->appearances.size();
        }
        assert(catalog && catalog->creationSpawn().cell() == CellId::interior(id<CellSpaceId>(1))
            && catalog->creationSpawn().position() == Position3(62464, -138240, 24576)
            && catalog->creationSpawn().orientation().z() == Turn32::fromValue(4056358002u)
            && catalog->completionSpawn().cell() == CellId::exterior(id<CellSpaceId>(4), -2, -9)
            && catalog->completionSpawn().position() == Position3(-10443674, -73251021, 237568)
            && catalog->completionSpawn().orientation().z() == Turn32::fromValue(536870912u)
            && packagedAppearanceCount == 1181 && darkElf
            && std::ranges::find(darkElf->appearances, stockMale) != darkElf->appearances.end()
            && std::ranges::find(darkElf->appearances, stockFemale) != darkElf->appearances.end()
            && catalog->find(*ClassRecordId::fromValue(*characterRecordId("Warrior")))
            && catalog->find(*BirthsignRecordId::fromValue(*characterRecordId("Fay")))
            && catalog->startingInventory().size() == 4
            && catalog->startingInventory()[0].prototype == id<ItemPrototypeId>(579706974062055657ull)
            && catalog->startingInventory()[0].equipmentSlot == static_cast<std::uint8_t>(EquipmentSlot::CarriedRight)
            && catalog->startingInventory()[1].prototype == id<ItemPrototypeId>(9071396267722241944ull)
            && catalog->startingInventory()[1].equipmentSlot == static_cast<std::uint8_t>(EquipmentSlot::CarriedLeft)
            && catalog->startingInventory()[2].prototype == id<ItemPrototypeId>(12936841098047256804ull)
            && !catalog->startingInventory()[2].equipmentSlot
            && catalog->startingInventory()[3].prototype == id<ItemPrototypeId>(16269827911551786073ull)
            && !catalog->startingInventory()[3].equipmentSlot);

        const auto contentRoot = std::filesystem::path(TES3MP_SOURCE_ROOT) / "files/data/tes3mp";
        auto packagedCollisionResult = ContentCollisionProvider::load(contentRoot / "vanilla-collision.txt", *manifest);
        auto* packagedCollisionValue = std::get_if<std::unique_ptr<ContentCollisionProvider>>(&packagedCollisionResult);
        assert(packagedCollisionValue && *packagedCollisionValue);
        auto packagedActorsResult = loadActorContent(contentRoot / "vanilla-actors.txt", *manifest);
        auto* packagedActors = std::get_if<ActorCatalog>(&packagedActorsResult);
        auto packagedInventoryResult = loadInventoryContent(contentRoot / "vanilla-inventory.txt", *manifest);
        auto* packagedInventory = std::get_if<InventoryContent>(&packagedInventoryResult);
        assert(packagedActors && packagedInventory && packagedActors->entries().size() == 1
            && packagedActors->entries()[0].prototypeId == id<ActorPrototypeId>(9941342243677752440ull)
            && (*packagedCollisionValue)
                ->canOccupy(packagedActors->entries()[0].initialRoot.cell(),
                    packagedActors->entries()[0].initialRoot.position())
            && packagedInventory->catalog.find(id<ItemPrototypeId>(579706974062055657ull)));
        auto packagedCombatResult = packagedActors && packagedInventory
            ? loadCombatContent(
                  contentRoot / "vanilla-combat.txt", *manifest, *packagedActors, packagedInventory->catalog)
            : CombatContentLoadResult{ CombatContentError{} };
        const auto* packagedCombat = std::get_if<CombatContent>(&packagedCombatResult);
        assert(packagedCombat && packagedCombat->world.actors().size() == 1
            && packagedCombat->weapons.find(id<ItemPrototypeId>(579706974062055657ull))
            && packagedCombat->weapons.findArmor(id<ItemPrototypeId>(9071396267722241944ull))
            && packagedCombat->weapons.findArmor(id<ItemPrototypeId>(9071396267722241944ull))->baseArmor == 10.f
            && packagedCombat->world.actors()[0].creature && packagedCombat->playerTemplate.maximumMagicka == 50.f
            && packagedCombat->playerTemplate.armorSkills[static_cast<std::size_t>(ArmorSkill::LightArmor)] == 5.f
            && std::abs(packagedCombat->playerTemplate.healthRecoveryPerSecond - 0.025f) < 0.000001f
            && std::abs(packagedCombat->playerTemplate.magickaRecoveryPerSecond - 0.0375f) < 0.000001f
            && std::abs(packagedCombat->playerTemplate
                            .skillRules[static_cast<std::size_t>(CombatProgressionSkill::ShortBlade)]
                            .useGain
                   - 0.15f)
                < 0.000001f);
    }
    {
        TES3MP::ServerApp::Phase7QueueTelemetry telemetry;
        const auto record = [&](TransportTelemetryKind kind, TransportChannel channel, std::uint64_t value) {
            assert(telemetry.tryRecord({ kind, TransportTelemetryDirection::Outbound, channel, value })
                == TransportTelemetryResult::Accepted);
        };
        record(TransportTelemetryKind::QueuedMessages, TransportChannel::ReliableOrdered, 3);
        record(TransportTelemetryKind::QueuedBytes, TransportChannel::ReliableOrdered, 30);
        record(TransportTelemetryKind::QueuedMessages, TransportChannel::LatestWins, 1);
        record(TransportTelemetryKind::QueuedBytes, TransportChannel::LatestWins, 10);
        assert(!telemetry.takeDrainEvidence());
        record(TransportTelemetryKind::QueuedMessages, TransportChannel::ReliableOrdered, 0);
        record(TransportTelemetryKind::QueuedBytes, TransportChannel::ReliableOrdered, 0);
        record(TransportTelemetryKind::QueuedMessages, TransportChannel::LatestWins, 0);
        record(TransportTelemetryKind::QueuedBytes, TransportChannel::LatestWins, 0);
        const auto evidence = telemetry.takeDrainEvidence();
        assert(evidence && evidence->reliableHighWaterMessages == 3 && evidence->reliableHighWaterBytes == 30
            && evidence->latestHighWaterMessages == 1 && evidence->latestHighWaterBytes == 10
            && !telemetry.takeDrainEvidence());
    }
    static_assert(Phase7ProtocolMajor == 1 && Phase7ProtocolMinimumMinor == 10 && Phase7ProtocolMaximumMinor == 10);
    static_assert(Phase7SourceAuthenticationBurst == 8 && Phase7GlobalAuthenticationBurst == 128
        && Phase7AuthenticationRefillMilliseconds == 1'000 && Phase7ConnectionCapacity == 64);
    static_assert(!phase7ProofDisconnectGraceAccepted(MinimumResumeTokenLifetimeMilliseconds - 1));
    static_assert(phase7ProofDisconnectGraceAccepted(MinimumResumeTokenLifetimeMilliseconds));
    static_assert(phase7ProofDisconnectGraceAccepted(MaximumResumeTokenLifetimeMilliseconds));
    static_assert(!phase7ProofDisconnectGraceAccepted(MaximumResumeTokenLifetimeMilliseconds + 1));
    {
        const auto before = fixtureState(false);
        const auto after = fixtureState(true);
        auto baseline = projectInterestBaseline(
            before, id<SessionId>(1), id<ServerTick>(4), id<CanonicalRevision>(4), id<CanonicalStateVersion>(4));
        assert(baseline && baseline->baseline.members().size() == 2 && baseline->view.view().entries().size() == 2
            && sharesInterest(before, id<SessionId>(1), id<SessionId>(2))
            && !sharesInterest(after, id<SessionId>(1), id<SessionId>(2)));
        auto projected = projectInterestChanges(before, after, id<ServerTick>(4), id<CanonicalRevision>(4));
        assert(projected && projected->size() == 2);
        assert((*projected)[0].targetSession == id<SessionId>(1));
        assert(((*projected)[0].observations.changes().size() == 1
            && (*projected)[0].observations.changes()[0]
                == ObservationChange{ id<PlayerId>(2), id<EntityId>(2), ObservationChangeKind::Leave }));
        assert((*projected)[0].view.view().entries().size() == 1
            && (*projected)[0].view.view().entries()[0].playerId() == id<PlayerId>(1));
        assert(((*projected)[1].observations.changes().size() == 1
            && (*projected)[1].observations.changes()[0]
                == ObservationChange{ id<PlayerId>(1), id<EntityId>(1), ObservationChangeKind::Leave }));
        assert((*projected)[1].view.view().entries().size() == 1
            && (*projected)[1].view.view().entries()[0].playerId() == id<PlayerId>(2));
        assert(projectInterestChanges(after, after, id<ServerTick>(5), id<CanonicalRevision>(5))->empty());

        const std::array remainingPlayers{ before.players()[0] };
        const std::array remainingSessions{ before.activeSessions()[0] };
        const auto expired
            = std::get<CanonicalServerState>(createCanonicalServerState(remainingPlayers, remainingSessions));
        auto expirationOutput = projectInterestChanges(before, expired, id<ServerTick>(5), id<CanonicalRevision>(5));
        assert(expirationOutput && expirationOutput->size() == 1
            && (*expirationOutput)[0].targetSession == id<SessionId>(1));
        assert(((*expirationOutput)[0].observations.changes().size() == 1
            && (*expirationOutput)[0].observations.changes()[0]
                == ObservationChange{ id<PlayerId>(2), id<EntityId>(2), ObservationChangeKind::Leave }));

        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 1);
        const auto connection = TransportConnectionId::initial();
        assert(queues->attach(connection) == TransportResult::Accepted);
        assert(admitInterestChange(*queues, connection, (*projected)[0]));
        FakeRuntime runtime;
        assert(queues->pump(runtime, connection, 0) == OutboundPumpResult::Progress);
        assert(runtime.sent.size() == 2);
        assert(std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[0])).messageKind()
            == MessageKind::ReliableObservationBatch);
        assert(std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[1])).messageKind()
            == MessageKind::LatestWinsSnapshot);

        auto blockedPolicy = OutboundQueuePolicy{};
        blockedPolicy.reliableMessages = 0;
        auto blocked = OutboundQueueSet::create(blockedPolicy, 1);
        assert(blocked->attach(connection) == TransportResult::Accepted);
        assert(!admitInterestChange(*blocked, connection, (*projected)[0]));
        assert(blocked->pump(runtime, connection, 1) == OutboundPumpResult::Idle);
    }
    {
        const auto negotiated
            = std::get<ServerHello>(negotiateClientHello(ClientHello::fromOffer(emptyOffer()), emptyOffer()));
        RecordingCrypto first;
        RecordingCrypto second;
        const auto firstContext = makeResumeTokenContext(negotiated, first);
        const auto secondContext = makeResumeTokenContext(negotiated, second);
        assert(firstContext && secondContext && *firstContext == *secondContext);
        assert(first.inputs.size() == 2);
        const auto expectedContent = negotiated.contentManifest().bytes();
        assert(first.inputs[1] == std::vector<std::byte>(expectedContent.begin(), expectedContent.end()));

        auto newerVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 1, 1));
        auto newerClientOffer = std::get<CapabilityOffer>(CapabilityOffer::create(newerVersions, {}, {}));
        auto newerServerOffer = std::get<CapabilityOffer>(CapabilityOffer::create(newerVersions, {}, {}));
        const auto newer = std::get<ServerHello>(
            negotiateClientHello(ClientHello::fromOffer(std::move(newerClientOffer)), newerServerOffer));
        RecordingCrypto changed;
        const auto changedContext = makeResumeTokenContext(newer, changed);
        assert(changedContext && changedContext->protocol != firstContext->protocol
            && changedContext->content == firstContext->content);

        RecordingCrypto failed;
        failed.failOnCall = 2;
        assert(!makeResumeTokenContext(negotiated, failed));
    }
    {
        auto result = parseServerConfig(validConfig);
        assert(std::holds_alternative<ServerConfig>(result));
        const auto& config = std::get<ServerConfig>(result);
        assert(config.endpoint.address() == "127.0.0.1" && config.endpoint.port() == 25565);
        assert(config.tickIntervalMilliseconds == 16 && config.disconnectGraceMilliseconds == 30000
            && config.combatDifficulty == 25);
        assert(config.collisionContentFile == std::filesystem::path("collision.txt"));
        assert(config.actorContentFile == std::filesystem::path("actors.txt"));
        assert(config.interactiveObjectContentFile == std::filesystem::path("objects.txt"));
        assert(config.inventoryContentFile == std::filesystem::path("inventory.txt"));
        assert(config.combatContentFile == std::filesystem::path("combat.txt"));
        assert(config.worldContentFile == std::filesystem::path("world.txt"));
        assert(config.scriptPackageContentFile == std::filesystem::path("scripts.txt"));
        const std::vector<Position3> expectedSpawns{ Position3(-10, 20, 30), Position3(40, 50, 60) };
        assert(config.spawnPositions == expectedSpawns);
        assert(config.contentManifest.movementProfile().speed(LocomotionMode::Sneak) == 1024
            && config.contentManifest.movementProfile().speed(LocomotionMode::Jump) == 4096);
    }
    for (const auto invalid : { std::string{}, std::string("unknown = x\n"), std::string(validConfig) + "port = 2\n",
             std::string("bind_address = host\nport = 1\ntick_interval_ms = 1\n"
                         "disconnect_grace_ms = 0\njoin_password_file = p\n"),
             std::string("bind_address = 127.0.0.1 # no inline comment\nport = 1\n"
                         "tick_interval_ms = 1\ndisconnect_grace_ms = 0\njoin_password_file = p\n") })
        assert(std::holds_alternative<ConfigError>(parseServerConfig(invalid)));
    assert(std::holds_alternative<ConfigError>(parseServerConfig(std::string(MaximumConfigBytes + 1, 'x'))));
    assert(std::holds_alternative<ConfigError>(parseServerConfig(std::string(MaximumConfigLineBytes + 1, 'x'))));
    assert(std::holds_alternative<ConfigError>(parseServerConfig(std::string("\xc0\x80", 2))));
    auto duplicateContentIds = std::string(validConfig);
    duplicateContentIds.replace(duplicateContentIds.find("cell_spaces = interior:7;exterior:8"),
        std::string("cell_spaces = interior:7;exterior:8").size(), "cell_spaces = interior:7;exterior:7");
    assert(std::holds_alternative<ConfigError>(parseServerConfig(duplicateContentIds)));
    auto invalidMovementProfile = std::string(validConfig);
    invalidMovementProfile.replace(invalidMovementProfile.find("sneak:1024;walk:4097;run:8192;jump:4096"),
        std::string("sneak:1024;walk:4097;run:8192;jump:4096").size(), "sneak:4097;walk:1024;run:8192;jump:4096");
    assert(std::holds_alternative<ConfigError>(parseServerConfig(invalidMovementProfile)));
    auto invalidSpawnPositions = std::string(validConfig);
    invalidSpawnPositions.replace(
        invalidSpawnPositions.find("-10:20:30;40:50:60"), std::string("-10:20:30;40:50:60").size(), "1:2");
    assert(std::holds_alternative<ConfigError>(parseServerConfig(invalidSpawnPositions)));
    auto invalidDifficulty = std::string(validConfig);
    invalidDifficulty.replace(invalidDifficulty.find("combat_difficulty = 25"),
        std::string("combat_difficulty = 25").size(), "combat_difficulty = 101");
    assert(std::holds_alternative<ConfigError>(parseServerConfig(invalidDifficulty)));

    const auto worldPath = std::filesystem::temp_directory_path() / "tes3mp-server-world-content-test";
    const auto writeWorld = [&](std::string_view content) {
        std::ofstream stream(worldPath, std::ios::binary | std::ios::trunc);
        stream << content;
        assert(static_cast<bool>(stream));
    };
    constexpr std::string_view worldHeader
        = "TES3MP_WORLD_V4\n"
          "manifest 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\n";
    writeWorld(std::string(worldHeader)
        + "time 16 6 427 32400000 30000\nglobal 1 short 2\nglobal 2 long -3\nglobal 3 float 4.5\n"
          "quest 10 0 0 10 20\njournal 100 10 10\njournal 101 10 20\n"
          "faction 30 0 1 2\ndialogue_choice 40 unrestricted\ndialogue_choice 41 30 1 10\n"
          "weather_seed 1234\nweather 50\nweather 51\nweather_region 60 50 100 10 50 51\n");
    auto loadedWorldContent = loadWorldContent(worldPath, parsedConfig().contentManifest);
    auto* worldContent = std::get_if<WorldContent>(&loadedWorldContent);
    assert(worldContent && worldContent->globals.entries().size() == 3 && worldContent->world.time().day == 16
        && worldContent->world.time().month == 6 && worldContent->world.time().year == 427
        && worldContent->world.time().hour() == 9.0 && worldContent->world.time().timeScale() == 30.0
        && std::get<std::int32_t>(worldContent->world.globals()[1].value) == -3
        && worldContent->questJournal.quests().size() == 1 && worldContent->questJournal.journal().size() == 2
        && worldContent->factionDialogue.factions().size() == 1
        && worldContent->factionDialogue.dialogueChoices().size() == 2 && worldContent->weather
        && worldContent->weather->weather().size() == 2
        && worldContent->weather->regions().size() == 1 && worldContent->world.questJournalCatalog()
        && worldContent->world.factionDialogueCatalog()
        && *worldContent->world.questJournalCatalog() == worldContent->questJournal
        && *worldContent->world.factionDialogueCatalog() == worldContent->factionDialogue
        && worldContent->world.weatherCatalog() && *worldContent->world.weatherCatalog() == worldContent->weather);
    constexpr std::string_view weather = "weather_seed 1234\nweather 50\nweather_region 60 50 100 10 50\n";
    writeWorld(std::string(worldHeader) + "time 16 6 427 32400000 30000\nglobal 1 short 2\nglobal 1 long 3\n"
        + std::string(weather));
    assert(std::get<WorldContentError>(loadWorldContent(worldPath, parsedConfig().contentManifest))
        == WorldContentError::InvalidCatalog);
    writeWorld(std::string(worldHeader) + "time 16 6 427 32400000 30000\nfaction 30 0 0\ndialogue_choice 40 30 0 0\n"
        + std::string(weather));
    assert(std::get<WorldContentError>(loadWorldContent(worldPath, parsedConfig().contentManifest))
        == WorldContentError::InvalidCatalog);
    writeWorld(std::string(worldHeader) + "time 16 6 427 32400000 30000\nfaction 30 0 1\ndialogue_choice 40 31 0 0\n"
        + std::string(weather));
    assert(std::get<WorldContentError>(loadWorldContent(worldPath, parsedConfig().contentManifest))
        == WorldContentError::InvalidCatalog);
    writeWorld(std::string(worldHeader) + "time 16 6 427 32400000 30000\nglobal 1 float inf\n" + std::string(weather));
    assert(std::get<WorldContentError>(loadWorldContent(worldPath, parsedConfig().contentManifest))
        == WorldContentError::Malformed);
    writeWorld(std::string(worldHeader) + "time 16 6 427 32400000 30000\nquest 10 0 0 10\n"
        "journal 100 11 10\n" + std::string(weather));
    assert(std::get<WorldContentError>(loadWorldContent(worldPath, parsedConfig().contentManifest))
        == WorldContentError::InvalidCatalog);
    writeWorld(std::string(worldHeader)
        + "time 16 6 427 32400000 30000\nweather_seed 1234\nweather 50\n"
          "weather_region 60 51 100 10 50\n");
    assert(std::get<WorldContentError>(loadWorldContent(worldPath, parsedConfig().contentManifest))
        == WorldContentError::InvalidCatalog);
    writeWorld(std::string(worldHeader)
        + "time 16 6 427 32400000 30000\nweather_seed 1234\nweather 50\n"
          "weather_region 60 50 100 10 51\n");
    assert(std::get<WorldContentError>(loadWorldContent(worldPath, parsedConfig().contentManifest))
        == WorldContentError::InvalidCatalog);
    writeWorld(std::string(worldHeader)
        + "time 16 6 427 32400000 30000\nweather_seed 1234\nweather 50\nweather 50\n"
          "weather_region 60 50 100 10 50\n");
    assert(std::get<WorldContentError>(loadWorldContent(worldPath, parsedConfig().contentManifest))
        == WorldContentError::InvalidCatalog);
    writeWorld(
        "TES3MP_WORLD_V4\nmanifest 0202030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\n"
        "time 16 6 427 32400000 30000\nweather_seed 1\nweather 1\nweather_region 1 1 1 1 1\n");
    assert(std::get<WorldContentError>(loadWorldContent(worldPath, parsedConfig().contentManifest))
        == WorldContentError::ManifestMismatch);
    std::filesystem::remove(worldPath);

    const auto collisionPath = std::filesystem::temp_directory_path() / "tes3mp-server-collision-content-test";
    const auto writeCollision = [&](std::string_view content) {
        std::ofstream stream(collisionPath, std::ios::binary | std::ios::trunc);
        stream << content;
        assert(static_cast<bool>(stream));
    };
    constexpr std::string_view collisionHeader
        = "TES3MP_COLLISION_V1\n"
          "manifest 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\n";
    writeCollision(
        std::string(collisionHeader) + "cell interior 7\ncell exterior 8 0 0\nsolid interior 7 15 0 0 20 40 60\n");
    auto collisionResult = ContentCollisionProvider::load(collisionPath, parsedConfig().contentManifest);
    assert(std::holds_alternative<std::unique_ptr<ContentCollisionProvider>>(collisionResult));
    auto collision = std::move(std::get<std::unique_ptr<ContentCollisionProvider>>(collisionResult));
    const auto zero = Turn32::fromValue(0);
    const auto interior = CellId::interior(id<CellSpaceId>(7));
    const auto root = Transform(interior, Position3(10, 20, 30), Orientation3(zero, zero, zero));
    assert(collision->canOccupy(interior, root.position()) && !collision->canOccupy(interior, Position3(16, 20, 30)));
    const auto blocked = collision->resolve({ testContentManifestId(), id<EntityId>(1), ServerTick::initial(), root,
        Position3(25, 20, 30), LinearVelocity3(15, 0, 0), LocomotionMode::Walk });
    assert(blocked && blocked->position == root.position() && blocked->velocity == LinearVelocity3(0, 0, 0));
    const auto clear = collision->resolve({ testContentManifestId(), id<EntityId>(1), ServerTick::initial(), root,
        Position3(10, 25, 30), LinearVelocity3(0, 5, 0), LocomotionMode::Walk });
    assert(clear && clear->position == Position3(10, 25, 30) && clear->velocity == LinearVelocity3(0, 5, 0));
    assert(!collision->resolve({ testContentManifestId(), id<EntityId>(1), ServerTick::initial(), root,
        Position3(25, 20, 30), LinearVelocity3(14, 0, 0), LocomotionMode::Walk }));
    const auto boundaryRoot
        = Transform(interior, Position3(MaximumCollisionCoordinate, 20, 30), Orientation3(zero, zero, zero));
    const auto boundary
        = collision->resolve({ testContentManifestId(), id<EntityId>(1), ServerTick::initial(), boundaryRoot,
            Position3(MaximumCollisionCoordinate + 1, 20, 30), LinearVelocity3(1, 0, 0), LocomotionMode::Walk });
    assert(boundary && boundary->position == boundaryRoot.position() && boundary->velocity == LinearVelocity3(0, 0, 0));
    writeCollision(std::string(collisionHeader) + "cell interior 7\n");
    assert(
        std::get<ContentCollisionError>(ContentCollisionProvider::load(collisionPath, parsedConfig().contentManifest))
        == ContentCollisionError::IncompleteCells);
    writeCollision(
        "TES3MP_COLLISION_V1\n"
        "manifest 0202030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\n"
        "cell interior 7\ncell exterior 8 0 0\n");
    assert(
        std::get<ContentCollisionError>(ContentCollisionProvider::load(collisionPath, parsedConfig().contentManifest))
        == ContentCollisionError::ManifestMismatch);
    writeCollision(
        std::string(collisionHeader) + "cell interior 7\ncell exterior 8 0 0\nsolid interior 7 20 0 0 15 40 60\n");
    assert(
        std::get<ContentCollisionError>(ContentCollisionProvider::load(collisionPath, parsedConfig().contentManifest))
        == ContentCollisionError::Malformed);
    writeCollision(std::string(MaximumCollisionContentBytes + 1, 'x'));
    assert(
        std::get<ContentCollisionError>(ContentCollisionProvider::load(collisionPath, parsedConfig().contentManifest))
        == ContentCollisionError::TooLarge);
    std::filesystem::remove(collisionPath);
    assert(
        std::get<ContentCollisionError>(ContentCollisionProvider::load(collisionPath, parsedConfig().contentManifest))
        == ContentCollisionError::Unavailable);

    const auto actorPath = std::filesystem::temp_directory_path() / "tes3mp-server-actor-content-test";
    const auto writeActors = [&](std::string_view content) {
        std::ofstream stream(actorPath, std::ios::binary | std::ios::trunc);
        stream << content;
        assert(static_cast<bool>(stream));
    };
    constexpr std::string_view actorHeader
        = "TES3MP_ACTORS_V1\n"
          "manifest 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\n";
    writeActors(std::string(actorHeader) + "actor 1 100 200 interior 7 10 20 30 0 0 0 travel 10 25 30\n");
    auto actorContent = loadActorContent(actorPath, parsedConfig().contentManifest);
    assert(std::holds_alternative<ActorCatalog>(actorContent));
    const auto& actorCatalog = std::get<ActorCatalog>(actorContent);
    assert(actorCatalog.entries().size() == 1 && actorCatalog.entries()[0].entityId == id<EntityId>(100));
    auto actorWorld = createInitialCanonicalActorWorld(actorCatalog);
    assert(std::holds_alternative<CanonicalActorWorld>(actorWorld));
    auto actors = std::get<CanonicalActorWorld>(std::move(actorWorld));
    const auto players = fixtureState(false);
    auto actorBaseline
        = projectActorInterestBaseline(players, actors, id<SessionId>(1), id<ServerTick>(4), id<CanonicalRevision>(2));
    assert(actorBaseline && actorBaseline->baseline.members().size() == 1
        && actorBaseline->view.view().entries().size() == 1);
    writeActors(std::string(actorHeader) + "actor 1 100 200 interior 9 10 20 30 0 0 0 idle\n");
    assert(std::get<ActorContentError>(loadActorContent(actorPath, parsedConfig().contentManifest))
        == ActorContentError::Malformed);
    std::filesystem::remove(actorPath);

    const auto combatPath = std::filesystem::temp_directory_path() / "tes3mp-server-combat-content-test";
    const auto writeCombat = [&](std::string_view content) {
        std::ofstream stream(combatPath, std::ios::binary | std::ios::trunc);
        stream << content;
        assert(static_cast<bool>(stream));
    };
    constexpr std::string_view combatHeader
        = "TES3MP_COMBAT_V10\n"
          "manifest 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\n"
          "seed 42\n";
    constexpr std::string_view combatBody
        = "settings 0.2 5 1 0.1 1 1 0.1 0.1 1 1 1.5 1 1.25 0.5 0.02 0.04 0.1 5 -90 90 1 1 1 0 100 1 1 1 30 .01 .01 .25 "
          "0 0\n"
          "security_settings -1 0 3\n"
          "magic_settings .1 .1\n"
          "player_magic 40 10 0 0 0 0 0 0 0 0 0\n"
          "progression 1 0.75 0.5 0.8 0 1 0 2 0 3 0 4 0 5 0 6 0 7 0 8 0 9 0 10 0 11 0 12 1 13 1 14 1 15 1 16 1 17 1 18 "
          "1 19\n"
          "player 50 40 40 1 0 0 10 20 30 40 50 25 100 30 35 40 80 0.1 0.2 15 16 17 18 19 21 22 23 24 25 26 27 500 0\n"
          "actor 1 20 50 0 0 0 25 0 30 0 0 0 0 1\n"
          "actor_attack 1 50 40 40 1 25 50 1 4 1 4 1 4 1 30\n"
          "actor_magic 1 30 5 1 2 3 4 5 6 7 8 9\n"
          "weapon 4 1 1 10 1 10 1 10 5 1 1\n"
          "armor 5 2 30\n"
          "enchantment 4 strike 5 2 other fire 3 3 0 0 refresh self fatigue 1 1 0 0 refresh\n"
          "enchantment 5 use 4 1 self restore_health 2 2 0 0 refresh\n"
          "spell 20 5 5 10 1 1 self restore_magicka 3 3 0 0 refresh\n"
          "equipment_magic 5 0 0 10 0 0 0 0 0 5 0 0\n"
          "disease 1 9 common 1 other health 2 2 0 0 refresh\n"
          "trap 12 2 other fire 4 4 0 0 refresh other fatigue 3 3 0 0 refresh\n";
    const std::array combatItemDeclarations{
        ItemPrototypeDeclaration{ id<ItemPrototypeId>(4), ItemCategory::Weapon, 5, 1, 100, 40,
            slotToMask(EquipmentSlot::CarriedRight), false, std::nullopt },
        ItemPrototypeDeclaration{ id<ItemPrototypeId>(5), ItemCategory::Armor, 5, 1, 100, 40,
            slotToMask(EquipmentSlot::CarriedLeft), false, std::nullopt },
    };
    auto combatItems = *ItemPrototypeCatalog::create(parsedConfig().contentManifest, combatItemDeclarations);
    writeCombat(std::string(combatHeader) + std::string(combatBody));
    auto loadedCombat = loadCombatContent(combatPath, parsedConfig().contentManifest, actorCatalog, combatItems);
    assert(std::holds_alternative<CombatContent>(loadedCombat));
    const auto& combat = std::get<CombatContent>(loadedCombat);
    assert(combat.world.actors().size() == 1 && combat.world.players().empty()
        && combat.weapons.find(id<ItemPrototypeId>(4)) && combat.weapons.findArmor(id<ItemPrototypeId>(5))
        && combat.weapons.findArmor(id<ItemPrototypeId>(5))->skill == ArmorSkill::HeavyArmor
        && combat.weapons.findArmor(id<ItemPrototypeId>(5))->baseArmor == 30.f && combat.world.actors()[0].creature
        && combat.world.actors()[0].attackReachQuanta == 128 * 1024 && combat.world.actors()[0].maximumHealth == 20.f
        && combat.world.actors()[0].maximumFatigue == 50.f && combat.world.actors()[0].attacker.endurance == 30.f
        && combat.playerTemplate.maximumHealth == 40.f && combat.playerTemplate.maximumFatigue == 100.f
        && combat.playerTemplate.stats.endurance == 30.f && combat.playerTemplate.blockSkill == 35.f
        && combat.playerTemplate.maximumMagicka == 80.f && combat.playerTemplate.healthRecoveryPerSecond == 0.1f
        && combat.playerTemplate.magickaRecoveryPerSecond == 0.2f
        && combat.playerTemplate.armorSkills[static_cast<std::size_t>(ArmorSkill::HeavyArmor)] == 17.f
        && combat.playerTemplate.skillSettings.majorFactor == 0.5f
        && combat.playerTemplate.skillRules[static_cast<std::size_t>(CombatProgressionSkill::LongBlade)].useGain == 3.f
        && combat.magic.settings().elementalShieldMultiplier == 0.1f
        && combat.magic.findEnchantment(id<ItemPrototypeId>(4))->chargeCost == 5
        && combat.magic.findEnchantment(id<ItemPrototypeId>(5))->kind == DirectMagicEnchantmentKind::WhenUsed
        && combat.magic.findSpell(id<SpellRecordId>(20))->school == DirectMagicSchool::Restoration
        && combat.magic.findSpell(id<SpellRecordId>(20))->magickaCost == 5
        && combat.magic.findEnchantment(id<ItemPrototypeId>(4))->effects.size() == 2
        && combat.magic.findEquipment(id<ItemPrototypeId>(5))->defense.fireResistance == 10.f
        && combat.magic.findActor(id<ActorId>(1))->diseases[0].spellId == id<SpellRecordId>(9)
        && combat.magic.findTrap(id<TrapPrototypeId>(12))->effects.size() == 2
        && combat.world.actors()[0].magicDefense.frostShield == 9.f
        && combat.playerTemplate.magicDefense.willpower == 40.f && combat.settings.difficultyMultiplier == 5.f
        && combat.settings.baseArmorSkill == 30.f && combat.settings.combatArmorMinimumMultiplier == 0.25f
        && combat.settings.fatigueReturnMultiplier == 0.04f
        && combat.playerTemplate.weaponSkills[static_cast<std::size_t>(MeleeWeaponSkill::LongBlade)] == 20.f);
    writeCombat(std::string(combatHeader)
        + "settings nan 5 1 0.1 1 1 0.1 0.1 1 1 1.5 1 1.25 0.5 0.02 0.04 0.1 5 -90 90 1 1 1 0 100 1 1 1 30 .01 .01 .25 0 0\n"
          "progression 1 0.75 0.5 0.8 0 1 0 2 0 3 0 4 0 5 0 6 0 7 0 8 0 9 0 10 0 11\n"
          "player 50 40 40 1 0 0 10 20 30 40 50 25 100 30 35 40 80 0.1 0.2 15 16 17 18 500 0\n"
          "actor 1 20 50 0 0 0 25 0 0 0 0 0 1\n");
    const auto malformedCombat = std::get<CombatContentError>(
        loadCombatContent(combatPath, parsedConfig().contentManifest, actorCatalog, combatItems));
    assert(malformedCombat.code == CombatContentErrorCode::InvalidSettings && malformedCombat.line == 4
        && describeCombatContentError(malformedCombat) == "invalid settings at line 4");
    writeCombat(std::string(combatHeader)
        + "settings 0.2 5 1 0.1 1 1 0.1 0.1 1 1 1.5 1 1.25 0.5 0.02 0.04 0.1 5 -181 90 1 1 1 0 100 1 1 1 30 .01 .01 .25 0 0\n"
          "progression 1 0.75 0.5 0.8 0 1 0 2 0 3 0 4 0 5 0 6 0 7 0 8 0 9 0 10 0 11\n"
          "player 50 40 40 1 0 0 10 20 30 40 50 25 100 30 35 40 80 0.1 0.2 15 16 17 18 500 0\n"
          "actor 1 20 50 0 0 0 25 0 0 0 0 0 1\n");
    assert(std::get<CombatContentError>(
               loadCombatContent(combatPath, parsedConfig().contentManifest, actorCatalog, combatItems))
               .code
        == CombatContentErrorCode::InvalidSettings);
    writeCombat(std::string(combatHeader)
        + "settings 0.2 5 1 0.1 1 1 0.1 0.1 1 1 1.5 1 1.25 0.5 0.02 0.04 0.1 5 -90 90 1 1 1 0 100 1 1 1 30 .01 .01 .25 0 0\n"
          "security_settings -1 0 3\n"
          "magic_settings .1 .1\n"
          "player_magic 40 10 0 0 0 0 0 0 0 0 0\n"
          "progression 1 0.75 0.5 0.8 0 1 0 2 0 3 0 4 0 5 0 6 0 7 0 8 0 9 0 10 0 11 0 12 1 13 1 14 1 15 1 16 1 17 1 18 1 19\n"
          "player 50 40 40 1 0 0 10 20 30 40 50 25 100 30 35 40 80 0.1 0.2 15 16 17 18 19 21 22 23 24 25 26 27 500 0\n");
    assert(std::get<CombatContentError>(
               loadCombatContent(combatPath, parsedConfig().contentManifest, actorCatalog, combatItems))
               .code
        == CombatContentErrorCode::InvalidActorSet);
    writeCombat(
        "TES3MP_COMBAT_V10\n"
        "manifest 0202030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\n"
        "seed 42\n"
        + std::string(combatBody));
    assert(std::get<CombatContentError>(
               loadCombatContent(combatPath, parsedConfig().contentManifest, actorCatalog, combatItems))
               .code
        == CombatContentErrorCode::ManifestMismatch);
    std::filesystem::remove(combatPath);

    const auto objectPath = std::filesystem::temp_directory_path() / "tes3mp-server-object-content-test";
    const auto writeObjects = [&](std::string_view content) {
        std::ofstream stream(objectPath, std::ios::binary | std::ios::trunc);
        stream << content;
        assert(static_cast<bool>(stream));
    };
    constexpr std::string_view objectHeader
        = "TES3MP_INTERACTIVE_OBJECTS_V2\n"
          "manifest 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\n";
    writeObjects(std::string(objectHeader)
        + "object 1 standard interior 7 100 20 30 0 0 0 0 none none 0\n"
          "object 2 teleport interior 7 20 20 30 0 0 0 0 none none 0 exterior 8 0 0 500 20 30 0 0 0\n");
    auto objectContent = loadInteractiveObjectContent(objectPath, parsedConfig().contentManifest);
    assert(std::holds_alternative<InteractiveObjectCatalog>(objectContent));
    const auto& loadedObjects = std::get<InteractiveObjectCatalog>(objectContent);
    assert(loadedObjects.entries().size() == 2 && loadedObjects.entries()[0].objectId == id<InteractiveObjectId>(1)
        && loadedObjects.entries()[1].destination
        && loadedObjects.entries()[1].destination->cell == CellId::exterior(id<CellSpaceId>(8), 0, 0));
    auto loadedWorld = createInitialCanonicalInteractiveObjectWorld(loadedObjects);
    assert(std::holds_alternative<CanonicalInteractiveObjectWorld>(loadedWorld));
    writeObjects(std::string(objectHeader) + "object 1 standard interior 7 0 0 0 0 0 0 0 99 none\n");
    assert(std::get<InteractiveObjectContentError>(
               loadInteractiveObjectContent(objectPath, parsedConfig().contentManifest))
        == InteractiveObjectContentError::Malformed);
    std::filesystem::remove(objectPath);

    const auto inventoryPath = std::filesystem::temp_directory_path() / "tes3mp-server-inventory-content-test";
    const auto writeInventory = [&](std::string_view content) {
        std::ofstream stream(inventoryPath, std::ios::binary | std::ios::trunc);
        stream << content;
        assert(static_cast<bool>(stream));
    };
    constexpr std::string_view inventoryHeader
        = "TES3MP_INVENTORY_V2\n"
          "manifest 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\n";
    writeInventory(std::string(inventoryHeader)
        + "prototype 1 8 1 5 0 0 0 1 1 0\n"
          "container 1 interior 7 20 20 30 100\n"
          "container_item 1 10 1 1 0 0 none\n"
          "ground_item 11 1 1 0 0 none interior 7 25 20 30\n");
    auto inventoryContent = loadInventoryContent(inventoryPath, parsedConfig().contentManifest);
    assert(std::holds_alternative<InventoryContent>(inventoryContent));
    auto loadedInventory = std::get<InventoryContent>(std::move(inventoryContent));
    assert(loadedInventory.catalog.declarations().size() == 1 && loadedInventory.world.containers().size() == 1
        && loadedInventory.world.worldItems().size() == 1);
    assert(loadedInventory.world.ensurePlayer(id<PlayerId>(1)) && loadedInventory.world.ensurePlayer(id<PlayerId>(2)));
    auto inventoryProjection = projectInventoryInterestBaseline(
        fixtureState(false), loadedInventory.world, id<SessionId>(1), id<ServerTick>(4), id<CanonicalRevision>(2));
    assert(inventoryProjection && inventoryProjection->playerInventory.size() == 1
        && inventoryProjection->playerInventory[0].player == id<PlayerId>(1)
        && inventoryProjection->containers.size() == 1 && inventoryProjection->groundItems.size() == 1
        && inventoryProjection->equipment && inventoryProjection->equipment->members.size() == 2);
    writeInventory(std::string(inventoryHeader) + "prototype 0 8 1 5 0 0 0 1 none\n");
    assert(std::get<InventoryContentError>(loadInventoryContent(inventoryPath, parsedConfig().contentManifest))
        == InventoryContentError::Malformed);
    std::filesystem::remove(inventoryPath);

    const auto temporary = std::filesystem::temp_directory_path() / "tes3mp-server-password-test";
    {
        std::ofstream stream(temporary, std::ios::binary);
        stream << "secret\r\n";
    }
    auto password = loadJoinPassword(temporary);
    assert(std::holds_alternative<TES3MP::AuthenticationMaterial>(password));
    assert(std::get<TES3MP::AuthenticationMaterial>(password).size() == 6);
    {
        std::ofstream stream(temporary, std::ios::binary);
    }
    auto emptyPassword = loadJoinPassword(temporary);
    assert(std::holds_alternative<TES3MP::AuthenticationMaterial>(emptyPassword));
    assert(std::get<TES3MP::AuthenticationMaterial>(emptyPassword).empty());
    std::filesystem::remove(temporary);
    assert(std::holds_alternative<ConfigError>(loadJoinPassword(temporary)));

    const auto identityPath = std::filesystem::temp_directory_path() / "tes3mp-server-player-identities-test";
    std::filesystem::remove(identityPath);
    auto identityFileResult = PlayerIdentityFile::open(identityPath);
    assert(std::holds_alternative<std::unique_ptr<PlayerIdentityFile>>(identityFileResult));
    auto identityFile = std::move(std::get<std::unique_ptr<PlayerIdentityFile>>(identityFileResult));
    CredentialDigest identityDigest;
    identityDigest.bytes.fill(std::byte{ 0x4a });
    const auto zeroTurn = Turn32::fromValue(0);
    const CanonicalPlayerEntityState savedIdentityPlayer(id<PlayerId>(3), id<EntityId>(5), id<AppearanceId>(7),
        Transform(
            CellId::interior(id<CellSpaceId>(7)), Position3(100, 200, 300), Orientation3(zeroTurn, zeroTurn, zeroTurn)),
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
    assert(savedCharacter);
    const std::array identityRecords{ PersistedPlayerIdentity{
        { id<PlayerId>(3), id<EntityId>(5), id<AppearanceId>(7), testContentManifestId() }, identityDigest,
        savedIdentityPlayer, *savedCharacter, "Nerevar" } };
    assert(identityFile->replace(identityRecords));
    auto identityTemporaryPath = identityPath;
    identityTemporaryPath += ".tmp";
    assert(!std::filesystem::exists(identityTemporaryPath));
    auto reopenedResult = PlayerIdentityFile::open(identityPath);
    assert(std::holds_alternative<std::unique_ptr<PlayerIdentityFile>>(reopenedResult));
    auto reopened = std::move(std::get<std::unique_ptr<PlayerIdentityFile>>(reopenedResult));
    assert(reopened->records().size() == 1 && reopened->records()[0] == identityRecords[0]);
    auto unsafeIdentity = identityRecords[0];
    unsafeIdentity.characterProfile = CharacterProfile::fresh();
    assert(!identityFile->replace(std::span<const PersistedPlayerIdentity>(&unsafeIdentity, 1)));
    auto unchangedResult = PlayerIdentityFile::open(identityPath);
    assert(std::holds_alternative<std::unique_ptr<PlayerIdentityFile>>(unchangedResult));
    assert(std::get<std::unique_ptr<PlayerIdentityFile>>(unchangedResult)->records()[0] == identityRecords[0]);
    {
        std::ofstream stream(identityPath, std::ios::binary | std::ios::trunc);
        stream << "TES3MP_PLAYER_IDENTITIES_V1\n3 5 7 "
               << "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20 "
               << std::string(CredentialDigestBytes * 2, 'a') << '\n';
    }
    assert(std::get<PlayerIdentityFileError>(PlayerIdentityFile::open(identityPath))
        == PlayerIdentityFileError::UnsupportedVersion);
    {
        std::ofstream stream(identityPath, std::ios::binary | std::ios::trunc);
        stream << "TES3MP_PLAYER_IDENTITIES_V3\n3 5 7 "
               << "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20 "
               << std::string(CredentialDigestBytes * 2, 'a') << " 0 9 1 1 - 0 0 0 0 0 0\n";
    }
    assert(std::holds_alternative<PlayerIdentityFileError>(PlayerIdentityFile::open(identityPath)));
    {
        std::ofstream stream(identityPath, std::ios::binary | std::ios::trunc);
        stream << "TES3MP_PLAYER_IDENTITIES_V4\n";
    }
    assert(std::holds_alternative<PlayerIdentityFileError>(PlayerIdentityFile::open(identityPath)));
    {
        std::ofstream stream(identityPath, std::ios::binary | std::ios::trunc);
        stream << "TES3MP_PLAYER_IDENTITIES_V5\n";
    }
    assert(std::holds_alternative<std::unique_ptr<PlayerIdentityFile>>(PlayerIdentityFile::open(identityPath)));
    {
        std::ofstream stream(identityPath, std::ios::binary | std::ios::trunc);
        stream << "TES3MP_PLAYER_IDENTITIES_V6\n";
    }
    assert(std::get<PlayerIdentityFileError>(PlayerIdentityFile::open(identityPath))
        == PlayerIdentityFileError::UnsupportedVersion);
    std::filesystem::remove(identityPath);

    auto config = parsedConfig();
    FakeRuntime runtime;
    ServerApplication application(runtime, config);
    assert(application.start() && application.pump() && application.stop());
    assert(runtime.calls == "LPSX");
    assert(application.stop() && runtime.calls == "LPSX");

    FakeRuntime rejected;
    rejected.rejectListen = true;
    ServerApplication rejectedApplication(rejected, config);
    assert(!rejectedApplication.start());
    assert(rejected.calls == "LX");

    FakeRuntime failed;
    ServerApplication failedApplication(failed, config);
    assert(failedApplication.start());
    failed.pollResult = TES3MP::TransportResult::RuntimeFailed;
    assert(!failedApplication.pump());
    assert(failed.calls == "LPSX");

    {
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        FakeAuthentication authentication;
        RecordingCrypto crypto;
        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 1);
        auto timeouts = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
        ConnectionSessionCoordinator sessions(clock, observability, timeouts, poseOffer(), authentication, *queues, 1);
        ScriptJoinFixture fixture;
        OverflowingJoinScript callback;
        const auto package = ServerScriptPackage::create(1, 1, 1);
        assert(package
            && fixture.scripts.registerCallback(*package, 1, ServerScriptEventKind::SessionJoined, callback)
                == ServerScriptRegistrationResult::Accepted);
        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
        auto lifecycle
            = ServerLifecycleCoordinator::create(config.disconnectGraceMilliseconds * 1'000'000, fixture.reducer);
        assert(lifecycle);
        FakeRuntime scriptRuntime;
        const auto connection = TransportConnectionId::initial();
        scriptRuntime.events.push_back(
            { TransportEventKind::ConnectionAccepted, TransportFailure::None, std::nullopt, std::nullopt, connection,
                std::nullopt, TransportSecurity::EncryptedUnauthenticated, scope(std::byte{ 9 }) });
        scriptRuntime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ClientHello,
                encodeClientHello(ClientHello::fromOffer(poseOffer())))) });
        ServerApplicationWiring wiring{ sessions, fixture.joins, crypto, *queues, clock, intake, fixture.reducer,
            *lifecycle };
        wiring.scripts = &fixture.scripts;
        ServerApplication scriptApplication(scriptRuntime, config, wiring);
        assert(scriptApplication.start() && scriptApplication.pump(ServerTick::initial()));
        auto material = AuthenticationMaterial::create({});
        scriptRuntime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(
                encodeProtocolFrame(MessageClass::SessionControl, MessageKind::AuthenticationRequest,
                    encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material))))) });
        assert(!scriptApplication.pump(ServerTick::initial())
            && scriptApplication.failure() == "server script delivery failed" && !fixture.scripts.healthy());
    }

    {
        JoinFixture joinFixture;
        auto& joins = joinFixture.joins;
        FakeAuthentication authentication;
        FakeJoinQueue responses;
        AuthenticatedJoinComposition composition(joins, authentication, responses);
        assert(composition
                   .join(id<PrincipalId>(1), SessionGeneration::initial(), ServerTick::initial(), ResumeTokenContext{})
                   .result
            == JoinCompositionResult::Committed);
        assert(composition
                   .join(id<PrincipalId>(2), SessionGeneration::initial(), ServerTick::initial(), ResumeTokenContext{})
                   .result
            == JoinCompositionResult::Committed);
        assert(authentication.issues == 2 && responses.attempts == 2 && responses.valid
            && responses.revisions.size() == 2 && responses.revisions[0] < responses.revisions[1]);
        assert(joins.liveBindings() == 2 && joins.state().players().size() == 2);
    }
    {
        const auto identityPath = std::filesystem::temp_directory_path() / "tes3mp-server-profile-registration-test";
        std::filesystem::remove(identityPath);
        auto identityFileResult = PlayerIdentityFile::open(identityPath);
        assert(std::holds_alternative<std::unique_ptr<PlayerIdentityFile>>(identityFileResult));
        auto identityFile = std::move(std::get<std::unique_ptr<PlayerIdentityFile>>(identityFileResult));
        RecordingCrypto crypto;
        auto registryResult = PlayerIdentityRegistry::create(crypto, *identityFile, {});
        assert(std::holds_alternative<std::unique_ptr<PlayerIdentityRegistry>>(registryResult));
        auto registry = std::move(std::get<std::unique_ptr<PlayerIdentityRegistry>>(registryResult));
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        CanonicalCommandReducer reducer(
            std::get<CanonicalServerState>(createCanonicalServerState({}, {})), observability, testContentManifest());
        const auto zero = Turn32::fromValue(0);
        const Transform spawn(
            CellId::interior(id<CellSpaceId>(7)), Position3(10, 20, 30), Orientation3(zero, zero, zero));
        auto joins
            = *AuthenticatedJoinCoordinator::create(spawn, testContentManifest(), id<SessionId>(1), *registry, reducer);
        FakeAuthentication authentication;
        FakeJoinQueue responses;
        AuthenticatedJoinComposition composition(joins, authentication, responses);
        std::array<std::byte, PlayerCredentialBytes> credentialBytes{};
        credentialBytes[0] = std::byte{ 42 };
        auto credential = PlayerCredential::create(credentialBytes);
        auto joined = composition.join(id<PrincipalId>(9), SessionGeneration::initial(), ServerTick::initial(),
            ResumeTokenContext{}, std::nullopt, std::move(credential), "Jiub");
        assert(joined.result == JoinCompositionResult::Committed && joined.committed && responses.valid
            && !responses.authenticationIncludedPlayerCredential && registry->hasUsername("Jiub"));
        std::filesystem::remove(identityPath);
    }
    {
        JoinFixture joinFixture;
        auto& joins = joinFixture.joins;
        FakeAuthentication authentication;
        FakeJoinQueue responses;
        AuthenticatedJoinComposition composition(joins, authentication, responses);
        authentication.reject = true;
        assert(composition
                   .join(id<PrincipalId>(3), SessionGeneration::initial(), ServerTick::initial(), ResumeTokenContext{})
                   .result
            == JoinCompositionResult::TokenRejected);
        assert(joins.liveBindings() == 0 && joins.state().players().empty());
        authentication.reject = false;
        responses.reject = true;
        assert(composition
                   .join(id<PrincipalId>(3), SessionGeneration::initial(), ServerTick::initial(), ResumeTokenContext{})
                   .result
            == JoinCompositionResult::QueueRejected);
        assert(joins.liveBindings() == 0 && joins.state().players().empty());
        responses.reject = false;
        assert(composition
                   .join(id<PrincipalId>(3), SessionGeneration::initial(), ServerTick::initial(), ResumeTokenContext{})
                   .result
            == JoinCompositionResult::Committed);
        assert(joins.liveBindings() == 1);
    }
    {
        auto queues = OutboundQueueSet::create(*OutboundQueuePolicy::create(1, 64 * 1024, 4, 2, 4, 1, 1, 1, 3, 100), 1);
        const auto connection = TransportConnectionId::initial();
        assert(queues && queues->attach(connection) == TransportResult::Accepted);
        TransportJoinResponseQueue responses(*queues, connection);
        JoinFixture joinFixture;
        auto& joins = joinFixture.joins;
        FakeAuthentication authentication;
        AuthenticatedJoinComposition composition(joins, authentication, responses);
        auto joined = composition.join(
            id<PrincipalId>(4), SessionGeneration::initial(), ServerTick::initial(), ResumeTokenContext{});
        assert(joined.result == JoinCompositionResult::Committed && joined.committed
            && joined.committed->session == id<SessionId>(1));
        assert(joins.liveBindings() == 1);

        JoinFixture rejectedJoinFixture;
        auto& rejectedJoins = rejectedJoinFixture.joins;
        TransportJoinResponseQueue missing(*queues, *connection.next());
        AuthenticatedJoinComposition rejectedComposition(rejectedJoins, authentication, missing);
        assert(rejectedComposition
                   .join(id<PrincipalId>(5), SessionGeneration::initial(), ServerTick::initial(), ResumeTokenContext{})
                   .result
            == JoinCompositionResult::QueueRejected);
        assert(rejectedJoins.liveBindings() == 0 && rejectedJoins.state().players().empty());
    }
    {
        const auto combatConfig = parsedConfig();
        const std::array<ItemPrototypeDeclaration, 0> noItems{};
        auto itemCatalog = *ItemPrototypeCatalog::create(combatConfig.contentManifest, noItems);
        auto inventory = *CanonicalInventoryWorld::create(combatConfig.contentManifest, itemCatalog, {}, {});
        const auto randomKey = *RandomStreamKey::fromValues(5, 0);
        auto combat = std::get<CanonicalCombatWorld>(
            createCanonicalCombatWorld({}, {}, Xoshiro256StarStar::fromWorldSeed(42, randomKey).snapshot()));
        CanonicalPlayerCombatTemplate playerTemplate;
        playerTemplate.stats.strength = 45.f;
        playerTemplate.stats.fatigue = 80.f;
        playerTemplate.maximumEncumbranceWeightUnits = 200;
        playerTemplate.victim.health = 45.f;
        playerTemplate.victim.fatigue = 80.f;
        playerTemplate.maximumHealth = 45.f;
        playerTemplate.maximumFatigue = 80.f;

        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        FakeAuthentication authentication;
        RecordingCrypto crypto;
        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 1);
        auto timeouts = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
        ConnectionSessionCoordinator sessions(clock, observability, timeouts, emptyOffer(), authentication, *queues, 1,
            nullptr, nullptr, &inventory, &combat, &playerTemplate, &itemCatalog);
        JoinFixture fixture;
        const auto connection = TransportConnectionId::initial();
        assert(sessions.accept(connection, scope(std::byte{ 6 })) == ConnectionSessionResult::Accepted);
        const auto hello = std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
            MessageKind::ClientHello, encodeClientHello(ClientHello::fromOffer(emptyOffer()))));
        assert(sessions.dispatch(connection, { TransportChannel::ReliableOrdered, hello }, fixture.joins, crypto,
                   ServerTick::initial())
            == ConnectionSessionResult::Accepted);
        auto material = AuthenticationMaterial::create({});
        const auto authenticationRequest = std::get<std::vector<std::byte>>(
            encodeProtocolFrame(MessageClass::SessionControl, MessageKind::AuthenticationRequest,
                encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material)))));
        assert(sessions.dispatch(connection, { TransportChannel::ReliableOrdered, authenticationRequest },
                   fixture.joins, crypto, ServerTick::initial())
            == ConnectionSessionResult::Joined);
        const auto* joinedInventory = inventory.findPlayer(id<PlayerId>(1));
        const auto* joinedCombat = combat.findPlayer(id<PlayerId>(1));
        assert(joinedInventory && joinedCombat && joinedCombat->stats.strength == 45.f
            && joinedCombat->stats.fatigue == 80.f && joinedCombat->stats.normalizedEncumbrance == 0.f);

        auto rejectedInventory = *CanonicalInventoryWorld::create(combatConfig.contentManifest, itemCatalog, {}, {});
        auto rejectedCombat = std::get<CanonicalCombatWorld>(
            createCanonicalCombatWorld({}, {}, Xoshiro256StarStar::fromWorldSeed(43, randomKey).snapshot()));
        auto narrowQueues
            = OutboundQueueSet::create(*OutboundQueuePolicy::create(1, 64 * 1024, 4, 2, 4, 1, 1, 1, 3, 100), 1);
        ConnectionSessionCoordinator rejectedSessions(clock, observability, timeouts, emptyOffer(), authentication,
            *narrowQueues, 1, nullptr, nullptr, &rejectedInventory, &rejectedCombat, &playerTemplate, &itemCatalog);
        JoinFixture rejectedFixture;
        assert(rejectedSessions.accept(connection, scope(std::byte{ 7 })) == ConnectionSessionResult::Accepted);
        assert(rejectedSessions.dispatch(connection, { TransportChannel::ReliableOrdered, hello },
                   rejectedFixture.joins, crypto, ServerTick::initial())
            == ConnectionSessionResult::Accepted);
        FakeRuntime drain;
        assert(narrowQueues->pump(drain, connection, 0) == OutboundPumpResult::Progress);
        auto rejectedMaterial = AuthenticationMaterial::create({});
        const auto rejectedRequest = std::get<std::vector<std::byte>>(
            encodeProtocolFrame(MessageClass::SessionControl, MessageKind::AuthenticationRequest,
                encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*rejectedMaterial)))));
        assert(rejectedSessions.dispatch(connection, { TransportChannel::ReliableOrdered, rejectedRequest },
                   rejectedFixture.joins, crypto, ServerTick::initial())
            == ConnectionSessionResult::ProtocolRejected);
        assert(rejectedFixture.joins.state().players().empty() && rejectedInventory.players().empty()
            && rejectedCombat.players().empty());
    }
    {
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        FakeAuthentication authentication;
        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 2);
        auto timeouts = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
        ConnectionSessionCoordinator sessions(clock, observability, timeouts, emptyOffer(), authentication, *queues, 1);
        const auto first = TransportConnectionId::initial();
        const auto second = *first.next();
        assert(sessions.accept(first, scope(std::byte{ 1 })) == ConnectionSessionResult::Accepted);
        assert(sessions.size() == 1 && queues->connections() == 1);
        assert(sessions.session(first)->state() == ServerSessionState::AwaitingClientHello);
        assert(*sessions.admissionScope(first) == scope(std::byte{ 1 }));
        assert(sessions.accept(first, scope(std::byte{ 2 })) == ConnectionSessionResult::Duplicate);
        assert(sessions.accept(second, scope(std::byte{ 2 })) == ConnectionSessionResult::AtCapacity);
        assert(sessions.close(first) == ConnectionSessionResult::Accepted);
        assert(sessions.size() == 0 && queues->connections() == 0);
        assert(sessions.close(first) == ConnectionSessionResult::UnknownConnection);
        assert(sessions.accept(second, scope(std::byte{ 2 })) == ConnectionSessionResult::Accepted);
    }
    {
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        FakeAuthentication authentication;
        RecordingCrypto crypto;
        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 1);
        auto timeouts = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
        ConnectionSessionCoordinator sessions(clock, observability, timeouts, emptyOffer(), authentication, *queues, 1);
        const auto connection = TransportConnectionId::initial();
        assert(sessions.accept(connection, scope(std::byte{ 3 })) == ConnectionSessionResult::Accepted);

        auto incompatibleVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(2, 0, 0));
        auto incompatibleOffer
            = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(incompatibleVersions), {}, {}));
        auto incompatibleHello = std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
            MessageKind::ClientHello, encodeClientHello(ClientHello::fromOffer(std::move(incompatibleOffer)))));
        JoinFixture fixture;
        assert(sessions.dispatch(connection, { TransportChannel::ReliableOrdered, incompatibleHello }, fixture.joins,
                   crypto, ServerTick::initial())
            == ConnectionSessionResult::SessionRejected);
        FakeRuntime drain;
        assert(queues->pump(drain, connection, 0) == OutboundPumpResult::Progress && drain.sent.size() == 1);
        const auto rejectionFrame = decodeProtocolFrame(drain.sent.front());
        assert(std::holds_alternative<DecodedFrame>(rejectionFrame));
        const auto& decodedRejectionFrame = std::get<DecodedFrame>(rejectionFrame);
        assert(decodedRejectionFrame.messageKind() == MessageKind::SessionRejected);
        const auto rejection = decodeSessionRejected(decodedRejectionFrame.payload());
        assert(std::holds_alternative<SessionRejected>(rejection)
            && std::get<SessionRejected>(rejection).reason() == SessionRejectionReason::ProtocolMajorMismatch);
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
        ConnectionSessionCoordinator sessions(clock, observability, timeouts, emptyOffer(), authentication, *queues, 1);
        const auto connection = TransportConnectionId::initial();
        JoinFixture fixture;
        assert(sessions.accept(connection, scope(std::byte{ 4 })) == ConnectionSessionResult::Accepted);
        const auto hello = std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
            MessageKind::ClientHello, encodeClientHello(ClientHello::fromOffer(emptyOffer()))));
        assert(sessions.dispatch(connection, { TransportChannel::ReliableOrdered, hello }, fixture.joins, crypto,
                   ServerTick::initial())
            == ConnectionSessionResult::Accepted);
        FakeRuntime drain;
        assert(queues->pump(drain, connection, 0) == OutboundPumpResult::Progress);
        drain.sent.clear();
        auto material = AuthenticationMaterial::create({});
        const auto request = std::get<std::vector<std::byte>>(
            encodeProtocolFrame(MessageClass::SessionControl, MessageKind::AuthenticationRequest,
                encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material)))));
        assert(sessions.dispatch(connection, { TransportChannel::ReliableOrdered, request }, fixture.joins, crypto,
                   ServerTick::initial())
            == ConnectionSessionResult::SessionRejected);
        assert(queues->pump(drain, connection, 1) == OutboundPumpResult::Progress && drain.sent.size() == 1);
        const auto rejectionFrame = decodeProtocolFrame(drain.sent.front());
        assert(std::holds_alternative<DecodedFrame>(rejectionFrame));
        const auto& decodedRejectionFrame = std::get<DecodedFrame>(rejectionFrame);
        assert(decodedRejectionFrame.messageKind() == MessageKind::AuthenticationRejected);
        const auto rejection = decodeAuthenticationRejected(decodedRejectionFrame.payload());
        assert(std::holds_alternative<AuthenticationRejectedMessage>(rejection)
            && std::get<AuthenticationRejectedMessage>(rejection).reason == AuthenticationPublicRejection::Denied);
    }
    {
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        FakeAuthentication authentication;
        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 1);
        auto timeouts = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
        ConnectionSessionCoordinator sessions(clock, observability, timeouts, emptyOffer(), authentication, *queues, 1);
        const auto connection = TransportConnectionId::initial();
        assert(sessions.accept(connection, scope(std::byte{ 5 })) == ConnectionSessionResult::Accepted);
        assert(sessions.checkTimeout(connection) == ConnectionSessionResult::Accepted);
        clock.nanoseconds = 1'000'000;
        assert(sessions.checkTimeout(connection) == ConnectionSessionResult::TimedOut);
        assert(sessions.session(connection)->state() == ServerSessionState::TimedOut);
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
        ConnectionSessionCoordinator sessions(
            clock, observability, timeouts, locomotionOffer(), authentication, *queues, 2);
        JoinFixture joinFixture;
        auto& joins = joinFixture.joins;
        const auto connection = TransportConnectionId::initial();
        assert(sessions.accept(connection, scope(std::byte{ 4 })) == ConnectionSessionResult::Accepted);

        const auto helloPayload = encodeClientHello(ClientHello::fromOffer(locomotionOffer()));
        const auto helloFrame = std::get<std::vector<std::byte>>(
            encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ClientHello, helloPayload));
        assert(sessions.dispatch(connection, TransportMessage{ TransportChannel::ReliableOrdered, helloFrame }, joins,
                   crypto, ServerTick::initial())
            == ConnectionSessionResult::Accepted);

        auto material = AuthenticationMaterial::create({});
        const auto authenticationPayload
            = encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material)));
        const auto authenticationFrame = std::get<std::vector<std::byte>>(encodeProtocolFrame(
            MessageClass::SessionControl, MessageKind::AuthenticationRequest, authenticationPayload));
        assert(sessions.dispatch(connection, TransportMessage{ TransportChannel::ReliableOrdered, authenticationFrame },
                   joins, crypto, ServerTick::initial())
            == ConnectionSessionResult::Joined);
        assert(joins.liveBindings() == 1 && sessions.session(connection)->sessionId() == id<SessionId>(1));

        FakeRuntime runtime;
        assert(queues->pump(runtime, connection, 0) == OutboundPumpResult::Progress);
        assert(runtime.sent.size() == 4);
        assert(std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[0])).messageKind() == MessageKind::ServerHello);
        assert(std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[1])).messageKind()
            == MessageKind::AuthenticationAccepted);
        assert(std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[2])).messageKind()
            == MessageKind::ReliableInterestBaseline);
        assert(std::get<DecodedFrame>(decodeProtocolFrame(runtime.sent[3])).messageKind()
            == MessageKind::LatestWinsSnapshot);

        const SessionResyncRequest resync(id<SessionId>(1), SessionGeneration::initial(), ResyncReason::LocalFeedGap,
            joinFixture.reducer.stateVersion());
        const auto resyncFrame = std::get<std::vector<std::byte>>(encodeProtocolFrame(
            MessageClass::SessionControl, MessageKind::SessionResyncRequest, encodeSessionResyncRequest(resync)));
        assert(sessions.dispatch(connection, TransportMessage{ TransportChannel::ReliableOrdered, resyncFrame }, joins,
                   crypto, ServerTick::initial())
            == ConnectionSessionResult::ResyncRequested);
        assert(sessions.dispatch(connection, TransportMessage{ TransportChannel::ReliableOrdered, resyncFrame }, joins,
                   crypto, ServerTick::initial())
            == ConnectionSessionResult::ResyncCoalesced);
        assert(sessions.takeResyncRequest(connection) == resync);
        assert(!sessions.takeResyncRequest(connection));

        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
        const ReliableOperationHeader operationHeader(
            ClientCommandHeader(id<SessionId>(1), SessionGeneration::initial(), CommandSequence::initial(),
                id<CommandId>(1), id<CanonicalRevision>(1)),
            EntityPrecondition(id<EntityId>(1), EntityRevision::initial(), AuthorityEpoch::initial()));
        const PlayerLocomotionInput locomotion(*LocomotionInputTick::fromValue(1), LocomotionInputSequence::initial(),
            LocomotionIntent(LocomotionMode::Run, Turn32::fromValue(7), LinearVelocity3(100, 0, 0)));
        const auto operation = std::get<ReliableOperation>(ReliableOperation::create(operationHeader, locomotion));
        const auto operationFrame = std::get<std::vector<std::byte>>(encodeProtocolFrame(
            MessageClass::ReliableOperation, MessageKind::ReliableOperation, encodeReliableOperation(operation)));
        assert(sessions.dispatch(connection, TransportMessage{ TransportChannel::ReliableOrdered, operationFrame },
                   joins, crypto, intake, ServerTick::initial())
            == ConnectionSessionResult::CommandSubmitted);
        assert(sessions.dispatch(connection, TransportMessage{ TransportChannel::ReliableOrdered, operationFrame },
                   joins, crypto, intake, ServerTick::initial())
            == ConnectionSessionResult::ProtocolRejected);

        assert(sessions.dispatch(connection, TransportMessage{ TransportChannel::LatestWins, { std::byte{ 1 } } },
                   joins, crypto, ServerTick::initial())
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
        ConnectionSessionCoordinator sessions(
            clock, observability, timeouts, actorOffer(), authentication, *queues, 2, &actors);
        JoinFixture joinFixture;
        auto& joins = joinFixture.joins;
        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
        auto lifecycle
            = ServerLifecycleCoordinator::create(config.disconnectGraceMilliseconds * 1'000'000, joinFixture.reducer);
        assert(lifecycle);
        FakeRuntime incompleteRuntime;
        ServerApplicationWiring incompleteWiring{ sessions, joins, crypto, *queues, clock, intake, joinFixture.reducer,
            *lifecycle };
        incompleteWiring.actorCatalog = &actorCatalog;
        incompleteWiring.actors = &actors;
        incompleteWiring.actorCollision = collision.get();
        incompleteWiring.meleeWeapons = &combat.weapons;
        ServerApplication incomplete(incompleteRuntime, config, incompleteWiring);
        assert(incomplete.start());
        assert(!incomplete.pump(ServerTick::initial()) && incomplete.failure() == "combat composition incomplete");

        FakeRuntime wiredRuntime;
        const auto connection = TransportConnectionId::initial();
        wiredRuntime.events.push_back(
            { TransportEventKind::ConnectionAccepted, TransportFailure::None, std::nullopt, std::nullopt, connection,
                std::nullopt, TransportSecurity::EncryptedUnauthenticated, scope(std::byte{ 8 }) });
        const auto helloPayload = encodeClientHello(ClientHello::fromOffer(actorOffer()));
        wiredRuntime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(
                encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ClientHello, helloPayload)) });
        ServerApplication wired(wiredRuntime, config,
            ServerApplicationWiring{ sessions, joins, crypto, *queues, clock, intake, joinFixture.reducer, *lifecycle,
                &actorCatalog, &actors, collision.get() });
        assert(wired.start() && wired.pump(ServerTick::initial()));
        assert(sessions.size() == 1 && wiredRuntime.sent.size() == 1);
        assert(std::get<DecodedFrame>(decodeProtocolFrame(wiredRuntime.sent[0])).messageKind()
            == MessageKind::ServerHello);

        auto material = AuthenticationMaterial::create({});
        const auto authenticationPayload
            = encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material)));
        wiredRuntime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(
                MessageClass::SessionControl, MessageKind::AuthenticationRequest, authenticationPayload)) });
        assert(wired.pump(ServerTick::initial()));
        assert(lifecycle->liveCount() == 1 && joinFixture.reducer.state().activeSessions().size() == 1);
        assert(actors.find(id<ActorId>(1))->root().position() == Position3(10, 20, 30));
        clock.nanoseconds = 34'000'000;
        assert(wired.pump(id<ServerTick>(1)));
        assert(actors.find(id<ActorId>(1))->root().position() == Position3(10, 25, 30));
        bool sawActorBaseline = false;
        bool sawActorView = false;
        for (const auto& bytes : wiredRuntime.sent)
        {
            const auto frame = decodeProtocolFrame(bytes);
            if (!std::holds_alternative<DecodedFrame>(frame))
                continue;
            sawActorBaseline = sawActorBaseline
                || std::get<DecodedFrame>(frame).messageKind() == MessageKind::ReliableActorInterestBaseline;
            sawActorView
                = sawActorView || std::get<DecodedFrame>(frame).messageKind() == MessageKind::LatestWinsActorSnapshot;
        }
        assert(sawActorBaseline && sawActorView);

        const auto movedRevision = actors.find(id<ActorId>(1))->revision();
        clock.nanoseconds = 100'000'000;
        assert(wired.pump(id<ServerTick>(2)));
        assert(actors.find(id<ActorId>(1))->activity() == ActorActivity::Idle
            && actors.find(id<ActorId>(1))->revision() > movedRevision);

        const auto publicationBeforeResync = joinFixture.reducer.latestPublication();
        assert(publicationBeforeResync);
        const SessionResyncRequest resync(id<SessionId>(1), SessionGeneration::initial(), ResyncReason::LocalFeedGap,
            publicationBeforeResync->stateVersion());
        wiredRuntime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
                MessageKind::SessionResyncRequest, encodeSessionResyncRequest(resync))) });
        wiredRuntime.sent.clear();
        assert(wired.pump(id<ServerTick>(3)));
        for (std::uint64_t now = 101; now < 109; ++now)
        {
            const auto drained = queues->pump(wiredRuntime, connection, now);
            assert(drained && *drained != OutboundPumpResult::TransportFailed
                && *drained != OutboundPumpResult::InvalidTime);
            if (*drained == OutboundPumpResult::Idle)
                break;
        }
        bool sawCheckpointPlayerBaseline = false;
        bool sawCheckpointPlayerView = false;
        bool sawCurrentActorView = false;
        for (const auto& bytes : wiredRuntime.sent)
        {
            const auto decoded = decodeProtocolFrame(bytes);
            if (!std::holds_alternative<DecodedFrame>(decoded))
                continue;
            const auto& value = std::get<DecodedFrame>(decoded);
            if (value.messageKind() == MessageKind::ReliableInterestBaseline)
            {
                const auto baseline = decodeReliableInterestBaseline(value.payload());
                const auto* accepted = std::get_if<ReliableInterestBaseline>(&baseline);
                sawCheckpointPlayerBaseline
                    = accepted && accepted->serverTick() == publicationBeforeResync->checkpointTick();
            }
            else if (value.messageKind() == MessageKind::LatestWinsSnapshot)
            {
                const auto snapshot = decodeLatestWinsSnapshot(value.payload());
                const auto* accepted = std::get_if<LatestWinsSnapshot>(&snapshot);
                sawCheckpointPlayerView = accepted && !accepted->view().entries().empty()
                    && accepted->view().entries().front().serverTick() == publicationBeforeResync->checkpointTick();
            }
            else if (value.messageKind() == MessageKind::LatestWinsActorSnapshot)
            {
                const auto snapshot = decodeLatestWinsActorSnapshot(value.payload());
                const auto* accepted = std::get_if<LatestWinsActorSnapshot>(&snapshot);
                sawCurrentActorView = accepted != nullptr;
            }
        }
        assert(sawCheckpointPlayerBaseline && sawCheckpointPlayerView && sawCurrentActorView);

        wiredRuntime.events.push_back({ TransportEventKind::ConnectionClosed, TransportFailure::None, std::nullopt,
            std::nullopt, connection, std::nullopt, TransportSecurity::EncryptedUnauthenticated, std::nullopt });
        assert(wired.pump(id<ServerTick>(4)));
        assert(sessions.size() == 0 && queues->connections() == 0);
        assert(lifecycle->liveCount() == 0 && lifecycle->hiddenCount() == 1);
        assert(joinFixture.reducer.state().activeSessions().empty());
        assert(joinFixture.reducer.state().players().size() == 1);

        clock.nanoseconds = (config.disconnectGraceMilliseconds + 100) * 1'000'000 - 1;
        assert(wired.pump(id<ServerTick>(5)));
        assert(lifecycle->hiddenCount() == 1 && joinFixture.reducer.state().players().size() == 1);

        clock.nanoseconds = (config.disconnectGraceMilliseconds + 100) * 1'000'000;
        assert(wired.pump(id<ServerTick>(6)));
        assert(lifecycle->hiddenCount() == 0 && joinFixture.reducer.state().players().empty());
        const auto publication = joinFixture.reducer.latestPublication();
        assert(publication && publication->sessionLifecycle().size() == 1
            && publication->sessionLifecycle()[0].kind == CanonicalSessionLifecycleKind::Expired);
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
        assert(lifecycle);
        FakeRuntime runtime;
        const auto first = id<TransportConnectionId>(1);
        const auto second = id<TransportConnectionId>(2);
        runtime.events
            = { { TransportEventKind::ConnectionAccepted, TransportFailure::None, std::nullopt, std::nullopt, first,
                    std::nullopt, TransportSecurity::EncryptedUnauthenticated, scope(std::byte{ 1 }) },
                  { TransportEventKind::ConnectionAccepted, TransportFailure::None, std::nullopt, std::nullopt, second,
                      std::nullopt, TransportSecurity::EncryptedUnauthenticated, scope(std::byte{ 2 }) } };
        const auto hello = TransportMessage{ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ClientHello,
                encodeClientHello(ClientHello::fromOffer(poseOffer())))) };
        runtime.incomingByConnection[first].push_back(hello);
        runtime.incomingByConnection[second].push_back(hello);
        ServerApplication application(runtime, config,
            ServerApplicationWiring{
                sessions, joinFixture.joins, crypto, *queues, clock, intake, joinFixture.reducer, *lifecycle });
        assert(application.start() && application.pump(ServerTick::initial()));

        const auto authenticationPayload
            = encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*AuthenticationMaterial::create({}))));
        const auto authenticationFrame = std::get<std::vector<std::byte>>(encodeProtocolFrame(
            MessageClass::SessionControl, MessageKind::AuthenticationRequest, authenticationPayload));
        runtime.incomingByConnection[first].push_back({ TransportChannel::ReliableOrdered, authenticationFrame });
        runtime.incomingByConnection[second].push_back({ TransportChannel::ReliableOrdered, authenticationFrame });
        runtime.sent.clear();
        runtime.sentConnections.clear();
        runtime.sentChannels.clear();
        assert(application.pump(ServerTick::initial()));

        std::size_t firstSnapshots = 0;
        for (std::size_t index = 0; index < runtime.sent.size(); ++index)
        {
            if (runtime.sentConnections[index] != first || runtime.sentChannels[index] != TransportChannel::LatestWins)
                continue;
            const auto frame = decodeProtocolFrame(runtime.sent[index]);
            assert(std::holds_alternative<DecodedFrame>(frame));
            const auto snapshot = decodeLatestWinsSnapshot(std::get<DecodedFrame>(frame).payload());
            assert(std::holds_alternative<LatestWinsSnapshot>(snapshot));
            assert(std::get<LatestWinsSnapshot>(snapshot).view().entries().size() == 2);
            ++firstSnapshots;
        }
        assert(firstSnapshots == 1);

        runtime.sent.clear();
        runtime.sentConnections.clear();
        runtime.sentChannels.clear();
        const auto zero = Turn32::fromValue(0);
        const auto tracked = VrTrackedTransform(*VrPoseOffset3::create(10, 20, 30), Orientation3(zero, zero, zero));
        const auto sample = ClientVrPoseSample(id<SessionId>(1), SessionGeneration::initial(), id<EntityId>(1),
            AuthorityEpoch::initial(), PoseSampleSequence::initial(), tracked, std::nullopt, std::nullopt);
        runtime.incomingByConnection[first].push_back({ TransportChannel::PresentationLatest,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::PresentationSample,
                MessageKind::ClientVrPoseSample, encodeClientVrPoseSample(sample))) });
        assert(application.pump(id<ServerTick>(1)));
        std::size_t relayed = 0;
        for (std::size_t index = 0; index < runtime.sent.size(); ++index)
        {
            if (runtime.sentConnections[index] != second
                || runtime.sentChannels[index] != TransportChannel::PresentationLatest)
                continue;
            const auto poseFrame = decodeProtocolFrame(runtime.sent[index]);
            assert(std::holds_alternative<DecodedFrame>(poseFrame));
            const auto pose = decodeServerVrPoseSnapshot(std::get<DecodedFrame>(poseFrame).payload());
            assert(std::holds_alternative<ServerVrPoseSnapshot>(pose));
            const auto& value = std::get<ServerVrPoseSnapshot>(pose);
            assert(value.targetSessionId() == id<SessionId>(2) && value.sourcePlayerId() == id<PlayerId>(1)
                && value.rootEntityId() == id<EntityId>(1) && value.sampleSequence() == PoseSampleSequence::initial());
            ++relayed;
        }
        assert(relayed == 1);
    }
    {
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        const auto zero = Turn32::fromValue(0);
        const auto interior = CellId::interior(id<CellSpaceId>(7));
        std::vector<CanonicalPlayerEntityState> players{ { id<PlayerId>(1), id<EntityId>(1), id<AppearanceId>(1),
            Transform(interior, Position3(10, 20, 30), Orientation3(zero, zero, zero)), LinearVelocity3(2, -3, 4),
            id<EntityRevision>(1), AuthorityEpoch::initial(), ServerTick::initial() } };
        std::vector<CanonicalSessionProgress> progress{ { id<SessionId>(1), SessionGeneration::initial(),
            id<PlayerId>(1), id<EntityId>(1), std::nullopt } };
        CanonicalCommandReducer reducer(
            std::get<CanonicalServerState>(createCanonicalServerState(players, progress)), observability);
        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
        const auto batches = intake.pump();
        assert(batches && batches.batches().size() == 1);
        auto prepared = reducer.prepareTick(batches.batches()[0]);
        assert(prepared.result());
        const auto* moved = prepared.candidateState().findPlayer(id<PlayerId>(1));
        assert(moved && moved->transform().position() == Position3(12, 17, 34)
            && moved->linearVelocity() == LinearVelocity3(2, -3, 4)
            && moved->entityRevision() == id<EntityRevision>(2));
        assert(reducer.commit(std::move(prepared)));
        auto views = projectInterestViews(reducer.state(), ServerTick::initial(), reducer.canonicalRevision());
        assert(views && views->size() == 1 && (*views)[0].second.view().entries().size() == 1
            && (*views)[0].second.view().entries()[0].transform().position() == Position3(12, 17, 34)
            && (*views)[0].second.view().entries()[0].locomotionMode() == LocomotionMode::Walk);
    }
    {
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        const auto zero = Turn32::fromValue(0);
        const auto interior = CellId::interior(id<CellSpaceId>(7));
        std::vector<CanonicalPlayerEntityState> players{
            { id<PlayerId>(1), id<EntityId>(1), id<AppearanceId>(1),
                Transform(interior, Position3(std::numeric_limits<std::int64_t>::max(), 0, 0),
                    Orientation3(zero, zero, zero)),
                LinearVelocity3(1, 0, 0), id<EntityRevision>(1), AuthorityEpoch::initial(), ServerTick::initial() },
            { id<PlayerId>(2), id<EntityId>(2), id<AppearanceId>(1),
                Transform(interior, Position3(5, 0, 0), Orientation3(zero, zero, zero)), LinearVelocity3(1, 0, 0),
                id<EntityRevision>(1), AuthorityEpoch::initial(), ServerTick::initial() }
        };
        std::vector<CanonicalSessionProgress> progress{ { id<SessionId>(1), SessionGeneration::initial(),
                                                            id<PlayerId>(1), id<EntityId>(1), std::nullopt },
            { id<SessionId>(2), SessionGeneration::initial(), id<PlayerId>(2), id<EntityId>(2), std::nullopt } };
        CanonicalCommandReducer reducer(
            std::get<CanonicalServerState>(createCanonicalServerState(players, progress)), observability);
        const auto before = reducer.state();
        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
        const auto batches = intake.pump();
        auto prepared = reducer.prepareTick(batches.batches()[0]);
        assert(!prepared.result() && prepared.result().error() == CommandBatchReductionError::SpatialIntegrationOverflow
            && reducer.state() == before);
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

        const auto objectCatalog = sampleObjectCatalog(config.contentManifest);
        auto initialObjects = createInitialCanonicalInteractiveObjectWorld(objectCatalog);
        assert(std::holds_alternative<CanonicalInteractiveObjectWorld>(initialObjects));
        auto objects = std::get<CanonicalInteractiveObjectWorld>(std::move(initialObjects));

        ConnectionSessionCoordinator sessions(
            clock, observability, timeouts, objectOffer(), authentication, *queues, 2, nullptr, &objects);
        JoinFixture joinFixture;
        auto& joins = joinFixture.joins;
        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
        auto lifecycle
            = ServerLifecycleCoordinator::create(config.disconnectGraceMilliseconds * 1'000'000, joinFixture.reducer);
        assert(lifecycle);
        FakeRuntime wiredRuntime;
        const auto connection = TransportConnectionId::initial();
        wiredRuntime.events.push_back(
            { TransportEventKind::ConnectionAccepted, TransportFailure::None, std::nullopt, std::nullopt, connection,
                std::nullopt, TransportSecurity::EncryptedUnauthenticated, scope(std::byte{ 8 }) });
        const auto helloPayload = encodeClientHello(ClientHello::fromOffer(objectOffer()));
        wiredRuntime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(
                encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ClientHello, helloPayload)) });

        ServerApplication wired(wiredRuntime, config,
            ServerApplicationWiring{ sessions, joins, crypto, *queues, clock, intake, joinFixture.reducer, *lifecycle,
                nullptr, nullptr, nullptr, &objectCatalog, &objects });
        assert(wired.start() && wired.pump(ServerTick::initial()));
        assert(sessions.size() == 1 && wiredRuntime.sent.size() == 1);
        assert(std::get<DecodedFrame>(decodeProtocolFrame(wiredRuntime.sent[0])).messageKind()
            == MessageKind::ServerHello);

        auto material = AuthenticationMaterial::create({});
        const auto authenticationPayload
            = encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material)));
        wiredRuntime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(
                MessageClass::SessionControl, MessageKind::AuthenticationRequest, authenticationPayload)) });
        assert(wired.pump(ServerTick::initial()));
        assert(lifecycle->liveCount() == 1 && joinFixture.reducer.state().activeSessions().size() == 1);

        // Verify initial join received ReliableInteractiveObjectInterestBaseline for spawn cell (interior:7)
        bool sawObjectBaseline = false;
        ObjectRevision initialDoorRevision = ObjectRevision::initial();
        for (const auto& bytes : wiredRuntime.sent)
        {
            const auto frame = decodeProtocolFrame(bytes);
            if (!std::holds_alternative<DecodedFrame>(frame))
                continue;
            if (std::get<DecodedFrame>(frame).messageKind() == MessageKind::ReliableInteractiveObjectInterestBaseline)
            {
                auto decoded = decodeReliableInteractiveObjectInterestBaseline(std::get<DecodedFrame>(frame).payload());
                assert(std::holds_alternative<ReliableInteractiveObjectInterestBaseline>(decoded));
                const auto& baseline = std::get<ReliableInteractiveObjectInterestBaseline>(decoded);
                assert(baseline.members().size() == 1);
                assert(baseline.members()[0].objectId == id<InteractiveObjectId>(1));
                assert(baseline.members()[0].doorState == DoorState::Closed);
                initialDoorRevision = baseline.members()[0].revision;
                sawObjectBaseline = true;
            }
        }
        assert(sawObjectBaseline);

        // Key possession has no authoritative inventory source until Phase 15.
        // Reject key-unlock commands at intake instead of treating an empty key set as verification.
        const ClientInteractObjectCommand deferredUnlock{ .sessionId = id<SessionId>(1),
            .sessionGeneration = SessionGeneration::initial(),
            .commandSequence = id<CommandSequence>(1),
            .commandId = id<CommandId>(99),
            .observedCanonicalRevision = joinFixture.reducer.canonicalRevision(),
            .objectId = id<InteractiveObjectId>(1),
            .targetCell = CellId::interior(id<CellSpaceId>(7)),
            .interactionOrigin = Position3(-10, 20, 30),
            .expectedRevision = initialDoorRevision,
            .kind = ObjectInteractionKind::UnlockWithKey,
            .requestedKey = id<KeyPrototypeId>(1) };
        const auto deferredUnlockFrame
            = std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ClientInteractObjectCommand, encodeClientInteractObjectCommand(deferredUnlock)));
        assert(sessions.dispatch(connection, TransportMessage{ TransportChannel::ReliableOrdered, deferredUnlockFrame },
                   joins, crypto, intake, ServerTick::initial())
            == ConnectionSessionResult::ProtocolRejected);

        // Interaction command: player in cell 7 activates door 1
        wiredRuntime.sent.clear();
        ClientInteractObjectCommand interactCmd{ .sessionId = id<SessionId>(1),
            .sessionGeneration = SessionGeneration::initial(),
            .commandSequence = id<CommandSequence>(1),
            .commandId = id<CommandId>(1),
            .observedCanonicalRevision = joinFixture.reducer.canonicalRevision(),
            .objectId = id<InteractiveObjectId>(1),
            .targetCell = CellId::interior(id<CellSpaceId>(7)),
            .interactionOrigin = Position3(-10, 20, 30),
            .expectedRevision = initialDoorRevision,
            .kind = ObjectInteractionKind::Activate,
            .requestedKey = std::nullopt };
        const auto interactFrame = std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
            MessageKind::ClientInteractObjectCommand, encodeClientInteractObjectCommand(interactCmd)));
        wiredRuntime.incoming.push_back({ TransportChannel::ReliableOrdered, interactFrame });

        clock.nanoseconds = 34'000'000;
        assert(wired.pump(id<ServerTick>(1)));

        // Verify that door 1 in objects is now Open with advanced revision
        const auto* doorObj = objects.find(id<InteractiveObjectId>(1));
        assert(doorObj && doorObj->doorState() == DoorState::Open);
        assert(doorObj->revision() > initialDoorRevision);
        const auto* finalizedInteraction = joinFixture.reducer.state().findActiveSession(interactCmd.sessionId);
        const auto interactionPublication = joinFixture.reducer.latestPublication();
        assert(finalizedInteraction
            && finalizedInteraction->highestContiguousFinalizedCommand() == interactCmd.commandSequence
            && interactionPublication && interactionPublication->changes().size() == 1
            && interactionPublication->changes()[0].commandId() == interactCmd.commandId
            && interactionPublication->changes()[0].objectInteractionOutcome()
            && interactionPublication->changes()[0].objectInteractionOutcome()->code
                == ObjectInteractionResultCode::Success);

        // Drain queue so messages reach wiredRuntime.sent
        for (std::uint64_t now = 35; now < 50; ++now)
        {
            const auto drained = queues->pump(wiredRuntime, connection, now);
            assert(drained && *drained != OutboundPumpResult::TransportFailed);
            if (*drained == OutboundPumpResult::Idle)
                break;
        }

        // Verify client received updated baseline with doorState == DoorState::Open
        bool sawUpdatedDoor = false;
        for (const auto& bytes : wiredRuntime.sent)
        {
            const auto frame = decodeProtocolFrame(bytes);
            if (!std::holds_alternative<DecodedFrame>(frame))
                continue;
            if (std::get<DecodedFrame>(frame).messageKind() == MessageKind::ReliableInteractiveObjectInterestBaseline)
            {
                auto decoded = decodeReliableInteractiveObjectInterestBaseline(std::get<DecodedFrame>(frame).payload());
                if (std::holds_alternative<ReliableInteractiveObjectInterestBaseline>(decoded))
                {
                    const auto& baseline = std::get<ReliableInteractiveObjectInterestBaseline>(decoded);
                    if (!baseline.members().empty() && baseline.members()[0].objectId == id<InteractiveObjectId>(1)
                        && baseline.members()[0].doorState == DoorState::Open)
                    {
                        sawUpdatedDoor = true;
                    }
                }
            }
        }
        assert(sawUpdatedDoor);

        // Scenario 11: Unloaded cell preserves canonical object modifications without ticking
        // Player disconnects, cell 7 is now empty
        const auto closedRevision = doorObj->revision();
        wiredRuntime.events.push_back({ TransportEventKind::ConnectionClosed, TransportFailure::None, std::nullopt,
            std::nullopt, connection, std::nullopt, TransportSecurity::EncryptedUnauthenticated, std::nullopt });
        assert(wired.pump(id<ServerTick>(2)));
        assert(sessions.size() == 0);
        // Advance several ticks with cell 7 completely empty
        clock.nanoseconds = 100'000'000;
        assert(wired.pump(id<ServerTick>(3)));
        clock.nanoseconds = 200'000'000;
        assert(wired.pump(id<ServerTick>(4)));
        // Verify object 1 in cell 7 still preserves DoorState::Open without ticking
        const auto* preserved = objects.find(id<InteractiveObjectId>(1));
        assert(preserved && preserved->doorState() == DoorState::Open && preserved->revision() == closedRevision);

        // Scenario 12: Late join and resync receive complete cell interactive object baseline
        // Second player joins into cell 7
        const auto conn2 = id<TransportConnectionId>(2);
        wiredRuntime.events.push_back({ TransportEventKind::ConnectionAccepted, TransportFailure::None, std::nullopt,
            std::nullopt, conn2, std::nullopt, TransportSecurity::EncryptedUnauthenticated, scope(std::byte{ 9 }) });
        wiredRuntime.incomingByConnection[conn2].push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(
                encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ClientHello, helloPayload)) });
        wiredRuntime.sent.clear();
        assert(wired.pump(id<ServerTick>(5)));

        auto mat2 = AuthenticationMaterial::create({});
        const auto auth2Payload = encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*mat2)));
        wiredRuntime.incomingByConnection[conn2].push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(
                encodeProtocolFrame(MessageClass::SessionControl, MessageKind::AuthenticationRequest, auth2Payload)) });
        assert(wired.pump(id<ServerTick>(5)));

        // Late joiner conn2 receives baseline reflecting modified DoorState::Open!
        bool lateJoinSawModified = false;
        for (const auto& bytes : wiredRuntime.sent)
        {
            const auto frame = decodeProtocolFrame(bytes);
            if (!std::holds_alternative<DecodedFrame>(frame))
                continue;
            if (std::get<DecodedFrame>(frame).messageKind() == MessageKind::ReliableInteractiveObjectInterestBaseline)
            {
                auto decoded = decodeReliableInteractiveObjectInterestBaseline(std::get<DecodedFrame>(frame).payload());
                if (std::holds_alternative<ReliableInteractiveObjectInterestBaseline>(decoded))
                {
                    const auto& baseline = std::get<ReliableInteractiveObjectInterestBaseline>(decoded);
                    if (!baseline.members().empty() && baseline.members()[0].objectId == id<InteractiveObjectId>(1)
                        && baseline.members()[0].doorState == DoorState::Open)
                    {
                        lateJoinSawModified = true;
                    }
                }
            }
        }
        assert(lateJoinSawModified);

        // Resync test: conn2 requests resync
        const auto pubBeforeResync = joinFixture.reducer.latestPublication();
        assert(pubBeforeResync);
        const auto sess2Id = sessions.session(conn2)->sessionId();
        assert(sess2Id);
        const SessionResyncRequest resyncReq(
            *sess2Id, SessionGeneration::initial(), ResyncReason::LocalFeedGap, pubBeforeResync->stateVersion());
        wiredRuntime.incomingByConnection[conn2].push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
                MessageKind::SessionResyncRequest, encodeSessionResyncRequest(resyncReq))) });
        wiredRuntime.sent.clear();
        assert(wired.pump(id<ServerTick>(6)));

        for (std::uint64_t now = 201; now < 215; ++now)
        {
            const auto drained = queues->pump(wiredRuntime, conn2, now);
            assert(drained && *drained != OutboundPumpResult::TransportFailed);
            if (*drained == OutboundPumpResult::Idle)
                break;
        }

        bool resyncSawModified = false;
        for (const auto& bytes : wiredRuntime.sent)
        {
            const auto frame = decodeProtocolFrame(bytes);
            if (!std::holds_alternative<DecodedFrame>(frame))
                continue;
            if (std::get<DecodedFrame>(frame).messageKind() == MessageKind::ReliableInteractiveObjectInterestBaseline)
            {
                auto decoded = decodeReliableInteractiveObjectInterestBaseline(std::get<DecodedFrame>(frame).payload());
                if (std::holds_alternative<ReliableInteractiveObjectInterestBaseline>(decoded))
                {
                    const auto& baseline = std::get<ReliableInteractiveObjectInterestBaseline>(decoded);
                    if (!baseline.members().empty() && baseline.members()[0].objectId == id<InteractiveObjectId>(1)
                        && baseline.members()[0].doorState == DoorState::Open)
                    {
                        resyncSawModified = true;
                    }
                }
            }
        }
        assert(resyncSawModified);

        // Object state and its reliable publication commit together. Saturating
        // the target queue must leave the canonical door unchanged.
        const auto* secondSession = joinFixture.reducer.state().findActiveSession(*sess2Id);
        const auto* secondPlayer
            = secondSession ? joinFixture.reducer.state().findPlayer(secondSession->playerId()) : nullptr;
        assert(secondPlayer);
        const auto beforeRejectedPublish = *objects.find(id<InteractiveObjectId>(1));
        ClientInteractObjectCommand rejectedPublish{ .sessionId = *sess2Id,
            .sessionGeneration = SessionGeneration::initial(),
            .commandSequence = id<CommandSequence>(1),
            .commandId = id<CommandId>(2),
            .observedCanonicalRevision = joinFixture.reducer.canonicalRevision(),
            .objectId = id<InteractiveObjectId>(1),
            .targetCell = beforeRejectedPublish.cell(),
            .interactionOrigin = secondPlayer->transform().position(),
            .expectedRevision = beforeRejectedPublish.revision(),
            .kind = ObjectInteractionKind::Activate,
            .requestedKey = std::nullopt };
        const auto rejectedPublishFrame
            = std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ClientInteractObjectCommand, encodeClientInteractObjectCommand(rejectedPublish)));
        const std::array<std::byte, 1> filler{};
        for (std::size_t index = 0; index < OutboundQueuePolicy::MaxReliableMessages; ++index)
            assert(queues->enqueue(conn2, TransportChannel::ReliableOrdered, filler) == TransportResult::Accepted);
        wiredRuntime.incomingByConnection[conn2].push_back({ TransportChannel::ReliableOrdered, rejectedPublishFrame });
        clock.nanoseconds = 234'000'000;
        assert(!wired.pump(id<ServerTick>(7)));
        const auto* afterRejectedPublish = objects.find(id<InteractiveObjectId>(1));
        const auto* uncommittedInteraction = joinFixture.reducer.state().findActiveSession(*sess2Id);
        assert(afterRejectedPublish && *afterRejectedPublish == beforeRejectedPublish && uncommittedInteraction
            && !uncommittedInteraction->highestContiguousFinalizedCommand()
            && wired.failure() == "interactive object output admission failed");
    }
    {
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        FakeAuthentication authentication;
        RecordingCrypto crypto;
        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 1);
        auto timeouts = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);

        const auto keyId = id<KeyPrototypeId>(1);
        const std::array prototypes{ ItemPrototypeDeclaration{
            id<ItemPrototypeId>(1), ItemCategory::Miscellaneous, 1, 1, 0, 0, 0, true, keyId } };
        auto catalogValue = ItemPrototypeCatalog::create(config.contentManifest, prototypes);
        assert(catalogValue);
        auto itemCatalog = std::move(*catalogValue);
        const auto spawnCell = CellId::interior(id<CellSpaceId>(7));
        const CanonicalItemStack keyStack{ id<ItemStackId>(10), id<ItemPrototypeId>(1), 1, 0, 0, std::nullopt };
        const std::array containers{ CanonicalContainerInventoryState{ id<ContainerId>(1), spawnCell,
            Position3(20, 20, 30), ContainerRevision::initial(), ServerTick::initial(), 0, { keyStack } } };
        auto inventoryValue = CanonicalInventoryWorld::create(config.contentManifest, itemCatalog, {}, containers);
        assert(inventoryValue);
        auto inventory = std::move(*inventoryValue);

        const auto zero = Turn32::fromValue(0);
        const std::array objectEntries{ InteractiveObjectCatalogEntry{ id<InteractiveObjectId>(1),
            InteractiveObjectKind::StandardDoor, spawnCell,
            Transform(spawnCell, Position3(30, 20, 30), Orientation3(zero, zero, zero)), std::nullopt,
            ObjectLockDeclaration{ true, 10, keyId }, ObjectTrapDeclaration{ false, std::nullopt } } };
        auto objectCatalogValue = InteractiveObjectCatalog::create(config.contentManifest, objectEntries);
        assert(objectCatalogValue);
        auto objectCatalog = std::move(*objectCatalogValue);
        auto objectsValue = createInitialCanonicalInteractiveObjectWorld(objectCatalog);
        assert(std::holds_alternative<CanonicalInteractiveObjectWorld>(objectsValue));
        auto objects = std::get<CanonicalInteractiveObjectWorld>(std::move(objectsValue));

        ConnectionSessionCoordinator sessions(clock, observability, timeouts, inventoryObjectOffer(), authentication,
            *queues, 1, nullptr, &objects, &inventory);
        JoinFixture fixture;
        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
        auto lifecycle
            = ServerLifecycleCoordinator::create(config.disconnectGraceMilliseconds * 1'000'000, fixture.reducer);
        assert(lifecycle);
        FakeRuntime runtime;
        const auto connection = TransportConnectionId::initial();
        runtime.events.push_back(
            { TransportEventKind::ConnectionAccepted, TransportFailure::None, std::nullopt, std::nullopt, connection,
                std::nullopt, TransportSecurity::EncryptedUnauthenticated, scope(std::byte{ 12 }) });
        const auto hello = encodeClientHello(ClientHello::fromOffer(inventoryObjectOffer()));
        runtime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(
                encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ClientHello, hello)) });
        ServerApplication application(runtime, config,
            { sessions, fixture.joins, crypto, *queues, clock, intake, fixture.reducer, *lifecycle, nullptr, nullptr,
                nullptr, &objectCatalog, &objects, &itemCatalog, &inventory });
        assert(application.start() && application.pump(ServerTick::initial()));
        auto material = AuthenticationMaterial::create({});
        runtime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(
                encodeProtocolFrame(MessageClass::SessionControl, MessageKind::AuthenticationRequest,
                    encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material))))) });
        assert(application.pump(ServerTick::initial()));
        assert(inventory.findPlayer(id<PlayerId>(1)));
        bool sawPrivateBaseline = false;
        for (const auto& bytes : runtime.sent)
        {
            const auto frame = decodeProtocolFrame(bytes);
            if (const auto* decoded = std::get_if<DecodedFrame>(&frame);
                decoded && decoded->messageKind() == MessageKind::ReliablePlayerInventoryBaseline)
            {
                auto baseline = decodeReliablePlayerInventoryBaseline(decoded->payload());
                sawPrivateBaseline = std::holds_alternative<ReliablePlayerInventoryBaseline>(baseline)
                    && std::get<ReliablePlayerInventoryBaseline>(baseline).player == id<PlayerId>(1);
            }
        }
        assert(sawPrivateBaseline);

        const ClientInventoryTransactionCommand take{ .sessionId = id<SessionId>(1),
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
        runtime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ClientInventoryTransactionCommand, encodeClientInventoryTransactionCommand(take))) });
        clock.nanoseconds = 34'000'000;
        assert(application.pump(id<ServerTick>(1)));
        assert(inventory.findPlayer(id<PlayerId>(1))->stacks.size() == 1
            && inventory.findContainer(id<ContainerId>(1))->stacks.empty());

        const ClientInteractObjectCommand unlock{ .sessionId = id<SessionId>(1),
            .sessionGeneration = SessionGeneration::initial(),
            .commandSequence = id<CommandSequence>(2),
            .commandId = id<CommandId>(2),
            .observedCanonicalRevision = fixture.reducer.canonicalRevision(),
            .objectId = id<InteractiveObjectId>(1),
            .targetCell = spawnCell,
            .interactionOrigin = Position3(30, 20, 30),
            .expectedRevision = ObjectRevision::initial(),
            .kind = ObjectInteractionKind::UnlockWithKey,
            .requestedKey = keyId };
        runtime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ClientInteractObjectCommand, encodeClientInteractObjectCommand(unlock))) });
        clock.nanoseconds = 68'000'000;
        assert(application.pump(id<ServerTick>(2)));
        assert(objects.find(id<InteractiveObjectId>(1))->lockState() == LockState::Unlocked);
    }
    {
        // A protocol client negotiates combat against the packaged derived
        // vanilla worlds, swings their equipped chargen dagger at the rat, and
        // observes every committed consequence through public replication.
        FixedClock clock;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        FakeAuthentication authentication;
        RecordingCrypto crypto;
        const auto contentRoot = std::filesystem::path(TES3MP_SOURCE_ROOT) / "files/data/tes3mp";
        std::ifstream packagedConfigStream(contentRoot / "server.cfg", std::ios::binary);
        const std::string packagedConfigText{ std::istreambuf_iterator<char>(packagedConfigStream),
            std::istreambuf_iterator<char>() };
        auto packagedConfigResult = parseServerConfig(packagedConfigText);
        assert(std::holds_alternative<ServerConfig>(packagedConfigResult));
        auto packagedConfig = std::get<ServerConfig>(std::move(packagedConfigResult));
        auto packagedCollisionResult
            = ContentCollisionProvider::load(contentRoot / "vanilla-collision.txt", packagedConfig.contentManifest);
        auto* packagedCollisionValue = std::get_if<std::unique_ptr<ContentCollisionProvider>>(&packagedCollisionResult);
        assert(packagedCollisionValue && *packagedCollisionValue);
        auto packagedCollision = std::move(*packagedCollisionValue);
        auto packagedActorResult = loadActorContent(contentRoot / "vanilla-actors.txt", packagedConfig.contentManifest);
        auto* packagedActorCatalog = std::get_if<ActorCatalog>(&packagedActorResult);
        auto packagedInventoryResult
            = loadInventoryContent(contentRoot / "vanilla-inventory.txt", packagedConfig.contentManifest);
        auto* packagedInventory = std::get_if<InventoryContent>(&packagedInventoryResult);
        assert(packagedActorCatalog && packagedInventory);
        auto packagedCombatResult = loadCombatContent(contentRoot / "vanilla-combat.txt",
            packagedConfig.contentManifest, *packagedActorCatalog, packagedInventory->catalog);
        auto* packagedCombat = std::get_if<CombatContent>(&packagedCombatResult);
        auto packagedWorldResult = loadWorldContent(contentRoot / "vanilla-world.txt", packagedConfig.contentManifest);
        auto* packagedWorld = std::get_if<WorldContent>(&packagedWorldResult);
        auto packagedScriptsResult
            = loadScriptPackageContent(contentRoot / "vanilla-scripts.txt", packagedConfig.contentManifest);
        auto* packagedScripts = std::get_if<ScriptPackageContent>(&packagedScriptsResult);
        assert(packagedCombat && packagedWorld && packagedWorld->weather && packagedScripts && packagedScripts->packages.size() == 1
            && packagedScripts->modules.size() == 1 && packagedScripts->stateCatalog.entries().size() == 1
            && packagedWorld->questJournal.quests().size() == 1 && packagedWorld->questJournal.journal().size() == 1
            && packagedWorld->factionDialogue.factions().size() == 1
            && packagedWorld->factionDialogue.dialogueChoices().size() == 2);
        DeterministicServerScriptRuntime packagedScriptRuntime;
        assert(packagedScriptRuntime.configurePackages(packagedScripts->packages, packagedScripts->stateCatalog));
        auto packagedModules = loadExecutableScriptModules(contentRoot / "vanilla-scripts.txt", *packagedScripts,
            packagedWorld->globals, packagedWorld->questJournal, packagedWorld->factionDialogue, *packagedWorld->weather,
            packagedScriptRuntime);
        assert(std::holds_alternative<ExecutableScriptModules>(packagedModules));
        assert(std::get<ExecutableScriptModules>(packagedModules).callbackCount() == 3);

        auto queues = OutboundQueueSet::create(OutboundQueuePolicy{}, 1);
        auto timeouts = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
        auto inventory = packagedInventory->world;
        auto combatWorld = packagedCombat->world;
        auto actorWorldResult = createInitialCanonicalActorWorld(*packagedActorCatalog);
        assert(std::holds_alternative<CanonicalActorWorld>(actorWorldResult));
        auto combatActors = std::get<CanonicalActorWorld>(std::move(actorWorldResult));
        auto playerTemplate = packagedCombat->playerTemplate;
        playerTemplate.weaponSkills[static_cast<std::size_t>(MeleeWeaponSkill::ShortBlade)] = 100.f;
        const MeleeAuthorityPolicy meleePolicy{ 1, 8, 128 * 1024 };
        auto contactHistory = MeleeContactHistory::create(meleePolicy, *packagedCollision);
        assert(queues && contactHistory);

        ConnectionSessionCoordinator sessions(clock, observability, timeouts, combatOffer(), authentication, *queues, 1,
            &combatActors, nullptr, &inventory, &combatWorld, &playerTemplate, &packagedInventory->catalog);
        auto emptyState = std::get<CanonicalServerState>(createCanonicalServerState({}, {}));
        CanonicalCommandReducer reducer(std::move(emptyState), observability);
        const auto zero = Turn32::fromValue(0);
        const auto spawn
            = Transform(packagedConfig.spawnCell, packagedConfig.spawnPositions[0], Orientation3(zero, zero, zero));
        auto joins = *AuthenticatedJoinCoordinator::create(spawn, id<AppearanceId>(100),
            AuthenticatedJoinIdentitySeed{ id<SessionId>(1), id<PlayerId>(1), id<EntityId>(1) }, reducer);
        ServerCommandIntakeCoordinator intake(
            clock, observability, clock.now(), ServerTick::initial(), IngressOrdinal::initial());
        auto lifecycle
            = ServerLifecycleCoordinator::create(packagedConfig.disconnectGraceMilliseconds * 1'000'000, reducer);
        assert(lifecycle);
        FakeRuntime runtime;
        const auto connection = TransportConnectionId::initial();
        runtime.events.push_back(
            { TransportEventKind::ConnectionAccepted, TransportFailure::None, std::nullopt, std::nullopt, connection,
                std::nullopt, TransportSecurity::EncryptedUnauthenticated, scope(std::byte{ 13 }) });
        const auto hello = encodeClientHello(ClientHello::fromOffer(combatOffer()));
        runtime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(
                encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ClientHello, hello)) });
        ServerApplication application(runtime, packagedConfig,
            { sessions, joins, crypto, *queues, clock, intake, reducer, *lifecycle, packagedActorCatalog, &combatActors,
                packagedCollision.get(), nullptr, nullptr, &packagedInventory->catalog, &inventory, &combatWorld,
                &packagedCombat->weapons, &playerTemplate, &packagedCombat->settings, &meleePolicy, &*contactHistory,
                &*contactHistory, &packagedCombat->magic, &packagedCombat->securitySettings, nullptr,
                &packagedWorld->globals, &packagedWorld->world });
        assert(application.start() && application.pump(ServerTick::initial()));

        bool negotiatedCombat = false;
        for (const auto& bytes : runtime.sent)
        {
            const auto frame = decodeProtocolFrame(bytes);
            if (const auto* decoded = std::get_if<DecodedFrame>(&frame);
                decoded && decoded->messageKind() == MessageKind::ServerHello)
            {
                const auto serverHello = decodeServerHello(decoded->payload());
                const auto* accepted = std::get_if<ServerHello>(&serverHello);
                negotiatedCombat = accepted
                    && std::ranges::binary_search(accepted->negotiatedCapabilities(), combatReplicationCapability());
            }
        }
        assert(negotiatedCombat);

        auto material = AuthenticationMaterial::create({});
        runtime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(
                encodeProtocolFrame(MessageClass::SessionControl, MessageKind::AuthenticationRequest,
                    encodeAuthenticationRequest(AuthenticationRequest::join(std::move(*material))))) });
        assert(application.pump(ServerTick::initial()));

        const std::array startingItems{ StartingItem{
            id<ItemPrototypeId>(579706974062055657ull), 1, static_cast<std::uint8_t>(EquipmentSlot::CarriedRight) } };
        assert(inventory.initializePlayerFromCharacter(
            id<PlayerId>(1), CharacterProfileRevision::initial(), startingItems, ServerTick::initial()));
        const auto* initializedInventory = inventory.findPlayer(id<PlayerId>(1));
        assert(initializedInventory && initializedInventory->stacks.size() == 1
            && initializedInventory->equipment[static_cast<std::size_t>(EquipmentSlot::CarriedRight)]);
        assert(combatWorld.initializePlayerFromCharacter(id<PlayerId>(1), playerTemplate,
            initializedInventory->totalWeight(packagedInventory->catalog), CharacterProfileRevision::initial()));
        const auto initialFatigue = combatWorld.findPlayer(id<PlayerId>(1))->stats.fatigue;
        const auto initialPlayerHealth = combatWorld.findPlayer(id<PlayerId>(1))->victim.health;
        const auto initialHealth = combatWorld.findActor(id<ActorId>(1))->stats.health;
        const auto initialCondition = initializedInventory->stacks[0].condition;

        const ClientMeleeAttackCommand attack{ .sessionId = id<SessionId>(1),
            .sessionGeneration = SessionGeneration::initial(),
            .commandSequence = id<CommandSequence>(1),
            .commandId = id<CommandId>(1),
            .observedCanonicalRevision = reducer.canonicalRevision(),
            .targetActorId = id<ActorId>(1),
            .sourceServerTick = ServerTick::initial(),
            .expectedAttackerRevision = combatWorld.findPlayer(id<PlayerId>(1))->revision,
            .expectedTargetRevision = combatWorld.findActor(id<ActorId>(1))->revision,
            .attackType = MeleeAttackType::Slash,
            .attackStrength = 1.f };
        runtime.sent.clear();
        runtime.incoming.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ClientMeleeAttackCommand, encodeClientMeleeAttackCommand(attack))) });
        clock.nanoseconds = 34'000'000;
        assert(application.pump(id<ServerTick>(1)));
        assert(packagedWorld->world.time().lastAdvanceTick == id<ServerTick>(1));
        assert(packagedWorld->world.time().millisecondsSinceMidnight == 32'400'480);
        for (std::uint64_t now = 35; now < 48; ++now)
        {
            const auto drained = queues->pump(runtime, connection, now);
            assert(drained && *drained != OutboundPumpResult::TransportFailed);
            if (*drained == OutboundPumpResult::Idle)
                break;
        }

        const auto* finalCombat = combatWorld.findPlayer(id<PlayerId>(1));
        const auto* finalActor = combatWorld.findActor(id<ActorId>(1));
        const auto* finalInventory = inventory.findPlayer(id<PlayerId>(1));
        assert(finalCombat && finalCombat->stats.fatigue < initialFatigue);
        assert(finalActor && finalActor->stats.health < initialHealth);
        assert(finalInventory && finalInventory->stacks.size() == 1);
        assert(finalInventory->stacks[0].condition < initialCondition);

        bool sawCombatSnapshot = false;
        bool sawDamageEvent = false;
        bool sawActorRetaliation = false;
        bool sawWeaponWear = false;
        for (const auto& bytes : runtime.sent)
        {
            const auto frame = decodeProtocolFrame(bytes);
            const auto* decoded = std::get_if<DecodedFrame>(&frame);
            if (!decoded)
                continue;
            if (decoded->messageKind() == MessageKind::LatestWinsCombatSnapshot)
            {
                const auto snapshot = decodeLatestWinsCombatSnapshot(decoded->payload());
                if (const auto* value = std::get_if<LatestWinsCombatSnapshot>(&snapshot))
                    sawCombatSnapshot = value->selfHealth() == finalCombat->victim.health
                        && value->selfHealth() <= initialPlayerHealth && value->selfDead() == finalCombat->victim.dead
                        && value->selfMaximumHealth() == finalCombat->maximumHealth
                        && value->selfFatigue() == finalCombat->stats.fatigue
                        && value->selfMaximumFatigue() == finalCombat->maximumFatigue
                        && value->selfMagicka() == finalCombat->magicka
                        && value->selfMaximumMagicka() == finalCombat->maximumMagicka
                        && value->selfSkills().size() == ReplicatedCombatSkillCount
                        && value->selfSkills()[static_cast<std::size_t>(ReplicatedCombatSkill::LongBlade)].value
                            == finalCombat->weaponSkills[static_cast<std::size_t>(MeleeWeaponSkill::LongBlade)]
                        && value->actors().size() == 1 && value->actors()[0].health == finalActor->stats.health
                        && value->actors()[0].maximumHealth == finalActor->maximumHealth
                        && value->actors()[0].maximumFatigue == finalActor->maximumFatigue;
            }
            else if (decoded->messageKind() == MessageKind::ReliableCombatEventBatch)
            {
                const auto decodedBatch = decodeReliableCombatEventBatch(decoded->payload());
                if (const auto* value = std::get_if<ReliableCombatEventBatch>(&decodedBatch))
                {
                    sawDamageEvent
                        = value->events().size() == 1 && value->events()[0].hit && value->events()[0].damage > 0.f;
                    sawActorRetaliation = value->actorEvents().size() == 1
                        && value->actorEvents()[0].attackerActorId == id<ActorId>(1)
                        && value->actorEvents()[0].targetPlayerId == id<PlayerId>(1);
                }
            }
            else if (decoded->messageKind() == MessageKind::ReliablePlayerInventoryBaseline)
            {
                const auto baseline = decodeReliablePlayerInventoryBaseline(decoded->payload());
                if (const auto* value = std::get_if<ReliablePlayerInventoryBaseline>(&baseline))
                    sawWeaponWear = value->stacks.size() == 1
                        && value->stacks[0].condition == finalInventory->stacks[0].condition;
            }
        }
        assert(sawCombatSnapshot);
        assert(sawDamageEvent);
        assert(sawActorRetaliation);
        assert(sawWeaponWear);
    }
    scalableWireEndToEnd();
}
#endif
