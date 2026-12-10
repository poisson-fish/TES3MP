#include <tes3mp/transport.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <iostream>
#include <limits>
#include <string_view>
#include <vector>

namespace
{
    bool check(bool value, std::string_view message)
    {
        if (!value)
            std::cerr << "FAILED: " << message << '\n';
        return value;
    }

    struct FakeRuntime final : TES3MP::TransportRuntime
    {
        TES3MP::TransportResult sendResult = TES3MP::TransportResult::Accepted;
        bool blockReliable = false;
        bool blockLatest = false;
        bool blockPresentation = false;
        bool closed = false;
        std::size_t reliableAccepted = 0;
        std::size_t reliableAttempts = 0;
        std::size_t blockReliableAfter = std::numeric_limits<std::size_t>::max();
        std::vector<TES3MP::TransportMessage> sent;

        TES3MP::TransportAdmission<TES3MP::ListenerId> startListener(const TES3MP::ListenerEndpoint&) override
        {
            return {};
        }
        TES3MP::TransportResult stopListener(TES3MP::ListenerId) override { return TES3MP::TransportResult::Accepted; }
        TES3MP::TransportAdmission<TES3MP::ConnectAttemptId> connect(const TES3MP::ConnectionEndpoint&) override
        {
            return {};
        }
        TES3MP::TransportResult cancelConnect(TES3MP::ConnectAttemptId) override
        {
            return TES3MP::TransportResult::Accepted;
        }
        TES3MP::TransportResult send(
            TES3MP::TransportConnectionId, TES3MP::TransportChannel channel, std::span<const std::byte> bytes) override
        {
            if (channel == TES3MP::TransportChannel::ReliableOrdered)
            {
                ++reliableAttempts;
                if (reliableAccepted >= blockReliableAfter)
                    return TES3MP::TransportResult::WouldBlock;
            }
            if ((channel == TES3MP::TransportChannel::ReliableOrdered && blockReliable)
                || (channel == TES3MP::TransportChannel::LatestWins && blockLatest)
                || (channel == TES3MP::TransportChannel::PresentationLatest && blockPresentation))
                return TES3MP::TransportResult::WouldBlock;
            if (sendResult != TES3MP::TransportResult::Accepted)
                return sendResult;
            if (channel == TES3MP::TransportChannel::ReliableOrdered)
                ++reliableAccepted;
            sent.push_back({ channel, { bytes.begin(), bytes.end() } });
            return TES3MP::TransportResult::Accepted;
        }
        TES3MP::TransportReceiveResult receive(
            TES3MP::TransportConnectionId, std::span<TES3MP::TransportMessage>) override
        {
            return {};
        }
        TES3MP::TransportResult close(TES3MP::TransportConnectionId, TES3MP::TransportCloseMode mode) override
        {
            closed = mode == TES3MP::TransportCloseMode::Abort;
            return TES3MP::TransportResult::Accepted;
        }
        TES3MP::TransportPollResult poll(std::span<TES3MP::TransportEvent>) override { return {}; }
        TES3MP::TransportResult shutdown() override { return TES3MP::TransportResult::Accepted; }
    };

    struct RecordingSink final : TES3MP::TransportTelemetrySink
    {
        bool drop = false;
        std::vector<TES3MP::TransportTelemetryObservation> values;

        TES3MP::TransportTelemetryResult tryRecord(const TES3MP::TransportTelemetryObservation& value) noexcept override
        {
            values.push_back(value);
            return drop ? TES3MP::TransportTelemetryResult::Dropped : TES3MP::TransportTelemetryResult::Accepted;
        }
    };

    std::vector<std::byte> bytes(unsigned value, std::size_t count = 1)
    {
        return std::vector<std::byte>(count, static_cast<std::byte>(value));
    }

    TES3MP::OutboundQueuePolicy policy()
    {
        return *TES3MP::OutboundQueuePolicy::create(4, 64, 4, 2, 4, 10, 1, 10, 3, 100);
    }

