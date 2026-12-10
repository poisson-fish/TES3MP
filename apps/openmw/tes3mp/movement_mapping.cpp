#include "movement_mapping.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace TES3MP::OpenMWAdapter
{
    std::uint64_t movementCorrectionDistanceQuanta(
        Position3 authoritative, double localXQuanta, double localYQuanta, double localZQuanta) noexcept
    {
        const double distance = std::hypot(static_cast<double>(authoritative.x()) - localXQuanta,
            static_cast<double>(authoritative.y()) - localYQuanta,
            static_cast<double>(authoritative.z()) - localZQuanta);
        if (!std::isfinite(distance) || distance >= static_cast<double>(std::numeric_limits<std::uint64_t>::max()))
            return std::numeric_limits<std::uint64_t>::max();
        return static_cast<std::uint64_t>(std::floor(distance + 0.5));
    }

    void MotionIntentTracker::sample(LocomotionIntent intent, MonotonicInstant sampledAt) noexcept
    {
        if (intent.controls().jump && !mLastSampleJump)
            mJumpPending = true;
        mLastSampleJump = intent.controls().jump;
        mDesired.emplace(DesiredIntent{ intent, sampledAt });
    }

    void MotionIntentTracker::observeAcknowledgement(
        std::optional<CommandSequence> acknowledgement, MonotonicInstant observedAt) noexcept
    {
        if (mJumpQueuedSequence && acknowledgement && *acknowledgement >= *mJumpQueuedSequence)
        {
            mJumpQueuedSequence.reset();
            mJumpPending = false;
        }
        if (mPending && acknowledgement && *acknowledgement >= mPending->sequence)
        {
            if (mMetrics && observedAt >= mPending->queuedAt)
            {
                const std::uint64_t elapsed = observedAt.nanoseconds() - mPending->queuedAt.nanoseconds();
                (void)mMetrics->tryRecord({ MovementMetricKey::CommandAcknowledgementNanoseconds, elapsed });
                if (mPending->stopObservedAt && observedAt >= *mPending->stopObservedAt)
                    (void)mMetrics->tryRecord({ MovementMetricKey::StopAcknowledgementNanoseconds,
                        observedAt.nanoseconds() - mPending->stopObservedAt->nanoseconds() });
            }
            mPending.reset();
        }
    }

    std::optional<LocomotionIntent> MotionIntentTracker::next() const noexcept
    {
        if (!mDesired)
            return std::nullopt;
        if (!mNextControlSampleAt || mDesired->sampledAt >= *mNextControlSampleAt)
        {
            auto controls = mDesired->intent.controls();
            controls.jump |= mJumpPending;
            return LocomotionIntent(mDesired->intent.mode(), mDesired->intent.rootFacing(), controls);
        }
        return std::nullopt;
    }

    bool MotionIntentTracker::markQueued(
        CommandSequence sequence, LocomotionIntent intent, MonotonicInstant queuedAt) noexcept
    {
        std::optional<MonotonicInstant> stopObservedAt;
        const auto& controls = intent.controls();
        const bool stopped = controls.right == 0 && controls.forward == 0 && controls.vertical == 0 && !controls.jump;
        if (stopped && mDesired)
        {
            const auto& desired = mDesired->intent.controls();
            if (desired.right == 0 && desired.forward == 0 && desired.vertical == 0 && !desired.jump)
                stopObservedAt = mDesired->sampledAt;
        }
        if (!mPending || (stopObservedAt && !mPending->stopObservedAt))
            mPending.emplace(PendingIntent{ sequence, queuedAt, stopObservedAt });
        mLastQueued = intent;
        // Preserve the 30 Hz phase across render-frame rounding. Starting
        // each interval at the actual send turns a 60 Hz renderer into a
        // 20 Hz sender whenever two frames take just under one interval.
        constexpr std::uint64_t interval = 33'333'334;
        const auto now = queuedAt.nanoseconds();
        const auto phase = mNextControlSampleAt ? mNextControlSampleAt->nanoseconds() : now;
        const auto remaining = now >= phase ? interval - (now - phase) % interval : interval;
        mNextControlSampleAt = MonotonicInstant::fromNanoseconds(
            now + std::min(remaining, std::numeric_limits<std::uint64_t>::max() - now));
        mLastControlQueuedAt = queuedAt;
        mLastControlSequence = sequence;
        if (controls.jump && !mJumpQueuedSequence)
            mJumpQueuedSequence = sequence;
        return true;
    }

    std::uint8_t MotionIntentTracker::latestControlSubsteps(
        LocomotionInputSequence sequence, MonotonicInstant now) const noexcept
    {
        if (!mLastControlQueuedAt || !mLastControlSequence || sequence.value() != mLastControlSequence->value())
            return 2;
        if (now <= *mLastControlQueuedAt)
            return 0;
        constexpr std::uint64_t substepNs = 16'666'667;
        const std::uint64_t elapsedNs = now.nanoseconds() - mLastControlQueuedAt->nanoseconds();
        const std::uint64_t steps = (elapsedNs + substepNs / 2) / substepNs;
        return static_cast<std::uint8_t>(std::min<std::uint64_t>(steps, 2));
    }

    void MotionIntentTracker::clear() noexcept
    {
        mDesired.reset();
        mPending.reset();
        mLastQueued.reset();
        mNextControlSampleAt.reset();
        mLastControlQueuedAt.reset();
        mLastControlSequence.reset();
        mJumpQueuedSequence.reset();
        mJumpPending = mLastSampleJump = false;
    }

    void PoseEvidenceTracker::observe(EntityId source, AuthorityEpoch epoch, PoseSampleSequence sequence,
        MonotonicInstant receivedAt) noexcept
    {
        auto found = std::find_if(mSources.begin(), mSources.end(),
            [&](const auto& value) { return value && value->entity == source && value->epoch == epoch; });
        if (found == mSources.end())
            found = std::find(mSources.begin(), mSources.end(), std::nullopt);
        if (found == mSources.end())
            return;
        if (*found)
        {
            if (sequence <= (*found)->sequence)
                return;
            const std::uint64_t previous = (*found)->sequence.value();
            if (sequence.value() > previous + 1 && mMetrics)
                (void)mMetrics->tryRecord({ MovementMetricKey::PoseLostSamples, sequence.value() - previous - 1 });
        }
        found->emplace(Source{ source, epoch, sequence, receivedAt });
    }

    void PoseEvidenceTracker::retain(std::span<const SpatialEntitySnapshot> visible) noexcept
    {
        for (auto& source : mSources)
            if (source && std::find_if(visible.begin(), visible.end(), [&](const auto& snapshot) {
                              return snapshot.entityId() == source->entity
                                  && snapshot.authorityEpoch() == source->epoch;
                          }) == visible.end())
                source.reset();
    }

    void PoseEvidenceTracker::advance(MonotonicInstant now) noexcept
    {
        if (!mMetrics)
            return;
        for (const auto& source : mSources)
            if (source)
            {
                const std::uint64_t age
                    = now >= source->receivedAt ? now.nanoseconds() - source->receivedAt.nanoseconds() : 0;
                (void)mMetrics->tryRecord({ MovementMetricKey::PoseAgeNanoseconds, age });
            }
    }

    double PoseEvidenceTracker::poseWeight(EntityId source, AuthorityEpoch epoch, MonotonicInstant now) const noexcept
    {
        const auto found = std::find_if(mSources.begin(), mSources.end(),
            [&](const auto& value) { return value && value->entity == source && value->epoch == epoch; });
        if (found == mSources.end())
            return 0.0;
        const std::uint64_t age
            = now >= (*found)->receivedAt ? now.nanoseconds() - (*found)->receivedAt.nanoseconds() : 0;
        if (age <= RemotePoseFreshNanoseconds)
            return 1.0;
        const std::uint64_t blendAge = age - RemotePoseFreshNanoseconds;
        if (blendAge >= RemotePoseFallbackBlendNanoseconds)
            return 0.0;
        return 1.0 - static_cast<double>(blendAge) / static_cast<double>(RemotePoseFallbackBlendNanoseconds);
    }

    void PoseEvidenceTracker::clear() noexcept
    {
        for (auto& source : mSources)
            source.reset();
    }
}
