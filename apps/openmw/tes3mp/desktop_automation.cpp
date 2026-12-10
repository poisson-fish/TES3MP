#include "desktop_automation.hpp"

#include "engine_coordinator.hpp"

#include "../mwbase/environment.hpp"
#include "../mwbase/statemanager.hpp"
#include "../mwbase/world.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/mechanicsmanager.hpp"
#include "../mwmechanics/spellcasting.hpp"
#include "../mwworld/esmstore.hpp"
#include <components/esm3/loadspel.hpp>
#include <cstdlib>
#include <cstring>

#include <components/debug/debuglog.hpp>

#include <limits>
#include <iomanip>
#include <ranges>
#include <thread>
#include <osgDB/WriteFile>

namespace TES3MP::OpenMWAdapter
{
    void requestStockSpellPresentationCast(float frameTime)
    {
        // In-scene stock resolver reference with an explicit target. Normal
        // protection semantics apply; the script Cast opcode bypasses reflection.
        static bool submitted = false;
        static float elapsed = 0.f;
        const char* source = std::getenv("TES3MP_STOCK_SPELL_PRESENTATION_CAST");
        if (submitted || !source || !*source || std::strlen(source) > 64) return;
        elapsed += frameTime;
        if (elapsed < 1.f) return; // Let stock scene/controller initialization settle.
        auto world = MWBase::Environment::get().getWorld();
        auto caster = world->searchPtr(ESM::RefId::stringRefId("npc_witness_alarm"), true, false);
        auto target = world->searchPtr(ESM::RefId::stringRefId("npc_door_actor"), true, false);
        if (caster.isEmpty() || target.isEmpty()) return;
        const auto* spell = world->getStore().get<ESM::Spell>().search(ESM::RefId::stringRefId(source));
        if (!spell) { submitted = true; return; }
        auto mechanics = MWBase::Environment::get().getMechanicsManager();
        if (mechanics->isAIActive()) mechanics->toggleAI();
        MWMechanics::CastSpell cast(caster, target);
        cast.mHitPosition = target.getRefData().getPosition().asVec3();
        cast.playSpellCastingEffects(spell);
        cast.playSpellCastingHands(spell->mEffects.mList);
        cast.cast(spell);
        Log(Debug::Info) << "Stock spell comparison requested: " << source;
        submitted = true;
    }
    namespace
    {
        CellId firstCell(const ContentManifest& manifest, CellId::Kind kind)
        {
            if (manifest.cells().empty()) return CellId::exterior(manifest.cellSpaces().front().id, 0, 0);
            const auto found = std::ranges::find_if(manifest.cells(), [&](const CellId& cell) { return cell.kind() == kind; });
            // Native traversal can bind only interiors or only exteriors.
            return found == manifest.cells().end() ? manifest.cells().front() : *found;
        }
    }
    namespace
    {
        constexpr std::uint64_t Second = 1'000'000'000;
        constexpr std::uint64_t ReconnectCadence = 1'050'000'000;
        constexpr std::uint64_t FlowDuration = 8 * Second;
        constexpr std::uint64_t SoakDuration = 60 * Second;
        constexpr std::uint64_t CaptureStopAt = 4 * Second;
        constexpr std::uint64_t CaptureDuration = 5 * Second;
        constexpr std::uint64_t ActorAuthDuration = 8 * Second;
        constexpr std::uint64_t SecurityDuration = 12 * Second;
        constexpr std::uint64_t MagicSpellDuration = 20 * Second;
        constexpr std::uint64_t SlowPeerEvidenceDuration = 20 * Second;
        constexpr std::int64_t AutomationSpeed = 4096;
        std::optional<MonotonicInstant> add(MonotonicInstant value, std::uint64_t duration) noexcept
        {
            if (duration > std::numeric_limits<std::uint64_t>::max() - value.nanoseconds())
                return std::nullopt;
            return MonotonicInstant::fromNanoseconds(value.nanoseconds() + duration);
        }

        const char* statusName(ConnectionStatus status) noexcept
        {
            switch (status)
            {
                case ConnectionStatus::ProtocolRejected:
                    return "protocol_rejected";
                case ConnectionStatus::ProtocolVersionMismatch:
                    return "protocol_version_mismatch";
                case ConnectionStatus::RequiredCapabilityMissing:
                    return "required_capability_missing";
                case ConnectionStatus::ContentManifestMismatch:
                    return "content_manifest_mismatch";
                case ConnectionStatus::AuthenticationRejected:
                    return "authentication_rejected";
                case ConnectionStatus::AuthenticationUnavailable:
                    return "authentication_unavailable";
                case ConnectionStatus::TimedOut:
                    return "timed_out";
                case ConnectionStatus::TransportFailed:
                    return "transport_failed";
                case ConnectionStatus::Disconnected:
                    return "disconnected";
                case ConnectionStatus::Reconnecting:
                    return "reconnecting";
                case ConnectionStatus::Resumed:
                    return "resumed";
                case ConnectionStatus::ResumeFailed:
                    return "resume_failed";
                case ConnectionStatus::ContentMappingFailed:
                    return "content_mapping_failed";
                case ConnectionStatus::PresentationFailed:
                    return "presentation_failed";
            }
            return "unknown";
        }
    }

    std::optional<DesktopAutomationRole> parseDesktopAutomationRole(std::string_view value) noexcept
    {
        if (value == "native-traversal")
            return DesktopAutomationRole::NativeTraversal;
        if (value == "flow-one")
            return DesktopAutomationRole::FlowOne;
        if (value == "flow-two")
            return DesktopAutomationRole::FlowTwo;
        if (value == "reconnect")
            return DesktopAutomationRole::Reconnect;
        if (value == "soak-one")
            return DesktopAutomationRole::SoakOne;
        if (value == "soak-two")
            return DesktopAutomationRole::SoakTwo;
        if (value == "capture-one")
            return DesktopAutomationRole::CaptureOne;
        if (value == "capture-two")
            return DesktopAutomationRole::CaptureTwo;
        if (value == "actor-reconnect")
            return DesktopAutomationRole::ActorReconnect;
        if (value == "actor-auth")
            return DesktopAutomationRole::ActorAuth;
        if (value == "weather-one")
            return DesktopAutomationRole::WeatherOne;
        if (value == "weather-two")
            return DesktopAutomationRole::WeatherTwo;
        if (value == "weather-reconnect")
            return DesktopAutomationRole::WeatherReconnect;
        if (value == "weather-slow")
            return DesktopAutomationRole::WeatherSlow;
        if (value == "wait-one")
            return DesktopAutomationRole::WaitOne;
        if (value == "wait-two")
            return DesktopAutomationRole::WaitTwo;
        if (value == "wait-anchor")
            return DesktopAutomationRole::WaitAnchor;
        if (value == "wait-reconnect")
            return DesktopAutomationRole::WaitReconnect;
        if (value == "wait-slow-anchor")
            return DesktopAutomationRole::WaitSlowAnchor;
        if (value == "wait-slow")
            return DesktopAutomationRole::WaitSlow;
        if (value == "security-pick")
            return DesktopAutomationRole::SecurityPick;
        if (value == "security-probe")
            return DesktopAutomationRole::SecurityProbe;
        if (value == "magic-item")
            return DesktopAutomationRole::MagicItem;
        if (value == "magic-spell-caster")
            return DesktopAutomationRole::MagicSpellCaster;
        if (value == "magic-spell-target")
            return DesktopAutomationRole::MagicSpellTarget;
        if (value == "native-put")
            return DesktopAutomationRole::NativePut;
        if (value == "native-take")
            return DesktopAutomationRole::NativeTake;
        if (value == "native-recover-one")
            return DesktopAutomationRole::NativeRecoverOne;
        if (value == "native-recover-two")
            return DesktopAutomationRole::NativeRecoverTwo;
        return std::nullopt;
    }

    DesktopAutomation::DesktopAutomation(DesktopAutomationRole role, const std::filesystem::path& output,
        ContentManifest contentManifest, DesktopPresentation& presentation, ConnectionStatusProvider& status)
        : mRole(role)
        , mInterior(firstCell(contentManifest, CellId::Kind::Interior))
        , mExterior(role == DesktopAutomationRole::NativeTraversal ? mInterior
                                                                 : firstCell(contentManifest, CellId::Kind::Exterior))
        , mOutput(output, std::ios::out | std::ios::trunc)
        , mPresentation(presentation)
        , mStatus(status)
    {
        if (mRole == DesktopAutomationRole::NativeTraversal)
            mTraversalControl = output.string() + ".control";
        if (mOutput)
        {
            mOutput << "{\"event\":\"phase8_desktop_started\",\"role\":\"" << roleName() << "\"}\n";
            mOutput.flush();
            ++mEvidenceEvents;
        }
    }

    CellTransitionCapture DesktopAutomation::captureCellTransition() noexcept
    {
        if (mRole == DesktopAutomationRole::NativeTraversal && mDesktopInput)
            return mDesktopInput->captureCellTransition();
        if (mRole != DesktopAutomationRole::FlowOne || !mNow || !mStartedAt || !mSelfCell)
            return {};
        const auto elapsed = mNow->nanoseconds() - mStartedAt->nanoseconds();
        if (!mSentExterior && mSawPeer && elapsed >= Second)
        {
            mSentExterior = true;
            return { ProviderResult::Accepted, CellTransition(mExterior) };
        }
        if (mSentExterior && !mSentInterior && *mSelfCell == mExterior && mExteriorAt
            && mNow->nanoseconds() - mExteriorAt->nanoseconds() >= Second)
        {
            mSentInterior = true;
            return { ProviderResult::Accepted, CellTransition(mInterior) };
        }
        return {};
    }

    std::optional<LocomotionIntent> DesktopAutomation::samplePlayerControls() noexcept
    { return mDesktopInput ? mDesktopInput->samplePlayerControls() : std::nullopt; }