    bool inventoryBurstUsesBudget()
    {
        using namespace TES3MP;
        OutboundTransportQueue queue(OutboundQueuePolicy{});
        FakeRuntime runtime;
        const auto connection = TransportConnectionId::initial();
        for (unsigned i = 0; i < 80; ++i)
            if (!check(queue.enqueue(TransportChannel::ReliableOrdered, bytes(i)) == TransportResult::Accepted,
                    "inventory burst enqueue failed")) return false;
        queue.enqueue(TransportChannel::LatestWins, bytes(200));
        queue.enqueue(TransportChannel::PresentationLatest, bytes(201));
        if (!check(queue.pump(runtime, connection, 0) == OutboundPumpResult::Progress
                    && runtime.sent.size() == 32 && queue.reliableMessages() == 50,
                "inventory burst left unused send budget")
            || !check(runtime.sent[4].channel == TransportChannel::LatestWins
                    && runtime.sent[5].channel == TransportChannel::PresentationLatest,
                "bulk inventory starved latest-state traffic")) return false;
        queue.pump(runtime, connection, 33);
        queue.pump(runtime, connection, 66);
        if (!check(queue.reliableMessages() == 0, "80-message burst did not drain in three bounded pumps")) return false;
        unsigned expected = 0;
        for (const auto& message : runtime.sent)
            if (message.channel == TransportChannel::ReliableOrdered
                && !check(message.bytes == bytes(expected++), "burst changed reliable FIFO order")) return false;

        OutboundTransportQueue blocked(OutboundQueuePolicy{});
        FakeRuntime slow;
        slow.blockReliableAfter = 5; // Block during the post-latest drain.
        for (unsigned i = 0; i < 8; ++i) blocked.enqueue(TransportChannel::ReliableOrdered, bytes(i));
        blocked.enqueue(TransportChannel::LatestWins, bytes(200));
        blocked.pump(slow, connection, 0);
        if (!check(slow.reliableAccepted == 5 && slow.reliableAttempts == 6 && blocked.reliableMessages() == 3,
                "post-latest backpressure retried or lost reliable data")) return false;
        slow.blockReliableAfter = 8;
        blocked.pump(slow, connection, 33);
        return check(blocked.reliableMessages() == 0 && slow.reliableAccepted == 8,
            "post-latest blocked inventory did not recover");
    }

    bool policyAndBounds()
    {
        using P = TES3MP::OutboundQueuePolicy;
        const auto valid = P::create(256, 4 * 1024 * 1024, 32, 32, 32, 1, 32, 1, 1, 1);
        return check(valid.has_value(), "hard ceilings rejected")
            && check(P::MaxConnections == 256, "connection ceiling changed")
            && check(!P::create(257, 1, 1, 1, 1, 1, 1, 1, 1, 1), "message ceiling exceeded")
            && check(!P::create(1, P::MaxReliableBytes + 1, 1, 1, 1, 1, 1, 1, 1, 1), "byte ceiling exceeded")
            && check(!P::create(1, 1, 33, 1, 1, 1, 1, 1, 1, 1), "work ceiling exceeded");
    }

    bool connectionSetBounds()
    {
        const auto invalid
            = TES3MP::OutboundQueueSet::create(policy(), TES3MP::OutboundQueuePolicy::MaxConnections + 1);
        auto queues = TES3MP::OutboundQueueSet::create(policy(), 2);
        const auto first = TES3MP::TransportConnectionId::initial();
        const auto second = *first.next();
        const auto third = *second.next();
        return check(!invalid, "connection hard ceiling exceeded")
            && check(queues.has_value(), "valid queue set rejected")
            && check(queues->attach(first) == TES3MP::TransportResult::Accepted, "first connection rejected")
            && check(
                queues->attach(first) == TES3MP::TransportResult::AlreadyFinalized, "duplicate connection attached")
            && check(queues->attach(second) == TES3MP::TransportResult::Accepted, "second connection rejected")
            && check(queues->attach(third) == TES3MP::TransportResult::AtCapacity, "connection capacity exceeded")
            && check(queues->detach(first) == TES3MP::TransportResult::Accepted, "connection detach failed")
            && check(queues->connections() == 1, "connection queue retained after detach");
    }

