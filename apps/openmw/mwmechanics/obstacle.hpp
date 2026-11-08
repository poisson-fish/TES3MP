#ifndef OPENMW_MECHANICS_OBSTACLE_H
#define OPENMW_MECHANICS_OBSTACLE_H

#include "apps/openmw/mwworld/movementdirection.hpp"

#include <osg/Vec3f>
#include "movement.hpp"
#include <cmath>
#include <iterator>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace MWWorld
{
    class Ptr;
    class ConstPtr;
}

namespace MWMechanics
{
    struct Movement;

    /// tests actor's proximity to a closed door by default
    bool proximityToDoor(const MWWorld::Ptr& actor, float minDist);

    /// Returns door pointer within range. No guarantee is given as to which one
    /** \return Pointer to the door, or empty pointer if none exists **/
    const MWWorld::Ptr getNearbyDoor(const MWWorld::Ptr& actor, float minDist);

    class ObstacleCheck
    {
    public:
        ObstacleCheck() = default;

        // Clear the timers and set the state machine to default
        void clear() { mWalkState = WalkState::Initial; }

        bool isEvading() const { return mWalkState == WalkState::Evade; }

        // Updates internal state, call each frame for moving actor
        void update(const MWWorld::Ptr& actor, const osg::Vec3f& destination, float duration,
            MWWorld::MovementDirectionFlags supportedMovementDirection);

        // change direction to try to fix "stuck" actor
        void takeEvasiveAction(Movement& actorMovement) const
        {
            actorMovement.mPosition[0] = evadeDirections[mEvadeDirectionIndex].mMovementX;
            actorMovement.mPosition[1] = evadeDirections[mEvadeDirectionIndex].mMovementY;
        }

        struct State
        {
            uint8_t walk = 0;
            float duration = 0, initialDistance = 0;
            uint64_t direction = 6;
            osg::Vec3f previous{}, destination{};
        };
        State state() const
        { return {uint8_t(mWalkState), mStateDuration, mInitialDistance, mEvadeDirectionIndex, mPrev, mDestination}; }
        void restore(const State& state)
        {
            if (state.walk > 3 || state.direction >= 7 || !std::isfinite(state.duration)
                || state.duration < 0 || state.duration > 2 || !std::isfinite(state.initialDistance)
                || state.initialDistance < 0 || state.initialDistance > 1e7f)
                throw std::invalid_argument("Obstacle state outside bounds");
            for (const auto& v : {state.previous, state.destination}) for (size_t i = 0; i < 3; ++i)
                if (!std::isfinite(v[i]) || std::abs(v[i]) > 1e7f)
                    throw std::invalid_argument("Obstacle position outside bounds");
            mWalkState = WalkState(state.walk); mStateDuration = state.duration; mInitialDistance = state.initialDistance;
            mEvadeDirectionIndex = size_t(state.direction); mPrev = state.previous; mDestination = state.destination;
        }

        // Same state machine for detached authoritative frames; no World,
        // actor, animation, physics mutation or singleton lookup is needed.
        void update(const osg::Vec3f& position, const osg::Vec3f& destination, float speed,
            float duration, MWWorld::MovementDirectionFlags supportedMovementDirection)
        {

            if (mWalkState == WalkState::Initial)
            {
                mWalkState = WalkState::Norm;
                mStateDuration = 0;
                mPrev = position;
                mInitialDistance = (destination - position).length();
                mDestination = destination;
                return;
            }

            if (mWalkState != WalkState::Evade)
            {
                if (mDestination != destination)
                {
                    mInitialDistance = (destination - mPrev).length();
                    mDestination = destination;
                }

                const float distSameSpot = distanceSameSpot * speed * duration;
                const float prevDistance = (destination - mPrev).length();
                const float currentDistance = (destination - position).length();
                const float movedDistance = prevDistance - currentDistance;
                const float movedFromInitialDistance = mInitialDistance - currentDistance;

                mPrev = position;

                if (movedDistance >= distSameSpot && movedFromInitialDistance >= distSameSpot)
                {
                    mWalkState = WalkState::Norm;
                    mStateDuration = 0;
                    return;
                }

                if (mWalkState == WalkState::Norm)
                {
                    mWalkState = WalkState::CheckStuck;
                    mStateDuration = duration;
                    mInitialDistance = (destination - position).length();
                    return;
                }

                mStateDuration += duration;
                if (mStateDuration < durationSameSpot)
                {
                    return;
                }

                mWalkState = WalkState::Evade;
                mStateDuration = 0;
                std::size_t newEvadeDirectionIndex = mEvadeDirectionIndex;
                do
                {
                    ++newEvadeDirectionIndex;
                    if (newEvadeDirectionIndex == std::size(evadeDirections))
                        newEvadeDirectionIndex = 0;
                    if ((evadeDirections[newEvadeDirectionIndex].mRequiredAnimation & supportedMovementDirection) != 0)
                        break;
                } while (mEvadeDirectionIndex != newEvadeDirectionIndex);
                mEvadeDirectionIndex = newEvadeDirectionIndex;
                return;
            }

            mStateDuration += duration;
            if (mStateDuration >= durationToEvade)
            {
                // tried to evade, assume all is ok and start again
                mWalkState = WalkState::Norm;
                mStateDuration = 0;
                mPrev = position;
            }
        }

    private:
        static constexpr float distanceSameSpot = .5f, durationSameSpot = 1.5f, durationToEvade = 1.f;
        struct EvadeDirection
        {
            float mMovementX, mMovementY;
            MWWorld::MovementDirectionFlag mRequiredAnimation;
        };
        static constexpr EvadeDirection evadeDirections[] = {
            {1, 1, MWWorld::MovementDirectionFlag_Forward}, {1, 0, MWWorld::MovementDirectionFlag_Right},
            {1, -1, MWWorld::MovementDirectionFlag_Back}, {0, -1, MWWorld::MovementDirectionFlag_Back},
            {-1, -1, MWWorld::MovementDirectionFlag_Back}, {-1, 0, MWWorld::MovementDirectionFlag_Left},
            {-1, 1, MWWorld::MovementDirectionFlag_Forward}};
        enum class WalkState
        {
            Initial,
            Norm,
            CheckStuck,
            Evade,
        };

        WalkState mWalkState = WalkState::Initial;
        float mStateDuration = 0;
        float mInitialDistance = 0;
        std::size_t mEvadeDirectionIndex = 6;
        osg::Vec3f mPrev;
        osg::Vec3f mDestination;
    };
}

#endif
