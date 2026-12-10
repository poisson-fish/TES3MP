#include "actor_processing_regions.hpp"
#include <apps/openmw/mwmechanics/jump.hpp>
#include <tes3mp/test_support/test_runner.hpp>
#include <apps/openmw/mwmechanics/dooravoidance.hpp>
#include <apps/openmw/mwclass/npcmovement.hpp>
#include <apps/openmw/mwmechanics/breathing.hpp>
#include <apps/openmw/mwmechanics/steering.hpp>
#include <apps/openmw/mwphysics/collisiontype.hpp>
#include <apps/openmw/mwphysics/movementdata.hpp>
#include <apps/openmw/mwphysics/movementsolver.hpp>
#include <apps/openmw/mwphysics/actorconvexcallback.hpp>
#include <apps/openmw/mwphysics/projectileconvexcallback.hpp>
#include <apps/openmw/mwphysics/actorshape.hpp>
#include <apps/openmw/mwphysics/doorcontact.hpp>

#include <BulletCollision/BroadphaseCollision/btDbvtBroadphase.h>
#include <BulletCollision/CollisionDispatch/btCollisionWorld.h>
#include <BulletCollision/CollisionDispatch/btDefaultCollisionConfiguration.h>
#include <BulletCollision/CollisionShapes/btBoxShape.h>
#include <BulletCollision/CollisionShapes/btCylinderShape.h>
#include <BulletCollision/CollisionShapes/btStaticPlaneShape.h>

