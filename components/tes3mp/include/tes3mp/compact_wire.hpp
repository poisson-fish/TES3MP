#ifndef TES3MP_COMPACT_WIRE_HPP
#define TES3MP_COMPACT_WIRE_HPP

#include "combat_replication.hpp"
#include "inventory_replication.hpp"
#include "movement_policy.hpp"
#include "native_door.hpp"
#include "protocol_exchange.hpp"
#include "protocol_frame.hpp"
#include "spatial_types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace TES3MP
{
    inline constexpr std::uint8_t CompactWireVersion = 1;
    inline constexpr std::size_t MaximumCompactControlSamples = 3;
    inline constexpr std::size_t MaximumCompactDoorUpdates = 64;
    inline constexpr std::size_t MaximumCompactRemovedContainers = 512;
    inline constexpr std::size_t MaximumCompactSnapshotChunks = 32;
    inline constexpr std::size_t ReplicatedAllSkillCount = 27;
    inline constexpr std::size_t MaximumReplicatedVoiceCues = 16;
    inline constexpr std::size_t MaximumReplicatedNotifications = 16;
    inline constexpr std::size_t MaximumReplicatedJailMessages = 32;

    struct AllSkillSnapshot
    {
        float value = 0.f;
        float progress = 0.f;
        friend constexpr bool operator==(AllSkillSnapshot, AllSkillSnapshot) noexcept = default;
    };

    struct PlayerCrimeState
    {
        std::int32_t bounty = 0;
        bool movementLocked = false;
        std::optional<std::uint8_t> forcedDrawState;
        friend constexpr bool operator==(const PlayerCrimeState&, const PlayerCrimeState&) noexcept = default;
    };

    struct JailServedCue
    {
        std::uint32_t days = 0;
        std::vector<std::string> messages;
        friend bool operator==(const JailServedCue&, const JailServedCue&) noexcept = default;
    };

    struct ActorVoiceCue
    {
        std::uint64_t actorId = 0;
        std::uint64_t life = 1;
        // 0=hello, 1=idle, 2=attack, 3=hit, 4=flee, 5=thief, 6=intruder
        std::uint8_t topicKind = 0;
        std::string soundFile;
        std::string subtitle;
        friend bool operator==(const ActorVoiceCue&, const ActorVoiceCue&) noexcept = default;
    };

    struct PickpocketSessionCue
    {
        std::uint64_t actorId = 0;
        std::uint64_t life = 1;
        bool open = false;
        friend constexpr bool operator==(const PickpocketSessionCue&, const PickpocketSessionCue&) noexcept = default;
    };

    // -------------------------------------------------------------------------
    // 1. Compact upstream player controls (~30 B single, ~60 B with 2 redundant
    //    unacked inputs for UDP loss resilience; replaces ~250 B T3RO payload).
    // -------------------------------------------------------------------------
    struct CompactControlInput
    {
        std::uint32_t inputSequence = 0;
        std::uint32_t inputTick = 0;
        LocomotionMode mode = LocomotionMode::Walk;
        Turn32 rootFacing = Turn32::fromValue(0);
        PlayerMovementControls controls;

        friend constexpr bool operator==(const CompactControlInput&, const CompactControlInput&) noexcept = default;
    };

    struct CompactPlayerControls
    {
        std::uint64_t observedCanonicalRevision = 1;
        std::uint64_t expectedAuthorityEpoch = 1;
        // Ordered oldest -> newest; newest is back(). Bounded to 1..3 samples.
        std::vector<CompactControlInput> samples;

        friend bool operator==(const CompactPlayerControls&, const CompactPlayerControls&) noexcept = default;
    };

    std::vector<std::byte> encodeCompactPlayerControls(const CompactPlayerControls& value);
    std::optional<CompactPlayerControls> decodeCompactPlayerControls(std::span<const std::byte> bytes);

    // -------------------------------------------------------------------------
    // 2. Scoped reliable door update (~52 B for 1 swinging door instead of
    //    resending a 16-50 KB 9-cell ReliableGroundItemBaseline + player inv).
    // -------------------------------------------------------------------------
    struct ReliableDoorStateUpdate
    {
        ServerTick serverTick = ServerTick::initial();
        CanonicalRevision canonicalRevision = CanonicalRevision::initial();
        CellId cell = CellId::interior(CellSpaceId::fromValue(1).value());
        std::vector<NativeDoorSnapshot> doors;

        friend bool operator==(const ReliableDoorStateUpdate&, const ReliableDoorStateUpdate&) noexcept = default;
    };

    std::vector<std::byte> encodeReliableDoorStateUpdate(const ReliableDoorStateUpdate& value);
    std::optional<ReliableDoorStateUpdate> decodeReliableDoorStateUpdate(std::span<const std::byte> bytes);

    // -------------------------------------------------------------------------
    // 3. Event-driven reliable equipment / appearance / scope / self-skills
    //    update (replaces 30 Hz 19-25 KB LatestWinsEquipmentSnapshot + 228 B
    //    self_skills broadcasts). Uses sparse slot encoding (non-empty slots).
    // -------------------------------------------------------------------------
    struct ReliableEquipmentUpdate
    {
        ServerTick serverTick = ServerTick::initial();
        CanonicalRevision canonicalRevision = CanonicalRevision::initial();
        bool completeBaseline = false;
        bool characterBodies = false;
        std::uint64_t physicalScope = 1;
        bool hiddenActorsPresent = false;
        std::vector<std::uint64_t> hiddenActors;
        std::vector<PublicEquipmentMember> members;
        std::vector<PublicActorEquipmentMember> actors;
        std::vector<PublicPlayerAppearance> appearances;
        std::vector<PlayerId> removedPlayers;
        std::vector<ContainerId> removedActors;
        std::optional<std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount>> selfSkills;
        std::optional<std::vector<ActiveMagicEffectSnapshot>> activeEffects;
        std::optional<std::array<AllSkillSnapshot, ReplicatedAllSkillCount>> selfAllSkills;
        std::optional<PlayerCrimeState> selfCrimeState;
        std::optional<JailServedCue> jailServed;
        std::vector<ActorVoiceCue> voiceCues;
        std::vector<std::string> notifications;
        std::optional<PickpocketSessionCue> pickpocketSession;

        friend bool operator==(const ReliableEquipmentUpdate&, const ReliableEquipmentUpdate&) noexcept = default;
    };

    std::vector<std::byte> encodeReliableEquipmentUpdate(const ReliableEquipmentUpdate& value);
    std::optional<ReliableEquipmentUpdate> decodeReliableEquipmentUpdate(std::span<const std::byte> bytes);

    // -------------------------------------------------------------------------
    // 4. Scoped single-cell ground patch (patches primary cell or one exterior
    //    neighbor inside ConfirmedGroundItemBaseline without wiping containers
    //    or re-sending 8 unchanged neighbor cells).
    // -------------------------------------------------------------------------
    struct ReliableGroundCellPatch
    {
        ServerTick serverTick = ServerTick::initial();
        CanonicalRevision canonicalRevision = CanonicalRevision::initial();
        CellId cell = CellId::interior(CellSpaceId::fromValue(1).value());
        bool nativeWorld = true;
        std::vector<GroundItemInterestMember> items;
        std::vector<std::uint64_t> nativePlacements;
        std::vector<GroundItemPresentation> presentation;
        std::vector<std::uint64_t> teleportDoors;
        std::vector<NativeDoorSnapshot> doors;
        std::vector<NativeActorSpawn> actorSpawns;
        std::vector<ContainerId> removedContainers;

        friend bool operator==(const ReliableGroundCellPatch&, const ReliableGroundCellPatch&) noexcept = default;
    };

    std::vector<std::byte> encodeReliableGroundCellPatch(const ReliableGroundCellPatch& value);
    std::optional<ReliableGroundCellPatch> decodeReliableGroundCellPatch(std::span<const std::byte> bytes);

    // -------------------------------------------------------------------------
    // 5. Compact MTU-sized (<= 1,138 B payload / <= 1,150 B framed) hot-path
    //    world tick chunk with shared session-independent entity slices.
    // -------------------------------------------------------------------------
    struct CompactPlayerSpatialDelta
    {
        PlayerId playerId = PlayerId::fromValue(1).value();
        std::optional<EntityId> entityId;
        std::optional<AppearanceId> appearanceId;
        std::optional<EntityRevision> entityRevision;
        std::optional<AuthorityEpoch> authorityEpoch;
        std::optional<CellId> cell;
        Position3 position{ 0, 0, 0 };
        Orientation3 orientation{ Turn32::fromValue(0), Turn32::fromValue(0), Turn32::fromValue(0) };
        LinearVelocity3 linearVelocity{ 0, 0, 0 };
        LocomotionMode locomotionMode = LocomotionMode::Walk;
        // Full 32-bit orientation & lossless velocity for local player reconciliation;
        // false uses quantized 16-bit yaw/pitch and 16-bit velocity for remote peers.
        bool exactLocal = false;

        friend bool operator==(const CompactPlayerSpatialDelta&, const CompactPlayerSpatialDelta&) noexcept = default;
    };

    struct CompactNpcMotionDelta
    {
        std::uint64_t placement = 0;
        std::uint64_t tick = 0;
        std::array<float, 3> position{};
        std::array<float, 3> velocity{};
        float yaw = 0.f;
        LocomotionMode locomotion = LocomotionMode::Walk;
        std::uint8_t idleAnim = 0;
        bool headTracking = false;
        float headYaw = 0.f;
        float headPitch = 0.f;

        friend bool operator==(const CompactNpcMotionDelta&, const CompactNpcMotionDelta&) noexcept = default;
    };

    struct CompactCombatVitalsDelta
    {
        // kind: 1 = player, 2 = placed actor
        std::uint8_t kind = 2;
        std::uint64_t id = 0;
        std::uint64_t combatRevision = 1;
        bool dead = false;
        std::optional<float> health;
        std::optional<float> maximumHealth;
        std::optional<float> fatigue;
        std::optional<float> maximumFatigue;
        std::optional<float> magicka;
        std::optional<float> maximumMagicka;
        std::optional<KnockoutSnapshot> knockout;

        friend bool operator==(const CompactCombatVitalsDelta&, const CompactCombatVitalsDelta&) noexcept = default;
    };

    struct CompactPresentationDelta
    {
        // When resetToIdle is true, only id/kind/life/dead/werewolf/drawState/movementOwned
        // are carried and all transient animation/cast/magic arrays reset to defaults.
        bool resetToIdle = false;
        ActorPresentationSnapshot snapshot;

        friend bool operator==(const CompactPresentationDelta&, const CompactPresentationDelta&) noexcept = default;
    };

    struct CompactWorldSelfHeader
    {
        std::optional<CommandSequence> acknowledgedCommandSequence;
        std::optional<CompactPlayerSpatialDelta> selfSpatial;
        std::optional<PlayerPhysicsBaseline> selfPhysics;
        std::optional<CompactCombatVitalsDelta> selfCombat;
        // Optional complete active projectile lists for the observer's area.
        bool projectilesPresent = false;
        std::vector<PhysicalProjectileSnapshot> projectiles;
        bool magicProjectilesPresent = false;
        std::vector<MagicProjectileSnapshot> magicProjectiles;
        // Optional removals for entities that left the observer's combat/motion view.
        std::vector<PlayerId> removedCombatPlayers;
        std::vector<ActorId> removedCombatActors;

        friend bool operator==(const CompactWorldSelfHeader&, const CompactWorldSelfHeader&) noexcept = default;
    };

    struct CompactWorldSnapshotChunk
    {
        ServerTick serverTick = ServerTick::initial();
        CanonicalRevision canonicalRevision = CanonicalRevision::initial();
        std::uint8_t chunkIndex = 0;
        std::uint8_t chunkCount = 1;
        std::optional<CompactWorldSelfHeader> selfHeader;
        std::vector<CompactPlayerSpatialDelta> players;
        std::vector<CompactNpcMotionDelta> npcMotions;
        std::vector<CompactCombatVitalsDelta> combatDeltas;
        std::vector<CompactPresentationDelta> presentationDeltas;

        friend bool operator==(const CompactWorldSnapshotChunk&, const CompactWorldSnapshotChunk&) noexcept = default;
    };

    // Pre-encoded session-independent entity slices for shared once-per-cell-per-tick
    // serialization across all observers in a neighborhood.
    using PreEncodedSlice = std::vector<std::byte>;

    PreEncodedSlice encodeCompactPlayerSpatialSlice(const CompactPlayerSpatialDelta& value);
    PreEncodedSlice encodeCompactNpcMotionSlice(const CompactNpcMotionDelta& value, ServerTick baseTick);
    PreEncodedSlice encodeCompactCombatVitalsSlice(const CompactCombatVitalsDelta& value, ServerTick baseTick);
    PreEncodedSlice encodeCompactPresentationSlice(const CompactPresentationDelta& value);

    // Packs an observer's self header plus pre-encoded shared entity slices into
    // one or more MTU-sized CompactWorldSnapshotChunk payloads (each <= 1,138 B).
    std::vector<std::vector<std::byte>> packCompactWorldSnapshotChunks(ServerTick serverTick,
        CanonicalRevision canonicalRevision, const std::optional<CompactWorldSelfHeader>& selfHeader,
        std::span<const std::span<const std::byte>> playerSlices,
        std::span<const std::span<const std::byte>> npcMotionSlices,
        std::span<const std::span<const std::byte>> combatSlices,
        std::span<const std::span<const std::byte>> presentationSlices,
        std::size_t maxChunkPayloadBytes = CompactSnapshotMaximumPayloadBytes);

    std::vector<std::byte> encodeCompactWorldSnapshotChunk(const CompactWorldSnapshotChunk& value);
    std::optional<CompactWorldSnapshotChunk> decodeCompactWorldSnapshotChunk(std::span<const std::byte> bytes);
}

#endif
