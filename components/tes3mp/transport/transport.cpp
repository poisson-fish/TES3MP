#include "tes3mp/transport.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <limits>
#include <utility>

namespace
{
    bool parseDecimalByte(std::string_view value)
    {
        if (value.empty() || value.size() > 3)
            return false;
        unsigned int parsed = 0;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
        return error == std::errc{} && end == value.data() + value.size() && parsed <= 255;
    }

    bool isIpv4(std::string_view host)
    {
        std::size_t begin = 0;
        std::size_t parts = 0;
        while (begin <= host.size())
        {
            const std::size_t end = host.find('.', begin);
            const std::string_view part
                = host.substr(begin, end == std::string_view::npos ? host.size() - begin : end - begin);
            if (!parseDecimalByte(part))
                return false;
            ++parts;
            if (end == std::string_view::npos)
                break;
            begin = end + 1;
        }
        return parts == 4;
    }

    bool isHexGroup(std::string_view value)
    {
        return !value.empty() && value.size() <= 4
            && std::all_of(value.begin(), value.end(), [](unsigned char byte) { return std::isxdigit(byte) != 0; });
    }

    bool isIpv6(std::string_view host)
    {
        if (host.empty() || host.find(':') == std::string_view::npos)
            return false;
        if (host.front() == '[' || host.back() == ']')
            return false;

        const std::size_t compression = host.find("::");
        if (compression != std::string_view::npos && host.find("::", compression + 2) != std::string_view::npos)
            return false;

        std::size_t groups = 0;
        bool embeddedIpv4 = false;
        std::size_t begin = 0;
        while (begin <= host.size())
        {
            const std::size_t end = host.find(':', begin);
            const std::string_view group
                = host.substr(begin, end == std::string_view::npos ? host.size() - begin : end - begin);
            if (!group.empty())
            {
                if (group.find('.') != std::string_view::npos)
                {
                    if (end != std::string_view::npos || !isIpv4(group))
                        return false;
                    embeddedIpv4 = true;
                    groups += 2;
                }
                else if (!isHexGroup(group))
                    return false;
                else
                    ++groups;
            }
            else if (compression == std::string_view::npos)
                return false;

            if (end == std::string_view::npos)
                break;
            begin = end + 1;
        }
        if (groups > 8 || embeddedIpv4 && groups > 8)
            return false;
        return compression == std::string_view::npos ? groups == 8 : groups < 8;
    }

    bool isDnsLabel(std::string_view label)
    {
        if (label.empty() || label.size() > TES3MP::ConnectionEndpoint::MaxLabelBytes)
            return false;
        const auto isAlphaNumeric = [](unsigned char byte) { return std::isalnum(byte) != 0; };
        if (!isAlphaNumeric(static_cast<unsigned char>(label.front()))
            || !isAlphaNumeric(static_cast<unsigned char>(label.back())))
            return false;
        return std::all_of(
            label.begin(), label.end(), [&](unsigned char byte) { return isAlphaNumeric(byte) || byte == '-'; });
    }

    std::optional<std::string> normalizeDns(std::string_view host)
    {
        if (!host.empty() && host.back() == '.')
            host.remove_suffix(1);
        if (host.empty())
            return std::nullopt;

        std::string normalized;
        normalized.reserve(host.size());
        std::size_t begin = 0;
        while (begin <= host.size())
        {
            const std::size_t end = host.find('.', begin);
            const std::string_view label
                = host.substr(begin, end == std::string_view::npos ? host.size() - begin : end - begin);
            if (!isDnsLabel(label))
                return std::nullopt;
            for (unsigned char byte : label)
                normalized.push_back(static_cast<char>(std::tolower(byte)));
            if (end == std::string_view::npos)
                break;
            normalized.push_back('.');
            begin = end + 1;
        }
        return normalized;
    }

    std::optional<std::pair<std::string, TES3MP::EndpointHostKind>> parseHost(std::string_view host)
    {
        if (host.empty() || host.size() > TES3MP::ConnectionEndpoint::MaxHostBytes)
            return std::nullopt;
        if (std::any_of(
                host.begin(), host.end(), [](unsigned char byte) { return byte >= 0x80 || std::isspace(byte); }))
            return std::nullopt;
        if (isIpv4(host))
            return std::pair{ std::string(host), TES3MP::EndpointHostKind::Ipv4 };
        if (isIpv6(host))
        {
            std::string normalized(host);
            std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                [](unsigned char byte) { return static_cast<char>(std::tolower(byte)); });
            return std::pair{ std::move(normalized), TES3MP::EndpointHostKind::Ipv6 };
        }
        auto normalized = normalizeDns(host);
        if (!normalized)
            return std::nullopt;
        return std::pair{ std::move(*normalized), TES3MP::EndpointHostKind::DnsName };
    }
}

namespace TES3MP
{
    namespace
    {
        bool isActorLatestFrame(std::span<const std::byte> message) noexcept
        {
            constexpr auto kind = static_cast<std::uint16_t>(MessageKind::LatestWinsActorSnapshot);
            return message.size() >= ProtocolFrameHeaderBytes
                && std::equal(ProtocolFrameMagic.begin(), ProtocolFrameMagic.end(), message.begin())
                && message[4] == static_cast<std::byte>(ProtocolFrameFormatVersion)
                && message[5] == static_cast<std::byte>(MessageClass::LatestWinsSnapshot)
                && message[6] == static_cast<std::byte>(kind & 0xff)
                && message[7] == static_cast<std::byte>((kind >> 8) & 0xff);
        }

