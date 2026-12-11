#include "adapter.hpp"
#include "movement_mapping.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <ranges>
#include <source_location>

namespace TES3MP::OpenMWAdapter
{
    ClientHello makeClientHello(ContentManifestId contentManifest)
    {
        auto versions = currentProtocolVersionRange();
        std::vector optional{ vrPoseCapability() };
        auto offer = std::get<CapabilityOffer>(
            CapabilityOffer::create(std::move(versions), optional, {}, contentManifest));
        return ClientHello::fromOffer(std::move(offer));
    }

    namespace
    {
        constexpr std::uint64_t RetryIntervalNanoseconds = 1'000'000'000;
        constexpr std::uint64_t PoseSampleIntervalNanoseconds = 50'000'000;

        bool poseNegotiated(const ClientSessionRuntime& runtime) noexcept
        {
            const auto& hello = runtime.session().stateMachine().negotiatedHello();
            return hello
                && std::binary_search(
                    hello->negotiatedCapabilities().begin(), hello->negotiatedCapabilities().end(), vrPoseCapability());
        }

        struct ResumeContinuity
        {
            SessionId session;
            PlayerId player;
            EntityId entity;
            EntityRevision revision;
            std::optional<CommandSequence> acknowledged;
        };

        const SpatialEntitySnapshot* selfEntry(const LatestWinsSnapshot& snapshot)
        {
            const auto self = std::ranges::find_if(snapshot.view().entries(), [&](const auto& entry) {
                return entry.playerId() == snapshot.header().targetPlayerId()
                    && entry.entityId() == snapshot.header().targetEntityId();
            });
            return self == snapshot.view().entries().end() ? nullptr : &*self;
        }

        std::optional<ResumeContinuity> continuity(const LatestWinsSnapshot& snapshot)
        {
            const auto* self = selfEntry(snapshot);
            if (!self)
                return std::nullopt;
            return ResumeContinuity{ snapshot.header().targetSessionId(), snapshot.header().targetPlayerId(),
                snapshot.header().targetEntityId(), self->entityRevision(),
                snapshot.header().acknowledgedCommandSequence() };
        }

        bool preserves(const LatestWinsSnapshot& snapshot, SessionGeneration generation, const ResumeContinuity& prior)
        {
            const auto current = continuity(snapshot);
            // Commands already in flight may commit after the last snapshot
            // seen by the old connection. Resume must preserve identity and
            // never roll back its entity or command acknowledgement.
            return current && snapshot.header().targetSessionGeneration() == generation
                && current->session == prior.session && current->player == prior.player
                && current->entity == prior.entity && current->revision >= prior.revision
                && (!prior.acknowledged || (current->acknowledged
                    && *current->acknowledged >= *prior.acknowledged));
        }

        class Coordinator final : public EngineCoordinator
        {
        public:
            Coordinator(std::unique_ptr<TransportRuntime> transport, std::unique_ptr<MonotonicClock> clock,
                std::unique_ptr<ClientSessionRuntime> runtime, ReconnectConfiguration reconnect,
                SemanticInputProvider& input, PresentationProvider& presentation, ConnectionStatusProvider& status,
                ConnectionControlProvider* control, VrPoseInputProvider* poseInput,
                std::unique_ptr<PlayerCredentialPersistence> playerCredentials,
                MovementMetricSink* movementMetrics) noexcept
                : mTransport(std::move(transport))
                , mClock(std::move(clock))
                , mRuntime(std::move(runtime))
                , mReconnect(std::move(reconnect))
                , mInput(input)
                , mPresentation(presentation)
                , mStatus(status)
                , mControl(control)
                , mPoseInput(poseInput)
                , mPlayerCredentials(std::move(playerCredentials))
                , mMovementMetrics(movementMetrics)
                , mMotion(movementMetrics)
                , mPoseEvidence(movementMetrics)
            {
            }

            ~Coordinator() override
            {
                mInput.clearSessionState();
                mPresentation.clear();
                mPersonalDialogue.clear();
                mPersonalDialogueDirty.clear();
                mMovementLocked = false;
                mPersonalSpeakerDisposition.reset();
                mPendingPersonal.reset();
                mPendingParty.reset();
                mPendingDiscontinuityResyncAt.reset();
                mAppliedInventoryRevision.reset();
                mAppliedInventoryCell.reset();
                if (mRuntime)
                    mRuntime->close();
            }

