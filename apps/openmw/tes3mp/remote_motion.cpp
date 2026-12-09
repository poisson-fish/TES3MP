#include "remote_motion.hpp"
#include <bit>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

namespace TES3MP::OpenMWAdapter
{
    namespace
    {
        constexpr std::uint64_t NanosecondsPerSecond = 1'000'000'000;
        constexpr std::uint64_t ServerTicksPerSecond = 30;

        RemoteMotionPose poseFrom(const RemoteMotionSample& sample, double x, double y, double z) noexcept
        {
            return { sample.transform.cell(), x, y, z, sample.transform.orientation(), sample.linearVelocity,
                sample.locomotionMode };
        }

        RemoteMotionPose exactPose(const RemoteMotionSample& sample) noexcept
        {
            const auto position = sample.transform.position();
            return poseFrom(sample, static_cast<double>(position.x()), static_cast<double>(position.y()),
                static_cast<double>(position.z()));
        }

        std::uint64_t roundedDistance(double distance) noexcept
        {
            if (!std::isfinite(distance) || distance >= static_cast<double>(std::numeric_limits<std::uint64_t>::max()))
                return std::numeric_limits<std::uint64_t>::max();
            return static_cast<std::uint64_t>(std::floor(distance + 0.5));
        }

        std::uint64_t saturatingAdd(std::uint64_t left, std::uint64_t right) noexcept
        {
            if (right > std::numeric_limits<std::uint64_t>::max() - left)
                return std::numeric_limits<std::uint64_t>::max();
            return left + right;
        }

        std::uint64_t roundedServerTicks(std::uint64_t nanoseconds) noexcept
        {
            const std::uint64_t seconds = nanoseconds / NanosecondsPerSecond;
            const std::uint64_t remainder = nanoseconds % NanosecondsPerSecond;
            if (seconds > (std::numeric_limits<std::uint64_t>::max() - ServerTicksPerSecond) / ServerTicksPerSecond)
                return std::numeric_limits<std::uint64_t>::max();
            return seconds * ServerTicksPerSecond
                + (remainder * ServerTicksPerSecond + NanosecondsPerSecond / 2) / NanosecondsPerSecond;
        }
    }

    Turn32 networkTurnFromOpenMW(double radians) noexcept
    {
        if (!std::isfinite(radians)) return Turn32::fromValue(0);
        double turns = std::fmod(-radians / (2.0 * std::numbers::pi), 1.0);
        if (turns < 0.0) turns += 1.0;
        return Turn32::fromUnnormalized(static_cast<uint64_t>(std::floor(turns * 4294967296.0 + 0.5)));
    }

    double openMWRadiansFromNetwork(Turn32 turn) noexcept
    {
        // Signed angles preserve pitch around zero when the world clamps it.
        return -double(std::bit_cast<int32_t>(turn.value())) * (2.0 * std::numbers::pi / 4294967296.0);
    }

    RemoteLocomotionAnimation remoteLocomotionAnimation(const RemoteMotionPose& pose) noexcept
    {
        if (pose.locomotionMode == LocomotionMode::Jump)
            return RemoteLocomotionAnimation::Jump;
        const double worldX = static_cast<double>(pose.velocity.x());
        const double worldY = static_cast<double>(pose.velocity.y());
        if (worldX == 0.0 && worldY == 0.0)
        {
            return pose.locomotionMode == LocomotionMode::Sneak ? RemoteLocomotionAnimation::SneakIdle
                                                                : RemoteLocomotionAnimation::Idle;
        }

        const double yaw = openMWRadiansFromNetwork(pose.orientation.z());
        const double sine = std::sin(yaw);
        const double cosine = std::cos(yaw);
        const double right = cosine * worldX - sine * worldY;
        const double forward = sine * worldX + cosine * worldY;
        const bool longitudinal = std::abs(forward) >= std::abs(right);
        const std::size_t direction = longitudinal ? (forward >= 0.0 ? 0 : 1) : (right < 0.0 ? 2 : 3);
        constexpr std::array walk{ RemoteLocomotionAnimation::WalkForward, RemoteLocomotionAnimation::WalkBack,
            RemoteLocomotionAnimation::WalkLeft, RemoteLocomotionAnimation::WalkRight };
        constexpr std::array run{ RemoteLocomotionAnimation::RunForward, RemoteLocomotionAnimation::RunBack,
            RemoteLocomotionAnimation::RunLeft, RemoteLocomotionAnimation::RunRight };
        constexpr std::array sneak{ RemoteLocomotionAnimation::SneakForward, RemoteLocomotionAnimation::SneakBack,
            RemoteLocomotionAnimation::SneakLeft, RemoteLocomotionAnimation::SneakRight };
        if (pose.locomotionMode == LocomotionMode::Run)
            return run[direction];
        if (pose.locomotionMode == LocomotionMode::Sneak)
            return sneak[direction];
        return walk[direction];
    }

