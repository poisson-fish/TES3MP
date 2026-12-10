#ifndef OPENMW_TES3MP_DESKTOP_AUTOMATION_HPP
#define OPENMW_TES3MP_DESKTOP_AUTOMATION_HPP

#include "desktop_providers.hpp"
#include <tes3mp/character_creation_protocol.hpp>

#include <filesystem>
#include <fstream>
#include <optional>
#include <string_view>
#include <vector>

namespace TES3MP::OpenMWAdapter
{
    class EngineCoordinator;

    enum class DesktopAutomationRole
    {
        NativeTraversal,
    };

    std::optional<DesktopAutomationRole> parseDesktopAutomationRole(std::string_view value) noexcept;

    class DesktopAutomation final : public SemanticInputProvider,
                                    public PresentationProvider,
                                    public ConnectionStatusProvider,
                                    public ConnectionControlProvider
    {
    public:
        // Connected-town captures sample several actors per tick throughout the walk.
        static constexpr std::size_t MaximumEvidenceEvents = 262'144;

        DesktopAutomation(DesktopAutomationRole role, const std::filesystem::path& output,
            ContentManifest contentManifest, DesktopPresentation& presentation, ConnectionStatusProvider& status);

        bool valid() const noexcept { return mOutput.is_open(); }
        ProviderResult applyPersonalDialogue(const ReliablePersonalDialogue&, MonotonicInstant) noexcept override;
        std::optional<std::pair<uint64_t, uint64_t>> dialogueSpeaker(const MWWorld::Ptr& actor) const noexcept override
        {
            return mPresentation.dialogueSpeaker(actor);
        }
        ProviderResult applyAmbient(const ReliableAmbientBatch&, MonotonicInstant) noexcept override;
        std::optional<LocomotionIntent> samplePlayerControls() noexcept override;
        std::optional<ObjectInteractionCapture> captureObjectInteraction() noexcept override;
        std::optional<MeleeAttackCapture> captureMeleeAttack() noexcept override;
        std::optional<MagicUseCapture> captureMagicUse() noexcept override;
        std::optional<InventoryTransactionCapture> captureInventoryTransaction() noexcept override;
        void clearSessionState() noexcept override;
        void setDesktopInput(DesktopSemanticInput* input) noexcept { mDesktopInput = input; }
        void setCoordinator(EngineCoordinator* coordinator) noexcept { mCoordinator = coordinator; }
        ProviderResult setPlayerAppearances(bool characterBodies,
            std::span<const PublicPlayerAppearance> appearances) noexcept override;
        void setPendingControlReplaySubsteps(std::uint8_t substeps) noexcept override
        {
            mPresentation.setPendingControlReplaySubsteps(substeps);
        }
        ProviderResult applyCharacterProfile(const CharacterProfile& profile, MonotonicInstant receivedAt) noexcept override
        {
            return mPresentation.applyCharacterProfile(profile, receivedAt);
        }
        ProviderResult applyPublicEquipment(
            const LatestWinsEquipmentSnapshot& equipment, MonotonicInstant receivedAt) noexcept override
        {
            return mPresentation.applyPublicEquipment(equipment, receivedAt);
        }
        ProviderResult applyAuthoritative(const LatestWinsSnapshot& snapshot,
            std::span<const ObservedPlayer> observedPlayers, bool allowLocalCellCorrection, MonotonicInstant receivedAt,
            const std::optional<LocalLocomotionReconciliation>& localReconciliation = std::nullopt) noexcept override;
        ProviderResult applyInventory(const ReliablePlayerInventoryBaseline& player,
            std::span<const ReliableContainerInventoryBaseline> containers,
            const ReliableGroundItemBaseline& groundItems, const LatestWinsEquipmentSnapshot& equipment,
            MonotonicInstant receivedAt) noexcept override;
        ProviderResult applyNativeDoors(
            const ReliableGroundItemBaseline& groundItems, MonotonicInstant receivedAt) noexcept override;
        ProviderResult applyCombat(const LatestWinsCombatSnapshot& snapshot,
            std::span<const ReliableCombatEventBatch> events, MonotonicInstant receivedAt) noexcept override;
        ProviderResult applyWeather(std::span<const WeatherRegionSnapshot> regions, ServerTick serverTick,
            MonotonicInstant receivedAt) noexcept override;
        ProviderResult applyWorldTime(
            const ReliableWorldTimeState& state, MonotonicInstant receivedAt) noexcept override;
        std::optional<ObjectRevision> observedObjectRevision(InteractiveObjectId id) const noexcept override;
        std::optional<bool> nativeDoorObstruction(const NativeDoorSnapshot& door) const noexcept override
        {
            return mPresentation.nativeDoorObstruction(door);
        }
        ProviderResult advance(MonotonicInstant now) noexcept override;
        void clear() noexcept override;
        void report(ConnectionStatus status) noexcept override;
        bool disconnectRequested() noexcept override;
        std::uint64_t reconnectDelayNanoseconds() noexcept override;
        std::optional<ResyncReason> resyncRequested() noexcept override;
        void resyncCompleted() noexcept override;
        ProviderResult advanceCharacterCreation(MonotonicInstant now) noexcept override;

    private:
        const char* roleName() const noexcept;
        void writeStatus(ConnectionStatus status) noexcept;
        void writeWeatherSample(std::span<const WeatherRegionSnapshot> regions, ServerTick serverTick) noexcept;
        void writeWaitRestSample(const ReliableWorldTimeState& state) noexcept;
        void finish(bool success) noexcept;
        void writeNativeInventory(std::string_view event);
        void advanceNativeTraversal(MonotonicInstant now);
        void writeNativeTraversal(std::string_view event);

        DesktopAutomationRole mRole;
        std::ofstream mOutput;
        DesktopPresentation& mPresentation;
        ConnectionStatusProvider& mStatus;
        EngineCoordinator* mCoordinator = nullptr;
        DesktopSemanticInput* mDesktopInput = nullptr;
        std::filesystem::path mTraversalControl;
        std::size_t mMagicBoltFrames = 0;
        bool mMagicBoltScreenshotTaken = false;
        std::uint64_t mTraversalSequence = 0;
        std::uint64_t mTraversalPendingSequence = 0;
        std::uint64_t mTraversalPredictedSequence = 0;
        std::uint64_t mTraversalReconnectDelay = 0;
        std::optional<ReliableGroundItemBaseline> mTraversalGround;
        std::vector<ReliableContainerInventoryBaseline> mTraversalContainers;
        std::optional<ContainerId> mTraversalContainerSelection;
        std::optional<PlayerId> mTraversalPeer;
        std::vector<NativeDoorSnapshot> mPresentedNativeDoors;
        std::optional<std::uint32_t> mNativePlayerCount;
        std::optional<std::uint32_t> mNativeContainerCount;
        std::optional<ContainerId> mNativeContainerId;
        std::uint16_t mNativeContainerLock = 0;
        std::uint64_t mNativeContainerContact = 1;
        std::uint64_t mNativeRevision = 0;
        std::vector<CanonicalItemStack> mNativePlayerStacks;
        std::vector<CanonicalItemStack> mNativeContainerStacks;
        std::size_t mEvidenceEvents = 0;
        bool mDoorEvidenceLimitReported = false;
        std::size_t mPresentationFrames = 0;
        uint64_t mLastNativePoseEvidence = 0;
        std::size_t mSnapshots = 0;
        std::size_t mResumes = 0;
        std::size_t mWeatherEvidenceSamples = 0;
        std::optional<MonotonicInstant> mNow;
        std::optional<MonotonicInstant> mNextDisconnect;
        std::optional<CellId> mSelfCell;
        std::optional<PlayerId> mPlayerId;
        std::optional<EntityId> mPlayerEntityId;
        std::vector<WeatherRegionSnapshot> mLastWeather;
        std::optional<ServerTick> mLastWeatherTick;
        std::optional<ReliableWorldTimeState> mLastWorldTime;
        bool mSawPeer = false;
        bool mPlayerIdentityStable = true;
        bool mReadyToDisconnect = false;
        bool mFinished = false;
        std::optional<std::vector<PublicPlayerAppearance>> mRenderedPlayerAppearances;
        std::optional<std::pair<uint64_t, CharacterConfirmationResult>> mObservedCharacterConfirmation;
    };
}

#endif