            void frame(float) noexcept override
            {
                if (mClosed)
                    return;
                const auto now = mClock->now();
                if (!mRuntime)
                {
                    std::array<TransportEvent, TransportLimits::MaxRetainedEvents> events{};
                    const auto polled = mTransport->poll(events);
                    if (polled.result != TransportResult::Accepted
                        || std::ranges::any_of(std::span(events).first(polled.events),
                            [](const auto& event) { return event.kind == TransportEventKind::RuntimeFailed; }))
                    {
                        closeTerminal(ConnectionStatus::ResumeFailed);
                        return;
                    }
                    if (mResuming && mNextAttempt && now >= *mNextAttempt)
                        startResumeAttempt(now);
                    return;
                }
                if (mResuming && mResumeDeadline && now >= *mResumeDeadline)
                {
                    closeTerminal(ConnectionStatus::ResumeFailed);
                    return;
                }
                if (!mResuming && mReady && mControl && mControl->disconnectRequested())
                {
                    beginResume(now);
                    return;
                }

                const auto advanced = mRuntime->advance();
                if (advanced.result != ClientRuntimeResult::Accepted)
                {
                    handleRuntimeFailure(advanced.result, advanced.action, now);
                    return;
                }
                // Personal baselines can precede character/body installation.
                // Retain their persistent state across that early return, while
                // discarding transient output until the character is ready.
                for (const auto& view : advanced.personalDialogue)
                {
                    if (view.story == StockDialogueStory)
                        mMovementLocked = view.lockMovement;
                    if (view.speakerDisposition)
                        mPersonalSpeakerDisposition = *view.speakerDisposition;
                    auto found = std::ranges::find(mPersonalDialogue, view.story, &ReliablePersonalDialogue::story);
                    auto persistent = view;
                    persistent.response.clear();
                    persistent.messages.clear();
                    persistent.goodbye = false;
                    persistent.speakerTopics.reset();
                    if (found == mPersonalDialogue.end()) mPersonalDialogue.push_back(std::move(persistent));
                    else *found = std::move(persistent);
                    if (std::ranges::find(mPersonalDialogueDirty, view.story) == mPersonalDialogueDirty.end())
                        mPersonalDialogueDirty.push_back(view.story);
                    if (mPendingPersonal && view.story == mPendingPersonal->intent.story
                        && view.revision > mPendingPersonal->intent.revision)
                        mPendingPersonal.reset();
                    if (mPendingParty && view.story == mPendingParty->intent.story
                        && (view.encounter ? view.encounter->partyRevision : 0) > mPendingParty->priorPartyRevision)
                        mPendingParty.reset();
                }
                if (advanced.selfCrimeState)
                    mMovementLocked = advanced.selfCrimeState->movementLocked;
                if (advanced.inventoryReplicationCompleted || advanced.playerInventoryApplied
                    || advanced.groundItemsApplied || advanced.equipmentSnapshotApplied)
                    mHasInventoryLane = true;
                if (advanced.combatSnapshotApplied)
                    mHasCombatLane = true;
                if (advanced.weatherBaselineCompleted || advanced.weatherStateApplied)
                    mHasWeatherLane = true;
                if (advanced.worldTimeBaselineCompleted || advanced.worldTimeStateApplied)
                    mHasWorldTimeLane = true;
                if (mAwaitingResync)
                {
                    mResyncPlayerBaseline = mResyncPlayerBaseline || advanced.baselineCompleted;
                    mResyncInventory = mResyncInventory || advanced.inventoryReplicationCompleted;
                    mResyncCombat = mResyncCombat || advanced.combatSnapshotApplied;
                    mResyncWeather = mResyncWeather || advanced.weatherBaselineCompleted;
                    mResyncWorldTime = mResyncWorldTime || advanced.worldTimeBaselineCompleted;
                }
                if (advanced.authenticationAccepted)
                {
                    if (auto playerCredential = mRuntime->takePlayerCredential())
                    {
                        if (!mPlayerCredentials || !mPlayerCredentials->store(std::move(*playerCredential)))
                        {
                            closeTerminal(ConnectionStatus::TransportFailed);
                            return;
                        }
                    }
                    auto token = mRuntime->takeResumeToken();
                    const auto lifetime = mRuntime->resumeLifetimeMilliseconds();
                    if (!token || lifetime < MinimumResumeTokenLifetimeMilliseconds
                        || lifetime > MaximumResumeTokenLifetimeMilliseconds)
                    {
                        closeTerminal(mResuming ? ConnectionStatus::ResumeFailed : ConnectionStatus::TransportFailed);
                        return;
                    }
                    const auto deadline = lifetime <= std::numeric_limits<std::uint64_t>::max() / 1'000'000
                        ? sessionDeadline(now, lifetime * 1'000'000)
                        : std::nullopt;
                    if (!deadline)
                    {
                        closeTerminal(mResuming ? ConnectionStatus::ResumeFailed : ConnectionStatus::TransportFailed);
                        return;
                    }
                    mResumeToken = std::move(token);
                    mTokenDeadline = *deadline;
                    if (mRuntime->characterLifecycle() != CharacterLifecycle::EstablishedCharacter)
                        mStartedInCharacterCreation = true;
                    if (mResuming)
                        mResumeDeadline.reset();
                }

                const auto& snapshot = mRuntime->session().stateMachine().confirmedSnapshot();
                // The advertised lifetime bounds inactivity, not total playtime.
                // Only validated live snapshots renew the client's resume window.
                if (advanced.snapshotApplied && mResumeToken && !mResuming)
                    mTokenDeadline = sessionDeadline(now, mRuntime->resumeLifetimeMilliseconds() * 1'000'000);
                if (advanced.characterProfileApplied
                    && mRuntime->characterLifecycle() == CharacterLifecycle::EstablishedCharacter)
                {
                    const auto& profile = mRuntime->confirmedCharacterProfile();
                    if (profile && profile->result == CharacterConfirmationResult::Confirmed
                        && (!mInstalledCharacterProfileRevision
                            || profile->profile.revision() != *mInstalledCharacterProfileRevision))
                        mMinimumEstablishedSnapshotRevision = profile->canonicalRevision
                            ? profile->canonicalRevision
                            : mPendingCharacterCompletionRevision
                                ? mPendingCharacterCompletionRevision->next() : std::nullopt;
                    if (mMinimumEstablishedSnapshotRevision)
                        mCharacterInstallationDeadline = sessionDeadline(now, RetryIntervalNanoseconds);
                    mPendingCharacterCompletionRevision.reset();
                }
                if (snapshot)
                    mMotion.observeAcknowledgement(
                        snapshot->playerPhysics()
                            ? CommandSequence::fromValue(snapshot->playerPhysics()->consumedCommand)
                            : snapshot->header().acknowledgedCommandSequence(),
                        now);
                if (mPendingRespawn && snapshot && snapshot->header().acknowledgedCommandSequence()
                    && *snapshot->header().acknowledgedCommandSequence() >= *mPendingRespawn)
                    mPendingRespawn.reset();
                const auto& stateMachine = mRuntime->session().stateMachine();
                const bool completeInitialBaselines = stateMachine.interestBaselineComplete()
                    && (!mHasWeatherLane || stateMachine.weatherBaselineComplete())
                    && (!mHasWorldTimeLane || stateMachine.worldTimeBaselineComplete());
                if (mResuming && completeInitialBaselines
                    && (advanced.baselineCompleted || advanced.weatherBaselineCompleted
                        || advanced.worldTimeBaselineCompleted))
                {
                    const bool preserved = mAttemptGeneration && mContinuity && snapshot
                        && preserves(*snapshot, *mAttemptGeneration, *mContinuity);
                    if (!preserved)
                    {
                        closeTerminal(ConnectionStatus::ResumeFailed);
                        return;
                    }
                    mResuming = false;
                    mReady = true;
                    if (mPendingPersonal)
                    {
                        const auto queued
                            = mRuntime->queueDialogueIntent(mPendingPersonal->intent, mPendingPersonal->commandId);
                        if (queued.result != ClientRuntimeResult::Accepted || !queued.sequence)
                        {
                            closeForProviderFailure(ProviderResult::PresentationFailed);
                            return;
                        }
                        mPendingPersonal->sequence = *queued.sequence;
                        if (snapshot && selfEntry(*snapshot))
                            mPendingPersonal->priorServerTick = selfEntry(*snapshot)->serverTick();
                        if (const auto found = std::ranges::find(
                                mPersonalDialogue, mPendingPersonal->intent.story, &ReliablePersonalDialogue::story);
                            found != mPersonalDialogue.end() && found->serverTick > mPendingPersonal->priorServerTick)
                            mPendingPersonal->priorServerTick = found->serverTick;
                    }
                    mStatus.report(ConnectionStatus::Resumed);
                }
                const bool firstBaseline = !mResuming && completeInitialBaselines && !mReady
                    && (advanced.baselineCompleted || advanced.weatherBaselineCompleted
                        || advanced.worldTimeBaselineCompleted);
                if (firstBaseline)
                {
                    auto current = snapshot ? continuity(*snapshot) : std::nullopt;
                    if (!current || !snapshot)
                    {
                        closeTerminal(ConnectionStatus::TransportFailed);
                        return;
                    }
                    mContinuity = std::move(current);
                    mAttemptGeneration = snapshot->header().targetSessionGeneration();
                    mReady = true;
                    mPresentationBootstrapPending = true;
                }
                if (!mResuming && mReady && snapshot)
                    if (auto current = continuity(*snapshot))
                        mContinuity = std::move(current);
                if (mMinimumEstablishedSnapshotRevision && snapshot && mGameRunning)
                {
                    const auto revision = *mMinimumEstablishedSnapshotRevision;
                    const auto& state = mRuntime->session().stateMachine();
                    const auto& interest = state.confirmedInterestBaseline();
                    const auto& inventory = state.confirmedPlayerInventoryBaseline();
                    const auto& ground = state.confirmedGroundItemBaseline();
                    const auto& gear = state.confirmedEquipmentSnapshot();
                    const auto& combat = mRuntime->confirmedCombatSnapshot();
                    const auto* self = selfEntry(*snapshot);
                    const auto& profile = mRuntime->confirmedCharacterProfile();
                    const bool requireFullLanes = profile && profile->canonicalRevision.has_value();
                    const bool needInventory = requireFullLanes || mHasInventoryLane;
                    const bool needCombat = requireFullLanes || mHasCombatLane;
                    const bool bodyReady = !needInventory || (gear && gear->characterBodies && profile
                        && std::ranges::any_of(gear->appearances, [&](const auto& body) {
                            return body.player == snapshot->header().targetPlayerId()
                                && profile->profile.appearance() == body.appearance;
                        }));
                    const bool installedImageReady = state.interestBaselineComplete() && interest && self
                        && bodyReady
                        && snapshot->header().canonicalRevision() >= revision
                        && (!needInventory || (state.inventoryReplicationComplete()
                            && inventory && ground && gear && ground->cell == self->transform().cell()
                            && (!mAwaitingResync || mResyncInventory)
                            && inventory->header.canonicalRevision >= revision
                            && ground->header.canonicalRevision >= revision
                            && ground->header.canonicalRevision >= interest->canonicalRevision()
                            && gear->canonicalRevision >= revision))
                        && (!needCombat || (combat && combat->canonicalRevision() >= revision));
                    if (installedImageReady)
                    {
                        if (profile && mPresentation.applyCharacterProfile(profile->profile, now) != ProviderResult::Accepted)
                        {
                            closeForProviderFailure(ProviderResult::ContentMappingFailed);
                            return;
                        }
                        if (profile) mInstalledCharacterProfileRevision = profile->profile.revision();
                        mMinimumInventoryRevision = revision;
                        mMinimumEstablishedSnapshotRevision.reset();
                        mCharacterInstallationDeadline.reset();
                        mStartedInCharacterCreation = false;
                        // Replay retained lanes even if their delivery preceded the profile.
                        mPresentationBootstrapPending = true;
                    }
                    else if (mCharacterInstallationDeadline && now >= *mCharacterInstallationDeadline
                        && !mAwaitingResync)
                    {
                        if (!beginResync(ResyncReason::EntityRevisionMismatch))
                        {
                            closeTerminal(ConnectionStatus::TransportFailed);
                            return;
                        }
                        mCharacterInstallationDeadline = sessionDeadline(now, RetryIntervalNanoseconds);
                    }
                }
                if (mRuntime->characterLifecycle() != CharacterLifecycle::EstablishedCharacter
                    || mMinimumEstablishedSnapshotRevision)
                {
                    if (mReady && mGameRunning && mControl
                        && mControl->advanceCharacterCreation(now) != ProviderResult::Accepted)
                    {
                        closeForProviderFailure(ProviderResult::PresentationFailed);
                        return;
                    }
                    if (mRuntime->flushOutbound() != ClientRuntimeResult::Accepted)
                        handleRuntimeFailure(
                            ClientRuntimeResult::TransportFailed, ClientSessionAction::SessionClosed, now);
                    return;
                }
                // Configure public body membership before motion can create a replica.
                // Until its first equipment image arrives, a chargen peer has no remote bodies.
                const auto& publicEquipment = mRuntime->session().stateMachine().confirmedEquipmentSnapshot();
                if (mGameRunning && mPresentation.setPlayerAppearances(
                        publicEquipment ? publicEquipment->characterBodies : mHasInventoryLane,
                        publicEquipment ? std::span<const PublicPlayerAppearance>(publicEquipment->appearances)
                                        : std::span<const PublicPlayerAppearance>{}) != ProviderResult::Accepted)
                {
                    closeForProviderFailure(ProviderResult::ContentMappingFailed);
                    return;
                }
                const bool localSpatialChanged = mPresentationBootstrapPending || advanced.baselineCompleted
                    || advanced.snapshotApplied || advanced.observationApplied;
                const bool spatialStateChanged = localSpatialChanged || advanced.equipmentSnapshotApplied;
                std::optional<LocalLocomotionReconciliation> localReconciliation;
                if (localSpatialChanged && snapshot && mRuntime->session().stateMachine().interestBaselineComplete())
                {
                    localReconciliation
                        = mRuntime->reconcileLocalPresentation(firstBaseline || mPresentationBootstrapPending);
                    if (localReconciliation && localReconciliation->hardDiscontinuity)
                    {
                        mMotion = MotionIntentTracker(mMovementMetrics);
                        if (!firstBaseline && !mPresentationBootstrapPending)
                        {
                            // Drop old-cell semantic targets and reset desktop
                            // control sampling across the discontinuous move.
                            mInput.clearSessionState();
                            mAppliedInventoryRevision.reset();
                            mAppliedInventoryCell.reset();
                            mPendingDiscontinuityResyncAt.reset();
                            const auto& inv = mRuntime->session().stateMachine().confirmedPlayerInventoryBaseline();
                            const auto& ground = mRuntime->session().stateMachine().confirmedGroundItemBaseline();
                            const auto& equip = mRuntime->session().stateMachine().confirmedEquipmentSnapshot();
                            const auto& interest = mRuntime->session().stateMachine().confirmedInterestBaseline();
                            const auto* self = selfEntry(*snapshot);
                            const bool destinationInventoryReady = inv && ground && equip && interest && self
                                && ground->cell == self->transform().cell()
                                && ground->header.canonicalRevision >= interest->canonicalRevision()
                                && equip->canonicalRevision >= interest->canonicalRevision()
                                && mRuntime->session().stateMachine().inventoryReplicationComplete();
                            mMinimumInventoryRevision = destinationInventoryReady
                                ? ground->header.canonicalRevision
                                : snapshot->header().canonicalRevision();
                            const bool destinationInventoryStale = inv && ground && self
                                && ground->cell == self->transform().cell()
                                && ground->header.canonicalRevision < snapshot->header().canonicalRevision();
                            if (mHasInventoryLane && !destinationInventoryReady && !mAwaitingResync)
                            {
                                if (destinationInventoryStale)
                                {
                                    if (!beginResync(ResyncReason::EntityRevisionMismatch))
                                    {
                                        closeTerminal(ConnectionStatus::TransportFailed);
                                        return;
                                    }
                                }
                                else
                                    mPendingDiscontinuityResyncAt = sessionDeadline(now, 250'000'000);
                            }
                        }
                    }
                }
                if (mPendingDiscontinuityResyncAt && mGameRunning && snapshot
                    && mRuntime->session().stateMachine().interestBaselineComplete())
                {
                    const auto& inv = mRuntime->session().stateMachine().confirmedPlayerInventoryBaseline();
                    const auto& ground = mRuntime->session().stateMachine().confirmedGroundItemBaseline();
                    const auto& equip = mRuntime->session().stateMachine().confirmedEquipmentSnapshot();
                    const auto& interest = mRuntime->session().stateMachine().confirmedInterestBaseline();
                    const auto* self = selfEntry(*snapshot);
                    const bool destinationInventoryReady = inv && ground && equip && interest && self
                        && ground->cell == self->transform().cell()
                        && ground->header.canonicalRevision >= interest->canonicalRevision()
                        && equip->canonicalRevision >= interest->canonicalRevision()
                        && (!mMinimumInventoryRevision
                            || ground->header.canonicalRevision >= *mMinimumInventoryRevision)
                        && mRuntime->session().stateMachine().inventoryReplicationComplete();
                    if (destinationInventoryReady || mAwaitingResync)
                        mPendingDiscontinuityResyncAt.reset();
                    else if (now >= *mPendingDiscontinuityResyncAt)
                    {
                        mPendingDiscontinuityResyncAt.reset();
                        if (!beginResync(ResyncReason::EntityRevisionMismatch))
                        {
                            closeTerminal(ConnectionStatus::TransportFailed);
                            return;
                        }
                    }
                }
                if (mGameRunning && mRuntime->characterLifecycle() == CharacterLifecycle::EstablishedCharacter
                    && spatialStateChanged && snapshot && mRuntime->session().stateMachine().interestBaselineComplete())
                {
                    std::uint8_t tailSubsteps = 2;
                    if (localReconciliation && localReconciliation->physics
                        && !localReconciliation->physicsReplay.empty())
                        tailSubsteps = mMotion.latestControlSubsteps(
                            localReconciliation->physicsReplay.back().inputSequence(), now);
                    mPresentation.setPendingControlReplaySubsteps(tailSubsteps);
                    const auto applied = mPresentation.applyAuthoritative(
                        *snapshot, mRuntime->session().observedPlayers(), true, now, localReconciliation);
                    if (applied != ProviderResult::Accepted)
                    {
                        closeForProviderFailure(applied);
                        return;
                    }
                }
                const auto& playerBaseline = mRuntime->session().stateMachine().confirmedInterestBaseline();
                const auto& playerInventory = mRuntime->session().stateMachine().confirmedPlayerInventoryBaseline();
                const auto& groundItems = mRuntime->session().stateMachine().confirmedGroundItemBaseline();
                const auto& equipment = mRuntime->session().stateMachine().confirmedEquipmentSnapshot();
                // Public equipment is a session-bound latest-wins image. Private
                // stacks and ground delivery do not own remote presentation.
                if (mGameRunning && equipment && playerBaseline && snapshot
                    && (mPresentationBootstrapPending || advanced.equipmentSnapshotApplied
                        || advanced.baselineCompleted || advanced.snapshotApplied)
                    && equipment->canonicalRevision >= playerBaseline->canonicalRevision()
                    && (!mMinimumInventoryRevision || equipment->canonicalRevision >= *mMinimumInventoryRevision))
                {
                    const auto applied = mPresentation.applyPublicEquipment(*equipment, now);
                    if (applied != ProviderResult::Accepted)
                    {
                        closeForProviderFailure(applied);
                        return;
                    }
                }
                std::optional<CanonicalRevision> effectiveInvRev;
                if (playerInventory && groundItems)
                {
                    CanonicalRevision maxRev = std::max(
                        playerInventory->header.canonicalRevision, groundItems->header.canonicalRevision);
                    for (const auto& container :
                        mRuntime->session().stateMachine().confirmedContainerInventoryBaselines())
                    {
                        if (container.header.canonicalRevision > maxRev)
                            maxRev = container.header.canonicalRevision;
                    }
                    effectiveInvRev = maxRev;
                }
                const bool inventoryBaselineChanged = mPresentationBootstrapPending
                    || advanced.inventoryReplicationCompleted || advanced.playerInventoryApplied
                    || advanced.containerInventoryApplied || advanced.groundItemsApplied;
                const bool pendingUnappliedInventory = effectiveInvRev && groundItems
                    && (!mAppliedInventoryRevision || *mAppliedInventoryRevision != *effectiveInvRev
                        || mAppliedInventoryCell != groundItems->cell);
                if (mGameRunning
                    && (inventoryBaselineChanged
                        || ((advanced.equipmentSnapshotApplied || advanced.baselineCompleted
                                || advanced.snapshotApplied)
                            && pendingUnappliedInventory))
                    && playerInventory && groundItems && equipment && playerBaseline && snapshot
                    && selfEntry(*snapshot) && groundItems->cell == selfEntry(*snapshot)->transform().cell()
                    && groundItems->header.canonicalRevision >= playerBaseline->canonicalRevision()
                    && equipment->canonicalRevision >= playerBaseline->canonicalRevision()
                    && (!mMinimumInventoryRevision || *effectiveInvRev >= *mMinimumInventoryRevision)
                    && (!mAwaitingResync || mResyncInventory)
                    && mRuntime->session().stateMachine().inventoryReplicationComplete())
                {
                    const auto applied = mPresentation.applyInventory(*playerInventory,
                        mRuntime->session().stateMachine().confirmedContainerInventoryBaselines(), *groundItems,
                        *equipment, now);
                    if (applied != ProviderResult::Accepted)
                    {
                        closeForProviderFailure(applied);
                        return;
                    }
                    mAppliedInventoryRevision = *effectiveInvRev;
                    mAppliedInventoryCell = groundItems->cell;
                    mPendingDiscontinuityResyncAt.reset();
                }
                // Ground baselines are already complete, committed, session-bound
                // images. Door motion must not starve behind newer private inventory,
                // equipment or movement revisions while a door is swinging.
                if (mGameRunning && groundItems && groundItems->nativeWorld && snapshot && playerBaseline
                    && (mPresentationBootstrapPending || advanced.groundItemsApplied || advanced.doorStateApplied
                        || advanced.baselineCompleted || advanced.snapshotApplied)
                    && selfEntry(*snapshot) && groundItems->cell == selfEntry(*snapshot)->transform().cell()
                    && groundItems->header.canonicalRevision >= playerBaseline->canonicalRevision()
                    && (!mMinimumInventoryRevision
                        || groundItems->header.canonicalRevision >= *mMinimumInventoryRevision)
                    && (!mAwaitingResync || mResyncInventory)
                    && mRuntime->session().stateMachine().interestBaselineComplete())
                {
                    const auto applied = mPresentation.applyNativeDoors(*groundItems, now);
                    if (applied != ProviderResult::Accepted)
                    {
                        closeForProviderFailure(applied);
                        return;
                    }
                }
                const auto& combat = mRuntime->confirmedCombatSnapshot();
                if (mGameRunning
                    && (mPresentationBootstrapPending || advanced.combatSnapshotApplied
                        || !advanced.combatEvents.empty())
                    && combat)
                {
                    if (mPresentation.applyCombat(*combat, advanced.combatEvents, now) != ProviderResult::Accepted)
                    {
                        closeForProviderFailure(ProviderResult::PresentationFailed);
                        return;
                    }
                }
                const auto weatherTick = mRuntime->session().stateMachine().confirmedWeatherServerTick();
                if (mGameRunning && weatherTick
                    && (mPresentationBootstrapPending || advanced.weatherStateApplied
                        || advanced.weatherBaselineCompleted)
                    && mRuntime->session().stateMachine().weatherBaselineComplete())
                {
                    const auto applied = mPresentation.applyWeather(
                        mRuntime->session().stateMachine().confirmedWeather(), *weatherTick, now);
                    if (applied != ProviderResult::Accepted)
                    {
                        closeForProviderFailure(applied);
                        return;
                    }
                }
                const auto& worldTime = mRuntime->session().stateMachine().confirmedWorldTime();
                if (mGameRunning && worldTime
                    && (mPresentationBootstrapPending || advanced.worldTimeStateApplied
                        || advanced.worldTimeBaselineCompleted)
                    && mRuntime->session().stateMachine().worldTimeBaselineComplete())
                {
                    const auto applied = mPresentation.applyWorldTime(*worldTime, now);
                    if (applied != ProviderResult::Accepted)
                    {
                        closeForProviderFailure(applied);
                        return;
                    }
                }
                if (mGameRunning && snapshot)
                {
                    mPoseEvidence.retain(snapshot->view().entries());
                    for (const auto& pose : advanced.poseSnapshots)
                    {
                        const auto observed = std::ranges::find_if(snapshot->view().entries(), [&](const auto& entry) {
                            return entry.playerId() == pose.sourcePlayerId() && entry.entityId() == pose.rootEntityId()
                                && entry.authorityEpoch() == pose.rootAuthorityEpoch();
                        });
                        if (observed == snapshot->view().entries().end()
                            || mPresentation.applyVrPose(pose, now) != ProviderResult::Accepted)
                        {
                            closeForProviderFailure(ProviderResult::PresentationFailed);
                            return;
                        }
                        mPoseEvidence.observe(
                            pose.rootEntityId(), pose.rootAuthorityEpoch(), pose.sampleSequence(), now);
                    }
                }
                mPoseEvidence.advance(now);
                if (mGameRunning && snapshot)
                {
                    for (const auto& entry : snapshot->view().entries())
                    {
                        if (entry.playerId() == snapshot->header().targetPlayerId()
                            && entry.entityId() == snapshot->header().targetEntityId())
                            continue;
                        if (mPresentation.applyVrPoseWeight(entry.entityId(), entry.authorityEpoch(),
                                mPoseEvidence.poseWeight(entry.entityId(), entry.authorityEpoch(), now))
                            != ProviderResult::Accepted)
                        {
                            closeForProviderFailure(ProviderResult::PresentationFailed);
                            return;
                        }
                    }
                }
                for (const auto story : mPersonalDialogueDirty)
                {
                    bool deliveredLive = false;
                    for (const auto& live : advanced.personalDialogue)
                        if (live.story == story)
                        {
                            deliveredLive = true;
                            if (mPresentation.applyPersonalDialogue(live, now) != ProviderResult::Accepted)
                            {
                                closeForProviderFailure(ProviderResult::PresentationFailed);
                                return;
                            }
                        }
                    if (!deliveredLive)
                    {
                        const auto& view = *std::ranges::find(mPersonalDialogue, story, &ReliablePersonalDialogue::story);
                        if (mPresentation.applyPersonalDialogue(view, now) != ProviderResult::Accepted)
                        {
                            closeForProviderFailure(ProviderResult::PresentationFailed);
                            return;
                        }
                    }
                }
                mPersonalDialogueDirty.clear();
                if (mPendingPersonal && snapshot)
                {
                    const auto ack = snapshot->header().acknowledgedCommandSequence();
                    if (ack && *ack >= mPendingPersonal->sequence
                        && std::ranges::any_of(mPersonalDialogue, [&](const auto& view) {
                               return view.story == mPendingPersonal->intent.story
                                   && (view.canonicalRevision >= snapshot->header().canonicalRevision()
                                       || view.serverTick > mPendingPersonal->priorServerTick);
                           }))
                        mPendingPersonal.reset();
                }
                if (mPendingParty && snapshot)
                {
                    const auto ack = snapshot->header().acknowledgedCommandSequence();
                    if (ack && *ack >= mPendingParty->sequence
                        && std::ranges::any_of(mPersonalDialogue, [&](const auto& view) {
                               return view.story == mPendingParty->intent.story
                                   && (view.canonicalRevision >= snapshot->header().canonicalRevision()
                                       || view.serverTick > mPendingParty->priorServerTick);
                           }))
                        mPendingParty.reset();
                }
                for (const auto& output : advanced.ambient)
                    if (mPresentation.applyAmbient(output, now) != ProviderResult::Accepted)
                    {
                        closeForProviderFailure(ProviderResult::PresentationFailed);
                        return;
                    }
                if (mGameRunning
                    && (advanced.selfAllSkills || advanced.selfCrimeState || advanced.jailServed
                        || !advanced.voiceCues.empty() || !advanced.notifications.empty()
                        || advanced.pickpocketSession))
                {
                    if (mPresentation.applyAiCrimeCue(advanced.selfAllSkills, advanced.selfCrimeState,
                            advanced.jailServed, advanced.voiceCues, advanced.notifications,
                            advanced.pickpocketSession, now)
                        != ProviderResult::Accepted)
                    {
                        closeForProviderFailure(ProviderResult::PresentationFailed);
                        return;
                    }
                }
                if (mGameRunning && mPresentation.advance(now) != ProviderResult::Accepted)
                {
                    closeForProviderFailure(ProviderResult::PresentationFailed);
                    return;
                }
                if (mGameRunning)
                    mPresentationBootstrapPending = false;
                if (mAwaitingResync && mResyncPlayerBaseline
                    && (!mResyncRequiresInventory || mResyncInventory)
                    && (!mResyncRequiresCombat || mResyncCombat)
                    && (!mResyncRequiresWeather || mResyncWeather)
                    && (!mResyncRequiresWorldTime || mResyncWorldTime))
                {
                    mAwaitingResync = false;
                    if (mControl) mControl->resyncCompleted();
                }
                if (mResuming || !mReady || !mGameRunning)
                {
                    if (mRuntime->flushOutbound() != ClientRuntimeResult::Accepted)
                        handleRuntimeFailure(
                            ClientRuntimeResult::TransportFailed, ClientSessionAction::SessionClosed, now);
                    return;
                }
                if (mClosed)
                    return;
                if (mControl)
                {
                    if (auto reason = mControl->resyncRequested())
                    {
                        if (mAwaitingResync || !beginResync(*reason))
                        {
                            closeTerminal(ConnectionStatus::TransportFailed);
                            return;
                        }
                    }
                }

                if (mReady)
                {
                    if (auto interaction = mInput.captureObjectInteraction())
                    {
                        const auto queued = mRuntime->queueInteractObject(interaction->objectId,
                            interaction->targetCell, interaction->interactionOrigin, interaction->expectedRevision,
                            interaction->kind, interaction->requestedKey, interaction->requestedTool,
                            interaction->expectedInventoryRevision, interaction->expectedCombatRevision);
                        if (queued.result != ClientRuntimeResult::QueueRejected
                            && (queued.result != ClientRuntimeResult::Accepted || !queued.sequence))
                        {
                            closeTerminal(ConnectionStatus::TransportFailed);
                            return;
                        }
                    }
                }
                if (mReady && !mAwaitingResync && mRuntime->session().stateMachine().inventoryReplicationComplete())
                {
                    if (auto transaction = mInput.captureInventoryTransaction())
                    {
                        const auto queued = mRuntime->queueInventoryTransaction(transaction->kind, transaction->prototypeId,
                                transaction->stackId, transaction->count, transaction->expectedInventoryRevision,
                                transaction->interactionOrigin, transaction->containerId, transaction->slot,
                                transaction->expectedContainerRevision, transaction->expectedWorldItemRevision, transaction->placement);
                        if (queued.result != ClientRuntimeResult::QueueRejected
                            && (queued.result != ClientRuntimeResult::Accepted || !queued.sequence))
                        {
                            closeTerminal(ConnectionStatus::TransportFailed);
                            return;
                        }
                    }
                }
                if (mReady && !mAwaitingResync)
                {
                    if (auto attack = mInput.captureMeleeAttack())
                    {
                        const auto queued = mRuntime->queueMeleeAttack(attack->target, attack->sourceTick,
                            attack->expectedAttackerRevision, attack->expectedTargetRevision, attack->attackType,
                            attack->attackStrength, attack->aimPoint, attack->targetPlayer);
                        if (queued.result != ClientRuntimeResult::QueueRejected
                            && (queued.result != ClientRuntimeResult::Accepted || !queued.sequence))
                        {
                            closeTerminal(ConnectionStatus::TransportFailed);
                            return;
                        }
                    }
                    if (auto magic = mInput.captureMagicUse())
                    {
                        const auto queued = mRuntime->queueMagicUse(magic->sourceKind, magic->sourceId,
                            magic->targetKind, magic->targetId, magic->sourceTick, magic->expectedCasterRevision,
                            magic->expectedTargetRevision, magic->expectedInventoryRevision);
                        if (queued.result != ClientRuntimeResult::QueueRejected
                            && (queued.result != ClientRuntimeResult::Accepted || !queued.sequence))
                        {
                            closeTerminal(ConnectionStatus::TransportFailed);
                            return;
                        }
                    }
                }
                if (snapshot && !mAwaitingResync && mRuntime->session().stateMachine().interestBaselineComplete())
                {
                    if (auto intent = mInput.samplePlayerControls())
                        mMotion.sample(std::move(*intent), now);
                    const auto* self = selfEntry(*snapshot);
                    if (!self)
                    {
                        closeTerminal(ConnectionStatus::TransportFailed);
                        return;
                    }
                    if (auto intent = mMotion.next())
                    {
                        const LocomotionIntent queuedIntent = *intent;
                        const auto queued = mRuntime->queueLocomotionIntent(std::move(*intent));
                        // Keep desired controls and a pending jump edge until
                        // acknowledgement frees replay capacity. A rejected
                        // sample consumes neither a sequence nor prediction time.
                        const bool backpressured = queued.result == ClientRuntimeResult::QueueRejected;
                        if (!backpressured && (queued.result != ClientRuntimeResult::Accepted || !queued.sequence
                            || !mMotion.markQueued(*queued.sequence, queuedIntent, now)))
                        {
                            closeTerminal(ConnectionStatus::TransportFailed);
                            return;
                        }
                    }
                    if (mPoseInput && poseNegotiated(*mRuntime) && (!mNextPoseSample || now >= *mNextPoseSample))
                    {
                        if (auto pose = mPoseInput->sampleVrPose())
                        {
                            const auto sequence
                                = mPoseSequence ? mPoseSequence->next() : std::optional(PoseSampleSequence::initial());
                            if (!sequence
                                || mRuntime->queuePoseSample(ClientVrPoseSample(snapshot->header().targetSessionId(),
                                       snapshot->header().targetSessionGeneration(), self->entityId(),
                                       self->authorityEpoch(), *sequence, pose->head, pose->leftHand, pose->rightHand))
                                    != ClientRuntimeResult::Accepted)
                            {
                                closeTerminal(ConnectionStatus::TransportFailed);
                                return;
                            }
                            mPoseSequence = *sequence;
                        }
                        if (now.nanoseconds()
                            <= std::numeric_limits<std::uint64_t>::max() - PoseSampleIntervalNanoseconds)
                            mNextPoseSample
                                = MonotonicInstant::fromNanoseconds(now.nanoseconds() + PoseSampleIntervalNanoseconds);
                        else
                        {
                            closeTerminal(ConnectionStatus::TransportFailed);
                            return;
                        }
                    }
                }
                if (mReady && !mAwaitingResync && (!mNextDoorReport || now >= *mNextDoorReport))
                {
                    const auto& ground = mRuntime->session().stateMachine().confirmedGroundItemBaseline();
                    if (ground)
                    {
                        for (const auto& door : ground->doors)
                        {
                            if (!door.direction) continue;
                            if (auto blocked = mPresentation.nativeDoorObstruction(door))
                            {
                                if (mDoorReportSequence == std::numeric_limits<uint64_t>::max())
                                { closeTerminal(ConnectionStatus::TransportFailed); return; }
                                const ClientDoorObstruction report{ground->header.targetSessionId,
                                    ground->header.targetSessionGeneration, ground->header.serverTick,
                                    door.placement, door.motion, ++mDoorReportSequence, *blocked};
                                if (mRuntime->queue(MessageClass::ReliableOperation, MessageKind::ClientDoorObstruction,
                                        encodeClientDoorObstruction(report)) != ClientRuntimeResult::Accepted)
                                { closeTerminal(ConnectionStatus::TransportFailed); return; }
                            }
                        }
                    }
                    if (now.nanoseconds() <= std::numeric_limits<uint64_t>::max() - PoseSampleIntervalNanoseconds)
                        mNextDoorReport = MonotonicInstant::fromNanoseconds(now.nanoseconds() + PoseSampleIntervalNanoseconds);
                }
                if (mRuntime->flushOutbound() != ClientRuntimeResult::Accepted)
                    handleRuntimeFailure(ClientRuntimeResult::TransportFailed, ClientSessionAction::SessionClosed, now);
            }

