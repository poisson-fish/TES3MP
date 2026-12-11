#ifndef TES3MP_SERVER_APPLICATION_HPP
#define TES3MP_SERVER_APPLICATION_HPP

#include "connection_session_coordinator.hpp"
#include "native_environment_service.hpp"
#include "native_inventory_service.hpp"
#include "server_config.hpp"
#include "tes3mp/compact_wire.hpp"
#include "tes3mp/protocol_pose.hpp"
#include "tes3mp/server_lifecycle.hpp"
#include "tes3mp/world_state.hpp"

#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace TES3MP::ServerApp
{
    struct ServerApplicationWiring
    {
        ConnectionSessionCoordinator& sessions;
        AuthenticatedJoinCoordinator& joins;
        CredentialCrypto& crypto;
        OutboundQueueSet& queues;
        MonotonicClock& clock;
        ServerCommandIntakeCoordinator& intake;
        CanonicalCommandReducer& reducer;
        ServerLifecycleCoordinator& lifecycle;
        CanonicalWorldState* world = nullptr;
        NativeInventoryService* nativeInventory = nullptr;
        NativeEnvironmentService* nativeEnvironment = nullptr;
    };

    class ServerApplication
    {
    public:
        ServerApplication(TransportRuntime& transport, const ServerConfig& config) noexcept;
        ServerApplication(
            TransportRuntime& transport, const ServerConfig& config, ServerApplicationWiring wiring) noexcept;
        ~ServerApplication();

        bool start() noexcept;
        bool pump() noexcept;
        bool pump(ServerTick tick) noexcept;
        bool stop() noexcept;
        bool running() const noexcept { return mRunning; }
        bool hasOverdueTicks() const noexcept { return mHasOverdueTicks; }
        std::string_view failure() const noexcept { return mFailure; }

    private:
        struct RetainedPose
        {
            ClientVrPoseSample sample;
            std::vector<std::byte> payload;
        };

        struct RetainedControls
        {
            SessionGeneration generation = SessionGeneration::initial();
            CommandSequence sequence = CommandSequence::initial();
            CommandId commandId = CommandId::fromValue(1).value();
            CanonicalRevision observedRevision = CanonicalRevision::initial();
            EntityPrecondition precondition;
            LocomotionInputTick inputTick = LocomotionInputTick::fromValue(1).value();
            LocomotionInputSequence inputSequence = LocomotionInputSequence::initial();
            LocomotionIntent intent{ LocomotionMode::Walk, Turn32::fromValue(0) };
            bool pending = false;
        };

        struct RetainedWaitRestConsent
        {
            SessionGeneration generation;
            WaitRestRequest request;
        };

        struct ScalableObserverState
        {
            bool spatialSeeded = false;
            bool inventorySeeded = false;
            bool equipmentSeeded = false;
            bool equipmentSyncNeeded = false;
            std::optional<ReliablePlayerInventoryBaseline> lastPlayerInventory;
            std::map<ContainerId, ReliableContainerInventoryBaseline> lastContainers;
            std::map<CellId, ReliableGroundCellPatch> lastGroundCells;
            std::uint64_t lastPhysicalScope = 1;
            bool lastCharacterBodies = false;
            std::vector<std::uint64_t> lastHiddenActors;
            std::map<PlayerId, PublicEquipmentMember> lastEquipmentPlayers;
            std::map<ContainerId, PublicActorEquipmentMember> lastEquipmentActors;
            std::map<PlayerId, PublicPlayerAppearance> lastAppearances;
            std::optional<std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount>> lastSelfSkills;
            std::vector<ActiveMagicEffectSnapshot> lastActiveEffects;

            struct SentPlayerSpatial
            {
                Position3 position{ 0, 0, 0 };
                Orientation3 orientation{ Turn32::fromValue(0), Turn32::fromValue(0), Turn32::fromValue(0) };
                LinearVelocity3 velocity{ 0, 0, 0 };
                LocomotionMode mode = LocomotionMode::Walk;
                CellId cell = CellId::interior(CellSpaceId::fromValue(1).value());
                EntityRevision entityRevision = EntityRevision::initial();
                AuthorityEpoch authorityEpoch = AuthorityEpoch::initial();
                std::uint8_t repeatRemaining = 0;
                bool metadataSent = false;
            };
            std::map<PlayerId, SentPlayerSpatial> sentPlayers;

            struct SentNpcMotion
            {
                std::array<float, 3> position{};
                std::array<float, 3> velocity{};
                float yaw = 0.f;
                LocomotionMode locomotion = LocomotionMode::Walk;
                std::uint8_t idleAnim = 0;
                bool headTracking = false;
                float headYaw = 0.f;
                float headPitch = 0.f;
                std::uint8_t repeatRemaining = 0;
            };
            std::map<std::uint64_t, SentNpcMotion> sentNpcMotions;

            struct SentCombatVitals
            {
                std::uint64_t revision = 0;
                float health = 0.f;
                float maximumHealth = 0.f;
                float fatigue = 0.f;
                float maximumFatigue = 0.f;
                float magicka = 0.f;
                float maximumMagicka = 0.f;
                bool dead = false;
                KnockoutSnapshot knockout{};
                std::uint8_t repeatRemaining = 0;
            };
            std::optional<SentCombatVitals> sentSelfCombat;
            std::uint64_t lastSelfCombatTick = 0;
            std::map<PlayerId, SentCombatVitals> sentCombatPlayers;
            std::map<ActorId, SentCombatVitals> sentCombatActors;
            std::map<PlayerId, std::uint8_t> pendingRemovedCombatPlayers;
            std::map<ActorId, std::uint8_t> pendingRemovedCombatActors;

            struct SentPresentation
            {
                ActorPresentationSnapshot snapshot;
                std::uint8_t repeatRemaining = 0;
            };
            std::map<std::pair<std::uint8_t, std::uint64_t>, SentPresentation> sentPresentation;

            bool lastHadProjectiles = false;
            bool lastHadMagicProjectiles = false;
            std::uint8_t emptyProjectileClearRepeats = 0;
            std::uint8_t emptyMagicProjectileClearRepeats = 0;
            std::optional<PlayerPhysicsBaseline> lastSelfPhysics;
            std::optional<std::array<AllSkillSnapshot, ReplicatedAllSkillCount>> lastSelfAllSkills;
            std::optional<PlayerCrimeState> lastSelfCrimeState;
            std::uint8_t selfPhysicsRepeat = 0;
            std::uint64_t lastSelfPhysicsTick = 0;
            std::uint8_t selfSpatialMetaRepeat = 0;
            std::uint64_t lastSelfSpatialMetaTick = 0;
            std::size_t trickleCursor = 0;
        };

        TransportRuntime& mTransport;
        const ServerConfig& mConfig;
        std::optional<ListenerId> mListener;
        bool mRunning = false;
        bool mHasOverdueTicks = false;
        std::string mFailure;
        std::optional<ServerApplicationWiring> mWiring;
        std::map<SessionId, RetainedPose> mLatestPoses;
        std::map<SessionId, RetainedControls> mLatestControls;
        std::map<SessionId, RetainedWaitRestConsent> mWaitRestConsents;
        std::map<std::pair<std::uint64_t, std::uint64_t>, ReliablePersonalDialogue> mPersonalDialogueViews;
        std::map<SessionId, ScalableObserverState> mScalableObservers;
        std::map<TransportConnectionId, MonotonicInstant> mRejectedCloseDeadlines;
        std::optional<CanonicalServerState> mDirectMutationBase;
        std::optional<CanonicalRevision> mDirectMutationBaseRevision;
        std::vector<PlayerId> mDirectMutationPlayers;

        bool failConnection(TransportConnectionId connection, std::string_view failure) noexcept;
        bool disconnectConnection(TransportConnectionId connection, ServerTick tick) noexcept;
        bool disconnectConnections(std::span<const TransportConnectionId> connections, ServerTick tick) noexcept;
        bool resumeConnection(TransportConnectionId connection, ServerTick tick) noexcept;
        bool resyncConnection(TransportConnectionId connection, ServerTick tick) noexcept;
        bool expireSessions(ServerTick tick) noexcept;
        bool relayPose(TransportConnectionId connection, const TransportMessage& message) noexcept;
        bool receivePlayerControls(TransportConnectionId connection, const TransportMessage& message) noexcept;
        void markScalablePeersEquipmentDirty(SessionId changedSession) noexcept;
    };
}

#endif