        bool isEquipmentLatestFrame(std::span<const std::byte> message) noexcept
        {
            constexpr auto kind = static_cast<std::uint16_t>(MessageKind::LatestWinsEquipmentSnapshot);
            return message.size() >= ProtocolFrameHeaderBytes
                && std::equal(ProtocolFrameMagic.begin(), ProtocolFrameMagic.end(), message.begin())
                && message[4] == static_cast<std::byte>(ProtocolFrameFormatVersion)
                && message[5] == static_cast<std::byte>(MessageClass::LatestWinsSnapshot)
                && message[6] == static_cast<std::byte>(kind & 0xff)
                && message[7] == static_cast<std::byte>((kind >> 8) & 0xff);
        }

        bool isCombatLatestFrame(std::span<const std::byte> message) noexcept
        {
            constexpr auto kind = static_cast<std::uint16_t>(MessageKind::LatestWinsCombatSnapshot);
            return message.size() >= ProtocolFrameHeaderBytes
                && std::equal(ProtocolFrameMagic.begin(), ProtocolFrameMagic.end(), message.begin())
                && message[4] == static_cast<std::byte>(ProtocolFrameFormatVersion)
                && message[5] == static_cast<std::byte>(MessageClass::LatestWinsSnapshot)
                && message[6] == static_cast<std::byte>(kind & 0xff)
                && message[7] == static_cast<std::byte>((kind >> 8) & 0xff);
        }
    }

    namespace
    {
        NullTransportTelemetrySink sNullTransportTelemetry;

        constexpr std::size_t channelIndex(TransportChannel channel) noexcept
        {
            switch (channel)
            {
                case TransportChannel::ReliableOrdered:
                    return 0;
                case TransportChannel::LatestWins:
                    return 1;
                case TransportChannel::PresentationLatest:
                    return 2;
                case TransportChannel::PlayerControlLatest:
                    return 3;
            }
            return 0;
        }
    }
    StableNetworkReason stableNetworkReason(TransportFailure failure) noexcept
    {
        switch (failure)
        {
            case TransportFailure::None:
                return StableNetworkReason::None;
            case TransportFailure::ResolutionNoData:
            case TransportFailure::ResolutionFailed:
                return StableNetworkReason::NameResolutionFailed;
            case TransportFailure::PeerClosed:
                return StableNetworkReason::PeerClosed;
            case TransportFailure::LocalClose:
                return StableNetworkReason::LocalGracefulClose;
            case TransportFailure::LocalAbort:
                return StableNetworkReason::LocalAbort;
            case TransportFailure::TimedOut:
                return StableNetworkReason::TimedOut;
            case TransportFailure::AuthenticationDenied:
                return StableNetworkReason::AuthenticationDenied;
            case TransportFailure::AuthenticationTemporarilyUnavailable:
                return StableNetworkReason::AuthenticationTemporarilyUnavailable;
            case TransportFailure::SlowPeer:
                return StableNetworkReason::SlowPeer;
            case TransportFailure::CapacityExhausted:
                return StableNetworkReason::CapacityExhausted;
            case TransportFailure::SecuritySetupFailed:
                return StableNetworkReason::SecuritySetupFailed;
            case TransportFailure::Shutdown:
                return StableNetworkReason::RuntimeShutdown;
            case TransportFailure::EventCapacityExceeded:
                return StableNetworkReason::CapacityExhausted;
            case TransportFailure::InvalidMessage:
                return StableNetworkReason::ProtocolViolation;
            case TransportFailure::InvalidEndpoint:
            case TransportFailure::ConnectionFailed:
            case TransportFailure::CounterExhausted:
            case TransportFailure::DependencyFailure:
                return StableNetworkReason::TransportDependencyFailed;
        }
        return StableNetworkReason::TransportDependencyFailed;
    }

    std::uint64_t saturatingTelemetryAdd(std::uint64_t value, std::uint64_t amount) noexcept
    {
        return amount > std::numeric_limits<std::uint64_t>::max() - value ? std::numeric_limits<std::uint64_t>::max()
                                                                          : value + amount;
    }

    std::optional<TransportChannel> transportChannelFor(MessageClass messageClass) noexcept
    {
        switch (messageClass)
        {
            case MessageClass::SessionControl:
            case MessageClass::ReliableOperation:
                return TransportChannel::ReliableOrdered;
            case MessageClass::LatestWinsSnapshot:
                return TransportChannel::LatestWins;
            case MessageClass::PresentationSample:
                return TransportChannel::PresentationLatest;
            case MessageClass::PlayerControlSample:
                return TransportChannel::PlayerControlLatest;
        }
        return std::nullopt;
    }

    std::optional<std::size_t> maximumTransportMessageBytes(TransportChannel channel) noexcept
    {
        switch (channel)
        {
            case TransportChannel::ReliableOrdered:
                return ReliableOrderedMaximumMessageBytes;
            case TransportChannel::LatestWins:
                return LatestWinsMaximumMessageBytes;
            case TransportChannel::PresentationLatest:
            case TransportChannel::PlayerControlLatest:
                return PresentationLatestMaximumMessageBytes;
        }
        return std::nullopt;
    }

    bool isMessageClassAllowedOnTransportChannel(MessageClass messageClass, TransportChannel channel) noexcept
    {
        const auto expected = transportChannelFor(messageClass);
        return expected && *expected == channel;
    }

    std::optional<ConnectionEndpoint> ConnectionEndpoint::create(std::string_view host, std::uint16_t port)
    {
        if (port == 0)
            return std::nullopt;
        auto parsed = parseHost(host);
        if (!parsed)
            return std::nullopt;
        return ConnectionEndpoint(std::move(parsed->first), port, parsed->second);
    }

