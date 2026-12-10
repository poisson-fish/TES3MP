#include "loadout.hpp"
#include "ordinary_door.hpp"
#include "actor_processing_regions.hpp"

#include <apps/openmw/mwclass/classes.hpp>
#include <apps/openmw/mwworld/cellstore.hpp>
#include <apps/openmw/mwworld/inventoryitem.hpp>
#include <apps/openmw/mwworld/placedrefid.hpp>
#include <apps/openmw/mwworld/worldmodel.hpp>
#include <apps/openmw/mwworld/intervention.hpp>

#include <optional>
#include <algorithm>
#include <cmath>
#include <set>
#include <stdexcept>

namespace TES3MP::Native
{
    ESM::Position Loadout::playerSpawn(ESM::RefId start, std::span<const ESM::RefId> cells,
        std::optional<ESM::Position> position, bool allowAdmittedLua)
    {
        validateCell(start);
        if (cells.empty() || cells.size() > MaxBoundWorldCells || std::ranges::find(cells, start) == cells.end())
            throw std::invalid_argument("Spawn area does not contain the starting cell");
        if (!position)
        {
            std::vector<ESM::RefId> sources(cells.begin(), cells.end());
            if (sources.size() == 1)
                for (const auto& door : teleportDoors(start, std::span<const ESM::RefId>{}, allowAdmittedLua))
                    if (std::ranges::find(sources, door.mDestination) == sources.end()) sources.push_back(door.mDestination);
            for (const auto& cell : sources)
            {
                if (cell == start) continue;
                const auto entrances = teleportDoors(cell, start, allowAdmittedLua);
                if (!entrances.empty()) { position = entrances.front().mRef.mDoorDest; break; }
            }
        }
        if (!position) throw std::invalid_argument("No incoming door supplies a spawn; specify SPAWN_X:SPAWN_Y:SPAWN_Z after RADIUS");
        for (float value : position->pos)
            if (!std::isfinite(value) || std::abs(double(value) * 1024) > 2147483647)
                throw std::invalid_argument("Spawn exceeds the inherited movement coordinate bounds");
        for (float value : position->rot)
            if (!std::isfinite(value)) throw std::invalid_argument("Spawn rotation invalid");
        if (const auto* exterior = start.getIf<ESM::ESM3ExteriorCellRefId>(); exterior
            && (std::floor(double(position->pos[0]) / 8192) != exterior->getX()
                || std::floor(double(position->pos[1]) / 8192) != exterior->getY()))
            throw std::invalid_argument("Spawn does not belong to the starting exterior cell");
        return *position;
    }

    std::vector<ESM::RefId> Loadout::playerAreas(ESM::RefId start, unsigned exteriorRadius, size_t limit,
        bool interventionDestinations, bool allowAdmittedLua)
    {
        validateCell(start);
        if (!limit || limit > MaxBoundWorldCells || exteriorRadius > 64)
            throw std::invalid_argument("Native player-area discovery budget invalid");
        const auto& cells = mStore.get<ESM::Cell>();
        if (cells.getSize() > MaxBoundWorldCells) throw std::invalid_argument("Native cell catalog budget exceeded");
        std::vector<ESM::RefId> result{start};
        std::set<ESM::RefId> seen{start};
        const auto add = [&](ESM::RefId cell) {
            validateCell(cell);
            if (seen.contains(cell)) return;
            if (result.size() == limit) throw std::invalid_argument("Native player-area discovery exhausted its cell budget");
            seen.insert(cell);
            result.push_back(cell);
        };
        std::vector<ESM::ESM3ExteriorCellRefId> anchors;
        const auto addExteriorArea = [&](ESM::RefId cell) {
            const auto* ext = cell.getIf<ESM::ESM3ExteriorCellRefId>();
            if (!ext || std::ranges::any_of(anchors, [&](const auto& anchor) {
                return std::abs(int64_t(ext->getX()) - anchor.getX()) <= exteriorRadius
                    && std::abs(int64_t(ext->getY()) - anchor.getY()) <= exteriorRadius;
            })) return;
            // Only start/door destinations anchor neighborhoods, never every
            // discovered exterior cell. Distant exits consume the same budget.
            anchors.push_back(*ext);
            for (int y = -int(exteriorRadius); y <= int(exteriorRadius); ++y)
                for (int x = -int(exteriorRadius); x <= int(exteriorRadius); ++x)
                {
                    const auto cell = ESM::RefId::esm3ExteriorCell(ext->getX() + x, ext->getY() + y);
                    add(cell); // OpenMW supplies empty/ocean cells as well.
                }
        };
        addExteriorArea(start);
        // OpenMW resolves the winning door graph. Discovery never reloads loot,
        // executes scripts, or fabricates placements for the chosen area.
        for (size_t i = 0; i < result.size(); ++i)
            for (const auto& door : teleportDoors(result[i], std::span<const ESM::RefId>{}, allowAdmittedLua))
            {
                addExteriorArea(door.mDestination);
                add(door.mDestination);
            }
        if (interventionDestinations)
        {
            MWClass::registerClasses();
            MWWorld::WorldModel model(mStore, mReaders, 1);
            // Resolve stock destinations before manifest/fingerprint binding.
            // Every added destination receives the same streamed ownership.
            for (size_t i = 0; i < result.size(); ++i)
            {
                osg::Vec3f origin;
                if (const auto* ext = result[i].getIf<ESM::ESM3ExteriorCellRefId>())
                    origin = osg::Vec3f(float(ext->getX()) * 8192.f, float(ext->getY()) * 8192.f, 0.f);
                for (const auto id : {"divinemarker", "templemarker"})
                {
                    const auto marker = MWWorld::closestInterventionMarker(model, result[i], origin,
                        ESM::RefId::stringRefId(id), 256);
                    if (!marker.isEmpty()) add(marker.getCell()->getCell()->getId());
                }
            }
        }
        std::sort(result.begin() + 1, result.end());
        return result;
    }

