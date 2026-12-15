#ifndef TES3MP_NATIVE_ACTOR_SCENE_HPP
#define TES3MP_NATIVE_ACTOR_SCENE_HPP

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <span>
#include <map>
#include <functional>
#include <components/esm/refid.hpp>
#include <components/esm3/objectstate.hpp>
#include <components/esm3/aipackage.hpp>
#include "melee_animation.hpp"
#include "cast_animation.hpp"
#include "hit_animation.hpp"

namespace ESM { struct NPC; struct Race; struct Weapon; }

namespace TES3MP::Native
{
    class Loadout;
    struct ActorSceneDoor
    {
        uint64_t mId;
        float mAngle;
        bool mMoving = false;
        bool mAvoid = false; // Only the selected NPC's server-sensed contact.
    };
    struct ActorDoorContact
    {
        bool mBlocked = false;
        bool mSelectedActor = false;
    };
    struct ActorProjectileContact
    {
        uint64_t actor = 0; // Zero is world geometry.
        std::array<float, 3> position{};
        uint64_t object = 0; // Actual world reference hit, independent of actor identity.
    };
    struct ActorSceneSnapshot
    {
        uint64_t mActor = 0;
        std::array<float, 3> mPosition{};
        bool mGrounded = false;
        std::vector<uint64_t> mContacts;
        float mYaw = 0;
        bool mDrowning = false;
        uint8_t mJumpFlags = 0; // Stock ForceJump / ForceMoveJump.
        float mLandingFall = 0; // Candidate-only landing consequence, never replayed on restore.
        std::array<float, 3> mInertia{}, mLastStuckPosition{};
        float mFallHeight = 0, mBreath = 0;
        uint32_t mStuckFrames = 0;
        bool mSlope = false, mWalkingOnWater = false;
        float mFatigueCost = 0; // Candidate-only consequence, owned by the gameplay transaction.
        uint8_t mIdleAnim = 0; // Stock wander idle2..idle9 (0 when none).
        uint64_t mBlockingDoor = 0; // Closed ordinary door ahead on a non-wander path.
    };
    struct ActorMovement
    {
        bool enabled = false;
        bool authoredAi = false; // Execute this placement's stock routine when higher priority AI yields.
        float timeScale = 30;
        std::optional<ESM::AIWander> wander;
        bool resetRoutine = false;
        float walkSpeed = 0;
        float swimSpeed = 0;
        float flySpeed = 0;
        float jumpSpeed = 0;
        float slowFall = 1;
        bool levitating = false;
        bool waterWalking = false;
        bool waterBreathing = false;
        bool unconscious = false;
        bool jumpRequested = false;
        bool sneaking = false;
        float airControl = 1;
        std::optional<uint8_t> jumpFlags; // Trusted script result; absence retains committed flags.
        float xyScale = 1;
        std::optional<std::array<float, 2>> evasion; // Stock ObstacleCheck, candidate-only local axes.
        std::optional<float> faceYaw; // Target facing angle (OpenMW Z radians); pauses route and turns in place.
        float gameHour = 12.f; // Current world hour (0..24) for stock AI_Wander mTimeOfDay gating.
        bool breatheUp = true; // Stock AiBreathe: actively swim up when breath drops below half.
        std::optional<std::array<float, 2>> crowdAvoidance; // Soft 2D lateral separation vector in local space.
    };
    struct DynamicActorBody
    {
        uint64_t actor = 0;
        ESM::RefId record;
        std::array<float, 3> position{};
        float yaw = 0;
        ESM::RefId cell;
        std::shared_ptr<const ESM::NPC> playerBody;
    };
    struct ActorSceneWorld
    {
        std::vector<uint64_t> placements;
        std::vector<std::pair<uint64_t, ESM::ObjectState>> objects;
        std::map<uint64_t, ESM::RefId> cells;
    };
    struct ActorGeometryDemand
    {
        bool filtered = false; // When true, only activeCells load full static/terrain geometry.
        std::vector<ESM::RefId> activeCells;
        std::vector<uint64_t> pinnedIds;
        std::vector<ESM::RefId> pinnedCells;
        std::map<uint64_t, ESM::RefId> actorCells;
    };
    struct BoundMeleeAnimation
    {
        MeleeAnimation mAnimation;
        std::string mResourceIdentity;
    };