    ObservationResult BoundedMovementMetricSink::tryRecord(MovementMetric metric) noexcept
    {
        const auto index = static_cast<std::size_t>(metric.key);
        if (index >= mSummaries.size() || mAccepted == mCapacity)
        {
            if (mDropped != std::numeric_limits<std::size_t>::max())
                ++mDropped;
            return ObservationResult::Dropped;
        }
        auto& summary = mSummaries[index];
        if (summary.samples == 0)
            summary.minimum = metric.value;
        else
            summary.minimum = std::min(summary.minimum, metric.value);
        summary.maximum = std::max(summary.maximum, metric.value);
        summary.total = saturatingAdd(summary.total, metric.value);
        ++summary.samples;
        ++mAccepted;
        return ObservationResult::Accepted;
    }

    const char* movementMetricName(MovementMetricKey key) noexcept
    {
        switch (key)
        {
            case MovementMetricKey::CommandAcknowledgementNanoseconds:
                return "command_ack_nanoseconds";
            case MovementMetricKey::StopAcknowledgementNanoseconds:
                return "stop_ack_nanoseconds";
            case MovementMetricKey::LocalCorrectionDistanceQuanta:
                return "local_correction_distance_quanta";
            case MovementMetricKey::SnapshotAgeNanoseconds:
                return "remote_snapshot_age_nanoseconds";
            case MovementMetricKey::BufferDepth:
                return "remote_buffer_depth";
            case MovementMetricKey::ExtrapolationNanoseconds:
                return "remote_extrapolation_nanoseconds";
            case MovementMetricKey::CorrectionDistanceQuanta:
                return "remote_correction_distance_quanta";
            case MovementMetricKey::HardSnaps:
                return "remote_hard_snaps";
            case MovementMetricKey::PoseAgeNanoseconds:
                return "pose_age_nanoseconds";
            case MovementMetricKey::PoseLostSamples:
                return "pose_lost_samples";
            case MovementMetricKey::Count:
                return "unknown";
        }
        return "unknown";
    }

    RemoteMotionBuffer::RemoteMotionBuffer(RemoteMotionMetricSink& metrics) noexcept
        : mMetrics(metrics)
    {
    }

    void RemoteMotionBuffer::record(RemoteMotionMetricKey key, std::uint64_t value) noexcept
    {
        (void)mMetrics.tryRecord({ key, value });
    }

    void RemoteMotionBuffer::resetTo(
        const RemoteMotionSample& sample, MonotonicInstant receivedAt, bool countHardSnap) noexcept
    {
        for (auto& value : mSamples)
            value.reset();
        mSamples[0].emplace(Sample{ sample, receivedAt });
        mSampleCount = 1;
        mStarted = false;
        mCursorTick = sample.serverTick.value();
        mCursorFraction = 0;
        mPlaybackDelayTicks = RemotePlaybackDelayFloorTicks;
        mStableArrivalSamples = 0;
        mDelayDebtNanoseconds = 0;
        mLastAdvance = receivedAt;
        mLastSnapshot = receivedAt;
        mCorrection = {};
        mCorrectionEnds.reset();
        record(RemoteMotionMetricKey::BufferDepth, 1);
        if (countHardSnap)
            record(RemoteMotionMetricKey::HardSnaps, 1);
    }