            MultiplayerState multiplayerState() const noexcept override
            {
                if (mClosed)
                    return MultiplayerState::Failed;
                return mReady ? MultiplayerState::Ready : MultiplayerState::Connecting;
            }

            bool ownsPlayerLives() const noexcept override
            {
                return mReady && !mClosed && characterLifecycle() == CharacterLifecycle::EstablishedCharacter;
            }
            bool ownsPlayerMovement() const noexcept override
            {
                return mRuntime && !mClosed
                    && (!mReady || characterLifecycle() == CharacterLifecycle::EstablishedCharacter);
            }
            bool canRespawn() const noexcept override
            {
                if (!mRuntime || !mReady || mClosed || mResuming || !mGameRunning || mPendingRespawn) return false;
                const auto& combat = mRuntime->confirmedCombatSnapshot();
                return combat && combat->selfDead();
            }
            bool submitRespawn() noexcept override
            try
            {
                if (!canRespawn()) return false;
                const auto queued = mRuntime->queuePlayerRespawn();
                if (queued.result != ClientRuntimeResult::Accepted) return false;
                mPendingRespawn = queued.sequence;
                return true;
            }
            catch (...) { return false; }

            bool gameStartRequested() const noexcept override { return mReady && !mGameRunning; }

            CharacterLifecycle characterLifecycle() const noexcept override
            {
                if (mRuntime && mRuntime->characterLifecycle() == CharacterLifecycle::EstablishedCharacter
                    && mMinimumEstablishedSnapshotRevision && mStartedInCharacterCreation)
                    return CharacterLifecycle::CreatingCharacter;
                return mRuntime ? mRuntime->characterLifecycle() : CharacterLifecycle::NewCharacter;
            }

