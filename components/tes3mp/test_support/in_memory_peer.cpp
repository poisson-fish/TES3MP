#include <tes3mp/test_support/in_memory_peer.hpp>

#include <tes3mp/authentication.hpp>
#include <tes3mp/client_session.hpp>
#include <tes3mp/observability.hpp>
#include <tes3mp/protocol_frame.hpp>
#include <tes3mp/protocol_handshake.hpp>
#include <tes3mp/server_session.hpp>
#include <tes3mp/test_support/in_memory_link.hpp>
#include <tes3mp/test_support/manual_clock.hpp>

#include <array>
#include <utility>

namespace TES3MP::TestSupport
{
    namespace
    {
        constexpr std::uint64_t FixtureTimeoutNanoseconds = 1'000'000;
        constexpr LinkBudget FixtureLinkBudget{ 8, 128 * 1024 };

        class ImmediateOperation final : public AuthenticationOperation
        {
        public:
            ImmediateOperation(AuthenticationAttempt attempt, PrincipalId principalId) noexcept
                : mAttempt(attempt)
                , mPrincipalId(principalId)
            {
            }

            AuthenticationPollResult poll() noexcept override
            {
                return AuthenticationCompletion{ mAttempt, AuthenticatedAdmission::initial(mPrincipalId) };
            }

            void cancel() noexcept override {}

        private:
            AuthenticationAttempt mAttempt;
            PrincipalId mPrincipalId;
        };

        class ImmediateProvider final : public ServerAuthenticationService
        {
        public:
            explicit ImmediateProvider(PrincipalId principalId) noexcept
                : mPrincipalId(principalId)
            {
            }

            std::unique_ptr<AuthenticationOperation> begin(
                AuthenticationAttempt attempt, ServerAuthenticationSubmission) noexcept override
            {
                return std::make_unique<ImmediateOperation>(attempt, mPrincipalId);
            }

            ResumeTokenIssueResult issueInitial(
                PrincipalId, SessionId, SessionGeneration, ResumeTokenContext) noexcept override
            {
                std::array<std::byte, ResumeTokenBytes> bytes{};
                auto token = ResumeToken::create(bytes);
                return std::move(*AuthenticationAcceptedMessage::create(
                    std::move(*token), MinimumResumeTokenLifetimeMilliseconds));
            }

        private:
            PrincipalId mPrincipalId;
        };

        CapabilityOffer emptyOffer()
        {
            return std::get<CapabilityOffer>(CapabilityOffer::create(currentProtocolVersionRange(), {}, {}));
        }

        SessionTimeoutPolicy timeoutPolicy()
        {
            return *SessionTimeoutPolicy::create(
                FixtureTimeoutNanoseconds, FixtureTimeoutNanoseconds, FixtureTimeoutNanoseconds);
        }
    }

    class InMemoryPeer::Impl
    {
    public:
        Impl(SessionId sessionId, SessionGeneration generation, PrincipalId principalId, InMemoryDuplexLink link)
            : sessionId(sessionId)
            , generation(generation)
            , provider(principalId)
            , link(std::move(link))
        {
        }

        static std::variant<std::unique_ptr<Impl>, InMemoryPeerError> create(
            SessionId sessionId, SessionGeneration generation, PrincipalId principalId)
        {
            auto link = InMemoryDuplexLink::create(FixtureLinkBudget, FixtureLinkBudget);
            if (!link)
                return InMemoryPeerError::InvalidFixture;

            auto impl = std::unique_ptr<Impl>(new Impl(sessionId, generation, principalId, std::move(*link)));
            auto clientResult = ClientSessionStateMachine::create(impl->clock, timeoutPolicy(), generation);
            if (std::holds_alternative<SessionTransitionError>(clientResult))
                return InMemoryPeerError::SessionFailure;

            impl->client = std::get<std::unique_ptr<ClientSessionStateMachine>>(std::move(clientResult));
            auto serverResult = ServerSessionStateMachine::create(
                impl->clock, impl->observability, timeoutPolicy(), generation, emptyOffer(), impl->provider);
            if (std::holds_alternative<SessionTransitionError>(serverResult))
                return InMemoryPeerError::SessionFailure;
            impl->server = std::get<std::unique_ptr<ServerSessionStateMachine>>(std::move(serverResult));
            if (impl->establish() != InMemoryPeerError::None)
                return InMemoryPeerError::SessionFailure;
            return impl;
        }

