#include <apps/openmw/mwmechanics/jump.hpp>
#include "actor_scene.hpp"
#include "actor_processing_regions.hpp"
#include "stock_actor_script.hpp"
#include <apps/openmw/mwmechanics/wanderpolicy.hpp>
#include <apps/openmw/mwmechanics/aitravel.hpp>
#include <apps/openmw/mwmechanics/obstacle.hpp>
#include <components/sceneutil/animationkeys.hpp>
#include <apps/openmw/mwmechanics/weapontype.hpp>
#include <components/esm3/loadweap.hpp>
#include <components/esm3/loadbody.hpp>
#include "actor_inventory.hpp"
#include "loadout.hpp"
#include "actor_spawns.hpp"
#include <apps/openmw/mwworld/manualref.hpp>
#include <bit>

#include <apps/openmw/mwclass/classes.hpp>
#include <apps/openmw/mwclass/npcmodel.hpp>
#include <apps/openmw/mwphysics/actorshape.hpp>
#include <apps/openmw/mwphysics/collisioneffects.hpp>
#include <apps/openmw/mwphysics/collisiontype.hpp>
#include <apps/openmw/mwphysics/doorcontact.hpp>
#include <apps/openmw/mwphysics/movementdata.hpp>
#include <apps/openmw/mwphysics/movementsolver.hpp>
#include <apps/openmw/mwphysics/trace.h>
#include <apps/openmw/mwmechanics/pathfinding.hpp>
#include <apps/openmw/mwmechanics/pathgrid.hpp>
#include <apps/openmw/mwmechanics/breathing.hpp>
#include <apps/openmw/mwmechanics/dooravoidance.hpp>
#include <apps/openmw/mwmechanics/steering.hpp>
#include <apps/openmw/mwworld/cellstore.hpp>
#include <apps/openmw/mwworld/class.hpp>
#include <apps/openmw/mwworld/placedrefid.hpp>
#include <apps/openmw/mwworld/worldmodel.hpp>
#include <components/bullethelpers/collisionobject.hpp>
#include <components/files/hash.hpp>
#include <components/misc/constants.hpp>
#include <components/detournavigator/agentbounds.hpp>
#include <components/detournavigator/flags.hpp>
#include <components/detournavigator/makenavmesh.hpp>
#include <components/detournavigator/navigatorutils.hpp>
#include <components/settings/categories/navigator.hpp>
#include <components/settings/parser.hpp>
#include <components/esm3/loadlevlist.hpp>
#include <components/esm3/loaddoor.hpp>
#include <components/esm3/loadland.hpp>
#include <components/bullethelpers/heightfield.hpp>
#include <components/misc/convert.hpp>
#include <components/misc/coordinateconverter.hpp>
#include <components/misc/pathgridutils.hpp>
#include <components/misc/resourcehelpers.hpp>
#include <components/resource/bulletshapemanager.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/resource/keyframemanager.hpp>
#include <components/sceneutil/keyframe.hpp>
#include <components/vfs/manager.hpp>
#include <components/vfs/recursivedirectoryiterator.hpp>
#include <components/vfs/registerarchives.hpp>

#include <BulletCollision/BroadphaseCollision/btDbvtBroadphase.h>
#include <BulletCollision/CollisionDispatch/btCollisionWorld.h>
#include <BulletCollision/CollisionDispatch/btDefaultCollisionConfiguration.h>
#include <BulletCollision/CollisionShapes/btHeightfieldTerrainShape.h>
#include <BulletCollision/CollisionShapes/btSphereShape.h>
#include <BulletCollision/CollisionShapes/btStaticPlaneShape.h>
#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <fstream>
#include <thread>

namespace TES3MP::Native
{
    namespace
    {
        constexpr size_t MaxBodies = 32768;
        constexpr size_t MaxContacts = 64;
        constexpr size_t MaxSceneImageBytes = 16 * 1024 * 1024;
        constexpr uint64_t NeighborImageMagic = 0x31524f424847494e;

        void validatePathgrid(const ESM::Pathgrid& grid)
        {
            if (grid.mPoints.size() > 2048 || grid.mEdges.size() > 8192
                || std::ranges::any_of(grid.mEdges, [&](const auto& edge) {
                    return edge.mV0 >= grid.mPoints.size() || edge.mV1 >= grid.mPoints.size();
                }) || std::ranges::any_of(grid.mPoints, [](const auto& point) {
                    return std::abs(int64_t(point.mX)) > 10'000'000 || std::abs(int64_t(point.mY)) > 10'000'000
                        || std::abs(int64_t(point.mZ)) > 10'000'000;
                })) throw std::invalid_argument("Actor pathgrid exceeds structural/coordinate bounds");
        }


        std::vector<char> joinActorImages(std::span<const char> primary, std::span<const char> neighbor)
        {
            if (primary.empty() || neighbor.empty() || primary.size() > MaxSceneImageBytes - 24
                || neighbor.size() > MaxSceneImageBytes - 24 - primary.size())
                throw std::invalid_argument("Neighbor actor image exceeds bound");
            std::vector<char> result;
            result.reserve(24 + primary.size() + neighbor.size());
            putAreaWord(result, NeighborImageMagic);
            putAreaWord(result, primary.size());
            putAreaWord(result, neighbor.size());
            result.insert(result.end(), primary.begin(), primary.end());
            result.insert(result.end(), neighbor.begin(), neighbor.end());
            return result;
        }

        std::pair<std::span<const char>, std::span<const char>> splitActorImages(std::span<const char> bytes)
        {
            if (bytes.size() < 24 || bytes.size() > MaxSceneImageBytes)
                throw std::invalid_argument("Neighbor actor image size invalid");
            size_t offset = 0;
            if (getAreaWord(bytes, offset) != NeighborImageMagic)
                throw std::invalid_argument("Neighbor actor image version invalid");
            const auto first = getAreaWord(bytes, offset), second = getAreaWord(bytes, offset);
            if (!first || !second || first > bytes.size() - offset
                || second != bytes.size() - offset - first)
                throw std::invalid_argument("Neighbor actor image lengths invalid");
            return {bytes.subspan(offset, size_t(first)), bytes.subspan(offset + size_t(first), size_t(second))};
        }

        void validatePosition(const ESM::Position& position, float scale)
        {
            if (!std::isfinite(scale) || scale <= 0.f || scale > 100.f)
                throw std::invalid_argument("Collision reference scale outside bounds");
            for (int i = 0; i < 3; ++i)
                if (!std::isfinite(position.pos[i]) || std::abs(position.pos[i]) > 1e7f
                    || !std::isfinite(position.rot[i]) || std::abs(position.rot[i]) > 1e4f)
                    throw std::invalid_argument("Collision reference transform outside bounds");
        }

        // A bounded per-step journal. This scene contains no projectiles: seeing
        // one is an unsupported-domain error, never a discarded gameplay effect.
        class Contacts final : public MWPhysics::CollisionEffects
        {
            const std::map<const btCollisionObject*, uint64_t>& mIdentities;
            [[noreturn]] static void unsupported() { throw std::logic_error("Projectile outside interior NPC domain"); }
        public:
            std::vector<uint64_t> mObjects;
            explicit Contacts(const std::map<const btCollisionObject*, uint64_t>& identities) : mIdentities(identities)
            { mObjects.reserve(MaxContacts); }
            void objectCollision(const btCollisionObject* object, bool) override
            {
                if (object->getBroadphaseHandle()->m_collisionFilterGroup == MWPhysics::CollisionType_Water) return;
                const auto id = mIdentities.at(object);
                if (std::find(mObjects.begin(), mObjects.end(), id) != mObjects.end()) return;
                if (mObjects.size() == MaxContacts) throw std::length_error("Interior contact budget exceeded");
                mObjects.push_back(id);
            }
            bool projectileActive(const btCollisionObject*) const override { unsupported(); }
            bool validProjectileTarget(const btCollisionObject*, const btCollisionObject*) const override { unsupported(); }
            const btCollisionObject* projectileCaster(const btCollisionObject*) const override { unsupported(); }
            void hit(const btCollisionObject*, const btCollisionObject*, const btVector3&, const btVector3&) override
            { unsupported(); }
            void hitWater(const btCollisionObject*) override { unsupported(); }
        };
    }

    struct InteriorActorScene::Impl
    {
        const MWWorld::ESMStore& mStore;
        // Prepared frames cannot outlive and later match a reallocated scene.
        std::shared_ptr<const char> mLifetime = std::make_shared<const char>(0);
        struct Body
        {
            uint64_t mId = 0;
            ESM::RefId mCell;
            bool mGroundItem = false;
            ESM::RefId mGroundRefId;
            btCollisionWorld& mWorld;
            osg::ref_ptr<Resource::BulletShapeInstance> mResource;
            std::unique_ptr<btConvexShape> mHull;
            std::unique_ptr<btCollisionObject> mObject;
            explicit Body(btCollisionWorld& world) : mWorld(world) {}
            ~Body() { if (mObject && mObject->getBroadphaseHandle()) mWorld.removeCollisionObject(mObject.get()); }
        };
        struct SharedAssets
        {
            struct CachedMeshHash
            {
                std::array<uint64_t, 2> digest{};
                std::optional<std::filesystem::path> looseFile;
                uintmax_t size = 0;
                std::filesystem::file_time_type mtime{};
            };
            bool mPersistentCache = false;
            VFS::Manager mVfs;
            Resource::ResourceSystem mResources;
            std::unique_ptr<Resource::BulletShapeManager> mShapes;
            MWWorld::WorldModel mReferences;
            std::vector<std::filesystem::path> mLooseMeshRoots;
            std::map<std::string, CachedMeshHash> mMeshHashes;
            explicit SharedAssets(Loadout& loadout)
                : mPersistentCache(!loadout.options().mArchives.empty())
                , mResources(&mVfs, 0, &loadout.encoder())
                , mShapes(new Resource::BulletShapeManager(
                      &mVfs, mResources.getSceneManager(), mResources.getNifFileManager(), 0))
                , mReferences(loadout.store(), loadout.readers(), 1)
            {
                MWClass::registerClasses();
                // Non-NIF collision meshes use the stock scene importer; shader
                // generation is presentation and must not initialize here.
                mResources.getSceneManager()->setShaderGenerationEnabled(false);
                VFS::registerArchives(&mVfs, Files::Collections(loadout.options().mDataPaths),
                    loadout.options().mArchives, true, &loadout.encoder());
                for (const auto& dir : loadout.options().mDataPaths)
                    if (std::filesystem::exists(dir / "meshes"))
                        mLooseMeshRoots.push_back(dir);
            }
        };
        static std::shared_ptr<SharedAssets> acquireAssets(Loadout& loadout, Impl* sharedParent)
        {
            if (sharedParent)
                return sharedParent->mAssets;
            if (loadout.options().mArchives.empty())
                return std::make_shared<SharedAssets>(loadout);
            static std::pair<const MWWorld::ESMStore*, std::string> cachedKey{ nullptr, {} };
            static std::shared_ptr<SharedAssets> cachedAssets;
            const std::pair<const MWWorld::ESMStore*, std::string> key{ &loadout.store(), loadout.contentFingerprint() };
            if (!cachedAssets || cachedKey != key)
            {
                cachedAssets = std::make_shared<SharedAssets>(loadout);
                cachedKey = key;
            }
            cachedAssets->mReferences.clear();
            return cachedAssets;
        }
        std::shared_ptr<SharedAssets> mAssets;
        VFS::Manager& mVfs;
        Resource::ResourceSystem& mResources;
        std::unique_ptr<Resource::BulletShapeManager>& mShapes;
        MWWorld::WorldModel& mReferences;
        struct Collision
        {
            btDefaultCollisionConfiguration configuration;
            btCollisionDispatcher dispatcher{&configuration};
            btDbvtBroadphase broadphase;
            btCollisionWorld world{&dispatcher, &broadphase, &configuration};
        };
        std::shared_ptr<Collision> mCollision;
        btCollisionWorld& mWorld;
        Impl* mSharedParent = nullptr;
        std::shared_ptr<btStaticPlaneShape> mWaterShape;
        std::shared_ptr<btCollisionObject> mWaterObject;
        std::optional<float> mInteriorWater;
        std::vector<std::unique_ptr<Body>> mBodies;
        struct Terrain
        {
            btCollisionWorld& world;
            uint64_t identity = 0;
            osg::Vec2i cell;
            std::shared_ptr<std::array<float, ESM::Land::LAND_NUM_VERTS>> heights
                = std::make_shared<std::array<float, ESM::Land::LAND_NUM_VERTS>>();
            std::vector<btScalar> collisionHeights;
            float minimum, maximum, water;
            std::unique_ptr<btHeightfieldTerrainShape> shape;
            std::unique_ptr<btCollisionObject> object;
            explicit Terrain(btCollisionWorld& value) : world(value) {}
            ~Terrain() { if (object && object->getBroadphaseHandle()) world.removeCollisionObject(object.get()); }
        };
        std::vector<std::unique_ptr<Terrain>> mTerrain;
        std::vector<ESM::RefId> mCells;
        std::map<ESM::RefId, float> mCellWater;
        struct ActorMeta
        {
            ESM::RefId base;
            std::span<const ESM::AIPackage> packages;
            bool intrinsicFlying = false;
            osg::Vec3f offset;
            bool rotating = false;
            DetourNavigator::AgentBounds agentBounds;
            osg::Vec3f position;
            osg::Vec2f rotation;
            float halfExtentsZ = 0;
            float spellBoltHeight = 0;
        };
        std::map<uint64_t, ActorMeta> mActorMeta;
        std::string mMeshFingerprint;
        bool mStreamedGeometry = false;
        std::set<ESM::RefId> mLoadedGeometryCells;
        std::set<uint64_t> mPinnedIds;
        osg::Vec3f mNavigatorOrigin{};
        bool mNavigatorOriginValid = false;
        const Impl& geometryOwner() const noexcept { return mSharedParent ? *mSharedParent : *this; }
        Impl& geometryOwner() noexcept { return mSharedParent ? *mSharedParent : *this; }
        const std::map<const btCollisionObject*, uint64_t>& identities() const noexcept
        { return geometryOwner().mIdentities; }
        bool mMultipleDomains = false;
        bool mExpandedExterior = false;
        std::vector<ActorSceneDoor> localDoors(std::span<const ActorSceneDoor> doors) const
        {
            std::vector<ActorSceneDoor> result(doors.begin(), doors.end());
            if (mMultipleDomains)
                std::erase_if(result, [&](const auto& door) { return !geometryOwner().mOrdinaryDoors.contains(door.mId); });
            return result;
        }
        std::map<const btCollisionObject*, uint64_t> mIdentities;
        std::map<uint64_t, btCollisionObject*> mActorObstacles;
        std::unique_ptr<MWPhysics::ActorFrameData> mActor;
        osg::Vec3f mActorOffset;
        float mSpellBoltHeight = 0;
        bool mActorRotating = false;
        uint64_t mActorId;
        std::vector<uint64_t> mContacts;
        std::string mFingerprint;
        ESM::RefId mActorBase;
        VFS::Path::Normalized mBaseAnimation, mBeastAnimation;
        // Stock third-person base, male, female, beast and Argonian swim layers.
        std::array<VFS::Path::Normalized, 5> mHitModels;
        bool mAdditionalHitSources = false;
        DetourNavigator::AgentBounds mAgentBounds;
        static constexpr size_t MaxExteriorNavigators = 8;
        struct ExteriorNavSlot
        {
            osg::Vec2i cell{};
            std::shared_ptr<DetourNavigator::Navigator> navigator;
            std::vector<std::shared_ptr<const std::array<float, ESM::Land::LAND_NUM_VERTS>>> pinnedHeights;
            std::set<ESM::RefId> loadedCells;
            uint64_t groundSignature = 0;
            std::vector<DetourNavigator::AgentBounds> agents;
            std::vector<ActorSceneDoor> syncedDoors;
            bool doorsValid = false;
            uint64_t lastUse = 0;
        };
        std::shared_ptr<DetourNavigator::Navigator> mNavigator;
        std::map<osg::Vec2i, ExteriorNavSlot> mExteriorNavigators;
        uint64_t mExteriorNavClock = 0;
        bool mNavigationConfigured = false;
        std::optional<DetourNavigator::Settings> mNavSettings;
        std::vector<DetourNavigator::AgentBounds> mPendingAgents;
        std::array<uint64_t, 2> mSettingsHash{};
        mutable std::vector<char> mCachedOwnImage;
        mutable bool mCachedOwnImageValid = false;
        void invalidateOwnImage() noexcept { mCachedOwnImageValid = false; mCachedOwnImage.clear(); }

        static DetourNavigator::ObjectId bodyNavId(uint64_t id) noexcept
        {
            // Odd integers never alias aligned heap pointers used internally by avoid shapes.
            return DetourNavigator::ObjectId((static_cast<std::size_t>(id) << 1) | std::size_t{1});
        }
        static osg::Vec2i exteriorCellCoord(const osg::Vec3f& position) noexcept
        {
            return { int(std::floor(position.x() / ESM::Land::REAL_SIZE)),
                int(std::floor(position.y() / ESM::Land::REAL_SIZE)) };
        }
        static osg::Vec3f exteriorCellCenter(const osg::Vec2i& cell) noexcept
        {
            return { (float(cell.x()) + 0.5f) * ESM::Land::REAL_SIZE,
                (float(cell.y()) + 0.5f) * ESM::Land::REAL_SIZE, 0.f };
        }
        static bool in3x3(const osg::Vec2i& cell, const osg::Vec2i& center) noexcept
        {
            return std::abs(cell.x() - center.x()) <= 1 && std::abs(cell.y() - center.y()) <= 1;
        }
        bool isExteriorRegion() const noexcept
        {
            const auto& owner = geometryOwner();
            return !owner.mCells.empty() && owner.mCells.front().is<ESM::ESM3ExteriorCellRefId>();
        }
        std::set<ESM::RefId> loadedExterior3x3(const osg::Vec2i& center) const
        {
            std::set<ESM::RefId> result;
            for (const auto& terrain : mTerrain)
                if (in3x3(terrain->cell, center))
                    result.insert(ESM::RefId::esm3ExteriorCell(terrain->cell.x(), terrain->cell.y()));
            return result;
        }
        uint64_t groundSignature3x3(const osg::Vec2i& center) const noexcept
        {
            uint64_t h = 14695981039346656037ull;
            const auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ull; };
            for (size_t i = 0; i < mBodies.size(); ++i)
            {
                const auto& body = *mBodies[i];
                if (!body.mGroundItem) continue;
                const auto* ext = body.mCell.getIf<ESM::ESM3ExteriorCellRefId>();
                if (!ext || !in3x3({ ext->getX(), ext->getY() }, center)) continue;
                mix(body.mId);
                const auto& tr = mTransforms[i];
                for (float f : tr.mPosition.pos) mix(std::bit_cast<uint32_t>(f));
                for (float f : tr.mPosition.rot) mix(std::bit_cast<uint32_t>(f));
                mix(std::bit_cast<uint32_t>(tr.mScale));
            }
            return h;
        }
        void transferExteriorNavigatorsFrom(Impl& previous) noexcept
        {
            if (mSharedParent || previous.mSharedParent || !isExteriorRegion() || !previous.isExteriorRegion())
                return;
            if (!mNavigationConfigured || !previous.mNavigationConfigured
                || mSettingsHash != previous.mSettingsHash
                || mWaterNavigation != previous.mWaterNavigation
                || mAvoidanceEnabled != previous.mAvoidanceEnabled)
                return;
            for (auto& [cellCoord, slot] : previous.mExteriorNavigators)
            {
                if (!slot.navigator || slot.loadedCells.empty()) continue;
                if (loadedExterior3x3(cellCoord) != slot.loadedCells) continue;
                if (groundSignature3x3(cellCoord) != slot.groundSignature) continue;
                slot.doorsValid = false;
                slot.syncedDoors.clear();
                mExteriorNavigators.insert_or_assign(cellCoord, std::move(slot));
            }
            previous.mExteriorNavigators.clear();
            mExteriorNavClock = std::max(mExteriorNavClock, previous.mExteriorNavClock);
        }
        DetourNavigator::Navigator& acquireExteriorNavigator(const osg::Vec3f& position,
            const std::optional<osg::Vec3f>& destination, std::span<const ActorSceneDoor> doors)
        {
            auto& owner = geometryOwner();
            if (!owner.mNavigationConfigured || !owner.mNavSettings)
                throw std::logic_error("Actor navigation unavailable");
            osg::Vec2i cellCoord = exteriorCellCoord(position);
            osg::Vec3f center = exteriorCellCenter(cellCoord);
            if (destination && (*destination - center).length2() > 8000.f * 8000.f)
            {
                cellCoord = exteriorCellCoord((position + *destination) * 0.5f);
                center = exteriorCellCenter(cellCoord);
            }
            auto it = owner.mExteriorNavigators.find(cellCoord);
            if (it == owner.mExteriorNavigators.end())
            {
                if (owner.mExteriorNavigators.size() >= MaxExteriorNavigators)
                {
                    auto victim = owner.mExteriorNavigators.begin();
                    for (auto cur = owner.mExteriorNavigators.begin(); cur != owner.mExteriorNavigators.end(); ++cur)
                        if (cur->second.lastUse < victim->second.lastUse)
                            victim = cur;
                    owner.mExteriorNavigators.erase(victim);
                }
                auto slotSettings = *owner.mNavSettings;
                slotSettings.mAsyncNavMeshUpdaterThreads = std::clamp<unsigned>(slotSettings.mAsyncNavMeshUpdaterThreads, 1u, 2u);
                auto navigator = DetourNavigator::makeNavigator(slotSettings, {});
                if (!navigator->addAgent(mAgentBounds))
                    throw std::invalid_argument("Interior NPC navigation bounds unsupported");
                navigator->updateBounds(ESM::RefId::stringRefId("native-interior"), {}, center, nullptr);
                ExteriorNavSlot slot;
                slot.cell = cellCoord;
                slot.agents.push_back(mAgentBounds);
                for (const auto& terrain : owner.mTerrain)
                {
                    if (!in3x3(terrain->cell, cellCoord)) continue;
                    navigator->addHeightfield(terrain->cell, ESM::Land::REAL_SIZE,
                        DetourNavigator::HeightfieldSurface{terrain->heights->data(), ESM::Land::LAND_SIZE,
                            terrain->minimum, terrain->maximum}, nullptr);
                    if (owner.mWaterNavigation)
                        navigator->addWater(terrain->cell, ESM::Land::REAL_SIZE, terrain->water, nullptr);
                    slot.pinnedHeights.push_back(terrain->heights);
                    slot.loadedCells.insert(ESM::RefId::esm3ExteriorCell(terrain->cell.x(), terrain->cell.y()));
                }
                for (size_t i = 0; i < owner.mBodies.size(); ++i)
                {
                    const auto& body = *owner.mBodies[i];
                    if (body.mHull) continue;
                    const auto* ext = body.mCell.getIf<ESM::ESM3ExteriorCellRefId>();
                    if (!ext || !in3x3({ ext->getX(), ext->getY() }, cellCoord)) continue;
                    navigator->addObject(bodyNavId(body.mId),
                        DetourNavigator::ObjectShapes(body.mResource, owner.mTransforms[i]),
                        body.mObject->getWorldTransform(), nullptr);
                }
                navigator->update(center, nullptr);
                navigator->wait(DetourNavigator::WaitConditionType::allJobsDone, nullptr);
                slot.groundSignature = owner.groundSignature3x3(cellCoord);
                slot.navigator = std::move(navigator);
                it = owner.mExteriorNavigators.emplace(cellCoord, std::move(slot)).first;
            }
            auto& slot = it->second;
            slot.lastUse = ++owner.mExteriorNavClock;
            if (std::ranges::find(slot.agents, mAgentBounds) == slot.agents.end())
            {
                if (!slot.navigator->addAgent(mAgentBounds))
                    throw std::invalid_argument("Interior NPC navigation bounds unsupported");
                slot.agents.push_back(mAgentBounds);
                slot.navigator->update(center, nullptr);
                slot.navigator->wait(DetourNavigator::WaitConditionType::allJobsDone, nullptr);
            }
            if (owner.mAvoidanceEnabled && !doors.empty())
            {
                std::vector<ActorSceneDoor> local3x3;
                for (const auto& door : doors)
                {
                    const auto found = owner.mOrdinaryDoors.find(door.mId);
                    if (found == owner.mOrdinaryDoors.end()) continue;
                    const auto* ext = owner.mBodies[found->second]->mCell.getIf<ESM::ESM3ExteriorCellRefId>();
                    if (ext && in3x3({ ext->getX(), ext->getY() }, cellCoord))
                        local3x3.push_back(door);
                }
                bool changed = !slot.doorsValid || local3x3.size() != slot.syncedDoors.size();
                if (!changed)
                    for (size_t i = 0; i < local3x3.size(); ++i)
                        if (local3x3[i].mId != slot.syncedDoors[i].mId || local3x3[i].mAngle != slot.syncedDoors[i].mAngle)
                        { changed = true; break; }
                if (changed)
                {
                    slot.doorsValid = false;
                    {
                        auto guard = slot.navigator->makeUpdateGuard();
                        for (const auto& door : local3x3)
                        {
                            const auto index = owner.mOrdinaryDoors.at(door.mId);
                            auto transform = owner.mTransforms[index];
                            transform.mPosition.rot[2] = door.mAngle;
                            const auto& body = *owner.mBodies[index];
                            slot.navigator->updateObject(bodyNavId(body.mId),
                                DetourNavigator::ObjectShapes(body.mResource, transform),
                                btTransform(Misc::Convert::toBullet(Misc::Convert::makeOsgQuat(transform.mPosition)),
                                    Misc::Convert::toBullet(transform.mPosition.asVec3())), guard.get());
                        }
                        slot.navigator->update(center, guard.get());
                    }
                    slot.navigator->wait(DetourNavigator::WaitConditionType::allJobsDone, nullptr);
                    slot.syncedDoors = std::move(local3x3);
                    slot.doorsValid = true;
                }
            }
            return *slot.navigator;
        }
        DetourNavigator::Navigator& acquireNavigator(const osg::Vec3f& position,
            const std::optional<osg::Vec3f>& destination, std::span<const ActorSceneDoor> doors)
        {
            if (isExteriorRegion())
                return acquireExteriorNavigator(position, destination, doors);
            ensureInteriorNavigator();
            auto& owner = geometryOwner();
            if (!owner.mNavigator)
                throw std::logic_error("Actor navigation unavailable");
            owner.syncInteriorNavigation(doors);
            return *owner.mNavigator;
        }
        void ensureInteriorNavigator()
        {
            auto& owner = geometryOwner();
            if (!owner.mNavigationConfigured || !owner.mNavSettings)
                return;
            if (!owner.mNavigator)
            {
                auto navigator = DetourNavigator::makeNavigator(*owner.mNavSettings, {});
                if (!navigator->addAgent(mAgentBounds))
                    throw std::invalid_argument("Interior NPC navigation bounds unsupported");
                owner.mPendingAgents.clear();
                owner.mPendingAgents.push_back(mAgentBounds);
                const osg::Vec3f origin = owner.mActor ? owner.mActor->mPosition : osg::Vec3f{};
                navigator->updateBounds(ESM::RefId::stringRefId("native-interior"), {}, origin, nullptr);
                if (owner.mWaterNavigation && owner.mInteriorWater)
                    navigator->addWater({0, 0}, std::numeric_limits<int>::max(), *owner.mInteriorWater, nullptr);
                for (size_t i = 0; i < owner.mBodies.size(); ++i)
                {
                    const auto& body = *owner.mBodies[i];
                    if (body.mHull) continue;
                    navigator->addObject(bodyNavId(body.mId),
                        DetourNavigator::ObjectShapes(body.mResource, owner.mTransforms[i]),
                        body.mObject->getWorldTransform(), nullptr);
                }
                navigator->update(origin, nullptr);
                navigator->wait(DetourNavigator::WaitConditionType::allJobsDone, nullptr);
                owner.mNavigatorOrigin = origin;
                owner.mNavigatorOriginValid = true;
                owner.mNavigator = std::move(navigator);
            }
            else if (std::ranges::find(owner.mPendingAgents, mAgentBounds) == owner.mPendingAgents.end())
            {
                if (!owner.mNavigator->addAgent(mAgentBounds))
                    throw std::invalid_argument("Interior NPC navigation bounds unsupported");
                owner.mPendingAgents.push_back(mAgentBounds);
                owner.mNavigator->update(owner.mNavigatorOrigin, nullptr);
                owner.mNavigator->wait(DetourNavigator::WaitConditionType::allJobsDone, nullptr);
            }
            if (mSharedParent)
                mNavigator = owner.mNavigator;
        }
        MWMechanics::PathFinder mPath;
        std::vector<DetourNavigator::ObjectTransform> mTransforms;
        std::map<uint64_t, size_t> mOrdinaryDoors;
        std::vector<ActorSceneDoor> mDoors;
        bool mAvoidanceEnabled = false;
        bool mSmoothMovement = false;
        bool mNormaliseRaceSpeed = false;
        bool mWaterNavigation = false;
        bool mIntrinsicFlying = false;
        bool mDynamicDestination = false;
        bool mEnchantedWeaponsAreMagical = false;
        bool mOnlyAppropriateAmmunitionBypassesResistance = false;
        bool mUncappedDamageFatigue = false;
        bool mClassicReflectedAbsorb = true;
        bool mAuthoredAi = false, mRoutineAnimationsBound = false;
        std::span<const ESM::AIPackage> mPackages;
        std::map<unsigned short, float> mIdleDurations;
        MWWorld::MovementDirectionFlags mSupportedMovement = MWWorld::MovementDirectionFlag_Forward;
        struct Routine
        {
            uint64_t package = 0, finished = 0, originsKnown = 0;
            std::array<osg::Vec3f, 32> origins{};
            MWMechanics::ObstacleCheck obstacle;
            uint64_t evasionFrames = 0;
            bool initialized = false, moving = false;
            osg::Vec3f origin{}, destination{};
            float remaining = 0, reaction = 0, idle = 0, stuck = 0;
            uint8_t activeIdle = 0; // Transient idle2..idle9 animation currently playing.
        };
        struct Travel
        {
            Routine routine;
            std::optional<ESM::AIWander> scriptedWander;
            osg::Vec3f destination;
            bool hasDestination = false;
            uint64_t door = 0;
            MWMechanics::DoorAvoidance avoidance;
            Misc::Rng::Generator random;
            float breath = -1.f;
            bool drowning = false;
            uint8_t jumpFlags = 0;
            float fallHeight = 0, landingFall = 0;
            uint64_t blockingDoor = 0; // Transient closed ordinary door detected ahead during pathing.
        } mTravel;
        // Derived cache only. A rejected candidate may warm it; every query
        // synchronizes it to its own complete angle image before using it.
        std::vector<ActorSceneDoor> mNavigationDoors;
        bool mNavigationValid = false;

        DetourNavigator::Flags navigationFlags() const
        { return mWaterNavigation && (mInteriorWater || mCells.front().is<ESM::ESM3ExteriorCellRefId>())
            ? DetourNavigator::Flags(DetourNavigator::Flag_walk | DetourNavigator::Flag_swim)
            : DetourNavigator::Flag_walk; }

        ~Impl()
        { if (mWaterObject && !mSharedParent) mWorld.removeCollisionObject(mWaterObject.get()); }

