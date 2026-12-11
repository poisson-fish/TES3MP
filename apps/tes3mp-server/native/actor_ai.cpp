#include "actor_ai.hpp"

#include <apps/openmw/mwworld/esmstore.hpp>
#include <components/esm3/loadcrea.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/misc/rng.hpp>
#include <components/misc/strings/algorithm.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>

namespace TES3MP::Native
{
    namespace
    {
        float wrapAngleRad(float angle) noexcept
        {
            constexpr float pi = std::numbers::pi_v<float>;
            constexpr float twoPi = 2.f * pi;
            while (angle > pi)
                angle -= twoPi;
            while (angle < -pi)
                angle += twoPi;
            return angle;
        }
    }

    PerPlayerAiState* ActorAiState::findPlayer(uint64_t playerId) noexcept
    {
        const auto it = std::ranges::find(players, playerId, &PerPlayerAiState::player);
        return it == players.end() ? nullptr : &*it;
    }

    const PerPlayerAiState* ActorAiState::findPlayer(uint64_t playerId) const noexcept
    {
        const auto it = std::ranges::find(players, playerId, &PerPlayerAiState::player);
        return it == players.end() ? nullptr : &*it;
    }

    PerPlayerAiState& ActorAiState::ensurePlayer(uint64_t playerId)
    {
        if (auto* existing = findPlayer(playerId))
            return *existing;
        if (players.size() >= MaximumActorAiPerPlayer)
        {
            // Evict the oldest benign entry without active crime/pursuit/hostility.
            const auto evict = std::ranges::find_if(players, [](const PerPlayerAiState& e) {
                return !e.pursuing && !e.alarmed && !e.attackedBy && e.fightBoost == 0 && e.dispositionDelta == 0;
            });
            if (evict != players.end())
                players.erase(evict);
            else
                players.erase(players.begin());
        }
        const auto pos = std::lower_bound(players.begin(), players.end(), playerId,
            [](const PerPlayerAiState& e, uint64_t id) { return e.player < id; });
        return *players.insert(pos, PerPlayerAiState{ .player = playerId });
    }

    void ActorAiState::erasePlayer(uint64_t playerId) noexcept
    {
        std::erase_if(players, [playerId](const PerPlayerAiState& e) { return e.player == playerId; });
    }

    bool ActorAiState::isHostileToActor(uint64_t otherPlacement) const noexcept
    {
        return std::ranges::find(hostileActors, otherPlacement) != hostileActors.end();
    }

    void ActorAiState::addHostileActor(uint64_t otherPlacement)
    {
        if (!otherPlacement || otherPlacement == placement || isHostileToActor(otherPlacement))
            return;
        if (hostileActors.size() >= MaximumActorHostilePeers)
            hostileActors.erase(hostileActors.begin());
        const auto pos = std::lower_bound(hostileActors.begin(), hostileActors.end(), otherPlacement);
        hostileActors.insert(pos, otherPlacement);
    }

    void ActorAiState::removeHostileActor(uint64_t otherPlacement) noexcept
    {
        std::erase(hostileActors, otherPlacement);
    }

    void ActorAiState::pushPackage(AiPackageEntry entry)
    {
        if (packages.size() >= MaximumActorAiPackages)
            packages.erase(packages.begin());
        packages.push_back(std::move(entry));
    }

    void ActorAiState::clearPackagesOfKind(AiPackageKind kind) noexcept
    {
        std::erase_if(packages, [kind](const AiPackageEntry& p) { return p.kind == kind; });
    }

    const AiPackageEntry* ActorAiState::topPackage() const noexcept
    {
        return packages.empty() ? nullptr : &packages.back();
    }

    AiPackageEntry* ActorAiState::topPackage() noexcept
    {
        return packages.empty() ? nullptr : &packages.back();
    }

    bool isGuardRecord(const ESM::NPC* npc) noexcept
    {
        return npc && npc->mClass == ESM::RefId::stringRefId("guard");
    }

    bool isGuardRef(const MWWorld::ESMStore& store, ESM::RefId base) noexcept
    {
        return isGuardRecord(store.get<ESM::NPC>().search(base));
    }

