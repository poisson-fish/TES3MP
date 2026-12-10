#include <tes3mp/client_session.hpp>
#include <tes3mp/protocol_exchange.hpp>
#include <tes3mp/protocol_frame.hpp>
#include <tes3mp/protocol_handshake.hpp>
#include <tes3mp/test_support/manual_clock.hpp>
#include <tes3mp/test_support/phase4_in_memory_peer.hpp>
#include "../protocol/generated/reliable_operation_generated.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace
{
    using namespace TES3MP;
    using namespace TES3MP::TestSupport;

    template <class Value>
    Value value(std::uint64_t raw)
    {
        return *Value::fromValue(raw);
    }

    SessionTimeoutPolicy timeoutPolicy()
    {
        return *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
    }

    ProtocolVersionRange versions()
    {
        return std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 0, 1));
    }

    CapabilityOffer offer()
    {
        return std::get<CapabilityOffer>(CapabilityOffer::create(versions(), {}, {}));
    }

    ReliableOperation operation(SessionId sessionId, SessionGeneration generation, std::uint64_t commandSequence = 1)
    {
        const ReliableOperationHeader header(
            ClientCommandHeader(sessionId, generation, value<CommandSequence>(commandSequence), value<CommandId>(31),
                value<CanonicalRevision>(4)),
            EntityPrecondition(value<EntityId>(41), value<EntityRevision>(3), value<AuthorityEpoch>(2)));
        return std::get<ReliableOperation>(
            ReliableOperation::create(header, PlayerMotionIntent(LinearVelocity3(100, -200, 300))));
    }

    bool versioned_locomotion_input_round_trips_with_bounded_ordinals()
    {
        const ReliableOperationHeader header(
            ClientCommandHeader(value<SessionId>(1), value<SessionGeneration>(2), value<CommandSequence>(3),
                value<CommandId>(4), value<CanonicalRevision>(5)),
            EntityPrecondition(value<EntityId>(6), value<EntityRevision>(7), value<AuthorityEpoch>(8)));
        const PlayerLocomotionInput input(*LocomotionInputTick::fromValue(9),
            *LocomotionInputSequence::fromValue(10),
            LocomotionIntent(LocomotionMode::Run, Turn32::fromValue(11), LinearVelocity3(12, -13, 14)));
        const auto created = ReliableOperation::create(header, input);
        const auto* operation = std::get_if<ReliableOperation>(&created);
        if (!operation)
            return false;
        const auto decoded = decodeReliableOperation(encodeReliableOperation(*operation));
        return std::get_if<ReliableOperation>(&decoded) && std::get<ReliableOperation>(decoded) == *operation
            && !LocomotionInputTick::fromValue(0)
            && !LocomotionInputTick::fromValue(MaximumLocomotionInputOrdinal + 1)
            && !LocomotionInputSequence::fromValue(0)
            && !LocomotionInputSequence::fromValue(MaximumLocomotionInputOrdinal + 1);
    }

    SpatialEntitySnapshot goldenEntry();
    bool player_controls_round_trip_and_reject_pose_or_unbounded_axes()
    {
        const auto header = operation(value<SessionId>(1), value<SessionGeneration>(1)).header();
        const auto create = [&](PlayerMovementControls controls, std::optional<Position3> position = {},
                                LocomotionMode mode = LocomotionMode::Run) {
            return ReliableOperation::create(header, PlayerLocomotionInput(value<LocomotionInputTick>(1),
                value<LocomotionInputSequence>(1), LocomotionIntent(mode,
                    Turn32::fromValue(42), LinearVelocity3(0, 0, 0), position, {}, controls)));
        };
        const auto original = create({-1024, 1024, 0, Turn32::fromValue(123), true, 2, 0});
        if (!std::holds_alternative<ReliableOperation>(original)) return false;
        const auto decoded = decodeReliableOperation(encodeReliableOperation(std::get<ReliableOperation>(original)));
        const auto weaponDraw = create({0, 0, 0, Turn32::fromValue(0), false, 1, 0});
        if (!std::holds_alternative<ReliableOperation>(weaponDraw)) return false;
        const auto weaponDecoded = decodeReliableOperation(encodeReliableOperation(std::get<ReliableOperation>(weaponDraw)));
        for (std::uint8_t intent = 1; intent <= 5; ++intent)
        {
            const auto charged = create({0, 0, 0, Turn32::fromValue(0), false, 1, intent});
            if (!std::holds_alternative<ReliableOperation>(charged)) return false;
            const auto chargedDecoded = decodeReliableOperation(encodeReliableOperation(std::get<ReliableOperation>(charged)));
            if (!std::holds_alternative<ReliableOperation>(chargedDecoded)
                || std::get<ReliableOperation>(chargedDecoded) != std::get<ReliableOperation>(charged))
                return false;
        }
        const auto spatial = goldenEntry();
        const auto world = std::get<SpatialWorldView>(SpatialWorldView::create(std::span(&spatial, 1)));
        PlayerPhysicsBaseline physics{{1, 2, -3}, {4, 5, 6}, 7, 8, 9, true, false, true, 5, true, true};
        const LatestWinsSnapshot snapshot(LatestWinsSnapshotHeader(value<SessionId>(1), value<SessionGeneration>(1),
            spatial.playerId(), spatial.entityId(), value<CanonicalRevision>(1), value<CommandSequence>(1)), world, physics);
        const auto restored = decodeLatestWinsSnapshot(encodeLatestWinsSnapshot(snapshot));
        const auto controlFrame = encodeProtocolFrame(MessageClass::PlayerControlSample, MessageKind::ClientPlayerControls,
            encodeReliableOperation(std::get<ReliableOperation>(original)));
        if (!std::holds_alternative<std::vector<std::byte>>(controlFrame)
            || !std::holds_alternative<DecodedFrame>(decodeProtocolFrame(std::get<std::vector<std::byte>>(controlFrame)))) return false;
        physics.inertia[0] = std::numeric_limits<float>::infinity();
        const LatestWinsSnapshot invalid(snapshot.header(), world, physics);
        return std::holds_alternative<LatestWinsSnapshot>(restored) && std::get<LatestWinsSnapshot>(restored) == snapshot
            && std::holds_alternative<ExchangeDecodeError>(decodeLatestWinsSnapshot(encodeLatestWinsSnapshot(invalid)))
            && std::holds_alternative<ReliableOperation>(decoded)
            && std::get<ReliableOperation>(decoded) == std::get<ReliableOperation>(original)
            && std::holds_alternative<ReliableOperation>(weaponDecoded)
            && std::get<ReliableOperation>(weaponDecoded) == std::get<ReliableOperation>(weaponDraw)
            && std::holds_alternative<ExchangeDecodeError>(create({1025, 0, 0}))
            && std::holds_alternative<ExchangeDecodeError>(create({0, -1025, 0}))
            && std::holds_alternative<ExchangeDecodeError>(create({0, 0, 1025}))
            && std::holds_alternative<ExchangeDecodeError>(create({0, 0, 0, Turn32::fromValue(0), false, 3, 0}))
            && std::holds_alternative<ExchangeDecodeError>(create({0, 0, 0, Turn32::fromValue(0), false, 1, 6}))
            && std::holds_alternative<ExchangeDecodeError>(create({}, {}, LocomotionMode::Jump))
            && std::holds_alternative<ExchangeDecodeError>(create({}, Position3(1, 2, 3)));
    }

    bool canonical_locomotion_round_trips_without_snapshot_one_shots()
    {
        const auto session = value<SessionId>(1);
        const auto generation = value<SessionGeneration>(2);
        const std::array entries{ SpatialEntitySnapshot(value<ServerTick>(3), value<PlayerId>(4), value<EntityId>(5),
            value<AppearanceId>(6), value<EntityRevision>(7), value<AuthorityEpoch>(8),
            Transform(CellId::interior(value<CellSpaceId>(9)), Position3(10, 11, 12),
                Orientation3(Turn32::fromValue(13), Turn32::fromValue(14), Turn32::fromValue(15))),
            LinearVelocity3(16, 17, 18), LocomotionMode::Run) };
        auto view = std::get<SpatialWorldView>(SpatialWorldView::create(entries));
        const LatestWinsSnapshot source(LatestWinsSnapshotHeader(session, generation, entries[0].playerId(),
                                            entries[0].entityId(), value<CanonicalRevision>(3), std::nullopt),
            std::move(view));
        const auto decoded = decodeLatestWinsSnapshot(encodeLatestWinsSnapshot(source));
        const auto* value = std::get_if<LatestWinsSnapshot>(&decoded);
        return value && value->view().entries().size() == 1
            && value->view().entries().front().locomotionMode() == LocomotionMode::Run;
    }

    SpatialEntitySnapshot entry(
        std::uint64_t entityId, std::uint64_t tick = 8, LocomotionMode mode = LocomotionMode::Walk)
    {
        return SpatialEntitySnapshot(value<ServerTick>(tick), value<PlayerId>(entityId + 100),
            value<EntityId>(entityId), value<AppearanceId>(1), value<EntityRevision>(3), value<AuthorityEpoch>(2),
            Transform(CellId::exterior(value<CellSpaceId>(51), -2, 7), Position3(1000, -2000, 3000),
                Orientation3(Turn32::fromValue(11), Turn32::fromValue(12), Turn32::fromValue(13))),
            LinearVelocity3(14, 15, -16), mode);
    }

    SpatialEntitySnapshot goldenEntry()
    {
        return SpatialEntitySnapshot(*ServerTick::fromValue(0), value<PlayerId>(101), value<EntityId>(1),
            value<AppearanceId>(1), value<EntityRevision>(1), value<AuthorityEpoch>(1),
            Transform(CellId::interior(value<CellSpaceId>(1)), Position3(0, 0, 0),
                Orientation3(Turn32::fromValue(0), Turn32::fromValue(0), Turn32::fromValue(0))),
            LinearVelocity3(0, 0, 0));
    }

    SpatialWorldView view(std::span<const SpatialEntitySnapshot> entries)
    {
        return std::get<SpatialWorldView>(SpatialWorldView::create(entries));
    }

    LatestWinsSnapshot snapshot(SessionId sessionId, SessionGeneration generation, std::uint64_t tick,
        std::optional<std::uint64_t> acknowledgement, std::span<const SpatialEntitySnapshot> entries)
    {
        std::optional<CommandSequence> acknowledged;
        if (acknowledgement)
            acknowledged = value<CommandSequence>(*acknowledgement);
        const PlayerId targetPlayer = entries.empty() ? value<PlayerId>(1) : entries.front().playerId();
        const EntityId targetEntity = entries.empty() ? value<EntityId>(1) : entries.front().entityId();
        return LatestWinsSnapshot(
            LatestWinsSnapshotHeader(sessionId, generation, targetPlayer, targetEntity,
                value<CanonicalRevision>(tick), acknowledged), view(entries));
    }

    bool hasError(const auto& result, ExchangeDecodeErrorCode code)
    {
        const auto* failure = std::get_if<ExchangeDecodeError>(&result);
        return failure != nullptr && failure->code == code;
    }

    std::unique_ptr<ClientSessionStateMachine> establishedClient(
        ManualClock& clock, SessionGeneration generation, SessionId sessionId)
    {
        auto created = ClientSessionStateMachine::create(clock, timeoutPolicy(), generation);
        auto client = std::get<std::unique_ptr<ClientSessionStateMachine>>(std::move(created));
        client->handle(ClientEncryptedTransportReady{});
        const ClientHello clientHello = ClientHello::fromOffer(offer());
        auto negotiated = TES3MP::negotiateClientHello(clientHello, offer());
        client->handle(ClientServerHelloReceived{ std::get<ServerHello>(std::move(negotiated)) });
        client->handle(ClientAuthenticationSubmitted{});
        client->handle(ClientAuthenticationAccepted{});
        if (client->bindEstablishedSession(sessionId) != ClientSessionBindingResult::Bound)
            return nullptr;
        return client;
    }

    bool values_are_typed_bounded_and_not_default_constructible()
    {
        static_assert(!std::is_default_constructible_v<PlayerMotionIntent>);
        static_assert(!std::is_default_constructible_v<ReliableOperation>);
        static_assert(!std::is_default_constructible_v<SpatialWorldView>);
        static_assert(!std::is_default_constructible_v<LatestWinsSnapshot>);
        static_assert(!std::is_default_constructible_v<ReliableObservationBatch>);
        static_assert(!std::is_default_constructible_v<ReliableInterestBaseline>);
        const auto missing = ReliableOperation::create(
            ReliableOperationHeader(ClientCommandHeader(value<SessionId>(1), SessionGeneration::initial(),
                                        CommandSequence::initial(), value<CommandId>(1), CanonicalRevision::initial()),
                std::nullopt),
            PlayerMotionIntent(LinearVelocity3(0, 0, 0)));
        return MaximumSpatialWorldViewEntries == 256
            && hasError(missing, ExchangeDecodeErrorCode::MissingEntityPrecondition);
    }

    bool reliable_observation_batch_is_distinct_bounded_and_owned()
    {
        const std::array changes{ ObservationChange{ value<PlayerId>(101), value<EntityId>(1), ObservationChangeKind::Enter },
            ObservationChange{ value<PlayerId>(102), value<EntityId>(2), ObservationChangeKind::Leave } };
        const auto created = ReliableObservationBatch::create(value<SessionId>(21), value<SessionGeneration>(2),
            value<CanonicalRevision>(9), changes);
        const auto* original = std::get_if<ReliableObservationBatch>(&created);
        if (original == nullptr) return false;
        auto bytes = encodeReliableObservationBatch(*original);
        auto decoded = decodeReliableObservationBatch(bytes);
        std::fill(bytes.begin(), bytes.end(), std::byte{ 0 });
        const auto* owned = std::get_if<ReliableObservationBatch>(&decoded);
        std::vector<ObservationChange> oversized(MaximumObservationChanges + 1,
            ObservationChange{ value<PlayerId>(101), value<EntityId>(1), ObservationChangeKind::Enter });
        const std::array duplicate{ changes[0], changes[0] };
        const std::array unsorted{ changes[1], changes[0] };
        const std::array invalid{ ObservationChange{ value<PlayerId>(101), value<EntityId>(1),
            static_cast<ObservationChangeKind>(255) } };
        const auto descriptor = messageDescriptor(MessageKind::ReliableObservationBatch);
        return owned != nullptr && *owned == *original
            && hasError(ReliableObservationBatch::create(value<SessionId>(21), value<SessionGeneration>(2),
                value<CanonicalRevision>(9), oversized), ExchangeDecodeErrorCode::TooManyObservationChanges)
            && hasError(ReliableObservationBatch::create(value<SessionId>(21), value<SessionGeneration>(2),
                value<CanonicalRevision>(9), duplicate), ExchangeDecodeErrorCode::ObservationChangesNotStrictlySorted)
            && hasError(ReliableObservationBatch::create(value<SessionId>(21), value<SessionGeneration>(2),
                value<CanonicalRevision>(9), unsorted), ExchangeDecodeErrorCode::ObservationChangesNotStrictlySorted)
            && hasError(ReliableObservationBatch::create(value<SessionId>(21), value<SessionGeneration>(2),
                value<CanonicalRevision>(9), invalid), ExchangeDecodeErrorCode::InvalidObservationChangeKind)
            && descriptor && descriptor->messageClass == MessageClass::ReliableOperation
            && std::holds_alternative<ExchangeDecodeError>(decodeReliableOperation(encodeReliableObservationBatch(*original)));
    }

    bool interest_baseline_resync_and_cell_catalog_are_bounded_owned_values()
    {
        const std::array members{ InterestMember{ value<PlayerId>(101), value<EntityId>(1) },
            InterestMember{ value<PlayerId>(102), value<EntityId>(2) } };
        const auto baseline = ReliableInterestBaseline::create(value<SessionId>(21), value<SessionGeneration>(2),
            value<CanonicalRevision>(9), value<CanonicalStateVersion>(7), value<ServerTick>(8), members);
        const auto* original = std::get_if<ReliableInterestBaseline>(&baseline);
        if (!original) return false;
        auto baselineBytes = encodeReliableInterestBaseline(*original);
        auto decodedBaseline = decodeReliableInterestBaseline(baselineBytes);
        std::fill(baselineBytes.begin(), baselineBytes.end(), std::byte{});
        const auto* owned = std::get_if<ReliableInterestBaseline>(&decodedBaseline);
        const SessionResyncRequest request(value<SessionId>(21), value<SessionGeneration>(2),
            ResyncReason::LocalFeedGap, value<CanonicalStateVersion>(7));
        const auto decodedRequest = decodeSessionResyncRequest(encodeSessionResyncRequest(request));
        const std::array duplicateEntity{ members[0],
            InterestMember{ value<PlayerId>(102), value<EntityId>(2) },
            InterestMember{ value<PlayerId>(103), value<EntityId>(1) } };
        const auto spaces = parseCellSpaceDeclarations("exterior:8;interior:7");
        const auto cells = parseContentCells("exterior:8:-1:2;interior:7");
        const auto movement = parseMovementProfile("sneak:1024;walk:2048;run:8192;jump:3072");
        const auto manifest = spaces && cells && movement ? ContentManifest::create(
            testContentManifestId(), *spaces, *cells, value<AppearanceId>(1), *movement) : std::nullopt;
        const bool result = owned && *owned == *original
            && std::get_if<SessionResyncRequest>(&decodedRequest)
            && *std::get_if<SessionResyncRequest>(&decodedRequest) == request
            && hasError(ReliableInterestBaseline::create(value<SessionId>(21), value<SessionGeneration>(2),
                value<CanonicalRevision>(9), value<CanonicalStateVersion>(7), value<ServerTick>(8), duplicateEntity),
                ExchangeDecodeErrorCode::InterestMembersNotStrictlySorted)
            && hasError(SessionResyncRequest::create(value<SessionId>(21), value<SessionGeneration>(2),
                static_cast<ResyncReason>(255), value<CanonicalStateVersion>(7)),
                ExchangeDecodeErrorCode::InvalidResyncReason)
            && messageDescriptor(MessageKind::ReliableInterestBaseline)->messageClass
                == MessageClass::ReliableOperation
            && messageDescriptor(MessageKind::SessionResyncRequest)->messageClass == MessageClass::SessionControl
            && manifest && manifest->contains(CellId::interior(value<CellSpaceId>(7)))
            && manifest->movementProfile().speed(LocomotionMode::Walk) == 2048
            && !parseMovementProfile("sneak:2048;walk:1024;run:8192;jump:3072")
            && !parseMovementProfile("sneak:1024;walk:2048;run:65537;jump:3072")
            && !parseMovementProfile("walk:2048;sneak:1024;run:8192;jump:3072")
            && manifest->contains(CellId::exterior(value<CellSpaceId>(8), -1, 2))
            && !manifest->contains(CellId::exterior(value<CellSpaceId>(8), 0, 0));
        return result;
    }

    bool operation_and_snapshot_round_trip_as_owned_values()
    {
        const auto sessionId = value<SessionId>(21);
        const auto generation = value<SessionGeneration>(2);
        const auto originalOperation = operation(sessionId, generation);
        const std::array entries{ entry(41), entry(42) };
        const auto originalSnapshot = snapshot(sessionId, generation, 9, 1, entries);
        auto operationBytes = encodeReliableOperation(originalOperation);
        auto snapshotBytes = encodeLatestWinsSnapshot(originalSnapshot);
        auto decodedOperation = decodeReliableOperation(operationBytes);
        auto decodedSnapshot = decodeLatestWinsSnapshot(snapshotBytes);
        std::fill(operationBytes.begin(), operationBytes.end(), std::byte{ 0 });
        std::fill(snapshotBytes.begin(), snapshotBytes.end(), std::byte{ 0 });
        const auto* ownedOperation = std::get_if<ReliableOperation>(&decodedOperation);
        const auto* ownedSnapshot = std::get_if<LatestWinsSnapshot>(&decodedSnapshot);
        return ownedOperation != nullptr && *ownedOperation == originalOperation && ownedSnapshot != nullptr
            && *ownedSnapshot == originalSnapshot;
    }

    bool cell_transitions_round_trip_as_typed_owned_values()
    {
        const ReliableOperationHeader header(
            ClientCommandHeader(value<SessionId>(21), value<SessionGeneration>(2), value<CommandSequence>(2),
                value<CommandId>(32), value<CanonicalRevision>(5)),
            EntityPrecondition(value<EntityId>(41), value<EntityRevision>(3), value<AuthorityEpoch>(2)));
        const std::array cells{ CellId::interior(value<CellSpaceId>(7)),
            CellId::exterior(value<CellSpaceId>(8), 0, 0) };
        for (const auto& cell : cells)
        {
            const auto created = ReliableOperation::create(header, CellTransition(cell));
            const auto* original = std::get_if<ReliableOperation>(&created);
            if (original == nullptr) return false;
            const auto decoded = decodeReliableOperation(encodeReliableOperation(*original));
            const auto* roundTripped = std::get_if<ReliableOperation>(&decoded);
            if (roundTripped == nullptr || *roundTripped != *original
                || std::get_if<CellTransition>(&roundTripped->body()) == nullptr)
                return false;
        }
        return true;
    }

    bool wait_rest_requests_are_typed_bounded_and_round_trip()
    {
        const ReliableOperationHeader header(
            ClientCommandHeader(value<SessionId>(21), value<SessionGeneration>(2), value<CommandSequence>(2),
                value<CommandId>(32), value<CanonicalRevision>(5)),
            EntityPrecondition(value<EntityId>(41), value<EntityRevision>(3), value<AuthorityEpoch>(2)));
        for (const auto mode : { WaitRestMode::Wait, WaitRestMode::Rest })
        {
            auto request = WaitRestRequest::create(MaximumWaitRestHours, mode);
            const auto* typed = std::get_if<WaitRestRequest>(&request);
            if (!typed)
                return false;
            auto operation = ReliableOperation::create(header, *typed);
            const auto* original = std::get_if<ReliableOperation>(&operation);
            if (!original)
                return false;
            const auto decoded = decodeReliableOperation(encodeReliableOperation(*original));
            const auto* roundTripped = std::get_if<ReliableOperation>(&decoded);
            if (!roundTripped || *roundTripped != *original)
                return false;
        }
        return hasError(WaitRestRequest::create(0, WaitRestMode::Wait),
                   ExchangeDecodeErrorCode::InvalidWaitRestHours)
            && hasError(WaitRestRequest::create(MaximumWaitRestHours + 1, WaitRestMode::Rest),
                ExchangeDecodeErrorCode::InvalidWaitRestHours)
            && hasError(WaitRestRequest::create(1, static_cast<WaitRestMode>(0)),
                ExchangeDecodeErrorCode::InvalidWaitRestMode);
    }

    bool player_respawn_requests_are_bounded_and_round_trip()
    {
        const auto header = operation(value<SessionId>(1), SessionGeneration::initial()).header();
        for (const auto life : {uint64_t(1), uint64_t(UINT32_MAX)})
        {
            auto created = ReliableOperation::create(header, PlayerRespawnRequest{life});
            const auto* request = std::get_if<ReliableOperation>(&created);
            if (!request || decodeReliableOperation(encodeReliableOperation(*request)) != created) return false;
        }
        namespace S = TES3MP::Protocol::Schema::Reliable;
        for (const auto life : {uint64_t(0), uint64_t(UINT32_MAX) + 1, UINT64_MAX})
        {
            flatbuffers::FlatBufferBuilder builder;
            const auto command = S::CreateClientCommandHeader(builder, 1, 1, 1, 1, 1);
            const auto entity = S::CreateEntityPrecondition(builder, 1, 1, 1);
            const auto request = S::CreatePlayerRespawnRequest(builder, life);
            const auto root = S::CreateReliableOperation(builder, command, entity,
                S::ReliableOperationBody::PlayerRespawnRequest, request.Union());
            S::FinishSizePrefixedReliableOperationBuffer(builder, root);
            if (!hasError(decodeReliableOperation({reinterpret_cast<const std::byte*>(builder.GetBufferPointer()),
                    builder.GetSize()}), ExchangeDecodeErrorCode::InvalidStrongValue)) return false;
        }
        return hasError(ReliableOperation::create(header, PlayerRespawnRequest{0}), ExchangeDecodeErrorCode::InvalidStrongValue)
            && hasError(ReliableOperation::create(header, PlayerRespawnRequest{uint64_t(UINT32_MAX) + 1}),
                ExchangeDecodeErrorCode::InvalidStrongValue);
    }

    bool deterministic_exchange_properties_round_trip()
    {
        const auto sessionId = value<SessionId>(1);
        const auto generation = SessionGeneration::initial();
        constexpr std::array signedSamples{ std::numeric_limits<std::int64_t>::min(), std::int64_t{ -1 },
            std::int64_t{ 0 }, std::int64_t{ 1 }, std::numeric_limits<std::int64_t>::max() };
        for (std::size_t index = 0; index < signedSamples.size(); ++index)
        {
            const auto raw = static_cast<std::uint64_t>(index + 1);
            const ReliableOperationHeader header(ClientCommandHeader(sessionId, generation, value<CommandSequence>(raw),
                                                     value<CommandId>(raw), *CanonicalRevision::fromValue(raw - 1)),
                EntityPrecondition(value<EntityId>(raw), value<EntityRevision>(raw), value<AuthorityEpoch>(raw)));
            const auto created = ReliableOperation::create(header,
                PlayerMotionIntent(
                    LinearVelocity3(signedSamples[index], signedSamples[(index + 1) % signedSamples.size()],
                        signedSamples[(index + 2) % signedSamples.size()])));
            const auto* original = std::get_if<ReliableOperation>(&created);
            if (original == nullptr)
                return false;
            const auto decoded = decodeReliableOperation(encodeReliableOperation(*original));
            const auto* roundTripped = std::get_if<ReliableOperation>(&decoded);
            if (roundTripped == nullptr || *roundTripped != *original)
                return false;
        }

        constexpr std::array entryCounts{ std::size_t{ 0 }, std::size_t{ 1 }, std::size_t{ 2 },
            MaximumSpatialWorldViewEntries };
        for (const auto count : entryCounts)
        {
            std::vector<SpatialEntitySnapshot> entries;
            entries.reserve(count);
            for (std::size_t index = 0; index < count; ++index)
            {
                const auto raw = static_cast<std::uint64_t>(index + 1);
                const auto signedValue = signedSamples[index % signedSamples.size()];
                const auto nextSignedValue = signedSamples[(index + 1) % signedSamples.size()];
                const auto lastSignedValue = signedSamples[(index + 2) % signedSamples.size()];
                const auto cell = index % 2 == 0
                    ? CellId::interior(value<CellSpaceId>(raw))
                    : CellId::exterior(
                          value<CellSpaceId>(raw), static_cast<std::int32_t>(index), -static_cast<std::int32_t>(index));
                entries.emplace_back(*ServerTick::fromValue(raw - 1), value<PlayerId>(raw), value<EntityId>(raw),
                    value<AppearanceId>(raw), value<EntityRevision>(raw),
                    value<AuthorityEpoch>(raw),
                    Transform(cell, Position3(signedValue, nextSignedValue, lastSignedValue),
                        Orientation3(Turn32::fromValue(static_cast<std::uint32_t>(index)),
                            Turn32::fromValue(static_cast<std::uint32_t>(index + 1)),
                            Turn32::fromValue(
                                std::numeric_limits<std::uint32_t>::max() - static_cast<std::uint32_t>(index)))),
                    LinearVelocity3(lastSignedValue, signedValue, nextSignedValue));
            }
            const auto createdView = SpatialWorldView::create(entries);
            const auto* originalView = std::get_if<SpatialWorldView>(&createdView);
            if (originalView == nullptr)
                return false;
            std::optional<CommandSequence> acknowledgement;
            if (count != 0)
                acknowledgement = value<CommandSequence>(count);
            const LatestWinsSnapshot original(
                LatestWinsSnapshotHeader(
                    sessionId, generation, value<PlayerId>(1), value<EntityId>(1),
                    *CanonicalRevision::fromValue(static_cast<std::uint64_t>(count)), acknowledgement),
                *originalView);
            const auto decoded = decodeLatestWinsSnapshot(encodeLatestWinsSnapshot(original));
            const auto* roundTripped = std::get_if<LatestWinsSnapshot>(&decoded);
            if (roundTripped == nullptr || *roundTripped != original)
                return false;
        }
        return true;
    }

    bool view_bounds_ordering_and_payload_budget_are_enforced()
    {
        const auto sessionId = value<SessionId>(21);
        const auto generation = value<SessionGeneration>(2);
        const auto empty = SpatialWorldView::create({});
        std::vector<SpatialEntitySnapshot> maximum;
        maximum.reserve(MaximumSpatialWorldViewEntries + 1);
        for (std::size_t index = 0; index < MaximumSpatialWorldViewEntries + 1; ++index)
            maximum.push_back(entry(index + 1, 8, LocomotionMode::Run));
        const auto accepted = SpatialWorldView::create(std::span(maximum).first(MaximumSpatialWorldViewEntries));
        const auto oversized = SpatialWorldView::create(maximum);
        const std::array duplicate{ entry(1), entry(1) };
        const std::array unsorted{ entry(2), entry(1) };
        const std::array invalidMode{ SpatialEntitySnapshot(value<ServerTick>(8), value<PlayerId>(101),
            value<EntityId>(1), value<AppearanceId>(1), value<EntityRevision>(3), value<AuthorityEpoch>(2),
            entry(1).transform(), LinearVelocity3(0, 0, 0), static_cast<LocomotionMode>(255)) };
        if (!std::holds_alternative<SpatialWorldView>(empty) || !std::holds_alternative<SpatialWorldView>(accepted)
            || !hasError(oversized, ExchangeDecodeErrorCode::TooManySnapshotEntries)
            || !hasError(SpatialWorldView::create(invalidMode), ExchangeDecodeErrorCode::InvalidLocomotionMode)
            || !hasError(SpatialWorldView::create(duplicate), ExchangeDecodeErrorCode::SnapshotEntriesNotStrictlySorted)
            || !hasError(SpatialWorldView::create(unsorted), ExchangeDecodeErrorCode::SnapshotEntriesNotStrictlySorted))
            return false;
        const LatestWinsSnapshot maximumSnapshot(
            LatestWinsSnapshotHeader(sessionId, generation, value<PlayerId>(101), value<EntityId>(1),
                value<CanonicalRevision>(9), std::nullopt),
            std::get<SpatialWorldView>(std::move(accepted)));
        return encodeLatestWinsSnapshot(maximumSnapshot).size() <= LatestWinsSnapshotMaximumPayloadBytes;
    }

    bool every_truncation_identifier_and_trailing_byte_fail_without_partial_value()
    {
        const auto sessionId = value<SessionId>(21);
        const auto generation = value<SessionGeneration>(2);
        const std::array entries{ entry(41) };
        const std::array payloads{ encodeReliableOperation(operation(sessionId, generation)),
            encodeLatestWinsSnapshot(snapshot(sessionId, generation, 9, std::nullopt, entries)) };
        for (std::size_t payloadIndex = 0; payloadIndex < payloads.size(); ++payloadIndex)
        {
            const auto fails = [payloadIndex](std::span<const std::byte> bytes) {
                return payloadIndex == 0 ? std::holds_alternative<ExchangeDecodeError>(decodeReliableOperation(bytes))
                                         : std::holds_alternative<ExchangeDecodeError>(decodeLatestWinsSnapshot(bytes));
            };
            for (std::size_t size = 0; size < payloads[payloadIndex].size(); ++size)
            {
                if (!fails(std::span(payloads[payloadIndex]).first(size)))
                    return false;
            }
            auto wrongIdentifier = payloads[payloadIndex];
            wrongIdentifier[8] ^= std::byte{ 0xff };
            if (!fails(wrongIdentifier))
                return false;
            auto trailing = payloads[payloadIndex];
            trailing.push_back(std::byte{ 0 });
            if (!fails(trailing))
                return false;
        }
        return true;
    }

    bool closed_body_and_strong_value_mutations_fail_semantically()
    {
        const auto sessionId = value<SessionId>(21);
        const auto generation = value<SessionGeneration>(2);
        const std::array entries{ entry(41) };
        auto reliable = encodeReliableOperation(operation(sessionId, generation));
        auto latestWins = encodeLatestWinsSnapshot(snapshot(sessionId, generation, 9, 1, entries));
        if (reliable.size() != 184 || latestWins.size() != 280)
            return false;

        auto unknownReliableBody = reliable;
        unknownReliableBody[31] = std::byte{ 5 };
        auto unknownSnapshotBody = latestWins;
        unknownSnapshotBody[31] = std::byte{ 2 };

        const std::array playerPattern{ std::byte{ 141 }, std::byte{ 0 }, std::byte{ 0 }, std::byte{ 0 }, std::byte{ 0 },
            std::byte{ 0 }, std::byte{ 0 }, std::byte{ 0 } };
        const auto playerPosition
            = std::search(latestWins.begin(), latestWins.end(), playerPattern.begin(), playerPattern.end());
        if (playerPosition == latestWins.end())
            return false;
        std::fill(playerPosition, playerPosition + playerPattern.size(), std::byte{ 0 });

        const auto reliableResult = decodeReliableOperation(unknownReliableBody);
        const auto snapshotBodyResult = decodeLatestWinsSnapshot(unknownSnapshotBody);
        const auto strongValueResult = decodeLatestWinsSnapshot(latestWins);
        const bool reliableFailed = hasError(reliableResult, ExchangeDecodeErrorCode::UnknownBody);
        const bool snapshotBodyFailed = hasError(snapshotBodyResult, ExchangeDecodeErrorCode::UnknownBody)
            || hasError(snapshotBodyResult, ExchangeDecodeErrorCode::VerificationFailed);
        const bool strongValueFailed = hasError(strongValueResult, ExchangeDecodeErrorCode::InvalidStrongValue);
        return reliableFailed && snapshotBodyFailed && strongValueFailed;
    }

    bool every_single_bit_mutation_is_rejected_or_normalizes_to_an_owned_value()
    {
        const auto sessionId = value<SessionId>(21);
        const auto generation = value<SessionGeneration>(2);
        const std::array entries{ entry(41) };
        const std::array payloads{ encodeReliableOperation(operation(sessionId, generation)),
            encodeLatestWinsSnapshot(snapshot(sessionId, generation, 9, 1, entries)) };
        for (std::size_t payloadIndex = 0; payloadIndex < payloads.size(); ++payloadIndex)
        {
            for (std::size_t index = 0; index < payloads[payloadIndex].size(); ++index)
            {
                for (unsigned bit = 0; bit < 8; ++bit)
                {
                    auto mutated = payloads[payloadIndex];
                    mutated[index] ^= static_cast<std::byte>(1u << bit);
                    if (payloadIndex == 0)
                    {
                        const auto decoded = decodeReliableOperation(mutated);
                        if (const auto* current = std::get_if<ReliableOperation>(&decoded))
                        {
                            const auto normalized = decodeReliableOperation(encodeReliableOperation(*current));
                            const auto* value = std::get_if<ReliableOperation>(&normalized);
                            if (value == nullptr || *value != *current)
                            {
                                std::cerr << "reliable bit mutation failed to normalize at byte " << index
                                          << " bit " << bit << '\n';
                                return false;
                            }
                        }
                    }
                    else
                    {
                        const auto decoded = decodeLatestWinsSnapshot(mutated);
                        if (const auto* current = std::get_if<LatestWinsSnapshot>(&decoded))
                        {
                            const auto normalized = decodeLatestWinsSnapshot(encodeLatestWinsSnapshot(*current));
                            const auto* value = std::get_if<LatestWinsSnapshot>(&normalized);
                            if (value == nullptr || *value != *current)
                            {
                                std::cerr << "snapshot bit mutation failed to normalize at byte " << index
                                          << " bit " << bit << '\n';
                                if (const auto* failure = std::get_if<ExchangeDecodeError>(&normalized))
                                    std::cerr << "normalized decode error stage "
                                              << static_cast<unsigned>(failure->stage) << " code "
                                              << static_cast<unsigned>(failure->code) << '\n';
                                return false;
                            }
                        }
                    }
                }
            }
        }
        return true;
    }

    bool unaligned_struct_vector_is_copied_before_typed_access()
    {
        constexpr std::array<std::uint8_t, 96> payload{ 0x5c, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00,
            0x54, 0x33, 0x49, 0x42, 0x08, 0x00, 0x0c, 0x00, 0x04, 0x00, 0x08, 0x00, 0x08, 0x00, 0x00, 0x00,
            0x1c, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0e, 0x00,
            0x2c, 0x00, 0x04, 0x00, 0x0c, 0x00, 0x14, 0x00, 0x1c, 0x00, 0x24, 0x00, 0x0e, 0x00, 0x00, 0x00,
            0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
        const auto decoded = decodeReliableInterestBaseline(std::as_bytes(std::span(payload)));
        const auto* value = std::get_if<ReliableInterestBaseline>(&decoded);
        return value != nullptr
            && decodeReliableInterestBaseline(encodeReliableInterestBaseline(*value)) == decoded;
    }

    bool client_snapshot_guard_is_atomic_and_monotonic()
    {
        ManualClock clock(MonotonicInstant::fromNanoseconds(0));
        const auto sessionId = value<SessionId>(21);
        const auto generation = value<SessionGeneration>(2);
        auto client = establishedClient(clock, generation, sessionId);
        if (!client)
            return false;
        const std::array firstEntries{ entry(41, 8) };
        const auto first = snapshot(sessionId, generation, 9, 2, firstEntries);
        if (client->receiveLatestWinsSnapshot(first) != LatestWinsSnapshotReceiveResult::Applied)
            return false;
        const std::array members{ InterestMember{ firstEntries[0].playerId(), firstEntries[0].entityId() } };
        auto baseline = ReliableInterestBaseline::create(sessionId, generation, value<CanonicalRevision>(9),
            value<CanonicalStateVersion>(9), value<ServerTick>(9), members);
        if (client->interestBaselineComplete()
            || client->receiveReliableInterestBaseline(std::get<ReliableInterestBaseline>(std::move(baseline)))
                != ReliableInterestBaselineReceiveResult::Applied
            || !client->interestBaselineComplete())
            return false;
        const auto confirmed = *client->confirmedSnapshot();
        if (client->receiveLatestWinsSnapshot(first) != LatestWinsSnapshotReceiveResult::IdenticalDuplicate)
            return false;

        const std::array changedEntries{ entry(41, 9) };
        const auto contradictory = snapshot(sessionId, generation, 9, 2, changedEntries);
        const auto stale = snapshot(sessionId, generation, 8, 2, firstEntries);
        const auto regressingAck = snapshot(sessionId, generation, 10, 1, firstEntries);
        const auto wrongSession = snapshot(value<SessionId>(22), generation, 10, 2, firstEntries);
        const auto wrongGeneration = snapshot(sessionId, value<SessionGeneration>(3), 10, 2, firstEntries);
        const LatestWinsSnapshot missingBinding(
            LatestWinsSnapshotHeader(sessionId, generation, value<PlayerId>(999), value<EntityId>(999),
                value<CanonicalRevision>(10), value<CommandSequence>(2)),
            view(firstEntries));
        const std::array changedBindingEntries{ entry(42, 9) };
        const auto changedBinding = snapshot(sessionId, generation, 10, 2, std::span(changedBindingEntries));
        return client->receiveLatestWinsSnapshot(contradictory)
            == LatestWinsSnapshotReceiveResult::ContradictorySameTick
            && client->receiveLatestWinsSnapshot(stale) == LatestWinsSnapshotReceiveResult::StaleTick
            && client->receiveLatestWinsSnapshot(regressingAck)
            == LatestWinsSnapshotReceiveResult::RegressingAcknowledgement
            && client->receiveLatestWinsSnapshot(wrongSession) == LatestWinsSnapshotReceiveResult::SessionMismatch
            && client->receiveLatestWinsSnapshot(wrongGeneration) == LatestWinsSnapshotReceiveResult::GenerationMismatch
            && client->receiveLatestWinsSnapshot(missingBinding)
            == LatestWinsSnapshotReceiveResult::TargetBindingMissing
            && client->receiveLatestWinsSnapshot(changedBinding)
            == LatestWinsSnapshotReceiveResult::TargetBindingMismatch
            && *client->confirmedSnapshot() == confirmed;
    }

    bool fake_peer_negotiates_authenticates_and_exchanges_framed_state_in_memory()
    {
        const auto sessionId = value<SessionId>(21);
        const auto generation = value<SessionGeneration>(2);
        auto created = Phase4InMemoryPeer::create(sessionId, generation, value<PrincipalId>(71));
        auto* peer = std::get_if<std::unique_ptr<Phase4InMemoryPeer>>(&created);
        if (peer == nullptr)
            return false;
        const std::array entries{ entry(41), entry(42) };
        const auto sentOperation = operation(sessionId, generation);
        const auto sentSnapshot = snapshot(sessionId, generation, 9, 1, entries);
        if ((*peer)->exchange(sentOperation, sentSnapshot) != Phase4PeerError::None)
            return false;
        constexpr std::array expectedTrace{ Phase4PeerTraceStep::ClientHelloSent,
            Phase4PeerTraceStep::ServerHelloAccepted, Phase4PeerTraceStep::AuthenticationSucceeded,
            Phase4PeerTraceStep::SessionBound, Phase4PeerTraceStep::ReliableOperationDelivered,
            Phase4PeerTraceStep::LatestWinsSnapshotApplied };
        return std::ranges::equal((*peer)->trace(), expectedTrace) && (*peer)->deliveredOperation()
            && *(*peer)->deliveredOperation() == sentOperation && (*peer)->confirmedSnapshot()
            && *(*peer)->confirmedSnapshot() == sentSnapshot;
    }

    bool old_generation_operation_is_not_delivered()
    {
        const auto sessionId = value<SessionId>(21);
        const auto generation = value<SessionGeneration>(2);
        auto created = Phase4InMemoryPeer::create(sessionId, generation, value<PrincipalId>(71));
        auto* peer = std::get_if<std::unique_ptr<Phase4InMemoryPeer>>(&created);
        if (peer == nullptr)
            return false;
        const std::array entries{ entry(41) };
        const auto result = (*peer)->exchange(operation(sessionId, value<SessionGeneration>(3)),
            snapshot(sessionId, generation, 9, std::nullopt, entries));
        return result == Phase4PeerError::ProtocolFailure && !(*peer)->deliveredOperation()
            && (*peer)->trace().size() == 4;
    }

    bool two_sessions_may_receive_different_views_of_one_canonical_tick()
    {
        const auto generation = value<SessionGeneration>(2);
        const auto firstSession = value<SessionId>(21);
        const auto secondSession = value<SessionId>(22);
        auto firstCreated = Phase4InMemoryPeer::create(firstSession, generation, value<PrincipalId>(71));
        auto secondCreated = Phase4InMemoryPeer::create(secondSession, generation, value<PrincipalId>(72));
        auto* first = std::get_if<std::unique_ptr<Phase4InMemoryPeer>>(&firstCreated);
        auto* second = std::get_if<std::unique_ptr<Phase4InMemoryPeer>>(&secondCreated);
        if (first == nullptr || second == nullptr)
            return false;
        const std::array firstView{ entry(41) };
        const std::array secondView{ entry(41), entry(42) };
        return (*first)->exchange(
                   operation(firstSession, generation), snapshot(firstSession, generation, 9, std::nullopt, firstView))
            == Phase4PeerError::None
            && (*second)->exchange(operation(secondSession, generation),
                   snapshot(secondSession, generation, 9, std::nullopt, secondView))
            == Phase4PeerError::None
            && (*first)->confirmedSnapshot()->view().entries().size() == 1
            && (*second)->confirmedSnapshot()->view().entries().size() == 2;
    }

    std::uint64_t fnv1a(std::span<const std::byte> bytes)
    {
        std::uint64_t result = 14695981039346656037ull;
        for (const auto byte : bytes)
        {
            result ^= std::to_integer<std::uint8_t>(byte);
            result *= 1099511628211ull;
        }
        return result;
    }

    bool complete_roots_have_exact_golden_payloads()
    {
        const auto sessionId = value<SessionId>(21);
        const auto generation = value<SessionGeneration>(2);
        const std::array entries{ goldenEntry() };
        const auto reliable = encodeReliableOperation(operation(sessionId, generation));
        const auto latestWins = encodeLatestWinsSnapshot(snapshot(sessionId, generation, 9, 1, entries));
        return reliable.size() == 184 && fnv1a(reliable) == 0x1ad648997dba1cecull
            && latestWins.size() == 280 && fnv1a(latestWins) == 0x9ec2baecbde16577ull;
    }

    void printBytes(std::span<const std::byte> bytes)
    {
        for (std::size_t index = 0; index < bytes.size(); ++index)
        {
            if (index != 0)
                std::cout << ',';
            std::cout << static_cast<unsigned>(std::to_integer<std::uint8_t>(bytes[index]));
        }
        std::cout << '\n';
    }

    bool writeFile(const std::filesystem::path& path, std::span<const std::byte> value)
    {
        std::ofstream stream(path, std::ios::binary | std::ios::trunc);
        stream.write(reinterpret_cast<const char*>(value.data()), static_cast<std::streamsize>(value.size()));
        return stream.good();
    }

    bool writeCorpus(const std::filesystem::path& directory)
    {
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (error)
            return false;
        const auto sessionId = value<SessionId>(21);
        const auto generation = value<SessionGeneration>(2);
        const std::array<SpatialEntitySnapshot, 0> entries{};
        const auto reliable = encodeReliableOperation(operation(sessionId, generation));
        const auto latestWins = encodeLatestWinsSnapshot(snapshot(sessionId, generation, 9, 1, entries));
        const std::array<ObservationChange, 0> changes{};
        const auto observations = std::get<ReliableObservationBatch>(ReliableObservationBatch::create(
            sessionId, generation, value<CanonicalRevision>(9), changes));
        const std::array<InterestMember, 0> members{};
        const auto baseline = std::get<ReliableInterestBaseline>(ReliableInterestBaseline::create(sessionId,
            generation, value<CanonicalRevision>(9), value<CanonicalStateVersion>(9), value<ServerTick>(9), members));
        const SessionResyncRequest resync(sessionId, generation, ResyncReason::LocalFeedGap,
            value<CanonicalStateVersion>(9));
        return writeFile(directory / "valid-reliable-operation", reliable)
            && writeFile(directory / "valid-latest-wins-snapshot", latestWins)
            && writeFile(directory / "valid-reliable-observation-batch", encodeReliableObservationBatch(observations))
            && writeFile(directory / "valid-reliable-interest-baseline", encodeReliableInterestBaseline(baseline))
            && writeFile(directory / "valid-session-resync-request", encodeSessionResyncRequest(resync));
    }

    std::optional<std::vector<std::byte>> readFile(const std::filesystem::path& path)
    {
        std::error_code error;
        const auto size = std::filesystem::file_size(path, error);
        if (error)
            return std::nullopt;
        std::vector<std::byte> value(static_cast<std::size_t>(size));
        std::ifstream stream(path, std::ios::binary);
        stream.read(reinterpret_cast<char*>(value.data()), static_cast<std::streamsize>(value.size()));
        if (!stream || stream.peek() != std::ifstream::traits_type::eof())
            return std::nullopt;
        return value;
    }

    bool verifyCorpus(const std::filesystem::path& directory)
    {
        const auto sessionId = value<SessionId>(21);
        const auto generation = value<SessionGeneration>(2);
        const std::array<SpatialEntitySnapshot, 0> entries{};
        const auto reliable = readFile(directory / "valid-reliable-operation");
        const auto latestWins = readFile(directory / "valid-latest-wins-snapshot");
        const auto observations = readFile(directory / "valid-reliable-observation-batch");
        const auto baseline = readFile(directory / "valid-reliable-interest-baseline");
        const auto resync = readFile(directory / "valid-session-resync-request");
        return reliable && *reliable == encodeReliableOperation(operation(sessionId, generation))
            && std::holds_alternative<ReliableOperation>(decodeReliableOperation(*reliable)) && latestWins
            && *latestWins == encodeLatestWinsSnapshot(snapshot(sessionId, generation, 9, 1, entries))
            && std::holds_alternative<LatestWinsSnapshot>(decodeLatestWinsSnapshot(*latestWins))
            && observations && std::holds_alternative<ReliableObservationBatch>(decodeReliableObservationBatch(*observations))
            && baseline && std::holds_alternative<ReliableInterestBaseline>(decodeReliableInterestBaseline(*baseline))
            && resync && std::holds_alternative<SessionResyncRequest>(decodeSessionResyncRequest(*resync));
    }
}