        float waterAt(const osg::Vec3f& position) const
        {
            if (mInteriorWater) return *mInteriorWater;
            const int x = int(std::floor(double(position.x()) / ESM::Land::REAL_SIZE));
            const int y = int(std::floor(double(position.y()) / ESM::Land::REAL_SIZE));
            const auto cell = mCellWater.find(ESM::RefId::esm3ExteriorCell(x, y));
            if (cell != mCellWater.end()) return cell->second;
            return -std::numeric_limits<float>::max();
        }

        MWPhysics::ActorFrameData movementFrame(const MWPhysics::ActorFrameData& frame,
            const ActorMovement& movement) const
        {
            const float water = waterAt(frame.mPosition);
            const float swimScale = mStore.get<ESM::GameSetting>().find("fSwimHeightScale")->mValue.getFloat();
            return {.mPosition = frame.mPosition, .mInertia = frame.mInertia,
                .mStandingOn = frame.mStandingOn, .mIsOnGround = frame.mIsOnGround,
                .mIsOnSlope = frame.mIsOnSlope, .mWalkingOnWater = frame.mWalkingOnWater,
                .mCollisionObject = frame.mCollisionObject,
                .mSwimLevel = water - frame.mHalfExtentsZ * 2.f * swimScale,
                .mSlowFall = movement.slowFall, .mRotation = frame.mRotation,
                .mMovement = frame.mMovement, .mLastStuckPosition = frame.mLastStuckPosition,
                .mWaterlevel = water, .mHalfExtentsZ = frame.mHalfExtentsZ,
                .mOldHeight = frame.mOldHeight, .mStuckFrames = frame.mStuckFrames,
                .mFlying = movement.levitating || mIntrinsicFlying, .mWasOnGround = frame.mIsOnGround,
                .mWaterCollision = movement.waterWalking && water > -1e30f, .mIsPlayer = frame.mIsPlayer};
        }

        float movementSpeed(const MWPhysics::ActorFrameData& frame, const ActorMovement& movement) const
        {
            if (mIntrinsicFlying) return movement.walkSpeed;
            if (movement.levitating) return movement.flySpeed;
            if (frame.mPosition.z() < frame.mSwimLevel) return movement.swimSpeed;
            return movement.walkSpeed;
        }

        void validateMovement(const ActorMovement& movement) const
        {
            const auto speed = [](float value) { return std::isfinite(value) && value >= 0.f && value <= 4096.f; };
            const auto fraction = [](float value) { return std::isfinite(value) && value >= 0.f && value <= 1.f; };
            if (movement.evasion && std::ranges::any_of(*movement.evasion,
                    [](float value) { return !std::isfinite(value) || std::abs(value) > 1.f; }))
                throw std::invalid_argument("Actor evasion axes outside bounds");
            if (movement.faceYaw && (!std::isfinite(*movement.faceYaw) || std::abs(*movement.faceYaw) > 6.283186f))
                throw std::invalid_argument("Actor face yaw outside bounds");
            if (!speed(movement.walkSpeed) || (movement.enabled && (!speed(movement.swimSpeed)
                    || !speed(movement.flySpeed) || !speed(movement.jumpSpeed)
                    || !fraction(movement.slowFall) || !fraction(movement.airControl)))
                || !std::isfinite(movement.xyScale) || movement.xyScale <= 0.f || movement.xyScale > 100.f)
                throw std::invalid_argument("Actor movement outside bounds");
        }

        void move(MWPhysics::ActorFrameData& frame, std::vector<uint64_t>& contacts,
            const osg::Vec3f& velocity, const ActorMovement& movement, Travel& travel)
        {
            const bool wasGrounded = frame.mIsOnGround;
            const float oldHeight = frame.mPosition.z();
            const bool swimming = frame.mPosition.z() < frame.mSwimLevel;
            const bool requested = movement.jumpRequested || MWMechanics::forceJumpRequested(
                travel.jumpFlags & 1, travel.jumpFlags & 2, velocity.x() != 0.f || velocity.y() != 0.f,
                wasGrounded, swimming, frame.mFlying);
            const auto input = movement.enabled ? MWMechanics::jumpMovement(velocity, movement.jumpSpeed,
                requested, wasGrounded, swimming, frame.mFlying, movement.sneaking, movement.airControl) : velocity;
            simulate(frame, contacts, {input.x() * movement.xyScale, input.y() * movement.xyScale, input.z()});
            if (!movement.enabled) return;
            // Stock MTPhysics resets fall height in water/flight/SlowFall; otherwise
            // descending physics contributes until CharacterController lands.
            if ((wasGrounded && frame.mIsOnGround) || frame.mFlying
                || frame.mPosition.z() < frame.mSwimLevel || frame.mSlowFall < 1.f)
                travel.fallHeight = 0.f;
            else if (frame.mPosition.z() < oldHeight) travel.fallHeight += oldHeight - frame.mPosition.z();
            if (!std::isfinite(travel.fallHeight) || travel.fallHeight > 1e7f)
                throw std::invalid_argument("Actor fall height outside bounds");
            if (!wasGrounded && frame.mIsOnGround)
            {
                travel.landingFall += travel.fallHeight;
                travel.fallHeight = 0.f;
            }
        }

        void updateBreath(const MWPhysics::ActorFrameData& frame, Travel& travel,
            const ActorMovement& movement) const
        {
            if (!movement.enabled) return;
            const float water = waterAt(frame.mPosition);
            const float swimScale = mStore.get<ESM::GameSetting>().find("fSwimHeightScale")->mValue.getFloat();
            const float hold = mStore.get<ESM::GameSetting>().find("fHoldBreathTime")->mValue.getFloat();
            if (!(swimScale > 0.f) || !(hold > 0.f))
                throw std::invalid_argument("Native breath settings outside bounds");
            const bool submerged = water > frame.mPosition.z() + 2.f * frame.mHalfExtentsZ / swimScale;
            const bool knockedOutUnderwater = movement.unconscious && water > frame.mPosition.z();
            const auto next = MWMechanics::advanceBreath(travel.breath, hold, 1.f / 60.f,
                submerged, knockedOutUnderwater, movement.waterBreathing);
            travel.breath = next.remaining;
            travel.drowning = next.drowning;
        }

        void syncInteriorNavigation(std::span<const ActorSceneDoor> doors)
        {
            if (!mAvoidanceEnabled || !mNavigator) return;
            if (mSharedParent && mNavigator == mSharedParent->mNavigator)
            {
                mSharedParent->syncInteriorNavigation(doors);
                return;
            }
            bool changed = !mNavigationValid || doors.size() != mNavigationDoors.size();
            if (!changed)
                for (size_t i = 0; i < doors.size(); ++i)
                    changed |= doors[i].mId != mNavigationDoors[i].mId || doors[i].mAngle != mNavigationDoors[i].mAngle;
            if (!changed) return;
            mNavigationValid = false;
            {
                auto guard = mNavigator->makeUpdateGuard();
                for (const auto& door : doors)
                {
                    const auto index = mOrdinaryDoors.at(door.mId);
                    auto transform = mTransforms[index];
                    transform.mPosition.rot[2] = door.mAngle;
                    const auto& body = *mBodies[index];
                    mNavigator->updateObject(bodyNavId(body.mId),
                        DetourNavigator::ObjectShapes(body.mResource, transform),
                        btTransform(Misc::Convert::toBullet(Misc::Convert::makeOsgQuat(transform.mPosition)),
                            Misc::Convert::toBullet(transform.mPosition.asVec3())), guard.get());
                }
                mNavigator->update(mNavigatorOriginValid ? mNavigatorOrigin : (mActor ? mActor->mPosition : osg::Vec3f{}),
                    guard.get());
            }
            mNavigator->wait(DetourNavigator::WaitConditionType::allJobsDone, nullptr);
            mNavigationDoors.assign(doors.begin(), doors.end());
            mNavigationValid = true;
        }

        void rebuildPath(MWMechanics::PathFinder& path, const osg::Vec3f& position, const Travel& travel,
            std::span<const ActorSceneDoor> doors)
        {
            path.clearPath();
            if (!travel.hasDestination) return;
            auto& navigator = acquireNavigator(position, travel.destination, doors);
            if (mAuthoredAi || travel.scriptedWander)
            {
                ESM::RefId cellId = mCells.front();
                if (cellId.is<ESM::ESM3ExteriorCellRefId>()) cellId = ESM::RefId::esm3ExteriorCell(
                    int(std::floor(position.x() / ESM::Land::REAL_SIZE)), int(std::floor(position.y() / ESM::Land::REAL_SIZE)));
                const auto& cell = *mReferences.getCell(cellId).getCell();
                const auto* grid = mStore.get<ESM::Pathgrid>().search(cell);
                std::optional<MWMechanics::PathgridGraph> graph;
                if (grid)
                {
                    validatePathgrid(*grid);
                    graph.emplace(*grid);
                }
                const auto converter = Misc::makeCoordinateConverter(cell);
                MWMechanics::PathfindingContext context{navigator, converter, true,
                    [&](const osg::Vec3f& from, const osg::Vec3f& to) {
                        struct Ray : btCollisionWorld::ClosestRayResultCallback
                        {
                            const Impl& scene;
                            Ray(const btVector3& a, const btVector3& b, const Impl& owner)
                                : ClosestRayResultCallback(a, b), scene(owner) {}
                            bool needsCollision(btBroadphaseProxy* proxy) const override
                            {
                                if (!ClosestRayResultCallback::needsCollision(proxy)) return false;
                                const auto* object = static_cast<const btCollisionObject*>(proxy->m_clientObject);
                                const auto& ids = scene.identities();
                                const auto id = ids.find(object);
                                return id == ids.end() || !scene.geometryOwner().mOrdinaryDoors.contains(id->second);
                            }
                        } ray(Misc::Convert::toBullet(from), Misc::Convert::toBullet(to), *this);
                        ray.m_collisionFilterGroup = MWPhysics::CollisionType_Actor;
                        ray.m_collisionFilterMask = MWPhysics::CollisionType_World;
                        mWorld.rayTest(ray.m_rayFromWorld, ray.m_rayToWorld, ray);
                        return !ray.hasHit();
                    }, {}};
                path.buildPath(position, travel.destination, graph ? *graph : MWMechanics::PathgridGraph::sEmpty,
                    mAgentBounds, navigationFlags(), {}, 0, MWMechanics::PathType::Full, context);
                if (path.getPathSize() > 2048) throw std::length_error("Actor stock path exceeds bound");
                if (std::ranges::any_of(path.getPath(), [&](const auto& point) { return !containsPoint(point); }))
                    path.clearPath();
                return;
            }
            std::vector<osg::Vec3f> points;
            const auto status = DetourNavigator::findPath(navigator, mAgentBounds, position,
                travel.destination, navigationFlags(),
                {}, 0, {}, std::back_inserter(points));
            if (points.size() > 2048) throw std::length_error("Interior path exceeds bound");
            // An obstructed destination remains pending, never a completed trip.
            if (status == DetourNavigator::Status::Success)
                for (const auto& point : points) path.addPointToPath(point);
        }

        void validateDoors(std::span<const ActorSceneDoor> doors) const
        {
            if (doors.size() != mDoors.size()) throw std::invalid_argument("Actor door domain mismatch: actor="
                + std::to_string(mActorId) + " received=" + std::to_string(doors.size())
                + " expected=" + std::to_string(mDoors.size()));
            for (size_t i = 0; i < doors.size(); ++i)
            {
                if (doors[i].mId != mDoors[i].mId) throw std::invalid_argument("Actor door identity mismatch");
                const auto& owner = geometryOwner();
                const auto closed = owner.mTransforms[owner.mOrdinaryDoors.at(doors[i].mId)].mPosition.rot[2];
                const auto opened = MWWorld::doorMotion(MWWorld::DoorState::Opening, closed, closed, 1).mTargetAngle;
                if (!std::isfinite(doors[i].mAngle) || doors[i].mAngle < closed || doors[i].mAngle > opened)
                    throw std::invalid_argument("Actor door angle outside authored swing");
                if (doors[i].mAvoid && !doors[i].mMoving)
                    throw std::invalid_argument("Idle door requested NPC avoidance");
            }
        }
        void applyDoors(std::span<const ActorSceneDoor> doors) noexcept
        {
            if (mSharedParent) { mSharedParent->applyDoors(doors); return; }
            for (const auto& door : doors)
            {
                const auto index = mOrdinaryDoors.find(door.mId)->second;
                auto position = mTransforms[index].mPosition;
                position.rot[2] = door.mAngle;
                auto* object = mBodies[index]->mObject.get();
                object->setWorldTransform(btTransform(Misc::Convert::toBullet(Misc::Convert::makeOsgQuat(position)),
                    Misc::Convert::toBullet(position.asVec3())));
                mWorld.updateSingleAabb(object);
            }
        }

        Impl(Loadout& loadout, std::span<const ESM::RefId> cells, uint64_t actor,
            const std::string& baseAnimation, const std::string& beastAnimation, Impl* sharedParent = nullptr,
            std::span<const DynamicActorBody> dynamic = {}, bool scenery = false, bool regions = false,
            const ActorGeometryDemand& demand = {})
            : mStore(loadout.store()), mAssets(acquireAssets(loadout, sharedParent)),
              mVfs(mAssets->mVfs), mResources(mAssets->mResources),
              mShapes(mAssets->mShapes), mReferences(mAssets->mReferences),
              mCollision(sharedParent ? sharedParent->mCollision : std::make_shared<Collision>()),
              mWorld(mCollision->world), mSharedParent(sharedParent), mActorId(actor),
              mBaseAnimation(baseAnimation), mBeastAnimation(beastAnimation)
        {
            if (cells.empty() || cells.size() > (regions ? MaxActorProcessingCells : 9) || (!actor && !scenery)
                || baseAnimation.empty() || baseAnimation.size() > 1024
                || beastAnimation.empty() || beastAnimation.size() > 1024
                || demand.activeCells.size() > MaxActiveProcessingCells)
                throw std::invalid_argument("Interior NPC binding outside bounds");
            mCells.assign(cells.begin(), cells.end());
            std::set<ESM::RefId> unique;
            const auto* anchor = cells.front().getIf<ESM::ESM3ExteriorCellRefId>();
            for (auto cell : cells)
            {
                const auto* exterior = cell.getIf<ESM::ESM3ExteriorCellRefId>();
                if (!unique.insert(cell).second || (anchor ? (!exterior
                    || (!regions && (std::abs(int64_t(exterior->getX()) - anchor->getX()) > 1
                        || std::abs(int64_t(exterior->getY()) - anchor->getY()) > 1))) : cells.size() != 1))
                    throw std::invalid_argument("Actor processing cells must fit one unique 3x3 neighborhood");
            }
            mExpandedExterior = anchor && std::ranges::any_of(cells, [&](auto cell) {
                const auto& exterior = *cell.template getIf<ESM::ESM3ExteriorCellRefId>();
                return std::abs(int64_t(exterior.getX()) - anchor->getX()) > 1
                    || std::abs(int64_t(exterior.getY()) - anchor->getY()) > 1;
            });
            mStreamedGeometry = sharedParent ? sharedParent->mStreamedGeometry : demand.filtered;
            const VFS::Path::Normalized base(baseAnimation), beast(beastAnimation);
            std::set<std::string> meshes;
            std::set<uint64_t> identities;
            size_t references = 0;
            ESM::RefId bodyCell;
            const auto addBody = [&](const MWWorld::Ptr& ptr, uint64_t id) {
                if (!ptr.getRefData().isEnabled() || ptr.getRefData().isDeletedByContentFile()
                    || Misc::ResourceHelpers::isHiddenMarker(ptr.getCellRef().getRefId())
                    || ptr.getClass().getScript(ptr) == ESM::RefId::stringRefId("CharGenDisable")) return true;
                if (++references > MaxBodies) throw std::length_error("Interior collision reference budget exceeded");
                const auto& cls = ptr.getClass();
                if (!identities.insert(id).second) throw std::invalid_argument("Duplicate collision placement across cells");
                const bool npc = ptr.getType() == ESM::NPC::sRecordId;
                const bool actorBody = npc || ptr.getType() == ESM::Creature::sRecordId;
                if (ptr.getType() == ESM::CreatureLevList::sRecordId)
                {
                    if (id == actor)
                        throw std::invalid_argument("Unresolved leveled actor in interior collision domain");
                    return true;
                }
                if (id == actor && (!actorBody || initialCorpse(ptr)
                    || (!cls.getScript(ptr).empty()
                        && !(npc && mStore.get<ESM::Script>().search(cls.getScript(ptr)))
                        && !(std::ranges::any_of(dynamic, [id](const auto& body) { return body.actor == id; })
                            && !stockActorSpawnDisease(cls.getScript(ptr), mStore).empty()))))
                    throw std::invalid_argument("Selected actor requires unsupported corpse/script services");
                if (actorBody && initialCorpse(ptr))
                    return true;
                const auto& position = ptr.getRefData().getPosition();
                float scale = ptr.getCellRef().getScale();
                if (actorBody && !npc)
                {
                    osg::Vec3f adjusted(scale, scale, scale);
                    cls.adjustScale(ptr, adjusted, false);
                    scale = adjusted.x();
                }
                validatePosition(position, scale);
                auto model = npc
                    ? VFS::Path::Normalized(MWClass::npcModel(*loadout.store().get<ESM::Race>().find(
                        ptr.get<ESM::NPC>()->mBase->mRace), base, beast))
                    : cls.getCorrectedModel(ptr);
                if (model.empty()) return true;
                if (actorBody) model = Misc::ResourceHelpers::correctActorModelPath(model, &mVfs);
                if (!mVfs.exists(model)) throw std::invalid_argument("Missing collision model: " + model.value());
                meshes.emplace(model.value());
                osg::ref_ptr<const Resource::BulletShape> actorShape;
                osg::ref_ptr<Resource::BulletShapeInstance> shape;
                if (actorBody)
                {
                    actorShape = mShapes->getShape(model);
                    if (!actorShape) return true;
                }
                else
                {
                    shape = mShapes->getInstance(model);
                    if (!shape) return true;
                    // Stock NPC collision uses the resource's fixed bounding hull,
                    // not its animated child shapes. Objects need CPU evaluation.
                    if (shape->isAnimated())
                        throw std::invalid_argument("Animated collision requires CPU evaluation: " + model.value());
                }
                auto body = std::make_unique<Body>(mWorld);
                body->mId = id;
                body->mCell = bodyCell;
                body->mResource = shape;
                const auto rotation = Misc::Convert::makeOsgQuat(position);
                if (actorBody)
                {
                    const auto extents = actorShape->mCollisionBox.mExtents;
                    if (!(extents.x() > 0 && extents.y() > 0 && extents.z() > 0)
                        || !std::isfinite(extents.length2()) || extents.length2() > 1e8f
                        || !std::isfinite(actorShape->mCollisionBox.mCenter.length2())
                        || actorShape->mCollisionBox.mCenter.length2() > 1e8f)
                        throw std::invalid_argument("NPC model has invalid collision bounds");
                    auto hull = MWPhysics::makeActorShape(extents, actorShape->mCollisionBox.mCenter,
                        DetourNavigator::CollisionShapeType::Cylinder);
                    body->mHull = std::move(hull.mShape);
                    body->mHull->setLocalScaling(btVector3(scale, scale, scale));
                    const auto hullRotation = hull.mRotationallyInvariant ? osg::Quat() : rotation;
                    const auto offset = hullRotation * (actorShape->mCollisionBox.mCenter * scale);
                    body->mObject = BulletHelpers::makeCollisionObject(body->mHull.get(),
                        Misc::Convert::toBullet(position.asVec3() + offset),
                        Misc::Convert::toBullet(hullRotation));
                    body->mObject->setCollisionFlags(btCollisionObject::CF_KINEMATIC_OBJECT);
                    body->mObject->setActivationState(DISABLE_DEACTIVATION);
                    float renderingHeight = 2.f * extents.z() * scale;
                    if (npc)
                    {
                        const auto& baseNpc = *ptr.get<ESM::NPC>()->mBase;
                        const auto& race = mStore.get<ESM::Race>().find(baseNpc.mRace)->mData;
                        renderingHeight *= baseNpc.isMale() ? race.mMaleHeight : race.mFemaleHeight;
                    }
                    if (!std::isfinite(renderingHeight) || renderingHeight <= 0.f)
                        throw std::invalid_argument("Invalid actor height for spell release");
                    const ActorMeta meta{
                        ptr.getCellRef().getRefId(),
                        npc ? std::span<const ESM::AIPackage>(ptr.get<ESM::NPC>()->mBase->mAiPackage.mList)
                            : std::span<const ESM::AIPackage>(ptr.get<ESM::Creature>()->mBase->mAiPackage.mList),
                        !npc && (ptr.get<ESM::Creature>()->mBase->mFlags & ESM::Creature::Flies) != 0,
                        actorShape->mCollisionBox.mCenter * scale,
                        !hull.mRotationallyInvariant,
                        {hull.mType, extents * scale},
                        position.asVec3(),
                        {position.rot[0], position.rot[2]},
                        extents.z() * scale, renderingHeight * Constants::TorsoHeight};
                    if (!mSharedParent) mActorMeta.emplace(id, meta);
                    if (id == actor)
                    {
                        mActorBase = meta.base;
                        mPackages = meta.packages;
                        mIntrinsicFlying = meta.intrinsicFlying;
                        mActorOffset = meta.offset;
                        mSpellBoltHeight = meta.spellBoltHeight;
                        mActorRotating = meta.rotating;
                        mAgentBounds = meta.agentBounds;
                        mActor = std::make_unique<MWPhysics::ActorFrameData>(MWPhysics::ActorFrameData{
                            .mPosition = meta.position,
                            .mCollisionObject = body->mObject.get(),
                            .mRotation = meta.rotation,
                            .mHalfExtentsZ = meta.halfExtentsZ,
                            .mIsPlayer = std::ranges::any_of(dynamic, [id](const auto& body) {
                                return body.actor == id && bool(body.playerBody);
                            }) });
                    }
                }
                else
                {
                    if (!shape->mCollisionShape) return true;
                    body->mResource->setLocalScaling(btVector3(scale, scale, scale));
                    body->mObject = BulletHelpers::makeCollisionObject(shape->mCollisionShape.get(),
                        Misc::Convert::toBullet(position.asVec3()), Misc::Convert::toBullet(rotation));
                }
                auto* object = body->mObject.get();
                if (actorBody && id != actor)
                {
                    mActorObstacles.emplace(id, object);
                }
                if (ptr.getType() == ESM::Door::sRecordId && !ptr.getCellRef().getTeleport())
                    mOrdinaryDoors.emplace(id, mBodies.size());
                mTransforms.push_back({position, scale});
                mBodies.push_back(std::move(body));
                if (!mSharedParent)
                {
                    mIdentities.emplace(object, id);
                    mWorld.addCollisionObject(object, actorBody ? MWPhysics::CollisionType_Actor : MWPhysics::CollisionType_World,
                        actorBody ? (MWPhysics::CollisionType_World | MWPhysics::CollisionType_HeightMap | MWPhysics::CollisionType_Actor) : MWPhysics::CollisionType_Actor);
                }
                return true;
            };

            const auto hashMeshes = [&](std::ostringstream& out) {
                for (const auto& mesh : meshes)
                {
                    auto cached = mAssets->mMeshHashes.find(mesh);
                    bool needsHash = (cached == mAssets->mMeshHashes.end());
                    std::optional<std::filesystem::path> looseFile;
                    uintmax_t looseSize = 0;
                    std::filesystem::file_time_type looseMtime{};
                    const bool checkLoose = (mAssets->mPersistentCache || mStreamedGeometry)
                        && !mAssets->mLooseMeshRoots.empty();
                    if (!needsHash && checkLoose)
                    {
                        for (const auto& dir : mAssets->mLooseMeshRoots)
                        {
                            const auto candidate = dir / mesh;
                            std::error_code ec;
                            if (std::filesystem::exists(candidate, ec) && !ec)
                            {
                                looseFile = candidate;
                                looseSize = std::filesystem::file_size(candidate, ec);
                                looseMtime = std::filesystem::last_write_time(candidate, ec);
                                break;
                            }
                        }
                        if (looseFile != cached->second.looseFile
                            || (looseFile && (looseSize != cached->second.size || looseMtime != cached->second.mtime)))
                            needsHash = true;
                    }
                    if (needsHash)
                    {
                        if (!looseFile && checkLoose)
                        {
                            for (const auto& dir : mAssets->mLooseMeshRoots)
                            {
                                const auto candidate = dir / mesh;
                                std::error_code ec;
                                if (std::filesystem::exists(candidate, ec) && !ec)
                                {
                                    looseFile = candidate;
                                    looseSize = std::filesystem::file_size(candidate, ec);
                                    looseMtime = std::filesystem::last_write_time(candidate, ec);
                                    break;
                                }
                            }
                        }
                        auto stream = mVfs.get(VFS::Path::toNormalized(mesh));
                        const auto freshHash = Files::getHash(mesh, *stream);
                        if (mStreamedGeometry && cached != mAssets->mMeshHashes.end()
                            && cached->second.digest != freshHash)
                            throw std::invalid_argument("Streamed collision resources changed after binding");
                        cached = mAssets->mMeshHashes.insert_or_assign(
                            mesh, SharedAssets::CachedMeshHash{freshHash, std::move(looseFile), looseSize, looseMtime}).first;
                    }
                    const auto& hash = cached->second.digest;
                    out << mesh.size() << ':' << mesh << ':' << hash[0] << ':' << hash[1] << '\n';
                }
            };

            if (mSharedParent)
            {
                if (mCells != mSharedParent->mCells)
                    throw std::invalid_argument("Shared actor region differs from parent domain");
                mCellWater = mSharedParent->mCellWater;
                mInteriorWater = mSharedParent->mInteriorWater;
                mLoadedGeometryCells = mSharedParent->mLoadedGeometryCells;
                mPinnedIds = mSharedParent->mPinnedIds;
                const auto metaIt = mSharedParent->mActorMeta.find(actor);
                if (metaIt != mSharedParent->mActorMeta.end())
                {
                    const auto& meta = metaIt->second;
                    mActorBase = meta.base;
                    mPackages = meta.packages;
                    mIntrinsicFlying = meta.intrinsicFlying;
                    mActorOffset = meta.offset;
                    mSpellBoltHeight = meta.spellBoltHeight;
                    mActorRotating = meta.rotating;
                    mAgentBounds = meta.agentBounds;
                    const auto obstacle = mSharedParent->mActorObstacles.find(actor);
                    if (obstacle == mSharedParent->mActorObstacles.end())
                        throw std::invalid_argument("Shared NPC collision body absent");
                    mActor = std::make_unique<MWPhysics::ActorFrameData>(MWPhysics::ActorFrameData{
                        .mPosition = meta.position,
                        .mCollisionObject = obstacle->second,
                        .mRotation = meta.rotation,
                        .mHalfExtentsZ = meta.halfExtentsZ,
                        .mIsPlayer = false });
                }
                else
                {
                    if (dynamic.size() > MaximumDynamicActors)
                        throw std::invalid_argument("Dynamic collision capacity exceeded");
                    const auto dynIt = std::ranges::find(dynamic, actor, &DynamicActorBody::actor);
                    if (dynIt == dynamic.end())
                        throw std::invalid_argument("Selected NPC absent from interior collision scene");
                    bodyCell = dynIt->cell;
                    MWWorld::ManualRef reference(mStore, dynIt->record);
                    auto ptr = reference.getPtr();
                    if (dynIt->playerBody)
                    {
                        if (ptr.getType() != ESM::NPC::sRecordId)
                            throw std::invalid_argument("Player collision requires an NPC body");
                        ptr.get<ESM::NPC>()->mBase = dynIt->playerBody.get();
                    }
                    ESM::Position position{};
                    std::copy(dynIt->position.begin(), dynIt->position.end(), position.pos);
                    position.rot[2] = dynIt->yaw;
                    ptr.getRefData().setPosition(position);
                    addBody(ptr, dynIt->actor);
                    if (!mActor) throw std::invalid_argument("Selected NPC absent from interior collision scene");
                    if (!mActor->mIsPlayer)
                        throw std::invalid_argument("Shared NPC collision body absent");
                    // The player child owns the hull; its lifetime is nested in
                    // the regional owner and ends before that collision world.
                    mWorld.addCollisionObject(mActor->mCollisionObject, MWPhysics::CollisionType_Actor,
                        MWPhysics::CollisionType_World | MWPhysics::CollisionType_HeightMap
                            | MWPhysics::CollisionType_Actor);
                    mSharedParent->mIdentities.emplace(mActor->mCollisionObject, actor);
                    mSharedParent->mActorObstacles.emplace(actor, mActor->mCollisionObject);
                }
                if (mInteriorWater || mCells.front().is<ESM::ESM3ExteriorCellRefId>())
                {
                    mWaterShape = mSharedParent->mWaterShape;
                    mWaterObject = mSharedParent->mWaterObject;
                    if (!mWaterObject) throw std::invalid_argument("Shared actor water domain differs");
                }
                std::ostringstream meshOut;
                hashMeshes(meshOut);
                std::ostringstream fingerprint;
                fingerprint << (mStreamedGeometry ? "native-interior-collision-streamed-1\n" : "native-interior-collision-1\n")
                    << loadout.contentFingerprint() << '\n'
                    << (anchor ? "exterior-neighborhood-1" : std::string(cells.front().getRefIdString())) << '\n' << actor << '\n';
                if (anchor) for (auto cell : cells) fingerprint << cell.serializeText() << '\n';
                if (!mStreamedGeometry) fingerprint << mSharedParent->mMeshFingerprint << meshOut.str();
                mFingerprint = fingerprint.str();
                return;
            }

            std::set<ESM::RefId> activeSet(demand.activeCells.begin(), demand.activeCells.end());
            std::set<uint64_t> pinnedSet(demand.pinnedIds.begin(), demand.pinnedIds.end());
            std::set<ESM::RefId> pinnedCellSet(demand.pinnedCells.begin(), demand.pinnedCells.end());
            std::set<ESM::RefId> actorCellSet;
            for (const auto& [actorId, actorCell] : demand.actorCells) actorCellSet.insert(actorCell);
            mLoadedGeometryCells = activeSet;
            mPinnedIds = pinnedSet;

            const auto addTerrain = [&](size_t cellIdx, const ESM::ESM3ExteriorCellRefId& exterior, float water) {
                auto terrain = std::make_unique<Terrain>(mWorld);
                terrain->cell = {exterior.getX(), exterior.getY()};
                terrain->water = water;
                if (!std::isfinite(terrain->water)) throw std::invalid_argument("Actor water level outside bounds");
                const auto* land = loadout.store().get<ESM::Land>().search(exterior.getX(), exterior.getY());
                const auto* data = land ? land->getLandData(ESM::Land::DATA_VHGT) : nullptr;
                if (data) *terrain->heights = data->mHeights;
                else terrain->heights->fill(ESM::Land::DEFAULT_HEIGHT);
                for (float value : *terrain->heights)
                    if (!std::isfinite(value) || std::abs(value) > 1e7f)
                        throw std::invalid_argument("Actor terrain height outside bounds");
                const auto [lo, hi] = std::minmax_element(terrain->heights->begin(), terrain->heights->end());
                terrain->minimum = *lo; terrain->maximum = *hi;
                // Stock HeightField parameters and diamond subdivision. The owned
                // buffer also supports Bullet builds using double precision.
                terrain->collisionHeights.assign(terrain->heights->begin(), terrain->heights->end());
                terrain->shape = std::make_unique<btHeightfieldTerrainShape>(ESM::Land::LAND_SIZE,
                    ESM::Land::LAND_SIZE, terrain->collisionHeights.data(), 1, *lo, *hi, 2,
                    sizeof(btScalar) == sizeof(float) ? PHY_FLOAT : PHY_DOUBLE, false);
                terrain->shape->setUseDiamondSubdivision(true);
                const float scale = float(ESM::Land::REAL_SIZE) / (ESM::Land::LAND_SIZE - 1);
                terrain->shape->setLocalScaling({scale, scale, 1});
                terrain->object = BulletHelpers::makeCollisionObject(terrain->shape.get(),
                    BulletHelpers::getHeightfieldShift(exterior.getX(), exterior.getY(), ESM::Land::REAL_SIZE, *lo, *hi),
                    btQuaternion::getIdentity());
                terrain->identity = cellIdx + 1;
                mIdentities.emplace(terrain->object.get(), terrain->identity);
                mWorld.addCollisionObject(terrain->object.get(), MWPhysics::CollisionType_HeightMap, MWPhysics::CollisionType_Actor);
                mTerrain.push_back(std::move(terrain));
            };

            for (size_t cellIdx = 0; cellIdx < cells.size(); ++cellIdx)
            {
                const auto cellId = cells[cellIdx];
                bodyCell = cellId;
                const auto* exterior = cellId.getIf<ESM::ESM3ExteriorCellRefId>();
                const bool active = !demand.filtered || activeSet.contains(cellId);
                const bool hasTerrainPin = demand.filtered && exterior && pinnedSet.contains(cellIdx + 1);
                const bool hasActor = !demand.filtered || demand.actorCells.empty() || actorCellSet.contains(cellId);
                const bool hasPinCell = demand.filtered && pinnedCellSet.contains(cellId);
                if (demand.filtered && !active && !hasActor && !hasPinCell)
                {
                    const auto* esmCell = mStore.get<ESM::Cell>().search(cellId);
                    const float water = esmCell ? esmCell->mWater : 0.f;
                    mCellWater.emplace(cellId, water);
                    if (!exterior && esmCell && esmCell->hasWater())
                    {
                        if (!std::isfinite(water)) throw std::invalid_argument("Actor water level outside bounds");
                        mInteriorWater = water;
                    }
                    if (hasTerrainPin) addTerrain(cellIdx, *exterior, water);
                    continue;
                }
                auto& cell = mReferences.getCell(cellId);
                mCellWater.emplace(cellId, cell.getWaterLevel());
                if (!cell.isExterior() && cell.getCell()->hasWater())
                {
                    const float level = cell.getWaterLevel();
                    if (!std::isfinite(level)) throw std::invalid_argument("Actor water level outside bounds");
                    mInteriorWater = level;
                }
                cell.forEach([&](const MWWorld::Ptr& ptr) {
                    const auto id = MWWorld::placedRefId(ptr.getCellRef().getRefNum(), loadout.options().mContent);
                    if (!id) throw std::invalid_argument("Collision reference identity invalid");
                    if (!active)
                    {
                        const bool isActor = ptr.getType() == ESM::NPC::sRecordId
                            || ptr.getType() == ESM::Creature::sRecordId;
                        if (!isActor && !pinnedSet.contains(*id)) return true;
                    }
                    return addBody(ptr, *id);
                });
                if (exterior && (active || hasTerrainPin))
                    addTerrain(cellIdx, *exterior, cell.getWaterLevel());
            }
            if (dynamic.size() > MaximumDynamicActors) throw std::invalid_argument("Dynamic collision capacity exceeded");
            for (const auto& value : dynamic)
            {
                bodyCell = value.cell;
                MWWorld::ManualRef reference(mStore, value.record);
                auto ptr = reference.getPtr();
                if (value.playerBody)
                {
                    if (ptr.getType() != ESM::NPC::sRecordId)
                        throw std::invalid_argument("Player collision requires an NPC body");
                    ptr.get<ESM::NPC>()->mBase = value.playerBody.get();
                }
                ESM::Position position{};
                std::copy(value.position.begin(), value.position.end(), position.pos);
                position.rot[2] = value.yaw;
                ptr.getRefData().setPosition(position);
                addBody(ptr, value.actor);
            }
            if (actor && !mActor) throw std::invalid_argument("Selected NPC absent from interior collision scene");
            if (mInteriorWater || mCells.front().is<ESM::ESM3ExteriorCellRefId>())
            {
                mWaterShape = std::make_shared<btStaticPlaneShape>(btVector3(0, 0, 1), 0);
                mWaterObject = std::make_shared<btCollisionObject>();
                mWaterObject->setCollisionShape(mWaterShape.get());
                mWorld.addCollisionObject(mWaterObject.get(), MWPhysics::CollisionType_Water,
                    MWPhysics::CollisionType_Actor);
            }
            std::ostringstream meshOut;
            hashMeshes(meshOut);
            mMeshFingerprint = meshOut.str();
            std::ostringstream fingerprint;
            fingerprint << (mStreamedGeometry ? "native-interior-collision-streamed-1\n" : "native-interior-collision-1\n")
                << loadout.contentFingerprint() << '\n'
                << (anchor ? "exterior-neighborhood-1" : std::string(cells.front().getRefIdString())) << '\n' << actor << '\n';
            if (anchor) for (auto cell : cells) fingerprint << cell.serializeText() << '\n';
            if (!mStreamedGeometry) fingerprint << mMeshFingerprint;
            mFingerprint = fingerprint.str();
        }

