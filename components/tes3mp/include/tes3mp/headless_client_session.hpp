#ifndef TES3MP_HEADLESS_CLIENT_SESSION_HPP
#define TES3MP_HEADLESS_CLIENT_SESSION_HPP

#include "client_session.hpp"
#include "transport.hpp"

#include <memory>
#include <optional>
#include <variant>

namespace TES3MP
{
    enum class HeadlessClientResult : std::uint8_t
    {
        Accepted,
        AlreadyStarted,
        TransportRejected,
        TransportFailed,
        NotConnected,
    };

    struct HeadlessClientPumpResult
    {
        HeadlessClientResult result = HeadlessClientResult::Accepted;
        ClientSessionAction action = ClientSessionAction::None;
        std::size_t transportEvents = 0;
    };

    using HeadlessClientCreateResult
        = std::variant<std::unique_ptr<class HeadlessClientSession>, SessionTransitionError>;

    class HeadlessClientSession
    {
    public:
        static HeadlessClientCreateResult create(TransportRuntime& transport, MonotonicClock& clock,
            SessionTimeoutPolicy timeoutPolicy, SessionGeneration generation);

        HeadlessClientResult connect(const ConnectionEndpoint& endpoint) noexcept;
        HeadlessClientPumpResult pump() noexcept;
        ClientSessionTransition handle(ClientSessionEvent event) noexcept;
        ClientSessionBindingResult bindEstablishedSession(SessionId session) noexcept;
        LatestWinsSnapshotReceiveResult receiveLatestWinsSnapshot(LatestWinsSnapshot snapshot);
        ReliableObservationReceiveResult receiveReliableObservationBatch(ReliableObservationBatch batch);
        ReliableInterestBaselineReceiveResult receiveReliableInterestBaseline(ReliableInterestBaseline baseline);
        ActorReplicationReceiveResult receiveLatestWinsActorSnapshot(LatestWinsActorSnapshot snapshot);
        ActorReplicationReceiveResult receiveReliableActorInterestBaseline(ReliableActorInterestBaseline baseline);
        InteractiveObjectReplicationReceiveResult receiveReliableInteractiveObjectInterestBaseline(
            ReliableInteractiveObjectInterestBaseline baseline);
        InventoryReplicationReceiveResult receiveReliablePlayerInventoryBaseline(
            ReliablePlayerInventoryBaseline baseline);
        InventoryReplicationReceiveResult receiveReliableContainerInventoryBaseline(
            ReliableContainerInventoryBaseline baseline);
        InventoryReplicationReceiveResult receiveReliableGroundItemBaseline(ReliableGroundItemBaseline baseline);
        InventoryReplicationReceiveResult receiveReliableDoorStateUpdate(ReliableDoorStateUpdate update);
        InventoryReplicationReceiveResult receiveReliableGroundCellPatch(ReliableGroundCellPatch patch);
        InventoryReplicationReceiveResult receiveReliableEquipmentUpdate(ReliableEquipmentUpdate update);
        LatestWinsSnapshotReceiveResult receiveCompactWorldSpatial(ServerTick serverTick,
            CanonicalRevision canonicalRevision, const std::optional<CompactWorldSelfHeader>& selfHeader,
            std::span<const CompactPlayerSpatialDelta> players, std::span<const CompactNpcMotionDelta> npcMotions,
            bool& equipmentMotionsUpdated);
        InventoryReplicationReceiveResult receiveLatestWinsEquipmentSnapshot(LatestWinsEquipmentSnapshot snapshot);
        WeatherReplicationReceiveResult receiveReliableWeatherState(ReliableWeatherState state);
        WorldTimeReplicationReceiveResult receiveReliableWorldTimeState(ReliableWorldTimeState state);
        HeadlessClientResult close(TransportCloseMode mode = TransportCloseMode::Graceful) noexcept;

        const ClientSessionStateMachine& stateMachine() const noexcept { return *mState; }
        std::optional<ConnectAttemptId> attempt() const noexcept { return mAttempt; }
        std::optional<TransportConnectionId> connection() const noexcept { return mConnection; }
        std::span<const ObservedPlayer> observedPlayers() const noexcept { return mState->observedPlayers(); }
        std::span<const InteractiveObjectInterestMember> observedInteractiveObjects() const noexcept
        {
            return mState->observedInteractiveObjects();
        }

    private:
        HeadlessClientSession(TransportRuntime& transport, std::unique_ptr<ClientSessionStateMachine> state) noexcept;

        TransportRuntime& mTransport;
        std::unique_ptr<ClientSessionStateMachine> mState;
        std::optional<ConnectAttemptId> mAttempt;
        std::optional<TransportConnectionId> mConnection;
    };
}

#endif
