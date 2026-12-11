#ifndef OPENMW_TES3MP_DESKTOP_PROVIDERS_HPP
#define OPENMW_TES3MP_DESKTOP_PROVIDERS_HPP

#include "actor_presentation.hpp"

#include "providers.hpp"
#include "remote_motion.hpp"

#include <components/esm/refid.hpp>

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace TES3MP::OpenMWAdapter
{
    struct DesktopContentMapping
    {
        static std::optional<DesktopContentMapping> create(
            ContentManifest manifest, AppearanceId appearanceId, std::string avatarNpc);

        ContentManifest manifest;
        AppearanceId appearanceId;
        std::string avatarNpc;
    };
}

namespace MWWorld
{
    class Ptr;
}

namespace MWGui
{
    class ItemModel;
}

namespace TES3MP::OpenMWAdapter
{
    class DesktopSemanticInput final : public SemanticInputProvider
    {
    public:
        DesktopSemanticInput();
        ~DesktopSemanticInput() override;
        void configure(DesktopContentMapping mapping, const PresentationProvider* presentation = nullptr);
        std::optional<LocomotionIntent> samplePlayerControls() noexcept override;
        std::optional<ObjectInteractionCapture> captureObjectInteraction() noexcept override;
        std::optional<InventoryTransactionCapture> captureInventoryTransaction() noexcept override;
        std::optional<MeleeAttackCapture> captureMeleeAttack() noexcept override;
        std::optional<MagicUseCapture> captureMagicUse() noexcept override;
        std::optional<std::pair<uint64_t, uint64_t>> dialogueSpeaker(const MWWorld::Ptr&) const noexcept override;

        bool handleActivation(const MWWorld::Ptr& toActivate, const MWWorld::Ptr& player) noexcept;
        bool queueObjectActivation(const MWWorld::Ptr& object) noexcept;
        void clearSessionState() noexcept override;

    private:
        class Impl;
        std::unique_ptr<Impl> mImpl;
    };