    void RemoteMotionBuffer::adaptPlaybackDelay(
        const RemoteMotionSample& sample, MonotonicInstant receivedAt) noexcept
    {
        if (mSampleCount == 0)
            return;
        const Sample& newest = *mSamples[mSampleCount - 1];
        if (sample.serverTick <= newest.snapshot.serverTick || receivedAt < newest.receivedAt)
            return;
        const std::uint64_t tickDelta = sample.serverTick.value() - newest.snapshot.serverTick.value();
        const std::uint64_t arrivalTicks
            = roundedServerTicks(receivedAt.nanoseconds() - newest.receivedAt.nanoseconds());
        if (arrivalTicks > tickDelta)
        {
            const std::uint64_t next = std::min(RemotePlaybackDelayCeilingTicks,
                saturatingAdd(RemotePlaybackDelayFloorTicks, arrivalTicks - tickDelta));
            if (next > mPlaybackDelayTicks)
            {
                mDelayDebtNanoseconds = saturatingAdd(mDelayDebtNanoseconds,
                    (next - mPlaybackDelayTicks) * (NanosecondsPerSecond / ServerTicksPerSecond));
                mPlaybackDelayTicks = next;
            }
            mStableArrivalSamples = 0;
            return;
        }
        if (mPlaybackDelayTicks == RemotePlaybackDelayFloorTicks)
            return;
        if (++mStableArrivalSamples >= RemotePlaybackStableSamples)
        {
            --mPlaybackDelayTicks;
            mStableArrivalSamples = 0;
            if (mStarted && mCursorTick < sample.serverTick.value())
            {
                ++mCursorTick;
                mCursorFraction = 0;
            }
        }
    }

    void RemoteMotionBuffer::advanceCursor(MonotonicInstant now) noexcept
    {
        if (!mLastAdvance)
        {
            mLastAdvance = now;
            return;
        }
        if (now < *mLastAdvance)
        {
            mLastAdvance = now;
            return;
        }
        const std::uint64_t elapsed = now.nanoseconds() - mLastAdvance->nanoseconds();
        mLastAdvance = now;
        if (!mStarted || mSampleCount == 0)
            return;

        const std::uint64_t debtPaid = std::min(elapsed, mDelayDebtNanoseconds);
        mDelayDebtNanoseconds -= debtPaid;
        const std::uint64_t playableElapsed = elapsed - debtPaid;

        const std::uint64_t seconds = playableElapsed / NanosecondsPerSecond;
        const std::uint64_t remainder = playableElapsed % NanosecondsPerSecond;
        if (seconds > (std::numeric_limits<std::uint64_t>::max() - mCursorTick) / ServerTicksPerSecond)
        {
            mCursorTick = std::numeric_limits<std::uint64_t>::max();
            mCursorFraction = 0;
        }
        else
        {
            mCursorTick += seconds * ServerTicksPerSecond;
            const std::uint64_t scaled = remainder * ServerTicksPerSecond + mCursorFraction;
            const std::uint64_t whole = scaled / NanosecondsPerSecond;
            mCursorFraction = scaled % NanosecondsPerSecond;
            if (whole > std::numeric_limits<std::uint64_t>::max() - mCursorTick)
            {
                mCursorTick = std::numeric_limits<std::uint64_t>::max();
                mCursorFraction = 0;
            }
            else
                mCursorTick += whole;
        }

        const std::uint64_t newest = mSamples[mSampleCount - 1]->snapshot.serverTick.value();
        const std::uint64_t maximum = saturatingAdd(newest, MaximumRemoteExtrapolationTicks);
        if (mCursorTick > maximum || (mCursorTick == maximum && mCursorFraction != 0))
        {
            mCursorTick = maximum;
            mCursorFraction = 0;
        }
    }