    void seedActorAiFromRecord(ActorAiState& state, uint64_t placement, const MWWorld::ESMStore& store,
        ESM::RefId base, std::span<const ESM::AIPackage> authoredPackages)
    {
        state.placement = placement;
        if (!state.settingsInitialized)
        {
            if (const auto* npc = store.get<ESM::NPC>().search(base))
            {
                state.hello = std::clamp(int32_t(npc->mAiData.mHello), 0, 100);
                state.fight = std::clamp(int32_t(npc->mAiData.mFight), 0, 100);
                state.flee = std::clamp(int32_t(npc->mAiData.mFlee), 0, 100);
                state.alarm = std::clamp(int32_t(npc->mAiData.mAlarm), 0, 100);
            }
            else if (const auto* crea = store.get<ESM::Creature>().search(base))
            {
                state.hello = std::clamp(int32_t(crea->mAiData.mHello), 0, 100);
                state.fight = std::clamp(int32_t(crea->mAiData.mFight), 0, 100);
                state.flee = std::clamp(int32_t(crea->mAiData.mFlee), 0, 100);
                state.alarm = std::clamp(int32_t(crea->mAiData.mAlarm), 0, 100);
            }
            state.settingsInitialized = true;
        }
        if (!state.authoredSeeded && !authoredPackages.empty())
        {
            // Seed authored Follow/Escort/Activate packages that ActorScene's wander/travel routine delegates up.
            for (const auto& pkg : authoredPackages)
            {
                if (state.packages.size() >= MaximumActorAiPackages)
                    break;
                if (pkg.mType == ESM::AI_Follow)
                {
                    AiPackageEntry entry;
                    entry.kind = AiPackageKind::Follow;
                    entry.targetRecord = ESM::RefId::stringRefId(pkg.mTarget.mId.toString());
                    entry.destination = { pkg.mTarget.mX, pkg.mTarget.mY, pkg.mTarget.mZ };
                    entry.durationHours = float(pkg.mTarget.mDuration);
                    entry.repeat = pkg.mTarget.mShouldRepeat != 0;
                    if (!pkg.mCellName.empty())
                        entry.destCell = ESM::RefId::stringRefId(pkg.mCellName);
                    state.packages.push_back(std::move(entry));
                }
                else if (pkg.mType == ESM::AI_Escort)
                {
                    AiPackageEntry entry;
                    entry.kind = AiPackageKind::Escort;
                    entry.targetRecord = ESM::RefId::stringRefId(pkg.mTarget.mId.toString());
                    entry.destination = { pkg.mTarget.mX, pkg.mTarget.mY, pkg.mTarget.mZ };
                    entry.durationHours = float(pkg.mTarget.mDuration);
                    entry.repeat = pkg.mTarget.mShouldRepeat != 0;
                    if (!pkg.mCellName.empty())
                        entry.destCell = ESM::RefId::stringRefId(pkg.mCellName);
                    state.packages.push_back(std::move(entry));
                }
                else if (pkg.mType == ESM::AI_Activate)
                {
                    AiPackageEntry entry;
                    entry.kind = AiPackageKind::Activate;
                    entry.targetRecord = ESM::RefId::stringRefId(pkg.mActivate.mName.toString());
                    entry.repeat = pkg.mActivate.mShouldRepeat != 0;
                    state.packages.push_back(std::move(entry));
                }
            }
            state.authoredSeeded = true;
        }
    }

    int32_t effectiveFight(const ActorAiState& state, uint64_t playerId) noexcept
    {
        int32_t value = state.fight;
        if (const auto* pp = state.findPlayer(playerId))
            value += pp->fightBoost;
        return std::clamp(value, 0, 100);
    }

    int32_t effectiveFlee(const ActorAiState& state) noexcept
    {
        return std::clamp(state.flee, 0, 100);
    }

    int32_t effectiveHello(const ActorAiState& state) noexcept
    {
        return std::clamp(state.hello, 0, 100);
    }

    int32_t effectiveAlarm(const ActorAiState& state) noexcept
    {
        return std::clamp(state.alarm, 0, 100);
    }

