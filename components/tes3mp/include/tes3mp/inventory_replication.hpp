#ifndef TES3MP_INVENTORY_REPLICATION_HPP
#define TES3MP_INVENTORY_REPLICATION_HPP

#include "native_door.hpp"

#include "character_profile.hpp"
#include "command_primitives.hpp"
#include "movement_policy.hpp"
#include "session_types.hpp"
#include "spatial_types.hpp"
#include "value_types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace TES3MP
{
    inline constexpr std::size_t MaximumPlayerInventoryStacks = 1024;
    inline constexpr std::size_t MaximumContainerStacks = 512;
    inline constexpr std::size_t MaximumInventoryPlayers = 256;
    inline constexpr std::size_t MaximumInventoryContainers = 65536;
    inline constexpr std::size_t MaximumWorldItemStacks = 65536;
    inline constexpr std::uint32_t MaximumTransferCount = 1000000;
    inline constexpr std::size_t MaximumInventoryBaselineChunkStacks = 256;
    inline constexpr std::size_t MaximumGroundItemBaselineChunkItems = 192;
    inline constexpr std::size_t MaximumEquipmentSnapshotPlayers = 256;
    inline constexpr std::size_t MaximumEquipmentSnapshotActors = 128;

    enum class EquipmentSlot : std::uint8_t
    {
        Helmet = 0,
        Cuirass = 1,
        Greaves = 2,
        LeftPauldron = 3,
        RightPauldron = 4,
        LeftGauntlet = 5,
        RightGauntlet = 6,
        Boots = 7,
        Shirt = 8,
        Pants = 9,
        Skirt = 10,
        Robe = 11,
        LeftRing = 12,
        RightRing = 13,
        Amulet = 14,
        Belt = 15,
        CarriedRight = 16,
        CarriedLeft = 17,
        Ammunition = 18,
        Count = 19,
    };

    inline constexpr std::uint32_t slotToMask(EquipmentSlot slot) noexcept
    {
        const auto val = static_cast<std::uint8_t>(slot);
        if (val >= static_cast<std::uint8_t>(EquipmentSlot::Count))
            return 0;
        return 1u << val;
    }

    struct CanonicalItemStack
    {
        ItemStackId stackId;
        ItemPrototypeId prototypeId;
        std::uint32_t count = 1;
        std::uint32_t condition = 0;
        std::uint32_t enchantmentCharge = 0;
        std::optional<ActorPrototypeId> soulPrototype = std::nullopt;

        friend bool operator==(const CanonicalItemStack&, const CanonicalItemStack&) noexcept = default;
    };

    enum class InventoryTransactionKind : std::uint8_t
    {
        TakeFromContainer,
        PutIntoContainer,
        EquipItem,
        UnequipItem,
        DropItem,
        PickupItem,
        // stack/prototype witness one source item; count is 1. The native
        // authority takes every stack at the supplied container revision.
        TakeAllFromContainer,
    };

    // Fixed-size presentation input for the stock camera query, never a final item transform.
    struct DropPlacementView
    {
        std::array<double, 16> view{};
        std::array<double, 16> projection{};
        float cursorX = 0.5f;
        float cursorY = 0.5f;
        friend bool operator==(const DropPlacementView&, const DropPlacementView&) noexcept = default;
    };
    bool validDropPlacementView(const DropPlacementView& view) noexcept;

    struct InventoryTransactionCommand
    {
        PlayerId player;
        InventoryTransactionKind kind = InventoryTransactionKind::TakeFromContainer;
        std::optional<ContainerId> containerId = std::nullopt;
        ItemPrototypeId prototypeId;
        std::optional<ItemStackId> stackId = std::nullopt;
        std::uint32_t count = 1;
        std::optional<EquipmentSlot> slot = std::nullopt;
        InventoryRevision expectedInventoryRevision = InventoryRevision::initial();
        std::optional<ContainerRevision> expectedContainerRevision = std::nullopt;
        std::optional<WorldItemRevision> expectedWorldItemRevision = std::nullopt;
        Position3 interactionOrigin;
        std::optional<DropPlacementView> placement;

        friend bool operator==(const InventoryTransactionCommand&, const InventoryTransactionCommand&) noexcept
            = default;
    };

    enum class InventoryReplicationDecodeErrorCode : std::uint8_t
    {
        PayloadTooSmall,
        PayloadTooLarge,
        PayloadLengthMismatch,
        InvalidIdentifier,
        VerificationFailed,
        MissingRequiredField,
        InvalidStrongValue,
        TooManyEntries,
        EntriesNotStrictlySorted,
        InvalidChunk,
        InvalidCellKind,
        InvalidInteriorGrid,
        InvalidEquipmentSlot,
        InvalidTransactionKind,
        InvalidCommandShape,
    };

    struct InventoryReplicationDecodeError
    {
        InventoryReplicationDecodeErrorCode code;
        std::size_t observed = 0;
        std::size_t limit = 0;
        std::size_t index = 0;
        friend constexpr bool operator==(InventoryReplicationDecodeError, InventoryReplicationDecodeError) noexcept
            = default;
    };

    struct InventoryBaselineHeader
    {
        SessionId targetSessionId;
        SessionGeneration targetSessionGeneration;
        ServerTick serverTick;
        CanonicalRevision canonicalRevision;
        std::uint32_t chunkIndex = 0;
        std::uint32_t chunkCount = 1;
        friend constexpr bool operator==(InventoryBaselineHeader, InventoryBaselineHeader) noexcept = default;
    };

    struct EquipmentBinding
    {
        EquipmentSlot slot = EquipmentSlot::Helmet;
        ItemStackId stackId;
        friend constexpr bool operator==(EquipmentBinding, EquipmentBinding) noexcept = default;
    };

    struct ReliablePlayerInventoryBaseline
    {
        InventoryBaselineHeader header;
        PlayerId player;
        InventoryRevision revision;
        std::vector<CanonicalItemStack> stacks;
        std::vector<EquipmentBinding> equipment;

        static std::variant<ReliablePlayerInventoryBaseline, InventoryReplicationDecodeError> create(
            InventoryBaselineHeader header, PlayerId player, InventoryRevision revision,
            std::span<const CanonicalItemStack> stacks, std::span<const EquipmentBinding> equipment);
        friend bool operator==(const ReliablePlayerInventoryBaseline&, const ReliablePlayerInventoryBaseline&) noexcept
            = default;
    };

    struct ReliableContainerInventoryBaseline
    {
        InventoryBaselineHeader header;
        ContainerId container;
        CellId cell;
        Position3 position;
        ContainerRevision revision;
        std::uint32_t capacityWeight = 0;
        std::vector<CanonicalItemStack> stacks;
        // Optional equipment for actor-owned shared storage. Ordinary containers
        // retain an empty table and their original wire representation.
        std::vector<EquipmentBinding> equipment;
        std::uint16_t lockLevel = 0;
        std::uint64_t contactRevision = 1;

        static std::variant<ReliableContainerInventoryBaseline, InventoryReplicationDecodeError> create(
            InventoryBaselineHeader header, ContainerId container, CellId cell, Position3 position,
            ContainerRevision revision, std::uint32_t capacityWeight, std::span<const CanonicalItemStack> stacks,
            std::span<const EquipmentBinding> equipment = {}, std::uint16_t lockLevel = 0,
            std::uint64_t contactRevision = 1);
        friend bool operator==(
            const ReliableContainerInventoryBaseline&, const ReliableContainerInventoryBaseline&) noexcept = default;
    };

    struct GroundItemInterestMember
    {
        CanonicalItemStack stack;
        Position3 position;
        WorldItemRevision revision;
        friend bool operator==(const GroundItemInterestMember&, const GroundItemInterestMember&) noexcept = default;
    };

    struct GroundItemPresentation
    {
        ItemStackId stack;
        std::array<float, 3> rotation{};
        float scale = 1;
        friend bool operator==(const GroundItemPresentation&, const GroundItemPresentation&) noexcept = default;
    };
    struct NativeActorSpawn
    {
        uint64_t placement = 0, record = 0; // Zero record is an authoritative chance-none outcome.
        friend bool operator==(const NativeActorSpawn&, const NativeActorSpawn&) noexcept = default;
    };
    struct ReliableGroundItemBaseline
    {
        InventoryBaselineHeader header;
        CellId cell;
        std::vector<GroundItemInterestMember> items;
        // Native world domain: suppress these content placements even when the
        // active item list is empty. Bounded, complete, single-chunk snapshots.
        std::vector<uint64_t> nativePlacements;
        std::vector<GroundItemPresentation> presentation;
        bool nativeWorld = false;
        // Immutable teleport activators in this cell; destinations stay server-side.
        std::vector<uint64_t> teleportDoors;
        std::vector<NativeDoorSnapshot> doors;
        // One coherent exterior neighborhood; children are single-cell leaves.
        std::vector<ReliableGroundItemBaseline> neighbors;
        std::vector<NativeActorSpawn> actorSpawns;

        static std::variant<ReliableGroundItemBaseline, InventoryReplicationDecodeError> create(
            InventoryBaselineHeader header, CellId cell, std::span<const GroundItemInterestMember> items,
            std::span<const uint64_t> nativePlacements = {}, std::span<const GroundItemPresentation> presentation = {},
            bool nativeWorld = false, std::span<const uint64_t> teleportDoors = {},
            std::span<const NativeDoorSnapshot> doors = {},
            std::span<const ReliableGroundItemBaseline> neighbors = {},
            std::span<const NativeActorSpawn> actorSpawns = {});
        friend bool operator==(const ReliableGroundItemBaseline&, const ReliableGroundItemBaseline&) noexcept = default;
    };

    struct PublicEquipmentMember
    {
        PlayerId player;
        std::array<std::optional<ItemPrototypeId>, static_cast<std::size_t>(EquipmentSlot::Count)> slots{};
        friend constexpr bool operator==(const PublicEquipmentMember&, const PublicEquipmentMember&) noexcept = default;
    };

    // Placed actor identity shares the inventory-owner namespace, but this
    // appearance-only entry grants no access and contains no stack identities.
    struct PublicActorEquipmentMember
    {
        ContainerId actor;
        std::array<std::optional<ItemPrototypeId>, static_cast<std::size_t>(EquipmentSlot::Count)> slots{};
        friend constexpr bool operator==(const PublicActorEquipmentMember&, const PublicActorEquipmentMember&) noexcept = default;
    };

    struct NativeActorMotion
    {
        // Committed native reference identity/tick, position in game units,
        // velocity in game units per second and engine-space yaw in radians.
        uint64_t placement = 0, tick = 0;
        std::array<float, 3> position{}, velocity{};
        float yaw = 0;
        LocomotionMode locomotion = LocomotionMode::Walk;
        // 0: none, 2..9: idle2..idle9 authored/ambient idle animation clip.
        std::uint8_t idleAnim = 0;
        bool headTracking = false;
        float headYaw = 0.f;
        float headPitch = 0.f;
        friend bool operator==(const NativeActorMotion&, const NativeActorMotion&) = default;
    };

    // Established public body only; no class, stats, sources or private inventory.
    struct PublicPlayerAppearance
    {
        PlayerId player;
        CharacterAppearance appearance;
        friend bool operator==(const PublicPlayerAppearance&, const PublicPlayerAppearance&) = default;
    };

    struct LatestWinsEquipmentSnapshot
    {
        SessionId targetSessionId;
        SessionGeneration targetSessionGeneration;
        ServerTick serverTick;
        CanonicalRevision canonicalRevision;
        std::vector<PublicEquipmentMember> members;
        std::vector<PublicActorEquipmentMember> actors;
        std::vector<NativeActorMotion> motions;
        std::vector<PublicPlayerAppearance> appearances;
        bool characterBodies = false;
        // Complete terminal encounter suppression, including authored local copies.
        std::vector<uint64_t> hiddenActors;
        uint64_t physicalScope = 1;

        static std::variant<LatestWinsEquipmentSnapshot, InventoryReplicationDecodeError> create(SessionId target,
            SessionGeneration generation, ServerTick tick, CanonicalRevision revision,
            std::span<const PublicEquipmentMember> members, std::span<const PublicActorEquipmentMember> actors = {},
            std::span<const NativeActorMotion> motions = {},
            std::span<const PublicPlayerAppearance> appearances = {}, bool characterBodies = false,
            std::span<const uint64_t> hiddenActors = {}, uint64_t physicalScope = 1);
        friend bool operator==(const LatestWinsEquipmentSnapshot&, const LatestWinsEquipmentSnapshot&) noexcept
            = default;
    };

    struct ClientInventoryTransactionCommand
    {
        SessionId sessionId;
        SessionGeneration sessionGeneration;
        CommandSequence commandSequence;
        CommandId commandId;
        CanonicalRevision observedCanonicalRevision;
        InventoryTransactionKind kind = InventoryTransactionKind::TakeFromContainer;
        std::optional<ContainerId> containerId;
        ItemPrototypeId prototypeId;
        std::optional<ItemStackId> stackId;
        std::uint32_t count = 1;
        std::optional<EquipmentSlot> slot;
        InventoryRevision expectedInventoryRevision;
        std::optional<ContainerRevision> expectedContainerRevision;
        std::optional<WorldItemRevision> expectedWorldItemRevision;
        Position3 interactionOrigin;
        std::optional<DropPlacementView> placement;
        friend bool operator==(
            const ClientInventoryTransactionCommand&, const ClientInventoryTransactionCommand&) noexcept = default;
    };

    using PlayerInventoryBaselineDecodeResult
        = std::variant<ReliablePlayerInventoryBaseline, InventoryReplicationDecodeError>;
    using ContainerInventoryBaselineDecodeResult
        = std::variant<ReliableContainerInventoryBaseline, InventoryReplicationDecodeError>;
    using GroundItemBaselineDecodeResult = std::variant<ReliableGroundItemBaseline, InventoryReplicationDecodeError>;
    using EquipmentSnapshotDecodeResult = std::variant<LatestWinsEquipmentSnapshot, InventoryReplicationDecodeError>;
    using InventoryTransactionCommandDecodeResult
        = std::variant<ClientInventoryTransactionCommand, InventoryReplicationDecodeError>;

    std::vector<std::byte> encodeReliablePlayerInventoryBaseline(const ReliablePlayerInventoryBaseline& value);
    std::vector<std::byte> encodeReliableContainerInventoryBaseline(const ReliableContainerInventoryBaseline& value);
    std::vector<std::byte> encodeReliableGroundItemBaseline(const ReliableGroundItemBaseline& value);
    std::vector<std::byte> encodeLatestWinsEquipmentSnapshot(const LatestWinsEquipmentSnapshot& value);
    std::vector<std::byte> encodeClientInventoryTransactionCommand(const ClientInventoryTransactionCommand& value);

    PlayerInventoryBaselineDecodeResult decodeReliablePlayerInventoryBaseline(std::span<const std::byte> payload);
    ContainerInventoryBaselineDecodeResult decodeReliableContainerInventoryBaseline(std::span<const std::byte> payload);
    GroundItemBaselineDecodeResult decodeReliableGroundItemBaseline(std::span<const std::byte> payload);
    EquipmentSnapshotDecodeResult decodeLatestWinsEquipmentSnapshot(std::span<const std::byte> payload);
    InventoryTransactionCommandDecodeResult decodeClientInventoryTransactionCommand(std::span<const std::byte> payload);
}

#endif
