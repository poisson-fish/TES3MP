#include <tes3mp/client_session_runtime.hpp>
#include <tes3mp/headless_client_session.hpp>
#include <tes3mp/test_support/manual_clock.hpp>
#include <tes3mp/test_support/scripted_fake_client.hpp>
#include <tes3mp/test_support/test_runner.hpp>

#include <array>
#include <cstdlib>
#include <string_view>
#include <cstdio>
#include <source_location>

namespace
{
    void require(bool value, std::source_location where = std::source_location::current())
    {
        if (!value)
        {
            std::fprintf(stderr, "headless client check failed at line %u\n", where.line());
            std::abort();
        }
    }
    template <class Value>
    Value value(std::uint64_t raw)
    {
        return *Value::fromValue(raw);
    }
    template <class T, class... Alternatives>
    T checked(std::variant<Alternatives...> input, std::source_location where = std::source_location::current())
    {
        require(std::holds_alternative<T>(input), where);
        return std::get<T>(std::move(input));
    }
    TES3MP::ResumeToken resumeToken(std::byte byte)
    {
        std::array<std::byte, TES3MP::ResumeTokenBytes> bytes{};
        bytes.fill(byte);
        return std::move(*TES3MP::ResumeToken::create(bytes));
    }
    class FakeRuntime final : public TES3MP::TransportRuntime
    {
    public:
        TES3MP::TransportAdmission<TES3MP::ListenerId> startListener(const TES3MP::ListenerEndpoint&) override
        {
            return {};
        }
        TES3MP::TransportResult stopListener(TES3MP::ListenerId) override { return TES3MP::TransportResult::UnknownId; }
        TES3MP::TransportAdmission<TES3MP::ConnectAttemptId> connect(const TES3MP::ConnectionEndpoint&) override
        {
            if (!acceptConnect)
                return { TES3MP::TransportResult::NotReady, std::nullopt };
            return { TES3MP::TransportResult::Accepted, TES3MP::ConnectAttemptId::initial() };
        }
        TES3MP::TransportResult cancelConnect(TES3MP::ConnectAttemptId) override
        {
            return TES3MP::TransportResult::Accepted;
        }
        TES3MP::TransportResult send(
            TES3MP::TransportConnectionId, TES3MP::TransportChannel channel, std::span<const std::byte> bytes) override
        {
            sentChannel = channel;
            sent.assign(bytes.begin(), bytes.end());
            return TES3MP::TransportResult::Accepted;
        }
        TES3MP::TransportReceiveResult receive(
            TES3MP::TransportConnectionId, std::span<TES3MP::TransportMessage> output) override
        {
            const auto count = inbound.size() < output.size() ? inbound.size() : output.size();
            for (std::size_t index = 0; index < count; ++index)
                output[index] = std::move(inbound[index]);
            inbound.clear();
            return { TES3MP::TransportResult::Accepted, count };
        }
        TES3MP::TransportResult close(TES3MP::TransportConnectionId, TES3MP::TransportCloseMode) override
        {
            return TES3MP::TransportResult::Accepted;
        }
        TES3MP::TransportPollResult poll(std::span<TES3MP::TransportEvent> output) override
        {
            if (fail)
                return { TES3MP::TransportResult::RuntimeFailed, 0 };
            if (!emit)
                return { TES3MP::TransportResult::Accepted, 0 };
            emit = false;
            output[0] = { TES3MP::TransportEventKind::ConnectSucceeded, TES3MP::TransportFailure::None, std::nullopt,
                TES3MP::ConnectAttemptId::initial(), TES3MP::TransportConnectionId::initial() };
            return { TES3MP::TransportResult::Accepted, 1 };
        }
        TES3MP::TransportResult shutdown() override { return TES3MP::TransportResult::Accepted; }
        bool emit = true;
        bool fail = false;
        bool acceptConnect = true;
        std::vector<TES3MP::TransportMessage> inbound;
        std::vector<std::byte> sent;
        std::optional<TES3MP::TransportChannel> sentChannel;
    };

