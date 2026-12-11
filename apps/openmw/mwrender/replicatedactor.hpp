#ifndef OPENMW_MWRENDER_REPLICATEDACTOR_H
#define OPENMW_MWRENDER_REPLICATEDACTOR_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

namespace ESM
{
    class RefId;
    struct Position;
    struct NPC;
}

namespace MWWorld
{
    class CellStore;
    class ESMStore;
    class Ptr;
}

namespace MWRender
{
    class RenderingManager;

    inline constexpr std::size_t MaximumReplicatedActors = 255;

    enum class ReplicatedActorLocomotion : std::uint8_t
    {
        Idle,
        SneakIdle,
        WalkForward,
        WalkBack,
        WalkLeft,
        WalkRight,
        RunForward,
        RunBack,
        RunLeft,
        RunRight,
        SneakForward,
        SneakBack,
        SneakLeft,
        SneakRight,
        Jump,
    };

    enum class ReplicatedActorAction : std::uint8_t
    {
        Attack,
        Hit,
    };

    std::string_view replicatedActorAnimationGroup(ReplicatedActorLocomotion locomotion) noexcept;

    class Animation;
    // Cosmetic reliable-event fallback, on a ReplicatedActor-context animation.
    // Does not sample or advance the authoritative NPC swing clock.
    bool playReplicatedActorAction(Animation& animation, ReplicatedActorAction action);

    enum class ReplicatedActorResult : std::uint8_t
    {
        Accepted,
        AnimationFallback,
        InvalidAppearanceRecord,
        MissingAppearanceDependency,
        ResourceLoadFailed,
        CapacityExceeded,
        InvalidPose,
        LifecycleViolation,
    };

    constexpr bool replicatedActorResultAccepted(ReplicatedActorResult result) noexcept
    {
        return result == ReplicatedActorResult::Accepted || result == ReplicatedActorResult::AnimationFallback;
    }

    constexpr ReplicatedActorResult replicatedActorCapacityResult(std::size_t currentCount) noexcept
    {
        return currentCount < MaximumReplicatedActors ? ReplicatedActorResult::Accepted
                                                      : ReplicatedActorResult::CapacityExceeded;
    }

    bool isValidReplicatedActorPose(const ESM::Position& position) noexcept;

    class ReplicatedActor
    {
    public:
        using CreateResult = std::pair<ReplicatedActorResult, std::unique_ptr<ReplicatedActor>>;

        ~ReplicatedActor();
        ReplicatedActor(const ReplicatedActor&) = delete;
        ReplicatedActor& operator=(const ReplicatedActor&) = delete;

        ReplicatedActorResult update(
            const ESM::Position& position, ReplicatedActorLocomotion locomotion, float animationSeconds) noexcept;
        ReplicatedActorResult setDead(bool dead) noexcept;
        ReplicatedActorResult playAction(ReplicatedActorAction action) noexcept;
        ReplicatedActorResult setCast(bool active, unsigned range, float completion) noexcept;
        Animation* animation() const;
        ReplicatedActorResult preserveLocomotionFrom(const ReplicatedActor& source) noexcept;
        ReplicatedActorResult setKnockout(unsigned state, unsigned frame) noexcept;
        ReplicatedActorResult setMelee(std::string_view group, unsigned phase, unsigned direction,
            float strength, float completion) noexcept;
        ReplicatedActorResult setCharge(std::string_view group, unsigned chargeState, float completion) noexcept;
        ReplicatedActorResult setDrawState(unsigned drawState) noexcept;
        ReplicatedActorResult setSwimming(bool swimming) noexcept;
        ReplicatedActorResult setAmbientAi(
            std::uint8_t idleAnim, bool headTracking, float headYaw, float headPitch) noexcept;
        ReplicatedActorResult playBlock() noexcept;
        const MWWorld::Ptr& ptr() const noexcept;

        static CreateResult create(RenderingManager& rendering, const MWWorld::ESMStore& store,
            const ESM::RefId& npcRecord, MWWorld::CellStore& cell, const ESM::Position& position,
            std::optional<std::span<const ESM::RefId>> equipment = std::nullopt, float scale = 1.f,
            const ESM::NPC* body = nullptr, bool werewolf = false) noexcept;

    private:
        class Impl;
        explicit ReplicatedActor(std::unique_ptr<Impl> impl) noexcept;
        std::unique_ptr<Impl> mImpl;
    };
}

#endif
