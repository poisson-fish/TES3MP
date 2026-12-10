#ifndef TES3MP_TEST_SUPPORT_IN_MEMORY_PEER_HPP
#define TES3MP_TEST_SUPPORT_IN_MEMORY_PEER_HPP

#include <tes3mp/protocol_exchange.hpp>
#include <tes3mp/value_types.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace TES3MP::TestSupport
{
    enum class InMemoryPeerError : std::uint8_t
    {
        None,
        InvalidFixture,
        LinkFailure,
        FrameFailure,
        ProtocolFailure,
        SessionFailure,
    };

    enum class InMemoryPeerTraceStep : std::uint8_t
    {
        ClientHelloSent,
        ServerHelloAccepted,
        AuthenticationSucceeded,
        SessionBound,
        ReliableOperationDelivered,
        LatestWinsSnapshotApplied,
    };

    class InMemoryPeer
    {
    public:
        static std::variant<std::unique_ptr<InMemoryPeer>, InMemoryPeerError> create(
            SessionId sessionId, SessionGeneration generation, PrincipalId principalId);

        InMemoryPeer(const InMemoryPeer&) = delete;
        InMemoryPeer& operator=(const InMemoryPeer&) = delete;
        ~InMemoryPeer();

        InMemoryPeerError exchange(ReliableOperation operation, LatestWinsSnapshot snapshot);

        std::span<const InMemoryPeerTraceStep> trace() const noexcept;
        const std::optional<ReliableOperation>& deliveredOperation() const noexcept;
        const std::optional<LatestWinsSnapshot>& confirmedSnapshot() const noexcept;

    private:
        class Impl;

        explicit InMemoryPeer(std::unique_ptr<Impl> impl) noexcept;

        std::unique_ptr<Impl> mImpl;
    };
}

#endif
