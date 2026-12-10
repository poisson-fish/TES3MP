#include <tes3mp/client_locomotion.hpp>
#include <tes3mp/test_support/test_runner.hpp>

namespace
{
    using namespace TES3MP;

    template <class Value>
    Value value(std::uint64_t raw) { return *Value::fromValue(raw); }

    SpatialEntitySnapshot snapshot(CellId cell, std::uint64_t tick, Position3 position, std::uint64_t epoch = 5)
    {
        return SpatialEntitySnapshot(value<ServerTick>(tick), value<PlayerId>(1), value<EntityId>(2),
            value<AppearanceId>(3), value<EntityRevision>(4), value<AuthorityEpoch>(epoch),
            Transform(cell, position, Orientation3(Turn32::fromValue(0), Turn32::fromValue(0), Turn32::fromValue(0))),
            LinearVelocity3(0, 0, 0));
    }

    PlayerLocomotionInput input(std::uint64_t ordinal, PlayerMovementControls controls, std::uint32_t facing = 0)
    {
        return PlayerLocomotionInput(*LocomotionInputTick::fromValue(ordinal),
            *LocomotionInputSequence::fromValue(ordinal),
            LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(facing), controls));
    }
}

TES3MP_TEST_CASE("client_session.locomotion")
{
    const auto interior = CellId::interior(value<CellSpaceId>(1));
    ClientLocomotionHistory history;
    const PlayerMovementControls forward{ 0, 1024, 0, Turn32::fromValue(0), false };
    const PlayerMovementControls strafe{ 1024, 0, 0, Turn32::fromValue(0), false };
    TES3MP_REQUIRE(history.retain(value<CommandSequence>(1), input(1, forward, 7)));
    TES3MP_REQUIRE(history.retain(value<CommandSequence>(2), input(2, strafe, 8)));

    const auto baseline = snapshot(interior, 10, Position3(100, 200, 300));
    PlayerPhysicsBaseline physics;
    physics.consumedCommand = 1;
    physics.grounded = true;
    const auto replayed = history.reconcile(baseline, value<CommandSequence>(1), false, physics);
    TES3MP_REQUIRE(replayed.root == baseline.transform());
    TES3MP_REQUIRE(replayed.velocity == baseline.linearVelocity());
    TES3MP_REQUIRE(replayed.physics == physics);
    TES3MP_REQUIRE(replayed.physicsReplay.size() == 1
        && replayed.physicsReplay[0].intent().rootFacing() == Turn32::fromValue(8)
        && replayed.physicsReplay[0].intent().controls() == strafe
        && history.size() == 1);

    const auto repeated = history.reconcile(baseline, value<CommandSequence>(1), false, physics);
    TES3MP_REQUIRE(repeated == replayed && history.size() == 1);

    const auto exterior = CellId::exterior(value<CellSpaceId>(2), 0, 0);
    const auto discontinuity = history.reconcile(snapshot(exterior, 11, Position3(5, 6, 7)), std::nullopt, false, physics);
    TES3MP_REQUIRE(discontinuity.hardDiscontinuity && discontinuity.physicsReplay.empty() && history.size() == 0);

    // A respawn can return to a different position in the same exterior cell.
    // The new authority epoch must discard pre-death movement, once only.
    TES3MP_REQUIRE(history.retain(value<CommandSequence>(3), input(3, forward)));
    const auto spawn = snapshot(exterior, 12, Position3(500, 600, 700), 6);
    const auto respawn = history.reconcile(spawn, std::nullopt, false, physics);
    TES3MP_REQUIRE(respawn.hardDiscontinuity && respawn.root == spawn.transform()
        && respawn.velocity == LinearVelocity3(0, 0, 0)
        && respawn.physicsReplay.empty() && history.size() == 0);
    TES3MP_REQUIRE(!history.reconcile(spawn, std::nullopt, false, physics).hardDiscontinuity);

    history.clear();
    for (std::size_t index = 0; index < MaximumRetainedLocomotionInputs; ++index)
    {
        const auto ordinal = static_cast<std::uint64_t>(index + 1);
        TES3MP_REQUIRE(history.retain(value<CommandSequence>(ordinal), input(ordinal, forward)));
    }
    TES3MP_REQUIRE(!history.retain(value<CommandSequence>(MaximumRetainedLocomotionInputs + 1),
        input(MaximumRetainedLocomotionInputs + 1, forward)));
}