    bool orderingCoalescingAndFairness()
    {
        TES3MP::OutboundTransportQueue queue(policy());
        FakeRuntime runtime;
        const auto connection = TES3MP::TransportConnectionId::initial();
        queue.enqueue(TES3MP::TransportChannel::ReliableOrdered, bytes(1));
        queue.enqueue(TES3MP::TransportChannel::ReliableOrdered, bytes(2));
        for (unsigned value = 10; value < 20; ++value)
            queue.enqueue(TES3MP::TransportChannel::LatestWins, bytes(value));
        const auto result = queue.pump(runtime, connection, 0);
        return check(result == TES3MP::OutboundPumpResult::Progress, "pump made no progress")
            && check(runtime.sent.size() == 3, "bounded reliable burst/latest opportunity changed")
            && check(runtime.sent[0].bytes[0] == std::byte{ 1 } && runtime.sent[1].bytes[0] == std::byte{ 2 },
                "reliable FIFO order changed")
            && check(runtime.sent[2].channel == TES3MP::TransportChannel::LatestWins
                    && runtime.sent[2].bytes[0] == std::byte{ 19 },
                "latest-wins coalescing failed")
            && check(queue.reliableMessages() == 0 && !queue.hasLatest(), "sent values retained");
    }

    bool presentationIsCoalescedAndIndependent()
    {
        TES3MP::OutboundTransportQueue queue(policy());
        FakeRuntime runtime;
        const auto connection = TES3MP::TransportConnectionId::initial();
        runtime.blockLatest = true;
        queue.enqueue(TES3MP::TransportChannel::LatestWins, bytes(5));
        queue.enqueue(TES3MP::TransportChannel::PresentationLatest, bytes(6));
        queue.enqueue(TES3MP::TransportChannel::PresentationLatest, bytes(7));
        const auto result = queue.pump(runtime, connection, 0);
        return check(result == TES3MP::OutboundPumpResult::Progress,
                   "blocked world snapshot prevented presentation progress")
            && check(queue.hasWorldLatest() && !queue.hasPresentationLatest(),
                "independent latest-wins slots did not retain only the blocked world snapshot")
            && check(runtime.sent.size() == 1 && runtime.sent[0].channel == TES3MP::TransportChannel::PresentationLatest
                    && runtime.sent[0].bytes[0] == std::byte{ 7 },
                "presentation latest-wins coalescing failed");
    }

    bool actorAndPlayerLatestAreCoalescedSeparatelyAndDrainFairly()
    {
        TES3MP::OutboundTransportQueue queue(policy());
        FakeRuntime runtime;
        const auto connection = TES3MP::TransportConnectionId::initial();
        const auto player = std::get<std::vector<std::byte>>(TES3MP::encodeProtocolFrame(
            TES3MP::MessageClass::LatestWinsSnapshot, TES3MP::MessageKind::LatestWinsSnapshot, bytes(1)));
        const auto actor = std::get<std::vector<std::byte>>(TES3MP::encodeProtocolFrame(
            TES3MP::MessageClass::LatestWinsSnapshot, TES3MP::MessageKind::LatestWinsActorSnapshot, bytes(2)));
        queue.enqueue(TES3MP::TransportChannel::LatestWins, player);
        queue.enqueue(TES3MP::TransportChannel::LatestWins, actor);
        const auto first = queue.pump(runtime, connection, 0);
        const auto second = queue.pump(runtime, connection, 10);
        if (runtime.sent.size() != 2)
            return false;
        const auto firstFrame = TES3MP::decodeProtocolFrame(runtime.sent[0].bytes);
        const auto secondFrame = TES3MP::decodeProtocolFrame(runtime.sent[1].bytes);
        return check(first == TES3MP::OutboundPumpResult::Progress && second == TES3MP::OutboundPumpResult::Progress,
                   "separate latest records did not drain")
            && check(std::get<TES3MP::DecodedFrame>(firstFrame).messageKind() == TES3MP::MessageKind::LatestWinsSnapshot
                    && std::get<TES3MP::DecodedFrame>(secondFrame).messageKind()
                        == TES3MP::MessageKind::LatestWinsActorSnapshot,
                "latest record drain was not fair")
            && check(!queue.hasWorldLatest(), "latest records retained after fair drain");
    }