int main(int argc, char** argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "player-controls")
        return player_controls_round_trip_and_reject_pose_or_unbounded_axes() ? 0 : 1;
    if (argc == 2 && std::string_view(argv[1]) == "player-respawn")
        return player_respawn_requests_are_bounded_and_round_trip() ? 0 : 1;
    if (argc == 2 && std::string_view(argv[1]) == "--print-golden")
    {
        const auto sessionId = value<SessionId>(21);
        const auto generation = value<SessionGeneration>(2);
        const std::array entries{ goldenEntry() };
        printBytes(encodeReliableOperation(operation(sessionId, generation)));
        printBytes(encodeLatestWinsSnapshot(snapshot(sessionId, generation, 9, 1, entries)));
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--write-corpus")
        return writeCorpus(argv[2]) ? 0 : 1;
    if (argc == 3 && std::string_view(argv[1]) == "--verify-corpus")
        return verifyCorpus(argv[2]) ? 0 : 1;

    const auto check = [](bool passed, std::string_view name) {
        if (!passed)
            std::cerr << "failed: " << name << '\n';
        return passed;
    };
    bool passed = true;
    passed &= check(values_are_typed_bounded_and_not_default_constructible(), "typed bounded values");
    passed &= check(operation_and_snapshot_round_trip_as_owned_values(), "owned round trips");
    passed &= check(versioned_locomotion_input_round_trips_with_bounded_ordinals(),
        "versioned locomotion input");
    passed &= check(canonical_locomotion_round_trips_without_snapshot_one_shots(), "canonical locomotion snapshot");
    passed &= check(cell_transitions_round_trip_as_typed_owned_values(), "cell transition round trips");
    passed &= check(wait_rest_requests_are_typed_bounded_and_round_trip(), "wait/rest request round trips");
    passed &= check(reliable_observation_batch_is_distinct_bounded_and_owned(), "reliable observation batch");
    passed &= check(interest_baseline_resync_and_cell_catalog_are_bounded_owned_values(),
        "interest baseline resync and cell catalog");
    passed &= check(deterministic_exchange_properties_round_trip(), "deterministic properties");
    passed &= check(view_bounds_ordering_and_payload_budget_are_enforced(), "view bounds and ordering");
    passed &= check(every_truncation_identifier_and_trailing_byte_fail_without_partial_value(), "malformed inputs");
    passed &= check(closed_body_and_strong_value_mutations_fail_semantically(), "semantic mutations");
    passed &= check(every_single_bit_mutation_is_rejected_or_normalizes_to_an_owned_value(), "bit mutations");
    passed &= check(unaligned_struct_vector_is_copied_before_typed_access(), "unaligned struct vector");
    passed &= check(client_snapshot_guard_is_atomic_and_monotonic(), "client snapshot guard");
    passed &= check(fake_peer_negotiates_authenticates_and_exchanges_framed_state_in_memory(), "fake peer exchange");
    passed &= check(old_generation_operation_is_not_delivered(), "old generation operation");
    passed &= check(two_sessions_may_receive_different_views_of_one_canonical_tick(), "session-scoped views");
    passed &= check(complete_roots_have_exact_golden_payloads(), "golden payloads");
    return passed ? 0 : 1;
}
