#include <tes3mp/canonical_publication.hpp>

#include <limits>
#include <utility>

namespace TES3MP
{
    CanonicalStatePublication::CanonicalStatePublication(CanonicalStateVersion stateVersion, ServerTick checkpointTick,
        std::shared_ptr<const CanonicalServerState> state, std::vector<CanonicalStateChangeRecord> changes)
        : mStateVersion(stateVersion)
        , mCheckpointTick(checkpointTick)
        , mChecksum(canonicalStateChecksumV2(stateVersion, checkpointTick, *state))
        , mState(std::move(state))
        , mChanges(std::move(changes))
    {
    }

    bool operator==(const CanonicalStatePublication& left, const CanonicalStatePublication& right) noexcept
    {
        return left.mStateVersion == right.mStateVersion && left.mCheckpointTick == right.mCheckpointTick
            && left.mChecksum == right.mChecksum && *left.mState == *right.mState && left.mChanges == right.mChanges
            && left.mJoinedSessions == right.mJoinedSessions && left.mSpatialTicks == right.mSpatialTicks
            && left.mSessionLifecycle == right.mSessionLifecycle
            && left.mWeatherChanges == right.mWeatherChanges;
    }

    bool canReserveCanonicalStateVersions(CanonicalStateVersion currentVersion, std::size_t maximumChanges) noexcept
    {
        constexpr std::uint64_t MaximumVersion = std::numeric_limits<std::uint64_t>::max();
        return maximumChanges <= MaximumVersion - currentVersion.value();
    }
}