    bool gameplayLatestFamiliesSurviveAtomicAdmissionAndDrainFairly(bool onePump = false)
    {
        auto configured = policy();
        if (onePump) configured.latestRateBurst = 4;
        auto queues = TES3MP::OutboundQueueSet::create(configured, 1);
        FakeRuntime runtime;
        const auto connection = TES3MP::TransportConnectionId::initial();
        if (!queues || queues->attach(connection) != TES3MP::TransportResult::Accepted)
            return false;
        const std::array kinds{ TES3MP::MessageKind::LatestWinsSnapshot,
            TES3MP::MessageKind::LatestWinsActorSnapshot, TES3MP::MessageKind::LatestWinsEquipmentSnapshot,
            TES3MP::MessageKind::LatestWinsCombatSnapshot };
        std::array<std::vector<std::byte>, kinds.size()> frames;
        std::vector<TES3MP::OutboundQueueSet::AtomicMessage> messages;
        messages.reserve(kinds.size());
        for (std::size_t index = 0; index < kinds.size(); ++index)
        {
            frames[index] = std::get<std::vector<std::byte>>(TES3MP::encodeProtocolFrame(
                TES3MP::MessageClass::LatestWinsSnapshot, kinds[index], bytes(static_cast<unsigned>(index + 1))));
            messages.push_back({ connection, TES3MP::TransportChannel::LatestWins, frames[index] });
        }
        const auto admitted = queues->enqueueMessagesAtomically(messages);
        for (std::uint64_t now = 0; now < (onePump ? 1 : 40); now += 10)
            queues->pump(runtime, connection, now);
        if (runtime.sent.size() != kinds.size())
            return false;
        for (std::size_t index = 0; index < kinds.size(); ++index)
        {
            const auto decoded = TES3MP::decodeProtocolFrame(runtime.sent[index].bytes);
            const auto* frame = std::get_if<TES3MP::DecodedFrame>(&decoded);
            if (!frame || frame->messageKind() != kinds[index])
                return false;
        }
        return check(admitted == TES3MP::TransportResult::Accepted,
                   "complete latest-wins family transaction was rejected")
            && check(queues->hasPending(connection) == false,
                "complete latest-wins family transaction did not drain");
    }

