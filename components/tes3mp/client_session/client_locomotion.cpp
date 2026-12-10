#include <tes3mp/client_locomotion.hpp>

#include <algorithm>

namespace TES3MP
{
    ClientLocomotionHistory::ClientLocomotionHistory()
    {
        mInputs.reserve(MaximumRetainedLocomotionInputs);
    }

    bool ClientLocomotionHistory::retain(
        CommandSequence commandSequence, PlayerLocomotionInput input) noexcept
    {
        if (mInputs.size() == MaximumRetainedLocomotionInputs
            || (!mInputs.empty()
                && (commandSequence <= mInputs.back().commandSequence
                    || input.inputSequence() <= mInputs.back().input.inputSequence()
                    || input.inputTick() < mInputs.back().input.inputTick())))
            return false;
        mInputs.push_back({ commandSequence, input });
        return true;
    }

    LocalLocomotionReconciliation ClientLocomotionHistory::reconcile(
        const SpatialEntitySnapshot& authoritative, std::optional<CommandSequence> acknowledgedCommand,
        bool hardDiscontinuity, std::optional<PlayerPhysicsBaseline> physics) noexcept
    {
        if (mBaseline
            && (mBaseline->player != authoritative.playerId() || mBaseline->entity != authoritative.entityId()
                || mBaseline->authorityEpoch != authoritative.authorityEpoch()
                || (mBaseline->cell != authoritative.transform().cell()
                    && !sameExteriorWorldspace(mBaseline->cell, authoritative.transform().cell()))
                || authoritative.serverTick() < mBaseline->tick))
            hardDiscontinuity = true;

        mBaseline = BaselineIdentity{ authoritative.playerId(), authoritative.entityId(),
            authoritative.authorityEpoch(), authoritative.transform().cell(), authoritative.serverTick() };
        if (hardDiscontinuity)
            mInputs.clear();
        else if (acknowledgedCommand)
            mInputs.erase(mInputs.begin(), std::find_if(mInputs.begin(), mInputs.end(), [&](const auto& retained) {
                return retained.commandSequence > *acknowledgedCommand;
            }));

        const Transform replayed = authoritative.transform();
        const LinearVelocity3 velocity = authoritative.linearVelocity();
        if (!physics)
            return { replayed, velocity, 0, hardDiscontinuity };

        LocalLocomotionReconciliation result{ replayed, velocity, 0, hardDiscontinuity, physics };
        try
        {
            result.physicsReplay.reserve(mInputs.size());
            for (const auto& retained : mInputs)
                result.physicsReplay.push_back(retained.input);
        }
        catch (...)
        {
            mInputs.clear();
            return { replayed, velocity, 0, true, physics };
        }
        return result;
    }

    void ClientLocomotionHistory::clear() noexcept
    {
        mInputs.clear();
        mBaseline.reset();
    }
}
