#include "world_content.hpp"

namespace TES3MP::ServerApp
{
    WorldContent nativeWorldContent(const ContentManifest& /*manifest*/)
    {
        const auto random
            = Xoshiro256StarStar::fromWorldSeed(0, RandomStreamKey::fromValues(0x5745415448455231ULL, 0).value())
                  .snapshot();
        // The native Environment replaces time/weather from OpenMW before a
        // campaign can publish or persist.
        auto world = CanonicalWorldState::create({}).value();
        return { std::nullopt, random, std::move(world) };
    }
}