    bool pairAdmissionIsAtomic()
    {
        auto queues = TES3MP::OutboundQueueSet::create(policy(), 1);
        const auto connection = TES3MP::TransportConnectionId::initial();
        FakeRuntime runtime;
        if (!check(
                queues && queues->attach(connection) == TES3MP::TransportResult::Accepted, "pair queue setup failed"))
            return false;
        for (unsigned value = 0; value < 4; ++value)
            queues->enqueue(connection, TES3MP::TransportChannel::ReliableOrdered, bytes(value));
        const auto blocked = queues->enqueuePair(connection, TES3MP::TransportChannel::LatestWins, bytes(9),
            TES3MP::TransportChannel::ReliableOrdered, bytes(5));
        queues->pump(runtime, connection, 0);
        const bool noPartialLatest = std::ranges::none_of(
            runtime.sent, [](const auto& message) { return message.channel == TES3MP::TransportChannel::LatestWins; });
        const auto sentBeforeAcceptedPair = runtime.sent.size();

        auto admitted = TES3MP::OutboundQueueSet::create(policy(), 1);
        admitted->attach(connection);
        const auto accepted = admitted->enqueuePair(connection, TES3MP::TransportChannel::ReliableOrdered, bytes(7),
            TES3MP::TransportChannel::LatestWins, bytes(8));
        admitted->pump(runtime, connection, 10);
        return check(blocked == TES3MP::TransportResult::WouldBlock, "full pair was not rejected")
            && check(noPartialLatest, "rejected pair admitted one lane")
            && check(accepted == TES3MP::TransportResult::Accepted, "valid pair was rejected")
            && check(admitted->enqueuePair(*connection.next(), TES3MP::TransportChannel::ReliableOrdered, bytes(1),
                         TES3MP::TransportChannel::LatestWins, bytes(2))
                    == TES3MP::TransportResult::UnknownId,
                "unknown connection pair was admitted")
            && check(runtime.sent.size() == sentBeforeAcceptedPair + 2
                    && runtime.sent[sentBeforeAcceptedPair].bytes[0] == std::byte{ 7 }
                    && runtime.sent[sentBeforeAcceptedPair + 1].bytes[0] == std::byte{ 8 },
                "accepted pair did not preserve both frames");
    }

    bool limitsRateAndTime()
    {
        TES3MP::OutboundTransportQueue queue(policy());
        FakeRuntime runtime;
        const auto connection = TES3MP::TransportConnectionId::initial();
        for (unsigned value = 0; value < 4; ++value)
            if (queue.enqueue(TES3MP::TransportChannel::ReliableOrdered, bytes(value, 16))
                != TES3MP::TransportResult::Accepted)
                return false;
        const auto extra = queue.enqueue(TES3MP::TransportChannel::ReliableOrdered, bytes(5));
        queue.pump(runtime, connection, 50);
        TES3MP::OutboundTransportQueue rateQueue(policy());
        rateQueue.enqueue(TES3MP::TransportChannel::LatestWins, bytes(7));
        rateQueue.pump(runtime, connection, 50);
        rateQueue.enqueue(TES3MP::TransportChannel::LatestWins, bytes(8));
        const auto noToken = rateQueue.pump(runtime, connection, 50);
        const auto refill = rateQueue.pump(runtime, connection, 60);
        const auto backwards = rateQueue.pump(runtime, connection, 59);
        return check(extra == TES3MP::TransportResult::WouldBlock, "reliable overflow accepted")
            && check(noToken == TES3MP::OutboundPumpResult::Blocked, "rate exhaustion not bounded")
            && check(refill == TES3MP::OutboundPumpResult::Progress, "exact refill edge rejected")
            && check(backwards == TES3MP::OutboundPumpResult::InvalidTime, "clock regression accepted");
    }

    bool multiConnectionAdmissionIsAtomic()
    {
        auto queues = TES3MP::OutboundQueueSet::create(policy(), 2);
        const auto first = TES3MP::TransportConnectionId::initial();
        const auto second = *first.next();
        queues->attach(first);
        queues->attach(second);
        const auto a = bytes(1);
        const auto b = bytes(2);
        std::array<TES3MP::OutboundQueueSet::AtomicMessage, 2> invalid{ {
            { first, TES3MP::TransportChannel::ReliableOrdered, a },
            { *second.next(), TES3MP::TransportChannel::LatestWins, b },
        } };
        const auto rejected = queues->enqueueMessagesAtomically(invalid);
        FakeRuntime runtime;
        const bool empty = queues->pump(runtime, first, 0) == TES3MP::OutboundPumpResult::Idle
            && queues->pump(runtime, second, 0) == TES3MP::OutboundPumpResult::Idle;
        std::array<TES3MP::OutboundQueueSet::AtomicMessage, 2> valid{ {
            { first, TES3MP::TransportChannel::ReliableOrdered, a },
            { second, TES3MP::TransportChannel::LatestWins, b },
        } };
        const auto accepted = queues->enqueueMessagesAtomically(valid);
        const bool pending = queues->hasPending(first) == true && queues->hasPending(second) == true
            && !queues->hasPending(*second.next());
        queues->pump(runtime, first, 1);
        queues->pump(runtime, second, 1);
        const bool drained = queues->hasPending(first) == false && queues->hasPending(second) == false;
        return check(rejected == TES3MP::TransportResult::UnknownId && empty,
                   "multi-target failure admitted a partial frame")
            && check(pending && drained, "pending queue state was not reported exactly")
            && check(accepted == TES3MP::TransportResult::Accepted && runtime.sent.size() == 2,
                "multi-target transaction did not admit every frame");
    }