            CharacterProfileRevision characterProfileRevision() const noexcept override
            {
                return mRuntime ? mRuntime->characterProfileRevision() : CharacterProfileRevision::initial();
            }

            const ReliableCharacterProfile* confirmedCharacterProfile() const noexcept override
            {
                if (!mRuntime)
                    return nullptr;
                const auto& value = mRuntime->confirmedCharacterProfile();
                return value ? &*value : nullptr;
            }

            bool submitCharacterCreation(CharacterCreationChoice choice) noexcept override
            try
            {
                if (!mRuntime)
                    return false;
                const bool completesCharacter = std::holds_alternative<CompleteCharacterCreation>(choice);
                const auto& snapshot = mRuntime->session().stateMachine().confirmedSnapshot();
                const auto completionBaseRevision = completesCharacter && snapshot
                    ? std::optional<CanonicalRevision>(snapshot->header().canonicalRevision())
                    : std::nullopt;
                const auto queued
                    = mRuntime->queueCharacterCreation(std::move(choice), mRuntime->characterProfileRevision());
                if (queued.result != ClientRuntimeResult::Accepted)
                    return false;
                if (completionBaseRevision)
                    mPendingCharacterCompletionRevision = *completionBaseRevision;
                return true;
            }
            catch (...)
            {
                return false;
            }