    void playerControlsBackpressure()
    {
        using namespace TES3MP;
        FakeRuntime transport;
        TestSupport::ManualClock clock(MonotonicInstant::fromNanoseconds(0));
        auto client = checked<std::unique_ptr<ClientSessionRuntime>>(ClientSessionRuntime::create(
            transport, clock, *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000),
            SessionGeneration::initial(), OutboundQueuePolicy{}));
        const auto offer = checked<CapabilityOffer>(CapabilityOffer::create(currentProtocolVersionRange(), {}, {}));
        const auto hello = ClientHello::fromOffer(offer);
        const auto server = checked<ServerHello>(negotiateClientHello(hello, offer));
        require(client->start(*ConnectionEndpoint::create("127.0.0.1", 25565), hello,
            AuthenticationRequest::join(*AuthenticationMaterial::create({}))) == HeadlessClientResult::Accepted);
        require(client->advance().action == ClientSessionAction::SendClientHello);
        const auto receive = [&](MessageClass cls, MessageKind kind, std::vector<std::byte> bytes, TransportChannel lane) {
            transport.inbound.push_back({lane, checked<std::vector<std::byte>>(encodeProtocolFrame(cls, kind, bytes))});
        };
        receive(MessageClass::SessionControl, MessageKind::ServerHello, encodeServerHello(server), TransportChannel::ReliableOrdered);
        require(client->advance().result == ClientRuntimeResult::Accepted);
        receive(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
            encodeAuthenticationAccepted(AuthenticationAcceptedMessage::create(resumeToken(std::byte{8}), 5000).value()),
            TransportChannel::ReliableOrdered);
        require(client->advance().result == ClientRuntimeResult::Accepted);
        const auto sid = value<SessionId>(1);
        const auto generation = SessionGeneration::initial();
        const auto player = value<PlayerId>(1);
        const auto entity = value<EntityId>(1);
        const auto baseline = checked<ReliableInterestBaseline>(ReliableInterestBaseline::create(
            sid, generation, CanonicalRevision::initial(), CanonicalStateVersion::initial(), ServerTick::initial(), {}));
        receive(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
            encodeReliableInterestBaseline(baseline), TransportChannel::ReliableOrdered);
        const auto zero = Turn32::fromValue(0);
        const auto snapshot = [&](uint64_t revision, uint64_t consumed) {
            const std::array entries{SpatialEntitySnapshot(value<ServerTick>(revision), player, entity,
                value<AppearanceId>(1), value<EntityRevision>(revision), value<AuthorityEpoch>(1),
                Transform(CellId::interior(value<CellSpaceId>(1)), Position3(0,0,0), Orientation3(zero,zero,zero)),
                LinearVelocity3(0,0,0))};
            PlayerPhysicsBaseline physics; physics.consumedCommand = consumed; physics.grounded = true;
            return LatestWinsSnapshot(LatestWinsSnapshotHeader(sid, generation, player, entity,
                value<CanonicalRevision>(revision), {}), checked<SpatialWorldView>(SpatialWorldView::create(entries)), physics);
        };
        receive(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
            encodeLatestWinsSnapshot(snapshot(1,0)), TransportChannel::LatestWins);
        require(client->advance().result == ClientRuntimeResult::Accepted);
        const LocomotionIntent held(LocomotionMode::Run, zero, PlayerMovementControls{0,1024,0,zero,false});
        const LocomotionIntent jump(LocomotionMode::Walk, zero, PlayerMovementControls{0,0,0,zero,true});
        for (size_t i = 1; i <= MaximumRetainedLocomotionInputs; ++i)
        {
            const auto queued = client->queueLocomotionIntent(held);
            require(queued.result == ClientRuntimeResult::Accepted && queued.sequence == value<CommandSequence>(i));
        }
        // Flush and simulate complete unreliable packet loss of all 64 samples.
        require(client->flushOutbound() == ClientRuntimeResult::Accepted);
        require(transport.sentChannel == TransportChannel::PlayerControlLatest && !transport.sent.empty());
        const auto latestControlFrame = transport.sent;
        transport.sent.clear();
        transport.sentChannel.reset();
        clock.advance(100'000'000); // 100 ms so latest-wins control token bucket refills.
        for (size_t i = 0; i < 8; ++i)
        {
            const auto blocked = client->queueLocomotionIntent(jump);
            require(blocked.result == ClientRuntimeResult::QueueRejected && !blocked.sequence);
        }
        // Backpressure must re-offer the newest retained unreliable control sample
        // so packet loss or a transient server stall cannot permanently deadlock movement.
        require(client->flushOutbound() == ClientRuntimeResult::Accepted);
        require(transport.sentChannel == TransportChannel::PlayerControlLatest
            && transport.sent == latestControlFrame);
        require(client->session().stateMachine().state() == ClientSessionState::Established);
        const auto full = client->reconcileLocalPresentation();
        require(full && full->physicsReplay.size() == MaximumRetainedLocomotionInputs);
        receive(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
            encodeLatestWinsSnapshot(snapshot(2, MaximumRetainedLocomotionInputs)), TransportChannel::LatestWins);
        require(client->advance().result == ClientRuntimeResult::Accepted);
        const auto retired = client->reconcileLocalPresentation();
        require(retired && retired->physicsReplay.empty());
        const auto resumed = client->queueLocomotionIntent(jump);
        require(resumed.result == ClientRuntimeResult::Accepted
            && resumed.sequence == value<CommandSequence>(MaximumRetainedLocomotionInputs + 1));
        const auto replay = client->reconcileLocalPresentation();
        require(replay && replay->physicsReplay.size() == 1 && replay->physicsReplay[0].intent() == jump);
        std::puts("PASS player-controls-backpressure: bounded stall, session retained, latest jump retried after acknowledgement");
    }

    void earlyNativeSnapshot()
    {
        using namespace TES3MP;
        FakeRuntime transport;
        TestSupport::ManualClock clock(MonotonicInstant::fromNanoseconds(0));
        const auto timeouts = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
        const auto queues = *OutboundQueuePolicy::create(64, 512 * 1024, 8, 4, 8, 1, 4, 1, 8, 250);
        auto client = checked<std::unique_ptr<ClientSessionRuntime>>(
            ClientSessionRuntime::create(transport, clock, timeouts, SessionGeneration::initial(), queues));
        auto offer = checked<CapabilityOffer>(CapabilityOffer::create(currentProtocolVersionRange(), {}, {}));
        auto hello = ClientHello::fromOffer(offer);
        auto serverHello = checked<ServerHello>(negotiateClientHello(hello, offer));
        require(client->start(*ConnectionEndpoint::create("127.0.0.1", 25565), std::move(hello),
            AuthenticationRequest::join(*AuthenticationMaterial::create({}))) == HeadlessClientResult::Accepted);
        require(client->advance().action == ClientSessionAction::SendClientHello);
        const auto receive = [&](MessageClass cls, MessageKind kind, std::vector<std::byte> payload, TransportChannel channel) {
            transport.inbound.push_back({channel, checked<std::vector<std::byte>>(encodeProtocolFrame(cls, kind, payload))});
        };
        receive(MessageClass::SessionControl, MessageKind::ServerHello, encodeServerHello(serverHello), TransportChannel::ReliableOrdered);
        require(client->advance().result == ClientRuntimeResult::Accepted);
        require(client->session().stateMachine().state() == ClientSessionState::AwaitingAuthenticationResult);
        const PublicActorEquipmentMember actor{ value<ContainerId>(0x8000000000000001ull), {} };
        const NativeActorMotion motion{ actor.actor.value(), 1, {1, 2, 3}, {}, 0 };
        const auto equipment = checked<LatestWinsEquipmentSnapshot>(LatestWinsEquipmentSnapshot::create(
            value<SessionId>(1), SessionGeneration::initial(), value<ServerTick>(1), CanonicalRevision::initial(),
            {}, std::span(&actor, 1), std::span(&motion, 1)));
        std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> earlySkills{};
        for (std::size_t i = 0; i < earlySkills.size(); ++i)
            earlySkills[i] = { static_cast<ReplicatedCombatSkill>(i), 5.f, 0.f };
        const auto combat = checked<LatestWinsCombatSnapshot>(LatestWinsCombatSnapshot::create(
            value<SessionId>(1), SessionGeneration::initial(), value<ServerTick>(1), CanonicalRevision::initial(),
            value<PlayerId>(1), CombatRevision::initial(), 50.f, 50.f, 100.f, 100.f, 50.f, 50.f, false, {}, earlySkills));
        receive(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsCombatSnapshot,
            encodeLatestWinsCombatSnapshot(combat), TransportChannel::LatestWins);
        receive(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsEquipmentSnapshot,
            encodeLatestWinsEquipmentSnapshot(equipment), TransportChannel::LatestWins);
        const auto early = client->advance();
        require(early.result == ClientRuntimeResult::Accepted && !early.equipmentSnapshotApplied
            && !early.combatSnapshotApplied
            && client->session().stateMachine().state() == ClientSessionState::AwaitingAuthenticationResult
            && !client->session().stateMachine().sessionId());
        const auto accepted = AuthenticationAcceptedMessage::create(resumeToken(std::byte{8}), 5000).value();
        receive(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
            encodeAuthenticationAccepted(accepted), TransportChannel::ReliableOrdered);
        require(client->advance().result == ClientRuntimeResult::Accepted);
        const auto established = client->advance();
        require(established.result == ClientRuntimeResult::Accepted && established.equipmentSnapshotApplied
            && established.combatSnapshotApplied
            && client->session().stateMachine().confirmedEquipmentSnapshot() == equipment
            && client->confirmedCombatSnapshot() == combat);
        std::puts("PASS early-native-snapshot: no pre-authentication mutation, accepted after authentication");
    }
}