    bool isolatedSlowPeerEviction()
    {
        TES3MP::OutboundTransportQueue slow(policy());
        TES3MP::OutboundTransportQueue healthy(policy());
        FakeRuntime slowRuntime;
        FakeRuntime healthyRuntime;
        slowRuntime.blockReliable = true;
        const auto slowId = TES3MP::TransportConnectionId::initial();
        const auto healthyId = *slowId.next();
        slow.enqueue(TES3MP::TransportChannel::ReliableOrdered, bytes(1));
        slow.enqueue(TES3MP::TransportChannel::LatestWins, bytes(9));
        healthy.enqueue(TES3MP::TransportChannel::ReliableOrdered, bytes(2));
        const auto first = slow.pump(slowRuntime, slowId, 0);
        const auto healthyResult = healthy.pump(healthyRuntime, healthyId, 0);
        slow.pump(slowRuntime, slowId, 10);
        const auto evicted = slow.pump(slowRuntime, slowId, 20);
        return check(first == TES3MP::OutboundPumpResult::Progress, "blocked reliable prevented snapshot opportunity")
            && check(healthyResult == TES3MP::OutboundPumpResult::Progress && !healthyRuntime.closed,
                "slow peer affected healthy peer")
            && check(evicted == TES3MP::OutboundPumpResult::SlowPeerEvicted && slowRuntime.closed,
                "consecutive slow-peer threshold did not evict")
            && check(slow.reliableMessages() == 0 && !slow.hasLatest(), "eviction retained queued bytes");
    }

