#ifndef OPENMW_MWMECHANICS_WANDERPOLICY_H
#define OPENMW_MWMECHANICS_WANDERPOLICY_H

#include <algorithm>
#include <span>
#include <optional>
#include <vector>
#include <osg/Matrixf>
#include <components/detournavigator/navigatorutils.hpp>
#include <components/misc/rng.hpp>
#include <components/misc/coordinateconverter.hpp>
#include <components/misc/pathgridutils.hpp>
#include <components/misc/convert.hpp>
#include "pathgrid.hpp"

namespace MWMechanics
{
    namespace Detail
    {
        // Detour's synchronous random callback has no user-data argument. Keep
        // the borrowed generator local to this thread/call, including nesting.
        inline thread_local Misc::Rng::Generator* wanderRandom = nullptr;
        struct WanderRandomScope
        {
            Misc::Rng::Generator* previous;
            explicit WanderRandomScope(Misc::Rng::Generator& random) : previous(wanderRandom) { wanderRandom = &random; }
            ~WanderRandomScope() { wanderRandom = previous; }
        };
    }
    inline std::vector<osg::Vec3f> wanderAllowedPositions(const ESM::Pathgrid& grid,
        const PathgridGraph& graph, const Misc::CoordinateConverter& converter,
        const osg::Vec3f& origin, int distance)
    {
        std::vector<osg::Vec3f> result;
        if (distance <= 0 || grid.mPoints.size() < 2) return result;
        const auto local = converter.toLocalVec3(origin);
        const auto closest = Misc::getClosestPoint(grid, local);
        size_t single = 0;
        for (size_t i = 0; i < grid.mPoints.size(); ++i)
            if ((local - Misc::Convert::makeOsgVec3f(grid.mPoints[i])).length2() <= float(distance) * distance
                && graph.isPointConnected(closest, i))
            {
                result.push_back(Misc::Convert::makeOsgVec3f(converter.toWorldPoint(grid.mPoints[i])));
                single = i;
            }
        if (result.size() == 1)
        {
            result.push_back(origin);
            for (const auto& edge : grid.mEdges) if (edge.mV0 == single)
            {
                const auto start = Misc::Convert::makeOsgVec3f(converter.toWorldPoint(grid.mPoints[edge.mV0]));
                auto delta = Misc::Convert::makeOsgVec3f(converter.toWorldPoint(grid.mPoints[edge.mV1])) - start;
                const auto length = static_cast<unsigned>(delta.length());
                delta.normalize();
                result.push_back(start + delta * static_cast<float>(std::min<unsigned>(std::max(distance / 2, 128), length)));
            }
        }
        return result;
    }

    inline float remainingWanderDuration(float remaining, float duration, float timeScale)
    { return remaining - duration * timeScale / 3600.f; }

    inline bool tryManualWander(bool flying, Misc::Rng::Generator& random)
    { return Misc::Rng::rollDice(100, random) >= (flying ? 92 : 96); }

    // The stock wander choices, independent of World, actors and animation.
    // Both the ordinary package and the authoritative detached scheduler use
    // these functions; the caller owns collision, clocks, RNG and presentation.
    inline unsigned short randomWanderIdle(std::span<const unsigned char> idle,
        float chance, Misc::Rng::Generator& random)
    {
        if (Misc::Rng::rollClosedProbability(random) > chance) return 0;
        unsigned short result = 0;
        float maximum = 0;
        for (size_t i = 0; i < idle.size(); ++i)
        {
            const float roll = Misc::Rng::rollClosedProbability(random) * 100.f;
            if (roll <= idle[i] && roll > maximum)
            { result = static_cast<unsigned short>(2 + i); maximum = roll; }
        }
        return result;
    }

    inline osg::Vec3f randomWanderPoint(const osg::Vec3f& origin, float radius,
        Misc::Rng::Generator& random)
    {
        const float angle = Misc::Rng::rollClosedProbability(random) * 2.f * osg::PIf;
        osg::Matrixf rotation;
        rotation.makeRotate(angle, osg::Vec3f(0, 0, 1));
        return origin + osg::Vec3f(radius, 0, 0) * rotation;
    }

    inline std::optional<osg::Vec3f> randomWanderDestination(
        const DetourNavigator::Navigator& navigator, const DetourNavigator::AgentBounds& bounds,
        DetourNavigator::Flags flags, const osg::Vec3f& origin, const osg::Vec3f& current,
        int distance, bool freeMovement, Misc::Rng::Generator& random)
    {
        const float radius = (0.2f + Misc::Rng::rollClosedProbability(random) * 0.8f) * distance;
        if (freeMovement) return randomWanderPoint(origin, radius, random);
        Detail::WanderRandomScope scope(random);
        auto destination = DetourNavigator::findRandomPointAroundCircle(navigator, bounds, origin, radius,
            flags, [] { return Misc::Rng::rollProbability(*Detail::wanderRandom); });
        if (destination)
        {
            osg::Vec3f direction = *destination - origin;
            if (direction.length() > distance)
            {
                direction.normalize();
                destination = DetourNavigator::raycast(navigator, bounds, current, origin + direction * radius, flags);
                if (destination && (*destination - origin).length() > distance) return {};
            }
        }
        return destination ? destination : std::optional(randomWanderPoint(origin, radius, random));
    }
}
#endif
