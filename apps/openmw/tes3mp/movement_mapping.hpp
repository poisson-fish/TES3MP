#ifndef OPENMW_TES3MP_MOVEMENT_MAPPING_HPP
#define OPENMW_TES3MP_MOVEMENT_MAPPING_HPP

#include "remote_motion.hpp"

#include <tes3mp/protocol_exchange.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace TES3MP::OpenMWAdapter
{
    constexpr std::int64_t DesktopFixtureSpeedQuantaPerTick = 4096;

    // Engine-space yaw in radians; world velocity and network facing share the
    // conversion declared in remote_motion.hpp.
    LocomotionIntent mapPlanarMovement(double right, double forward, double yawRadians,
        LocomotionMode mode = LocomotionMode::Walk) noexcept;
    std::uint64_t movementCorrectionDistanceQuanta(
        Position3 authoritative, double localXQuanta, double localYQuanta, double localZQuanta) noexcept;

    class MotionIntentTracker
    {
    public:
        explicit MotionIntentTracker(MovementMetricSink* metrics = nullptr) noexcept
            : mMetrics(metrics)
        {
        }

        void sample(LocomotionIntent intent, MonotonicInstant sampledAt) noexcept;
        void observeAcknowledgement(
            std::optional<CommandSequence> acknowledgement, MonotonicInstant observedAt) noexcept;
        std::optional<LocomotionIntent> next(LinearVelocity3 authoritativeVelocity) const noexcept;
        bool markQueued(CommandSequence sequence, LocomotionIntent intent, MonotonicInstant queuedAt) noexcept;
        std::uint8_t latestControlSubsteps(LocomotionInputSequence sequence, MonotonicInstant now) const noexcept;
        bool pending() const noexcept { return mPending.has_value(); }
        void clear() noexcept;

    private:
        struct PendingIntent
        {
            CommandSequence sequence;
            MonotonicInstant queuedAt;
            std::optional<MonotonicInstant> stopObservedAt;
        };

        struct DesiredIntent
        {
            LocomotionIntent intent;
            MonotonicInstant sampledAt;
        };

        MovementMetricSink* mMetrics = nullptr;
        std::optional<DesiredIntent> mDesired;
        std::optional<PendingIntent> mPending;
        std::optional<LocomotionIntent> mLastQueued;
        std::optional<MonotonicInstant> mNextControlSampleAt;
        std::optional<MonotonicInstant> mLastControlQueuedAt;
        std::optional<CommandSequence> mLastControlSequence;
        std::optional<CommandSequence> mJumpQueuedSequence;
        bool mJumpPending = false, mLastSampleJump = false;
    };

    inline constexpr std::size_t MaximumPoseEvidenceSources = 256;
    inline constexpr std::uint64_t RemotePoseFreshNanoseconds = 100'000'000;
    inline constexpr std::uint64_t RemotePoseFallbackBlendNanoseconds = RemoteCorrectionBlendNanoseconds;

    class PoseEvidenceTracker
    {
    public:
        explicit PoseEvidenceTracker(MovementMetricSink* metrics = nullptr) noexcept
            : mMetrics(metrics)
        {
        }

        void observe(EntityId source, AuthorityEpoch epoch, PoseSampleSequence sequence,
            MonotonicInstant receivedAt) noexcept;
        void retain(std::span<const SpatialEntitySnapshot> visible) noexcept;
        void advance(MonotonicInstant now) noexcept;
        double poseWeight(EntityId source, AuthorityEpoch epoch, MonotonicInstant now) const noexcept;
        void clear() noexcept;

    private:
        struct Source
        {
            EntityId entity;
            AuthorityEpoch epoch;
            PoseSampleSequence sequence;
            MonotonicInstant receivedAt;
        };

        MovementMetricSink* mMetrics = nullptr;
        std::array<std::optional<Source>, MaximumPoseEvidenceSources> mSources{};
    };
}

#endif