    std::optional<RemoteMotionBuffer::ResolvedPose> RemoteMotionBuffer::resolve() const noexcept
    {
        if (mSampleCount == 0)
            return std::nullopt;
        if (!mStarted)
            return ResolvedPose{ exactPose(mSamples[0]->snapshot), 0 };

        const auto& first = mSamples[0]->snapshot;
        if (mCursorTick < first.serverTick.value())
            return ResolvedPose{ exactPose(first), 0 };

        std::size_t lowerIndex = 0;
        for (std::size_t index = 1; index < mSampleCount; ++index)
        {
            if (mSamples[index]->snapshot.serverTick.value() > mCursorTick
                || (mSamples[index]->snapshot.serverTick.value() == mCursorTick && mCursorFraction == 0))
                break;
            lowerIndex = index;
        }

        const auto& lower = mSamples[lowerIndex]->snapshot;
        if (lowerIndex + 1 < mSampleCount)
        {
            const auto& upper = mSamples[lowerIndex + 1]->snapshot;
            const std::uint64_t tickSpan = upper.serverTick.value() - lower.serverTick.value();
            if (tickSpan != 0)
            {
                const long double cursorDistance = static_cast<long double>(mCursorTick - lower.serverTick.value())
                    + static_cast<long double>(mCursorFraction) / NanosecondsPerSecond;
                const double ratio = static_cast<double>(cursorDistance / tickSpan);
                const auto from = lower.transform.position();
                const auto to = upper.transform.position();
                const auto interpolate = [ratio](std::int64_t a, std::int64_t b) {
                    return static_cast<double>(a) + (static_cast<double>(b) - static_cast<double>(a)) * ratio;
                };
                const auto& state = ratio < 1.0 ? lower : upper;
                auto pose = poseFrom(state, interpolate(from.x(), to.x()), interpolate(from.y(), to.y()),
                    interpolate(from.z(), to.z()));
                const auto turn = [ratio](Turn32 a, Turn32 b) {
                    const auto delta = std::bit_cast<int32_t>(uint32_t(b.value() - a.value()));
                    return Turn32::fromValue(uint32_t(a.value() + int64_t(std::llround(double(delta) * ratio))));
                };
                const auto& a = lower.transform.orientation();
                const auto& b = upper.transform.orientation();
                pose.orientation = Orientation3(turn(a.x(), b.x()), turn(a.y(), b.y()), turn(a.z(), b.z()));
                return ResolvedPose{pose, 0};
            }
        }

        const auto& newest = mSamples[mSampleCount - 1]->snapshot;
        const long double ahead = static_cast<long double>(mCursorTick - newest.serverTick.value())
            + static_cast<long double>(mCursorFraction) / NanosecondsPerSecond;
        const auto position = newest.transform.position();
        const auto velocity = newest.linearVelocity;
        const double ticks = static_cast<double>(std::max<long double>(0, ahead));
        const std::uint64_t aheadNumerator
            = (mCursorTick - newest.serverTick.value()) * NanosecondsPerSecond + mCursorFraction;
        return ResolvedPose{ poseFrom(newest,
                                 static_cast<double>(position.x()) + static_cast<double>(velocity.x()) * ticks,
                                 static_cast<double>(position.y()) + static_cast<double>(velocity.y()) * ticks,
                                 static_cast<double>(position.z()) + static_cast<double>(velocity.z()) * ticks),
            aheadNumerator / ServerTicksPerSecond };
    }

    RemoteMotionPose RemoteMotionBuffer::applyCorrection(RemoteMotionPose pose, MonotonicInstant now) noexcept
    {
        if (!mCorrectionEnds)
            return pose;
        if (now >= *mCorrectionEnds)
        {
            mCorrection = {};
            mCorrectionEnds.reset();
            return pose;
        }
        const double remaining = std::clamp(static_cast<double>(mCorrectionEnds->nanoseconds() - now.nanoseconds())
                / static_cast<double>(RemoteCorrectionBlendNanoseconds),
            0.0, 1.0);
        pose.x += mCorrection[0] * remaining;
        pose.y += mCorrection[1] * remaining;
        pose.z += mCorrection[2] * remaining;
        return pose;
    }

