#ifndef TES3MP_NATIVE_EQUIPMENT_SESSION_H
#define TES3MP_NATIVE_EQUIPMENT_SESSION_H

#include "equipment_codec.hpp"
#include "door_codec.hpp"
#include <map>
#include <vector>

namespace TES3MP::Native
{
    // One atomic file contains all bound player actors and shared containers.
    // All use the existing stock field codec, one counter and registry revision.
    // None of these images is independently durable in a connected session.
    inline constexpr size_t MaxEquipmentActors = 256;
    inline constexpr size_t MaxEquipmentSessionBytes = 3 * MaxEquipmentBytes + 40;
    inline constexpr size_t MaxEquipmentContainers = 8192;
    inline constexpr size_t MaxEquipmentCells = 65536;
    struct EquipmentSessionValues
    {
        std::vector<PlainEquipmentValues> mActors;
        uint64_t mRevision = 0;
        std::vector<PlainEquipmentValues> mContainers;
        // Complete active world membership; absent placed references stay removed.
        // Uses the first actor solely as the field-codec envelope anchor.
        std::optional<PlainEquipmentValues> mWorldItems;
        // Immutable detached stock state; the runtime installs it with the
        // other owners. No independently durable door file or live engine Ptr.
        std::shared_ptr<const ESM::DoorState> mDoor;
        // Multi-cell world item membership keyed by reference identity,
        // never object order or a live CellStore pointer.
        using WorldCells = std::map<ESM::RefNum, uint32_t>;
        std::optional<WorldCells> mWorldCells;
        void swap(EquipmentSessionValues& other) noexcept
        {
            mActors.swap(other.mActors);
            std::swap(mRevision, other.mRevision);
            mContainers.swap(other.mContainers);
            mWorldItems.swap(other.mWorldItems);
            mDoor.swap(other.mDoor);
            mWorldCells.swap(other.mWorldCells);
        }
    };
    void encodeEquipmentSession(const EquipmentSessionValues& values,
        std::span<const EquipmentBindings> bindings, EquipmentBytes& output,
        std::span<const EquipmentBindings> containers = {}, const EquipmentBindings* world = nullptr,
        const DoorBinding* door = nullptr, bool cells = false, size_t cellCount = 2);
    void decodeEquipmentSession(std::span<const char> bytes,
        std::span<const EquipmentBindings> bindings, EquipmentSessionValues& output,
        std::span<const EquipmentBindings> containers = {}, const EquipmentBindings* world = nullptr,
        const DoorBinding* door = nullptr, bool cells = false, size_t cellCount = 2);
}
#endif
