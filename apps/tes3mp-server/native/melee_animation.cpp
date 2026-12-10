#include "melee_animation.hpp"
#include "hit_animation.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string_view>

#include <apps/openmw/mwmechanics/meleestate.hpp>
#include <apps/openmw/mwmechanics/weapontype.hpp>
#include <components/esm3/loadweap.hpp>
#include <components/sceneutil/animationkeys.hpp>

namespace TES3MP::Native
{
    bool carriedLeftVisibleForWeapon(int weaponType)
    {
        return !(MWMechanics::getWeaponType(weaponType)->mFlags & ESM::WeaponType::TwoHanded);
    }

    MeleeAnimation::MeleeAnimation(const SceneUtil::TextKeyMap& keys, std::string group,
        std::string attack, float speed, std::string identity)
        : mGroup(std::move(group)), mIdentity(std::move(identity)), mShoot(attack == "shoot"), mSpeed(speed)
    {
        mDirection = attack == "slash" ? 1 : attack == "thrust" ? 2 : 0;
        if (mGroup.empty() || mGroup.size() > 64 || !std::isfinite(speed) || speed <= 0 || speed > 100
            || (attack != "chop" && attack != "slash" && attack != "thrust" && !mShoot))
            throw std::invalid_argument("Invalid native melee animation input");
        // Validate before copying external directional or creature resources.
        size_t count = 0;
        for (const auto& [time, key] : keys)
        {
            if (++count > 4096 || !std::isfinite(time) || time < 0 || time > 3600 || key.size() > 256)
                throw std::invalid_argument("Native melee text-key bounds exceeded");
        }
        mCreatureAttack = mGroup == "attack1" || mGroup == "attack2" || mGroup == "attack3"
            || mGroup == "swimattack1" || mGroup == "swimattack2" || mGroup == "swimattack3";
        if (mCreatureAttack)
        {
            SceneUtil::AnimationKeys clip;
            if (!SceneUtil::findAnimationKeys(keys, mGroup, "start", "stop", clip)
                || clip.mStop->first <= clip.mStart->first || clip.mStop->first - clip.mStart->first > 60)
                throw std::invalid_argument("Incomplete native creature attack clip");
            float hit = clip.mStart->first;
            for (auto key = keys.lowerBound(clip.mStart->first); key != keys.end() && key->first <= clip.mStop->first; ++key)
                if (key->second == mGroup + ": hit") { hit = key->first; break; }
            // Stock random creature attacks have no variable wind-up/follow keys;
            // missing hit keys dispatch at start. Keep the same staged clock.
            mWindUp = {clip.mStart->first, clip.mStart->first};
            mRelease = {clip.mStart->first, hit};
            mFollow.fill({hit, clip.mStop->first});
            mMinimumAttack = mMinimumHit = -1.f;
            mKeys = std::make_shared<const SceneUtil::TextKeyMap>(keys);
            mState.mTime = clip.mStart->first;
            return;
        }
        auto range = [&](const std::string& start, const std::string& stop) {
            SceneUtil::AnimationKeys found;
            if (!SceneUtil::findAnimationKeys(keys, mGroup, attack + ' ' + start, attack + ' ' + stop, found))
                throw std::invalid_argument("Incomplete native directional melee clip");
            return Range{found.mStart->first, found.mStop->first};
        };
        mWindUp = range("start", "max attack");
        const std::string hit = mShoot ? "release" : "hit";
        mRelease = range("max attack", hit);
        for (size_t i = 0; i < mFollow.size(); ++i)
        {
            const std::string strength(MWMechanics::attackFollowStrength(static_cast<float>(i) / 2));
            mFollow[i] = mShoot ? range("follow start", "follow stop")
                : range(strength + " follow start", strength + " follow stop");
        }
        const std::array sources{&keys};
        const auto hits = readHitAnimations(sources);
        mHitRecoveryTicks = hits.ticks;
        mHitRecoveryCount = hits.count;
        // Use the engine's first prefix match for getTextKeyTime. Reject
        // duplicate/inconsistent timing rather than silently mix two clips.
        auto keyTime = [&](std::string_view suffix) {
            const std::string name = mGroup + ": " + attack + ' ' + std::string(suffix);
            for (const auto& [time, key] : keys)
                if (key.starts_with(name)) return time;
            return -1.f;
        };
        mMinimumAttack = keyTime("min attack");
        mMinimumHit = keyTime("min hit");
        // Crossbows and some custom NPC clips have no variable wind-up. Preserve the shared
        // random-strength fallback while still requiring an authored release.
        if (mMinimumAttack < mWindUp.mStart || mMinimumAttack > mWindUp.mStop
            || mWindUp.mStop != mRelease.mStart || keyTime("max attack") != mRelease.mStart
            || keyTime(hit) != mRelease.mStop || mRelease.mStart >= mRelease.mStop)
            throw std::invalid_argument("Unsupported native melee timing layout " + mGroup + " min="
                + std::to_string(mMinimumAttack) + " start=" + std::to_string(mWindUp.mStart)
                + " max=" + std::to_string(mWindUp.mStop) + " release=" + std::to_string(mRelease.mStop));
        const std::string hitKey = mGroup + ": " + attack + ' ' + hit;
        bool hasHit = false;
        for (auto key = keys.lowerBound(mRelease.mStop); key != keys.end() && key->first == mRelease.mStop; ++key)
            hasHit |= key->second == hitKey;
        if (!hasHit) throw std::invalid_argument("Native melee release has no actionable hit key");
        mKeys = std::make_shared<const SceneUtil::TextKeyMap>(keys);
        mState.mTime = mWindUp.mStart;
    }