        InMemoryPeerError establish()
        {
            if (client->handle(ClientEncryptedTransportReady{}).action != ClientSessionAction::SendClientHello
                || server->handle(ServerEncryptedTransportReady{}).action != ServerSessionAction::None)
                return InMemoryPeerError::SessionFailure;

            const auto clientHelloPayload = encodeClientHello(ClientHello::fromOffer(emptyOffer()));
            const auto clientFrame
                = encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ClientHello, clientHelloPayload);
            if (std::holds_alternative<FrameError>(clientFrame))
                return InMemoryPeerError::FrameFailure;
            if (link.send(LinkDirection::AtoB, std::get<std::vector<std::byte>>(clientFrame))
                != LinkSendResult::Accepted)
                return InMemoryPeerError::LinkFailure;
            trace.push_back(InMemoryPeerTraceStep::ClientHelloSent);

            auto receivedClientFrame = link.receive(LinkDirection::AtoB);
            if (!receivedClientFrame)
                return InMemoryPeerError::LinkFailure;
            auto decodedClientFrame = decodeProtocolFrame(*receivedClientFrame);
            const auto* framedClientHello = std::get_if<DecodedFrame>(&decodedClientFrame);
            if (framedClientHello == nullptr || framedClientHello->messageKind() != MessageKind::ClientHello)
                return InMemoryPeerError::FrameFailure;
            auto decodedClientHello = decodeClientHello(framedClientHello->payload());
            if (!std::holds_alternative<ClientHello>(decodedClientHello)
                || server->handle(ServerClientHelloReceived{ std::get<ClientHello>(std::move(decodedClientHello)) })
                        .action
                    != ServerSessionAction::SendServerHello)
                return InMemoryPeerError::ProtocolFailure;

            const auto serverHelloPayload = encodeServerHello(*server->negotiatedHello());
            const auto serverFrame
                = encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ServerHello, serverHelloPayload);
            if (!std::holds_alternative<std::vector<std::byte>>(serverFrame)
                || link.send(LinkDirection::BtoA, std::get<std::vector<std::byte>>(serverFrame))
                    != LinkSendResult::Accepted)
                return InMemoryPeerError::LinkFailure;
            auto receivedServerFrame = link.receive(LinkDirection::BtoA);
            if (!receivedServerFrame)
                return InMemoryPeerError::LinkFailure;
            auto decodedServerFrame = decodeProtocolFrame(*receivedServerFrame);
            const auto* framedServerHello = std::get_if<DecodedFrame>(&decodedServerFrame);
            if (framedServerHello == nullptr || framedServerHello->messageKind() != MessageKind::ServerHello)
                return InMemoryPeerError::FrameFailure;
            auto decodedServerHello = decodeServerHello(framedServerHello->payload());
            if (!std::holds_alternative<ServerHello>(decodedServerHello)
                || client->handle(ClientServerHelloReceived{ std::get<ServerHello>(std::move(decodedServerHello)) })
                        .action
                    != ClientSessionAction::AuthenticationInputReady)
                return InMemoryPeerError::ProtocolFailure;
            trace.push_back(InMemoryPeerTraceStep::ServerHelloAccepted);

            auto authenticationMaterial = AuthenticationMaterial::create({});
            std::array<std::byte, AdmissionScopeIdBytes> scopeBytes{};
            auto scope = AdmissionScopeId::create(scopeBytes);
            if (!authenticationMaterial || !scope
                || server->handle(ServerAuthenticationSubmitted{ ServerAuthenticationSubmission(
                                      AuthenticationRequest::join(std::move(*authenticationMaterial)),
                                      std::move(*scope), ResumeTokenContext{}) })
                           .action
                    != ServerSessionAction::AuthenticationStarted
                || client->handle(ClientAuthenticationSubmitted{}).action
                    != ClientSessionAction::AuthenticationSubmitted
                || server->handle(ServerPollAuthentication{}).action != ServerSessionAction::SessionEstablished
                || client->handle(ClientAuthenticationAccepted{}).action != ClientSessionAction::SessionEstablished)
                return InMemoryPeerError::SessionFailure;
            trace.push_back(InMemoryPeerTraceStep::AuthenticationSucceeded);

