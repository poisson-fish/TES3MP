#include <tes3mp/interactive_object_replication.hpp>
#include <tes3mp/protocol_frame.hpp>
#include <tes3mp/test_support/test_runner.hpp>

#include <vector>

namespace
{
    using namespace TES3MP;

    template <class Value>
    Value id(std::uint64_t value)
    {
        return Value::fromValue(value).value();
    }
}

TES3MP_TEST_CASE("protocol.interactive_object_command")
{
    const auto session = id<SessionId>(1);
    const auto generation = SessionGeneration::initial();
    const auto seq = id<CommandSequence>(1);
    const auto cmdId = id<CommandId>(10);
    const auto observedRev = id<CanonicalRevision>(2);
    const auto objId = id<InteractiveObjectId>(99);
    const auto cell = CellId::interior(id<CellSpaceId>(7));
    const Position3 origin(100, 200, 300);
    const auto expectedRev = ObjectRevision::initial();
    const auto key = id<KeyPrototypeId>(55);

    ClientInteractObjectCommand cmd{
        .sessionId = session,
        .sessionGeneration = generation,
        .commandSequence = seq,
        .commandId = cmdId,
        .observedCanonicalRevision = observedRev,
        .objectId = objId,
        .targetCell = cell,
        .interactionOrigin = origin,
        .expectedRevision = expectedRev,
        .kind = ObjectInteractionKind::UnlockWithKey,
        .requestedKey = key,
    };

    auto encoded = encodeClientInteractObjectCommand(cmd);
    TES3MP_REQUIRE(!encoded.empty());

    auto decoded = decodeClientInteractObjectCommand(encoded);
    TES3MP_REQUIRE(std::holds_alternative<ClientInteractObjectCommand>(decoded));
    const auto& result = std::get<ClientInteractObjectCommand>(decoded);
    TES3MP_REQUIRE(result == cmd);

    const auto extCell = CellId::exterior(id<CellSpaceId>(8), 2, -3);
    ClientInteractObjectCommand cmdNoKey{
        .sessionId = session,
        .sessionGeneration = generation,
        .commandSequence = seq,
        .commandId = cmdId,
        .observedCanonicalRevision = observedRev,
        .objectId = objId,
        .targetCell = extCell,
        .interactionOrigin = origin,
        .expectedRevision = expectedRev,
        .kind = ObjectInteractionKind::Activate,
        .requestedKey = std::nullopt,
    };

    auto decodedNoKey = decodeClientInteractObjectCommand(encodeClientInteractObjectCommand(cmdNoKey));
    TES3MP_REQUIRE(std::holds_alternative<ClientInteractObjectCommand>(decodedNoKey));
    TES3MP_REQUIRE(std::get<ClientInteractObjectCommand>(decodedNoKey) == cmdNoKey);

    ClientInteractObjectCommand security = cmdNoKey;
    security.kind = ObjectInteractionKind::PickLock;
    security.requestedTool = id<ItemStackId>(77);
    security.expectedInventoryRevision = id<InventoryRevision>(4);
    security.expectedCombatRevision = id<CombatRevision>(5);
    const auto decodedSecurity = decodeClientInteractObjectCommand(encodeClientInteractObjectCommand(security));
    TES3MP_REQUIRE(std::holds_alternative<ClientInteractObjectCommand>(decodedSecurity));
    TES3MP_REQUIRE(std::get<ClientInteractObjectCommand>(decodedSecurity) == security);

    security.expectedCombatRevision.reset();
    TES3MP_REQUIRE(std::holds_alternative<InteractiveObjectReplicationDecodeError>(
        decodeClientInteractObjectCommand(encodeClientInteractObjectCommand(security))));

    for (std::size_t size = 0; size < encoded.size(); ++size)
        TES3MP_REQUIRE(std::holds_alternative<InteractiveObjectReplicationDecodeError>(
            decodeClientInteractObjectCommand(std::span(encoded).first(size))));

    auto oversized = encoded;
    oversized.resize(ReliableOperationMaximumPayloadBytes + 1);
    TES3MP_REQUIRE(std::holds_alternative<InteractiveObjectReplicationDecodeError>(
        decodeClientInteractObjectCommand(oversized)));

    TES3MP_REQUIRE(messageDescriptor(MessageKind::ClientInteractObjectCommand)->messageClass
        == MessageClass::ReliableOperation);
}