    std::vector<Loadout::PlacedDoor> Loadout::ordinaryDoors(ESM::RefId cell, size_t limit, bool allowAdmittedLua)
    {
        validateCell(cell);
        if (!limit || limit > 128 || (!allowAdmittedLua && !mStore.getLuaScriptsCfg().mScripts.empty()))
            throw std::invalid_argument("Native ordinary door discovery bounds or Lua services invalid");
        MWClass::registerClasses();
        MWWorld::WorldModel world(mStore, mReaders, 1);
        std::vector<PlacedDoor> result;
        world.getCell(cell).forEachType<ESM::Door>([&](const MWWorld::Ptr& ptr) {
            if (!ptr.getRefData().isEnabled() || ptr.getRefData().isDeletedByContentFile()
                || ptr.getCellRef().getTeleport()) return true;
            ESM::DoorState state; ptr.getCellRef().writeState(state);
            // Unsupported activators remain visible but never gain authority.
            if (state.mRef.mIsLocked || state.mRef.mLockLevel != 0 || !state.mRef.mKey.empty() || !state.mRef.mTrap.empty()
                || (!ptr.get<ESM::Door>()->mBase->mScript.empty()
                    && !MWWorld::passiveScriptedDoor(ptr.get<ESM::Door>()->mBase->mScript))) return true;
            OrdinaryDoor checked(*ptr.get<ESM::Door>()->mBase, state.mRef);
            const auto ref = state.mRef.mRefNum;
            const auto id = MWWorld::placedRefId(ref, mOptions.mContent);
            if (!id || result.size() == limit) throw std::invalid_argument("Native ordinary door discovery budget exceeded");
            result.push_back({state.mRef, *id, mOptions.mContent.at(ref.mContentFile)});
            return true;
        });
        std::ranges::sort(result, {}, &PlacedDoor::mIdentity);
        return result;
    }

    std::vector<Loadout::PlacedDoor> Loadout::teleportDoors(ESM::RefId cell, ESM::RefId destination, bool allowAdmittedLua)
    {
        if (cell == destination) throw std::invalid_argument("Native teleport cells must be distinct");
        const std::array destinations{destination};
        return teleportDoors(cell, destinations, allowAdmittedLua);
    }

