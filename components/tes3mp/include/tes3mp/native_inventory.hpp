#ifndef TES3MP_NATIVE_INVENTORY_HPP
#define TES3MP_NATIVE_INVENTORY_HPP

#include "canonical_persistence.hpp"
#include "native_door.hpp"
#include "server_command_intake.hpp"
#include "wait_rest.hpp"

#include <functional>

namespace TES3MP
{
    class CharacterProfile;

    // The engine implementation owns detached candidates and its existing image.
    // Only the reducer supplies this serialized durability callback. Committed
    // authorizes nonthrowing engine installation before canonical publication.
    using NativeInventoryCommit = std::function<CanonicalDurabilityResult(std::span<const std::byte>)>;

    struct NativePlayerMotion
    {
        PlayerId player;
        Transform root;
        LinearVelocity3 velocity;
        LocomotionMode mode;
        PlayerPhysicsBaseline physics;
    };

    struct DirtyDoorChange
    {
        CellId cell;
        NativeDoorSnapshot door;
        friend bool operator==(const DirtyDoorChange&, const DirtyDoorChange&) noexcept = default;
    };

    class PreparedNativeInventory
    {
    public:
        virtual ~PreparedNativeInventory() = default;
        virtual std::optional<Transform> playerDestination() const { return {}; }
        virtual std::span<const std::pair<PlayerId, Transform>> playerRelocations() const { return {}; }
        virtual std::span<const NativePlayerMotion> playerMotions() const { return {}; }
        virtual bool changesInventory() const noexcept { return true; }
        virtual bool changesDoorsOnly() const noexcept { return false; }
        virtual std::span<const CellId> changedDoorCells() const noexcept { return {}; }
        virtual std::span<const DirtyDoorChange> changedDoors() const noexcept { return {}; }
        virtual bool hasAmbientInventoryMutation() const noexcept { return false; }
        virtual bool waitRestApplied() const noexcept { return false; }
        virtual std::optional<double> soloJailAdvanceHours() const noexcept { return std::nullopt; }
        virtual std::optional<std::pair<PlayerId, std::uint64_t>> requestedPlayerRespawn() const { return {}; }
        virtual CanonicalDurabilityResult commit(const NativeInventoryCommit& durability) noexcept = 0;
    };

    class NativeInventoryAuthority
    {
    public:
        // Application composition keeps this service and its loaded content
        // alive until the reducer and all preparations have been destroyed.
        virtual ~NativeInventoryAuthority() = default;

        virtual std::unique_ptr<PreparedNativeInventory> prepareCharacterCompletion(
            const CanonicalServerState&, PlayerId, const CharacterProfile&, ServerTick,
            std::span<const ItemPrototypeId> = {})
        {
            return {};
        }
        virtual std::unique_ptr<PreparedNativeInventory> prepareInventory(
            const CanonicalServerState& players, const ServerCommandProposal& command)
            = 0;
        virtual std::unique_ptr<PreparedNativeInventory> prepareMeleeAttack(
            const CanonicalServerState&, const ServerCommandProposal&, ServerTick)
        {
            return {};
        }
        virtual std::unique_ptr<PreparedNativeInventory> preparePlayerRespawn(
            const CanonicalServerState&, const ServerCommandProposal&)
        {
            return {};
        }
        virtual std::unique_ptr<PreparedNativeInventory> prepareMagicUse(
            const CanonicalServerState&, const ServerCommandProposal&, ServerTick)
        {
            return {};
        }
        virtual std::unique_ptr<PreparedNativeInventory> prepareDoorActivation(
            const CanonicalServerState&, const ServerCommandProposal&)
        {
            return {};
        }
        virtual bool appendDialogueIntent(const CanonicalServerState&, const ServerCommandProposal&,
            std::unique_ptr<PreparedNativeInventory>&, const CanonicalWorldState* = nullptr)
        {
            return false;
        }
        virtual bool appendPartyCommand(const CanonicalServerState&, const ServerCommandProposal&,
            std::unique_ptr<PreparedNativeInventory>&)
        {
            return false;
        }
        virtual bool appendScriptedActivation(const CanonicalServerState&, const ServerCommandProposal&,
            std::unique_ptr<PreparedNativeInventory>&, const CanonicalWorldState*)
        {
            return false;
        }
        virtual bool appendMagicUse(
            const CanonicalServerState&, const ServerCommandProposal&, ServerTick, PreparedNativeInventory&)
        {
            return false;
        }
        virtual bool appendMeleeAttack(
            const CanonicalServerState&, const ServerCommandProposal&, ServerTick, PreparedNativeInventory&)
        {
            return false;
        }

        virtual std::span<const std::byte> inventoryImage() const noexcept = 0;
        virtual bool ownsNativeDoor(InteractiveObjectId) const noexcept { return false; }
        // Owned scope identity; shared exploration is 1.
        virtual std::uint64_t physicalScope(PlayerId, const PreparedNativeInventory* = nullptr) const { return 1; }
        virtual std::optional<PlayerPhysicsBaseline> projectPlayerPhysics(
            const CanonicalServerState&, PlayerId, const PreparedNativeInventory* = nullptr) const
        {
            return {};
        }
        virtual bool allowsPlayerMovement(PlayerId) const { return true; }
        virtual std::unique_ptr<PreparedNativeInventory> prepareNativeTick(const CanonicalServerState& players,
            ServerTick tick, float seconds, std::unique_ptr<PreparedNativeInventory> command = {},
            const CanonicalWorldState* world = nullptr, std::optional<WaitRestRequest> waitRest = {},
            std::span<const ServerCommandProposal> playerControls = {})
        {
            (void)players;
            (void)tick;
            (void)seconds;
            (void)world;
            (void)waitRest;
            (void)playerControls;
            return command;
        }
        virtual void reportDoorObstruction(const CanonicalServerState&, const ClientDoorObstruction&, ServerTick) {}
    };
}

#endif
