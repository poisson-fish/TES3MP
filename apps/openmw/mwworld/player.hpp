#ifndef GAME_MWWORLD_PLAYER_H
#define GAME_MWWORLD_PLAYER_H

#include <array>
#include <functional>
#include <map>
#include <utility>
#include <vector>

#include "../mwworld/livecellref.hpp"

#include "../mwmechanics/drawstate.hpp"

#include <components/esm/attr.hpp>
#include <components/esm/refid.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadskil.hpp>

namespace ESM
{
    class ESMWriter;
    class ESMReader;
}

namespace Loading
{
    class Listener;
}

namespace MWWorld
{
    class CellStore;
    class ConstPtr;

    /// \brief NPC object representing the player and additional player data
    class Player
    {
    public:
        using ActivationInterceptor = std::function<bool(const MWWorld::Ptr& toActivate, const MWWorld::Ptr& player)>;
        using MeleeHitInterceptor
            = std::function<bool(float attackStrength, int attackType, const MWWorld::Ptr& victim)>;
        using RangedReleaseInterceptor = std::function<bool(float attackStrength)>;
        using MeleeTargetProvider = std::function<void(std::vector<MWWorld::Ptr>& targets)>;
        using MagicCastInterceptor = std::function<bool(
            bool release, const ESM::RefId& spell, const MWWorld::Ptr& item, const MWWorld::Ptr& target)>;

    private:
        LiveCellRef<ESM::NPC> mPlayer;
        MWWorld::CellStore* mCellStore;
        ESM::RefId mSign;

        osg::Vec3f mLastKnownExteriorPosition;

        ESM::Position mMarkedPosition;
        // If no position was marked, this is nullptr
        CellStore* mMarkedCell;

        bool mTeleported;

        int mCurrentCrimeId; // the id assigned witnesses
        int mPaidCrimeId; // the last id paid off (0 bounty)

        typedef std::map<ESM::RefId, ESM::RefId> PreviousItems; // previous equipped items, needed for bound spells
        PreviousItems mPreviousItems;

        // Saved stats prior to becoming a werewolf
        std::array<float, ESM::Skill::Length> mSaveSkills;
        std::array<float, ESM::Attribute::Length> mSaveAttributes;

        bool mJumping;
        ActivationInterceptor mActivationInterceptor;
        MeleeHitInterceptor mMeleeHitInterceptor;
        RangedReleaseInterceptor mRangedReleaseInterceptor;
        MeleeTargetProvider mMeleeTargetProvider;
        MagicCastInterceptor mMagicCastInterceptor;
        bool mServerMeleeBusy = false;
        bool mLocalMouseMeleeSubmitted = false;
        std::uint8_t mLocalAttackIntent = 0;

    public:
        Player(const ESM::NPC* player);

        void saveStats();
        void restoreStats();
        void setWerewolfStats();

        // For mark/recall magic effects
        void markPosition(CellStore* markedCell, const ESM::Position& markedPosition);
        void getMarkedPosition(CellStore*& markedCell, ESM::Position& markedPosition) const;

        /// Interiors can not always be mapped to a world position. However
        /// world position is still required for divine / almsivi magic effects
        /// and the player arrow on the global map.
        void setLastKnownExteriorPosition(const osg::Vec3f& position) { mLastKnownExteriorPosition = position; }
        osg::Vec3f getLastKnownExteriorPosition() const { return mLastKnownExteriorPosition; }

        void set(const ESM::NPC* player);

        void setCell(MWWorld::CellStore* cellStore);

        MWWorld::Ptr getPlayer();
        MWWorld::ConstPtr getConstPlayer() const;

        void setBirthSign(const ESM::RefId& sign);
        const ESM::RefId& getBirthSign() const;

        void setDrawState(MWMechanics::DrawState state);
        MWMechanics::DrawState getDrawState(); /// \todo constness

        /// Activate the object under the crosshair, if any
        void activate();