            if (server->bindEstablishedSession(sessionId) != ServerSessionBindingResult::Bound
                || client->bindEstablishedSession(sessionId) != ClientSessionBindingResult::Bound)
                return InMemoryPeerError::SessionFailure;
            trace.push_back(InMemoryPeerTraceStep::SessionBound);
            return InMemoryPeerError::None;
        }

        InMemoryPeerError exchange(ReliableOperation operation, LatestWinsSnapshot snapshot)
        {
            auto operationPayload = encodeReliableOperation(operation);
            auto operationFrame = encodeProtocolFrame(
                MessageClass::ReliableOperation, MessageKind::ReliableOperation, operationPayload);
            if (!std::holds_alternative<std::vector<std::byte>>(operationFrame)
                || link.send(LinkDirection::AtoB, std::get<std::vector<std::byte>>(operationFrame))
                    != LinkSendResult::Accepted)
                return InMemoryPeerError::LinkFailure;
            auto receivedOperationFrame = link.receive(LinkDirection::AtoB);
            if (!receivedOperationFrame)
                return InMemoryPeerError::LinkFailure;
            auto decodedOperationFrame = decodeProtocolFrame(*receivedOperationFrame);
            const auto* framedOperation = std::get_if<DecodedFrame>(&decodedOperationFrame);
            if (framedOperation == nullptr || framedOperation->messageKind() != MessageKind::ReliableOperation)
                return InMemoryPeerError::FrameFailure;
            auto decodedOperation = decodeReliableOperation(framedOperation->payload());
            const auto* ownedOperation = std::get_if<ReliableOperation>(&decodedOperation);
            if (ownedOperation == nullptr
                || server->receiveReliableOperation(*ownedOperation) != ReliableOperationReceiveResult::Delivered)
                return InMemoryPeerError::ProtocolFailure;
            deliveredOperation = std::move(*ownedOperation);
            trace.push_back(InMemoryPeerTraceStep::ReliableOperationDelivered);

            auto snapshotPayload = encodeLatestWinsSnapshot(snapshot);
            auto snapshotFrame = encodeProtocolFrame(
                MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot, snapshotPayload);
            if (!std::holds_alternative<std::vector<std::byte>>(snapshotFrame)
                || link.send(LinkDirection::BtoA, std::get<std::vector<std::byte>>(snapshotFrame))
                    != LinkSendResult::Accepted)
                return InMemoryPeerError::LinkFailure;
            auto receivedSnapshotFrame = link.receive(LinkDirection::BtoA);
            if (!receivedSnapshotFrame)
                return InMemoryPeerError::LinkFailure;
            auto decodedSnapshotFrame = decodeProtocolFrame(*receivedSnapshotFrame);
            const auto* framedSnapshot = std::get_if<DecodedFrame>(&decodedSnapshotFrame);
            if (framedSnapshot == nullptr || framedSnapshot->messageKind() != MessageKind::LatestWinsSnapshot)
                return InMemoryPeerError::FrameFailure;
            auto decodedSnapshot = decodeLatestWinsSnapshot(framedSnapshot->payload());
            auto* ownedSnapshot = std::get_if<LatestWinsSnapshot>(&decodedSnapshot);
            if (ownedSnapshot == nullptr
                || client->receiveLatestWinsSnapshot(std::move(*ownedSnapshot))
                    != LatestWinsSnapshotReceiveResult::Applied)
                return InMemoryPeerError::ProtocolFailure;
            trace.push_back(InMemoryPeerTraceStep::LatestWinsSnapshotApplied);
            return InMemoryPeerError::None;
        }

        ManualClock clock{ MonotonicInstant::fromNanoseconds(0) };
        SessionId sessionId;
        SessionGeneration generation;
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability{ metrics, events };
        ImmediateProvider provider;
        InMemoryDuplexLink link;
        std::unique_ptr<ClientSessionStateMachine> client;
        std::unique_ptr<ServerSessionStateMachine> server;
        std::vector<InMemoryPeerTraceStep> trace;
        std::optional<ReliableOperation> deliveredOperation;
    };

    InMemoryPeer::InMemoryPeer(std::unique_ptr<Impl> impl) noexcept
        : mImpl(std::move(impl))
    {
    }

    InMemoryPeer::~InMemoryPeer() = default;

    std::variant<std::unique_ptr<InMemoryPeer>, InMemoryPeerError> InMemoryPeer::create(
        SessionId sessionId, SessionGeneration generation, PrincipalId principalId)
    {
        auto impl = Impl::create(sessionId, generation, principalId);
        if (const auto* failure = std::get_if<InMemoryPeerError>(&impl))
            return *failure;
        return std::unique_ptr<InMemoryPeer>(new InMemoryPeer(std::get<std::unique_ptr<Impl>>(std::move(impl))));
    }

    InMemoryPeerError InMemoryPeer::exchange(ReliableOperation operation, LatestWinsSnapshot snapshot)
    {
        return mImpl->exchange(std::move(operation), std::move(snapshot));
    }

    std::span<const InMemoryPeerTraceStep> InMemoryPeer::trace() const noexcept
    {
        return mImpl->trace;
    }

    const std::optional<ReliableOperation>& InMemoryPeer::deliveredOperation() const noexcept
    {
        return mImpl->deliveredOperation;
    }

    const std::optional<LatestWinsSnapshot>& InMemoryPeer::confirmedSnapshot() const noexcept
    {
        return mImpl->client->confirmedSnapshot();
    }
}