    std::vector<Loadout::PlacedDoor> Loadout::teleportDoors(ESM::RefId cell, std::span<const ESM::RefId> destinations, bool allowAdmittedLua)
    {
        validateCell(cell);
        for (const auto& destination : destinations) validateCell(destination);
        if (!allowAdmittedLua && !mStore.getLuaScriptsCfg().mScripts.empty())
            throw std::invalid_argument("Native teleport cell bounds or Lua services invalid");
        MWClass::registerClasses();
        MWWorld::WorldModel world(mStore, mReaders, 1);
        auto& loaded = world.getCell(cell);
        std::vector<PlacedDoor> result;
        loaded.forEachType<ESM::Door>([&](const MWWorld::Ptr& ptr) {
            if (!ptr.getRefData().isEnabled() || ptr.getRefData().isDeletedByContentFile()) return true;
            const auto& ref = ptr.getCellRef();
            if (!ref.getTeleport() || ref.isLocked() || !ref.getTrap().empty()
                || (!ptr.get<ESM::Door>()->mBase->mScript.empty()
                    && !MWWorld::passiveScriptedDoor(ptr.get<ESM::Door>()->mBase->mScript))) return true;
            ESM::DoorState state;
            ref.writeState(state);
            const auto& dest = state.mRef.mDoorDest;
            for (float value : dest.pos)
                if (!std::isfinite(value) || std::abs(double(value)) >= double(INT64_MAX) / 1024)
                    throw std::invalid_argument("Native teleport destination outside wire bounds");
            if (state.mRef.mDestCell.empty())
                for (int i = 0; i < 2; ++i)
                    if (double(dest.pos[i]) < -32768.0 * 8192 || double(dest.pos[i]) >= 32768.0 * 8192)
                        throw std::invalid_argument("Native teleport exterior destination outside bounds");
            // The engine resolves case/overrides and validates the destination;
            // unrelated doors never enter this bounded domain.
            const auto destinationId = ref.getDestCell();
            if (destinationId == loaded.getCell()->getId()
                || (!destinations.empty() && std::ranges::find(destinations, destinationId) == destinations.end())) return true;
            if (!destinationId.is<ESM::ESM3ExteriorCellRefId>() && !mStore.get<ESM::Cell>().search(destinationId))
                return true;
            if (world.getCell(ref.getDestCell()).getCell()->getId() != destinationId)
                throw std::invalid_argument("Native teleport destination resolution changed");
            const auto refNum = ref.getRefNum();
            const auto id = MWWorld::placedRefId(refNum, mOptions.mContent);
            if (!id || result.size() == 128)
                throw std::invalid_argument("Native teleport identity or count outside bounds in "
                    + cell.toDebugString() + " after " + std::to_string(result.size()) + " doors");
            if (state.mRef.mCount != 1 || state.mRef.mReferenceBlocked > 0)
                throw std::invalid_argument("Unsupported native teleport placement");
            for (const auto& position : {state.mRef.mPos, state.mRef.mDoorDest})
                for (int i = 0; i < 3; ++i)
                    if (!std::isfinite(position.pos[i]) || std::abs(double(position.pos[i])) >= double(INT64_MAX) / 1024
                        || !std::isfinite(position.rot[i]))
                        throw std::invalid_argument("Native teleport transform outside bounds");
            result.push_back({state.mRef, *id, mOptions.mContent.at(refNum.mContentFile), destinationId});
            return true;
        });
        std::ranges::sort(result, {}, &PlacedDoor::mIdentity);
        return result;
    }

    Loadout::PlacedDoor Loadout::resolveDoor(ESM::RefId cell, std::string_view plugin, uint32_t index)
    {
        validateCell(cell);
        if (plugin.empty() || plugin.size() > 256 || plugin.find('\0') != std::string_view::npos)
            throw std::invalid_argument("Native door selection outside bounds");
        // Global or attached Lua could mutate a door even without an MWScript.
        // No Lua services are composed for this preparation-only slice.
        if (!mStore.getLuaScriptsCfg().mScripts.empty())
            throw std::invalid_argument("Native door Lua services unavailable");
        MWClass::registerClasses();
        MWWorld::WorldModel world(mStore, mReaders, 1);
        auto& loaded = world.getCell(cell);
        std::optional<PlacedDoor> result;
        loaded.forEachType<ESM::Door>([&](const MWWorld::Ptr& ptr) {
            if (!ptr.getRefData().isEnabled() || ptr.getRefData().isDeletedByContentFile()) return true;
            const auto refNum = ptr.getCellRef().getRefNum();
            const auto id = MWWorld::placedRefId(refNum, mOptions.mContent);
            if (!id || refNum.mIndex != index
                || !Misc::StringUtils::ciEqual(mOptions.mContent.at(refNum.mContentFile), plugin)) return true;
            ESM::DoorState state;
            ptr.getCellRef().writeState(state);
            OrdinaryDoor checked(*ptr.get<ESM::Door>()->mBase, state.mRef);
            if (result) throw std::invalid_argument("Native door placement is ambiguous");
            result = PlacedDoor{state.mRef, *id, mOptions.mContent.at(refNum.mContentFile)};
            return true;
        });
        if (!result) throw std::invalid_argument("Native door missing, deleted, disabled or not a door");
        return std::move(*result);
    }
}
