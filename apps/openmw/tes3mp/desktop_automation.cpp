#include "desktop_automation.hpp"

#include "engine_coordinator.hpp"

#include "../mwbase/environment.hpp"
#include "../mwbase/statemanager.hpp"
#include "../mwbase/world.hpp"

#include <components/debug/debuglog.hpp>

#include <iomanip>
#include <ranges>
#include <osgDB/WriteFile>

namespace TES3MP::OpenMWAdapter
{
    namespace
    {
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
        return std::nullopt;
    }

    DesktopAutomation::DesktopAutomation(DesktopAutomationRole role, const std::filesystem::path& output,
        ContentManifest contentManifest, DesktopPresentation& presentation, ConnectionStatusProvider& status)
        : mRole(role)
        , mOutput(output, std::ios::out | std::ios::trunc)
        , mPresentation(presentation)
        , mStatus(status)
        , mTraversalControl(output.string() + ".control")
    {
        (void)contentManifest;
        if (mOutput)
        {
            mOutput << "{\"event\":\"phase8_desktop_started\",\"role\":\"" << roleName() << "\"}\n";
            mOutput.flush();
            ++mEvidenceEvents;
        }
    }

    std::optional<LocomotionIntent> DesktopAutomation::samplePlayerControls() noexcept
    {
        return mDesktopInput ? mDesktopInput->samplePlayerControls() : std::nullopt;
    }

    std::optional<ObjectInteractionCapture> DesktopAutomation::captureObjectInteraction() noexcept
    {
        return mDesktopInput ? mDesktopInput->captureObjectInteraction() : std::nullopt;
    }

    std::optional<MeleeAttackCapture> DesktopAutomation::captureMeleeAttack() noexcept
    {
        return mDesktopInput ? mDesktopInput->captureMeleeAttack() : std::nullopt;
    }

    std::optional<MagicUseCapture> DesktopAutomation::captureMagicUse() noexcept
    {
        return mDesktopInput ? mDesktopInput->captureMagicUse() : std::nullopt;
    }

    ProviderResult DesktopAutomation::setPlayerAppearances(
        bool characterBodies, std::span<const PublicPlayerAppearance> appearances) noexcept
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
        mSelfCell = self->transform().cell();
        mTraversalPeer.reset();
        if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
        {
            const auto& position = self->transform().position();
            const auto correction = mPresentation.playerPhysicsCorrection();
            mOutput << "{\"event\":\"native_player_sample\",\"self\":" << self->playerId().value()
                    << ",\"received_ns\":" << receivedAt.nanoseconds()
                    << ",\"tick\":" << self->serverTick().value()
                    << ",\"revision\":" << snapshot.header().canonicalRevision().value()
                    << ",\"cell\":" << (self->transform().cell().asInterior()
                                           ? self->transform().cell().asInterior()->cellSpace().value()
                                           : 0)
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
                if (comma)
                    mOutput << ',';
                comma = true;
                const auto& p = entry.transform().position();
                mOutput << "{\"id\":" << entry.playerId().value()
                        << ",\"cell\":" << (entry.transform().cell().asInterior()
                                               ? entry.transform().cell().asInterior()->cellSpace().value()
                                               : 0)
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
        if (std::ranges::any_of(observedPlayers, [&](const ObservedPlayer& observed) {
                return observed.playerId != snapshot.header().targetPlayerId()
                    || observed.entityId != snapshot.header().targetEntityId();
            }))
            mSawPeer = true;
        return ProviderResult::Accepted;
    }