    bool scalableQueueAndPerPeerIsolation()
    {
        auto smallPolicy = policy();
        smallPolicy.reliableMessages = 2;
        smallPolicy.latestRateBurst = 8;
        smallPolicy.sendAttemptsPerPump = 16;
        auto queues = TES3MP::OutboundQueueSet::create(smallPolicy, 4);
        if (!check(queues.has_value(), "scalable queue set creation failed"))
            return false;
        const auto slowPeer = TES3MP::TransportConnectionId::initial();
        const auto healthyPeer = *slowPeer.next();
        if (!check(queues->attach(slowPeer) == TES3MP::TransportResult::Accepted
                && queues->attach(healthyPeer) == TES3MP::TransportResult::Accepted,
                "scalable queue attach failed"))
            return false;
        const auto a = bytes(1), b = bytes(2), c = bytes(3), d = bytes(4);
        // Fill slowPeer's reliable queue to capacity (2).
        if (!check(queues->enqueue(slowPeer, TES3MP::TransportChannel::ReliableOrdered, a)
                == TES3MP::TransportResult::Accepted
                && queues->enqueue(slowPeer, TES3MP::TransportChannel::ReliableOrdered, b)
                    == TES3MP::TransportResult::Accepted,
                "failed to fill slow peer queue"))
            return false;
        // Per-connection admission must fail slowPeer while admitting healthyPeer.
        const std::array batch{
            TES3MP::OutboundQueueSet::AtomicMessage{ slowPeer, TES3MP::TransportChannel::ReliableOrdered, c },
            TES3MP::OutboundQueueSet::AtomicMessage{ healthyPeer, TES3MP::TransportChannel::ReliableOrdered, d },
            TES3MP::OutboundQueueSet::AtomicMessage{ healthyPeer, TES3MP::TransportChannel::PresentationLatest, a, 101 },
            TES3MP::OutboundQueueSet::AtomicMessage{ healthyPeer, TES3MP::TransportChannel::PresentationLatest, b, 102 },
            TES3MP::OutboundQueueSet::AtomicMessage{ healthyPeer, TES3MP::TransportChannel::PresentationLatest, c, 101 },
        };
        const auto admitted = queues->enqueueMessagesPerConnection(batch);
        if (!check(admitted.invalidInputError == TES3MP::TransportResult::Accepted
                && admitted.failedConnections.size() == 1 && admitted.failedConnections[0] == slowPeer,
                "per-connection admission did not isolate slow peer"))
            return false;
        // Replace compact multi-chunk latest-wins with newer tick chunks.
        std::vector<std::vector<std::byte>> oldChunks{ std::vector<std::byte>(a.begin(), a.end()),
            std::vector<std::byte>(b.begin(), b.end()) };
        std::vector<std::vector<std::byte>> newChunks{ std::vector<std::byte>(c.begin(), c.end()),
            std::vector<std::byte>(d.begin(), d.end()) };
        if (!check(queues->replaceCompactLatest(healthyPeer, std::move(oldChunks)) == TES3MP::TransportResult::Accepted
                && queues->replaceCompactLatest(healthyPeer, std::move(newChunks)) == TES3MP::TransportResult::Accepted,
                "replaceCompactLatest failed"))
            return false;
        FakeRuntime runtime;
        const auto pumped = queues->pump(runtime, healthyPeer, 0);
        if (!check(pumped == TES3MP::OutboundPumpResult::Progress && runtime.sent.size() == 5,
                "healthy peer did not drain reliable + 2 compact chunks + 2 distinct VR peers"))
            return false;
        // Verify reliable (d), 2 new compact chunks (c, d), and 2 distinct VR peer poses (c for key 101, b for key 102).
        return check(runtime.sent[0].channel == TES3MP::TransportChannel::ReliableOrdered && runtime.sent[0].bytes == d
            && runtime.sent[1].channel == TES3MP::TransportChannel::LatestWins && runtime.sent[1].bytes == c
            && runtime.sent[2].channel == TES3MP::TransportChannel::LatestWins && runtime.sent[2].bytes == d
            && runtime.sent[3].channel == TES3MP::TransportChannel::PresentationLatest && runtime.sent[3].bytes == c
            && runtime.sent[4].channel == TES3MP::TransportChannel::PresentationLatest && runtime.sent[4].bytes == b,
            "drained order or coalescing for scalable queue features did not match");
    }

    bool telemetryIsExactBoundedAndIsolated()
    {
        RecordingSink sink;
        TES3MP::OutboundTransportQueue queue(policy(), sink);
        FakeRuntime runtime;
        const auto connection = TES3MP::TransportConnectionId::initial();
        queue.enqueue(TES3MP::TransportChannel::ReliableOrdered, bytes(1, 4));
        queue.enqueue(TES3MP::TransportChannel::LatestWins, bytes(2, 3));
        queue.enqueue(TES3MP::TransportChannel::LatestWins, bytes(3, 2));
        sink.drop = true;
        const auto result = queue.pump(runtime, connection, 0);
        const auto has
            = [&](TES3MP::TransportTelemetryKind kind, TES3MP::TransportChannel channel, std::uint64_t value) {
                  return std::ranges::find(sink.values,
                             TES3MP::TransportTelemetryObservation{
                                 kind, TES3MP::TransportTelemetryDirection::Outbound, channel, value })
                      != sink.values.end();
              };
        return check(result == TES3MP::OutboundPumpResult::Progress, "dropping sink changed queue behavior")
            && check(has(TES3MP::TransportTelemetryKind::Submitted, TES3MP::TransportChannel::LatestWins, 2),
                "submitted counter is not cumulative")
            && check(has(TES3MP::TransportTelemetryKind::Coalesced, TES3MP::TransportChannel::LatestWins, 1),
                "latest replacement was not counted")
            && check(has(TES3MP::TransportTelemetryKind::QueuedBytes, TES3MP::TransportChannel::ReliableOrdered, 4),
                "reliable byte gauge missing")
            && check(has(TES3MP::TransportTelemetryKind::QueuedMessages, TES3MP::TransportChannel::LatestWins, 0),
                "latest queue drain gauge missing")
            && check(TES3MP::saturatingTelemetryAdd(UINT64_MAX - 1, 2) == UINT64_MAX, "counter did not saturate");
    }
}