    // Detached, content-derived interior/exterior navigation and physics. References are
    // obstacles; bound doors receive transaction-owned angles. The selected
    // NPC and its bounded neighbors step against one collision world. The native host composes
    // prepared frames with its existing inventory owner and durable transaction.
    // Shared door avoidance can interrupt the retained destination. No complete
    // script or presentation services are constructed here. Opt-in authored
    // wander/travel uses the shared OpenMW policy and transaction-owned frames.
    class InteriorActorScene
    {
    public:
        static constexpr size_t MaximumPlayers = 256;
        static constexpr size_t MaximumActors = 2048;
        static constexpr size_t MaximumDynamicActors = 256;
        class Prepared;
    private:
        struct Impl;
        std::unique_ptr<Impl> mImpl;
        struct Dormant;
        std::unique_ptr<Dormant> mDormant;
        std::unique_ptr<InteriorActorScene> mNeighbor;
        std::vector<std::unique_ptr<InteriorActorScene>> mScenery;
        std::vector<ESM::RefId> mGeometryDemand;
        // Player frames share regional collision without entering NPC AI indices.
        std::vector<std::unique_ptr<InteriorActorScene>> mPlayers;
        std::vector<DynamicActorBody> mPlayerBindings;
        std::vector<std::vector<char>> mUnloadedPlayerImages;
        InteriorActorScene(Loadout& loadout, std::span<const ESM::RefId> cells, uint64_t actor,
            const std::string& baseAnimation, const std::string& beastAnimation,
            std::span<const uint64_t> neighbors, Impl* sharedParent,
            std::span<const DynamicActorBody> dynamic = {}, bool scenery = false, bool regions = false,
            const ActorGeometryDemand& demand = {});
        std::pair<std::vector<std::shared_ptr<const SceneUtil::TextKeyMap>>, std::string>
            bindAnimationSources(ESM::RefId actor, const ESM::NPC* playerBody = nullptr);
        void bindRoutineAnimations();
        std::unique_ptr<Prepared> prepareNavigationFrom(const Prepared*, const ActorMovement&,
            std::span<const ActorSceneDoor>, std::optional<std::array<float, 3>>);
    public:
        InteriorActorScene(Loadout& loadout, const std::string& cell, uint64_t actor,
            const std::string& baseAnimation, const std::string& beastAnimation);
        // V20: one interior or a fixed, contiguous exterior processing neighborhood
        // (at most 3x3). One collision world and one actor frame across cell edges.
        InteriorActorScene(Loadout& loadout, std::span<const ESM::RefId> cells, uint64_t actor,
            const std::string& baseAnimation, const std::string& beastAnimation, uint64_t neighbor = 0);
        InteriorActorScene(Loadout& loadout, std::span<const ESM::RefId> cells, uint64_t actor,
            const std::string& baseAnimation, const std::string& beastAnimation,
            std::span<const uint64_t> neighbors);
        InteriorActorScene(Loadout& loadout, std::span<const ESM::RefId> cells, uint64_t actor,
            const std::string& baseAnimation, const std::string& beastAnimation,
            std::span<const uint64_t> neighbors, std::span<const DynamicActorBody> dynamic);
        // Bound cells form connected exterior regions or separate interiors.
        // Overlapping actor domains merge before collision allocation; every
        // actor has one frame and each region owns one collision world.
        // When demand.filtered is true, only activeCells load full static/terrain
        // geometry on demand while inactive cells keep lightweight actor hulls.
        InteriorActorScene(Loadout& loadout,
            const std::vector<std::pair<uint64_t, std::vector<ESM::RefId>>>& actors,
            const std::string& baseAnimation, const std::string& beastAnimation,
            std::span<const DynamicActorBody> dynamic = {}, std::span<const ESM::RefId> cells = {},
            const ActorGeometryDemand& demand = {});
        ActorGeometryDemand demandFor(std::span<const ESM::RefId> activeCells,
            const std::map<uint64_t, ESM::RefId>& actorCells = {},
            std::span<const ESM::RefId> boundCells = {},
            std::span<const std::span<const char>> extraImages = {}) const;
        ActorGeometryDemand currentDemand(const std::map<uint64_t, ESM::RefId>& actorCells = {}) const;
        static ActorGeometryDemand savedWitnessDemand(std::span<const char> actorImage,
            std::span<const ESM::RefId> activeCells, std::span<const ESM::RefId> boundCells,
            const std::map<uint64_t, ESM::RefId>& actorCells = {},
            std::span<const std::span<const char>> extraImages = {});
        InteriorActorScene& forActor(uint64_t actor);
        const InteriorActorScene& forActor(uint64_t actor) const;
        const InteriorActorScene& forCell(ESM::RefId cell) const;
        struct StagedPlayers
        {
            std::vector<std::unique_ptr<InteriorActorScene>> players;
            std::vector<DynamicActorBody> bindings;
            bool attached = false;
            StagedPlayers();
            ~StagedPlayers();
            StagedPlayers(StagedPlayers&&) noexcept;
            StagedPlayers& operator=(StagedPlayers&&) noexcept;
        };
        void bindPlayers(Loadout& loadout, std::span<const DynamicActorBody> players);
        std::unique_ptr<StagedPlayers> prepareStagedPlayers(Loadout& loadout,
            std::span<const DynamicActorBody> players, std::span<const ActorSceneDoor> doors,
            std::span<const std::span<const char>> restoreImages = {},
            std::span<const uint64_t> removed = {});
        void withStagedPlayers(StagedPlayers& staged, const std::function<void()>& operation);
        bool canInstallStagedPlayers(const StagedPlayers& staged,
            std::span<const std::pair<uint64_t, const Prepared*>> playerSteps) const noexcept;
        void installStagedPlayers(StagedPlayers& staged) noexcept;
        bool applyGeometryDemand(Loadout& loadout,
            const std::vector<std::pair<uint64_t, std::vector<ESM::RefId>>>& actors,
            const std::string& baseAnimation, const std::string& beastAnimation,
            std::span<const DynamicActorBody> dynamic, std::span<const ESM::RefId> allCells,
            const ActorGeometryDemand& demand, std::span<const uint64_t> doors,
            const std::string& navSettings, bool authoredAi, const std::array<float, 3>& homeDestination,
            const ActorSceneWorld& world, std::span<const ActorSceneDoor> activeDoors);
        InteriorActorScene& forPlayer(uint64_t actor);
        float playerMovementScale(uint64_t actor) const;
        const InteriorActorScene& forPlayer(uint64_t actor) const;
        bool hasPlayer(uint64_t actor) const noexcept;
        void copyPlayersTo(Loadout&, InteriorActorScene&) const;
        void withPlayerHulls(std::span<const std::pair<uint64_t, const Prepared*>> frames,
            const std::function<void()>& operation);
        // Borrow collision membership for a detached scope query/step. Restore
        // groups/masks even on rejection; no live image or navigator is changed.
        void withHiddenActors(std::span<const uint64_t> actors, const std::function<void()>& operation);
        void withActorPose(uint64_t actor, const std::array<float, 3>& position, float yaw,
            const std::function<void()>& operation);
        bool actorPoseClear(uint64_t actor, const std::array<float, 3>& position, float yaw);
        // Both scenes are detached from the host during preparation. Commit can
        // install the complete collision membership without allocating.
        void installActorSet(InteriorActorScene& candidate) noexcept;
        // Transfer unchanged per-cell exterior navmeshes from a previous scene
        // into a freshly rebuilt scene before installation.
        void transferExteriorNavigatorsFrom(InteriorActorScene& previous) noexcept;
        // Replace the ground-reference domain on a detached scene, before publication.
        // Physics, contact queries and every neighbor's navigator use this image.
        void replaceWorld(const ActorSceneWorld& world);
        // Detached resource preparation only. Retain canonical actor images and
        // their support/contact witnesses; release unused geometry and caches.
        void retainGeometry(std::span<const ESM::RefId> demanded);
        size_t terrainCount() const noexcept;
        bool geometryMatches(std::span<const ESM::RefId> demanded) const noexcept
        { return std::ranges::equal(mGeometryDemand, demanded); }
        void rebuildTravel();
        bool contains(const std::array<float, 3>& position) const;
        bool pathUnavailable() const;
        ~InteriorActorScene();
        ActorSceneSnapshot snapshot() const;
        std::optional<ActorSceneSnapshot> neighborSnapshot() const;
        std::vector<ActorSceneSnapshot> neighborSnapshots() const;
        ActorSceneSnapshot neighborSnapshotAt(size_t index) const;
        std::array<float, 4> transform() const noexcept;
        // One stock 60 Hz step. Velocity is local-space diagnostic input, not AI
        // or authenticated player input. Invalid input leaves the scene unchanged.
        ActorSceneSnapshot step(const std::array<float, 3>& velocity);
        size_t bodyCount() const;
        // Native callers can test region membership without exposing Bullet types.
        bool sharesCollisionWorld(const InteriorActorScene& other) const noexcept;
        std::optional<std::array<float, 3>> spellBoltOrigin(std::array<float, 3> feet) const;
        std::optional<std::array<float, 3>> spellBoltOrigin(
            std::array<float, 3> feet, ESM::RefId race, bool male, float scale) const;
        // First server-owned collision and impact point along a spell bolt
        // segment. Actor zero means world geometry; absence means clear.
        std::optional<ActorProjectileContact> projectileContact(const std::array<float, 3>& from,
            const std::array<float, 3>& to, uint64_t casterActor = 0) const;
        // Stock LOS collision mask. Player eye positions use the server proxy
        // until native player hulls are bound.
        bool lineOfSight(const std::array<float, 3>& from, const std::array<float, 3>& to) const;
        std::optional<std::array<float, 3>> objectCenter(uint64_t object) const;
        bool lineOfSightToObject(const std::array<float, 3>& from,
            const std::array<float, 3>& to, uint64_t object) const;
        bool lineOfSightToDoor(const std::array<float, 3>& from,
            const std::array<float, 3>& to, uint64_t door) const;
        // Stock underwater cast gate against the selected or bound neighbor hull.
        bool waterWalkingCastable(uint64_t actor) const;
        bool isSwimming(uint64_t actor) const;
        bool isSwimming(const std::array<float, 3>& position, ESM::RefId race, float scale, float water) const;
        bool waterWalkingCastable(const std::array<float, 3>& position, ESM::RefId race,
            float scale = 1.f) const;
        uint64_t actorId() const noexcept;
        // The same resource hulls used by stock physics, for AiCombat's
        // distance-minus-half-extents flee gate.
        float selectedActorHalfExtentY() const;
        float selectedActorHorizontalRadius() const;
        std::array<float, 3> selectedActorHalfExtents() const;
        float actorHalfExtentY(uint64_t actor) const;
        float npcHalfExtentY(ESM::RefId race, float scale) const;
        const std::string& fingerprint() const;
        bool enchantedWeaponsAreMagical() const;
        bool onlyAppropriateAmmunitionBypassesResistance() const;
        bool uncappedDamageFatigue() const;
        bool classicReflectedAbsorb() const;
        // Resolve the selected NPC's third-person animation source using stock
        // source priority. The returned identity must join a combat campaign's
        // content binding before a swing can become authoritative.
        BoundMeleeAnimation bindMeleeAnimation(std::string group, std::string attack, float speed);
        BoundCastAnimations bindCastAnimations(ESM::RefId actor = {}, const ESM::NPC* playerBody = nullptr);
        void validateActorAnimations(ESM::RefId actor);
        BoundHitAnimations bindHitAnimations(ESM::RefId actor, bool knockout = false, const ESM::NPC* playerBody = nullptr);
        MeleeAnimation bindWeaponMeleeAnimation(ESM::RefId actor, const ESM::Weapon* weapon, const std::string& attack, const ESM::NPC* playerBody = nullptr);
        bool loaded() const noexcept { return bool(mImpl); }
        // Release collision/navigation resources, retaining the exact committed
        // image. Reload validates a freshly bound scene before swapping it in.
        // The host calls these between transactions, never during preparation.
        void unload();
        void reload(InteriorActorScene& fresh);
        // Bind a complete, bounded set of ordinary doors before navigation.
        // Angles are owned by the inventory/door transaction, never this image.
        void bindDoors(std::span<const uint64_t> doors, bool avoidance = false);
        ActorDoorContact doorContact(uint64_t door, float proposedAngle, float delta) const;
        // Build the engine navmesh from the retained collision resources. The
        // trusted settings file supplies stock navigation settings and is bound
        // into the scene identity. No World/player services are constructed.
        void enableNavigation(const std::string& settingsFile);
        void enableMovementEffects();
        void enableAuthoredAi();
        std::span<const ESM::AIPackage> authoredPackages() const noexcept;
        std::span<const ESM::AIPackage> neighborAuthoredPackages(size_t index) const;
        std::vector<std::array<float, 3>> pathTo(const std::array<float, 3>& destination) const;
        // Stock AiCombat candidates: connected pathgrid points other than the
        // closest point. An empty result selects the one-second blind run.
        std::vector<std::array<float, 3>> fleePathgridDestinations() const;
        std::vector<std::array<float, 3>> neighborFleePathgridDestinations(size_t index) const;
        void travelTo(const std::array<float, 3>& destination, bool retainUnavailable = false);
        ActorSceneSnapshot navigate(float speed);
        bool arrived() const;
        class Prepared
        {
            friend class InteriorActorScene;
            struct State;
            std::unique_ptr<State> mState;
            std::unique_ptr<Prepared> mNeighbor;
            explicit Prepared(std::unique_ptr<State> state);
        public:
            ~Prepared();
            ActorSceneSnapshot snapshot() const;
            std::optional<ActorSceneSnapshot> neighborSnapshot() const;
            std::vector<ActorSceneSnapshot> neighborSnapshots() const;
            std::span<const char> image() const;
            std::span<const char> selectedImage() const;
            std::span<const char> neighborImage(size_t index) const;
            bool pathUnavailable() const;
            bool pathCompleted() const;
            bool routineCompleted() const;
            const std::optional<ESM::AIWander>& scriptedWander() const;
            std::optional<std::array<float, 3>> destination() const;
        };
        // Two stock 60 Hz steps, isolated until a durable 30 Hz tick installs.
        std::unique_ptr<Prepared> prepareNavigation(float speed, std::span<const ActorSceneDoor> doors = {});
        std::unique_ptr<Prepared> prepareNavigation(const ActorMovement& movement,
            std::span<const ActorSceneDoor> doors = {},
            std::optional<std::array<float, 3>> destination = {});
        // Resume one private activity frame without installing it in the shared scene.
        std::unique_ptr<Prepared> prepareScopedNavigation(std::span<const char> image,
            const ActorMovement&, const std::array<float, 3>& destination);
        std::unique_ptr<Prepared> prepareControlled(const ActorMovement& movement,
            const std::array<float, 3>& axes, float pitch, float yaw,
            std::span<const ActorSceneDoor> doors = {});
        void prepareNeighborNavigation(Prepared& prepared, float speed,
            std::span<const ActorSceneDoor> doors,
            std::optional<std::array<float, 3>> destination);
        void prepareNeighborNavigation(Prepared& prepared, std::span<const ActorMovement> movements,
            std::span<const ActorSceneDoor> doors,
            std::span<const std::optional<std::array<float, 3>>> destinations,
            std::span<const std::optional<std::array<float, 3>>> fleeEnemies = {},
            std::span<const uint8_t> active = {});
        std::unique_ptr<Prepared> prepareBlindRun(const ActorMovement& movement,
            std::span<const ActorSceneDoor> doors, const std::array<float, 3>& enemy);
        void setFacing(Prepared& prepared, float yaw) const;
        bool canInstall(const Prepared& prepared) const noexcept;
        void prepareSceneryDoors(Prepared& prepared, std::span<const ActorSceneDoor> doors) const;
        void install(Prepared& prepared) noexcept;
        std::vector<char> image() const;
        std::vector<char> selectedImage() const;
        std::vector<char> neighborImage() const;
        std::vector<char> neighborImage(size_t index) const;
        void restore(std::span<const char> bytes);
        std::unique_ptr<Prepared> prepareRestore(std::span<const char> bytes, std::span<const ActorSceneDoor> doors = {},
            std::span<const uint64_t> removed = {}, bool scoped = false);
        std::unique_ptr<Prepared> prepareRetained(std::span<const ActorSceneDoor> doors = {}) const;
        std::unique_ptr<Prepared> prepareSelectedRestore(std::span<const char> bytes,
            std::span<const ActorSceneDoor> doors = {}, std::span<const uint64_t> removed = {}, bool scoped = false);
        std::unique_ptr<Prepared> prepareNeighborRestore(std::span<const char> bytes,
            std::span<const ActorSceneDoor> doors = {});
        std::unique_ptr<Prepared> prepareNeighborRestore(size_t index, std::span<const char> bytes,
            std::span<const ActorSceneDoor> doors = {}, std::span<const uint64_t> removed = {});
    };
}

#endif
