#include <tes3mp/server_authentication.hpp>
#include <tes3mp/test_support/fault_injecting_link.hpp>
#include <tes3mp/test_support/manual_clock.hpp>
#include <tes3mp/test_support/test_runner.hpp>
#include <tes3mp/transport_gns.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <optional>
#include <ranges>
#include <string_view>
#include <thread>
#include <vector>

#include <steam/isteamnetworkingutils.h>
#include <steam/steamnetworkingsockets_flat.h>

namespace
{
    using namespace std::chrono_literals;

    bool check(bool condition, std::string_view message)
    {
        if (!condition)
            std::cerr << "FAILED: " << message << '\n';
        return condition;
    }

    struct ConnectionResult
    {
        TES3MP::ListenerId listener = TES3MP::ListenerId::initial();
        TES3MP::ConnectAttemptId attempt = TES3MP::ConnectAttemptId::initial();
        std::vector<TES3MP::TransportConnectionId> connections;
    };

    bool pollUntil(TES3MP::TransportRuntime& runtime, std::chrono::steady_clock::time_point deadline,
        const auto& predicate, std::vector<TES3MP::TransportEvent>& observed)
    {
        std::array<TES3MP::TransportEvent, 16> events;
        while (std::chrono::steady_clock::now() < deadline)
        {
            const auto result = runtime.poll(events);
            if (result.result == TES3MP::TransportResult::RuntimeFailed)
                return false;
            observed.insert(observed.end(), events.begin(), events.begin() + result.events);
            if (predicate(observed))
                return true;
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    bool receiveUntil(TES3MP::TransportRuntime& runtime, TES3MP::TransportConnectionId connection, std::size_t expected,
        std::vector<TES3MP::TransportMessage>& received, std::chrono::milliseconds timeout = 5s)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::array<TES3MP::TransportEvent, 16> events;
        std::array<TES3MP::TransportMessage, 16> messages;
        while (std::chrono::steady_clock::now() < deadline)
        {
            const auto polled = runtime.poll(events);
            if (polled.result == TES3MP::TransportResult::RuntimeFailed)
                return false;
            const auto drained = runtime.receive(connection, messages);
            if (drained.result != TES3MP::TransportResult::Accepted)
                return false;
            received.insert(received.end(), std::make_move_iterator(messages.begin()),
                std::make_move_iterator(messages.begin() + drained.messages));
            if (received.size() >= expected)
                return true;
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    bool channelExchange(
        TES3MP::TransportRuntime& runtime, TES3MP::TransportConnectionId client, TES3MP::TransportConnectionId server)
    {
        const std::array<std::array<std::byte, 3>, 3> reliable{ {
            { std::byte{ 1 }, std::byte{ 2 }, std::byte{ 3 } },
            { std::byte{ 4 }, std::byte{ 5 }, std::byte{ 6 } },
            { std::byte{ 7 }, std::byte{ 8 }, std::byte{ 9 } },
        } };
        const std::array<std::byte, 4> snapshot{ std::byte{ 10 }, std::byte{ 11 }, std::byte{ 12 }, std::byte{ 13 } };
        const std::array<std::byte, 2> pose{ std::byte{ 14 }, std::byte{ 15 } };
        for (const auto& message : reliable)
        {
            if (!check(runtime.send(client, TES3MP::TransportChannel::ReliableOrdered, message)
                        == TES3MP::TransportResult::Accepted,
                    "reliable channel send failed"))
                return false;
        }
        if (!check(runtime.send(server, TES3MP::TransportChannel::LatestWins, snapshot)
                    == TES3MP::TransportResult::Accepted,
                "latest-wins channel send failed"))
            return false;
        if (!check(runtime.send(server, TES3MP::TransportChannel::PresentationLatest, pose)
                    == TES3MP::TransportResult::Accepted,
                "presentation-latest channel send failed"))
            return false;

        std::vector<TES3MP::TransportMessage> serverMessages;
        std::vector<TES3MP::TransportMessage> clientMessages;
        if (!check(receiveUntil(runtime, server, reliable.size(), serverMessages), "reliable messages did not arrive"))
            return false;
        if (!check(receiveUntil(runtime, client, 2, clientMessages), "latest-wins messages did not arrive"))
            return false;
        for (std::size_t index = 0; index < reliable.size(); ++index)
        {
            if (!check(serverMessages[index].channel == TES3MP::TransportChannel::ReliableOrdered
                        && std::ranges::equal(serverMessages[index].bytes, reliable[index]),
                    "reliable channel did not preserve message order and boundaries"))
                return false;
        }
        const auto world = std::ranges::find_if(clientMessages, [&](const auto& message) {
            return message.channel == TES3MP::TransportChannel::LatestWins
                && std::ranges::equal(message.bytes, snapshot);
        });
        const auto presentation = std::ranges::find_if(clientMessages, [&](const auto& message) {
            return message.channel == TES3MP::TransportChannel::PresentationLatest
                && std::ranges::equal(message.bytes, pose);
        });
        return check(world != clientMessages.end() && presentation != clientMessages.end(),
            "latest-wins lanes did not preserve their distinct message boundaries");
    }

    class FixedClock final : public TES3MP::MonotonicClock
    {
    public:
        TES3MP::MonotonicInstant now() const noexcept override { return TES3MP::MonotonicInstant::fromNanoseconds(0); }
    };

    TES3MP::AuthenticationMaterial password()
    {
        constexpr std::array bytes{ std::byte{ 0x70 }, std::byte{ 0x61 }, std::byte{ 0x73 }, std::byte{ 0x73 } };
        return std::move(*TES3MP::AuthenticationMaterial::create(bytes));
    }

    TES3MP::ResumeTokenContext resumeContext()
    {
        TES3MP::ResumeTokenContext result;
        result.protocol.bytes.fill(std::byte{ 0x31 });
        result.content.bytes.fill(std::byte{ 0x51 });
        return result;
    }

    std::optional<TES3MP::TransportMessage> exchangeReliable(TES3MP::TransportRuntime& runtime,
        TES3MP::TransportConnectionId sender, TES3MP::TransportConnectionId receiver, std::span<const std::byte> bytes)
    {
        if (!check(runtime.send(sender, TES3MP::TransportChannel::ReliableOrdered, bytes)
                    == TES3MP::TransportResult::Accepted,
                "authentication send failed"))
            return std::nullopt;
        std::vector<TES3MP::TransportMessage> received;
        if (!check(receiveUntil(runtime, receiver, 1, received), "authentication message did not arrive")
            || !check(received[0].channel == TES3MP::TransportChannel::ReliableOrdered,
                "authentication message escaped the reliable channel"))
            return std::nullopt;
        return std::move(received[0]);
    }

    bool protectedJoinAndSingleUseResume(TES3MP::TransportRuntime& runtime, TES3MP::TransportConnectionId client,
        TES3MP::TransportConnectionId server, const TES3MP::AdmissionScopeId& scope)
    {
        auto crypto = TES3MP::makeProductionCredentialCrypto();
        auto policy = TES3MP::AuthenticationRateLimitPolicy::create(4, 4, 100, 100);
        FixedClock clock;
        auto limiter = policy ? TES3MP::AuthenticationRateLimiter::create(*policy, clock.now()) : nullptr;
        auto join = crypto ? TES3MP::JoinPasswordAuthenticationProvider::create(*crypto, password()) : nullptr;
        auto tokens = crypto ? TES3MP::ResumeTokenStore::create(*crypto, TES3MP::MinimumResumeTokenLifetimeMilliseconds)
                             : nullptr;
        if (!check(crypto && limiter && join && tokens, "production authentication composition failed"))
            return false;
        TES3MP::SharedServerAuthenticationService service(*limiter, *join, *tokens, clock);
        const auto context = resumeContext();

        auto joinRequest = TES3MP::AuthenticationRequest::join(password());
        auto joinWire = TES3MP::encodeAuthenticationRequest(joinRequest);
        auto deliveredJoin = exchangeReliable(runtime, client, server, joinWire);
        if (!deliveredJoin)
            return false;
        auto decodedJoin = TES3MP::decodeAuthenticationRequest(deliveredJoin->bytes);
        auto* joinInput = std::get_if<TES3MP::AuthenticationRequest>(&decodedJoin);
        if (!check(joinInput != nullptr, "protected join did not decode"))
            return false;
        auto joinOperation
            = service.begin({ TES3MP::AuthenticationAttemptId::initial(), TES3MP::SessionGeneration::initial() },
                TES3MP::ServerAuthenticationSubmission(std::move(*joinInput), scope, context));
        auto joinPoll = joinOperation->poll();
        auto* joinCompletion = std::get_if<TES3MP::AuthenticationCompletion>(&joinPoll);
        auto* initial = joinCompletion ? std::get_if<TES3MP::AuthenticatedAdmission>(&joinCompletion->result) : nullptr;
        if (!check(initial && !initial->isResume(), "protected join was not admitted"))
            return false;

        const auto session = *TES3MP::SessionId::fromValue(7);
        auto issued
            = service.issueInitial(initial->principal(), session, TES3MP::SessionGeneration::initial(), context);
        auto* accepted = std::get_if<TES3MP::AuthenticationAcceptedMessage>(&issued);
        if (!check(accepted != nullptr, "initial resume token was not issued"))
            return false;
        auto acceptedWire = TES3MP::encodeAuthenticationAccepted(*accepted);
        auto deliveredAccepted = exchangeReliable(runtime, server, client, acceptedWire);
        if (!deliveredAccepted)
            return false;
        auto decodedAccepted = TES3MP::decodeAuthenticationAccepted(deliveredAccepted->bytes);
        auto* clientAccepted = std::get_if<TES3MP::AuthenticationAcceptedMessage>(&decodedAccepted);
        if (!check(clientAccepted != nullptr, "initial accepted response did not decode"))
            return false;

        auto resumeRequest = TES3MP::AuthenticationRequest::resume(clientAccepted->takeToken());
        const auto resumeWire = TES3MP::encodeAuthenticationRequest(resumeRequest);
        auto deliveredResume = exchangeReliable(runtime, client, server, resumeWire);
        if (!deliveredResume)
            return false;
        auto decodedResume = TES3MP::decodeAuthenticationRequest(deliveredResume->bytes);
        auto* resumeInput = std::get_if<TES3MP::AuthenticationRequest>(&decodedResume);
        if (!check(resumeInput != nullptr, "resume request did not decode"))
            return false;
        auto resumeOperation
            = service.begin({ *TES3MP::AuthenticationAttemptId::fromValue(2), TES3MP::SessionGeneration::initial() },
                TES3MP::ServerAuthenticationSubmission(std::move(*resumeInput), scope, context));
        auto resumePoll = resumeOperation->poll();
        auto* resumeCompletion = std::get_if<TES3MP::AuthenticationCompletion>(&resumePoll);
        auto* resumed
            = resumeCompletion ? std::get_if<TES3MP::AuthenticatedAdmission>(&resumeCompletion->result) : nullptr;
        auto grant = resumed ? resumed->takeResumeGrant() : std::nullopt;
        if (!check(grant && resumed->principal() == initial->principal() && grant->sessionId() == session
                    && grant->priorGeneration() == TES3MP::SessionGeneration::initial()
                    && grant->nextGeneration() == *TES3MP::SessionGeneration::fromValue(2),
                "resume did not preserve identity and advance generation"))
            return false;
        auto rotated = grant->takeResponse();
        if (!check(rotated.has_value(), "resume did not rotate its token"))
            return false;
        auto rotatedWire = TES3MP::encodeAuthenticationAccepted(*rotated);
        if (!exchangeReliable(runtime, server, client, rotatedWire))
            return false;

        auto replayDelivery = exchangeReliable(runtime, client, server, resumeWire);
        if (!replayDelivery)
            return false;
        auto replayDecoded = TES3MP::decodeAuthenticationRequest(replayDelivery->bytes);
        auto* replayInput = std::get_if<TES3MP::AuthenticationRequest>(&replayDecoded);
        if (!check(replayInput != nullptr, "replayed resume request did not decode"))
            return false;
        auto replayOperation
            = service.begin({ *TES3MP::AuthenticationAttemptId::fromValue(3), TES3MP::SessionGeneration::initial() },
                TES3MP::ServerAuthenticationSubmission(std::move(*replayInput), scope, context));
        auto replayPoll = replayOperation->poll();
        auto* replayCompletion = std::get_if<TES3MP::AuthenticationCompletion>(&replayPoll);
        auto* rejected
            = replayCompletion ? std::get_if<TES3MP::AuthenticationRejected>(&replayCompletion->result) : nullptr;
        return check(rejected && rejected->reason == TES3MP::AuthenticationRejectionReason::Denied,
            "single-use resume replay was not generically denied");
    }

    bool setFaultProfile(float loss, float reorder, std::int32_t reorderMilliseconds)
    {
        return SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueFloat(
                   SteamNetworkingUtils(), k_ESteamNetworkingConfig_FakePacketLoss_Send, loss)
            && SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueFloat(
                SteamNetworkingUtils(), k_ESteamNetworkingConfig_FakePacketReorder_Send, reorder)
            && SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueInt32(
                SteamNetworkingUtils(), k_ESteamNetworkingConfig_FakePacketReorder_Time, reorderMilliseconds);
    }

    struct ResetFaultProfile
    {
        ~ResetFaultProfile() { setFaultProfile(0.0F, 0.0F, 0); }
    };

    bool deliveryClassesUnderFaults(
        TES3MP::TransportRuntime& runtime, TES3MP::TransportConnectionId client, TES3MP::TransportConnectionId server)
    {
        ResetFaultProfile reset;
        if (!check(setFaultProfile(8.0F, 20.0F, 20), "reliable fault profile configuration failed"))
            return false;
        constexpr std::size_t ReliableCount = 24;
        for (std::size_t index = 0; index < ReliableCount; ++index)
        {
            const std::array<std::byte, 2> message{ static_cast<std::byte>(index),
                static_cast<std::byte>(index ^ 0x5aU) };
            if (!check(runtime.send(client, TES3MP::TransportChannel::ReliableOrdered, message)
                        == TES3MP::TransportResult::Accepted,
                    "faulted reliable send failed"))
                return false;
        }
        std::vector<TES3MP::TransportMessage> ordered;
        if (!check(receiveUntil(runtime, server, ReliableCount, ordered, 15s),
                "reliable messages did not recover under loss and reordering"))
            return false;
        for (std::size_t index = 0; index < ReliableCount; ++index)
        {
            if (!check(ordered[index].channel == TES3MP::TransportChannel::ReliableOrdered
                        && ordered[index].bytes.size() == 2 && ordered[index].bytes[0] == static_cast<std::byte>(index),
                    "reliable lane reordered a message"))
                return false;
        }

        if (!check(setFaultProfile(100.0F, 0.0F, 0), "head-of-line loss profile configuration failed"))
            return false;
        const std::vector<std::byte> delayed(TES3MP::ReliableOrderedMaximumMessageBytes, std::byte{ 0x2d });
        if (!check(runtime.send(client, TES3MP::TransportChannel::ReliableOrdered, delayed)
                    == TES3MP::TransportResult::Accepted,
                "delayed reliable send failed"))
            return false;
        std::array<TES3MP::TransportEvent, 16> events;
        const auto lossDeadline = std::chrono::steady_clock::now() + 50ms;
        while (std::chrono::steady_clock::now() < lossDeadline)
        {
            if (runtime.poll(events).result == TES3MP::TransportResult::RuntimeFailed)
                return false;
            std::this_thread::sleep_for(1ms);
        }
        if (!check(setFaultProfile(0.0F, 0.0F, 0), "head-of-line recovery profile configuration failed"))
            return false;
        const std::array<std::byte, 3> newest{ std::byte{ 0x4e }, std::byte{ 0x45 }, std::byte{ 0x57 } };
        if (!check(
                runtime.send(client, TES3MP::TransportChannel::LatestWins, newest) == TES3MP::TransportResult::Accepted,
                "latest-wins bypass send failed"))
            return false;
        std::vector<TES3MP::TransportMessage> bypassed;
        if (!check(receiveUntil(runtime, server, 2, bypassed, 15s),
                "delivery classes did not recover after the delayed reliable fragment"))
            return false;
        return check(bypassed[0].channel == TES3MP::TransportChannel::LatestWins
                && std::ranges::equal(bypassed[0].bytes, newest)
                && bypassed[1].channel == TES3MP::TransportChannel::ReliableOrdered && bypassed[1].bytes == delayed,
            "delayed reliable fragment head-of-line blocked the newer snapshot");
    }

    bool deterministicFaultHarnessOverRealSockets(
        TES3MP::TransportRuntime& runtime, TES3MP::TransportConnectionId client, TES3MP::TransportConnectionId server)
    {
        using namespace TES3MP::TestSupport;

        ManualClock clock(TES3MP::MonotonicInstant::fromNanoseconds(0));
        const LinkBudget budget{ 64, 4096 };
        auto link = InMemoryDuplexLink::create(budget, budget);
        const auto profile = FaultProfile::create(1'000'000, 2'000'000, 4'000'000, 0, FaultRateScale, 32, 2048);
        const auto reliable = FaultChannelId::fromValue(1).value();
        const auto latest = FaultChannelId::fromValue(2).value();
        const std::array configurations{
            FaultPathConfiguration{ { LinkDirection::AtoB, reliable }, *profile },
            FaultPathConfiguration{ { LinkDirection::AtoB, latest }, *profile },
            FaultPathConfiguration{ { LinkDirection::BtoA, reliable }, *profile },
            FaultPathConfiguration{ { LinkDirection::BtoA, latest }, *profile },
        };
        auto faults = FaultInjectingLink::create(clock, 0x66362d7265616cULL, std::move(*link), configurations);
        if (!check(faults != nullptr, "deterministic real-socket fault harness was not created"))
            return false;

        const std::array<std::byte, 3> reliableMessage{ std::byte{ 0x52 }, std::byte{ 0x45 }, std::byte{ 0x4c } };
        const std::array<std::byte, 3> latestMessage{ std::byte{ 0x4c }, std::byte{ 0x41 }, std::byte{ 0x54 } };
        if (!check(faults->send({ LinkDirection::AtoB, reliable }, reliableMessage) == FaultSendResult::Accepted
                    && faults->send({ LinkDirection::AtoB, latest }, latestMessage) == FaultSendResult::Accepted
                    && faults->send({ LinkDirection::BtoA, reliable }, reliableMessage) == FaultSendResult::Accepted
                    && faults->send({ LinkDirection::BtoA, latest }, latestMessage) == FaultSendResult::Accepted,
                "deterministic real-socket messages were not scheduled"))
            return false;
        if (!check(faults->pendingMessages({ LinkDirection::AtoB, reliable }) == 2
                    && faults->pendingMessages({ LinkDirection::AtoB, latest }) == 2
                    && faults->pendingMessages({ LinkDirection::BtoA, reliable }) == 2
                    && faults->pendingMessages({ LinkDirection::BtoA, latest }) == 2,
                "deterministic duplication schedule was not retained"))
            return false;

        clock.advance(8'000'000);
        const auto pumped = faults->pump();
        if (!check(pumped.deliveredMessages == 8 && pumped.deliveredBytes == 24,
                "deterministic fault schedule did not release the expected transcript"))
            return false;

        while (auto message = faults->receive(LinkDirection::AtoB))
        {
            const auto channel = message->front() == reliableMessage.front() ? TES3MP::TransportChannel::ReliableOrdered
                                                                             : TES3MP::TransportChannel::LatestWins;
            if (!check(runtime.send(client, channel, *message) == TES3MP::TransportResult::Accepted,
                    "deterministically faulted client message did not enter the real adapter"))
                return false;
        }
        while (auto message = faults->receive(LinkDirection::BtoA))
        {
            const auto channel = message->front() == reliableMessage.front() ? TES3MP::TransportChannel::ReliableOrdered
                                                                             : TES3MP::TransportChannel::LatestWins;
            if (!check(runtime.send(server, channel, *message) == TES3MP::TransportResult::Accepted,
                    "deterministically faulted server message did not enter the real adapter"))
                return false;
        }

        std::vector<TES3MP::TransportMessage> atServer;
        std::vector<TES3MP::TransportMessage> atClient;
        if (!check(receiveUntil(runtime, server, 4, atServer),
                "deterministically faulted client transcript did not cross real sockets")
            || !check(receiveUntil(runtime, client, 4, atClient),
                "deterministically faulted server transcript did not cross real sockets"))
            return false;
        const auto transcriptMatches = [&](const auto& transcript) {
            return transcript.size() == 4
                && std::ranges::count_if(transcript,
                       [&](const auto& message) {
                           return message.channel == TES3MP::TransportChannel::ReliableOrdered
                               && std::ranges::equal(message.bytes, reliableMessage);
                       })
                == 2
                && std::ranges::count_if(transcript,
                       [&](const auto& message) {
                           return message.channel == TES3MP::TransportChannel::LatestWins
                               && std::ranges::equal(message.bytes, latestMessage);
                       })
                == 2;
        };
        return check(transcriptMatches(atServer) && transcriptMatches(atClient),
            "real adapter changed the deterministic fault transcript or channel mapping");
    }

    bool establish(std::string_view host)
    {
        const auto limits = TES3MP::TransportLimits::create(1, 8, 8, 128);
        if (!check(limits.has_value(), "approved transport limits rejected"))
            return false;
        auto factory = TES3MP::makeGameNetworkingSocketsTransport(*limits);
        if (!check(static_cast<bool>(factory), "verified transport factory failed"))
            return false;

        auto listenerEndpoint = TES3MP::ListenerEndpoint::create("127.0.0.1", 0);
        auto listener = factory.runtime->startListener(*listenerEndpoint);
        if (listener.result != TES3MP::TransportResult::Accepted)
            std::cerr << "listener admission result=" << static_cast<int>(listener.result) << '\n';
        if (!check(listener.result == TES3MP::TransportResult::Accepted && listener.id.has_value(),
                "loopback listener was not admitted"))
            return false;

        std::vector<TES3MP::TransportEvent> observed;
        const bool bound = pollUntil(
            *factory.runtime, std::chrono::steady_clock::now() + 3s,
            [](const auto& values) {
                return std::ranges::any_of(values, [](const auto& event) {
                    return event.kind == TES3MP::TransportEventKind::ListenerStarted && event.boundEndpoint.has_value()
                        && event.boundEndpoint->port() != 0;
                });
            },
            observed);
        if (!check(bound, "listener did not report its numeric ephemeral endpoint"))
            return false;
        const auto started = std::ranges::find_if(
            observed, [](const auto& event) { return event.kind == TES3MP::TransportEventKind::ListenerStarted; });
        const auto endpoint = TES3MP::ConnectionEndpoint::create(host, started->boundEndpoint->port());
        if (!check(endpoint.has_value(), "loopback connection endpoint rejected"))
            return false;
        auto attempt = factory.runtime->connect(*endpoint);
        if (!check(attempt.result == TES3MP::TransportResult::Accepted && attempt.id.has_value(),
                "loopback connection was not admitted"))
            return false;

        const bool connected = pollUntil(
            *factory.runtime, std::chrono::steady_clock::now() + 8s,
            [](const auto& values) {
                bool client = false;
                bool server = false;
                for (const auto& event : values)
                {
                    client |= event.kind == TES3MP::TransportEventKind::ConnectSucceeded;
                    server |= event.kind == TES3MP::TransportEventKind::ConnectionAccepted;
                }
                return client && server;
            },
            observed);
        if (!check(connected, "encrypted loopback connection did not establish"))
            return false;

        std::vector<TES3MP::TransportConnectionId> connections;
        std::optional<TES3MP::TransportConnectionId> clientConnection;
        std::optional<TES3MP::TransportConnectionId> serverConnection;
        for (const auto& event : observed)
        {
            if ((event.kind == TES3MP::TransportEventKind::ConnectSucceeded
                    || event.kind == TES3MP::TransportEventKind::ConnectionAccepted)
                && event.connection)
            {
                if (!check(event.security == TES3MP::TransportSecurity::EncryptedUnauthenticated,
                        "connection event made an invalid security claim"))
                    return false;
                if (!check(event.admissionScope.has_value()
                            == (event.kind == TES3MP::TransportEventKind::ConnectionAccepted),
                        "admission scope escaped its accepted-inbound event"))
                    return false;
                connections.push_back(*event.connection);
                if (event.kind == TES3MP::TransportEventKind::ConnectSucceeded)
                    clientConnection = event.connection;
                else
                    serverConnection = event.connection;
            }
        }
        if (!check(connections.size() == 2 && connections[0] != connections[1],
                "client/server library handles did not receive distinct owned identities"))
            return false;
        if (!check(clientConnection && serverConnection, "connection roles were not retained")
            || !channelExchange(*factory.runtime, *clientConnection, *serverConnection))
            return false;
        const auto acceptedEvent = std::ranges::find_if(
            observed, [](const auto& event) { return event.kind == TES3MP::TransportEventKind::ConnectionAccepted; });
        if (host == "127.0.0.1"
            && (!check(acceptedEvent != observed.end() && acceptedEvent->admissionScope.has_value(),
                    "authentication loopback has no admission scope")
                || !protectedJoinAndSingleUseResume(
                    *factory.runtime, *clientConnection, *serverConnection, *acceptedEvent->admissionScope)))
            return false;
        if (host == "127.0.0.1" && !deliveryClassesUnderFaults(*factory.runtime, *clientConnection, *serverConnection))
            return false;
        if (host == "127.0.0.1"
            && !deterministicFaultHarnessOverRealSockets(*factory.runtime, *clientConnection, *serverConnection))
            return false;

        const std::array<std::byte, 1> oneByte{ std::byte{ 1 } };
        const std::array<std::byte, 0> empty{};
        const auto invalidChannel = static_cast<TES3MP::TransportChannel>(255);
        if (!check(factory.runtime->send(*clientConnection, invalidChannel, oneByte)
                    == TES3MP::TransportResult::InvalidInput,
                "unknown channel was admitted"))
            return false;
        if (!check(factory.runtime->send(*clientConnection, TES3MP::TransportChannel::ReliableOrdered, empty)
                    == TES3MP::TransportResult::InvalidInput,
                "empty transport message was admitted"))
            return false;
        const std::vector<std::byte> oversized(TES3MP::LatestWinsMaximumMessageBytes + 1);
        if (!check(factory.runtime->send(*clientConnection, TES3MP::TransportChannel::LatestWins, oversized)
                    == TES3MP::TransportResult::MessageTooLarge,
                "oversized latest-wins message was admitted"))
            return false;
        std::array<TES3MP::TransportMessage, TES3MP::TransportRuntime::MaxMessagesPerReceive + 1> excessiveDrain;
        if (!check(factory.runtime->receive(*clientConnection, excessiveDrain).result
                    == TES3MP::TransportResult::InvalidInput,
                "over-bound receive drain was admitted"))
            return false;

        if (!check(factory.runtime->stopListener(*listener.id) == TES3MP::TransportResult::Accepted,
                "listener stop failed"))
            return false;
        if (!check(factory.runtime->stopListener(*listener.id) == TES3MP::TransportResult::AlreadyFinalized,
                "repeated listener stop was not idempotent"))
            return false;

        for (const auto connection : connections)
        {
            if (!check(factory.runtime->close(connection, TES3MP::TransportCloseMode::Abort)
                        == TES3MP::TransportResult::Accepted,
                    "connection abort failed"))
                return false;
            if (!check(factory.runtime->close(connection, TES3MP::TransportCloseMode::Abort)
                        == TES3MP::TransportResult::AlreadyFinalized,
                    "repeated connection abort was not idempotent"))
                return false;
        }
        if (!check(factory.runtime->shutdown() == TES3MP::TransportResult::Accepted, "runtime shutdown failed"))
            return false;
        return check(factory.runtime->shutdown() == TES3MP::TransportResult::AlreadyFinalized,
            "repeated runtime shutdown was not idempotent");
    }

    bool cancellationAndAttemptCapacity()
    {
        auto factory = TES3MP::makeGameNetworkingSocketsTransport(*TES3MP::TransportLimits::create(1, 8, 8, 128));
        if (!check(static_cast<bool>(factory), "cancellation runtime factory failed"))
            return false;
        const auto concurrent
            = TES3MP::makeGameNetworkingSocketsTransport(*TES3MP::TransportLimits::create(1, 8, 8, 128));
        if (!check(!concurrent && concurrent.failure == TES3MP::TransportFactoryFailure::RuntimeAlreadyActive,
                "concurrent runtime did not return its stable factory failure"))
            return false;
        constexpr std::size_t ConfiguredPendingAttempts = 8;
        std::vector<TES3MP::ConnectAttemptId> attempts;
        for (std::size_t index = 0; index < ConfiguredPendingAttempts; ++index)
        {
            const auto endpoint
                = TES3MP::ConnectionEndpoint::create("127.0.0.1", static_cast<std::uint16_t>(9 + index));
            const auto attempt = factory.runtime->connect(*endpoint);
            if (!check(attempt.result == TES3MP::TransportResult::Accepted && attempt.id,
                    "bounded numeric attempt was not admitted"))
                return false;
            attempts.push_back(*attempt.id);
        }
        const auto excess = factory.runtime->connect(*TES3MP::ConnectionEndpoint::create("127.0.0.1", 99));
        if (!check(excess.result == TES3MP::TransportResult::AtCapacity && !excess.id,
                "ninth logical attempt bypassed the hard ceiling"))
            return false;
        for (const auto attempt : attempts)
        {
            if (!check(factory.runtime->cancelConnect(attempt) == TES3MP::TransportResult::Accepted,
                    "numeric attempt cancellation failed"))
                return false;
            if (!check(factory.runtime->cancelConnect(attempt) == TES3MP::TransportResult::AlreadyFinalized,
                    "repeated numeric attempt cancellation was not idempotent"))
                return false;
        }
        std::array<TES3MP::TransportEvent, 16> events;
        const auto polled = factory.runtime->poll(events);
        if (!check(polled.events == attempts.size(), "numeric cancellation did not emit exactly one event per attempt"))
            return false;
        for (std::size_t index = 0; index < polled.events; ++index)
        {
            if (!check(events[index].kind == TES3MP::TransportEventKind::ConnectCancelled,
                    "numeric cancellation emitted the wrong terminal event"))
                return false;
        }

        const auto dns = factory.runtime->connect(*TES3MP::ConnectionEndpoint::create("cancelled.invalid", 25565));
        if (!check(dns.result == TES3MP::TransportResult::Accepted && dns.id, "DNS attempt was not admitted"))
            return false;
        if (!check(factory.runtime->cancelConnect(*dns.id) == TES3MP::TransportResult::Accepted,
                "DNS attempt cancellation failed"))
            return false;
        const auto dnsPoll = factory.runtime->poll(events);
        return check(dnsPoll.events == 1 && events[0].kind == TES3MP::TransportEventKind::ConnectCancelled,
            "DNS cancellation did not emit exactly one terminal event");
    }

    bool stoppedListenerRejectsDelayedAccept()
    {
        auto factory = TES3MP::makeGameNetworkingSocketsTransport(*TES3MP::TransportLimits::create(1, 8, 8, 128));
        if (!check(static_cast<bool>(factory), "listener-stop runtime factory failed"))
            return false;
        const auto listener = factory.runtime->startListener(*TES3MP::ListenerEndpoint::create("127.0.0.1", 0));
        if (!check(listener.result == TES3MP::TransportResult::Accepted && listener.id,
                "listener-stop fixture was not admitted"))
            return false;

        std::array<TES3MP::TransportEvent, 16> events;
        const auto initial = factory.runtime->poll(events);
        if (!check(initial.events == 1 && events[0].boundEndpoint,
                "listener-stop fixture did not report its bound endpoint"))
            return false;
        const auto endpoint = TES3MP::ConnectionEndpoint::create("127.0.0.1", events[0].boundEndpoint->port());
        const auto attempt = factory.runtime->connect(*endpoint);
        if (!check(attempt.result == TES3MP::TransportResult::Accepted && attempt.id,
                "listener-stop fixture connection was not admitted"))
            return false;
        if (!check(factory.runtime->stopListener(*listener.id) == TES3MP::TransportResult::Accepted,
                "listener stop during pending handshake failed"))
            return false;

        const auto deadline = std::chrono::steady_clock::now() + 250ms;
        while (std::chrono::steady_clock::now() < deadline)
        {
            const auto polled = factory.runtime->poll(events);
            if (!check(polled.result != TES3MP::TransportResult::RuntimeFailed, "listener stop caused runtime failure"))
                return false;
            for (std::size_t index = 0; index < polled.events; ++index)
            {
                if (!check(events[index].kind != TES3MP::TransportEventKind::ConnectionAccepted,
                        "delayed accept targeted a stopped listener"))
                    return false;
            }
            std::this_thread::sleep_for(1ms);
        }
        const auto cancelled = factory.runtime->cancelConnect(*attempt.id);
        return check(
            cancelled == TES3MP::TransportResult::Accepted || cancelled == TES3MP::TransportResult::AlreadyFinalized,
            "listener-stop fixture attempt did not reach a bounded terminal state");
    }

    bool eventOverflowFailsClosed()
    {
        auto factory = TES3MP::makeGameNetworkingSocketsTransport(*TES3MP::TransportLimits::create(1, 8, 8, 1));
        if (!check(static_cast<bool>(factory), "overflow runtime factory failed"))
            return false;
        const auto listener = factory.runtime->startListener(*TES3MP::ListenerEndpoint::create("127.0.0.1", 0));
        if (!check(listener.result == TES3MP::TransportResult::Accepted, "overflow listener was not admitted"))
            return false;
        if (!check(factory.runtime->shutdown() == TES3MP::TransportResult::RuntimeFailed,
                "retained-event overflow did not terminally fail shutdown"))
            return false;
        std::array<TES3MP::TransportEvent, 2> events;
        const auto polled = factory.runtime->poll(events);
        return check(polled.result == TES3MP::TransportResult::RuntimeFailed && polled.events == 1
                && events[0].kind == TES3MP::TransportEventKind::RuntimeFailed
                && events[0].failure == TES3MP::TransportFailure::EventCapacityExceeded,
            "overflow did not retain one closed runtime-failure result");
    }
}

TES3MP_TEST_CASE("transport.gns.contracts")
{
    TES3MP_REQUIRE(establish("127.0.0.1"));
    TES3MP_REQUIRE(establish("localhost"));
    TES3MP_REQUIRE(cancellationAndAttemptCapacity());
    TES3MP_REQUIRE(stoppedListenerRejectsDelayedAccept());
    TES3MP_REQUIRE(eventOverflowFailsClosed());
}
