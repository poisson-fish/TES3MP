#ifndef TES3MP_CLIENT_SESSION_RUNTIME_HPP
#define TES3MP_CLIENT_SESSION_RUNTIME_HPP

#include "actor_replication.hpp"
#include "ambient_replication.hpp"
#include "authentication.hpp"
#include "character_creation_protocol.hpp"
#include "client_locomotion.hpp"
#include "combat_replication.hpp"
#include "compact_wire.hpp"
#include "dialogue_choice_protocol.hpp"
#include "headless_client_session.hpp"
#include "interactive_object_replication.hpp"
#include "inventory_replication.hpp"
#include "magic_use.hpp"
#include "personal_dialogue.hpp"
#include "protocol_handshake.hpp"
#include "protocol_pose.hpp"
#include "weather_replication.hpp"
#include "world_time_replication.hpp"

#include <memory>
#include <optional>
#include <variant>
#include <vector>

namespace TES3MP
{
    using ClientRuntimeMessage = std::variant<ServerHello, SessionRejected, AuthenticationAcceptedMessage,
        AuthenticationRejectedMessage, LatestWinsSnapshot, ReliableObservationBatch, ReliableInterestBaseline,
        LatestWinsActorSnapshot, ReliableActorInterestBaseline, ReliableInteractiveObjectInterestBaseline,
        ReliablePlayerInventoryBaseline, ReliableContainerInventoryBaseline, ReliableGroundItemBaseline,
        ReliableDoorStateUpdate, ReliableEquipmentUpdate, ReliableGroundCellPatch, CompactWorldSnapshotChunk,
        LatestWinsEquipmentSnapshot, LatestWinsCombatSnapshot, ReliableCombatEventBatch, ReliableCharacterProfile,
        ReliableDialogueChoiceResult, ReliableWeatherState, ReliableWorldTimeState, ServerVrPoseSnapshot,
        ReliableAmbientBatch, ReliablePersonalDialogue>;
    // Combat is capability-gated and intentionally kept outside the spatial readiness lanes.

    enum class ClientRuntimeResult : std::uint8_t
    {
        Accepted,
        NotConnected,
        EncodeRejected,
        QueueRejected,
        TransportFailed,
        ProtocolRejected,
    };

    struct ClientRuntimeDrainResult
    {
        ClientRuntimeResult result = ClientRuntimeResult::Accepted;
        ClientSessionAction action = ClientSessionAction::None;
        std::size_t transportEvents = 0;
        std::vector<ClientRuntimeMessage> messages;
    };

    struct ClientRuntimeAdvanceResult
    {
        ClientRuntimeResult result = ClientRuntimeResult::Accepted;
        ClientSessionAction action = ClientSessionAction::None;
        std::size_t transportEvents = 0;
        bool snapshotApplied = false;
        bool observationApplied = false;
        bool baselineApplied = false;
        bool baselineCompleted = false;
        bool actorSnapshotApplied = false;
        bool actorBaselineApplied = false;
        bool actorBaselineCompleted = false;
        bool interactiveObjectBaselineApplied = false;
        bool interactiveObjectBaselineCompleted = false;
        bool playerInventoryApplied = false;
        bool containerInventoryApplied = false;
        bool groundItemsApplied = false;
        bool doorStateApplied = false;
        bool equipmentSnapshotApplied = false;
        bool inventoryReplicationCompleted = false;
        bool combatSnapshotApplied = false;
        bool resyncRequested = false;
        bool authenticationAccepted = false;
        bool characterProfileApplied = false;
        bool weatherStateApplied = false;
        bool weatherBaselineCompleted = false;
        bool worldTimeStateApplied = false;
        bool worldTimeBaselineCompleted = false;
        std::vector<ServerVrPoseSnapshot> poseSnapshots;
        std::vector<ReliableCombatEventBatch> combatEvents;
        std::vector<ReliableAmbientBatch> ambient;
        std::vector<ReliablePersonalDialogue> personalDialogue;
        std::vector<ReliableDialogueChoiceResult> dialogueChoiceResults;
    };

    struct ClientRuntimeQueueResult
    {
        ClientRuntimeResult result = ClientRuntimeResult::Accepted;
        std::optional<CommandSequence> sequence;
        std::optional<CommandId> commandId;
    };

    using ClientRuntimeCreateResult = std::variant<std::unique_ptr<class ClientSessionRuntime>, SessionTransitionError>;

    class ClientSessionRuntime
    {
    public:
        static constexpr std::size_t MaximumInboundMessagesPerDrain = 128;

        static ClientRuntimeCreateResult create(TransportRuntime& transport, MonotonicClock& clock,
            SessionTimeoutPolicy timeoutPolicy, SessionGeneration generation, OutboundQueuePolicy outboundPolicy);

