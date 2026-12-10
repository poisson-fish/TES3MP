#ifndef OPENMW_MWWORLD_CELLSPACEID_HPP
#define OPENMW_MWWORLD_CELLSPACEID_HPP

#include "esmstore.hpp"
#include <components/esm/refid.hpp>
#include <components/esm3/loadcell.hpp>
#include <cstdint>
#include <map>
#include <stdexcept>

namespace MWWorld
{
    // Default exterior worldspace wire ID shared by server Loadout and desktop client.
    inline constexpr uint64_t DefaultExteriorCellSpaceId = 1ull;
    // High-bit tag (0b10...) separates loadout-derived interior cell space IDs
    // from small explicit test/appearance IDs and from placed-ref IDs.
    inline constexpr uint64_t DerivedInteriorCellSpaceMask = 0xc000000000000000ull;
    inline constexpr uint64_t DerivedInteriorCellSpaceTag = 0x8000000000000000ull;
    inline constexpr size_t MaximumDerivedInteriorCellSpaces = 65536;

    inline bool isDerivedInteriorCellSpaceId(uint64_t id) noexcept
    {
        return (id & DerivedInteriorCellSpaceMask) == DerivedInteriorCellSpaceTag;
    }

    // Deterministic case-insensitive FNV-1a 64-bit interior cell space identity.
    // Both endpoints derive identical IDs from the matched ESM loadout; startup
    // checks fail closed on any collision.
    inline uint64_t interiorCellSpaceId(ESM::RefId id)
    {
        if (!id.is<ESM::StringRefId>() || id.empty())
            throw std::invalid_argument("Interior cell space requires a TES3 string cell RefId");
        uint64_t hash = 14695981039346656037ull;
        for (unsigned char c : id.getRefIdString())
        {
            if (c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
            hash = (hash ^ c) * 1099511628211ull;
        }
        return (hash & ~DerivedInteriorCellSpaceMask) | DerivedInteriorCellSpaceTag;
    }

    using InteriorCellSpaceMap = std::map<uint64_t, ESM::RefId>;

    inline InteriorCellSpaceMap interiorCellSpaces(const ESMStore& store)
    {
        InteriorCellSpaceMap result;
        const auto& cells = store.get<ESM::Cell>();
        for (auto it = cells.intBegin(); it != cells.intEnd(); ++it)
        {
            const auto id = interiorCellSpaceId(it->mId);
            const auto found = result.find(id);
            if (found != result.end())
            {
                if (found->second != it->mId)
                    throw std::invalid_argument("Interior cell space identity collision");
                continue;
            }
            if (result.size() >= MaximumDerivedInteriorCellSpaces)
                throw std::invalid_argument("Interior cell space budget exceeded");
            result.emplace(id, it->mId);
        }
        return result;
    }
}

#endif