    bool RemoteMotionBuffer::observe(const SpatialEntitySnapshot& sample, MonotonicInstant receivedAt) noexcept
    {
        return observe({ sample.serverTick(), sample.entityId(), sample.entityRevision(), sample.authorityEpoch(),
            sample.transform(), sample.linearVelocity(), sample.locomotionMode() }, receivedAt);
    }

    bool RemoteMotionBuffer::observe(const ActorSpatialSnapshot& sample, MonotonicInstant receivedAt) noexcept
    {
        return observe({ sample.serverTick(), sample.entityId(), sample.entityRevision(), sample.authorityEpoch(),
            sample.transform(), sample.linearVelocity(), LocomotionMode::Walk }, receivedAt);
    }

    bool RemoteMotionBuffer::observe(const NativeActorMotion& sample, CellId cell, MonotonicInstant receivedAt) noexcept
    {
        const auto tick = ServerTick::fromValue(sample.tick);
        const auto revision = EntityRevision::fromValue(sample.tick);
        const auto entity = EntityId::fromValue(sample.placement);
        if (!tick || !revision || !entity || !std::isfinite(sample.yaw)) return false;
        for (size_t i=0; i<3; ++i)
            if (!std::isfinite(sample.position[i]) || std::abs(sample.position[i])>1e7f
                || !std::isfinite(sample.velocity[i]) || std::abs(sample.velocity[i])>4096) return false;
        const auto yaw = networkTurnFromOpenMW(sample.yaw);
        return observe({*tick, *entity, *revision, AuthorityEpoch::initial(),
            Transform(cell, Position3(std::llround(double(sample.position[0])*1024),
                std::llround(double(sample.position[1])*1024), std::llround(double(sample.position[2])*1024)),
                Orientation3(Turn32::fromValue(0),Turn32::fromValue(0),yaw)),
            LinearVelocity3(std::llround(double(sample.velocity[0])*1024/30),
                std::llround(double(sample.velocity[1])*1024/30), std::llround(double(sample.velocity[2])*1024/30)),
            LocomotionMode::Walk}, receivedAt);
    }

