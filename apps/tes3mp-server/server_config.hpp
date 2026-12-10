#ifndef TES3MP_SERVER_CONFIG_HPP
#define TES3MP_SERVER_CONFIG_HPP

#include <tes3mp/authentication.hpp>
#include <tes3mp/content_identity.hpp>
#include <tes3mp/transport.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace TES3MP::ServerApp
{
    inline constexpr std::size_t MaximumConfigBytes = 256 * 1024;
    inline constexpr std::size_t MaximumConfigLineBytes = 240 * 1024;
    inline constexpr std::size_t MaximumPasswordPathBytes = 1024;
    inline constexpr std::size_t MaximumIdentityPathBytes = 1024;
    inline constexpr std::size_t MaximumCollisionContentPathBytes = 1024;
    inline constexpr std::size_t MaximumActorContentPathBytes = 1024;
    inline constexpr std::size_t MaximumInteractiveObjectContentPathBytes = 1024;
    inline constexpr std::size_t MaximumInventoryContentPathBytes = 1024;
    inline constexpr std::size_t MaximumCombatContentPathBytes = 1024;
    inline constexpr std::size_t MaximumCharacterContentPathBytes = 1024;
    inline constexpr std::size_t MaximumWorldContentPathBytes = 1024;
    inline constexpr std::size_t MaximumScriptPackageContentPathBytes = 1024;

    enum class ConfigErrorCode : std::uint8_t
    {
        Empty,
        TooLarge,
        InvalidUtf8,
        LineTooLong,
        MalformedAssignment,
        UnknownKey,
        DuplicateKey,
        MissingKey,
        InvalidValue,
        PasswordFileUnavailable,
        PasswordFileTooLarge,
        InvalidPassword,
    };

    struct ConfigError
    {
        ConfigErrorCode code = ConfigErrorCode::Empty;
        std::size_t line = 0;
        std::string key;
    };

    struct ServerConfig
    {
        ListenerEndpoint endpoint;
        std::uint64_t tickIntervalMilliseconds = 0;
        std::uint64_t disconnectGraceMilliseconds = 0;
        std::filesystem::path joinPasswordFile;
        ContentManifest contentManifest;
        CellId spawnCell;
        std::vector<Position3> spawnPositions;
        std::filesystem::path collisionContentFile;
        std::filesystem::path actorContentFile;
        std::filesystem::path interactiveObjectContentFile;
        std::filesystem::path inventoryContentFile;
        std::filesystem::path combatContentFile;
        std::filesystem::path playerIdentityFile;
        std::filesystem::path characterContentFile;
        std::filesystem::path worldContentFile;
        std::filesystem::path scriptPackageContentFile;
        std::int16_t combatDifficulty = 0;
        std::filesystem::path nativeInventoryFile;
        std::uint64_t saveIntervalMilliseconds = 600'000;
        std::size_t maxConnections = 64;
    };

    using ConfigParseResult = std::variant<ServerConfig, ConfigError>;
    using PasswordLoadResult = std::variant<AuthenticationMaterial, ConfigError>;

    ConfigParseResult parseServerConfig(std::string_view text);
    PasswordLoadResult loadJoinPassword(const std::filesystem::path& path);
    std::string describeConfigError(const ConfigError& error);
}

#endif