    std::optional<ListenerEndpoint> ListenerEndpoint::create(std::string_view numericAddress, std::uint16_t port)
    {
        auto parsed = parseHost(numericAddress);
        if (!parsed || parsed->second == EndpointHostKind::DnsName)
            return std::nullopt;
        return ListenerEndpoint(std::move(parsed->first), port, parsed->second);
    }

    std::optional<TransportLimits> TransportLimits::create(std::size_t listenersValue, std::size_t pendingAttemptsValue,
        std::size_t connectionsValue, std::size_t retainedEventsValue) noexcept
    {
        if (listenersValue == 0 || listenersValue > MaxListeners || pendingAttemptsValue == 0
            || pendingAttemptsValue > MaxPendingAttempts || connectionsValue == 0 || connectionsValue > MaxConnections
            || retainedEventsValue == 0 || retainedEventsValue > MaxRetainedEvents)
            return std::nullopt;
        return TransportLimits{ listenersValue, pendingAttemptsValue, connectionsValue, retainedEventsValue };
    }

    std::optional<OutboundQueuePolicy> OutboundQueuePolicy::create(std::size_t reliableMessages,
        std::size_t reliableBytes, std::size_t sendAttemptsPerPump, std::size_t reliableBurstBeforeLatest,
        std::size_t reliableRateBurst, std::uint64_t reliableRefillMilliseconds, std::size_t latestRateBurst,
        std::uint64_t latestRefillMilliseconds, std::size_t consecutiveBlockLimit,
        std::uint64_t blockedDeadlineMilliseconds) noexcept
    {
        if (reliableMessages == 0 || reliableMessages > MaxReliableMessages || reliableBytes == 0
            || reliableBytes > MaxReliableBytes || sendAttemptsPerPump == 0
            || sendAttemptsPerPump > MaxSendAttemptsPerPump || reliableBurstBeforeLatest == 0
            || reliableBurstBeforeLatest > sendAttemptsPerPump || reliableRateBurst == 0
            || reliableRateBurst > MaxSendAttemptsPerPump || reliableRefillMilliseconds == 0 || latestRateBurst == 0
            || latestRateBurst > MaxSendAttemptsPerPump || latestRefillMilliseconds == 0 || consecutiveBlockLimit == 0
            || blockedDeadlineMilliseconds == 0)
            return std::nullopt;
        return OutboundQueuePolicy{ reliableMessages, reliableBytes, sendAttemptsPerPump, reliableBurstBeforeLatest,
            reliableRateBurst, reliableRefillMilliseconds, latestRateBurst, latestRefillMilliseconds,
            consecutiveBlockLimit, blockedDeadlineMilliseconds };
    }

    OutboundTransportQueue::OutboundTransportQueue(OutboundQueuePolicy policy)
        : OutboundTransportQueue(policy, sNullTransportTelemetry)
    {
    }

    OutboundTransportQueue::OutboundTransportQueue(OutboundQueuePolicy policy, TransportTelemetrySink& telemetry)
        : mPolicy(policy)
        , mTelemetry(&telemetry)
    {
        mReliableRate.tokens = policy.reliableRateBurst;
        mLatestRate.tokens = policy.latestRateBurst;
        mPresentationRate.tokens = policy.latestRateBurst;
        mPlayerControlRate.tokens = policy.latestRateBurst;
    }

    TransportResult OutboundTransportQueue::enqueue(
        TransportChannel channel, std::span<const std::byte> message, std::uint64_t coalesceKey)
    {
        const auto maximum = maximumTransportMessageBytes(channel);
        if (!maximum)
            return TransportResult::InvalidInput;
        count(TransportTelemetryKind::Submitted, channel);
        if (message.empty())
        {
            count(TransportTelemetryKind::Rejected, channel, 1, StableNetworkReason::ProtocolViolation);
            return TransportResult::InvalidInput;
        }
        if (message.size() > *maximum)
        {
            count(TransportTelemetryKind::Rejected, channel, 1, StableNetworkReason::ProtocolViolation);
            return TransportResult::MessageTooLarge;
        }
        if (channel == TransportChannel::PresentationLatest && coalesceKey != 0)
        {
            auto existing = mKeyedPresentationLatest.find(coalesceKey);
            if (existing != mKeyedPresentationLatest.end())
            {
                count(TransportTelemetryKind::Coalesced, channel);
                existing->second.assign(message.begin(), message.end());
            }
            else
            {
                if (mKeyedPresentationLatest.size() >= MaxPresentationPeers)
                {
                    mKeyedPresentationLatest.erase(mKeyedPresentationLatest.begin());
                    count(TransportTelemetryKind::Coalesced, channel);
                }
                mKeyedPresentationLatest.emplace(
                    coalesceKey, std::vector<std::byte>(message.begin(), message.end()));
            }
            count(TransportTelemetryKind::Admitted, channel);
            queueGauges();
            return TransportResult::Accepted;
        }
        if (channel == TransportChannel::LatestWins || channel == TransportChannel::PresentationLatest
            || channel == TransportChannel::PlayerControlLatest)
        {
            auto& slot = channel == TransportChannel::PlayerControlLatest ? mPlayerControlLatest
                : channel == TransportChannel::PresentationLatest
                ? mPresentationLatest
                : (isActorLatestFrame(message) ? mActorLatest
                                               : (isEquipmentLatestFrame(message) ? mEquipmentLatest
                                                                                  : (isCombatLatestFrame(message)
                                                                                          ? mCombatLatest
                                                                                          : mLatest)));
            if (slot)
                count(TransportTelemetryKind::Coalesced, channel);
            slot.emplace(message.begin(), message.end());
            count(TransportTelemetryKind::Admitted, channel);
            queueGauges();
            return TransportResult::Accepted;
        }
        if (mReliable.size() >= mPolicy.reliableMessages || message.size() > mPolicy.reliableBytes - mReliableBytes)
        {
            count(TransportTelemetryKind::WouldBlock, channel);
            return TransportResult::WouldBlock;
        }
        mReliable.emplace_back(message.begin(), message.end());
        mReliableBytes += message.size();
        count(TransportTelemetryKind::Admitted, channel);
        queueGauges();
        return TransportResult::Accepted;
    }