int main(int argc, char** argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "player-controls")
    {
        using namespace TES3MP;
        OutboundTransportQueue queue(OutboundQueuePolicy{});
        const std::array<std::byte, 1> older{std::byte{1}}, newer{std::byte{2}}, reliable{std::byte{3}}, pose{std::byte{4}};
        if (!check(queue.enqueue(TransportChannel::PlayerControlLatest, older) == TransportResult::Accepted
                && queue.enqueue(TransportChannel::PlayerControlLatest, newer) == TransportResult::Accepted
                && queue.enqueuePair(TransportChannel::ReliableOrdered, reliable, TransportChannel::PresentationLatest, pose)
                    == TransportResult::Accepted, "player control admission failed")) return 1;
        FakeRuntime runtime; runtime.blockReliable = true; runtime.blockPresentation = true;
        queue.pump(runtime, TransportConnectionId::fromValue(1).value(), 0);
        if (!check(runtime.sent.size() == 1 && runtime.sent[0].channel == TransportChannel::PlayerControlLatest
                && runtime.sent[0].bytes == std::vector<std::byte>(newer.begin(), newer.end())
                && queue.reliableMessages() == 1 && queue.hasPresentationLatest(), "reliable/pose stall blocked controls")) return 1;
        if (!check(queue.enqueuePair(TransportChannel::PlayerControlLatest, older,
                TransportChannel::PlayerControlLatest, newer) == TransportResult::Accepted, "control pair admission failed")) return 1;
        queue.clear();
        if (!check(!queue.hasLatest() && queue.reliableMessages() == 0, "control clear retained a sample")) return 1;
        std::cout << "PASS player-controls: independent bounded slot, newest sample, atomic pair, reliable/pose stalls and cleanup\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "latest-families")
        return gameplayLatestFamiliesSurviveAtomicAdmissionAndDrainFairly()
            && gameplayLatestFamiliesSurviveAtomicAdmissionAndDrainFairly(true) ? 0 : 1;
    if (argc == 2 && std::string_view(argv[1]) == "inventory-burst")
    {
        if (!inventoryBurstUsesBudget()) return 1;
        std::cout << "PASS inventory-burst: 80 reliable messages in 3 pumps (66 ms at 30 Hz), FIFO, fairness and backpressure\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "queue-bounds")
        return policyAndBounds() && limitsRateAndTime() && isolatedSlowPeerEviction() ? 0 : 1;
    return inventoryBurstUsesBudget() && policyAndBounds() && connectionSetBounds() && orderingCoalescingAndFairness()
            && actorAndPlayerLatestAreCoalescedSeparatelyAndDrainFairly() && presentationIsCoalescedAndIndependent()
            && gameplayLatestFamiliesSurviveAtomicAdmissionAndDrainFairly()
            && pairAdmissionIsAtomic() && limitsRateAndTime() && multiConnectionAdmissionIsAtomic()
            && isolatedSlowPeerEviction() && scalableQueueAndPerPeerIsolation()
            && telemetryIsExactBoundedAndIsolated()
        ? 0
        : 1;
}