#include <algorithm>
#include <cmath>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace
{
    void require(bool value, const char* message)
    {
        if (!value)
            throw std::runtime_error(message);
    }

    // Synthetic collision geometry only. No Environment, World, player,
    // renderer, inventory or independent movement implementation is installed.
    class Scene
    {
        struct Body
        {
            std::unique_ptr<btCollisionShape> mShape;
            btCollisionObject mObject;
        };
        btDefaultCollisionConfiguration mConfiguration;
        btCollisionDispatcher mDispatcher{ &mConfiguration };
        btDbvtBroadphase mBroadphase;
        btCollisionWorld mWorld{ &mDispatcher, &mBroadphase, &mConfiguration };
        std::vector<std::unique_ptr<Body>> mBodies;

        btCollisionObject* add(std::unique_ptr<btCollisionShape> shape, const btVector3& center, int group)
        {
            auto body = std::make_unique<Body>();
            body->mShape = std::move(shape);
            if (group == MWPhysics::CollisionType_Actor)
            {
                body->mShape->setMargin(.001);
                body->mObject.setCollisionFlags(btCollisionObject::CF_KINEMATIC_OBJECT);
                body->mObject.setActivationState(DISABLE_DEACTIVATION);
            }
            body->mObject.setCollisionShape(body->mShape.get());
            body->mObject.setWorldTransform(btTransform(btQuaternion::getIdentity(), center));
            auto* object = &body->mObject;
            mBodies.push_back(std::move(body));
            mWorld.addCollisionObject(object, group, MWPhysics::CollisionType_World | MWPhysics::CollisionType_Actor);
            return object;
        }

    public:
        Scene() { box({ 1000, 1000, 10 }, { 0, 0, -10 }); }
        ~Scene()
        {
            for (auto& body : mBodies)
                mWorld.removeCollisionObject(&body->mObject);
        }

        void box(const btVector3& halfExtents, const btVector3& center)
        {
            add(std::make_unique<btBoxShape>(halfExtents), center, MWPhysics::CollisionType_World);
        }

        void water(float level)
        {
            add(std::make_unique<btStaticPlaneShape>(btVector3(0, 0, 1), level),
                {0, 0, 0}, MWPhysics::CollisionType_Water);
        }

        MWPhysics::ActorFrameData actor(const osg::Vec3f& position = { 0, 0, 1 }, float slowFall = 1.f,
            float water = -std::numeric_limits<float>::max(), float swim = -std::numeric_limits<float>::max(),
            bool waterWalking = false)
        {
            auto* object = add(std::make_unique<btCylinderShapeZ>(btVector3(16, 16, 32)),
                { position.x(), position.y(), position.z() + 32 }, MWPhysics::CollisionType_Actor);
            return { .mPosition = position,
                .mIsOnGround = position.z() == 1.f,
                .mCollisionObject = object,
                .mSwimLevel = swim,
                .mSlowFall = slowFall,
                .mWaterlevel = water,
                .mHalfExtentsZ = 32.f,
                .mWasOnGround = position.z() == 1.f,
                .mWaterCollision = waterWalking };
        }

        void step(MWPhysics::ActorFrameData& actor, const MWPhysics::WorldFrameData& world = {},
            MWPhysics::CollisionEffects& effects = MWPhysics::stockCollisionEffects())
        {
            // Same ordering and 60 Hz step as stock physics. Installation here
            // updates only this fixture's body; it is not a server transaction.
            MWPhysics::MovementSolver::unstuck(actor, &mWorld);
            MWPhysics::MovementSolver::move(actor, 1.f / 60.f, &mWorld, world, effects);
            auto transform = actor.mCollisionObject->getWorldTransform();
            transform.setOrigin({ actor.mPosition.x(), actor.mPosition.y(), actor.mPosition.z() + actor.mHalfExtentsZ });
            actor.mCollisionObject->setWorldTransform(transform);
            mWorld.updateSingleAabb(actor.mCollisionObject);
            require(std::isfinite(actor.mPosition.x()) && std::isfinite(actor.mPosition.y())
                    && std::isfinite(actor.mPosition.z()),
                "Stock movement produced nonfinite position");
        }
    };

    class RecordedEffects final : public MWPhysics::CollisionEffects
    {
    public:
        std::vector<const btCollisionObject*> mContacts;
        std::vector<std::pair<const btCollisionObject*, const btCollisionObject*>> mHits;
        const btCollisionObject* mInvalid = nullptr;
        const btCollisionObject* mCaster = nullptr;
        bool mActive = true;
        bool mWater = false;
        void objectCollision(const btCollisionObject* object, bool player) override
        {
            require(!player, "NPC collision was attributed to the player");
            mContacts.push_back(object);
        }
        bool projectileActive(const btCollisionObject*) const override { return mActive; }
        bool validProjectileTarget(const btCollisionObject*, const btCollisionObject* target) const override
        { return target != mInvalid; }
        const btCollisionObject* projectileCaster(const btCollisionObject*) const override { return mCaster; }
        void hit(const btCollisionObject* projectile, const btCollisionObject* target, const btVector3&, const btVector3&) override
        { mHits.emplace_back(projectile, target); }
        void hitWater(const btCollisionObject*) override { mWater = true; }
    };

    void collisionEffects()
    {
        Scene wall;
        wall.box({500,20,150}, {0,180,150});
        auto actor = wall.actor();
        RecordedEffects journal;
        actor.mMovement = {0,120,0};
        for (int i = 0; i < 180; ++i) wall.step(actor, {}, journal);
        require(!journal.mContacts.empty() && actor.mPosition.y() < 145,
            "Detached movement did not journal its object contacts");

        btCollisionObject source, target, caster;
        btBroadphaseProxy proxy;
        target.setBroadphaseHandle(&proxy);
        // Opaque non-engine user data must never be interpreted by either callback.
        int sentinel = 17;
        source.setUserPointer(&sentinel);
        target.setUserPointer(&sentinel);
        proxy.m_collisionFilterGroup = MWPhysics::CollisionType_Projectile;
        btCollisionWorld::LocalConvexResult hit(&target, nullptr, {0,-1,0}, {0,10,0}, .5f);
        MWPhysics::ActorConvexCallback sweep(&source, {0,-1,0}, 0, nullptr, journal);
        sweep.addSingleResult(hit, true);
        require(journal.mHits.size() == 1 && journal.mHits.back() == std::pair(&target, &source),
            "Actor sweep did not route projectile contact");
        journal.mActive = false;
        sweep.addSingleResult(hit, true);
        journal.mActive = true;
        journal.mInvalid = &source;
        sweep.addSingleResult(hit, true);
        require(journal.mHits.size() == 1, "Inactive or invalid projectile contact leaked an effect");
        journal.mInvalid = nullptr;
        journal.mCaster = &caster;
        MWPhysics::ProjectileConvexCallback projectile(&caster, &source, {0,0,0}, {0,20,0}, journal);
        projectile.addSingleResult(hit, true);
        require(journal.mHits.size() == 3 && journal.mHits.back() == std::pair(&source, &target),
            "Projectile pair did not route both hits");
        proxy.m_collisionFilterGroup = MWPhysics::CollisionType_Water;
        projectile.addSingleResult(hit, true);
        require(journal.mWater && sentinel == 17, "Water contact or collision isolation failed");
        target.setBroadphaseHandle(nullptr);

        const auto cylinder = MWPhysics::makeActorShape({16,16,32}, {0,0,32}, DetourNavigator::CollisionShapeType::Cylinder);
        const auto box = MWPhysics::makeActorShape({16,32,32}, {0,0,32}, DetourNavigator::CollisionShapeType::Cylinder);
        const auto offset = MWPhysics::makeActorShape({16,16,32}, {1,0,32}, DetourNavigator::CollisionShapeType::Cylinder);
        require(cylinder.mShape->getShapeType() == CYLINDER_SHAPE_PROXYTYPE && cylinder.mRotationallyInvariant
            && box.mShape->getShapeType() == BOX_SHAPE_PROXYTYPE && !box.mRotationallyInvariant
            && !offset.mRotationallyInvariant, "Stock actor hull selection changed");
    }

    void actorGeometry()
    {
        Resource::BulletShape shape;
        shape.mCollisionBox = {{16, 24, 40}, {1, 2, 40}};
        require(MWPhysics::actorCollisionBox(shape, false).mExtents == osg::Vec3f(16, 24, 40)
            && MWPhysics::actorCollisionBox(shape, true).mCenter == osg::Vec3f(1, 2, 40),
            "Authored actor geometry changed");
        shape.mCollisionBox = {};
        shape.mCollisionShape.reset(new btBoxShape({12, 18, 25}));
        const auto creature = MWPhysics::actorCollisionBox(shape, false);
        require((creature.mExtents - osg::Vec3f(12, 18, 25)).length() < .001f
            && creature.mCenter == osg::Vec3f(0, 0, creature.mExtents.z())
            && MWPhysics::actorCollisionBox(shape, true).mExtents.length2() == 0,
            "Creature mesh fallback changed or generated an NPC body hull");
        shape.mCollisionShape.reset();
        require(MWPhysics::actorCollisionBox(shape, false).mExtents.length2() == 0,
            "Missing actor geometry acquired invented bounds");
    }

    void collision()
    {
        Scene wall;
        wall.box({ 500, 20, 150 }, { 0, 180, 150 });
        auto blocked = wall.actor();
        blocked.mMovement = { 0, 120, 0 };
        for (int i = 0; i < 180; ++i)
            wall.step(blocked);
        require(blocked.mPosition.y() > 135 && blocked.mPosition.y() < 145,
            "Actor failed to approach/stop at the wall");
        require(blocked.mIsOnGround && std::abs(blocked.mPosition.z() - 1.f) < 1.f,
            "Wall contact lost grounded state");
        blocked.mMovement = { 60, 120, 0 };
        for (int i = 0; i < 120; ++i)
            wall.step(blocked);
        require(blocked.mPosition.x() > 100 && blocked.mPosition.y() < 145,
            "Actor did not slide along the wall");

        Scene stairs;
        stairs.box({ 100, 30, 10 }, { 0, 90, 10 });
        auto walker = stairs.actor();
        walker.mMovement = { 0, 120, 0 };
        float highest = walker.mPosition.z();
        for (int i = 0; i < 120; ++i)
        {
            stairs.step(walker);
            highest = std::max(highest, walker.mPosition.z());
        }
        require(highest > 20 && highest < 23 && walker.mPosition.y() > 220,
            "Stock step-up failed to cross a walkable obstacle");
        require(walker.mIsOnGround && walker.mPosition.z() < 2,
            "Stock step-down failed to return to the floor");

        Scene actors;
        const auto obstacle = actors.actor({ 0, 180, 1 });
        auto approaching = actors.actor();
        approaching.mMovement = { 0, 120, 0 };
        for (int i = 0; i < 180; ++i)
            actors.step(approaching);
        require(approaching.mPosition.y() > 138 && approaching.mPosition.y() < 149
                && approaching.mPosition.z() < 2,
            "Actor collision passed through or climbed another actor");
        require(obstacle.mPosition == osg::Vec3f(0, 180, 1), "Collision moved the stationary actor frame");
    }

    float travel(const MWPhysics::WorldFrameData& weather)
    {
        Scene scene;
        auto actor = scene.actor();
        actor.mMovement = { 0, 120, 0 };
        for (int i = 0; i < 60; ++i)
            scene.step(actor, weather);
        return actor.mPosition.y();
    }

    void environment()
    {
        require(std::abs(travel({}) - 120.f) < .01f, "Calm movement changed");
        require(std::abs(travel({ true, { 0, 1, 0 }, .5f }) - 180.f) < .01f,
            "Storm multiplier was not supplied by the caller");
        require(std::abs(travel({ true, { 0, -1, 0 }, .5f }) - 60.f) < .01f,
            "Movement against the storm did not slow down");
        require(std::abs(travel({ true, { 0, 1, 0 }, .25f }) - 150.f) < .01f,
            "Movement retained another world's storm setting");
        require(std::abs(travel({ false, { 0, 1, 0 }, .5f }) - 120.f) < .01f,
            "Inactive storm affected movement");

        Scene falling;
        auto normal = falling.actor({ -100, 0, 200 });
        auto slow = falling.actor({ 100, 0, 200 }, .5f);
        falling.step(normal);
        falling.step(slow);
        require(normal.mInertia.z() < 0 && std::abs(slow.mInertia.z() * 2 - normal.mInertia.z()) < .001f,
            "Caller-provided slow fall did not affect stock gravity");
        for (int i = 0; i < 120; ++i)
            falling.step(normal);
        require(normal.mIsOnGround && std::abs(normal.mPosition.z() - 1.f) < 1.f,
            "Falling actor did not land on the floor");
    }

    void movementRules()
    {
        const float empty = MWClass::normalizedEncumbrance(0.f, 0.f);
        const float burdened = MWClass::normalizedEncumbrance(120.f, 100.f);
        const float feathered = MWClass::normalizedEncumbrance(40.f, 100.f);
        require(empty == 0.f && burdened > 1.f && feathered == .4f,
            "Stock burden/feather encumbrance boundary changed");
        const float walk = MWClass::npcWalkSpeed(50, feathered, 100, 200, .5f);
        const float heavy = MWClass::npcWalkSpeed(50, burdened, 100, 200, .5f);
        require(walk > heavy && walk == 120.f,
            "Stock movement no longer uses encumbrance and Speed");
        const float swim = MWClass::npcSwimSpeed(walk, 20, 50, 1, 1);
        require(swim == 216.f && MWClass::npcFlySpeed(50, 20, feathered, 100, 200, .5f) > 0,
            "SwiftSwim or Levitate no longer enters stock speed rules");
        require(MWClass::npcJumpSpeed(feathered, 40, 20, 1, false, 1, 1, 1, 1, 1, -100)
                > MWClass::npcJumpSpeed(feathered, 40, 0, 1, false, 1, 1, 1, 1, 1, -100)
            && MWClass::npcSlowFall(100) == .5f,
            "Jump or SlowFall magnitude no longer enters stock movement rules");
        Scene scene;
        auto normal = scene.actor({-100, 0, 200});
        auto slowed = scene.actor({100, 0, 200}, MWClass::npcSlowFall(100));
        scene.step(normal); scene.step(slowed);
        require(std::abs(slowed.mInertia.z() * 2 - normal.mInertia.z()) < .001f,
            "Shared SlowFall rule diverged from the stock solver");
        Scene jumping;
        auto low = jumping.actor({-100, 0, 1});
        auto high = jumping.actor({100, 0, 1});
        low.mMovement.z() = 120;
        high.mMovement.z() = 120 + 20 * 64 / 3.f;
        jumping.step(low); jumping.step(high);
        require(high.mPosition.z() > low.mPosition.z() + 5.f,
            "Jump impulse did not enter the stock solver");
        Scene wet;
        wet.water(80);
        auto walking = wet.actor({-100, 0, 120}, 1, 80, 48, true);
        auto sinking = wet.actor({100, 0, 120}, 1, 80, 48);
        walking.mCollisionObject->getBroadphaseHandle()->m_collisionFilterMask |= MWPhysics::CollisionType_Water;
        for (int i = 0; i < 100; ++i) { wet.step(walking); wet.step(sinking); }
        require(walking.mWalkingOnWater && walking.mIsOnGround
            && walking.mPosition.z() > sinking.mPosition.z() + 30.f,
            "WaterWalking did not bind the stock water collision plane");
        auto swimmer = wet.actor({0, 100, 20}, 1, 160, 128);
        swimmer.mMovement = {0, MWClass::npcSwimSpeed(100, 20, 50, 1, 1), 0};
        for (int i = 0; i < 60; ++i) wet.step(swimmer);
        require(std::abs(swimmer.mPosition.y() - 280.f) < 1.f,
            "SwiftSwim did not enter the stock underwater solver");
        const auto breath = MWMechanics::advanceBreath(-1, 2, .5f, true, false, false);
        require(breath.remaining == 1.5f && !breath.drowning
            && MWMechanics::advanceBreath(breath.remaining, 2, 2, true, false, false).drowning
            && MWMechanics::advanceBreath(0, 2, .5f, true, false, true).remaining == 2.f
            && MWMechanics::advanceBreath(2, 2, .5f, false, true, false).drowning,
            "WaterBreathing no longer suspends the stock drowning timer");
    }

    void doorAvoidance()
    {
        Misc::Rng::Generator random(7), expected(7);
        MWMechanics::DoorAvoidance state;
        const osg::Vec3f actor(60, -32, 1), door(0, 0, 0);
        const auto angle = state.update(actor, door, true, .5f, random);
        require(angle && std::abs(*angle - std::atan2(60.f, -32.f)) < .0001f,
            "Avoidance did not turn away from the door pivot");
        require(random == expected, "Unstuck avoidance consumed randomness");
        require(!state.update(actor + osg::Vec3f(11, 0, 0), door, true, .51f, random),
            "Moving NPC did not finish its one-second retreat");
        state = {};
        state.update(actor, door, true, .5f, random);
        const int direction = Misc::Rng::rollDice(4, expected);
        require(state.update(actor, door, true, .51f, random).has_value()
            && state.mDuration == 1 && state.mDirection == direction && random == expected,
            "Stuck avoidance did not use the caller's stock random stream");
        require(!state.update(actor, door, false, 1.f / 60, random), "Idle door did not end avoidance");
        const auto turn = MWMechanics::smoothTurnStep(0, osg::PIf, 120, 1.f / 60, false, .01f);
        require(!turn.mComplete && std::abs(std::abs(turn.mRotation) - osg::DegreesToRadians(15.f)) < .0001f,
            "Avoidance steering lost stock angular speed");
        require(MWMechanics::smoothTurnStep(0, .01f, 120, 1.f / 60, false, .02f).mComplete,
            "Stock turning tolerance did not complete");
    }

    void jumpFall()
    {
        using MWMechanics::forceJumpRequested;
        require(forceJumpRequested(true, false, false, true, false, false)
            && !forceJumpRequested(false, true, false, true, false, false)
            && forceJumpRequested(false, true, true, true, false, false), "Stock force jump/move decisions changed");
        require(!forceJumpRequested(true, true, true, false, false, false)
            && !forceJumpRequested(true, true, true, true, true, false)
            && !forceJumpRequested(true, true, true, true, false, true), "Stock air/water/flight jump gate changed");
        const auto trajectory = [&](float launch, float slowFall) {
            Scene scene; auto actor = scene.actor({0, 0, 1}, slowFall);
            float apex = 1.f; bool descending = false, landed = false;
            for (unsigned frame = 0; frame < 300; ++frame)
            {
                actor.mMovement = MWMechanics::jumpMovement({0, 100, 0}, launch, frame == 0,
                    actor.mIsOnGround, false, false, false, .5f);
                const float previous = actor.mPosition.z(); scene.step(actor);
                apex = std::max(apex, actor.mPosition.z());
                descending |= actor.mPosition.z() < previous;
                if (descending && actor.mIsOnGround) { landed = true; break; }
                if (frame == 40) require(actor.mPosition.y() > 0.f, "AI jump omitted horizontal navigation motion");
            }
            require(landed, "Stock jump/fall did not return to the ground");
            return apex;
        };
        const float plain = trajectory(180.f, 1.f), boosted = trajectory(500.f, 1.f);
        require(boosted > plain * 2.f, "Jump launch magnitude did not increase actual height");
        Scene plainScene, slowScene;
        auto plainFall = plainScene.actor({0, 0, 300}), slowFall = slowScene.actor({0, 0, 300}, .5f);
        for (unsigned frame = 0; frame < 30; ++frame) { plainScene.step(plainFall); slowScene.step(slowFall); }
        require(slowFall.mPosition.z() > plainFall.mPosition.z() + 20.f, "SlowFall did not slow actual descent");
        const float hurt = MWMechanics::fallDamage(500.f, 20.f, 0.f, 100.f, 1.f, .01f, 0.f, .1f);
        require(hurt > MWMechanics::fallDamage(500.f, 20.f, 30.f, 100.f, 1.f, .01f, 0.f, .1f)
            && MWMechanics::fallDamage(99.f, 20.f, 0.f, 100.f, 1.f, .01f, 0.f, .1f) == 0.f,
            "Stock Jump fall protection/minimum changed");
    }

    void doorContact()
    {
        btDefaultCollisionConfiguration configuration;
        btCollisionDispatcher dispatcher(&configuration);
        btDbvtBroadphase broadphase;
        btCollisionWorld world(&dispatcher, &broadphase, &configuration);
        btBoxShape doorShape({40, 2, 70});
        btCylinderShapeZ actorShape({16, 16, 32});
        btCollisionObject door, actor, unrelated;
        door.setCollisionShape(&doorShape);
        actor.setCollisionShape(&actorShape);
        door.setWorldTransform(btTransform(btQuaternion::getIdentity(), {40, 0, 70}));
        actor.setWorldTransform(btTransform(btQuaternion::getIdentity(), {60, -16, 32}));
        const auto priorDoor = door.getWorldTransform(), priorActor = actor.getWorldTransform();
        const auto blocked = [&](float delta, bool reverse, const btCollisionObject* selected) {
            MWPhysics::DoorContactResult query(&door, selected, {0, 0, 0}, delta);
            if (reverse) world.contactPairTest(&actor, &door, query);
            else world.contactPairTest(&door, &actor, query);
            return query.mBlocked;
        };
        require(blocked(.05f, false, &actor), "Door failed to detect an approaching NPC contact");
        require(blocked(.05f, true, &actor), "Reversed Bullet pair lost the NPC contact");
        require(!blocked(-.05f, false, &actor), "Door contact blocked retreating rotation");
        require(!blocked(.05f, false, &unrelated), "Door query accepted another actor's contact");
        require(door.getWorldTransform() == priorDoor && actor.getWorldTransform() == priorActor,
            "Door sensing mutated collision transforms");
        actor.setWorldTransform(btTransform(btQuaternion::getIdentity(), {60, -80, 32}));
        require(!blocked(.05f, false, &actor), "Separated NPC blocked the door");
    }

    void regionPartitioning()
    {
        using namespace TES3MP::Native;
        const auto cell = [](int x) { return ESM::RefId::esm3ExteriorCell(x, 100); };
        const auto interior = ESM::RefId::stringRefId("Region Interior");
        std::vector<ESM::RefId> cells;
        for (int x = -2; x <= 9; ++x)
            cells.push_back(cell(x));
        cells.push_back(cell(20));
        cells.push_back(interior);
        const auto regions = actorProcessingRegions(cells);
        require(regions.size() == 3 && regions[0].size() == 12 && regions[1] == std::vector{ cell(20) }
                && regions[2] == std::vector{ interior },
            "Connected cells or separate spaces were partitioned incorrectly");
        const auto rejects = [](auto&& op) {
            bool rejected = false;
            try
            {
                op();
            }
            catch (const std::invalid_argument&)
            {
                rejected = true;
            }
            require(rejected, "Invalid processing domain was accepted");
        };
        rejects([&] { actorProcessingRegions(std::vector{ cell(0), cell(0) }); });
        rejects([&] { actorProcessingRegions(std::vector{ cell(32768) }); });
        std::vector<ESM::RefId> tooMany;
        tooMany.reserve(MaxBoundWorldCells + 1);
        for (std::size_t i = 0; i <= MaxBoundWorldCells; ++i)
            tooMany.push_back(ESM::RefId::esm3ExteriorCell(int(i % 256), 100 + int(i / 256)));
        rejects([&] { actorProcessingRegions(tooMany); });
        require(actorProcessingRegions(std::span<const ESM::RefId>(tooMany).first(512))[0].size() == 512,
            "Scaled >256-cell region was rejected");
        const auto legacy = actorProcessingRegions(std::vector{ cell(-1), cell(0), cell(1) });
        require(legacy[0] == std::vector{ cell(0), cell(-1), cell(1) }, "Legacy neighborhood anchor changed");
    }
}

TES3MP_TEST_CASE("native.unit.actor_physics.actor_geometry") { actorGeometry(); }
TES3MP_TEST_CASE("native.unit.actor_physics.jump_fall") { jumpFall(); }
TES3MP_TEST_CASE("native.unit.actor_physics.movement_collision") { collision(); }
TES3MP_TEST_CASE("native.unit.actor_physics.movement_environment") { environment(); }
TES3MP_TEST_CASE("native.unit.actor_physics.collision_effects") { collisionEffects(); }
TES3MP_TEST_CASE("native.unit.actor_physics.movement_rules") { movementRules(); }
TES3MP_TEST_CASE("native.unit.actor_physics.door_contact") { doorContact(); }
TES3MP_TEST_CASE("native.unit.actor_physics.door_avoidance") { doorAvoidance(); }
TES3MP_TEST_CASE("native.unit.actor_physics.region_partitioning") { regionPartitioning(); }