    void OutboundTransportQueue::replaceCompactLatest(std::vector<std::vector<std::byte>> chunks)
    {
        if (chunks.empty())
            return;
        if (!mCompactLatest.empty())
            count(TransportTelemetryKind::Coalesced, TransportChannel::LatestWins, mCompactLatest.size());
        mCompactLatest.clear();
        for (auto& chunk : chunks)
        {
            count(TransportTelemetryKind::Submitted, TransportChannel::LatestWins);
            mCompactLatest.push_back(std::move(chunk));
            count(TransportTelemetryKind::Admitted, TransportChannel::LatestWins);
        }
        queueGauges();
    }

    TransportResult OutboundTransportQueue::enqueuePair(TransportChannel firstChannel, std::span<const std::byte> first,
        TransportChannel secondChannel, std::span<const std::byte> second)
    {
        const auto firstMaximum = maximumTransportMessageBytes(firstChannel);
        const auto secondMaximum = maximumTransportMessageBytes(secondChannel);
        if (!firstMaximum || !secondMaximum || first.empty() || second.empty())
            return TransportResult::InvalidInput;
        if (first.size() > *firstMaximum || second.size() > *secondMaximum)
            return TransportResult::MessageTooLarge;

        auto reliable = mReliable;
        auto latest = mLatest;
        auto actorLatest = mActorLatest;
        auto equipmentLatest = mEquipmentLatest;
        auto combatLatest = mCombatLatest;
        auto presentationLatest = mPresentationLatest;
        auto playerControlLatest = mPlayerControlLatest;
        std::size_t reliableBytes = mReliableBytes;
        const auto stage = [&](TransportChannel channel, std::span<const std::byte> message) {
            if (channel == TransportChannel::LatestWins)
            {
                auto& slot = isActorLatestFrame(message) ? actorLatest
                    : (isEquipmentLatestFrame(message) ? equipmentLatest
                                                       : (isCombatLatestFrame(message) ? combatLatest : latest));
                slot.emplace(message.begin(), message.end());
                return TransportResult::Accepted;
            }
            if (channel == TransportChannel::PresentationLatest)
            {
                presentationLatest.emplace(message.begin(), message.end());
                return TransportResult::Accepted;
            }
            if (channel == TransportChannel::PlayerControlLatest)
            {
                playerControlLatest.emplace(message.begin(), message.end());
                return TransportResult::Accepted;
            }
            if (reliable.size() >= mPolicy.reliableMessages || message.size() > mPolicy.reliableBytes - reliableBytes)
                return TransportResult::WouldBlock;
            reliable.emplace_back(message.begin(), message.end());
            reliableBytes += message.size();
            return TransportResult::Accepted;
        };
        if (const auto result = stage(firstChannel, first); result != TransportResult::Accepted)
            return result;
        if (const auto result = stage(secondChannel, second); result != TransportResult::Accepted)
            return result;

        count(TransportTelemetryKind::Submitted, firstChannel);
        count(TransportTelemetryKind::Submitted, secondChannel);
        if (firstChannel == TransportChannel::LatestWins
            && (isActorLatestFrame(first)
                    ? mActorLatest.has_value()
                    : (isEquipmentLatestFrame(first) ? mEquipmentLatest.has_value()
                                                     : (isCombatLatestFrame(first) ? mCombatLatest.has_value()
                                                                                   : mLatest.has_value()))))
            count(TransportTelemetryKind::Coalesced, firstChannel);
        if (secondChannel == TransportChannel::LatestWins
                && ((isActorLatestFrame(second)
                        ? mActorLatest.has_value()
                        : (isEquipmentLatestFrame(second) ? mEquipmentLatest.has_value()
                                                         : (isCombatLatestFrame(second) ? mCombatLatest.has_value()
                                                                                        : mLatest.has_value())))
                || (firstChannel == TransportChannel::LatestWins
                    && isActorLatestFrame(first) == isActorLatestFrame(second)
                    && isEquipmentLatestFrame(first) == isEquipmentLatestFrame(second)
                    && isCombatLatestFrame(first) == isCombatLatestFrame(second))))
            count(TransportTelemetryKind::Coalesced, secondChannel);
        if (firstChannel == TransportChannel::PresentationLatest && mPresentationLatest)
            count(TransportTelemetryKind::Coalesced, firstChannel);
        if (secondChannel == TransportChannel::PresentationLatest
            && (mPresentationLatest || firstChannel == TransportChannel::PresentationLatest))
            count(TransportTelemetryKind::Coalesced, secondChannel);
        if (firstChannel == TransportChannel::PlayerControlLatest && mPlayerControlLatest)
            count(TransportTelemetryKind::Coalesced, firstChannel);
        if (secondChannel == TransportChannel::PlayerControlLatest
            && (mPlayerControlLatest || firstChannel == TransportChannel::PlayerControlLatest))
            count(TransportTelemetryKind::Coalesced, secondChannel);
        mReliable.swap(reliable);
        mLatest.swap(latest);
        mActorLatest.swap(actorLatest);
        mEquipmentLatest.swap(equipmentLatest);
        mCombatLatest.swap(combatLatest);
        mPresentationLatest.swap(presentationLatest);
        mPlayerControlLatest.swap(playerControlLatest);
        mReliableBytes = reliableBytes;
        count(TransportTelemetryKind::Admitted, firstChannel);
        count(TransportTelemetryKind::Admitted, secondChannel);
        queueGauges();
        return TransportResult::Accepted;
    }