            bool ownsPersonalDialogue() const noexcept override
            {
                return mRuntime && mRuntime->session().stateMachine().negotiatedHello().has_value()
                    && characterLifecycle() == CharacterLifecycle::EstablishedCharacter;
            }
            std::span<const ReliablePersonalDialogue> personalDialogue() const noexcept override
            {
                return mPersonalDialogue;
            }
            std::optional<std::pair<uint64_t, uint64_t>> dialogueSpeaker(
                const MWWorld::Ptr& actor) const noexcept override
            {
                return mInput.dialogueSpeaker(actor);
            }
            bool submitPersonalDialogue(uint64_t story, std::pair<uint64_t, uint64_t> speaker, std::string_view topic,
                int choice) noexcept override
            try
            {
                if (!mRuntime || !mReady || mResuming || mPendingPersonal || !ownsPersonalDialogue())
                    return false;
                const auto found = std::ranges::find(mPersonalDialogue, story, &ReliablePersonalDialogue::story);
                if (found == mPersonalDialogue.end()
                    || found->targetSessionGeneration != mRuntime->session().stateMachine().generation())
                    return false;
                DialogueIntent intent{ story, speaker.first, speaker.second, found->revision, std::string(topic),
                    choice };
                const auto queued = mRuntime->queueDialogueIntent(intent);
                if (queued.result != ClientRuntimeResult::Accepted || !queued.commandId || !queued.sequence)
                    return false;
                const auto& snapshot = mRuntime->session().stateMachine().confirmedSnapshot();
                const auto priorTick = snapshot && selfEntry(*snapshot)
                    && selfEntry(*snapshot)->serverTick() > found->serverTick
                    ? selfEntry(*snapshot)->serverTick() : found->serverTick;
                mPendingPersonal = PendingPersonal{ std::move(intent), priorTick, *queued.commandId, *queued.sequence };
                return true;
            }
            catch (...)
            {
                return false;
            }

