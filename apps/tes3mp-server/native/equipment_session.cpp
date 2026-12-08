#include "equipment_session.hpp"

#include <limits>
#include <bit>
#include <set>
#include <stdexcept>

namespace TES3MP::Native
{
    namespace
    {
        constexpr uint64_t SessionMagic = 0x314E534553335354; // TS3SESN1: canonical N-actor session.
        uint64_t sessionFlags(bool world, bool door, bool cells)
        {
            return (world ? 1ull : 0ull) | (door ? 2ull : 0ull) | (cells ? 4ull : 0ull);
        }
        size_t headerSize(size_t actors, size_t containers, bool world, bool door)
        {
            return 40 + 8 * (actors + containers + (world ? 1u : 0u) + (door ? 1u : 0u));
        }
        void validate(const EquipmentSessionValues& values, std::span<const EquipmentBindings> bindings,
            std::span<const EquipmentBindings> containers, const EquipmentBindings* world, const DoorBinding* door, bool cells, size_t cellCount)
        {
            if (bindings.empty() || bindings.size() > MaxEquipmentActors
                || values.mActors.size() != bindings.size()
                || values.mRevision == 0 || values.mRevision >= std::numeric_limits<size_t>::max()
                || bool(values.mWorldItems) != bool(world)
                || bool(values.mDoor) != bool(door) || (door && !world)
                || bool(values.mWorldCells) != cells || (cells && (!world || !cellCount || cellCount > MaxEquipmentCells))
                || containers.size() > MaxEquipmentContainers || values.mContainers.size() != containers.size())
                throw std::invalid_argument("Equipment session revision, actor or container binding mismatch");
            if (cells)
            {
                if (values.mWorldCells->size() != values.mWorldItems->mObjects.size()
                    || values.mWorldCells->size() > PlainEquipmentValues::MaxWorldItems)
                    throw std::invalid_argument("World cell membership count mismatch");
                for (const auto& object : values.mWorldItems->mObjects)
                {
                    const auto found = values.mWorldCells->find(object.mRef.mRefNum);
                    if (found == values.mWorldCells->end() || found->second >= cellCount)
                        throw std::invalid_argument("World cell membership missing or invalid");
                }
            }
            std::set<ESM::RefNum> identities;
            if (door)
            {
                door->door().validate(*values.mDoor);
                identities.insert(values.mDoor->mRef.mRefNum);
            }
            const size_t players = bindings.size();
            for (size_t i = 0; i < players + containers.size() + (world != nullptr); ++i)
            {
                const bool ground = i == players + containers.size();
                const auto& image = ground ? *values.mWorldItems : i < players ? values.mActors[i] : values.mContainers[i - players];
                const auto& binding = ground ? *world : i < players ? bindings[i] : containers[i - players];
                if (image.mLastGenerated != values.mActors[0].mLastGenerated)
                    throw std::invalid_argument("Equipment session counter mismatch");
                if (binding.mEnvelope.mRuntime != bindings[0].mEnvelope.mRuntime
                    || binding.mEnvelope.mContent != bindings[0].mEnvelope.mContent
                    || &binding.mContent != &bindings[0].mContent)
                    throw std::invalid_argument("Equipment session shared content mismatch");
                if (i >= players && (image.mNpcStats || (!binding.mInventory
                    && (std::any_of(image.mSlots.begin(), image.mSlots.end(), [](auto id) { return id.isSet(); }) || image.mSelected.isSet()))))
                    throw std::invalid_argument("Equipment session container has equipment or stats");
                image.validate(binding.mContent, binding.mEnvelope.mActor, binding.mScriptLocals.get(), binding.mMaximumItems);
                if (!ground && !identities.insert(image.mActor).second)
                    throw std::invalid_argument("Equipment session duplicate owner or item identity");
                for (const auto& object : image.mObjects)
                    if (!identities.insert(object.mRef.mRefNum).second)
                        throw std::invalid_argument("Equipment session duplicate owner or item identity");
            }
        }
        void put(EquipmentBytes& bytes, uint64_t value)
        {
            for (int i = 0; i < 8; ++i) bytes.push_back(static_cast<char>(value >> (8 * i)));
        }
        uint64_t get(std::span<const char> bytes, size_t offset)
        {
            uint64_t value = 0;
            for (int i = 0; i < 8; ++i) value |= uint64_t(static_cast<unsigned char>(bytes[offset + i])) << (8 * i);
            return value;
        }
    }
    void encodeEquipmentSession(const EquipmentSessionValues& values,
        std::span<const EquipmentBindings> bindings, EquipmentBytes& output,
        std::span<const EquipmentBindings> containers, const EquipmentBindings* world, const DoorBinding* door, bool cells, size_t cellCount)
    {
        validate(values, bindings, containers, world, door, cells, cellCount);
        const size_t players = bindings.size();
        std::vector<EquipmentBytes> owners(players + containers.size() + (world != nullptr) + (door != nullptr));
        size_t size = headerSize(players, containers.size(), world != nullptr, door != nullptr)
            + (cells ? 8 + 16 * values.mWorldCells->size() : 0);
        for (size_t i = 0; i < owners.size(); ++i)
        {
            const bool ground = i == players + containers.size();
            if (door && i == owners.size() - 1) encodeDoor(*values.mDoor, *door, owners[i]);
            else encodeEquipment(ground ? *values.mWorldItems : i < players ? values.mActors[i] : values.mContainers[i - players],
                    ground ? *world : i < players ? bindings[i] : containers[i - players], owners[i]);
            if (owners[i].size() > MaxEquipmentSessionBytes - size)
                throw std::invalid_argument("Equipment session image budget exceeded");
            size += owners[i].size();
        }
        EquipmentBytes staged;
        staged.reserve(size);
        put(staged, SessionMagic);
        put(staged, sessionFlags(world != nullptr, door != nullptr, cells));
        put(staged, values.mRevision);
        put(staged, players);
        put(staged, containers.size());
        for (const auto& owner : owners) put(staged, owner.size());
        if (cells)
        {
            put(staged, values.mWorldCells->size());
            for (const auto& [ref, cell] : *values.mWorldCells)
            {
                put(staged, (uint64_t(std::bit_cast<uint32_t>(ref.mContentFile)) << 32) | ref.mIndex);
                put(staged, cell);
            }
        }
        for (const auto& owner : owners) staged.insert(staged.end(), owner.begin(), owner.end());
        output.swap(staged);
    }
    void decodeEquipmentSession(std::span<const char> bytes,
        std::span<const EquipmentBindings> bindings, EquipmentSessionValues& output,
        std::span<const EquipmentBindings> containers, const EquipmentBindings* world, const DoorBinding* door, bool cells, size_t cellCount)
    {
        if (bindings.empty() || bindings.size() > MaxEquipmentActors
            || containers.size() > MaxEquipmentContainers || (door && !world)
            || (cells && (!world || !cellCount || cellCount > MaxEquipmentCells)))
            throw std::invalid_argument("Equipment session actor or container budget exceeded");
        const size_t players = bindings.size();
        auto header = headerSize(players, containers.size(), world != nullptr, door != nullptr);
        if (bytes.size() < header + (cells ? 8 : 0) || bytes.size() > MaxEquipmentSessionBytes
            || get(bytes, 0) != SessionMagic
            || get(bytes, 8) != sessionFlags(world != nullptr, door != nullptr, cells)
            || get(bytes, 24) != players || get(bytes, 32) != containers.size())
            throw std::invalid_argument("Invalid equipment session header, actor or container count");
        const size_t membershipOffset = header;
        const uint64_t membershipCount = cells ? get(bytes, header) : 0;
        if (cells)
        {
            if (membershipCount > PlainEquipmentValues::MaxWorldItems || 8 + membershipCount * 16 > bytes.size() - header)
                throw std::invalid_argument("Invalid world cell membership length");
            header += 8 + membershipCount * 16;
            for (size_t i = 0; i < membershipCount; ++i)
                if (get(bytes, membershipOffset + 16 + i * 16) >= cellCount)
                    throw std::invalid_argument("Invalid world cell index");
        }
        // Preflight every length before decoding or allocating owner images.
        size_t remaining = bytes.size() - header;
        const size_t count = players + containers.size() + (world != nullptr) + (door != nullptr);
        for (size_t i = 0; i < count; ++i)
        {
            const auto size = get(bytes, 40 + 8 * i);
            if (!size || size > (door && i == count - 1 ? MaxDoorBytes : MaxEquipmentBytes) || size > remaining)
                throw std::invalid_argument("Invalid equipment session lengths");
            remaining -= size;
        }
        if (remaining) throw std::invalid_argument("Invalid equipment session trailing bytes");
        // Check the complete door before any owner decode can allocate. Its
        // content-derived names/placement are fixed by trusted startup binding.
        const size_t doorSize = door ? size_t(get(bytes, 40 + 8 * (count - 1))) : 0;
        if (door) door->preflight(bytes.last(doorSize));
        EquipmentSessionValues staged;
        if (cells)
        {
            staged.mWorldCells.emplace();
            for (size_t i = 0; i < membershipCount; ++i)
            {
                const auto ref = get(bytes, membershipOffset + 8 + i * 16);
                if (!staged.mWorldCells->emplace(ESM::RefNum{uint32_t(ref), std::bit_cast<int32_t>(uint32_t(ref >> 32))},
                        uint32_t(get(bytes, membershipOffset + 16 + i * 16))).second)
                    throw std::invalid_argument("Duplicate world cell membership");
            }
        }
        staged.mRevision = get(bytes, 16);
        if (staged.mRevision == 0 || staged.mRevision >= std::numeric_limits<size_t>::max())
            throw std::invalid_argument("Invalid equipment session revision");
        staged.mActors.resize(players);
        staged.mContainers.resize(containers.size());
        if (world) staged.mWorldItems.emplace();
        size_t offset = header;
        for (size_t i = 0; i < players + containers.size() + (world != nullptr); ++i)
        {
            const size_t length = size_t(get(bytes, 40 + 8 * i));
            const bool ground = i == players + containers.size();
            decodeEquipment(bytes.subspan(offset, length), ground ? *world : i < players ? bindings[i] : containers[i - players],
                ground ? *staged.mWorldItems : i < players ? staged.mActors[i] : staged.mContainers[i - players]);
            offset += length;
        }
        if (door) staged.mDoor = decodeDoor(bytes.last(doorSize), *door);
        validate(staged, bindings, containers, world, door, cells, cellCount);
        output.swap(staged);
    }
}