    void OutboundTransportQueue::refill(
        RateBucket& bucket, std::size_t burst, std::uint64_t interval, std::uint64_t now) noexcept
    {
        if (!bucket.initialized)
        {
            bucket.lastRefill = now;
            bucket.initialized = true;
            return;
        }
        const std::uint64_t elapsed = now - bucket.lastRefill;
        const std::uint64_t gained = elapsed / interval;
        if (gained == 0)
            return;
        const std::size_t missing = burst - bucket.tokens;
        bucket.tokens = gained >= missing ? burst : bucket.tokens + static_cast<std::size_t>(gained);
        bucket.lastRefill += gained * interval;
    }

    bool OutboundTransportQueue::shouldEvict(std::uint64_t now) const noexcept
    {
        return mFirstReliableBlock
            && (mConsecutiveReliableBlocks >= mPolicy.consecutiveBlockLimit
                || now - *mFirstReliableBlock >= mPolicy.blockedDeadlineMilliseconds);
    }

    OutboundPumpResult OutboundTransportQueue::pump(
        TransportRuntime& runtime, TransportConnectionId connection, std::uint64_t nowMilliseconds)
    {
        if (mLastPumpTime && nowMilliseconds < *mLastPumpTime)
            return OutboundPumpResult::InvalidTime;
        mLastPumpTime = nowMilliseconds;
        refill(mReliableRate, mPolicy.reliableRateBurst, mPolicy.reliableRefillMilliseconds, nowMilliseconds);
        refill(mLatestRate, mPolicy.latestRateBurst, mPolicy.latestRefillMilliseconds, nowMilliseconds);
        refill(mPresentationRate, mPolicy.latestRateBurst, mPolicy.latestRefillMilliseconds, nowMilliseconds);
        refill(mPlayerControlRate, mPolicy.latestRateBurst, mPolicy.latestRefillMilliseconds, nowMilliseconds);

        std::size_t attempts = 0;
        bool progressed = false;
        bool reliableBlocked = false;
        const auto sendReliable = [&](std::size_t burstLimit) {
            std::size_t burstAttempts = 0;
            while (!reliableBlocked && !mReliable.empty() && attempts < mPolicy.sendAttemptsPerPump
                && burstAttempts < burstLimit && mReliableRate.tokens != 0)
            {
                const TransportResult result
                    = runtime.sendQueued(connection, TransportChannel::ReliableOrdered, mReliable.front());
                ++attempts;
                ++burstAttempts;
                --mReliableRate.tokens;
                if (result == TransportResult::Accepted)
                {
                    mReliableBytes -= mReliable.front().size();
                    mReliable.pop_front();
                    progressed = true;
                    continue;
                }
                if (result == TransportResult::WouldBlock)
                {
                    count(TransportTelemetryKind::WouldBlock, TransportChannel::ReliableOrdered);
                    reliableBlocked = true;
                    break;
                }
                return false;
            }
            return true;
        };
        if (!sendReliable(mPolicy.reliableBurstBeforeLatest))
        {
            if (progressed)
                runtime.flush(connection);
            return OutboundPumpResult::TransportFailed;
        }

        const auto sendLatest = [&](std::optional<std::vector<std::byte>>& slot) {
            if (!slot || attempts >= mPolicy.sendAttemptsPerPump || mLatestRate.tokens == 0)
                return OutboundPumpResult::Idle;
            const TransportResult result = runtime.sendQueued(connection, TransportChannel::LatestWins, *slot);
            ++attempts;
            --mLatestRate.tokens;
            if (result == TransportResult::Accepted)
            {
                slot.reset();
                progressed = true;
                return OutboundPumpResult::Progress;
            }
            else if (result != TransportResult::WouldBlock)
                return OutboundPumpResult::TransportFailed;
            count(TransportTelemetryKind::WouldBlock, TransportChannel::LatestWins);
            return OutboundPumpResult::Blocked;
        };
        while (!mCompactLatest.empty() && attempts < mPolicy.sendAttemptsPerPump && mLatestRate.tokens != 0)
        {
            const TransportResult result
                = runtime.sendQueued(connection, TransportChannel::LatestWins, mCompactLatest.front());
            ++attempts;
            --mLatestRate.tokens;
            if (result == TransportResult::Accepted)
            {
                mCompactLatest.pop_front();
                progressed = true;
            }
            else if (result == TransportResult::WouldBlock)
            {
                count(TransportTelemetryKind::WouldBlock, TransportChannel::LatestWins);
                break;
            }
            else
            {
                if (progressed)
                    runtime.flush(connection);
                return OutboundPumpResult::TransportFailed;
            }
        }
        std::array<std::optional<std::vector<std::byte>>*, 4> worldLatest{
            &mLatest, &mActorLatest, &mEquipmentLatest, &mCombatLatest
        };
        const auto firstLatest = mNextWorldLatest;
        for (std::size_t offset = 0; offset < worldLatest.size() && attempts < mPolicy.sendAttemptsPerPump
             && mLatestRate.tokens != 0;
             ++offset)
        {
            const auto index = (firstLatest + offset) % worldLatest.size();
            const auto result = sendLatest(*worldLatest[index]);
            if (result == OutboundPumpResult::TransportFailed)
            {
                if (progressed)
                    runtime.flush(connection);
                return result;
            }
            if (result == OutboundPumpResult::Idle)
                continue;
            mNextWorldLatest = (index + 1) % worldLatest.size();
            if (result == OutboundPumpResult::Blocked)
                break;
        }

        if (mPlayerControlLatest && attempts < mPolicy.sendAttemptsPerPump && mPlayerControlRate.tokens != 0)
        {
            const auto result
                = runtime.sendQueued(connection, TransportChannel::PlayerControlLatest, *mPlayerControlLatest);
            ++attempts;
            --mPlayerControlRate.tokens;
            if (result == TransportResult::Accepted)
            {
                mPlayerControlLatest.reset();
                progressed = true;
            }
            else if (result != TransportResult::WouldBlock)
            {
                if (progressed)
                    runtime.flush(connection);
                return OutboundPumpResult::TransportFailed;
            }
            else count(TransportTelemetryKind::WouldBlock, TransportChannel::PlayerControlLatest);
        }
        if (mPresentationLatest && attempts < mPolicy.sendAttemptsPerPump && mPresentationRate.tokens != 0)
        {
            const TransportResult result
                = runtime.sendQueued(connection, TransportChannel::PresentationLatest, *mPresentationLatest);
            ++attempts;
            --mPresentationRate.tokens;
            if (result == TransportResult::Accepted)
            {
                mPresentationLatest.reset();
                progressed = true;
            }
            else if (result != TransportResult::WouldBlock)
            {
                if (progressed)
                    runtime.flush(connection);
                return OutboundPumpResult::TransportFailed;
            }
            else
                count(TransportTelemetryKind::WouldBlock, TransportChannel::PresentationLatest);
        }
        while (!mKeyedPresentationLatest.empty() && attempts < mPolicy.sendAttemptsPerPump
            && mPresentationRate.tokens != 0)
        {
            auto it = mKeyedPresentationLatest.begin();
            const TransportResult result
                = runtime.sendQueued(connection, TransportChannel::PresentationLatest, it->second);
            ++attempts;
            --mPresentationRate.tokens;
            if (result == TransportResult::Accepted)
            {
                mKeyedPresentationLatest.erase(it);
                progressed = true;
            }
            else if (result == TransportResult::WouldBlock)
            {
                count(TransportTelemetryKind::WouldBlock, TransportChannel::PresentationLatest);
                break;
            }
            else
            {
                if (progressed)
                    runtime.flush(connection);
                return OutboundPumpResult::TransportFailed;
            }
        }

        // The initial burst reserves an early opportunity for latest-state
        // traffic. Spend the remaining bounded budget on reliable backlog.
        if (!sendReliable(mPolicy.sendAttemptsPerPump))
        {
            if (progressed)
                runtime.flush(connection);
            return OutboundPumpResult::TransportFailed;
        }
        if (progressed)
            runtime.flush(connection);

        if (reliableBlocked)
        {
            if (!mFirstReliableBlock)
                mFirstReliableBlock = nowMilliseconds;
            ++mConsecutiveReliableBlocks;
            if (shouldEvict(nowMilliseconds))
            {
                runtime.close(connection, TransportCloseMode::Abort);
                count(TransportTelemetryKind::Evicted, TransportChannel::ReliableOrdered, 1,
                    StableNetworkReason::SlowPeer);
                clear();
                return OutboundPumpResult::SlowPeerEvicted;
            }
            return progressed ? OutboundPumpResult::Progress : OutboundPumpResult::Blocked;
        }
        if (progressed || mReliable.empty())
        {
            mFirstReliableBlock.reset();
            mConsecutiveReliableBlocks = 0;
        }
        if (progressed)
        {
            queueGauges();
            return OutboundPumpResult::Progress;
        }
        return mReliable.empty() && !hasLatest()
            ? OutboundPumpResult::Idle
            : OutboundPumpResult::Blocked;
    }

