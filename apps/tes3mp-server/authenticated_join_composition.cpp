#include "authenticated_join_composition.hpp"

#include "connection_session_coordinator.hpp"
#include "interest_projection.hpp"
#include "inventory_interest_projection.hpp"
#include "tes3mp/character_creation_protocol.hpp"
#include "tes3mp/protocol_frame.hpp"
#include "weather_projection.hpp"
#include "world_time_projection.hpp"

#include <cstdio>
#include <variant>

namespace TES3MP::ServerApp
{
    bool TransportJoinResponseQueue::enqueueJoinResponses(std::span<const std::byte> authentication,
        std::span<const std::byte> snapshot, const CanonicalServerState& before, const CanonicalServerState& after,
        const AuthenticatedJoinResult& join, ServerTick tick, CanonicalStateVersion stateVersion) noexcept
    try
    {
        if (!mSessions)
            return mQueues.enqueuePair(mConnection, TransportChannel::ReliableOrdered, authentication,
                       TransportChannel::LatestWins, snapshot)
                == TransportResult::Accepted;

        const auto revision = join.initialSnapshot.header().canonicalRevision();
        const bool neighborhoods = mNativeInventory != nullptr;
        auto baseline = projectInterestBaseline(
            after, join.session, tick, revision, stateVersion, neighborhoods, mNativeInventory);
        auto projected = projectInterestChanges(before, after, tick, revision, neighborhoods, mNativeInventory);
        if (!baseline || !projected)
            return false;

        auto weatherBaseline = mWorld ? projectWeatherBaseline(after, *mWorld, join.session, tick, revision)
                                      : std::optional<WeatherStateDelivery>{};
        auto worldTimeBaseline = mWorld ? projectWorldTimeBaseline(after, *mWorld, join.session, tick, revision)
                                        : std::optional<ReliableWorldTimeState>{};
        if (mWorld && (!weatherBaseline || !worldTimeBaseline))
            return false;

        std::optional<InventoryInterestDelivery> inventoryBaseline;
        std::optional<LatestWinsCombatSnapshot> combatSnapshot;
        if (mNativeInventory)
        {
            inventoryBaseline = mNativeInventory->projectInventory(after, join.session, tick, revision);
            combatSnapshot = mNativeInventory->projectCombat(after, join.session, tick, revision);
            if (!inventoryBaseline || !combatSnapshot)
                return false;
        }

        std::vector<std::vector<std::byte>> owned;
        std::vector<OutboundQueueSet::AtomicMessage> messages;
        std::size_t frameCapacity = 7 + projected->size() * 2 + (weatherBaseline ? weatherBaseline->chunks.size() : 0);
        if (inventoryBaseline)
            frameCapacity += inventoryBaseline->playerInventory.size() + inventoryBaseline->containers.size()
                + inventoryBaseline->groundItems.size() + 1;
        owned.reserve(frameCapacity);
        messages.reserve(owned.capacity());

        owned.emplace_back(authentication.begin(), authentication.end());
        auto baselineFrame = encodeProtocolFrame(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
            encodeReliableInterestBaseline(baseline->baseline));
        auto viewFrame = encodeProtocolFrame(
            MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot, encodeLatestWinsSnapshot(baseline->view));
        if (!std::holds_alternative<std::vector<std::byte>>(baselineFrame)
            || !std::holds_alternative<std::vector<std::byte>>(viewFrame))
            return false;
        owned.push_back(std::get<std::vector<std::byte>>(std::move(baselineFrame)));
        owned.push_back(std::get<std::vector<std::byte>>(std::move(viewFrame)));
        messages.push_back({ mConnection, TransportChannel::ReliableOrdered, owned[0] });
        messages.push_back({ mConnection, TransportChannel::ReliableOrdered, owned[1] });
        messages.push_back({ mConnection, TransportChannel::LatestWins, owned[2] });

        if (mCharacterContent)
        {
            auto profileFrame
                = encodeProtocolFrame(MessageClass::ReliableOperation, MessageKind::ReliableCharacterProfile,
                    encodeReliableCharacterProfile({ join.session, join.initialSnapshot.header().targetSessionGeneration(),
                        join.player, CharacterConfirmationResult::Confirmed, join.characterProfile,
                        join.initialSnapshot.header().canonicalRevision() }));
            if (!std::holds_alternative<std::vector<std::byte>>(profileFrame))
                return false;
            owned.push_back(std::get<std::vector<std::byte>>(std::move(profileFrame)));
            messages.push_back({ mConnection, TransportChannel::ReliableOrdered, owned.back() });
        }

        if (combatSnapshot)
        {
            auto combatFrame = encodeProtocolFrame(MessageClass::LatestWinsSnapshot,
                MessageKind::LatestWinsCombatSnapshot, encodeLatestWinsCombatSnapshot(*combatSnapshot));
            if (!std::holds_alternative<std::vector<std::byte>>(combatFrame))
                return false;
            owned.push_back(std::get<std::vector<std::byte>>(std::move(combatFrame)));
            messages.push_back({ mConnection, TransportChannel::LatestWins, owned.back() });
        }

        if (weatherBaseline && !appendWeatherMessages(owned, messages, mConnection, *weatherBaseline))
            return false;
        if (worldTimeBaseline && !appendWorldTimeMessage(owned, messages, mConnection, *worldTimeBaseline))
            return false;
        if (inventoryBaseline && !appendInventoryInterestMessages(owned, messages, mConnection, *inventoryBaseline))
            return false;

        for (const auto& delivery : *projected)
        {
            auto connection = mSessions->connectionForSession(delivery.targetSession);
            if (!connection)
                return false;
            auto first = encodeProtocolFrame(MessageClass::ReliableOperation, MessageKind::ReliableObservationBatch,
                encodeReliableObservationBatch(delivery.observations));
            auto second = encodeProtocolFrame(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
                encodeLatestWinsSnapshot(delivery.view));
            if (!std::holds_alternative<std::vector<std::byte>>(first)
                || !std::holds_alternative<std::vector<std::byte>>(second))
                return false;
            owned.push_back(std::get<std::vector<std::byte>>(std::move(first)));
            messages.push_back({ *connection, TransportChannel::ReliableOrdered, owned.back() });
            owned.push_back(std::get<std::vector<std::byte>>(std::move(second)));
            messages.push_back({ *connection, TransportChannel::LatestWins, owned.back() });
        }
        return mQueues.enqueueMessagesAtomically(messages) == TransportResult::Accepted;
    }
    catch (...)
    {
        return false;
    }