        HeadlessClientResult connect(const ConnectionEndpoint& endpoint) noexcept;
        HeadlessClientResult start(
            const ConnectionEndpoint& endpoint, ClientHello hello, AuthenticationRequest authentication) noexcept;
        ClientRuntimeAdvanceResult advance();
        ClientRuntimeQueueResult queueMotionIntent(PlayerMotionIntent intent);
        ClientRuntimeQueueResult queueLocomotionIntent(LocomotionIntent intent);
        ClientRuntimeQueueResult queueCellTransition(CellTransition transition);
        ClientRuntimeQueueResult queueInteractObject(InteractiveObjectId objectId, CellId targetCell,
            Position3 interactionOrigin, ObjectRevision expectedRevision,
            ObjectInteractionKind kind = ObjectInteractionKind::Activate,
            std::optional<KeyPrototypeId> requestedKey = std::nullopt,
            std::optional<ItemStackId> requestedTool = std::nullopt,
            std::optional<InventoryRevision> expectedInventoryRevision = std::nullopt,
            std::optional<CombatRevision> expectedCombatRevision = std::nullopt);
        ClientRuntimeQueueResult queueInventoryTransaction(InventoryTransactionKind kind, ItemPrototypeId prototypeId,
            std::optional<ItemStackId> stackId, std::uint32_t count, InventoryRevision expectedInventoryRevision,
            Position3 interactionOrigin, std::optional<ContainerId> containerId = std::nullopt,
            std::optional<EquipmentSlot> slot = std::nullopt,
            std::optional<ContainerRevision> expectedContainerRevision = std::nullopt,
            std::optional<WorldItemRevision> expectedWorldItemRevision = std::nullopt,
            std::optional<DropPlacementView> placement = std::nullopt);
        ClientRuntimeQueueResult queueMeleeAttack(std::optional<ActorId> target, ServerTick sourceTick,
            CombatRevision expectedAttackerRevision, CombatRevision expectedTargetRevision, MeleeAttackType attackType,
            float attackStrength, std::optional<std::array<float, 3>> aimPoint = std::nullopt,
            std::optional<PlayerId> targetPlayer = std::nullopt);
        ClientRuntimeQueueResult queueMagicUse(MagicUseSourceKind sourceKind, std::uint64_t sourceId,
            MagicUseTargetKind targetKind, std::uint64_t targetId, ServerTick sourceTick,
            CombatRevision expectedCasterRevision, CombatRevision expectedTargetRevision,
            InventoryRevision expectedInventoryRevision);
        ClientRuntimeQueueResult queueCharacterCreation(
            CharacterCreationChoice choice, CharacterProfileRevision expectedRevision);
        ClientRuntimeQueueResult queueDialogueChoice(
            DialogueChoiceId choice, std::optional<CommandId> retainedCommandId = std::nullopt);
        ClientRuntimeQueueResult queueDialogueIntent(DialogueIntent, std::optional<CommandId> = std::nullopt);
        ClientRuntimeQueueResult queuePartyCommand(PartyIntent, std::optional<CommandId> = std::nullopt);
        ClientRuntimeQueueResult queueWaitRest(std::uint8_t hours, WaitRestMode mode);
        ClientRuntimeQueueResult queuePlayerRespawn();
        std::optional<LocalLocomotionReconciliation> reconcileLocalPresentation(
            bool hardDiscontinuity = false) noexcept;
        ClientRuntimeResult requestResync(ResyncReason reason);
        ClientRuntimeResult queuePoseSample(const ClientVrPoseSample& sample);
        ClientRuntimeDrainResult drainInbound();
        ClientRuntimeResult queue(MessageClass messageClass, MessageKind kind, std::span<const std::byte> payload);
        ClientRuntimeResult flushOutbound() noexcept;
        HeadlessClientResult close(TransportCloseMode mode = TransportCloseMode::Graceful) noexcept;

        HeadlessClientSession& session() noexcept { return *mSession; }
        const HeadlessClientSession& session() const noexcept { return *mSession; }
        std::optional<ResumeToken> takeResumeToken() noexcept;
        std::optional<ResumeToken> takeUnsubmittedResumeToken() noexcept;
        std::optional<PlayerCredential> takePlayerCredential() noexcept;
        std::uint64_t resumeLifetimeMilliseconds() const noexcept { return mResumeLifetimeMilliseconds; }
        CharacterLifecycle characterLifecycle() const noexcept { return mCharacterLifecycle; }
        CharacterProfileRevision characterProfileRevision() const noexcept { return mCharacterProfileRevision; }
        const std::optional<ReliableCharacterProfile>& confirmedCharacterProfile() const noexcept
        {
            return mCharacterProfile;
        }
        const std::optional<LatestWinsCombatSnapshot>& confirmedCombatSnapshot() const noexcept
        {
            return mCombatSnapshot;
        }
        std::optional<AuthenticationRejectionReason> authenticationRejection() const noexcept;
        const std::optional<SessionRejected>& protocolRejection() const noexcept;