    void OutboundTransportQueue::clear() noexcept
    {
        mReliable.clear();
        mLatest.reset();
        mActorLatest.reset();
        mEquipmentLatest.reset();
        mCombatLatest.reset();
        mCompactLatest.clear();
        mPresentationLatest.reset();
        mKeyedPresentationLatest.clear();
        mPlayerControlLatest.reset();
        mReliableBytes = 0;
        mFirstReliableBlock.reset();
        mConsecutiveReliableBlocks = 0;
        queueGauges();
    }

    void OutboundTransportQueue::count(TransportTelemetryKind kind, TransportChannel channel, std::uint64_t amount,
        StableNetworkReason reason) noexcept
    {
        const auto kindIndex = static_cast<std::size_t>(kind);
        if (kindIndex >= mCounters.size())
            return;
        auto& value = mCounters[kindIndex][channelIndex(channel)];
        value = saturatingTelemetryAdd(value, amount);
        (void)mTelemetry->tryRecord({ kind, TransportTelemetryDirection::Outbound, channel, value, reason });
    }

    void OutboundTransportQueue::gauge(
        TransportTelemetryKind kind, TransportChannel channel, std::uint64_t value) noexcept
    {
        (void)mTelemetry->tryRecord(
            { kind, TransportTelemetryDirection::Outbound, channel, value, StableNetworkReason::None });
    }

