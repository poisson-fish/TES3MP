#ifndef TES3MP_TEST_SUPPORT_ADVERSE_PROFILES_HPP
#define TES3MP_TEST_SUPPORT_ADVERSE_PROFILES_HPP

#include "fault_injecting_link.hpp"

#include <tes3mp/transport.hpp>

#include <cstdint>
#include <optional>

namespace TES3MP::TestSupport
{
    inline constexpr std::uint64_t AdverseNetworkSeed = 0x745345334d505f37ULL;
    inline constexpr std::uint64_t AdverseLatencyNanoseconds = 50'000'000;
    inline constexpr std::uint64_t AdverseJitterNanoseconds = 20'000'000;
    inline constexpr std::uint64_t AdverseReorderNanoseconds = 30'000'000;
    inline constexpr std::uint32_t AdverseLossPartsPerMillion = 50'000;
    inline constexpr std::uint32_t AdverseDuplicationPartsPerMillion = 50'000;
    inline constexpr std::uint64_t AdverseStallNanoseconds = 500'000'000;
    inline constexpr std::size_t AdverseReconnectCycles = 32;
    inline constexpr std::size_t AdverseDeterministicSoakTicks = 10'000;

    enum class AdverseNetworkProfile : std::uint8_t
    {
        LatencyJitterReorder,
        SampledStateLossDuplication,
        ReliableDuplicationReorder,
    };

    inline std::optional<FaultProfile> makeAdverseNetworkProfile(AdverseNetworkProfile profile) noexcept
    {
        const auto loss
            = profile == AdverseNetworkProfile::SampledStateLossDuplication ? AdverseLossPartsPerMillion : 0;
        const auto duplication
            = profile == AdverseNetworkProfile::LatencyJitterReorder ? 0 : AdverseDuplicationPartsPerMillion;
        return FaultProfile::create(AdverseLatencyNanoseconds, AdverseJitterNanoseconds, AdverseReorderNanoseconds,
            loss, duplication, OutboundQueuePolicy::MaxReliableMessages, OutboundQueuePolicy::MaxReliableBytes);
    }
}

#endif