    ProviderResult DesktopAutomation::advance(MonotonicInstant now) noexcept
    {
        mNow = now;
        const auto applied = mPresentation.advance(now);
        if (applied != ProviderResult::Accepted)
            return applied;
        if (mOutput && mPresentationFrames < 36'000)
        {
            const auto poses = mPresentation.actorPoseEvidence();
            const auto bodies = mPresentation.renderedPlayerAppearances();
            if (mEvidenceEvents < MaximumEvidenceEvents
                && (!mRenderedPlayerAppearances || *mRenderedPlayerAppearances != bodies))
            {
                mOutput << "{\"event\":\"player_appearance_sample\",\"time_ns\":" << now.nanoseconds() << ",\"bodies\":[";
                bool firstBody = true;
                for (const auto& body : bodies)
                {
                    if (!firstBody)
                        mOutput << ',';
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
                    if (!first)
                        mOutput << ',';
                    first = false;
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
            const auto projectiles = mPresentation.projectilePoseEvidence();
            if (!projectiles.empty())
            {
                mOutput << "{\"event\":\"projectile_presentation_frame\",\"time_ns\":" << now.nanoseconds()
                        << ",\"projectiles\":[";
                bool first = true;
                for (const auto& rendered : projectiles)
                {
                    if (!first)
                        mOutput << ',';
                    first = false;
                    const auto& p = rendered.pose;
                    mOutput << "{\"kind\":" << unsigned(p.casterKind) << ",\"caster\":" << p.caster
                            << ",\"life\":" << p.casterLife << ",\"command\":" << p.command
                            << ",\"terminal\":" << unsigned(p.terminal)
                            << ",\"tick\":" << rendered.tick << ",\"position\":["
                            << p.position[0] << ',' << p.position[1] << ',' << p.position[2] << "]}";
                }
                mOutput << "]}\n";
            }
            const auto magic = mPresentation.magicProjectilePoseEvidence();
            if (!magic.empty())
            {
                mOutput << "{\"event\":\"magic_projectile_presentation_frame\",\"time_ns\":"
                        << now.nanoseconds() << ",\"projectiles\":[";
                bool first = true;
                for (const auto& rendered : magic)
                {
                    if (!first)
                        mOutput << ',';
                    first = false;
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
                if (!mMagicBoltScreenshotTaken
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
                    catch (...)
                    {
                        return ProviderResult::PresentationFailed;
                    }
                }
            }
        }
        if (mOutput && mEvidenceEvents < MaximumEvidenceEvents
            && now.nanoseconds() - mLastNativePoseEvidence >= 33'333'333)
        {
            mLastNativePoseEvidence = now.nanoseconds();
            try
            {
                for (const auto& actor : mPresentation.nativeActorPresentation())
                {
                    mOutput << "{\"event\":\"native_actor_pose\",\"time_ns\":" << now.nanoseconds()
                            << ",\"placement\":" << actor.placement << ",\"tick\":" << actor.tick
                            << ",\"x\":" << actor.position[0] << ",\"y\":" << actor.position[1]
                            << ",\"z\":" << actor.position[2] << "}\n";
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
            catch (...)
            {
                return ProviderResult::PresentationFailed;
            }
        }
        if (mFinished)
            return ProviderResult::Accepted;
        try
        {
            advanceNativeTraversal(now);
        }
        catch (const std::exception& error)
        {
            Log(Debug::Error) << "Native desktop evidence failed: " << error.what();
            finish(false);
        }
        return ProviderResult::Accepted;
    }

    ProviderResult DesktopAutomation::applyInventory(const ReliablePlayerInventoryBaseline& player,
        std::span<const ReliableContainerInventoryBaseline> containers, const ReliableGroundItemBaseline& groundItems,
        const LatestWinsEquipmentSnapshot& equipment, MonotonicInstant receivedAt) noexcept
    {
        const auto applied = mPresentation.applyInventory(player, containers, groundItems, equipment, receivedAt);
        if (applied != ProviderResult::Accepted)
            return applied;
        if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
            for (const auto& actor : equipment.motions)
            {
                mOutput << "{\"event\":\"native_actor_sample\",\"time_ns\":" << receivedAt.nanoseconds()
                        << ",\"placement\":" << actor.placement << ",\"tick\":" << actor.tick
                        << ",\"x\":" << actor.position[0] << ",\"y\":" << actor.position[1]
                        << ",\"z\":" << actor.position[2] << "}\n";
                ++mEvidenceEvents;
            }
        const auto previousPlayerCount = mNativePlayerCount;
        const auto previousContainerCount = mNativeContainerCount;
        const auto previousContainerContact = mNativeContainerContact;
        const auto previousInventoryRevision = mNativeRevision;
        mTraversalGround = groundItems;
        mTraversalContainers.assign(containers.begin(), containers.end());
        mNativeContainerCount.reset();
        mNativeContainerId.reset();
        mNativeContainerStacks.clear();
        mNativeContainerLock = 0;
        mNativeContainerContact = 1;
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
        if (mNativePlayerCount != previousPlayerCount || mNativeContainerCount != previousContainerCount
            || mNativeContainerContact != previousContainerContact || mNativeRevision != previousInventoryRevision)
            writeNativeInventory("traversal_inventory");
        return applied;
    }

    ProviderResult DesktopAutomation::applyCombat(const LatestWinsCombatSnapshot& snapshot,
        std::span<const ReliableCombatEventBatch> events, MonotonicInstant receivedAt) noexcept
    {
        const auto applied = mPresentation.applyCombat(snapshot, events, receivedAt);
        if (applied != ProviderResult::Accepted)
            return applied;
        if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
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
                if (!first)
                    mOutput << ',';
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
                if (!first)
                    mOutput << ',';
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
                if (pose.kind != 1)
                    continue;
                if (!first)
                    mOutput << ',';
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
                if (!first)
                    mOutput << ',';
                first = false;
                mOutput << "{\"kind\":" << unsigned(p.casterKind) << ",\"caster\":" << p.caster
                        << ",\"life\":" << p.casterLife << ",\"command\":" << p.command
                        << ",\"release\":" << p.releaseTick << ",\"terminal\":" << unsigned(p.terminal)
                        << ",\"position\":[" << p.position[0] << ',' << p.position[1] << ',' << p.position[2] << "]}";
            }
            mOutput << "],\"magic_flights\":[";
            first = true;
            for (const auto& p : snapshot.magicProjectiles())
            {
                if (!first)
                    mOutput << ',';
                first = false;
                mOutput << "{\"kind\":" << unsigned(p.casterKind) << ",\"caster\":" << p.caster
                        << ",\"life\":" << p.casterLife << ",\"command\":" << p.command
                        << ",\"position\":[" << p.position[0] << ',' << p.position[1] << ',' << p.position[2] << "]}";
            }
            mOutput << "],\"visibility\":[";
            first = true;
            for (const auto& pose : snapshot.presentation())
            {
                if (!first)
                    mOutput << ',';
                first = false;
                mOutput << "{\"kind\":" << unsigned(pose.kind) << ",\"id\":" << pose.id
                        << ",\"telekinesis\":" << pose.telekinesis << ",\"effects\":[";
                for (size_t i = 0; i < pose.visibility.size(); ++i)
                {
                    if (i)
                        mOutput << ',';
                    mOutput << pose.visibility[i];
                }
                mOutput << "]}";
            }
            mOutput << "],\"movement\":[";
            first = true;
            for (const auto& pose : snapshot.presentation())
            {
                if (!first)
                    mOutput << ',';
                first = false;
                mOutput << "{\"kind\":" << unsigned(pose.kind) << ",\"id\":" << pose.id
                        << ",\"owned\":" << (pose.movementOwned ? "true" : "false") << ",\"effects\":[";
                for (size_t i = 0; i < pose.movement.size(); ++i)
                {
                    if (i)
                        mOutput << ',';
                    mOutput << pose.movement[i];
                }
                mOutput << "]}";
            }
            mOutput << "],\"visual_loops\":[";
            first = true;
            for (const auto& pose : snapshot.presentation())
                if (!pose.visualEffects.empty())
                {
                    if (!first)
                        mOutput << ',';
                    first = false;
                    mOutput << "{\"kind\":" << unsigned(pose.kind) << ",\"id\":" << pose.id
                            << ",\"life\":" << pose.life << ",\"effects\":[";
                    for (size_t i = 0; i < pose.visualEffects.size(); ++i)
                    {
                        if (i)
                            mOutput << ',';
                        mOutput << pose.visualEffects[i];
                    }
                    mOutput << "]}";
                }
            mOutput << "],\"swings\":[";
            first = true;
            for (const auto& swing : snapshot.swings())
            {
                if (!first)
                    mOutput << ',';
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
                    if (!first)
                        mOutput << ',';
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
                    if (!first)
                        mOutput << ',';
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
                    if (!first)
                        mOutput << ',';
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
                        if (!first)
                            mOutput << ',';
                        first = false;
                        mOutput << "{\"kind\":" << unsigned(cue.casterKind) << ",\"caster\":" << cue.caster
                                << ",\"life\":" << cue.casterLife << ",\"command\":" << cue.command << '}';
                    }
            mOutput << "],\"magic_impacts\":[";
            first = true;
            for (const auto& batch : events)
                for (const auto& cue : batch.magicImpactCues())
                {
                    if (cue.range == 3 || cue.presentation != 0)
                        continue;
                    if (!first)
                        mOutput << ',';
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
                    if (!cue.presentation)
                        continue;
                    if (!first)
                        mOutput << ',';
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
        return applied;
    }

    ProviderResult DesktopAutomation::applyWeather(
        std::span<const WeatherRegionSnapshot> regions, ServerTick serverTick, MonotonicInstant receivedAt) noexcept
    {
        const auto applied = mPresentation.applyWeather(regions, serverTick, receivedAt);
        if (applied != ProviderResult::Accepted)
            return applied;
        if (!mLastWeatherTick || *mLastWeatherTick != serverTick || !std::ranges::equal(mLastWeather, regions))
            writeWeatherSample(regions, serverTick);
        mLastWeather.assign(regions.begin(), regions.end());
        mLastWeatherTick = serverTick;
        return ProviderResult::Accepted;
    }

    ProviderResult DesktopAutomation::applyPersonalDialogue(
        const ReliablePersonalDialogue& view, MonotonicInstant now) noexcept
    {
        const auto result = mPresentation.applyPersonalDialogue(view, now);
        if (result != ProviderResult::Accepted)
            return result;
        if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
        {
            const auto json = [&](std::string_view text) {
                mOutput << '"';
                for (unsigned char c : text)
                    if (c < 32)
                        mOutput << "\\u00" << std::hex << std::setw(2) << std::setfill('0') << unsigned(c) << std::dec;
                    else
                    {
                        if (c == '"' || c == '\\')
                            mOutput << '\\';
                        mOutput << char(c);
                    }
                mOutput << '"';
            };
            mOutput << "{\"event\":\"personal_dialogue_presented\",\"session\":" << view.targetSessionId.value()
                    << ",\"generation\":" << view.targetSessionGeneration.value() << ",\"tick\":" << view.serverTick.value()
                    << ",\"revision\":" << view.revision << ",\"story\":" << view.story << ",\"speaker\":" << view.speaker
                    << ",\"life\":" << view.life << ",\"command\":" << view.command << ",\"topic\":";
            json(view.topic);
            mOutput << ",\"response\":";
            json(view.response);
            mOutput << ",\"choices\":[";
            for (size_t i = 0; i < view.choices.size(); ++i)
            {
                if (i)
                    mOutput << ',';
                mOutput << "{\"id\":" << view.choices[i].id << ",\"text\":";
                json(view.choices[i].text);
                mOutput << '}';
            }
            mOutput << "],\"quests\":[";
            for (size_t i = 0; i < view.quests.size(); ++i)
            {
                if (i)
                    mOutput << ',';
                mOutput << "{\"topic\":";
                json(view.quests[i].topic);
                mOutput << ",\"index\":" << view.quests[i].index
                        << ",\"finished\":" << (view.quests[i].finished ? "true" : "false") << '}';
            }
            mOutput << "],\"journal_entries\":[";
            for (size_t i = 0; i < view.entries.size(); ++i)
            {
                if (i)
                    mOutput << ',';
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
            for (size_t i = 0; i < view.topics.size(); ++i)
            {
                if (i)
                    mOutput << ',';
                json(view.topics[i]);
            }
            mOutput << "],\"messages\":[";
            for (size_t i = 0; i < view.messages.size(); ++i)
            {
                if (i)
                    mOutput << ',';
                json(view.messages[i]);
            }
            mOutput << "],\"encounter\":";
            if (view.encounter)
            {
                const auto& e = *view.encounter;
                mOutput << "{\"reference\":" << e.reference << ",\"life\":" << e.life
                        << ",\"wait_since\":" << e.waitSince << ",\"respawn_tick\":" << e.respawnTick
                        << ",\"reserved_life\":" << e.reservedLife << ",\"source_name\":";
                json(e.sourceName);
                mOutput << '}';
            }
            else
                mOutput << "null";
            mOutput << "}\n";
            mOutput.flush();
            ++mEvidenceEvents;
        }
        return result;
    }

    ProviderResult DesktopAutomation::applyAmbient(const ReliableAmbientBatch& batch, MonotonicInstant now) noexcept
    {
        const auto result = mPresentation.applyAmbient(batch, now);
        if (result != ProviderResult::Accepted)
            return result;
        if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
        {
            const auto json = [&](std::string_view text) {
                mOutput << '"';
                for (unsigned char c : text)
                    if (c < 32)
                        mOutput << "\\u00" << std::hex << std::setw(2) << std::setfill('0') << unsigned(c) << std::dec;
                    else
                    {
                        if (c == '"' || c == '\\')
                            mOutput << '\\';
                        mOutput << char(c);
                    }
                mOutput << '"';
            };
            mOutput << "{\"event\":\"ambient_presented\",\"session\":" << batch.targetSessionId.value()
                    << ",\"generation\":" << batch.targetSessionGeneration.value() << ",\"tick\":" << batch.serverTick.value()
                    << ",\"revision\":" << batch.canonicalRevision.value() << ",\"invocation\":" << batch.invocation
                    << ",\"script\":";
            json(batch.script);
            mOutput << ",\"messages\":[";
            for (size_t i = 0; i < batch.messages.size(); ++i)
            {
                if (i)
                    mOutput << ',';
                json(batch.messages[i]);
            }
            mOutput << "]}\n";
            mOutput.flush();
            ++mEvidenceEvents;
        }
        return ProviderResult::Accepted;
    }

    ProviderResult DesktopAutomation::applyWorldTime(
        const ReliableWorldTimeState& state, MonotonicInstant receivedAt) noexcept
    {
        const auto applied = mPresentation.applyWorldTime(state, receivedAt);
        if (applied != ProviderResult::Accepted)
            return applied;
        if (!mLastWorldTime || *mLastWorldTime != state)
            writeWaitRestSample(state);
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
    }

    void DesktopAutomation::report(ConnectionStatus status) noexcept
    {
        writeStatus(status);
        if (status == ConnectionStatus::Resumed)
        {
            ++mResumes;
            mNextDisconnect.reset();
        }
        else if (status != ConnectionStatus::Reconnecting)
            finish(false);
        mStatus.report(status);
    }

    bool DesktopAutomation::disconnectRequested() noexcept
    {
        constexpr unsigned MaximumResumes = 8u;
        if (!mReadyToDisconnect || !mNow || !mNextDisconnect || *mNow < *mNextDisconnect || mResumes >= MaximumResumes)
            return false;
        mReadyToDisconnect = false;
        mNextDisconnect.reset();
        return true;
    }

    std::uint64_t DesktopAutomation::reconnectDelayNanoseconds() noexcept
    {
        return mTraversalReconnectDelay;
    }

    std::optional<ResyncReason> DesktopAutomation::resyncRequested() noexcept
    {
        return std::nullopt;
    }

    void DesktopAutomation::resyncCompleted() noexcept {}

    const char* DesktopAutomation::roleName() const noexcept
    {
        switch (mRole)
        {
            case DesktopAutomationRole::NativeTraversal:
                return "native-traversal";
        }
        return "unknown";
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
                    << ",\"player_id\":" << (mPlayerId ? mPlayerId->value() : 0)
                    << ",\"player_entity_id\":" << (mPlayerEntityId ? mPlayerEntityId->value() : 0)
                    << ",\"player_identity_stable\":" << (mPlayerIdentityStable ? "true" : "false") << "}\n";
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