    void OutboundTransportQueue::queueGauges() noexcept
    {
        gauge(TransportTelemetryKind::QueuedMessages, TransportChannel::ReliableOrdered, mReliable.size());
        gauge(TransportTelemetryKind::QueuedBytes, TransportChannel::ReliableOrdered, mReliableBytes);
        std::size_t compactBytes = 0;
        for (const auto& chunk : mCompactLatest)
            compactBytes += chunk.size();
        std::size_t keyedPresentationBytes = 0;
        for (const auto& [_, frame] : mKeyedPresentationLatest)
            keyedPresentationBytes += frame.size();
        gauge(TransportTelemetryKind::QueuedMessages, TransportChannel::LatestWins,
            (mLatest ? 1 : 0) + (mActorLatest ? 1 : 0) + (mEquipmentLatest ? 1 : 0) + (mCombatLatest ? 1 : 0)
                + mCompactLatest.size());
        gauge(TransportTelemetryKind::QueuedBytes, TransportChannel::LatestWins,
            (mLatest ? mLatest->size() : 0) + (mActorLatest ? mActorLatest->size() : 0)
                + (mEquipmentLatest ? mEquipmentLatest->size() : 0) + (mCombatLatest ? mCombatLatest->size() : 0)
                + compactBytes);
        gauge(TransportTelemetryKind::QueuedMessages, TransportChannel::PresentationLatest,
            (mPresentationLatest ? 1 : 0) + mKeyedPresentationLatest.size());
        gauge(TransportTelemetryKind::QueuedBytes, TransportChannel::PresentationLatest,
            (mPresentationLatest ? mPresentationLatest->size() : 0) + keyedPresentationBytes);
        gauge(TransportTelemetryKind::QueuedMessages, TransportChannel::PlayerControlLatest, mPlayerControlLatest ? 1 : 0);
        gauge(TransportTelemetryKind::QueuedBytes, TransportChannel::PlayerControlLatest,
            mPlayerControlLatest ? mPlayerControlLatest->size() : 0);
    }

    std::optional<OutboundQueueSet> OutboundQueueSet::create(OutboundQueuePolicy policy, std::size_t connections)
    {
        if (connections == 0 || connections > OutboundQueuePolicy::MaxConnections)
            return std::nullopt;
        return OutboundQueueSet(policy, connections, &sNullTransportTelemetry);
    }

    std::optional<OutboundQueueSet> OutboundQueueSet::create(
        OutboundQueuePolicy policy, std::size_t connections, TransportTelemetrySink& telemetry)
    {
        if (connections == 0 || connections > OutboundQueuePolicy::MaxConnections)
            return std::nullopt;
        return OutboundQueueSet(policy, connections, &telemetry);
    }

    TransportResult OutboundQueueSet::attach(TransportConnectionId connection)
    {
        if (mQueues.contains(connection))
            return TransportResult::AlreadyFinalized;
        if (mQueues.size() >= mConnectionLimit)
            return TransportResult::AtCapacity;
        mQueues.try_emplace(connection, mPolicy, *mTelemetry);
        return TransportResult::Accepted;
    }

    TransportResult OutboundQueueSet::detach(TransportConnectionId connection) noexcept
    {
        return mQueues.erase(connection) == 1 ? TransportResult::Accepted : TransportResult::UnknownId;
    }

    TransportResult OutboundQueueSet::enqueue(
        TransportConnectionId connection, TransportChannel channel, std::span<const std::byte> message,
        std::uint64_t coalesceKey)
    {
        const auto found = mQueues.find(connection);
        return found == mQueues.end() ? TransportResult::UnknownId : found->second.enqueue(channel, message, coalesceKey);
    }

    TransportResult OutboundQueueSet::replaceCompactLatest(
        TransportConnectionId connection, std::vector<std::vector<std::byte>> chunks)
    {
        const auto found = mQueues.find(connection);
        if (found == mQueues.end())
            return TransportResult::UnknownId;
        const auto maximum = maximumTransportMessageBytes(TransportChannel::LatestWins);
        if (!maximum || chunks.empty())
            return TransportResult::InvalidInput;
        for (const auto& chunk : chunks)
        {
            if (chunk.empty())
                return TransportResult::InvalidInput;
            if (chunk.size() > *maximum)
                return TransportResult::MessageTooLarge;
        }
        found->second.replaceCompactLatest(std::move(chunks));
        return TransportResult::Accepted;
    }

    TransportResult OutboundQueueSet::enqueuePair(TransportConnectionId connection, TransportChannel firstChannel,
        std::span<const std::byte> first, TransportChannel secondChannel, std::span<const std::byte> second)
    {
        const auto found = mQueues.find(connection);
        return found == mQueues.end() ? TransportResult::UnknownId
                                      : found->second.enqueuePair(firstChannel, first, secondChannel, second);
    }

    TransportResult OutboundQueueSet::enqueuePairsAtomically(std::span<const AtomicPair> pairs)
    {
        if (pairs.empty() || pairs.size() > mConnectionLimit)
            return TransportResult::InvalidInput;
        std::map<TransportConnectionId, OutboundTransportQueue> staged;
        for (const auto& pair : pairs)
        {
            auto target = staged.find(pair.connection);
            if (target == staged.end())
            {
                const auto existing = mQueues.find(pair.connection);
                if (existing == mQueues.end())
                    return TransportResult::UnknownId;
                target = staged.emplace(pair.connection, existing->second).first;
            }
            const auto result
                = target->second.enqueuePair(pair.firstChannel, pair.first, pair.secondChannel, pair.second);
            if (result != TransportResult::Accepted)
                return result;
        }
        for (auto& [connection, queue] : staged)
            mQueues.find(connection)->second = std::move(queue);
        return TransportResult::Accepted;
    }

