#ifndef TES3MP_SERVER_WORLD_CONTENT_HPP
#define TES3MP_SERVER_WORLD_CONTENT_HPP

#include <tes3mp/content_identity.hpp>
#include <tes3mp/world_state.hpp>

#include <optional>

namespace TES3MP::ServerApp
{
    struct WorldContent
    {
        std::optional<WeatherCatalog> weather;
        RandomStateV1 weatherRandomState;
        CanonicalWorldState world;
    };

    WorldContent nativeWorldContent(const ContentManifest& manifest);
}

#endif