    bool RemoteMotionBuffer::observe(RemoteMotionSample sample, MonotonicInstant receivedAt) noexcept
    {
        if (mSampleCount == 0)
        {
            resetTo(sample, receivedAt, false);
            return true;
        }

        const auto& newest = mSamples[mSampleCount - 1]->snapshot;
        if (sample.entityId != newest.entityId)
            return false;
        if (sample.entityRevision < newest.entityRevision)
            return false;
        if (sample.entityRevision == newest.entityRevision)
        {
            if (sample != newest)
                return false;
            mLastSnapshot = receivedAt;
            return true;
        }
        if ((sample.transform.cell() != newest.transform.cell()
                && !sameExteriorWorldspace(sample.transform.cell(), newest.transform.cell()))
            || sample.authorityEpoch != newest.authorityEpoch
            || sample.serverTick < newest.serverTick)
        {
            resetTo(sample, receivedAt);
            return true;
        }

        advanceCursor(receivedAt);
        const auto oldResolved = resolve();
        const auto oldPose = oldResolved
            ? std::optional<RemoteMotionPose>(applyCorrection(oldResolved->pose, receivedAt))
            : std::nullopt;

        adaptPlaybackDelay(sample, receivedAt);
        if (sample.serverTick == newest.serverTick)
            mSamples[mSampleCount - 1].emplace(Sample{ sample, receivedAt });
        else if (mSampleCount < MaximumRemoteMotionSamples)
            mSamples[mSampleCount++].emplace(Sample{ sample, receivedAt });
        else
        {
            for (std::size_t index = 1; index < MaximumRemoteMotionSamples; ++index)
                mSamples[index - 1] = std::move(mSamples[index]);
            mSamples[MaximumRemoteMotionSamples - 1].emplace(Sample{ sample, receivedAt });
        }
        mLastSnapshot = receivedAt;

        const std::uint64_t oldestTick = mSamples[0]->snapshot.serverTick.value();
        const std::uint64_t newestTick = mSamples[mSampleCount - 1]->snapshot.serverTick.value();
        if (!mStarted && newestTick - oldestTick >= mPlaybackDelayTicks)
        {
            mStarted = true;
            mCursorTick = newestTick - mPlaybackDelayTicks;
            if (mCursorTick < oldestTick)
                mCursorTick = oldestTick;
            mCursorFraction = 0;
            mLastAdvance = receivedAt;
        }
        else if (mStarted && mCursorTick < oldestTick)
        {
            mCursorTick = oldestTick;
            mCursorFraction = 0;
        }

        const auto newResolved = resolve();
        if (oldResolved && oldPose && newResolved)
        {
            const double x = newResolved->pose.x - oldResolved->pose.x;
            const double y = newResolved->pose.y - oldResolved->pose.y;
            const double z = newResolved->pose.z - oldResolved->pose.z;
            const double rawDistance = std::hypot(x, y, z);
            const std::uint64_t distance = roundedDistance(rawDistance);
            if (distance != 0)
            {
                record(RemoteMotionMetricKey::CorrectionDistanceQuanta, distance);
                if (!std::isfinite(rawDistance) || rawDistance > RemoteHardSnapDistanceQuanta)
                {
                    mCorrection = {};
                    mCorrectionEnds.reset();
                    record(RemoteMotionMetricKey::HardSnaps, 1);
                }
                else
                {
                    mCorrection = { oldPose->x - newResolved->pose.x, oldPose->y - newResolved->pose.y,
                        oldPose->z - newResolved->pose.z };
                    mCorrectionEnds = MonotonicInstant::fromNanoseconds(
                        saturatingAdd(receivedAt.nanoseconds(), RemoteCorrectionBlendNanoseconds));
                }
            }
        }
        record(RemoteMotionMetricKey::BufferDepth, mSampleCount);
        return true;
    }

    std::optional<RemoteMotionPose> RemoteMotionBuffer::advance(MonotonicInstant now, std::optional<double> presentationTick) noexcept
    {
        advanceCursor(now);
        if (presentationTick && mSampleCount && std::isfinite(*presentationTick))
        {
            const double cursor = std::clamp(*presentationTick, double(mSamples[0]->snapshot.serverTick.value()),
                double(mSamples[mSampleCount - 1]->snapshot.serverTick.value()));
            mCursorTick = uint64_t(cursor);
            mCursorFraction = uint64_t((cursor - double(mCursorTick)) * NanosecondsPerSecond);
            mStarted = true;
        }
        const auto resolved = resolve();
        if (!resolved)
            return std::nullopt;
        const std::uint64_t age
            = mLastSnapshot && now >= *mLastSnapshot ? now.nanoseconds() - mLastSnapshot->nanoseconds() : 0;
        record(RemoteMotionMetricKey::SnapshotAgeNanoseconds, age);
        record(RemoteMotionMetricKey::BufferDepth, mSampleCount);
        if (resolved->extrapolationNanoseconds != 0)
            record(RemoteMotionMetricKey::ExtrapolationNanoseconds, resolved->extrapolationNanoseconds);
        return applyCorrection(resolved->pose, now);
    }

    void RemoteMotionBuffer::clear() noexcept
    {
        for (auto& value : mSamples)
            value.reset();
        mSampleCount = 0;
        mStarted = false;
        mCursorTick = 0;
        mCursorFraction = 0;
        mPlaybackDelayTicks = RemotePlaybackDelayFloorTicks;
        mStableArrivalSamples = 0;
        mDelayDebtNanoseconds = 0;
        mLastAdvance.reset();
        mLastSnapshot.reset();
        mCorrection = {};
        mCorrectionEnds.reset();
        record(RemoteMotionMetricKey::BufferDepth, 0);
    }
}