    private:
        ClientSessionRuntime(TransportRuntime& transport, MonotonicClock& clock,
            std::unique_ptr<HeadlessClientSession> session, OutboundQueuePolicy outboundPolicy) noexcept;
        ClientRuntimeDrainResult fail(ClientRuntimeResult result) noexcept;
        ClientRuntimeQueueResult queueReliable(ReliableOperationBody body);
        struct PendingCompactTick
        {
            ServerTick serverTick = ServerTick::initial();
            CanonicalRevision canonicalRevision = CanonicalRevision::initial();
            std::uint8_t chunkCount = 1;
            std::uint8_t ageFrames = 0;
            std::vector<std::optional<CompactWorldSnapshotChunk>> chunks;
        };
        struct CachedSelfCombat
        {
            CombatRevision combatRevision = CombatRevision::initial();
            float health = 0.f;
            float maximumHealth = 0.f;
            float fatigue = 0.f;
            float maximumFatigue = 0.f;
            float magicka = 0.f;
            float maximumMagicka = 0.f;
            bool dead = false;
            KnockoutSnapshot knockout;
        };
        void resetCompactCaches() noexcept;
        void seedCompactCombatFromSnapshot(const LatestWinsCombatSnapshot& snapshot);
        bool commitCompactTick(PendingCompactTick& pending, ClientRuntimeAdvanceResult& result);
        void publishCompactCombatIfReady(ServerTick tick, CanonicalRevision revision,
            ClientRuntimeAdvanceResult& result, bool forceSameVersion = false);

        TransportRuntime& mTransport;
        MonotonicClock& mClock;
        std::unique_ptr<HeadlessClientSession> mSession;
        OutboundTransportQueue mOutbound;
        std::optional<ClientHello> mClientHello;
        std::optional<AuthenticationRequest> mAuthentication;
        std::optional<ResumeToken> mResumeToken;
        std::optional<PlayerCredential> mPlayerCredential;
        bool mMayAcceptPlayerCredential = false;
        std::uint64_t mResumeLifetimeMilliseconds = 0;
        CharacterLifecycle mCharacterLifecycle = CharacterLifecycle::NewCharacter;
        CharacterProfileRevision mCharacterProfileRevision = CharacterProfileRevision::initial();
        std::optional<ReliableCharacterProfile> mCharacterProfile;
        std::optional<ReliableCharacterProfile> mPendingCharacterProfile;
        std::vector<ReliableObservationBatch> mPendingObservations;
        // At most one decoded snapshot of each of five latest-wins kinds.
        // No session/presentation state is installed before authentication.
        std::vector<ClientRuntimeMessage> mPendingAuthenticationSnapshots;
        bool mResyncPending = false;
        bool mResyncPlayerBaselineObserved = false;
        bool mResyncActorBaselineObserved = false;
        bool mResyncObjectBaselineObserved = false;
        bool mResyncInventoryObserved = false;
        bool mResyncPlayerInventoryObserved = false;
        bool mResyncGroundItemsObserved = false;
        bool mResyncEquipmentObserved = false;
        bool mResyncCombatObserved = false;
        bool mResyncWeatherObserved = false;
        bool mResyncWorldTimeObserved = false;
        std::optional<CommandSequence> mLastQueuedSequence;
        std::optional<CommandSequence> mLastCharacterCommandSequence;
        ClientLocomotionHistory mLocomotionHistory;
        std::optional<LocomotionInputTick> mLastLocomotionInputTick;
        std::optional<LocomotionInputSequence> mLastLocomotionInputSequence;
        std::optional<SessionGeneration> mLastRetainedControlGeneration;
        MessageKind mLastRetainedControlKind = MessageKind::ClientPlayerControls;
        std::vector<std::byte> mLastRetainedControlPayload;
        std::vector<CompactControlInput> mRecentCompactControls;
        std::optional<PendingCompactTick> mPendingCompactTick;
        std::optional<std::pair<CanonicalRevision, ServerTick>> mLastAppliedCompactTick;
        std::optional<CachedSelfCombat> mCompactSelfCombat;
        std::vector<ActorCombatSnapshot> mCompactCombatActors;
        std::vector<PlayerCombatSnapshot> mCompactCombatPlayers;
        std::vector<ActorPresentationSnapshot> mCompactPresentation;
        std::vector<PhysicalProjectileSnapshot> mCompactProjectiles;
        std::vector<MagicProjectileSnapshot> mCompactMagicProjectiles;
        std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> mCompactSelfSkills{};
        bool mCompactSelfSkillsInitialized = false;
        std::vector<ActiveMagicEffectSnapshot> mCompactActiveEffects;
        std::optional<std::pair<ServerTick, CanonicalRevision>> mPendingReliableCombatVersion;
        std::optional<LatestWinsCombatSnapshot> mCombatSnapshot;
        std::optional<ReliableAmbientBatch> mLastAmbient;
        std::vector<ReliablePersonalDialogue> mPersonalDialogue;
        std::optional<AuthenticationRejectionReason> mAuthenticationRejection;
        std::optional<SessionRejected> mProtocolRejection;
    };
}

#endif
