#ifndef TES3MP_SERVER_COMMAND_INTAKE_HPP
#define TES3MP_SERVER_COMMAND_INTAKE_HPP

#include "combat_replication.hpp"
#include "command_primitives.hpp"
#include "fixed_tick_scheduler.hpp"
#include "interactive_object_world.hpp"
#include "inventory_world.hpp"
#include "magic_use.hpp"
#include "movement_policy.hpp"
#include "observability.hpp"
#include "personal_dialogue.hpp"
#include "protocol_exchange.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace TES3MP
{
    inline constexpr std::size_t MaximumPendingServerCommands = 4096;
    inline constexpr std::size_t MaximumPendingServerCommandsPerSessionGeneration = 128;
    inline constexpr std::size_t MaximumServerCommandsPerTick = 1024;

    class PlayerMotionCommandProposal
    {
    public:
        constexpr explicit PlayerMotionCommandProposal(LinearVelocity3 desiredVelocity) noexcept
            : mDesiredVelocity(desiredVelocity)
        {
        }

        constexpr LinearVelocity3 desiredVelocity() const noexcept { return mDesiredVelocity; }

        friend constexpr bool operator==(PlayerMotionCommandProposal, PlayerMotionCommandProposal) noexcept = default;

    private:
        LinearVelocity3 mDesiredVelocity;
    };

    class CellTransitionCommandProposal
    {
    public:
        constexpr explicit CellTransitionCommandProposal(CellId requestedCell) noexcept
            : mRequestedCell(requestedCell)
        {
        }

        constexpr const CellId& requestedCell() const noexcept { return mRequestedCell; }

        friend constexpr bool operator==(
            const CellTransitionCommandProposal&, const CellTransitionCommandProposal&) noexcept = default;

    private:
        CellId mRequestedCell;
    };

    class PlayerLocomotionCommandProposal
    {
    public:
        constexpr PlayerLocomotionCommandProposal(
            LocomotionInputTick inputTick, LocomotionInputSequence inputSequence, LocomotionIntent intent) noexcept
            : mInputTick(inputTick)
            , mInputSequence(inputSequence)
            , mIntent(intent)
        {
        }

        constexpr LocomotionInputTick inputTick() const noexcept { return mInputTick; }
        constexpr LocomotionInputSequence inputSequence() const noexcept { return mInputSequence; }
        constexpr const LocomotionIntent& intent() const noexcept { return mIntent; }
        friend constexpr bool operator==(PlayerLocomotionCommandProposal, PlayerLocomotionCommandProposal) noexcept
            = default;

    private:
        LocomotionInputTick mInputTick;
        LocomotionInputSequence mInputSequence;
        LocomotionIntent mIntent;
    };

    class InteractiveObjectCommandProposal
    {
    public:
        InteractiveObjectCommandProposal(InteractiveObjectId objectId, CellId cell, Position3 interactionOrigin,
            ObjectRevision expectedRevision, ObjectInteractionKind kind, std::optional<KeyPrototypeId> requestedKey,
            std::optional<ItemStackId> requestedTool = std::nullopt,
            std::optional<InventoryRevision> expectedInventoryRevision = std::nullopt,
            std::optional<CombatRevision> expectedCombatRevision = std::nullopt) noexcept
            : mObjectId(objectId)
            , mCell(cell)
            , mInteractionOrigin(interactionOrigin)
            , mExpectedRevision(expectedRevision)
            , mKind(kind)
            , mRequestedKey(requestedKey)
            , mRequestedTool(requestedTool)
            , mExpectedInventoryRevision(expectedInventoryRevision)
            , mExpectedCombatRevision(expectedCombatRevision)
        {
        }

        constexpr InteractiveObjectId objectId() const noexcept { return mObjectId; }
        constexpr const CellId& cell() const noexcept { return mCell; }
        constexpr Position3 interactionOrigin() const noexcept { return mInteractionOrigin; }
        constexpr ObjectRevision expectedRevision() const noexcept { return mExpectedRevision; }
        constexpr ObjectInteractionKind kind() const noexcept { return mKind; }
        constexpr std::optional<KeyPrototypeId> requestedKey() const noexcept { return mRequestedKey; }
        constexpr std::optional<ItemStackId> requestedTool() const noexcept { return mRequestedTool; }
        constexpr std::optional<InventoryRevision> expectedInventoryRevision() const noexcept
        {
            return mExpectedInventoryRevision;
        }
        constexpr std::optional<CombatRevision> expectedCombatRevision() const noexcept
        {
            return mExpectedCombatRevision;
        }

        friend bool operator==(
            const InteractiveObjectCommandProposal&, const InteractiveObjectCommandProposal&) noexcept = default;

    private:
        InteractiveObjectId mObjectId;
        CellId mCell;
        Position3 mInteractionOrigin;
        ObjectRevision mExpectedRevision;
        ObjectInteractionKind mKind;
        std::optional<KeyPrototypeId> mRequestedKey;
        std::optional<ItemStackId> mRequestedTool;
        std::optional<InventoryRevision> mExpectedInventoryRevision;
        std::optional<CombatRevision> mExpectedCombatRevision;
    };

    class InventoryCommandProposal
    {
    public:
        explicit InventoryCommandProposal(InventoryTransactionCommand command) noexcept
            : mCommand(std::move(command))
        {
        }

        constexpr const InventoryTransactionCommand& command() const noexcept { return mCommand; }
        friend bool operator==(const InventoryCommandProposal&, const InventoryCommandProposal&) noexcept = default;

    private:
        InventoryTransactionCommand mCommand;
    };

    class MeleeAttackCommandProposal
    {
    public:
        explicit MeleeAttackCommandProposal(ClientMeleeAttackCommand command) noexcept
            : mCommand(std::move(command))
        {
        }
        constexpr const ClientMeleeAttackCommand& command() const noexcept { return mCommand; }
        friend constexpr bool operator==(const MeleeAttackCommandProposal&, const MeleeAttackCommandProposal&) noexcept
            = default;

    private:
        ClientMeleeAttackCommand mCommand;
    };

    class MagicUseCommandProposal
    {
    public:
        explicit MagicUseCommandProposal(ClientMagicUseCommand command) noexcept
            : mCommand(std::move(command))
        {
        }
        constexpr const ClientMagicUseCommand& command() const noexcept { return mCommand; }
        friend constexpr bool operator==(const MagicUseCommandProposal&, const MagicUseCommandProposal&) noexcept
            = default;

    private:
        ClientMagicUseCommand mCommand;
    };

    class DialogueChoiceCommandProposal
    {
    public:
        constexpr explicit DialogueChoiceCommandProposal(DialogueChoiceId choice) noexcept
            : mChoice(choice)
        {
        }

        constexpr DialogueChoiceId choice() const noexcept { return mChoice; }
        friend constexpr bool operator==(DialogueChoiceCommandProposal, DialogueChoiceCommandProposal) noexcept
            = default;

    private:
        DialogueChoiceId mChoice;
    };

    class WaitRestCommandProposal
    {
    public:
        constexpr explicit WaitRestCommandProposal(WaitRestRequest request) noexcept
            : mRequest(request)
        {
        }

        constexpr WaitRestRequest request() const noexcept { return mRequest; }
        friend constexpr bool operator==(WaitRestCommandProposal, WaitRestCommandProposal) noexcept = default;

    private:
        WaitRestRequest mRequest;
    };

    struct PlayerRespawnCommandProposal
    {
        PlayerRespawnRequest request;
        friend constexpr bool operator==(PlayerRespawnCommandProposal, PlayerRespawnCommandProposal) noexcept = default;
    };

    struct DialogueIntentCommandProposal
    {
        ClientDialogueIntent command;
        bool operator==(const DialogueIntentCommandProposal&) const = default;
    };

    struct PartyCommandProposal
    {
        ClientPartyCommand command;
        bool operator==(const PartyCommandProposal&) const = default;
    };

    using ServerCommandPayload = std::variant<PlayerMotionCommandProposal, CellTransitionCommandProposal,
        PlayerLocomotionCommandProposal, InteractiveObjectCommandProposal, InventoryCommandProposal,
        MeleeAttackCommandProposal, MagicUseCommandProposal, DialogueChoiceCommandProposal, WaitRestCommandProposal,
        PlayerRespawnCommandProposal, DialogueIntentCommandProposal, PartyCommandProposal>;

    class ServerCommandProposal
    {
    public:
        ServerCommandProposal(SessionId sessionId, SessionGeneration sessionGeneration, CommandSequence commandSequence,
            CommandId commandId, CanonicalRevision observedCanonicalRevision, EntityPrecondition entityPrecondition,
            DialogueIntentCommandProposal dialogue) noexcept
            : mSessionId(sessionId)
            , mSessionGeneration(sessionGeneration)
            , mCommandSequence(commandSequence)
            , mCommandId(commandId)
            , mObservedCanonicalRevision(observedCanonicalRevision)
            , mEntityPrecondition(entityPrecondition)
            , mPayload(std::move(dialogue))
        {
        }

        ServerCommandProposal(SessionId sessionId, SessionGeneration sessionGeneration, CommandSequence commandSequence,
            CommandId commandId, CanonicalRevision observedCanonicalRevision, EntityPrecondition entityPrecondition,
            PartyCommandProposal party) noexcept
            : mSessionId(sessionId)
            , mSessionGeneration(sessionGeneration)
            , mCommandSequence(commandSequence)
            , mCommandId(commandId)
            , mObservedCanonicalRevision(observedCanonicalRevision)
            , mEntityPrecondition(entityPrecondition)
            , mPayload(std::move(party))
        {
        }

        constexpr ServerCommandProposal(SessionId sessionId, SessionGeneration sessionGeneration,
            CommandSequence commandSequence, CommandId commandId, CanonicalRevision observedCanonicalRevision,
            EntityPrecondition entityPrecondition, PlayerRespawnCommandProposal respawn) noexcept
            : mSessionId(sessionId), mSessionGeneration(sessionGeneration), mCommandSequence(commandSequence),
              mCommandId(commandId), mObservedCanonicalRevision(observedCanonicalRevision),
              mEntityPrecondition(entityPrecondition), mPayload(respawn) {}

        constexpr ServerCommandProposal(SessionId sessionId, SessionGeneration sessionGeneration,
            CommandSequence commandSequence, CommandId commandId, CanonicalRevision observedCanonicalRevision,
            EntityPrecondition entityPrecondition, PlayerMotionCommandProposal motion) noexcept
            : mSessionId(sessionId)
            , mSessionGeneration(sessionGeneration)
            , mCommandSequence(commandSequence)
            , mCommandId(commandId)
            , mObservedCanonicalRevision(observedCanonicalRevision)
            , mEntityPrecondition(entityPrecondition)
            , mPayload(motion)
        {
        }

        ServerCommandProposal(SessionId sessionId, SessionGeneration sessionGeneration, CommandSequence commandSequence,
            CommandId commandId, CanonicalRevision observedCanonicalRevision, EntityPrecondition entityPrecondition,
            InteractiveObjectCommandProposal interaction) noexcept
            : mSessionId(sessionId)
            , mSessionGeneration(sessionGeneration)
            , mCommandSequence(commandSequence)
            , mCommandId(commandId)
            , mObservedCanonicalRevision(observedCanonicalRevision)
            , mEntityPrecondition(entityPrecondition)
            , mPayload(std::move(interaction))
        {
        }

        ServerCommandProposal(SessionId sessionId, SessionGeneration sessionGeneration, CommandSequence commandSequence,
            CommandId commandId, CanonicalRevision observedCanonicalRevision, EntityPrecondition entityPrecondition,
            MagicUseCommandProposal magic) noexcept
            : mSessionId(sessionId)
            , mSessionGeneration(sessionGeneration)
            , mCommandSequence(commandSequence)
            , mCommandId(commandId)
            , mObservedCanonicalRevision(observedCanonicalRevision)
            , mEntityPrecondition(entityPrecondition)
            , mPayload(std::move(magic))
        {
        }

        ServerCommandProposal(SessionId sessionId, SessionGeneration sessionGeneration, CommandSequence commandSequence,
            CommandId commandId, CanonicalRevision observedCanonicalRevision, EntityPrecondition entityPrecondition,
            InventoryCommandProposal inventory) noexcept
            : mSessionId(sessionId)
            , mSessionGeneration(sessionGeneration)
            , mCommandSequence(commandSequence)
            , mCommandId(commandId)
            , mObservedCanonicalRevision(observedCanonicalRevision)
            , mEntityPrecondition(entityPrecondition)
            , mPayload(std::move(inventory))
        {
        }

        ServerCommandProposal(SessionId sessionId, SessionGeneration sessionGeneration, CommandSequence commandSequence,
            CommandId commandId, CanonicalRevision observedCanonicalRevision, EntityPrecondition entityPrecondition,
            MeleeAttackCommandProposal melee) noexcept
            : mSessionId(sessionId)
            , mSessionGeneration(sessionGeneration)
            , mCommandSequence(commandSequence)
            , mCommandId(commandId)
            , mObservedCanonicalRevision(observedCanonicalRevision)
            , mEntityPrecondition(entityPrecondition)
            , mPayload(std::move(melee))
        {
        }

        constexpr ServerCommandProposal(SessionId sessionId, SessionGeneration sessionGeneration,
            CommandSequence commandSequence, CommandId commandId, CanonicalRevision observedCanonicalRevision,
            EntityPrecondition entityPrecondition, DialogueChoiceCommandProposal dialogue) noexcept
            : mSessionId(sessionId)
            , mSessionGeneration(sessionGeneration)
            , mCommandSequence(commandSequence)
            , mCommandId(commandId)
            , mObservedCanonicalRevision(observedCanonicalRevision)
            , mEntityPrecondition(entityPrecondition)
            , mPayload(dialogue)
        {
        }

        constexpr ServerCommandProposal(SessionId sessionId, SessionGeneration sessionGeneration,
            CommandSequence commandSequence, CommandId commandId, CanonicalRevision observedCanonicalRevision,
            EntityPrecondition entityPrecondition, WaitRestCommandProposal waitRest) noexcept
            : mSessionId(sessionId)
            , mSessionGeneration(sessionGeneration)
            , mCommandSequence(commandSequence)
            , mCommandId(commandId)
            , mObservedCanonicalRevision(observedCanonicalRevision)
            , mEntityPrecondition(entityPrecondition)
            , mPayload(waitRest)
        {
        }

        constexpr ServerCommandProposal(SessionId sessionId, SessionGeneration sessionGeneration,
            CommandSequence commandSequence, CommandId commandId, CanonicalRevision observedCanonicalRevision,
            EntityPrecondition entityPrecondition, PlayerLocomotionCommandProposal locomotion) noexcept
            : mSessionId(sessionId)
            , mSessionGeneration(sessionGeneration)
            , mCommandSequence(commandSequence)
            , mCommandId(commandId)
            , mObservedCanonicalRevision(observedCanonicalRevision)
            , mEntityPrecondition(entityPrecondition)
            , mPayload(locomotion)
        {
        }

        constexpr ServerCommandProposal(SessionId sessionId, SessionGeneration sessionGeneration,
            CommandSequence commandSequence, CommandId commandId, CanonicalRevision observedCanonicalRevision,
            EntityPrecondition entityPrecondition, CellTransitionCommandProposal transition) noexcept
            : mSessionId(sessionId)
            , mSessionGeneration(sessionGeneration)
            , mCommandSequence(commandSequence)
            , mCommandId(commandId)
            , mObservedCanonicalRevision(observedCanonicalRevision)
            , mEntityPrecondition(entityPrecondition)
            , mPayload(transition)
        {
        }

        constexpr SessionId sessionId() const noexcept { return mSessionId; }
        constexpr SessionGeneration sessionGeneration() const noexcept { return mSessionGeneration; }
        constexpr CommandSequence commandSequence() const noexcept { return mCommandSequence; }
        constexpr CommandId commandId() const noexcept { return mCommandId; }
        constexpr CanonicalRevision observedCanonicalRevision() const noexcept { return mObservedCanonicalRevision; }
        constexpr EntityPrecondition entityPrecondition() const noexcept { return mEntityPrecondition; }
        constexpr const ServerCommandPayload& payload() const noexcept { return mPayload; }

        friend constexpr bool operator==(ServerCommandProposal, ServerCommandProposal) noexcept = default;

    private:
        SessionId mSessionId;
        SessionGeneration mSessionGeneration;
        CommandSequence mCommandSequence;
        CommandId mCommandId;
        CanonicalRevision mObservedCanonicalRevision;
        EntityPrecondition mEntityPrecondition;
        ServerCommandPayload mPayload;
    };

    enum class CommandSubmissionResult : std::uint8_t
    {
        Accepted,
        PerSessionPendingLimit,
        GlobalPendingLimit,
        CoordinatorTerminated,
    };

    enum class ServerCommandPumpError : std::uint8_t
    {
        None,
        ClockMovedBackwards,
        DeadlineOverflow,
        TickExhausted,
        IngressOrdinalExhausted,
    };

    class StampedServerCommand
    {
    public:
        constexpr WriterAdmissionStamp stamp() const noexcept { return mStamp; }
        constexpr const ServerCommandProposal& proposal() const noexcept { return mProposal; }

        friend constexpr bool operator==(const StampedServerCommand&, const StampedServerCommand&) noexcept = default;

    private:
        friend class ServerCommandIntakeCoordinator;

        constexpr StampedServerCommand(WriterAdmissionStamp stamp, ServerCommandProposal proposal) noexcept
            : mStamp(stamp)
            , mProposal(proposal)
        {
        }

        WriterAdmissionStamp mStamp;
        ServerCommandProposal mProposal;
    };

    class ServerTickCommandBatch
    {
    public:
        constexpr ScheduledTick scheduledTick() const noexcept { return mScheduledTick; }
        std::span<const StampedServerCommand> commands() const noexcept { return mCommands; }

        friend bool operator==(const ServerTickCommandBatch&, const ServerTickCommandBatch&) noexcept = default;

    private:
        friend class ServerCommandIntakeCoordinator;

        ServerTickCommandBatch(ScheduledTick scheduledTick, std::vector<StampedServerCommand> commands) noexcept
            : mScheduledTick(scheduledTick)
            , mCommands(std::move(commands))
        {
        }

        ScheduledTick mScheduledTick;
        std::vector<StampedServerCommand> mCommands;
    };

    class ServerCommandPumpResult
    {
    public:
        constexpr ServerCommandPumpError error() const noexcept { return mError; }
        constexpr std::uint64_t dueTickLag() const noexcept { return mDueTickLag; }
        std::span<const ServerTickCommandBatch> batches() const noexcept { return mBatches; }
        constexpr explicit operator bool() const noexcept { return mError == ServerCommandPumpError::None; }

        friend bool operator==(const ServerCommandPumpResult&, const ServerCommandPumpResult&) noexcept = default;

    private:
        friend class ServerCommandIntakeCoordinator;

        ServerCommandPumpError mError = ServerCommandPumpError::None;
        std::uint64_t mDueTickLag = 0;
        std::vector<ServerTickCommandBatch> mBatches;
    };

    class ServerCommandIntakeCoordinator
    {
    public:
        ServerCommandIntakeCoordinator(const MonotonicClock& clock, Observability& observability,
            MonotonicInstant epoch, ServerTick nextTick, IngressOrdinal nextIngressOrdinal,
            TickEpoch tickEpoch = TickEpoch::Zero);

        ServerCommandIntakeCoordinator(const ServerCommandIntakeCoordinator&) = delete;
        ServerCommandIntakeCoordinator& operator=(const ServerCommandIntakeCoordinator&) = delete;
        ServerCommandIntakeCoordinator(ServerCommandIntakeCoordinator&&) = delete;
        ServerCommandIntakeCoordinator& operator=(ServerCommandIntakeCoordinator&&) = delete;

        CommandSubmissionResult submit(ServerCommandProposal proposal);
        ServerCommandPumpResult pump(TickPumpMode mode = TickPumpMode::CatchUpBatch);

        std::size_t pendingCount() const noexcept { return mPending.size(); }
        ServerTick nextTick() const noexcept { return mScheduler.nextTick(); }
        std::optional<IngressOrdinal> nextIngressOrdinal() const noexcept { return mNextIngressOrdinal; }
        ServerCommandPumpError terminalError() const noexcept { return mTerminalError; }

    private:
        std::size_t pendingFor(SessionId sessionId, SessionGeneration generation) const noexcept;
        void observeOutcome(CommandIntakeObservationOutcome outcome, std::uint64_t amount = 1) noexcept;
        void observePending() noexcept;
        void observeTickLag(std::uint64_t dueTickLag) noexcept;
        void observeEvent(CommandIntakeObservationOutcome outcome, EventSeverity severity) noexcept;
        ServerCommandPumpResult terminate(
            ServerCommandPumpError error, CommandIntakeObservationOutcome outcome, std::uint64_t dueTickLag) noexcept;

        Observability& mObservability;
        FixedTickScheduler mScheduler;
        std::vector<ServerCommandProposal> mPending;
        std::optional<IngressOrdinal> mNextIngressOrdinal;
        ServerCommandPumpError mTerminalError = ServerCommandPumpError::None;
    };
}

#endif
