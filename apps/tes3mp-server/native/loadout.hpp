#ifndef TES3MP_NATIVE_LOADOUT_H
#define TES3MP_NATIVE_LOADOUT_H

#include "diagnostic.hpp"
#include "cell_selection.hpp"
#include "actor_spawns.hpp"
#include <components/misc/rng.hpp>

#include <filesystem>
#include <iosfwd>
#include <optional>
#include <string>
#include <vector>

#include <apps/openmw/mwworld/esmstore.hpp>
#include <components/esm3/readerscache.hpp>
#include <components/esm3/cellref.hpp>
#include <components/toutf8/toutf8.hpp>

namespace TES3MP::Native
{
    struct LoadoutOptions
    {
        std::vector<std::filesystem::path> mConfigPaths;
        std::vector<std::filesystem::path> mDataPaths;
        std::vector<std::string> mContent;
        std::vector<std::string> mArchives;
        std::string mEncoding;
        std::map<std::string, std::string> mFallbacks;
        bool mSample = false;
        std::string mInventoryItem;
        std::string mEnchantment;
        std::string mEquipment;
        std::string mEquipmentContainer;
        std::vector<std::string> mEquipmentActors;
        std::filesystem::path mEquipmentSaveDirectory;
        std::string mContainerCell;
    };

    LoadoutOptions readLoadoutOptions(int argc, const char* const argv[]);

    // Owns actual engine records and the readers needed for deferred cell data.
    // This is an offline TES3 content probe, not a gameplay or network catalog.
    class Loadout
    {
    public:
        explicit Loadout(LoadoutOptions options);
        const MWWorld::ESMStore& store() const { return mStore; }
        // Retained engine services for the app-owned multiplayer runtime.
        MWWorld::ESMStore& store() { return mStore; }
        ESM::ReadersCache& readers() { return mReaders; }
        const LoadoutOptions& options() const { return mOptions; }
        const ToUTF8::StatelessUtf8Encoder& encoder() const { return mEncoder.getStatelessEncoder(); }
        std::string contentFingerprint() const;
        struct PlacedInventory
        {
            ESM::CellRef mRef;
            uint64_t mIdentity;
            std::string mPlugin;
            bool mEmptyBase, mScripted;
            bool mLeveled = false;
        };
        // One interior/exterior cell's winning engine references, including moved refs.
        // No gameplay or base-inventory execution occurs during discovery.
        std::vector<PlacedInventory> placedContainers(ESM::RefId cell);
        std::vector<PlacedInventory> placedContainers(std::string_view cell)
        { return placedContainers(interiorCell(cell)); }
        std::vector<PlacedInventory> placedActivators(ESM::RefId cell);
        PlacedInventory resolveContainer(ESM::RefId cell, std::string_view plugin, uint32_t index);
        PlacedInventory resolveContainer(std::string_view cell, std::string_view plugin, uint32_t index)
        { return resolveContainer(interiorCell(cell), plugin, index); }
        std::vector<PlacedInventory> resolveContainers(ESM::RefId cell, size_t limit);
        std::vector<PlacedInventory> resolveContainers(std::string_view cell, size_t limit)
        { return resolveContainers(interiorCell(cell), limit); }
        // Actor discovery never initializes custom data, AI, scripts or loot.
        // NPC and creature placements use the same stable reference namespace.
        std::vector<PlacedInventory> placedActors(ESM::RefId cell);
        void validateDisableEncounter(ESM::RefId cell, uint64_t source);
        std::vector<PlacedInventory> placedActors(std::string_view cell)
        { return placedActors(interiorCell(cell)); }
        std::vector<PlacedInventory> resolveActors(ESM::RefId cell, size_t limit);
        std::vector<PlacedInventory> resolveActors(ESM::RefId cell, size_t limit, int level,
            Misc::Rng::Generator& rng, std::vector<ActorSpawnSelection>& selections,
            const std::vector<ActorSpawnSelection>* restored = nullptr);
        std::vector<PlacedInventory> resolveActors(std::string_view cell, size_t limit)
        { return resolveActors(interiorCell(cell), limit); }
        std::vector<PlacedInventory> placedItems(ESM::RefId cell, size_t limit, bool skipUnsupported = false);
        std::vector<PlacedInventory> placedItems(std::string_view cell, size_t limit, bool skipUnsupported = false)
        { return placedItems(interiorCell(cell), limit, skipUnsupported); }
        struct PlacedDoor
        {
            ESM::CellRef mRef;
            uint64_t mIdentity;
            std::string mPlugin;
            ESM::RefId mDestination;
        };
        // Select one winning ordinary door; unrelated teleport/scripted doors
        // are not silently brought into the supported domain.
        PlacedDoor resolveDoor(ESM::RefId cell, std::string_view plugin, uint32_t index);
        PlacedDoor resolveDoor(std::string_view cell, std::string_view plugin, uint32_t index)
        { return resolveDoor(interiorCell(cell), plugin, index); }
        // Winning, unscripted, unlocked, untrapped teleport placements whose
        // destination resolves to the other bound OpenMW cell.
        std::vector<PlacedDoor> teleportDoors(ESM::RefId cell, ESM::RefId destination, bool allowAdmittedLua = false);
        // An empty destination filter discovers all usable outgoing doors.
        std::vector<PlacedDoor> teleportDoors(ESM::RefId cell, std::span<const ESM::RefId> destinations, bool allowAdmittedLua = false);
        std::vector<ESM::RefId> playerAreas(ESM::RefId start, unsigned exteriorRadius, size_t limit,
            bool interventionDestinations = false, bool allowAdmittedLua = false);
        ESM::Position playerSpawn(ESM::RefId start, std::span<const ESM::RefId> cells,
            std::optional<ESM::Position> explicitPosition = {}, bool allowAdmittedLua = false);
        std::vector<PlacedDoor> ordinaryDoors(ESM::RefId cell, size_t limit, bool allowAdmittedLua = false);
        std::vector<PlacedDoor> teleportDoors(std::string_view cell, std::string_view destination)
        { return teleportDoors(interiorCell(cell), interiorCell(destination)); }
        void writeContainers(std::ostream& output, std::string_view cell);
        void enumerate(std::ostream& output) const;
        DiagnosticSample sample(const DiagnosticLimits& limits = {}) const;
        // Prepare completely before touching output. Stream/device write failure
        // itself cannot be rolled back; this is not a durable publication API.
        void writeSample(std::ostream& output, const DiagnosticLimits& limits = {}) const;
        // Disposable base ContainerStore operation, including script local initialization.
        // Does not initialize a live player InventoryStore or execute scripts.
        void writeInventoryProbe(std::ostream& output, std::string_view itemId);
        // Bounded, staged cost/charge diagnostics using the retained engine store.
        void writeEnchantmentProbe(std::ostream& output, std::string_view enchantmentId) const;
        // Durable equipment command, fresh owner recovery and continuation.
        // Retains bounded per-actor saves in a new private directory.
        void writeEquipmentProbe(std::ostream& output);

    private:
        LoadoutOptions mOptions;
        ToUTF8::Utf8Encoder mEncoder;
        ESM::ReadersCache mReaders;
        MWWorld::ESMStore mStore;
        std::vector<int> mVersions;
        std::vector<std::filesystem::path> mFiles;
        mutable std::string mContentFingerprint;
    };

    // No record report is written until loading and engine normalization finish.
    void probe(int argc, const char* const argv[], std::ostream& output);
}

#endif
