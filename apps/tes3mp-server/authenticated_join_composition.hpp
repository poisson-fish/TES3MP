#ifndef TES3MP_SERVER_AUTHENTICATED_JOIN_COMPOSITION_HPP
#define TES3MP_SERVER_AUTHENTICATED_JOIN_COMPOSITION_HPP

#include "native_inventory_service.hpp"
#include "tes3mp/authenticated_join.hpp"
#include "tes3mp/server_authentication.hpp"
#include "tes3mp/transport.hpp"
#include "tes3mp/world_state.hpp"

#include <optional>
#include <span>

namespace TES3MP::ServerApp
{
    class ConnectionSessionCoordinator;

    enum class JoinCompositionResult : std::uint8_t
    {
        Committed,
        JoinRejected,
        TokenRejected,
        EncodingRejected,
        QueueRejected,
        CommitRejected,
    };

    struct JoinCompositionOutcome
    {
        JoinCompositionResult result = JoinCompositionResult::JoinRejected;
        std::optional<AuthenticatedJoinResult> committed;
    };

    class JoinResponseQueue
    {
    public:
        virtual ~JoinResponseQueue() = default;
        virtual bool enqueueJoinResponses(std::span<const std::byte> authentication,
            std::span<const std::byte> snapshot, const CanonicalServerState& before, const CanonicalServerState& after,
            const AuthenticatedJoinResult& join, ServerTick tick, CanonicalStateVersion stateVersion) noexcept = 0;
    };

    class AuthenticatedJoinComposition
    {
    public:
        AuthenticatedJoinComposition(AuthenticatedJoinCoordinator& joins, ServerAuthenticationService& authentication,
            JoinResponseQueue& responses, NativeInventoryService* nativeInventory = nullptr) noexcept
            : mJoins(joins)
            , mAuthentication(authentication)
            , mResponses(responses)
            , mNativeInventory(nativeInventory)
        {
        }

        JoinCompositionOutcome join(PrincipalId principal, SessionGeneration generation, ServerTick tick,
            ResumeTokenContext context, std::optional<AuthenticatedAdmission::PlayerClaim> playerClaim = std::nullopt,
            std::optional<PlayerCredential> providedCredential = std::nullopt, std::string username = {}) noexcept;

    private:
        AuthenticatedJoinCoordinator& mJoins;
        ServerAuthenticationService& mAuthentication;
        JoinResponseQueue& mResponses;
        NativeInventoryService* mNativeInventory = nullptr;
    };

    class TransportJoinResponseQueue final : public JoinResponseQueue
    {
    public:
        TransportJoinResponseQueue(OutboundQueueSet& queues, TransportConnectionId connection,
            ConnectionSessionCoordinator* sessions = nullptr, const CharacterContentCatalog* characterContent = nullptr,
            const CanonicalWorldState* world = nullptr, NativeInventoryService* nativeInventory = nullptr) noexcept
            : mQueues(queues)
            , mConnection(connection)
            , mSessions(sessions)
            , mNativeInventory(nativeInventory)
            , mCharacterContent(characterContent)
            , mWorld(world)
        {
        }

        bool enqueueJoinResponses(std::span<const std::byte> authentication, std::span<const std::byte> snapshot,
            const CanonicalServerState& before, const CanonicalServerState& after, const AuthenticatedJoinResult& join,
            ServerTick tick, CanonicalStateVersion stateVersion) noexcept override;

    private:
        OutboundQueueSet& mQueues;
        TransportConnectionId mConnection;
        ConnectionSessionCoordinator* mSessions;
        NativeInventoryService* mNativeInventory;
        const CharacterContentCatalog* mCharacterContent;
        const CanonicalWorldState* mWorld = nullptr;
    };
}

#endif