TES3MP_TEST_CASE("client_session.player_controls_backpressure")
{
    playerControlsBackpressure();
}

TES3MP_TEST_CASE("client_session.early_native_snapshot")
{
    earlyNativeSnapshot();
}

TES3MP_TEST_CASE("client_session.headless_and_runtime")
{
    using namespace TES3MP;
    FakeRuntime runtime;
    TestSupport::ManualClock clock(MonotonicInstant::fromNanoseconds(0));
    const auto policy = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
    auto created = HeadlessClientSession::create(runtime, clock, policy, SessionGeneration::initial());
    require(std::holds_alternative<std::unique_ptr<HeadlessClientSession>>(created));
    auto session = std::get<std::unique_ptr<HeadlessClientSession>>(std::move(created));
    const auto endpoint = *ConnectionEndpoint::create("127.0.0.1", 25565);
    require(session->connect(endpoint) == HeadlessClientResult::Accepted);
    require(session->connect(endpoint) == HeadlessClientResult::AlreadyStarted);
    require(session->pump().action == ClientSessionAction::SendClientHello);
    require(session->connection().has_value());

    auto versions = currentProtocolVersionRange();
    auto clientOffer = std::get<CapabilityOffer>(CapabilityOffer::create(versions, {}, {}));
    auto serverOffer = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(versions), {}, {}));
    auto hello = negotiateClientHello(ClientHello::fromOffer(std::move(clientOffer)), serverOffer);
    require(session->handle(ClientServerHelloReceived{ std::get<ServerHello>(std::move(hello)) }).action
        == ClientSessionAction::AuthenticationInputReady);
    require(session->handle(ClientAuthenticationSubmitted{}).accepted());
    require(session->handle(ClientAuthenticationAccepted{}).action == ClientSessionAction::SessionEstablished);
    const auto sessionId = value<SessionId>(1);
    const auto playerId = value<PlayerId>(1);
    const auto entityId = value<EntityId>(1);
    require(session->bindEstablishedSession(sessionId) == ClientSessionBindingResult::Bound);

    const std::array enterChanges{ ObservationChange{ playerId, entityId, ObservationChangeKind::Enter } };
    auto entered = std::get<ReliableObservationBatch>(ReliableObservationBatch::create(
        sessionId, SessionGeneration::initial(), CanonicalRevision::initial(), enterChanges));
    require(session->receiveReliableObservationBatch(entered) == ReliableObservationReceiveResult::BaselineMissing);
    const std::array<InterestMember, 0> emptyMembers{};
    auto baseline
        = std::get<ReliableInterestBaseline>(ReliableInterestBaseline::create(sessionId, SessionGeneration::initial(),
            CanonicalRevision::initial(), CanonicalStateVersion::initial(), ServerTick::initial(), emptyMembers));
    require(session->receiveReliableInterestBaseline(baseline) == ReliableInterestBaselineReceiveResult::Applied);
    require(session->receiveReliableInterestBaseline(baseline)
        == ReliableInterestBaselineReceiveResult::IdenticalDuplicate);
    require(session->receiveReliableObservationBatch(entered) == ReliableObservationReceiveResult::Applied);
    require(session->observedPlayers().size() == 1);
    require(session->receiveReliableObservationBatch(entered) == ReliableObservationReceiveResult::IdenticalDuplicate);
    const auto revisionOne = *CanonicalRevision::initial().next();
    const std::array secondEnter{ ObservationChange{
        value<PlayerId>(2), value<EntityId>(2), ObservationChangeKind::Enter } };
    auto wrongSession = std::get<ReliableObservationBatch>(
        ReliableObservationBatch::create(value<SessionId>(2), SessionGeneration::initial(), revisionOne, secondEnter));
    require(session->receiveReliableObservationBatch(std::move(wrongSession))
        == ReliableObservationReceiveResult::SessionMismatch);
    auto wrongGeneration = std::get<ReliableObservationBatch>(
        ReliableObservationBatch::create(sessionId, *SessionGeneration::initial().next(), revisionOne, secondEnter));
    require(session->receiveReliableObservationBatch(std::move(wrongGeneration))
        == ReliableObservationReceiveResult::GenerationMismatch);
    const std::array badLeave{ ObservationChange{ playerId, value<EntityId>(2), ObservationChangeKind::Leave } };
    auto contradictory = std::get<ReliableObservationBatch>(
        ReliableObservationBatch::create(sessionId, SessionGeneration::initial(), revisionOne, badLeave));
    require(session->receiveReliableObservationBatch(std::move(contradictory))
        == ReliableObservationReceiveResult::ContradictoryChange);
    require(session->observedPlayers().size() == 1);
    auto second = std::get<ReliableObservationBatch>(
        ReliableObservationBatch::create(sessionId, SessionGeneration::initial(), revisionOne, secondEnter));
    require(session->receiveReliableObservationBatch(std::move(second)) == ReliableObservationReceiveResult::Applied);
    require(session->observedPlayers().size() == 2);
    auto stale = std::get<ReliableObservationBatch>(ReliableObservationBatch::create(
        sessionId, SessionGeneration::initial(), CanonicalRevision::initial(), enterChanges));
    require(session->receiveReliableObservationBatch(std::move(stale)) == ReliableObservationReceiveResult::StaleTick);
    const std::array sameTickLeave{ ObservationChange{ playerId, entityId, ObservationChangeKind::Leave } };
    auto sameTick = std::get<ReliableObservationBatch>(
        ReliableObservationBatch::create(sessionId, SessionGeneration::initial(), revisionOne, sameTickLeave));
    require(session->receiveReliableObservationBatch(std::move(sameTick))
        == ReliableObservationReceiveResult::ContradictorySameTick);
    require(session->observedPlayers().size() == 2);

    TestSupport::FakeClientScript script;
    require(script.addPump() && script.addClose());
    TestSupport::ScriptedFakeClient driver(*session);
    require(driver.execute(script, ServerTick::initial()));
    const auto first = driver.timelineNdjson();
    require(first && first->find("secret") == std::string::npos);
    require(driver.timeline().size() == 2);

    FakeRuntime replayRuntime;
    replayRuntime.emit = false;
    auto replayCreated = HeadlessClientSession::create(replayRuntime, clock, policy, SessionGeneration::initial());
    auto replaySession = std::get<std::unique_ptr<HeadlessClientSession>>(std::move(replayCreated));
    TestSupport::ScriptedFakeClient replayDriver(*replaySession);
    require(replayDriver.execute(script, ServerTick::initial()));
    require(replayDriver.timeline().size() == driver.timeline().size());
    for (std::size_t index = 0; index < driver.timeline().size(); ++index)
        require(replayDriver.timeline()[index] == driver.timeline()[index]);

    TestSupport::FakeClientScript bounded;
    for (std::size_t i = 0; i < TestSupport::FakeClientScript::MaximumSteps; ++i)
        require(bounded.addPump());
    require(!bounded.addPump());

    FakeRuntime failedRuntime;
    failedRuntime.fail = true;
    auto failedCreated = HeadlessClientSession::create(failedRuntime, clock, policy, SessionGeneration::initial());
    auto failed = std::get<std::unique_ptr<HeadlessClientSession>>(std::move(failedCreated));
    require(failed->pump().result == HeadlessClientResult::TransportFailed);
    require(failed->stateMachine().state() == ClientSessionState::Closed);

    FakeRuntime timeoutRuntime;
    timeoutRuntime.emit = false;
    TestSupport::ManualClock timeoutClock(MonotonicInstant::fromNanoseconds(0));
    auto timeoutCreated
        = HeadlessClientSession::create(timeoutRuntime, timeoutClock, policy, SessionGeneration::initial());
    auto timeoutSession = std::get<std::unique_ptr<HeadlessClientSession>>(std::move(timeoutCreated));
    require(timeoutSession->connect(endpoint) == HeadlessClientResult::Accepted);
    require(timeoutClock.advance(1'000'000));
    const auto timedOut = timeoutSession->pump();
    require(timedOut.result == HeadlessClientResult::TransportFailed
        && timedOut.action == ClientSessionAction::SessionTimedOut && !timeoutSession->attempt()
        && !timeoutSession->connection() && timeoutSession->stateMachine().state() == ClientSessionState::TimedOut);

    FakeRuntime runtimeTimeoutTransport;
    runtimeTimeoutTransport.emit = false;
    TestSupport::ManualClock runtimeTimeoutClock(MonotonicInstant::fromNanoseconds(0));
    const auto timeoutQueuePolicy = OutboundQueuePolicy::create(64, 512 * 1024, 8, 4, 8, 1, 4, 1, 8, 250);
    require(timeoutQueuePolicy.has_value());
    auto runtimeTimeoutCreated = ClientSessionRuntime::create(
        runtimeTimeoutTransport, runtimeTimeoutClock, policy, SessionGeneration::initial(), *timeoutQueuePolicy);
    auto runtimeTimeout = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(runtimeTimeoutCreated));
    auto timeoutVersions = currentProtocolVersionRange();
    auto timeoutOffer = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(timeoutVersions), {}, {}));
    auto timeoutMaterial = AuthenticationMaterial::create({});
    require(runtimeTimeout->start(endpoint, ClientHello::fromOffer(std::move(timeoutOffer)),
                AuthenticationRequest::join(std::move(*timeoutMaterial)))
        == HeadlessClientResult::Accepted);
    require(runtimeTimeoutClock.advance(1'000'000));
    const auto runtimeTimedOut = runtimeTimeout->advance();
    require(runtimeTimedOut.result == ClientRuntimeResult::TransportFailed
        && runtimeTimedOut.action == ClientSessionAction::SessionTimedOut);

    FakeRuntime runtimeTransport;
    const auto runtimeQueuePolicy = OutboundQueuePolicy::create(64, 512 * 1024, 8, 4, 8, 1, 4, 1, 8, 250);
    require(runtimeQueuePolicy.has_value());
    auto runtimeCreated = ClientSessionRuntime::create(
        runtimeTransport, clock, policy, SessionGeneration::initial(), *runtimeQueuePolicy);
    require(std::holds_alternative<std::unique_ptr<ClientSessionRuntime>>(runtimeCreated));
    auto clientRuntime = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(runtimeCreated));
    require(clientRuntime->flushOutbound() == ClientRuntimeResult::Accepted);
    auto runtimeVersions = currentProtocolVersionRange();
    auto runtimeServerOffer = std::get<CapabilityOffer>(CapabilityOffer::create(runtimeVersions, {}, {}));
    auto runtimeClientOffer = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(runtimeVersions), {}, {}));
    const std::array credentialBytes{ std::byte{ 7 } };
    auto credential = AuthenticationMaterial::create(credentialBytes);
    require(credential.has_value());
    require(clientRuntime->start(endpoint, ClientHello::fromOffer(std::move(runtimeClientOffer)),
                AuthenticationRequest::join(std::move(*credential)))
        == HeadlessClientResult::Accepted);
    require(clientRuntime->advance().action == ClientSessionAction::SendClientHello);
    require(clientRuntime->flushOutbound() == ClientRuntimeResult::Accepted);
    auto sentHello = decodeProtocolFrame(runtimeTransport.sent);
    require(std::holds_alternative<DecodedFrame>(sentHello)
        && std::get<DecodedFrame>(sentHello).messageKind() == MessageKind::ClientHello);

    runtimeClientOffer = std::get<CapabilityOffer>(CapabilityOffer::create(runtimeVersions, {}, {}));
    auto negotiated = negotiateClientHello(ClientHello::fromOffer(std::move(runtimeClientOffer)), runtimeServerOffer);
    auto serverHelloPayload = encodeServerHello(std::get<ServerHello>(std::move(negotiated)));
    auto serverHelloFrame
        = encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ServerHello, serverHelloPayload);
    runtimeTransport.inbound.push_back(
        { TransportChannel::ReliableOrdered, std::get<std::vector<std::byte>>(std::move(serverHelloFrame)) });
    auto advanced = clientRuntime->advance();
    require(advanced.result == ClientRuntimeResult::Accepted
        && clientRuntime->session().stateMachine().state() == ClientSessionState::AwaitingAuthenticationResult);
    require(clientRuntime->flushOutbound() == ClientRuntimeResult::Accepted);
    auto sentAuthentication = decodeProtocolFrame(runtimeTransport.sent);
    require(std::holds_alternative<DecodedFrame>(sentAuthentication)
        && std::get<DecodedFrame>(sentAuthentication).messageKind() == MessageKind::AuthenticationRequest);

    const std::array helloPayload{ std::byte{ 1 } };
    runtimeTransport.sent.clear();
    require(clientRuntime->queue(MessageClass::SessionControl, MessageKind::ClientHello, helloPayload)
        == ClientRuntimeResult::Accepted);
    require(runtimeTransport.sent.empty());
    require(clientRuntime->flushOutbound() == ClientRuntimeResult::Accepted);
    require(runtimeTransport.sentChannel == TransportChannel::ReliableOrdered && !runtimeTransport.sent.empty());

    runtimeTransport.inbound.push_back({ TransportChannel::LatestWins, runtimeTransport.sent });
    require(clientRuntime->drainInbound().result == ClientRuntimeResult::ProtocolRejected);
    require(clientRuntime->session().stateMachine().state() == ClientSessionState::Closed);
    require(clientRuntime->queue(MessageClass::SessionControl, MessageKind::ClientHello, helloPayload)
        == ClientRuntimeResult::Accepted);
    require(clientRuntime->flushOutbound() == ClientRuntimeResult::NotConnected);

    FakeRuntime orderedRuntime;
    auto orderedCreated = ClientSessionRuntime::create(
        orderedRuntime, clock, policy, SessionGeneration::initial(), *runtimeQueuePolicy);
    auto ordered = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(orderedCreated));
    auto orderedVersions = currentProtocolVersionRange();
    auto orderedClientOffer = std::get<CapabilityOffer>(CapabilityOffer::create(orderedVersions, {}, {}));
    auto orderedServerOffer = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(orderedVersions), {}, {}));
    auto orderedMaterial = AuthenticationMaterial::create({});
    require(ordered->start(endpoint, ClientHello::fromOffer(std::move(orderedClientOffer)),
                AuthenticationRequest::join(std::move(*orderedMaterial)))
        == HeadlessClientResult::Accepted);
    require(ordered->advance().action == ClientSessionAction::SendClientHello);
    require(ordered->flushOutbound() == ClientRuntimeResult::Accepted);
    auto orderedNegotiated = negotiateClientHello(
        std::get<ClientHello>(
            decodeClientHello(std::get<DecodedFrame>(decodeProtocolFrame(orderedRuntime.sent)).payload())),
        orderedServerOffer);
    auto orderedHelloFrame = encodeProtocolFrame(MessageClass::SessionControl, MessageKind::ServerHello,
        encodeServerHello(std::get<ServerHello>(std::move(orderedNegotiated))));
    orderedRuntime.inbound.push_back(
        { TransportChannel::ReliableOrdered, std::get<std::vector<std::byte>>(std::move(orderedHelloFrame)) });
    require(ordered->advance().result == ClientRuntimeResult::Accepted);
    require(ordered->flushOutbound() == ClientRuntimeResult::Accepted);

    auto accepted
        = AuthenticationAcceptedMessage::create(resumeToken(std::byte{ 1 }), MinimumResumeTokenLifetimeMilliseconds,
            std::nullopt, CharacterLifecycle::NewCharacter, CharacterProfileRevision::initial());
    auto acceptedFrame = encodeProtocolFrame(
        MessageClass::SessionControl, MessageKind::AuthenticationAccepted, encodeAuthenticationAccepted(*accepted));
    ReliableCharacterProfile profile{ value<SessionId>(1), SessionGeneration::initial(), value<PlayerId>(1),
        CharacterConfirmationResult::Confirmed, CharacterProfile::fresh() };
    auto profileFrame = encodeProtocolFrame(MessageClass::ReliableOperation, MessageKind::ReliableCharacterProfile,
        encodeReliableCharacterProfile(profile));
    const auto zeroTurn = Turn32::fromValue(0);
    const std::array entries{ SpatialEntitySnapshot(ServerTick::initial(), value<PlayerId>(1), value<EntityId>(1),
        value<AppearanceId>(1), EntityRevision::initial(), AuthorityEpoch::initial(),
        Transform(CellId::interior(value<CellSpaceId>(1)), Position3(61, -135, 24),
            Orientation3(zeroTurn, zeroTurn, zeroTurn)),
        LinearVelocity3(0, 0, 0)) };
    auto world = std::get<SpatialWorldView>(SpatialWorldView::create(entries));
    LatestWinsSnapshot snapshot(LatestWinsSnapshotHeader(value<SessionId>(1), SessionGeneration::initial(),
                                    value<PlayerId>(1), value<EntityId>(1), CanonicalRevision::initial(), std::nullopt),
        std::move(world));
    auto snapshotFrame = encodeProtocolFrame(
        MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot, encodeLatestWinsSnapshot(snapshot));
    orderedRuntime.inbound.push_back(
        { TransportChannel::ReliableOrdered, std::get<std::vector<std::byte>>(std::move(acceptedFrame)) });
    orderedRuntime.inbound.push_back(
        { TransportChannel::ReliableOrdered, std::get<std::vector<std::byte>>(std::move(profileFrame)) });
    orderedRuntime.inbound.push_back(
        { TransportChannel::LatestWins, std::get<std::vector<std::byte>>(std::move(snapshotFrame)) });
    const auto orderedAdvance = ordered->advance();
    require(orderedAdvance.result == ClientRuntimeResult::Accepted && orderedAdvance.characterProfileApplied
        && ordered->confirmedCharacterProfile()
        && ordered->confirmedCharacterProfile()->playerId == value<PlayerId>(1));

    FakeRuntime retryRuntime;
    retryRuntime.acceptConnect = false;
    auto retryCreated
        = ClientSessionRuntime::create(retryRuntime, clock, policy, SessionGeneration::initial(), *runtimeQueuePolicy);
    auto retry = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(retryCreated));
    std::array<std::byte, ResumeTokenBytes> retryTokenBytes{};
    retryTokenBytes.fill(std::byte{ 9 });
    auto retryToken = ResumeToken::create(retryTokenBytes);
    runtimeVersions = currentProtocolVersionRange();
    runtimeClientOffer = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(runtimeVersions), {}, {}));
    require(retry->start(endpoint, ClientHello::fromOffer(std::move(runtimeClientOffer)),
                AuthenticationRequest::resume(std::move(*retryToken)))
        != HeadlessClientResult::Accepted);
    require(retry->takeUnsubmittedResumeToken().has_value());
    require(!retry->takeUnsubmittedResumeToken());

    // Scalable wire client reconstruction & compact upstream controls proof.
    {
        FakeRuntime scalableTransport;
        auto scCreated = ClientSessionRuntime::create(
            scalableTransport, clock, policy, SessionGeneration::initial(), *runtimeQueuePolicy);
        auto sc = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(scCreated));
        auto scOffer = std::get<CapabilityOffer>(CapabilityOffer::create(currentProtocolVersionRange(), {}, {}));
        auto scMat = AuthenticationMaterial::create({});
        require(sc->start(endpoint, ClientHello::fromOffer(scOffer),
                    AuthenticationRequest::join(std::move(*scMat)))
            == HeadlessClientResult::Accepted);
        require(sc->advance().action == ClientSessionAction::SendClientHello);
        require(sc->flushOutbound() == ClientRuntimeResult::Accepted);
        auto scNeg = negotiateClientHello(
            std::get<ClientHello>(
                decodeClientHello(std::get<DecodedFrame>(decodeProtocolFrame(scalableTransport.sent)).payload())),
            scOffer);
        scalableTransport.inbound.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
                MessageKind::ServerHello, encodeServerHello(std::get<ServerHello>(std::move(scNeg))))) });
        require(sc->advance().result == ClientRuntimeResult::Accepted);
        require(sc->flushOutbound() == ClientRuntimeResult::Accepted);

        const auto cell = CellId::exterior(value<CellSpaceId>(1), -2, -9);
        auto scAcc = AuthenticationAcceptedMessage::create(resumeToken(std::byte{ 7 }),
            MinimumResumeTokenLifetimeMilliseconds, std::nullopt, CharacterLifecycle::EstablishedCharacter,
            CharacterProfileRevision::initial());
        const std::array interestMembers{ InterestMember{ value<PlayerId>(1), value<EntityId>(1) },
            InterestMember{ value<PlayerId>(2), value<EntityId>(2) } };
        auto scInterest = std::get<ReliableInterestBaseline>(ReliableInterestBaseline::create(value<SessionId>(1),
            SessionGeneration::initial(), value<CanonicalRevision>(1), CanonicalStateVersion::initial(),
            value<ServerTick>(1), interestMembers));
        const InventoryBaselineHeader invHdr{ value<SessionId>(1), SessionGeneration::initial(), value<ServerTick>(1),
            value<CanonicalRevision>(1), 0, 1 };
        auto scPInv = std::get<ReliablePlayerInventoryBaseline>(ReliablePlayerInventoryBaseline::create(
            invHdr, value<PlayerId>(1), InventoryRevision::initial(), {}, {}));
        auto scCInv = std::get<ReliableContainerInventoryBaseline>(ReliableContainerInventoryBaseline::create(invHdr,
            value<ContainerId>(10), cell, Position3(10, 20, 30), ContainerRevision::initial(), 0, {}, {}));
        const NativeDoorSnapshot door0{ (std::uint64_t{ 1 } << 63u) | 42u, 1u, 0.f, 0.033f, 0u, false, 0u, 1u };
        const std::array initialDoors{ door0 };
        auto scGround = std::get<ReliableGroundItemBaseline>(ReliableGroundItemBaseline::create(
            invHdr, cell, {}, {}, {}, true, {}, initialDoors, {}, {}));
        ReliableEquipmentUpdate scEq;
        scEq.serverTick = value<ServerTick>(1);
        scEq.canonicalRevision = value<CanonicalRevision>(1);
        scEq.completeBaseline = true;
        PublicEquipmentMember eqM{ value<PlayerId>(1) };
        eqM.slots[0] = value<ItemPrototypeId>(55);
        scEq.members.push_back(eqM);
        std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> skills{};
        for (std::size_t i = 0; i < skills.size(); ++i)
            skills[i] = { static_cast<ReplicatedCombatSkill>(i), 25.f, 0.1f };
        scEq.selfSkills = skills;

        scalableTransport.inbound.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::SessionControl,
                MessageKind::AuthenticationAccepted, encodeAuthenticationAccepted(*scAcc))) });
        scalableTransport.inbound.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ReliableInterestBaseline, encodeReliableInterestBaseline(scInterest))) });
        scalableTransport.inbound.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ReliablePlayerInventoryBaseline, encodeReliablePlayerInventoryBaseline(scPInv))) });
        scalableTransport.inbound.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ReliableContainerInventoryBaseline, encodeReliableContainerInventoryBaseline(scCInv))) });
        scalableTransport.inbound.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ReliableGroundItemBaseline, encodeReliableGroundItemBaseline(scGround))) });
        scalableTransport.inbound.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ReliableEquipmentUpdate, encodeReliableEquipmentUpdate(scEq))) });

        // An unseeded NPC-only CompactWorldSnapshotChunk arriving before initial spatial binding
        // must be ignored cleanly rather than rejecting the session or advancing mLastAppliedCompactTick.
        CompactNpcMotionDelta earlyNpc{ (std::uint64_t{ 1 } << 63u) | 99u, 1u, { 5.f, 10.f, 0.f }, { 0.f, 0.f, 0.f }, 0.f };
        CompactWorldSnapshotChunk unseeded{ value<ServerTick>(1), value<CanonicalRevision>(1), 0, 1, std::nullopt, {},
            { earlyNpc }, {}, {} };
        scalableTransport.inbound.push_back({ TransportChannel::LatestWins,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::LatestWinsSnapshot,
                MessageKind::CompactWorldSnapshotChunk, encodeCompactWorldSnapshotChunk(unseeded))) });
        const auto adv0 = sc->advance();
        require(adv0.result == ClientRuntimeResult::Accepted && !adv0.snapshotApplied
            && !sc->session().stateMachine().confirmedSnapshot());

        // A delta-only selfSpatial chunk (missing entityId/cell, e.g., after resume when an earlier
        // seeded tick was coalesced or lost) must also be skipped cleanly rather than fatally rejecting.
        CompactWorldSelfHeader deltaOnlySelfHeader;
        CompactPlayerSpatialDelta deltaOnlySelf;
        deltaOnlySelf.playerId = value<PlayerId>(1);
        deltaOnlySelf.position = Position3(1024, 2048, 0);
        deltaOnlySelf.exactLocal = true;
        deltaOnlySelfHeader.selfSpatial = deltaOnlySelf;
        CompactWorldSnapshotChunk unseededDeltaSelf{ value<ServerTick>(1), value<CanonicalRevision>(1), 0, 1,
            deltaOnlySelfHeader, {}, { earlyNpc }, {}, {} };
        scalableTransport.inbound.push_back({ TransportChannel::LatestWins,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::LatestWinsSnapshot,
                MessageKind::CompactWorldSnapshotChunk, encodeCompactWorldSnapshotChunk(unseededDeltaSelf))) });
        const auto adv0b = sc->advance();
        require(adv0b.result == ClientRuntimeResult::Accepted && !adv0b.snapshotApplied
            && !sc->session().stateMachine().confirmedSnapshot());

        // Send a 2-chunk CompactWorldSnapshotChunk carrying self + remote peer + NPC motion + combat.
        CompactWorldSelfHeader sh;
        CompactPlayerSpatialDelta selfD;
        selfD.playerId = value<PlayerId>(1);
        selfD.entityId = value<EntityId>(1);
        selfD.appearanceId = value<AppearanceId>(1);
        selfD.entityRevision = EntityRevision::initial();
        selfD.authorityEpoch = AuthorityEpoch::initial();
        selfD.cell = cell;
        selfD.position = Position3(1024, 2048, 0);
        selfD.exactLocal = true;
        sh.selfSpatial = selfD;
        sh.selfCombat = CompactCombatVitalsDelta{ 1, 1, 1, false, 80.f, 100.f, 90.f, 100.f, 40.f, 50.f, std::nullopt };

        CompactPlayerSpatialDelta peerD;
        peerD.playerId = value<PlayerId>(2);
        peerD.entityId = value<EntityId>(2);
        peerD.appearanceId = value<AppearanceId>(1);
        peerD.entityRevision = EntityRevision::initial();
        peerD.authorityEpoch = AuthorityEpoch::initial();
        peerD.cell = cell;
        peerD.position = Position3(4096, 2048, 0);
        const Orientation3 exactPeerOrientation(
            Turn32::fromValue(0xF956B021u), Turn32::fromValue(0u), Turn32::fromValue(0x03E66804u));
        peerD.orientation = exactPeerOrientation;
        CompactNpcMotionDelta npcD{ (std::uint64_t{ 1 } << 63u) | 99u, 1u, { 10.f, 20.f, 0.f }, { 1.f, 0.f, 0.f }, 0.5f };
        CompactCombatVitalsDelta peerCombat{ 1, 2, 1, false, 70.f, 100.f, 80.f, 100.f, 30.f, 50.f, std::nullopt };
        CompactWorldSnapshotChunk c0{ value<ServerTick>(1), value<CanonicalRevision>(1), 0, 2, sh, { peerD }, {}, {},
            {} };
        CompactWorldSnapshotChunk c1{ value<ServerTick>(1), value<CanonicalRevision>(1), 1, 2, std::nullopt, {},
            { npcD }, { peerCombat }, {} };
        scalableTransport.inbound.push_back({ TransportChannel::LatestWins,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::LatestWinsSnapshot,
                MessageKind::CompactWorldSnapshotChunk, encodeCompactWorldSnapshotChunk(c0))) });
        scalableTransport.inbound.push_back({ TransportChannel::LatestWins,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::LatestWinsSnapshot,
                MessageKind::CompactWorldSnapshotChunk, encodeCompactWorldSnapshotChunk(c1))) });

        const auto adv1 = sc->advance();
        require(adv1.result == ClientRuntimeResult::Accepted && adv1.snapshotApplied && adv1.equipmentSnapshotApplied
            && adv1.combatSnapshotApplied && sc->session().stateMachine().inventoryReplicationComplete());
        require(sc->session().stateMachine().confirmedSnapshot()->view().entries().size() == 2);
        require(sc->session().stateMachine().confirmedEquipmentSnapshot()->motions.size() == 1);
        require(sc->session().stateMachine().confirmedContainerInventoryBaselines().size() == 1);
        require(sc->confirmedCombatSnapshot() && sc->confirmedCombatSnapshot()->selfHealth() == 80.f
            && sc->confirmedCombatSnapshot()->players().size() == 1
            && sc->confirmedCombatSnapshot()->selfSkills()[0].value == 25.f);

        // A full authoritative LatestWinsSnapshot at the same canonical revision (e.g., from a resync)
        // must cleanly upgrade a lossy compact-synthesized snapshot without triggering ContradictorySameTick.
        const std::array resyncEntries{
            SpatialEntitySnapshot(value<ServerTick>(2), value<PlayerId>(1), value<EntityId>(1),
                value<AppearanceId>(1), EntityRevision::initial(), AuthorityEpoch::initial(),
                Transform(cell, Position3(1024, 2048, 0), Orientation3(Turn32::fromValue(0), Turn32::fromValue(0), Turn32::fromValue(0))),
                LinearVelocity3(0, 0, 0), LocomotionMode::Walk),
            SpatialEntitySnapshot(value<ServerTick>(2), value<PlayerId>(2), value<EntityId>(2),
                value<AppearanceId>(1), EntityRevision::initial(), AuthorityEpoch::initial(),
                Transform(cell, Position3(4096, 2048, 0), exactPeerOrientation),
                LinearVelocity3(0, 0, 0), LocomotionMode::Walk),
        };
        const LatestWinsSnapshot resyncFull(
            LatestWinsSnapshotHeader(value<SessionId>(1), SessionGeneration::initial(), value<PlayerId>(1),
                value<EntityId>(1), value<CanonicalRevision>(1), std::nullopt),
            std::get<SpatialWorldView>(SpatialWorldView::create(resyncEntries)));
        scalableTransport.inbound.push_back({ TransportChannel::LatestWins,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::LatestWinsSnapshot,
                MessageKind::LatestWinsSnapshot, encodeLatestWinsSnapshot(resyncFull))) });
        const auto advResync = sc->advance();
        require(advResync.result == ClientRuntimeResult::Accepted && advResync.snapshotApplied);
        require(sc->session().stateMachine().confirmedSnapshot()->view().entries()[1].transform().orientation()
            == exactPeerOrientation);

        // Door state update must update door in-place, keep containers, and NOT set groundItemsApplied.
        NativeDoorSnapshot door1 = door0;
        door1.angle = 1.25f;
        door1.direction = 1;
        ReliableDoorStateUpdate doorUpd{ value<ServerTick>(2), value<CanonicalRevision>(2), cell, { door1 } };
        scalableTransport.inbound.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ReliableDoorStateUpdate, encodeReliableDoorStateUpdate(doorUpd))) });
        const auto advDoor = sc->advance();
        require(advDoor.result == ClientRuntimeResult::Accepted && advDoor.doorStateApplied
            && !advDoor.groundItemsApplied
            && sc->session().stateMachine().confirmedGroundItemBaseline()->doors[0].angle == 1.25f
            && sc->session().stateMachine().confirmedContainerInventoryBaselines().size() == 1);

        // Ground cell patch with removedContainers must prune only the removed container in-cell.
        auto scCInv2 = std::get<ReliableContainerInventoryBaseline>(ReliableContainerInventoryBaseline::create(invHdr,
            value<ContainerId>(11), cell, Position3(30, 20, 30), ContainerRevision::initial(), 0, {}, {}));
        scalableTransport.inbound.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ReliableContainerInventoryBaseline, encodeReliableContainerInventoryBaseline(scCInv2))) });
        require(sc->advance().result == ClientRuntimeResult::Accepted
            && sc->session().stateMachine().confirmedContainerInventoryBaselines().size() == 2);

        ReliableGroundCellPatch patch;
        patch.serverTick = value<ServerTick>(3);
        patch.canonicalRevision = value<CanonicalRevision>(3);
        patch.cell = cell;
        patch.nativeWorld = true;
        patch.doors = { door1 };
        patch.removedContainers = { value<ContainerId>(10) };
        scalableTransport.inbound.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ReliableGroundCellPatch, encodeReliableGroundCellPatch(patch))) });
        const auto advPatch = sc->advance();
        require(advPatch.result == ClientRuntimeResult::Accepted && advPatch.groundItemsApplied
            && sc->session().stateMachine().confirmedContainerInventoryBaselines().size() == 1
            && sc->session().stateMachine().confirmedContainerInventoryBaselines()[0].container == value<ContainerId>(11));

        // Simulate UDP loss of chunk 0 carrying removedCombatPlayers / removedCombatActors:
        // first add combat actor 99 via compact chunk, then drop unreliable removals and send ONLY
        // reliable ObservationBatch(Leave peer 2) + reliable EquipmentUpdate(removedActors={99}).
        CompactCombatVitalsDelta actorCombat{ 2, (std::uint64_t{ 1 } << 63u) | 99u, 2, false, 60.f, 100.f, 80.f, 100.f,
            20.f, 50.f, std::nullopt };
        CompactWorldSnapshotChunk cActor{ value<ServerTick>(4), value<CanonicalRevision>(4), 0, 1, std::nullopt, {}, {},
            { actorCombat }, {} };
        scalableTransport.inbound.push_back({ TransportChannel::LatestWins,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::LatestWinsSnapshot,
                MessageKind::CompactWorldSnapshotChunk, encodeCompactWorldSnapshotChunk(cActor))) });
        const auto advActor = sc->advance();
        require(advActor.result == ClientRuntimeResult::Accepted && advActor.combatSnapshotApplied
            && sc->confirmedCombatSnapshot()->actors().size() == 1
            && sc->confirmedCombatSnapshot()->players().size() == 1);

        const std::array leaveChanges{ ObservationChange{ value<PlayerId>(2), value<EntityId>(2),
            ObservationChangeKind::Leave } };
        auto leaveBatch = std::get<ReliableObservationBatch>(ReliableObservationBatch::create(
            value<SessionId>(1), SessionGeneration::initial(), value<CanonicalRevision>(4), leaveChanges));
        ReliableEquipmentUpdate actorRemovalEq;
        actorRemovalEq.serverTick = value<ServerTick>(4);
        actorRemovalEq.canonicalRevision = value<CanonicalRevision>(4);
        actorRemovalEq.completeBaseline = false;
        actorRemovalEq.removedActors = { value<ContainerId>((std::uint64_t{ 1 } << 63u) | 99u) };
        scalableTransport.inbound.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ReliableObservationBatch, encodeReliableObservationBatch(leaveBatch))) });
        scalableTransport.inbound.push_back({ TransportChannel::ReliableOrdered,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::ReliableOperation,
                MessageKind::ReliableEquipmentUpdate, encodeReliableEquipmentUpdate(actorRemovalEq))) });
        const auto advPrune = sc->advance();
        require(advPrune.result == ClientRuntimeResult::Accepted && advPrune.combatSnapshotApplied
            && sc->confirmedCombatSnapshot()->players().empty()
            && sc->confirmedCombatSnapshot()->actors().empty()
            && sc->confirmedCombatSnapshot()->presentation().size() == 1
            && sc->session().stateMachine().confirmedEquipmentSnapshot()->members.size() == 1);

        // Upstream PlayerMovementControls must emit CompactPlayerControls with redundant unacked samples!
        const PlayerMovementControls ctrl{ 0, 1024, 0, Turn32::fromValue(0), false, 0, 0 };
        const LocomotionIntent li(LocomotionMode::Run, Turn32::fromValue(0x1000u), ctrl);
        require(sc->queueLocomotionIntent(li).result == ClientRuntimeResult::Accepted);
        require(sc->flushOutbound() == ClientRuntimeResult::Accepted);
        const auto f1 = decodeProtocolFrame(scalableTransport.sent);
        require(std::holds_alternative<DecodedFrame>(f1)
            && std::get<DecodedFrame>(f1).messageKind() == MessageKind::CompactPlayerControls
            && scalableTransport.sent.size() <= 44);
        require(sc->queueLocomotionIntent(li).result == ClientRuntimeResult::Accepted);
        require(sc->flushOutbound() == ClientRuntimeResult::Accepted);
        const auto f2 = decodeProtocolFrame(scalableTransport.sent);
        require(std::holds_alternative<DecodedFrame>(f2)
            && std::get<DecodedFrame>(f2).messageKind() == MessageKind::CompactPlayerControls);
        const auto decodedCtrl = decodeCompactPlayerControls(std::get<DecodedFrame>(f2).payload());
        require(decodedCtrl && decodedCtrl->samples.size() == 2 && scalableTransport.sent.size() <= 62);

        // After upgrading to a full snapshot at revision 4, a contradictory second full snapshot at revision 4
        // must still be rejected fail-closed.
        const std::array fullRev4Entries{
            SpatialEntitySnapshot(value<ServerTick>(5), value<PlayerId>(1), value<EntityId>(1),
                value<AppearanceId>(1), EntityRevision::initial(), AuthorityEpoch::initial(),
                Transform(cell, Position3(1024, 2048, 0), Orientation3(Turn32::fromValue(0), Turn32::fromValue(0), Turn32::fromValue(0))),
                LinearVelocity3(0, 0, 0), LocomotionMode::Walk),
        };
        const LatestWinsSnapshot fullRev4(
            LatestWinsSnapshotHeader(value<SessionId>(1), SessionGeneration::initial(), value<PlayerId>(1),
                value<EntityId>(1), value<CanonicalRevision>(4), std::nullopt),
            std::get<SpatialWorldView>(SpatialWorldView::create(fullRev4Entries)));
        scalableTransport.inbound.push_back({ TransportChannel::LatestWins,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::LatestWinsSnapshot,
                MessageKind::LatestWinsSnapshot, encodeLatestWinsSnapshot(fullRev4))) });
        require(sc->advance().result == ClientRuntimeResult::Accepted);
        const std::array contradictoryRev4Entries{
            SpatialEntitySnapshot(value<ServerTick>(6), value<PlayerId>(1), value<EntityId>(1),
                value<AppearanceId>(1), EntityRevision::initial(), AuthorityEpoch::initial(),
                Transform(cell, Position3(2048, 2048, 0), Orientation3(Turn32::fromValue(0), Turn32::fromValue(0), Turn32::fromValue(0))),
                LinearVelocity3(0, 0, 0), LocomotionMode::Walk),
        };
        const LatestWinsSnapshot contradictoryRev4(
            LatestWinsSnapshotHeader(value<SessionId>(1), SessionGeneration::initial(), value<PlayerId>(1),
                value<EntityId>(1), value<CanonicalRevision>(4), std::nullopt),
            std::get<SpatialWorldView>(SpatialWorldView::create(contradictoryRev4Entries)));
        scalableTransport.inbound.push_back({ TransportChannel::LatestWins,
            std::get<std::vector<std::byte>>(encodeProtocolFrame(MessageClass::LatestWinsSnapshot,
                MessageKind::LatestWinsSnapshot, encodeLatestWinsSnapshot(contradictoryRev4))) });
        require(sc->advance().result == ClientRuntimeResult::ProtocolRejected);
    }
}