        void simulate(MWPhysics::ActorFrameData& frame, std::vector<uint64_t>& contacts,
            const std::array<float,3>& velocity)
        {
            for (float value : velocity) if (!std::isfinite(value) || std::abs(value)>4096)
                throw std::invalid_argument("Interior NPC velocity outside bounds");
            frame.mMovement = {velocity[0],velocity[1],velocity[2]};
            Contacts effects(identities());
            struct RestoreTransform
            {
                btCollisionObject& object;
                btTransform transform;
                btCollisionWorld& world;
                btCollisionObject* water;
                btTransform waterTransform;
                int mask;
                ~RestoreTransform()
                {
                    object.setWorldTransform(transform);
                    world.updateSingleAabb(&object);
                    object.getBroadphaseHandle()->m_collisionFilterMask = mask;
                    if (water) { water->setWorldTransform(waterTransform); world.updateSingleAabb(water); }
                }
            } restore{*frame.mCollisionObject, frame.mCollisionObject->getWorldTransform(), mWorld,
                mWaterObject.get(), mWaterObject ? mWaterObject->getWorldTransform() : btTransform::getIdentity(),
                frame.mCollisionObject->getBroadphaseHandle()->m_collisionFilterMask};
            if (mWaterObject && frame.mWaterlevel > -1e30f)
            {
                auto transform = mWaterObject->getWorldTransform();
                transform.setOrigin(btVector3(0, 0, frame.mWaterlevel));
                mWaterObject->setWorldTransform(transform);
                mWorld.updateSingleAabb(mWaterObject.get());
            }
            if (frame.mWaterCollision)
                frame.mCollisionObject->getBroadphaseHandle()->m_collisionFilterMask |= MWPhysics::CollisionType_Water;
            struct RestoreActor
            {
                btCollisionWorld& world;
                btCollisionObject* body;
                btTransform transform;
                ~RestoreActor() { body->setWorldTransform(transform); world.updateSingleAabb(body); }
            } restoreActor{mWorld, frame.mCollisionObject, frame.mCollisionObject->getWorldTransform()};
            frame.mCollisionObject->setWorldTransform(actorTransform(frame));
            mWorld.updateSingleAabb(frame.mCollisionObject);
            MWPhysics::MovementSolver::unstuck(frame, &mWorld);
            MWPhysics::MovementSolver::move(frame, 1.f/60.f, &mWorld, {}, effects);
            if (!std::isfinite(frame.mPosition.length2()) || frame.mPosition.length2()>3e14f)
                throw std::runtime_error("Interior NPC solver output outside bounds");
            contacts.swap(effects.mObjects);
        }
        void navigate(MWPhysics::ActorFrameData& frame, MWMechanics::PathFinder& path,
            std::vector<uint64_t>& contacts, float speed, const ActorMovement& movement, Travel& travel)
        {
            if (!mNavigationConfigured || !std::isfinite(speed) || speed<0 || speed>4096)
                throw std::invalid_argument("Interior navigation speed outside bounds");
            path.updateWaypoints(frame.mPosition, 8, 8);
            if (path.isPathConstructed()) frame.mRotation.y()=path.getZAngleToNext(frame.mPosition.x(), frame.mPosition.y());
            osg::Vec3f direction(0, path.isPathConstructed() ? 1.f : 0.f, 0);
            if (movement.evasion && path.isPathConstructed())
            {
                direction = {(*movement.evasion)[0], (*movement.evasion)[1], 0};
                if (direction.length2() > 1) direction.normalize();
            }
            else if (movement.crowdAvoidance && path.isPathConstructed())
            {
                direction.x() += (*movement.crowdAvoidance)[0];
                direction.y() += (*movement.crowdAvoidance)[1];
                if (direction.length2() > 1) direction.normalize();
            }
            move(frame, contacts, direction * speed, movement, travel);
        }
        btTransform actorTransform(const MWPhysics::ActorFrameData& frame) const noexcept
        {
            const osg::Quat rotation = mActorRotating ? osg::Quat(frame.mRotation.y(), osg::Vec3f(0, 0, -1)) : osg::Quat();
            return btTransform(Misc::Convert::toBullet(rotation), Misc::Convert::toBullet(frame.mPosition + rotation * mActorOffset));
        }
        void updateTransform() noexcept
        {
            auto transform=actorTransform(*mActor);
            mActor->mCollisionObject->setWorldTransform(transform);
            if (mActor->mCollisionObject->getBroadphaseHandle())
                mWorld.updateSingleAabb(mActor->mCollisionObject);
        }
        std::vector<char> encode(const MWPhysics::ActorFrameData& frame,
            const MWMechanics::PathFinder& path, const std::vector<uint64_t>& contacts, const Travel& travel) const;

        void advance(MWPhysics::ActorFrameData& frame, MWMechanics::PathFinder& path,
            std::vector<uint64_t>& contacts, Travel& travel, const ActorMovement& movement,
            std::span<const ActorSceneDoor> doors)
        {
            if (movement.faceYaw)
            {
                const float turnSpeed = movement.enabled ? movementSpeed(frame, movement) : movement.walkSpeed;
                const auto turn = MWMechanics::smoothTurnStep(frame.mRotation.y(), *movement.faceYaw,
                    turnSpeed, 1.f / 60, mSmoothMovement, osg::DegreesToRadians(3.f));
                frame.mRotation.y() = static_cast<float>(Misc::normalizeAngle(frame.mRotation.y() + turn.mRotation));
                move(frame, contacts, {0, 0, 0}, movement, travel);
                updateBreath(frame, travel, movement);
                return;
            }
            const float speed = movement.enabled ? movementSpeed(frame, movement) : movement.walkSpeed;
            if (movement.enabled && movement.breatheUp && !movement.unconscious && !movement.waterBreathing
                && movement.swimSpeed > 0.f && frame.mPosition.z() < frame.mSwimLevel)
            {
                const float hold = mStore.get<ESM::GameSetting>().find("fHoldBreathTime")->mValue.getFloat();
                if (hold > 0.f && travel.breath >= 0.f && travel.breath < hold * 0.5f)
                {
                    // Stock AiBreathe: actively swim toward the surface before suffocation.
                    frame.mRotation.x() = -osg::PI_2f * 0.8f;
                    move(frame, contacts, {0, movement.swimSpeed * 0.5f, movement.swimSpeed}, movement, travel);
                    updateBreath(frame, travel, movement);
                    return;
                }
            }
            if (frame.mFlying && travel.hasDestination)
            {
                // Reuse the stock route around floor-level obstructions when
                // available. Elevated destinations can still fly directly.
                path.updateWaypoints(frame.mPosition, 8, 8);
                MWPhysics::ActorTracer tracer;
                const auto offset = Misc::Convert::toOsg(actorTransform(frame).getOrigin()) - frame.mPosition;
                tracer.doTrace(frame.mCollisionObject, frame.mPosition + offset,
                    travel.destination + offset, &mWorld);
                const bool routed = path.isPathConstructed() && tracer.mFraction < 1.f;
                const auto delta = travel.destination - frame.mPosition;
                const float horizontal = std::sqrt(delta.x()*delta.x() + delta.y()*delta.y());
                frame.mRotation.y() = routed ? path.getZAngleToNext(frame.mPosition.x(), frame.mPosition.y())
                    : std::atan2(delta.x(), delta.y());
                frame.mRotation.x() = routed ? path.getXAngleToNext(frame.mPosition.x(), frame.mPosition.y(), frame.mPosition.z())
                    : -std::atan2(delta.z(), horizontal);
                move(frame, contacts, {0, delta.length2() > 64.f ? speed : 0.f, 0}, movement, travel);
                updateBreath(frame, travel, movement);
                return;
            }
            if (travel.door)
            {
                const auto door = std::ranges::find(doors, travel.door, &ActorSceneDoor::mId);
                const auto& owner = geometryOwner();
                const auto angle = travel.avoidance.update(frame.mPosition,
                    owner.mTransforms[owner.mOrdinaryDoors.at(travel.door)].mPosition.asVec3(),
                    door != doors.end() && door->mMoving, 1.f / 60, travel.random);
                if (angle)
                {
                    const auto turn = MWMechanics::smoothTurnStep(frame.mRotation.y(), *angle, speed,
                        1.f / 60, mSmoothMovement, osg::DegreesToRadians(5.f));
                    frame.mRotation.y() += turn.mRotation;
                    move(frame, contacts, {0, turn.mComplete ? speed : 0, 0}, movement, travel);
                    updateBreath(frame, travel, movement);
                    return;
                }
                travel.door = 0;
                travel.avoidance = {};
                rebuildPath(path, frame.mPosition, travel, doors);
            }
            navigate(frame, path, contacts, speed, movement, travel);
            updateBreath(frame, travel, movement);
        }

        std::optional<std::array<float, 3>> routineDestination(const MWPhysics::ActorFrameData& frame,
            MWMechanics::PathFinder& path, Travel& travel, float timeScale, ActorMovement& controls,
            std::span<const ESM::AIPackage> packages, std::span<const ActorSceneDoor> doors)
        {
            auto& r = travel.routine;
            constexpr float dt = 1.f / 30;
            const float speed = controls.walkSpeed;
            const auto point = [](const osg::Vec3f& p) { return std::array{p.x(), p.y(), p.z()}; };
            if (r.package == packages.size()) return {};
            if (r.package > packages.size()) throw std::invalid_argument("Actor AI package index exceeds content");
            const auto& package = packages[r.package];
            if (package.mType != ESM::AI_Wander && package.mType != ESM::AI_Travel)
                return {};
            const bool wander = package.mType == ESM::AI_Wander;
            if (wander && package.mWander.mTimeOfDay > 0 && controls.gameHour < float(package.mWander.mTimeOfDay))
            {
                r.activeIdle = 0;
                return {};
            }
            if (!r.initialized)
            {
                r.initialized = true;
                const auto bit = uint64_t(1) << r.package;
                if (!(r.originsKnown & bit)) { r.origins[r.package] = frame.mPosition; r.originsKnown |= bit; }
                r.origin = r.origins[r.package];
                r.remaining = wander ? package.mWander.mDuration : 0;
                r.reaction = r.stuck = 0; r.idle = wander ? 0 : 2;
                r.moving = !wander;
                if (!wander) r.destination = {package.mTravel.mX, package.mTravel.mY, package.mTravel.mZ};
            }
            const auto finish = [&] {
                const bool repeat = wander ? package.mWander.mShouldRepeat != 0 : package.mTravel.mShouldRepeat != 0;
                if (!repeat) r.finished |= uint64_t(1) << r.package;
                const auto prior = r.package;
                do { r.package = (r.package + 1) % packages.size(); }
                while (r.package != prior && (r.finished & (uint64_t(1) << r.package)));
                if (r.finished & (uint64_t(1) << r.package)) r.package = packages.size();
                r.initialized = r.moving = false; r.obstacle.clear(); r.evasionFrames = 0;
            };
            const auto evade = [&] {
                if (travel.hasDestination && travel.destination == r.destination && path.isPathConstructed())
                {
                    r.obstacle.update(frame.mPosition, path.getPath().front(), speed, dt, mSupportedMovement);
                    if (r.obstacle.isEvading())
                    {
                        r.evasionFrames = std::min<uint64_t>(10, r.evasionFrames + 2);
                        MWMechanics::Movement avoidance;
                        r.obstacle.takeEvasiveAction(avoidance);
                        controls.evasion = std::array{avoidance.mPosition[0], avoidance.mPosition[1]};
                    }
                }
            };
            if (wander && package.mWander.mDuration)
            {
                r.remaining = std::max(0.f, MWMechanics::remainingWanderDuration(r.remaining, dt, timeScale));
                if (r.remaining == 0) { finish(); return {}; }
            }
            if (!wander)
            {
                if ((frame.mPosition - r.destination).length2() > 7168.f * 7168.f) return {};
                const bool reached = travel.hasDestination && travel.destination == r.destination && path.checkPathCompleted();
                if (MWMechanics::AiTravel::destinationReached(frame.mPosition, r.destination, frame.mHalfExtentsZ,
                        speed, dt, reached, r.idle)) { finish(); return {}; }
                evade();
                return point(r.destination);
            }
            if (r.moving)
            {
                constexpr float tolerance = 64.f;
                const bool ownPath = travel.hasDestination && travel.destination == r.destination;
                // Authored pathgrid Z can sit above the projected navmesh. Stock
                // AiWander also completes when its path is exhausted; comparing
                // only the raw marker would strand a grounded actor forever.
                const auto target = ownPath && path.isPathConstructed() ? path.getPath().back() : r.destination;
                if ((ownPath && path.checkPathCompleted())
                    || (frame.mPosition - target).length2() <= tolerance * tolerance)
                {
                    r.moving = false; r.stuck = 0; r.obstacle.clear(); r.evasionFrames = 0; r.activeIdle = 0;
                }
                else
                {
                    r.stuck = (frame.mStuckFrames || (ownPath && !path.isPathConstructed()))
                        ? std::min(10.f, r.stuck + dt) : 0.f;
                    evade();
                    if (r.stuck < 10.f && r.evasionFrames < 10) { r.activeIdle = 0; return point(r.destination); }
                    r.moving = false; r.stuck = 0; r.obstacle.clear(); r.evasionFrames = 0; r.activeIdle = 0;
                    controls.evasion.reset();
                }
            }
            r.idle = std::max(0.f, r.idle - dt);
            if (r.idle <= 0.f) r.activeIdle = 0;
            r.reaction = std::max(0.f, r.reaction - dt);
            if (r.idle > 0 || r.reaction > 0) return {};
            r.reaction = .25f;
            const auto& data = package.mWander;
            const auto idle = MWMechanics::randomWanderIdle(data.mIdle,
                mStore.get<ESM::GameSetting>().find("fIdleChanceMultiplier")->mValue.getFloat(), travel.random);
            if (idle)
            {
                const auto duration = mIdleDurations.find(idle);
                if (duration != mIdleDurations.end())
                {
                    r.idle = duration->second;
                    r.activeIdle = (idle >= 2 && idle <= 9) ? static_cast<uint8_t>(idle) : 0;
                    return {};
                }
            }
            if (!data.mDistance) return {};
            std::vector<osg::Vec3f> points;
            ESM::RefId cellId = mCells.front();
            if (cellId.is<ESM::ESM3ExteriorCellRefId>()) cellId = ESM::RefId::esm3ExteriorCell(
                int(std::floor(r.origin.x() / ESM::Land::REAL_SIZE)), int(std::floor(r.origin.y() / ESM::Land::REAL_SIZE)));
            const auto& cell = *mReferences.getCell(cellId).getCell();
            const auto* grid = mStore.get<ESM::Pathgrid>().search(cell);
            if (grid)
            {
                validatePathgrid(*grid);
                points = MWMechanics::wanderAllowedPositions(*grid, MWMechanics::PathgridGraph(*grid),
                    Misc::makeCoordinateConverter(cell), r.origin, data.mDistance);
                std::erase_if(points, [&](const auto& p) { return (p - frame.mPosition).length2() < 64.f * 64.f; });
            }
            // The stock fallback tries manual wandering only on a reaction roll.
            if (points.empty() && !MWMechanics::tryManualWander(mIntrinsicFlying, travel.random)) return {};
            for (int attempt = 0; attempt < 10; ++attempt)
            {
                const auto candidate = points.empty()
                    ? MWMechanics::randomWanderDestination(acquireNavigator(frame.mPosition, std::nullopt, doors),
                        mAgentBounds, navigationFlags(),
                        r.origin, frame.mPosition, data.mDistance, mIntrinsicFlying, travel.random)
                    : std::optional(points[Misc::Rng::rollDice(points.size(), travel.random)]);
                if (!candidate || !containsPoint(*candidate) || (*candidate - frame.mPosition).length2() < 64.f * 64.f) continue;
                if (!mIntrinsicFlying && candidate->z() < waterAt(*candidate)) continue;
                auto probe = travel; probe.hasDestination = true; probe.destination = *candidate;
                MWMechanics::PathFinder proposed;
                rebuildPath(proposed, frame.mPosition, probe, doors);
                if (!proposed.isPathConstructed()) continue;
                r.destination = *candidate; r.moving = true; r.obstacle.clear(); r.evasionFrames = 0;
                path = std::move(proposed);
                travel.hasDestination = true; travel.destination = *candidate;
                return point(*candidate);
            }
            return {};
        }

        bool containsPoint(const osg::Vec3f& position) const
        {
            if (!std::isfinite(position.length2())) return false;
            if (!mCells.front().is<ESM::ESM3ExteriorCellRefId>()) return std::abs(position.x()) <= 1e7f
                && std::abs(position.y()) <= 1e7f && std::abs(position.z()) <= 1e7f;
            return std::ranges::find(mCells, ESM::RefId::esm3ExteriorCell(
                int(std::floor(position.x() / ESM::Land::REAL_SIZE)), int(std::floor(position.y() / ESM::Land::REAL_SIZE)))) != mCells.end();
        }