    float MeleeAnimation::phaseCompletion() const
    {
        if (mState.mPhase == Phase::Complete) return 1.f;
        const auto strength = MWMechanics::attackFollowStrength(mState.mStrength);
        const auto range = mState.mPhase == Phase::WindUp ? mWindUp
            : mState.mPhase == Phase::Release ? mRelease
            : mFollow[strength == "small" ? 0 : strength == "medium" ? 1 : 2];
        return range.mStop == range.mStart ? 1.f
            : std::clamp((mState.mTime - range.mStart) / (range.mStop - range.mStart), 0.f, 1.f);
    }

    float MeleeAnimation::phaseRate() const
    {
        const auto strength = MWMechanics::attackFollowStrength(mState.mStrength);
        const auto range = mState.mPhase == Phase::WindUp ? mWindUp
            : mState.mPhase == Phase::Release ? mRelease
            : mFollow[strength == "small" ? 0 : strength == "medium" ? 1 : 2];
        return mState.mPhase == Phase::Complete || range.mStop == range.mStart ? 0.f
            : mSpeed / (range.mStop - range.mStart);
    }

    float MeleeAnimation::windUpDuration() const
    {
        return mCreatureAttack || mWindUp.mStop <= mWindUp.mStart ? 0.f
            : (mWindUp.mStop - mWindUp.mStart) / mSpeed;
    }

    float MeleeAnimation::windUp() const
    {
        return MWMechanics::attackWindUp(mState.mTime, mMinimumAttack, mWindUp.mStop);
    }

    void MeleeAnimation::fastForwardWindUp(float heldSeconds, float targetStrength)
    {
        if (mCreatureAttack || mState.mPhase != Phase::WindUp || mState.mReleased
            || !std::isfinite(heldSeconds) || heldSeconds <= 0.f
            || !std::isfinite(targetStrength))
            return;
        const float clampedStrength = std::clamp(targetStrength, 0.f, 1.f);
        const float targetTime = mMinimumAttack >= mWindUp.mStart && mMinimumAttack <= mWindUp.mStop
            ? std::lerp(mMinimumAttack, mWindUp.mStop, clampedStrength)
            : mWindUp.mStop;
        const float advanced = mWindUp.mStart + heldSeconds * mSpeed;
        mState.mTime = std::clamp(std::min(advanced, targetTime), mWindUp.mStart, mWindUp.mStop);
    }

    unsigned MeleeAnimation::hitRecoveryTicks(unsigned group) const
    {
        if (group >= mHitRecoveryCount)
            throw std::invalid_argument("Native hit recovery group invalid");
        return mHitRecoveryTicks[group];
    }

    void MeleeAnimation::restore(const Snapshot& state)
    {
        if (state.mPhase < Phase::WindUp || state.mPhase > Phase::Complete
            || !std::isfinite(state.mTime) || !std::isfinite(state.mStrength)
            || state.mStrength < 0 || state.mStrength > 1
            || (state.mReleased && state.mPhase == Phase::WindUp && state.mTime > mWindUp.mStop)
            || (!state.mReleased && (state.mPhase != Phase::WindUp || state.mHit || state.mStrength != 0))
            || (state.mHit && state.mPhase == Phase::WindUp)
            || (state.mPhase == Phase::WindUp && (state.mTime < mWindUp.mStart || state.mTime > mWindUp.mStop))
            || (state.mPhase == Phase::Release && (state.mTime < mRelease.mStart || state.mTime > mRelease.mStop))
            || (state.mPhase == Phase::Follow &&
                (state.mTime < mFollow[MWMechanics::attackFollowStrength(state.mStrength) == "small" ? 0
                    : MWMechanics::attackFollowStrength(state.mStrength) == "medium" ? 1 : 2].mStart
                 || state.mTime > mFollow[MWMechanics::attackFollowStrength(state.mStrength) == "small" ? 0
                    : MWMechanics::attackFollowStrength(state.mStrength) == "medium" ? 1 : 2].mStop))
            || ((state.mPhase == Phase::Follow || state.mPhase == Phase::Complete) && !state.mHit)
            || (state.mPhase != Phase::WindUp && !state.mReleased))
            throw std::invalid_argument("Invalid persisted native melee state");
        mState = state;
    }