            bool hasPendingPersonalDialogue() const noexcept override
            {
                return mPendingPersonal.has_value();
            }

            bool queuePersonalDialogueLifecycle(
                std::pair<uint64_t, uint64_t> speaker, std::string_view topic) noexcept
            try
            {
                if (!mRuntime || !mReady || mResuming || !ownsPersonalDialogue()
                    || !speaker.first || !speaker.second)
                    return false;
                uint64_t story = StockDialogueStory;
                if (std::ranges::none_of(mPersonalDialogue,
                        [](const auto& view) { return view.story == StockDialogueStory; }))
                {
                    if (mPersonalDialogue.empty())
                        return false;
                    story = mPersonalDialogue.front().story;
                }
                DialogueIntent intent{ story, speaker.first, speaker.second, 0, std::string(topic), -1 };
                const auto queued = mRuntime->queueDialogueIntent(std::move(intent));
                return queued.result == ClientRuntimeResult::Accepted;
            }
            catch (...)
            {
                return false;
            }

            bool openPersonalDialogue(std::pair<uint64_t, uint64_t> speaker) noexcept override
            {
                return queuePersonalDialogueLifecycle(speaker, StockDialogueOpen);
            }

            bool closePersonalDialogue(std::pair<uint64_t, uint64_t> speaker) noexcept override
            {
                mPersonalSpeakerDisposition.reset();
                return queuePersonalDialogueLifecycle(speaker, StockDialogueClose);
            }

            bool openPickpocket(std::pair<uint64_t, uint64_t> speaker) noexcept override
            {
                return queuePersonalDialogueLifecycle(speaker, StockDialoguePickpocketOpen);
            }

            bool closePickpocket(std::pair<uint64_t, uint64_t> speaker) noexcept override
            {
                return queuePersonalDialogueLifecycle(speaker, StockDialoguePickpocketClose);
            }