    class DesktopPresentation final : public PresentationProvider
    {
    public:
        explicit DesktopPresentation(RemoteMotionMetricSink& metrics);
        ~DesktopPresentation() override;
        void configure(DesktopContentMapping mapping);
        ProviderResult setPlayerAppearances(bool characterBodies,
            std::span<const PublicPlayerAppearance> appearances) noexcept override;
        void setPendingControlReplaySubsteps(std::uint8_t substeps) noexcept override;
        ProviderResult applyAuthoritative(const LatestWinsSnapshot& snapshot,
            std::span<const ObservedPlayer> observedPlayers, bool allowLocalCellCorrection, MonotonicInstant receivedAt,
            const std::optional<LocalLocomotionReconciliation>& localReconciliation = std::nullopt) noexcept override;
        ProviderResult advance(MonotonicInstant now) noexcept override;
        std::optional<ObjectRevision> observedObjectRevision(InteractiveObjectId id) const noexcept override;
        std::optional<bool> nativeDoorObstruction(const NativeDoorSnapshot& door) const noexcept override;
        ProviderResult applyNativeDoors(const ReliableGroundItemBaseline& groundItems,
            MonotonicInstant receivedAt) noexcept override;
        ProviderResult applyPublicEquipment(const LatestWinsEquipmentSnapshot& equipment, MonotonicInstant receivedAt) noexcept override;
        ProviderResult applyCharacterProfile(const CharacterProfile& profile, MonotonicInstant receivedAt) noexcept override;
        ProviderResult applyInventory(const ReliablePlayerInventoryBaseline& player,
            std::span<const ReliableContainerInventoryBaseline> containers,
            const ReliableGroundItemBaseline& groundItems, const LatestWinsEquipmentSnapshot& equipment,
            MonotonicInstant receivedAt) noexcept override;
        ProviderResult applyCombat(const LatestWinsCombatSnapshot& snapshot,
            std::span<const ReliableCombatEventBatch> events, MonotonicInstant receivedAt) noexcept override;
        ProviderResult applyWeather(std::span<const WeatherRegionSnapshot> regions, ServerTick serverTick,
            MonotonicInstant receivedAt) noexcept override;
        ProviderResult applyWorldTime(
            const ReliableWorldTimeState& state, MonotonicInstant receivedAt) noexcept override;
        void appendMeleeTargets(std::vector<MWWorld::Ptr>& targets) const;
        ProviderResult applyPersonalDialogue(const ReliablePersonalDialogue&, MonotonicInstant) noexcept override;
        std::optional<std::pair<uint64_t, uint64_t>> dialogueSpeaker(const MWWorld::Ptr&) const noexcept;
        ProviderResult applyAmbient(const ReliableAmbientBatch&, MonotonicInstant) noexcept override;
        ProviderResult applyAiCrimeCue(
            const std::optional<std::array<AllSkillSnapshot, ReplicatedAllSkillCount>>&,
            const std::optional<PlayerCrimeState>&, const std::optional<JailServedCue>&,
            std::span<const ActorVoiceCue>, std::span<const std::string>,
            const std::optional<PickpocketSessionCue>&, MonotonicInstant) noexcept override;
        MWWorld::Ptr replicatedCombatTarget(uint8_t kind, uint64_t id) const;
        bool activateReplicatedNpc(const MWWorld::Ptr& target, const MWWorld::Ptr& player) const noexcept;
        std::optional<MeleeAttackCapture> captureMeleeAttack(
            const MWWorld::Ptr& victim, float attackStrength, int attackType) const noexcept;
        std::optional<MeleeAttackCapture> captureRangedAttack(float attackStrength) const noexcept;
        void predictMagicCast(const ESM::RefId& source) const;
        std::optional<MagicUseCapture> captureMagicUse(
            const ESM::RefId& spell, const MWWorld::Ptr& item, const MWWorld::Ptr& target) const noexcept;
        std::optional<ObjectInteractionCapture> captureSecurityAttempt(
            const MWWorld::Ptr& target, const MWWorld::Ptr& tool, bool disarm) const noexcept;
        std::optional<InventoryTransactionCapture> inventoryTransfer(MWGui::ItemModel& source, const MWWorld::Ptr& item,
            std::size_t count, MWGui::ItemModel& target) const noexcept;
        std::optional<InventoryTransactionCapture> inventoryUse(const MWWorld::Ptr& item) const noexcept;
        std::optional<InventoryTransactionCapture> inventoryPickup(const MWWorld::Ptr& item) const noexcept;
        bool observesInventoryItem(const MWWorld::Ptr& item) const noexcept;
        bool observesInventoryContainer(const MWWorld::Ptr& container) const noexcept;
        void clear() noexcept override;
        // Read-only presentation evidence: positions of the actual rendered
        // native actors, in OpenMW units, with their last committed sample tick.
        struct ActorPoseEvidence
        {
            ActorPresentationPose pose;
            double tick;
            float clipTime;
        };
        struct ProjectilePoseEvidence
        {
            PhysicalProjectileSnapshot pose;
            double tick;
        };
        struct MagicProjectilePoseEvidence
        {
            MagicProjectileSnapshot pose;
            double tick;
            size_t loopingSounds;
            size_t models;
            std::array<float, 4> lightColor;
        };
        std::vector<ActorPoseEvidence> actorPoseEvidence() const;
        std::vector<ProjectilePoseEvidence> projectilePoseEvidence() const;
        std::vector<MagicProjectilePoseEvidence> magicProjectilePoseEvidence() const;
        std::vector<NativeActorMotion> nativeActorPresentation() const;
        std::optional<std::array<float, 3>> renderedPlayerPosition(PlayerId player) const;
        std::optional<uint64_t> playerPhysicsCorrection() const;
        std::vector<PublicPlayerAppearance> renderedPlayerAppearances() const;
        std::vector<std::pair<PlayerId, std::vector<std::uint64_t>>> renderedPlayerEquipment() const;
        struct LocomotionEvidence { std::uint8_t kind; std::uint64_t id; std::string group; float clipTime; };
        std::vector<LocomotionEvidence> renderedLocomotion() const;

    private:
        class Impl;
        std::unique_ptr<Impl> mImpl;
    };
}

#endif