    bool MeleeAnimation::release(float strength)
    {
        if (!std::isfinite(strength) || strength < 0 || strength > 1)
            throw std::invalid_argument("Invalid resolved native melee strength");
        if (mState.mReleased || mState.mPhase != Phase::WindUp) return false;
        mState.mReleased = true;
        mState.mStrength = strength;
        return true;
    }

    std::optional<int> MeleeAnimation::advance(float duration)
    {
        if (!std::isfinite(duration) || duration < 0 || duration > 1.f / 30)
            throw std::invalid_argument("Invalid native melee step duration");
        if (mState.mPhase == Phase::Complete) return {};
        if (mCreatureAttack)
        {
            if (!mState.mReleased) return {};
            const bool first = mState.mPhase == Phase::WindUp;
            const float target = std::min(mState.mTime + duration * mSpeed, mFollow[0].mStop);
            std::optional<int> hit;
            if (!mState.mHit && (first || mState.mTime <= mRelease.mStop) && target >= mRelease.mStop)
            { hit = MWMechanics::meleeHitType(mGroup, "hit"); mState.mHit = true; }
            mState.mTime = target;
            mState.mPhase = target >= mFollow[0].mStop ? Phase::Complete
                : mState.mHit ? Phase::Follow : Phase::Release;
            return hit;
        }
        const float previousTime = mState.mTime;
        bool includeStart = false;
        if (mState.mPhase == Phase::WindUp && mState.mReleased && mState.mTime >= mMinimumAttack)
        {
            const float startPoint = MWMechanics::attackReleaseStartPoint(mState.mStrength,
                mMinimumAttack, mWindUp.mStop, mMinimumHit, mRelease.mStop);
            mState.mTime = mRelease.mStart + (mRelease.mStop - mRelease.mStart) * startPoint;
            mState.mPhase = Phase::Release;
            includeStart = true; // Animation::play dispatches keys at the new start.
        }
        else if (mState.mPhase == Phase::Release && mState.mTime >= mRelease.mStop)
        {
            const auto strength = MWMechanics::attackFollowStrength(mState.mStrength);
            mState.mTime = mFollow[strength == "small" ? 0 : strength == "medium" ? 1 : 2].mStart;
            mState.mPhase = Phase::Follow;
        }
        const auto strength = MWMechanics::attackFollowStrength(mState.mStrength);
        const Range follow = mFollow[strength == "small" ? 0 : strength == "medium" ? 1 : 2];
        const bool followImmediately = includeStart && previousTime >= mWindUp.mStop
            && mState.mTime >= mRelease.mStop;
        const Range range = mState.mPhase == Phase::WindUp ? mWindUp
            : mState.mPhase == Phase::Release ? mRelease
            : follow;
        const float target = std::min(mState.mTime + duration * mSpeed, range.mStop);
        std::optional<int> hit;
        if (mState.mPhase == Phase::Release && !mState.mHit)
        {
            auto key = includeStart ? mKeys->lowerBound(mState.mTime) : mKeys->upperBound(mState.mTime);
            for (; key != mKeys->end() && key->first <= target; ++key)
            {
                const std::string_view text = key->second;
                if (!text.starts_with(mGroup) || text.substr(mGroup.size(), 2) != ": ") continue;
                const auto action = text.substr(mGroup.size() + 2);
                const int type = mShoot ? (action == "shoot release" ? 0 : -1)
                    : MWMechanics::meleeHitType(mGroup, action);
                if (type == -1) continue;
                hit = type;
                mState.mHit = true;
                break;
            }
        }
        mState.mTime = target;
        // Stock play() dispatches an endpoint hit synchronously. If a held
        // release skips the entire pre-hit section, CharacterController starts
        // follow-through before runAnimation consumes this frame's duration.
        if (followImmediately)
        {
            mState.mPhase = Phase::Follow;
            mState.mTime = std::min(follow.mStart + duration * mSpeed, follow.mStop);
        }
        if (mState.mPhase == Phase::Follow && mState.mTime >= follow.mStop) mState.mPhase = Phase::Complete;
        return hit;
    }
}