            bool isMovementLocked() const noexcept override
            {
                return mMovementLocked;
            }

            std::optional<std::int32_t> personalSpeakerDisposition() const noexcept override
            {
                return mPersonalSpeakerDisposition;
            }

            bool submitPartyCommand(const PartyIntent& intent) noexcept override
            try
            {
                if (!mRuntime || !mReady || mResuming || mPendingParty || !ownsPersonalDialogue()
                    || !validPartyIntent(intent))
                    return false;
                const auto found = std::ranges::find(mPersonalDialogue, intent.story, &ReliablePersonalDialogue::story);
                if (found == mPersonalDialogue.end()
                    || found->targetSessionGeneration != mRuntime->session().stateMachine().generation())
                    return false;
                const auto queued = mRuntime->queuePartyCommand(intent);
                if (queued.result != ClientRuntimeResult::Accepted || !queued.commandId || !queued.sequence)
                    return false;
                const auto& snapshot = mRuntime->session().stateMachine().confirmedSnapshot();
                const auto priorTick = snapshot && selfEntry(*snapshot)
                    && selfEntry(*snapshot)->serverTick() > found->serverTick
                    ? selfEntry(*snapshot)->serverTick() : found->serverTick;
                mPendingParty = PendingParty{ intent, found->encounter ? found->encounter->partyRevision : 0,
                    priorTick, *queued.commandId, *queued.sequence };
                return true;
            }
            catch (...)
            {
                return false;
            }

            bool submitWaitRest(std::uint8_t hours, WaitRestMode mode) noexcept override
            try
            {
                if (!mRuntime || !mReady || mResuming || !mGameRunning)
                    return false;
                return mRuntime->queueWaitRest(hours, mode).result == ClientRuntimeResult::Accepted;
            }
            catch (...)
            {
                return false;
            }

            void setGameRunning(bool value) noexcept override
            {
                if (value && !mGameRunning)
                    mPresentationBootstrapPending = true;
                mGameRunning = value;
            }

            void confirmGameStart(bool running) noexcept override
            {
                if (running && !mGameRunning)
                    mPresentationBootstrapPending = true;
                mGameRunning = running;
                if (!running)
                    closeTerminal(ConnectionStatus::PresentationFailed);
            }

        private:
            bool beginResync(ResyncReason reason) noexcept
            {
                if (!mRuntime || mRuntime->requestResync(reason) != ClientRuntimeResult::Accepted)
                    return false;
                const auto& state = mRuntime->session().stateMachine();
                mAwaitingResync = true;
                mResyncPlayerBaseline = false;
                mResyncInventory = false;
                mResyncCombat = false;
                mResyncWeather = false;
                mResyncWorldTime = false;
                mResyncRequiresInventory = mHasInventoryLane || state.inventoryReplicationComplete()
                    || state.confirmedPlayerInventoryBaseline().has_value();
                mResyncRequiresCombat = mHasCombatLane || mRuntime->confirmedCombatSnapshot().has_value();
                mResyncRequiresWeather = mHasWeatherLane || state.weatherBaselineComplete();
                mResyncRequiresWorldTime = mHasWorldTimeLane || state.worldTimeBaselineComplete();
                return true;
            }

            void handleRuntimeFailure(ClientRuntimeResult result, ClientSessionAction action, MonotonicInstant now)
            {
                std::fprintf(stderr, "TES3MP runtime failure: result=%u action=%u\n",
                    static_cast<unsigned>(result), static_cast<unsigned>(action));
                if (mResuming)
                {
                    if (mResumeToken && mContinuity && mAttemptGeneration)
                    {
                        beginResume(now);
                        return;
                    }
                    auto reusable = mRuntime->takeUnsubmittedResumeToken();
                    mRuntime->close();
                    mRuntime.reset();
                    if (reusable && mResumeDeadline && now < *mResumeDeadline)
                    {
                        mResumeToken = std::move(reusable);
                        if (now.nanoseconds() <= std::numeric_limits<std::uint64_t>::max() - RetryIntervalNanoseconds)
                            mNextAttempt
                                = MonotonicInstant::fromNanoseconds(now.nanoseconds() + RetryIntervalNanoseconds);
                        else
                            closeTerminal(ConnectionStatus::ResumeFailed);
                        return;
                    }
                    closeTerminal(ConnectionStatus::ResumeFailed);
                    return;
                }
                if (mReady && mResumeToken && mContinuity && mAttemptGeneration)
                {
                    beginResume(now);
                    return;
                }
                reportFailure(result, action);
                mClosed = true;
            }

            void beginResume(MonotonicInstant now)
            {
                const auto nextGeneration = mAttemptGeneration ? mAttemptGeneration->next() : std::nullopt;
                if (!mResumeToken || !mContinuity || !nextGeneration || !mTokenDeadline || now >= *mTokenDeadline)
                {
                    closeTerminal(ConnectionStatus::ResumeFailed);
                    return;
                }
                mInput.clearSessionState();
                mPresentation.clear();
                mPersonalDialogue.clear();
                mPersonalDialogueDirty.clear();
                mMovementLocked = false;
                mPersonalSpeakerDisposition.reset();
                mPendingParty.reset();
                mMotion = MotionIntentTracker(mMovementMetrics);
                mPoseEvidence.clear();
                mPoseSequence.reset();
                mDoorReportSequence = 0;
                mNextDoorReport.reset();
                mNextPoseSample.reset();
                mPendingRespawn.reset();
                mAwaitingResync = false;
                mResyncPlayerBaseline = false;
                mResyncInventory = false;
                mResyncCombat = false;
                mResyncWeather = false;
                mResyncWorldTime = false;
                mResyncRequiresInventory = false;
                mResyncRequiresCombat = false;
                mResyncRequiresWeather = false;
                mResyncRequiresWorldTime = false;
                mMinimumInventoryRevision.reset();
                mPendingDiscontinuityResyncAt.reset();
                mAppliedInventoryRevision.reset();
                mAppliedInventoryCell.reset();
                mMinimumEstablishedSnapshotRevision.reset();
                mCharacterInstallationDeadline.reset();
                mInstalledCharacterProfileRevision.reset();
                mPendingCharacterCompletionRevision.reset();
                mStartedInCharacterCreation = false;
                mReady = false;
                mResuming = true;
                mAttemptGeneration = *nextGeneration;
                mResumeDeadline = *mTokenDeadline;
                mNextAttempt = now;
                mRuntime->close(TransportCloseMode::Abort);
                mRuntime.reset();
                mStatus.report(ConnectionStatus::Reconnecting);
                const auto delay = mControl ? mControl->reconnectDelayNanoseconds() : 0;
                if (delay == 0)
                    startResumeAttempt(now);
                else if (delay <= std::numeric_limits<std::uint64_t>::max() - now.nanoseconds())
                    mNextAttempt = MonotonicInstant::fromNanoseconds(now.nanoseconds() + delay);
                else
                    closeTerminal(ConnectionStatus::ResumeFailed);
            }

            void startResumeAttempt(MonotonicInstant now)
            {
                if (!mResuming || !mResumeToken || !mAttemptGeneration || !mResumeDeadline || now >= *mResumeDeadline)
                {
                    closeTerminal(ConnectionStatus::ResumeFailed);
                    return;
                }
                auto created = ClientSessionRuntime::create(
                    *mTransport, *mClock, mReconnect.timeouts, *mAttemptGeneration, mReconnect.outbound);
                auto* runtime = std::get_if<std::unique_ptr<ClientSessionRuntime>>(&created);
                if (!runtime || !*runtime)
                {
                    closeTerminal(ConnectionStatus::ResumeFailed);
                    return;
                }
                auto attempt = std::move(*runtime);
                auto token = std::move(*mResumeToken);
                mResumeToken.reset();
                if (attempt->start(mReconnect.endpoint, makeClientHello(mReconnect.contentManifest),
                        AuthenticationRequest::resume(std::move(token)))
                    != HeadlessClientResult::Accepted)
                {
                    mRuntime = std::move(attempt);
                    handleRuntimeFailure(ClientRuntimeResult::TransportFailed, ClientSessionAction::SessionClosed, now);
                    return;
                }
                mRuntime = std::move(attempt);
                mNextAttempt.reset();
            }

