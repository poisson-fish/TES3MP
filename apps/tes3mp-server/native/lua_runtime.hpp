#ifndef TES3MP_NATIVE_LUA_RUNTIME_HPP
#define TES3MP_NATIVE_LUA_RUNTIME_HPP

#include <apps/openmw/mwworld/esmstore.hpp>
#include <components/esm/refid.hpp>
#include <components/esm3/cellref.hpp>
#include <components/files/collections.hpp>
#include <components/toutf8/toutf8.hpp>
#include <tes3mp/server_authentication.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace TES3MP::Native
{
    struct LuaBoundObject
    {
        uint64_t placement = 0;
        ESM::RefNum refNum{};
        ESM::RefId record;
        uint32_t recordType = 0; // ESM::REC_NPC_ or ESM::REC_CONT
    };

    // Server-authoritative, capability-gated MWLua runtime wired into the live
    // host transaction loop. Only server-safe packages (openmw.async on the
    // deterministic server clock, openmw.world.mwscript under ExecutionContext,
    // and ExecutionContext-validated openmw.storage) are exposed. Client-only
    // UI/PLAYER/MENU/LOAD scripts are never executed on the server.
    // Every tick stages a candidate snapshot and rolls live Lua state back until
    // durability commits; rejected ticks or Lua errors leave live state untouched.
    class NativeLuaRuntime
    {
    public:
        static constexpr size_t MaximumScripts = 32;
        static constexpr size_t MaximumScriptBytes = 256 * 1024;
        static constexpr size_t MaximumLocalObjects = 64;
        static constexpr size_t MaximumImageBytes = 4 * 1024 * 1024;
        static constexpr uint64_t ImageMagic = 0x313041554c335354ull; // "TS3LUA01"

        struct SnapshotData;
        struct Prepared
        {
            bool committed = false;
            bool executed = false;
            uint64_t tick = 0;
            std::vector<char> image;
            std::string diagnostic;
            std::shared_ptr<SnapshotData> snapshot;
        };

        // Returns nullptr when no server-side Lua scripts exist in the loadout.
        // Throws std::invalid_argument if server-flagged scripts are missing,
        // oversized, fail compilation/auto-start, or exceed admission bounds.
        static std::shared_ptr<NativeLuaRuntime> admit(
            const MWWorld::ESMStore& store,
            const Files::PathContainer& dataPaths,
            const std::vector<std::string>& archives,
            const ToUTF8::StatelessUtf8Encoder& encoder,
            std::string_view contentFingerprint,
            uint64_t campaignId,
            std::span<const LuaBoundObject> boundObjects,
            CredentialCrypto& crypto);

        ~NativeLuaRuntime();

        const CredentialDigest& identity() const noexcept;
        size_t admittedScriptCount() const noexcept;
        size_t localObjectCount() const noexcept;
        uint64_t committedTick() const noexcept;

        std::vector<char> initial() const;
        std::vector<char> encodeCurrent() const;
        void restore(std::span<const char> bytes);

        // Stage one deterministic server tick against committed state. Live Lua
        // state is always rolled back before returning; call install(prepared)
        // only after durability confirms CanonicalDurabilityResult::Committed.
        Prepared prepareTick(std::span<const char> beforeImage, uint64_t tick,
            double deltaSeconds, double gameTimeSeconds,
            std::span<const uint64_t> activeCharacters,
            const MWWorld::ESMStore& content);

        void install(Prepared& prepared);

        // Read-only inspection for diagnostics/verification (never mutates state).
        std::optional<std::string> inspectGlobalStorageSection(std::string_view section, std::string_view key) const;
        std::optional<std::string> inspectLocalScriptField(uint64_t placement, std::string_view key) const;

    private:
        struct Impl;
        std::unique_ptr<Impl> mImpl;
        explicit NativeLuaRuntime(std::unique_ptr<Impl> impl);
    };
}

#endif