    bool checkCachedAwareness(PerPlayerAiState& pp, int detectChance, uint64_t tick, uint32_t& rngSeed) noexcept
    {
        if (detectChance >= 100)
            return true;
        if (detectChance <= 0)
            return false;
        if (pp.awarenessRoll < 0 || tick >= pp.awarenessUntilTick)
        {
            Misc::Rng::Generator rng{ rngSeed ? rngSeed : 1u };
            pp.awarenessRoll = Misc::Rng::roll0to99(rng);
            rngSeed = static_cast<uint32_t>(std::stoul(Misc::Rng::serialize(rng)));
            pp.awarenessUntilTick = tick + AwarenessCacheTicks;
        }
        return pp.awarenessRoll < detectChance;
    }

    void computeHeadTracking(const std::array<float, 3>& actorPos, float actorYaw,
        const std::array<float, 3>& targetPos, bool& tracking, float& headYaw, float& headPitch) noexcept
    {
        const float dx = targetPos[0] - actorPos[0];
        const float dy = targetPos[1] - actorPos[1];
        const float dz = targetPos[2] - actorPos[2];
        const float horizSq = dx * dx + dy * dy;
        if (horizSq < 1e-4f || horizSq > 600.f * 600.f)
        {
            tracking = false;
            headYaw = 0.f;
            headPitch = 0.f;
            return;
        }
        const float targetYaw = std::atan2(dx, dy);
        const float relYaw = wrapAngleRad(targetYaw - actorYaw);
        constexpr float maxYaw = 75.f * std::numbers::pi_v<float> / 180.f;
        constexpr float maxPitch = 45.f * std::numbers::pi_v<float> / 180.f;
        if (std::abs(relYaw) > maxYaw)
        {
            tracking = false;
            headYaw = 0.f;
            headPitch = 0.f;
            return;
        }
        const float horiz = std::sqrt(horizSq);
        tracking = true;
        headYaw = std::clamp(relYaw, -maxYaw, maxYaw);
        headPitch = std::clamp(std::atan2(dz, horiz), -maxPitch, maxPitch);
    }

    std::optional<std::array<float, 2>> computeCrowdAvoidance(uint64_t selfId, const std::array<float, 3>& selfPos,
        float selfYaw, std::span<const std::tuple<uint64_t, std::array<float, 3>, float>> peers) noexcept
    {
        float worldPushX = 0.f;
        float worldPushY = 0.f;
        bool any = false;
        for (const auto& [peerId, peerPos, peerRadius] : peers)
        {
            if (peerId == selfId)
                continue;
            const float dx = selfPos[0] - peerPos[0];
            const float dy = selfPos[1] - peerPos[1];
            const float dz = selfPos[2] - peerPos[2];
            if (std::abs(dz) > 120.f)
                continue;
            const float minSep = std::max(48.f, peerRadius * 2.4f);
            const float distSq = dx * dx + dy * dy;
            if (distSq <= 1e-3f || distSq >= minSep * minSep)
                continue;
            const float dist = std::sqrt(distSq);
            const float weight = (minSep - dist) / minSep;
            worldPushX += (dx / dist) * weight;
            worldPushY += (dy / dist) * weight;
            any = true;
        }
        if (!any)
            return std::nullopt;
        // Rotate world push into actor local XY (forward = (sin(yaw), cos(yaw)), right = (cos(yaw), -sin(yaw))).
        const float s = std::sin(selfYaw);
        const float c = std::cos(selfYaw);
        const float localRight = worldPushX * c - worldPushY * s;
        const float localFwd = worldPushX * s + worldPushY * c;
        const float len = std::hypot(localRight, localFwd);
        if (len <= 1e-3f)
            return std::nullopt;
        const float scale = std::min(0.65f, len);
        return std::array<float, 2>{ (localRight / len) * scale, (localFwd / len) * scale };
    }