            void reportFailure(ClientRuntimeResult result, ClientSessionAction action) noexcept
            {
                const auto authentication = mRuntime ? mRuntime->authenticationRejection() : std::nullopt;
                const auto& protocol = mRuntime ? mRuntime->protocolRejection() : std::nullopt;

                mInput.clearSessionState();
                mPresentation.clear();
                mPersonalDialogue.clear();
                mPersonalDialogueDirty.clear();
                mMovementLocked = false;
                mPersonalSpeakerDisposition.reset();
                mPendingPersonal.reset();
                mPendingParty.reset();
                mPendingDiscontinuityResyncAt.reset();
                mAppliedInventoryRevision.reset();
                mAppliedInventoryCell.reset();
                if (mRuntime)
                    mRuntime->close();
                if (action == ClientSessionAction::SessionRejected || authentication || protocol)
                {
                    if (authentication)
                        mStatus.report(*authentication == AuthenticationRejectionReason::Denied
                                ? ConnectionStatus::AuthenticationRejected
                                : ConnectionStatus::AuthenticationUnavailable);
                    else if (protocol)
                    {
                        switch (protocol->reason())
                        {
                            case SessionRejectionReason::ProtocolMajorMismatch:
                            case SessionRejectionReason::NoCompatibleMinor:
                                mStatus.report(ConnectionStatus::ProtocolVersionMismatch);
                                break;
                            case SessionRejectionReason::UnsupportedRequiredCapability:
                                mStatus.report(ConnectionStatus::RequiredCapabilityMissing);
                                break;
                            case SessionRejectionReason::ContentManifestMismatch:
                                mStatus.report(ConnectionStatus::ContentManifestMismatch);
                                break;
                        }
                    }
                    else
                        mStatus.report(ConnectionStatus::ProtocolRejected);
                }
                else if (action == ClientSessionAction::SessionTimedOut)
                    mStatus.report(ConnectionStatus::TimedOut);
                else if (result == ClientRuntimeResult::ProtocolRejected)
                    mStatus.report(ConnectionStatus::ProtocolRejected);
                else if (action == ClientSessionAction::SessionClosed)
                    mStatus.report(ConnectionStatus::Disconnected);
                else
                    mStatus.report(ConnectionStatus::TransportFailed);
            }

            void closeForProviderFailure(ProviderResult result,
                std::source_location location = std::source_location::current()) noexcept
            {
                std::fprintf(stderr, "TES3MP provider failure: result=%u adapter_line=%u\n",
                    unsigned(result), location.line());
                closeTerminal(result == ProviderResult::ContentMappingFailed ? ConnectionStatus::ContentMappingFailed
                                                                             : ConnectionStatus::PresentationFailed);
            }

            void closeTerminal(ConnectionStatus status,
                std::source_location location = std::source_location::current()) noexcept
            {
                std::fprintf(stderr, "TES3MP terminal connection: status=%u adapter_line=%u\n",
                    unsigned(status), location.line());
                mInput.clearSessionState();
                mPresentation.clear();
                mPersonalDialogue.clear();
                mPersonalDialogueDirty.clear();
                mMovementLocked = false;
                mPersonalSpeakerDisposition.reset();
                mPendingPersonal.reset();
                mPendingParty.reset();
                mPendingDiscontinuityResyncAt.reset();
                mAppliedInventoryRevision.reset();
                mAppliedInventoryCell.reset();
                if (mRuntime)
                    mRuntime->close();
                mRuntime.reset();
                mResumeToken.reset();
                mTokenDeadline.reset();
                mStatus.report(status);
                mClosed = true;
            }

            std::unique_ptr<TransportRuntime> mTransport;
            std::unique_ptr<MonotonicClock> mClock;
            std::unique_ptr<ClientSessionRuntime> mRuntime;
            ReconnectConfiguration mReconnect;
            SemanticInputProvider& mInput;
            PresentationProvider& mPresentation;
            ConnectionStatusProvider& mStatus;
            ConnectionControlProvider* mControl = nullptr;
            VrPoseInputProvider* mPoseInput = nullptr;
            std::unique_ptr<PlayerCredentialPersistence> mPlayerCredentials;
            MovementMetricSink* mMovementMetrics = nullptr;
            MotionIntentTracker mMotion;
            PoseEvidenceTracker mPoseEvidence;
            bool mClosed = false;
            bool mHasInventoryLane = false;
            bool mHasCombatLane = false;
            bool mHasWeatherLane = false;
            bool mHasWorldTimeLane = false;
            bool mAwaitingResync = false;
            bool mResyncPlayerBaseline = false;
            bool mResyncInventory = false;
            bool mResyncCombat = false;
            bool mResyncWeather = false;
            bool mResyncWorldTime = false;
            bool mResyncRequiresInventory = false;
            bool mResyncRequiresCombat = false;
            bool mResyncRequiresWeather = false;
            bool mResyncRequiresWorldTime = false;
            std::optional<CanonicalRevision> mMinimumInventoryRevision;
            std::optional<MonotonicInstant> mPendingDiscontinuityResyncAt;
            std::optional<CanonicalRevision> mAppliedInventoryRevision;
            std::optional<CellId> mAppliedInventoryCell;
            std::optional<CanonicalRevision> mMinimumEstablishedSnapshotRevision;
            std::optional<MonotonicInstant> mCharacterInstallationDeadline;
            std::optional<CharacterProfileRevision> mInstalledCharacterProfileRevision;
            std::optional<CanonicalRevision> mPendingCharacterCompletionRevision;
            bool mStartedInCharacterCreation = false;
            struct PendingPersonal
            {
                DialogueIntent intent;
                ServerTick priorServerTick;
                CommandId commandId;
                CommandSequence sequence;
            };
            std::optional<PendingPersonal> mPendingPersonal;
            struct PendingParty
            {
                PartyIntent intent;
                uint64_t priorPartyRevision = 0;
                ServerTick priorServerTick;
                CommandId commandId;
                CommandSequence sequence;
            };
            std::optional<PendingParty> mPendingParty;
            std::vector<ReliablePersonalDialogue> mPersonalDialogue;
            std::vector<uint64_t> mPersonalDialogueDirty;
            bool mMovementLocked = false;
            std::optional<std::int32_t> mPersonalSpeakerDisposition;
            bool mReady = false;
            bool mGameRunning = true;
            bool mPresentationBootstrapPending = false;
            bool mResuming = false;
            std::optional<PoseSampleSequence> mPoseSequence;
            uint64_t mDoorReportSequence = 0;
            std::optional<MonotonicInstant> mNextDoorReport;
            std::optional<MonotonicInstant> mNextPoseSample;
            std::optional<CommandSequence> mPendingRespawn;
            std::optional<ResumeToken> mResumeToken;
            std::optional<MonotonicInstant> mTokenDeadline;
            std::optional<SessionGeneration> mAttemptGeneration;
            std::optional<ResumeContinuity> mContinuity;
            std::optional<MonotonicInstant> mResumeDeadline;
            std::optional<MonotonicInstant> mNextAttempt;
        };
    }

    std::unique_ptr<EngineCoordinator> makeCoordinator(std::unique_ptr<TransportRuntime> transport,
        std::unique_ptr<MonotonicClock> clock, std::unique_ptr<ClientSessionRuntime> runtime,
        ReconnectConfiguration reconnect, SemanticInputProvider& input, PresentationProvider& presentation,
        ConnectionStatusProvider& status, ConnectionControlProvider* control, VrPoseInputProvider* poseInput,
        std::unique_ptr<PlayerCredentialPersistence> playerCredentials, MovementMetricSink* movementMetrics) noexcept
    {
        if (!transport || !clock || !runtime)
            return {};
        return std::make_unique<Coordinator>(std::move(transport), std::move(clock), std::move(runtime),
            std::move(reconnect), input, presentation, status, control, poseInput, std::move(playerCredentials),
            movementMetrics);
    }
}