    JoinCompositionOutcome AuthenticatedJoinComposition::join(PrincipalId principal, SessionGeneration generation,
        ServerTick tick, ResumeTokenContext context, std::optional<AuthenticatedAdmission::PlayerClaim> playerClaim,
        std::optional<PlayerCredential> providedCredential, std::string username) noexcept
    {
        const bool clientProvidedCredential = providedCredential.has_value();
        auto prepared = playerClaim
            ? mJoins.prepareReattach(principal, *playerClaim, generation, tick)
            : mJoins.prepare(principal, generation, tick, std::move(providedCredential), std::move(username));
        if (!std::holds_alternative<AuthenticatedJoinPreparation>(prepared))
        {
            std::fprintf(stderr, "authenticated join preparation failed: %u\n",
                static_cast<unsigned>(std::get<AuthenticatedJoinError>(prepared)));
            return { JoinCompositionResult::JoinRejected, std::nullopt };
        }

        auto preparation = std::get<AuthenticatedJoinPreparation>(std::move(prepared));
        bool enrolledNativePlayer = false;
        const auto cancel = [this, id = preparation.id, player = preparation.join.player, &enrolledNativePlayer]() noexcept {
            if (enrolledNativePlayer && mNativeInventory)
            {
                mNativeInventory->unenrollLastPlayer(player);
                enrolledNativePlayer = false;
            }
            mJoins.cancel(id);
        };

        if (mNativeInventory && !mNativeInventory->hasEnrolledPlayer(preparation.join.player))
        {
            bool enrolled = false;
            try
            {
                enrolled = mNativeInventory->enrollPlayer(preparation.join.player);
            }
            catch (...)
            {
                enrolled = false;
            }
            if (!enrolled)
            {
                cancel();
                return { JoinCompositionResult::QueueRejected, std::nullopt };
            }
            enrolledNativePlayer = true;
        }

        auto issued = mAuthentication.issueInitial(principal, preparation.join.session, generation, context);
        if (!std::holds_alternative<AuthenticationAcceptedMessage>(issued))
        {
            cancel();
            return { JoinCompositionResult::TokenRejected, std::nullopt };
        }

        try
        {
            auto accepted = std::get<AuthenticationAcceptedMessage>(std::move(issued));
            auto playerCredential = clientProvidedCredential ? std::optional<PlayerCredential>{}
                                                             : mJoins.copyPendingPlayerCredential(preparation.id);
            if (mJoins.pendingCreatesPersistentIdentity(preparation.id) && !clientProvidedCredential
                && !playerCredential)
            {
                cancel();
                return { JoinCompositionResult::EncodingRejected, std::nullopt };
            }
            if (playerCredential)
            {
                auto withPlayerCredential = AuthenticationAcceptedMessage::create(accepted.takeToken(),
                    accepted.lifetimeMilliseconds(), std::move(*playerCredential), preparation.join.characterLifecycle,
                    preparation.join.profileRevision);
                if (!withPlayerCredential)
                {
                    cancel();
                    return { JoinCompositionResult::EncodingRejected, std::nullopt };
                }
                accepted = std::move(*withPlayerCredential);
            }
            else
            {
                auto withCharacterState
                    = AuthenticationAcceptedMessage::create(accepted.takeToken(), accepted.lifetimeMilliseconds(),
                        std::nullopt, preparation.join.characterLifecycle, preparation.join.profileRevision);
                if (!withCharacterState)
                {
                    cancel();
                    return { JoinCompositionResult::EncodingRejected, std::nullopt };
                }
                accepted = std::move(*withCharacterState);
            }
            const auto authenticationPayload = encodeAuthenticationAccepted(accepted);
            const auto snapshotPayload = encodeLatestWinsSnapshot(preparation.join.initialSnapshot);
            auto authenticationFrame = encodeProtocolFrame(
                MessageClass::SessionControl, MessageKind::AuthenticationAccepted, authenticationPayload);
            auto snapshotFrame = encodeProtocolFrame(
                MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot, snapshotPayload);
            if (!std::holds_alternative<std::vector<std::byte>>(authenticationFrame)
                || !std::holds_alternative<std::vector<std::byte>>(snapshotFrame))
            {
                cancel();
                return { JoinCompositionResult::EncodingRejected, std::nullopt };
            }
            const auto& authenticationBytes = std::get<std::vector<std::byte>>(authenticationFrame);
            const auto& snapshotBytes = std::get<std::vector<std::byte>>(snapshotFrame);
            const auto* candidate = mJoins.candidateState(preparation.id);
            const auto stateVersion = mJoins.candidateStateVersion(preparation.id);
            if (!candidate || !stateVersion
                || !mResponses.enqueueJoinResponses(authenticationBytes, snapshotBytes, mJoins.state(), *candidate,
                    preparation.join, tick, *stateVersion))
            {
                cancel();
                return { JoinCompositionResult::QueueRejected, std::nullopt };
            }
        }
        catch (...)
        {
            cancel();
            return { JoinCompositionResult::EncodingRejected, std::nullopt };
        }

        auto committed = mJoins.commit(preparation.id);
        if (auto* joined = std::get_if<AuthenticatedJoinResult>(&committed))
            return { JoinCompositionResult::Committed, std::move(*joined) };
        if (enrolledNativePlayer && mNativeInventory)
            mNativeInventory->unenrollLastPlayer(preparation.join.player);
        return { JoinCompositionResult::CommitRejected, std::nullopt };
    }
}