    std::optional<LocomotionIntent> DesktopAutomation::sampleCurrentIntent() noexcept
    {
        if (mRole == DesktopAutomationRole::NativeTraversal && mDesktopInput)
            return mDesktopInput->sampleCurrentIntent();
        if (!mStartedAt || !mNow || mRole == DesktopAutomationRole::Reconnect
            || mRole == DesktopAutomationRole::ActorReconnect || mRole == DesktopAutomationRole::ActorAuth)
            return LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(0), LinearVelocity3(0, 0, 0));
        const auto elapsed = mNow->nanoseconds() - mStartedAt->nanoseconds();
        if ((mRole == DesktopAutomationRole::CaptureOne || mRole == DesktopAutomationRole::CaptureTwo)
            && elapsed < CaptureStopAt)
        {
            const bool turned = elapsed >= 2 * Second;
            if (mRole == DesktopAutomationRole::CaptureOne)
                return LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(turned ? 0x40000000u : 0),
                    LinearVelocity3(turned ? 0 : AutomationSpeed, turned ? AutomationSpeed : 0, 0));
            return LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(turned ? 0xc0000000u : 0),
                LinearVelocity3(turned ? -AutomationSpeed : 0, turned ? 0 : AutomationSpeed, 0));
        }
        const auto moving = elapsed < 2 * Second;
        const auto x = (mRole == DesktopAutomationRole::FlowOne || mRole == DesktopAutomationRole::SoakOne) && moving
            ? AutomationSpeed
            : 0;
        const auto y = (mRole == DesktopAutomationRole::FlowTwo || mRole == DesktopAutomationRole::SoakTwo) && moving
            ? AutomationSpeed
            : 0;
        return LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(0), LinearVelocity3(x, y, 0));
    }

    std::optional<ObjectInteractionCapture> DesktopAutomation::captureObjectInteraction() noexcept
    {
        if (mRole == DesktopAutomationRole::NativeTraversal && mDesktopInput)
            return mDesktopInput->captureObjectInteraction();
        if ((mRole != DesktopAutomationRole::SecurityPick && mRole != DesktopAutomationRole::SecurityProbe)
            || mSecuritySubmitted || !mSecurityObject || !mSecurityObjectRevision || !mSecurityTool
            || !mSecurityInventoryRevision || !mSecurityCombatRevision || !mSelfCell || !mInitialPosition)
            return std::nullopt;
        mSecuritySubmitted = true;
        if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
        {
            mOutput << "{\"event\":\"security_" << (mRole == DesktopAutomationRole::SecurityPick ? "pick" : "probe")
                    << "_submitted\",\"role\":\"" << roleName() << "\",\"object_id\":" << mSecurityObject->value()
                    << ",\"tool_stack_id\":" << mSecurityTool->value() << "}\n";
            mOutput.flush();
            ++mEvidenceEvents;
        }
        return ObjectInteractionCapture{ .objectId = *mSecurityObject,
            .targetCell = *mSelfCell,
            .interactionOrigin = *mInitialPosition,
            .expectedRevision = *mSecurityObjectRevision,
            .kind = mRole == DesktopAutomationRole::SecurityPick ? ObjectInteractionKind::PickLock
                                                                 : ObjectInteractionKind::DisarmTrap,
            .requestedTool = *mSecurityTool,
            .expectedInventoryRevision = *mSecurityInventoryRevision,
            .expectedCombatRevision = *mSecurityCombatRevision };
    }

    std::optional<MeleeAttackCapture> DesktopAutomation::captureMeleeAttack() noexcept
    {
        return mRole == DesktopAutomationRole::NativeTraversal && mDesktopInput
            ? mDesktopInput->captureMeleeAttack() : std::nullopt;
    }

    std::optional<MagicUseCapture> DesktopAutomation::captureMagicUse() noexcept
    {
        if (mRole == DesktopAutomationRole::NativeTraversal && mDesktopInput)
            return mDesktopInput->captureMagicUse();
        if (mRole == DesktopAutomationRole::MagicSpellCaster && !mMagicSubmitted && mMagicPlayer
            && mMagicInventoryRevision && mMagicCasterRevision && mMagicTargetRevision && mMagicSourceTick
            && mStartedAt && mNow && mNow->nanoseconds() - mStartedAt->nanoseconds() >= 3 * Second)
        {
            constexpr std::uint64_t CurseFatigueSpell = 13128897029866312148ull;
            mMagicSubmitted = true;
            if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
            {
                mOutput << "{\"event\":\"magic_spell_submitted\",\"role\":\"" << roleName()
                        << "\",\"target_player_id\":" << mMagicPlayer->value() << ",\"spell_id\":"
                        << CurseFatigueSpell << "}\n";
                mOutput.flush();
                ++mEvidenceEvents;
            }
            return MagicUseCapture{ MagicUseSourceKind::Spell, CurseFatigueSpell, MagicUseTargetKind::Player,
                mMagicPlayer->value(), *mMagicSourceTick, *mMagicCasterRevision, *mMagicTargetRevision,
                *mMagicInventoryRevision };
        }
        if (mRole != DesktopAutomationRole::MagicItem || mMagicSubmitted || !mMagicActor || !mMagicItem
            || !mMagicInventoryRevision || !mMagicCasterRevision || !mMagicTargetRevision || !mMagicSourceTick)
            return std::nullopt;
        mMagicSubmitted = true;
        if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
        {
            mOutput << "{\"event\":\"magic_item_submitted\",\"role\":\"" << roleName()
                    << "\",\"actor_id\":" << mMagicActor->value() << ",\"item_stack_id\":" << mMagicItem->value()
                    << "}\n";
            mOutput.flush();
            ++mEvidenceEvents;
        }
        return MagicUseCapture{ MagicUseSourceKind::EnchantedItem, mMagicItem->value(), MagicUseTargetKind::Actor,
            mMagicActor->value(), *mMagicSourceTick, *mMagicCasterRevision, *mMagicTargetRevision,
            *mMagicInventoryRevision };
    }

    ProviderResult DesktopAutomation::setPlayerAppearances(bool characterBodies,
        std::span<const PublicPlayerAppearance> appearances) noexcept
    {
        return mPresentation.setPlayerAppearances(characterBodies, appearances);
    }

    ProviderResult DesktopAutomation::applyAuthoritative(const LatestWinsSnapshot& snapshot,
        std::span<const ObservedPlayer> observedPlayers, bool allowLocalCellCorrection, MonotonicInstant receivedAt,
        const std::optional<LocalLocomotionReconciliation>& localReconciliation) noexcept
    {
        const auto applied = mPresentation.applyAuthoritative(
            snapshot, observedPlayers, allowLocalCellCorrection, receivedAt, localReconciliation);
        if (applied != ProviderResult::Accepted)
            return applied;
        ++mSnapshots;
        const auto self = std::ranges::find_if(snapshot.view().entries(), [&](const auto& entry) {
            return entry.playerId() == snapshot.header().targetPlayerId()
                && entry.entityId() == snapshot.header().targetEntityId();
        });
        if (self == snapshot.view().entries().end())
            return ProviderResult::PresentationFailed;
        if (!mPlayerId)
        {
            mPlayerId = snapshot.header().targetPlayerId();
            mPlayerEntityId = snapshot.header().targetEntityId();
        }
        else if (*mPlayerId != snapshot.header().targetPlayerId()
            || *mPlayerEntityId != snapshot.header().targetEntityId())
            mPlayerIdentityStable = false;
        if (!mInitialPosition)
            mInitialPosition = self->transform().position();
        else if (self->transform().position() != *mInitialPosition)
            mMoved = true;
        mSelfCell = self->transform().cell();
        if (mRole == DesktopAutomationRole::NativeTraversal)
        {
            mTraversalPeer.reset();
            if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
            {
                const auto& position = self->transform().position();
                const auto* desktop = dynamic_cast<const DesktopPresentation*>(&mPresentation);
                const auto correction = desktop ? desktop->playerPhysicsCorrection() : std::nullopt;
                mOutput << "{\"event\":\"native_player_sample\",\"self\":" << self->playerId().value()
                    << ",\"received_ns\":" << receivedAt.nanoseconds()
                    << ",\"tick\":" << self->serverTick().value()
                    << ",\"revision\":" << snapshot.header().canonicalRevision().value()
                    << ",\"cell\":" << (self->transform().cell().asInterior()
                        ? self->transform().cell().asInterior()->cellSpace().value() : 0)
                    << ",\"epoch\":" << self->authorityEpoch().value()
                    << ",\"physics\":" << (snapshot.playerPhysics() ? "true" : "false")
                    << ",\"physics_consumed\":" << (snapshot.playerPhysics() ? snapshot.playerPhysics()->consumedCommand : 0)
                    << ",\"physics_replayed\":" << (localReconciliation ? localReconciliation->physicsReplay.size() : 0)
                    << ",\"physics_correction_quanta\":" << (correction ? std::to_string(*correction) : "null")
                    << ",\"position\":[" << position.x() << ',' << position.y() << ',' << position.z() << "]"
                    << ",\"players\":[";
                bool comma = false;
                for (const auto& entry : snapshot.view().entries())
                {
                    if (comma) mOutput << ',';
                    comma = true;
                    const auto& p = entry.transform().position();
                    mOutput << "{\"id\":" << entry.playerId().value()
                        << ",\"cell\":" << (entry.transform().cell().asInterior()
                            ? entry.transform().cell().asInterior()->cellSpace().value() : 0)
                        << ",\"epoch\":" << entry.authorityEpoch().value()
                        << ",\"position\":[" << p.x() << ',' << p.y() << ',' << p.z() << "]}";
                }
                mOutput << "]}\n";
                mOutput.flush();
                ++mEvidenceEvents;
            }
            for (const auto& entry : snapshot.view().entries())
                if (entry.playerId() != snapshot.header().targetPlayerId())
                {
                    mTraversalPeer = entry.playerId();
                    break;
                }
        }
        if (*mSelfCell == mExterior && !mExteriorAt)
            mExteriorAt = receivedAt;
        const bool hasPeer = std::ranges::any_of(observedPlayers, [&](const ObservedPlayer& observed) {
            return observed.playerId != snapshot.header().targetPlayerId()
                || observed.entityId != snapshot.header().targetEntityId();
        });
        if (hasPeer)
        {
            if (mSawLeave)
                mSawReturn = true;
            mSawPeer = true;
        }
        else if (mSawPeer)
            mSawLeave = true;
        if (mRole == DesktopAutomationRole::MagicSpellCaster && !mMagicPlayer)
        {
            const auto peer = std::ranges::find_if(observedPlayers, [&](const ObservedPlayer& observed) {
                return observed.playerId != snapshot.header().targetPlayerId();
            });
            if (peer != observedPlayers.end())
                mMagicPlayer = peer->playerId;
        }
        if (mRole == DesktopAutomationRole::WaitReconnect && mWorldTimeRevisionBeforeDisconnect && mSawPeer
            && mResumes == 0 && !mNextDisconnect)
        {
            mReadyToDisconnect = true;
            mNextDisconnect = receivedAt;
        }
        if (mAwaitingResumeSnapshot)
        {
            mAwaitingResumeSnapshot = false;
            mResumeSnapshot = true;
            mReadyToDisconnect = true;
        }
        else if ((mRole == DesktopAutomationRole::Reconnect || mRole == DesktopAutomationRole::ActorReconnect)
            && mSnapshots == 1)
            mReadyToDisconnect = true;
        return ProviderResult::Accepted;
    }

    ProviderResult DesktopAutomation::applyActors(const LatestWinsActorSnapshot& snapshot,
        std::span<const ActorInterestMember> observedActors, MonotonicInstant receivedAt) noexcept
    {
        const auto applied = mPresentation.applyActors(snapshot, observedActors, receivedAt);
        if (applied != ProviderResult::Accepted)
            return applied;
        ++mActorSnapshots;
        if (observedActors.empty())
        {
            if (mLastActor)
                mActorSawLeave = true;
            return ProviderResult::Accepted;
        }
        if (observedActors.size() != 1 || snapshot.view().entries().size() != 1)
            return ProviderResult::PresentationFailed;
        const auto& actor = snapshot.view().entries().front();
        const auto& observed = observedActors.front();
        if (actor.actorId() != observed.actorId || actor.entityId() != observed.entityId
            || actor.prototypeId() != observed.prototypeId)
            return ProviderResult::PresentationFailed;
        if (mRole == DesktopAutomationRole::MagicItem)
            mMagicActor = actor.actorId();
        if (!mFirstActor)
            mFirstActor = actor;
        else if (actor.actorId() != mFirstActor->actorId() || actor.entityId() != mFirstActor->entityId()
            || actor.prototypeId() != mFirstActor->prototypeId()
            || actor.authorityEpoch() != mFirstActor->authorityEpoch())
            mActorStable = false;
        if (mLastActor)
        {
            if (actor.entityRevision() < mLastActor->entityRevision()
                || (actor.entityRevision() == mLastActor->entityRevision() && actor != *mLastActor))
                mActorStable = false;
            if (actor.transform().position() != mLastActor->transform().position())
                mActorMoved = true;
            if (mActorSawLeave)
                mActorSawReturn = true;
        }
        if (!mLastActor || actor.entityRevision() != mLastActor->entityRevision())
            writeActorSample(actor);
        mLastActor = actor;
        if (mAwaitingActorResumeSnapshot)
        {
            mAwaitingActorResumeSnapshot = false;
            ++mActorResumeSnapshots;
        }
        if (mResyncIssued)
            mActorAppliedAfterResync = true;
        if (mRole == DesktopAutomationRole::ActorAuth && mSnapshots != 0)
            mResyncReady = true;
        return ProviderResult::Accepted;
    }

    ProviderResult DesktopAutomation::advance(MonotonicInstant now) noexcept
    {
        mNow = now;
        if (!mStartedAt)
            mStartedAt = now;
        const auto applied = mPresentation.advance(now);
        if (applied != ProviderResult::Accepted)
            return applied;
        if (nativeInventoryRole() && mOutput && mPresentationFrames < 36'000)
        {
            if (auto* desktop = dynamic_cast<DesktopPresentation*>(&mPresentation))
            {
                const auto poses = desktop->actorPoseEvidence();
                const auto bodies = desktop->renderedPlayerAppearances();
                if (mEvidenceEvents < MaximumEvidenceEvents
                    && (!mRenderedPlayerAppearances || *mRenderedPlayerAppearances != bodies))
                {
                    mOutput << "{\"event\":\"player_appearance_sample\",\"time_ns\":" << now.nanoseconds() << ",\"bodies\":[";
                    bool firstBody = true;
                    for (const auto& body : bodies)
                    {
                        if (!firstBody) mOutput << ',';
                        firstBody = false;
                        mOutput << "{\"player\":" << body.player.value() << ",\"race\":" << body.appearance.race.value()
                            << ",\"head\":" << body.appearance.head.value() << ",\"hair\":" << body.appearance.hair.value()
                            << ",\"sex\":" << unsigned(body.appearance.sex) << '}';
                    }
                    mOutput << "]}\n";
                    mRenderedPlayerAppearances = bodies;
                    ++mEvidenceEvents;
                }
                if (!poses.empty())
                {
                    mOutput << "{\"event\":\"actor_presentation_frame\",\"time_ns\":" << now.nanoseconds() << ",\"actors\":[";
                    bool first = true;
                    for (const auto& rendered : poses)
                    {
                        const auto& p = rendered.pose;
                        if (!first) mOutput << ','; first = false;
                        mOutput << "{\"id\":" << p.id << ",\"kind\":" << unsigned(p.kind)
                            << ",\"life\":" << p.life << ",\"tick\":" << rendered.tick
                            << ",\"action\":" << p.action << ",\"phase\":" << unsigned(p.phase)
                            << ",\"direction\":" << unsigned(p.direction) << ",\"strength\":" << p.strength
                            << ",\"completion\":" << p.completion << ",\"group\":\"" << p.group
                            << "\",\"body_action\":" << p.bodyAction << ",\"body\":" << unsigned(p.bodyState)
                            << ",\"frame\":" << p.bodyFrame << ",\"clip_time\":" << rendered.clipTime
                            << ",\"dead\":" << (p.dead ? "true" : "false") << ",\"body_stop\":" << p.bodyStop
                            << ",\"cast\":" << p.cast << ",\"cast_phase\":" << unsigned(p.castPhase)
                            << ",\"cast_range\":" << unsigned(p.castRange) << ",\"cast_frame\":" << p.castFrame
                            << ",\"cast_release\":" << p.castRelease << ",\"cast_stop\":" << p.castStop << '}';
                    }
                    mOutput << "]}\n";
                    ++mPresentationFrames;
                }
                const auto projectiles = desktop->projectilePoseEvidence();
                if (!projectiles.empty())
                {
                    mOutput << "{\"event\":\"projectile_presentation_frame\",\"time_ns\":" << now.nanoseconds()
                        << ",\"projectiles\":[";
                    bool first = true;
                    for (const auto& rendered : projectiles)
                    {
                        if (!first) mOutput << ','; first = false;
                        const auto& p = rendered.pose;
                        mOutput << "{\"kind\":" << unsigned(p.casterKind) << ",\"caster\":" << p.caster
                            << ",\"life\":" << p.casterLife << ",\"command\":" << p.command
                            << ",\"terminal\":" << unsigned(p.terminal)
                            << ",\"tick\":" << rendered.tick << ",\"position\":["
                            << p.position[0] << ',' << p.position[1] << ',' << p.position[2] << "]}";
                    }
                    mOutput << "]}\n";
                }
                const auto magic = desktop->magicProjectilePoseEvidence();
                if (!magic.empty())
                {
                    mOutput << "{\"event\":\"magic_projectile_presentation_frame\",\"time_ns\":"
                        << now.nanoseconds() << ",\"projectiles\":[";
                    bool first = true;
                    for (const auto& rendered : magic)
                    {
                        if (!first) mOutput << ','; first = false;
                        const auto& p = rendered.pose;
                        mOutput << "{\"kind\":" << unsigned(p.casterKind) << ",\"caster\":" << p.caster
                            << ",\"life\":" << p.casterLife << ",\"command\":" << p.command
                            << ",\"tick\":" << rendered.tick << ",\"looping_sounds\":"
                            << rendered.loopingSounds << ",\"models\":" << rendered.models
                            << ",\"light_color\":[" << rendered.lightColor[0] << ','
                            << rendered.lightColor[1] << ',' << rendered.lightColor[2] << ','
                            << rendered.lightColor[3] << "],\"position\":["
                            << p.position[0] << ',' << p.position[1] << ',' << p.position[2] << "]}";
                    }
                    mOutput << "]}\n";
                    if (mRole == DesktopAutomationRole::NativeTraversal && !mMagicBoltScreenshotTaken
                        && std::ranges::any_of(magic, [](const auto& rendered) {
                            return rendered.pose.casterKind == 1 && rendered.pose.caster == 1;
                        })
                        && ++mMagicBoltFrames == 20)
                    {
                        try
                        {
                            osg::ref_ptr<osg::Image> screenshot = new osg::Image;
                            MWBase::Environment::get().getWorld()->screenshot(screenshot, 1000, 700);
                            const auto path = mTraversalControl.string() + ".magic-bolt.png";
                            if (!osgDB::writeImageFile(*screenshot, path))
                                return ProviderResult::PresentationFailed;
                            mMagicBoltScreenshotTaken = true;
                        }
                        catch (...) { return ProviderResult::PresentationFailed; }
                    }
                }
            }
        }
        if (mRole == DesktopAutomationRole::NativeTraversal && mOutput && mEvidenceEvents < MaximumEvidenceEvents
            && now.nanoseconds() - mLastNativePoseEvidence >= 33'333'333)
        {
            mLastNativePoseEvidence = now.nanoseconds();
            try
            {
                if (auto* desktop=dynamic_cast<DesktopPresentation*>(&mPresentation))
                    for (const auto& actor : desktop->nativeActorPresentation())
                    {
                        mOutput << "{\"event\":\"native_actor_pose\",\"time_ns\":" << now.nanoseconds()
                            << ",\"placement\":" << actor.placement << ",\"tick\":" << actor.tick
                            << ",\"x\":" << actor.position[0] << ",\"y\":" << actor.position[1] << ",\"z\":" << actor.position[2] << "}\n";
                        ++mEvidenceEvents;
                    }
                for (const auto& pose : mPresentation.renderedLocomotion())
                {
                    mOutput << "{\"event\":\"locomotion_frame\",\"time_ns\":" << now.nanoseconds()
                        << ",\"kind\":" << unsigned(pose.kind) << ",\"id\":" << pose.id
                        << ",\"group\":" << std::quoted(pose.group) << ",\"clip_time\":" << pose.clipTime << "}\n";
                    ++mEvidenceEvents;
                }
                mOutput.flush();
            }
            catch (...) { return ProviderResult::PresentationFailed; }
        }
        if (mFinished)
            return ProviderResult::Accepted;
        const auto elapsed = now.nanoseconds() - mStartedAt->nanoseconds();
        if (nativeInventoryRole())
        {
            try
            {
                if (mRole == DesktopAutomationRole::NativeTraversal)
                    advanceNativeTraversal(now);
                else
                    advanceNativeInventory(now);
            }
            catch (const std::exception& error)
            {
                Log(Debug::Error) << "Native desktop evidence failed: " << error.what();
                finish(false);
            }
            return ProviderResult::Accepted;
        }
        const bool submitsWaitRest = mRole == DesktopAutomationRole::WaitOne || mRole == DesktopAutomationRole::WaitTwo
            || mRole == DesktopAutomationRole::WaitAnchor || mRole == DesktopAutomationRole::WaitSlowAnchor
            || mRole == DesktopAutomationRole::WaitSlow;
        if (submitsWaitRest && !mWaitRestSubmitted && mLastWorldTime && elapsed >= 5 * Second)
        {
            const bool accepted = mCoordinator && mCoordinator->submitWaitRest(2, WaitRestMode::Rest);
            if (accepted)
            {
                mWaitRestSubmitted = true;
                if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
                {
                    mOutput << "{\"event\":\"wait_rest_submitted\",\"role\":\"" << roleName()
                            << "\",\"hours\":2,\"mode\":\"rest\",\"accepted\":true}\n";
                    mOutput.flush();
                    ++mEvidenceEvents;
                }
            }
        }
        if (mRole == DesktopAutomationRole::Reconnect)
        {
            if (mReadyToDisconnect && !mNextDisconnect)
                mNextDisconnect = add(now, ReconnectCadence);
            if (mResumes == 32 && mResumeSnapshot)
                finish(true);
        }
        else if (mRole == DesktopAutomationRole::ActorReconnect)
        {
            if (mReadyToDisconnect && !mNextDisconnect)
                mNextDisconnect = add(now, ReconnectCadence);
            if (mResumes == 4 && mResumeSnapshot && mActorResumeSnapshots == 4)
                mResyncReady = true;
            if (mResyncDone)
                finish(mPlayerIdentityStable && mActorStable && mLastActor && mActorAppliedAfterResync);
        }
        else if (mRole == DesktopAutomationRole::ActorAuth)
        {
            if (mResyncDone)
                finish(mPlayerIdentityStable && mActorStable && mLastActor && mActorAppliedAfterResync);
            else if (elapsed >= ActorAuthDuration)
                finish(false);
        }
        else if ((mRole == DesktopAutomationRole::SoakOne || mRole == DesktopAutomationRole::SoakTwo)
            && elapsed >= SoakDuration)
            finish(mSawPeer && mMoved);
        else if ((mRole == DesktopAutomationRole::FlowOne || mRole == DesktopAutomationRole::FlowTwo)
            && elapsed >= FlowDuration)
        {
            const bool cellFlow = mRole == DesktopAutomationRole::FlowOne
                ? mSentExterior && mSentInterior && mSawLeave && mSawReturn
                : mSawLeave && mSawReturn;
            finish(mMoved && mSawPeer && cellFlow);
        }
        else if ((mRole == DesktopAutomationRole::CaptureOne || mRole == DesktopAutomationRole::CaptureTwo)
            && elapsed >= CaptureDuration)
            finish(mMoved && mSawPeer);
        else if ((mRole == DesktopAutomationRole::WeatherOne || mRole == DesktopAutomationRole::WeatherTwo)
            && mSawWeatherTransition && mSawWeatherCompletion)
            finish(mWeatherPresentations >= 2 && mWeatherDuplicates == 0);
        else if (mRole == DesktopAutomationRole::WeatherReconnect && mWeatherConvergedAfterResume)
            finish(mWeatherDuplicates == 0);
        else if (mRole == DesktopAutomationRole::WeatherSlow && mSlowPeerRecovered)
            finish(mWeatherDuplicates == 0);
        else if ((mRole == DesktopAutomationRole::WaitOne || mRole == DesktopAutomationRole::WaitTwo
                     || mRole == DesktopAutomationRole::WaitAnchor)
            && mWaitRestApplied)
            finish(mWorldTimeDuplicates == 0);
        else if (mRole == DesktopAutomationRole::WaitReconnect && mWorldTimeConvergedAfterResume)
            finish(mWorldTimeDuplicates == 0);
        else if (mRole == DesktopAutomationRole::WaitSlowAnchor && mWaitRestApplied
            && elapsed >= SlowPeerEvidenceDuration)
            finish(mWorldTimeDuplicates == 0);
        else if (mRole == DesktopAutomationRole::WaitSlow && mSlowPeerRecovered && mWaitRestApplied
            && elapsed >= SlowPeerEvidenceDuration)
            finish(mWorldTimeDuplicates == 0);
        else if ((mRole == DesktopAutomationRole::SecurityPick || mRole == DesktopAutomationRole::SecurityProbe)
            && (mRole == DesktopAutomationRole::SecurityPick ? mSecurityUnlocked : mSecurityDisarmed)
            && mInitialSecurityToolCondition && mSecurityToolCondition
            && *mSecurityToolCondition + 1 == *mInitialSecurityToolCondition && mInitialSecurityProgress
            && mSecurityProgress && *mSecurityProgress > *mInitialSecurityProgress)
        {
            if (mResumes == 0 && !mSecurityResumeRequested && !mReadyToDisconnect && !mNextDisconnect)
            {
                mSecurityResumeRequested = true;
                mReadyToDisconnect = true;
                mNextDisconnect = now;
                if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
                {
                    mOutput << "{\"event\":\"security_resume_scheduled\",\"role\":\"" << roleName() << "\"}\n";
                    mOutput.flush();
                    ++mEvidenceEvents;
                }
            }
            else if (mResumes == 1 && mSecurityObjectAfterResume && mSecurityInventoryAfterResume
                && mSecurityCombatAfterResume && elapsed >= 6 * Second)
                finish(true);
            else if (elapsed >= SecurityDuration)
                finish(false);
        }
        else if ((mRole == DesktopAutomationRole::SecurityPick || mRole == DesktopAutomationRole::SecurityProbe)
            && elapsed >= SecurityDuration)
            finish(false);
        else if (mRole == DesktopAutomationRole::MagicItem && mResumes == 1 && mMagicInventoryAfterResume
            && mMagicCombatAfterResume && elapsed >= 6 * Second)
            finish(true);
        else if (mRole == DesktopAutomationRole::MagicItem && mMagicEventPresented && mInitialMagicCharge
            && mMagicCharge && *mMagicCharge < *mInitialMagicCharge && mInitialMagicTargetFatigue && mMagicTargetFatigue
            && *mMagicTargetFatigue < *mInitialMagicTargetFatigue && mInitialEnchantProgress && mEnchantProgress
            && *mEnchantProgress > *mInitialEnchantProgress)
        {
            if (mResumes == 0 && !mMagicResumeRequested && !mReadyToDisconnect && !mNextDisconnect)
            {
                mMagicResumeRequested = true;
                mReadyToDisconnect = true;
                mNextDisconnect = now;
                if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
                {
                    mOutput << "{\"event\":\"magic_resume_scheduled\",\"role\":\"" << roleName() << "\"}\n";
                    mOutput.flush();
                    ++mEvidenceEvents;
                }
            }
            else if (elapsed >= SecurityDuration)
                finish(false);
        }
        else if (mRole == DesktopAutomationRole::MagicItem && elapsed >= SecurityDuration)
            finish(false);
        else if (mRole == DesktopAutomationRole::MagicSpellCaster && mResumes == 1 && mMagicEventPresented
            && mMagicEffectStarted && mMagicEffectUpdated && mMagicEffectEnded && mMagicEffectActiveAfterResume
            && mMagicAppliedDelta < 0.f && elapsed >= 6 * Second)
            finish(true);
        else if (mRole == DesktopAutomationRole::MagicSpellTarget && mMagicEventPresented && mMagicEffectStarted
            && mMagicEffectUpdated && mMagicEffectEnded && mMagicAppliedDelta < 0.f && elapsed >= 6 * Second)
            finish(true);
        else if ((mRole == DesktopAutomationRole::MagicSpellCaster
                     || mRole == DesktopAutomationRole::MagicSpellTarget)
            && elapsed >= MagicSpellDuration)
            finish(false);
        return ProviderResult::Accepted;
    }

    ProviderResult DesktopAutomation::applyInteractiveObjects(
        const ReliableInteractiveObjectInterestBaseline& baseline, MonotonicInstant receivedAt) noexcept
    {
        const auto applied = mPresentation.applyInteractiveObjects(baseline, receivedAt);
        if (applied != ProviderResult::Accepted
            || (mRole != DesktopAutomationRole::SecurityPick && mRole != DesktopAutomationRole::SecurityProbe)
            || baseline.members().empty())
            return applied;
        const auto& member = baseline.members().front();
        mSecurityObject = member.objectId;
        mSecurityObjectRevision = member.revision;
        if (!mInitialSecurityObjectRevision)
            mInitialSecurityObjectRevision = member.revision;
        if (mSecuritySubmitted && member.revision > *mInitialSecurityObjectRevision
            && member.lockState == LockState::Unlocked)
            mSecurityUnlocked = true;
        if (mSecuritySubmitted && member.revision > *mInitialSecurityObjectRevision
            && member.trapState == TrapState::Disarmed)
            mSecurityDisarmed = true;
        if (mResumes != 0 && (mRole == DesktopAutomationRole::SecurityPick ? mSecurityUnlocked : mSecurityDisarmed))
            mSecurityObjectAfterResume = true;
        return applied;
    }

    ProviderResult DesktopAutomation::applyInventory(const ReliablePlayerInventoryBaseline& player,
        std::span<const ReliableContainerInventoryBaseline> containers, const ReliableGroundItemBaseline& groundItems,
        const LatestWinsEquipmentSnapshot& equipment, MonotonicInstant receivedAt) noexcept
    {
        const auto applied = mPresentation.applyInventory(player, containers, groundItems, equipment, receivedAt);
        if (applied != ProviderResult::Accepted)
            return applied;
        if (mRole == DesktopAutomationRole::NativeTraversal && mOutput && mEvidenceEvents < MaximumEvidenceEvents)
            for (const auto& actor : equipment.motions)
            {
                mOutput << "{\"event\":\"native_actor_sample\",\"time_ns\":" << receivedAt.nanoseconds()
                    << ",\"placement\":" << actor.placement << ",\"tick\":" << actor.tick
                    << ",\"x\":" << actor.position[0] << ",\"y\":" << actor.position[1] << ",\"z\":" << actor.position[2] << "}\n";
                ++mEvidenceEvents;
            }
        if (nativeInventoryRole())
        {
            const auto previousPlayerCount = mNativePlayerCount;
            const auto previousContainerCount = mNativeContainerCount;
            const auto previousContainerContact = mNativeContainerContact;
            const auto previousInventoryRevision = mNativeRevision;
            if (mRole == DesktopAutomationRole::NativeTraversal)
            {
                mTraversalGround = groundItems;
                mTraversalContainers.assign(containers.begin(), containers.end());
                mNativeContainerCount.reset();
                mNativeContainerId.reset();
                mNativeContainerStacks.clear();
                mNativeContainerLock = 0;
                mNativeContainerContact = 1;
            }
            const auto count = [](const auto& stacks) {
                std::uint32_t total = 0;
                for (const auto& stack : stacks)
                    total += stack.count;
                return total;
            };
            mNativePlayerCount = count(player.stacks);
            mNativePlayerStacks = player.stacks;
            const auto selectedContainer = mTraversalContainerSelection
                ? std::ranges::find(containers, *mTraversalContainerSelection, &ReliableContainerInventoryBaseline::container)
                : containers.size() == 1 ? containers.begin() : containers.end();
            if (selectedContainer != containers.end())
            {
                mNativeContainerCount = count(selectedContainer->stacks);
                mNativeContainerStacks = selectedContainer->stacks;
                mNativeContainerId = selectedContainer->container;
                mNativeContainerLock = selectedContainer->lockLevel;
                mNativeContainerContact = selectedContainer->contactRevision;
            }
            mNativeRevision = player.revision.value();
            // Resume baselines can be presented before the final readiness lane
            // reports Resumed. The wire generation is the continuity witness.
            if (player.header.targetSessionGeneration > SessionGeneration::initial())
                mNativeInventoryAfterResume = true;
            if (mRole == DesktopAutomationRole::NativeTraversal
                && (mNativePlayerCount != previousPlayerCount || mNativeContainerCount != previousContainerCount
                    || mNativeContainerContact != previousContainerContact || mNativeRevision != previousInventoryRevision))
                writeNativeInventory("traversal_inventory");
            return applied;
        }
        if (mRole == DesktopAutomationRole::MagicSpellCaster)
        {
            mMagicInventoryRevision = player.revision;
            return applied;
        }
        if (mRole == DesktopAutomationRole::MagicItem)
        {
            constexpr std::uint64_t RingOfFleabitePrototype = 13568541167308910850ull;
            const auto prototype = ItemPrototypeId::fromValue(RingOfFleabitePrototype);
            const auto item = prototype ? std::ranges::find(player.stacks, *prototype, &CanonicalItemStack::prototypeId)
                                        : player.stacks.end();
            if (item != player.stacks.end())
            {
                mMagicItem = item->stackId;
                mMagicCharge = item->enchantmentCharge;
                if (!mInitialMagicCharge)
                    mInitialMagicCharge = item->enchantmentCharge;
            }
            mMagicInventoryRevision = player.revision;
            if (mResumes != 0 && mInitialMagicCharge && mMagicCharge && *mMagicCharge < *mInitialMagicCharge)
                mMagicInventoryAfterResume = true;
            return applied;
        }
        if (mRole != DesktopAutomationRole::SecurityPick && mRole != DesktopAutomationRole::SecurityProbe)
            return applied;
        constexpr std::uint64_t ApprenticeLockpickPrototype = 12936841098047256804ull;
        constexpr std::uint64_t ApprenticeProbePrototype = 16269827911551786073ull;
        const auto prototype = ItemPrototypeId::fromValue(
            mRole == DesktopAutomationRole::SecurityPick ? ApprenticeLockpickPrototype : ApprenticeProbePrototype);
        const auto tool = prototype ? std::ranges::find(player.stacks, *prototype, &CanonicalItemStack::prototypeId)
                                    : player.stacks.end();
        if (tool != player.stacks.end())
        {
            mSecurityTool = tool->stackId;
            mSecurityToolCondition = tool->condition;
            if (!mInitialSecurityToolCondition)
                mInitialSecurityToolCondition = tool->condition;
        }
        mSecurityInventoryRevision = player.revision;
        if (mResumes != 0 && mInitialSecurityToolCondition && mSecurityToolCondition
            && *mSecurityToolCondition + 1 == *mInitialSecurityToolCondition)
            mSecurityInventoryAfterResume = true;
        return applied;
    }

    ProviderResult DesktopAutomation::applyCombat(const LatestWinsCombatSnapshot& snapshot,
        std::span<const ReliableCombatEventBatch> events, MonotonicInstant receivedAt) noexcept
    {
        const auto applied = mPresentation.applyCombat(snapshot, events, receivedAt);
        if (applied != ProviderResult::Accepted)
            return applied;
        if (mRole == DesktopAutomationRole::NativeTraversal && mOutput
            && mEvidenceEvents < MaximumEvidenceEvents)
        {
            const auto writeKnockout = [&](const KnockoutSnapshot& pose) {
                mOutput << "{\"state\":" << unsigned(pose.state) << ",\"frame\":" << pose.frame
                    << ",\"paralyzed\":" << (pose.paralyzed ? "true" : "false") << '}';
            };
            mOutput << "{\"event\":\"native_combat_sample\",\"tick\":" << snapshot.serverTick().value()
                << ",\"generation\":" << snapshot.targetSessionGeneration().value()
                << ",\"self\":" << snapshot.selfPlayerId().value()
                << ",\"health\":" << snapshot.selfHealth() << ",\"fatigue\":" << snapshot.selfFatigue()
                << ",\"magicka\":" << snapshot.selfMagicka() << ",\"dead\":"
                << (snapshot.selfDead() ? "true" : "false") << ",\"knockout\":";
            writeKnockout(snapshot.selfKnockout());
            mOutput << ",\"actors\":[";
            bool first = true;
            for (const auto& actor : snapshot.actors())
            {
                if (!first) mOutput << ',';
                first = false;
                mOutput << "{\"id\":" << actor.actorId.value() << ",\"revision\":"
                    << actor.combatRevision.value() << ",\"health\":" << actor.health
                    << ",\"fatigue\":" << actor.fatigue << ",\"magicka\":" << actor.magicka
                    << ",\"dead\":" << (actor.dead ? "true" : "false")
                    << ",\"cast_id\":" << actor.castId << ",\"cast_phase\":" << unsigned(actor.castPhase)
                    << ",\"cast_range\":" << unsigned(actor.castRange) << ",\"cast_elapsed\":" << actor.castElapsed
                    << ",\"cast_release\":" << actor.castRelease << ",\"cast_stop\":" << actor.castStop
                    << ",\"knockout\":";
                writeKnockout(actor.knockout);
                mOutput << '}';
            }
            mOutput << "],\"players\":[";
            first = true;
            for (const auto& player : snapshot.players())
            {
                if (!first) mOutput << ',';
                first = false;
                mOutput << "{\"id\":" << player.playerId.value() << ",\"revision\":"
                    << player.combatRevision.value() << ",\"health\":" << player.health
                    << ",\"fatigue\":" << player.fatigue << ",\"magicka\":" << player.magicka
                    << ",\"dead\":" << (player.dead ? "true" : "false") << ",\"knockout\":";
                writeKnockout(player.knockout);
                mOutput << '}';
            }
            mOutput << "],\"casts\":[";
            first = true;
            for (const auto& pose : snapshot.presentation())
            {
                if (pose.kind != 1) continue;
                if (!first) mOutput << ',';
                first = false;
                mOutput << "{\"id\":" << pose.id << ",\"cast_id\":" << pose.cast
                    << ",\"cast_phase\":" << unsigned(pose.castPhase) << ",\"cast_range\":" << unsigned(pose.castRange)
                    << ",\"cast_elapsed\":" << pose.castElapsed << ",\"cast_release\":" << pose.castRelease
                    << ",\"cast_stop\":" << pose.castStop << '}';
            }
            mOutput << "],\"projectiles\":[";
            first = true;
            for (const auto& p : snapshot.projectiles())
            {
                if (!first) mOutput << ',';
                first = false;
                mOutput << "{\"kind\":" << unsigned(p.casterKind) << ",\"caster\":" << p.caster
                    << ",\"life\":" << p.casterLife << ",\"command\":" << p.command
                    << ",\"release\":" << p.releaseTick << ",\"terminal\":" << unsigned(p.terminal)
                    << ",\"position\":[" << p.position[0] << ',' << p.position[1] << ',' << p.position[2]
                    << "]}";
            }
            mOutput << "],\"magic_flights\":[";
            first = true;
            for (const auto& p : snapshot.magicProjectiles())
            {
                if (!first) mOutput << ',';
                first = false;
                mOutput << "{\"kind\":" << unsigned(p.casterKind) << ",\"caster\":" << p.caster
                    << ",\"life\":" << p.casterLife << ",\"command\":" << p.command
                    << ",\"position\":["
                    << p.position[0] << ',' << p.position[1] << ',' << p.position[2] << "]}";
            }
            mOutput << "],\"visibility\":[";
            first = true;
            for (const auto& pose : snapshot.presentation())
            {
                if (!first) mOutput << ',';
                first = false;
                mOutput << "{\"kind\":" << unsigned(pose.kind) << ",\"id\":" << pose.id
                    << ",\"telekinesis\":" << pose.telekinesis << ",\"effects\":[";
                for (size_t i = 0; i < pose.visibility.size(); ++i)
                {
                    if (i) mOutput << ',';
                    mOutput << pose.visibility[i];
                }
                mOutput << "]}";
            }
            mOutput << "],\"movement\":[";
            first = true;
            for (const auto& pose : snapshot.presentation())
            {
                if (!first) mOutput << ',';
                first = false;
                mOutput << "{\"kind\":" << unsigned(pose.kind) << ",\"id\":" << pose.id
                    << ",\"owned\":" << (pose.movementOwned ? "true" : "false") << ",\"effects\":[";
                for (size_t i = 0; i < pose.movement.size(); ++i)
                {
                    if (i) mOutput << ',';
                    mOutput << pose.movement[i];
                }
                mOutput << "]}";
            }
            mOutput << "],\"visual_loops\":[";
            first = true;
            for (const auto& pose : snapshot.presentation())
                if (!pose.visualEffects.empty())
                {
                    if (!first) mOutput << ',';
                    first = false;
                    mOutput << "{\"kind\":" << unsigned(pose.kind) << ",\"id\":" << pose.id
                        << ",\"life\":" << pose.life << ",\"effects\":[";
                    for (size_t i = 0; i < pose.visualEffects.size(); ++i)
                    {
                        if (i) mOutput << ',';
                        mOutput << pose.visualEffects[i];
                    }
                    mOutput << "]}";
                }
            mOutput << "],\"swings\":[";
            first = true;
            for (const auto& swing : snapshot.swings())
            {
                if (!first) mOutput << ',';
                first = false;
                mOutput << "{\"player\":" << swing.playerId.value() << ",\"command\":" << swing.command
                    << ",\"source\":" << swing.source << ",\"target_life\":" << swing.targetLife
                    << ",\"direction\":" << unsigned(swing.direction) << ",\"phase\":" << unsigned(swing.phase)
                    << ",\"interruption\":" << unsigned(swing.interruption) << ",\"strength\":" << swing.strength
                    << ",\"completion\":" << swing.completion << ",\"group\":\"" << swing.group << "\"}";
            }
            mOutput << "],\"actor_hits\":[";
            first = true;
            for (const auto& batch : events)
                for (const auto& hit : batch.actorEvents())
                {
                    if (!first) mOutput << ',';
                    first = false;
                    mOutput << "{\"attacker\":" << hit.attackerActorId.value() << ",\"target\":"
                        << hit.targetPlayerId.value() << ",\"attacker_revision\":" << hit.attackerCombatRevision.value()
                        << ",\"target_revision\":" << hit.targetCombatRevision.value()
                        << ",\"hit\":" << (hit.hit ? "true" : "false")
                        << ",\"damage\":" << hit.damage << ",\"stat\":" << unsigned(hit.damagedStat)
                        << ",\"died\":" << (hit.targetDied ? "true" : "false") << '}';
                }
            mOutput << "],\"player_hits\":[";
            first = true;
            for (const auto& batch : events)
                for (const auto& hit : batch.events())
                {
                    if (!first) mOutput << ',';
                    first = false;
                    mOutput << "{\"attacker\":" << hit.attackerPlayerId.value() << ",\"target\":"
                        << hit.targetActorId.value() << ",\"attacker_revision\":" << hit.attackerCombatRevision.value()
                        << ",\"target_revision\":" << hit.targetCombatRevision.value()
                        << ",\"hit\":" << (hit.hit ? "true" : "false")
                        << ",\"damage\":" << hit.damage << ",\"stat\":" << unsigned(hit.damagedStat) << ",\"died\":"
                        << (hit.targetDied ? "true" : "false") << '}';
                }
            mOutput << "],\"magic_events\":[";
            first = true;
            for (const auto& batch : events)
                for (const auto& cast : batch.magicEvents())
                {
                    if (!first) mOutput << ',';
                    first = false;
                    mOutput << "{\"caster\":" << cast.casterId() << ",\"caster_kind\":"
                        << (cast.actorCaster() ? 2 : 1) << ",\"caster_life\":" << cast.casterLife << ",\"source\":"
                        << cast.sourceId << ",\"source_kind\":" << unsigned(cast.sourceKind)
                        << ",\"caster_revision\":" << cast.casterCombatRevision.value()
                        << ",\"target_revision\":" << cast.targetCombatRevision.value()
                        << ",\"success\":" << (cast.castSucceeded ? "true" : "false")
                        << ",\"health_delta\":" << cast.selfHealthDelta
                        << ",\"magicka_delta\":" << cast.selfMagickaDelta
                        << ",\"target\":" << cast.targetId << ",\"target_kind\":" << unsigned(cast.targetKind)
                        << ",\"target_health_delta\":" << cast.targetHealthDelta << '}';
                }
            mOutput << "],\"magic_casts\":[";
            first = true;
            for (const auto& batch : events)
                for (const auto& cue : batch.magicImpactCues())
                    if (cue.range == 3 && cue.presentation != 2)
                    {
                        if (!first) mOutput << ',';
                        first = false;
                        mOutput << "{\"kind\":" << unsigned(cue.casterKind) << ",\"caster\":" << cue.caster
                            << ",\"life\":" << cue.casterLife << ",\"command\":" << cue.command << '}';
                    }
            mOutput << "],\"magic_impacts\":[";
            first = true;
            for (const auto& batch : events)
                for (const auto& cue : batch.magicImpactCues())
                {
                    if (cue.range == 3 || cue.presentation != 0) continue;
                    if (!first) mOutput << ',';
                    first = false;
                    mOutput << "{\"kind\":" << unsigned(cue.casterKind) << ",\"caster\":" << cue.caster
                        << ",\"life\":" << cue.casterLife << ",\"command\":" << cue.command
                        << ",\"range\":" << unsigned(cue.range) << ",\"position\":["
                        << cue.position[0] << ',' << cue.position[1] << ',' << cue.position[2] << "]}";
                }
            mOutput << "],\"spell_applications\":[";
            first = true;
            for (const auto& batch : events)
                for (const auto& cue : batch.magicImpactCues())
                {
                    if (!cue.presentation) continue;
                    if (!first) mOutput << ',';
                    first = false;
                    mOutput << "{\"kind\":" << unsigned(cue.presentation) << ",\"source\":" << std::quoted(cue.record)
                        << ",\"caster\":" << cue.caster << ",\"target\":" << cue.target
                        << ",\"target_kind\":" << unsigned(cue.targetKind) << ",\"target_life\":" << cue.targetLife
                        << ",\"ordinal\":" << cue.ordinal << ",\"outcome\":" << unsigned(cue.outcome) << '}';
                }
            mOutput << "]}\n";
            mOutput.flush();
            ++mEvidenceEvents;
        }
        if (mRole == DesktopAutomationRole::MagicSpellCaster || mRole == DesktopAutomationRole::MagicSpellTarget)
        {
            constexpr std::uint64_t CurseFatigueSpell = 13128897029866312148ull;
            mMagicCasterRevision = snapshot.selfCombatRevision();
            mMagicSourceTick = snapshot.serverTick();
            if (mRole == DesktopAutomationRole::MagicSpellCaster && mMagicPlayer)
            {
                const auto target
                    = std::ranges::find(snapshot.players(), *mMagicPlayer, &PlayerCombatSnapshot::playerId);
                if (target != snapshot.players().end())
                {
                    mMagicTargetRevision = target->combatRevision;
                    mMagicTargetFatigue = target->fatigue;
                }
            }
            else if (mRole == DesktopAutomationRole::MagicSpellTarget)
                mMagicTargetFatigue = snapshot.selfFatigue();
            if (mMagicTargetFatigue)
            {
                if (!mInitialMagicTargetFatigue)
                    mInitialMagicTargetFatigue = *mMagicTargetFatigue;
                if (!mMinimumMagicTargetFatigue || *mMagicTargetFatigue < *mMinimumMagicTargetFatigue)
                    mMinimumMagicTargetFatigue = *mMagicTargetFatigue;
            }
            for (const auto& batch : events)
            {
                if (std::ranges::any_of(batch.magicEvents(), [&](const MagicUseCombatEvent& event) {
                        const bool targetMatches = event.targetKind == MagicUseTargetKind::Player
                            && (mRole == DesktopAutomationRole::MagicSpellTarget
                                    ? event.targetId == snapshot.selfPlayerId().value()
                                    : mMagicPlayer && event.targetId == mMagicPlayer->value());
                        return event.sourceKind == MagicUseSourceKind::Spell && event.sourceId == CurseFatigueSpell
                            && event.castSucceeded && targetMatches;
                    }))
                    mMagicEventPresented = true;
                for (const auto& event : batch.magicEffectEvents())
                {
                    const bool targetMatches = event.targetKind == MagicUseTargetKind::Player
                        && (mRole == DesktopAutomationRole::MagicSpellTarget
                                ? event.targetId == snapshot.selfPlayerId().value()
                                : mMagicPlayer && event.targetId == mMagicPlayer->value());
                    if (!targetMatches || (mMagicEffect && event.instanceId != *mMagicEffect))
                        continue;
                    if (event.eventKind == MagicEffectCombatEventKind::Started)
                    {
                        mMagicEffect = event.instanceId;
                        mMagicEffectStarted = true;
                    }
                    else if (event.eventKind == MagicEffectCombatEventKind::Updated)
                    {
                        mMagicEffectUpdated = mMagicEffectUpdated || event.appliedDelta < 0.f;
                        mMagicAppliedDelta += event.appliedDelta;
                        if (mRole == DesktopAutomationRole::MagicSpellCaster && mResumes == 0 && !mNextDisconnect)
                        {
                            mReadyToDisconnect = true;
                            mNextDisconnect = receivedAt;
                        }
                    }
                    else if (event.eventKind == MagicEffectCombatEventKind::Ended)
                        mMagicEffectEnded = true;
                }
            }
            if (mRole == DesktopAutomationRole::MagicSpellCaster && mResumes != 0 && mMagicEffect
                && std::ranges::any_of(snapshot.activeEffects(), [&](const ActiveMagicEffectSnapshot& effect) {
                       return effect.instanceId == *mMagicEffect && effect.targetKind == MagicUseTargetKind::Player
                           && mMagicPlayer && effect.targetId == mMagicPlayer->value();
                   }))
                mMagicEffectActiveAfterResume = true;
            if (mResumes != 0 && mMagicEffectActiveAfterResume && mMagicEffectUpdated)
                mMagicCombatAfterResume = true;
            return applied;
        }
        if (mRole == DesktopAutomationRole::MagicItem)
        {
            mMagicCasterRevision = snapshot.selfCombatRevision();
            mMagicSourceTick = snapshot.serverTick();
            if (mMagicActor)
            {
                const auto actor = std::ranges::find(snapshot.actors(), *mMagicActor, &ActorCombatSnapshot::actorId);
                if (actor != snapshot.actors().end())
                {
                    mMagicTargetRevision = actor->combatRevision;
                    mMagicTargetFatigue = actor->fatigue;
                    if (!mInitialMagicTargetFatigue)
                        mInitialMagicTargetFatigue = actor->fatigue;
                    if (!mMinimumMagicTargetFatigue || actor->fatigue < *mMinimumMagicTargetFatigue)
                        mMinimumMagicTargetFatigue = actor->fatigue;
                }
            }
            const auto skill
                = std::ranges::find(snapshot.selfSkills(), ReplicatedCombatSkill::Enchant, &CombatSkillSnapshot::skill);
            if (skill != snapshot.selfSkills().end())
            {
                mEnchantProgress = skill->progress;
                if (!mInitialEnchantProgress)
                    mInitialEnchantProgress = skill->progress;
            }
            for (const auto& batch : events)
                if (std::ranges::any_of(batch.magicEvents(), [&](const MagicUseCombatEvent& event) {
                        return !event.actorCaster() && event.casterId() == snapshot.selfPlayerId().value()
                            && event.sourceKind == MagicUseSourceKind::EnchantedItem
                            && event.targetKind == MagicUseTargetKind::Actor && mMagicActor
                            && event.targetId == mMagicActor->value() && event.castSucceeded;
                    }))
                    mMagicEventPresented = true;
            if (mResumes != 0 && mInitialMagicTargetFatigue && mMagicTargetFatigue
                && *mMagicTargetFatigue < *mInitialMagicTargetFatigue && mInitialEnchantProgress && mEnchantProgress
                && *mEnchantProgress > *mInitialEnchantProgress)
                mMagicCombatAfterResume = true;
            return applied;
        }
        if (mRole != DesktopAutomationRole::SecurityPick && mRole != DesktopAutomationRole::SecurityProbe)
            return applied;
        mSecurityCombatRevision = snapshot.selfCombatRevision();
        const auto skill
            = std::ranges::find(snapshot.selfSkills(), ReplicatedCombatSkill::Security, &CombatSkillSnapshot::skill);
        if (skill != snapshot.selfSkills().end())
        {
            mSecurityProgress = skill->progress;
            if (!mInitialSecurityProgress)
                mInitialSecurityProgress = skill->progress;
        }
        if (mResumes != 0 && mInitialSecurityProgress && mSecurityProgress
            && *mSecurityProgress > *mInitialSecurityProgress)
            mSecurityCombatAfterResume = true;
        return applied;
    }

    ProviderResult DesktopAutomation::applyWeather(
        std::span<const WeatherRegionSnapshot> regions, ServerTick serverTick, MonotonicInstant receivedAt) noexcept
    {
        const auto applied = mPresentation.applyWeather(regions, serverTick, receivedAt);
        if (applied != ProviderResult::Accepted)
            return applied;
        ++mWeatherPresentations;
        if (mLastWeatherTick && *mLastWeatherTick == serverTick && std::ranges::equal(mLastWeather, regions))
            ++mWeatherDuplicates;
        else
            writeWeatherSample(regions, serverTick);
        mLastWeather.assign(regions.begin(), regions.end());
        mLastWeatherTick = serverTick;

        const bool transitioning = std::ranges::any_of(regions, [serverTick](const auto& region) {
            return region.currentWeather != region.targetWeather && serverTick >= region.transitionStartTick
                && serverTick < region.transitionEndTick;
        });
        const bool completed = std::ranges::all_of(
            regions, [](const auto& region) { return region.currentWeather == region.targetWeather; });
        mSawWeatherTransition = mSawWeatherTransition || transitioning;
        mSawWeatherCompletion = mSawWeatherCompletion || (mSawWeatherTransition && completed);

        if (mRole == DesktopAutomationRole::WeatherReconnect && transitioning && !mWeatherTickBeforeDisconnect)
        {
            mWeatherTickBeforeDisconnect = serverTick;
            mWeatherRevisionBeforeDisconnect = regions.front().revision;
            mReadyToDisconnect = true;
            mNextDisconnect = receivedAt;
        }
        if (mRole == DesktopAutomationRole::WeatherReconnect && mResumes != 0 && mWeatherTickBeforeDisconnect
            && serverTick > *mWeatherTickBeforeDisconnect && std::ranges::all_of(regions, [&](const auto& region) {
                   return !mWeatherRevisionBeforeDisconnect || region.revision > *mWeatherRevisionBeforeDisconnect;
               }))
            mWeatherConvergedAfterResume = true;

        if (mRole == DesktopAutomationRole::WeatherSlow && transitioning && !mSlowPeerStalled)
        {
            mSlowPeerStalled = true;
            if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
            {
                mOutput << "{\"event\":\"weather_slow_peer_stall_started\",\"role\":\"" << roleName()
                        << "\",\"server_tick\":" << serverTick.value() << "}\n";
                mOutput.flush();
                ++mEvidenceEvents;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        }
        else if (mRole == DesktopAutomationRole::WeatherSlow && mSlowPeerStalled && completed)
        {
            mSlowPeerRecovered = true;
            if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
            {
                mOutput << "{\"event\":\"weather_slow_peer_recovered\",\"role\":\"" << roleName()
                        << "\",\"server_tick\":" << serverTick.value() << "}\n";
                mOutput.flush();
                ++mEvidenceEvents;
            }
        }
        return ProviderResult::Accepted;
    }

    ProviderResult DesktopAutomation::applyPersonalDialogue(
        const ReliablePersonalDialogue& view, MonotonicInstant now) noexcept
    {
        const auto result = mPresentation.applyPersonalDialogue(view, now);
        if (result != ProviderResult::Accepted) return result;
        if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
        {
            const auto json = [&](std::string_view text) {
                mOutput << '"';
                for (unsigned char c : text)
                    if (c < 32) mOutput << "\\u00" << std::hex << std::setw(2) << std::setfill('0') << unsigned(c) << std::dec;
                    else { if (c == '"' || c == '\\') mOutput << '\\'; mOutput << char(c); }
                mOutput << '"';
            };
            mOutput << "{\"event\":\"personal_dialogue_presented\",\"session\":" << view.targetSessionId.value()
                << ",\"generation\":" << view.targetSessionGeneration.value() << ",\"tick\":" << view.serverTick.value()
                << ",\"revision\":" << view.revision << ",\"story\":" << view.story << ",\"speaker\":" << view.speaker
                << ",\"life\":" << view.life << ",\"command\":" << view.command << ",\"topic\":";
            json(view.topic); mOutput << ",\"response\":"; json(view.response);
            mOutput << ",\"choices\":[";
            for (size_t i = 0; i < view.choices.size(); ++i)
            {
                if (i) mOutput << ',';
                mOutput << "{\"id\":" << view.choices[i].id << ",\"text\":";
                json(view.choices[i].text); mOutput << '}';
            }
            mOutput << "],\"quests\":[";
            for (size_t i = 0; i < view.quests.size(); ++i)
            {
                if (i) mOutput << ',';
                mOutput << "{\"topic\":"; json(view.quests[i].topic);
                mOutput << ",\"index\":" << view.quests[i].index << ",\"finished\":" << (view.quests[i].finished ? "true" : "false") << '}';
            }
            mOutput << "],\"journal_entries\":[";
            for (size_t i = 0; i < view.entries.size(); ++i)
            {
                if (i) mOutput << ',';
                const auto& entry = view.entries[i];
                mOutput << "{\"topic\":";
                json(entry.topic);
                mOutput << ",\"info\":";
                json(entry.info);
                mOutput << ",\"text\":";
                json(entry.text);
                mOutput << ",\"day\":" << entry.day << ",\"month\":" << entry.month
                    << ",\"day_of_month\":" << entry.dayOfMonth << '}';
            }
            mOutput << "],\"topics\":[";
            for (size_t i = 0; i < view.topics.size(); ++i) { if (i) mOutput << ','; json(view.topics[i]); }
            mOutput << "],\"messages\":[";
            for (size_t i = 0; i < view.messages.size(); ++i) { if (i) mOutput << ','; json(view.messages[i]); }
            mOutput << "],\"encounter\":";
            if (view.encounter)
            {
                const auto& e = *view.encounter;
                mOutput << "{\"reference\":" << e.reference << ",\"life\":" << e.life
                    << ",\"wait_since\":" << e.waitSince << ",\"respawn_tick\":" << e.respawnTick
                    << ",\"reserved_life\":" << e.reservedLife << ",\"source_name\":";
                json(e.sourceName); mOutput << '}';
            }
            else mOutput << "null";
            mOutput << "}\n"; mOutput.flush(); ++mEvidenceEvents;
        }
        return result;
    }

    ProviderResult DesktopAutomation::applyAmbient(const ReliableAmbientBatch& batch, MonotonicInstant now) noexcept
    {
        const auto result = mPresentation.applyAmbient(batch, now);
        if (result != ProviderResult::Accepted) return result;
        if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
        {
            const auto json = [&](std::string_view text) {
                mOutput << '"';
                for (unsigned char c : text)
                    if (c < 32) mOutput << "\\u00" << std::hex << std::setw(2) << std::setfill('0') << unsigned(c) << std::dec;
                    else { if (c == '"' || c == '\\') mOutput << '\\'; mOutput << char(c); }
                mOutput << '"';
            };
            mOutput << "{\"event\":\"ambient_presented\",\"session\":" << batch.targetSessionId.value()
                << ",\"generation\":" << batch.targetSessionGeneration.value() << ",\"tick\":" << batch.serverTick.value()
                << ",\"revision\":" << batch.canonicalRevision.value() << ",\"invocation\":" << batch.invocation << ",\"script\":";
            json(batch.script); mOutput << ",\"messages\":[";
            for (size_t i = 0; i < batch.messages.size(); ++i) { if (i) mOutput << ','; json(batch.messages[i]); }
            mOutput << "]}\n"; mOutput.flush(); ++mEvidenceEvents;
        }
        return ProviderResult::Accepted;
    }

    ProviderResult DesktopAutomation::applyWorldTime(
        const ReliableWorldTimeState& state, MonotonicInstant receivedAt) noexcept
    {
        const auto applied = mPresentation.applyWorldTime(state, receivedAt);
        if (applied != ProviderResult::Accepted)
            return applied;
        ++mWorldTimePresentations;
        if (mLastWorldTime && *mLastWorldTime == state)
            ++mWorldTimeDuplicates;
        else
            writeWaitRestSample(state);
        if (!mInitialWorldTime)
            mInitialWorldTime = state.time;
        if (mInitialWorldTime
            && (state.time.year != mInitialWorldTime->year || state.time.month != mInitialWorldTime->month
                || state.time.day != mInitialWorldTime->day))
            mWaitRestApplied = true;

        if (mRole == DesktopAutomationRole::WaitReconnect && !mWorldTimeRevisionBeforeDisconnect && mResumes == 0)
            mWorldTimeRevisionBeforeDisconnect = state.time.revision;
        if (mRole == DesktopAutomationRole::WaitReconnect && mResumes != 0 && mWorldTimeRevisionBeforeDisconnect
            && state.time.revision > *mWorldTimeRevisionBeforeDisconnect && mWaitRestApplied)
            mWorldTimeConvergedAfterResume = true;

        if (mRole == DesktopAutomationRole::WaitSlow && mLastWorldTime && !mSlowPeerStalled && mWaitRestApplied)
        {
            mSlowPeerStalled = true;
            if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
            {
                mOutput << "{\"event\":\"wait_slow_peer_stall_started\",\"role\":\"" << roleName()
                        << "\",\"revision\":" << state.time.revision.value() << "}\n";
                mOutput.flush();
                ++mEvidenceEvents;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            mSlowPeerRecovered = true;
            if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
            {
                mOutput << "{\"event\":\"wait_slow_peer_recovered\",\"role\":\"" << roleName()
                        << "\",\"revision\":" << state.time.revision.value() << "}\n";
                mOutput.flush();
                ++mEvidenceEvents;
            }
        }
        mLastWorldTime = state;
        return ProviderResult::Accepted;
    }

    std::optional<ObjectRevision> DesktopAutomation::observedObjectRevision(InteractiveObjectId id) const noexcept
    {
        return mPresentation.observedObjectRevision(id);
    }

    void DesktopAutomation::clear() noexcept
    {
        mPresentation.clear();
        mTraversalGround.reset();
        mPresentedNativeDoors.clear();
        mNativePlayerCount.reset();
        mNativeContainerCount.reset();
        mNativeContainerId.reset();
        mNativeContainerLock = 0;
        mNativeContainerContact = 1;
        mNativeInventoryAfterResume = false;
    }

    void DesktopAutomation::report(ConnectionStatus status) noexcept
    {
        writeStatus(status);
        if (status == ConnectionStatus::Resumed)
        {
            ++mResumes;
            mAwaitingResumeSnapshot = true;
            mAwaitingActorResumeSnapshot = true;
            mResumeSnapshot = false;
            mNextDisconnect.reset();
        }
        else if (status != ConnectionStatus::Reconnecting)
            finish(false);
        mStatus.report(status);
    }

    bool DesktopAutomation::disconnectRequested() noexcept
    {
        const auto maximumResumes = mRole == DesktopAutomationRole::Reconnect ? 32u
            : mRole == DesktopAutomationRole::ActorReconnect                  ? 4u
            : mRole == DesktopAutomationRole::WeatherReconnect                ? 1u
            : mRole == DesktopAutomationRole::WaitReconnect                   ? 1u
            : mRole == DesktopAutomationRole::SecurityPick                    ? 1u
            : mRole == DesktopAutomationRole::SecurityProbe                   ? 1u
            : mRole == DesktopAutomationRole::MagicItem                       ? 1u
            : mRole == DesktopAutomationRole::MagicSpellCaster                ? 1u
            : mRole == DesktopAutomationRole::NativePut                       ? 1u
            : mRole == DesktopAutomationRole::NativeTake                      ? 1u
            : mRole == DesktopAutomationRole::NativeTraversal                 ? 8u
                                                                              : 0u;
        if (maximumResumes == 0 || !mReadyToDisconnect || !mNow || !mNextDisconnect || *mNow < *mNextDisconnect
            || mResumes >= maximumResumes)
            return false;
        mReadyToDisconnect = false;
        mNextDisconnect.reset();
        if ((mRole == DesktopAutomationRole::SecurityPick || mRole == DesktopAutomationRole::SecurityProbe
                || mRole == DesktopAutomationRole::MagicItem || mRole == DesktopAutomationRole::MagicSpellCaster)
            && mOutput && mEvidenceEvents < MaximumEvidenceEvents)
        {
            const bool magicRole
                = mRole == DesktopAutomationRole::MagicItem || mRole == DesktopAutomationRole::MagicSpellCaster;
            mOutput << "{\"event\":\"" << (magicRole ? "magic" : "security")
                    << "_disconnect_requested\",\"role\":\"" << roleName() << "\"}\n";
            mOutput.flush();
            ++mEvidenceEvents;
        }
        return true;
    }

    std::uint64_t DesktopAutomation::reconnectDelayNanoseconds() noexcept
    {
        if (mRole == DesktopAutomationRole::NativeTraversal && mTraversalReconnectDelay)
            return mTraversalReconnectDelay;
        if (mRole == DesktopAutomationRole::WaitReconnect)
            return 8'000'000'000ull;
        return mRole == DesktopAutomationRole::WeatherReconnect ? 4'000'000'000ull : 0;
    }

    std::optional<ResyncReason> DesktopAutomation::resyncRequested() noexcept
    {
        if (!mResyncReady || mResyncIssued)
            return std::nullopt;
        mResyncIssued = true;
        mActorAppliedAfterResync = false;
        if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
        {
            mOutput << "{\"event\":\"phase13_resync_requested\",\"role\":\"" << roleName() << "\"}\n";
            mOutput.flush();
            ++mEvidenceEvents;
        }
        return ResyncReason::LocalFeedGap;
    }

    void DesktopAutomation::resyncCompleted() noexcept
    {
        mResyncDone = true;
        if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
        {
            mOutput << "{\"event\":\"phase13_resync_completed\",\"role\":\"" << roleName() << "\"}\n";
            mOutput.flush();
            ++mEvidenceEvents;
        }
    }

    const char* DesktopAutomation::roleName() const noexcept
    {
        if (mRole == DesktopAutomationRole::NativeTraversal)
            return "native-traversal";
        switch (mRole)
        {
            case DesktopAutomationRole::NativePut:
                return "native-put";
            case DesktopAutomationRole::NativeTake:
                return "native-take";
            case DesktopAutomationRole::NativeRecoverOne:
                return "native-recover-one";
            case DesktopAutomationRole::NativeRecoverTwo:
                return "native-recover-two";
            case DesktopAutomationRole::FlowOne:
                return "flow-one";
            case DesktopAutomationRole::FlowTwo:
                return "flow-two";
            case DesktopAutomationRole::Reconnect:
                return "reconnect";
            case DesktopAutomationRole::SoakOne:
                return "soak-one";
            case DesktopAutomationRole::SoakTwo:
                return "soak-two";
            case DesktopAutomationRole::CaptureOne:
                return "capture-one";
            case DesktopAutomationRole::CaptureTwo:
                return "capture-two";
            case DesktopAutomationRole::ActorReconnect:
                return "actor-reconnect";
            case DesktopAutomationRole::ActorAuth:
                return "actor-auth";
            case DesktopAutomationRole::WeatherOne:
                return "weather-one";
            case DesktopAutomationRole::WeatherTwo:
                return "weather-two";
            case DesktopAutomationRole::WeatherReconnect:
                return "weather-reconnect";
            case DesktopAutomationRole::WeatherSlow:
                return "weather-slow";
            case DesktopAutomationRole::WaitOne:
                return "wait-one";
            case DesktopAutomationRole::WaitTwo:
                return "wait-two";
            case DesktopAutomationRole::WaitAnchor:
                return "wait-anchor";
            case DesktopAutomationRole::WaitReconnect:
                return "wait-reconnect";
            case DesktopAutomationRole::WaitSlowAnchor:
                return "wait-slow-anchor";
            case DesktopAutomationRole::WaitSlow:
                return "wait-slow";
            case DesktopAutomationRole::SecurityPick:
                return "security-pick";
            case DesktopAutomationRole::SecurityProbe:
                return "security-probe";
            case DesktopAutomationRole::MagicItem:
                return "magic-item";
            case DesktopAutomationRole::MagicSpellCaster:
                return "magic-spell-caster";
            case DesktopAutomationRole::MagicSpellTarget:
                return "magic-spell-target";
        }
        return "unknown";
    }

    void DesktopAutomation::writeActorSample(const ActorSpatialSnapshot& actor) noexcept
    {
        const std::size_t limit
            = mRole == DesktopAutomationRole::FlowOne || mRole == DesktopAutomationRole::FlowTwo ? 64 : 24;
        if (!mOutput || mEvidenceEvents >= MaximumEvidenceEvents || mActorEvidenceSamples >= limit)
            return;
        const auto& position = actor.transform().position();
        mOutput << "{\"event\":\"phase13_actor_sample\",\"role\":\"" << roleName()
                << "\",\"actor_id\":" << actor.actorId().value() << ",\"entity_id\":" << actor.entityId().value()
                << ",\"prototype_id\":" << actor.prototypeId().value()
                << ",\"revision\":" << actor.entityRevision().value() << ",\"tick\":" << actor.serverTick().value()
                << ",\"x\":" << position.x() << ",\"y\":" << position.y() << ",\"z\":" << position.z() << "}\n";
        mOutput.flush();
        ++mEvidenceEvents;
        ++mActorEvidenceSamples;
    }

    void DesktopAutomation::writeWeatherSample(
        std::span<const WeatherRegionSnapshot> regions, ServerTick serverTick) noexcept
    {
        if (!mOutput || mEvidenceEvents >= MaximumEvidenceEvents || mWeatherEvidenceSamples >= 24)
            return;
        mOutput << "{\"event\":\"weather_sample\",\"role\":\"" << roleName()
                << "\",\"server_tick\":" << serverTick.value() << ",\"regions\":[";
        for (std::size_t index = 0; index < regions.size(); ++index)
        {
            const auto& region = regions[index];
            if (index != 0)
                mOutput << ',';
            mOutput << "{\"region\":" << region.region.value() << ",\"current\":" << region.currentWeather.value()
                    << ",\"target\":" << region.targetWeather.value() << ",\"revision\":" << region.revision.value()
                    << ",\"transition_start\":" << region.transitionStartTick.value()
                    << ",\"transition_end\":" << region.transitionEndTick.value()
                    << ",\"next_selection\":" << region.nextSelectionTick.value() << '}';
        }
        mOutput << "]}\n";
        mOutput.flush();
        ++mEvidenceEvents;
        ++mWeatherEvidenceSamples;
    }

    void DesktopAutomation::writeWaitRestSample(const ReliableWorldTimeState& state) noexcept
    {
        if (!mOutput || mEvidenceEvents >= MaximumEvidenceEvents)
            return;
        mOutput << "{\"event\":\"wait_rest_time_sample\",\"role\":\"" << roleName()
                << "\",\"revision\":" << state.time.revision.value() << ",\"tick\":" << state.serverTick.value()
                << ",\"day\":" << static_cast<unsigned>(state.time.day)
                << ",\"month\":" << static_cast<unsigned>(state.time.month) << ",\"year\":" << state.time.year
                << ",\"milliseconds_since_midnight\":" << state.time.millisecondsSinceMidnight << "}\n";
        mOutput.flush();
        ++mEvidenceEvents;
    }

    void DesktopAutomation::writeStatus(ConnectionStatus status) noexcept
    {
        if (!mOutput || mEvidenceEvents >= MaximumEvidenceEvents)
            return;
        mOutput << "{\"event\":\"phase8_desktop_status\",\"role\":\"" << roleName() << "\",\"status\":\""
                << statusName(status) << "\"}\n";
        mOutput.flush();
        ++mEvidenceEvents;
    }

    void DesktopAutomation::finish(bool success) noexcept
    {
        if (mFinished)
            return;
        mFinished = true;
        if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
        {
            mOutput << "{\"event\":\"phase8_desktop_complete\",\"role\":\"" << roleName()
                    << "\",\"success\":" << (success ? "true" : "false") << ",\"snapshots\":" << mSnapshots
                    << ",\"resumes\":" << mResumes << ",\"saw_peer\":" << (mSawPeer ? "true" : "false")
                    << ",\"saw_leave\":" << (mSawLeave ? "true" : "false")
                    << ",\"saw_return\":" << (mSawReturn ? "true" : "false")
                    << ",\"moved\":" << (mMoved ? "true" : "false")
                    << ",\"player_id\":" << (mPlayerId ? mPlayerId->value() : 0)
                    << ",\"player_entity_id\":" << (mPlayerEntityId ? mPlayerEntityId->value() : 0)
                    << ",\"player_identity_stable\":" << (mPlayerIdentityStable ? "true" : "false")
                    << ",\"actor_snapshots\":" << mActorSnapshots
                    << ",\"actor_resume_snapshots\":" << mActorResumeSnapshots
                    << ",\"actor_id\":" << (mFirstActor ? mFirstActor->actorId().value() : 0)
                    << ",\"actor_entity_id\":" << (mFirstActor ? mFirstActor->entityId().value() : 0)
                    << ",\"actor_prototype_id\":" << (mFirstActor ? mFirstActor->prototypeId().value() : 0)
                    << ",\"actor_first_revision\":" << (mFirstActor ? mFirstActor->entityRevision().value() : 0)
                    << ",\"actor_last_revision\":" << (mLastActor ? mLastActor->entityRevision().value() : 0)
                    << ",\"actor_stable\":" << (mActorStable ? "true" : "false")
                    << ",\"actor_moved\":" << (mActorMoved ? "true" : "false")
                    << ",\"actor_saw_leave\":" << (mActorSawLeave ? "true" : "false")
                    << ",\"actor_saw_return\":" << (mActorSawReturn ? "true" : "false")
                    << ",\"resync_completed\":" << (mResyncDone ? "true" : "false")
                    << ",\"actor_after_resync\":" << (mActorAppliedAfterResync ? "true" : "false")
                    << ",\"weather_presentations\":" << mWeatherPresentations
                    << ",\"weather_duplicate_presentations\":" << mWeatherDuplicates
                    << ",\"weather_regions\":" << mLastWeather.size()
                    << ",\"weather_transition\":" << (mSawWeatherTransition ? "true" : "false")
                    << ",\"weather_completion\":" << (mSawWeatherCompletion ? "true" : "false")
                    << ",\"weather_resumed_converged\":" << (mWeatherConvergedAfterResume ? "true" : "false")
                    << ",\"slow_peer_stalled\":" << (mSlowPeerStalled ? "true" : "false")
                    << ",\"slow_peer_recovered\":" << (mSlowPeerRecovered ? "true" : "false")
                    << ",\"world_time_presentations\":" << mWorldTimePresentations
                    << ",\"world_time_duplicate_presentations\":" << mWorldTimeDuplicates
                    << ",\"wait_rest_submitted\":" << (mWaitRestSubmitted ? "true" : "false")
                    << ",\"wait_rest_applied\":" << (mWaitRestApplied ? "true" : "false")
                    << ",\"world_time_resumed_converged\":" << (mWorldTimeConvergedAfterResume ? "true" : "false")
                    << ",\"security_submitted\":" << (mSecuritySubmitted ? "true" : "false")
                    << ",\"security_unlocked\":" << (mSecurityUnlocked ? "true" : "false")
                    << ",\"security_disarmed\":" << (mSecurityDisarmed ? "true" : "false")
                    << ",\"security_resumed_converged\":"
                    << (mSecurityObjectAfterResume && mSecurityInventoryAfterResume && mSecurityCombatAfterResume
                               ? "true"
                               : "false")
                    << ",\"security_initial_tool_condition\":" << mInitialSecurityToolCondition.value_or(0)
                    << ",\"security_tool_condition\":" << mSecurityToolCondition.value_or(0)
                    << ",\"security_initial_progress\":" << mInitialSecurityProgress.value_or(0.f)
                    << ",\"security_progress\":" << mSecurityProgress.value_or(0.f)
                    << ",\"magic_submitted\":" << (mMagicSubmitted ? "true" : "false")
                    << ",\"magic_event_presented\":" << (mMagicEventPresented ? "true" : "false")
                    << ",\"magic_resumed_converged\":"
                    << (mMagicInventoryAfterResume && mMagicCombatAfterResume ? "true" : "false")
                    << ",\"magic_initial_charge\":" << mInitialMagicCharge.value_or(0)
                    << ",\"magic_charge\":" << mMagicCharge.value_or(0)
                    << ",\"magic_initial_target_fatigue\":" << mInitialMagicTargetFatigue.value_or(0.f)
                    << ",\"magic_target_fatigue\":" << mMagicTargetFatigue.value_or(0.f)
                    << ",\"magic_minimum_target_fatigue\":" << mMinimumMagicTargetFatigue.value_or(0.f)
                    << ",\"magic_initial_enchant_progress\":" << mInitialEnchantProgress.value_or(0.f)
                    << ",\"magic_enchant_progress\":" << mEnchantProgress.value_or(0.f)
                    << ",\"magic_effect_started\":" << (mMagicEffectStarted ? "true" : "false")
                    << ",\"magic_effect_updated\":" << (mMagicEffectUpdated ? "true" : "false")
                    << ",\"magic_effect_ended\":" << (mMagicEffectEnded ? "true" : "false")
                    << ",\"magic_effect_active_after_resume\":"
                    << (mMagicEffectActiveAfterResume ? "true" : "false")
                    << ",\"magic_applied_delta\":" << mMagicAppliedDelta << "}\n";
            mOutput.flush();
            ++mEvidenceEvents;
        }
        try
        {
            MWBase::Environment::get().getStateManager()->requestQuit();
        }
        catch (...)
        {
        }
    }
}