    TransportResult OutboundQueueSet::enqueueMessagesAtomically(std::span<const AtomicMessage> messages)
    {
        constexpr std::size_t MaximumAtomicMessagesPerConnection = OutboundQueuePolicy::MaxReliableMessages + 16;
        if (messages.empty() || messages.size() > mConnectionLimit * MaximumAtomicMessagesPerConnection)
            return TransportResult::InvalidInput;
        struct PreflightBudget
        {
            OutboundTransportQueue* queue = nullptr;
            std::size_t addedReliableMessages = 0;
            std::size_t addedReliableBytes = 0;
        };
        std::map<TransportConnectionId, PreflightBudget> budgets;
        for (const auto& message : messages)
        {
            const auto maximum = maximumTransportMessageBytes(message.channel);
            if (!maximum || message.bytes.empty())
                return TransportResult::InvalidInput;
            if (message.bytes.size() > *maximum)
                return TransportResult::MessageTooLarge;
            auto target = budgets.find(message.connection);
            if (target == budgets.end())
            {
                const auto existing = mQueues.find(message.connection);
                if (existing == mQueues.end())
                    return TransportResult::UnknownId;
                target = budgets.emplace(message.connection, PreflightBudget{ &existing->second, 0, 0 }).first;
            }
            if (message.channel == TransportChannel::ReliableOrdered)
            {
                const auto& queue = *target->second.queue;
                const auto& policy = queue.policy();
                const std::size_t totalMessages = queue.reliableMessages() + target->second.addedReliableMessages;
                const std::size_t totalBytes = queue.reliableBytes() + target->second.addedReliableBytes;
                if (totalMessages >= policy.reliableMessages
                    || message.bytes.size() > policy.reliableBytes - totalBytes)
                    return TransportResult::WouldBlock;
                ++target->second.addedReliableMessages;
                target->second.addedReliableBytes += message.bytes.size();
            }
        }
        for (const auto& message : messages)
        {
            const auto result
                = budgets.at(message.connection).queue->enqueue(message.channel, message.bytes, message.coalesceKey);
            if (result != TransportResult::Accepted)
                return result;
        }
        return TransportResult::Accepted;
    }

    OutboundQueueSet::PerConnectionAdmissionResult OutboundQueueSet::enqueueMessagesPerConnection(
        std::span<const AtomicMessage> messages)
    {
        PerConnectionAdmissionResult result;
        if (messages.empty())
            return result;
        struct ConnectionBudget
        {
            OutboundTransportQueue* queue = nullptr;
            std::size_t addedReliableMessages = 0;
            std::size_t addedReliableBytes = 0;
            bool failed = false;
        };
        std::map<TransportConnectionId, ConnectionBudget> budgets;
        for (const auto& message : messages)
        {
            const auto maximum = maximumTransportMessageBytes(message.channel);
            if (!maximum || message.bytes.empty())
            {
                result.invalidInputError = TransportResult::InvalidInput;
                return result;
            }
            if (message.bytes.size() > *maximum)
            {
                result.invalidInputError = TransportResult::MessageTooLarge;
                return result;
            }
            auto target = budgets.find(message.connection);
            if (target == budgets.end())
            {
                const auto existing = mQueues.find(message.connection);
                if (existing == mQueues.end())
                {
                    target = budgets.emplace(message.connection, ConnectionBudget{ nullptr, 0, 0, true }).first;
                    result.failedConnections.push_back(message.connection);
                    continue;
                }
                target = budgets.emplace(message.connection, ConnectionBudget{ &existing->second, 0, 0, false }).first;
            }
            if (target->second.failed)
                continue;
            if (message.channel == TransportChannel::ReliableOrdered)
            {
                const auto& queue = *target->second.queue;
                const auto& policy = queue.policy();
                const std::size_t totalMessages = queue.reliableMessages() + target->second.addedReliableMessages;
                const std::size_t totalBytes = queue.reliableBytes() + target->second.addedReliableBytes;
                if (totalMessages >= policy.reliableMessages
                    || message.bytes.size() > policy.reliableBytes - totalBytes)
                {
                    target->second.failed = true;
                    result.failedConnections.push_back(message.connection);
                    continue;
                }
                ++target->second.addedReliableMessages;
                target->second.addedReliableBytes += message.bytes.size();
            }
        }
        for (const auto& message : messages)
        {
            auto& budget = budgets.at(message.connection);
            if (budget.failed || !budget.queue)
                continue;
            (void)budget.queue->enqueue(message.channel, message.bytes, message.coalesceKey);
        }
        return result;
    }

    std::optional<OutboundPumpResult> OutboundQueueSet::pump(
        TransportRuntime& runtime, TransportConnectionId connection, std::uint64_t nowMilliseconds)
    {
        const auto found = mQueues.find(connection);
        if (found == mQueues.end())
            return std::nullopt;
        const OutboundPumpResult result = found->second.pump(runtime, connection, nowMilliseconds);
        if (result == OutboundPumpResult::SlowPeerEvicted)
            mQueues.erase(found);
        return result;
    }

    std::optional<bool> OutboundQueueSet::hasPending(TransportConnectionId connection) const noexcept
    {
        const auto found = mQueues.find(connection);
        if (found == mQueues.end())
            return std::nullopt;
        return found->second.reliableMessages() != 0 || found->second.hasLatest();
    }
}
