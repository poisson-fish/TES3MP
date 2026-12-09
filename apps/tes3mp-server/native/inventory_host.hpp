#ifndef TES3MP_NATIVE_INVENTORY_HOST_HPP
#define TES3MP_NATIVE_INVENTORY_HOST_HPP
#include <tes3mp/character_profile.hpp>
#include "../native_inventory_service.hpp"
#include "../native_environment_service.hpp"
#include <tes3mp/player_identity.hpp>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>

namespace TES3MP::Native
{
    class NativeLuaRuntime;
    // Owns loaded OpenMW content, placement/collision scenes, environment and the
    // canonical native-runtime-1 inventory/simulation service.
    //
    // Trusted startup descriptor (`native-runtime-1`):
    //   native-runtime-1
    //   manifest HEX
    //   config "OPENMW_CONFIG_DIR"
    //   players auto | players COUNT ID_1 ... ID_N
    //   actors "NPC_BASE" | actors COUNT "NPC_BASE_1" ... "NPC_BASE_N"
    //   loot LEVEL SEED
    //   interior "CELL_NAME" | exterior X Y
    //   doors auto
    //   cell interior:SPACE | exterior:SPACE:X:Y
    //   areas COUNT
    //   [COUNT-1 pairs of (interior|exterior, cell ...)]
    //   actors auto "NAV_SETTINGS_FILE"
    //   respawn TICKS
    // Optional trailing sections (composable in any order):
    //   levitation 0|1
    //   authored_ai 0|1
    //   stories auto|none
    //   starting_items COUNT ("RECORD" QUANTITY SLOT)...
    //   shared_script "RECORD" globals COUNT ("GLOBAL")...
    //   personal_scripts COUNT (story ID scripts S (script "RECORD" running 0|1)... globals G ("GLOBAL")... dialogues D ("DIALOGUE")...)...
    //   acquisitions COUNT (story ID container PLACEMENT item "RECORD" count N)...
    class InventoryHost
    {
        struct Impl;
        std::unique_ptr<Impl> mImpl;
    public:
        InventoryHost(const std::filesystem::path& descriptor, const ContentManifest& manifest,
            const PlayerIdentityRegistry& players, CredentialCrypto& crypto, std::span<const std::byte> restored);
        ~InventoryHost();
        std::optional<CharacterContentCatalog> characterContent(ContentManifestId manifest,
            Transform creation, Transform completion) const;
        ServerApp::NativeInventoryService& service() noexcept;
        ServerApp::NativeEnvironmentService* environment() noexcept;
        struct LuaRuntimeStatus
        {
            size_t admittedScripts = 0;
            size_t localObjects = 0;
            uint64_t committedTick = 0;
            size_t imageBytes = 0;
        };
        const NativeLuaRuntime* luaRuntime() const noexcept;
        std::optional<LuaRuntimeStatus> luaRuntimeStatus() const noexcept;
    };
}
#endif