    std::optional<std::array<float, 3>> computeCombatTacticalDestination(const std::array<float, 3>& selfPos,
        const std::array<float, 3>& targetPos, bool rangedWeapon, uint8_t moveMode, float desiredRange) noexcept
    {
        const float dx = targetPos[0] - selfPos[0];
        const float dy = targetPos[1] - selfPos[1];
        const float dist = std::hypot(dx, dy);
        if (dist <= 1e-3f)
            return std::nullopt;
        const float dirX = dx / dist;
        const float dirY = dy / dist;
        if (rangedWeapon && moveMode == 3 && dist < desiredRange)
        {
            // Ranged backup: step away from target by ~160 units.
            return std::array<float, 3>{ selfPos[0] - dirX * 160.f, selfPos[1] - dirY * 160.f, selfPos[2] };
        }
        if (!rangedWeapon && (moveMode == 1 || moveMode == 2) && dist < desiredRange * 1.4f)
        {
            // Melee sidestep orbits inside melee reach instead of retreating out of contact.
            const float sign = (moveMode == 1) ? 1.f : -1.f;
            const float perpX = -dirY * sign;
            const float perpY = dirX * sign;
            const float orbitRadius = std::min(dist, std::max(44.f, desiredRange * 0.55f));
            return std::array<float, 3>{
                targetPos[0] - dirX * (orbitRadius * 0.9f) + perpX * (orbitRadius * 0.45f),
                targetPos[1] - dirY * (orbitRadius * 0.9f) + perpY * (orbitRadius * 0.45f),
                targetPos[2]
            };
        }
        return std::nullopt;
    }

    void fastForwardActorAi(ActorAiState& state, float elapsedHours) noexcept
    {
        if (!std::isfinite(elapsedHours) || elapsedHours <= 0.f)
            return;
        for (auto it = state.packages.begin(); it != state.packages.end();)
        {
            if (it->durationHours > 0.f)
            {
                it->elapsedHours += elapsedHours;
                if (it->elapsedHours >= it->durationHours)
                {
                    if (it->repeat)
                        it->elapsedHours = std::fmod(it->elapsedHours, it->durationHours);
                    else
                    {
                        it = state.packages.erase(it);
                        continue;
                    }
                }
            }
            ++it;
        }
        state.greetingState = 0;
        state.greetingPlayer = 0;
        state.greetingUntilTick = 0;
        for (auto& pp : state.players)
        {
            pp.greeted = false;
            pp.awarenessRoll = -1;
            pp.awarenessUntilTick = 0;
        }
    }

    std::optional<SelectedVoiceLine> selectActorVoiceLine(const ESM::NPC* npc,
        std::span<const ESM::Dialogue> voiceDialogues, std::string_view topicName, int disposition,
        uint32_t& rngSeed)
    {
        if (!npc)
            return std::nullopt;
        const auto topicIt = std::ranges::find_if(voiceDialogues, [&](const ESM::Dialogue& d) {
            return d.mType == ESM::Dialogue::Voice && Misc::StringUtils::ciEqual(d.mStringId, topicName);
        });
        if (topicIt == voiceDialogues.end())
            return std::nullopt;
        const bool isFemale = (npc->mFlags & ESM::NPC::Female) != 0;
        std::vector<const ESM::DialInfo*> matches;
        for (const auto& info : topicIt->mInfo)
        {
            if (info.mSound.empty() && info.mResponse.empty())
                continue;
            if (!info.mActor.empty() && info.mActor != npc->mId)
                continue;
            if (!info.mRace.empty() && info.mRace != npc->mRace)
                continue;
            if (!info.mClass.empty() && info.mClass != npc->mClass)
                continue;
            if (!info.mFaction.empty() && info.mFaction != npc->mFaction)
                continue;
            if (info.mData.mGender == ESM::DialInfo::Male && isFemale)
                continue;
            if (info.mData.mGender == ESM::DialInfo::Female && !isFemale)
                continue;
            if (info.mData.mDisposition > 0 && disposition < info.mData.mDisposition)
                continue;
            // Skip lines requiring complex script/quest selects so generic voice cues never misfire.
            if (!info.mSelects.empty())
                continue;
            matches.push_back(&info);
            // Stock Morrowind evaluates Voice infos top-to-bottom and picks the first matching block
            // (actor-specific lines come before race/gender fallback lines). Collect up to 8 candidates
            // at the same specificity tier so NPCs vary their barks naturally.
            if (!info.mActor.empty() || matches.size() >= 8)
                break;
        }
        if (matches.empty())
            return std::nullopt;
        Misc::Rng::Generator rng{ rngSeed ? rngSeed : 1u };
        const size_t pick = Misc::Rng::rollDice(matches.size(), rng);
        rngSeed = static_cast<uint32_t>(std::stoul(Misc::Rng::serialize(rng)));
        const auto* chosen = matches[pick];
        return SelectedVoiceLine{ chosen->mSound, chosen->mResponse };
    }
}