        ActorSceneSnapshot snapshot() const
        {
            return {mActorId, {mActor->mPosition.x(), mActor->mPosition.y(), mActor->mPosition.z()},
                mActor->mIsOnGround, mContacts, mActor->mRotation.y(), mTravel.drowning, mTravel.jumpFlags, 0,
                {mActor->mInertia.x(), mActor->mInertia.y(), mActor->mInertia.z()},
                {mActor->mLastStuckPosition.x(), mActor->mLastStuckPosition.y(), mActor->mLastStuckPosition.z()},
                mTravel.fallHeight, mTravel.breath, mActor->mStuckFrames, mActor->mIsOnSlope, mActor->mWalkingOnWater,
                0.f, mTravel.routine.activeIdle, mTravel.blockingDoor};
        }
    };

    struct InteriorActorScene::Dormant
    {
        ActorSceneSnapshot snapshot;
        std::array<float, 4> transform;
        std::string fingerprint;
        std::vector<char> image;
        std::vector<ActorSceneDoor> doors;
        bool arrived;
        std::vector<uint64_t> pinnedIds;
        std::vector<ESM::RefId> pinnedCells;
    };

    InteriorActorScene::InteriorActorScene(Loadout& loadout, const std::string& cell, uint64_t actor,
        const std::string& baseAnimation, const std::string& beastAnimation)
        : InteriorActorScene(loadout, std::array{interiorCell(cell)}, actor, baseAnimation, beastAnimation) {}
    InteriorActorScene::InteriorActorScene(Loadout& loadout, std::span<const ESM::RefId> cells, uint64_t actor,
        const std::string& baseAnimation, const std::string& beastAnimation, uint64_t neighbor)
        : InteriorActorScene(loadout, cells, actor, baseAnimation, beastAnimation,
            neighbor ? std::span<const uint64_t>(&neighbor, 1) : std::span<const uint64_t>{}, nullptr) {}
    InteriorActorScene::InteriorActorScene(Loadout& loadout, std::span<const ESM::RefId> cells, uint64_t actor,
        const std::string& baseAnimation, const std::string& beastAnimation,
        std::span<const uint64_t> neighbors)
        : InteriorActorScene(loadout, cells, actor, baseAnimation, beastAnimation, neighbors, nullptr) {}
    InteriorActorScene::InteriorActorScene(Loadout& loadout, std::span<const ESM::RefId> cells, uint64_t actor,
        const std::string& baseAnimation, const std::string& beastAnimation,
        std::span<const uint64_t> neighbors, Impl* sharedParent, std::span<const DynamicActorBody> dynamic,
        bool scenery, bool regions, const ActorGeometryDemand& demand)
        : mImpl(std::make_unique<Impl>(loadout, cells, actor, baseAnimation, beastAnimation, sharedParent, dynamic, scenery, regions, demand))
    {
        if (actor)
        {
            const auto pos = snapshot().mPosition;
            bool ok = contains(pos);
            if (!ok && regions && mImpl->mCells.front().is<ESM::ESM3ExteriorCellRefId>())
            {
                // Multi-domain exterior scenes enable water navigation immediately after
                // construction; underwater spawns (e.g. slaughterfish in lakes/rivers) are valid
                // as long as their horizontal cell is inside the processing neighborhood.
                const auto cx = std::floor(double(pos[0]) / ESM::Land::REAL_SIZE);
                const auto cy = std::floor(double(pos[1]) / ESM::Land::REAL_SIZE);
                ok = std::ranges::any_of(mImpl->mCells, [&](const auto& cell) {
                    const auto* exterior = cell.template getIf<ESM::ESM3ExteriorCellRefId>();
                    return exterior && cx == exterior->getX() && cy == exterior->getY();
                });
            }
            if (!ok)
                throw std::invalid_argument("Actor start outside processing neighborhood: actor="
                    + std::to_string(actor) + " pos=(" + std::to_string(pos[0]) + ","
                    + std::to_string(pos[1]) + "," + std::to_string(pos[2]) + ")");
        }
        if (!neighbors.empty())
        {
            if (neighbors.size() > MaximumActors - 1 || !neighbors.front()
                || std::ranges::find(neighbors, actor) != neighbors.end()
                || std::ranges::find(neighbors.begin() + 1, neighbors.end(), neighbors.front()) != neighbors.end())
                throw std::invalid_argument("Neighbor actor placements invalid");
            mNeighbor.reset(new InteriorActorScene(loadout, cells, neighbors.front(),
                baseAnimation, beastAnimation, neighbors.subspan(1), sharedParent ? sharedParent : mImpl.get(), dynamic,
                false, regions, demand));
            mNeighbor->mImpl->mDynamicDestination = true;
        }
    }
    InteriorActorScene::InteriorActorScene(Loadout& loadout, std::span<const ESM::RefId> cells, uint64_t actor,
        const std::string& baseAnimation, const std::string& beastAnimation,
        std::span<const uint64_t> neighbors, std::span<const DynamicActorBody> dynamic)
        : InteriorActorScene(loadout, cells, actor, baseAnimation, beastAnimation, neighbors, nullptr, dynamic) {}

    InteriorActorScene::InteriorActorScene(Loadout& loadout,
        const std::vector<std::pair<uint64_t, std::vector<ESM::RefId>>>& actors,
        const std::string& baseAnimation, const std::string& beastAnimation,
        std::span<const DynamicActorBody> dynamic, std::span<const ESM::RefId> allCells,
        const ActorGeometryDemand& demand)
    {
        if (actors.empty() || actors.size() > MaximumActors)
            throw std::invalid_argument("Actor processing domain capacity exceeded");
        if (demand.activeCells.size() > MaxActiveProcessingCells)
            throw std::invalid_argument("Active geometry cell capacity exceeded");
        std::set<uint64_t> identities;
        std::vector<ESM::RefId> boundCells;
        std::set<ESM::RefId> boundCellSet;
        const auto addCell = [&](ESM::RefId cell) {
            if (!boundCellSet.insert(cell).second) return;
            if (boundCells.size() == MaxActorProcessingCells)
                throw std::invalid_argument("Actor processing cell capacity exceeded");
            boundCells.push_back(cell);
        };
        if (allCells.size() > MaxActorProcessingCells)
            throw std::invalid_argument("Actor processing cell capacity exceeded");
        for (const auto& [id, cells] : actors)
        {
            if (!id || !identities.insert(id).second || cells.empty() || cells.size() > MaxActorProcessingCells
                || std::set<ESM::RefId>(cells.begin(), cells.end()).size() != cells.size())
                throw std::invalid_argument("Actor processing identity/domain invalid");
            for (auto cell : cells) addCell(cell);
        }
        if (std::set<ESM::RefId>(allCells.begin(), allCells.end()).size() != allCells.size())
            throw std::invalid_argument("Duplicate bound processing cell");
        for (auto cell : allCells) addCell(cell);
        const auto regions = actorProcessingRegions(boundCells);
        std::map<ESM::RefId, size_t> cellToRegion;
        for (size_t r = 0; r < regions.size(); ++r)
            for (auto cell : regions[r]) cellToRegion.emplace(cell, r);
        std::vector<size_t> actorRegions;
        actorRegions.reserve(actors.size());
        for (const auto& [id, cells] : actors)
        {
            const size_t regionIndex = cellToRegion.at(cells.front());
            if (!std::ranges::all_of(cells, [&](auto cell) { return cellToRegion.at(cell) == regionIndex; }))
                throw std::invalid_argument("Actor domain spans separate processing regions");
            actorRegions.push_back(regionIndex);
        }
        std::vector<ActorGeometryDemand> regionDemands(regions.size());
        if (demand.filtered)
        {
            for (auto& rd : regionDemands)
            {
                rd.filtered = true;
                rd.pinnedIds = demand.pinnedIds;
            }
            for (auto cell : demand.activeCells)
                if (const auto found = cellToRegion.find(cell); found != cellToRegion.end())
                    regionDemands[found->second].activeCells.push_back(cell);
            for (auto cell : demand.pinnedCells)
                if (const auto found = cellToRegion.find(cell); found != cellToRegion.end())
                    regionDemands[found->second].pinnedCells.push_back(cell);
            for (const auto& [actorId, actorCell] : demand.actorCells)
                if (const auto found = cellToRegion.find(actorCell); found != cellToRegion.end())
                    regionDemands[found->second].actorCells.emplace(actorId, actorCell);
        }
        std::vector<Impl*> parents(regions.size(), nullptr);
        std::vector<bool> regionHasActor(regions.size(), false);
        InteriorActorScene* previous = nullptr;
        for (size_t i = 0; i < actors.size(); ++i)
        {
            const auto id = actors[i].first;
            const size_t rIdx = actorRegions[i];
            regionHasActor[rIdx] = true;
            const auto& cells = regions[rIdx];
            std::vector<DynamicActorBody> bodies;
            for (const auto& body : dynamic)
                if (const auto found = cellToRegion.find(body.cell); found != cellToRegion.end() && found->second == rIdx)
                    bodies.push_back(body);
            auto next = std::unique_ptr<InteriorActorScene>(new InteriorActorScene(loadout, cells, id,
                baseAnimation, beastAnimation, {}, parents[rIdx], bodies, false, true, regionDemands[rIdx]));
            next->mImpl->mMultipleDomains = true;
            next->mImpl->mDynamicDestination = previous != nullptr;
            if (!parents[rIdx]) parents[rIdx] = next->mImpl.get();
            if (!previous) { mImpl.swap(next->mImpl); previous = this; }
            else { previous->mNeighbor = std::move(next); previous = previous->mNeighbor.get(); }
        }
        for (size_t i = 0; i < regions.size(); ++i)
        {
            if (regionHasActor[i]) continue;
            auto scenery = std::unique_ptr<InteriorActorScene>(new InteriorActorScene(loadout,
                regions[i], 0, baseAnimation, beastAnimation, {}, nullptr, {}, true, true, regionDemands[i]));
            scenery->mImpl->mMultipleDomains = true;
            mImpl->mFingerprint += scenery->fingerprint();
            mScenery.push_back(std::move(scenery));
        }
        if (demand.filtered)
            mGeometryDemand.assign(demand.activeCells.begin(), demand.activeCells.end());
    }

    const InteriorActorScene& InteriorActorScene::forActor(uint64_t actor) const
    {
        for (auto* scene = this; scene; scene = scene->mNeighbor.get())
            if (scene->actorId() == actor) return *scene;
        throw std::invalid_argument("Collision actor outside processing domain");
    }
    InteriorActorScene& InteriorActorScene::forActor(uint64_t actor)
    { return const_cast<InteriorActorScene&>(std::as_const(*this).forActor(actor)); }
    const InteriorActorScene& InteriorActorScene::forCell(ESM::RefId cell) const
    {
        for (auto* scene = this; scene; scene = scene->mNeighbor.get())
            if (scene->mImpl && std::ranges::find(scene->mImpl->mCells, cell) != scene->mImpl->mCells.end()) return *scene;
        for (const auto& scene : mScenery)
            if (std::ranges::find(scene->mImpl->mCells, cell) != scene->mImpl->mCells.end()) return *scene;
        throw std::invalid_argument("Collision cell outside active processing domain");
    }

    void InteriorActorScene::installActorSet(InteriorActorScene& candidate) noexcept
    {
        mImpl.swap(candidate.mImpl);
        mNeighbor.swap(candidate.mNeighbor);
        mScenery.swap(candidate.mScenery);
        mGeometryDemand.swap(candidate.mGeometryDemand);
        mDormant.swap(candidate.mDormant);
        mPlayers.swap(candidate.mPlayers);
        mPlayerBindings.swap(candidate.mPlayerBindings);
        mUnloadedPlayerImages.swap(candidate.mUnloadedPlayerImages);
    }

    void InteriorActorScene::transferExteriorNavigatorsFrom(InteriorActorScene& previous) noexcept
    {
        std::vector<Impl*> prevOwners;
        for (auto* s = &previous; s; s = s->mNeighbor.get())
            if (s->mImpl && !s->mImpl->mSharedParent && s->mImpl->isExteriorRegion())
                prevOwners.push_back(s->mImpl.get());
        for (auto& sc : previous.mScenery)
            if (sc && sc->mImpl && !sc->mImpl->mSharedParent && sc->mImpl->isExteriorRegion())
                prevOwners.push_back(sc->mImpl.get());
        if (prevOwners.empty()) return;
        for (auto* s = this; s; s = s->mNeighbor.get())
            if (s->mImpl && !s->mImpl->mSharedParent && s->mImpl->isExteriorRegion())
                for (auto* prev : prevOwners)
                    s->mImpl->transferExteriorNavigatorsFrom(*prev);
        for (auto& sc : mScenery)
            if (sc && sc->mImpl && !sc->mImpl->mSharedParent && sc->mImpl->isExteriorRegion())
                for (auto* prev : prevOwners)
                    sc->mImpl->transferExteriorNavigatorsFrom(*prev);
    }

    InteriorActorScene::StagedPlayers::StagedPlayers() = default;
    InteriorActorScene::StagedPlayers::~StagedPlayers() = default;
    InteriorActorScene::StagedPlayers::StagedPlayers(StagedPlayers&&) noexcept = default;
    InteriorActorScene::StagedPlayers& InteriorActorScene::StagedPlayers::operator=(StagedPlayers&&) noexcept = default;

    std::unique_ptr<InteriorActorScene::StagedPlayers> InteriorActorScene::prepareStagedPlayers(
        Loadout& loadout, std::span<const DynamicActorBody> players, std::span<const ActorSceneDoor> doors,
        std::span<const std::span<const char>> restoreImages, std::span<const uint64_t> removed)
    {
        if (!mImpl || players.size() > MaximumPlayers
            || (!restoreImages.empty() && restoreImages.size() != players.size()))
            throw std::invalid_argument("Staged player collision domain invalid");
        std::set<uint64_t> unique;
        for (const auto& player : players)
            if (!player.actor || !player.playerBody || !unique.insert(player.actor).second)
                throw std::invalid_argument("Staged player collision identity invalid");

        auto staged = std::make_unique<StagedPlayers>();
        staged->players.reserve(players.size());
        staged->bindings.assign(players.begin(), players.end());

        // Construct player children detached from regional Bullet worlds so
        // committed collision worlds remain untouched until scoped/installed.
        for (size_t i = 0; i < players.size(); ++i)
        {
            const auto& player = players[i];
            auto& parent = *const_cast<InteriorActorScene&>(forCell(player.cell)).mImpl;
            auto* regional = &parent;
            while (regional->mSharedParent) regional = regional->mSharedParent;
            const bool existedInObstacles = regional->mActorObstacles.contains(player.actor);
            btCollisionObject* previousObstacle = existedInObstacles ? regional->mActorObstacles[player.actor] : nullptr;

            auto child = std::unique_ptr<InteriorActorScene>(new InteriorActorScene(loadout, regional->mCells,
                player.actor, "meshes/base_anim.nif", "meshes/base_animkna.nif", {}, regional,
                std::span(&player, 1), false, true));
            child->mImpl->mMultipleDomains = true;
            std::vector<uint64_t> regionalDoors;
            for (const auto& door : regional->mDoors) regionalDoors.push_back(door.mId);
            if (!regionalDoors.empty()) child->bindDoors(regionalDoors, false);
            child->enableMovementEffects();

            // Immediately detach the newly added body from the committed world
            // until withStagedPlayers / installStagedPlayers swaps it in.
            auto* obj = child->mImpl->mActor->mCollisionObject;
            if (obj->getBroadphaseHandle())
                regional->mWorld.removeCollisionObject(obj);
            regional->mIdentities.erase(obj);
            if (existedInObstacles)
                regional->mActorObstacles[player.actor] = previousObstacle;
            else
                regional->mActorObstacles.erase(player.actor);

            if (!restoreImages.empty() && !restoreImages[i].empty())
            {
                auto restored = child->prepareRestore(restoreImages[i], doors, removed);
                child->install(*restored);
            }
            staged->players.push_back(std::move(child));
        }
        return staged;
    }

    void InteriorActorScene::withStagedPlayers(StagedPlayers& staged, const std::function<void()>& operation)
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        const auto detach = [](std::vector<std::unique_ptr<InteriorActorScene>>& list) noexcept {
            for (auto& child : list)
            {
                if (!child || !child->mImpl || !child->mImpl->mSharedParent || !child->mImpl->mActor) continue;
                auto* regional = child->mImpl->mSharedParent;
                auto* obj = child->mImpl->mActor->mCollisionObject;
                if (obj->getBroadphaseHandle())
                    regional->mWorld.removeCollisionObject(obj);
                regional->mIdentities.erase(obj);
                regional->mActorObstacles.erase(child->mImpl->mActorId);
            }
        };
        const auto attach = [](std::vector<std::unique_ptr<InteriorActorScene>>& list) noexcept {
            for (auto& child : list)
            {
                if (!child || !child->mImpl || !child->mImpl->mSharedParent || !child->mImpl->mActor) continue;
                auto* regional = child->mImpl->mSharedParent;
                auto* obj = child->mImpl->mActor->mCollisionObject;
                if (!obj->getBroadphaseHandle())
                    regional->mWorld.addCollisionObject(obj, MWPhysics::CollisionType_Actor,
                        MWPhysics::CollisionType_World | MWPhysics::CollisionType_HeightMap
                            | MWPhysics::CollisionType_Actor);
                regional->mIdentities.emplace(obj, child->mImpl->mActorId);
                regional->mActorObstacles[child->mImpl->mActorId] = obj;
                child->mImpl->updateTransform();
            }
        };
        struct Restore
        {
            InteriorActorScene& self;
            StagedPlayers& staged;
            decltype(detach) doDetach;
            decltype(attach) doAttach;
            ~Restore()
            {
                doDetach(self.mPlayers);
                self.mPlayers.swap(staged.players);
                self.mPlayerBindings.swap(staged.bindings);
                doAttach(self.mPlayers);
            }
        };
        detach(mPlayers);
        mPlayers.swap(staged.players);
        mPlayerBindings.swap(staged.bindings);
        attach(mPlayers);
        Restore restore{*this, staged, detach, attach};
        operation();
    }

    bool InteriorActorScene::canInstallStagedPlayers(const StagedPlayers& staged,
        std::span<const std::pair<uint64_t, const Prepared*>> playerSteps) const noexcept
    {
        if (!mImpl) return false;
        for (const auto& [id, step] : playerSteps)
        {
            if (!step) continue;
            const auto found = std::ranges::find_if(staged.players,
                [id](const auto& child) { return child && child->actorId() == id; });
            if (found == staged.players.end() || !(*found)->canInstall(*step))
                return false;
        }
        return true;
    }

    void InteriorActorScene::installStagedPlayers(StagedPlayers& staged) noexcept
    {
        if (!mImpl) return;
        for (auto& child : mPlayers)
        {
            if (!child || !child->mImpl || !child->mImpl->mSharedParent || !child->mImpl->mActor) continue;
            auto* regional = child->mImpl->mSharedParent;
            auto* obj = child->mImpl->mActor->mCollisionObject;
            if (obj->getBroadphaseHandle())
                regional->mWorld.removeCollisionObject(obj);
            regional->mIdentities.erase(obj);
            regional->mActorObstacles.erase(child->mImpl->mActorId);
        }
        mPlayers.swap(staged.players);
        mPlayerBindings.swap(staged.bindings);
        for (auto& child : mPlayers)
        {
            if (!child || !child->mImpl || !child->mImpl->mSharedParent || !child->mImpl->mActor) continue;
            auto* regional = child->mImpl->mSharedParent;
            auto* obj = child->mImpl->mActor->mCollisionObject;
            if (!obj->getBroadphaseHandle())
                regional->mWorld.addCollisionObject(obj, MWPhysics::CollisionType_Actor,
                    MWPhysics::CollisionType_World | MWPhysics::CollisionType_HeightMap
                        | MWPhysics::CollisionType_Actor);
            regional->mIdentities.emplace(obj, child->mImpl->mActorId);
            regional->mActorObstacles[child->mImpl->mActorId] = obj;
            child->mImpl->updateTransform();
        }
    }

    bool InteriorActorScene::applyGeometryDemand(Loadout& loadout,
        const std::vector<std::pair<uint64_t, std::vector<ESM::RefId>>>& actors,
        const std::string& baseAnimation, const std::string& beastAnimation,
        std::span<const DynamicActorBody> dynamic, std::span<const ESM::RefId> allCells,
        const ActorGeometryDemand& demand, std::span<const uint64_t> doors,
        const std::string& navSettings, bool authoredAi, const std::array<float, 3>& homeDestination,
        const ActorSceneWorld& world, std::span<const ActorSceneDoor> activeDoors)
    {
        if (!mImpl || !demand.filtered || !mImpl->mStreamedGeometry)
            return false;
        // If dynamic actor membership changed, fall back to a full rebuild.
        size_t existingActorCount = 0;
        for (auto* s = this; s; s = s->mNeighbor.get()) ++existingActorCount;
        if (existingActorCount != actors.size())
            return false;

        std::vector<ESM::RefId> boundCells;
        std::set<ESM::RefId> boundCellSet;
        const auto addCell = [&](ESM::RefId cell) {
            if (boundCellSet.insert(cell).second)
                boundCells.push_back(cell);
        };
        for (const auto& [id, cells] : actors)
            for (auto cell : cells) addCell(cell);
        for (auto cell : allCells) addCell(cell);

        const auto regions = actorProcessingRegions(boundCells);
        std::map<ESM::RefId, size_t> cellToRegion;
        for (size_t r = 0; r < regions.size(); ++r)
            for (auto cell : regions[r]) cellToRegion.emplace(cell, r);

        std::vector<ActorGeometryDemand> regionDemands(regions.size());
        for (auto& rd : regionDemands)
        {
            rd.filtered = true;
            rd.pinnedIds = demand.pinnedIds;
        }
        for (auto cell : demand.activeCells)
            if (const auto found = cellToRegion.find(cell); found != cellToRegion.end())
                regionDemands[found->second].activeCells.push_back(cell);
        for (auto cell : demand.pinnedCells)
            if (const auto found = cellToRegion.find(cell); found != cellToRegion.end())
                regionDemands[found->second].pinnedCells.push_back(cell);
        for (const auto& [actorId, actorCell] : demand.actorCells)
            if (const auto found = cellToRegion.find(actorCell); found != cellToRegion.end())
                regionDemands[found->second].actorCells.emplace(actorId, actorCell);

        // Map each region index to its existing scene nodes (parent + shared children, or scenery).
        struct ExistingRegion
        {
            std::vector<InteriorActorScene*> actorNodes;
            InteriorActorScene* sceneryNode = nullptr;
            std::vector<size_t> actorIndices;
        };
        std::vector<ExistingRegion> existing(regions.size());
        {
            size_t idx = 0;
            for (auto* s = this; s; s = s->mNeighbor.get(), ++idx)
            {
                if (s->actorId() != actors[idx].first) return false;
                const size_t r = cellToRegion.at(actors[idx].second.front());
                existing[r].actorNodes.push_back(s);
                existing[r].actorIndices.push_back(idx);
            }
            for (auto& sc : mScenery)
            {
                if (!sc || !sc->mImpl || sc->mImpl->mCells.empty()) return false;
                const size_t r = cellToRegion.at(sc->mImpl->mCells.front());
                existing[r].sceneryNode = sc.get();
            }
        }

        // Determine which regions actually changed geometry demand or need missing pins.
        const std::set<uint64_t> globalPinSet(demand.pinnedIds.begin(), demand.pinnedIds.end());
        std::vector<bool> regionChanged(regions.size(), false);
        bool anyChanged = false;
        for (size_t r = 0; r < regions.size(); ++r)
        {
            const Impl* owner = !existing[r].actorNodes.empty()
                ? existing[r].actorNodes.front()->mImpl.get()
                : (existing[r].sceneryNode ? existing[r].sceneryNode->mImpl.get() : nullptr);
            if (!owner) return false;
            const std::set<ESM::RefId> desiredActive(
                regionDemands[r].activeCells.begin(), regionDemands[r].activeCells.end());
            if (owner->mLoadedGeometryCells != desiredActive)
            {
                regionChanged[r] = true;
                anyChanged = true;
                continue;
            }
            // If every cell in this region is already active, all geometry and
            // terrain for this region are already loaded; global pin changes
            // from other regions cannot affect this region.
            if (desiredActive.size() == regions[r].size())
                continue;
            // For a region with inactive cells, rebuild only if an inactive
            // cell has a witness pin that is not already present in owner.
            bool missingPin = false;
            for (size_t cellIdx = 0; cellIdx < regions[r].size(); ++cellIdx)
            {
                const auto cellId = regions[r][cellIdx];
                if (desiredActive.contains(cellId)) continue;
                if (cellId.is<ESM::ESM3ExteriorCellRefId>() && globalPinSet.contains(cellIdx + 1)
                    && std::ranges::none_of(owner->mTerrain, [&](const auto& t) { return t->identity == cellIdx + 1; }))
                {
                    missingPin = true;
                    break;
                }
            }
            if (!missingPin)
            {
                for (const auto cellId : regionDemands[r].pinnedCells)
                {
                    if (desiredActive.contains(cellId)) continue;
                    // Check if every pinned witness from actors in this region is already loaded.
                    for (const auto* node : existing[r].actorNodes)
                    {
                        const auto& impl = *node->mImpl;
                        for (auto c : impl.mContacts)
                            if (globalPinSet.contains(c)
                                && std::ranges::none_of(owner->mIdentities, [c](const auto& p) { return p.second == c; }))
                                missingPin = true;
                        if (impl.mTravel.door && globalPinSet.contains(impl.mTravel.door)
                            && std::ranges::none_of(owner->mIdentities,
                                [&](const auto& p) { return p.second == impl.mTravel.door; }))
                            missingPin = true;
                    }
                    // Also check if extra saved images pinned an object not in owner yet.
                    if (!missingPin && !regionDemands[r].pinnedCells.empty() && owner->mPinnedIds != globalPinSet)
                    {
                        // Only trigger if this inactive cell wasn't already covered by owner's loaded pins.
                        if (std::ranges::any_of(regionDemands[r].pinnedIds, [&](uint64_t id) {
                                return !owner->mPinnedIds.contains(id)
                                    && std::ranges::none_of(owner->mIdentities, [id](const auto& p) { return p.second == id; });
                            }))
                        {
                            // Only pins belonging to this region's inactive cell matter; if no actor in
                            // this region is active and no pin is already missing, skip cross-region noise.
                            // Extra images (e.g. personal script actors in inactive cells) pin their cell.
                            bool regionHasInactivePin = false;
                            for (const auto* node : existing[r].actorNodes)
                                if (node->mImpl && node->mImpl->mActor && node->mImpl->mActor->mStandingOn
                                    && node->mImpl->mActor->mStandingOn != node->mImpl->mWaterObject.get())
                                {
                                    const auto& nodeIds = node->mImpl->identities();
                                    const auto it = nodeIds.find(node->mImpl->mActor->mStandingOn);
                                    if (it != nodeIds.end() && globalPinSet.contains(it->second)
                                        && std::ranges::none_of(owner->mIdentities,
                                            [&](const auto& p) { return p.second == it->second; }))
                                        regionHasInactivePin = true;
                                }
                            if (regionHasInactivePin) missingPin = true;
                        }
                    }
                    if (missingPin) break;
                }
            }
            if (missingPin)
            {
                regionChanged[r] = true;
                anyChanged = true;
            }
        }
        if (!anyChanged)
        {
            mGeometryDemand.assign(demand.activeCells.begin(), demand.activeCells.end());
            return true;
        }

        // Stage ONLY the changed regions without mutating committed state.
        struct StagedRegion
        {
            size_t regionIndex = 0;
            std::vector<std::unique_ptr<InteriorActorScene>> actorNodes;
            std::unique_ptr<InteriorActorScene> sceneryNode;
            StagedRegion() = default;
            StagedRegion(StagedRegion&&) noexcept = default;
            StagedRegion& operator=(StagedRegion&&) noexcept = default;
            ~StagedRegion() { while (!actorNodes.empty()) actorNodes.pop_back(); }
        };
        std::vector<StagedRegion> stagedRegions;
        for (size_t r = 0; r < regions.size(); ++r)
        {
            if (!regionChanged[r]) continue;
            StagedRegion staged;
            staged.regionIndex = r;
            const auto& cells = regions[r];
            std::vector<DynamicActorBody> regionDynamic;
            for (const auto& body : dynamic)
                if (const auto found = cellToRegion.find(body.cell); found != cellToRegion.end() && found->second == r)
                    regionDynamic.push_back(body);

            if (!existing[r].actorNodes.empty())
            {
                Impl* parent = nullptr;
                for (size_t k = 0; k < existing[r].actorNodes.size(); ++k)
                {
                    const size_t actorIdx = existing[r].actorIndices[k];
                    const uint64_t id = actors[actorIdx].first;
                    auto node = std::unique_ptr<InteriorActorScene>(new InteriorActorScene(loadout, cells, id,
                        baseAnimation, beastAnimation, {}, parent, regionDynamic, false, true, regionDemands[r]));
                    node->mImpl->mMultipleDomains = true;
                    node->mImpl->mDynamicDestination = (actorIdx != 0);
                    if (!parent) parent = node->mImpl.get();
                    node->bindDoors(doors, true);
                    node->enableMovementEffects();
                    node->enableNavigation(navSettings);
                    if (authoredAi) node->enableAuthoredAi();
                    else if (actorIdx == 0) node->travelTo(homeDestination, false);
                    staged.actorNodes.push_back(std::move(node));
                }
                // Apply world ground items to the parent (shared children read parent identities directly).
                staged.actorNodes.front()->replaceWorld(world);
                // Restore each actor's committed state into the staged region.
                for (size_t k = 0; k < existing[r].actorNodes.size(); ++k)
                {
                    const auto savedBytes = existing[r].actorNodes[k]->selectedImage();
                    auto restored = staged.actorNodes[k]->prepareSelectedRestore(savedBytes, activeDoors, {}, false);
                    staged.actorNodes[k]->install(*restored);
                    // Preserve exact chain fingerprint from existing node.
                    staged.actorNodes[k]->mImpl->mFingerprint = existing[r].actorNodes[k]->mImpl->mFingerprint;
                }
            }
            else if (existing[r].sceneryNode)
            {
                auto scenery = std::unique_ptr<InteriorActorScene>(new InteriorActorScene(loadout, cells, 0,
                    baseAnimation, beastAnimation, {}, nullptr, {}, true, true, regionDemands[r]));
                scenery->mImpl->mMultipleDomains = true;
                scenery->bindDoors(doors, true);
                scenery->enableMovementEffects();
                scenery->replaceWorld(world);
                // Sync scenery doors to activeDoors.
                const auto local = scenery->mImpl->localDoors(activeDoors);
                scenery->mImpl->validateDoors(local);
                scenery->mImpl->mDoors.assign(local.begin(), local.end());
                scenery->mImpl->applyDoors(scenery->mImpl->mDoors);
                scenery->mImpl->mFingerprint = existing[r].sceneryNode->mImpl->mFingerprint;
                staged.sceneryNode = std::move(scenery);
            }
            stagedRegions.push_back(std::move(staged));
        }

        // Rebuild player children ONLY for players located in a changed region.
        std::vector<std::pair<size_t, std::unique_ptr<InteriorActorScene>>> replacedPlayers;
        for (size_t p = 0; p < mPlayerBindings.size(); ++p)
        {
            const auto foundCell = cellToRegion.find(mPlayerBindings[p].cell);
            if (foundCell == cellToRegion.end() || !regionChanged[foundCell->second])
                continue;
            const size_t r = foundCell->second;
            auto stagedIt = std::ranges::find(stagedRegions, r, &StagedRegion::regionIndex);
            if (stagedIt == stagedRegions.end()) return false;
            Impl* newRegional = !stagedIt->actorNodes.empty()
                ? stagedIt->actorNodes.front()->mImpl.get()
                : stagedIt->sceneryNode->mImpl.get();

            auto binding = mPlayerBindings[p];
            const auto frame = mPlayers[p]->snapshot();
            binding.position = frame.mPosition;
            binding.yaw = frame.mYaw;
            if (binding.cell.is<ESM::ESM3ExteriorCellRefId>())
                binding.cell = ESM::RefId::esm3ExteriorCell(
                    int(std::floor(frame.mPosition[0] / ESM::Land::REAL_SIZE)),
                    int(std::floor(frame.mPosition[1] / ESM::Land::REAL_SIZE)));
            auto child = std::unique_ptr<InteriorActorScene>(new InteriorActorScene(loadout, newRegional->mCells,
                binding.actor, baseAnimation, beastAnimation, {}, newRegional,
                std::span(&binding, 1), false, true));
            child->mImpl->mMultipleDomains = true;
            std::vector<uint64_t> regionalDoors;
            for (const auto& door : newRegional->mDoors) regionalDoors.push_back(door.mId);
            if (!regionalDoors.empty()) child->bindDoors(regionalDoors, false);
            child->enableMovementEffects();
            const auto playerBytes = mPlayers[p]->image();
            auto restored = child->prepareRestore(playerBytes, child->mImpl->mDoors);
            child->install(*restored);
            replacedPlayers.emplace_back(p, std::move(child));
        }

        // Non-throwing install of staged regions and replaced players!
        for (auto& [idx, child] : replacedPlayers)
        {
            auto& old = mPlayers[idx];
            if (old && old->mImpl && old->mImpl->mSharedParent && old->mImpl->mActor)
            {
                auto* oldRegional = old->mImpl->mSharedParent;
                auto* obj = old->mImpl->mActor->mCollisionObject;
                if (obj->getBroadphaseHandle())
                    oldRegional->mWorld.removeCollisionObject(obj);
                oldRegional->mIdentities.erase(obj);
                oldRegional->mActorObstacles.erase(old->mImpl->mActorId);
            }
            old.swap(child);
        }
        for (auto& staged : stagedRegions)
        {
            const size_t r = staged.regionIndex;
            if (!staged.actorNodes.empty())
            {
                if (!existing[r].actorNodes.empty() && existing[r].actorNodes.front()->mImpl
                    && staged.actorNodes.front()->mImpl)
                    staged.actorNodes.front()->mImpl->transferExteriorNavigatorsFrom(
                        *existing[r].actorNodes.front()->mImpl);
                for (size_t k = 0; k < staged.actorNodes.size(); ++k)
                    existing[r].actorNodes[k]->mImpl.swap(staged.actorNodes[k]->mImpl);
            }
            else if (staged.sceneryNode && existing[r].sceneryNode)
            {
                if (existing[r].sceneryNode->mImpl && staged.sceneryNode->mImpl)
                    staged.sceneryNode->mImpl->transferExteriorNavigatorsFrom(*existing[r].sceneryNode->mImpl);
                existing[r].sceneryNode->mImpl.swap(staged.sceneryNode->mImpl);
            }
        }
        mGeometryDemand.assign(demand.activeCells.begin(), demand.activeCells.end());
        return true;
    }

    void InteriorActorScene::bindPlayers(Loadout& loadout, std::span<const DynamicActorBody> players)
    {
        if (!mImpl || !mPlayers.empty() || players.size() > MaximumPlayers)
            throw std::invalid_argument("Player collision domain invalid");
        std::set<uint64_t> unique;
        for (const auto& player : players)
            if (!player.actor || !player.playerBody || !unique.insert(player.actor).second)
                throw std::invalid_argument("Player collision identity invalid");
        for (const auto& player : players)
        {
            auto& parent = *const_cast<InteriorActorScene&>(forCell(player.cell)).mImpl;
            auto* regional = &parent;
            while (regional->mSharedParent) regional = regional->mSharedParent;
            auto child = std::unique_ptr<InteriorActorScene>(new InteriorActorScene(loadout, regional->mCells,
                player.actor, "meshes/base_anim.nif", "meshes/base_animkna.nif", {}, regional,
                std::span(&player, 1), false, true));
            child->mImpl->mMultipleDomains = true;
            std::vector<uint64_t> doors;
            for (const auto& door : regional->mDoors) doors.push_back(door.mId);
            if (!doors.empty()) child->bindDoors(doors, false);
            child->enableMovementEffects();
            mPlayers.push_back(std::move(child));
        }
        mPlayerBindings.assign(players.begin(), players.end());
    }

    const InteriorActorScene& InteriorActorScene::forPlayer(uint64_t actor) const
    {
        for (const auto& scene : mPlayers) if (scene->actorId() == actor) return *scene;
        throw std::invalid_argument("Player outside collision domain");
    }
    InteriorActorScene& InteriorActorScene::forPlayer(uint64_t actor)
    { return const_cast<InteriorActorScene&>(std::as_const(*this).forPlayer(actor)); }
    bool InteriorActorScene::hasPlayer(uint64_t actor) const noexcept
    { return std::ranges::any_of(mPlayers, [actor](const auto& scene) { return scene->actorId() == actor; }); }
    float InteriorActorScene::playerMovementScale(uint64_t actor) const
    {
        const auto found = std::ranges::find(mPlayerBindings, actor, &DynamicActorBody::actor);
        if (!mImpl || found == mPlayerBindings.end()) throw std::invalid_argument("Player speed body unavailable");
        if (mImpl->mNormaliseRaceSpeed) return 1.f;
        const auto& npc = *found->playerBody;
        const auto& race = *mImpl->mStore.get<ESM::Race>().find(npc.mRace);
        const float scale = npc.isMale() ? race.mData.mMaleWeight : race.mData.mFemaleWeight;
        if (!std::isfinite(scale) || scale <= 0.f || scale > 100.f)
            throw std::invalid_argument("Player movement scale invalid");
        return scale;
    }
    void InteriorActorScene::copyPlayersTo(Loadout& loadout, InteriorActorScene& fresh) const
    {
        if (mPlayerBindings.empty()) return;
        auto bindings = mPlayerBindings;
        if (mImpl) for (size_t i = 0; i < bindings.size(); ++i)
        {
            const auto frame = mPlayers[i]->snapshot();
            bindings[i].position = frame.mPosition; bindings[i].yaw = frame.mYaw;
            if (bindings[i].cell.is<ESM::ESM3ExteriorCellRefId>())
                bindings[i].cell = ESM::RefId::esm3ExteriorCell(int(std::floor(frame.mPosition[0] / ESM::Land::REAL_SIZE)),
                    int(std::floor(frame.mPosition[1] / ESM::Land::REAL_SIZE)));
        }
        fresh.bindPlayers(loadout, bindings);
        for (size_t i = 0; i < mPlayerBindings.size(); ++i)
        {
            auto& player = fresh.forPlayer(mPlayerBindings[i].actor);
            const auto bytes = mImpl ? mPlayers[i]->image() : mUnloadedPlayerImages.at(i);
            auto restored = player.prepareRestore(bytes, player.mImpl->mDoors);
            player.install(*restored);
        }
    }
    void InteriorActorScene::replaceWorld(const ActorSceneWorld& world)
    {
        if (!mImpl || world.placements.size() > MaxBodies || world.objects.size() > MaxBodies)
            throw std::invalid_argument("Collision world image outside bounds");
        auto& scene = *mImpl;
        if (scene.mSharedParent)
        {
            // Parent owns the regional Bullet world, bodies, and shared navigator.
            if (mNeighbor) mNeighbor->replaceWorld(world);
            for (const auto& scenery : mScenery) scenery->replaceWorld(world);
            return;
        }
        const std::set<uint64_t> placements(world.placements.begin(), world.placements.end());
        if (placements.size() != world.placements.size() || placements.contains(0))
            throw std::invalid_argument("Ground collision placement domain invalid");

        // Build desired ground-object map for this region to perform a minimal diff.
        std::map<uint64_t, std::pair<ESM::RefId, const ESM::ObjectState*>> desired;
        for (const auto& [id, state] : world.objects)
        {
            if (scene.mMultipleDomains && (!world.cells.contains(id)
                || std::ranges::find(scene.mCells, world.cells.at(id)) == scene.mCells.end())) continue;
            const auto cellId = scene.mMultipleDomains ? world.cells.at(id) : scene.mCells.front();
            if (scene.mStreamedGeometry && !scene.mLoadedGeometryCells.contains(cellId)
                && !scene.mPinnedIds.contains(id)) continue;
            if (!id || state.mRef.mCount <= 0 || !desired.emplace(id, std::pair{cellId, &state}).second)
                throw std::invalid_argument("Ground collision identity/count outside bounds");
            validatePosition(state.mPosition, state.mRef.mScale);
        }

        const auto samePosition = [](const ESM::Position& a, const ESM::Position& b) {
            return a.pos[0] == b.pos[0] && a.pos[1] == b.pos[1] && a.pos[2] == b.pos[2]
                && a.rot[0] == b.rot[0] && a.rot[1] == b.rot[1] && a.rot[2] == b.rot[2];
        };

        bool navChanged = false;
        std::set<osg::Vec2i> dirtyExteriorNavs;
        std::set<uint64_t> kept;
        for (size_t i = scene.mBodies.size(); i-- > 0;)
        {
            const uint64_t id = scene.mBodies[i]->mId;
            const bool isPlacement = placements.contains(id);
            const bool isGround = scene.mBodies[i]->mGroundItem || isPlacement;
            if (!isGround) continue;
            if (scene.mBodies[i]->mHull || scene.mOrdinaryDoors.contains(id))
                throw std::invalid_argument("Ground collision domain contains actor/door");
            if (const auto it = desired.find(id); it != desired.end() && scene.mBodies[i]->mGroundItem
                && scene.mBodies[i]->mCell == it->second.first
                && scene.mBodies[i]->mGroundRefId == it->second.second->mRef.mRefID
                && samePosition(scene.mTransforms[i].mPosition, it->second.second->mPosition)
                && scene.mTransforms[i].mScale == it->second.second->mRef.mScale)
            {
                kept.insert(id);
                continue;
            }
            auto* object = scene.mBodies[i]->mObject.get();
            const auto oldCell = scene.mBodies[i]->mCell;
            if (scene.mNavigator)
                scene.mNavigator->removeObject(Impl::bodyNavId(id), nullptr);
            if (const auto* ext = oldCell.getIf<ESM::ESM3ExteriorCellRefId>())
                for (auto& [cellCoord, slot] : scene.mExteriorNavigators)
                    if (slot.navigator && Impl::in3x3({ ext->getX(), ext->getY() }, cellCoord))
                    {
                        slot.navigator->removeObject(Impl::bodyNavId(id), nullptr);
                        dirtyExteriorNavs.insert(cellCoord);
                    }
            scene.mIdentities.erase(object);
            scene.mBodies.erase(scene.mBodies.begin() + i);
            scene.mTransforms.erase(scene.mTransforms.begin() + i);
            for (auto& [doorId, index] : scene.mOrdinaryDoors) if (index > i) --index;
            navChanged = true;
        }
        for (const auto& [id, entry] : desired)
        {
            if (kept.contains(id)) continue;
            const auto cellId = entry.first;
            const auto& state = *entry.second;
            if (scene.mBodies.size() == MaxBodies
                || std::ranges::any_of(scene.mIdentities, [id](const auto& kv) { return kv.second == id; }))
                throw std::invalid_argument("Ground collision identity/count outside bounds");
            MWWorld::ManualRef reference(scene.mStore, state.mRef.mRefID);
            const auto ptr = reference.getPtr();
            const auto model = ptr.getClass().getCorrectedModel(ptr);
            if (model.empty()) continue;
            if (!scene.mVfs.exists(model)) throw std::invalid_argument("Missing ground collision model");
            auto shape = scene.mShapes->getInstance(model);
            if (!shape || !shape->mCollisionShape) continue;
            if (shape->isAnimated()) throw std::invalid_argument("Animated ground collision requires CPU evaluation");
            auto body = std::make_unique<Impl::Body>(scene.mWorld);
            body->mId = id;
            body->mCell = cellId;
            body->mGroundItem = true;
            body->mGroundRefId = state.mRef.mRefID;
            body->mResource = shape;
            shape->setLocalScaling(btVector3(state.mRef.mScale, state.mRef.mScale, state.mRef.mScale));
            body->mObject = BulletHelpers::makeCollisionObject(shape->mCollisionShape.get(),
                Misc::Convert::toBullet(state.mPosition.asVec3()),
                Misc::Convert::toBullet(Misc::Convert::makeOsgQuat(state.mPosition)));
            auto* object = body->mObject.get();
            scene.mWorld.addCollisionObject(object, MWPhysics::CollisionType_World, MWPhysics::CollisionType_Actor);
            scene.mIdentities.emplace(object, id);
            scene.mTransforms.push_back({state.mPosition, state.mRef.mScale});
            scene.mBodies.push_back(std::move(body));
            if (scene.mNavigator)
                scene.mNavigator->addObject(Impl::bodyNavId(id),
                    DetourNavigator::ObjectShapes(shape, scene.mTransforms.back()), object->getWorldTransform(), nullptr);
            if (const auto* ext = cellId.getIf<ESM::ESM3ExteriorCellRefId>())
                for (auto& [cellCoord, slot] : scene.mExteriorNavigators)
                    if (slot.navigator && Impl::in3x3({ ext->getX(), ext->getY() }, cellCoord))
                    {
                        slot.navigator->addObject(Impl::bodyNavId(id),
                            DetourNavigator::ObjectShapes(shape, scene.mTransforms.back()), object->getWorldTransform(), nullptr);
                        dirtyExteriorNavs.insert(cellCoord);
                    }
            navChanged = true;
        }
        if (scene.mNavigator && navChanged)
        {
            const osg::Vec3f origin = scene.mNavigatorOriginValid ? scene.mNavigatorOrigin
                : (scene.mActor ? scene.mActor->mPosition : osg::Vec3f{});
            scene.mNavigator->update(origin, nullptr);
            scene.mNavigator->wait(DetourNavigator::WaitConditionType::allJobsDone, nullptr);
            scene.mNavigatorOrigin = origin;
            scene.mNavigatorOriginValid = true;
        }
        for (const auto& cellCoord : dirtyExteriorNavs)
            if (const auto it = scene.mExteriorNavigators.find(cellCoord); it != scene.mExteriorNavigators.end() && it->second.navigator)
            {
                const auto center = Impl::exteriorCellCenter(cellCoord);
                it->second.navigator->update(center, nullptr);
                it->second.navigator->wait(DetourNavigator::WaitConditionType::allJobsDone, nullptr);
                it->second.groundSignature = scene.groundSignature3x3(cellCoord);
            }
        if (mNeighbor) mNeighbor->replaceWorld(world);
        for (const auto& scenery : mScenery) scenery->replaceWorld(world);
    }
    size_t InteriorActorScene::terrainCount() const noexcept
    {
        size_t count = 0;
        for (auto* scene = this; scene; scene = scene->mNeighbor.get())
            if (scene->mImpl && !scene->mImpl->mSharedParent) count += scene->mImpl->mTerrain.size();
        for (const auto& scene : mScenery) count += scene->terrainCount();
        return count;
    }

    void InteriorActorScene::retainGeometry(std::span<const ESM::RefId> demanded)
    {
        if (!mImpl || demanded.size() > MaxActiveProcessingCells)
            throw std::invalid_argument("Geometry demand capacity exceeded");
        std::vector<Impl*> scenes;
        for (auto* scene = this; scene; scene = scene->mNeighbor.get()) scenes.push_back(scene->mImpl.get());
        for (const auto& scene : mScenery) scenes.push_back(scene->mImpl.get());
        for (const auto& scene : mPlayers) scenes.push_back(scene->mImpl.get());
        std::set<ESM::RefId> unique;
        for (auto cell : demanded)
            if (!unique.insert(cell).second || !std::ranges::any_of(scenes, [&](const auto* scene) {
                return std::ranges::find(scene->mCells, cell) != scene->mCells.end();
            })) throw std::invalid_argument("Geometry demand identity outside bound domain");
        // A frozen actor still owns its exact support/contact/avoidance image.
        // Keep those witnesses alive until stock movement replaces them.
        std::map<const Impl::Collision*, std::set<uint64_t>> witnesses;
        for (const auto* scene : scenes) if (scene->mActor)
        {
            auto& pinned = witnesses[scene->mCollision.get()];
            pinned.insert(scene->mContacts.begin(), scene->mContacts.end());
            if (scene->mTravel.door) pinned.insert(scene->mTravel.door);
            if (scene->mActor->mStandingOn && scene->mActor->mStandingOn != scene->mWaterObject.get())
                pinned.insert(scene->identities().at(scene->mActor->mStandingOn));
        }
        for (auto* scene : scenes)
        {
            if (scene->mSharedParent)
            {
                scene->mNavigationValid = false;
                scene->mNavigationDoors.clear();
                continue;
            }
            const bool ownsNavigator = bool(scene->mNavigator);
            const auto& pinned = witnesses[scene->mCollision.get()];
            for (size_t i = scene->mBodies.size(); i-- > 0;)
            {
                const auto& body = *scene->mBodies[i];
                if (body.mHull || unique.contains(body.mCell) || pinned.contains(body.mId)) continue;
                auto* object = body.mObject.get();
                if (ownsNavigator) scene->mNavigator->removeObject(Impl::bodyNavId(body.mId), nullptr);
                scene->mOrdinaryDoors.erase(body.mId);
                std::erase_if(scene->mDoors, [&](const auto& door) { return door.mId == body.mId; });
                scene->mIdentities.erase(object);
                scene->mBodies.erase(scene->mBodies.begin() + i);
                scene->mTransforms.erase(scene->mTransforms.begin() + i);
                for (auto& [id, index] : scene->mOrdinaryDoors) if (index > i) --index;
            }
            std::erase_if(scene->mTerrain, [&](const auto& terrain) {
                if (unique.contains(ESM::RefId::esm3ExteriorCell(terrain->cell.x(), terrain->cell.y()))
                    || pinned.contains(terrain->identity)) return false;
                if (ownsNavigator)
                {
                    scene->mNavigator->removeHeightfield(terrain->cell, nullptr);
                    if (scene->mWaterNavigation) scene->mNavigator->removeWater(terrain->cell, nullptr);
                }
                scene->mIdentities.erase(terrain->object.get());
                return true;
            });
            scene->mLoadedGeometryCells = unique;
            scene->mPinnedIds = pinned;
            scene->mNavigationValid = false;
            scene->mNavigationDoors.clear();
            std::erase_if(scene->mExteriorNavigators, [&](const auto& entry) {
                return scene->loadedExterior3x3(entry.first) != entry.second.loadedCells;
            });
            if (ownsNavigator)
            {
                scene->mNavigator->update(scene->mActor->mPosition, nullptr);
                scene->mNavigator->wait(DetourNavigator::WaitConditionType::allJobsDone, nullptr);
                scene->mNavigatorOrigin = scene->mActor->mPosition;
                scene->mNavigatorOriginValid = true;
            }
            scene->mReferences.clear();
            if (!scene->mAssets->mPersistentCache)
            {
                scene->mShapes->clearCache();
                scene->mResources.clearCache();
            }
        }
        for (auto* scene : scenes) if (scene->mSharedParent)
        {
            scene->mLoadedGeometryCells = scene->mSharedParent->mLoadedGeometryCells;
            scene->mPinnedIds = scene->mSharedParent->mPinnedIds;
            std::erase_if(scene->mDoors, [&](const auto& door) {
                return !scene->mSharedParent->mOrdinaryDoors.contains(door.mId);
            });
        }
        mGeometryDemand.assign(demanded.begin(), demanded.end());
    }

    namespace
    {
        void collectSavedImageWitnesses(std::span<const char> bytes, const std::set<ESM::RefId>& boundSet,
            const std::map<uint64_t, ESM::RefId>& actorCells,
            std::set<uint64_t>& pinnedIds, std::set<ESM::RefId>& pinnedCells)
        {
            if (bytes.size() < 24) return;
            size_t probe = 0;
            if (getAreaWord(bytes, probe) == NeighborImageMagic)
            {
                const auto [first, second] = splitActorImages(bytes);
                collectSavedImageWitnesses(first, boundSet, actorCells, pinnedIds, pinnedCells);
                collectSavedImageWitnesses(second, boundSet, actorCells, pinnedIds, pinnedCells);
                return;
            }
            if (bytes.size() < 20 * 8) return;
            size_t offset = 0;
            const auto word = [&]() { return getAreaWord(bytes, offset); };
            const auto real = [&]() { return std::bit_cast<float>(uint32_t(word())); };
            const auto version = word();
            const auto actorId = word();
            if (version < 1 || version > 7) return;
            const float px = real(), py = real(), pz = real();
            (void)pz;
            for (int i = 0; i < 12; ++i) (void)word(); // inertia(3), lastStuck(3), rot(2), oldHeight, stuck, onGround, onSlope
            const auto standing = word();
            const auto completed = word();
            (void)completed;
            const auto pathCount = word();
            if (pathCount > 2048 || pathCount > (bytes.size() - offset) / 24) return;
            offset += size_t(pathCount) * 24;
            if (bytes.size() - offset < 8) return;
            const auto contactCount = word();
            if (contactCount > MaxContacts || contactCount > (bytes.size() - offset) / 8) return;
            bool hasWitness = false;
            if (standing && standing != UINT64_MAX) { pinnedIds.insert(standing); hasWitness = true; }
            for (uint64_t i = 0; i < contactCount; ++i)
            {
                const auto c = word();
                if (c) { pinnedIds.insert(c); hasWitness = true; }
            }
            if (version >= 2 && version != 4 && bytes.size() - offset >= 5 * 8)
            {
                (void)word(); (void)word(); (void)word(); (void)word(); // hasDest + dest(3)
                const auto door = word();
                if (door) { pinnedIds.insert(door); hasWitness = true; }
            }
            if (!hasWitness) return;
            if (const auto found = actorCells.find(actorId); found != actorCells.end())
            {
                pinnedCells.insert(found->second);
                if (found->second.is<ESM::ESM3ExteriorCellRefId>() && std::isfinite(px) && std::isfinite(py))
                {
                    const int gx = int(std::floor(double(px) / ESM::Land::REAL_SIZE));
                    const int gy = int(std::floor(double(py) / ESM::Land::REAL_SIZE));
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx)
                        {
                            const auto neighbor = ESM::RefId::esm3ExteriorCell(gx + dx, gy + dy);
                            if (boundSet.contains(neighbor)) pinnedCells.insert(neighbor);
                        }
                }
            }
        }
    }

    ActorGeometryDemand InteriorActorScene::demandFor(std::span<const ESM::RefId> activeCells,
        const std::map<uint64_t, ESM::RefId>& actorCells,
        std::span<const ESM::RefId> boundCells,
        std::span<const std::span<const char>> extraImages) const
    {
        ActorGeometryDemand result;
        result.filtered = true;
        result.activeCells.assign(activeCells.begin(), activeCells.end());
        result.actorCells = actorCells;
        std::set<uint64_t> pinnedIds;
        std::set<ESM::RefId> pinnedCells;
        if (mImpl)
        {
            std::vector<const Impl*> scenes;
            for (const auto* s = this; s; s = s->mNeighbor.get()) if (s->mImpl) scenes.push_back(s->mImpl.get());
            for (const auto& s : mScenery) if (s->mImpl) scenes.push_back(s->mImpl.get());
            for (const auto& s : mPlayers) if (s->mImpl) scenes.push_back(s->mImpl.get());
            const auto pinObject = [&](const Impl& owner, uint64_t id) {
                if (!id || id == UINT64_MAX) return;
                pinnedIds.insert(id);
                for (const auto& body : owner.mBodies)
                    if (body->mId == id) { pinnedCells.insert(body->mCell); return; }
                for (const auto& terrain : owner.mTerrain)
                    if (terrain->identity == id)
                    { pinnedCells.insert(ESM::RefId::esm3ExteriorCell(terrain->cell.x(), terrain->cell.y())); return; }
            };
            for (const auto* s : scenes) if (s->mActor)
            {
                const auto& owner = s->geometryOwner();
                for (auto c : s->mContacts) pinObject(owner, c);
                if (s->mTravel.door) pinObject(owner, s->mTravel.door);
                if (s->mActor->mStandingOn && s->mActor->mStandingOn != s->mWaterObject.get())
                {
                    const auto& ids = s->identities();
                    if (const auto found = ids.find(s->mActor->mStandingOn); found != ids.end())
                        pinObject(owner, found->second);
                }
            }
        }
        else if (mDormant)
        {
            pinnedIds.insert(mDormant->pinnedIds.begin(), mDormant->pinnedIds.end());
            pinnedCells.insert(mDormant->pinnedCells.begin(), mDormant->pinnedCells.end());
        }
        if (!extraImages.empty())
        {
            std::set<ESM::RefId> boundSet(boundCells.begin(), boundCells.end());
            for (const auto extra : extraImages)
                if (!extra.empty()) collectSavedImageWitnesses(extra, boundSet, actorCells, pinnedIds, pinnedCells);
        }
        result.pinnedIds.assign(pinnedIds.begin(), pinnedIds.end());
        result.pinnedCells.assign(pinnedCells.begin(), pinnedCells.end());
        return result;
    }

    ActorGeometryDemand InteriorActorScene::currentDemand(const std::map<uint64_t, ESM::RefId>& actorCells) const
    {
        return demandFor(mGeometryDemand, actorCells);
    }

    ActorGeometryDemand InteriorActorScene::savedWitnessDemand(std::span<const char> actorImage,
        std::span<const ESM::RefId> activeCells, std::span<const ESM::RefId> boundCells,
        const std::map<uint64_t, ESM::RefId>& actorCells,
        std::span<const std::span<const char>> extraImages)
    {
        ActorGeometryDemand result;
        result.filtered = true;
        result.activeCells.assign(activeCells.begin(), activeCells.end());
        result.actorCells = actorCells;
        std::set<uint64_t> pinnedIds;
        std::set<ESM::RefId> pinnedCells;
        std::set<ESM::RefId> boundSet(boundCells.begin(), boundCells.end());
        if (!actorImage.empty())
            collectSavedImageWitnesses(actorImage, boundSet, actorCells, pinnedIds, pinnedCells);
        for (const auto extra : extraImages)
            if (!extra.empty())
                collectSavedImageWitnesses(extra, boundSet, actorCells, pinnedIds, pinnedCells);
        result.pinnedIds.assign(pinnedIds.begin(), pinnedIds.end());
        result.pinnedCells.assign(pinnedCells.begin(), pinnedCells.end());
        return result;
    }

    void InteriorActorScene::rebuildTravel()
    {
        if (mImpl && mImpl->mTravel.hasDestination)
        {
            mImpl->rebuildPath(mImpl->mPath, mImpl->mActor->mPosition, mImpl->mTravel, mImpl->mDoors);
            mImpl->invalidateOwnImage();
        }
        if (mNeighbor) mNeighbor->rebuildTravel();
    }
    InteriorActorScene::~InteriorActorScene() = default;
    ActorSceneSnapshot InteriorActorScene::snapshot() const { return mImpl ? mImpl->snapshot() : mDormant->snapshot; }
    std::optional<ActorSceneSnapshot> InteriorActorScene::neighborSnapshot() const
    { return mNeighbor ? std::optional(mNeighbor->snapshot()) : std::nullopt; }
    std::vector<ActorSceneSnapshot> InteriorActorScene::neighborSnapshots() const
    {
        std::vector<ActorSceneSnapshot> result;
        for (auto* adjacent = mNeighbor.get(); adjacent; adjacent = adjacent->mNeighbor.get())
            result.push_back(adjacent->snapshot());
        return result;
    }
    ActorSceneSnapshot InteriorActorScene::neighborSnapshotAt(size_t index) const
    {
        auto* adjacent = mNeighbor.get();
        while (adjacent && index--) adjacent = adjacent->mNeighbor.get();
        if (!adjacent) throw std::out_of_range("Neighbor snapshot index outside bound scene");
        return adjacent->snapshot();
    }
    std::array<float, 4> InteriorActorScene::transform() const noexcept
    {
        if (!mImpl) return mDormant->transform;
        const auto& frame=*mImpl->mActor;
        return {frame.mPosition.x(),frame.mPosition.y(),frame.mPosition.z(),frame.mRotation.y()};
    }
    uint64_t InteriorActorScene::actorId() const noexcept { return mImpl ? mImpl->mActorId : mDormant->snapshot.mActor; }
    float InteriorActorScene::actorHalfExtentY(uint64_t actor) const
    {
        for (auto* scene = this; scene; scene = scene->mNeighbor.get())
            if (scene->actorId() == actor && scene->mImpl) return scene->mImpl->mAgentBounds.mHalfExtents.y();
        throw std::invalid_argument("Actor hull identity absent");
    }

    float InteriorActorScene::selectedActorHalfExtentY() const
    {
        if (!mImpl) throw std::invalid_argument("Flee hull scene is unloaded");
        return mImpl->mAgentBounds.mHalfExtents.y();
    }
    float InteriorActorScene::selectedActorHorizontalRadius() const
    {
        if (!mImpl) throw std::invalid_argument("Return hull scene is unloaded");
        const auto& extent = mImpl->mAgentBounds.mHalfExtents;
        return std::hypot(extent.x(), extent.y());
    }
    std::array<float, 3> InteriorActorScene::selectedActorHalfExtents() const
    {
        if (!mImpl) throw std::invalid_argument("Activity hull scene is unloaded");
        const auto& extent = mImpl->mAgentBounds.mHalfExtents;
        return {extent.x(), extent.y(), extent.z()};
    }
    float InteriorActorScene::npcHalfExtentY(ESM::RefId race, float scale) const
    {
        if (!mImpl || !std::isfinite(scale) || scale <= 0.f || scale > 100.f)
            throw std::invalid_argument("Flee target hull input invalid");
        const auto* record = mImpl->mStore.get<ESM::Race>().search(race);
        if (!record) throw std::invalid_argument("Flee target race absent from content");
        auto model = VFS::Path::Normalized(MWClass::npcModel(*record,
            mImpl->mBaseAnimation, mImpl->mBeastAnimation));
        model = Misc::ResourceHelpers::correctActorModelPath(model, &mImpl->mVfs);
        if (!mImpl->mVfs.exists(model)) throw std::invalid_argument("Flee target collision model missing");
        const auto shape = mImpl->mShapes->getInstance(model);
        const float halfExtent = shape->mCollisionBox.mExtents.y() * scale;
        if (!std::isfinite(halfExtent) || halfExtent <= 0.f || halfExtent > 1e7f)
            throw std::invalid_argument("Flee target hull outside bounds");
        return halfExtent;
    }
    size_t InteriorActorScene::bodyCount() const { return mImpl ? mImpl->geometryOwner().mBodies.size() : 0; }
    bool InteriorActorScene::sharesCollisionWorld(const InteriorActorScene& other) const noexcept
    { return mImpl && other.mImpl && mImpl->mCollision == other.mImpl->mCollision; }
    bool InteriorActorScene::lineOfSight(const std::array<float, 3>& from, const std::array<float, 3>& to) const
    {
        if (!mImpl) throw std::invalid_argument("Visibility scene is unloaded");
        for (const auto& point : {from, to}) for (float value : point)
            if (!std::isfinite(value) || std::abs(value) > 1e7f)
                throw std::invalid_argument("Visibility endpoint invalid");
        const btVector3 start(from[0], from[1], from[2]), end(to[0], to[1], to[2]);
        btCollisionWorld::ClosestRayResultCallback hit(start, end);
        hit.m_collisionFilterGroup = MWPhysics::CollisionType_AnyPhysical;
        hit.m_collisionFilterMask = MWPhysics::CollisionType_World
            | MWPhysics::CollisionType_HeightMap | MWPhysics::CollisionType_Door;
        mImpl->mWorld.rayTest(start, end, hit);
        return !hit.hasHit();
    }
    std::optional<std::array<float, 3>> InteriorActorScene::objectCenter(uint64_t id) const
    {
        if (!mImpl) throw std::invalid_argument("Object contact scene is unloaded");
        for (const auto& [object, identity] : mImpl->identities())
            if (identity == id)
            {
                btVector3 low, high;
                object->getCollisionShape()->getAabb(object->getWorldTransform(), low, high);
                const auto center = (low + high) * .5f;
                return std::array<float, 3>{float(center.x()), float(center.y()), float(center.z())};
            }
        return {};
    }
    bool InteriorActorScene::lineOfSightToObject(const std::array<float, 3>& from,
        const std::array<float, 3>& to, uint64_t id) const
    {
        if (!mImpl) throw std::invalid_argument("Object contact scene is unloaded");
        for (const auto& point : {from, to}) for (float value : point)
            if (!std::isfinite(value) || std::abs(value) > 1e7f)
                throw std::invalid_argument("Object contact endpoint invalid");
        const btVector3 start(from[0], from[1], from[2]), end(to[0], to[1], to[2]);
        btCollisionWorld::ClosestRayResultCallback hit(start, end);
        hit.m_collisionFilterGroup = MWPhysics::CollisionType_AnyPhysical;
        hit.m_collisionFilterMask = MWPhysics::CollisionType_World
            | MWPhysics::CollisionType_HeightMap | MWPhysics::CollisionType_Door;
        mImpl->mWorld.rayTest(start, end, hit);
        const auto& ids = mImpl->identities();
        return !hit.hasHit() || (ids.contains(hit.m_collisionObject)
            && ids.at(hit.m_collisionObject) == id);
    }
    bool InteriorActorScene::lineOfSightToDoor(const std::array<float, 3>& from,
        const std::array<float, 3>& to, uint64_t door) const
    {
        if (!mImpl) throw std::invalid_argument("Door contact scene is unloaded");
        const auto& owner = mImpl->geometryOwner();
        const auto found = owner.mOrdinaryDoors.find(door);
        if (found == owner.mOrdinaryDoors.end()) return false;
        for (const auto& point : {from, to}) for (float value : point)
            if (!std::isfinite(value) || std::abs(value) > 1e7f)
                throw std::invalid_argument("Door contact endpoint invalid");
        const btVector3 start(from[0], from[1], from[2]), end(to[0], to[1], to[2]);
        btCollisionWorld::ClosestRayResultCallback hit(start, end);
        hit.m_collisionFilterGroup = MWPhysics::CollisionType_AnyPhysical;
        hit.m_collisionFilterMask = MWPhysics::CollisionType_World
            | MWPhysics::CollisionType_HeightMap | MWPhysics::CollisionType_Door;
        mImpl->mWorld.rayTest(start, end, hit);
        return hit.hasHit() && hit.m_collisionObject == owner.mBodies[found->second]->mObject.get();
    }
    std::optional<std::array<float, 3>> InteriorActorScene::spellBoltOrigin(std::array<float, 3> feet) const
    {
        if (!mImpl || !mImpl->mActor) throw std::invalid_argument("Spell caster has no bound actor body");
        for (float value : feet)
            if (!std::isfinite(value) || std::abs(value) > 1e7f)
                throw std::invalid_argument("Spell bolt caster position invalid");
        feet[2] += mImpl->mSpellBoltHeight;
        if (feet[2] < mImpl->waterAt({feet[0], feet[1], feet[2]})) return std::nullopt;
        return feet;
    }
    std::optional<std::array<float, 3>> InteriorActorScene::spellBoltOrigin(
        std::array<float, 3> feet, ESM::RefId race, bool male, float scale) const
    {
        if (!mImpl || !std::isfinite(scale) || scale <= 0.f || scale > 100.f)
            throw std::invalid_argument("Spell bolt caster context invalid");
        for (float value : feet)
            if (!std::isfinite(value) || std::abs(value) > 1e7f)
                throw std::invalid_argument("Spell bolt caster position invalid");
        const auto* record = mImpl->mStore.get<ESM::Race>().search(race);
        if (!record) throw std::invalid_argument("Spell bolt caster race absent from content");
        auto model = VFS::Path::Normalized(MWClass::npcModel(*record, mImpl->mBaseAnimation, mImpl->mBeastAnimation));
        model = Misc::ResourceHelpers::correctActorModelPath(model, &mImpl->mVfs);
        if (!mImpl->mVfs.exists(model))
            throw std::invalid_argument("Spell bolt caster collision model missing");
        const auto shape = mImpl->mShapes->getShape(model);
        if (!shape) throw std::invalid_argument("Spell bolt caster collision hull missing");
        const auto extents = shape->mCollisionBox.mExtents;
        const float renderingHeight = 2.f * extents.z() * scale
            * (male ? record->mData.mMaleHeight : record->mData.mFemaleHeight);
        if (!std::isfinite(renderingHeight) || renderingHeight <= 0.f)
            throw std::invalid_argument("Invalid actor height for spell release");
        feet[2] += renderingHeight * Constants::TorsoHeight;
        if (feet[2] < mImpl->waterAt({feet[0], feet[1], feet[2]})) return std::nullopt;
        return feet;
    }

    std::optional<ActorProjectileContact> InteriorActorScene::projectileContact(const std::array<float, 3>& from,
        const std::array<float, 3>& to, uint64_t casterActor) const
    {
        if (!mImpl) throw std::invalid_argument("Projectile scene is unloaded");
        for (float value : from)
            if (!std::isfinite(value) || std::abs(value) > 1e7f)
                throw std::invalid_argument("Projectile origin invalid");
        for (float value : to)
            if (!std::isfinite(value) || std::abs(value) > 1e7f)
                throw std::invalid_argument("Projectile endpoint invalid");
        const btVector3 start(from[0], from[1], from[2]), end(to[0], to[1], to[2]);
        btSphereShape sphere(4.f);
        const btTransform startFrame(btQuaternion::getIdentity(), start);
        const btTransform endFrame(btQuaternion::getIdentity(), end);
        const auto& ids = mImpl->identities();
        struct Contact final : btCollisionWorld::ClosestConvexResultCallback
        {
            const btCollisionObject* ignored;
            Contact(const btVector3& from, const btVector3& to, const btCollisionObject* caster)
                : ClosestConvexResultCallback(from, to), ignored(caster) {}
            bool needsCollision(btBroadphaseProxy* proxy) const override
            { return proxy->m_clientObject != ignored && ClosestConvexResultCallback::needsCollision(proxy); }
        } hit(start, end, [&]() -> const btCollisionObject* {
            for (const auto& [object, id] : ids)
                if (id == casterActor) return object;
            return nullptr;
        }());
        hit.m_collisionFilterGroup = MWPhysics::CollisionType_Actor;
        hit.m_collisionFilterMask = MWPhysics::CollisionType_World
            | MWPhysics::CollisionType_HeightMap | MWPhysics::CollisionType_Actor | MWPhysics::CollisionType_Door;
        mImpl->mWorld.convexSweepTest(&sphere, startFrame, endFrame, hit);
        if (!hit.hasHit()) return {};
        const auto& point = hit.m_hitPointWorld;
        for (int axis = 0; axis < 3; ++axis)
            if (!std::isfinite(point[axis]) || std::abs(point[axis]) > 1e7)
                throw std::invalid_argument("Projectile impact position invalid");
        uint64_t actor = 0;
        if (hit.m_hitCollisionObject->getBroadphaseHandle()->m_collisionFilterGroup == MWPhysics::CollisionType_Actor
            && ids.contains(hit.m_hitCollisionObject))
            actor = ids.at(hit.m_hitCollisionObject);
        return ActorProjectileContact{actor, {float(point.x()), float(point.y()), float(point.z())},
            ids.contains(hit.m_hitCollisionObject) && (ids.at(hit.m_hitCollisionObject) >> 63)
                ? ids.at(hit.m_hitCollisionObject) : 0};
    }
    const std::string& InteriorActorScene::fingerprint() const { return mImpl ? mImpl->mFingerprint : mDormant->fingerprint; }
    bool InteriorActorScene::enchantedWeaponsAreMagical() const
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        return mImpl->mEnchantedWeaponsAreMagical;
    }
    bool InteriorActorScene::classicReflectedAbsorb() const
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        return mImpl->mClassicReflectedAbsorb;
    }
    bool InteriorActorScene::uncappedDamageFatigue() const
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        return mImpl->mUncappedDamageFatigue;
    }
    bool InteriorActorScene::onlyAppropriateAmmunitionBypassesResistance() const
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        return mImpl->mOnlyAppropriateAmmunitionBypassesResistance;
    }

    BoundMeleeAnimation InteriorActorScene::bindMeleeAnimation(
        std::string group, std::string attack, float speed)
    {
        if (!mImpl)
            throw std::invalid_argument("Selected NPC has no supported live melee animation source");
        const auto [sources, identity] = bindAnimationSources(mImpl->mActorBase);
        for (auto source = sources.rbegin(); source != sources.rend(); ++source)
        {
            if (!(*source)->hasGroupStart(group)) continue;
            return {MeleeAnimation(**source, std::move(group), std::move(attack), speed), identity};
        }
        throw std::invalid_argument("Selected NPC lacks the requested melee animation group");
    }

    BoundCastAnimations InteriorActorScene::bindCastAnimations(ESM::RefId actor, const ESM::NPC* playerBody)
    {
        if (!mImpl)
            throw std::invalid_argument("Selected NPC has no supported cast animation source");
        const auto [sources, identity] = bindAnimationSources(actor.empty() ? mImpl->mActorBase : actor, playerBody);
        for (auto source = sources.rbegin(); source != sources.rend(); ++source)
        {
            if (!(*source)->hasGroupStart("spellcast")) continue;
            return {readCastAnimations(**source), identity};
        }
        if (const auto* creature = mImpl->mStore.get<ESM::Creature>().search(actor);
            creature && !(creature->mFlags & ESM::Creature::Bipedal))
            for (auto source = sources.rbegin(); source != sources.rend(); ++source)
            {
                SceneUtil::AnimationKeys clip;
                if (!SceneUtil::findAnimationKeys(**source, "attack1", "start", "stop", clip)) continue;
                const auto stop = uint32_t(std::ceil((clip.mStop->first - clip.mStart->first) * 30.f));
                if (stop < 2 || stop > 1800) throw std::invalid_argument("Creature cast duration invalid");
                // CharacterController casts at start for random attack groups.
                return {{{CastAnimation{1, stop}, CastAnimation{1, stop}, CastAnimation{1, stop}}}, identity};
            }
        throw std::invalid_argument("Selected NPC lacks spellcast animation keys");
    }

    void InteriorActorScene::validateActorAnimations(ESM::RefId actor)
    {
        const auto [sources, identity] = bindAnimationSources(actor);
        for (const auto group : {"idle", "walkforward", "death1"})
        {
            const auto source = std::find_if(sources.rbegin(), sources.rend(), [&](const auto& keys) {
                return keys->hasGroupStart(group);
            });
            SceneUtil::AnimationKeys clip;
            if (source == sources.rend() || !SceneUtil::findAnimationKeys(**source, group, "start", "stop", clip)
                || clip.mStop->first <= clip.mStart->first || clip.mStop->first - clip.mStart->first > 60)
                throw std::invalid_argument("Actor movement/death animation absent or invalid: " + std::string(group));
        }
        for (const auto mode : {"chop", "slash", "thrust"}) (void)bindWeaponMeleeAnimation(actor, nullptr, mode);
    }

    std::pair<std::vector<std::shared_ptr<const SceneUtil::TextKeyMap>>, std::string>
    InteriorActorScene::bindAnimationSources(ESM::RefId actor, const ESM::NPC* playerBody)
    {
        if (!mImpl || !mImpl->mNavigationConfigured)
            throw std::invalid_argument("Native hit resources require initialized actor settings");
        // NpcAnimation/ReplicatedActor load a base, sex/race skeleton, custom
        // skeleton, then the Argonian swim layer. Resolve each group's winning
        // source independently, as Animation::play does.
        const auto& models = mImpl->mHitModels;
        std::vector<VFS::Path::Normalized> paths;
        std::ostringstream identity;
        if (const auto* creature = mImpl->mStore.get<ESM::Creature>().search(actor))
        {
            identity << "native-creature-resources-1\n" << creature->mId << ':' << creature->mFlags << '\n';
            if (creature->mFlags & ESM::Creature::Bipedal) paths.push_back(models[0]);
            paths.emplace_back(Misc::ResourceHelpers::correctActorModelPath(
                Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(creature->mModel)), &mImpl->mVfs));
        }
        else
        {
            const auto& npc = playerBody ? *playerBody : *mImpl->mStore.get<ESM::NPC>().find(actor);
            const auto& race = *mImpl->mStore.get<ESM::Race>().find(npc.mRace);
            const bool beast = (race.mData.mFlags & ESM::Race::Beast) != 0;
            const auto& normal = models[beast ? 3 : npc.isMale() ? 1 : 2];
            paths.push_back(models[0]);
            const VFS::Path::Normalized skeleton(Misc::ResourceHelpers::correctActorModelPath(normal, &mImpl->mVfs));
            if (skeleton != models[0]) paths.push_back(skeleton);
            if (!npc.mModel.empty())
            {
                const auto model = Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(npc.mModel));
                if (model != models[1] && model != models[2] && model != models[3])
                    paths.emplace_back(Misc::ResourceHelpers::correctActorModelPath(model, &mImpl->mVfs));
            }
            if (beast && npc.mRace.contains("argonian")) paths.push_back(models[4]);
            identity << "native-hit-resources-1\n" << npc.mId << ':' << npc.mRace << ':' << npc.isMale() << '\n';
            if (playerBody)
                for (auto partId : {npc.mHead, npc.mHair})
                {
                    const auto& part = *mImpl->mStore.get<ESM::BodyPart>().find(partId);
                    const auto mesh = Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(part.mModel));
                    if (part.mModel.empty() || mesh.value().size() > 512 || !mImpl->mVfs.exists(mesh))
                        throw std::invalid_argument("Character appearance mesh unavailable or outside bounds");
                    auto stream = mImpl->mVfs.get(mesh);
                    const auto hash = Files::getHash(mesh.value(), *stream);
                    identity << partId << ':' << mesh.value() << ':' << hash[0] << ':' << hash[1] << '\n';
                }
        }
        std::vector<std::shared_ptr<const SceneUtil::TextKeyMap>> sources;
        size_t sourceCount = 0;
        const auto appendSource = [&](const VFS::Path::Normalized& path) {
            if (++sourceCount > MaximumHitSources || path.value().size() > 512)
                throw std::invalid_argument("Native hit resource path budget exceeded");
            identity << path.value() << ':';
            if (!mImpl->mVfs.exists(path)) { identity << "absent\n"; return; }
            auto stream = mImpl->mVfs.get(path);
            const auto hash = Files::getHash(path.value(), *stream);
            identity << hash[0] << ':' << hash[1] << '\n';
            if (identity.tellp() > std::streamoff(MaximumHitResourceIdentity))
                throw std::invalid_argument("Native hit resource identity too large");
            const auto holder = mImpl->mResources.getKeyframeManager()->get(path);
            if (!holder || holder->mTextKeys.empty() || holder->mKeyframeControllers.empty()) return;
            sources.emplace_back(&holder->mTextKeys, [holder](const SceneUtil::TextKeyMap*) {});
        };
        for (auto path : paths)
        {
            if (path.extension() == VFS::Path::ExtensionView("nif"))
                path.changeExtension(VFS::Path::ExtensionView("kf"));
            appendSource(path);
            // Animation::loadAdditionalAnimations inserts this directory's KF
            // files immediately after their base source, in VFS order.
            if (!mImpl->mAdditionalHitSources || !path.value().starts_with("meshes/")) continue;
            std::string directory(path.value());
            directory.replace(0, 7, "animations/");
            const auto extension = directory.find_last_of(VFS::Path::extensionSeparator);
            if (extension == std::string::npos) continue;
            directory.replace(extension, directory.size() - extension, "/");
            for (const auto& extra : mImpl->mVfs.getRecursiveDirectoryIterator(directory))
                if (extra.extension() == VFS::Path::ExtensionView("kf")) appendSource(extra);
        }
        if (identity.tellp() > std::streamoff(MaximumHitResourceIdentity))
            throw std::invalid_argument("Native hit resource identity too large");
        return {std::move(sources), identity.str()};
    }



    BoundHitAnimations InteriorActorScene::bindHitAnimations(ESM::RefId actor, bool knockout, const ESM::NPC* playerBody)
    {
        const auto [owned, identity] = bindAnimationSources(actor, playerBody);
        std::vector<const SceneUtil::TextKeyMap*> sources;
        for (const auto& source : owned) sources.push_back(source.get());
        return {readHitAnimations(sources), identity,
            knockout ? readKnockoutAnimation(sources) : KnockoutAnimation{},
            knockout ? readKnockoutAnimation(sources, "knockdown") : KnockoutAnimation{}, readDeathAnimations(sources)};
    }



    MeleeAnimation InteriorActorScene::bindWeaponMeleeAnimation(ESM::RefId actor,
        const ESM::Weapon* weapon, const std::string& attack, const ESM::NPC* playerBody)
    {
        const auto type = weapon ? weapon->mData.mType : ESM::Weapon::HandToHand;
        const auto* info = MWMechanics::getWeaponType(type);
        if (info->mWeaponClass != ESM::WeaponType::Melee
            && !((info->mWeaponClass == ESM::WeaponType::Ranged || info->mWeaponClass == ESM::WeaponType::Thrown)
                && attack == "shoot"))
            throw std::invalid_argument("Native ranged execution is not bound");
        const auto [sources, resourceIdentity] = bindAnimationSources(actor, playerBody);
        std::string group(info->mLongGroup);
        const auto findGroup = [&](const std::string& name) -> const SceneUtil::TextKeyMap* {
            for (auto it = sources.rbegin(); it != sources.rend(); ++it)
                if ((*it)->hasGroupStart(name)) return it->get();
            return nullptr;
        };
        auto* keys = findGroup(group);
        if (!weapon)
            if (const auto* creature = mImpl->mStore.get<ESM::Creature>().search(actor);
                creature && !(creature->mFlags & ESM::Creature::Bipedal))
            {
                const auto number = attack == "slash" ? 2 : attack == "thrust" ? 3 : 1;
                group = "attack" + std::to_string(number);
                keys = findGroup(group);
                if (!keys)
                {
                    group = "swimattack" + std::to_string(number);
                    keys = findGroup(group);
                }
                if (!keys) throw std::invalid_argument("Native creature attack group absent");
            }
        // CharacterController's real-weapon fallback, using the same layered sources.
        if (!keys && weapon)
        {
            group = MWMechanics::getWeaponType(info->mFlags & ESM::WeaponType::TwoHanded
                ? ESM::Weapon::LongBladeTwoHand : ESM::Weapon::LongBladeOneHand)->mLongGroup;
            keys = findGroup(group);
        }
        if (!keys) throw std::invalid_argument("Native selected weapon has no melee animation");
        const float speed = weapon ? weapon->mData.mSpeed : 1.f;
        // Resource bytes already belong to the participant campaign fingerprint.
        // Keep the persisted clip recipe small and distinguish speed exactly.
        const std::string identity = "native-weapon-melee-1:" + group + ':' + attack + ':'
            + std::to_string(std::bit_cast<uint32_t>(speed));
        return MeleeAnimation(*keys, group, attack, speed, identity);
    }

    void InteriorActorScene::unload()
    {
        if (!mImpl) return;
        auto savedDemand = demandFor({});
        auto doors = mImpl->mDoors;
        if (mImpl->mMultipleDomains)
        {
            for (const auto& scene : mScenery)
                doors.insert(doors.end(), scene->mImpl->mDoors.begin(), scene->mImpl->mDoors.end());
            for (auto* scene = mNeighbor.get(); scene; scene = scene->mNeighbor.get())
                if (scene->mImpl) doors.insert(doors.end(), scene->mImpl->mDoors.begin(), scene->mImpl->mDoors.end());
            std::ranges::sort(doors, {}, &ActorSceneDoor::mId);
            doors.erase(std::unique(doors.begin(), doors.end(), [](const auto& a, const auto& b) {
                return a.mId == b.mId;
            }), doors.end());
        }
        if (mNeighbor) mNeighbor->unload();
        auto dormant = std::make_unique<Dormant>(Dormant{
            snapshot(), transform(), fingerprint(),
            mImpl->encode(*mImpl->mActor, mImpl->mPath, mImpl->mContacts, mImpl->mTravel),
            std::move(doors), arrived(),
            std::move(savedDemand.pinnedIds), std::move(savedDemand.pinnedCells)});
        mDormant.swap(dormant);
        mUnloadedPlayerImages.clear();
        for (size_t i = 0; i < mPlayers.size(); ++i)
        {
            const auto& player = mPlayers[i];
            mUnloadedPlayerImages.push_back(player->image());
            const auto frame = player->snapshot();
            mPlayerBindings[i].position = frame.mPosition; mPlayerBindings[i].yaw = frame.mYaw;
            if (mPlayerBindings[i].cell.is<ESM::ESM3ExteriorCellRefId>())
                mPlayerBindings[i].cell = ESM::RefId::esm3ExteriorCell(int(std::floor(frame.mPosition[0] / ESM::Land::REAL_SIZE)),
                    int(std::floor(frame.mPosition[1] / ESM::Land::REAL_SIZE)));
        }
        mPlayers.clear();
        mImpl.reset();
        mScenery.clear();
    }

    void InteriorActorScene::reload(InteriorActorScene& fresh)
    {
        if (mImpl || !fresh.mImpl || fresh.fingerprint() != fingerprint())
            throw std::invalid_argument("Actor reload scene differs from bound resources");
        if (bool(mNeighbor) != bool(fresh.mNeighbor)
            || (mNeighbor && fresh.mNeighbor->fingerprint() != mNeighbor->fingerprint()))
            throw std::invalid_argument("Neighbor reload scene differs from bound resources");
        const auto saved = image();
        auto restored = fresh.prepareRestore(saved, mDormant->doors);
        fresh.install(*restored);
        mImpl.swap(fresh.mImpl);
        mDormant.swap(fresh.mDormant);
        mNeighbor.swap(fresh.mNeighbor);
        mScenery.swap(fresh.mScenery);
        mPlayers.swap(fresh.mPlayers);
        mPlayerBindings.swap(fresh.mPlayerBindings);
        mUnloadedPlayerImages.swap(fresh.mUnloadedPlayerImages);
    }

    void InteriorActorScene::enableMovementEffects()
    {
        if (!mImpl || mImpl->mNavigationConfigured) throw std::logic_error("Actor movement binding must precede navigation");
        mImpl->mWaterNavigation = true;
        mImpl->mFingerprint += "npc-jump-fall-1\n";
        if (mNeighbor) mNeighbor->enableMovementEffects();
    }
    void InteriorActorScene::bindRoutineAnimations()
    {
        if (mImpl->mRoutineAnimationsBound) return;
        const auto sources = bindAnimationSources(mImpl->mActorBase).first;
        for (const auto& [name, flag] : std::array{
            std::pair{"walkback", MWWorld::MovementDirectionFlag_Back},
            std::pair{"walkleft", MWWorld::MovementDirectionFlag_Left},
            std::pair{"walkright", MWWorld::MovementDirectionFlag_Right}})
            if (std::ranges::any_of(sources, [&](const auto& keys) { return keys->hasGroupStart(name); }))
                mImpl->mSupportedMovement |= flag;
        for (unsigned short idle = 2; idle <= 9; ++idle)
        {
            const auto name = "idle" + std::to_string(idle);
            for (auto source = sources.rbegin(); source != sources.rend(); ++source)
            {
                const auto& keys = *source;
                std::optional<float> start;
                for (const auto& [time, text] : *keys)
                {
                    if (text == name + ": start") start = time;
                    if (text == name + ": stop" && start && time > *start && time - *start <= 3600)
                    { mImpl->mIdleDurations[idle] = time - *start; break; }
                }
                if (mImpl->mIdleDurations.contains(idle)) break;
            }
        }
        mImpl->mRoutineAnimationsBound = true;
    }

    void InteriorActorScene::enableAuthoredAi()
    {
        if (!mImpl || !mImpl->mNavigationConfigured || !mImpl->mWaterNavigation || !mImpl->mAvoidanceEnabled || mImpl->mAuthoredAi)
            throw std::logic_error("Authored AI requires fresh movement/door/navigation binding");
        if (mImpl->mPackages.size() > 32) throw std::invalid_argument("Actor AI package budget exceeds 32");
        for (const auto& package : mImpl->mPackages)
        {
            if (package.mType == ESM::AI_Wander)
            {
                if (package.mWander.mDistance < 0 || package.mWander.mDuration < 0)
                    throw std::invalid_argument("Actor wander parameters outside stock bounds");
            }
            else if (package.mType == ESM::AI_Travel)
            {
                const std::array p{package.mTravel.mX, package.mTravel.mY, package.mTravel.mZ};
                if (!contains(p)) throw std::invalid_argument("Authored travel exceeds actor processing domain");
                for (float v : p) if (!std::isfinite(v) || std::abs(v) > 1e7f)
                    throw std::invalid_argument("Authored travel coordinates outside bounds");
            }
            else if (package.mType == ESM::AI_Follow || package.mType == ESM::AI_Escort
                || package.mType == ESM::AI_Activate)
            {
            }
            else throw std::invalid_argument("Authored actor AI package requires unavailable target/activation context: actor="
                + std::to_string(mImpl->mActorId) + " package=" + std::to_string(package.mType));
        }
        bindRoutineAnimations();
        mImpl->mAuthoredAi = true;
        mImpl->mTravel.random.seed(static_cast<unsigned>(mImpl->mActorId ^ (mImpl->mActorId >> 32)));
        mImpl->mFingerprint += "authored-ai-4\n";
        if (mNeighbor) mNeighbor->enableAuthoredAi();
    }

    std::span<const ESM::AIPackage> InteriorActorScene::authoredPackages() const noexcept
    {
        return mImpl ? mImpl->mPackages : std::span<const ESM::AIPackage>{};
    }

    std::span<const ESM::AIPackage> InteriorActorScene::neighborAuthoredPackages(size_t index) const
    {
        const auto* neighbor = mNeighbor.get();
        while (neighbor && index--) neighbor = neighbor->mNeighbor.get();
        return neighbor ? neighbor->authoredPackages() : std::span<const ESM::AIPackage>{};
    }

    bool InteriorActorScene::isSwimming(uint64_t actor) const
    {
        for (auto* scene = this; scene; scene = scene->mNeighbor.get())
            if (scene->mImpl && scene->mImpl->mActorId == actor)
            {
                const auto& frame = *scene->mImpl->mActor;
                const float scale = scene->mImpl->mStore.get<ESM::GameSetting>().find("fSwimHeightScale")->mValue.getFloat();
                return frame.mPosition.z() + 2.f * frame.mHalfExtentsZ * scale < scene->mImpl->waterAt(frame.mPosition);
            }
        throw std::invalid_argument("Swimming actor outside bound scene");
    }
    bool InteriorActorScene::isSwimming(const std::array<float, 3>& position, ESM::RefId race, float scale, float water) const
    {
        if (!mImpl || !std::isfinite(scale) || scale <= 0 || scale > 100
            || std::ranges::any_of(position, [](float v) { return !std::isfinite(v) || std::abs(v) > 1e7f; })
            || !std::isfinite(water)) throw std::invalid_argument("Swimming player context invalid");
        const auto* record = mImpl->mStore.get<ESM::Race>().find(race);
        auto model = VFS::Path::Normalized(MWClass::npcModel(*record, mImpl->mBaseAnimation, mImpl->mBeastAnimation));
        model = Misc::ResourceHelpers::correctActorModelPath(model, &mImpl->mVfs);
        const auto shape = mImpl->mShapes->getInstance(model);
        const float halfHeight = shape->mCollisionBox.mExtents.z() * scale;
        if (!std::isfinite(halfHeight) || halfHeight <= 0 || halfHeight > 10000)
            throw std::invalid_argument("Swimming player hull invalid");
        const float swimScale = mImpl->mStore.get<ESM::GameSetting>().find("fSwimHeightScale")->mValue.getFloat();
        return position[2] + 2.f * halfHeight * swimScale < water;
    }
    bool InteriorActorScene::waterWalkingCastable(uint64_t actor) const
    {
        for (auto* scene = this; scene; scene = scene->mNeighbor.get())
        {
            if (!scene->mImpl || scene->mImpl->mActorId != actor) continue;
            const auto& frame = *scene->mImpl->mActor;
            const float water = scene->mImpl->waterAt(frame.mPosition);
            if (water <= -1e30f) return true;
            const float swimScale = scene->mImpl->mStore.get<ESM::GameSetting>()
                .find("fSwimHeightScale")->mValue.getFloat();
            const float height = 2.f * frame.mHalfExtentsZ;
            if (frame.mPosition.z() + (swimScale + 1.f) * height < water) return false;
            if (frame.mPosition.z() >= water) return true;
            const osg::Vec3f start = frame.mPosition + osg::Vec3f(0, 0, frame.mHalfExtentsZ);
            const osg::Vec3f end(frame.mPosition.x(), frame.mPosition.y(), water + frame.mHalfExtentsZ);
            MWPhysics::ActorTracer tracer;
            tracer.doTrace(frame.mCollisionObject, start, end, &scene->mImpl->mWorld);
            return tracer.mFraction >= 1.f;
        }
        throw std::invalid_argument("WaterWalking actor is outside the bound scene");
    }

    bool InteriorActorScene::waterWalkingCastable(const std::array<float, 3>& position,
        ESM::RefId race, float scale) const
    {
        if (!mImpl || !std::isfinite(scale) || scale <= 0.f || scale > 100.f
            || std::ranges::any_of(position, [](float value) {
                return !std::isfinite(value) || std::abs(value) > 1e7f;
            }) || !contains(position))
            throw std::invalid_argument("Player WaterWalking position outside bound scene");
        const auto* record = mImpl->mStore.get<ESM::Race>().search(race);
        if (!record) throw std::invalid_argument("Player WaterWalking race absent from content");
        auto model = VFS::Path::Normalized(MWClass::npcModel(*record,
            mImpl->mBaseAnimation, mImpl->mBeastAnimation));
        model = Misc::ResourceHelpers::correctActorModelPath(model, &mImpl->mVfs);
        if (!mImpl->mVfs.exists(model))
            throw std::invalid_argument("Player WaterWalking collision model missing");
        const auto shape = mImpl->mShapes->getInstance(model);
        const auto extents = shape->mCollisionBox.mExtents;
        if (!(extents.x() > 0 && extents.y() > 0 && extents.z() > 0)
            || !std::isfinite(extents.length2()) || extents.length2() > 1e8f)
            throw std::invalid_argument("Player WaterWalking collision hull invalid");
        const osg::Vec3f point(position[0], position[1], position[2]);
        const float water = mImpl->waterAt(point);
        if (water <= -1e30f || point.z() >= water) return true;
        const float height = 2.f * extents.z() * scale;
        const float swimScale = mImpl->mStore.get<ESM::GameSetting>()
            .find("fSwimHeightScale")->mValue.getFloat();
        if (point.z() + (swimScale + 1.f) * height < water) return false;

        auto hull = MWPhysics::makeActorShape(extents, shape->mCollisionBox.mCenter,
            DetourNavigator::CollisionShapeType::Cylinder);
        hull.mShape->setLocalScaling(btVector3(scale, scale, scale));
        auto body = BulletHelpers::makeCollisionObject(hull.mShape.get(),
            Misc::Convert::toBullet(point + shape->mCollisionBox.mCenter * scale), btQuaternion::getIdentity());
        auto& world = mImpl->mWorld;
        world.addCollisionObject(body.get(), MWPhysics::CollisionType_Actor,
            MWPhysics::CollisionType_World | MWPhysics::CollisionType_HeightMap | MWPhysics::CollisionType_Actor);
        struct RemoveBody
        {
            btCollisionWorld& world;
            btCollisionObject& body;
            ~RemoveBody() { world.removeCollisionObject(&body); }
        } remove{world, *body};
        MWPhysics::ActorTracer tracer;
        tracer.doTrace(body.get(), point + osg::Vec3f(0, 0, height / 2.f),
            osg::Vec3f(point.x(), point.y(), water + height / 2.f), &world);
        return tracer.mFraction >= 1.f;
    }

    void InteriorActorScene::enableNavigation(const std::string& settingsFile)
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        if (mImpl->mNavigationConfigured) throw std::logic_error("Interior navigation already initialized");
        if (mImpl->mInteriorWater && !mImpl->mWaterNavigation)
            throw std::invalid_argument("Interior NPC slice requires a dry interior");
        if (mImpl->mSharedParent && mImpl->mCells == mImpl->mSharedParent->mCells
            && mImpl->mSharedParent->mNavigationConfigured)
        {
            auto& parent = *mImpl->mSharedParent;
            mImpl->mHitModels = parent.mHitModels;
            mImpl->mAdditionalHitSources = parent.mAdditionalHitSources;
            mImpl->mSmoothMovement = parent.mSmoothMovement;
            mImpl->mNormaliseRaceSpeed = parent.mNormaliseRaceSpeed;
            mImpl->mEnchantedWeaponsAreMagical = parent.mEnchantedWeaponsAreMagical;
            mImpl->mOnlyAppropriateAmmunitionBypassesResistance = parent.mOnlyAppropriateAmmunitionBypassesResistance;
            mImpl->mUncappedDamageFatigue = parent.mUncappedDamageFatigue;
            mImpl->mClassicReflectedAbsorb = parent.mClassicReflectedAbsorb;
            mImpl->mSettingsHash = parent.mSettingsHash;
            if (!parent.mNavSettings || !DetourNavigator::isSupportedAgentBounds(parent.mNavSettings->mRecast, mImpl->mAgentBounds))
                throw std::invalid_argument("Interior NPC navigation bounds unsupported");
            mImpl->mNavigationConfigured = true;
            mImpl->mNavigator = parent.mNavigator;
            auto fingerprint = mImpl->mFingerprint + "navigation-1:" + std::to_string(mImpl->mSettingsHash[0]) + ':'
                + std::to_string(mImpl->mSettingsHash[1]) + '\n';
            mImpl->mFingerprint.swap(fingerprint);
            if (mNeighbor)
            {
                mNeighbor->enableNavigation(settingsFile);
                mImpl->mFingerprint += "neighbor-scene-1:" + mNeighbor->fingerprint();
            }
            return;
        }
        const auto fileSize = std::filesystem::file_size(settingsFile);
        if (fileSize > 1024 * 1024)
            throw std::invalid_argument("Navigation settings exceed startup bound");
        const auto fileMtime = std::filesystem::last_write_time(settingsFile);

        struct CachedNavSettings
        {
            uintmax_t size = 0;
            std::filesystem::file_time_type mtime{};
            std::array<VFS::Path::Normalized, 5> hitModels;
            bool additionalHitSources = false;
            bool smoothMovement = false;
            bool normaliseRaceSpeed = false;
            bool enchantedWeaponsAreMagical = false;
            bool onlyAppropriateAmmunitionBypassesResistance = false;
            bool uncappedDamageFatigue = false;
            bool classicReflectedAbsorb = true;
            DetourNavigator::Settings baseSettings;
            std::array<uint64_t, 2> hash{};
        };
        static std::map<std::string, CachedNavSettings> sNavSettingsCache;
        auto cachedIt = sNavSettingsCache.find(settingsFile);
        if (cachedIt == sNavSettingsCache.end() || cachedIt->second.size != fileSize
            || cachedIt->second.mtime != fileMtime)
        {
            CachedNavSettings entry;
            entry.size = fileSize;
            entry.mtime = fileMtime;
            // Engine settings are read during serialized startup. Restore the globals
            // even on failure; only the owned navigator settings snapshot survives.
            struct RestoreSettings
            {
                Settings::CategorySettingValueMap defaults = std::move(Settings::Manager::mDefaultSettings);
                Settings::CategorySettingValueMap user = std::move(Settings::Manager::mUserSettings);
                Settings::CategorySettingVector changed = std::move(Settings::Manager::mChangedSettings);
                ~RestoreSettings()
                {
                    Settings::Manager::mDefaultSettings = std::move(defaults);
                    Settings::Manager::mUserSettings = std::move(user);
                    Settings::Manager::mChangedSettings = std::move(changed);
                }
            } restore;
            Settings::SettingsFileParser().loadSettingsFile(settingsFile, Settings::Manager::mDefaultSettings);
            constexpr std::array modelNames{"xbaseanim", "baseanim", "baseanimfemale", "baseanimkna", "xargonianswimkna"};
            for (size_t i = 0; i < modelNames.size(); ++i)
                entry.hitModels[i] = VFS::Path::Normalized(Settings::Manager::getString(modelNames[i], "Models"));
            entry.additionalHitSources = Settings::Manager::getBool("use additional anim sources", "Game");
            entry.smoothMovement = Settings::Manager::getBool("smooth movement", "Game");
            entry.normaliseRaceSpeed = Settings::Manager::getBool("normalise race speed", "Game");
            entry.enchantedWeaponsAreMagical = Settings::Manager::getBool("enchanted weapons are magical", "Game");
            entry.onlyAppropriateAmmunitionBypassesResistance
                = Settings::Manager::getBool("only appropriate ammunition bypasses resistance", "Game");
            entry.uncappedDamageFatigue = Settings::Manager::getBool("uncapped damage fatigue", "Game");
            entry.classicReflectedAbsorb = Settings::Manager::getBool("classic reflected absorb spells behavior", "Game");
            Settings::Index index;
            Settings::NavigatorCategory category(index);
            entry.baseSettings = DetourNavigator::makeSettings(category, Debug::Error);
            const unsigned hw = std::thread::hardware_concurrency();
            entry.baseSettings.mAsyncNavMeshUpdaterThreads = std::clamp<unsigned>(hw / 2, 2u, 4u);
            entry.baseSettings.mMaxTilesNumber = std::min(entry.baseSettings.mMaxTilesNumber, 256);
            entry.baseSettings.mDetour.mMaxSmoothPathSize = std::min<size_t>(entry.baseSettings.mDetour.mMaxSmoothPathSize, 2048);
            entry.baseSettings.mEnableNavMeshDiskCache = entry.baseSettings.mWriteToNavMeshDb = false;
            entry.baseSettings.mEnableWriteRecastMeshToFile = entry.baseSettings.mEnableWriteNavMeshToFile = false;
            std::ifstream input(settingsFile, std::ios::binary);
            entry.hash = Files::getHash(settingsFile, input);
            cachedIt = sNavSettingsCache.insert_or_assign(settingsFile, std::move(entry)).first;
        }
        const auto& cached = cachedIt->second;
        mImpl->mHitModels = cached.hitModels;
        mImpl->mAdditionalHitSources = cached.additionalHitSources;
        mImpl->mSmoothMovement = cached.smoothMovement;
        mImpl->mNormaliseRaceSpeed = cached.normaliseRaceSpeed;
        mImpl->mEnchantedWeaponsAreMagical = cached.enchantedWeaponsAreMagical;
        mImpl->mOnlyAppropriateAmmunitionBypassesResistance = cached.onlyAppropriateAmmunitionBypassesResistance;
        mImpl->mUncappedDamageFatigue = cached.uncappedDamageFatigue;
        mImpl->mClassicReflectedAbsorb = cached.classicReflectedAbsorb;
        auto settings = cached.baseSettings;
        // Candidate queries must see this tick's geometry, without the stock
        // background worker's wall-clock debounce (250 ms by default).
        if (mImpl->mAvoidanceEnabled) settings.mMinUpdateInterval = std::chrono::milliseconds(0);
        if (!DetourNavigator::isSupportedAgentBounds(settings.mRecast, mImpl->mAgentBounds))
            throw std::invalid_argument("Interior NPC navigation bounds unsupported");
        mImpl->mNavSettings = settings;
        mImpl->mPendingAgents.clear();
        mImpl->mSettingsHash = cached.hash;
        mImpl->mNavigationConfigured = true;
        auto fingerprint = mImpl->mFingerprint + "navigation-1:" + std::to_string(cached.hash[0]) + ':' + std::to_string(cached.hash[1]) + '\n';
        mImpl->mFingerprint.swap(fingerprint);
        if (mNeighbor)
        {
            mNeighbor->enableNavigation(settingsFile);
            mImpl->mFingerprint += "neighbor-scene-1:" + mNeighbor->fingerprint();
        }
    }

    std::vector<std::array<float, 3>> InteriorActorScene::pathTo(const std::array<float, 3>& destination) const
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        if (!mImpl->mNavigationConfigured) throw std::logic_error("Interior navigation unavailable");
        for (float value : destination)
            if (!std::isfinite(value) || std::abs(value) > 1e7f)
                throw std::invalid_argument("Interior destination outside bounds");
        if (!contains(destination)) throw std::invalid_argument("Travel destination outside processing neighborhood");
        const osg::Vec3f dest(destination[0], destination[1], destination[2]);
        auto& navigator = mImpl->acquireNavigator(mImpl->mActor->mPosition, dest, mImpl->mDoors);
        std::vector<osg::Vec3f> path;
        const auto status = DetourNavigator::findPath(navigator, mImpl->mAgentBounds,
            mImpl->mActor->mPosition, dest,
            mImpl->navigationFlags(),
            {}, 0, {}, std::back_inserter(path));
        if (status != DetourNavigator::Status::Success || path.empty() || path.size() > 2048)
            throw std::invalid_argument("No complete interior navigation path: " + std::string(DetourNavigator::getMessage(status)));
        std::vector<std::array<float, 3>> result;
        for (const auto& point : path) result.push_back({point.x(), point.y(), point.z()});
        return result;
    }

    std::vector<std::array<float, 3>> InteriorActorScene::fleePathgridDestinations() const
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        const auto& position = mImpl->mActor->mPosition;
        ESM::RefId cellId = mImpl->mCells.front();
        if (mImpl->mCells.size() > 1)
        {
            const int x = int(std::floor(position.x() / 8192.f));
            const int y = int(std::floor(position.y() / 8192.f));
            const auto found = std::ranges::find_if(mImpl->mCells, [&](ESM::RefId id) {
                const auto* exterior = id.getIf<ESM::ESM3ExteriorCellRefId>();
                return exterior && exterior->getX() == x && exterior->getY() == y;
            });
            if (found == mImpl->mCells.end()) return {};
            cellId = *found;
        }
        const auto* cell = mImpl->mReferences.getCell(cellId).getCell();
        const auto* pathgrid = mImpl->mStore.get<ESM::Pathgrid>().search(*cell);
        if (!pathgrid || pathgrid->mPoints.empty()) return {};
        if (pathgrid->mPoints.size() > 2048)
            throw std::length_error("Flee pathgrid exceeds bound");
        MWMechanics::PathgridGraph graph(*pathgrid);
        const auto converter = Misc::makeCoordinateConverter(*cell);
        osg::Vec3f local = position;
        converter.toLocal(local);
        const size_t closest = Misc::getClosestPoint(*pathgrid, local);
        std::vector<std::array<float, 3>> result;
        result.reserve(pathgrid->mPoints.size() - 1);
        for (size_t i = 0; i < pathgrid->mPoints.size(); ++i)
        {
            if (i == closest || !graph.isPointConnected(closest, i)) continue;
            auto point = pathgrid->mPoints[i];
            converter.toWorld(point);
            const std::array<float, 3> candidate{float(point.mX), float(point.mY), float(point.mZ)};
            if (candidate != std::array<float, 3>{} && contains(candidate)) result.push_back(candidate);
        }
        return result;
    }

    std::vector<std::array<float, 3>> InteriorActorScene::neighborFleePathgridDestinations(size_t index) const
    {
        const auto* neighbor = mNeighbor.get();
        while (neighbor && index--) neighbor = neighbor->mNeighbor.get();
        if (!neighbor) throw std::out_of_range("Neighbor flee pathgrid index outside bound actors");
        return neighbor->fleePathgridDestinations();
    }

    void InteriorActorScene::travelTo(const std::array<float, 3>& destination, bool retainUnavailable)
    {
        if (retainUnavailable)
        {
            if (!mImpl || !mImpl->mNavigationConfigured) throw std::logic_error("Travel navigation unavailable");
            for (float value : destination)
                if (!std::isfinite(value) || std::abs(value) > 1e7f)
                    throw std::invalid_argument("Travel destination outside bounds");
            if (!contains(destination)) throw std::invalid_argument("Travel destination outside processing neighborhood");
            auto travel = mImpl->mTravel;
            travel.hasDestination = true;
            travel.destination = {destination[0], destination[1], destination[2]};
            MWMechanics::PathFinder path;
            mImpl->rebuildPath(path, mImpl->mActor->mPosition, travel, mImpl->mDoors);
            mImpl->mPath = std::move(path);
            mImpl->mTravel = std::move(travel);
            mImpl->invalidateOwnImage();
            return;
        }
        const auto path = pathTo(destination);
        MWMechanics::PathFinder next;
        for (const auto& point : path) next.addPointToPath({point[0], point[1], point[2]});
        mImpl->mPath = std::move(next);
        mImpl->mTravel.destination = {destination[0], destination[1], destination[2]};
        mImpl->mTravel.hasDestination = true;
        mImpl->invalidateOwnImage();
    }

    bool InteriorActorScene::arrived() const
    { return mImpl ? !mImpl->mTravel.door && mImpl->mPath.checkPathCompleted() : mDormant->arrived; }

    bool InteriorActorScene::contains(const std::array<float, 3>& position) const
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        if (!mImpl->mCells.front().is<ESM::ESM3ExteriorCellRefId>()) return true;
        const auto x = std::floor(double(position[0]) / ESM::Land::REAL_SIZE);
        const auto y = std::floor(double(position[1]) / ESM::Land::REAL_SIZE);
        return std::ranges::any_of(mImpl->mCells, [&](const auto& cell) {
            const auto* exterior = cell.template getIf<ESM::ESM3ExteriorCellRefId>();
            return x == exterior->getX() && y == exterior->getY()
                // Controlled player scenes enable water movement after construction.
                && (mImpl->mWaterNavigation || (mImpl->mActor && mImpl->mActor->mIsPlayer)
                    || position[2] >= mImpl->mCellWater.at(cell));
        });
    }
    bool InteriorActorScene::pathUnavailable() const
    { return mImpl && !mImpl->mPath.isPathConstructed() && !mImpl->mPath.checkPathCompleted(); }

    void InteriorActorScene::bindDoors(std::span<const uint64_t> doors, bool avoidance)
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        if (mImpl->mNavigationConfigured || !mImpl->mDoors.empty() || (doors.empty() && !avoidance)
            || doors.size() > (mImpl->mMultipleDomains ? 16384 : 128))
            throw std::invalid_argument("Actor door binding outside startup bounds");
        const auto& owner = mImpl->geometryOwner();
        std::vector<ActorSceneDoor> bound;
        auto fingerprint = mImpl->mFingerprint + (avoidance ? "npc-door-avoidance-1\n" : "npc-door-contact-1\n");
        uint64_t previousDoor = 0;
        for (auto id : doors)
        {
            if (previousDoor >= id)
                throw std::invalid_argument("Actor door collision identity absent or unordered");
            previousDoor = id;
            const auto found = owner.mOrdinaryDoors.find(id);
            if (mImpl->mStreamedGeometry) fingerprint += std::to_string(id) + '\n';
            if (mImpl->mMultipleDomains && found == owner.mOrdinaryDoors.end()) continue;
            if (found == owner.mOrdinaryDoors.end())
                throw std::invalid_argument("Actor door collision identity absent or unordered");
            bound.push_back({id, owner.mTransforms[found->second].mPosition.rot[2]});
            if (bound.size() > (mImpl->mMultipleDomains ? 4096 : 128))
                throw std::invalid_argument("Local actor door capacity exceeded");
            if (!mImpl->mStreamedGeometry) fingerprint += std::to_string(id) + '\n';
        }
        mImpl->mDoors.swap(bound);
        mImpl->mFingerprint.swap(fingerprint);
        mImpl->mAvoidanceEnabled = avoidance;
        if (mNeighbor) mNeighbor->bindDoors(doors, avoidance);
        for (const auto& scene : mScenery) scene->bindDoors(doors, avoidance);
    }

    ActorDoorContact InteriorActorScene::doorContact(uint64_t door, float proposedAngle, float delta) const
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        const auto bound = std::ranges::find(mImpl->mDoors, door, &ActorSceneDoor::mId);
        if (mImpl->mMultipleDomains && bound == mImpl->mDoors.end())
            for (const auto& scene : mScenery)
                if (scene->mImpl->geometryOwner().mOrdinaryDoors.contains(door)) return scene->doorContact(door, proposedAngle, delta);
        if (mImpl->mMultipleDomains && bound == mImpl->mDoors.end() && mNeighbor)
            return mNeighbor->doorContact(door, proposedAngle, delta);
        if (bound == mImpl->mDoors.end() || !std::isfinite(delta) || std::abs(delta) > osg::PIf / 2)
            throw std::invalid_argument("Actor door query outside domain");
        const auto& owner = mImpl->geometryOwner();
        const auto index = owner.mOrdinaryDoors.at(door);
        auto position = owner.mTransforms[index].mPosition;
        const auto opened = MWWorld::doorMotion(MWWorld::DoorState::Opening, position.rot[2], position.rot[2], 1).mTargetAngle;
        if (!std::isfinite(proposedAngle) || proposedAngle < position.rot[2] || proposedAngle > opened)
            throw std::invalid_argument("Actor door query angle outside authored swing");
        position.rot[2] = proposedAngle;
        btCollisionObject query;
        query.setCollisionShape(owner.mBodies[index]->mObject->getCollisionShape());
        query.setWorldTransform(btTransform(Misc::Convert::toBullet(Misc::Convert::makeOsgQuat(position)),
            Misc::Convert::toBullet(position.asVec3())));
        // All retained NPC hulls obstruct doors, including frozen background NPCs.
        ActorDoorContact result;
        for (const auto& body : owner.mBodies)
        {
            if (!body->mHull) continue;
            MWPhysics::DoorContactResult contact(&query, body->mObject.get(), position.asVec3(), delta);
            mImpl->mWorld.contactPairTest(&query, body->mObject.get(), contact);
            result.mBlocked |= contact.mBlocked;
            result.mSelectedActor |= contact.mBlocked && mImpl->mActor
                && body->mObject.get() == mImpl->mActor->mCollisionObject;
        }
        return result;
    }

    ActorSceneSnapshot InteriorActorScene::navigate(float speed)
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        if (!mImpl->mNavigationConfigured || !std::isfinite(speed) || speed <= 0 || speed > 4096)
            throw std::invalid_argument("Interior navigation speed outside bounds");
        auto frame=std::make_unique<MWPhysics::ActorFrameData>(*mImpl->mActor);
        auto path=mImpl->mPath;
        auto travel=mImpl->mTravel;
        std::vector<uint64_t> contacts;
        mImpl->advance(*frame,path,contacts,travel,ActorMovement{.walkSpeed = speed},mImpl->mDoors);
        ActorSceneSnapshot result{mImpl->mActorId,{frame->mPosition.x(),frame->mPosition.y(),frame->mPosition.z()},
            frame->mIsOnGround,contacts,frame->mRotation.y()};
        mImpl->mActor.swap(frame); std::swap(mImpl->mPath,path); mImpl->mContacts.swap(contacts);
        std::swap(mImpl->mTravel,travel);
        mImpl->updateTransform();
        mImpl->invalidateOwnImage();
        return result;
    }
    ActorSceneSnapshot InteriorActorScene::step(const std::array<float,3>& velocity)
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        auto frame=std::make_unique<MWPhysics::ActorFrameData>(*mImpl->mActor);
        std::vector<uint64_t> contacts;
        mImpl->simulate(*frame,contacts,velocity);
        ActorSceneSnapshot result{mImpl->mActorId,{frame->mPosition.x(),frame->mPosition.y(),frame->mPosition.z()},
            frame->mIsOnGround,contacts,frame->mRotation.y()};
        mImpl->mActor.swap(frame); mImpl->mContacts.swap(contacts); mImpl->updateTransform();
        mImpl->invalidateOwnImage();
        return result;
    }

    struct InteriorActorScene::Prepared::State
    {
        std::shared_ptr<const char> lifetime;
        uint64_t actor;
        std::unique_ptr<MWPhysics::ActorFrameData> frame;
        MWMechanics::PathFinder path;
        std::vector<uint64_t> contacts;
        std::vector<char> bytes;
        std::vector<ActorSceneDoor> doors;
        Impl::Travel travel;
        std::vector<std::pair<std::shared_ptr<const char>, std::vector<ActorSceneDoor>>> sceneryDoors;
        std::vector<char> ownBytes;
    };
    InteriorActorScene::Prepared::Prepared(std::unique_ptr<State> state) : mState(std::move(state)) {}
    InteriorActorScene::Prepared::~Prepared() = default;
    void InteriorActorScene::withPlayerHulls(
        std::span<const std::pair<uint64_t, const Prepared*>> frames, const std::function<void()>& operation)
    {
        struct Restore
        {
            struct Body { btCollisionWorld* world; btCollisionObject* body; btTransform transform; };
            std::vector<Body> bodies;
            ~Restore() { for (auto& value : bodies) {
                value.body->setWorldTransform(value.transform); value.world->updateSingleAabb(value.body);
            } }
        } restore;
        restore.bodies.reserve(frames.size());
        for (const auto& [id, frame] : frames)
        {
            auto& scene = *forPlayer(id).mImpl;
            if (!frame || frame->mState->lifetime != scene.mLifetime)
                throw std::invalid_argument("Player hull candidate differs from scene");
            auto* body = scene.mActor->mCollisionObject;
            restore.bodies.push_back({&scene.mWorld, body, body->getWorldTransform()});
            body->setWorldTransform(scene.actorTransform(*frame->mState->frame));
            scene.mWorld.updateSingleAabb(body);
        }
        operation();
    }
    bool InteriorActorScene::actorPoseClear(uint64_t actor, const std::array<float, 3>& position, float yaw)
    {
        struct Contact final : btCollisionWorld::ContactResultCallback
        {
            bool clear = true;
            btScalar addSingleResult(btManifoldPoint& point, const btCollisionObjectWrapper*, int, int,
                const btCollisionObjectWrapper*, int, int) override
            { if (point.getDistance() < -.1f) clear = false; return 0; }
        } contact;
        contact.m_collisionFilterGroup = MWPhysics::CollisionType_Actor;
        contact.m_collisionFilterMask = MWPhysics::CollisionType_World | MWPhysics::CollisionType_HeightMap
            | MWPhysics::CollisionType_Actor;
        withActorPose(actor, position, yaw, [&] {
            auto& scene = *forActor(actor).mImpl;
            scene.mWorld.contactTest(scene.mActor->mCollisionObject, contact);
        });
        return contact.clear;
    }

    void InteriorActorScene::withActorPose(uint64_t actor, const std::array<float, 3>& position, float yaw,
        const std::function<void()>& operation)
    {
        auto& scene = *forActor(actor).mImpl;
        if (!std::ranges::all_of(position, [](float value) { return std::isfinite(value) && std::abs(value) <= 1e6f; })
            || !std::isfinite(yaw) || std::abs(yaw) > 6.283186f || !contains(position))
            throw std::invalid_argument("Scoped actor pose outside bounds");
        auto* body = scene.mActor->mCollisionObject;
        struct Restore
        {
            btCollisionWorld& world; btCollisionObject* body; btTransform transform;
            ~Restore() { body->setWorldTransform(transform); world.updateSingleAabb(body); }
        } restore{scene.mWorld, body, body->getWorldTransform()};
        auto frame = *scene.mActor;
        frame.mPosition = {position[0], position[1], position[2]}; frame.mRotation.y() = yaw;
        body->setWorldTransform(scene.actorTransform(frame)); scene.mWorld.updateSingleAabb(body);
        operation();
    }

    void InteriorActorScene::withHiddenActors(std::span<const uint64_t> actors, const std::function<void()>& operation)
    {
        struct Restore
        {
            struct Body { btBroadphaseProxy* proxy; int group, mask; };
            std::vector<Body> bodies;
            ~Restore() { for (auto it = bodies.rbegin(); it != bodies.rend(); ++it) {
                it->proxy->m_collisionFilterGroup = it->group;
                it->proxy->m_collisionFilterMask = it->mask;
            } }
        } restore;
        restore.bodies.reserve(actors.size());
        for (auto id : actors)
        {
            auto& scene = hasPlayer(id) ? forPlayer(id) : forActor(id);
            if (!scene.mImpl || !scene.mImpl->mActor) continue;
            auto* body = scene.mImpl->mActor->mCollisionObject;
            auto* proxy = body->getBroadphaseHandle();
            if (!proxy) throw std::invalid_argument("Scoped hull has no collision witness");
            restore.bodies.push_back({proxy, proxy->m_collisionFilterGroup, proxy->m_collisionFilterMask});
            proxy->m_collisionFilterGroup = 0;
            proxy->m_collisionFilterMask = 0;
        }
        operation();
    }
    void InteriorActorScene::prepareSceneryDoors(Prepared& prepared, std::span<const ActorSceneDoor> doors) const
    {
        auto& frames = prepared.mState->sceneryDoors;
        frames.clear();
        for (const auto& scene : mScenery)
        {
            auto local = scene->mImpl->localDoors(doors);
            scene->mImpl->validateDoors(local);
            frames.emplace_back(scene->mImpl->mLifetime, std::move(local));
        }
    }
    ActorSceneSnapshot InteriorActorScene::Prepared::snapshot() const
    {
        const auto& frame = *mState->frame;
        return {mState->actor, {frame.mPosition.x(), frame.mPosition.y(), frame.mPosition.z()},
            frame.mIsOnGround, mState->contacts, frame.mRotation.y(), mState->travel.drowning,
            mState->travel.jumpFlags, mState->travel.landingFall,
            {frame.mInertia.x(), frame.mInertia.y(), frame.mInertia.z()},
            {frame.mLastStuckPosition.x(), frame.mLastStuckPosition.y(), frame.mLastStuckPosition.z()},
            mState->travel.fallHeight, mState->travel.breath, frame.mStuckFrames, frame.mIsOnSlope,
            frame.mWalkingOnWater, 0.f, mState->travel.routine.activeIdle, mState->travel.blockingDoor};
    }
    std::optional<ActorSceneSnapshot> InteriorActorScene::Prepared::neighborSnapshot() const
    { return mNeighbor ? std::optional(mNeighbor->snapshot()) : std::nullopt; }
    std::vector<ActorSceneSnapshot> InteriorActorScene::Prepared::neighborSnapshots() const
    {
        std::vector<ActorSceneSnapshot> result;
        for (auto* adjacent = mNeighbor.get(); adjacent; adjacent = adjacent->mNeighbor.get())
            result.push_back(adjacent->snapshot());
        return result;
    }
    std::span<const char> InteriorActorScene::Prepared::selectedImage() const
    {
        if (!mState->ownBytes.empty())
            return mState->ownBytes;
        return mNeighbor ? splitActorImages(mState->bytes).first : std::span<const char>(mState->bytes);
    }
    std::optional<std::array<float, 3>> InteriorActorScene::Prepared::destination() const
    {
        if (!mState->travel.hasDestination) return {};
        const auto& point = mState->travel.destination;
        return std::array<float, 3>{point.x(), point.y(), point.z()};
    }
    std::span<const char> InteriorActorScene::Prepared::neighborImage(size_t index) const
    {
        auto* next = mNeighbor.get();
        while (next && index--) next = next->mNeighbor.get();
        if (!next) throw std::invalid_argument("Prepared actor index absent");
        return next->selectedImage();
    }

    void InteriorActorScene::setFacing(Prepared& prepared, float yaw) const
    {
        if (!std::isfinite(yaw) || !mImpl || prepared.mState->lifetime != mImpl->mLifetime)
            throw std::invalid_argument("Invalid prepared facing");
        auto& state = *prepared.mState;
        state.frame->mRotation.y() = yaw;
        state.ownBytes.clear();
        state.bytes = mImpl->encode(*state.frame, state.path, state.contacts, state.travel);
        if (prepared.mNeighbor) state.bytes = joinActorImages(state.bytes, prepared.mNeighbor->image());
    }
    std::span<const char> InteriorActorScene::Prepared::image() const { return mState->bytes; }
    bool InteriorActorScene::Prepared::pathUnavailable() const
    { return !mState->path.isPathConstructed() && !mState->path.checkPathCompleted(); }
    bool InteriorActorScene::Prepared::pathCompleted() const
    { return mState->path.checkPathCompleted(); }
    bool InteriorActorScene::Prepared::routineCompleted() const
    { return mState->travel.scriptedWander && mState->travel.routine.package == 1; }
    const std::optional<ESM::AIWander>& InteriorActorScene::Prepared::scriptedWander() const
    { return mState->travel.scriptedWander; }

    std::vector<char> InteriorActorScene::selectedImage() const
    {
        if (!mImpl) return mDormant->image;
        if (!mImpl->mCachedOwnImageValid)
        {
            mImpl->mCachedOwnImage = mImpl->encode(*mImpl->mActor, mImpl->mPath, mImpl->mContacts, mImpl->mTravel);
            mImpl->mCachedOwnImageValid = true;
        }
        return mImpl->mCachedOwnImage;
    }
    std::vector<char> InteriorActorScene::neighborImage() const
    { return mNeighbor ? mNeighbor->selectedImage() : std::vector<char>{}; }
    std::vector<char> InteriorActorScene::neighborImage(size_t index) const
    {
        auto* adjacent = mNeighbor.get();
        while (index-- && adjacent) adjacent = adjacent->mNeighbor.get();
        if (!adjacent) throw std::invalid_argument("Neighbor image index outside bound scene");
        return adjacent->selectedImage();
    }
    std::vector<char> InteriorActorScene::image() const
    {
        auto primary = selectedImage();
        return mNeighbor ? joinActorImages(primary, mNeighbor->image()) : primary;
    }

    std::unique_ptr<InteriorActorScene::Prepared> InteriorActorScene::prepareSelectedRestore(
        std::span<const char> bytes, std::span<const ActorSceneDoor> doors, std::span<const uint64_t> removed, bool scoped)
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        std::vector<ActorSceneDoor> defaultDoors;
        if (doors.empty() && (!mImpl->mDoors.empty() || mNeighbor || !mScenery.empty()))
        {
            for (auto* scene = this; scene; scene = scene->mNeighbor.get())
                defaultDoors.insert(defaultDoors.end(), scene->mImpl->mDoors.begin(), scene->mImpl->mDoors.end());
            for (const auto& scene : mScenery)
                defaultDoors.insert(defaultDoors.end(), scene->mImpl->mDoors.begin(), scene->mImpl->mDoors.end());
            std::ranges::sort(defaultDoors, {}, &ActorSceneDoor::mId);
            defaultDoors.erase(std::unique(defaultDoors.begin(), defaultDoors.end(), [](const auto& a, const auto& b) {
                return a.mId == b.mId; }), defaultDoors.end());
            doors = defaultDoors;
        }
        if (!mNeighbor) return prepareRestore(bytes, doors, removed, scoped);
        const auto combined = joinActorImages(bytes, mNeighbor->image());
        return prepareRestore(combined, doors, removed, scoped);
    }
    std::unique_ptr<InteriorActorScene::Prepared> InteriorActorScene::prepareNeighborRestore(
        std::span<const char> bytes, std::span<const ActorSceneDoor> doors)
    {
        if (!mNeighbor) throw std::invalid_argument("Neighbor restore has no bound actor");
        return prepareRestore(joinActorImages(selectedImage(), bytes), doors);
    }
    std::unique_ptr<InteriorActorScene::Prepared> InteriorActorScene::prepareNeighborRestore(
        size_t index, std::span<const char> bytes, std::span<const ActorSceneDoor> doors, std::span<const uint64_t> removed)
    {
        const auto count = neighborSnapshots().size();
        if (index >= count) throw std::invalid_argument("Neighbor restore index outside bound scene");
        std::vector<std::vector<char>> images;
        for (size_t i = 0; i < count; ++i) images.push_back(neighborImage(i));
        images[index].assign(bytes.begin(), bytes.end());
        auto combined = std::move(images.back());
        for (size_t i = count - 1; i-- > 0; ) combined = joinActorImages(images[i], combined);
        return prepareRestore(joinActorImages(selectedImage(), combined), doors, removed);
    }

    std::vector<char> InteriorActorScene::Impl::encode(const MWPhysics::ActorFrameData& frame,
        const MWMechanics::PathFinder& path, const std::vector<uint64_t>& contacts, const Travel& travel) const
    {
        std::vector<char> bytes;
        const auto word = [&](uint64_t value) { putAreaWord(bytes, value); };
        const auto real = [&](float value) { word(std::bit_cast<uint32_t>(value)); };
        const auto vector = [&](const osg::Vec3f& value) { for (int i=0; i<3; ++i) real(value[i]); };
        word(frame.mIsPlayer ? 4 : travel.scriptedWander ? 7 : mAuthoredAi ? 6 : mWaterNavigation ? 3 : mAvoidanceEnabled ? 2 : 1); word(mActorId);
        vector(frame.mPosition); vector(frame.mInertia); vector(frame.mLastStuckPosition);
        real(frame.mRotation.x()); real(frame.mRotation.y()); real(frame.mOldHeight);
        word(frame.mStuckFrames); word(frame.mIsOnGround); word(frame.mIsOnSlope);
        word(frame.mStandingOn == mWaterObject.get() && mWaterObject ? UINT64_MAX
            : frame.mStandingOn ? identities().at(frame.mStandingOn) : 0);
        word(path.checkPathCompleted()); word(path.getPathSize());
        for (const auto& point : path.getPath()) vector(point);
        word(contacts.size());
        for (auto contact : contacts) word(contact);
        if (mAvoidanceEnabled)
        {
            word(travel.hasDestination); vector(travel.destination);
            word(travel.door); real(travel.avoidance.mDuration); vector(travel.avoidance.mLastPos);
            word(travel.avoidance.mDirection);
            word(std::stoull(Misc::Rng::serialize(travel.random)));
        }
        if (mWaterNavigation)
        {
            real(travel.breath); word(travel.jumpFlags); real(travel.fallHeight);
        }
        if (travel.scriptedWander)
        {
            const auto& w = *travel.scriptedWander;
            word(w.mDistance); word(w.mDuration); word(w.mTimeOfDay); word(w.mShouldRepeat);
            for (auto idle : w.mIdle) word(idle);
        }
        if (mAuthoredAi || travel.scriptedWander)
        {
            const auto& r = travel.routine;
            word(r.package); word(r.finished); word(r.initialized); word(r.moving);
            vector(r.origin); vector(r.destination);
            real(r.remaining); real(r.reaction); real(r.idle); real(r.stuck);
            word(r.originsKnown);
            for (size_t i = 0; i < (travel.scriptedWander ? 1 : mPackages.size()); ++i) vector(r.origins[i]);
            word(r.evasionFrames);
            const auto o = r.obstacle.state();
            word(o.walk); real(o.duration); real(o.initialDistance); word(o.direction);
            vector(o.previous); vector(o.destination);
        }
        if (frame.mIsPlayer) word(frame.mWalkingOnWater);
        return bytes;
    }

    void InteriorActorScene::restore(std::span<const char> bytes)
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        std::vector<ActorSceneDoor> doors;
        for (auto* scene = this; scene; scene = scene->mNeighbor.get())
            doors.insert(doors.end(), scene->mImpl->mDoors.begin(), scene->mImpl->mDoors.end());
        for (const auto& scene : mScenery)
            doors.insert(doors.end(), scene->mImpl->mDoors.begin(), scene->mImpl->mDoors.end());
        std::ranges::sort(doors, {}, &ActorSceneDoor::mId);
        doors.erase(std::unique(doors.begin(), doors.end(), [](const auto& a, const auto& b) {
            return a.mId == b.mId; }), doors.end());
        auto prepared = prepareRestore(bytes, doors);
        install(*prepared);
    }

    std::unique_ptr<InteriorActorScene::Prepared> InteriorActorScene::prepareRestore(
        std::span<const char> bytes, std::span<const ActorSceneDoor> doors, std::span<const uint64_t> removed, bool scoped)
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        const auto allDoors = std::vector<ActorSceneDoor>(doors.begin(), doors.end());
        std::unique_ptr<Prepared> neighbor;
        if (mNeighbor)
        {
            const auto [primary, adjacent] = splitActorImages(bytes);
            neighbor = mNeighbor->prepareRestore(adjacent, doors, removed);
            bytes = primary;
        }
        const auto localDoors = mImpl->localDoors(doors);
        doors = localDoors;
        mImpl->validateDoors(doors);
        if (bytes.size() > 64 * 1024) throw std::invalid_argument("Actor image exceeds bound");
        size_t offset = 0;
        const auto word = [&]() { return getAreaWord(bytes, offset); };
        const auto real = [&]() {
            const auto bits = word();
            const float value = std::bit_cast<float>(uint32_t(bits));
            if (bits > UINT32_MAX || !std::isfinite(value) || std::abs(value) > 1e7f)
                throw std::invalid_argument("Invalid actor image float");
            return value;
        };
        const auto vector = [&]() { const auto x=real(), y=real(), z=real(); return osg::Vec3f(x,y,z); };
        const auto boolean = [&]() { const auto value=word(); if (value>1) throw std::invalid_argument("Invalid actor image boolean"); return bool(value); };
        const auto version = word(), actor = word();
        if ((!(version == 7 && scoped && mImpl->mWaterNavigation && !mImpl->mActor->mIsPlayer)
                && version != (mImpl->mActor->mIsPlayer ? 4 : mImpl->mAuthoredAi ? 6 : mImpl->mWaterNavigation ? 3 : mImpl->mAvoidanceEnabled ? 2 : 1))
            || actor != mImpl->mActorId)
            throw std::invalid_argument("Actor image identity mismatch: version=" + std::to_string(version)
                + " actor=" + std::to_string(actor) + " expected=" + std::to_string(mImpl->mActorId));
        auto frame = std::make_unique<MWPhysics::ActorFrameData>(*mImpl->mActor);
        frame->mPosition = vector(); frame->mInertia = vector(); frame->mLastStuckPosition = vector();
        if (!contains({frame->mPosition.x(), frame->mPosition.y(), frame->mPosition.z()}))
            throw std::invalid_argument("Recovered traveler outside processing neighborhood");
        frame->mRotation.x() = real(); frame->mRotation.y() = real(); frame->mOldHeight = real();
        const auto stuck = word();
        if (stuck > UINT32_MAX) throw std::invalid_argument("Actor stuck counter outside bounds");
        frame->mStuckFrames = unsigned(stuck); frame->mIsOnGround = boolean(); frame->mIsOnSlope = boolean();
        const auto standing = word(); frame->mStandingOn = nullptr;
        if (standing && std::ranges::find(removed, standing) != removed.end()) frame->mIsOnGround = false;
        else if (standing)
        {
            if (standing == UINT64_MAX && mImpl->mWaterNavigation)
                frame->mStandingOn = mImpl->mWaterObject.get();
            else
                for (const auto& [object, id] : mImpl->identities()) if (id == standing) frame->mStandingOn = object;
            if (!frame->mStandingOn || standing == mImpl->mActorId)
                throw std::invalid_argument("Actor support outside scene: actor="
                    + std::to_string(mImpl->mActorId) + " standing=" + std::to_string(standing));
        }
        const bool completed = boolean();
        const auto count = word();
        if (count > 2048 || count > (bytes.size()-offset)/24 || (completed && count))
            throw std::invalid_argument("Actor path outside bounds");
        MWMechanics::PathFinder path;
        // Preserve a constructed empty path through the stock completion rule.
        if (completed)
        {
            if (!mImpl->mNavigationConfigured) throw std::invalid_argument("Actor navigation unavailable");
            path.addPointToPath(frame->mPosition);
            path.updateWaypoints(frame->mPosition, 8, 8);
        }
        for (size_t i=0; i<count; ++i) path.addPointToPath(vector());
        const auto contacts = word();
        if (contacts > MaxContacts || contacts > (bytes.size()-offset)/8) throw std::invalid_argument("Actor contacts outside bounds");
        std::vector<uint64_t> ids;
        for (size_t i=0; i<contacts; ++i)
        {
            const auto id=word();
            if (std::ranges::find(removed, id) != removed.end()) continue;
            if (!std::ranges::any_of(mImpl->identities(), [id](const auto& pair) { return pair.second == id; })
                || std::ranges::find(ids, id) != ids.end()) throw std::invalid_argument("Actor contact outside scene");
            ids.push_back(id);
        }
        auto travel = mImpl->mTravel;
        if (mImpl->mAvoidanceEnabled)
        {
            travel.hasDestination = boolean(); travel.destination = vector();
            travel.door = word(); travel.avoidance.mDuration = real(); travel.avoidance.mLastPos = vector();
            const auto direction = word(), random = word();
            if (!mImpl->mDynamicDestination && !mImpl->mWaterNavigation
                && travel.hasDestination != mImpl->mTravel.hasDestination)
                throw std::invalid_argument("Actor destination presence outside binding");
            if (travel.destination != mImpl->mTravel.destination
                    && (!mImpl->mDynamicDestination && !mImpl->mWaterNavigation
                        || (travel.hasDestination
                            && !contains({travel.destination.x(), travel.destination.y(), travel.destination.z()}))))
                throw std::invalid_argument("Actor destination outside binding: actor=" + std::to_string(actor)
                    + " has_destination=" + std::to_string(travel.hasDestination));
            if (travel.door && std::ranges::find(doors, travel.door, &ActorSceneDoor::mId) == doors.end())
                throw std::invalid_argument("Actor avoidance door outside binding");
            if (travel.avoidance.mDuration < 0 || travel.avoidance.mDuration > 1 || direction > 3
                || random < Misc::Rng::Generator::min() || random > Misc::Rng::Generator::max())
                throw std::invalid_argument("Actor avoidance image outside bounds");
            travel.avoidance.mDirection = int(direction);
            Misc::Rng::deserialize(std::to_string(random), travel.random);
        }
        if (mImpl->mWaterNavigation)
        {
            travel.breath = real();
            const float hold = mImpl->mStore.get<ESM::GameSetting>().find("fHoldBreathTime")->mValue.getFloat();
            if (!(hold > 0.f) || travel.breath < -1.f || travel.breath > hold)
                throw std::invalid_argument("Actor breath timer outside stock bounds");
            travel.drowning = false;
            const auto flags = word();
            if (flags > 3) throw std::invalid_argument("Actor jump flags outside bounds");
            travel.jumpFlags = uint8_t(flags);
            travel.fallHeight = real();
            if (travel.fallHeight < 0.f) throw std::invalid_argument("Actor fall height outside bounds");
        }
        ESM::AIPackage scripted{};
        if (version == 7)
        {
            const auto distance = word(), duration = word(), time = word(), repeat = word();
            if (distance > INT16_MAX || duration > 720 || time > 23 || repeat > 1)
                throw std::invalid_argument("Scripted wander parameters outside bounds");
            scripted.mType = ESM::AI_Wander;
            scripted.mWander = {int16_t(distance), int16_t(duration), uint8_t(time), {}, uint8_t(repeat)};
            for (auto& idle : scripted.mWander.mIdle)
            { const auto v = word(); if (v > 255) throw std::invalid_argument("Scripted wander idle outside bounds"); idle = uint8_t(v); }
            travel.scriptedWander = scripted.mWander;
        }
        const std::span<const ESM::AIPackage> packages = version == 7
            ? std::span<const ESM::AIPackage>(&scripted, 1) : mImpl->mPackages;
        if (version == 6 || version == 7)
        {
            auto& r = travel.routine;
            r.package = word(); r.finished = word(); r.initialized = boolean(); r.moving = boolean();
            r.origin = vector(); r.destination = vector();
            r.remaining = real(); r.reaction = real(); r.idle = real(); r.stuck = real();
            r.originsKnown = word();
            if (r.package > packages.size() || (r.initialized && r.package == packages.size())
                || (r.originsKnown >> packages.size()) || (r.finished >> packages.size()))
                throw std::invalid_argument("Actor routine indices exceed content bounds");
            for (size_t i = 0; i < packages.size(); ++i) r.origins[i] = vector();
            r.evasionFrames = word();
            const auto obstacleWalk = word();
            if (r.evasionFrames > 10 || obstacleWalk > 3) throw std::invalid_argument("Actor obstacle phase outside bounds");
            MWMechanics::ObstacleCheck::State obstacle;
            obstacle.walk = uint8_t(obstacleWalk); obstacle.duration = real(); obstacle.initialDistance = real();
            obstacle.direction = word(); obstacle.previous = vector(); obstacle.destination = vector();
            r.obstacle.restore(obstacle);
            uint64_t repeatMask = 0;
            for (size_t i = 0; i < packages.size(); ++i)
            {
                const auto& p = packages[i];
                const bool repeats = p.mType == ESM::AI_Wander ? p.mWander.mShouldRepeat != 0
                    : p.mType == ESM::AI_Travel ? p.mTravel.mShouldRepeat != 0
                    : (p.mType == ESM::AI_Follow || p.mType == ESM::AI_Escort) ? p.mTarget.mShouldRepeat != 0
                    : p.mType == ESM::AI_Activate ? p.mActivate.mShouldRepeat != 0 : false;
                if (repeats)
                    repeatMask |= uint64_t(1) << i;
                if ((r.originsKnown & (uint64_t(1) << i)) && !mImpl->containsPoint(r.origins[i]))
                    throw std::invalid_argument("Actor routine origin outside bound cells");
            }
            if ((r.originsKnown >> packages.size()) || (r.finished & repeatMask)
                || (r.initialized && (!(r.originsKnown & (uint64_t(1) << r.package)) || r.origin != r.origins[r.package]))
                || (r.package < packages.size() && (r.finished & (uint64_t(1) << r.package)))
                || (r.package == packages.size() && (repeatMask || r.finished != ((uint64_t(1) << packages.size()) - 1))))
                throw std::invalid_argument("Actor routine queue/origins differ from content");
            if ((r.finished >> packages.size()) || r.package > packages.size() || (r.initialized && r.package == packages.size())
                || (!r.initialized && r.moving) || r.remaining < 0 || r.remaining > 32767
                || r.reaction < 0 || r.reaction > .25f || r.idle < 0 || r.idle > 3600
                || r.stuck < 0 || r.stuck > 10
                || (r.initialized && !contains({r.origin.x(), r.origin.y(), r.origin.z()}))
                || (r.moving && !contains({r.destination.x(), r.destination.y(), r.destination.z()})))
                throw std::invalid_argument("Actor routine image outside content/clock bounds");
        }
        if (frame->mIsPlayer) frame->mWalkingOnWater = boolean();
        if (offset != bytes.size()) throw std::invalid_argument("Trailing actor image data");
        auto retained = removed.empty() ? std::vector<char>(bytes.begin(), bytes.end())
            : mImpl->encode(*frame, path, ids, travel);
        auto prepared = std::unique_ptr<Prepared>(new Prepared(std::make_unique<Prepared::State>(Prepared::State{
            mImpl->mLifetime, mImpl->mActorId, std::move(frame), std::move(path), std::move(ids), std::move(retained),
            {doors.begin(), doors.end()}, std::move(travel)})));
        if (neighbor)
        {
            prepared->mState->bytes = joinActorImages(prepared->mState->bytes, neighbor->image());
            prepared->mNeighbor = std::move(neighbor);
        }
        prepareSceneryDoors(*prepared, allDoors);
        return prepared;
    }

    std::unique_ptr<InteriorActorScene::Prepared> InteriorActorScene::prepareNavigation(
        float speed, std::span<const ActorSceneDoor> doors)
    { return prepareNavigation(ActorMovement{.walkSpeed = speed}, doors); }

    std::unique_ptr<InteriorActorScene::Prepared> InteriorActorScene::prepareNavigation(
        const ActorMovement& movement, std::span<const ActorSceneDoor> doors,
        std::optional<std::array<float, 3>> destination)
    { return prepareNavigationFrom(nullptr, movement, doors, destination); }

    std::unique_ptr<InteriorActorScene::Prepared> InteriorActorScene::prepareScopedNavigation(
        std::span<const char> image, const ActorMovement& movement, const std::array<float, 3>& destination)
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        auto before = prepareSelectedRestore(image, {}, {}, true);
        if (movement.wander) bindRoutineAnimations();
        return prepareNavigationFrom(before.get(), movement, mImpl->mDoors,
            (movement.wander || movement.faceYaw) ? std::nullopt : std::optional(destination));
    }

    std::unique_ptr<InteriorActorScene::Prepared> InteriorActorScene::prepareNavigationFrom(
        const Prepared* before, const ActorMovement& movement, std::span<const ActorSceneDoor> doors,
        std::optional<std::array<float, 3>> destination)
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        const auto localDoors = mImpl->localDoors(doors);
        doors = localDoors;
        mImpl->validateDoors(doors);
        if (!mImpl->mNavigationConfigured) throw std::logic_error("Actor navigation unavailable");
        mImpl->validateMovement(movement);
        const auto& initial = before ? *before->mState->frame : *mImpl->mActor;
        auto frame = std::make_unique<MWPhysics::ActorFrameData>(movement.enabled
            ? mImpl->movementFrame(initial, movement) : initial);
        auto path = before ? before->mState->path : mImpl->mPath;
        auto travel = before ? before->mState->travel : mImpl->mTravel;
        travel.landingFall = 0.f;
        travel.blockingDoor = 0;
        if (movement.jumpFlags)
        {
            if (!mImpl->mWaterNavigation || *movement.jumpFlags > 3)
                throw std::invalid_argument("Actor jump control outside movement domain");
            travel.jumpFlags = *movement.jumpFlags;
        }
        auto controls = movement;
        if (destination)
            controls.faceYaw.reset();
        if (movement.resetRoutine)
        {
            travel.routine = {}; travel.scriptedWander.reset(); travel.hasDestination = false; path.clearPath();
        }
        if (movement.wander)
        {
            const auto& w = *movement.wander;
            if (w.mDistance < 0 || w.mDuration < 0 || w.mDuration > 720 || w.mTimeOfDay > 23 || w.mShouldRepeat > 1)
                throw std::invalid_argument("Scripted wander parameters outside bounds");
            if (travel.scriptedWander != movement.wander)
                travel.routine = {};
            travel.scriptedWander = movement.wander;
        }
        else if (travel.scriptedWander)
        { travel.scriptedWander.reset(); travel.routine = {}; }
        if ((movement.authoredAi || movement.wander) && !controls.faceYaw)
        {
            if ((!mImpl->mAuthoredAi && !movement.wander) || !std::isfinite(movement.timeScale)
                || movement.timeScale < 0 || movement.timeScale > 1000)
                throw std::invalid_argument("Actor routine context outside binding");
            if (!destination && movement.walkSpeed > 0)
            {
                ESM::AIPackage scripted{}; scripted.mType = ESM::AI_Wander;
                if (movement.wander) scripted.mWander = *movement.wander;
                destination = mImpl->routineDestination(*frame, path, travel, movement.timeScale, controls,
                    movement.wander ? std::span<const ESM::AIPackage>(&scripted, 1) : mImpl->mPackages, doors);
                if (!destination)
                {
                    controls.walkSpeed = controls.swimSpeed = controls.flySpeed = 0;
                    travel.hasDestination = false;
                    path.clearPath();
                }
            }
        }
        if (mImpl->mAuthoredAi && !movement.authoredAi && !movement.wander && !destination && !controls.faceYaw)
            controls.walkSpeed = controls.swimSpeed = controls.flySpeed = 0;
        if (destination)
        {
            for (float value : *destination)
                if (!std::isfinite(value) || std::abs(value) > 1e7f)
                    throw std::invalid_argument("Interior follow destination outside bounds");
            if (!contains(*destination))
                throw std::invalid_argument("Interior follow destination outside processing neighborhood");
            const osg::Vec3f selected((*destination)[0], (*destination)[1], (*destination)[2]);
            if (!travel.hasDestination || (before ? travel.destination != selected
                    : (travel.destination - selected).length2() > 32.f * 32.f))
            {
                travel.hasDestination = true;
                travel.destination = selected;
                mImpl->rebuildPath(path, frame->mPosition, travel, doors);
            }
        }
        std::vector<uint64_t> contacts;
        if (!controls.faceYaw)
        {
            if (mImpl->mAvoidanceEnabled)
            {
                const auto& owner = mImpl->geometryOwner();
                if (!travel.door)
                    for (const auto& door : doors)
                    {
                        if (door.mAvoid)
                        {
                            travel.door = door.mId;
                            travel.avoidance = {};
                            break;
                        }
                        if (door.mMoving)
                        {
                            const auto it = owner.mOrdinaryDoors.find(door.mId);
                            if (it != owner.mOrdinaryDoors.end())
                            {
                                const osg::Vec3f doorPos = owner.mTransforms[it->second].mPosition.asVec3();
                                if ((doorPos - frame->mPosition).length2() <= 96.f * 96.f)
                                {
                                    travel.door = door.mId;
                                    travel.avoidance = {};
                                    break;
                                }
                            }
                        }
                    }
                // Detect a closed ordinary door blocking a non-wander route so InventoryService can open it.
                if (!controls.authoredAi && travel.hasDestination && !doors.empty())
                {
                    const osg::Vec3f toTarget = (path.isPathConstructed() ? path.getPath().front() : travel.destination)
                        - frame->mPosition;
                    const float targetLen = std::hypot(toTarget.x(), toTarget.y());
                    if (targetLen > 1e-3f)
                    {
                        const float dirX = toTarget.x() / targetLen;
                        const float dirY = toTarget.y() / targetLen;
                        for (const auto& door : doors)
                        {
                            if (door.mMoving) continue;
                            const auto it = owner.mOrdinaryDoors.find(door.mId);
                            if (it == owner.mOrdinaryDoors.end()) continue;
                            const auto& restPos = owner.mTransforms[it->second].mPosition;
                            if (std::abs(door.mAngle - restPos.rot[2]) > 0.1f) continue;
                            const osg::Vec3f delta = restPos.asVec3() - frame->mPosition;
                            const float distSq = delta.x() * delta.x() + delta.y() * delta.y();
                            if (distSq > 128.f * 128.f || std::abs(delta.z()) > 160.f) continue;
                            const float dot = delta.x() * dirX + delta.y() * dirY;
                            if (dot > 0.f)
                            {
                                travel.blockingDoor = door.mId;
                                break;
                            }
                        }
                    }
                }
                bool changed = false;
                for (size_t i = 0; i < doors.size(); ++i)
                    changed |= doors[i].mAngle != mImpl->mDoors[i].mAngle;
                if (!travel.door && travel.hasDestination
                    && (changed || (!path.isPathConstructed() && !path.checkPathCompleted())))
                    mImpl->rebuildPath(path, frame->mPosition, travel, doors);
            }
        }
        // The staged angles participate in stock sweeps/stepping. Restore the
        // committed broadphase even when a solver/allocation exception escapes.
        struct RestoreDoors
        {
            Impl& scene;
            ~RestoreDoors() { scene.applyDoors(scene.mDoors); }
        } restore{*mImpl};
        mImpl->applyDoors(doors);
        mImpl->advance(*frame,path,contacts,travel,controls,doors);
        mImpl->advance(*frame,path,contacts,travel,controls,doors);
        auto bytes = mImpl->encode(*frame,path,contacts,travel);
        return std::unique_ptr<Prepared>(new Prepared(std::make_unique<Prepared::State>(Prepared::State{
            mImpl->mLifetime, mImpl->mActorId, std::move(frame), std::move(path), std::move(contacts), std::move(bytes),
            {doors.begin(), doors.end()}, std::move(travel)})));
    }

    std::unique_ptr<InteriorActorScene::Prepared> InteriorActorScene::prepareControlled(
        const ActorMovement& movement, const std::array<float, 3>& axes, float pitch, float yaw,
        std::span<const ActorSceneDoor> doors)
    {
        if (!mImpl || !movement.enabled) throw std::invalid_argument("Controlled movement unavailable");
        mImpl->validateMovement(movement);
        for (float axis : axes)
            if (!std::isfinite(axis) || std::abs(axis) > 1.f)
                throw std::invalid_argument("Movement controls outside bounds");
        if (!std::isfinite(pitch) || !std::isfinite(yaw) || std::abs(pitch) > 6.283186f
            || std::abs(yaw) > 6.283186f) throw std::invalid_argument("Movement facing outside bounds");
        const auto localDoors = mImpl->localDoors(doors);
        mImpl->validateDoors(localDoors);
        auto frame = std::make_unique<MWPhysics::ActorFrameData>(mImpl->movementFrame(*mImpl->mActor, movement));
        frame->mRotation = {pitch, yaw};
        auto travel = mImpl->mTravel;
        travel.landingFall = 0.f;
        auto path = mImpl->mPath;
        std::vector<uint64_t> contacts;
        struct RestoreDoors { Impl& scene; ~RestoreDoors() { scene.applyDoors(scene.mDoors); } } restore{*mImpl};
        mImpl->applyDoors(localDoors);
        osg::Vec3f direction(axes[0], axes[1], axes[2]);
        if (direction.length2() > 1.f) direction.normalize();
        const float strafeScale = std::abs(direction.x()) > std::abs(direction.y()) * 2.f ? 0.75f : 1.f;
        for (int substep = 0; substep < 2; ++substep)
        {
            auto controls = movement;
            // A release edge launches at most once in this durable tick.
            if (substep) controls.jumpRequested = false;
            mImpl->move(*frame, contacts, direction * (mImpl->movementSpeed(*frame, movement) * strafeScale), controls, travel);
            mImpl->updateBreath(*frame, travel, movement);
        }
        auto bytes = mImpl->encode(*frame, path, contacts, travel);
        return std::unique_ptr<Prepared>(new Prepared(std::make_unique<Prepared::State>(Prepared::State{
            mImpl->mLifetime, mImpl->mActorId, std::move(frame), std::move(path), std::move(contacts),
            std::move(bytes), {localDoors.begin(), localDoors.end()}, std::move(travel)})));
    }

    void InteriorActorScene::prepareNeighborNavigation(Prepared& prepared, float speed,
        std::span<const ActorSceneDoor> doors, std::optional<std::array<float, 3>> destination)
    {
        if (!mNeighbor || !mImpl || prepared.mState->lifetime != mImpl->mLifetime)
            throw std::invalid_argument("Neighbor navigation binding invalid");
        // Both sweeps use the same collision world. The neighbor must see the
        // selected actor's candidate position, while a rejected write must
        // leave the committed broadphase untouched.
        auto* body = mImpl->mActor->mCollisionObject;
        const auto committed = body->getWorldTransform();
        struct RestoreActor
        {
            btCollisionWorld& world;
            btCollisionObject& body;
            btTransform transform;
            ~RestoreActor() { body.setWorldTransform(transform); world.updateSingleAabb(&body); }
        } restore{mImpl->mWorld, *body, committed};
        auto candidate = committed;
        candidate.setOrigin(Misc::Convert::toBullet(prepared.mState->frame->mPosition + mImpl->mActorOffset));
        body->setWorldTransform(candidate);
        mImpl->mWorld.updateSingleAabb(body);
        auto neighbor = mNeighbor->prepareNavigation(ActorMovement{.walkSpeed = speed}, doors, destination);
        prepared.mState->bytes = joinActorImages(
            mImpl->encode(*prepared.mState->frame, prepared.mState->path,
                prepared.mState->contacts, prepared.mState->travel), neighbor->image());
        prepared.mNeighbor = std::move(neighbor);
    }

    void InteriorActorScene::prepareNeighborNavigation(Prepared& prepared, std::span<const ActorMovement> movements,
        std::span<const ActorSceneDoor> doors,
        std::span<const std::optional<std::array<float, 3>>> destinations,
        std::span<const std::optional<std::array<float, 3>>> fleeEnemies, std::span<const uint8_t> active)
    {
        if (!mImpl || prepared.mState->lifetime != mImpl->mLifetime
            || movements.size() != destinations.size() || movements.size() != neighborSnapshots().size()
            || (!fleeEnemies.empty() && fleeEnemies.size() != movements.size())
            || (!active.empty() && active.size() != movements.size()))
            throw std::invalid_argument("Neighbor set navigation binding invalid");
        std::vector<InteriorActorScene*> scenes{this};
        for (auto* next = mNeighbor.get(); next; next = next->mNeighbor.get()) scenes.push_back(next);
        struct RestoreBodies
        {
            struct Body { btCollisionWorld* world; btCollisionObject* body; btTransform transform; };
            std::vector<Body> bodies;
            ~RestoreBodies()
            {
                for (auto& [world, body, transform] : bodies)
                { body->setWorldTransform(transform); world->updateSingleAabb(body); }
            }
        } restore;
        Prepared* parent = &prepared;
        for (size_t i = 0; i < movements.size(); ++i)
        {
            auto* previous = scenes[i]->mImpl->mActor->mCollisionObject;
            restore.bodies.push_back({&scenes[i]->mImpl->mWorld, previous, previous->getWorldTransform()});
            auto candidate = scenes[i]->mImpl->actorTransform(*parent->mState->frame);
            previous->setWorldTransform(candidate);
            scenes[i]->mImpl->mWorld.updateSingleAabb(previous);
            parent->mNeighbor = !active.empty() && !active[i]
                ? scenes[i + 1]->prepareRetained(doors)
                : scenes[i + 1]->prepareNavigation(movements[i], doors, destinations[i]);
            if ((active.empty() || active[i]) && !fleeEnemies.empty() && fleeEnemies[i]
                && (!destinations[i] || parent->mNeighbor->pathUnavailable()))
                parent->mNeighbor = scenes[i + 1]->prepareBlindRun(movements[i], doors, *fleeEnemies[i]);
            parent = parent->mNeighbor.get();
        }
        std::vector<Prepared*> frames{&prepared};
        for (auto* next = prepared.mNeighbor.get(); next; next = next->mNeighbor.get())
            frames.push_back(next);
        // Build the nested [Magic, ownLen, tailLen, ownBytes, ...] chain in ONE
        // O(N) pass instead of O(N^2) tail-to-head vector copies, storing each
        // node's own bytes in ownBytes so neighborImage() stays O(1).
        std::vector<std::span<const char>> ownSlices(frames.size());
        std::vector<std::vector<char>> ownedStorage(frames.size());
        for (size_t i = 0; i < frames.size(); ++i)
        {
            auto& st = *frames[i]->mState;
            if (i == 0 && !st.bytes.empty() && st.bytes.size() >= 24)
            {
                size_t probe = 0;
                if (getAreaWord(st.bytes, probe) == NeighborImageMagic)
                {
                    ownedStorage[i] = scenes[i]->mImpl->encode(*st.frame, st.path, st.contacts, st.travel);
                    st.ownBytes = ownedStorage[i];
                    ownSlices[i] = st.ownBytes;
                    continue;
                }
            }
            if (!st.ownBytes.empty())
                ownSlices[i] = st.ownBytes;
            else if (!st.bytes.empty())
            {
                st.ownBytes = st.bytes;
                ownSlices[i] = st.ownBytes;
            }
            else
            {
                ownedStorage[i] = scenes[i]->mImpl->encode(*st.frame, st.path, st.contacts, st.travel);
                st.ownBytes = ownedStorage[i];
                ownSlices[i] = st.ownBytes;
            }
        }
        if (frames.size() == 1)
        {
            prepared.mState->bytes.assign(ownSlices[0].begin(), ownSlices[0].end());
            return;
        }
        std::vector<size_t> tailSize(frames.size(), 0);
        tailSize.back() = ownSlices.back().size();
        for (size_t i = frames.size() - 1; i-- > 0; )
        {
            if (ownSlices[i].empty() || tailSize[i + 1] == 0
                || ownSlices[i].size() > MaxSceneImageBytes - 24
                || tailSize[i + 1] > MaxSceneImageBytes - 24 - ownSlices[i].size())
                throw std::invalid_argument("Neighbor actor image exceeds bound");
            tailSize[i] = 24 + ownSlices[i].size() + tailSize[i + 1];
        }
        std::vector<char> combined;
        combined.reserve(tailSize[0]);
        for (size_t i = 0; i + 1 < frames.size(); ++i)
        {
            putAreaWord(combined, NeighborImageMagic);
            putAreaWord(combined, ownSlices[i].size());
            putAreaWord(combined, tailSize[i + 1]);
            combined.insert(combined.end(), ownSlices[i].begin(), ownSlices[i].end());
        }
        combined.insert(combined.end(), ownSlices.back().begin(), ownSlices.back().end());
        prepared.mState->bytes.swap(combined);
    }

    std::unique_ptr<InteriorActorScene::Prepared> InteriorActorScene::prepareBlindRun(
        const ActorMovement& movement, std::span<const ActorSceneDoor> doors,
        const std::array<float, 3>& enemy)
    {
        if (!mImpl || !mImpl->mNavigationConfigured) throw std::logic_error("Flee movement unavailable");
        const auto localDoors = mImpl->localDoors(doors);
        doors = localDoors;
        mImpl->validateDoors(doors);
        for (float value : enemy)
            if (!std::isfinite(value) || std::abs(value) > 1e7f)
                throw std::invalid_argument("Flee enemy position outside bounds");
        if (!movement.enabled) throw std::invalid_argument("Flee movement disabled");
        mImpl->validateMovement(movement);
        auto frame = std::make_unique<MWPhysics::ActorFrameData>(mImpl->movementFrame(*mImpl->mActor, movement));
        auto path = mImpl->mPath;
        auto travel = mImpl->mTravel;
        travel.landingFall = 0.f;
        if (movement.jumpFlags)
        {
            if (!mImpl->mWaterNavigation || *movement.jumpFlags > 3)
                throw std::invalid_argument("Actor jump control outside movement domain");
            travel.jumpFlags = *movement.jumpFlags;
        }
        std::vector<uint64_t> contacts;
        struct RestoreDoors
        {
            Impl& scene;
            ~RestoreDoors() { scene.applyDoors(scene.mDoors); }
        } restore{*mImpl};
        mImpl->applyDoors(doors);
        for (int step = 0; step < 2; ++step)
        {
            frame->mRotation.y() = std::atan2(frame->mPosition.x() - enemy[0],
                frame->mPosition.y() - enemy[1]);
            mImpl->move(*frame, contacts, {0, mImpl->movementSpeed(*frame, movement), 0}, movement, travel);
            mImpl->updateBreath(*frame, travel, movement);
        }
        auto bytes = mImpl->encode(*frame, path, contacts, travel);
        return std::unique_ptr<Prepared>(new Prepared(std::make_unique<Prepared::State>(Prepared::State{
            mImpl->mLifetime, mImpl->mActorId, std::move(frame), std::move(path), std::move(contacts),
            std::move(bytes), {doors.begin(), doors.end()}, std::move(travel)})));
    }

    std::unique_ptr<InteriorActorScene::Prepared> InteriorActorScene::prepareRetained(
        std::span<const ActorSceneDoor> doors) const
    {
        if (!mImpl) throw std::logic_error("Actor scene is unloaded");
        const auto localDoors = mImpl->localDoors(doors);
        mImpl->validateDoors(localDoors);
        auto frame = std::make_unique<MWPhysics::ActorFrameData>(*mImpl->mActor);
        auto path = mImpl->mPath;
        auto contacts = mImpl->mContacts;
        auto travel = mImpl->mTravel;
        const bool transientCleared = (travel.landingFall != 0.f || travel.drowning);
        travel.landingFall = 0.f;
        travel.drowning = false;
        std::vector<char> bytes;
        if (!transientCleared && mImpl->mCachedOwnImageValid)
            bytes = mImpl->mCachedOwnImage;
        else
        {
            bytes = mImpl->encode(*frame, path, contacts, travel);
            if (!transientCleared)
            {
                mImpl->mCachedOwnImage = bytes;
                mImpl->mCachedOwnImageValid = true;
            }
        }
        return std::unique_ptr<Prepared>(new Prepared(std::make_unique<Prepared::State>(Prepared::State{
            mImpl->mLifetime, mImpl->mActorId, std::move(frame), std::move(path), std::move(contacts),
            std::move(bytes), {localDoors.begin(), localDoors.end()}, std::move(travel)})));
    }
    bool InteriorActorScene::canInstall(const Prepared& prepared) const noexcept
    {
        if (prepared.mState->travel.scriptedWander) return false;
        if (!mImpl || prepared.mState->lifetime != mImpl->mLifetime
            || prepared.mState->sceneryDoors.size() != mScenery.size()
            || (mNeighbor && (!prepared.mNeighbor || !mNeighbor->canInstall(*prepared.mNeighbor)))) return false;
        for (size_t i = 0; i < mScenery.size(); ++i)
            if (prepared.mState->sceneryDoors[i].first != mScenery[i]->mImpl->mLifetime) return false;
        return true;
    }

    void InteriorActorScene::install(Prepared& prepared) noexcept
    {
        auto& state = *prepared.mState;
        assert(canInstall(prepared));
        mImpl->mActor.swap(state.frame); std::swap(mImpl->mPath, state.path); mImpl->mContacts.swap(state.contacts);
        mImpl->mDoors.swap(state.doors);
        std::swap(mImpl->mTravel, state.travel);
        mImpl->applyDoors(mImpl->mDoors);
        mImpl->updateTransform();
        mImpl->invalidateOwnImage();
        if (mNeighbor) mNeighbor->install(*prepared.mNeighbor);
        for (size_t i = 0; i < mScenery.size(); ++i)
        {
            auto& scene = *mScenery[i]->mImpl;
            scene.mDoors.swap(state.sceneryDoors[i].second);
            scene.applyDoors(scene.mDoors);
        }
    }

}
