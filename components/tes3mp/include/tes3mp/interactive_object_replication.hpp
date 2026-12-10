#ifndef TES3MP_INTERACTIVE_OBJECT_REPLICATION_HPP
#define TES3MP_INTERACTIVE_OBJECT_REPLICATION_HPP

#include "command_primitives.hpp"
#include "content_identity.hpp"
#include "session_types.hpp"
#include "spatial_types.hpp"
#include "value_types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace TES3MP
{
    enum class ObjectInteractionKind : std::uint8_t
    {
        Activate,
        UnlockWithKey,
        PickLock,
        DisarmTrap,
    };

    enum class InteractiveObjectReplicationDecodeErrorCode : std::uint8_t
    {
        PayloadTooSmall,
        PayloadTooLarge,
        PayloadLengthMismatch,
        InvalidIdentifier,
        VerificationFailed,
        MissingHeader,
        InvalidStrongValue,
        InvalidInteractionKind,
        InvalidInteractionParameters,
        InvalidCellKind,
        InvalidInteriorGrid,
    };

    struct InteractiveObjectReplicationDecodeError
    {
        InteractiveObjectReplicationDecodeErrorCode code;
        std::size_t observed = 0;
        std::size_t limit = 0;
        std::size_t index = 0;

        friend constexpr bool operator==(InteractiveObjectReplicationDecodeError,
            InteractiveObjectReplicationDecodeError) noexcept = default;
    };

    struct ClientInteractObjectCommand
    {
        SessionId sessionId;
        SessionGeneration sessionGeneration;
        CommandSequence commandSequence;
        CommandId commandId;
        CanonicalRevision observedCanonicalRevision;
        InteractiveObjectId objectId;
        CellId targetCell;
        Position3 interactionOrigin;
        ObjectRevision expectedRevision;
        ObjectInteractionKind kind = ObjectInteractionKind::Activate;
        std::optional<KeyPrototypeId> requestedKey = std::nullopt;
        std::optional<ItemStackId> requestedTool = std::nullopt;
        std::optional<InventoryRevision> expectedInventoryRevision = std::nullopt;
        std::optional<CombatRevision> expectedCombatRevision = std::nullopt;

        friend bool operator==(const ClientInteractObjectCommand&,
            const ClientInteractObjectCommand&) noexcept = default;
    };

    using ClientInteractObjectCommandDecodeResult
        = std::variant<ClientInteractObjectCommand, InteractiveObjectReplicationDecodeError>;

    std::vector<std::byte> encodeClientInteractObjectCommand(const ClientInteractObjectCommand& value);
    ClientInteractObjectCommandDecodeResult decodeClientInteractObjectCommand(std::span<const std::byte> payload);
}

#endif