        void setActivationInterceptor(ActivationInterceptor interceptor)
        {
            mActivationInterceptor = std::move(interceptor);
        }
        void clearActivationInterceptor() { mActivationInterceptor = nullptr; }
        bool interceptActivation(const MWWorld::Ptr& toActivate, const MWWorld::Ptr& actor) const
        {
            return mActivationInterceptor && mActivationInterceptor(toActivate, actor);
        }
        void setMeleeHitInterceptor(MeleeHitInterceptor interceptor) { mMeleeHitInterceptor = std::move(interceptor); }
        bool hasMeleeHitInterceptor() const { return bool(mMeleeHitInterceptor); }
        void setRangedReleaseInterceptor(RangedReleaseInterceptor interceptor)
        { mRangedReleaseInterceptor = std::move(interceptor); }
        bool hasRangedReleaseInterceptor() const { return bool(mRangedReleaseInterceptor); }
        void setMeleeTargetProvider(MeleeTargetProvider provider) { mMeleeTargetProvider = std::move(provider); }
        void clearMeleeCombatInterceptors()
        {
            mMeleeHitInterceptor = nullptr;
            mRangedReleaseInterceptor = nullptr;
            mMeleeTargetProvider = nullptr;
            mServerMeleeBusy = false;
            mLocalMouseMeleeSubmitted = false;
            mLocalAttackIntent = 0;
        }
        void setServerMeleeBusy(bool busy) noexcept { mServerMeleeBusy = busy; }
        bool isServerMeleeBusy() const noexcept { return mServerMeleeBusy; }
        void markLocalMouseMeleeSubmitted() noexcept { mLocalMouseMeleeSubmitted = true; }
        bool takeLocalMouseMeleeSubmitted() noexcept { return std::exchange(mLocalMouseMeleeSubmitted, false); }
        void setLocalAttackIntent(std::uint8_t intent) noexcept { mLocalAttackIntent = intent <= 5 ? intent : 0; }
        std::uint8_t localAttackIntent() const noexcept { return mLocalAttackIntent; }
        bool interceptMeleeHit(float attackStrength, int attackType, const MWWorld::Ptr& victim) const
        {
            return mMeleeHitInterceptor && mMeleeHitInterceptor(attackStrength, attackType, victim);
        }
        bool interceptRangedRelease(float attackStrength) const
        { return mRangedReleaseInterceptor && mRangedReleaseInterceptor(attackStrength); }
        void appendMeleeTargets(std::vector<MWWorld::Ptr>& targets) const
        {
            if (mMeleeTargetProvider)
                mMeleeTargetProvider(targets);
        }
        void setMagicCastInterceptor(MagicCastInterceptor interceptor)
        {
            mMagicCastInterceptor = std::move(interceptor);
        }
        bool hasMagicCastInterceptor() const { return bool(mMagicCastInterceptor); }
        void clearMagicCastInterceptor() { mMagicCastInterceptor = nullptr; }
        bool interceptMagicCast(
            bool release, const ESM::RefId& spell, const MWWorld::Ptr& item, const MWWorld::Ptr& target) const
        {
            return mMagicCastInterceptor && mMagicCastInterceptor(release, spell, item, target);
        }

        void yaw(float yaw);
        void pitch(float pitch);
        void roll(float roll);

        bool wasTeleported() const;
        void setTeleported(bool teleported);

        void setJumping(bool jumping);
        bool getJumping() const;

        /// Checks all nearby actors to see if anyone has an aipackage against you
        bool isInCombat();

        bool enemiesNearby();

        void clear();

        void write(ESM::ESMWriter& writer, Loading::Listener& progress) const;

        bool readRecord(ESM::ESMReader& reader, uint32_t type);

        int getNewCrimeId(); // get new id for witnesses
        void recordCrimeId(); // record the paid crime id when bounty is 0
        int getCrimeId() const; // get the last paid crime id

        void setPreviousItem(const ESM::RefId& boundItemId, const ESM::RefId& previousItemId);
        ESM::RefId getPreviousItem(const ESM::RefId& boundItemId);
        void erasePreviousItem(const ESM::RefId& boundItemId);

        void setSelectedSpell(const ESM::RefId& spellId);

        void update();
    };
}
#endif
