#ifndef TES3MP_SERVER_PROTOCOL_PROFILE_HPP
#define TES3MP_SERVER_PROTOCOL_PROFILE_HPP

#include <tes3mp/authentication.hpp>
#include <tes3mp/protocol_handshake.hpp>

#include <cstddef>
#include <cstdint>

namespace TES3MP::ServerApp
{
    inline constexpr std::uint16_t ServerProtocolMajor = CurrentProtocolMajor;
    inline constexpr std::uint16_t ServerProtocolMinor = CurrentProtocolMinor;
    inline constexpr std::size_t SourceAuthenticationBurst = 8;
    inline constexpr std::size_t GlobalAuthenticationBurst = 128;
    inline constexpr std::uint64_t AuthenticationRefillMilliseconds = 1'000;
    inline constexpr std::size_t DefaultConnectionCapacity = 64;

    constexpr bool disconnectGraceAccepted(std::uint64_t milliseconds) noexcept
    {
        return milliseconds >= MinimumResumeTokenLifetimeMilliseconds
            && milliseconds <= MaximumResumeTokenLifetimeMilliseconds;
    }
}

#endif
