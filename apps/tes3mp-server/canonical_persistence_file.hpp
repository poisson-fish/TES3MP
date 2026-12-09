#ifndef TES3MP_SERVER_CANONICAL_PERSISTENCE_FILE_HPP
#define TES3MP_SERVER_CANONICAL_PERSISTENCE_FILE_HPP

#include <tes3mp/canonical_persistence.hpp>
#include <tes3mp/player_identity.hpp>

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

namespace TES3MP::ServerApp
{
    enum class CanonicalPersistenceFileError : std::uint8_t
    {
        Unavailable,
        TooLarge,
        UnsupportedVersion,
        Truncated,
        Corrupted,
        Malformed,
        IdentityMismatch,
    };

    class CanonicalPersistenceFile final : public CanonicalDurabilityPort
    {
    public:
        ~CanonicalPersistenceFile() override;

        static std::variant<std::unique_ptr<CanonicalPersistenceFile>, CanonicalPersistenceFileError> open(
            std::filesystem::path path, CanonicalPersistenceIdentity identity) noexcept;

        const CanonicalDurablePrefix& prefix() const noexcept { return mPrefix; }
        std::optional<CanonicalServerState> restoredState() const noexcept;
        std::optional<CanonicalStateVersion> restoredStateVersion() const noexcept;
        std::optional<CanonicalRevision> restoredCanonicalRevision() const noexcept;
        std::optional<ServerTick> restoredCheckpointTick() const noexcept;
        const CanonicalDurableInventoryState* restoredInventory() const noexcept;
        const CanonicalDurableCombatState* restoredCombat() const noexcept;
        const CanonicalDurableInteractiveObjectState* restoredObjects() const noexcept;
        const CanonicalDurableActorState* restoredActors() const noexcept;
        const CanonicalWorldState* restoredWorld() const noexcept;
        const CanonicalScriptState* restoredScriptState() const noexcept;
        bool bindPlayerIdentities(const PlayerIdentityRegistry& identities) noexcept;
        void setFlushIntervalMilliseconds(std::uint64_t intervalMs) noexcept;
        bool flush() noexcept;

        CanonicalDurabilityResult commit(const std::shared_ptr<const CanonicalStatePublication>& candidate,
            CanonicalRevision canonicalRevision, std::span<const DurableCommandOrder> commands,
            const CanonicalInventoryWorld* inventory = nullptr, const CanonicalCombatWorld* combat = nullptr,
            const CanonicalInteractiveObjectWorld* objects = nullptr, const CanonicalActorWorld* actors = nullptr,
            const CanonicalWorldState* world = nullptr,
            const CanonicalScriptState* scriptState = nullptr,
            std::span<const std::byte> nativeInventory = {}) noexcept override;

    private:
        struct PendingNativeCommit
        {
            CanonicalStateVersion stateVersion = CanonicalStateVersion::initial();
            CanonicalRevision canonicalRevision = CanonicalRevision::initial();
            ServerTick checkpointTick = ServerTick::initial();
            std::vector<CanonicalPlayerEntityState> durablePlayers;
            std::vector<DurableCommandOrder> commands;
            std::optional<CanonicalCombatWorld> combat;
            std::optional<CanonicalInteractiveObjectWorld> objects;
            std::optional<CanonicalActorWorld> actors;
            std::optional<CanonicalWorldState> world;
            std::optional<CanonicalScriptState> scriptState;
            std::vector<std::byte> nativeInventory;
        };

        CanonicalPersistenceFile(std::filesystem::path path, CanonicalDurablePrefix prefix) noexcept
            : mPath(std::move(path))
            , mPrefix(std::move(prefix))
            , mLastFlushAt(std::chrono::steady_clock::now())
            , mLastEstablishedPlayers(mPrefix.latest() ? mPrefix.latest()->players().size() : 0)
            , mHasFlushedOnce(mPrefix.latest() != nullptr)
        {
        }

        CanonicalDurabilityResult commitToDisk(CanonicalStateVersion stateVersion, CanonicalRevision canonicalRevision,
            ServerTick checkpointTick, std::span<const CanonicalPlayerEntityState> durablePlayers,
            std::span<const DurableCommandOrder> commands, const CanonicalInventoryWorld* inventory,
            const CanonicalCombatWorld* combat, const CanonicalInteractiveObjectWorld* objects,
            const CanonicalActorWorld* actors, const CanonicalWorldState* world,
            const CanonicalScriptState* scriptState, std::span<const std::byte> nativeInventory) noexcept;

        std::filesystem::path mPath;
        CanonicalDurablePrefix mPrefix;
        const PlayerIdentityRegistry* mPlayerIdentities = nullptr;
        std::uint64_t mFlushIntervalMs = 0;
        std::chrono::steady_clock::time_point mLastFlushAt{};
        std::size_t mLastActiveSessions = 0;
        std::size_t mLastEstablishedPlayers = 0;
        bool mHasFlushedOnce = false;
        std::optional<PendingNativeCommit> mPending;
    };
}

#endif
